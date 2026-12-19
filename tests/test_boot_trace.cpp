// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The in-process start-up trace (issue #130).
//
// What has to hold for the trace to be worth trusting when a title traps:
//
//   * with the switch off, nothing is recorded, `FormatBootTrace` is empty, and
//     `TraceImportResolution` answers the address it was handed - the run's IAT
//     slots are the ones the loader resolved, with no thunk in between;
//   * with the switch on, a file open and an import resolution are recorded with
//     the path, the route and the module!symbol they were given;
//   * the address the loader puts in a traced IAT slot is a thunk that reaches
//     the import it was built for and records the call before it does, so the
//     third observation is a real call and not a table lookup;
//   * the crash report carries the trace when it is armed and not when it is
//     not, which is the only place a trapping run can print it from. The report
//     is formatted by the filter of a process that has already faulted, so the
//     test re-runs itself as a child, faults on purpose, and reads what the
//     child left on stderr rather than a string it built itself.
//
// Stage F53 extends it to the two observations the loader cannot see: a file a
// shim opened itself and a delay-load import resolved at run time. The shim half
// is checked against the DirectStorage shim's own open, so what is exercised is
// the hook at the call site and not the recorder beside it.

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

#include "blackwall/io/dstorage_abi.h"
#include "blackwall/runtime/boot_trace.h"
#include "blackwall/runtime/crash_report.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "[boot-trace] FAILED: %s at %s:%d\n", #cond,     \
                         __FILE__, __LINE__);                                     \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_CONTAINS(haystack, needle)                                          \
    do {                                                                          \
        const std::string hay = (haystack);                                       \
        const std::string need = (needle);                                        \
        if (hay.find(need) == std::string::npos) {                                \
            std::fprintf(stderr,                                                  \
                         "[boot-trace] FAILED: %s does not contain '%s'\n"        \
                         "  actual:\n%s\n",                                       \
                         #haystack, need.c_str(), hay.c_str());                   \
            ++g_failures;                                                         \
        }                                                                         \
    } while (0)

#define CHECK_CONTAINS_NOT(haystack, needle)                                      \
    do {                                                                          \
        const std::string hay = (haystack);                                       \
        const std::string need = (needle);                                        \
        if (hay.find(need) != std::string::npos) {                                \
            std::fprintf(stderr,                                                  \
                         "[boot-trace] FAILED: %s contains '%s'\n"                \
                         "  actual:\n%s\n",                                       \
                         #haystack, need.c_str(), hay.c_str());                   \
            ++g_failures;                                                         \
        }                                                                         \
    } while (0)

// The import a traced slot is built for. `kTargetAnswer` is what makes it
// possible to tell a real call from a zero the thunk made up.
constexpr int kTargetAnswer = 42;

int TargetImport(int value) {
    return value + kTargetAnswer;
}

#if defined(_WIN32)
// Defined with the crash-child helpers below; the shim-open test uses the same
// temporary directory.
std::string TempPath(const char* name);
#endif

// A trace that has recorded nothing: disarming it releases the thunks of the
// previous arm, and arming it again starts the clock.
void RearmTrace() {
    blackwall::SetBootTraceEnabled(false);
    blackwall::SetBootTraceEnabled(true);
}

void TestSwitchOffRecordsNothing() {
    blackwall::SetBootTraceEnabled(false);
    CHECK(!blackwall::BootTraceEnabled());

    blackwall::RecordBootFileOpened(std::string("G:\\data\\block.rpf"), true, 0);
    blackwall::RecordBootShimFileOpened("dstorage", std::string("G:\\data\\block.xvd"), true, 0u);
    blackwall::RecordBootDelayLoad("d3d12_xs.dll", "D3D12CreateDevice", true);
    int (*target)(int) = &TargetImport;
    void* slot = blackwall::TraceImportResolution("kernel32.dll", "CreateFileW", "hle",
                                                  reinterpret_cast<void*>(target));
    CHECK(slot == reinterpret_cast<void*>(target));

    const blackwall::BootTraceSnapshot snapshot = blackwall::ReadBootTrace();
    CHECK(snapshot.files_opened == 0);
    CHECK(snapshot.imports_resolved == 0);
    CHECK(snapshot.calls == 0);
    CHECK(snapshot.shim_files_opened == 0);
    CHECK(snapshot.delay_loads_resolved == 0);
    CHECK(snapshot.last_file.empty());
    CHECK(snapshot.last_shim_file.empty());
    CHECK(snapshot.last_delay_load.empty());
    CHECK(snapshot.last_import.empty());
    CHECK(snapshot.last_call.empty());
    CHECK(blackwall::FormatBootTrace().empty());
}

// The two blind spots stage F53 closed: a shim's own open and a delay-load
// resolution. Both are kept apart from the host file and static import counts,
// because a reader needs to know which of the two a run stopped in.
void TestShimOpenAndDelayLoadAreRecorded() {
    RearmTrace();

    blackwall::RecordBootShimFileOpened("dstorage-xvd", std::string("G:\\xvd\\megapack.xvd"),
                                        true, 0u);
    blackwall::RecordBootShimFileOpened("dstorage", std::wstring(L"G:\\data\\missing.pak"), false,
                                        2u);
    blackwall::RecordBootDelayLoad("d3d12_xs.dll", "D3D12CreateDevice", true);
    blackwall::RecordBootDelayLoad("xgameruntime.dll", "XGameRuntimeInitialize", false);

    const blackwall::BootTraceSnapshot snapshot = blackwall::ReadBootTrace();
    CHECK(snapshot.readable);
    CHECK(snapshot.shim_files_opened == 2);
    CHECK(snapshot.delay_loads_resolved == 2);
    // The last of each is what a reader sees first, and the wide overload goes
    // through the same conversion the file hooks use.
    CHECK(snapshot.last_shim_file == "G:\\data\\missing.pak");
    CHECK(snapshot.last_shim_file_origin == "dstorage");
    CHECK_CONTAINS(snapshot.last_shim_file_status, "failed");
    CHECK(snapshot.last_shim_file_ms >= 0.0);
    CHECK(snapshot.last_delay_load == "xgameruntime.dll!XGameRuntimeInitialize");
    CHECK(snapshot.last_delay_load_status == "unresolved");
    CHECK(snapshot.last_delay_load_ms >= 0.0);
    // A shim's open is not a host open, and a delay-load is not a static
    // import: neither is folded into the other pair of counters.
    CHECK(snapshot.files_opened == 0);
    CHECK(snapshot.imports_resolved == 0);

    const std::string text = blackwall::FormatBootTrace();
    CHECK_CONTAINS(text, "shim opens:");
    CHECK_CONTAINS(text, "G:\\data\\missing.pak");
    CHECK_CONTAINS(text, "[dstorage]");
    CHECK_CONTAINS(text, "delay-loads:");
    CHECK_CONTAINS(text, "xgameruntime.dll!XGameRuntimeInitialize");
    CHECK_CONTAINS(text, "[unresolved]");

    // Arming the trace again starts the new fields empty as well.
    RearmTrace();
    const blackwall::BootTraceSnapshot cleared = blackwall::ReadBootTrace();
    CHECK(cleared.shim_files_opened == 0);
    CHECK(cleared.delay_loads_resolved == 0);
    CHECK(cleared.last_shim_file.empty());
    CHECK(cleared.last_delay_load.empty());
    CHECK(blackwall::FormatBootTrace().empty());
}

void TestRecordsTheThreeObservations() {
    RearmTrace();
    CHECK(blackwall::BootTraceEnabled());

    blackwall::RecordBootFileOpened(std::string("G:\\data\\megapack.rpf"), false, 2u);
    blackwall::RecordBootFileOpened(std::wstring(L"G:\\data\\textures.rpf"), true, 0u);
    int (*target)(int) = &TargetImport;
    blackwall::TraceImportResolution("libHttpClient.GDK", "HCHttpCallCreate", "stub",
                                     reinterpret_cast<void*>(target));

    const blackwall::BootTraceSnapshot snapshot = blackwall::ReadBootTrace();
    CHECK(snapshot.readable);
    CHECK(snapshot.files_opened == 2);
    CHECK(snapshot.imports_resolved == 1);
    CHECK(snapshot.last_file == "G:\\data\\textures.rpf");
    CHECK(snapshot.last_file_status == "opened");
    // The narrow overload is the one a package drive hands over in UTF-8, and
    // the wide one goes through the same conversion the file hooks use.
    CHECK(snapshot.last_file_ms >= 0.0);
    CHECK(snapshot.last_import == "libHttpClient.GDK!HCHttpCallCreate");
    CHECK(snapshot.last_import_route == "stub");
    CHECK(snapshot.last_import_ms >= 0.0);

    blackwall::RecordBootFileOpened(std::string("G:\\data\\missing.rpf"), false, 3u);
    const blackwall::BootTraceSnapshot failed = blackwall::ReadBootTrace();
    CHECK(failed.last_file == "G:\\data\\missing.rpf");
    CHECK_CONTAINS(failed.last_file_status, "failed");
    CHECK_CONTAINS(failed.last_file_status, "3");
}

#if defined(_WIN32)

// The shim-open hook at the call site: the trace is armed and the built
// DirectStorage shim is asked for a file that is there and one that is not. What
// is recorded is what the shim recorded, not what this test passed to the
// recorder.
void TestDstorageShimOpenIsRecorded() {
    RearmTrace();
    uint64_t factory = 0;
    CHECK(DStorageGetFactory(&factory) == 0);

    uint64_t file = 0;
    CHECK(DStorageOpenFile(factory, "G:\\data\\not-there.rpf", &file) != 0);
    blackwall::BootTraceSnapshot snapshot = blackwall::ReadBootTrace();
    CHECK(snapshot.shim_files_opened == 1);
    CHECK(snapshot.last_shim_file == "G:\\data\\not-there.rpf");
    CHECK(snapshot.last_shim_file_origin == "dstorage");
    CHECK_CONTAINS(snapshot.last_shim_file_status, "failed");

    // A file that is there is recorded as opened. The temporary name is the
    // runner's own, so nothing here touches the title's data.
    const std::string path = TempPath("blackwall_boot_trace_open.bin");
    CHECK(!path.empty());
    std::FILE* file_handle = std::fopen(path.c_str(), "wb");
    CHECK(file_handle != nullptr);
    if (file_handle) {
        std::fclose(file_handle);
    }
    CHECK(DStorageOpenFile(factory, path.c_str(), &file) == 0);
    snapshot = blackwall::ReadBootTrace();
    CHECK(snapshot.shim_files_opened == 2);
    CHECK(snapshot.last_shim_file == path);
    CHECK(snapshot.last_shim_file_status == "opened");
    if (file != 0) {
        DStorageCloseFile(file);
    }
    std::remove(path.c_str());
    DStorageDestroyFactory(factory);
    blackwall::SetBootTraceEnabled(false);
}

#endif  // _WIN32

// The thunk is only built where the loader runs: Windows x64 has the code page
// to build it in, and the other hosts record the resolution and leave the slot
// alone.
#if defined(_WIN32)

void TestTracedSlotReachesTheImportAndRecordsTheCall() {
    RearmTrace();
    int (*target)(int) = &TargetImport;
    void* slot = blackwall::TraceImportResolution("d3d12_xs.dll", "D3D12CreateDevice", "hle",
                                                  reinterpret_cast<void*>(target));
    CHECK(slot != nullptr);
    CHECK(slot != reinterpret_cast<void*>(target));

    CHECK(blackwall::ReadBootTrace().calls == 0);
    CHECK(blackwall::ReadBootTrace().last_call.empty());

    // The thunk touches no register, no flag and not the stack, so calling it
    // through the slot is calling the import: same argument in, same answer out.
    auto call = reinterpret_cast<int (*)(int)>(slot);
    CHECK(call(0) == kTargetAnswer);
    CHECK(call(8) == 8 + kTargetAnswer);

    const blackwall::BootTraceSnapshot snapshot = blackwall::ReadBootTrace();
    CHECK(snapshot.calls == 2);
    CHECK(snapshot.last_call == "d3d12_xs.dll!D3D12CreateDevice");
}

void TestDifferentImportsRecordDifferentCalls() {
    RearmTrace();
    int (*target)(int) = &TargetImport;
    void* first = blackwall::TraceImportResolution("kernel32.dll", "CreateFileW", "hle",
                                                   reinterpret_cast<void*>(target));
    void* second = blackwall::TraceImportResolution("xmem.dll", "XMemAllocate", "host",
                                                    reinterpret_cast<void*>(target));
    CHECK(first != nullptr && second != nullptr && first != second);

    auto call_first = reinterpret_cast<int (*)(int)>(first);
    auto call_second = reinterpret_cast<int (*)(int)>(second);
    CHECK(call_first(1) == 1 + kTargetAnswer);
    CHECK(blackwall::ReadBootTrace().last_call == "kernel32.dll!CreateFileW");
    CHECK(call_second(1) == 1 + kTargetAnswer);
    CHECK(blackwall::ReadBootTrace().last_call == "xmem.dll!XMemAllocate");
    CHECK(blackwall::ReadBootTrace().calls == 2);
}

#endif  // _WIN32

void TestFormatting() {
    RearmTrace();
    CHECK(blackwall::FormatBootTrace().empty());
    blackwall::RecordBootFileOpened(std::string("G:\\data\\patch.rpf"), true, 0u);
    blackwall::TraceImportResolution("xgameruntime.dll", "XGameRuntimeInitialize", "host", nullptr);

    const std::string text = blackwall::FormatBootTrace();
    CHECK_CONTAINS(text, "[Blackwall][boot-trace]");
    CHECK_CONTAINS(text, "files opened:");
    CHECK_CONTAINS(text, "G:\\data\\patch.rpf");
    CHECK_CONTAINS(text, "[opened]");
    CHECK_CONTAINS(text, "imports resolved:");
    // A resolution with no address is not something to bind a thunk to: the
    // import is still recorded, and no slot is invented for it.
    CHECK_CONTAINS(text, "xgameruntime.dll!XGameRuntimeInitialize");
    CHECK_CONTAINS(text, "routed calls:");
    CHECK(!text.empty() && text.back() == '\n');
}

void TestArmingAgainStartsEmpty() {
    RearmTrace();
    blackwall::RecordBootFileOpened(std::string("G:\\data\\a.rpf"), true, 0u);
    CHECK(blackwall::ReadBootTrace().files_opened == 1);
    blackwall::SetBootTraceEnabled(false);
    blackwall::SetBootTraceEnabled(true);
    const blackwall::BootTraceSnapshot snapshot = blackwall::ReadBootTrace();
    CHECK(snapshot.files_opened == 0);
    CHECK(snapshot.last_file.empty());
}

#if defined(_WIN32)

// The child: arm the trace, let it record one open, then fault with the
// reporter installed. What the parent reads is the block the filter wrote.
int RunTracedCrashChild() {
    blackwall::SetBootTraceEnabled(true);
    blackwall::RecordBootFileOpened(std::string("G:\\data\\child.rpf"), true, 0u);
    blackwall::InstallCrashReporter("traced crash child");
    volatile int* nothing = nullptr;
    *nothing = 1;  // ACCESS_VIOLATION, unhandled
    return 0;
}

std::string TempPath(const char* name) {
    char dir[MAX_PATH] = {};
    const DWORD length = GetTempPathA(MAX_PATH, dir);
    if (length == 0 || length >= MAX_PATH) {
        return std::string();
    }
    return std::string(dir) + name;
}

std::string ReadFileText(const std::string& path) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) {
        return std::string();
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

bool RunChildToStderr(const std::string& exe, const std::string& stderr_path, std::string* out) {
    SECURITY_ATTRIBUTES inheritable = {};
    inheritable.nLength = sizeof(inheritable);
    inheritable.bInheritHandle = TRUE;
    HANDLE file = CreateFileA(stderr_path.c_str(), GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    STARTUPINFOA info = {};
    info.cb = sizeof(info);
    info.dwFlags = STARTF_USESTDHANDLES;
    info.hStdOutput = file;
    info.hStdError = file;
    info.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION process = {};
    std::string command = "\"" + exe + "\" --traced-crash-child";
    const BOOL created = CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr,
                                        nullptr, &info, &process);
    CloseHandle(file);
    if (!created) {
        return false;
    }
    WaitForSingleObject(process.hProcess, 60000);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    *out = ReadFileText(stderr_path);
    return true;
}

void TestTracedChildCrashReport() {
    char exe[MAX_PATH] = {};
    CHECK(GetModuleFileNameA(nullptr, exe, MAX_PATH) > 0);
    const std::string stderr_path = TempPath("blackwall_boot_trace_test.txt");
    CHECK(!stderr_path.empty());
    std::string text;
    CHECK(RunChildToStderr(exe, stderr_path, &text));
    // One block, in the order a reader needs it: what faulted, then what the
    // run was doing.
    CHECK_CONTAINS(text, "[Blackwall][crash] traced crash child");
    CHECK_CONTAINS(text, "ACCESS_VIOLATION");
    CHECK_CONTAINS(text, "[Blackwall][boot-trace]");
    CHECK_CONTAINS(text, "G:\\data\\child.rpf");
    std::remove(stderr_path.c_str());
}

// Issue #624: the fixed-buffer read the crash evidence writer calls must never
// wait on the shared module page lock. A fault inside a recorder call leaves
// that lock held on the faulting thread itself, so the read is a try-lock: the
// snapshot comes back at once with `readable` false instead of spinning.
void TestFixedReadDoesNotWaitOnSharedLock() {
    RearmTrace();
    blackwall::BootTraceFixedSnapshot snapshot;
    blackwall::ReadBootTraceFixed(&snapshot);
    CHECK(snapshot.readable);

    const std::wstring name =
        L"Local\\BlackwallBootTrace-" + std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
    CHECK(mapping != nullptr);
    if (mapping == nullptr) return;
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LONG));
    CHECK(view != nullptr);
    if (view == nullptr) {
        CloseHandle(mapping);
        return;
    }
    // The first member of the shared page is the lock; hold it as a writer
    // inside a recorder call would.
    volatile LONG* lock = static_cast<volatile LONG*>(view);
    InterlockedExchange(lock, 1);
    const ULONGLONG start = GetTickCount64();
    blackwall::ReadBootTraceFixed(&snapshot);
    const ULONGLONG elapsed = GetTickCount64() - start;
    InterlockedExchange(lock, 0);
    CHECK(!snapshot.readable);
    CHECK(elapsed < 1000);
    UnmapViewOfFile(view);
    CloseHandle(mapping);
}

#endif  // _WIN32

void TestCrashReportCarriesTheTrace() {
    blackwall::SetBootTraceEnabled(false);
    const std::string plain = blackwall::FormatCrashReport("a run with the switch off", nullptr);
    CHECK_CONTAINS(plain, "[Blackwall][crash] a run with the switch off");
    CHECK_CONTAINS_NOT(plain, "[Blackwall][boot-trace]");

    blackwall::SetBootTraceEnabled(true);
    blackwall::RecordBootFileOpened(std::string("G:\\data\\late.rpf"), true, 0u);
    const std::string traced = blackwall::FormatCrashReport("a run with the switch on", nullptr);
    CHECK_CONTAINS(traced, "[Blackwall][crash] a run with the switch on");
    CHECK_CONTAINS(traced, "[Blackwall][boot-trace]");
    CHECK_CONTAINS(traced, "G:\\data\\late.rpf");
    // Issue #774: the crash report's fixed path renders the same boot-trace
    // block FormatBootTrace answers.
    CHECK(traced.find(blackwall::FormatBootTrace()) != std::string::npos);
    // The report is one block: the trace follows the symbolized body, and the
    // context line stays the first line.
    CHECK(traced.compare(0, 20, "[Blackwall][crash] a") == 0);
}

}  // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    if (argc > 1 && std::strcmp(argv[1], "--traced-crash-child") == 0) {
        return RunTracedCrashChild();
    }
#else
    (void)argc;
    (void)argv;
#endif
    TestSwitchOffRecordsNothing();
    TestRecordsTheThreeObservations();
    TestShimOpenAndDelayLoadAreRecorded();
#if defined(_WIN32)
    TestDstorageShimOpenIsRecorded();
#endif
#if defined(_WIN32)
    TestTracedSlotReachesTheImportAndRecordsTheCall();
    TestDifferentImportsRecordDifferentCalls();
#endif
    TestFormatting();
    TestArmingAgainStartsEmpty();
    TestCrashReportCarriesTheTrace();
#if defined(_WIN32)
    TestTracedChildCrashReport();
    TestFixedReadDoesNotWaitOnSharedLock();
#endif
    blackwall::SetBootTraceEnabled(false);

    if (g_failures != 0) {
        std::fprintf(stderr, "[boot-trace] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[boot-trace] all checks passed\n");
    return 0;
}
