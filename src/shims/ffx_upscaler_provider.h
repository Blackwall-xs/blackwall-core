// SPDX-License-Identifier: GPL-3.0-or-later

// The upscaler provider's own entry points that the loader calls but a title
// does not see. They are not in ffx_abi.h, so they are not part of the public
// FidelityFX surface this tree counts.

#pragma once

#include "blackwall/middleware/ffx_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

// Swaps the device a live context dispatches on. `device` is an ID3D12Device*
// the caller keeps alive; the context releases the one it held.
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxUpscalerSwapDevice(
    ffxContext* context,
    void* device);

#ifdef __cplusplus
}
#endif
