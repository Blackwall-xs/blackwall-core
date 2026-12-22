// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/guest_breakpoints.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstring>

namespace blackwall::runtime {

bool SiteHandleMatch(uint64_t handle_filter, bool handle_filtered, uintptr_t rcx);

namespace {

constexpr unsigned kMaxSites = 64;

struct Site {
    uint8_t* address = nullptr;   // the patched byte in the mapped image
    uint64_t rva = 0;
    uint8_t original = 0;
    volatile long long hits = 0;
    unsigned long long first_ms = 0;
    unsigned long long last_ms = 0;
    // A handle filter (BLACKWALL_GUEST_BP=rva:handle form): only hits whose
    // rcx (the guest's first argument, the handle being waited on) equals this
    // value count. 0 means no filter and every hit counts.
    uint64_t handle_filter = 0;
    bool handle_filtered = false;
};

Site g_sites[kMaxSites];
unsigned g_site_count = 0;
void* g_veh = nullptr;
volatile long g_armed = 0;
// Set while QuiesceGuestBreakpointBytes has the shipped bytes in place: the
// single-step re-arm must not write a 0xCC back over them, or the minidump
// the quiesce was taken for captures the watcher bytes again.
volatile long g_bytes_down = 0;
unsigned long long g_start_ms = 0;

// The site a thread restored and must re-arm after its single step. INT3
// reports with rip pointing at the 0xCC itself, so the re-execution happens
// in place, and the step that follows completes the whole instruction - for a
// call, at the callee's first byte, not at site+1. The pending table is what
// ties the step back to the site without depending on where rip landed.
constexpr unsigned kMaxThreads = 64;
struct Pending {
    uint32_t thread = 0;
    Site* site = nullptr;
};
Pending g_pending[kMaxThreads];

// Issue #1015: the pending table and the VirtualProtect/write/restore cycles
// run inside the vectored handler on whatever thread faulted, so several
// threads can reach them at once. Both are serialized by an atomic_flag spin:
// the fault path must not allocate, sleep or wait on a kernel object, and the
// critical sections are a few instructions plus one short WriteByte cycle.
std::atomic_flag g_pending_lock = ATOMIC_FLAG_INIT;
std::atomic_flag g_write_lock = ATOMIC_FLAG_INIT;

class SpinLockGuard {
  public:
    explicit SpinLockGuard(std::atomic_flag& flag) : flag_(flag) {
        while (flag_.test_and_set(std::memory_order_acquire)) {
            YieldProcessor();
        }
    }
    ~SpinLockGuard() { flag_.clear(std::memory_order_release); }
    SpinLockGuard(const SpinLockGuard&) = delete;
    SpinLockGuard& operator=(const SpinLockGuard&) = delete;

  private:
    std::atomic_flag& flag_;
};

Site* PendingFor(uint32_t thread) {
    SpinLockGuard lock(g_pending_lock);
    for (unsigned i = 0; i < kMaxThreads; ++i) {
        if (g_pending[i].thread == thread) return g_pending[i].site;
    }
    return nullptr;
}

void SetPending(uint32_t thread, Site* site) {
    SpinLockGuard lock(g_pending_lock);
    for (unsigned i = 0; i < kMaxThreads; ++i) {
        if (g_pending[i].thread == thread || g_pending[i].thread == 0) {
            g_pending[i].thread = thread;
            g_pending[i].site = site;
            return;
        }
    }
}

void ClearPending(uint32_t thread) {
    SpinLockGuard lock(g_pending_lock);
    for (unsigned i = 0; i < kMaxThreads; ++i) {
        if (g_pending[i].thread == thread) {
            g_pending[i].thread = 0;
            g_pending[i].site = nullptr;
            return;
        }
    }
}

unsigned long long NowMs() {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<unsigned long long>(now.QuadPart * 1000ULL / freq.QuadPart);
}

// Writes one byte of the mapped image through a temporary RW protect. The
// page the guest runs from is normally PAGE_EXECUTE_READ; both directions
// restore whatever protection the page carried.
bool WriteByte(uint8_t* address, uint8_t value) {
    // Issue #1015: serialize the protect/write/restore cycle so two threads
    // patching or restoring the same page never interleave and leave it with
    // the wrong protection or a half-applied byte.
    SpinLockGuard lock(g_write_lock);
    DWORD old = 0;
    if (!VirtualProtect(address, 1, PAGE_EXECUTE_READWRITE, &old)) return false;
    *address = value;
    FlushInstructionCache(GetCurrentProcess(), address, 1);
    VirtualProtect(address, 1, old, &old);
    return true;
}

// Puts the shipped byte of a site back in place. Idempotent.
void RestoreSite(Site& site) { WriteByte(site.address, site.original); }

// Re-arms the site the single step just left. Runs on the thread that hit the
// breakpoint, after one instruction; the rip is site+1 because the restored
// call instruction executed. Skipped while the watcher is disarmed or the
// quiesced bytes are down: both states mean the 0xCC must stay out of the
// image, and the detach or the dump's re-arm puts it back.
void Rearm(Site& site) {
    if (!g_armed || g_bytes_down) return;
    WriteByte(site.address, 0xCC);
}

Site* SiteFor(const uint8_t* address) {
    for (unsigned i = 0; i < g_site_count; ++i) {
        if (g_sites[i].address == address) return &g_sites[i];
    }
    return nullptr;
}

LONG NTAPI BreakpointFilter(struct _EXCEPTION_POINTERS* info) {
    if (!info || !info->ExceptionRecord || !info->ContextRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    const uintptr_t rip = static_cast<uintptr_t>(info->ContextRecord->Rip);
    if (code == EXCEPTION_SINGLE_STEP) {
        // The step of the restored instruction: re-arm the site this thread
        // came from and let everything else run on. This runs whatever
        // g_armed says: a detach draining in RemoveGuestBreakpoints can be in
        // progress while a hit's step is still in flight, and a single step
        // with no answer is an unhandled exception the boot dies from.
        Site* pending = PendingFor(GetCurrentThreadId());
        if (pending) {
            Rearm(*pending);
            ClearPending(GetCurrentThreadId());
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (code != EXCEPTION_BREAKPOINT) return EXCEPTION_CONTINUE_SEARCH;
    // INT3 reports with rip on the 0xCC itself.
    Site* site = SiteFor(reinterpret_cast<const uint8_t*>(rip));
    if (!site) return EXCEPTION_CONTINUE_SEARCH;
    if (!g_armed) {
        // A detach raced this hit in flight: put the shipped byte back and
        // let the instruction run from its start. No count, no trap flag, and
        // the tracer's int3 skip never sees a watcher byte.
        RestoreSite(*site);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    // A handle-filtered site only counts when the guest's first argument
    // (rcx, the handle being waited on) matches the filter: a poll site that
    // watches many handles reports only the one the early-init barrier is
    // parked on.
    const uintptr_t rcx = info->ContextRecord->Rcx;
    if (!SiteHandleMatch(site->handle_filter, site->handle_filtered, rcx)) {
        RestoreSite(*site);
        SetPending(GetCurrentThreadId(), site);
        info->ContextRecord->EFlags |= 0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    // Count, restore the shipped byte, and step the instruction in place with
    // the trap flag; the single step above puts the 0xCC back.
    const long long hits = InterlockedIncrement64(&site->hits);
    const unsigned long long now = NowMs();
    if (site->first_ms == 0) site->first_ms = now - g_start_ms;
    site->last_ms = now - g_start_ms;
    char line[128];
    const int len = std::snprintf(line, sizeof(line),
                                  "[Blackwall][gbp] hit guest+0x%llX hits=%lld tid=%u\n",
                                  static_cast<unsigned long long>(site->rva),
                                  static_cast<long long>(hits),
                                  static_cast<unsigned>(GetCurrentThreadId()));
    if (len > 0) {
        DWORD written = 0;
        HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
        WriteFile(err, line, static_cast<DWORD>(len), &written, nullptr);
    }
    RestoreSite(*site);
    SetPending(GetCurrentThreadId(), site);
    info->ContextRecord->EFlags |= 0x100u;  // trap flag: one instruction
    return EXCEPTION_CONTINUE_EXECUTION;
}

}  // namespace

bool SiteHandleMatch(uint64_t handle_filter, bool handle_filtered, uintptr_t rcx) {
    if (!handle_filtered) return true;
    return static_cast<uintptr_t>(handle_filter) == rcx;
}

bool InstallGuestBreakpoints(uintptr_t guest_base) {
    const char* list = std::getenv("BLACKWALL_GUEST_BP");
    if (!list || list[0] == '\0') return false;
    if (g_veh) return true;

    // The list: comma-separated `rva` or `rva:handle` entries, both hex.
    // `rva:handle` installs a handle filter: only hits whose rcx (the guest's
    // first argument, the handle being waited on) equals `handle` count.
    unsigned parsed = 0;
    const char* p = list;
    while (*p && parsed < kMaxSites) {
        char* end = nullptr;
        const unsigned long long rva = std::strtoull(p, &end, 16);
        if (end == p) break;
        uint8_t* address = reinterpret_cast<uint8_t*>(guest_base + rva);
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery(address, &mbi, sizeof(mbi)) == 0 ||
            mbi.State != MEM_COMMIT) {
            p = end;
            while (*p == ',') ++p;
            continue;
        }
        Site& site = g_sites[parsed];
        site.address = address;
        site.rva = rva;
        site.original = *address;
        site.handle_filter = 0;
        site.handle_filtered = false;
        if (*end == ':') {
            const char* hstart = end + 1;
            char* hend = nullptr;
            const unsigned long long handle = std::strtoull(hstart, &hend, 16);
            if (hend != hstart) {
                site.handle_filter = handle;
                site.handle_filtered = true;
            }
            end = hend;
        }
        if (!WriteByte(address, 0xCC)) {
            site.address = nullptr;
            p = end;
            while (*p == ',') ++p;
            continue;
        }
        ++parsed;
        p = end;
        while (*p == ',') ++p;
    }
    if (parsed == 0) return false;
    g_site_count = parsed;
    g_start_ms = NowMs();
    // Head of the vectored chain: the watcher answers before the tracer's
    // filter, whose own int3-skip path must never see a watcher byte with the
    // original restored underneath it as anything but a shipped trap.
    g_veh = AddVectoredExceptionHandler(1u, &BreakpointFilter);
    if (!g_veh) {
        // Un-patch what was patched: an armed byte with no handler is a crash.
        for (unsigned i = 0; i < g_site_count; ++i) {
            RestoreSite(g_sites[i]);
            g_sites[i].address = nullptr;
        }
        g_site_count = 0;
        return false;
    }
    InterlockedExchange(&g_armed, 1);
    char line[96];
    const int len = std::snprintf(line, sizeof(line),
                                  "[Blackwall][gbp] armed sites=%u filtered=%u\n", g_site_count,
                                  static_cast<unsigned>(
                                      std::count_if(g_sites, g_sites + g_site_count,
                                                    [](const Site& s) { return s.handle_filtered; })));
    if (len > 0) {
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), line, static_cast<DWORD>(len),
                  &written, nullptr);
    }
    return true;
}

size_t FormatGuestBreakpointReport(char* out, size_t cap, unsigned* hit_sites) {
    if (!out || cap == 0) return 0;
    if (hit_sites) *hit_sites = 0;
    size_t used = 0;
    for (unsigned i = 0; i < g_site_count; ++i) {
        if (g_sites[i].hits == 0) continue;
        char line[128];
        const int len = std::snprintf(line, sizeof(line),
                                      "[Blackwall][gbp] site guest+0x%llX hits=%lld "
                                      "first=%llu ms last=%llu ms\n",
                                      static_cast<unsigned long long>(g_sites[i].rva),
                                      static_cast<long long>(g_sites[i].hits),
                                      g_sites[i].first_ms, g_sites[i].last_ms);
        if (len <= 0 || used + static_cast<size_t>(len) + 1 > cap) break;
        std::memcpy(out + used, line, static_cast<size_t>(len));
        used += static_cast<size_t>(len);
        if (hit_sites) ++*hit_sites;
    }
    out[used] = '\0';
    return used;
}

void RemoveGuestBreakpoints() {
    if (!g_veh) return;
    InterlockedExchange(&g_armed, 0);
    // Let a hit still in flight finish its single step before the handler
    // goes away: a step exception with no handler is unhandled and kills the
    // run. The filter answers a hit seen while disarmed without arming a
    // step, so anything that arrives during the drain self-heals, and no
    // pending step can outlive it by more than the dispatch's own few
    // microseconds.
    Sleep(50);
    for (unsigned i = 0; i < g_site_count; ++i) {
        if (!g_sites[i].address) continue;
        RestoreSite(g_sites[i]);
        g_sites[i].address = nullptr;
    }
    RemoveVectoredExceptionHandler(g_veh);
    g_veh = nullptr;
    char report[4096];
    unsigned hit_sites = 0;
    const size_t bytes = FormatGuestBreakpointReport(report, sizeof(report), &hit_sites);
    if (bytes > 0) {
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), report,
                  static_cast<DWORD>(bytes), &written, nullptr);
    }
    g_site_count = 0;
}

bool GuestBreakpointsInstalled() { return g_veh != nullptr; }

bool GuestBreakpointSiteAt(uintptr_t address) {
    if (!g_veh) return false;
    const uint8_t* a = reinterpret_cast<const uint8_t*>(address);
    for (unsigned i = 0; i < g_site_count; ++i) {
        if (g_sites[i].address == a) return true;
    }
    return false;
}

void QuiesceGuestBreakpointBytes() {
    if (!g_veh) return;
    InterlockedExchange(&g_bytes_down, 1);
    for (unsigned i = 0; i < g_site_count; ++i) {
        if (!g_sites[i].address) continue;
        RestoreSite(g_sites[i]);
    }
}

void RearmGuestBreakpointBytes() {
    if (!g_veh) return;
    InterlockedExchange(&g_bytes_down, 0);
    if (!g_armed) return;
    for (unsigned i = 0; i < g_site_count; ++i) {
        if (!g_sites[i].address) continue;
        WriteByte(g_sites[i].address, 0xCC);
    }
}

}  // namespace blackwall::runtime

#else  // !_WIN32

namespace blackwall::runtime {

bool InstallGuestBreakpoints(uintptr_t) { return false; }
void RemoveGuestBreakpoints() {}
bool GuestBreakpointsInstalled() { return false; }
bool GuestBreakpointSiteAt(uintptr_t) { return false; }
void QuiesceGuestBreakpointBytes() {}
void RearmGuestBreakpointBytes() {}
size_t FormatGuestBreakpointReport(char* out, size_t cap, unsigned* hit_sites) {
    if (out && cap) out[0] = 0;
    if (hit_sites) *hit_sites = 0;
    return 0;
}

}  // namespace blackwall::runtime

#endif  // _WIN32
