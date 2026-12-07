// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_FFX_LOADER 1
#include "blackwall/middleware/ffx_abi.h"

#include "ffx_upscaler_provider.h"

extern "C" {

ffxReturnCode_t ffxCreateContext(
    ffxContext* context,
    ffxApiHeader* desc,
    const void* memCb) {
    (void)memCb;
    return ffxUpscalerCreateContext(context, desc);
}

ffxReturnCode_t ffxDestroyContext(
    ffxContext* context,
    const void* memCb) {
    (void)memCb;
    return ffxUpscalerDestroyContext(context);
}

ffxReturnCode_t ffxConfigure(
    ffxContext* context,
    const ffxApiHeader* desc) {
    return ffxUpscalerConfigure(context, desc);
}

ffxReturnCode_t ffxQuery(
    ffxContext* context,
    ffxApiHeader* desc) {
    return ffxUpscalerQuery(context, desc);
}

ffxReturnCode_t ffxDispatch(
    ffxContext* context,
    const ffxApiHeader* desc) {
    return ffxUpscalerDispatch(context, desc);
}

ffxReturnCode_t ffxSwapDevice(
    ffxContext* context,
    const ffxApiHeader* desc) {
    if (!desc || desc->type != FFX_API_DESC_TYPE_SWAP_DEVICE) {
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
    const auto* swap = reinterpret_cast<const ffxCreateBackendDX12Desc*>(desc);
    if (!swap->device) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    return ffxUpscalerSwapDevice(context, swap->device);
}

}  // extern "C"
