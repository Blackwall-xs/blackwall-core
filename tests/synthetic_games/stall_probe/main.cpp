// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #617: the sleeping synthetic guest. It presents one frame through the
// synthetic device and then sleeps well past a short stall threshold, so a
// boot with BLACKWALL_FRAME_STALL_MS armed exercises the frame-stall watchdog
// end to end: the named report and the stall exit code.

#include <cstdint>

#if defined(_WIN32)
#include <windows.h>
#endif

#include "blackwall/gpu/d3d12_xs_abi.h"

extern "C" __declspec(dllexport) int ScarlettGuestMain() {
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
    // One frame presented, then a stall long enough for the watchdog.
#if defined(_WIN32)
    for (int i = 0; i < 100; ++i) Sleep(50);
#else
    for (volatile int i = 0; i < 100000000; ++i) {}
#endif
    D3D12XboxDestroyDevice(device);
    return 0;
}

int main() { return ScarlettGuestMain(); }
