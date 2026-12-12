// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The CLWB -> CLFLUSH patch and the faulting-flush skip in the Zen 2 VEH
// (F72, issue #218).
//
// What has to hold:
//   * the pure decoder recognizes CLWB (`66 0F AE /6`), CLFLUSH
//     (`0F AE /7`) and CLFLUSHOPT (`66 0F AE /7`) with memory operands, and
//     refuses the register forms (SFENCE and friends);
//   * the in-place patch turns CLWB into CLFLUSH without changing the
//     instruction length or the memory operand: `66` becomes `3E` and the
//     ModRM register field moves from /6 to /7;
//   * a patched site decodes back as CLFLUSH, so the VEH's access-violation
//     path still recognizes it;
//   * a real CLFLUSH against memory that is not there (a console GPU
//     address this process never mapped) is stepped over by the VEH: Rip
//     advances past the instruction and the run continues.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <immintrin.h>

#include <cstdio>
#include <cstdint>

#include "blackwall/loader/console_insn.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "[f72-flush] FAILED: %s at %s:%d\n",        \
                         #cond, __FILE__, __LINE__);                         \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

bool BytesEqual(const uint8_t* a, const uint8_t* b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) {
            std::fprintf(stderr, "[f72-flush] byte %zu: %02x != %02x\n", i, a[i], b[i]);
            return false;
        }
    }
    return true;
}

}  // namespace

int main() {
    using blackwall::console_insn::ClwbToClflushPatch;
    using blackwall::console_insn::Decode;
    using blackwall::console_insn::FlushSkipCount;
    using blackwall::console_insn::HostHasClwb;
    using blackwall::console_insn::Kind;

    // CLWB, base register form: 66 0F AE 30 (clwb [rax]).
    {
        const uint8_t clwb[] = {0x66, 0x0F, 0xAE, 0x30};
        const auto d = Decode(clwb, sizeof(clwb));
        CHECK(d.has_value() && d->kind == Kind::Clwb && d->length == 4);
        CHECK(d.has_value() && d->prefix_offset == 0 && d->modrm_offset == 3);
        const auto patch = ClwbToClflushPatch(clwb, sizeof(clwb));
        CHECK(patch.has_value());
        if (patch.has_value()) {
            const uint8_t expected[] = {0x3E, 0x0F, 0xAE, 0x38};
            CHECK(BytesEqual(patch->data(), expected, 4));
            const auto back = Decode(patch->data(), 4);
            CHECK(back.has_value() && back->kind == Kind::Clflush && back->length == 4);
        }
    }

    // CLWB, base + disp8: 66 0F AE 70 08 (clwb [rax+8], ModRM 0x70 is
    // mod=1, /6, rm=0). The operand is preserved and only the opcode bits
    // move.
    {
        const uint8_t clwb[] = {0x66, 0x0F, 0xAE, 0x70, 0x08};
        const auto patch = ClwbToClflushPatch(clwb, sizeof(clwb));
        CHECK(patch.has_value());
        if (patch.has_value()) {
            const uint8_t expected[] = {0x3E, 0x0F, 0xAE, 0x78, 0x08};
            CHECK(BytesEqual(patch->data(), expected, 5));
            const auto back = Decode(patch->data(), 5);
            CHECK(back.has_value() && back->kind == Kind::Clflush && back->length == 5);
        }
    }

    // CLWB with a REX prefix: 66 41 0F AE 30 (clwb [r8w]). Prefix offset
    // points at the 66, the REX stays.
    {
        const uint8_t clwb[] = {0x66, 0x41, 0x0F, 0xAE, 0x30};
        const auto d = Decode(clwb, sizeof(clwb));
        CHECK(d.has_value() && d->kind == Kind::Clwb && d->length == 5);
        const auto patch = ClwbToClflushPatch(clwb, sizeof(clwb));
        CHECK(patch.has_value());
        if (patch.has_value()) {
            const uint8_t expected[] = {0x3E, 0x41, 0x0F, 0xAE, 0x38};
            CHECK(BytesEqual(patch->data(), expected, 5));
        }
    }

    // Plain CLFLUSH and CLFLUSHOPT decode as flushes; SFENCE (the register
    // form of /7) does not.
    {
        const uint8_t clflush[] = {0x0F, 0xAE, 0x38};
        const auto d = Decode(clflush, sizeof(clflush));
        CHECK(d.has_value() && d->kind == Kind::Clflush && d->length == 3);
        const uint8_t clflushopt[] = {0x66, 0x0F, 0xAE, 0x38};
        const auto dopt = Decode(clflushopt, sizeof(clflushopt));
        CHECK(dopt.has_value() && dopt->kind == Kind::Clflush && dopt->length == 4);
        const uint8_t sfence[] = {0x0F, 0xAE, 0xF8};
        const auto sf = Decode(sfence, sizeof(sfence));
        CHECK(!sf.has_value() || sf->kind != Kind::Clflush);
    }

    // A CLFLUSHOPT is left alone by the patch: only CLWB patches.
    {
        const uint8_t clflushopt[] = {0x66, 0x0F, 0xAE, 0x38};
        CHECK(!ClwbToClflushPatch(clflushopt, sizeof(clflushopt)).has_value());
    }

    // A host without CLWB is exactly what the patch exists for; a host with
    // it never needs the patch. Either way the probe must answer.
    std::printf("[f72-flush] host clwb: %s\n", HostHasClwb() ? "yes" : "no");

    // The VEH's flush skip, against real memory that is not there: a page
    // reserved but never committed, the shape of an unmapped console GPU
    // address. The instruction must not kill the process; the counter must
    // move.
    CHECK(blackwall::console_insn::InstallVectoredHandler());
    {
        void* reserve = VirtualAlloc(nullptr, 4096, MEM_RESERVE, PAGE_NOACCESS);
        CHECK(reserve != nullptr);
        MEMORY_BASIC_INFORMATION mbi{};
        VirtualQuery(reserve, &mbi, sizeof(mbi));
        CHECK(mbi.State == MEM_RESERVE);

        const uint64_t before = FlushSkipCount();
        _mm_clflush(reserve);  // AV: the VEH steps over it.
        CHECK(FlushSkipCount() == before + 1);

        // The same flush against memory that does exist must not be
        // swallowed: a committed page flushes normally (and the counter
        // stays where it was).
        void* committed = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE,
                                       PAGE_READWRITE);
        CHECK(committed != nullptr);
        const uint64_t mid = FlushSkipCount();
        _mm_clflush(committed);
        CHECK(FlushSkipCount() == mid);

        VirtualFree(reserve, 0, MEM_RELEASE);
        VirtualFree(committed, 0, MEM_RELEASE);
    }
    blackwall::console_insn::RemoveVectoredHandler();

    if (g_failures != 0) {
        std::fprintf(stderr, "[f72-flush] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[f72-flush] all checks passed\n");
    return 0;
}
