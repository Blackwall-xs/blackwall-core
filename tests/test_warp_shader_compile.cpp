// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #565: a lifted compute container compiles on the WARP software adapter.
//
// Diagnosis. On this host WARP reports D3D12_OPTIONS1 wave lanes 4..4 and
// refused every lifted compute module at CreateComputeShader with E_INVALIDARG
// (0x80070057). The debug layer named the exact refusal:
//
//   ID3D12Device::CreateComputeShader: Shader wants wave lane count of 32
//   but maximum wave lane count for device is 4. To check for support, check
//   device caps via the CheckFeatureSupport() API
//
// The lifter wrote a required wave width (DXIL entry metadata tag 11 and the
// PSV0 wave lane range 32..32) into every compute module, including a module
// with no dx.op.wave* call whose answer is the same at any wave width. It now
// writes the width only when the module uses wave operations, so a wave-free
// container declares no width (PSV0 0..UINT32_MAX) and the software adapter
// compiles it. A module that does use wave operations still declares 32..32
// and is refused by an adapter whose range cannot meet it, which is the
// host's own limit.
//
// The test checks the lifted containers device-free first (declared wave
// range and dxil.dll validation), then creates a WARP device with the debug
// layer, requires CreateComputePipelineState to succeed for the wave-free
// module with the debug layer drained clean, dispatches it and reads the
// stored dword back, and pins the refusal message on the wave-using module
// when the adapter's wave range cannot run 32 lanes.

#include "sx_check.h"
#include "skip_report.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"

#if defined(_WIN32)

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>

namespace {

using blackwall::rdna2::HwStage;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::NativeProgram;
using blackwall::test::ReportSkip;

constexpr const char* kTestName = "test_warp_shader_compile";

// The one dword the minimal program stores through its UAV at u0.
constexpr uint32_t kStoredValue = 0x12345678u;

// --- GFX10 encoding ---------------------------------------------------------
// The same clean-room operand convention the conformance runner uses: a VGPR
// is 256 plus its number, 128 to 208 are the inline constants and 255 is a
// literal in the next word.

constexpr uint32_t Inline(uint32_t n) { return 128u + n; }
constexpr uint32_t Sgpr(uint32_t r) { return r; }
constexpr uint32_t Vgpr(uint32_t r) { return 256u + r; }

constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
constexpr uint32_t kNullSaddr = 125u;
constexpr uint32_t kExec = 126u;
constexpr uint32_t kVop1MovB32 = 0x001u;
constexpr uint32_t kVop3MbcntLoU32B32 = 0x365u;
constexpr uint32_t kGlobalStoreDword = 0x01Cu;

struct Asm {
    std::vector<uint8_t> code;

    void word(uint32_t w) {
        for (int i = 0; i < 4; ++i) {
            code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
        }
    }

    // v_mov_b32 vdst, src0 (no destination encoding bits beyond the VGPR).
    void mov_literal(uint32_t vdst, uint32_t value) {
        word((0x3Fu << 25) | (vdst << 17) | (kVop1MovB32 << 9) | 255u);
        word(value);
    }

    void mov_zero(uint32_t vdst) {
        word((0x3Fu << 25) | (vdst << 17) | (kVop1MovB32 << 9) | Inline(0u));
    }

    // `v_mbcnt_lo_u32_b32 vdst, exec, 0`, which the lift answers with the wave
    // lane index for a whole-wave mask and lowers to dx.op.waveGetLaneIndex.
    void lane_id(uint32_t vdst) {
        word((0x35u << 26) | (kVop3MbcntLoU32B32 << 16) | (vdst & 0xFFu));
        word((Inline(0u) << 9) | (Sgpr(kExec) & 0x1FFu));
    }

    // A GLOBAL-family store over the UAV at register 0: the byte address is
    // the VGPR named by vaddr plus the constant offset, with no saddr high
    // half.
    void global_store(uint32_t vdata, uint32_t vaddr, uint32_t byte_offset) {
        word((0x37u << 26) | (2u << 14) | (kGlobalStoreDword << 18) |
             (byte_offset & 0xFFFu));
        word((kNullSaddr << 16) | ((vdata & 0xFFu) << 8) | (vaddr & 0xFFu));
    }

    void stop() { word(kEndpgm); }
};

NativeProgram MakeProgram(const std::vector<uint8_t>& code) {
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    prog.threads = {32u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 16;
    prog.sgprs = 32;
    prog.lds_bytes = 0;
    prog.code = code;
    return prog;
}

// The minimal lifted compute program: store one constant dword to uav[0].
// It has no wave operation, so its answer does not depend on the wave width.
NativeProgram MinimalProgram() {
    Asm a;
    a.mov_literal(1u, kStoredValue);  // v1 = the constant
    a.mov_zero(2u);                   // v2 = byte offset 0
    a.global_store(1u, 2u, 0u);       // uav[0] = v1
    a.stop();
    return MakeProgram(a.code);
}

// The same program with a wave-lane index computed and stored: the lowering
// emits dx.op.waveGetLaneIndex, so the module needs 32-lane waves.
NativeProgram WaveLaneProgram() {
    Asm a;
    a.lane_id(1u);               // v1 = wave lane index
    a.mov_zero(2u);              // v2 = byte offset 0
    a.global_store(1u, 2u, 0u);  // uav[0] = v1
    a.stop();
    return MakeProgram(a.code);
}

std::vector<uint8_t> Lift(const NativeProgram& prog) {
    LiftReport report{};
    LiftOptions options{};
    std::vector<uint8_t> dxbc;
    SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options, &report).ok());
    SX_REQUIRE(report.unsupported_opcodes.empty());
    return dxbc;
}

void RequireDxilValid(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cout << "[blackwall-skip-part] test=" << kTestName << " part=" << what
                  << " reason=dxil.dll not found (" << vr.error << ")\n";
        std::cout.flush();
        std::exit(ReportSkip(kTestName, "dxil.dll not found: the lifted modules were not validated"));
    }
    if (!vr.passed) {
        std::cerr << "[test_warp_shader_compile] FAILED: dxil.dll refused " << what << ": "
                  << vr.error << "\n";
        std::exit(1);
    }
}

template <typename T>
void SafeRelease(T*& object) {
    if (object != nullptr) {
        object->Release();
        object = nullptr;
    }
}

std::string DebugMessagesText(ID3D12InfoQueue* queue, bool errors_only) {
    if (queue == nullptr) return {};
    const UINT64 stored = queue->GetNumStoredMessages();
    std::string text;
    for (UINT64 i = 0; i < stored; ++i) {
        SIZE_T size = 0;
        if (FAILED(queue->GetMessage(i, nullptr, &size)) || size == 0) continue;
        std::vector<char> bytes(size);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
        if (FAILED(queue->GetMessage(i, message, &size))) continue;
        if (message->pDescription == nullptr) continue;
        const bool bad = message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                         message->Severity == D3D12_MESSAGE_SEVERITY_ERROR;
        if (errors_only && !bad) continue;
        if (!text.empty()) text += "; ";
        text += message->pDescription;
    }
    return text;
}

std::string HresultText(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<uint32_t>(hr));
    return buf;
}

// The minimal WARP compute host: device with the debug layer, compute queue,
// one-root-descriptor-table signature (a raw UAV at u0 space 0), the output
// buffer and its readback copy.
struct WarpHost {
    ID3D12Device* device = nullptr;
    ID3D12InfoQueue* info_queue = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE wait_event = nullptr;
    uint64_t fence_value = 0;
    ID3D12RootSignature* root = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    ID3D12Resource* uav_buffer = nullptr;
    ID3D12Resource* readback = nullptr;
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1{};
    std::string skip_reason;

    ~WarpHost() { Destroy(); }

    void Destroy() {
        SafeRelease(heap);
        SafeRelease(readback);
        SafeRelease(uav_buffer);
        SafeRelease(root);
        SafeRelease(info_queue);
        SafeRelease(fence);
        SafeRelease(list);
        SafeRelease(allocator);
        SafeRelease(queue);
        SafeRelease(device);
        if (wait_event != nullptr) {
            CloseHandle(wait_event);
            wait_event = nullptr;
        }
    }

    bool Create() {
        ID3D12Debug* debug = nullptr;
        if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) || debug == nullptr) {
            skip_reason = "the D3D12 debug layer is not available on this host";
            std::cout << "[blackwall-skip-part] test=" << kTestName
                      << " part=warp reason=" << skip_reason << "\n";
            std::cout.flush();
            return false;
        }
        debug->EnableDebugLayer();
        debug->Release();

        IDXGIFactory4* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || factory == nullptr) {
            skip_reason = "CreateDXGIFactory1 failed";
            std::cout << "[blackwall-skip-part] test=" << kTestName
                      << " part=warp reason=" << skip_reason << "\n";
            std::cout.flush();
            return false;
        }
        IDXGIAdapter1* adapter = nullptr;
        const HRESULT found = factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
        factory->Release();
        if (FAILED(found) || adapter == nullptr) {
            skip_reason = "no WARP adapter on this host";
            std::cout << "[blackwall-skip-part] test=" << kTestName
                      << " part=warp reason=" << skip_reason << "\n";
            std::cout.flush();
            return false;
        }
        const HRESULT created =
            D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
        adapter->Release();
        if (FAILED(created) || device == nullptr) {
            skip_reason = "D3D12CreateDevice failed (" + HresultText(created) + ")";
            std::cout << "[blackwall-skip-part] test=" << kTestName
                      << " part=warp reason=" << skip_reason << "\n";
            std::cout.flush();
            return false;
        }
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&info_queue)))) info_queue = nullptr;
        D3D12_FEATURE_DATA_SHADER_MODEL shader_model{};
        shader_model.HighestShaderModel = D3D_SHADER_MODEL_6_6;
        const HRESULT shader_model_status = device->CheckFeatureSupport(
            D3D12_FEATURE_SHADER_MODEL, &shader_model, sizeof(shader_model));
        if (FAILED(shader_model_status) ||
            static_cast<uint32_t>(shader_model.HighestShaderModel) <
                static_cast<uint32_t>(D3D_SHADER_MODEL_6_6)) {
            std::ostringstream reason;
            if (FAILED(shader_model_status)) {
                reason << "D3D12_FEATURE_SHADER_MODEL query failed ("
                       << HresultText(shader_model_status) << ")";
            } else {
                const uint32_t model = static_cast<uint32_t>(shader_model.HighestShaderModel);
                reason << "inbox WARP reports shader model " << (model >> 4) << "."
                       << (model & 0xFu) << ", lifted modules need 6.6";
            }
            skip_reason = reason.str();
            std::cout << "[blackwall-skip-part] test=" << kTestName
                      << " part=warp reason=" << skip_reason << "\n";
            std::cout.flush();
            return false;
        }
        std::cout << "[test_warp_shader_compile] warp shader model "
                  << (static_cast<uint32_t>(shader_model.HighestShaderModel) >> 4) << "."
                  << (static_cast<uint32_t>(shader_model.HighestShaderModel) & 0xFu) << "\n";
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1,
                                                   sizeof(options1)))) {
            std::cout << "[test_warp_shader_compile] warp wave lanes "
                      << options1.WaveLaneCountMin << ".." << options1.WaveLaneCountMax
                      << (options1.WaveOps ? "" : " (no wave operations)") << "\n";
        }
        if (!MakeRootSignature() || !MakeResources()) {
            skip_reason = "the WARP host root signature or resources could not be created";
            return false;
        }
        return true;
    }

    bool MakeRootSignature() {
        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.DescriptorTable.NumDescriptorRanges = 1;
        parameter.DescriptorTable.pDescriptorRanges = &range;
        parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 1;
        desc.pParameters = &parameter;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        ID3DBlob* blob = nullptr;
        ID3DBlob* error = nullptr;
        const HRESULT serialized = D3D12SerializeRootSignature(
            &desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
        if (error != nullptr) error->Release();
        if (FAILED(serialized) || blob == nullptr) return false;
        const HRESULT created = device->CreateRootSignature(
            0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
        blob->Release();
        return SUCCEEDED(created) && root != nullptr;
    }

    bool MakeResources() {
        auto make = [this](D3D12_HEAP_TYPE type, uint64_t bytes, D3D12_RESOURCE_STATES state,
                           D3D12_RESOURCE_FLAGS flags, ID3D12Resource** out) {
            D3D12_HEAP_PROPERTIES props{};
            props.Type = type;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = bytes;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = flags;
            return SUCCEEDED(device->CreateCommittedResource(
                &props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(out)));
        };
        if (!make(D3D12_HEAP_TYPE_DEFAULT, 16u, D3D12_RESOURCE_STATE_COMMON,
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &uav_buffer)) {
            return false;
        }
        if (!make(D3D12_HEAP_TYPE_READBACK, 16u, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_FLAG_NONE, &readback)) {
            return false;
        }
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap_desc.NumDescriptors = 1;
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)))) {
            return false;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = 4;
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(uav_buffer, nullptr, &uav,
                                          heap->GetCPUDescriptorHandleForHeapStart());
        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                  IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, allocator,
                                             nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            return false;
        }
        wait_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return wait_event != nullptr;
    }

    ID3D12PipelineState* CreateComputePso(const std::vector<uint8_t>& dxbc, HRESULT* out_hr) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root;
        desc.CS = {dxbc.data(), dxbc.size()};
        ID3D12PipelineState* pso = nullptr;
        const HRESULT hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso));
        if (out_hr != nullptr) *out_hr = hr;
        return pso;
    }

    bool SubmitAndWait() {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        const uint64_t value = ++fence_value;
        if (FAILED(queue->Signal(fence, value))) return false;
        if (fence->GetCompletedValue() < value) {
            if (FAILED(fence->SetEventOnCompletion(value, wait_event))) return false;
            if (WaitForSingleObject(wait_event, 10000) != WAIT_OBJECT_0) return false;
        }
        return fence->GetCompletedValue() >= value && SUCCEEDED(allocator->Reset()) &&
               SUCCEEDED(list->Reset(allocator, nullptr));
    }

    // Dispatches one 32-thread group of the minimal module and returns the
    // dword it stored at uav[0], or false when the dispatch or readback failed.
    bool DispatchAndRead(uint32_t* out_value) {
        D3D12_RESOURCE_BARRIER to_uav{};
        to_uav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_uav.Transition.pResource = uav_buffer;
        to_uav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_uav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        to_uav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        list->ResourceBarrier(1, &to_uav);
        ID3D12DescriptorHeap* heaps[] = {heap};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root);
        list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
        list->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER uav_barrier{};
        uav_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav_barrier.UAV.pResource = uav_buffer;
        list->ResourceBarrier(1, &uav_barrier);
        D3D12_RESOURCE_BARRIER to_copy = to_uav;
        to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &to_copy);
        list->CopyBufferRegion(readback, 0, uav_buffer, 0, 16u);
        if (!SubmitAndWait()) return false;
        void* mapped = nullptr;
        const D3D12_RANGE write_range{0, 0};
        if (FAILED(readback->Map(0, &write_range, &mapped)) || mapped == nullptr) return false;
        std::memcpy(out_value, mapped, sizeof(*out_value));
        readback->Unmap(0, nullptr);
        return true;
    }
};

}  // namespace

int main() {
    // 1. Device-free: the wave-free container declares no wave width and the
    //    wave-using one still declares 32..32; dxil.dll validates both.
    const std::vector<uint8_t> minimal = Lift(MinimalProgram());
    blackwall::ShaderModuleInfo minimal_info{};
    SX_REQUIRE(blackwall::InspectShaderContainer(minimal, minimal_info).ok());
    SX_REQUIRE(minimal_info.stage == blackwall::ShaderStage::Compute);
    SX_REQUIRE(minimal_info.wave_lane_count_min == 0u);
    SX_REQUIRE(minimal_info.wave_lane_count_max == 0xFFFFFFFFu);
    RequireDxilValid(minimal, "the wave-free lifted module");

    const std::vector<uint8_t> wave = Lift(WaveLaneProgram());
    blackwall::ShaderModuleInfo wave_info{};
    SX_REQUIRE(blackwall::InspectShaderContainer(wave, wave_info).ok());
    SX_REQUIRE(wave_info.wave_lane_count_min == 32u);
    SX_REQUIRE(wave_info.wave_lane_count_max == 32u);
    RequireDxilValid(wave, "the wave-using lifted module");
    std::cout << "[test_warp_shader_compile] containers: wave-free declares 0..UINT32_MAX, "
                 "wave-using declares 32..32, dxil.dll passed\n";

    // 2. Live on WARP: the wave-free module compiles with the debug layer
    //    clean and its dispatch reads the constant back.
    WarpHost host;
    if (!host.Create()) {
        return ReportSkip(kTestName, host.skip_reason.empty()
                                       ? std::string("no WARP host with a debug layer on this "
                                                     "machine")
                                       : host.skip_reason);
    }
    if (host.info_queue == nullptr) {
        return ReportSkip(kTestName, "the WARP device carries no debug layer to check");
    }
    host.info_queue->ClearStoredMessages();
    HRESULT created_hr = E_FAIL;
    ID3D12PipelineState* minimal_pso = host.CreateComputePso(minimal, &created_hr);
    if (FAILED(created_hr) || minimal_pso == nullptr) {
        std::cerr << "[test_warp_shader_compile] FAILED: WARP refused the wave-free lifted "
                     "module ("
                  << HresultText(created_hr) << "): "
                  << DebugMessagesText(host.info_queue, false) << "\n";
        return 1;
    }
    const std::string after_create = DebugMessagesText(host.info_queue, true);
    if (!after_create.empty()) {
        std::cerr << "[test_warp_shader_compile] FAILED: debug layer not clean after "
                     "CreateComputePipelineState: "
                  << after_create << "\n";
        minimal_pso->Release();
        return 1;
    }
    host.info_queue->ClearStoredMessages();
    host.list->SetPipelineState(minimal_pso);
    uint32_t stored = 0;
    const bool dispatched = host.DispatchAndRead(&stored);
    const std::string after_dispatch = DebugMessagesText(host.info_queue, true);
    minimal_pso->Release();
    if (!dispatched) {
        std::cerr << "[test_warp_shader_compile] FAILED: the WARP dispatch did not finish\n";
        return 1;
    }
    SX_REQUIRE(stored == kStoredValue);
    if (!after_dispatch.empty()) {
        std::cerr << "[test_warp_shader_compile] FAILED: debug layer not clean after the "
                     "dispatch: "
                  << after_dispatch << "\n";
        return 1;
    }
    std::cout << "[test_warp_shader_compile] WARP CreateComputePipelineState succeeded, debug "
                 "layer clean, uav[0]=0x"
              << std::hex << stored << std::dec << "\n";

    // 3. The wave-using module declares 32 lanes. An adapter whose wave range
    //    cannot run 32 refuses it with the message the diagnosis recorded.
    host.info_queue->ClearStoredMessages();
    HRESULT wave_hr = S_OK;
    ID3D12PipelineState* wave_pso = host.CreateComputePso(wave, &wave_hr);
    const std::string wave_messages = DebugMessagesText(host.info_queue, false);
    const bool host_runs_32 = host.options1.WaveOps && host.options1.WaveLaneCountMin <= 32u &&
                              host.options1.WaveLaneCountMax >= 32u;
    if (host_runs_32) {
        SX_REQUIRE(SUCCEEDED(wave_hr) && wave_pso != nullptr);
        SX_REQUIRE(DebugMessagesText(host.info_queue, true).empty());
        std::cout << "[test_warp_shader_compile] the adapter runs 32-lane waves, the wave-using "
                     "module compiled\n";
    } else {
        if (wave_pso != nullptr) wave_pso->Release();
        if (SUCCEEDED(wave_hr)) {
            std::cerr << "[test_warp_shader_compile] FAILED: WARP compiled a module that "
                         "declares 32-lane waves although its wave range is "
                      << host.options1.WaveLaneCountMin << ".." << host.options1.WaveLaneCountMax
                      << "\n";
            return 1;
        }
        SX_REQUIRE(static_cast<uint32_t>(wave_hr) == 0x80070057u);
        SX_REQUIRE(wave_messages.find("wave lane count of 32") != std::string::npos);
        std::cout << "[test_warp_shader_compile] the wave-using module is refused as expected: "
                  << wave_messages << "\n";
    }
    std::cout << "[test_warp_shader_compile] PASS\n";
    return 0;
}

#else  // !defined(_WIN32)

int main() {
    return blackwall::test::ReportSkip("test_warp_shader_compile", "not a Windows host");
}

#endif  // _WIN32
