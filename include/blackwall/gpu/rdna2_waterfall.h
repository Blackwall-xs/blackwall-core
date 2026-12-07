// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"

namespace blackwall::rdna2 {

// A waterfall loop, the idiom a bindless console shader uses to read a
// descriptor a lane names.
//
// The wave cannot index a descriptor table with 64 different values at once, so
// the compiler serves one lane per pass: it narrows the execution mask to the
// lanes still to be served, reads one of them with `v_readfirstlane_b32`, uses
// that value as the descriptor of the pass, drops the served lanes from the
// mask (`s_andn2_b64`) and repeats while any lane is left
// (`s_cbranch_execnz`).  PC D3D12 has no such loop: shader model 6.6 indexes the
// descriptor heap directly, and per-lane indices are exactly what
// `dx.op.createHandleFromHeap` with a non-uniform index is for.
//
// So a recognised loop is *collapsed*: it runs its body once, the lane's own
// value replaces the first-lane read, and every access whose descriptor
// register carries that value takes its handle from the descriptor heap
// instead of a binding.  The one thing this needs of the program is the form
// below; anything else is left alone and keeps its own lowering.
struct WaterfallLoop {
    // The loop's header and every block of its body, in ascending order.
    size_t header = kNoBlock;
    std::vector<size_t> blocks;
    // The one block the loop leaves by.
    size_t exit = kNoBlock;
    // The scalar the first-lane read writes, and the VGPR it reads.
    uint8_t index_sgpr = 0;
    uint8_t index_vgpr = 0;
    // `index_sgpr` and every scalar of the loop a `s_mov_b32`/`s_mov_b64` copies
    // it into, in the order they were met.  An access whose descriptor register
    // is one of these is the access the loop is about.
    std::vector<uint8_t> descriptor_regs;
    // Where the first-lane read stands: its block, which dominates every access
    // the loop serves, and the instruction's place in that block.
    size_t readfirst_block = kNoBlock;
    size_t readfirst_inst = 0;
};

// Whether the descriptor at register `reg` (the register an access names, four
// SGPRs wide) is one of the scalars `loop` carries its index in.
bool WaterfallCarriesDescriptor(const WaterfallLoop& loop, uint8_t reg);

// The loop `block` is part of, or nullptr when it is outside every recognised
// waterfall.
const WaterfallLoop* WaterfallAt(const std::vector<WaterfallLoop>& loops, size_t block);

// Recognises the waterfall loops of a program: a natural loop of the
// structuring that reads one lane with `v_readfirstlane_b32` before every access
// it serves, whose body
// saves and narrows the execution mask with a `saveexec` form and drops the
// served lanes with `s_andn2_b64`, which is left by a divergent branch on the
// mask (`s_cbranch_execnz`/`s_cbranch_execz`) and which has exactly one exit,
// and which uses the value it read as the descriptor register of at least one
// buffer or image access.  A loop inside another recognised loop is not reported
// on its own: the outer one is what runs.
Status RecognizeWaterfallLoops(
    const IrProgram& program,
    const ControlFlow& control_flow,
    std::vector<WaterfallLoop>& out_loops);

// Collapses `loop` to a single pass: every back edge of the loop becomes a jump
// to the loop's exit, and the block the edge came from is unlinked from the
// header, so the loop reads its carried values once, from outside.  The
// instructions of the loop are left in place; `rdna2_lifter.cpp` lowers them as
// a straight-line pass.  Refuses (with a `ShaderError`) a loop whose back edge
// would leave somewhere other than its recorded exit, and one whose carried
// value the header would be left without.
Status CollapseWaterfallLoop(IrProgram& program, const WaterfallLoop& loop);

}  // namespace blackwall::rdna2
