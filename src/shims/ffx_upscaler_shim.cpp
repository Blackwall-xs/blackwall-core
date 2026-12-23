// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_FFX_UPSCALER 1
#include "blackwall/middleware/ffx_abi.h"
#include "blackwall/gpu/d3d12_backend.h"
#include "blackwall/gpu/frame_gen_hooks.h"

#include "ffx_fsr_temporal.h"
#include "ffx_upscaler_provider.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>
#include <d3dcompiler.h>
#include <windows.h>
#endif

namespace {

namespace ffx = blackwall::ffx;

struct FfxUpscalerContextState {
    uint32_t flags = 0;
    uint32_t max_render_w = 0;
    uint32_t max_render_h = 0;
    uint32_t max_upscale_w = 0;
    uint32_t max_upscale_h = 0;
    float sharpness = 0.0f;
    bool enable_sharpening = false;
    uint64_t dispatch_count = 0;
    // 2 or 3 when the context came from the FSR 2/3 provider entries, 0 when it
    // came from the generic loader-facing upscaler entry.
    uint32_t fsr_major = 0;
    ffx::TemporalHistory history;
    ffx::TemporalStats temporal_stats;
    std::mutex mutex;
#if defined(_WIN32)
    // The device a dispatch runs on: the one the title attached to the create
    // description, or the runner's own when the GPU-compute flag is set.
    ID3D12Device* device = nullptr;
    std::unique_ptr<blackwall::D3D12Backend> owned_backend;
#endif
};

std::mutex g_mutex;
std::unordered_map<void*, std::shared_ptr<FfxUpscalerContextState>> g_contexts;

float QualityModeToRatio(uint32_t mode) {
    switch (mode) {
        case FFX_UPSCALE_QUALITY_MODE_NATIVEAA:          return 1.0f;
        case FFX_UPSCALE_QUALITY_MODE_QUALITY:           return 1.5f;
        case FFX_UPSCALE_QUALITY_MODE_BALANCED:          return 1.7f;
        case FFX_UPSCALE_QUALITY_MODE_PERFORMANCE:       return 2.0f;
        case FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE: return 3.0f;
        default:                                         return 1.5f;
    }
}

float Halton(int32_t index, int32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    int32_t i = index;
    while (i > 0) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
        i /= base;
    }
    return r;
}

uint64_t Fnv1aBytes(const uint8_t* data, size_t size) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        h ^= data[i];
        h *= 1099511628211ull;
    }
    return h;
}

// The jitter sequence both FSR providers expose: 8 phases per output pixel of
// ratio squared, so a 2x output runs a 32-sample sequence.
int32_t JitterPhaseCount(int32_t render_width, int32_t display_width) {
    const float ratio = static_cast<float>(display_width) / static_cast<float>(render_width);
    return static_cast<int32_t>(std::ceil(8.0f * ratio * ratio));
}

void JitterOffset(int32_t index, int32_t phase_count, float* out_x, float* out_y) {
    const int32_t idx = (index % phase_count) + 1;
    *out_x = Halton(idx, 2) - 0.5f;
    *out_y = Halton(idx, 3) - 0.5f;
}

// ---------------------------------------------------------------------------
// The spatial pass: EASU-style edge-adaptive 4x4 Lanczos2 upsampling with the
// jitter applied, then RCAS sharpening when the context or the dispatch asks
// for it. The temporal path below reads this frame's result, so both paths
// share one implementation.
// ---------------------------------------------------------------------------

float Lanczos2(float x) {
    const float ax = std::fabs(x);
    if (ax < 1e-5f) return 1.0f;
    if (ax >= 2.0f) return 0.0f;
    constexpr float kPi = 3.14159265358979323846f;
    const float px = kPi * ax;
    return (std::sin(px) / px) * (std::sin(px * 0.5f) / (px * 0.5f));
}

void SpatialUpscaleCpu(const uint8_t* src, uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh,
                       float jitter_x, float jitter_y, uint8_t* out) {
    auto sample_clamped = [&](int32_t sx, int32_t sy, int c) -> float {
        const uint32_t cx = static_cast<uint32_t>(std::clamp(sx, 0, static_cast<int32_t>(rw) - 1));
        const uint32_t cy = static_cast<uint32_t>(std::clamp(sy, 0, static_cast<int32_t>(rh) - 1));
        return static_cast<float>(src[(static_cast<size_t>(cy) * rw + cx) * 4ull + static_cast<size_t>(c)]);
    };

    for (uint32_t y = 0; y < uh; ++y) {
        const float gy = ((static_cast<float>(y) + 0.5f) * static_cast<float>(rh) /
                          static_cast<float>(uh)) - 0.5f + jitter_y;
        const int32_t iy = static_cast<int32_t>(std::floor(gy));
        const float fy = gy - static_cast<float>(iy);

        for (uint32_t x = 0; x < uw; ++x) {
            const float gx = ((static_cast<float>(x) + 0.5f) * static_cast<float>(rw) /
                              static_cast<float>(uw)) - 0.5f + jitter_x;
            const int32_t ix = static_cast<int32_t>(std::floor(gx));
            const float fx = gx - static_cast<float>(ix);

            float accum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float min_c[4] = {255.0f, 255.0f, 255.0f, 255.0f};
            float max_c[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float wsum = 0.0f;
            for (int dy = -1; dy <= 2; ++dy) {
                const float wy = Lanczos2(static_cast<float>(dy) - fy);
                for (int dx = -1; dx <= 2; ++dx) {
                    const float w = wy * Lanczos2(static_cast<float>(dx) - fx);
                    wsum += w;
                    for (int c = 0; c < 4; ++c) {
                        const float v = sample_clamped(ix + dx, iy + dy, c);
                        accum[c] += v * w;
                        if (dx >= 0 && dx <= 1 && dy >= 0 && dy <= 1) {
                            min_c[c] = std::min(min_c[c], v);
                            max_c[c] = std::max(max_c[c], v);
                        }
                    }
                }
            }
            const float inv_w = (std::fabs(wsum) > 1e-6f) ? (1.0f / wsum) : 1.0f;
            const size_t out_idx = (static_cast<size_t>(y) * uw + x) * 4ull;
            for (int c = 0; c < 4; ++c) {
                // Deringing clamp to the 2x2 neighbourhood min/max (FSR EASU anti-ringing).
                const float value = std::clamp(accum[c] * inv_w, min_c[c], max_c[c]);
                out[out_idx + static_cast<size_t>(c)] =
                    static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(value)), 0, 255));
            }
        }
    }
}

// RCAS (Robust Contrast-Adaptive Sharpening) over an RGBA8 image. The alpha
// channel is left as the accumulation wrote it.
//
// The pass is out of place: every sample it reads is a sample of the unsharpened
// image. Sharpening in place would feed each pixel the already sharpened value
// of its left and upper neighbour, which walks the whole image down and to the
// right and makes the result depend on the order the pixels are visited in.
// `src` and `dst` may not be the same buffer.
void ApplyRcas(const uint8_t* src, uint8_t* dst, uint32_t uw, uint32_t uh, float sharpness) {
    if (sharpness <= 0.0f) {
        if (dst != src) std::memcpy(dst, src, static_cast<size_t>(uw) * uh * 4ull);
        return;
    }
    const float rcas_limit = 0.25f * sharpness;
    auto get_u = [&](int32_t x, int32_t y, int c) -> float {
        const uint32_t cx = static_cast<uint32_t>(std::clamp(x, 0, static_cast<int32_t>(uw) - 1));
        const uint32_t cy = static_cast<uint32_t>(std::clamp(y, 0, static_cast<int32_t>(uh) - 1));
        return static_cast<float>(src[(static_cast<size_t>(cy) * uw + cx) * 4ull + static_cast<size_t>(c)]);
    };
    for (uint32_t y = 0; y < uh; ++y) {
        for (uint32_t x = 0; x < uw; ++x) {
            const size_t idx = (static_cast<size_t>(y) * uw + x) * 4ull;
            for (int c = 0; c < 3; ++c) {
                const float e = get_u(static_cast<int32_t>(x), static_cast<int32_t>(y), c);
                const float n = get_u(static_cast<int32_t>(x), static_cast<int32_t>(y) - 1, c);
                const float s = get_u(static_cast<int32_t>(x), static_cast<int32_t>(y) + 1, c);
                const float w = get_u(static_cast<int32_t>(x) - 1, static_cast<int32_t>(y), c);
                const float ea = get_u(static_cast<int32_t>(x) + 1, static_cast<int32_t>(y), c);
                const float mn = std::min({e, n, s, w, ea});
                const float mx = std::max({e, n, s, w, ea});
                const float lobe = std::clamp(
                    std::min(mn, 255.0f - mx) / std::max(mx - mn, 1.0f), 0.0f, 1.0f) * -rcas_limit;
                const float sharpened = (e + lobe * (n + s + w + ea)) / (1.0f + 4.0f * lobe);
                dst[idx + static_cast<size_t>(c)] = static_cast<uint8_t>(
                    std::clamp(static_cast<int>(std::lround(sharpened)), 0, 255));
            }
            // The alpha channel is not sharpened, so it passes through untouched.
            dst[idx + 3u] = src[idx + 3u];
        }
    }
}

#if defined(_WIN32)
// The cbuffer and the Lanczos kernel, shared by the two binding variants below.
const char* const kFsrSpatialPreludeHlsl = R"(
cbuffer Params : register(b0) {
    uint rw;
    uint rh;
    uint uw;
    uint uh;
    float jx;
    float jy;
    float sharpness;
    uint enableSharpen;
};

float Lanczos2(float x) {
    float ax = abs(x);
    if (ax < 1e-4) return 1.0;
    if (ax >= 2.0) return 0.0;
    float px = 3.14159265 * ax;
    return (sin(px) / px) * (sin(px * 0.5) / (px * 0.5));
}
)";

// The pass body, shared by both variants. Upsample() is the whole EASU scale of
// one upscale pixel; the sharpen reads the four neighbours of the upscaled image
// one upscale pixel away, the same neighbourhood the CPU pass sharpens. Reading
// them through Upsample() keeps the sharpen at upscale resolution in a single
// dispatch: sampling the render image one texel away instead would sharpen at
// render resolution and mix the two scales on anything but a 1:1 ratio.
const char* const kFsrSpatialBodyHlsl = R"(
float4 Upsample(int ux, int uy) {
    ux = clamp(ux, 0, (int)uw - 1);
    uy = clamp(uy, 0, (int)uh - 1);
    float gx = ((float)ux + 0.5) * (float)rw / (float)uw - 0.5 + jx;
    float gy = ((float)uy + 0.5) * (float)rh / (float)uh - 0.5 + jy;
    int ix = (int)floor(gx);
    int iy = (int)floor(gy);
    float fx = gx - (float)ix;
    float fy = gy - (float)iy;
    float4 acc = float4(0, 0, 0, 0);
    float4 mn = float4(255, 255, 255, 255);
    float4 mx = float4(0, 0, 0, 0);
    float wsum = 0.0;
    [unroll]
    for (int dy = -1; dy <= 2; ++dy) {
        float wy = Lanczos2((float)dy - fy);
        [unroll]
        for (int dx = -1; dx <= 2; ++dx) {
            float w = wy * Lanczos2((float)dx - fx);
            wsum += w;
            float4 v = LoadPixel(ix + dx, iy + dy);
            acc += v * w;
            if (dx >= 0 && dx <= 1 && dy >= 0 && dy <= 1) {
                mn = min(mn, v);
                mx = max(mx, v);
            }
        }
    }
    return clamp(acc / max(wsum, 1e-6), mn, mx);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= uw || dtid.y >= uh) return;
    float4 res = Upsample((int)dtid.x, (int)dtid.y);
    if (enableSharpen != 0u && sharpness > 0.0) {
        float4 n = Upsample((int)dtid.x, (int)dtid.y - 1);
        float4 s = Upsample((int)dtid.x, (int)dtid.y + 1);
        float4 wv = Upsample((int)dtid.x - 1, (int)dtid.y);
        float4 ev = Upsample((int)dtid.x + 1, (int)dtid.y);
        float4 cmin = min(res, min(min(n, s), min(wv, ev)));
        float4 cmax = max(res, max(max(n, s), max(wv, ev)));
        float4 lobe = clamp(min(cmin, 255.0 - cmax) / max(cmax - cmin, 1.0), 0.0, 1.0) * (-0.25 * sharpness);
        res.rgb = (res.rgb + lobe.rgb * (n.rgb + s.rgb + wv.rgb + ev.rgb)) / (1.0 + 4.0 * lobe.rgb);
    }
    StorePixel((int)dtid.x, (int)dtid.y, clamp(round(res), 0.0, 255.0));
}
)";

// The byte-addressed binding: both images are buffers the shader reaches with a
// root SRV and a root UAV over their GPU virtual addresses. A buffer that holds
// RGBA8 bytes has no channel format of its own, so LoadPixel and StorePixel do
// the unpacking.
std::string FsrSpatialBufferHlsl() {
    return std::string(kFsrSpatialPreludeHlsl) + R"(
ByteAddressBuffer SrcBuf : register(t0);
RWByteAddressBuffer DstBuf : register(u0);

float4 LoadPixel(int x, int y) {
    uint cx = (uint)clamp(x, 0, (int)rw - 1);
    uint cy = (uint)clamp(y, 0, (int)rh - 1);
    uint p = SrcBuf.Load((cy * rw + cx) * 4u);
    return float4(p & 0xFFu, (p >> 8) & 0xFFu, (p >> 16) & 0xFFu, (p >> 24) & 0xFFu);
}

void StorePixel(int x, int y, float4 v) {
    uint4 u8 = (uint4)v;
    uint packed = (u8.x & 0xFFu) | ((u8.y & 0xFFu) << 8) | ((u8.z & 0xFFu) << 16) | ((u8.w & 0xFFu) << 24);
    DstBuf.Store((y * uw + x) * 4u, packed);
}
)" + kFsrSpatialBodyHlsl;
}

// The texture binding: both images are TEXTURE2D resources the shader reaches
// through a Texture2D SRV and an RWTexture2D UAV, which is what a title hands the
// upscaler when its colour and output planes are textures rather than buffers.
// The shader works in the same 0..255 units as the CPU pass, so the normalised
// reads and writes are scaled at the boundary.
std::string FsrSpatialTextureHlsl() {
    return std::string(kFsrSpatialPreludeHlsl) + R"(
Texture2D<float4> SrcTex : register(t0);
RWTexture2D<float4> DstTex : register(u0);

float4 LoadPixel(int x, int y) {
    uint cx = (uint)clamp(x, 0, (int)rw - 1);
    uint cy = (uint)clamp(y, 0, (int)rh - 1);
    return SrcTex.Load(int3((int)cx, (int)cy, 0)) * 255.0;
}

void StorePixel(int x, int y, float4 v) {
    DstTex[uint2((uint)x, (uint)y)] = v / 255.0;
}
)" + kFsrSpatialBodyHlsl;
}

// ---------------------------------------------------------------------------
// Device plumbing. One root signature and one pipeline state per device and
// pass, kept for the life of the process the same way a title keeps them.
// ---------------------------------------------------------------------------

ID3D12Resource* CreateGpuBuffer(ID3D12Device* dev, D3D12_HEAP_TYPE heap_type, uint64_t size,
                                D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap_type;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    ID3D12Resource* resource = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                            __uuidof(ID3D12Resource),
                                            reinterpret_cast<void**>(&resource)))) {
        return nullptr;
    }
    return resource;
}

ID3D12Resource* UploadGpuBytes(ID3D12Device* dev, const void* data, uint64_t size) {
    ID3D12Resource* upload = CreateGpuBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, size,
                                             D3D12_RESOURCE_FLAG_NONE,
                                             D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!upload) return nullptr;
    void* mapped = nullptr;
    const D3D12_RANGE empty{0, 0};
    if (FAILED(upload->Map(0, &empty, &mapped)) || !mapped) {
        upload->Release();
        return nullptr;
    }
    if (data) std::memcpy(mapped, data, static_cast<size_t>(size));
    else std::memset(mapped, 0, static_cast<size_t>(size));
    upload->Unmap(0, nullptr);
    return upload;
}

struct GpuPipeline {
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pso = nullptr;
    bool attempted = false;
};

// The descriptor slots one device's texture-bound spatial dispatches use. A
// recorded dispatch runs later on the caller's queue, so the slot it named is not
// reused until the ring has been round once: 32 pairs of SRV and UAV descriptors
// is more recorded-but-not-yet-executed dispatches than a title keeps in flight.
constexpr uint32_t kTextureDescriptorSlots = 32u;

// A CBV/SRV/UAV heap the texture binding creates its views in. A texture has no
// GPU virtual address, so its SRV and UAV cannot be root descriptors over an
// address and are named through a root descriptor table instead.
struct GpuDescriptorRing {
    ID3D12DescriptorHeap* heap = nullptr;
    uint32_t descriptor_size = 0;
    uint32_t next_slot = 0;
    bool attempted = false;
};

struct GpuDevicePipelines {
    GpuPipeline spatial;
    GpuPipeline spatial_texture;
    GpuPipeline temporal;
    GpuDescriptorRing texture_descriptors;
};

// A dispatch holds this for its whole GPU section, so the device map and the
// command lists of two contexts cannot interleave.
std::mutex g_gpu_mutex;
std::unordered_map<ID3D12Device*, GpuDevicePipelines> g_gpu_pipelines;

// `table_bindings` builds the root signature with one descriptor table per
// binding instead of a root SRV/UAV: a root SRV names a buffer by address, which
// is all a texture cannot be named by.
bool BuildComputePipeline(ID3D12Device* dev, const char* hlsl, const char* debug_name,
                          uint32_t srv_count, uint32_t uav_count, uint32_t constant_count,
                          GpuPipeline& pipeline, bool table_bindings = false) {
    if (pipeline.attempted) return pipeline.pso != nullptr;
    pipeline.attempted = true;

    ID3DBlob* cs_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    if (FAILED(D3DCompile(hlsl, std::strlen(hlsl), debug_name, nullptr, nullptr, "CSMain", "cs_5_0",
                          0, 0, &cs_blob, &err_blob))) {
        if (err_blob) err_blob->Release();
        if (cs_blob) cs_blob->Release();
        return false;
    }
    if (err_blob) err_blob->Release();

    std::vector<D3D12_ROOT_PARAMETER> params(1 + srv_count + uav_count);
    // One descriptor range per table, in a vector of their own so the parameter
    // points at storage that outlives the serialization call.
    std::vector<D3D12_DESCRIPTOR_RANGE> ranges(srv_count + uav_count);
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = constant_count;
    for (uint32_t i = 0; i < srv_count; ++i) {
        if (table_bindings) {
            ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            ranges[i].NumDescriptors = 1;
            ranges[i].BaseShaderRegister = i;
            ranges[i].OffsetInDescriptorsFromTableStart = 0;
            params[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1 + i].DescriptorTable.NumDescriptorRanges = 1;
            params[1 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
        } else {
            params[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            params[1 + i].Descriptor.ShaderRegister = i;
        }
    }
    for (uint32_t i = 0; i < uav_count; ++i) {
        const uint32_t range_index = srv_count + i;
        if (table_bindings) {
            ranges[range_index].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            ranges[range_index].NumDescriptors = 1;
            ranges[range_index].BaseShaderRegister = i;
            ranges[range_index].OffsetInDescriptorsFromTableStart = 0;
            params[1 + range_index].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1 + range_index].DescriptorTable.NumDescriptorRanges = 1;
            params[1 + range_index].DescriptorTable.pDescriptorRanges = &ranges[range_index];
        } else {
            params[1 + range_index].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[1 + range_index].Descriptor.ShaderRegister = i;
        }
    }

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = static_cast<UINT>(params.size());
    rs_desc.pParameters = params.data();
    ID3DBlob* sig_blob = nullptr;
    ID3DBlob* sig_err = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob,
                                           &sig_err))) {
        if (sig_err) sig_err->Release();
        cs_blob->Release();
        return false;
    }
    if (sig_err) sig_err->Release();
    const HRESULT hr_root = dev->CreateRootSignature(
        0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(),
        __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&pipeline.root));
    sig_blob->Release();
    if (FAILED(hr_root) || !pipeline.root) {
        cs_blob->Release();
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = pipeline.root;
    pso_desc.CS.pShaderBytecode = cs_blob->GetBufferPointer();
    pso_desc.CS.BytecodeLength = cs_blob->GetBufferSize();
    const HRESULT hr_pso = dev->CreateComputePipelineState(
        &pso_desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&pipeline.pso));
    cs_blob->Release();
    if (FAILED(hr_pso) || !pipeline.pso) {
        pipeline.root->Release();
        pipeline.root = nullptr;
        return false;
    }
    return true;
}

// Everything one dispatch records: a queue, an allocator, a list and a fence.
// A frame creates them and waits, exactly as the spatial GPU path does.
struct GpuSubmission {
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;

    ~GpuSubmission() {
        if (event) CloseHandle(event);
        if (fence) fence->Release();
        if (list) list->Release();
        if (allocator) allocator->Release();
        if (queue) queue->Release();
    }

    bool Create(ID3D12Device* dev, ID3D12PipelineState* pso) {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue),
                                           reinterpret_cast<void**>(&queue))) ||
            FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               __uuidof(ID3D12CommandAllocator),
                                               reinterpret_cast<void**>(&allocator))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, pso,
                                          __uuidof(ID3D12GraphicsCommandList),
                                          reinterpret_cast<void**>(&list))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                    reinterpret_cast<void**>(&fence)))) {
            return false;
        }
        event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        return event != nullptr;
    }

    bool ExecuteAndWait() {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, 1);
        if (fence->GetCompletedValue() < 1) {
            fence->SetEventOnCompletion(1, event);
            WaitForSingleObject(event, 10000);
        }
        return fence->GetCompletedValue() >= 1;
    }
};

bool RunGpuSpatial(ID3D12Device* dev, const uint8_t* color, uint32_t rw, uint32_t rh, uint32_t uw,
                   uint32_t uh, float jitter_x, float jitter_y, bool enable_sharpening,
                   float sharpness, uint8_t* out) {
    GpuPipeline& pipeline = g_gpu_pipelines[dev].spatial;
    const std::string hlsl = FsrSpatialBufferHlsl();
    if (!BuildComputePipeline(dev, hlsl.c_str(), "ffx_spatial_cs.hlsl", 1, 1, 8, pipeline)) {
        return false;
    }

    const uint64_t src_bytes = static_cast<uint64_t>(rw) * rh * 4ull;
    const uint64_t dst_bytes = static_cast<uint64_t>(uw) * uh * 4ull;
    ID3D12Resource* src_buf = UploadGpuBytes(dev, color, src_bytes);
    // Buffers are created in COMMON and transitioned explicitly: the runtime
    // ignores a creation state on a buffer, so a barrier that named it would be
    // a state the resource was never in.
    ID3D12Resource* uav_buf = CreateGpuBuffer(dev, D3D12_HEAP_TYPE_DEFAULT, dst_bytes,
                                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                              D3D12_RESOURCE_STATE_COMMON);
    ID3D12Resource* rb_buf = CreateGpuBuffer(dev, D3D12_HEAP_TYPE_READBACK, dst_bytes,
                                             D3D12_RESOURCE_FLAG_NONE,
                                             D3D12_RESOURCE_STATE_COMMON);
    auto cleanup = [&]() {
        if (rb_buf) rb_buf->Release();
        if (uav_buf) uav_buf->Release();
        if (src_buf) src_buf->Release();
    };
    if (!src_buf || !uav_buf || !rb_buf) {
        cleanup();
        return false;
    }

    GpuSubmission submission;
    if (!submission.Create(dev, pipeline.pso)) {
        cleanup();
        return false;
    }

    uint32_t rc_vals[8]{};
    rc_vals[0] = rw;
    rc_vals[1] = rh;
    rc_vals[2] = uw;
    rc_vals[3] = uh;
    std::memcpy(&rc_vals[4], &jitter_x, 4);
    std::memcpy(&rc_vals[5], &jitter_y, 4);
    std::memcpy(&rc_vals[6], &sharpness, 4);
    rc_vals[7] = enable_sharpening ? 1u : 0u;

    ID3D12GraphicsCommandList* cl = submission.list;
    D3D12_RESOURCE_BARRIER begin[2]{};
    begin[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    begin[0].Transition.pResource = uav_buf;
    begin[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    begin[0].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    begin[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    begin[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    begin[1].Transition.pResource = rb_buf;
    begin[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    begin[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    begin[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(2, begin);

    cl->SetComputeRootSignature(pipeline.root);
    cl->SetComputeRoot32BitConstants(0, 8, rc_vals, 0);
    cl->SetComputeRootShaderResourceView(1, src_buf->GetGPUVirtualAddress());
    cl->SetComputeRootUnorderedAccessView(2, uav_buf->GetGPUVirtualAddress());
    cl->Dispatch((uw + 7u) / 8u, (uh + 7u) / 8u, 1u);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = uav_buf;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1, &barrier);
    cl->CopyResource(rb_buf, uav_buf);

    if (!submission.ExecuteAndWait()) {
        cleanup();
        return false;
    }

    void* mapped = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(dst_bytes)};
    if (FAILED(rb_buf->Map(0, &read_range, &mapped)) || !mapped) {
        cleanup();
        return false;
    }
    std::memcpy(out, mapped, static_cast<size_t>(dst_bytes));
    const D3D12_RANGE empty{0, 0};
    rb_buf->Unmap(0, &empty);
    cleanup();
    return true;
}

// One spatial upscale on the caller's own resources and, when it supplies one, on
// the caller's own command list. The images are byte-addressed buffers on both
// sides of the dispatch, which is what the console's temporal upscaler binds, and
// the barriers around it put each buffer back in the state the caller stated.
//
// The work is recorded, not submitted, when `list` is the caller's: the title
// executes the list in its own frame, so the upscale is one more command between
// its draws instead of a round trip to a second queue.
// One shader-visible descriptor heap of texture views, created once per device.
bool EnsureTextureDescriptors(ID3D12Device* dev, GpuDescriptorRing& ring) {
    if (ring.attempted) return ring.heap != nullptr;
    ring.attempted = true;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kTextureDescriptorSlots * 2u;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                                         reinterpret_cast<void**>(&ring.heap))) ||
        !ring.heap) {
        return false;
    }
    ring.descriptor_size =
        dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

bool RecordDx12Spatial(ID3D12Device* dev, ID3D12GraphicsCommandList* list,
                       ID3D12Resource* color, uint32_t color_state, int64_t color_offset,
                       ID3D12Resource* output, uint32_t output_state, int64_t output_offset,
                       uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh, float jitter_x,
                       float jitter_y, bool enable_sharpening, float sharpness) {
    if (!dev || !list || !color || !output) return false;
    // The two images are bound the same way: a pair of byte-addressed buffers
    // through root SRV/UAV descriptors over their GPU virtual addresses, or a pair
    // of TEXTURE2D resources through an SRV and a UAV in a descriptor table. A
    // texture's GetGPUVirtualAddress() is zero by definition, which says it is a
    // texture and not that the resource is unusable.
    const D3D12_RESOURCE_DESC color_desc = color->GetDesc();
    const D3D12_RESOURCE_DESC output_desc = output->GetDesc();
    const bool color_is_buffer = color_desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    const bool output_is_buffer = output_desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    if (color_is_buffer != output_is_buffer) return false;
    if (color_is_buffer) {
        if (color->GetGPUVirtualAddress() == 0 || output->GetGPUVirtualAddress() == 0) {
            return false;
        }
    } else {
        if (color_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            output_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return false;
        }
        // The shader reads and writes the resource's own texels: its extent has
        // to be the dispatch's extent, and both images have to share a format so
        // a channel is the same channel on both sides.
        if (color_desc.Width != rw || color_desc.Height != rh || output_desc.Width != uw ||
            output_desc.Height != uh) {
            return false;
        }
        if (color_desc.Format != output_desc.Format ||
            (color_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
             color_desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM)) {
            return false;
        }
    }
    GpuDevicePipelines& device_pipelines = g_gpu_pipelines[dev];
    GpuPipeline& pipeline = color_is_buffer ? device_pipelines.spatial
                                            : device_pipelines.spatial_texture;
    if (color_is_buffer) {
        const std::string hlsl = FsrSpatialBufferHlsl();
        if (!BuildComputePipeline(dev, hlsl.c_str(), "ffx_spatial_cs.hlsl", 1, 1, 8, pipeline)) {
            return false;
        }
    } else {
        const std::string hlsl = FsrSpatialTextureHlsl();
        if (!BuildComputePipeline(dev, hlsl.c_str(), "ffx_spatial_tex_cs.hlsl", 1, 1, 8, pipeline,
                                  true)) {
            return false;
        }
        if (!EnsureTextureDescriptors(dev, device_pipelines.texture_descriptors)) return false;
    }

    uint32_t rc_vals[8]{};
    rc_vals[0] = rw;
    rc_vals[1] = rh;
    rc_vals[2] = uw;
    rc_vals[3] = uh;
    std::memcpy(&rc_vals[4], &jitter_x, 4);
    std::memcpy(&rc_vals[5], &jitter_y, 4);
    std::memcpy(&rc_vals[6], &sharpness, 4);
    rc_vals[7] = enable_sharpening ? 1u : 0u;

    // The two barriers a caller's resource needs: the render image becomes a
    // shader resource and the upscale image a UAV, each from the state the caller
    // named. A resource already in that state gets no barrier.
    D3D12_RESOURCE_BARRIER begin[2]{};
    UINT begin_count = 0;
    if (color_state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
        begin[begin_count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        begin[begin_count].Transition.pResource = color;
        begin[begin_count].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        begin[begin_count].Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(color_state);
        begin[begin_count].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        ++begin_count;
    }
    if (output_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        begin[begin_count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        begin[begin_count].Transition.pResource = output;
        begin[begin_count].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        begin[begin_count].Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(output_state);
        begin[begin_count].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ++begin_count;
    }
    if (begin_count != 0) list->ResourceBarrier(begin_count, begin);

    list->SetComputeRootSignature(pipeline.root);
    list->SetPipelineState(pipeline.pso);
    list->SetComputeRoot32BitConstants(0, 8, rc_vals, 0);
    if (color_is_buffer) {
        list->SetComputeRootShaderResourceView(
            1, color->GetGPUVirtualAddress() + static_cast<UINT64>(color_offset));
        list->SetComputeRootUnorderedAccessView(
            2, output->GetGPUVirtualAddress() + static_cast<UINT64>(output_offset));
    } else {
        // The textures are named by descriptor: the source through a Texture2D
        // SRV, the output through an RWTexture2D UAV. Both views are written
        // into the ring's next slot so a dispatch already recorded into a
        // caller's list keeps the descriptors it was recorded with.
        //
        // A descriptor table only resolves against the heap the list has bound,
        // and D3D12 has no getter for the heaps already bound to a caller's
        // list, so this binds the upscaler's own shader-visible heap for the
        // dispatch. The byte-addressed buffer path above never touches
        // descriptor heaps; a caller that records a texture dispatch and then
        // uses its own descriptor tables on the same list must rebind its heap
        // afterwards (see ffxDispatchDescUpscaleDx12::commandList).
        GpuDescriptorRing& ring = device_pipelines.texture_descriptors;
        const uint32_t slot = ring.next_slot % kTextureDescriptorSlots;
        ring.next_slot = (slot + 1u) % kTextureDescriptorSlots;
        const SIZE_T slot_offset = static_cast<SIZE_T>(slot * 2u) * ring.descriptor_size;

        D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu{ring.heap->GetCPUDescriptorHandleForHeapStart()};
        srv_cpu.ptr += slot_offset;
        D3D12_CPU_DESCRIPTOR_HANDLE uav_cpu = srv_cpu;
        uav_cpu.ptr += ring.descriptor_size;

        D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format = color_desc.Format;
        srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv_desc.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(color, &srv_desc, srv_cpu);

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
        uav_desc.Format = output_desc.Format;
        uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(output, nullptr, &uav_desc, uav_cpu);

        D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu{ring.heap->GetGPUDescriptorHandleForHeapStart()};
        srv_gpu.ptr += static_cast<UINT64>(slot_offset);
        D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu = srv_gpu;
        uav_gpu.ptr += ring.descriptor_size;

        ID3D12DescriptorHeap* heaps[] = {ring.heap};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootDescriptorTable(1, srv_gpu);
        list->SetComputeRootDescriptorTable(2, uav_gpu);
    }
    list->Dispatch((uw + 7u) / 8u, (uh + 7u) / 8u, 1u);

    // And back again, so the caller's next command sees the state it declared.
    D3D12_RESOURCE_BARRIER end[2]{};
    UINT end_count = 0;
    if (color_state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
        end[end_count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        end[end_count].Transition.pResource = color;
        end[end_count].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        end[end_count].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        end[end_count].Transition.StateAfter = static_cast<D3D12_RESOURCE_STATES>(color_state);
        ++end_count;
    }
    if (output_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        end[end_count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        end[end_count].Transition.pResource = output;
        end[end_count].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        end[end_count].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        end[end_count].Transition.StateAfter = static_cast<D3D12_RESOURCE_STATES>(output_state);
        ++end_count;
    }
    if (end_count != 0) list->ResourceBarrier(end_count, end);
    return true;
}

// The same dispatch when the caller supplied no list: the provider owns the
// queue, records and submits, and waits for the work it submitted.
bool RunDx12Spatial(ID3D12Device* dev, ID3D12Resource* color, uint32_t color_state,
                    int64_t color_offset, ID3D12Resource* output, uint32_t output_state,
                    int64_t output_offset, uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh,
                    float jitter_x, float jitter_y, bool enable_sharpening, float sharpness) {
    GpuPipeline& pipeline = g_gpu_pipelines[dev].spatial;
    const std::string hlsl = FsrSpatialBufferHlsl();
    if (!BuildComputePipeline(dev, hlsl.c_str(), "ffx_spatial_cs.hlsl", 1, 1, 8, pipeline)) {
        return false;
    }
    GpuSubmission submission;
    if (!submission.Create(dev, pipeline.pso)) return false;
    if (!RecordDx12Spatial(dev, submission.list, color, color_state, color_offset, output,
                           output_state, output_offset, rw, rh, uw, uh, jitter_x, jitter_y,
                           enable_sharpening, sharpness)) {
        return false;
    }
    return submission.ExecuteAndWait();
}

struct GpuTemporalResult {
    std::vector<uint8_t> color;  // upscale res
    std::vector<float> depth;    // render res
    uint32_t disocclusion = 0;
    uint32_t reactive = 0;
    uint32_t reprojected = 0;
};

// One frame of the temporal accumulation as a compute dispatch. The CPU passes
// the spatial result up and the history down; the shader reprojects, rejects
// disocclusions, blends the reactive mask and writes the frame it accumulated,
// which becomes the next frame's history.
bool RunGpuTemporal(ID3D12Device* dev, const ffx::TemporalInput& in,
                    const std::vector<uint8_t>& current, const ffx::TemporalHistory& history,
                    bool use_history, GpuTemporalResult& out) {
    GpuPipeline& pipeline = g_gpu_pipelines[dev].temporal;
    if (!BuildComputePipeline(dev, ffx::kTemporalHlsl, "ffx_temporal_cs.hlsl", 7, 3, 16,
                              pipeline)) {
        return false;
    }

    const uint32_t rw = in.render_w;
    const uint32_t rh = in.render_h;
    const uint32_t uw = in.upscale_w;
    const uint32_t uh = in.upscale_h;
    const uint64_t color_bytes = static_cast<uint64_t>(uw) * uh * 4ull;
    const uint64_t depth_bytes = static_cast<uint64_t>(rw) * rh * 4ull;
    const uint64_t motion_bytes = static_cast<uint64_t>(rw) * rh * 8ull;
    const uint64_t reactive_bytes = std::max<uint64_t>(static_cast<uint64_t>(rw) * rh, 4ull);
    constexpr uint64_t kStatsBytes = 16ull;

    const std::vector<uint8_t> empty_color(static_cast<size_t>(color_bytes), 0);
    const std::vector<float> empty_depth(static_cast<size_t>(rw) * rh, 1.0f);

    ID3D12Resource* current_buf = UploadGpuBytes(dev, current.data(), color_bytes);
    ID3D12Resource* history_buf = UploadGpuBytes(
        dev, use_history ? history.color.data() : empty_color.data(), color_bytes);
    ID3D12Resource* depth_buf = UploadGpuBytes(dev, in.depth, depth_bytes);
    ID3D12Resource* history_depth_buf = UploadGpuBytes(
        dev, use_history ? history.depth.data() : empty_depth.data(), depth_bytes);
    ID3D12Resource* motion_buf = UploadGpuBytes(dev, in.motion_vectors, motion_bytes);
    ID3D12Resource* reactive_buf = UploadGpuBytes(dev, in.reactive, reactive_bytes);
    ID3D12Resource* transparency_buf = UploadGpuBytes(dev, in.transparency, reactive_bytes);
    ID3D12Resource* stats_zero = UploadGpuBytes(dev, nullptr, kStatsBytes);

    // Every buffer starts in COMMON and is transitioned explicitly: a buffer's
    // creation state is ignored by the runtime, so a barrier that relied on it
    // would name a state the resource was never in.
    ID3D12Resource* output_uav = CreateGpuBuffer(dev, D3D12_HEAP_TYPE_DEFAULT, color_bytes,
                                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                 D3D12_RESOURCE_STATE_COMMON);
    ID3D12Resource* depth_uav = CreateGpuBuffer(dev, D3D12_HEAP_TYPE_DEFAULT, depth_bytes,
                                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_COMMON);
    ID3D12Resource* stats_uav = CreateGpuBuffer(dev, D3D12_HEAP_TYPE_DEFAULT, kStatsBytes,
                                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_COMMON);
    ID3D12Resource* output_readback = CreateGpuBuffer(dev, D3D12_HEAP_TYPE_READBACK, color_bytes,
                                                      D3D12_RESOURCE_FLAG_NONE,
                                                      D3D12_RESOURCE_STATE_COMMON);
    ID3D12Resource* depth_readback = CreateGpuBuffer(dev, D3D12_HEAP_TYPE_READBACK, depth_bytes,
                                                     D3D12_RESOURCE_FLAG_NONE,
                                                     D3D12_RESOURCE_STATE_COMMON);
    ID3D12Resource* stats_readback = CreateGpuBuffer(dev, D3D12_HEAP_TYPE_READBACK, kStatsBytes,
                                                     D3D12_RESOURCE_FLAG_NONE,
                                                     D3D12_RESOURCE_STATE_COMMON);

    auto cleanup = [&]() {
        if (stats_readback) stats_readback->Release();
        if (depth_readback) depth_readback->Release();
        if (output_readback) output_readback->Release();
        if (stats_uav) stats_uav->Release();
        if (depth_uav) depth_uav->Release();
        if (output_uav) output_uav->Release();
        if (stats_zero) stats_zero->Release();
        if (transparency_buf) transparency_buf->Release();
        if (reactive_buf) reactive_buf->Release();
        if (motion_buf) motion_buf->Release();
        if (history_depth_buf) history_depth_buf->Release();
        if (depth_buf) depth_buf->Release();
        if (history_buf) history_buf->Release();
        if (current_buf) current_buf->Release();
    };
    if (!current_buf || !history_buf || !depth_buf || !history_depth_buf || !motion_buf ||
        !reactive_buf || !transparency_buf || !stats_zero || !output_uav || !depth_uav ||
        !stats_uav || !output_readback || !depth_readback || !stats_readback) {
        cleanup();
        return false;
    }

    GpuSubmission submission;
    if (!submission.Create(dev, pipeline.pso)) {
        cleanup();
        return false;
    }

    uint32_t rc_vals[16]{};
    rc_vals[0] = rw;
    rc_vals[1] = rh;
    rc_vals[2] = uw;
    rc_vals[3] = uh;
    std::memcpy(&rc_vals[4], &in.jitter_x, 4);
    std::memcpy(&rc_vals[5], &in.jitter_y, 4);
    std::memcpy(&rc_vals[6], &in.mv_scale_x, 4);
    std::memcpy(&rc_vals[7], &in.mv_scale_y, 4);
    rc_vals[8] = (in.reset != 0u || !use_history) ? 1u : 0u;
    rc_vals[9] = in.reactive ? 1u : 0u;
    rc_vals[10] = use_history ? history.samples : 0u;
    rc_vals[11] = ffx::kMaxHistorySamples;
    rc_vals[12] = in.transparency ? 1u : 0u;

    ID3D12GraphicsCommandList* cl = submission.list;
    D3D12_RESOURCE_BARRIER begin[6]{};
    ID3D12Resource* begin_targets[6] = {output_uav,      depth_uav,      stats_uav,
                                        output_readback, depth_readback, stats_readback};
    const D3D12_RESOURCE_STATES begin_states[6] = {D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                   D3D12_RESOURCE_STATE_COPY_DEST,
                                                   D3D12_RESOURCE_STATE_COPY_DEST,
                                                   D3D12_RESOURCE_STATE_COPY_DEST,
                                                   D3D12_RESOURCE_STATE_COPY_DEST};
    for (int i = 0; i < 6; ++i) {
        begin[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        begin[i].Transition.pResource = begin_targets[i];
        begin[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        begin[i].Transition.StateAfter = begin_states[i];
        begin[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    cl->ResourceBarrier(6, begin);

    // The counters start at zero: a copy zeroes them before the dispatch.
    cl->CopyBufferRegion(stats_uav, 0, stats_zero, 0, kStatsBytes);
    D3D12_RESOURCE_BARRIER stats_to_uav{};
    stats_to_uav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    stats_to_uav.Transition.pResource = stats_uav;
    stats_to_uav.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    stats_to_uav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    stats_to_uav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1, &stats_to_uav);

    cl->SetComputeRootSignature(pipeline.root);
    cl->SetComputeRoot32BitConstants(0, 16, rc_vals, 0);
    cl->SetComputeRootShaderResourceView(1, current_buf->GetGPUVirtualAddress());
    cl->SetComputeRootShaderResourceView(2, history_buf->GetGPUVirtualAddress());
    cl->SetComputeRootShaderResourceView(3, depth_buf->GetGPUVirtualAddress());
    cl->SetComputeRootShaderResourceView(4, history_depth_buf->GetGPUVirtualAddress());
    cl->SetComputeRootShaderResourceView(5, motion_buf->GetGPUVirtualAddress());
    cl->SetComputeRootShaderResourceView(6, reactive_buf->GetGPUVirtualAddress());
    cl->SetComputeRootShaderResourceView(7, transparency_buf->GetGPUVirtualAddress());
    cl->SetComputeRootUnorderedAccessView(8, output_uav->GetGPUVirtualAddress());
    cl->SetComputeRootUnorderedAccessView(9, depth_uav->GetGPUVirtualAddress());
    cl->SetComputeRootUnorderedAccessView(10, stats_uav->GetGPUVirtualAddress());
    cl->Dispatch((uw + 7u) / 8u, (uh + 7u) / 8u, 1u);

    D3D12_RESOURCE_BARRIER barriers[3]{};
    ID3D12Resource* targets[3] = {output_uav, depth_uav, stats_uav};
    for (int i = 0; i < 3; ++i) {
        barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[i].Transition.pResource = targets[i];
        barriers[i].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barriers[i].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barriers[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    cl->ResourceBarrier(3, barriers);
    cl->CopyResource(output_readback, output_uav);
    cl->CopyResource(depth_readback, depth_uav);
    cl->CopyResource(stats_readback, stats_uav);

    if (!submission.ExecuteAndWait()) {
        cleanup();
        return false;
    }

    void* mapped = nullptr;
    const D3D12_RANGE empty{0, 0};
    out.color.assign(static_cast<size_t>(color_bytes), 0);
    out.depth.assign(static_cast<size_t>(rw) * rh, 1.0f);
    const D3D12_RANGE color_range{0, static_cast<SIZE_T>(color_bytes)};
    if (FAILED(output_readback->Map(0, &color_range, &mapped)) || !mapped) {
        cleanup();
        return false;
    }
    std::memcpy(out.color.data(), mapped, static_cast<size_t>(color_bytes));
    output_readback->Unmap(0, &empty);

    const D3D12_RANGE depth_range{0, static_cast<SIZE_T>(depth_bytes)};
    if (FAILED(depth_readback->Map(0, &depth_range, &mapped)) || !mapped) {
        cleanup();
        return false;
    }
    std::memcpy(out.depth.data(), mapped, static_cast<size_t>(depth_bytes));
    depth_readback->Unmap(0, &empty);

    uint32_t counters[4] = {0, 0, 0, 0};
    const D3D12_RANGE stats_range{0, static_cast<SIZE_T>(kStatsBytes)};
    if (FAILED(stats_readback->Map(0, &stats_range, &mapped)) || !mapped) {
        cleanup();
        return false;
    }
    std::memcpy(counters, mapped, sizeof(counters));
    stats_readback->Unmap(0, &empty);

    out.disocclusion = counters[0];
    out.reactive = counters[1];
    out.reprojected = counters[2];
    cleanup();
    return true;
}

// The device a context dispatches on, created once per context when the title
// asked for GPU compute and supplied no device of its own.
ID3D12Device* AcquireDevice(FfxUpscalerContextState& state) {
    if (state.device) return state.device;
    if ((state.flags & FFX_UPSCALE_ENABLE_GPU_COMPUTE) == 0) return nullptr;
    auto backend = std::make_unique<blackwall::D3D12Backend>();
    if (!backend->Initialize(true, false).ok()) return nullptr;
    state.device = static_cast<ID3D12Device*>(backend->NativeDevice());
    if (!state.device) return nullptr;
    state.owned_backend = std::move(backend);
    return state.device;
}
#endif  // _WIN32

// The temporal dispatch's planes, bound onto a frame hook chain: the colour,
// the depth and the motion vectors at render resolution, the upscaled output at
// upscale resolution. A plane that cannot be bound (a null buffer, an extent of
// zero) refuses the dispatch whole, before any pass runs.
bool BindTemporalDispatchResources(blackwall::gpu::FrameHookChain& chain,
                                   const ffxDispatchDescUpscaleTemporal& d) {
    using blackwall::gpu::FrameResource;
    using blackwall::gpu::FrameResourceKind;
    const auto bind = [&chain](const void* object, uint32_t width, uint32_t height,
                               FrameResourceKind kind) {
        FrameResource resource{};
        resource.object = const_cast<void*>(object);
        resource.width = width;
        resource.height = height;
        resource.kind = kind;
        return chain.Bind(resource);
    };
    bool ok = bind(d.colorRgba8, d.renderWidth, d.renderHeight, FrameResourceKind::Color);
    ok = bind(d.depth, d.renderWidth, d.renderHeight, FrameResourceKind::Depth) && ok;
    ok = bind(d.motionVectors, d.renderWidth, d.renderHeight,
              FrameResourceKind::MotionVectors) && ok;
    ok = bind(d.outputRgba8, d.upscaleWidth, d.upscaleHeight, FrameResourceKind::Output) && ok;
    return ok;
}

// The temporal upscale itself, run as the chain's Upscale hook. The bound
// planes are checked against the dispatch's own dimensions first, so a hook
// that was handed the wrong plane fails here rather than upscales into it.
bool DispatchTemporalFrame(FfxUpscalerContextState& state,
                           const ffxDispatchDescUpscaleTemporal& d,
                           const blackwall::gpu::FramePassInputs& inputs) {
    if (!inputs.color || !inputs.depth || !inputs.motion_vectors || !inputs.output) {
        return false;
    }
    if (inputs.color->width != d.renderWidth || inputs.color->height != d.renderHeight ||
        inputs.depth->width != d.renderWidth || inputs.depth->height != d.renderHeight ||
        inputs.motion_vectors->width != d.renderWidth ||
        inputs.motion_vectors->height != d.renderHeight ||
        inputs.output->width != d.upscaleWidth || inputs.output->height != d.upscaleHeight) {
        return false;
    }
    if (inputs.color->object != d.colorRgba8 || inputs.depth->object != d.depth ||
        inputs.motion_vectors->object != d.motionVectors ||
        inputs.output->object != d.outputRgba8) {
        return false;
    }
    // The HUD plane never reaches this pass: a temporal upscale that smeared
    // the UI along with the frame is the defect the hook interface exists to
    // make unreachable.
    if (inputs.hud != nullptr) return false;

    std::lock_guard<std::mutex> lock(state.mutex);
    ++state.dispatch_count;

    const uint32_t uw = d.upscaleWidth;
    const uint32_t uh = d.upscaleHeight;
    const size_t color_bytes = static_cast<size_t>(uw) * uh * 4ull;

    std::vector<uint8_t> current(color_bytes, 0);
    SpatialUpscaleCpu(d.colorRgba8, d.renderWidth, d.renderHeight, uw, uh, d.jitterOffsetX,
                      d.jitterOffsetY, current.data());

    ffx::TemporalInput in;
    in.color_rgba8 = d.colorRgba8;
    in.depth = d.depth;
    in.motion_vectors = d.motionVectors;
    in.reactive = d.reactive;
    in.transparency = d.transparency;
    in.render_w = d.renderWidth;
    in.render_h = d.renderHeight;
    in.upscale_w = uw;
    in.upscale_h = uh;
    in.jitter_x = d.jitterOffsetX;
    in.jitter_y = d.jitterOffsetY;
    in.mv_scale_x = d.motionVectorScaleX != 0.0f ? d.motionVectorScaleX : 1.0f;
    in.mv_scale_y = d.motionVectorScaleY != 0.0f ? d.motionVectorScaleY : 1.0f;
    in.reset = d.reset;

    std::vector<uint8_t> accumulated(color_bytes, 0);
    in.output_rgba8 = accumulated.data();

    bool gpu_done = false;
#if defined(_WIN32)
    {
        std::lock_guard<std::mutex> gpu_lock(g_gpu_mutex);
        ID3D12Device* device = AcquireDevice(state);
        if (device) {
            const bool use_history = state.history.valid &&
                                     state.history.color.size() == color_bytes &&
                                     state.history.depth.size() ==
                                         static_cast<size_t>(d.renderWidth) * d.renderHeight;
            GpuTemporalResult result;
            if (RunGpuTemporal(device, in, current, state.history, use_history, result)) {
                const uint32_t previous_samples = state.history.samples;
                const bool reset = d.reset != 0 || !use_history;
                accumulated = std::move(result.color);
                state.history.color = accumulated;
                state.history.depth = std::move(result.depth);
                state.history.upscale_w = uw;
                state.history.upscale_h = uh;
                state.history.render_w = d.renderWidth;
                state.history.render_h = d.renderHeight;
                state.history.valid = true;
                state.history.samples =
                    (reset || result.reprojected == 0u)
                        ? 1u
                        : std::min(previous_samples + 1u, ffx::kMaxHistorySamples);
                ++state.temporal_stats.frames_dispatched;
                if (reset) ++state.temporal_stats.history_resets;
                state.temporal_stats.history_samples = state.history.samples;
                state.temporal_stats.disocclusion_pixels = result.disocclusion;
                state.temporal_stats.reactive_pixels = result.reactive;
                state.temporal_stats.reprojected_pixels = result.reprojected;
                ++state.temporal_stats.gpu_dispatches;
                gpu_done = true;
            }
        }
    }
#endif
    if (!gpu_done) {
        ffx::AccumulateCpu(in, current, state.history, state.temporal_stats);
    }

    const bool sharpen = (d.enableSharpening != 0) || state.enable_sharpening ||
                         (d.sharpness > 0.0f);
    const float sharpness = d.sharpness > 0.0f ? d.sharpness : state.sharpness;
    if (sharpen) {
        // The sharpen reads the unsharpened accumulation, so it writes into its
        // own image and the result is what leaves the pass.
        std::vector<uint8_t> sharpened(color_bytes, 0);
        ApplyRcas(accumulated.data(), sharpened.data(), uw, uh, sharpness);
        accumulated = std::move(sharpened);
    }
    std::memcpy(d.outputRgba8, accumulated.data(), color_bytes);

    if (d.outFrameHash) {
        *d.outFrameHash = Fnv1aBytes(d.outputRgba8, color_bytes);
    }
    return true;
}

// The temporal dispatch: the title's planes are bound onto the frame hook chain
// and the upscale runs as the chain's Upscale hook, so a host that registers its
// own hooks on the same chain sees the same planes the provider does, and a
// plane the chain cannot bind refuses the dispatch before any pass runs.
ffxReturnCode_t DispatchTemporal(FfxUpscalerContextState& state,
                                 const ffxDispatchDescUpscaleTemporal* d) {
    if (!d->colorRgba8 || !d->outputRgba8 || !d->depth || !d->motionVectors) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    if (d->renderWidth == 0 || d->renderHeight == 0 || d->upscaleWidth == 0 ||
        d->upscaleHeight == 0) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    if (d->renderWidth > state.max_render_w || d->renderHeight > state.max_render_h ||
        d->upscaleWidth > state.max_upscale_w || d->upscaleHeight > state.max_upscale_h) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    blackwall::gpu::FrameHookChain chain;
    if (!BindTemporalDispatchResources(chain, *d)) return FFX_API_RETURN_ERROR_PARAMETER;
    chain.AddHook(blackwall::gpu::FramePassKind::Upscale,
                  [&state, d](const blackwall::gpu::FramePassInputs& inputs) {
                      return DispatchTemporalFrame(state, *d, inputs);
                  });
    return chain.Run(blackwall::gpu::FramePassKind::Upscale) ? FFX_API_RETURN_OK
                                                             : FFX_API_RETURN_ERROR_PARAMETER;
}

std::shared_ptr<FfxUpscalerContextState> FindContext(void* handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_contexts.find(handle);
    return it == g_contexts.end() ? nullptr : it->second;
}

#if defined(_WIN32)
void ReleaseContextDevice(FfxUpscalerContextState& state) {
    if (state.device && !state.owned_backend) state.device->Release();
    state.device = nullptr;
    state.owned_backend.reset();
}
#endif

ffxReturnCode_t CreateContextImpl(ffxContext* context, ffxApiHeader* desc, uint32_t fsr_major) {
    if (!context || !desc || desc->type != FFX_API_DESC_TYPE_UPSCALE_CREATE) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    const auto* cd = reinterpret_cast<const ffxCreateContextDescUpscale*>(desc);
    if (cd->maxRenderWidth == 0 || cd->maxRenderHeight == 0 || cd->maxUpscaleWidth == 0 ||
        cd->maxUpscaleHeight == 0) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    auto state = std::make_shared<FfxUpscalerContextState>();
    state->flags = cd->flags;
    state->max_render_w = cd->maxRenderWidth;
    state->max_render_h = cd->maxRenderHeight;
    state->max_upscale_w = cd->maxUpscaleWidth;
    state->max_upscale_h = cd->maxUpscaleHeight;
    state->fsr_major = fsr_major;
#if defined(_WIN32)
    for (const ffxApiHeader* ext = desc->pNext; ext; ext = ext->pNext) {
        if (ext->type != FFX_API_DESC_TYPE_CREATE_BACKEND_DX12) continue;
        auto* backend = reinterpret_cast<const ffxCreateBackendDX12Desc*>(ext);
        if (!backend->device) continue;
        auto* device = static_cast<ID3D12Device*>(backend->device);
        // A create description may repeat the backend extension; taking the
        // reference again for a device the context already holds would leak it
        // on release, and replacing a different one has to drop the old.
        if (device == state->device) continue;
        device->AddRef();
        if (state->device) state->device->Release();
        state->device = device;
    }
#endif
    void* raw = state.get();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_contexts[raw] = std::move(state);
    }
    *context = raw;
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t DestroyContextImpl(ffxContext* context) {
    if (!context || !*context) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    std::shared_ptr<FfxUpscalerContextState> state;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_contexts.find(*context);
        if (it == g_contexts.end()) return FFX_API_RETURN_ERROR_PARAMETER;
        state = it->second;
        g_contexts.erase(it);
    }
#if defined(_WIN32)
    ReleaseContextDevice(*state);
#endif
    *context = nullptr;
    return FFX_API_RETURN_OK;
}

}  // namespace

extern "C" {

ffxReturnCode_t ffxUpscalerCreateContext(ffxContext* context, ffxApiHeader* desc) {
    return CreateContextImpl(context, desc, 0);
}

ffxReturnCode_t ffxUpscalerDestroyContext(ffxContext* context) {
    return DestroyContextImpl(context);
}

ffxReturnCode_t ffxUpscalerSwapDevice(ffxContext* context, void* device) {
    if (!context || !*context || !device) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    auto state = FindContext(*context);
    if (!state) return FFX_API_RETURN_ERROR_PARAMETER;
    std::lock_guard<std::mutex> lock(state->mutex);
#if defined(_WIN32)
    auto* next = static_cast<ID3D12Device*>(device);
    next->AddRef();
    ReleaseContextDevice(*state);
    state->device = next;
#endif
    return FFX_API_RETURN_OK;
}


ffxReturnCode_t ffxUpscalerConfigure(ffxContext* context, const ffxApiHeader* desc) {
    if (!context || !*context || !desc) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    auto state = FindContext(*context);
    if (!state) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    if (desc->type == FFX_API_DESC_TYPE_UPSCALE_CONFIGURE) {
        const auto* cfg = reinterpret_cast<const ffxConfigureDescUpscale*>(desc);
        std::lock_guard<std::mutex> lock(state->mutex);
        state->sharpness = std::clamp(cfg->sharpness, 0.0f, 1.0f);
        state->enable_sharpening = (cfg->enableSharpening != 0);
        return FFX_API_RETURN_OK;
    }
    return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

ffxReturnCode_t ffxUpscalerQuery(ffxContext* context, ffxApiHeader* desc) {
    if (!desc) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    switch (desc->type) {
        case FFX_API_DESC_TYPE_GET_PROVIDER_VERSION: {
            auto* q = reinterpret_cast<ffxQueryDescGetProviderVersion*>(desc);
            q->versionId = 0x00030102ull;  // FSR 3.1.2 HLE
            q->versionName = "Blackwall FidelityFX Upscaler 3.1.2-HLE";
            return FFX_API_RETURN_OK;
        }
        case FFX_API_DESC_TYPE_UPSCALE_GET_UPSCALERATIO: {
            auto* q = reinterpret_cast<ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode*>(desc);
            if (!q->pOutUpscaleRatio) return FFX_API_RETURN_ERROR_PARAMETER;
            *q->pOutUpscaleRatio = QualityModeToRatio(q->qualityMode);
            return FFX_API_RETURN_OK;
        }
        case FFX_API_DESC_TYPE_UPSCALE_GET_RENDERRESOLUTION: {
            auto* q = reinterpret_cast<ffxQueryDescUpscaleGetRenderResolutionFromQualityMode*>(desc);
            if (!q->pOutRenderWidth || !q->pOutRenderHeight ||
                q->displayWidth == 0 || q->displayHeight == 0) {
                return FFX_API_RETURN_ERROR_PARAMETER;
            }
            const float ratio = QualityModeToRatio(q->qualityMode);
            *q->pOutRenderWidth = std::max(1u, static_cast<uint32_t>(std::round(q->displayWidth / ratio)));
            *q->pOutRenderHeight = std::max(1u, static_cast<uint32_t>(std::round(q->displayHeight / ratio)));
            return FFX_API_RETURN_OK;
        }
        case FFX_API_DESC_TYPE_UPSCALE_GET_JITTER_PHASE_COUNT: {
            auto* q = reinterpret_cast<ffxQueryDescUpscaleGetJitterPhaseCount*>(desc);
            if (!q->pOutPhaseCount || q->renderWidth <= 0 || q->displayWidth <= 0) {
                return FFX_API_RETURN_ERROR_PARAMETER;
            }
            *q->pOutPhaseCount = JitterPhaseCount(q->renderWidth, q->displayWidth);
            return FFX_API_RETURN_OK;
        }
        case FFX_API_DESC_TYPE_UPSCALE_GET_JITTER_OFFSET: {
            auto* q = reinterpret_cast<ffxQueryDescUpscaleGetJitterOffset*>(desc);
            if (!q->pOutX || !q->pOutY || q->phaseCount <= 0) {
                return FFX_API_RETURN_ERROR_PARAMETER;
            }
            JitterOffset(q->index, q->phaseCount, q->pOutX, q->pOutY);
            return FFX_API_RETURN_OK;
        }
        case FFX_API_DESC_TYPE_UPSCALE_TEMPORAL_STATS: {
            if (!context || !*context) return FFX_API_RETURN_ERROR_PARAMETER;
            auto state = FindContext(*context);
            if (!state) return FFX_API_RETURN_ERROR_PARAMETER;
            auto* q = reinterpret_cast<ffxQueryDescUpscaleTemporalStats*>(desc);
            std::lock_guard<std::mutex> lock(state->mutex);
            const ffx::TemporalStats& stats = state->temporal_stats;
            if (q->pOutFramesDispatched) *q->pOutFramesDispatched = stats.frames_dispatched;
            if (q->pOutHistorySamples) *q->pOutHistorySamples = stats.history_samples;
            if (q->pOutMaxHistorySamples) *q->pOutMaxHistorySamples = ffx::kMaxHistorySamples;
            if (q->pOutHistoryResets) *q->pOutHistoryResets = stats.history_resets;
            if (q->pOutDisocclusionPixels) *q->pOutDisocclusionPixels = stats.disocclusion_pixels;
            if (q->pOutReactivePixels) *q->pOutReactivePixels = stats.reactive_pixels;
            if (q->pOutReprojectedPixels) *q->pOutReprojectedPixels = stats.reprojected_pixels;
            if (q->pOutGpuDispatches) *q->pOutGpuDispatches = stats.gpu_dispatches;
            return FFX_API_RETURN_OK;
        }
        default:
            return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
}

// The DX12 dispatch's planes, bound onto a frame hook chain: the render image
// and the upscale image are the title's own ID3D12Resource buffers, held with
// the state and the byte offset the dispatch names.
bool BindDx12DispatchResources(blackwall::gpu::FrameHookChain& chain,
                               const ffxDispatchDescUpscaleDx12& d) {
    using blackwall::gpu::FrameResource;
    using blackwall::gpu::FrameResourceKind;
    FrameResource color{};
    color.object = d.color;
    color.width = d.renderWidth;
    color.height = d.renderHeight;
    color.state = d.colorState;
    color.offset = d.colorOffset;
    color.kind = FrameResourceKind::Color;
    FrameResource output{};
    output.object = d.output;
    output.width = d.upscaleWidth;
    output.height = d.upscaleHeight;
    output.state = d.outputState;
    output.offset = d.outputOffset;
    output.kind = FrameResourceKind::Output;
    return chain.Bind(color) && chain.Bind(output);
}

// The DX12 spatial upscale, run as the chain's Upscale hook. The bound planes
// are checked against the dispatch's own resources first, so a hook that was
// handed the wrong plane fails here rather than records into it.
bool DispatchDx12Frame(FfxUpscalerContextState& state, const ffxDispatchDescUpscaleDx12& d,
                       const blackwall::gpu::FramePassInputs& inputs) {
    if (!inputs.color || !inputs.output) return false;
    if (inputs.color->object != d.color || inputs.output->object != d.output ||
        inputs.color->state != d.colorState || inputs.output->state != d.outputState ||
        inputs.color->offset != d.colorOffset || inputs.output->offset != d.outputOffset) {
        return false;
    }
    // The HUD plane never reaches this pass: a spatial upscale runs over the
    // HUD-less backbuffer, and the UI is composited after the frame is finished.
    if (inputs.hud != nullptr) return false;

    bool enable_sharpening = d.enableSharpening != 0;
    float sharpness = d.sharpness;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        ++state.dispatch_count;
        if (state.enable_sharpening) {
            enable_sharpening = true;
            sharpness = state.sharpness;
        }
    }
#if defined(_WIN32)
    {
        std::lock_guard<std::mutex> gpu_lock(g_gpu_mutex);
        ID3D12Device* device = AcquireDevice(state);
        if (!device) return false;
        const bool recorded =
            d.commandList != nullptr
                ? RecordDx12Spatial(device, d.commandList, d.color, d.colorState,
                                    static_cast<int64_t>(d.colorOffset), d.output,
                                    d.outputState, static_cast<int64_t>(d.outputOffset),
                                    d.renderWidth, d.renderHeight, d.upscaleWidth,
                                    d.upscaleHeight, d.jitterOffsetX, d.jitterOffsetY,
                                    enable_sharpening, sharpness)
                : RunDx12Spatial(device, d.color, d.colorState,
                                 static_cast<int64_t>(d.colorOffset), d.output, d.outputState,
                                 static_cast<int64_t>(d.outputOffset), d.renderWidth,
                                 d.renderHeight, d.upscaleWidth, d.upscaleHeight,
                                 d.jitterOffsetX, d.jitterOffsetY, enable_sharpening, sharpness);
        if (!recorded) return false;
        std::lock_guard<std::mutex> lock(state.mutex);
        ++state.temporal_stats.gpu_dispatches;
        return true;
    }
#else
    (void)enable_sharpening;
    (void)sharpness;
    return false;
#endif
}

// The DX12 dispatch: the title's own resources and its own command list, bound
// through the frame hook chain like the temporal dispatch.
ffxReturnCode_t DispatchDx12(FfxUpscalerContextState& state, const ffxDispatchDescUpscaleDx12* d) {
    if (!d->color || !d->output) return FFX_API_RETURN_ERROR_PARAMETER;
    if (d->renderWidth == 0 || d->renderHeight == 0 || d->upscaleWidth == 0 ||
        d->upscaleHeight == 0) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    if (d->renderWidth > state.max_render_w || d->renderHeight > state.max_render_h ||
        d->upscaleWidth > state.max_upscale_w || d->upscaleHeight > state.max_upscale_h) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    blackwall::gpu::FrameHookChain chain;
    if (!BindDx12DispatchResources(chain, *d)) return FFX_API_RETURN_ERROR_PARAMETER;
#if defined(_WIN32)
    chain.AddHook(blackwall::gpu::FramePassKind::Upscale,
                  [&state, d](const blackwall::gpu::FramePassInputs& inputs) {
                      return DispatchDx12Frame(state, *d, inputs);
                  });
#endif
    return chain.Run(blackwall::gpu::FramePassKind::Upscale) ? FFX_API_RETURN_OK
                                                             : FFX_API_RETURN_ERROR_PARAMETER;
}

ffxReturnCode_t ffxUpscalerDispatch(ffxContext* context, const ffxApiHeader* desc) {
    if (!context || !*context || !desc) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    if (desc->type == FFX_API_DESC_TYPE_UPSCALE_DISPATCH_DX12) {
        auto state = FindContext(*context);
        if (!state) return FFX_API_RETURN_ERROR_PARAMETER;
        return DispatchDx12(*state, reinterpret_cast<const ffxDispatchDescUpscaleDx12*>(desc));
    }
    if (desc->type == FFX_API_DESC_TYPE_UPSCALE_DISPATCH_TEMPORAL) {
        auto state = FindContext(*context);
        if (!state) return FFX_API_RETURN_ERROR_PARAMETER;
        return DispatchTemporal(*state, reinterpret_cast<const ffxDispatchDescUpscaleTemporal*>(desc));
    }
    if (desc->type != FFX_API_DESC_TYPE_UPSCALE_DISPATCH) {
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
    const auto* d = reinterpret_cast<const ffxDispatchDescUpscale*>(desc);
    if (!d->colorRgba8 || !d->outputRgba8 ||
        d->renderWidth == 0 || d->renderHeight == 0 ||
        d->upscaleWidth == 0 || d->upscaleHeight == 0) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    auto state = FindContext(*context);
    if (!state) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    bool enable_sharpening = false;
    float sharpness = 0.0f;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        ++state->dispatch_count;
        enable_sharpening = state->enable_sharpening;
        sharpness = state->sharpness;
    }

#if defined(_WIN32)
    {
        std::lock_guard<std::mutex> gpu_lock(g_gpu_mutex);
        ID3D12Device* device = AcquireDevice(*state);
        if (device && RunGpuSpatial(device, d->colorRgba8, d->renderWidth, d->renderHeight,
                                    d->upscaleWidth, d->upscaleHeight, d->jitterOffsetX,
                                    d->jitterOffsetY, enable_sharpening, sharpness,
                                    d->outputRgba8)) {
            if (d->outFrameHash) {
                *d->outFrameHash = Fnv1aBytes(
                    d->outputRgba8,
                    static_cast<size_t>(d->upscaleWidth) * d->upscaleHeight * 4ull);
            }
            return FFX_API_RETURN_OK;
        }
    }
#endif

    const size_t color_bytes = static_cast<size_t>(d->upscaleWidth) * d->upscaleHeight * 4ull;
    SpatialUpscaleCpu(d->colorRgba8, d->renderWidth, d->renderHeight, d->upscaleWidth,
                      d->upscaleHeight, d->jitterOffsetX, d->jitterOffsetY, d->outputRgba8);
    if (enable_sharpening && sharpness > 0.0f) {
        // Out of place: the sharpen reads the upscaled image while it writes
        // the sharpened one, then the result is copied back over the caller's.
        std::vector<uint8_t> sharpened(color_bytes, 0);
        ApplyRcas(d->outputRgba8, sharpened.data(), d->upscaleWidth, d->upscaleHeight, sharpness);
        std::memcpy(d->outputRgba8, sharpened.data(), color_bytes);
    }
    if (d->outFrameHash) {
        *d->outFrameHash = Fnv1aBytes(d->outputRgba8, color_bytes);
    }
    return FFX_API_RETURN_OK;
}

// ---------------------------------------------------------------------------
// FSR 2 provider entries
// ---------------------------------------------------------------------------

ffxReturnCode_t ffxFsr2GetUpscaleRatioFromQualityMode(uint32_t qualityMode,
                                                      float* pOutUpscaleRatio) {
    if (!pOutUpscaleRatio) return FFX_API_RETURN_ERROR_PARAMETER;
    *pOutUpscaleRatio = QualityModeToRatio(qualityMode);
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxFsr2GetRenderResolutionFromQualityMode(uint32_t displayWidth,
                                                          uint32_t displayHeight,
                                                          uint32_t qualityMode,
                                                          uint32_t* pOutRenderWidth,
                                                          uint32_t* pOutRenderHeight) {
    if (!pOutRenderWidth || !pOutRenderHeight || displayWidth == 0 || displayHeight == 0) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    const float ratio = QualityModeToRatio(qualityMode);
    *pOutRenderWidth = std::max(1u, static_cast<uint32_t>(std::round(displayWidth / ratio)));
    *pOutRenderHeight = std::max(1u, static_cast<uint32_t>(std::round(displayHeight / ratio)));
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxFsr2GetJitterPhaseCount(int32_t renderWidth, int32_t displayWidth,
                                           int32_t* pOutPhaseCount) {
    if (!pOutPhaseCount || renderWidth <= 0 || displayWidth <= 0) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    *pOutPhaseCount = JitterPhaseCount(renderWidth, displayWidth);
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxFsr2GetJitterOffset(int32_t index, int32_t phaseCount, float* pOutX,
                                       float* pOutY) {
    if (!pOutX || !pOutY || phaseCount <= 0) return FFX_API_RETURN_ERROR_PARAMETER;
    JitterOffset(index, phaseCount, pOutX, pOutY);
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxFsr2ContextCreate(ffxContext* context, const ffxApiHeader* desc) {
    return CreateContextImpl(context, const_cast<ffxApiHeader*>(desc), 2);
}

ffxReturnCode_t ffxFsr2ContextDestroy(ffxContext* context) {
    return DestroyContextImpl(context);
}

ffxReturnCode_t ffxFsr2ContextDispatch(ffxContext* context, const ffxApiHeader* desc) {
    if (!context || !*context || !desc || desc->type != FFX_API_DESC_TYPE_UPSCALE_DISPATCH_TEMPORAL) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    auto state = FindContext(*context);
    if (!state || state->fsr_major != 2) return FFX_API_RETURN_ERROR_PARAMETER;
    return DispatchTemporal(*state, reinterpret_cast<const ffxDispatchDescUpscaleTemporal*>(desc));
}

// ---------------------------------------------------------------------------
// FSR 3 provider entries
// ---------------------------------------------------------------------------

ffxReturnCode_t ffxFsr3GetJitterPhaseCount(int32_t renderWidth, int32_t displayWidth,
                                           int32_t* pOutPhaseCount) {
    if (!pOutPhaseCount || renderWidth <= 0 || displayWidth <= 0) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    *pOutPhaseCount = JitterPhaseCount(renderWidth, displayWidth);
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxFsr3ContextCreate(ffxContext* context, const ffxApiHeader* desc) {
    return CreateContextImpl(context, const_cast<ffxApiHeader*>(desc), 3);
}

ffxReturnCode_t ffxFsr3ContextDestroy(ffxContext* context) {
    return DestroyContextImpl(context);
}

ffxReturnCode_t ffxFsr3ContextDispatch(ffxContext* context, const ffxApiHeader* desc) {
    if (!context || !*context || !desc || desc->type != FFX_API_DESC_TYPE_UPSCALE_DISPATCH_TEMPORAL) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    auto state = FindContext(*context);
    if (!state || state->fsr_major != 3) return FFX_API_RETURN_ERROR_PARAMETER;
    return DispatchTemporal(*state, reinterpret_cast<const ffxDispatchDescUpscaleTemporal*>(desc));
}

}  // extern "C"
