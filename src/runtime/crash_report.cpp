// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/gpu/dred_forensics.h"
#include "blackwall/runtime/av_trace.h"
#include "blackwall/runtime/crash_report.h"

#include <atomic>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>

#include "blackwall/runtime/boot_trace.h"
#include "blackwall/runtime/seh_call.h"
#include "blackwall/runtime/crash_symbolizer.h"
#include "blackwall/runtime/guest_breakpoints.h"
#include "blackwall/runtime/guest_reg_probe.h"
#include "blackwall/runtime/impact_counter.h"
#include "blackwall/runtime/run_evidence.h"
#include "blackwall/runtime/thread_dump.h"
#include "blackwall/runtime/throw_info.h"

#if defined(_WIN32)
#include <windows.h>
#include <dbghelp.h>
#endif

namespace blackwall {

namespace {

#if defined(_WIN32)

// Fixed buffers and no allocation on the way in: the filter runs in a process
// that has already faulted, so the context string is copied once at install
// time and the report is formatted into a static buffer (issue #774) before it
// is written with raw WriteFile calls.
constexpr size_t kContextCapacity = 160;
constexpr char kCrashReportFileName[] = "blackwall-crash-report.log";
// Issue #624: the evidence record is serialized into this fixed stack buffer.
// Every field goes in through snprintf or an append on a fixed array, nothing
// is allocated, and `_environ` is read in place, so the first-chance path
// never touches the heap that may be the reason it faulted.
constexpr size_t kEvidenceCapacity = 16384;
constexpr unsigned kEvidenceMaxSwitches = 64;
constexpr size_t kEvidenceSwitchName = 48;

char g_context[kContextCapacity] = {};
LPTOP_LEVEL_EXCEPTION_FILTER g_previous = nullptr;
bool g_installed = false;
// Issue #1015: the filter and the fixed formatter write into static scratch
// buffers and the one report buffer, so two threads faulting at once would
// overwrite each other. One atomic_flag spin serializes the report path and a
// per-thread recursion depth lets the faulting thread re-enter the formatter
// (a fault inside the report itself) without deadlocking on its own lock.
std::atomic_flag g_report_lock = ATOMIC_FLAG_INIT;
thread_local int t_report_lock_depth = 0;
// A fault inside the report itself leaves this set on that thread and is left
// to the filter that was already there, rather than recursing.
thread_local bool t_reporting = false;

class ReportLockGuard {
  public:
    ReportLockGuard() {
        if (t_report_lock_depth == 0) {
            while (g_report_lock.test_and_set(std::memory_order_acquire)) {
                YieldProcessor();
            }
        }
        ++t_report_lock_depth;
    }
    ~ReportLockGuard() {
        --t_report_lock_depth;
        if (t_report_lock_depth == 0) {
            g_report_lock.clear(std::memory_order_release);
        }
    }
    ReportLockGuard(const ReportLockGuard&) = delete;
    ReportLockGuard& operator=(const ReportLockGuard&) = delete;

  private:
};

// Issue #1015: the CRT handlers the reporter replaced, restored on removal so
// an in-process boot that removes the reporter leaves the caller's handlers in
// place.
using CrashSignalHandler = void (*)(int);
CrashSignalHandler g_previous_signal_handler = SIG_DFL;
std::terminate_handler g_previous_terminate_handler = nullptr;
_invalid_parameter_handler g_previous_invalid_parameter_handler = nullptr;
_purecall_handler g_previous_purecall_handler = nullptr;
bool g_abort_hooks_installed = false;
// Issue #774: the filter formats into this static buffer and writes it with raw
// WriteFile calls. The append handle is opened at install time, so the fault
// path neither opens a file nor touches the heap or the CRT stdio lock.
char g_report[kCrashReportCapacity] = {};
HANDLE g_report_file = INVALID_HANDLE_VALUE;

// Issue #569: the last-chance observer a caller installs to record the fault
// in its own document (the boot report) while the process is still alive.
CrashFaultObserver g_fault_observer = nullptr;

// First-chance tracer. `SetUnhandledExceptionFilter` only runs for exceptions
// the OS leaves unhandled, and a fast fail (0xC0000409) never reaches it: the
// CRT calls __fastfail and the process is gone before a top-level filter is
// walked. A vectored handler sees the record first, so it is the only place a
// fast-fail site can be named. Off unless BLACKWALL_AV_TRACE is set.
void* g_trace_handle = nullptr;
bool g_tracing = false;

// Issue #774: raw WriteFile to the stderr handle. No CRT stdio lock and no
// stdio buffer may be allocated on the fault path.
void WriteReport(const char* text) {
    if (text == nullptr) return;
    runtime::WriteRawHandle(runtime::RawStderrHandle(), text, std::strlen(text));
}

// i316: a self-written minidump, the registry-free crash-dump mechanism.
//
// The terminating guest fault's own text report never reached disk on the
// issue's repro runs: the filter runs in a process that has already faulted
// once, and any second fault inside the report's own work - a guest read the
// __try guards miss, a fault in the symbolizer - kills the process mid-line
// with nothing written. WER LocalDumps would cover it, but naming the key
// needs an elevated shell this runner cannot assume.
//
// The dump is written by the process itself, before any of that: a first-
// chance vectored handler sees the record before unwinding, and the write is
// one call into dbghelp with pointers the OS has already captured. It is
// armed at install time, when dbghelp is loaded and its entry point resolved,
// so the fault path never touches the loader.
//
// When: on the first-chance fault the trace already prints, but only the
// fatal shapes (an access violation, a fast fail), and only when the faulting
// rip sits inside the guest image and the access is near-null - a read or a
// write, the shape the boot blocker dies with (it writes zero through a null
// pointer). A guest fault the title handles itself is never one of those, so
// the dump does not fire on live traffic. The unhandled
// filter is the backstop: it dumps when nothing has dumped yet, whatever the
// code.
//
// Where: the directory the environment names in BLACKWALL_MINIDUMP_DIR, and
// past that %LOCALAPPDATA%\Blackwall\minidumps. Created on demand.

using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE hProcess, DWORD ProcessId, HANDLE hFile,
                                          MINIDUMP_TYPE DumpType,
                                          PMINIDUMP_EXCEPTION_INFORMATION ExceptionParam,
                                          PMINIDUMP_USER_STREAM_INFORMATION UserStreamParam,
                                          PMINIDUMP_CALLBACK_INFORMATION CallbackParam);

void* g_dbghelp_module = nullptr;
MiniDumpWriteDumpFn g_mini_dump_write_dump = nullptr;
// One dump per process: the terminating fault is the one wanted, and a
// handler that writes twice doubles the window in which it can fault again.
volatile LONG g_minidump_taken = 0;

void ArmSelfMinidump() {
    if (g_dbghelp_module != nullptr) return;
    g_dbghelp_module = LoadLibraryA("dbghelp.dll");
    if (g_dbghelp_module == nullptr) return;
    g_mini_dump_write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(
        GetProcAddress(static_cast<HMODULE>(g_dbghelp_module), "MiniDumpWriteDump"));
}

// Creates every missing component of `path`'s directory. Returns the path
// length written into `out`, or 0 when it would not fit.
size_t CreateDumpDirectory(const char* path) {
    for (const char* p = path; *p != '\0'; ++p) {
        if (*p != '\\' && *p != '/') continue;
        if (p == path) continue;  // a leading slash or drive root
        char component[MAX_PATH] = {};
        const size_t length = static_cast<size_t>(p - path);
        if (length >= sizeof(component)) return 0;
        std::memcpy(component, path, length);
        component[length] = 0;
        CreateDirectoryA(component, nullptr);  // exists is not an error
    }
    CreateDirectoryA(path, nullptr);
    return std::strlen(path);
}

// Issue #774: the crash report log in the crash artifact folder, opened for
// append at install time. One fixed name, appended across crashes; the
// retention sweep leaves it alone because it is not a dump or evidence name.
void OpenCrashReportFile() {
    if (g_report_file != INVALID_HANDLE_VALUE) return;
    char dir[MAX_PATH] = {};
    const char* env = std::getenv("BLACKWALL_MINIDUMP_DIR");
    if (env != nullptr && env[0] != '\0') {
        if (std::strlen(env) >= sizeof(dir)) return;
        std::snprintf(dir, sizeof(dir), "%s", env);
    } else {
        const char* local = std::getenv("LOCALAPPDATA");
        if (local == nullptr || local[0] == '\0') local = ".";
        const int written =
            std::snprintf(dir, sizeof(dir), "%s\\Blackwall\\minidumps", local);
        if (written <= 0 || static_cast<size_t>(written) >= sizeof(dir)) return;
    }
    if (CreateDumpDirectory(dir) == 0) return;
    char path[MAX_PATH + 64] = {};
    const int written = std::snprintf(path, sizeof(path), "%s\\%s", dir, kCrashReportFileName);
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(path)) return;
    g_report_file = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
}

// ---------------------------------------------------------------------------
// Issue #624: the crash evidence record
// ---------------------------------------------------------------------------

// A bounded JSON sink over a fixed buffer. Nothing here allocates.
struct FixedText {
    char* data;
    size_t capacity;
    size_t used = 0;
    bool truncated = false;

    void Put(char c) {
        if (used + 1 < capacity) {
            data[used++] = c;
            data[used] = '\0';
        } else {
            truncated = true;
        }
    }

    void Raw(const char* text) {
        if (text == nullptr) return;
        while (*text != '\0') Put(*text++);
    }

    void Escaped(const char* text) {
        Put('"');
        if (text != nullptr) {
            for (const char* p = text; *p != '\0'; ++p) {
                const unsigned char c = static_cast<unsigned char>(*p);
                if (c == '"' || c == '\\') {
                    Put('\\');
                    Put(static_cast<char>(c));
                } else if (c == '\n') {
                    Raw("\\n");
                } else if (c == '\r') {
                    Raw("\\r");
                } else if (c == '\t') {
                    Raw("\\t");
                } else if (c < 0x20) {
                    Put(' ');
                } else {
                    Put(static_cast<char>(c));
                }
            }
        }
        Put('"');
    }

    void Format(const char* format, ...) {
        if (used >= capacity) {
            truncated = true;
            return;
        }
        va_list args;
        va_start(args, format);
        const int written =
            std::vsnprintf(data + used, capacity - used, format, args);
        va_end(args);
        if (written < 0) {
            truncated = true;
            return;
        }
        const size_t count = static_cast<size_t>(written);
        if (used + count >= capacity) {
            used = capacity - 1;
            truncated = true;
        } else {
            used += count;
        }
    }
};

// A field the trace recorded may be a path the title asked for or a host path
// a hook saw. The evidence record keeps the file name alone (a colon or either
// separator makes it a path), so no host user path reaches the record; any
// other text, such as `module!symbol`, is copied as it is.
void FieldText(const char* input, char* output, size_t capacity) {
    if (capacity == 0) return;
    output[0] = '\0';
    if (input == nullptr) return;
    bool looks_like_path = false;
    for (const char* p = input; *p != '\0'; ++p) {
        if (*p == ':' || *p == '\\' || *p == '/') {
            looks_like_path = true;
            break;
        }
    }
    const char* base = input;
    if (looks_like_path) {
        for (const char* p = input; *p != '\0'; ++p) {
            if (*p == '\\' || *p == '/') base = p + 1;
        }
    }
    size_t count = 0;
    while (base[count] != '\0' && count + 1 < capacity) ++count;
    std::memcpy(output, base, count);
    output[count] = '\0';
}

const char* ExceptionCodeName(unsigned long code) {
    switch (code) {
        case 0xC0000005ul: return "ACCESS_VIOLATION";
        case 0xC0000409ul: return "FAST_FAIL";
        case 0x80000003ul: return "BREAKPOINT";
        case 0xC000001Dul: return "ILLEGAL_INSTRUCTION";
        case 0xC0000094ul: return "INTEGER_DIVIDE_BY_ZERO";
        case 0xC00000FDul: return "STACK_OVERFLOW";
        case 0xE06D7363ul: return "CPP_EXCEPTION";
        default: return "EXCEPTION";
    }
}

// The module an address lives in, as a base name: the guest window answers
// `guest-image`, a host address answers the module's own file name without its
// folder. `base_out` receives the base the offset is measured from.
bool ModuleForAddress(uintptr_t address, char* name_out, size_t name_capacity,
                      uintptr_t* base_out) {
    if (address >= kGuestBase && address < kGuestLimit) {
        std::snprintf(name_out, name_capacity, "guest-image");
        *base_out = kGuestBase;
        return true;
    }
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.AllocationBase == nullptr) return false;
    char full[MAX_PATH] = {};
    if (GetModuleFileNameA(reinterpret_cast<HMODULE>(mbi.AllocationBase), full, MAX_PATH) == 0) {
        return false;
    }
    FieldText(full, name_out, name_capacity);
    if (name_out[0] == '\0') return false;
    *base_out = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
    return true;
}

// The `BLACKWALL_*` switches present at crash time: names only (a value may be
// a path), sorted, de-duplicated and capped. Read straight off the CRT's own
// environment table, because `GetEnvironmentStrings` would take the process
// heap lock.
struct SwitchNameList {
    char names[kEvidenceMaxSwitches][kEvidenceSwitchName];
    unsigned count = 0;

    void Offer(const char* name, size_t length) {
        if (length == 0 || length >= kEvidenceSwitchName) return;
        char copy[kEvidenceSwitchName] = {};
        std::memcpy(copy, name, length);
        unsigned position = 0;
        while (position < count && std::strcmp(names[position], copy) < 0) ++position;
        if (position < count && std::strcmp(names[position], copy) == 0) return;
        if (position >= kEvidenceMaxSwitches) return;
        const unsigned new_count = count < kEvidenceMaxSwitches ? count + 1 : count;
        for (unsigned i = new_count - 1; i > position; --i) {
            std::memcpy(names[i], names[i - 1], kEvidenceSwitchName);
        }
        std::memcpy(names[position], copy, length + 1);
        count = new_count;
    }
};

void CollectSwitchNames(SwitchNameList* list) {
#if defined(_MSC_VER)
    const char* const prefix = "BLACKWALL_";
    const size_t prefix_length = std::strlen(prefix);
    for (char** entry = _environ; entry != nullptr && *entry != nullptr; ++entry) {
        const char* text = *entry;
        if (std::strncmp(text, prefix, prefix_length) != 0) continue;
        const char* equals = std::strchr(text, '=');
        const size_t length =
            equals != nullptr ? static_cast<size_t>(equals - text) : std::strlen(text);
        list->Offer(text, length);
    }
#else
    (void)list;
#endif
}

// Writes one `blackwall.crash-evidence/1` record beside the dump, through a
// temporary name replaced in one move. Best-effort: a failure logs its own
// `[Blackwall][crash-evidence] FAILED` line and never masks the text report.
bool WriteCrashEvidence(EXCEPTION_POINTERS* info, const char* phase, const char* dir,
                        unsigned long pid, unsigned long long tick, bool dump_written) {
    char record[kEvidenceCapacity] = {};
    FixedText out{record, sizeof(record)};
    SYSTEMTIME now = {};
    GetSystemTime(&now);
    out.Raw("{\"schema\":\"");
    out.Raw(kCrashEvidenceSchema);
    out.Raw("\",\"phase\":");
    out.Escaped(phase);
    out.Format(",\"timestamp_utc\":\"%04u-%02u-%02uT%02u:%02u:%02uZ\",\"process_id\":%lu",
               static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
               static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
               static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond), pid);
    const unsigned long code = info != nullptr && info->ExceptionRecord != nullptr
                                   ? static_cast<unsigned long>(
                                         info->ExceptionRecord->ExceptionCode)
                                   : 0ul;
    out.Format(",\"exception\":{\"code\":\"0x%08lx\",\"name\":", code);
    out.Escaped(ExceptionCodeName(code));
    out.Format(",\"thread_id\":%lu}", static_cast<unsigned long>(GetCurrentThreadId()));

    const uintptr_t address =
        info != nullptr && info->ExceptionRecord != nullptr
            ? reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress)
            : 0;
    char module[64] = {};
    uintptr_t module_base = 0;
    if (address != 0 && ModuleForAddress(address, module, sizeof(module), &module_base)) {
        const bool guest_address = address >= kGuestBase && address < kGuestLimit;
        out.Format(",\"fault\":{\"address\":\"0x%llx\",\"address_class\":",
                   static_cast<unsigned long long>(address));
        out.Escaped(guest_address ? "guest" : "host-module");
        out.Raw(",\"module\":");
        out.Escaped(module);
        out.Format(",\"module_offset\":\"0x%llx\"}",
                   static_cast<unsigned long long>(address - module_base));
    } else {
        out.Format(",\"fault\":{\"address\":\"0x%llx\",\"address_class\":\"unknown\","
                   "\"module\":\"\",\"module_offset\":\"0x0\"}",
                   static_cast<unsigned long long>(address));
    }
    out.Format(",\"dump_written\":%s", dump_written ? "true" : "false");

    out.Raw(",\"frames\":[");
    void* frames[kCrashEvidenceMaxFrames] = {};
    const USHORT frame_count =
        RtlCaptureStackBackTrace(0, kCrashEvidenceMaxFrames, frames, nullptr);
    for (USHORT i = 0; i < frame_count; ++i) {
        const uintptr_t frame = reinterpret_cast<uintptr_t>(frames[i]);
        char frame_module[64] = {};
        char frame_text[96] = {};
        uintptr_t frame_base = 0;
        if (frame != 0 &&
            ModuleForAddress(frame, frame_module, sizeof(frame_module), &frame_base)) {
            std::snprintf(frame_text, sizeof(frame_text), "%s+0x%llx", frame_module,
                          static_cast<unsigned long long>(frame - frame_base));
        } else {
            std::snprintf(frame_text, sizeof(frame_text), "?+0x%llx",
                          static_cast<unsigned long long>(frame));
        }
        if (i != 0) out.Raw(",");
        out.Escaped(frame_text);
    }
    out.Raw("]");

    BootTraceFixedSnapshot trace;
    ReadBootTraceFixed(&trace);
    char field[160] = {};
    out.Format(",\"boot_trace\":{\"enabled\":%s,\"readable\":%s",
               trace.enabled ? "true" : "false", trace.readable ? "true" : "false");
    struct CountedField {
        const char* count_key;
        unsigned long long count;
        const char* text_key;
        const char* text;
    };
    const CountedField counted[] = {
        {"files_opened", trace.files_opened, "last_file", trace.last_file},
        {"shim_files_opened", trace.shim_files_opened, "last_shim_file", trace.last_shim_file},
        {"delay_loads_resolved", trace.delay_loads_resolved, "last_delay_load",
         trace.last_delay_load},
        {"imports_resolved", trace.imports_resolved, "last_import", trace.last_import},
        {"calls", trace.calls, "last_call", trace.last_call},
    };
    for (const CountedField& item : counted) {
        out.Format(",\"%s\":%llu,\"%s\":", item.count_key, item.count, item.text_key);
        FieldText(item.text, field, sizeof(field));
        out.Escaped(field);
    }
    struct TextField {
        const char* key;
        const char* value;
    };
    const TextField plain[] = {
        {"last_file_status", trace.last_file_status},
        {"last_shim_file_status", trace.last_shim_file_status},
        {"last_delay_load_status", trace.last_delay_load_status},
        {"last_import_route", trace.last_import_route},
    };
    for (const TextField& item : plain) {
        out.Format(",\"%s\":", item.key);
        FieldText(item.value, field, sizeof(field));
        out.Escaped(field);
    }
    out.Raw("}");

    // Issue #766: the last shim results the AV trace ring holds (bounded to its
    // last 16 entries) and the DRED capture state, each read through a fixed
    // snapshot that allocates nothing and never waits on a held lock.
    AvTraceFixedSnapshot av_trace;
    ReadAvTraceFixed(&av_trace);
    out.Format(",\"av_trace\":{\"enabled\":%s,\"readable\":%s,\"recorded\":%llu,\"count\":%u,"
               "\"entries\":[",
               av_trace.enabled ? "true" : "false", av_trace.readable ? "true" : "false",
               static_cast<unsigned long long>(av_trace.recorded),
               static_cast<unsigned>(av_trace.count));
    for (uint32_t i = 0; i < av_trace.count; ++i) {
        const AvTraceFixedEntry& entry = av_trace.entries[i];
        if (i != 0) out.Raw(",");
        out.Format("{\"seq\":%llu,\"api\":", static_cast<unsigned long long>(entry.seq));
        FieldText(entry.api, field, sizeof(field));
        out.Escaped(field);
        out.Raw(",\"detail\":");
        FieldText(entry.detail, field, sizeof(field));
        out.Escaped(field);
        out.Format(",\"result\":\"0x%llx\"}", static_cast<unsigned long long>(entry.result));
    }
    out.Raw("]}");

    gpu::DredCaptureStateFixed dred;
    ReadDredCaptureStateFixed(&dred);
    out.Format(",\"dred\":{\"armed\":%s,\"capture_requested\":%s,\"readable\":%s,"
               "\"settings\":%s,\"settings1\":%s,\"auto_breadcrumbs\":%s,\"page_fault\":%s,"
               "\"breadcrumb_context\":%s}",
               dred.armed ? "true" : "false", dred.capture_requested ? "true" : "false",
               dred.readable ? "true" : "false", dred.settings ? "true" : "false",
               dred.settings1 ? "true" : "false", dred.auto_breadcrumbs ? "true" : "false",
               dred.page_fault ? "true" : "false",
               dred.breadcrumb_context ? "true" : "false");

    out.Raw(",\"switches\":[");
    SwitchNameList switches;
    CollectSwitchNames(&switches);
    for (unsigned i = 0; i < switches.count; ++i) {
        if (i != 0) out.Raw(",");
        out.Escaped(switches.names[i]);
    }
    out.Raw("]}");

    char path[MAX_PATH] = {};
    char temp[MAX_PATH] = {};
    char line[MAX_PATH + 96] = {};
    const int path_length = std::snprintf(
        path, sizeof(path), "%s\\blackwall-crash-evidence-%lu-%llu-%s.json", dir, pid, tick,
        phase);
    if (path_length <= 0 || static_cast<size_t>(path_length) >= sizeof(path)) {
        std::snprintf(line, sizeof(line),
                      "[Blackwall][crash-evidence] FAILED at %s (record path too long)\n", dir);
        WriteReport(line);
        return false;
    }
    const int temp_length = std::snprintf(temp, sizeof(temp), "%s.tmp", path);
    if (temp_length <= 0 || static_cast<size_t>(temp_length) >= sizeof(temp)) {
        std::snprintf(line, sizeof(line),
                      "[Blackwall][crash-evidence] FAILED at %s (temporary path too long)\n", path);
        WriteReport(line);
        return false;
    }
    if (out.truncated) {
        std::snprintf(line, sizeof(line), "[Blackwall][crash-evidence] FAILED at %s (truncated)\n",
                      path);
        WriteReport(line);
        return false;
    }
    const HANDLE file =
        CreateFileA(temp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        std::snprintf(line, sizeof(line), "[Blackwall][crash-evidence] FAILED at %s (%lu)\n", path,
                      static_cast<unsigned long>(GetLastError()));
        WriteReport(line);
        return false;
    }
    DWORD wrote = 0;
    const BOOL write_ok =
        WriteFile(file, record, static_cast<DWORD>(out.used), &wrote, nullptr);
    const DWORD write_error = write_ok ? 0ul : GetLastError();
    CloseHandle(file);
    if (!write_ok || wrote != static_cast<DWORD>(out.used)) {
        const DWORD error = write_error != 0 ? write_error : ERROR_WRITE_FAULT;
        DeleteFileA(temp);
        std::snprintf(line, sizeof(line), "[Blackwall][crash-evidence] FAILED at %s (%lu)\n", path,
                      static_cast<unsigned long>(error));
        WriteReport(line);
        return false;
    }
    if (!MoveFileExA(temp, path, MOVEFILE_REPLACE_EXISTING)) {
        const DWORD error = GetLastError();
        DeleteFileA(temp);
        std::snprintf(line, sizeof(line), "[Blackwall][crash-evidence] FAILED at %s (%lu)\n", path,
                      static_cast<unsigned long>(error));
        WriteReport(line);
        return false;
    }
    std::snprintf(line, sizeof(line), "[Blackwall][crash-evidence] written at %s\n", path);
    WriteReport(line);
    return true;
}

// ---------------------------------------------------------------------------
// Issue #624: bounded retention of the runner's own crash artifacts
// ---------------------------------------------------------------------------

// One `<pid>-<tick>-<phase>` stamp shared by a dump and its evidence record.
struct CrashArtifactKey {
    unsigned long long tick = 0;
    unsigned long pid = 0;
    char phase[16] = {};
};

int CompareCrashKeys(const CrashArtifactKey& a, const CrashArtifactKey& b) {
    if (a.tick != b.tick) return a.tick < b.tick ? -1 : 1;
    if (a.pid != b.pid) return a.pid < b.pid ? -1 : 1;
    return std::strcmp(a.phase, b.phase);
}

bool ParseCrashDigits(const char*& cursor, unsigned long long* out) {
    unsigned long long value = 0;
    unsigned digits = 0;
    while (*cursor >= '0' && *cursor <= '9' && digits < 20) {
        value = value * 10 + static_cast<unsigned long long>(*cursor - '0');
        ++cursor;
        ++digits;
    }
    if (digits == 0) return false;
    *out = value;
    return true;
}

// True only for the runner's own exact names:
// `blackwall-minidump-<pid>-<tick>-<phase>.dmp`,
// `blackwall-crash-evidence-<pid>-<tick>-<phase>.json` and the temporary name
// a write that crashed mid-replacement can leave behind,
// `blackwall-crash-evidence-<pid>-<tick>-<phase>.json.tmp`.
bool ParseCrashArtifactName(const char* name, bool* evidence, CrashArtifactKey* key) {
    const char* const dump_prefix = "blackwall-minidump-";
    const char* const evidence_prefix = "blackwall-crash-evidence-";
    const char* cursor = nullptr;
    const char* suffix = nullptr;
    if (std::strncmp(name, dump_prefix, std::strlen(dump_prefix)) == 0) {
        cursor = name + std::strlen(dump_prefix);
        *evidence = false;
        suffix = ".dmp";
    } else if (std::strncmp(name, evidence_prefix, std::strlen(evidence_prefix)) == 0) {
        cursor = name + std::strlen(evidence_prefix);
        *evidence = true;
        suffix = ".json";
    } else {
        return false;
    }
    unsigned long long pid = 0;
    unsigned long long tick = 0;
    if (!ParseCrashDigits(cursor, &pid)) return false;
    if (*cursor != '-') return false;
    ++cursor;
    if (!ParseCrashDigits(cursor, &tick)) return false;
    if (*cursor != '-') return false;
    ++cursor;
    size_t phase_length = 0;
    while ((*cursor >= 'a' && *cursor <= 'z') || (*cursor >= '0' && *cursor <= '9') ||
           *cursor == '_') {
        if (phase_length + 1 >= sizeof(key->phase)) return false;
        key->phase[phase_length++] = *cursor++;
    }
    key->phase[phase_length] = '\0';
    if (phase_length == 0) return false;
    const bool exact_suffix = std::strcmp(cursor, suffix) == 0;
    const bool evidence_temp = *evidence && std::strcmp(cursor, ".json.tmp") == 0;
    if (!exact_suffix && !evidence_temp) return false;
    key->pid = static_cast<unsigned long>(pid);
    key->tick = tick;
    return true;
}

// The newest `keep + 1` distinct stamps, sorted newest first. The extra slot is
// the threshold: it and anything older are deleted.
struct NewestCrashKeys {
    CrashArtifactKey keys[kMaxMinidumpKeep + 2];
    unsigned count = 0;
    unsigned limit = 0;

    explicit NewestCrashKeys(unsigned keep) : limit(keep + 1) {}

    void Offer(const CrashArtifactKey& key) {
        unsigned position = 0;
        while (position < count && CompareCrashKeys(keys[position], key) > 0) ++position;
        if (position < count && CompareCrashKeys(keys[position], key) == 0) return;
        if (position >= limit) return;
        const unsigned new_count = count < limit ? count + 1 : count;
        for (unsigned i = new_count - 1; i > position; --i) {
            keys[i] = keys[i - 1];
        }
        keys[position] = key;
        count = new_count;
    }
};

// Visits every runner-owned dump and evidence file in `directory`. Foreign
// files, subdirectories and names of another shape are never visited.
template <typename Visitor>
void ForEachCrashArtifact(const char* directory, Visitor visit) {
    char pattern[MAX_PATH] = {};
    const int length = std::snprintf(pattern, sizeof(pattern), "%s\\*", directory);
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(pattern)) return;
    WIN32_FIND_DATAA entry = {};
    const HANDLE find = FindFirstFileA(pattern, &entry);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        bool evidence = false;
        CrashArtifactKey key;
        if (!ParseCrashArtifactName(entry.cFileName, &evidence, &key)) continue;
        visit(entry.cFileName, evidence, key);
    } while (FindNextFileA(find, &entry) != FALSE);
    FindClose(find);
}

// Sweeps `directory` to `keep` groups. `protect`, when given, is the group this
// call just wrote: it is never deleted and it occupies one of the `keep`
// slots, so a pre-existing file whose stamp sorts above it (for example a
// future-dated or synthetic name) cannot push the fresh dump and record out.
CrashRetentionResult SweepCrashArtifacts(const char* directory, unsigned keep,
                                         const CrashArtifactKey* protect) {
    CrashRetentionResult result;
    result.keep = keep;
    NewestCrashKeys newest(keep + 1);
    bool protected_seen = false;
    ForEachCrashArtifact(directory,
                         [&](const char*, bool, const CrashArtifactKey& key) {
                             if (protect != nullptr && CompareCrashKeys(key, *protect) == 0) {
                                 protected_seen = true;
                                 return;
                             }
                             newest.Offer(key);
                         });
    // With a protected group present, `keep - 1` other groups are retained and
    // the threshold is the `keep`-th newest of the rest; without one, the
    // threshold is the `(keep + 1)`-th newest group, as before.
    const unsigned slots = protected_seen ? keep - 1 : keep;
    if (newest.count <= slots) {
        result.kept_groups = newest.count + (protected_seen ? 1u : 0u);
        return result;
    }
    result.kept_groups = slots + (protected_seen ? 1u : 0u);
    // `newest.keys[slots]` is the first group of the rest to delete, and every
    // unprotected group at or below it goes.
    const CrashArtifactKey threshold = newest.keys[slots];
    ForEachCrashArtifact(directory,
                         [&](const char* name, bool evidence, const CrashArtifactKey& key) {
                             if (protect != nullptr && CompareCrashKeys(key, *protect) == 0) return;
                             if (CompareCrashKeys(key, threshold) > 0) return;
                             char path[MAX_PATH] = {};
                             const int length =
                                 std::snprintf(path, sizeof(path), "%s\\%s", directory, name);
                             if (length <= 0 || static_cast<size_t>(length) >= sizeof(path)) return;
                             if (!DeleteFileA(path)) return;
                             if (evidence) result.removed_evidence += 1;
                             else result.removed_dumps += 1;
                         });
    return result;
}

void WriteSelfMinidump(EXCEPTION_POINTERS* info, const char* phase) {
    if (InterlockedCompareExchange(&g_minidump_taken, 1, 0) != 0) return;
    char dir[MAX_PATH] = {};
    const char* env = std::getenv("BLACKWALL_MINIDUMP_DIR");
    size_t dir_length = 0;
    if (env != nullptr && env[0] != '\0') {
        dir_length = std::strlen(env);
        if (dir_length >= sizeof(dir)) dir_length = 0;
        else std::memcpy(dir, env, dir_length + 1);
    }
    if (dir_length == 0) {
        const char* local = std::getenv("LOCALAPPDATA");
        if (local == nullptr || local[0] == '\0') local = ".";
        dir_length = static_cast<size_t>(
            std::snprintf(dir, sizeof(dir), "%s\\Blackwall\\minidumps", local));
        if (dir_length >= sizeof(dir)) {
            WriteReport("[Blackwall][minidump] FAILED at the default dump directory (path too long)\n");
            return;
        }
    }
    if (CreateDumpDirectory(dir) == 0) {
        char line[MAX_PATH + 96] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][minidump] FAILED at %s (dump directory path too long)\n", dir);
        WriteReport(line);
        return;
    }
    // One stamp for the dump and its evidence record, so retention sweeps them
    // as one group and the record sorts beside the dump it describes. The
    // stamp is wall-clock time (a FILETIME tick, 100 ns units since 1601), not
    // uptime: uptime resets at every boot, and an earlier session's file can
    // carry a larger uptime value than a fresh write, which would sort the
    // fresh pair below the sweep threshold and delete it in the same call.
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
    FILETIME now = {};
    GetSystemTimeAsFileTime(&now);
    const unsigned long long tick =
        (static_cast<unsigned long long>(now.dwHighDateTime) << 32) |
        static_cast<unsigned long long>(now.dwLowDateTime);
    bool dump_written = false;
    if (g_mini_dump_write_dump != nullptr) {
        char path[MAX_PATH] = {};
        const int written = std::snprintf(path, sizeof(path), "%s\\blackwall-minidump-%lu-%llu-%s.dmp",
                                          dir, pid, tick, phase);
        if (written <= 0 || static_cast<size_t>(written) >= sizeof(path)) {
            char line[256] = {};
            std::snprintf(line, sizeof(line),
                          "[Blackwall][minidump] FAILED at %s (dump path too long)\n", dir);
            WriteReport(line);
        } else {
            const HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                            FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) {
                char line[256] = {};
                std::snprintf(line, sizeof(line),
                              "[Blackwall][minidump] create failed (%lu): %s\n",
                              static_cast<unsigned long>(GetLastError()), path);
                WriteReport(line);
            } else {
                MINIDUMP_EXCEPTION_INFORMATION exception_param = {};
                if (info != nullptr) {
                    exception_param.ThreadId = GetCurrentThreadId();
                    exception_param.ExceptionPointers = info;
                    exception_param.ClientPointers = FALSE;
                }
                const MINIDUMP_TYPE dump_type = static_cast<MINIDUMP_TYPE>(
                    MiniDumpWithProcessThreadData | MiniDumpWithThreadInfo |
                    MiniDumpWithUnloadedModules | MiniDumpWithCodeSegs);
                // The guest-breakpoint watcher's and the register-capture probe's 0xCC
                // bytes must not be in the dump: the dump is evidence about the bytes the
                // title shipped, and a run that dies at a guest fail-fast never reaches
                // the watchers' own remove. Put the shipped bytes back for the write and
                // arm again after; a run that survives this fault keeps counting (hits
                // inside the write go uncounted, and a site with a step in flight can
                // count one hit over).
                runtime::QuiesceGuestBreakpointBytes();
                runtime::QuiesceGuestRegProbeBytes();
                const BOOL ok = g_mini_dump_write_dump(
                    GetCurrentProcess(), GetCurrentProcessId(), file, dump_type,
                    info != nullptr ? &exception_param : nullptr, nullptr, nullptr);
                runtime::RearmGuestRegProbeBytes();
                runtime::RearmGuestBreakpointBytes();
                const DWORD error = ok ? 0u : GetLastError();
                CloseHandle(file);
                dump_written = ok != FALSE;
                char line[MAX_PATH + 96] = {};
                std::snprintf(line, sizeof(line),
                              "[Blackwall][minidump] %s at %s (%lu)\n", ok ? "written" : "FAILED",
                              path, static_cast<unsigned long>(error));
                WriteReport(line);
            }
        }
    }
    // The evidence record goes beside the dump whether or not the dump itself
    // could be written: a failed dump is the crash that most needs a record.
    WriteCrashEvidence(info, phase, dir, pid, tick, dump_written);
    // Issue #925: after the crash evidence record is written, flush the live
    // run evidence session with the crash class and the fault line. The check
    // runs before any allocation so a run that asked for no evidence record
    // keeps the allocation-free fault path unchanged.
    if (const char* evidence_out = std::getenv(kRunEvidenceOutSwitchName);
        evidence_out != nullptr && evidence_out[0] != '\0') {
        const unsigned long code = info != nullptr && info->ExceptionRecord != nullptr
                                       ? static_cast<unsigned long>(
                                             info->ExceptionRecord->ExceptionCode)
                                       : 0ul;
        char fault_line[kRunEvidenceFaultLineCapacity] = {};
        std::snprintf(fault_line, sizeof(fault_line), "crash %s (0x%08lX) phase=%s",
                      ExceptionCodeName(code), code, phase != nullptr ? phase : "");
        RunEvidenceExitFlush observation;
        observation.exit_class = kRunEvidenceExitCrash;
        observation.fault = fault_line;
        observation.device_lost = RunEvidenceDeviceLostObserved();
        (void)FlushRunEvidenceOnExit(observation);
    }
    // Retention runs last, once the dump and the record are closed, and deletes
    // the runner's own names only. The group this call just wrote is exempt so
    // a pre-existing file with a larger stamp never removes the fresh pair.
    CrashArtifactKey fresh;
    fresh.tick = tick;
    fresh.pid = pid;
    std::snprintf(fresh.phase, sizeof(fresh.phase), "%s", phase);
    const CrashRetentionResult retention =
        SweepCrashArtifacts(dir, MinidumpKeepFromEnvironment(), &fresh);
    char line[192] = {};
    std::snprintf(line, sizeof(line),
                  "[Blackwall][minidump] retention keep=%u kept=%u removed=%u dump(s), %u "
                  "evidence file(s)\n",
                  retention.keep, retention.kept_groups, retention.removed_dumps,
                  retention.removed_evidence);
    WriteReport(line);
}

LONG WINAPI TraceFilter(EXCEPTION_POINTERS* info) {
    if (!info || !info->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    // Issue #834: the frame cap's clean stop reaches the guest-call wrapper as
    // a clean return of 0; it is not a fault and is never traced.
    if (code == kGuestCleanStopExceptionCode) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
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
    // The dump goes down first, while the context the OS captured is intact
    // and before anything in the report itself can fault a second time.
    if ((code == 0xC0000005u || code == 0xC0000409u) && rip >= kGuestBase && rip < kGuestLimit &&
        param1 < 0x10000u) {
        WriteSelfMinidump(info, "guest");
    }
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

// Issue #774: the boot-trace block from the fixed snapshot, the same lines and
// labels FormatBootTrace prints, formatted with no allocation.
void AppendFixedBootField(FixedText* out, const char* label, uint64_t count, double ms,
                          const char* value, const char* status) {
    char head[128] = {};
    std::snprintf(head, sizeof(head), "  %-17s %6llu", label,
                  static_cast<unsigned long long>(count));
    out->Raw(head);
    if (value == nullptr || value[0] == '\0') {
        out->Raw("  (none recorded)\n");
        return;
    }
    if (ms >= 0.0) {
        char when[48] = {};
        std::snprintf(when, sizeof(when), "  last +%.1f ms  ", ms);
        out->Raw(when);
    } else {
        out->Raw("  last              ");
    }
    out->Raw(value);
    if (status != nullptr && status[0] != '\0') {
        out->Raw(" [");
        out->Raw(status);
        out->Raw("]");
    }
    out->Raw("\n");
}

void AppendFixedBootTrace(FixedText* out) {
    BootTraceFixedSnapshot trace;
    ReadBootTraceFixed(&trace);
    if (!trace.enabled) return;
    if (trace.files_opened == 0 && trace.imports_resolved == 0 && trace.calls == 0 &&
        trace.shim_files_opened == 0 && trace.delay_loads_resolved == 0 &&
        trace.last_import[0] == '\0' && trace.last_call[0] == '\0') {
        return;
    }
    out->Raw(
        "[Blackwall][boot-trace] in-process start-up, times are ms after the trace was armed\n");
    if (!trace.readable) {
        out->Raw("  (the recorder's lock was held by the faulting thread; the fields are not "
                 "trustworthy)\n");
    }
    AppendFixedBootField(out, "files opened:", trace.files_opened, trace.last_file_ms,
                         trace.last_file, trace.last_file_status);
    AppendFixedBootField(out, "shim opens:", trace.shim_files_opened, trace.last_shim_file_ms,
                         trace.last_shim_file, trace.last_shim_file_origin);
    AppendFixedBootField(out, "delay-loads:", trace.delay_loads_resolved,
                         trace.last_delay_load_ms, trace.last_delay_load,
                         trace.last_delay_load_status);
    AppendFixedBootField(out, "imports resolved:", trace.imports_resolved, trace.last_import_ms,
                         trace.last_import, trace.last_import_route);
    AppendFixedBootField(out, "routed calls:", trace.calls, -1.0, trace.last_call, "");
}

// Issue #774: the whole report into a fixed buffer with no heap use. Same
// fields and layout as the old string builder, so the normal report is
// unchanged; the symbol table, symbol text and impact summary use static
// scratch because this runs on the faulting thread's stack.
size_t FormatCrashReportIntoFixed(const char* context, const void* exception_pointers, char* out,
                                  size_t capacity) {
    if (out == nullptr || capacity == 0) return 0;
    // Issue #1015: the symbol, symbol text and impact buffers below are static.
    // The spin lock serializes them across faulting threads; the per-thread
    // recursion depth lets the filter's own call (which holds the lock) through.
    ReportLockGuard lock;
    out[0] = '\0';
    FixedText text{out, capacity};
    text.Raw("[Blackwall][crash] ");
    text.Raw(context != nullptr && context[0] != '\0' ? context : "unhandled exception");
    const EXCEPTION_POINTERS* pointers =
        static_cast<const EXCEPTION_POINTERS*>(exception_pointers);
    if (pointers != nullptr && pointers->ExceptionRecord != nullptr &&
        runtime::IsMsvcCppException(pointers->ExceptionRecord->ExceptionCode)) {
        char type_names[1024] = {};
        if (runtime::DecodeMsvcThrowTypesFromRecordFixed(
                pointers->ExceptionRecord->ExceptionCode,
                pointers->ExceptionRecord->ExceptionInformation,
                pointers->ExceptionRecord->NumberParameters,
                reinterpret_cast<uint64_t>(pointers->ExceptionRecord->ExceptionAddress),
                type_names, sizeof(type_names))) {
            text.Raw("\n  C++ exception type: ");
            text.Raw(type_names);
        }
    }
    static FixedCrashSymbol symbol;
    SymbolizeExceptionFixed(exception_pointers, &symbol);
    static char symbol_text[4096];
    FormatCrashSymbolText(symbol, symbol_text, sizeof(symbol_text));
    text.Raw("\n  ");
    for (const char* p = symbol_text; *p != '\0'; ++p) {
        if (*p == '\n') {
            text.Raw("\n  ");
        } else {
            text.Put(*p);
        }
    }
    text.Raw("\n");
    AppendFixedBootTrace(&text);
    static char impact[8192];
    if (FormatGlobalImpactSummaryNonBlockingFixed(impact, sizeof(impact), 8) != 0) {
        text.Raw(impact);
    }
    return text.used;
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* info) {
    if (t_reporting) {
        return g_previous ? g_previous(info) : EXCEPTION_CONTINUE_SEARCH;
    }
    t_reporting = true;
    ReportLockGuard lock;
    // Issue #569: the observer records the fault first, so the caller's own
    // document carries the exception even when the report below cannot run.
    if (g_fault_observer != nullptr) {
        CrashFaultInfo fault;
        if (info != nullptr && info->ExceptionRecord != nullptr) {
            fault.code = static_cast<uint32_t>(info->ExceptionRecord->ExceptionCode);
            fault.fault_address = static_cast<uint64_t>(
                reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress));
        }
        g_fault_observer(fault);
    }
    // The backstop dump: a fatal shape the first-chance gate did not name
    // still leaves a dump behind, whatever killed the process after this.
    WriteSelfMinidump(info, "unhandled");
    // Issue #774: format into the static buffer with no heap use. The file sink
    // is finished before the report's first stderr write.
    const size_t length = FormatCrashReportIntoFixed(g_context, info, g_report, sizeof(g_report));
    if (g_report_file != INVALID_HANDLE_VALUE) {
        runtime::WriteRawHandle(g_report_file, g_report, length);
    }
    runtime::WriteRawHandle(runtime::RawStderrHandle(), g_report, length);
    t_reporting = false;
    // The drive mapping and anything else already chained still has to run.
    return g_previous ? g_previous(info) : EXCEPTION_CONTINUE_SEARCH;
}

#endif  // _WIN32

}  // namespace

size_t FormatCrashReportFixed(const char* context, const void* exception_pointers, char* out,
                              size_t capacity) {
    if (out == nullptr || capacity == 0) return 0;
#if defined(_WIN32)
    return FormatCrashReportIntoFixed(context, exception_pointers, out, capacity);
#else
    // A host without Windows exception structures has no fault path to keep
    // allocation-free; the text keeps the same fields.
    std::string text = "[Blackwall][crash] ";
    text += (context != nullptr && context[0] != '\0') ? context : "unhandled exception";
    (void)exception_pointers;
    text += "\n  (no exception structures on this host)\n";
    text += FormatBootTrace();
    text += FormatGlobalImpactSummaryNonBlocking(8);
    const size_t length = text.size() < capacity - 1 ? text.size() : capacity - 1;
    std::memcpy(out, text.data(), length);
    out[length] = '\0';
    return length;
#endif
}

std::string FormatCrashReport(const std::string& context, const void* exception_pointers) {
    char buffer[kCrashReportCapacity] = {};
    FormatCrashReportFixed(context.c_str(), exception_pointers, buffer, sizeof(buffer));
    return std::string(buffer);
}

void SetCrashFaultObserver(CrashFaultObserver observer) {
#if defined(_WIN32)
    g_fault_observer = observer;
#else
    (void)observer;
#endif
}

void InstallCrashReporter(const std::string& context) {
#if defined(_WIN32)
    // Copy the context with a truncating copy: a longer name loses its tail
    // rather than growing the buffer a faulting process writes from.
    std::snprintf(g_context, sizeof(g_context), "%s", context.c_str());
    // Issue #774: the append handle is opened here, while the heap is healthy,
    // so the fault path only writes to it.
    OpenCrashReportFile();
    // Issue #774: the impact counter builds its empty table on first use (its
    // list sentinel allocates), so prime it here while the heap is healthy and
    // the fault path only reads it.
    char impact_warm[1] = {};
    FormatGlobalImpactSummaryNonBlockingFixed(impact_warm, sizeof(impact_warm), 0);
    // Issue #766: touch the AV trace and DRED state pages here too, so the
    // fault path reads pages that already exist instead of mapping them while
    // the process is faulted.
    AvTraceFixedSnapshot av_trace_warm;
    ReadAvTraceFixed(&av_trace_warm);
    gpu::DredCaptureStateFixed dred_warm;
    ReadDredCaptureStateFixed(&dred_warm);
    if (g_installed) {
        return;
    }
    t_reporting = false;
    g_previous = SetUnhandledExceptionFilter(&CrashFilter);
    g_installed = true;
    ArmSelfMinidump();
    if (!g_tracing && (std::getenv("BLACKWALL_AV_TRACE") || std::getenv("BLACKWALL_TRACE_AV"))) {
        g_trace_handle = AddVectoredExceptionHandler(1u, &TraceFilter);
        g_tracing = g_trace_handle != nullptr;
        WriteReport(g_tracing ? "[Blackwall][av-trace] first-chance tracer installed\n"
                              : "[Blackwall][av-trace] tracer install FAILED\n");
        // Issue #1015: save the handlers the CRT carried before replacing them
        // so RemoveCrashReporter puts them back for the caller's next phase.
        const CrashSignalHandler previous_signal = std::signal(SIGABRT, &AbortSignalHandler);
        g_previous_signal_handler =
            previous_signal != SIG_ERR ? previous_signal : SIG_DFL;
        g_previous_terminate_handler = std::set_terminate(&TerminateHandler);
        g_previous_invalid_parameter_handler =
            _set_invalid_parameter_handler(&InvalidParameterHandler);
        g_previous_purecall_handler = _set_purecall_handler(&PurecallHandler);
        g_abort_hooks_installed = true;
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
    // Issue #1015: put back the CRT signal, terminate, invalid-parameter and
    // purecall handlers the reporter replaced at install time.
    if (g_abort_hooks_installed) {
        std::signal(SIGABRT, g_previous_signal_handler);
        if (g_previous_terminate_handler != nullptr) {
            std::set_terminate(g_previous_terminate_handler);
        }
        _set_invalid_parameter_handler(g_previous_invalid_parameter_handler);
        _set_purecall_handler(g_previous_purecall_handler);
        g_previous_signal_handler = SIG_DFL;
        g_previous_terminate_handler = nullptr;
        g_previous_invalid_parameter_handler = nullptr;
        g_previous_purecall_handler = nullptr;
        g_abort_hooks_installed = false;
    }
    SetUnhandledExceptionFilter(g_previous);
    g_previous = nullptr;
    g_installed = false;
    t_reporting = false;
    g_context[0] = 0;
    if (g_report_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_report_file);
        g_report_file = INVALID_HANDLE_VALUE;
    }
#endif
}

bool CrashReporterInstalled() {
#if defined(_WIN32)
    return g_installed;
#else
    return false;
#endif
}

namespace {

unsigned NormalizeMinidumpKeep(unsigned keep) {
    if (keep == 0) return kDefaultMinidumpKeep;
    return keep > kMaxMinidumpKeep ? kMaxMinidumpKeep : keep;
}

}  // namespace

unsigned MinidumpKeepFromEnvironment() {
    const char* raw = std::getenv("BLACKWALL_MINIDUMP_KEEP");
    if (raw == nullptr || raw[0] == '\0') return kDefaultMinidumpKeep;
    unsigned long value = 0;
    for (const char* p = raw; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return kDefaultMinidumpKeep;
        if (value <= 1000000ul) value = value * 10ul + static_cast<unsigned long>(*p - '0');
    }
    if (value == 0) return kDefaultMinidumpKeep;
    if (value > kMaxMinidumpKeep) return kMaxMinidumpKeep;
    return static_cast<unsigned>(value);
}

CrashRetentionResult PruneCrashArtifacts(const char* directory, unsigned keep) {
    const unsigned applied = NormalizeMinidumpKeep(keep);
    if (directory == nullptr || directory[0] == '\0') {
        CrashRetentionResult result;
        result.keep = applied;
        return result;
    }
#if defined(_WIN32)
    return SweepCrashArtifacts(directory, applied, nullptr);
#else
    CrashRetentionResult result;
    result.keep = applied;
    return result;
#endif
}

}  // namespace blackwall
