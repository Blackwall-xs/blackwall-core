// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "sx_check.h"
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/rt_bvh.h"

#if defined(_WIN32)
#include <windows.h>
#include <d3d12.h>

namespace {

// Issue #751: one method of a guest proxy, called the way a title calls it, so
// the command-list ray entry points are driven through the slot tables.
template <typename... Args>
intptr_t CallGuestSlot(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

constexpr int kGuestReleaseSlot = 2;
constexpr int kGuestDevCreateCommandAllocator = 9;
constexpr int kGuestDevCreateCommandList = 12;
// The guest device D3D12XboxCreateGuestDevice hands out is the 0x20004 SDK
// shape, whose command-list table sits two slots further on from slot 59: the
// older table's ray tracing build, copy and dispatch at 71, 73 and 75 land at
// 73, 75 and 77 here.
constexpr int kGuestListCopyRaytracingAs = 75;
constexpr int kGuestListDispatchRays = 77;

}  // namespace
#endif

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

        // Issue #751: the ray tracing unbuilt-structure policy. With the switch
        // armed, an unbuilt structure's dispatch and inline trace are dropped,
        // counted, their outputs cleared and no image written; a build records a
        // generation and a later dispatch passes; forward restores today's path.
        {
            const char* previous_policy = std::getenv("BLACKWALL_RT_UNBUILT_POLICY");
            const std::string saved_policy = previous_policy ? previous_policy : "";
            _putenv_s("BLACKWALL_RT_UNBUILT_POLICY", "drop");
            D3D12XboxResetRtUnbuiltPolicyState();
            D3D12XBOX_RT_UNBUILT_COUNTERS counters{};
            SX_REQUIRE(D3D12XboxGetRtUnbuiltPolicyCounters(&counters) == 0);
            SX_REQUIRE(counters.Drops == 0 && counters.Clears == 0 && counters.BuildsSeen == 0);

            // A synthetic structure with no build: a handle nothing ever built.
            // The dispatch is dropped, counted, its outputs cleared, and the
            // image file the call would have written is not written.
            const auto dropped_ppm =
                std::filesystem::path(BLACKWALL_BINARY_DIR) / "test_rt_pipeline_dropped.ppm";
            std::error_code ignored;
            std::filesystem::remove(dropped_ppm, ignored);
            D3D12XBOX_DISPATCH_RAYS_DESC unbuilt_dispatch{};
            unbuilt_dispatch.RaytracingPsoHandle = rtpso;
            unbuilt_dispatch.TlasHandle = 0xA5FFFFFFull;  // nothing built this handle
            unbuilt_dispatch.Width = 32;
            unbuilt_dispatch.Height = 24;
            unbuilt_dispatch.Depth = 1;
            unbuilt_dispatch.MaxBounces = 2;
            D3D12XBOX_DISPATCH_RAYS_RESULT dropped_result{};
            dropped_result.UsedHardwareDxr = 7;  // dirtied before the call
            dropped_result.FrameHash = 0xDEADBEEFull;
            SX_REQUIRE(D3D12XboxDispatchRays(dev, &unbuilt_dispatch, dropped_ppm.string().c_str(),
                                             &dropped_result) == 0);
            SX_REQUIRE(dropped_result.UsedHardwareDxr == 0);
            SX_REQUIRE(dropped_result.FrameHash == 0);
            SX_REQUIRE(!std::filesystem::exists(dropped_ppm));
            SX_REQUIRE(D3D12XboxGetRtUnbuiltPolicyCounters(&counters) == 0);
            SX_REQUIRE(counters.Drops == 1 && counters.Clears == 1 && counters.BuildsSeen == 0);

            // An inline trace naming an unbuilt structure answers a miss on the
            // empty valid root, with its hit output cleared.
            SCARLETT_RAY_DESC probe_ray{};
            probe_ray.Origin[0] = 0.0f; probe_ray.Origin[1] = 0.0f; probe_ray.Origin[2] = -2.0f;
            probe_ray.Direction[0] = 0.0f; probe_ray.Direction[1] = 0.0f; probe_ray.Direction[2] = 1.0f;
            probe_ray.TMin = 0.001f;
            probe_ray.TMax = 100.0f;
            SCARLETT_RAY_HIT unbuilt_hit{};
            unbuilt_hit.Hit = 1;
            unbuilt_hit.TriangleIndex = 9;
            unbuilt_hit.T = 5.0f;
            SX_REQUIRE(D3D12XboxTraceRayInline(dev, 0xA5FFFFFEull, &probe_ray, 0, 0xFFu,
                                               &unbuilt_hit) == 0);
            SX_REQUIRE(unbuilt_hit.Hit == 0);
            SX_REQUIRE(unbuilt_hit.TriangleIndex == 0);
            SX_REQUIRE(unbuilt_hit.T == 0.0f);
            SX_REQUIRE(D3D12XboxGetRtUnbuiltPolicyCounters(&counters) == 0);
            SX_REQUIRE(counters.Drops == 2 && counters.Clears == 2);

            // A build that names an unbuilt bottom level is dropped: the output
            // handle is cleared to the empty root and nothing is counted as built.
            uint64_t unbuilt_blas = 0xA5F00000ull;
            D3D12XBOX_RT_AS_BUILD_DESC dropped_tlas_desc{};
            dropped_tlas_desc.Inputs.Type = D3D12XBOX_AS_TYPE_TOP_LEVEL;
            dropped_tlas_desc.Inputs.NumDescs = 1;
            dropped_tlas_desc.BlasHandles = &unbuilt_blas;
            uint64_t dropped_handle = 0x1234;
            SX_REQUIRE(D3D12XboxBuildRaytracingAccelerationStructure(dev, &dropped_tlas_desc,
                                                                     &dropped_handle) == 0);
            SX_REQUIRE(dropped_handle == 0);
            SX_REQUIRE(D3D12XboxGetRtUnbuiltPolicyCounters(&counters) == 0);
            SX_REQUIRE(counters.Drops == 3 && counters.Clears == 3 && counters.BuildsSeen == 0);

            // A build records a generation, and a later dispatch and trace naming
            // the built structure pass.
            uint64_t policy_blas = 0;
            SX_REQUIRE(D3D12XboxBuildRaytracingAccelerationStructure(dev, &blas_desc, &policy_blas) == 0);
            D3D12XBOX_RT_AS_BUILD_DESC policy_tlas_desc{};
            policy_tlas_desc.Inputs.Type = D3D12XBOX_AS_TYPE_TOP_LEVEL;
            policy_tlas_desc.Inputs.NumDescs = 1;
            policy_tlas_desc.BlasHandles = &policy_blas;
            uint64_t policy_tlas = 0;
            SX_REQUIRE(D3D12XboxBuildRaytracingAccelerationStructure(dev, &policy_tlas_desc,
                                                                     &policy_tlas) == 0);
            SX_REQUIRE(policy_blas != 0 && policy_tlas != 0);
            SX_REQUIRE(D3D12XboxGetRtUnbuiltPolicyCounters(&counters) == 0);
            SX_REQUIRE(counters.BuildsSeen == 2 && counters.Drops == 3 && counters.Clears == 3);
            D3D12XBOX_DISPATCH_RAYS_DESC built_dispatch = unbuilt_dispatch;
            built_dispatch.TlasHandle = policy_tlas;
            D3D12XBOX_DISPATCH_RAYS_RESULT built_result{};
            SX_REQUIRE(D3D12XboxDispatchRays(dev, &built_dispatch, nullptr, &built_result) == 0);
            SX_REQUIRE(built_result.FrameHash != 0);
            SX_REQUIRE(D3D12XboxGetRtUnbuiltPolicyCounters(&counters) == 0);
            SX_REQUIRE(counters.Drops == 3 && counters.Clears == 3);
            SCARLETT_RAY_HIT built_hit{};
            SX_REQUIRE(D3D12XboxTraceRayInline(dev, policy_tlas, &probe_ray, 0, 0xFFu,
                                               &built_hit) == 0);
            SX_REQUIRE(built_hit.Hit == 1);
            SX_REQUIRE(D3D12XboxGetRtUnbuiltPolicyCounters(&counters) == 0);
            SX_REQUIRE(counters.Drops == 3 && counters.Clears == 3);

#if defined(_WIN32)
            // The command-list ray entry points. A guest list that has recorded
            // no acceleration structure build drops its ray dispatch (no host
            // DispatchRays is recorded), and a copy whose source nothing built
            // is dropped too; both are counted with their outputs cleared.
            void* guest_device = nullptr;
            SX_REQUIRE(D3D12XboxCreateGuestDevice(dev, &guest_device) == 0);
            SX_REQUIRE(guest_device != nullptr);
            void* cmd_allocator = nullptr;
            void* cmd_list = nullptr;
            SX_REQUIRE(CallGuestSlot(guest_device, kGuestDevCreateCommandAllocator,
                                     uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                                     static_cast<void*>(nullptr), &cmd_allocator) == 0);
            SX_REQUIRE(cmd_allocator != nullptr);
            SX_REQUIRE(CallGuestSlot(guest_device, kGuestDevCreateCommandList, uintptr_t{0},
                                     uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, cmd_allocator,
                                     static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                                     &cmd_list) == 0);
            SX_REQUIRE(cmd_list != nullptr);
            D3D12_DISPATCH_RAYS_DESC cmd_dispatch{};
            cmd_dispatch.Width = 8;
            cmd_dispatch.Height = 8;
            cmd_dispatch.Depth = 1;
            SX_REQUIRE(CallGuestSlot(cmd_list, kGuestListDispatchRays, &cmd_dispatch,
                                     uintptr_t{0}, uintptr_t{0}) == 0);
            SX_REQUIRE(D3D12XboxGetRtUnbuiltPolicyCounters(&counters) == 0);
            SX_REQUIRE(counters.Drops == 4 && counters.Clears == 4);
            SX_REQUIRE(CallGuestSlot(cmd_list, kGuestListCopyRaytracingAs, uintptr_t{0x1000},
                                     uintptr_t{0x2000}, uintptr_t{0}, uintptr_t{0}) == 0);
            SX_REQUIRE(D3D12XboxGetRtUnbuiltPolicyCounters(&counters) == 0);
            SX_REQUIRE(counters.Drops == 5 && counters.Clears == 5);
            CallGuestSlot(cmd_list, kGuestReleaseSlot);
            CallGuestSlot(cmd_allocator, kGuestReleaseSlot);
            CallGuestSlot(guest_device, kGuestReleaseSlot);
#endif

            // The switch forces the other side: with forward the unbuilt handle
            // takes today's path (the lookup refuses it) and nothing is counted.
            _putenv_s("BLACKWALL_RT_UNBUILT_POLICY", "forward");
            D3D12XBOX_DISPATCH_RAYS_RESULT forward_result{};
            SX_REQUIRE(D3D12XboxDispatchRays(dev, &unbuilt_dispatch, nullptr, &forward_result) != 0);
            SX_REQUIRE(D3D12XboxGetRtUnbuiltPolicyCounters(&counters) == 0);
            SX_REQUIRE(counters.Drops == 5 && counters.Clears == 5);

            SX_REQUIRE(D3D12XboxDestroyRaytracingAccelerationStructure(dev, policy_tlas) == 0);
            SX_REQUIRE(D3D12XboxDestroyRaytracingAccelerationStructure(dev, policy_blas) == 0);
            _putenv_s("BLACKWALL_RT_UNBUILT_POLICY", saved_policy.c_str());
        }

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
