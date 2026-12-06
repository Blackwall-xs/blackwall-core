// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/rdna2_native.h"

namespace blackwall::rdna2 {

// Lifts a decoded RDNA2/GFX10 NativeProgram into a PC-compatible DXBC/DXIL container.
Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc);

}  // namespace blackwall::rdna2
