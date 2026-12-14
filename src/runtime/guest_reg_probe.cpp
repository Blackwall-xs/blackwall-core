// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/guest_reg_probe.h"

#include "blackwall/runtime/guest_breakpoints.h"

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

namespace {

// The one site the probe patches, and the capture threshold. The i338 run
// points the site at the fence-wait entry (guest+0x24771A0) and the threshold
// past the mid-boot waits, so the dumps name the terminal dependency without
// flooding the trace with the 117 earlier ones.
struct ProbeState {
    uint8_t* address = nullptr;
    uint64_t rva = 0;
    uint8_t original = 0;
    long long hits = 0;
    long long captured = 0;
    long long from_hit = 0;
    long long dump = 1;
    unsigned long long start_ms = 0;
    void* veh = nullptr;
    volatile long armed = 0;
    volatile long pending_thread = 0;
    // Set while QuiesceGuestRegProbeBytes has the shipped byte in place: the
    // single-step re-arm must not write a 0xCC back over it, or the minidump
    // the quiesce was taken for captures a probe byte.
    volatile long bytes_down = 0;
};

ProbeState g_probe;

unsigned long long NowMs() {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<unsigned long long>(now.QuadPart * 1000ULL / freq.QuadPart);
}

bool WriteByte(uint8_t* address, uint8_t value) {
    DWORD old = 0;
    if (!VirtualProtect(address, 1, PAGE_EXECUTE_READWRITE, &old)) return false;
    *address = value;
    FlushInstructionCache(GetCurrentProcess(), address, 1);
    VirtualProtect(address, 1, old, &old);
    return true;
}

// Guest data reads run in the faulting thread's context, and a pointer the
// caller has not validated yet can name a page that is not committed. The
// dump treats every read this way: a miss prints as 0 with the pointer kept
// raw on the line, so the evidence stays parseable without a second crash.
bool RangeReadable(const void* address, size_t size) {
    if (!address) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(address, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    constexpr DWORD kReadMask = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & kReadMask) == 0) return false;
    if (mbi.Protect & PAGE_GUARD) return false;
    // The query answers for the page the pointer starts on; a read that
    // crosses into the next page needs that page checked too.
    const uintptr_t end = reinterpret_cast<uintptr_t>(address) + size - 1u;
    const uintptr_t page = reinterpret_cast<uintptr_t>(address) & ~uintptr_t{0xFFF};
    if ((end & ~uintptr_t{0xFFF}) != page) {
        MEMORY_BASIC_INFORMATION mbi2;
        if (VirtualQuery(reinterpret_cast<const void*>(end), &mbi2, sizeof(mbi2)) == 0 ||
            mbi2.State != MEM_COMMIT) {
            return false;
        }
    }
    return true;
}

uint64_t ReadQwordGuarded(uintptr_t address, bool* ok = nullptr) {
    if (ok) *ok = false;
    if (!RangeReadable(reinterpret_cast<const void*>(address), 8u)) return 0;
    const uint64_t value = *reinterpret_cast<const uint64_t*>(address);
    if (ok) *ok = true;
    return value;
}

void WriteLine(const char* line, int len) {
    if (len <= 0) return;
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), line, static_cast<DWORD>(len), &written,
              nullptr);
}

// The fence manager's tag map, walked raw so the layout question is answered
// by the dump rather than by an assumption. The static walk of 0x24772F0 pins
// the layout: the tag map is embedded at mgr+0x50 (the tail of 0x24771A0
// calls 0x24772F0 with rdx = mgr+0x50), its table pointer rides at map+0x128
// (= mgr+0x178), the bucket mask at map+0x140 (= mgr+0x190), the chain
// sentinel at map+0x118 (= mgr+0x168); table entries are 16 bytes
// ({head, alt}), chain nodes carry {next@+0x00, ?@+0x08, key@+0x10, ?@+0x18}
// with the key compared against the tag the waiter parked on. The park sync
// word (mgr+0x538) and the park counter (mgr+0x540) close the picture. Nodes
// are printed as four qwords; the node whose key equals the tag this hit
// waits on is marked, which names the terminal dependency's registered state.
void DumpFenceManager(uintptr_t mgr, uint64_t wait_tag) {
    char line[224];
    if (!RangeReadable(reinterpret_cast<const void*>(mgr), 0x548u)) {
        const int len =
            std::snprintf(line, sizeof(line), "[Blackwall][grp] mgr=0x%llX unreadable\n",
                          static_cast<unsigned long long>(mgr));
        WriteLine(line, len);
        return;
    }
    const uint64_t sentinel = ReadQwordGuarded(mgr + 0x168);
    const uint64_t table = ReadQwordGuarded(mgr + 0x178);
    const uint64_t mask = ReadQwordGuarded(mgr + 0x190);
    const uint64_t sync_word = ReadQwordGuarded(mgr + 0x538);
    const uint64_t park_count = ReadQwordGuarded(mgr + 0x540);
    int len = std::snprintf(line, sizeof(line),
                            "[Blackwall][grp] mgr=0x%llX sentinel=0x%llX table=0x%llX "
                            "mask=%llu sync=%llu parks=%llu\n",
                            static_cast<unsigned long long>(mgr),
                            static_cast<unsigned long long>(sentinel),
                            static_cast<unsigned long long>(table),
                            static_cast<unsigned long long>(mask),
                            static_cast<unsigned long long>(sync_word),
                            static_cast<unsigned long long>(park_count));
    WriteLine(line, len);
    if (table == 0 || mask == 0 || mask > 0xFFFFFu) return;
    const uint64_t buckets = mask + 1u;
    if (!RangeReadable(reinterpret_cast<const void*>(table),
                       static_cast<size_t>(buckets * 16u))) {
        const int tlen = std::snprintf(line, sizeof(line),
                                       "[Blackwall][grp] table unreadable for %llu buckets\n",
                                       static_cast<unsigned long long>(buckets));
        WriteLine(line, tlen);
        return;
    }
    unsigned printed = 0;
    char node_line[288];
    for (uint64_t b = 0; b < buckets && printed < 100u; ++b) {
        uint64_t node = ReadQwordGuarded(table + b * 16u);
        unsigned depth = 0;
        while (node != 0 && node != sentinel && printed < 100u && depth < 12u) {
            if (!RangeReadable(reinterpret_cast<const void*>(node), 32u)) break;
            const uint64_t w[4] = {ReadQwordGuarded(node), ReadQwordGuarded(node + 8u),
                                   ReadQwordGuarded(node + 0x10u),
                                   ReadQwordGuarded(node + 0x18u)};
            const bool waited = (w[2] == wait_tag);
            const int nlen = std::snprintf(
                node_line, sizeof(node_line),
                "[Blackwall][grp] mgr=0x%llX bucket=%llu depth=%u node=0x%llX "
                "next=0x%llX w1=0x%llX key=0x%llX w3=0x%llX%s\n",
                static_cast<unsigned long long>(mgr), static_cast<unsigned long long>(b),
                depth, static_cast<unsigned long long>(node),
                static_cast<unsigned long long>(w[0]), static_cast<unsigned long long>(w[1]),
                static_cast<unsigned long long>(w[2]), static_cast<unsigned long long>(w[3]),
                waited ? " <== wait" : "");
            WriteLine(node_line, nlen);
            ++printed;
            ++depth;
            if (w[0] == node) break;
            node = w[0];
        }
    }
}

// Raw fields of the manager object, one qword per range, so the layout
// question is answered by observation wherever the static reading and the
// dump disagree. Covered: the map header the wait lookup consults
// (mgr+0x140..0x1A0), the map base itself (mgr+0x40..0x60), the waiter-map
// header the registration call consults (mgr+0x260..0x2B0), and the lock and
// park words (mgr+0x2A0..0x2D0, mgr+0x530..0x548).
void DumpMgrRaw(uintptr_t mgr) {
    char line[240];
    static const struct { const char* name; uintptr_t off; unsigned n; } ranges[] = {
        {"m", 0x40u, 2u},    {"h", 0x140u, 12u}, {"b", 0x1A0u, 4u},
        {"w", 0x260u, 10u},  {"l", 0x2A0u, 6u},  {"p", 0x530u, 3u},
    };
    for (const auto& r : ranges) {
        for (unsigned k = 0; k < r.n; ++k) {
            const uintptr_t addr = mgr + r.off + k * 8u;
            if (!RangeReadable(reinterpret_cast<const void*>(addr), 8u)) continue;
            const int len = std::snprintf(line, sizeof(line),
                                          "[Blackwall][grp] %s+%llX=0x%llX\n", r.name,
                                          static_cast<unsigned long long>(r.off + k * 8u),
                                          static_cast<unsigned long long>(ReadQwordGuarded(addr)));
            WriteLine(line, len);
        }
    }
}

// The pump's task cursor: rdi points at the 0x100-byte task object the pump
// dispatched this iteration, rdx = [rdi+0x18] is the dependency tag it waits
// on. The first qwords name the object's kind (a function pointer or vtable
// usually rides first), which is what turns the tag into a task name.
void DumpTaskObject(uintptr_t rdi, uintptr_t rsi) {
    char line[384];
    if (RangeReadable(reinterpret_cast<const void*>(rdi), 0x40u)) {
        const uint64_t w[8] = {ReadQwordGuarded(rdi),       ReadQwordGuarded(rdi + 8u),
                               ReadQwordGuarded(rdi + 0x10u), ReadQwordGuarded(rdi + 0x18u),
                               ReadQwordGuarded(rdi + 0x20u), ReadQwordGuarded(rdi + 0x28u),
                               ReadQwordGuarded(rdi + 0x30u), ReadQwordGuarded(rdi + 0x38u)};
        const int len = std::snprintf(
            line, sizeof(line),
            "[Blackwall][grp] task=0x%llX t0=0x%llX t1=0x%llX t2=0x%llX t3(tag)=0x%llX "
            "t4=0x%llX t5=0x%llX t6=0x%llX t7=0x%llX\n",
            static_cast<unsigned long long>(rdi), static_cast<unsigned long long>(w[0]),
            static_cast<unsigned long long>(w[1]), static_cast<unsigned long long>(w[2]),
            static_cast<unsigned long long>(w[3]), static_cast<unsigned long long>(w[4]),
            static_cast<unsigned long long>(w[5]), static_cast<unsigned long long>(w[6]),
            static_cast<unsigned long long>(w[7]));
        WriteLine(line, len);
    }
    if (RangeReadable(reinterpret_cast<const void*>(rsi), 0x20u)) {
        const uint64_t s[4] = {ReadQwordGuarded(rsi), ReadQwordGuarded(rsi + 8u),
                               ReadQwordGuarded(rsi + 0x10u), ReadQwordGuarded(rsi + 0x18u)};
        const int len = std::snprintf(
            line, sizeof(line),
            "[Blackwall][grp] pumpctx=0x%llX s0=0x%llX s1=0x%llX s2=0x%llX s3=0x%llX\n",
            static_cast<unsigned long long>(rsi), static_cast<unsigned long long>(s[0]),
            static_cast<unsigned long long>(s[1]), static_cast<unsigned long long>(s[2]),
            static_cast<unsigned long long>(s[3]));
        WriteLine(line, len);
    }
}

LONG NTAPI ProbeFilter(struct _EXCEPTION_POINTERS* info) {
    if (!info || !info->ExceptionRecord || !info->ContextRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_SINGLE_STEP) {
        if (g_probe.pending_thread == static_cast<volatile long>(GetCurrentThreadId())) {
            g_probe.pending_thread = 0;
            // The minidump quiesce owns the bytes while it is up: a re-arm
            // here would put a probe byte into the dump, the same guard the
            // watcher's Rearm runs.
            if (g_probe.armed && !g_probe.bytes_down) {
                WriteByte(g_probe.address, 0xCC);
            }
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (code != EXCEPTION_BREAKPOINT) return EXCEPTION_CONTINUE_SEARCH;
    if (reinterpret_cast<const uint8_t*>(info->ContextRecord->Rip) != g_probe.address) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (!g_probe.armed) {
        WriteByte(g_probe.address, g_probe.original);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    const long long hits = InterlockedIncrement64(&g_probe.hits);
    CONTEXT* c = info->ContextRecord;
    const unsigned long long now = NowMs() - g_probe.start_ms;
    const uintptr_t rcx = static_cast<uintptr_t>(c->Rcx);
    const uintptr_t rdx = static_cast<uintptr_t>(c->Rdx);
    const uintptr_t r8 = static_cast<uintptr_t>(c->R8);
    const uintptr_t rdi = static_cast<uintptr_t>(c->Rdi);
    const uintptr_t rsi = static_cast<uintptr_t>(c->Rsi);
    const uintptr_t r12 = static_cast<uintptr_t>(c->R12);
    const unsigned long long r14 = static_cast<unsigned long long>(c->R14);
    bool rdx_ok = false;
    bool r8_ok = false;
    const uint64_t at_rdx = ReadQwordGuarded(rdx, &rdx_ok);
    const uint64_t at_r8 = ReadQwordGuarded(r8, &r8_ok);
    // r14 and r12 carry the completer's HRESULT and record when the site is
    // the drop path; guarded reads keep a non-record site from faulting.
    const uint64_t rec_tag = ReadQwordGuarded(r12 + 0x18u);
    const uint64_t rec_word = ReadQwordGuarded(r12 + 0x20u);
    char line[384];
    int len = std::snprintf(
        line, sizeof(line),
        "[Blackwall][grp] hit guest+0x%llX hits=%lld tid=%u ms=%llu "
        "rcx=0x%llX rdx=0x%llX [rdx]=%s0x%llX r8=0x%llX [r8]=%s0x%llX "
        "rdi=0x%llX rsi=0x%llX r12=0x%llX [r12+18]=%llX [r12+20]=%llX r14=0x%llX\n",
        static_cast<unsigned long long>(g_probe.rva), hits,
        static_cast<unsigned>(GetCurrentThreadId()), now,
        static_cast<unsigned long long>(rcx), static_cast<unsigned long long>(rdx),
        rdx_ok ? "" : "?", static_cast<unsigned long long>(at_rdx),
        static_cast<unsigned long long>(r8), r8_ok ? "" : "?",
        static_cast<unsigned long long>(at_r8), static_cast<unsigned long long>(rdi),
        static_cast<unsigned long long>(rsi), static_cast<unsigned long long>(r12),
        static_cast<unsigned long long>(rec_tag), static_cast<unsigned long long>(rec_word),
        r14);
    WriteLine(line, len);
    if (hits >= g_probe.from_hit && g_probe.dump) {
        ++g_probe.captured;
        DumpMgrRaw(rcx);
        DumpFenceManager(rcx, rdx);
        DumpTaskObject(rdi, rsi);
    } else if (hits >= g_probe.from_hit) {
        ++g_probe.captured;
    }
    // The shipped byte goes back and the trap flag steps the instruction in
    // place, the same protocol the hit-count watcher runs, so the guest
    // executes the code it shipped.
    WriteByte(g_probe.address, g_probe.original);
    g_probe.pending_thread = static_cast<long>(GetCurrentThreadId());
    c->EFlags |= 0x100u;
    return EXCEPTION_CONTINUE_EXECUTION;
}

}  // namespace

bool InstallGuestRegProbe(uintptr_t guest_base) {
    const char* spec = std::getenv("BLACKWALL_GUEST_REGPROBE");
    if (!spec || spec[0] == '\0') return false;
    if (g_probe.veh) return true;
    // <rva-hex>:<from-hit-decimal>; the threshold may be omitted, which means
    // capture from the first hit.
    char* end = nullptr;
    const unsigned long long rva = std::strtoull(spec, &end, 16);
    if (end == spec || rva == 0) return false;
    long long from_hit = 1;
    long long dump = 1;
    if (*end == ':') {
        from_hit = std::strtoll(end + 1, nullptr, 10);
        char* end2 = nullptr;
        const char* dump_spec = std::strchr(end + 1, ':');
        if (dump_spec) dump = std::strtoll(dump_spec + 1, &end2, 10);
        if (dump != 1) dump = 0;
    }
    if (from_hit < 1) from_hit = 1;
    g_probe.dump = dump;

    uint8_t* address = reinterpret_cast<uint8_t*>(guest_base + rva);
    // The one cross-tool guard: a byte the hit-count watcher already patched
    // is not a site this probe may take. Arming over it would read the
    // watcher's 0xCC as the shipped byte and storm on the same int3 forever.
    if (GuestBreakpointSiteAt(reinterpret_cast<uintptr_t>(address))) {
        char line[128];
        const int len = std::snprintf(
            line, sizeof(line),
            "[Blackwall][grp] refused guest+0x%llX: the hit-count watcher holds this byte\n",
            static_cast<unsigned long long>(rva));
        WriteLine(line, len);
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(address, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) {
        return false;
    }
    g_probe.address = address;
    g_probe.rva = rva;
    g_probe.from_hit = from_hit;
    g_probe.original = *address;
    if (!WriteByte(address, 0xCC)) {
        g_probe.address = nullptr;
        return false;
    }
    g_probe.start_ms = NowMs();
    // Added after the watcher's install, so this filter sits at the head of
    // the vectored chain: it answers only its own address and passes every
    // other exception through, which keeps the watcher ahead of the tracer's
    // int3-skip filter exactly as when the watcher ran alone. The two never
    // patch the same byte: the watcher installs first and the guard above
    // refuses a byte it holds.
    g_probe.veh = AddVectoredExceptionHandler(1u, &ProbeFilter);
    if (!g_probe.veh) {
        WriteByte(address, g_probe.original);
        g_probe.address = nullptr;
        return false;
    }
    InterlockedExchange(&g_probe.armed, 1);
    char line[96];
    const int len = std::snprintf(
        line, sizeof(line), "[Blackwall][grp] armed guest+0x%llX from=%lld dump=%lld\n",
        static_cast<unsigned long long>(rva), from_hit, dump);
    WriteLine(line, len);
    return true;
}

void RemoveGuestRegProbe() {
    if (!g_probe.veh) return;
    InterlockedExchange(&g_probe.armed, 0);
    // Let a hit still in flight finish its single step before the handler
    // goes away: a step exception with no handler is unhandled and kills the
    // run. The same drain the hit-count watcher runs; the guest's worker
    // threads can still be executing guest code when the entry call returns,
    // so an in-flight hit here is the normal case, not a rarity. A hit seen
    // while disarmed self-heals without arming a step.
    Sleep(50);
    // The shipped byte goes back while this filter still owns its chain
    // position, so a hit in the window cannot meet an armed 0xCC with nobody
    // behind it. The restore is idempotent against the disarm branch.
    if (g_probe.address) {
        WriteByte(g_probe.address, g_probe.original);
        g_probe.address = nullptr;
    }
    RemoveVectoredExceptionHandler(g_probe.veh);
    g_probe.veh = nullptr;
    char line[128];
    const int len = std::snprintf(line, sizeof(line),
                                  "[Blackwall][grp] removed site guest+0x%llX hits=%lld "
                                  "captured=%lld\n",
                                  static_cast<unsigned long long>(g_probe.rva),
                                  g_probe.hits, g_probe.captured);
    WriteLine(line, len);
}

void QuiesceGuestRegProbeBytes() {
    if (!g_probe.veh) return;
    InterlockedExchange(&g_probe.bytes_down, 1);
    if (g_probe.address) WriteByte(g_probe.address, g_probe.original);
}

void RearmGuestRegProbeBytes() {
    if (!g_probe.veh) return;
    InterlockedExchange(&g_probe.bytes_down, 0);
    if (!g_probe.armed) return;
    if (g_probe.address) WriteByte(g_probe.address, 0xCC);
}

size_t FormatGuestRegProbeReport(char* out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!g_probe.veh && g_probe.hits == 0) return 0;
    const int len =
        std::snprintf(out, cap, "site guest+0x%llX hits=%lld captured=%lld",
                      static_cast<unsigned long long>(g_probe.rva), g_probe.hits,
                      g_probe.captured);
    if (len <= 0) {
        out[0] = '\0';
        return 0;
    }
    return static_cast<size_t>(len);
}

}  // namespace blackwall::runtime

#else

namespace blackwall::runtime {

bool InstallGuestRegProbe(uintptr_t) { return false; }
void RemoveGuestRegProbe() {}
void QuiesceGuestRegProbeBytes() {}
void RearmGuestRegProbeBytes() {}
size_t FormatGuestRegProbeReport(char* out, size_t cap) {
    if (out && cap) out[0] = '\0';
    return 0;
}

}  // namespace blackwall::runtime

#endif
