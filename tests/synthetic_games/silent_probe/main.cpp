// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #747: the silent synthetic guest. It loads the shim, creates and
// destroys a synthetic device without presenting a frame, and returns 0, so a
// child boot that creates the child-process run-state page reports the page
// present with zero frames presented.

#include <cstdint>

#include "blackwall/gpu/d3d12_xs_abi.h"

extern "C" __declspec(dllexport) int ScarlettGuestMain() {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    uint64_t device = 0;
    if (D3D12XboxCreateSyntheticDevice(&params, &device) != 0 || device == 0) {
        return 12;
    }
    if (D3D12XboxDestroyDevice(device) != 0) {
        return 13;
    }
    return 0;
}

int main() { return ScarlettGuestMain(); }
