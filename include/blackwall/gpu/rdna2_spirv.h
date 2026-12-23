// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Clean-room RDNA2 structured IR to SPIR-V 1.5 emitter (issue #1007).
//
// The emitter consumes the existing SSA `IrProgram` description (`rdna2_ir.h`)
// and its CFG structuring (`rdna2_cfg.h`). It has no platform dependency and
// no shader compiler dependency, so the same words can be emitted on a Windows
// host for `VulkanBackend` and on a Linux host for structural checks.
//
// A `SpirvTarget` carries the driver-quirk flags that select the float
// execution modes and the integer absolute-value lowering. `Generic()` keeps
// the driver defaults; the RADV, NVIDIA and Intel presets are explicit policy
// profiles rather than silicon measurements.

#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/rdna2_ir.h"

namespace blackwall::rdna2 {

enum class SpirvStage : uint8_t {
    kCompute = 0,
    kVertex = 1,
    kFragment = 2,
    kHull = 3,
    kDomain = 4,
    kGeometry = 5,
    kMesh = 6,
    kTask = 7,
};

struct SpirvTarget {
    // Emit DenormPreserve for 32-bit float unless flush_to_zero overrides it.
    // When both are false the module leaves denormal handling to the driver.
    bool denormal_preserve = false;
    // Emit SignedZeroInfNanPreserve for 32-bit float, preserving NaN payloads
    // and the signed zero and infinity bit patterns through arithmetic.
    bool preserve_nan_payload = false;
    // Emit RoundingModeRTZ for 16-bit float. Used by drivers whose half-float
    // arithmetic is not round-to-nearest-even compliant.
    bool half_float_rtz = false;
    // Lower integer absolute value with compare plus select instead of the
    // branchless arithmetic mask sequence.
    bool integer_abs_select = false;
    // Emit DenormFlushToZero for 32-bit float. Takes precedence over
    // denormal_preserve when both are set.
    bool flush_to_zero = false;

    static constexpr SpirvTarget Generic() {
        return SpirvTarget{false, false, false, false, false};
    }
    static constexpr SpirvTarget Radv() {
        return SpirvTarget{true, true, false, false, false};
    }
    static constexpr SpirvTarget Nvidia() {
        return SpirvTarget{true, true, false, true, false};
    }
    static constexpr SpirvTarget Intel() {
        return SpirvTarget{false, false, true, false, true};
    }
};

// Optional compute storage-buffer interface. When enabled, the invocation's
// incoming `input_register` is loaded from `input_binding` at the global
// invocation index, and the final value of `output_register` is stored to
// `output_binding` at the same index. Both buffers are unsized uint arrays in
// descriptor set `descriptor_set`.
struct SpirvStorageIo {
    bool enabled = false;
    Reg input_register = Reg::V(0);
    Reg output_register = Reg::V(1);
    uint32_t input_binding = 0;
    uint32_t output_binding = 1;
    uint32_t descriptor_set = 0;
};

// Descriptor bindings and sizes for the LDS, buffer, image and ray-query
// resources the emitter declares on demand. A resource is only emitted when
// the program contains an instruction that uses it.
struct SpirvResourceIo {
    uint32_t descriptor_set = 0;
    uint32_t buffer_binding = 2;
    uint32_t image_binding = 3;
    uint32_t sampled_image_binding = 4;
    uint32_t sampler_binding = 5;
    uint32_t acceleration_structure_binding = 6;
    // Number of 32-bit words in the workgroup LDS array.
    uint32_t lds_dwords = 1024;
};

struct SpirvEmitOptions {
    SpirvStage stage = SpirvStage::kCompute;
    SpirvTarget target = SpirvTarget::Generic();
    uint32_t local_size_x = 64;
    uint32_t local_size_y = 1;
    uint32_t local_size_z = 1;
    uint32_t mesh_output_vertices = 32;
    uint32_t mesh_output_primitives = 1;
    SpirvStorageIo storage_io{};
    SpirvResourceIo resources{};
    // Emit SPV_KHR_ray_query lowering for inline BVH traversal nodes. Only
    // valid on ray-query-capable Vulkan devices.
    bool ray_query = false;
};

// Emits a SPIR-V 1.5 module for `program` into `out_words`. Returns a
// ShaderError with a readable reason when the program uses a form the
// foundation does not lower (an indirect branch or an unsupported opcode).
Status EmitRdna2Spirv(const IrProgram& program, const SpirvEmitOptions& options,
                      std::vector<uint32_t>& out_words);

}  // namespace blackwall::rdna2
