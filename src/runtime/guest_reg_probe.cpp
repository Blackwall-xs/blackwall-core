// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/guest_reg_probe.h"

#include <cctype>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>

#endif  // _WIN32

namespace blackwall::runtime {

GuestRegProbeSpec ParseGuestRegProbeSpec(const char* spec) {
    GuestRegProbeSpec out;
    if (!spec || spec[0] == '\0') return out;
    char* end = nullptr;
    const unsigned long long rva = std::strtoull(spec, &end, 16);
    if (end == spec || rva == 0) return out;
    out.rva = static_cast<uint64_t>(rva);
    out.from_hit = 1;
    out.dump = true;
    if (*end == ':') {
        const char* from = end + 1;
        char* from_end = nullptr;
        const long long parsed = std::strtoll(from, &from_end, 10);
        if (from_end != from) out.from_hit = parsed;
        if (out.from_hit < 1) out.from_hit = 1;
        end = from_end;
        if (end && *end == ':') {
            const char* dump_start = end + 1;
            char* dump_end = nullptr;
            const long long parsed_dump = std::strtoll(dump_start, &dump_end, 10);
            if (dump_end != dump_start) {
                out.dump = (parsed_dump == 1);
                end = dump_end;
            }
        }
    }
    while (*end != '\0' && std::isspace(static_cast<unsigned char>(*end)) != 0) ++end;
    if (*end != '\0') return GuestRegProbeSpec{};
    out.valid = true;
    return out;
}

#if defined(_WIN32)

namespace {

constexpr unsigned kMaxPending = 64;
volatile long g_pending[kMaxPending] = {};

struct ProbeState {
    uint8_t* address = nullptr;
    uint64_t rva = 0;
    uint8_t original = 0;
    long long hits = 0;
    long long captured = 0;
    long long from_hit = 1;
    bool dump = true;
    unsigned long long start_ms = 0;
    void* veh = nullptr;
    volatile long armed = 0;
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

bool PageReadable(const void* address) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(address, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    constexpr DWORD kReadMask = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & kReadMask) == 0) return false;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
    return true;
}

bool RangeReadable(const void* address, size_t size) {
    if (!address || size == 0) return false;
    const uintptr_t start = reinterpret_cast<uintptr_t>(address);
    if (size - 1u > UINTPTR_MAX - start) return false;
    const uintptr_t last = (start + size - 1u) & ~static_cast<uintptr_t>(0xFFFu);
    uintptr_t page = start & ~static_cast<uintptr_t>(0xFFFu);
    for (;;) {
        if (!PageReadable(reinterpret_cast<const void*>(page))) return false;
        if (page == last) break;
        page += 0x1000u;
    }
    return true;
}

uint64_t ReadQwordGuarded(uintptr_t address, bool* ok = nullptr) {
    if (ok) *ok = false;
    if (!RangeReadable(reinterpret_cast<const void*>(address), sizeof(uint64_t))) return 0;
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

void MarkPending(uint32_t thread) {
    for (unsigned i = 0; i < kMaxPending; ++i) {
        const long tid = static_cast<long>(thread);
        if (InterlockedCompareExchange(&g_pending[i], tid, 0) == 0) return;
        if (g_pending[i] == tid) return;
    }
}

bool ConsumePending(uint32_t thread) {
    const long tid = static_cast<long>(thread);
    for (unsigned i = 0; i < kMaxPending; ++i) {
        if (g_pending[i] == tid &&
            InterlockedCompareExchange(&g_pending[i], 0, tid) == tid) {
            return true;
        }
    }
    return false;
}

// The fence manager's tag map, walked raw so the layout is shown by the dump
// rather than assumed from the static read. The map sits at mgr+0x50: table at
// map+0x128 (mgr+0x178), mask at map+0x140 (mgr+0x190), chain sentinel at
// map+0x118 (mgr+0x168). Bucket entries are 16 bytes {head, alt}; chain nodes
// carry {next@+0x00, ?@+0x08, key@+0x10, ?@+0x18}. The park sync word is at
// mgr+0x538 and the park counter at mgr+0x540.
void DumpFenceManager(uintptr_t mgr, uint64_t wait_tag) {
    char line[224];
    if (!RangeReadable(reinterpret_cast<const void*>(mgr), 0x548u)) {
        const int len = std::snprintf(
            line, sizeof(line), "[Blackwall][grp] mgr=0x%llX unreadable\n",
            static_cast<unsigned long long>(mgr));
        WriteLine(line, len);
        return;
    }
    const uint64_t sentinel = ReadQwordGuarded(mgr + 0x168u);
    const uint64_t table = ReadQwordGuarded(mgr + 0x178u);
    const uint64_t mask = ReadQwordGuarded(mgr + 0x190u);
    const uint64_t sync_word = ReadQwordGuarded(mgr + 0x538u);
    const uint64_t park_count = ReadQwordGuarded(mgr + 0x540u);
    int len = std::snprintf(
        line, sizeof(line),
        "[Blackwall][grp] mgr=0x%llX sentinel=0x%llX table=0x%llX mask=%llu "
        "sync=%llu parks=%llu\n",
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
        const int tlen = std::snprintf(
            line, sizeof(line), "[Blackwall][grp] table unreadable for %llu buckets\n",
            static_cast<unsigned long long>(buckets));
        WriteLine(line, tlen);
        return;
    }
    unsigned printed = 0;
    char node_line[320];
    for (uint64_t b = 0; b < buckets && printed < 100u; ++b) {
        uint64_t node = ReadQwordGuarded(table + b * 16u);
        unsigned depth = 0;
        while (node != 0 && node != sentinel && printed < 100u && depth < 12u) {
            if (!RangeReadable(reinterpret_cast<const void*>(node), 32u)) break;
            const uint64_t w[4] = {
                ReadQwordGuarded(node), ReadQwordGuarded(node + 8u),
                ReadQwordGuarded(node + 0x10u), ReadQwordGuarded(node + 0x18u)};
            const bool waited = (w[2] == wait_tag);
            const int nlen = std::snprintf(
                node_line, sizeof(node_line),
                "[Blackwall][grp] mgr=0x%llX bucket=%llu depth=%u node=0x%llX "
                "next=0x%llX w1=0x%llX key=0x%llX w3=0x%llX%s\n",
                static_cast<unsigned long long>(mgr),
                static_cast<unsigned long long>(b), depth,
                static_cast<unsigned long long>(node),
                static_cast<unsigned long long>(w[0]),
                static_cast<unsigned long long>(w[1]),
                static_cast<unsigned long long>(w[2]),
                static_cast<unsigned long long>(w[3]),
                waited ? " <== wait" : "");
            WriteLine(node_line, nlen);
            ++printed;
            ++depth;
            if (w[0] == node) break;
            node = w[0];
        }
    }
}

// The manager's header, waiter-map and park fields, one qword per line, so a
// boot dump can answer a layout disagreement without a second probe.
void DumpFenceManagerFields(uintptr_t mgr) {
    char line[192];
    static const struct {
        const char* name;
        uintptr_t offset;
        unsigned count;
    } ranges[] = {
        {"m", 0x40u, 2u},   {"h", 0x140u, 12u}, {"b", 0x1A0u, 4u},
        {"w", 0x260u, 10u}, {"l", 0x2A0u, 6u},  {"p", 0x530u, 3u},
    };
    for (const auto& r : ranges) {
        for (unsigned k = 0; k < r.count; ++k) {
            const uintptr_t address = mgr + r.offset + k * 8u;
            if (!RangeReadable(reinterpret_cast<const void*>(address), 8u)) continue;
            const int len = std::snprintf(
                line, sizeof(line), "[Blackwall][grp] %s+%llX=0x%llX\n", r.name,
                static_cast<unsigned long long>(r.offset + k * 8u),
                static_cast<unsigned long long>(ReadQwordGuarded(address)));
            WriteLine(line, len);
        }
    }
}

// The pump's task cursor: the task object the wait call names plus the pump
// context beside it, so the tag and the task kind are printed together.
void DumpTaskObject(uintptr_t task, uintptr_t pump_ctx) {
    char line[384];
    if (RangeReadable(reinterpret_cast<const void*>(task), 0x40u)) {
        const uint64_t w[8] = {
            ReadQwordGuarded(task), ReadQwordGuarded(task + 8u),
            ReadQwordGuarded(task + 0x10u), ReadQwordGuarded(task + 0x18u),
            ReadQwordGuarded(task + 0x20u), ReadQwordGuarded(task + 0x28u),
            ReadQwordGuarded(task + 0x30u), ReadQwordGuarded(task + 0x38u)};
        const int len = std::snprintf(
            line, sizeof(line),
            "[Blackwall][grp] task=0x%llX t0=0x%llX t1=0x%llX t2=0x%llX "
            "t3(tag)=0x%llX t4=0x%llX t5=0x%llX t6=0x%llX t7=0x%llX\n",
            static_cast<unsigned long long>(task),
            static_cast<unsigned long long>(w[0]),
            static_cast<unsigned long long>(w[1]),
            static_cast<unsigned long long>(w[2]),
            static_cast<unsigned long long>(w[3]),
            static_cast<unsigned long long>(w[4]),
            static_cast<unsigned long long>(w[5]),
            static_cast<unsigned long long>(w[6]),
            static_cast<unsigned long long>(w[7]));
        WriteLine(line, len);
    }
    if (RangeReadable(reinterpret_cast<const void*>(pump_ctx), 0x20u)) {
        const uint64_t s[4] = {
            ReadQwordGuarded(pump_ctx), ReadQwordGuarded(pump_ctx + 8u),
            ReadQwordGuarded(pump_ctx + 0x10u), ReadQwordGuarded(pump_ctx + 0x18u)};
        const int len = std::snprintf(
            line, sizeof(line),
            "[Blackwall][grp] pumpctx=0x%llX s0=0x%llX s1=0x%llX s2=0x%llX s3=0x%llX\n",
            static_cast<unsigned long long>(pump_ctx),
            static_cast<unsigned long long>(s[0]),
            static_cast<unsigned long long>(s[1]),
            static_cast<unsigned long long>(s[2]),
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
        if (ConsumePending(GetCurrentThreadId())) {
            if (g_probe.armed && !g_probe.bytes_down && g_probe.address) {
                WriteByte(g_probe.address, 0xCC);
            }
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (code != EXCEPTION_BREAKPOINT) return EXCEPTION_CONTINUE_SEARCH;
    if (!g_probe.address ||
        reinterpret_cast<const uint8_t*>(info->ContextRecord->Rip) != g_probe.address) {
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
    const uint64_t rec_tag = ReadQwordGuarded(r12 + 0x18u);
    const uint64_t rec_word = ReadQwordGuarded(r12 + 0x20u);
    char line[384];
    const int len = std::snprintf(
        line, sizeof(line),
        "[Blackwall][grp] hit guest+0x%llX hits=%lld tid=%u ms=%llu "
        "rcx=0x%llX rdx=0x%llX [rdx]=%s0x%llX r8=0x%llX [r8]=%s0x%llX "
        "rdi=0x%llX rsi=0x%llX r12=0x%llX [r12+18]=0x%llX [r12+20]=0x%llX "
        "r14=0x%llX\n",
        static_cast<unsigned long long>(g_probe.rva), hits,
        static_cast<unsigned>(GetCurrentThreadId()), now,
        static_cast<unsigned long long>(rcx),
        static_cast<unsigned long long>(rdx), rdx_ok ? "" : "?",
        static_cast<unsigned long long>(at_rdx),
        static_cast<unsigned long long>(r8), r8_ok ? "" : "?",
        static_cast<unsigned long long>(at_r8),
        static_cast<unsigned long long>(rdi),
        static_cast<unsigned long long>(rsi),
        static_cast<unsigned long long>(r12),
        static_cast<unsigned long long>(rec_tag),
        static_cast<unsigned long long>(rec_word), r14);
    WriteLine(line, len);
    if (hits >= g_probe.from_hit) {
        InterlockedIncrement64(&g_probe.captured);
        if (g_probe.dump) {
            DumpFenceManagerFields(rcx);
            DumpFenceManager(rcx, rdx);
            DumpTaskObject(rdi, rsi);
        }
    }
    // The shipped byte goes back and the trap flag steps the instruction in
    // place; the single-step handler above re-arms the site.
    WriteByte(g_probe.address, g_probe.original);
    MarkPending(GetCurrentThreadId());
    c->EFlags |= 0x100u;
    return EXCEPTION_CONTINUE_EXECUTION;
}

}  // namespace

bool InstallGuestRegProbe(uintptr_t guest_base) {
    const char* spec = std::getenv("BLACKWALL_GUEST_REGPROBE");
    if (!spec || spec[0] == '\0') return false;
    if (g_probe.veh) return true;
    const GuestRegProbeSpec parsed = ParseGuestRegProbeSpec(spec);
    if (!parsed.valid) return false;
    uint8_t* address = reinterpret_cast<uint8_t*>(guest_base + parsed.rva);
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(address, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) {
        return false;
    }
    g_probe.address = address;
    g_probe.rva = parsed.rva;
    g_probe.original = *address;
    g_probe.hits = 0;
    g_probe.captured = 0;
    g_probe.from_hit = parsed.from_hit;
    g_probe.dump = parsed.dump;
    if (!WriteByte(address, 0xCC)) {
        g_probe.address = nullptr;
        return false;
    }
    g_probe.start_ms = NowMs();
    g_probe.veh = AddVectoredExceptionHandler(1u, &ProbeFilter);
    if (!g_probe.veh) {
        WriteByte(address, g_probe.original);
        g_probe.address = nullptr;
        return false;
    }
    InterlockedExchange(&g_probe.armed, 1);
    char line[128];
    const int len = std::snprintf(
        line, sizeof(line), "[Blackwall][grp] armed guest+0x%llX from=%lld dump=%lld\n",
        static_cast<unsigned long long>(parsed.rva),
        static_cast<long long>(parsed.from_hit), parsed.dump ? 1LL : 0LL);
    WriteLine(line, len);
    return true;
}

void RemoveGuestRegProbe() {
    if (!g_probe.veh) return;
    InterlockedExchange(&g_probe.armed, 0);
    // Let an in-flight single step drain before the handler goes away: a step
    // with no handler is an unhandled exception the boot dies from. The filter
    // restores the shipped byte for any hit seen while disarmed.
    Sleep(50);
    for (unsigned i = 0; i < kMaxPending; ++i) InterlockedExchange(&g_pending[i], 0);
    if (g_probe.address) {
        WriteByte(g_probe.address, g_probe.original);
        g_probe.address = nullptr;
    }
    RemoveVectoredExceptionHandler(g_probe.veh);
    g_probe.veh = nullptr;
    char line[160];
    const int len = std::snprintf(
        line, sizeof(line),
        "[Blackwall][grp] removed site guest+0x%llX hits=%lld captured=%lld\n",
        static_cast<unsigned long long>(g_probe.rva), g_probe.hits, g_probe.captured);
    WriteLine(line, len);
}

bool GuestRegProbeInstalled() { return g_probe.veh != nullptr; }

void QuiesceGuestRegProbeBytes() {
    if (!g_probe.veh) return;
    InterlockedExchange(&g_probe.bytes_down, 1);
    if (g_probe.address) WriteByte(g_probe.address, g_probe.original);
}

void RearmGuestRegProbeBytes() {
    if (!g_probe.veh) return;
    InterlockedExchange(&g_probe.bytes_down, 0);
    if (!g_probe.armed || !g_probe.address) return;
    WriteByte(g_probe.address, 0xCC);
}

size_t FormatGuestRegProbeReport(char* out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!g_probe.veh && g_probe.hits == 0) return 0;
    const int len = std::snprintf(
        out, cap, "site guest+0x%llX hits=%lld captured=%lld",
        static_cast<unsigned long long>(g_probe.rva), g_probe.hits, g_probe.captured);
    if (len <= 0) {
        out[0] = '\0';
        return 0;
    }
    const size_t written = static_cast<size_t>(len);
    return written < cap ? written : cap - 1;
}

#else  // !_WIN32

bool InstallGuestRegProbe(uintptr_t) { return false; }
void RemoveGuestRegProbe() {}
bool GuestRegProbeInstalled() { return false; }
void QuiesceGuestRegProbeBytes() {}
void RearmGuestRegProbeBytes() {}
size_t FormatGuestRegProbeReport(char* out, size_t cap) {
    if (out && cap) out[0] = 0;
    return 0;
}

#endif  // _WIN32

}  // namespace blackwall::runtime
