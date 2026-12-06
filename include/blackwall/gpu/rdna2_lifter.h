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

}  // namespace blackwall::rdna2
