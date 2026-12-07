// Blackwall — Xbox texture memory layout (swizzled texel addressing).
// SPDX-License-Identifier: GPL-3.0-or-later
#include "blackwall/gpu/xg_layout.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace blackwall::gpu::xg {
namespace {

constexpr uint32_t kMode4KbS = XG_SWIZZLE_MODE_4KB_S;
constexpr uint32_t kMode256BS = 1;
constexpr uint32_t kBlockBytes = 4096;
constexpr uint32_t kMaxMips = 15;

// Source of each offset bit inside a 4 KB block: 'x'/'y' and the coordinate bit.
struct BitSource {
    char axis;
    uint8_t bit;
};
struct BlockEquation {
    uint32_t bytes_per_element;
    BitSource bits[12];
};

constexpr BitSource N{0, 0};
#define SX_X(n) BitSource{'x', n}
#define SX_Y(n) BitSource{'y', n}
constexpr BlockEquation kEquations[] = {
    {1, {SX_X(0), SX_X(1), SX_X(2), SX_X(3), SX_Y(0), SX_Y(1), SX_Y(2), SX_Y(3), SX_Y(4), SX_X(4), SX_Y(5), SX_X(5)}},
    {2, {N, SX_X(0), SX_X(1), SX_X(2), SX_Y(0), SX_Y(1), SX_Y(2), SX_X(3), SX_Y(3), SX_X(4), SX_Y(4), SX_X(5)}},
    {4, {N, N, SX_X(0), SX_X(1), SX_Y(0), SX_Y(1), SX_Y(2), SX_X(2), SX_Y(3), SX_X(3), SX_Y(4), SX_X(4)}},
    {8, {N, N, N, SX_X(0), SX_Y(0), SX_Y(1), SX_X(1), SX_X(2), SX_Y(2), SX_X(3), SX_Y(3), SX_X(4)}},
    {16, {N, N, N, N, SX_Y(0), SX_Y(1), SX_X(0), SX_X(1), SX_Y(2), SX_X(2), SX_Y(3), SX_X(3)}},
};
#undef SX_X
#undef SX_Y

// Offsets of the mips packed into the tail block, in 256-byte units.
constexpr uint32_t kTailOffset256[8] = {8, 6, 5, 4, 3, 2, 1, 0};

const BlockEquation* FindEquation(uint32_t bytes_per_element) {
    for (const auto& eq : kEquations) {
        if (eq.bytes_per_element == bytes_per_element) return &eq;
    }
    return nullptr;
}

// Number of coordinate bits of `axis` among offset bits below `limit`.
uint32_t AxisBits(const BlockEquation& eq, char axis, uint32_t limit) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < limit && i < 12; ++i) {
        if (eq.bits[i].axis == axis) ++n;
    }
    return n;
}

uint32_t AxisOffset(const BlockEquation& eq, char axis, uint32_t coord) {
    uint32_t off = 0;
    for (uint32_t i = 0; i < 12; ++i) {
        if (eq.bits[i].axis == axis && ((coord >> eq.bits[i].bit) & 1u)) off |= 1u << i;
    }
    return off;
}

// Coordinate whose in-block offset is `offset`.
uint32_t AxisOrigin(const BlockEquation& eq, char axis, uint32_t offset) {
    uint32_t coord = 0;
    for (uint32_t i = 0; i < 12; ++i) {
        if (eq.bits[i].axis == axis && ((offset >> i) & 1u)) coord |= 1u << eq.bits[i].bit;
    }
    return coord;
}

uint32_t Log2(uint32_t v) {
    uint32_t n = 0;
    while ((1u << n) < v) ++n;
    return n;
}

uint32_t AlignUp32(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

uint32_t TailRegionBytes(uint32_t slot) { return slot == 0 ? 0x800u : (slot == 1 ? 0x200u : 0x100u); }

uint32_t BlockBytesForMode(uint32_t mode) {
    if (mode == 0) return 256;
    if (mode <= 3) return 256;
    if (mode <= 7 || (mode >= 20 && mode <= 23)) return 4096;
    return 65536;
}

struct MipView {
    const XG_MIPLEVEL_LAYOUT* ml = nullptr;
    const BlockEquation* eq = nullptr;
    uint32_t block_w = 0, block_h = 0;
    uint32_t origin_x = 0, origin_y = 0;  // position inside the tail block
    uint32_t pitch_blocks = 0;
    uint64_t base = 0;
};

bool ViewMip(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t slice, MipView* view) {
    if (!IsAddressable(layout) || mip >= layout.MipLevels || mip >= kMaxMips) return false;
    const XG_PLANE_LAYOUT& plane = layout.Plane[0];
    const XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[mip];
    if (slice >= std::max<uint32_t>(1, ml.DepthOrArraySize)) return false;
    const BlockEquation* eq = FindEquation(plane.BytesPerElement);
    view->ml = &ml;
    view->eq = eq;
    view->block_w = 1u << AxisBits(*eq, 'x', 12);
    view->block_h = 1u << AxisBits(*eq, 'y', 12);
    view->base = static_cast<uint64_t>(slice) * plane.Reserved10;
    if (ml.Reserved64) {
        const uint32_t in_block = static_cast<uint32_t>(ml.OffsetBytes) & (kBlockBytes - 1);
        view->origin_x = AxisOrigin(*eq, 'x', in_block);
        view->origin_y = AxisOrigin(*eq, 'y', in_block);
        view->pitch_blocks = 1;
        view->base += ml.OffsetBytes - in_block;
    } else {
        view->pitch_blocks = ml.PaddedWidthElements / view->block_w;
        view->base += ml.OffsetBytes;
    }
    return true;
}

uint64_t XOffset(const MipView& v, uint32_t x) {
    x += v.origin_x;
    return static_cast<uint64_t>(x / v.block_w) * kBlockBytes + AxisOffset(*v.eq, 'x', x % v.block_w);
}
uint64_t YOffset(const MipView& v, uint32_t y) {
    y += v.origin_y;
    return static_cast<uint64_t>(y / v.block_h) * v.pitch_blocks * kBlockBytes +
           AxisOffset(*v.eq, 'y', y % v.block_h);
}

// The byte range one row of a subresource touches, in whole 4 KB blocks. A row's
// elements are spread across every block the row crosses and land inside those
// blocks wherever the swizzle puts them, so the block is the finest unit a byte
// range can be resolved to without walking the row's texels one by one. The range
// is exactly the blocks the row crosses: erring inward would lose a write, and
// erring outward by a whole block would make a write to one block look like a
// write to the next one.
bool RowByteSpan(const MipView& v, uint32_t y, uint64_t* begin, uint64_t* end) {
    if (!begin || !end || y >= v.ml->HeightElements || v.ml->WidthElements == 0) return false;
    const uint32_t yy = y + v.origin_y;
    const uint64_t block_row = static_cast<uint64_t>(yy / v.block_h) * v.pitch_blocks * kBlockBytes;
    const uint64_t blocks_wide = (v.ml->WidthElements + v.block_w - 1) / v.block_w;
    *begin = v.base + block_row;
    *end = *begin + blocks_wide * kBlockBytes;
    return true;
}

}  // namespace

uint32_t FormatBytesPerElement(uint32_t dxgi_format) {
    // Bytes per pixel, or per 4x4 block for block-compressed formats.
    switch (dxgi_format) {
        case 1: case 2: case 3: case 4:
            return 16;  // R32G32B32A32
        case 5: case 6: case 7: case 8:
            return 12;  // R32G32B32
        case 9: case 10: case 11: case 12: case 13: case 14:
        case 15: case 16: case 17: case 18:
        case 19: case 20: case 21: case 22:
            return 8;  // R16G16B16A16, R32G32, R32G8X24
        case 48: case 49: case 50: case 51: case 52:
        case 53: case 54: case 55: case 56: case 57: case 58: case 59:
        case 85: case 86: case 115:
            return 2;  // R8G8, R16, B5G6R5, B5G5R5A1, B4G4R4A4
        case 60: case 61: case 62: case 63: case 64: case 65:
            return 1;  // R8, A8
        case 70: case 71: case 72:  // BC1
        case 79: case 80: case 81:  // BC4
            return 8;
        case 73: case 74: case 75:  // BC2
        case 76: case 77: case 78:  // BC3
        case 82: case 83: case 84:  // BC5
        case 94: case 95: case 96:  // BC6H
        case 97: case 98: case 99:  // BC7
            return 16;
        default:
            return 4;  // 32-bit formats (R8G8B8A8, B8G8R8A8, R10G10B10A2, R32, D24S8, ...)
    }
}

bool IsBlockCompressed(uint32_t dxgi_format) {
    return (dxgi_format >= 70 && dxgi_format <= 84) || (dxgi_format >= 94 && dxgi_format <= 99);
}

bool IsAddressable(const XG_RESOURCE_LAYOUT& layout) {
    if (layout.Planes != 1 || layout.MipLevels == 0 || layout.MipLevels > kMaxMips) return false;
    const XG_PLANE_LAYOUT& plane = layout.Plane[0];
    if (!FindEquation(plane.BytesPerElement)) return false;
    const uint32_t mode = plane.MipLayout[0].SwizzleMode;
    return mode == kMode4KbS || (plane.MipLayout[0].Reserved64 && mode == kMode256BS);
}

bool TexelElementOffset(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t slice,
                        uint32_t x, uint32_t y, uint64_t* offset) {
    MipView v;
    if (!offset || !ViewMip(layout, mip, slice, &v)) return false;
    *offset = v.base + XOffset(v, x) + YOffset(v, y);
    return true;
}

bool SubresourceRange(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t slice,
                      uint64_t* offset, uint64_t* size) {
    if (!offset || !size || layout.Planes != 1 || mip >= layout.MipLevels || mip >= kMaxMips) return false;
    const XG_PLANE_LAYOUT& plane = layout.Plane[0];
    const XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[mip];
    if (slice >= std::max<uint32_t>(1, ml.DepthOrArraySize)) return false;
    const uint64_t base = static_cast<uint64_t>(slice) * plane.Reserved10;
    if (ml.Reserved64) {
        *offset = base + (ml.OffsetBytes & ~static_cast<uint64_t>(kBlockBytes - 1));
        *size = kBlockBytes;
    } else {
        *offset = base + ml.OffsetBytes;
        *size = ml.SizeBytes;
    }
    return true;
}

bool CopyIntoSubresource(const XG_RESOURCE_LAYOUT& layout, void* resource_base, uint32_t mip,
                         uint32_t slice, const void* src, uint32_t src_row_pitch) {
    if (!resource_base || !src) return false;
    MipView v;
    if (!ViewMip(layout, mip, slice, &v)) return false;
    return CopyRowsIntoSubresource(layout, resource_base, mip, slice, 0, v.ml->HeightElements, src,
                                   src_row_pitch);
}

bool CopyFromSubresource(const XG_RESOURCE_LAYOUT& layout, const void* resource_base, uint32_t mip,
                         uint32_t slice, void* dst, uint32_t dst_row_pitch) {
    if (!resource_base || !dst) return false;
    MipView v;
    if (!ViewMip(layout, mip, slice, &v)) return false;
    return CopyRowsFromSubresource(layout, resource_base, mip, slice, 0, v.ml->HeightElements, dst,
                                   dst_row_pitch);
}

uint64_t BlockBytes() { return kBlockBytes; }

uint32_t ElementTexels(uint32_t dxgi_format) { return IsBlockCompressed(dxgi_format) ? 4u : 1u; }

bool ElementRowsTexelBox(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t first_row,
                         uint32_t row_count, uint32_t dxgi_format, TexelBox* out) {
    if (!out || layout.Planes != 1 || mip >= layout.MipLevels || mip >= kMaxMips) return false;
    const XG_MIPLEVEL_LAYOUT& ml = layout.Plane[0].MipLayout[mip];
    if (row_count == 0 || first_row >= ml.HeightElements) return false;
    const uint32_t element_row = std::min<uint32_t>(row_count, ml.HeightElements - first_row);
    // One element is a 4x4 block of a block-compressed format and one texel of
    // any other format, so the same arithmetic covers both.
    const uint32_t texels = ElementTexels(dxgi_format);
    out->left = 0;
    out->top = first_row * texels;
    out->front = 0;
    out->right = ml.WidthElements * texels;
    out->bottom = (first_row + element_row) * texels;
    out->back = 1;
    // A mip whose width or height is not a multiple of the block size pads its
    // last block row and column, and the padding is not part of the mip: a copy
    // box that named it would be copying texels the resource does not have.
    if (ml.ReservedWidth != 0 && out->right > ml.ReservedWidth) out->right = ml.ReservedWidth;
    if (ml.ReservedHeight != 0 && out->bottom > ml.ReservedHeight) out->bottom = ml.ReservedHeight;
    return out->right > out->left && out->bottom > out->top;
}

bool CopyRowsIntoSubresource(const XG_RESOURCE_LAYOUT& layout, void* resource_base, uint32_t mip,
                             uint32_t slice, uint32_t first_row, uint32_t row_count,
                             const void* src, uint32_t src_row_pitch) {
    // A box with no rows in it copies nothing, which is not an error: the caller
    // asked for the part of the subresource a clean range touches.
    if (row_count == 0) return true;
    if (!resource_base || !src) return false;
    MipView v;
    if (!ViewMip(layout, mip, slice, &v)) return false;
    const uint32_t h = v.ml->HeightElements;
    if (first_row >= h) return false;
    const uint32_t rows = std::min<uint32_t>(row_count, h - first_row);
    const uint32_t w = v.ml->WidthElements;
    const uint32_t bpe = layout.Plane[0].BytesPerElement;
    auto* dst = static_cast<uint8_t*>(resource_base);
    const auto* src_bytes = static_cast<const uint8_t*>(src);
    std::vector<uint64_t> xoff(w);
    for (uint32_t x = 0; x < w; ++x) xoff[x] = XOffset(v, x);
    for (uint32_t i = 0; i < rows; ++i) {
        const uint64_t row = v.base + YOffset(v, first_row + i);
        const uint8_t* srow =
            src_bytes + static_cast<uint64_t>(first_row + i) * src_row_pitch;
        for (uint32_t x = 0; x < w; ++x) {
            std::memcpy(dst + row + xoff[x], srow + static_cast<uint64_t>(x) * bpe, bpe);
        }
    }
    return true;
}

bool CopyRowsFromSubresource(const XG_RESOURCE_LAYOUT& layout, const void* resource_base,
                             uint32_t mip, uint32_t slice, uint32_t first_row,
                             uint32_t row_count, void* dst, uint32_t dst_row_pitch) {
    if (row_count == 0) return true;
    if (!resource_base || !dst) return false;
    MipView v;
    if (!ViewMip(layout, mip, slice, &v)) return false;
    const uint32_t h = v.ml->HeightElements;
    if (first_row >= h) return false;
    const uint32_t rows = std::min<uint32_t>(row_count, h - first_row);
    const uint32_t w = v.ml->WidthElements;
    const uint32_t bpe = layout.Plane[0].BytesPerElement;
    const auto* src_bytes = static_cast<const uint8_t*>(resource_base);
    auto* out = static_cast<uint8_t*>(dst);
    std::vector<uint64_t> xoff(w);
    for (uint32_t x = 0; x < w; ++x) xoff[x] = XOffset(v, x);
    for (uint32_t i = 0; i < rows; ++i) {
        const uint64_t row = v.base + YOffset(v, first_row + i);
        uint8_t* drow = out + static_cast<uint64_t>(first_row + i) * dst_row_pitch;
        for (uint32_t x = 0; x < w; ++x) {
            std::memcpy(drow + static_cast<uint64_t>(x) * bpe, src_bytes + row + xoff[x], bpe);
        }
    }
    return true;
}

bool DirtySubresources(const XG_RESOURCE_LAYOUT& layout, uint32_t mip_levels,
                       uint32_t array_size, uint64_t offset, uint64_t size,
                       std::vector<DirtySubresource>& out) {
    out.clear();
    if (size == 0) return true;
    if (!IsAddressable(layout) || layout.SizeBytes == 0) return false;
    if (offset >= layout.SizeBytes) return true;  // names no byte of the layout
    const uint64_t end = (offset + size < offset || offset + size > layout.SizeBytes)
                             ? layout.SizeBytes
                             : offset + size;
    const uint32_t mips = std::min<uint32_t>(mip_levels == 0 ? layout.MipLevels : mip_levels,
                                             layout.MipLevels);
    const uint32_t slices = std::max<uint32_t>(1, array_size == 0 ? 1 : array_size);
    for (uint32_t mip = 0; mip < mips; ++mip) {
        for (uint32_t slice = 0; slice < slices; ++slice) {
            uint64_t sr_offset = 0, sr_size = 0;
            if (!SubresourceRange(layout, mip, slice, &sr_offset, &sr_size) || sr_size == 0) continue;
            const uint64_t sr_end = sr_offset + sr_size;
            if (sr_end <= offset || end <= sr_offset) continue;
            MipView v;
            if (!ViewMip(layout, mip, slice, &v)) continue;
            DirtySubresource d;
            d.mip = mip;
            d.slice = slice;
            // The rows of the subresource the range reaches. A range that lands
            // in a subresource's padding rather than in one of its rows is
            // answered with the whole subresource: it is a box this layout
            // cannot name, and copying too much there is what keeps the write.
            const uint32_t h = v.ml->HeightElements;
            bool any_row = false;
            uint32_t first_row = 0;
            for (uint32_t y = 0; y < h; ++y) {
                uint64_t rb = 0, re = 0;
                if (!RowByteSpan(v, y, &rb, &re)) continue;
                if (re <= offset || end <= rb) continue;
                if (!any_row) {
                    first_row = y;
                    any_row = true;
                }
                d.row_count = y - first_row + 1;
            }
            if (!any_row) {
                first_row = 0;
                d.row_count = h;
            }
            d.first_row = first_row;
            if (d.row_count == 0) d.row_count = h;
            // The 4 KB blocks of the subresource the range reaches.
            const uint64_t tiles = std::max<uint64_t>(1, sr_size / kBlockBytes);
            const uint64_t local_begin = offset > sr_offset ? offset - sr_offset : 0;
            const uint64_t local_end = end < sr_end ? end - sr_offset : sr_size;
            uint64_t first_tile = local_begin / kBlockBytes;
            if (first_tile >= tiles) first_tile = tiles - 1;
            const uint64_t last_tile = (local_end + kBlockBytes - 1) / kBlockBytes;
            uint64_t tile_count = last_tile > first_tile ? last_tile - first_tile : 1;
            if (first_tile + tile_count > tiles) tile_count = tiles - first_tile;
            d.first_tile = first_tile;
            d.tile_count = tile_count;
            out.push_back(d);
        }
    }
    return true;
}

bool SubresourceTiles(const XG_RESOURCE_LAYOUT& layout, uint32_t mip_levels,
                      uint32_t array_size, std::vector<uint32_t>& out) {
    out.clear();
    if (!IsAddressable(layout) || layout.SizeBytes == 0) return false;
    const uint32_t mips = std::min<uint32_t>(mip_levels == 0 ? layout.MipLevels : mip_levels,
                                             layout.MipLevels);
    const uint32_t slices = std::max<uint32_t>(1, array_size == 0 ? 1 : array_size);
    for (uint32_t mip = 0; mip < mips; ++mip) {
        for (uint32_t slice = 0; slice < slices; ++slice) {
            uint64_t sr_offset = 0, sr_size = 0;
            if (!SubresourceRange(layout, mip, slice, &sr_offset, &sr_size) || sr_size == 0) {
                out.clear();
                return false;
            }
            out.push_back(static_cast<uint32_t>(std::max<uint64_t>(1, sr_size / kBlockBytes)));
        }
    }
    return !out.empty();
}

bool ResolveTileRegion(const SubresourceTiling* subresource_tiling, uint32_t subresource_count,
                       const TileCoordinate& start, const TileRegionSize& size, TileRegion* out) {
    if (!out || !subresource_tiling || subresource_count == 0) return false;
    out->first_tile = 0;
    out->tile_count = 0;
    if (start.subresource >= subresource_count) return false;
    // Only the first depth slice is addressed: the tile order of a Volume texture
    // is not the two-dimensional order this answers in.
    if (start.z != 0) return false;
    if (size.use_box) {
        if (size.width == 0 || size.height == 0 || size.depth == 0) return false;
        if (size.depth != 1) return false;
    } else if (size.num_tiles == 0) {
        return false;
    }
    uint64_t total = 0;
    for (uint32_t i = 0; i < subresource_count; ++i) total += subresource_tiling[i].tiles;
    if (total == 0 || total > 0xFFFFFFFFull) return false;
    const SubresourceTiling& sub = subresource_tiling[start.subresource];
    if (sub.tiles == 0 || sub.tiles_wide == 0 || sub.tiles_high == 0) return false;
    if (start.x >= sub.tiles_wide || start.y >= sub.tiles_high) return false;
    const uint32_t first = start.y * sub.tiles_wide + start.x;
    if (first >= sub.tiles) return false;
    uint32_t count = 0;
    if (size.use_box) {
        if (size.width > sub.tiles_wide - start.x || size.height > sub.tiles_high - start.y) {
            return false;
        }
        if (size.height != 0 && size.width > 0xFFFFFFFFu / size.height) return false;
        count = size.width * size.height;
    } else {
        count = size.num_tiles;
    }
    if (count == 0 || count > sub.tiles - first) return false;
    uint64_t first_tile = first;
    for (uint32_t i = 0; i < start.subresource; ++i) first_tile += subresource_tiling[i].tiles;
    if (first_tile + count > total) return false;
    out->first_tile = static_cast<uint32_t>(first_tile);
    out->tile_count = count;
    return true;
}

void ComputeTexture2DLayout(const XG_TEXTURE2D_DESC& desc, XG_RESOURCE_LAYOUT* out_ptr) {
    XG_RESOURCE_LAYOUT& out = *out_ptr;
    std::memset(&out, 0, sizeof(out));

    const uint32_t width = std::max<uint32_t>(1, desc.Width);
    const uint32_t height = std::max<uint32_t>(1, desc.Height);
    const uint32_t array_size = std::max<uint32_t>(1, desc.ArraySize);
    const uint32_t mips = std::clamp<uint32_t>(desc.MipLevels == 0 ? 1u : desc.MipLevels, 1u, kMaxMips);
    const uint32_t bpe = FormatBytesPerElement(desc.Format);
    const bool bc = IsBlockCompressed(desc.Format);
    const BlockEquation* eq = FindEquation(bpe);
    const bool swizzled = desc.SwizzleMode == kMode4KbS && eq != nullptr;

    // Block shape in elements. For modes without texel addressing only the
    // padding is modelled, with a near-square block of the mode's size.
    const uint32_t block_bytes = swizzled ? kBlockBytes : BlockBytesForMode(desc.SwizzleMode);
    uint32_t block_w = 0, block_h = 0;
    if (swizzled) {
        block_w = 1u << AxisBits(*eq, 'x', 12);
        block_h = 1u << AxisBits(*eq, 'y', 12);
    } else {
        const uint32_t elems_log2 = Log2(std::max<uint32_t>(1, block_bytes / std::max<uint32_t>(1, bpe)));
        block_w = 1u << ((elems_log2 + 1) / 2);
        block_h = 1u << (elems_log2 / 2);
    }

    out.Dimension = 3;  // D3D12_RESOURCE_DIMENSION_TEXTURE2D
    out.MipLevels = mips;
    out.Planes = 1;
    out.BaseAlignmentBytes = block_bytes;

    XG_PLANE_LAYOUT& plane = out.Plane[0];
    plane.Usage = 1;
    plane.BaseAlignmentBytes = block_bytes;
    plane.BytesPerElement = bpe;

    uint32_t we[kMaxMips], he[kMaxMips];
    uint32_t first_tail = mips;
    for (uint32_t m = 0; m < mips; ++m) {
        const uint32_t mw = std::max<uint32_t>(1, width >> m);
        const uint32_t mh = std::max<uint32_t>(1, height >> m);
        we[m] = bc ? std::max<uint32_t>(1, (mw + 3) / 4) : mw;
        he[m] = bc ? std::max<uint32_t>(1, (mh + 3) / 4) : mh;
        XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[m];
        ml.WidthElements = we[m];
        ml.HeightElements = he[m];
        ml.ReservedWidth = mw;
        ml.ReservedHeight = mh;
        ml.DepthOrArraySize = array_size;
        ml.PaddedDepthOrArraySize = array_size;
        ml.SampleCount = std::max<uint32_t>(1, desc.SampleDesc.Count);
        ml.Reserved60 = 1;
        // Mips that fit in half a block share one tail block (mipped textures only).
        // The test uses the top mip rounded up to a power of two.
        const uint32_t tw = std::max<uint32_t>(1, (1u << Log2(we[0])) >> m);
        const uint32_t th = std::max<uint32_t>(1, (1u << Log2(he[0])) >> m);
        if (swizzled && mips > 1 && first_tail == mips && tw <= block_w / 2 && th <= block_h) {
            first_tail = m;
        }
    }

    uint64_t offset = first_tail < mips ? block_bytes : 0;
    for (uint32_t i = first_tail; i-- > 0;) {
        XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[i];
        // Padding rounds the mip size up, while the reported size rounds down.
        ml.PaddedWidthElements = AlignUp32(std::max<uint32_t>(1, (we[0] + (1u << i) - 1) >> i), block_w);
        ml.PaddedHeightElements = AlignUp32(std::max<uint32_t>(1, (he[0] + (1u << i) - 1) >> i), block_h);
        ml.PitchPixels = ml.PaddedWidthElements * (bc ? 4u : 1u);
        ml.PitchBytes = ml.PaddedWidthElements * bpe;
        ml.AlignmentBytes = block_bytes;
        ml.SwizzleMode = desc.SwizzleMode;
        ml.SizeBytes = static_cast<uint64_t>(ml.PaddedWidthElements) * ml.PaddedHeightElements * bpe;
        ml.Slice2DSizeBytes = ml.SizeBytes;
        ml.OffsetBytes = offset;
        offset += ml.SizeBytes;
    }
    for (uint32_t m = first_tail; m < mips; ++m) {
        const uint32_t slot = std::min<uint32_t>(m - first_tail, 7);
        const uint32_t region = TailRegionBytes(slot);
        const uint32_t region_bits = Log2(region);
        XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[m];
        ml.PaddedWidthElements = 1u << AxisBits(*eq, 'x', region_bits);
        ml.PaddedHeightElements = 1u << AxisBits(*eq, 'y', region_bits);
        ml.PitchPixels = ml.PaddedWidthElements * (bc ? 4u : 1u);
        ml.PitchBytes = ml.PaddedWidthElements * bpe;
        ml.AlignmentBytes = 256;
        ml.SwizzleMode = kMode256BS;
        ml.SizeBytes = region;
        ml.Slice2DSizeBytes = region;
        ml.OffsetBytes = kTailOffset256[slot] * 256u;
        ml.Reserved64 = 1;
    }

    plane.Reserved10 = offset;  // one array slice
    plane.Reserved2C = first_tail;
    plane.Reserved30 = mips - first_tail;
    plane.SizeBytes = offset * array_size;
    out.SizeBytes = plane.SizeBytes;
}

}  // namespace blackwall::gpu::xg
