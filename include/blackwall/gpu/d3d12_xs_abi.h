// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <cstddef>
#include <cstdio>

#include "blackwall/gdk/xgameruntime_abi.h"

#if defined(_WIN32)
#  if defined(BLACKWALL_BUILDING_D3D12_XS)
#    define BLACKWALL_D3D12_API __declspec(dllexport)
#  else
#    define BLACKWALL_D3D12_API __declspec(dllimport)
#  endif
#  if defined(BLACKWALL_BUILDING_XBOX_BVH)
#    define BLACKWALL_BVH_API __declspec(dllexport)
#  else
#    define BLACKWALL_BVH_API __declspec(dllimport)
#  endif
#else
#  define BLACKWALL_D3D12_API
#  define BLACKWALL_BVH_API
#endif

extern "C" {

// ---------------------------------------------------------------------------
// Scarlett D3D12_XS ABI enums and structs
// ---------------------------------------------------------------------------
enum D3D12XBOX_PROCESS_DEBUG_FLAGS : uint32_t {
    D3D12XBOX_PROCESS_DEBUG_FLAG_NONE = 0x0,
    D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG = 0x1,
    D3D12XBOX_PROCESS_DEBUG_FLAG_INSTRUMENTED = 0x2,
    D3D12XBOX_PROCESS_DEBUG_FLAG_ENABLE_COMMON_STATE_PROMOTION = 0x4,
};

enum D3D12XBOX_FRAME_INTERVAL : uint32_t {
    D3D12XBOX_FRAME_INTERVAL_NONE = 0,
    D3D12XBOX_FRAME_INTERVAL_60_HZ = 1,
    D3D12XBOX_FRAME_INTERVAL_30_HZ = 2,
    D3D12XBOX_FRAME_INTERVAL_24_HZ = 3,
    D3D12XBOX_FRAME_INTERVAL_120_HZ = 4,
};

enum D3D12XBOX_FRAME_EVENT : uint32_t {
    D3D12XBOX_FRAME_EVENT_ORIGIN = 0,
    D3D12XBOX_FRAME_EVENT_VSYNC = 1,
};

enum D3D12XBOX_PRESENT_FLAGS : uint32_t {
    D3D12XBOX_PRESENT_FLAG_NONE = 0x0,
    D3D12XBOX_PRESENT_FLAG_IMMEDIATE = 0x1,
    D3D12XBOX_PRESENT_FLAG_ALLOW_TEARING = 0x2,
};

enum D3D12XBOX_RT_BACKEND : uint32_t {
    D3D12XBOX_RT_BACKEND_NONE = 0,
    D3D12XBOX_RT_BACKEND_HARDWARE_DXR = 1,
    D3D12XBOX_RT_BACKEND_SOFTWARE_BVH = 2,
};

enum D3D12XBOX_GPU_BACKEND : uint32_t {
    D3D12XBOX_GPU_BACKEND_NONE = 0,
    D3D12XBOX_GPU_BACKEND_D3D12 = 1,
    D3D12XBOX_GPU_BACKEND_VULKAN = 2,
    D3D12XBOX_GPU_BACKEND_VKD3D_PROTON = 3,
};

typedef struct D3D12XBOX_BACKEND_INFO {
    uint32_t ActiveBackend;
    uint32_t VulkanAvailable;
    uint32_t Vkd3dProtonAvailable;
    uint32_t VulkanApiVersion;
    uint32_t SupportsRayTracingPipeline;
    uint32_t SupportsRayQuery;
    char AdapterName[128];
} D3D12XBOX_BACKEND_INFO;

enum D3D12XBOX_AS_TYPE : uint32_t {
    D3D12XBOX_AS_TYPE_TOP_LEVEL = 0,
    D3D12XBOX_AS_TYPE_BOTTOM_LEVEL = 1,
};

enum D3D12XBOX_AS_BUILD_FLAGS : uint32_t {
    D3D12XBOX_AS_BUILD_FLAG_NONE = 0x0,
    D3D12XBOX_AS_BUILD_FLAG_ALLOW_UPDATE = 0x1,
    D3D12XBOX_AS_BUILD_FLAG_ALLOW_COMPACTION = 0x2,
    D3D12XBOX_AS_BUILD_FLAG_PREFER_FAST_TRACE = 0x4,
    D3D12XBOX_AS_BUILD_FLAG_PREFER_FAST_BUILD = 0x8,
    D3D12XBOX_AS_BUILD_FLAG_PERFORM_UPDATE = 0x20,
};

typedef uint64_t D3D12XBOX_FRAME_PIPELINE_TOKEN;
constexpr D3D12XBOX_FRAME_PIPELINE_TOKEN D3D12XBOX_FRAME_PIPELINE_TOKEN_NULL = 0;

struct D3D12XBOX_CREATE_DEVICE_PARAMETERS {
    uint32_t Version;
    uint32_t ProcessDebugFlags;
    uint32_t GraphicsCommandQueueRingSizeBytes;
    uint32_t GraphicsScratchMemorySizeBytes;
    uint32_t ComputeScratchMemorySizeBytes;
    uint32_t PreferWarp;
};

struct D3D12XBOX_PRESENT_PLANE_PARAMETERS {
    uint32_t Width;
    uint32_t Height;
    uint64_t Token;
};

struct D3D12XBOX_PRESENT_PARAMETERS {
    D3D12XBOX_FRAME_PIPELINE_TOKEN Token;
    uint32_t PlaneCount;
    uint32_t Flags;
    const D3D12XBOX_PRESENT_PLANE_PARAMETERS* Planes;
    void* CommandQueue;  // Optional ID3D12CommandQueue*
};

struct D3D12XBOX_FRAME_STATISTICS {
    uint64_t PresentedFrameCount;
    D3D12XBOX_FRAME_PIPELINE_TOKEN LastPresentedToken;
    D3D12XBOX_FRAME_PIPELINE_TOKEN LastIssuedToken;
    uint32_t IntervalHz;
    uint32_t Suspended;
    uint64_t LastFrameDurationUs;
};

struct D3D12XBOX_CAPABILITIES {
    uint32_t RaytracingTier;  // 0 = none, 10 = 1.0, 11 = 1.1
    uint32_t IsWarpAdapter;
    uint32_t MaxRenderWidth;
    uint32_t MaxRenderHeight;
    char AdapterName[128];
};

struct D3D12XBOX_RAYTRACING_CAPABILITIES {
    uint32_t HardwareRaytracingTier;  // 0 = none, 10 = 1.0, 11 = 1.1
    uint32_t ActiveBackend;           // D3D12XBOX_RT_BACKEND
    uint32_t SupportsInlineRaytracing;
    uint32_t MaxRecursionDepth;
    char AdapterName[128];
};

struct D3D12XBOX_RT_AS_PREBUILD_INFO {
    uint64_t ResultDataMaxSizeInBytes;
    uint64_t ScratchDataSizeInBytes;
    uint64_t UpdateScratchDataSizeInBytes;
};

struct D3D12XBOX_RT_AS_INPUTS {
    uint32_t Type;        // D3D12XBOX_AS_TYPE
    uint32_t Flags;       // D3D12XBOX_AS_BUILD_FLAGS
    uint32_t NumDescs;    // Triangle count (BLAS) or instance/BLAS count (TLAS)
    uint32_t Reserved;
};

struct SCARLETT_BVH_TRIANGLE {
    float v0[3];
    float v1[3];
    float v2[3];
    float color[3];
    float reflectivity;
};

struct SCARLETT_BVH_BUILD_DESC {
    const SCARLETT_BVH_TRIANGLE* Triangles;
    uint32_t TriangleCount;
    uint32_t BuildFlags;
};

struct SCARLETT_RT_DISPATCH_DESC {
    uint32_t Width;
    uint32_t Height;
    float CameraPos[3];
    float CameraLookAt[3];
    float LightPos[3];
    uint32_t MaxBounces;
};

struct D3D12XBOX_RT_AS_BUILD_DESC {
    D3D12XBOX_RT_AS_INPUTS Inputs;
    const SCARLETT_BVH_TRIANGLE* Triangles;  // Used when Type == BOTTOM_LEVEL
    const uint64_t* BlasHandles;             // Used when Type == TOP_LEVEL
};

struct SCARLETT_BVH_STATS {
    uint32_t NodeCount;
    uint32_t TriangleCount;
    float BoundsMin[3];
    float BoundsMax[3];
};

struct SCARLETT_RAY_DESC {
    float Origin[3];
    float TMin;
    float Direction[3];
    float TMax;
};

struct SCARLETT_RAY_HIT {
    uint32_t Hit;
    uint32_t TriangleIndex;
    float T;
    float U;
    float V;
    float Normal[3];
};

// ---------------------------------------------------------------------------
// d3d12_xs.dll — Verified Xbox Series X|S entry points (from EmbeddedXvd)
// ---------------------------------------------------------------------------
BLACKWALL_D3D12_API int32_t BLACKWALL_GDK_CALLBACK D3D12XboxCreateDevice(
    void* pAdapter,
    const D3D12XBOX_CREATE_DEVICE_PARAMETERS* pParameters,
    const void* riid,
    void** ppvDevice);
BLACKWALL_D3D12_API void BLACKWALL_GDK_CALLBACK D3D12XboxSetProcessDebugFlags(
    uint32_t flags);
BLACKWALL_D3D12_API uint32_t BLACKWALL_GDK_CALLBACK D3D12XboxGetProcessDebugFlags(void);

// Argument of D3D12ConfigureVirtualMemoryX. Layout and checks taken from the
// console d3d12_xs.dll; the field names are descriptive, not the SDK's.
struct D3D12XS_VIRTUAL_MEMORY_CONFIG {
    uint32_t Flags;           // 0 or 1
    uint32_t SizeIn4MbUnits;  // at most 33
    uint32_t Option;          // a title passes 0xFFFFFFFF
    uint32_t Reserved;
    uint64_t Result0;         // written by the call
    uint64_t Result1;         // written by the call
};
BLACKWALL_D3D12_API int32_t BLACKWALL_GDK_CALLBACK D3D12ConfigureVirtualMemoryX(
    D3D12XS_VIRTUAL_MEMORY_CONFIG* pConfig);
BLACKWALL_D3D12_API int32_t BLACKWALL_GDK_CALLBACK D3D12XsCreateDevice(
    void* pAdapter,
    uint32_t minimumFeatureLevel,
    const void* riid,
    void** ppDevice);
BLACKWALL_D3D12_API int32_t BLACKWALL_GDK_CALLBACK D3D12XsGetDebugInterface(
    const void* riid,
    void** ppvDebug);
BLACKWALL_D3D12_API int32_t BLACKWALL_GDK_CALLBACK D3D12XsSerializeRootSignature(
    const void* pRootSignature,
    uint32_t version,
    void** ppBlob,
    void** ppErrorBlob);
BLACKWALL_D3D12_API int32_t BLACKWALL_GDK_CALLBACK D3D12XsSerializeVersionedRootSignature(
    const void* pRootSignature,
    void** ppBlob,
    void** ppErrorBlob);
BLACKWALL_D3D12_API int32_t BLACKWALL_GDK_CALLBACK D3D12XsCreateRootSignatureDeserializer(
    const void* pSrcData,
    size_t srcDataSizeInBytes,
    const void* pRootSignatureDeserializerInterface,
    void** ppRootSignatureDeserializer);
BLACKWALL_D3D12_API int32_t BLACKWALL_GDK_CALLBACK D3D12XsEnableExperimentalFeatures(
    uint32_t numFeatures,
    const void* pIIDs,
    void* pConfigurationStructs,
    uint32_t* pConfigurationStructSizes);

// The host's `ID3D12Device5` behind the title's device, so that a helper of
// the title's (the console's `XboxBvhBuilder`) builds its acceleration
// structures on the same device the title's own commands run on.  The
// reference is counted; the caller releases it.
BLACKWALL_D3D12_API void* BlackwallGetNativeDevice5(void* xbox_device);

// Issue #1070: releases every device the run left open and the COM-held shim
// state that hangs off it, while d3d12_xs.dll and the host graphics stack are
// still loaded and the Windows loader lock is not held. The runner calls this
// before a boot returns so nothing left is released from DLL_PROCESS_DETACH.
// A second call is a no-op.
BLACKWALL_D3D12_API void BLACKWALL_GDK_CALLBACK BlackwallShutdownD3D12Shim(void);

// ---------------------------------------------------------------------------
// Blackwall synthetic handle-based test harness APIs (NOT retail Xbox ABI)
// ---------------------------------------------------------------------------
// i378: how many guarded graphics pipeline compiles this process has asked
// for, the pool's workers included. A diagnostic for the shim tests: with the
// pool armed and the shader-heap ceiling off, one unique state is one compile,
// so a count above that says a path compiled a state twice and left the first
// one behind unreleased. The reset lets a test start from a known count.
BLACKWALL_D3D12_API uint64_t BlackwallGraphicsCompileCount();
BLACKWALL_D3D12_API void BlackwallResetGraphicsCompileCount();
// Issue #1189 test harness probe (NOT retail Xbox ABI): arms a one-shot fault
// in the next guarded root-signature serializer body so a device-free test can
// drive the guard's E_FAIL refusal and out-blob clearing. Zero disarms an
// unspent arm; a normal run never arms it.
BLACKWALL_D3D12_API void BlackwallArmRootSignatureSerializeFault(int32_t armed);
// How many guarded root-signature serializer faults the shim has contained in
// this process, and a reset for a test that starts from a known count.
BLACKWALL_D3D12_API uint64_t BlackwallRootSignatureSerializeFaultCount();
BLACKWALL_D3D12_API void BlackwallResetRootSignatureSerializeFaultCount();
// Issue #830: how many host exceptions the guest-call boundary has contained in
// this process, a reset for a test that starts from a known count, and a probe
// that runs a caller-supplied step (an intptr_t-returning body with a context)
// through the same boundary the pipeline-state creation and pipeline-cache
// description callbacks use. A null body answers E_INVALIDARG; a throwing step
// answers E_FAIL and increments the count once.
BLACKWALL_D3D12_API uint64_t BlackwallContainedHostExceptionCount();
BLACKWALL_D3D12_API void BlackwallResetContainedHostExceptionCount();
BLACKWALL_D3D12_API intptr_t BlackwallRunGuestCallBoundary(
    const char* call_name,
    intptr_t (*body)(void* context),
    void* context);
// Issue #936: every guest-facing proxy vtable slot runs inside the same
// guest-call exception boundary, with one contained-exception counter per
// helper call site. The families below name every proxy table the shim builds;
// the four converted callbacks and each family print their counts on the
// [STATS] line beside hostexc=<total>, and a diagnostic or test can read one
// slot's own count. Diagnostic and test surface only (NOT retail Xbox ABI).
typedef enum D3D12XBOX_PROXY_VTABLE_FAMILY {
    D3D12XBOX_PROXY_VTABLE_DEVICE = 0,
    D3D12XBOX_PROXY_VTABLE_COMMAND_QUEUE = 1,
    D3D12XBOX_PROXY_VTABLE_GRAPHICS_COMMAND_LIST = 2,
    D3D12XBOX_PROXY_VTABLE_DMA_COMMAND_LIST = 3,
    D3D12XBOX_PROXY_VTABLE_DXGI_DEVICE = 4,
    D3D12XBOX_PROXY_VTABLE_PIPELINE_LIBRARY = 5,
    D3D12XBOX_PROXY_VTABLE_DXGI_OUTPUT = 6,
    D3D12XBOX_PROXY_VTABLE_DXGI_ADAPTER = 7,
    D3D12XBOX_PROXY_VTABLE_DESCRIPTOR_HEAP = 8,
    D3D12XBOX_PROXY_VTABLE_FENCE = 9,
    D3D12XBOX_PROXY_VTABLE_COMMAND_ALLOCATOR = 10,
    D3D12XBOX_PROXY_VTABLE_SIMPLE_OBJECT = 11,
    D3D12XBOX_PROXY_VTABLE_HEAP = 12,
    D3D12XBOX_PROXY_VTABLE_RESOURCE = 13,
    D3D12XBOX_PROXY_VTABLE_FAMILY_COUNT = 14
} D3D12XBOX_PROXY_VTABLE_FAMILY;
// The four callbacks converted by issue #830, each now its own helper call
// site, in the order the [STATS] line prints them.
typedef enum D3D12XBOX_GUEST_CALL_CALLBACK_SITE {
    D3D12XBOX_GUEST_CALL_CREATE_GRAPHICS_PIPELINE_STATE = 0,
    D3D12XBOX_GUEST_CALL_CREATE_COMPUTE_PIPELINE_STATE = 1,
    D3D12XBOX_GUEST_CALL_CREATE_PIPELINE_LIBRARY = 2,
    D3D12XBOX_GUEST_CALL_CREATE_PIPELINE_STATE_CACHE_DESC = 3,
    D3D12XBOX_GUEST_CALL_CALLBACK_SITE_COUNT = 4
} D3D12XBOX_GUEST_CALL_CALLBACK_SITE;
// The contained-exception counts per helper call site: the process-wide total
// (the hostexc= field), the four converted callbacks and one total per proxy
// vtable family (the sum of its slots, read one slot at a time with
// BlackwallProxySlotExceptionCount).
typedef struct D3D12XBOX_GUEST_CALL_EXCEPTION_STATS {
    uint64_t Total;
    uint64_t CallbackSites[D3D12XBOX_GUEST_CALL_CALLBACK_SITE_COUNT];
    uint64_t ProxyFamilies[D3D12XBOX_PROXY_VTABLE_FAMILY_COUNT];
} D3D12XBOX_GUEST_CALL_EXCEPTION_STATS;
BLACKWALL_D3D12_API int32_t BlackwallGetGuestCallExceptionStats(
    D3D12XBOX_GUEST_CALL_EXCEPTION_STATS* out_stats);
BLACKWALL_D3D12_API uint64_t BlackwallProxySlotExceptionCount(uint32_t family, uint32_t slot);
// Test injection on one proxy slot: mode 1 throws a std::exception-derived
// value inside the boundary before the real handler runs, mode 2 throws a
// non-std value. Never armed outside a test; the guard reads one relaxed atomic
// and skips the whole check in a normal run. Arm answers 0 on success, -1 for
// an unknown family or slot, -2 for an unknown mode, -3 when the arm table is
// full; disarm clears every armed slot.
BLACKWALL_D3D12_API int32_t BlackwallArmProxySlotThrow(uint32_t family, uint32_t slot,
                                                       uint32_t mode);
BLACKWALL_D3D12_API void BlackwallDisarmProxySlotThrow(void);
// The handler the built table installs at `slot` of `family`, for every proxy
// vtable family. Returns -1 for an unknown family, a slot past the table or a
// null out pointer; 0 on success.
BLACKWALL_D3D12_API int32_t BlackwallGetProxySlotHandler(uint32_t family, uint32_t slot,
                                                         void** out_handler);
// Issue #832: the pipeline-cache description path counters, process-wide (the
// records seen, the states created, the records refused, the vertex-only
// depth-only states, the record structure blocks skipped and the DXIL and
// signature counters), and a reset for a test that starts from a known count.
// A diagnostic for the shim tests (NOT retail Xbox ABI).
typedef struct D3D12XBOX_PIPELINE_CACHE_DESC_STATS {
    uint64_t Seen;
    uint64_t Created;
    uint64_t Refused;
    uint64_t DepthOnly;
    uint64_t StructBlocks;
    uint64_t DxilRefused;
    uint64_t DxilCallFailed;
    uint64_t DxilPolicyRefused;
    uint64_t DxilUnvalidated;
    uint64_t SigUnderbound;
    uint64_t SigCoverage;
    // Issue #1219: the COM cache-record residency record. ComCreated counts
    // states admitted under the ceiling, ComReused the requests answered from
    // a held state without a new creation, ComSwept the held states a sweep
    // released, ComCeilingRefused the new creations the created-state ceiling
    // refused, and ComResident the states the record holds right now. All zero
    // while BLACKWALL_PSO_EVICT and BLACKWALL_PIPELINE_CREATED_CEILING are off.
    // Issue #1225: ComRecordCalls counts cache-desc record calls answered
    // (reuse hits and creations alike) and ComRecordCeilingRefused the new
    // records the record call ceiling refused; both stay zero while
    // BLACKWALL_PIPELINE_RECORD_CALL_CEILING is unset.
    uint64_t ComCreated;
    uint64_t ComReused;
    uint64_t ComSwept;
    uint64_t ComCeilingRefused;
    uint64_t ComResident;
    uint64_t ComRecordCalls;
    uint64_t ComRecordCeilingRefused;
} D3D12XBOX_PIPELINE_CACHE_DESC_STATS;
BLACKWALL_D3D12_API int32_t BlackwallGetPipelineCacheDescStats(
    D3D12XBOX_PIPELINE_CACHE_DESC_STATS* out_stats);
BLACKWALL_D3D12_API void BlackwallResetPipelineCacheDescStats();
// Issue #1237: frames the shim has presented, so the pre-first-frame window
// status can restore the base title once a real frame has landed. A
// diagnostic probe (NOT retail Xbox ABI).
BLACKWALL_D3D12_API uint64_t BlackwallPresentedFrameCount();
// Issue #576: the lift cache hit and miss counts of a COM device proxy (the
// real-title device or a guest device). Returns 0 and writes the counts, or -1
// for a pointer that is not a device proxy this shim made.
BLACKWALL_D3D12_API int32_t BlackwallGetProxyLiftCacheStats(
    void* xbox_device,
    uint64_t* out_hits,
    uint64_t* out_misses);
// Issue #831: the fixed-function state the pipeline-cache description callback
// last built into its host graphics description, plus that callback's decoded
// and defaulted record counters, so a harness can assert that a record's own
// fixed-function fields reached the description. A synthetic test harness probe
// (NOT retail Xbox ABI). The enum-valued members carry the host's numeric
// D3D12_* values, and the blend/format members are indexed by render target.
// Returns 0 and writes the snapshot, or -1 on a host without a D3D12 device.
typedef struct D3D12XBOX_CACHE_DESC_FIXED_FUNCTION {
    uint32_t FillMode;
    uint32_t CullMode;
    uint32_t FrontCounterClockwise;
    uint32_t DepthClipEnable;
    uint32_t MultisampleEnable;
    uint32_t AntialiasedLineEnable;
    uint32_t ForcedSampleCount;
    uint32_t ConservativeRaster;
    uint32_t DepthEnable;
    uint32_t DepthWriteMask;
    uint32_t DepthFunc;
    uint32_t StencilEnable;
    uint32_t StencilReadMask;
    uint32_t StencilWriteMask;
    uint32_t FrontFaceStencilFailOp;
    uint32_t FrontFaceStencilDepthFailOp;
    uint32_t FrontFaceStencilPassOp;
    uint32_t FrontFaceStencilFunc;
    uint32_t BackFaceStencilFailOp;
    uint32_t BackFaceStencilDepthFailOp;
    uint32_t BackFaceStencilPassOp;
    uint32_t BackFaceStencilFunc;
    uint32_t IndependentBlendEnable;
    uint32_t BlendEnable[8];
    uint32_t SrcBlend[8];
    uint32_t DestBlend[8];
    uint32_t BlendOp[8];
    uint32_t SrcBlendAlpha[8];
    uint32_t DestBlendAlpha[8];
    uint32_t BlendOpAlpha[8];
    uint32_t RenderTargetWriteMask[8];
    uint32_t NumRenderTargets;
    uint32_t RTVFormats[8];
    uint32_t DSVFormat;
    uint32_t SampleCount;
    uint32_t SampleQuality;
    uint32_t PrimitiveTopologyType;
    uint32_t DecodedFields;
    uint32_t DefaultedFields;
    uint32_t DecodedRecords;
    uint32_t DefaultedRecords;
} D3D12XBOX_CACHE_DESC_FIXED_FUNCTION;
BLACKWALL_D3D12_API int32_t BlackwallGetLastCacheDescFixedFunction(
    D3D12XBOX_CACHE_DESC_FIXED_FUNCTION* out_state);
// Issue #751: the counters of the ray tracing unbuilt-structure policy,
// process-wide (drops, clears and build generations seen) and a reset that
// zeroes the counters, the build generation record and the one-time log flag.
// A diagnostic for the shim tests; a run reads the same numbers from the
// `[Blackwall][rt-unbuilt]` line the first drop logs.
typedef struct D3D12XBOX_RT_UNBUILT_COUNTERS {
    uint64_t Drops;
    uint64_t Clears;
    uint64_t BuildsSeen;
    // Issue #929: per-command-list visibility counters.
    uint64_t EarlierVersionBinds;
    uint64_t UnsubmittedRefusals;
} D3D12XBOX_RT_UNBUILT_COUNTERS;
BLACKWALL_D3D12_API int32_t D3D12XboxGetRtUnbuiltPolicyCounters(
    D3D12XBOX_RT_UNBUILT_COUNTERS* out_counters);
BLACKWALL_D3D12_API void D3D12XboxResetRtUnbuiltPolicyState();
BLACKWALL_D3D12_API int32_t D3D12XboxCreateSyntheticDevice(
    const D3D12XBOX_CREATE_DEVICE_PARAMETERS* params,
    uint64_t* out_device_handle);
// Issue #1227: the XDisplay Capture bridge. Copies the last presented back
// buffer into one size-capped image and one small capture record beside the
// frame log, and answers the written image path. Returns 0 on success or the
// named `ScreenshotStatus` value of frame_capture.h on a fail-closed refusal
// (`no-swapchain-yet`, `oversize`, `unsupported-format`, `no-run-directory`,
// `readback-failed` or `write-failed`); a refusal writes nothing.
BLACKWALL_D3D12_API int32_t BLACKWALL_GDK_CALLBACK BlackwallXDisplayCapture(
    const char* requested_name,
    char* out_path,
    size_t out_path_capacity,
    size_t* out_path_used,
    char* out_reason,
    size_t out_reason_capacity);
BLACKWALL_D3D12_API int32_t D3D12XboxDestroyDevice(uint64_t device_handle);
BLACKWALL_D3D12_API int32_t D3D12XboxGetNativeDevice(
    uint64_t device_handle,
    void** out_id3d12_device);
// A title-facing device proxy over the handle-based device's own host device,
// so a harness can drive the guest COM command-list path a real title calls
// against the same device the handle APIs describe. Reference counted; release
// it through its own vtable (slot 2).
BLACKWALL_D3D12_API int32_t D3D12XboxCreateGuestDevice(
    uint64_t device_handle,
    void** out_guest_device);
// Issue #846: a title-facing device proxy with no host adapter, so a harness can
// drive the null-device paths on the guest COM surface. A command-allocator
// creation on it answers success with the inert allocator. Reference counted;
// release it through its own vtable (slot 2).
BLACKWALL_D3D12_API int32_t D3D12XboxCreateNullHostGuestDevice(
    void** out_guest_device);
BLACKWALL_D3D12_API int32_t D3D12XboxQueryCapabilities(
    uint64_t device_handle,
    D3D12XBOX_CAPABILITIES* out_caps);
BLACKWALL_D3D12_API int32_t D3D12XboxQueryRaytracingCapabilities(
    uint64_t device_handle,
    D3D12XBOX_RAYTRACING_CAPABILITIES* out_rt_caps);
BLACKWALL_D3D12_API int32_t D3D12XboxQueryBackendInfo(
    uint64_t device_handle,
    D3D12XBOX_BACKEND_INFO* out_info);
BLACKWALL_D3D12_API int32_t D3D12XboxExecuteVulkanBufferCopy(
    uint64_t device_handle,
    uint32_t byte_size);
// The live present path on the Vulkan backend (stage F53). The window handed
// here is the present target; the first call creates the swap chain and the
// bring-up pipeline on it, and every call records one D3D12.X frame on the
// acquired image and presents it on the host's Vulkan device. `out_pixel_hash`
// is the FNV-1a of the texels the frame left in the presented image, so a caller
// can tell a drawn frame from a cleared one, and `out_translated_commands` says
// how many Vulkan commands the frame's D3D12.X command list became. A device
// created on the D3D12 backend has no such path and answers -3.
BLACKWALL_D3D12_API int32_t D3D12XboxPresentVulkanFrame(
    uint64_t device_handle,
    void* window,
    uint32_t width,
    uint32_t height,
    uint64_t* out_pixel_hash,
    uint32_t* out_translated_commands);
BLACKWALL_D3D12_API int32_t D3D12XboxSetFrameIntervalX(
    uint64_t device_handle,
    uint32_t interval,
    uint32_t flags);
BLACKWALL_D3D12_API int32_t D3D12XboxScheduleFrameEventX(
    uint64_t device_handle,
    uint32_t frame_event,
    uint64_t offset_us,
    void* event_handle);
BLACKWALL_D3D12_API int32_t D3D12XboxWaitFrameEventX(
    uint64_t device_handle,
    uint64_t* out_frame_token);
BLACKWALL_D3D12_API int32_t D3D12XboxWaitFrameEventXEx(
    uint64_t device_handle,
    uint32_t frame_event,
    uint32_t timeout_ms,
    D3D12XBOX_FRAME_PIPELINE_TOKEN* out_frame_token);
BLACKWALL_D3D12_API int32_t D3D12XboxRenderTestTriangle(
    uint64_t device_handle,
    uint32_t width,
    uint32_t height,
    const char* optional_ppm_path,
    uint64_t* out_pixel_hash);
BLACKWALL_D3D12_API int32_t D3D12XboxPresentX(
    uint64_t device_handle,
    const D3D12XBOX_PRESENT_PLANE_PARAMETERS* plane);
BLACKWALL_D3D12_API int32_t D3D12XboxPresentXParams(
    uint64_t device_handle,
    const D3D12XBOX_PRESENT_PARAMETERS* params);
BLACKWALL_D3D12_API int32_t D3D12XboxGetFrameStatisticsX(
    uint64_t device_handle,
    D3D12XBOX_FRAME_STATISTICS* out_stats);

// ---------------------------------------------------------------------------
// F21: the present schedule
// ---------------------------------------------------------------------------
//
// A present is paced to a slot one interval after the slot before it. The
// interval is what the title asked for with `SetFrameIntervalX`, and the clock
// that holds the frame is the display's own vblank (`IDXGIOutput::WaitForVBlank`
// on the swap chain's output, which is what hardware VSync is) when that output
// answers one, and the runner's high-resolution timer when it does not. The
// schedule never bursts to catch up: a frame that runs long re-bases it.
//
// `PacingHeldBy` is the clock that held the last frame, `MissedFrames` counts
// slots that went by before a present began and `LateFrames` the frames that
// began in the second half of their own interval, so a run's smoothness is a
// number rather than an impression. The latency figures are measured from the
// frame's slot to the present's completion.
typedef struct D3D12XBOX_PRESENT_PACING_STATS {
    uint64_t FramesPresented;
    uint64_t FramesRefused;   // the host refused the present (a lost output)
    uint64_t VblankWaits;     // frames handed to the output's own vblank
    uint64_t VblankFailures;  // an output that stopped answering WaitForVBlank
    uint64_t SoftwareWaits;   // frames the runner's timer held to their slot
    uint64_t MissedFrames;
    uint64_t LateFrames;
    uint64_t LastPresentLatencyUs;
    uint64_t MaxPresentLatencyUs;
    uint64_t AveragePresentLatencyUs;
    uint32_t PacingBudgetUs;  // the interval a frame is held to, 0 when unpaced
    uint32_t RefreshHz;       // the output's rate, 0 when the host had none
    uint32_t HardwareVblank;  // 1 while the frame is held by the output
    uint32_t PacingHeldBy;    // 0 unpaced, 1 the timer, 2 the output's vblank
} D3D12XBOX_PRESENT_PACING_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetPresentPacingStats(
    D3D12XBOX_PRESENT_PACING_STATS* out_stats);
// Clears the counters. The schedule itself is not restarted: the next frame is
// still measured from the slot the frame before it took.
BLACKWALL_D3D12_API int32_t D3D12XboxResetPresentPacingStats(void);

// Issue #834: the published maximum-frames cap (BLACKWALL_MAX_FRAMES) as the
// present path applied it. MaxFrames is the resolved limit (0 when unset or
// invalid), FramesPresented counts presented frames while the cap is set and
// MaxFramesStops counts the stop requests the cap raised. A run with the
// switch unset keeps every counter at zero.
// Issue #1110: DeviceLostStops counts the stop requests the removal latch
// raised behind BLACKWALL_STOP_ON_DEVICE_REMOVAL and DeviceLostHresult carries
// the removal reason the first one named, so the runner's stop monitor can
// tell a device-removal stop from a frame-cap stop. Both stay zero with the
// switch unset.
typedef struct D3D12XBOX_FRAME_CAP_STATS {
    uint32_t MaxFrames;
    uint32_t Reserved;
    uint64_t FramesPresented;
    uint64_t MaxFramesStops;
    uint64_t DeviceLostStops;
    int32_t DeviceLostHresult;
    uint32_t DeviceLostReserved;
} D3D12XBOX_FRAME_CAP_STATS;
BLACKWALL_D3D12_API int32_t D3D12XboxGetFrameCapStats(
    D3D12XBOX_FRAME_CAP_STATS* out_stats);
// Test-only: clears the cached switch answers and the stop counters so a test
// can exercise a second cap value or arm the removal stop in the same process.
BLACKWALL_D3D12_API void BlackwallResetFrameCapForTest(void);
// Issue #834: the runner states which thread entered the guest so the present
// path can tell a stop on the guest entry thread (unwound through the guest
// call's SEH frame) from one on a title-created thread (held at the stop point
// until the runner observes the stop and ends the boot cleanly). Called once
// after the shim module loads; zero means the thread is unknown. Issue #1110:
// the device-removal stop shares this handshake.
BLACKWALL_D3D12_API void BlackwallSetFrameCapGuestThread(uint32_t thread_id);

// Issue #625: the diagnostic HUD the present path feeds at frame end behind the
// class B switch BLACKWALL_HUD. Armed is 1 while the switch is armed and
// EveryFrames the parsed cadence; FramesSeen counts presented frames offered to
// the HUD, FramesLogged the frames whose lines went to stderr and ImagesWritten
// the coverage images written to BLACKWALL_HUD_IMAGE. LastFrameIndex and
// LastLineCount describe the last offered frame, LastPsoCreated and
// LastPsoRefused the pipeline-state counters it carried, and LastCostUs,
// MaxCostUs and TotalCostUs are the measured cost of the feed in microseconds.
// A run with the switch unset keeps every counter at zero.
typedef struct D3D12XBOX_DIAGNOSTIC_HUD_STATS {
    uint32_t Armed;
    uint32_t EveryFrames;
    uint64_t FramesSeen;
    uint64_t FramesLogged;
    uint64_t ImagesWritten;
    uint32_t LastFrameIndex;
    uint32_t LastLineCount;
    uint64_t LastCostUs;
    uint64_t MaxCostUs;
    uint64_t TotalCostUs;
    uint32_t LastPsoCreated;
    uint32_t LastPsoRefused;
} D3D12XBOX_DIAGNOSTIC_HUD_STATS;
BLACKWALL_D3D12_API int32_t BlackwallGetDiagnosticHudStats(
    D3D12XBOX_DIAGNOSTIC_HUD_STATS* out_stats);
// Copies the HUD lines of the last offered frame into `buffer`, one per line
// separated by a newline and NUL-terminated: returns the bytes written, or -1
// for a null buffer or zero capacity. A capacity too small truncates the text
// and still NUL-terminates.
BLACKWALL_D3D12_API int32_t BlackwallGetDiagnosticHudLines(char* buffer, uint32_t capacity);
// Test-only: re-reads BLACKWALL_HUD and BLACKWALL_HUD_IMAGE and clears the
// counters so a test can arm and disarm the HUD in one process.
BLACKWALL_D3D12_API void BlackwallResetDiagnosticHudForTest(void);

BLACKWALL_D3D12_API int32_t D3D12XboxSuspendX(
    uint64_t device_handle,
    uint32_t flags);
BLACKWALL_D3D12_API int32_t D3D12XboxResumeX(
    uint64_t device_handle);
BLACKWALL_D3D12_API int32_t D3D12XboxGetResourceAllocationInfo(
    uint64_t device_handle,
    uint64_t width,
    uint32_t height,
    uint32_t dxgi_format,
    uint64_t* out_size_bytes,
    uint64_t* out_alignment);
BLACKWALL_D3D12_API int32_t D3D12XboxGetRaytracingAccelerationStructurePrebuildInfo(
    uint64_t device_handle,
    const D3D12XBOX_RT_AS_INPUTS* inputs,
    D3D12XBOX_RT_AS_PREBUILD_INFO* out_info);
BLACKWALL_D3D12_API int32_t D3D12XboxBuildRaytracingAccelerationStructure(
    uint64_t device_handle,
    const D3D12XBOX_RT_AS_BUILD_DESC* desc,
    uint64_t* out_as_handle);
BLACKWALL_D3D12_API int32_t D3D12XboxDestroyRaytracingAccelerationStructure(
    uint64_t device_handle,
    uint64_t as_handle);

// The host's copy of the guest's memory, and the ranges the title wrote
// into it since the last time they were asked for.  The host's copy is the
// console's shadow: what the title fills on the CPU and what the GPU reads
// have to agree, and only the pages that were written need to be copied.
//
// A buffer resource the runner shadows gets its copy when the title creates it,
// and Map hands that copy out. `D3D12XboxReadBackShadow` then reads the GPU's
// own bytes back into the copy before it answers, because the host's page watch
// does not report a write the GPU made.
BLACKWALL_D3D12_API int32_t D3D12XboxAcquireShadow(
    uint64_t guest_va,
    uint64_t size,
    uint32_t* out_handle);
BLACKWALL_D3D12_API int32_t D3D12XboxTakeShadowDirtyRanges(
    uint64_t guest_va,
    uint64_t* out_ranges,
    uint32_t max_ranges,
    uint32_t* out_count);
BLACKWALL_D3D12_API int32_t D3D12XboxReadBackShadow(
    uint64_t guest_va,
    uint64_t offset,
    uint64_t size,
    void* dst);

// What the per-submission sync of a buffer's shadow did: the copies it recorded
// before a submission, the bytes they carried, the shadowed buffers it found
// clean, and the GPU-to-CPU copies a readback ran. A shadowed buffer is one the
// runner attached a shadow to when the title created it (a buffer the GPU may
// write on a heap the CPU cannot map, held to the runner's own ceilings), so the
// counters say whether that path is carrying the writes it is there for.
//
// The copies are process wide: a shadow belongs to the resource a title's own
// device created, not to a handle-based device.
typedef struct D3D12XBOX_SHADOW_SYNC_STATS {
    // The buffers that hold a shadow right now, and the bytes they cover.
    uint64_t ShadowBuffers;
    uint64_t ShadowBytes;
    // Submissions that recorded at least one copy, and the copy commands and
    // bytes they carried.  `UploadBytes` also counts the bytes a readback staged
    // through the same upload path, so it is the traffic that path carried and
    // not the bytes of the submissions alone.
    uint64_t Uploads;
    uint64_t UploadRanges;
    uint64_t UploadBytes;
    // Shadowed buffers a submission found untouched: nothing was copied for
    // them, which is what keeps an unmodified buffer off the upload path.
    uint64_t SkippedBuffers;
    // Shadows the runner could not hold: a buffer past its per-resource
    // ceiling, or past the device's total, is left to the title.
    uint64_t RefusedBuffers;
    // The GPU-to-CPU readbacks and the bytes they copied back into the CPU's
    // copy.
    uint64_t ReadBacks;
    uint64_t ReadBackBytes;
    // F10: the writebacks decided by what a command list bound where a shader may
    // write. `WritebackBytes` is what those writebacks actually copied back,
    // `WritebackRanges` the copy commands they recorded, and `ElidedWritebacks`/
    // `ElidedBytes` the writebacks a resource nothing was bound to did not need.
    uint64_t WritebackBytes;
    uint64_t WritebackRanges;
    uint64_t ElidedWritebacks;
    uint64_t ElidedBytes;
    // The passes that found a shadow's dirty pages on the GPU, and the bytes they
    // proved changed (which is what the writeback then copied).
    uint64_t GpuDiffPasses;
    uint64_t GpuDiffBytes;
    // F63: the buffers whose resource was created on a GPU_UPLOAD heap (CPU-
    // visible VRAM over Resizable BAR), the ones the host refused at creation
    // (which fell back to the DEFAULT heap they asked for), and the flushes
    // that wrote the dirty bytes straight into the mapped resource - with the
    // ranges and bytes those writes carried. A flush counted here recorded no
    // staging buffer and no copy command.
    uint64_t GpuUploadBuffers;
    uint64_t GpuUploadFallbacks;
    uint64_t GpuUploadFlushes;
    uint64_t GpuUploadFlushRanges;
    uint64_t GpuUploadFlushBytes;
    // Issue #765: the small shadow staging buffers carved from the placed
    // shadow slab allocator and the packed readback staging ranges carved from
    // the streamed buffer range pool, behind the class B switch
    // BLACKWALL_SHADOW_SLAB_ALLOCATOR. `ShadowSlabCarves` and
    // `StreamedRangeCarves` are the requests served from a slab; `*Fallbacks`
    // are the requests that kept the per-buffer committed path (oversized,
    // refused or slab exhausted); `*SlabBytes` is the bytes the live slabs
    // hold; `*Slabs` is the live slab count; `*SlabCreates` and
    // `*SlabReleases` count slabs created and freed once at teardown.
    uint64_t ShadowSlabCarves;
    uint64_t ShadowSlabFallbacks;
    uint64_t ShadowSlabBytes;
    uint64_t ShadowSlabs;
    uint64_t ShadowSlabCreates;
    uint64_t ShadowSlabReleases;
    uint64_t StreamedRangeCarves;
    uint64_t StreamedRangeFallbacks;
    uint64_t StreamedRangeSlabBytes;
    uint64_t StreamedRangeSlabs;
    uint64_t StreamedRangeSlabCreates;
    uint64_t StreamedRangeSlabReleases;
    // Issue #998: generation-tagged immutable range tracking and list-close
    // transient constant fills. `ImmutableRangeFinalized` is the finalized
    // range count, `ImmutableRangeInvalidations` the invalidation calls that
    // dropped a tracked range, and `ImmutableRangeSkips` the submission-side
    // write-watch queries or copies bypassed for immutable bytes.
    // `TransientConstFills` and `TransientConstFillBytes` are the constant
    // table fills and bytes copied on the recording thread at list close, and
    // `TransientConstCloses` the list closes that committed them. All stay zero
    // while their class B switches are off.
    uint64_t ImmutableRangeFinalized;
    uint64_t ImmutableRangeInvalidations;
    uint64_t ImmutableRangeSkips;
    uint64_t TransientConstFills;
    uint64_t TransientConstFillBytes;
    uint64_t TransientConstCloses;
    // Issue #1063: the issue #999 allocator wiring. `GpuUploadSuballocCarves`
    // and `*Fallbacks` count small shadow staging requests served by the
    // 1536-byte GPU_UPLOAD sub-allocator or left to the existing paths, and the
    // slab counters are the GPU_UPLOAD slab resources created, retained and
    // released. `StandingCopySlabAcquires`/`*Releases` count pre-zeroed copy
    // staging slabs leased and returned, and `*Fallbacks` requests that kept
    // the direct copy path. All stay zero while their class B switches are off.
    uint64_t GpuUploadSuballocCarves;
    uint64_t GpuUploadSuballocFallbacks;
    uint64_t GpuUploadSuballocSlabs;
    uint64_t GpuUploadSuballocSlabBytes;
    uint64_t GpuUploadSuballocSlabCreates;
    uint64_t GpuUploadSuballocSlabReleases;
    uint64_t StandingCopySlabAcquires;
    uint64_t StandingCopySlabReleases;
    uint64_t StandingCopySlabFallbacks;
    // Issue #1077: list-close indirect record zeroing and the bounded
    // descriptor-write pre-copy queue. `IndirectCloseZeroedRecords` and
    // `IndirectCloseZeroedWords` are the unused indirect records and count
    // words zeroed when a command list closes, and `IndirectCloseCloses` the
    // closes that zeroed at least one word. `BufaheadPrecopyEnqueued` and
    // `BufaheadPrecopyDrained` are the descriptor write pre-copy entries the
    // queue took and handed out, and `BufaheadPrecopyRefused` the entries its
    // item, byte or per-item caps refused. All stay zero while their class B
    // switches are off.
    uint64_t IndirectCloseZeroedRecords;
    uint64_t IndirectCloseZeroedWords;
    uint64_t IndirectCloseCloses;
    uint64_t BufaheadPrecopyEnqueued;
    uint64_t BufaheadPrecopyDrained;
    uint64_t BufaheadPrecopyRefused;
} D3D12XBOX_SHADOW_SYNC_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetShadowSyncStats(
    D3D12XBOX_SHADOW_SYNC_STATS* out_stats);

// Issue #581: the deferred release wiring of retired resource proxies, behind
// the class B switch BLACKWALL_DEFERRED_RELEASE_QUEUE. `Queued` is the
// resources retired into the wiring, `Released` the ones a poll or the
// teardown drain has destroyed, `PendingPeak` the most the wiring held at once
// and `Pending` the ones it holds now. With the switch off every field is 0.
typedef struct D3D12XBOX_DEFERRED_RELEASE_STATS {
    uint64_t Queued;
    uint64_t Released;
    uint64_t PendingPeak;
    uint64_t Pending;
} D3D12XBOX_DEFERRED_RELEASE_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetDeferredReleaseStats(
    D3D12XBOX_DEFERRED_RELEASE_STATS* out_stats);

// Issue #147 (stage F30): the host heaps the console's `CreateHeap` became, and
// the resources placed in them.
//
// A title's heap used to be a description the runner kept and never asked the
// host for, so every placed resource got a committed allocation of its own. Now
// `ProxyCreateHeap` makes the host `ID3D12Heap` the description names (or opens
// one over the runner's own page store, where ADR 0004's rung 3 serves it) and
// `ProxyCreatePlacedResource` places the resource at the `heapOffset` the title
// named. Two placements at one offset therefore share their bytes, and
// `AliasedBytes` is the memory that sharing saves.
//
// `XMemRanges`/`XMemBytes`/`XMemPages` are the process-wide XMem page registry
// (`blackwall::SharedXMemPageRegistry`), which is where both shims record the
// ranges they serve.
typedef struct D3D12XBOX_HEAP_PLACEMENT_STATS {
    // Heaps the title asked for, and how many of those became a host heap.
    uint64_t Heaps;
    uint64_t HostHeaps;
    uint64_t HostHeapBytes;
    // Host heaps opened over the runner's page store (`ID3D12Device3::
    // OpenExistingHeapFromAddress`) rather than allocated by the host.
    uint64_t OpenedHeaps;
    // Descriptions the host refused: the heap is then a description only, and a
    // placement in it falls back to a committed resource.
    uint64_t RefusedHeaps;
    // Placements the host's `CreatePlacedResource` made, and the placements that
    // fell back to a committed resource of the title's own.
    uint64_t PlacedResources;
    uint64_t CommittedFallbacks;
    // Placements that overlap a resource already placed in the same heap, and the
    // bytes they share with it.
    uint64_t AliasedPlacements;
    uint64_t AliasedBytes;
    // The ranges the shared XMem page registry holds: everything, the host heaps
    // alone, and the 64 KiB frames they cover.
    uint64_t XMemRanges;
    uint64_t XMemHeaps;
    uint64_t XMemBytes;
    uint64_t XMemPages;
    // Issue #168: the pooled VRAM slabs small and transient GPU buffers come out
    // of, and the 40-bit GPU address directory the shim answers raw addresses
    // from. `VramSlabBytes` is what the pool has committed, `VramSlabUsableBytes`
    // what the blocks in flight hold, and `VramSlabBlocks` how many there are;
    // `VramSlabReuses` is the committed resources a frame's churn did not make.
    // `GpuVaPages`/`GpuVaDirectories` are the directory's, and `GpuVaLookups` the
    // raw accesses it answered.
    uint64_t VramSlabs;
    uint64_t VramSlabBytes;
    uint64_t VramSlabBlocks;
    uint64_t VramSlabUsableBytes;
    uint64_t VramSlabReuses;
    uint64_t VramSlabRefusals;
    uint64_t GpuVaPages;
    uint64_t GpuVaDirectories;
    uint64_t GpuVaLookups;
    // Issue #222: the GPU fault-logging UAV (u253) beside the directory (t254)
    // and the pre-dispatch speculative page preparation. `GpuVaFaultsRecorded`
    // is what the faulting accesses wrote, `GpuVaFaultsPending` what the next
    // frame's readback will drain, `GpuVaFaultsDrained` what earlier readbacks
    // took, `GpuVaFaultsUnresolved` the drained pages nothing holds, and
    // `GpuVaBackfills` the pages a readback mapped into the directory. The
    // speculative counts are the candidates a dispatch or a draw scanned
    // (`GpuVaSpecCandidates`), how many the directory already answered
    // (`GpuVaSpecHits`), and how many were mapped ahead of the first fault
    // (`GpuVaSpecPreps`).
    uint64_t GpuVaFaultsRecorded;
    uint64_t GpuVaFaultsPending;
    uint64_t GpuVaFaultsDrained;
    uint64_t GpuVaFaultsUnresolved;
    uint64_t GpuVaSpecCandidates;
    uint64_t GpuVaSpecHits;
    uint64_t GpuVaSpecPreps;
    uint64_t GpuVaBackfills;
    // Issue #765: the placed shadow slab allocator and streamed range pool
    // counters mirrored onto the memory stats line: slab carves, per-buffer
    // fallbacks and slab bytes for both paths.
    uint64_t ShadowSlabCarves;
    uint64_t ShadowSlabFallbacks;
    uint64_t ShadowSlabBytes;
    uint64_t StreamedRangeCarves;
    uint64_t StreamedRangeFallbacks;
    uint64_t StreamedRangeSlabBytes;
    // Issue #767: the placed-resource path over an opened XMem heap. A resource
    // placed over the opened heap is counted once it succeeds, a refusal on
    // that path is counted when it happens, and a fallback to the existing
    // copy path is counted each time it is taken.
    uint64_t OpenedHeapPlacedResources;
    uint64_t OpenedHeapPlacementRefusals;
    uint64_t OpenedHeapPlacementFallbacks;
} D3D12XBOX_HEAP_PLACEMENT_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetHeapPlacementStats(
    D3D12XBOX_HEAP_PLACEMENT_STATS* out_stats);

// The console's texture memory, detiled into the host's textures before a
// submission reads them, and retiled back into the console's own layout when the
// CPU asks a texture for its bytes.
//
// A texture the title fills through the address `GetGPUVirtualAddress` hands out
// is a write-watched copy of the console's memory, so the pages the CPU wrote are
// known and only the subresources and rows they reach are uploaded.
// `D3D12XboxReadBackTexture` runs the other direction: it copies the host
// texture's bytes back into that copy, retiled into the console's layout, because
// a write the GPU made is not reported by the host's page watch.
typedef struct D3D12XBOX_TILED_TEXTURE_STATS {
    // Textures the runner holds console memory for, and the bytes they cover.
    uint64_t GuestTextures;
    uint64_t GuestTextureBytes;
    // Batches that detiled at least one texture, the textures and subresources
    // those batches carried, the rows and 4 KB tiles they covered, and the bytes
    // they staged. A subresource the title did not write is never in a batch.
    uint64_t TextureUploads;
    uint64_t UploadedTextures;
    uint64_t UploadedSubresources;
    uint64_t UploadedRows;
    uint64_t UploadedTiles;
    uint64_t UploadedBytes;
    // Subresources uploaded through a row box rather than whole: the count that
    // says the dirty range was resolved to rows instead of taken as the whole
    // subresource.
    uint64_t PartialSubresources;
    // The GPU-to-CPU texture readbacks and the subresources they retiled.
    uint64_t TextureReadBacks;
    uint64_t ReadBackSubresources;
    // Reserved resources the runner tracks tile mappings for, the mappings it
    // applied, and the ones it refused because a range named a tile the pool or
    // the resource does not have.
    uint64_t ReservedResources;
    uint64_t TileMappings;
    uint64_t TileMappingRefusals;
    uint64_t TilesMapped;
    uint64_t TilesUnmapped;
    // Tile copies recorded from a buffer into a tiled resource, and the ones
    // refused because the tiles between the two ranges did not line up.
    uint64_t TileCopies;
    uint64_t TileCopyRefusals;
} D3D12XBOX_TILED_TEXTURE_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetTiledTextureStats(
    D3D12XBOX_TILED_TEXTURE_STATS* out_stats);

// The runner detiles what the CPU wrote into a texture's console memory once per
// frame, before the frame's first submission. A harness has no presentation and
// so no frame boundary of its own, so it advances one here and the next
// submission detiles what it wrote since.
BLACKWALL_D3D12_API int32_t D3D12XboxAdvanceFrameBoundary(void);

// Copies one subresource of a texture the runner holds console memory for back
// into that memory, retiled into the console's layout, and hands the rows out in
// the console's order. `guest_va` is the address `GetGPUVirtualAddress` answered
// for the texture; a texture the runner holds no memory for is refused rather
// than answered from the wrong bytes.
BLACKWALL_D3D12_API int32_t D3D12XboxReadBackTexture(
    uint64_t guest_va,
    uint32_t mip,
    uint32_t slice,
    void* out_rows,
    uint32_t row_pitch);

// The swizzle mode a texture's console memory is built in. The console picks it
// from the resource and the runner records that answer when the resource is
// created (`xg::SuggestSwizzleMode`); the detile into the host texture and the
// retile back are addressed in it. A harness that wants a texture laid out in a
// mode of its own names it here, before the address `GetGPUVirtualAddress` hands
// out is first asked for: a texture whose memory already exists keeps the mode
// it was built with.
BLACKWALL_D3D12_API int32_t D3D12XboxSetTextureSwizzleMode(
    void* resource,
    uint32_t xg_swizzle_mode);

// The mode a texture's console memory is built in, or the mode it would be built
// in when it has none yet.
BLACKWALL_D3D12_API int32_t D3D12XboxGetTextureSwizzleMode(
    void* resource,
    uint32_t* out_swizzle_mode);

// The arguments of an indirect draw or dispatch, clamped to what the
// buffers they name can hold.  `kind`: 0 = a draw, 1 = a dispatch.
BLACKWALL_D3D12_API int32_t D3D12XboxClampIndirectArguments(
    uint32_t kind,
    uint32_t stride,
    uint32_t count,
    uint32_t* args,
    const uint64_t* buffer_sizes,
    uint32_t buffer_count);

// The clamping of an indirect call's arguments, as the runner carried it out.
//
// A record set the CPU can read is bounded where it lies, before the host reads
// it. A record set a compute shader wrote lives in a heap the CPU cannot map, so
// the bounds are applied by a dispatch of the runner's own: the set is copied
// into a DEFAULT-heap scratch, the dispatch rewrites the words that are counts,
// and the clamped copy is what `ExecuteIndirect` is given. The counters say which
// of the two paths a run took, so a pass that silently never ran cannot look like
// one that did.
typedef struct D3D12XBOX_INDIRECT_CLAMP_STATS {
    // Calls whose arguments were bounded where they lay, by the CPU.
    uint64_t CpuClamped;
    // Calls whose arguments were bounded by a dispatch, and the dispatches and
    // command records those passes carried.
    uint64_t GpuClamped;
    uint64_t GpuDispatches;
    uint64_t GpuRecords;
    // Calls whose count buffer was bounded by a dispatch.
    uint64_t CountClamped;
    // Calls forwarded unbounded: a record set the runner could not bound at all.
    uint64_t Forwarded;
    // Calls refused rather than recorded: a count word that does not fit the
    // count buffer it was asked for, which the host would refuse at record time
    // and the clamping pass would have to read from outside the buffer.
    uint64_t Refused;
    // Passes that were attempted and could not be recorded, with the reason on
    // the runner's trace.
    uint64_t GpuFailures;
} D3D12XBOX_INDIRECT_CLAMP_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetIndirectClampStats(
    D3D12XBOX_INDIRECT_CLAMP_STATS* out_stats);

// Issue #96: the per-draw spill arena the RDNA2 lifter's `scratch_*` accesses read
// and write.  A lift gives them a UAV of their own at register 1 of the UAV
// class; the runner allocates the buffer and binds it at that register for the
// dispatches whose pipeline spills.  These counters say which of the two paths a
// dispatch took, so a run that never bound the arena cannot look like one that
// did.
typedef struct D3D12XBOX_SPILL_ARENA_STATS {
    // Dispatches whose shader spills and whose arena was bound before it ran.
    uint64_t Bound;
    // Dispatches whose shader spills with no arena to bind: the switch is off,
    // the signature already reaches register 1, or the buffer could not be made.
    uint64_t Unbound;
    // The bytes the arena of the first device that made one holds.
    uint64_t ArenaBytes;
} D3D12XBOX_SPILL_ARENA_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetSpillArenaStats(
    D3D12XBOX_SPILL_ARENA_STATS* out_stats);

// Issue #401: what the barrier translation did with the barriers a title
// recorded. A drain a sync point names a range for is scoped to the resource that
// owns the range; a drain with no such evidence stays the whole-GPU barrier it
// always was. The transition counters say how many transitions of one call were
// not recorded, because a neighbouring transition of the same subresource already
// said what they said. They are counted process-wide and are what a run reads to
// tell a scoping that happened from one that quietly did not.
typedef struct D3D12XBOX_BARRIER_STATS {
    // Unordered-access drains scoped to one resource, and drains kept whole.
    uint64_t Scoped;
    uint64_t Broad;
    // Transitions folded into an earlier one of the same call, and transitions
    // that cancelled an earlier one out.
    uint64_t Coalesced;
    // Transitions that named one state on both sides, and buffer barriers that
    // named no stage at all.
    uint64_t Redundant;
} D3D12XBOX_BARRIER_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetBarrierStats(
    D3D12XBOX_BARRIER_STATS* out_stats);

// Issue #578: the card-memory residency priority policy counters. With the
// class B switch BLACKWALL_RESIDENCY_PRIORITY_POLICY off every field stays
// zero. Applied counts every priority application the policy recorded
// (creation, a title SetResidencyPriority request and a frame boundary);
// Demotions counts the budget-pressure demotions and DemotedBytes the bytes
// those resources cover; Refused counts requests refused as invalid input and
// HostFailures the host SetResidencyPriority calls that failed.
typedef struct D3D12XBOX_RESIDENCY_PRIORITY_STATS {
    uint64_t Requests;
    uint64_t Applied;
    uint64_t Demotions;
    uint64_t Restorations;
    uint64_t Refused;
    uint64_t HostFailures;
    uint64_t PressureFrames;
    uint64_t DemotedBytes;
    uint64_t AppliedRenderTarget;
    uint64_t AppliedDepthStencil;
    uint64_t AppliedFrameConstant;
    uint64_t AppliedStreaming;
    uint64_t AppliedOther;
} D3D12XBOX_RESIDENCY_PRIORITY_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetResidencyPriorityStats(
    D3D12XBOX_RESIDENCY_PRIORITY_STATS* out_stats);
BLACKWALL_D3D12_API int32_t D3D12XboxResetResidencyPriorityStats(void);

// Issue #144 (stage F27): what a mirrored COM descriptor heap did. A console
// heap larger than the host's view limit is made at the limit and its console
// slots are placed in that pool by `DescriptorMirror`; these are the counters that
// say the placement happened, so a run can tell a heap served through the mirror
// from one the host made whole. A heap that was not mirrored answers
// `Mirrored = 0` and zero everywhere else.
typedef struct D3D12XBOX_DESCRIPTOR_MIRROR_STATS {
    // 1 when the heap is served through a mirror, 0 when the host heap is the
    // console heap.
    uint32_t Mirrored;
    // The slots the title asked for, and the host slots the heap can place
    // console descriptors in: for a mirrored heap the mirror's pool (the
    // effective limit minus the reserved typed null bank), for a heap the host
    // made whole its own slot count.
    uint32_t ConsoleSlots;
    uint32_t HostSlots;
    // Writes answered with a host slot, and the writes that reached the dirty
    // bitset.
    uint64_t Writes;
    uint64_t Marks;
    // Host slots taken back from another console slot to make room, pool
    // exhaustion and the clears a caller owed for a recycled slot.
    uint64_t Evictions;
    uint64_t PoolExhaustions;
    uint64_t Clears;
    // Root tables made resident as one run, and the ones the pool refused.
    uint64_t WindowsPinned;
    uint64_t WindowsRefused;
    // The highest number of host slots in use at once, and the number in use now.
    uint64_t PeakHostSlots;
    uint64_t HostSlotsInUse;
    // F56: resource tokens the mirror kept and released.
    uint64_t ResourcesRetained;
    uint64_t ResourcesReleased;
    // Host slots recycled only after the fence that named them had completed.
    uint64_t SlotsRetired;
    // Evictions refused because the candidate slot was still in flight.
    uint64_t DelayedRecycles;
    // Issue #583: side-table kind entries recorded on writes and copies, and
    // stale kinds cleared when a host slot was recycled.
    uint64_t KindUpdates;
    uint64_t KindClears;
    // Issue #647: slots an execute-time sync copied from their write twin into
    // their read view, sync calls refused because another sync was in progress,
    // and slots a resource destroy marked stale.
    uint64_t SyncedSlots;
    uint64_t RefusedDoubleSync;
    uint64_t StaleMarks;
    // Issue #938: upper-half GPU handles mapped to their read slot, upper-half
    // handles reported untranslatable, and released resource tokens the COM
    // mirror execute path drained in bounded batches.
    uint64_t GpuHandlesTranslated;
    uint64_t GpuHandlesUntranslated;
    uint64_t ReleasedDrained;
} D3D12XBOX_DESCRIPTOR_MIRROR_STATS;

// The counters of the mirrored COM descriptor heap `guest_heap` is, or -1 when
// the object is not a mirrored COM heap of this shim.
BLACKWALL_D3D12_API int32_t D3D12XboxGetGuestDescriptorHeapMirrorStats(
    void* guest_heap,
    D3D12XBOX_DESCRIPTOR_MIRROR_STATS* out_stats);

// The descriptor range one guest heap of this shim owns, as the title's own
// arithmetic sees it: the first handle a title can compute for the heap and the
// one past its last, with the stride between neighbouring slots. A heap whose
// records live in title-provided memory answers at the base the title
// registered, over the slots that storage can hold, whether or not the heap is
// also served through the descriptor mirror (issue #1103); a mirrored heap the
// host made whole answers at its virtual base; a heap the host made whole at
// the host heap's own start. -1 when the object is not a COM heap of this shim
// and -2 when the heap carries no slot.
typedef struct D3D12XBOX_DESCRIPTOR_RANGE {
    uint64_t First;
    uint64_t End;
    uint64_t Increment;
} D3D12XBOX_DESCRIPTOR_RANGE;

BLACKWALL_D3D12_API int32_t D3D12XboxGetGuestDescriptorRange(
    void* guest_heap,
    D3D12XBOX_DESCRIPTOR_RANGE* out_range);

// 1 when `handle` names a descriptor slot of a live COM heap of this shim, 0
// when it does not. A handle a title computed over its own record memory is one
// of those slots; a description pointer or a stale handle is not, and the write
// paths refuse it instead of writing through it.
BLACKWALL_D3D12_API int32_t D3D12XboxIsKnownDescriptorHandle(uint64_t handle);

// Issue #1103: how many host descriptor writes the shim refused before the host
// was asked, because the destination handle named no registered host heap CPU
// slot: a handle outside every registered heap, or a translated handle that
// landed outside every host heap's CPU range. Cumulative since process start;
// the same count appears on the shim [STATS] line as deschandle_refused=.
BLACKWALL_D3D12_API uint64_t D3D12XboxGetDescriptorHandleRefusalCount(void);

// Issue #1194: the failed resource-creation counters the [STATS] line carries,
// cumulative since process start, and the device-free entry point the latch test
// drives. A failed committed, placed, reserved or address-slot creation counts
// one failure; when the device-removal reason was non-zero the call latches it
// through the removal tracker, logs one line naming the call and the codes and
// counts one removal. The entry point injects the call name, the failure code
// and the removal reason a host device would have answered, so the latch shape
// is fixed without a device.
BLACKWALL_D3D12_API int32_t D3D12XboxNoteResourceCreateFailure(const char* call_name,
                                                              int32_t call_hresult,
                                                              int32_t removal_reason);
BLACKWALL_D3D12_API uint64_t D3D12XboxGetResourceCreateFailureCount(void);
BLACKWALL_D3D12_API uint64_t D3D12XboxGetResourceCreateRemovalCount(void);

// ---------------------------------------------------------------------------
// Stage CORE-E3: D3D12.X vtable slot telemetry, TDR diagnostics and the
// software command-breadcrumb ring
// ---------------------------------------------------------------------------
//
// A title calls slots of the console's own vtables that the host has no method
// for. Those slots are answered with a safe `E_NOTIMPL` stub rather than being
// forwarded to the host, and each call is counted per interface and per slot, so
// a run can say exactly which extended slots a title probed and how often. The
// counters are process wide because a slot probe belongs to the interface
// object and not to a device.

typedef enum D3D12XBOX_VTABLE_INTERFACE_KIND {
    D3D12XBOX_VTABLE_INTERFACE_DEVICE = 0,
    D3D12XBOX_VTABLE_INTERFACE_COMMAND_QUEUE = 1,
    D3D12XBOX_VTABLE_INTERFACE_GRAPHICS_COMMAND_LIST = 2,
    // Issue #844: the other proxy tables that carry a written slot map.
    D3D12XBOX_VTABLE_INTERFACE_DMA_COMMAND_LIST = 3,
    D3D12XBOX_VTABLE_INTERFACE_DXGI_DEVICE = 4,
    D3D12XBOX_VTABLE_INTERFACE_PIPELINE_LIBRARY = 5,
    D3D12XBOX_VTABLE_INTERFACE_COUNT = 6
} D3D12XBOX_VTABLE_INTERFACE_KIND;

// The widest vtable any of the mapped proxies carries: the later command
// list's is 150, so the telemetry counts a probe on any slot of them.
#define D3D12XBOX_VTABLE_SLOT_LIMIT 160u

// One slot that was probed and the number of times it was. `LastSequence` is the
// probe's position in the process-wide order, which says whether the call came
// before or after another one.
typedef struct D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY {
    uint32_t InterfaceKind;  // D3D12XBOX_VTABLE_INTERFACE_KIND
    uint32_t Slot;           // the vtable slot index
    uint64_t CallCount;      // calls that landed on this slot
    uint64_t LastSequence;   // the last call's place in the probe order
} D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY;

// Answers the slots that were probed, in interface and slot order. `out_count` is
// how many entries the whole table holds, whether or not they all fit in
// `out_entries`. A null `out_entries` asks only for the count.
BLACKWALL_D3D12_API int32_t D3D12XboxGetVtableSlotTelemetry(
    D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY* out_entries,
    uint32_t capacity,
    uint32_t* out_count);
BLACKWALL_D3D12_API int32_t D3D12XboxResetVtableSlotTelemetry(void);

// Issue #635: the written slot map of the device and graphics command-list
// vtables. Issue #844 extends it to the DMA command-list table, the IDXGI
// device proxy and the pipeline-library proxy. Every slot is either wired to a
// named method or an intentional probe that answers E_NOTIMPL and is counted in
// the telemetry above.
typedef enum D3D12XBOX_VTABLE_SLOT_STATE {
    D3D12XBOX_VTABLE_SLOT_STATE_WIRED = 0,
    D3D12XBOX_VTABLE_SLOT_STATE_PROBE = 1
} D3D12XBOX_VTABLE_SLOT_STATE;

#define D3D12XBOX_VTABLE_SLOT_NAME_MAX 64u

typedef struct D3D12XBOX_VTABLE_SLOT_MAP_ENTRY {
    uint32_t Slot;                              // the vtable slot index
    uint32_t State;                             // D3D12XBOX_VTABLE_SLOT_STATE
    char Name[D3D12XBOX_VTABLE_SLOT_NAME_MAX];  // the method name, or "probe"
} D3D12XBOX_VTABLE_SLOT_MAP_ENTRY;

// Answers the written slot map of `interface_kind` (device, graphics command
// list, DMA command list, DXGI device or pipeline library) in slot order.
// `out_count` is the whole table's slot count whether or not every entry fits in
// `capacity`. A null `out_entries` asks only for the count. Returns -1 when the
// map and the built table disagree (a slot was added without a name or an
// explicit probe entry), -2 when the interface kind has no map, and 0 on
// success.
BLACKWALL_D3D12_API int32_t D3D12XboxGetVtableSlotMap(
    uint32_t interface_kind,
    D3D12XBOX_VTABLE_SLOT_MAP_ENTRY* out_entries,
    uint32_t capacity,
    uint32_t* out_count);

// The handler the built vtable installs at `slot`. Returns -1 for an unknown
// interface kind, a slot past the end, a null out pointer or a map that failed
// its live validation; 0 on success.
BLACKWALL_D3D12_API int32_t D3D12XboxGetVtableSlotHandler(
    uint32_t interface_kind,
    uint32_t slot,
    void** out_handler);

// Issue #635: counters of the device proxy's shared-handle trio (slots 31 to 33).
// Created counts handles the host created, Opened counts successful opens and
// NamedOpened counts OpenSharedHandleByName answers. Refusals counts calls the
// host or the proxy refused, including a host with no shared-handle support.
typedef struct D3D12XBOX_SHARED_HANDLE_STATS {
    uint32_t Created;
    uint32_t Opened;
    uint32_t NamedOpened;
    uint32_t Refusals;
} D3D12XBOX_SHARED_HANDLE_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetSharedHandleStats(
    D3D12XBOX_SHARED_HANDLE_STATS* out_stats);
BLACKWALL_D3D12_API int32_t D3D12XboxResetSharedHandleStats(void);

// The commands a submission carries, as the software ring records them. A
// breadcrumb names the command, the command list it was recorded on, the
// pipeline state and root signature that were bound, and the command's own first
// argument (a vertex, index or group count), so what the GPU was last asked to do
// survives a device removal. Issue #846: a title-facing command-allocator
// creation a present host device refused is recorded in the same ring, with
// `CREATE_COMMAND_ALLOCATOR_REFUSED`: `ArgumentCount` then holds the list type
// the title asked for and `Reserved` holds the HRESULT the host answered.
typedef enum D3D12XBOX_COMMAND_KIND {
    D3D12XBOX_COMMAND_KIND_SET_PIPELINE_STATE = 0,
    D3D12XBOX_COMMAND_KIND_SET_GRAPHICS_ROOT_SIGNATURE = 1,
    D3D12XBOX_COMMAND_KIND_SET_COMPUTE_ROOT_SIGNATURE = 2,
    D3D12XBOX_COMMAND_KIND_DRAW_INSTANCED = 3,
    D3D12XBOX_COMMAND_KIND_DRAW_INDEXED_INSTANCED = 4,
    D3D12XBOX_COMMAND_KIND_DISPATCH = 5,
    D3D12XBOX_COMMAND_KIND_EXECUTE_INDIRECT = 6,
    D3D12XBOX_COMMAND_KIND_SUBMIT = 7,
    D3D12XBOX_COMMAND_KIND_CREATE_COMMAND_ALLOCATOR_REFUSED = 8
} D3D12XBOX_COMMAND_KIND;

// The ring keeps the newest entries; a long frame overwrites its own oldest ones.
#define D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY 64u

typedef struct D3D12XBOX_COMMAND_BREADCRUMB {
    uint64_t Sequence;             // the command's place in the device's order
    uint32_t Kind;                 // D3D12XBOX_COMMAND_KIND
    uint32_t CommandListId;        // the command list that recorded it, 0 for the harness path
    uint64_t PipelineStateHandle;  // the state that was bound
    uint64_t RootSignatureHandle;  // the signature that was bound
    uint32_t ArgumentCount;        // the command's first count argument
    uint32_t Reserved;             // the host failure code for a refused allocator creation, 0 otherwise
} D3D12XBOX_COMMAND_BREADCRUMB;

// What a device's removal diagnostics hold. `DeviceRemovedReason` is the host's
// own `GetDeviceRemovedReason()`, `DeviceRemoved` is whether it is anything other
// than `S_OK`. The `Dred*` fields are the auto-breadcrumb and page-fault capture
// of `ID3D12DeviceRemovedExtendedData`, when the host offers it: the number of
// breadcrumb nodes it returned, the last command the GPU is recorded as having
// completed (`-1` when it did not say) and the faulting GPU address (`0` when no
// page fault was reported).
typedef struct D3D12XBOX_TDR_DIAGNOSTICS {
    uint32_t DeviceRemoved;
    uint32_t Reserved0;
    int32_t DeviceRemovedReason;
    uint32_t DredSupported;
    uint32_t DredAutoBreadcrumbsEnabled;
    uint32_t DredPageFaultReportingEnabled;
    uint32_t DredAutoBreadcrumbNodes;
    int32_t DredGpuCompletedCommands;
    uint64_t DredPageFaultAddress;
    uint64_t BreadcrumbsRecorded;
    uint64_t BreadcrumbRingCount;
    uint64_t Submissions;
    uint64_t LastSubmitSequence;
    uint64_t LastCommandSequence;
    uint32_t LastCommandKind;
    uint32_t LastCommandListId;
    uint64_t LastPipelineStateHandle;
    uint64_t LastRootSignatureHandle;
    // Stage F49: the rest of the DRED capture. `DredBreadcrumbContextEnabled` says
    // whether `ID3D12DeviceRemovedExtendedDataSettings1` answered and
    // `BLACKWALL_DRED=1` armed the per-command context capture, `DredDeviceState`
    // is `D3D12_DRED_DEVICE_STATE` (0 when the runtime carried no second
    // interface), and the two allocation counts are the page fault's live and
    // recently freed allocation nodes.
    uint32_t DredBreadcrumbContextEnabled;
    uint32_t DredDeviceState;
    uint32_t DredPageFaultLiveAllocations;
    uint32_t DredPageFaultFreedAllocations;
    // How many pixel shaders the learned-fallback table holds and how many removals
    // this run turned into an entry. A run whose table is empty and whose counter
    // is zero learned nothing, which is the honest state of a run with no removal.
    uint32_t LearnedPixelShaderEntries;
    uint32_t LearnedPixelShadersRecorded;
    // Issue #837: the removal latch's DRED capture counters. `DredCaptured` is
    // 1 once the first removal captured, `DredSkippedAlreadyCaptured` counts
    // later removal reports that found the capture already taken and queried
    // nothing, and `DredFailed` is 1 when the first capture found no DRED
    // output to read. A healthy device leaves all three zero.
    uint32_t DredCaptured;
    uint32_t DredSkippedAlreadyCaptured;
    uint32_t DredFailed;
    // Issue #846: the reserved word of the newest ring entry. It holds the host
    // failure code when the newest entry is a refused allocator creation.
    uint32_t LastCommandReserved;
    uint32_t Reserved2;
} D3D12XBOX_TDR_DIAGNOSTICS;

// What a device's diagnostics hold: the host's removal reason, the DRED capture
// the removal latch stored at the first removal report, and the last commands
// the ring recorded. A read after a removal returns that stored copy and asks
// DRED nothing again. A device that is still healthy answers `DeviceRemoved` 0
// with the reason `S_OK`.
BLACKWALL_D3D12_API int32_t D3D12XboxGetTdrDiagnostics(
    uint64_t device_handle,
    D3D12XBOX_TDR_DIAGNOSTICS* out_diagnostics);

// The breadcrumb ring of a device, oldest first. `out_count` is the number of
// entries the ring holds, whether or not they fit in `out_breadcrumbs`.
BLACKWALL_D3D12_API int32_t D3D12XboxGetCommandBreadcrumbs(
    uint64_t device_handle,
    D3D12XBOX_COMMAND_BREADCRUMB* out_breadcrumbs,
    uint32_t capacity,
    uint32_t* out_count);

// The same diagnostics as one readable block, for a log or a crash report: the
// removal state, what DRED reported, the software breadcrumb ring, and, when the
// deep capture ran, the full DRED forensics (the command each list recorded, the
// command the GPU stopped on, and the page fault's allocations). The text is
// always terminated when `buffer_size` is not zero; the return value is the length
// the whole block needs, so a caller can size its buffer with one call and read it
// with the next.
BLACKWALL_D3D12_API int32_t D3D12XboxFormatTdrDiagnostics(
    uint64_t device_handle,
    char* out_text,
    uint32_t buffer_size);

// Clears the breadcrumb ring and the counters of a device, keeping its host
// device and its removal reason. A harness uses it to separate one phase's
// commands from the next one's.
BLACKWALL_D3D12_API int32_t D3D12XboxResetTdrDiagnostics(uint64_t device_handle);

// Issue #846: counters of the title-facing command-allocator creation proxy.
// `Created` counts host allocators the host made, `NullDeviceFallbacks` counts
// the inert allocators handed to a device with no host adapter (the null-device
// case, answered S_OK), `HostRefusals` counts the creations a present host
// device refused (answered with that failure code and a null out pointer), and
// `LastRefusalCode` is the most recent host refusal code (0 before any).
typedef struct D3D12XBOX_COMMAND_ALLOCATOR_STATS {
    uint64_t Created;
    uint64_t NullDeviceFallbacks;
    uint64_t HostRefusals;
    int32_t LastRefusalCode;
    uint32_t Reserved;
} D3D12XBOX_COMMAND_ALLOCATOR_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetCommandAllocatorStats(
    D3D12XBOX_COMMAND_ALLOCATOR_STATS* out_stats);
BLACKWALL_D3D12_API int32_t D3D12XboxResetCommandAllocatorStats(void);

// Issue #944: what the copy shape compatibility plan did with the copies the
// console copy entry points recorded. `Accepted` counts compatible copies that
// reached the host copy call, `Clipped` the region copies whose extents the
// plan narrowed to the intersection of both resources, `Refused` the copies it
// refused before the host call, and `LastRefusalReason` the CopyRefusalReason
// value of the latest refusal (0 before any).
typedef struct D3D12XBOX_COPY_COMPAT_STATS {
    uint64_t Accepted;
    uint64_t Clipped;
    uint64_t Refused;
    uint32_t LastRefusalReason;
    uint32_t Reserved;
} D3D12XBOX_COPY_COMPAT_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetCopyCompatStats(
    D3D12XBOX_COPY_COMPAT_STATS* out_stats);
BLACKWALL_D3D12_API int32_t D3D12XboxResetCopyCompatStats(void);

// ---------------------------------------------------------------------------
// Milestone 6: Shader Inspection, Root Signatures, Descriptor Heaps & PSOs
// ---------------------------------------------------------------------------
typedef struct D3D12XBOX_SHADER_BYTECODE {
    const void* Bytecode;
    uint64_t BytecodeLength;
} D3D12XBOX_SHADER_BYTECODE;

typedef struct D3D12XBOX_SHADER_INSPECTION {
    uint32_t ContainerKind;       // 0=Unknown, 1=DXBC, 2=DXIL, 3=ScarlettRDNA2
    uint32_t Stage;               // 0=Unknown, 1=VS, 2=PS, 3=CS, 4=GS, 5=HS, 6=DS, 7=Lib
    uint32_t ShaderModelMajor;
    uint32_t ShaderModelMinor;
    uint32_t ChunkCount;
    uint32_t InputParamCount;
    uint32_t OutputParamCount;
    uint32_t HasRaytracingExports;
    uint32_t HasEmbeddedRootSignature;
    uint32_t HasXboxPrivateChunks;
    uint64_t ContentHash;
} D3D12XBOX_SHADER_INSPECTION;

typedef struct D3D12XBOX_ROOT_SIGNATURE_DESC {
    uint32_t NumRootConstants32Bit;  // b0 root constants (0..16)
    uint32_t NumCbvs;                // root CBVs starting at b1
    uint32_t NumSrvs;                // root SRVs starting at t0
    uint32_t NumUavs;                // root UAVs starting at u0
    uint32_t Flags;                  // D3D12_ROOT_SIGNATURE_FLAGS (0 = default allow IA)
} D3D12XBOX_ROOT_SIGNATURE_DESC;

typedef enum D3D12XBOX_DESCRIPTOR_HEAP_TYPE {
    D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV = 0,
    D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER = 1,
    D3D12XBOX_DESCRIPTOR_HEAP_TYPE_RTV = 2,
    D3D12XBOX_DESCRIPTOR_HEAP_TYPE_DSV = 3
} D3D12XBOX_DESCRIPTOR_HEAP_TYPE;

typedef struct D3D12XBOX_DESCRIPTOR_HEAP_DESC {
    uint32_t Type;            // D3D12XBOX_DESCRIPTOR_HEAP_TYPE
    uint32_t NumDescriptors;
    uint32_t ShaderVisible;   // 1 for shader-visible CBV_SRV_UAV / SAMPLER
} D3D12XBOX_DESCRIPTOR_HEAP_DESC;

// Issue #1198: the fixed-function state a handle-path graphics state is built
// with and keyed by. A zero-initialised member keeps the safe defaults the
// handle path used before this structure existed: solid fill, no culling,
// depth clip on, depth test and stencil off, blending off, full write mask,
// all-ones sample mask and no depth format. For a member that names a D3D12
// enum or a mask, zero selects the documented default. Booleans use 1 for on.
// The blend members name render target 0; independent blend is not keyed per
// target because the handle path builds one target.
typedef struct D3D12XBOX_GRAPHICS_FIXED_FUNCTION_DESC {
    uint32_t SampleMask;              // 0 => 0xFFFFFFFF
    uint32_t DsvFormat;               // DXGI_FORMAT (0 => DXGI_FORMAT_UNKNOWN)
    uint32_t BlendEnable;             // 0 off, 1 on
    uint32_t SrcBlend;                // D3D12_BLEND (0 => ONE)
    uint32_t DestBlend;               // D3D12_BLEND (0 => ZERO)
    uint32_t BlendOp;                 // D3D12_BLEND_OP (0 => ADD)
    uint32_t SrcBlendAlpha;           // D3D12_BLEND (0 => ONE)
    uint32_t DestBlendAlpha;          // D3D12_BLEND (0 => ZERO)
    uint32_t BlendOpAlpha;            // D3D12_BLEND_OP (0 => ADD)
    uint32_t RenderTargetWriteMask;   // 0 => 0xF (all channels)
    uint32_t FillMode;                // D3D12_FILL_MODE (0 => SOLID)
    uint32_t CullMode;                // D3D12_CULL_MODE (0 => NONE)
    uint32_t FrontCounterClockwise;   // 0/1
    uint32_t DepthClipDisable;        // 0 keeps depth clip on, 1 disables it
    uint32_t MultisampleEnable;       // 0/1
    uint32_t AntialiasedLineEnable;   // 0/1
    uint32_t DepthEnable;             // 0 off, 1 on
    uint32_t DepthWriteMask;          // D3D12_DEPTH_WRITE_MASK (0 => ALL)
    uint32_t DepthFunc;               // D3D12_COMPARISON_FUNC (0 => LESS)
    uint32_t StencilEnable;           // 0 off, 1 on
    uint32_t StencilReadMask;         // 0 => 0xFF
    uint32_t StencilWriteMask;        // 0 => 0xFF
    uint32_t FrontFaceStencilFailOp;
    uint32_t FrontFaceStencilDepthFailOp;
    uint32_t FrontFaceStencilPassOp;
    uint32_t FrontFaceStencilFunc;
    uint32_t BackFaceStencilFailOp;
    uint32_t BackFaceStencilDepthFailOp;
    uint32_t BackFaceStencilPassOp;
    uint32_t BackFaceStencilFunc;
    uint32_t IndependentBlendEnable;
} D3D12XBOX_GRAPHICS_FIXED_FUNCTION_DESC;

typedef struct D3D12XBOX_GRAPHICS_PSO_DESC {
    uint64_t RootSignatureHandle;
    D3D12XBOX_SHADER_BYTECODE VS;
    D3D12XBOX_SHADER_BYTECODE PS;
    uint32_t RtvFormat;          // DXGI_FORMAT (0 => DXGI_FORMAT_R8G8B8A8_UNORM)
    uint32_t PrimitiveTopology;  // 0/3 => Triangle, otherwise a D3D12_PRIMITIVE_TOPOLOGY_TYPE
    uint32_t SampleCount;        // 0/1 => 1
    uint32_t Flags;
    // Issue #1198: the fixed-function state the state is built with and keyed
    // by. A zero-initialised member keeps the defaults described above.
    D3D12XBOX_GRAPHICS_FIXED_FUNCTION_DESC FixedFunction;
} D3D12XBOX_GRAPHICS_PSO_DESC;

// Issue #1198: the keys of one graphics state a handle-path creation built. A
// diagnostic for the shim tests (NOT retail Xbox ABI). `StateKey` is the cache
// and blob key over the complete fixed-function state; `FixedFunctionKey` is
// the fixed-function digest alone; `LegacyKey` is the pre-#1198 key, kept so a
// run can still name the states an older report named.
typedef struct D3D12XBOX_PIPELINE_STATE_KEYS {
    uint64_t StateKey;
    uint64_t FixedFunctionKey;
    uint64_t LegacyKey;
} D3D12XBOX_PIPELINE_STATE_KEYS;
BLACKWALL_D3D12_API int32_t BlackwallGetPipelineStateKeys(
    uint64_t device_handle,
    uint64_t pso_handle,
    D3D12XBOX_PIPELINE_STATE_KEYS* out_keys);

typedef struct D3D12XBOX_COMPUTE_PSO_DESC {
    uint64_t RootSignatureHandle;
    D3D12XBOX_SHADER_BYTECODE CS;
    uint32_t Flags;
} D3D12XBOX_COMPUTE_PSO_DESC;

typedef struct D3D12XBOX_PIPELINE_CACHE_STATS {
    uint64_t CacheHits;
    uint64_t CacheMisses;
    uint32_t LiveRootSignatures;
    uint32_t LiveDescriptorHeaps;
    uint32_t LiveGraphicsPsos;
    uint32_t LiveComputePsos;
    uint32_t LiveRaytracingPsos;
    // Stage C3: the pipeline library and the PSO disk cache.  A pipeline the
    // attached library answered is a `LibraryPsoHits` and one that had to be
    // compiled and stored is a `LibraryPsoStores`; the last three count the
    // cache files that were written, read and accepted, and refused.
    uint64_t LibraryPsoHits;
    uint64_t LibraryPsoStores;
    uint64_t LibraryCacheWrites;
    uint64_t LibraryCacheLoads;
    uint64_t LibraryCacheFallbacks;
    // F29: the per-state driver blob cache and the residency of the states the
    // device holds.  `PsoBlobStores` is a blob written by this run and
    // `PsoBlobLoads` one an earlier run's file answered, so a warm run shows its
    // cache being used without the driver being asked to compile; `PsoBlobMisses`
    // and `PsoBlobPersistFailures` are the two ways that did not happen.
    // `PsoColdEvictions` counts the graphics states this run dropped from host
    // memory after persisting their blob, `PsoHostResidentGraphics` is how many it
    // still holds, and `PsoCompilerFaults` is how many compiles the SEH guard
    // caught as a fault instead of letting them take the process down.
    uint64_t PsoBlobStores;
    uint64_t PsoBlobLoads;
    uint64_t PsoBlobMisses;
    uint64_t PsoBlobPersistFailures;
    uint64_t PsoColdEvictions;
    uint64_t PsoHostResidentGraphics;
    uint64_t PsoCompilerFaults;
    // Issue #576: the in-run preload of the recorded pipeline book at device
    // creation. `PsoPreloaded` counts the recorded states whose lift finished
    // (or was already held by the pool), `PsoPreloadDeferred` counts the ones
    // the warm-start ceiling left for on-demand loading, and `PsoPreloadRefused`
    // counts the ones refused (no recorded blob, remembered bad, a blob that
    // does not match the book, or a failed lift). `PsoPreloadAdmitted`,
    // `PsoPreloadSubmitted`, `PsoPreloadCancelled`, `PsoPreloadEntries`,
    // `PsoPreloadUnique`, `PsoPreloadAdmittedBytes` and
    // `PsoPreloadStopReason` (a PreloadStopReason value) complete the counter
    // set, and `LiftCacheHits` and `LiftCacheMisses` are the device lift
    // cache's own counts, so a frame that reuses a preloaded module shows a hit
    // and no second miss.
    uint64_t PsoPreloadEntries;
    uint64_t PsoPreloadUnique;
    uint64_t PsoPreloadAdmitted;
    uint64_t PsoPreloadSubmitted;
    uint64_t PsoPreloaded;
    uint64_t PsoPreloadDeferred;
    uint64_t PsoPreloadRefused;
    uint64_t PsoPreloadCancelled;
    uint64_t PsoPreloadAdmittedBytes;
    uint64_t PsoPreloadStopReason;
    uint64_t LiftCacheHits;
    uint64_t LiftCacheMisses;
    // Issue #577: the per-state blob cache's asynchronous writer and read-ahead
    // prefetch. `PsoBlobPending` and `PsoBlobPendingBytes` are the stores queued
    // for the writer or being written at this moment, `PsoBlobDropped` the
    // stores the pending-bytes cap refused; `PsoPrefetchHits` and
    // `PsoPrefetchMisses` are the loads the read-ahead buffer answered and the
    // loads it did not hold while it was armed, `PsoPrefetchedBytes` the blob
    // payload bytes it read ahead and validated, and `PsoPrefetchRefused` the
    // recorded entries refused by their size, digest or header version check.
    // All zero while the two switches are off.
    uint64_t PsoBlobPending;
    uint64_t PsoBlobPendingBytes;
    uint64_t PsoBlobDropped;
    uint64_t PsoPrefetchHits;
    uint64_t PsoPrefetchMisses;
    uint64_t PsoPrefetchedBytes;
    uint64_t PsoPrefetchRefused;
    // Issue #996: the constant-specialized PSO twins. `PsoConstTwinTwins` is
    // how many specialized twins this device registered, `PsoConstTwinCompiles`
    // and `PsoConstTwinCompileFailures` count the specialized compiles requested
    // and the ones that refused or built nothing, `PsoConstTwinHits` counts the
    // draw and dispatch selections that bound a twin because every recorded
    // assumption held, and `PsoConstTwinFallbacks` counts the selections that
    // fell back to the generic PSO because an assumption mismatched. All zero
    // while BLACKWALL_PIPELINE_CONST_SPECIALIZATION is off.
    uint64_t PsoConstTwinTwins;
    uint64_t PsoConstTwinCompiles;
    uint64_t PsoConstTwinCompileFailures;
    uint64_t PsoConstTwinHits;
    uint64_t PsoConstTwinFallbacks;
    // Issue #997: cull-chain protection and the multi-frame compile grace.
    // `PsoCullChainRetained` is the cull-chain states a sweep, a hot-set release
    // or a shed refused to drop while protection was armed; `PsoCompileGraceHeld`,
    // `PsoCompileGracePromoted` and `PsoCompileGraceExpired` are the non-lasting
    // draws the grace held, the held draws a finished compile promoted and the
    // held draws whose window ran out and fell back. All zero while the switches
    // are off.
    uint64_t PsoCullChainRetained;
    uint64_t PsoCompileGraceHeld;
    uint64_t PsoCompileGracePromoted;
    uint64_t PsoCompileGraceExpired;
    // Issue #1104: failed guarded graphics/compute pipeline compiles (a failed
    // HRESULT or a caught driver fault) and the subset where the device-removal
    // reason was non-zero and latched through the removal tracker. Cumulative
    // since process start. Zero when every compile succeeds.
    uint64_t PsoCompileFailures;
    uint64_t PsoCompileRemovals;
    // Issue #1107: the book header identity check and the compute host PSOs
    // built at device creation. `PsoPreloadIdentityRefused` counts the book
    // entries refused because the book header named another adapter, driver or
    // lifting ABI, included in `PsoPreloadRefused`. `PsoPreloadHostBuilt`
    // counts the compute host PSOs the preload sink built at device creation
    // after the header identity and the translation certificate matched. Both
    // stay zero with the switch off or on a book without a header line.
    uint64_t PsoPreloadHostBuilt;
    uint64_t PsoPreloadIdentityRefused;
    // Issue #1147: opt-in VS digest diagnostics. `PsoVsDigestSkipped` counts
    // guarded graphics compiles answered E_FAIL before the driver call because
    // BLACKWALL_PIPELINE_SKIP_VS_DIGEST matched the state's VS digest;
    // `PsoVsDigestDumped` counts the matching states whose pre-call blobs and
    // root signature were written once by BLACKWALL_PIPELINE_DUMP_VS_DIGEST.
    // Both stay zero while the switches are unset.
    uint64_t PsoVsDigestSkipped;
    uint64_t PsoVsDigestDumped;
    // Issue #1149: the graphics host PSOs the preload sink attempted but
    // refused (certificate, state shape or driver refused the compile) and the
    // host PSOs, compute and graphics, that a later frame creation adopted
    // under the book key instead of compiling the state again. Both stay zero
    // with the switch off or on a book whose header matches no host PSO build.
    uint64_t PsoPreloadHostRefused;
    uint64_t PsoPreloadHostAdopted;
    // Issue #1122: guarded graphics and compute compiles answered from the
    // removal latch without a host call, with the stored removal reason.
    // Cumulative since process start; zero while the device is healthy or
    // before any removal.
    uint64_t PsoCompileRemovalSkips;
    // Issue #1194: failed committed, placed, reserved and address-slot resource
    // creations and the subset where the device-removal reason was non-zero and
    // latched through the removal tracker. Cumulative since process start; zero
    // while every creation succeeds.
    uint64_t ResourceCreateFailures;
    uint64_t ResourceCreateRemovals;
    // Issue #1196: cold graphics states a residency sweep (handle path or COM
    // cache-record path) kept resident because their blob write failed, and
    // which therefore counted as a refused eviction. Cumulative for the device
    // plus the process-wide COM sweep; zero until a persist refusal happens.
    uint64_t PsoEvictionRefused;
} D3D12XBOX_PIPELINE_CACHE_STATS;

typedef struct D3D12XBOX_RAYTRACING_PSO_DESC {
    uint64_t GlobalRootSignatureHandle;
    D3D12XBOX_SHADER_BYTECODE DxilLibrary;
    uint32_t MaxPayloadSizeInBytes;
    uint32_t MaxAttributeSizeInBytes;
    uint32_t MaxTraceRecursionDepth;
} D3D12XBOX_RAYTRACING_PSO_DESC;

typedef struct D3D12XBOX_SHADER_RECORD_RANGE {
    uint64_t StartAddress;
    uint64_t SizeInBytes;
    uint64_t StrideInBytes;
} D3D12XBOX_SHADER_RECORD_RANGE;

typedef struct D3D12XBOX_DISPATCH_RAYS_DESC {
    uint64_t RaytracingPsoHandle;
    uint64_t TlasHandle;
    D3D12XBOX_SHADER_RECORD_RANGE RayGenerationShaderRecord;
    D3D12XBOX_SHADER_RECORD_RANGE MissShaderTable;
    D3D12XBOX_SHADER_RECORD_RANGE HitGroupTable;
    D3D12XBOX_SHADER_RECORD_RANGE CallableShaderTable;
    uint32_t Width;
    uint32_t Height;
    uint32_t Depth;
    uint32_t MaxBounces;
} D3D12XBOX_DISPATCH_RAYS_DESC;

typedef struct D3D12XBOX_DISPATCH_RAYS_RESULT {
    uint32_t UsedHardwareDxr;
    uint32_t Reserved;
    uint64_t FrameHash;
} D3D12XBOX_DISPATCH_RAYS_RESULT;

BLACKWALL_D3D12_API int32_t D3D12XboxInspectShader(
    const D3D12XBOX_SHADER_BYTECODE* shader,
    D3D12XBOX_SHADER_INSPECTION* out_info);

BLACKWALL_D3D12_API int32_t D3D12XboxCreateRootSignature(
    uint64_t device_handle,
    const D3D12XBOX_ROOT_SIGNATURE_DESC* desc,
    uint64_t* out_root_sig_handle);
BLACKWALL_D3D12_API int32_t D3D12XboxDestroyRootSignature(
    uint64_t device_handle,
    uint64_t root_sig_handle);

BLACKWALL_D3D12_API int32_t D3D12XboxCreateDescriptorHeap(
    uint64_t device_handle,
    const D3D12XBOX_DESCRIPTOR_HEAP_DESC* desc,
    uint64_t* out_heap_handle);
BLACKWALL_D3D12_API int32_t D3D12XboxDestroyDescriptorHeap(
    uint64_t device_handle,
    uint64_t heap_handle);
BLACKWALL_D3D12_API uint32_t D3D12XboxGetDescriptorHandleIncrementSize(
    uint64_t device_handle,
    uint32_t heap_type);

// ---------------------------------------------------------------------------
// Console-layout (raw 32/64-byte) descriptors
// ---------------------------------------------------------------------------
//
// A title writes its own descriptors into a heap in the console's 32- or
// 64-byte layout rather than through the host's view descriptions. These
// calls are where that layout is read: the raw bytes are decoded, checked,
// and written to the host's heap at the index the title asked for.

typedef enum D3D12XBOX_CONSOLE_DESCRIPTOR_KIND {
    D3D12XBOX_CONSOLE_DESCRIPTOR_SAMPLER = 0,
    D3D12XBOX_CONSOLE_DESCRIPTOR_SHADER_RESOURCE = 1,
    D3D12XBOX_CONSOLE_DESCRIPTOR_UNORDERED_ACCESS = 2,
    D3D12XBOX_CONSOLE_DESCRIPTOR_CONSTANT_BUFFER = 3
} D3D12XBOX_CONSOLE_DESCRIPTOR_KIND;

typedef enum D3D12XBOX_CONSOLE_VIEW_DIMENSION {
    D3D12XBOX_CONSOLE_VIEW_BUFFER = 0,
    D3D12XBOX_CONSOLE_VIEW_STRUCTURED_BUFFER = 1,
    D3D12XBOX_CONSOLE_VIEW_RAW_BUFFER = 2
} D3D12XBOX_CONSOLE_VIEW_DIMENSION;

typedef struct D3D12XBOX_CONSOLE_DESCRIPTOR_INFO {
    uint32_t Kind;        // D3D12XBOX_CONSOLE_DESCRIPTOR_KIND
    uint32_t WordCount;   // the words of the descriptor that were read
    uint64_t Address;     // the GPU address the descriptor names
    uint64_t SizeInBytes; // the bytes the descriptor covers
    uint32_t Format;      // the console's own format word
    uint32_t Flags;
} D3D12XBOX_CONSOLE_DESCRIPTOR_INFO;

typedef struct D3D12XBOX_CONSOLE_SAMPLER_INFO {
    uint32_t Filter;          // D3D12_FILTER bits
    uint32_t AddressU;
    uint32_t AddressV;
    uint32_t AddressW;
    float MipLodBias;
    uint32_t MaxAnisotropy;
    uint32_t ComparisonFunc;  // D3D12_COMPARISON_FUNC
    float BorderColor[4];
    float MinLod;
    float MaxLod;
} D3D12XBOX_CONSOLE_SAMPLER_INFO;

// Reads a console descriptor without writing anything: what a heap write
// would decode, so a diagnostic can ask without taking a slot.
BLACKWALL_D3D12_API int32_t D3D12XboxInspectConsoleDescriptor(
    const void* raw_descriptor,
    uint64_t raw_bytes,
    D3D12XBOX_CONSOLE_DESCRIPTOR_INFO* out_info);
BLACKWALL_D3D12_API int32_t D3D12XboxInspectConsoleSampler(
    const uint32_t words[27],
    int32_t aniso_point_mip,
    D3D12XBOX_CONSOLE_SAMPLER_INFO* out_info);

// Issue #833: what the device sampler-create slot did with console sampler
// blocks while BLACKWALL_CONSOLE_SAMPLER_DECODE is armed: blocks decoded into
// a host sampler and blocks refused by the readable-length or domain guard
// and staged as the linear-wrap stand-in. Both stay zero while the switch is
// off. Process wide, cumulative since process start.
typedef struct D3D12XBOX_CONSOLE_SAMPLER_SLOT_STATS {
    uint64_t Decoded;
    uint64_t Fallback;
} D3D12XBOX_CONSOLE_SAMPLER_SLOT_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetConsoleSamplerSlotStats(
    D3D12XBOX_CONSOLE_SAMPLER_SLOT_STATS* out_stats);

// Writes the view a console descriptor names into `heap_handle` at
// `descriptor_index`. `dxgi_format` is the host format the caller resolved
// for the resource the descriptor names (0 for a buffer view that is
// typeless). `element_stride` is the structure stride of a structured buffer
// view and zero for a typed or raw one. `resource_size_in_bytes` is what the
// resource can hold, or zero when the caller does not know it.
BLACKWALL_D3D12_API int32_t D3D12XboxWriteConsoleDescriptor(
    uint64_t device_handle,
    uint64_t heap_handle,
    uint32_t descriptor_index,
    const void* raw_descriptor,
    uint64_t raw_bytes,
    uint32_t dxgi_format,
    uint32_t view_dimension,
    uint32_t element_stride,
    uint64_t resource_size_in_bytes);
BLACKWALL_D3D12_API int32_t D3D12XboxWriteConsoleSampler(
    uint64_t device_handle,
    uint64_t heap_handle,
    uint32_t descriptor_index,
    const uint32_t words[27],
    int32_t aniso_point_mip);

// Issue #833 test harness probe (NOT retail Xbox ABI): the static samplers of
// the runtime-coverage twin built for a guest root-signature blob under the
// live BLACKWALL_CONSOLE_SAMPLER_DECODE state and the remembered console sampler
// description. It serializes the twin exactly as the twin builder does and
// reads the samplers back out of the serialized form, so a test can assert the
// appended static samplers device free. Writes up to `capacity` samplers
// starting at the first one and answers the twin's total static sampler count,
// or -1 on a host without D3D12 or a blob the twin refuses.
typedef struct D3D12XBOX_RUNTIME_COVERAGE_SAMPLER {
    uint32_t Filter;
    uint32_t AddressU;
    uint32_t AddressV;
    uint32_t AddressW;
    float MipLodBias;
    uint32_t MaxAnisotropy;
    uint32_t ComparisonFunc;
    uint32_t BorderColor;  // D3D12_STATIC_BORDER_COLOR
    float MinLod;
    float MaxLod;
    uint32_t ShaderRegister;
    uint32_t RegisterSpace;
    uint32_t ShaderVisibility;
} D3D12XBOX_RUNTIME_COVERAGE_SAMPLER;
BLACKWALL_D3D12_API int32_t BlackwallGetRuntimeCoverageStaticSamplers(
    const void* guest_blob,
    size_t guest_bytes,
    D3D12XBOX_RUNTIME_COVERAGE_SAMPLER* out_samplers,
    uint32_t capacity);

// ---------------------------------------------------------------------------
// Bindless descriptor tables and root signature remapping (stage C2)
// ---------------------------------------------------------------------------
//
// A console root signature names its bindings differently from the host's: a
// bindless table is a range of the shader-visible heap (a base index and a
// count), and a single resource is a root descriptor over a GPU address. Both
// are described here in the console's own terms, so the host signature the
// runner builds can keep the console's slot order and the console's register
// numbering.

// The host's root signature has a documented budget of 64 DWORDs: a 32-bit
// constant is one DWORD, a bindless table is one DWORD and a root descriptor is
// two. A signature over budget cannot be serialized on the host at all, so the
// plan below refuses it before the driver sees it.
#define D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT 64u
// The most 32-bit values one root-constant parameter may carry.
#define D3D12XBOX_ROOT_CONSTANTS_MAX 64u

typedef enum D3D12XBOX_ROOT_PARAMETER_KIND {
    D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS = 0,  // 32-bit constants
    D3D12XBOX_ROOT_PARAMETER_KIND_CBV = 1,        // a root constant buffer view
    D3D12XBOX_ROOT_PARAMETER_KIND_SRV = 2,        // a root shader resource view
    D3D12XBOX_ROOT_PARAMETER_KIND_UAV = 3,        // a root unordered access view
    D3D12XBOX_ROOT_PARAMETER_KIND_TABLE = 4       // a bindless descriptor table
} D3D12XBOX_ROOT_PARAMETER_KIND;

typedef enum D3D12XBOX_DESCRIPTOR_RANGE_TYPE {
    D3D12XBOX_DESCRIPTOR_RANGE_CBV = 0,
    D3D12XBOX_DESCRIPTOR_RANGE_SRV = 1,
    D3D12XBOX_DESCRIPTOR_RANGE_UAV = 2,
    D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER = 3
} D3D12XBOX_DESCRIPTOR_RANGE_TYPE;

// One root parameter as the console declares it. `ShaderRegister` is the
// console's register within `RangeType` (or within constants/CBV), and for a
// table `BaseDescriptor`/`NumDescriptors` are the window of the shader-visible
// heap the title indexes into. `Visibility` is a D3D12_SHADER_VISIBILITY with 0
// meaning the host's ALL.
typedef struct D3D12XBOX_ROOT_PARAMETER_DESC {
    uint32_t Kind;             // D3D12XBOX_ROOT_PARAMETER_KIND
    uint32_t ShaderRegister;
    uint32_t RegisterSpace;
    uint32_t Num32BitValues;   // KIND_CONSTANTS
    uint32_t RangeType;        // KIND_TABLE: D3D12XBOX_DESCRIPTOR_RANGE_TYPE
    uint32_t HeapType;         // KIND_TABLE: D3D12XBOX_DESCRIPTOR_HEAP_TYPE
    uint32_t BaseDescriptor;   // KIND_TABLE: the first heap index of the table
    uint32_t NumDescriptors;   // KIND_TABLE: how many entries the table spans
    uint32_t Visibility;       // D3D12_SHADER_VISIBILITY, 0 = ALL
    uint32_t Flags;            // reserved, must be 0
} D3D12XBOX_ROOT_PARAMETER_DESC;

typedef struct D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC {
    uint32_t NumParameters;
    uint32_t Flags;  // D3D12_ROOT_SIGNATURE_FLAGS, 0 = the host's 32-bit default
    const D3D12XBOX_ROOT_PARAMETER_DESC* Parameters;
} D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC;

// What one console root parameter becomes on the host. `HostSlot` is the slot
// the parameter takes in the host signature and is the console's own order, so
// a title's `SetGraphicsRootDescriptorTable(n, ...)` reaches the same parameter
// it named.
typedef struct D3D12XBOX_ROOT_PARAMETER_REMAP {
    uint32_t HostSlot;         // the host root parameter index
    uint32_t HostType;         // D3D12_ROOT_PARAMETER_TYPE as an integer
    uint32_t Kind;             // D3D12XBOX_ROOT_PARAMETER_KIND
    uint32_t RangeType;        // D3D12XBOX_DESCRIPTOR_RANGE_TYPE of a table
    uint32_t HeapType;         // the heap a table is resolved from
    uint32_t ShaderRegister;
    uint32_t RegisterSpace;
    uint32_t BaseDescriptor;   // a table's first console heap index
    uint32_t NumDescriptors;   // a table's entry count, or the constant count
    uint32_t Cost;             // the DWORDs this parameter costs
} D3D12XBOX_ROOT_PARAMETER_REMAP;

// The whole remap: the per-parameter slots (in the caller's array) and the
// totals the host signature is held to.
typedef struct D3D12XBOX_ROOT_SIGNATURE_PLAN {
    uint32_t NumParameters;
    uint32_t NumTables;
    uint32_t NumRootDescriptors;
    uint32_t NumTablesFromSamplerHeap;  // tables that must resolve from the sampler heap
    uint32_t NumTablesFromViewHeap;     // tables that must resolve from the CBV/SRV/UAV heap
    uint32_t Total32BitValues;
    uint32_t Cost;                      // DWORDs, at most the limit above
    uint32_t FirstUavRootDescriptor;    // host slot of the first root UAV, or 0xFFFFFFFF
} D3D12XBOX_ROOT_SIGNATURE_PLAN;

// Plans the host signature for a console one: validates every parameter against
// the host's limits and fills `remaps` (up to `capacity`) and `out_plan`. Needs
// no device. A signature that cannot be remapped is refused with the offending
// parameter index reported in `out_bad_parameter` when that pointer is not null.
// `remaps` may be null when only the totals and the refusals are wanted.
BLACKWALL_D3D12_API int32_t D3D12XboxPlanBindlessRootSignature(
    const D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC* desc,
    D3D12XBOX_ROOT_PARAMETER_REMAP* remaps,
    uint32_t capacity,
    D3D12XBOX_ROOT_SIGNATURE_PLAN* out_plan,
    uint32_t* out_bad_parameter);

BLACKWALL_D3D12_API int32_t D3D12XboxCreateBindlessRootSignature(
    uint64_t device_handle,
    const D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC* desc,
    uint64_t* out_root_sig_handle);

// Registers the GPU address range a host resource owns, so that a console
// descriptor naming one of those addresses can be resolved to the resource the
// host has to build a shader resource or unordered access view from. The runner
// registers what it creates; `resource` is an ID3D12Resource the caller keeps
// alive, and registering the same resource again replaces its range.
BLACKWALL_D3D12_API int32_t D3D12XboxRegisterResourceRange(
    uint64_t device_handle,
    void* resource,
    uint64_t gpu_address,
    uint64_t size_in_bytes);
BLACKWALL_D3D12_API int32_t D3D12XboxUnregisterResourceRange(
    uint64_t device_handle,
    void* resource);

// Stages a table of console descriptors the title wrote into its own memory:
// `raw` holds `raw_bytes` bytes of console descriptors, each `descriptor_bytes`
// long (32 or 64), decoded and written into `heap_handle` starting at
// `base_descriptor`. Every descriptor is held to the same rules a single console
// write is (`dxgi_format`, `view_dimension`, `element_stride` and
// `resource_size_in_bytes` say what a view of it needs); one the host cannot
// take refuses the whole table, so a partial table is never left behind.
// `out_staged` reports how many entries reached the heap.
BLACKWALL_D3D12_API int32_t D3D12XboxStageConsoleDescriptorTable(
    uint64_t device_handle,
    uint64_t heap_handle,
    uint32_t base_descriptor,
    const void* raw,
    uint64_t raw_bytes,
    uint32_t descriptor_bytes,
    uint32_t dxgi_format,
    uint32_t view_dimension,
    uint32_t element_stride,
    uint64_t resource_size_in_bytes,
    uint32_t* out_staged);

// Records the table a console root parameter binds. The window is checked
// against the plan the signature was built from and against the heap's own
// size; a table that does not fit is refused here rather than read past the
// heap by the driver.
BLACKWALL_D3D12_API int32_t D3D12XboxSetRootTable(
    uint64_t device_handle,
    uint64_t root_sig_handle,
    uint32_t root_param_index,
    uint64_t heap_handle,
    uint32_t base_descriptor,
    uint32_t num_descriptors);

// Records the 32-bit constants of a console root-constant parameter.
BLACKWALL_D3D12_API int32_t D3D12XboxSetRootConstants(
    uint64_t device_handle,
    uint64_t root_sig_handle,
    uint32_t root_param_index,
    const uint32_t* values,
    uint32_t count,
    uint32_t dest_offset);

// Records the GPU address of a console root descriptor (CBV, SRV or UAV).
BLACKWALL_D3D12_API int32_t D3D12XboxSetRootDescriptor(
    uint64_t device_handle,
    uint64_t root_sig_handle,
    uint32_t root_param_index,
    uint64_t gpu_address);

// What the last draw or dispatch applied for one root parameter.
typedef struct D3D12XBOX_ROOT_BINDING_INFO {
    uint32_t Kind;              // D3D12XBOX_ROOT_PARAMETER_KIND
    uint32_t Bound;             // a binding is recorded for this parameter
    uint32_t AppliedCount;      // draws/dispatches that applied this parameter
    uint32_t StaleResyncs;      // times the table was re-resolved because its heap moved
    uint64_t HeapHandle;        // the heap a table was resolved from
    uint32_t BaseDescriptor;
    uint32_t NumDescriptors;
    uint64_t TableGpuHandle;    // the host GPU descriptor handle the draw/dispatch used
    uint64_t GpuAddress;        // the address a root descriptor names
    uint32_t Num32BitValues;    // constants set
} D3D12XBOX_ROOT_BINDING_INFO;

BLACKWALL_D3D12_API int32_t D3D12XboxGetRootBindingInfo(
    uint64_t device_handle,
    uint64_t root_sig_handle,
    uint32_t root_param_index,
    D3D12XBOX_ROOT_BINDING_INFO* out_info);

// What the binding path did in total, so a run can say whether a draw or a
// dispatch actually applied a console root signature.
typedef struct D3D12XBOX_ROOT_BINDING_STATS {
    uint64_t TablesBound;
    uint64_t TablesRefused;
    uint64_t TablesResynced;
    uint64_t DescriptorsStaged;
    uint64_t RootDescriptorsBound;
    uint64_t ConstantsBound;
    uint64_t DrawsApplied;
    uint64_t DispatchesApplied;
    // The guest command-list half. A guest list re-publishes the raw GPU table
    // handles it was given at its next draw or dispatch; one of those handles
    // names a descriptor of the heap set it was recorded under, so it is dropped
    // when the list's descriptor heaps are replaced. A guest list is made by a
    // device proxy and belongs to no handle-based device, so these two are
    // process wide while the counters above are per device.
    uint64_t GuestTablesRepublished;
    uint64_t GuestTablesDropped;
    // Issue #772: table-indirection metadata buffers written and recorded at a
    // table bind, and table binds whose metadata the plan or the host refused.
    // Both stay zero while BLACKWALL_TABLE_INDIRECTION_METADATA is off.
    uint64_t TableMetadataBound;
    uint64_t TableMetadataRefused;
    // Issue #1226: one-register table binds promoted to a root descriptor and
    // table binds left on the descriptor-table path. Both stay zero while
    // BLACKWALL_ROOT_BINDING_PROMOTION is off.
    uint64_t RootBindingsPromoted;
    uint64_t RootBindingsFallback;
} D3D12XBOX_ROOT_BINDING_STATS;

BLACKWALL_D3D12_API int32_t D3D12XboxGetRootBindingStats(
    uint64_t device_handle,
    D3D12XBOX_ROOT_BINDING_STATS* out_stats);

// The guest-facing object of a bindless signature, for
// SetGraphicsRootSignature and SetComputeRootSignature. When a guest command
// list has this object set, its next DrawInstanced, DrawIndexedInstanced,
// Dispatch or ExecuteIndirect publishes the bindings recorded through
// D3D12XboxSetRootTable, D3D12XboxSetRootConstants and
// D3D12XboxSetRootDescriptor before it is submitted, which is what makes the
// console binding model reach a guest command list. Reference counted; release
// it through its own vtable (slot 2), as any COM object.
BLACKWALL_D3D12_API int32_t D3D12XboxGetBindlessRootSignatureObject(
    uint64_t device_handle,
    uint64_t root_sig_handle,
    void** out_root_signature);

BLACKWALL_D3D12_API int32_t D3D12XboxCreateGraphicsPipelineState(
    uint64_t device_handle,
    const D3D12XBOX_GRAPHICS_PSO_DESC* desc,
    uint64_t* out_pso_handle);
BLACKWALL_D3D12_API int32_t D3D12XboxCreateComputePipelineState(
    uint64_t device_handle,
    const D3D12XBOX_COMPUTE_PSO_DESC* desc,
    uint64_t* out_pso_handle);
BLACKWALL_D3D12_API int32_t D3D12XboxCreateRaytracingPipelineState(
    uint64_t device_handle,
    const D3D12XBOX_RAYTRACING_PSO_DESC* desc,
    uint64_t* out_pso_handle);
BLACKWALL_D3D12_API int32_t D3D12XboxGetShaderIdentifier(
    uint64_t device_handle,
    uint64_t rtpso_handle,
    const char* export_name,
    void* out_identifier_32bytes);
BLACKWALL_D3D12_API int32_t D3D12XboxDispatchRays(
    uint64_t device_handle,
    const D3D12XBOX_DISPATCH_RAYS_DESC* desc,
    const char* optional_ppm_path,
    D3D12XBOX_DISPATCH_RAYS_RESULT* out_result);
BLACKWALL_D3D12_API int32_t D3D12XboxTraceRayInline(
    uint64_t device_handle,
    uint64_t tlas_handle,
    const SCARLETT_RAY_DESC* ray,
    uint32_t ray_flags,
    uint32_t instance_inclusion_mask,
    SCARLETT_RAY_HIT* out_hit);
BLACKWALL_D3D12_API int32_t D3D12XboxDestroyPipelineState(
    uint64_t device_handle,
    uint64_t pso_handle);

BLACKWALL_D3D12_API int32_t D3D12XboxDispatchCompute(
    uint64_t device_handle,
    uint64_t pso_handle,
    uint32_t group_x,
    uint32_t group_y,
    uint32_t group_z,
    const uint32_t* root_constants,
    uint32_t root_constant_count,
    void* out_uav_data,
    uint32_t uav_byte_size);

BLACKWALL_D3D12_API int32_t D3D12XboxRenderWithPipelineState(
    uint64_t device_handle,
    uint64_t pso_handle,
    uint32_t width,
    uint32_t height,
    uint32_t vertex_count,
    const char* optional_ppm_path,
    uint64_t* out_pixel_hash);

BLACKWALL_D3D12_API int32_t D3D12XboxGetPipelineCacheStats(
    uint64_t device_handle,
    D3D12XBOX_PIPELINE_CACHE_STATS* out_stats);

// ---------------------------------------------------------------------------
// Stage C3: the pipeline library and the PSO disk cache
// ---------------------------------------------------------------------------
//
// A pipeline library is the driver's own serialized record of the pipeline
// states a title built.  Loaded again on a later run, a state it holds is handed
// back instead of being compiled, which is what takes the compile hitch out of a
// second boot.  The library that is handed out here is a COM object with
// ID3D12PipelineLibrary's own slot order, so a title calls it as it always does;
// the calls below are the same object reached by handle, so a harness can drive
// and observe it without guessing slot numbers.

// What one library holds and what the cache did with it.  `SerializedSize` is
// the size of the blob `Serialize` writes, `StoredPipelines` the number of states
// the library was given, and `RebuiltFromScratch` is 1 when a blob was refused
// and an empty library was made in its place (a blob from another driver version,
// another adapter, a truncated file or a corrupt one).  The remaining five are
// the device's own counters, repeated here so one call answers for the library.
typedef struct D3D12XBOX_PIPELINE_LIBRARY_INFO {
    uint64_t SerializedSize;
    uint64_t StoredPipelines;
    uint32_t RebuiltFromScratch;
    uint32_t Reserved;
    uint64_t PsoHits;
    uint64_t PsoStores;
    uint64_t CacheWrites;
    uint64_t CacheLoads;
    uint64_t CacheFallbacks;
} D3D12XBOX_PIPELINE_LIBRARY_INFO;

// Makes a library, from a serialized blob when one is given and empty otherwise.
// A blob whose header, length or checksum does not hold, or one the driver
// refuses (a version or adapter mismatch), makes an empty library instead of
// failing: the run keeps building its pipelines and the cache is rebuilt, which
// is what `RebuiltFromScratch` reports.  `out_info` may be null.  The object is
// reference counted; release it through its own vtable (slot 2).
BLACKWALL_D3D12_API int32_t D3D12XboxCreatePipelineLibrary(
    uint64_t device_handle,
    const void* library_blob,
    uint64_t blob_size,
    void** out_library,
    D3D12XBOX_PIPELINE_LIBRARY_INFO* out_info);

// Names the library the device looks in before it compiles a pipeline, or clears
// it (a null library).  This is the warm-up: a state the library holds is
// returned without a compile, and one it does not hold is compiled and stored.
BLACKWALL_D3D12_API int32_t D3D12XboxSetActivePipelineLibrary(
    uint64_t device_handle,
    void* library);
BLACKWALL_D3D12_API int32_t D3D12XboxGetActivePipelineLibrary(
    uint64_t device_handle,
    void** out_library);

// Drops one reference on a library object, as the object's own Release does. The
// object is freed when the last one goes.
BLACKWALL_D3D12_API int32_t D3D12XboxDestroyPipelineLibrary(
    uint64_t device_handle,
    void* library);

// The serialized blob of a library, exactly as `Serialize` writes it: the size
// the blob needs is answered whether or not a buffer is given, and a buffer too
// small is refused without writing anything.
BLACKWALL_D3D12_API int32_t D3D12XboxSerializePipelineLibrary(
    uint64_t device_handle,
    void* library,
    void* out_blob,
    uint64_t buffer_size,
    uint64_t* out_size);

// Where the PSO cache keeps its files.  An empty directory turns the cache off.
BLACKWALL_D3D12_API int32_t D3D12XboxSetPipelineCacheDirectory(
    uint64_t device_handle,
    const char* directory);
BLACKWALL_D3D12_API int32_t D3D12XboxGetPipelineCacheDirectory(
    uint64_t device_handle,
    char* out_directory,
    uint32_t buffer_size);

// Writes a library to the cache directory as `<directory>/<name>.psocache`, under
// a header naming the format, the adapter and the blob's length and checksum.  The
// file is written to a temporary name first and replaced in one call, so a crash
// leaves the previous cache file or none, never half of one.
BLACKWALL_D3D12_API int32_t D3D12XboxSavePipelineCache(
    uint64_t device_handle,
    void* library,
    const char* name,
    uint64_t* out_bytes_written);

// Reads it back, validating all of that before the blob reaches the driver, and
// answers a library as D3D12XboxCreatePipelineLibrary does (including a rebuilt
// one when the file is truncated, corrupt or from another adapter).
BLACKWALL_D3D12_API int32_t D3D12XboxLoadPipelineCache(
    uint64_t device_handle,
    const char* name,
    void** out_library,
    D3D12XBOX_PIPELINE_LIBRARY_INFO* out_info);

// xgameruntime.dll exports are declared in blackwall/gdk/xgameruntime_abi.h.

// ---------------------------------------------------------------------------
// XboxBvhBuilder.dll exports
// ---------------------------------------------------------------------------
BLACKWALL_BVH_API int32_t XboxBvhGetPrebuildInfo(
    uint32_t triangle_count,
    uint32_t build_flags,
    D3D12XBOX_RT_AS_PREBUILD_INFO* out_info);
BLACKWALL_BVH_API int32_t XboxBvhBuildBlas(
    const SCARLETT_BVH_BUILD_DESC* desc,
    uint64_t* out_blas_handle);
BLACKWALL_BVH_API int32_t XboxBvhUpdateBlas(
    uint64_t blas_handle,
    const SCARLETT_BVH_BUILD_DESC* desc);
BLACKWALL_BVH_API int32_t XboxBvhBuildTlas(
    const uint64_t* blas_handles,
    uint32_t blas_count,
    uint64_t* out_tlas_handle);
BLACKWALL_BVH_API int32_t XboxBvhGetStats(
    uint64_t handle,
    SCARLETT_BVH_STATS* out_stats);
BLACKWALL_BVH_API int32_t XboxBvhTraceSingleRay(
    uint64_t tlas_handle,
    const SCARLETT_RAY_DESC* ray,
    SCARLETT_RAY_HIT* out_hit);
BLACKWALL_BVH_API int32_t XboxBvhDispatchRays(
    uint64_t tlas_handle,
    const SCARLETT_RT_DISPATCH_DESC* desc,
    const char* optional_ppm_path,
    uint64_t* out_frame_hash);
BLACKWALL_BVH_API int32_t XboxBvhDestroy(uint64_t handle);

// ---------------------------------------------------------------------------
// The remaining DXR surface of XboxBvhBuilder.dll (mangled C++ ABI, 16 exports)
// ---------------------------------------------------------------------------
//
// The console's builder ABI also carries the batched commands and the
// serialized form of a structure, which a title uses when it builds a frame's
// whole batch on one command list or saves a structure and rehydrates it on a
// later run. They are C++ member functions of `XboxBvhBuilder` and are exported
// by their MSVC-mangled names in `src/shims/xbox_bvh_builder.def`; the four below
// complete the 24-item DXR / XboxBvhBuilder surface this tree tracks:
//
//   ?BuildRaytracingAccelerationStructureBatchedX@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z
//     (void) (ID3D12GraphicsCommandList4* list, uint32_t num_descs,
//             const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* descs)
//     Records the whole batch on one command list and submits it once.
//   ?SerializeRaytracingAccelerationStructureX@XboxBvhBuilder@@QEAAJ_KPEAX_KPEA_K@Z
//     (int32_t) (uint64_t structure_va, void* blob, uint64_t blob_size,
//                uint64_t* out_size)
//     Writes the structure's serialized bytes to the caller's memory; a null or
//     too small buffer answers the size and writes nothing.
//   ?RehydrateRaytracingAccelerationStructureFromBlobX@XboxBvhBuilder@@QEAAJ_KPEBX_K_K@Z
//     (int32_t) (uint64_t dest_va, const void* blob, uint64_t blob_size,
//                uint64_t result_bytes)
//     Uploads serialized bytes and turns them back into a structure with the
//     device's DESERIALIZE copy.
//   ?DiscardRaytracingAccelerationStructureX@XboxBvhBuilder@@QEAAJ_K@Z
//     (int32_t) (uint64_t structure_va)
//     Drops a structure the builder kept for the title, with its resources.

}  // extern "C"

// Issue #846: formats the two command-allocator outcome fields the shim [STATS]
// line carries ("cmdalloc_null_device=<n> cmdalloc_host_refused=<n> "), so the
// stats line and the device-free test read the same text.
inline void FormatCommandAllocatorStatsFields(char* out, size_t capacity,
                                              uint64_t null_device_fallbacks,
                                              uint64_t host_refusals) noexcept {
    if (out == nullptr || capacity == 0) return;
    const int written = std::snprintf(
        out, capacity, "cmdalloc_null_device=%llu cmdalloc_host_refused=%llu ",
        static_cast<unsigned long long>(null_device_fallbacks),
        static_cast<unsigned long long>(host_refusals));
    if (written < 0) out[0] = '\0';
}

// Issue #922: formats the two live GPU timestamp tick source outcome fields the
// shim [STATS] line carries ("framegpu_ok=<n> framegpu_refused=<n> "), so the
// stats line and the device-free test read the same text. `resolved` counts the
// pairs the source answered to the present pacer and `refused` the frames it
// answered no reading for (the switch off, no timestamp support, a pair still
// in flight or a pair the bounded timestamp pair refused).
inline void FormatFrameGpuTickStatsFields(char* out, size_t capacity, uint64_t resolved,
                                          uint64_t refused) noexcept {
    if (out == nullptr || capacity == 0) return;
    const int written = std::snprintf(
        out, capacity, "framegpu_ok=%llu framegpu_refused=%llu ",
        static_cast<unsigned long long>(resolved), static_cast<unsigned long long>(refused));
    if (written < 0) out[0] = 0;
}

// Issue #1104: formats the guarded pipeline-compile outcome fields the shim
// [STATS] line carries ("pso_compile_failures=<n> pso_compile_removals=<n> "),
// so the stats line and tests read the same text. Issue #1122 adds
// "pso_compile_removal_skips=<n> ", the compiles answered from the removal
// latch without a host call.
inline void FormatPipelineCompileRemovalStatsFields(char* out, size_t capacity,
                                                    uint64_t failures,
                                                    uint64_t removals,
                                                    uint64_t skips = 0) noexcept {
    if (out == nullptr || capacity == 0) return;
    const int written = std::snprintf(
        out, capacity,
        "pso_compile_failures=%llu pso_compile_removals=%llu "
        "pso_compile_removal_skips=%llu ",
        static_cast<unsigned long long>(failures),
        static_cast<unsigned long long>(removals),
        static_cast<unsigned long long>(skips));
    if (written < 0) out[0] = '\0';
}

// Issue #1103: formats the refused-handle field the shim [STATS] line carries
// ("deschandle_refused=<n> "), so the stats line and the device-free test read
// the same text. `refused` counts every host descriptor write refused before
// the host was asked because the destination handle named no registered host
// heap CPU slot.
inline void FormatDescriptorHandleRefusedStatsField(char* out, size_t capacity,
                                                    uint64_t refused) noexcept {
    if (out == nullptr || capacity == 0) return;
    const int written = std::snprintf(out, capacity, "deschandle_refused=%llu ",
                                      static_cast<unsigned long long>(refused));
    if (written < 0) out[0] = '\0';
}

// Issue #1194: formats the failed resource-creation fields the shim [STATS] line
// carries ("res_create_failures=<n> res_create_removals=<n> "), so the stats
// line and the device-free test read the same text. `failures` counts every
// committed, placed, reserved and address-slot creation the host refused, and
// `removals` the subset whose device-removal reason was non-zero and latched
// through the removal tracker. Both stay zero while every creation succeeds.
inline void FormatResourceCreateRemovalStatsFields(char* out, size_t capacity,
                                                   uint64_t failures,
                                                   uint64_t removals) noexcept {
    if (out == nullptr || capacity == 0) return;
    const int written = std::snprintf(
        out, capacity, "res_create_failures=%llu res_create_removals=%llu ",
        static_cast<unsigned long long>(failures),
        static_cast<unsigned long long>(removals));
    if (written < 0) out[0] = '\0';
}

// Issue #1194: the one line the shim logs when a failed resource creation
// latched a device removal. It names the console call, the failure code the
// call returned and the device-removal reason the latch stored, so a boot log
// states which creation failed and why. The text is the same the shim prints
// and the device-free test reads.
inline void FormatResourceCreateRemovalLog(char* out, size_t capacity, const char* call_name,
                                           uint32_t call_hresult,
                                           uint32_t removal_reason) noexcept {
    if (out == nullptr || capacity == 0) return;
    const int written = std::snprintf(
        out, capacity,
        "[Blackwall][d3d12_xs] %s failed (hr=0x%08X) saw device removed "
        "(reason=0x%08X)\n",
        call_name != nullptr ? call_name : "resource-create",
        static_cast<unsigned>(call_hresult), static_cast<unsigned>(removal_reason));
    if (written < 0) out[0] = '\0';
}
