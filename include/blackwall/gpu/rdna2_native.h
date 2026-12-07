// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::rdna2 {

enum class HwStage : uint8_t {
    Ls = 0,
    Hs = 1,
    Es = 2,
    Gs = 3,
    Vs = 4,
    Ps = 5,
    Ms = 6,
    Cs = 7,
    // The amplification stage (stage F6): the group-wide program that dispatches
    // mesh work and hands it a payload.  DXIL knows it as `as_6_5`.
    As = 8,
};

struct RootLayoutEntry {
    uint32_t root_type = 0;
    uint32_t table_offset = 0;  // in dwords
    uint32_t user_sgprs = 0;
    uint32_t base_register = 0;
    uint8_t first_user_data_dword = 0;
    uint8_t root_slot = 0;
};

struct UsedResourceEntry {
    uint8_t resource_type = 0;
    uint8_t root_type = 0;
    uint32_t table_offset = 0;  // in dwords
    uint32_t lower_bound = 0;
    uint32_t stride = 0;
    uint8_t descriptor_dwords = 0;
    uint8_t first_user_data_dword = 0;
    uint8_t root_slot = 0;
};

struct NativeProgram {
    HwStage stage = HwStage::Cs;
    bool wave64 = true;
    uint16_t vgprs = 0;
    uint16_t sgprs = 0;
    uint32_t lds_bytes = 0;
    std::array<uint32_t, 3> threads = {1, 1, 1};
    // A mesh program's declared maxima (Tier 3, Track 1 Batch 1F).  The
    // console asks for its group's counts with one lane's allocation request,
    // which DXIL's one group-wide `SetMeshOutputCounts` cannot express, so the
    // translation declares the maxima and culls every primitive slot first.
    // 128 vertices and 128 primitives are what the heaviest mesh programs
    // declare, and 2 is a mesh shader drawing triangles (the output topology
    // of `D3D12_MESH_SHADER_OUTPUT_TOPOLOGY`).
    uint32_t mesh_max_vertices = 128;
    uint32_t mesh_max_primitives = 128;
    uint32_t mesh_topology = 2;
    // Where a mesh program's per-primitive export targets begin (stage F6).
    // The console's mesh container does not declare the split, so the lowering
    // states it: an export target at or above this one is an attribute of the
    // lane's primitive (the container's PSG1 part), one below it an attribute
    // of the lane's vertex.  48 is `param16`, which leaves `param0..15` to the
    // vertex.
    uint32_t mesh_prim_param_base = 48;
    // An amplification program's dispatch (stage F6): the group counts it asks
    // for and the byte size of the payload it hands the mesh programs.  The
    // count triple is in groups, as `DispatchMesh` takes it; the payload size
    // is a whole number of dwords, which is what a DXIL amplification program
    // may carry.
    std::array<uint32_t, 3> as_dispatch = {1, 1, 1};
    uint32_t as_payload_bytes = 0;
    // The scalar register the payload starts at.  The console hands an
    // amplification program its input payload in its user data, so the dwords
    // the dispatch passes are the scalar registers from this one up.
    uint8_t as_payload_sgpr = 0;
    std::vector<uint8_t> code;
    std::vector<RootLayoutEntry> layout;
    std::vector<UsedResourceEntry> used;
};

// Standard single-stream RFC 1950 (zlib) inflate for XBCH blobs.
Status InflateZlib(
    const uint8_t* src,
    size_t src_size,
    size_t expected_size,
    std::vector<uint8_t>& out);

// Extracts all native GFX10/RDNA2 programs from an Xbox DXIL part (XDAT -> XBCH/FSSM)
// or an ACCC/FSPX compute part.
Status ExtractNativePrograms(
    const uint8_t* part,
    size_t size,
    std::vector<NativeProgram>& out_programs);

}  // namespace blackwall::rdna2
