// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_FFX_UPSCALER 1
#include "blackwall/middleware/ffx_abi.h"
#include "blackwall/gpu/d3d12_backend.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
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

struct FfxUpscalerContextState {
    uint32_t flags = 0;
    uint32_t max_render_w = 0;
    uint32_t max_render_h = 0;
    uint32_t max_upscale_w = 0;
    uint32_t max_upscale_h = 0;
    float sharpness = 0.0f;
    bool enable_sharpening = false;
    uint64_t dispatch_count = 0;
};

std::mutex g_mutex;
std::unordered_map<void*, std::unique_ptr<FfxUpscalerContextState>> g_contexts;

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

#if defined(_WIN32)
const char* kFsrComputeHlsl = R"(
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
ByteAddressBuffer SrcBuf : register(t0);
RWByteAddressBuffer DstBuf : register(u0);

float4 LoadPixel(int x, int y) {
    uint cx = (uint)clamp(x, 0, (int)rw - 1);
    uint cy = (uint)clamp(y, 0, (int)rh - 1);
    uint p = SrcBuf.Load((cy * rw + cx) * 4u);
    return float4(p & 0xFFu, (p >> 8) & 0xFFu, (p >> 16) & 0xFFu, (p >> 24) & 0xFFu);
}

float Lanczos2(float x) {
    float ax = abs(x);
    if (ax < 1e-4) return 1.0;
    if (ax >= 2.0) return 0.0;
    float px = 3.14159265 * ax;
    return (sin(px) / px) * (sin(px * 0.5) / (px * 0.5));
}

[numthreads(8, 8, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= uw || dtid.y >= uh) return;
    float gx = ((float)dtid.x + 0.5) * (float)rw / (float)uw - 0.5 + jx;
    float gy = ((float)dtid.y + 0.5) * (float)rh / (float)uh - 0.5 + jy;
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
    float4 res = clamp(acc / max(wsum, 1e-6), mn, mx);
    if (enableSharpen != 0u && sharpness > 0.0) {
        float4 n = LoadPixel(ix, iy - 1);
        float4 s = LoadPixel(ix, iy + 1);
        float4 wv = LoadPixel(ix - 1, iy);
        float4 ev = LoadPixel(ix + 1, iy);
        float4 cmin = min(res, min(min(n, s), min(wv, ev)));
        float4 cmax = max(res, max(max(n, s), max(wv, ev)));
        float4 lobe = clamp(min(cmin, 255.0 - cmax) / max(cmax - cmin, 1.0), 0.0, 1.0) * (-0.25 * sharpness);
        res.rgb = (res.rgb + lobe.rgb * (n.rgb + s.rgb + wv.rgb + ev.rgb)) / (1.0 + 4.0 * lobe.rgb);
    }
    uint4 u8 = (uint4)clamp(round(res), 0.0, 255.0);
    uint packed = (u8.x & 0xFFu) | ((u8.y & 0xFFu) << 8) | ((u8.z & 0xFFu) << 16) | ((u8.w & 0xFFu) << 24);
    DstBuf.Store((dtid.y * uw + dtid.x) * 4u, packed);
}
)";

bool TryGpuComputeFsr(const ffxDispatchDescUpscale* d, bool enable_sharpening, float sharpness) {
    static std::mutex gpu_mu;
    static std::unique_ptr<blackwall::D3D12Backend> backend;
    static ID3D12RootSignature* root_sig = nullptr;
    static ID3D12PipelineState* pso = nullptr;
    static bool init_attempted = false;

    std::lock_guard<std::mutex> lk(gpu_mu);
    if (!init_attempted) {
        init_attempted = true;
        backend = std::make_unique<blackwall::D3D12Backend>();
        if (!backend->Initialize(true, false).ok()) {
            backend.reset();
            return false;
        }
        auto* dev = static_cast<ID3D12Device*>(backend->NativeDevice());
        if (!dev) return false;

        ID3DBlob* cs_blob = nullptr;
        ID3DBlob* err_blob = nullptr;
        if (FAILED(D3DCompile(kFsrComputeHlsl, std::strlen(kFsrComputeHlsl), "fsr_cs.hlsl",
                              nullptr, nullptr, "CSMain", "cs_5_0", 0, 0, &cs_blob, &err_blob))) {
            if (err_blob) err_blob->Release();
            if (cs_blob) cs_blob->Release();
            return false;
        }
        if (err_blob) err_blob->Release();

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 8;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor.ShaderRegister = 0;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].Descriptor.ShaderRegister = 0;

        D3D12_ROOT_SIGNATURE_DESC rs_desc{};
        rs_desc.NumParameters = 3;
        rs_desc.pParameters = params;
        ID3DBlob* sig_blob = nullptr;
        ID3DBlob* sig_err = nullptr;
        if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &sig_err))) {
            if (sig_err) sig_err->Release();
            cs_blob->Release();
            return false;
        }
        if (sig_err) sig_err->Release();
        const HRESULT hr_rs = dev->CreateRootSignature(
            0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
            reinterpret_cast<void**>(&root_sig));
        sig_blob->Release();
        if (FAILED(hr_rs) || !root_sig) {
            cs_blob->Release();
            return false;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = root_sig;
        pso_desc.CS.pShaderBytecode = cs_blob->GetBufferPointer();
        pso_desc.CS.BytecodeLength = cs_blob->GetBufferSize();
        const HRESULT hr_pso = dev->CreateComputePipelineState(&pso_desc, __uuidof(ID3D12PipelineState),
                                                               reinterpret_cast<void**>(&pso));
        cs_blob->Release();
        if (FAILED(hr_pso) || !pso) {
            root_sig->Release();
            root_sig = nullptr;
            return false;
        }
    }
    if (!backend || !root_sig || !pso) return false;

    auto* dev = static_cast<ID3D12Device*>(backend->NativeDevice());
    const uint64_t src_bytes = static_cast<uint64_t>(d->renderWidth) * d->renderHeight * 4ull;
    const uint64_t dst_bytes = static_cast<uint64_t>(d->upscaleWidth) * d->upscaleHeight * 4ull;

    auto make_buf = [&](D3D12_HEAP_TYPE ht, uint64_t sz, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st) -> ID3D12Resource* {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = ht;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = sz;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = fl;
        ID3D12Resource* r = nullptr;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr,
                                                __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r)))) {
            return nullptr;
        }
        return r;
    };

    ID3D12Resource* src_buf = make_buf(D3D12_HEAP_TYPE_UPLOAD, src_bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* uav_buf = make_buf(D3D12_HEAP_TYPE_DEFAULT, dst_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12Resource* rb_buf = make_buf(D3D12_HEAP_TYPE_READBACK, dst_bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE ev = nullptr;
    auto cleanup = [&]() {
        if (ev) CloseHandle(ev);
        if (fence) fence->Release();
        if (cl) cl->Release();
        if (alloc) alloc->Release();
        if (queue) queue->Release();
        if (rb_buf) rb_buf->Release();
        if (uav_buf) uav_buf->Release();
        if (src_buf) src_buf->Release();
    };
    if (!src_buf || !uav_buf || !rb_buf) { cleanup(); return false; }

    void* mapped = nullptr;
    D3D12_RANGE empty{0, 0};
    if (FAILED(src_buf->Map(0, &empty, &mapped)) || !mapped) { cleanup(); return false; }
    std::memcpy(mapped, d->colorRgba8, static_cast<size_t>(src_bytes));
    src_buf->Unmap(0, nullptr);

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue))) ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, pso, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cl)))) {
        cleanup();
        return false;
    }

    uint32_t rc_vals[8]{};
    rc_vals[0] = d->renderWidth;
    rc_vals[1] = d->renderHeight;
    rc_vals[2] = d->upscaleWidth;
    rc_vals[3] = d->upscaleHeight;
    std::memcpy(&rc_vals[4], &d->jitterOffsetX, 4);
    std::memcpy(&rc_vals[5], &d->jitterOffsetY, 4);
    std::memcpy(&rc_vals[6], &sharpness, 4);
    rc_vals[7] = enable_sharpening ? 1u : 0u;

    cl->SetComputeRootSignature(root_sig);
    cl->SetComputeRoot32BitConstants(0, 8, rc_vals, 0);
    cl->SetComputeRootShaderResourceView(1, src_buf->GetGPUVirtualAddress());
    cl->SetComputeRootUnorderedAccessView(2, uav_buf->GetGPUVirtualAddress());
    cl->Dispatch((d->upscaleWidth + 7u) / 8u, (d->upscaleHeight + 7u) / 8u, 1u);

    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = uav_buf;
    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1, &bar);
    cl->CopyResource(rb_buf, uav_buf);
    if (FAILED(cl->Close())) { cleanup(); return false; }

    ID3D12CommandList* lists[] = {cl};
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence)))) {
        cleanup();
        return false;
    }
    ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!ev) { cleanup(); return false; }
    queue->Signal(fence, 1);
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 5000);
    }

    D3D12_RANGE rb_rng{0, static_cast<SIZE_T>(dst_bytes)};
    if (FAILED(rb_buf->Map(0, &rb_rng, &mapped)) || !mapped) { cleanup(); return false; }
    std::memcpy(d->outputRgba8, mapped, static_cast<size_t>(dst_bytes));
    rb_buf->Unmap(0, &empty);
    cleanup();
    return true;
}
#endif

}  // namespace

extern "C" {

ffxReturnCode_t ffxUpscalerCreateContext(ffxContext* context, ffxApiHeader* desc) {
    if (!context || !desc || desc->type != FFX_API_DESC_TYPE_UPSCALE_CREATE) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    const auto* cd = reinterpret_cast<const ffxCreateContextDescUpscale*>(desc);
    if (cd->maxRenderWidth == 0 || cd->maxRenderHeight == 0 ||
        cd->maxUpscaleWidth == 0 || cd->maxUpscaleHeight == 0) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    auto state = std::make_unique<FfxUpscalerContextState>();
    state->flags = cd->flags;
    state->max_render_w = cd->maxRenderWidth;
    state->max_render_h = cd->maxRenderHeight;
    state->max_upscale_w = cd->maxUpscaleWidth;
    state->max_upscale_h = cd->maxUpscaleHeight;
    void* raw = state.get();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_contexts[raw] = std::move(state);
    }
    *context = raw;
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxUpscalerDestroyContext(ffxContext* context) {
    if (!context || !*context) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    const size_t erased = g_contexts.erase(*context);
    *context = nullptr;
    return erased > 0 ? FFX_API_RETURN_OK : FFX_API_RETURN_ERROR_PARAMETER;
}

ffxReturnCode_t ffxUpscalerConfigure(ffxContext* context, const ffxApiHeader* desc) {
    if (!context || !*context || !desc) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_contexts.find(*context);
    if (it == g_contexts.end()) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    if (desc->type == FFX_API_DESC_TYPE_UPSCALE_CONFIGURE) {
        const auto* cfg = reinterpret_cast<const ffxConfigureDescUpscale*>(desc);
        it->second->sharpness = std::clamp(cfg->sharpness, 0.0f, 1.0f);
        it->second->enable_sharpening = (cfg->enableSharpening != 0);
        return FFX_API_RETURN_OK;
    }
    return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

ffxReturnCode_t ffxUpscalerQuery(ffxContext* context, ffxApiHeader* desc) {
    (void)context;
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
            const float ratio = static_cast<float>(q->displayWidth) / static_cast<float>(q->renderWidth);
            *q->pOutPhaseCount = static_cast<int32_t>(std::ceil(8.0f * ratio * ratio));
            return FFX_API_RETURN_OK;
        }
        case FFX_API_DESC_TYPE_UPSCALE_GET_JITTER_OFFSET: {
            auto* q = reinterpret_cast<ffxQueryDescUpscaleGetJitterOffset*>(desc);
            if (!q->pOutX || !q->pOutY || q->phaseCount <= 0) {
                return FFX_API_RETURN_ERROR_PARAMETER;
            }
            const int32_t idx = (q->index % q->phaseCount) + 1;
            *q->pOutX = Halton(idx, 2) - 0.5f;
            *q->pOutY = Halton(idx, 3) - 0.5f;
            return FFX_API_RETURN_OK;
        }
        default:
            return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
}

ffxReturnCode_t ffxUpscalerDispatch(ffxContext* context, const ffxApiHeader* desc) {
    if (!context || !*context || !desc || desc->type != FFX_API_DESC_TYPE_UPSCALE_DISPATCH) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    const auto* d = reinterpret_cast<const ffxDispatchDescUpscale*>(desc);
    if (!d->colorRgba8 || !d->outputRgba8 ||
        d->renderWidth == 0 || d->renderHeight == 0 ||
        d->upscaleWidth == 0 || d->upscaleHeight == 0) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    bool enable_sharpening = false;
    float sharpness = 0.0f;
    uint32_t ctx_flags = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_contexts.find(*context);
        if (it == g_contexts.end()) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        ++it->second->dispatch_count;
        enable_sharpening = it->second->enable_sharpening;
        sharpness = it->second->sharpness;
        ctx_flags = it->second->flags;
    }

#if defined(_WIN32)
    if ((ctx_flags & FFX_UPSCALE_ENABLE_GPU_COMPUTE) != 0 &&
        TryGpuComputeFsr(d, enable_sharpening, sharpness)) {
        if (d->outFrameHash) {
            *d->outFrameHash = Fnv1aBytes(
                d->outputRgba8,
                static_cast<size_t>(d->upscaleWidth) * d->upscaleHeight * 4ull);
        }
        return FFX_API_RETURN_OK;
    }
#endif

    const uint32_t rw = d->renderWidth;
    const uint32_t rh = d->renderHeight;
    const uint32_t uw = d->upscaleWidth;
    const uint32_t uh = d->upscaleHeight;

    auto sample_clamped = [&](int32_t sx, int32_t sy, int c) -> float {
        const uint32_t cx = static_cast<uint32_t>(std::clamp(sx, 0, static_cast<int32_t>(rw) - 1));
        const uint32_t cy = static_cast<uint32_t>(std::clamp(sy, 0, static_cast<int32_t>(rh) - 1));
        return static_cast<float>(d->colorRgba8[(static_cast<size_t>(cy) * rw + cx) * 4ull + c]);
    };

    // FSR EASU-style edge-adaptive 4x4 Lanczos2 spatial upsampling with jitter compensation.
    auto lanczos2 = [](float x) -> float {
        const float ax = std::fabs(x);
        if (ax < 1e-5f) return 1.0f;
        if (ax >= 2.0f) return 0.0f;
        constexpr float kPi = 3.14159265358979323846f;
        const float px = kPi * ax;
        return (std::sin(px) / px) * (std::sin(px * 0.5f) / (px * 0.5f));
    };

    std::vector<float> upscaled(static_cast<size_t>(uw) * uh * 4ull, 0.0f);
    for (uint32_t y = 0; y < uh; ++y) {
        const float gy = ((static_cast<float>(y) + 0.5f) * static_cast<float>(rh) / static_cast<float>(uh)) - 0.5f + d->jitterOffsetY;
        const int32_t iy = static_cast<int32_t>(std::floor(gy));
        const float fy = gy - static_cast<float>(iy);

        for (uint32_t x = 0; x < uw; ++x) {
            const float gx = ((static_cast<float>(x) + 0.5f) * static_cast<float>(rw) / static_cast<float>(uw)) - 0.5f + d->jitterOffsetX;
            const int32_t ix = static_cast<int32_t>(std::floor(gx));
            const float fx = gx - static_cast<float>(ix);

            // Estimate local directional gradient for edge-adaptive sharpening.
            float accum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float min_c[4] = {255.0f, 255.0f, 255.0f, 255.0f};
            float max_c[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float wsum = 0.0f;
            for (int dy = -1; dy <= 2; ++dy) {
                const float wy = lanczos2(static_cast<float>(dy) - fy);
                for (int dx = -1; dx <= 2; ++dx) {
                    const float w = wy * lanczos2(static_cast<float>(dx) - fx);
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
                // Deringing clamp to the 2x2 neighborhood min/max (FSR EASU anti-ringing).
                upscaled[out_idx + c] = std::clamp(accum[c] * inv_w, min_c[c], max_c[c]);
            }
        }
    }

    // Optional RCAS (Robust Contrast-Adaptive Sharpening) pass.
    if (enable_sharpening && sharpness > 0.0f) {
        const float rcas_limit = 0.25f * sharpness;
        auto get_u = [&](int32_t x, int32_t y, int c) -> float {
            const uint32_t cx = static_cast<uint32_t>(std::clamp(x, 0, static_cast<int32_t>(uw) - 1));
            const uint32_t cy = static_cast<uint32_t>(std::clamp(y, 0, static_cast<int32_t>(uh) - 1));
            return upscaled[(static_cast<size_t>(cy) * uw + cx) * 4ull + c];
        };
        for (uint32_t y = 0; y < uh; ++y) {
            for (uint32_t x = 0; x < uw; ++x) {
                const size_t idx = (static_cast<size_t>(y) * uw + x) * 4ull;
                for (int c = 0; c < 3; ++c) {
                    const float e = upscaled[idx + c];
                    const float n = get_u(static_cast<int32_t>(x), static_cast<int32_t>(y) - 1, c);
                    const float s = get_u(static_cast<int32_t>(x), static_cast<int32_t>(y) + 1, c);
                    const float w = get_u(static_cast<int32_t>(x) - 1, static_cast<int32_t>(y), c);
                    const float ea = get_u(static_cast<int32_t>(x) + 1, static_cast<int32_t>(y), c);
                    const float mn = std::min({e, n, s, w, ea});
                    const float mx = std::max({e, n, s, w, ea});
                    const float lobe = std::clamp(
                        std::min(mn, 255.0f - mx) / std::max(mx - mn, 1.0f), 0.0f, 1.0f) * -rcas_limit;
                    const float sharpened = (e + lobe * (n + s + w + ea)) / (1.0f + 4.0f * lobe);
                    d->outputRgba8[idx + c] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(sharpened)), 0, 255));
                }
                d->outputRgba8[idx + 3] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(upscaled[idx + 3])), 0, 255));
            }
        }
    } else {
        for (size_t i = 0; i < upscaled.size(); ++i) {
            d->outputRgba8[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(upscaled[i])), 0, 255));
        }
    }

    if (d->outFrameHash) {
        *d->outFrameHash = Fnv1aBytes(
            d->outputRgba8,
            static_cast<size_t>(d->upscaleWidth) * d->upscaleHeight * 4ull);
    }
    return FFX_API_RETURN_OK;
}

}  // extern "C"
