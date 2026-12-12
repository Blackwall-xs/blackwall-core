// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F75 (issue #221): Zen 2 CLZERO loop batching and the thread-local
// VirtualQuery permission cache in the VEH emulator.
//
// What has to hold:
//   * the tight four-instruction CLZERO loop is detected with the compare in
//     either direction (`39` counter in r/m, `3B` counter in reg) and with
//     REX.B/REX.R honoured, and a look-alike whose compare or back-edge does
//     not match still decodes as the plain one-line CLZERO;
//   * a detected loop zeroes its whole bounded contiguous span in one
//     exception, up to the configurable batch limit, instead of one fault per
//     64-byte line - measured as an exact fault count on a host that has no
//     native CLZERO (where the VEH path runs), and as native byte-exact
//     execution where it has;
//   * the zeroed byte range is exact: nothing before the span, nothing past
//     its end, and a span that runs into an unwritable page stops at that
//     page's boundary;
//   * the thread-local permission cache answers the repeated questions of a
//     per-line loop without a VirtualQuery each, and the HLE VirtualProtect
//     hook's invalidation makes a cached "writable" answer die with the
//     protection that backed it.

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#endif

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "blackwall/loader/console_insn.h"
#include "sx_check.h"

#if defined(_WIN32)
// The permission changes go through the HLE hooks the same way a title's
// imports would, so the invalidation under test is the one the hooks run.
extern "C" BOOL WINAPI HleVirtualProtect(LPVOID address, SIZE_T size, DWORD new_prot,
                                         DWORD* old_prot);
#endif

namespace {

namespace ci = blackwall::console_insn;
using ci::ClzeroBatchLimit;
using ci::Decode;
using ci::EmulatedInstructionCount;
using ci::InstallVectoredHandler;
using ci::Kind;
using ci::PatchedSiteCount;
using ci::PermissionCacheHits;
using ci::PermissionCacheMisses;
using ci::RemoveVectoredHandler;
using ci::SetClzeroBatchLimit;

// The batch limit clamps: below one line it becomes one line, above the
// emulator's hard ceiling it becomes the ceiling, and the default is 2 MiB.
void TestBatchLimitClamps() {
    SX_REQUIRE(ClzeroBatchLimit() == 2u * 1024u * 1024u);
    SetClzeroBatchLimit(0);
    SX_REQUIRE(ClzeroBatchLimit() == 64u);
    SetClzeroBatchLimit(size_t{1} << 40);
    SX_REQUIRE(ClzeroBatchLimit() == 2u * 1024u * 1024u * 1024u);
    SetClzeroBatchLimit(2u * 1024u * 1024u);
}

void TestDecoder() {
    // Canonical: clzero; add rax,0x40; cmp rdx,rax; jb -12.
    const uint8_t canonical[] = {0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40,
                                 0x48, 0x39, 0xD0, 0x72, 0xF4};
    auto d = Decode(canonical, sizeof(canonical));
    SX_REQUIRE(d && d->kind == Kind::ClzeroLoop && d->length == 12u && d->reg == 2u);

    // 3B form, counter in reg: cmp rax, r8.
    const uint8_t cmp_rax_r8[] = {0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40,
                                  0x49, 0x3B, 0xC0, 0x72, 0xF4};
    d = Decode(cmp_rax_r8, sizeof(cmp_rax_r8));
    SX_REQUIRE(d && d->kind == Kind::ClzeroLoop && d->length == 12u && d->reg == 8u);

    // 39 form with REX.R: cmp r15, rax.
    const uint8_t cmp_r15_rax[] = {0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40,
                                   0x4C, 0x39, 0xF8, 0x72, 0xF4};
    d = Decode(cmp_r15_rax, sizeof(cmp_r15_rax));
    SX_REQUIRE(d && d->kind == Kind::ClzeroLoop && d->length == 12u && d->reg == 15u);

    // Segment prefix before the CLZERO: the back-edge displacement grows with
    // it and the detector must follow.
    const uint8_t prefixed[] = {0x2E, 0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40,
                                0x49, 0x3B, 0xC0, 0x72, 0xF3};
    d = Decode(prefixed, sizeof(prefixed));
    SX_REQUIRE(d && d->kind == Kind::ClzeroLoop && d->length == 13u && d->reg == 8u);

    // Refusals: the reversed 39 form reads `jb` backwards, a `jbe` could zero
    // past the end register, and a back-edge that does not land on the CLZERO
    // is not this loop. All fall back to the plain one-line CLZERO.
    const uint8_t reversed[] = {0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40,
                                0x49, 0x39, 0xC0, 0x72, 0xF4};
    d = Decode(reversed, sizeof(reversed));
    SX_REQUIRE(d && d->kind == Kind::Clzero && d->length == 3u);

    const uint8_t jbe[] = {0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40,
                           0x48, 0x39, 0xD0, 0x76, 0xF4};
    d = Decode(jbe, sizeof(jbe));
    SX_REQUIRE(d && d->kind == Kind::Clzero && d->length == 3u);

    const uint8_t wrong_edge[] = {0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40,
                                  0x48, 0x39, 0xD0, 0x72, 0xF0};
    d = Decode(wrong_edge, sizeof(wrong_edge));
    SX_REQUIRE(d && d->kind == Kind::Clzero && d->length == 3u);
}

#if defined(_WIN32)

// CLZERO is CPUID Fn8000_0008_EBX[0]. A host that has it executes the loops
// natively and the VEH never fires, so the fault-count assertions hold only
// where the emulation is actually needed.
bool HostHasClzero() {
    int regs[4] = {};
    __cpuid(regs, static_cast<int>(0x80000000u));
    if (static_cast<unsigned>(regs[0]) < 0x80000008u) return false;
    __cpuid(regs, static_cast<int>(0x80000008u));
    return (regs[1] & 1u) != 0;
}

// The compare of the loop, between the counter RAX and the end register:
//   form 0: `39 /r`, counter in r/m          (cmp <end>, rax)
//   form 1: `3B /r`, counter in reg          (cmp rax, <end>)
//   form 2: `39 /r` with the counter in reg  (the `jb` reads it backwards, so
//           the detector must refuse it and the loop falls back per line).
void AppendCompare(std::vector<uint8_t>* bytes, int form, uint8_t end_reg) {
    const uint8_t r = static_cast<uint8_t>(end_reg & 7u);
    const bool high = end_reg >= 8u;
    if (form == 0) {
        bytes->push_back(static_cast<uint8_t>(high ? 0x4Cu : 0x48u));  // REX.WR
        bytes->push_back(0x39u);
        bytes->push_back(static_cast<uint8_t>(0xC0u | (r << 3)));
    } else if (form == 1) {
        bytes->push_back(static_cast<uint8_t>(high ? 0x49u : 0x48u));  // REX.WB
        bytes->push_back(0x3Bu);
        bytes->push_back(static_cast<uint8_t>(0xC0u | r));
    } else {
        bytes->push_back(static_cast<uint8_t>(high ? 0x49u : 0x48u));  // REX.WB
        bytes->push_back(0x39u);
        bytes->push_back(static_cast<uint8_t>(0xC0u | r));
    }
}

// Builds `push <end>; movabs rax, start; movabs <end>, end; [2E] clzero;
// add rax, 0x40; cmp ...; <jump> <clzero>; pop <end>; ret`. The end register
// is pushed and popped because r8-r15 are non-volatile: the generated loop
// runs as a called function and must hand the caller's registers back whole,
// on both the native path and the VEH batch exit (which lands after the
// jump, on the pop). The jump displacement points back at the CLZERO
// instruction including its prefix, so a detected loop's emulated span is
// exactly this loop's own. Returns the offset of the CLZERO inside `bytes`.
size_t BuildLoop(std::vector<uint8_t>* bytes, uintptr_t start, uintptr_t end,
                 uint8_t end_reg, int compare_form, uint8_t jump_opcode, bool prefix) {
    auto movabs = [&](uint8_t reg, uintptr_t value) {
        bytes->push_back(static_cast<uint8_t>(reg >= 8u ? 0x49u : 0x48u));
        bytes->push_back(static_cast<uint8_t>(0xB8u + (reg & 7u)));
        for (int i = 0; i < 8; ++i) {
            bytes->push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFFu));
        }
    };
    if (end_reg >= 8u) {
        bytes->push_back(0x41u);  // REX.B
    }
    bytes->push_back(static_cast<uint8_t>(0x50u + (end_reg & 7u)));  // push <end>
    movabs(0, start);
    movabs(end_reg, end);
    if (prefix) bytes->push_back(0x2Eu);
    const size_t clzero_offset = bytes->size();
    const uint8_t clzero[] = {0x0Fu, 0x01u, 0xFCu};
    bytes->insert(bytes->end(), clzero, clzero + 3);
    const uint8_t add[] = {0x48u, 0x83u, 0xC0u, 0x40u};  // add rax, 0x40
    bytes->insert(bytes->end(), add, add + 4);
    AppendCompare(bytes, compare_form, end_reg);
    const size_t after_jump = bytes->size() + 2;
    const int8_t rel8 =
        static_cast<int8_t>(static_cast<int>(clzero_offset) - static_cast<int>(after_jump));
    bytes->push_back(jump_opcode);
    bytes->push_back(static_cast<uint8_t>(rel8));
    if (end_reg >= 8u) {
        bytes->push_back(0x41u);  // REX.B
    }
    bytes->push_back(static_cast<uint8_t>(0x58u + (end_reg & 7u)));  // pop <end>
    bytes->push_back(0xC3u);  // ret
    return clzero_offset;
}

// Runs a generated program. Returns true when it raised - the unwritable
// boundary cases end in an exception on purpose: the emulator hands the fault
// back once the writable span is exhausted, exactly as the console's own
// CLZERO would, and a host with native CLZERO takes the same access violation.
bool CallRaises(const uint8_t* entry) {
    using Fn = void (*)();
    __try {
        reinterpret_cast<Fn>(const_cast<uint8_t*>(entry))();
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

// Executable memory for the generated loops. One RWX region holds the code
// and the span the loops zero, so a single VirtualQuery answer covers the
// whole fault path - the layout the permission cache was built for.
struct LoopArena {
    uint8_t* base = nullptr;
    size_t size = 0;
    size_t cursor = 0;

    explicit LoopArena(size_t bytes) : size(bytes) {
        base = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    }
    ~LoopArena() {
        if (base) VirtualFree(base, 0, MEM_RELEASE);
    }

    // Writes the program so its CLZERO instruction lands at `clzero_alignment`
    // modulo 16: 0 leaves the 5-byte self patch room, 12 makes the patch
    // impossible so the batch emulation has to answer instead. Returns the
    // program's entry (its first push), not the CLZERO itself.
    uint8_t* Place(const std::vector<uint8_t>& bytes, size_t clzero_offset,
                   unsigned clzero_alignment) {
        const unsigned misalign =
            static_cast<unsigned>((cursor + clzero_offset - clzero_alignment) & 15u);
        const unsigned pad = (16u - misalign) & 15u;
        cursor += pad;
        uint8_t* at = base + cursor;
        std::memcpy(at, bytes.data(), bytes.size());
        FlushInstructionCache(GetCurrentProcess(), at, bytes.size());
        cursor += bytes.size();
        return at;
    }
};

// Every byte of [data, data + span) zero. The byte just past the span is
// checked by the caller, where reading it is allowed.
void CheckExactRange(const uint8_t* data, size_t span, const char* label) {
    for (size_t i = 0; i < span; ++i) {
        if (data[i] != 0u) {
            std::fprintf(stderr, "[test_f75_clzero_batch] %s: byte %zu (0x%zx) is %02X\n",
                         label, i, i, data[i]);
            SX_REQUIRE(false);
        }
    }
}

#endif  // _WIN32
}  // namespace

int main() {
    TestBatchLimitClamps();
    TestDecoder();

#if !defined(_WIN32)
    std::printf("[test_f75_clzero_batch] PASSED (decode-only on this platform)\n");
    return 0;
#else
    const bool host_clzero = HostHasClzero();
    SX_REQUIRE(InstallVectoredHandler());

    const size_t kSpan = 2u * 1024u * 1024u;  // a multi-megabyte CLZERO loop
    const size_t kLines = kSpan / 64u;

    // The batched loops over one shared span, placed so the 5-byte self patch
    // cannot take the site (CLZERO at 12 mod 16) and the exception itself does
    // the batched zeroing: the canonical compare, the mirrored `3B` compare,
    // the reversed-REX form and the prefixed loop must all behave identically.
    LoopArena arena(4u * 1024u * 1024u);
    SX_REQUIRE(arena.base != nullptr);
    uint8_t* const data = arena.base + 0x1000;
    const uintptr_t data_start = reinterpret_cast<uintptr_t>(data);
    SX_REQUIRE((data_start & 63u) == 0u);

    // The control loop: a look-alike the detector refuses (`jne` back-edge on
    // the canonical compare, a shape real code emits for exact multiples), so
    // it must fall back to one exception per 64-byte line - the pre-F75
    // behaviour this stage removes.
    std::vector<uint8_t> control_bytes;
    const size_t control_clzero =
        BuildLoop(&control_bytes, data_start, data_start + kSpan, 2u, 0, 0x75, false);
    uint8_t* const control_entry = arena.Place(control_bytes, control_clzero, 12);

    uint64_t emulated_before = EmulatedInstructionCount();
    std::memset(data, 0xA7, kSpan);
    data[kSpan] = 0xA7u;
    SX_REQUIRE(!CallRaises(control_entry));
    CheckExactRange(data, kSpan, "control");
    SX_REQUIRE(data[kSpan] == 0xA7u);  // nothing past the span
    const uint64_t control_faults = EmulatedInstructionCount() - emulated_before;
    SX_REQUIRE(host_clzero ? control_faults == 0u : control_faults == kLines);

    struct Case {
        uint8_t end_reg;
        int form;
        bool prefix;
        const char* name;
    };
    const Case cases[] = {{2u, 0, false, "cmp-r/m"}, {8u, 1, false, "cmp-rax-rm-3b"},
                          {15u, 0, false, "cmp-r15-rexr"}, {8u, 1, true, "prefixed"}};
    uint64_t batched_faults_total = 0;
    for (const Case& c : cases) {
        std::vector<uint8_t> bytes;
        const size_t clzero_at =
            BuildLoop(&bytes, data_start, data_start + kSpan, c.end_reg, c.form, 0x72, c.prefix);
        uint8_t* const entry = arena.Place(bytes, clzero_at, 12);
        emulated_before = EmulatedInstructionCount();
        std::memset(data, 0xA7, kSpan);
        data[kSpan] = 0xA7u;
        SX_REQUIRE(!CallRaises(entry));
        CheckExactRange(data, kSpan, c.name);
        SX_REQUIRE(data[kSpan] == 0xA7u);
        const uint64_t faults = EmulatedInstructionCount() - emulated_before;
        // The whole 2 MiB span fits under the default 2 MiB batch limit: one
        // exception, not 32768. A native host needs no exception at all.
        SX_REQUIRE(host_clzero ? faults == 0u : faults == 1u);
        batched_faults_total += faults;
    }

    // The configurable cap: 4096 bytes per exception turns the same 2 MiB span
    // into exactly 512 exceptions, each still byte-exact.
    SetClzeroBatchLimit(4096u);
    {
        std::vector<uint8_t> bytes;
        const size_t clzero_at =
            BuildLoop(&bytes, data_start, data_start + kSpan, 2u, 0, 0x72, false);
        uint8_t* const entry = arena.Place(bytes, clzero_at, 12);
        emulated_before = EmulatedInstructionCount();
        std::memset(data, 0xA7, kSpan);
        data[kSpan] = 0xA7u;
        SX_REQUIRE(!CallRaises(entry));
        CheckExactRange(data, kSpan, "cap-4096");
        SX_REQUIRE(data[kSpan] == 0xA7u);
        if (!host_clzero) {
            SX_REQUIRE(EmulatedInstructionCount() - emulated_before == kSpan / 4096u);
        }
    }
    SetClzeroBatchLimit(2u * 1024u * 1024u);

    // The self-patching path: with the CLZERO at 0 mod 16 the 5-byte patch
    // takes the site, the first exception installs the stub and the second run
    // of the same loop needs no exception at all.
    {
        uint8_t* const scratch = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        SX_REQUIRE(scratch != nullptr);
        std::vector<uint8_t> bytes;
        const size_t clzero_at = BuildLoop(&bytes, reinterpret_cast<uintptr_t>(scratch),
                                           reinterpret_cast<uintptr_t>(scratch) + 256u, 2u, 0,
                                           0x72, false);
        uint8_t* const entry = arena.Place(bytes, clzero_at, 0);
        const uint64_t patched_before = PatchedSiteCount();
        emulated_before = EmulatedInstructionCount();
        std::memset(scratch, 0x5C, 512);
        scratch[512] = 0x5Cu;
        SX_REQUIRE(!CallRaises(entry));
        CheckExactRange(scratch, 256, "patch-first");
        SX_REQUIRE(scratch[256] == 0x5Cu);
        SX_REQUIRE(scratch[256] == 0x5Cu);
        if (!host_clzero) {
            SX_REQUIRE(EmulatedInstructionCount() - emulated_before == 1u);
            SX_REQUIRE(PatchedSiteCount() - patched_before == 1u);
            std::memset(scratch + 256, 0x5C, 256);
            scratch[512] = 0x5Cu;
            SX_REQUIRE(!CallRaises(entry));
            // The stub re-runs the same loop, whose span is [scratch,
            // scratch+256): it must re-zero that span exactly and leave the
            // bytes past the end register untouched.
            CheckExactRange(scratch, 256, "patch-second");
            SX_REQUIRE(scratch[256] == 0x5Cu);
            SX_REQUIRE(scratch[512] == 0x5Cu);
            // The patched stub runs the loop natively: no further exceptions.
            SX_REQUIRE(EmulatedInstructionCount() - emulated_before == 1u);
        }
        VirtualFree(scratch, 0, MEM_RELEASE);
    }

    // Boundary clamping: the span runs one line into a page that is reserved
    // but never committed, inside a 64 KiB reservation nothing else can
    // occupy. Whatever backs the loop - the batched emulation or the native
    // CLZERO - the zeroed range stops at the writable boundary and the fault
    // hands back.
    {
        uint8_t* const page = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 64u * 1024u, MEM_RESERVE, PAGE_NOACCESS));
        SX_REQUIRE(page != nullptr);
        SX_REQUIRE(VirtualAlloc(page, 4096, MEM_COMMIT, PAGE_READWRITE) != nullptr);
        std::vector<uint8_t> bytes;
        const size_t clzero_at = BuildLoop(&bytes, reinterpret_cast<uintptr_t>(page),
                                           reinterpret_cast<uintptr_t>(page) + 8192u, 2u, 0,
                                           0x72, false);
        uint8_t* const entry = arena.Place(bytes, clzero_at, 12);
        std::memset(page, 0xA7, 4096);
        SX_REQUIRE(CallRaises(entry));
        CheckExactRange(page, 4096, "clamp");  // the byte past 4096 is not readable here
        VirtualFree(page, 0, MEM_RELEASE);
    }

    // The permission cache: on the emulation path a per-line loop asks for the
    // same regions' permissions once per fault; the thread-local cache must
    // answer those repeats without a VirtualQuery each.
    if (!host_clzero) {
        const uint64_t hits_before = PermissionCacheHits();
        const uint64_t misses_before = PermissionCacheMisses();
        SX_REQUIRE(hits_before >= 3u * kLines);  // the control loop above
        SX_REQUIRE(misses_before <= 16u);        // a handful of regions, not one per line
        std::printf("[test_f75_clzero_batch] cache hits=%llu misses=%llu\n",
                    static_cast<unsigned long long>(hits_before),
                    static_cast<unsigned long long>(misses_before));
    }

    // The invalidation: a protection change through the HLE VirtualProtect
    // hook must make the cached "writable" answer die with the protection.
    // The region here is one RWX allocation; after the hook turns the span
    // read-only, a stale cached answer would send the batch's memset into a
    // read-only page and take the process down, while a correct cache hands
    // the fault back the way the console's own CLZERO would.
    {
        std::vector<uint8_t> bytes;
        const size_t clzero_at =
            BuildLoop(&bytes, data_start, data_start + kSpan, 2u, 0, 0x72, false);
        uint8_t* const entry = arena.Place(bytes, clzero_at, 12);
        SX_REQUIRE(!CallRaises(entry));  // warms the cache and zeroes the span
        DWORD old_protect = 0;
        SX_REQUIRE(HleVirtualProtect(data, kSpan, PAGE_READONLY, &old_protect));
        const uint64_t misses_before = PermissionCacheMisses();
        SX_REQUIRE(CallRaises(entry));
        if (!host_clzero) {
            SX_REQUIRE(PermissionCacheMisses() > misses_before);  // cache was dropped
        }
        SX_REQUIRE(HleVirtualProtect(data, kSpan, PAGE_EXECUTE_READWRITE, &old_protect));
        std::memset(data, 0xA7, kSpan);
        data[kSpan] = 0xA7u;
        SX_REQUIRE(!CallRaises(entry));
        CheckExactRange(data, kSpan, "after-restore");
        SX_REQUIRE(data[kSpan] == 0xA7u);
    }

    RemoveVectoredHandler();
    std::printf("[test_f75_clzero_batch] host_clzero=%d control_2mib_faults=%llu "
                "batched_2mib_faults=%llu\n",
                host_clzero ? 1 : 0, static_cast<unsigned long long>(control_faults),
                static_cast<unsigned long long>(batched_faults_total));
    std::printf("[test_f75_clzero_batch] PASSED\n");
    return 0;
#endif
}
