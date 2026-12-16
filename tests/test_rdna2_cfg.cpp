// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Control-flow structuring (Stage B3): the dominator, the natural loops and the
// nesting the lifter emits from, the refusal a graph it cannot follow earns, and
// the DXIL module a nested loop and a nested divergent region lower to.

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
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
constexpr uint32_t kSoppCbranchVccnz = 0x007;
constexpr uint32_t kSoppCbranchExecz = 0x008;
constexpr uint32_t kSoppCbranchExecnz = 0x009;
constexpr uint32_t kSop1MovB32 = 0x003;
constexpr uint32_t kSop1AndSaveexecB32 = 0x03C;
constexpr uint32_t kSop1SetpcB64 = 0x020;
constexpr uint32_t kSopcCmpEqU32 = 0x006;
constexpr uint32_t kSopcCmpLtU32 = 0x00A;
constexpr uint32_t kSopcCmpLgU64 = 0x013;
constexpr uint32_t kSop2AddU32 = 0x000;
constexpr uint32_t kSop2AddI32 = 0x002;
constexpr uint32_t kSop2AddcU32 = 0x004;
constexpr uint32_t kSop2AndB32 = 0x00E;
constexpr uint32_t kVop1MovB32 = 0x001;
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
    void sop2(uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x2u << 30) | (op << 23) | (sdst << 16) | (ssrc1 << 8) | ssrc0);
    }
    void vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst << 17) | (op << 9) | src0);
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
    const size_t exit = a.pc();
    a.export_mrt0(0u, 0u);                    // exp mrt0, v0, v0
    a.stop();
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
#if defined(_MSC_VER)
    _putenv_s(blackwall::rdna2::kEntryPhiWiringEnvVar, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(blackwall::rdna2::kEntryPhiWiringEnvVar);
    } else {
        setenv(blackwall::rdna2::kEntryPhiWiringEnvVar, value, 1);
    }
#endif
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

    // 5c. Pixel helper lanes and discard: `s_wqm_b64` keeps the quad's lanes and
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
        // Compared against the policy's own answer, not the table's, so a run
        // that sets the startup override still sees what the emitter used.
        SX_CHECK(folded_report.loop_counter_cap > 0u);
        SX_CHECK(folded_report.loop_counter_cap ==
                 blackwall::rdna2::LoopCounterCap(HwStage::Ps));
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(nested), module, LiftOptions{}, &nested_report).ok());
        SX_CHECK(nested_report.loop_guards == 2u);
        SX_CHECK(nested_report.loop_counter_cap ==
                 blackwall::rdna2::LoopCounterCap(HwStage::Ps));

        // A loop that leaves on its own condition is bounded as well: the guard
        // is not a repair for the folded shapes alone, it is the edge every
        // natural loop the structuring names carries.
        LiftReport continue_report;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(ContinueLoopCode()), module, LiftOptions{},
                                 &continue_report)
                     .ok());
        SX_CHECK(continue_report.loop_guards == 1u);
        LiftReport self_latch_report;
        SX_CHECK(LiftRdna2ToDxil(PixelProgram(self_latch), module, LiftOptions{},
                                 &self_latch_report)
                     .ok());
        SX_CHECK(self_latch_report.loop_guards == 1u);

        // The same bound on a compute kernel, at the compute stage's own cap: the
        // guard is emitted per stage, not once per lift.
        LiftReport compute_report;
        std::vector<uint8_t> compute_module;
        SX_CHECK(LiftRdna2ToDxil(ComputeProgram(ComputeFoldedLoopCode()), compute_module,
                                 LiftOptions{}, &compute_report)
                     .ok());
        SX_CHECK(compute_report.loop_guards == 1u);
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

    std::cout << "[PASS] test_rdna2_cfg (CFG structuring, irreducible loops, bounded "
              << "s_setpc_b64 returns, quad helper lanes and discard, pixel heap-index "
              << "scalarization, bounded loop counters with a real exit edge on every "
              << "natural loop the structuring names, entry-edge phi wiring behind its "
              << "switch; "
              << validated_modules << " modules checked by dxil.dll)\n";
    return 0;
}
