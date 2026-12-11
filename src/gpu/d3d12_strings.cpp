// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/d3d12_strings.h"

namespace blackwall {

std::string ShaderModelName(uint32_t shader_model) {
    if (shader_model == 0) {
        return "unknown";
    }
    char text[32] = {};
    std::snprintf(text, sizeof(text), "%u.%u", (shader_model >> 4) & 0xF, shader_model & 0xF);
    return std::string(text);
}

std::string ResourceBindingTierName(uint32_t tier) {
    switch (tier) {
        case 1: return "tier 1";
        case 2: return "tier 2";
        case 3: return "tier 3";
        default: break;
    }
    char text[32] = {};
    std::snprintf(text, sizeof(text), "unknown (%u)", tier);
    return std::string(text);
}

std::string RaytracingTierName(uint32_t tier) {
    switch (tier) {
        case 10: return "1.0";
        case 11: return "1.1";
        case 12: return "1.2";
        default: break;
    }
    char text[32] = {};
    std::snprintf(text, sizeof(text), "unknown (%u)", tier);
    return std::string(text);
}

std::string MeshShaderTierName(uint32_t tier) {
    switch (tier) {
        case 1: return "tier 1";
        case 2: return "tier 2";
        default: break;
    }
    char text[32] = {};
    std::snprintf(text, sizeof(text), "unknown (%u)", tier);
    return std::string(text);
}

}  // namespace blackwall