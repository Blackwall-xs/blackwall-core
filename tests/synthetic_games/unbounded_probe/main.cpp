// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #834: a synthetic presenting title that ignores BLACKWALL_MAX_FRAMES
// and presents up to a fixed budget of frames on its own, so only the shim
// present path can stop it at the published cap. With the cap enforced the
// runner ends the run cleanly at the Nth presented frame before this loop
// finishes; if the cap is not enforced the title runs its budget out and
// returns 42, which the runner classifies as a non-zero guest exit.
//
// With BLACKWALL_UNBOUNDED_PRESENT_OFF_THREAD=1 the present loop runs on a
// title-created render thread while the guest entry thread waits for it, the
// shape a retail title presents in. That covers the cap stop on a thread the
// guest entry's SEH frame does not cover (issue #834 review).

#define _CRT_SECURE_NO_WARNINGS

#include <cstdint>
#include <cstdlib>
#include <thread>

#include "blackwall/gpu/d3d12_xs_abi.h"

extern "C" __declspec(dllexport) int ScarlettGuestMain() {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    uint64_t device = 0;
    if (D3D12XboxCreateSyntheticDevice(&params, &device) != 0 || device == 0) {
        return 20;
    }
    if (D3D12XboxSetFrameIntervalX(device, 0, 0) != 0) {
        D3D12XboxDestroyDevice(device);
        return 21;
    }
    const bool present_off_thread = []() {
        const char* value = std::getenv("BLACKWALL_UNBOUNDED_PRESENT_OFF_THREAD");
        return value != nullptr && value[0] == '1';
    }();
    const auto present_loop = [&]() -> int {
        constexpr uint32_t kBudgetFrames = 64;
        for (uint32_t frame = 0; frame < kBudgetFrames; ++frame) {
            uint64_t token = 0;
            if (D3D12XboxWaitFrameEventX(device, &token) != 0) {
                return 22;
            }
            D3D12XBOX_PRESENT_PLANE_PARAMETERS plane{};
            plane.Token = token;
            plane.Width = 64;
            plane.Height = 64;
            if (D3D12XboxPresentX(device, &plane) != 0) {
                return 23;
            }
        }
        return 0;
    };
    int loop_rc = 0;
    if (present_off_thread) {
        std::thread render_thread([&]() { loop_rc = present_loop(); });
        render_thread.join();
    } else {
        loop_rc = present_loop();
    }
    if (loop_rc != 0) {
        D3D12XboxDestroyDevice(device);
        return loop_rc;
    }
    D3D12XboxDestroyDevice(device);
    // Reaching here means the published cap did not stop the title.
    return 42;
}

int main() { return ScarlettGuestMain(); }
