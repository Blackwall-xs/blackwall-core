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
    FFX_API_DESC_TYPE_GET_PROVIDER_VERSION = 0x00000001u,

    // FSR 2/3 temporal surface. These ids are this provider's own numbering:
    // the effect dispatch takes render-resolution depth, motion vectors, a
    // reactive mask and the transparency-and-composition mask, and it carries
    // the per-frame jitter the upscaler reprojects with.
    FFX_API_DESC_TYPE_UPSCALE_DISPATCH_TEMPORAL = 0x00010007u,
    FFX_API_DESC_TYPE_UPSCALE_TEMPORAL_STATS = 0x00010008u,

    // The DX12 dispatch shape: the render and upscale images are the title's own
    // ID3D12Resource buffers and the work is recorded onto the title's own
    // ID3D12GraphicsCommandList, so no pixel crosses the CPU boundary.
    FFX_API_DESC_TYPE_UPSCALE_DISPATCH_DX12 = 0x00010009u,

    // The FfxApi backend and swap descriptors: the create description's pNext
    // may carry a device the title already owns, and the loader's swap entry
    // point carries the device that replaces it.
    FFX_API_DESC_TYPE_CREATE_BACKEND_DX12 = 0x00020001u,
    FFX_API_DESC_TYPE_SWAP_DEVICE = 0x00020002u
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

// The host interfaces the DX12 dispatch names. They are declared as incomplete
// types here because this header is the ABI a title imports, not a header that
// pulls in d3d12.h; a caller that has the interfaces passes its own pointers.
struct ID3D12Resource;
struct ID3D12GraphicsCommandList;

// The DX12 dispatch: the same upscale as ffxDispatchDescUpscale, with the render
// and upscale images held in the title's own ID3D12Resource buffers instead of
// CPU memory. The provider binds them as byte-addressed buffers at the offsets
// given, records the dispatch onto `commandList` (whose state the caller owns)
// and leaves the resources in the states it was told they were in. A null
// `commandList` asks the provider to submit the work on its own queue; a resource
// that is not a buffer is refused with FFX_API_RETURN_ERROR_PARAMETER rather than
// read as one.
typedef struct ffxDispatchDescUpscaleDx12 {
    ffxApiHeader header;
    struct ID3D12Resource* color;               // render-resolution RGBA8 buffer
    struct ID3D12Resource* output;              // upscale-resolution RGBA8 buffer
    // The title's list, or null. A TEXTURE2D dispatch binds the upscaler's own
    // shader-visible CBV/SRV/UAV descriptor heap on this list for the dispatch;
    // D3D12 cannot query the heaps already bound to a list, so the caller must
    // rebind its own descriptor heap before using its own descriptor tables on
    // the list afterwards. The byte-addressed buffer path leaves the bound
    // descriptor heaps untouched.
    struct ID3D12GraphicsCommandList* commandList;
    uint32_t colorState;    // D3D12_RESOURCE_STATES `color` is in
    uint32_t outputState;   // D3D12_RESOURCE_STATES `output` is in
    uint32_t colorOffset;   // byte offset of the render image inside `color`
    uint32_t outputOffset;  // byte offset of the upscale image inside `output`
    uint32_t renderWidth;
    uint32_t renderHeight;
    uint32_t upscaleWidth;
    uint32_t upscaleHeight;
    float jitterOffsetX;
    float jitterOffsetY;
    float sharpness;
    uint32_t enableSharpening;
    uint32_t reset;
} ffxDispatchDescUpscaleDx12;

// A device the title already created, attached through the create
// description's pNext (FFX_API_DESC_TYPE_CREATE_BACKEND_DX12). A context
// created without one uses the runner's own device.
typedef struct ffxCreateBackendDX12Desc {
    ffxApiHeader header;
    void* device;  // ID3D12Device*
} ffxCreateBackendDX12Desc;

// FSR 2/3 temporal history input.
//
// `depth` is one float per render pixel, 0 at the near plane and 1 at the far
// plane. `motionVectors` is two floats per render pixel and holds the delta
// from this frame's render position to the same surface point's render
// position in the previous frame, in render pixels; the scale fields multiply
// it and a zero scale means 1.0. `reactive` and `transparency` are one byte per
// render pixel and may be null; `reactive` is how much of the current frame is
// new (255 discards history there), `transparency` how opaque a composition
// mask makes it.
//
// `reset` discards the accumulated history before this frame is accumulated: a
// camera cut, a teleport or the first frame after a context is created.
typedef struct ffxDispatchDescUpscaleTemporal {
    ffxApiHeader header;
    const uint8_t* colorRgba8;      // renderWidth * renderHeight * 4
    const float* depth;             // renderWidth * renderHeight
    const float* motionVectors;     // renderWidth * renderHeight * 2
    const uint8_t* reactive;        // optional, renderWidth * renderHeight
    const uint8_t* transparency;    // optional, renderWidth * renderHeight
    uint8_t* outputRgba8;           // upscaleWidth * upscaleHeight * 4
    uint32_t renderWidth;
    uint32_t renderHeight;
    uint32_t upscaleWidth;
    uint32_t upscaleHeight;
    float jitterOffsetX;
    float jitterOffsetY;
    float motionVectorScaleX;
    float motionVectorScaleY;
    float frameTimeDelta;
    float preExposure;
    float sharpness;
    uint32_t reset;
    uint32_t enableSharpening;
    uint64_t* outFrameHash;
} ffxDispatchDescUpscaleTemporal;

// What the accumulation did, so a caller can see the history it keeps instead
// of inferring it from pixels. Every out pointer may be null.
typedef struct ffxQueryDescUpscaleTemporalStats {
    ffxApiHeader header;
    uint64_t* pOutFramesDispatched;   // temporal dispatches on this context
    uint32_t* pOutHistorySamples;     // frames accumulated in history now
    uint32_t* pOutMaxHistorySamples;  // ceiling the accumulator saturates at
    uint64_t* pOutHistoryResets;      // dispatches that discarded history
    uint32_t* pOutDisocclusionPixels; // last dispatch's rejected pixels
    uint32_t* pOutReactivePixels;     // last dispatch's reactive pixels
    uint32_t* pOutReprojectedPixels;  // last dispatch's history-sampled pixels
    uint64_t* pOutGpuDispatches;      // dispatches the D3D12 compute path ran
} ffxQueryDescUpscaleTemporalStats;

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

// FSR 2 provider entries. The quality-mode helpers are the ones a title calls
// to pick its render resolution and its jitter sequence; the context entries
// own a temporal history and dispatch the accumulation described above.
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxFsr2GetUpscaleRatioFromQualityMode(
    uint32_t qualityMode,
    float* pOutUpscaleRatio);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxFsr2GetRenderResolutionFromQualityMode(
    uint32_t displayWidth,
    uint32_t displayHeight,
    uint32_t qualityMode,
    uint32_t* pOutRenderWidth,
    uint32_t* pOutRenderHeight);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxFsr2GetJitterPhaseCount(
    int32_t renderWidth,
    int32_t displayWidth,
    int32_t* pOutPhaseCount);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxFsr2GetJitterOffset(
    int32_t index,
    int32_t phaseCount,
    float* pOutX,
    float* pOutY);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxFsr2ContextCreate(
    ffxContext* context,
    const ffxApiHeader* desc);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxFsr2ContextDestroy(
    ffxContext* context);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxFsr2ContextDispatch(
    ffxContext* context,
    const ffxApiHeader* desc);

// FSR 3 provider entries. FSR 3 accumulates the same history as FSR 2 with its
// own jitter phase count and its own context lifetime.
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxFsr3GetJitterPhaseCount(
    int32_t renderWidth,
    int32_t displayWidth,
    int32_t* pOutPhaseCount);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxFsr3ContextCreate(
    ffxContext* context,
    const ffxApiHeader* desc);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxFsr3ContextDestroy(
    ffxContext* context);
BLACKWALL_FFX_UPSCALER_API ffxReturnCode_t ffxFsr3ContextDispatch(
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
// Replaces the device behind a live context. `desc` is an
// ffxCreateBackendDX12Desc with FFX_API_DESC_TYPE_SWAP_DEVICE.
BLACKWALL_FFX_LOADER_API ffxReturnCode_t ffxSwapDevice(
    ffxContext* context,
    const ffxApiHeader* desc);

#ifdef __cplusplus
}
#endif
