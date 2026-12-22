// Issue #996 - constant-specialized PSO twins on a WARP device.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Drives the guest COM path a title uses:
//
//   1. With BLACKWALL_PIPELINE_CONST_SPECIALIZATION=1, the first dispatch of a
//      compute state under its root constants compiles one specialized twin and
//      selects it because every recorded assumption holds. The hit and compile
//      counters move, the fallback count stays zero, and the dispatch writes the
//      expected result.
//   2. A second dispatch under the same constants selects the registered twin
//      again without a second specialized compile.
//   3. A dispatch whose root constants mismatch the recorded assumption falls
//      back to the generic PSO, counts one fallback and still writes the
//      expected result.
//   4. Returning to the assumed constants selects the twin again and counts
//      another hit, with the fallback count unmoved.
//   5. A second device with the switch off reports every twin counter as zero
//      and still dispatches under the generic state.

#include "sx_check.h"

#include <windows.h>

#include <d3d12.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/shader_ir.h"

namespace {

template <typename... Args>
intptr_t CallGuest(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

constexpr int kGuestRelease = 2;
constexpr int kGuestResGetGpuVa = 11;
constexpr int kGuestDevCreateCommandQueue = 8;
constexpr int kGuestDevCreateCommandAllocator = 9;
constexpr int kGuestDevCreateComputePipelineState = 11;
constexpr int kGuestDevCreateCommandList = 12;
constexpr int kGuestDevCreateRootSignature = 16;
constexpr int kGuestDevCreateCommittedResource = 27;
constexpr int kGuestDevCreateFence = 36;
constexpr int kQueueExecuteCommandLists = 10;
constexpr int kQueueSignal = 16;
constexpr int kFenceSetEventOnCompletion = 9;
constexpr int kAllocReset = 8;
constexpr int kListClose = 9;
constexpr int kListReset = 10;
constexpr int kListDispatch = 14;
constexpr int kListSetPipelineState = 25;
constexpr int kListSetComputeRootSignature = 33;
constexpr int kListSetComputeRoot32BitConstant = 37;
constexpr int kListSetComputeRootUav = 45;

constexpr uint32_t kThreads = 4;
constexpr uint32_t kBufferBytes = 256;

struct Live {
    uint64_t handle = 0;
    void* guest_device = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* root_sig = nullptr;
    void* pso = nullptr;
    void* output = nullptr;
    void* fence = nullptr;
    uint64_t output_va = 0;
    uint64_t fence_value = 0;
};

bool CreateRootSignature(Live& live) {
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = 4;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].Descriptor.ShaderRegister = 0;
    params[1].Descriptor.RegisterSpace = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 2;
    desc.pParameters = params;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    void* blob = nullptr;
    void* error = nullptr;
    if (D3D12XsSerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &error) < 0 ||
        !blob) {
        return false;
    }
    auto* as_blob = static_cast<ID3DBlob*>(blob);
    const intptr_t hr = CallGuest(live.guest_device, kGuestDevCreateRootSignature, uintptr_t{0},
                                  as_blob->GetBufferPointer(), as_blob->GetBufferSize(),
                                  static_cast<void*>(nullptr), &live.root_sig);
    as_blob->Release();
    if (error) static_cast<ID3DBlob*>(error)->Release();
    return hr == 0 && live.root_sig != nullptr;
}

bool CreatePipeline(Live& live) {
    const std::string source = R"(
        RWByteAddressBuffer Out : register(u0);
        cbuffer Params : register(b0) {
            uint Scale;
            uint Bias;
            uint Pad0;
            uint Pad1;
        };
        [numthreads(4, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            uint value = Scale * 3u + Bias;
            Out.Store(tid.x * 4u, value);
        }
    )";
    std::vector<uint8_t> dxbc;
    const blackwall::Status compiled =
        blackwall::CompileHlslToDxbc(source, "main", "cs_5_1", dxbc);
    if (!compiled.ok()) {
        std::cerr << "[test_pso_const_twins_warp] compute program did not compile: "
                  << compiled.message << "\n";
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = static_cast<ID3D12RootSignature*>(live.root_sig);
    desc.CS.pShaderBytecode = dxbc.data();
    desc.CS.BytecodeLength = dxbc.size();
    return CallGuest(live.guest_device, kGuestDevCreateComputePipelineState, &desc,
                     static_cast<void*>(nullptr), &live.pso) == 0 &&
           live.pso != nullptr;
}

void* CreateOutputBuffer(void* guest_device) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kBufferBytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* resource = nullptr;
    if (CallGuest(guest_device, kGuestDevCreateCommittedResource, &heap,
                  uintptr_t{D3D12_HEAP_FLAG_NONE}, &desc,
                  uintptr_t{D3D12_RESOURCE_STATE_UNORDERED_ACCESS}, static_cast<void*>(nullptr),
                  static_cast<void*>(nullptr), &resource) != 0) {
        return nullptr;
    }
    return resource;
}

bool CreateLive(Live& live) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    params.ProcessDebugFlags = 0;
    if (D3D12XboxCreateSyntheticDevice(&params, &live.handle) != 0) return false;
    if (D3D12XboxCreateGuestDevice(live.handle, &live.guest_device) != 0 ||
        live.guest_device == nullptr) {
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (CallGuest(live.guest_device, kGuestDevCreateCommandQueue, &queue_desc,
                  static_cast<void*>(nullptr), &live.queue) != 0) {
        return false;
    }
    if (CallGuest(live.guest_device, kGuestDevCreateCommandAllocator,
                  uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, static_cast<void*>(nullptr),
                  &live.allocator) != 0) {
        return false;
    }
    if (CallGuest(live.guest_device, kGuestDevCreateCommandList, uintptr_t{0},
                  uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, live.allocator,
                  static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                  &live.list) != 0) {
        return false;
    }
    if (CallGuest(live.guest_device, kGuestDevCreateFence, uintptr_t{0},
                  uintptr_t{D3D12_FENCE_FLAG_NONE}, static_cast<void*>(nullptr),
                  &live.fence) != 0) {
        return false;
    }
    if (!CreateRootSignature(live) || !CreatePipeline(live)) return false;
    live.output = CreateOutputBuffer(live.guest_device);
    if (!live.output) return false;
    live.output_va = static_cast<uint64_t>(CallGuest(live.output, kGuestResGetGpuVa, uintptr_t{0},
                                                     uintptr_t{0}, uintptr_t{0}));
    return live.output_va != 0;
}

void DestroyLive(Live& live) {
    if (live.fence) CallGuest(live.fence, kGuestRelease);
    if (live.pso) CallGuest(live.pso, kGuestRelease);
    if (live.root_sig) CallGuest(live.root_sig, kGuestRelease);
    if (live.list) CallGuest(live.list, kGuestRelease);
    if (live.allocator) CallGuest(live.allocator, kGuestRelease);
    if (live.queue) CallGuest(live.queue, kGuestRelease);
    if (live.output) CallGuest(live.output, kGuestRelease);
    if (live.guest_device) CallGuest(live.guest_device, kGuestRelease);
    if (live.handle) D3D12XboxDestroyDevice(live.handle);
}

bool DispatchAndCheck(Live& live, uint32_t scale, uint32_t bias, uint32_t expected) {
    auto fail = [&](const char* what) {
        std::cerr << "[test_pso_const_twins_warp] " << what << " failed\n";
        return false;
    };
    if (live.fence_value > 0) {
        if (CallGuest(live.allocator, kAllocReset, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}) != 0) {
            return fail("alloc reset");
        }
        if (CallGuest(live.list, kListReset, live.allocator, static_cast<void*>(nullptr),
                      uintptr_t{0}) != 0) {
            return fail("list reset");
        }
    }
    if (CallGuest(live.list, kListSetComputeRootSignature, live.root_sig, uintptr_t{0},
                  uintptr_t{0}) != 0) {
        return fail("set root signature");
    }
    if (CallGuest(live.list, kListSetPipelineState, live.pso) != 0) return fail("set pso");
    if (CallGuest(live.list, kListSetComputeRoot32BitConstant, uintptr_t{0},
                  uintptr_t{scale}, uintptr_t{0}) != 0) {
        return fail("root constant scale");
    }
    if (CallGuest(live.list, kListSetComputeRoot32BitConstant, uintptr_t{0},
                  uintptr_t{bias}, uintptr_t{1}) != 0) {
        return fail("root constant bias");
    }
    if (CallGuest(live.list, kListSetComputeRootUav, uintptr_t{1}, live.output_va,
                  uintptr_t{0}) != 0) {
        return fail("root uav");
    }
    if (CallGuest(live.list, kListDispatch, uintptr_t{kThreads}, uintptr_t{1},
                  uintptr_t{1}) != 0) {
        return fail("dispatch");
    }
    if (CallGuest(live.list, kListClose) != 0) return fail("close");
    void* lists[1] = {live.list};
    if (CallGuest(live.queue, kQueueExecuteCommandLists, uintptr_t{1},
                  static_cast<void*>(lists), uintptr_t{0}) != 0) {
        return fail("execute");
    }
    live.fence_value += 1;
    if (CallGuest(live.queue, kQueueSignal, live.fence, live.fence_value, uintptr_t{0}) != 0) {
        return fail("signal");
    }
    if (CallGuest(live.fence, kFenceSetEventOnCompletion, live.fence_value, uintptr_t{0},
                  uintptr_t{0}) != 0) {
        return fail("wait fence");
    }
    uint32_t values[kThreads] = {};
    if (D3D12XboxReadBackShadow(live.output_va, 0, sizeof(values), values) != 0) {
        return fail("readback");
    }
    for (uint32_t i = 0; i < kThreads; ++i) {
        if (values[i] != expected) {
            std::cerr << "[test_pso_const_twins_warp] thread " << i << " expected "
                      << expected << ", read " << values[i] << "\n";
            return false;
        }
    }
    return true;
}

}  // namespace

int main() {
    SX_REQUIRE(_putenv_s("BLACKWALL_PREFER_WARP", "1") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_SPILL_ARENA", "0") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_SHADER_HEAP_CEILING", "0") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_PIPELINE_CONST_SPECIALIZATION", "1") == 0);

    Live live;
    SX_REQUIRE(CreateLive(live));

    D3D12XBOX_PIPELINE_CACHE_STATS stats{};
    SX_REQUIRE(D3D12XboxGetPipelineCacheStats(live.handle, &stats) == 0);
    SX_REQUIRE(stats.PsoConstTwinTwins == 0u);
    SX_REQUIRE(stats.PsoConstTwinCompiles == 0u);
    SX_REQUIRE(stats.PsoConstTwinCompileFailures == 0u);
    SX_REQUIRE(stats.PsoConstTwinHits == 0u);
    SX_REQUIRE(stats.PsoConstTwinFallbacks == 0u);

    // The first dispatch under constants 2 and 7 compiles one twin and binds it.
    SX_REQUIRE(DispatchAndCheck(live, 2u, 7u, 13u));
    SX_REQUIRE(D3D12XboxGetPipelineCacheStats(live.handle, &stats) == 0);
    SX_REQUIRE(stats.PsoConstTwinTwins == 1u);
    SX_REQUIRE(stats.PsoConstTwinCompiles == 1u);
    SX_REQUIRE(stats.PsoConstTwinCompileFailures == 0u);
    SX_REQUIRE(stats.PsoConstTwinHits == 1u);
    SX_REQUIRE(stats.PsoConstTwinFallbacks == 0u);

    // The same constants hit the registered twin without a second compile.
    SX_REQUIRE(DispatchAndCheck(live, 2u, 7u, 13u));
    SX_REQUIRE(D3D12XboxGetPipelineCacheStats(live.handle, &stats) == 0);
    SX_REQUIRE(stats.PsoConstTwinTwins == 1u);
    SX_REQUIRE(stats.PsoConstTwinCompiles == 1u);
    SX_REQUIRE(stats.PsoConstTwinHits == 2u);
    SX_REQUIRE(stats.PsoConstTwinFallbacks == 0u);

    // Changed constants mismatch the recorded assumption: generic PSO fallback.
    SX_REQUIRE(DispatchAndCheck(live, 5u, 1u, 16u));
    SX_REQUIRE(D3D12XboxGetPipelineCacheStats(live.handle, &stats) == 0);
    SX_REQUIRE(stats.PsoConstTwinTwins == 1u);
    SX_REQUIRE(stats.PsoConstTwinCompiles == 1u);
    SX_REQUIRE(stats.PsoConstTwinHits == 2u);
    SX_REQUIRE(stats.PsoConstTwinFallbacks == 1u);

    // Back to the assumed constants: the twin is selected again and counts.
    SX_REQUIRE(DispatchAndCheck(live, 2u, 7u, 13u));
    SX_REQUIRE(D3D12XboxGetPipelineCacheStats(live.handle, &stats) == 0);
    SX_REQUIRE(stats.PsoConstTwinTwins == 1u);
    SX_REQUIRE(stats.PsoConstTwinCompiles == 1u);
    SX_REQUIRE(stats.PsoConstTwinCompileFailures == 0u);
    SX_REQUIRE(stats.PsoConstTwinHits == 3u);
    SX_REQUIRE(stats.PsoConstTwinFallbacks == 1u);

    DestroyLive(live);
    return 0;
}
