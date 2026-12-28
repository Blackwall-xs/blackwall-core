// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/boot_trace.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace blackwall {

namespace {

// The switch. -1 means "not decided yet", and the first reader takes the answer
// from the environment; an explicit SetBootTraceEnabled always wins over it.
std::atomic<int> g_enabled{-1};

std::mutex g_mutex;
bool g_armed = false;
std::chrono::steady_clock::time_point g_armed_at{};

// Counted without the lock, so a report formatted by a thread that holds it
// still carries them.
std::atomic<uint64_t> g_files_opened{0};
std::atomic<uint64_t> g_imports_resolved{0};

std::string g_last_file;
std::string g_last_file_status;
double g_last_file_ms = -1.0;

// --- The two observations a shim makes --------------------------------------
//
// A shim is a DLL that links this module itself, so its statics are *not* the
// runner's: a record the DirectStorage shim made in its own copy would never
// reach the crash report the runner formats. These two fields therefore live in
// one page every module of the process maps (a named mapping keyed by the
// process id), and the spin lock in that page is the only lock across them. A
// writer holds it for the length of one memcpy, so a spin is enough and a
// faulting thread is never made to wait on a mutex another module owns.
struct SharedTrace {
    volatile long lock;
    // Whether the process is tracing, so a module that was never told answers
    // the way the module that armed the trace did.
    volatile long armed;
    uint64_t shim_files_opened;
    uint64_t delay_loads_resolved;
    double shim_file_ms;
    double delay_load_ms;
    char shim_file[260];
    char shim_file_origin[32];
    char shim_file_status[72];
    char delay_load[260];
    char delay_load_status[16];
    // Issue #1208: the last boot stage mark, shared so the shim and the runner
    // read one value.
    char boot_stage[48];
};

#if defined(_WIN32)

SharedTrace* SharedTracePage() {
    static SharedTrace* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        // Issue #774: the mapping name is built in a fixed buffer. The crash
        // path can be the first caller, and a std::wstring here would allocate
        // inside the fault.
        wchar_t name[64] = L"Local\\BlackwallBootTrace-";
        size_t at = 0;
        while (name[at] != L'\0') ++at;
        const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
        wchar_t digits[16] = {};
        size_t digit_count = 0;
        unsigned long value = pid;
        do {
            digits[digit_count++] = static_cast<wchar_t>(L'0' + value % 10ul);
            value /= 10ul;
        } while (value != 0ul);
        while (digit_count > 0 && at + 1 < sizeof(name) / sizeof(name[0])) {
            name[at++] = digits[--digit_count];
        }
        name[at] = L'\0';
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedTrace), name);
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedTrace));
            if (view != nullptr) {
                page = static_cast<SharedTrace*>(view);
            }
        }
    });
    // A host that refused the mapping still records, into this module's copy:
    // the fields are then as local as the rest of the trace.
    static SharedTrace local{};
    return page != nullptr ? page : &local;
}

void LockShared(SharedTrace& shared) {
    while (InterlockedCompareExchange(&shared.lock, 1, 0) != 0) {
        YieldProcessor();
    }
}

// The crash path's read of the page never spins: the faulting thread may be
// inside a recorder call and holding this lock itself, so a busy lock is
// reported rather than waited for (issue #624).
bool TryLockShared(SharedTrace& shared) {
    return InterlockedCompareExchange(&shared.lock, 1, 0) == 0;
}

void UnlockShared(SharedTrace& shared) { InterlockedExchange(&shared.lock, 0); }

bool SharedArmed() { return SharedTracePage()->armed != 0; }

void SetSharedArmed(bool armed) { InterlockedExchange(&SharedTracePage()->armed, armed ? 1 : 0); }

#else

SharedTrace* SharedTracePage() {
    static SharedTrace local{};
    return &local;
}

void LockShared(SharedTrace&) {}
bool TryLockShared(SharedTrace&) { return true; }
void UnlockShared(SharedTrace&) {}

bool SharedArmed() { return SharedTracePage()->armed != 0; }

void SetSharedArmed(bool armed) { SharedTracePage()->armed = armed ? 1 : 0; }

#endif

void CopyInto(char* destination, size_t capacity, const std::string& value) {
    const size_t count = value.size() < capacity - 1 ? value.size() : capacity - 1;
    std::memcpy(destination, value.data(), count);
    destination[count] = '\0';
}

void CopyInto(char* destination, size_t capacity, const char* value) {
    if (capacity == 0) return;
    size_t count = 0;
    while (count + 1 < capacity && value[count] != '\0') ++count;
    std::memcpy(destination, value, count);
    destination[count] = '\0';
}

std::string CopyOut(const char* source, size_t capacity) {
    size_t length = 0;
    while (length < capacity && source[length] != '\0') {
        ++length;
    }
    return std::string(source, length);
}
std::string g_last_import;
std::string g_last_import_route;
double g_last_import_ms = -1.0;
std::vector<std::string> g_call_names;  // id N (1-based) is g_call_names[N - 1]

double MsSinceArm() {
    if (!g_armed) {
        return -1.0;
    }
    const auto now = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(now - g_armed_at).count();
}

#if defined(_WIN32)

// The tracing thunks.
//
// One reservation holds the two cells every thunk writes and the thunks
// themselves, so the `mov`, the `lock inc` and the `jmp` all reach their operand
// with a 32-bit rip-relative displacement whichever end of the region a thunk
// sits at. The first chunk is committed when the trace is armed; later chunks
// only when a thunk is written into them.
//
// Slot layout (32 bytes):
//   +0   C7 05 <disp32> <imm32>   mov dword ptr [rip+disp32], id     (10 bytes)
//   +10  F0 48 FF 05 <disp32>     lock inc qword ptr [rip+disp32]   (8 bytes)
//   +18  FF 25 <disp32 = 0>       jmp qword ptr [rip+0]             (6 bytes)
//   +24  <target: 8 bytes>
//
// None of the three touches a register, a flag or the stack, so the guest cannot
// tell the thunk from the function it imported. The header holds the last id at
// +0 and the call count at +8.
constexpr size_t kSlotSize = 32;
constexpr size_t kHeaderSize = 16;
constexpr size_t kLastIdOffset = 0;
constexpr size_t kCallCountOffset = 8;
constexpr size_t kCommitChunk = 64 * 1024;
constexpr size_t kReserveSize = 1024 * 1024;

uint8_t* g_region = nullptr;
size_t g_committed = 0;
size_t g_thunks = 0;

void ReleaseThunks() {
    if (g_region) {
        VirtualFree(g_region, 0, MEM_RELEASE);
    }
    g_region = nullptr;
    g_committed = 0;
    g_thunks = 0;
}

// Commits the chunk that holds byte `needed` of the reservation. The first call
// makes the reservation itself.
bool CommitUpTo(size_t needed) {
    if (!g_region) {
        g_region = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, kReserveSize, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        if (!g_region) {
            return false;
        }
        g_committed = kCommitChunk;
    }
    while (needed > g_committed) {
        const size_t left = kReserveSize - g_committed;
        const size_t chunk = left < kCommitChunk ? left : kCommitChunk;
        if (!VirtualAlloc(g_region + g_committed, chunk, MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
            return false;
        }
        g_committed += chunk;
    }
    return true;
}

// Writes the thunk for `id` and answers it, or null when it cannot be written.
// Called with the state lock held.
void* WriteThunk(uint32_t id, void* target) {
    const size_t offset = kHeaderSize + g_thunks * kSlotSize;
    if (offset + kSlotSize > kReserveSize) {
        return nullptr;
    }
    if (!CommitUpTo(offset + kSlotSize)) {
        return nullptr;
    }
    uint8_t* thunk = g_region + offset;
    const intptr_t region_address = reinterpret_cast<intptr_t>(g_region);
    // Every displacement counts from the end of the instruction that carries it.
    const int64_t last_id_delta =
        static_cast<int64_t>(region_address + static_cast<intptr_t>(kLastIdOffset)) -
        static_cast<int64_t>(reinterpret_cast<intptr_t>(thunk + 10));
    const int64_t count_delta =
        static_cast<int64_t>(region_address + static_cast<intptr_t>(kCallCountOffset)) -
        static_cast<int64_t>(reinterpret_cast<intptr_t>(thunk + 18));
    if (last_id_delta < INT32_MIN || last_id_delta > INT32_MAX || count_delta < INT32_MIN ||
        count_delta > INT32_MAX) {
        return nullptr;
    }
    const int32_t last_id_disp = static_cast<int32_t>(last_id_delta);
    const int32_t count_disp = static_cast<int32_t>(count_delta);
    const int32_t call_id = static_cast<int32_t>(id);
    uint8_t code[24] = {0xC7, 0x05};  // mov dword ptr [rip+disp32], id
    std::memcpy(code + 2, &last_id_disp, sizeof(last_id_disp));
    std::memcpy(code + 6, &call_id, sizeof(call_id));
    code[10] = 0xF0;  // lock
    code[11] = 0x48;  // REX.W
    code[12] = 0xFF;  // inc r/m64
    code[13] = 0x05;
    std::memcpy(code + 14, &count_disp, sizeof(count_disp));
    code[18] = 0xFF;  // jmp qword ptr [rip+0]
    code[19] = 0x25;
    const int32_t target_disp = 0;
    std::memcpy(code + 20, &target_disp, sizeof(target_disp));
    std::memcpy(thunk, code, sizeof(code));
    uint64_t target_address = reinterpret_cast<uint64_t>(target);
    std::memcpy(thunk + 24, &target_address, sizeof(target_address));
    ++g_thunks;
    FlushInstructionCache(GetCurrentProcess(), thunk, kSlotSize);
    return thunk;
}

uint32_t LastCallId() {
    if (!g_region) {
        return 0;
    }
    return *reinterpret_cast<volatile uint32_t*>(g_region + kLastIdOffset);
}

uint64_t CallCount() {
    if (!g_region) {
        return 0;
    }
    return *reinterpret_cast<volatile uint64_t*>(g_region + kCallCountOffset);
}

#else  // !_WIN32

void ReleaseThunks() {}
void* WriteThunk(uint32_t, void*) { return nullptr; }
uint32_t LastCallId() { return 0; }
uint64_t CallCount() { return 0; }

#endif  // _WIN32

void ResetStateLocked() {
    g_files_opened.store(0, std::memory_order_relaxed);
    g_imports_resolved.store(0, std::memory_order_relaxed);
    g_last_file.clear();
    g_last_file_status.clear();
    g_last_file_ms = -1.0;
    {
        SharedTrace& shared = *SharedTracePage();
        LockShared(shared);
        shared.shim_files_opened = 0;
        shared.delay_loads_resolved = 0;
        shared.shim_file_ms = -1.0;
        shared.delay_load_ms = -1.0;
        shared.shim_file[0] = '\0';
        shared.shim_file_origin[0] = '\0';
        shared.shim_file_status[0] = '\0';
        shared.delay_load[0] = '\0';
        shared.delay_load_status[0] = '\0';
        UnlockShared(shared);
    }
    g_last_import.clear();
    g_last_import_route.clear();
    g_last_import_ms = -1.0;
    g_call_names.clear();
    ReleaseThunks();
}

std::string Utf8FromWide(const std::wstring& wide) {
#if defined(_WIN32)
    if (wide.empty()) {
        return std::string();
    }
    const int input = static_cast<int>(wide.size());
    const int length = WideCharToMultiByte(CP_UTF8, 0, wide.data(), input, nullptr, 0, nullptr,
                                           nullptr);
    if (length <= 0) {
        return std::string();
    }
    std::string utf8(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), input, utf8.data(), length, nullptr, nullptr);
    return utf8;
#else
    std::string text;
    text.reserve(wide.size());
    for (const wchar_t c : wide) {
        text.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    return text;
#endif
}

std::string Trim(const std::string& text, size_t capacity) {
    if (text.size() <= capacity) {
        return text;
    }
    std::string cut = text.substr(0, capacity);
    cut += "...";
    return cut;
}

void AppendField(std::string* out, const char* label, uint64_t count, double ms,
                 const std::string& value, const std::string& status) {
    char head[128] = {};
    std::snprintf(head, sizeof(head), "  %-17s %6llu", label,
                  static_cast<unsigned long long>(count));
    *out += head;
    if (value.empty()) {
        *out += "  (none recorded)\n";
        return;
    }
    if (ms >= 0.0) {
        char when[48] = {};
        std::snprintf(when, sizeof(when), "  last +%.1f ms  ", ms);
        *out += when;
    } else {
        *out += "  last              ";
    }
    *out += Trim(value, 240);
    if (!status.empty()) {
        *out += " [";
        *out += status;
        *out += "]";
    }
    *out += "\n";
}

}  // namespace

bool BootTraceEnabled() {
    // The switch is the process's, not a module's: the runner arms the trace and
    // the shims it loads record into the same page, so a module the runner never
    // called answers what the page says.
    if (SharedArmed()) {
        return true;
    }
    int state = g_enabled.load(std::memory_order_relaxed);
    if (state < 0) {
        // The one place the two spellings of the switch meet: with the flag
        // absent, the environment decides.
        // Issue #774: read in place. The crash path can reach this on its
        // first call, and _dupenv_s would allocate a copy of the value.
        const char* value = std::getenv("BLACKWALL_BOOT_TRACE");
        state = (value && value[0] != '\0' && value[0] != '0') ? 1 : 0;
        g_enabled.store(state, std::memory_order_relaxed);
    }
    return state == 1;
}

void SetBootTraceStage(const char* stage) {
    SharedTrace& shared = *SharedTracePage();
    LockShared(shared);
    CopyInto(shared.boot_stage, sizeof(shared.boot_stage), stage != nullptr ? stage : "");
    UnlockShared(shared);
}

std::string CurrentBootTraceStage() {
    SharedTrace& shared = *SharedTracePage();
    LockShared(shared);
    std::string stage = CopyOut(shared.boot_stage, sizeof(shared.boot_stage));
    UnlockShared(shared);
    return stage;
}

void SetBootTraceEnabled(bool enabled) {
    const int previous = g_enabled.exchange(enabled ? 1 : 0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!enabled) {
        g_armed = false;
        SetSharedArmed(false);
        ResetStateLocked();
        return;
    }
    if (previous == 1 && g_armed) {
        return;  // already armed: keep what it recorded
    }
    // A trace that is armed again starts empty: the thunks of the previous arm
    // are released so nothing the guest still holds writes into a state that is
    // gone.
    ResetStateLocked();
    g_armed_at = std::chrono::steady_clock::now();
    g_armed = true;
    // Published last: a module that sees it armed finds the page already reset.
    SetSharedArmed(true);
}

void* TraceImportResolution(const std::string& module,
                            const std::string& symbol,
                            const char* route,
                            void* target) {
    if (!BootTraceEnabled()) {
        return target;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_armed) {
        return target;
    }
    g_last_import = module;
    g_last_import += "!";
    g_last_import += symbol;
    g_last_import_route = route ? route : "";
    g_last_import_ms = MsSinceArm();
    g_imports_resolved.fetch_add(1, std::memory_order_relaxed);
    const uint32_t id = static_cast<uint32_t>(g_call_names.size() + 1);
    g_call_names.push_back(g_last_import);
    if (target == nullptr) {
        // An import with no address binds nothing: it is recorded, and no slot
        // is invented for it.
        return target;
    }
    void* thunk = WriteThunk(id, target);
    return thunk ? thunk : target;
}

void RecordBootFileOpened(const std::string& path, bool opened, uint32_t error) {
    if (!BootTraceEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_armed) {
        return;
    }
    g_last_file = path;
    if (opened) {
        g_last_file_status = "opened";
    } else {
        char status[64] = {};
        std::snprintf(status, sizeof(status), "failed, host error %lu",
                      static_cast<unsigned long>(error));
        g_last_file_status = status;
    }
    g_last_file_ms = MsSinceArm();
    g_files_opened.fetch_add(1, std::memory_order_relaxed);
}

void RecordBootFileOpened(const std::wstring& path, bool opened, uint32_t error) {
    if (!BootTraceEnabled()) {
        return;
    }
    RecordBootFileOpened(Utf8FromWide(path), opened, error);
}

void RecordBootShimFileOpened(const std::string& origin,
                              const std::string& path,
                              bool opened,
                              uint32_t error) {
    if (!BootTraceEnabled()) {
        return;
    }
    std::string status = "opened";
    if (!opened) {
        char text[72] = {};
        std::snprintf(text, sizeof(text), "failed, host error %lu",
                      static_cast<unsigned long>(error));
        status = text;
    }
    // The recorder's own lock is the module's, so the shared page is the only
    // state two modules can agree on.
    const double ms = MsSinceArm();
    SharedTrace& shared = *SharedTracePage();
    LockShared(shared);
    shared.shim_files_opened += 1;
    shared.shim_file_ms = ms;
    CopyInto(shared.shim_file, sizeof(shared.shim_file), path);
    CopyInto(shared.shim_file_origin, sizeof(shared.shim_file_origin), origin);
    CopyInto(shared.shim_file_status, sizeof(shared.shim_file_status), status);
    UnlockShared(shared);
}

void RecordBootShimFileOpened(const std::string& origin,
                              const std::wstring& path,
                              bool opened,
                              uint32_t error) {
    if (!BootTraceEnabled()) {
        return;
    }
    RecordBootShimFileOpened(origin, Utf8FromWide(path), opened, error);
}

void RecordBootDelayLoad(const std::string& module,
                         const std::string& symbol,
                         bool resolved) {
    if (!BootTraceEnabled()) {
        return;
    }
    const std::string name = module + "!" + symbol;
    const double ms = MsSinceArm();
    SharedTrace& shared = *SharedTracePage();
    LockShared(shared);
    shared.delay_loads_resolved += 1;
    shared.delay_load_ms = ms;
    CopyInto(shared.delay_load, sizeof(shared.delay_load), name);
    CopyInto(shared.delay_load_status, sizeof(shared.delay_load_status),
             resolved ? "resolved" : "unresolved");
    UnlockShared(shared);
}

BootTraceSnapshot ReadBootTrace() {
    BootTraceSnapshot snapshot;
    snapshot.files_opened = g_files_opened.load(std::memory_order_relaxed);
    snapshot.imports_resolved = g_imports_resolved.load(std::memory_order_relaxed);
    snapshot.calls = CallCount();
    // The state lock is never waited for: a crash report is formatted by the
    // thread that has already faulted, and that thread may be the one holding
    // it. What is written without the lock - the counts and the thunks' two
    // cells - is read before it.
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        snapshot.readable = false;
        return snapshot;
    }
    snapshot.last_file = g_last_file;
    snapshot.last_file_status = g_last_file_status;
    snapshot.last_file_ms = g_last_file_ms;

    snapshot.last_import = g_last_import;
    snapshot.last_import_route = g_last_import_route;
    snapshot.last_import_ms = g_last_import_ms;
    const uint32_t last_id = LastCallId();
    if (last_id != 0 && static_cast<size_t>(last_id) <= g_call_names.size()) {
        snapshot.last_call = g_call_names[last_id - 1];
    }
    {
        SharedTrace& shared = *SharedTracePage();
        if (!TryLockShared(shared)) {
            // The faulting thread may hold the page lock inside a recorder
            // call; never wait for it. The mutex-protected fields above are
            // still valid, and the reader says the rest is untrustworthy.
            snapshot.readable = false;
            return snapshot;
        }
        snapshot.shim_files_opened = shared.shim_files_opened;
        snapshot.delay_loads_resolved = shared.delay_loads_resolved;
        snapshot.last_shim_file_ms = shared.shim_file_ms;
        snapshot.last_delay_load_ms = shared.delay_load_ms;
        snapshot.last_shim_file = CopyOut(shared.shim_file, sizeof(shared.shim_file));
        snapshot.last_shim_file_origin =
            CopyOut(shared.shim_file_origin, sizeof(shared.shim_file_origin));
        snapshot.last_shim_file_status =
            CopyOut(shared.shim_file_status, sizeof(shared.shim_file_status));
        snapshot.last_delay_load = CopyOut(shared.delay_load, sizeof(shared.delay_load));
        snapshot.last_delay_load_status =
            CopyOut(shared.delay_load_status, sizeof(shared.delay_load_status));
        UnlockShared(shared);
    }
    return snapshot;
}

void ReadBootTraceFixed(BootTraceFixedSnapshot* out) {
    if (out == nullptr) return;
    *out = BootTraceFixedSnapshot{};
    out->enabled = BootTraceEnabled();
    out->files_opened = g_files_opened.load(std::memory_order_relaxed);
    out->imports_resolved = g_imports_resolved.load(std::memory_order_relaxed);
    out->calls = CallCount();
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        out->readable = false;
        return;
    }
    CopyInto(out->last_file, sizeof(out->last_file), g_last_file);
    CopyInto(out->last_file_status, sizeof(out->last_file_status), g_last_file_status);
    out->last_file_ms = g_last_file_ms;
    CopyInto(out->last_import, sizeof(out->last_import), g_last_import);
    CopyInto(out->last_import_route, sizeof(out->last_import_route), g_last_import_route);
    out->last_import_ms = g_last_import_ms;
    const uint32_t last_id = LastCallId();
    if (last_id != 0 && static_cast<size_t>(last_id) <= g_call_names.size()) {
        CopyInto(out->last_call, sizeof(out->last_call), g_call_names[last_id - 1]);
    }
    SharedTrace& shared = *SharedTracePage();
    if (!TryLockShared(shared)) {
        // A fault inside one of the recorder calls holds the page lock on the
        // faulting thread itself; the read is skipped and the record reports
        // `readable: false` instead of spinning here forever.
        out->readable = false;
        return;
    }
    out->shim_files_opened = shared.shim_files_opened;
    out->delay_loads_resolved = shared.delay_loads_resolved;
    out->last_shim_file_ms = shared.shim_file_ms;
    out->last_delay_load_ms = shared.delay_load_ms;
    CopyInto(out->last_shim_file, sizeof(out->last_shim_file), shared.shim_file);
    CopyInto(out->last_shim_file_origin, sizeof(out->last_shim_file_origin),
             shared.shim_file_origin);
    CopyInto(out->last_shim_file_status, sizeof(out->last_shim_file_status),
             shared.shim_file_status);
    CopyInto(out->last_delay_load, sizeof(out->last_delay_load), shared.delay_load);
    CopyInto(out->last_delay_load_status, sizeof(out->last_delay_load_status),
             shared.delay_load_status);
    UnlockShared(shared);
}

std::string FormatBootTrace() {
    if (!BootTraceEnabled()) {
        return std::string();
    }
    const BootTraceSnapshot snapshot = ReadBootTrace();
    if (snapshot.files_opened == 0 && snapshot.imports_resolved == 0 && snapshot.calls == 0 &&
        snapshot.shim_files_opened == 0 && snapshot.delay_loads_resolved == 0 &&
        snapshot.last_import.empty() && snapshot.last_call.empty()) {
        return std::string();
    }
    std::string text =
        "[Blackwall][boot-trace] in-process start-up, times are ms after the trace was armed\n";
    if (!snapshot.readable) {
        text += "  (the recorder's lock was held by the faulting thread; the fields are not "
                "trustworthy)\n";
    }
    AppendField(&text, "files opened:", snapshot.files_opened, snapshot.last_file_ms,
                snapshot.last_file, snapshot.last_file_status);
    // A shim's own open carries the shim that made it as its status word, so the
    // line answers "which shim was the run inside" without a second field.
    AppendField(&text, "shim opens:", snapshot.shim_files_opened, snapshot.last_shim_file_ms,
                snapshot.last_shim_file, snapshot.last_shim_file_origin);
    AppendField(&text, "delay-loads:", snapshot.delay_loads_resolved,
                snapshot.last_delay_load_ms, snapshot.last_delay_load,
                snapshot.last_delay_load_status);
    AppendField(&text, "imports resolved:", snapshot.imports_resolved, snapshot.last_import_ms,
                snapshot.last_import, snapshot.last_import_route);
    AppendField(&text, "routed calls:", snapshot.calls, -1.0, snapshot.last_call, std::string());
    return text;
}

}  // namespace blackwall
