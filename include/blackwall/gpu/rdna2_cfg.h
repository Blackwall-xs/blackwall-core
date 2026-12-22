// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/rdna2_ir.h"

namespace blackwall::rdna2 {

/// Stands for "no block": the dominator of the entry block, and the
/// preheader of a loop that more than one block outside it jumps into.
inline constexpr size_t kNoBlock = static_cast<size_t>(-1);

/// One natural loop of a program's control-flow graph: the blocks a back edge
/// closes over, and where that loop can be left.
struct LoopRegion {
    /// The block every path into the loop reaches first.
    size_t header = kNoBlock;
    /// The blocks whose back edge returns to the header, in ascending order.
    std::vector<size_t> latches;
    /// The header and every block of the body, in ascending order.
    std::vector<size_t> blocks;
    /// The blocks in the body with a successor outside it: an early break, a
    /// loop condition that failed, or the loop's own exit.
    std::vector<size_t> exits;
    /// The one block outside the loop that jumps into the header, or
    /// `kNoBlock` when there is none or more than one.
    size_t preheader = kNoBlock;
    /// 1 for a loop no other loop surrounds.
    size_t depth = 0;
    /// The loop directly around this one, or `kNoBlock`.
    size_t parent = kNoBlock;
    /// The loop is only reached through `header` once its graph was split into
    /// reducible copies, and the blocks outside the body that used to jump
    /// straight in are named in `extra_entries` (stage F25).  A loop that was
    /// already reducible has this false and no extra entries.
    bool irreducible = false;
    /// The blocks outside the body that made an irreducible loop irreducible:
    /// each of them reached the body without passing its header.
    std::vector<size_t> extra_entries;

    bool Contains(size_t block) const;
};

/// What the structuring knows about a program's control flow.  Every list is
/// built in a fixed order, so the same program always lowers to the same
/// module.
struct ControlFlow {
    /// Reverse postorder from the entry block, so a block follows every block
    /// that dominates it.  A block nothing reaches keeps its place at the end,
    /// in ascending order.
    std::vector<size_t> order;
    /// Per block, its immediate dominator: `kNoBlock` for the entry and for a
    /// block nothing reaches.
    std::vector<size_t> dominator;
    /// Per block, how many loops surround it.
    std::vector<size_t> depth;
    /// Every loop, ordered by its header's place in `order`.
    std::vector<LoopRegion> loops;
    /// The loops the graph needed duplicating to structure, in `loops` order:
    /// the count of `LoopRegion::irreducible` entries (stage F25).
    size_t irreducible_loops = 0;
    /// How many times the IR builder split an irreducible cycle into reducible
    /// copies before this structuring ran.  A non-zero count is the program's
    /// own report that its flow graph, as written, had a loop with more than one
    /// entry (see `IrProgram::irreducible_splits`).
    uint32_t irreducible_splits = 0;

    /// The loop directly around `block`, or nullptr when no loop surrounds it.
    const LoopRegion* InnermostLoop(size_t block) const;
    /// Whether `outer` names a block of `inner`'s body, i.e. `inner` sits
    /// inside `outer`.
    bool Nests(const LoopRegion& inner, const LoopRegion& outer) const;
};

/// Structures a program's control-flow graph: its dominators, its natural
/// loops and how those loops nest.  Returns a `ShaderError` with a readable
/// message for a graph that cannot be lowered faithfully — one that leaves the
/// program through an indirect branch with no bounded target set (`s_setpc_b64`
/// whose destinations are not statically known).  An irreducible graph is
/// structured rather than refused: the IR builder already duplicated its cycles
/// per entry (`IrProgram::irreducible_splits`), and a graph that still arrives
/// with a loop reached more than one way is described by its dominant entry and
/// marked `LoopRegion::irreducible` (stage F25).  A refusal here is the only
/// place the lowering gives up on control flow, so a caller sees a stated
/// reason rather than a module the DXIL validator later rejects.
Status AnalyzeControlFlow(const IrProgram& program, ControlFlow& out_control_flow);

/// The most passes the literal-counted exemption follows a count for (issue
/// #527): a loop that would reach its bound only after more passes than this
/// keeps the stage-scaled guard, so a huge literal bound is never accepted.
inline constexpr uint32_t kMaxLiteralCountedPasses = 1u << 20;

/// The literal-counted loop test (issue #527), prepared once per lifted
/// program: the value-to-definition map it reads is built in the constructor
/// and reused for every loop of that program.
class LiteralCountedLookup {
public:
    explicit LiteralCountedLookup(const IrProgram& program);
    ~LiteralCountedLookup();
    LiteralCountedLookup(const LiteralCountedLookup&) = delete;
    LiteralCountedLookup& operator=(const LiteralCountedLookup&) = delete;

    /// Whether `loop` is literal-counted and can be left off the stage-scaled
    /// cap.  The shape must prove its own termination: one back edge; a scalar
    /// header phi whose entry value on every entry edge is a literal constant;
    /// a latch that advances that counter by a nonzero constant add
    /// (`s_add_u32`, `s_add_i32` or `s_addk_i32`; `s_sub_*` is not accepted);
    /// and an ordering scalar compare (`s_cmp_{gt,ge,lt,le}_{i,u}32` or its
    /// `s_cmpk_*` immediate form) of the counter against a literal or
    /// loop-invariant scalar constant, in the loop header or the latch.  The
    /// compare's result must drive that block's branch, with one arm inside the
    /// loop and one arm outside, either directly as SCC (`s_cbranch_scc0`,
    /// `s_cbranch_scc1`) or through a lane-mask test: the compare result is
    /// turned into a lane mask (a select spelling such as `s_cselect_b32` or
    /// `s_cselect_b64`, a copy, or the arithmetic-mask spelling
    /// `s_addc_u32`/`s_subb_u32`), combined through the bitwise mask operations,
    /// and tested through EXEC (`s_andn2_*`/`s_and_*`/`s_or_*` on the mask)
    /// before an EXEC branch or a branch on an SCC derived from that mask.
    /// The entry value, the step and the compare direction must agree so the
    /// bound is reached in at most `kMaxLiteralCountedPasses` passes.  A
    /// runtime-initialised counter, a non-constant bound, a literal start on the
    /// far side of the bound that only exits on wrap, a huge literal bound and a
    /// lane-mask loop whose mask the compare cannot force to empty all stay
    /// capped.
    bool Qualifies(const LoopRegion& loop) const;

    struct Definition {
        size_t block = 0;
        const IrInst* inst = nullptr;
    };

private:
    const IrProgram* program_ = nullptr;
    std::unordered_map<Value, Definition> definitions_;
};

/// Convenience wrapper for a single query: builds the map and asks once.
bool LoopIsLiteralCounted(const IrProgram& program, const LoopRegion& loop);

// ---------------------------------------------------------------------------
// Issue #995: automated CFG and dataflow RT traversal site derivation/checker
// ---------------------------------------------------------------------------
//
// A console shader performs inline BVH traversal by calling
// `image_bvh_intersect_ray` or `image_bvh64_intersect_ray` from a loop that it
// drives itself.  Hard-coding traversal offsets does not scale across updates
// and variants, so the loop, its entry and exit, the ray parameter registers,
// the structure view or root pointer loads, the ray flags and mask and the
// meaning of the committed output dwords are all derived from the program's
// own CFG and SSA dataflow.  Every derived site is checked against structural
// invariants before a caller substitutes `RayQuery`; an invalid site is
// refused with a named reason instead of guessed at.

/// Why a derived traversal site was refused.  Every value except `kNone` is a
/// named structural failure a caller can report without re-running the check.
enum class RtTraversalRefusal : uint8_t {
    kNone = 0,
    kIntersectNotFound = 1,
    kUnsupportedAddressForm = 2,
    kOpenLoop = 3,
    kBodyClosure = 4,
    kLaneClosure = 5,
    kStructureViewMissing = 6,
    kRootPointerMissing = 7,
    kUnlistedStructureRead = 8,
    kRayParameterMismatch = 9,
    kCommittedOutputMismatch = 10,
};

/// The stable spelling of a refusal reason, used in detail strings and tests.
const char* RtTraversalRefusalName(RtTraversalRefusal reason) noexcept;

/// What one address dword of an inline BVH intersection names.
enum class RtRayParameterRole : uint8_t {
    kOpaque = 0,
    kRayFlags = 1,
    kOriginX = 2,
    kOriginY = 3,
    kOriginZ = 4,
    kTMax = 5,
    kDirectionX = 6,
    kDirectionY = 7,
    kDirectionZ = 8,
    kRayMask = 9,
    kRootPointerLow = 10,
    kRootPointerHigh = 11,
};

const char* RtRayParameterRoleName(RtRayParameterRole role) noexcept;

/// One of the four dwords an inline BVH intersection commits.
enum class RtCommittedMeaning : uint8_t {
    kUnknown = 0,
    kCommittedStatus = 1,
    kCommittedRayT = 2,
    kCommittedBaryU = 3,
    kCommittedBaryV = 4,
};

const char* RtCommittedMeaningName(RtCommittedMeaning meaning) noexcept;

/// One address dword of the intersection, resolved to the VGPR it reads.
struct RtRayParameter {
    uint8_t index = 0;
    Reg reg{};
    Value value = kNoValue;
    RtRayParameterRole role = RtRayParameterRole::kOpaque;
};

/// A memory load that feeds the structure view or root pointer of a site.
struct RtStructureLoad {
    size_t block = kNoBlock;
    size_t inst_index = 0;
    size_t offset = 0;
    Reg destination{};
    uint8_t dwords = 0;
    bool root_pointer = false;
};

/// One memory read instruction in or around a traversal body.  `structure` is
/// true when it is on the dataflow path of the structure view/root pointer or
/// reads memory through it; false when it is an alpha-test body read.
struct RtMemoryAccess {
    size_t block = kNoBlock;
    size_t inst_index = 0;
    size_t offset = 0;
    Reg destination{};
    bool structure = false;
};

/// One committed output dword of the intersection and what it means.
struct RtCommittedOutput {
    Reg reg{};
    Value value = kNoValue;
    RtCommittedMeaning meaning = RtCommittedMeaning::kUnknown;
};

/// A derived inline BVH traversal site.  A site is either a natural loop whose
/// body holds the intersection, or a straight-line single-block site for the
/// standalone intersection forms the existing lifter also serves.
struct RtTraversalSite {
    size_t intersect_block = kNoBlock;
    size_t intersect_inst = 0;
    size_t intersect_offset = 0;
    bool bvh64 = false;
    bool in_loop = false;
    size_t entry_block = kNoBlock;
    size_t exit_block = kNoBlock;
    std::vector<size_t> exit_blocks;
    size_t loop_header = kNoBlock;
    std::vector<size_t> loop_latches;
    std::vector<size_t> loop_blocks;
    std::vector<size_t> body_blocks;
    std::vector<size_t> alpha_test_blocks;
    bool has_alpha_test = false;
    Reg ray_address{};
    uint8_t ray_address_dwords = 0;
    std::vector<Reg> ray_parameter_registers;
    std::vector<RtRayParameter> ray_parameters;
    std::optional<uint32_t> ray_flags;
    std::optional<uint32_t> ray_mask;
    Reg ray_flags_register{};
    Reg ray_mask_register{};
    Reg structure_view{};
    uint8_t structure_view_dwords = 0;
    Reg root_pointer{};
    uint8_t root_pointer_dwords = 0;
    std::vector<RtStructureLoad> structure_loads;
    std::vector<RtMemoryAccess> structure_memory_reads;
    std::vector<RtMemoryAccess> body_memory_reads;
    std::vector<RtCommittedOutput> committed_outputs;
};

/// Derives every inline BVH traversal site of `program` from `control_flow`
/// and the program's SSA dataflow.  The sites are returned in block/instruction
/// order; a program with no intersection instruction returns an empty list.
Status DeriveRtTraversalSites(
    const IrProgram& program,
    const ControlFlow& control_flow,
    std::vector<RtTraversalSite>& out_sites);

/// Convenience overload that computes the control flow itself.
Status DeriveRtTraversalSites(
    const IrProgram& program,
    std::vector<RtTraversalSite>& out_sites);

/// Checks one derived site against the program before a `RayQuery`
/// substitution: the loop (when present) is closed and single-entry, the loop
/// body and alpha-test body match the CFG, lane-mask state does not escape the
/// body, the structure view/root pointer loads and every structure-memory read
/// are listed, and the ray parameter and committed output derivations match.
/// Returns `RtTraversalRefusal::kNone` when the site is valid and a named
/// reason otherwise.  `out_detail`, when non-null, receives one bounded line
/// naming the reason and the block/instruction it applies to.
RtTraversalRefusal CheckRtTraversalSite(
    const IrProgram& program,
    const ControlFlow& control_flow,
    const RtTraversalSite& site,
    std::string* out_detail = nullptr);

/// Checks every site in `sites` (the `check_all` invariant of issue #995) and
/// answers the first refusal, or `kNone` when every site is structurally valid.
RtTraversalRefusal CheckAllRtTraversalSites(
    const IrProgram& program,
    const ControlFlow& control_flow,
    const std::vector<RtTraversalSite>& sites,
    std::string* out_detail = nullptr);

/// Reusable checker bound to one program's CFG and SSA dataflow, so checking a
/// whole list of sites builds the definition map once.
class RtTraversalChecker {
public:
    RtTraversalChecker(const IrProgram& program, const ControlFlow& control_flow);
    ~RtTraversalChecker();
    RtTraversalChecker(const RtTraversalChecker&) = delete;
    RtTraversalChecker& operator=(const RtTraversalChecker&) = delete;

    RtTraversalRefusal Check(const RtTraversalSite& site,
                             std::string* out_detail = nullptr) const;
    RtTraversalRefusal CheckAll(const std::vector<RtTraversalSite>& sites,
                                std::string* out_detail = nullptr) const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

/// Duplicates a side-entered join tail inside a natural loop once per entry
/// arm.  A tail is a block of a natural loop that is neither the header nor a
/// latch, is the immediate post-dominator of a conditional branch in the same
/// loop, and has a predecessor the branch does not dominate (an arm that
/// enters the join from the side).  The block is rewritten on one arm and
/// copied for every other arm, so each arm owns its own tail; successor phis
/// gain one incoming per copy.  A tail whose block holds an instruction that
/// must stay single (a barrier, a cross-lane operation, an export or a call),
/// or that defines a value read outside itself and its successors' phis, is
/// left as it is.  Returns how many blocks were added.
size_t DuplicateSideEnteredLoopTails(IrProgram& program);

}  // namespace blackwall::rdna2
