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
//
// Part F (stage F49) covers the DRED forensics value and its report: the op and
// allocation names, the node the GPU stopped in, the page fault's allocations, and
// the section the TDR block carries when a capture holds one.
//
// Part G covers the learned pixel-shader fallback: the table's file format, its
// cap, a corrupt file being treated as absent, the reason a removal is blamed on,
// and the lift options a named pixel shader earns (and a compute program does not).
//
// Part H covers the AMD adapter classifier: the Navi device-ID windows of RDNA 1 to
// 4, an AMD ID no window names, another vendor, and the driver-age warning the
// probe prints for an RDNA 3 or 4 board whose driver answers no D3D12_OPTIONS22.

#define _CRT_SECURE_NO_WARNINGS

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include "blackwall/gpu/amd_gpu_classifier.h"
#include "blackwall/gpu/d3d12_core_probe.h"
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dred_forensics.h"
#include "blackwall/gpu/shader_fallback_learn.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/pipeline_digest_diagnostics.h"
#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/runtime/boot_report.h"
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

    // The device's slot 46 is an intentional probe (the slot map of issue #635
    // marks it as one): the host has no method there. The private-data trio at
    // 3 to 5 and the shared-handle trio at 31 to 33 are wired now, and slot 42
    // is wired by #145's COM parity, so none of those is a slot to probe.
    const intptr_t device_result = GuestSlot<FourArgFn>(guest, 46)(guest, 0, 0, 0);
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
    SX_CHECK_EQ(device_entry->Slot, uint32_t{46});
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
                 "E_NOTIMPL and the telemetry named slots 46/21/70 with one hit each\n";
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

    // Issue #846: the title-facing guest proxy over this device, so the host
    // refusal can be driven through the COM command-allocator slot once the
    // device is removed.
    void* guest = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest), 0);
    SX_CHECK(guest != nullptr);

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
    // Issue #837: a healthy device captures no DRED output at all.
    SX_CHECK_EQ(healthy.DredCaptured, uint32_t{0});
    SX_CHECK_EQ(healthy.DredSkippedAlreadyCaptured, uint32_t{0});
    SX_CHECK_EQ(healthy.DredFailed, uint32_t{0});
    SX_CHECK(healthy.BreadcrumbsRecorded >= 2);
    SX_CHECK_EQ(healthy.LastCommandKind, uint32_t{D3D12XBOX_COMMAND_KIND_DISPATCH});
    SX_CHECK_EQ(healthy.LastPipelineStateHandle, compute_pso);

    // Issue #837: a new removal record for this test, then the removal itself:
    // this device only, through the host's own simulation.
    blackwall::gpu::ResetDeviceRemovalState();
    void* native = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native), 0);
    SX_CHECK(native != nullptr);
    auto* host_device = static_cast<ID3D12Device*>(native);
    ID3D12Device5* device5 = nullptr;
    SX_CHECK(SUCCEEDED(host_device->QueryInterface(IID_PPV_ARGS(&device5))) && device5 != nullptr);
    device5->RemoveDevice();
    device5->Release();
    host_device->Release();

    // Issue #837: the first removal report comes from a present call with the
    // debug-print trap unset. It latches the one DRED capture and publishes the
    // reason process-wide; the diagnostics read after it must return the stored
    // copy without issuing a second DRED query.
    D3D12XBOX_PRESENT_PLANE_PARAMETERS removed_present{};
    SX_CHECK_EQ(D3D12XboxPresentX(device, &removed_present),
                static_cast<int32_t>(0x887A0005u));
    blackwall::gpu::DeviceRemovalStateFixed published_removal;
    blackwall::gpu::ReadDeviceRemovalStateFixed(&published_removal);
    SX_CHECK(published_removal.readable);
    SX_CHECK(published_removal.removed);
    SX_CHECK_EQ(published_removal.hresult, static_cast<int32_t>(0x887A0005u));
    // Issue #1109: the removal also published the memory and frame snapshot
    // taken on that path. The host memory figures are measurable here, nothing
    // was presented or left in flight in this test, and this test compiled
    // pipeline states through the shim's own compile gate.
    SX_CHECK(published_removal.snapshot.rss_bytes > 0);
    SX_CHECK(published_removal.snapshot.peak_commit_bytes > 0);
    SX_CHECK(published_removal.snapshot.ms_since_boot > 0);
    SX_CHECK_EQ(published_removal.snapshot.frames_presented, uint64_t{0});
    SX_CHECK_EQ(published_removal.snapshot.in_flight_compiles, uint64_t{0});
    SX_CHECK(published_removal.snapshot.compiles_created > 0);

    D3D12XBOX_TDR_DIAGNOSTICS removed{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(device, &removed), 0);
    SX_CHECK_EQ(removed.DeviceRemoved, uint32_t{1});
    SX_CHECK_EQ(removed.DeviceRemovedReason, static_cast<int32_t>(0x887A0005u));
    SX_CHECK(removed.BreadcrumbsRecorded >= 2);
    SX_CHECK_EQ(removed.LastCommandKind, uint32_t{D3D12XBOX_COMMAND_KIND_DISPATCH});
    // One DRED capture, one skipped later report, and the stored capture is what
    // the second diagnostics read returns.
    SX_CHECK_EQ(removed.DredSkippedAlreadyCaptured, uint32_t{1});
    if (removed.DredSupported) {
        SX_CHECK_EQ(removed.DredCaptured, uint32_t{1});
        SX_CHECK_EQ(removed.DredFailed, uint32_t{0});
    } else {
        SX_CHECK_EQ(removed.DredCaptured, uint32_t{0});
        SX_CHECK_EQ(removed.DredFailed, uint32_t{1});
    }
    D3D12XBOX_TDR_DIAGNOSTICS stored_again{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(device, &stored_again), 0);
    SX_CHECK_EQ(stored_again.DeviceRemoved, uint32_t{1});
    SX_CHECK_EQ(stored_again.DeviceRemovedReason, static_cast<int32_t>(0x887A0005u));
    SX_CHECK_EQ(stored_again.DredCaptured, removed.DredCaptured);
    SX_CHECK_EQ(stored_again.DredFailed, removed.DredFailed);
    SX_CHECK_EQ(stored_again.DredSkippedAlreadyCaptured, uint32_t{2});
    SX_CHECK_EQ(stored_again.DredAutoBreadcrumbNodes, removed.DredAutoBreadcrumbNodes);
    SX_CHECK_EQ(stored_again.DredPageFaultAddress, removed.DredPageFaultAddress);
    SX_CHECK_EQ(stored_again.DredDeviceState, removed.DredDeviceState);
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

    // Issue #846: a host device that has been removed refuses a title-facing
    // command-allocator creation with its removal code, leaves the out pointer
    // null, and records the refusal with the code on the device's removal ring.
    D3D12XBOX_TDR_DIAGNOSTICS before_allocator{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(device, &before_allocator), 0);
    using CreateAllocFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
    const IID allocator_refusal_iid = __uuidof(ID3D12CommandAllocator);
    void* refused_allocator = reinterpret_cast<void*>(static_cast<uintptr_t>(1));
    const intptr_t allocator_refusal = GuestSlot<CreateAllocFn>(guest, 9)(
        guest, D3D12_COMMAND_LIST_TYPE_DIRECT,
        reinterpret_cast<uintptr_t>(&allocator_refusal_iid),
        reinterpret_cast<uintptr_t>(&refused_allocator));
    SX_CHECK_EQ(static_cast<uint32_t>(static_cast<int32_t>(allocator_refusal)), 0x887A0005u);
    SX_CHECK(refused_allocator == nullptr);
    D3D12XBOX_TDR_DIAGNOSTICS after_allocator{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(device, &after_allocator), 0);
    SX_CHECK_EQ(after_allocator.BreadcrumbsRecorded, before_allocator.BreadcrumbsRecorded + 1);
    SX_CHECK_EQ(after_allocator.LastCommandKind,
                uint32_t{D3D12XBOX_COMMAND_KIND_CREATE_COMMAND_ALLOCATOR_REFUSED});
    SX_CHECK_EQ(after_allocator.LastCommandReserved, uint32_t{0x887A0005u});
    D3D12XBOX_COMMAND_BREADCRUMB refusal_crumbs[D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY] = {};
    uint32_t refusal_crumb_count = 0;
    SX_CHECK_EQ(D3D12XboxGetCommandBreadcrumbs(device, refusal_crumbs,
                                               D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY,
                                               &refusal_crumb_count),
                0);
    SX_CHECK(refusal_crumb_count >= 1);
    SX_CHECK_EQ(refusal_crumbs[refusal_crumb_count - 1].Kind,
                uint32_t{D3D12XBOX_COMMAND_KIND_CREATE_COMMAND_ALLOCATOR_REFUSED});
    SX_CHECK_EQ(refusal_crumbs[refusal_crumb_count - 1].ArgumentCount,
                uint32_t{D3D12_COMMAND_LIST_TYPE_DIRECT});
    SX_CHECK_EQ(refusal_crumbs[refusal_crumb_count - 1].Reserved, uint32_t{0x887A0005u});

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
    SX_CHECK(summary.find("create-command-allocator-refused") != std::string::npos);
    // Issue #837: the removal reason is the formatted block's last line.
    const size_t last_newline = summary.rfind('\n');
    SX_CHECK(last_newline != std::string::npos);
    const std::string last_line = summary.substr(last_newline + 1);
    SX_CHECK(last_line.find("removal reason:") != std::string::npos);
    SX_CHECK(last_line.find("DXGI_ERROR_DEVICE_REMOVED") != std::string::npos);
    // A buffer one byte short is truncated and still terminated.
    char short_text[8] = {};
    SX_CHECK_EQ(D3D12XboxFormatTdrDiagnostics(device, short_text, sizeof(short_text)), needed);
    SX_CHECK_EQ(std::strlen(short_text), sizeof(short_text) - 1u);

    // Issue #1110: the removal latch raises the device-removal stop only behind
    // the class B switch. With the switch unset the stop counters stay zero;
    // armed, one later removal report raises exactly one stop request naming
    // the removal reason. This runs last because it adds one removal report.
    D3D12XBOX_FRAME_CAP_STATS cap_off{};
    SX_CHECK_EQ(D3D12XboxGetFrameCapStats(&cap_off), 0);
    SX_CHECK_EQ(cap_off.DeviceLostStops, uint64_t{0});
    SX_CHECK_EQ(cap_off.DeviceLostHresult, int32_t{0});
    const char* saved_stop_switch = std::getenv("BLACKWALL_STOP_ON_DEVICE_REMOVAL");
    const bool had_stop_switch = saved_stop_switch != nullptr;
    const std::string saved_stop_value = had_stop_switch ? saved_stop_switch : "";
    _putenv_s("BLACKWALL_STOP_ON_DEVICE_REMOVAL", "1");
    BlackwallResetFrameCapForTest();
    (void)D3D12XboxDispatchCompute(device, compute_pso, 1, 1, 1, constants, 2, values,
                                   sizeof(values));
    D3D12XBOX_FRAME_CAP_STATS cap_on{};
    SX_CHECK_EQ(D3D12XboxGetFrameCapStats(&cap_on), 0);
    SX_CHECK_EQ(cap_on.DeviceLostStops, uint64_t{1});
    SX_CHECK_EQ(cap_on.DeviceLostHresult, static_cast<int32_t>(0x887A0005u));
    _putenv_s("BLACKWALL_STOP_ON_DEVICE_REMOVAL", saved_stop_value.c_str());
    BlackwallResetFrameCapForTest();

    using ReleaseFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
    GuestSlot<ReleaseFn>(guest, 2)(guest, 0, 0, 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    std::cout << "[test_title_bringup_tdr] the TDR capture: removal reason, breadcrumb ring and "
                 "formatted summary agree, and the next submission was refused with the removal "
                 "reason without a fault\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Issue #1104: device removal latched from guarded pipeline-compile paths
// ---------------------------------------------------------------------------

int TestPipelineCompileRemovalLatch() {
    // 0. The [STATS] line formatter matches the contract.
    char stats_fields[144] = {};
    FormatPipelineCompileRemovalStatsFields(stats_fields, sizeof(stats_fields), 3, 2, 5);
    SX_CHECK_EQ(std::string(stats_fields),
                std::string("pso_compile_failures=3 pso_compile_removals=2 "
                            "pso_compile_removal_skips=5 "));

    // Create an isolated WARP device (never the host GPU).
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

    std::vector<uint8_t> vertex;
    std::vector<uint8_t> pixel;
    std::vector<uint8_t> compute;
    SX_CHECK(blackwall::CompileHlslToDxbc(kVertexSource, "main", "vs_5_0", vertex).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kPixelSource, "main", "ps_5_0", pixel).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kComputeSource, "main", "cs_5_0", compute).ok());

    uint64_t graphics_root = 0;
    uint64_t compute_root = 0;
    SX_CHECK(CreateConsoleRootSignatures(device, &graphics_root, &compute_root));

    // 1. Healthy device: clean graphics and compute compiles leave the removal
    //    record empty, capture no DRED output and count zero failures/removals.
    blackwall::gpu::ResetDeviceRemovalState();
    D3D12XBOX_PIPELINE_CACHE_STATS before_clean{};
    SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &before_clean), 0);

    D3D12XBOX_GRAPHICS_PSO_DESC gfx_clean{};
    gfx_clean.RootSignatureHandle = graphics_root;
    gfx_clean.VS = {vertex.data(), vertex.size()};
    gfx_clean.PS = {pixel.data(), pixel.size()};
    gfx_clean.RtvFormat = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
    uint64_t gfx_pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(device, &gfx_clean, &gfx_pso), 0);

    D3D12XBOX_COMPUTE_PSO_DESC cs_clean{};
    cs_clean.RootSignatureHandle = compute_root;
    cs_clean.CS = {compute.data(), compute.size()};
    uint64_t cs_pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateComputePipelineState(device, &cs_clean, &cs_pso), 0);

    D3D12XBOX_PIPELINE_CACHE_STATS after_clean{};
    SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &after_clean), 0);
    SX_CHECK_EQ(after_clean.PsoCompileFailures, before_clean.PsoCompileFailures);
    SX_CHECK_EQ(after_clean.PsoCompileRemovals, before_clean.PsoCompileRemovals);
    SX_CHECK_EQ(after_clean.PsoCompileRemovalSkips, before_clean.PsoCompileRemovalSkips);

    blackwall::gpu::DeviceRemovalStateFixed healthy_removal;
    blackwall::gpu::ReadDeviceRemovalStateFixed(&healthy_removal);
    SX_CHECK(healthy_removal.readable);
    SX_CHECK(!healthy_removal.removed);
    SX_CHECK_EQ(healthy_removal.hresult, int32_t{0});

    D3D12XBOX_TDR_DIAGNOSTICS healthy_diag{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(device, &healthy_diag), 0);
    SX_CHECK_EQ(healthy_diag.DeviceRemoved, uint32_t{0});
    SX_CHECK_EQ(healthy_diag.DredCaptured, uint32_t{0});
    SX_CHECK_EQ(healthy_diag.DredFailed, uint32_t{0});
    SX_CHECK_EQ(healthy_diag.DredSkippedAlreadyCaptured, uint32_t{0});

    // A second compute root signature, created while the device is healthy so
    // the later removed-device compile below misses the PSO cache on a handle
    // the shim accepts.
    D3D12XBOX_ROOT_SIGNATURE_DESC second_compute_rs{};
    second_compute_rs.NumRootConstants32Bit = 4;
    second_compute_rs.NumUavs = 1;
    uint64_t compute_root_2 = 0;
    SX_CHECK_EQ(D3D12XboxCreateRootSignature(device, &second_compute_rs, &compute_root_2), 0);
    // Issue #1122: a third compute signature so a latch-answered compile names a
    // state no healthy compile built before the removal.
    D3D12XBOX_ROOT_SIGNATURE_DESC third_compute_rs = second_compute_rs;
    third_compute_rs.NumRootConstants32Bit = 8;
    uint64_t compute_root_3 = 0;
    SX_CHECK_EQ(D3D12XboxCreateRootSignature(device, &third_compute_rs, &compute_root_3), 0);

    // 2. Remove the isolated WARP device before a graphics compile. Do NOT call
    //    PresentX: the compile path itself must query, latch, capture once and
    //    publish the removal reason.
    void* native = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native), 0);
    SX_CHECK(native != nullptr);
    auto* host_device = static_cast<ID3D12Device*>(native);
    ID3D12Device5* device5 = nullptr;
    SX_CHECK(SUCCEEDED(host_device->QueryInterface(IID_PPV_ARGS(&device5))) && device5 != nullptr);
    device5->RemoveDevice();
    device5->Release();
    host_device->Release();

    // Use a distinct RTV format so the graphics compile misses the PSO cache.
    D3D12XBOX_GRAPHICS_PSO_DESC gfx_removed = gfx_clean;
    gfx_removed.RtvFormat = 87;  // DXGI_FORMAT_B8G8R8A8_UNORM
    uint64_t removed_gfx_pso = 0;
    const int32_t gfx_status =
        D3D12XboxCreateGraphicsPipelineState(device, &gfx_removed, &removed_gfx_pso);
    SX_CHECK(gfx_status != 0);
    SX_CHECK_EQ(removed_gfx_pso, uint64_t{0});

    blackwall::gpu::DeviceRemovalStateFixed after_gfx_removal;
    blackwall::gpu::ReadDeviceRemovalStateFixed(&after_gfx_removal);
    SX_CHECK(after_gfx_removal.readable);
    SX_CHECK(after_gfx_removal.removed);
    SX_CHECK_EQ(after_gfx_removal.hresult, static_cast<int32_t>(0x887A0005u));

    D3D12XBOX_PIPELINE_CACHE_STATS after_first{};
    SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &after_first), 0);
    SX_CHECK_EQ(after_first.PsoCompileFailures, before_clean.PsoCompileFailures + 1);
    SX_CHECK_EQ(after_first.PsoCompileRemovals, before_clean.PsoCompileRemovals + 1);

    D3D12XBOX_TDR_DIAGNOSTICS diag_first{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(device, &diag_first), 0);
    SX_CHECK_EQ(diag_first.DeviceRemoved, uint32_t{1});
    SX_CHECK_EQ(diag_first.DeviceRemovedReason, static_cast<int32_t>(0x887A0005u));
    SX_CHECK_EQ(diag_first.DredSkippedAlreadyCaptured, uint32_t{1});
    if (diag_first.DredSupported) {
        SX_CHECK_EQ(diag_first.DredCaptured, uint32_t{1});
        SX_CHECK_EQ(diag_first.DredFailed, uint32_t{0});
    } else {
        SX_CHECK_EQ(diag_first.DredCaptured, uint32_t{0});
        SX_CHECK_EQ(diag_first.DredFailed, uint32_t{1});
    }

    // 3. Issue #1122: after the removal latch is set, N further compile calls
    //    are answered from the stored removal reason without a host call. They
    //    raise the removal-compile skip counter by N and leave the failure and
    //    removal counts and the single DRED capture alone.
    D3D12XBOX_COMPUTE_PSO_DESC cs_removed{};
    cs_removed.RootSignatureHandle = compute_root_2;
    cs_removed.CS = {compute.data(), compute.size()};
    uint64_t removed_cs_pso = 0;
    const int32_t cs_status =
        D3D12XboxCreateComputePipelineState(device, &cs_removed, &removed_cs_pso);
    SX_CHECK_EQ(cs_status, static_cast<int32_t>(0x887A0005u));
    SX_CHECK_EQ(removed_cs_pso, uint64_t{0});

    D3D12XBOX_GRAPHICS_PSO_DESC gfx_removed_2 = gfx_clean;
    gfx_removed_2.RtvFormat = 88;  // DXGI_FORMAT_B8G8R8X8_UNORM, a state key the latch answers
    uint64_t latch_skipped_pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(device, &gfx_removed_2, &latch_skipped_pso),
                static_cast<int32_t>(0x887A0005u));
    SX_CHECK_EQ(latch_skipped_pso, uint64_t{0});

    D3D12XBOX_COMPUTE_PSO_DESC cs_removed_2 = cs_removed;
    cs_removed_2.RootSignatureHandle = compute_root_3;
    SX_CHECK_EQ(D3D12XboxCreateComputePipelineState(device, &cs_removed_2, &latch_skipped_pso),
                static_cast<int32_t>(0x887A0005u));
    SX_CHECK_EQ(latch_skipped_pso, uint64_t{0});

    D3D12XBOX_PIPELINE_CACHE_STATS after_second{};
    SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &after_second), 0);
    SX_CHECK_EQ(after_second.PsoCompileFailures, before_clean.PsoCompileFailures + 1);
    SX_CHECK_EQ(after_second.PsoCompileRemovals, before_clean.PsoCompileRemovals + 1);
    SX_CHECK_EQ(after_second.PsoCompileRemovalSkips,
                before_clean.PsoCompileRemovalSkips + 3);

    D3D12XBOX_TDR_DIAGNOSTICS diag_second{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(device, &diag_second), 0);
    SX_CHECK_EQ(diag_second.DeviceRemoved, uint32_t{1});
    SX_CHECK_EQ(diag_second.DeviceRemovedReason, static_cast<int32_t>(0x887A0005u));
    SX_CHECK_EQ(diag_second.DredCaptured, diag_first.DredCaptured);
    SX_CHECK_EQ(diag_second.DredFailed, diag_first.DredFailed);
    // Only this diagnostics read claims the capture again: the three latched
    // compiles never reached the tracker or the host.
    SX_CHECK_EQ(diag_second.DredSkippedAlreadyCaptured,
                diag_first.DredSkippedAlreadyCaptured + 1);

    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);

    // 4. Guest COM proxy graphics compile path on a fresh isolated removed WARP
    //    device latches into the owner handle device's removal tracker.
    uint64_t proxy_owner = 0;
    if (had_env) {
        _putenv_s("BLACKWALL_PREFER_WARP", "");
    }
    const bool proxy_owner_created = CreateLiveDevice(true, false, &proxy_owner);
    if (had_env) {
        _putenv_s("BLACKWALL_PREFER_WARP", saved_env.c_str());
    } else {
        _putenv_s("BLACKWALL_PREFER_WARP", "");
    }
    SX_CHECK(proxy_owner_created);
    void* guest = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(proxy_owner, &guest), 0);
    SX_CHECK(guest != nullptr);

    D3D12_ROOT_SIGNATURE_DESC empty_rs{};
    ID3DBlob* rs_blob = nullptr;
    ID3DBlob* rs_err = nullptr;
    SX_CHECK(SUCCEEDED(D3D12SerializeRootSignature(&empty_rs, D3D_ROOT_SIGNATURE_VERSION_1,
                                                   &rs_blob, &rs_err)));
    if (rs_err != nullptr) rs_err->Release();
    const IID rs_iid = __uuidof(ID3D12RootSignature);
    void* guest_rs = nullptr;
    using CreateRsFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    SX_CHECK_EQ(GuestSlot<CreateRsFn>(guest, 16)(
                    guest, 0, reinterpret_cast<uintptr_t>(rs_blob->GetBufferPointer()),
                    rs_blob->GetBufferSize(), reinterpret_cast<uintptr_t>(&rs_iid),
                    reinterpret_cast<uintptr_t>(&guest_rs)),
                0);
    rs_blob->Release();
    SX_CHECK(guest_rs != nullptr);

    blackwall::gpu::ResetDeviceRemovalState();
    void* proxy_native = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(proxy_owner, &proxy_native), 0);
    SX_CHECK(proxy_native != nullptr);
    auto* proxy_host = static_cast<ID3D12Device*>(proxy_native);
    ID3D12Device5* proxy_device5 = nullptr;
    SX_CHECK(SUCCEEDED(proxy_host->QueryInterface(IID_PPV_ARGS(&proxy_device5))) &&
             proxy_device5 != nullptr);
    proxy_device5->RemoveDevice();
    proxy_device5->Release();
    proxy_host->Release();

    D3D12_GRAPHICS_PIPELINE_STATE_DESC com_desc{};
    com_desc.pRootSignature = static_cast<ID3D12RootSignature*>(guest_rs);
    com_desc.VS = {vertex.data(), vertex.size()};
    com_desc.PS = {pixel.data(), pixel.size()};
    com_desc.SampleMask = UINT_MAX;
    com_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    com_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    com_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    com_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    com_desc.NumRenderTargets = 1;
    com_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    com_desc.SampleDesc.Count = 1;
    void* com_pso = nullptr;
    const IID pso_iid = __uuidof(ID3D12PipelineState);
    using CreatePsoFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
    const intptr_t com_status = GuestSlot<CreatePsoFn>(guest, 10)(
        guest, reinterpret_cast<uintptr_t>(&com_desc), reinterpret_cast<uintptr_t>(&pso_iid),
        reinterpret_cast<uintptr_t>(&com_pso));
    SX_CHECK(com_status != 0);
    SX_CHECK(com_pso == nullptr);

    blackwall::gpu::DeviceRemovalStateFixed proxy_removal;
    blackwall::gpu::ReadDeviceRemovalStateFixed(&proxy_removal);
    SX_CHECK(proxy_removal.readable);
    SX_CHECK(proxy_removal.removed);
    SX_CHECK_EQ(proxy_removal.hresult, static_cast<int32_t>(0x887A0005u));

    D3D12XBOX_TDR_DIAGNOSTICS proxy_diag{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(proxy_owner, &proxy_diag), 0);
    SX_CHECK_EQ(proxy_diag.DeviceRemoved, uint32_t{1});
    SX_CHECK_EQ(proxy_diag.DeviceRemovedReason, static_cast<int32_t>(0x887A0005u));
    SX_CHECK_EQ(proxy_diag.DredSkippedAlreadyCaptured, uint32_t{1});

    using ReleaseFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
    GuestSlot<ReleaseFn>(guest_rs, 2)(guest_rs, 0, 0, 0);
    GuestSlot<ReleaseFn>(guest, 2)(guest, 0, 0, 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(proxy_owner), 0);
    blackwall::gpu::ResetDeviceRemovalState();

    std::cout << "[test_title_bringup_tdr] issue #1104/#1122 compile removal latch: healthy "
                 "compiles counted nothing, removed handle/COM compiles latched 0x887A0005 once "
                 "with one DRED capture and answered 3 later compiles from the latch without a "
                 "host call\n";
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

// ---------------------------------------------------------------------------
// Part F (stage F49): the DRED forensics value and the report it renders
// ---------------------------------------------------------------------------

int TestDredForensics() {
    using blackwall::gpu::DredAllocation;
    using blackwall::gpu::DredBreadcrumbNode;
    using blackwall::gpu::DredForensics;

    // `BLACKWALL_DRED` arms the deep capture, and only the value 1 does.
    SX_CHECK(!blackwall::gpu::DredEnabledFromEnvironment(nullptr));
    SX_CHECK(!blackwall::gpu::DredEnabledFromEnvironment(""));
    SX_CHECK(!blackwall::gpu::DredEnabledFromEnvironment("0"));
    SX_CHECK(!blackwall::gpu::DredEnabledFromEnvironment("true"));
    SX_CHECK(blackwall::gpu::DredEnabledFromEnvironment("1"));

    // The names the report prints, and the honest answer for an op this build does
    // not know: null, so the number is printed instead of a guess.
    SX_CHECK_EQ(std::string(blackwall::gpu::DredBreadcrumbOpName(3)),
                std::string("draw-instanced"));
    SX_CHECK_EQ(std::string(blackwall::gpu::DredBreadcrumbOpName(45)),
                std::string("barrier"));
    SX_CHECK(blackwall::gpu::DredBreadcrumbOpName(51) == nullptr);
    SX_CHECK_EQ(std::string(blackwall::gpu::DredAllocationTypeName(34)),
                std::string("resource"));
    SX_CHECK(blackwall::gpu::DredAllocationTypeName(26) == nullptr);
    SX_CHECK_EQ(std::string(blackwall::gpu::DredDeviceStateName(3)), std::string("hung"));
    SX_CHECK_EQ(std::string(blackwall::gpu::DredDeviceStateName(7)),
                std::string("page-fault"));

    // An empty capture holds nothing and says so.
    const DredForensics none;
    SX_CHECK(none.Empty());
    SX_CHECK(none.StalledNode() == nullptr);
    SX_CHECK_EQ(none.LastCompletedCommand(), -1);
    const std::string empty_text = blackwall::gpu::FormatDredForensics(none);
    SX_CHECK(empty_text.find("DRED forensics") != std::string::npos);
    SX_CHECK(empty_text.find("nothing was captured") != std::string::npos);
    SX_CHECK(empty_text.find("node 0") == std::string::npos);

    // A capture shaped like the one a hung frame produces: a command list that got
    // as far as its third command, with the context of the command it stopped at,
    // a page fault address and the allocations the fault named.
    DredForensics forensics;
    forensics.settings = true;
    forensics.settings1 = true;
    forensics.breadcrumb_context = true;
    forensics.page_fault_allocations = true;
    forensics.device_state = 3;  // D3D12_DRED_DEVICE_STATE_HUNG
    forensics.page_fault_va = 0x000000001234ABCDull;
    DredBreadcrumbNode node;
    node.command_list_name = "shadowed frame";
    node.command_queue_name = "direct";
    // begin-command-list, set-pipeline-state1, draw-instanced, barrier, draw-instanced.
    node.command_history = {46u, 39u, 3u, 45u, 3u};
    node.last_completed = 2;
    node.contexts = {"", "pso 0x23000001", "draw 36 vertices", "", ""};
    forensics.breadcrumbs.push_back(node);
    DredAllocation live;
    live.object_name = "frame target";
    live.allocation_type = 34u;
    forensics.existing_allocations.push_back(live);
    DredAllocation freed;
    freed.object_name = "transient upload";
    freed.allocation_type = 25u;
    forensics.recently_freed_allocations.push_back(freed);

    SX_CHECK(!forensics.Empty());
    SX_CHECK_EQ(forensics.LastCompletedCommand(), 2);
    SX_CHECK(forensics.StalledNode() == &forensics.breadcrumbs[0]);

    const std::string text = blackwall::gpu::FormatDredForensics(forensics);
    SX_CHECK(text.find("device state: hung") != std::string::npos);
    SX_CHECK(text.find("breadcrumb context on") != std::string::npos);
    SX_CHECK(text.find("node 0 list \"shadowed frame\" queue \"direct\"") != std::string::npos);
    SX_CHECK(text.find("last completed 2") != std::string::npos);
    SX_CHECK(text.find("[2] draw-instanced  <- last completed  (draw 36 vertices)") !=
             std::string::npos);
    SX_CHECK(text.find("[4] draw-instanced") != std::string::npos);
    SX_CHECK(text.find("virtual address 0x000000001234ABCD") != std::string::npos);
    SX_CHECK(text.find("live allocations (1)") != std::string::npos);
    SX_CHECK(text.find("\"frame target\" resource") != std::string::npos);
    SX_CHECK(text.find("recently freed allocations (1)") != std::string::npos);
    SX_CHECK(text.find("\"transient upload\" heap") != std::string::npos);

    // A node that completed every command it recorded is not a stall, and an op
    // this build does not name is printed as its number.
    DredForensics finished;
    DredBreadcrumbNode complete;
    complete.command_history = {46u, 3u};
    complete.last_completed = 2;
    finished.breadcrumbs.push_back(complete);
    SX_CHECK(finished.StalledNode() == nullptr);
    SX_CHECK_EQ(finished.LastCompletedCommand(), 2);
    DredForensics unknown_op;
    DredBreadcrumbNode odd;
    odd.command_history = {51u};
    unknown_op.breadcrumbs.push_back(odd);
    SX_CHECK(blackwall::gpu::FormatDredForensics(unknown_op).find("unknown (51)") !=
             std::string::npos);

    // The TDR block carries the DRED section when the capture holds something, and
    // is exactly the block it was before this stage when there is no capture.
    D3D12XBOX_TDR_DIAGNOSTICS diagnostics{};
    diagnostics.DeviceRemoved = 1;
    diagnostics.DeviceRemovedReason = static_cast<int32_t>(0x887A0006u);
    diagnostics.DredPageFaultAddress = forensics.page_fault_va;
    const std::string full =
        blackwall::runtime::FormatTdrSnapshot(diagnostics, nullptr, 0, &forensics);
    SX_CHECK(full.find("DXGI_ERROR_DEVICE_HUNG") != std::string::npos);
    SX_CHECK(full.find("DRED forensics") != std::string::npos);
    const std::string plain =
        blackwall::runtime::FormatTdrSnapshot(diagnostics, nullptr, 0, nullptr);
    SX_CHECK(plain.find("DRED forensics") == std::string::npos);

    // Issue #766: the capture state the crash evidence record reads back. The
    // shim publishes what a device creation applied; the fixed read returns it
    // with `armed` from BLACKWALL_DRED, and a held page lock marks the section
    // unreadable instead of waiting.
    {
        blackwall::gpu::DredCaptureState published;
        published.capture_requested = true;
        published.settings = true;
        published.settings1 = true;
        published.auto_breadcrumbs = true;
        published.page_fault = true;
        published.breadcrumb_context = true;
        blackwall::gpu::PublishDredCaptureState(published);
        blackwall::gpu::DredCaptureStateFixed read_back;
        blackwall::gpu::ReadDredCaptureStateFixed(&read_back);
        SX_CHECK(read_back.readable);
        SX_CHECK(read_back.armed == blackwall::gpu::DredEnabled());
        SX_CHECK(read_back.capture_requested);
        SX_CHECK(read_back.settings);
        SX_CHECK(read_back.settings1);
        SX_CHECK(read_back.auto_breadcrumbs);
        SX_CHECK(read_back.page_fault);
        SX_CHECK(read_back.breadcrumb_context);
#if defined(_WIN32)
        const std::wstring name =
            L"Local\\BlackwallDredState-" + std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
        SX_CHECK(mapping != nullptr);
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LONG));
            SX_CHECK(view != nullptr);
            if (view != nullptr) {
                volatile LONG* lock = static_cast<volatile LONG*>(view);
                InterlockedExchange(lock, 1);
                const ULONGLONG start = GetTickCount64();
                blackwall::gpu::ReadDredCaptureStateFixed(&read_back);
                const ULONGLONG elapsed = GetTickCount64() - start;
                InterlockedExchange(lock, 0);
                SX_CHECK(!read_back.readable);
                SX_CHECK(!read_back.capture_requested);
                SX_CHECK(elapsed < 1000);
                UnmapViewOfFile(view);
            }
            CloseHandle(mapping);
        }
#endif
        // The read goes back to the published values once the lock is free.
        blackwall::gpu::ReadDredCaptureStateFixed(&read_back);
        SX_CHECK(read_back.readable);
        SX_CHECK(read_back.capture_requested);
    }

    // Issue #837: the removal state publication keeps the first reason and
    // resets cleanly for a new boot.
    {
        blackwall::gpu::ResetDeviceRemovalState();
        blackwall::gpu::DeviceRemovalStateFixed removal;
        blackwall::gpu::ReadDeviceRemovalStateFixed(&removal);
        SX_CHECK(removal.readable);
        SX_CHECK(!removal.removed);
        SX_CHECK_EQ(removal.hresult, int32_t{0});
        blackwall::gpu::PublishDeviceRemoval(static_cast<int32_t>(0x887A0005u));
        blackwall::gpu::PublishDeviceRemoval(static_cast<int32_t>(0x887A0006u));
        blackwall::gpu::ReadDeviceRemovalStateFixed(&removal);
        SX_CHECK(removal.readable);
        SX_CHECK(removal.removed);
        SX_CHECK_EQ(removal.hresult, static_cast<int32_t>(0x887A0005u));
        blackwall::gpu::ResetDeviceRemovalState();
        blackwall::gpu::ReadDeviceRemovalStateFixed(&removal);
        SX_CHECK(!removal.removed);
        SX_CHECK_EQ(removal.hresult, int32_t{0});
        // Issue #1109: the reset returns the snapshot to zero as well.
        SX_CHECK_EQ(removal.snapshot.rss_bytes, uint64_t{0});
        SX_CHECK_EQ(removal.snapshot.compiles_created, uint64_t{0});
    }

    // Issue #1109: the first removal publishes its memory and frame snapshot
    // with the reason, a later removal keeps the first reason and the first
    // snapshot, and the formatted line names every figure.
    {
        blackwall::gpu::ResetDeviceRemovalState();
        blackwall::gpu::DeviceRemovalSnapshot snapshot;
        snapshot.tracked_gpu_bytes = 0x1000u;
        snapshot.gpu_budget_bytes = 0x2000u;
        snapshot.gpu_usage_bytes = 0x3000u;
        snapshot.peak_commit_bytes = 0x4000u;
        snapshot.rss_bytes = 0x5000u;
        snapshot.frames_presented = 7u;
        snapshot.in_flight_compiles = 2u;
        snapshot.ms_since_boot = 1234u;
        snapshot.compiles_created = 9u;
        blackwall::gpu::PublishDeviceRemovalWithSnapshot(static_cast<int32_t>(0x887A0005u),
                                                         snapshot);
        blackwall::gpu::DeviceRemovalSnapshot later;
        later.rss_bytes = 0x9000u;
        later.frames_presented = 99u;
        blackwall::gpu::PublishDeviceRemovalWithSnapshot(static_cast<int32_t>(0x887A0006u),
                                                         later);
        blackwall::gpu::DeviceRemovalStateFixed removal;
        blackwall::gpu::ReadDeviceRemovalStateFixed(&removal);
        SX_CHECK(removal.readable);
        SX_CHECK(removal.removed);
        SX_CHECK_EQ(removal.hresult, static_cast<int32_t>(0x887A0005u));
        SX_CHECK_EQ(removal.snapshot.tracked_gpu_bytes, uint64_t{0x1000u});
        SX_CHECK_EQ(removal.snapshot.gpu_budget_bytes, uint64_t{0x2000u});
        SX_CHECK_EQ(removal.snapshot.gpu_usage_bytes, uint64_t{0x3000u});
        SX_CHECK_EQ(removal.snapshot.peak_commit_bytes, uint64_t{0x4000u});
        SX_CHECK_EQ(removal.snapshot.rss_bytes, uint64_t{0x5000u});
        SX_CHECK_EQ(removal.snapshot.frames_presented, uint64_t{7u});
        SX_CHECK_EQ(removal.snapshot.in_flight_compiles, uint64_t{2u});
        SX_CHECK_EQ(removal.snapshot.ms_since_boot, uint64_t{1234u});
        SX_CHECK_EQ(removal.snapshot.compiles_created, uint64_t{9u});
        const std::string removal_line =
            blackwall::gpu::FormatDeviceRemovalSnapshot(snapshot);
        SX_CHECK(removal_line.find("tracked_gpu_bytes=4096") != std::string::npos);
        SX_CHECK(removal_line.find("gpu_budget_bytes=8192") != std::string::npos);
        SX_CHECK(removal_line.find("gpu_usage_bytes=12288") != std::string::npos);
        SX_CHECK(removal_line.find("peak_commit_bytes=16384") != std::string::npos);
        SX_CHECK(removal_line.find("rss_bytes=20480") != std::string::npos);
        SX_CHECK(removal_line.find("frames_presented=7") != std::string::npos);
        SX_CHECK(removal_line.find("in_flight_compiles=2") != std::string::npos);
        SX_CHECK(removal_line.find("ms_since_boot=1234") != std::string::npos);
        SX_CHECK(removal_line.find("compiles_created=9") != std::string::npos);
        // The boot report writes the additive block only when a removal
        // published a snapshot, so a healthy report carries none.
        blackwall::runtime::BootReport healthy_report;
        const std::string healthy_json =
            blackwall::runtime::FormatBootReportJson(healthy_report);
        SX_CHECK(healthy_json.find("device_removal") == std::string::npos);
        blackwall::runtime::BootDeviceRemovalSnapshot boot_snapshot;
        boot_snapshot.present = true;
        boot_snapshot.rss_bytes = 0x5000u;
        boot_snapshot.frames_presented = 7u;
        blackwall::runtime::ApplyBootDeviceRemovalSnapshot(&healthy_report, boot_snapshot);
        const std::string removed_json =
            blackwall::runtime::FormatBootReportJson(healthy_report);
        SX_CHECK(removed_json.find("\"device_removal\"") != std::string::npos);
        SX_CHECK(removed_json.find("\"rss_bytes\": 20480") != std::string::npos);
        blackwall::runtime::BootReport parsed;
        std::string parse_error;
        SX_CHECK(blackwall::runtime::ParseBootReportJson(removed_json, &parsed, &parse_error));
        SX_CHECK(parsed.device_removal.present);
        SX_CHECK_EQ(parsed.device_removal.rss_bytes, uint64_t{0x5000u});
        SX_CHECK_EQ(parsed.device_removal.frames_presented, uint64_t{7u});
        blackwall::gpu::ResetDeviceRemovalState();
    }

    // Issue #837: the formatted snapshot ends with the removal reason line.
    {
        D3D12XBOX_TDR_DIAGNOSTICS tail_diagnostics{};
        tail_diagnostics.DeviceRemoved = 1;
        tail_diagnostics.DeviceRemovedReason = static_cast<int32_t>(0x887A0005u);
        const std::string snapshot =
            blackwall::runtime::FormatTdrSnapshot(tail_diagnostics, nullptr, 0, nullptr);
        const size_t last_newline = snapshot.rfind('\n');
        SX_CHECK(last_newline != std::string::npos);
        const std::string last_line = snapshot.substr(last_newline + 1);
        SX_CHECK(last_line.find("removal reason:") != std::string::npos);
        SX_CHECK(last_line.find("DXGI_ERROR_DEVICE_REMOVED") != std::string::npos);
    }

    std::cout << "[test_title_bringup_tdr] F49 DRED forensics: "
              << forensics.breadcrumbs.size() << " node(s), last completed "
              << forensics.LastCompletedCommand() << " of "
              << forensics.breadcrumbs[0].command_history.size()
              << " command(s), page fault 0x" << std::hex << forensics.page_fault_va << std::dec
              << ", " << forensics.existing_allocations.size() << " live and "
              << forensics.recently_freed_allocations.size() << " freed allocation(s)\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Part G (stage F49): the learned pixel-shader fallback
// ---------------------------------------------------------------------------

int TestLearnedShaderFallback() {
    using blackwall::gpu::ApplyLearnedQuadFallback;
    using blackwall::gpu::LearnedShaderFallback;
    using blackwall::gpu::ShaderStallReason;
    constexpr auto kInline = blackwall::rdna2::LiftOptions::QuadHelperLanes::kInline;
    constexpr auto kImmediateExit =
        blackwall::rdna2::LiftOptions::QuadHelperLanes::kImmediateExit;

    // The reason a removal is blamed on, over the evidence the capture holds: a page
    // fault first, then a stall in a barrier, then the host's own hang reason.
    SX_CHECK(blackwall::gpu::StallReasonOfRemoval(static_cast<int32_t>(0x887A0006u), 0, 3u, true) ==
             ShaderStallReason::kDeviceHung);
    SX_CHECK(blackwall::gpu::StallReasonOfRemoval(0, 0x1000ull, 3u, true) ==
             ShaderStallReason::kPageFault);
    SX_CHECK(blackwall::gpu::StallReasonOfRemoval(static_cast<int32_t>(0x887A0005u), 0, 45u,
                                                  true) == ShaderStallReason::kBarrierStall);
    SX_CHECK(blackwall::gpu::StallReasonOfRemoval(static_cast<int32_t>(0x887A0005u), 0, 0u,
                                                  false) == ShaderStallReason::kDeviceRemoved);
    SX_CHECK(blackwall::gpu::StallReasonOfRemoval(0, 0, 0u, false) == ShaderStallReason::kUnknown);
    SX_CHECK_EQ(std::string(blackwall::gpu::ShaderStallReasonName(ShaderStallReason::kPageFault)),
                std::string("page-fault"));

    const std::filesystem::path directory =
        std::filesystem::current_path() / "test_f49_learned_fallback";
    std::filesystem::remove_all(directory);
    const std::string path = (directory / "learned_fallback.bin").string();
    const uint64_t shader = 0xABCDEF0123456789ull;

    LearnedShaderFallback learned;
    SX_CHECK_EQ(learned.Count(), 0u);
    // A hash of 0 is what a caller that never computed one passes, so it is refused
    // rather than recorded as an entry that would name every shader or none.
    SX_CHECK(!learned.Record(0, ShaderStallReason::kDeviceHung));
    SX_CHECK(learned.Record(shader, ShaderStallReason::kPageFault));
    SX_CHECK(learned.Contains(shader));
    SX_CHECK(learned.ReasonOf(shader) == ShaderStallReason::kPageFault);
    SX_CHECK(!learned.Contains(0x1111ull));
    SX_CHECK(learned.ReasonOf(0x1111ull) == ShaderStallReason::kUnknown);

    // The file round trip, including the directory it creates on the way.
    SX_CHECK(learned.Save(path));
    SX_CHECK(std::filesystem::exists(path));
    LearnedShaderFallback loaded;
    SX_CHECK(loaded.Load(path));
    SX_CHECK_EQ(loaded.Count(), 1u);
    SX_CHECK_EQ(loaded.Entries()[0].shader_hash, shader);
    SX_CHECK(loaded.Entries()[0].reason == ShaderStallReason::kPageFault);
    SX_CHECK_EQ(loaded.Entries()[0].removals, 1u);
    // A second removal of the same shader counts one more and keeps one entry.
    SX_CHECK(loaded.Record(shader, ShaderStallReason::kDeviceHung));
    SX_CHECK_EQ(loaded.Count(), 1u);
    SX_CHECK_EQ(loaded.Entries()[0].removals, 2u);
    SX_CHECK(loaded.Entries()[0].reason == ShaderStallReason::kDeviceHung);

    // A file that does not validate is treated as absent, never as evidence.
    {
        std::ofstream broken(path, std::ios::binary | std::ios::trunc);
        broken << "not a learned table";
    }
    LearnedShaderFallback refused;
    SX_CHECK(!refused.Load(path));
    SX_CHECK_EQ(refused.Count(), 0u);
    SX_CHECK(!refused.Load((directory / "missing.bin").string()));
    SX_CHECK_EQ(refused.Count(), 0u);
    // A file whose header is right but whose length does not match its count is
    // refused too, which is the shape a torn write would leave.
    {
        std::ofstream torn(path, std::ios::binary | std::ios::trunc);
        torn.write("BWLF", 4);
        const uint8_t header[8] = {1, 0, 0, 0, 2, 0, 0, 0};
        torn.write(reinterpret_cast<const char*>(header), sizeof(header));
    }
    SX_CHECK(!refused.Load(path));
    SX_CHECK_EQ(refused.Count(), 0u);

    // The cap: the table stops at its own size and the newest evidence replaces the
    // entry named fewest times rather than growing the file.
    LearnedShaderFallback full;
    for (uint32_t i = 1; i <= LearnedShaderFallback::kMaxEntries; ++i) {
        SX_CHECK(full.Record(0x1000ull + i, ShaderStallReason::kDeviceHung));
    }
    SX_CHECK_EQ(full.Count(), LearnedShaderFallback::kMaxEntries);
    SX_CHECK(full.Record(0x9999ull, ShaderStallReason::kPageFault));
    SX_CHECK_EQ(full.Count(), LearnedShaderFallback::kMaxEntries);
    SX_CHECK(full.Contains(0x9999ull));

    // The lift policy: a named pixel shader takes the quad-helper fallback, a compute
    // program the table also names keeps the lowering it had, and a hash the table
    // does not name (or no table at all) changes nothing.
    const blackwall::rdna2::LiftOptions plain_options{};
    const blackwall::rdna2::LiftOptions pixel =
        ApplyLearnedQuadFallback(&loaded, shader, blackwall::rdna2::HwStage::Ps, plain_options);
    SX_CHECK(pixel.quad_helper_lanes == kImmediateExit);
    const blackwall::rdna2::LiftOptions compute =
        ApplyLearnedQuadFallback(&loaded, shader, blackwall::rdna2::HwStage::Cs, plain_options);
    SX_CHECK(compute.quad_helper_lanes == kInline);
    const blackwall::rdna2::LiftOptions other =
        ApplyLearnedQuadFallback(&loaded, 0x1111ull, blackwall::rdna2::HwStage::Ps, plain_options);
    SX_CHECK(other.quad_helper_lanes == kInline);
    const blackwall::rdna2::LiftOptions no_table = ApplyLearnedQuadFallback(
        nullptr, shader, blackwall::rdna2::HwStage::Ps, plain_options);
    SX_CHECK(no_table.quad_helper_lanes == kInline);

    // Every option the policy did not name is the caller's own.
    blackwall::rdna2::LiftOptions custom{};
    custom.optimize = true;
    custom.pixel_binding_handles = true;
    const blackwall::rdna2::LiftOptions kept =
        ApplyLearnedQuadFallback(&loaded, shader, blackwall::rdna2::HwStage::Ps, custom);
    SX_CHECK(kept.optimize);
    SX_CHECK(kept.pixel_binding_handles);

    std::cout << "[test_title_bringup_tdr] F49 learned fallback: " << loaded.Count()
              << " entry (" << loaded.Entries()[0].removals << " removal(s), "
              << blackwall::gpu::ShaderStallReasonName(loaded.Entries()[0].reason)
              << "), a corrupt file refused and a pixel program lifted with kImmediateExit\n";
    std::filesystem::remove_all(directory);
    return 0;
}

// ---------------------------------------------------------------------------
// Part H (stage F49): the AMD RDNA 1-4 PCI-ID classifier
// ---------------------------------------------------------------------------

int TestAmdAdapterClassification() {
    using blackwall::gpu::AmdGpuGeneration;
    using blackwall::gpu::AmdAdapterIdentity;

    const auto of = [](uint32_t vendor, uint32_t device) {
        return blackwall::gpu::ClassifyAmdAdapter(vendor, device);
    };
    const auto family = [](const AmdAdapterIdentity& identity) {
        return std::string(identity.family);
    };

    // RDNA 1: Navi 10, Navi 14 and Navi 12.
    SX_CHECK(of(0x1002u, 0x731Fu).generation == AmdGpuGeneration::kRdna1);
    SX_CHECK_EQ(family(of(0x1002u, 0x731Fu)), std::string("Navi 10"));
    SX_CHECK(of(0x1002u, 0x7340u).generation == AmdGpuGeneration::kRdna1);
    SX_CHECK_EQ(family(of(0x1002u, 0x7340u)), std::string("Navi 14"));
    SX_CHECK_EQ(family(of(0x1002u, 0x7360u)), std::string("Navi 12"));
    // RDNA 2, the console's own generation: Navi 21, 22 and 23.
    SX_CHECK(of(0x1002u, 0x73BFu).generation == AmdGpuGeneration::kRdna2);
    SX_CHECK_EQ(family(of(0x1002u, 0x73BFu)), std::string("Navi 21"));
    SX_CHECK_EQ(family(of(0x1002u, 0x73DFu)), std::string("Navi 22"));
    SX_CHECK_EQ(family(of(0x1002u, 0x73FFu)), std::string("Navi 23"));
    // RDNA 3: Navi 31, 32 and 33. The one Navi 33 id outside its own window is the
    // one the classifier has to place before the Navi 23 window ends.
    SX_CHECK(of(0x1002u, 0x744Cu).generation == AmdGpuGeneration::kRdna3);
    SX_CHECK_EQ(family(of(0x1002u, 0x744Cu)), std::string("Navi 31"));
    SX_CHECK_EQ(family(of(0x1002u, 0x747Eu)), std::string("Navi 32"));
    SX_CHECK_EQ(family(of(0x1002u, 0x7480u)), std::string("Navi 33"));
    SX_CHECK(of(0x1002u, 0x73F0u).generation == AmdGpuGeneration::kRdna3);
    SX_CHECK_EQ(family(of(0x1002u, 0x73F0u)), std::string("Navi 33"));
    // RDNA 4: Navi 48 and Navi 44.
    SX_CHECK(of(0x1002u, 0x7550u).generation == AmdGpuGeneration::kRdna4);
    SX_CHECK_EQ(family(of(0x1002u, 0x7550u)), std::string("Navi 48"));
    SX_CHECK(of(0x1002u, 0x7590u).generation == AmdGpuGeneration::kRdna4);
    SX_CHECK_EQ(family(of(0x1002u, 0x7590u)), std::string("Navi 44"));
    // An AMD id no window names is unknown with no family, and another vendor is not
    // AMD at all: neither is guessed at.
    SX_CHECK(of(0x1002u, 0x1234u).generation == AmdGpuGeneration::kUnknown);
    SX_CHECK(family(of(0x1002u, 0x1234u)).empty());
    SX_CHECK(of(0x10DEu, 0x2684u).generation == AmdGpuGeneration::kNotAmd);
    SX_CHECK(of(0x8086u, 0x56A0u).generation == AmdGpuGeneration::kNotAmd);
    SX_CHECK_EQ(std::string(blackwall::gpu::AmdGpuGenerationName(AmdGpuGeneration::kRdna2)),
                std::string("RDNA 2"));

    // The driver-age warning: only RDNA 3 and 4 are held to D3D12_OPTIONS22, and only
    // a driver that does not answer it earns the warning.
    const AmdAdapterIdentity rdna3 = of(0x1002u, 0x744Cu);
    SX_CHECK(blackwall::gpu::AmdDriverAgeWarning(rdna3, true).empty());
    const std::string warning = blackwall::gpu::AmdDriverAgeWarning(rdna3, false);
    SX_CHECK(warning.find("RDNA 3") != std::string::npos);
    SX_CHECK(warning.find("Navi 31") != std::string::npos);
    SX_CHECK(warning.find("0x1002:0x744C") != std::string::npos);
    SX_CHECK(warning.find("D3D12_OPTIONS22") != std::string::npos);
    SX_CHECK(blackwall::gpu::AmdDriverAgeWarning(of(0x1002u, 0x73BFu), false).empty());
    SX_CHECK(blackwall::gpu::AmdDriverAgeWarning(of(0x1002u, 0x731Fu), false).empty());
    SX_CHECK(blackwall::gpu::AmdDriverAgeWarning(of(0x10DEu, 0x2684u), false).empty());

    // The probe's own report path: a probed device on an RDNA 3 board whose runtime
    // answers no D3D12_OPTIONS22 carries the warning and names the generation.
    blackwall::D3D12CoreCapabilities caps;
    caps.device_queried = true;
    caps.adapter_vendor_id = 0x1002u;
    caps.adapter_device_id = 0x744Cu;
    caps.adapter_name = "AMD Radeon RX 7900 XTX";
    caps.amd_identity = rdna3;
    caps.create_byte_offset_views_supported = false;
    caps.byte_offset_views_probed = false;
    SX_CHECK(!blackwall::D3D12DriverAgeWarning(caps).empty());
    const std::string report = blackwall::FormatD3D12CoreReport(caps);
    SX_CHECK(report.find("RDNA 3 (Navi 31") != std::string::npos);
    SX_CHECK(report.find("Warning: AMD RDNA 3 adapter") != std::string::npos);
    // A device that was never probed is not warned about.
    SX_CHECK(blackwall::D3D12DriverAgeWarning(blackwall::D3D12CoreCapabilities{}).empty());

    std::cout << "[test_title_bringup_tdr] F49 AMD classifier: "
              << blackwall::gpu::FormatAmdAdapterLine(rdna3) << "; the driver-age warning is "
              << warning.size() << " bytes\n";
    return 0;
}

// Issue #1147: the VS digest skip and dump switches, device-free. The parser
// refuses malformed values, the skip decision counts every match and caps its
// log lines, the dump is claimed once per matching digest, and the dump writer
// lands the blobs and metadata in the named directory.
int TestPipelineVsDigestDiagnostics() {
    using blackwall::gpu::ParsePipelineVsDigestHex;
    using blackwall::gpu::PipelineVsDigestState;
    using blackwall::gpu::PipelineVsDigestSwitches;

    uint64_t parsed = 0;
    SX_CHECK(ParsePipelineVsDigestHex("86379279b597c354", &parsed));
    SX_CHECK_EQ(parsed, 0x86379279b597c354ull);
    uint64_t parsed_upper = 0;
    SX_CHECK(ParsePipelineVsDigestHex("86379279B597C354", &parsed_upper));
    SX_CHECK_EQ(parsed_upper, parsed);
    SX_CHECK(!ParsePipelineVsDigestHex(nullptr, &parsed));
    SX_CHECK(!ParsePipelineVsDigestHex("", &parsed));
    SX_CHECK(!ParsePipelineVsDigestHex("0x86379279b597c354", &parsed));
    SX_CHECK(!ParsePipelineVsDigestHex("86379279b597c35", &parsed));
    SX_CHECK(!ParsePipelineVsDigestHex("86379279b597c3540", &parsed));
    SX_CHECK(!ParsePipelineVsDigestHex("86379279b597c35g", &parsed));
    SX_CHECK(!ParsePipelineVsDigestHex("0000000000000000", &parsed));

    PipelineVsDigestSwitches switches;
    switches.skip_armed = true;
    switches.skip_digest = 0x86379279b597c354ull;
    switches.dump_armed = true;
    switches.dump_digest = 0x86379279b597c354ull;
    PipelineVsDigestState state;
    state.Reset();

    // No match: no skip and no dump, and no counter moves.
    SX_CHECK(!state.DecideSkip(switches, 0x1111111111111111ull).skip);
    SX_CHECK(!state.ClaimDump(switches, 0x1111111111111111ull).dump);
    SX_CHECK_EQ(state.ReadStats().skipped, 0ull);
    SX_CHECK_EQ(state.ReadStats().dumped, 0ull);

    // A match skips every time, counts every skip and emits at most the cap.
    for (uint64_t i = 0; i < PipelineVsDigestState::kSkipLogCap + 3u; ++i) {
        const auto decision = state.DecideSkip(switches, switches.skip_digest);
        SX_CHECK(decision.skip);
        SX_CHECK_EQ(decision.skip_count, i + 1u);
        SX_CHECK_EQ(decision.emit_log ? 1u : 0u,
                    i < PipelineVsDigestState::kSkipLogCap ? 1u : 0u);
    }
    SX_CHECK_EQ(state.ReadStats().skipped, PipelineVsDigestState::kSkipLogCap + 3u);

    // A matching dump is claimed once; the second match is a no-op.
    const auto first_dump = state.ClaimDump(switches, switches.dump_digest);
    SX_CHECK(first_dump.dump);
    SX_CHECK_EQ(first_dump.dump_count, 1ull);
    SX_CHECK(!state.ClaimDump(switches, switches.dump_digest).dump);
    SX_CHECK_EQ(state.ReadStats().dumped, 1ull);

    // The writer lands VS, PS, root signature and metadata in the directory.
    const std::filesystem::path dump_dir =
        std::filesystem::temp_directory_path() / "blackwall-vs-digest-dump-test";
    std::error_code ec;
    std::filesystem::remove_all(dump_dir, ec);
    const uint8_t vs[] = {1, 2, 3, 4};
    const uint8_t ps[] = {5, 6, 7};
    const uint8_t root_sig[] = {8, 9};
    SX_CHECK(blackwall::gpu::WritePipelineVsDigestDump(
        dump_dir.string(), switches.dump_digest, vs, sizeof(vs), ps, sizeof(ps), root_sig,
        sizeof(root_sig)));
    const std::string prefix = dump_dir.string() + "/vsdigest-86379279b597c354";
    SX_CHECK(std::filesystem::exists(prefix + "-vs.bin"));
    SX_CHECK(std::filesystem::exists(prefix + "-ps.bin"));
    SX_CHECK(std::filesystem::exists(prefix + "-rootsig.bin"));
    SX_CHECK(std::filesystem::exists(prefix + "-meta.txt"));
    SX_CHECK_EQ(std::filesystem::file_size(prefix + "-vs.bin"), 4ull);
    SX_CHECK_EQ(std::filesystem::file_size(prefix + "-ps.bin"), 3ull);
    SX_CHECK_EQ(std::filesystem::file_size(prefix + "-rootsig.bin"), 2ull);
    std::ifstream meta(prefix + "-meta.txt");
    const std::string meta_text((std::istreambuf_iterator<char>(meta)),
                                std::istreambuf_iterator<char>());
    SX_CHECK(meta_text.find("vs_digest=86379279b597c354") != std::string::npos);
    SX_CHECK(meta_text.find("root_sig_bytes=2") != std::string::npos);
    std::filesystem::remove_all(dump_dir, ec);

    std::cout << "[test_title_bringup_tdr] issue #1147 VS digest switch: "
              << state.ReadStats().skipped << " skips, " << state.ReadStats().dumped
              << " dumps\n";
    return 0;
}

// Issue #1122: the removal latch answer a guarded compile takes before any
// host call, driven device-free with a stub compile port. With the latch clear
// the port is called once and its HRESULT is the answer; with the latch set the
// stored removal reason is the answer and the port is never called, so a dead
// device takes no host call.
int TestCompileRemovalLatchPort() {
    using blackwall::gpu::CompileLatchAnswer;
    using blackwall::gpu::CompileThroughRemovalLatch;

    // HRESULT values as the shim sees them, spelled out so this check runs on
    // every host.
    const int32_t kOk = 0;
    const int32_t kFail = static_cast<int32_t>(0x80004005u);         // E_FAIL
    const int32_t kOutOfMemory = static_cast<int32_t>(0x8007000Eu);  // E_OUTOFMEMORY

    int port_calls = 0;
    int32_t port_hr = kOk;
    const auto stub_port = [&]() -> int32_t {
        ++port_calls;
        return port_hr;
    };

    // Healthy device: the port answers the compile.
    const CompileLatchAnswer healthy = CompileThroughRemovalLatch(false, 0, stub_port);
    SX_CHECK(!healthy.from_latch);
    SX_CHECK_EQ(healthy.hr, kOk);
    SX_CHECK_EQ(port_calls, 1);

    // A failed port HRESULT is handed back unchanged when the latch is clear.
    port_hr = kFail;
    const CompileLatchAnswer failed = CompileThroughRemovalLatch(false, 0, stub_port);
    SX_CHECK(!failed.from_latch);
    SX_CHECK_EQ(failed.hr, kFail);
    SX_CHECK_EQ(port_calls, 2);

    // Removed device: the stored removal reason answers and the port is not
    // called, so no host call happens after the latch.
    const int32_t removal = static_cast<int32_t>(0x887A0005u);
    const CompileLatchAnswer latched = CompileThroughRemovalLatch(true, removal, stub_port);
    SX_CHECK(latched.from_latch);
    SX_CHECK_EQ(latched.hr, removal);
    SX_CHECK_EQ(port_calls, 2);

    // A removed flag with no stored reason is not a latch and runs the port.
    port_hr = kOutOfMemory;
    const CompileLatchAnswer no_reason = CompileThroughRemovalLatch(true, 0, stub_port);
    SX_CHECK(!no_reason.from_latch);
    SX_CHECK_EQ(no_reason.hr, kOutOfMemory);
    SX_CHECK_EQ(port_calls, 3);

    std::cout << "[test_title_bringup_tdr] issue #1122 removal latch compile port: "
              << port_calls << " host port calls across four decisions, none after the latch\n";
    return 0;
}

#if defined(_WIN32)
// Issue #1189: the root-signature serializer exports run under the PSO compiler
// guard. A clean serialize still succeeds and leaves the contained serializer
// fault count alone; an armed fault in the guarded body answers E_FAIL and
// clears the out blob the caller held.
int TestRootSignatureSerializeGuard() {
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned{};
    versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    versioned.Desc_1_0.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    BlackwallResetRootSignatureSerializeFaultCount();
    SX_CHECK_EQ(BlackwallRootSignatureSerializeFaultCount(), uint64_t{0});

    void* blob = nullptr;
    void* err = nullptr;
    const int32_t hr = D3D12XsSerializeVersionedRootSignature(&versioned, &blob, &err);
    SX_CHECK(SUCCEEDED(static_cast<HRESULT>(hr)));
    SX_CHECK(blob != nullptr);
    SX_CHECK_EQ(BlackwallRootSignatureSerializeFaultCount(), uint64_t{0});
    if (err != nullptr) static_cast<ID3DBlob*>(err)->Release();
    ID3DBlob* held = static_cast<ID3DBlob*>(blob);
    SX_CHECK(held != nullptr);
    SX_CHECK(held->GetBufferSize() != 0);

    // The guarded fault path: E_FAIL, the published blob released and cleared,
    // and the contained serializer fault counted.
    BlackwallArmRootSignatureSerializeFault(1);
    void* out_blob = held;
    void* out_err = nullptr;
    const int32_t fault_hr = D3D12XsSerializeVersionedRootSignature(&versioned, &out_blob, &out_err);
    SX_CHECK_EQ(fault_hr, static_cast<int32_t>(E_FAIL));
    SX_CHECK(out_blob == nullptr);
    SX_CHECK(out_err == nullptr);
    SX_CHECK_EQ(BlackwallRootSignatureSerializeFaultCount(), uint64_t{1});

    // The unversioned serializer export has the same happy and fault paths.
    D3D12_ROOT_SIGNATURE_DESC plain{};
    plain.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    void* plain_blob = nullptr;
    void* plain_err = nullptr;
    const int32_t plain_hr = D3D12XsSerializeRootSignature(
        &plain, D3D_ROOT_SIGNATURE_VERSION_1, &plain_blob, &plain_err);
    SX_CHECK(SUCCEEDED(static_cast<HRESULT>(plain_hr)));
    SX_CHECK(plain_blob != nullptr);
    SX_CHECK_EQ(BlackwallRootSignatureSerializeFaultCount(), uint64_t{1});
    if (plain_err != nullptr) static_cast<ID3DBlob*>(plain_err)->Release();
    ID3DBlob* held_plain = static_cast<ID3DBlob*>(plain_blob);
    SX_CHECK(held_plain != nullptr);
    SX_CHECK(held_plain->GetBufferSize() != 0);

    BlackwallArmRootSignatureSerializeFault(1);
    void* plain_out = held_plain;
    const int32_t plain_fault_hr = D3D12XsSerializeRootSignature(
        &plain, D3D_ROOT_SIGNATURE_VERSION_1, &plain_out, nullptr);
    SX_CHECK_EQ(plain_fault_hr, static_cast<int32_t>(E_FAIL));
    SX_CHECK(plain_out == nullptr);
    SX_CHECK_EQ(BlackwallRootSignatureSerializeFaultCount(), uint64_t{2});

    // An unspent arm never leaks into a later call.
    BlackwallArmRootSignatureSerializeFault(1);
    BlackwallArmRootSignatureSerializeFault(0);
    void* clean_blob = nullptr;
    const int32_t clean_hr = D3D12XsSerializeVersionedRootSignature(&versioned, &clean_blob, nullptr);
    SX_CHECK(SUCCEEDED(static_cast<HRESULT>(clean_hr)));
    SX_CHECK(clean_blob != nullptr);
    if (clean_blob != nullptr) static_cast<ID3DBlob*>(clean_blob)->Release();
    SX_CHECK_EQ(BlackwallRootSignatureSerializeFaultCount(), uint64_t{2});

    std::cout << "[test_title_bringup_tdr] issue #1189 root-signature serializer guard: happy "
                 "path and guarded E_FAIL fault path\n";
    return 0;
}
#endif

}  // namespace

int main() {
    // Stage F49: the three rule sets are values and decisions, so they are checked
    // on every host, before any device is made.
    if (TestDredForensics() != 0) return 1;
    if (TestLearnedShaderFallback() != 0) return 1;
    if (TestAmdAdapterClassification() != 0) return 1;
    if (TestPipelineVsDigestDiagnostics() != 0) return 1;
    if (TestCompileRemovalLatchPort() != 0) return 1;
#if defined(_WIN32)
    if (TestRootSignatureSerializeGuard() != 0) return 1;
    if (TestValidatedStageReachesTheGpu() != 0) return 1;
    if (TestSyntheticFrameBringUp() != 0) return 1;
    if (TestVtableSlotTelemetry() != 0) return 1;
    if (TestTdrCapture() != 0) return 1;
    if (TestPipelineCompileRemovalLatch() != 0) return 1;
    if (TestShadowedBufferBringUp() != 0) return 1;
#else
    std::cout << "[test_title_bringup_tdr] no D3D12 on this host, the live parts are skipped\n";
#endif
    std::cout << "[test_title_bringup_tdr] PASSED\n";
    return 0;
}
