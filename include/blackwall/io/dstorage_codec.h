// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The lossless codecs a DirectStorage request may name, in one place so the
// handle-based shim (`src/shims/dstorage_shim.cpp`) and the guest COM objects a
// title drives through `xcrdapi.dll` (`src/shims/dstorage_guest.cpp`) decode a
// source with the same implementation.
//
// Three of the four are the console's own: `BCPack` is the packing of BC1-BC7
// block streams (`blackwall/io/bcpack.h`), `GDeflate` is the tile stream of the
// console's hardware decompressor, and `Zlib` is a plain RFC 1950 stream. The
// fourth, the packet round-trip the shim frames as `SXCR`, is Blackwall's own
// lossless codec: it exists so a run can produce a compressed source of known
// contents and hand it back through the same decode path, and it is never
// claimed to be a format of the console's.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::io {

// What a request's source bytes are compressed with. The guest shim's
// `DSTORAGE_REQUEST_OPTIONS` compression field names one of these.
enum class DsCompression : uint8_t {
    kNone = 0,
    kZlib = 1,
    kGDeflate = 2,
    kBcPack = 3,
    kLzRle = 4,
};

// The bytes of one 4x4 block of a BCPack destination format: `bc_format` is the
// BC number (1, 3, 4, 5, 6 or 7). False for anything else.
bool DsBcPackBlockBytes(uint8_t bc_format, uint32_t* out_block_bytes);

// The DXGI format code of a BC number, which is what a texture layout is built
// from. False for anything that is not a BC1-BC7 number.
bool DsBcPackDxgiFormat(uint8_t bc_format, uint32_t* out_dxgi_format);

// The whole block count a destination of `dst_bytes` bytes holds for
// `bc_format`, or false when the size is not a whole number of blocks.
bool DsBcPackBlockCount(uint8_t bc_format, size_t dst_bytes, uint32_t* out_block_count);

// Decodes a compressed source into `out`, which it replaces. `bc_format` names
// the BC number a BCPack source holds and is ignored by the other kinds, and
// `destination_capacity` is the room the caller has, which a BCPack stream needs
// because it states no block count of its own. The decode itself is unbounded in
// the destination: the caller compares `out.size()` with the room it has, so a
// source that expands past the request's destination is reported against the
// size it asked for instead of being cut short here.
Status DsDecodeSource(
    DsCompression compression,
    uint8_t bc_format,
    const uint8_t* src,
    size_t src_size,
    size_t destination_capacity,
    std::vector<uint8_t>& out);

// Blackwall's own lossless codec: 'SXCR' magic, the uncompressed size, then
// control bytes (`0x80 | (run - 3)` repeats the next byte, `count - 1` copies
// that many literal bytes).
Status DsEncodePacketRle(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out);
Status DsDecodePacketRle(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out);

// A GDeflate tile stream: `G` `D` magic, a tile count, the flags that carry the
// last tile's size, the tile table, then one tile after another, each 32
// interleaved lanes of DEFLATE codes.
Status DsDecodeGDeflate(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out);

// An RFC 1950 zlib stream.
Status DsInflateZlib(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out);

// The blocks of a BCPack stream: `block_count` blocks of `bc_format`.
Status DsDecodeBcPack(
    uint8_t bc_format,
    const uint8_t* src,
    size_t src_size,
    uint32_t block_count,
    std::vector<uint8_t>& out);

// A source a BCPack-named request carries, in either of the two shapes the tree
// produces: a raw BCPack stream of `bc_format` blocks, or the 'BCPK' container
// the shim's own compressor writes (the block size, the uncompressed size, then
// either a transposed packet stream or a BCPack stream of the format in byte
// 7).  `destination_capacity` states the block count a raw stream holds.
Status DsDecodeBcPackSource(
    uint8_t bc_format,
    const uint8_t* src,
    size_t src_size,
    size_t destination_capacity,
    std::vector<uint8_t>& out);

}  // namespace blackwall::io
