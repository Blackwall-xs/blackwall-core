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

bool TraceEnabled() {
    const char* v = std::getenv("BLACKWALL_TRACE");
    return v && v[0] != '\0' && v[0] != '0';
}

uint64_t AlignUp(uint64_t value, uint64_t align) {
    if (align <= 1) return value;
    return (value + align - 1) & ~(align - 1);
}

void ComputeLayout(const XG_TEXTURE2D_DESC& desc, XG_RESOURCE_LAYOUT& out) {
    blackwall::gpu::xg::ComputeTexture2DLayout(desc, &out);
}

// Vtable of the texture computer. It is reference counted but is not an
// IUnknown: there is no QueryInterface, so the layout query is slot 2. The
// title calls slot 2 with a layout out-pointer right after creating the object.
struct IXGTexture2DComputerVtbl {
    uint32_t (BLACKWALL_XG_CALL* AddRef)(void* self);
    uint32_t (BLACKWALL_XG_CALL* Release)(void* self);
    int32_t (BLACKWALL_XG_CALL* GetResourceLayout)(void* self, XG_RESOURCE_LAYOUT* layout);
    uint64_t (BLACKWALL_XG_CALL* GetResourceSizeBytes)(void* self);
    uint64_t (BLACKWALL_XG_CALL* GetResourceBaseAlignmentBytes)(void* self);
    uint64_t (BLACKWALL_XG_CALL* GetMipLevelOffsetBytes)(void* self, uint32_t plane, uint32_t miplevel);
    uint64_t (BLACKWALL_XG_CALL* GetTexelElementOffsetBytes)(
        void* self, uint32_t plane, uint32_t miplevel, uint64_t x, uint32_t y, uint32_t zOrSlice, uint32_t sample);
    int32_t (BLACKWALL_XG_CALL* CopyIntoSubresource)(
        void* self, void* dst, uint32_t plane, uint32_t subresource, const void* src, uint32_t srcRowPitch, uint32_t srcDepthPitch);
    int32_t (BLACKWALL_XG_CALL* CopyFromSubresource)(
        void* self, void* dst, uint32_t dstRowPitch, uint32_t dstDepthPitch, const void* src, uint32_t plane, uint32_t subresource);
};

struct XGTexture2DComputerImpl {
    const IXGTexture2DComputerVtbl* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
    XG_TEXTURE2D_DESC desc{};
    XG_RESOURCE_LAYOUT layout{};
};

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
    if (!self || !layout) return static_cast<int32_t>(0x80070057u);
    *layout = static_cast<XGTexture2DComputerImpl*>(self)->layout;
    return 0;
}

uint64_t BLACKWALL_XG_CALL XgGetResourceSizeBytes(void* self) {
    return self ? static_cast<XGTexture2DComputerImpl*>(self)->layout.SizeBytes : 0;
}

uint64_t BLACKWALL_XG_CALL XgGetResourceBaseAlignmentBytes(void* self) {
    return self ? static_cast<XGTexture2DComputerImpl*>(self)->layout.BaseAlignmentBytes : 65536;
}

uint64_t BLACKWALL_XG_CALL XgGetMipLevelOffsetBytes(void* self, uint32_t plane, uint32_t miplevel) {
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    if (!obj || plane >= obj->layout.Planes || miplevel >= obj->layout.MipLevels) return 0;
    return obj->layout.Plane[plane].MipLayout[miplevel].OffsetBytes;
}

uint64_t BLACKWALL_XG_CALL XgGetTexelElementOffsetBytes(
    void* self, uint32_t plane, uint32_t miplevel, uint64_t x, uint32_t y, uint32_t zOrSlice, uint32_t /*sample*/) {
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    if (!obj || plane >= obj->layout.Planes || miplevel >= obj->layout.MipLevels) return 0;
    uint64_t offset = 0;
    if (blackwall::gpu::xg::TexelElementOffset(obj->layout, miplevel, zOrSlice, static_cast<uint32_t>(x), y, &offset)) {
        return offset;
    }
    // Modes without texel addressing: rows inside the mip, slices one mip chain apart.
    const auto& pl = obj->layout.Plane[plane];
    const auto& ml = pl.MipLayout[miplevel];
    return ml.OffsetBytes + static_cast<uint64_t>(zOrSlice) * pl.Reserved10 +
           static_cast<uint64_t>(y) * ml.PitchBytes + x * pl.BytesPerElement;
}

int32_t BLACKWALL_XG_CALL XgCopyIntoSubresource(
    void* self, void* dst, uint32_t plane, uint32_t subresource, const void* src, uint32_t srcRowPitch, uint32_t /*srcDepthPitch*/) {
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    if (!obj || !dst || !src || plane >= obj->layout.Planes) return static_cast<int32_t>(0x80070057u);
    if (blackwall::gpu::xg::IsAddressable(obj->layout)) {
        const uint32_t levels = std::max<uint32_t>(1, obj->layout.MipLevels);
        return blackwall::gpu::xg::CopyIntoSubresource(obj->layout, dst, subresource % levels, subresource / levels, src, srcRowPitch)
                   ? 0
                   : static_cast<int32_t>(0x80070057u);
    }
    const uint32_t mips = std::max<uint32_t>(1, obj->layout.MipLevels);
    const uint32_t mip = subresource % mips;
    const uint32_t slice = subresource / mips;
    const auto& ml = obj->layout.Plane[plane].MipLayout[mip];
    auto* dst_base = static_cast<uint8_t*>(dst) + ml.OffsetBytes +
                     static_cast<uint64_t>(slice) * obj->layout.Plane[plane].Reserved10;
    const auto* src_base = static_cast<const uint8_t*>(src);
    const uint32_t copy_bytes = std::min(srcRowPitch, ml.PitchBytes);
    for (uint32_t row = 0; row < ml.HeightElements; ++row) {
        std::memcpy(dst_base + static_cast<uint64_t>(row) * ml.PitchBytes,
                    src_base + static_cast<uint64_t>(row) * srcRowPitch,
                    copy_bytes);
    }
    return 0;
}

int32_t BLACKWALL_XG_CALL XgCopyFromSubresource(
    void* self, void* dst, uint32_t dstRowPitch, uint32_t /*dstDepthPitch*/, const void* src, uint32_t plane, uint32_t subresource) {
    auto* obj = static_cast<XGTexture2DComputerImpl*>(self);
    if (!obj || !dst || !src || plane >= obj->layout.Planes) return static_cast<int32_t>(0x80070057u);
    if (blackwall::gpu::xg::IsAddressable(obj->layout)) {
        const uint32_t levels = std::max<uint32_t>(1, obj->layout.MipLevels);
        return blackwall::gpu::xg::CopyFromSubresource(obj->layout, src, subresource % levels, subresource / levels, dst, dstRowPitch)
                   ? 0
                   : static_cast<int32_t>(0x80070057u);
    }
    const uint32_t mips = std::max<uint32_t>(1, obj->layout.MipLevels);
    const uint32_t mip = subresource % mips;
    const uint32_t slice = subresource / mips;
    const auto& ml = obj->layout.Plane[plane].MipLayout[mip];
    const auto* src_base = static_cast<const uint8_t*>(src) + ml.OffsetBytes +
                           static_cast<uint64_t>(slice) * obj->layout.Plane[plane].Reserved10;
    auto* dst_base = static_cast<uint8_t*>(dst);
    const uint32_t copy_bytes = std::min(dstRowPitch, ml.PitchBytes);
    for (uint32_t row = 0; row < ml.HeightElements; ++row) {
        std::memcpy(dst_base + static_cast<uint64_t>(row) * dstRowPitch,
                    src_base + static_cast<uint64_t>(row) * ml.PitchBytes,
                    copy_bytes);
    }
    return 0;
}

const IXGTexture2DComputerVtbl kVtbl = {
    &XgAddRef,
    &XgRelease,
    &XgGetResourceLayout,
    &XgGetResourceSizeBytes,
    &XgGetResourceBaseAlignmentBytes,
    &XgGetMipLevelOffsetBytes,
    &XgGetTexelElementOffsetBytes,
    &XgCopyIntoSubresource,
    &XgCopyFromSubresource,
};

// Wraps one computed layout in the computer object the title calls through.
// Every resource dimension answers the same vtable, because the vtable is a
// statement about a layout and not about how the layout was computed.
int32_t MakeComputer(const XG_RESOURCE_LAYOUT& layout, const XG_TEXTURE2D_DESC* desc2d,
                     void** computer) {
    if (!computer) return static_cast<int32_t>(0x80070057u);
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
        obj->desc.SwizzleMode = layout.Plane[0].MipLayout[0].SwizzleMode;
    }
    obj->layout = layout;
    *computer = obj;
    return 0;  // S_OK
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
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xg_xs] XGCreateTexture2DComputer(" << desc->Width << "x"
                  << desc->Height << ", mips=" << desc->MipLevels << ", fmt=" << desc->Format
                  << ", array=" << desc->ArraySize << ")\n";
    }
    XG_RESOURCE_LAYOUT layout{};
    ComputeLayout(*desc, layout);
    return MakeComputer(layout, desc, computer);
}

int32_t BLACKWALL_XG_CALL XGGetTexture2DLayout(
    const XG_TEXTURE2D_DESC* desc,
    XG_RESOURCE_LAYOUT* layout) {
    if (!desc || !layout) return static_cast<int32_t>(0x80070057u);
    ComputeLayout(*desc, *layout);
    return 0;
}

int32_t BLACKWALL_XG_CALL XGSuggestSwizzleMode(
    const XG_RESOURCE_DESC* desc,
    uint32_t flags,
    uint32_t* out_swizzle_mode) {
    if (!desc || !out_swizzle_mode) {
        return static_cast<int32_t>(0x80070057u);
    }
    (void)flags;
    // D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL = 0x2, ALLOW_RENDER_TARGET = 0x1
    *out_swizzle_mode = blackwall::gpu::xg::SuggestSwizzleMode(
        desc->Dimension, desc->Format,
        desc->Width > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(desc->Width),
        desc->Height, desc->DepthOrArraySize, desc->SampleDesc.Count,
        (desc->Flags & 0x2u) != 0, (desc->Flags & 0x1u) != 0);
    return 0;
}

int32_t BLACKWALL_XG_CALL XGCreateTextureComputer(
    const XG_RESOURCE_DESC* desc,
    void** computer) {
    if (!desc || !computer) {
        return static_cast<int32_t>(0x80070057u);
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
    if (!desc || !layout) return static_cast<int32_t>(0x80070057u);
    blackwall::gpu::xg::ComputeTexture1DLayout(*desc, layout);
    return 0;
}

int32_t BLACKWALL_XG_CALL XGCreateTexture1DComputer(
    const XG_TEXTURE1D_DESC* desc,
    void** computer) {
    if (!desc || !computer) return static_cast<int32_t>(0x80070057u);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xg_xs] XGCreateTexture1DComputer(" << desc->Width
                  << ", mips=" << desc->MipLevels << ", fmt=" << desc->Format
                  << ", array=" << desc->ArraySize << ")\n";
    }
    XG_RESOURCE_LAYOUT layout{};
    blackwall::gpu::xg::ComputeTexture1DLayout(*desc, &layout);
    return MakeComputer(layout, nullptr, computer);
}

int32_t BLACKWALL_XG_CALL XGGetTexture3DLayout(
    const XG_TEXTURE3D_DESC* desc,
    XG_RESOURCE_LAYOUT* layout) {
    if (!desc || !layout) return static_cast<int32_t>(0x80070057u);
    blackwall::gpu::xg::ComputeTexture3DLayout(*desc, layout);
    return 0;
}

int32_t BLACKWALL_XG_CALL XGCreateTexture3DComputer(
    const XG_TEXTURE3D_DESC* desc,
    void** computer) {
    if (!desc || !computer) return static_cast<int32_t>(0x80070057u);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xg_xs] XGCreateTexture3DComputer(" << desc->Width << "x"
                  << desc->Height << "x" << desc->Depth << ", mips=" << desc->MipLevels
                  << ", fmt=" << desc->Format << ")\n";
    }
    XG_RESOURCE_LAYOUT layout{};
    blackwall::gpu::xg::ComputeTexture3DLayout(*desc, &layout);
    return MakeComputer(layout, nullptr, computer);
}

int32_t BLACKWALL_XG_CALL XGGetBufferLayout(
    const XG_BUFFER_DESC* desc,
    XG_RESOURCE_LAYOUT* layout) {
    if (!desc || !layout) return static_cast<int32_t>(0x80070057u);
    blackwall::gpu::xg::ComputeBufferLayout(*desc, layout);
    return 0;
}

int32_t BLACKWALL_XG_CALL XGCreateBufferComputer(
    const XG_BUFFER_DESC* desc,
    void** computer) {
    if (!desc || !computer) return static_cast<int32_t>(0x80070057u);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xg_xs] XGCreateBufferComputer(" << desc->Width
                  << " bytes, stride=" << desc->StructureByteStride << ")\n";
    }
    XG_RESOURCE_LAYOUT layout{};
    blackwall::gpu::xg::ComputeBufferLayout(*desc, &layout);
    return MakeComputer(layout, nullptr, computer);
}

}  // extern "C"
