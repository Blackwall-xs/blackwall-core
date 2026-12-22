// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Control-flow structuring (Stage B3): the dominator, the natural loops and the
// nesting the lifter emits from, the refusal a graph it cannot follow earns, and
// the DXIL module a nested loop and a nested divergent region lower to.

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_lifted_dump.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/rdna2_wave.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#define SX_CHECK(cond)                                                     \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::cerr << "[test_rdna2_cfg] FAILED: " #cond " at line "     \
                      << __LINE__ << "\n";                                 \
            return 1;                                                      \
        }                                                                  \
    } while (0)

namespace {

// GFX10 encodings the programs below are written in.
constexpr uint32_t kSoppEndpgm = 0x001;
constexpr uint32_t kSoppBranch = 0x002;
constexpr uint32_t kSoppCbranchScc0 = 0x004;
constexpr uint32_t kSoppCbranchScc1 = 0x005;
constexpr uint32_t kSoppCbranchVccz = 0x006;
constexpr uint32_t kSoppCbranchExecz = 0x008;
constexpr uint32_t kSoppCbranchExecnz = 0x009;
constexpr uint32_t kSoppBarrier = 0x00A;
constexpr uint32_t kSoppTrap = 0x012;
constexpr uint32_t kSop1MovB32 = 0x003;
constexpr uint32_t kSop1AndSaveexecB32 = 0x03C;
constexpr uint32_t kSop1GetpcB64 = 0x01F;
constexpr uint32_t kSop1SetpcB64 = 0x020;
constexpr uint32_t kSop1SwappcB64 = 0x021;
constexpr uint32_t kSop1RfeB64 = 0x022;
constexpr uint32_t kSopcCmpEqU32 = 0x006;
constexpr uint32_t kSopcCmpGtU32 = 0x008;
constexpr uint32_t kSopcCmpGeU32 = 0x009;
constexpr uint32_t kSopcCmpLtU32 = 0x00A;
constexpr uint32_t kSopcCmpLgU64 = 0x013;
constexpr uint32_t kSop2AddU32 = 0x000;
constexpr uint32_t kSop2AddI32 = 0x002;
constexpr uint32_t kSop2AddcU32 = 0x004;
constexpr uint32_t kSop2SubbU32 = 0x005;
constexpr uint32_t kSop2CselectB32 = 0x00A;
constexpr uint32_t kSop2CselectB64 = 0x00B;
constexpr uint32_t kSop2AndB32 = 0x00E;
constexpr uint32_t kSop2OrB64 = 0x011;
constexpr uint32_t kSop2Andn2B32 = 0x014;
constexpr uint32_t kSop2Andn2B64 = 0x015;
constexpr uint32_t kSopkAddI32 = 0x00F;
constexpr uint32_t kSopkCmpkGtI32 = 0x005;
constexpr uint32_t kVop1MovB32 = 0x001;
constexpr uint32_t kVop2AddF32 = 0x003;
// An inline constant: 128 + n is the integer n, so 128 is zero and 193 is -1.
constexpr uint32_t Inline(uint32_t n) { return 128u + n; }

/// A small assembler for the instructions these programs are made of.
struct Asm {
    std::vector<uint8_t> code;

    size_t pc() const { return code.size(); }

    void word(uint32_t w) {
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
    }

    void sop1(uint32_t op, uint32_t sdst, uint32_t ssrc0) {
        word((0x17Du << 23) | (sdst << 16) | (op << 8) | ssrc0);
    }
    void sopc(uint32_t op, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x17Eu << 23) | (op << 16) | (ssrc1 << 8) | ssrc0);
    }
    /// `s_cmp_* ssrc0, <32-bit literal>`: a second source word carries the
    /// literal, named by the 0xFF source code in the high byte.
    void sopc_literal(uint32_t op, uint32_t ssrc0, uint32_t literal) {
        word((0x17Eu << 23) | (op << 16) | (0xFFu << 8) | ssrc0);
        word(literal);
    }
    void sop2(uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x2u << 30) | (op << 23) | (sdst << 16) | (ssrc1 << 8) | ssrc0);
    }
    /// `s_cmpk_* sdst/ssrc0, <imm16>` or `s_addk_i32 sdst, <imm16>`: the
    /// SOPK form, whose 16-bit immediate sits in the low half of the word.
    void sopk(uint32_t op, uint32_t sdst, uint32_t imm) {
        word((0b1011u << 28) | ((op & 0x1Fu) << 23) | ((sdst & 0x7Fu) << 16) |
             (imm & 0xFFFFu));
    }
    /// `s_add_u32 sdst, ssrc0, <32-bit literal>`: the second source word carries
    /// the literal, named by the 0xFF source code in the high byte.
    void sop2_literal(uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t literal) {
        word((0x2u << 30) | (op << 23) | (sdst << 16) | (0xFFu << 8) | ssrc0);
        word(literal);
    }
    void vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst << 17) | (op << 9) | src0);
    }
    void vop2(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t vsrc1) {
        word((op << 25) | (vdst << 17) | ((vsrc1 & 0xFFu) << 9) | (src0 & 0x1FFu));
    }
    /// VOP3 `v_readlane_b32 sD, vS, sN`: the lane a scalar is read from is the
    /// second source, and the destination is a scalar.
    void readlane(uint32_t sdst, uint32_t vsrc0, uint32_t ssrc1) {
        word((0x35u << 26) | (0x360u << 16) | (sdst & 0xFFu));
        word(((ssrc1 & 0xFFu) << 9) | (vsrc0 & 0x1FFu));
    }

    /// `s_call_b64 s[sdst:sdst+1], <label>`: a direct call whose two dwords are
    /// filled in once the callee's offset is known.
    struct CallSite {
        size_t at = 0;
        uint32_t sdst = 0;
    };
    CallSite call(uint32_t sdst) {
        CallSite site{pc(), sdst};
        word((0b1011u << 28) | (0x016u << 23) | (sdst << 16));
        return site;
    }
    void bind_call(const CallSite& site, size_t target) {
        // The decoder reads the call's offset against the instruction after it.
        const int64_t delta =
            (static_cast<int64_t>(target) - static_cast<int64_t>(site.at) - 4) / 4;
        const uint32_t w = (0b1011u << 28) | (0x016u << 23) | (site.sdst << 16) |
                           (static_cast<uint32_t>(delta) & 0xFFFFu);
        for (int i = 0; i < 4; ++i) {
            code[site.at + static_cast<size_t>(i)] =
                static_cast<uint8_t>((w >> (i * 8)) & 0xFFu);
        }
    }

    /// `exp <target>, <en bits>, off, off, <src>, vm, done`: an export of the
    /// components its `en` bits name, with the valid-mask bit set.
    void export_mask(uint32_t target, uint32_t en, uint32_t src, bool vm, bool done) {
        word((0x3Eu << 26) | (target << 4) | (vm ? (1u << 12) : 0u) |
             (done ? (1u << 11) : 0u) | (en & 0xFu));
        word(src << 24);
    }

    /// A SOPP instruction that carries an immediate rather than a target.
    void sopp_imm(uint32_t op, uint32_t simm) {
        word((0x17Fu << 23) | (op << 16) | (simm & 0xFFFFu));
    }
    /// The end of the program.
    void stop() { sopp_imm(kSoppEndpgm, 0u); }

    /// A branch or a jump, whose target is filled in once it is known.
    struct Branch {
        size_t at = 0;
        uint32_t op = 0;
    };
    Branch sopp(uint32_t op) {
        Branch branch{pc(), op};
        word(0);
        return branch;
    }
    void bind(const Branch& branch, size_t target) {
        const int64_t delta =
            (static_cast<int64_t>(target) - static_cast<int64_t>(branch.at) - 4) / 4;
        const uint32_t w = (0x17Fu << 23) | (branch.op << 16) |
                           (static_cast<uint32_t>(delta) & 0xFFFFu);
        for (int i = 0; i < 4; ++i) {
            code[branch.at + static_cast<size_t>(i)] =
                static_cast<uint8_t>((w >> (i * 8)) & 0xFFu);
        }
    }

    /// `exp mrt0, src0, src1, off, off done vm`, which every program below ends
    /// its work with so that the value it computed is not dead.
    void export_mrt0(uint32_t src0, uint32_t src1) {
        word((0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x3u);
        word((src1 << 8) | src0);
    }
};

blackwall::rdna2::NativeProgram PixelProgram(const std::vector<uint8_t>& code) {
    blackwall::rdna2::NativeProgram program{};
    program.stage = blackwall::rdna2::HwStage::Ps;
    program.threads = {1u, 1u, 1u};
    program.wave64 = false;
    program.vgprs = 16;
    program.sgprs = 32;
    program.code = code;
    return program;
}

/// The same shape as `PixelProgram`, for the stage whose signature carries no
/// outputs at all: a compute program's abort arm leaves before nothing, which is
/// a different signature shape from a pixel program's `Ret` in front of its
/// export, so the guard's abort arm is validated in both.
blackwall::rdna2::NativeProgram ComputeProgram(const std::vector<uint8_t>& code) {
    blackwall::rdna2::NativeProgram program{};
    program.stage = blackwall::rdna2::HwStage::Cs;
    program.threads = {64u, 1u, 1u};
    program.wave64 = false;
    program.vgprs = 16;
    program.sgprs = 32;
    program.code = code;
    return program;
}

/// A hull program: its module holds two function bodies, the entry and the
/// patch constant function the entry names (stage F46).  The loop-shape
/// normalizer runs per body, so this is the shape that catches a pass merging
/// one body's return block into the other's (issue #527 finding 2).
blackwall::rdna2::NativeProgram HullProgram(const std::vector<uint8_t>& code) {
    blackwall::rdna2::NativeProgram program{};
    program.stage = blackwall::rdna2::HwStage::Hs;
    program.threads = {1u, 1u, 1u};
    program.wave64 = false;
    program.vgprs = 16;
    program.sgprs = 32;
    program.code = code;
    return program;
}

/// A compute program whose wave is the full 64 lanes, for a mask shape that
/// keeps both EXEC dwords.
blackwall::rdna2::NativeProgram Wave64ComputeProgram(const std::vector<uint8_t>& code) {
    blackwall::rdna2::NativeProgram program = ComputeProgram(code);
    program.wave64 = true;
    program.threads = {64u, 1u, 1u};
    return program;
}

/// A counted loop whose exit compare is read through a lane mask: the immediate
/// compare selects an all-ones or zero 32-bit mask, the mask clears EXEC, and
/// the back-edge branch leaves when EXEC is empty.  The header is its own
/// latch.
///
///   s0 = 0
/// header:
///   s0 += 1                    ; s_addk_i32
///   scc = (s0 > 9)             ; s_cmpk_gt_i32
///   s2 = scc ? -1 : 0          ; s_cselect_b32
///   exec_lo &= ~s2             ; s_andn2_b32
///   if (exec_lo != 0) goto header   ; s_cbranch_execnz
///   v0 = s0; exp mrt0, v0, v0; endpgm
std::vector<uint8_t> LaneMaskCountedLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));
    const size_t header = a.pc();
    a.sopk(kSopkAddI32, 0u, 1u);
    a.sopk(kSopkCmpkGtI32, 0u, 9u);
    a.sop2(kSop2CselectB32, 2u, 193u, 128u);   // s2 = scc ? -1 : 0
    a.sop2(kSop2Andn2B32, 126u, 252u, 2u);     // exec_lo &= ~s2
    const Asm::Branch repeat = a.sopp(kSoppCbranchExecnz);
    a.vop1(kVop1MovB32, 0u, 0u);               // v0 = s0
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

/// The same lane-mask exit where the mask is built arithmetically from the
/// compare result: `s_subb_u32 s2, 0, 0` is -1 when SCC is set and 0 when it is
/// clear, and the borrow it leaves in SCC is the same SCC value.
///
///   s0 = 0
/// header:
///   s0 += 1
///   scc = (s0 > 3)             ; s_cmpk_gt_i32
///   s2 = 0 - 0 - scc           ; s_subb_u32 s2, 0, 0
///   exec_lo &= ~s2
///   if (exec_lo != 0) goto header
///   v0 = s0; exp mrt0, v0, v0; endpgm
std::vector<uint8_t> LaneMaskArithmeticLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));
    const size_t header = a.pc();
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));
    a.sopk(kSopkCmpkGtI32, 0u, 3u);
    a.sop2(kSop2SubbU32, 2u, 128u, 128u);      // s2 = 0 - 0 - scc
    a.sop2(kSop2Andn2B32, 126u, 252u, 2u);     // exec_lo &= ~s2
    const Asm::Branch repeat = a.sopp(kSoppCbranchExecnz);
    a.vop1(kVop1MovB32, 0u, 0u);
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

/// The lane-mask shape on a 64-lane wave: the mask is a pair, combined with
/// another mask by `s_or_b64` and applied to both EXEC dwords by
/// `s_andn2_b64`; the loop leaves on `s_cbranch_execnz`.
///
///   s0 = 0
/// header:
///   s0 += 1                    ; s_addk_i32
///   scc = (s0 > 9999)          ; s_cmpk_gt_i32
///   s[14:15] = scc ? -1 : 0    ; s_cselect_b64
///   s[14:15] |= s[12:13]       ; s_or_b64
///   exec &= ~s[14:15]          ; s_andn2_b64
///   if (exec != 0) goto header
///   endpgm
std::vector<uint8_t> LaneMaskWave64CountedLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));
    const size_t header = a.pc();
    a.sopk(kSopkAddI32, 0u, 1u);
    a.sopk(kSopkCmpkGtI32, 0u, 9999u);
    a.sop2(kSop2CselectB64, 14u, 193u, 128u);  // s[14:15] = scc ? -1 : 0
    a.sop2(kSop2OrB64, 14u, 14u, 12u);         // s[14:15] |= s[12:13]
    a.sop2(kSop2Andn2B64, 126u, 252u, 14u);    // exec &= ~s[14:15]
    const Asm::Branch repeat = a.sopp(kSoppCbranchExecnz);
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

/// The same lane-mask exit with the mask built by an add-carry spelling:
/// `s_addc_u32 s2, 0, -1` is 0 when SCC is set and -1 when it is clear, so the
/// loop leaves on the compare's false outcome.
///
///   s0 = 0
/// header:
///   s0 += 1
///   scc = (s0 < 8)            ; s_cmp_lt_u32 with a literal bound
///   s2 = 0 + -1 + scc         ; s_addc_u32 s2, 0, -1
///   exec_lo &= ~s2
///   if (exec_lo != 0) goto header
///   v0 = s0; exp mrt0, v0, v0; endpgm
std::vector<uint8_t> LaneMaskAddcLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));
    const size_t header = a.pc();
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));
    a.sopc_literal(kSopcCmpLtU32, 0u, 8u);
    a.sop2(kSop2AddcU32, 2u, 128u, 193u);      // s2 = 0 + -1 + scc
    a.sop2(kSop2Andn2B32, 126u, 252u, 2u);     // exec_lo &= ~s2
    const Asm::Branch repeat = a.sopp(kSoppCbranchExecnz);
    a.vop1(kVop1MovB32, 0u, 0u);
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

/// A lane-mask loop whose mask is built from a different compare than the
/// counted counter's: the counter compare is literal-counted, yet the exit
/// mask does not depend on it, so the loop must keep its guard.
///
///   s0 = 0
/// header:
///   s0 += 1
///   scc = (s0 < 8)
///   scc = (s1 == 0)          ; another compare, s1 is an input
///   s2 = scc ? -1 : 0
///   exec_lo &= ~s2
///   if (exec_lo != 0) goto header
///   v0 = s0; exp mrt0, v0, v0; endpgm
std::vector<uint8_t> LaneMaskUnrelatedLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));
    const size_t header = a.pc();
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));
    a.sopc_literal(kSopcCmpLtU32, 0u, 8u);
    a.sopc(kSopcCmpEqU32, 1u, Inline(0));       // scc = s1 == 0
    a.sop2(kSop2CselectB32, 2u, 193u, 128u);
    a.sop2(kSop2Andn2B32, 126u, 252u, 2u);
    const Asm::Branch repeat = a.sopp(kSoppCbranchExecnz);
    a.vop1(kVop1MovB32, 0u, 0u);
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

/// The lane-mask shape with the compare bound read from a scalar input: nothing
/// proves the iteration count, so the loop must keep its stage-scaled guard.
///
///   s0 = 0
/// header:
///   s0 += 1
///   scc = (s0 > s1)            ; s1 is an input
///   s2 = scc ? -1 : 0
///   exec_lo &= ~s2
///   if (exec_lo != 0) goto header
///   v0 = s0; exp mrt0, v0, v0; endpgm
std::vector<uint8_t> LaneMaskNonCountedLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));
    const size_t header = a.pc();
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));
    a.sopc(kSopcCmpGtU32, 0u, 1u);             // scc = s0 > s1
    a.sop2(kSop2CselectB32, 2u, 193u, 128u);
    a.sop2(kSop2Andn2B32, 126u, 252u, 2u);
    const Asm::Branch repeat = a.sopp(kSoppCbranchExecnz);
    a.vop1(kVop1MovB32, 0u, 0u);
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

/// A compute loop whose body holds a group barrier and whose bound is a scalar
/// input, so the loop is guarded: the guard's increment and exit test must be
/// emitted ahead of the barrier.
///
///   s0 = 0
/// header:
///   scc = (s0 < s1); if (!scc) goto exit
/// body:
///   s_barrier
///   s0 += 1; goto header
/// exit: endpgm
std::vector<uint8_t> BarrierLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));
    const size_t header = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 1u);
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.sopp_imm(kSoppBarrier, 0u);
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// A compute loop whose single block is both header and latch and holds the
/// barrier before its back edge: the guard's bound still lands ahead of it.
///
///   s0 = 0
/// header:
///   s_barrier
///   s0 += 1
///   scc = (s0 < s1); if (scc) goto header
/// exit: endpgm
std::vector<uint8_t> BarrierSelfLatchLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));
    const size_t header = a.pc();
    a.sopp_imm(kSoppBarrier, 0u);
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));
    a.sopc(kSopcCmpLtU32, 0u, 1u);
    const Asm::Branch repeat = a.sopp(kSoppCbranchScc1);
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

/// A loop with a side-entered join tail: the branch in `body` has two arms that
/// meet at `join`, and `side` enters the same join without passing `body`; the
/// loop's own latch follows the join.
///
///   s0 = 0; s1 = 4
/// header: scc = s0 < s1; if (!scc) goto exit
///   scc = s0 < 2; if (scc) goto body ; else goto side
/// side:  s7 = s0; goto join
/// body:  scc = s0 == 3; if (scc) goto arm_a ; else goto arm_b
/// arm_b: s6 = s0; goto join
/// arm_a: s5 = s0; goto join
/// join:  s8 = s0; goto latch
/// latch: s0 += 1; goto header
/// exit:  v0 = s0; exp mrt0, v0, v0; endpgm
std::vector<uint8_t> SideEnteredTailLoopCode(size_t* out_join_offset = nullptr) {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));
    a.sop1(kSop1MovB32, 1u, Inline(4));
    const size_t header = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 1u);
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.sopc(kSopcCmpLtU32, 0u, Inline(2));
    const Asm::Branch to_body = a.sopp(kSoppCbranchScc1);
    a.sop1(kSop1MovB32, 7u, 0u);
    const Asm::Branch side_to_join = a.sopp(kSoppBranch);
    const size_t body = a.pc();
    a.sopc(kSopcCmpEqU32, 0u, Inline(3));
    const Asm::Branch to_arm_a = a.sopp(kSoppCbranchScc1);
    a.sop1(kSop1MovB32, 6u, 0u);
    const Asm::Branch arm_b_to_join = a.sopp(kSoppBranch);
    const size_t arm_a = a.pc();
    a.sop1(kSop1MovB32, 5u, 0u);
    const Asm::Branch arm_a_to_join = a.sopp(kSoppBranch);
    const size_t join = a.pc();
    a.sop1(kSop1MovB32, 8u, 0u);
    const Asm::Branch join_to_latch = a.sopp(kSoppBranch);
    const size_t latch = a.pc();
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.vop1(kVop1MovB32, 0u, 0u);
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(to_body, body);
    a.bind(side_to_join, join);
    a.bind(to_arm_a, arm_a);
    a.bind(arm_b_to_join, join);
    a.bind(arm_a_to_join, join);
    a.bind(join_to_latch, latch);
    a.bind(repeat, header);
    if (out_join_offset != nullptr) *out_join_offset = join;
    return a.code;
}

bool Contains(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

/// A counting loop with a `continue` in it: the body skips the work on odd
/// counters and jumps straight to the latch.
///
///   s0 = 0; s1 = 8
/// header: scc = (s0 < s1); if (!scc) goto exit
///   s2 = s0 & 1; scc = (s2 == 0); if (scc) goto latch
///   v0 = s0
/// latch: s0 += 1; goto header
/// exit:  exp mrt0, v0
std::vector<uint8_t> ContinueLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));   // s0 = 0
    a.sop1(kSop1MovB32, 1u, Inline(8));   // s1 = 8
    const size_t header = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 1u);        // scc = s0 < s1
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.sop2(kSop2AndB32, 2u, 0u, Inline(1));  // s2 = s0 & 1
    a.sopc(kSopcCmpEqU32, 2u, Inline(0));    // scc = s2 == 0
    const Asm::Branch skip = a.sopp(kSoppCbranchScc1);
    a.vop1(kVop1MovB32, 0u, 0u);             // v0 = s0
    const size_t latch = a.pc();
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));  // s0 += 1
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 0u);                   // exp mrt0, v0, v0
    a.stop();
    a.bind(leave, exit);
    a.bind(skip, latch);
    a.bind(repeat, header);
    return a.code;
}

/// A loop whose own condition is a constant the lifter folds: the counter the
/// program compares is never advanced inside the loop, so `s0 < s1` holds on
/// every pass and the exit block behind it is unreachable.  The optimizer takes
/// the exit edge, and what is left of the loop is its body and a back edge -
/// `br label %self` - which `dxil.dll` refuses ("Loop must have break").
///
///   s0 = 0; s1 = 4
/// header: scc = (s0 < s1); if (!scc) goto exit
///   v0 = s1
///   goto header
/// exit:  exp mrt0, v0
std::vector<uint8_t> FoldedConditionLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));       // s0 = 0, never advanced
    a.sop1(kSop1MovB32, 1u, Inline(4));       // s1 = 4
    const size_t header = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 1u);            // scc = s0 < s1, always true
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, 1u);              // v0 = s1, a body DCE cannot drop
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 0u);                    // exp mrt0, v0, v0
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// Two loops one inside the other where only the inner one has a condition the
/// lifter folds: the inner counter is never advanced, so the inner loop loses
/// its own exit edge while the outer one keeps its own.
///
///   s0 = 0 (i); s2 = 4
/// outer: scc = (s0 < s2); if (!scc) goto done
///   s1 = 0 (j), never advanced
/// inner: scc = (s1 < 2); if (!scc) goto next
///   v0 = s1
///   goto inner
/// next:  s0 += 1; goto outer
/// done:  exp mrt0, v0
std::vector<uint8_t> FoldedInnerLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));       // s0 = 0
    a.sop1(kSop1MovB32, 2u, Inline(4));       // s2 = 4
    const size_t outer = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 2u);            // scc = s0 < s2
    const Asm::Branch leave_outer = a.sopp(kSoppCbranchScc0);
    a.sop1(kSop1MovB32, 1u, Inline(0));       // s1 = 0, never advanced
    const size_t inner = a.pc();
    a.sopc(kSopcCmpLtU32, 1u, Inline(2));     // scc = s1 < 2, always true
    const Asm::Branch leave_inner = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, 1u);              // v0 = s1
    const Asm::Branch repeat_inner = a.sopp(kSoppBranch);
    const size_t next = a.pc();
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));   // s0 += 1
    const Asm::Branch repeat_outer = a.sopp(kSoppBranch);
    const size_t done = a.pc();
    a.export_mrt0(0u, 0u);                    // exp mrt0, v0, v0
    a.stop();
    a.bind(leave_outer, done);
    a.bind(leave_inner, next);
    a.bind(repeat_inner, inner);
    a.bind(repeat_outer, outer);
    return a.code;
}

/// A loop whose only block is also its latch: the back edge lands inside the
/// block that carries it, so the guard has to move that block's terminator and
/// wire the counter's `+ 1` into the continuation the terminator went to.
///
///   s0 = 0; s1 = 4
/// header: s0 += 1; scc = (s0 < s1); if (scc) goto header
/// exit:   exp mrt0, v0
std::vector<uint8_t> SelfLatchLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));       // s0 = 0
    a.sop1(kSop1MovB32, 1u, Inline(4));       // s1 = 4
    const size_t header = a.pc();
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));   // s0 += 1
    a.vop1(kVop1MovB32, 0u, 0u);              // v0 = s0, a body DCE cannot drop
    a.sopc(kSopcCmpLtU32, 0u, 1u);            // scc = s0 < s1
    const Asm::Branch repeat = a.sopp(kSoppCbranchScc1);  // taken: header again
    a.export_mrt0(0u, 0u);                    // exp mrt0, v0, v0
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

/// A loop whose counter is compared against a value the program never states
/// as a constant: the comparison operand is a scalar input register.  Nothing
/// proves the iteration count finite, so the loop must keep its stage-scaled
/// guard (issue #527).
///
///   s0 = 0
/// header: scc = (s0 < s1); if (!scc) goto exit
///   v0 = s1
///   s0 += 1; goto header
/// exit:  exp mrt0, v0
std::vector<uint8_t> NonLiteralLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));       // s0 = 0
    const size_t header = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 1u);            // scc = s0 < s1, s1 is an input
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, 1u);              // v0 = s1
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));   // s0 += 1
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// The ordinary `while (i-- > 0)` shape with a runtime counter: `s0` starts
/// from the scalar input `s1`, the latch subtracts one and compares against the
/// constant zero.  The entry value is not a literal, so nothing proves the
/// count and the loop must keep its stage-scaled guard (issue #527 finding 1).
///
///   s0 = s1 (input)
/// header: s0 += -1; scc = (s0 > 0); if (scc) goto header
///   v0 = s0
/// exit:  exp mrt0, v0
std::vector<uint8_t> RuntimeInitialisedLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, 1u);              // s0 = s1, a runtime input
    const size_t header = a.pc();
    a.sop2(kSop2AddI32, 0u, 0u, 193u);      // s0 += -1
    a.vop1(kVop1MovB32, 0u, 0u);              // v0 = s0
    a.sopc(kSopcCmpGtU32, 0u, Inline(0));     // scc = s0 > 0
    const Asm::Branch repeat = a.sopp(kSoppCbranchScc1);
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

/// A literal counter that starts on the far side of its bound: `s0 = 10` with
/// a back edge that stays while `s0 >= 5`.  The compare only turns false after
/// the counter wraps through about four billion values, so the loop must stay
/// guarded (issue #527 finding 1).
///
///   s0 = 10; s1 = 5
/// header: scc = (s0 >= s1); if (!scc) goto exit
///   v0 = s0
///   s0 += 1; goto header
/// exit:  exp mrt0, v0
std::vector<uint8_t> LiteralFarSideLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(10));     // s0 = 10
    a.sop1(kSop1MovB32, 1u, Inline(5));      // s1 = 5
    const size_t header = a.pc();
    a.sopc(kSopcCmpGeU32, 0u, 1u);           // scc = s0 >= s1
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, 0u);             // v0 = s0
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));  // s0 += 1
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// A literal count far above the pass bound: `s0 = 0` while `s0 < 0xFFFFFFF0`
/// needs about four billion passes, so the loop must stay guarded (issue #527
/// finding 1).  The bound is a real 32-bit literal operand.
std::vector<uint8_t> HugeLiteralBoundLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));       // s0 = 0
    const size_t header = a.pc();
    a.sopc_literal(kSopcCmpLtU32, 0u, 0xFFFFFFF0u);  // scc = s0 < 0xFFFFFFF0
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, 0u);              // v0 = s0
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));   // s0 += 1
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// A literal count just under the pass bound: `s0 = 0` while `s0 < 1 << 19`
/// takes 524288 passes, within the 1 << 20 bound, so the loop is exempt.
std::vector<uint8_t> LiteralWithinBoundLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));       // s0 = 0
    const size_t header = a.pc();
    a.sopc_literal(kSopcCmpLtU32, 0u, 1u << 19);  // scc = s0 < 524288
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, 0u);              // v0 = s0
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));   // s0 += 1
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// A literal count just over the pass bound: `s0 = 0` while `s0 < (1 << 20) + 1`
/// needs more than 1 << 20 passes, so the loop keeps its guard.
std::vector<uint8_t> LiteralPastBoundLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));       // s0 = 0
    const size_t header = a.pc();
    a.sopc_literal(kSopcCmpLtU32, 0u, (1u << 20) + 1u);  // scc = s0 < 1048577
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, 0u);              // v0 = s0
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));   // s0 += 1
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// A literal count that steps down to its bound: `s0 = 4` while `s0 > 0` with
/// a -1 step.  The step sign and the compare direction agree, it leaves after
/// four passes, so the loop is exempt.
std::vector<uint8_t> NegativeStepLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(4));       // s0 = 4
    const size_t header = a.pc();
    a.sopc(kSopcCmpGtU32, 0u, Inline(0));     // scc = s0 > 0
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, 0u);              // v0 = s0
    a.sop2(kSop2AddI32, 0u, 0u, 193u);      // s0 += -1
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// A hull program with a counted loop in its entry body and two exits out of
/// that loop.  The module has two function bodies (the entry and the patch
/// constant function), each with its own return block, and the loop has two
/// exit targets that join before one shared export block: the loop-shape
/// normalizer must normalize each body on its own and the module must still
/// validate (issue #527 finding 2).
///
///   s0 = 0; s1 = 4; v0..v3 = position constants
/// header: scc = (s0 < s1); if (!scc) goto exit_a
///   scc = (s0 == 2); if (scc) goto exit_b
///   v4 = s0; s0 += 1; goto header
/// exit_a: goto done
/// exit_b: goto done
/// done:   exp param0, v4; exp pos3, v0..v3; endpgm
std::vector<uint8_t> HullLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));       // s0 = 0
    a.sop1(kSop1MovB32, 1u, Inline(4));       // s1 = 4
    a.vop1(kVop1MovB32, 0u, 242u);            // v0 = 1.0f
    a.vop1(kVop1MovB32, 1u, 128u);            // v1 = 0.0f
    a.vop1(kVop1MovB32, 2u, 240u);            // v2 = 0.5f
    a.vop1(kVop1MovB32, 3u, 242u);            // v3 = 1.0f
    const size_t header = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 1u);            // scc = s0 < s1
    const Asm::Branch leave_a = a.sopp(kSoppCbranchScc0);
    a.sopc(kSopcCmpEqU32, 0u, Inline(2));     // scc = s0 == 2
    const Asm::Branch leave_b = a.sopp(kSoppCbranchScc1);
    a.vop1(kVop1MovB32, 4u, 0u);              // v4 = s0, one attribute
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));   // s0 += 1
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit_a = a.pc();
    const Asm::Branch to_done_a = a.sopp(kSoppBranch);
    const size_t exit_b = a.pc();
    const Asm::Branch to_done_b = a.sopp(kSoppBranch);
    const size_t done = a.pc();
    a.word((0x3Eu << 26) | (0u << 4) | 0x1u); // exp param0, v4
    a.word(4u);
    a.word((0x3Eu << 26) | (12u << 4) | 0xFu);  // exp pos3, v0..v3
    a.word(0u | (1u << 8) | (2u << 16) | (3u << 24));
    a.stop();
    a.bind(leave_a, exit_a);
    a.bind(leave_b, exit_b);
    a.bind(to_done_a, done);
    a.bind(to_done_b, done);
    a.bind(repeat, header);
    return a.code;
}

/// The same folding loop as `FoldedConditionLoopCode`, written for a compute
/// kernel: there is no pixel export to carry the body's value, so the shape that
/// reaches the optimizer is the loop alone, and the guard's abort arm returns
/// from a program whose signature has no outputs to leave unwritten.
///
///   s0 = 0; s1 = 4
/// header: scc = (s0 < s1); if (!scc) goto exit
///   v0 = s1
///   goto header
/// exit:  endpgm
std::vector<uint8_t> ComputeFoldedLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));       // s0 = 0, never advanced
    a.sop1(kSop1MovB32, 1u, Inline(4));       // s1 = 4
    const size_t header = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 1u);            // scc = s0 < s1, always true
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, 1u);              // v0 = s1
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// Two loops one inside the other, with the inner one leaving early on its own
/// condition as well as on the loop's:
///
///   s0 = 0 (i); s2 = 4; s3 = 3
/// outer: scc = (s0 < s2); if (!scc) goto done
///   s1 = 0 (j)
/// inner: scc = (s1 < s3); if (!scc) goto next
///   s4 += s1
///   scc = (s1 == 2); if (scc) goto next        ; the inner loop's early break
///   s1 += 1; goto inner
/// next: s0 += 1; goto outer
/// done: exp mrt0, s4
std::vector<uint8_t> NestedLoopCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0));   // i = 0
    a.sop1(kSop1MovB32, 2u, Inline(4));   // 4
    a.sop1(kSop1MovB32, 3u, Inline(3));   // 3
    const size_t outer = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 2u);
    const Asm::Branch leave_outer = a.sopp(kSoppCbranchScc0);
    a.sop1(kSop1MovB32, 1u, Inline(0));   // j = 0
    const size_t inner = a.pc();
    a.sopc(kSopcCmpLtU32, 1u, 3u);
    const Asm::Branch leave_inner = a.sopp(kSoppCbranchScc0);
    a.sop2(kSop2AddI32, 4u, 4u, 1u);      // total += j
    a.sopc(kSopcCmpEqU32, 1u, Inline(2)); // j == 2
    const Asm::Branch break_inner = a.sopp(kSoppCbranchScc1);
    a.sop2(kSop2AddI32, 1u, 1u, Inline(1));  // j += 1
    const Asm::Branch repeat_inner = a.sopp(kSoppBranch);
    const size_t next = a.pc();
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));  // i += 1
    const Asm::Branch repeat_outer = a.sopp(kSoppBranch);
    const size_t done = a.pc();
    a.vop1(kVop1MovB32, 0u, 4u);             // v0 = total
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(leave_outer, done);
    a.bind(leave_inner, next);
    a.bind(break_inner, next);
    a.bind(repeat_inner, inner);
    a.bind(repeat_outer, outer);
    return a.code;
}

/// A cycle with two entries: the branch above it can jump into either block of
/// the cycle, so no single block of it is reached first and no dominance-based
/// loop describes it.  The cycle leaves on its own counter when the count runs
/// out, so the duplicated copies the IR builder makes are loops with a way out
/// (a DXIL loop needs one).
std::vector<uint8_t> IrreducibleLoopCode() {
    Asm a;
    a.sopc(kSopcCmpLtU32, 0u, 2u);             // scc = s0 < 4
    const Asm::Branch into_second = a.sopp(kSoppCbranchScc1);
    const size_t first_block = a.pc();
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));    // s0 += 1
    a.sopc(kSopcCmpLtU32, 0u, 2u);             // scc = s0 < 4
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    const Asm::Branch to_second = a.sopp(kSoppBranch);
    const size_t second_block = a.pc();
    a.sop2(kSop2AddI32, 1u, 1u, Inline(1));    // s1 += 1
    const Asm::Branch to_first = a.sopp(kSoppBranch);
    const size_t done = a.pc();
    a.vop1(kVop1MovB32, 0u, 1u);
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(into_second, second_block);
    a.bind(leave, done);
    a.bind(to_second, second_block);
    a.bind(to_first, first_block);
    return a.code;
}

/// A nested divergent region the way a compiler writes one: a `saveexec` opens
/// the outer if, the inner if saves that mask again, and each region puts the
/// mask it found back before a test that reads it.  `restore_dst` says where the
/// restore puts that mask: the execution mask itself, or a copy of it in another
/// scalar register, which leaves the inner mask in place.  Both spellings have
/// the same instructions, so the only thing that can tell them apart is the
/// mask the test after the restore reads.
///
///   s_and_saveexec_b32 s10, s0     ; s10 = the mask found, EXEC &= s0
///   s_cbranch_execz outer_join
///   v_cmpx_lt_f32 exec, v1, v2     ; EXEC &= (v1 < v2)
///   s_cbranch_execz inner_join
///   v0 = 1                         ; the inner then-block
/// inner_join: s_mov_b32 <restore_dst>, s10   ; the outer mask is back
///   s_cbranch_execz outer_resumed   ; follows that mask
///   v0 = 2
/// outer_resumed: s_mov_b32 <restore_dst>, s10
///   s_cbranch_vccz vccz_path
///   v0 = 3
/// vccz_path: outer_join: exp mrt0, v0
std::vector<uint8_t> DivergentNestedCode(uint32_t restore_dst) {
    Asm a;
    a.sop1(kSop1AndSaveexecB32, 10u, 0u);       // s10 = the mask found, EXEC &= s0
    const Asm::Branch outer = a.sopp(kSoppCbranchExecz);
    // v_cmpx_lt_f32 exec, v1, v2 (VOPC op 0x011 writes EXEC)
    a.word((0x3Eu << 25) | (0x011u << 17) | (2u << 9) | (256u + 1u));
    const Asm::Branch inner = a.sopp(kSoppCbranchExecz);
    a.vop1(kVop1MovB32, 0u, Inline(1));          // v0 = 1
    const size_t inner_join = a.pc();
    a.sop1(kSop1MovB32, restore_dst, 10u);       // put the mask found back
    const Asm::Branch resumed = a.sopp(kSoppCbranchExecz);
    a.vop1(kVop1MovB32, 0u, Inline(2));          // v0 = 2
    const size_t outer_resumed = a.pc();
    a.sop1(kSop1MovB32, restore_dst, 10u);
    const Asm::Branch vcc = a.sopp(kSoppCbranchVccz);
    a.vop1(kVop1MovB32, 0u, Inline(3));          // v0 = 3
    const size_t outer_join = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(outer, outer_join);
    a.bind(inner, inner_join);
    a.bind(resumed, outer_resumed);
    a.bind(vcc, outer_join);
    return a.code;
}

/// A save form whose destination is put back and then tested, with the mask the
/// wave already carried narrowed before the save so that it is neither the
/// operand the save combines with nor a constant:
///
///   s0 += 1; s1 += 2               ; two values the save can be confused over
///   s_mov_b32 exec_lo, s1          ; EXEC = s1 before the save
///   s_and_saveexec_b32 s10, s0     ; s10 = s1, EXEC = s1 & s0
///   s_cbranch_execz join
///   v0 = 1
/// join: s_mov_b32 exec_lo, <restore_src>   ; s10, s1 or s0
///   s_cbranch_execz after
///   v0 = 2
/// after: exp mrt0, v0
std::vector<uint8_t> SaveExecMaskCode(uint32_t restore_src) {
    Asm a;
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));   // s0 = s0 + 1
    a.sop2(kSop2AddI32, 1u, 1u, Inline(2));   // s1 = s1 + 2
    a.sop1(kSop1MovB32, 126u, 1u);            // EXEC = s1
    a.sop1(kSop1AndSaveexecB32, 10u, 0u);     // s10 = s1, EXEC = s1 & s0
    const Asm::Branch join = a.sopp(kSoppCbranchExecz);
    a.vop1(kVop1MovB32, 0u, Inline(1));       // v0 = 1
    const size_t join_at = a.pc();
    a.sop1(kSop1MovB32, 126u, restore_src);   // EXEC = the register named
    const Asm::Branch after = a.sopp(kSoppCbranchExecz);
    a.vop1(kVop1MovB32, 0u, Inline(2));       // v0 = 2
    const size_t after_at = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(join, join_at);
    a.bind(after, after_at);
    return a.code;
}

/// A direct call and its return: the caller calls into the subroutine and
/// carries on after it, the subroutine returns through the address the call
/// saved.  That `s_setpc_b64` has no single address of its own, but the call's
/// own return offset bounds it to exactly one target, which is what lets the
/// lifter follow it instead of refusing the program.
///
///   s_call_b64 s[10:11], sub
///   v0 = 1                     ; the return point
///   s_branch done
/// sub: v1 = 2
///   s_setpc_b64 s[10:11]       ; the return
/// done: exp mrt0, v0
std::vector<uint8_t> SubroutineCallCode() {
    Asm a;
    const Asm::CallSite call = a.call(10u);
    a.vop1(kVop1MovB32, 0u, Inline(1));       // v0 = 1, after the call returns
    const Asm::Branch done = a.sopp(kSoppBranch);
    const size_t sub = a.pc();
    a.vop1(kVop1MovB32, 1u, Inline(2));       // the subroutine's body
    a.sop1(kSop1SetpcB64, 0u, 10u);           // s_setpc_b64 s[10:11]
    const size_t after = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind_call(call, sub);
    a.bind(done, after);
    return a.code;
}

/// An indirect call through `s_swappc_b64`: the target pair is the getpc pair
/// plus a literal delta, the call writes the address after it into the pair
/// its destination names, and the callee returns through that pair.
///
///   s_getpc_b64 s[4:5]
///   s_add_u32 s4, s4, <sub - 4>
///   s_swappc_b64 s[6:7], s[4:5]   ; s[6:7] = return address, jump to sub
///   v0 = s6                       ; the return point reads the saved address
///   s_branch done
/// sub: v1 = 2                     ; the callee, reached only by the swap-call
///   s_setpc_b64 s[6:7]            ; the return
/// done: exp mrt0, v0
std::vector<uint8_t> SwappcCallCode() {
    Asm a;
    const size_t getpc_at = a.pc();
    a.sop1(kSop1GetpcB64, 4u, 0u);            // s[4:5] = pc + 4
    a.sop2_literal(kSop2AddU32, 4u, 4u, 0u);  // literal patched below
    const size_t literal_at = a.code.size() - 4u;
    a.sop1(kSop1SwappcB64, 6u, 4u);           // s_swappc_b64 s[6:7], s[4:5]
    a.vop1(kVop1MovB32, 0u, 0x80u | 6u);      // v0 = s6, the saved address
    const Asm::Branch done = a.sopp(kSoppBranch);
    const size_t sub = a.pc();
    a.vop1(kVop1MovB32, 1u, Inline(2));       // the callee's body
    a.sop1(kSop1SetpcB64, 0u, 6u);            // s_setpc_b64 s[6:7]
    const size_t after = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(done, after);
    // A getpc pair reads the address of the instruction after the getpc.
    const uint32_t delta = static_cast<uint32_t>(sub - (getpc_at + 4u));
    for (int i = 0; i < 4; ++i) {
        a.code[literal_at + static_cast<size_t>(i)] =
            static_cast<uint8_t>((delta >> (8 * i)) & 0xFFu);
    }
    return a.code;
}

/// An exception return through `s_rfe_b64`: the source pair is a constant getpc
/// target, so the transfer is a bounded indirect exit and the code between the
/// return and its target is skipped.
///
///   s_getpc_b64 s[0:1]
///   s_add_u32 s0, s0, <target - 4>
///   s_rfe_b64 s[0:1]              ; jump to target
///   v1 = 1                        ; skipped
/// target: v0 = s0                ; the address the pair holds
///   exp mrt0, v0
std::vector<uint8_t> RfeExitCode() {
    Asm a;
    const size_t getpc_at = a.pc();
    a.sop1(kSop1GetpcB64, 0u, 0u);            // s[0:1] = pc + 4
    a.sop2_literal(kSop2AddU32, 0u, 0u, 0u);  // literal patched below
    const size_t literal_at = a.code.size() - 4u;
    a.sop1(kSop1RfeB64, 0u, 0u);              // s_rfe_b64 s[0:1]
    a.vop1(kVop1MovB32, 1u, Inline(1));       // skipped by the transfer
    const size_t target = a.pc();
    a.vop1(kVop1MovB32, 0u, 0x80u | 0u);      // v0 = s0, the target address
    a.export_mrt0(0u, 0u);
    a.stop();
    const uint32_t delta = static_cast<uint32_t>(target - (getpc_at + 4u));
    for (int i = 0; i < 4; ++i) {
        a.code[literal_at + static_cast<size_t>(i)] =
            static_cast<uint8_t>((delta >> (8 * i)) & 0xFFu);
    }
    return a.code;
}

/// A pixel shader that widens EXEC to whole quads and discards the lanes whose
/// keep bit is zero:
///
///   s_wqm_b64 exec, exec
///   v0 = 1
///   exp <target>, off, off, off, v0 vm   ; the discard when the mask bit is set
///   exp mrt0, v0, off, off, v0 vm done
std::vector<uint8_t> QuadWqmDiscardCode(bool with_mask = true) {
    Asm a;
    a.sop1(0x00Au, 126u, 126u);               // s_wqm_b64 exec, exec
    a.vop1(kVop1MovB32, 0u, Inline(1));       // v0 = 1
    a.export_mask(9u, 0x8u, 0u, with_mask, true);  // exp null, ..., v0 vm done
    a.export_mrt0(0u, 0u);
    a.stop();
    return a.code;
}

/// Builds the SSA form of a program, printing why when it cannot.
bool BuildsIr(const std::vector<uint8_t>& code, blackwall::rdna2::IrProgram& ir) {
    const blackwall::Status st =
        blackwall::rdna2::BuildSsaIr(code.data(), code.size(), false, 16, ir);
    if (!st.ok()) {
        std::cerr << "[test_rdna2_cfg] IR build failed: " << st.message << "\n";
        for (size_t i = 0; i + 4 <= code.size(); i += 4) {
            uint32_t w = 0;
            std::memcpy(&w, code.data() + i, 4);
            char text[32];
            std::snprintf(text, sizeof(text), " %08x", w);
            std::cerr << "  @" << i << text << "\n";
        }
    }
    return st.ok();
}

/// How many lowered modules the system dxil.dll was asked about.
size_t validated_modules = 0;

/// The options a byte-for-byte comparison of two lifts asks for: the
/// translator's own instruction stream.  The lifter runs its optimization
/// fixpoint by default from stage N10, which folds and removes instructions, so
/// a check about what the lowering emitted (rather than what the optimizer left)
/// turns it off.
blackwall::rdna2::LiftOptions UnoptimizedLift() {
    blackwall::rdna2::LiftOptions options{};
    options.optimize = false;
    return options;
}

bool LiftValidates(const blackwall::rdna2::NativeProgram& program, const char* what) {
    std::vector<uint8_t> dxbc;
    const blackwall::Status st =
        blackwall::rdna2::LiftRdna2ToDxil(program, dxbc);
    if (!st.ok()) {
        std::cerr << "[test_rdna2_cfg] " << what << " did not lower: " << st.message << "\n";
        return false;
    }
    if (dxbc.size() < 64u) {
        std::cerr << "[test_rdna2_cfg] " << what << " lowered to " << dxbc.size()
                  << " bytes\n";
        return false;
    }
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (vr.available) ++validated_modules;
    if (vr.available && !vr.passed) {
        std::cerr << "[test_rdna2_cfg] " << what << " DXIL validation error: " << vr.error
                  << "\n";
        return false;
    }
    return true;
}

bool LiftValidates(const std::vector<uint8_t>& code, const char* what) {
    return LiftValidates(PixelProgram(code), what);
}

/// Runs one already-lifted container through dxil.dll, when the validator is
/// present, and counts it in the modules the run checked.
bool ModuleValidates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (vr.available) ++validated_modules;
    if (vr.available && !vr.passed) {
        std::cerr << "[test_rdna2_cfg] " << what << " DXIL validation error: " << vr.error
                  << "\n";
        return false;
    }
    return true;
}

/// Flips the entry-edge phi wiring switch in this process's environment, which
/// is the one the builder and the lifter read.  An empty value removes the
/// variable on Windows, which is what `_putenv_s` does, so absent and empty
/// answer the same.
void SetEntryPhiSwitch(const char* value) {
#if defined(_WIN32)
    _putenv_s(blackwall::rdna2::kEntryPhiWiringEnvVar, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(blackwall::rdna2::kEntryPhiWiringEnvVar);
    } else {
        setenv(blackwall::rdna2::kEntryPhiWiringEnvVar, value, 1);
    }
#endif
}

void SetEnvSwitch(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

// --- Reading a lifted module's block layout back (issue #512) ----------------
//
// The switch-on tests below assert where the lowering placed a call or an
// alloca, so they read the emitted bitcode back: the entry function's blocks
// in the order the writer laid them out, the calls each block holds by callee
// name, and whether a block allocates.  `dxil::BitcodeModule::Write` emits
// unabbreviated records at a fixed per-block width, so this is a direct mirror
// of that writer and nothing more: a block's records are read as they are
// written, with the value numbering `Write` gives the body reproduced so a
// call's relative callee operand names the declared function again.

struct BcRecord {
    uint64_t code = 0;
    std::vector<uint64_t> ops;
};

struct BcParsedBlock {
    uint64_t id = 0;
    std::vector<BcRecord> recs;
    std::vector<BcParsedBlock> kids;
};

/// One bit cursor over the bitcode's 32-bit words, in the writer's bit order.
struct BcCursor {
    std::vector<uint32_t> words;
    size_t at = 0;
    uint32_t bit = 0;
    bool ok = true;

    uint64_t Bits(uint32_t n) {
        uint64_t v = 0;
        for (uint32_t i = 0; i < n; ++i) {
            if (!ok || at >= words.size()) {
                ok = false;
                return 0;
            }
            const uint64_t b = (static_cast<uint64_t>(words[at]) >> bit) & 1ULL;
            v |= b << i;
            if (++bit == 32u) {
                bit = 0;
                ++at;
            }
        }
        return v;
    }
    uint64_t Vbr(uint32_t n) {
        if (n < 2u || n > 32u) {
            ok = false;
            return 0;
        }
        uint64_t v = 0;
        uint32_t shift = 0;
        const uint64_t hi = 1ULL << (n - 1u);
        for (;;) {
            const uint64_t chunk = Bits(n);
            if (!ok) return 0;
            v |= (chunk & (hi - 1ULL)) << shift;
            if ((chunk & hi) == 0ULL) return v;
            shift += n - 1u;
            if (shift > 63u) {
                ok = false;
                return 0;
            }
        }
    }
    void Align() {
        if (bit != 0u) {
            bit = 0;
            ++at;
        }
    }
};

/// Reads the records and child blocks of one bitcode block, up to its
/// END_BLOCK.  The writer emits no abbreviation definitions, so a code this
/// reader does not know is a module it cannot describe and answers false.
bool ReadBcBlock(BcCursor& cur, uint32_t width, BcParsedBlock& out) {
    for (;;) {
        if (!cur.ok) return false;
        const uint64_t kind = cur.Bits(width);
        if (!cur.ok) return false;
        if (kind == 0) return true;
        if (kind == 1) {
            const uint64_t id = cur.Vbr(8);
            const uint64_t w = cur.Vbr(4);
            cur.Align();
            (void)cur.Bits(32);  // the block's length word
            if (!cur.ok) return false;
            BcParsedBlock child;
            child.id = id;
            if (!ReadBcBlock(cur, static_cast<uint32_t>(w), child)) return false;
            cur.Align();
            out.kids.push_back(child);
        } else if (kind == 3) {
            BcRecord rec;
            rec.code = cur.Vbr(6);
            const uint64_t n = cur.Vbr(6);
            for (uint64_t i = 0; i < n && cur.ok; ++i) rec.ops.push_back(cur.Vbr(6));
            if (!cur.ok) return false;
            out.recs.push_back(rec);
        } else {
            return false;
        }
    }
}

/// One function block in the layout the writer emitted, with the callee names
/// the block's call instructions name.
struct LiftedBlock {
    size_t inst_count = 0;
    bool alloca = false;
    bool br_terminator = false;
    bool ret_terminator = false;
    std::vector<uint64_t> term_ops;
    std::vector<std::string> calls;
    // Issue #840: the body instructions this test orders against each other,
    // in the order the writer emitted them: "add" for an i32 add and
    // "barrier" for a dx.op.barrier call.
    std::vector<std::string> body_ops;
};

struct LiftedLayout {
    std::vector<LiftedBlock> blocks;
};

uint32_t LeU32Bytes(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t LeU32(const std::vector<uint8_t>& v, size_t off) {
    if (off + 4u > v.size()) return 0;
    return LeU32Bytes(v.data() + off);
}

/// Reads the entry function's block layout out of a lifted container.
bool ReadLiftedLayout(const std::vector<uint8_t>& dxbc, LiftedLayout& out) {
    out = LiftedLayout{};
    if (dxbc.size() < 32u || std::memcmp(dxbc.data(), "DXBC", 4) != 0) return false;
    const uint32_t chunk_count = LeU32(dxbc, 28u);
    const uint8_t* bitcode = nullptr;
    size_t bitcode_size = 0;
    for (uint32_t i = 0; i < chunk_count; ++i) {
        const size_t off = LeU32(dxbc, 32u + 4u * static_cast<size_t>(i));
        if (off + 8u > dxbc.size()) continue;
        if (std::memcmp(dxbc.data() + off, "DXIL", 4) != 0) continue;
        const uint32_t chunk_size = LeU32(dxbc, off + 4u);
        if (chunk_size < 24u || off + 8u + chunk_size > dxbc.size()) return false;
        const size_t payload = off + 8u;
        const uint32_t bc_size = LeU32(dxbc, payload + 20u);
        if (24u + static_cast<size_t>(bc_size) > chunk_size) return false;
        bitcode = dxbc.data() + payload + 24u;
        bitcode_size = bc_size;
        break;
    }
    if (bitcode == nullptr || bitcode_size < 8u) return false;
    if (bitcode[0] != 'B' || bitcode[1] != 'C' || bitcode[2] != 0xC0 || bitcode[3] != 0xDE) {
        return false;
    }
    BcCursor cur;
    cur.words.reserve(bitcode_size / 4u);
    for (size_t i = 0; i + 4u <= bitcode_size; i += 4u) {
        cur.words.push_back(LeU32Bytes(bitcode + i));
    }
    cur.at = 1;  // the four magic bytes are one whole word
    // The module block: ENTER_SUBBLOCK (1), block id 8, width 3, then the
    // length word and the module records.
    if (cur.Bits(2) != 1) return false;
    const uint64_t module_id = cur.Vbr(8);
    const uint64_t module_width = cur.Vbr(4);
    cur.Align();
    (void)cur.Bits(32);
    if (!cur.ok || module_id != 8u || module_width != 3u) return false;
    BcParsedBlock module;
    if (!ReadBcBlock(cur, 3, module)) return false;

    const BcParsedBlock* type_block = nullptr;
    const BcParsedBlock* const_block = nullptr;
    const BcParsedBlock* symtab = nullptr;
    const BcParsedBlock* fn_block = nullptr;
    for (const BcParsedBlock& kid : module.kids) {
        if (kid.id == 17u) type_block = &kid;
        if (kid.id == 11u) const_block = &kid;
        if (kid.id == 14u) symtab = &kid;
        if (kid.id == 12u && fn_block == nullptr) fn_block = &kid;
    }
    if (type_block == nullptr || const_block == nullptr || symtab == nullptr ||
        fn_block == nullptr) {
        return false;
    }

    // The type table: one kind per type id, and the return type of each
    // function type (record 21).  A named struct's name record (19) defines no
    // type of its own.
    std::vector<char> type_kind;
    std::vector<uint32_t> type_ret;
    for (const BcRecord& rec : type_block->recs) {
        if (rec.code == 2u) {
            type_kind.push_back('V');
            type_ret.push_back(0u);
        } else if (rec.code == 3u || rec.code == 4u) {
            type_kind.push_back(rec.code == 3u ? 'F' : 'D');
            type_ret.push_back(0u);
        } else if (rec.code == 7u) {
            type_kind.push_back('I');
            type_ret.push_back(0u);
        } else if (rec.code == 8u) {
            type_kind.push_back('P');
            type_ret.push_back(0u);
        } else if (rec.code == 11u) {
            type_kind.push_back('A');
            type_ret.push_back(0u);
        } else if (rec.code == 18u || rec.code == 20u) {
            type_kind.push_back('S');
            type_ret.push_back(0u);
        } else if (rec.code == 21u) {
            type_kind.push_back('N');
            type_ret.push_back(rec.ops.size() > 1u ? static_cast<uint32_t>(rec.ops[1]) : 0u);
        }
    }

    struct FnDecl {
        uint32_t ty = 0;
        bool body = false;
    };
    std::vector<FnDecl> funcs;
    for (const BcRecord& rec : module.recs) {
        if (rec.code == 8u && rec.ops.size() >= 3u) {
            FnDecl d;
            d.ty = static_cast<uint32_t>(rec.ops[0]);
            d.body = rec.ops[2] == 0u;
            funcs.push_back(d);
        }
    }
    size_t num_globals = 0;
    for (const BcRecord& rec : module.recs) {
        if (rec.code == 7u) ++num_globals;
    }
    size_t num_consts = 0;
    for (const BcRecord& rec : const_block->recs) {
        if (rec.code == 3u || rec.code == 4u || rec.code == 6u || rec.code == 7u) ++num_consts;
    }

    // The symbol table names the globals first and the declared functions after
    // them, in the order the module declares them.
    std::vector<std::string> symbols;
    for (const BcRecord& rec : symtab->recs) {
        if (rec.code != 1u || rec.ops.empty()) continue;
        const size_t idx = static_cast<size_t>(rec.ops[0]);
        std::string name;
        for (size_t i = 1u; i < rec.ops.size(); ++i) {
            name.push_back(static_cast<char>(rec.ops[i] & 0xFFu));
        }
        if (symbols.size() <= idx) symbols.resize(idx + 1u);
        symbols[idx] = name;
    }
    std::vector<std::string> func_names;
    for (size_t i = 0; i < funcs.size(); ++i) {
        const size_t idx = num_globals + i;
        func_names.push_back(idx < symbols.size() ? symbols[idx] : std::string());
    }

    // The entry function is the first declared function with a body; the value
    // numbering starts past the module's values and its parameters.
    size_t body_func = funcs.size();
    for (size_t i = 0; i < funcs.size(); ++i) {
        if (funcs[i].body) {
            body_func = i;
            break;
        }
    }
    if (body_func == funcs.size()) return false;
    const uint32_t body_ty = funcs[body_func].ty;
    if (body_ty >= type_kind.size() || type_kind[body_ty] != 'N') return false;
    // The function type record stores its return type at operand 1 and its
    // parameters after it, so the count is the record's operand count minus 2.
    size_t param_count = 0;
    size_t type_index = 0;
    for (const BcRecord& rec : type_block->recs) {
        const bool defines_type = rec.code == 2u || rec.code == 3u || rec.code == 4u ||
                                  rec.code == 7u || rec.code == 8u || rec.code == 11u ||
                                  rec.code == 18u || rec.code == 20u || rec.code == 21u;
        if (!defines_type) continue;
        if (type_index == body_ty && rec.code == 21u) {
            param_count = rec.ops.size() > 2u ? rec.ops.size() - 2u : 0u;
        }
        ++type_index;
    }
    uint64_t next_id = num_globals + funcs.size() + num_consts + param_count;

    LiftedBlock block;
    auto finish_block = [&]() {
        out.blocks.push_back(block);
        block = LiftedBlock{};
    };
    for (const BcRecord& rec : fn_block->recs) {
        if (rec.code == 1u) continue;  // the function block's own count header
        if (rec.code == 10u || rec.code == 11u) {
            block.br_terminator = rec.code == 11u;
            block.ret_terminator = rec.code == 10u;
            block.term_ops = rec.ops;
            finish_block();
            continue;
        }
        ++block.inst_count;
        bool produces_value = true;
        if (rec.code == 44u) produces_value = false;  // store writes no value
        if (rec.code == 19u) block.alloca = true;
        if (rec.code == 2u && rec.ops.size() > 2u &&
            rec.ops[2] == static_cast<uint64_t>(blackwall::dxil::Bin::Add)) {
            block.body_ops.push_back("add");
        }
        if (rec.code == 34u && rec.ops.size() > 3u) {
            // Call: operand 3 is the callee as a relative value id.
            const uint64_t rel = rec.ops[3];
            const uint64_t abs = next_id >= rel ? next_id - rel : 0u;
            const uint64_t fi = abs >= num_globals ? abs - num_globals : funcs.size();
            if (fi < funcs.size()) {
                block.calls.push_back(func_names[fi]);
                if (func_names[fi] == "dx.op.barrier") block.body_ops.push_back("barrier");
                const uint32_t fty = funcs[fi].ty;
                if (fty < type_kind.size() && type_kind[fty] == 'N') {
                    const uint32_t rt = type_ret[fty];
                    produces_value = rt >= type_kind.size() || type_kind[rt] != 'V';
                }
            } else {
                block.calls.push_back(std::string());
            }
        }
        if (produces_value) ++next_id;
    }
    return !out.blocks.empty();
}

bool BlockCalls(const LiftedBlock& block, const char* name) {
    for (const std::string& call : block.calls) {
        if (call == name) return true;
    }
    return false;
}

bool AnyAlloca(const LiftedLayout& layout) {
    for (const LiftedBlock& block : layout.blocks) {
        if (block.alloca) return true;
    }
    return false;
}

/// Whether every alloca in the module is in its entry block (block 0), which is
/// the placement rule a static alloca has to keep and the reason the prologue
/// exists as the entry block.
bool AllocasInModuleEntryOnly(const LiftedLayout& layout) {
    for (size_t i = 1u; i < layout.blocks.size(); ++i) {
        if (layout.blocks[i].alloca) return false;
    }
    return true;
}

/// Whether the emitted layout holds a group barrier call and at least one
/// integer add ahead of its first barrier (issue #840: the loop guard's bound).
bool AddBeforeBarrier(const LiftedLayout& layout) {
    bool saw_barrier = false;
    bool any_barrier = false;
    bool add_before = false;
    for (const LiftedBlock& block : layout.blocks) {
        for (const std::string& op : block.body_ops) {
            if (op == "barrier") {
                saw_barrier = true;
                any_barrier = true;
            } else if (op == "add" && !saw_barrier) {
                add_before = true;
            }
        }
    }
    return any_barrier && add_before;
}

/// Whether the module opens with a prologue: an entry block whose terminator is
/// an unconditional branch to the next block and whose body is empty (the mesh
/// and ray-query modules carry no static alloca; the entry is checked to have
/// no allocation outside it as well).
bool EntryIsPrologue(const LiftedLayout& layout) {
    if (layout.blocks.size() < 2u) return false;
    const LiftedBlock& entry = layout.blocks[0];
    if (!entry.br_terminator || entry.term_ops.size() != 1u || entry.term_ops[0] != 1u) {
        return false;
    }
    if (!entry.calls.empty()) return false;
    if (entry.alloca) return false;
    return entry.inst_count == 0u;
}

/// A loop whose header is the program's own first block (the back edge lands on
/// offset 0) and whose carried counter is read before it is written there, so
/// the counter is live in at the entry block from both the program entry and
/// the back edge:
///
///   header: s1 += 1; scc = (s1 < 8); if (!scc) goto exit
///           v0 = s1; goto header
///   exit:   exp mrt0, v0
std::vector<uint8_t> EntryHeaderLoopCode() {
    Asm a;
    const size_t header = a.pc();              // offset 0
    a.sop2(kSop2AddI32, 1u, 1u, Inline(1));    // s1 = s1 + 1, read before written
    a.sopc(kSopcCmpLtU32, 1u, Inline(8));      // scc = s1 < 8
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, 1u);               // v0 = s1
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// The same shape with a 64-bit pair carried: the pair is compared before it is
/// advanced, so both halves are live in at the entry block from the program
/// entry and from the back edge:
///
///   header: scc = (s[0:1] != s[2:3]); if (!scc) goto exit      ; s[2:3] = (1, 0)
///           v0 = s0
///           s0 += 1; s1 += carry
///           goto header
///   exit:   exp mrt0, v0
std::vector<uint8_t> EntryHeaderPairCode(bool pixel_export = true) {
    Asm a;
    const size_t header = a.pc();              // offset 0
    a.sop1(kSop1MovB32, 2u, Inline(1));        // s2 = 1
    a.sop1(kSop1MovB32, 3u, Inline(0));        // s3 = 0
    a.sopc(kSopcCmpLgU64, 0u, 2u);             // scc = s[0:1] != s[2:3]
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, 0u);               // v0 = s0
    a.sop2(kSop2AddU32, 0u, 0u, Inline(1));    // s0 += 1, carry in SCC
    a.sop2(kSop2AddcU32, 1u, 1u, Inline(0));   // s1 += carry
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    if (pixel_export) a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// A mesh program whose first block is also a loop header, so the entry-edge
/// wiring gives the guest entry block a prologue.  The mesh thread's read calls
/// (`dx.op.flattenedThreadIdInGroup.i32`, `dx.op.waveReadLaneFirst.i32` and
/// `dx.op.waveGetLaneIndex`) and the mesh prologue's `dx.op.setMeshOutputCounts`
/// and `dx.op.emitIndices` are emitted into guest block 0 by the lifter:
///
///   header (offset 0):
///     s1 += 1; scc = s1 < 8; if (!scc) goto exit
///     v0..v3 = 1; exp pos0 v0..v3; exp param0 v0
///     goto header
///   exit: s_endpgm
blackwall::rdna2::NativeProgram EntryHeaderMeshProgram() {
    blackwall::rdna2::NativeProgram program{};
    program.stage = blackwall::rdna2::HwStage::Ms;
    program.threads = {32u, 1u, 1u};
    program.mesh_max_vertices = 64u;
    program.mesh_max_primitives = 32u;
    program.mesh_topology = 2u;
    program.wave64 = false;
    program.vgprs = 8;
    program.sgprs = 8;
    Asm a;
    const size_t header = a.pc();              // offset 0
    a.sop2(kSop2AddI32, 1u, 1u, Inline(1));    // s1 = s1 + 1
    a.sopc(kSopcCmpLtU32, 1u, Inline(8));      // scc = s1 < 8
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.vop1(kVop1MovB32, 0u, Inline(1));        // v0 = 1
    a.vop1(kVop1MovB32, 1u, Inline(1));        // v1 = 1
    a.vop1(kVop1MovB32, 2u, Inline(1));        // v2 = 1
    a.vop1(kVop1MovB32, 3u, Inline(1));        // v3 = 1
    // exp pos0 v0, v1, v2, v3 (target 12, en 0xF, done)
    a.word((0x3Eu << 26) | (12u << 4) | 0xFu | (1u << 11));
    a.word(0x00000100u);
    // exp param0 v0 (target 32, en 0x1, done)
    a.word((0x3Eu << 26) | (32u << 4) | 0x1u | (1u << 11));
    a.word(0x00000100u);
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    program.code = a.code;
    return program;
}

/// A compute program whose first block is also a loop header and whose body
/// carries an `image_bvh_intersect_ray`, so the entry-edge wiring gives the
/// guest entry block a prologue while the ray-query inline traversal lowers:
///
///   header (offset 0):
///     s1 += 1; scc = s1 < 8; if (!scc) goto exit
///     image_bvh_intersect_ray v[0:3], v0, s[16:23], s[0:3]
///     goto header
///   exit: s_endpgm
blackwall::rdna2::NativeProgram EntryHeaderRayQueryProgram() {
    blackwall::rdna2::NativeProgram program{};
    program.stage = blackwall::rdna2::HwStage::Cs;
    program.threads = {8u, 1u, 1u};
    program.wave64 = true;
    program.vgprs = 16;
    program.sgprs = 16;
    Asm a;
    const size_t header = a.pc();              // offset 0
    a.sop2(kSop2AddI32, 1u, 1u, Inline(1));    // s1 = s1 + 1
    a.sopc(kSopcCmpLtU32, 1u, Inline(8));      // scc = s1 < 8
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    // image_bvh_intersect_ray v[0:3], v0, s[16:23], s[0:3]
    a.word((0x3Cu << 26) | (0x66u << 18) | (0xFu << 8) | 1u);
    a.word((4u << 21) | (0u << 8) | 0u);
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    program.code = a.code;
    return program;
}

/// A whole-wave `v_add_f32` reduction loop whose header is the program's first
/// block: the entry-edge wiring gives that header a prologue and the carried
/// accumulator an entry phi, so the recovered-reduction rewrite runs in a
/// module that has a prologue while the loop's exit sits past block 0 (the
/// latch's not-taken edge is always the instruction after the latch, so its
/// offset is above zero and it can never be the guest entry block):
///
///   header (offset 0):
///     scc = s0 < s1; if (!scc) goto exit
///     v_readlane_b32 s5, v0, s0
///     v_mov_b32 v1, s5
///     v_add_f32 v0, v0, v1
///     s0 += 1; scc = s0 < s1; if (scc) goto header
///   exit: exp mrt0, v0
std::vector<uint8_t> EntryHeaderReductionCode() {
    Asm a;
    const size_t header = a.pc();              // offset 0
    a.sopc(kSopcCmpLtU32, 0u, 1u);             // scc = s0 < s1
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.readlane(5u, 0x100u, 0u);                // s5 = v_readlane_b32 v0, s0
    a.vop1(kVop1MovB32, 1u, 5u);               // v1 = s5
    a.vop2(kVop2AddF32, 0u, 0x100u, 1u);       // v0 = v0 + v1
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));    // s0 += 1
    a.sopc(kSopcCmpLtU32, 0u, 1u);             // scc = s0 < s1
    const Asm::Branch repeat = a.sopp(kSoppCbranchScc1);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// The phi a block holds for register `reg`, or null.
const blackwall::rdna2::Phi* PhiOf(const blackwall::rdna2::IrBlock& block,
                                   blackwall::rdna2::Reg reg) {
    for (const auto& phi : block.phis) {
        if (phi.reg == reg) return &phi;
    }
    return nullptr;
}

/// The SSA value an instruction reads from scalar register `reg`, or kNoValue.
blackwall::rdna2::Value ReadOf(const blackwall::rdna2::IrInst& inst, uint8_t reg) {
    for (const auto& [r, v] : inst.reads) {
        if (r.kind == blackwall::rdna2::Reg::Kind::S && r.index == reg) return v;
    }
    return blackwall::rdna2::kNoValue;
}

}  // namespace

/// Issue #995: an inline BVH traversal loop for the CFG/dataflow site
/// analyzer.  The preheader loads the structure view descriptor into
/// s[16:23] (and, for the 64-bit form, the root pointer into s[24:25] moved to
/// V18/V19), sets the ray flags and mask constants, and the two-block loop
/// calls the intersection in its body.  `alpha_test` adds a body memory read
/// outside the structure path; `structure_body_read` adds a read through the
/// structure view base; `lane_escape` saves EXEC in the body and reads the
/// saved mask after the loop.
blackwall::rdna2::NativeProgram RtTraversalProgram(bool bvh64, bool alpha_test,
                                                   bool structure_body_read,
                                                   bool lane_escape,
                                                   bool with_view_load = true,
                                                   bool with_root_load = true) {
    using namespace blackwall::rdna2;
    NativeProgram program{};
    program.stage = HwStage::Cs;
    program.threads = {8u, 1u, 1u};
    program.wave64 = false;
    program.vgprs = 32;
    program.sgprs = 32;
    Asm a;
    auto smem = [&](uint32_t op, uint32_t sdata, uint32_t sbase, uint32_t offset) {
        a.word((0x3Du << 26) | (op << 18) | (sdata << 6) | (sbase >> 1));
        a.word(offset | (0x7Fu << 25));
    };
    a.sop1(kSop1MovB32, 0u, Inline(0));       // s0 = 0
    if (with_view_load) {
        // s_load_dwordx8 s[16:23], s[6:7], 0: the structure view descriptor.
        smem(0x003u, 16u, 6u, 0u);
    }
    if (bvh64 && with_root_load) {
        // s_load_dwordx2 s[24:25], s[6:7], 8: the 64-bit root pointer.
        smem(0x001u, 24u, 6u, 8u);
    }
    a.vop1(kVop1MovB32, 8u, Inline(0));       // v8 = 0, ray flags
    a.vop1(kVop1MovB32, 16u, 193u);           // v16 = -1, ray mask
    if (bvh64) {
        a.vop1(kVop1MovB32, 18u, 24u);        // v18 = s24, root pointer low
        a.vop1(kVop1MovB32, 19u, 25u);        // v19 = s25, root pointer high
    }
    const size_t header = a.pc();
    if (lane_escape) {
        a.sop1(kSop1AndSaveexecB32, 9u, 0u);  // s9 = s0, EXEC = s0 & s9
    }
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1));   // s0 += 1
    a.sopc(kSopcCmpLtU32, 0u, Inline(8));     // scc = s0 < 8
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    const size_t body = a.pc();
    if (bvh64) {
        // image_bvh64_intersect_ray v[4:7], v8, s[16:23]
        a.word((0x3Cu << 26) | (0x67u << 18) | (0xFu << 8) | 1u);
        a.word((4u << 16) | (4u << 8) | 8u);
    } else {
        // image_bvh_intersect_ray v[4:7], v8, s[16:23]
        a.word((0x3Cu << 26) | (0x66u << 18) | (0xFu << 8) | 1u);
        a.word((4u << 16) | (4u << 8) | 8u);
    }
    if (structure_body_read) {
        // s_load_dword s26, s[16:17], 0: memory read through the view base.
        smem(0x000u, 26u, 16u, 0u);
    }
    if (alpha_test) {
        // s_load_dword s27, s[28:29], 0: an alpha-test body read.
        smem(0x000u, 27u, 28u, 0u);
    }
    const Asm::Branch repeat = a.sopp(kSoppBranch);
    const size_t exit = a.pc();
    if (lane_escape) {
        a.sop1(kSop1MovB32, 10u, 9u);         // read the saved mask after the loop
    }
    a.vop1(kVop1MovB32, 0u, Inline(1));
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    (void)body;
    program.code = a.code;
    return program;
}

/// Builds the IR and CFG of a synthetic RT traversal program for the site
/// analyzer tests.  Uses the 32-VGPR allocation the synthetic loop needs.
bool BuildRtTraversal(const blackwall::rdna2::NativeProgram& program,
                      blackwall::rdna2::IrProgram& ir,
                      blackwall::rdna2::ControlFlow& flow) {
    const blackwall::Status st = blackwall::rdna2::BuildSsaIr(
        program.code.data(), program.code.size(), program.wave64, program.vgprs, ir,
        program.sgprs);
    if (!st.ok()) return false;
    return blackwall::rdna2::AnalyzeControlFlow(ir, flow).ok();
}

int main() {
    using namespace blackwall::rdna2;

    // 1. A diamond: one branch, two arms and one merge.  There is no loop, the
    //    merge is dominated by the entry, and nothing carries a depth.
    {
        Asm a;
        a.sopc(kSopcCmpEqU32, 0u, 1u);
        const Asm::Branch to_else = a.sopp(kSoppCbranchScc1);
        a.vop1(kVop1MovB32, 0u, Inline(1));
        const Asm::Branch to_merge = a.sopp(kSoppBranch);
        const size_t else_arm = a.pc();
        a.vop1(kVop1MovB32, 0u, Inline(2));
        const size_t merge = a.pc();
        a.export_mrt0(0u, 0u);
        a.stop();
        a.bind(to_else, else_arm);
        a.bind(to_merge, merge);

        IrProgram ir;
        SX_CHECK(BuildsIr(a.code, ir));
        ControlFlow flow;
        SX_CHECK(AnalyzeControlFlow(ir, flow).ok());
        SX_CHECK(ir.blocks.size() == 4u);
        SX_CHECK(flow.loops.empty());
        SX_CHECK(flow.order.size() == ir.blocks.size());
        SX_CHECK(flow.order[0] == 0u);
        SX_CHECK(flow.dominator[0] == 0u);
        // Every arm is dominated by the entry, and the merge by the entry too.
        for (size_t b = 1; b < ir.blocks.size(); ++b) SX_CHECK(flow.dominator[b] == 0u);
        for (size_t d : flow.depth) SX_CHECK(d == 0u);
        // Each block appears once, and after the block that dominates it.
        std::vector<size_t> seen(ir.blocks.size(), 0);
        for (size_t b : flow.order) ++seen[b];
        for (size_t s : seen) SX_CHECK(s == 1u);
    }

    // 2. A loop with a `continue`: one natural loop, the block that branches
    //    back as its latch, the block before the header as its preheader, and
    //    the header itself as the block it leaves from.
    {
        const std::vector<uint8_t> code = ContinueLoopCode();
        IrProgram ir;
        SX_CHECK(BuildsIr(code, ir));
        ControlFlow flow;
        SX_CHECK(AnalyzeControlFlow(ir, flow).ok());
        SX_CHECK(flow.loops.size() == 1u);
        const LoopRegion& loop = flow.loops[0];
        SX_CHECK(loop.depth == 1u);
        SX_CHECK(loop.parent == kNoBlock);
        SX_CHECK(loop.blocks.size() == 4u);
        SX_CHECK(loop.latches.size() == 1u);
        SX_CHECK(loop.preheader != kNoBlock);
        SX_CHECK(loop.Contains(loop.header));
        SX_CHECK(loop.Contains(loop.latches[0]));
        SX_CHECK(!loop.Contains(loop.preheader));
        SX_CHECK(std::find(loop.exits.begin(), loop.exits.end(), loop.header) != loop.exits.end());
        SX_CHECK(flow.depth[loop.header] == 1u);
        SX_CHECK(flow.depth[loop.preheader] == 0u);
        SX_CHECK(flow.InnermostLoop(loop.header) == &flow.loops[0]);
        SX_CHECK(flow.InnermostLoop(loop.preheader) == nullptr);
    }

    // 3. Two loops, one inside the other, with the inner one breaking out early.
    //    The outer loop's body covers the whole inner loop, the inner loop's
    //    parent is the outer one, and both of the inner loop's leaving blocks
    //    are named.
    {
        const std::vector<uint8_t> code = NestedLoopCode();
        IrProgram ir;
        SX_CHECK(BuildsIr(code, ir));
        ControlFlow flow;
        SX_CHECK(AnalyzeControlFlow(ir, flow).ok());
        SX_CHECK(flow.loops.size() == 2u);
        const LoopRegion* outer = nullptr;
        const LoopRegion* inner = nullptr;
        for (const auto& loop : flow.loops) {
            if (loop.depth == 2u) {
                inner = &loop;
            } else {
                outer = &loop;
            }
        }
        SX_CHECK(outer != nullptr && inner != nullptr);
        SX_CHECK(flow.Nests(*inner, *outer));
        SX_CHECK(!flow.Nests(*outer, *inner));
        SX_CHECK(inner->parent != kNoBlock);
        SX_CHECK(inner->blocks.size() < outer->blocks.size());
        // The inner loop leaves on its own condition and through its early
        // break, so two of its blocks hand control outside it.
        SX_CHECK(inner->exits.size() == 2u);
        for (size_t e : inner->exits) SX_CHECK(inner->Contains(e));
        SX_CHECK(outer->exits.size() == 1u);
        SX_CHECK(flow.depth[inner->header] == 2u);
        SX_CHECK(flow.depth[outer->header] == 1u);
        SX_CHECK(flow.InnermostLoop(inner->header) == inner);
        SX_CHECK(flow.InnermostLoop(outer->header) == outer);
    }

    // 4. A loop with two entries used to be refused.  The IR builder now
    //    duplicates the cycle once per extra entry so that the dominance-based
    //    structuring has one entry per loop (stage F25), and the program
    //    lowers to a module the validator accepts.
    {
        const std::vector<uint8_t> code = IrreducibleLoopCode();
        IrProgram ir;
        SX_CHECK(BuildsIr(code, ir));
        SX_CHECK(ir.irreducible_splits >= 1u);
        SX_CHECK(ir.blocks.size() > 3u);
        ControlFlow flow;
        SX_CHECK(AnalyzeControlFlow(ir, flow).ok());
        SX_CHECK(flow.irreducible_splits >= 1u);
        // Every block appears exactly once in the emission order, and the
        // duplicated copy is a block of its own.
        std::vector<size_t> seen(ir.blocks.size(), 0);
        for (size_t b : flow.order) ++seen[b];
        for (size_t s : seen) SX_CHECK(s == 1u);
        SX_CHECK(LiftValidates(code, "irreducible loop"));
    }

    // 5. A program that leaves through an `s_setpc_b64` with no bound at all is
    //    still not followed, and the refusal names the branch rather than
    //    returning a module that silently stops there.  A *bounded* one is
    //    followed: see the subroutine below.
    {
        Asm a;
        a.sop1(kSop1SetpcB64, 0u, 0u);
        IrProgram ir;
        SX_CHECK(BuildsIr(a.code, ir));
        ControlFlow flow;
        const blackwall::Status st = AnalyzeControlFlow(ir, flow);
        SX_CHECK(!st.ok());
        SX_CHECK(st.code == blackwall::StatusCode::UnsupportedFormat);
        SX_CHECK(Contains(st.message, "indirect"));
    }

    // 5b. A subroutine: the callee returns through the address the call saved,
    //     which is the one target its `s_setpc_b64` can reach.  The IR resolves
    //     that bound, the structuring follows the edge, and the lowering emits
    //     the dispatch as the branch the return really is.
    {
        const std::vector<uint8_t> code = SubroutineCallCode();
        IrProgram ir;
        SX_CHECK(BuildsIr(code, ir));
        size_t indirect = 0;
        for (const auto& block : ir.blocks) {
            if (block.exit.kind != Exit::Kind::Indirect) continue;
            ++indirect;
            SX_CHECK(block.exit.targets.size() == 1u);
            SX_CHECK(block.exit.targets[0] < ir.blocks.size());
        }
        SX_CHECK(indirect == 1u);
        ControlFlow flow;
        SX_CHECK(AnalyzeControlFlow(ir, flow).ok());
        // The return point is reached from the call and from the return.
        SX_CHECK(LiftValidates(code, "bounded s_setpc_b64 subroutine return"));
    }

    // 5c. An indirect call through `s_swappc_b64`: the target pair is a
    //     constant getpc pair plus a literal delta, so the decoder and the IR
    //     both bound the callee; the call writes the return address pair like
    //     `s_call_b64`, and the callee's `s_setpc_b64` returns through it.  The
    //     module differs from the zero destination the old fallback left.
    {
        const std::vector<uint8_t> code = SwappcCallCode();
        IrProgram ir;
        SX_CHECK(BuildsIr(code, ir));
        size_t call_exits = 0;
        size_t return_exits = 0;
        for (const auto& block : ir.blocks) {
            const std::string_view name =
                block.insts.back().machine.name
                    ? std::string_view(block.insts.back().machine.name)
                    : std::string_view{};
            if (name == "s_swappc_b64") {
                ++call_exits;
                SX_CHECK(block.exit.kind == Exit::Kind::Indirect);
                SX_CHECK(block.exit.targets.size() == 1u);
                SX_CHECK(block.exit.targets[0] < ir.blocks.size());
            } else if (name == "s_setpc_b64") {
                ++return_exits;
                SX_CHECK(block.exit.kind == Exit::Kind::Indirect);
                SX_CHECK(block.exit.targets.size() == 1u);
                SX_CHECK(block.exit.targets[0] < ir.blocks.size());
            }
        }
        SX_CHECK(call_exits == 1u);
        SX_CHECK(return_exits == 1u);
        ControlFlow flow;
        SX_CHECK(AnalyzeControlFlow(ir, flow).ok());

        const NativeProgram program = PixelProgram(code);
        std::vector<uint8_t> dxbc;
        LiftReport report{};
        SX_CHECK(LiftRdna2ToDxil(program, dxbc, UnoptimizedLift(), &report).ok());
        SX_CHECK(report.unsupported_opcodes.empty());
        SX_CHECK(ModuleValidates(dxbc, "s_swappc_b64 indirect call"));

        // The previous fallback left the destination pair at zero.
        Asm zero;
        zero.sop1(kSop1MovB32, 6u, Inline(0));
        zero.sop1(kSop1MovB32, 7u, Inline(0));
        zero.vop1(kVop1MovB32, 0u, 0x80u | 6u);
        zero.export_mrt0(0u, 0u);
        zero.stop();
        std::vector<uint8_t> zero_dxbc;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(zero.code), zero_dxbc, UnoptimizedLift()).ok());
        SX_CHECK(zero_dxbc != dxbc);

        LiftOptions strict{};
        strict.unsupported_opcode = LiftOptions::UnsupportedOpcode::kReject;
        std::vector<uint8_t> strict_dxbc;
        SX_CHECK(LiftRdna2ToDxil(program, strict_dxbc, strict).ok());
    }

    // 5d. An exception return through `s_rfe_b64`: its source pair is a
    //     constant getpc target, so the transfer leaves through the bounded
    //     indirect exit path and the target block is part of the module.  The
    //     form was refused in the IR before; the module differs from a zero
    //     return.
    {
        const std::vector<uint8_t> code = RfeExitCode();
        IrProgram ir;
        SX_CHECK(BuildsIr(code, ir));
        size_t rfe_exits = 0;
        for (const auto& block : ir.blocks) {
            const std::string_view name =
                block.insts.back().machine.name
                    ? std::string_view(block.insts.back().machine.name)
                    : std::string_view{};
            if (name != "s_rfe_b64") continue;
            ++rfe_exits;
            SX_CHECK(block.exit.kind == Exit::Kind::Indirect);
            SX_CHECK(block.exit.targets.size() == 1u);
            SX_CHECK(block.exit.targets[0] < ir.blocks.size());
        }
        SX_CHECK(rfe_exits == 1u);
        ControlFlow flow;
        SX_CHECK(AnalyzeControlFlow(ir, flow).ok());

        const NativeProgram program = PixelProgram(code);
        std::vector<uint8_t> dxbc;
        LiftReport report{};
        SX_CHECK(LiftRdna2ToDxil(program, dxbc, UnoptimizedLift(), &report).ok());
        SX_CHECK(report.unsupported_opcodes.empty());
        SX_CHECK(ModuleValidates(dxbc, "s_rfe_b64 control-flow exit"));

        Asm zero;
        zero.vop1(kVop1MovB32, 0u, Inline(0));
        zero.export_mrt0(0u, 0u);
        zero.stop();
        std::vector<uint8_t> zero_dxbc;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(zero.code), zero_dxbc, UnoptimizedLift()).ok());
        SX_CHECK(zero_dxbc != dxbc);

        LiftOptions strict{};
        strict.unsupported_opcode = LiftOptions::UnsupportedOpcode::kReject;
        std::vector<uint8_t> strict_dxbc;
        SX_CHECK(LiftRdna2ToDxil(program, strict_dxbc, strict).ok());
    }

    // 5e. Pixel helper lanes and discard: `s_wqm_b64` keeps the quad's lanes and
    //     the null export ends the lanes whose keep bit is clear.  Both spellings
    //     of the helper-lane model lower to a validated module, and the
    //     immediate-exit fallback is a different module from the inline one,
    //     because it emits the early exit the other one leaves to DXIL.
    {
        const std::vector<uint8_t> code = QuadWqmDiscardCode();
        SX_CHECK(LiftValidates(code, "s_wqm and pixel discard"));
        std::vector<uint8_t> inlined;
        std::vector<uint8_t> immediate_exit;
        LiftOptions inline_options{};
        inline_options.optimize = false;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(code), inlined, inline_options).ok());
        LiftOptions exit_options = inline_options;
        exit_options.quad_helper_lanes = LiftOptions::QuadHelperLanes::kImmediateExit;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(code), immediate_exit, exit_options).ok());
        SX_CHECK(inlined != immediate_exit);
        const blackwall::dxil::DxilValidationResult exit_check =
            blackwall::dxil::ValidateDxbcContainer(immediate_exit);
        if (exit_check.available) {
            SX_CHECK(exit_check.passed);
            ++validated_modules;
        }
        // The null export with the valid-mask bit is a discard; the same export
        // without it is not, and the two programs are otherwise identical.
        std::vector<uint8_t> no_mask;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(QuadWqmDiscardCode(false)), no_mask,
                                 inline_options)
                     .ok());
        SX_CHECK(inlined != no_mask);
    }

    // 6. The nested loop with its early break lowers to DXIL the validator
    //    accepts, and the same program always lowers to the same bytes.
    {
        const std::vector<uint8_t> code = NestedLoopCode();
        SX_CHECK(LiftValidates(code, "nested loop"));
        std::vector<uint8_t> first;
        std::vector<uint8_t> second;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(code), first).ok());
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(code), second).ok());
        SX_CHECK(first == second);
    }

    // 7. A nested divergent region lowers with the execution mask flowing
    //    through it, and the restore is what the code after it reads.  The two
    //    programs compared here have the same instructions and differ only in
    //    whether the restored mask goes back into EXEC or into a copy of it in
    //    another scalar register, so a lowering that kept one mask for the whole
    //    program would emit the same bytes for both.
    {
        const std::vector<uint8_t> to_exec = DivergentNestedCode(126u);   // EXEC
        const std::vector<uint8_t> to_other = DivergentNestedCode(11u);   // s11
        SX_CHECK(to_exec.size() == to_other.size());
        SX_CHECK(LiftValidates(to_exec, "nested divergent region, restored to EXEC"));
        SX_CHECK(LiftValidates(to_other, "nested divergent region, restored to an SGPR"));
        std::vector<uint8_t> restored_to_exec;
        std::vector<uint8_t> restored_to_unrelated_sgpr;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(to_exec), restored_to_exec, UnoptimizedLift()).ok());
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(to_other), restored_to_unrelated_sgpr, UnoptimizedLift())
                     .ok());
        SX_CHECK(restored_to_exec != restored_to_unrelated_sgpr);
    }

    // 7b. The save form's destination holds the mask the instruction found, not
    //     the operand it combined it with: restoring the saved copy and
    //     restoring the mask the wave already carried lower to the same module,
    //     and restoring the source operand does not.  A lowering that stored the
    //     operand in the destination would have the first two differ and the
    //     last one match.
    {
        const std::vector<uint8_t> from_saved = SaveExecMaskCode(10u);   // the save's dst
        const std::vector<uint8_t> from_pre = SaveExecMaskCode(1u);      // EXEC before it
        const std::vector<uint8_t> from_source = SaveExecMaskCode(0u);   // the operand
        SX_CHECK(from_saved.size() == from_pre.size());
        SX_CHECK(from_saved.size() == from_source.size());
        SX_CHECK(LiftValidates(from_saved, "save form restored from its destination"));
        SX_CHECK(LiftValidates(from_pre, "save form restored from the mask it found"));
        SX_CHECK(LiftValidates(from_source, "save form restored from its source operand"));
        std::vector<uint8_t> saved;
        std::vector<uint8_t> pre;
        std::vector<uint8_t> source;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(from_saved), saved, UnoptimizedLift()).ok());
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(from_pre), pre, UnoptimizedLift()).ok());
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(from_source), source, UnoptimizedLift()).ok());
        SX_CHECK(saved == pre);
        SX_CHECK(saved != source);
    }

    // 8. The simple loop with its `continue` lowers and validates too, so the
    //    back edge and the branch over the body both survive the structuring.
    {
        SX_CHECK(LiftValidates(ContinueLoopCode(), "loop with a continue"));
    }

    // 9. A pixel shader's descriptor-table index that may differ per lane is
    //    scalarized to the wave's first active lane for AMD's D3D12 runtime,
    //    unless the caller asks for the lane's own index (stage F25).
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto push_smem = [&](std::vector<uint8_t>& b, uint32_t op, uint32_t sdata,
                             uint32_t sbase, uint32_t soffset, uint32_t offset) {
            push_u32(b, (0x3Du << 26) | (op << 18) | (sdata << 6) | (sbase >> 1));
            push_u32(b, offset | (soffset << 25));
        };
        const uint32_t kNullSoffset = 0x7Fu;
        const uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);

        NativeProgram prog{};
        prog.stage = HwStage::Ps;
        prog.threads = {1u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 8;
        prog.sgprs = 16;
        RootLayoutEntry table{};
        table.root_type = 0u;
        table.base_register = 6u;
        table.user_sgprs = 2u;
        table.first_user_data_dword = 6u;
        table.root_slot = 1u;
        table.register_space = 2u;
        prog.layout.push_back(table);
        for (uint32_t lower = 0; lower < 2u; ++lower) {
            UsedResourceEntry srv{};
            srv.resource_type = 11u;
            srv.root_type = 0u;
            srv.lower_bound = lower;
            srv.descriptor_dwords = 4u;
            srv.first_user_data_dword = 6u;
            srv.root_slot = 1u;
            srv.value_type = 5u;
            srv.components = 1u;
            srv.register_space = 2u;
            prog.used.push_back(srv);
        }
        // s_load_dwordx4 s[8:11], s[6:7], s0: a descriptor fetched at a
        // run-time table offset.
        push_smem(prog.code, 0x002u, 8u, 6u, 0u, 0x0u);
        // buffer_load_dword v0, v0, s[8:11], 0 offen
        push_u32(prog.code, (0x38u << 26) | (0x00Cu << 18) | (1u << 12));
        push_u32(prog.code, (2u << 16) | (0u << 8) | 0u | (kNullSoffset << 24));
        // exp mrt0, v0, off, off, v0 done
        push_u32(prog.code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x1u);
        push_u32(prog.code, 0u);
        push_u32(prog.code, kEndpgm);

        LiftOptions scalarize{};
        scalarize.pixel_binding_handles = true;
        LiftOptions per_lane{};
        per_lane.pixel_binding_handles = true;
        per_lane.pixel_heap_index = LiftOptions::PixelHeapIndex::kPerLane;
        std::vector<uint8_t> scalarized;
        std::vector<uint8_t> lane_wise;
        ResourceBindings plan;
        SX_CHECK(LiftResourceBindings(prog, plan).ok());
        SX_CHECK(plan.metadata_driven);
        const DescriptorUse* use = plan.FindUse(ResourceClass::kSrv, 8u);
        SX_CHECK(use != nullptr && use->dynamic_index);
        SX_CHECK(LiftRdna2ToDxil(prog, scalarized, scalarize).ok());
        SX_CHECK(LiftRdna2ToDxil(prog, lane_wise, per_lane).ok());
        SX_CHECK(scalarized != lane_wise);
        // The scalarized module declares one more intrinsic and one more call
        // site than the per-lane one, because it reads the first active lane.
        SX_CHECK(scalarized.size() != lane_wise.size());
        for (const auto* module : {&scalarized, &lane_wise}) {
            const blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(*module);
            if (vr.available) {
                if (!vr.passed) {
                    std::cerr << "[test_rdna2_cfg] pixel heap index DXIL error: " << vr.error
                              << "\n";
                }
                SX_CHECK(vr.passed);
                ++validated_modules;
            }
        }
    }

    // 10. i354: every natural loop the structuring names has a real exit edge,
    //     because a loop whose carried value the optimizer folds - the header phi's
    //     back-edge incoming resolving to the phi itself - lowers to nothing but
    //     a back edge, and dxil.dll refuses that shape ("Loop must have break").
    //     The two programs below are the shapes that fold: a loop whose own
    //     condition is a constant, on its own and as the inner loop of a pair.
    //     Each is lifted with the fixpoint on, which is what folds the exit away,
    //     and the module the validator sees is the one after it.
    {
        const std::vector<uint8_t> folded = FoldedConditionLoopCode();
        const std::vector<uint8_t> nested = FoldedInnerLoopCode();
        const std::vector<uint8_t> self_latch = SelfLatchLoopCode();
        SX_CHECK(LiftValidates(folded, "a loop whose condition folds to a constant"));
        SX_CHECK(LiftValidates(nested, "a nested pair whose inner condition folds"));
        // The shape where the header block carries its own back edge: the guard
        // moves that block's terminator, so the counter's `+ 1` has to land in
        // the continuation and the back-edge phi has to name it.
        SX_CHECK(LiftValidates(self_latch, "a loop whose header is its own latch"));
        // The abort arm is a `Ret` in front of everything that writes the
        // signature, so it is checked in a second signature shape as well: a
        // compute kernel has no outputs to leave unwritten, and the module the
        // validator sees still has to be one.
        SX_CHECK(LiftValidates(ComputeProgram(ComputeFoldedLoopCode()),
                               "a compute kernel whose loop condition folds"));

        // The lift states what it did, so a caller that asked for the report is
        // not looking at a silent truncation (and only that caller: the fields
        // are not carried into ShaderTranslationResult): one loop bounded for the
        // first program, two for the nested pair, at the stage's own cap.
        LiftReport folded_report;
        LiftReport nested_report;
        std::vector<uint8_t> module;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(folded), module, LiftOptions{}, &folded_report).ok());
        SX_CHECK(folded_report.loop_guards == 1u);
        SX_CHECK(folded_report.loop_literal_exempt == 0u);
        // Compared against the policy's own answer, not the table's, so a run
        // that sets the startup override still sees what the emitter used.
        SX_CHECK(folded_report.loop_counter_cap > 0u);
        SX_CHECK(folded_report.loop_counter_cap ==
                 blackwall::rdna2::LoopCounterCap(HwStage::Ps));
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(nested), module, LiftOptions{}, &nested_report).ok());
        // Issue #527: the outer loop counts to a literal and is exempt; the
        // inner loop's counter is never advanced, so it stays capped.
        SX_CHECK(nested_report.loop_guards == 1u);
        SX_CHECK(nested_report.loop_literal_exempt == 1u);
        SX_CHECK(nested_report.loop_counter_cap ==
                 blackwall::rdna2::LoopCounterCap(HwStage::Ps));

        // A loop that leaves on a scalar compare of its counter against a
        // constant, with the counter advanced by a constant on the back edge,
        // is literal-counted and exempt from the cap (issue #527).
        LiftReport continue_report;
        std::vector<uint8_t> continue_module;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(ContinueLoopCode()), continue_module,
                                 LiftOptions{}, &continue_report)
                     .ok());
        SX_CHECK(continue_report.loop_guards == 0u);
        SX_CHECK(continue_report.loop_literal_exempt == 1u);
        SX_CHECK(ModuleValidates(continue_module, "a literal-counted loop"));
        LiftReport self_latch_report;
        std::vector<uint8_t> self_latch_module;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(self_latch), self_latch_module, LiftOptions{},
                                 &self_latch_report)
                     .ok());
        SX_CHECK(self_latch_report.loop_guards == 0u);
        SX_CHECK(self_latch_report.loop_literal_exempt == 1u);
        SX_CHECK(ModuleValidates(self_latch_module, "a literal-counted self-latch loop"));
        // A compare against a value that is not a constant is not a literal
        // count, so the loop keeps its guard.
        LiftReport non_literal_report;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(NonLiteralLoopCode()), module, LiftOptions{},
                                 &non_literal_report)
                     .ok());
        SX_CHECK(non_literal_report.loop_guards == 1u);
        SX_CHECK(non_literal_report.loop_literal_exempt == 0u);
        SX_CHECK(LiftValidates(NonLiteralLoopCode(), "a non-literal loop"));

        // Issue #527 finding 1: the exemption must prove its own termination.
        // Each shape below is a loop whose count is not proven (runtime entry,
        // start past the bound that exits only on wrap, huge literal bound,
        // bound past the pass cap) and must keep its stage-scaled guard.
        struct GuardedShape {
            const char* name;
            std::vector<uint8_t> code;
        };
        const std::vector<GuardedShape> guarded_shapes = {
            {"a runtime-initialised counter with a constant step and bound",
             RuntimeInitialisedLoopCode()},
            {"a literal start on the far side of the bound", LiteralFarSideLoopCode()},
            {"a huge literal bound", HugeLiteralBoundLoopCode()},
            {"a literal bound past the pass cap", LiteralPastBoundLoopCode()},
        };
        for (const GuardedShape& shape : guarded_shapes) {
            LiftReport guarded_report;
            std::vector<uint8_t> guarded_module;
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(shape.code), guarded_module,
                                     LiftOptions{}, &guarded_report)
                         .ok());
            if (guarded_report.loop_guards != 1u ||
                guarded_report.loop_literal_exempt != 0u) {
                std::cerr << "[test_rdna2_cfg] loop shape '" << shape.name
                          << "' should stay guarded\n";
                return 1;
            }
            SX_CHECK(ModuleValidates(guarded_module, shape.name));
        }
        // The same shape within the pass bound and one with a negative step
        // whose direction agrees with its compare are exempt.
        struct ExemptShape {
            const char* name;
            std::vector<uint8_t> code;
        };
        const std::vector<ExemptShape> exempt_shapes = {
            {"a literal count within the pass bound", LiteralWithinBoundLoopCode()},
            {"a negative step to the bound", NegativeStepLoopCode()},
        };
        for (const ExemptShape& shape : exempt_shapes) {
            LiftReport exempt_report;
            std::vector<uint8_t> exempt_module;
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(shape.code), exempt_module,
                                     LiftOptions{}, &exempt_report)
                         .ok());
            if (exempt_report.loop_guards != 0u || exempt_report.loop_literal_exempt != 1u) {
                std::cerr << "[test_rdna2_cfg] loop shape '" << shape.name
                          << "' should be exempt\n";
                return 1;
            }
            SX_CHECK(ModuleValidates(exempt_module, shape.name));
        }

        // Issue #527: the report and loop-shape switches are read fresh, are
        // part of the lift key, and leave the default lift unchanged.
        {
            const auto key_without = blackwall::rdna2::MakeLiftKey(
                PixelProgram(NonLiteralLoopCode()), LiftOptions{}, 0);
            SetEnvSwitch(blackwall::rdna2::kLoopReportEnvVar, "1");
            const auto key_report = blackwall::rdna2::MakeLiftKey(
                PixelProgram(NonLiteralLoopCode()), LiftOptions{}, 0);
            SetEnvSwitch(blackwall::rdna2::kLoopReportEnvVar, nullptr);
            SetEnvSwitch(blackwall::rdna2::kLoopShapeEnvVar, "1");
            const auto key_shape = blackwall::rdna2::MakeLiftKey(
                PixelProgram(NonLiteralLoopCode()), LiftOptions{}, 0);
            SetEnvSwitch(blackwall::rdna2::kLoopShapeEnvVar, nullptr);
            SetEnvSwitch("BLACKWALL_LOOP_COUNTER_CAP", "4096");
            const auto key_cap = blackwall::rdna2::MakeLiftKey(
                PixelProgram(NonLiteralLoopCode()), LiftOptions{}, 0);
            SetEnvSwitch("BLACKWALL_LOOP_COUNTER_CAP", nullptr);
            const auto key_after = blackwall::rdna2::MakeLiftKey(
                PixelProgram(NonLiteralLoopCode()), LiftOptions{}, 0);
            SX_CHECK(key_without.options_digest != key_report.options_digest);
            SX_CHECK(key_without.options_digest != key_shape.options_digest);
            SX_CHECK(key_without.options_digest != key_cap.options_digest);
            SX_CHECK(key_without.options_digest == key_after.options_digest);

            // Switch on: the loop-shape normalizer changes the module and the
            // result still validates.
            LiftOptions unoptimized = UnoptimizedLift();
            LiftReport shape_report;
            std::vector<uint8_t> shaped;
            SetEnvSwitch(blackwall::rdna2::kLoopShapeEnvVar, "1");
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(NonLiteralLoopCode()), shaped, unoptimized,
                                     &shape_report)
                         .ok());
            SetEnvSwitch(blackwall::rdna2::kLoopShapeEnvVar, nullptr);
            std::vector<uint8_t> plain;
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(NonLiteralLoopCode()), plain, unoptimized)
                         .ok());
            SX_CHECK(shaped != plain);
            SX_CHECK(ModuleValidates(shaped, "the loop-shape normalizer on"));
            SX_CHECK(ModuleValidates(plain, "the loop-shape normalizer off"));
            // The same switch over lifted modules with optimizer on: a counted
            // loop, a folded-condition loop and a self-latch loop keep
            // validating once the normalizer has rewritten their blocks.
            SetEnvSwitch(blackwall::rdna2::kLoopShapeEnvVar, "1");
            std::vector<uint8_t> shaped_counted;
            std::vector<uint8_t> shaped_folded;
            std::vector<uint8_t> shaped_self;
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(ContinueLoopCode()), shaped_counted).ok());
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(FoldedConditionLoopCode()), shaped_folded).ok());
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(SelfLatchLoopCode()), shaped_self).ok());
            SetEnvSwitch(blackwall::rdna2::kLoopShapeEnvVar, nullptr);
            SX_CHECK(ModuleValidates(shaped_counted, "shape switch on, counted loop"));
            SX_CHECK(ModuleValidates(shaped_folded, "shape switch on, folded loop"));
            SX_CHECK(ModuleValidates(shaped_self, "shape switch on, self-latch loop"));

            // Issue #527 finding 2: a hull module has two function bodies, the
            // entry and the patch constant function, each with its own return
            // blocks.  With BLACKWALL_LOOP_SHAPE=1 the normalizer must keep
            // each body's return block inside that body and the module must
            // still validate with dxil.dll.
            SetEnvSwitch(blackwall::rdna2::kLoopShapeEnvVar, "1");
            std::vector<uint8_t> shaped_hull;
            LiftReport hull_shape_report;
            SX_CHECK(LiftRdna2ToDxil(HullProgram(HullLoopCode()), shaped_hull, LiftOptions{},
                                     &hull_shape_report)
                         .ok());
            SetEnvSwitch(blackwall::rdna2::kLoopShapeEnvVar, nullptr);
            std::vector<uint8_t> plain_hull;
            SX_CHECK(LiftRdna2ToDxil(HullProgram(HullLoopCode()), plain_hull, LiftOptions{}).ok());
            SX_CHECK(shaped_hull != plain_hull);
            SX_CHECK(ModuleValidates(plain_hull, "hull loop, loop-shape switch off"));
            SX_CHECK(ModuleValidates(shaped_hull, "hull loop, loop-shape switch on"));

            // Report on: the host sink records the program and the module is
            // unchanged by the report.
            std::vector<uint8_t> reported;
            SetEnvSwitch(blackwall::rdna2::kLoopReportEnvVar, "1");
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(NonLiteralLoopCode()), reported,
                                     UnoptimizedLift())
                         .ok());
            SetEnvSwitch(blackwall::rdna2::kLoopReportEnvVar, nullptr);
            SX_CHECK(reported == plain);
            SX_CHECK(ModuleValidates(reported, "the loop report switch on"));
        }

        // The same bound on a compute kernel, at the compute stage's own cap: the
        // guard is emitted per stage, not once per lift.
        LiftReport compute_report;
        std::vector<uint8_t> compute_module;
        SX_CHECK(LiftRdna2ToDxil(ComputeProgram(ComputeFoldedLoopCode()), compute_module,
                                 LiftOptions{}, &compute_report)
                     .ok());
        SX_CHECK(compute_report.loop_guards == 1u);
        SX_CHECK(compute_report.loop_literal_exempt == 0u);
        SX_CHECK(compute_report.loop_counter_cap ==
                 blackwall::rdna2::LoopCounterCap(HwStage::Cs));
        // No stage ordering is asserted on the policy answer here: it applies the
        // startup override to every stage, so a run that sets the override answers
        // the same cap for Ps and Cs. The ordering is asserted on the table below,
        // which the override does not reach.

        // The cap table is per stage and ordered the way a loop's cost is: a
        // fragment program, which runs its loop once per pixel, is bounded
        // tighter than a compute kernel, which runs it once per thread, and every
        // stage is bounded at all.
        const uint32_t ps_cap = blackwall::rdna2::DefaultLoopCounterCap(HwStage::Ps);
        const uint32_t cs_cap = blackwall::rdna2::DefaultLoopCounterCap(HwStage::Cs);
        const uint32_t vs_cap = blackwall::rdna2::DefaultLoopCounterCap(HwStage::Vs);
        SX_CHECK(ps_cap > 0u && cs_cap > 0u && vs_cap > 0u);
        SX_CHECK(ps_cap < cs_cap);
        SX_CHECK(vs_cap < ps_cap);
        for (uint8_t s = 0; s <= static_cast<uint8_t>(HwStage::Library); ++s) {
            SX_CHECK(blackwall::rdna2::DefaultLoopCounterCap(static_cast<HwStage>(s)) > 0u);
        }

        // The override: a plain decimal number, and no answer for anything that
        // is not one, so a mistyped value keeps the stage's own cap instead of
        // removing the bound.  A value past the ceiling is capped, not obeyed.
        SX_CHECK(blackwall::rdna2::LoopCounterCapOverrideFromValue("4096") == 4096u);
        SX_CHECK(blackwall::rdna2::LoopCounterCapOverrideFromValue("1") == 1u);
        SX_CHECK(blackwall::rdna2::LoopCounterCapOverrideFromValue("") == 0u);
        SX_CHECK(blackwall::rdna2::LoopCounterCapOverrideFromValue(nullptr) == 0u);
        SX_CHECK(blackwall::rdna2::LoopCounterCapOverrideFromValue("0") == 0u);
        SX_CHECK(blackwall::rdna2::LoopCounterCapOverrideFromValue("-3") == 0u);
        SX_CHECK(blackwall::rdna2::LoopCounterCapOverrideFromValue(" 16") == 0u);
        SX_CHECK(blackwall::rdna2::LoopCounterCapOverrideFromValue("16k") == 0u);
        SX_CHECK(blackwall::rdna2::LoopCounterCapOverrideFromValue("abc") == 0u);
        SX_CHECK(blackwall::rdna2::LoopCounterCapOverrideFromValue("99999999999") ==
                 (1u << 24));
    }

    // 11. i354: the entry-edge phi wiring.  A program whose first block is also
    //     reached by an edge (a loop whose back edge lands on offset 0) keeps the
    //     state the program entered it with: the entry block's live-in registers
    //     get a phi whose entry incoming is the program input, and the module
    //     gives that edge a prologue block to name.  Class B: off by default
    //     behind BLACKWALL_LOOP_PHI_WIRING, read fresh per call.
    {
        using namespace blackwall::rdna2;
        // The switch: the exact value "1" and nothing else.
        SX_CHECK(EntryPhiWiringSwitchIsOn("1"));
        SX_CHECK(!EntryPhiWiringSwitchIsOn(""));
        SX_CHECK(!EntryPhiWiringSwitchIsOn(nullptr));
        SX_CHECK(!EntryPhiWiringSwitchIsOn("0"));
        SX_CHECK(!EntryPhiWiringSwitchIsOn("11"));
        SX_CHECK(!EntryPhiWiringSwitchIsOn(" 1"));
        SX_CHECK(!EntryPhiWiringSwitchIsOn("1 "));
        SX_CHECK(!EntryPhiWiringSwitchIsOn("true"));
        SetEntryPhiSwitch(nullptr);
        SX_CHECK(!EntryPhiWiringEnabled());
        SetEntryPhiSwitch("0");
        SX_CHECK(!EntryPhiWiringEnabled());
        SetEntryPhiSwitch("11");
        SX_CHECK(!EntryPhiWiringEnabled());
        SetEntryPhiSwitch(nullptr);

        // Switch off: a loop whose entry block has no predecessor is lifted byte
        // for byte as it was, whether the switch is unset, is some value that is
        // not "1", or is on.  The switch only reaches a program that needs the
        // entry edge.
        const std::vector<uint8_t> folded = FoldedConditionLoopCode();
        std::vector<uint8_t> unset_module, zero_module, on_module;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(folded), unset_module).ok());
        SetEntryPhiSwitch("0");
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(folded), zero_module).ok());
        SX_CHECK(zero_module == unset_module);
        SetEntryPhiSwitch("1");
        SX_CHECK(EntryPhiWiringEnabled());
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(folded), on_module).ok());
        SX_CHECK(on_module == unset_module);
        SX_CHECK(ModuleValidates(on_module, "the ordinary loop with the switch on"));

        // The two entry-header programs, the counter and the carried pair.
        const std::vector<uint8_t> counter_code = EntryHeaderLoopCode();
        const std::vector<uint8_t> pair_code = EntryHeaderPairCode();

        // Switch off: the defect the switch answers.  The entry block has one
        // predecessor, which the reverse postorder has not renamed yet, so the
        // live-in register's reads carry no value at all, and no phi exists to
        // hold the state the program entered with.
        SetEntryPhiSwitch(nullptr);
        {
            IrProgram ir;
            SX_CHECK(BuildSsaIr(counter_code.data(), counter_code.size(), false, 16, ir, 32).ok());
            SX_CHECK(!ir.blocks.empty() && ir.blocks[0].preds.size() == 1u);
            SX_CHECK(ir.blocks[0].phis.empty());
            SX_CHECK(ReadOf(ir.blocks[0].insts[0], 1u) == kNoValue);
        }

        // Switch on: the same program keeps an entry-edge phi for the register.
        // Its entry incoming is a program input, its one predecessor edge
        // carries the increment, and the read the compare uses is that phi, so
        // the loop's own exit is a real comparison again.
        SetEntryPhiSwitch("1");
        {
            IrProgram ir;
            SX_CHECK(BuildSsaIr(counter_code.data(), counter_code.size(), false, 16, ir, 32).ok());
            const Phi* phi = PhiOf(ir.blocks[0], Reg::S(1));
            SX_CHECK(phi != nullptr);
            SX_CHECK(phi->entry_arg != kNoValue);
            bool is_input = false;
            for (const auto& [reg, value] : ir.inputs) {
                if (reg == Reg::S(1) && value == phi->entry_arg) is_input = true;
            }
            SX_CHECK(is_input);
            SX_CHECK(phi->args.size() == 1u);
            // The back edge carries a value of its own, not the phi itself.
            SX_CHECK(phi->args[0] != phi->value);
            SX_CHECK(phi->args[0] != kNoValue);
            SX_CHECK(ReadOf(ir.blocks[0].insts[0], 1u) == phi->value);
        }
        {
            // The carried pair: both halves get an entry-edge phi, the pair's
            // two values and the two back-edge values are pairwise distinct,
            // and the compare reads both halves' phis.
            IrProgram ir;
            SX_CHECK(BuildSsaIr(pair_code.data(), pair_code.size(), false, 16, ir, 32).ok());
            const Phi* lo = PhiOf(ir.blocks[0], Reg::S(0));
            const Phi* hi = PhiOf(ir.blocks[0], Reg::S(1));
            SX_CHECK(lo != nullptr && hi != nullptr);
            SX_CHECK(lo->entry_arg != kNoValue && hi->entry_arg != kNoValue);
            SX_CHECK(lo->value != hi->value);
            SX_CHECK(lo->entry_arg != hi->entry_arg);
            SX_CHECK(lo->args.size() == 1u && hi->args.size() == 1u);
            SX_CHECK(lo->args[0] != hi->args[0]);
            SX_CHECK(lo->args[0] != lo->value && hi->args[0] != hi->value);
            // The compare (the third instruction of block 0, after the two
            // moves that write the mask) reads the phis.
            const IrInst& compare = ir.blocks[0].insts[2];
            SX_CHECK(ReadOf(compare, 0u) == lo->value);
            SX_CHECK(ReadOf(compare, 1u) == hi->value);
        }

        // The modules.  Switch off, the two entry-header programs are lifted
        // and kept as the baseline they are today; switch on, the same lifts
        // produce a distinct module that the validator accepts with the
        // optimizer off and with it on, and the loop the structuring names is
        // guarded with a real exit edge on the header.
        SetEntryPhiSwitch(nullptr);
        std::vector<uint8_t> counter_off, pair_off;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(counter_code), counter_off).ok());
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(pair_code), pair_off).ok());
        SetEntryPhiSwitch("1");
        std::vector<uint8_t> counter_on, pair_on;
        LiftReport counter_report{};
        LiftReport pair_report{};
        LiftOptions optimized{};
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(counter_code), counter_on, optimized,
                                 &counter_report)
                     .ok());
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(pair_code), pair_on, optimized, &pair_report)
                     .ok());
        SX_CHECK(counter_report.loop_guards == 1u);
        SX_CHECK(pair_report.loop_guards == 1u);
        SX_CHECK(counter_on != counter_off);
        SX_CHECK(pair_on != pair_off);
        SX_CHECK(ModuleValidates(counter_on, "the entry-header counter loop"));
        SX_CHECK(ModuleValidates(pair_on, "the entry-header pair loop"));

        // The same entry-header loop as a compute shader: the guard uses that
        // stage's own counter cap, and the module validates with its prologue.
        {
            LiftReport cs_report{};
            std::vector<uint8_t> cs_module;
            SX_CHECK(LiftRdna2ToDxil(ComputeProgram(EntryHeaderPairCode(false)), cs_module,
                                 optimized, &cs_report)
                         .ok());
            SX_CHECK(cs_report.loop_guards == 1u);
            SX_CHECK(cs_report.loop_counter_cap == DefaultLoopCounterCap(HwStage::Cs));
            SX_CHECK(cs_report.loop_counter_cap > pair_report.loop_counter_cap);
            SX_CHECK(ModuleValidates(cs_module, "the entry-header pair loop as compute"));
        }

        // The same two programs with the optimizer off: the module the
        // translator emits is valid on its own, before any fold.
        LiftOptions unoptimized{};
        unoptimized.optimize = false;
        std::vector<uint8_t> counter_plain, pair_plain;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(counter_code), counter_plain, unoptimized).ok());
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(pair_code), pair_plain, unoptimized).ok());
        SX_CHECK(counter_plain != counter_on);
        SX_CHECK(pair_plain != pair_on);
        SX_CHECK(ModuleValidates(counter_plain, "the entry-header counter loop, unoptimized"));
        SX_CHECK(ModuleValidates(pair_plain, "the entry-header pair loop, unoptimized"));

        // The switch is read fresh per call: leaving it on for the assertions
        // above and turning it off restores the baseline bytes exactly.
        SetEntryPhiSwitch(nullptr);
        std::vector<uint8_t> counter_restored;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(counter_code), counter_restored).ok());
        SX_CHECK(counter_restored == counter_off);
    }

    // 12. i512: switch-on validation of the placements the #510 tests did not
    //     cover.  A mesh program and a ray-query program whose first block is
    //     also a loop header get the prologue when BLACKWALL_LOOP_PHI_WIRING=1;
    //     their modules are read back to assert that the prologue is the module
    //     entry branching to guest block 0, that the mesh thread's read calls and
    //     the ray-query allocation still sit in guest block 0 (where the lifter
    //     emits them, not in the prologue), that the alloca placement rule holds
    //     (neither module carries a static alloca, and the check rejects any
    //     alloca outside the module entry block; the one static alloca the
    //     lifter emits is an amplification payload's, whose loop shape dxil.dll
    //     refuses for a return without DispatchMesh, not for the alloca), and
    //     that dxil.dll accepts each module with the optimizer on and off.
    {
        using namespace blackwall::rdna2;
        const LiftOptions optimized{};
        const LiftOptions unoptimized = UnoptimizedLift();

        // 12a. The mesh_thread module.  Switch off, the mesh thread's read calls
        //      and the mesh prologue are emitted into module block 0, and there
        //      is no prologue.
        const NativeProgram mesh_program = EntryHeaderMeshProgram();
        SetEntryPhiSwitch(nullptr);
        std::vector<uint8_t> mesh_off;
        SX_CHECK(LiftRdna2ToDxil(mesh_program, mesh_off, unoptimized).ok());
        LiftedLayout mesh_off_layout;
        SX_CHECK(ReadLiftedLayout(mesh_off, mesh_off_layout));
        SX_CHECK(!EntryIsPrologue(mesh_off_layout));
        SX_CHECK(BlockCalls(mesh_off_layout.blocks[0], "dx.op.flattenedThreadIdInGroup.i32"));
        SX_CHECK(BlockCalls(mesh_off_layout.blocks[0], "dx.op.setMeshOutputCounts"));
        SX_CHECK(!AnyAlloca(mesh_off_layout));

        // Switch on: prologue first, then guest block 0 with the mesh calls.
        SetEntryPhiSwitch("1");
        std::vector<uint8_t> mesh_on_plain, mesh_on_opt;
        LiftReport mesh_report{};
        SX_CHECK(LiftRdna2ToDxil(mesh_program, mesh_on_plain, unoptimized).ok());
        SX_CHECK(LiftRdna2ToDxil(mesh_program, mesh_on_opt, optimized, &mesh_report).ok());
        SX_CHECK(mesh_report.loop_guards == 1u);
        SX_CHECK(mesh_on_plain != mesh_off);
        LiftedLayout mesh_on_layout;
        SX_CHECK(ReadLiftedLayout(mesh_on_plain, mesh_on_layout));
        SX_CHECK(EntryIsPrologue(mesh_on_layout));
        SX_CHECK(mesh_on_layout.blocks.size() >= 2u);
        SX_CHECK(BlockCalls(mesh_on_layout.blocks[1], "dx.op.flattenedThreadIdInGroup.i32"));
        SX_CHECK(BlockCalls(mesh_on_layout.blocks[1], "dx.op.waveReadLaneFirst.i32"));
        SX_CHECK(BlockCalls(mesh_on_layout.blocks[1], "dx.op.waveGetLaneIndex"));
        SX_CHECK(BlockCalls(mesh_on_layout.blocks[1], "dx.op.setMeshOutputCounts"));
        SX_CHECK(BlockCalls(mesh_on_layout.blocks[1], "dx.op.emitIndices"));
        SX_CHECK(!mesh_on_layout.blocks[0].alloca);
        SX_CHECK(AllocasInModuleEntryOnly(mesh_on_layout));
        SX_CHECK(!AnyAlloca(mesh_on_layout));
        SX_CHECK(ModuleValidates(mesh_on_plain, "the entry-header mesh program, unoptimized"));
        SX_CHECK(ModuleValidates(mesh_on_opt, "the entry-header mesh program"));

        // 12b. The ray-query module.  Switch off, the one allocation sits in
        //      module block 0, which is guest block 0 with no prologue.
        const NativeProgram ray_program = EntryHeaderRayQueryProgram();
        SetEntryPhiSwitch(nullptr);
        std::vector<uint8_t> ray_off;
        SX_CHECK(LiftRdna2ToDxil(ray_program, ray_off, unoptimized).ok());
        LiftedLayout ray_off_layout;
        SX_CHECK(ReadLiftedLayout(ray_off, ray_off_layout));
        SX_CHECK(!EntryIsPrologue(ray_off_layout));
        SX_CHECK(BlockCalls(ray_off_layout.blocks[0], "dx.op.allocateRayQuery"));
        SX_CHECK(!AnyAlloca(ray_off_layout));

        // Switch on: the allocation stays in guest block 0, the block after the
        // prologue, and the traversal's own call is in a later block.
        SetEntryPhiSwitch("1");
        std::vector<uint8_t> ray_on_plain, ray_on_opt;
        LiftReport ray_report{};
        SX_CHECK(LiftRdna2ToDxil(ray_program, ray_on_plain, unoptimized).ok());
        SX_CHECK(LiftRdna2ToDxil(ray_program, ray_on_opt, optimized, &ray_report).ok());
        SX_CHECK(ray_report.ray_query_traversals == 1u);
        SX_CHECK(ray_report.loop_guards == 1u);
        SX_CHECK(ray_on_plain != ray_off);
        LiftedLayout ray_on_layout;
        SX_CHECK(ReadLiftedLayout(ray_on_plain, ray_on_layout));
        SX_CHECK(EntryIsPrologue(ray_on_layout));
        SX_CHECK(ray_on_layout.blocks.size() >= 2u);
        SX_CHECK(BlockCalls(ray_on_layout.blocks[1], "dx.op.allocateRayQuery"));
        SX_CHECK(!BlockCalls(ray_on_layout.blocks[1], "dx.op.rayQuery_TraceRayInline"));
        SX_CHECK(!ray_on_layout.blocks[0].alloca);
        SX_CHECK(AllocasInModuleEntryOnly(ray_on_layout));
        SX_CHECK(!AnyAlloca(ray_on_layout));
        SX_CHECK(ModuleValidates(ray_on_plain, "the entry-header ray-query program, unoptimized"));
        SX_CHECK(ModuleValidates(ray_on_opt, "the entry-header ray-query program"));

        // 12d. The recovered-reduction observation from the #510 review.  The
        //      exit-block accumulator rewrite replaces every incoming of the
        //      exit block's phi, which would include the prologue incoming if a
        //      recovered reduction's exit block were guest block 0.  It cannot
        //      be: the exit block is the latch branch's not-taken edge, whose
        //      offset is the instruction right after the latch, so its offset is
        //      above zero while guest block 0 holds offset 0, and a branch at the
        //      end of the program is refused ("Branch falls off end").  The
        //      shape below reaches the rewrite with a prologue present in the
        //      module (the reduction header is guest block 0, so it gets the
        //      entry edge and a prologue), and the assertions state both facts:
        //      the exit is not block 0, and the module validates.
        const std::vector<uint8_t> reduction_code = EntryHeaderReductionCode();
        SetEntryPhiSwitch("1");
        {
            IrProgram ir;
            SX_CHECK(BuildSsaIr(reduction_code.data(), reduction_code.size(), false, 16,
                                ir, 32).ok());
            ControlFlow flow;
            SX_CHECK(AnalyzeControlFlow(ir, flow).ok());
            MaskStructurisation masks;
            SX_CHECK(StructuriseMasks(ir, flow, masks).ok());
            WaveReductionReport reductions;
            SX_CHECK(RecoverWaveReductions(ir, flow, masks, reductions).ok());
            SX_CHECK(reductions.reductions.size() == 1u);
            const WaveReduction& recovery = reductions.reductions[0];
            SX_CHECK(recovery.header == 0u);
            SX_CHECK(recovery.exit != 0u);
            SX_CHECK(ir.blocks[recovery.exit].offset > 0u);
        }
        std::vector<uint8_t> reduction_plain, reduction_opt;
        LiftReport reduction_report{};
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(reduction_code), reduction_plain, unoptimized).ok());
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(reduction_code), reduction_opt, optimized,
                                 &reduction_report)
                     .ok());
        SX_CHECK(reduction_report.wave_reductions == 1u);
        LiftedLayout reduction_layout;
        SX_CHECK(ReadLiftedLayout(reduction_plain, reduction_layout));
        SX_CHECK(EntryIsPrologue(reduction_layout));
        SX_CHECK(ModuleValidates(reduction_plain,
                                 "the entry-header reduction loop, unoptimized"));
        SX_CHECK(ModuleValidates(reduction_opt, "the entry-header reduction loop"));

        // The switch is read fresh per call: turning it off again restores the
        // mesh baseline bytes exactly.
        SetEntryPhiSwitch(nullptr);
        std::vector<uint8_t> mesh_restored;
        SX_CHECK(LiftRdna2ToDxil(mesh_program, mesh_restored, unoptimized).ok());
        SX_CHECK(mesh_restored == mesh_off);
    }

    // 13. Issue #840: lane-mask-ended counted loops, the loop bound ahead of a
    //     group barrier and a side-entered loop tail copied per entry arm.
    {
        using namespace blackwall::rdna2;
        const LiftOptions optimized{};

        // 13a. A lane-mask-ended counted loop is exempt: the compare result is
        //      turned into a mask (the select spelling), the mask empties EXEC
        //      on the exit outcome and the back-edge branch leaves on it.  The
        //      lookup takes no stage, so the exemption is the same at every
        //      stage; the pixel and compute lifts below cover both ends of it.
        {
            const std::vector<uint8_t> code = LaneMaskCountedLoopCode();
            IrProgram ir;
            SX_CHECK(BuildsIr(code, ir));
            ControlFlow flow;
            SX_CHECK(AnalyzeControlFlow(ir, flow).ok());
            SX_CHECK(flow.loops.size() == 1u);
            SX_CHECK(LoopIsLiteralCounted(ir, flow.loops[0]));
            LiftReport report;
            std::vector<uint8_t> module;
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(code), module, optimized, &report).ok());
            SX_CHECK(report.loop_guards == 0u);
            SX_CHECK(report.loop_literal_exempt == 1u);
            SX_CHECK(ModuleValidates(module, "a lane-mask-ended counted loop"));
            LiftOptions unoptimized{};
            unoptimized.optimize = false;
            LiftReport plain_report;
            std::vector<uint8_t> plain_module;
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(code), plain_module, unoptimized,
                                     &plain_report)
                         .ok());
            SX_CHECK(plain_report.loop_guards == 0u);
            SX_CHECK(plain_report.loop_literal_exempt == 1u);
            SX_CHECK(ModuleValidates(plain_module,
                                     "a lane-mask-ended counted loop, unoptimized"));
        }

        // 13b. The arithmetic-mask spelling (`s_subb_u32 s2, 0, 0` turns SCC
        //      into the all-ones or zero mask) and the 64-lane mask with both
        //      EXEC dwords are exempt as well.
        {
            LiftReport report;
            std::vector<uint8_t> module;
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(LaneMaskArithmeticLoopCode()), module,
                                     optimized, &report)
                         .ok());
            SX_CHECK(report.loop_guards == 0u);
            SX_CHECK(report.loop_literal_exempt == 1u);
            SX_CHECK(ModuleValidates(module, "an arithmetic-mask-ended counted loop"));

            LiftReport addc_report;
            std::vector<uint8_t> addc_module;
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(LaneMaskAddcLoopCode()), addc_module,
                                     optimized, &addc_report)
                         .ok());
            SX_CHECK(addc_report.loop_guards == 0u);
            SX_CHECK(addc_report.loop_literal_exempt == 1u);
            SX_CHECK(ModuleValidates(addc_module, "an add-carry-mask-ended counted loop"));

            LiftReport wide_report;
            std::vector<uint8_t> wide_module;
            SX_CHECK(LiftRdna2ToDxil(Wave64ComputeProgram(LaneMaskWave64CountedLoopCode()),
                                     wide_module, optimized, &wide_report)
                         .ok());
            SX_CHECK(wide_report.loop_guards == 0u);
            SX_CHECK(wide_report.loop_literal_exempt == 1u);
            SX_CHECK(ModuleValidates(wide_module,
                                     "a wave64 lane-mask-ended counted loop"));
        }

        // 13c. A lane-mask loop whose compare cannot empty the mask stays
        //      capped, and the loop cap report names the exempt count beside
        //      the capped loop indices.
        {
            LiftReport report;
            std::vector<uint8_t> module;
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(LaneMaskNonCountedLoopCode()), module,
                                     optimized, &report)
                         .ok());
            SX_CHECK(report.loop_guards == 1u);
            SX_CHECK(report.loop_literal_exempt == 0u);
            SX_CHECK(ModuleValidates(module, "a non-counted lane-mask loop"));

            LiftReport unrelated_report;
            std::vector<uint8_t> unrelated_module;
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(LaneMaskUnrelatedLoopCode()),
                                     unrelated_module, optimized, &unrelated_report)
                         .ok());
            SX_CHECK(unrelated_report.loop_guards == 1u);
            SX_CHECK(unrelated_report.loop_literal_exempt == 0u);
            SX_CHECK(ModuleValidates(unrelated_module,
                                     "a lane-mask loop whose mask ignores its counter compare"));
            const std::string exempt_line =
                blackwall::FormatLoopCapReportLine(0x1122334455667788ull, {}, 1u);
            SX_CHECK(Contains(exempt_line, "loops none"));
            SX_CHECK(Contains(exempt_line, "exempt 1"));
            const std::string capped_line =
                blackwall::FormatLoopCapReportLine(0x1122334455667788ull, {2u}, 0u);
            SX_CHECK(Contains(capped_line, "loops 2"));
            SX_CHECK(Contains(capped_line, "exempt 0"));
        }

        // 13d. A guarded loop whose body holds a group barrier emits the loop
        //      bound ahead of the barrier: the increment appears before the
        //      barrier call in the emitted order, in the two-block shape and
        //      in the self-latch shape.
        {
            LiftReport report;
            std::vector<uint8_t> module;
            SX_CHECK(LiftRdna2ToDxil(ComputeProgram(BarrierLoopCode()), module, optimized,
                                     &report)
                         .ok());
            SX_CHECK(report.loop_guards == 1u);
            SX_CHECK(ModuleValidates(module, "a guarded loop with a barrier in its body"));
            LiftedLayout layout;
            SX_CHECK(ReadLiftedLayout(module, layout));
            SX_CHECK(AddBeforeBarrier(layout));

            LiftReport self_report;
            std::vector<uint8_t> self_module;
            SX_CHECK(LiftRdna2ToDxil(ComputeProgram(BarrierSelfLatchLoopCode()), self_module,
                                     optimized, &self_report)
                         .ok());
            SX_CHECK(self_report.loop_guards == 1u);
            SX_CHECK(ModuleValidates(self_module, "a guarded self-latch loop with a barrier"));
            LiftedLayout self_layout;
            SX_CHECK(ReadLiftedLayout(self_module, self_layout));
            SX_CHECK(AddBeforeBarrier(self_layout));
        }

        // 13e. A side-entered join tail inside a natural loop is copied once
        //      per entry arm: three entry arms give three tails, each with one
        //      predecessor, and the lifted module validates.
        {
            size_t join_offset = 0;
            const std::vector<uint8_t> code = SideEnteredTailLoopCode(&join_offset);
            IrProgram ir;
            SX_CHECK(BuildsIr(code, ir));
            const size_t before = ir.blocks.size();
            const size_t added = DuplicateSideEnteredLoopTails(ir);
            SX_CHECK(added == 2u);
            SX_CHECK(ir.blocks.size() == before + 2u);
            size_t tails = 0;
            for (const IrBlock& block : ir.blocks) {
                if (block.offset != join_offset) continue;
                ++tails;
                SX_CHECK(block.preds.size() == 1u);
            }
            SX_CHECK(tails == 3u);
            LiftReport report;
            std::vector<uint8_t> module;
            SX_CHECK(LiftRdna2ToDxil(PixelProgram(code), module, optimized, &report).ok());
            SX_CHECK(report.loop_guards == 0u);
            SX_CHECK(report.loop_literal_exempt == 1u);
            SX_CHECK(ModuleValidates(module, "a side-entered loop tail"));
        }
    }

    // 14. Issue #639: a wave-ending form in the middle of a block ends the block
    //     on a branch to the shared trap block, and the block's own exit edges go
    //     with it.  The program below has a trap in block B whose cbranch exit
    //     would reach D (taken) and J (not taken); J joins with a value from C as
    //     well and so carries a phi, and D is reachable only through B.  With the
    //     switch on, B ends at the trap, J's phi drops the edge from B, and D is
    //     not laid out at all because the writer emits only blocks reachable from
    //     the entry.  With the switch off the lift is the one it was, with both
    //     exports laid out.
    {
        using blackwall::rdna2::kShaderModeTrapsEnvVar;

        Asm a;
        a.sopc(kSopcCmpLtU32, 0u, Inline(2));  // scc = s0 < 2
        const Asm::Branch to_c = a.sopp(kSoppCbranchScc1);  // taken C, fallthrough B
        // Block B: the trap sits in the middle of the block.
        a.sopp_imm(kSoppTrap, 0u);
        a.sop1(kSop1MovB32, 4u, Inline(9));   // s4 = 9, never reached
        a.sop1(kSop1MovB32, 5u, Inline(3));   // s5 = 3, never reached
        const Asm::Branch to_d = a.sopp(kSoppCbranchScc1);  // taken D, fallthrough J
        // Block J: the join, reached from B's fallthrough and from C.
        const size_t join_offset = a.pc();
        a.vop1(kVop1MovB32, 0u, 4u);  // v0 = s4 (phi)
        a.vop1(kVop1MovB32, 1u, 5u);  // v1 = s5 (phi)
        a.export_mrt0(0u, 1u);
        a.stop();
        // Block C: the other predecessor of J.
        const size_t c_offset = a.pc();
        a.sop1(kSop1MovB32, 4u, Inline(2));
        a.sop1(kSop1MovB32, 5u, Inline(1));
        const Asm::Branch to_j = a.sopp(kSoppBranch);
        // Block D: only B's taken edge reached it.
        const size_t d_offset = a.pc();
        a.vop1(kVop1MovB32, 1u, Inline(7));
        a.export_mrt0(1u, 0u);
        a.stop();
        a.bind(to_c, c_offset);
        a.bind(to_d, d_offset);
        a.bind(to_j, join_offset);

        // The IR shape the test relies on: J has two predecessors and a phi, and
        // D is a block of its own.
        IrProgram ir;
        SX_CHECK(BuildsIr(a.code, ir));
        size_t join_block = ir.blocks.size();
        size_t d_block = ir.blocks.size();
        for (size_t i = 0; i < ir.blocks.size(); ++i) {
            if (ir.blocks[i].offset == join_offset) join_block = i;
            if (ir.blocks[i].offset == d_offset) d_block = i;
        }
        SX_CHECK(join_block < ir.blocks.size());
        SX_CHECK(d_block < ir.blocks.size());
        SX_CHECK(ir.blocks[join_block].preds.size() == 2u);
        SX_CHECK(!ir.blocks[join_block].phis.empty());

        const auto count_store_outputs = [](const LiftedLayout& layout) {
            size_t n = 0;
            for (const LiftedBlock& block : layout.blocks) {
                for (const std::string& call : block.calls) {
                    if (call == "dx.op.storeOutput.f32") ++n;
                }
            }
            return n;
        };

        // Switch off: the old lowering, both exports laid out and no trap count.
        SetEnvSwitch(kShaderModeTrapsEnvVar, nullptr);
        std::vector<uint8_t> off_dxbc;
        LiftReport off_report{};
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(a.code), off_dxbc, UnoptimizedLift(),
                                 &off_report)
                     .ok());
        SX_CHECK(off_report.unsupported_opcodes.empty());
        SX_CHECK(off_report.mid_block_traps == 0u);
        SX_CHECK(ModuleValidates(off_dxbc, "mid-block trap with the switch off"));
        LiftedLayout off_layout;
        SX_CHECK(ReadLiftedLayout(off_dxbc, off_layout));
        const size_t off_exports = count_store_outputs(off_layout);
        SX_CHECK(off_exports == 4u);

        // Switch on: the trap ends block B, J keeps only C's incoming edge and
        // D, reachable only from B, is not laid out.  The module validates
        // unoptimized and optimized, and differs from the old bytes.
        SetEnvSwitch(kShaderModeTrapsEnvVar, "1");
        std::vector<uint8_t> on_dxbc;
        LiftReport on_report{};
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(a.code), on_dxbc, UnoptimizedLift(),
                                 &on_report)
                     .ok());
        SX_CHECK(on_report.unsupported_opcodes.empty());
        SX_CHECK(on_report.mid_block_traps == 1u);
        SX_CHECK(ModuleValidates(on_dxbc, "mid-block trap, switch on, unoptimized"));
        SX_CHECK(on_dxbc != off_dxbc);
        LiftedLayout on_layout;
        SX_CHECK(ReadLiftedLayout(on_dxbc, on_layout));
        SX_CHECK(count_store_outputs(on_layout) == 2u);

        std::vector<uint8_t> on_opt_dxbc;
        LiftReport on_opt_report{};
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(a.code), on_opt_dxbc, LiftOptions{},
                                 &on_opt_report)
                     .ok());
        SX_CHECK(on_opt_report.mid_block_traps == 1u);
        SX_CHECK(ModuleValidates(on_opt_dxbc, "mid-block trap, switch on, optimized"));
        LiftedLayout on_opt_layout;
        SX_CHECK(ReadLiftedLayout(on_opt_dxbc, on_opt_layout));
        SX_CHECK(count_store_outputs(on_opt_layout) == 2u);

        // The switch is read fresh on every lift: turning it off restores the
        // old module bytes exactly.
        SetEnvSwitch(kShaderModeTrapsEnvVar, nullptr);
        std::vector<uint8_t> restored_dxbc;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(a.code), restored_dxbc, UnoptimizedLift()).ok());
        SX_CHECK(restored_dxbc == off_dxbc);
    }

    // 15. Issue #995: CFG and dataflow RT traversal site derivation and the
    //     structural checker.  32-bit and 64-bit synthetic loops are derived
    //     with and without an alpha-test body, the named refusal reasons are
    //     checked on malformed sites, and the opt-in lifter site gate refuses
    //     an unverified site cleanly while the default lowering is unchanged.
    {
        using namespace blackwall::rdna2;

        // 15a. A 32-bit inline BVH traversal loop without an alpha-test body.
        {
            const NativeProgram program = RtTraversalProgram(false, false, false, false);
            IrProgram ir;
            ControlFlow flow;
            SX_CHECK(BuildRtTraversal(program, ir, flow));
            std::vector<RtTraversalSite> sites;
            SX_CHECK(DeriveRtTraversalSites(ir, flow, sites).ok());
            SX_CHECK(sites.size() == 1u);
            const RtTraversalSite& site = sites[0];
            SX_CHECK(!site.bvh64);
            SX_CHECK(site.in_loop);
            SX_CHECK(site.loop_header != kNoBlock);
            SX_CHECK(site.entry_block == site.loop_header);
            SX_CHECK(site.loop_blocks == site.body_blocks);
            SX_CHECK(site.loop_blocks.size() == 2u);
            SX_CHECK(site.loop_latches.size() == 1u);
            SX_CHECK(site.exit_blocks.size() == 1u);
            SX_CHECK(site.exit_block == site.exit_blocks[0]);
            SX_CHECK(site.ray_parameter_registers.size() == 11u);
            SX_CHECK(site.ray_parameters.size() == 11u);
            SX_CHECK(site.ray_parameters[0].role == RtRayParameterRole::kRayFlags);
            SX_CHECK(site.ray_parameters[1].role == RtRayParameterRole::kOriginX);
            SX_CHECK(site.ray_parameters[4].role == RtRayParameterRole::kTMax);
            SX_CHECK(site.ray_parameters[5].role == RtRayParameterRole::kDirectionX);
            SX_CHECK(site.ray_parameters[8].role == RtRayParameterRole::kRayMask);
            SX_CHECK(site.ray_flags.has_value() && *site.ray_flags == 0u);
            SX_CHECK(site.ray_mask.has_value() && *site.ray_mask == 0xFFFFFFFFu);
            SX_CHECK(site.ray_flags_register == Reg::V(8u));
            SX_CHECK(site.ray_mask_register == Reg::V(16u));
            SX_CHECK(site.structure_view == Reg::S(16u));
            SX_CHECK(site.structure_view_dwords == 8u);
            SX_CHECK(site.structure_loads.size() == 1u);
            SX_CHECK(!site.structure_loads[0].root_pointer);
            SX_CHECK(site.structure_memory_reads.size() == 1u);
            SX_CHECK(site.body_memory_reads.empty());
            SX_CHECK(!site.has_alpha_test);
            SX_CHECK(site.alpha_test_blocks.empty());
            SX_CHECK(site.committed_outputs.size() == 4u);
            SX_CHECK(site.committed_outputs[0].meaning ==
                     RtCommittedMeaning::kCommittedStatus);
            SX_CHECK(site.committed_outputs[1].meaning ==
                     RtCommittedMeaning::kCommittedRayT);
            SX_CHECK(site.committed_outputs[2].meaning ==
                     RtCommittedMeaning::kCommittedBaryU);
            SX_CHECK(site.committed_outputs[3].meaning ==
                     RtCommittedMeaning::kCommittedBaryV);
            SX_CHECK(site.committed_outputs[0].reg == Reg::V(4u));
            SX_CHECK(site.committed_outputs[3].reg == Reg::V(7u));
            SX_CHECK(site.committed_outputs[0].value != kNoValue);
            SX_CHECK(std::string(RtTraversalRefusalName(RtTraversalRefusal::kNone)) == "none");
            SX_CHECK(std::string(RtCommittedMeaningName(
                                     RtCommittedMeaning::kCommittedBaryU)) ==
                     "committed-bary-u");
            std::string detail;
            SX_CHECK(CheckRtTraversalSite(ir, flow, site, &detail) ==
                     RtTraversalRefusal::kNone);
            SX_CHECK(detail.empty());
            SX_CHECK(CheckAllRtTraversalSites(ir, flow, sites, &detail) ==
                     RtTraversalRefusal::kNone);
            RtTraversalChecker checker(ir, flow);
            SX_CHECK(checker.Check(site, &detail) == RtTraversalRefusal::kNone);
        }

        // 15a2. The 32-bit loop with an alpha-test body.
        {
            const NativeProgram program = RtTraversalProgram(false, true, false, false);
            IrProgram ir;
            ControlFlow flow;
            SX_CHECK(BuildRtTraversal(program, ir, flow));
            std::vector<RtTraversalSite> sites;
            SX_CHECK(DeriveRtTraversalSites(ir, flow, sites).ok());
            SX_CHECK(sites.size() == 1u);
            SX_CHECK(sites[0].has_alpha_test);
            SX_CHECK(sites[0].body_memory_reads.size() == 1u);
            SX_CHECK(sites[0].alpha_test_blocks.size() == 1u);
            SX_CHECK(sites[0].structure_memory_reads.size() == 1u);
            std::string detail;
            SX_CHECK(CheckRtTraversalSite(ir, flow, sites[0], &detail) ==
                     RtTraversalRefusal::kNone);
        }

        // 15b. A 64-bit loop with an alpha-test body and an in-body read
        //      through the structure view base.
        {
            const NativeProgram program = RtTraversalProgram(true, true, true, false);
            IrProgram ir;
            ControlFlow flow;
            SX_CHECK(BuildRtTraversal(program, ir, flow));
            std::vector<RtTraversalSite> sites;
            SX_CHECK(DeriveRtTraversalSites(ir, flow, sites).ok());
            SX_CHECK(sites.size() == 1u);
            const RtTraversalSite& site = sites[0];
            SX_CHECK(site.bvh64);
            SX_CHECK(site.in_loop);
            SX_CHECK(site.ray_parameter_registers.size() == 12u);
            SX_CHECK(site.ray_parameters[10].role == RtRayParameterRole::kRootPointerLow);
            SX_CHECK(site.ray_parameters[11].role == RtRayParameterRole::kRootPointerHigh);
            SX_CHECK(site.root_pointer == Reg::V(18u));
            SX_CHECK(site.root_pointer_dwords == 2u);
            SX_CHECK(site.structure_loads.size() == 2u);
            size_t view_loads = 0;
            size_t root_loads = 0;
            for (const RtStructureLoad& load : site.structure_loads) {
                if (load.root_pointer) {
                    ++root_loads;
                } else {
                    ++view_loads;
                }
            }
            SX_CHECK(view_loads == 1u);
            SX_CHECK(root_loads == 1u);
            SX_CHECK(site.structure_memory_reads.size() == 3u);
            SX_CHECK(site.body_memory_reads.size() == 1u);
            SX_CHECK(site.has_alpha_test);
            SX_CHECK(site.alpha_test_blocks.size() == 1u);
            SX_CHECK(site.ray_flags.has_value() && *site.ray_flags == 0u);
            SX_CHECK(site.ray_mask.has_value() && *site.ray_mask == 0xFFFFFFFFu);
            std::string detail;
            SX_CHECK(CheckRtTraversalSite(ir, flow, site, &detail) ==
                     RtTraversalRefusal::kNone);

            // Malformed copies are refused with their named reasons.
            RtTraversalSite bad = site;
            bad.intersect_block = ir.blocks.size();
            bad.intersect_offset = 0u;
            SX_CHECK(CheckRtTraversalSite(ir, flow, bad, &detail) ==
                     RtTraversalRefusal::kIntersectNotFound);
            SX_CHECK(detail.find(RtTraversalRefusalName(
                                     RtTraversalRefusal::kIntersectNotFound)) !=
                     std::string::npos);

            bad = site;
            bad.loop_latches.clear();
            SX_CHECK(CheckRtTraversalSite(ir, flow, bad, &detail) ==
                     RtTraversalRefusal::kOpenLoop);

            bad = site;
            bad.loop_blocks.pop_back();
            SX_CHECK(CheckRtTraversalSite(ir, flow, bad, &detail) ==
                     RtTraversalRefusal::kBodyClosure);

            bad = site;
            bad.body_blocks.pop_back();
            SX_CHECK(CheckRtTraversalSite(ir, flow, bad, &detail) ==
                     RtTraversalRefusal::kBodyClosure);

            bad = site;
            bad.exit_blocks.clear();
            bad.exit_block = kNoBlock;
            SX_CHECK(CheckRtTraversalSite(ir, flow, bad, &detail) ==
                     RtTraversalRefusal::kOpenLoop);

            bad = site;
            bad.structure_loads.clear();
            SX_CHECK(CheckRtTraversalSite(ir, flow, bad, &detail) ==
                     RtTraversalRefusal::kStructureViewMissing);

            bad = site;
            for (auto it = bad.structure_loads.begin(); it != bad.structure_loads.end(); ++it) {
                if (it->root_pointer) {
                    bad.structure_loads.erase(it);
                    break;
                }
            }
            SX_CHECK(CheckRtTraversalSite(ir, flow, bad, &detail) ==
                     RtTraversalRefusal::kRootPointerMissing);

            bad = site;
            bad.structure_memory_reads.pop_back();
            SX_CHECK(CheckRtTraversalSite(ir, flow, bad, &detail) ==
                     RtTraversalRefusal::kUnlistedStructureRead);

            bad = site;
            bad.ray_parameters[1].role = RtRayParameterRole::kOpaque;
            SX_CHECK(CheckRtTraversalSite(ir, flow, bad, &detail) ==
                     RtTraversalRefusal::kRayParameterMismatch);

            bad = site;
            bad.ray_flags.reset();
            SX_CHECK(CheckRtTraversalSite(ir, flow, bad, &detail) ==
                     RtTraversalRefusal::kRayParameterMismatch);

            bad = site;
            bad.committed_outputs[1].meaning = RtCommittedMeaning::kUnknown;
            SX_CHECK(CheckRtTraversalSite(ir, flow, bad, &detail) ==
                     RtTraversalRefusal::kCommittedOutputMismatch);

            std::vector<RtTraversalSite> many = sites;
            many[0].committed_outputs[0].meaning = RtCommittedMeaning::kUnknown;
            SX_CHECK(CheckAllRtTraversalSites(ir, flow, many, &detail) ==
                     RtTraversalRefusal::kCommittedOutputMismatch);
        }

        // 15c. A lane mask written in the body and read outside it is refused.
        {
            const NativeProgram program = RtTraversalProgram(false, false, false, true);
            IrProgram ir;
            ControlFlow flow;
            SX_CHECK(BuildRtTraversal(program, ir, flow));
            std::vector<RtTraversalSite> sites;
            SX_CHECK(DeriveRtTraversalSites(ir, flow, sites).ok());
            SX_CHECK(sites.size() == 1u);
            std::string detail;
            SX_CHECK(CheckRtTraversalSite(ir, flow, sites[0], &detail) ==
                     RtTraversalRefusal::kLaneClosure);
            SX_CHECK(detail.find(RtTraversalRefusalName(
                                     RtTraversalRefusal::kLaneClosure)) !=
                     std::string::npos);
            SX_CHECK(CheckAllRtTraversalSites(ir, flow, sites, &detail) ==
                     RtTraversalRefusal::kLaneClosure);
        }

        // 15d. The opt-in lifter gate: default off keeps the historical
        //      RayQuery lowering; on a valid site the gate substitutes; on a
        //      site without a structure view load it refuses with the named
        //      reason and emits no allocateRayQuery.
        {
            const NativeProgram valid = RtTraversalProgram(false, false, false, false);
            std::vector<uint8_t> off_dxbc;
            LiftReport off_report{};
            LiftOptions off_options = UnoptimizedLift();
            SX_CHECK(LiftRdna2ToDxil(valid, off_dxbc, off_options, &off_report).ok());
            SX_CHECK(off_report.ray_query_traversals == 1u);
            SX_CHECK(off_report.ray_query_site_refusals == 0u);
            SX_CHECK(off_report.ray_query_site_refusal_reason.empty());

            LiftOptions on_options = off_options;
            on_options.ray_query_site_gate = true;
            std::vector<uint8_t> on_dxbc;
            LiftReport on_report{};
            SX_CHECK(LiftRdna2ToDxil(valid, on_dxbc, on_options, &on_report).ok());
            SX_CHECK(on_report.ray_query_traversals == 1u);
            SX_CHECK(on_report.ray_query_site_refusals == 0u);
            SX_CHECK(on_dxbc == off_dxbc);
            LiftedLayout on_layout;
            SX_CHECK(ReadLiftedLayout(on_dxbc, on_layout));
            bool has_allocate = false;
            for (const LiftedBlock& block : on_layout.blocks) {
                if (BlockCalls(block, "dx.op.allocateRayQuery")) has_allocate = true;
            }
            SX_CHECK(has_allocate);

            const NativeProgram bad = RtTraversalProgram(false, false, false, false,
                                                         /*with_view_load=*/false);
            std::vector<uint8_t> bad_off_dxbc;
            LiftReport bad_off_report{};
            SX_CHECK(LiftRdna2ToDxil(bad, bad_off_dxbc, off_options, &bad_off_report).ok());
            SX_CHECK(bad_off_report.ray_query_traversals == 1u);
            SX_CHECK(bad_off_report.ray_query_site_refusals == 0u);

            std::vector<uint8_t> bad_on_dxbc;
            LiftReport bad_on_report{};
            SX_CHECK(LiftRdna2ToDxil(bad, bad_on_dxbc, on_options, &bad_on_report).ok());
            SX_CHECK(bad_on_report.ray_query_traversals == 0u);
            SX_CHECK(bad_on_report.ray_query_site_refusals == 1u);
            SX_CHECK(bad_on_report.ray_query_site_refusal_reason.find(
                         RtTraversalRefusalName(RtTraversalRefusal::kStructureViewMissing)) !=
                     std::string::npos);
            LiftedLayout bad_on_layout;
            SX_CHECK(ReadLiftedLayout(bad_on_dxbc, bad_on_layout));
            bool bad_has_allocate = false;
            for (const LiftedBlock& block : bad_on_layout.blocks) {
                if (BlockCalls(block, "dx.op.allocateRayQuery")) bad_has_allocate = true;
            }
            SX_CHECK(!bad_has_allocate);
            SX_CHECK(LiftOptionsDigest(valid, on_options, kLiftPassAbiVersion) !=
                     LiftOptionsDigest(valid, off_options, kLiftPassAbiVersion));
        }
    }

    std::cout << "[PASS] test_rdna2_cfg (CFG structuring, irreducible loops, bounded "
              << "s_setpc_b64 returns, quad helper lanes and discard, pixel heap-index "
              << "scalarization, bounded loop counters with a real exit edge on every "
              << "natural loop the structuring names, lane-mask-ended counted loops, the "
              << "bound ahead of a group barrier, side-entered loop tails, entry-edge "
              << "phi wiring and mid-block trap exits behind their switches; "
              << validated_modules << " modules checked by dxil.dll)\n";
    return 0;
}
