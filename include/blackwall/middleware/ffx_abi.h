// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#if defined(BLACKWALL_BUILDING_FFX_LOADER)
#define BLACKWALL_FFX_LOADER_API __declspec(dllexport)
#else
#define BLACKWALL_FFX_LOADER_API __declspec(dllimport)
#endif
#if defined(BLACKWALL_BUILDING_FFX_UPSCALER)
#define BLACKWALL_FFX_UPSCALER_API __declspec(dllexport)
#else
#define BLACKWALL_FFX_UPSCALER_API __declspec(dllimport)
#endif
#else
#define BLACKWALL_FFX_LOADER_API __attribute__((visibility("default")))
#define BLACKWALL_FFX_UPSCALER_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t ffxReturnCode_t;
typedef void* ffxContext;

enum {
    FFX_API_RETURN_OK = 0,
    FFX_API_RETURN_ERROR = 1,
    FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE = 2,
    FFX_API_RETURN_ERROR_RUNTIME_ERROR = 3,
    FFX_API_RETURN_NO_PROVIDER = 4,
    FFX_API_RETURN_ERROR_MEMORY = 5,
    FFX_API_RETURN_ERROR_PARAMETER = 6
};

enum {
    FFX_API_DESC_TYPE_UPSCALE_CREATE = 0x00010000u,
    FFX_API_DESC_TYPE_UPSCALE_DISPATCH = 0x00010001u,
    FFX_API_DESC_TYPE_UPSCALE_GET_UPSCALERATIO = 0x00010002u,
    FFX_API_DESC_TYPE_UPSCALE_GET_RENDERRESOLUTION = 0x00010003u,
    FFX_API_DESC_TYPE_UPSCALE_GET_JITTER_PHASE_COUNT = 0x00010004u,
    FFX_API_DESC_TYPE_UPSCALE_GET_JITTER_OFFSET = 0x00010005u,
    FFX_API_DESC_TYPE_UPSCALE_CONFIGURE = 0x00010006u,
    FFX_API_DESC_TYPE_GET_PROVIDER_VERSION = 0x00000001u
};

enum {
    FFX_UPSCALE_QUALITY_MODE_NATIVEAA = 0,
    FFX_UPSCALE_QUALITY_MODE_QUALITY = 1,          // 1.5x
    FFX_UPSCALE_QUALITY_MODE_BALANCED = 2,         // 1.7x
    FFX_UPSCALE_QUALITY_MODE_PERFORMANCE = 3,      // 2.0x
    FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE = 4 // 3.0x
};

enum {
    FFX_UPSCALE_ENABLE_GPU_COMPUTE = 1u << 8
};

typedef struct ffxApiHeader {
    uint64_t type;
    struct ffxApiHeader* pNext;
} ffxApiHeader;

typedef struct ffxCreateContextDescUpscale {
    ffxApiHeader header;
    uint32_t flags;
    uint32_t maxRenderWidth;
    uint32_t maxRenderHeight;
    uint32_t maxUpscaleWidth;
    uint32_t maxUpscaleHeight;
} ffxCreateContextDescUpscale;

typedef struct ffxDispatchDescUpscale {
    ffxApiHeader header;
    const uint8_t* colorRgba8;   // renderWidth * renderHeight * 4
    uint8_t* outputRgba8;        // upscaleWidth * upscaleHeight * 4
    uint32_t renderWidth;
    uint32_t renderHeight;
    uint32_t upscaleWidth;
    uint32_t upscaleHeight;
    float jitterOffsetX;
    float jitterOffsetY;
    float sharpness;
    uint32_t reset;
    uint64_t* outFrameHash;
} ffxDispatchDescUpscale;

typedef struct ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode {
    ffxApiHeader header;
    uint32_t qualityMode;
    float* pOutUpscaleRatio;
} ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode;

typedef struct ffxQueryDescUpscaleGetRenderResolutionFromQualityMode {
    ffxApiHeader header;
    uint32_t displayWidth;
    uint32_t displayHeight;
    uint32_t qualityMode;
    uint32_t* pOutRenderWidth;
    uint32_t* pOutRenderHeight;
} ffxQueryDescUpscaleGetRenderResolutionFromQualityMode;

typedef struct ffxQueryDescUpscaleGetJitterPhaseCount {
    ffxApiHeader header;
    int32_t renderWidth;
    int32_t displayWidth;
    int32_t* pOutPhaseCount;
} ffxQueryDescUpscaleGetJitterPhaseCount;

typedef struct ffxQueryDescUpscaleGetJitterOffset {
    ffxApiHeader header;
    int32_t index;
    int32_t phaseCount;
    float* pOutX;
    float* pOutY;
} ffxQueryDescUpscaleGetJitterOffset;

typedef struct ffxConfigureDescUpscale {
    ffxApiHeader header;
    float sharpness;
    uint32_t enableSharpening;
} ffxConfigureDescUpscale;

typedef struct ffxQueryDescGetProviderVersion {
    ffxApiHeader header;
    uint64_t versionId;
    const char* versionName;
} ffxQueryDescGetProviderVersion;

// amd_fidelityfx_upscaler_xbox.dll provider exports
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxUpscalerCreateContext(
    ffxContext* context,
    ffxApiHeader* desc);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxUpscalerDestroyContext(
    ffxContext* context);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxUpscalerConfigure(
    ffxContext* context,
    const ffxApiHeader* desc);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxUpscalerQuery(
    ffxContext* context,
    ffxApiHeader* desc);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxUpscalerDispatch(
    ffxContext* context,
    const ffxApiHeader* desc);

// amd_fidelityfx_loader_xbox.dll public entry points
BLACKWALL_FFX_LOADER_API ffxReturnCode_t ffxCreateContext(
    ffxContext* context,
    ffxApiHeader* desc,
    const void* memCb);
BLACKWALL_FFX_LOADER_API ffxReturnCode_t ffxDestroyContext(
    ffxContext* context,
    const void* memCb);
BLACKWALL_FFX_LOADER_API ffxReturnCode_t ffxConfigure(
    ffxContext* context,
    const ffxApiHeader* desc);
BLACKWALL_FFX_LOADER_API ffxReturnCode_t ffxQuery(
    ffxContext* context,
    ffxApiHeader* desc);
BLACKWALL_FFX_LOADER_API ffxReturnCode_t ffxDispatch(
    ffxContext* context,
    const ffxApiHeader* desc);

#ifdef __cplusplus
}
#endif
