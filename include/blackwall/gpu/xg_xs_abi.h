// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <cstdint>

#if defined(_WIN32)
#if defined(BLACKWALL_BUILDING_XG_XS)
#define BLACKWALL_XG_API __declspec(dllexport)
#else
#define BLACKWALL_XG_API __declspec(dllimport)
#endif
#define BLACKWALL_XG_CALL __stdcall
#else
#define BLACKWALL_XG_API __attribute__((visibility("default")))
#define BLACKWALL_XG_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Verified Xbox Series X|S xg_xs.dll swizzle/tile mode constants.
typedef enum XG_SWIZZLE_MODE {
    XG_SWIZZLE_MODE_LINEAR = 0,
    XG_SWIZZLE_MODE_256B_S = 1,
    XG_SWIZZLE_MODE_256B_D = 2,
    XG_SWIZZLE_MODE_256B_R = 3,
    XG_SWIZZLE_MODE_4KB_Z = 4,
    XG_SWIZZLE_MODE_4KB_S = 5,
    XG_SWIZZLE_MODE_4KB_D = 6,
    XG_SWIZZLE_MODE_4KB_R = 7,
    XG_SWIZZLE_MODE_64KB_Z = 8,
    XG_SWIZZLE_MODE_64KB_S = 9,
    XG_SWIZZLE_MODE_64KB_D = 10,
    XG_SWIZZLE_MODE_64KB_R = 11,
    XG_SWIZZLE_MODE_64KB_Z_T = 16,
    XG_SWIZZLE_MODE_64KB_S_T = 17,
    XG_SWIZZLE_MODE_64KB_D_T = 18,
    XG_SWIZZLE_MODE_64KB_R_T = 19,
    XG_SWIZZLE_MODE_4KB_Z_X = 20,
    XG_SWIZZLE_MODE_4KB_S_X = 21,
    XG_SWIZZLE_MODE_4KB_D_X = 22,
    XG_SWIZZLE_MODE_4KB_R_X = 23,
    XG_SWIZZLE_MODE_64KB_Z_X = 24,
    XG_SWIZZLE_MODE_64KB_S_X = 25,
    XG_SWIZZLE_MODE_64KB_D_X = 26,
    XG_SWIZZLE_MODE_64KB_R_X = 27
} XG_SWIZZLE_MODE;

typedef struct XG_SAMPLE_DESC {
    uint32_t Count;
    uint32_t Quality;
} XG_SAMPLE_DESC;

// Layouts below follow what the title passes to XGCreateTexture2DComputer and
// reads back from the layout query. Fields whose meaning is not established
// are named Reserved*.
typedef struct XG_TEXTURE2D_DESC {
    uint32_t Width;
    uint32_t Height;
    uint32_t MipLevels;
    uint32_t ArraySize;
    uint32_t Format;
    XG_SAMPLE_DESC SampleDesc;
    uint32_t Usage;
    uint32_t BindFlags;
    uint32_t CPUAccessFlags;
    uint32_t MiscFlags;
    uint32_t SwizzleMode;  // +0x2C: result of XGComputeOptimalSwizzleMode
    uint32_t Pitch;
} XG_TEXTURE2D_DESC;

// A 1D texture or 1D array. Its surface is one element row, so the fields that
// would describe rows and columns are the width and the array size.
typedef struct XG_TEXTURE1D_DESC {
    uint32_t Width;
    uint32_t MipLevels;
    uint32_t ArraySize;
    uint32_t Format;
    uint32_t Usage;
    uint32_t BindFlags;
    uint32_t CPUAccessFlags;
    uint32_t MiscFlags;
    uint32_t SwizzleMode;  // result of XGComputeOptimalSwizzleMode / XGSuggestSwizzleMode
    uint32_t Pitch;
} XG_TEXTURE1D_DESC;

// A volume. Depth is the volume's own depth, not an array size: the console lays
// a volume's depth slices in whole surfaces one mip chain apart.
typedef struct XG_TEXTURE3D_DESC {
    uint32_t Width;
    uint32_t Height;
    uint32_t Depth;
    uint32_t MipLevels;
    uint32_t Format;
    XG_SAMPLE_DESC SampleDesc;
    uint32_t Usage;
    uint32_t BindFlags;
    uint32_t CPUAccessFlags;
    uint32_t MiscFlags;
    uint32_t SwizzleMode;
    uint32_t Pitch;
} XG_TEXTURE3D_DESC;

// A buffer resource. Its layout is linear: one row, no swizzle, alignment only.
typedef struct XG_BUFFER_DESC {
    uint64_t Width;
    uint32_t Usage;
    uint32_t BindFlags;
    uint32_t CPUAccessFlags;
    uint32_t MiscFlags;
    uint32_t StructureByteStride;
    uint32_t Reserved;
} XG_BUFFER_DESC;

typedef struct XG_MIPLEVEL_LAYOUT {
    uint64_t SizeBytes;               // +0x00
    uint64_t OffsetBytes;             // +0x08
    uint64_t Slice2DSizeBytes;        // +0x10
    uint32_t PitchPixels;             // +0x18
    uint32_t PitchBytes;              // +0x1C
    uint32_t AlignmentBytes;          // +0x20
    uint32_t PaddedWidthElements;     // +0x24
    uint32_t PaddedHeightElements;    // +0x28
    uint32_t PaddedDepthOrArraySize;  // +0x2C
    uint32_t WidthElements;           // +0x30
    uint32_t HeightElements;          // +0x34
    uint32_t ReservedWidth;           // +0x38: the title reads this as the mip width
    uint32_t ReservedHeight;          // +0x3C: the title reads this as the mip height
    uint32_t DepthOrArraySize;        // +0x40
    uint32_t SampleCount;             // +0x44
    uint32_t SwizzleMode;             // +0x48
    uint32_t Reserved4C[5];           // +0x4C
    uint32_t Reserved60;              // +0x60: 1 in every layout observed
    uint32_t Reserved64;              // +0x64: per-mip flag tested by the title, 0 when observed
    uint64_t Reserved68;              // +0x68
} XG_MIPLEVEL_LAYOUT;

typedef struct XG_PLANE_LAYOUT {
    uint32_t Usage;               // +0x00
    uint64_t SizeBytes;           // +0x08
    uint64_t Reserved10;          // +0x10: equal to SizeBytes when observed
    uint64_t BaseOffsetBytes;     // +0x18
    uint64_t BaseAlignmentBytes;  // +0x20
    uint32_t BytesPerElement;     // +0x28
    uint32_t Reserved2C;          // +0x2C: mip index the title switches to when Reserved64 is set
    uint32_t Reserved30;          // +0x30
    XG_MIPLEVEL_LAYOUT MipLayout[15];  // +0x38
} XG_PLANE_LAYOUT;

typedef struct XG_RESOURCE_LAYOUT {
    uint64_t SizeBytes;
    uint64_t BaseAlignmentBytes;
    uint32_t MipLevels;
    uint32_t Planes;
    XG_PLANE_LAYOUT Plane[4];  // +0x18
    uint32_t Dimension;
} XG_RESOURCE_LAYOUT;

#ifdef __cplusplus
static_assert(sizeof(XG_MIPLEVEL_LAYOUT) == 0x70, "XG_MIPLEVEL_LAYOUT is 0x70 bytes");
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, ReservedWidth) == 0x38, "mip width offset");
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, Reserved64) == 0x64, "mip flag offset");
static_assert(offsetof(XG_PLANE_LAYOUT, MipLayout) == 0x38, "plane header is 0x38 bytes");
static_assert(offsetof(XG_RESOURCE_LAYOUT, Plane) == 0x18, "resource header is 0x18 bytes");
static_assert(offsetof(XG_TEXTURE2D_DESC, SwizzleMode) == 0x2C, "swizzle mode offset");
#endif

// Verified exports from EmbeddedXvd/Windows/System32/xg_xs.dll
BLACKWALL_XG_API uint32_t BLACKWALL_XG_CALL XGComputeOptimalSwizzleMode(
    uint32_t resourceDimension,
    uint32_t format,
    uint32_t width,
    uint32_t height,
    uint32_t depthOrArraySize,
    uint32_t sampleCount,
    uint32_t bindFlags,
    uint32_t reserved);  // 8th argument, 0 at every call seen

typedef struct XG_RESOURCE_DESC {
    uint32_t Dimension;       // D3D12_RESOURCE_DIMENSION
    uint64_t Alignment;
    uint64_t Width;
    uint32_t Height;
    uint16_t DepthOrArraySize;
    uint16_t MipLevels;
    uint32_t Format;
    XG_SAMPLE_DESC SampleDesc;
    uint32_t Layout;
    uint32_t Flags;
} XG_RESOURCE_DESC;

BLACKWALL_XG_API int32_t BLACKWALL_XG_CALL XGCreateTexture2DComputer(
    const XG_TEXTURE2D_DESC* desc,
    void** computer);

BLACKWALL_XG_API int32_t BLACKWALL_XG_CALL XGSuggestSwizzleMode(
    const XG_RESOURCE_DESC* desc,
    uint32_t flags,
    uint32_t* out_swizzle_mode);

BLACKWALL_XG_API int32_t BLACKWALL_XG_CALL XGCreateTextureComputer(
    const XG_RESOURCE_DESC* desc,
    void** computer);

// The computers of the other resource dimensions the console library carries.
// Each answers the same layout/offset/copy vtable as the 2D one.
BLACKWALL_XG_API int32_t BLACKWALL_XG_CALL XGCreateTexture1DComputer(
    const XG_TEXTURE1D_DESC* desc,
    void** computer);

BLACKWALL_XG_API int32_t BLACKWALL_XG_CALL XGCreateTexture3DComputer(
    const XG_TEXTURE3D_DESC* desc,
    void** computer);

BLACKWALL_XG_API int32_t BLACKWALL_XG_CALL XGCreateBufferComputer(
    const XG_BUFFER_DESC* desc,
    void** computer);

// The layout query of each dimension, without a computer object: what a title
// that only holds a description asks for.
BLACKWALL_XG_API int32_t BLACKWALL_XG_CALL XGGetTexture1DLayout(
    const XG_TEXTURE1D_DESC* desc,
    XG_RESOURCE_LAYOUT* layout);

BLACKWALL_XG_API int32_t BLACKWALL_XG_CALL XGGetTexture2DLayout(
    const XG_TEXTURE2D_DESC* desc,
    XG_RESOURCE_LAYOUT* layout);

BLACKWALL_XG_API int32_t BLACKWALL_XG_CALL XGGetTexture3DLayout(
    const XG_TEXTURE3D_DESC* desc,
    XG_RESOURCE_LAYOUT* layout);

BLACKWALL_XG_API int32_t BLACKWALL_XG_CALL XGGetBufferLayout(
    const XG_BUFFER_DESC* desc,
    XG_RESOURCE_LAYOUT* layout);

#ifdef __cplusplus
}
#endif
