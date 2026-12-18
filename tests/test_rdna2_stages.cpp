// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tier 3, issue #96 - the tessellation and geometry stages, and the shader
// model 6.6 handle path they share with compute.
//
// The lowering of a hull (`hs`), domain (`ds`) and geometry (`gs`) program is
// checked against the only authority on a DXIL module: the system `dxil.dll`
// the runner validates with.  For each stage the test lifts a program, reads the
// container back and requires
//
//   * the program type the container names (`hs`/`ds`/`gs`),
//   * the stage's own state in the PSV0 runtime info (control point counts,
//     tessellator domain and output primitive for hull, the control point count
//     and domain for domain, the input primitive, output topology, stream mask
//     and vertex maximum for geometry),
//   * the patch constant signature as the container's PSG1 part for the two
//     tessellated stages, which is also the entry's third signature,
//   * a shader model 6.6 module whose handles are named by
//     `dx.op.createHandleFromBinding` and classified by `dx.op.annotateHandle`
//     - including the sampler a sampled geometry shader reads, which is the
//     sampler half of the same issue,
//   * and `dxil.dll` accepting the module whole, with no diagnostic skipped.
//
// The negative controls make those checks mean something: a container whose
// declared tessellator domain is changed and one whose PSG1 part is removed must
// both be refused, so the fields the test reads are fields the validator reads.
//
// Stage F26 adds the DXR half of the same file: a `lib_6_6` shader library with
// one export of each ray-tracing kind (ray generation, intersection, any-hit,
// closest-hit and miss), whose container names program type 6, whose `PSV0`
// runtime info carries the export's own kind, and whose module the validator
// accepts; and the inline ray query an `image_bvh_intersect_ray` in a console
// traversal loop becomes (a candidate loop of `Proceed` employees around
// `CommitNonOpaqueTriangleHit`, and the committed state read afterwards).

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_stages] FAILED: " #cond " at line "       \
                      << __LINE__ << "\n";                                      \
            return 1;                                                           \
        }                                                                       \
    } while (0)

void PushU32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

uint32_t ReadU32(const std::vector<uint8_t>& b, size_t off) {
    uint32_t v = 0;
    std::memcpy(&v, b.data() + off, 4);
    return v;
}

using Parts = std::vector<std::pair<std::string, std::vector<uint8_t>>>;

Parts SplitContainer(const std::vector<uint8_t>& c) {
    Parts parts;
    if (c.size() < 32) return parts;
    const uint32_t count = ReadU32(c, 28);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t off = ReadU32(c, 32 + 4 * i);
        if (off + 8 > c.size()) break;
        const uint32_t size = ReadU32(c, off + 4);
        if (off + 8 + size > c.size()) break;
        parts.emplace_back(std::string(reinterpret_cast<const char*>(c.data() + off), 4),
                           std::vector<uint8_t>(c.begin() + off + 8, c.begin() + off + 8 + size));
    }
    return parts;
}

const std::vector<uint8_t>* FindPart(const Parts& parts, const std::string& name) {
    for (const auto& [fcc, data] : parts) {
        if (fcc == name) return &data;
    }
    return nullptr;
}

// PSV0's runtime info: 48 bytes of common fields and, since every program the
// lifting writes names its entry, the four bytes of the entry name offset.
struct Psv0View {
    const std::vector<uint8_t>* data = nullptr;
    // The chunk's first word is the size of the runtime info that follows it, so
    // every field below is read from the info block and not from the chunk.
    static constexpr size_t kInfo = 4u;
    bool ok() const { return data != nullptr && data->size() >= kInfo + 52u; }
    uint32_t Raw(size_t off) const {
        uint32_t v = 0;
        std::memcpy(&v, data->data() + off, 4);
        return v;
    }
    uint8_t Byte(size_t off) const { return (*data)[kInfo + off]; }
    uint32_t U32(size_t off) const { return Raw(kInfo + off); }
};

// How many samplers the container's PSV0 resource table names.  The table
// follows the runtime info: its size, then a count, then (for a non-empty table)
// the record stride, then one record per binding whose first word is the class
// (1 sampler, 2 constant buffer, 3 typed SRV, 7 raw UAV, ...).
uint32_t SamplerBindings(const Psv0View& psv) {
    if (!psv.ok()) return 0u;
    const uint32_t info_size = psv.Raw(0);
    const size_t table = Psv0View::kInfo + info_size;
    if (table + 8u > psv.data->size()) return 0u;
    const uint32_t count = psv.Raw(table);
    if (count == 0u || count > 64u) return 0u;
    const uint32_t stride = psv.Raw(table + 4u);
    if (stride < 24u) return 0u;
    uint32_t samplers = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const size_t at = table + 8u + static_cast<size_t>(i) * stride;
        if (at + 4u > psv.data->size()) break;
        if (psv.Raw(at) == 1u) ++samplers;
    }
    return samplers;
}

Psv0View ReadPsv0(const Parts& parts) {
    const std::vector<uint8_t>* psv0 = FindPart(parts, "PSV0");
    Psv0View view;
    view.data = psv0;
    return view;
}

blackwall::rdna2::NativeProgram BaseProgram(blackwall::rdna2::HwStage stage) {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = stage;
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 32;
    prog.threads = {1u, 1u, 1u};
    // v_mov_b32 v0, 1.0f   - the position's x
    PushU32(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);
    // v_mov_b32 v1, 0.0f   - the position's y
    PushU32(prog.code, (0x3Fu << 25) | (1u << 17) | (1u << 9) | 128u);
    // v_mov_b32 v2, 0.5f   - the position's z
    PushU32(prog.code, (0x3Fu << 25) | (2u << 17) | (1u << 9) | 240u);
    // v_mov_b32 v3, 1.0f   - the position's w
    PushU32(prog.code, (0x3Fu << 25) | (3u << 17) | (1u << 9) | 242u);
    // v_mov_b32 v4, 2.0f   - one attribute
    PushU32(prog.code, (0x3Fu << 25) | (4u << 17) | (1u << 9) | 244u);
    // exp param0, v4, off, off, off (target 0, one component)
    PushU32(prog.code, (0x3Eu << 26) | (0u << 4) | 0x1u);
    PushU32(prog.code, 4u);
    // exp pos3, v0, v1, v2, v3 (target 12: all four of SV_Position, which a
    // signature must declare as a float4)
    PushU32(prog.code, (0x3Eu << 26) | (12u << 4) | 0xFu);
    PushU32(prog.code, 0u | (1u << 8) | (2u << 16) | (3u << 24));
    // s_endpgm
    PushU32(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

// A geometry program that samples a texture: `image_sample v[0:3], v0,
// s[16:23], s[0:3]` (MIMG op 0x20, 2D, dmask 0xF), then exports the first
// component to the position.  This is the SM 6.6 sampled shader of the issue:
// its texture and its sampler are two handles the module must name with
// `dx.op.createHandleFromBinding` and classify with `dx.op.annotateHandle`.
blackwall::rdna2::NativeProgram SampledGeometryProgram() {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Gs;
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 32;
    prog.threads = {1u, 1u, 1u};
    // image_sample_l v[0:3], v[0:3], s[16:23], s[0:3]: MIMG op 0x024 (2D, dmask
    // 0xF).  A sampled access with an explicit level is the form every stage may
    // use - `dx.op.sample.f32` is the pixel shader's implicit-derivative one,
    // which dxil.dll refuses anywhere else.
    PushU32(prog.code, (0x3Cu << 26) | (0x024u << 18) | (1u << 3) | (0xFu << 8));
    PushU32(prog.code, (4u << 21) | (0u << 16) | (0u << 8) | 0u);
    // exp pos3, v0, v1, v2, v3 (all four components of SV_Position)
    PushU32(prog.code, (0x3Eu << 26) | (12u << 4) | 0xFu);
    PushU32(prog.code, 0u | (1u << 8) | (2u << 16) | (3u << 24));
    PushU32(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

// Issue #459: a compute program holding one MIMG form, `image_* v[4:...], v[0:1],
// s[8:15], s[4:7]`, followed by s_endpgm.  Word 0 carries ENC_MIMG (0x3C), the
// opcode split across bit 0 and bits 18-24, dimension 2D and the DMASK; word 1
// carries VADDR v0, VDATA v4, SRSRC s8 and, for the sampled forms, SSAMP s4.
blackwall::rdna2::NativeProgram MimgFormProgram(uint32_t opcode, uint32_t dmask,
                                               bool sampled) {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 32;
    prog.sgprs = 32;
    prog.lds_bytes = 1024u;
    // Operand registers are initialised to distinct inline constants: v0..v2
    // hold the address dwords, v4..v7 the VDATA dwords and s4 the sampler.
    // Without these writes read_op answers constant 0 for every uninitialised
    // VGPR, so a form that ignored its mip level or coordinate base would emit
    // the same module as its non-mip sibling.
    const uint32_t kConsts[8] = {240u, 242u, 244u, 246u, 248u, 241u, 243u, 245u};
    for (uint32_t v = 0; v < 8u; ++v) {
        PushU32(prog.code, (0x3Fu << 25) | (0x001u << 9) | (v << 17) | kConsts[v]);
    }
    // s_mov_b32 s4, 0: the sampler operand the gathers name.
    PushU32(prog.code, (0x17Du << 23) | (0x003u << 8) | (4u << 16) | 128u);
    PushU32(prog.code, (0x3Cu << 26) | ((opcode & 0x7Fu) << 18) |
                           (((opcode >> 7) & 1u)) | (1u << 3) | ((dmask & 0xFu) << 8));
    PushU32(prog.code, (4u << 8) | ((8u >> 2) << 16) | (sampled ? (1u << 21) : 0u));
    PushU32(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

struct LiftResult {
    bool ok = false;
    std::string error;
    std::vector<uint8_t> dxbc;
    blackwall::rdna2::LiftReport report{};
};

LiftResult Lift(const blackwall::rdna2::NativeProgram& prog) {
    LiftResult r;
    const blackwall::Status st = blackwall::rdna2::LiftRdna2ToDxil(prog, r.dxbc);
    r.ok = st.ok();
    if (!st.ok()) r.error = st.message;
    return r;
}

// The same lift, with the report a caller that has to wire the module up at run
// time reads (stage F26 counts the ray query traversals it lowered).
LiftResult LiftWithReport(const blackwall::rdna2::NativeProgram& prog) {
    LiftResult r;
    blackwall::rdna2::LiftOptions options{};
    const blackwall::Status st =
        blackwall::rdna2::LiftRdna2ToDxil(prog, r.dxbc, options, &r.report);
    r.ok = st.ok();
    if (!st.ok()) r.error = st.message;
    return r;
}

// The DXIL chunk's own header: `ver_token` in the first dword carries the
// container's program type above bit 16 (6 is a shader library).
uint32_t DxilProgramType(const Parts& parts) {
    const std::vector<uint8_t>* dxil = FindPart(parts, "DXIL");
    if (dxil == nullptr || dxil->size() < 4u) return 0xFFFFFFFFu;
    return ReadU32(*dxil, 0) >> 16;
}

// Whether the container's `PSV0` part names `name` in its string table.  That
// table - unlike the bitcode, whose symbols are bit-packed - is written as plain
// bytes, so a substring search reads the entry or binding name the runtime info
// carries.
bool Psv0Names(const Parts& parts, const std::string& name) {
    const std::vector<uint8_t>* psv0 = FindPart(parts, "PSV0");
    if (psv0 == nullptr) return false;
    return std::search(psv0->begin(), psv0->end(), name.begin(), name.end()) != psv0->end();
}

// A minimal program body: `v_mov_b32 v0, 1.0f` and the end of the program.  A
// library export's signature carries no pipeline outputs, so nothing else is
// needed to make the body complete.
void AppendMovAndEnd(blackwall::rdna2::NativeProgram& prog) {
    PushU32(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);
    PushU32(prog.code, (0x17Fu << 23) | (1u << 16));
}

blackwall::rdna2::NativeProgram LibraryProgram(
    blackwall::rdna2::DxrExportKind kind,
    const char* name,
    uint32_t payload_bytes,
    uint32_t attribute_bytes,
    bool with_resources) {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Library;
    prog.dxr_export_kind = kind;
    prog.dxr_export_name = name;
    prog.dxr_payload_bytes = payload_bytes;
    prog.dxr_attribute_bytes = attribute_bytes;
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 32;
    prog.threads = {1u, 1u, 1u};
    // Stage F59: an export that reaches resources fetches them before the
    // program ends, and the fetches are what the module's `dx.resources` and
    // its runtime data name: a constant-buffer read over the root CBV (an
    // `s_load_dwordx4` over s[0:1], descriptor register 0) and a raw-buffer
    // read over the root SRV (a `buffer_load_dword` over s[4:7], descriptor
    // register 1).  A resource the code never fetches is not stated at all,
    // which is what dxc writes for a library whose export ignores a binding.
    if (with_resources) {
        // s_load_dwordx4 s[8:11], s[0:1], 0
        PushU32(prog.code, (0x3Du << 26) | (0x002u << 18) | (8u << 6) | (0u >> 1));
        PushU32(prog.code, 0u | (0x7Fu << 25));
        // buffer_load_dword v8, v0, s[4:7], 0 offen
        PushU32(prog.code, (0x38u << 26) | (0x00Cu << 18) | (1u << 12));
        PushU32(prog.code, (1u << 16) | (8u << 8) | 0u | (0x7Fu << 24));
    }
    AppendMovAndEnd(prog);
    return prog;
}

// A compute program whose `image_bvh_intersect_ray` sits inside a loop of its
// own - the console's own BVH traversal shape (stage F26):
//
//   v_mov_b32 v0, 1.0f
// loop:
//   image_bvh_intersect_ray v[0:3], v0, s[16:23], s[0:3]
//   s_cbranch_scc1 done
//   s_branch loop
// done:
//   s_endpgm
blackwall::rdna2::NativeProgram TraversalLoopProgram() {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Cs;
    prog.threads = {8u, 1u, 1u};
    prog.wave64 = true;
    prog.vgprs = 16;
    prog.sgprs = 16;
    //   0: s_load_dword s0, s[4:5], 0    - an SCC source the program cannot know
    //   8: s_cmp_lg_u32 s0, s1           - the condition the loop tests
    //  12: image_bvh_intersect_ray v[0:3], v0, s[16:23], s[0:3]
    //  20: s_cbranch_scc1 done           - the loop's break
    //  24: s_branch loop                 - the back edge, to offset 12
    //  28: s_endpgm
    PushU32(prog.code, (0x3Du << 26) | (0x000u << 18) | (0u << 6) | (4u >> 1));
    PushU32(prog.code, (0x7Fu << 25));
    PushU32(prog.code, (0x17Du << 23) | (0x007u << 16) | (0u << 8) | 1u);
    PushU32(prog.code, (0x3Cu << 26) | (0x66u << 18) | (0xFu << 8) | 1u);
    PushU32(prog.code, (4u << 21) | (0u << 8) | 0u);
    PushU32(prog.code, (0x17Fu << 23) | (0x009u << 16) | 1u);
    PushU32(prog.code, (0x17Fu << 23) | (0x002u << 16) | 0xFFFCu);
    PushU32(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

blackwall::dxil::DxilValidationResult Validate(const std::vector<uint8_t>& dxbc) {
    return blackwall::dxil::ValidateDxbcContainer(dxbc);
}

}  // namespace

int main() {
    // 1. A hull program: the container names it `hs`, its PSV0 runtime info
    //    carries the control point counts and the tessellator state, the patch
    //    constant signature is the container's PSG1 part, and dxil.dll takes the
    //    module - which needs the patch constant function the entry names.
    {
        const LiftResult r = Lift(BaseProgram(blackwall::rdna2::HwStage::Hs));
        SX_CHECK(r.ok);
        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(r.dxbc, info).ok());
        SX_CHECK(info.stage == blackwall::ShaderStage::Hull);
        SX_CHECK(info.shader_model_minor == 6u);
        const Parts parts = SplitContainer(r.dxbc);
        const Psv0View psv = ReadPsv0(parts);
        SX_CHECK(psv.ok());
        SX_CHECK(psv.Byte(24) == 3u);  // PSVShaderKind::Hull
        // HSInfo: input and output control points, the domain and the output
        // primitive, in the runtime info's first sixteen bytes.
        SX_CHECK(psv.U32(0) == 3u);
        SX_CHECK(psv.U32(4) == 3u);
        SX_CHECK(psv.U32(8) == 2u);   // triangle
        SX_CHECK(psv.U32(12) == 3u);  // triangle_cw
        // The patch constant signature: three edges and one inside factor, one
        // container entry per row.
        const std::vector<uint8_t>* psg1 = FindPart(parts, "PSG1");
        SX_CHECK(psg1 != nullptr);
        SX_CHECK(psg1->size() >= 4u);
        SX_CHECK(ReadU32(*psg1, 0) == 4u);
        // A hull module is two functions - the entry and the patch constant
        // function it names - and the second one is not optional: dxil.dll
        // refuses a hull program without one, so its verdict below is what says
        // the body is there.  That the factors reach the module is checked by
        // lifting a second program whose declared patch differs.
        blackwall::rdna2::NativeProgram other = BaseProgram(blackwall::rdna2::HwStage::Hs);
        other.patch_constant_factors = {4.0f, 4.0f, 4.0f, 4.0f};
        const LiftResult other_r = Lift(other);
        SX_CHECK(other_r.ok);
        SX_CHECK(other_r.dxbc != r.dxbc);
        const blackwall::dxil::DxilValidationResult vr = Validate(r.dxbc);
        if (vr.available && !vr.passed) {
            std::cerr << "[test_rdna2_stages] dxil.dll refused the hull shader: " << vr.error
                      << "\n";
        }
        if (vr.available) SX_CHECK(vr.passed);
    }

    // 2. A domain program: `ds`, with the control point count and the domain in
    //    its runtime info and the same patch constant signature.
    {
        const LiftResult r = Lift(BaseProgram(blackwall::rdna2::HwStage::Es));
        SX_CHECK(r.ok);
        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(r.dxbc, info).ok());
        SX_CHECK(info.stage == blackwall::ShaderStage::Domain);
        const Parts parts = SplitContainer(r.dxbc);
        const Psv0View psv = ReadPsv0(parts);
        SX_CHECK(psv.ok());
        SX_CHECK(psv.Byte(24) == 4u);  // PSVShaderKind::Domain
        // DSInfo: the input control point count, whether the position is
        // written, and the tessellator domain.
        SX_CHECK(psv.U32(0) == 3u);
        SX_CHECK(psv.Byte(4) == 1u);
        SX_CHECK(psv.U32(8) == 2u);
        const std::vector<uint8_t>* psg1 = FindPart(parts, "PSG1");
        SX_CHECK(psg1 != nullptr);
        SX_CHECK(ReadU32(*psg1, 0) == 4u);
        const blackwall::dxil::DxilValidationResult vr = Validate(r.dxbc);
        if (vr.available && !vr.passed) {
            std::cerr << "[test_rdna2_stages] dxil.dll refused the domain shader: " << vr.error
                      << "\n";
        }
        if (vr.available) SX_CHECK(vr.passed);
    }

    // 3. A geometry program: `gs`, with the primitive it is given, the topology
    //    it cuts and the declared vertex maximum in its runtime info, and no
    //    patch constant signature at all.
    {
        const LiftResult r = Lift(BaseProgram(blackwall::rdna2::HwStage::Gs));
        SX_CHECK(r.ok);
        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(r.dxbc, info).ok());
        SX_CHECK(info.stage == blackwall::ShaderStage::Geometry);
        const Parts parts = SplitContainer(r.dxbc);
        const Psv0View psv = ReadPsv0(parts);
        SX_CHECK(psv.ok());
        SX_CHECK(psv.Byte(24) == 2u);  // PSVShaderKind::Geometry
        // GSInfo: input primitive, output topology, the stream mask and whether
        // the position is written; the declared maximum sits where the runtime
        // info holds a hull's patch constant vector count.
        SX_CHECK(psv.U32(0) == 3u);  // D3D_PRIMITIVE_TRIANGLE
        SX_CHECK(psv.U32(4) == 5u);  // D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
        SX_CHECK(psv.U32(8) == 1u);  // one active stream
        SX_CHECK(psv.Byte(12) == 1u);
        SX_CHECK((psv.U32(26) & 0xFFFFu) == 3u);
        SX_CHECK(FindPart(parts, "PSG1") == nullptr);
        const blackwall::dxil::DxilValidationResult vr = Validate(r.dxbc);
        if (vr.available && !vr.passed) {
            std::cerr << "[test_rdna2_stages] dxil.dll refused the geometry shader: " << vr.error
                      << "\n";
        }
        if (vr.available) SX_CHECK(vr.passed);
    }

    // 4. The sampler half of issue #96: a sampled geometry program is a shader
    //    model 6.6 module whose texture AND sampler are both named by
    //    `dx.op.createHandleFromBinding`, and dxil.dll accepts it whole.  A
    //    module that named either of them with the legacy intrinsic would be
    //    refused there, which is what makes this check worth running.
    {
        const LiftResult r = Lift(SampledGeometryProgram());
        SX_CHECK(r.ok);
        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(r.dxbc, info).ok());
        SX_CHECK(info.shader_model_minor == 6u);
        // The sampler is a binding of its own in the container's PSV0: the
        // resource table that follows the runtime info holds one 24-byte record
        // per binding, and a sampler's first word is its class (1).
        const Parts parts = SplitContainer(r.dxbc);
        const Psv0View psv = ReadPsv0(parts);
        SX_CHECK(psv.ok());
        SX_CHECK(SamplerBindings(psv) >= 1u);
        const blackwall::dxil::DxilValidationResult vr = Validate(r.dxbc);
        if (vr.available && !vr.passed) {
            std::cerr << "[test_rdna2_stages] dxil.dll refused the sampled geometry shader: "
                      << vr.error << "\n";
        }
        if (vr.available) SX_CHECK(vr.passed);
    }

    // 5. Negative control: the fields the checks above read are fields dxil.dll
    //    reads too.  A container whose PSV0 declares a different tessellator
    //    domain than the module does is refused, so a test that only looked at
    //    our own bytes would be checking nothing.
    {
        const LiftResult r = Lift(BaseProgram(blackwall::rdna2::HwStage::Hs));
        SX_CHECK(r.ok);
        Parts parts = SplitContainer(r.dxbc);
        Psv0View psv = ReadPsv0(parts);
        SX_CHECK(psv.ok());
        std::vector<uint8_t>& data = const_cast<std::vector<uint8_t>&>(*psv.data);
        // triangle -> quad, in the info block's HSInfo::TessellatorDomain
        data[Psv0View::kInfo + 8u] = 3u;
        data[Psv0View::kInfo + 9u] = 0u;
        data[Psv0View::kInfo + 10u] = 0u;
        data[Psv0View::kInfo + 11u] = 0u;
        const std::vector<uint8_t> mutated = blackwall::dxil::BuildDxbcContainer(parts);
        const blackwall::dxil::DxilValidationResult vr = Validate(mutated);
        if (vr.available) SX_CHECK(!vr.passed);
    }

    // 6. Stage F26: a DXR shader library.  Each of the five export kinds is its
    //    own `lib_6_6` container: program type 6, an export entry whose
    //    properties state the kind and the payload and attribute sizes the kind
    //    carries, the `RDAT` runtime data record a library must have, no
    //    pipeline signature of its own, and - for the two exports that are
    //    handed neither a payload nor attributes - a module dxil.dll accepts
    //    whole.
    //
    //    The three payload-carrying kinds are stated and checked the same way,
    //    and what dxil.dll answers for them is checked too: it recognises the
    //    export as an any-hit (closest-hit, miss) shader and accepts it whole,
    //    the payload and attribute parameters the kind is handed now
    //    synthesised and named by `dx.typeAnnotations` (stage F59, issue #205).
    {
        struct Case {
            blackwall::rdna2::DxrExportKind kind;
            const char* name;
            uint32_t payload;
            uint32_t attributes;
            bool parameterless;
            bool with_resources;
        };
        const Case cases[] = {
            {blackwall::rdna2::DxrExportKind::kRayGeneration, "RayGen", 0u, 0u, true, false},
            {blackwall::rdna2::DxrExportKind::kIntersection, "Intersection", 0u, 0u, true, false},
            {blackwall::rdna2::DxrExportKind::kAnyHit, "AnyHit", 16u, 8u, false, true},
            {blackwall::rdna2::DxrExportKind::kClosestHit, "ClosestHit", 16u, 8u, false, true},
            {blackwall::rdna2::DxrExportKind::kMiss, "Miss", 16u, 0u, false, true},
        };
        std::vector<std::vector<uint8_t>> containers;
        for (const Case& c : cases) {
            const LiftResult r =
                LiftWithReport(LibraryProgram(c.kind, c.name, c.payload, c.attributes, c.with_resources));
            if (!r.ok) {
                std::cerr << "[test_rdna2_stages] library lift failed for " << c.name << ": "
                          << r.error << "\n";
            }
            SX_CHECK(r.ok);
            containers.push_back(r.dxbc);
            blackwall::ShaderModuleInfo info{};
            SX_CHECK(blackwall::InspectShaderContainer(r.dxbc, info).ok());
            // The container names the library stage and shader model 6.6.
            SX_CHECK(info.stage == blackwall::ShaderStage::Library);
            SX_CHECK(info.shader_model_major == 6u && info.shader_model_minor == 6u);
            const Parts parts = SplitContainer(r.dxbc);
            // 6 is DXBC's library program type.
            SX_CHECK(DxilProgramType(parts) == 6u);
            // A library container carries no `PSV0` and no pipeline signature:
            // dxil.dll refuses either there ("Unknown part 'PSV0' found in DXIL
            // container"), which is why the export the lift worked out is stated
            // by the report and by the module's own entry properties and its
            // runtime data.
            SX_CHECK(FindPart(parts, "PSV0") == nullptr);
            SX_CHECK(FindPart(parts, "ISG1") == nullptr);
            SX_CHECK(FindPart(parts, "OSG1") == nullptr);
            SX_CHECK(FindPart(parts, "PSG1") == nullptr);
            const std::vector<uint8_t>* rdat = FindPart(parts, "RDAT");
            SX_CHECK(rdat != nullptr);
            // The record names the export and states the kind beside its 6.3
            // minimum target, and the payload/attribute sizes it carries.
            SX_CHECK(Psv0Names(parts, c.name) == false);  // no PSV0 string table
            SX_CHECK(std::search(rdat->begin(), rdat->end(), c.name, c.name + std::strlen(c.name)) !=
                     rdat->end());
            SX_CHECK(r.report.is_dxr_library);
            SX_CHECK(r.report.dxr_export_kind == c.kind);
            SX_CHECK(r.report.dxr_export_name == c.name);
            SX_CHECK(r.report.dxr_payload_bytes == c.payload);
            SX_CHECK(r.report.dxr_attribute_bytes == c.attributes);
            const blackwall::dxil::DxilValidationResult vr = Validate(r.dxbc);
            if (vr.available && c.parameterless && !vr.passed) {
                std::cerr << "[test_rdna2_stages] dxil.dll refused the " << c.name
                          << " library: '" << vr.error << "'\n";
            }
            if (vr.available && c.parameterless) {
                SX_CHECK(vr.passed);
                std::cerr << "[test_rdna2_stages] dxil.dll accepted " << c.name << " library\n";
            }
            if (vr.available && !c.parameterless) {
                // The kind is read and the signature it asks for is carried:
                // dxil.dll accepts the export whole, payload and attribute
                // parameters and all.
                if (!vr.passed) {
                    std::cerr << "[test_rdna2_stages] dxil.dll refused " << c.name << ": '" << vr.error << "'\n";
                }
                SX_CHECK(vr.passed);
            }
        }
        // The kinds are distinguishable: two exports of different kinds are not
        // the same container, so a module that ignored the declared kind would
        // fail this.
        SX_CHECK(containers[0] != containers[2]);
        SX_CHECK(containers[2] != containers[4]);
        SX_CHECK(containers[2] != containers[3]);
    }

    // 7. Stage F26: the console's BVH traversal loop.  An
    //    `image_bvh_intersect_ray` the program iterates is lowered to DXIL's
    //    inline ray query: one allocation, one `TraceRayInline`, a candidate
    //    loop over `Proceed` that commits each accepted hit, and the committed
    //    state read back afterwards.  The report says the loop was recognised,
    //    and dxil.dll accepts the module whole.
    {
        const LiftResult r = LiftWithReport(TraversalLoopProgram());
        if (!r.ok) std::cerr << "[test_rdna2_stages] traversal lift failed: " << r.error << "\n";
        SX_CHECK(r.ok);
        SX_CHECK(r.report.ray_query_traversals == 1u);
        SX_CHECK(r.report.ray_query_console_loops == 1u);
        // What proves the traversal is the intrinsics dxil.dll knows: the module
        // names `allocateRayQuery`, `rayQuery_TraceRayInline`,
        // `rayQuery_Proceed.i1`, `rayQuery_CommitNonOpaqueTriangleHit` and the
        // three committed-state getters, and any name or signature it did not
        // know would be refused below.
        const blackwall::dxil::DxilValidationResult vr = Validate(r.dxbc);
        if (vr.available && !vr.passed) {
            std::cerr << "[test_rdna2_stages] dxil.dll refused the traversal loop: " << vr.error
                      << "\n";
        }
        if (vr.available) SX_CHECK(vr.passed);

        // A program that does not iterate its intersection is not reported as a
        // loop, so the count means what it says.
        blackwall::rdna2::NativeProgram straight{};
        straight.stage = blackwall::rdna2::HwStage::Cs;
        straight.threads = {8u, 1u, 1u};
        straight.wave64 = true;
        straight.vgprs = 16;
        straight.sgprs = 16;
        PushU32(straight.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);
        PushU32(straight.code, (0x3Cu << 26) | (0x66u << 18) | (0xFu << 8) | 1u);
        PushU32(straight.code, (4u << 21) | (0u << 8) | 0u);
        PushU32(straight.code, (0x17Fu << 23) | (1u << 16));
        const LiftResult r2 = LiftWithReport(straight);
        SX_CHECK(r2.ok);
        SX_CHECK(r2.report.ray_query_traversals == 1u);
        SX_CHECK(r2.report.ray_query_console_loops == 0u);
        const blackwall::dxil::DxilValidationResult vr2 = Validate(r2.dxbc);
        if (vr2.available) SX_CHECK(vr2.passed);

        // A library export that names a resource used to be refused at lift
        // time with that reason stated, because the per-export resource record
        // of the runtime data was not built yet - the honest boundary stage F26
        // recorded.  Stage F59 (issue #205) builds it: the resource table and
        // the reach reference the export's record names are derived from the
        // same bindings the module's `dx.resources` states, and the case loop
        // above carries exports whose records name resources that dxil.dll
        // accepts.  The ray-generation export that traverses the title's own
        // BVH is the program that crosses that boundary, and it now lifts whole
        // and validates.
        blackwall::rdna2::NativeProgram raygen =
            LibraryProgram(blackwall::rdna2::DxrExportKind::kRayGeneration, "RayGen", 0u, 0u, false);
        raygen.code.clear();
        PushU32(raygen.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);
        PushU32(raygen.code, (0x3Cu << 26) | (0x66u << 18) | (0xFu << 8) | 1u);
        PushU32(raygen.code, (4u << 21) | (0u << 8) | 0u);
        PushU32(raygen.code, (0x17Fu << 23) | (1u << 16));
        const LiftResult r3 = LiftWithReport(raygen);
        if (!r3.ok) {
            std::cerr << "[test_rdna2_stages] traversal library lift failed: " << r3.error << "\n";
        }
        SX_CHECK(r3.ok);
        SX_CHECK(r3.report.ray_query_traversals == 1u);
        SX_CHECK(r3.report.is_dxr_library);
        const blackwall::dxil::DxilValidationResult vr3 = Validate(r3.dxbc);
        if (vr3.available && !vr3.passed) {
            std::cerr << "[test_rdna2_stages] dxil.dll refused the traversal library: '"
                      << vr3.error << "'\n";
        }
        if (vr3.available) SX_CHECK(vr3.passed);
    }

    // 8. The container contract the checks above rest on, from the other side:
    //    a graphics container is refused when it carries no signature, while a
    //    library is refused when it carries one.  The first half is the negative
    //    control for the hull check (its PSG1 part is what the validator wants),
    //    the second for the library one (a `lib_6_6` container has none).
    {
        const LiftResult hull = Lift(BaseProgram(blackwall::rdna2::HwStage::Hs));
        SX_CHECK(hull.ok);
        Parts parts = SplitContainer(hull.dxbc);
        parts.erase(std::remove_if(parts.begin(), parts.end(), [](const auto& p) {
                         return p.first == "PSG1";
                     }),
                    parts.end());
        const std::vector<uint8_t> no_patch = blackwall::dxil::BuildDxbcContainer(parts);
        const blackwall::dxil::DxilValidationResult vr = Validate(no_patch);
        if (vr.available) SX_CHECK(!vr.passed);

        const LiftResult lib = Lift(LibraryProgram(blackwall::rdna2::DxrExportKind::kMiss, "Miss",
                                                   16u, 0u, false));
        SX_CHECK(lib.ok);
        Parts lib_parts = SplitContainer(lib.dxbc);
        lib_parts.push_back({"ISG1", {0u, 0u, 0u, 0u}});
        const std::vector<uint8_t> with_sig = blackwall::dxil::BuildDxbcContainer(lib_parts);
        const blackwall::dxil::DxilValidationResult vr2 = Validate(with_sig);
        if (vr2.available) SX_CHECK(!vr2.passed);
    }

    // 7. F46, issue #176: a vertex module says OutputPositionPresent when it
    //    writes the position, and dxil.dll takes the module with the bit set.
    {
        const LiftResult r = Lift(BaseProgram(blackwall::rdna2::HwStage::Ls));
        SX_CHECK(r.ok);
        const Parts parts = SplitContainer(r.dxbc);
        const Psv0View psv = ReadPsv0(parts);
        SX_CHECK(psv.ok());
        SX_CHECK(psv.Byte(24) == 1u);  // PSVShaderKind::Vertex
        SX_CHECK(psv.Byte(0) == 1u);   // OutputPositionPresent
        const blackwall::dxil::DxilValidationResult vr = Validate(r.dxbc);
        if (vr.available && !vr.passed) {
            std::cerr << "[test_rdna2_stages] dxil.dll refused the vertex shader: "
                      << vr.error << "\n";
        }
        if (vr.available) SX_CHECK(vr.passed);

        // The same program with its position export pointed at a parameter
        // target instead writes no SV_Position, and the byte says nothing.
        blackwall::rdna2::NativeProgram attr_only = BaseProgram(blackwall::rdna2::HwStage::Ls);
        SX_CHECK(attr_only.code.size() == 10u * 4u);
        uint32_t* words = reinterpret_cast<uint32_t*>(attr_only.code.data());
        SX_CHECK(words[7] == ((0x3Eu << 26) | (12u << 4) | 0xFu));  // exp pos3
        words[7] = (0x3Eu << 26) | (5u << 4) | 0xFu;                // exp param5
        const LiftResult r2 = Lift(attr_only);
        SX_CHECK(r2.ok);
        const Parts parts2 = SplitContainer(r2.dxbc);
        const Psv0View psv2 = ReadPsv0(parts2);
        SX_CHECK(psv2.ok());
        SX_CHECK(psv2.Byte(0) == 0u);
    }

    // 8. F46, issue #176: a hull program whose factors come from its own
    //    control points declares one input element for them and reads one
    //    control point per factor through loadInput in the patch constant
    //    function; dxil.dll decides whether the reads are spelled right.
    {
        blackwall::rdna2::NativeProgram prog = BaseProgram(blackwall::rdna2::HwStage::Hs);
        prog.hs_patch_constants_from_control_points = true;
        prog.hs_input_control_points = 4u;
        const LiftResult r = Lift(prog);
        SX_CHECK(r.ok);
        const Parts parts = SplitContainer(r.dxbc);
        const Psv0View psv = ReadPsv0(parts);
        SX_CHECK(psv.ok());
        SX_CHECK(psv.Byte(24) == 3u);  // PSVShaderKind::Hull
        SX_CHECK(psv.U32(0) == 4u);    // the declared control point count
        SX_CHECK(psv.Byte(28) == 4u);  // one input element per control point
        const std::vector<uint8_t>* psg1 = FindPart(parts, "PSG1");
        SX_CHECK(psg1 != nullptr);
        SX_CHECK(ReadU32(*psg1, 0) == 4u);  // three edges and one inside factor

        // The factors are reads now, not the declared constants: the module
        // differs from the same program lifted without the flag.
        blackwall::rdna2::NativeProgram declared = BaseProgram(blackwall::rdna2::HwStage::Hs);
        declared.hs_input_control_points = 4u;
        const LiftResult declared_r = Lift(declared);
        SX_CHECK(declared_r.ok);
        SX_CHECK(declared_r.dxbc != r.dxbc);

        const blackwall::dxil::DxilValidationResult vr = Validate(r.dxbc);
        if (vr.available && !vr.passed) {
            std::cerr << "[test_rdna2_stages] dxil.dll refused the hull control-point "
                         "reads: " << vr.error << "\n";
        }
        if (vr.available) SX_CHECK(vr.passed);
    }

    // 9. F46, issue #176: the per-hash override loader.  A file named by the
    //    container's own hash replaces the translation; a file for another
    //    stage, or a torn one, is refused rather than skipped; no file, and no
    //    directory, translate exactly as before.
    {
        const LiftResult vs = Lift(BaseProgram(blackwall::rdna2::HwStage::Ls));
        SX_CHECK(vs.ok);
        // The lifted container is a plain DXBC container with no Xbox-private
        // chunk, so its own translation passes it through unchanged.
        blackwall::ShaderTranslationResult plain{};
        SX_CHECK(blackwall::TranslateXboxShaderToPc(vs.dxbc, plain).ok());
        SX_CHECK(plain.pc_bytecode == vs.dxbc);
        SX_CHECK(plain.source_info.stage == blackwall::ShaderStage::Vertex);

        const std::filesystem::path dir =
            std::filesystem::temp_directory_path() / "blackwall-f46-override-test";
        std::filesystem::create_directories(dir);
        char name[32];
        std::snprintf(name, sizeof(name), "%016llx.dxil",
                      static_cast<unsigned long long>(plain.source_info.content_hash));
        const std::filesystem::path file = dir / name;
        std::error_code ec;
        std::filesystem::remove(file, ec);

        _putenv_s("BLACKWALL_SHADER_OVERRIDE_DIR", dir.string().c_str());
        // No file for the hash: the translation is the module itself.
        blackwall::ShaderTranslationResult none{};
        SX_CHECK(blackwall::TranslateXboxShaderToPc(vs.dxbc, none).ok());
        SX_CHECK(none.pc_bytecode == vs.dxbc);

        // An override for the hash: the translation answers it, and the
        // translation's own hash is the override's.  The override is another
        // vertex module - the one whose position export was pointed at a
        // parameter - so it passes the stage check.
        blackwall::rdna2::NativeProgram attr_prog = BaseProgram(blackwall::rdna2::HwStage::Ls);
        uint32_t* attr_words = reinterpret_cast<uint32_t*>(attr_prog.code.data());
        attr_words[7] = (0x3Eu << 26) | (5u << 4) | 0xFu;  // exp param5, not pos3
        const LiftResult other = Lift(attr_prog);
        SX_CHECK(other.ok);
        SX_CHECK(other.dxbc != vs.dxbc);
        {
            std::ofstream out(file, std::ios::binary);
            SX_CHECK(out.good());
            out.write(reinterpret_cast<const char*>(other.dxbc.data()),
                      static_cast<std::streamsize>(other.dxbc.size()));
        }
        blackwall::ShaderTranslationResult swapped{};
        SX_CHECK(blackwall::TranslateXboxShaderToPc(vs.dxbc, swapped).ok());
        SX_CHECK(swapped.pc_bytecode == other.dxbc);
        SX_CHECK(swapped.translated_hash ==
                 blackwall::HashShaderBytes(other.dxbc.data(), other.dxbc.size()));

        // An override written for another stage is refused, not skipped: the
        // file is now a hull module standing in for a vertex hash.
        {
            std::ofstream out(file, std::ios::binary);
            SX_CHECK(out.good());
            const LiftResult hull = Lift(BaseProgram(blackwall::rdna2::HwStage::Hs));
            SX_CHECK(hull.ok);
            out.write(reinterpret_cast<const char*>(hull.dxbc.data()),
                      static_cast<std::streamsize>(hull.dxbc.size()));
        }
        blackwall::ShaderTranslationResult wrong_stage{};
        SX_CHECK(!blackwall::TranslateXboxShaderToPc(vs.dxbc, wrong_stage).ok());

        // A torn override is refused too.
        {
            std::ofstream out(file, std::ios::binary);
            SX_CHECK(out.good());
            out.write(reinterpret_cast<const char*>(other.dxbc.data()),
                      static_cast<std::streamsize>(other.dxbc.size() / 2u));
        }
        blackwall::ShaderTranslationResult torn{};
        SX_CHECK(!blackwall::TranslateXboxShaderToPc(vs.dxbc, torn).ok());

        // Without the variable the translation is the module itself again.
        _putenv_s("BLACKWALL_SHADER_OVERRIDE_DIR", "");
        blackwall::ShaderTranslationResult cleared{};
        SX_CHECK(blackwall::TranslateXboxShaderToPc(vs.dxbc, cleared).ok());
        SX_CHECK(cleared.pc_bytecode == vs.dxbc);

        std::filesystem::remove_all(dir, ec);
    }

    // 10. Issue #459: the 11 MIMG packed-channel and half-precision forms.  Each
    //     one lifts whole in a compute program, is not named as a gap, and
    //     dxil.dll accepts the module the lowering wrote (a wrong intrinsic name,
    //     signature or operand type is what the validator refuses).
    {
        struct Form {
            uint32_t opcode;
            const char* name;
            uint32_t dmask;
            bool sampled;
        };
        const Form forms[] = {
            {0x061, "image_gather4h", 0x1, true},
            {0x062, "image_gather4h_pck", 0x3, true},
            {0x063, "image_gather8h_pck", 0x1, true},
            {0x070, "image_load_pck2", 0x3, false},
            {0x071, "image_load_pck4", 0x1, false},
            {0x073, "image_load_mip_pck2", 0x1, false},
            {0x074, "image_load_mip_pck4", 0x1, false},
            {0x076, "image_store_pck2", 0x3, false},
            // The decoder models a full four-channel DMASK on the packed stores
            // (the ISA calls it illegal past two/one components); validating it
            // covers the direct four-component write as well as the partial-mask
            // read-modify-write the two lines above exercise.
            {0x076, "image_store_pck2", 0xF, false},
            {0x077, "image_store_pck4", 0x1, false},
            {0x079, "image_store_mip_pck2", 0x1, false},
            {0x07a, "image_store_mip_pck4", 0x1, false},
        };
        std::vector<std::vector<uint8_t>> modules;
        for (const Form& f : forms) {
            const blackwall::rdna2::NativeProgram prog =
                MimgFormProgram(f.opcode, f.dmask, f.sampled);
            // Optimizer off first: dxil.dll validation and the distinctness
            // check below both look at the lowering's own stream.
            blackwall::rdna2::LiftOptions unoptimized{};
            unoptimized.optimize = false;
            std::vector<uint8_t> unoptimized_dxbc;
            blackwall::rdna2::LiftReport unoptimized_report{};
            const blackwall::Status ust = blackwall::rdna2::LiftRdna2ToDxil(
                prog, unoptimized_dxbc, unoptimized, &unoptimized_report);
            if (!ust.ok()) {
                std::cerr << "[test_rdna2_stages] " << f.name << " lift failed: "
                          << ust.message << "\n";
            }
            SX_CHECK(ust.ok());
            for (const std::string& op : unoptimized_report.unsupported_opcodes) {
                SX_CHECK(op != f.name);
            }
            const blackwall::dxil::DxilValidationResult uvr = Validate(unoptimized_dxbc);
            if (uvr.available && !uvr.passed) {
                std::cerr << "[test_rdna2_stages] dxil.dll refused " << f.name
                          << " (optimizer off): '" << uvr.error << "'\n";
            }
            if (uvr.available) SX_CHECK(uvr.passed);
            modules.push_back(std::move(unoptimized_dxbc));

            const LiftResult r = LiftWithReport(prog);
            if (!r.ok) {
                std::cerr << "[test_rdna2_stages] " << f.name << " lift failed: " << r.error
                          << "\n";
            }
            SX_CHECK(r.ok);
            for (const std::string& op : r.report.unsupported_opcodes) {
                SX_CHECK(op != f.name);
            }
            const blackwall::dxil::DxilValidationResult vr = Validate(r.dxbc);
            if (vr.available && !vr.passed) {
                std::cerr << "[test_rdna2_stages] dxil.dll refused " << f.name << ": '"
                          << vr.error << "'\n";
            }
            if (vr.available) SX_CHECK(vr.passed);
        }
        // The eleven forms must be eleven distinct modules: a lowering that
        // ignored its mip level or coordinate base would collapse the mip form
        // onto its non-mip sibling.
        for (size_t i = 0; i < modules.size(); ++i) {
            for (size_t j = i + 1u; j < modules.size(); ++j) {
                if (modules[i] == modules[j]) {
                    std::cerr << "[test_rdna2_stages] " << forms[i].name << " dmask "
                              << forms[i].dmask << " and " << forms[j].name << " dmask "
                              << forms[j].dmask << " lifted to the same module\n";
                    SX_CHECK(false);
                }
            }
        }
    }

    // 11. Issue #630: the eight un-packed multi-element image forms.  Each one
    //     lifts whole in a compute program, is not named as a gap, and dxil.dll
    //     accepts the module the lowering wrote with the optimizer off and on.
    //     The `_by4` forms select one component (four elements, one dword each)
    //     and the `_by2` forms select two (two elements, two dwords each), which
    //     is the span the decoder declares for them.
    {
        struct Form {
            uint32_t opcode;
            const char* name;
            uint32_t dmask;
        };
        const Form forms[] = {
            {0x042, "image_load_by2", 0x3},
            {0x043, "image_load_by4", 0x1},
            {0x04a, "image_load_mip_by2", 0x3},
            {0x04b, "image_load_mip_by4", 0x1},
            {0x052, "image_store_by2", 0x3},
            {0x053, "image_store_by4", 0x1},
            {0x05a, "image_store_mip_by2", 0x3},
            {0x05b, "image_store_mip_by4", 0x1},
        };
        for (const Form& f : forms) {
            const blackwall::rdna2::NativeProgram prog = MimgFormProgram(f.opcode, f.dmask, false);
            blackwall::rdna2::LiftOptions unoptimized{};
            unoptimized.optimize = false;
            std::vector<uint8_t> unoptimized_dxbc;
            blackwall::rdna2::LiftReport unoptimized_report{};
            const blackwall::Status ust = blackwall::rdna2::LiftRdna2ToDxil(
                prog, unoptimized_dxbc, unoptimized, &unoptimized_report);
            if (!ust.ok()) {
                std::cerr << "[test_rdna2_stages] " << f.name << " lift failed: "
                          << ust.message << "\n";
            }
            SX_CHECK(ust.ok());
            SX_CHECK(unoptimized_report.unsupported_opcodes.empty());
            const blackwall::dxil::DxilValidationResult uvr = Validate(unoptimized_dxbc);
            if (uvr.available && !uvr.passed) {
                std::cerr << "[test_rdna2_stages] dxil.dll refused " << f.name
                          << " (optimizer off): '" << uvr.error << "'\n";
            }
            if (uvr.available) SX_CHECK(uvr.passed);

            const LiftResult r = LiftWithReport(prog);
            if (!r.ok) {
                std::cerr << "[test_rdna2_stages] " << f.name << " lift failed: " << r.error
                          << "\n";
            }
            SX_CHECK(r.ok);
            SX_CHECK(r.report.unsupported_opcodes.empty());
            const blackwall::dxil::DxilValidationResult vr = Validate(r.dxbc);
            if (vr.available && !vr.passed) {
                std::cerr << "[test_rdna2_stages] dxil.dll refused " << f.name << ": '"
                          << vr.error << "'\n";
            }
            if (vr.available) SX_CHECK(vr.passed);
        }
    }

    std::cout << "[PASS] test_rdna2_stages (hull, domain and geometry stages; SM 6.6 sampler "
                 "binding; lib_6_6 DXR exports and the inline RayQuery traversal loop; "
                 "F46 vertex OutputPositionPresent, hull control-point reads and the "
                 "shader override loader; MIMG packed-channel and half-precision forms; "
                 "un-packed multi-element image forms)\n";
    return 0;
}
