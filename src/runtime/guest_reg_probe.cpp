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

#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace blackwall::runtime {

namespace {

// The offset-list read mode (i409): a bounded list of <reg>+<off> pairs read
// at every hit, one guarded qword each, printed after the register line. The
// cap is small on purpose: the list is a forensic probe, not a memory walker,
// and a long list multiplies the per-hit line count on a hot site.
constexpr unsigned kMaxOffsetReads = 16;
constexpr unsigned long long kMaxOffsetRead = 0x100000ull;

// The 64-bit registers the list may name. A base pointer the guest holds at a
// probed site lives in one of these.
enum class RegId : uint8_t {
    Rax, Rbx, Rcx, Rdx, Rsi, Rdi, Rbp, Rsp,
    R8, R9, R10, R11, R12, R13, R14, R15,
};

struct RegName {
    const char* name;
    RegId id;
};

const RegName kRegNames[] = {
    {"rax", RegId::Rax}, {"rbx", RegId::Rbx}, {"rcx", RegId::Rcx}, {"rdx", RegId::Rdx},
    {"rsi", RegId::Rsi}, {"rdi", RegId::Rdi}, {"rbp", RegId::Rbp}, {"rsp", RegId::Rsp},
    {"r8", RegId::R8},   {"r9", RegId::R9},   {"r10", RegId::R10}, {"r11", RegId::R11},
    {"r12", RegId::R12}, {"r13", RegId::R13}, {"r14", RegId::R14}, {"r15", RegId::R15},
};

struct OffsetRead {
    RegId reg;
    uint64_t off;
};

bool ResolveReg(const char* text, size_t len, RegId* out) {
    if (len == 0 || len > 3) return false;
    for (const RegName& r : kRegNames) {
        if (std::strlen(r.name) != len) continue;
        bool same = true;
        for (size_t i = 0; i < len; ++i) {
            const int lower = std::tolower(static_cast<unsigned char>(text[i]));
            if (lower != r.name[i]) {
                same = false;
                break;
            }
        }
        if (same) {
            *out = r.id;
            return true;
        }
    }
    return false;
}

const char* RegNameOf(RegId id) {
    for (const RegName& r : kRegNames) {
        if (r.id == id) return r.name;
    }
    return "?";
}

uintptr_t ReadNamedReg(const CONTEXT& c, RegId id) {
    switch (id) {
        case RegId::Rax: return static_cast<uintptr_t>(c.Rax);
        case RegId::Rbx: return static_cast<uintptr_t>(c.Rbx);
        case RegId::Rcx: return static_cast<uintptr_t>(c.Rcx);
        case RegId::Rdx: return static_cast<uintptr_t>(c.Rdx);
        case RegId::Rsi: return static_cast<uintptr_t>(c.Rsi);
        case RegId::Rdi: return static_cast<uintptr_t>(c.Rdi);
        case RegId::Rbp: return static_cast<uintptr_t>(c.Rbp);
        case RegId::Rsp: return static_cast<uintptr_t>(c.Rsp);
        case RegId::R8: return static_cast<uintptr_t>(c.R8);
        case RegId::R9: return static_cast<uintptr_t>(c.R9);
        case RegId::R10: return static_cast<uintptr_t>(c.R10);
        case RegId::R11: return static_cast<uintptr_t>(c.R11);
        case RegId::R12: return static_cast<uintptr_t>(c.R12);
        case RegId::R13: return static_cast<uintptr_t>(c.R13);
        case RegId::R14: return static_cast<uintptr_t>(c.R14);
        case RegId::R15: return static_cast<uintptr_t>(c.R15);
    }
    return 0;
}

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
    // The i409 offset list: read at every hit, after the register line.
    OffsetRead reads[kMaxOffsetReads] = {};
    unsigned read_count = 0;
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

// One ':'-separated field of the spec: its text, its length, and whether the
// spec carries it at all.
struct SpecField {
    const char* text = "";
    size_t len = 0;
    bool present = false;
};

// Splits the spec on ':' into at most `capacity` fields. False when the spec
// carries more fields than the shape allows.
bool SplitSpec(const char* spec, SpecField* fields, unsigned capacity, unsigned* count) {
    unsigned n = 0;
    const char* start = spec;
    for (const char* p = spec;; ++p) {
        if (*p != ':' && *p != '\0') continue;
        if (n == capacity) return false;
        fields[n].text = start;
        fields[n].len = static_cast<size_t>(p - start);
        fields[n].present = true;
        ++n;
        if (*p == '\0') break;
        start = p + 1;
    }
    *count = n;
    return true;
}

// Whole-field parses: the field must parse in full, so trailing junk is a
// refusal and not a silently shortened number.
bool ParseHexField(const SpecField& f, unsigned long long* out) {
    char buf[32];
    if (!f.present || f.len == 0 || f.len >= sizeof(buf)) return false;
    std::memcpy(buf, f.text, f.len);
    buf[f.len] = '\0';
    char* end = nullptr;
    const unsigned long long value = std::strtoull(buf, &end, 16);
    if (end == buf || *end != '\0') return false;
    *out = value;
    return true;
}

bool ParseDecField(const SpecField& f, long long* out) {
    char buf[24];
    if (!f.present || f.len == 0 || f.len >= sizeof(buf)) return false;
    std::memcpy(buf, f.text, f.len);
    buf[f.len] = '\0';
    char* end = nullptr;
    const long long value = std::strtoll(buf, &end, 10);
    if (end == buf || *end != '\0') return false;
    *out = value;
    return true;
}

// One refusal line for every malformed spec, so a boot's stderr carries the
// reason the probe did not arm instead of a bare silence.
void WriteLine(const char* line, int len);

void RefuseSpec(const char* fmt, ...) {
    char body[224];
    va_list args;
    va_start(args, fmt);
    const int used = std::vsnprintf(body, sizeof(body), fmt, args);
    va_end(args);
    if (used <= 0) return;
    char line[288];
    const int len = std::snprintf(line, sizeof(line), "[Blackwall][grp] refused: %s\n", body);
    WriteLine(line, len);
}

// The offset list, parsed once at install: entries separated by `,` or `;`,
// each `<reg>+<off>` with the offset in hex (`0x` optional), or a bare `<off>`
// that continues the previous entry's register. Every entry is validated here,
// so a malformed list refuses the install instead of arming a site and
// printing half a read set. Returns false with `err` set to the reason.
bool ParseOffsetList(const char* list, OffsetRead* out, unsigned* count, char* err,
                     size_t err_cap) {
    unsigned n = 0;
    bool have_reg = false;
    RegId last = RegId::Rax;
    const char* p = list;
    if (*p == '\0') {
        std::snprintf(err, err_cap, "empty offset list");
        return false;
    }
    while (*p) {
        const char* tok = p;
        while (*p && *p != ',' && *p != ';') ++p;
        const size_t len = static_cast<size_t>(p - tok);
        if (len == 0) {
            std::snprintf(err, err_cap, "empty entry in the offset list");
            return false;
        }
        if (n >= kMaxOffsetReads) {
            std::snprintf(err, err_cap, "more than %u entries", kMaxOffsetReads);
            return false;
        }
        RegId reg = last;
        const char* off_text = tok;
        size_t off_len = len;
        const char* plus = static_cast<const char*>(std::memchr(tok, '+', len));
        if (plus) {
            const size_t reg_len = static_cast<size_t>(plus - tok);
            if (reg_len == 0) {
                // "+<off>": the previous entry's register continues.
                if (!have_reg) {
                    std::snprintf(err, err_cap,
                                  "entry %.16s has no register and no previous one", tok);
                    return false;
                }
            } else if (!ResolveReg(tok, reg_len, &reg)) {
                std::snprintf(err, err_cap, "entry %.16s names an unknown register", tok);
                return false;
            }
            off_text = plus + 1;
            off_len = len - reg_len - 1;
        } else if (!have_reg) {
            std::snprintf(err, err_cap, "entry %.16s has no register", tok);
            return false;
        }
        char buf[24];
        if (off_len == 0 || off_len >= sizeof(buf)) {
            std::snprintf(err, err_cap, "entry %.16s has no usable offset", tok);
            return false;
        }
        std::memcpy(buf, off_text, off_len);
        buf[off_len] = '\0';
        char* end = nullptr;
        const unsigned long long off = std::strtoull(buf, &end, 16);
        if (end == buf || *end != '\0') {
            std::snprintf(err, err_cap, "offset %.16s is not hex", buf);
            return false;
        }
        if (off > kMaxOffsetRead) {
            std::snprintf(err, err_cap, "offset 0x%llX is past the 0x%llX cap", off,
                          kMaxOffsetRead);
            return false;
        }
        out[n].reg = reg;
        out[n].off = off;
        ++n;
        have_reg = true;
        last = reg;
        if (*p) ++p;
    }
    if (n == 0) {
        std::snprintf(err, err_cap, "empty offset list");
        return false;
    }
    *count = n;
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
    // The i409 offset list, one guarded qword per entry, on every hit from the
    // first (the same reach as the register line): a failed read prints 0 with
    // the pointer raw and the `?` marker, so a base that is not a valid object
    // leaves evidence instead of a second crash.
    for (unsigned i = 0; i < g_probe.read_count; ++i) {
        const OffsetRead& r = g_probe.reads[i];
        const uintptr_t addr = ReadNamedReg(*c, r.reg) + static_cast<uintptr_t>(r.off);
        bool ok = false;
        const uint64_t value = ReadQwordGuarded(addr, &ok);
        const int rlen = std::snprintf(
            line, sizeof(line),
            "[Blackwall][grp] rd guest+0x%llX hit=%lld %s+0x%llX=%s0x%llX ptr=0x%llX\n",
            static_cast<unsigned long long>(g_probe.rva), hits, RegNameOf(r.reg),
            static_cast<unsigned long long>(r.off), ok ? "" : "?",
            static_cast<unsigned long long>(value), static_cast<unsigned long long>(addr));
        WriteLine(line, rlen);
    }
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
    // <rva-hex>[:<from-hit-decimal>[:<dump-0-or-1>[:<offset-list>]]]
    //
    // Fields are positional and every one is validated here, before the byte
    // is touched, so a malformed spec refuses the install and names the field
    // instead of arming a site with half a configuration. An empty field keeps
    // its default (from-hit 1, dumps on, no reads), and the three historical
    // forms - <rva>, <rva>:<from-hit> and <rva>:<from-hit>:<dump> - parse
    // exactly as they did. The dump field is the one that used to swallow
    // anything but 1 and turn dumps off in silence; it now accepts only 0 or 1
    // and refuses the rest by name.
    SpecField fields[4];
    unsigned field_count = 0;
    if (!SplitSpec(spec, fields, 4, &field_count)) {
        RefuseSpec("the spec takes at most <rva>[:<from-hit>[:<dump>[:<reg>+<off>,...]]]");
        return false;
    }
    unsigned long long rva = 0;
    if (!ParseHexField(fields[0], &rva) || rva == 0) {
        RefuseSpec("the RVA field is missing or not hex");
        return false;
    }
    long long from_hit = 1;
    if (fields[1].present && fields[1].len > 0 && !ParseDecField(fields[1], &from_hit)) {
        RefuseSpec("the from-hit field is not a decimal number");
        return false;
    }
    long long dump = 1;
    if (fields[2].present && fields[2].len > 0) {
        if (fields[2].len != 1 || (fields[2].text[0] != '0' && fields[2].text[0] != '1')) {
            RefuseSpec("the dump field is not 0 or 1 (dumps default to on)");
            return false;
        }
        dump = fields[2].text[0] == '1' ? 1 : 0;
    }
    if (from_hit < 1) from_hit = 1;
    OffsetRead reads[kMaxOffsetReads] = {};
    unsigned read_count = 0;
    if (fields[3].present && fields[3].len > 0) {
        char list[256];
        char err[160] = {};
        if (fields[3].len >= sizeof(list)) {
            RefuseSpec("the offset list is too long");
            return false;
        }
        std::memcpy(list, fields[3].text, fields[3].len);
        list[fields[3].len] = '\0';
        if (!ParseOffsetList(list, reads, &read_count, err, sizeof(err))) {
            RefuseSpec("offset list \"%.100s\": %.80s", list, err);
            return false;
        }
    }
    g_probe.dump = dump;
    g_probe.read_count = read_count;
    for (unsigned i = 0; i < read_count; ++i) {
        g_probe.reads[i] = reads[i];
    }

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
    char line[112];
    const int len = std::snprintf(
        line, sizeof(line),
        "[Blackwall][grp] armed guest+0x%llX from=%lld dump=%lld reads=%u\n",
        static_cast<unsigned long long>(rva), from_hit, dump, read_count);
    WriteLine(line, len);
    // One line per requested pair, so a boot's log proves the read set the
    // probe actually armed with rather than the one the caller meant to send.
    for (unsigned i = 0; i < read_count; ++i) {
        const int rlen = std::snprintf(line, sizeof(line),
                                       "[Blackwall][grp] read %u: %s+0x%llX\n", i + 1,
                                       RegNameOf(g_probe.reads[i].reg),
                                       static_cast<unsigned long long>(
                                           g_probe.reads[i].off));
        WriteLine(line, rlen);
    }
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
