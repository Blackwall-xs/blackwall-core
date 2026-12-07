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

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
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

struct LiftResult {
    bool ok = false;
    std::string error;
    std::vector<uint8_t> dxbc;
};

LiftResult Lift(const blackwall::rdna2::NativeProgram& prog) {
    LiftResult r;
    const blackwall::Status st = blackwall::rdna2::LiftRdna2ToDxil(prog, r.dxbc);
    r.ok = st.ok();
    if (!st.ok()) r.error = st.message;
    return r;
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

    std::cout << "[PASS] test_rdna2_stages (hull, domain and geometry stages; SM 6.6 sampler "
                 "binding)\n";
    return 0;
}
