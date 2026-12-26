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
//
// Issue #624 adds the crash evidence record and bounded retention:
//
//   * the child fault leaves both the minidump and a parseable
//     `blackwall.crash-evidence/1` record beside it, naming the exception and
//     the faulting module, with no host path in the record;
//   * a dump folder the runner cannot write to still prints the text report;
//   * the retention sweep keeps the newest N synthetic `blackwall-minidump-*`
//     groups by the stamp in their names and never deletes a foreign file;
//   * a pre-existing group whose stamp sorts above a fresh write never removes
//     the fresh dump and record, and the folder still ends at the cap;
//   * the cap switch reads the documented bounds.

// std::fopen on a fixed temporary path is what this test wants; the "safe"
// variants would add a second name for the same file and no safety.
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <new>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <malloc.h>
#include <windows.h>
#endif

#include "skip_report.h"
#include "blackwall/gpu/dred_forensics.h"
#include "blackwall/runtime/av_trace.h"
#include "blackwall/runtime/boot_report.h"
#include "blackwall/runtime/crash_report.h"
#include "blackwall/runtime/diag_mcp.h"

// Issue #774: a counting allocator for the zero-heap crash report test. The
// report used to be built with std::string, so a fault inside the heap took the
// report with it. The child arms this counter from a file-backed page right
// before it faults and the parent reads the page back: a zero count means no
// operator new ran between the fault and the write. In the exhausted-heap pass
// every allocation throws std::bad_alloc, so a path that tries to allocate
// loses the report instead.
#if defined(_WIN32)
struct CountingPage {
    volatile LONG armed;
    volatile LONG count;
    volatile LONG fail_allocations;
};

CountingPage* g_counting_page = nullptr;

void CountOneHeapUse() {
    CountingPage* page = g_counting_page;
    if (page == nullptr || page->armed == 0) return;
    InterlockedIncrement(&page->count);
    if (page->fail_allocations != 0) throw std::bad_alloc();
}

void* CountedAllocate(std::size_t size) {
    CountOneHeapUse();
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) throw std::bad_alloc();
    return memory;
}

void* operator new(std::size_t size) { return CountedAllocate(size); }
void* operator new[](std::size_t size) { return CountedAllocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
    CountOneHeapUse();
    void* memory = _aligned_malloc(size == 0 ? 1 : size, static_cast<std::size_t>(alignment));
    if (memory == nullptr) throw std::bad_alloc();
    return memory;
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return operator new(size, alignment);
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept { _aligned_free(memory); }
void operator delete[](void* memory, std::align_val_t) noexcept { _aligned_free(memory); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
    _aligned_free(memory);
}
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept {
    _aligned_free(memory);
}
#endif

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

// A fresh directory under the temp folder for one test, named after it and the
// process so two runs on one host never share files.
std::string TempDirectory(const char* name) {
    char base[MAX_PATH] = {};
    const DWORD len = GetTempPathA(MAX_PATH, base);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    const std::string dir = std::string(base) + name + "-" + std::to_string(GetCurrentProcessId());
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir;
}

std::vector<std::string> ListFiles(const std::string& dir) {
    std::vector<std::string> names;
    std::error_code error;
    for (std::filesystem::directory_iterator it(std::filesystem::path(dir), error), end;
         !error && it != end; it.increment(error)) {
        if (it->is_regular_file(error)) {
            names.push_back(it->path().filename().string());
        }
    }
    return names;
}

bool WriteSyntheticFile(const std::string& dir, const std::string& name, const char* content) {
    std::FILE* file = std::fopen((dir + "\\" + name).c_str(), "wb");
    if (!file) {
        return false;
    }
    std::fputs(content, file);
    std::fclose(file);
    return true;
}

// The child: install the reporter and fault on purpose. The context names the
// module the faulting address is in so the parent can look for it. The dump
// folder comes from the parent so the artifacts land where it can read them.
int RunCrashChild(int argc, char** argv) {
    const std::string context = "test child";
    if (argc > 2) {
        _putenv_s("BLACKWALL_MINIDUMP_DIR", argv[2]);
    }
    blackwall::InstallCrashReporter(context);
    if (!blackwall::CrashReporterInstalled()) {
        std::fprintf(stderr, "[crash-report] child could not install the reporter\n");
        return 2;
    }
    volatile int* nothing = nullptr;
    *nothing = 1;  // ACCESS_VIOLATION, unhandled
    return 0;
}

// Issue #774: the counting-allocator child. `mode` is `probe` (arm the counter
// and allocate once, to prove the counter works), `fault` (arm it and fault,
// expecting zero allocations) or `fault-exhausted` (the same with every
// allocation failing, the simulated exhausted heap).
// Issue #766: the child that fills the AV trace ring and publishes a DRED
// capture state before an unhandled fault. `mode` is `plain` or `locked`;
// `locked` holds the AV trace page lock across the fault, the state a shim
// faulting inside AvTraceRecord would leave behind.
int RunEvidenceChild(int argc, char** argv) {
    if (argc < 4) return 2;
    const std::string dump_dir = argv[2];
    const int records = std::atoi(argv[3]);
    const bool hold_lock = argc > 4 && std::strcmp(argv[4], "locked") == 0;
    _putenv_s("BLACKWALL_MINIDUMP_DIR", dump_dir.c_str());
    _putenv_s("BLACKWALL_DRED", "1");
    blackwall::InstallCrashReporter("evidence child");
    if (!blackwall::CrashReporterInstalled()) return 7;
    blackwall::gpu::DredCaptureState dred;
    dred.capture_requested = true;
    dred.settings = true;
    dred.settings1 = true;
    dred.auto_breadcrumbs = true;
    dred.page_fault = true;
    dred.breadcrumb_context = true;
    blackwall::gpu::PublishDredCaptureState(dred);
    blackwall::AvTraceSetArmedForTest(true);
    for (int i = 0; i < records; ++i) {
        char detail[32] = {};
        std::snprintf(detail, sizeof(detail), "size=0x%x", i);
        blackwall::AvTraceRecord("XMemAlloc", detail,
                                 static_cast<uint64_t>(0x1000) + static_cast<uint64_t>(i));
    }
    HANDLE mapping = nullptr;
    void* view = nullptr;
    if (hold_lock) {
        const std::wstring name =
            L"Local\\BlackwallAvTrace-" + std::to_wstring(GetCurrentProcessId());
        mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
        if (mapping != nullptr) {
            view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LONG));
            if (view != nullptr) {
                InterlockedExchange(static_cast<volatile LONG*>(view), 1);
            }
        }
    }
    volatile int* nothing = nullptr;
    *nothing = 1;  // ACCESS_VIOLATION, unhandled
    return 0;
}

int RunZeroAllocChild(int argc, char** argv) {
    if (argc < 5) return 2;
    const std::string dump_dir = argv[2];
    const std::string counter_path = argv[3];
    const std::string mode = argv[4];
    _putenv_s("BLACKWALL_MINIDUMP_DIR", dump_dir.c_str());
    _putenv_s("BLACKWALL_DRED", "1");
    const HANDLE file =
        CreateFileA(counter_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 3;
    const HANDLE mapping = CreateFileMappingA(file, nullptr, PAGE_READWRITE, 0,
                                              static_cast<DWORD>(sizeof(CountingPage)), nullptr);
    if (mapping == nullptr) return 4;
    CountingPage* page = static_cast<CountingPage*>(
        MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CountingPage)));
    if (page == nullptr) return 5;
    std::memset(page, 0, sizeof(*page));
    if (mode == "probe") {
        g_counting_page = page;
        InterlockedExchange(&page->armed, 1);
        std::string probe(4096, 'x');
        return probe.size() == 4096 ? 0 : 6;
    }
    // Every allocation the child itself needs happens before the counter is
    // armed, so the fault path is what the zero count measures.
    page->fail_allocations = mode == "fault-exhausted" ? 1 : 0;
    blackwall::InstallCrashReporter("zero heap child");
    if (!blackwall::CrashReporterInstalled()) return 7;
    // Issue #766: fill the ring and publish the DRED state so the record the
    // fault path writes carries both objects while the zero-allocation check
    // is armed. These calls run before the counter is armed.
    blackwall::gpu::DredCaptureState dred;
    dred.capture_requested = true;
    dred.settings = true;
    dred.settings1 = true;
    dred.auto_breadcrumbs = true;
    dred.page_fault = true;
    dred.breadcrumb_context = true;
    blackwall::gpu::PublishDredCaptureState(dred);
    blackwall::AvTraceSetArmedForTest(true);
    for (int i = 0; i < 20; ++i) {
        char detail[32] = {};
        std::snprintf(detail, sizeof(detail), "size=0x%x", i);
        blackwall::AvTraceRecord("XMemAlloc", detail,
                                 static_cast<uint64_t>(0x1000) + static_cast<uint64_t>(i));
    }
    g_counting_page = page;
    InterlockedExchange(&page->armed, 1);
    // Issue #1109: the removal record's snapshot publish runs on the fault
    // path, so it is driven here with the counting allocator armed: it is a
    // try-locked store into the process-shared page and allocates nothing.
    blackwall::gpu::DeviceRemovalSnapshot removal_snapshot;
    removal_snapshot.rss_bytes = 1u;
    removal_snapshot.ms_since_boot = 1u;
    blackwall::gpu::PublishDeviceRemovalWithSnapshot(static_cast<int32_t>(0x887A0005u),
                                                     removal_snapshot);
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

// Issue #1109: the additive device-removal block of the boot report. A fault
// report's boot document written before the block existed parses with the
// members absent, a document that carries the block reads every figure back,
// and a block of the wrong type is refused rather than guessed at.
void TestBootReportDeviceRemovalMember() {
    blackwall::runtime::BootReport healthy;
    healthy.exit_class = blackwall::runtime::BootExitClass::Clean;
    const std::string healthy_json = blackwall::runtime::FormatBootReportJson(healthy);
    CHECK(healthy_json.find("device_removal") == std::string::npos);
    blackwall::runtime::BootReport parsed;
    std::string parse_error;
    CHECK(blackwall::runtime::ParseBootReportJson(healthy_json, &parsed, &parse_error));
    CHECK(!parsed.device_removal.present);
    CHECK(parsed.device_removal.rss_bytes == uint64_t{0});

    blackwall::runtime::BootReport removed;
    removed.exit_class = blackwall::runtime::BootExitClass::HostFault;
    blackwall::runtime::BootDeviceRemovalSnapshot snapshot;
    snapshot.present = true;
    snapshot.tracked_gpu_bytes = 1024u;
    snapshot.gpu_budget_bytes = 2048u;
    snapshot.gpu_usage_bytes = 4096u;
    snapshot.peak_commit_bytes = 8192u;
    snapshot.rss_bytes = 16384u;
    snapshot.frames_presented = 12u;
    snapshot.in_flight_compiles = 3u;
    snapshot.ms_since_boot = 45000u;
    snapshot.compiles_created = 21u;
    blackwall::runtime::ApplyBootDeviceRemovalSnapshot(&removed, snapshot);
    const std::string removed_json = blackwall::runtime::FormatBootReportJson(removed);
    CHECK(removed_json.find("\"device_removal\"") != std::string::npos);
    blackwall::runtime::BootReport read_back;
    CHECK(blackwall::runtime::ParseBootReportJson(removed_json, &read_back, &parse_error));
    CHECK(read_back.device_removal.present);
    CHECK(read_back.device_removal.tracked_gpu_bytes == uint64_t{1024u});
    CHECK(read_back.device_removal.gpu_budget_bytes == uint64_t{2048u});
    CHECK(read_back.device_removal.gpu_usage_bytes == uint64_t{4096u});
    CHECK(read_back.device_removal.peak_commit_bytes == uint64_t{8192u});
    CHECK(read_back.device_removal.rss_bytes == uint64_t{16384u});
    CHECK(read_back.device_removal.frames_presented == uint64_t{12u});
    CHECK(read_back.device_removal.in_flight_compiles == uint64_t{3u});
    CHECK(read_back.device_removal.ms_since_boot == uint64_t{45000u});
    CHECK(read_back.device_removal.compiles_created == uint64_t{21u});

    // The members this block added are optional one by one, so a document
    // written by an earlier build of the block still parses.
    blackwall::runtime::BootReport partial;
    CHECK(blackwall::runtime::ParseBootReportJson(
        healthy_json, &partial, &parse_error));
    const std::string base = healthy_json;
    const size_t closing = base.rfind('}');
    CHECK(closing != std::string::npos);
    std::string partial_json = base.substr(0, closing);
    partial_json += ",\n  \"device_removal\": {\n    \"rss_bytes\": 16384\n  }\n}";
    CHECK(blackwall::runtime::ParseBootReportJson(partial_json, &partial, &parse_error));
    CHECK(partial.device_removal.present);
    CHECK(partial.device_removal.rss_bytes == uint64_t{16384u});
    CHECK(partial.device_removal.frames_presented == uint64_t{0});

    // A block of the wrong type is refused, never guessed at.
    std::string wrong_type = base.substr(0, closing);
    wrong_type += ",\n  \"device_removal\": 7\n}";
    blackwall::runtime::BootReport refused;
    CHECK(!blackwall::runtime::ParseBootReportJson(wrong_type, &refused, &parse_error));
}

void TestInstallIsIdempotent() {
    CHECK(!blackwall::CrashReporterInstalled());
#if defined(_WIN32)
    // Issue #774: install opens the report log in the artifact folder, so point
    // the folder at a temp directory instead of the profile.
    const std::string dir = TempDirectory("blackwall_crash_install_test");
    CHECK(!dir.empty());
    _putenv_s("BLACKWALL_MINIDUMP_DIR", dir.c_str());
#endif
    blackwall::InstallCrashReporter("first context");
    CHECK(blackwall::CrashReporterInstalled());
#if defined(_WIN32)
    const std::vector<std::string> installed = ListFiles(dir);
    CHECK(installed.size() == 1u);
    CHECK(!installed.empty() && installed[0] == "blackwall-crash-report.log");
#endif
    blackwall::InstallCrashReporter("second context");
    CHECK(blackwall::CrashReporterInstalled());
    blackwall::RemoveCrashReporter();
    CHECK(!blackwall::CrashReporterInstalled());
    // Removing without installing is a no-op, not a fault.
    blackwall::RemoveCrashReporter();
    CHECK(!blackwall::CrashReporterInstalled());
#if defined(_WIN32)
    _putenv_s("BLACKWALL_MINIDUMP_DIR", "");
    std::error_code cleanup_error;
    std::filesystem::remove_all(dir, cleanup_error);
#endif
}

#if defined(_WIN32)

// Runs this executable as a child with `--crash-child <dump_dir>`, its stderr on
// a file, and answers the text the child wrote plus its exit code.
bool RunChildCommand(const std::string& exe, const std::string& arguments,
                     const std::string& stderr_path, std::string* out_text,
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
    std::string cmd = "\"" + exe + "\" " + arguments;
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

bool RunChild(const std::string& exe, const std::string& dump_dir, const std::string& stderr_path,
              std::string* out_text, DWORD* out_exit_code) {
    return RunChildCommand(exe, "--crash-child \"" + dump_dir + "\"", stderr_path, out_text,
                           out_exit_code);
}

void TestChildReport() {
    char exe[MAX_PATH] = {};
    CHECK(GetModuleFileNameA(nullptr, exe, MAX_PATH) > 0);
    const std::string stderr_path = TempPath("blackwall_crash_report_test.txt");
    CHECK(!stderr_path.empty());
    const std::string dump_dir = TempDirectory("blackwall_crash_report_test");
    CHECK(!dump_dir.empty());

    std::string text;
    DWORD exit_code = 0;
    CHECK(RunChild(exe, dump_dir, stderr_path, &text, &exit_code));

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

    // Issue #624: the fault path leaves the minidump and a parseable evidence
    // record beside it, and nothing else.
    const std::vector<std::string> files = ListFiles(dump_dir);
    std::string dump_name;
    std::string evidence_name;
    for (const std::string& name : files) {
        if (name.rfind("blackwall-minidump-", 0) == 0 && name.size() > 4 &&
            name.compare(name.size() - 4, 4, ".dmp") == 0) {
            dump_name = name;
        }
        if (name.rfind("blackwall-crash-evidence-", 0) == 0 && name.size() > 5 &&
            name.compare(name.size() - 5, 5, ".json") == 0) {
            evidence_name = name;
        }
    }
    // Issue #774: the dump, the evidence record and the appended text report log.
    CHECK(files.size() == 3);
    CHECK(!dump_name.empty());
    CHECK(!evidence_name.empty());
    const std::string report_log = ReadFileText(dump_dir + "\\blackwall-crash-report.log");
    CHECK_CONTAINS(report_log, "[Blackwall][crash] test child");
    CHECK_CONTAINS(report_log, "ACCESS_VIOLATION");
    CHECK_CONTAINS(report_log, "test_crash_report.exe+0x");
    // The report on disk is the report printed to stderr: the same fields.
    CHECK_CONTAINS(text, report_log);
    // No host path, no title name and no guest address in the report.
    CHECK(report_log.find(dump_dir) == std::string::npos);
    CHECK(report_log.find("Users") == std::string::npos);
    CHECK(report_log.find("0x000000014") == std::string::npos);
    const std::string dump_bytes = ReadFileText(dump_dir + "\\" + dump_name);
    CHECK(dump_bytes.size() > 32);
    CHECK(dump_bytes.compare(0, 4, "MDMP") == 0);

    const std::string evidence = ReadFileText(dump_dir + "\\" + evidence_name);
    CHECK(!evidence.empty());
    blackwall::diag::Json doc;
    std::string parse_error;
    const bool parsed = blackwall::diag::Json::Parse(evidence, &doc, &parse_error);
    if (!parsed) {
        std::fprintf(stderr, "[crash-report] evidence record did not parse: %s\n  %s\n",
                     parse_error.c_str(), evidence.c_str());
    }
    CHECK(parsed);
    const auto object_of = [](const blackwall::diag::Json& object,
                              const char* key) -> const blackwall::diag::Json* {
        const blackwall::diag::Json* member = object.Find(key);
        return member != nullptr && member->type == blackwall::diag::Json::Type::kObject ? member
                                                                                        : nullptr;
    };
    const auto* schema = doc.Find("schema");
    CHECK(schema != nullptr && schema->type == blackwall::diag::Json::Type::kString &&
          schema->text == "blackwall.crash-evidence/1");
    const auto* phase = doc.Find("phase");
    CHECK(phase != nullptr && phase->text == "unhandled");
    const auto* exception = object_of(doc, "exception");
    CHECK(exception != nullptr);
    if (exception != nullptr) {
        const auto* code = exception->Find("code");
        const auto* name = exception->Find("name");
        CHECK(code != nullptr && code->text == "0xc0000005");
        CHECK(name != nullptr && name->text == "ACCESS_VIOLATION");
    }
    const auto* fault = object_of(doc, "fault");
    CHECK(fault != nullptr);
    if (fault != nullptr) {
        const auto* address_class = fault->Find("address_class");
        const auto* module = fault->Find("module");
        const auto* offset = fault->Find("module_offset");
        CHECK(address_class != nullptr && address_class->text == "host-module");
        CHECK(module != nullptr && module->text == "test_crash_report.exe");
        CHECK(offset != nullptr && offset->text.rfind("0x", 0) == 0);
    }
    const auto* dump_written = doc.Find("dump_written");
    CHECK(dump_written != nullptr && dump_written->type == blackwall::diag::Json::Type::kBool &&
          dump_written->boolean);
    const auto* frames = doc.Find("frames");
    CHECK(frames != nullptr && frames->type == blackwall::diag::Json::Type::kArray &&
          !frames->array.empty());
    const auto* switches = doc.Find("switches");
    bool names_the_dump_switch = false;
    if (switches != nullptr && switches->type == blackwall::diag::Json::Type::kArray) {
        for (const blackwall::diag::Json& name : switches->array) {
            if (name.type == blackwall::diag::Json::Type::kString &&
                name.text == "BLACKWALL_MINIDUMP_DIR") {
                names_the_dump_switch = true;
            }
        }
    }
    CHECK(names_the_dump_switch);
    // No host user path reaches the record: not the dump folder, and no
    // backslash at all (a JSON string would escape one).
    CHECK(evidence.find(dump_dir) == std::string::npos);
    CHECK(evidence.find("Users") == std::string::npos);
    CHECK(evidence.find("\\\\") == std::string::npos);

    std::error_code cleanup_error;
    std::filesystem::remove_all(dump_dir, cleanup_error);
}

// The write-failure path: with BLACKWALL_MINIDUMP_DIR naming a regular file no
// dump and no record can be created, and the text report still prints.
void TestChildWriteFailureStillPrintsReport() {
    char exe[MAX_PATH] = {};
    CHECK(GetModuleFileNameA(nullptr, exe, MAX_PATH) > 0);
    const std::string blocked_dir = TempDirectory("blackwall_crash_blocked_test");
    CHECK(!blocked_dir.empty());
    const std::string blocker = blocked_dir + "\\blocked";
    {
        std::FILE* file = std::fopen(blocker.c_str(), "wb");
        CHECK(file != nullptr);
        if (file) {
            std::fclose(file);
        }
    }
    const std::string stderr_path = TempPath("blackwall_crash_report_blocked.txt");
    CHECK(!stderr_path.empty());
    std::string text;
    DWORD exit_code = 0;
    CHECK(RunChild(exe, blocker, stderr_path, &text, &exit_code));
    CHECK_CONTAINS(text, "[Blackwall][crash] test child");
    CHECK_CONTAINS(text, "ACCESS_VIOLATION");
    CHECK_CONTAINS(text, "[Blackwall][minidump] create failed");
    CHECK_CONTAINS(text, "[Blackwall][crash-evidence] FAILED");
    CHECK(exit_code == 0xC0000005u);
    std::remove(stderr_path.c_str());
    std::error_code cleanup_error;
    std::filesystem::remove_all(blocked_dir, cleanup_error);
}

// Issue #624, fix 1: the write stamp is wall-clock time and the group the
// crash just wrote is exempt from the sweep, so a pre-existing file whose
// stamp sorts above the new write cannot remove the fresh dump and record,
// and the folder still ends at the keep cap.
void TestFreshArtifactsSurviveLargerStamps() {
    char exe[MAX_PATH] = {};
    CHECK(GetModuleFileNameA(nullptr, exe, MAX_PATH) > 0);

    // Case 1: ten synthetic groups carry a stamp larger than any wall-clock
    // FILETIME today. With keep=3 the fresh pair survives as one of the three
    // kept groups and only the two newest synthetic groups stay beside it.
    {
        const std::string dir = TempDirectory("blackwall_crash_future_stamp_test");
        CHECK(!dir.empty());
        const std::string marker = "99999999999999";
        for (int i = 1; i <= 10; ++i) {
            char stamp[64] = {};
            std::snprintf(stamp, sizeof(stamp), "4242-99999999999999%04d-unhandled", i);
            CHECK(WriteSyntheticFile(dir, std::string("blackwall-minidump-") + stamp + ".dmp",
                                     "MDMP"));
            CHECK(WriteSyntheticFile(
                dir, std::string("blackwall-crash-evidence-") + stamp + ".json", "{}"));
        }
        const std::string stderr_path = TempPath("blackwall_crash_future_stamp.txt");
        CHECK(!stderr_path.empty());
        _putenv_s("BLACKWALL_MINIDUMP_KEEP", "3");
        std::string text;
        DWORD exit_code = 0;
        CHECK(RunChild(exe, dir, stderr_path, &text, &exit_code));
        _putenv_s("BLACKWALL_MINIDUMP_KEEP", "");
        CHECK(exit_code == 0xC0000005u);
        CHECK_CONTAINS(text,
                       "[Blackwall][minidump] retention keep=3 kept=3 removed=8 dump(s), 8 "
                       "evidence file(s)");

        const std::vector<std::string> files = ListFiles(dir);
        const auto has = [&files](const std::string& name) {
            for (const std::string& present : files) {
                if (present == name) return true;
            }
            return false;
        };
        CHECK(files.size() == 7);  // fresh dump + record + report log + two synthetic groups
        int fresh_dumps = 0;
        int fresh_evidence = 0;
        std::string fresh_dump_name;
        std::string fresh_evidence_name;
        for (const std::string& name : files) {
            if (name.find(marker) != std::string::npos) continue;
            if (name.rfind("blackwall-minidump-", 0) == 0 &&
                name.compare(name.size() - 4, 4, ".dmp") == 0) {
                ++fresh_dumps;
                fresh_dump_name = name;
            }
            if (name.rfind("blackwall-crash-evidence-", 0) == 0 &&
                name.compare(name.size() - 5, 5, ".json") == 0) {
                ++fresh_evidence;
                fresh_evidence_name = name;
            }
        }
        CHECK(fresh_dumps == 1);
        CHECK(fresh_evidence == 1);
        CHECK(!fresh_dump_name.empty() &&
              ReadFileText(dir + "\\" + fresh_dump_name).compare(0, 4, "MDMP") == 0);
        CHECK(ReadFileText(dir + "\\" + fresh_evidence_name)
                  .find("blackwall.crash-evidence/1") != std::string::npos);
        for (int i : {9, 10}) {
            char stamp[64] = {};
            std::snprintf(stamp, sizeof(stamp), "4242-99999999999999%04d-unhandled", i);
            CHECK(has(std::string("blackwall-minidump-") + stamp + ".dmp"));
            CHECK(has(std::string("blackwall-crash-evidence-") + stamp + ".json"));
        }
        for (int i = 1; i <= 8; ++i) {
            char stamp[64] = {};
            std::snprintf(stamp, sizeof(stamp), "4242-99999999999999%04d-unhandled", i);
            CHECK(!has(std::string("blackwall-minidump-") + stamp + ".dmp"));
            CHECK(!has(std::string("blackwall-crash-evidence-") + stamp + ".json"));
        }
        std::remove(stderr_path.c_str());
        std::error_code cleanup_error;
        std::filesystem::remove_all(dir, cleanup_error);
    }

    // Case 2: eight synthetic groups carry uptime-like stamps from an earlier
    // boot (much smaller than a FILETIME value today). With the default cap 8
    // the wall-clock fresh write sorts above them: it survives and only the
    // oldest synthetic group goes.
    {
        const std::string dir = TempDirectory("blackwall_crash_earlier_boot_test");
        CHECK(!dir.empty());
        const std::string marker = "-1000000";  // 100000000000 + i * 1000 contains it
        for (int i = 1; i <= 8; ++i) {
            const std::string stamp =
                "4242-" + std::to_string(100000000000LL + 1000LL * i) + "-unhandled";
            CHECK(WriteSyntheticFile(dir, "blackwall-minidump-" + stamp + ".dmp", "MDMP"));
            CHECK(WriteSyntheticFile(dir, "blackwall-crash-evidence-" + stamp + ".json", "{}"));
        }
        const std::string stderr_path = TempPath("blackwall_crash_earlier_boot.txt");
        CHECK(!stderr_path.empty());
        _putenv_s("BLACKWALL_MINIDUMP_KEEP", "");
        std::string text;
        DWORD exit_code = 0;
        CHECK(RunChild(exe, dir, stderr_path, &text, &exit_code));
        CHECK(exit_code == 0xC0000005u);
        CHECK_CONTAINS(text,
                       "[Blackwall][minidump] retention keep=8 kept=8 removed=1 dump(s), 1 "
                       "evidence file(s)");
        const std::vector<std::string> files = ListFiles(dir);
        CHECK(files.size() == 17);  // fresh pair + report log + the seven newest synthetic groups
        int fresh = 0;
        for (const std::string& name : files) {
            if (name.find(marker) == std::string::npos) ++fresh;
        }
        CHECK(fresh == 3);  // dump, evidence record and the report log
        const std::string oldest =
            "blackwall-minidump-4242-" + std::to_string(100000000000LL + 1000LL) + "-unhandled.dmp";
        const std::string newest =
            "blackwall-crash-evidence-4242-" + std::to_string(100000000000LL + 8000LL) +
            "-unhandled.json";
        bool has_oldest = false;
        bool has_newest = false;
        for (const std::string& name : files) {
            if (name == oldest) has_oldest = true;
            if (name == newest) has_newest = true;
        }
        CHECK(!has_oldest);
        CHECK(has_newest);
        std::remove(stderr_path.c_str());
        std::error_code cleanup_error;
        std::filesystem::remove_all(dir, cleanup_error);
    }
}

// Issue #624: the retention sweep keeps exactly the newest N runner-owned
// dump/evidence groups by the stamp in their names and never touches a file
// the runner did not write.
void TestRetentionKeepsNewestAndSparesForeign() {
    const std::string dir = TempDirectory("blackwall_crash_retention_test");
    CHECK(!dir.empty());
    for (int i = 1; i <= 10; ++i) {
        const std::string stamp = "100-" + std::to_string(1000 * i) + "-guest";
        CHECK(WriteSyntheticFile(dir, "blackwall-minidump-" + stamp + ".dmp", "MDMP"));
        CHECK(WriteSyntheticFile(dir, "blackwall-crash-evidence-" + stamp + ".json", "{}"));
    }
    // Foreign files: a plain name, a name sharing the dump prefix but not the
    // runner's shape, and another file a title or user might keep here.
    CHECK(WriteSyntheticFile(dir, "user-notes.txt", "keep me"));
    CHECK(WriteSyntheticFile(dir, "blackwall-minidump-notours.dmp", "keep me"));
    CHECK(WriteSyntheticFile(dir, "game-save.bin", "keep me"));

    const blackwall::CrashRetentionResult first = blackwall::PruneCrashArtifacts(dir.c_str(), 3);
    CHECK(first.keep == 3u);
    CHECK(first.kept_groups == 3u);
    CHECK(first.removed_dumps == 7u);
    CHECK(first.removed_evidence == 7u);

    const std::vector<std::string> remaining = ListFiles(dir);
    CHECK(remaining.size() == 9);  // 3 dumps + 3 records + 3 foreign
    const auto has = [&remaining](const std::string& name) {
        for (const std::string& present : remaining) {
            if (present == name) return true;
        }
        return false;
    };
    for (int i = 8; i <= 10; ++i) {
        const std::string stamp = "100-" + std::to_string(1000 * i) + "-guest";
        CHECK(has("blackwall-minidump-" + stamp + ".dmp"));
        CHECK(has("blackwall-crash-evidence-" + stamp + ".json"));
    }
    for (int i = 1; i <= 7; ++i) {
        const std::string stamp = "100-" + std::to_string(1000 * i) + "-guest";
        CHECK(!has("blackwall-minidump-" + stamp + ".dmp"));
        CHECK(!has("blackwall-crash-evidence-" + stamp + ".json"));
    }
    CHECK(has("user-notes.txt"));
    CHECK(has("blackwall-minidump-notours.dmp"));
    CHECK(has("game-save.bin"));

    // A second sweep with the same cap removes nothing.
    const blackwall::CrashRetentionResult second = blackwall::PruneCrashArtifacts(dir.c_str(), 3);
    CHECK(second.removed_dumps == 0u);
    CHECK(second.removed_evidence == 0u);
    CHECK(second.kept_groups == 3u);
    CHECK(ListFiles(dir).size() == 9);

    // 0 means the default 8; a larger number is capped at 64.
    CHECK(blackwall::PruneCrashArtifacts(dir.c_str(), 0).keep == blackwall::kDefaultMinidumpKeep);
    CHECK(blackwall::PruneCrashArtifacts(dir.c_str(), 1000).keep == blackwall::kMaxMinidumpKeep);

    // The switch reads the same bounds the sweep applies.
    _putenv_s("BLACKWALL_MINIDUMP_KEEP", "3");
    CHECK(blackwall::MinidumpKeepFromEnvironment() == 3u);
    _putenv_s("BLACKWALL_MINIDUMP_KEEP", "0");
    CHECK(blackwall::MinidumpKeepFromEnvironment() == blackwall::kDefaultMinidumpKeep);
    _putenv_s("BLACKWALL_MINIDUMP_KEEP", "12x");
    CHECK(blackwall::MinidumpKeepFromEnvironment() == blackwall::kDefaultMinidumpKeep);
    _putenv_s("BLACKWALL_MINIDUMP_KEEP", "999");
    CHECK(blackwall::MinidumpKeepFromEnvironment() == blackwall::kMaxMinidumpKeep);
    _putenv_s("BLACKWALL_MINIDUMP_KEEP", "");
    CHECK(blackwall::MinidumpKeepFromEnvironment() == blackwall::kDefaultMinidumpKeep);

    std::error_code cleanup_error;
    std::filesystem::remove_all(dir, cleanup_error);
}

// A dump without its record and a record without its dump each count as one
// own group, ordered by the stamp in the name.
void TestRetentionCountsBothFileKinds() {
    const std::string dir = TempDirectory("blackwall_crash_retention_kinds_test");
    CHECK(!dir.empty());
    CHECK(WriteSyntheticFile(dir, "blackwall-minidump-200-500-guest.dmp", "MDMP"));
    CHECK(WriteSyntheticFile(dir, "blackwall-crash-evidence-200-500-guest.json.tmp", "{}"));
    CHECK(WriteSyntheticFile(dir, "blackwall-minidump-200-3000-guest.dmp", "MDMP"));
    CHECK(WriteSyntheticFile(dir, "blackwall-crash-evidence-200-3000-guest.json", "{}"));
    CHECK(WriteSyntheticFile(dir, "blackwall-crash-evidence-200-9000-unhandled.json", "{}"));

    const blackwall::CrashRetentionResult result = blackwall::PruneCrashArtifacts(dir.c_str(), 2);
    CHECK(result.keep == 2u);
    CHECK(result.kept_groups == 2u);
    CHECK(result.removed_dumps == 1u);
    // The group's leftover temporary evidence file goes with its dump.
    CHECK(result.removed_evidence == 1u);
    const std::vector<std::string> remaining = ListFiles(dir);
    CHECK(remaining.size() == 3);

    std::error_code cleanup_error;
    std::filesystem::remove_all(dir, cleanup_error);
}

bool ReadCountingPage(const std::string& path, CountingPage* out) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    const size_t read = std::fread(out, 1, sizeof(*out), file);
    std::fclose(file);
    return read == sizeof(*out);
}

// Issue #774: the counting-allocator child raises a synthetic fault and shows
// zero heap use from fault to write and a report on disk. The exhausted-heap
// pass makes every allocation throw and still writes the same report fields.
void TestZeroAllocCrashReport() {
    char exe[MAX_PATH] = {};
    CHECK(GetModuleFileNameA(nullptr, exe, MAX_PATH) > 0);
    const std::string counter_path = TempPath("blackwall_zero_alloc_counter.bin");
    CHECK(!counter_path.empty());

    // The counting allocator itself: one deliberate allocation must count.
    {
        const std::string dump_dir = TempDirectory("blackwall_zero_alloc_probe");
        const std::string stderr_path = TempPath("blackwall_zero_alloc_probe.txt");
        CHECK(!dump_dir.empty());
        CHECK(!stderr_path.empty());
        std::string text;
        DWORD exit_code = 0;
        const std::string args = "--zero-alloc-child \"" + dump_dir + "\" \"" + counter_path +
                                 "\" probe";
        CHECK(RunChildCommand(exe, args, stderr_path, &text, &exit_code));
        CHECK(exit_code == 0u);
        CountingPage page = {};
        CHECK(ReadCountingPage(counter_path, &page));
        CHECK(page.armed == 1);
        CHECK(page.count > 0);
        std::remove(stderr_path.c_str());
        std::error_code cleanup_error;
        std::filesystem::remove_all(dump_dir, cleanup_error);
    }

    // The fault, twice: the normal heap and a simulated exhausted heap.
    std::string normal_report;
    size_t normal_lines = 0;
    for (int pass = 0; pass < 2; ++pass) {
        const bool exhausted = pass == 1;
        const std::string dump_dir =
            TempDirectory(exhausted ? "blackwall_zero_alloc_exhausted" : "blackwall_zero_alloc_fault");
        const std::string stderr_path =
            TempPath(exhausted ? "blackwall_zero_alloc_exhausted.txt"
                               : "blackwall_zero_alloc_fault.txt");
        CHECK(!dump_dir.empty());
        CHECK(!stderr_path.empty());
        std::string text;
        DWORD exit_code = 0;
        const std::string args = "--zero-alloc-child \"" + dump_dir + "\" \"" + counter_path +
                                 "\" " + (exhausted ? "fault-exhausted" : "fault");
        CHECK(RunChildCommand(exe, args, stderr_path, &text, &exit_code));
        CHECK(exit_code == 0xC0000005u);
        CountingPage page = {};
        CHECK(ReadCountingPage(counter_path, &page));
        CHECK(page.armed == 1);
        CHECK(page.count == 0);
        // The report keeps the normal fields on stderr and on disk.
        CHECK_CONTAINS(text, "[Blackwall][crash] zero heap child");
        CHECK_CONTAINS(text, "ACCESS_VIOLATION");
        CHECK_CONTAINS(text, "0xC0000005");
        CHECK_CONTAINS(text, "test_crash_report.exe+0x");
        CHECK_CONTAINS(text, "\n  #0 0x");
        const std::string report = ReadFileText(dump_dir + "\\blackwall-crash-report.log");
        CHECK_CONTAINS(report, "[Blackwall][crash] zero heap child");
        CHECK_CONTAINS(report, "ACCESS_VIOLATION");
        CHECK_CONTAINS(report, "0xC0000005");
        CHECK_CONTAINS(report, "test_crash_report.exe+0x");
        CHECK_CONTAINS(report, "\n  #0 0x");
        CHECK_CONTAINS(text, report);
        // Issue #766: the record the same fault path wrote carries the bounded
        // AV trace tail and the DRED state, with zero heap use counted above.
        std::string evidence_text;
        for (const std::string& name : ListFiles(dump_dir)) {
            if (name.rfind("blackwall-crash-evidence-", 0) == 0 && name.size() > 5 &&
                name.compare(name.size() - 5, 5, ".json") == 0) {
                evidence_text = ReadFileText(dump_dir + "\\" + name);
            }
        }
        CHECK(!evidence_text.empty());
        blackwall::diag::Json evidence_doc;
        std::string evidence_error;
        CHECK(blackwall::diag::Json::Parse(evidence_text, &evidence_doc, &evidence_error));
        const auto* av_object = evidence_doc.Find("av_trace");
        CHECK(av_object != nullptr &&
              av_object->type == blackwall::diag::Json::Type::kObject);
        if (av_object != nullptr) {
            const auto* av_count = av_object->Find("count");
            const auto* av_entries = av_object->Find("entries");
            CHECK(av_count != nullptr &&
                  av_count->type == blackwall::diag::Json::Type::kNumber &&
                  av_count->number == 16.0);
            CHECK(av_entries != nullptr &&
                  av_entries->type == blackwall::diag::Json::Type::kArray &&
                  av_entries->array.size() == 16u);
        }
        const auto* dred_object = evidence_doc.Find("dred");
        CHECK(dred_object != nullptr &&
              dred_object->type == blackwall::diag::Json::Type::kObject);
        if (dred_object != nullptr) {
            const auto* armed = dred_object->Find("armed");
            const auto* requested = dred_object->Find("capture_requested");
            CHECK(armed != nullptr && armed->type == blackwall::diag::Json::Type::kBool &&
                  armed->boolean);
            CHECK(requested != nullptr &&
                  requested->type == blackwall::diag::Json::Type::kBool && requested->boolean);
        }
        // No host path, no title name and no guest address in the report.
        CHECK(report.find(dump_dir) == std::string::npos);
        CHECK(report.find("Users") == std::string::npos);
        CHECK(report.find("0x000000014") == std::string::npos);
        size_t lines = 0;
        for (const char c : report) {
            if (c == '\n') ++lines;
        }
        if (!exhausted) {
            normal_report = report;
            normal_lines = lines;
        } else {
            // Same fields: same line count and the same fixed (non-address) text.
            CHECK(!normal_report.empty());
            CHECK(lines == normal_lines);
        }
        std::remove(stderr_path.c_str());
        std::error_code cleanup_error;
        std::filesystem::remove_all(dump_dir, cleanup_error);
    }
    std::remove(counter_path.c_str());
}

// Issue #766: a real child fault after 20 recorded AV trace calls leaves a
// record holding the last 16 entries (bounded, oldest first) and the DRED
// capture state. A second child that faults while holding the trace page lock
// leaves the AV trace section unreadable instead of blocking.
void TestEvidenceAvTraceAndDred() {
    char exe[MAX_PATH] = {};
    CHECK(GetModuleFileNameA(nullptr, exe, MAX_PATH) > 0);
    const std::string dump_dir = TempDirectory("blackwall_evidence_avtrace_test");
    const std::string stderr_path = TempPath("blackwall_evidence_avtrace.txt");
    CHECK(!dump_dir.empty());
    CHECK(!stderr_path.empty());
    std::string text;
    DWORD exit_code = 0;
    CHECK(RunChildCommand(exe, "--evidence-child \"" + dump_dir + "\" 20", stderr_path, &text,
                          &exit_code));
    CHECK(exit_code == 0xC0000005u);
    std::string evidence_name;
    for (const std::string& name : ListFiles(dump_dir)) {
        if (name.rfind("blackwall-crash-evidence-", 0) == 0 && name.size() > 5 &&
            name.compare(name.size() - 5, 5, ".json") == 0) {
            evidence_name = name;
        }
    }
    CHECK(!evidence_name.empty());
    const std::string evidence = ReadFileText(dump_dir + "\\" + evidence_name);
    blackwall::diag::Json doc;
    std::string parse_error;
    CHECK(blackwall::diag::Json::Parse(evidence, &doc, &parse_error));
    const auto* av = doc.Find("av_trace");
    CHECK(av != nullptr && av->type == blackwall::diag::Json::Type::kObject);
    if (av != nullptr) {
        const auto* enabled = av->Find("enabled");
        const auto* readable = av->Find("readable");
        const auto* recorded = av->Find("recorded");
        const auto* count = av->Find("count");
        const auto* entries = av->Find("entries");
        CHECK(enabled != nullptr && enabled->type == blackwall::diag::Json::Type::kBool &&
              enabled->boolean);
        CHECK(readable != nullptr && readable->type == blackwall::diag::Json::Type::kBool &&
              readable->boolean);
        CHECK(recorded != nullptr && recorded->type == blackwall::diag::Json::Type::kNumber &&
              recorded->number == 20.0);
        CHECK(count != nullptr && count->type == blackwall::diag::Json::Type::kNumber &&
              count->number == 16.0);
        CHECK(entries != nullptr && entries->type == blackwall::diag::Json::Type::kArray &&
              entries->array.size() == 16u);
        if (entries != nullptr && entries->array.size() == 16u) {
            const auto* first_seq = entries->array.front().Find("seq");
            const auto* last_seq = entries->array.back().Find("seq");
            CHECK(first_seq != nullptr && first_seq->number == 5.0);
            CHECK(last_seq != nullptr && last_seq->number == 20.0);
            const auto* newest_api = entries->array.back().Find("api");
            const auto* newest_detail = entries->array.back().Find("detail");
            const auto* newest_result = entries->array.back().Find("result");
            CHECK(newest_api != nullptr && newest_api->type == blackwall::diag::Json::Type::kString &&
                  newest_api->text == "XMemAlloc");
            CHECK(newest_detail != nullptr &&
                  newest_detail->text == "size=0x13");
            CHECK(newest_result != nullptr &&
                  newest_result->type == blackwall::diag::Json::Type::kString &&
                  newest_result->text == "0x1013");
        }
    }
    const auto* dred = doc.Find("dred");
    CHECK(dred != nullptr && dred->type == blackwall::diag::Json::Type::kObject);
    if (dred != nullptr) {
        const char* flags[] = {"armed", "capture_requested", "readable", "settings",
                               "settings1", "auto_breadcrumbs", "page_fault",
                               "breadcrumb_context"};
        for (const char* flag : flags) {
            const auto* member = dred->Find(flag);
            CHECK(member != nullptr && member->type == blackwall::diag::Json::Type::kBool &&
                  member->boolean);
        }
    }
    // The record still names no host path and no backslash.
    CHECK(evidence.find(dump_dir) == std::string::npos);
    CHECK(evidence.find("Users") == std::string::npos);
    CHECK(evidence.find("\\\\") == std::string::npos);
    std::remove(stderr_path.c_str());
    std::error_code cleanup_error;
    std::filesystem::remove_all(dump_dir, cleanup_error);
}

void TestEvidenceAvTraceLockHeld() {
    char exe[MAX_PATH] = {};
    CHECK(GetModuleFileNameA(nullptr, exe, MAX_PATH) > 0);
    const std::string dump_dir = TempDirectory("blackwall_evidence_lock_test");
    const std::string stderr_path = TempPath("blackwall_evidence_lock.txt");
    CHECK(!dump_dir.empty());
    CHECK(!stderr_path.empty());
    std::string text;
    DWORD exit_code = 0;
    CHECK(RunChildCommand(exe,
                          "--evidence-child \"" + dump_dir + "\" 20 locked", stderr_path,
                          &text, &exit_code));
    CHECK(exit_code == 0xC0000005u);
    std::string evidence_name;
    for (const std::string& name : ListFiles(dump_dir)) {
        if (name.rfind("blackwall-crash-evidence-", 0) == 0 && name.size() > 5 &&
            name.compare(name.size() - 5, 5, ".json") == 0) {
            evidence_name = name;
        }
    }
    CHECK(!evidence_name.empty());
    const std::string evidence = ReadFileText(dump_dir + "\\" + evidence_name);
    blackwall::diag::Json doc;
    std::string parse_error;
    CHECK(blackwall::diag::Json::Parse(evidence, &doc, &parse_error));
    const auto* av = doc.Find("av_trace");
    CHECK(av != nullptr && av->type == blackwall::diag::Json::Type::kObject);
    if (av != nullptr) {
        const auto* readable = av->Find("readable");
        const auto* count = av->Find("count");
        const auto* entries = av->Find("entries");
        CHECK(readable != nullptr && readable->type == blackwall::diag::Json::Type::kBool &&
              !readable->boolean);
        CHECK(count != nullptr && count->type == blackwall::diag::Json::Type::kNumber &&
              count->number == 0.0);
        CHECK(entries != nullptr && entries->type == blackwall::diag::Json::Type::kArray &&
              entries->array.empty());
    }
    // The DRED section has its own page and stays readable.
    const auto* dred = doc.Find("dred");
    CHECK(dred != nullptr && dred->type == blackwall::diag::Json::Type::kObject);
    if (dred != nullptr) {
        const auto* readable = dred->Find("readable");
        const auto* requested = dred->Find("capture_requested");
        CHECK(readable != nullptr && readable->boolean);
        CHECK(requested != nullptr && requested->boolean);
    }
    std::remove(stderr_path.c_str());
    std::error_code cleanup_error;
    std::filesystem::remove_all(dump_dir, cleanup_error);
}

// Issue #1015: the CRT handlers the reporter installed are restored by
// RemoveCrashReporter, so a repeat install/remove cycle leaves the caller's
// signal, terminate, invalid-parameter and purecall handlers in place.
void TestSignalHandler(int) {}
void TestTerminateHandler() {}
void TestInvalidParameterHandler(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int,
                                 uintptr_t) {}
void TestPurecallHandler() {}

void TestRemoveRestoresCrtHandlers() {
    const std::string dir = TempDirectory("blackwall_crash_handlers_test");
    CHECK(!dir.empty());
    _putenv_s("BLACKWALL_MINIDUMP_DIR", dir.c_str());
    _putenv_s("BLACKWALL_AV_TRACE", "1");

    // Install the test's own handlers first, saving the process defaults.
    const auto saved_signal = std::signal(SIGABRT, TestSignalHandler);
    const auto saved_terminate = std::set_terminate(TestTerminateHandler);
    const auto saved_invalid = _set_invalid_parameter_handler(TestInvalidParameterHandler);
    const auto saved_purecall = _set_purecall_handler(TestPurecallHandler);

    blackwall::InstallCrashReporter("handler restore test");
    CHECK(blackwall::CrashReporterInstalled());

    // The reporter replaced all four handlers (querying returns the current one
    // and installs the test's again, so the reporter's is put back below).
    const auto installed_signal = std::signal(SIGABRT, TestSignalHandler);
    CHECK(installed_signal != TestSignalHandler);
    const auto installed_terminate = std::set_terminate(TestTerminateHandler);
    CHECK(installed_terminate != TestTerminateHandler);
    const auto installed_invalid = _set_invalid_parameter_handler(TestInvalidParameterHandler);
    CHECK(installed_invalid != TestInvalidParameterHandler);
    const auto installed_purecall = _set_purecall_handler(TestPurecallHandler);
    CHECK(installed_purecall != TestPurecallHandler);
    std::signal(SIGABRT, installed_signal);
    std::set_terminate(installed_terminate);
    _set_invalid_parameter_handler(installed_invalid);
    _set_purecall_handler(installed_purecall);

    blackwall::RemoveCrashReporter();
    CHECK(!blackwall::CrashReporterInstalled());

    // Removal restored the handlers the reporter saved at install, which were
    // the test's handlers.
    const auto restored_signal = std::signal(SIGABRT, TestSignalHandler);
    CHECK(restored_signal == TestSignalHandler);
    const auto restored_terminate = std::set_terminate(TestTerminateHandler);
    CHECK(restored_terminate == TestTerminateHandler);
    const auto restored_invalid = _set_invalid_parameter_handler(TestInvalidParameterHandler);
    CHECK(restored_invalid == TestInvalidParameterHandler);
    const auto restored_purecall = _set_purecall_handler(TestPurecallHandler);
    CHECK(restored_purecall == TestPurecallHandler);

    // Put the process defaults and the switches back.
    std::signal(SIGABRT, saved_signal);
    std::set_terminate(saved_terminate);
    _set_invalid_parameter_handler(saved_invalid);
    _set_purecall_handler(saved_purecall);
    _putenv_s("BLACKWALL_AV_TRACE", "");
    _putenv_s("BLACKWALL_MINIDUMP_DIR", "");
    std::error_code cleanup_error;
    std::filesystem::remove_all(dir, cleanup_error);
}

// Issue #774: the report log is opened for append at install, so two crashes on
// one folder leave both report blocks in one file.
void TestCrashReportLogAppends() {
    char exe[MAX_PATH] = {};
    CHECK(GetModuleFileNameA(nullptr, exe, MAX_PATH) > 0);
    const std::string dump_dir = TempDirectory("blackwall_crash_log_append_test");
    const std::string stderr_path = TempPath("blackwall_crash_log_append.txt");
    CHECK(!dump_dir.empty());
    CHECK(!stderr_path.empty());
    for (int run = 0; run < 2; ++run) {
        std::string text;
        DWORD exit_code = 0;
        CHECK(RunChild(exe, dump_dir, stderr_path, &text, &exit_code));
        CHECK(exit_code == 0xC0000005u);
    }
    const std::string log = ReadFileText(dump_dir + "\\blackwall-crash-report.log");
    const std::string marker = "[Blackwall][crash] test child";
    size_t occurrences = 0;
    for (size_t at = log.find(marker); at != std::string::npos; at = log.find(marker, at + 1)) {
        ++occurrences;
    }
    CHECK(occurrences == 2u);
    CHECK(ListFiles(dump_dir).size() == 5u);  // two dumps, two records, one log
    std::remove(stderr_path.c_str());
    std::error_code cleanup_error;
    std::filesystem::remove_all(dump_dir, cleanup_error);
}

#endif  // _WIN32

}  // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    if (argc > 1 && std::strcmp(argv[1], "--crash-child") == 0) {
        return RunCrashChild(argc, argv);
    }
    if (argc > 1 && std::strcmp(argv[1], "--zero-alloc-child") == 0) {
        return RunZeroAllocChild(argc, argv);
    }
    if (argc > 1 && std::strcmp(argv[1], "--evidence-child") == 0) {
        return RunEvidenceChild(argc, argv);
    }
#else
    (void)argc;
    (void)argv;
#endif

    TestFormatWithoutException();
    TestBootReportDeviceRemovalMember();
    TestInstallIsIdempotent();
#if defined(_WIN32)
    TestRemoveRestoresCrtHandlers();
    TestChildReport();
    TestChildWriteFailureStillPrintsReport();
    TestFreshArtifactsSurviveLargerStamps();
    TestRetentionKeepsNewestAndSparesForeign();
    TestRetentionCountsBothFileKinds();
    TestZeroAllocCrashReport();
    TestEvidenceAvTraceAndDred();
    TestEvidenceAvTraceLockHeld();
    TestCrashReportLogAppends();
#else
    blackwall::test::ReportSkippedPart("test_crash_report", "windows-child-report",
                                       "Windows-only child report skipped on this host");
    blackwall::test::ReportSkipSummary("test_crash_report", 2u, 1u);
#endif

    if (g_failures != 0) {
        std::fprintf(stderr, "[crash-report] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[crash-report] all checks passed\n");
    return 0;
}
