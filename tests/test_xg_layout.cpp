// Xbox texture memory layout: struct ABI, swizzled addressing and the xg_xs
// SPDX-License-Identifier: GPL-3.0-or-later
// texture computer. The 4 KB numbers are the console library's answers for the
// same inputs; the 64 KB numbers are derived from the RDNA2 block patterns the
// console's swizzle tables carry, which is what the addressing is written
// against (every texel of a block is checked for a distinct offset, so a pattern
// cannot quietly alias two of them).
#include "blackwall/gpu/xg_layout.h"
#include "blackwall/gpu/xg_xs_abi.h"
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace xg = blackwall::gpu::xg;

namespace {

XG_TEXTURE2D_DESC Desc(uint32_t w, uint32_t h, uint32_t mips, uint32_t format, uint32_t array = 1) {
    XG_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = mips;
    d.ArraySize = array;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.BindFlags = 0x8;
    d.SwizzleMode = XG_SWIZZLE_MODE_4KB_S;
    return d;
}

uint64_t Offset(const XG_RESOURCE_LAYOUT& l, uint32_t mip, uint32_t slice, uint32_t x, uint32_t y) {
    uint64_t off = ~0ull;
    SX_REQUIRE(xg::TexelElementOffset(l, mip, slice, x, y, &off));
    return off;
}

constexpr uint32_t kRgba8 = 28;
constexpr uint32_t kBc1 = 71;
constexpr uint32_t kBc3 = 77;
constexpr uint32_t kBc4 = 80;
constexpr uint32_t kBc5 = 83;
constexpr uint32_t kBc6 = 95;
constexpr uint32_t kBc7 = 98;
constexpr uint32_t kR8 = 61;

XG_TEXTURE2D_DESC DescMode(uint32_t w, uint32_t h, uint32_t mips, uint32_t format,
                           uint32_t swizzle_mode, uint32_t array = 1) {
    XG_TEXTURE2D_DESC d = Desc(w, h, mips, format, array);
    d.SwizzleMode = swizzle_mode;
    return d;
}

void TestSingleMip() {
    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();
    xg::ComputeTexture2DLayout(Desc(700, 284, 1, kRgba8), l.get());
    SX_REQUIRE(l->SizeBytes == 0xC6000);
    SX_REQUIRE(l->BaseAlignmentBytes == 0x1000);
    SX_REQUIRE(l->MipLevels == 1 && l->Planes == 1);
    const XG_PLANE_LAYOUT& p = l->Plane[0];
    SX_REQUIRE(p.Usage == 1 && p.SizeBytes == 0xC6000 && p.Reserved10 == 0xC6000);
    SX_REQUIRE(p.BytesPerElement == 4 && p.Reserved2C == 1 && p.Reserved30 == 0);
    const XG_MIPLEVEL_LAYOUT& m = p.MipLayout[0];
    SX_REQUIRE(m.SizeBytes == 0xC6000 && m.OffsetBytes == 0 && m.Slice2DSizeBytes == 0xC6000);
    SX_REQUIRE(m.PitchPixels == 704 && m.PitchBytes == 2816 && m.AlignmentBytes == 0x1000);
    SX_REQUIRE(m.PaddedWidthElements == 704 && m.PaddedHeightElements == 288);
    SX_REQUIRE(m.WidthElements == 700 && m.HeightElements == 284);
    SX_REQUIRE(m.ReservedWidth == 700 && m.ReservedHeight == 284);
    SX_REQUIRE(m.SwizzleMode == XG_SWIZZLE_MODE_4KB_S && m.Reserved60 == 1 && m.Reserved64 == 0);

    // 32x32 texel blocks of 4 KB, stored row by row (22 blocks per row).
    SX_REQUIRE(Offset(*l, 0, 0, 0, 0) == 0);
    SX_REQUIRE(Offset(*l, 0, 0, 1, 0) == 0x4);
    SX_REQUIRE(Offset(*l, 0, 0, 2, 0) == 0x8);
    SX_REQUIRE(Offset(*l, 0, 0, 4, 0) == 0x80);
    SX_REQUIRE(Offset(*l, 0, 0, 8, 0) == 0x200);
    SX_REQUIRE(Offset(*l, 0, 0, 16, 0) == 0x800);
    SX_REQUIRE(Offset(*l, 0, 0, 32, 0) == 0x1000);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 1) == 0x10);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 4) == 0x40);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 8) == 0x100);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 16) == 0x400);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 32) == 0x16000);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 256) == 0xB0000);

    // A single mip is never packed into a tail, however small.
    xg::ComputeTexture2DLayout(Desc(16, 16, 1, kRgba8), l.get());
    SX_REQUIRE(l->SizeBytes == 0x1000 && l->Plane[0].Reserved2C == 1 && l->Plane[0].Reserved30 == 0);
}

void TestMipChain() {
    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();
    xg::ComputeTexture2DLayout(Desc(256, 256, 9, kRgba8), l.get());
    const XG_PLANE_LAYOUT& p = l->Plane[0];
    SX_REQUIRE(l->SizeBytes == 0x56000);
    SX_REQUIRE(p.Reserved2C == 4 && p.Reserved30 == 5);
    // Smallest mip first: the tail block, then mips 3, 2, 1, 0.
    const uint64_t offsets[9] = {0x16000, 0x6000, 0x2000, 0x1000, 0x800, 0x600, 0x500, 0x400, 0x300};
    const uint64_t sizes[9] = {0x40000, 0x10000, 0x4000, 0x1000, 0x800, 0x200, 0x100, 0x100, 0x100};
    for (uint32_t m = 0; m < 9; ++m) {
        SX_REQUIRE(p.MipLayout[m].OffsetBytes == offsets[m]);
        SX_REQUIRE(p.MipLayout[m].SizeBytes == sizes[m]);
        SX_REQUIRE(p.MipLayout[m].Reserved64 == (m >= 4 ? 1u : 0u));
        SX_REQUIRE(p.MipLayout[m].SwizzleMode == (m >= 4 ? 1u : 5u));
    }
    SX_REQUIRE(p.MipLayout[4].PaddedWidthElements == 16 && p.MipLayout[4].PaddedHeightElements == 32);
    SX_REQUIRE(p.MipLayout[5].PaddedWidthElements == 8 && p.MipLayout[5].PaddedHeightElements == 16);
    SX_REQUIRE(p.MipLayout[6].PaddedWidthElements == 8 && p.MipLayout[6].PaddedHeightElements == 8);
    SX_REQUIRE(Offset(*l, 4, 0, 0, 0) == 0x800);
    SX_REQUIRE(Offset(*l, 4, 0, 15, 15) == 0xBFC);
    SX_REQUIRE(Offset(*l, 5, 0, 0, 1) == 0x610);
    SX_REQUIRE(Offset(*l, 5, 0, 7, 7) == 0x6FC);
    SX_REQUIRE(Offset(*l, 6, 0, 3, 3) == 0x53C);

    // Array slices repeat the whole chain.
    xg::ComputeTexture2DLayout(Desc(256, 256, 9, kRgba8, 2), l.get());
    SX_REQUIRE(l->SizeBytes == 0xAC000 && l->Plane[0].Reserved10 == 0x56000);
    SX_REQUIRE(Offset(*l, 0, 1, 0, 0) == 0x6C000);
    SX_REQUIRE(Offset(*l, 8, 1, 0, 0) == 0x56300);

    // Other element sizes.
    xg::ComputeTexture2DLayout(Desc(256, 256, 9, kBc1), l.get());
    SX_REQUIRE(l->SizeBytes == 0xB000 && l->Plane[0].Reserved2C == 2 && l->Plane[0].Reserved30 == 7);
    SX_REQUIRE(l->Plane[0].MipLayout[0].OffsetBytes == 0x3000 && l->Plane[0].MipLayout[0].PitchPixels == 256);
    xg::ComputeTexture2DLayout(Desc(256, 256, 9, kBc3), l.get());
    SX_REQUIRE(l->SizeBytes == 0x16000 && l->Plane[0].Reserved2C == 3);
    xg::ComputeTexture2DLayout(Desc(256, 256, 9, kR8), l.get());
    SX_REQUIRE(l->SizeBytes == 0x16000 && l->Plane[0].Reserved2C == 3);

    // Odd sizes: the tail test uses the power-of-two size, padding rounds up.
    xg::ComputeTexture2DLayout(Desc(33, 17, 3, kRgba8), l.get());
    SX_REQUIRE(l->SizeBytes == 0x4000 && l->Plane[0].Reserved2C == 2 && l->Plane[0].Reserved30 == 1);
    xg::ComputeTexture2DLayout(Desc(16, 32, 3, kRgba8), l.get());
    SX_REQUIRE(l->SizeBytes == 0x1000 && l->Plane[0].Reserved2C == 0 && l->Plane[0].Reserved30 == 3);
    xg::ComputeTexture2DLayout(Desc(32, 16, 3, kRgba8), l.get());
    SX_REQUIRE(l->SizeBytes == 0x2000 && l->Plane[0].Reserved2C == 1 && l->Plane[0].Reserved30 == 2);
}

void RoundTrip(const XG_TEXTURE2D_DESC& d) {
    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();
    xg::ComputeTexture2DLayout(d, l.get());
    SX_REQUIRE(xg::IsAddressable(*l));
    const uint32_t bpe = l->Plane[0].BytesPerElement;
    std::vector<uint8_t> memory(static_cast<size_t>(l->SizeBytes), 0);
    std::vector<uint32_t> owner(memory.size(), 0);  // which element wrote each byte
    uint32_t id = 0;
    std::vector<std::vector<uint8_t>> sources;
    for (uint32_t slice = 0; slice < d.ArraySize; ++slice) {
        for (uint32_t mip = 0; mip < l->MipLevels; ++mip) {
            const XG_MIPLEVEL_LAYOUT& m = l->Plane[0].MipLayout[mip];
            const uint32_t pitch = m.WidthElements * bpe + 12;  // caller-chosen row pitch
            std::vector<uint8_t> src(static_cast<size_t>(pitch) * m.HeightElements);
            for (size_t i = 0; i < src.size(); ++i) src[i] = static_cast<uint8_t>(i * 7 + mip * 31 + slice * 101 + 1);
            SX_REQUIRE(xg::CopyIntoSubresource(*l, memory.data(), mip, slice, src.data(), pitch));
            // No two elements of any subresource may share memory.
            for (uint32_t y = 0; y < m.HeightElements; ++y) {
                for (uint32_t x = 0; x < m.WidthElements; ++x) {
                    const uint64_t off = Offset(*l, mip, slice, x, y);
                    SX_REQUIRE(off + bpe <= memory.size());
                    ++id;
                    for (uint32_t b = 0; b < bpe; ++b) {
                        SX_REQUIRE(owner[off + b] == 0);
                        owner[off + b] = id;
                    }
                }
            }
            sources.push_back(std::move(src));
        }
    }
    size_t index = 0;
    for (uint32_t slice = 0; slice < d.ArraySize; ++slice) {
        for (uint32_t mip = 0; mip < l->MipLevels; ++mip, ++index) {
            const XG_MIPLEVEL_LAYOUT& m = l->Plane[0].MipLayout[mip];
            const uint32_t pitch = m.WidthElements * bpe + 12;
            std::vector<uint8_t> out(sources[index].size(), 0);
            SX_REQUIRE(xg::CopyFromSubresource(*l, memory.data(), mip, slice, out.data(), pitch));
            for (uint32_t y = 0; y < m.HeightElements; ++y) {
                SX_REQUIRE(std::memcmp(out.data() + static_cast<size_t>(y) * pitch,
                                       sources[index].data() + static_cast<size_t>(y) * pitch,
                                       m.WidthElements * bpe) == 0);
            }
        }
    }
}

void TestRoundTrip() {
    RoundTrip(Desc(700, 284, 1, kRgba8));
    RoundTrip(Desc(100, 60, 7, kRgba8));
    RoundTrip(Desc(256, 256, 9, kBc1));
    RoundTrip(Desc(64, 64, 7, kBc3, 3));
    RoundTrip(Desc(40, 24, 6, kR8, 2));
    RoundTrip(Desc(128, 64, 8, 49));  // R8G8
    RoundTrip(Desc(48, 80, 7, 10));   // R16G16B16A16_FLOAT
}

// The texture computer as a title uses it: through its vtable.
template <typename Fn>
Fn Slot(void* object, int index) {
    void** vtable = *reinterpret_cast<void***>(object);
    return reinterpret_cast<Fn>(vtable[index]);
}

void TestComputer() {
    // Sampled textures, render targets and depth buffers.
    SX_REQUIRE(XGComputeOptimalSwizzleMode(3, kRgba8, 700, 284, 1, 1, 0x8, 0) == 5);
    SX_REQUIRE(XGComputeOptimalSwizzleMode(3, kBc3, 1024, 1024, 1, 1, 0x0, 0) == 5);
    SX_REQUIRE(XGComputeOptimalSwizzleMode(3, kRgba8, 1920, 1080, 1, 1, 0x28, 0) == 27);
    SX_REQUIRE(XGComputeOptimalSwizzleMode(3, 40, 1920, 1080, 1, 1, 0x40, 0) == 24);

    // The description exactly as the title lays it out in memory.
    uint32_t raw[16] = {};
    raw[0] = 256;   // +0x00 width
    raw[1] = 256;   // +0x04 height
    raw[2] = 9;     // +0x08 mip levels
    raw[3] = 1;     // +0x0C array size
    raw[4] = kRgba8;  // +0x10 format
    raw[5] = 1;     // +0x14 sample count
    raw[8] = 0x8;   // +0x20 bind flags
    raw[11] = 5;    // +0x2C swizzle mode
    void* computer = nullptr;
    SX_REQUIRE(XGCreateTexture2DComputer(reinterpret_cast<const XG_TEXTURE2D_DESC*>(raw), &computer) == 0);
    SX_REQUIRE(computer != nullptr);

    using RefFn = uint32_t (BLACKWALL_XG_CALL*)(void*);
    using LayoutFn = int32_t (BLACKWALL_XG_CALL*)(void*, void*);
    using SizeFn = uint64_t (BLACKWALL_XG_CALL*)(void*);
    using MipFn = uint64_t (BLACKWALL_XG_CALL*)(void*, uint32_t, uint32_t);
    using TexelFn = uint64_t (BLACKWALL_XG_CALL*)(void*, uint32_t, uint32_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t*);
    using CoordFn = int32_t (BLACKWALL_XG_CALL*)(void*, uint64_t, uint32_t*, uint32_t*, uint64_t*, uint32_t*, uint32_t*, uint32_t*);

    // Slot 2 is the layout query; the object must survive it.
    std::vector<uint8_t> out(0x2000, 0xCD);
    SX_REQUIRE(Slot<LayoutFn>(computer, 2)(computer, out.data()) == 0);
    auto rd32 = [&](size_t off) { uint32_t v; std::memcpy(&v, out.data() + off, 4); return v; };
    auto rd64 = [&](size_t off) { uint64_t v; std::memcpy(&v, out.data() + off, 8); return v; };
    SX_REQUIRE(rd64(0x00) == 0x56000);        // resource size
    SX_REQUIRE(rd64(0x08) == 0x1000);         // base alignment
    SX_REQUIRE(rd32(0x10) == 9 && rd32(0x14) == 1);
    SX_REQUIRE(rd32(0x40) == 4);              // bytes per element
    SX_REQUIRE(rd32(0x44) == 4);              // first mip of the tail
    SX_REQUIRE(rd64(0x50) == 0x40000);        // mip 0 size
    SX_REQUIRE(rd64(0x58) == 0x16000);        // mip 0 offset
    SX_REQUIRE(rd32(0x50 + 0x38) == 256 && rd32(0x50 + 0x3C) == 256);
    SX_REQUIRE(rd32(0x50 + 0x64) == 0);
    SX_REQUIRE(rd64(0x50 + 0x70 + 0x08) == 0x6000);        // mip 1 offset
    SX_REQUIRE(rd32(0x50 + 4 * 0x70 + 0x64) == 1);         // mip 4 is in the tail
    SX_REQUIRE(rd64(0x50 + 4 * 0x70 + 0x08) == 0x800);

    SX_REQUIRE(Slot<SizeFn>(computer, 3)(computer) == 0x56000);
    SX_REQUIRE(Slot<SizeFn>(computer, 4)(computer) == 0x1000);
    SX_REQUIRE(Slot<MipFn>(computer, 5)(computer, 0, 1) == 0x6000);
    SX_REQUIRE(Slot<MipFn>(computer, 5)(computer, 0, 99) == UINT64_MAX);
    uint32_t bit = 0xDEADu;
    SX_REQUIRE(Slot<TexelFn>(computer, 6)(computer, 0, 0, 1, 1, 0, 0, &bit) == 0x16014);
    SX_REQUIRE(bit == 0u);
    SX_REQUIRE(Slot<TexelFn>(computer, 6)(computer, 0, 4, 15, 15, 0, 0, nullptr) == 0xBFC);
    SX_REQUIRE(Slot<TexelFn>(computer, 6)(computer, 0, 0, 256, 0, 0, 0, nullptr) == UINT64_MAX);
    SX_REQUIRE(Slot<TexelFn>(computer, 6)(computer, 0, 0, 0, 0, 0, 1, nullptr) == UINT64_MAX);
    // A tiled plane cannot name the element that holds an arbitrary byte.
    uint32_t cp = 7, cm = 7, cy = 7, cs = 7, csp = 7;
    uint64_t cx = 7;
    SX_REQUIRE(Slot<CoordFn>(computer, 7)(computer, 0x16014, &cp, &cm, &cx, &cy, &cs, &csp) ==
               static_cast<int32_t>(0x80070057u));

    SX_REQUIRE(Slot<RefFn>(computer, 0)(computer) == 2);  // AddRef
    SX_REQUIRE(Slot<RefFn>(computer, 1)(computer) == 1);  // Release
    SX_REQUIRE(Slot<RefFn>(computer, 1)(computer) == 0);

    // A mode without texel addressing: every (mip, slice) still gets its own
    // memory inside the resource.
    raw[0] = 64;
    raw[1] = 64;
    raw[2] = 2;
    raw[3] = 2;
    raw[11] = 0;
    void* linear = nullptr;
    SX_REQUIRE(XGCreateTexture2DComputer(reinterpret_cast<const XG_TEXTURE2D_DESC*>(raw), &linear) == 0);
    const uint64_t linear_size = Slot<SizeFn>(linear, 3)(linear);
    struct Range {
        uint64_t first, last;
    } ranges[4];
    int n = 0;
    for (uint32_t slice = 0; slice < 2; ++slice) {
        for (uint32_t mip = 0; mip < 2; ++mip) {
            const uint32_t dim = 64u >> mip;
            ranges[n].first = Slot<TexelFn>(linear, 6)(linear, 0, mip, 0, 0, slice, 0, nullptr);
            ranges[n].last = Slot<TexelFn>(linear, 6)(linear, 0, mip, dim - 1, dim - 1, slice, 0, nullptr) + 4;
            SX_REQUIRE(ranges[n].first < ranges[n].last && ranges[n].last <= linear_size);
            ++n;
        }
    }
    for (int a = 0; a < 4; ++a) {
        for (int b = a + 1; b < 4; ++b) {
            SX_REQUIRE(ranges[a].last <= ranges[b].first || ranges[b].last <= ranges[a].first);
        }
    }
    // Slot 7 inverts slot 6 on a linear plane.
    uint32_t qp = 9, qm = 9, qy = 9, qs = 9, qsp = 9;
    uint64_t qx = 9;
    const uint64_t q = Slot<TexelFn>(linear, 6)(linear, 0, 0, 3, 5, 1, 0, nullptr);
    SX_REQUIRE(Slot<CoordFn>(linear, 7)(linear, q, &qp, &qm, &qx, &qy, &qs, &qsp) == 0);
    SX_REQUIRE(qp == 0 && qm == 0 && qx == 3 && qy == 5 && qs == 1 && qsp == 0);
    SX_REQUIRE(Slot<CoordFn>(linear, 7)(linear, linear_size, &qp, &qm, &qx, &qy, &qs, &qsp) ==
               static_cast<int32_t>(0x80070057u));
    SX_REQUIRE(Slot<RefFn>(linear, 1)(linear) == 0);

    // The D3D tiled-resource query and pattern/swizzle/sparse queries (slots 10-13)
    // on a 64 KiB render-target layout with a packed mip tail.
    XG_TEXTURE2D_DESC d64 = DescMode(256, 256, 4, kRgba8, XG_SWIZZLE_MODE_64KB_R_X);
    void* bulk = nullptr;
    SX_REQUIRE(XGCreateTexture2DComputer(&d64, &bulk) == 0 && bulk != nullptr);
    using SparseFn = uint8_t (BLACKWALL_XG_CALL*)(void*);
    using PatternFn = int32_t (BLACKWALL_XG_CALL*)(void*, uint32_t, void*);
    using TilingFn = int32_t (BLACKWALL_XG_CALL*)(void*, uint32_t*, void*, void*, uint32_t*, uint32_t, void*);
    using ViewFn = int32_t (BLACKWALL_XG_CALL*)(void*, uint32_t, uint32_t*);
    SX_REQUIRE(Slot<SparseFn>(bulk, 12)(bulk) == 0);
    uint32_t pat[4] = {};
    SX_REQUIRE(Slot<PatternFn>(bulk, 13)(bulk, 0, pat) == 0);
    SX_REQUIRE(pat[0] == 67u && pat[1] == 128u && pat[2] == 128u && pat[3] == 1u);
    struct PackedMips { uint8_t standard, packed; uint16_t reserved; uint32_t tiles, start; };
    struct TileShape { uint32_t w, h, d; };
    struct SubTiling { uint32_t width; uint16_t height, depth; uint32_t start; };
    PackedMips pm{};
    TileShape ts{};
    SubTiling st[8]{};
    uint32_t total = 0, count = 8;
    SX_REQUIRE(Slot<TilingFn>(bulk, 10)(bulk, &total, &pm, &ts, &count, 0, st) == 0);
    SX_REQUIRE(total == 6u);
    SX_REQUIRE(pm.standard == 2 && pm.packed == 2 && pm.tiles == 1 && pm.start == 0u);
    SX_REQUIRE(ts.w == 128u && ts.h == 128u && ts.d == 1u);
    SX_REQUIRE(count == 2u && st[0].start == 2u && st[1].start == 1u);
    SX_REQUIRE(Slot<RefFn>(bulk, 1)(bulk) == 0);
    XG_TEXTURE2D_DESC dSparse = DescMode(128, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_S_T);
    void* sparse = nullptr;
    SX_REQUIRE(XGCreateTexture2DComputer(&dSparse, &sparse) == 0);
    SX_REQUIRE(Slot<SparseFn>(sparse, 12)(sparse) == 1);
    SX_REQUIRE(Slot<RefFn>(sparse, 1)(sparse) == 0);
    // A 64 KiB single-mip color target reports the typed render descriptor.
    XG_TEXTURE2D_DESC dView = DescMode(128, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_R_X);
    void* viewObj = nullptr;
    SX_REQUIRE(XGCreateTexture2DComputer(&dView, &viewObj) == 0 && viewObj != nullptr);
    uint32_t words[8] = {};
    SX_REQUIRE(Slot<ViewFn>(viewObj, 11)(viewObj, 0, words) == 0);
    SX_REQUIRE((words[3] >> 28) == 13u && ((words[3] >> 20) & 31u) == 27u);
    SX_REQUIRE(words[5] == 0x80400000u);
    SX_REQUIRE(Slot<RefFn>(viewObj, 1)(viewObj) == 0);
}

// Every texel of every subresource of a mode's block must land on its own bytes:
// a pattern that aliases two of them would silently overwrite one with the other.
void CheckDisjoint(const XG_TEXTURE2D_DESC& d) {
    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();
    xg::ComputeTexture2DLayout(d, l.get());
    SX_REQUIRE(xg::IsAddressable(*l));
    const uint32_t bpe = l->Plane[0].BytesPerElement;
    std::vector<uint32_t> owner(static_cast<size_t>(l->SizeBytes), 0);
    uint32_t id = 0;
    for (uint32_t slice = 0; slice < d.ArraySize; ++slice) {
        for (uint32_t mip = 0; mip < l->MipLevels; ++mip) {
            const XG_MIPLEVEL_LAYOUT& m = l->Plane[0].MipLayout[mip];
            for (uint32_t y = 0; y < m.HeightElements; ++y) {
                for (uint32_t x = 0; x < m.WidthElements; ++x) {
                    const uint64_t off = Offset(*l, mip, slice, x, y);
                    SX_REQUIRE(off + bpe <= l->SizeBytes);
                    ++id;
                    for (uint32_t b = 0; b < bpe; ++b) {
                        SX_REQUIRE(owner[off + b] == 0);
                        owner[off + b] = id;
                    }
                }
            }
        }
    }
}

void Test64KBlocks() {
    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();
    // 128x128 of 4-byte texels is exactly one 64 KB block.
    xg::ComputeTexture2DLayout(DescMode(128, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_S), l.get());
    SX_REQUIRE(xg::IsAddressable(*l));
    SX_REQUIRE(l->SizeBytes == 0x10000 && l->BaseAlignmentBytes == 0x10000);
    SX_REQUIRE(xg::LayoutBlockBytes(*l) == 0x10000 && xg::SwizzleBlockBytes(XG_SWIZZLE_MODE_64KB_S) == 0x10000);
    const XG_MIPLEVEL_LAYOUT& m = l->Plane[0].MipLayout[0];
    SX_REQUIRE(m.SwizzleMode == XG_SWIZZLE_MODE_64KB_S && m.Reserved64 == 0);
    SX_REQUIRE(m.PaddedWidthElements == 128 && m.PaddedHeightElements == 128);
    SX_REQUIRE(m.WidthElements == 128 && m.HeightElements == 128);
    // Where the 64 KB pattern puts each coordinate bit of a 4-byte texel.
    SX_REQUIRE(Offset(*l, 0, 0, 0, 0) == 0);
    SX_REQUIRE(Offset(*l, 0, 0, 1, 0) == 0x4);
    SX_REQUIRE(Offset(*l, 0, 0, 2, 0) == 0x8);
    SX_REQUIRE(Offset(*l, 0, 0, 4, 0) == 0x80);
    SX_REQUIRE(Offset(*l, 0, 0, 8, 0) == 0x200);
    SX_REQUIRE(Offset(*l, 0, 0, 16, 0) == 0x800);
    SX_REQUIRE(Offset(*l, 0, 0, 32, 0) == 0x2000);
    SX_REQUIRE(Offset(*l, 0, 0, 64, 0) == 0x8000);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 1) == 0x10);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 4) == 0x40);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 8) == 0x100);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 16) == 0x400);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 32) == 0x1000);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 64) == 0x4000);
    // The last texel of the block sets every coordinate bit, and the block's
    // lowest two bits belong to no coordinate (a 4-byte texel cannot reach them).
    SX_REQUIRE(Offset(*l, 0, 0, 127, 127) == 0xFFFC);
    // The next block is a whole 64 KB further on.
    SX_REQUIRE(Offset(*l, 0, 0, 128, 0) == 0x10000);

    // A second block's worth of width: the row is two blocks.
    xg::ComputeTexture2DLayout(DescMode(256, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_S), l.get());
    SX_REQUIRE(l->SizeBytes == 0x20000);
    SX_REQUIRE(Offset(*l, 0, 0, 128, 1) == 0x10010);

    // The standard and display families agree inside a 4-byte block and differ
    // for the element sizes whose pattern they do not share.
    xg::ComputeTexture2DLayout(DescMode(128, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_D), l.get());
    SX_REQUIRE(Offset(*l, 0, 0, 1, 0) == 0x4 && Offset(*l, 0, 0, 0, 1) == 0x10);
    xg::ComputeTexture2DLayout(DescMode(128, 128, 1, kR8, XG_SWIZZLE_MODE_64KB_S), l.get());
    SX_REQUIRE(Offset(*l, 0, 0, 0, 2) == 0x20);   // Y1, the standard order
    SX_REQUIRE(Offset(*l, 0, 0, 0, 4) == 0x40);   // Y2
    xg::ComputeTexture2DLayout(DescMode(128, 128, 1, kR8, XG_SWIZZLE_MODE_64KB_D), l.get());
    SX_REQUIRE(Offset(*l, 0, 0, 0, 2) == 0x8);    // Y1, the display order
    SX_REQUIRE(Offset(*l, 0, 0, 0, 4) == 0x20);   // Y2

    // Block-compressed: two BC1 blocks a texel-row... one element is a 4x4 block,
    // so a 64 KB block of BC1 spans 128 elements across and 64 down.
    xg::ComputeTexture2DLayout(DescMode(256, 128, 1, kBc1, XG_SWIZZLE_MODE_64KB_S), l.get());
    SX_REQUIRE(xg::IsAddressable(*l));
    SX_REQUIRE(l->SizeBytes == 0x10000);
    SX_REQUIRE(l->Plane[0].MipLayout[0].PaddedWidthElements == 128);
    SX_REQUIRE(l->Plane[0].MipLayout[0].PaddedHeightElements == 64);
    SX_REQUIRE(l->Plane[0].MipLayout[0].PitchPixels == 512);
    SX_REQUIRE(Offset(*l, 0, 0, 1, 0) == 0x8);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 1) == 0x10);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 4) == 0x100);
    SX_REQUIRE(Offset(*l, 0, 0, 64, 0) == 0x8000);
    SX_REQUIRE(Offset(*l, 0, 0, 127, 63) == 0xFFF8);

    // The Z-order and render families have patterns of their own.
    xg::ComputeTexture2DLayout(DescMode(128, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_Z_X), l.get());
    SX_REQUIRE(xg::IsAddressable(*l) && l->SizeBytes == 0x10000);
    // The Z-order pattern interleaves the two axes where the standard one does
    // not: X1 sits at bit 4 and Y0 at bit 3.
    SX_REQUIRE(Offset(*l, 0, 0, 1, 0) == 0x4);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 1) == 0x8);
    SX_REQUIRE(Offset(*l, 0, 0, 2, 0) == 0x10);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 2) == 0x20);
    SX_REQUIRE(Offset(*l, 0, 0, 127, 127) == 0xFFFC);
    xg::ComputeTexture2DLayout(DescMode(128, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_R_X), l.get());
    SX_REQUIRE(xg::IsAddressable(*l) && l->SizeBytes == 0x10000);

    // A mode the console reserves on this hardware is not addressed, and keeps
    // the block-padded layout.
    xg::ComputeTexture2DLayout(DescMode(128, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_Z), l.get());
    SX_REQUIRE(!xg::IsAddressable(*l));
    SX_REQUIRE(xg::LayoutBlockBytes(*l) == 0x10000);
    SX_REQUIRE(xg::SwizzleBlockBytes(XG_SWIZZLE_MODE_64KB_Z) == 0);
    xg::ComputeTexture2DLayout(DescMode(128, 128, 1, kRgba8, XG_SWIZZLE_MODE_4KB_R), l.get());
    SX_REQUIRE(!xg::IsAddressable(*l) && xg::LayoutBlockBytes(*l) == 0x1000);
}

void Test64KMipTail() {
    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();
    xg::ComputeTexture2DLayout(DescMode(256, 256, 9, kRgba8, XG_SWIZZLE_MODE_64KB_S), l.get());
    const XG_PLANE_LAYOUT& p = l->Plane[0];
    SX_REQUIRE(xg::IsAddressable(*l));
    // One 64 KB tail block, then the two mips that do not fit it.
    SX_REQUIRE(l->SizeBytes == 0x60000);
    SX_REQUIRE(p.Reserved2C == 2 && p.Reserved30 == 7);
    SX_REQUIRE(p.Reserved10 == 0x60000);
    // Smallest mip first: the tail block, then mip 1, then mip 0.
    const uint64_t offsets[9] = {0x20000, 0x10000, 0x8000, 0x4000, 0x2000, 0x1000, 0x800, 0x600, 0x500};
    const uint64_t sizes[9] = {0x40000, 0x10000, 0x8000, 0x4000, 0x2000, 0x1000, 0x800, 0x200, 0x100};
    for (uint32_t m = 0; m < 9; ++m) {
        SX_REQUIRE(p.MipLayout[m].OffsetBytes == offsets[m]);
        SX_REQUIRE(p.MipLayout[m].SizeBytes == sizes[m]);
        SX_REQUIRE(p.MipLayout[m].Reserved64 == (m >= 2 ? 1u : 0u));
        SX_REQUIRE(p.MipLayout[m].SwizzleMode ==
                   static_cast<uint32_t>(m >= 2 ? XG_SWIZZLE_MODE_256B_S
                                                 : XG_SWIZZLE_MODE_64KB_S));
    }
    // The tail block is one 64 KB block, and the smallest mip is an 8x8 region
    // inside it.
    SX_REQUIRE(p.MipLayout[8].PaddedWidthElements == 8);
    SX_REQUIRE(p.MipLayout[8].PaddedHeightElements == 8);
    SX_REQUIRE(Offset(*l, 2, 0, 0, 0) == 0x8000);
    SX_REQUIRE(Offset(*l, 8, 0, 7, 7) <= 0xFFFF);
    // The array repeats the whole chain one mip chain apart.
    xg::ComputeTexture2DLayout(DescMode(256, 256, 9, kRgba8, XG_SWIZZLE_MODE_64KB_S, 2), l.get());
    SX_REQUIRE(l->SizeBytes == 0xC0000 && l->Plane[0].Reserved10 == 0x60000);
    SX_REQUIRE(Offset(*l, 0, 1, 0, 0) == 0x20000 + 0x60000);
}

void Test64KRoundTrip() {
    // Every 64 KB family, and the formats whose block shapes differ.
    const uint32_t modes[] = {XG_SWIZZLE_MODE_64KB_S, XG_SWIZZLE_MODE_64KB_D,
                              XG_SWIZZLE_MODE_64KB_S_X, XG_SWIZZLE_MODE_64KB_D_X,
                              XG_SWIZZLE_MODE_64KB_Z_X, XG_SWIZZLE_MODE_64KB_R_X,
                              XG_SWIZZLE_MODE_64KB_S_T, XG_SWIZZLE_MODE_64KB_D_T};
    for (uint32_t mode : modes) {
        for (uint32_t format : {kRgba8, kBc1, kBc7, kR8, uint32_t{10}}) {
            CheckDisjoint(DescMode(64, 32, 1, format, mode));
            RoundTrip(DescMode(64, 32, 1, format, mode));
            RoundTrip(DescMode(96, 40, 6, format, mode));
            RoundTrip(DescMode(40, 24, 5, format, mode, 2));
        }
    }
}

// The `_X` families' pipe and bank XOR: the block a linear block index lands in
// (the equation on its own, hand-checked), and the texel addressing that reads
// it back (every texel of every subresource on its own bytes).
void CheckPipeRoundTrip(uint32_t mode, uint32_t format, const xg::SwizzlePipeConfig& config) {
    // A one-block layout says how many elements a 64 KB block spans for this mode
    // and format; eight blocks across and two down is a subresource every
    // arrangement in this test holds whole.
    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();
    xg::SetSwizzlePipeConfig(xg::SwizzlePipeConfig{});
    xg::ComputeTexture2DLayout(DescMode(16, 16, 1, format, mode), l.get());
    const uint32_t block_w = l->Plane[0].MipLayout[0].PaddedWidthElements;
    const uint32_t block_h = l->Plane[0].MipLayout[0].PaddedHeightElements;
    const uint32_t texels = xg::ElementTexels(format);
    xg::SetSwizzlePipeConfig(config);
    const XG_TEXTURE2D_DESC desc =
        DescMode(block_w * 8 * texels, block_h * 2 * texels, 1, format, mode);
    // No two texels of the subresource may share memory, and the rows must read
    // back the way they were written: a permutation that was not a permutation
    // fails one of the two.
    CheckDisjoint(desc);
    RoundTrip(desc);
}

void TestVolumeMultiMipSizesAndSlices() {
    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();

    // No tail: each mip's SizeBytes includes that mip's own depth slices, and
    // a slice inside a mip is one Slice2DSizeBytes from the one before it.
    XG_TEXTURE3D_DESC d3{};
    d3.Width = 1024;
    d3.Height = 1024;
    d3.Depth = 8;
    d3.MipLevels = 2;
    d3.Format = kRgba8;
    d3.SampleDesc.Count = 1;
    d3.SwizzleMode = XG_SWIZZLE_MODE_64KB_S_T;
    xg::ComputeTexture3DLayout(d3, l.get());
    SX_REQUIRE(l->Dimension == 4 && l->MipLevels == 2);
    {
        const XG_PLANE_LAYOUT& p = l->Plane[0];
        uint64_t total = 0;
        for (uint32_t m = 0; m < l->MipLevels; ++m) {
            const XG_MIPLEVEL_LAYOUT& ml = p.MipLayout[m];
            const uint32_t md = std::max<uint32_t>(1, d3.Depth >> m);
            const uint64_t slice2d = static_cast<uint64_t>(ml.PaddedWidthElements) *
                                     ml.PaddedHeightElements * p.BytesPerElement;
            SX_REQUIRE(ml.DepthOrArraySize == md);
            SX_REQUIRE(ml.Slice2DSizeBytes == slice2d);
            SX_REQUIRE(ml.SizeBytes == slice2d * md);
            // The layout stores the levels from smallest to largest, so each
            // mip still has its own non-overlapping range.
            SX_REQUIRE(ml.OffsetBytes + ml.SizeBytes <= l->SizeBytes);
            for (uint32_t slice = 0; slice < md; ++slice) {
                const uint64_t expected = ml.OffsetBytes + slice * ml.Slice2DSizeBytes;
                SX_REQUIRE(Offset(*l, m, slice, 0, 0) == expected);
                SX_REQUIRE(expected < l->SizeBytes);
            }
            total += ml.SizeBytes;
        }
        SX_REQUIRE(p.SizeBytes == total);
        SX_REQUIRE(l->SizeBytes == total);
        uint64_t covered = 0;
        for (uint32_t m = 0; m < l->MipLevels; ++m) {
            covered += p.MipLayout[m].SizeBytes;
        }
        SX_REQUIRE(covered == total);
        // The old whole-chain depth stride is not the mip's slice stride.
        SX_REQUIRE(p.MipLayout[1].Slice2DSizeBytes != p.Reserved10);
    }

    // With a tail: every mip still reports its own depth, and every slice base
    // stays inside the layout without aliasing another mip.
    d3.Width = 256;
    d3.Height = 256;
    d3.Depth = 8;
    d3.MipLevels = 4;
    xg::ComputeTexture3DLayout(d3, l.get());
    {
        const XG_PLANE_LAYOUT& p = l->Plane[0];
        for (uint32_t m = 0; m < l->MipLevels; ++m) {
            const XG_MIPLEVEL_LAYOUT& ml = p.MipLayout[m];
            const uint32_t md = std::max<uint32_t>(1, d3.Depth >> m);
            SX_REQUIRE(ml.DepthOrArraySize == md);
            SX_REQUIRE(ml.SizeBytes == ml.Slice2DSizeBytes * md);
            for (uint32_t slice = 0; slice < md; ++slice) {
                const uint64_t base =
                    ml.OffsetBytes + static_cast<uint64_t>(slice) * ml.Slice2DSizeBytes;
                SX_REQUIRE(Offset(*l, m, slice, 0, 0) == base);
                SX_REQUIRE(base + ml.Slice2DSizeBytes <= l->SizeBytes);
            }
        }
    }

    // Copy a multi-mip volume in and out slice by slice: the fast row path and
    // the 2D slice stride agree with the layout.
    XG_TEXTURE3D_DESC copy_desc{};
    copy_desc.Width = 128;
    copy_desc.Height = 64;
    copy_desc.Depth = 4;
    copy_desc.MipLevels = 4;
    copy_desc.Format = kRgba8;
    copy_desc.SampleDesc.Count = 1;
    copy_desc.SwizzleMode = XG_SWIZZLE_MODE_4KB_S;
    xg::ComputeTexture3DLayout(copy_desc, l.get());
    const uint32_t bpe = l->Plane[0].BytesPerElement;
    std::vector<uint8_t> memory(static_cast<size_t>(l->SizeBytes), 0);
    std::vector<std::vector<uint8_t>> sources;
    std::vector<uint32_t> pitches;
    for (uint32_t m = 0; m < l->MipLevels; ++m) {
        const XG_MIPLEVEL_LAYOUT& ml = l->Plane[0].MipLayout[m];
        const uint32_t pitch = ml.WidthElements * bpe + 12;
        for (uint32_t slice = 0; slice < ml.DepthOrArraySize; ++slice) {
            std::vector<uint8_t> src(static_cast<size_t>(pitch) * ml.HeightElements);
            const uint8_t tag = static_cast<uint8_t>(m * 17u + slice * 53u + 1u);
            for (size_t i = 0; i < src.size(); ++i) {
                src[i] = static_cast<uint8_t>(tag + (i * 7u));
            }
            SX_REQUIRE(xg::CopyIntoSubresource(*l, memory.data(), m, slice, src.data(), pitch));
            sources.push_back(std::move(src));
            pitches.push_back(pitch);
        }
    }
    size_t at = 0;
    for (uint32_t m = 0; m < l->MipLevels; ++m) {
        const XG_MIPLEVEL_LAYOUT& ml = l->Plane[0].MipLayout[m];
        for (uint32_t slice = 0; slice < ml.DepthOrArraySize; ++slice) {
            const uint32_t pitch = pitches[at];
            std::vector<uint8_t> out(static_cast<size_t>(pitch) * ml.HeightElements, 0);
            SX_REQUIRE(xg::CopyFromSubresource(*l, memory.data(), m, slice, out.data(), pitch));
            for (uint32_t y = 0; y < ml.HeightElements; ++y) {
                for (uint32_t x = 0; x < ml.WidthElements * bpe; ++x) {
                    const size_t off = static_cast<size_t>(y) * pitch + x;
                    SX_REQUIRE(out[off] == sources[at][off]);
                }
            }
            ++at;
        }
    }
}

void TestPipeXor() {
    using xg::SwizzlePipeConfig;

    // The default is one pipe and one bank, which is the arrangement the earlier
    // stages modelled and which no `_X` layout may change unnoticed.
    const SwizzlePipeConfig identity{};
    SX_REQUIRE(xg::IsValidSwizzlePipeConfig(identity));
    SX_REQUIRE(xg::GetSwizzlePipeConfig().pipes == 1);
    SX_REQUIRE(xg::GetSwizzlePipeConfig().pipe_interleave_blocks == 1);
    SX_REQUIRE(xg::GetSwizzlePipeConfig().banks == 1);

    // Exactly the four `_X` families carry the pipe bits.
    for (const uint32_t mode : {uint32_t{XG_SWIZZLE_MODE_64KB_Z_X}, uint32_t{XG_SWIZZLE_MODE_64KB_S_X},
                                uint32_t{XG_SWIZZLE_MODE_64KB_D_X}, uint32_t{XG_SWIZZLE_MODE_64KB_R_X}}) {
        SX_REQUIRE(xg::IsPipeXorMode(mode));
    }
    SX_REQUIRE(!xg::IsPipeXorMode(XG_SWIZZLE_MODE_64KB_S));
    SX_REQUIRE(!xg::IsPipeXorMode(XG_SWIZZLE_MODE_64KB_S_T));
    SX_REQUIRE(!xg::IsPipeXorMode(XG_SWIZZLE_MODE_4KB_S));

    // A configuration the equation is not written for is refused, not run.
    SwizzlePipeConfig bad;
    bad.pipes = 3;
    SX_REQUIRE(!xg::IsValidSwizzlePipeConfig(bad));
    xg::SetSwizzlePipeConfig(bad);
    SX_REQUIRE(xg::GetSwizzlePipeConfig().pipes == 1);
    bad = SwizzlePipeConfig{};
    bad.pipe_interleave_blocks = 3;  // not a power of two
    SX_REQUIRE(!xg::IsValidSwizzlePipeConfig(bad));
    bad = SwizzlePipeConfig{};
    bad.banks = 8;
    SX_REQUIRE(!xg::IsValidSwizzlePipeConfig(bad));

    // The equation itself, against hand-computed sequences. Two pipes exchange
    // every other block; four pipes exchange the low two bits every round; an
    // interleave of two blocks keeps each pipe's pair together.
    SwizzlePipeConfig two;
    two.pipes = 2;
    const uint64_t two_expected[8] = {0, 1, 3, 2, 4, 5, 7, 6};
    for (uint64_t i = 0; i < 8; ++i) SX_REQUIRE(xg::PipeXorBlock(i, 8, two) == two_expected[i]);
    SwizzlePipeConfig four;
    four.pipes = 4;
    const uint64_t four_expected[8] = {0, 1, 2, 3, 5, 4, 7, 6};
    for (uint64_t i = 0; i < 8; ++i) SX_REQUIRE(xg::PipeXorBlock(i, 8, four) == four_expected[i]);
    SwizzlePipeConfig pairs;
    pairs.pipes = 2;
    pairs.pipe_interleave_blocks = 2;
    const uint64_t pairs_expected[8] = {0, 1, 2, 3, 6, 7, 4, 5};
    for (uint64_t i = 0; i < 8; ++i) SX_REQUIRE(xg::PipeXorBlock(i, 8, pairs) == pairs_expected[i]);
    // A bank rotation of two exchanges every other round, which for one pipe is
    // every other block.
    SwizzlePipeConfig banks;
    banks.banks = 2;
    const uint64_t banks_expected[8] = {0, 1, 3, 2, 4, 5, 7, 6};
    for (uint64_t i = 0; i < 8; ++i) SX_REQUIRE(xg::PipeXorBlock(i, 8, banks) == banks_expected[i]);
    // One pipe is the identity, whatever the interleave.
    SX_REQUIRE(xg::PipeXorBlock(12345, 1u << 16, identity) == 12345);
    // The tail of a subresource that ends in a partial super-group keeps its own
    // place, so a block is never moved past the end of its subresource.
    SX_REQUIRE(xg::PipeXorBlock(2, 3, two) == 2);
    SX_REQUIRE(xg::PipeXorBlock(2, 4, two) == 3);
    SX_REQUIRE(xg::PipeXorBlock(0, 1, four) == 0);

    // The addressing reads the equation: a 512x128 `64KB_S_X` texture is four
    // blocks wide, and the third block's texels sit in the fourth block's bytes.
    xg::SetSwizzlePipeConfig(two);
    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();
    xg::ComputeTexture2DLayout(DescMode(512, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_S_X), l.get());
    SX_REQUIRE(xg::IsAddressable(*l));
    SX_REQUIRE(xg::LayoutCarriesPipeBits(*l));
    SX_REQUIRE(l->SizeBytes == 0x40000);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 0) == 0);
    SX_REQUIRE(Offset(*l, 0, 0, 128, 0) == 0x10000);
    SX_REQUIRE(Offset(*l, 0, 0, 256, 0) == 0x30000);
    SX_REQUIRE(Offset(*l, 0, 0, 384, 0) == 0x20000);
    // A standard family's blocks are never moved by the configuration, and a
    // one-pipe configuration moves nothing in an `_X` family either.
    xg::ComputeTexture2DLayout(DescMode(512, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_S), l.get());
    SX_REQUIRE(!xg::LayoutCarriesPipeBits(*l));
    SX_REQUIRE(Offset(*l, 0, 0, 256, 0) == 0x20000);
    xg::SetSwizzlePipeConfig(identity);
    xg::ComputeTexture2DLayout(DescMode(512, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_S_X), l.get());
    SX_REQUIRE(!xg::LayoutCarriesPipeBits(*l));
    SX_REQUIRE(Offset(*l, 0, 0, 256, 0) == 0x20000);

    // A dirty byte range of a permuted subresource cannot be narrowed to the rows
    // it names, because one physical block holds texels of many rows: the rows
    // answered are the whole subresource, which errs outward rather than losing a
    // write. The tiles stay the physical blocks the range touches.
    xg::SetSwizzlePipeConfig(two);
    xg::ComputeTexture2DLayout(DescMode(512, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_S_X), l.get());
    std::vector<xg::DirtySubresource> dirty;
    SX_REQUIRE(xg::DirtySubresources(*l, 1, 1, 0x10010, 16, dirty));
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty[0].first_row == 0 && dirty[0].row_count == 128);
    SX_REQUIRE(dirty[0].first_tile == 1 && dirty[0].tile_count == 1);

    // Every `_X` family, every element size and every BC format, under each
    // arrangement whose super-group the sixteen-block subresource holds whole.
    const xg::SwizzlePipeConfig configs[] = {
        {2, 1, 1}, {4, 1, 1}, {8, 1, 1}, {2, 2, 1}, {4, 2, 2}, {8, 2, 1},
    };
    const uint32_t piped_modes[] = {XG_SWIZZLE_MODE_64KB_S_X, XG_SWIZZLE_MODE_64KB_D_X,
                                    XG_SWIZZLE_MODE_64KB_Z_X, XG_SWIZZLE_MODE_64KB_R_X};
    const uint32_t formats[] = {kR8, 49u, kRgba8, 10u, 2u, kBc1, kBc4, kBc3, kBc5, kBc6, kBc7};
    for (const xg::SwizzlePipeConfig& config : configs) {
        SX_REQUIRE(xg::IsValidSwizzlePipeConfig(config));
        for (const uint32_t mode : piped_modes) {
            for (const uint32_t format : formats) {
                CheckPipeRoundTrip(mode, format, config);
            }
        }
    }

    // The default is put back, so a later stage's numbers are the one-pipe ones.
    xg::SetSwizzlePipeConfig(identity);
    SX_REQUIRE(xg::GetSwizzlePipeConfig().pipes == 1);
}

void TestVolumes1DAndBuffers() {
    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();
    // A volume's depth slices are whole surfaces one mip chain apart.
    XG_TEXTURE3D_DESC d3{};
    d3.Width = 128;
    d3.Height = 128;
    d3.Depth = 4;
    d3.MipLevels = 1;
    d3.Format = kRgba8;
    d3.SampleDesc.Count = 1;
    d3.SwizzleMode = XG_SWIZZLE_MODE_64KB_S_T;
    xg::ComputeTexture3DLayout(d3, l.get());
    SX_REQUIRE(xg::IsAddressable(*l));
    SX_REQUIRE(l->Dimension == 4 && l->SizeBytes == 0x40000);
    SX_REQUIRE(l->Plane[0].Reserved10 == 0x10000);  // the depth pitch
    SX_REQUIRE(l->Plane[0].MipLayout[0].DepthOrArraySize == 4);
    SX_REQUIRE(Offset(*l, 0, 1, 0, 0) == 0x10000);
    SX_REQUIRE(Offset(*l, 0, 3, 0, 0) == 0x30000);
    SX_REQUIRE(Offset(*l, 0, 2, 1, 1) == 0x20014);
    // Each mip of a volume has its own depth.
    d3.Width = 256;
    d3.Height = 256;
    d3.Depth = 8;
    d3.MipLevels = 4;
    xg::ComputeTexture3DLayout(d3, l.get());
    SX_REQUIRE(l->Plane[0].MipLayout[0].DepthOrArraySize == 8);
    SX_REQUIRE(l->Plane[0].MipLayout[1].DepthOrArraySize == 4);
    SX_REQUIRE(l->Plane[0].MipLayout[3].DepthOrArraySize == 1);

    // A 1D texture is one element row, laid out in its mode's blocks.
    XG_TEXTURE1D_DESC d1{};
    d1.Width = 1024;
    d1.MipLevels = 1;
    d1.ArraySize = 1;
    d1.Format = kRgba8;
    d1.SwizzleMode = XG_SWIZZLE_MODE_256B_S;
    xg::ComputeTexture1DLayout(d1, l.get());
    SX_REQUIRE(l->Dimension == 2 && xg::IsAddressable(*l));
    SX_REQUIRE(l->SizeBytes == 0x8000);
    SX_REQUIRE(l->Plane[0].MipLayout[0].HeightElements == 1);
    SX_REQUIRE(Offset(*l, 0, 0, 8, 0) == 0x100);
    d1.ArraySize = 2;
    xg::ComputeTexture1DLayout(d1, l.get());
    SX_REQUIRE(l->SizeBytes == 0x10000 && l->Plane[0].Reserved10 == 0x8000);

    // A buffer is linear: one row, its own alignment, nothing swizzled.
    XG_BUFFER_DESC db{};
    db.Width = 1000;
    xg::ComputeBufferLayout(db, l.get());
    SX_REQUIRE(l->Dimension == 1 && l->SizeBytes == 1000);
    SX_REQUIRE(l->MipLevels == 1 && l->Planes == 1);
    SX_REQUIRE(l->BaseAlignmentBytes == 65536);
    SX_REQUIRE(l->Plane[0].MipLayout[0].PitchBytes == 1000);
    SX_REQUIRE(l->Plane[0].MipLayout[0].SwizzleMode == XG_SWIZZLE_MODE_LINEAR);
    SX_REQUIRE(!xg::IsAddressable(*l));

    // The layout queries answer the same numbers the free functions do.
    XG_RESOURCE_LAYOUT direct{};
    SX_REQUIRE(XGGetTexture2DLayout(nullptr, &direct) != 0);
    XG_TEXTURE2D_DESC d2 = DescMode(128, 128, 1, kRgba8, XG_SWIZZLE_MODE_64KB_S);
    SX_REQUIRE(XGGetTexture2DLayout(&d2, &direct) == 0);
    SX_REQUIRE(direct.SizeBytes == 0x10000);
    XG_TEXTURE3D_DESC d3b{};
    d3b.Width = 128;
    d3b.Height = 128;
    d3b.Depth = 4;
    d3b.MipLevels = 1;
    d3b.Format = kRgba8;
    d3b.SampleDesc.Count = 1;
    d3b.SwizzleMode = XG_SWIZZLE_MODE_64KB_S_T;
    SX_REQUIRE(XGGetTexture3DLayout(&d3b, &direct) == 0 && direct.SizeBytes == 0x40000);
    SX_REQUIRE(XGGetTexture1DLayout(&d1, &direct) == 0 && direct.SizeBytes == 0x10000);
    SX_REQUIRE(XGGetBufferLayout(&db, &direct) == 0 && direct.SizeBytes == 1000);

    // The 1D, volume and buffer computers answer through the same vtable.
    using LayoutFn = int32_t (BLACKWALL_XG_CALL*)(void*, void*);
    using SizeFn = uint64_t (BLACKWALL_XG_CALL*)(void*);
    using RefFn = uint32_t (BLACKWALL_XG_CALL*)(void*);
    void* computer = nullptr;
    SX_REQUIRE(XGCreateTexture1DComputer(&d1, &computer) == 0 && computer != nullptr);
    SX_REQUIRE(Slot<SizeFn>(computer, 3)(computer) == 0x10000);
    SX_REQUIRE(Slot<RefFn>(computer, 1)(computer) == 0);
    computer = nullptr;
    SX_REQUIRE(XGCreateTexture3DComputer(&d3b, &computer) == 0 && computer != nullptr);
    SX_REQUIRE(Slot<SizeFn>(computer, 3)(computer) == 0x40000);
    std::vector<uint8_t> out(sizeof(XG_RESOURCE_LAYOUT), 0xCD);
    SX_REQUIRE(Slot<LayoutFn>(computer, 2)(computer, out.data()) == 0);
    auto rd64 = [&](size_t off) { uint64_t v; std::memcpy(&v, out.data() + off, 8); return v; };
    SX_REQUIRE(rd64(0x00) == 0x40000);
    SX_REQUIRE(Slot<RefFn>(computer, 1)(computer) == 0);
    computer = nullptr;
    XG_BUFFER_DESC db2{};
    db2.Width = 4096;
    SX_REQUIRE(XGCreateBufferComputer(&db2, &computer) == 0 && computer != nullptr);
    SX_REQUIRE(Slot<SizeFn>(computer, 3)(computer) == 4096);
    SX_REQUIRE(Slot<RefFn>(computer, 1)(computer) == 0);

    // The shim's own mode choice is the one the runner records.
    SX_REQUIRE(xg::SuggestSwizzleMode(3, kRgba8, 128, 128, 1, 1, false, false) ==
               XG_SWIZZLE_MODE_4KB_S);
    SX_REQUIRE(xg::SuggestSwizzleMode(3, kRgba8, 128, 128, 1, 1, false, true) ==
               XG_SWIZZLE_MODE_64KB_R_X);
    SX_REQUIRE(xg::SuggestSwizzleMode(3, 40, 128, 128, 1, 1, true, false) ==
               XG_SWIZZLE_MODE_64KB_Z_X);
    SX_REQUIRE(xg::IsSwizzleModeAddressed(XG_SWIZZLE_MODE_64KB_R_X, kBc1));
    SX_REQUIRE(xg::IsSwizzleModeAddressed(XG_SWIZZLE_MODE_4KB_S, kBc7));
    SX_REQUIRE(!xg::IsSwizzleModeAddressed(XG_SWIZZLE_MODE_4KB_R, kRgba8));
    SX_REQUIRE(!xg::IsSwizzleModeAddressed(XG_SWIZZLE_MODE_LINEAR, kRgba8));
}

// F71: the parallel detile. Every dirty subresource's rows are copied into
// its own staging range in one parallel walk, and the answer must be the one
// a sequential walk over the same requests gives.
void TestParallelDetile() {
    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();
    const XG_TEXTURE2D_DESC d = Desc(128, 64, 3, kRgba8, 2);
    xg::ComputeTexture2DLayout(d, l.get());
    SX_REQUIRE(xg::IsAddressable(*l));
    std::vector<uint8_t> memory(static_cast<size_t>(l->SizeBytes), 0);
    // One generation per subresource, written whole through the copy-in.
    for (uint32_t slice = 0; slice < d.ArraySize; ++slice) {
        for (uint32_t mip = 0; mip < l->MipLevels; ++mip) {
            const XG_MIPLEVEL_LAYOUT& m = l->Plane[0].MipLayout[mip];
            const uint32_t pitch = m.WidthElements * 4;
            std::vector<uint8_t> src(static_cast<size_t>(pitch) * m.HeightElements,
                                     static_cast<uint8_t>(slice * 10 + mip + 1));
            SX_REQUIRE(xg::CopyIntoSubresource(*l, memory.data(), mip, slice, src.data(), pitch));
        }
    }

    // One request per subresource, each with its own staging buffer, plus a
    // second request on the first subresource covering different rows - the
    // shape the upload path builds from merged dirty state.
    std::vector<xg::DirtyCopyRequest> requests;
    std::vector<std::vector<uint8_t>> staging;
    uint32_t tag = 0;
    for (uint32_t slice = 0; slice < d.ArraySize; ++slice) {
        for (uint32_t mip = 0; mip < l->MipLevels; ++mip) {
            const XG_MIPLEVEL_LAYOUT& m = l->Plane[0].MipLayout[mip];
            const uint32_t pitch = m.WidthElements * 4;
            staging.emplace_back(static_cast<size_t>(pitch) * m.HeightElements, uint8_t{0});
            xg::DirtyCopyRequest request;
            request.mip = mip;
            request.slice = slice;
            request.first_row = 0;
            request.row_count = m.HeightElements;
            request.dst = staging.back().data();
            request.dst_row_pitch = pitch;
            requests.push_back(request);
            ++tag;
        }
    }
    const size_t copied =
        xg::CopyRowsFromSubresourcesParallel(*l, memory.data(), requests.data(), requests.size());
    SX_REQUIRE(copied == requests.size());

    // The parallel answer equals the sequential one, request by request.
    size_t index = 0;
    for (uint32_t slice = 0; slice < d.ArraySize; ++slice) {
        for (uint32_t mip = 0; mip < l->MipLevels; ++mip, ++index) {
            const XG_MIPLEVEL_LAYOUT& m = l->Plane[0].MipLayout[mip];
            const uint32_t pitch = m.WidthElements * 4;
            std::vector<uint8_t> sequential(static_cast<size_t>(pitch) * m.HeightElements, 0);
            SX_REQUIRE(xg::CopyRowsFromSubresource(*l, memory.data(), mip, slice, 0,
                                                   m.HeightElements, sequential.data(), pitch));
            SX_REQUIRE(std::memcmp(staging[index].data(), sequential.data(),
                                   sequential.size()) == 0);
        }
    }

    // A malformed box is skipped and counted, never fatal for the rest.
    xg::DirtyCopyRequest bad = requests.front();
    bad.mip = 99;
    std::vector<uint8_t> scratch(64, 0);
    xg::DirtyCopyRequest pair[2] = {bad, requests.front()};
    SX_REQUIRE(xg::CopyRowsFromSubresourcesParallel(*l, memory.data(), pair, 2) == 1);
    SX_REQUIRE(xg::CopyRowsFromSubresourcesParallel(*l, memory.data(), nullptr, 0) == 0);
    (void)scratch;
}

// The 1D thin family: the 8x8 element micro-tile in Morton order, the tiles laid
// out a tile row at a time, and every level padded to whole 256-byte quanta.
void TestThin1DFamily() {
    const uint32_t thin = xg::kSwizzleMode1DThin;

    // The family has a selector of its own: it is not one of the console's
    // verified swizzle mode values, its block is the 256-byte level quantum,
    // and the formats it tiles are the five element sizes it is written for.
    for (uint32_t mode : {uint32_t{0}, uint32_t{1}, uint32_t{2}, uint32_t{3}, uint32_t{4},
                          uint32_t{5}, uint32_t{6}, uint32_t{7}, uint32_t{8}, uint32_t{9},
                          uint32_t{10}, uint32_t{11}, uint32_t{16}, uint32_t{17}, uint32_t{18},
                          uint32_t{19}, uint32_t{20}, uint32_t{21}, uint32_t{22}, uint32_t{23},
                          uint32_t{24}, uint32_t{25}, uint32_t{26}, uint32_t{27}}) {
        SX_REQUIRE(mode != thin);
    }
    SX_REQUIRE(xg::SwizzleBlockBytes(thin) == 256);
    SX_REQUIRE(xg::SwizzleBlockBytes(thin) == xg::kThin1DLevelAlignmentBytes);
    SX_REQUIRE(xg::kThin1DMicroTileEdge == 8);
    SX_REQUIRE(xg::IsSwizzleModeAddressed(thin, kRgba8));   // 4 bytes
    SX_REQUIRE(xg::IsSwizzleModeAddressed(thin, kR8));      // 1 byte
    SX_REQUIRE(xg::IsSwizzleModeAddressed(thin, 49));       // R8G8, 2 bytes
    SX_REQUIRE(xg::IsSwizzleModeAddressed(thin, 10));       // R16G16B16A16_FLOAT, 8 bytes
    SX_REQUIRE(xg::IsSwizzleModeAddressed(thin, kBc1));     // 8 bytes
    SX_REQUIRE(xg::IsSwizzleModeAddressed(thin, kBc3));     // 16 bytes
    SX_REQUIRE(!xg::IsSwizzleModeAddressed(thin, 6));       // 12 bytes: no thin tiling
    SX_REQUIRE(!xg::IsPipeXorMode(thin));

    // The Morton code, checked against a second implementation written here from
    // the geometry: the low bit of each coordinate takes a bit of the code, with
    // x in the even positions and y in the odd ones. The table is then what the
    // address checks below are compared with, never the function under test.
    uint32_t table[8][8] = {};
    for (uint32_t y = 0; y < 8; ++y) {
        for (uint32_t x = 0; x < 8; ++x) {
            const uint32_t sx = (x & 1u) | ((x & 2u) << 1) | ((x & 4u) << 2);
            const uint32_t sy = (y & 1u) | ((y & 2u) << 1) | ((y & 4u) << 2);
            table[y][x] = sx | (sy << 1);
            SX_REQUIRE(xg::Thin1DMortonIndex(x, y) == table[y][x]);
        }
    }
    SX_REQUIRE(table[0][0] == 0 && table[0][1] == 1 && table[1][0] == 2);
    SX_REQUIRE(table[1][1] == 3 && table[0][2] == 4 && table[0][4] == 16 && table[4][0] == 32);
    SX_REQUIRE(table[7][7] == 63);
    {
        bool seen[64] = {};
        for (uint32_t y = 0; y < 8; ++y) {
            for (uint32_t x = 0; x < 8; ++x) {
                SX_REQUIRE(!seen[table[y][x]]);
                seen[table[y][x]] = true;
            }
        }
    }
    // The code is six bits: coordinates past the micro-tile wrap modulo 8.
    SX_REQUIRE(xg::Thin1DMortonIndex(9, 10) == xg::Thin1DMortonIndex(1, 2));

    // Padded extent: height up to the micro-tile edge, width up to the edge and
    // then a micro-tile at a time until the byte size is a whole 256-byte quantum.
    struct ExtentCase {
        uint32_t w, h, bpe, pitch, ph;
    };
    const ExtentCase extents[] = {
        {1, 1, 4, 8, 8},         // 8x8x4 = 256
        {1, 1, 1, 32, 8},        // 32x8x1 = 256
        {1, 1, 2, 16, 8},        // 16x8x2 = 256
        {1, 1, 8, 8, 8},         // 8x8x8 = 512, two quanta already
        {1, 1, 16, 8, 8},        // 8x8x16 = 1024
        {3, 3, 4, 8, 8},         // 8x8x4 = 256
        {5, 5, 2, 16, 8},        // 8x8x2 = 128, one more micro-tile: 16x8x2 = 256
        {9, 1, 4, 16, 8},        // 16x8x4 = 512
        {100, 1, 4, 104, 8},     // 104x8x4 = 3328 = 13 quanta
        {1024, 1, 4, 1024, 8},   // 1024x8x4 = 32768
        {16, 16, 8, 16, 16},     // 16x16x8 = 2048
        {17, 17, 8, 24, 24},     // 24x24x8 = 4608 = 18 quanta
        {33, 33, 16, 40, 40},    // 40x40x16 = 25600 = 100 quanta
    };
    for (const ExtentCase& c : extents) {
        uint32_t pitch = 0, ph = 0;
        SX_REQUIRE(xg::Thin1DPaddedExtent(c.w, c.h, c.bpe, &pitch, &ph));
        SX_REQUIRE(pitch == c.pitch && ph == c.ph);
        SX_REQUIRE(pitch % 8 == 0 && ph % 8 == 0);
        SX_REQUIRE((static_cast<uint64_t>(pitch) * ph * c.bpe) % 256 == 0);
        SX_REQUIRE(pitch >= c.w && ph >= c.h);
    }
    {
        uint32_t pitch = 0, ph = 0;
        SX_REQUIRE(!xg::Thin1DPaddedExtent(0, 1, 4, &pitch, &ph));
        SX_REQUIRE(!xg::Thin1DPaddedExtent(1, 0, 4, &pitch, &ph));
        SX_REQUIRE(!xg::Thin1DPaddedExtent(1, 1, 12, &pitch, &ph));
        SX_REQUIRE(!xg::Thin1DPaddedExtent(1, 1, 3, &pitch, &ph));
        SX_REQUIRE(!xg::Thin1DPaddedExtent(1, 1, 4, nullptr, &ph));
        SX_REQUIRE(!xg::Thin1DPaddedExtent(1, 1, 4, &pitch, nullptr));
        uint64_t off = 0;
        SX_REQUIRE(!xg::Thin1DTiledOffset(0, 0, 8, 4, nullptr));
        SX_REQUIRE(!xg::Thin1DTiledOffset(0, 0, 0, 4, &off));
        SX_REQUIRE(!xg::Thin1DTiledOffset(0, 0, 12, 4, &off));
        SX_REQUIRE(!xg::Thin1DTiledOffset(0, 0, 8, 12, &off));
        SX_REQUIRE(!xg::Thin1DTiledOffset(8, 0, 8, 4, &off));
        uint32_t x = 0, y = 0;
        SX_REQUIRE(!xg::Thin1DLinearPosition(3, 8, 4, &x, &y));
        SX_REQUIRE(!xg::Thin1DLinearPosition(0, 8, 4, nullptr, &y));
        SX_REQUIRE(!xg::Thin1DLinearPosition(0, 10, 4, &x, &y));
    }

    // Linear -> tiled and tiled -> linear on known offsets of a pitch-16 level:
    // a 4-byte element's Morton code puts x bit 0 at address bit 2 and y bit 0
    // at address bit 3, and the next micro-tile in the row starts 64 elements on.
    {
        const uint64_t expected_4b[8] = {
            // (0,0), (1,0), (0,1), (2,0), (0,2), (4,0), (0,4), (7,7)
            0, 4, 8, 16, 32, 64, 128, 252};
        const uint32_t xs[8] = {0, 1, 0, 2, 0, 4, 0, 7};
        const uint32_t ys[8] = {0, 0, 1, 0, 2, 0, 4, 7};
        for (int i = 0; i < 8; ++i) {
            uint64_t off = ~0ull;
            SX_REQUIRE(xg::Thin1DTiledOffset(xs[i], ys[i], 16, 4, &off));
            SX_REQUIRE(off == expected_4b[i]);
            uint32_t x = 99, y = 99;
            SX_REQUIRE(xg::Thin1DLinearPosition(off, 16, 4, &x, &y));
            SX_REQUIRE(x == xs[i] && y == ys[i]);
        }
        uint64_t off = 0;
        SX_REQUIRE(xg::Thin1DTiledOffset(8, 0, 16, 4, &off) && off == 256);
        SX_REQUIRE(xg::Thin1DTiledOffset(9, 0, 16, 4, &off) && off == 260);
        SX_REQUIRE(xg::Thin1DTiledOffset(8, 1, 16, 4, &off) && off == 264);
        // Tile row 1 is two micro-tiles on: 2 * 64 elements * 4 bytes.
        SX_REQUIRE(xg::Thin1DTiledOffset(0, 8, 16, 4, &off) && off == 512);
        // Row neighbours differ in the element size's lowest address bit, column
        // neighbours in the next one up.
        for (uint32_t y = 0; y < 8; ++y) {
            for (uint32_t x = 0; x < 8; x += 2) {
                uint64_t a = 0, b = 0;
                SX_REQUIRE(xg::Thin1DTiledOffset(x, y, 16, 4, &a));
                SX_REQUIRE(xg::Thin1DTiledOffset(x + 1, y, 16, 4, &b));
                SX_REQUIRE(b - a == 4);
            }
        }
        for (uint32_t x = 0; x < 8; ++x) {
            for (uint32_t y = 0; y < 8; y += 2) {
                uint64_t a = 0, b = 0;
                SX_REQUIRE(xg::Thin1DTiledOffset(x, y, 16, 4, &a));
                SX_REQUIRE(xg::Thin1DTiledOffset(x, y + 1, 16, 4, &b));
                SX_REQUIRE(b - a == 8);
            }
        }
    }
    {
        // The same geometry at 16 bytes per element: the code starts at address
        // bit 4, so row neighbours differ by 16 and column neighbours by 32.
        uint64_t off = 0;
        SX_REQUIRE(xg::Thin1DTiledOffset(1, 0, 16, 16, &off) && off == 16);
        SX_REQUIRE(xg::Thin1DTiledOffset(0, 1, 16, 16, &off) && off == 32);
        SX_REQUIRE(xg::Thin1DTiledOffset(2, 0, 16, 16, &off) && off == 64);
        SX_REQUIRE(xg::Thin1DTiledOffset(4, 0, 16, 16, &off) && off == 256);
        SX_REQUIRE(xg::Thin1DTiledOffset(0, 4, 16, 16, &off) && off == 512);
        SX_REQUIRE(xg::Thin1DTiledOffset(7, 7, 16, 16, &off) && off == 1008);
        SX_REQUIRE(xg::Thin1DTiledOffset(0, 8, 16, 16, &off) && off == 2048);
    }

    // Bijection and full coverage of a small surface at 32-bit and BC element
    // sizes: every element position of the padded level maps to its own bytes
    // and every byte of the level is covered by exactly one element.
    for (uint32_t bpe : {uint32_t{4}, uint32_t{8}, uint32_t{16}}) {
        const uint32_t w = 20, h = 9;
        uint32_t pitch = 0, ph = 0;
        SX_REQUIRE(xg::Thin1DPaddedExtent(w, h, bpe, &pitch, &ph));
        const size_t bytes = static_cast<size_t>(pitch) * ph * bpe;
        std::vector<uint8_t> owner(bytes, 0);
        std::vector<uint8_t> slots(static_cast<size_t>(pitch) * ph, 0);
        for (uint32_t y = 0; y < ph; ++y) {
            for (uint32_t x = 0; x < pitch; ++x) {
                uint64_t off = ~0ull;
                SX_REQUIRE(xg::Thin1DTiledOffset(x, y, pitch, bpe, &off));
                SX_REQUIRE(off + bpe <= bytes);
                for (uint32_t b = 0; b < bpe; ++b) {
                    SX_REQUIRE(owner[off + b] == 0);
                    owner[off + b] = 1;
                }
                uint32_t lx = 0, ly = 0;
                SX_REQUIRE(xg::Thin1DLinearPosition(off, pitch, bpe, &lx, &ly));
                SX_REQUIRE(lx == x && ly == y);
                SX_REQUIRE(slots[off / bpe] == 0);
                slots[off / bpe] = 1;
            }
        }
        for (uint8_t slot : slots) SX_REQUIRE(slot == 1);
    }

    auto l = std::make_unique<XG_RESOURCE_LAYOUT>();

    // The layout's own address, for three element sizes, against the geometry
    // recomputed from the table built above rather than from the library.
    for (uint32_t format : {kRgba8, kBc1, kBc3}) {
        const uint32_t bpe = xg::FormatBytesPerElement(format);
        xg::ComputeTexture2DLayout(DescMode(40, 24, 1, format, thin), l.get());
        SX_REQUIRE(xg::IsAddressable(*l));
        const XG_MIPLEVEL_LAYOUT& m = l->Plane[0].MipLayout[0];
        SX_REQUIRE(m.SwizzleMode == thin && m.Reserved64 == 0);
        uint32_t pitch = 0, ph = 0;
        SX_REQUIRE(xg::Thin1DPaddedExtent(m.WidthElements, m.HeightElements, bpe, &pitch, &ph));
        SX_REQUIRE(m.PaddedWidthElements == pitch && m.PaddedHeightElements == ph);
        SX_REQUIRE(m.SizeBytes == static_cast<uint64_t>(pitch) * ph * bpe);
        SX_REQUIRE(m.PitchBytes == pitch * bpe);
        SX_REQUIRE(m.AlignmentBytes == 256 && l->BaseAlignmentBytes == 256);
        const uint32_t tiles_wide = pitch / 8;
        for (uint32_t y = 0; y < m.HeightElements; ++y) {
            for (uint32_t x = 0; x < m.WidthElements; ++x) {
                const uint64_t expected =
                    (static_cast<uint64_t>(y / 8) * tiles_wide + x / 8) * 64ull * bpe +
                    static_cast<uint64_t>(table[y % 8][x % 8]) * bpe;
                SX_REQUIRE(Offset(*l, 0, 0, x, y) == expected);
                uint64_t direct = 0;
                SX_REQUIRE(xg::Thin1DTiledOffset(x, y, pitch, bpe, &direct));
                SX_REQUIRE(direct == expected);
            }
        }
    }

    // A 1D resource in the family is addressable and is laid out by the
    // geometry: 100 elements wide pads to 104 across (104x8x4 = 3328 bytes, 13
    // quanta) and 8 down.
    XG_TEXTURE1D_DESC d1{};
    d1.Width = 100;
    d1.MipLevels = 1;
    d1.ArraySize = 1;
    d1.Format = kRgba8;
    d1.SwizzleMode = thin;
    xg::ComputeTexture1DLayout(d1, l.get());
    SX_REQUIRE(l->Dimension == 2 && l->Planes == 1 && xg::IsAddressable(*l));
    SX_REQUIRE(l->BaseAlignmentBytes == 256 && l->Plane[0].BaseAlignmentBytes == 256);
    SX_REQUIRE(xg::LayoutBlockBytes(*l) == 256);
    SX_REQUIRE(l->MipLevels == 1 && l->Plane[0].Reserved2C == 1 && l->Plane[0].Reserved30 == 0);
    {
        const XG_MIPLEVEL_LAYOUT& m = l->Plane[0].MipLayout[0];
        SX_REQUIRE(m.SwizzleMode == thin && m.Reserved64 == 0);
        SX_REQUIRE(m.WidthElements == 100 && m.HeightElements == 1);
        SX_REQUIRE(m.PaddedWidthElements == 104 && m.PaddedHeightElements == 8);
        SX_REQUIRE(m.PitchPixels == 104 && m.PitchBytes == 416);
        SX_REQUIRE(m.SizeBytes == 3328 && l->SizeBytes == 3328);
        SX_REQUIRE(m.AlignmentBytes == 256 && m.OffsetBytes == 0);
    }
    SX_REQUIRE(Offset(*l, 0, 0, 0, 0) == 0);
    SX_REQUIRE(Offset(*l, 0, 0, 1, 0) == 4);
    SX_REQUIRE(Offset(*l, 0, 0, 0, 1) == 8);
    SX_REQUIRE(Offset(*l, 0, 0, 2, 0) == 16);
    SX_REQUIRE(Offset(*l, 0, 0, 8, 0) == 256);
    SX_REQUIRE(Offset(*l, 0, 0, 99, 0) == (12ull * 64 + table[0][3]) * 4);
    // The copy path walks the same addresses: a row in, a row out.
    {
        std::vector<uint8_t> memory(static_cast<size_t>(l->SizeBytes), 0);
        std::vector<uint8_t> rows(400, 0);
        for (size_t i = 0; i < rows.size(); ++i) rows[i] = static_cast<uint8_t>(i * 5 + 3);
        SX_REQUIRE(xg::CopyIntoSubresource(*l, memory.data(), 0, 0, rows.data(), 400));
        std::vector<uint8_t> back(rows.size(), 0);
        SX_REQUIRE(xg::CopyFromSubresource(*l, memory.data(), 0, 0, back.data(), 400));
        SX_REQUIRE(std::memcmp(rows.data(), back.data(), rows.size()) == 0);
    }
    // Array slices repeat the level one 256-byte-aligned level apart.
    d1.ArraySize = 2;
    xg::ComputeTexture1DLayout(d1, l.get());
    SX_REQUIRE(l->SizeBytes == 6656 && l->Plane[0].Reserved10 == 3328);
    SX_REQUIRE(Offset(*l, 0, 1, 1, 0) == 3328 + 4);
    SX_REQUIRE(xg::IsAddressable(*l));

    // A 2D resource with levels in the family reports the same mip tail
    // boundary the other families do (Reserved2C names the first tail mip,
    // Reserved30 the count, Reserved64 marks the mip in the tail block), and
    // the mip that sits in the tail block is refused by the plain untile
    // equation exactly as theirs is.
    xg::ComputeTexture2DLayout(DescMode(64, 64, 7, kRgba8, thin), l.get());
    SX_REQUIRE(xg::IsAddressable(*l));
    const XG_PLANE_LAYOUT& p = l->Plane[0];
    SX_REQUIRE(p.Reserved2C == 6 && p.Reserved30 == 1);
    const uint64_t expected_offsets[7] = {6144, 2048, 1024, 768, 512, 256, 0};
    const uint64_t expected_sizes[7] = {16384, 4096, 1024, 256, 256, 256, 256};
    for (uint32_t m = 0; m < 7; ++m) {
        SX_REQUIRE(p.MipLayout[m].OffsetBytes == expected_offsets[m]);
        SX_REQUIRE(p.MipLayout[m].SizeBytes == expected_sizes[m]);
        SX_REQUIRE(p.MipLayout[m].OffsetBytes % 256 == 0);
        SX_REQUIRE(p.MipLayout[m].AlignmentBytes == 256);
        SX_REQUIRE(p.MipLayout[m].SwizzleMode == thin);
        SX_REQUIRE(p.MipLayout[m].Reserved64 == (m == 6 ? 1u : 0u));
    }
    SX_REQUIRE(p.Reserved10 == 22528 && l->SizeBytes == 22528);
    {
        xg::UntileParams params{};
        SX_REQUIRE(!xg::UntileParamsFor(*l, 6, 0, &params));
        SX_REQUIRE(params.block_bytes == 0);
        SX_REQUIRE(xg::UntileParamsFor(*l, 0, 0, &params));
        SX_REQUIRE(params.block_bytes == 256 && params.block_w == 8 && params.block_h == 8);
        SX_REQUIRE(params.pitch_blocks == 8 && params.block_bytes == 64 * 4);
        SX_REQUIRE(params.width_elements == 64 && params.height_elements == 64);
        SX_REQUIRE(params.bytes_per_element == 4);
        SX_REQUIRE(params.pattern_terms[0] == (2u << 8) && params.pattern_terms[1] == (2u << 8));
        SX_REQUIRE(params.pattern_terms[2] == ((0u << 8) | 0u));  // address bit 2: x bit 0
        SX_REQUIRE(params.pattern_terms[3] == ((1u << 8) | 0u));  // address bit 3: y bit 0
        SX_REQUIRE(params.pattern_terms[4] == ((0u << 8) | 1u));  // address bit 4: x bit 1
        SX_REQUIRE(params.pattern_terms[5] == ((1u << 8) | 1u));
        SX_REQUIRE(params.pattern_terms[6] == ((0u << 8) | 2u));
        SX_REQUIRE(params.pattern_terms[7] == ((1u << 8) | 2u));
    }
    {
        // The same boundary and the same refusal on a 4 KB family, as the
        // control: the first mip the layout packs into the tail block is
        // refused by the plain untile equation there too.
        xg::ComputeTexture2DLayout(DescMode(64, 64, 7, kRgba8, XG_SWIZZLE_MODE_4KB_S), l.get());
        const XG_PLANE_LAYOUT& c = l->Plane[0];
        SX_REQUIRE(c.Reserved30 >= 1 && c.Reserved2C < 7);
        SX_REQUIRE(c.MipLayout[c.Reserved2C].Reserved64 == 1);
        xg::UntileParams params{};
        SX_REQUIRE(!xg::UntileParamsFor(*l, c.Reserved2C, 0, &params));
    }

    // Every element of every subresource lands on its own bytes and copies back
    // the way it went in, at 4, 8 and 16 bytes and over mip chains and arrays.
    CheckDisjoint(DescMode(64, 64, 7, kRgba8, thin));
    RoundTrip(DescMode(64, 64, 7, kRgba8, thin));
    RoundTrip(DescMode(64, 64, 7, kRgba8, thin, 2));
    CheckDisjoint(DescMode(40, 24, 5, kBc1, thin, 2));
    RoundTrip(DescMode(40, 24, 5, kBc1, thin, 2));
    RoundTrip(DescMode(33, 17, 6, kBc3, thin));
    RoundTrip(DescMode(128, 64, 8, 49, thin));  // R8G8
    RoundTrip(DescMode(48, 80, 7, 10, thin));   // R16G16B16A16_FLOAT

    // No described resource shape suggests the thin family; the suggestion
    // table answers the same for every dimension as before.
    SX_REQUIRE(xg::SuggestSwizzleMode(2, kRgba8, 1024, 1, 1, 1, false, false) ==
               XG_SWIZZLE_MODE_4KB_S);
    SX_REQUIRE(xg::SuggestSwizzleMode(3, kRgba8, 64, 64, 1, 1, false, false) ==
               XG_SWIZZLE_MODE_4KB_S);
    SX_REQUIRE(xg::SuggestSwizzleMode(4, kRgba8, 64, 64, 8, 1, false, false) ==
               XG_SWIZZLE_MODE_4KB_S);
    SX_REQUIRE(xg::SuggestSwizzleMode(3, kRgba8, 64, 64, 1, 1, false, true) ==
               XG_SWIZZLE_MODE_64KB_R_X);
}

}  // namespace

int main() {
    TestSingleMip();
    TestMipChain();
    TestRoundTrip();
    TestComputer();
    Test64KBlocks();
    Test64KMipTail();
    Test64KRoundTrip();
    TestVolumes1DAndBuffers();
    TestVolumeMultiMipSizesAndSlices();
    TestPipeXor();
    TestThin1DFamily();
    TestParallelDetile();
    std::printf("test_xg_layout: OK\n");
    return 0;
}
