// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// BCPack: the console's lossless packing of BC1-BC7 block streams, as the
// console's DirectStorage hardware unpacks them.
//
// A packed stream has no header.  It is 12 or 16 interleaved rANS *lanes*;
// each lane is a run of fragments (header byte, length, payload) coded with
// one of 128 static models, and a fixed schedule decides which lane takes the
// next input byte.  The lanes' symbols form one record per block: two back
// references (to one of the last 256 blocks, or to a per-format dictionary
// that stands in for the blocks -1 to -255) and the residuals of the
// endpoints and the indices against them.
//
// Ported from `mandy-main`'s `d3d12/crates/leonida-formats/src/bcpack.rs`
// and `third_party/bcpack-rs/src/rans.rs`.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::io {

// The formats a BCPack stream may hold.
enum class BcPackFormat : uint32_t {
    kBc1 = 0,
    kBc3 = 1,
    kBc4 = 2,
    kBc5 = 3,
    kBc6 = 4,
    kBc7 = 5,
};

// The bytes of one block of a BCPack stream.
constexpr size_t kBcPackBlockBytes = 16;

// How a packed stream is laid out.  The console's own header is not in the
// stream: the caller knows the format and the block count from the title's
// own metadata.
struct BcPackHeader {
    // The format the blocks are of.
    BcPackFormat format = BcPackFormat::kBc1;
    // The number of blocks the stream holds.
    uint32_t block_count = 0;
};

// The records of a BCPack stream: the entropy layer undone, the lanes'
// symbols put back where the blocks took them from.
struct BcPackSymbols {
    // The format the records are of.
    BcPackFormat format = BcPackFormat::kBc1;
    // The number of blocks the records hold.
    uint32_t block_count = 0;
    // The lanes the records came from.
    uint32_t lanes = 12;
    // The symbols each lane holds per block.
    uint32_t per = 1;
    // The bytes of one record.
    size_t stride = 0;
    // The records: `block_count` records of `stride` bytes.
    std::vector<uint8_t> records;
    // The bytes of the stream the lanes consumed.
    size_t consumed = 0;
};

// The records of a BCPack stream: the rANS entropy layer is undone.
//
// The alphabet of the lanes is the console's: each lane holds the alphabet
// bits the format's records give it.
Status DecodeBcPackSymbols(
    const uint8_t* data,
    size_t size,
    const BcPackHeader& header,
    BcPackSymbols& out);

// The blocks of a BCPack stream: the records are put back into the blocks
// they came from, with the dictionary that stands in for the blocks -1 to
// -255 and the last 256 blocks as the references.
Status DecodeBcPackBlocks(const BcPackSymbols& symbols, std::vector<uint8_t>& out);

// The blocks of a BCPack stream, from the packed bytes straight through.
Status DecodeBcPack(
    const uint8_t* data,
    size_t size,
    const BcPackHeader& header,
    std::vector<uint8_t>& out);

}  // namespace blackwall::io
