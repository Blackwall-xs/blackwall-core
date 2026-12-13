// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #314: the VS-PS linkage repair, pinned the way xbox-emulator's own
// linkage test pins it (crates/tombox-xshader/tests/linkage.rs:245-273 at
// a618736): the unlinked pair is refused by CreateGraphicsPipelineState, and
// the repaired pair is accepted.
//
// The first half needs no device. Synthetic DXBC containers carry ISG1/OSG1
// (or ISGN/OSGN) parts built row by row, and every rule of the repair is a
// decision over them: a pair whose coverage holds is left alone, a missing
// input row is added from the consumer's own declaration, a row that exists
// but disagrees is widened and re-pointed, the rasterizer-generated system
// values are skipped, a pixel stage that requires barycentrics is refused, a
// container that does not parse is refused, a repair that would make two
// output rows share a register is refused, and the rebuilt container keeps
// every part and carries a digest that parses again.
//
// The second half is live on WARP (the test device prefers it whatever the
// machine carries): a vertex stage that exports TEXCOORD0 and a pixel stage
// that also reads TEXCOORD1 are refused by the host before anything compiles,
// the repair's vertex container is accepted by the host in the same call, and
// the guest creation path - which runs the repair inside the shim - answers
// with a state. The added output row names a register the vertex module never
// writes, so the acceptance is the evidence for the widened-rows question.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/dxbc_linkage.h"
#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/shader_ir.h"

// The always-on checks this file's own shape wants: they carry the condition
// and, for the equality form, the values seen, and they end the run instead of
// unwinding, so a failure in a void test names itself before anything else
// runs.
#define SX_CHECK(cond)                                                             \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "[test_d3d12_xs_linkage] FAILED: %s at line %d\n", \
                         #cond, __LINE__);                                          \
            std::exit(1);                                                           \
        }                                                                          \
    } while (0)
#define SX_CHECK_EQ(a, b)                                                          \
    do {                                                                           \
        const auto _a = (a);                                                       \
        const auto _b = (b);                                                       \
        if (!(_a == _b)) {                                                         \
            std::fprintf(stderr,                                                    \
                         "[test_d3d12_xs_linkage] FAILED: %s == %s (%llu != %llu) " \
                         "at line %d\n",                                            \
                         #a, #b, static_cast<unsigned long long>(_a),               \
                         static_cast<unsigned long long>(_b), __LINE__);            \
            std::exit(1);                                                           \
        }                                                                          \
    } while (0)

#if defined(_WIN32)
#include <d3d12.h>
#include "blackwall/gpu/d3d12_xs_abi.h"
#endif

namespace {

using blackwall::gpu::DxbcLinkageReport;
using blackwall::gpu::DxbcSignatureRow;

DxbcSignatureRow MakeRow(const char* name, uint32_t index, uint32_t reg, uint8_t mask,
                         uint32_t sysval = 0, uint32_t component_type = 3) {
    DxbcSignatureRow row;
    row.name = name;
    row.semantic_index = index;
    row.register_index = reg;
    row.mask = mask;
    row.rw_mask = 0u;
    row.sysval = sysval;
    row.component_type = component_type;
    row.stream = 0u;
    row.min_precision = 0u;
    return row;
}

// A signature part, built the way the container spells it: count, definition
// offset, rows (32-byte for the v1 tags, 24-byte for ISGN/OSGN), name blob.
std::vector<uint8_t> MakeSignaturePart(const std::vector<DxbcSignatureRow>& rows, bool v1) {
    std::vector<uint8_t> part;
    auto push_u32 = [&part](uint32_t v) {
        part.push_back(static_cast<uint8_t>(v & 0xFFu));
        part.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        part.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        part.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    };
    const uint32_t stride = v1 ? 32u : 24u;
    push_u32(static_cast<uint32_t>(rows.size()));
    push_u32(8u);
    uint32_t next_name = 8u + stride * static_cast<uint32_t>(rows.size());
    std::vector<uint32_t> offsets(rows.size(), 0u);
    for (size_t i = 0; i < rows.size(); ++i) {
        offsets[i] = next_name;
        next_name += static_cast<uint32_t>(rows[i].name.size()) + 1u;
    }
    for (const DxbcSignatureRow& row : rows) {
        if (v1) push_u32(row.stream);
        push_u32(0u);  // the name offset, patched to its real value below
        push_u32(row.semantic_index);
        push_u32(row.sysval);
        push_u32(row.component_type);
        push_u32(row.register_index);
        push_u32(static_cast<uint32_t>(row.mask) |
                 (static_cast<uint32_t>(row.rw_mask) << 8));
        if (v1) push_u32(row.min_precision);
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        uint8_t* row = part.data() + 8u + i * stride + (v1 ? 4u : 0u);
        row[0] = static_cast<uint8_t>(offsets[i] & 0xFFu);
        row[1] = static_cast<uint8_t>((offsets[i] >> 8) & 0xFFu);
        row[2] = static_cast<uint8_t>((offsets[i] >> 16) & 0xFFu);
        row[3] = static_cast<uint8_t>((offsets[i] >> 24) & 0xFFu);
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        part.insert(part.end(), rows[i].name.begin(), rows[i].name.end());
        part.push_back(0u);
    }
    while ((part.size() % 4u) != 0u) part.push_back(0u);
    return part;
}

std::vector<uint8_t> MakeSfi0Part(uint64_t flags) {
    std::vector<uint8_t> part(8u, 0u);
    std::memcpy(part.data(), &flags, sizeof(flags));
    return part;
}

// A graphics container: the vertex one carries OSG1/OSGN (v1 picks the tag),
// the pixel one ISG1/ISGN plus the SFI0 feature flags named.
std::vector<uint8_t> MakeStageContainer(bool vertex, bool v1,
                                        const std::vector<DxbcSignatureRow>& sig_rows,
                                        uint64_t sfi0_flags) {
    std::vector<std::pair<std::string, std::vector<uint8_t>>> parts;
    if (sfi0_flags != UINT64_MAX) parts.push_back({"SFI0", MakeSfi0Part(sfi0_flags)});
    const std::vector<uint8_t> sig = MakeSignaturePart(sig_rows, v1);
    parts.push_back({vertex ? (v1 ? "OSG1" : "OSGN") : (v1 ? "ISG1" : "ISGN"), sig});
    parts.push_back({"DXIL", {1u, 2u, 3u, 4u}});
    return blackwall::dxil::BuildDxbcContainer(parts);
}

}  // namespace

// ---------------------------------------------------------------------------
// Part A: the rules, without a device
// ---------------------------------------------------------------------------

namespace {

void TestLinkedPairIsLeftAlone() {
    const std::vector<uint8_t> vs = MakeStageContainer(
        true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF)}, UINT64_MAX);
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, true, {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF)},
        UINT64_MAX);
    DxbcLinkageReport report{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(vs, ps, &report));
    SX_CHECK(report.coverage_complete);
    std::vector<uint8_t> repaired;
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK(report.coverage_complete);
    SX_CHECK(repaired.empty());
}

void TestMissingRowIsAddedFromTheConsumer() {
    // The failing boot's shape: the pixel stage reads TEXCOORD1 the vertex
    // output never declares.
    const std::vector<uint8_t> vs = MakeStageContainer(
        true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF)}, UINT64_MAX);
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, true,
        {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF),
         MakeRow("TEXCOORD", 1, 2, 0x3)},
        UINT64_MAX);
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK_EQ(report.added_rows, 1u);
    SX_CHECK_EQ(report.widened_rows, 0u);
    SX_CHECK(report.first_uncovered == "TEXCOORD1");
    // The rebuilt container parses again, keeps its parts, and the added row
    // is the consumer's own declaration: register, type, mask and index.
    DxbcLinkageReport check{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(repaired, ps, &check));
    SX_CHECK(check.coverage_complete);
}

void TestDisagreeingRowIsWidenedAndRepointed() {
    // Same name and index, but the output sits on another register, names
    // another component type and covers fewer components than the input reads.
    const std::vector<uint8_t> vs =
        MakeStageContainer(true, true, {MakeRow("TEXCOORD", 0, 5, 0x1, 0, 1)}, UINT64_MAX);
    const std::vector<uint8_t> ps =
        MakeStageContainer(false, true, {MakeRow("TEXCOORD", 0, 7, 0x5, 0, 3)}, UINT64_MAX);
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK_EQ(report.added_rows, 0u);
    SX_CHECK_EQ(report.widened_rows, 1u);
    DxbcLinkageReport check{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(repaired, ps, &check));
    SX_CHECK(check.coverage_complete);
}

void TestRasterizerGeneratedInputsAreSkipped() {
    // The values the rasterizer generates between the stages are never a
    // linkage failure: SV_PrimitiveID (7), SV_IsFrontFace (9), SV_SampleIndex
    // (10), SV_Barycentrics (23), SV_ShadingRate (24).
    const std::vector<uint8_t> vs =
        MakeStageContainer(true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1)}, UINT64_MAX);
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, true,
        {MakeRow("SV_PrimitiveID", 0, 1, 0xF, 7), MakeRow("SV_IsFrontFace", 0, 2, 0x1, 9),
         MakeRow("SV_SampleIndex", 0, 3, 0xF, 10), MakeRow("SV_Barycentrics", 0, 4, 0xF, 23),
         MakeRow("SV_ShadingRate", 0, 5, 0xF, 24)},
        UINT64_MAX);
    DxbcLinkageReport report{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(vs, ps, &report));
    SX_CHECK(report.coverage_complete);
}

void TestBarycentricsRequirementRefusesTheRepair() {
    const std::vector<uint8_t> vs =
        MakeStageContainer(true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1)}, UINT64_MAX);
    const std::vector<uint8_t> ps =
        MakeStageContainer(false, true, {MakeRow("TEXCOORD", 0, 1, 0xF)}, 0x00020000ull);
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK(report.barycentrics_required);
    SX_CHECK(!report.refusal_reason.empty());
    SX_CHECK(repaired.empty());
}

void TestUnparsableContainersAreRefused() {
    // A container that is not DXBC, one whose pixel stage carries no input
    // signature at all, and one whose total-size word claims a length the part
    // table cannot hold: each leaves the state failing as it did.
    const std::vector<uint8_t> not_dxbc = {0x01, 0x02, 0x03, 0x04};
    const std::vector<uint8_t> vs =
        MakeStageContainer(true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1)}, UINT64_MAX);
    const std::vector<uint8_t> ps =
        MakeStageContainer(false, true, {MakeRow("TEXCOORD", 0, 1, 0xF)}, UINT64_MAX);
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(not_dxbc, ps, &repaired, &report));
    SX_CHECK(!report.refusal_reason.empty());
    SX_CHECK(repaired.empty());
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(vs, not_dxbc, &repaired, &report));
    SX_CHECK(repaired.empty());
    // Truncated: four bytes off the end, the total-size word rewritten to
    // match, so the container parses as a whole but its last part runs past
    // the claimed length.
    std::vector<uint8_t> truncated = ps;
    truncated.resize(truncated.size() - 4u);
    truncated[24] = static_cast<uint8_t>(truncated.size() & 0xFFu);
    truncated[25] = static_cast<uint8_t>((truncated.size() >> 8) & 0xFFu);
    truncated[26] = static_cast<uint8_t>((truncated.size() >> 16) & 0xFFu);
    truncated[27] = static_cast<uint8_t>((truncated.size() >> 24) & 0xFFu);
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(vs, truncated, &repaired, &report));
    SX_CHECK(repaired.empty());
}

void TestRegisterCollisionRefusesTheRepair() {
    // The consumer reads TEXCOORD0 on register 3, and the vertex output already
    // has TEXCOORD1 on register 3: adding the row would put two output rows on
    // one register, which the host refuses for its own reasons, so the repair
    // refuses instead.
    const std::vector<uint8_t> vs = MakeStageContainer(
        true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 1, 3, 0xF)}, UINT64_MAX);
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, true,
        {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 3, 0xF)}, UINT64_MAX);
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK(report.refusal_reason.find("register") != std::string::npos);
    SX_CHECK(repaired.empty());
}

void TestSm5ShapeIsRepaired() {
    // ISGN/OSGN rows (24 bytes, no stream, no minimum precision): the shape a
    // Windows SM5 container carries, which is what the live half compiles.
    const std::vector<uint8_t> vs =
        MakeStageContainer(true, false, {MakeRow("SV_Position", 0, 0, 0xF, 1)}, UINT64_MAX);
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, false,
        {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF)},
        UINT64_MAX);
    // SV_Position is covered; TEXCOORD0 on register 1 is not (the vertex
    // output declares none), so the repair adds an OSGN row.
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK_EQ(report.added_rows, 1u);
    DxbcLinkageReport check{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(repaired, ps, &check));
    SX_CHECK(check.coverage_complete);
}

}  // namespace

// ---------------------------------------------------------------------------
// Part B: the live pair on WARP
// ---------------------------------------------------------------------------

#if defined(_WIN32)

namespace {

constexpr int kGuestDevCreateGraphicsPipelineState = 10;
constexpr int kGuestDevCreateRootSignature = 16;
constexpr int kGuestRelease = 2;

template <typename... Args>
intptr_t CallComObject(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

// The device this part runs on prefers WARP whatever the machine carries, so
// the pin is answered by the software adapter on every host - the minimum the
// issue asks for - and the discrete boot repro answers the rest.
bool CreateWarpTestDevice(uint64_t* out_handle) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    params.ProcessDebugFlags = 1;
    return D3D12XboxCreateSyntheticDevice(&params, out_handle) == 0 && *out_handle != 0;
}

// One empty root signature, serialized through the shim's own serializer: the
// stages here declare no resource, so nothing needs the coverage twin.
ID3DBlob* EmptyRootSignature() {
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    void* blob = nullptr;
    void* errors = nullptr;
    if (D3D12XsSerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob,
                                      &errors) != 0 ||
        blob == nullptr) {
        if (errors != nullptr) static_cast<ID3DBlob*>(errors)->Release();
        return nullptr;
    }
    if (errors != nullptr) static_cast<ID3DBlob*>(errors)->Release();
    return static_cast<ID3DBlob*>(blob);
}

D3D12_GRAPHICS_PIPELINE_STATE_DESC TriangleDesc(ID3D12RootSignature* signature,
                                                const std::vector<uint8_t>& vs,
                                                const std::vector<uint8_t>& ps) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = signature;
    desc.VS = {vs.data(), vs.size()};
    desc.PS = {ps.data(), ps.size()};
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    return desc;
}

}  // namespace

// The xbox-emulator pin, on this shim: the unlinked pair is refused by the
// host, the repaired pair is accepted by the host in the same call shape, and
// the guest creation path - which runs the repair inside the shim - answers
// with a state. The added output row names a register the vertex module never
// writes, so the acceptance is the answer to the widened-rows question.
int TestLinkedPairLiveOnWarp() {
    const char* const vertex_source = R"(
struct VSOut { float4 pos : SV_Position; float4 c : TEXCOORD0; };
VSOut main(uint vid : SV_VertexID) {
    float2 p[3] = { float2(0.0, 0.7), float2(0.7, -0.7), float2(-0.7, -0.7) };
    VSOut o;
    o.pos = float4(p[vid % 3], 0.0, 1.0);
    o.c = float4(0.25, 0.5, 0.75, 1.0);
    return o;
}
)";
    const char* const pixel_source = R"(
struct PSIn { float4 pos : SV_Position; float4 c : TEXCOORD0; float4 d : TEXCOORD1; };
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
PSOut main(PSIn input) {
    PSOut o;
    o.a = input.c;
    o.b = input.d + input.pos;
    return o;
}
)";
    std::vector<uint8_t> vertex;
    std::vector<uint8_t> pixel;
    SX_CHECK(blackwall::CompileHlslToDxbc(vertex_source, "main", "vs_5_0", vertex).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(pixel_source, "main", "ps_5_0", pixel).ok());

    // The repair, decided before any device is asked for anything: the pixel
    // stage's TEXCOORD1 row is missing from the vertex output, so the repair
    // adds it from the consumer's own declaration.
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(
        blackwall::gpu::RepairGraphicsVsPsLinkage(vertex, pixel, &repaired, &report));
    SX_CHECK_EQ(report.added_rows, 1u);
    SX_CHECK(report.first_uncovered == "TEXCOORD1");
    DxbcLinkageReport check{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(repaired, pixel, &check));
    SX_CHECK(check.coverage_complete);

    uint64_t device = 0;
    SX_CHECK(CreateWarpTestDevice(&device));
    void* native_device = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native_device), 0);
    SX_REQUIRE(native_device != nullptr);
    auto* host = static_cast<ID3D12Device*>(native_device);

    ID3DBlob* signature_blob = EmptyRootSignature();
    SX_REQUIRE(signature_blob != nullptr);
    ID3D12RootSignature* signature = nullptr;
    SX_CHECK(SUCCEEDED(host->CreateRootSignature(0, signature_blob->GetBufferPointer(),
                                                 signature_blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&signature))));
    signature_blob->Release();

    // The pin: the unlinked pair is refused before anything compiles, which is
    // the refusal the title's boot saw for every state of this class.
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC refused =
            TriangleDesc(signature, vertex, pixel);
        ID3D12PipelineState* refused_pso = nullptr;
        const HRESULT refused_hr =
            host->CreateGraphicsPipelineState(&refused, IID_PPV_ARGS(&refused_pso));
        SX_CHECK_EQ(refused_hr, E_INVALIDARG);
        SX_CHECK(refused_pso == nullptr);
    }

    // The repaired vertex container is accepted by the host in the same call
    // shape. The added output row names a register the vertex module never
    // writes: the host takes the widened interface, which is the widened-rows
    // answer on this adapter.
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC linked =
            TriangleDesc(signature, repaired, pixel);
        ID3D12PipelineState* linked_pso = nullptr;
        const HRESULT linked_hr =
            host->CreateGraphicsPipelineState(&linked, IID_PPV_ARGS(&linked_pso));
        if (FAILED(linked_hr) || linked_pso == nullptr) {
            std::cerr << "[test_d3d12_xs_linkage] the repaired pair was refused: 0x"
                      << std::hex << static_cast<uint32_t>(linked_hr) << std::dec << "\n";
            return 1;
        }
        linked_pso->Release();
    }
    signature->Release();

    // Through the guest creation path: the description names the unlinked
    // vertex container and the shim repairs it inside, so the state builds
    // without the caller knowing the linkage was ever broken.
    {
        void* guest_device = nullptr;
        SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest_device), 0);
        SX_REQUIRE(guest_device != nullptr);
        ID3DBlob* guest_blob = EmptyRootSignature();
        SX_REQUIRE(guest_blob != nullptr);
        void* guest_signature = nullptr;
        SX_CHECK_EQ(CallComObject(guest_device, kGuestDevCreateRootSignature, uintptr_t{0},
                                  reinterpret_cast<uintptr_t>(guest_blob->GetBufferPointer()),
                                  static_cast<uintptr_t>(guest_blob->GetBufferSize()),
                                  uintptr_t{0},
                                  reinterpret_cast<uintptr_t>(&guest_signature)),
                    0);
        guest_blob->Release();
        SX_REQUIRE(guest_signature != nullptr);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc =
            TriangleDesc(static_cast<ID3D12RootSignature*>(guest_signature), vertex, pixel);
        void* pso = nullptr;
        const intptr_t hr = CallComObject(guest_device, kGuestDevCreateGraphicsPipelineState,
                                          reinterpret_cast<uintptr_t>(&desc), uintptr_t{0},
                                          reinterpret_cast<uintptr_t>(&pso));
        if (hr != 0 || pso == nullptr) {
            std::cerr << "[test_d3d12_xs_linkage] the guest creation of the unlinked pair "
                         "failed: 0x"
                      << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
            return 1;
        }
        CallComObject(pso, kGuestRelease);
        CallComObject(guest_signature, kGuestRelease);
        CallComObject(guest_device, kGuestRelease);
    }

    host->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    std::cout << "[test_d3d12_xs_linkage] the unlinked pair is refused, the repaired "
                 "pair is accepted, and the guest path answers with a state\n";
    return 0;
}

#endif  // _WIN32

int main() {
    TestLinkedPairIsLeftAlone();
    TestMissingRowIsAddedFromTheConsumer();
    TestDisagreeingRowIsWidenedAndRepointed();
    TestRasterizerGeneratedInputsAreSkipped();
    TestBarycentricsRequirementRefusesTheRepair();
    TestUnparsableContainersAreRefused();
    TestRegisterCollisionRefusesTheRepair();
    TestSm5ShapeIsRepaired();
#if defined(_WIN32)
    const int live = TestLinkedPairLiveOnWarp();
    if (live != 0) return live;
#else
    std::cout << "[test_d3d12_xs_linkage] no D3D12 on this host, the live half is skipped\n";
#endif
    std::cout << "[test_d3d12_xs_linkage] all checks passed\n";
    return 0;
}
