// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers stage CORE-E3 of docs/AAA_READINESS.md: the D3D12.X vtable slot
// telemetry, the TDR / device-removal diagnostics with the software command
// breadcrumb ring, and an end-to-end synthetic Gen9 frame bring-up loop.
//
// The run has five parts, each of which must pass on whatever adapter the
// environment names: WARP by default, a discrete adapter when
// BLACKWALL_PREFER_WARP is 0.
//
// Part A lifts a synthetic RDNA2 compute program to DXIL, has the system dxil.dll
// judge the container, checks that the shim's own translation hands that exact
// container to the host, and then compiles and dispatches it on the device. That
// is the dxil.dll-validated stage of the loop.
//
// Part B is the frame bring-up loop itself: a descriptor heap, a graphics and a
// compute console root signature, a graphics and a compute pipeline state built
// from HLSL stages, a compute dispatch whose results are read back and checked
// value by value, and a frame rendered into an offscreen target whose readback is
// checked and whose hash is stable across two runs. What the D3D12 debug layer
// stored for it is drained from ID3D12InfoQueue and asserted empty.
//
// Part C drives the extended slots of the device, command queue and command list
// proxies: each must answer the explicit diagnostic HRESULT without faulting, and
// the telemetry must name the exact interface and slot and the exact hit count.
//
// Part D creates an isolated WARP device of its own, records commands and a
// submission on it, removes that device through ID3D12Device5::RemoveDevice, and
// checks that the removal reason, the breadcrumb ring and the formatted summary
// all capture it - and that the shim refuses the next submission with the removal
// reason instead of calling into the removed device. The host GPU is never the
// device that is removed here.
//
// Part E brings up a shadowed buffer through the guest COM path: the buffer is
// created on a heap the CPU cannot map, mapped through its CPU copy, written,
// and its dirty pages are taken, which is what a submission copies to the device.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/runtime/tdr_diagnostics.h"

#if defined(_WIN32)
#include <d3d12.h>
#include <dxgi1_6.h>
#endif

#define SX_CHECK(cond)                                                              \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::cerr << "[test_title_bringup_tdr] FAILED: " #cond << " at line "   \
                      << __LINE__ << "\n";                                         \
            return 1;                                                               \
        }                                                                           \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                           \
    do {                                                                            \
        const auto _a = (a);                                                        \
        const auto _b = (b);                                                        \
        if (!(_a == _b)) {                                                          \
            std::cerr << "[test_title_bringup_tdr] FAILED: " #a " == " #b           \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__     \
                      << "\n";                                                      \
            return 1;                                                               \
        }                                                                           \
    } while (0)

namespace {

#if defined(_WIN32)

// ---------------------------------------------------------------------------
// The synthetic stages and the helpers that build them
// ---------------------------------------------------------------------------

const char* const kVertexSource = R"(
struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };
VSOut main(uint vid : SV_VertexID) {
    float2 p[3] = { float2(0.0, 0.7), float2(0.7, -0.7), float2(-0.7, -0.7) };
    float4 c[3] = { float4(0.9, 0.3, 0.6, 1.0), float4(0.3, 0.5, 0.9, 1.0), float4(0.2, 0.8, 0.4, 1.0) };
    VSOut o;
    o.pos = float4(p[vid], 0.0, 1.0);
    o.col = c[vid];
    return o;
}
)";

const char* const kPixelSource = R"(
struct PSIn { float4 pos : SV_POSITION; float4 col : COLOR0; };
float4 main(PSIn i) : SV_TARGET { return i.col; }
)";

const char* const kComputeSource = R"(
cbuffer Params : register(b0) { uint multiplier; uint bias; };
RWByteAddressBuffer OutBuf : register(u0);
[numthreads(16, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint val = tid.x * multiplier + bias;
    OutBuf.Store(tid.x * 4, val);
}
)";

// The words of an RDNA2 compute program that moves one VGPR and ends. It is the
// smallest program the lifter accepts, which is what makes it a clean stage for
// dxil.dll to judge.
void PushWord(std::vector<uint8_t>& buf, uint32_t value) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFFu));
}

blackwall::rdna2::NativeProgram MakeComputeProgram(uint8_t source_vgpr) {
    blackwall::rdna2::NativeProgram program;
    program.stage = blackwall::rdna2::HwStage::Cs;
    program.wave64 = false;
    program.threads = {64u, 1u, 1u};
    program.vgprs = 8;
    program.sgprs = 8;
    PushWord(program.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | source_vgpr);  // v_mov_b32
    PushWord(program.code, (0x17Fu << 23) | (1u << 16));                          // s_endpgm
    return program;
}

// ---------------------------------------------------------------------------
// A device, and what the debug layer stored for it
// ---------------------------------------------------------------------------

bool CreateLiveDevice(bool prefer_warp, bool debug_layer, uint64_t* out_handle) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = prefer_warp ? 1u : 0u;
    params.ProcessDebugFlags = debug_layer ? 1u : 0u;
    return D3D12XboxCreateSyntheticDevice(&params, out_handle) == 0 && *out_handle != 0;
}

struct DebugMessages {
    bool available = false;
    uint32_t corruptions = 0;
    uint32_t errors = 0;
};

DebugMessages CountDebugMessages(uint64_t device_handle) {
    DebugMessages counts;
    void* native = nullptr;
    if (D3D12XboxGetNativeDevice(device_handle, &native) != 0 || native == nullptr) {
        return counts;
    }
    auto* device = static_cast<ID3D12Device*>(native);
    ID3D12InfoQueue* info = nullptr;
    const bool have_info = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&info))) && info;
    device->Release();
    if (!have_info) {
        return counts;
    }
    counts.available = true;
    const UINT64 stored = info->GetNumStoredMessages();
    for (UINT64 i = 0; i < stored; ++i) {
        SIZE_T length = 0;
        if (FAILED(info->GetMessage(i, nullptr, &length)) || length == 0) continue;
        std::vector<char> bytes(length);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
        if (FAILED(info->GetMessage(i, message, &length))) continue;
        if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
            ++counts.corruptions;
            std::cerr << "[test_title_bringup_tdr] debug corruption: "
                      << (message->pDescription ? message->pDescription : "") << "\n";
        } else if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
            ++counts.errors;
            std::cerr << "[test_title_bringup_tdr] debug error: "
                      << (message->pDescription ? message->pDescription : "") << "\n";
        }
    }
    info->ClearStoredMessages();
    info->Release();
    return counts;
}

// The error state of a device, drained so one part cannot be judged on another's
// messages.
bool AssertCleanDebugLayer(uint64_t device_handle, const char* stage) {
    const DebugMessages debug = CountDebugMessages(device_handle);
    if (!debug.available) {
        std::cout << "[test_title_bringup_tdr] no debug layer on this host, nothing drained for "
                  << stage << "\n";
        return true;
    }
    if (debug.corruptions != 0 || debug.errors != 0) {
        std::cerr << "[test_title_bringup_tdr] " << stage << " left " << debug.corruptions
                  << " corruption(s) and " << debug.errors << " error(s)\n";
        return false;
    }
    return true;
}

bool CreateConsoleRootSignatures(uint64_t device, uint64_t* out_graphics, uint64_t* out_compute) {
    D3D12XBOX_ROOT_SIGNATURE_DESC graphics{};
    if (D3D12XboxCreateRootSignature(device, &graphics, out_graphics) != 0) return false;
    D3D12XBOX_ROOT_SIGNATURE_DESC compute{};
    compute.NumRootConstants32Bit = 2;
    compute.NumUavs = 1;
    return D3D12XboxCreateRootSignature(device, &compute, out_compute) == 0;
}

// ---------------------------------------------------------------------------
// Part A: a dxil.dll-validated RDNA2 stage, run through the shim
// ---------------------------------------------------------------------------

int TestValidatedStageReachesTheGpu() {
    std::vector<uint8_t> lifted;
    const blackwall::rdna2::NativeProgram program = MakeComputeProgram(1u);
    SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(program, lifted).ok());
    SX_CHECK(!lifted.empty());

    // 1. The real validator judges the container this build lifted.
    const blackwall::dxil::DxilValidationResult verdict =
        blackwall::dxil::ValidateDxbcContainer(lifted);
    SX_CHECK(verdict.available);
    SX_CHECK(verdict.passed);
    std::cout << "[test_title_bringup_tdr] the lifted container is accepted by dxil.dll"
              << (verdict.dll_path.empty() ? "" : (" from " + verdict.dll_path)) << "\n";

    // 2. The shim translates a container that carries no console-private chunk by
    //    passing it through, so the bytes the driver compiles are the bytes the
    //    validator judged.
    blackwall::ShaderTranslationResult translated{};
    SX_CHECK(blackwall::TranslateXboxShaderToPc(lifted, translated).ok());
    SX_CHECK(translated.pc_bytecode == lifted);

    // 3. The device compiles that container and runs it, when the host accepts
    //    the wave the module declares. A host whose supported wave lane count is
    //    narrower than the module's would refuse the module at pipeline-creation
    //    time, and that is the host's own limit and not the runner's: the check
    //    below is the same one the debug layer applies, so the run says which of
    //    the two cases it is instead of blaming the stage.
    uint64_t device = 0;
    SX_CHECK(CreateLiveDevice(true, true, &device));
    uint64_t graphics_root = 0;
    uint64_t compute_root = 0;
    SX_CHECK(CreateConsoleRootSignatures(device, &graphics_root, &compute_root));

    // The lifted program is a 32-lane program, so the module declares wave 32.
    const uint32_t declared_wave = 32u;
    uint32_t wave_lane_max = 0;
    {
        void* native = nullptr;
        SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native), 0);
        SX_CHECK(native != nullptr);
        auto* host_device = static_cast<ID3D12Device*>(native);
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 options{};
        if (SUCCEEDED(host_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options,
                                                       sizeof(options)))) {
            wave_lane_max = options.WaveLaneCountMax;
        }
        host_device->Release();
    }
    if (wave_lane_max < declared_wave) {
        std::cout << "[test_title_bringup_tdr] this host supports waves of at most " << wave_lane_max
                  << " lanes, so the " << declared_wave
                  << "-lane validated module is validated and translated here but not compiled; "
                     "the frame loop below runs the executed stages\n";
        const bool clean = AssertCleanDebugLayer(device, "the validated compute stage");
        SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
        SX_CHECK(clean);
        return 0;
    }

    D3D12XBOX_COMPUTE_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = compute_root;
    pso_desc.CS = {lifted.data(), lifted.size()};
    uint64_t pso = 0;
    const int32_t pso_status = D3D12XboxCreateComputePipelineState(device, &pso_desc, &pso);
    if (pso_status != 0) {
        std::cerr << "[test_title_bringup_tdr] the validated stage was refused: 0x" << std::hex
                  << static_cast<uint32_t>(pso_status) << std::dec << ", container "
                  << lifted.size() << " bytes, host wave lanes " << wave_lane_max << "\n";
        AssertCleanDebugLayer(device, "the validated compute pipeline");
        return 1;
    }

    uint32_t values[16] = {};
    SX_CHECK_EQ(D3D12XboxDispatchCompute(device, pso, 1, 1, 1, nullptr, 0, values,
                                         static_cast<uint32_t>(sizeof(values))),
                0);

    D3D12XBOX_TDR_DIAGNOSTICS diagnostics{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(device, &diagnostics), 0);
    SX_CHECK_EQ(diagnostics.DeviceRemoved, uint32_t{0});
    SX_CHECK_EQ(diagnostics.DeviceRemovedReason, int32_t{0});

    const bool clean = AssertCleanDebugLayer(device, "the validated compute stage");
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    SX_CHECK(clean);
    std::cout << "[test_title_bringup_tdr] the dxil.dll-validated compute stage compiled on the "
                 "device and was dispatched with no debug-layer error\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Part B: the synthetic frame bring-up loop
// ---------------------------------------------------------------------------

int TestSyntheticFrameBringUp() {
    std::vector<uint8_t> vertex;
    std::vector<uint8_t> pixel;
    std::vector<uint8_t> compute;
    SX_CHECK(blackwall::CompileHlslToDxbc(kVertexSource, "main", "vs_5_0", vertex).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kPixelSource, "main", "ps_5_0", pixel).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kComputeSource, "main", "cs_5_0", compute).ok());

    uint64_t device = 0;
    SX_CHECK(CreateLiveDevice(true, true, &device));

    // A descriptor heap is part of the bring-up: the console title allocates one
    // and addresses its entries by the increment the device reports.
    D3D12XBOX_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 8;
    heap_desc.ShaderVisible = 1;
    uint64_t heap = 0;
    SX_CHECK_EQ(D3D12XboxCreateDescriptorHeap(device, &heap_desc, &heap), 0);
    const uint32_t increment =
        D3D12XboxGetDescriptorHandleIncrementSize(device, D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    SX_CHECK(increment > 0);

    uint64_t graphics_root = 0;
    uint64_t compute_root = 0;
    SX_CHECK(CreateConsoleRootSignatures(device, &graphics_root, &compute_root));

    D3D12XBOX_GRAPHICS_PSO_DESC graphics_desc{};
    graphics_desc.RootSignatureHandle = graphics_root;
    graphics_desc.VS = {vertex.data(), vertex.size()};
    graphics_desc.PS = {pixel.data(), pixel.size()};
    graphics_desc.RtvFormat = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
    uint64_t graphics_pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(device, &graphics_desc, &graphics_pso), 0);

    D3D12XBOX_COMPUTE_PSO_DESC compute_desc{};
    compute_desc.RootSignatureHandle = compute_root;
    compute_desc.CS = {compute.data(), compute.size()};
    uint64_t compute_pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateComputePipelineState(device, &compute_desc, &compute_pso), 0);

    SX_CHECK_EQ(D3D12XboxResetTdrDiagnostics(device), 0);

    // The dispatch's results are what proves the GPU ran the compute stage.
    uint32_t values[16] = {};
    const uint32_t constants[2] = {7u, 100u};
    SX_CHECK_EQ(D3D12XboxDispatchCompute(device, compute_pso, 1, 1, 1, constants, 2, values,
                                         static_cast<uint32_t>(sizeof(values))),
                0);
    for (uint32_t i = 0; i < 16; ++i) {
        if (values[i] != i * 7u + 100u) {
            std::cerr << "[test_title_bringup_tdr] the dispatch at " << i << " reads back as "
                      << values[i] << ", expected " << i * 7u + 100u << "\n";
            return 1;
        }
    }

    // The frame is drawn and read back, and its hash is stable.
    uint64_t hash_a = 0;
    SX_CHECK_EQ(D3D12XboxRenderWithPipelineState(device, graphics_pso, 128, 128, 3, nullptr,
                                                 &hash_a),
                0);
    SX_CHECK(hash_a != 0);
    uint64_t hash_b = 0;
    SX_CHECK_EQ(D3D12XboxRenderWithPipelineState(device, graphics_pso, 128, 128, 3, nullptr,
                                                 &hash_b),
                0);
    SX_CHECK_EQ(hash_a, hash_b);

    // The breadcrumbs name the commands that ran and the submissions they were in.
    D3D12XBOX_TDR_DIAGNOSTICS diagnostics{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(device, &diagnostics), 0);
    SX_CHECK_EQ(diagnostics.DeviceRemoved, uint32_t{0});
    SX_CHECK(diagnostics.BreadcrumbsRecorded >= 6);
    SX_CHECK(diagnostics.Submissions >= 2);
    SX_CHECK_EQ(diagnostics.LastCommandKind, uint32_t{D3D12XBOX_COMMAND_KIND_DRAW_INSTANCED});
    SX_CHECK_EQ(diagnostics.LastPipelineStateHandle, graphics_pso);
    SX_CHECK_EQ(diagnostics.LastRootSignatureHandle, graphics_root);

    D3D12XBOX_COMMAND_BREADCRUMB breadcrumbs[D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY] = {};
    uint32_t breadcrumb_count = 0;
    SX_CHECK_EQ(D3D12XboxGetCommandBreadcrumbs(device, breadcrumbs,
                                               D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY,
                                               &breadcrumb_count),
                0);
    SX_CHECK(breadcrumb_count >= 6);
    bool saw_dispatch = false;
    bool saw_draw = false;
    for (uint32_t i = 0; i < breadcrumb_count; ++i) {
        if (breadcrumbs[i].Kind == D3D12XBOX_COMMAND_KIND_DISPATCH) saw_dispatch = true;
        if (breadcrumbs[i].Kind == D3D12XBOX_COMMAND_KIND_DRAW_INSTANCED) saw_draw = true;
    }
    SX_CHECK(saw_dispatch);
    SX_CHECK(saw_draw);

    const bool clean = AssertCleanDebugLayer(device, "the synthetic frame");
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    SX_CHECK(clean);
    std::cout << "[test_title_bringup_tdr] the synthetic Gen9 frame: descriptor heap increment "
              << increment << ", compute readback 3*7+100, frame hash 0x" << std::hex << hash_a
              << std::dec << ", " << breadcrumb_count << " breadcrumbs in "
              << diagnostics.Submissions << " submissions, no debug-layer error\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Part C: the vtable slot telemetry
// ---------------------------------------------------------------------------

template <typename Fn>
Fn GuestSlot(void* object, uint32_t slot) {
    auto* vtable = *reinterpret_cast<void***>(object);
    return reinterpret_cast<Fn>(vtable[slot]);
}

int TestVtableSlotTelemetry() {
    using FourArgFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
    using CreateQueueFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
    using CreateAllocFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
    using CreateListFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                                      uintptr_t);

    uint64_t device = 0;
    SX_CHECK(CreateLiveDevice(true, false, &device));
    void* guest = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest), 0);
    SX_CHECK(guest != nullptr);

    SX_CHECK_EQ(D3D12XboxResetVtableSlotTelemetry(), 0);

    // The device's slot 33 (OpenSharedHandleByName) is one the host has no
    // method for on this proxy. Slot 42 is wired by #145's COM parity, so it is
    // no longer an unimplemented slot to probe.
    const intptr_t device_result = GuestSlot<FourArgFn>(guest, 33)(guest, 0, 0, 0);
    SX_CHECK_EQ(static_cast<int32_t>(device_result), static_cast<int32_t>(0x80004001u));

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const IID queue_iid = __uuidof(ID3D12CommandQueue);
    const IID allocator_iid = __uuidof(ID3D12CommandAllocator);
    const IID list_iid = __uuidof(ID3D12GraphicsCommandList);
    void* queue = nullptr;
    SX_CHECK_EQ(GuestSlot<CreateQueueFn>(guest, 8)(guest,
                                                   reinterpret_cast<uintptr_t>(&queue_desc),
                                                   reinterpret_cast<uintptr_t>(&queue_iid),
                                                   reinterpret_cast<uintptr_t>(&queue)),
                0);
    SX_CHECK(queue != nullptr);

    void* allocator = nullptr;
    SX_CHECK_EQ(GuestSlot<CreateAllocFn>(guest, 9)(guest, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                   reinterpret_cast<uintptr_t>(&allocator_iid),
                                                   reinterpret_cast<uintptr_t>(&allocator)),
                0);
    SX_CHECK(allocator != nullptr);

    void* list = nullptr;
    SX_CHECK_EQ(GuestSlot<CreateListFn>(guest, 12)(guest, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                   reinterpret_cast<uintptr_t>(allocator), 0,
                                                   reinterpret_cast<uintptr_t>(&list_iid),
                                                   reinterpret_cast<uintptr_t>(&list)),
                0);
    SX_CHECK(list != nullptr);

    // The queue's slot 21 and the command list's slot 70 are extended slots of the
    // console's vtables that the host has no method for. Queue slot 20 is the
    // later SDK's GetDesc and is wired by #145, so the probe uses 21.
    SX_CHECK_EQ(static_cast<int32_t>(GuestSlot<FourArgFn>(queue, 21)(queue, 0, 0, 0)),
                static_cast<int32_t>(0x80004001u));
    SX_CHECK_EQ(static_cast<int32_t>(GuestSlot<FourArgFn>(list, 70)(list, 0, 0, 0)),
                static_cast<int32_t>(0x80004001u));

    D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY entries[64] = {};
    uint32_t count = 0;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotTelemetry(entries, 64, &count), 0);
    SX_CHECK_EQ(count, uint32_t{3});

    const D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY* device_entry = nullptr;
    const D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY* queue_entry = nullptr;
    const D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY* list_entry = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        if (entries[i].InterfaceKind == D3D12XBOX_VTABLE_INTERFACE_DEVICE) device_entry = &entries[i];
        if (entries[i].InterfaceKind == D3D12XBOX_VTABLE_INTERFACE_COMMAND_QUEUE) queue_entry = &entries[i];
        if (entries[i].InterfaceKind == D3D12XBOX_VTABLE_INTERFACE_GRAPHICS_COMMAND_LIST) list_entry = &entries[i];
    }
    SX_CHECK(device_entry && queue_entry && list_entry);
    SX_CHECK_EQ(device_entry->Slot, uint32_t{33});
    SX_CHECK_EQ(queue_entry->Slot, uint32_t{21});
    SX_CHECK_EQ(list_entry->Slot, uint32_t{70});
    SX_CHECK_EQ(device_entry->CallCount, uint64_t{1});
    SX_CHECK_EQ(queue_entry->CallCount, uint64_t{1});
    SX_CHECK_EQ(list_entry->CallCount, uint64_t{1});
    // The probes happened in the order they were made, which is what the sequence
    // numbers say.
    SX_CHECK(device_entry->LastSequence < queue_entry->LastSequence);
    SX_CHECK(queue_entry->LastSequence < list_entry->LastSequence);

    // A null answer buffer asks only for the count.
    uint32_t count_only = 0;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotTelemetry(nullptr, 0, &count_only), 0);
    SX_CHECK_EQ(count_only, uint32_t{3});
    SX_CHECK_EQ(D3D12XboxResetVtableSlotTelemetry(), 0);
    SX_CHECK_EQ(D3D12XboxGetVtableSlotTelemetry(nullptr, 0, &count_only), 0);
    SX_CHECK_EQ(count_only, uint32_t{0});

    // The proxies are released in the order a title would: the list, then the
    // allocator, the queue and the device object.
    GuestSlot<FourArgFn>(list, 2)(list, 0, 0, 0);
    GuestSlot<FourArgFn>(allocator, 2)(allocator, 0, 0, 0);
    GuestSlot<FourArgFn>(queue, 2)(queue, 0, 0, 0);
    GuestSlot<FourArgFn>(guest, 2)(guest, 0, 0, 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    std::cout << "[test_title_bringup_tdr] the extended device/queue/cmdlist slots answered "
                 "E_NOTIMPL and the telemetry named slots 33/21/70 with one hit each\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Part D: the TDR / device-removal capture, on an isolated WARP device
// ---------------------------------------------------------------------------

int TestTdrCapture() {
    // This device is removed on purpose, so it is always WARP and never the host
    // GPU. The environment override is set aside for the creation only, and put
    // back exactly as it was.
    std::string saved_env;
    const char* existing = std::getenv("BLACKWALL_PREFER_WARP");
    const bool had_env = existing != nullptr;
    if (had_env) saved_env = existing;
    _putenv_s("BLACKWALL_PREFER_WARP", "");
    uint64_t device = 0;
    const bool created = CreateLiveDevice(true, false, &device);
    if (had_env) {
        _putenv_s("BLACKWALL_PREFER_WARP", saved_env.c_str());
    } else {
        _putenv_s("BLACKWALL_PREFER_WARP", "");
    }
    SX_CHECK(created);

    std::vector<uint8_t> compute;
    SX_CHECK(blackwall::CompileHlslToDxbc(kComputeSource, "main", "cs_5_0", compute).ok());
    uint64_t graphics_root = 0;
    uint64_t compute_root = 0;
    SX_CHECK(CreateConsoleRootSignatures(device, &graphics_root, &compute_root));
    D3D12XBOX_COMPUTE_PSO_DESC compute_desc{};
    compute_desc.RootSignatureHandle = compute_root;
    compute_desc.CS = {compute.data(), compute.size()};
    uint64_t compute_pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateComputePipelineState(device, &compute_desc, &compute_pso), 0);

    // Commands are recorded and submitted before the removal, so the ring holds
    // what the device was last asked to run.
    const uint32_t constants[2] = {3u, 5u};
    uint32_t values[4] = {};
    SX_CHECK_EQ(D3D12XboxDispatchCompute(device, compute_pso, 1, 1, 1, constants, 2, values,
                                         sizeof(values)),
                0);
    D3D12XBOX_TDR_DIAGNOSTICS healthy{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(device, &healthy), 0);
    SX_CHECK_EQ(healthy.DeviceRemoved, uint32_t{0});
    SX_CHECK(healthy.BreadcrumbsRecorded >= 2);
    SX_CHECK_EQ(healthy.LastCommandKind, uint32_t{D3D12XBOX_COMMAND_KIND_DISPATCH});
    SX_CHECK_EQ(healthy.LastPipelineStateHandle, compute_pso);

    // The removal itself: this device only, through the host's own simulation.
    void* native = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native), 0);
    SX_CHECK(native != nullptr);
    auto* host_device = static_cast<ID3D12Device*>(native);
    ID3D12Device5* device5 = nullptr;
    SX_CHECK(SUCCEEDED(host_device->QueryInterface(IID_PPV_ARGS(&device5))) && device5 != nullptr);
    device5->RemoveDevice();
    device5->Release();
    host_device->Release();

    D3D12XBOX_TDR_DIAGNOSTICS removed{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(device, &removed), 0);
    SX_CHECK_EQ(removed.DeviceRemoved, uint32_t{1});
    SX_CHECK_EQ(removed.DeviceRemovedReason, static_cast<int32_t>(0x887A0005u));
    SX_CHECK(removed.BreadcrumbsRecorded >= 2);
    SX_CHECK_EQ(removed.LastCommandKind, uint32_t{D3D12XBOX_COMMAND_KIND_DISPATCH});
    std::cout << "[test_title_bringup_tdr] the removed device reports "
              << blackwall::runtime::DeviceRemovalReasonName(removed.DeviceRemovedReason)
              << ", " << removed.BreadcrumbsRecorded << " breadcrumbs, DRED "
              << (removed.DredSupported ? "captured" : "not available on this host") << "\n";

    // The ring still names the dispatch, oldest first.
    D3D12XBOX_COMMAND_BREADCRUMB breadcrumbs[D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY] = {};
    uint32_t breadcrumb_count = 0;
    SX_CHECK_EQ(D3D12XboxGetCommandBreadcrumbs(device, breadcrumbs,
                                               D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY,
                                               &breadcrumb_count),
                0);
    SX_CHECK(breadcrumb_count >= 2);
    SX_CHECK_EQ(breadcrumbs[breadcrumb_count - 1].Kind,
                uint32_t{D3D12XBOX_COMMAND_KIND_DISPATCH});

    // A call that would reach the removed device is refused with its own removal
    // reason instead of being forwarded, so nothing faults here.
    uint32_t after[8] = {};
    const int32_t refusal =
        D3D12XboxDispatchCompute(device, compute_pso, 1, 1, 1, constants, 2, after,
                                 sizeof(after));
    SX_CHECK_EQ(refusal, static_cast<int32_t>(0x887A0005u));

    // The formatted summary is the same diagnostics as text. Its length is
    // answered whether or not a buffer is given.
    const int32_t needed = D3D12XboxFormatTdrDiagnostics(device, nullptr, 0);
    SX_CHECK(needed > 0);
    std::vector<char> text(static_cast<size_t>(needed) + 1u, '\0');
    SX_CHECK_EQ(D3D12XboxFormatTdrDiagnostics(device, text.data(),
                                              static_cast<uint32_t>(text.size())),
                needed);
    const std::string summary(text.data());
    SX_CHECK(summary.find("device removed: yes") != std::string::npos);
    SX_CHECK(summary.find("DXGI_ERROR_DEVICE_REMOVED") != std::string::npos);
    SX_CHECK(summary.find("dispatch") != std::string::npos);
    // A buffer one byte short is truncated and still terminated.
    char short_text[8] = {};
    SX_CHECK_EQ(D3D12XboxFormatTdrDiagnostics(device, short_text, sizeof(short_text)), needed);
    SX_CHECK_EQ(std::strlen(short_text), sizeof(short_text) - 1u);

    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    std::cout << "[test_title_bringup_tdr] the TDR capture: removal reason, breadcrumb ring and "
                 "formatted summary agree, and the next submission was refused with the removal "
                 "reason without a fault\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Part E: a shadowed buffer's bring-up through the guest COM path
// ---------------------------------------------------------------------------

int TestShadowedBufferBringUp() {
    using FourArgFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
    using CreateResourceFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                                         uintptr_t, uintptr_t, uintptr_t);
    using CreateQueueFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
    using CreateAllocFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
    using CreateListFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                                      uintptr_t);

    uint64_t device = 0;
    SX_CHECK(CreateLiveDevice(true, true, &device));
    void* guest = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest), 0);
    SX_CHECK(guest != nullptr);

    D3D12_HEAP_PROPERTIES heap_properties{};
    heap_properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_properties.CreationNodeMask = 1;
    heap_properties.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC resource_desc{};
    resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resource_desc.Width = 8192;
    resource_desc.Height = 1;
    resource_desc.DepthOrArraySize = 1;
    resource_desc.MipLevels = 1;
    resource_desc.Format = DXGI_FORMAT_UNKNOWN;
    resource_desc.SampleDesc.Count = 1;
    resource_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    resource_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    void* resource = nullptr;
    const IID resource_iid = __uuidof(ID3D12Resource);
    SX_CHECK_EQ(GuestSlot<CreateResourceFn>(guest, 27)(
                    guest, reinterpret_cast<uintptr_t>(&heap_properties), 0,
                    reinterpret_cast<uintptr_t>(&resource_desc), D3D12_RESOURCE_STATE_COMMON, 0,
                    reinterpret_cast<uintptr_t>(&resource_iid),
                    reinterpret_cast<uintptr_t>(&resource)),
                0);
    SX_CHECK(resource != nullptr);

    D3D12XBOX_SHADOW_SYNC_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&stats), 0);
    SX_CHECK(stats.ShadowBuffers >= 1);
    SX_CHECK(stats.ShadowBytes >= 8192);

    // The buffer is written through its CPU copy. The host resource is on a heap
    // the CPU cannot map, so what a shader reads is what this write leaves.
    const uint64_t gpu_address =
        static_cast<uint64_t>(GuestSlot<FourArgFn>(resource, 11)(resource, 0, 0, 0));
    SX_CHECK(gpu_address != 0);
    void* mapped = nullptr;
    D3D12_RANGE read_range{0, 0};
    SX_CHECK_EQ(GuestSlot<FourArgFn>(resource, 8)(
                    resource, 0, reinterpret_cast<uintptr_t>(&read_range),
                    reinterpret_cast<uintptr_t>(&mapped)),
                0);
    SX_CHECK(mapped != nullptr);
    std::memset(mapped, 0x5A, 64);
    SX_CHECK_EQ(GuestSlot<FourArgFn>(resource, 9)(resource, 0, 0, 0), 0);

    // A submission is where the pages the title wrote are copied to the resource.
    // The list carries no command of its own: the copy the runner records is the
    // one the watch asked for.
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const IID queue_iid = __uuidof(ID3D12CommandQueue);
    const IID allocator_iid = __uuidof(ID3D12CommandAllocator);
    const IID list_iid = __uuidof(ID3D12GraphicsCommandList);
    void* queue = nullptr;
    SX_CHECK_EQ(GuestSlot<CreateQueueFn>(guest, 8)(guest,
                                                   reinterpret_cast<uintptr_t>(&queue_desc),
                                                   reinterpret_cast<uintptr_t>(&queue_iid),
                                                   reinterpret_cast<uintptr_t>(&queue)),
                0);
    SX_CHECK(queue != nullptr);
    void* allocator = nullptr;
    SX_CHECK_EQ(GuestSlot<CreateAllocFn>(guest, 9)(guest, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                   reinterpret_cast<uintptr_t>(&allocator_iid),
                                                   reinterpret_cast<uintptr_t>(&allocator)),
                0);
    SX_CHECK(allocator != nullptr);
    void* list = nullptr;
    SX_CHECK_EQ(GuestSlot<CreateListFn>(guest, 12)(guest, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                   reinterpret_cast<uintptr_t>(allocator), 0,
                                                   reinterpret_cast<uintptr_t>(&list_iid),
                                                   reinterpret_cast<uintptr_t>(&list)),
                0);
    SX_CHECK(list != nullptr);
    SX_CHECK_EQ(GuestSlot<FourArgFn>(list, 9)(list, 0, 0, 0), 0);  // Close

    void* lists[1] = {list};
    SX_CHECK_EQ(GuestSlot<FourArgFn>(queue, 10)(queue, 1,
                                                reinterpret_cast<uintptr_t>(lists), 0),
                0);

    D3D12XBOX_SHADOW_SYNC_STATS after{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&after), 0);
    SX_CHECK(after.Uploads >= 1);
    SX_CHECK(after.UploadRanges >= 1);
    SX_CHECK(after.UploadBytes >= 4096);

    // The submission is asynchronous, so the queue is drained on a fence of its
    // own before anything it still holds is released.
    using CreateFenceFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    const IID fence_iid = __uuidof(ID3D12Fence);
    void* fence = nullptr;
    SX_CHECK_EQ(GuestSlot<CreateFenceFn>(guest, 36)(guest, 0, 0,
                                                    reinterpret_cast<uintptr_t>(&fence_iid),
                                                    reinterpret_cast<uintptr_t>(&fence)),
                0);
    SX_CHECK(fence != nullptr);
    SX_CHECK_EQ(GuestSlot<FourArgFn>(queue, 16)(queue, reinterpret_cast<uintptr_t>(fence), 1, 0),
                0);
    HANDLE drained = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    SX_CHECK(drained != nullptr);
    SX_CHECK_EQ(GuestSlot<FourArgFn>(fence, 9)(fence, 1,
                                               reinterpret_cast<uintptr_t>(drained), 0),
                0);
    WaitForSingleObject(drained, 30000);
    CloseHandle(drained);
    SX_CHECK(GuestSlot<FourArgFn>(fence, 8)(fence, 0, 0, 0) >= 1);

    GuestSlot<FourArgFn>(fence, 2)(fence, 0, 0, 0);
    GuestSlot<FourArgFn>(list, 2)(list, 0, 0, 0);
    GuestSlot<FourArgFn>(allocator, 2)(allocator, 0, 0, 0);
    GuestSlot<FourArgFn>(queue, 2)(queue, 0, 0, 0);
    GuestSlot<FourArgFn>(resource, 2)(resource, 0, 0, 0);
    GuestSlot<FourArgFn>(guest, 2)(guest, 0, 0, 0);
    const bool clean = AssertCleanDebugLayer(device, "the shadowed buffer");
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    SX_CHECK(clean);
    std::cout << "[test_title_bringup_tdr] the shadowed buffer upload: " << stats.ShadowBuffers
              << " shadowed buffer(s), " << after.Uploads << " upload(s) carrying "
              << after.UploadRanges << " range(s) and " << after.UploadBytes << " bytes\n";
    return 0;
}

#endif  // defined(_WIN32)

}  // namespace

int main() {
#if defined(_WIN32)
    if (TestValidatedStageReachesTheGpu() != 0) return 1;
    if (TestSyntheticFrameBringUp() != 0) return 1;
    if (TestVtableSlotTelemetry() != 0) return 1;
    if (TestTdrCapture() != 0) return 1;
    if (TestShadowedBufferBringUp() != 0) return 1;
#else
    std::cout << "[test_title_bringup_tdr] no D3D12 on this host, the live parts are skipped\n";
#endif
    std::cout << "[test_title_bringup_tdr] PASSED\n";
    return 0;
}
