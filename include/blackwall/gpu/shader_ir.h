// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall {

enum class ShaderContainerKind : uint32_t {
    Unknown = 0,
    Dxbc = 1,
    Dxil = 2,
    ScarlettRdna2 = 3,
};

enum class ShaderStage : uint32_t {
    Unknown = 0,
    Vertex = 1,
    Pixel = 2,
    Compute = 3,
    Geometry = 4,
    Hull = 5,
    Domain = 6,
    Library = 7,  // DXR raytracing library (lib_6_3+)
};

struct ShaderModuleInfo {
    ShaderContainerKind kind = ShaderContainerKind::Unknown;
    ShaderStage stage = ShaderStage::Unknown;
    uint32_t byte_size = 0;
    uint32_t chunk_count = 0;
    uint32_t input_param_count = 0;
    uint32_t output_param_count = 0;
    uint32_t shader_model_major = 0;
    uint32_t shader_model_minor = 0;
    uint64_t content_hash = 0;
    bool has_raytracing_exports = false;
    bool has_embedded_root_signature = false;
    bool has_xbox_private_chunks = false;
    bool has_xdat = false;
    uint32_t xdat_entry_count = 0;
    uint32_t native_code_offset = 0;
    uint32_t native_code_size = 0;
    std::vector<std::string> chunk_fourccs;
};

struct ShaderTranslationResult {
    ShaderModuleInfo source_info;
    std::vector<uint8_t> pc_bytecode;
    uint64_t translated_hash = 0;
    uint32_t stripped_xbox_chunks = 0;
    // A module the RDNA2 lifter produced from a console program, whose
    // `scratch_*` spills name the per-draw spill arena at UAV register 1: the
    // caller has to allocate and bind that arena for the spills to reach memory.
    bool uses_spill_arena = false;
};

uint64_t HashShaderBytes(const uint8_t* data, size_t size);

Status InspectShaderContainer(const std::vector<uint8_t>& bytecode, ShaderModuleInfo& out_info);

// Translates a Scarlett/Xbox DXBC or DXIL container into a PC-compatible DXBC/DXIL
// container by stripping Xbox-private chunks (XBOX, XS2M, XDBG) and rebuilding the
// DXBC chunk offset table. For precompiled RDNA2 (XS2\0) binaries, returns
// UnsupportedFormat until an RDNA2-to-DXIL lifter is implemented.
Status TranslateXboxShaderToPc(
    const std::vector<uint8_t>& xbox_bytecode,
    ShaderTranslationResult& out_result);

// Compiles HLSL source to DXBC bytecode using d3dcompiler (Windows).
// target examples: "vs_5_0", "ps_5_0", "cs_5_0".
Status CompileHlslToDxbc(
    const std::string& hlsl_source,
    const std::string& entry_point,
    const std::string& target,
    std::vector<uint8_t>& out_bytecode);

// Thread-safe in-memory shader/PSO blob cache keyed by 64-bit hash.
class ShaderCache {
public:
    bool Lookup(uint64_t key, std::vector<uint8_t>& out_blob);
    void Store(uint64_t key, std::vector<uint8_t> blob);
    void Clear();

    uint64_t hits() const;
    uint64_t misses() const;
    size_t entry_count() const;

private:
    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, std::vector<uint8_t>> entries_;
    uint64_t hits_ = 0;
    uint64_t misses_ = 0;
};

}  // namespace blackwall
