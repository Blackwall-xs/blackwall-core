// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/rdna2_native.h"

namespace blackwall::rdna2 {

// How much of a program's own wave the DXIL may keep.  A console program that
// runs 64 lanes per wave and a PC GPU that runs 32 need the lifter to say which
// of the two it is emitting for.
struct LiftOptions {
    // The wave size the DXIL will run on: 0 follows the program, 32 asks for
    // 32-lane host waves. A 64-lane program on 32-lane waves is emulated as two
    // host waves per guest wave, which the lowering refuses where it cannot be
    // exact instead of guessing.
    uint8_t host_wave_size = 0;
    // Run the module's optimization fixpoint (constant folding, the integer
    // identities, phi and branch simplification, dead-code elimination and
    // unreachable-block removal) before the module is written.  Off by
    // default so a caller that wants the translator's own instruction stream
    // keeps it.  Stage B6 adds it.
    bool optimize = false;
};

// Lifts a decoded RDNA2/GFX10 NativeProgram into a PC-compatible DXBC/DXIL container.
Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc);

// The same, for a caller that names the host's wave size.
Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc,
    const LiftOptions& options);

// The DXIL predicate the lowering of `s_absdiff_i32` compares its two operands
// with, as the `icmp` predicate code (38 is `sgt`, 34 `ugt`).  The ISA's
// instruction is the distance between two signed operands - it answers 2 for
// (1, -1) and 3 for (-1, 2) - so this has to stay the signed predicate: with
// the unsigned one the two readings agree only while both operands share a
// sign, which is the defect the form was reviewed for.
uint8_t AbsDiffI32Predicate();

}  // namespace blackwall::rdna2
