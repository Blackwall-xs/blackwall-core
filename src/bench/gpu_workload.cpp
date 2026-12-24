// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M2: the D3D12 machine under the harness's frames, and the shaders it runs.
//
// The header says what each kind of frame does. This is how: one device, one
// DIRECT queue, one command list per frame, one fence value waited on per frame,
// and a CPU check of what the frame produced. A frame that cannot retire on its
// fence reports `executed` false, a path the adapter refuses (an opened heap on a
// software rasterizer, a swap chain in a session with no display) is reported in
// `fallback` with the reason instead of being silently replaced, and a readback
// the CPU's check disagrees with is reported in `verification`.

#include "gpu_workload.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "blackwall/bench/benchmark.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include "blackwall/gpu/coherence.h"
#include "blackwall/gpu/d3d12_backend.h"
#include "blackwall/gpu/d3d12_core_probe.h"
#endif

namespace blackwall::bench::detail {

const char* GpuFrameKindName(GpuFrameKind kind) noexcept {
    switch (kind) {
        case GpuFrameKind::R1StagedUploadCopy:
            return "rung2-staged-upload-copy";
        case GpuFrameKind::R1OpenedHeapRead:
            return "rung3-opened-heap-read";
        case GpuFrameKind::R2GpuWriteReadback:
            return "rung2-gpu-write-readback";
        case GpuFrameKind::R2GpuWriteInPlace:
            return "rung3-gpu-write-in-place";
        case GpuFrameKind::R3StagedTexture:
            return "rung2-staged-tiled-texture";
        case GpuFrameKind::R3RowMajorTexture:
            return "rung3-opened-heap-row-major-texture";
        case GpuFrameKind::RenderInternalUpscale:
            return "resolution-ladder-internal-upscale";
        case GpuFrameKind::None:
        default:
            return "none";
    }
}

#if defined(_WIN32)

namespace {

// The words the CPU checks out of one frame's range. A range of any size is
// sampled at this many positions, so the CPU's own read cost is a constant and
// the GPU work is what scales with the range.
constexpr uint32_t kCheckedWords = 4096;

// One sampler position per this many words of the range: odd and coprime with
// the ranges the harness uses, so the positions walk the whole buffer instead
// of landing on one cache line.
constexpr uint32_t kWordStride = 40503;

// Bytes of the output target the ladder checksums per frame. The whole target
// would cost more than the frame it checks; the top-left block still carries
// the colour the internal pass wrote.
constexpr uint64_t kLadderChecksumBytes = 256ull * 1024ull;

// Threads per compute group, and the groups a dispatch of `count` threads needs.
constexpr uint32_t kThreadsPerGroup = 64;

// FNV-1a, the hash the reports use for a readback. 64-bit, so two different
// frames do not collide by accident.
constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

uint64_t HashBytes(uint64_t hash, const uint8_t* bytes, size_t count) {
    for (size_t index = 0; index < count; ++index) {
        hash ^= bytes[index];
        hash *= kFnvPrime;
    }
    return hash;
}

// The shaders. One blob, seven entry points: the three compute passes the ADR
// 0004 arms run and the two stages the resolution ladder renders with.
constexpr const char* kBenchHlsl = R"(
// The range the frame writes, the range it reads, and the texture it samples.
RWByteAddressBuffer gTarget : register(u0);
ByteAddressBuffer gSource : register(t1);
Texture2D<float4> gTexture : register(t0);
SamplerState gSampler : register(s0);
SamplerState gLinearSampler : register(s1);

// x and y are the pass's own counts, z a stride and w the frame seed; which one
// means what is the pass's own business and its comment says.
cbuffer Params : register(b0) {
    uint4 gParams;
};

// Writes the harness's pattern into the range. Every word is a function of its
// index and the frame's seed, so the CPU rebuilds the same bytes and compares.
[numthreads(64, 1, 1)]
void CSWritePattern(uint3 tid : SV_DispatchThreadID) {
    const uint index = tid.x;
    if (index >= gParams.x) {
        return;
    }
    const uint seed = gParams.w;
    const uint base = index * 2654435761u;
    gTarget.Store4(index * 16u, uint4(base, base ^ seed, base + 0x9E3779B9u, 0x5A5A5A5Au ^ seed));
}

// Reads the range the GPU is given and writes one word per position it looked
// at, so the CPU can check that the GPU saw what the CPU put there.
[numthreads(64, 1, 1)]
void CSCollectWords(uint3 tid : SV_DispatchThreadID) {
    const uint index = tid.x;
    if (index >= gParams.x) {
        return;
    }
    const uint word = (index * gParams.z) % gParams.y;
    gTarget.Store4(index * 16u, gSource.Load4(word * 16u));
}

// Samples the generated texture at gParams.x positions that walk the whole
// surface, and writes the packed texel each sample returned. The sampler is a
// point sampler and every position is a texel centre, so the value the shader
// reads is exactly the byte the CPU wrote.
[numthreads(64, 1, 1)]
void CSSampleTexture(uint3 tid : SV_DispatchThreadID) {
    const uint index = tid.x;
    if (index >= gParams.x) {
        return;
    }
    const uint total = gParams.y * gParams.z;
    const uint position = (index * 40503u) % total;
    const uint x = position % gParams.y;
    const uint y = position / gParams.y;
    const float2 uv = float2((x + 0.5f) / (float)gParams.y, (y + 0.5f) / (float)gParams.z);
    const float4 texel = gTexture.SampleLevel(gSampler, uv, 0);
    const uint packed = (uint)round(saturate(texel.r) * 255.0f) |
                        ((uint)round(saturate(texel.g) * 255.0f) << 8) |
                        ((uint)round(saturate(texel.b) * 255.0f) << 16) |
                        ((uint)round(saturate(texel.a) * 255.0f) << 24);
    gTarget.Store(index * 4u, packed);
}

struct VSOut {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

// One triangle that covers the viewport, so a rung renders with one draw.
VSOut VSFullscreen(uint vertex : SV_VertexID) {
    float2 corners[3] = { float2(-1.0f, -1.0f), float2(-1.0f, 3.0f), float2(3.0f, -1.0f) };
    VSOut result;
    result.position = float4(corners[vertex], 0.0f, 1.0f);
    result.uv = float2((corners[vertex].x + 1.0f) * 0.5f,
                       1.0f - (corners[vertex].y + 1.0f) * 0.5f);
    return result;
}

// The internal pass onto the rung's own target. Its colour depends on the
// target's size and on the frame, so two rungs never produce the same pixels
// and the readback says which rung rendered it.
float4 PSRenderInternal(VSOut input) : SV_TARGET {
    const float width = (float)gParams.x;
    const float height = (float)gParams.y;
    const float seed = (float)(gParams.w % 97u) * 0.01f;
    float3 colour;
    colour.r = frac(input.uv.x + width * 0.0001f);
    colour.g = frac(input.uv.y + height * 0.0001f);
    colour.b = frac(input.uv.x * input.uv.y + seed);
    return float4(colour, 1.0f);
}

// The upscale onto the one fixed output target: one bilinear sample of the
// internal target per output pixel.
float4 PSUpscale(VSOut input) : SV_TARGET {
    return float4(gTexture.SampleLevel(gLinearSampler, input.uv, 0).rgb, 1.0f);
}
)";

// The pattern the write pass produces for one 16-byte record. The shader and
// this function must agree exactly; both do 32-bit wrapping arithmetic.
void ExpectPattern(uint32_t index, uint32_t seed, uint32_t out[4]) {
    const uint32_t base = index * 2654435761u;
    out[0] = base;
    out[1] = base ^ seed;
    out[2] = base + 0x9E3779B9u;
    out[3] = 0x5A5A5A5Au ^ seed;
}

// The word index a sample position reads: the same arithmetic the collect pass
// does, in the same 32-bit width.
uint32_t SampleWord(uint32_t index, uint32_t words) {
    if (words == 0) {
        return 0;
    }
    return (index * kWordStride) % words;
}

// The texel a sample position reads, from a texture the CPU generated. The same
// position arithmetic the sample pass does.
void SampleTexel(uint32_t index, uint32_t width, uint32_t height, uint32_t& x, uint32_t& y) {
    const uint32_t total = width * height;
    const uint32_t position = total == 0 ? 0 : (index * kWordStride) % total;
    x = position % width;
    y = position / width;
}

// The bytes one texel of the generated texture holds. A function of the texel
// coordinate, so both texture paths upload the same surface.
void TexelBytes(uint32_t x, uint32_t y, uint8_t out[4]) {
    out[0] = static_cast<uint8_t>((x * 7u + y * 13u) & 0xFFu);
    out[1] = static_cast<uint8_t>((x * 3u + y * 29u) & 0xFFu);
    out[2] = static_cast<uint8_t>((x ^ y) & 0xFFu);
    out[3] = 0xFFu;
}

uint32_t PackTexel(const uint8_t texel[4]) {
    return static_cast<uint32_t>(texel[0]) | (static_cast<uint32_t>(texel[1]) << 8) |
           (static_cast<uint32_t>(texel[2]) << 16) | (static_cast<uint32_t>(texel[3]) << 24);
}

std::string NarrowWide(const wchar_t* wide) {
    if (wide == nullptr || wide[0] == L'\0') {
        return std::string();
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return std::string();
    }
    std::string text(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, text.data(), needed, nullptr, nullptr);
    return text;
}

template <typename T>
void SafeRelease(T*& pointer) {
    if (pointer != nullptr) {
        pointer->Release();
        pointer = nullptr;
    }
}

// The window class every swap chain this process presents to is created from.
//
// A ladder runs one workload per rung, so the class is wanted and dropped once
// per rung. The first window that needs it registers it and the last one that
// stops needing it unregisters it, so a ladder neither leaks a class nor keeps
// registering a name the process already holds.
constexpr const char* kBenchWindowClass = "BlackwallBenchHiddenWindow";

struct BenchWindowClass {
    std::mutex mutex;
    uint32_t references = 0;
};

BenchWindowClass& BenchWindowClassState() {
    static BenchWindowClass state;
    return state;
}

bool AcquireBenchWindowClass(HINSTANCE instance) {
    BenchWindowClass& state = BenchWindowClassState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.references == 0) {
        WNDCLASSEXA window_class{};
        window_class.cbSize = sizeof(window_class);
        window_class.lpfnWndProc = DefWindowProcA;
        window_class.hInstance = instance;
        window_class.lpszClassName = kBenchWindowClass;
        if (RegisterClassExA(&window_class) == 0) {
            return false;
        }
    }
    ++state.references;
    return true;
}

void ReleaseBenchWindowClass() {
    BenchWindowClass& state = BenchWindowClassState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.references == 0) {
        return;
    }
    --state.references;
    if (state.references == 0) {
        // Every window of the class is destroyed before the last reference goes.
        UnregisterClassA(kBenchWindowClass, GetModuleHandleA(nullptr));
    }
}

// How long a frame waits for the session to hand a back buffer back before the
// chain is dropped and the run's presents become its queue submits.
constexpr DWORD kPresentWaitMs = 30000;

// How many debug layer messages one diagnostics read hands back. The counts are
// the totals; the descriptions are the first of them, because a run that stored
// thousands has thousands of the same mistake.
constexpr size_t kReportedDebugMessages = 16;

// Whether a copy can move one texture's bytes into another: a copy compares the
// two descriptions, so the blit onto a back buffer is only recorded when the
// buffer and the output target agree on every field the copy looks at.
bool SameCopyShape(const D3D12_RESOURCE_DESC& left, const D3D12_RESOURCE_DESC& right) {
    return left.Dimension == right.Dimension && left.Width == right.Width &&
           left.Height == right.Height && left.DepthOrArraySize == right.DepthOrArraySize &&
           left.MipLevels == right.MipLevels && left.Format == right.Format &&
           left.SampleDesc.Count == right.SampleDesc.Count &&
           left.SampleDesc.Quality == right.SampleDesc.Quality;
}

// A buffer description: raw bytes, one mip, no format.
D3D12_RESOURCE_DESC RawBufferDesc(uint64_t bytes, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return desc;
}

D3D12_RESOURCE_DESC TextureDesc(uint32_t width, uint32_t height, D3D12_RESOURCE_FLAGS flags,
                                D3D12_TEXTURE_LAYOUT layout) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Layout = layout;
    desc.Flags = flags;
    return desc;
}

// The row pitch a texture footprint has to use.
uint32_t AlignedRowPitch(uint32_t width) {
    const uint32_t bytes = width * 4u;
    return (bytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
}

}  // namespace

struct GpuBenchWorkload::Impl {
    GpuFrameKind kind = GpuFrameKind::None;
    uint64_t range_bytes = 0;
    Resolution internal{};
    Resolution output{};
    bool want_present = false;

    std::string adapter_description;
    std::string path;
    std::string fallback;
    std::string verification;
    std::string present_path = "queue-submit";
    bool warp = false;
    bool prefer_warp = false;
    bool watch_verified = false;

    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fence_event = nullptr;
    uint64_t fence_value = 0;
    uint64_t executed_frames = 0;

    ID3D12RootSignature* root_signature = nullptr;
    ID3D12PipelineState* pso_write = nullptr;
    ID3D12PipelineState* pso_collect = nullptr;
    ID3D12PipelineState* pso_sample = nullptr;
    ID3D12PipelineState* pso_render = nullptr;
    ID3D12PipelineState* pso_upscale = nullptr;
    ID3D12DescriptorHeap* view_heap = nullptr;
    ID3D12DescriptorHeap* rtv_heap = nullptr;
    UINT view_stride = 0;
    UINT rtv_stride = 0;

    // The buffer kinds: one staging source, one range, one small result buffer
    // the compute pass fills, and one readback the CPU checks.
    ID3D12Resource* staging = nullptr;
    void* staging_mapped = nullptr;
    ID3D12Resource* range = nullptr;
    ID3D12Resource* results = nullptr;
    ID3D12Resource* readback = nullptr;
    uint64_t results_bytes = 0;
    uint64_t readback_bytes = 0;
    // Whether the range is a resource placed on a heap opened over the harness's
    // own watched pages, and whether the CPU reads that memory in place.
    bool opened_heap = false;
    bool read_in_place = false;
    gpu::WriteWatch watch;
    XMemOpenedHeap heap;
    // The resource state the range was left in by the frame before.
    D3D12_RESOURCE_STATES range_state = D3D12_RESOURCE_STATE_COPY_DEST;
    D3D12_RESOURCE_STATES results_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // Set by a frame that recorded the blit onto the swap chain's back buffer,
    // and by the present that followed it, which is what teardown has to wait
    // for.
    bool present_frame = false;
    bool presented_since_drain = false;

    // The texture kinds.
    uint32_t texture_width = 0;
    uint32_t texture_height = 0;
    uint32_t texture_pitch = 0;
    ID3D12Resource* texture = nullptr;
    D3D12_RESOURCE_STATES texture_state = D3D12_RESOURCE_STATE_COPY_DEST;

    // The ladder: one internal target of the rung's resolution, one fixed output
    // target, and the swap chain a present goes through when the session has one.
    ID3D12Resource* internal_target = nullptr;
    ID3D12Resource* output_target = nullptr;
    uint64_t output_readback_bytes = 0;
    D3D12_RESOURCE_STATES internal_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_STATES output_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    // The swap chain, every back buffer it holds, and the resource state each
    // one is in. A flip chain hands its buffers out in turn, so the buffer one
    // frame writes is not the buffer the frame before it wrote: a workload that
    // held only the first buffer would write the buffer the session is still
    // presenting.
    IDXGISwapChain3* swap_chain = nullptr;
    std::vector<ID3D12Resource*> swap_buffers;
    std::vector<D3D12_RESOURCE_STATES> swap_buffer_states;
    // The handle the chain signals when it has a back buffer free again. The
    // chain owns it, so it is forgotten with the chain and never closed here.
    HANDLE present_waitable = nullptr;
    HWND window = nullptr;
    // Whether this object holds the shared window class registration.
    bool window_class_acquired = false;
    // The debug layer's own totals, which only a device created after the layer
    // was enabled reports at all.
    uint32_t debug_errors = 0;
    uint32_t debug_corruptions = 0;

    ~Impl() { Shutdown(); }

    void Shutdown();
    Status Initialize(GpuFrameKind frame_kind, uint64_t bytes, const Resolution& internal_res,
                      const Resolution& output_res, bool present, bool prefer_warp);
    Status ExecuteFrame(uint64_t frame_index, GpuFrameResult& out);

    Status CreateDevice();
    Status CreateStates();
    Status CreateBufferResources();
    Status CreateTextureResources();
    Status CreateLadderResources();
    Status CreateSwapChain();
    // Releases every back buffer and then the chain, in that order, so a ring
    // buffer cannot outlive the rotation it belongs to.
    void DropSwapChain();
    // Waits for the GPU to finish the work the last present queued.
    void DrainPresent();
    GpuDeviceDiagnostics ReadDiagnostics();

    Status ResetList();
    Status SubmitAndWait(uint64_t& fence_reached);
    void Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES& tracked,
                    D3D12_RESOURCE_STATES after);
    void SetComputeConstants(uint32_t x, uint32_t y, uint32_t z, uint32_t w);

    Status RunR1Staged(uint32_t seed, GpuFrameResult& out);
    Status RunR1Opened(uint32_t seed, GpuFrameResult& out);
    Status RunR2Readback(uint32_t seed, GpuFrameResult& out);
    Status RunR2InPlace(uint32_t seed, GpuFrameResult& out);
    Status RunR3Texture(uint32_t seed, GpuFrameResult& out);
    Status RunLadder(uint32_t seed, GpuFrameResult& out);

    Status VerifyPatternBuffer(uint32_t seed, GpuFrameResult& out);
    Status VerifySampleBuffer(uint32_t seed, GpuFrameResult& out);
    Status VerifyRegionInPlace(uint32_t seed, GpuFrameResult& out);
    Status VerifyTexels(uint32_t seed, GpuFrameResult& out);
    Status VerifyOutput(GpuFrameResult& out);
};

// ---------------------------------------------------------------------------
// The device
// ---------------------------------------------------------------------------

void GpuBenchWorkload::Impl::Shutdown() {
    // The presented frames go first: every back buffer, then the chain, and only
    // then the window the chain presented to.
    DropSwapChain();
    if (window != nullptr) {
        DestroyWindow(window);
        window = nullptr;
    }
    if (window_class_acquired) {
        ReleaseBenchWindowClass();
        window_class_acquired = false;
    }
    SafeRelease(internal_target);
    SafeRelease(output_target);
    SafeRelease(texture);
    SafeRelease(readback);
    SafeRelease(results);
    SafeRelease(range);
    if (staging_mapped != nullptr && staging != nullptr) {
        staging->Unmap(0, nullptr);
        staging_mapped = nullptr;
    }
    SafeRelease(staging);
    heap.Reset();
    watch.Release();
    SafeRelease(pso_upscale);
    SafeRelease(pso_render);
    SafeRelease(pso_sample);
    SafeRelease(pso_collect);
    SafeRelease(pso_write);
    SafeRelease(root_signature);
    SafeRelease(view_heap);
    SafeRelease(rtv_heap);
    if (fence_event != nullptr) {
        CloseHandle(fence_event);
        fence_event = nullptr;
    }
    SafeRelease(fence);
    SafeRelease(list);
    SafeRelease(allocator);
    SafeRelease(queue);
    SafeRelease(device);
    SafeRelease(adapter);
    SafeRelease(factory);
}

Status GpuBenchWorkload::Impl::CreateDevice() {
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr) || factory == nullptr) {
        return Status::Error(StatusCode::DeviceError, "CreateDXGIFactory1 failed");
    }

    // The hardware adapter first, because the same arm has to run on the card
    // that would run it; WARP is the fallback, and the report says which one
    // answered.
    auto try_create = [&](IDXGIAdapter1* candidate) -> bool {
        if (candidate == nullptr) {
            return false;
        }
        ID3D12Device* created = nullptr;
        if (FAILED(D3D12CreateDevice(candidate, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&created))) ||
            created == nullptr) {
            return false;
        }
        device = created;
        adapter = candidate;
        adapter->AddRef();
        return true;
    };

    if (prefer_warp) {
        IDXGIAdapter1* warp_adapter = nullptr;
        if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp_adapter))) &&
            warp_adapter != nullptr) {
            try_create(warp_adapter);
            warp_adapter->Release();
        }
    }

    IDXGIFactory6* factory6 = nullptr;
    if (device == nullptr &&
        SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory6))) && factory6 != nullptr) {
        IDXGIAdapter1* preferred = nullptr;
        if (SUCCEEDED(factory6->EnumAdapterByGpuPreference(
                0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&preferred))) &&
            preferred != nullptr) {
            DXGI_ADAPTER_DESC1 desc{};
            const bool software = SUCCEEDED(preferred->GetDesc1(&desc)) &&
                                  (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            if (!software) {
                try_create(preferred);
            }
            preferred->Release();
        }
        factory6->Release();
    }

    if (device == nullptr) {
        for (UINT index = 0;; ++index) {
            IDXGIAdapter1* candidate = nullptr;
            if (factory->EnumAdapters1(index, &candidate) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (candidate == nullptr) {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            const bool software = SUCCEEDED(candidate->GetDesc1(&desc)) &&
                                  (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            if (!software && try_create(candidate)) {
                candidate->Release();
                break;
            }
            candidate->Release();
        }
    }

    if (device == nullptr) {
        IDXGIAdapter1* warp_adapter = nullptr;
        if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp_adapter))) &&
            warp_adapter != nullptr) {
            try_create(warp_adapter);
            warp_adapter->Release();
        }
    }

    if (device == nullptr) {
        return Status::Error(StatusCode::DeviceError,
                             "No D3D12 device could be created for the harness");
    }

    DXGI_ADAPTER_DESC1 desc{};
    if (adapter != nullptr && SUCCEEDED(adapter->GetDesc1(&desc))) {
        adapter_description = NarrowWide(desc.Description);
        warp = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
    }

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    hr = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateCommandQueue failed");
    }

    hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateCommandAllocator failed");
    }

    hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
                                   IID_PPV_ARGS(&list));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateCommandList failed");
    }
    list->Close();

    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateFence failed");
    }
    fence_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (fence_event == nullptr) {
        return Status::Error(StatusCode::DeviceError, "CreateEventA failed");
    }

    return Status::Ok();
}

Status GpuBenchWorkload::Impl::CreateStates() {
    const bool graphics = kind == GpuFrameKind::RenderInternalUpscale;

    // One root signature serves every pass: root constants for the frame's own
    // numbers, one descriptor table for the texture the texture passes sample,
    // a root buffer SRV and a root buffer UAV for the buffer passes, and two
    // static samplers (point for the exact texel, linear for the upscale).
    D3D12_DESCRIPTOR_RANGE range_desc{};
    range_desc.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range_desc.NumDescriptors = 1;
    range_desc.BaseShaderRegister = 0;
    range_desc.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER parameters[4]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.ShaderRegister = 0;
    parameters[0].Constants.Num32BitValues = 4;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable.NumDescriptorRanges = 1;
    parameters[1].DescriptorTable.pDescriptorRanges = &range_desc;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    parameters[2].Descriptor.ShaderRegister = 1;
    parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameters[3].Descriptor.ShaderRegister = 0;
    parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC samplers[2]{};
    for (int index = 0; index < 2; ++index) {
        samplers[index].Filter = index == 0 ? D3D12_FILTER_MIN_MAG_MIP_POINT
                                            : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samplers[index].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[index].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[index].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[index].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samplers[index].BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        samplers[index].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[index].ShaderRegister = static_cast<UINT>(index);
        samplers[index].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }

    D3D12_ROOT_SIGNATURE_DESC signature_desc{};
    signature_desc.NumParameters = 4;
    signature_desc.pParameters = parameters;
    signature_desc.NumStaticSamplers = 2;
    signature_desc.pStaticSamplers = samplers;
    signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ID3DBlob* signature_blob = nullptr;
    ID3DBlob* error_blob = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&signature_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                             &signature_blob, &error_blob);
    if (FAILED(hr) || signature_blob == nullptr) {
        const std::string message =
            error_blob != nullptr
                ? std::string(static_cast<const char*>(error_blob->GetBufferPointer()),
                              error_blob->GetBufferSize())
                : std::string("D3D12SerializeRootSignature failed");
        SafeRelease(error_blob);
        return Status::Error(StatusCode::DeviceError, message);
    }
    hr = device->CreateRootSignature(0, signature_blob->GetBufferPointer(),
                                     signature_blob->GetBufferSize(),
                                     IID_PPV_ARGS(&root_signature));
    SafeRelease(signature_blob);
    SafeRelease(error_blob);
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateRootSignature failed");
    }

    auto compile = [&](const char* entry, const char* target, ID3DBlob** out) -> Status {
        ID3DBlob* error = nullptr;
        const HRESULT compiled = D3DCompile(kBenchHlsl, std::strlen(kBenchHlsl),
                                           "blackwall_bench.hlsl", nullptr, nullptr, entry,
                                           target, 0, 0, out, &error);
        if (FAILED(compiled) || *out == nullptr) {
            const std::string message =
                error != nullptr ? std::string(static_cast<const char*>(error->GetBufferPointer()),
                                               error->GetBufferSize())
                                 : std::string(entry) + " did not compile";
            SafeRelease(error);
            return Status::Error(StatusCode::ShaderError, message);
        }
        SafeRelease(error);
        return Status::Ok();
    };

    auto make_compute_state = [&](const char* entry, ID3D12PipelineState** out) -> Status {
        ID3DBlob* shader = nullptr;
        const Status status = compile(entry, "cs_5_0", &shader);
        if (!status.ok()) {
            return status;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root_signature;
        desc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
        const HRESULT created = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(out));
        SafeRelease(shader);
        if (FAILED(created)) {
            return Status::Error(StatusCode::DeviceError, "CreateComputePipelineState failed");
        }
        return Status::Ok();
    };

    auto make_graphics_state = [&](ID3DBlob* vertex, ID3DBlob* pixel,
                                   ID3D12PipelineState** out) -> Status {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root_signature;
        desc.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
        desc.PS = {pixel->GetBufferPointer(), pixel->GetBufferSize()};
        for (D3D12_RENDER_TARGET_BLEND_DESC& target : desc.BlendState.RenderTarget) {
            target.BlendEnable = FALSE;
            target.LogicOpEnable = FALSE;
            target.SrcBlend = D3D12_BLEND_ONE;
            target.DestBlend = D3D12_BLEND_ZERO;
            target.BlendOp = D3D12_BLEND_OP_ADD;
            target.SrcBlendAlpha = D3D12_BLEND_ONE;
            target.DestBlendAlpha = D3D12_BLEND_ZERO;
            target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            target.LogicOp = D3D12_LOGIC_OP_NOOP;
            target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.DepthStencilState.DepthEnable = FALSE;
        desc.DepthStencilState.StencilEnable = FALSE;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        const HRESULT created = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(out));
        if (FAILED(created)) {
            return Status::Error(StatusCode::DeviceError, "CreateGraphicsPipelineState failed");
        }
        return Status::Ok();
    };

    if (graphics) {
        ID3DBlob* vertex = nullptr;
        ID3DBlob* internal_pixel = nullptr;
        ID3DBlob* upscale_pixel = nullptr;
        Status status = compile("VSFullscreen", "vs_5_0", &vertex);
        if (status.ok()) {
            status = compile("PSRenderInternal", "ps_5_0", &internal_pixel);
        }
        if (status.ok()) {
            status = compile("PSUpscale", "ps_5_0", &upscale_pixel);
        }
        if (status.ok()) {
            status = make_graphics_state(vertex, internal_pixel, &pso_render);
        }
        if (status.ok()) {
            status = make_graphics_state(vertex, upscale_pixel, &pso_upscale);
        }
        SafeRelease(vertex);
        SafeRelease(internal_pixel);
        SafeRelease(upscale_pixel);
        if (!status.ok()) {
            return status;
        }
    } else {
        Status status = make_compute_state("CSWritePattern", &pso_write);
        if (status.ok()) {
            status = make_compute_state("CSCollectWords", &pso_collect);
        }
        if (status.ok() && kind == GpuFrameKind::R3RowMajorTexture) {
            status = make_compute_state("CSSampleTexture", &pso_sample);
        }
        if (!status.ok()) {
            return status;
        }
        if (kind == GpuFrameKind::R3StagedTexture) {
            status = make_compute_state("CSSampleTexture", &pso_sample);
            if (!status.ok()) {
                return status;
            }
        }
    }

    // One CBV/SRV/UAV heap holds the two texture views the arms and the ladder
    // bind; one RTV heap holds the internal and the output target.
    D3D12_DESCRIPTOR_HEAP_DESC view_desc{};
    view_desc.NumDescriptors = 2;
    view_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    view_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = device->CreateDescriptorHeap(&view_desc, IID_PPV_ARGS(&view_heap));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateDescriptorHeap(SRV) failed");
    }
    view_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (graphics) {
        D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{};
        rtv_desc.NumDescriptors = 2;
        rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hr = device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtv_heap));
        if (FAILED(hr)) {
            return Status::Error(StatusCode::DeviceError, "CreateDescriptorHeap(RTV) failed");
        }
        rtv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    return Status::Ok();
}

namespace {

// The descriptor a heap holds at `index`, in the two spaces the command list
// needs it in.
D3D12_CPU_DESCRIPTOR_HANDLE CpuView(ID3D12DescriptorHeap* heap, UINT stride, UINT index) {
    D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(stride) * index;
    return handle;
}

D3D12_GPU_DESCRIPTOR_HANDLE GpuView(ID3D12DescriptorHeap* heap, UINT stride, UINT index) {
    D3D12_GPU_DESCRIPTOR_HANDLE handle = heap->GetGPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<UINT64>(stride) * index;
    return handle;
}

D3D12_CPU_DESCRIPTOR_HANDLE Rtv(ID3D12DescriptorHeap* heap, UINT stride, UINT index) {
    D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(stride) * index;
    return handle;
}

// The groups a dispatch of `threads` work items needs.
UINT GroupCount(uint32_t threads) {
    return (threads + kThreadsPerGroup - 1u) / kThreadsPerGroup;
}

}  // namespace

Status GpuBenchWorkload::Impl::CreateBufferResources() {
    Status status = Status::Ok();
    results_bytes = static_cast<uint64_t>(kCheckedWords) * 16ull;

    // The range's own resources.
    const bool opened_side = kind == GpuFrameKind::R1OpenedHeapRead ||
                             kind == GpuFrameKind::R2GpuWriteInPlace;
    const bool wants_uav = kind == GpuFrameKind::R2GpuWriteReadback ||
                           kind == GpuFrameKind::R2GpuWriteInPlace;
    const bool collects = kind == GpuFrameKind::R1StagedUploadCopy ||
                          kind == GpuFrameKind::R1OpenedHeapRead;
    read_in_place = false;

    const D3D12_RESOURCE_FLAGS range_flags =
        wants_uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    const D3D12_RESOURCE_STATES range_initial =
        wants_uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_DEST;

    D3D12_HEAP_PROPERTIES default_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    default_heap.CreationNodeMask = 1;
    default_heap.VisibleNodeMask = 1;
    D3D12_HEAP_PROPERTIES upload_props{default_heap};
    upload_props.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_HEAP_PROPERTIES readback_props{default_heap};
    readback_props.Type = D3D12_HEAP_TYPE_READBACK;

    // Rung 2 of `r1-rung2-vs-rung3`: the CPU fills an upload heap and the GPU
    // copies it into a default heap, which is exactly the copy the rung names.
    if (kind == GpuFrameKind::R1StagedUploadCopy) {
        const D3D12_RESOURCE_DESC staging_desc =
            RawBufferDesc(range_bytes, D3D12_RESOURCE_FLAG_NONE);
        HRESULT hr = device->CreateCommittedResource(
            &upload_props, D3D12_HEAP_FLAG_NONE, &staging_desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, IID_PPV_ARGS(&staging));
        if (FAILED(hr)) {
            return Status::Error(StatusCode::DeviceError,
                                 "CreateCommittedResource(staging) failed");
        }
        const D3D12_RESOURCE_DESC range_desc = RawBufferDesc(range_bytes, range_flags);
        hr = device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &range_desc,
                                            range_initial, nullptr, IID_PPV_ARGS(&range));
        if (FAILED(hr)) {
            return Status::Error(StatusCode::DeviceError, "CreateCommittedResource(range) failed");
        }
        range_state = range_initial;
        D3D12_RANGE read_range{0, 0};
        hr = staging->Map(0, &read_range, &staging_mapped);
        if (FAILED(hr) || staging_mapped == nullptr) {
            return Status::Error(StatusCode::DeviceError, "staging Map failed");
        }
    } else if (kind == GpuFrameKind::R2GpuWriteReadback) {
        // Rung 2 of `r2-rung3-faults`: the GPU writes a default heap and the
        // frame pays the copy back to a readback heap.
        const D3D12_RESOURCE_DESC range_desc = RawBufferDesc(range_bytes, range_flags);
        const HRESULT hr = device->CreateCommittedResource(
            &default_heap, D3D12_HEAP_FLAG_NONE, &range_desc, range_initial, nullptr,
            IID_PPV_ARGS(&range));
        if (FAILED(hr)) {
            return Status::Error(StatusCode::DeviceError, "CreateCommittedResource(range) failed");
        }
        range_state = range_initial;
    } else if (opened_side) {
        // Rung 3 of both buffer arms: the range is the harness's own watched
        // pages, and the heap is opened over them. The adapter may refuse the
        // heap, the cross-adapter flag, or both; each refusal is recorded and the
        // range falls back to a resource of the device's own, so the arm still
        // measures a GPU path rather than nothing.
        const uint64_t watched_bytes =
            (range_bytes + kXMemPageBytes - 1) / kXMemPageBytes * kXMemPageBytes;
        status = watch.Allocate(static_cast<size_t>(watched_bytes));
        if (status.ok()) {
            // The watch is proved on the CPU's own write before the heap covers
            // the region, so a frame that reports no dirty pages after the GPU
            // wrote them is a measurement and not a watch that never worked.
            static_cast<uint8_t*>(watch.base())[0] = 0x5A;
            std::vector<gpu::DirtyRange> probe;
            watch_verified =
                watch.TakeDirtyRanges(probe).ok() && !probe.empty();
            watch.TakeDirtyRanges(probe);
            status = heap.Open(static_cast<void*>(device), watch.base(), watched_bytes);
        }
        if (status.ok()) {
            const D3D12_RESOURCE_FLAGS cross_flags =
                range_flags | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            D3D12_RESOURCE_DESC placed_desc = RawBufferDesc(range_bytes, cross_flags);
            HRESULT placed_hr = device->CreatePlacedResource(
                static_cast<ID3D12Heap*>(heap.NativeHeap()), 0, &placed_desc, range_initial,
                nullptr, IID_PPV_ARGS(&range));
            if (FAILED(placed_hr)) {
                placed_desc = RawBufferDesc(range_bytes, range_flags);
                placed_hr = device->CreatePlacedResource(
                    static_cast<ID3D12Heap*>(heap.NativeHeap()), 0, &placed_desc, range_initial,
                    nullptr, IID_PPV_ARGS(&range));
                fallback += "the opened heap refused a cross-adapter placed buffer (hr=" +
                            std::to_string(static_cast<long>(placed_hr)) + "); ";
            }
            if (range != nullptr) {
                opened_heap = true;
                range_state = range_initial;
            } else {
                fallback += "the opened heap refused a placed buffer (hr=" +
                            std::to_string(static_cast<long>(placed_hr)) + "); ";
            }
        } else {
            fallback += "the opened heap was refused (" +
                        (heap.Detail().empty() ? status.message : heap.Detail()) + "); ";
        }
        heap.Reset();

        if (range != nullptr) {
            read_in_place = kind == GpuFrameKind::R2GpuWriteInPlace;
        } else if (kind == GpuFrameKind::R2GpuWriteInPlace) {
            // A GPU write needs a heap of the device's own, and the frame then
            // pays the copy back: the same work one heap short of the opened
            // range.
            const D3D12_RESOURCE_DESC fallback_desc = RawBufferDesc(range_bytes, range_flags);
            const HRESULT fallback_hr = device->CreateCommittedResource(
                &default_heap, D3D12_HEAP_FLAG_NONE, &fallback_desc, range_initial, nullptr,
                IID_PPV_ARGS(&range));
            if (FAILED(fallback_hr)) {
                return Status::Error(StatusCode::DeviceError,
                                     "CreateCommittedResource(range) failed");
            }
            range_state = range_initial;
            watch.Release();
            fallback += "the range is a default heap of the device's own and the frame copies "
                        "it back";
        } else {
            // The CPU-written pages survive as an upload heap: a resource the CPU
            // writes and the GPU reads, one heap short and not a copy.
            watch.Release();
            const D3D12_RESOURCE_DESC fallback_desc =
                RawBufferDesc(range_bytes, D3D12_RESOURCE_FLAG_NONE);
            const HRESULT fallback_hr = device->CreateCommittedResource(
                &upload_props, D3D12_HEAP_FLAG_NONE, &fallback_desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&range));
            if (FAILED(fallback_hr)) {
                return Status::Error(StatusCode::DeviceError,
                                     "CreateCommittedResource(range) failed");
            }
            range_state = D3D12_RESOURCE_STATE_GENERIC_READ;
            D3D12_RANGE read_range{0, 0};
            const HRESULT map_hr = range->Map(0, &read_range, &staging_mapped);
            if (FAILED(map_hr) || staging_mapped == nullptr) {
                return Status::Error(StatusCode::DeviceError, "range Map failed");
            }
            fallback += "the range is an upload heap of the device's own";
        }
    } else {
        return Status::Error(StatusCode::NotImplemented,
                             "This frame kind has no buffer resources to create");
    }

    // The small buffer the compute pass fills, and the readback the CPU checks
    // what the frame produced from.
    if (collects) {
        const D3D12_RESOURCE_DESC results_desc =
            RawBufferDesc(results_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const HRESULT hr = device->CreateCommittedResource(
            &default_heap, D3D12_HEAP_FLAG_NONE, &results_desc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&results));
        if (FAILED(hr)) {
            return Status::Error(StatusCode::DeviceError,
                                 "CreateCommittedResource(results) failed");
        }
        readback_bytes = results_bytes;
    } else if (kind == GpuFrameKind::R2GpuWriteReadback || !read_in_place) {
        readback_bytes = range_bytes;
    }

    if (readback_bytes > 0) {
        const D3D12_RESOURCE_DESC readback_desc =
            RawBufferDesc(readback_bytes, D3D12_RESOURCE_FLAG_NONE);
        const HRESULT hr = device->CreateCommittedResource(
            &readback_props, D3D12_HEAP_FLAG_NONE, &readback_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback));
        if (FAILED(hr)) {
            return Status::Error(StatusCode::DeviceError,
                                 "CreateCommittedResource(readback) failed");
        }
    }
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::CreateTextureResources() {
    Status status = Status::Ok();
    // A width that is a multiple of 64 pixels has a row pitch that is already a
    // multiple of 256 bytes, so the row-major layout and the copyable footprint
    // agree and the CPU writes the texture's bytes with no copy at all.
    const uint64_t texels = std::max<uint64_t>(range_bytes / 4ull, 64ull * 64ull);
    const uint64_t raw_side = static_cast<uint64_t>(std::sqrt(static_cast<double>(texels)));
    const uint64_t side = std::clamp<uint64_t>((raw_side / 64ull) * 64ull, 64ull, 8192ull);
    texture_width = static_cast<uint32_t>(side);
    texture_height = static_cast<uint32_t>(side);
    texture_pitch = AlignedRowPitch(texture_width);
    const uint64_t texture_bytes = static_cast<uint64_t>(texture_pitch) * texture_height;

    D3D12_HEAP_PROPERTIES default_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    default_heap.CreationNodeMask = 1;
    default_heap.VisibleNodeMask = 1;
    D3D12_HEAP_PROPERTIES upload_props{default_heap};
    upload_props.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_HEAP_PROPERTIES readback_props{default_heap};
    readback_props.Type = D3D12_HEAP_TYPE_READBACK;

    results_bytes = static_cast<uint64_t>(kCheckedWords) * 16ull;
    readback_bytes = results_bytes;
    const D3D12_RESOURCE_DESC results_desc =
        RawBufferDesc(results_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    HRESULT hr = device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &results_desc,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                IID_PPV_ARGS(&results));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateCommittedResource(results) failed");
    }
    const D3D12_RESOURCE_DESC readback_desc = RawBufferDesc(readback_bytes, D3D12_RESOURCE_FLAG_NONE);
    hr = device->CreateCommittedResource(&readback_props, D3D12_HEAP_FLAG_NONE, &readback_desc,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        IID_PPV_ARGS(&readback));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateCommittedResource(readback) failed");
    }

    if (kind == GpuFrameKind::R3StagedTexture) {
        // Rung 2: an upload heap the CPU fills and the GPU copies into a tiled
        // texture, which is the copy the rung names.
        const D3D12_RESOURCE_DESC staging_desc =
            RawBufferDesc(texture_bytes, D3D12_RESOURCE_FLAG_NONE);
        hr = device->CreateCommittedResource(&upload_props, D3D12_HEAP_FLAG_NONE, &staging_desc,
                                            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            IID_PPV_ARGS(&staging));
        if (FAILED(hr)) {
            return Status::Error(StatusCode::DeviceError, "CreateCommittedResource(staging) failed");
        }
        D3D12_RANGE read_range{0, 0};
        hr = staging->Map(0, &read_range, &staging_mapped);
        if (FAILED(hr) || staging_mapped == nullptr) {
            return Status::Error(StatusCode::DeviceError, "staging Map failed");
        }
        const D3D12_RESOURCE_DESC texture_desc =
            TextureDesc(texture_width, texture_height, D3D12_RESOURCE_FLAG_NONE,
                        D3D12_TEXTURE_LAYOUT_UNKNOWN);
        hr = device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &texture_desc,
                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&texture));
        if (FAILED(hr)) {
            return Status::Error(StatusCode::DeviceError,
                                 "CreateCommittedResource(texture) failed");
        }
        texture_state = D3D12_RESOURCE_STATE_COPY_DEST;
    } else {
        // Rung 3: a ROW_MAJOR texture placed on a heap opened over the harness's
        // own pages, so the CPU writes the texels the GPU samples and the frame
        // copies nothing. A refusal falls back to a committed ROW_MAJOR texture
        // and an upload heap, which is the same layout one copy short.
        const uint64_t watched_bytes = static_cast<uint64_t>(texture_pitch) * texture_height;
        status = watch.Allocate(static_cast<size_t>(watched_bytes));
        if (status.ok()) {
            // The watch is proved on the CPU's own write before the heap covers
            // the region, so a frame that reports no dirty pages after the GPU
            // wrote them is a measurement and not a watch that never worked.
            static_cast<uint8_t*>(watch.base())[0] = 0x5A;
            std::vector<gpu::DirtyRange> probe;
            watch_verified =
                watch.TakeDirtyRanges(probe).ok() && !probe.empty();
            watch.TakeDirtyRanges(probe);
            status = heap.Open(static_cast<void*>(device), watch.base(), watched_bytes);
        }
        if (status.ok()) {
            const D3D12_RESOURCE_DESC placed_desc =
                TextureDesc(texture_width, texture_height,
                            D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER,
                            D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
            const HRESULT placed_hr = device->CreatePlacedResource(
                static_cast<ID3D12Heap*>(heap.NativeHeap()), 0, &placed_desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture));
            if (SUCCEEDED(placed_hr) && texture != nullptr) {
                // The resource is on the heap opened over the harness's pages,
                // so the bytes the CPU writes are the bytes the GPU samples.
                opened_heap = true;
                texture_state = D3D12_RESOURCE_STATE_COPY_DEST;
            } else {
                fallback += "the opened heap refused a placed ROW_MAJOR texture (hr=" +
                            std::to_string(static_cast<long>(placed_hr)) + "); ";
            }
        } else {
            fallback += "the opened heap was refused (" +
                        (heap.Detail().empty() ? status.message : heap.Detail()) + "); ";
        }
        heap.Reset();

        if (texture == nullptr) {
            watch.Release();
            const D3D12_RESOURCE_DESC fallback_desc =
                TextureDesc(texture_width, texture_height, D3D12_RESOURCE_FLAG_NONE,
                            D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
            hr = device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE,
                                                &fallback_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                nullptr, IID_PPV_ARGS(&texture));
            if (FAILED(hr)) {
                return Status::Error(StatusCode::DeviceError,
                                     "CreateCommittedResource(texture) failed");
            }
            texture_state = D3D12_RESOURCE_STATE_COPY_DEST;
            const D3D12_RESOURCE_DESC staging_desc =
                RawBufferDesc(texture_bytes, D3D12_RESOURCE_FLAG_NONE);
            hr = device->CreateCommittedResource(&upload_props, D3D12_HEAP_FLAG_NONE,
                                                &staging_desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, IID_PPV_ARGS(&staging));
            if (FAILED(hr)) {
                return Status::Error(StatusCode::DeviceError,
                                     "CreateCommittedResource(staging) failed");
            }
            D3D12_RANGE read_range{0, 0};
            hr = staging->Map(0, &read_range, &staging_mapped);
            if (FAILED(hr) || staging_mapped == nullptr) {
                return Status::Error(StatusCode::DeviceError, "staging Map failed");
            }
            fallback += "the texture is a committed ROW_MAJOR resource fed by an upload heap";
        }
    }

    device->CreateShaderResourceView(texture, nullptr, CpuView(view_heap, view_stride, 0));
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::CreateLadderResources() {
    D3D12_HEAP_PROPERTIES default_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    default_heap.CreationNodeMask = 1;
    default_heap.VisibleNodeMask = 1;
    D3D12_HEAP_PROPERTIES readback_props{default_heap};
    readback_props.Type = D3D12_HEAP_TYPE_READBACK;

    D3D12_CLEAR_VALUE clear{};
    clear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    clear.Color[0] = 0.0f;
    clear.Color[1] = 0.0f;
    clear.Color[2] = 0.0f;
    clear.Color[3] = 1.0f;

    // The internal target is the rung's own resolution and a real
    // ID3D12Resource of that size. The output target is the one fixed resolution
    // every rung of the ladder is upscaled onto.
    const D3D12_RESOURCE_DESC internal_desc =
        TextureDesc(internal.width, internal.height, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                    D3D12_TEXTURE_LAYOUT_UNKNOWN);
    HRESULT hr = device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE,
                                                &internal_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                &clear, IID_PPV_ARGS(&internal_target));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError,
                             "CreateCommittedResource(internal target) failed");
    }
    internal_state = D3D12_RESOURCE_STATE_RENDER_TARGET;

    const D3D12_RESOURCE_DESC output_desc =
        TextureDesc(output.width, output.height, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                    D3D12_TEXTURE_LAYOUT_UNKNOWN);
    hr = device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &output_desc,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
                                        IID_PPV_ARGS(&output_target));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError,
                             "CreateCommittedResource(output target) failed");
    }
    output_state = D3D12_RESOURCE_STATE_RENDER_TARGET;

    device->CreateRenderTargetView(internal_target, nullptr, Rtv(rtv_heap, rtv_stride, 0));
    device->CreateRenderTargetView(output_target, nullptr, Rtv(rtv_heap, rtv_stride, 1));
    device->CreateShaderResourceView(internal_target, nullptr, CpuView(view_heap, view_stride, 1));

    // The output target's bytes, for the checksum that says which rung rendered.
    output_readback_bytes = static_cast<uint64_t>(AlignedRowPitch(output.width)) * output.height;
    readback_bytes = output_readback_bytes;
    const D3D12_RESOURCE_DESC readback_desc =
        RawBufferDesc(output_readback_bytes, D3D12_RESOURCE_FLAG_NONE);
    hr = device->CreateCommittedResource(&readback_props, D3D12_HEAP_FLAG_NONE, &readback_desc,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        IID_PPV_ARGS(&readback));
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CreateCommittedResource(readback) failed");
    }
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::CreateSwapChain() {
    if (!want_present) {
        return Status::Ok();
    }
    // A window is what a swap chain presents to. It is never shown: the present
    // is the pacing, not a picture on a screen.
    const HINSTANCE instance = GetModuleHandleA(nullptr);
    if (!AcquireBenchWindowClass(instance)) {
        fallback += "no window class could be registered for a swap chain; ";
        return Status::Ok();
    }
    window_class_acquired = true;

    window = CreateWindowExA(0, kBenchWindowClass, "blackwall bench", WS_POPUP, 0, 0,
                             static_cast<int>(output.width), static_cast<int>(output.height),
                             nullptr, nullptr, instance, nullptr);
    if (window == nullptr) {
        fallback += "no window could be created for a swap chain; ";
        return Status::Ok();
    }
    ShowWindow(window, SW_SHOWNOACTIVATE);

    IDXGIFactory2* factory2 = nullptr;
    if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&factory2))) || factory2 == nullptr) {
        fallback += "the DXGI factory has no swap chain support; ";
        return Status::Ok();
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = output.width;
    desc.Height = output.height;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    // The waitable object is what tells a frame that the session handed a back
    // buffer back, so no frame writes a buffer that is still being presented.
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    IDXGISwapChain1* chain = nullptr;
    const HRESULT hr =
        factory2->CreateSwapChainForHwnd(queue, window, &desc, nullptr, nullptr, &chain);
    factory2->Release();
    if (FAILED(hr) || chain == nullptr) {
        fallback += "the session refused a swap chain (hr=" +
                    std::to_string(static_cast<long>(hr)) + "); ";
        return Status::Ok();
    }

    // The index of the buffer a frame presents, and the waitable object, both
    // belong to the later interfaces; a chain without them would have to guess
    // which buffer is free, so it is not taken at all.
    IDXGISwapChain3* chain3 = nullptr;
    if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&chain3))) || chain3 == nullptr) {
        chain->Release();
        fallback += "the swap chain has no IDXGISwapChain3; ";
        return Status::Ok();
    }
    chain->Release();
    swap_chain = chain3;

    // One frame of latency: the handle signals once the frame presented before
    // this one has been handed back, which is the first moment its buffer may be
    // written again.
    const HRESULT latency_hr = swap_chain->SetMaximumFrameLatency(1);
    present_waitable = swap_chain->GetFrameLatencyWaitableObject();
    if (FAILED(latency_hr) || present_waitable == nullptr) {
        fallback += "the swap chain has no frame latency waitable object (hr=" +
                    std::to_string(static_cast<long>(latency_hr)) + "); ";
        DropSwapChain();
        return Status::Ok();
    }

    DXGI_SWAP_CHAIN_DESC1 created{};
    if (FAILED(swap_chain->GetDesc1(&created)) || created.BufferCount == 0) {
        fallback += "the swap chain's own description could not be read; ";
        DropSwapChain();
        return Status::Ok();
    }

    // Every buffer the chain holds, not just the first one: which one a frame
    // presents is GetCurrentBackBufferIndex()'s to say, and that index walks the
    // whole set.
    D3D12_RESOURCE_DESC output_desc{};
    if (output_target == nullptr) {
        fallback += "the output target has no description to blit from; ";
        DropSwapChain();
        return Status::Ok();
    }
    output_desc = output_target->GetDesc();
    swap_buffers.reserve(created.BufferCount);
    swap_buffer_states.reserve(created.BufferCount);
    for (UINT index = 0; index < created.BufferCount; ++index) {
        ID3D12Resource* buffer = nullptr;
        if (FAILED(swap_chain->GetBuffer(index, IID_PPV_ARGS(&buffer))) || buffer == nullptr) {
            fallback += "the swap chain's back buffer " + std::to_string(index) +
                        " could not be reached; ";
            DropSwapChain();
            return Status::Ok();
        }
        const D3D12_RESOURCE_DESC buffer_desc = buffer->GetDesc();
        if (!SameCopyShape(buffer_desc, output_desc)) {
            // A buffer the output target's bytes cannot be copied into is a chain
            // this run cannot blit onto. The frames present through their queue
            // submits instead, and the reason is recorded rather than passed
            // over.
            SafeRelease(buffer);
            fallback += "the swap chain's back buffer does not match the output target; ";
            DropSwapChain();
            return Status::Ok();
        }
        swap_buffers.push_back(buffer);
        swap_buffer_states.push_back(D3D12_RESOURCE_STATE_PRESENT);
    }
    present_path = "swapchain";
    return Status::Ok();
}

void GpuBenchWorkload::Impl::DrainPresent() {
    if (!presented_since_drain || queue == nullptr || fence == nullptr || fence_event == nullptr) {
        return;
    }
    presented_since_drain = false;
    // A removed device neither signals nor completes, and waiting on it would
    // cost the whole timeout for nothing.
    if (device != nullptr && device->GetDeviceRemovedReason() != S_OK) {
        return;
    }
    // A frame's fence retires the copy onto its back buffer, but the flip that
    // presented it is queued after that fence was signalled. A signal of its
    // own, submitted after the last present, retires once the GPU has finished
    // the flip, so waiting on it is what makes the release below safe.
    const uint64_t target = ++fence_value;
    if (FAILED(queue->Signal(fence, target))) {
        return;
    }
    if (fence->GetCompletedValue() < target) {
        if (FAILED(fence->SetEventOnCompletion(target, fence_event))) {
            return;
        }
        if (WaitForSingleObject(fence_event, kPresentWaitMs) != WAIT_OBJECT_0) {
            return;
        }
    }
    // And the presenter's own hand-back, which is what frees the buffers.
    if (present_waitable != nullptr) {
        WaitForSingleObject(present_waitable, kPresentWaitMs);
    }
}

void GpuBenchWorkload::Impl::DropSwapChain() {
    // The last frame of a run left a flip in flight, and releasing the chain, the
    // queue or the device under it is what the debug layer reports as a resource
    // still in use by the GPU.
    DrainPresent();
    // The buffers first: each one holds a reference of its own, and the rotation
    // they belong to is forgotten with them.
    for (ID3D12Resource*& buffer : swap_buffers) {
        SafeRelease(buffer);
    }
    swap_buffers.clear();
    swap_buffer_states.clear();
    present_frame = false;
    // The waitable object is the chain's to close, so it is dropped with it.
    present_waitable = nullptr;
    SafeRelease(swap_chain);
}

GpuDeviceDiagnostics GpuBenchWorkload::Impl::ReadDiagnostics() {
    GpuDeviceDiagnostics report{};
    report.swap_buffers = static_cast<uint32_t>(swap_buffers.size());
    if (device == nullptr) {
        return report;
    }
    report.device_removed_reason = static_cast<long>(device->GetDeviceRemovedReason());
    ID3D12InfoQueue* info = nullptr;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&info))) && info != nullptr) {
        report.debug_layer = true;
        const UINT64 stored = info->GetNumStoredMessages();
        for (UINT64 index = 0; index < stored; ++index) {
            SIZE_T length = 0;
            if (FAILED(info->GetMessage(index, nullptr, &length)) || length == 0) {
                continue;
            }
            // A message is the struct followed by its own text, so the buffer is
            // the size the queue asked for and the struct says where the text
            // starts.
            std::vector<uint8_t> bytes(static_cast<size_t>(length));
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (FAILED(info->GetMessage(index, message, &length))) {
                continue;
            }
            if (message->Severity != D3D12_MESSAGE_SEVERITY_CORRUPTION &&
                message->Severity != D3D12_MESSAGE_SEVERITY_ERROR) {
                continue;
            }
            if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                ++debug_corruptions;
            } else {
                ++debug_errors;
            }
            if (report.messages.size() < kReportedDebugMessages && message->pDescription != nullptr) {
                report.messages.emplace_back(message->pDescription);
            }
        }
        if (stored > 0) {
            info->ClearStoredMessages();
        }
        info->Release();
    }
    report.debug_errors = debug_errors;
    report.debug_corruptions = debug_corruptions;
    return report;
}

Status GpuBenchWorkload::Impl::Initialize(GpuFrameKind frame_kind, uint64_t bytes,
                                         const Resolution& internal_res,
                                         const Resolution& output_res, bool present,
                                         bool software_first) {
    Shutdown();
    kind = frame_kind;
    prefer_warp = software_first;
    range_bytes = bytes;
    internal = internal_res;
    output = output_res;
    want_present = present;
    path = GpuFrameKindName(frame_kind);
    fallback.clear();
    present_path = "queue-submit";
    executed_frames = 0;
    fence_value = 0;
    readback_bytes = 0;
    results_bytes = 0;
    opened_heap = false;
    read_in_place = false;
    present_frame = false;
    presented_since_drain = false;
    debug_errors = 0;
    debug_corruptions = 0;

    if (frame_kind == GpuFrameKind::None) {
        return Status::Error(StatusCode::InvalidArgument, "A frame needs a kind of GPU work");
    }
    if (frame_kind == GpuFrameKind::RenderInternalUpscale) {
        if (internal.width == 0 || internal.height == 0 || output.width == 0 ||
            output.height == 0) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "A ladder rung needs both of its resolutions");
        }
        if (internal.width > 16384 || internal.height > 16384 || output.width > 16384 ||
            output.height > 16384) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "A ladder rung's resolution is past the harness's ceiling");
        }
    } else if (range_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A frame's range cannot be empty");
    }

    Status status = CreateDevice();
    if (!status.ok()) {
        return status;
    }
    status = CreateStates();
    if (!status.ok()) {
        Shutdown();
        return status;
    }

    switch (kind) {
        case GpuFrameKind::RenderInternalUpscale:
            status = CreateLadderResources();
            if (status.ok()) {
                status = CreateSwapChain();
            }
            break;
        case GpuFrameKind::R3StagedTexture:
        case GpuFrameKind::R3RowMajorTexture:
            status = CreateTextureResources();
            break;
        default:
            status = CreateBufferResources();
            break;
    }
    if (!status.ok()) {
        Shutdown();
        return status;
    }
    if (adapter_description.empty()) {
        adapter_description = "unknown adapter";
    }
    return Status::Ok();
}


Status GpuBenchWorkload::Impl::ResetList() {
    HRESULT hr = allocator->Reset();
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CommandAllocator::Reset failed");
    }
    hr = list->Reset(allocator, nullptr);
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "CommandList::Reset failed");
    }
    ID3D12DescriptorHeap* heaps[] = {view_heap};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root_signature);
    list->SetGraphicsRootSignature(root_signature);
    // The texture passes read their view through the table; the buffer passes
    // read theirs through a root descriptor. Setting the table for every frame
    // keeps one code path through both.
    list->SetComputeRootDescriptorTable(1, GpuView(view_heap, view_stride, 0));
    list->SetGraphicsRootDescriptorTable(1, GpuView(view_heap, view_stride, 0));
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::SubmitAndWait(uint64_t& fence_reached) {
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    const uint64_t target = ++fence_value;
    HRESULT hr = queue->Signal(fence, target);
    if (FAILED(hr)) {
        return Status::Error(StatusCode::DeviceError, "ID3D12CommandQueue::Signal failed");
    }
    if (fence->GetCompletedValue() < target) {
        hr = fence->SetEventOnCompletion(target, fence_event);
        if (FAILED(hr)) {
            return Status::Error(StatusCode::DeviceError, "SetEventOnCompletion failed");
        }
        if (WaitForSingleObject(fence_event, 30000) != WAIT_OBJECT_0) {
            return Status::Error(StatusCode::DeviceError,
                                 "The frame's fence value was not reached in 30 s");
        }
    }
    fence_reached = target;
    return Status::Ok();
}

void GpuBenchWorkload::Impl::Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES& tracked,
                                        D3D12_RESOURCE_STATES after) {
    if (resource == nullptr || tracked == after) {
        return;
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = tracked;
    barrier.Transition.StateAfter = after;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &barrier);
    tracked = after;
}

void GpuBenchWorkload::Impl::SetComputeConstants(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
    const uint32_t values[4] = {x, y, z, w};
    list->SetComputeRoot32BitConstants(0, 4, values, 0);
}

Status GpuBenchWorkload::Impl::ExecuteFrame(uint64_t frame_index, GpuFrameResult& out) {
    out = GpuFrameResult{};
    if (device == nullptr || list == nullptr) {
        return Status::Error(StatusCode::DeviceError,
                             "The GPU workload has no device to submit on");
    }

    // The frame before this one presented, and the flip model hands that buffer
    // back only once its present has completed. Waiting here, before anything is
    // recorded, is what keeps this frame from writing a buffer the session is
    // still presenting: that write is what removes the device.
    if (swap_chain != nullptr && present_waitable != nullptr && executed_frames > 0 &&
        WaitForSingleObject(present_waitable, kPresentWaitMs) != WAIT_OBJECT_0) {
        fallback += "the swap chain did not hand a back buffer back; ";
        present_path = "queue-submit";
        DropSwapChain();
    }

    // The pattern a frame writes is a function of how many frames this machine
    // has run, not of the caller's index, so the first frame of two sides of one
    // arm produces the same bytes and their checksums are comparable.
    const uint32_t seed = static_cast<uint32_t>(executed_frames * 2654435761ull);
    (void)frame_index;

    Status status = ResetList();
    if (!status.ok()) {
        return status;
    }
    switch (kind) {
        case GpuFrameKind::R1StagedUploadCopy:
            status = RunR1Staged(seed, out);
            break;
        case GpuFrameKind::R1OpenedHeapRead:
            status = RunR1Opened(seed, out);
            break;
        case GpuFrameKind::R2GpuWriteReadback:
            status = RunR2Readback(seed, out);
            break;
        case GpuFrameKind::R2GpuWriteInPlace:
            status = RunR2InPlace(seed, out);
            break;
        case GpuFrameKind::R3StagedTexture:
        case GpuFrameKind::R3RowMajorTexture:
            status = RunR3Texture(seed, out);
            break;
        case GpuFrameKind::RenderInternalUpscale:
            status = RunLadder(seed, out);
            break;
        case GpuFrameKind::None:
        default:
            status = Status::Error(StatusCode::InvalidArgument, "The frame has no GPU work");
            break;
    }
    const HRESULT closed = list->Close();
    if (!status.ok()) {
        return status;
    }
    if (FAILED(closed)) {
        return Status::Error(StatusCode::DeviceError, "CommandList::Close failed");
    }

    const uint64_t submit_ns = NowNs();
    uint64_t reached = 0;
    status = SubmitAndWait(reached);
    if (!status.ok()) {
        return status;
    }
    out.gpu_ms = static_cast<double>(NowNs() - submit_ns) / 1'000'000.0;
    out.fence_value = reached;
    out.executed = true;

    // The CPU reads what the GPU produced and compares it with what it expects.
    // A mismatch is a result and not a broken frame, so the verification status
    // is reported in `verified` and the frame still counts as executed.
    Status verified = Status::Ok();
    switch (kind) {
        case GpuFrameKind::R1StagedUploadCopy:
            verified = VerifySampleBuffer(seed, out);
            break;
        case GpuFrameKind::R1OpenedHeapRead:
            verified = VerifySampleBuffer(seed, out);
            break;
        case GpuFrameKind::R2GpuWriteReadback:
            verified = VerifyPatternBuffer(seed, out);
            break;
        case GpuFrameKind::R2GpuWriteInPlace:
            verified = VerifyRegionInPlace(seed, out);
            break;
        case GpuFrameKind::R3StagedTexture:
        case GpuFrameKind::R3RowMajorTexture:
            verified = VerifyTexels(seed, out);
            break;
        case GpuFrameKind::RenderInternalUpscale:
            verified = VerifyOutput(out);
            break;
        case GpuFrameKind::None:
        default:
            break;
    }
    out.verified = verified.ok();
    // A readback that disagrees with what the path should have written is not a
    // fallback: the path ran and produced the wrong bytes. It is recorded apart
    // from `fallback`, because that string is the adapter's refusal to take the
    // preferred path and the two failures have different fixes.
    if (!verified.ok() && verification.empty()) {
        verification = verified.message;
    }
    ++executed_frames;
    return Status::Ok();
}
Status GpuBenchWorkload::Impl::RunR1Staged(uint32_t seed, GpuFrameResult& out) {
    const uint64_t words = range_bytes / 16ull;
    auto* staged = static_cast<uint8_t*>(staging_mapped);
    if (staged == nullptr) {
        return Status::Error(StatusCode::DeviceError, "The upload heap is not mapped");
    }

    // The CPU fills the upload heap. That write is what a staged upload costs and
    // is the half of the rung 2 path the opened heap does not have.
    uint32_t record[4];
    for (uint64_t word = 0; word < words; ++word) {
        ExpectPattern(static_cast<uint32_t>(word), seed, record);
        std::memcpy(staged + word * 16ull, record, sizeof(record));
    }

    Transition(range, range_state, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(range, 0, staging, 0, range_bytes);
    Transition(range, range_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    // The compute pass reads the default heap back and writes one word per
    // sampled position, which is how the CPU learns what the GPU saw.
    list->SetPipelineState(pso_collect);
    SetComputeConstants(kCheckedWords, static_cast<uint32_t>(words), kWordStride, seed);
    list->SetComputeRootShaderResourceView(2, range->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(3, results->GetGPUVirtualAddress());
    list->Dispatch(GroupCount(kCheckedWords), 1, 1);

    Transition(results, results_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback, 0, results, 0, results_bytes);
    Transition(results, results_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    out.draws = 1;
    out.bytes_copied = range_bytes + results_bytes;
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::RunR1Opened(uint32_t seed, GpuFrameResult& out) {
    const uint64_t words = range_bytes / 16ull;
    uint8_t* pages = opened_heap ? static_cast<uint8_t*>(watch.base())
                                 : static_cast<uint8_t*>(staging_mapped);
    if (pages == nullptr) {
        return Status::Error(StatusCode::DeviceError, "The range has no CPU-writable pages");
    }

    // The CPU writes the pages the GPU is about to read. Nothing copies them.
    uint32_t record[4];
    for (uint64_t word = 0; word < words; ++word) {
        ExpectPattern(static_cast<uint32_t>(word), seed, record);
        std::memcpy(pages + word * 16ull, record, sizeof(record));
    }

    // The watch is cleared after the CPU's own writes, so the pages it reports
    // during the frame are the ones the GPU touched.
    if (opened_heap) {
        std::vector<gpu::DirtyRange> discarded;
        watch.TakeDirtyRanges(discarded);
        Transition(range, range_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    list->SetPipelineState(pso_collect);
    SetComputeConstants(kCheckedWords, static_cast<uint32_t>(words), kWordStride, seed);
    list->SetComputeRootShaderResourceView(2, range->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(3, results->GetGPUVirtualAddress());
    list->Dispatch(GroupCount(kCheckedWords), 1, 1);

    Transition(results, results_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback, 0, results, 0, results_bytes);
    Transition(results, results_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    out.draws = 1;
    out.bytes_copied = results_bytes;
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::RunR2Readback(uint32_t seed, GpuFrameResult& out) {
    const uint64_t words = range_bytes / 16ull;

    // The GPU writes the whole range itself.
    Transition(range, range_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetPipelineState(pso_write);
    SetComputeConstants(static_cast<uint32_t>(words), 0, 0, seed);
    list->SetComputeRootUnorderedAccessView(3, range->GetGPUVirtualAddress());
    list->Dispatch(GroupCount(static_cast<uint32_t>(words)), 1, 1);

    // And the frame pays the copy back that rung 2 owes: the CPU cannot read a
    // default heap in place, so the range goes through a readback heap.
    Transition(range, range_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback, 0, range, 0, range_bytes);
    Transition(range, range_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    out.draws = 1;
    out.bytes_copied = range_bytes;
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::RunR2InPlace(uint32_t seed, GpuFrameResult& out) {
    const uint64_t words = range_bytes / 16ull;

    if (read_in_place) {
        // Anything the pages held before the frame is not the frame's cost.
        std::vector<gpu::DirtyRange> discarded;
        watch.TakeDirtyRanges(discarded);
    }

    Transition(range, range_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetPipelineState(pso_write);
    SetComputeConstants(static_cast<uint32_t>(words), 0, 0, seed);
    list->SetComputeRootUnorderedAccessView(3, range->GetGPUVirtualAddress());
    list->Dispatch(GroupCount(static_cast<uint32_t>(words)), 1, 1);

    if (!read_in_place) {
        // The opened heap was refused, so the GPU wrote a heap of the device's
        // own and the frame pays the copy this rung was meant to avoid.
        Transition(range, range_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback, 0, range, 0, range_bytes);
        Transition(range, range_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        out.bytes_copied = range_bytes;
    }

    out.draws = 1;
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::RunR3Texture(uint32_t seed, GpuFrameResult& out) {
    const uint64_t texture_bytes = static_cast<uint64_t>(texture_pitch) * texture_height;
    uint8_t* pixels = opened_heap ? static_cast<uint8_t*>(watch.base())
                                  : static_cast<uint8_t*>(staging_mapped);
    if (pixels == nullptr) {
        return Status::Error(StatusCode::DeviceError, "The texture has no CPU-writable bytes");
    }

    // The surface is generated once: the arm measures sampling it for the run's
    // length, not rebuilding it. The bytes are the same on both sides, which is
    // why the two readbacks are comparable.
    if (executed_frames == 0) {
        for (uint32_t y = 0; y < texture_height; ++y) {
            uint8_t* row = pixels + static_cast<uint64_t>(y) * texture_pitch;
            for (uint32_t x = 0; x < texture_width; ++x) {
                uint8_t texel[4];
                TexelBytes(x, y, texel);
                std::memcpy(row + static_cast<uint64_t>(x) * 4ull, texel, sizeof(texel));
            }
        }
    }

    if (!opened_heap) {
        // Rung 2: the upload heap is copied into the tiled texture, which is the
        // copy the rung names.
        Transition(texture, texture_state, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = staging;
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint.Offset = 0;
        source.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        source.PlacedFootprint.Footprint.Width = texture_width;
        source.PlacedFootprint.Footprint.Height = texture_height;
        source.PlacedFootprint.Footprint.Depth = 1;
        source.PlacedFootprint.Footprint.RowPitch = texture_pitch;
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = texture;
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = 0;
        list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        out.bytes_copied += texture_bytes;
    }

    Transition(texture, texture_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    list->SetPipelineState(pso_sample);
    SetComputeConstants(kCheckedWords, texture_width, texture_height, seed);
    list->SetComputeRootDescriptorTable(1, GpuView(view_heap, view_stride, 0));
    list->SetComputeRootUnorderedAccessView(3, results->GetGPUVirtualAddress());
    list->Dispatch(GroupCount(kCheckedWords), 1, 1);

    Transition(results, results_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback, 0, results, 0, results_bytes);
    Transition(results, results_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    out.draws = 1;
    out.bytes_copied += results_bytes;
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::RunLadder(uint32_t seed, GpuFrameResult& out) {
    // The internal pass renders at the rung's own resolution into the rung's own
    // target. One draw covers it.
    Transition(internal_target, internal_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE internal_rtv = Rtv(rtv_heap, rtv_stride, 0);
    list->OMSetRenderTargets(1, &internal_rtv, FALSE, nullptr);
    D3D12_VIEWPORT internal_viewport{0.0f, 0.0f, static_cast<float>(internal.width),
                                    static_cast<float>(internal.height), 0.0f, 1.0f};
    D3D12_RECT internal_scissor{0, 0, static_cast<LONG>(internal.width),
                                static_cast<LONG>(internal.height)};
    list->RSSetViewports(1, &internal_viewport);
    list->RSSetScissorRects(1, &internal_scissor);
    list->SetPipelineState(pso_render);
    const uint32_t internal_constants[4] = {internal.width, internal.height, 0, seed};
    list->SetGraphicsRoot32BitConstants(0, 4, internal_constants, 0);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    out.draws = 1;
    out.pixels_rendered = static_cast<uint64_t>(internal.width) * internal.height;

    // The upscale pass blits the internal target onto the one fixed output
    // target. One bilinear sample per output pixel is what the pass costs.
    Transition(internal_target, internal_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(output_target, output_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE output_rtv = Rtv(rtv_heap, rtv_stride, 1);
    list->OMSetRenderTargets(1, &output_rtv, FALSE, nullptr);
    D3D12_VIEWPORT output_viewport{0.0f, 0.0f, static_cast<float>(output.width),
                                   static_cast<float>(output.height), 0.0f, 1.0f};
    D3D12_RECT output_scissor{0, 0, static_cast<LONG>(output.width),
                              static_cast<LONG>(output.height)};
    list->RSSetViewports(1, &output_viewport);
    list->RSSetScissorRects(1, &output_scissor);
    list->SetPipelineState(pso_upscale);
    list->SetGraphicsRootDescriptorTable(1, GpuView(view_heap, view_stride, 1));
    const uint32_t output_constants[4] = {output.width, output.height, 0, seed};
    list->SetGraphicsRoot32BitConstants(0, 4, output_constants, 0);
    list->DrawInstanced(3, 1, 0, 0);
    ++out.draws;
    out.pixels_upscaled = static_cast<uint64_t>(output.width) * output.height;

    // The output target's bytes go to the CPU, which is how a rung's readback
    // says which resolution produced the picture.
    Transition(output_target, output_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = output_target;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = readback;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint.Offset = 0;
    destination.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    destination.PlacedFootprint.Footprint.Width = output.width;
    destination.PlacedFootprint.Footprint.Height = output.height;
    destination.PlacedFootprint.Footprint.Depth = 1;
    destination.PlacedFootprint.Footprint.RowPitch = AlignedRowPitch(output.width);
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    out.bytes_copied = readback_bytes;

    // The present: the output target is blitted onto the back buffer the chain
    // hands this frame, which the frame loop then presents once the frame's
    // fence retires.
    if (swap_chain != nullptr) {
        const UINT index = swap_chain->GetCurrentBackBufferIndex();
        if (index < swap_buffers.size()) {
            // The copy reads the output target and writes the back buffer, so the
            // target is a copy source here and the buffer a copy destination.
            Transition(output_target, output_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Transition(swap_buffers[index], swap_buffer_states[index],
                       D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyResource(swap_buffers[index], output_target);
            Transition(swap_buffers[index], swap_buffer_states[index],
                       D3D12_RESOURCE_STATE_PRESENT);
            present_frame = true;
            out.bytes_copied += readback_bytes;
        }
    }
    return Status::Ok();
}
Status GpuBenchWorkload::Impl::VerifySampleBuffer(uint32_t seed, GpuFrameResult& out) {
    const uint64_t words = range_bytes / 16ull;
    void* mapped = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(results_bytes)};
    const HRESULT hr = readback->Map(0, &read_range, &mapped);
    if (FAILED(hr) || mapped == nullptr) {
        return Status::Error(StatusCode::DeviceError, "Readback Map failed");
    }

    const auto* records = static_cast<const uint8_t*>(mapped);
    uint64_t hash = kFnvOffsetBasis;
    bool matches = true;
    uint32_t expected[4];
    for (uint32_t index = 0; index < kCheckedWords; ++index) {
        const uint32_t word = SampleWord(index, static_cast<uint32_t>(words));
        ExpectPattern(word, seed, expected);
        const uint8_t* actual = records + static_cast<uint64_t>(index) * 16ull;
        if (std::memcmp(expected, actual, sizeof(expected)) != 0) {
            matches = false;
        }
        hash = HashBytes(hash, actual, sizeof(expected));
    }

    const D3D12_RANGE empty_range{0, 0};
    readback->Unmap(0, &empty_range);

    out.readback_bytes = results_bytes;
    out.checksum = hash;
    out.watched_pages = watch.allocated() ? static_cast<uint64_t>(watch.size()) / 4096ull : 0;
    out.watch_verified = watch_verified;
    if (opened_heap && watch.allocated()) {
        std::vector<gpu::DirtyRange> dirty;
        if (watch.TakeDirtyRanges(dirty).ok()) {
            uint64_t pages = 0;
            for (const gpu::DirtyRange& dirty_range : dirty) {
                pages += (dirty_range.size + 4095ull) / 4096ull;
            }
            out.dirty_pages = pages;
        }
    }
    if (!matches) {
        return Status::Error(StatusCode::DeviceError,
                             "The GPU read the range as bytes the CPU did not write");
    }
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::VerifyPatternBuffer(uint32_t seed, GpuFrameResult& out) {
    const uint64_t words = range_bytes / 16ull;
    void* mapped = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(readback_bytes)};
    const HRESULT hr = readback->Map(0, &read_range, &mapped);
    if (FAILED(hr) || mapped == nullptr) {
        return Status::Error(StatusCode::DeviceError, "Readback Map failed");
    }

    const auto* records = static_cast<const uint8_t*>(mapped);
    uint64_t hash = kFnvOffsetBasis;
    bool matches = true;
    uint32_t expected[4];
    for (uint32_t index = 0; index < kCheckedWords; ++index) {
        const uint32_t word = SampleWord(index, static_cast<uint32_t>(words));
        ExpectPattern(word, seed, expected);
        const uint8_t* actual = records + static_cast<uint64_t>(word) * 16ull;
        if (std::memcmp(expected, actual, sizeof(expected)) != 0) {
            matches = false;
        }
        hash = HashBytes(hash, actual, sizeof(expected));
    }

    const D3D12_RANGE empty_range{0, 0};
    readback->Unmap(0, &empty_range);

    out.readback_bytes = readback_bytes;
    out.checksum = hash;
    if (!matches) {
        return Status::Error(StatusCode::DeviceError,
                             "The GPU wrote bytes the CPU did not expect from this frame");
    }
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::VerifyRegionInPlace(uint32_t seed, GpuFrameResult& out) {
    const uint64_t words = range_bytes / 16ull;
    const uint8_t* bytes = nullptr;
    if (read_in_place) {
        bytes = static_cast<const uint8_t*>(watch.base());
        if (bytes == nullptr) {
            return Status::Error(StatusCode::DeviceError, "The opened range is not mapped");
        }
    } else {
        void* mapped = nullptr;
        const D3D12_RANGE read_range{0, static_cast<SIZE_T>(readback_bytes)};
        const HRESULT hr = readback->Map(0, &read_range, &mapped);
        if (FAILED(hr) || mapped == nullptr) {
            return Status::Error(StatusCode::DeviceError, "Readback Map failed");
        }
        bytes = static_cast<const uint8_t*>(mapped);
    }

    uint64_t hash = kFnvOffsetBasis;
    bool matches = true;
    uint32_t expected[4];
    for (uint32_t index = 0; index < kCheckedWords; ++index) {
        const uint32_t word = SampleWord(index, static_cast<uint32_t>(words));
        ExpectPattern(word, seed, expected);
        const uint8_t* actual = bytes + static_cast<uint64_t>(word) * 16ull;
        if (std::memcmp(expected, actual, sizeof(expected)) != 0) {
            matches = false;
        }
        hash = HashBytes(hash, actual, sizeof(expected));
    }

    if (!read_in_place) {
        const D3D12_RANGE empty_range{0, 0};
        readback->Unmap(0, &empty_range);
        out.readback_bytes = readback_bytes;
    }

    out.checksum = hash;
    out.watched_pages = watch.allocated() ? static_cast<uint64_t>(watch.size()) / 4096ull : 0;
    out.watch_verified = watch_verified;
    if (read_in_place && watch.allocated()) {
        // The pages the GPU wrote are the pages the watch reports, because the
        // CPU wrote none of them during this frame.
        std::vector<gpu::DirtyRange> dirty;
        if (watch.TakeDirtyRanges(dirty).ok()) {
            uint64_t pages = 0;
            for (const gpu::DirtyRange& dirty_range : dirty) {
                pages += (dirty_range.size + 4095ull) / 4096ull;
            }
            out.dirty_pages = pages;
        }
    }
    if (!matches) {
        return Status::Error(StatusCode::DeviceError,
                             "The pages the GPU wrote do not hold the bytes it should have");
    }
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::VerifyTexels(uint32_t seed, GpuFrameResult& out) {
    (void)seed;
    void* mapped = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(results_bytes)};
    const HRESULT hr = readback->Map(0, &read_range, &mapped);
    if (FAILED(hr) || mapped == nullptr) {
        return Status::Error(StatusCode::DeviceError, "Readback Map failed");
    }

    const auto* packed = static_cast<const uint8_t*>(mapped);
    uint64_t hash = kFnvOffsetBasis;
    bool matches = true;
    for (uint32_t index = 0; index < kCheckedWords; ++index) {
        uint32_t x = 0;
        uint32_t y = 0;
        SampleTexel(index, texture_width, texture_height, x, y);
        uint8_t texel[4];
        TexelBytes(x, y, texel);
        const uint32_t expected = PackTexel(texel);
        const uint8_t* actual = packed + static_cast<uint64_t>(index) * 4ull;
        uint32_t read_value = 0;
        std::memcpy(&read_value, actual, sizeof(read_value));
        if (read_value != expected) {
            matches = false;
        }
        hash = HashBytes(hash, actual, sizeof(read_value));
    }

    const D3D12_RANGE empty_range{0, 0};
    readback->Unmap(0, &empty_range);

    out.readback_bytes = results_bytes;
    out.checksum = hash;
    out.watched_pages = watch.allocated() ? static_cast<uint64_t>(watch.size()) / 4096ull : 0;
    out.watch_verified = watch_verified;
    if (opened_heap && watch.allocated()) {
        std::vector<gpu::DirtyRange> dirty;
        if (watch.TakeDirtyRanges(dirty).ok()) {
            uint64_t pages = 0;
            for (const gpu::DirtyRange& dirty_range : dirty) {
                pages += (dirty_range.size + 4095ull) / 4096ull;
            }
            out.dirty_pages = pages;
        }
    }
    if (!matches) {
        return Status::Error(StatusCode::DeviceError,
                             "The texture samples are not the texels the CPU generated");
    }
    return Status::Ok();
}

Status GpuBenchWorkload::Impl::VerifyOutput(GpuFrameResult& out) {
    void* mapped = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(readback_bytes)};
    const HRESULT hr = readback->Map(0, &read_range, &mapped);
    if (FAILED(hr) || mapped == nullptr) {
        return Status::Error(StatusCode::DeviceError,
                             "Readback Map failed hr=" + std::to_string(static_cast<long>(hr)));
    }
    // The whole output target would cost more than the frame it checks; the
    // top-left block still carries the colour the internal pass wrote.
    const uint64_t hashed = std::min<uint64_t>(readback_bytes, kLadderChecksumBytes);
    out.checksum = HashBytes(kFnvOffsetBasis, static_cast<const uint8_t*>(mapped),
                             static_cast<size_t>(hashed));
    out.readback_bytes = hashed;
    const D3D12_RANGE empty_range{0, 0};
    readback->Unmap(0, &empty_range);
    if (out.checksum == 0) {
        return Status::Error(StatusCode::DeviceError, "The output target read back as nothing");
    }
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// The public face of the machine
// ---------------------------------------------------------------------------

GpuBenchWorkload::GpuBenchWorkload() : impl_(new Impl()) {}
GpuBenchWorkload::~GpuBenchWorkload() { delete impl_; }

Status GpuBenchWorkload::Initialize(GpuFrameKind kind, uint64_t range_bytes,
                                    const Resolution& internal, const Resolution& output,
                                    bool want_present, bool prefer_warp) {
    return impl_->Initialize(kind, range_bytes, internal, output, want_present, prefer_warp);
}

void GpuBenchWorkload::Shutdown() { impl_->Shutdown(); }

bool GpuBenchWorkload::IsInitialized() const noexcept { return impl_->device != nullptr; }

const std::string& GpuBenchWorkload::AdapterDescription() const noexcept {
    return impl_->adapter_description;
}

bool GpuBenchWorkload::IsWarp() const noexcept { return impl_->warp; }

const std::string& GpuBenchWorkload::Path() const noexcept { return impl_->path; }

const std::string& GpuBenchWorkload::Fallback() const noexcept { return impl_->fallback; }

const std::string& GpuBenchWorkload::Verification() const noexcept {
    return impl_->verification;
}

const std::string& GpuBenchWorkload::PresentPath() const noexcept { return impl_->present_path; }

Status GpuBenchWorkload::ExecuteFrame(uint64_t frame_index, GpuFrameResult& out) {
    impl_->present_frame = false;
    Status status = impl_->ExecuteFrame(frame_index, out);
    if (!status.ok()) {
        return status;
    }
    if (impl_->present_frame && impl_->swap_chain != nullptr) {
        const HRESULT presented = impl_->swap_chain->Present(0, 0);
        if (FAILED(presented)) {
            // A present this session cannot do is not a reason to keep asking:
            // the chain is dropped and the reason recorded once.
            impl_->present_path = "queue-submit";
            impl_->fallback += "Present failed (hr=" +
                               std::to_string(static_cast<long>(presented)) +
                               "); the run's presents are its queue submits; ";
            impl_->DropSwapChain();
        } else {
            impl_->presented_since_drain = true;
        }
    }
    return status;
}

GpuDeviceDiagnostics GpuBenchWorkload::Diagnostics() { return impl_->ReadDiagnostics(); }
#else  // !defined(_WIN32)

// The harness still runs on a host without D3D12; it just cannot execute a
// command list there. Every call says so instead of pretending to measure.
struct GpuBenchWorkload::Impl {};

GpuBenchWorkload::GpuBenchWorkload() : impl_(new Impl()) {}
GpuBenchWorkload::~GpuBenchWorkload() { delete impl_; }

Status GpuBenchWorkload::Initialize(GpuFrameKind, uint64_t, const Resolution&, const Resolution&,
                                    bool, bool) {
    return Status::Error(StatusCode::NotImplemented,
                         "The GPU workload needs D3D12 on Windows");
}

void GpuBenchWorkload::Shutdown() {}

bool GpuBenchWorkload::IsInitialized() const noexcept { return false; }

const std::string& GpuBenchWorkload::AdapterDescription() const noexcept {
    static const std::string empty;
    return empty;
}

bool GpuBenchWorkload::IsWarp() const noexcept { return false; }

const std::string& GpuBenchWorkload::Path() const noexcept {
    static const std::string empty;
    return empty;
}

const std::string& GpuBenchWorkload::Fallback() const noexcept {
    static const std::string empty;
    return empty;
}

const std::string& GpuBenchWorkload::Verification() const noexcept {
    static const std::string empty;
    return empty;
}

const std::string& GpuBenchWorkload::PresentPath() const noexcept {
    static const std::string empty;
    return empty;
}

GpuDeviceDiagnostics GpuBenchWorkload::Diagnostics() { return GpuDeviceDiagnostics{}; }

Status GpuBenchWorkload::ExecuteFrame(uint64_t, GpuFrameResult& out) {
    out = GpuFrameResult{};
    return Status::Error(StatusCode::NotImplemented,
                         "The GPU workload needs D3D12 on Windows");
}

#endif  // defined(_WIN32)

void AccumulateGpuFrame(GpuWorkloadReport& report, const GpuFrameResult& frame) {
    if (!frame.executed) {
        return;
    }
    report.executed = true;
    ++report.frames;
    if (frame.verified) {
        ++report.verified_frames;
    }
    report.draws += frame.draws;
    report.pixels_rendered += frame.pixels_rendered;
    report.pixels_upscaled += frame.pixels_upscaled;
    report.bytes_copied += frame.bytes_copied;
    report.readback_bytes += frame.readback_bytes;
    report.fence_high_water = std::max(report.fence_high_water, frame.fence_value);
    report.dirty_pages = std::max(report.dirty_pages, frame.dirty_pages);
    report.watched_pages = std::max(report.watched_pages, frame.watched_pages);
    report.watch_verified = report.watch_verified || frame.watch_verified;
    report.gpu_ms += frame.gpu_ms;
    // The first frame's checksum is the one a report carries, so two paths that
    // moved the same bytes report the same number however long each ran.
    if (report.checksum == 0 && frame.checksum != 0) {
        report.checksum = frame.checksum;
    }
}

HostRuntimeIdentity ProbeHostRuntimeIdentity(const std::string& adapter_description) {
    HostRuntimeIdentity identity;
#if defined(_WIN32)
    // Module and announcement probe from the existing preflight probe.
    D3D12CoreCapabilities caps;
    if (ProbeD3D12Core(caps).ok()) {
        identity.d3d12_core_version = caps.core_version;
        if (caps.agility.announced && caps.agility.sdk_version != 0) {
            identity.agility_sdk_version = std::to_string(caps.agility.sdk_version);
        }
    }
    // Adapter driver version from DXGI's UMD version, the same probe the
    // conformance runner reads. Match the adapter by its description.
    if (!adapter_description.empty()) {
        IDXGIFactory1* factory = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory != nullptr) {
            for (UINT index = 0;; ++index) {
                IDXGIAdapter1* adapter = nullptr;
                const HRESULT enumerated = factory->EnumAdapters1(index, &adapter);
                if (enumerated == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (FAILED(enumerated) || adapter == nullptr) {
                    if (adapter != nullptr) {
                        adapter->Release();
                    }
                    break;
                }
                DXGI_ADAPTER_DESC1 desc{};
                const bool matches = SUCCEEDED(adapter->GetDesc1(&desc)) &&
                                     NarrowWide(desc.Description) == adapter_description;
                if (matches) {
                    LARGE_INTEGER version{};
                    if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice),
                                                               &version))) {
                        const uint64_t raw = static_cast<uint64_t>(version.QuadPart);
                        char text[64] = {};
                        std::snprintf(text, sizeof(text), "%u.%u.%u.%u",
                                      static_cast<unsigned>((raw >> 48) & 0xFFFFu),
                                      static_cast<unsigned>((raw >> 32) & 0xFFFFu),
                                      static_cast<unsigned>((raw >> 16) & 0xFFFFu),
                                      static_cast<unsigned>(raw & 0xFFFFu));
                        identity.driver_version = text;
                    }
                    adapter->Release();
                    break;
                }
                adapter->Release();
            }
            factory->Release();
        }
    }
#else
    (void)adapter_description;
#endif
    return identity;
}

}  // namespace blackwall::bench::detail
