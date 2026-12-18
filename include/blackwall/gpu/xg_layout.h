// Blackwall - Xbox texture memory layout (swizzled texel addressing).
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Titles can write cooked texel data directly into a texture's memory, so the
// layout reported by xg_xs and the addressing used to read that memory back
// must agree with the console's. Texel addressing is implemented for the console
// swizzle families the RDNA2 hardware carries: the 256-byte, 4 KB and 64 KB
// blocks, in the standard, display, Z-order and render variants, including the
// 64 KB modes' mip tail and the depth pitch of a volume. Alongside them this
// library models the 1D thin family below, the 8x8 element micro-tile in Morton
// order laid out a tile row at a time. The console's verified XG_SWIZZLE_MODE
// values name no thin tiling, so the family is reached only through this
// library's own selector constant `kSwizzleMode1DThin`, documented below.
//
// The blocks of the families whose pattern is XOR-shaped by the GPU's pipe
// configuration (`64KB_*_X`) carry that configuration's block XOR as well: a
// block's position in its subresource decides which pipe and bank it lands in,
// so the same texel sits at a different byte under a different pipe count. The
// configuration is `SwizzlePipeConfig` below; the default is one pipe and one
// block of interleave, which is the arrangement this file modelled before the
// pipe bits were carried and the one a single-pipe GPU has.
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

// ---------------------------------------------------------------------------
// Pipe and bank configuration (the `_X` swizzle families)
// ---------------------------------------------------------------------------
//
// A `64KB_*_X` family's block pattern is the same inside a block as its standard
// sibling, and its blocks are not placed one after another: the GPU spreads them
// over its pipes and rotates the banks, so the block a linear block index lands
// in is a permutation of the subresource's blocks. `PipeXorBlock` is that
// permutation, and it is the equation this file states for the console's:
//
//   a pipe holds `pipe_interleave_blocks` consecutive blocks in a turn, so the
//   linear block index splits into a turn and a block inside it; the turns are
//   handed out round-robin over `pipes` slots, and each round's slot is XORed
//   with the round's own low bits (the pipe rotation). The bank a round belongs
//   to rotates the same way at `banks` granularity, which XORs the round's bank
//   index with the round-of-banks' low bits.
//
// The map is a permutation for every accepted configuration because each round's
// XOR partner is a constant: the blocks of one round exchange places among
// themselves and nothing else moves. One pipe and one bank are the identity, so
// the arrangement the earlier stages modelled is the default.

struct SwizzlePipeConfig {
    // The GPU's pipes: 1, 2, 4 or 8 (`GB_ADDR_CONFIG`'s NUM_PIPES plus one).
    uint32_t pipes = 1;
    // Blocks one pipe holds before the next pipe takes over: `GB_ADDR_CONFIG`'s
    // pipe interleave in blocks (256 bytes to 4 KB of interleave for a 64 KB
    // block).
    uint32_t pipe_interleave_blocks = 1;
    // The bank rotations: 1, 2 or 4.
    uint32_t banks = 1;
};

// True when `config` is a configuration this file's equation is written for.
bool IsValidSwizzlePipeConfig(const SwizzlePipeConfig& config);

// Sets the configuration every layout's texel addressing reads. A configuration
// `IsValidSwizzlePipeConfig` refuses is ignored, so a bad environment value
// cannot make a layout addressable in a way no test covers.
void SetSwizzlePipeConfig(const SwizzlePipeConfig& config);
SwizzlePipeConfig GetSwizzlePipeConfig();

// True for the four families whose block address carries the pipe bits:
// `64KB_Z_X`, `64KB_S_X`, `64KB_D_X` and `64KB_R_X`.
bool IsPipeXorMode(uint32_t swizzle_mode);

// The block a `_X` subresource's linear block index lands in under `config`.
// One pipe and one bank answer the index itself.
//
// `block_count` is how many blocks the subresource holds. The equation permutes
// whole super-groups of `pipes * banks * pipe_interleave_blocks` blocks, so a
// subresource that ends in a partial super-group keeps that tail's blocks where
// they are: no block is ever moved past the end of the subresource it belongs to.
uint64_t PipeXorBlock(uint64_t block_index, uint64_t block_count, const SwizzlePipeConfig& config);

// True when this layout's blocks are permuted by the pipe configuration: its mode
// is a `_X` family and the configuration in force is not the identity. A range of
// such a layout's memory cannot be narrowed to one row's blocks, so the dirty
// range resolution answers the whole subresource (see `DirtySubresources`).
bool LayoutCarriesPipeBits(const XG_RESOURCE_LAYOUT& layout);

// The block a swizzle mode is laid out in: 256, 4096 or 65536 bytes, and 0 for a
// mode this file does not know. The block is the console's own tiling unit and
// the unit a mode's in-block pattern spans. The 1D thin family answers 256, the
// byte quantum its levels are padded to and its mips aligned on; its tiling unit
// is the 8x8 element micro-tile, whose byte size is 64 times the element size.
uint32_t SwizzleBlockBytes(uint32_t swizzle_mode);
// True when texel addressing is implemented for this mode (a block pattern is
// known for it and for the format's element size).
bool IsSwizzleModeAddressed(uint32_t swizzle_mode, uint32_t dxgi_format);

// The swizzle mode the console picks for a resource with this description: a
// depth/stencil surface takes 64KB_Z_X, a render target 64KB_R_X, and anything
// else 4KB_S. `dimension` is a D3D12_RESOURCE_DIMENSION. No described resource
// shape is known to pick the 1D thin family, so no branch here returns
// `kSwizzleMode1DThin` and a thin layout is only built from a description that
// names the constant itself.
uint32_t SuggestSwizzleMode(uint32_t dimension, uint32_t format, uint32_t width, uint32_t height,
                            uint32_t depth_or_array, uint32_t sample_count, bool depth_stencil,
                            bool render_target);

// ---------------------------------------------------------------------------
// The 1D thin family
// ---------------------------------------------------------------------------
//
// A level in the 1D thin family is tiled in 8x8 element micro-tiles. The
// elements inside a micro-tile are in Morton order (the interleaved x and y bit
// code), and the micro-tiles are laid out a tile row at a time, left to right
// and then down, across the level's own padded pitch. A level pads its height up
// to the micro-tile edge, pads its width up to the edge and then a micro-tile at
// a time until the level's byte size is a whole number of 256-byte quanta, so
// every mip of the family starts on a 256-byte boundary. An element of a
// block-compressed format is a 4x4 texel block, as in every other family here.
// A block-compressed element is 8 or 16 bytes, so a micro-tile of one is 512 or
// 1024 bytes: the 256-byte quantum is the level's alignment and size unit, not
// the micro-tile's byte size.
//
// The console's verified XG_SWIZZLE_MODE values name no thin tiling, so this
// library has a selector of its own for the family. A description whose
// SwizzleMode is `kSwizzleMode1DThin` is laid out and addressed in the family;
// nothing in this tree selects it on a caller's behalf.
inline constexpr uint32_t kSwizzleMode1DThin = 0x100u | 28u;
// The edge of one 1D thin micro-tile, in elements.
inline constexpr uint32_t kThin1DMicroTileEdge = 8;
// The byte quantum a 1D thin level's padded size is rounded to, and the
// alignment every mip of the family starts on.
inline constexpr uint32_t kThin1DLevelAlignmentBytes = 256;

// The Morton position of element (x, y) inside its 8x8 micro-tile: a six-bit
// code with the x coordinate bits in the even positions and the y bits in the
// odd ones. Coordinates are taken modulo 8.
uint32_t Thin1DMortonIndex(uint32_t x, uint32_t y);

// The padded pitch and padded height, in elements, of a 1D thin level of
// `width_elements` x `height_elements` elements of `bytes_per_element` bytes.
// Answers false for a zero or oversized extent, or for an element size the
// family does not tile (it is written for 1, 2, 4, 8 and 16 bytes).
bool Thin1DPaddedExtent(uint32_t width_elements, uint32_t height_elements,
                        uint32_t bytes_per_element, uint32_t* pitch_elements,
                        uint32_t* padded_height_elements);

// Linear element -> tiled address: the byte offset of element (x, y) inside one
// 1D thin level whose padded pitch is `pitch_elements` elements and whose
// elements are `bytes_per_element` bytes. Answers false for an element size or
// pitch the family does not tile, or for an x outside the pitch.
bool Thin1DTiledOffset(uint32_t x, uint32_t y, uint32_t pitch_elements,
                       uint32_t bytes_per_element, uint64_t* offset);

// Tiled address -> linear element: the element (x, y) whose tiled bytes start at
// `offset` inside one 1D thin level. Answers false for an element size or pitch
// the family does not tile, or for an offset that is not a whole element.
bool Thin1DLinearPosition(uint64_t offset, uint32_t pitch_elements,
                          uint32_t bytes_per_element, uint32_t* x, uint32_t* y);

// The block size of a layout's own swizzle mode, which is the unit its tiles and
// its dirty byte ranges are counted in.
uint64_t LayoutBlockBytes(const XG_RESOURCE_LAYOUT& layout);

// Everything a texel-copy pass needs to place or read back one subresource's
// elements without the layout again: the addressing of `mip`/`slice` reduced to
// the numbers and the sixteen block-pattern terms a straight copy walks. It is
// what the GPU untile kernel reads, and what a caller needs to know whether the
// layout it holds is one the kernel covers.
//
// `UntileParamsFor` answers false, and fills nothing, when the subresource is
// not one the plain equation covers: the mode has no texel addressing, the mip
// sits in the tail block, or the pipe configuration in force permutes the
// blocks (a caller can fall back to `CopyIntoSubresource`, which covers those).
// A 1D thin subresource that is not a tail mip fits the same equation: its
// block is one 8x8 element micro-tile and its terms are the Morton bits.
struct UntileParams {
    uint64_t base = 0;        // the subresource's first byte in the resource
    uint32_t pitch_blocks = 0;   // padded width in blocks
    uint32_t block_w = 0;        // block width in elements
    uint32_t block_h = 0;        // block height in elements
    uint32_t origin_x = 0;       // the mip's position inside the tail block
    uint32_t origin_y = 0;
    uint32_t block_bytes = 0;    // the swizzle block's size (256, 4096, 65536)
    uint32_t width_elements = 0; // the mip's extent in elements
    uint32_t height_elements = 0;
    uint32_t bytes_per_element = 0;
    // The block pattern: term i carries `(axis << 8) | coordinate_bit`, with
    // axis 0 for the x coordinate, 1 for the y one and 2 for no coordinate (an
    // address bit no coordinate reaches). Address bit i of an element's byte
    // offset inside its block is the coordinate bit the term names.
    uint32_t pattern_terms[16] = {};
};
bool UntileParamsFor(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t slice,
                     UntileParams* out);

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

// F71: one subresource's rows to convert, the unit the parallel detile runs
// over. `dst` is the staging rows for this subresource alone, so two requests
// of one call never write the same byte - that disjointness is the caller's
// contract, and it is what makes the conversion safe to run in parallel.
struct DirtyCopyRequest {
    uint32_t mip = 0;
    uint32_t slice = 0;
    uint32_t first_row = 0;
    uint32_t row_count = 0;
    void* dst = nullptr;
    uint32_t dst_row_pitch = 0;
};

// Runs `CopyRowsFromSubresource` over every request at once. The requests
// write disjoint destinations, so the parallel walk orders nothing and shares
// nothing; the source layout and its bytes are read-only for the whole call.
// A request whose box is invalid is skipped and counted, not fatal: one
// malformed box must not stop the other subresources' bytes from reaching the
// staging buffer. Returns the number of requests copied.
size_t CopyRowsFromSubresourcesParallel(const XG_RESOURCE_LAYOUT& layout,
                                        const void* resource_base,
                                        const DirtyCopyRequest* requests, size_t count);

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
