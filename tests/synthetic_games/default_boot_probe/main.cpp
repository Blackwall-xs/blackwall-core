// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #563: the smallest retail-shaped synthetic guest. It reads its own TLS
// slot 0 through a static thread-local value, imports a console-only symbol
// from d3d12_xs.dll and presents one frame. Booted through the default
// interactive boot path, every step must succeed with no boot flag set.
// Issue #652: the frame loop is bounded by `BLACKWALL_MAX_FRAMES` (published
// from `blackwall boot --frames N`), defaulting to one frame, so a CI run can
// present enough frames through the default boot path for frame-log period and
// hitch statistics.

#include <cstdint>
#include <cstdlib>

#include "blackwall/gpu/d3d12_xs_abi.h"

namespace {

constexpr uint64_t kTlsMagic = 0x5A17C0DE51A7C0DEull;

__declspec(thread) uint64_t g_probe_tls = kTlsMagic;

uint32_t RequestedFrames() {
    uint32_t frames = 1;
    if (const char* env_frames = std::getenv("BLACKWALL_MAX_FRAMES")) {
        const unsigned long parsed = std::strtoul(env_frames, nullptr, 10);
        if (parsed > 0) frames = static_cast<uint32_t>(parsed);
    }
    return frames;
}

}  // namespace

extern "C" __declspec(dllexport) int ScarlettGuestMain() {
    if (g_probe_tls != kTlsMagic) {
        return 10;
    }
    g_probe_tls ^= 0xFFFFull;
    if (g_probe_tls != (kTlsMagic ^ 0xFFFFull)) {
        return 11;
    }

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    uint64_t device = 0;
    if (D3D12XboxCreateSyntheticDevice(&params, &device) != 0 || device == 0) {
        return 12;
    }
    // 60 Hz in microseconds: the interval the pacer holds each frame to, so a
    // multi-frame run gives frame-log periods around one 60 Hz slot.
    constexpr uint32_t kFrameIntervalUs = 16667u;
    if (D3D12XboxSetFrameIntervalX(device, kFrameIntervalUs, 0) != 0) {
        D3D12XboxDestroyDevice(device);
        return 13;
    }
    const uint32_t frames = RequestedFrames();
    for (uint32_t frame = 0; frame < frames; ++frame) {
        uint64_t token = 0;
        if (D3D12XboxWaitFrameEventX(device, &token) != 0) {
            D3D12XboxDestroyDevice(device);
            return 14;
        }
        D3D12XBOX_PRESENT_PLANE_PARAMETERS plane{};
        plane.Token = token;
        plane.Width = 64;
        plane.Height = 64;
        if (D3D12XboxPresentX(device, &plane) != 0) {
            D3D12XboxDestroyDevice(device);
            return 15;
        }
    }
    D3D12XBOX_FRAME_STATISTICS stats{};
    if (D3D12XboxGetFrameStatisticsX(device, &stats) != 0 ||
        stats.PresentedFrameCount < frames) {
        D3D12XboxDestroyDevice(device);
        return 16;
    }
    if (D3D12XboxDestroyDevice(device) != 0) {
        return 17;
    }
    return 0;
}

int main() { return ScarlettGuestMain(); }
