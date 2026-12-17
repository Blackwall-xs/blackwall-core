// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #563: the smallest retail-shaped synthetic guest. It reads its own TLS
// slot 0 through a static thread-local value, imports a console-only symbol
// from d3d12_xs.dll and presents one frame. Booted through the default
// interactive boot path, every step must succeed with no boot flag set.

#include <cstdint>

#include "blackwall/gpu/d3d12_xs_abi.h"

namespace {

constexpr uint64_t kTlsMagic = 0x5A17C0DE51A7C0DEull;

__declspec(thread) uint64_t g_probe_tls = kTlsMagic;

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
    if (D3D12XboxSetFrameIntervalX(device, D3D12XBOX_FRAME_INTERVAL_60_HZ, 0) != 0) {
        D3D12XboxDestroyDevice(device);
        return 13;
    }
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
    D3D12XBOX_FRAME_STATISTICS stats{};
    if (D3D12XboxGetFrameStatisticsX(device, &stats) != 0 || stats.PresentedFrameCount < 1) {
        D3D12XboxDestroyDevice(device);
        return 16;
    }
    if (D3D12XboxDestroyDevice(device) != 0) {
        return 17;
    }
    return 0;
}

int main() { return ScarlettGuestMain(); }
