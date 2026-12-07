// SPDX-License-Identifier: GPL-3.0-or-later

// FSR 2/3 temporal accumulation.
//
// The spatial pass that produces `current` (EASU + RCAS) lives in
// ffx_upscaler_shim.cpp. This file is the second half of the upscale: the
// per-pixel history the effect carries between frames.
//
// One frame of the accumulation, per output pixel:
//   1. The render position of the sample is the jittered position the spatial
//      pass sampled, so the history is reprojected with the same jitter the
//      camera ran with.
//   2. The motion vector at that render position moves the sample to where the
//      same surface point was last frame, and the history is sampled there.
//   3. The previous depth, dilated over 3x3, is compared with the current
//      depth: a current sample in front of the history's surface is a
//      disocclusion, and the history there is rejected instead of smeared over
//      the newly revealed surface.
//   4. The reactive mask scales the history weight down to zero, so nothing
//      accumulates over pixels the title marked as new.
//   5. The history sample is clamped to the 3x3 neighbourhood of the current
//      frame, which bounds the ghost a wrong motion vector can leave.
//   6. What remains is blended by `samples / (samples + 1)`, saturating at
//      kMaxHistorySamples, so a static pixel converges and a moving one follows.
//
// Both implementations below run the same arithmetic: the CPU reference writes
// the same buffer layout the compute shader reads, so a test can drive the two
// against each other.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace blackwall::ffx {

// The accumulator saturates here. Past this sample count a static pixel is
// fully converged and further frames would only make the history slower to
// react to real change.
inline constexpr uint32_t kMaxHistorySamples = 8;

// How far outside the current frame's 3x3 neighbourhood a history sample may
// sit before it is clamped into it, in 8-bit levels.
inline constexpr float kClipMargin = 8.0f;

// A current sample this much in front of the history's dilated depth is a
// disocclusion rather than the same surface.
inline constexpr float kDisocclusionThreshold = 1e-5f;

struct TemporalStats {
    uint64_t frames_dispatched = 0;
    uint64_t history_resets = 0;
    uint32_t history_samples = 0;
    uint32_t disocclusion_pixels = 0;
    uint32_t reactive_pixels = 0;
    uint32_t reprojected_pixels = 0;
    uint64_t gpu_dispatches = 0;
};

struct TemporalInput {
    const uint8_t* color_rgba8 = nullptr;    // render res
    const float* depth = nullptr;            // render res, 0 near .. 1 far
    const float* motion_vectors = nullptr;   // render res, 2 floats per pixel
    const uint8_t* reactive = nullptr;        // optional, render res
    const uint8_t* transparency = nullptr;    // optional, render res
    uint8_t* output_rgba8 = nullptr;          // upscale res
    uint32_t render_w = 0;
    uint32_t render_h = 0;
    uint32_t upscale_w = 0;
    uint32_t upscale_h = 0;
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    float mv_scale_x = 1.0f;
    float mv_scale_y = 1.0f;
    uint32_t reset = 0;
};

struct TemporalHistory {
    std::vector<uint8_t> color;  // upscale res, RGBA8
    std::vector<float> depth;    // render res, the depth this history was built from
    uint32_t upscale_w = 0;
    uint32_t upscale_h = 0;
    uint32_t render_w = 0;
    uint32_t render_h = 0;
    uint32_t samples = 0;
    bool valid = false;

    void Reset() {
        color.clear();
        depth.clear();
        upscale_w = upscale_h = render_w = render_h = 0;
        samples = 0;
        valid = false;
    }
};

inline float ClampToUnit(float v) { return std::clamp(v, 0.0f, 1.0f); }

// Bilinear history sample at a pixel-centre position, edge-clamped.
inline void SampleHistory(const std::vector<uint8_t>& color, uint32_t w, uint32_t h, float px,
                          float py, float out_rgba[4]) {
    const float x = std::clamp(px, 0.0f, static_cast<float>(w) - 1.0f);
    const float y = std::clamp(py, 0.0f, static_cast<float>(h) - 1.0f);
    const int32_t x0 = static_cast<int32_t>(std::floor(x));
    const int32_t y0 = static_cast<int32_t>(std::floor(y));
    const int32_t x1 = std::min(x0 + 1, static_cast<int32_t>(w) - 1);
    const int32_t y1 = std::min(y0 + 1, static_cast<int32_t>(h) - 1);
    const float fx = x - static_cast<float>(x0);
    const float fy = y - static_cast<float>(y0);
    for (int c = 0; c < 4; ++c) {
        const auto at = [&](int32_t sx, int32_t sy) {
            return static_cast<float>(color[(static_cast<size_t>(sy) * w + sx) * 4u + c]);
        };
        const float top = at(x0, y0) * (1.0f - fx) + at(x1, y0) * fx;
        const float bottom = at(x0, y1) * (1.0f - fx) + at(x1, y1) * fx;
        out_rgba[c] = top * (1.0f - fy) + bottom * fy;
    }
}

// Min of the 3x3 history depth around a render position: the dilation keeps a
// silhouette from reading as a disocclusion on the background side of an edge.
inline float MinDepth3x3(const std::vector<float>& depth, uint32_t w, uint32_t h, float px,
                         float py) {
    const int32_t cx = static_cast<int32_t>(std::lround(px));
    const int32_t cy = static_cast<int32_t>(std::lround(py));
    float result = depth[static_cast<size_t>(std::clamp(cy, 0, static_cast<int32_t>(h) - 1)) * w +
                         static_cast<size_t>(std::clamp(cx, 0, static_cast<int32_t>(w) - 1))];
    for (int32_t dy = -1; dy <= 1; ++dy) {
        for (int32_t dx = -1; dx <= 1; ++dx) {
            const int32_t sx = std::clamp(cx + dx, 0, static_cast<int32_t>(w) - 1);
            const int32_t sy = std::clamp(cy + dy, 0, static_cast<int32_t>(h) - 1);
            result = std::min(result, depth[static_cast<size_t>(sy) * w + static_cast<size_t>(sx)]);
        }
    }
    return result;
}

// Accumulates one frame of `current` (the spatially upscaled frame, upscale res)
// into `history` and writes the result to `in.output_rgba8`.
inline void AccumulateCpu(const TemporalInput& in, const std::vector<uint8_t>& current,
                          TemporalHistory& history, TemporalStats& stats) {
    const uint32_t uw = in.upscale_w;
    const uint32_t uh = in.upscale_h;
    const uint32_t rw = in.render_w;
    const uint32_t rh = in.render_h;

    // A history that does not describe this frame's shape cannot be reprojected
    // into it, so it is discarded exactly as an explicit reset discards it.
    const bool reset = in.reset != 0 || !history.valid || history.color.size() != static_cast<size_t>(uw) * uh * 4 ||
                       history.depth.size() != static_cast<size_t>(rw) * rh ||
                       history.upscale_w != uw || history.upscale_h != uh ||
                       history.render_w != rw || history.render_h != rh;
    if (reset) {
        ++stats.history_resets;
        history.Reset();
        history.upscale_w = uw;
        history.upscale_h = uh;
        history.render_w = rw;
        history.render_h = rh;
        history.color.assign(static_cast<size_t>(uw) * uh * 4, 0);
        history.depth.assign(static_cast<size_t>(rw) * rh, 1.0f);
        history.valid = true;
        history.samples = 0;
    }

    const float mv_scale_x = in.mv_scale_x != 0.0f ? in.mv_scale_x : 1.0f;
    const float mv_scale_y = in.mv_scale_y != 0.0f ? in.mv_scale_y : 1.0f;
    const float sx = static_cast<float>(rw) / static_cast<float>(uw);
    const float sy = static_cast<float>(rh) / static_cast<float>(uh);

    std::vector<float> next_depth(static_cast<size_t>(rw) * rh, 1.0f);
    std::memcpy(next_depth.data(), in.depth, next_depth.size() * sizeof(float));

    uint32_t disocclusion = 0;
    uint32_t reactive_count = 0;
    uint32_t reprojected = 0;

    for (uint32_t y = 0; y < uh; ++y) {
        const float ry = (static_cast<float>(y) + 0.5f) * sy - 0.5f + in.jitter_y;
        const int32_t cy = std::clamp(static_cast<int32_t>(std::lround(ry)), 0, static_cast<int32_t>(rh) - 1);
        for (uint32_t x = 0; x < uw; ++x) {
            const float rx = (static_cast<float>(x) + 0.5f) * sx - 0.5f + in.jitter_x;
            const int32_t cx =
                std::clamp(static_cast<int32_t>(std::lround(rx)), 0, static_cast<int32_t>(rw) - 1);
            const size_t render_idx = static_cast<size_t>(cy) * rw + static_cast<size_t>(cx);
            const size_t out_idx = (static_cast<size_t>(y) * uw + x) * 4u;

            float mv_x = in.motion_vectors[render_idx * 2u + 0u] * mv_scale_x;
            float mv_y = in.motion_vectors[render_idx * 2u + 1u] * mv_scale_y;
            if (!std::isfinite(mv_x) || std::fabs(mv_x) > 1.0e6f) mv_x = 0.0f;
            if (!std::isfinite(mv_y) || std::fabs(mv_y) > 1.0e6f) mv_y = 0.0f;

            const float prev_rx = rx + mv_x;
            const float prev_ry = ry + mv_y;
            const float prev_x = (prev_rx + 0.5f) / sx - 0.5f;
            const float prev_y = (prev_ry + 0.5f) / sy - 0.5f;
            const bool inside = prev_x >= -1.0f && prev_y >= -1.0f &&
                                prev_x <= static_cast<float>(uw) && prev_y <= static_cast<float>(uh);

            const float current_depth = in.depth[render_idx];
            const float history_depth = MinDepth3x3(history.depth, rw, rh, prev_rx, prev_ry);
            const bool disoccluded = current_depth < history_depth - kDisocclusionThreshold;
            if (disoccluded) ++disocclusion;

            const uint32_t reactive_byte = in.reactive ? in.reactive[render_idx] : 0u;
            const uint32_t transparency_byte = in.transparency ? in.transparency[render_idx] : 0u;
            const uint32_t reject_byte = std::max(reactive_byte, transparency_byte);
            if (reject_byte != 0u) ++reactive_count;

            float history_rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            SampleHistory(history.color, uw, uh, prev_x, prev_y, history_rgba);

            // The 3x3 neighbourhood of the current frame, which bounds how far
            // the history sample may sit from it (variance clipping).
            float min_rgb[3] = {255.0f, 255.0f, 255.0f};
            float max_rgb[3] = {0.0f, 0.0f, 0.0f};
            for (int32_t dy = -1; dy <= 1; ++dy) {
                for (int32_t dx = -1; dx <= 1; ++dx) {
                    const int32_t nx = std::clamp(static_cast<int32_t>(x) + dx, 0, static_cast<int32_t>(uw) - 1);
                    const int32_t ny = std::clamp(static_cast<int32_t>(y) + dy, 0, static_cast<int32_t>(uh) - 1);
                    const size_t nidx = (static_cast<size_t>(ny) * uw + static_cast<size_t>(nx)) * 4u;
                    for (int c = 0; c < 3; ++c) {
                        const float v = static_cast<float>(current[nidx + static_cast<size_t>(c)]);
                        min_rgb[c] = std::min(min_rgb[c], v);
                        max_rgb[c] = std::max(max_rgb[c], v);
                    }
                }
            }

            float weight = 0.0f;
            if (!reset && inside && !disoccluded && history.samples > 0u) {
                const float accumulate = static_cast<float>(history.samples) /
                                         static_cast<float>(history.samples + 1u);
                const float reactivity = static_cast<float>(reject_byte) / 255.0f;
                weight = accumulate * (1.0f - reactivity);
            }
            if (weight > 0.0f) ++reprojected;

            for (int c = 0; c < 3; ++c) {
                const float history_value = std::clamp(
                    history_rgba[c], min_rgb[c] - kClipMargin, max_rgb[c] + kClipMargin);
                const float current_value = static_cast<float>(current[out_idx + static_cast<size_t>(c)]);
                const float blended = current_value + (history_value - current_value) * weight;
                in.output_rgba8[out_idx + static_cast<size_t>(c)] =
                    static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(blended)), 0, 255));
            }
            in.output_rgba8[out_idx + 3u] = current[out_idx + 3u];
            next_depth[render_idx] = current_depth;
        }
    }

    history.color.assign(in.output_rgba8, in.output_rgba8 + static_cast<size_t>(uw) * uh * 4u);
    history.depth = std::move(next_depth);
    history.samples = (reset || reprojected == 0u)
                          ? 1u
                          : std::min(history.samples + 1u, kMaxHistorySamples);

    ++stats.frames_dispatched;
    stats.history_samples = history.samples;
    stats.disocclusion_pixels = disocclusion;
    stats.reactive_pixels = reactive_count;
    stats.reprojected_pixels = reprojected;
}

#if defined(_WIN32)
// The same accumulation as a D3D12 compute shader. The buffers are byte
// address buffers holding exactly what AccumulateCpu reads: RGBA8 colour,
// 32-bit float depth and motion vectors, one byte of reactive mask per pixel.
inline const char* const kTemporalHlsl = R"(
cbuffer Params : register(b0) {
    uint rw;
    uint rh;
    uint uw;
    uint uh;
    float jx;
    float jy;
    float mvsx;
    float mvsy;
    uint reset;
    uint hasReactive;
    uint samples;
    uint maxSamples;
    uint hasTransparency;
    uint unused1;
    uint unused2;
    uint unused3;
};

ByteAddressBuffer CurrentBuf : register(t0);
ByteAddressBuffer HistoryBuf : register(t1);
ByteAddressBuffer DepthBuf : register(t2);
ByteAddressBuffer HistoryDepthBuf : register(t3);
ByteAddressBuffer MotionBuf : register(t4);
ByteAddressBuffer ReactiveBuf : register(t5);
ByteAddressBuffer TransparencyBuf : register(t6);
RWByteAddressBuffer OutputBuf : register(u0);
RWByteAddressBuffer NewDepthBuf : register(u1);
RWByteAddressBuffer StatsBuf : register(u2);

float4 LoadRgba(ByteAddressBuffer buf, uint pixel) {
    uint packed = buf.Load(pixel * 4u);
    return float4(packed & 0xFFu, (packed >> 8) & 0xFFu, (packed >> 16) & 0xFFu, (packed >> 24) & 0xFFu);
}

void StoreRgba(RWByteAddressBuffer buf, uint pixel, float4 value) {
    uint4 u = (uint4)clamp(round(value), 0.0, 255.0);
    buf.Store(pixel * 4u, (u.x & 0xFFu) | ((u.y & 0xFFu) << 8) | ((u.z & 0xFFu) << 16) | ((u.w & 0xFFu) << 24));
}

float LoadByte(ByteAddressBuffer buf, uint index) {
    uint word = buf.Load(index & ~3u);
    return (float)((word >> (8u * (index & 3u))) & 0xFFu);
}

float LoadDepth(ByteAddressBuffer buf, uint index) {
    return asfloat(buf.Load(index * 4u));
}

float2 LoadMotion(ByteAddressBuffer buf, uint index) {
    return float2(asfloat(buf.Load(index * 8u)), asfloat(buf.Load(index * 8u + 4u)));
}

float MinDepth3x3(ByteAddressBuffer buf, float px, float py) {
    int cx = clamp((int)round(px), 0, (int)rw - 1);
    int cy = clamp((int)round(py), 0, (int)rh - 1);
    float result = LoadDepth(buf, (uint)(cy * (int)rw + cx));
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int sx = clamp(cx + dx, 0, (int)rw - 1);
            int sy = clamp(cy + dy, 0, (int)rh - 1);
            result = min(result, LoadDepth(buf, (uint)(sy * (int)rw + sx)));
        }
    }
    return result;
}

float4 SampleHistory(float px, float py) {
    float x = clamp(px, 0.0, (float)uw - 1.0);
    float y = clamp(py, 0.0, (float)uh - 1.0);
    int x0 = (int)floor(x);
    int y0 = (int)floor(y);
    int x1 = min(x0 + 1, (int)uw - 1);
    int y1 = min(y0 + 1, (int)uh - 1);
    float fx = x - (float)x0;
    float fy = y - (float)y0;
    float4 top = lerp(LoadRgba(HistoryBuf, (uint)(y0 * (int)uw + x0)),
                      LoadRgba(HistoryBuf, (uint)(y0 * (int)uw + x1)), fx);
    float4 bottom = lerp(LoadRgba(HistoryBuf, (uint)(y1 * (int)uw + x0)),
                         LoadRgba(HistoryBuf, (uint)(y1 * (int)uw + x1)), fx);
    return lerp(top, bottom, fy);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= uw || dtid.y >= uh) return;
    float rx = ((float)dtid.x + 0.5) * (float)rw / (float)uw - 0.5 + jx;
    float ry = ((float)dtid.y + 0.5) * (float)rh / (float)uh - 0.5 + jy;
    int cx = clamp((int)round(rx), 0, (int)rw - 1);
    int cy = clamp((int)round(ry), 0, (int)rh - 1);
    uint renderIndex = (uint)(cy * (int)rw + cx);

    float2 mv = LoadMotion(MotionBuf, renderIndex) * float2(mvsx, mvsy);
    if (!(abs(mv.x) <= 1.0e6)) mv.x = 0.0;
    if (!(abs(mv.y) <= 1.0e6)) mv.y = 0.0;

    float prevRx = rx + mv.x;
    float prevRy = ry + mv.y;
    float prevX = (prevRx + 0.5) * (float)uw / (float)rw - 0.5;
    float prevY = (prevRy + 0.5) * (float)uh / (float)rh - 0.5;
    bool inside = prevX >= -1.0 && prevY >= -1.0 && prevX <= (float)uw && prevY <= (float)uh;

    float currentDepth = LoadDepth(DepthBuf, renderIndex);
    float historyDepth = MinDepth3x3(HistoryDepthBuf, prevRx, prevRy);
    bool disoccluded = currentDepth < historyDepth - 1e-5;
    if (disoccluded) StatsBuf.InterlockedAdd(0u, 1u);

    float reactiveByte = hasReactive != 0u ? LoadByte(ReactiveBuf, renderIndex) : 0.0;
    float transparencyByte = hasTransparency != 0u ? LoadByte(TransparencyBuf, renderIndex) : 0.0;
    float rejectByte = max(reactiveByte, transparencyByte);
    if (rejectByte != 0.0) StatsBuf.InterlockedAdd(4u, 1u);

    uint outIndex = dtid.y * uw + dtid.x;
    float4 current = LoadRgba(CurrentBuf, outIndex);
    float4 history = SampleHistory(prevX, prevY);

    float4 neighbourMin = current;
    float4 neighbourMax = current;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int nx = clamp((int)dtid.x + dx, 0, (int)uw - 1);
            int ny = clamp((int)dtid.y + dy, 0, (int)uh - 1);
            float4 v = LoadRgba(CurrentBuf, (uint)(ny * (int)uw + nx));
            neighbourMin = min(neighbourMin, v);
            neighbourMax = max(neighbourMax, v);
        }
    }
    history.rgb = clamp(history.rgb, neighbourMin.rgb - 8.0, neighbourMax.rgb + 8.0);

    float weight = 0.0;
    if (reset == 0u && inside && !disoccluded && samples > 0u) {
        float accumulate = (float)samples / (float)(samples + 1u);
        weight = accumulate * (1.0 - rejectByte / 255.0);
    }
    if (weight > 0.0) StatsBuf.InterlockedAdd(8u, 1u);

    float4 result = current + (history - current) * weight;
    result.a = current.a;
    StoreRgba(OutputBuf, outIndex, result);
    NewDepthBuf.Store(renderIndex * 4u, asuint(currentDepth));
}
)";
#endif  // _WIN32

}  // namespace blackwall::ffx
