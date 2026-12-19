// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage F45: the execution mask as a canonical boolean function, the whole-wave
// reduction loops a console program writes, and the loops a wave32 host can run
// without a barrier.
//
// Three things are checked, and each is checked twice: the rule itself against a
// hand-computed answer, and the module the lift emits against the real
// `dxil.dll` validator.
//
//   * The BDD table (`rdna2_bdd.h`) is the canonical form the mask proofs rest
//     on, so the first block checks that it is one: two spellings of the same
//     function are one node, the identities reduce to a terminal, the cofactor
//     is a smaller function and the support is exactly the variables that
//     matter.  A lane set built out of lanes 0-31 is the shape the wave32
//     analysis reads, so a mask that names no lane above 31 is a mask a 32-lane
//     host wave can hold exactly.
//   * The mask structurisation (`StructuriseMasks`) decides a branch before the
//     wave runs, and the lowering then emits the constant instead of the mask
//     test.  The negative control is the same program with a mask a compare
//     narrows: nothing is provable there, and no branch is decided.
//   * A whole-wave reduction loop is lowered onto `dx.op.waveActiveOp` /
//     `dx.op.waveActiveBit` instead of iterating, and a loop whose lanes are
//     independent of each other drops the barrier a 64-lane program emulated as
//     two 32-lane host waves would otherwise carry.  The negative controls are a
//     loop that writes the group's shared block (the barrier stays) and a
//     reduction loop in the emulation (nothing is collapsed, because the
//     intrinsic would reduce each half on its own).

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_bdd.h"
#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/rdna2_wave.h"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_bdd_wave] FAILED: " #cond                 \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

using blackwall::StatusCode;
using blackwall::rdna2::AnalyzeControlFlow;
using blackwall::rdna2::AnalyzeLaneIndependence;
using blackwall::rdna2::BddOp;
using blackwall::rdna2::BddTable;
using blackwall::rdna2::BuildSsaIr;
using blackwall::rdna2::ControlFlow;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::IrProgram;
using blackwall::rdna2::LaneIndependenceReport;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::MaskBranchProof;
using blackwall::rdna2::MaskState;
using blackwall::rdna2::MaskStructurisation;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::RecoverWaveReductions;
using blackwall::rdna2::StructuriseMasks;
using blackwall::rdna2::WaveReductionReport;

// --- Encoding -------------------------------------------------------------

// SOPP.
constexpr uint32_t kSoppEndpgm = 0x001;
constexpr uint32_t kSoppBranch = 0x002;
constexpr uint32_t kSoppCbranchScc0 = 0x004;
constexpr uint32_t kSoppCbranchScc1 = 0x005;
constexpr uint32_t kSoppCbranchExecz = 0x008;
constexpr uint32_t kSoppCbranchExecnz = 0x009;
// SOP1.
constexpr uint32_t kSop1MovB32 = 0x003;
constexpr uint32_t kSop1MovB64 = 0x004;
constexpr uint32_t kSop1AndSaveexecB64 = 0x024;
constexpr uint32_t kSop1OrSaveexecB64 = 0x025;
constexpr uint32_t kSop1QuadmaskB32 = 0x02C;
constexpr uint32_t kSop1QuadmaskB64 = 0x02D;
// SOP2.
constexpr uint32_t kSop2AddI32 = 0x002;
// SOPC.
constexpr uint32_t kSopcCmpLtU32 = 0x00A;
// VOP1.
constexpr uint32_t kVop1MovB32 = 0x001;
// VOP2.
constexpr uint32_t kVop2AddF32 = 0x003;
constexpr uint32_t kVop2OrB32 = 0x01C;
// DS.
constexpr uint32_t kDsWriteB32 = 0x00D;

// The inline constants: 128 + n is the integer n, so 128 is zero, 160 is 32
// and 193 is -1 (the mask that enables a whole wave).
constexpr uint32_t Inline(uint32_t n) { return 128u + n; }
constexpr uint32_t kInlineNegOne = 193;
// The operand encoding the decoder reads: an SGPR is its own number, a VGPR is
// 256 plus its number, and 128 to 208 are the inline constants.
constexpr uint32_t Sgpr(uint32_t r) { return r; }
constexpr uint32_t Vgpr(uint32_t r) { return 256u + r; }

struct Asm {
    std::vector<uint8_t> code;

    size_t pc() const { return code.size(); }

    void word(uint32_t w) {
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
    }
    void sop1(uint32_t op, uint32_t sdst, uint32_t ssrc0) {
        word((0x17Du << 23) | (sdst << 16) | (op << 8) | (ssrc0 & 0xFFu));
    }
    void sop2(uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1) {
        word(0x80000000u | (op << 23) | (sdst << 16) | ((ssrc1 & 0xFFu) << 8) |
             (ssrc0 & 0xFFu));
    }
    void sopc(uint32_t op, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x17Eu << 23) | (op << 16) | ((ssrc1 & 0xFFu) << 8) | (ssrc0 & 0xFFu));
    }
    void vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst << 17) | (op << 9) | (src0 & 0x1FFu));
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
    /// `ds_write_b32 vaddr, vdata`: the group's shared block, which is what a
    /// barrier inside a loop separates.
    void ds_write(uint32_t addr, uint32_t data) {
        word((0x36u << 26) | (kDsWriteB32 << 18));
        word((data << 8) | (addr & 0xFFu));
    }
    /// A store of a dword into the spill arena: the observable sink every
    /// program below ends with, so the value it computed is not dead.
    void scratch_store(uint32_t vreg, uint32_t offset) {
        word((0x37u << 26) | (1u << 14) | (0x01Cu << 18) | (offset & 0xFFFu));
        word((4u << 16) | (static_cast<uint32_t>(vreg) << 8));
    }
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
    void stop() { word((0x17Fu << 23) | (kSoppEndpgm << 16)); }
};

// --- Programs -------------------------------------------------------------

/// A program whose mask is the whole wave at every point, twice over: the
/// `s_or_saveexec_b64 -1` that opens a whole-wave section enables a wave that was
/// whole already, and neither branch tests anything the wave can change.
///
///   s_mov_b64 s[2:3], -1          ; a mask saved for the section
///   s_or_saveexec_b64 s[4:5], -1  ; enable the whole wave: the mask it found
///   s_or_saveexec_b64 s[6:7], -1  ; the same write again
///   s_cbranch_execnz whole        ; provably taken, every lane is live
///   s_branch after
/// whole:
///   s_cbranch_execz after         ; provably not taken
/// after:
///   scratch_store_dword v0
std::vector<uint8_t> WholeWaveMaskCode() {
    Asm a;
    a.sop1(kSop1MovB64, 2u, kInlineNegOne);
    a.sop1(kSop1OrSaveexecB64, 4u, kInlineNegOne);
    a.sop1(kSop1OrSaveexecB64, 6u, kInlineNegOne);
    const Asm::Branch to_whole = a.sopp(kSoppCbranchExecnz);
    const Asm::Branch to_after = a.sopp(kSoppBranch);
    const size_t whole = a.pc();
    // `s_cbranch_execz after` followed by `s_branch after`: both edges reach the
    // same block by different paths, which is what keeps the branch a branch
    // rather than a jump the IR builder folds into its destination.
    const Asm::Branch skip = a.sopp(kSoppCbranchExecz);
    const Asm::Branch again = a.sopp(kSoppBranch);
    const size_t after = a.pc();
    a.scratch_store(0u, 0u);
    a.stop();
    a.bind(to_whole, whole);
    a.bind(to_after, after);
    a.bind(skip, after);
    a.bind(again, after);
    return a.code;
}

/// The same whole-wave mask reached through a saved copy instead of a literal:
/// `s_and_saveexec_b64` keeps the mask it found in its destination and the
/// restore puts it back, so the mask after the pair is the wave the program
/// entered with and both branches over it are still decided.  A walk that did
/// not record the saved value would read the restore as a term nothing knows
/// about and prove neither branch.
///
///   s_and_saveexec_b64 s[4:5], s1  ; exec &= s1, s[4:5] keeps the whole wave
///   s_mov_b64 exec, s[4:5]         ; the mask the form saved, restored
///   s_cbranch_execnz whole         ; provably taken, every lane is live
///   s_branch after
/// whole:
///   s_cbranch_execz after         ; provably not taken
/// after:
///   scratch_store_dword v0
std::vector<uint8_t> SavedMaskCode() {
    Asm a;
    a.sop1(kSop1AndSaveexecB64, 4u, 1u);  // exec &= s1; s[4:5] = the mask it found
    a.sop1(kSop1MovB64, 126u, 4u);        // s_mov_b64 exec, s[4:5]
    const Asm::Branch to_whole = a.sopp(kSoppCbranchExecnz);
    const Asm::Branch to_after = a.sopp(kSoppBranch);
    const size_t whole = a.pc();
    const Asm::Branch skip = a.sopp(kSoppCbranchExecz);
    const Asm::Branch again = a.sopp(kSoppBranch);
    const size_t after = a.pc();
    a.scratch_store(0u, 0u);
    a.stop();
    a.bind(to_whole, whole);
    a.bind(to_after, after);
    a.bind(skip, after);
    a.bind(again, after);
    return a.code;
}

/// The negative control of the program above: the same shape, with the mask
/// narrowed by a compare first, so nothing about it is provable.
std::vector<uint8_t> NarrowedMaskCode() {
    Asm a;
    // Two masks a compare narrowed, each by a scalar nothing knows: the pair is
    // symbolic, and no write here sets the mask it found.
    a.sop1(kSop1AndSaveexecB64, 2u, 1u);   // exec &= s1
    a.sop1(kSop1AndSaveexecB64, 4u, 2u);   // exec &= s2
    const Asm::Branch to_whole = a.sopp(kSoppCbranchExecnz);
    const Asm::Branch to_after = a.sopp(kSoppBranch);
    const size_t whole = a.pc();
    const Asm::Branch skip = a.sopp(kSoppCbranchExecz);
    const Asm::Branch again = a.sopp(kSoppBranch);
    const size_t after = a.pc();
    a.scratch_store(0u, 0u);
    a.stop();
    a.bind(to_whole, whole);
    a.bind(to_after, after);
    a.bind(skip, after);
    a.bind(again, after);
    return a.code;
}

/// A whole-wave `v_add_f32` reduction written as the loop the console writes:
/// one lane's copy of the accumulator is read per iteration and combined into it,
/// and the exit block's phi carries the result out.
///
///   s0 = 0; s1 = 32
/// header:
///   scc = s0 < s1; if (!scc) goto exit
/// body:
///   v_readlane_b32 s5, v0, s0
///   v_mov_b32 v1, s5
///   v_add_f32 v0, v0, v1
/// latch:
///   s0 += 1; scc = s0 < s1; if (scc) goto header
/// exit:
///   scratch_store_dword v0
std::vector<uint8_t> ReduceF32Code() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0u));
    a.sop1(kSop1MovB32, 1u, Inline(32u));
    const size_t header = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 1u);
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.readlane(5u, Vgpr(0u), Sgpr(0u));      // v_readlane_b32 s5, v0, s0
    a.vop1(kVop1MovB32, 1u, Sgpr(5u));       // v_mov_b32 v1, s5
    a.vop2(kVop2AddF32, 0u, Vgpr(0u), 1u);   // v_add_f32 v0, v0, v1
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1u));
    a.sopc(kSopcCmpLtU32, 0u, 1u);
    const Asm::Branch repeat = a.sopp(kSoppCbranchScc1);
    const size_t exit = a.pc();
    a.scratch_store(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// The same loop with the accumulator published inside the body, which is the
/// shape this lift states as a prefix scan: each iteration stores the partial
/// combination, so the loop is what the program meant and is not a whole-wave
/// reduction.
std::vector<uint8_t> ReduceF32ScanCode() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0u));
    a.sop1(kSop1MovB32, 1u, Inline(32u));
    const size_t header = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 1u);
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.readlane(5u, Vgpr(0u), Sgpr(0u));      // v_readlane_b32 s5, v0, s0
    a.vop1(kVop1MovB32, 1u, Sgpr(5u));       // v_mov_b32 v1, s5
    a.vop2(kVop2AddF32, 0u, Vgpr(0u), 1u);   // v_add_f32 v0, v0, v1
    a.scratch_store(0u, 4u);                 // the partial combination, published
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1u));
    a.sopc(kSopcCmpLtU32, 0u, 1u);
    const Asm::Branch repeat = a.sopp(kSoppCbranchScc1);
    const size_t exit = a.pc();
    a.scratch_store(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// A counting loop with a barrier in it and nothing else: no shared-memory
/// access, no other lane's value.  Its lanes are independent of each other, so a
/// wave32 host needs no barrier inside it.
///
///   s0 = 0; s1 = 8
/// header:
///   scc = s0 < s1; if (!scc) goto exit
/// body:
///   s_barrier
///   v_or_b32 v0, v0, v1
/// latch:
///   s0 += 1; scc = s0 < s1; if (scc) goto header
/// exit:
///   scratch_store_dword v0
std::vector<uint8_t> LightLoopCode(bool use_shared_memory) {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0u));
    a.sop1(kSop1MovB32, 1u, Inline(8u));
    const size_t header = a.pc();
    a.sopc(kSopcCmpLtU32, 0u, 1u);
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    a.word((0x17Fu << 23) | (0x00Au << 16));  // s_barrier
    if (use_shared_memory) a.ds_write(0u, 1u);
    a.vop2(kVop2OrB32, 0u, Vgpr(0u), 1u);
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1u));
    a.sopc(kSopcCmpLtU32, 0u, 1u);
    const Asm::Branch repeat = a.sopp(kSoppCbranchScc1);
    const size_t exit = a.pc();
    a.scratch_store(0u, 0u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

NativeProgram MakeCompute(const std::vector<uint8_t>& code, bool wave64) {
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = wave64;
    prog.vgprs = 32;
    prog.sgprs = 32;
    prog.lds_bytes = 1024u;
    prog.code = code;
    // The programs above end themselves; the helper's own terminator is only a
    // safety net for a program that forgot one.
    return prog;
}

bool RequireValidator() {
    const std::string path = blackwall::dxil::FindDxilDllPath();
    if (path.empty()) {
        std::cerr << "[test_rdna2_bdd_wave] no dxil.dll: set BLACKWALL_DXIL\n";
        return false;
    }
    return true;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_rdna2_bdd_wave] validator unavailable for " << what << ": "
                  << vr.error << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_rdna2_bdd_wave] " << what << " rejected: " << vr.error << "\n";
        return false;
    }
    return true;
}

/// Lifts `program` with `options`, requires the module to pass the real
/// validator, and hands the report back.
bool LiftAndValidate(const NativeProgram& program, const LiftOptions& options, const char* what,
                     std::vector<uint8_t>& out_dxbc, LiftReport& out_report) {
    const blackwall::Status st =
        blackwall::rdna2::LiftRdna2ToDxil(program, out_dxbc, options, &out_report);
    if (!st.ok()) {
        std::cerr << "[test_rdna2_bdd_wave] " << what << " did not lift: " << st.message << "\n";
        return false;
    }
    return Validates(out_dxbc, what);
}

/// The same, with the optimization fixpoint off: the negative controls compare
/// modules, and the fixpoint folds away the differences a lowering makes.
LiftOptions Unoptimized() {
    LiftOptions options{};
    options.optimize = false;
    return options;
}

/// The mask structurisation of a program, on the same IR and control flow the
/// lift uses.
bool AnalyseMasks(const std::vector<uint8_t>& code, bool wave64, MaskStructurisation& out_masks,
                  WaveReductionReport& out_reductions, LaneIndependenceReport& out_lanes) {
    IrProgram ir;
    if (!BuildSsaIr(code.data(), code.size(), wave64, 32, ir).ok()) return false;
    ControlFlow flow;
    if (!AnalyzeControlFlow(ir, flow).ok()) return false;
    if (!StructuriseMasks(ir, flow, out_masks).ok()) return false;
    if (!RecoverWaveReductions(ir, flow, out_masks, out_reductions).ok()) return false;
    if (!AnalyzeLaneIndependence(ir, flow, out_lanes).ok()) return false;
    return true;
}

}  // namespace

int main() {
    SX_CHECK(RequireValidator());

    // 1. The BDD table is canonical: one node per function, and the identities
    //    of boolean algebra reduce to the terminal they must.
    {
        BddTable table;
        // A table holds no function until one is asked for, and the terminals are
        // the two ids it hands back without building anything.
        SX_CHECK(table.NodeCount() == 0u);
        SX_CHECK(table.Apply(BddOp::kAnd, BddTable::kTrue, BddTable::kTrue) ==
                 BddTable::kTrue);
        SX_CHECK(table.Apply(BddOp::kOr, BddTable::kFalse, BddTable::kFalse) ==
                 BddTable::kFalse);
        SX_CHECK(table.NodeCount() == 0u);
        const int32_t p = table.Variable(0u);
        const int32_t q = table.Variable(1u);
        SX_CHECK(p == table.Variable(0u));  // the same variable is the same function
        SX_CHECK(p != q);
        SX_CHECK(table.SharedSize(p) == 1u);

        // `p & q` and `q & p` are one function, and so are `p & p` and `p`.
        const int32_t both = table.Apply(BddOp::kAnd, p, q);
        SX_CHECK(both == table.Apply(BddOp::kAnd, q, p));
        SX_CHECK(table.Apply(BddOp::kAnd, p, p) == p);
        SX_CHECK(table.Apply(BddOp::kOr, p, p) == p);
        SX_CHECK(table.Apply(BddOp::kXor, p, p) == BddTable::kFalse);

        // The identities that reduce to a terminal.
        SX_CHECK(table.Apply(BddOp::kOr, p, table.Not(p)) == BddTable::kTrue);
        SX_CHECK(table.Apply(BddOp::kAnd, p, table.Not(p)) == BddTable::kFalse);
        SX_CHECK(table.Apply(BddOp::kAnd, p, BddTable::kTrue) == p);
        SX_CHECK(table.Apply(BddOp::kOr, p, BddTable::kFalse) == p);
        SX_CHECK(table.Not(BddTable::kTrue) == BddTable::kFalse);
        SX_CHECK(table.Not(BddTable::kFalse) == BddTable::kTrue);

        // De Morgan, which is the check that the operation is the boolean one
        // and not a structural rewrite: `!(p & q)` and `!p | !q` are one node.
        SX_CHECK(table.Not(both) ==
                 table.Apply(BddOp::kOr, table.Not(p), table.Not(q)));

        // The support is exactly the variables that matter, which is what the
        // wave32 analysis reads off a mask.
        const std::vector<uint32_t> support = table.Support(both);
        SX_CHECK(support.size() == 2u && support[0] == 0u && support[1] == 1u);
        SX_CHECK(table.DependsOn(both, 0u) && table.DependsOn(both, 1u));
        SX_CHECK(!table.DependsOn(p, 1u));
        SX_CHECK(table.Support(BddTable::kTrue).empty());

        // The cofactor is a smaller function: `(p & q)` with `p` true is `q`.
        SX_CHECK(table.Restrict(both, 0u, true) == q);
        SX_CHECK(table.Restrict(both, 0u, false) == BddTable::kFalse);
        SX_CHECK(table.Restrict(both, 1u, false) == BddTable::kFalse);

        // A lane set built out of lanes 0-31 names no lane above 31, which is
        // what makes it a mask a 32-lane host wave holds exactly; the same set
        // with lane 40 in it does not.
        BddTable lanes;
        int32_t low_half = BddTable::kFalse;
        for (uint32_t lane = 0; lane < 32u; ++lane) {
            low_half = lanes.Apply(BddOp::kOr, low_half, lanes.Variable(lane));
        }
        SX_CHECK(lanes.Support(low_half).size() == 32u);
        SX_CHECK(lanes.Support(low_half).back() == 31u);
        const int32_t with_upper =
            lanes.Apply(BddOp::kOr, low_half, lanes.Variable(40u));
        SX_CHECK(lanes.Support(with_upper).back() == 40u);
        SX_CHECK(lanes.Restrict(with_upper, 40u, false) == low_half);
    }

    // 2. A whole-wave mask is provably the wave the hardware already has: the
    //    writes that set it to what it is are redundant, and both branches over
    //    it are decided before the wave runs.
    {
        MaskStructurisation masks;
        WaveReductionReport reductions;
        LaneIndependenceReport lanes;
        SX_CHECK(AnalyseMasks(WholeWaveMaskCode(), false, masks, reductions, lanes));
        SX_CHECK(masks.StateOf(0u) == MaskState::kFull);
        // The `s_or_saveexec_b64 -1` pair enabled a wave that was whole already.
        SX_CHECK(masks.writes_elided >= 2u);
        // Both branches test a mask that is the whole wave: the `s_cbranch_execnz`
        // is taken by every wave and the `s_cbranch_execz` by none, which is the
        // direction their own mnemonics give a proven-full mask.
        SX_CHECK(masks.branches.size() == 2u);
        for (const MaskBranchProof& proof : masks.branches) {
            SX_CHECK(proof.always_active);
        }
        SX_CHECK(masks.terms == 0u);  // nothing about the mask was symbolic

        std::vector<uint8_t> dxbc;
        LiftReport report;
        SX_CHECK(LiftAndValidate(MakeCompute(WholeWaveMaskCode(), false), Unoptimized(),
                                 "a whole-wave mask", dxbc, report));
        SX_CHECK(report.mask_branches_proven == 2u);
        SX_CHECK(report.mask_writes_elided >= 2u);
        SX_CHECK(report.wave_reductions == 0u);

        // The same mask reached through a saved copy: the form keeps the mask it
        // found in its destination, so restoring that value is the mask the
        // program saved rather than a term nothing is known about, and both
        // branches over the restored mask are decided exactly as the literal one
        // above was.
        MaskStructurisation saved_masks;
        WaveReductionReport saved_reductions;
        LaneIndependenceReport saved_lanes;
        SX_CHECK(AnalyseMasks(SavedMaskCode(), false, saved_masks, saved_reductions,
                              saved_lanes));
        SX_CHECK(saved_masks.StateOf(0u) == MaskState::kFull);
        SX_CHECK(saved_masks.branches.size() == 2u);
        for (const MaskBranchProof& proof : saved_masks.branches) {
            SX_CHECK(proof.always_active);
        }
        std::vector<uint8_t> restored;
        LiftReport restored_report;
        SX_CHECK(LiftAndValidate(MakeCompute(SavedMaskCode(), false), Unoptimized(),
                                 "a saved whole-wave mask", restored, restored_report));
        SX_CHECK(restored_report.mask_branches_proven == 2u);
    }

    // 3. The negative control: the same program with the mask a compare narrowed.
    //    Nothing about it is provable - the table holds a term for the compare,
    //    no write is redundant and no branch is decided - and the emitted module
    //    carries the mask tests the first program did not need.
    {
        MaskStructurisation masks;
        WaveReductionReport reductions;
        LaneIndependenceReport lanes;
        SX_CHECK(AnalyseMasks(NarrowedMaskCode(), false, masks, reductions, lanes));
        SX_CHECK(masks.StateOf(0u) == MaskState::kFull);
        SX_CHECK(masks.terms >= 1u);
        SX_CHECK(masks.branches.empty());

        std::vector<uint8_t> dxbc;
        LiftReport report;
        SX_CHECK(LiftAndValidate(MakeCompute(NarrowedMaskCode(), false), Unoptimized(),
                                 "a narrowed mask", dxbc, report));
        SX_CHECK(report.mask_branches_proven == 0u);

        // The two modules differ: the first emitted no mask test at all for the
        // branches the table decided, the second had to emit both.
        std::vector<uint8_t> proven;
        LiftReport proven_report;
        SX_CHECK(LiftAndValidate(MakeCompute(WholeWaveMaskCode(), false), Unoptimized(),
                                 "a whole-wave mask", proven, proven_report));
        SX_CHECK(proven != dxbc);
    }

    // 4. A whole-wave reduction loop is one `dx.op.waveActiveOp.f32`, not a loop,
    //    and the module that carries it is what dxil.dll accepts.
    {
        MaskStructurisation masks;
        WaveReductionReport reductions;
        LaneIndependenceReport lanes;
        SX_CHECK(AnalyseMasks(ReduceF32Code(), false, masks, reductions, lanes));
        SX_CHECK(reductions.reductions.size() == 1u);
        const blackwall::rdna2::WaveReduction& reduction = reductions.reductions[0];
        SX_CHECK(reduction.kind == blackwall::rdna2::WaveReductionKind::kSum);
        SX_CHECK(reduction.shape == blackwall::rdna2::WaveReductionShape::kWholeWave);
        SX_CHECK(reduction.is_float);
        SX_CHECK(reduction.accumulator.kind == blackwall::rdna2::Reg::Kind::V);
        SX_CHECK(reduction.accumulator.index == 0u);

        std::vector<uint8_t> dxbc;
        LiftReport report;
        SX_CHECK(LiftAndValidate(MakeCompute(ReduceF32Code(), false), Unoptimized(),
                                 "a whole-wave f32 reduction", dxbc, report));
        SX_CHECK(report.wave_reductions == 1u);
        // Issue #573: the collapse is only the reduction it claims to be when
        // the latch back edge is the constant false too.  A header that emitted
        // the intrinsic while the latch still looped left the exit carrying the
        // intrinsic of the last iteration's accumulator, not of the value the
        // loop entered with, and the report counts that edge as not elided.
        SX_CHECK(report.wave_reduction_back_edges_elided == 1u);

        // The negative control: the same loop with the accumulator published
        // inside the body is a prefix scan, not a whole-wave reduction, so the
        // recovery names nothing for it and the lift keeps the loop.  The two
        // modules differ, which is what says the collapsed one took a path of its
        // own rather than the loop the other one kept.
        std::vector<uint8_t> scan_dxbc;
        LiftReport scan_report;
        SX_CHECK(LiftAndValidate(MakeCompute(ReduceF32ScanCode(), false), Unoptimized(),
                                 "a prefix scan", scan_dxbc, scan_report));
        SX_CHECK(scan_report.wave_reductions == 0u);
        SX_CHECK(scan_report.wave_reduction_back_edges_elided == 0u);
        SX_CHECK(scan_dxbc != dxbc);
    }

    // 5. The bit reductions take the other intrinsic: `v_or_b32` over the whole
    //    wave is `dx.op.waveActiveBit.i32` with its own kind, and a program that
    //    reduces with `v_or_b32` does not emit the float form.
    {
        Asm a;
        a.sop1(kSop1MovB32, 0u, Inline(0u));
        a.sop1(kSop1MovB32, 1u, Inline(32u));
        const size_t header = a.pc();
        a.sopc(kSopcCmpLtU32, 0u, 1u);
        const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
        a.readlane(5u, Vgpr(0u), Sgpr(0u));
        a.vop1(kVop1MovB32, 1u, Sgpr(5u));
        a.vop2(kVop2OrB32, 0u, Vgpr(0u), 1u);
        a.sop2(kSop2AddI32, 0u, 0u, Inline(1u));
        a.sopc(kSopcCmpLtU32, 0u, 1u);
        const Asm::Branch repeat = a.sopp(kSoppCbranchScc1);
        const size_t exit = a.pc();
        a.scratch_store(0u, 0u);
        a.stop();
        a.bind(leave, exit);
        a.bind(repeat, header);

        std::vector<uint8_t> dxbc;
        LiftReport report;
        SX_CHECK(LiftAndValidate(MakeCompute(a.code, false), Unoptimized(),
                                 "a whole-wave bit reduction", dxbc, report));
        SX_CHECK(report.wave_reductions == 1u);
        // A float sum and a bit-or over the same wave are not the same module:
        // the bit family takes `dx.op.waveActiveBit.i32` and the sum family
        // `dx.op.waveActiveOp.f32`, and a lowering that emitted one for the other
        // would answer the wrong function.
        std::vector<uint8_t> float_dxbc;
        LiftReport float_report;
        SX_CHECK(LiftAndValidate(MakeCompute(ReduceF32Code(), false), Unoptimized(),
                                 "a whole-wave f32 reduction", float_dxbc, float_report));
        SX_CHECK(float_report.wave_reductions == 1u);
        SX_CHECK(float_dxbc != dxbc);
    }

    // 6. A 64-lane reduction emulated on 32-lane host waves is not collapsed: the
    //    intrinsic would reduce each host wave's half on its own and answer half
    //    of the guest wave, which is a wrong program rather than an optimisation.
    {
        std::vector<uint8_t> dxbc;
        LiftReport report;
        LiftOptions options = Unoptimized();
        options.host_wave_size = 32;
        // The loop's own cross-lane read is one the split emulation cannot serve,
        // so the lift refuses it - and it says which form, rather than silently
        // emitting a half-wave answer.
        const blackwall::Status st =
            blackwall::rdna2::LiftRdna2ToDxil(MakeCompute(ReduceF32Code(), true), dxbc, options,
                                              &report);
        SX_CHECK(!st.ok());
        SX_CHECK(st.message.find("32-lane half") != std::string::npos);
    }

    // 7. A loop whose lanes are independent of each other needs no barrier, and a
    //    loop that writes the group's shared block does.
    {
        MaskStructurisation masks;
        WaveReductionReport reductions;
        LaneIndependenceReport lanes;
        SX_CHECK(AnalyseMasks(LightLoopCode(false), true, masks, reductions, lanes));
        SX_CHECK(lanes.loops.size() == 1u);
        SX_CHECK(lanes.loops[0].barriers == 1u);
        SX_CHECK(lanes.loops[0].LaneLocal());
        SX_CHECK(lanes.barriers_elidable == 1u);

        // The barrier is only dropped for the emulation it exists for, so the
        // module is lifted for 32-lane host waves.
        std::vector<uint8_t> light_dxbc;
        LiftReport light_report;
        LiftOptions options = Unoptimized();
        options.host_wave_size = 32;
        SX_CHECK(LiftAndValidate(MakeCompute(LightLoopCode(false), true), options,
                                 "a lane-local loop", light_dxbc, light_report));
        SX_CHECK(light_report.barriers_elided == 1u);

        // The same loop with a shared-memory write in it is not lane local, so the
        // barrier stays.
        LaneIndependenceReport shared_lanes;
        WaveReductionReport shared_reductions;
        MaskStructurisation shared_masks;
        SX_CHECK(AnalyseMasks(LightLoopCode(true), true, shared_masks, shared_reductions,
                              shared_lanes));
        SX_CHECK(shared_lanes.loops.empty());
        SX_CHECK(shared_lanes.barriers_elidable == 0u);

        std::vector<uint8_t> shared_dxbc;
        LiftReport shared_report;
        SX_CHECK(LiftAndValidate(MakeCompute(LightLoopCode(true), true), options,
                                 "a loop over the group's shared block", shared_dxbc,
                                 shared_report));
        SX_CHECK(shared_report.barriers_elided == 0u);
        // One module carries a barrier the other does not, so the two are not the
        // same module.
        SX_CHECK(shared_dxbc != light_dxbc);
    }

    std::cout << "[test_rdna2_bdd_wave] BDD mask structurisation, whole-wave "
                 "reductions and wave32-safe loops verified\n";
    return 0;
}
