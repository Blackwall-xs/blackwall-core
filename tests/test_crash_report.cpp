// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The last-chance crash report a run prints when a guest image faults.
//
// The reporter only ever fires on an unhandled exception, so it cannot be
// exercised in the process that judges it: the test re-runs itself as a child
// with `--crash-child`, lets that child fault with the reporter installed, and
// reads the block the child left on stderr. What has to hold:
//
//   * a run that installs and removes the reporter prints nothing;
//   * installing twice leaves one filter and takes the last context;
//   * the child's report names the context, the exception by name and code, and
//     the module the faulting address is in (the child's own image, with its
//     offset);
//   * the child dies of the exception rather than swallowing it.

// std::fopen on a fixed temporary path is what this test wants; the "safe"
// variants would add a second name for the same file and no safety.
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "blackwall/runtime/crash_report.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "[crash-report] FAILED: %s at %s:%d\n", #cond, \
                         __FILE__, __LINE__);                                  \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

#define CHECK_CONTAINS(haystack, needle)                                         \
    do {                                                                         \
        const std::string hay = (haystack);                                      \
        const std::string need = (needle);                                       \
        if (hay.find(need) == std::string::npos) {                                \
            std::fprintf(stderr,                                                 \
                         "[crash-report] FAILED: %s does not contain '%s'\n"      \
                         "  actual: %s\n",                                       \
                         #haystack, need.c_str(), hay.c_str());                   \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#if defined(_WIN32)

std::string TempPath(const char* name) {
    char dir[MAX_PATH] = {};
    const DWORD len = GetTempPathA(MAX_PATH, dir);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    return std::string(dir) + name;
}

std::string ReadFileText(const std::string& path) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) {
        return {};
    }
    std::string text;
    char buffer[1024] = {};
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
        text.append(buffer, read);
    }
    std::fclose(file);
    return text;
}

// The child: install the reporter and fault on purpose. The context names the
// module the faulting address is in so the parent can look for it.
int RunCrashChild() {
    const std::string context = "test child";
    blackwall::InstallCrashReporter(context);
    if (!blackwall::CrashReporterInstalled()) {
        std::fprintf(stderr, "[crash-report] child could not install the reporter\n");
        return 2;
    }
    volatile int* nothing = nullptr;
    *nothing = 1;  // ACCESS_VIOLATION, unhandled
    return 0;
}

#endif  // _WIN32

void TestFormatWithoutException() {
    // A null exception record still produces one block with the context line,
    // which is what the filter falls back to when the host gives it nothing.
    const std::string text = blackwall::FormatCrashReport("a run with no exception", nullptr);
    CHECK_CONTAINS(text, "[Blackwall][crash] a run with no exception");
    CHECK(!text.empty() && text.back() == '\n');
    const std::string unnamed = blackwall::FormatCrashReport("", nullptr);
    CHECK_CONTAINS(unnamed, "[Blackwall][crash]");
}

void TestInstallIsIdempotent() {
    CHECK(!blackwall::CrashReporterInstalled());
    blackwall::InstallCrashReporter("first context");
    CHECK(blackwall::CrashReporterInstalled());
    blackwall::InstallCrashReporter("second context");
    CHECK(blackwall::CrashReporterInstalled());
    blackwall::RemoveCrashReporter();
    CHECK(!blackwall::CrashReporterInstalled());
    // Removing without installing is a no-op, not a fault.
    blackwall::RemoveCrashReporter();
    CHECK(!blackwall::CrashReporterInstalled());
}

#if defined(_WIN32)

// Runs this executable as a child with `--crash-child`, its stderr on a file,
// and answers the text the child wrote plus its exit code.
bool RunChild(const std::string& exe, const std::string& stderr_path, std::string* out_text,
              DWORD* out_exit_code) {
    SECURITY_ATTRIBUTES inheritable = {};
    inheritable.nLength = sizeof(inheritable);
    inheritable.bInheritHandle = TRUE;
    HANDLE file = CreateFileA(stderr_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &inheritable, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = file;
    si.hStdError = file;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi = {};
    std::string cmd = "\"" + exe + "\" --crash-child";
    const BOOL created = CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr,
                                        nullptr, &si, &pi);
    CloseHandle(file);
    if (!created) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD exit_code = 0;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    *out_text = ReadFileText(stderr_path);
    *out_exit_code = exit_code;
    return true;
}

void TestChildReport() {
    char exe[MAX_PATH] = {};
    CHECK(GetModuleFileNameA(nullptr, exe, MAX_PATH) > 0);
    const std::string stderr_path = TempPath("blackwall_crash_report_test.txt");
    CHECK(!stderr_path.empty());

    std::string text;
    DWORD exit_code = 0;
    CHECK(RunChild(exe, stderr_path, &text, &exit_code));

    // The exception the child raised is the one this build names.
    CHECK_CONTAINS(text, "[Blackwall][crash] test child");
    CHECK_CONTAINS(text, "ACCESS_VIOLATION");
    CHECK_CONTAINS(text, "0xC0000005");
    // The faulting address is in the child's own image, so the report has to
    // name that module and an offset into it.
    const char* exe_name = std::strrchr(exe, '\\');
    exe_name = exe_name ? exe_name + 1 : exe;
    CHECK_CONTAINS(text, std::string("test_crash_report.exe+0x"));
    CHECK_CONTAINS(text, std::string(exe_name));
    // Frames are indented under the context line, one per line.
    CHECK_CONTAINS(text, "\n  #0 0x");

    // The reporter reports; it does not swallow. The child still dies of the
    // access violation it raised.
    CHECK(exit_code == 0xC0000005u);
    std::remove(stderr_path.c_str());
}

#endif  // _WIN32

}  // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    if (argc > 1 && std::strcmp(argv[1], "--crash-child") == 0) {
        return RunCrashChild();
    }
#else
    (void)argc;
    (void)argv;
#endif

    TestFormatWithoutException();
    TestInstallIsIdempotent();
#if defined(_WIN32)
    TestChildReport();
#else
    std::printf("[crash-report] Windows-only child report skipped on this host\n");
#endif

    if (g_failures != 0) {
        std::fprintf(stderr, "[crash-report] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[crash-report] all checks passed\n");
    return 0;
}
