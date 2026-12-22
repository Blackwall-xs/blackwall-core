// Blackwall — Xbox texture memory layout (swizzled texel addressing).
// SPDX-License-Identifier: GPL-3.0-or-later
#include "blackwall/gpu/xg_layout.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <execution>
#include <numeric>
#include <vector>

namespace blackwall::gpu::xg {
namespace {

constexpr uint32_t kBlockBytes = 4096;
constexpr uint32_t kMaxMips = 15;
// A buffer has no block pattern of its own, so it is only ever aligned.
constexpr uint64_t kBufferAlignmentBytes = 65536;

// The pipe and bank configuration the `_X` families' block XOR reads. One pipe,
// one block of interleave and one bank are the identity, which is the
// arrangement this file modelled before the pipe bits were carried.
std::atomic<uint32_t> g_sPipeCounts{1};
std::atomic<uint32_t> g_sPipeInterleave{1};
std::atomic<uint32_t> g_sBankCounts{1};

// One address bit of a swizzle block. The console's block patterns are sets of
// bit equations: address bit `i` of a block carries the coordinate bit this
// entry names, and no other bit of the block carries it, so the byte offset of an
// element is the sum of the bits whose coordinate bit is set.
struct Term {
    uint8_t axis;  // kAxisX / kAxisY, or kAxisNone
    uint8_t bit;
};
constexpr uint8_t kAxisNone = 0xFF;
constexpr uint8_t kAxisX = 0;
constexpr uint8_t kAxisY = 1;
constexpr Term kNone{kAxisNone, 0};
constexpr Term xb(uint8_t bit) { return Term{kAxisX, bit}; }
constexpr Term yb(uint8_t bit) { return Term{kAxisY, bit}; }

// The block patterns in sections: the first eight address bits of a block, then
// the next four, then the last four. A row is selected per mode and per element
// size (1, 2, 4, 8 and 16 bytes), which is how the console's tables carry them.
constexpr Term kNibble01[][8] = {
    {xb(0), xb(1), xb(2), xb(3), yb(0), yb(1), yb(2), yb(3)},        // 0
    {kNone, xb(0), xb(1), xb(2), yb(0), yb(1), yb(2), xb(3)},        // 1
    {kNone, kNone, xb(0), xb(1), yb(0), yb(1), yb(2), xb(2)},        // 2
    {kNone, kNone, kNone, xb(0), yb(0), yb(1), xb(1), xb(2)},        // 3
    {kNone, kNone, kNone, kNone, yb(0), yb(1), xb(0), xb(1)},        // 4
    {xb(0), xb(1), xb(2), yb(1), yb(0), yb(2), xb(3), yb(3)},        // 5
    {kNone, kNone, kNone, xb(0), yb(0), xb(1), xb(2), yb(1)},        // 6
    {kNone, kNone, kNone, kNone, xb(0), yb(0), xb(1), yb(1)},        // 7
    {xb(0), yb(0), xb(1), yb(1), xb(2), yb(2), xb(3), yb(3)},        // 8
    {kNone, xb(0), yb(0), xb(1), yb(1), xb(2), yb(2), xb(3)},        // 9
    {kNone, kNone, xb(0), yb(0), xb(1), yb(1), xb(2), yb(2)},        // 10
    {kNone, kNone, kNone, xb(0), yb(0), xb(1), yb(1), xb(2)},        // 11
    {xb(0), yb(0), xb(1), yb(1), xb(2), yb(2), xb(3), yb(4)},        // 12
};
constexpr Term kNibble2[][4] = {
    {kNone, kNone, kNone, kNone},                                    // 0
    {yb(4), xb(4), yb(5), xb(5)},                                    // 1
    {yb(3), xb(4), yb(4), xb(5)},                                    // 2
    {yb(3), xb(3), yb(4), xb(4)},                                    // 3
    {yb(2), xb(3), yb(3), xb(4)},                                    // 4
    {yb(2), xb(2), yb(3), xb(3)},                                    // 5
};
constexpr Term kNibble3[][4] = {
    {kNone, kNone, kNone, kNone},                                    // 0
    {yb(6), xb(6), yb(7), xb(7)},                                    // 1
    {yb(5), xb(6), yb(6), xb(7)},                                    // 2
    {yb(5), xb(5), yb(6), xb(6)},                                    // 3
    {yb(4), xb(5), yb(5), xb(6)},                                    // 4
    {yb(4), xb(4), yb(5), xb(5)},                                    // 5
};

// The three sections one mode uses for one element size.
struct PatternRows {
    uint8_t nib01;
    uint8_t nib2;
    uint8_t nib3;
};

struct SwizzleModeInfo {
    uint32_t mode;
    uint32_t block_bytes;
    PatternRows rows[5];  // by log2(bytes per element)
};

// The modes whose block patterns this file carries. A mode the console reserves
// (the plain 64 KB Z/R families and the 4 KB Z/R families) has no entry.
constexpr SwizzleModeInfo kSwizzleModes[] = {
    {XG_SWIZZLE_MODE_256B_S, 256,
     {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {3, 0, 0}, {4, 0, 0}}},
    {XG_SWIZZLE_MODE_256B_D, 256,
     {{5, 0, 0}, {1, 0, 0}, {2, 0, 0}, {6, 0, 0}, {7, 0, 0}}},
    {XG_SWIZZLE_MODE_4KB_S, 4096,
     {{0, 1, 0}, {1, 2, 0}, {2, 3, 0}, {3, 4, 0}, {4, 5, 0}}},
    {XG_SWIZZLE_MODE_4KB_D, 4096,
     {{5, 1, 0}, {1, 2, 0}, {2, 3, 0}, {6, 4, 0}, {7, 5, 0}}},
    {XG_SWIZZLE_MODE_64KB_S, 65536,
     {{0, 1, 1}, {1, 2, 2}, {2, 3, 3}, {3, 4, 4}, {4, 5, 5}}},
    {XG_SWIZZLE_MODE_64KB_D, 65536,
     {{5, 1, 1}, {1, 2, 2}, {2, 3, 3}, {6, 4, 4}, {7, 5, 5}}},
    {XG_SWIZZLE_MODE_64KB_S_T, 65536,
     {{0, 1, 1}, {1, 2, 2}, {2, 3, 3}, {3, 4, 4}, {4, 5, 5}}},
    {XG_SWIZZLE_MODE_64KB_D_T, 65536,
     {{5, 1, 1}, {1, 2, 2}, {2, 3, 3}, {6, 4, 4}, {7, 5, 5}}},
    {XG_SWIZZLE_MODE_64KB_Z_X, 65536,
     {{8, 1, 1}, {9, 2, 2}, {10, 3, 3}, {11, 4, 4}, {7, 5, 5}}},
    {XG_SWIZZLE_MODE_64KB_S_X, 65536,
     {{0, 1, 1}, {1, 2, 2}, {2, 3, 3}, {3, 4, 4}, {4, 5, 5}}},
    {XG_SWIZZLE_MODE_64KB_D_X, 65536,
     {{5, 1, 1}, {1, 2, 2}, {2, 3, 3}, {6, 4, 4}, {7, 5, 5}}},
    {XG_SWIZZLE_MODE_64KB_R_X, 65536,
     {{5, 1, 1}, {1, 2, 2}, {2, 3, 3}, {6, 4, 4}, {7, 5, 5}}},
};

// One mode's block pattern: the block size, the coordinate bits it spans across
// and down, and the term each of its address bits carries.
struct BlockPattern {
    uint32_t bytes = 0;
    uint32_t bits = 0;
    uint32_t x_bits = 0;
    uint32_t y_bits = 0;
    Term terms[16] = {};
};

const SwizzleModeInfo* FindSwizzleMode(uint32_t mode) {
    for (const SwizzleModeInfo& info : kSwizzleModes) {
        if (info.mode == mode) return &info;
    }
    return nullptr;
}

uint32_t Log2(uint32_t v) {
    uint32_t n = 0;
    while ((1u << n) < v) ++n;
    return n;
}

uint32_t AlignUp32(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

// The element sizes the 1D thin family tiles: 1, 2, 4, 8 and 16 bytes, the same
// five the swizzle families' pattern tables carry. A 12-byte format has no thin
// tiling in this file.
bool IsThin1DElementSize(uint32_t bytes_per_element) {
    return bytes_per_element == 1 || bytes_per_element == 2 || bytes_per_element == 4 ||
           bytes_per_element == 8 || bytes_per_element == 16;
}

// The 1D thin family's micro-tile pattern: 8x8 elements in Morton order. The
// byte offset of an element inside its micro-tile is its Morton code times the
// element size, so the six code bits sit at the address bits above the element
// size's own log2: code bit 0 is x bit 0, bit 1 is y bit 0, bit 2 is x bit 1,
// and so on. The micro-tile's byte size is 64 times the element size.
bool Thin1DPatternFor(uint32_t bytes_per_element, BlockPattern* out) {
    if (!out || !IsThin1DElementSize(bytes_per_element)) return false;
    const uint32_t bpe_log2 = Log2(bytes_per_element);
    BlockPattern& pattern = *out;
    pattern = BlockPattern{};
    pattern.bytes = 64u * bytes_per_element;
    pattern.bits = 6u + bpe_log2;
    pattern.x_bits = 3;
    pattern.y_bits = 3;
    // A zeroed Term reads as x bit 0, so every address bit the family does not
    // carry a coordinate for is named plainly.
    for (uint32_t i = 0; i < 16; ++i) pattern.terms[i] = kNone;
    for (uint32_t k = 0; k < 6; ++k) {
        const Term term{static_cast<uint8_t>((k & 1u) != 0 ? kAxisY : kAxisX),
                        static_cast<uint8_t>(k / 2)};
        pattern.terms[bpe_log2 + k] = term;
    }
    return true;
}

bool PatternFor(uint32_t swizzle_mode, uint32_t bytes_per_element, BlockPattern* out) {
    if (!out || bytes_per_element == 0) return false;
    if (swizzle_mode == kSwizzleMode1DThin) return Thin1DPatternFor(bytes_per_element, out);
    const SwizzleModeInfo* info = FindSwizzleMode(swizzle_mode);
    if (!info) return false;
    const uint32_t bpe_log2 = Log2(bytes_per_element);
    if ((1u << bpe_log2) != bytes_per_element || bpe_log2 >= 5) return false;
    const PatternRows& rows = info->rows[bpe_log2];
    BlockPattern& pattern = *out;
    pattern.bytes = info->block_bytes;
    pattern.bits = Log2(info->block_bytes);
    uint32_t at = 0;
    for (uint32_t i = 0; i < 8; ++i) pattern.terms[at++] = kNibble01[rows.nib01][i];
    for (uint32_t i = 0; i < 4; ++i) pattern.terms[at++] = kNibble2[rows.nib2][i];
    for (uint32_t i = 0; i < 4; ++i) pattern.terms[at++] = kNibble3[rows.nib3][i];
    pattern.x_bits = 0;
    pattern.y_bits = 0;
    for (uint32_t i = 0; i < 16; ++i) {
        // A block pattern is a thin, two-dimensional shape: a term on any other
        // axis would be a volume whose depth is tiled inside a block, which no
        // mode here carries.
        if (pattern.terms[i].axis == kAxisNone) continue;
        if (pattern.terms[i].axis != kAxisX && pattern.terms[i].axis != kAxisY) {
            return false;
        }
        if (pattern.terms[i].axis == kAxisX) {
            ++pattern.x_bits;
        } else {
            ++pattern.y_bits;
        }
    }
    return pattern.x_bits != 0 || pattern.y_bits != 0;
}

// Number of coordinate bits of `axis` among the address bits below `limit`.
uint32_t AxisBits(const BlockPattern& pattern, uint8_t axis, uint32_t limit) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < limit && i < 16; ++i) {
        if (pattern.terms[i].axis == axis) ++n;
    }
    return n;
}

uint32_t AxisOffset(const BlockPattern& pattern, uint8_t axis, uint32_t coord) {
    uint32_t off = 0;
    for (uint32_t i = 0; i < 16; ++i) {
        if (pattern.terms[i].axis == axis && ((coord >> pattern.terms[i].bit) & 1u)) {
            off |= 1u << i;
        }
    }
    return off;
}

// Coordinate whose in-block offset is `offset`, for the bits below `limit`.
uint32_t AxisOrigin(const BlockPattern& pattern, uint8_t axis, uint64_t offset, uint32_t limit) {
    uint32_t coord = 0;
    for (uint32_t i = 0; i < limit && i < 16; ++i) {
        if (pattern.terms[i].axis == axis && ((offset >> i) & 1u)) {
            coord |= 1u << pattern.terms[i].bit;
        }
    }
    return coord;
}

uint32_t TailRegionBytes(uint32_t slot) { return slot == 0 ? 0x800u : (slot == 1 ? 0x200u : 0x100u); }

uint32_t BlockBytesForMode(uint32_t mode) {
    if (mode == kSwizzleMode1DThin) return kThin1DLevelAlignmentBytes;
    if (mode <= 3) return 256;
    if (mode <= 7 || (mode >= 20 && mode <= 23)) return 4096;
    return 65536;
}

// How many mip levels a mode's tail block holds: a block of `block_bytes` packs
// the smallest mips together, and the count follows the block size.
uint32_t MaxMipsInTail(uint32_t block_bytes) {
    const uint32_t bits = Log2(block_bytes);
    if (bits <= 9) return 1;
    if (bits <= 11) return 1 + (1u << (bits - 9));
    return bits - 4;
}

// Where the mip of tail slot `slot` starts inside the tail block. The slots are
// filled from the largest mip (the block's own top) downwards, and the pattern of
// offsets is the console's: the first levels sit on 4 KB granularity and the
// smallest ones on 256-byte granularity.
uint32_t TailMipOffset(uint32_t slot, uint32_t max_mips) {
    const uint32_t m = (max_mips > slot + 1) ? (max_mips - 1 - slot) : 0;
    return (m > 6) ? (16u << m) : (m << 8);
}

// The pipe and bank configuration in force, copied once per view so an address
// is computed against one configuration even if another thread sets one.
SwizzlePipeConfig CurrentPipeConfig() {
    SwizzlePipeConfig config;
    config.pipes = g_sPipeCounts.load(std::memory_order_relaxed);
    config.pipe_interleave_blocks = g_sPipeInterleave.load(std::memory_order_relaxed);
    config.banks = g_sBankCounts.load(std::memory_order_relaxed);
    return config;
}

bool IsIdentityPipeConfig(const SwizzlePipeConfig& config) {
    return config.pipes == 1 && config.pipe_interleave_blocks == 1 && config.banks == 1;
}

// The four families whose block address carries the pipe bits.
bool IsPipeXorFamily(uint32_t swizzle_mode) {
    return swizzle_mode == XG_SWIZZLE_MODE_64KB_Z_X || swizzle_mode == XG_SWIZZLE_MODE_64KB_S_X ||
           swizzle_mode == XG_SWIZZLE_MODE_64KB_D_X || swizzle_mode == XG_SWIZZLE_MODE_64KB_R_X;
}

// The pipe and bank equation itself. `block_count` bounds the permutation to the
// super-groups the subresource holds whole, so the tail keeps its own place.
uint64_t PipeXorBlockIndex(uint64_t block_index, uint64_t block_count,
                           const SwizzlePipeConfig& config) {
    const uint64_t interleave = config.pipe_interleave_blocks;
    const uint64_t pipes = config.pipes;
    const uint64_t banks = config.banks;
    if (pipes == 1 && banks == 1 && interleave == 1) return block_index;
    const uint64_t super_group = pipes * banks * interleave;
    if (block_count < super_group) return block_index;
    // Everything from the first partial super-group on is left where it is.
    if (block_index >= (block_count / super_group) * super_group) return block_index;
    const uint64_t turn = block_index / interleave;   // the turn of blocks it is in
    const uint64_t inside = block_index % interleave; // the block inside its turn
    const uint64_t slot = turn % pipes;               // the pipe the turn went to
    const uint64_t round = turn / pipes;              // the round of turns it is in
    const uint64_t bank = round % banks;              // the bank that round belongs to
    const uint64_t bank_round = round / banks;        // the rotation of banks
    // The bank rotation XORs a round's bank index with the rotation's own low
    // bits, and the pipe rotation XORs a turn's pipe slot with its round's.
    const uint64_t placed_round =
        bank_round * banks + (bank ^ (bank_round & (banks - 1)));
    const uint64_t placed_turn = placed_round * pipes + (slot ^ (placed_round & (pipes - 1)));
    return placed_turn * interleave + inside;
}

struct MipView {
    const XG_MIPLEVEL_LAYOUT* ml = nullptr;
    BlockPattern pattern;
    uint32_t block_w = 0, block_h = 0;
    uint32_t origin_x = 0, origin_y = 0;  // position inside the tail block
    uint32_t pitch_blocks = 0;
    uint64_t base = 0;
    // The mode's family carries the pipe bits and the configuration in force
    // permutes the blocks, so a block's address is not its own index.
    bool pipe_xor = false;
    uint64_t block_count = 0;  // blocks the subresource holds
    SwizzlePipeConfig config;
};

bool ViewMip(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t slice, MipView* view) {
    if (!IsAddressable(layout) || mip >= layout.MipLevels || mip >= kMaxMips) return false;
    const XG_PLANE_LAYOUT& plane = layout.Plane[0];
    const XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[mip];
    if (slice >= std::max<uint32_t>(1, ml.DepthOrArraySize)) return false;
    // A plane is laid out in one mode: its mips are all addressed by the mode's
    // block pattern, and a mip packed into the tail sits somewhere inside the
    // tail block of that same mode.
    uint32_t mode = plane.MipLayout[0].SwizzleMode;
    if (mode == XG_SWIZZLE_MODE_256B_S && plane.MipLayout[0].Reserved64) {
        // Every mip is in the tail block, so no mip carries the plane's own
        // family and the block the plane is aligned to names its size. The
        // standard pattern addresses it; a display, Z-order or render family
        // whose smallest mip is also its largest is not told apart here.
        mode = plane.BaseAlignmentBytes >= 65536   ? XG_SWIZZLE_MODE_64KB_S
               : plane.BaseAlignmentBytes >= 4096 ? XG_SWIZZLE_MODE_4KB_S
                                                  : XG_SWIZZLE_MODE_256B_S;
    }
    if (!PatternFor(mode, plane.BytesPerElement, &view->pattern)) return false;
    view->ml = &ml;
    view->config = CurrentPipeConfig();
    view->block_count = ml.SizeBytes / view->pattern.bytes;
    view->pipe_xor = IsPipeXorFamily(mode) && !IsIdentityPipeConfig(view->config) &&
                     !ml.Reserved64 && view->block_count != 0;
    view->block_w = 1u << view->pattern.x_bits;
    view->block_h = 1u << view->pattern.y_bits;
    const uint64_t slice_stride =
        layout.Dimension == 4 ? ml.Slice2DSizeBytes : plane.Reserved10;
    view->base = static_cast<uint64_t>(slice) * slice_stride;
    if (ml.Reserved64) {
        const uint64_t block_mask = static_cast<uint64_t>(view->pattern.bytes) - 1;
        const uint64_t in_block = ml.OffsetBytes & block_mask;
        view->origin_x = AxisOrigin(view->pattern, kAxisX, in_block, view->pattern.bits);
        view->origin_y = AxisOrigin(view->pattern, kAxisY, in_block, view->pattern.bits);
        view->pitch_blocks = 1;
        view->base += ml.OffsetBytes - in_block;
    } else {
        view->pitch_blocks = ml.PaddedWidthElements / view->block_w;
        view->base += ml.OffsetBytes;
    }
    return true;
}

// The byte a block of the subresource starts at. Without the pipe bits a block
// follows the one before it; with them the block's linear index is permuted over
// the subresource's blocks, so the block is wherever the equation puts it.
uint64_t BlockOffset(const MipView& v, uint64_t x_block, uint64_t y_block) {
    const uint64_t index = y_block * v.pitch_blocks + x_block;
    const uint64_t block =
        v.pipe_xor ? PipeXorBlockIndex(index, v.block_count, v.config) : index;
    return block * v.pattern.bytes;
}

// The byte a texel of the subresource starts at, in the layout's own memory.
uint64_t ElementAddress(const MipView& v, uint32_t x, uint32_t y) {
    const uint32_t xx = x + v.origin_x;
    const uint32_t yy = y + v.origin_y;
    return v.base + BlockOffset(v, xx / v.block_w, yy / v.block_h) +
           AxisOffset(v.pattern, kAxisX, xx % v.block_w) +
           AxisOffset(v.pattern, kAxisY, yy % v.block_h);
}

// Issue #1018: how many consecutive elements of a row are contiguous in memory
// inside one block row. The fast copy paths move that many bytes with one
// memcpy instead of a call per element; 1 means the swizzle offers no run.
uint32_t ContiguousRowChunk(const MipView& v, uint32_t bpe) {
    if (v.origin_x != 0) return 1;
    const uint32_t bpe_log2 = Log2(bpe);
    if ((1u << bpe_log2) != bpe) return 1;
    for (uint32_t bit = 0; bit < bpe_log2; ++bit) {
        if (v.pattern.terms[bit].axis != kAxisNone) return 1;
    }
    uint32_t chunk = 1;
    while (chunk < v.block_w) {
        const uint32_t bit = Log2(chunk);
        const uint32_t addr_bit = bpe_log2 + bit;
        if (addr_bit >= 16) break;
        const Term& term = v.pattern.terms[addr_bit];
        if (term.axis != kAxisX || term.bit != bit) break;
        chunk <<= 1;
    }
    return chunk;
}

// The byte range one row of a subresource touches, in whole blocks. A row's
// elements are spread across every block the row crosses and land inside those
// blocks wherever the swizzle puts them, so the block is the finest unit a byte
// range can be resolved to without walking the row's texels one by one. The range
// is exactly the blocks the row crosses: erring inward would lose a write, and
// erring outward by a whole block would make a write to one block look like a
// write to the next one.
//
// A subresource whose blocks the pipe configuration permutes has no such range:
// its rows' blocks are scattered over the whole subresource, so the span is the
// subresource itself and a caller cannot narrow it further. That is the precision
// the pipe bits cost, and it errs outward rather than losing a write.
bool RowByteSpan(const MipView& v, uint32_t y, uint64_t* begin, uint64_t* end) {
    if (!begin || !end || y >= v.ml->HeightElements || v.ml->WidthElements == 0) return false;
    if (v.pipe_xor) {
        *begin = v.base;
        *end = v.base + std::max<uint64_t>(v.pattern.bytes, v.ml->SizeBytes);
        return true;
    }
    const uint32_t yy = y + v.origin_y;
    const uint64_t block_row =
        static_cast<uint64_t>(yy / v.block_h) * v.pitch_blocks * v.pattern.bytes;
    const uint64_t blocks_wide = (v.ml->WidthElements + v.block_w - 1) / v.block_w;
    *begin = v.base + block_row;
    *end = *begin + blocks_wide * v.pattern.bytes;
    return true;
}

// The resource a layout describes, stated once so the four dimensions share one
// implementation of the block, padding and mip-tail rules.
struct TextureShape {
    uint32_t width = 1;
    uint32_t height = 1;
    uint32_t depth = 1;
    uint32_t array_size = 1;
    uint32_t mips = 1;
    uint32_t format = 0;
    uint32_t swizzle_mode = 0;
    uint32_t sample_count = 1;
    uint32_t dimension = 3;  // D3D12_RESOURCE_DIMENSION
    bool volume = false;
};

void ComputeTextureLayout(const TextureShape& shape, XG_RESOURCE_LAYOUT* out_ptr) {
    if (!out_ptr) return;
    XG_RESOURCE_LAYOUT& out = *out_ptr;
    std::memset(&out, 0, sizeof(out));

    const uint32_t width = std::max<uint32_t>(1, shape.width);
    const uint32_t height = std::max<uint32_t>(1, shape.height);
    const uint32_t depth = std::max<uint32_t>(1, shape.depth);
    const uint32_t array_size = std::max<uint32_t>(1, shape.array_size);
    const uint32_t slices = shape.volume ? depth : array_size;
    const uint32_t mips =
        std::clamp<uint32_t>(shape.mips == 0 ? 1u : shape.mips, 1u, kMaxMips);
    const uint32_t bpe = FormatBytesPerElement(shape.format);
    const bool bc = IsBlockCompressed(shape.format);

    BlockPattern pattern;
    const bool swizzled = PatternFor(shape.swizzle_mode, bpe, &pattern);
    // The 1D thin family lays its levels out in 256-byte quanta while its block
    // pattern spans an 8x8 element micro-tile, so the layout's block (the
    // alignment and tail unit) is the 256-byte quantum and not the pattern's
    // own byte size.
    const bool thin = swizzled && shape.swizzle_mode == kSwizzleMode1DThin;

    // Block shape in elements. For modes without texel addressing only the
    // padding is modelled, with a near-square block of the mode's size.
    const uint32_t block_bytes =
        swizzled ? (thin ? kThin1DLevelAlignmentBytes : pattern.bytes)
                 : BlockBytesForMode(shape.swizzle_mode);
    uint32_t block_w = 0, block_h = 0;
    if (swizzled) {
        block_w = 1u << pattern.x_bits;
        block_h = 1u << pattern.y_bits;
    } else {
        const uint32_t elems_log2 = Log2(std::max<uint32_t>(1, block_bytes / std::max<uint32_t>(1, bpe)));
        block_w = 1u << ((elems_log2 + 1) / 2);
        block_h = 1u << (elems_log2 / 2);
    }

    out.Dimension = shape.dimension;
    out.MipLevels = mips;
    out.Planes = 1;
    out.BaseAlignmentBytes = block_bytes;

    XG_PLANE_LAYOUT& plane = out.Plane[0];
    plane.Usage = 1;
    plane.BaseAlignmentBytes = block_bytes;
    plane.BytesPerElement = bpe;

    uint32_t we[kMaxMips], he[kMaxMips];
    uint32_t first_tail = mips;
    const uint32_t max_mips_in_tail = MaxMipsInTail(block_bytes);
    // The largest mip a tail block holds: the block's own width halved, which is
    // the console's rule for every swizzle family. A thin tail block is one
    // 256-byte quantum, which holds one micro-tile whole only at 4 bytes per
    // element, so the extent it can hold is the one its pattern spans inside
    // the quantum for this element size.
    uint32_t tail_dim_w = std::max<uint32_t>(1, block_w / 2);
    uint32_t tail_dim_h = block_h;
    if (thin) {
        const uint32_t quantum_bits = Log2(block_bytes);
        tail_dim_w = 1u << AxisBits(pattern, kAxisX, quantum_bits);
        tail_dim_h = 1u << AxisBits(pattern, kAxisY, quantum_bits);
    }
    for (uint32_t m = 0; m < mips; ++m) {
        const uint32_t mw = std::max<uint32_t>(1, width >> m);
        const uint32_t mh = std::max<uint32_t>(1, height >> m);
        const uint32_t md = std::max<uint32_t>(1, depth >> m);
        we[m] = bc ? std::max<uint32_t>(1, (mw + 3) / 4) : mw;
        he[m] = bc ? std::max<uint32_t>(1, (mh + 3) / 4) : mh;
        XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[m];
        ml.WidthElements = we[m];
        ml.HeightElements = he[m];
        ml.ReservedWidth = mw;
        ml.ReservedHeight = mh;
        ml.DepthOrArraySize = shape.volume ? md : array_size;
        ml.PaddedDepthOrArraySize = shape.volume ? md : array_size;
        ml.SampleCount = std::max<uint32_t>(1, shape.sample_count);
        ml.Reserved60 = 1;
        // Mips that fit in the tail block share it (mipped textures only). The
        // test uses the top mip rounded up to a power of two.
        const uint32_t tw = std::max<uint32_t>(1, (1u << Log2(we[0])) >> m);
        const uint32_t th = std::max<uint32_t>(1, (1u << Log2(he[0])) >> m);
        // A volume tail level is only packed once its depth has reached one:
        // a tail block holds one 2D slice, so a mip with more depth slices is
        // laid out as a normal mip with its own depth.
        const bool tail_depth_ok = !shape.volume || md == 1;
        if (swizzled && mips > 1 && first_tail == mips && tail_depth_ok &&
            tw <= tail_dim_w && th <= tail_dim_h && (mips - m) <= max_mips_in_tail) {
            first_tail = m;
        }
    }

    uint64_t offset = first_tail < mips ? block_bytes : 0;
    uint64_t slice_chain_offset = offset;
    for (uint32_t i = first_tail; i-- > 0;) {
        XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[i];
        // Padding rounds the mip size up, while the reported size rounds down.
        uint32_t padded_w =
            AlignUp32(std::max<uint32_t>(1, (we[0] + (1u << i) - 1) >> i), block_w);
        uint32_t padded_h =
            AlignUp32(std::max<uint32_t>(1, (he[0] + (1u << i) - 1) >> i), block_h);
        if (thin) {
            // The family's padding rule (height to the micro-tile edge, then the
            // pitch a micro-tile at a time until the level is a whole number of
            // 256-byte quanta) is stated once, in Thin1DPaddedExtent. The
            // accepted element sizes end the growth within four steps, and the
            // guard there cannot fire for a mip the pattern already admitted.
            uint32_t thin_pitch = padded_w;
            uint32_t thin_height = padded_h;
            if (Thin1DPaddedExtent(padded_w, padded_h, bpe, &thin_pitch, &thin_height)) {
                padded_w = thin_pitch;
                padded_h = thin_height;
            }
        }
        ml.PaddedWidthElements = padded_w;
        ml.PaddedHeightElements = padded_h;
        ml.PitchPixels = ml.PaddedWidthElements * (bc ? 4u : 1u);
        ml.PitchBytes = ml.PaddedWidthElements * bpe;
        ml.AlignmentBytes = block_bytes;
        ml.SwizzleMode = shape.swizzle_mode;
        const uint64_t slice_bytes =
            static_cast<uint64_t>(ml.PaddedWidthElements) * ml.PaddedHeightElements * bpe;
        const uint32_t mip_depth = shape.volume ? std::max<uint32_t>(1, depth >> i) : 1u;
        ml.Slice2DSizeBytes = slice_bytes;
        ml.SizeBytes = slice_bytes * mip_depth;
        ml.OffsetBytes = offset;
        offset += ml.SizeBytes;
        slice_chain_offset += slice_bytes;
    }
    const uint32_t tail_mips = mips - first_tail;
    for (uint32_t m = first_tail; m < mips; ++m) {
        const uint32_t slot = m - first_tail;
        // The slot offsets are the tail block's own packing, so they follow the
        // block's capacity and not the number of levels the title asked for.
        const uint32_t mip_offset = TailMipOffset(slot, max_mips_in_tail);
        const uint32_t region_end =
            slot == 0 ? block_bytes : TailMipOffset(slot - 1, max_mips_in_tail);
        const uint32_t region = region_end > mip_offset ? region_end - mip_offset
                                                        : TailRegionBytes(slot);
        const uint32_t region_bits = Log2(region);
        XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[m];
        ml.PaddedWidthElements = 1u << AxisBits(pattern, kAxisX, region_bits);
        ml.PaddedHeightElements = 1u << AxisBits(pattern, kAxisY, region_bits);
        ml.PitchPixels = ml.PaddedWidthElements * (bc ? 4u : 1u);
        ml.PitchBytes = ml.PaddedWidthElements * bpe;
        ml.AlignmentBytes = 256;
        // A thin tail level keeps the family's name; its bytes sit in the
        // family's first micro-tile, so the standard 256-byte pattern's name
        // would describe a pattern it is not addressed with.
        ml.SwizzleMode = thin ? shape.swizzle_mode : XG_SWIZZLE_MODE_256B_S;
        const uint32_t mip_depth = shape.volume ? std::max<uint32_t>(1, depth >> m) : 1u;
        ml.SizeBytes = static_cast<uint64_t>(region) * mip_depth;
        ml.Slice2DSizeBytes = region;
        ml.OffsetBytes = mip_offset;
        ml.Reserved64 = 1;
    }

    plane.Reserved10 = slice_chain_offset;  // one array slice (or one depth slice)
    plane.Reserved2C = first_tail;
    plane.Reserved30 = tail_mips;
    // A volume's mip sizes already include each mip's own depth slices; an
    // array repeats the mip chain for each array slice.
    plane.SizeBytes = shape.volume ? offset : offset * slices;
    out.SizeBytes = plane.SizeBytes;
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

uint32_t SwizzleBlockBytes(uint32_t swizzle_mode) {
    if (swizzle_mode == kSwizzleMode1DThin) return kThin1DLevelAlignmentBytes;
    const SwizzleModeInfo* info = FindSwizzleMode(swizzle_mode);
    return info ? info->block_bytes : 0;
}

bool IsSwizzleModeAddressed(uint32_t swizzle_mode, uint32_t dxgi_format) {
    BlockPattern pattern;
    return PatternFor(swizzle_mode, FormatBytesPerElement(dxgi_format), &pattern);
}

uint32_t SuggestSwizzleMode(uint32_t dimension, uint32_t format, uint32_t width, uint32_t height,
                            uint32_t depth_or_array, uint32_t sample_count, bool depth_stencil,
                            bool render_target) {
    (void)dimension;
    (void)format;
    (void)width;
    (void)height;
    (void)depth_or_array;
    (void)sample_count;
    if (depth_stencil) return XG_SWIZZLE_MODE_64KB_Z_X;
    if (render_target) return XG_SWIZZLE_MODE_64KB_R_X;
    // A sampled or copy-only texture is 4KB_S, the mode the titles here were
    // given for one. The console's choice for a volume is one of the 64 KB
    // `_T` modes and is not made here. No described resource shape is known to
    // pick the 1D thin family, so no branch here returns `kSwizzleMode1DThin`.
    return XG_SWIZZLE_MODE_4KB_S;
}

uint64_t LayoutBlockBytes(const XG_RESOURCE_LAYOUT& layout) {
    if (layout.Planes != 1) return kBlockBytes;
    const uint32_t mode = layout.Plane[0].MipLayout[0].SwizzleMode;
    const uint32_t bytes = SwizzleBlockBytes(mode);
    return bytes != 0 ? bytes : BlockBytesForMode(mode);
}

bool IsAddressable(const XG_RESOURCE_LAYOUT& layout) {
    if (layout.Planes != 1 || layout.MipLevels == 0 || layout.MipLevels > kMaxMips) return false;
    const XG_PLANE_LAYOUT& plane = layout.Plane[0];
    BlockPattern pattern;
    return PatternFor(plane.MipLayout[0].SwizzleMode, plane.BytesPerElement, &pattern);
}

uint32_t Thin1DMortonIndex(uint32_t x, uint32_t y) {
    uint32_t code = 0;
    for (uint32_t bit = 0; bit < 3; ++bit) {
        code |= ((x >> bit) & 1u) << (2 * bit);
        code |= ((y >> bit) & 1u) << (2 * bit + 1);
    }
    return code;
}

bool Thin1DPaddedExtent(uint32_t width_elements, uint32_t height_elements,
                        uint32_t bytes_per_element, uint32_t* pitch_elements,
                        uint32_t* padded_height_elements) {
    if (!pitch_elements || !padded_height_elements) return false;
    if (width_elements == 0 || height_elements == 0) return false;
    // Extents past this bound would overflow the padded pitch; no console
    // texture reaches it.
    if (width_elements > 0x40000000u || height_elements > 0x40000000u) return false;
    if (!IsThin1DElementSize(bytes_per_element)) return false;
    const uint32_t padded_h = AlignUp32(height_elements, kThin1DMicroTileEdge);
    uint32_t padded_w = AlignUp32(width_elements, kThin1DMicroTileEdge);
    // Grow the pitch a micro-tile at a time until the level's byte size is a
    // whole number of 256-byte quanta. The accepted element sizes end this
    // within four steps; the bound is a guard, not an expected path.
    for (uint32_t step = 0; step <= kThin1DMicroTileEdge &&
                             (static_cast<uint64_t>(padded_w) * padded_h * bytes_per_element) %
                                     kThin1DLevelAlignmentBytes !=
                                 0;
         ++step) {
        if (step == kThin1DMicroTileEdge) return false;
        padded_w += kThin1DMicroTileEdge;
    }
    *pitch_elements = padded_w;
    *padded_height_elements = padded_h;
    return true;
}

bool Thin1DTiledOffset(uint32_t x, uint32_t y, uint32_t pitch_elements,
                       uint32_t bytes_per_element, uint64_t* offset) {
    if (!offset || !IsThin1DElementSize(bytes_per_element)) return false;
    if (pitch_elements == 0 || pitch_elements % kThin1DMicroTileEdge != 0) return false;
    if (x >= pitch_elements) return false;
    const uint64_t tiles_wide = pitch_elements / kThin1DMicroTileEdge;
    const uint64_t tile_row = y / kThin1DMicroTileEdge;
    const uint64_t tile_index = tile_row * tiles_wide + x / kThin1DMicroTileEdge;
    const uint64_t code = Thin1DMortonIndex(x % kThin1DMicroTileEdge, y % kThin1DMicroTileEdge);
    *offset = (tile_index * 64u + code) * bytes_per_element;
    return true;
}

bool Thin1DLinearPosition(uint64_t offset, uint32_t pitch_elements,
                          uint32_t bytes_per_element, uint32_t* x, uint32_t* y) {
    if (!x || !y || !IsThin1DElementSize(bytes_per_element)) return false;
    if (pitch_elements == 0 || pitch_elements % kThin1DMicroTileEdge != 0) return false;
    if (offset % bytes_per_element != 0) return false;
    const uint64_t element = offset / bytes_per_element;
    const uint64_t code = element % 64u;
    const uint64_t tile = element / 64u;
    const uint64_t tiles_wide = pitch_elements / kThin1DMicroTileEdge;
    uint32_t local_x = 0, local_y = 0;
    for (uint32_t bit = 0; bit < 3; ++bit) {
        local_x |= static_cast<uint32_t>((code >> (2 * bit)) & 1u) << bit;
        local_y |= static_cast<uint32_t>((code >> (2 * bit + 1)) & 1u) << bit;
    }
    const uint64_t px = (tile % tiles_wide) * kThin1DMicroTileEdge + local_x;
    const uint64_t py = (tile / tiles_wide) * kThin1DMicroTileEdge + local_y;
    if (px > 0xFFFFFFFFull || py > 0xFFFFFFFFull) return false;
    *x = static_cast<uint32_t>(px);
    *y = static_cast<uint32_t>(py);
    return true;
}

bool TexelElementOffset(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t slice,
                        uint32_t x, uint32_t y, uint64_t* offset) {
    MipView v;
    if (!offset || !ViewMip(layout, mip, slice, &v)) return false;
    *offset = ElementAddress(v, x, y);
    return true;
}

bool IsValidSwizzlePipeConfig(const SwizzlePipeConfig& config) {
    const bool pipes = config.pipes == 1 || config.pipes == 2 || config.pipes == 4 ||
                       config.pipes == 8;
    const bool banks = config.banks == 1 || config.banks == 2 || config.banks == 4;
    const bool interleave = config.pipe_interleave_blocks >= 1 &&
                            config.pipe_interleave_blocks <= 16 &&
                            (config.pipe_interleave_blocks &
                             (config.pipe_interleave_blocks - 1)) == 0;
    return pipes && banks && interleave;
}

void SetSwizzlePipeConfig(const SwizzlePipeConfig& config) {
    if (!IsValidSwizzlePipeConfig(config)) return;
    g_sPipeCounts.store(config.pipes, std::memory_order_relaxed);
    g_sPipeInterleave.store(config.pipe_interleave_blocks, std::memory_order_relaxed);
    g_sBankCounts.store(config.banks, std::memory_order_relaxed);
}

SwizzlePipeConfig GetSwizzlePipeConfig() { return CurrentPipeConfig(); }

bool IsPipeXorMode(uint32_t swizzle_mode) { return IsPipeXorFamily(swizzle_mode); }

uint64_t PipeXorBlock(uint64_t block_index, uint64_t block_count,
                      const SwizzlePipeConfig& config) {
    if (!IsValidSwizzlePipeConfig(config)) return block_index;
    return PipeXorBlockIndex(block_index, block_count, config);
}

bool LayoutCarriesPipeBits(const XG_RESOURCE_LAYOUT& layout) {
    if (layout.Planes != 1 || layout.MipLevels == 0) return false;
    if (!IsPipeXorFamily(layout.Plane[0].MipLayout[0].SwizzleMode)) return false;
    return !IsIdentityPipeConfig(CurrentPipeConfig());
}

bool SubresourceRange(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t slice,
                      uint64_t* offset, uint64_t* size) {
    if (!offset || !size || layout.Planes != 1 || mip >= layout.MipLevels || mip >= kMaxMips) return false;
    const XG_PLANE_LAYOUT& plane = layout.Plane[0];
    const XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[mip];
    if (slice >= std::max<uint32_t>(1, ml.DepthOrArraySize)) return false;
    const uint64_t block = LayoutBlockBytes(layout);
    const uint64_t slice_stride =
        layout.Dimension == 4 ? ml.Slice2DSizeBytes : plane.Reserved10;
    const uint64_t base = static_cast<uint64_t>(slice) * slice_stride;
    if (ml.Reserved64) {
        *offset = base + (ml.OffsetBytes & ~(block - 1));
        *size = block;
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
    const uint32_t chunk = ContiguousRowChunk(v, bpe);
    const uint64_t chunk_bytes = static_cast<uint64_t>(chunk) * bpe;
    for (uint32_t i = 0; i < rows; ++i) {
        const uint32_t y = first_row + i;
        const uint8_t* srow = src_bytes + static_cast<uint64_t>(y) * src_row_pitch;
        uint32_t x = 0;
        if (chunk > 1) {
            for (; x + chunk <= w; x += chunk) {
                std::memcpy(dst + ElementAddress(v, x, y),
                            srow + static_cast<uint64_t>(x) * bpe, static_cast<size_t>(chunk_bytes));
            }
        }
        for (; x < w; ++x) {
            std::memcpy(dst + ElementAddress(v, x, y), srow + static_cast<uint64_t>(x) * bpe, bpe);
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
    const uint32_t chunk = ContiguousRowChunk(v, bpe);
    const uint64_t chunk_bytes = static_cast<uint64_t>(chunk) * bpe;
    for (uint32_t i = 0; i < rows; ++i) {
        const uint32_t y = first_row + i;
        uint8_t* drow = out + static_cast<uint64_t>(y) * dst_row_pitch;
        uint32_t x = 0;
        if (chunk > 1) {
            for (; x + chunk <= w; x += chunk) {
                std::memcpy(drow + static_cast<uint64_t>(x) * bpe,
                            src_bytes + ElementAddress(v, x, y),
                            static_cast<size_t>(chunk_bytes));
            }
        }
        for (; x < w; ++x) {
            std::memcpy(drow + static_cast<uint64_t>(x) * bpe,
                        src_bytes + ElementAddress(v, x, y), bpe);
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
    const uint64_t block = LayoutBlockBytes(layout);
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
            // The blocks of the subresource the range reaches.
            const uint64_t tiles = std::max<uint64_t>(1, sr_size / block);
            const uint64_t local_begin = offset > sr_offset ? offset - sr_offset : 0;
            const uint64_t local_end = end < sr_end ? end - sr_offset : sr_size;
            uint64_t first_tile = local_begin / block;
            if (first_tile >= tiles) first_tile = tiles - 1;
            const uint64_t last_tile = (local_end + block - 1) / block;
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
    const uint64_t block = LayoutBlockBytes(layout);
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
            out.push_back(static_cast<uint32_t>(std::max<uint64_t>(1, sr_size / block)));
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

void ComputeTexture2DLayout(const XG_TEXTURE2D_DESC& desc, XG_RESOURCE_LAYOUT* out) {
    TextureShape shape;
    shape.width = desc.Width;
    shape.height = desc.Height;
    shape.array_size = desc.ArraySize;
    shape.mips = desc.MipLevels;
    shape.format = desc.Format;
    shape.swizzle_mode = desc.SwizzleMode;
    shape.sample_count = desc.SampleDesc.Count;
    shape.dimension = 3;  // D3D12_RESOURCE_DIMENSION_TEXTURE2D
    ComputeTextureLayout(shape, out);
}

void ComputeTexture1DLayout(const XG_TEXTURE1D_DESC& desc, XG_RESOURCE_LAYOUT* out) {
    TextureShape shape;
    shape.width = desc.Width;
    shape.height = 1;
    shape.array_size = desc.ArraySize;
    shape.mips = desc.MipLevels;
    shape.format = desc.Format;
    shape.swizzle_mode = desc.SwizzleMode;
    shape.dimension = 2;  // D3D12_RESOURCE_DIMENSION_TEXTURE1D
    ComputeTextureLayout(shape, out);
}

void ComputeTexture3DLayout(const XG_TEXTURE3D_DESC& desc, XG_RESOURCE_LAYOUT* out) {
    TextureShape shape;
    shape.width = desc.Width;
    shape.height = desc.Height;
    shape.depth = desc.Depth;
    shape.array_size = 1;
    shape.mips = desc.MipLevels;
    shape.format = desc.Format;
    shape.swizzle_mode = desc.SwizzleMode;
    shape.sample_count = desc.SampleDesc.Count;
    shape.dimension = 4;  // D3D12_RESOURCE_DIMENSION_TEXTURE3D
    shape.volume = true;
    ComputeTextureLayout(shape, out);
}

void ComputeBufferLayout(const XG_BUFFER_DESC& desc, XG_RESOURCE_LAYOUT* out_ptr) {
    if (!out_ptr) return;
    XG_RESOURCE_LAYOUT& out = *out_ptr;
    std::memset(&out, 0, sizeof(out));
    const uint64_t size = desc.Width;
    const uint32_t width = desc.Width > 0xFFFFFFFFull ? 0xFFFFFFFFu
                                                      : static_cast<uint32_t>(desc.Width);
    out.SizeBytes = size;
    out.BaseAlignmentBytes = kBufferAlignmentBytes;
    out.MipLevels = 1;
    out.Planes = 1;
    out.Dimension = 1;  // D3D12_RESOURCE_DIMENSION_BUFFER
    XG_PLANE_LAYOUT& plane = out.Plane[0];
    plane.Usage = 1;
    plane.SizeBytes = size;
    plane.Reserved10 = size;
    plane.BaseAlignmentBytes = kBufferAlignmentBytes;
    plane.BytesPerElement = 1;
    XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[0];
    ml.SizeBytes = size;
    ml.Slice2DSizeBytes = size;
    ml.PitchPixels = width;
    ml.PitchBytes = width;
    ml.AlignmentBytes = kBufferAlignmentBytes;
    ml.PaddedWidthElements = width;
    ml.WidthElements = width;
    ml.PaddedHeightElements = 1;
    ml.HeightElements = 1;
    ml.PaddedDepthOrArraySize = 1;
    ml.DepthOrArraySize = 1;
    ml.ReservedWidth = width;
    ml.ReservedHeight = 1;
    ml.SampleCount = 1;
    ml.SwizzleMode = XG_SWIZZLE_MODE_LINEAR;
    ml.Reserved60 = 1;
}

size_t CopyRowsFromSubresourcesParallel(const XG_RESOURCE_LAYOUT& layout,
                                        const void* resource_base,
                                        const DirtyCopyRequest* requests, size_t count) {
    if (!requests || count == 0) {
        return 0;
    }
    // One copied flag per request: the parallel walk writes disjoint staging
    // ranges and reads one read-only layout, so nothing else is shared.
    std::vector<uint32_t> indices(count);
    std::iota(indices.begin(), indices.end(), 0u);
    std::atomic<size_t> copied{0};
    std::for_each(std::execution::par, indices.begin(), indices.end(),
                  [&](uint32_t index) {
                      const DirtyCopyRequest& request = requests[index];
                      if (CopyRowsFromSubresource(layout, resource_base, request.mip,
                                                  request.slice, request.first_row,
                                                  request.row_count, request.dst,
                                                  request.dst_row_pitch)) {
                          copied.fetch_add(1, std::memory_order_relaxed);
                      }
                  });
    return copied.load(std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// The untile parameters a plain texel copy walks (the GPU kernel's inputs)
// ---------------------------------------------------------------------------

bool UntileParamsFor(const XG_RESOURCE_LAYOUT& layout, uint32_t mip, uint32_t slice,
                     UntileParams* out) {
    if (!out) return false;
    *out = UntileParams{};
    MipView v;
    if (!ViewMip(layout, mip, slice, &v)) return false;
    // The kernel states the plain equation only: a mip packed into the tail
    // block and a subresource whose blocks the pipe configuration permutes are
    // the two shapes its address does not cover, so the caller is told to take
    // the copy path that does.
    if (v.ml->Reserved64 || v.pipe_xor) return false;
    out->base = v.base;
    out->pitch_blocks = v.pitch_blocks;
    out->block_w = v.block_w;
    out->block_h = v.block_h;
    out->origin_x = v.origin_x;
    out->origin_y = v.origin_y;
    out->block_bytes = v.pattern.bytes;
    out->width_elements = v.ml->WidthElements;
    out->height_elements = v.ml->HeightElements;
    out->bytes_per_element = layout.Plane[0].BytesPerElement;
    for (uint32_t i = 0; i < 16; ++i) {
        const uint8_t axis = v.pattern.terms[i].axis;
        out->pattern_terms[i] = (axis == kAxisNone)
                                    ? (2u << 8)
                                    : (static_cast<uint32_t>(axis) << 8) | v.pattern.terms[i].bit;
    }
    return true;
}

}  // namespace blackwall::gpu::xg
