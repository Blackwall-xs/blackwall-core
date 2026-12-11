// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

namespace blackwall {

// Shared string formatting functions for D3D12 capability names.
// These are used by d3d12_core_probe.cpp and preflight_doctor.cpp.

std::string ShaderModelName(uint32_t shader_model);
std::string ResourceBindingTierName(uint32_t tier);
std::string RaytracingTierName(uint32_t tier);
std::string MeshShaderTierName(uint32_t tier);

}  // namespace blackwall