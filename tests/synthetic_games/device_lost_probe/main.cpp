// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #837: the synthetic device-removal guest. It creates a synthetic
// device, presents one healthy frame, removes the host device through the
// public native-device export and presents again so the present call reports
// the removal. It returns zero, so the runner has to learn the removal from
// the removal latch's published reason rather than from an exit code or the
// opt-in debug-print trap.

#include <cstdint>

#if defined(_WIN32)
#include <windows.h>
#include <d3d12.h>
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
#if defined(_WIN32)
    void* native = nullptr;
    if (D3D12XboxGetNativeDevice(device, &native) == 0 && native != nullptr) {
        auto* host = static_cast<ID3D12Device*>(native);
        ID3D12Device5* device5 = nullptr;
        if (SUCCEEDED(host->QueryInterface(__uuidof(ID3D12Device5),
                                           reinterpret_cast<void**>(&device5))) &&
            device5 != nullptr) {
            device5->RemoveDevice();
            device5->Release();
        }
        host->Release();
    }
    // The present on the removed device is the failure report that reaches the
    // removal latch; its refusal is expected and the guest still exits zero.
    (void)D3D12XboxPresentX(device, &plane);
#endif
    D3D12XboxDestroyDevice(device);
    return 0;
}

int main() { return ScarlettGuestMain(); }
