// i378 - the pooled graphics PSO path compiles each unique state once.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The pool is armed by default and the N7 shader-heap ceiling is off by
// default, so `ProxyCreateGraphicsPipelineState` takes the pooled branch and
// then must leave the N7 chain behind it alone: the pool has already built the
// state, and a second compile there would build it again, overwrite the pooled
// `ID3D12PipelineState` without releasing it, and void the pool's purpose.
// The guard for that is the process's guarded-graphics-compile count
// (`BlackwallGraphicsCompileCount`, the pool's worker compiles included): one
// unique state is exactly one compile, whatever the wait covered or not. Two
// unique states are two. The states are built through the guest COM vtable
// slot a title calls, on a WARP device with the debug layer on, and the debug
// layer's own queue is asserted empty at the end.

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "sx_check.h"

#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateGraphicsPipelineState = 10;
constexpr int kDevCreateRootSignature = 16;

template <typename... Args>
intptr_t Call(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t (BLACKWALL_GDK_CALLBACK *)(void *, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

// The program both states are built from. The two states differ in their
// render-target format, so every description is its own unique key and neither
// can be answered from a state before it.
constexpr char kQuadHlsl[] = R"(
struct VSOut {
    float4 position : SV_Position;
    float4 color : COLOR0;
};

VSOut VSMain(uint id : SV_VertexID) {
    static const float2 corners[4] = {
        float2(-1.0, -1.0), float2(1.0, -1.0), float2(-1.0, 1.0), float2(1.0, 1.0)
    };
    VSOut o;
    o.position = float4(corners[id], 0.0, 1.0);
    o.color = float4(0.1, 0.9, 0.2, 1.0);
    return o;
}

float4 PSMain(VSOut input) : SV_Target {
    return input.color;
}
)";

struct Shaders {
    std::vector<uint8_t> vs;
    std::vector<uint8_t> ps;
};

bool CompileProgram(const char *entry, const char *profile, std::vector<uint8_t> *out) {
    ID3DBlob *blob = nullptr;
    ID3DBlob *errors = nullptr;
    const HRESULT hr = D3DCompile(kQuadHlsl, std::strlen(kQuadHlsl), "blackwall_quad.hlsl", nullptr,
                                  nullptr, entry, profile, 0, 0, &blob, &errors);
    if (FAILED(hr) || !blob) {
        if (errors) {
            std::cerr << "[test_d3d12_pso_pool_once] " << entry << ": "
                      << static_cast<const char *>(errors->GetBufferPointer()) << "\n";
        }
        if (errors) errors->Release();
        if (blob) blob->Release();
        return false;
    }
    out->assign(static_cast<const uint8_t *>(blob->GetBufferPointer()),
                static_cast<const uint8_t *>(blob->GetBufferPointer()) + blob->GetBufferSize());
    blob->Release();
    if (errors) errors->Release();
    return true;
}

// The debug layer's verdict on the whole run: nothing stored, no error and no
// corruption.
bool NoDebugMessages(void *device) {
    auto *native = static_cast<ID3D12Device *>(BlackwallGetNativeDevice5(device));
    if (!native) return false;
    ID3D12InfoQueue *info = nullptr;
    const bool have_info = SUCCEEDED(native->QueryInterface(IID_PPV_ARGS(&info))) && info != nullptr;
    native->Release();
    if (!have_info) return true;
    const UINT64 stored = info->GetNumStoredMessagesAllowedByRetrievalFilter();
    if (stored != 0) {
        for (UINT64 i = 0; i < stored; ++i) {
            SIZE_T size = 0;
            info->GetMessageA(i, nullptr, &size);
            std::vector<uint8_t> buffer(size);
            if (size != 0 &&
                SUCCEEDED(info->GetMessageA(i, reinterpret_cast<D3D12_MESSAGE *>(buffer.data()),
                                            &size))) {
                const auto *message = reinterpret_cast<const D3D12_MESSAGE *>(buffer.data());
                std::cerr << "[test_d3d12_pso_pool_once] debug layer: "
                          << message->pDescription << "\n";
            }
        }
    }
    info->Release();
    return stored == 0;
}

}  // namespace

int main() {
    // The run this test proves: the guest COM path a title calls, the pool
    // armed and the N7 ceiling off. The switches are read once, at the shim
    // first use, so they are pinned before any shim call; REAL_TITLE selects
    // the same device proxy branch every other guest-path test drives.
    SX_REQUIRE(_putenv_s("BLACKWALL_PIPELINE_WAIT_MS", "5000") == 0);
    // Issue #616: the stall bound is armed here, so the two real transitions
    // below take the bounded dispatcher's path (a dedicated compile thread per
    // compile, the state answered by value) and still build exactly one state
    // per unique key with the debug layer silent. The bound is generous on
    // purpose: this test proves the armed path builds a real state, not that a
    // fast compile can trip it.
    SX_REQUIRE(_putenv_s("BLACKWALL_PIPELINE_STALL_MS", "15000") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_SHADER_HEAP_CEILING", "0") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_REAL_TITLE", "1") == 0);

    Shaders shaders;
    SX_REQUIRE(CompileProgram("VSMain", "vs_5_0", &shaders.vs));
    SX_REQUIRE(CompileProgram("PSMain", "ps_5_0", &shaders.ps));

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 0x20001u;
    params.PreferWarp = 1;
    params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG;
    const IID device_iid = __uuidof(ID3D12Device);
    void *device = nullptr;
    SX_REQUIRE(D3D12XboxCreateDevice(nullptr, &params, &device_iid, &device) >= 0 &&
               device != nullptr);

    // One root constant the program does not read: an empty signature is not
    // what a title hands this slot, and the host's own validator is the
    // authority on what it accepts.
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameter.Constants.ShaderRegister = 0;
    parameter.Constants.RegisterSpace = 0;
    parameter.Constants.Num32BitValues = 4;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 1;
    rs_desc.pParameters = &parameter;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob *rs_blob = nullptr;
    ID3DBlob *rs_errors = nullptr;
    SX_REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                                     &rs_blob, &rs_errors)) &&
               rs_blob != nullptr);
    void *root_signature = nullptr;
    SX_REQUIRE(Call(device, kDevCreateRootSignature, uintptr_t{0}, rs_blob->GetBufferPointer(),
                    rs_blob->GetBufferSize(), static_cast<void *>(nullptr),
                    &root_signature) == 0 &&
               root_signature != nullptr);
    rs_blob->Release();
    if (rs_errors) rs_errors->Release();

    // The compile count starts at zero for what follows: the device, the root
    // signature and any state a bootstrap built are not graphics compiles this
    // test is counting, and the reset puts the read where the test's own calls
    // begin.
    BlackwallResetGraphicsCompileCount();

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = static_cast<ID3D12RootSignature *>(root_signature);
    pso_desc.VS = {shaders.vs.data(), shaders.vs.size()};
    pso_desc.PS = {shaders.ps.data(), shaders.ps.size()};
    pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso_desc.RasterizerState.DepthClipEnable = TRUE;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.NumRenderTargets = 1;
    pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso_desc.SampleDesc.Count = 1;

    // The first unique state: the pool builds it (or the wait's own caller
    // does, which is still one compile) and nothing else may.
    void *pso_a = nullptr;
    SX_REQUIRE(Call(device, kDevCreateGraphicsPipelineState, &pso_desc,
                    static_cast<void *>(nullptr), &pso_a) == 0 &&
               pso_a != nullptr);
    SX_REQUIRE(BlackwallGraphicsCompileCount() == 1);

    // A second unique state: one compile of its own, so the run stays at one
    // compile per unique key. A count above that would be the path behind the
    // pool compiling the state a second time and overwriting the pooled one.
    pso_desc.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    void *pso_b = nullptr;
    SX_REQUIRE(Call(device, kDevCreateGraphicsPipelineState, &pso_desc,
                    static_cast<void *>(nullptr), &pso_b) == 0 &&
               pso_b != nullptr);
    SX_REQUIRE(BlackwallGraphicsCompileCount() == 2);

    // The debug layer's verdict before anything goes away: the pooled path
    // stored no error and no corruption.
    SX_REQUIRE(NoDebugMessages(device));

    Call(pso_b, kRelease);
    Call(pso_a, kRelease);
    Call(root_signature, kRelease);
    // The device is released last, so the pool's teardown drain at the device's
    // end runs inside this process and the count read above is the run's last.
    Call(device, kRelease);
    return 0;
}
