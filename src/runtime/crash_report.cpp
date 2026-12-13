// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/av_trace.h"
#include "blackwall/runtime/crash_report.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>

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

// First-chance tracer. `SetUnhandledExceptionFilter` only runs for exceptions
// the OS leaves unhandled, and a fast fail (0xC0000409) never reaches it: the
// CRT calls __fastfail and the process is gone before a top-level filter is
// walked. A vectored handler sees the record first, so it is the only place a
// fast-fail site can be named. Off unless BLACKWALL_AV_TRACE is set.
void* g_trace_handle = nullptr;
bool g_tracing = false;

void WriteReport(const char* text) {
    std::fputs(text, stderr);
    std::fflush(stderr);
}

LONG WINAPI TraceFilter(EXCEPTION_POINTERS* info) {
    if (!info || !info->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    // Debug-print exceptions are HowToPrint traffic, not faults.
    if (code == 0x40010006u || code == 0x4001000Au) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Guest assertion traps: the title builds with int3 assertions of the shape
    // `test al, al; jne +1; int3`, and without a debugger attached the trap
    // kills the boot. When BLACKWALL_INT3_SKIP is set, an int3 whose rip sits
    // inside the guest image is logged with its RVA and execution continues
    // past the trap byte. The one-byte step is exactly what the enclosing
    // `jne +1` would have done when the assertion held.
    if (code == 0x80000003u && std::getenv("BLACKWALL_INT3_SKIP") && info->ContextRecord) {
        const uintptr_t trap_rip = static_cast<uintptr_t>(info->ContextRecord->Rip);
        if (trap_rip >= kGuestBase && trap_rip < kGuestLimit) {
            const unsigned char trap_byte = *reinterpret_cast<const unsigned char*>(trap_rip);
            if (trap_byte == 0xCCu) {
                char skip[128] = {};
                std::snprintf(skip, sizeof(skip),
                              "[Blackwall][guest-int3] skipped assertion trap at guest rva=0x%llX\n",
                              static_cast<unsigned long long>(trap_rip - kGuestBase));
                WriteReport(skip);
                info->ContextRecord->Rip += 1;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    }
    const ULONG_PTR count = info->ExceptionRecord->NumberParameters < EXCEPTION_MAXIMUM_PARAMETERS
                                ? info->ExceptionRecord->NumberParameters
                                : EXCEPTION_MAXIMUM_PARAMETERS;
    const uintptr_t param0 =
        count > 0 ? static_cast<uintptr_t>(info->ExceptionRecord->ExceptionInformation[0]) : 0;
    const uintptr_t param1 =
        count > 1 ? static_cast<uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]) : 0;
    const uintptr_t rip = info->ContextRecord
                              ? static_cast<uintptr_t>(info->ContextRecord->Rip)
                              : 0;
    char buffer[1024] = {};
    const int written = std::snprintf(
        buffer, sizeof(buffer),
        "[Blackwall][av-trace] first-chance 0x%08lX at 0x%llX params=%llu p0=0x%llX p1=0x%llX "
        "rip=0x%llX\n",
        static_cast<unsigned long>(code),
        static_cast<unsigned long long>(
            reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress)),
        static_cast<unsigned long long>(count), static_cast<unsigned long long>(param0),
        static_cast<unsigned long long>(param1), static_cast<unsigned long long>(rip));
    if (written > 0) {
        WriteReport(buffer);
    }
    if (info->ContextRecord) {
        const CONTEXT* c = info->ContextRecord;
        std::snprintf(buffer, sizeof(buffer),
                      "[Blackwall][av-trace] rax=0x%llX rbx=0x%llX rcx=0x%llX rdx=0x%llX "
                      "rsi=0x%llX rdi=0x%llX r8=0x%llX r9=0x%llX r10=0x%llX r11=0x%llX\n",
                      static_cast<unsigned long long>(c->Rax), static_cast<unsigned long long>(c->Rbx),
                      static_cast<unsigned long long>(c->Rcx), static_cast<unsigned long long>(c->Rdx),
                      static_cast<unsigned long long>(c->Rsi), static_cast<unsigned long long>(c->Rdi),
                      static_cast<unsigned long long>(c->R8), static_cast<unsigned long long>(c->R9),
                      static_cast<unsigned long long>(c->R10), static_cast<unsigned long long>(c->R11));
        WriteReport(buffer);
        std::snprintf(buffer, sizeof(buffer),
                      "[Blackwall][av-trace] rsp=0x%llX rbp=0x%llX r12=0x%llX r13=0x%llX r14=0x%llX "
                      "r15=0x%llX\n",
                      static_cast<unsigned long long>(c->Rsp), static_cast<unsigned long long>(c->Rbp),
                      static_cast<unsigned long long>(c->R12), static_cast<unsigned long long>(c->R13),
                      static_cast<unsigned long long>(c->R14), static_cast<unsigned long long>(c->R15));
        WriteReport(buffer);
        // The XGameRuntime dispatch globals the guest reads through obfuscated
        // jmp-rax thunks. Reading them here names the function that was really
        // called when a null out-param comes back: g1..g6 at 0x6E04EB0+, the
        // xgameruntime module handle at 0x6E04EA0 and the init flag at 0x6E04E88.
        struct GuestGlobal {
            uintptr_t rva;
            const char* name;
        };
        const GuestGlobal globals[] = {
            {0x6E04E88, "init_flag"}, {0x6E04EA0, "xgr_module"}, {0x6E04EB0, "g1_QueryApiImpl"},
            {0x6E04EB8, "g2_InitApiImpl"}, {0x6E04EC0, "g3_InitApiImplEx"},
            {0x6E04EC8, "g4_InitApiImplEx2"}, {0x6E04ED0, "g5_XErrorReport"},
            {0x6E04ED8, "g6_UninitApiImpl"}, {0x678F658, "thunk_slot_0x678F658"},
            {0x6793A70, "iat_VirtualFree"},
            {0x75DF0E0, "meminit_done_flag"}, {0x75DF128, "gapE"}, {0x75DF140, "gap_r15"},
            {0x75DF148, "gapA"}, {0x75DF150, "gapC"}, {0x75DF158, "gap_size1"},
            {0x75DF160, "gap_size2"}, {0x75DF188, "gap_base"},
        };
        // Runtime code bytes at the fault: the mapped image is patched at load
        // (TLS slot-0 thunk rewrite), so file bytes are not what executed.
        if (rip >= kGuestBase && rip < kGuestLimit) {
            const uint8_t* rip_code = reinterpret_cast<const uint8_t*>(rip - 0x40);
            char hexline[256] = {};
            size_t used = 0;
            used += static_cast<size_t>(
                std::snprintf(hexline + used, sizeof(hexline) - used,
                              "[Blackwall][av-trace] code@rip-0x40:"));
            __try {
                for (size_t i = 0; i < 0x50; ++i) {
                    if (used + 4 >= sizeof(hexline)) break;
                    used += static_cast<size_t>(std::snprintf(
                        hexline + used, sizeof(hexline) - used, " %02X", rip_code[i]));
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                used += static_cast<size_t>(
                    std::snprintf(hexline + used, sizeof(hexline) - used, " <fault>"));
            }
            WriteReport(hexline);
            WriteReport("\n");
        }
        // The runner's own TLS-provider mutex: a corrupt SRW wait list here is
        // the signature of guest memory having been written over runner data.
        HMODULE self = nullptr;
        uintptr_t mutex_base = 0;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&TraceFilter), &self) &&
            self != nullptr) {
            mutex_base = reinterpret_cast<uintptr_t>(self);
        }
        if (mutex_base != 0) {
            WriteReport("[Blackwall][av-trace] runner mutex g_tls_mutex @+0x19B640:\n");
            __try {
                for (uintptr_t off = 0; off < 0x60; off += 8) {
                    const uintptr_t value =
                        *reinterpret_cast<const uintptr_t*>(mutex_base + 0x19B640 + off);
                    std::snprintf(buffer, sizeof(buffer), "  +0x%02llX = 0x%016llX\n",
                                  static_cast<unsigned long long>(off),
                                  static_cast<unsigned long long>(value));
                    WriteReport(buffer);
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                WriteReport("  <fault reading mutex>\n");
            }
        }
        for (const GuestGlobal& g : globals) {
            const void* addr = reinterpret_cast<const void*>(kGuestBase + g.rva);
            MEMORY_BASIC_INFORMATION mbi = {};
            if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) {
                std::snprintf(buffer, sizeof(buffer), "[Blackwall][av-trace] guest %s @0x%llX: not mapped\n",
                              g.name, static_cast<unsigned long long>(kGuestBase + g.rva));
                WriteReport(buffer);
                continue;
            }
            uintptr_t value = 0;
            __try {
                value = *reinterpret_cast<const uintptr_t*>(addr);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                value = 0;
            }
            std::snprintf(buffer, sizeof(buffer),
                          "[Blackwall][av-trace] guest %s @0x%llX = 0x%llX%s\n", g.name,
                          static_cast<unsigned long long>(kGuestBase + g.rva),
                          static_cast<unsigned long long>(value),
                          value == 0 ? " (null)" : "");
            WriteReport(buffer);
        }
    }
    void* frames[24] = {};
    const USHORT frame_count = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
    for (USHORT i = 0; i < frame_count; ++i) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(frames[i]);
        MEMORY_BASIC_INFORMATION mbi = {};
        uintptr_t base = 0;
        char module[MAX_PATH] = {};
        if (VirtualQuery(frames[i], &mbi, sizeof(mbi)) != 0) {
            base = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
            GetModuleFileNameA(reinterpret_cast<HMODULE>(base), module, MAX_PATH);
        }
        std::snprintf(buffer, sizeof(buffer), "[Blackwall][av-trace]   [%02u] %s+0x%llX\n",
                      static_cast<unsigned>(i), module[0] ? module : "?",
                      static_cast<unsigned long long>(address - base));
        WriteReport(buffer);
    }
    // The dispatcher frames above are useless for naming a guest call site, so
    // scan the faulting stack for pointers that land in the guest image and
    // print each one. The guest is manually mapped (one image base for the whole
    // run), so a two-gigabyte window above the base is enough to catch every
    // legitimate return address.
    constexpr size_t kStackScan = 64;
    if (info->ContextRecord) {
        const uintptr_t rsp = static_cast<uintptr_t>(info->ContextRecord->Rsp);
        const uintptr_t* stack = reinterpret_cast<const uintptr_t*>(rsp);
        __try {
            for (size_t i = 0; i < kStackScan; ++i) {
                const uintptr_t value = stack[i];
                if (value >= kGuestBase && value < kGuestLimit) {
                    std::snprintf(buffer, sizeof(buffer),
                                  "[Blackwall][av-trace] stack[%02u] 0x%llX rva=0x%llX\n",
                                  static_cast<unsigned>(i),
                                  static_cast<unsigned long long>(value),
                                  static_cast<unsigned long long>(value - kGuestBase));
                    WriteReport(buffer);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            WriteReport("[Blackwall][av-trace] stack scan faulted\n");
        }
    }
    // The ring's tail: the last shim results the run took before this
    // exception, so a value the fault chases (a -1 handed back as a pointer)
    // names the call that produced it. Printed once for the exception, even
    // when an SEH filter further out sees it again on the second pass.
    AvTraceNoteFault(info, "veh");
    return EXCEPTION_CONTINUE_SEARCH;
}

// The fast fail for abort() (subcode 7, FAST_FAIL_FATAL_APP_EXIT) never
// produces an exception record, so the only way to name the caller is to be
// there first: catch UCRT's abort signal, terminate, invalid-parameter and
// purecall entries, print a module-relative backtrace, and let the process
// die the way it was going to.
void PrintBacktrace(const char* tag) {
    void* frames[64] = {};
    const USHORT count = RtlCaptureStackBackTrace(1, 64, frames, nullptr);
    char line[256] = {};
    std::snprintf(line, sizeof(line), "[Blackwall][abort-trace] %s frames=%u\n", tag,
                  static_cast<unsigned>(count));
    WriteReport(line);
    for (USHORT i = 0; i < count; ++i) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(frames[i]);
        MEMORY_BASIC_INFORMATION mbi = {};
        uintptr_t base = 0;
        char module[MAX_PATH] = {};
        if (VirtualQuery(frames[i], &mbi, sizeof(mbi)) != 0) {
            base = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
            GetModuleFileNameA(reinterpret_cast<HMODULE>(base), module, MAX_PATH);
        }
        std::snprintf(line, sizeof(line), "  [%02u] %s+0x%llX\n", static_cast<unsigned>(i),
                      module[0] ? module : "?", static_cast<unsigned long long>(address - base));
        WriteReport(line);
    }
}

void AbortSignalHandler(int) {
    PrintBacktrace("SIGABRT");
    // Returning lets UCRT continue to its own termination; anything thrown from
    // here would be swallowed by the CRT anyway.
}

void TerminateHandler() {
    PrintBacktrace("std::terminate");
    std::_Exit(3);
}

void InvalidParameterHandler(const wchar_t* expression, const wchar_t*, const wchar_t*,
                             unsigned int, uintptr_t) {
    char line[512] = {};
    const int written = std::snprintf(line, sizeof(line),
                                      "[Blackwall][abort-trace] invalid_parameter expr=%ls\n",
                                      expression ? expression : L"(null)");
    if (written > 0) {
        WriteReport(line);
    }
    PrintBacktrace("invalid_parameter");
}

void PurecallHandler() {
    PrintBacktrace("purecall");
    std::_Exit(4);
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
    if (!g_tracing && (std::getenv("BLACKWALL_AV_TRACE") || std::getenv("BLACKWALL_TRACE_AV"))) {
        g_trace_handle = AddVectoredExceptionHandler(1u, &TraceFilter);
        g_tracing = g_trace_handle != nullptr;
        WriteReport(g_tracing ? "[Blackwall][av-trace] first-chance tracer installed\n"
                              : "[Blackwall][av-trace] tracer install FAILED\n");
        std::signal(SIGABRT, &AbortSignalHandler);
        std::set_terminate(&TerminateHandler);
        _set_invalid_parameter_handler(&InvalidParameterHandler);
        _set_purecall_handler(&PurecallHandler);
        WriteReport("[Blackwall][abort-trace] abort hooks installed\n");
    }
#else
    (void)context;
#endif
}

void RemoveCrashReporter() {
#if defined(_WIN32)
    if (!g_installed) {
        return;
    }
    if (g_tracing && g_trace_handle) {
        RemoveVectoredExceptionHandler(g_trace_handle);
        g_trace_handle = nullptr;
        g_tracing = false;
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
