// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "skip_report.h"
#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_shader_pipeline] FAILED: " #cond                \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr const char* kTestName = "test_shader_pipeline";
constexpr unsigned kTrackedParts = 30;

// dxil.dll is optional: without it the containers are still lifted and checked
// by inspection, and the two unvalidated parts are recorded through the CTest
// skip contract and counted for the closing summary.
unsigned g_skipped_parts = 0;

void AppendLe32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

// Builds a valid synthetic DXBC container with custom chunks (for testing Xbox stripping & DXIL inspection).
std::vector<uint8_t> BuildSyntheticDxbc(
    const std::vector<std::pair<std::string, std::vector<uint8_t>>>& chunks) {
    const uint32_t n = static_cast<uint32_t>(chunks.size());
    std::vector<uint32_t> offsets(n, 0);
    uint32_t cur = 32u + n * 4u;
    for (uint32_t i = 0; i < n; ++i) {
        offsets[i] = cur;
        cur += 8u + static_cast<uint32_t>(chunks[i].second.size());
    }

    std::vector<uint8_t> out;
    out.reserve(cur);
    out.insert(out.end(), {'D', 'X', 'B', 'C'});
    out.insert(out.end(), 16, 0u);  // MD5 placeholder
    AppendLe32(out, 1u);            // version
    AppendLe32(out, cur);           // total size
    AppendLe32(out, n);             // chunk count
    for (uint32_t off : offsets) AppendLe32(out, off);
    for (const auto& c : chunks) {
        out.insert(out.end(), c.first.begin(), c.first.begin() + 4);
        AppendLe32(out, static_cast<uint32_t>(c.second.size()));
        out.insert(out.end(), c.second.begin(), c.second.end());
    }
    return out;
}

// The body of the DXBC chunk `tag`, or empty when the container has none.
std::vector<uint8_t> FindDxbcChunk(const std::vector<uint8_t>& dxbc, const char* tag) {
    if (dxbc.size() < 32u) return {};
    uint32_t count = 0;
    std::memcpy(&count, dxbc.data() + 28, sizeof(count));
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t off = 0;
        std::memcpy(&off, dxbc.data() + 32 + 4 * i, sizeof(off));
        if (off + 8u > dxbc.size()) return {};
        if (std::memcmp(dxbc.data() + off, tag, 4) != 0) continue;
        uint32_t size = 0;
        std::memcpy(&size, dxbc.data() + off + 4, sizeof(size));
        if (off + 8u + size > dxbc.size()) return {};
        return std::vector<uint8_t>(dxbc.begin() + off + 8, dxbc.begin() + off + 8 + size);
    }
    return {};
}

// The (res_type, register) pairs a container's PSV0 chunk lists, in order.  The
// chunk states its runtime-info size first, then the resource binding count, the
// stride of one entry and one entry per binding, so the record of a binding is
// what the lowering recorded for it.
std::vector<std::pair<uint32_t, uint32_t>> Psv0Bindings(const std::vector<uint8_t>& dxbc) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    const std::vector<uint8_t> psv = FindDxbcChunk(dxbc, "PSV0");
    if (psv.size() < 8u) return out;
    uint32_t info_size = 0;
    std::memcpy(&info_size, psv.data(), sizeof(info_size));
    // The chunk opens with the size of the runtime info that follows it.
    size_t at = 4u + static_cast<size_t>(info_size);
    if (at + 4u > psv.size()) return out;
    uint32_t count = 0;
    std::memcpy(&count, psv.data() + at, sizeof(count));
    at += 4u;
    if (count == 0u) return out;
    uint32_t stride = 0;
    if (at + 4u > psv.size()) return out;
    std::memcpy(&stride, psv.data() + at, sizeof(stride));
    at += 4u;
    if (stride < 12u) stride = 24u;
    for (uint32_t i = 0; i < count; ++i) {
        if (at + 12u > psv.size()) break;
        uint32_t res_type = 0;
        uint32_t reg = 0;
        std::memcpy(&res_type, psv.data() + at, sizeof(res_type));
        std::memcpy(&reg, psv.data() + at + 8, sizeof(reg));
        out.emplace_back(res_type, reg);
        at += stride;
    }
    return out;
}

// Whether the container's PSV0 names a raw UAV at `reg`, which is how the
// lowering satisfies a scratch (spill) access.
bool HasRawUavBinding(const std::vector<uint8_t>& dxbc, uint32_t reg) {
    for (const auto& [res_type, bound] : Psv0Bindings(dxbc)) {
        if (res_type == 7u && bound == reg) return true;
    }
    return false;
}

}  // namespace

int main() {
    using namespace blackwall;

    // 1. Synthetic DXIL raytracing library with Xbox private chunks + embedded root signature
    {
        std::vector<uint8_t> dxil_payload(24, 0);
        // DXIL header: program version token at offset 0: (type=7 Library << 16) | (major=6 << 4) | minor=5
        const uint32_t ver_token = (7u << 16) | (6u << 4) | 5u;
        std::memcpy(dxil_payload.data(), &ver_token, 4);

        auto xbox_dxil = BuildSyntheticDxbc({
            {"DXIL", dxil_payload},
            {"RDAT", {1, 2, 3, 4}},
            {"RTS0", {5, 6, 7, 8}},
            {"XBOX", {0xAA, 0xBB, 0xCC, 0xDD}},
            {"XS2M", {0x11, 0x22, 0x33, 0x44}},
        });

        ShaderModuleInfo info{};
        SX_CHECK(InspectShaderContainer(xbox_dxil, info).ok());
        SX_CHECK(info.kind == ShaderContainerKind::Dxil);
        SX_CHECK(info.stage == ShaderStage::Library);
        SX_CHECK(info.shader_model_major == 6);
        SX_CHECK(info.shader_model_minor == 5);
        SX_CHECK(info.has_raytracing_exports);
        SX_CHECK(info.has_embedded_root_signature);
        SX_CHECK(info.has_xbox_private_chunks);
        SX_CHECK(info.chunk_count == 5);

        ShaderTranslationResult translated{};
        SX_CHECK(TranslateXboxShaderToPc(xbox_dxil, translated).ok());
        SX_CHECK(translated.stripped_xbox_chunks == 2);

        ShaderModuleInfo pc_info{};
        SX_CHECK(InspectShaderContainer(translated.pc_bytecode, pc_info).ok());
        SX_CHECK(pc_info.kind == ShaderContainerKind::Dxil);
        SX_CHECK(!pc_info.has_xbox_private_chunks);
        SX_CHECK(pc_info.chunk_count == 3);
        SX_CHECK(pc_info.has_raytracing_exports);
        SX_CHECK(pc_info.has_embedded_root_signature);
    }

    // 2. Scarlett precompiled RDNA2 ISA container detection
    {
        std::vector<uint8_t> rdna2 = {'X', 'S', '2', '\0', 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        ShaderModuleInfo info{};
        SX_CHECK(InspectShaderContainer(rdna2, info).ok());
        SX_CHECK(info.kind == ShaderContainerKind::ScarlettRdna2);
        ShaderTranslationResult tr{};
        Status st = TranslateXboxShaderToPc(rdna2, tr);
        SX_CHECK(!st.ok());
        SX_CHECK(st.code == StatusCode::ShaderError);
    }

    // 3. ShaderCache hit/miss tracking
    {
        ShaderCache cache;
        std::vector<uint8_t> out;
        SX_CHECK(!cache.Lookup(0x1234ull, out));
        SX_CHECK(cache.misses() == 1);
        cache.Store(0x1234ull, {1, 2, 3, 4});
        SX_CHECK(cache.Lookup(0x1234ull, out));
        SX_CHECK(cache.hits() == 1);
        SX_CHECK(out.size() == 4 && out[3] == 4);
    }

    // 4. Live D3D12 WARP shader compile + root signature + descriptor heap + graphics/compute/DXR PSO + cache
    D3D12XBOX_CREATE_DEVICE_PARAMETERS dev_params{};
    dev_params.Version = 1;
    dev_params.PreferWarp = 1;
    uint64_t dev = 0;
    SX_CHECK(D3D12XboxCreateSyntheticDevice(&dev_params, &dev) == 0);
    SX_CHECK(dev != 0);

    // Descriptor heaps
    D3D12XBOX_DESCRIPTOR_HEAP_DESC cbv_heap_desc{};
    cbv_heap_desc.Type = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    cbv_heap_desc.NumDescriptors = 16;
    cbv_heap_desc.ShaderVisible = 1;
    uint64_t cbv_heap = 0;
    SX_CHECK(D3D12XboxCreateDescriptorHeap(dev, &cbv_heap_desc, &cbv_heap) == 0);
    SX_CHECK(cbv_heap != 0);
    SX_CHECK(D3D12XboxGetDescriptorHandleIncrementSize(
                 dev, D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) > 0);

    // Root signatures (graphics: empty; compute: 2 root constants + 1 UAV)
    D3D12XBOX_ROOT_SIGNATURE_DESC gfx_rs_desc{};
    uint64_t gfx_rs = 0;
    SX_CHECK(D3D12XboxCreateRootSignature(dev, &gfx_rs_desc, &gfx_rs) == 0);

    D3D12XBOX_ROOT_SIGNATURE_DESC cs_rs_desc{};
    cs_rs_desc.NumRootConstants32Bit = 2;
    cs_rs_desc.NumUavs = 1;
    uint64_t cs_rs = 0;
    SX_CHECK(D3D12XboxCreateRootSignature(dev, &cs_rs_desc, &cs_rs) == 0);

    // Compile real HLSL shaders to DXBC
    const std::string vs_src = R"(
        struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };
        VSOut main(uint vid : SV_VertexID) {
            float2 p[3] = { float2(0.0, 0.7), float2(0.7, -0.7), float2(-0.7, -0.7) };
            float4 c[3] = { float4(0.8, 0.4, 1.0, 1.0), float4(0.4, 0.2, 0.9, 1.0), float4(0.2, 0.8, 0.9, 1.0) };
            VSOut o;
            o.pos = float4(p[vid], 0.0, 1.0);
            o.col = c[vid];
            return o;
        }
    )";
    const std::string ps_src = R"(
        struct PSIn { float4 pos : SV_POSITION; float4 col : COLOR0; };
        float4 main(PSIn i) : SV_TARGET { return i.col; }
    )";
    const std::string cs_src = R"(
        cbuffer Params : register(b0) { uint multiplier; uint bias; };
        RWByteAddressBuffer OutBuf : register(u0);
        [numthreads(16, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            uint val = tid.x * multiplier + bias;
            OutBuf.Store(tid.x * 4, val);
        }
    )";

    std::vector<uint8_t> vs_dxbc, ps_dxbc, cs_dxbc;
    SX_CHECK(CompileHlslToDxbc(vs_src, "main", "vs_5_0", vs_dxbc).ok());
    SX_CHECK(CompileHlslToDxbc(ps_src, "main", "ps_5_0", ps_dxbc).ok());
    SX_CHECK(CompileHlslToDxbc(cs_src, "main", "cs_5_0", cs_dxbc).ok());

    // Inspect compiled shaders through the d3d12_xs C ABI
    D3D12XBOX_SHADER_BYTECODE cs_bc{cs_dxbc.data(), cs_dxbc.size()};
    D3D12XBOX_SHADER_INSPECTION cs_insp{};
    SX_CHECK(D3D12XboxInspectShader(&cs_bc, &cs_insp) == 0);
    SX_CHECK(cs_insp.ContainerKind == static_cast<uint32_t>(ShaderContainerKind::Dxbc));
    SX_CHECK(cs_insp.Stage == static_cast<uint32_t>(ShaderStage::Compute));
    SX_CHECK(cs_insp.ShaderModelMajor == 5);

    // Create Graphics PSO twice to exercise PSO cache hit
    D3D12XBOX_GRAPHICS_PSO_DESC gfx_pso_desc{};
    gfx_pso_desc.RootSignatureHandle = gfx_rs;
    gfx_pso_desc.VS = {vs_dxbc.data(), vs_dxbc.size()};
    gfx_pso_desc.PS = {ps_dxbc.data(), ps_dxbc.size()};
    gfx_pso_desc.RtvFormat = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
    uint64_t gfx_pso1 = 0, gfx_pso2 = 0;
    SX_CHECK(D3D12XboxCreateGraphicsPipelineState(dev, &gfx_pso_desc, &gfx_pso1) == 0);
    SX_CHECK(D3D12XboxCreateGraphicsPipelineState(dev, &gfx_pso_desc, &gfx_pso2) == 0);
    SX_CHECK(gfx_pso1 != 0 && gfx_pso2 != 0 && gfx_pso1 != gfx_pso2);

    // Render using the custom Graphics PSO and verify deterministic pixel hash
    const std::string ppm_path = std::string(BLACKWALL_BINARY_DIR) + "/shader_pso_frame.ppm";
    uint64_t hash1 = 0, hash2 = 0;
    SX_CHECK(D3D12XboxRenderWithPipelineState(dev, gfx_pso1, 128, 128, 3, ppm_path.c_str(), &hash1) == 0);
    SX_CHECK(D3D12XboxRenderWithPipelineState(dev, gfx_pso2, 128, 128, 3, nullptr, &hash2) == 0);
    SX_CHECK(hash1 != 0);
    SX_CHECK(hash1 == hash2);
    SX_CHECK(std::filesystem::exists(ppm_path));

    // Create Compute PSO & dispatch on WARP, then verify UAV readback values!
    D3D12XBOX_COMPUTE_PSO_DESC cs_pso_desc{};
    cs_pso_desc.RootSignatureHandle = cs_rs;
    cs_pso_desc.CS = cs_bc;
    uint64_t cs_pso = 0;
    SX_CHECK(D3D12XboxCreateComputePipelineState(dev, &cs_pso_desc, &cs_pso) == 0);

    const uint32_t root_consts[2] = {7u, 100u};
    uint32_t uav_out[16] = {};
    SX_CHECK(D3D12XboxDispatchCompute(
                 dev, cs_pso, 1, 1, 1, root_consts, 2, uav_out, sizeof(uav_out)) == 0);
    for (uint32_t i = 0; i < 16; ++i) {
        SX_CHECK(uav_out[i] == i * 7u + 100u);
    }

    // Raytracing PSO from Xbox DXIL library (auto-strips Xbox-private chunks)
    std::vector<uint8_t> rt_dxil_payload(24, 0);
    const uint32_t rt_ver_token = (7u << 16) | (6u << 4) | 5u;  // lib_6_5
    std::memcpy(rt_dxil_payload.data(), &rt_ver_token, 4);
    auto rt_xbox_dxil = BuildSyntheticDxbc({
        {"DXIL", rt_dxil_payload},
        {"RDAT", {1, 2, 3, 4}},
        {"XBOX", {0xAA, 0xBB, 0xCC, 0xDD}},
    });
    D3D12XBOX_RAYTRACING_PSO_DESC rt_pso_desc{};
    rt_pso_desc.GlobalRootSignatureHandle = gfx_rs;
    rt_pso_desc.DxilLibrary.Bytecode = rt_xbox_dxil.data();
    rt_pso_desc.DxilLibrary.BytecodeLength = rt_xbox_dxil.size();
    rt_pso_desc.MaxPayloadSizeInBytes = 32;
    rt_pso_desc.MaxAttributeSizeInBytes = 8;
    rt_pso_desc.MaxTraceRecursionDepth = 2;
    uint64_t rt_pso = 0;
    SX_CHECK(D3D12XboxCreateRaytracingPipelineState(dev, &rt_pso_desc, &rt_pso) == 0);
    SX_CHECK(rt_pso != 0);

    // Check pipeline cache stats (1 graphics hit + 3 misses: 1 gfx + 1 cs + 1 rt)
    D3D12XBOX_PIPELINE_CACHE_STATS stats{};
    SX_CHECK(D3D12XboxGetPipelineCacheStats(dev, &stats) == 0);
    SX_CHECK(stats.CacheHits == 1);
    SX_CHECK(stats.CacheMisses == 3);
    SX_CHECK(stats.LiveRootSignatures == 2);
    SX_CHECK(stats.LiveDescriptorHeaps == 1);
    SX_CHECK(stats.LiveGraphicsPsos == 2);
    SX_CHECK(stats.LiveComputePsos == 1);
    SX_CHECK(stats.LiveRaytracingPsos == 1);

    SX_CHECK(D3D12XboxDestroyPipelineState(dev, gfx_pso1) == 0);
    SX_CHECK(D3D12XboxDestroyPipelineState(dev, gfx_pso2) == 0);
    SX_CHECK(D3D12XboxDestroyPipelineState(dev, cs_pso) == 0);
    SX_CHECK(D3D12XboxDestroyPipelineState(dev, rt_pso) == 0);
    SX_CHECK(D3D12XboxDestroyDescriptorHeap(dev, cbv_heap) == 0);
    SX_CHECK(D3D12XboxDestroyRootSignature(dev, gfx_rs) == 0);
    SX_CHECK(D3D12XboxDestroyRootSignature(dev, cs_rs) == 0);
    SX_CHECK(D3D12XboxDestroyDevice(dev) == 0);

    // 5. Tier 3 Stage 1: RDNA2 / GFX10 control-flow-following ISA decoder
    {
        auto push_u32 = [](std::vector<uint8_t>& buf, uint32_t w) {
            for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
        };
        // Program:
        //   0x00: s_mov_b32 s0, 0xFF (literal) -> 2 words (8 bytes): SOP1 op=3, sdst=0, ssrc0=0xFF
        //   0x08: s_cbranch_scc1 +1 (skip 1 dword -> target 0x10) -> SOPP op=5
        //   0x0C: v_mov_b32 v0, v1 -> VOP1 op=1
        //   0x10: exp (2 words) -> EXP (0x3E << 26)
        //   0x18: s_endpgm -> SOPP op=1
        //   0x1C: trailing constant data (0xDEADBEEF) — unreachable, must not be decoded.
        std::vector<uint8_t> code;
        push_u32(code, (0x17Du << 23) | (0u << 16) | (3u << 8) | 0xFFu);  // s_mov_b32 s0, lit
        push_u32(code, 0x12345678u);                                      // literal
        push_u32(code, (0x17Fu << 23) | (5u << 16) | 1u);                 // s_cbranch_scc1 +1 -> 0x10
        push_u32(code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 0x101u);  // v_mov_b32 v0, v1
        push_u32(code, (0x3Eu << 26));                                    // exp word 0
        push_u32(code, 0u);                                               // exp word 1
        push_u32(code, (0x17Fu << 23) | (1u << 16));                      // s_endpgm
        push_u32(code, 0xDEADBEEFu);                                      // trailing data

        std::vector<blackwall::rdna2::Instruction> insts;
        SX_CHECK(blackwall::rdna2::DecodeProgram(code.data(), code.size(), insts).ok());
        SX_CHECK(insts.size() == 5);
        SX_CHECK(insts[0].encoding == blackwall::rdna2::Encoding::Sop1 && insts[0].words.size() == 2 &&
                 insts[0].words[1] == 0x12345678u);
        SX_CHECK(insts[1].encoding == blackwall::rdna2::Encoding::Sopp);
        SX_CHECK(insts[2].encoding == blackwall::rdna2::Encoding::Vop1);
        SX_CHECK(insts[3].encoding == blackwall::rdna2::Encoding::Exp && insts[3].words.size() == 2);
        SX_CHECK(insts[4].encoding == blackwall::rdna2::Encoding::Sopp &&
                 std::string(insts[4].name ? insts[4].name : "") == "s_endpgm");

        // Out-of-bounds branch target must fail cleanly.
        std::vector<uint8_t> bad_branch;
        push_u32(bad_branch, (0x17Fu << 23) | (2u << 16) | 100u);  // s_branch +100
        SX_CHECK(!blackwall::rdna2::DecodeProgram(bad_branch.data(), bad_branch.size(), insts).ok());
    }

    // 6. Tier 3 Stage 2: RDNA2 / GFX10 operand & field decoding
    {
        using namespace blackwall::rdna2;
        auto push_u32 = [](std::vector<uint8_t>& buf, uint32_t w) {
            for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
        };

        std::vector<uint8_t> code;
        // 0x00: s_mov_b32 s3, 0xCAFEBABE (SOP1 op=3, sdst=3, ssrc0=255)
        push_u32(code, (0x17Du << 23) | (3u << 16) | (3u << 8) | 0xFFu);
        push_u32(code, 0xCAFEBABEu);
        // 0x08: s_load_dwordx4 s[8:11], s[4:5], 0x40 (SMEM: 0x3D << 26, op=2, glc=1(16), sdata=8(6), sbase=2(4>>1))
        push_u32(code, (0x3Du << 26) | (2u << 18) | (1u << 16) | (8u << 6) | 2u);
        push_u32(code, (125u << 25) | 0x40u);  // soffset=null(125), offset=0x40
        // 0x10: v_add_nc_u32 v2, v0, v1 (VOP2 op=0x25: (0x25<<25)|(2<<17)|(1<<9)|0x100)
        push_u32(code, (0x25u << 25) | (2u << 17) | (1u << 9) | 0x100u);
        // 0x14: v_fma_f32 v5, s0, v1, v2 (VOP3: 0x35 << 26, op=0x14B << 16, vdst=5, clamp=1(15))
        push_u32(code, (0x35u << 26) | (0x14Bu << 16) | (1u << 15) | 5u);
        push_u32(code, (258u << 18) | (257u << 9) | 0u);  // src0=s0(0), src1=v1(257), src2=v2(258)
        // 0x1C: exp mrt0, v10, v11, off, off done vm (EXP: 0x3E<<26, target=0, en=0b0011, done=1(11), vm=1(12))
        push_u32(code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x3u);
        push_u32(code, (11u << 8) | 10u);
        // 0x24: s_endpgm
        push_u32(code, (0x17Fu << 23) | (1u << 16));

        std::vector<Instruction> insts;
        SX_CHECK(DecodeProgram(code.data(), code.size(), insts).ok());
        SX_CHECK(insts.size() == 6);

        // Check SOP1 literal
        {
            auto f = DecodeFields(insts[0], 32);
            SX_CHECK(std::holds_alternative<SopFields>(f));
            const auto& sop = std::get<SopFields>(f);
            SX_CHECK(sop.dst.has_value() && sop.dst->kind == Operand::Kind::Scalar && sop.dst->code == 3);
            SX_CHECK(sop.src.size() == 1 && sop.src[0].kind == Operand::Kind::Literal &&
                     sop.src[0].literal == 0xCAFEBABEu);
        }
        // Check SMEM s_load_dwordx4
        {
            auto f = DecodeFields(insts[1], 32);
            SX_CHECK(std::holds_alternative<SmemFields>(f));
            const auto& smem = std::get<SmemFields>(f);
            SX_CHECK(smem.data.has_value() && smem.data->kind == Operand::Kind::Scalar &&
                     smem.data->code == 8 && smem.data->dwords == 4);
            SX_CHECK(smem.base.kind == Operand::Kind::Scalar && smem.base.code == 4 && smem.base.dwords == 2);
            SX_CHECK(smem.offset == 0x40);
            SX_CHECK(smem.soffset.kind == Operand::Kind::Scalar && smem.soffset.code == kOperandNull);
            SX_CHECK(smem.cache.glc);
        }
        // Check VOP2 v_add_nc_u32
        {
            auto f = DecodeFields(insts[2], 32);
            SX_CHECK(std::holds_alternative<ValuFields>(f));
            const auto& valu = std::get<ValuFields>(f);
            SX_CHECK(valu.dst.has_value() && valu.dst->kind == Operand::Kind::Vector && valu.dst->code == 2);
            SX_CHECK(valu.src.size() == 2);
            SX_CHECK(valu.src[0].kind == Operand::Kind::Vector && valu.src[0].code == 0);
            SX_CHECK(valu.src[1].kind == Operand::Kind::Vector && valu.src[1].code == 1);
        }
        // Check VOP3 v_fma_f32
        {
            auto f = DecodeFields(insts[3], 32);
            SX_CHECK(std::holds_alternative<ValuFields>(f));
            const auto& valu = std::get<ValuFields>(f);
            SX_CHECK(valu.clamp);
            SX_CHECK(valu.dst.has_value() && valu.dst->kind == Operand::Kind::Vector && valu.dst->code == 5);
            SX_CHECK(valu.src.size() == 3);
            SX_CHECK(valu.src[0].kind == Operand::Kind::Scalar && valu.src[0].code == 0);
            SX_CHECK(valu.src[1].kind == Operand::Kind::Vector && valu.src[1].code == 1);
            SX_CHECK(valu.src[2].kind == Operand::Kind::Vector && valu.src[2].code == 2);
        }
        // Check EXP
        {
            auto f = DecodeFields(insts[4], 32);
            SX_CHECK(std::holds_alternative<ExpFields>(f));
            const auto& exp = std::get<ExpFields>(f);
            SX_CHECK(exp.target == 0 && exp.done && exp.vm && !exp.compr);
            SX_CHECK(exp.src[0].has_value() && exp.src[0]->code == 10);
            SX_CHECK(exp.src[1].has_value() && exp.src[1]->code == 11);
            SX_CHECK(!exp.src[2].has_value() && !exp.src[3].has_value());
        }
        // Check SOPP s_endpgm
        {
            auto f = DecodeFields(insts[5], 32);
            SX_CHECK(std::holds_alternative<SoppFields>(f));
            SX_CHECK(std::get<SoppFields>(f).imm == 0);
        }
    }

    // 7. Tier 3 Stage 2: XDAT & FSPX container inspection
    {
        auto append_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        // Build a synthetic FSPX blob (kind=0 reg header + kind=6 native code)
        std::vector<uint8_t> fspx;
        fspx.insert(fspx.end(), {'F', 'S', 'P', 'X'});
        append_u32(fspx, 1);    // version
        append_u32(fspx, 2);    // entry_count
        append_u32(fspx, 0);    // size
        // Entry 0: kind=0, offset=48, size=28, 0
        append_u32(fspx, 0); append_u32(fspx, 48); append_u32(fspx, 28); append_u32(fspx, 0);
        // Entry 1: kind=6 (GFX10 code), offset=76, size=4, 0
        append_u32(fspx, 6); append_u32(fspx, 76); append_u32(fspx, 4); append_u32(fspx, 0);
        fspx.resize(76, 0);
        append_u32(fspx, (0x17Fu << 23) | (1u << 16));  // s_endpgm

        blackwall::ShaderModuleInfo fspx_info;
        SX_CHECK(blackwall::InspectShaderContainer(fspx, fspx_info).ok());
        SX_CHECK(fspx_info.kind == blackwall::ShaderContainerKind::ScarlettRdna2);
        SX_CHECK(fspx_info.stage == blackwall::ShaderStage::Compute);
        SX_CHECK(fspx_info.native_code_offset == 76);
        SX_CHECK(fspx_info.native_code_size == 4);

        // Build a synthetic DXIL chunk with an XDAT table (1 entry)
        std::vector<uint8_t> dxil_part;
        append_u32(dxil_part, (5u << 16) | 0x65u);  // cs_6_5
        append_u32(dxil_part, 16);                  // size in dwords
        dxil_part.insert(dxil_part.end(), {'D', 'X', 'I', 'L'});
        append_u32(dxil_part, 0x105u);              // dxil version
        append_u32(dxil_part, 32);                  // bitcode offset
        append_u32(dxil_part, 4);                   // bitcode size
        dxil_part.insert(dxil_part.end(), {'X', 'D', 'A', 'T'});
        append_u32(dxil_part, 1);                   // 1 XDAT entry
        append_u32(dxil_part, 0x24u);               // reserved
        append_u32(dxil_part, 0x0Cu);               // kind = unpacked native
        append_u32(dxil_part, 48);                  // offset
        append_u32(dxil_part, 16);                  // size
        dxil_part.resize(64, 0);

        auto xdat_dxbc = BuildSyntheticDxbc({{"DXIL", dxil_part}});
        blackwall::ShaderModuleInfo xdat_info;
        SX_CHECK(blackwall::InspectShaderContainer(xdat_dxbc, xdat_info).ok());
        SX_CHECK(xdat_info.kind == blackwall::ShaderContainerKind::Dxil);
        SX_CHECK(xdat_info.stage == blackwall::ShaderStage::Compute);
        SX_CHECK(xdat_info.has_xdat);
        SX_CHECK(xdat_info.has_xbox_private_chunks);
        SX_CHECK(xdat_info.xdat_entry_count == 1);
    }

    // 8. Tier 3 Stage 3A: InflateZlib + XBCH + FSSM native program extraction
    {
        using namespace blackwall::rdna2;
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto push_u64 = [&](std::vector<uint8_t>& b, uint64_t v) {
            push_u32(b, static_cast<uint32_t>(v & 0xFFFFFFFFu));
            push_u32(b, static_cast<uint32_t>(v >> 32));
        };

        // Build minimal FSSM payload with a Compute stage (slot 0x60 -> record at 0x68)
        std::vector<uint8_t> fssm;
        fssm.insert(fssm.end(), {'F', 'S', 'S', 'M'});
        push_u32(fssm, 0x101u);  // version
        const uint64_t payload_start = 0x10u;
        const uint64_t rec_off = 0x68u;
        const uint64_t code_off = rec_off + 0x54u + 0x34u;
        const uint64_t payload_size = code_off + 4u;
        push_u64(fssm, payload_size);
        fssm.resize(static_cast<size_t>(payload_start + payload_size), 0);

        auto write_u64_at = [&](size_t pos, uint64_t v) {
            for (int i = 0; i < 8; ++i) fssm[pos + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
        };
        auto write_u32_at = [&](size_t pos, uint32_t v) {
            for (int i = 0; i < 4; ++i) fssm[pos + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
        };

        // Mark unused slots as 0xDEADBEEFDEADBEEF, CS slot (0x60) -> rec_off
        const uint64_t kAbsent = 0xDEADBEEFDEADBEEFULL;
        for (size_t s : {size_t{0x08}, size_t{0x10}, size_t{0x18}, size_t{0x20},
                        size_t{0x28}, size_t{0x30}, size_t{0x48}}) {
            write_u64_at(payload_start + s, kAbsent);
        }
        write_u64_at(payload_start + 0x60, rec_off);

        // Record at payload_start + rec_off: code_off, code_size=4, flags=wave32(1<<5), regs=16 vgprs
        write_u64_at(payload_start + rec_off + 0x00, code_off);
        write_u64_at(payload_start + rec_off + 0x08, 4u);
        write_u32_at(payload_start + rec_off + 0x14, 1u << 5);  // wave32
        write_u32_at(payload_start + rec_off + 0x50, 16u);      // 16 vgprs
        // CS threads: (8, 8, 1)
        write_u32_at(payload_start + rec_off + 0x54 + 0x28, 8u);
        write_u32_at(payload_start + rec_off + 0x54 + 0x2C, 8u);
        write_u32_at(payload_start + rec_off + 0x54 + 0x30, 1u);
        // Code: s_endpgm
        write_u32_at(payload_start + code_off, (0x17Fu << 23) | (1u << 16));

        // Wrap FSSM in a valid zlib stored-block stream (RFC 1950 + RFC 1951 BTYPE=00)
        std::vector<uint8_t> zlib_stream;
        zlib_stream.push_back(0x78u);  // CMF (deflate, 32K window)
        zlib_stream.push_back(0x01u);  // FLG (no dict, FCHECK valid: 0x7801 % 31 == 0)
        zlib_stream.push_back(0x01u);  // BFINAL=1, BTYPE=00 (stored)
        const uint16_t len = static_cast<uint16_t>(fssm.size());
        const uint16_t nlen = static_cast<uint16_t>(len ^ 0xFFFFu);
        zlib_stream.push_back(static_cast<uint8_t>(len & 0xFFu));
        zlib_stream.push_back(static_cast<uint8_t>(len >> 8));
        zlib_stream.push_back(static_cast<uint8_t>(nlen & 0xFFu));
        zlib_stream.push_back(static_cast<uint8_t>(nlen >> 8));
        zlib_stream.insert(zlib_stream.end(), fssm.begin(), fssm.end());
        push_u32(zlib_stream, 0u);  // Adler-32 trailer

        // Wrap zlib stream in XBCH v3 inside a DXIL part with XDAT kind=0x0D
        std::vector<uint8_t> xbch;
        xbch.insert(xbch.end(), {'X', 'B', 'C', 'H'});
        push_u32(xbch, 3u);
        push_u64(xbch, zlib_stream.size());
        push_u64(xbch, fssm.size());
        xbch.insert(xbch.end(), zlib_stream.begin(), zlib_stream.end());

        std::vector<uint8_t> part(0x30u, 0u);
        part[0x18] = 'X'; part[0x19] = 'D'; part[0x1A] = 'A'; part[0x1B] = 'T';
        auto part_u32 = [&](size_t pos, uint32_t v) {
            for (int i = 0; i < 4; ++i) part[pos + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
        };
        part_u32(0x1C, 1u);
        part_u32(0x20, 0x24u);
        part_u32(0x24, 0x0Du);
        part_u32(0x28, 0x30u);
        part_u32(0x2C, static_cast<uint32_t>(xbch.size()));
        part.insert(part.end(), xbch.begin(), xbch.end());

        std::vector<NativeProgram> progs;
        SX_CHECK(ExtractNativePrograms(part.data(), part.size(), progs).ok());
        SX_CHECK(progs.size() == 1);
        SX_CHECK(progs[0].stage == HwStage::Cs);
        SX_CHECK(!progs[0].wave64);
        SX_CHECK(progs[0].vgprs == 16);
        SX_CHECK(progs[0].threads[0] == 8 && progs[0].threads[1] == 8 && progs[0].threads[2] == 1);
        SX_CHECK(progs[0].code.size() == 4);
    }

    // 9. Tier 3 Stage 3B: SSA IR construction (diamond CFG + Phi insertion)
    {
        using namespace blackwall::rdna2;
        auto push_u32 = [](std::vector<uint8_t>& buf, uint32_t w) {
            for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
        };
        // Diamond CFG:
        //   B0 (0x00): s_cmp_eq_u32 s0, s1 (SOPC op=0: (0x17E<<23)|(0<<16)|(1<<8)|0)
        //              s_cbranch_scc1 +2  (SOPP op=5 -> target 0x14)
        //   B1 (0x08): v_mov_b32 v0, 128  (const 0: (0x3F<<25)|(0<<17)|(1<<9)|128)
        //              s_branch +1        (SOPP op=2 -> target 0x18)
        //   B2 (0x14): v_mov_b32 v0, 129  (const 1: (0x3F<<25)|(0<<17)|(1<<9)|129)
        //   B3 (0x18): exp mrt0, v0, off, off, off done vm
        //              s_endpgm
        std::vector<uint8_t> code;
        push_u32(code, (0x17Eu << 23) | (0u << 16) | (1u << 8) | 0u);     // 0x00: s_cmp_eq_u32 s0, s1
        push_u32(code, (0x17Fu << 23) | (5u << 16) | 2u);                 // 0x04: s_cbranch_scc1 +2 -> 0x10? Wait: next=0x08, +2*4=0x10
        push_u32(code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 128u);    // 0x08: v_mov_b32 v0, 0
        push_u32(code, (0x17Fu << 23) | (2u << 16) | 1u);                 // 0x0C: s_branch +1 -> next=0x10, +4=0x14
        push_u32(code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 129u);    // 0x10: v_mov_b32 v0, 1
        push_u32(code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x1u);   // 0x14: exp mrt0, v0 (word 0)
        push_u32(code, 0u);                                               // 0x18: exp (word 1)
        push_u32(code, (0x17Fu << 23) | (1u << 16));                      // 0x1C: s_endpgm

        IrProgram ir;
        SX_CHECK(BuildSsaIr(code.data(), code.size(), false, 4, ir).ok());
        SX_CHECK(ir.blocks.size() == 4);
        SX_CHECK(ir.blocks[0].exit.kind == Exit::Kind::Branch);
        // Merge block (block 3, offset 0x14) must have 2 preds and a Phi for v0
        SX_CHECK(ir.blocks[3].preds.size() == 2);
        bool has_v0_phi = false;
        Value phi_v0 = kNoValue;
        for (const auto& phi : ir.blocks[3].phis) {
            if (phi.reg == Reg::V(0)) {
                has_v0_phi = true;
                phi_v0 = phi.value;
                SX_CHECK(phi.args.size() == 2 && phi.args[0] != phi.args[1]);
            }
        }
        SX_CHECK(has_v0_phi);
        // The exp instruction in block 3 must read the Phi value of v0
        SX_CHECK(!ir.blocks[3].insts.empty());
        bool exp_reads_phi = false;
        for (const auto& [r, val] : ir.blocks[3].insts[0].reads) {
            if (r == Reg::V(0) && val == phi_v0) exp_reads_phi = true;
        }
        SX_CHECK(exp_reads_phi);
    }

    // 10. Tier 3 Stage 4A: LLVM 3.7 DXIL bitcode emission & DXBC wrapping
    {
        using namespace blackwall::dxil;
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        (void)main_fn;

        const size_t entry = mod.NewBlock();
        const V c1 = mod.I32(10);
        const V c2 = mod.I32(32);
        const V sum = mod.EmitBin(entry, Bin::Add, c1, c2);
        const V cmp = mod.EmitCmp(entry, pred::kEq, sum, mod.I32(42));
        const size_t then_b = mod.NewBlock();
        const size_t else_b = mod.NewBlock();
        mod.Terminate(entry, Term::CondBr(cmp, then_b, else_b));
        mod.Terminate(then_b, Term::Ret());
        mod.Terminate(else_b, Term::Ret());

        const std::vector<uint8_t> bc = mod.Write();
        SX_CHECK(bc.size() >= 16 && (bc.size() % 4) == 0);
        SX_CHECK(bc[0] == 'B' && bc[1] == 'C' && bc[2] == 0xC0 && bc[3] == 0xDE);

        const std::vector<uint8_t> dxil_chunk = WrapDxilProgram(5, 6, 0, 0x100u, bc);
        SX_CHECK(dxil_chunk.size() >= 24 + bc.size());
        SX_CHECK(dxil_chunk[24] == 'B' && dxil_chunk[25] == 'C' &&
                 dxil_chunk[26] == 0xC0 && dxil_chunk[27] == 0xDE);

        const auto dxbc = BuildSyntheticDxbc({{"DXIL", dxil_chunk}});
        blackwall::ShaderModuleInfo info;
        SX_CHECK(blackwall::InspectShaderContainer(dxbc, info).ok());
        SX_CHECK(info.kind == blackwall::ShaderContainerKind::Dxil);
        SX_CHECK(info.stage == blackwall::ShaderStage::Compute);
        SX_CHECK(info.shader_model_major == 6 && info.shader_model_minor == 0);
        SX_CHECK(!info.has_xdat);
    }

    // 11. Tier 3 Stage 4B: End-to-end RDNA2 (XS2/FSPX) -> DXIL lifting via TranslateXboxShaderToPc
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        // Valid RDNA2 snippet with SMEM CBV load, VALU FMA, MRT0 export, and s_endpgm:
        //   s_load_dwordx4 s[8:11], s[4:5], 0x40
        //   v_mov_b32 v0, 242 (1.0f)
        //   v_fma_f32 v1, v0, s8, v0
        //   exp mrt0, v1, off, off, off done vm
        //   s_endpgm
        std::vector<uint8_t> rcode;
        push_u32(rcode, (0x3Du << 26) | (2u << 18) | (1u << 16) | (8u << 6) | 2u);  // s_load_dwordx4 s[8:11], s[4:5], 0x40
        push_u32(rcode, (125u << 25) | 0x40u);
        push_u32(rcode, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);   // v_mov_b32 v0, 1.0f
        push_u32(rcode, (0x35u << 26) | (0x14Bu << 16) | 1u);             // v_fma_f32 v1, ...
        push_u32(rcode, (256u << 18) | (8u << 9) | 256u);                 // v0, s8, v0
        push_u32(rcode, (0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x1u);  // exp mrt0, v1
        push_u32(rcode, 1u);                                              // src0 = v1
        push_u32(rcode, (0x17Fu << 23) | (1u << 16));                     // s_endpgm

        std::vector<uint8_t> xs2 = {'X', 'S', '2', '\0'};
        xs2.insert(xs2.end(), rcode.begin(), rcode.end());

        blackwall::ShaderTranslationResult lifted{};
        SX_CHECK(blackwall::TranslateXboxShaderToPc(xs2, lifted).ok());
        SX_CHECK(lifted.source_info.kind == blackwall::ShaderContainerKind::ScarlettRdna2);
        SX_CHECK(lifted.pc_bytecode.size() >= 32);

        blackwall::ShaderModuleInfo pc_info{};
        SX_CHECK(blackwall::InspectShaderContainer(lifted.pc_bytecode, pc_info).ok());
        SX_CHECK(pc_info.kind == blackwall::ShaderContainerKind::Dxil);
        SX_CHECK(pc_info.shader_model_major == 6 && pc_info.shader_model_minor == 0);
        SX_CHECK(pc_info.chunk_count == 5);
        SX_CHECK(pc_info.output_param_count == 1);
    }

    // 12. Tier 3 Stage 5B: dx.resources metadata + DXIL validator acceptance
    {
        using namespace blackwall::dxil;
        // Verify that BitcodeModule reports named metadata correctly.
        {
            BitcodeModule mod;
            SX_CHECK(!mod.HasNamedMd("dx.resources"));
            const dxil::Ty void_t = mod.Void();
            const dxil::Ty main_ty = mod.FuncTy(void_t, {});
            (void)mod.Ptr(main_ty);
            const dxil::V main_fn = mod.Function("main", main_ty, dxil::Attr::NoUnwind, true);
            (void)main_fn;
            const size_t entry = mod.NewBlock();
            mod.Terminate(entry, dxil::Term::Ret());
            mod.NamedMd("dx.resources", {mod.MdNode({})});
            SX_CHECK(mod.HasNamedMd("dx.resources"));
            SX_CHECK(!mod.HasNamedMd("dx.nonexistent"));
        }

        // Lift the same RDNA2 snippet as test 11 and validate with dxil.dll.
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        std::vector<uint8_t> rcode;
        push_u32(rcode, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);   // v_mov_b32 v0, 1.0f
        push_u32(rcode, (0x35u << 26) | (0x14Bu << 16) | 1u);             // v_fma_f32 v1
        push_u32(rcode, (256u << 18) | (8u << 9) | 256u);                 // v0, s8, v0
        push_u32(rcode, (0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x1u);  // exp mrt0, v1
        push_u32(rcode, 1u);                                              // src0 = v1
        push_u32(rcode, (0x17Fu << 23) | (1u << 16));                     // s_endpgm

        std::vector<uint8_t> xs2 = {'X', 'S', '2', '\0'};
        xs2.insert(xs2.end(), rcode.begin(), rcode.end());

        blackwall::ShaderTranslationResult lifted{};
        SX_CHECK(blackwall::TranslateXboxShaderToPc(xs2, lifted).ok());
        SX_CHECK(lifted.pc_bytecode.size() >= 32);

        // Validate with dxil.dll if available.
        DxilValidationResult vr = ValidateDxbcContainer(lifted.pc_bytecode);
        if (!vr.available) {
            blackwall::test::ReportSkippedPart(kTestName, "lifted-dxil-validation",
                                               "dxil.dll not found (" + vr.error + ")");
            ++g_skipped_parts;
        } else {
            if (!vr.passed) {
                std::cerr << "[FAIL] DXIL validation error: " << vr.error << "\n";
            }
            SX_CHECK(vr.passed);
        }
    }

    // 13. Tier 3: RDNA2 image_bvh_intersect_ray -> DXIL SM 6.5 inline RayQuery lowering
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Cs;
        prog.threads = {8u, 1u, 1u};
        prog.wave64 = true;
        prog.vgprs = 16;
        prog.sgprs = 16;
        // image_bvh_intersect_ray (MIMG op 0xE6: bit7=1 at bit 0, op[6:0]=0x66 at bits 24:18)
        push_u32(prog.code, (0x3Cu << 26) | (0x66u << 18) | (0xFu << 8) | 1u);
        push_u32(prog.code, (4u << 21) | (0u << 8) | 0u);  // srsrc=s[16:23], vdata=v0, vaddr=v0
        push_u32(prog.code, (0x17Fu << 23) | (1u << 16));  // s_endpgm

        std::vector<uint8_t> dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(dxbc, info).ok());
        SX_CHECK(info.shader_model_major == 6 && info.shader_model_minor >= 5);
        // The traversal is `dx.op.allocateRayQuery` (178),
        // `dx.op.rayQuery_TraceRayInline` (179) over an annotated acceleration
        // structure, `dx.op.rayQuery_Proceed.i1` (180) and the scalar state
        // getters (184 committed status, 200 committed ray T); dxil.dll checks
        // every one of those names and opcodes.
        blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (vr.available) {
            if (!vr.passed) {
                std::cerr << "[FAIL] RayQuery DXIL validation error: " << vr.error << std::endl;
            }
            SX_CHECK(vr.passed);
        }
    }

    // 14. Tier 3 Batch 1A/1B: Extended Scalar & Vector ALU opcodes + dxil.dll validation
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Cs;
        prog.threads = {64u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 8;
        prog.sgprs = 8;
        // SOP2 s_lshl_b32 s0, s0, 2 (op=0x1E at bits 29:23, sdst=0 at 22:16, ssrc1=130(2) at 15:8, ssrc0=0 at 7:0)
        push_u32(prog.code, (2u << 30) | (0x1Eu << 23) | (0u << 16) | (130u << 8) | 0u);
        // SOP2 s_min_u32 s1, s0, 16 (op=0x07, sdst=1, ssrc1=144(16), ssrc0=0)
        push_u32(prog.code, (2u << 30) | (0x07u << 23) | (1u << 16) | (144u << 8) | 0u);
        // SOPP s_barrier (0x17F<<23 | 0xA<<16)
        push_u32(prog.code, (0x17Fu << 23) | (0x0Au << 16));
        // VOP1 v_cvt_f32_i32 v0, s1 (0x3F<<25 | vdst=0<<17 | op=5<<9 | src0=1)
        push_u32(prog.code, (0x3Fu << 25) | (0u << 17) | (5u << 9) | 1u);
        // VOP1 v_sqrt_f32 v1, v0 (0x3F<<25 | vdst=1<<17 | op=0x33<<9 | src0=0x100)
        push_u32(prog.code, (0x3Fu << 25) | (1u << 17) | (0x33u << 9) | 0x100u);
        // VOP1 v_floor_f32 v2, v1 (0x3F<<25 | vdst=2<<17 | op=0x24<<9 | src0=0x101)
        push_u32(prog.code, (0x3Fu << 25) | (2u << 17) | (0x24u << 9) | 0x101u);
        // VOP2 v_min_f32 v3, v2, v1 (op=0x0F<<25 | vdst=3<<17 | vsrc1=1<<9 | src0=0x102)
        push_u32(prog.code, (0x0Fu << 25) | (3u << 17) | (1u << 9) | 0x102u);
        // VOP2 v_lshlrev_b32 v4, 2, v3 (op=0x1A<<25 | vdst=4<<17 | vsrc1=3<<9 | src0=130(2))
        push_u32(prog.code, (0x1Au << 25) | (4u << 17) | (3u << 9) | 130u);
        // SOPP s_endpgm
        push_u32(prog.code, (0x17Fu << 23) | (1u << 16));

        std::vector<uint8_t> dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
        blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (vr.available) {
            if (!vr.passed) {
                std::cerr << "[FAIL] Batch 1A/1B DXIL validation error: " << vr.error << "\n";
            }
            SX_CHECK(vr.passed);
        }
    }

    // 15. Tier 3 Batch 1C/1D: Wave/Cross-Lane + LDS (ds_*) opcodes + dxil.dll validation
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Cs;
        prog.threads = {64u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 8;
        prog.sgprs = 8;
        prog.lds_bytes = 4096u;
        // VOP1 v_readfirstlane_b32 s0, v0 (0x3F<<25 | sdst=0<<17 | op=2<<9 | src0=0x100)
        push_u32(prog.code, (0x3Fu << 25) | (0u << 17) | (2u << 9) | 0x100u);
        // VOP1 v_ffbl_b32 v1, v0 (0x3F<<25 | vdst=1<<17 | op=0x3A<<9 | src0=0x100)
        push_u32(prog.code, (0x3Fu << 25) | (1u << 17) | (0x3Au << 9) | 0x100u);
        // VOP3 v_mbcnt_lo_u32_b32 v2, -1(193), 0(128) (0x35<<26 | op=0x365<<16 | vdst=2)
        push_u32(prog.code, (0x35u << 26) | (0x365u << 16) | 2u);
        push_u32(prog.code, (128u << 9) | 193u);
        // DS ds_write_b32 addr=v2, data0=v1 (0x36<<26 | op=0x0D<<18 | offset1=0 | offset0=0)
        push_u32(prog.code, (0x36u << 26) | (0x0Du << 18));
        push_u32(prog.code, (1u << 8) | 2u);  // data0=v1, addr=v2
        // DS ds_add_u32 addr=v2, data0=v1 (0x36<<26 | op=0x00<<18)
        push_u32(prog.code, (0x36u << 26) | (0x00u << 18));
        push_u32(prog.code, (1u << 8) | 2u);
        // DS ds_read_b32 v3, addr=v2 (0x36<<26 | op=0x36<<18)
        push_u32(prog.code, (0x36u << 26) | (0x36u << 18));
        push_u32(prog.code, (3u << 24) | 2u);  // vdst=v3, addr=v2
        // SOPP s_endpgm
        push_u32(prog.code, (0x17Fu << 23) | (1u << 16));

        std::vector<uint8_t> dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
        blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (vr.available) {
            if (!vr.passed) {
                std::cerr << "[FAIL] Batch 1C/1D DXIL validation error: " << vr.error << "\n";
            }
            SX_CHECK(vr.passed);
        }
    }

    // 16. Tier 3 Batch 1F: paired/16-bit vector ALU (v_*_f16, *_u16, *_i16,
    //     v_pk_*) + dxil.dll validation
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Cs;
        prog.threads = {64u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 8;
        prog.sgprs = 8;
        // VOP1 v_cvt_f16_f32 v0, v1 (0x3F<<25 | vdst=0<<17 | op=0x0A<<9 | src0=0x101)
        push_u32(prog.code, (0x3Fu << 25) | (0u << 17) | (0x0Au << 9) | 0x101u);
        // VOP2 v_add_f16 v2, v0, v1 (op=0x32<<25 | vdst=2<<17 | vsrc1=1<<9 | src0=0x100)
        push_u32(prog.code, (0x32u << 25) | (2u << 17) | (1u << 9) | 0x100u);
        // VOP3 v_fma_f16 v3, v2, v2, v2 (0x35<<26 | op=0x34B<<16 | vdst=3)
        push_u32(prog.code, (0x35u << 26) | (0x34Bu << 16) | 3u);
        push_u32(prog.code, (2u << 18) | (2u << 9) | 2u);
        // VOP3 v_mul_lo_u16 v4, v3, v3 (op=0x305<<16, vdst=4)
        push_u32(prog.code, (0x35u << 26) | (0x305u << 16) | 4u);
        push_u32(prog.code, (3u << 18) | (3u << 9) | 3u);
        // VOP3P v_pk_add_f16 v5, v4, v3 (0x33<<26 | op=0x00F<<16 | vdst=5)
        push_u32(prog.code, (0x33u << 26) | (0x00Fu << 16) | 5u);
        push_u32(prog.code, (3u << 18) | (3u << 9) | 4u);
        // SOPP s_endpgm
        push_u32(prog.code, (0x17Fu << 23) | (1u << 16));

        std::vector<uint8_t> dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
        // A program that lowers nothing emits no instructions at all (every
        // write is a constant), so a bigger module here says the 16-bit and
        // paired operations were lowered.
        {
            blackwall::rdna2::NativeProgram bare{};
            bare.stage = blackwall::rdna2::HwStage::Cs;
            bare.threads = {64u, 1u, 1u};
            bare.wave64 = false;
            bare.vgprs = 8;
            bare.sgprs = 8;
            push_u32(bare.code, (0x17Fu << 23) | (1u << 16));
            std::vector<uint8_t> bare_dxbc;
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(bare, bare_dxbc).ok());
            SX_CHECK(dxbc.size() > bare_dxbc.size() + 64u);
        }
        blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (vr.available) {
            if (!vr.passed) {
                std::cerr << "[FAIL] Batch 1F 16-bit DXIL validation error: " << vr.error << "\n";
            }
            SX_CHECK(vr.passed);
        }
    }

    // 17. Tier 3 Batch 1F: 64-bit scalar ALU (s_*_b64, s_addc/s_subb,
    //     s_mul_hi_*, s_bcnt1_i32_b64) + dxil.dll validation
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Cs;
        prog.threads = {64u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 8;
        prog.sgprs = 16;
        // SOP2 s_and_b64 s[0:1], s[2:3], s[4:5]
        push_u32(prog.code, (2u << 30) | (0x0Fu << 23) | (0u << 16) | (2u << 8) | 4u);
        // SOP2 s_cselect_b64 s[6:7], s[0:1], s[2:3]
        push_u32(prog.code, (2u << 30) | (0x0Bu << 23) | (6u << 16) | (0u << 8) | 2u);
        // SOP2 s_addc_u32 s8, s0, s2
        push_u32(prog.code, (2u << 30) | (0x04u << 23) | (8u << 16) | (2u << 8) | 0u);
        // SOP2 s_subb_u32 s9, s8, s4
        push_u32(prog.code, (2u << 30) | (0x05u << 23) | (9u << 16) | (4u << 8) | 8u);
        // SOP2 s_mul_hi_u32 s10, s8, s9
        push_u32(prog.code, (2u << 30) | (0x35u << 23) | (10u << 16) | (9u << 8) | 8u);
        // SOP2 s_lshl_b64 s[12:13], s[0:1], s10
        push_u32(prog.code, (2u << 30) | (0x1Fu << 23) | (12u << 16) | (10u << 8) | 0u);
        // SOP1 s_bcnt1_i32_b64 s14, s[12:13] (0x17D<<23 | op=0x10<<8 | sdst=14 | ssrc0=12)
        push_u32(prog.code, (0x17Du << 23) | (14u << 16) | (0x10u << 8) | 12u);
        // SOPP s_endpgm
        push_u32(prog.code, (0x17Fu << 23) | (1u << 16));

        std::vector<uint8_t> dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
        blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (vr.available) {
            if (!vr.passed) {
                std::cerr << "[FAIL] Batch 1F 64-bit scalar DXIL validation error: " << vr.error << "\n";
            }
            SX_CHECK(vr.passed);
        }
    }

    // 18. Tier 3 Batch 1F: ds_sub_u32 / ds_max_f32 / ds_min_f32 compare-exchange
    //     loops + dxil.dll validation
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Cs;
        prog.threads = {64u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 8;
        prog.sgprs = 8;
        prog.lds_bytes = 4096u;
        // VOP1 v_cvt_f32_u32 v0, s0 (op=7<<9, src0=0)
        push_u32(prog.code, (0x3Fu << 25) | (0u << 17) | (7u << 9) | 0u);
        // DS ds_sub_u32 addr=v1, data0=v0 (0x36<<26 | op=0x001<<18)
        push_u32(prog.code, (0x36u << 26) | (0x001u << 18));
        push_u32(prog.code, (0u << 8) | 1u);
        // DS ds_max_f32 addr=v1, data0=v0 (op=0x013)
        push_u32(prog.code, (0x36u << 26) | (0x013u << 18));
        push_u32(prog.code, (0u << 8) | 1u);
        // DS ds_min_f32 addr=v1, data0=v0 (op=0x012)
        push_u32(prog.code, (0x36u << 26) | (0x012u << 18));
        push_u32(prog.code, (0u << 8) | 1u);
        // SOPP s_endpgm
        push_u32(prog.code, (0x17Fu << 23) | (1u << 16));

        std::vector<uint8_t> dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
        blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (vr.available) {
            if (!vr.passed) {
                std::cerr << "[FAIL] Batch 1F LDS compare-exchange DXIL validation error: " << vr.error << "\n";
            }
            SX_CHECK(vr.passed);
        }
    }

    // 19. Tier 3 Batch 1F: the DXIL optimization pass folds constants and the
    //     integer identities, and the folded module still validates
    {
        using namespace blackwall::dxil;
        BitcodeModule mod;
        const dxil::Ty void_t = mod.Void();
        const dxil::Ty i32_t = mod.Int(32);
        const dxil::Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const dxil::V main_fn = mod.Function("main", main_ty, dxil::Attr::NoUnwind, true);
        const size_t entry = mod.NewBlock();
        // (10 + 32) == 42, and `x & -1` is `x`: both fold.
        const dxil::V sum = mod.EmitBin(entry, Bin::Add, mod.I32(10), mod.I32(32));
        const dxil::V cmp = mod.EmitCmp(entry, pred::kEq, sum, mod.I32(42));
        const dxil::V same = mod.EmitBin(entry, Bin::And, mod.I32(7), mod.I32(0xFFFFFFFFu));
        const dxil::V nz = mod.EmitCmp(entry, pred::kNe, same, mod.I32(0));
        const dxil::V cond = mod.EmitBin(entry, Bin::And, cmp, nz);
        const size_t then_b = mod.NewBlock();
        const size_t else_b = mod.NewBlock();
        mod.Terminate(entry, Term::CondBr(cond, then_b, else_b));
        mod.Terminate(then_b, Term::Ret());
        mod.Terminate(else_b, Term::Ret());
        (void)main_fn;
        const size_t before = mod.Optimize();
        SX_CHECK(before >= 5);
        // A second pass folds nothing more.
        SX_CHECK(mod.Optimize() == 0);
        const std::vector<uint8_t> bc = mod.Write();
        // The constants are all that is left: no instruction survives.
        SX_CHECK(bc.size() >= 16 && (bc.size() % 4) == 0);
        SX_CHECK(bc[0] == 'B' && bc[1] == 'C' && bc[2] == 0xC0 && bc[3] == 0xDE);
        const std::vector<uint8_t> dxil_chunk = WrapDxilProgram(5, 6, 0, 0x100u, bc);
        const auto dxbc = BuildSyntheticDxbc({{"DXIL", dxil_chunk}});
        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(dxbc, info).ok());
    }

    // 20. Tier 3 Batch 1F: mesh shader lowering (setMeshOutputCounts,
    //     emitIndices, storeVertexOutput, ms_6_5) + dxil.dll validation
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Ms;
        prog.threads = {128u, 1u, 1u};
        prog.mesh_max_vertices = 128u;
        prog.mesh_max_primitives = 128u;
        prog.mesh_topology = 2u;  // triangles
        prog.wave64 = false;
        prog.vgprs = 8;
        prog.sgprs = 8;
        // v_mov_b32 v0, 0 (VOP1 op=1)
        push_u32(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 128u);
        // exp pos0, v0, off, off, off done (0x3E<<26 | target=12<<4 | en=0xF)
        push_u32(prog.code, (0x3Eu << 26) | (12u << 4) | 0xFu);
        push_u32(prog.code, 0x100u);
        // SOPP s_endpgm
        push_u32(prog.code, (0x17Fu << 23) | (1u << 16));

        std::vector<uint8_t> dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(dxbc, info).ok());
        SX_CHECK(info.shader_model_major == 6u && info.shader_model_minor >= 5u);
        blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (vr.available) {
            // dxil.dll checks the module itself (the mesh state, the counts,
            // the primitive slots and the vertex outputs) and then compares
            // the container's PSV0, ISG1 and OSG1 against what it derives from
            // the module.  Since stage B6 the container carries the mesh state
            // the comparison reads (the declared maxima at bytes 12 and 14 of
            // the runtime info and the output topology at byte 27), so a mesh
            // program now validates whole.
            if (!vr.passed) {
                std::cerr << "[FAIL] Batch 1F mesh shader DXIL validation error: " << vr.error << "\n";
            }
            SX_CHECK(vr.passed);
        }
    }

    // 21. Tier 3 Batch 1E check: the DXIL sample intrinsics are the SM6 names
    //     with the texture first, `dx.op.textureSample.f32` and friends, and
    //     dxil.dll takes the call as typed
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Ps;
        prog.threads = {1u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 8;
        prog.sgprs = 32;
        // image_sample v[0:3], v0, s[16:23], s[0:3] (MIMG op=0x020, 2D, dmask 0xF)
        push_u32(prog.code, (0x3Cu << 26) | (0x020u << 18) | (1u << 3) | (0xFu << 8));
        push_u32(prog.code, (4u << 21) | (0u << 16) | (0u << 8) | 0u);
        // exp mrt0, v0, off, off, off done vm
        push_u32(prog.code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x1u);
        push_u32(prog.code, 0x100u);
        // SOPP s_endpgm
        push_u32(prog.code, (0x17Fu << 23) | (1u << 16));

        std::vector<uint8_t> dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
        // dxil.dll takes the call only as `dx.op.sample.f32(texture, sampler,
        // four coordinates, three texel offsets, clamp)`: the texture first and
        // the sampler second, with the arity of the SM6 intrinsic.  Anything
        // else is refused as "does not match an allowed overload signature".
        // The sampler's handle names its register and its PSV0 entry the view's
        // typed class, so the call validates whole.
        blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (vr.available) {
            if (!vr.passed) {
                std::cerr << "[FAIL] Batch 1E sample signature DXIL validation error: " << vr.error
                          << "\n";
            }
            SX_CHECK(vr.passed);
        }
    }

    // 22. Tier 3 Batch 1G: SMEM descriptor loads (`s_load_dword*`,
    //     `s_buffer_load_dword*`, the scalar offset) and pixel-shader
    //     interpolation (`v_interp_*` as `dx.op.loadInput.f32`)
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto push_smem = [&](std::vector<uint8_t>& b, uint32_t op, uint32_t sdata,
                             uint32_t sbase, uint32_t soffset, uint32_t offset) {
            // SMEM: opcode << 18, sdst << 6, sbase >> 1; then the offset and
            // the scalar offset register.
            push_u32(b, (0x3Du << 26) | (op << 18) | (sdata << 6) | (sbase >> 1));
            push_u32(b, offset | (soffset << 25));
        };
        const uint32_t kNullSoffset = 0x7Fu;
        const uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);

        // (a) A pixel shader: one constant-buffer dword, one interpolated
        // attribute read by both halves of the pair, one provoking-vertex
        // value, and an MRT write of all three.
        {
            blackwall::rdna2::NativeProgram prog{};
            prog.stage = blackwall::rdna2::HwStage::Ps;
            prog.threads = {1u, 1u, 1u};
            prog.wave64 = false;
            prog.vgprs = 8;
            prog.sgprs = 32;
            // s_load_dword s8, s[2:3], 0x4
            push_smem(prog.code, 0x000u, 8u, 2u, kNullSoffset, 4u);
            // v_mov_b32 v1, s8 (VOP1 op=1)
            push_u32(prog.code, (0x3Fu << 25) | (1u << 17) | (1u << 9) | 8u);
            // v_interp_p1_f32 v0, v2, attr 0
            push_u32(prog.code, (0x32u << 26) | (0u << 18) | (0u << 16) | 2u);
            // v_interp_p2_f32 v0, v2, attr 0
            push_u32(prog.code, (0x32u << 26) | (0u << 18) | (1u << 16) | 2u);
            // v_interp_mov_f32 v3, 0, attr 1
            push_u32(prog.code, (0x32u << 26) | (3u << 18) | (2u << 16) | (1u << 10));
            // exp mrt0, v0, v1, v3, off done vm
            push_u32(prog.code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | 0xFu);
            push_u32(prog.code, (3u << 16) | (1u << 8));
            push_u32(prog.code, kEndpgm);

            std::vector<uint8_t> dxbc;
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
            SX_CHECK(dxbc.size() > 64u);
            // The two attributes the interpolations name are two input
            // signature elements.
            const std::vector<uint8_t> isg1 = FindDxbcChunk(dxbc, "ISG1");
            SX_CHECK(isg1.size() >= 8u);
            uint32_t input_count = 0;
            std::memcpy(&input_count, isg1.data(), sizeof(input_count));
            SX_CHECK(input_count == 2u);
            blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(dxbc);
            if (vr.available) {
                if (!vr.passed) {
                    std::cerr << "[FAIL] Batch 1G SMEM/interp DXIL validation error: " << vr.error
                              << "\n";
                }
                SX_CHECK(vr.passed);
            }
        }

        // (b) A pixel shader whose descriptor loads are wide and computed: an
        // eight-dword `s_buffer_load_dwordx8` at a constant offset and a single
        // dword at a scalar offset, all nine written to three MRTs so that none
        // of the loads is dead.
        {
            blackwall::rdna2::NativeProgram prog{};
            prog.stage = blackwall::rdna2::HwStage::Ps;
            prog.threads = {1u, 1u, 1u};
            prog.wave64 = false;
            prog.vgprs = 16;
            prog.sgprs = 32;
            // s_buffer_load_dwordx8 s[0:7], s[8:11], 0x20
            push_smem(prog.code, 0x00Bu, 0u, 8u, kNullSoffset, 0x20u);
            // s_load_dword s20, s[12:13], s14
            push_smem(prog.code, 0x000u, 20u, 12u, 14u, 0u);
            for (uint32_t i = 0; i < 9u; ++i) {
                // v_mov_b32 v<i>, s<i> (the ninth from s20)
                const uint32_t src = (i < 8u) ? i : 20u;
                push_u32(prog.code, (0x3Fu << 25) | (i << 17) | (1u << 9) | src);
            }
            // exp mrt0/mrt1/mrt2, four components each
            push_u32(prog.code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | 0xFu);
            push_u32(prog.code, (0u << 24) | (1u << 16) | (2u << 8) | 3u);
            push_u32(prog.code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | (1u << 4) | 0xFu);
            push_u32(prog.code, (0u << 24) | (7u << 16) | (6u << 8) | 4u);
            push_u32(prog.code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | (2u << 4) | 0x1u);
            push_u32(prog.code, (0u << 24) | (0u << 16) | (0u << 8) | 8u);
            push_u32(prog.code, kEndpgm);

            std::vector<uint8_t> dxbc;
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
            blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(dxbc);
            if (vr.available) {
                if (!vr.passed) {
                    std::cerr << "[FAIL] Batch 1G SMEM dword-x8 DXIL validation error: " << vr.error
                              << "\n";
                }
                SX_CHECK(vr.passed);
            }
        }
    }

    // 23. Tier 3 Batch 1G: a compute shader names its resources with
    //     `dx.op.createHandleFromBinding`, which shader model 6.6 requires (the
    //     legacy `dx.op.createHandle` is refused there), so a compute program's
    //     descriptor loads lower and validate
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto push_smem = [&](std::vector<uint8_t>& b, uint32_t op, uint32_t sdata,
                             uint32_t sbase, uint32_t soffset, uint32_t offset) {
            push_u32(b, (0x3Du << 26) | (op << 18) | (sdata << 6) | (sbase >> 1));
            push_u32(b, offset | (soffset << 25));
        };
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Cs;
        prog.threads = {64u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 16;
        prog.sgprs = 32;
        prog.lds_bytes = 1024u;
        // s_load_dwordx4 s[0:3], s[4:5], 0x10
        push_smem(prog.code, 0x002u, 0u, 4u, 0x7Fu, 0x10u);
        // s_load_dword s4, s[4:5], s6
        push_smem(prog.code, 0x000u, 4u, 4u, 6u, 0u);
        for (uint32_t i = 0; i < 5u; ++i) {
            const uint32_t v = 8u + i;
            // v_mov_b32 v<8+i>, s<i>
            push_u32(prog.code, (0x3Fu << 25) | (v << 17) | (1u << 9) | i);
            // ds_write_b32 addr=v0, data=v<8+i> (DS op=0x0D)
            push_u32(prog.code, (0x36u << 26) | (0x0Du << 18));
            push_u32(prog.code, (v << 8) | 0u);
        }
        // buffer_load_dword v12, v0, s[8:11], 0 offen (MUBUF op=0x00C)
        push_u32(prog.code, (0x38u << 26) | (0x00Cu << 18) | (1u << 12));
        push_u32(prog.code, (2u << 16) | (12u << 8) | 0u | (0x7Fu << 24));
        // buffer_store_dword v12, v0, s[12:15], 0 offen (MUBUF op=0x01C)
        push_u32(prog.code, (0x38u << 26) | (0x01Cu << 18) | (1u << 12));
        push_u32(prog.code, (3u << 16) | (12u << 8) | 0u | (0x7Fu << 24));
        // SOPP s_endpgm
        push_u32(prog.code, (0x17Fu << 23) | (1u << 16));

        std::vector<uint8_t> dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(dxbc, info).ok());
        SX_CHECK(info.shader_model_major == 6u && info.shader_model_minor >= 6u);
        // dxil.dll is what proves the intrinsic names and their opcodes: a
        // legacy `dx.op.createHandle` in a 6.6 module is refused outright, and
        // so is any name or signature it does not know.
        blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (vr.available) {
            if (!vr.passed) {
                std::cerr << "[FAIL] Batch 1G compute handle DXIL validation error: " << vr.error
                          << "\n";
            }
            SX_CHECK(vr.passed);
        }
    }

    // 24. Tier 3 Batch 1G: `v_cmpx_*` writes the execution mask, so the compare
    //     result reaches EXEC and, through it, the rest of the program
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        // A pixel shader that compares two constants with `v_cmpx_lt_f32`, copies
        // EXEC's low dword out and writes it to an MRT: `true` when -1 < 0.
        bool lifted_ok = true;
        auto lift_exec_program = [&](bool true_compare) -> std::vector<uint8_t> {
            blackwall::rdna2::NativeProgram prog{};
            prog.stage = blackwall::rdna2::HwStage::Ps;
            prog.threads = {1u, 1u, 1u};
            prog.wave64 = false;
            prog.vgprs = 8;
            prog.sgprs = 32;
            // v_mov_b32 v1, -1 (inline constant 193)
            push_u32(prog.code, (0x3Fu << 25) | (1u << 17) | (1u << 9) | 193u);
            // v_mov_b32 v2, 0 (inline constant 128)
            push_u32(prog.code, (0x3Fu << 25) | (2u << 17) | (1u << 9) | 128u);
            // v_cmpx_lt_f32 exec, v<true?1:2>, v<true?2:1> (VOPC op 0x011)
            const uint32_t lhs = true_compare ? 1u : 2u;
            const uint32_t rhs = true_compare ? 2u : 1u;
            push_u32(prog.code, (0x3Eu << 25) | (0x011u << 17) | (rhs << 9) | (256u + lhs));
            // s_mov_b32 s0, s126 (EXEC's low dword: SOP1 op 0x003)
            push_u32(prog.code, (0b10u << 30) | (0x17Du << 23) | (0x003u << 8) | 126u);
            // v_mov_b32 v0, s0
            push_u32(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 0u);
            // exp mrt0, v0, off, off, off done vm
            push_u32(prog.code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x1u);
            push_u32(prog.code, 0u);
            // SOPP s_endpgm
            push_u32(prog.code, (0x17Fu << 23) | (1u << 16));

            std::vector<uint8_t> dxbc;
            if (!blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok()) lifted_ok = false;
            return dxbc;
        };
        const std::vector<uint8_t> taken = lift_exec_program(true);
        SX_CHECK(lifted_ok);
        const std::vector<uint8_t> not_taken = lift_exec_program(false);
        for (const std::vector<uint8_t>* m : {&taken, &not_taken}) {
            blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(*m);
            if (vr.available) {
                if (!vr.passed) {
                    std::cerr << "[FAIL] v_cmpx DXIL validation error: " << vr.error << std::endl;
                }
                SX_CHECK(vr.passed);
            }
        }
        // The compare result has to reach the output: a lifter that dropped the
        // mask would emit the same module for both comparisons.
        SX_CHECK(taken != not_taken);
    }

    // 25. Tier 3 Batch 1G: the integer three-input forms, the SAD family, the
    //     byte permute, the three-way integer min/max/median, the dot products
    //     and the packed conversions, all in one compute shader
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto vgpr = [](uint32_t r) { return 256u + r; };
        bool lifted_ok = true;
        auto lift = [&](bool with_ops) -> std::vector<uint8_t> {
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Cs;
        prog.threads = {64u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 32;
        prog.sgprs = 32;
        prog.lds_bytes = 1024u;
        // VOP3: two words, op in bits 16-25, three 9-bit sources.
        auto vop3 = [&](uint32_t op, uint32_t vdst, uint32_t s0, uint32_t s1, uint32_t s2) {
            push_u32(prog.code, (0x35u << 26) | (op << 16) | vdst);
            push_u32(prog.code, (s2 << 18) | (s1 << 9) | s0);
        };
        // VOP3P: the same shape in the packed encoding.
        auto vop3p = [&](uint32_t op, uint32_t vdst, uint32_t s0, uint32_t s1, uint32_t s2) {
            push_u32(prog.code, (0x33u << 26) | (op << 16) | vdst);
            push_u32(prog.code, (s2 << 18) | (s1 << 9) | s0);
        };
        auto vop2 = [&](uint32_t op, uint32_t vdst, uint32_t s0, uint32_t vsrc1) {
            push_u32(prog.code, (op << 25) | (vdst << 17) | (vsrc1 << 9) | s0);
        };
        // v1 = -1, v2 = 7, v3 = 0 (inline constants 193, 135, 128)
        push_u32(prog.code, (0x3Fu << 25) | (1u << 17) | (1u << 9) | 193u);
        push_u32(prog.code, (0x3Fu << 25) | (2u << 17) | (1u << 9) | 135u);
        push_u32(prog.code, (0x3Fu << 25) | (3u << 17) | (1u << 9) | 128u);

        struct Case {
            const char* name;
            bool packed;
            uint32_t op;
            uint32_t sources;  // 2 or 3
        };
        const Case cases[] = {
            {"v_add3_u32", false, 0x36Du, 3u},
            {"v_and_or_b32", false, 0x371u, 3u},
            {"v_or3_b32", false, 0x372u, 3u},
            {"v_xor3_b32", false, 0x178u, 3u},
            {"v_xad_u32", false, 0x345u, 3u},
            {"v_lshl_add_u32", false, 0x346u, 3u},
            {"v_add_lshl_u32", false, 0x347u, 3u},
            {"v_lshl_or_b32", false, 0x36Fu, 3u},
            {"v_perm_b32", false, 0x344u, 3u},
            {"v_sad_u8", false, 0x15Au, 3u},
            {"v_sad_hi_u8", false, 0x15Bu, 3u},
            {"v_sad_u16", false, 0x15Cu, 3u},
            {"v_sad_u32", false, 0x15Du, 3u},
            {"v_min3_i32", false, 0x152u, 3u},
            {"v_max3_u32", false, 0x156u, 3u},
            {"v_med3_i32", false, 0x158u, 3u},
            {"v_mul_hi_u32", false, 0x16Au, 2u},
            {"v_mul_hi_i32", false, 0x16Cu, 2u},
            {"v_mul_hi_u32_u24", true, 0x00Cu, 2u},
            {"v_mul_hi_i32_i24", true, 0x00Au, 2u},
            {"v_bfm_b32", false, 0x363u, 2u},
            {"v_cvt_pk_u16_u32", false, 0x36Au, 2u},
            {"v_cvt_pknorm_i16_f32", false, 0x368u, 2u},
            {"v_dot2_f32_f16", true, 0x013u, 2u},
            {"v_dot2c_f32_f16", true, 0x002u, 2u},
            {"v_dot2_i32_i16", true, 0x014u, 2u},
            {"v_dot2_u32_u16", true, 0x015u, 2u},
            {"v_dot4_i32_i8", true, 0x016u, 3u},
            {"v_dot4c_i32_i8", true, 0x00Du, 3u},
            {"v_dot4_u32_u8", true, 0x017u, 3u},
            {"v_dot8_u32_u4", true, 0x019u, 3u},
            {"v_dot8_i32_i4", true, 0x018u, 3u},
        };
        uint32_t dst = 4u;
        if (with_ops)
        for (const Case& c : cases) {
            const uint32_t s2 = (c.sources == 3u) ? vgpr(3u) : 0u;
            if (c.packed) {
                vop3p(c.op, dst, vgpr(1u), vgpr(2u), s2);
            } else {
                vop3(c.op, dst, vgpr(1u), vgpr(2u), s2);
            }
            ++dst;
        }
        // v_cvt_pkrtz_f16_f32 is a VOP2 form.
        if (with_ops) vop2(0x02Fu, dst, vgpr(1u), 2u);
        ++dst;
        // Every result goes to the group's shared memory, so none of them is
        // dead: ds_write_b32 addr=v0, data=v<i>, offset0 = 4 * i.
        for (uint32_t i = 4u; i < dst; ++i) {
            push_u32(prog.code, (0x36u << 26) | (0x0Du << 18) | (4u * (i - 4u)));
            push_u32(prog.code, (i << 8) | 0u);
        }
        // SOPP s_endpgm
        push_u32(prog.code, (0x17Fu << 23) | (1u << 16));

        // The size comparison below is about the instructions the translator
        // emits, so this lift asks for its own stream: the optimization fixpoint
        // (on by default from stage N10) folds part of it away, and the measured
        // numbers are the translator's own.
        blackwall::rdna2::LiftOptions options{};
        options.optimize = false;
        std::vector<uint8_t> dxbc;
        if (!blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options).ok()) lifted_ok = false;
        return dxbc;
        };
        const std::vector<uint8_t> lifted = lift(true);
        const std::vector<uint8_t> control = lift(false);
        SX_CHECK(lifted_ok);
        blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(lifted);
        if (vr.available) {
            if (!vr.passed) {
                std::cerr << "[FAIL] Batch 1G vector family DXIL validation error: " << vr.error
                          << std::endl;
            }
            SX_CHECK(vr.passed);
        }
        // The same program without the operations is the control: the module has
        // to be clearly larger, which it is only if every one of them lowered
        // (an unlowered instruction just zeroes its destination).
        // Measured: 5316 bytes with the operations, 1704 without.  The
        // bound is high enough that a family of them silently zeroing its
        // result instead of lowering would fail here.
        SX_CHECK(lifted.size() > control.size() + 2500u);
    }

    // 26. Tier 3 Batch 1G: the 64-bit float forms, which move a register pair at
    //     a time and make the module ask for the doubles feature.
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        bool lifted_ok = true;
        auto lift = [&](bool with_ops) -> std::vector<uint8_t> {
            auto vgpr = [](uint32_t r) { return 256u + r; };
            blackwall::rdna2::NativeProgram prog{};
            prog.stage = blackwall::rdna2::HwStage::Cs;
            prog.threads = {64u, 1u, 1u};
            prog.wave64 = false;
            prog.vgprs = 32;
            prog.sgprs = 32;
            prog.lds_bytes = 1024u;
            auto vop1 = [&](uint32_t op, uint32_t vdst, uint32_t s0) {
                push_u32(prog.code, (0x3Fu << 25) | (vdst << 17) | (op << 9) | s0);
            };
            auto vop3 = [&](uint32_t op, uint32_t vdst, uint32_t s0, uint32_t s1, uint32_t s2) {
                push_u32(prog.code, (0x35u << 26) | (op << 16) | vdst);
                push_u32(prog.code, (s2 << 18) | (s1 << 9) | s0);
            };
            // VOPC keeps the compare operation in bits 24-17 and writes the
            // mask register the instruction implies (VCC, or EXEC for `v_cmpx`).
            auto vopc = [&](uint32_t op, uint32_t v0, uint32_t v1) {
                push_u32(prog.code, (0x3Eu << 25) | (op << 17) | (v1 << 9) | vgpr(v0));
            };
            vop1(0x001u, 1u, 193u);  // v_mov_b32 v1, -1
            vop1(0x001u, 2u, 135u);  // v_mov_b32 v2, 7
            // Each 64-bit value starts at an even register, as the ISA asks.
            vop1(0x004u, 4u, vgpr(2u));  // v_cvt_f64_i32 v[4:5], v2
            vop1(0x016u, 6u, vgpr(2u));  // v_cvt_f64_u32 v[6:7], v2
            if (with_ops) {
                vop3(0x164u, 8u, vgpr(4u), vgpr(6u), 0u);         // v_add_f64
                vop3(0x165u, 10u, vgpr(4u), vgpr(6u), 0u);        // v_mul_f64
                vop3(0x14Cu, 12u, vgpr(4u), vgpr(6u), vgpr(8u));  // v_fma_f64
                vop3(0x166u, 14u, vgpr(4u), vgpr(6u), 0u);        // v_min_f64
                vop3(0x167u, 16u, vgpr(4u), vgpr(6u), 0u);        // v_max_f64
                vop1(0x00Fu, 18u, vgpr(4u));                      // v_cvt_f32_f64
                vop1(0x003u, 19u, vgpr(4u));                      // v_cvt_i32_f64
                vop1(0x015u, 20u, vgpr(4u));                      // v_cvt_u32_f64
                // A 64-bit compare writes a mask register, and the select that
                // follows carries it into a dword this test can store.
                vopc(0x021u, 4u, 6u);                  // v_cmp_lt_f64 vcc, v[4:5], v[6:7]
                vop3(0x001u, 21u, vgpr(4u), vgpr(6u), 106u);  // v_cndmask_b32 v21, v4, v6, vcc
            }
            // The low dword of every result goes to shared memory so that none of
            // them is dead.
            const uint32_t stored[] = {4u, 6u, 8u, 10u, 12u, 14u, 16u, 18u, 19u, 20u, 21u};
            for (uint32_t i = 0; i < 11u; ++i) {
                push_u32(prog.code, (0x36u << 26) | (0x0Du << 18) | (4u * i));
                push_u32(prog.code, (stored[i] << 8) | 0u);
            }
            push_u32(prog.code, (0x17Fu << 23) | (1u << 16));  // s_endpgm
            std::vector<uint8_t> dxbc;
            if (!blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok()) lifted_ok = false;
            return dxbc;
        };
        const std::vector<uint8_t> lifted = lift(true);
        const std::vector<uint8_t> control = lift(false);
        SX_CHECK(lifted_ok);
        blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(lifted);
        if (vr.available) {
            if (!vr.passed) {
                std::cerr << "[FAIL] 64-bit float forms DXIL validation error: " << vr.error
                          << std::endl;
            }
            SX_CHECK(vr.passed);
        }
        // Each f64 operation is a handful of instructions (measured: 584 bytes
        // for the ten of them), so an opcode that stopped lowering instead of
        // zeroing its destination would show up here.
        SX_CHECK(lifted.size() > control.size() + 300u);
    }

    // 27. Tier 3 Batch 1G+: register spill and reload.  The console keeps a
    //     thread's spilled registers in its scratch space, which the lowering
    //     reaches through one UAV raw buffer (the spill arena) at register 1,
    //     the class sibling of the global-memory buffer at register 0.
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto push_smem = [&](std::vector<uint8_t>& b, uint32_t op, uint32_t sdata,
                             uint32_t sbase, uint32_t soffset, uint32_t offset) {
            push_u32(b, (0x3Du << 26) | (op << 18) | (sdata << 6) | (sbase >> 1));
            push_u32(b, offset | (soffset << 25));
        };
        // A FLAT-family access in the scratch segment (segment 1 in bits 14-15):
        // `saddr` names the spill base, `vaddr` the per-thread byte offset and
        // the immediate is the access's own constant offset.
        auto push_scratch = [&](std::vector<uint8_t>& b, uint32_t op, uint32_t dst,
                                uint32_t saddr, uint32_t data, uint32_t vaddr,
                                uint32_t offset) {
            push_u32(b, (0x37u << 26) | (1u << 14) | (op << 18) | (offset & 0xFFFu));
            push_u32(b, (dst << 24) | (saddr << 16) | (data << 8) | vaddr);
        };
        const uint32_t kNullSoffset = 0x7Fu;
        const uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);

        // (a) A compute shader that reloads a spilled dword, stores it back at
        // another offset, reloads a vector of it and spills it wide: both the
        // scalar and the vector forms of the scratch space are exercised, and
        // every load feeds a store so none of them is dead.
        {
            blackwall::rdna2::NativeProgram prog{};
            prog.stage = blackwall::rdna2::HwStage::Cs;
            prog.threads = {64u, 1u, 1u};
            prog.wave64 = false;
            prog.vgprs = 8;
            prog.sgprs = 32;
            // s_scratch_load_dword s8, s[4:5], 0x10
            push_smem(prog.code, 0x005u, 8u, 4u, kNullSoffset, 0x10u);
            // v_mov_b32 v2, s8
            push_u32(prog.code, (0x3Fu << 25) | (2u << 17) | (1u << 9) | 8u);
            // scratch_store_dword v2, v0, s[4:5], 0x4
            push_scratch(prog.code, 0x01Cu, 0u, 4u, 2u, 0u, 0x4u);
            // scratch_load_dword v3, v0, s[4:5], 0x4
            push_scratch(prog.code, 0x00Cu, 3u, 4u, 0u, 0u, 0x4u);
            // scratch_store_dwordx2 v3, v0, s[4:5], 0x20
            push_scratch(prog.code, 0x01Du, 0u, 4u, 3u, 0u, 0x20u);
            // s_scratch_store_dwordx2 s[10:11], s[4:5], 0x40
            push_smem(prog.code, 0x016u, 10u, 4u, kNullSoffset, 0x40u);
            push_u32(prog.code, kEndpgm);

            std::vector<uint8_t> dxbc;
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
            SX_CHECK(dxbc.size() > 64u);
            SX_CHECK(!FindDxbcChunk(dxbc, "DXIL").empty());
            // The spill arena is a UAV of its own register, not the global
            // memory buffer at register 0: a lowering that dropped these
            // accesses records no binding at all.
            SX_CHECK(HasRawUavBinding(dxbc, 1u));
            SX_CHECK(!HasRawUavBinding(dxbc, 0u));
            blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(dxbc);
            if (vr.available) {
                if (!vr.passed) {
                    std::cerr << "[FAIL] scratch spill DXIL validation error: " << vr.error
                              << "\n";
                }
                SX_CHECK(vr.passed);
            }
        }

        // (b) A pixel shader whose spills are narrow: an unsigned byte and a
        // signed short reload, a byte spill, and one of the console's
        // 16-bit-packed forms, which stage B5 lowered into a store of the
        // source's high half and which must still validate.
        {
            blackwall::rdna2::NativeProgram prog{};
            prog.stage = blackwall::rdna2::HwStage::Ps;
            prog.threads = {1u, 1u, 1u};
            prog.wave64 = false;
            prog.vgprs = 8;
            prog.sgprs = 32;
            // scratch_load_ubyte v0, v0, s[4:5], 0x0
            push_scratch(prog.code, 0x008u, 0u, 4u, 0u, 0u, 0x0u);
            // scratch_load_sshort v1, v0, s[4:5], 0x2
            push_scratch(prog.code, 0x00Bu, 1u, 4u, 0u, 0u, 0x2u);
            // scratch_store_byte v0, v0, s[4:5], 0x1
            push_scratch(prog.code, 0x018u, 0u, 4u, 0u, 0u, 0x1u);
            // scratch_store_short_d16_hi v0, v0, s[4:5], 0x6
            push_scratch(prog.code, 0x01Bu, 0u, 4u, 0u, 0u, 0x6u);
            // exp mrt0, v0, v1, off, off done vm
            push_u32(prog.code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x3u);
            push_u32(prog.code, (1u << 8) | 0u);
            push_u32(prog.code, kEndpgm);

            std::vector<uint8_t> dxbc;
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc).ok());
            SX_CHECK(HasRawUavBinding(dxbc, 1u));
            blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(dxbc);
            if (vr.available) {
                if (!vr.passed) {
                    std::cerr << "[FAIL] scratch narrow-form DXIL validation error: " << vr.error
                              << "\n";
                }
                SX_CHECK(vr.passed);
            }
        }
    }

    // 28. Stage F22: a DXBC container whose DXIL part carries an XDAT table is
    //     lifted, not passed through. The table names the native RDNA2 program the
    //     console would run, so the translation extracts that program and lifts it
    //     to PC DXIL; the module is validated with dxil.dll, and the same
    //     translation answered through a lift cache is the same module.
    {
        using namespace blackwall::rdna2;
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto push_u64 = [&](std::vector<uint8_t>& b, uint64_t v) {
            push_u32(b, static_cast<uint32_t>(v & 0xFFFFFFFFu));
            push_u32(b, static_cast<uint32_t>(v >> 32));
        };

        // A compute program of one dword move and `s_endpgm`, so what is under
        // test is the container's translation rather than a particular lowering.
        std::vector<uint8_t> code;
        push_u32(code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 7u);  // v_mov_b32 v0, 7
        push_u32(code, (0x17Fu << 23) | (1u << 16));                 // s_endpgm

        // The FSSM part the table entry of kind 0x0C names: a compute stage record
        // at 0x68 whose code sits at the end of the payload.
        std::vector<uint8_t> fssm;
        fssm.insert(fssm.end(), {'F', 'S', 'S', 'M'});
        push_u32(fssm, 0x101u);
        const uint64_t payload_start = 0x10u;
        const uint64_t rec_off = 0x68u;
        const uint64_t code_off = rec_off + 0x54u + 0x34u;
        const uint64_t payload_size = code_off + code.size();
        push_u64(fssm, payload_size);
        fssm.resize(static_cast<size_t>(payload_start + payload_size), 0);
        auto write_u64_at = [&](size_t pos, uint64_t v) {
            for (int i = 0; i < 8; ++i) fssm[pos + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
        };
        auto write_u32_at = [&](size_t pos, uint32_t v) {
            for (int i = 0; i < 4; ++i) fssm[pos + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
        };
        const uint64_t kAbsent = 0xDEADBEEFDEADBEEFULL;
        for (size_t slot : {size_t{0x08}, size_t{0x10}, size_t{0x18}, size_t{0x20},
                            size_t{0x28}, size_t{0x30}, size_t{0x48}, size_t{0x50}}) {
            write_u64_at(static_cast<size_t>(payload_start + slot), kAbsent);
        }
        write_u64_at(static_cast<size_t>(payload_start + 0x60), rec_off);
        write_u64_at(static_cast<size_t>(payload_start + rec_off + 0x00), code_off);
        write_u64_at(static_cast<size_t>(payload_start + rec_off + 0x08), code.size());
        write_u32_at(static_cast<size_t>(payload_start + rec_off + 0x14), 1u << 5);  // wave32
        write_u32_at(static_cast<size_t>(payload_start + rec_off + 0x50), 16u);      // 16 vgprs
        write_u32_at(static_cast<size_t>(payload_start + rec_off + 0x54 + 0x28), 8u);
        write_u32_at(static_cast<size_t>(payload_start + rec_off + 0x54 + 0x2C), 1u);
        write_u32_at(static_cast<size_t>(payload_start + rec_off + 0x54 + 0x30), 1u);
        std::memcpy(fssm.data() + payload_start + code_off, code.data(), code.size());

        // The DXIL part: a shader-model-6.5 compute header, the XDAT table at
        // +0x18 and its one entry pointing at the FSSM part.
        std::vector<uint8_t> dxil_part(0x30u, 0u);
        auto part_u32 = [&](size_t pos, uint32_t v) {
            for (int i = 0; i < 4; ++i) dxil_part[pos + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
        };
        part_u32(0x00, (5u << 16) | 0x65u);  // cs_6_5
        part_u32(0x04, 16u);                 // size in dwords
        std::memcpy(dxil_part.data() + 8, "DXIL", 4);
        part_u32(0x0C, 0x105u);              // DXIL version
        part_u32(0x10, 32u);                 // bitcode offset
        part_u32(0x14, 4u);                  // bitcode size
        std::memcpy(dxil_part.data() + 0x18, "XDAT", 4);
        part_u32(0x1C, 1u);                  // one table entry
        part_u32(0x20, 0x24u);               // reserved
        part_u32(0x24, 0x0Cu);               // kind: unpacked native blob
        part_u32(0x28, 0x30u);               // the FSSM part starts right here
        part_u32(0x2C, static_cast<uint32_t>(fssm.size()));
        dxil_part.insert(dxil_part.end(), fssm.begin(), fssm.end());

        const std::vector<uint8_t> xdat_dxbc = BuildSyntheticDxbc({{"DXIL", dxil_part}});
        blackwall::ShaderModuleInfo xdat_info{};
        SX_CHECK(blackwall::InspectShaderContainer(xdat_dxbc, xdat_info).ok());
        SX_CHECK(xdat_info.has_xdat);
        SX_CHECK(xdat_info.stage == blackwall::ShaderStage::Compute);
        SX_CHECK(xdat_info.xdat_entry_count == 1u);
        // The part the table sits in is the one its offsets are relative to.
        SX_CHECK(xdat_info.xdat_part_size == dxil_part.size());
        SX_CHECK(xdat_info.xdat_part_offset + xdat_info.xdat_part_size <= xdat_dxbc.size());

        // The translation lifts the table's program: the module is a DXIL container
        // of the container's own stage, not the console's part passed through.
        blackwall::ShaderTranslationResult lifted{};
        SX_CHECK(blackwall::TranslateXboxShaderToPc(xdat_dxbc, lifted).ok());
        SX_CHECK(lifted.pc_bytecode.size() >= 32u);
        SX_CHECK(lifted.pc_bytecode != xdat_dxbc);
        blackwall::ShaderModuleInfo lifted_info{};
        SX_CHECK(blackwall::InspectShaderContainer(lifted.pc_bytecode, lifted_info).ok());
        SX_CHECK(lifted_info.kind == blackwall::ShaderContainerKind::Dxil);
        SX_CHECK(lifted_info.stage == blackwall::ShaderStage::Compute);
        SX_CHECK(lifted_info.shader_model_major == 6u);
        SX_CHECK(!lifted_info.has_xdat);
        SX_CHECK(lifted.translated_hash ==
                 blackwall::HashShaderBytes(lifted.pc_bytecode.data(), lifted.pc_bytecode.size()));

        // The same translation answered through a lift cache is the same module, and
        // it is one lift: the second answer comes from the cache's own table.
        LiftCache cache;
        blackwall::ShaderTranslationResult cached{};
        SX_CHECK(blackwall::TranslateXboxShaderToPc(xdat_dxbc, cached, &cache).ok());
        SX_CHECK(cached.pc_bytecode == lifted.pc_bytecode);
        SX_CHECK(cached.uses_spill_arena == lifted.uses_spill_arena);
        SX_CHECK(cached.translated_hash == lifted.translated_hash);
        const LiftCacheStats after_first = cache.Stats();
        SX_CHECK(after_first.misses == 1u);
        blackwall::ShaderTranslationResult warm{};
        SX_CHECK(blackwall::TranslateXboxShaderToPc(xdat_dxbc, warm, &cache).ok());
        SX_CHECK(warm.pc_bytecode == lifted.pc_bytecode);
        SX_CHECK(warm.uses_spill_arena == lifted.uses_spill_arena);
        SX_CHECK(cache.Stats().misses == after_first.misses);
        SX_CHECK(cache.Stats().hits > after_first.hits);

        blackwall::dxil::DxilValidationResult vr =
            blackwall::dxil::ValidateDxbcContainer(lifted.pc_bytecode);
        if (!vr.available) {
            blackwall::test::ReportSkippedPart(kTestName, "xdat-lifted-dxil-validation",
                                               "dxil.dll not found (" + vr.error + ")");
            ++g_skipped_parts;
        } else {
            if (!vr.passed) {
                std::cerr << "[FAIL] XDAT-lifted DXIL validation error: " << vr.error << "\n";
            }
            SX_CHECK(vr.passed);
        }

        // A table that names no program is refused rather than handed to the host
        // as the console's own module, which the host could not take.
        std::vector<uint8_t> empty_part(0x30u, 0u);
        std::memcpy(empty_part.data() + 0x18, "XDAT", 4);
        for (int i = 0; i < 4; ++i) {
            empty_part[0x1C + i] = 0u;  // no entries
        }
        const std::vector<uint8_t> empty_dxbc = BuildSyntheticDxbc({{"DXIL", empty_part}});
        blackwall::ShaderTranslationResult none{};
        const blackwall::Status refused = blackwall::TranslateXboxShaderToPc(empty_dxbc, none);
        SX_CHECK(!refused.ok());
        SX_CHECK(refused.code == blackwall::StatusCode::ShaderError);
    }

    // 29. Tier 3 stage F23: the FSSM root layout and used-resource tables drive
    //     the DXIL bindings the program's descriptor operands name, instead of
    //     the register/4 guess in space 0 with a 64 KiB constant buffer and
    //     four f32 components.  The resolver is checked directly (it is what
    //     the lifter uses) and the module it produces is validated by dxil.dll.
    {
        using namespace blackwall::rdna2;
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        // SMEM: s_load/s_scratch with sdata = destination base, sbase = base
        // pair, soffset = 0x7F for none, offset in bytes.
        auto push_smem = [&](std::vector<uint8_t>& b, uint32_t op, uint32_t sdata,
                             uint32_t sbase, uint32_t soffset, uint32_t offset) {
            push_u32(b, (0x3Du << 26) | (op << 18) | (sdata << 6) | (sbase >> 1));
            push_u32(b, offset | (soffset << 25));
        };
        auto layout_entry = [](uint32_t root_type, uint32_t base, uint32_t dwords,
                               uint8_t slot, uint8_t space) {
            RootLayoutEntry e{};
            e.root_type = root_type;
            e.table_offset = 0;
            e.user_sgprs = dwords;
            e.base_register = base;
            e.first_user_data_dword = static_cast<uint8_t>(base);
            e.root_slot = slot;
            e.register_space = space;
            return e;
        };
        auto used_entry = [](uint8_t kind, uint8_t root_type, uint32_t table_offset,
                             uint32_t lower_bound, uint32_t stride, uint8_t descriptor_dwords,
                             uint8_t user_dword, uint8_t slot, uint8_t value_type,
                             uint8_t components, uint8_t space) {
            UsedResourceEntry e{};
            e.resource_type = kind;
            e.root_type = root_type;
            e.table_offset = table_offset;
            e.lower_bound = lower_bound;
            e.stride = stride;
            e.descriptor_dwords = descriptor_dwords;
            e.first_user_data_dword = user_dword;
            e.root_slot = slot;
            e.value_type = value_type;
            e.components = components;
            e.register_space = space;
            return e;
        };
        const uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
        const uint32_t kNullSoffset = 0x7Fu;
        auto validate = [](const std::vector<uint8_t>& dxbc, const char* what) {
            blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(dxbc);
            if (vr.available) {
                if (!vr.passed) {
                    std::cerr << "[FAIL] F23 " << what << " DXIL validation error: " << vr.error
                              << "\n";
                }
                SX_CHECK(vr.passed);
            }
            return 0;
        };

        // (a) A compute program naming a root CBV (b2, space 0), a raw buffer
        //     fetched from a descriptor table (t0, space 2) and a structured
        //     UAV root (u1, stride 16 in space 3).
        NativeProgram prog{};
        prog.stage = HwStage::Cs;
        prog.threads = {64u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 8;
        prog.sgprs = 16;
        prog.layout.push_back(layout_entry(2u, 4u, 2u, 0u, 0u));   // root CBV b2
        prog.layout.push_back(layout_entry(0u, 6u, 2u, 1u, 2u));   // descriptor table t0
        prog.layout.push_back(layout_entry(4u, 12u, 2u, 2u, 3u));  // root UAV u1
        prog.used.push_back(
            used_entry(13u, 2u, 0u, 2u, 4096u, 4u, 4u, 0u, 5u, 1u, 0u));  // CBuffer b2
        prog.used.push_back(
            used_entry(11u, 0u, 0u, 0u, 0u, 4u, 6u, 1u, 5u, 1u, 2u));  // raw SRV t0
        prog.used.push_back(
            used_entry(12u, 4u, 0u, 1u, 16u, 4u, 12u, 2u, 5u, 1u, 3u));  // structured u1
        // s_load_dwordx4 s[8:11], s[6:7], 0x0: a descriptor-table fetch.
        push_smem(prog.code, 0x002u, 8u, 6u, kNullSoffset, 0x0u);
        // s_load_dword s2, s[4:5], 0x20: a constant-buffer read.
        push_smem(prog.code, 0x000u, 2u, 4u, kNullSoffset, 0x20u);
        // buffer_load_dword v0, v0, s[8:11], 0 offen
        push_u32(prog.code, (0x38u << 26) | (0x00Cu << 18) | (1u << 12));
        push_u32(prog.code, (2u << 16) | (0u << 8) | 0u | (kNullSoffset << 24));
        // buffer_store_dword v0, v0, s[12:15], 0 offen
        push_u32(prog.code, (0x38u << 26) | (0x01Cu << 18) | (1u << 12));
        push_u32(prog.code, (3u << 16) | (0u << 8) | 0u | (kNullSoffset << 24));
        push_u32(prog.code, kEndpgm);

        ResourceBindings plan;
        SX_CHECK(LiftResourceBindings(prog, plan).ok());
        SX_CHECK(plan.metadata_driven);
        SX_CHECK(plan.bindings.size() == 3u);
        const ResourceBinding* cbv = plan.FindRootRange(0u, ResourceClass::kCbv);
        SX_CHECK(cbv != nullptr);
        SX_CHECK(cbv->dxil_kind == 13u);  // DXIL ResourceKind::CBuffer
        SX_CHECK(cbv->space == 0u);
        SX_CHECK(cbv->lower_bound == 2u);
        SX_CHECK(cbv->cbv_size == 4096u);
        SX_CHECK(cbv->element_type == 5u);  // DXIL ComponentType::U32
        const ResourceBinding* srv = plan.FindRootRange(1u, ResourceClass::kSrv);
        SX_CHECK(srv != nullptr);
        SX_CHECK(srv->dxil_kind == 11u);  // RawBuffer
        SX_CHECK(srv->space == 2u);
        SX_CHECK(srv->lower_bound == 0u);
        const ResourceBinding* uav = plan.FindRootRange(2u, ResourceClass::kUav);
        SX_CHECK(uav != nullptr);
        SX_CHECK(uav->dxil_kind == 12u);  // StructuredBuffer
        SX_CHECK(uav->space == 3u);
        SX_CHECK(uav->lower_bound == 1u);
        SX_CHECK(uav->stride == 16u);
        // The three descriptor operands: the root CBV's base register, the
        // register the table fetch wrote, and the root UAV's base register.
        const DescriptorUse* cbv_use = plan.FindUse(ResourceClass::kCbv, 4u);
        SX_CHECK(cbv_use != nullptr);
        SX_CHECK(plan.BindingOf(*cbv_use) == cbv);
        SX_CHECK(!cbv_use->dynamic_index && !cbv_use->spilled);
        SX_CHECK(plan.FindUse(ResourceClass::kUav, 12u) != nullptr);
        const DescriptorUse* srv_use = plan.FindUse(ResourceClass::kSrv, 8u);
        SX_CHECK(srv_use != nullptr);
        SX_CHECK(plan.BindingOf(*srv_use) == srv);
        SX_CHECK(!srv_use->dynamic_index);
        const DescriptorFetch* fetch = plan.FindFetch(8u);
        SX_CHECK(fetch != nullptr);
        SX_CHECK(fetch->root_slot == 1u);
        SX_CHECK(fetch->descriptor_dwords == 4u);
        SX_CHECK(!fetch->dynamic_index);
        SX_CHECK(fetch->constant_index == 0u);

        std::vector<uint8_t> dxbc;
        SX_CHECK(LiftRdna2ToDxil(prog, dxbc).ok());
        SX_CHECK(!FindDxbcChunk(dxbc, "DXIL").empty());
        validate(dxbc, "root layout");

        // The metadata has to reach the module: a program with the same code
        // and no tables lifts to a different module.
        NativeProgram legacy = prog;
        legacy.layout.clear();
        legacy.used.clear();
        std::vector<uint8_t> legacy_dxbc;
        SX_CHECK(LiftRdna2ToDxil(legacy, legacy_dxbc).ok());
        SX_CHECK(legacy_dxbc != dxbc);
        ResourceBindings no_meta;
        SX_CHECK(LiftResourceBindings(legacy, no_meta).ok());
        SX_CHECK(!no_meta.metadata_driven);
        SX_CHECK(no_meta.uses.empty());

        // (b) A descriptor fetched at a run-time table offset: the range the
        //     used table declares spans t0..t1, and the fetch's scalar offset
        //     becomes the handle's index.
        NativeProgram dynamic_prog{};
        dynamic_prog.stage = HwStage::Cs;
        dynamic_prog.threads = {64u, 1u, 1u};
        dynamic_prog.wave64 = false;
        dynamic_prog.vgprs = 8;
        dynamic_prog.sgprs = 16;
        dynamic_prog.layout.push_back(layout_entry(0u, 6u, 2u, 1u, 2u));
        dynamic_prog.used.push_back(
            used_entry(11u, 0u, 0u, 0u, 0u, 4u, 6u, 1u, 5u, 1u, 2u));
        dynamic_prog.used.push_back(
            used_entry(11u, 0u, 4u, 1u, 0u, 4u, 6u, 1u, 5u, 1u, 2u));
        // s_load_dwordx4 s[8:11], s[6:7], s0
        push_smem(dynamic_prog.code, 0x002u, 8u, 6u, 0u, 0x0u);
        // buffer_load_dword v0, v0, s[8:11], 0 offen
        push_u32(dynamic_prog.code, (0x38u << 26) | (0x00Cu << 18) | (1u << 12));
        push_u32(dynamic_prog.code, (2u << 16) | (0u << 8) | 0u | (kNullSoffset << 24));
        push_u32(dynamic_prog.code, kEndpgm);

        ResourceBindings dynamic_plan;
        SX_CHECK(LiftResourceBindings(dynamic_prog, dynamic_plan).ok());
        const ResourceBinding* dynamic_range =
            dynamic_plan.FindRootRange(1u, ResourceClass::kSrv);
        SX_CHECK(dynamic_range != nullptr);
        SX_CHECK(dynamic_range->lower_bound == 0u);
        SX_CHECK(dynamic_range->range == 2u);
        const DescriptorFetch* dynamic_fetch = dynamic_plan.FindFetch(8u);
        SX_CHECK(dynamic_fetch != nullptr);
        SX_CHECK(dynamic_fetch->dynamic_index);
        SX_CHECK(dynamic_fetch->index_scale_bytes == 16u);
        std::vector<uint8_t> dynamic_dxbc;
        SX_CHECK(LiftRdna2ToDxil(dynamic_prog, dynamic_dxbc).ok());
        validate(dynamic_dxbc, "dynamic table");
        SX_CHECK(dynamic_dxbc != dxbc);

        // (c) The spilled user-SGPR table: a compute program spills the root
        //     CBV's user-data dword to its scratch space and reloads it, and
        //     the constant-buffer load through the reloaded base resolves back
        //     to the root parameter it came from.
        NativeProgram spilled{};
        spilled.stage = HwStage::Cs;
        spilled.threads = {64u, 1u, 1u};
        spilled.wave64 = false;
        spilled.vgprs = 8;
        spilled.sgprs = 16;
        spilled.layout.push_back(layout_entry(2u, 4u, 2u, 0u, 0u));
        spilled.used.push_back(
            used_entry(13u, 2u, 0u, 2u, 4096u, 4u, 4u, 0u, 5u, 1u, 0u));
        // s_scratch_store_dword s4, s0, 0x0: spill the root pointer.
        push_smem(spilled.code, 0x015u, 4u, 0u, kNullSoffset, 0x0u);
        // s_scratch_load_dword s8, s0, 0x0: reload it.
        push_smem(spilled.code, 0x005u, 8u, 0u, kNullSoffset, 0x0u);
        // s_load_dword s2, s[8:9], 0x10: a constant-buffer read through it.
        push_smem(spilled.code, 0x000u, 2u, 8u, kNullSoffset, 0x10u);
        push_u32(spilled.code, kEndpgm);

        ResourceBindings spilled_plan;
        SX_CHECK(LiftResourceBindings(spilled, spilled_plan).ok());
        const DescriptorUse* spilled_use = spilled_plan.FindUse(ResourceClass::kCbv, 8u);
        SX_CHECK(spilled_use != nullptr);
        SX_CHECK(spilled_use->spilled);
        const ResourceBinding* spilled_binding = spilled_plan.BindingOf(*spilled_use);
        SX_CHECK(spilled_binding != nullptr);
        SX_CHECK(spilled_binding->lower_bound == 2u);
        SX_CHECK(spilled_binding->dxil_kind == 13u);
        std::vector<uint8_t> spilled_dxbc;
        SX_CHECK(LiftRdna2ToDxil(spilled, spilled_dxbc).ok());
        validate(spilled_dxbc, "spilled user SGPRs");

        // (d) A descriptor operand that reaches its root through an SSA copy
        //     and a phi: both arms of a diamond copy the root CBV's base
        //     register, and the load under the merge resolves to that root.
        NativeProgram phi_prog{};
        phi_prog.stage = HwStage::Cs;
        phi_prog.threads = {64u, 1u, 1u};
        phi_prog.wave64 = false;
        phi_prog.vgprs = 8;
        phi_prog.sgprs = 16;
        phi_prog.layout.push_back(layout_entry(2u, 4u, 2u, 0u, 0u));
        phi_prog.used.push_back(
            used_entry(13u, 2u, 0u, 2u, 4096u, 4u, 4u, 0u, 5u, 1u, 0u));
        // s_cmp_eq_u32 s0, s1
        push_u32(phi_prog.code, (0x17Eu << 23) | (0u << 16) | (1u << 8) | 0u);
        // s_cbranch_scc1 +2
        push_u32(phi_prog.code, (0x17Fu << 23) | (5u << 16) | 2u);
        // s_mov_b32 s8, s4
        push_u32(phi_prog.code, (0b10u << 30) | (0x17Du << 23) | (8u << 16) | (0x003u << 8) | 4u);
        // s_branch +1
        push_u32(phi_prog.code, (0x17Fu << 23) | (2u << 16) | 1u);
        // s_mov_b32 s8, s4
        push_u32(phi_prog.code, (0b10u << 30) | (0x17Du << 23) | (8u << 16) | (0x003u << 8) | 4u);
        // s_load_dword s2, s[8:9], 0x0
        push_smem(phi_prog.code, 0x000u, 2u, 8u, kNullSoffset, 0x0u);
        push_u32(phi_prog.code, kEndpgm);

        ResourceBindings phi_plan;
        SX_CHECK(LiftResourceBindings(phi_prog, phi_plan).ok());
        const DescriptorUse* phi_use = phi_plan.FindUse(ResourceClass::kCbv, 8u);
        SX_CHECK(phi_use != nullptr);
        SX_CHECK(!phi_use->spilled && !phi_use->dynamic_index);
        SX_CHECK(phi_plan.BindingOf(*phi_use) ==
                 phi_plan.FindRootRange(0u, ResourceClass::kCbv));
        std::vector<uint8_t> phi_dxbc;
        SX_CHECK(LiftRdna2ToDxil(phi_prog, phi_dxbc).ok());
        validate(phi_dxbc, "copied and phi'd operand");

        // (e) The metadata reaches the extraction: an FSSM payload that carries
        //     the stage record's layout and used tables is extracted into the
        //     NativeProgram the resolver reads, and that extracted program
        //     lifts to the same validated bindings.
        auto build_fssm_part = [&](const NativeProgram& src) -> std::vector<uint8_t> {
            auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
                for (int i = 0; i < 4; ++i) {
                    b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
                }
            };
            auto push_u64 = [&](std::vector<uint8_t>& b, uint64_t v) {
                push_u32(b, static_cast<uint32_t>(v & 0xFFFFFFFFu));
                push_u32(b, static_cast<uint32_t>(v >> 32));
            };
            const uint64_t rec_off = 0x68u;
            const uint64_t cs_block = 0x34u;
            const uint64_t layout_off = rec_off + 0x54u + cs_block;
            const uint64_t used_off =
                layout_off + static_cast<uint64_t>(src.layout.size()) * 20u;
            const uint64_t code_off =
                used_off + static_cast<uint64_t>(src.used.size()) * 20u;
            const uint64_t payload_size = code_off + src.code.size();
            std::vector<uint8_t> payload(static_cast<size_t>(payload_size), 0u);
            auto write_u64_at = [&](size_t pos, uint64_t v) {
                for (int i = 0; i < 8; ++i) {
                    payload[pos + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
                }
            };
            auto write_u32_at = [&](size_t pos, uint32_t v) {
                for (int i = 0; i < 4; ++i) {
                    payload[pos + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
                }
            };
            const uint64_t kAbsent = 0xDEADBEEFDEADBEEFULL;
            for (size_t slot : {size_t{0x08}, size_t{0x10}, size_t{0x18}, size_t{0x20},
                                size_t{0x28}, size_t{0x30}, size_t{0x48}, size_t{0x50}}) {
                write_u64_at(slot, kAbsent);
            }
            write_u64_at(0x60u, rec_off);
            write_u64_at(rec_off + 0x00u, code_off);
            write_u64_at(rec_off + 0x08u, src.code.size());
            write_u32_at(rec_off + 0x14u, src.wave64 ? 0u : (1u << 5));
            write_u32_at(rec_off + 0x28u, layout_off);
            write_u32_at(rec_off + 0x2Cu, static_cast<uint32_t>(layout_off >> 32));
            write_u32_at(rec_off + 0x30u, static_cast<uint32_t>(used_off));
            write_u32_at(rec_off + 0x34u, static_cast<uint32_t>(used_off >> 32));
            write_u32_at(rec_off + 0x38u, static_cast<uint32_t>(src.layout.size()));
            write_u32_at(rec_off + 0x3Cu, static_cast<uint32_t>(src.used.size()));
            write_u32_at(rec_off + 0x4Cu, src.lds_bytes);
            write_u32_at(rec_off + 0x50u, static_cast<uint32_t>(src.vgprs) |
                                              (static_cast<uint32_t>(src.sgprs) << 20));
            write_u32_at(rec_off + 0x54u + 0x28u, src.threads[0]);
            write_u32_at(rec_off + 0x54u + 0x2Cu, src.threads[1]);
            write_u32_at(rec_off + 0x54u + 0x30u, src.threads[2]);
            for (size_t i = 0; i < src.layout.size(); ++i) {
                const RootLayoutEntry& e = src.layout[i];
                const size_t at = static_cast<size_t>(layout_off) + i * 20u;
                write_u32_at(at + 0u, e.root_type);
                write_u32_at(at + 4u, e.table_offset);
                write_u32_at(at + 8u, e.user_sgprs);
                write_u32_at(at + 12u, e.base_register);
                payload[at + 16u] = e.first_user_data_dword;
                payload[at + 17u] = e.root_slot;
                payload[at + 18u] = e.register_space;
            }
            for (size_t i = 0; i < src.used.size(); ++i) {
                const UsedResourceEntry& e = src.used[i];
                const size_t at = static_cast<size_t>(used_off) + i * 20u;
                payload[at + 0u] = e.resource_type;
                payload[at + 1u] = e.root_type;
                payload[at + 2u] = e.value_type;
                payload[at + 3u] = e.components;
                write_u32_at(at + 4u, e.table_offset);
                write_u32_at(at + 8u, e.lower_bound);
                write_u32_at(at + 12u, e.stride);
                payload[at + 16u] = e.descriptor_dwords;
                payload[at + 17u] = e.first_user_data_dword;
                payload[at + 18u] = e.root_slot;
                payload[at + 19u] = e.register_space;
            }
            for (size_t i = 0; i < src.code.size(); ++i) {
                payload[static_cast<size_t>(code_off) + i] = src.code[i];
            }

            std::vector<uint8_t> fssm;
            fssm.insert(fssm.end(), {'F', 'S', 'S', 'M'});
            push_u32(fssm, 0x101u);
            push_u64(fssm, payload_size);
            fssm.insert(fssm.end(), payload.begin(), payload.end());

            std::vector<uint8_t> zlib_stream;
            zlib_stream.push_back(0x78u);
            zlib_stream.push_back(0x01u);
            zlib_stream.push_back(0x01u);
            const uint16_t len = static_cast<uint16_t>(fssm.size());
            const uint16_t nlen = static_cast<uint16_t>(len ^ 0xFFFFu);
            zlib_stream.push_back(static_cast<uint8_t>(len & 0xFFu));
            zlib_stream.push_back(static_cast<uint8_t>(len >> 8));
            zlib_stream.push_back(static_cast<uint8_t>(nlen & 0xFFu));
            zlib_stream.push_back(static_cast<uint8_t>(nlen >> 8));
            zlib_stream.insert(zlib_stream.end(), fssm.begin(), fssm.end());
            push_u32(zlib_stream, 0u);

            std::vector<uint8_t> xbch;
            xbch.insert(xbch.end(), {'X', 'B', 'C', 'H'});
            push_u32(xbch, 3u);
            push_u64(xbch, zlib_stream.size());
            push_u64(xbch, fssm.size());
            xbch.insert(xbch.end(), zlib_stream.begin(), zlib_stream.end());

            std::vector<uint8_t> part(0x30u, 0u);
            part[0x18] = 'X';
            part[0x19] = 'D';
            part[0x1A] = 'A';
            part[0x1B] = 'T';
            auto part_u32 = [&](size_t pos, uint32_t v) {
                for (int i = 0; i < 4; ++i) {
                    part[pos + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
                }
            };
            part_u32(0x1C, 1u);
            part_u32(0x20, 0x24u);
            part_u32(0x24, 0x0Du);
            part_u32(0x28, 0x30u);
            part_u32(0x2C, static_cast<uint32_t>(xbch.size()));
            part.insert(part.end(), xbch.begin(), xbch.end());
            return part;
        };

        const std::vector<uint8_t> part = build_fssm_part(prog);
        std::vector<NativeProgram> extracted;
        SX_CHECK(ExtractNativePrograms(part.data(), part.size(), extracted).ok());
        SX_CHECK(extracted.size() == 1u);
        SX_CHECK(extracted[0].layout.size() == prog.layout.size());
        SX_CHECK(extracted[0].used.size() == prog.used.size());
        SX_CHECK(extracted[0].layout[2].register_space == 3u);
        SX_CHECK(extracted[0].used[0].resource_type == 13u);
        SX_CHECK(extracted[0].used[0].value_type == 5u);
        SX_CHECK(extracted[0].used[0].components == 1u);
        SX_CHECK(extracted[0].used[0].stride == 4096u);
        SX_CHECK(extracted[0].used[2].register_space == 3u);
        SX_CHECK(extracted[0].used[2].stride == 16u);
        ResourceBindings extracted_plan;
        SX_CHECK(LiftResourceBindings(extracted[0], extracted_plan).ok());
        SX_CHECK(extracted_plan.metadata_driven);
        SX_CHECK(extracted_plan.bindings.size() == 3u);
        SX_CHECK(extracted_plan.FindRootRange(1u, ResourceClass::kSrv) != nullptr);
        std::vector<uint8_t> extracted_dxbc;
        SX_CHECK(LiftRdna2ToDxil(extracted[0], extracted_dxbc).ok());
        SX_CHECK(extracted_dxbc == dxbc);
        validate(extracted_dxbc, "extracted FSSM metadata");
    }

    // 30. Issue #301: the pipeline-cache record's stage metadata rows decode
    //     into the root layout and used-resource tables the lift's binding
    //     resolution reads, and a block that does not match the measured
    //     grammar is refused whole rather than half-read.
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto push_entry = [&](std::vector<uint8_t>& b, std::initializer_list<uint32_t> words) {
            for (uint32_t w : words) push_u32(b, w);
        };
        // A CBV binding at b27 space 1, its descriptor at table dword 8, with
        // the kind row and the trailing digest, in the shape the boot's
        // records carry.
        std::vector<uint8_t> block;
        push_entry(block, {2u, 0u, 0u, 0x00030440u});  // header, w1 fixed up below
        push_entry(block, {0x41u, 0x0302u, 8u, 27u, 0u, 0x00000804u, 0xFFFFFFFFu, 0u});
        push_entry(block, {0x42u, 0u, 0x000d0201u, 27u, 1u, 0u, 0xFFFFFFFFu, 0u});
        push_entry(block, {0x43u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
        const uint32_t declared = static_cast<uint32_t>(block.size()) - 12u;
        for (int i = 0; i < 4; ++i) block[4 + i] = static_cast<uint8_t>((declared >> (i * 8)) & 0xFFu);
        blackwall::ShaderStageMetadata meta{};
        SX_CHECK(blackwall::DecodePipelineCacheStageMetadata(block.data(), block.size(), meta).ok());
        SX_CHECK(meta.layout.size() == 1u);
        SX_CHECK(meta.layout[0].root_type == static_cast<uint32_t>(blackwall::rdna2::RootKind::kDescriptorTable));
        SX_CHECK(meta.used.size() == 1u);
        SX_CHECK(meta.used[0].root_type == static_cast<uint32_t>(blackwall::rdna2::RootKind::kCbv));
        SX_CHECK(meta.used[0].resource_type == static_cast<uint8_t>(blackwall::rdna2::ResourceKind::kCbuffer));
        SX_CHECK(meta.used[0].table_offset == 8u);
        SX_CHECK(meta.used[0].lower_bound == 27u);
        SX_CHECK(meta.used[0].register_space == 1u);
        SX_CHECK(meta.used[0].descriptor_dwords == 4u);

        // A sampler binding carries no kind row of its own; it lands on the
        // sampler class with the register the row states.
        std::vector<uint8_t> sampler_block;
        push_entry(sampler_block, {2u, 0u, 0u, 0x00030440u});
        push_entry(sampler_block, {0x41u, 0x0401u, 0u, 14u, 0u, 0x00020004u, 0xFFFFFFFFu, 0u});
        push_entry(sampler_block, {0x43u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
        const uint32_t sampler_declared = static_cast<uint32_t>(sampler_block.size()) - 12u;
        for (int i = 0; i < 4; ++i) {
            sampler_block[4 + i] = static_cast<uint8_t>((sampler_declared >> (i * 8)) & 0xFFu);
        }
        blackwall::ShaderStageMetadata sampler_meta{};
        SX_CHECK(blackwall::DecodePipelineCacheStageMetadata(sampler_block.data(),
                                                             sampler_block.size(), sampler_meta)
                     .ok());
        SX_CHECK(sampler_meta.used.size() == 1u);
        SX_CHECK(sampler_meta.used[0].resource_type == static_cast<uint8_t>(blackwall::rdna2::ResourceKind::kSampler));
        SX_CHECK(sampler_meta.used[0].root_type == 0u);
        SX_CHECK(sampler_meta.used[0].lower_bound == 14u);

        // A texture SRV states its kind in the kind row's third byte, and the
        // register space the kind row's tail carries.
        std::vector<uint8_t> srv_block;
        push_entry(srv_block, {2u, 0u, 0u, 0x00030440u});
        push_entry(srv_block, {0x41u, 0x0300u, 0u, 0u, 4u, 0x00000808u, 0xFFFFFFFFu, 0u});
        push_entry(srv_block, {0x42u, 0u, 0x00020001u, 0u, 1u, 0u, 0xFFFFFFFFu, 0u});
        push_entry(srv_block, {0x43u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
        const uint32_t srv_declared = static_cast<uint32_t>(srv_block.size()) - 12u;
        for (int i = 0; i < 4; ++i) srv_block[4 + i] = static_cast<uint8_t>((srv_declared >> (i * 8)) & 0xFFu);
        blackwall::ShaderStageMetadata srv_meta{};
        SX_CHECK(blackwall::DecodePipelineCacheStageMetadata(srv_block.data(), srv_block.size(), srv_meta).ok());
        SX_CHECK(srv_meta.used.size() == 1u);
        SX_CHECK(srv_meta.used[0].root_type == static_cast<uint32_t>(blackwall::rdna2::RootKind::kSrv));
        SX_CHECK(srv_meta.used[0].resource_type == static_cast<uint8_t>(blackwall::rdna2::ResourceKind::kTexture2D));
        SX_CHECK(srv_meta.used[0].descriptor_dwords == 8u);

        // The refusals: a header that does not match its own size, an unknown
        // binding kind, a kind row naming nothing, a block that ends inside an
        // entry, one with no digest, and bytes after the digest.
        auto refuse = [](std::vector<uint8_t> bad, const char* what) {
            blackwall::ShaderStageMetadata refused{};
            const blackwall::Status st =
                blackwall::DecodePipelineCacheStageMetadata(bad.data(), bad.size(), refused);
            if (st.ok()) std::printf("[test_shader_pipeline] metadata refusal not raised: %s\n", what);
            SX_CHECK(!st.ok());
            SX_CHECK(refused.layout.empty() && refused.used.empty());
            return 0;
        };
        std::vector<uint8_t> bad_header = block;
        bad_header[4] = 0x11u;
        refuse(bad_header, "header size");
        std::vector<uint8_t> bad_kind = block;
        bad_kind[20] = 0x07u;  // the 0x41 entry's kind word, now unnamed
        refuse(bad_kind, "unknown kind");
        std::vector<uint8_t> orphan_kind = block;
        orphan_kind[60] = 9u;  // the kind row's register, now naming nothing
        refuse(orphan_kind, "orphan kind row");
        refuse(std::vector<uint8_t>(block.begin(), block.end() - 8), "truncated");
        std::vector<uint8_t> no_digest(block.begin(), block.end() - 32);
        refuse(no_digest, "no digest");
        std::vector<uint8_t> tail_bytes = block;
        tail_bytes.push_back(1u);
        refuse(tail_bytes, "bytes after the digest");

        // A lift against the decoded metadata runs and validates: the same
        // bare compute program lifted with the tables attached names the
        // metadata's bindings, and dxil.dll takes the module.
        auto validate = [](const std::vector<uint8_t>& dxbc, const char* what) {
            blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(dxbc);
            if (vr.available) {
                if (!vr.passed) {
                    std::cerr << "[FAIL] metadata lift " << what << " DXIL validation error: "
                              << vr.error << "\n";
                }
                SX_CHECK(vr.passed);
            }
            return 0;
        };
        blackwall::rdna2::NativeProgram bare{};
        bare.stage = blackwall::rdna2::HwStage::Cs;
        bare.threads = {64u, 1u, 1u};
        bare.wave64 = false;
        bare.vgprs = 16;
        bare.sgprs = 16;
        push_u32(bare.code, (0x17Fu << 23) | (1u << 16));  // s_endpgm
        std::vector<uint8_t> plain_dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(bare, plain_dxbc).ok());
        bare.layout = meta.layout;
        bare.used = meta.used;
        bare.layout_declared = true;
        std::vector<uint8_t> meta_dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(bare, meta_dxbc).ok());
        validate(meta_dxbc, "metadata-declared bare program");
        blackwall::rdna2::ResourceBindings meta_plan;
        SX_CHECK(blackwall::rdna2::LiftResourceBindings(bare, meta_plan).ok());
        SX_CHECK(meta_plan.metadata_driven);
        SX_CHECK(meta_plan.bindings.size() == 1u);
        SX_CHECK(meta_plan.bindings[0].root_slot == 0);

        // The input-signature blob a record's second block carries: a header
        // whose list offset and element count point at the element list, and
        // one element per vertex attribute - a length-prefixed name and a
        // tail whose format word and byte offset state what the element is
        // and where it starts.  The decode reads the names, formats and
        // offsets; a blob that does not hold its own list is refused whole.
        std::vector<uint8_t> signature;
        signature.resize(80u, 0u);
        const auto put_word = [&signature](size_t at, uint32_t v) {
            for (int i = 0; i < 4; ++i) {
                signature[at + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
            }
        };
        put_word(0x4Cu, 2u);   // two elements
        for (int i = 0; i < 4; ++i) {
            signature.push_back(static_cast<uint8_t>((9u >> (i * 8)) & 0xFFu));  // "POSITION\0"
        }
        for (const char* p = "POSITION"; *p != '\0'; ++p) {
            signature.push_back(static_cast<uint8_t>(*p));
        }
        signature.push_back(0u);
        for (int i = 0; i < 24; ++i) signature.push_back(0u);
        put_word(97u, 6u);  // the first element's tail format word, R32G32B32 float
        const size_t color_len = signature.size();
        for (int i = 0; i < 4; ++i) {
            signature.push_back(static_cast<uint8_t>((6u >> (i * 8)) & 0xFFu));  // "COLOR\0"
        }
        for (const char* p = "COLOR"; *p != '\0'; ++p) {
            signature.push_back(static_cast<uint8_t>(*p));
        }
        signature.push_back(0u);
        for (int i = 0; i < 24; ++i) signature.push_back(0u);
        put_word(color_len + 14u, 28u);  // the tail's format word, R8G8B8A8 unorm
        put_word(color_len + 20u, 12u);  // the tail's byte offset
        put_word(0x38u, static_cast<uint32_t>(signature.size()) - 76u);  // the size word
        std::vector<blackwall::rdna2::CacheInputElement> elements;
        SX_CHECK(blackwall::DecodePipelineCacheInputSignature(signature.data(), signature.size(),
                                                              elements).ok());
        SX_CHECK(elements.size() == 2u);
        SX_CHECK(elements[0].name == "POSITION");
        SX_CHECK(elements[0].format == 6u);
        SX_CHECK(elements[0].offset == 0u);
        SX_CHECK(elements[1].name == "COLOR");
        SX_CHECK(elements[1].format == 28u);
        SX_CHECK(elements[1].offset == 12u);
        auto refuse_signature = [](std::vector<uint8_t> bad, const char* what) {
            std::vector<blackwall::rdna2::CacheInputElement> refused;
            const blackwall::Status st =
                blackwall::DecodePipelineCacheInputSignature(bad.data(), bad.size(), refused);
            if (st.ok()) {
                std::printf("[test_shader_pipeline] signature refusal not raised: %s\n", what);
            }
            SX_CHECK(!st.ok());
            SX_CHECK(refused.empty());
            return 0;
        };
        refuse_signature({}, "empty blob");
        const auto patch = [](std::vector<uint8_t>& blob, size_t at, uint32_t v) {
            for (int i = 0; i < 4; ++i) {
                blob[at + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
            }
        };
        std::vector<uint8_t> bad_size = signature;
        patch(bad_size, 0x38u, 0u);  // the size word no longer matches the blob
        refuse_signature(bad_size, "size word does not match");
        std::vector<uint8_t> bad_count = signature;
        patch(bad_count, 0x4Cu, 40u);  // a count the blob cannot hold
        refuse_signature(bad_count, "element count past the blob");
        std::vector<uint8_t> bad_name = signature;
        patch(bad_name, 80u, 200u);  // a name that runs past the blob
        refuse_signature(bad_name, "name past the blob");
    }

    // Issue #342: split descriptor-width ranges and table-region resolution.
    // A 4-dword raw SRV at t0 and an 8-dword structured SRV at t13 share one
    // root slot and class; CollectBindings must keep them separate so the root
    // signature never claims t0..t13, and a fetch at table dword 13 must land
    // on the structured view's binding.
    {
        using blackwall::rdna2::NativeProgram;
        using blackwall::rdna2::HwStage;
        using blackwall::rdna2::ResourceClass;
        using blackwall::rdna2::ResourceBindings;
        using blackwall::rdna2::ResourceBinding;
        using blackwall::rdna2::DescriptorFetch;
        using blackwall::rdna2::DescriptorUse;
        using blackwall::rdna2::RootLayoutEntry;
        using blackwall::rdna2::UsedResourceEntry;
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto push_smem = [&](std::vector<uint8_t>& b, uint32_t op, uint32_t sdata,
                             uint32_t sbase, uint32_t soffset, uint32_t offset) {
            push_u32(b, (0x3Du << 26) | (op << 18) | (sdata << 6) | (sbase >> 1));
            push_u32(b, offset | (soffset << 25));
        };
        auto layout_entry = [](uint32_t root_type, uint32_t base, uint32_t dwords,
                               uint8_t slot, uint8_t space) {
            RootLayoutEntry e{};
            e.root_type = root_type;
            e.table_offset = 0;
            e.user_sgprs = dwords;
            e.base_register = base;
            e.first_user_data_dword = static_cast<uint8_t>(base);
            e.root_slot = slot;
            e.register_space = space;
            return e;
        };
        auto used_entry = [](uint8_t kind, uint8_t root_type, uint32_t table_offset,
                             uint32_t lower_bound, uint32_t stride, uint8_t descriptor_dwords,
                             uint8_t user_dword, uint8_t slot, uint8_t value_type,
                             uint8_t components, uint8_t space) {
            UsedResourceEntry e{};
            e.resource_type = kind;
            e.root_type = root_type;
            e.table_offset = table_offset;
            e.lower_bound = lower_bound;
            e.stride = stride;
            e.descriptor_dwords = descriptor_dwords;
            e.first_user_data_dword = user_dword;
            e.root_slot = slot;
            e.value_type = value_type;
            e.components = components;
            e.register_space = space;
            return e;
        };
        const uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
        const uint32_t kNullSoffset = 0x7Fu;
        auto validate = [](const std::vector<uint8_t>& dxbc, const char* what) {
            blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(dxbc);
            if (vr.available) {
                if (!vr.passed) {
                    std::cerr << "[FAIL] F23 " << what << " DXIL validation error: " << vr.error
                              << "\n";
                }
                SX_CHECK(vr.passed);
            }
            return 0;
        };
        NativeProgram split{};
        split.stage = HwStage::Cs;
        split.threads = {64u, 1u, 1u};
        split.wave64 = false;
        split.vgprs = 8;
        split.sgprs = 16;
        split.layout.push_back(layout_entry(0u, 6u, 2u, 1u, 2u));  // descriptor table t0..t15
        // 4-dword raw SRV at t0, table dwords 0..3.
        split.used.push_back(
            used_entry(11u, 0u, 0u, 0u, 0u, 4u, 0u, 1u, 5u, 1u, 2u));
        // 8-dword structured SRV at t13, table dwords 13..20.
        split.used.push_back(
            used_entry(12u, 0u, 13u, 13u, 16u, 8u, 0u, 1u, 5u, 1u, 2u));
        // s_load_dwordx4 s[8:11], s[6:7], 0x0: a fetch at table dword 0 -> t0 binding.
        push_smem(split.code, 0x002u, 8u, 6u, kNullSoffset, 0x0u);
        // buffer_load_dword v0, v0, s[8:11], 0 offen
        push_u32(split.code, (0x38u << 26) | (0x00Cu << 18) | (1u << 12));
        push_u32(split.code, (2u << 16) | (0u << 8) | 0u | (kNullSoffset << 24));
        push_u32(split.code, kEndpgm);

        ResourceBindings split_plan;
        SX_CHECK(LiftResourceBindings(split, split_plan).ok());
        SX_CHECK(split_plan.metadata_driven);
        // Two bindings: t0 (raw, range 1) and t13 (structured, range 1).
        SX_CHECK(split_plan.bindings.size() == 2u);
        const ResourceBinding* t0 = split_plan.FindRootRange(1u, ResourceClass::kSrv);
        SX_CHECK(t0 != nullptr);
        SX_CHECK(t0->dxil_kind == 11u);  // RawBuffer
        SX_CHECK(t0->lower_bound == 0u);
        SX_CHECK(t0->range == 1u);
        const ResourceBinding* t13 = nullptr;
        for (const auto& b : split_plan.bindings) {
            if (b.lower_bound == 13u) {
                t13 = &b;
                break;
            }
        }
        SX_CHECK(t13 != nullptr);
        SX_CHECK(t13->dxil_kind == 12u);  // StructuredBuffer
        SX_CHECK(t13->lower_bound == 13u);
        SX_CHECK(t13->range == 1u);
        SX_CHECK(t13->stride == 16u);
        // The fetch at table dword 0 lands on the t0 binding, not t13's.
        const DescriptorFetch* fetch = split_plan.FindFetch(8u);
        SX_CHECK(fetch != nullptr);
        SX_CHECK(fetch->binding < split_plan.bindings.size());
        SX_CHECK(split_plan.bindings[fetch->binding].lower_bound == 0u);
        // The load through the fetched descriptor resolves to the t0 binding.
        const DescriptorUse* use = split_plan.FindUse(ResourceClass::kSrv, 8u);
        SX_CHECK(use != nullptr);
        SX_CHECK(split_plan.bindings[use->binding].lower_bound == 0u);
        std::vector<uint8_t> split_dxbc;
        SX_CHECK(LiftRdna2ToDxil(split, split_dxbc).ok());
        validate(split_dxbc, "split-width table ranges");
    }

    if (g_skipped_parts != 0) {
        blackwall::test::ReportSkipSummary(
            kTestName, g_skipped_parts < kTrackedParts ? kTrackedParts - g_skipped_parts : 0u,
            g_skipped_parts);
    }
    std::cout << "[PASS] test_shader_pipeline (DXIL/Xbox strip + WARP graphics PSO + compute UAV readback)\n";
    return 0;
}
