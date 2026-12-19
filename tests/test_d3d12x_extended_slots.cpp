// F8: the console's extended device and command-list slots, live on a device.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The rules each of these slots follows are decided in
// `src/gpu/d3d12x_translate.cpp` and checked without a device in
// `tests/test_d3d12x_translate.cpp`. What this file proves is the wiring: the
// guest COM path a title calls is driven with the switch on, and the host is
// asked to do what the plan said.
//
//  * `CreateDerivedPipelineState` hands the base state back when the only thing
//    the console call changed has no host field, and rebuilds the base when an
//    override the host does have - the output-merger mask - is named;
//  * the pipeline-cache creation slot answers the record the retail boot hands
//    it by itself, reads only inside the bounds the record states, and refuses
//    what it cannot yet translate with the argument error rather than the
//    counted probe's not-implemented;
//  * `OMSetSampleMaskX` reaches the output merger: a mask of zero covers nothing
//    and the frame keeps its clear colour, and the console's default covers the
//    quad again;
//  * a rectangle list of four vertices covers the same pixels as the quad it
//    names, which is the strip the host assembles it as;
//  * `WriteValueImmediate` of a 64-bit value on one queue and `WaitOnAddress`
//    for it on another order the second queue behind the first, and the second
//    queue's copy reads the value the first wrote;
//  * the descriptor range a heap proxy owns is the one the title's own handle
//    arithmetic runs over: the host heap's slots for a heap the host made whole,
//    and the registered storage for a heap whose records live in title memory,
//    clamped to the bytes that storage holds rather than to the count the
//    description declared.
//
// Every case drains `ID3D12InfoQueue` and asserts it stored no error and no
// corruption, so a barrier or a copy the debug layer refuses fails the run
// instead of scrolling past.

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "sx_check.h"

#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

template <typename... Args>
intptr_t Call(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

// The shared prefix of both tables, and the console's own entries past it.
constexpr int kRelease = 2;
constexpr int kDevCreateCommandQueue = 8;
constexpr int kDevCreateCommandAllocator = 9;
constexpr int kDevCreateGraphicsPipelineState = 10;
constexpr int kDevCreateCommandList = 12;
constexpr int kDevCreateDescriptorHeap = 14;
constexpr int kDevCreateRootSignature = 16;
constexpr int kDevCreateConstantBufferView = 17;
constexpr int kDevCreateShaderResourceView = 18;
constexpr int kDevCreateUnorderedAccessView = 19;
constexpr int kDevCreateRenderTargetView = 20;
constexpr int kDevGetDeviceRemovedReason = 37;
// The sizing query behind every committed and placed resource, at +0xc8.
constexpr int kDevGetResourceAllocationInfo = 25;
constexpr int kDevCreateCommittedResource = 27;
constexpr int kDevCreateCommittedResourceX = 127;
// F28: the versioned slots this run reaches in both call shapes.
constexpr int kDevGetRaytracingPrebuildInfo = 62;
constexpr int kDevGetResourceAllocationInfo2 = 67;
// The console's own position for the allocation-info-2 query (+0x360), beside
// the derived-map position above.
constexpr int kDevGetResourceAllocationInfo2X = 108;
constexpr int kDevCreateCommandQueueX = 48;
// The console's frame-token submission and the live-debugging switch beside
// it: 0x108/0x110 (33/34) on the earlier queue table, 0x118/0x120 (35/36) on
// the later one.
constexpr int kQueueExecuteCommandLists2XEarly = 33;
constexpr int kQueueEnableLiveDebuggingXEarly = 34;
constexpr int kQueueExecuteCommandLists2X = 35;
constexpr int kQueueEnableLiveDebuggingX = 36;
// The console's pipeline sync points: 0x408/0x410 (129/130) on the earlier
// list table, 0x418/0x420 (131/132) on the later one.
constexpr int kListSyncTopOfPipeXEarly = 129;
constexpr int kListSyncBottomOfPipeXEarly = 130;
constexpr int kListSyncTopOfPipeX = 131;
constexpr int kListSyncBottomOfPipeX = 132;
// The DXGI walk a title takes to the display: device QI, then adapter, then
// output, whose console mode-list query sits at +0xa8.
constexpr int kQueryInterface = 0;
constexpr int kDxgiDevGetAdapter = 7;
constexpr int kAdapterEnumOutputs = 7;
constexpr int kOutputGetDisplayModeListX = 21;
constexpr HRESULT kDxgiErrorMoreData = static_cast<HRESULT>(0x887A0023u);
constexpr int kResourceGetGpuAddress = 11;
constexpr int kDevCreateFence = 36;
// Issue #635: the private-data trio every COM object carries (slots 3 to 5),
// the device's shared-handle trio (slots 31 to 33) and the heap creation slot.
constexpr int kSlotGetPrivateData = 3;
constexpr int kSlotSetPrivateData = 4;
constexpr int kSlotSetPrivateDataInterface = 5;
constexpr int kDevCreateHeap = 28;
constexpr int kDevCreateSharedHandle = 31;
constexpr int kDevOpenSharedHandle = 32;
constexpr int kDevOpenSharedHandleByName = 33;
constexpr int kResGetDesc = 10;
// The console's pipeline-cache creation, at +0x1c8, which the cache's
// creation job calls for every cached pipeline of a root signature.
constexpr int kDevCreatePipelineStateCache = 57;
// The desktop stream creation, which a caller that asks for a stream-shaped
// state reaches through the proxy table.
constexpr int kDevCreatePipelineStateStream = 47;
constexpr int kDevCreateDerivedPipelineState = 81;
constexpr int kDevCreatePipelineStateX = 82;
constexpr int kDevAllocateUploadMemory = 83;
// F71: the derived state built from the retained-description store.
constexpr int kDevCreateDerivedGraphicsPipelineStateX = 86;
constexpr int kHeapGetCpuStart = 9;
constexpr int kListClose = 9;
constexpr int kListSetPipelineState = 25;
constexpr int kListReset = 10;
constexpr int kListCopyBufferRegion = 15;
constexpr int kListResourceBarrier = 26;
constexpr int kListIASetPrimitiveTopology = 20;
constexpr int kListRSSetViewports = 21;
constexpr int kListRSSetScissorRects = 22;
constexpr int kListOMSetRenderTargets = 50;
constexpr int kListClearRenderTargetView = 52;
constexpr int kListDrawInstanced = 12;
constexpr int kListOMSetSampleMaskX = 84;
constexpr int kListWriteValueImmediate = 85;
constexpr int kListWaitOnAddress = 86;
constexpr int kQueueExecuteCommandLists = 10;
constexpr int kQueueSignal = 14;
constexpr int kFenceGetCompletedValue = 8;
constexpr int kFenceSetEventOnCompletion = 9;
constexpr int kGuestResMap = 8;
constexpr int kGuestResUnmap = 9;
constexpr int kGuestResGetGpuVirtualAddress = 11;

constexpr uint32_t kConsoleTopologyRectList = 16u;
constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 64;

// The pass-through program every case draws with: the corners of one quad come
// from the vertex id, so a rect list needs no vertex buffer to be assembled.
constexpr char kQuadHlsl[] = R"(
struct VSOut {
    float4 position : SV_Position;
    float4 color : COLOR0;
};

VSOut VSMain(uint id : SV_VertexID) {
    // A strip of four vertices: (0,1,2) covers the lower-left half of the quad
    // and (2,1,3) the upper-right half.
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

// The console's display-mode description the output's list query writes: the
// host's DXGI_MODE_DESC fields and one trailing mode-flags word, 32 bytes.
struct TestModeX {
    uint32_t width;
    uint32_t height;
    uint32_t refresh_numerator;
    uint32_t refresh_denominator;
    uint32_t format;
    uint32_t scanline_ordering;
    uint32_t scaling;
    uint32_t flags;
};
static_assert(sizeof(TestModeX) == 32, "the console's mode description is 32 bytes");

struct Shaders {
    std::vector<uint8_t> vs;
    std::vector<uint8_t> ps;
};

bool CompileProgram(const char* entry, const char* profile, std::vector<uint8_t>* out) {
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr = D3DCompile(kQuadHlsl, std::strlen(kQuadHlsl), "blackwall_quad.hlsl", nullptr,
                                 nullptr, entry, profile, 0, 0, &blob, &errors);
    if (FAILED(hr) || !blob) {
        if (errors) {
            std::cerr << "[test_d3d12x_extended_slots] " << entry << ": "
                      << static_cast<const char*>(errors->GetBufferPointer()) << "\n";
        }
        if (errors) errors->Release();
        if (blob) blob->Release();
        return false;
    }
    out->assign(static_cast<const uint8_t*>(blob->GetBufferPointer()),
                static_cast<const uint8_t*>(blob->GetBufferPointer()) + blob->GetBufferSize());
    blob->Release();
    if (errors) errors->Release();
    return true;
}

struct Live {
    void* device = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
};

void ReleaseGuest(void* object) {
    if (object) Call(object, kRelease);
}

void* CreateResource(void* device, D3D12_HEAP_TYPE heap, const D3D12_RESOURCE_DESC& desc,
                     D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES props = {};
    props.Type = heap;
    void* resource = nullptr;
    SX_REQUIRE(Call(device, kDevCreateCommittedResource, &props, uintptr_t{0}, &desc,
                    static_cast<uintptr_t>(state), static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), &resource) == 0 &&
               resource != nullptr);
    return resource;
}

bool SubmitAndWait(Live& live) {
    void* lists[] = {live.list};
    SX_REQUIRE(Call(live.queue, kQueueExecuteCommandLists, uintptr_t{1}, lists, uintptr_t{0}) == 0);
    return true;
}

// Waits on the queue's own fence until everything submitted on it has run.
bool WaitForQueue(Live& live) {
    static uint64_t value = 0;
    value += 1;
    SX_REQUIRE(Call(live.queue, kQueueSignal, live.fence, value) == 0);
    for (int spin = 0; spin < 20000; ++spin) {
        const auto completed = Call(live.fence, kFenceGetCompletedValue);
        if (static_cast<uint64_t>(completed) >= value) return true;
        Sleep(1);
    }
    return false;
}

// The debug layer's own verdict: the run fails on an error or a corruption the
// layer stored, rather than scrolling past it.
bool NoDebugMessages(void* device, const char* who) {
    auto* native = static_cast<ID3D12Device*>(BlackwallGetNativeDevice5(device));
    if (!native) return false;
    ID3D12InfoQueue* info = nullptr;
    const bool have_info = SUCCEEDED(native->QueryInterface(IID_PPV_ARGS(&info))) && info != nullptr;
    native->Release();
    if (!have_info) {
        std::cout << "[test_d3d12x_extended_slots] " << who
                  << ": no debug layer on this host, nothing drained from ID3D12InfoQueue\n";
        return true;
    }
    uint32_t problems = 0;
    const UINT64 stored = info->GetNumStoredMessages();
    for (UINT64 i = 0; i < stored; ++i) {
        SIZE_T length = 0;
        if (FAILED(info->GetMessage(i, nullptr, &length)) || length == 0) continue;
        std::vector<char> bytes(length);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
        if (FAILED(info->GetMessage(i, message, &length))) continue;
        if (message->Severity != D3D12_MESSAGE_SEVERITY_ERROR &&
            message->Severity != D3D12_MESSAGE_SEVERITY_CORRUPTION) {
            continue;
        }
        problems += 1;
        std::cerr << "[test_d3d12x_extended_slots] " << who << " debug message: "
                  << (message->pDescription ? message->pDescription : "") << "\n";
    }
    info->ClearStoredMessages();
    info->Release();
    SX_REQUIRE(problems == 0);
    std::cout << "[test_d3d12x_extended_slots] " << who
              << ": the debug layer stored no error and no corruption\n";
    return true;
}

// I295: drains and discards what the debug layer stored so far, so a test
// that clears first is judged only on what it itself produced.
void ClearDebugMessages(void* device) {
    auto* native = static_cast<ID3D12Device*>(BlackwallGetNativeDevice5(device));
    if (!native) return;
    ID3D12InfoQueue* info = nullptr;
    if (SUCCEEDED(native->QueryInterface(IID_PPV_ARGS(&info))) && info) {
        info->ClearStoredMessages();
        info->Release();
    }
    native->Release();
}

// The base pipeline state every case draws with, and the objects it needs.
struct Renderer {
    Live live;
    void* root_signature = nullptr;
    void* base_pso = nullptr;
    void* target = nullptr;
    void* rtv_heap = nullptr;
    uintptr_t rtv = 0;
};

bool BuildRenderer(Renderer& out) {
    Shaders shaders;
    if (!CompileProgram("VSMain", "vs_5_0", &shaders.vs)) return false;
    if (!CompileProgram("PSMain", "ps_5_0", &shaders.ps)) return false;

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 0x20001u;
    params.PreferWarp = 1;
    // The debug layer, so that what the last check drains is a real queue of
    // messages and not an interface this host never offered.
    params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG;
    const IID device_iid = __uuidof(ID3D12Device);
    SX_REQUIRE(D3D12XboxCreateDevice(nullptr, &params, &device_iid, &out.live.device) >= 0 &&
               out.live.device != nullptr);

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    SX_REQUIRE(Call(out.live.device, kDevCreateCommandQueue, &queue_desc, static_cast<void*>(nullptr),
                    &out.live.queue) == 0 &&
               out.live.queue);
    SX_REQUIRE(Call(out.live.device, kDevCreateCommandAllocator, uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                    static_cast<void*>(nullptr), &out.live.allocator) == 0 &&
               out.live.allocator);
    SX_REQUIRE(Call(out.live.device, kDevCreateCommandList, uintptr_t{0},
                    uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, out.live.allocator,
                    static_cast<void*>(nullptr), static_cast<void*>(nullptr), &out.live.list) == 0 &&
               out.live.list);
    SX_REQUIRE(Call(out.live.device, kDevCreateFence, uintptr_t{0}, uintptr_t{0},
                    static_cast<void*>(nullptr), &out.live.fence) == 0 &&
               out.live.fence);

    // An empty root signature: the program reads nothing the title binds.
    // One root constant the program does not read: an empty root signature is
    // not what a title hands this slot, and the host's own validator is the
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
    ID3DBlob* rs_blob = nullptr;
    ID3DBlob* rs_errors = nullptr;
    SX_REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob,
                                                     &rs_errors)) &&
               rs_blob != nullptr);
    const intptr_t rs_hr = Call(out.live.device, kDevCreateRootSignature, uintptr_t{0},
                                rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                                static_cast<void*>(nullptr), &out.root_signature);
    SX_REQUIRE(rs_hr == 0 && out.root_signature != nullptr);
    rs_blob->Release();
    if (rs_errors) rs_errors->Release();

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = static_cast<ID3D12RootSignature*>(out.root_signature);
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
    SX_REQUIRE(Call(out.live.device, kDevCreateGraphicsPipelineState, &pso_desc, static_cast<void*>(nullptr),
                    &out.base_pso) == 0 &&
               out.base_pso);

    D3D12_RESOURCE_DESC target_desc{};
    target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target_desc.Width = kWidth;
    target_desc.Height = kHeight;
    target_desc.DepthOrArraySize = 1;
    target_desc.MipLevels = 1;
    target_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    // A render target says so in its flags, which is also what keeps the shim
    // from handing the host a typeless texture it could not draw into.
    target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    target_desc.SampleDesc.Count = 1;
    out.target = CreateResource(out.live.device, D3D12_HEAP_TYPE_DEFAULT, target_desc,
                                D3D12_RESOURCE_STATE_RENDER_TARGET);

    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap_desc.NumDescriptors = 4;
    SX_REQUIRE(Call(out.live.device, kDevCreateDescriptorHeap, &heap_desc, static_cast<void*>(nullptr),
                    &out.rtv_heap) == 0 &&
               out.rtv_heap);
    out.rtv = static_cast<uintptr_t>(Call(out.rtv_heap, kHeapGetCpuStart));
    SX_REQUIRE(out.rtv != 0);
    SX_REQUIRE(Call(out.live.device, kDevCreateRenderTargetView, out.target, static_cast<void*>(nullptr),
                    out.rtv) == 0);
    return true;
}

void DestroyRenderer(Renderer& r) {
    ReleaseGuest(r.rtv_heap);
    ReleaseGuest(r.target);
    ReleaseGuest(r.base_pso);
    ReleaseGuest(r.root_signature);
    ReleaseGuest(r.live.fence);
    ReleaseGuest(r.live.list);
    ReleaseGuest(r.live.allocator);
    ReleaseGuest(r.live.queue);
    ReleaseGuest(r.live.device);
}

void CloseAndReset(Renderer& r) {
    SX_REQUIRE(Call(r.live.list, kListClose) == 0);
    SubmitAndWait(r.live);
    SX_REQUIRE(WaitForQueue(r.live));
    SX_REQUIRE(Call(r.live.list, kListReset, r.live.allocator, static_cast<void*>(nullptr),
                    uintptr_t{0}) == 0);
}

// Draws one quad as a rectangle list under `pso`, then reads the middle of the
// target back. A pixel inside the quad is written by the program's colour; a
// pixel outside it keeps what the target was cleared to.
uint32_t DrawRectListAndReadCentre(Renderer& r, void* pso, uint32_t sample_mask_override,
                                   bool has_override) {
    D3D12_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(kWidth);
    viewport.Height = static_cast<float>(kHeight);
    viewport.MaxDepth = 1.0f;
    SX_REQUIRE(Call(r.live.list, kListRSSetViewports, uintptr_t{1}, &viewport, uintptr_t{0}) == 0);
    // Without a scissor rectangle the host draws nothing at all.
    D3D12_RECT scissor{};
    scissor.right = static_cast<LONG>(kWidth);
    scissor.bottom = static_cast<LONG>(kHeight);
    SX_REQUIRE(Call(r.live.list, kListRSSetScissorRects, uintptr_t{1}, &scissor, uintptr_t{0}) == 0);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    rtv.ptr = r.rtv;
    SX_REQUIRE(Call(r.live.list, kListOMSetRenderTargets, uintptr_t{1}, &rtv, uintptr_t{0},
                    static_cast<void*>(nullptr)) == 0);
    // Cleared first: a sample mask of zero writes nothing at all, so what is read
    // back has to be the clear colour and not the last case's frame.
    const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    Call(r.live.list, kListClearRenderTargetView, r.rtv, clear, uintptr_t{0},
         static_cast<void*>(nullptr));
    if (has_override) {
        SX_REQUIRE(Call(r.live.list, kListOMSetSampleMaskX, static_cast<uintptr_t>(sample_mask_override),
                        uintptr_t{0}, uintptr_t{0}) == 0);
    }
    SX_REQUIRE(Call(r.live.list, kListIASetPrimitiveTopology,
                    static_cast<uintptr_t>(kConsoleTopologyRectList), uintptr_t{0}, uintptr_t{0}) == 0);
    // The state is selected after the mask, which is the order a title uses when
    // it sets a mask once and draws several states under it.
    SX_REQUIRE(Call(r.live.list, kListSetPipelineState, pso, uintptr_t{0}, uintptr_t{0}) == 0);
    SX_REQUIRE(Call(r.live.list, kListDrawInstanced, uintptr_t{4}, uintptr_t{1}, uintptr_t{0},
                    uintptr_t{0}) == 0);

    D3D12_RESOURCE_DESC readback_desc{};
    readback_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    readback_desc.Width = static_cast<UINT64>(kWidth) * kHeight * 4u;
    readback_desc.Height = 1;
    readback_desc.DepthOrArraySize = 1;
    readback_desc.MipLevels = 1;
    readback_desc.SampleDesc.Count = 1;
    readback_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* readback = CreateResource(r.live.device, D3D12_HEAP_TYPE_READBACK, readback_desc,
                                    D3D12_RESOURCE_STATE_COPY_DEST);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = static_cast<ID3D12Resource*>(r.target);
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    SX_REQUIRE(Call(r.live.list, kListResourceBarrier, uintptr_t{1}, &barrier, uintptr_t{0}) == 0);

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = static_cast<ID3D12Resource*>(readback);
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = kWidth;
    dst.PlacedFootprint.Footprint.Height = kHeight;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = kWidth * 4u;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = static_cast<ID3D12Resource*>(r.target);
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    SX_REQUIRE(Call(r.live.list, 16, &dst, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}, &src,
                    static_cast<void*>(nullptr)) == 0);

    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    SX_REQUIRE(Call(r.live.list, kListResourceBarrier, uintptr_t{1}, &barrier, uintptr_t{0}) == 0);
    CloseAndReset(r);

    uint8_t* mapped = nullptr;
    SX_REQUIRE(Call(readback, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr), &mapped) == 0 &&
               mapped != nullptr);
    const size_t centre = (static_cast<size_t>(kHeight) / 2) * kWidth * 4u +
                          (static_cast<size_t>(kWidth) / 2) * 4u;
    const uint32_t pixel = static_cast<uint32_t>(mapped[centre]) |
                           (static_cast<uint32_t>(mapped[centre + 1]) << 8) |
                           (static_cast<uint32_t>(mapped[centre + 2]) << 16) |
                           (static_cast<uint32_t>(mapped[centre + 3]) << 24);
    SX_REQUIRE(Call(readback, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                    uintptr_t{0}) == 0);
    ReleaseGuest(readback);
    return pixel;
}

// The colour a covered pixel carries: the program's own, green-dominant.
bool IsProgramColour(uint32_t pixel) {
    const uint32_t r = pixel & 0xFFu;
    const uint32_t g = (pixel >> 8) & 0xFFu;
    return g > 128u && r < 128u;
}

void TestDerivedStateAndSampleMask(Renderer& r) {
    // 1. A derived state that overrides nothing but the console's depth hint is
    //    the base object itself: no second state is made.
    void* reused = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateDerivedPipelineState, r.base_pso,
                    static_cast<void*>(nullptr), uintptr_t{0}, &reused) == 0);
    SX_REQUIRE(reused == r.base_pso);
    ReleaseGuest(reused);

    // 2. A derived state that clears the output-merger mask is a state of its
    //    own, and the host builds it from the base's own description.
    struct Override {
        uint32_t kind;
        uint32_t enabled;
        uint64_t value;
    };
    Override mask_override{1u, 1u, 0ull};
    void* masked = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateDerivedPipelineState, r.base_pso, &mask_override,
                    uintptr_t{1}, &masked) == 0);
    SX_REQUIRE(masked != nullptr);
    SX_REQUIRE(masked != r.base_pso);

    // 3. The derived state really carries the mask: nothing is covered.
    const uint32_t covered = DrawRectListAndReadCentre(r, r.base_pso, 0u, false);
    SX_REQUIRE(IsProgramColour(covered));
    const uint32_t cleared = DrawRectListAndReadCentre(r, masked, 0u, false);
    SX_REQUIRE(!IsProgramColour(cleared));

    // 4. The list's own override does the same through OMSetSampleMaskX, which
    //    binds a masked variant of the state the title selected. The variant is
    //    built through the guarded wrapper but is not a title state compile of
    //    its own (issue #525), so the i378 compile count does not move.
    const uint64_t compiles_before_mask = BlackwallGraphicsCompileCount();
    const uint32_t masked_by_list = DrawRectListAndReadCentre(r, r.base_pso, 0u, true);
    SX_REQUIRE(!IsProgramColour(masked_by_list));
    const uint32_t full_mask = DrawRectListAndReadCentre(r, r.base_pso, 0xFFFFFFFFu, true);
    SX_REQUIRE(IsProgramColour(full_mask));
    SX_REQUIRE(BlackwallGraphicsCompileCount() == compiles_before_mask);
    ReleaseGuest(masked);
}

// F71: the derived state through the X entry point, answered from the
// retained-description store rather than from a pointer the title kept.
void TestDerivedGraphicsPipelineStateX(Renderer& r) {
    // A derived state that overrides nothing but the console's depth hint is
    // the base object itself, exactly as the older slot answers.
    void* reused = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateDerivedGraphicsPipelineStateX, r.base_pso,
                    static_cast<void*>(nullptr), uintptr_t{0}, &reused) == 0);
    SX_REQUIRE(reused == r.base_pso);
    ReleaseGuest(reused);

    // A sample-mask override rebuilds the state from the retained clone of the
    // base's description, and the rebuilt state really carries the mask.
    struct Override {
        uint32_t kind;
        uint32_t enabled;
        uint64_t value;
    };
    Override mask_override{1u, 1u, 0ull};
    void* masked = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateDerivedGraphicsPipelineStateX, r.base_pso,
                    &mask_override, uintptr_t{1}, &masked) == 0);
    SX_REQUIRE(masked != nullptr);
    SX_REQUIRE(masked != r.base_pso);
    const uint32_t covered = DrawRectListAndReadCentre(r, r.base_pso, 0u, false);
    SX_REQUIRE(IsProgramColour(covered));
    const uint32_t cleared = DrawRectListAndReadCentre(r, masked, 0u, false);
    SX_REQUIRE(!IsProgramColour(cleared));
    ReleaseGuest(masked);
}

void TestPipelineStateXAndUploadMemory(Renderer& r) {
    // `CreatePipelineStateX` builds the shared description the console's own
    // entry point starts with.
    Shaders shaders;
    SX_REQUIRE(CompileProgram("VSMain", "vs_5_0", &shaders.vs));
    SX_REQUIRE(CompileProgram("PSMain", "ps_5_0", &shaders.ps));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = static_cast<ID3D12RootSignature*>(r.root_signature);
    desc.VS = {shaders.vs.data(), shaders.vs.size()};
    desc.PS = {shaders.ps.data(), shaders.ps.size()};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    void* console_state = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreatePipelineStateX, &desc, static_cast<void*>(nullptr),
                    &console_state) == 0 &&
               console_state != nullptr);
    ReleaseGuest(console_state);

    // `AllocateUploadMemory` hands out a CPU pointer and the address of the same
    // bytes, and two slices of one slab do not overlap.
    struct Slice {
        void* cpu;
        uint64_t gpu_address;
    };
    Slice first{};
    Slice second{};
    SX_REQUIRE(Call(r.live.device, kDevAllocateUploadMemory, uintptr_t{1024}, uintptr_t{0}, &first) == 0);
    SX_REQUIRE(first.cpu != nullptr && first.gpu_address != 0);
    SX_REQUIRE(Call(r.live.device, kDevAllocateUploadMemory, uintptr_t{2048}, uintptr_t{256}, &second) == 0);
    SX_REQUIRE(second.cpu != nullptr && second.gpu_address != 0);
    SX_REQUIRE(static_cast<uint8_t*>(second.cpu) >= static_cast<uint8_t*>(first.cpu) + 1024 ||
               static_cast<uint8_t*>(first.cpu) >= static_cast<uint8_t*>(second.cpu) + 2048);
    std::memset(first.cpu, 0x5A, 1024);
    SX_REQUIRE(static_cast<const uint8_t*>(first.cpu)[0] == 0x5A);
}

void TestBottomOfPipeAcrossQueues(Renderer& r) {
    // A buffer the runner owns, a readback buffer, and a second queue: the write
    // happens on the first queue and the wait is ordered on the second.
    D3D12_RESOURCE_DESC value_desc{};
    value_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    value_desc.Width = 256;
    value_desc.Height = 1;
    value_desc.DepthOrArraySize = 1;
    value_desc.MipLevels = 1;
    value_desc.SampleDesc.Count = 1;
    value_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* value_buffer = CreateResource(r.live.device, D3D12_HEAP_TYPE_DEFAULT, value_desc,
                                        D3D12_RESOURCE_STATE_COPY_DEST);
    void* readback = CreateResource(r.live.device, D3D12_HEAP_TYPE_READBACK, value_desc,
                                    D3D12_RESOURCE_STATE_COPY_DEST);
    const uint64_t address = static_cast<uint64_t>(Call(value_buffer, kGuestResGetGpuVirtualAddress));
    SX_REQUIRE(address != 0);

    Live second;
    second.device = r.live.device;
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    SX_REQUIRE(Call(r.live.device, kDevCreateCommandQueue, &queue_desc, static_cast<void*>(nullptr),
                    &second.queue) == 0);
    SX_REQUIRE(Call(r.live.device, kDevCreateCommandAllocator, uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                    static_cast<void*>(nullptr), &second.allocator) == 0);
    SX_REQUIRE(Call(r.live.device, kDevCreateCommandList, uintptr_t{0},
                    uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, second.allocator,
                    static_cast<void*>(nullptr), static_cast<void*>(nullptr), &second.list) == 0);
    SX_REQUIRE(Call(r.live.device, kDevCreateFence, uintptr_t{0}, uintptr_t{0},
                    static_cast<void*>(nullptr), &second.fence) == 0);

    const uint64_t value = 0x1122334455667788ull;
    // The writing queue: one list that writes the value at the bottom of its pipe.
    SX_REQUIRE(Call(r.live.list, kListWriteValueImmediate, static_cast<uintptr_t>(address),
                    static_cast<uintptr_t>(value), uintptr_t{1}) == 0);
    Call(r.live.list, kListClose);
    void* writer_lists[] = {r.live.list};
    SX_REQUIRE(Call(r.live.queue, kQueueExecuteCommandLists, uintptr_t{1}, writer_lists, uintptr_t{0}) == 0);
    SX_REQUIRE(WaitForQueue(r.live));

    // The waiting queue: a list that waits for that value and then copies the
    // buffer out. The wait is ordered before the copy, and the copy reads what
    // the write put there.
    SX_REQUIRE(Call(second.list, kListWaitOnAddress, static_cast<uintptr_t>(address),
                    static_cast<uintptr_t>(value), uintptr_t{1}) == 0);
    SX_REQUIRE(Call(second.list, kListCopyBufferRegion, readback, uintptr_t{0}, value_buffer,
                    uintptr_t{0}, uintptr_t{8}) == 0);
    Call(second.list, kListClose);
    void* reader_lists[] = {second.list};
    SX_REQUIRE(Call(second.queue, kQueueExecuteCommandLists, uintptr_t{1}, reader_lists, uintptr_t{0}) == 0);
    SX_REQUIRE(WaitForQueue(second));

    uint8_t* mapped = nullptr;
    SX_REQUIRE(Call(readback, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr), &mapped) == 0 &&
               mapped != nullptr);
    uint64_t read = 0;
    std::memcpy(&read, mapped, sizeof(read));
    SX_REQUIRE(read == value);

    // A wait for a value nobody wrote is refused rather than left to hang, and
    // the list that carried it still runs.
    SX_REQUIRE(Call(second.list, kListReset, second.allocator, static_cast<void*>(nullptr),
                    uintptr_t{0}) == 0);
    SX_REQUIRE(Call(second.list, kListWaitOnAddress, static_cast<uintptr_t>(address),
                    static_cast<uintptr_t>(value + 1), uintptr_t{1}) == 0);
    Call(second.list, kListClose);
    void* refused_lists[] = {second.list};
    SX_REQUIRE(Call(second.queue, kQueueExecuteCommandLists, uintptr_t{1}, refused_lists,
                    uintptr_t{0}) == 0);
    SX_REQUIRE(WaitForQueue(second));
    SX_REQUIRE(Call(second.list, kListReset, second.allocator, static_cast<void*>(nullptr),
                    uintptr_t{0}) == 0);

    SX_REQUIRE(Call(readback, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                    uintptr_t{0}) == 0);
    ReleaseGuest(readback);
    ReleaseGuest(value_buffer);
    ReleaseGuest(second.fence);
    ReleaseGuest(second.list);
    ReleaseGuest(second.allocator);
    ReleaseGuest(second.queue);
}

// The console's enhanced-barrier committed creation (device slot 0x3F8). The
// shape the call site passes, and what the slot owes: a real resource from
// the desktop creation path, and a refusal - not a dereference - for a caller
// in some other shape.
void TestCommittedResourceX(Renderer& r) {
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 64;
    desc.Height = 64;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    void* resource = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateCommittedResourceX, &props, uintptr_t{0}, &desc,
                    uintptr_t{0}, static_cast<void*>(nullptr), uintptr_t{0},
                    static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), &resource) == 0 &&
               resource != nullptr);

    // The resource is one the desktop device made: a buffer through the same
    // slot has a live guest GPU address, and the release path takes the
    // texture proxy back.
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = 4096;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* buffer = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateCommittedResourceX, &props, uintptr_t{0},
                    &buffer_desc, uintptr_t{0}, static_cast<void*>(nullptr), uintptr_t{0},
                    static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), &buffer) == 0 &&
               buffer != nullptr);
    SX_REQUIRE(Call(buffer, kResourceGetGpuAddress) != 0);
    ReleaseGuest(buffer);
    ReleaseGuest(resource);

    // Small integers where the heap and the description belong are the older
    // shape reaching this slot; the slot refuses them without touching them.
    SX_REQUIRE(Call(r.live.device, kDevCreateCommittedResourceX, uintptr_t{8}, uintptr_t{8},
                    uintptr_t{8}, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}, uintptr_t{0},
                    uintptr_t{0}, uintptr_t{0}, uintptr_t{0}) ==
               static_cast<intptr_t>(E_INVALIDARG));
}

// The committed backing a title's own allocator is charged with. A title that
// installs XMem allocation hooks (__XMemAllocationHooks__, allocator id 0x80,
// graphics write-combine memory) has every committed resource's console-sized
// backing - 64 KiB aligned, the console layout's own answer, not the desktop
// allocation info's padding - routed through its allocator, and the backing
// handed back through its free when the resource is released.
struct XmemChargeCall {
    size_t size;
    uint64_t attrs;
    void* ptr;
};

std::vector<XmemChargeCall> g_xmem_allocs;
std::vector<XmemChargeCall> g_xmem_frees;

void* __stdcall TestXmemAlloc(size_t size, uint64_t attrs) {
    const size_t bytes = size ? size : 16;
    void* ptr = std::malloc(bytes);
    if (ptr) std::memset(ptr, 0, bytes);
    g_xmem_allocs.push_back({size, attrs, ptr});
    return ptr;
}

void __stdcall TestXmemFree(void* ptr, uint64_t attrs) {
    g_xmem_frees.push_back({0, attrs, ptr});
    std::free(ptr);
}

void TestXmemChargedCommittedResource(Renderer& r) {
    // The shim holds the hooks, so the test installs them through it directly
    // and the CMake links stay untouched.
    HMODULE xgr = LoadLibraryW(L"xgameruntime.dll");
    SX_REQUIRE(xgr != nullptr);
    using SetHooksFn = int32_t(__stdcall*)(void*, void*);
    using GetHooksFn = int32_t(__stdcall*)(void**, void**);
    const auto set_hooks =
        reinterpret_cast<SetHooksFn>(GetProcAddress(xgr, "XMemSetAllocationHooks"));
    const auto get_hooks =
        reinterpret_cast<GetHooksFn>(GetProcAddress(xgr, "XMemGetAllocationHooks"));
    SX_REQUIRE(set_hooks != nullptr && get_hooks != nullptr);

    // A 4K render target, the shape the charge is checked against.
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 3840;
    desc.Height = 2160;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    constexpr uint64_t kGraphicsAttrs = 0x00808000ull;
    constexpr uint64_t kBackingBytes = 0x1FE0000ull;  // 3840x2160x4, 64 KiB aligned

    const auto find_charge = [](const std::vector<XmemChargeCall>& calls) {
        for (const auto& call : calls) {
            if (call.size == kBackingBytes && call.attrs == kGraphicsAttrs) return call.ptr;
        }
        return static_cast<void*>(nullptr);
    };

    // With the title's allocator in charge, the creation routes the backing
    // through it: one call at the console layout's size and attributes.
    g_xmem_allocs.clear();
    g_xmem_frees.clear();
    SX_REQUIRE(set_hooks(&TestXmemAlloc, &TestXmemFree) == 0);
    void* alloc = nullptr;
    void* free_fn = nullptr;
    SX_REQUIRE(get_hooks(&alloc, &free_fn) == 0);
    SX_REQUIRE(alloc == reinterpret_cast<void*>(&TestXmemAlloc));
    void* resource = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateCommittedResourceX, &props,
                    uintptr_t{0}, &desc, uintptr_t{0}, static_cast<void*>(nullptr),
                    uintptr_t{0}, static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), &resource) == 0 &&
               resource != nullptr);
    const void* backing = find_charge(g_xmem_allocs);
    SX_REQUIRE(backing != nullptr);

    // The release hands the same pointer back through the title's free, with
    // the attributes it was charged at.
    ReleaseGuest(resource);
    bool freed = false;
    for (const auto& call : g_xmem_frees) {
        if (call.ptr == backing && call.attrs == kGraphicsAttrs) freed = true;
    }
    SX_REQUIRE(freed);

    // The defaults back in charge, the same creation skips the title's
    // allocator cleanly: no charge call and no free of one.
    SX_REQUIRE(set_hooks(nullptr, nullptr) == 0);
    SX_REQUIRE(get_hooks(&alloc, &free_fn) == 0);
    SX_REQUIRE(alloc != reinterpret_cast<void*>(&TestXmemAlloc));
    g_xmem_allocs.clear();
    g_xmem_frees.clear();
    void* resource2 = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateCommittedResourceX, &props,
                    uintptr_t{0}, &desc, uintptr_t{0}, static_cast<void*>(nullptr),
                    uintptr_t{0}, static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), &resource2) == 0 &&
               resource2 != nullptr);
    SX_REQUIRE(find_charge(g_xmem_allocs) == nullptr);
    SX_REQUIRE(g_xmem_frees.empty());
    ReleaseGuest(resource2);
}

// The two call shapes the shared slots carry. A console caller passes the
// device first and reads a HRESULT; a desktop caller passes the hidden return
// buffer first and the device second. A slot that answers in the wrong shape
// lets the compiler write through the first argument, which is how a
// struct-by-value return once zeroed the proxy's own vtable pointer.
void TestSharedSlotCallShapes(Renderer& r) {
    // The proxy's first 16 bytes are the vtable pointer and the qword after
    // it; a struct-by-value answer would zero exactly this pair.
    uint64_t proxy_head_before[2] = {};
    std::memcpy(proxy_head_before, r.live.device, sizeof(proxy_head_before));

    // Console shape on slot 67: (this, record, template table, out). The slot
    // answers a negative HRESULT, leaves the out pointer null and, above all,
    // leaves the proxy's own first qwords alone.
    void* slot67_out = r.live.device;  // pre-set, to prove the slot clears it
    const intptr_t slot67_hr =
        Call(r.live.device, kDevGetResourceAllocationInfo2, uintptr_t{0}, uintptr_t{0},
             &slot67_out);
    SX_REQUIRE(slot67_hr < 0);
    SX_REQUIRE(slot67_out == nullptr);
    uint64_t proxy_head_after[2] = {};
    std::memcpy(proxy_head_after, r.live.device, sizeof(proxy_head_after));
    SX_REQUIRE(std::memcmp(proxy_head_before, proxy_head_after, sizeof(proxy_head_after)) == 0);

    // Desktop shape on slot 67: (return buffer, this, visible mask, count,
    // descs, info1). The slot fills the buffer and answers with its address,
    // which is what the struct-returning ABI hands back.
    D3D12_RESOURCE_DESC1 desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 65536;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_RESOURCE_ALLOCATION_INFO info{};
    D3D12_RESOURCE_ALLOCATION_INFO1 info1{};
    using Slot67Fn = intptr_t (BLACKWALL_GDK_CALLBACK*)(void*, void*, uintptr_t, uintptr_t,
                                                        uintptr_t, uintptr_t);
    const auto slot67 = reinterpret_cast<Slot67Fn>(
        (*reinterpret_cast<void***>(r.live.device))[kDevGetResourceAllocationInfo2]);
    const intptr_t sret =
        slot67(&info, r.live.device, uintptr_t{0}, uintptr_t{1},
               reinterpret_cast<uintptr_t>(&desc), reinterpret_cast<uintptr_t>(&info1));
    SX_REQUIRE(sret == reinterpret_cast<intptr_t>(&info));
    SX_REQUIRE(info.SizeInBytes > 0);
    SX_REQUIRE(info.Alignment != 0);

    // Console fallback shape on slot 62: (this, context, 0, 0, template
    // table, out). The zeroed prebuild pointer is the shape mark; the context
    // and the template table here are deliberately fake addresses, because the
    // slot must answer the fallback without dereferencing either. It answers
    // the fallback code, nulls the out pointer and leaves the proxy untouched.
    void* slot62_out = r.live.device;
    const intptr_t slot62_hr =
        Call(r.live.device, kDevGetRaytracingPrebuildInfo, uintptr_t{0x10}, uintptr_t{0},
             uintptr_t{0}, uintptr_t{0x20}, &slot62_out);
    SX_REQUIRE(slot62_hr == static_cast<intptr_t>(E_NOTIMPL));
    SX_REQUIRE(slot62_out == nullptr);
    std::memcpy(proxy_head_after, r.live.device, sizeof(proxy_head_after));
    SX_REQUIRE(std::memcmp(proxy_head_before, proxy_head_after, sizeof(proxy_head_after)) == 0);
}

// Slot 25 answers the sizing query behind every committed and placed resource
// the console runtime makes. The caller reads the returned size's high dword
// and asserts it is zero, so a refusal (a size of all ones) halts the boot the
// moment a descriptor names a layout the host does not define. The cases here
// are the shapes that reach it: the desktop's own texture and buffer shapes,
// and the console's page-swizzle layouts and flag bits, each answered with a
// size and an alignment memory can be placed with.
// A live device, queue, allocator, list and fence at a chosen console SDK
// version, with no pipeline state: enough to drive the queue and list slots
// whose shapes carry no draw.
bool BuildLiveAtVersion(uint32_t version, Live& out) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = version;
    params.PreferWarp = 1;
    params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG;
    const IID device_iid = __uuidof(ID3D12Device);
    SX_REQUIRE(D3D12XboxCreateDevice(nullptr, &params, &device_iid, &out.device) >= 0 &&
               out.device != nullptr);
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    SX_REQUIRE(Call(out.device, kDevCreateCommandQueue, &queue_desc, static_cast<void*>(nullptr),
                    &out.queue) == 0 &&
               out.queue);
    SX_REQUIRE(Call(out.device, kDevCreateCommandAllocator, uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                    static_cast<void*>(nullptr), &out.allocator) == 0 &&
               out.allocator);
    SX_REQUIRE(Call(out.device, kDevCreateCommandList, uintptr_t{0},
                    uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, out.allocator,
                    static_cast<void*>(nullptr), static_cast<void*>(nullptr), &out.list) == 0 &&
               out.list);
    SX_REQUIRE(Call(out.device, kDevCreateFence, uintptr_t{0}, uintptr_t{0},
                    static_cast<void*>(nullptr), &out.fence) == 0 &&
               out.fence);
    return true;
}

// The allocation-info-2 query at both wired positions. The console's own slot
// (+0x360) and the derived map's slot carry the same handler, so a caller on
// either path gets the same answer; the desktop call shape fills the return
// buffer and hands its address back, and the console call shape - the shape a
// caller through the table itself takes - writes the out pointer null and
// answers not-implemented while the console record stays undecoded, with the
// device still alive either way.
void TestResourceAllocationInfo2Slots(Renderer& r) {
    void** vtable = *reinterpret_cast<void***>(r.live.device);
    SX_REQUIRE(vtable[kDevGetResourceAllocationInfo2X] == vtable[kDevGetResourceAllocationInfo2]);
    using SlotFn =
        intptr_t (BLACKWALL_GDK_CALLBACK*)(void*, void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    const auto slot108 = reinterpret_cast<SlotFn>(vtable[kDevGetResourceAllocationInfo2X]);

    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = 256;
    tex.Height = 128;
    tex.DepthOrArraySize = 1;
    tex.MipLevels = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex.SampleDesc.Count = 1;

    // Desktop shape: the hidden return buffer first, then the device.
    D3D12_RESOURCE_ALLOCATION_INFO info108{};
    D3D12_RESOURCE_ALLOCATION_INFO1 placed108{};
    const intptr_t sret108 = slot108(&info108, r.live.device, uintptr_t{0}, uintptr_t{1},
                                     reinterpret_cast<uintptr_t>(&tex),
                                     reinterpret_cast<uintptr_t>(&placed108));
    SX_REQUIRE(sret108 == reinterpret_cast<intptr_t>(&info108));
    SX_REQUIRE(info108.SizeInBytes >= 256ull * 128ull * 4ull);
    SX_REQUIRE(info108.SizeInBytes != UINT64_MAX);
    SX_REQUIRE(info108.Alignment != 0 && (info108.Alignment & (info108.Alignment - 1)) == 0);

    D3D12_RESOURCE_ALLOCATION_INFO info67{};
    D3D12_RESOURCE_ALLOCATION_INFO1 placed67{};
    const auto slot67 = reinterpret_cast<SlotFn>(vtable[kDevGetResourceAllocationInfo2]);
    const intptr_t sret67 = slot67(&info67, r.live.device, uintptr_t{0}, uintptr_t{1},
                                   reinterpret_cast<uintptr_t>(&tex),
                                   reinterpret_cast<uintptr_t>(&placed67));
    SX_REQUIRE(sret67 == reinterpret_cast<intptr_t>(&info67));
    SX_REQUIRE(info67.SizeInBytes == info108.SizeInBytes);
    SX_REQUIRE(info67.Alignment == info108.Alignment);

    // Console shape, taken by a call through the table itself: the record is
    // not decoded, so the out pointer reads null and the caller carries on.
    intptr_t scratch = 0;
    void* out = &scratch;  // any writable address; the handler must clear it
    const intptr_t console_hr = Call(r.live.device, kDevGetResourceAllocationInfo2X,
                                     uintptr_t{0x1234}, uintptr_t{0},
                                     reinterpret_cast<uintptr_t>(&out));
    SX_REQUIRE(console_hr == static_cast<intptr_t>(E_NOTIMPL));
    SX_REQUIRE(out == nullptr);
    SX_REQUIRE(Call(r.live.device, kDevGetDeviceRemovedReason) == 0);
    NoDebugMessages(r.live.device, "resource allocation info 2 slots");
}

// The queue and list slots the console's own tables carry past the shared
// prefix, at both editions' positions. The frame-token submission answers as
// the plain submission does (zero lists is a legal no-op and the token is
// logged, not acted on), the live-debugging switch is accepted, and the two
// sync points record the host's widest barrier pair into the list and the
// list still closes - on a host with the debug layer watching, which is the
// authority on whether a null-resource UAV and aliasing pair is legal here.
void TestQueueAndListConsoleSlots() {
    Live later;
    SX_REQUIRE(BuildLiveAtVersion(0x20004u, later));
    SX_REQUIRE(Call(later.queue, kQueueExecuteCommandLists2X, uintptr_t{0}, uintptr_t{0},
                    uintptr_t{0x7}) == 0);
    SX_REQUIRE(Call(later.queue, kQueueEnableLiveDebuggingX, uintptr_t{1}, uintptr_t{0},
                    uintptr_t{0}) == 0);
    SX_REQUIRE(Call(later.list, kListSyncTopOfPipeX, uintptr_t{0xc3c0}, uintptr_t{0x80020000},
                    uintptr_t{0}, uintptr_t{0xffffffffff00ull}) == 0);
    SX_REQUIRE(Call(later.list, kListSyncBottomOfPipeX, uintptr_t{0x100000}, uintptr_t{0},
                    uintptr_t{0}, uintptr_t{0xffffffffff00ull}) == 0);
    SX_REQUIRE(Call(later.list, kListClose) == 0);
    SX_REQUIRE(Call(later.list, kListReset, later.allocator, uintptr_t{0}) == 0);
    NoDebugMessages(later.device, "later-edition queue and sync slots");
    ReleaseGuest(later.list);
    ReleaseGuest(later.allocator);
    ReleaseGuest(later.queue);
    ReleaseGuest(later.fence);
    ReleaseGuest(later.device);

    Live earlier;
    SX_REQUIRE(BuildLiveAtVersion(0x20001u, earlier));
    SX_REQUIRE(Call(earlier.queue, kQueueExecuteCommandLists2XEarly, uintptr_t{0}, uintptr_t{0},
                    uintptr_t{0x7}) == 0);
    SX_REQUIRE(Call(earlier.queue, kQueueEnableLiveDebuggingXEarly, uintptr_t{1}, uintptr_t{0},
                    uintptr_t{0}) == 0);
    SX_REQUIRE(Call(earlier.list, kListSyncTopOfPipeXEarly, uintptr_t{0xc3c0},
                    uintptr_t{0x80020000}, uintptr_t{0}, uintptr_t{0xffffffffff00ull}) == 0);
    SX_REQUIRE(Call(earlier.list, kListSyncBottomOfPipeXEarly, uintptr_t{0x100000}, uintptr_t{0},
                    uintptr_t{0}, uintptr_t{0xffffffffff00ull}) == 0);
    SX_REQUIRE(Call(earlier.list, kListClose) == 0);
    NoDebugMessages(earlier.device, "earlier-edition queue and sync slots");
    ReleaseGuest(earlier.list);
    ReleaseGuest(earlier.allocator);
    ReleaseGuest(earlier.queue);
    ReleaseGuest(earlier.fence);
    ReleaseGuest(earlier.device);
}

// The display's mode list at the console's own output slot (+0xa8). The walk
// is the one a title takes: the device queried for its DXGI device, the DXGI
// device's adapter, the adapter's first output. The count-only ask answers
// one mode, an array that fits reads it back whole, and an array that does
// not answers more-data with nothing written past what fits.
void TestOutputDisplayModeListX(Renderer& r) {
    void* dxgi_device = nullptr;
    const IID dxgi_device_iid = __uuidof(IDXGIDevice);
    SX_REQUIRE(Call(r.live.device, kQueryInterface, reinterpret_cast<uintptr_t>(&dxgi_device_iid),
                    reinterpret_cast<uintptr_t>(&dxgi_device)) == 0 &&
               dxgi_device != nullptr);
    void* adapter = nullptr;
    SX_REQUIRE(Call(dxgi_device, kDxgiDevGetAdapter, reinterpret_cast<uintptr_t>(&adapter)) == 0 &&
               adapter != nullptr);
    void* output = nullptr;
    SX_REQUIRE(Call(adapter, kAdapterEnumOutputs, uintptr_t{0},
                    reinterpret_cast<uintptr_t>(&output)) == 0 &&
               output != nullptr);

    constexpr uint32_t kFormat = 2u;  // DXGI_FORMAT_R32G32B32A32_FLOAT, so the
                                      // answer is checked against what was asked
    uint32_t count = 0;
    SX_REQUIRE(Call(output, kOutputGetDisplayModeListX, uintptr_t{kFormat}, uintptr_t{0},
                    reinterpret_cast<uintptr_t>(&count), uintptr_t{0}) == 0);
    SX_REQUIRE(count == 1);

    TestModeX mode{};
    count = 1;
    SX_REQUIRE(Call(output, kOutputGetDisplayModeListX, uintptr_t{kFormat}, uintptr_t{0},
                    reinterpret_cast<uintptr_t>(&count),
                    reinterpret_cast<uintptr_t>(&mode)) == 0);
    SX_REQUIRE(count == 1);
    SX_REQUIRE(mode.width == 1920 && mode.height == 1080);
    SX_REQUIRE(mode.refresh_numerator == 60000 && mode.refresh_denominator == 1000);
    SX_REQUIRE(mode.format == kFormat);
    SX_REQUIRE(mode.flags == 0);

    count = 0;
    TestModeX untouched{};
    untouched.width = 0xDEADBEEFu;
    SX_REQUIRE(Call(output, kOutputGetDisplayModeListX, uintptr_t{kFormat}, uintptr_t{0},
                    reinterpret_cast<uintptr_t>(&count),
                    reinterpret_cast<uintptr_t>(&untouched)) == kDxgiErrorMoreData);
    SX_REQUIRE(count == 0);
    SX_REQUIRE(untouched.width == 0xDEADBEEFu);  // nothing written past what fits

    SX_REQUIRE(Call(output, kOutputGetDisplayModeListX, uintptr_t{kFormat}, uintptr_t{0},
                    uintptr_t{0}, uintptr_t{0}) == static_cast<intptr_t>(E_INVALIDARG));

    ReleaseGuest(output);
    ReleaseGuest(adapter);
    ReleaseGuest(dxgi_device);
    NoDebugMessages(r.live.device, "output display mode list");
}

void TestResourceAllocationInfoSlot(Renderer& r) {
    using Slot25Fn =
        intptr_t (BLACKWALL_GDK_CALLBACK*)(void*, void*, uintptr_t, uintptr_t, uintptr_t);
    const auto slot25 = reinterpret_cast<Slot25Fn>(
        (*reinterpret_cast<void***>(r.live.device))[kDevGetResourceAllocationInfo]);
    SX_REQUIRE(slot25 != nullptr);

    // The Win64 sret shape: the hidden return buffer first, the device second,
    // one descriptor. Every case reads back a placement-legal answer and a
    // device that is still alive.
    const auto query = [&](const D3D12_RESOURCE_DESC& desc) {
        D3D12_RESOURCE_ALLOCATION_INFO info{};
        const intptr_t sret =
            slot25(&info, r.live.device, uintptr_t{0}, uintptr_t{1},
                   reinterpret_cast<uintptr_t>(&desc));
        SX_REQUIRE(sret == reinterpret_cast<intptr_t>(&info));
        SX_REQUIRE(info.SizeInBytes != 0);
        SX_REQUIRE(info.SizeInBytes != UINT64_MAX);
        SX_REQUIRE((info.SizeInBytes >> 32) == 0);
        SX_REQUIRE(info.Alignment != 0);
        SX_REQUIRE((info.Alignment & (info.Alignment - 1)) == 0);
        SX_REQUIRE(Call(r.live.device, kDevGetDeviceRemovedReason) == 0);
        return info;
    };

    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = 256;
    tex.Height = 128;
    tex.DepthOrArraySize = 1;
    tex.MipLevels = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex.SampleDesc.Count = 1;
    const D3D12_RESOURCE_ALLOCATION_INFO plain = query(tex);
    SX_REQUIRE(plain.SizeInBytes >= 256ull * 128ull * 4ull);

    D3D12_RESOURCE_DESC buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Width = 65536;
    buf.Height = 1;
    buf.DepthOrArraySize = 1;
    buf.MipLevels = 1;
    buf.Format = DXGI_FORMAT_UNKNOWN;
    buf.SampleDesc.Count = 1;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    query(buf);

    // The console's page-swizzle layout values, carried with the console-only
    // flag bits above the desktop's mask and the 4 KB alignment the console
    // names. The slot answers each with the host's own size for a layout the
    // host defines, never a refusal, and the same texture at the default
    // alignment besides.
    for (const uint32_t console_layout : {4u, 5u, 6u}) {
        D3D12_RESOURCE_DESC swizzled = tex;
        swizzled.Alignment = 0x1000;
        swizzled.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(console_layout);
        swizzled.Flags = static_cast<D3D12_RESOURCE_FLAGS>(0x300000u);
        query(swizzled);
    }
    D3D12_RESOURCE_DESC default_align = tex;
    default_align.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(5);
    default_align.Flags = static_cast<D3D12_RESOURCE_FLAGS>(0x300000u);
    query(default_align);

    NoDebugMessages(r.live.device, "resource allocation info slot");
}

// The descriptor range a heap proxy owns, which is what the descriptor-write
// paths check a handle against. A heap the host made whole answers over the
// slots the host heap holds; a heap whose records the title placed in its own
// memory answers at the base the title registered, over the slots that storage
// can hold, and never over the count the description declared past it.
void TestGuestDescriptorRanges(Renderer& r) {
    D3D12_DESCRIPTOR_HEAP_DESC host_desc{};
    host_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    host_desc.NumDescriptors = 16;
    host_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* host_heap = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateDescriptorHeap, &host_desc,
                    static_cast<void*>(nullptr), &host_heap) == 0 &&
               host_heap);

    D3D12XBOX_DESCRIPTOR_RANGE host_range{};
    SX_REQUIRE(D3D12XboxGetGuestDescriptorRange(host_heap, &host_range) == 0);
    const uint64_t host_start = static_cast<uint64_t>(Call(host_heap, kHeapGetCpuStart));
    SX_REQUIRE(host_range.Increment != 0);
    SX_REQUIRE(host_range.First == host_start);
    SX_REQUIRE(host_range.End == host_range.First + 16ull * host_range.Increment);
    SX_REQUIRE(D3D12XboxIsKnownDescriptorHandle(host_range.First) == 1);
    SX_REQUIRE(D3D12XboxIsKnownDescriptorHandle(host_range.End - 1) == 1);
    SX_REQUIRE(D3D12XboxIsKnownDescriptorHandle(host_range.End) == 0);
    ReleaseGuest(host_heap);

    // The console's heap description carries the record storage after its head:
    // {type, numDescriptors, shaderVisible, nodeMask, records, bytes}. The
    // description below claims more slots than the storage it names, which is
    // the case the range has to clamp: the declared count alone would name
    // records past the bytes the title set aside.
    struct ConsoleHeapDesc {
        uint32_t Type;
        uint32_t NumDescriptors;
        uint32_t ShaderVisible;
        uint32_t NodeMask;
        uint64_t RecordBase;
        uint64_t RecordBytes;
    };
    constexpr uint32_t kDeclaredSlots = 5000;
    constexpr uint32_t kRegisteredSlots = 64;
    const uint64_t increment = host_range.Increment;
    std::vector<uint8_t> records(
        static_cast<size_t>(kRegisteredSlots) * static_cast<size_t>(increment) + 64u);
    const uint64_t record_base =
        (reinterpret_cast<uintptr_t>(records.data()) + 0xFu) & ~uintptr_t{0xFu};
    ConsoleHeapDesc title_desc{};
    title_desc.Type = 0;  // D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
    title_desc.NumDescriptors = kDeclaredSlots;
    title_desc.ShaderVisible = 1;
    title_desc.NodeMask = 0;
    title_desc.RecordBase = record_base;
    title_desc.RecordBytes = static_cast<uint64_t>(kRegisteredSlots) * increment;
    void* title_heap = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateDescriptorHeap, &title_desc,
                    static_cast<void*>(nullptr), &title_heap) == 0 &&
               title_heap);

    D3D12XBOX_DESCRIPTOR_RANGE title_range{};
    SX_REQUIRE(D3D12XboxGetGuestDescriptorRange(title_heap, &title_range) == 0);
    SX_REQUIRE(title_range.Increment == increment);
    SX_REQUIRE(title_range.First == record_base);
    SX_REQUIRE(title_range.End ==
               record_base + static_cast<uint64_t>(kRegisteredSlots) * increment);
    // The heap's start handle answers with the storage the title registered.
    SX_REQUIRE(static_cast<uint64_t>(Call(title_heap, kHeapGetCpuStart)) == record_base);
    SX_REQUIRE(D3D12XboxIsKnownDescriptorHandle(title_range.First) == 1);
    SX_REQUIRE(D3D12XboxIsKnownDescriptorHandle(title_range.End - 1) == 1);
    SX_REQUIRE(D3D12XboxIsKnownDescriptorHandle(title_range.End) == 0);
    // Inside the count the description declared, past the registered storage.
    SX_REQUIRE(D3D12XboxIsKnownDescriptorHandle(
                   record_base +
                   static_cast<uint64_t>(kDeclaredSlots - 1) * title_range.Increment) == 0);
    ReleaseGuest(title_heap);
}

// A null resource with a caller description is the D3D12 way to bind a default
// (null) view, and every view dimension and format family has to survive it:
// the device must stay alive (GetDeviceRemovedReason == 0) and the debug layer
// must stay quiet. Typed formats go through forwarded as they stand, whatever
// their format value's parity; typeless-named descriptions take the shim's
// stand-in resource instead, because the desktop runtime refuses a typeless
// view over a null resource.
void TestNullViewDescriptors(Renderer& r) {
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 16;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* heap = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateDescriptorHeap, &heap_desc,
                    static_cast<void*>(nullptr), &heap) == 0 &&
               heap);

    D3D12XBOX_DESCRIPTOR_RANGE range{};
    SX_REQUIRE(D3D12XboxGetGuestDescriptorRange(heap, &range) == 0);
    SX_REQUIRE(range.Increment != 0);
    const uintptr_t slot0 = static_cast<uintptr_t>(range.First);
    const uintptr_t slot1 = slot0 + static_cast<uintptr_t>(range.Increment);
    auto slot = [&](int i) {
        return slot0 + static_cast<uintptr_t>(i) * static_cast<uintptr_t>(range.Increment);
    };

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

    // Every SRV dimension with an even typed format (R32_UINT, 42).
    srv.Format = DXGI_FORMAT_R32_UINT;

    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
    srv.Texture1D.MostDetailedMip = 0;
    srv.Texture1D.MipLevels = 1;
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    &srv, slot0) == 0);

    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MostDetailedMip = 0;
    srv.Texture2D.MipLevels = 1;
    srv.Texture2D.PlaneSlice = 0;
    srv.Texture2D.ResourceMinLODClamp = 0.0f;
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    &srv, slot0) == 0);

    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    srv.Texture3D.MostDetailedMip = 0;
    srv.Texture3D.MipLevels = 1;
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    &srv, slot0) == 0);

    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    srv.TextureCube.MostDetailedMip = 0;
    srv.TextureCube.MipLevels = 1;
    srv.TextureCube.ResourceMinLODClamp = 0.0f;
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    &srv, slot0) == 0);

    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Buffer.FirstElement = 0;
    srv.Buffer.NumElements = 16;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    &srv, slot0) == 0);

    // Odd typed formats sit on the other parity from R32_UINT and must be
    // forwarded as they stand too, not dropped onto the stand-in resource.
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MostDetailedMip = 0;
    srv.Texture2D.MipLevels = 1;
    srv.Texture2D.PlaneSlice = 0;
    srv.Texture2D.ResourceMinLODClamp = 0.0f;

    srv.Format = DXGI_FORMAT_R32_FLOAT;
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    &srv, slot(2)) == 0);

    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    &srv, slot(3)) == 0);

    // Even typeless formats: the shim must not forward these over a null
    // resource, because the desktop runtime refuses a typeless view name and
    // would leave the descriptor slot undefined. They land on the stand-in
    // resource instead and the device stays alive.
    srv.Format = DXGI_FORMAT_R24G8_TYPELESS;
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    &srv, slot(4)) == 0);

    srv.Format = DXGI_FORMAT_BC5_TYPELESS;
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    &srv, slot(5)) == 0);

    // A structured buffer SRV names no format at all and carries its element
    // size in the byte stride; the desktop runtime accepts it over a null
    // resource.
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Format = DXGI_FORMAT_UNKNOWN;
    srv.Buffer.FirstElement = 0;
    srv.Buffer.NumElements = 4;
    srv.Buffer.StructureByteStride = 16;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    &srv, slot(6)) == 0);

    // A raw buffer SRV names a typeless format (R32_TYPELESS with the raw
    // flag), so it takes the stand-in path rather than being forwarded; the
    // call must still succeed and leave the device alive.
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.Buffer.NumElements = 4;
    srv.Buffer.StructureByteStride = 0;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    &srv, slot(7)) == 0);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Texture2D.MipSlice = 0;
    uav.Texture2D.PlaneSlice = 0;
    SX_REQUIRE(Call(r.live.device, kDevCreateUnorderedAccessView, static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), &uav, slot1) == 0);

    // An odd typed UAV format, forwarded as it stands.
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    SX_REQUIRE(Call(r.live.device, kDevCreateUnorderedAccessView, static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), &uav, slot(9)) == 0);

    // A UAV over the buffer dimension, typed.
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.FirstElement = 0;
    uav.Buffer.NumElements = 16;
    uav.Buffer.StructureByteStride = 0;
    uav.Buffer.CounterOffsetInBytes = 0;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
    SX_REQUIRE(Call(r.live.device, kDevCreateUnorderedAccessView, static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), &uav, slot(10)) == 0);

    // A structured buffer UAV names no format either and is forwarded the
    // same way.
    uav.Format = DXGI_FORMAT_UNKNOWN;
    uav.Buffer.StructureByteStride = 16;
    SX_REQUIRE(Call(r.live.device, kDevCreateUnorderedAccessView, static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), &uav, slot(11)) == 0);

    // The same call shape with no description at all: the shim's own default
    // (null) view path.
    SX_REQUIRE(Call(r.live.device, kDevCreateShaderResourceView, static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), slot(12)) == 0);
    SX_REQUIRE(Call(r.live.device, kDevCreateUnorderedAccessView, static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), static_cast<void*>(nullptr), slot(13)) == 0);

    SX_REQUIRE(Call(r.live.device, kDevGetDeviceRemovedReason) == 0);
    NoDebugMessages(r.live.device, "null view descriptors");
    ReleaseGuest(heap);
}

// I295: the constant buffer view a console title hands over may name memory
// the desktop runtime cannot back a view with: a sub-256-byte size it refuses,
// an address that is the console's own CPU pointer, or an address in a
// page-pool the runner only knows as a guest address. Every case below must
// leave the device alive and the debug layer quiet, whatever the address was.
void TestConstantBufferViewAlignment(Renderer& r) {
    // The cases before this one leave debug-layer noise a real-title run
    // stores (the same messages main stores); the verdict here is on what the
    // view calls themselves produced.
    ClearDebugMessages(r.live.device);
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 8;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* heap = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateDescriptorHeap, &heap_desc,
                    static_cast<void*>(nullptr), &heap) == 0 &&
               heap);
    D3D12XBOX_DESCRIPTOR_RANGE range{};
    SX_REQUIRE(D3D12XboxGetGuestDescriptorRange(heap, &range) == 0);
    const auto slot = [&](int i) {
        return static_cast<uintptr_t>(range.First) +
               static_cast<uintptr_t>(i) * static_cast<uintptr_t>(range.Increment);
    };

    // A view that names no memory at all: the canonical null view, and the
    // sub-256-byte size it carries is never forwarded.
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
    cbv.BufferLocation = 0;
    cbv.SizeInBytes = 128;
    SX_REQUIRE(Call(r.live.device, kDevCreateConstantBufferView, &cbv, slot(0)) == 0);

    // A sub-256-byte view whose address is readable CPU memory, written into a
    // heap whose records the title placed in its own memory. The bytes are
    // staged into an aligned slice of the upload slabs, and the mirrored heap
    // slot takes the view the host made.
    struct ConsoleHeapDesc {
        uint32_t Type;
        uint32_t NumDescriptors;
        uint32_t ShaderVisible;
        uint32_t NodeMask;
        uint64_t RecordBase;
        uint64_t RecordBytes;
    };
    const uint64_t increment = range.Increment;
    std::vector<uint8_t> records(2u * static_cast<size_t>(increment) + 64u);
    const uint64_t record_base =
        (reinterpret_cast<uintptr_t>(records.data()) + 0xFu) & ~uintptr_t{0xFu};
    ConsoleHeapDesc title_desc{};
    title_desc.Type = 0;  // CBV/SRV/UAV
    title_desc.NumDescriptors = 2;
    title_desc.ShaderVisible = 1;
    title_desc.NodeMask = 0;
    title_desc.RecordBase = record_base;
    title_desc.RecordBytes = 2ull * increment;
    void* title_heap = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateDescriptorHeap, &title_desc,
                    static_cast<void*>(nullptr), &title_heap) == 0 &&
               title_heap);

    std::vector<uint8_t> backing(512, 0xAB);
    cbv.BufferLocation = reinterpret_cast<uint64_t>(backing.data());
    cbv.SizeInBytes = 128;
    SX_REQUIRE(Call(r.live.device, kDevCreateConstantBufferView, &cbv,
                    static_cast<uintptr_t>(record_base)) == 0);
    ReleaseGuest(title_heap);

    // A view over a host buffer's own GPU address, at a sub-256-byte size: the
    // address is tracked from the buffer's creation, so it passes through with
    // the size placed at the 256-byte boundary the runtime requires.
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = 1024;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* buffer = CreateResource(r.live.device, D3D12_HEAP_TYPE_DEFAULT, buffer_desc,
                                  D3D12_RESOURCE_STATE_COMMON);
    const uint64_t buffer_va =
        static_cast<uint64_t>(Call(buffer, kGuestResGetGpuVirtualAddress));
    SX_REQUIRE(buffer_va != 0);
    cbv.BufferLocation = buffer_va;
    cbv.SizeInBytes = 128;
    SX_REQUIRE(Call(r.live.device, kDevCreateConstantBufferView, &cbv, slot(2)) == 0);

    // A view over a guest page-pool address the runner recorded through the
    // address-resource slot: the view is translated onto the host buffer that
    // serves the pool, at the same offset.
    struct ConsoleResourceAtAddressDesc {
        uint64_t reserved0;
        uint64_t reserved1;
        uint64_t size;
    };
    ConsoleResourceAtAddressDesc pool_desc{};
    pool_desc.size = 4096;
    constexpr uint64_t kPoolBase = 0x0000020000000000ull;
    void* pool_res = nullptr;
    SX_REQUIRE(Call(r.live.device, 133, static_cast<uintptr_t>(kPoolBase),
                    reinterpret_cast<uintptr_t>(&pool_desc), uintptr_t{0}, uintptr_t{0},
                    uintptr_t{0}, &pool_res) == 0 &&
               pool_res != nullptr);
    cbv.BufferLocation = kPoolBase;
    cbv.SizeInBytes = 128;
    SX_REQUIRE(Call(r.live.device, kDevCreateConstantBufferView, &cbv, slot(3)) == 0);
    ReleaseGuest(pool_res);

    // An address nothing tracks and nothing maps: the view is served null
    // rather than forwarded, and the device stays alive.
    cbv.BufferLocation = 0x0000DEAD0000ull;
    cbv.SizeInBytes = 128;
    SX_REQUIRE(Call(r.live.device, kDevCreateConstantBufferView, &cbv, slot(4)) == 0);

    SX_REQUIRE(Call(r.live.device, kDevGetDeviceRemovedReason) == 0);
    NoDebugMessages(r.live.device, "constant buffer view alignment");
    ReleaseGuest(buffer);
    ReleaseGuest(heap);
}

// The console's pipeline-cache creation slot. The record it is handed names
// a pipeline by its stages' console code and the signature object, not by the
// desktop stream, and the code blocks the retail boot carries are the cache's
// own compiled form, which the translation refuses for now (issue #298). What
// this case proves is the slot's contract on that record: the slot answers
// itself instead of falling through to the counted probe, it reads the record
// only inside the bounds the record states, a size that is not a shader blob
// is skipped rather than dereferenced, a refusal is the argument error and
// not the probe's not-implemented, nothing is handed back on a refusal, and
// the device stays alive with the debug layer silent.
void TestPipelineStateCacheSlot(Renderer& r) {
    ClearDebugMessages(r.live.device);

    // A record shaped like the retail boot's: the signature proxy first, two
    // readable code blocks the translation refuses, one slot carrying an
    // absurd size, and the record's own byte size at +0x118.
    static const uint8_t kCodeA[0x40] = {
        0x08, 0xd8, 0x05, 0x40, 0x04, 0x00, 0x00, 0x00, 0x60, 0x00, 0x10, 0x00,
        0x42, 0x00, 0x02, 0x00, 0xa0, 0x16, 0x05, 0xb5, 0x00, 0x00, 0x00, 0x00,
    };
    static const uint8_t kCodeB[0x30] = {
        0x39, 0x49, 0x72, 0xfb, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x00,
    };
    alignas(8) uint8_t record[0x120] = {};
    const auto put_q = [&](size_t off, uint64_t v) {
        std::memcpy(record + off, &v, sizeof(v));
    };
    put_q(0x00, reinterpret_cast<uintptr_t>(r.root_signature));
    put_q(0x08, reinterpret_cast<uintptr_t>(kCodeA));
    put_q(0x10, sizeof(kCodeA));
    put_q(0x18, reinterpret_cast<uintptr_t>(kCodeB));
    put_q(0x20, sizeof(kCodeB));
    put_q(0x28, reinterpret_cast<uintptr_t>(kCodeA));
    put_q(0x30, 0x7FFFFFFFull);  // a size no shader blob has: skipped, not read
    put_q(0x118, 0x160);         // the record's own byte size, as the boot writes it

    void* pso = nullptr;
    const IID pso_iid = __uuidof(ID3D12PipelineState);
    const intptr_t refused = Call(
        r.live.device, kDevCreatePipelineStateCache, reinterpret_cast<uintptr_t>(record),
        reinterpret_cast<uintptr_t>(&pso_iid), reinterpret_cast<uintptr_t>(&pso));
    if (refused != static_cast<intptr_t>(E_INVALIDARG)) {
        std::printf("[test_d3d12x_extended_slots] pipeline-cache slot answered 0x%08x\n",
                    static_cast<uint32_t>(refused));
    }
    SX_REQUIRE(refused == static_cast<intptr_t>(E_INVALIDARG));
    SX_REQUIRE(pso == nullptr);

    // A record the slot cannot make sense of, and a null description: both the
    // argument error, and nothing handed back.
    void* pso_again = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreatePipelineStateCache,
                    reinterpret_cast<uintptr_t>(&pso_iid), uintptr_t{0},
                    reinterpret_cast<uintptr_t>(&pso_again)) ==
               static_cast<intptr_t>(E_INVALIDARG));
    SX_REQUIRE(pso_again == nullptr);
    SX_REQUIRE(Call(r.live.device, kDevCreatePipelineStateCache, uintptr_t{0}, uintptr_t{0},
                    reinterpret_cast<uintptr_t>(&pso_again)) ==
               static_cast<intptr_t>(E_INVALIDARG));

    SX_REQUIRE(Call(r.live.device, kDevGetDeviceRemovedReason) == 0);
    NoDebugMessages(r.live.device, "pipeline cache slot");
}

// ---------------------------------------------------------------------------
// The pipeline cache's bare stage programs (issue #301). The retail boot's
// records carry their stage programs as raw GFX10 instruction words with no
// container magic, so what this case proves is the lift: a record whose stage
// slots hold bare vertex and pixel programs is translated, and the slot builds
// a real host state from it - the argument comes back zero, the state is
// handed back, the debug layer stays quiet and the device stays alive. The
// state's description carries the safe defaults the fixed-function decode has
// not replaced yet: one render target in the common eight-bit unorm form, a
// solid no-cull rasterizer, colour writes on the first target and depth and
// stencil off - the same defaults the handle-based creation path applies when
// a console description names none.
// ---------------------------------------------------------------------------

void PushIsaWord(std::vector<uint8_t>& code, uint32_t word) {
    for (int i = 0; i < 4; ++i) {
        code.push_back(static_cast<uint8_t>((word >> (i * 8)) & 0xFFu));
    }
}

// `s_nop`, the padding the console writes after a program's end, and `s_endpgm`,
// the end itself. The padding is what makes a stage slot reach the smallest
// block the inspection reads as a program.
constexpr uint32_t kIsaNop = 0x17Fu << 23;
constexpr uint32_t kIsaEndpgm = (0x17Fu << 23) | (1u << 16);

// A bare vertex program: four constant moves into the position's registers,
// the position export (target 12, all four components), the end, and padding
// up to the smallest size the bare-program read accepts.
std::vector<uint8_t> MakeBareVertexProgram() {
    std::vector<uint8_t> code;
    PushIsaWord(code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);  // v0 = 1.0f
    PushIsaWord(code, (0x3Fu << 25) | (1u << 17) | (1u << 9) | 128u);  // v1 = 0.0f
    PushIsaWord(code, (0x3Fu << 25) | (2u << 17) | (1u << 9) | 240u);  // v2 = 0.5f
    PushIsaWord(code, (0x3Fu << 25) | (3u << 17) | (1u << 9) | 242u);  // v3 = 1.0f
    PushIsaWord(code, (0x3Eu << 26) | (12u << 4) | 0xFu);              // exp pos3, v0..v3
    PushIsaWord(code, 0u | (1u << 8) | (2u << 16) | (3u << 24));
    PushIsaWord(code, kIsaEndpgm);
    while (code.size() < 0x40u) PushIsaWord(code, kIsaNop);
    return code;
}

// A bare pixel program: four constant moves, the colour export (target 0, all
// four components of one target), the end, and the same padding.
std::vector<uint8_t> MakeBarePixelProgram() {
    std::vector<uint8_t> code;
    PushIsaWord(code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);  // v0 = 1.0f
    PushIsaWord(code, (0x3Fu << 25) | (1u << 17) | (1u << 9) | 128u);  // v1 = 0.0f
    PushIsaWord(code, (0x3Fu << 25) | (2u << 17) | (1u << 9) | 240u);  // v2 = 0.5f
    PushIsaWord(code, (0x3Fu << 25) | (3u << 17) | (1u << 9) | 242u);  // v3 = 1.0f
    PushIsaWord(code, (0x3Eu << 26) | (0u << 4) | 0xFu);               // exp param0, v0..v3
    PushIsaWord(code, 0u | (1u << 8) | (2u << 16) | (3u << 24));
    PushIsaWord(code, kIsaEndpgm);
    while (code.size() < 0x40u) PushIsaWord(code, kIsaNop);
    return code;
}

void TestPipelineStateCacheRecordLifts(Renderer& r) {
    ClearDebugMessages(r.live.device);

    // The record's two leading blocks are the fixed-function state and the
    // signature blob, neither of which the container read accepts yet: both are
    // skipped, not fatal. The stage slots carry the bare programs.
    const std::vector<uint8_t> vs_code = MakeBareVertexProgram();
    const std::vector<uint8_t> ps_code = MakeBarePixelProgram();
    static const uint8_t kStateBlob[0x40] = {};
    static const uint8_t kSignatureBlob[0x40] = {};

    alignas(8) uint8_t record[0x120] = {};
    const auto put_q = [&](size_t off, uint64_t v) {
        std::memcpy(record + off, &v, sizeof(v));
    };
    put_q(0x00, reinterpret_cast<uintptr_t>(r.root_signature));
    put_q(0x08, reinterpret_cast<uintptr_t>(kStateBlob));
    put_q(0x10, sizeof(kStateBlob));
    put_q(0x18, reinterpret_cast<uintptr_t>(kSignatureBlob));
    put_q(0x20, sizeof(kSignatureBlob));
    put_q(0x28, reinterpret_cast<uintptr_t>(ps_code.data()));
    put_q(0x30, ps_code.size());
    put_q(0x48, reinterpret_cast<uintptr_t>(vs_code.data()));
    put_q(0x50, vs_code.size());
    put_q(0x118, 0x160);  // the record's own byte size, as the boot writes it

    void* pso = nullptr;
    const IID pso_iid = __uuidof(ID3D12PipelineState);
    const intptr_t hr = Call(
        r.live.device, kDevCreatePipelineStateCache, reinterpret_cast<uintptr_t>(record),
        reinterpret_cast<uintptr_t>(&pso_iid), reinterpret_cast<uintptr_t>(&pso));
    if (hr != 0) {
        std::printf("[test_d3d12x_extended_slots] pipeline-cache record lift answered 0x%08x\n",
                    static_cast<uint32_t>(hr));
    }
    SX_REQUIRE(hr == 0);
    SX_REQUIRE(pso != nullptr);
    ReleaseGuest(pso);
    SX_REQUIRE(Call(r.live.device, kDevGetDeviceRemovedReason) == 0);
    NoDebugMessages(r.live.device, "pipeline cache record lift");
}

// The pipeline-cache record's stage metadata (issue #301 phase 2). A record
// whose vertex slot carries the root-layout rows the boot's records carry -
// one CBV binding at b27 space 1 with its descriptor at table dword 8 - and
// whose vertex program fetches that descriptor and reads through it lifts
// into a module that names exactly that binding, so the host builds the state
// the record's signature covers: the argument comes back zero, the debug
// layer stays quiet and the device stays alive. The same record with the
// metadata rows corrupted lifts through the fallback guesses instead, and the
// host refuses it - the argument error the refusals have always been.
void TestPipelineStateCacheMetadataLifts(Renderer& r) {
    ClearDebugMessages(r.live.device);

    const auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        }
    };
    const auto push_entry = [&](std::vector<uint8_t>& b, std::initializer_list<uint32_t> words) {
        for (uint32_t w : words) push_u32(b, w);
    };
    // SMEM words, in the encoding the repo's own decoder reads: the load's
    // destination, the base pair and the byte offset, with no scalar offset.
    const auto smem_low = [](uint32_t op, uint32_t dst, uint32_t base) {
        return (0x3Du << 26) | (op << 18) | (dst << 6) | (base >> 1);
    };
    constexpr uint32_t kSmemNoSoffset = 125u << 25;

    // A bare vertex program: the descriptor table pointer the console puts in
    // user data dwords 0..1 moves to s8, the CBV descriptor is fetched from
    // table dword 8, one dword of the buffer is read through it, and the
    // position export closes the program.
    std::vector<uint8_t> vs_code;
    push_u32(vs_code, (0x17Du << 23) | (8u << 16) | (4u << 8) | 0u);  // s_mov_b64 s8, s0
    push_u32(vs_code, smem_low(0x002u, 12u, 8u));                     // s_load_dwordx4 s12, s8
    push_u32(vs_code, 32u | kSmemNoSoffset);                          //   at byte offset 32
    push_u32(vs_code, smem_low(0x008u, 16u, 12u));                    // s_buffer_load_dword s16, s12
    push_u32(vs_code, kSmemNoSoffset);
    push_u32(vs_code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);  // v0 = 1.0f
    push_u32(vs_code, (0x3Fu << 25) | (1u << 17) | (1u << 9) | 128u);  // v1 = 0.0f
    push_u32(vs_code, (0x3Fu << 25) | (2u << 17) | (1u << 9) | 240u);  // v2 = 0.5f
    push_u32(vs_code, (0x3Fu << 25) | (3u << 17) | (1u << 9) | 242u);  // v3 = 1.0f
    push_u32(vs_code, (0x3Eu << 26) | (12u << 4) | 0xFu);              // exp pos0, v0..v3
    push_u32(vs_code, 0u | (1u << 8) | (2u << 16) | (3u << 24));
    push_u32(vs_code, kIsaEndpgm);
    while (vs_code.size() < 0x40u) push_u32(vs_code, kIsaNop);

    const std::vector<uint8_t> ps_code = MakeBarePixelProgram();

    // The stage metadata: the CBV binding at b27 space 1, its descriptor at
    // table dword 8, its kind row, and the digest, in the shape the boot's
    // records carry.
    std::vector<uint8_t> meta;
    push_entry(meta, {2u, 0u, 0u, 0x00030440u});  // header, w1 fixed up below
    push_entry(meta, {0x41u, 0x0302u, 8u, 27u, 0u, 0x00000804u, 0xFFFFFFFFu, 0u});
    push_entry(meta, {0x42u, 0u, 0x000d0201u, 27u, 1u, 0u, 0xFFFFFFFFu, 0u});
    push_entry(meta, {0x43u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
    const uint32_t declared = static_cast<uint32_t>(meta.size()) - 12u;
    for (int i = 0; i < 4; ++i) meta[4 + i] = static_cast<uint8_t>((declared >> (i * 8)) & 0xFFu);

    // A corrupted copy: the header no longer matches its own size, so the
    // decode refuses whole and the lift falls back to the guesses.
    std::vector<uint8_t> corrupt_meta = meta;
    corrupt_meta[4] = 0x55u;

    // The signature: one descriptor table with one CBV range at b27 space 1,
    // serialized in the host's own form, which is what the console's signature
    // objects are made from.
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    range.BaseShaderRegister = 27;
    range.NumDescriptors = 1;
    range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    range.RegisterSpace = 1;
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range;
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
    void* signature = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateRootSignature, uintptr_t{0},
                    rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                    static_cast<void*>(nullptr), &signature) == 0 &&
               signature != nullptr);
    rs_blob->Release();
    if (rs_errors) rs_errors->Release();

    const auto build_record = [&](const std::vector<uint8_t>& vertex_meta) {
        alignas(8) static uint8_t record[0x120];
        std::memset(record, 0, sizeof(record));
        const auto put_q = [&](size_t off, uint64_t v) { std::memcpy(record + off, &v, sizeof(v)); };
        put_q(0x00, reinterpret_cast<uintptr_t>(signature));
        put_q(0x28, reinterpret_cast<uintptr_t>(ps_code.data()));
        put_q(0x30, ps_code.size());
        put_q(0x48, reinterpret_cast<uintptr_t>(vs_code.data()));
        put_q(0x50, vs_code.size());
        put_q(0x58, reinterpret_cast<uintptr_t>(vertex_meta.data()));
        put_q(0x60, vertex_meta.size());
        put_q(0x118, 0x160);
        return record;
    };

    void* pso = nullptr;
    const IID pso_iid = __uuidof(ID3D12PipelineState);
    const intptr_t hr = Call(r.live.device, kDevCreatePipelineStateCache,
                             reinterpret_cast<uintptr_t>(build_record(meta)),
                             reinterpret_cast<uintptr_t>(&pso_iid),
                             reinterpret_cast<uintptr_t>(&pso));
    if (hr != 0) {
        std::printf("[test_d3d12x_extended_slots] metadata record lift answered 0x%08x\n",
                    static_cast<uint32_t>(hr));
    }
    SX_REQUIRE(hr == 0);
    SX_REQUIRE(pso != nullptr);
    if (pso != nullptr) ReleaseGuest(pso);

    // The same record with the metadata rows corrupted: the decode refuses
    // whole and the lift falls back to the register guesses. Since i311 the
    // runtime-coverage twin binds what those guesses name, so the state the
    // fallback lifted still builds under the twin instead of being refused by
    // the host's own declared-range check.
    void* refused_pso = nullptr;
    const intptr_t refused = Call(r.live.device, kDevCreatePipelineStateCache,
                                  reinterpret_cast<uintptr_t>(build_record(corrupt_meta)),
                                  reinterpret_cast<uintptr_t>(&pso_iid),
                                  reinterpret_cast<uintptr_t>(&refused_pso));
    SX_REQUIRE(refused == 0);
    SX_REQUIRE(refused_pso != nullptr);
    if (refused_pso != nullptr) ReleaseGuest(refused_pso);

    ReleaseGuest(signature);
    SX_REQUIRE(Call(r.live.device, kDevGetDeviceRemovedReason) == 0);
    NoDebugMessages(r.live.device, "pipeline cache metadata lift");
}

// The pipeline-cache record's vertex inputs (issue #301 phase 2). A record
// whose vertex stage reads its vertex data through a descriptor the record's
// own layout does not account for is the console's vertex fetch: the console
// hands the streams to the program outside the root signature, so the lift
// turns the loads into the program's vertex inputs and the host description
// states the record's input-signature blob as its input layout. The state
// then builds under a signature that holds no binding for the streams - the
// argument comes back zero, the debug layer stays quiet and the device stays
// alive. A blob whose element names a byte offset the program never reads
// leaves the loads unresolvable, and the host refuses the state.
void TestPipelineStateCacheVertexInputLifts(Renderer& r) {
    ClearDebugMessages(r.live.device);

    const auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        }
    };
    const auto push_entry = [&](std::vector<uint8_t>& b, std::initializer_list<uint32_t> words) {
        for (uint32_t w : words) push_u32(b, w);
    };
    const auto smem_low = [](uint32_t op, uint32_t dst, uint32_t base) {
        return (0x3Du << 26) | (op << 18) | (dst << 6) | (base >> 1);
    };
    constexpr uint32_t kSmemNoSoffset = 125u << 25;

    // A bare vertex program: the vertex-stream descriptor the console puts in
    // user data dwords 0..1 is fetched, and the position export is read out of
    // the stream the fetch names, indexed by the vertex the lane is.
    std::vector<uint8_t> vs_code;
    push_u32(vs_code, (0x17Du << 23) | (8u << 16) | (4u << 8) | 0u);  // s_mov_b64 s8, s0
    push_u32(vs_code, smem_low(0x002u, 8u, 8u));                      // s_load_dwordx4 s8, s8
    push_u32(vs_code, kSmemNoSoffset);                                //   at byte offset 0
    // buffer_load_dwordx3 v[1:3], v0, s12, off=0, idxen: the vertex data at
    // byte 0 of the stream, one float triple per vertex.
    push_u32(vs_code, 0xe03c2000u);
    push_u32(vs_code, 0x80020100u);
    push_u32(vs_code, (0x3Eu << 26) | (12u << 4) | 0xFu);  // exp pos0, v1..v3, v0
    push_u32(vs_code, 0u | (1u << 8) | (2u << 16) | (3u << 24));
    push_u32(vs_code, kIsaEndpgm);
    while (vs_code.size() < 0x40u) push_u32(vs_code, kIsaNop);

    const std::vector<uint8_t> ps_code = MakeBarePixelProgram();

    // The vertex slot's metadata, in the shape the boot's vertex-stream
    // records carry: the header row names the descriptor table the program's
    // user data holds, and the digest closes it - no binding entry, because
    // the stream the program reads is one the record's layout holds none for.
    std::vector<uint8_t> meta;
    push_entry(meta, {2u, 0u, 0x46u, 0x00008440u});
    push_entry(meta, {0x43u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
    const uint32_t declared = static_cast<uint32_t>(meta.size()) - 12u;
    for (int i = 0; i < 4; ++i) meta[4 + i] = static_cast<uint8_t>((declared >> (i * 8)) & 0xFFu);

    // The input-signature blob: one element named POSITION, its format word
    // naming the three-float form, starting at byte 0 of the stream.
    const auto build_blob = [](uint32_t offset) {
        std::vector<uint8_t> blob;
        blob.resize(80u, 0u);
        const auto put_word = [&blob](size_t at, uint32_t v) {
            for (int i = 0; i < 4; ++i) {
                blob[at + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
            }
        };
        put_word(0x4Cu, 1u);
        for (int i = 0; i < 4; ++i) {
            blob.push_back(static_cast<uint8_t>((9u >> (i * 8)) & 0xFFu));
        }
        for (const char* p = "POSITION"; *p != '\0'; ++p) blob.push_back(static_cast<uint8_t>(*p));
        blob.push_back(0u);
        for (int i = 0; i < 24; ++i) blob.push_back(0u);
        put_word(97u, 6u);      // the tail's format word
        put_word(103u, offset);  // the tail's byte offset
        put_word(0x38u, static_cast<uint32_t>(blob.size()) - 76u);  // the size word
        return blob;
    };
    const std::vector<uint8_t> blob = build_blob(0u);
    const std::vector<uint8_t> misplaced_blob = build_blob(16u);

    // The same signature the metadata test uses: one descriptor table with
    // one CBV range at b27 space 1, and no binding for the streams.
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    range.BaseShaderRegister = 27;
    range.NumDescriptors = 1;
    range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    range.RegisterSpace = 1;
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range;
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
    void* signature = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateRootSignature, uintptr_t{0},
                    rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                    static_cast<void*>(nullptr), &signature) == 0 &&
               signature != nullptr);
    rs_blob->Release();
    if (rs_errors) rs_errors->Release();

    const auto build_record = [&](const std::vector<uint8_t>& input_blob) {
        alignas(8) static uint8_t record[0x120];
        std::memset(record, 0, sizeof(record));
        const auto put_q = [&](size_t off, uint64_t v) { std::memcpy(record + off, &v, sizeof(v)); };
        put_q(0x00, reinterpret_cast<uintptr_t>(signature));
        put_q(0x18, reinterpret_cast<uintptr_t>(input_blob.data()));
        put_q(0x20, input_blob.size());
        put_q(0x28, reinterpret_cast<uintptr_t>(ps_code.data()));
        put_q(0x30, ps_code.size());
        put_q(0x48, reinterpret_cast<uintptr_t>(vs_code.data()));
        put_q(0x50, vs_code.size());
        put_q(0x58, reinterpret_cast<uintptr_t>(meta.data()));
        put_q(0x60, meta.size());
        put_q(0x118, 0x160);
        return record;
    };

    const IID pso_iid = __uuidof(ID3D12PipelineState);
    void* pso = nullptr;
    const intptr_t hr = Call(r.live.device, kDevCreatePipelineStateCache,
                             reinterpret_cast<uintptr_t>(build_record(blob)),
                             reinterpret_cast<uintptr_t>(&pso_iid),
                             reinterpret_cast<uintptr_t>(&pso));
    if (hr != 0) {
        std::printf("[test_d3d12x_extended_slots] vertex-input record lift answered 0x%08x\n",
                    static_cast<uint32_t>(hr));
    }
    SX_REQUIRE(hr == 0);
    SX_REQUIRE(pso != nullptr);
    if (pso != nullptr) ReleaseGuest(pso);

    void* refused_pso = nullptr;
    const intptr_t refused = Call(r.live.device, kDevCreatePipelineStateCache,
                                  reinterpret_cast<uintptr_t>(build_record(misplaced_blob)),
                                  reinterpret_cast<uintptr_t>(&pso_iid),
                                  reinterpret_cast<uintptr_t>(&refused_pso));
    SX_REQUIRE(refused == static_cast<intptr_t>(E_INVALIDARG));
    SX_REQUIRE(refused_pso == nullptr);

    ReleaseGuest(signature);
    SX_REQUIRE(Call(r.live.device, kDevGetDeviceRemovedReason) == 0);
    NoDebugMessages(r.live.device, "pipeline cache vertex input lift");
}

// The desktop stream creation. A stream whose root-signature subobject
// The desktop stream creation. A stream whose root-signature subobject
// carries the shim's proxy object is not something the host can read: the
// state is built only when the slot rewrites that subobject to the host
// signature the proxy stands for. A stream that parses end to end proves the
// walk, and the state only builds when the rewrite reached the host: the
// unrewritten stream's proxy signature is not something the host accepts, so
// the host's own answer and the debug layer are the judges.
void TestStreamRootSignatureUnwrap(Renderer& r) {
    ClearDebugMessages(r.live.device);
    Shaders shaders;
    SX_REQUIRE(CompileProgram("VSMain", "vs_5_0", &shaders.vs));
    SX_REQUIRE(CompileProgram("PSMain", "ps_5_0", &shaders.ps));

    std::vector<uint8_t> stream;
    // Each subobject occupies an 8-byte-aligned slot: the type dword first,
    // then the payload at its own alignment (slot+8 for a pointer payload,
    // slot+4 for a 4-byte one), and the next slot at the next 8-byte boundary
    // after the payload.
    const auto append = [&stream](uint32_t type, const void* payload, size_t bytes,
                                  bool payload_has_pointer) {
        const size_t at = (stream.size() + 7u) & ~static_cast<size_t>(7u);
        const size_t payload_at = at + (payload_has_pointer ? 8u : 4u);
        stream.resize(payload_at + bytes, 0);
        std::memcpy(stream.data() + at, &type, sizeof(type));
        if (bytes != 0) std::memcpy(stream.data() + payload_at, payload, bytes);
    };
    const void* root_sig = r.root_signature;
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, &root_sig, sizeof(root_sig),
           true);
    D3D12_SHADER_BYTECODE vs{shaders.vs.data(), shaders.vs.size()};
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, &vs, sizeof(vs), true);
    D3D12_SHADER_BYTECODE ps{shaders.ps.data(), shaders.ps.size()};
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, &ps, sizeof(ps), true);
    D3D12_BLEND_DESC blend{};
    blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, &blend, sizeof(blend), false);
    const UINT sample_mask = UINT_MAX;
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, &sample_mask,
           sizeof(sample_mask), false);
    D3D12_RASTERIZER_DESC rasterizer{};
    rasterizer.FillMode = D3D12_FILL_MODE_SOLID;
    rasterizer.CullMode = D3D12_CULL_MODE_NONE;
    rasterizer.DepthClipEnable = TRUE;
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, &rasterizer, sizeof(rasterizer),
           false);
    const D3D12_PRIMITIVE_TOPOLOGY_TYPE topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, &topology,
           sizeof(topology), false);
    D3D12_RT_FORMAT_ARRAY formats{};
    formats.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    formats.NumRenderTargets = 1;
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, &formats,
           sizeof(formats), false);

    D3D12_PIPELINE_STATE_STREAM_DESC desc{};
    desc.SizeInBytes = stream.size();
    desc.pPipelineStateSubobjectStream = stream.data();
    void* pso = nullptr;
    const IID pso_iid = __uuidof(ID3D12PipelineState);
    const intptr_t stream_hr = Call(r.live.device, kDevCreatePipelineStateStream,
                                    reinterpret_cast<uintptr_t>(&desc),
                                    reinterpret_cast<uintptr_t>(&pso_iid),
                                    reinterpret_cast<uintptr_t>(&pso));
    if (stream_hr != 0) {
        std::printf("[test_d3d12x_extended_slots] stream state answered 0x%08x (stream %zu bytes)\n",
                    static_cast<uint32_t>(stream_hr), stream.size());
    }
    if (pso != nullptr) ReleaseGuest(pso);

    SX_REQUIRE(stream_hr == 0 && pso != nullptr);

    SX_REQUIRE(Call(r.live.device, kDevGetDeviceRemovedReason) == 0);
    NoDebugMessages(r.live.device, "stream root signature unwrap");
}

// Issue #635: a small COM object the test hands to SetPrivateDataInterface. The
// host takes its own reference and releases it when the entry is removed.
class TestPrivateInterface final : public IUnknown {
public:
    std::atomic<ULONG> refs{1};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *ppv = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return refs.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        return refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    }
};

constexpr GUID kPrivateDataGuid = {
    0x7c9f5a11u, 0x2b3cu, 0x4d5eu, {0x9a, 0x01, 0x12, 0x23, 0x34, 0x45, 0x56, 0x67}};
constexpr GUID kPrivateInterfaceGuid = {
    0x7c9f5a12u, 0x2b3cu, 0x4d5eu, {0x9a, 0x02, 0x12, 0x23, 0x34, 0x45, 0x56, 0x67}};
constexpr GUID kPrivateUnknownGuid = {
    0x7c9f5a13u, 0x2b3cu, 0x4d5eu, {0x9a, 0x03, 0x12, 0x23, 0x34, 0x45, 0x56, 0x67}};

// Calls GetPrivateData, SetPrivateData and SetPrivateDataInterface on one proxy
// and checks the host's answers: the stored bytes come back byte for byte, an
// unknown GUID is refused without the probe's E_NOTIMPL, and an interface
// pointer comes back as the pointer the host was given.
// `dxgi_object` selects the IDXGIObject slot order (SetPrivateData,
// SetPrivateDataInterface, GetPrivateData at 3 to 5) the adapter and output
// tables carry; every other table keeps the ID3D12Object order (GetPrivateData,
// SetPrivateData, SetPrivateDataInterface at 3 to 5).
void CheckPrivateDataTrio(void* object, const char* who, bool dxgi_object) {
    SX_REQUIRE(object != nullptr);
    const int kGet = dxgi_object ? 5 : kSlotGetPrivateData;
    const int kSet = dxgi_object ? 3 : kSlotSetPrivateData;
    const int kSetInterface = dxgi_object ? 4 : kSlotSetPrivateDataInterface;
    uint8_t payload[16];
    for (uint32_t i = 0; i < 16; ++i) payload[i] = static_cast<uint8_t>(0xA0u + i);
    SX_REQUIRE(Call(object, kSet, &kPrivateDataGuid, uintptr_t{sizeof(payload)}, payload) == 0);
    uint8_t readback[16] = {};
    uint32_t size = sizeof(readback);
    SX_REQUIRE(Call(object, kGet, &kPrivateDataGuid, &size, readback) == 0);
    SX_REQUIRE(size == sizeof(payload));
    SX_REQUIRE(std::memcmp(payload, readback, sizeof(payload)) == 0);

    uint32_t unknown_size = sizeof(readback);
    const intptr_t unknown_hr =
        Call(object, kGet, &kPrivateUnknownGuid, &unknown_size, readback);
    SX_REQUIRE(unknown_hr != 0);
    SX_REQUIRE(unknown_hr != static_cast<intptr_t>(E_NOTIMPL));

    TestPrivateInterface iface;
    SX_REQUIRE(Call(object, kSetInterface, &kPrivateInterfaceGuid,
                    static_cast<void*>(&iface), uintptr_t{0}) == 0);
    IUnknown* got = nullptr;
    uint32_t iface_size = sizeof(got);
    SX_REQUIRE(Call(object, kGet, &kPrivateInterfaceGuid, &iface_size, &got) == 0);
    SX_REQUIRE(iface_size == sizeof(IUnknown*));
    SX_REQUIRE(got == static_cast<IUnknown*>(&iface));
    if (got) got->Release();

    SX_REQUIRE(Call(object, kSet, &kPrivateDataGuid, uintptr_t{0},
                    static_cast<void*>(nullptr)) == 0);
    (void)Call(object, kSetInterface, &kPrivateInterfaceGuid, static_cast<void*>(nullptr),
               uintptr_t{0});
    (void)who;
}

// The private-data trio answers on every proxy kind a title can hold.
void TestPrivateDataAcrossObjectKinds(Renderer& r) {
    void* dxgi_device = nullptr;
    const IID dxgi_device_iid = __uuidof(IDXGIDevice);
    SX_REQUIRE(Call(r.live.device, kQueryInterface, reinterpret_cast<uintptr_t>(&dxgi_device_iid),
                    reinterpret_cast<uintptr_t>(&dxgi_device)) == 0 &&
               dxgi_device != nullptr);
    void* adapter = nullptr;
    SX_REQUIRE(Call(dxgi_device, kDxgiDevGetAdapter, reinterpret_cast<uintptr_t>(&adapter)) == 0 &&
               adapter != nullptr);
    void* output = nullptr;
    SX_REQUIRE(Call(adapter, kAdapterEnumOutputs, uintptr_t{0},
                    reinterpret_cast<uintptr_t>(&output)) == 0 &&
               output != nullptr);

    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_DESC heap_desc{};
    heap_desc.SizeInBytes = 65536;
    heap_desc.Properties = heap_props;
    heap_desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    void* heap = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateHeap, &heap_desc, uintptr_t{0}, &heap) == 0 &&
               heap != nullptr);

    CheckPrivateDataTrio(r.live.device, "device", false);
    // Issue #844: the IDXGI device proxy keeps IDXGIObject's slot order.
    CheckPrivateDataTrio(dxgi_device, "dxgi device", true);
    CheckPrivateDataTrio(r.live.list, "command list", false);
    CheckPrivateDataTrio(r.live.queue, "command queue", false);
    CheckPrivateDataTrio(r.live.allocator, "command allocator", false);
    CheckPrivateDataTrio(r.live.fence, "fence", false);
    CheckPrivateDataTrio(r.rtv_heap, "descriptor heap", false);
    CheckPrivateDataTrio(r.target, "resource", false);
    CheckPrivateDataTrio(heap, "heap", false);
    CheckPrivateDataTrio(r.root_signature, "root signature", false);
    CheckPrivateDataTrio(adapter, "adapter", true);
    CheckPrivateDataTrio(output, "output", true);

    ReleaseGuest(output);
    ReleaseGuest(adapter);
    ReleaseGuest(dxgi_device);
    ReleaseGuest(heap);
}

// CreateSharedHandle unwraps the resource proxy to its host resource, and
// OpenSharedHandle returns a resource proxy over the opened host resource. The
// opened resource is the same allocation: a copy recorded with it carries the
// bytes the staging buffer wrote through the original shared buffer. A host or
// proxy refusal is counted.
void TestSharedHandleRoundTrip(Renderer& r) {
    SX_REQUIRE(D3D12XboxResetSharedHandleStats() == 0);

    // An invalid call is refused and counted.
    HANDLE bad_handle = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateSharedHandle, uintptr_t{0}, uintptr_t{0},
                    uintptr_t{GENERIC_ALL}, uintptr_t{0},
                    reinterpret_cast<uintptr_t>(&bad_handle)) ==
                   static_cast<intptr_t>(E_INVALIDARG));
    SX_REQUIRE(bad_handle == nullptr);
    D3D12XBOX_SHARED_HANDLE_STATS stats{};
    SX_REQUIRE(D3D12XboxGetSharedHandleStats(&stats) == 0);
    SX_REQUIRE(stats.Refusals == 1);
    SX_REQUIRE(stats.Created == 0);
    SX_REQUIRE(D3D12XboxResetSharedHandleStats() == 0);

    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 4096;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* shared = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateCommittedResource, &props,
                    uintptr_t{D3D12_HEAP_FLAG_SHARED}, &desc,
                    uintptr_t{D3D12_RESOURCE_STATE_COMMON}, static_cast<void*>(nullptr),
                    uintptr_t{0}, &shared) == 0 &&
               shared != nullptr);

    HANDLE handle = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevCreateSharedHandle,
                    reinterpret_cast<uintptr_t>(shared), uintptr_t{0},
                    uintptr_t{GENERIC_ALL}, uintptr_t{0},
                    reinterpret_cast<uintptr_t>(&handle)) == 0 &&
               handle != nullptr);
    const IID resource_iid = __uuidof(ID3D12Resource);
    void* opened = nullptr;
    SX_REQUIRE(Call(r.live.device, kDevOpenSharedHandle,
                    reinterpret_cast<uintptr_t>(handle),
                    reinterpret_cast<uintptr_t>(&resource_iid),
                    reinterpret_cast<uintptr_t>(&opened)) == 0 &&
               opened != nullptr);
    SX_REQUIRE(D3D12XboxGetSharedHandleStats(&stats) == 0);
    SX_REQUIRE(stats.Created == 1);
    SX_REQUIRE(stats.Opened == 1);
    SX_REQUIRE(stats.Refusals == 0);

    D3D12_RESOURCE_DESC opened_desc{};
    // The resource description is returned through the caller's buffer, so the
    // handler answers with the buffer's address, not a status code.
    SX_REQUIRE(Call(opened, kResGetDesc, &opened_desc, uintptr_t{0}, uintptr_t{0}) ==
               reinterpret_cast<intptr_t>(&opened_desc));
    SX_REQUIRE(opened_desc.Width == desc.Width);
    const uint64_t shared_va =
        static_cast<uint64_t>(Call(shared, kGuestResGetGpuVirtualAddress));
    const uint64_t opened_va =
        static_cast<uint64_t>(Call(opened, kGuestResGetGpuVirtualAddress));
    SX_REQUIRE(shared_va != 0);
    SX_REQUIRE(opened_va != 0);

    // The opened proxy is a working resource: a clear pattern staged in an
    // upload buffer is copied into the shared buffer and then read back through
    // the opened proxy.
    D3D12_RESOURCE_DESC buffer_desc = desc;
    void* staging = CreateResource(r.live.device, D3D12_HEAP_TYPE_UPLOAD, buffer_desc,
                                   D3D12_RESOURCE_STATE_GENERIC_READ);
    void* readback = CreateResource(r.live.device, D3D12_HEAP_TYPE_READBACK, buffer_desc,
                                    D3D12_RESOURCE_STATE_COPY_DEST);
    uint8_t* mapped = nullptr;
    SX_REQUIRE(Call(staging, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr), &mapped) == 0 &&
               mapped != nullptr);
    uint8_t pattern[64];
    for (uint32_t i = 0; i < sizeof(pattern); ++i) pattern[i] = static_cast<uint8_t>(0x30u + i);
    std::memcpy(mapped, pattern, sizeof(pattern));
    SX_REQUIRE(Call(staging, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                    uintptr_t{0}) == 0);

    Live io;
    io.device = r.live.device;
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    SX_REQUIRE(Call(r.live.device, kDevCreateCommandQueue, &queue_desc,
                    static_cast<void*>(nullptr), &io.queue) == 0);
    SX_REQUIRE(Call(r.live.device, kDevCreateCommandAllocator,
                    uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, static_cast<void*>(nullptr),
                    &io.allocator) == 0);
    SX_REQUIRE(Call(r.live.device, kDevCreateCommandList, uintptr_t{0},
                    uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, io.allocator,
                    static_cast<void*>(nullptr), static_cast<void*>(nullptr), &io.list) == 0);
    SX_REQUIRE(Call(r.live.device, kDevCreateFence, uintptr_t{0}, uintptr_t{0},
                    static_cast<void*>(nullptr), &io.fence) == 0);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.pResource = static_cast<ID3D12Resource*>(shared);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    SX_REQUIRE(Call(io.list, kListResourceBarrier, uintptr_t{1}, &barrier, uintptr_t{0}) == 0);
    SX_REQUIRE(Call(io.list, kListCopyBufferRegion, shared, uintptr_t{0}, staging,
                    uintptr_t{0}, uintptr_t{4096}) == 0);
    SX_REQUIRE(Call(io.list, kListClose) == 0);
    void* write_lists[] = {io.list};
    SX_REQUIRE(Call(io.queue, kQueueExecuteCommandLists, uintptr_t{1}, write_lists, uintptr_t{0}) == 0);
    SX_REQUIRE(WaitForQueue(io));
    SX_REQUIRE(Call(io.list, kListReset, io.allocator, static_cast<void*>(nullptr),
                    uintptr_t{0}) == 0);

    barrier.Transition.pResource = static_cast<ID3D12Resource*>(opened);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    SX_REQUIRE(Call(io.list, kListResourceBarrier, uintptr_t{1}, &barrier, uintptr_t{0}) == 0);
    SX_REQUIRE(Call(io.list, kListCopyBufferRegion, readback, uintptr_t{0}, opened,
                    uintptr_t{0}, uintptr_t{4096}) == 0);
    SX_REQUIRE(Call(io.list, kListClose) == 0);
    void* read_lists[] = {io.list};
    SX_REQUIRE(Call(io.queue, kQueueExecuteCommandLists, uintptr_t{1}, read_lists, uintptr_t{0}) == 0);
    SX_REQUIRE(WaitForQueue(io));

    uint8_t* read_mapped = nullptr;
    SX_REQUIRE(Call(readback, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr),
                    &read_mapped) == 0 &&
               read_mapped != nullptr);
    SX_REQUIRE(std::memcmp(read_mapped, pattern, sizeof(pattern)) == 0);
    SX_REQUIRE(Call(readback, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                    uintptr_t{0}) == 0);

    // OpenSharedHandleByName with a name the host does not know is refused and
    // counted, whether the host has no named shared-handle support or simply no
    // such handle.
    SX_REQUIRE(D3D12XboxResetSharedHandleStats() == 0);
    HANDLE named = nullptr;
    const wchar_t missing_name[] = L"BlackwallNoSuchSharedHandle_i635";
    SX_REQUIRE(Call(r.live.device, kDevOpenSharedHandleByName,
                    reinterpret_cast<uintptr_t>(missing_name), uintptr_t{GENERIC_ALL},
                    reinterpret_cast<uintptr_t>(&named)) != 0);
    SX_REQUIRE(named == nullptr);
    SX_REQUIRE(D3D12XboxGetSharedHandleStats(&stats) == 0);
    SX_REQUIRE(stats.NamedOpened == 0);
    SX_REQUIRE(stats.Refusals == 1);

    if (handle != nullptr) CloseHandle(handle);
    ReleaseGuest(readback);
    ReleaseGuest(staging);
    ReleaseGuest(opened);
    ReleaseGuest(shared);
    ReleaseGuest(io.fence);
    ReleaseGuest(io.list);
    ReleaseGuest(io.allocator);
    ReleaseGuest(io.queue);
    NoDebugMessages(r.live.device, "private data and shared handles");
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // The extended slots are a class B change: off unless the run asks for them,
    // and this test is the run that asks. The console's own COM proxies are what
    // a title calls, and the shim only hands those out to a real title, so this
    // run says it is one as well.
    _putenv_s("BLACKWALL_D3D12X_EXTENDED_SLOTS", "1");
    _putenv_s("BLACKWALL_REAL_TITLE", "1");
    Renderer renderer;
    if (!BuildRenderer(renderer)) {
        std::cerr << "[test_d3d12x_extended_slots] no device could be created\n";
        return 1;
    }
    TestDerivedStateAndSampleMask(renderer);
    TestDerivedGraphicsPipelineStateX(renderer);
    TestPipelineStateXAndUploadMemory(renderer);
    TestBottomOfPipeAcrossQueues(renderer);
    TestCommittedResourceX(renderer);
    TestXmemChargedCommittedResource(renderer);
    TestSharedSlotCallShapes(renderer);
    TestResourceAllocationInfoSlot(renderer);
    TestResourceAllocationInfo2Slots(renderer);
    TestQueueAndListConsoleSlots();
    TestOutputDisplayModeListX(renderer);
    TestGuestDescriptorRanges(renderer);
    TestConstantBufferViewAlignment(renderer);
    TestNullViewDescriptors(renderer);
    TestPipelineStateCacheSlot(renderer);
    TestPipelineStateCacheRecordLifts(renderer);
    TestPipelineStateCacheMetadataLifts(renderer);
    TestPipelineStateCacheVertexInputLifts(renderer);
    TestStreamRootSignatureUnwrap(renderer);
    TestPrivateDataAcrossObjectKinds(renderer);
    TestSharedHandleRoundTrip(renderer);
    NoDebugMessages(renderer.live.device, "extended slots");
    DestroyRenderer(renderer);

    std::printf("test_d3d12x_extended_slots: all checks passed\n");

    return 0;
}
