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
#include <mutex>
#include <string>

#include "blackwall/core/sharded_counter.h"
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

// ---------------------------------------------------------------------------
// Decoded BCPack disk cache (stage F51)
// ---------------------------------------------------------------------------
//
// A BCPack decode is a pure function of what it reads: the source's own bytes,
// the BC number and the room the destination has together decide the blocks it
// produces.  The rANS layers and the block reconstruction are the expensive part
// of a streaming request, so a decode is worth keeping: a later run that streams
// the same content, or a second request for it in the same run, reads the blocks
// back instead of running the decoder again.
//
// The cache is opt-in: it is off unless a directory is given, either through
// `BLACKWALL_BCPACK_CACHE_DIR` or through `SetDirectory`.  An entry is named by
// the digest of its three inputs and repeats them inside the file, so a file
// written for another source, another format or another capacity is refused
// rather than served.  A file that fails any check is deleted and rebuilt from
// the source, never parsed: a corrupt entry costs a decode, not a wrong block.

// FNV-1a over a byte range, the checksum the cache's header and payload are
// validated with.  Published because an entry's checksums are, so a tool can
// read one without guessing how they are computed.
constexpr uint64_t kDsCacheFnvOffsetBasis = 1469598103934665603ull;
constexpr uint64_t kDsCacheFnvPrime = 1099511628211ull;

uint64_t DsCacheChecksum(const void* data, size_t size);

// The on-disk entry, in the order it sits in the file: this fixed header and then
// exactly `payload_bytes` of decoded blocks.  `header_checksum` covers the header
// with its own field taken as zero, so a flipped bit anywhere in it is caught
// before any of it is believed.
struct BcPackCacheEntryHeader {
    // "BWBKPKC1", so a file of another format is refused by its first bytes.
    uint8_t magic[8];
    // The format version; an entry carrying another one is refused outright.
    uint32_t format_version;
    // sizeof(BcPackCacheEntryHeader).
    uint32_t header_bytes;
    // The key the entry is named by: the digest of the three inputs below.
    uint64_t key;
    // The BC number the blocks are of, and the capacity the decode was sized for.
    uint64_t bc_format;
    uint64_t destination_capacity;
    uint64_t payload_bytes;
    uint64_t payload_checksum;
    uint64_t header_checksum;
};
static_assert(sizeof(BcPackCacheEntryHeader) == 64, "the on-disk header is a fixed 64 bytes");

// What a cache has answered: the requests it served from the disk, the ones it
// had to decode, the entries it wrote, the entries it refused as corrupt and the
// writes that could not be made.
struct BcPackCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t stores = 0;
    uint64_t corrupt_rejections = 0;
    uint64_t write_failures = 0;
    uint64_t bytes_written = 0;
};

// The process-wide cache a BCPack request's decode goes through.  The handle-based
// shim and the guest shim share it, so the same content is decoded once however
// many queues ask for it.
class BcPackDecodeCache {
  public:
    static constexpr const char* kEntrySuffix = ".bcpack";
    static constexpr const char* kDirectoryVariable = "BLACKWALL_BCPACK_CACHE_DIR";
    static constexpr uint64_t kFormatVersion = 1;
    // An entry larger than this is refused rather than sized from its own header.
    static constexpr uint64_t kMaxEntryBytes = 256ull * 1024ull * 1024ull;

    static BcPackDecodeCache& Shared();

    // The directory entries are written to.  An empty directory turns the cache
    // off.  Set once, before the first decode, when the environment names one.
    void SetDirectory(std::string directory);
    std::string Directory();

    // The digest of the three inputs a decode is a function of.
    uint64_t KeyFor(uint8_t bc_format, const void* src, size_t src_size,
                    size_t destination_capacity) const;
    // Where the entry for `key` lives; empty when the cache is off.
    std::string EntryPath(uint64_t key);

    // Decodes a BCPack source, from the cache when it holds the entry and through
    // the decoder otherwise.  A source the decoder refuses is reported exactly as
    // the decoder reported it, so a cache hit and a miss fail the same way.
    Status Decode(uint8_t bc_format, const void* src, size_t src_size,
                  size_t destination_capacity, std::vector<uint8_t>& out);

    BcPackCacheStats Stats();
    void ResetStats();
    // Deletes every entry this cache would own, and nothing else.
    void Clear();

  private:
    BcPackDecodeCache() = default;

    enum class Read { kHit, kMiss, kCorrupt };
    Read ReadEntry(const std::string& path, uint64_t key, uint8_t bc_format, size_t capacity,
                   std::vector<uint8_t>& out);
    bool StoreEntry(const std::string& path, uint64_t key, uint8_t bc_format, size_t capacity,
                    const std::vector<uint8_t>& payload);

    std::mutex mutex_;
    std::string directory_;
    bool directory_resolved_ = false;
    // Issue #404: the cache's hit/miss/store counters are 16-way sharded
    // lock-free counters, so a cache hit never takes the directory mutex.
    ShardedCounter<16> hits_;
    ShardedCounter<16> misses_;
    ShardedCounter<16> stores_;
    ShardedCounter<16> corrupt_rejections_;
    ShardedCounter<16> write_failures_;
    ShardedCounter<16> bytes_written_;
};

}  // namespace blackwall::io
