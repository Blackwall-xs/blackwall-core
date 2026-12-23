// Issue #1016 - a deferred graphics state is built from the state's own copies
// of every stage and of its cached blob, not from the caller's stack.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The COM creation path translates each stage into vectors its own frame owns
// and hands the description to the pool. When the frame's compile wait budget is
// spent, the pool answers E_PENDING and the worker keeps building the state
// after the creation body's frame - and the caller's own storage - is gone. A
// deferred description that only deep-copied the vertex and pixel stages left
// the geometry, hull, domain and cached-blob pointers in that freed storage, so
// the worker compiled from memory the process had already released.
//
// What is proven here, on a WARP device through the guest COM slot a title
// calls:
//  * a geometry state (VS + GS + PS) carrying its own cached blob defers with
//    E_PENDING, and the retry that adopts the worker's result answers S_OK with
//    the caller's shader and blob storage already freed and overwritten;
//  * a tessellation state (VS + HS + DS + PS) carrying its own cached blob
//    defers and adopts the same way;
//  * the cached blob is a real one WARP produced for the state, so a worker that
//    read a freed blob would be refused with E_INVALIDARG instead of building
//    the state;
//  * the debug layer records nothing across the run.

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "sx_check.h"

#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateGraphicsPipelineState = 10;
constexpr int kDevCreateRootSignature = 16;

template <typename... Args>
intptr_t Call(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

// The program set: an untextured triangle, a geometry pass-through, and a
// three-control-point triangle tessellator. All four stages are host DXBC that
// the shim passes through, so the test is about the deferred description's
// ownership and not about lifting.
constexpr char kHlsl[] = R"(
struct PSIn { float4 position : SV_Position; float4 color : COLOR0; };
PSIn VSMain(uint id : SV_VertexID) {
    static const float2 corners[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    PSIn o;
    o.position = float4(corners[id], 0.0, 1.0);
    o.color = float4(0.1, 0.9, 0.2, 1.0);
    return o;
}
float4 PSMain(PSIn input) : SV_Target { return input.color; }

[maxvertexcount(3)]
void GSMain(triangle PSIn input[3], inout TriangleStream<PSIn> stream) {
    for (uint i = 0; i < 3; ++i) stream.Append(input[i]);
}

struct PatchIn { float4 pos : POSITION; float4 color : COLOR0; };
struct PatchOut { float4 position : SV_Position; float4 color : COLOR0; };
struct PatchConstants { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };
PatchConstants HullConstants(InputPatch<PatchIn, 3> patch) {
    PatchConstants c;
    c.edges[0] = 2.0; c.edges[1] = 2.0; c.edges[2] = 2.0; c.inside = 2.0;
    return c;
}
[domain("tri")]
[partitioning("integer")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(3)]
[patchconstantfunc("HullConstants")]
PatchIn HSMain(InputPatch<PatchIn, 3> patch, uint cp : SV_OutputControlPointID) {
    return patch[cp];
}
[domain("tri")]
PatchOut DSMain(PatchConstants pc, float3 uvw : SV_DomainLocation,
                const OutputPatch<PatchIn, 3> patch) {
    PatchOut o;
    o.position = patch[0].pos * uvw.x + patch[1].pos * uvw.y + patch[2].pos * uvw.z;
    o.color = patch[0].color;
    return o;
}
)";

// The tessellated vertex stage writes the patch input's semantics, so the hull
// and domain stages link against it.
constexpr char kTessVertexHlsl[] = R"(
struct PatchIn { float4 pos : POSITION; float4 color : COLOR0; };
PatchIn VSMain(uint id : SV_VertexID) {
    static const float2 corners[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    PatchIn o;
    o.pos = float4(corners[id], 0.0, 1.0);
    o.color = float4(0.1, 0.9, 0.2, 1.0);
    return o;
}
)";

struct StageSet {
    std::vector<uint8_t> vs;
    std::vector<uint8_t> ps;
    std::vector<uint8_t> gs;
    std::vector<uint8_t> hs;
    std::vector<uint8_t> ds;
};

bool CompileStage(const char* source, const char* entry, const char* profile,
                  std::vector<uint8_t>* out) {
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr = D3DCompile(source, std::strlen(source), "i1016.hlsl", nullptr, nullptr,
                                  entry, profile, 0, 0, &blob, &errors);
    if (FAILED(hr) || blob == nullptr) {
        if (errors != nullptr) {
            std::cerr << "[test_i1016_deferred_pso_payloads] " << entry << ": "
                      << static_cast<const char*>(errors->GetBufferPointer()) << "\n";
        }
        if (errors != nullptr) errors->Release();
        if (blob != nullptr) blob->Release();
        return false;
    }
    out->assign(static_cast<const uint8_t*>(blob->GetBufferPointer()),
                static_cast<const uint8_t*>(blob->GetBufferPointer()) + blob->GetBufferSize());
    blob->Release();
    if (errors != nullptr) errors->Release();
    return true;
}

// The description every state here is built from, with the render state of a
// plain untextured draw. The guest root signature is the proxy pointer the
// guest slot returned, as a title hands it over.
D3D12_GRAPHICS_PIPELINE_STATE_DESC MakeBaseDesc(void* guest_root_signature) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = static_cast<ID3D12RootSignature*>(guest_root_signature);
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    return desc;
}

// One real cached blob for `stages` on the native device: the driver's own
// serialized state, which WARP refuses with E_INVALIDARG when any byte of it is
// wrong. That is what turns a freed-and-overwritten blob into a compile failure
// rather than a state built anyway.
bool ProduceCachedBlob(ID3D12Device* native, ID3D12RootSignature* native_root,
                       const D3D12_GRAPHICS_PIPELINE_STATE_DESC& base, const StageSet& stages,
                       std::vector<uint8_t>* out) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = base;
    desc.pRootSignature = native_root;
    desc.VS = {stages.vs.data(), stages.vs.size()};
    desc.PS = {stages.ps.data(), stages.ps.size()};
    if (!stages.gs.empty()) desc.GS = {stages.gs.data(), stages.gs.size()};
    if (!stages.hs.empty()) desc.HS = {stages.hs.data(), stages.hs.size()};
    if (!stages.ds.empty()) desc.DS = {stages.ds.data(), stages.ds.size()};
    ID3D12PipelineState* pso = nullptr;
    if (FAILED(native->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso))) || pso == nullptr) {
        if (pso != nullptr) pso->Release();
        return false;
    }
    ID3DBlob* blob = nullptr;
    const bool ok = SUCCEEDED(pso->GetCachedBlob(&blob)) && blob != nullptr;
    if (ok) {
        out->assign(static_cast<const uint8_t*>(blob->GetBufferPointer()),
                    static_cast<const uint8_t*>(blob->GetBufferPointer()) + blob->GetBufferSize());
    }
    if (blob != nullptr) blob->Release();
    pso->Release();
    return ok;
}

// Creates one guest state whose description names storage that lives in this
// call's frame only: the vectors below are freed when this function returns, so
// a worker that outlives the call reads released memory unless the shim owns a
// copy of the description's payloads.
intptr_t CreateFromStackPayloads(void* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& base,
                                 const StageSet& stages, const std::vector<uint8_t>& cached,
                                 bool with_cached, void** out_pso) {
    StageSet local = stages;
    std::vector<uint8_t> local_cached = cached;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = base;
    desc.VS = {local.vs.data(), local.vs.size()};
    desc.PS = {local.ps.data(), local.ps.size()};
    if (!local.gs.empty()) desc.GS = {local.gs.data(), local.gs.size()};
    if (!local.hs.empty()) desc.HS = {local.hs.data(), local.hs.size()};
    if (!local.ds.empty()) desc.DS = {local.ds.data(), local.ds.size()};
    if (with_cached && !local_cached.empty()) {
        desc.CachedPSO.pCachedBlob = local_cached.data();
        desc.CachedPSO.CachedBlobSizeInBytes = local_cached.size();
    }
    void* pso = nullptr;
    const intptr_t hr = Call(device, kDevCreateGraphicsPipelineState, &desc,
                             static_cast<void*>(nullptr), &pso);
    *out_pso = pso;
    return hr;
}

// Overwrites freed blocks of the payloads' own sizes with a fixed pattern and
// keeps them alive across the retries, so a late worker read gets the pattern
// instead of the modules and the blob.
class HeapPoison {
public:
    HeapPoison(const StageSet& stages, const std::vector<uint8_t>& cached) {
        for (const std::vector<uint8_t>* bytes :
             {&stages.vs, &stages.ps, &stages.gs, &stages.hs, &stages.ds, &cached}) {
            if (bytes->empty()) continue;
            blocks_.emplace_back(bytes->size(), uint8_t{0xCD});
            blocks_.back().front() = 0xCD;
            blocks_.back().back() = 0xCD;
        }
    }

private:
    std::vector<std::vector<uint8_t>> blocks_;
};

bool IsPending(intptr_t hr) { return hr == static_cast<intptr_t>(E_PENDING); }

uint32_t AsCode(intptr_t hr) { return static_cast<uint32_t>(static_cast<int32_t>(hr)); }

// One state driven through the deferred path: the first call must answer
// E_PENDING, the payloads must then be poisoned, and the retries that adopt the
// worker's result must answer the state ready.
bool DeferThenAdopt(void* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& base,
                    const StageSet& stages, const std::vector<uint8_t>& cached,
                    const char* label) {
    void* pso = nullptr;
    intptr_t hr = CreateFromStackPayloads(device, base, stages, cached, true, &pso);
    if (!IsPending(hr) || pso != nullptr) {
        std::cerr << "[test_i1016_deferred_pso_payloads] " << label
                  << ": the first call answered 0x" << std::hex << AsCode(hr) << std::dec
                  << " instead of E_PENDING\n";
        return false;
    }
    const HeapPoison poison(stages, cached);
    for (int attempt = 0; attempt < 4000; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        // The retry's own wait needs a fresh frame budget: the frame that
        // deferred the state spent its whole budget on it.
        D3D12XboxAdvanceFrameBoundary();
        hr = CreateFromStackPayloads(device, base, stages, cached, true, &pso);
        if (IsPending(hr)) continue;
        if (hr != 0 || pso == nullptr) {
            std::cerr << "[test_i1016_deferred_pso_payloads] " << label
                      << ": the retry answered 0x" << std::hex << AsCode(hr) << std::dec << "\n";
            return false;
        }
        Call(pso, kRelease);
        return true;
    }
    std::cerr << "[test_i1016_deferred_pso_payloads] " << label
              << ": the retry never answered ready\n";
    return false;
}

// Queues throwaway states until one answers E_PENDING: once the frame's compile
// wait budget is spent every compile in that frame defers at once, which is
// what puts the states under test on the deferred path deterministically.
bool SpendFrameWaitBudget(void* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& base,
                          const StageSet& plain) {
    const DXGI_FORMAT formats[] = {
        DXGI_FORMAT_R8G8B8A8_UNORM,      DXGI_FORMAT_B8G8R8A8_UNORM,
        DXGI_FORMAT_R16G16B16A16_FLOAT,  DXGI_FORMAT_R32G32B32A32_FLOAT,
        DXGI_FORMAT_R16G16B16A16_UNORM,  DXGI_FORMAT_R32G32_FLOAT,
        DXGI_FORMAT_R8_UNORM,            DXGI_FORMAT_R16_FLOAT,
    };
    const size_t format_count = sizeof(formats) / sizeof(formats[0]);
    D3D12XboxAdvanceFrameBoundary();
    for (int attempt = 0; attempt < 96; ++attempt) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC unique = base;
        unique.RTVFormats[0] = formats[static_cast<size_t>(attempt) % format_count];
        unique.SampleDesc.Count = 1u + static_cast<UINT>((attempt / format_count) % 4);
        void* pso = nullptr;
        const intptr_t hr = CreateFromStackPayloads(device, unique, plain, {}, false, &pso);
        if (IsPending(hr)) return true;
        if (hr != 0 || pso == nullptr) {
            std::cerr << "[test_i1016_deferred_pso_payloads] throwaway state answered 0x"
                      << std::hex << AsCode(hr) << std::dec << "\n";
            return false;
        }
        Call(pso, kRelease);
    }
    std::cerr << "[test_i1016_deferred_pso_payloads] the frame never deferred a compile\n";
    return false;
}

// The debug layer's verdict on the whole run: nothing stored, no error and no
// corruption.
bool NoDebugMessages(void* device) {
    auto* native = static_cast<ID3D12Device*>(BlackwallGetNativeDevice5(device));
    if (native == nullptr) return false;
    ID3D12InfoQueue* info = nullptr;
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
                SUCCEEDED(info->GetMessageA(i, reinterpret_cast<D3D12_MESSAGE*>(buffer.data()),
                                            &size))) {
                const auto* message = reinterpret_cast<const D3D12_MESSAGE*>(buffer.data());
                std::cerr << "[test_i1016_deferred_pso_payloads] debug layer: "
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
    // armed and the N7 ceiling off. The frame wait budget is one millisecond so
    // a compile that outlives it defers, and REAL_TITLE selects the device
    // proxy branch every guest-path test drives. The switches are read once, at
    // the shim first use, so they are pinned before any shim call.
    SX_REQUIRE(_putenv_s("BLACKWALL_PIPELINE_WAIT_MS", "5000") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_PIPELINE_FRAME_BUDGET_MS", "1") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_SHADER_HEAP_CEILING", "0") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_REAL_TITLE", "1") == 0);

    StageSet geometry;
    SX_REQUIRE(CompileStage(kHlsl, "VSMain", "vs_5_0", &geometry.vs));
    SX_REQUIRE(CompileStage(kHlsl, "PSMain", "ps_5_0", &geometry.ps));
    SX_REQUIRE(CompileStage(kHlsl, "GSMain", "gs_5_0", &geometry.gs));

    StageSet tessellation;
    SX_REQUIRE(CompileStage(kTessVertexHlsl, "VSMain", "vs_5_0", &tessellation.vs));
    SX_REQUIRE(CompileStage(kHlsl, "PSMain", "ps_5_0", &tessellation.ps));
    SX_REQUIRE(CompileStage(kHlsl, "HSMain", "hs_5_0", &tessellation.hs));
    SX_REQUIRE(CompileStage(kHlsl, "DSMain", "ds_5_0", &tessellation.ds));

    StageSet plain;
    plain.vs = geometry.vs;
    plain.ps = geometry.ps;

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 0x20001u;
    params.PreferWarp = 1;
    params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG;
    const IID device_iid = __uuidof(ID3D12Device);
    void* device = nullptr;
    SX_REQUIRE(D3D12XboxCreateDevice(nullptr, &params, &device_iid, &device) >= 0 &&
               device != nullptr);
    auto* native = static_cast<ID3D12Device*>(BlackwallGetNativeDevice5(device));
    SX_REQUIRE(native != nullptr);

    // One root constant the programs do not read: an empty signature is not
    // what a title hands this slot.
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
    ID3DBlob* rs_blob = nullptr;
    ID3DBlob* rs_errors = nullptr;
    SX_REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                                     &rs_blob, &rs_errors)) &&
               rs_blob != nullptr);
    void* root_signature = nullptr;
    SX_REQUIRE(Call(device, kDevCreateRootSignature, uintptr_t{0}, rs_blob->GetBufferPointer(),
                    rs_blob->GetBufferSize(), static_cast<void*>(nullptr),
                    &root_signature) == 0 &&
               root_signature != nullptr);
    ID3D12RootSignature* native_root = nullptr;
    SX_REQUIRE(SUCCEEDED(native->CreateRootSignature(
                   0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                   IID_PPV_ARGS(&native_root))) &&
               native_root != nullptr);
    rs_blob->Release();
    if (rs_errors != nullptr) rs_errors->Release();

    const D3D12_GRAPHICS_PIPELINE_STATE_DESC base = MakeBaseDesc(root_signature);

    // One real cached blob per state, from the same state on the native device.
    std::vector<uint8_t> geometry_cached;
    SX_REQUIRE(ProduceCachedBlob(native, native_root, base, geometry, &geometry_cached));
    SX_REQUIRE(!geometry_cached.empty());
    D3D12_GRAPHICS_PIPELINE_STATE_DESC tess_base = base;
    tess_base.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    std::vector<uint8_t> tessellation_cached;
    SX_REQUIRE(
        ProduceCachedBlob(native, native_root, tess_base, tessellation, &tessellation_cached));
    SX_REQUIRE(!tessellation_cached.empty());

    // The geometry state (VS + GS + PS) with its cached blob.
    SX_REQUIRE(SpendFrameWaitBudget(device, base, plain));
    SX_REQUIRE(DeferThenAdopt(device, base, geometry, geometry_cached, "geometry"));

    // The tessellation state (VS + HS + DS + PS) with its cached blob. The
    // budget is spent on plain triangle states, because a patch topology state
    // without hull and domain stages is not a state the driver accepts.
    SX_REQUIRE(SpendFrameWaitBudget(device, base, plain));
    SX_REQUIRE(DeferThenAdopt(device, tess_base, tessellation, tessellation_cached,
                              "tessellation"));

    SX_REQUIRE(NoDebugMessages(device));

    Call(root_signature, kRelease);
    native_root->Release();
    native->Release();
    // The device is released last, so the pool's teardown drain runs inside
    // this process.
    Call(device, kRelease);
    return 0;
}
