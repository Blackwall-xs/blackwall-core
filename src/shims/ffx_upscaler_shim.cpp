#define BLACKWALL_BUILDING_FFX_UPSCALER 1
#include "blackwall/middleware/ffx_abi.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

struct FfxUpscalerContextState {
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
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_contexts.find(*context);
        if (it == g_contexts.end()) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        ++it->second->dispatch_count;
        enable_sharpening = it->second->enable_sharpening;
        sharpness = it->second->sharpness;
    }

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
