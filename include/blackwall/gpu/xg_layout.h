// Blackwall — Xbox texture memory layout (swizzled texel addressing).
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Titles can write cooked texel data directly into a texture's memory, so the
// layout reported by xg_xs and the addressing used to read that memory back
// must agree with the console's. Texel addressing is implemented for the console
// swizzle families the RDNA2 hardware carries: the 256-byte, 4 KB and 64 KB
// blocks, in the standard, display, Z-order and render variants, including the
// 64 KB modes' mip tail and the depth pitch of a volume.
//
// The blocks of the families whose pattern is XOR-shaped by the GPU's pipe
// configuration (`64KB_*_X`) are modelled in that configuration's one-pipe
// arrangement: the inside of a block is exact for it, and the pipe bits that a
// multi-pipe configuration XORs in from the neighbouring blocks are not carried.
#pragma once

#include <cstdint>
#include <vector>

#include "blackwall/gpu/xg_xs_abi.h"

namespace blackwall::gpu::xg {

uint32_t FormatBytesPerElement(uint32_t dxgi_format);
bool IsBlockCompressed(uint32_t dxgi_format);

// Fills `out` for a 2D texture (or 2D array). A mode this file addresses
// follows the console layout (block padding, mip tail, smallest mip first);
// every other mode gets a block-padded layout without texel addressing.
void ComputeTexture2DLayout(const XG_TEXTURE2D_DESC& desc, XG_RESOURCE_LAYOUT* out);
// The same for a 1D texture (or 1D array), whose surface is one element row.
void ComputeTexture1DLayout(const XG_TEXTURE1D_DESC& desc, XG_RESOURCE_LAYOUT* out);
// The same for a volume. A volume's depth slices are whole surfaces one mip
// chain apart, which is what `XG_PLANE_LAYOUT::Reserved10` reports.
void ComputeTexture3DLayout(const XG_TEXTURE3D_DESC& desc, XG_RESOURCE_LAYOUT* out);
// A buffer's layout: linear, one row, alignment only.
void ComputeBufferLayout(const XG_BUFFER_DESC& desc, XG_RESOURCE_LAYOUT* out);

// The block a swizzle mode is laid out in: 256, 4096 or 65536 bytes, and 0 for a
// mode this file does not know. The block is the console's own tiling unit and
// the unit a mode's in-block pattern spans.
uint32_t SwizzleBlockBytes(uint32_t swizzle_mode);
// True when texel addressing is implemented for this mode (a block pattern is
// known for it and for the format's element size).
bool IsSwizzleModeAddressed(uint32_t swizzle_mode, uint32_t dxgi_format);

// The swizzle mode the console picks for a resource with this description: a
// depth/stencil surface takes 64KB_Z_X, a render target 64KB_R_X, and anything
// else 4KB_S. `dimension` is a D3D12_RESOURCE_DIMENSION.
uint32_t SuggestSwizzleMode(uint32_t dimension, uint32_t format, uint32_t width, uint32_t height,
                            uint32_t depth_or_array, uint32_t sample_count, bool depth_stencil,
                            bool render_target);

// The block size of a layout's own swizzle mode, which is the unit its tiles and
// its dirty byte ranges are counted in.
uint64_t LayoutBlockBytes(const XG_RESOURCE_LAYOUT& layout);

// True when texel addressing is available for this layout.
bool IsAddressable(const XG_RESOURCE_LAYOUT& layout);

// Byte offset of element (x, y) of `mip` in array slice `slice`. Coordinates
// are in elements (4x4 blocks for block-compressed formats).
bool TexelElementOffset(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t slice,
                        uint32_t x, uint32_t y, uint64_t* offset);

// Memory range holding a subresource. Mips packed into the mip tail share
// one block, so their ranges are the same.
bool SubresourceRange(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t slice,
                      uint64_t* offset, uint64_t* size);

// Linear rows -> resource memory.
bool CopyIntoSubresource(const XG_RESOURCE_LAYOUT& layout, void* resource_base, uint32_t mip,
                         uint32_t slice, const void* src, uint32_t src_row_pitch);
// Resource memory -> linear rows.
bool CopyFromSubresource(const XG_RESOURCE_LAYOUT& layout, const void* resource_base, uint32_t mip,
                         uint32_t slice, void* dst, uint32_t dst_row_pitch);

// Linear rows -> resource memory, limited to the rows
// `[first_row, first_row + row_count)`. `src` is the subresource's linear rows
// from row zero, so the box keeps the row offsets it has in the image the title
// keeps, and a caller that holds a whole subresource's rows can copy any part of
// it without shifting them.
bool CopyRowsIntoSubresource(const XG_RESOURCE_LAYOUT& layout, void* resource_base, uint32_t mip,
                             uint32_t slice, uint32_t first_row, uint32_t row_count,
                             const void* src, uint32_t src_row_pitch);
// Resource memory -> linear rows, limited to the same box.
bool CopyRowsFromSubresource(const XG_RESOURCE_LAYOUT& layout, const void* resource_base,
                             uint32_t mip, uint32_t slice, uint32_t first_row,
                             uint32_t row_count, void* dst, uint32_t dst_row_pitch);

// The 4 KB block a texel sits in, and the size of one block of the layout's own
// swizzle mode. A block is what a tiled resource maps as one tile, so these are
// the units a tile mapping is counted in.
uint64_t BlockBytes();

// Texels one element of `dxgi_format` spans across and down: 4 for a
// block-compressed format, whose elements are 4x4 blocks, and 1 for a format
// whose elements are texels. A D3D12 copy box is stated in texels while a mip
// layout counts its rows and columns in elements, so a box built from the layout
// is scaled by this.
uint32_t ElementTexels(uint32_t dxgi_format);

// A box of a mip in texels, which is the unit D3D12 states a copy box in and the
// unit a copy's destination offsets are in.
struct TexelBox {
    uint32_t left = 0;
    uint32_t top = 0;
    uint32_t front = 0;
    uint32_t right = 0;
    uint32_t bottom = 0;
    uint32_t back = 1;
};

// The box `[first_row, first_row + row_count)` element rows of `mip` cover, in
// texels. The rows are the layout's own elements, so for a block-compressed
// format one row is a row of 4x4 blocks and the box it names is four texel rows
// tall: a caller that passed an element row straight into a copy box would
// upload a quarter of the rows the write names. The box stops at the mip's own
// width and height, which is where the padded block row and column of a mip that
// is not a multiple of the block size must not reach.
bool ElementRowsTexelBox(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t first_row,
                         uint32_t row_count, uint32_t dxgi_format, TexelBox* out);

// One subresource a dirty byte range of a texture's memory touches, and the part
// of it that lies inside the range.
//
// A title fills a texture's own memory in the console's layout, so the byte
// range the CPU wrote maps to a set of subresources and, inside each, to a box of
// rows and 4 KB blocks. Uploading exactly that box is what keeps a write to one
// mip from re-uploading every mip, and a write to the end of a slice from
// re-uploading the whole slice.
struct DirtySubresource {
    uint32_t mip = 0;
    uint32_t slice = 0;
    uint32_t first_row = 0;   // first row of the subresource inside the range
    uint32_t row_count = 0;   // rows of the subresource inside the range
    uint64_t first_tile = 0;  // the 4 KB block the range starts in, in the subresource
    uint64_t tile_count = 0;  // 4 KB blocks of the subresource the range touches
};

// The subresources `[offset, offset + size)` of the layout's memory touches, in
// mip order and then array-slice order. A range that names no byte of the layout
// is not an error and answers with nothing; a range that runs past the end is
// clamped to it, because the caller's number came from a page watch rather than
// from the title.
bool DirtySubresources(const XG_RESOURCE_LAYOUT& layout, uint32_t mip_levels,
                       uint32_t array_size, uint64_t offset, uint64_t size,
                       std::vector<DirtySubresource>& out);

// A region of a texture's tiles, in the resource's own tile order: subresource
// after subresource, and within a subresource row after row of tiles.
struct TileRegion {
    uint32_t first_tile = 0;
    uint32_t tile_count = 0;
};

// A tile coordinate and a tile region size, stated without the host's own
// header: a start tile inside a subresource, and either the box of tiles it
// names or the run of tiles from that start to the end of the subresource.
struct TileCoordinate {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t z = 0;
    uint32_t subresource = 0;
};
struct TileRegionSize {
    bool use_box = false;  // false: `num_tiles` tiles from the start
    uint32_t num_tiles = 1;
    uint32_t width = 1;  // tiles
    uint32_t height = 1;
    uint32_t depth = 1;
};

// The number of 4 KB tiles each subresource of a console texture is made of, in
// the subresource order the host reports: the console's own count, which is what
// a dirty byte range is resolved to.
bool SubresourceTiles(const XG_RESOURCE_LAYOUT& layout, uint32_t mip_levels,
                      uint32_t array_size, std::vector<uint32_t>& out);

// The tiles one subresource of a tiled resource is made of, in the shape the
// resource's device reports for it. A tile is the device's own unit, so this is
// not derived from the console's layout: the mapping a title declares is a
// statement about these tiles.
struct SubresourceTiling {
    uint32_t tiles_wide = 1;
    uint32_t tiles_high = 1;
    uint32_t tiles = 0;
};

// The tiles a region of a 2D texture (or a 2D array) names, resolved against the
// resource's own tiling, so that a region that runs past the end of a
// subresource, or names a subresource the resource does not have, is refused
// rather than turned into a mapping of somebody else's tiles.
//
// `subresource_tiling` is one entry per subresource and `subresource_count` is
// its length. A region of a Volume texture is refused: the tile order of one is
// not the two-dimensional order this answers in.
bool ResolveTileRegion(const SubresourceTiling* subresource_tiling, uint32_t subresource_count,
                       const TileCoordinate& start, const TileRegionSize& size, TileRegion* out);

}  // namespace blackwall::gpu::xg
