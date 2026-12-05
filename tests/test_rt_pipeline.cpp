// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sx_check.h"
#include <array>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <vector>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/rt_bvh.h"

int main() {
    auto scene = blackwall::BuildDefaultRtTestScene();
    SX_REQUIRE(scene.size() == 12);

    blackwall::BvhAccelerationStructure bvh;
    auto st = bvh.Build(scene);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(bvh.TriangleCount() == 12);
    SX_REQUIRE(bvh.NodeCount() > 1);

    blackwall::RtDispatchParams params{};
    params.width = 160;
    params.height = 120;
    params.max_bounces = 2;

    blackwall::FrameBufferRgba8 frame1;
    blackwall::RtStats stats1{};
    st = bvh.RenderScene(params, frame1, &stats1);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(stats1.primary_rays == 160u * 120u);
    SX_REQUIRE(stats1.shadow_rays > 0);
    SX_REQUIRE(stats1.reflection_rays > 0);
    SX_REQUIRE(stats1.aabb_tests > 0);
    SX_REQUIRE(stats1.triangle_tests > 0);

    // Determinism check: second RT dispatch must produce identical pixel hash.
    blackwall::FrameBufferRgba8 frame2;
    st = bvh.RenderScene(params, frame2, nullptr);
    SX_REQUIRE(st.ok());
    const uint64_t h1 = frame1.ComputeFnv1aHash();
    const uint64_t h2 = frame2.ComputeFnv1aHash();
    SX_REQUIRE(h1 == h2);

    const auto ppm_path = std::filesystem::path(BLACKWALL_BINARY_DIR) / "test_rt_pipeline_frame.ppm";
    SX_REQUIRE(frame1.WritePpm(ppm_path.string()).ok());
    SX_REQUIRE(std::filesystem::exists(ppm_path));

    // Exercise D3D12XboxCreateRaytracingPipelineState, SBT identifier lookup,
    // alignment validation, and D3D12XboxDispatchRays (WARP/SW or Hardware DXR).
    {
        uint64_t dev = 0;
        D3D12XBOX_CREATE_DEVICE_PARAMETERS dev_params{};
        dev_params.Version = 1;
        dev_params.PreferWarp = 1;
        SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&dev_params, &dev) == 0);
        SX_REQUIRE(dev != 0);

        // Build BLAS + TLAS from the default RT scene via d3d12_xs.
        std::vector<SCARLETT_BVH_TRIANGLE> tris(scene.size());
        for (size_t i = 0; i < scene.size(); ++i) {
            tris[i].v0[0] = scene[i].v0.x; tris[i].v0[1] = scene[i].v0.y; tris[i].v0[2] = scene[i].v0.z;
            tris[i].v1[0] = scene[i].v1.x; tris[i].v1[1] = scene[i].v1.y; tris[i].v1[2] = scene[i].v1.z;
            tris[i].v2[0] = scene[i].v2.x; tris[i].v2[1] = scene[i].v2.y; tris[i].v2[2] = scene[i].v2.z;
        }
        D3D12XBOX_RT_AS_BUILD_DESC blas_desc{};
        blas_desc.Inputs.Type = D3D12XBOX_AS_TYPE_BOTTOM_LEVEL;
        blas_desc.Inputs.Flags = D3D12XBOX_AS_BUILD_FLAG_PREFER_FAST_TRACE;
        blas_desc.Inputs.NumDescs = static_cast<uint32_t>(tris.size());
        blas_desc.Triangles = tris.data();
        uint64_t blas = 0;
        SX_REQUIRE(D3D12XboxBuildRaytracingAccelerationStructure(dev, &blas_desc, &blas) == 0);

        D3D12XBOX_RT_AS_BUILD_DESC tlas_desc{};
        tlas_desc.Inputs.Type = D3D12XBOX_AS_TYPE_TOP_LEVEL;
        tlas_desc.Inputs.Flags = D3D12XBOX_AS_BUILD_FLAG_PREFER_FAST_TRACE;
        tlas_desc.Inputs.NumDescs = 1;
        tlas_desc.BlasHandles = &blas;
        uint64_t tlas = 0;
        SX_REQUIRE(D3D12XboxBuildRaytracingAccelerationStructure(dev, &tlas_desc, &tlas) == 0);

        // Build a minimal DXIL container for the RTPSO.
        blackwall::dxil::BitcodeModule mod;
        const auto void_t = mod.Void();
        const auto fn_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(fn_ty);
        const auto main_fn = mod.Function("RayGen", fn_ty, blackwall::dxil::Attr::NoUnwind, true);
        const size_t entry = mod.NewBlock();
        mod.Terminate(entry, blackwall::dxil::Term::Ret());
        const auto dxil_chunk = blackwall::dxil::WrapDxilProgram(7, 6, 3, 0x100u, mod.Write());
        const auto dxbc = blackwall::dxil::BuildDxbcContainer({{"DXIL", dxil_chunk}});

        D3D12XBOX_RAYTRACING_PSO_DESC pso_desc{};
        pso_desc.DxilLibrary.Bytecode = dxbc.data();
        pso_desc.DxilLibrary.BytecodeLength = dxbc.size();
        pso_desc.MaxPayloadSizeInBytes = 16;
        pso_desc.MaxAttributeSizeInBytes = 8;
        pso_desc.MaxTraceRecursionDepth = 2;
        uint64_t rtpso = 0;
        SX_REQUIRE(D3D12XboxCreateRaytracingPipelineState(dev, &pso_desc, &rtpso) == 0);
        SX_REQUIRE(rtpso != 0);

        // Shader identifier lookup must be deterministic.
        std::array<uint8_t, 32> id_a{};
        std::array<uint8_t, 32> id_b{};
        std::array<uint8_t, 32> id_miss{};
        SX_REQUIRE(D3D12XboxGetShaderIdentifier(dev, rtpso, "RayGen", id_a.data()) == 0);
        SX_REQUIRE(D3D12XboxGetShaderIdentifier(dev, rtpso, "RayGen", id_b.data()) == 0);
        SX_REQUIRE(D3D12XboxGetShaderIdentifier(dev, rtpso, "Miss", id_miss.data()) == 0);
        SX_REQUIRE(id_a == id_b);
        SX_REQUIRE(id_a != id_miss);

        // Unaligned SBT addresses must be rejected.
        D3D12XBOX_DISPATCH_RAYS_DESC bad_sbt{};
        bad_sbt.RaytracingPsoHandle = rtpso;
        bad_sbt.TlasHandle = tlas;
        bad_sbt.Width = 32;
        bad_sbt.Height = 24;
        bad_sbt.Depth = 1;
        bad_sbt.RayGenerationShaderRecord.StartAddress = 0x1004;  // not 32-byte aligned
        bad_sbt.RayGenerationShaderRecord.SizeInBytes = 32;
        SX_REQUIRE(D3D12XboxDispatchRays(dev, &bad_sbt, nullptr, nullptr) != 0);

        bad_sbt.RayGenerationShaderRecord.StartAddress = 0x1000;
        bad_sbt.MissShaderTable.StartAddress = 0x2020;  // not 64-byte aligned
        SX_REQUIRE(D3D12XboxDispatchRays(dev, &bad_sbt, nullptr, nullptr) != 0);

        // Valid dispatch (executes software BVH fallback when no GPU SBT is bound).
        D3D12XBOX_DISPATCH_RAYS_DESC dispatch{};
        dispatch.RaytracingPsoHandle = rtpso;
        dispatch.TlasHandle = tlas;
        dispatch.Width = 32;
        dispatch.Height = 24;
        dispatch.Depth = 1;
        dispatch.MaxBounces = 2;
        D3D12XBOX_DISPATCH_RAYS_RESULT res1{};
        D3D12XBOX_DISPATCH_RAYS_RESULT res2{};
        SX_REQUIRE(D3D12XboxDispatchRays(dev, &dispatch, nullptr, &res1) == 0);
        SX_REQUIRE(D3D12XboxDispatchRays(dev, &dispatch, nullptr, &res2) == 0);
        SX_REQUIRE(res1.FrameHash != 0);
        SX_REQUIRE(res1.FrameHash == res2.FrameHash);

        // Inline ray-query execution (hit, miss, and zero inclusion mask).
        SCARLETT_RAY_DESC ray{};
        ray.Origin[0] = 0.0f; ray.Origin[1] = 0.0f; ray.Origin[2] = -2.0f;
        ray.Direction[0] = 0.0f; ray.Direction[1] = 0.0f; ray.Direction[2] = 1.0f;
        ray.TMin = 0.001f;
        ray.TMax = 100.0f;
        SCARLETT_RAY_HIT hit{};
        SX_REQUIRE(D3D12XboxTraceRayInline(dev, tlas, &ray, 0, 0xFFu, &hit) == 0);
        SX_REQUIRE(hit.Hit == 1);
        SX_REQUIRE(hit.T > 0.0f);

        SCARLETT_RAY_HIT masked_hit{};
        SX_REQUIRE(D3D12XboxTraceRayInline(dev, tlas, &ray, 0, 0u, &masked_hit) == 0);
        SX_REQUIRE(masked_hit.Hit == 0);

        ray.Direction[0] = 0.0f; ray.Direction[1] = 0.0f; ray.Direction[2] = -1.0f;
        SCARLETT_RAY_HIT miss{};
        SX_REQUIRE(D3D12XboxTraceRayInline(dev, tlas, &ray, 0, 0xFFu, &miss) == 0);
        SX_REQUIRE(miss.Hit == 0);

        SX_REQUIRE(D3D12XboxDestroyPipelineState(dev, rtpso) == 0);
        SX_REQUIRE(D3D12XboxDestroyRaytracingAccelerationStructure(dev, tlas) == 0);
        SX_REQUIRE(D3D12XboxDestroyRaytracingAccelerationStructure(dev, blas) == 0);
        SX_REQUIRE(D3D12XboxDestroyDevice(dev) == 0);
    }

    std::cout << "[test_rt_pipeline] PASSED (nodes=" << stats1.bvh_nodes
              << ", primary=" << stats1.primary_rays
              << ", shadow=" << stats1.shadow_rays
              << ", refl=" << stats1.reflection_rays
              << ", hash=0x" << std::hex << h1 << std::dec << ")\n";
    return 0;
}
