// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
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
    // A DXR shader library (stage F26): the module is a `lib_6_6` container whose
    // exports are the ray-tracing shader kinds below, not one of the pipeline
    // stages above.  A program read as a library states which kind it is with
    // `NativeProgram::dxr_export_kind`.
    Library = 9,
};

// The ray-tracing shader kinds a `lib_6_6` library exports (stage F26).  The
// numbers are DXIL's own `ShaderKind` values, which the module's
// `dx.entryPoints` properties and the `RDAT` export record both carry, so a
// caller can pass a kind straight through to either:
// 7 RayGeneration, 8 Intersection, 9 AnyHit, 10 ClosestHit, 11 Miss,
// 12 Callable.
enum class DxrExportKind : uint8_t {
    kRayGeneration = 7,
    kIntersection = 8,
    kAnyHit = 9,
    kClosestHit = 10,
    kMiss = 11,
    kCallable = 12,
};

// Whether a DXR export kind is handed the ray payload and intersection
// attributes its shader kind declares: a closest-hit, any-hit and miss export
// takes the payload, and only the two hit kinds take the attributes.
bool DxrExportTakesPayload(DxrExportKind kind);
bool DxrExportTakesAttributes(DxrExportKind kind);

// The root-parameter kinds the FSSM layout table records, numbered in the
// order the D3D12 root signature uses: a descriptor table, 32-bit root
// constants, and a root CBV, SRV and UAV descriptor.  The lowering reads the
// table with these meanings, so a record that states none of them leaves the
// program on the register-quadratic fallback the lifter always had.
enum class RootKind : uint8_t {
    kDescriptorTable = 0,
    kConstants = 1,
    kCbv = 2,
    kSrv = 3,
    kUav = 4,
};

// The resource kinds a used-resource entry states, numbered as DXIL's own
// `ResourceKind` (the one `dx.resources` and `dx.types.ResourceProperties`
// use), so a validated container can carry the shape the program was compiled
// against rather than the class-based guess of the early lowering.  A record
// that states 0 leaves the shape to the instruction that names it.
enum class ResourceKind : uint8_t {
    kUnknown = 0,
    kTexture1D = 1,
    kTexture2D = 2,
    kTexture2DMS = 3,
    kTexture3D = 4,
    kTextureCube = 5,
    kTexture1DArray = 6,
    kTexture2DArray = 7,
    kTexture2DMSArray = 8,
    kTextureCubeArray = 9,
    kTypedBuffer = 10,
    kRawBuffer = 11,
    kStructuredBuffer = 12,
    kCbuffer = 13,
    kSampler = 14,
    kTbuffer = 15,
    kRtAccelStruct = 16,
};

// The DXIL component types a used-resource entry states for the elements of a
// typed view (`dx.types.ResourceProperties`' element type).  These are DXIL's
// own numbers, so the lowering passes the recorded one through instead of
// declaring four f32 components for every typed view.
enum class ComponentType : uint8_t {
    kUnknown = 0,
    kI16 = 2,
    kU16 = 3,
    kI32 = 4,
    kU32 = 5,
    kF16 = 8,
    kF32 = 9,
};

struct RootLayoutEntry {
    uint32_t root_type = 0;  // a RootKind
    uint32_t table_offset = 0;  // in dwords
    uint32_t user_sgprs = 0;
    uint32_t base_register = 0;
    uint8_t first_user_data_dword = 0;
    uint8_t root_slot = 0;
    // The register space the root's ranges live in.  The console record's
    // trailing byte carries it; a record that does not state one leaves the
    // root in space 0, which is where a single-space signature puts it.
    uint8_t register_space = 0;
};

struct UsedResourceEntry {
    uint8_t resource_type = 0;  // a ResourceKind
    uint8_t root_type = 0;      // a RootKind
    uint32_t table_offset = 0;  // in dwords
    uint32_t lower_bound = 0;
    // A structured buffer's stride in bytes, and - for a constant buffer,
    // whose record has no stride of its own - the size of the view in bytes.
    uint32_t stride = 0;
    uint8_t descriptor_dwords = 0;
    uint8_t first_user_data_dword = 0;
    uint8_t root_slot = 0;
    // The typed view's element type (a ComponentType) and component count, and
    // the register space the range is in.  A record that states none of them
    // leaves the lowering on the four-f32 shape it used to declare.
    uint8_t value_type = 0;
    uint8_t components = 0;
    uint8_t register_space = 0;
};

// One element of a pipeline-cache record's input-signature blob (issue #301).
// The blob names the vertex attributes the record's vertex program reads
// through the console's vertex fetch, and the byte offset each one starts at
// inside its stream.  A decoded list is what the lifter names the program's
// vertex inputs after and what a host pipeline description states as its
// input layout, so both sides agree on the same names.
struct CacheInputElement {
    std::string name;
    uint32_t index = 0;   // semantic index
    uint32_t format = 0;  // the blob's own format word (a DXGI format)
    uint32_t offset = 0;  // byte offset inside the element's stream
};

// One vertex input element carried by a DXBC container's ISG1/ISGN part for a
// vertex shader whose console prologue calls an external fetch shader
// (`s_swappc_b64 s[4:5], s[4:5]`).  The host input layout delivers these
// attributes through `dx.op.loadInput`, packed into consecutive VGPRs starting
// at `vgpr_base` in mask order.
struct VsFetchInput {
    std::string name;
    uint32_t index = 0;
    uint8_t sys_value = 0;
    uint8_t component_type = 9;  // DXIL component type (9 = f32)
    uint8_t mask = 0xFu;
    uint8_t vgpr_base = 4;
};

// One vertex input element carried by a DXBC container's ISG1/ISGN part for a
// vertex shader that receives the element directly in VGPRs, with no external
// fetch shader in front of it: a full-screen vertex program reading
// SV_VertexID is the common case.  The register column is the VGPR the value
// arrives in (0 for SV_VertexID on the console), the `sys_value` is the
// container's own DXBC system-value number (0 for an arbitrary semantic, 6 for
// SV_VertexID) and `component_type` its DXBC component type (1/2/3).
struct VsDirectInput {
    std::string name;
    uint32_t index = 0;
    uint32_t sys_value = 0;
    uint32_t component_type = 3;
    uint8_t mask = 0xFu;
    uint8_t vgpr_base = 0;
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
    // A hull program's control point counts and tessellation state (Tier 3,
    // issue #96).  The console's stage record does not spell these out in a form
    // this translation reads yet, so they are the lowering's declaration in the
    // same way the mesh maxima above are: three control points in and three out,
    // a triangle tessellator producing clockwise triangle patches with
    // fractional-odd partitioning.  A caller that knows better states it here.
    uint32_t hs_input_control_points = 3;
    uint32_t hs_output_control_points = 3;
    uint32_t hs_tessellator_domain = 2;            // D3D_TESSELLATOR_DOMAIN_TRI
    uint32_t hs_tessellator_partitioning = 3;      // fractional-odd
    uint32_t hs_tessellator_output_primitive = 3;  // triangle_cw
    float hs_max_tess_factor = 64.0f;
    // The factors the patch constant function writes: the domain's edge factors
    // in order and then its inside factors.  A hull program whose factors are
    // computed from its own control points is not read yet (see
    // docs/TIER3_PROGRESS.md), so the patch the lowering emits carries these.
    std::array<float, 4> patch_constant_factors = {2.0f, 2.0f, 2.0f, 2.0f};
    // F46, issue #176: set when the patch constant factors are computed from
    // the program's own control points rather than declared.  The lowering
    // then declares one `SV_Position` input element spanning the control
    // points as its rows, and the patch constant function reads one control
    // point per factor through `dx.op.loadInput.f32` (the control point index
    // names the row of that element the read takes) instead of emitting the
    // values above.  A program that leaves this unset keeps the declared
    // factors, so nothing about the earlier stages changes.
    bool hs_patch_constants_from_control_points = false;
    // A domain program's input control point count and tessellator domain, which
    // has to agree with the hull program that feeds it.
    uint32_t ds_input_control_points = 3;
    uint32_t ds_tessellator_domain = 2;
    // A geometry program's declared state: the primitive it is given, the most
    // vertices one invocation may emit, the topology and the stream mask.
    uint32_t gs_input_primitive = 3;       // D3D_PRIMITIVE_TRIANGLE
    uint32_t gs_max_vertex_count = 3;
    uint32_t gs_output_topology = 5;       // D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
    uint32_t gs_output_stream_mask = 1;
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
    // A DXR shader library's single export (stage F26).  The console's stage
    // record has no library slot, so the caller states what the program is: the
    // export's kind, the name the state object will look it up by, the byte size
    // of the ray payload and intersection attributes its signature carries, and
    // the ray query flags `dx.op.allocateRayQuery` starts the program with
    // (0 is `RAY_FLAG_NONE`).  A program whose kind takes no payload or
    // attribute size is emitted with the one stated here as it is, which is what
    // lets a caller describe a callable whose payload is its own parameter.
    DxrExportKind dxr_export_kind = DxrExportKind::kRayGeneration;
    std::string dxr_export_name = "main";
    uint32_t dxr_payload_bytes = 0;
    uint32_t dxr_attribute_bytes = 0;
    uint32_t dxr_ray_flags = 0;
    std::vector<uint8_t> code;
    std::vector<RootLayoutEntry> layout;
    std::vector<UsedResourceEntry> used;
    // The record's input-signature blob's elements, when one was decoded for
    // this program.  Empty means the blob was absent or refused, which keeps
    // the vertex loads on the fallback they had.
    std::vector<CacheInputElement> inputs;
    // Console VS fetch-shader inputs decoded from the DXBC ISG1/ISGN part when
    // the external fetch-shader trampoline is neutralized to run inline.
    std::vector<VsFetchInput> vs_fetch_inputs;
    // Console VS input-signature rows decoded from the DXBC ISG1/ISGN part for
    // a vertex program with no fetch-shader trampoline: each row's value is
    // delivered through `dx.op.loadInput` into the VGPR the register column
    // names.
    std::vector<VsDirectInput> vs_direct_inputs;
    // Set when the stage's root-layout metadata was read in full from its own
    // record (issue #301's pipeline-cache stage slots).  An empty layout and
    // used table then states that the program binds nothing, instead of
    // leaving the resolution to the register-quadratic fallback the lifter
    // falls back on when no metadata was read at all.
    bool layout_declared = false;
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
