// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_XG_XS 1
#include "blackwall/gpu/xg_xs_abi.h"
#include "blackwall/gpu/xg_layout.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>

namespace {

constexpr int32_t kHrOk = 0;
constexpr int32_t kInvalidArg = static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
constexpr int32_t kNotImpl = static_cast<int32_t>(0x80004001u);     // E_NOTIMPL
constexpr int32_t kFail = static_cast<int32_t>(0x80004005u);        // E_FAIL
constexpr uint32_t kMaxMips = 15;

bool TraceEnabled() {
    const char* v = std::getenv("BLACKWALL_TRACE");
    return v && v[0] != '\0' && v[0] != '0';
}

uint64_t AlignUp(uint64_t value, uint64_t align) {
    if (align <= 1) return value;
    return (value + align - 1) & ~(align - 1);
}

uint32_t TrailingZeros(uint32_t v) {
    uint32_t n = 0;
    while (v != 0 && (v & 1u) == 0) {
        v >>= 1;
        ++n;
    }
    return n;
}

void ComputeLayout(const XG_TEXTURE2D_DESC& desc, XG_RESOURCE_LAYOUT& out) {
    blackwall::gpu::xg::ComputeTexture2DLayout(desc, &out);
}

// Console ABI records of the D3D tiled-resource queries (D3D_PACKED_MIP_INFO,
// D3D_TILE_SHAPE, D3D_SUBRESOURCE_TILING) and the swizzle pattern record.
struct XgPackedMipInfo {
    uint8_t NumStandardMips;
    uint8_t NumPackedMips;
    uint16_t Reserved;
    uint32_t NumTilesForPackedMips;
    uint32_t StartTileIndexInOverallResource;
};
static_assert(sizeof(XgPackedMipInfo) == 12, "packed mip info is 12 bytes");

struct XgTileShape {
    uint32_t WidthInTexels;
    uint32_t HeightInTexels;
    uint32_t DepthInTexels;
};
static_assert(sizeof(XgTileShape) == 12, "tile shape is 12 bytes");

struct XgSubresourceTiling {
    uint32_t WidthInTiles;
    uint16_t HeightInTiles;
    uint16_t DepthInTiles;
    uint32_t StartTileIndexInOverallResource;
};
static_assert(sizeof(XgSubresourceTiling) == 12, "subresource tiling is 12 bytes");

struct XgSwizzlePatternInfo {
    uint32_t Equation;
    uint32_t BlockWidth;
    uint32_t BlockHeight;
    uint32_t BlockSlices;
};
static_assert(sizeof(XgSwizzlePatternInfo) == 16, "swizzle pattern info is 16 bytes");

// Vtable of the texture computer: 14 entries in the console's order. It is
// reference counted but is not an IUnknown: there is no QueryInterface, so the
// layout query is slot 2 and AddRef/Release are slots 0 and 1.
struct IXGTexture2DComputerVtbl {
    uint32_t (BLACKWALL_XG_CALL* AddRef)(void* self);
    uint32_t (BLACKWALL_XG_CALL* Release)(void* self);
    int32_t (BLACKWALL_XG_CALL* GetResourceLayout)(void* self, XG_RESOURCE_LAYOUT* layout);
    uint64_t (BLACKWALL_XG_CALL* GetResourceSizeBytes)(void* self);
    uint64_t (BLACKWALL_XG_CALL* GetResourceBaseAlignmentBytes)(void* self);
    uint64_t (BLACKWALL_XG_CALL* GetMipLevelOffsetBytes)(void* self, uint32_t plane, uint32_t miplevel);
    uint64_t (BLACKWALL_XG_CALL* GetTexelElementOffsetBytes)(
        void* self, uint32_t plane, uint32_t miplevel, uint64_t x, uint32_t y, uint32_t zOrSlice,
        uint32_t sample, uint32_t* bit);
    int32_t (BLACKWALL_XG_CALL* GetTexelCoordinate)(
        void* self, uint64_t offsetBytes, uint32_t* plane, uint32_t* miplevel, uint64_t* x,
        uint32_t* y, uint32_t* slice, uint32_t* sample);
    int32_t (BLACKWALL_XG_CALL* CopyIntoSubresource)(
        void* self, void* dst, uint32_t plane, uint32_t subresource, const void* src,
        uint32_t srcRowPitch, uint32_t srcDepthPitch);
    int32_t (BLACKWALL_XG_CALL* CopyFromSubresource)(
        void* self, void* dst, uint32_t plane, uint32_t subresource, uint32_t sample,
        const void* src, uint32_t dstRowPitch, uint32_t dstDepthPitch);
    int32_t (BLACKWALL_XG_CALL* GetResourceTiling)(
        void* self, uint32_t* totalTiles, XgPackedMipInfo* packedMips, XgTileShape* tileShape,
        uint32_t* subresourceCount, uint32_t firstSubresource, XgSubresourceTiling* tilings);
    int32_t (BLACKWALL_XG_CALL* GetTextureViewDescriptor)(
        void* self, uint32_t plane, uint32_t* outWords);
    uint8_t (BLACKWALL_XG_CALL* IsSparse)(void* self);
    int32_t (BLACKWALL_XG_CALL* GetSwizzlePatternInfo)(
        void* self, uint32_t plane, XgSwizzlePatternInfo* info);
};

struct XGTexture2DComputerImpl {
    const IXGTexture2DComputerVtbl* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
    XG_TEXTURE2D_DESC desc{};
    XG_RESOURCE_LAYOUT layout{};
};

// Byte offset of element (x, y) of `mip` in `slice` (array layer or depth
// slice) of the single plane, or false outside the plane. `sample` must be 0:
// the layout calculator models single-sample planes.
bool ElementOffset(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t slice, uint64_t x,
                   uint32_t y, uint32_t sample, uint64_t* out) {
    if (!out || layout.Planes != 1 || layout.MipLevels == 0 || layout.MipLevels > kMaxMips ||
        mip >= layout.MipLevels) {
        return false;
    }
    const XG_PLANE_LAYOUT& plane = layout.Plane[0];
    const XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[mip];
    if (sample != 0) return false;
    if (x >= ml.WidthElements || y >= ml.HeightElements) return false;
    if (slice >= std::max<uint32_t>(1, ml.DepthOrArraySize)) return false;
    if (blackwall::gpu::xg::IsAddressable(layout)) {
        return blackwall::gpu::xg::TexelElementOffset(layout, mip, slice, static_cast<uint32_t>(x),
                                                      y, out);
    }
    // Modes without texel addressing: rows inside the mip, slices one mip
    // chain apart (a volume's depth slices are its mip's own 2D slices).
    const uint64_t slice_stride =
        layout.Dimension == 4 ? ml.Slice2DSizeBytes : plane.Reserved10;
    *out = ml.OffsetBytes + static_cast<uint64_t>(slice) * slice_stride +
           static_cast<uint64_t>(y) * ml.PitchBytes + x * plane.BytesPerElement;
    return true;
}

uint32_t BLACKWALL_XG_CALL XgAddRef(void* self) {
    return static_cast<XGTexture2DComputerImpl*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint32_t BLACKWALL_XG_CALL XgRelease(void* self) {
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    const uint32_t remaining = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
        delete obj;
    }
    return remaining;
}

int32_t BLACKWALL_XG_CALL XgGetResourceLayout(void* self, XG_RESOURCE_LAYOUT* layout) {
    static std::atomic<uint32_t> layout_calls{0};
    if (!self || !layout) return kInvalidArg;
    *layout = static_cast<XGTexture2DComputerImpl*>(self)->layout;
    const uint32_t c = layout_calls.fetch_add(1, std::memory_order_relaxed);
    if (c < 8) {
        std::cerr << "[Blackwall][xg_xs] LAYOUT #" << (c + 1) << " dim=" << layout->Dimension
                  << " planes=" << layout->Planes << " mips=" << layout->MipLevels << " size=0x"
                  << std::hex << layout->SizeBytes << " align=0x" << layout->BaseAlignmentBytes
                  << " swz=" << std::dec << (layout->Planes >= 1 ? layout->Plane[0].MipLayout[0].SwizzleMode : 0u)
                  << " tail=" << (layout->Planes >= 1 ? layout->Plane[0].Reserved2C : 0u) << "\n";
    }
    return kHrOk;
}

uint64_t BLACKWALL_XG_CALL XgGetResourceSizeBytes(void* self) {
    return self ? static_cast<XGTexture2DComputerImpl*>(self)->layout.SizeBytes : 0;
}

uint64_t BLACKWALL_XG_CALL XgGetResourceBaseAlignmentBytes(void* self) {
    return self ? static_cast<XGTexture2DComputerImpl*>(self)->layout.BaseAlignmentBytes : 65536;
}

uint64_t BLACKWALL_XG_CALL XgGetMipLevelOffsetBytes(void* self, uint32_t plane, uint32_t miplevel) {
    static std::atomic<uint32_t> mip_calls{0};
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    if (!obj || obj->layout.Planes != 1 || plane != 0 || miplevel >= obj->layout.MipLevels ||
        miplevel >= kMaxMips) {
        const uint32_t c = mip_calls.fetch_add(1, std::memory_order_relaxed);
        if (c < 8) {
            std::cerr << "[Blackwall][xg_xs] MIPOFF #" << (c + 1) << " plane=" << plane
                      << " mip=" << miplevel << " -> UINT64_MAX\n";
        }
        return UINT64_MAX;
    }
    const uint64_t ret = obj->layout.Plane[0].MipLayout[miplevel].OffsetBytes;
    const uint32_t c = mip_calls.fetch_add(1, std::memory_order_relaxed);
    if (c < 8) {
        std::cerr << "[Blackwall][xg_xs] MIPOFF #" << (c + 1) << " mip=" << miplevel
                  << " -> 0x" << std::hex << ret << std::dec << "\n";
    }
    return ret;
}

uint64_t BLACKWALL_XG_CALL XgGetTexelElementOffsetBytes(
    void* self, uint32_t plane, uint32_t miplevel, uint64_t x, uint32_t y, uint32_t zOrSlice,
    uint32_t sample, uint32_t* bit) {
    static std::atomic<uint32_t> elem_calls{0};
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    uint64_t ret = UINT64_MAX;
    if (obj && plane == 0) {
        uint64_t offset = 0;
        if (ElementOffset(obj->layout, miplevel, zOrSlice, x, y, sample, &offset)) {
            if (bit) *bit = 0;
            ret = offset;
        }
    }
    const uint32_t c = elem_calls.fetch_add(1, std::memory_order_relaxed);
    if (c < 8) {
        std::cerr << "[Blackwall][xg_xs] ELEMOFF #" << (c + 1) << " mip=" << miplevel
                  << " x=" << x << " y=" << y << " slice=" << zOrSlice << " sample=" << sample
                  << " bit=" << (bit ? 1 : 0) << " -> 0x" << std::hex << ret << std::dec << "\n";
    }
    return ret;
}

int32_t BLACKWALL_XG_CALL XgGetTexelCoordinate(
    void* self, uint64_t offsetBytes, uint32_t* planeOut, uint32_t* mipOut, uint64_t* xOut,
    uint32_t* yOut, uint32_t* sliceOut, uint32_t* sampleOut) {
    static std::atomic<uint32_t> coord_calls{0};
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    const uint32_t ccoord = coord_calls.fetch_add(1, std::memory_order_relaxed);
    if (ccoord < 8) {
        std::cerr << "[Blackwall][xg_xs] TEXCOORD #" << (ccoord + 1) << " offset=0x" << std::hex
                  << offsetBytes << std::dec << " swz="
                  << (obj && obj->layout.Planes == 1 ? obj->layout.Plane[0].MipLayout[0].SwizzleMode : 0xFFFFFFFFu)
                  << "\n";
    }
    if (!obj) return kInvalidArg;
    const XG_RESOURCE_LAYOUT& layout = obj->layout;
    if (layout.Planes != 1 || layout.MipLevels == 0 || layout.MipLevels > kMaxMips) {
        return kInvalidArg;
    }
    const XG_PLANE_LAYOUT& plane = layout.Plane[0];
    // Only a linear plane can name the element holding an arbitrary byte.
    if (plane.MipLayout[0].SwizzleMode != XG_SWIZZLE_MODE_LINEAR) return kInvalidArg;
    const uint32_t bpe = std::max<uint32_t>(1, plane.BytesPerElement);
    const uint32_t mips = layout.MipLevels;
    if (layout.Dimension == 4) {
        for (uint32_t m = 0; m < mips; ++m) {
            const XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[m];
            if (offsetBytes < ml.OffsetBytes || offsetBytes >= ml.OffsetBytes + ml.SizeBytes) continue;
            if (ml.Slice2DSizeBytes == 0 || ml.PitchBytes == 0) return kInvalidArg;
            const uint64_t local = offsetBytes - ml.OffsetBytes;
            const uint32_t z = static_cast<uint32_t>(local / ml.Slice2DSizeBytes);
            const uint64_t inSlice = local % ml.Slice2DSizeBytes;
            const uint32_t y = static_cast<uint32_t>(inSlice / ml.PitchBytes);
            const uint64_t x = (inSlice % ml.PitchBytes) / bpe;
            if (z >= ml.DepthOrArraySize || x >= ml.WidthElements || y >= ml.HeightElements) {
                return kInvalidArg;
            }
            if (planeOut) *planeOut = 0;
            if (mipOut) *mipOut = m;
            if (xOut) *xOut = x;
            if (yOut) *yOut = y;
            if (sliceOut) *sliceOut = z;
            if (sampleOut) *sampleOut = 0;
            return kHrOk;
        }
        return kInvalidArg;
    }
    const uint64_t sliceBytes = plane.Reserved10;
    if (sliceBytes == 0) return kInvalidArg;
    const uint64_t slice64 = offsetBytes / sliceBytes;
    const uint64_t local = offsetBytes % sliceBytes;
    const uint32_t arraySize = std::max<uint32_t>(1, plane.MipLayout[0].DepthOrArraySize);
    if (slice64 >= arraySize) return kInvalidArg;
    const uint32_t slice = static_cast<uint32_t>(slice64);
    for (uint32_t m = 0; m < mips; ++m) {
        const XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[m];
        if (local < ml.OffsetBytes || local >= ml.OffsetBytes + ml.SizeBytes) continue;
        if (ml.PitchBytes == 0) return kInvalidArg;
        const uint64_t inMip = local - ml.OffsetBytes;
        const uint32_t y = static_cast<uint32_t>(inMip / ml.PitchBytes);
        const uint64_t x = (inMip % ml.PitchBytes) / bpe;
        if (x >= ml.WidthElements || y >= ml.HeightElements) return kInvalidArg;
        if (planeOut) *planeOut = 0;
        if (mipOut) *mipOut = m;
        if (xOut) *xOut = x;
        if (yOut) *yOut = y;
        if (sliceOut) *sliceOut = slice;
        if (sampleOut) *sampleOut = 0;
        return kHrOk;
    }
    return kInvalidArg;
}

// Linear client data <-> one texture subresource, in either direction. The
// upload path reads `linear` and writes `texture`; the download path does the
// opposite.
int32_t CopyTransfer(XGTexture2DComputerImpl* obj, void* texture, void* linear, uint32_t plane,
                     uint32_t subresource, uint32_t rowPitch, uint32_t slicePitch,
                     uint32_t sample, bool upload) {
    if (!obj || !texture || !linear) return kInvalidArg;
    const XG_RESOURCE_LAYOUT& layout = obj->layout;
    if (layout.Planes != 1 || plane != 0) return kInvalidArg;
    if (layout.MipLevels == 0 || layout.MipLevels > kMaxMips) return kInvalidArg;
    const XG_PLANE_LAYOUT& pl = layout.Plane[0];
    const uint32_t mips = layout.MipLevels;
    const uint32_t mip = subresource % mips;
    const uint32_t layer = subresource / mips;
    if (layout.Dimension == 4) {
        if (layer != 0) return kInvalidArg;
    } else if (layer >= std::max<uint32_t>(1, pl.MipLayout[0].DepthOrArraySize)) {
        return kInvalidArg;
    }
    const XG_MIPLEVEL_LAYOUT& ml = pl.MipLayout[mip];
    // The layout calculator models one sample; a multi-sample plane addresses
    // its samples through an arrangement this transfer does not model.
    if (sample != 0) return kInvalidArg;
    const uint32_t bpe = std::max<uint32_t>(1, pl.BytesPerElement);
    const uint32_t width = ml.WidthElements;
    const uint32_t height = ml.HeightElements;
    const uint32_t depth =
        layout.Dimension == 4 ? std::max<uint32_t>(1, ml.DepthOrArraySize) : 1;
    const uint64_t rowBytes = static_cast<uint64_t>(width) * bpe;
    if (height > 1 && static_cast<uint64_t>(rowPitch) < rowBytes) return kInvalidArg;
    if (depth > 1 &&
        static_cast<uint64_t>(slicePitch) <
            static_cast<uint64_t>(height - 1) * rowPitch + rowBytes) {
        return kInvalidArg;
    }
    uint8_t* tex = static_cast<uint8_t*>(texture);
    uint8_t* lin = static_cast<uint8_t*>(linear);
    if (pl.MipLayout[0].SwizzleMode == XG_SWIZZLE_MODE_LINEAR) {
        for (uint32_t z = 0; z < depth; ++z) {
            const uint64_t baseOffset =
                layout.Dimension == 4
                    ? ml.OffsetBytes + static_cast<uint64_t>(z) * ml.Slice2DSizeBytes
                    : ml.OffsetBytes + static_cast<uint64_t>(layer) * pl.Reserved10;
            for (uint32_t y = 0; y < height; ++y) {
                const uint64_t texOffset = baseOffset + static_cast<uint64_t>(y) * ml.PitchBytes;
                if (texOffset + rowBytes > layout.SizeBytes) return kInvalidArg;
                const uint64_t linOffset =
                    static_cast<uint64_t>(z) * slicePitch + static_cast<uint64_t>(y) * rowPitch;
                if (upload) {
                    std::memcpy(tex + texOffset, lin + linOffset, static_cast<size_t>(rowBytes));
                } else {
                    std::memcpy(lin + linOffset, tex + texOffset, static_cast<size_t>(rowBytes));
                }
            }
        }
        return kHrOk;
    }
    for (uint32_t z = 0; z < depth; ++z) {
        const uint32_t slice = layout.Dimension == 4 ? z : layer;
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                uint64_t texOffset = 0;
                if (!ElementOffset(layout, mip, slice, x, y, 0, &texOffset)) return kInvalidArg;
                if (texOffset + bpe > layout.SizeBytes) return kInvalidArg;
                const uint64_t linOffset = static_cast<uint64_t>(z) * slicePitch +
                                           static_cast<uint64_t>(y) * rowPitch +
                                           static_cast<uint64_t>(x) * bpe;
                if (upload) {
                    std::memcpy(tex + texOffset, lin + linOffset, bpe);
                } else {
                    std::memcpy(lin + linOffset, tex + texOffset, bpe);
                }
            }
        }
    }
    return kHrOk;
}

int32_t BLACKWALL_XG_CALL XgCopyIntoSubresource(
    void* self, void* dst, uint32_t plane, uint32_t subresource, const void* src,
    uint32_t srcRowPitch, uint32_t srcDepthPitch) {
    static std::atomic<uint32_t> into_calls{0};
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    int32_t hr = kInvalidArg;
    if (obj && dst && src) {
        hr = CopyTransfer(obj, dst, const_cast<void*>(src), plane, subresource, srcRowPitch,
                          srcDepthPitch, 0, true);
    }
    const uint32_t c = into_calls.fetch_add(1, std::memory_order_relaxed);
    if (c < 8) {
        std::cerr << "[Blackwall][xg_xs] COPYIN #" << (c + 1) << " dst=" << dst << " src=" << src
                  << " plane=" << plane << " subres=" << subresource << " rowPitch=" << srcRowPitch
                  << " slicePitch=" << srcDepthPitch << " -> 0x" << std::hex << static_cast<uint32_t>(hr)
                  << std::dec << "\n";
    }
    return hr;
}

int32_t BLACKWALL_XG_CALL XgCopyFromSubresource(
    void* self, void* dst, uint32_t plane, uint32_t subresource, uint32_t sample, const void* src,
    uint32_t dstRowPitch, uint32_t dstDepthPitch) {
    static std::atomic<uint32_t> from_calls{0};
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    int32_t hr = kInvalidArg;
    if (obj && dst && src) {
        hr = CopyTransfer(obj, const_cast<void*>(src), dst, plane, subresource, dstRowPitch,
                          dstDepthPitch, sample, false);
    }
    const uint32_t c = from_calls.fetch_add(1, std::memory_order_relaxed);
    if (c < 8) {
        std::cerr << "[Blackwall][xg_xs] COPYOUT #" << (c + 1) << " subres=" << subresource
                  << " sample=" << sample << " dst=" << dst << " src=" << src
                  << " rowPitch=" << dstRowPitch << " slicePitch=" << dstDepthPitch << " -> 0x"
                  << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    return hr;
}

// D3D12 tiled-resource query over the layout. Only the 64 KiB swizzle families
// have tiles the query describes; every other mode answers E_FAIL.
int32_t BLACKWALL_XG_CALL XgGetResourceTiling(
    void* self, uint32_t* totalTiles, XgPackedMipInfo* packedMips, XgTileShape* tileShape,
    uint32_t* subresourceCount, uint32_t firstSubresource, XgSubresourceTiling* tilings) {
    static std::atomic<uint32_t> tiling_calls{0};
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    if (!obj) return kFail;
    const XG_RESOURCE_LAYOUT& tlayout = obj->layout;
    const uint32_t tswz = tlayout.Planes == 1 ? tlayout.Plane[0].MipLayout[0].SwizzleMode : 0;
    const uint32_t tcall = tiling_calls.fetch_add(1, std::memory_order_relaxed);
    if (tcall < 8) {
        std::cerr << "[Blackwall][xg_xs] TILING #" << (tcall + 1) << " swz=" << tswz
                  << " bpe=" << (tlayout.Planes == 1 ? tlayout.Plane[0].BytesPerElement : 0)
                  << " mips=" << tlayout.MipLevels << " first=" << firstSubresource
                  << " count=" << (subresourceCount ? subresourceCount[0] : 0xFFFFFFFFu)
                  << " tilings=" << (tilings != nullptr) << "\n";
    }
    const XG_RESOURCE_LAYOUT& layout = obj->layout;
    if (layout.Planes != 1 || layout.MipLevels == 0 || layout.MipLevels > kMaxMips) return kFail;
    const XG_PLANE_LAYOUT& plane = layout.Plane[0];
    const XG_MIPLEVEL_LAYOUT& m0 = plane.MipLayout[0];
    const uint32_t swizzle = m0.SwizzleMode;
    if (swizzle != 10 && swizzle != 17 && swizzle != 18 && swizzle != 24 && swizzle != 27) {
        return kFail;
    }
    const uint32_t bpe = plane.BytesPerElement;
    uint32_t tileW = 0, tileH = 0;
    switch (bpe) {
        case 1: tileW = 256; tileH = 256; break;
        case 2: tileW = 256; tileH = 128; break;
        case 4: tileW = 128; tileH = 128; break;
        case 8: tileW = 128; tileH = 64; break;
        case 16: tileW = 64; tileH = 64; break;
        default: return kFail;
    }
    const uint32_t samples = std::max<uint32_t>(1, m0.SampleCount);
    if (swizzle == 27) {
        if (samples == 2) {
            tileW = 128;
            tileH = 64;
        } else if (samples == 4) {
            tileW = 64;
            tileH = 64;
        } else if (samples == 8) {
            tileW = 64;
            tileH = 32;
        }
    }
    const uint32_t mips = layout.MipLevels;
    uint32_t standard = plane.Reserved2C;
    if (standard > mips) standard = mips;
    const bool hasTail = standard < mips;
    const uint32_t arraySize = std::max<uint32_t>(1, m0.DepthOrArraySize);
    if (subresourceCount) {
        const uint64_t capacity = subresourceCount[0];
        const uint64_t limit = static_cast<uint64_t>(mips) * arraySize;
        uint64_t end = static_cast<uint64_t>(firstSubresource) + capacity;
        if (end > limit) end = limit;
        uint32_t written = 0;
        if (tilings) {
            for (uint64_t index = firstSubresource; index < end; ++index) {
                const uint32_t level = static_cast<uint32_t>(index % mips);
                if (level >= standard) continue;  // packed tail has no individual record
                const uint32_t slice = static_cast<uint32_t>(index / mips);
                const XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[level];
                const uint32_t cols = tileW ? ml.PaddedWidthElements / tileW : 0;
                const uint32_t rows = tileH ? ml.PaddedHeightElements / tileH : 0;
                const uint64_t startBytes =
                    static_cast<uint64_t>(slice) * plane.Reserved10 + ml.OffsetBytes;
                tilings[written].WidthInTiles = cols;
                tilings[written].HeightInTiles = static_cast<uint16_t>(rows);
                tilings[written].DepthInTiles = 1;
                tilings[written].StartTileIndexInOverallResource =
                    static_cast<uint32_t>(startBytes >> 16);
                ++written;
            }
        }
        *subresourceCount = written;
    }
    if (packedMips) {
        packedMips->NumStandardMips = static_cast<uint8_t>(standard);
        packedMips->NumPackedMips = static_cast<uint8_t>(mips - standard);
        packedMips->Reserved = 0;
        packedMips->NumTilesForPackedMips = hasTail ? 1u : 0u;
        packedMips->StartTileIndexInOverallResource =
            hasTail ? static_cast<uint32_t>(plane.MipLayout[standard].OffsetBytes >> 16) : 0u;
    }
    if (tileShape) {
        uint32_t block = 1;
        if (m0.PaddedWidthElements != 0 && m0.PitchPixels >= m0.PaddedWidthElements) {
            block = m0.PitchPixels / m0.PaddedWidthElements;
        }
        if (block == 0) block = 1;
        tileShape->WidthInTexels = tileW * block;
        tileShape->HeightInTexels = tileH * block;
        tileShape->DepthInTexels = 1;
    }
    if (totalTiles) *totalTiles = static_cast<uint32_t>(plane.SizeBytes >> 16);
    return kHrOk;
}

// Hardware image format and component selection for the DXGI formats the
// layout factory admits.
bool ColorView(uint32_t format, uint32_t* hwFormat, uint32_t* channels) {
    uint32_t hw = 0, ch = 0;
    switch (format) {
        case 1: case 3: hw = 75; ch = 0xfac; break;
        case 2: hw = 77; ch = 0xfac; break;
        case 4: hw = 76; ch = 0xfac; break;
        case 9: case 12: hw = 69; ch = 0xfac; break;
        case 10: hw = 71; ch = 0xfac; break;
        case 11: hw = 65; ch = 0xfac; break;
        case 13: hw = 66; ch = 0xfac; break;
        case 14: hw = 70; ch = 0xfac; break;
        case 15: case 17: hw = 62; ch = 0x22c; break;
        case 16: hw = 64; ch = 0x22c; break;
        case 18: hw = 63; ch = 0x22c; break;
        case 23: case 25: hw = 54; ch = 0xfac; break;
        case 24: hw = 50; ch = 0xfac; break;
        case 26: hw = 36; ch = 0x3ac; break;
        case 27: case 30: hw = 60; ch = 0xfac; break;
        case 28: hw = 56; ch = 0xfac; break;
        case 29: hw = 130; ch = 0xfac; break;
        case 31: hw = 57; ch = 0xfac; break;
        case 32: hw = 61; ch = 0xfac; break;
        case 33: case 36: hw = 27; ch = 0x22c; break;
        case 34: hw = 29; ch = 0x22c; break;
        case 35: hw = 23; ch = 0x22c; break;
        case 37: hw = 24; ch = 0x22c; break;
        case 38: hw = 28; ch = 0x22c; break;
        case 39: case 42: hw = 20; ch = 0x204; break;
        case 41: hw = 22; ch = 0x204; break;
        case 43: hw = 21; ch = 0x204; break;
        case 48: case 50: hw = 18; ch = 0x22c; break;
        case 49: hw = 14; ch = 0x22c; break;
        case 51: hw = 15; ch = 0x22c; break;
        case 52: hw = 19; ch = 0x22c; break;
        case 53: case 57: hw = 11; ch = 0x204; break;
        case 54: hw = 13; ch = 0x204; break;
        case 56: hw = 7; ch = 0x204; break;
        case 58: hw = 8; ch = 0x204; break;
        case 59: hw = 12; ch = 0x204; break;
        case 60: case 62: hw = 5; ch = 0x204; break;
        case 61: hw = 1; ch = 0x204; break;
        case 63: hw = 2; ch = 0x204; break;
        case 64: hw = 6; ch = 0x204; break;
        case 65: hw = 1; ch = 0x800; break;
        case 70: case 71: hw = 169; ch = 0xfac; break;
        case 72: hw = 170; ch = 0xfac; break;
        case 73: case 74: hw = 171; ch = 0xfac; break;
        case 75: hw = 172; ch = 0xfac; break;
        case 76: case 77: hw = 173; ch = 0xfac; break;
        case 78: hw = 174; ch = 0xfac; break;
        case 79: case 80: hw = 175; ch = 0x204; break;
        case 81: hw = 176; ch = 0x204; break;
        case 82: case 83: hw = 177; ch = 0x22c; break;
        case 84: hw = 178; ch = 0x22c; break;
        case 87: hw = 56; ch = 0xf2e; break;
        case 88: hw = 56; ch = 0x32e; break;
        case 90: hw = 60; ch = 0xf2e; break;
        case 91: hw = 130; ch = 0xf2e; break;
        case 92: hw = 60; ch = 0x32e; break;
        case 93: hw = 130; ch = 0x32e; break;
        case 94: case 95: hw = 179; ch = 0x3ac; break;
        case 96: hw = 180; ch = 0x3ac; break;
        case 97: case 98: hw = 181; ch = 0xfac; break;
        case 99: hw = 182; ch = 0xfac; break;
        default: return false;
    }
    if (hwFormat) *hwFormat = hw;
    if (channels) *channels = ch;
    return true;
}

// The eight-DWORD hardware image descriptor the console reports for a typed
// surface (title formats 1..99).
int32_t BLACKWALL_XG_CALL XgGetTextureViewDescriptor(void* self, uint32_t plane, uint32_t* out) {
    static std::atomic<uint32_t> view_calls{0};
    const uint32_t view_call = view_calls.fetch_add(1, std::memory_order_relaxed);
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    if (!obj || !out) return kInvalidArg;
    const XG_RESOURCE_LAYOUT& layout = obj->layout;
    if (layout.Planes != 1 || layout.MipLevels == 0 || layout.MipLevels > kMaxMips) {
        return kInvalidArg;
    }
    if (plane != 0) return kInvalidArg;
    if (layout.Dimension < 2 || layout.Dimension > 4) return kNotImpl;
    const XG_MIPLEVEL_LAYOUT& m0 = layout.Plane[0].MipLayout[0];
    const uint32_t format = obj->desc.Format;
    const uint32_t swizzle = m0.SwizzleMode;
    const uint32_t last = layout.MipLevels - 1;
    uint32_t width = m0.ReservedWidth ? m0.ReservedWidth : m0.WidthElements;
    uint32_t height = m0.ReservedHeight ? m0.ReservedHeight : m0.HeightElements;
    if (width == 0) width = 1;
    if (height == 0) height = 1;
    // A single-mip 64 KiB color target reports a typed render view (and the
    // stored-alpha variant for the BGRX formats that carry alpha).
    uint32_t viewFormat = format;
    if (last == 0 && swizzle == XG_SWIZZLE_MODE_64KB_R_X) {
        switch (format) {
            case 1: case 9: case 15: case 23: case 27: case 33: case 53: case 60:
                viewFormat = format + 1;
                break;
            case 39: viewFormat = 41; break;
            case 48: viewFormat = 49; break;
            case 88: case 92: case 90: viewFormat = 87; break;
            case 93: viewFormat = 91; break;
            default: break;
        }
    }
    uint32_t hwFormat = 0, channels = 0;
    if (!ColorView(viewFormat, &hwFormat, &channels)) return kNotImpl;
    const uint32_t samples = std::max<uint32_t>(1, m0.SampleCount);
    uint32_t kind = 0;
    if (layout.Dimension == 2) {
        kind = 12;
    } else if (layout.Dimension == 3) {
        kind = samples > 1 ? 15 : 13;
    } else {
        kind = 10;
    }
    const uint32_t sampleLevels = TrailingZeros(samples);
    const bool sampleWord = last == 0 && (swizzle == 24 || swizzle == 27) && samples > 1;
    const uint32_t arraySize = std::max<uint32_t>(1, m0.DepthOrArraySize);
    const uint32_t w = width - 1;
    const uint32_t h = height - 1;
    out[0] = 0;
    out[1] = ((w & 3u) << 30) | (hwFormat << 20);
    out[2] = 0x80000000u | (h << 14) | (w >> 2);
    out[3] = (kind << 28) | (swizzle << 20) | ((last | sampleLevels) << 16) | channels;
    out[4] = arraySize - 1;
    out[5] = sampleWord ? (0x80400000u | (sampleLevels << 4))
                        : (0x80400000u | (last << 4));
    out[6] = 0;
    out[7] = 0;
    if (view_call < 8) {
        std::cerr << "[Blackwall][xg_xs] VIEW #" << (view_call + 1) << " plane=" << plane
                  << " fmt=" << format << " viewFmt=" << viewFormat << " swz=" << swizzle
                  << " " << width << "x" << height << " last=" << last
                  << " words=" << std::hex << out[1] << "," << out[2] << "," << out[3] << ","
                  << out[4] << "," << out[5] << std::dec << "\n";
    }
    return kHrOk;
}

uint8_t BLACKWALL_XG_CALL XgIsSparse(void* self) {
    static std::atomic<uint32_t> sparse_calls{0};
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    if (!obj) return 0;
    const XG_RESOURCE_LAYOUT& layout = obj->layout;
    if (layout.Planes != 1 || layout.MipLevels == 0) return 0;
    const uint32_t swizzle = layout.Plane[0].MipLayout[0].SwizzleMode;
    const uint8_t sparse = (swizzle >= 16 && swizzle <= 19) ? 1 : 0;
    const uint32_t call = sparse_calls.fetch_add(1, std::memory_order_relaxed);
    if (call < 4) {
        std::cerr << "[Blackwall][xg_xs] SPARSE #" << (call + 1) << " swz=" << swizzle
                  << " -> " << static_cast<int>(sparse) << "\n";
    }
    return sparse;
}

// Tile shape of one flat swizzle pattern, in elements: width, height.
bool FlatTileShape(uint32_t elementBytes, uint32_t tileBytes, uint32_t* width, uint32_t* height) {
    uint32_t w = 0, h = 0;
    switch (tileBytes) {
        case 256:
            switch (elementBytes) {
                case 1: w = 16; h = 16; break;
                case 2: w = 16; h = 8; break;
                case 4: w = 8; h = 8; break;
                case 8: w = 8; h = 4; break;
                case 16: w = 4; h = 4; break;
                default: return false;
            }
            break;
        case 4096:
            switch (elementBytes) {
                case 1: w = 64; h = 64; break;
                case 2: w = 64; h = 32; break;
                case 4: w = 32; h = 32; break;
                case 8: w = 32; h = 16; break;
                case 16: w = 16; h = 16; break;
                default: return false;
            }
            break;
        case 65536:
            switch (elementBytes) {
                case 1: w = 256; h = 256; break;
                case 2: w = 256; h = 128; break;
                case 4: w = 128; h = 128; break;
                case 8: w = 128; h = 64; break;
                case 16: w = 64; h = 64; break;
                default: return false;
            }
            break;
        default: return false;
    }
    if (width) *width = w;
    if (height) *height = h;
    return true;
}

int32_t BLACKWALL_XG_CALL XgGetSwizzlePatternInfo(
    void* self, uint32_t plane, XgSwizzlePatternInfo* info) {
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    if (!obj || !info) return kInvalidArg;
    const XG_RESOURCE_LAYOUT& layout = obj->layout;
    if (layout.Planes != 1 || layout.MipLevels == 0 || layout.MipLevels > kMaxMips || plane != 0) {
        return kInvalidArg;
    }
    const XG_PLANE_LAYOUT& pl = layout.Plane[0];
    const uint32_t bytes = pl.BytesPerElement;
    if (bytes == 0) return kNotImpl;
    const uint32_t mode = pl.MipLayout[0].SwizzleMode;
    const uint32_t dim = layout.Dimension;
    if (mode == XG_SWIZZLE_MODE_LINEAR) {
        // Linear reported with the console's sentinel equation.
        info->Equation = 0xFFFFFFFFu;
        info->BlockWidth = 256 / bytes;
        info->BlockHeight = 1;
        info->BlockSlices = 1;
        return kHrOk;
    }
    if (dim == 2) return kNotImpl;  // 1D computers are linear only
    uint32_t base = 0, bw = 0, bh = 0, bs = 1;
    if (dim == 4) {
        if (mode != XG_SWIZZLE_MODE_4KB_S) return kNotImpl;
        switch (bytes) {
            case 1: bw = 16; bh = 16; bs = 16; break;
            case 2: bw = 8; bh = 16; bs = 16; break;
            case 4: bw = 8; bh = 16; bs = 8; break;
            case 8: bw = 8; bh = 8; bs = 8; break;
            case 16: bw = 4; bh = 8; bs = 8; break;
            default: return kNotImpl;
        }
        base = 0x50;
    } else {
        uint32_t tileBytes = 0;
        switch (mode) {
            case 1: tileBytes = 256; base = 0; break;
            case 2: tileBytes = 256; base = 5; break;
            case 5: tileBytes = 4096; base = 10; break;
            case 6: tileBytes = 4096; base = 15; break;
            case 9: tileBytes = 65536; base = 20; break;
            case 10: tileBytes = 65536; base = 25; break;
            case 17: tileBytes = 65536; base = 30; break;
            case 18: tileBytes = 65536; base = 35; break;
            case 27: tileBytes = 65536; base = 65; break;
            default: return kNotImpl;
        }
        if (!FlatTileShape(bytes, tileBytes, &bw, &bh)) return kNotImpl;
        bs = 1;
    }
    info->Equation = base + TrailingZeros(bytes);
    info->BlockWidth = bw;
    info->BlockHeight = bh;
    info->BlockSlices = bs;
    return kHrOk;
}

const IXGTexture2DComputerVtbl kVtbl = {
    &XgAddRef,
    &XgRelease,
    &XgGetResourceLayout,
    &XgGetResourceSizeBytes,
    &XgGetResourceBaseAlignmentBytes,
    &XgGetMipLevelOffsetBytes,
    &XgGetTexelElementOffsetBytes,
    &XgGetTexelCoordinate,
    &XgCopyIntoSubresource,
    &XgCopyFromSubresource,
    &XgGetResourceTiling,
    &XgGetTextureViewDescriptor,
    &XgIsSparse,
    &XgGetSwizzlePatternInfo,
};

// Wraps one computed layout in the computer object the title calls through.
// Every resource dimension answers the same vtable, because the vtable is a
// statement about a layout and not about how the layout was computed.
int32_t MakeComputer(const XG_RESOURCE_LAYOUT& layout, const XG_TEXTURE2D_DESC* desc2d,
                     uint32_t format, void** computer) {
    if (!computer) return kInvalidArg;
    static std::atomic<uint32_t> computer_calls{0};
    auto* obj = new XGTexture2DComputerImpl();
    obj->lpVtbl = &kVtbl;
    if (desc2d) {
        obj->desc = *desc2d;
    } else {
        // A 1D texture, a volume or a buffer has no 2D description to keep; the
        // layout is what the vtable answers from.
        obj->desc.Width = layout.Plane[0].MipLayout[0].WidthElements;
        obj->desc.Height = layout.Plane[0].MipLayout[0].HeightElements;
        obj->desc.MipLevels = layout.MipLevels;
        obj->desc.Format = format;
        obj->desc.SwizzleMode = layout.Plane[0].MipLayout[0].SwizzleMode;
    }
    obj->layout = layout;
    *computer = obj;
    const uint32_t n = computer_calls.fetch_add(1, std::memory_order_relaxed);
    if (n < 32) {
        const XG_MIPLEVEL_LAYOUT& m0 = layout.Plane[0].MipLayout[0];
        std::cerr << "[Blackwall][xg_xs] COMPUTER #" << (n + 1) << " dim=" << layout.Dimension
                  << " " << m0.ReservedWidth << "x" << m0.ReservedHeight
                  << " mips=" << layout.MipLevels << " arr=" << m0.DepthOrArraySize
                  << " fmt=" << obj->desc.Format << " swz=" << m0.SwizzleMode << " size=0x"
                  << std::hex << layout.SizeBytes << " align=0x" << layout.BaseAlignmentBytes
                  << std::dec << " tail=" << layout.Plane[0].Reserved2C << "\n";
    }
    return kHrOk;
}

}  // namespace

extern "C" {

uint32_t BLACKWALL_XG_CALL XGComputeOptimalSwizzleMode(
    uint32_t resourceDimension,
    uint32_t format,
    uint32_t width,
    uint32_t height,
    uint32_t depthOrArraySize,
    uint32_t sampleCount,
    uint32_t bindFlags,
    uint32_t reserved) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xg_xs] XGComputeOptimalSwizzleMode(dim=" << resourceDimension
                  << ", fmt=" << format << ", " << width << "x" << height
                  << "x" << depthOrArraySize << ", samples=" << sampleCount
                  << ", bind=0x" << std::hex << bindFlags << std::dec << ")\n";
    }
    (void)reserved;  // 0 at every call seen
    // Matches what the console library answers for these bind flags. The dot
    // bind flags put depth stencil at 0x40 and render target at 0x20.
    return blackwall::gpu::xg::SuggestSwizzleMode(resourceDimension, format, width, height,
                                                  depthOrArraySize, sampleCount,
                                                  (bindFlags & 0x40u) != 0,
                                                  (bindFlags & 0x20u) != 0);
}

int32_t BLACKWALL_XG_CALL XGCreateTexture2DComputer(
    const XG_TEXTURE2D_DESC* desc,
    void** computer) {
    if (!desc || !computer) {
        return kInvalidArg;
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xg_xs] XGCreateTexture2DComputer(" << desc->Width << "x"
                  << desc->Height << ", mips=" << desc->MipLevels << ", fmt=" << desc->Format
                  << ", array=" << desc->ArraySize << ", swizzle=" << desc->SwizzleMode << ")\n";
    }
    XG_RESOURCE_LAYOUT layout{};
    ComputeLayout(*desc, layout);
    return MakeComputer(layout, desc, desc->Format, computer);
}

int32_t BLACKWALL_XG_CALL XGGetTexture2DLayout(
    const XG_TEXTURE2D_DESC* desc,
    XG_RESOURCE_LAYOUT* layout) {
    if (!desc || !layout) return kInvalidArg;
    ComputeLayout(*desc, *layout);
    return kHrOk;
}

int32_t BLACKWALL_XG_CALL XGSuggestSwizzleMode(
    const XG_RESOURCE_DESC* desc,
    uint32_t flags,
    uint32_t* out_swizzle_mode) {
    if (!desc || !out_swizzle_mode) {
        return kInvalidArg;
    }
    (void)flags;
    // D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL = 0x2, ALLOW_RENDER_TARGET = 0x1
    *out_swizzle_mode = blackwall::gpu::xg::SuggestSwizzleMode(
        desc->Dimension, desc->Format,
        desc->Width > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(desc->Width),
        desc->Height, desc->DepthOrArraySize, desc->SampleDesc.Count,
        (desc->Flags & 0x2u) != 0, (desc->Flags & 0x1u) != 0);
    return kHrOk;
}

int32_t BLACKWALL_XG_CALL XGCreateTextureComputer(
    const XG_RESOURCE_DESC* desc,
    void** computer) {
    if (!desc || !computer) {
        return kInvalidArg;
    }
    // A description that names a buffer or a volume is carried to that
    // dimension's computer; anything else is the 2D one a title uses most.
    if (desc->Dimension == 1) {  // D3D12_RESOURCE_DIMENSION_BUFFER
        XG_BUFFER_DESC bd{};
        bd.Width = desc->Width;
        return XGCreateBufferComputer(&bd, computer);
    }
    if (desc->Dimension == 4) {  // D3D12_RESOURCE_DIMENSION_TEXTURE3D
        XG_TEXTURE3D_DESC d3{};
        d3.Width = static_cast<uint32_t>(desc->Width);
        d3.Height = desc->Height ? desc->Height : 1u;
        d3.Depth = desc->DepthOrArraySize ? desc->DepthOrArraySize : 1u;
        d3.MipLevels = desc->MipLevels ? desc->MipLevels : 1u;
        d3.Format = desc->Format;
        d3.SampleDesc = desc->SampleDesc.Count ? desc->SampleDesc : XG_SAMPLE_DESC{1u, 0u};
        XGSuggestSwizzleMode(desc, 0, &d3.SwizzleMode);
        return XGCreateTexture3DComputer(&d3, computer);
    }
    XG_TEXTURE2D_DESC d2{};
    d2.Width = static_cast<uint32_t>(desc->Width);
    d2.Height = desc->Height ? desc->Height : 1u;
    d2.MipLevels = desc->MipLevels ? desc->MipLevels : 1u;
    d2.ArraySize = desc->DepthOrArraySize ? desc->DepthOrArraySize : 1u;
    d2.Format = desc->Format;
    d2.SampleDesc = desc->SampleDesc.Count ? desc->SampleDesc : XG_SAMPLE_DESC{1u, 0u};
    XGSuggestSwizzleMode(desc, 0, &d2.SwizzleMode);
    return XGCreateTexture2DComputer(&d2, computer);
}

int32_t BLACKWALL_XG_CALL XGGetTexture1DLayout(
    const XG_TEXTURE1D_DESC* desc,
    XG_RESOURCE_LAYOUT* layout) {
    if (!desc || !layout) return kInvalidArg;
    blackwall::gpu::xg::ComputeTexture1DLayout(*desc, layout);
    return kHrOk;
}

int32_t BLACKWALL_XG_CALL XGCreateTexture1DComputer(
    const XG_TEXTURE1D_DESC* desc,
    void** computer) {
    if (!desc || !computer) return kInvalidArg;
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xg_xs] XGCreateTexture1DComputer(" << desc->Width
                  << ", mips=" << desc->MipLevels << ", fmt=" << desc->Format
                  << ", array=" << desc->ArraySize << ")\n";
    }
    XG_RESOURCE_LAYOUT layout{};
    blackwall::gpu::xg::ComputeTexture1DLayout(*desc, &layout);
    return MakeComputer(layout, nullptr, desc->Format, computer);
}

int32_t BLACKWALL_XG_CALL XGGetTexture3DLayout(
    const XG_TEXTURE3D_DESC* desc,
    XG_RESOURCE_LAYOUT* layout) {
    if (!desc || !layout) return kInvalidArg;
    blackwall::gpu::xg::ComputeTexture3DLayout(*desc, layout);
    return kHrOk;
}

int32_t BLACKWALL_XG_CALL XGCreateTexture3DComputer(
    const XG_TEXTURE3D_DESC* desc,
    void** computer) {
    if (!desc || !computer) return kInvalidArg;
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xg_xs] XGCreateTexture3DComputer(" << desc->Width << "x"
                  << desc->Height << "x" << desc->Depth << ", mips=" << desc->MipLevels
                  << ", fmt=" << desc->Format << ")\n";
    }
    XG_RESOURCE_LAYOUT layout{};
    blackwall::gpu::xg::ComputeTexture3DLayout(*desc, &layout);
    return MakeComputer(layout, nullptr, desc->Format, computer);
}

int32_t BLACKWALL_XG_CALL XGGetBufferLayout(
    const XG_BUFFER_DESC* desc,
    XG_RESOURCE_LAYOUT* layout) {
    if (!desc || !layout) return kInvalidArg;
    blackwall::gpu::xg::ComputeBufferLayout(*desc, layout);
    return kHrOk;
}

int32_t BLACKWALL_XG_CALL XGCreateBufferComputer(
    const XG_BUFFER_DESC* desc,
    void** computer) {
    if (!desc || !computer) return kInvalidArg;
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xg_xs] XGCreateBufferComputer(" << desc->Width
                  << " bytes, stride=" << desc->StructureByteStride << ")\n";
    }
    XG_RESOURCE_LAYOUT layout{};
    blackwall::gpu::xg::ComputeBufferLayout(*desc, &layout);
    return MakeComputer(layout, nullptr, 0, computer);
}

}  // extern "C"
