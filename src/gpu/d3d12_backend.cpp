// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/d3d12_backend.h"

#include "blackwall/gpu/adapter_selection.h"
#include "blackwall/gpu/d3d12_core_probe.h"
#include "blackwall/gpu/device_class.h"
#include "blackwall/gpu/fence_wait.h"
#include "blackwall/gpu/lift_cache.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/runtime/low4g_cushion.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>

#if defined(_WIN32)
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#endif

namespace blackwall {

uint64_t FrameBufferRgba8::ComputeFnv1aHash() const noexcept {
    uint64_t hash = 14695981039346656037ull;
    for (uint8_t b : pixels) {
        hash ^= b;
        hash *= 1099511628211ull;
    }
    return hash;
}

Status FrameBufferRgba8::WritePpm(const std::string& file_path) const {
    if (width == 0 || height == 0 || pixels.size() < static_cast<size_t>(width) * height * 4) {
        return Status::Error(StatusCode::InvalidArgument, "Invalid framebuffer dimensions");
    }
    std::ofstream ofs(file_path, std::ios::binary);
    if (!ofs) {
        return Status::Error(StatusCode::IoError, "Cannot write PPM file: " + file_path);
    }
    ofs << "P6\n" << width << " " << height << "\n255\n";
    for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
        const char rgb[3] = {
            static_cast<char>(pixels[i * 4 + 0]),
            static_cast<char>(pixels[i * 4 + 1]),
            static_cast<char>(pixels[i * 4 + 2]),
        };
        ofs.write(rgb, 3);
    }
    return Status::Ok();
}

#if defined(_WIN32)

namespace {

template <typename T>
void SafeRelease(T*& ptr) {
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

std::string WideToUtf8(const wchar_t* wide) {
    if (!wide) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

constexpr const char* kTriangleHlsl = R"(
struct VSOut {
    float4 pos : SV_POSITION;
    float3 col : COLOR0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    float2 positions[3] = {
        float2( 0.0f,  0.65f),
        float2( 0.65f, -0.65f),
        float2(-0.65f, -0.65f)
    };
    float3 colors[3] = {
        float3(1.0f, 0.15f, 0.15f),
        float3(0.15f, 1.0f, 0.15f),
        float3(0.15f, 0.35f, 1.0f)
    };
    VSOut o;
    o.pos = float4(positions[vid], 0.0f, 1.0f);
    o.col = colors[vid];
    return o;
}

float4 PSMain(VSOut i) : SV_TARGET {
    return float4(i.col, 1.0f);
}
)";

}  // namespace

struct D3D12Backend::Impl {
    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12Device5* device5 = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* cmd_list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fence_event = nullptr;
    uint64_t fence_value = 0;

    ~Impl() { Cleanup(); }

    void Cleanup() {
        if (fence_event) {
            CloseHandle(fence_event);
            fence_event = nullptr;
        }
        SafeRelease(fence);
        SafeRelease(cmd_list);
        SafeRelease(allocator);
        SafeRelease(queue);
        SafeRelease(device5);
        SafeRelease(device);
        SafeRelease(adapter);
        SafeRelease(factory);
    }

    Status WaitForGpu() {
        const uint64_t target = ++fence_value;
        HRESULT hr = queue->Signal(fence, target);
        if (FAILED(hr)) {
            return Status::Error(StatusCode::DeviceError, "ID3D12CommandQueue::Signal failed");
        }
        // A removed device reads the all-ones completed value, which is not
        // completion: it is named here instead of being taken as a finished
        // frame or sent into the wait.
        const uint64_t completed = fence->GetCompletedValue();
        if (blackwall::gpu::ClassifyFenceCompletedValue(completed, target) ==
            blackwall::gpu::FenceCompletedState::Invalid) {
            return Status::Error(
                StatusCode::DeviceError,
                "GPU fence read the all-ones completed value (device removed)");
        }
        if (completed < target) {
            // F81: the wait is sliced and bounded, and every slice asks the
            // device for its removal reason, so a TDR or a hang is named by
            // this wait instead of by an external watchdog that would
            // terminate the process first. The wait owns the completion
            // event's arming, and arms it exactly once.
            const blackwall::gpu::FenceWaitReport report =
                blackwall::gpu::WaitGpuFenceSliced(device, fence, target, fence_event);
            if (report.outcome == blackwall::gpu::FenceWaitOutcome::WaitFailed) {
                return Status::Error(StatusCode::DeviceError, "SetEventOnCompletion failed");
            }
            if (report.outcome == blackwall::gpu::FenceWaitOutcome::InvalidValue) {
                return Status::Error(
                    StatusCode::DeviceError,
                    "GPU fence read the all-ones completed value during the wait (device removed)");
            }
            if (report.outcome == blackwall::gpu::FenceWaitOutcome::DeviceRemoved) {
                char reason[64];
                std::snprintf(reason, sizeof(reason), "0x%08X",
                              static_cast<unsigned>(report.removed_reason));
                return Status::Error(StatusCode::DeviceError,
                                     std::string("device removed during fence wait (reason=") +
                                     reason + ")");
            }
            if (report.outcome == blackwall::gpu::FenceWaitOutcome::Timeout) {
                return Status::Error(
                    StatusCode::DeviceError,
                    "GPU fence wait timed out before the fence was signalled (device may be hung)");
            }
        }
        return Status::Ok();
    }
};

D3D12Backend::D3D12Backend() : impl_(std::make_unique<Impl>()) {}
D3D12Backend::~D3D12Backend() { Shutdown(); }

// Single-threaded contract (issue #585): the lazy creation below is not locked,
// so the first call must happen on one thread, before worker threads reach the
// cache; the cache it returns is thread safe on its own.
rdna2::LiftCache& D3D12Backend::LiftCache() {
    if (!lift_cache_) {
        if (lift_device_token_ == 0) lift_device_token_ = gpu::NextLiftDeviceToken();
        lift_cache_ = std::make_shared<rdna2::LiftCache>();
        lift_cache_->BindDevice(lift_device_token_);
    }
    return *lift_cache_;
}

std::shared_ptr<rdna2::LiftCache> D3D12Backend::LiftCacheShared() {
    LiftCache();
    return lift_cache_;
}

const rdna2::LiftCache* D3D12Backend::LiftCacheIfCreated() const noexcept {
    return lift_cache_.get();
}

bool D3D12Backend::IsInitialized() const noexcept {
    return impl_ && impl_->device != nullptr;
}

void* D3D12Backend::NativeDevice() const noexcept {
    return impl_ ? static_cast<void*>(impl_->device) : nullptr;
}

void* D3D12Backend::NativeDevice5() const noexcept {
    return impl_ ? static_cast<void*>(impl_->device5) : nullptr;
}

Status D3D12Backend::Initialize(bool prefer_warp, bool enable_debug_layer) {
    Shutdown();

    // Issue #526: hold the low-4 GiB virtual cushion before the host device is
    // created, so the driver's shader compiler cannot exhaust the range the
    // title's 32-bit allocations need. The switch is on by default.
    blackwall::runtime::EnsureLow4gCushionBeforeDevice();

    if (enable_debug_layer) {
        ID3D12Debug* debug_ctrl = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug_ctrl))) && debug_ctrl) {
            debug_ctrl->EnableDebugLayer();
            debug_ctrl->Release();
        }
    }

    // F70 (#216): GPU-Based Validation behind `BLACKWALL_GBV=1`, the same
    // switch the shim answers, asked before the device exists so every
    // device this backend creates is validated. A host without the debug
    // layer leaves it off, and the switch stays a no-op there.
    {
        const char* env_gbv = std::getenv("BLACKWALL_GBV");
        if (env_gbv && env_gbv[0] == '1') {
            ID3D12Debug1* debug1 = nullptr;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug1))) && debug1) {
                debug1->SetEnableGPUBasedValidation(TRUE);
                debug1->Release();
            }
        }
    }

    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&impl_->factory));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateDXGIFactory1 failed");
    }

    // Probe the D3D12 runtime early (before device creation) to log the
    // colocated D3D12\D3D12Core.dll version and Agility SDK feature tier.
    D3D12CoreCapabilities early_caps;
    if (ProbeD3D12Core(early_caps).ok()) {
        const std::string early_report = FormatD3D12CoreReport(early_caps);
        std::cerr << "[Blackwall][d3d12] " << early_report;
    } else {
        std::cerr << "[Blackwall][d3d12] Early runtime probe failed\n";
    }

    auto try_create_device = [&](IDXGIAdapter1* candidate) -> bool {
        if (!candidate) return false;
        ID3D12Device* dev = nullptr;
        if (SUCCEEDED(D3D12CreateDevice(candidate, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev))) ||
            SUCCEEDED(D3D12CreateDevice(candidate, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
            impl_->device = dev;
            impl_->adapter = candidate;
            impl_->adapter->AddRef();
            return true;
        }
        return false;
    };


    if (prefer_warp) {
        IDXGIAdapter1* warp = nullptr;
        if (SUCCEEDED(impl_->factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) && warp) {
            try_create_device(warp);
            warp->Release();
        }
    }


    if (!impl_->device && blackwall::gpu::SmartAdapterSelectionEnabled()) {
        // Stage F68: rank every adapter DXGI enumerated before a device is
        // created, instead of taking the first one D3D12 accepts. The order
        // DXGI enumerates in is the order the firmware chose, and on a host
        // with both kinds of GPU that order is the integrated one more often
        // than not, so the first hit was the wrong card. The ranking runs on
        // the descriptors alone (`SelectDiscreteAdapter`): a discrete card
        // wins, an integrated one follows, and the software adapter stays the
        // last resort. A driver that refuses its own card is marked unusable
        // and the next ranked answer is tried, so the selection never sticks
        // on a device that cannot start.
        std::vector<blackwall::gpu::AdapterCandidate> candidates;
        std::vector<IDXGIAdapter1*> enumerated;
        for (UINT idx = 0;; ++idx) {
            IDXGIAdapter1* hw = nullptr;
            if (impl_->factory->EnumAdapters1(idx, &hw) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(hw->GetDesc1(&desc))) {
                blackwall::gpu::AdapterCandidate candidate;
                candidate.description = WideToUtf8(desc.Description);
                candidate.dedicated_video_memory = desc.DedicatedVideoMemory;
                candidate.shared_system_memory = desc.SharedSystemMemory;
                candidate.vendor_id = desc.VendorId;
                candidate.device_id = desc.DeviceId;
                candidate.software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
                candidate.device_creatable = true;
                candidate.enumeration_order = candidates.size();
                candidates.push_back(candidate);
                enumerated.push_back(hw);
            } else {
                hw->Release();
            }
        }
        for (;;) {
            const size_t pick = blackwall::gpu::SelectDiscreteAdapter(candidates);
            if (pick == static_cast<size_t>(-1)) {
                break;
            }
            if (try_create_device(enumerated[pick])) {
                break;
            }
            candidates[pick].device_creatable = false;
        }
        for (IDXGIAdapter1* hw : enumerated) {
            hw->Release();
        }
    } else if (!impl_->device) {
        for (UINT idx = 0;; ++idx) {
            IDXGIAdapter1* hw = nullptr;
            if (impl_->factory->EnumAdapters1(idx, &hw) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            hw->GetDesc1(&desc);
            const bool is_sw = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            if (!is_sw && try_create_device(hw)) {
                hw->Release();
                break;
            }
            hw->Release();
        }
    }

    if (!impl_->device) {
        IDXGIAdapter1* warp = nullptr;
        if (SUCCEEDED(impl_->factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) && warp) {
            try_create_device(warp);
            warp->Release();
        }
    }

    if (!impl_->device) {
        return Status::Error(StatusCode::DeviceError, "Failed to create any D3D12 device (HW or WARP)");
    }

    DXGI_ADAPTER_DESC1 adesc{};
    if (impl_->adapter && SUCCEEDED(impl_->adapter->GetDesc1(&adesc))) {
        adapter_info_.description = WideToUtf8(adesc.Description);
        adapter_info_.is_warp = (adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        adapter_info_.vendor_id = adesc.VendorId;
        adapter_info_.device_id = adesc.DeviceId;
        adapter_info_.dedicated_video_memory = static_cast<uint64_t>(adesc.DedicatedVideoMemory);
        adapter_info_.shared_system_memory = static_cast<uint64_t>(adesc.SharedSystemMemory);
        std::cerr << "[Blackwall][d3d12] Adapter: "
                  << (adapter_info_.description.empty() ? "unknown" : adapter_info_.description)
                  << (adapter_info_.is_warp ? " (WARP/software)" : " (hardware)") << "\n";
    }

    D3D12_FEATURE_DATA_ARCHITECTURE architecture{};
    architecture.NodeIndex = 0;
    if (SUCCEEDED(impl_->device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &architecture,
                                                      sizeof(architecture)))) {
        adapter_info_.is_uma = architecture.UMA != FALSE;
    }

    if (SUCCEEDED(impl_->device->QueryInterface(IID_PPV_ARGS(&impl_->device5))) && impl_->device5) {
        adapter_info_.supports_device5 = true;
    }

    ID3D12Device13* device13 = nullptr;
    if (SUCCEEDED(impl_->device->QueryInterface(IID_PPV_ARGS(&device13))) && device13) {
        adapter_info_.supports_device13 = true;
        device13->Release();
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
    if (SUCCEEDED(impl_->device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5)))) {
        adapter_info_.raytracing_tier = static_cast<uint32_t>(opts5.RaytracingTier);
    }


    // Probe the full capabilities (core + device) to populate the globals for tests.
    D3D12CoreCapabilities capabilities;
    if (ProbeD3D12Capabilities(impl_->device, capabilities).ok()) {
        // The core runtime info was already logged before device creation.
        // Log only device capabilities here.
        if (capabilities.device_queried) {
            std::cerr << "[Blackwall][d3d12] Device capabilities: Shader Model "
                      << ShaderModelName(capabilities.highest_shader_model)
                      << ", Resource Binding " << ResourceBindingTierName(capabilities.resource_binding_tier)
                      << ", DXR " << RaytracingTierName(capabilities.raytracing_tier)
                      << ", wave lanes " << capabilities.wave_lane_min << ".." << capabilities.wave_lane_max;
            if (capabilities.byte_offset_views_probed) {
                std::cerr << ", Byte-offset buffer views: "
                          << (capabilities.create_byte_offset_views_supported ? "supported" : "not supported")
                          << " (D3D12_OPTIONS22)";
            }
            std::cerr << "\n";
            adapter_info_.wave_lane_min = capabilities.wave_lane_min;
            adapter_info_.wave_lane_max = capabilities.wave_lane_max;
            adapter_info_.shader_model = capabilities.highest_shader_model;
            adapter_info_.resource_binding_tier = capabilities.resource_binding_tier;
        }
    } else {
        std::cerr << "[Blackwall][d3d12] The host capability probe failed\n";
    }

    // Issue #530: the host's device class (vendor, conservative RDNA 2 class,
    // maximum wave lanes) is resolved once here, at device creation, and
    // published for the translator defaults and the lift key.
    blackwall::gpu::ResolveHostDeviceFactsForDevice(impl_->device);

    // Stage F68: with the stage's switch on, the adapter's dedicated video
    // memory tunes the console profile - a 16 GiB card or more runs the Series
    // X profile, anything less the Series S one - and an adapter in the 4-6
    // GiB low-VRAM band arms the OOM guards beside it. The guard thresholds
    // stay at their defaults; the budget tracker (`xmem_mapping.h`) holds the
    // ledger and the eviction order, the guard states what a request may do
    // at the memory left.
    profile_plan_ = blackwall::gpu::SelectConsoleProfile(adapter_info_.dedicated_video_memory);
    low_vram_guard_armed_ = false;
    low_vram_guard_options_ = blackwall::gpu::OomGuardOptions{};
    if (blackwall::gpu::SmartAdapterSelectionEnabled()) {
        std::cerr << "[Blackwall][d3d12] Profile auto-tune: " << profile_plan_.profile_name
                  << " (" << (profile_plan_.console_memory_bytes / blackwall::gpu::kVramGiB)
                  << " GiB console memory) from "
                  << (adapter_info_.dedicated_video_memory / blackwall::gpu::kVramGiB)
                  << " GiB dedicated VRAM"
                  << (profile_plan_.low_vram ? ", low-VRAM OOM guards armed" : "") << "\n";
        low_vram_guard_armed_ = profile_plan_.low_vram;
    }
    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qdesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    hr = impl_->device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&impl_->queue));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateCommandQueue failed");
    }

    hr = impl_->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&impl_->allocator));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateCommandAllocator failed");
    }

    hr = impl_->device->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT, impl_->allocator, nullptr, IID_PPV_ARGS(&impl_->cmd_list));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateCommandList failed");
    }
    impl_->cmd_list->Close();

    hr = impl_->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&impl_->fence));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateFence failed");
    }
    impl_->fence_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!impl_->fence_event) {
        return Status::Error(StatusCode::DeviceError, "CreateEventA failed");
    }

    return Status::Ok();
}

void D3D12Backend::Shutdown() {
    // Issue #585: the device is going away, so its cache retires every entry
    // and drops the binding before anything else is released. The count is
    // kept on the backend so a caller can read what the teardown retired.
    if (lift_cache_) {
        const uint64_t before = lift_cache_->Stats().retired_entries;
        lift_cache_->RetireForDeviceTeardown();
        retired_lift_entries_ += lift_cache_->Stats().retired_entries - before;
        lift_cache_.reset();
    }
    lift_device_token_ = 0;
    if (impl_) {
        impl_->Cleanup();
    }
    adapter_info_ = D3D12AdapterInfo{};
}

Status D3D12Backend::RenderTestTriangle(uint32_t width, uint32_t height, FrameBufferRgba8& out_frame) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "D3D12Backend is not initialized");
    }
    if (width == 0 || height == 0) {
        return Status::Error(StatusCode::InvalidArgument, "Render dimensions must be > 0");
    }

    ID3DBlob* vs_blob = nullptr;
    ID3DBlob* ps_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    ID3DBlob* sig_blob = nullptr;
    ID3D12RootSignature* root_sig = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* rtv_heap = nullptr;
    ID3D12Resource* render_target = nullptr;
    ID3D12Resource* readback = nullptr;

    auto cleanup = [&]() {
        SafeRelease(readback);
        SafeRelease(render_target);
        SafeRelease(rtv_heap);
        SafeRelease(pso);
        SafeRelease(root_sig);
        SafeRelease(sig_blob);
        SafeRelease(err_blob);
        SafeRelease(ps_blob);
        SafeRelease(vs_blob);
    };

    HRESULT hr = D3DCompile(kTriangleHlsl, std::strlen(kTriangleHlsl), "blackwall_tri.hlsl",
                            nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vs_blob, &err_blob);
    if (FAILED(hr)) {
        std::string msg = err_blob ? std::string(static_cast<const char*>(err_blob->GetBufferPointer()),
                                                 err_blob->GetBufferSize())
                                   : "VS compile failed";
        cleanup();
        return Status::Error(StatusCode::ShaderError, msg);
    }

    SafeRelease(err_blob);
    hr = D3DCompile(kTriangleHlsl, std::strlen(kTriangleHlsl), "blackwall_tri.hlsl",
                    nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &ps_blob, &err_blob);
    if (FAILED(hr)) {
        std::string msg = err_blob ? std::string(static_cast<const char*>(err_blob->GetBufferPointer()),
                                                 err_blob->GetBufferSize())
                                   : "PS compile failed";
        cleanup();
        return Status::Error(StatusCode::ShaderError, msg);
    }

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    SafeRelease(err_blob);
    hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &err_blob);
    if (FAILED(hr)) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "D3D12SerializeRootSignature failed");
    }

    hr = impl_->device->CreateRootSignature(0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(),
                                            IID_PPV_ARGS(&root_sig));
    if (FAILED(hr)) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "CreateRootSignature failed");
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = root_sig;
    pso_desc.VS = {vs_blob->GetBufferPointer(), vs_blob->GetBufferSize()};
    pso_desc.PS = {ps_blob->GetBufferPointer(), ps_blob->GetBufferSize()};
    pso_desc.BlendState.AlphaToCoverageEnable = FALSE;
    pso_desc.BlendState.IndependentBlendEnable = FALSE;
    for (auto& rt : pso_desc.BlendState.RenderTarget) {
        rt.BlendEnable = FALSE;
        rt.LogicOpEnable = FALSE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_ZERO;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso_desc.RasterizerState.DepthClipEnable = TRUE;
    pso_desc.DepthStencilState.DepthEnable = FALSE;
    pso_desc.DepthStencilState.StencilEnable = FALSE;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.NumRenderTargets = 1;
    pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso_desc.SampleDesc.Count = 1;

    hr = impl_->device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "CreateGraphicsPipelineState failed");
    }

    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
    rtv_heap_desc.NumDescriptors = 1;
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hr = impl_->device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&rtv_heap));
    if (FAILED(hr)) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "CreateDescriptorHeap(RTV) failed");
    }

    D3D12_HEAP_PROPERTIES default_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC rt_desc{};
    rt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rt_desc.Width = width;
    rt_desc.Height = height;
    rt_desc.DepthOrArraySize = 1;
    rt_desc.MipLevels = 1;
    rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_desc.SampleDesc.Count = 1;
    rt_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rt_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_CLEAR_VALUE clear_val{};
    clear_val.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    clear_val.Color[0] = 0.05f;
    clear_val.Color[1] = 0.08f;
    clear_val.Color[2] = 0.14f;
    clear_val.Color[3] = 1.0f;

    hr = impl_->device->CreateCommittedResource(
        &default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
        &clear_val, IID_PPV_ARGS(&render_target));
    if (FAILED(hr)) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "CreateCommittedResource(RT) failed");
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    impl_->device->CreateRenderTargetView(render_target, nullptr, rtv_handle);

    const UINT row_pitch = (width * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) &
                           ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    const UINT64 readback_size = static_cast<UINT64>(row_pitch) * height;

    D3D12_HEAP_PROPERTIES rb_heap{};
    rb_heap.Type = D3D12_HEAP_TYPE_READBACK;

    D3D12_RESOURCE_DESC rb_desc{};
    rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb_desc.Width = readback_size;
    rb_desc.Height = 1;
    rb_desc.DepthOrArraySize = 1;
    rb_desc.MipLevels = 1;
    rb_desc.Format = DXGI_FORMAT_UNKNOWN;
    rb_desc.SampleDesc.Count = 1;
    rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    hr = impl_->device->CreateCommittedResource(
        &rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&readback));
    if (FAILED(hr)) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "CreateCommittedResource(Readback) failed");
    }

    impl_->allocator->Reset();
    impl_->cmd_list->Reset(impl_->allocator, pso);

    D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    impl_->cmd_list->SetGraphicsRootSignature(root_sig);
    impl_->cmd_list->RSSetViewports(1, &vp);
    impl_->cmd_list->RSSetScissorRects(1, &scissor);
    impl_->cmd_list->OMSetRenderTargets(1, &rtv_handle, FALSE, nullptr);
    impl_->cmd_list->ClearRenderTargetView(rtv_handle, clear_val.Color, 0, nullptr);
    impl_->cmd_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    impl_->cmd_list->DrawInstanced(3, 1, 0, 0);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = render_target;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    impl_->cmd_list->ResourceBarrier(1, &barrier);

    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = render_target;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src_loc.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = readback;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst_loc.PlacedFootprint.Offset = 0;
    dst_loc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst_loc.PlacedFootprint.Footprint.Width = width;
    dst_loc.PlacedFootprint.Footprint.Height = height;
    dst_loc.PlacedFootprint.Footprint.Depth = 1;
    dst_loc.PlacedFootprint.Footprint.RowPitch = row_pitch;

    impl_->cmd_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
    impl_->cmd_list->Close();

    ID3D12CommandList* lists[] = {impl_->cmd_list};
    impl_->queue->ExecuteCommandLists(1, lists);

    Status wait_st = impl_->WaitForGpu();
    if (!wait_st.ok()) {
        cleanup();
        return wait_st;
    }

    void* mapped = nullptr;
    D3D12_RANGE read_range{0, static_cast<SIZE_T>(readback_size)};
    hr = readback->Map(0, &read_range, &mapped);
    if (FAILED(hr) || !mapped) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "Readback Map failed");
    }

    out_frame.width = width;
    out_frame.height = height;
    out_frame.pixels.resize(static_cast<size_t>(width) * height * 4);
    const auto* src_bytes = static_cast<const uint8_t*>(mapped);
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(out_frame.pixels.data() + static_cast<size_t>(y) * width * 4,
                    src_bytes + static_cast<size_t>(y) * row_pitch,
                    static_cast<size_t>(width) * 4);
    }

    D3D12_RANGE empty_range{0, 0};
    readback->Unmap(0, &empty_range);
    cleanup();
    return Status::Ok();
}

Status D3D12Backend::ValidateXMemHeapPlan(const XMemHeapPlan& plan, uint64_t size,
                                          std::string& out_detail) {
    out_detail.clear();
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "D3D12Backend is not initialized");
    }
    D3D12_HEAP_DESC desc{};
    desc.SizeInBytes = size == 0 ? kXMemClusterBytes : size;
    desc.Alignment = 0;
    switch (plan.kind) {
        case XMemHeapKind::CustomUma:
            desc.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
            desc.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
            desc.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
            break;
        case XMemHeapKind::Upload:
            desc.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
            break;
        case XMemHeapKind::Default:
        default:
            desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            break;
    }
    desc.Properties.VisibleNodeMask = 1;
    desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    ID3D12Heap* heap = nullptr;
    const HRESULT hr = impl_->device->CreateHeap(&desc, IID_PPV_ARGS(&heap));
    if (heap) {
        heap->Release();
    }
    char buffer[256] = {};
    std::snprintf(buffer, sizeof(buffer), "heap=%s type=%u cpu=%u pool=%u flags=0x%x hr=0x%08lX", plan.name,
                  static_cast<unsigned>(desc.Properties.Type),
                  static_cast<unsigned>(desc.Properties.CPUPageProperty),
                  static_cast<unsigned>(desc.Properties.MemoryPoolPreference),
                  static_cast<unsigned>(desc.Flags), static_cast<unsigned long>(hr));
    out_detail = buffer;
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateHeap failed for the XMem heap plan: " + out_detail);
    }
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// Rung 3 - a heap opened over memory the runner already owns
// ---------------------------------------------------------------------------

XMemOpenedHeap::XMemOpenedHeap() = default;
XMemOpenedHeap::~XMemOpenedHeap() { Reset(); }

void XMemOpenedHeap::Reset() {
    if (heap_) {
        static_cast<ID3D12Heap*>(heap_)->Release();
        heap_ = nullptr;
    }
}

Status XMemOpenedHeap::Open(void* device, void* address, uint64_t size) {
    detail_.clear();
    if (!device) {
        return Status::Error(StatusCode::InvalidArgument, "XMemOpenedHeap::Open needs a D3D12 device");
    }
    if (!address || size == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "XMemOpenedHeap::Open needs an address and a size");
    }
    if (reinterpret_cast<uintptr_t>(address) % kXMemPageBytes != 0 ||
        size % kXMemPageBytes != 0) {
        detail_ = "range is not 64 KiB aligned at both ends";
        return Status::Error(StatusCode::InvalidArgument, detail_);
    }

    Reset();
    ID3D12Device3* device3 = nullptr;
    if (FAILED(static_cast<ID3D12Device*>(device)->QueryInterface(IID_PPV_ARGS(&device3))) || !device3) {
        detail_ = "ID3D12Device3 is not on this device";
        return Status::Error(StatusCode::NotImplemented,
                             "OpenExistingHeapFromAddress needs ID3D12Device3: " + detail_);
    }

    ID3D12Heap* heap = nullptr;
    const HRESULT hr = device3->OpenExistingHeapFromAddress(address, IID_PPV_ARGS(&heap));
    device3->Release();
    if (FAILED(hr) || !heap) {
        char buffer[128] = {};
        std::snprintf(buffer, sizeof(buffer),
                      "OpenExistingHeapFromAddress refused size=%llu hr=0x%08lX",
                      static_cast<unsigned long long>(size), static_cast<unsigned long>(hr));
        detail_ = buffer;
        return Status::Error(StatusCode::DeviceError, detail_);
    }

    heap_ = heap;
    const D3D12_HEAP_DESC desc = heap->GetDesc();
    char buffer[192] = {};
    std::snprintf(buffer, sizeof(buffer), "heap opened size=%llu type=%u cpu=%u pool=%u flags=0x%x",
                  static_cast<unsigned long long>(desc.SizeInBytes),
                  static_cast<unsigned>(desc.Properties.Type),
                  static_cast<unsigned>(desc.Properties.CPUPageProperty),
                  static_cast<unsigned>(desc.Properties.MemoryPoolPreference),
                  static_cast<unsigned>(desc.Flags));
    detail_ = buffer;
    return Status::Ok();
}

#else

struct D3D12Backend::Impl {};
D3D12Backend::D3D12Backend() = default;
D3D12Backend::~D3D12Backend() { Shutdown(); }

// Single-threaded contract (issue #585): the lazy creation below is not locked,
// so the first call must happen on one thread, before worker threads reach the
// cache; the cache it returns is thread safe on its own.
rdna2::LiftCache& D3D12Backend::LiftCache() {
    if (!lift_cache_) {
        if (lift_device_token_ == 0) lift_device_token_ = gpu::NextLiftDeviceToken();
        lift_cache_ = std::make_shared<rdna2::LiftCache>();
        lift_cache_->BindDevice(lift_device_token_);
    }
    return *lift_cache_;
}

std::shared_ptr<rdna2::LiftCache> D3D12Backend::LiftCacheShared() {
    LiftCache();
    return lift_cache_;
}

const rdna2::LiftCache* D3D12Backend::LiftCacheIfCreated() const noexcept {
    return lift_cache_.get();
}
bool D3D12Backend::IsInitialized() const noexcept { return false; }
Status D3D12Backend::Initialize(bool, bool) {
    return Status::Error(StatusCode::NotImplemented, "D3D12Backend requires Windows");
}
void D3D12Backend::Shutdown() {
    if (lift_cache_) {
        const uint64_t before = lift_cache_->Stats().retired_entries;
        lift_cache_->RetireForDeviceTeardown();
        retired_lift_entries_ += lift_cache_->Stats().retired_entries - before;
        lift_cache_.reset();
    }
    lift_device_token_ = 0;
}
Status D3D12Backend::RenderTestTriangle(uint32_t, uint32_t, FrameBufferRgba8&) {
    return Status::Error(StatusCode::NotImplemented, "D3D12Backend requires Windows");
}
Status D3D12Backend::ValidateXMemHeapPlan(const XMemHeapPlan&, uint64_t, std::string&) {
    return Status::Error(StatusCode::NotImplemented, "D3D12Backend requires Windows");
}

XMemOpenedHeap::XMemOpenedHeap() = default;
XMemOpenedHeap::~XMemOpenedHeap() = default;
void XMemOpenedHeap::Reset() { heap_ = nullptr; }
Status XMemOpenedHeap::Open(void*, void*, uint64_t) {
    detail_ = "OpenExistingHeapFromAddress requires Windows";
    return Status::Error(StatusCode::NotImplemented, detail_);
}

#endif

}  // namespace blackwall
