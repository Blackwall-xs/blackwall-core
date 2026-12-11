// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/crash_report.h"

#include <cstdio>
#include <cstring>

#include "blackwall/runtime/boot_trace.h"
#include "blackwall/runtime/crash_symbolizer.h"
#include "blackwall/runtime/throw_info.h"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace blackwall {

namespace {

#if defined(_WIN32)

// Fixed buffers and no allocation on the way in: the filter runs in a process
// that has already faulted, so the context string is copied once at install
// time and the report is formatted into a stack buffer before it is written.
constexpr size_t kContextCapacity = 160;
constexpr size_t kReportCapacity = 8192;

char g_context[kContextCapacity] = {};
LPTOP_LEVEL_EXCEPTION_FILTER g_previous = nullptr;
bool g_installed = false;
// A fault inside the report itself leaves this set and the process is left to
// the filter that was already there, rather than recursing.
bool g_reporting = false;

void WriteReport(const char* text) {
    std::fputs(text, stderr);
    std::fflush(stderr);
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* info) {
    if (g_reporting) {
        return g_previous ? g_previous(info) : EXCEPTION_CONTINUE_SEARCH;
    }
    g_reporting = true;
    char buffer[kReportCapacity] = {};
    const std::string report = FormatCrashReport(g_context, info);
    const size_t length = report.size() < sizeof(buffer) - 1 ? report.size() : sizeof(buffer) - 1;
    std::memcpy(buffer, report.data(), length);
    buffer[length] = 0;
    WriteReport(buffer);
    g_reporting = false;
    // The drive mapping and anything else already chained still has to run.
    return g_previous ? g_previous(info) : EXCEPTION_CONTINUE_SEARCH;
}

#endif  // _WIN32

}  // namespace

std::string FormatCrashReport(const std::string& context, const void* exception_pointers) {
    std::string text = "[Blackwall][crash] ";
    text += context.empty() ? "unhandled exception" : context;
#if defined(_WIN32)
    // A C++ throw the report can name is the one fact that usually explains
    // the fault, and it costs no symbols: the throw record carries its own
    // type descriptors.
    const EXCEPTION_POINTERS* pointers =
        static_cast<const EXCEPTION_POINTERS*>(exception_pointers);
    if (pointers && pointers->ExceptionRecord &&
        runtime::IsMsvcCppException(pointers->ExceptionRecord->ExceptionCode)) {
        std::string type_names;
        if (runtime::DecodeMsvcThrowTypesFromRecord(
                pointers->ExceptionRecord->ExceptionCode,
                pointers->ExceptionRecord->ExceptionInformation,
                pointers->ExceptionRecord->NumberParameters,
                reinterpret_cast<uint64_t>(pointers->ExceptionRecord->ExceptionAddress),
                &type_names)) {
            text += "\n  C++ exception type: ";
            text += type_names;
        }
    }

    const CrashSymbol symbol = SymbolizeException(exception_pointers);
    const std::string body = symbol.Text();
    size_t line_start = 0;
    while (line_start <= body.size()) {
        const size_t newline = body.find('\n', line_start);
        const size_t line_end = newline == std::string::npos ? body.size() : newline;
        text += "\n  ";
        text.append(body, line_start, line_end - line_start);
        if (newline == std::string::npos) {
            break;
        }
        line_start = newline + 1;
    }
#else
    (void)exception_pointers;
    text += "\n  (no exception structures on this host)";
#endif
    text += "\n";
    // What the run was doing when it got here: the in-process start-up trace,
    // when it is armed. A run without the switch appends nothing.
    text += FormatBootTrace();
    return text;
}

void InstallCrashReporter(const std::string& context) {
#if defined(_WIN32)
    // Copy the context with a truncating copy: a longer name loses its tail
    // rather than growing the buffer a faulting process writes from.
    std::snprintf(g_context, sizeof(g_context), "%s", context.c_str());
    if (g_installed) {
        return;
    }
    g_reporting = false;
    g_previous = SetUnhandledExceptionFilter(&CrashFilter);
    g_installed = true;
#else
    (void)context;
#endif
}

void RemoveCrashReporter() {
#if defined(_WIN32)
    if (!g_installed) {
        return;
    }
    SetUnhandledExceptionFilter(g_previous);
    g_previous = nullptr;
    g_installed = false;
    g_reporting = false;
    g_context[0] = 0;
#endif
}

bool CrashReporterInstalled() {
#if defined(_WIN32)
    return g_installed;
#else
    return false;
#endif
}

}  // namespace blackwall
