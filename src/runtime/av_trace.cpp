// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>
#include "blackwall/runtime/av_trace.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "blackwall/runtime/boot_trace.h"
#include "blackwall/runtime/thread_dump.h"

#if defined(_WIN32)
#include <windows.h>
#endif

// The ring itself is one page every module maps, because a shim is a DLL with
// its own copy of this code: a record it made in its own statics would never
// reach the block the runner prints beside a fault. The page shape and the
// spin lock follow `boot_trace.cpp`, which made the same argument for its two
// shim-side fields.

namespace blackwall {

namespace {

constexpr size_t kApiName = kAvTraceApiCapacity;
constexpr size_t kDetailName = kAvTraceDetailCapacity;
constexpr size_t kCapacity = 64;

struct AvTraceEntry {
    uint64_t seq;
    uint64_t result;
    uint32_t thread;
    char api[kApiName];
    char detail[kDetailName];
};

struct SharedAvTrace {
    volatile long lock;
    volatile long armed;
    volatile long long taken;  // total records, ever; the ring holds the tail
    AvTraceEntry entries[kCapacity];
};

void CopyTruncated(char* dst, size_t cap, const char* src) {
    if (cap == 0) return;
    dst[0] = '\0';
    if (!src || src[0] == '\0') return;
    size_t i = 0;
    for (; i + 1 < cap && src[i] != '\0'; ++i) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

#if defined(_WIN32)

SharedAvTrace* SharedAvTracePage() {
    static SharedAvTrace* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        // Issue #766: the mapping name is built in a fixed buffer, as the
        // boot-trace page does since issue #774. The crash path can be the
        // first caller of this page, and a std::wstring here would allocate
        // inside the fault.
        wchar_t name[64] = L"Local\\BlackwallAvTrace-";
        size_t at = 0;
        while (name[at] != L'\0') ++at;
        unsigned long value = static_cast<unsigned long>(GetCurrentProcessId());
        wchar_t digits[16] = {};
        size_t digit_count = 0;
        do {
            digits[digit_count++] = static_cast<wchar_t>(L'0' + value % 10ul);
            value /= 10ul;
        } while (value != 0ul);
        while (digit_count > 0 && at + 1 < sizeof(name) / sizeof(name[0])) {
            name[at++] = digits[--digit_count];
        }
        name[at] = L'\0';
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedAvTrace), name);
        const DWORD err = GetLastError();
        void* view = nullptr;
        if (mapping != nullptr && mapping != INVALID_HANDLE_VALUE) {
            view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedAvTrace));
        }

        if (view != nullptr) {
            page = static_cast<SharedAvTrace*>(view);
        }
        // Keep the mapping handle open for the lifetime of the page so every
        // module that maps the same named section reaches the same physical
        // memory. Closing it after MapViewOfFile can break cross-module
        // sharing, which is exactly the issue under test.
        (void)mapping;  // mapping is owned by the module that maps it first
    });
    // A host that refused the mapping still records, into this module's copy:
    // the ring is then as local as the rest of the trace.
    static SharedAvTrace local{};
    return page != nullptr ? page : &local;
}

void LockPage(SharedAvTrace& page) {
    while (InterlockedCompareExchange(&page.lock, 1, 0) != 0) {
        YieldProcessor();
    }
}

void UnlockPage(SharedAvTrace& page) { InterlockedExchange(&page.lock, 0); }

// Issue #766: the crash evidence writer's read of the ring never spins. A
// fault inside a shim's AvTraceRecord leaves this lock held on the faulting
// thread itself, so a busy lock is reported as unreadable rather than waited
// for.
bool TryLockPage(SharedAvTrace& page) {
    return InterlockedCompareExchange(&page.lock, 1, 0) == 0;
}

#else

SharedAvTrace* SharedAvTracePage() {
    static SharedAvTrace local{};
    return &local;
}

void LockPage(SharedAvTrace&) {}
void UnlockPage(SharedAvTrace&) {}
bool TryLockPage(SharedAvTrace&) { return true; }

#endif

// Issue #823: the fault print path reads the ring through a fixed snapshot
// under the same try-lock contract ReadAvTraceFixed uses. A fault inside
// AvTraceRecord on the faulting thread leaves the page lock held, so the old
// spinning read here hung the armed fault path; this one marks the ring busy
// and returns at once, and it allocates nothing inside the fault.
struct AvTraceRingFixed {
    bool readable = false;
    size_t count = 0;
    AvTraceEntry entries[kCapacity];
};

void ReadAvTraceRingFixed(AvTraceRingFixed& out) {
    out.readable = false;
    out.count = 0;
    SharedAvTrace& page = *SharedAvTracePage();
    if (!TryLockPage(page)) return;
    out.readable = true;
    const long long taken = page.taken < 0 ? 0 : page.taken;
    const long long first = taken >= static_cast<long long>(kCapacity)
                                ? taken - static_cast<long long>(kCapacity) + 1
                                : 1;
    for (long long i = first; i <= taken && out.count < kCapacity; ++i) {
        out.entries[out.count++] = page.entries[static_cast<size_t>((i - 1) % kCapacity)];
    }
    UnlockPage(page);
}

// The armed answer. -1 means "not decided yet"; the first reader takes it from
// the environment, and an explicit SetArmed always wins over it. The shared
// page's `armed` field is the one source of truth every module answers from:
//
//   * a module that arms (the runner, on BLACKWALL_AV_TRACE, or the test)
//     writes `armed` into the page it maps;
//   * every other module that maps the same page reads the same bit, so a shim
//     whose copy of this module never read the environment still answers armed,
//     and records land in the shared page instead of a per-module `local{}`.
//
// The per-module `g_armed` cache mirrors the page so `AvTraceArmed` itself
// never touches a lock on the hot path; `AvTraceSetArmed` publishes to the
// page first so all modules see it, then caches it locally.
std::atomic<int> g_armed{-1};

bool ArmedFromEnvironment() {
    const char* a = std::getenv("BLACKWALL_AV_TRACE");
    const char* b = std::getenv("BLACKWALL_TRACE_AV");
    return (a && a[0] == '1' && a[1] == '\0') || (b && b[0] == '1' && b[1] == '\0');
}

// Read the single source of truth: the shared page's `armed` field. A module
// that failed to map the page answers from its own cache only.
bool PageArmed() {
    SharedAvTrace& page = *SharedAvTracePage();
    return page.armed != 0;
}

void PublishArmed(bool armed) {
    SharedAvTrace& page = *SharedAvTracePage();
    LockPage(page);
    page.armed = armed ? 1 : 0;
    UnlockPage(page);
}

// The dedupe for the fault block, keyed on the exception record pointer: the
// same exception hands every handler that sees it (the vectored chain on the
// first pass, an SEH filter on the second) the same record, so one block
// prints per exception. A process-wide one-shot would be wrong here: the chain
// the issue chases is two faults, a first-chance AV the guest's own handler
// swallows and the fault that kills the run later, and the later one must
// still name the shim results it went out on.
std::atomic<const void*> g_fault_noted{nullptr};

void AppendLine(const char* text) {
    runtime::WriteRawHandle(runtime::RawStderrHandle(), text, std::strlen(text));
}

}  // namespace

bool AvTraceArmed() {
    // The shared page is the single source of truth: whatever module armed the
    // trace last published `armed` there, and every module answers from it.
    // `g_armed` only caches this module's own last decision so the hot path
    // stays a single atomic load once decided.
    if (PageArmed()) {
        g_armed.store(1, std::memory_order_release);
        return true;
    }
    int state = g_armed.load(std::memory_order_acquire);
    if (state < 0) {
        state = ArmedFromEnvironment() ? 1 : 0;
        if (state != 0) {
            PublishArmed(true);
        }
        g_armed.store(state, std::memory_order_release);
    }
    // The page is authoritative: if another module disarmed it after this
    // module cached `armed`, the cache must not override the page.
    return PageArmed();
}

void AvTraceSetArmed(bool armed) {
    const int state = armed ? 1 : 0;
    PublishArmed(armed);
    g_armed.store(state, std::memory_order_release);
}

// `SetArmedForTest` overrides the page for a test process: every module sees
// the same armed answer because the page is the source of truth.
void AvTraceSetArmedForTest(bool armed) {
    AvTraceSetArmed(armed);
}

void AvTraceRecord(const char* api, const char* detail, uint64_t result) {
    if (!AvTraceArmed()) return;
    SharedAvTrace& page = *SharedAvTracePage();
    LockPage(page);
    const long long taken = ++page.taken;
    AvTraceEntry& slot = page.entries[(taken - 1) % kCapacity];
    slot.seq = static_cast<uint64_t>(taken);
    slot.result = result;
#if defined(_WIN32)
    slot.thread = GetCurrentThreadId();
#else
    slot.thread = 0;
#endif
    CopyTruncated(slot.api, sizeof(slot.api), api);
    CopyTruncated(slot.detail, sizeof(slot.detail), detail);
    UnlockPage(page);
}

uint64_t AvTraceRecordedCount() {
    SharedAvTrace& page = *SharedAvTracePage();
    const long long taken = page.taken;
    return taken < 0 ? 0 : static_cast<uint64_t>(taken);
}

void ReadAvTraceFixed(AvTraceFixedSnapshot* out) {
    if (out == nullptr) return;
    *out = AvTraceFixedSnapshot{};
    out->enabled = AvTraceArmed();
    SharedAvTrace& page = *SharedAvTracePage();
    if (!TryLockPage(page)) {
        // The faulting thread may hold the page lock inside AvTraceRecord; the
        // entries are skipped and the reader says the section is unreadable.
        out->readable = false;
        return;
    }
    const long long taken = page.taken < 0 ? 0 : page.taken;
    out->recorded = static_cast<uint64_t>(taken);
    const long long keep = static_cast<long long>(kAvTraceCrashEntries);
    const long long first = taken > keep ? taken - keep + 1 : 1;
    for (long long i = first; i <= taken && out->count < kAvTraceCrashEntries; ++i) {
        const AvTraceEntry& slot = page.entries[static_cast<size_t>((i - 1) % kCapacity)];
        AvTraceFixedEntry& dst = out->entries[out->count];
        dst.seq = slot.seq;
        dst.result = slot.result;
        dst.thread = slot.thread;
        CopyTruncated(dst.api, sizeof(dst.api), slot.api);
        CopyTruncated(dst.detail, sizeof(dst.detail), slot.detail);
        ++out->count;
    }
    UnlockPage(page);
}

std::string AvTraceSnapshot() {
    SharedAvTrace& page = *SharedAvTracePage();
    std::string out;
    LockPage(page);
    const long long taken = page.taken;
    // The window is the last kCapacity records, both ends included, so the
    // first slot read is the one record taken - kCapacity + 1 landed in; one
    // lower and the window is kCapacity + 1 wide and its first slot reads the
    // newest record aliased onto it.
    const long long first = taken >= static_cast<long long>(kCapacity)
                                ? taken - static_cast<long long>(kCapacity) + 1
                                : 1;
    for (long long i = first; i <= taken; ++i) {
        const AvTraceEntry& slot = page.entries[static_cast<size_t>((i - 1) % kCapacity)];
        char line[192] = {};
        std::snprintf(line, sizeof(line), "shim[%llu] thread %u api=%s detail=%s result=0x%llX\n",
                      static_cast<unsigned long long>(slot.seq), slot.thread,
                      slot.api[0] ? slot.api : "?", slot.detail[0] ? slot.detail : "-",
                      static_cast<unsigned long long>(slot.result));
        out += line;
    }
    UnlockPage(page);
    return out;
}

#if defined(_WIN32)
void AvTraceNoteFault(const _EXCEPTION_POINTERS* info, const char* phase) {
    // Only the faults the issue chases, not every first-chance code a guest
    // raise or a guard page puts through the chain.
    DWORD code = 0;
    const void* record = nullptr;
    if (info && info->ExceptionRecord) {
        code = info->ExceptionRecord->ExceptionCode;
        record = info->ExceptionRecord;
    }
    if (code != 0xC0000005u && code != 0x80000003u && code != 0xC0000409u) {
        return;
    }
#else
void AvTraceNoteFault(const EXCEPTION_POINTERS* info, const char* phase) {
    (void)info;
    const void* record = nullptr;
#endif
    if (record != nullptr &&
        g_fault_noted.exchange(record, std::memory_order_acq_rel) == record) {
        // The same exception seen again, the SEH second pass after the
        // vectored first pass: its block is already out.
        return;
    }
    char header[128] = {};
    std::snprintf(header, sizeof(header), "[Blackwall][av-trace] %s: last shim results\n",
                  phase ? phase : "fault");
    AppendLine(header);
    // Issue #823: read under a try-lock and format from stack buffers, so a
    // lock the faulting thread holds itself marks the ring busy instead of
    // spinning the fault block forever.
    AvTraceRingFixed ring{};
    ReadAvTraceRingFixed(ring);
    if (!ring.readable) {
        AppendLine("  (ring busy: lock held, entries unreadable)\n");
    } else if (ring.count == 0) {
        AppendLine("  (ring empty: no shim result recorded)\n");
    } else {
        for (size_t i = 0; i < ring.count; ++i) {
            const AvTraceEntry& slot = ring.entries[i];
            char line[192] = {};
            std::snprintf(line, sizeof(line),
                          "shim[%llu] thread %u api=%s detail=%s result=0x%llX\n",
                          static_cast<unsigned long long>(slot.seq), slot.thread,
                          slot.api[0] ? slot.api : "?", slot.detail[0] ? slot.detail : "-",
                          static_cast<unsigned long long>(slot.result));
            AppendLine(line);
        }
    }
    // A fatal fault that never reaches the unhandled filter still leaves the
    // start-up trace in the same block, so the report names the last file,
    // import and routed call from the first-chance pass alone.
    const std::string trace = FormatBootTrace();
    if (!trace.empty()) {
        AppendLine(trace.c_str());
        AppendLine("\n");
    }
}

}  // namespace blackwall
