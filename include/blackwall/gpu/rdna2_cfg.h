// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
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

    /// The loop directly around `block`, or nullptr when no loop surrounds it.
    const LoopRegion* InnermostLoop(size_t block) const;
    /// Whether `outer` names a block of `inner`'s body, i.e. `inner` sits
    /// inside `outer`.
    bool Nests(const LoopRegion& inner, const LoopRegion& outer) const;
};

/// Structures a program's control-flow graph: its dominators, its natural
/// loops and how those loops nest.  Returns a `ShaderError` with a readable
/// message for a graph that cannot be lowered faithfully — one whose loops
/// have more than one entry (irreducible), or one that leaves the program
/// through an indirect branch.  A refusal here is the only place the lowering
/// gives up on control flow, so a caller sees a stated reason rather than a
/// module the DXIL validator later rejects.
Status AnalyzeControlFlow(const IrProgram& program, ControlFlow& out_control_flow);

}  // namespace blackwall::rdna2
