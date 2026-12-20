// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/rdna2_bdd.h"
#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"

namespace blackwall::rdna2 {

// F45: the execution mask as a boolean function, the whole-wave reductions a
// console program writes as loops, and the loops a wave32 host can run without a
// barrier.
//
// Three questions are answered here, on the IR and on the control flow
// `AnalyzeControlFlow` already names, and they share one reading of the program:
//
//   * what a program's lane-predicate masks are, as canonical boolean functions
//     of the decisions that build them (a compare's outcome, a saved mask, a
//     restored one).  Two masks that are the same function are the same mask, so
//     a write that sets the mask it found and a branch whose test reduces to a
//     terminal are both decided before the wave runs.  This is what the reduced
//     ordered BDD in `rdna2_bdd.h` is for.
//
//   * which loops are the console's spelling of a whole-wave reduction: a
//     cross-lane read of a loop-carried accumulator, combined into itself by
//     `v_add_f32`/`v_or_b32`/`v_min_i32`/..., in a loop the whole wave runs.
//     DXIL states that as one `dx.op.waveActiveOp`/`waveActiveBit` call, so the
//     loop collapses into the intrinsic instead of iterating.
//
//   * which loops a wave32 host can run without a barrier around local memory:
//     a loop whose body touches neither the group's shared block nor another
//     lane's copy of a value orders nothing with a barrier, so emulating a
//     64-lane program on 32-lane host waves needs none inside it.

// Issue #945: which order the mask structurisation hands its term variables out
// in.  The reduced table orders by variable number ascending, so the term with
// the lowest number sits at the root.
enum class MaskTermOrder : uint8_t {
    // The historical order: term 0 is variable 0, so the oldest term sits at the
    // root and every later narrowing copies the reach expression under each
    // term built before it.  This is what an unswitched walk still does.
    kOldestAtRoot = 0,
    // The newest term takes the lowest number, so it sits at the root and each
    // narrowing adds one node above the mask it narrows.
    kNewestAtRoot = 1,
};

// Issue #945: the caps the lift path's bounded newest-at-root build runs under.
// They are generous enough for the programs the tree lifts and exist to stop a
// pathological mask from growing without a bound; a build that reaches one is
// re-run in the historical order.
inline constexpr size_t kMaskBddNodeCap = 4096;
inline constexpr size_t kMaskBddApplyStepCap = 200000;
inline constexpr size_t kMaskBddCacheEntryCap = 32768;

// Issue #945: how one mask structurisation runs.  The defaults are the walk the
// tree ran before the bounded build existed: the historical term order, no cap
// and no fallback.
struct MaskStructurisationOptions {
    MaskTermOrder term_order = MaskTermOrder::kOldestAtRoot;
    BddLimits limits = {};
    // Re-run the walk in the historical order with no caps when the bounded
    // build overflows.  With it off an overflow is an error rather than a
    // proof: a walk that stopped at a cap never answers a branch false.
    bool fallback_on_overflow = false;
};

// What the mask structurisation proved about a block's incoming execution mask.
enum class MaskState : uint8_t {
    // Every lane of the wave is active: the mask's function is the true
    // terminal, so a test of it is taken by every wave.
    kFull = 0,
    // No lane is active: the section is dead, and a test of the mask is never
    // taken.
    kEmpty = 1,
    // A mask the program builds at run time.  Nothing is claimed about it.
    kSymbolic = 2,
};

// A branch whose condition the mask table decided, before any wave ran it.
struct MaskBranchProof {
    // The block the tested branch ends.
    size_t block = kNoBlock;
    // The index of the branch inside the block's instructions.
    size_t instruction = 0;
    // What was proved: the tested mask is the full wave (`true`), so an
    // `s_cbranch_execnz` is always taken and an `s_cbranch_execz` never is.
    bool always_active = true;
};

// What the mask structurisation found out about a program's masks.
struct MaskStructurisation {
    // Per block, what is known about the mask the block is entered with.
    std::vector<MaskState> mask_state;
    // Every branch the table decided.
    std::vector<MaskBranchProof> branches;
    // How many mask terms the program builds: one per distinct compare outcome
    // or restored mask an execution-mask write combines into the mask.
    size_t terms = 0;
    // How many mask writes set the mask they found, which is a write and a
    // per-lane branch the console did not need.
    size_t writes_elided = 0;
    // How many distinct mask functions the canonical table holds, and how many
    // nodes the largest of them needs: the compact size of the program's masks.
    size_t mask_functions = 0;
    size_t bdd_nodes = 0;
    // Issue #945: how many times the newest-at-root build hit one of its caps
    // and was re-run in the historical order.  Zero when the build stayed inside
    // its caps and for the historical order itself.
    size_t fallbacks = 0;

    // The proof for the branch ending `block`, or nullptr when the table proved
    // nothing about it.
    const MaskBranchProof* BranchOf(size_t block) const;
    // What is known about the mask `block` is entered with.  A block the report
    // has no answer for is symbolic.
    MaskState StateOf(size_t block) const;
};

// Canonicalises the lane-predicate masks of `program`.
//
// The walk follows the structuring's own block order and carries one mask
// function per block.  A block whose predecessors all agree on the mask they
// leave carries that function; a block they disagree on is entered with a term
// nothing is known about, so every proof stated past it holds for every wave.  A
// loop header is an exception the walk makes twice: the back edge is not a
// statement about the first iteration, so the header is first given the mask its
// entering predecessors agree on and the walk then checks that the latch leaves
// the same mask.  A header whose latch disagrees is symbolic like any other
// block.  The mask an entry block is entered with is the full wave, which is the
// hardware's own rule.
// Issue #945: `options` selects the term order and the caps.  With the defaults
// the walk is the one the tree ran before: unbounded, oldest term at the root.
// With `kNewestAtRoot`, a `BddLimits` cap and `fallback_on_overflow`, a build
// that reaches a cap stops, and the walk is re-run once in the historical order
// with no caps and counted in `out.fallbacks`; a walk whose caps are reached
// with the fallback off fails rather than returning a proof from a partial
// table.
Status StructuriseMasks(const IrProgram& program, const ControlFlow& control_flow,
                        MaskStructurisation& out,
                        const MaskStructurisationOptions& options = {});

// The reduction a recovered loop performs, in the order DXIL's own `kind`
// operand numbers the first four.
enum class WaveReductionKind : uint8_t {
    kSum = 0,
    kProduct = 1,
    kMin = 2,
    kMax = 3,
    kBitAnd = 4,
    kBitOr = 5,
    kBitXor = 6,
};

// Whether the loop reduces the accumulator over the whole wave, or yields each
// lane the combination of the lanes before it.
enum class WaveReductionShape : uint8_t {
    kWholeWave = 0,
    kPrefix = 1,
};

// One loop the console wrote as a whole-wave reduction.
struct WaveReduction {
    size_t header = kNoBlock;  // the block the back edge returns to
    size_t latch = kNoBlock;   // the block whose back edge closes the loop
    size_t exit = kNoBlock;    // where the loop goes when the back edge is not taken
    // The loop's blocks in ascending order.
    std::vector<size_t> blocks;
    WaveReductionKind kind = WaveReductionKind::kSum;
    WaveReductionShape shape = WaveReductionShape::kWholeWave;
    // The accumulator: the VGPR the cross-lane read reads and the combining
    // operation writes.
    Reg accumulator{};
    // The value the accumulator enters the loop with (the header phi's own
    // value), which is the value the intrinsic reduces.
    Value carried = kNoValue;
    // The exit block's phi for the accumulator, which the recovered value
    // reaches the rest of the program through.
    Value result = kNoValue;
    // The accumulator's element is a float, and an integer reduction's compare
    // is signed: the two facts DXIL's own `kind`/`sign` operands carry.
    bool is_float = false;
    bool is_signed = false;

    bool Contains(size_t block) const;
};

// The whole-wave reductions one program contains.
struct WaveReductionReport {
    std::vector<WaveReduction> reductions;

    // The reduction whose body `block` belongs to, or nullptr.
    const WaveReduction* ReductionOfBlock(size_t block) const;
    // The reduction `block` is the header of, or nullptr.
    const WaveReduction* ReductionOfHeader(size_t header) const;
};

// Recognises the whole-wave reductions of `program`.
//
// The idiom is the console's own: a natural loop the whole wave runs (the mask
// structurisation proves the header is entered with every lane active) whose
// body reads one lane's copy of a VGPR with `v_readlane_b32` or
// `v_readfirstlane_b32`, combines that copy into the same VGPR with one
// reduction operation, and carries the result around the back edge.  The
// accumulator has to leave the loop through a phi of the exit block, because that
// is where the recovered value is wired; a loop whose result leaves some other
// way is left as the loop it is.
//
// The shape is a stated convention of this lift: a reduction whose accumulator
// the body also stores or exports is a prefix scan (each iteration publishes the
// partial combination), and one that only accumulates is the whole-wave
// reduction.  Nothing in the console's encoding distinguishes the two.
Status RecoverWaveReductions(const IrProgram& program, const ControlFlow& control_flow,
                             const MaskStructurisation& masks, WaveReductionReport& out);

// One loop a wave32 host may run without a barrier.
struct LightLoop {
    size_t header = kNoBlock;
    // The loop's blocks in ascending order.
    std::vector<size_t> blocks;
    // How many `s_barrier` instructions the body carries.
    uint32_t barriers = 0;
    // The body touches the group's shared block (a `ds_*` access).
    bool group_shared = false;
    // The body reads another lane's copy of a value, so its lanes are not
    // independent of each other.
    bool cross_lane = false;
    // The body can be run by two 32-lane host waves independently: it touches
    // neither local memory nor another lane's value.
    bool LaneLocal() const { return !group_shared && !cross_lane; }
};

// The loops of one program that are lane local.
struct LaneIndependenceReport {
    // The loops that carry a barrier and are lane local: the ones a lift may
    // drop a barrier in.
    std::vector<LightLoop> loops;
    // How many barriers those loops carry.
    size_t barriers_elidable = 0;

    // The loop `block` belongs to, or nullptr when the block is in no such loop.
    const LightLoop* LightLoopOfBlock(size_t block) const;
    // Whether an `s_barrier` at `block` sits inside a lane-local loop.
    bool BarrierIsElidable(size_t block) const;
};

// Finds the loops of `program` whose lanes are independent of each other: a loop
// whose body neither reads another lane's value nor touches the group's shared
// block orders nothing with a barrier, and a wave64 program emulated as two
// 32-lane host waves needs none inside it.
Status AnalyzeLaneIndependence(const IrProgram& program, const ControlFlow& control_flow,
                               LaneIndependenceReport& out);

}  // namespace blackwall::rdna2
