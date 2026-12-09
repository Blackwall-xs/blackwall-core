// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/loader/xvd_container.h"

#include <algorithm>
#include <cstring>
#include <fstream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

namespace blackwall {

namespace {

uint32_t ReadU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t ReadU64LE(const uint8_t* p) {
    return static_cast<uint64_t>(ReadU32LE(p)) |
           (static_cast<uint64_t>(ReadU32LE(p + 4)) << 32);
}

void WriteU32LE(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void WriteU64LE(uint8_t* p, uint64_t v) {
    WriteU32LE(p, static_cast<uint32_t>(v & 0xFFFFFFFFull));
    WriteU32LE(p + 4, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFull));
}

// Public XVD header field offsets (relative to start of file; magic at 0x200).
constexpr size_t kOffVolumeFlags = 0x208;
constexpr size_t kOffFormatVersion = 0x20C;
constexpr size_t kOffDriveSize = 0x218;
constexpr size_t kOffContentId = 0x220;
constexpr size_t kOffContentType = 0x240;
constexpr size_t kOffEmbeddedXvdLen = 0x244;
constexpr size_t kOffUserDataOffset = 0x250;
constexpr size_t kOffUserDataLength = 0x258;

// The integrity and block-mapping descriptor this parser understands, kept in
// the 4 KiB header behind the public fields.  It is labelled with its own magic
// so an image without one (every retail image) is read exactly as before: the
// descriptor is only believed when that magic is there.
//
//   0x260  u32[2]  "bwhtree1" magic
//   0x268  u32     hash-tree level count
//   0x26C  u32     digests per node page (128)
//   0x270  u64     hash-tree offset in the image
//   0x278  u64     hash-tree length in bytes
//   0x280  u32     mutable block-map entry count
//   0x288  u64     mutable block-map offset in the image
//   0x290  u8[32]  root hash
//
// The hash tree is a SHA-256 Merkle tree over the *stored* 4 KiB blocks of the
// user-data region: level 0 holds one digest per stored block, and every level
// above it holds one digest per node page of the level below.  A node page is
// 4 KiB and packs 128 digests, so the levels are the quartering of the block
// count and the last level is a single node page whose digest is the root hash.
// The mutable block map is one u32 physical block index per logical block, one
// entry for every block of the region, so a title that rewrites its mutable
// data can move a logical block onto a stored block without touching the tree.
constexpr size_t kOffIntegrityMagic = 0x260;
constexpr size_t kOffHashTreeLevels = 0x268;
constexpr size_t kOffHashTreeFanout = 0x26C;
constexpr size_t kOffHashTreeOffset = 0x270;
constexpr size_t kOffHashTreeLength = 0x278;
constexpr size_t kOffBlockMapEntries = 0x280;
constexpr size_t kOffBlockMapOffset = 0x288;
constexpr size_t kOffIntegrityRootHash = 0x290;
constexpr size_t kIntegrityDescriptorSize = 0x2B0;

constexpr char kIntegrityMagic[8] = {'b', 'w', 'h', 't', 'r', 'e', 'e', '1'};

constexpr size_t kXvdPageSize = XvdContainer::kBlockSize;
constexpr uint32_t kHashFanout = XvdContainer::kHashTreeFanout;
constexpr size_t kHashDigestSize = 32;
constexpr size_t kHashNodePageSize = kHashFanout * kHashDigestSize;

uint64_t AlignUp(uint64_t value, uint64_t alignment) {
    return ((value + alignment - 1u) / alignment) * alignment;
}

bool RangesOverlap(uint64_t a_offset, uint64_t a_length, uint64_t b_offset, uint64_t b_length) {
    if (a_length == 0 || b_length == 0) return false;
    return a_offset < b_offset + b_length && b_offset < a_offset + a_length;
}

// The number of node pages each hash-tree level holds, level 0 first.  The last
// entry is always the single node page whose digest is the root hash.
std::vector<uint64_t> HashTreeLevelNodes(uint64_t block_count) {
    std::vector<uint64_t> nodes;
    uint64_t level_nodes = (block_count + kHashFanout - 1u) / kHashFanout;
    if (level_nodes == 0) level_nodes = 1;
    nodes.push_back(level_nodes);
    while (level_nodes > 1) {
        level_nodes = (level_nodes + kHashFanout - 1u) / kHashFanout;
        nodes.push_back(level_nodes);
    }
    return nodes;
}

void BuildPageIv(const std::array<uint8_t, 16>& content_id, uint64_t page_index, uint8_t out_iv[16]) {
    std::memcpy(out_iv, content_id.data(), 16);
    for (size_t i = 0; i < 8; ++i) {
        out_iv[i] ^= static_cast<uint8_t>((page_index >> (i * 8)) & 0xFFu);
    }
}

bool Aes128CbcCrypt(bool encrypt,
                    const std::array<uint8_t, 16>& key,
                    const uint8_t iv_in[16],
                    const uint8_t* in,
                    uint8_t* out,
                    size_t len) {
#if defined(_WIN32)
    if (len == 0 || (len % 16u) != 0) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE kh = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;
    bool ok = false;
    if (BCryptSetProperty(alg, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
                          static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_CBC)), 0) == 0 &&
        BCryptGenerateSymmetricKey(alg, &kh, nullptr, 0,
                                   const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0) == 0) {
        uint8_t iv[16];
        std::memcpy(iv, iv_in, 16);
        ULONG done = 0;
        const NTSTATUS st = encrypt
            ? BCryptEncrypt(kh, const_cast<PUCHAR>(in), static_cast<ULONG>(len), nullptr, iv, 16,
                            out, static_cast<ULONG>(len), &done, 0)
            : BCryptDecrypt(kh, const_cast<PUCHAR>(in), static_cast<ULONG>(len), nullptr, iv, 16,
                            out, static_cast<ULONG>(len), &done, 0);
        ok = (st == 0 && done == len);
    }
    if (kh) BCryptDestroyKey(kh);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
#else
    (void)encrypt; (void)key; (void)iv_in; (void)in; (void)out; (void)len;
    return false;
#endif
}

bool ComputeSha256Bytes(const uint8_t* data, size_t len, std::array<uint8_t, 32>& out_digest) {
#if defined(_WIN32)
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hh = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false;
    bool ok = false;
    if (BCryptCreateHash(alg, &hh, nullptr, 0, nullptr, 0, 0) == 0 &&
        (len == 0 || BCryptHashData(hh, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0) &&
        BCryptFinishHash(hh, out_digest.data(), static_cast<ULONG>(out_digest.size()), 0) == 0) {
        ok = true;
    }
    if (hh) BCryptDestroyHash(hh);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
#else
    (void)data; (void)len; (void)out_digest;
    return false;
#endif
}

}  // namespace

Status XvdContainer::ParseHeaderFromBytes(const uint8_t* data, size_t size) {
    header_ = {};
    integrity_ = {};
    hash_level_nodes_.clear();
    block_map_.clear();
    integrity_stats_ = {};
    verify_integrity_ = true;

    if (!data || size < kMinHeaderSize) {
        return Status::Error(StatusCode::UnsupportedFormat, "XVD image smaller than 4 KiB header");
    }

    if (std::memcmp(data + kMagicOffset, kMagic, 8) != 0) {
        return Status::Error(StatusCode::UnsupportedFormat, "Missing 'msft-xvd' magic at offset 0x200");
    }

    header_.magic.assign(reinterpret_cast<const char*>(data + kMagicOffset), 8);
    header_.volume_flags = ReadU32LE(data + kOffVolumeFlags);
    header_.format_version = ReadU32LE(data + kOffFormatVersion);
    header_.drive_size = ReadU64LE(data + kOffDriveSize);
    std::memcpy(header_.content_id.data(), data + kOffContentId, 16);
    header_.content_type = ReadU32LE(data + kOffContentType);
    header_.embedded_xvd_length = ReadU32LE(data + kOffEmbeddedXvdLen);
    header_.user_data_offset = ReadU64LE(data + kOffUserDataOffset);
    header_.user_data_length = ReadU64LE(data + kOffUserDataLength);

    if (header_.user_data_offset < kMinHeaderSize) {
        header_.user_data_offset = kMinHeaderSize;
    }
    if (header_.user_data_length == 0 && header_.drive_size > header_.user_data_offset) {
        header_.user_data_length = header_.drive_size - header_.user_data_offset;
    }

    header_.is_encrypted = (header_.volume_flags & kFlagEncryptionDisabled) == 0;
    header_.has_data_integrity = (header_.volume_flags & kFlagDataIntegrityDisabled) == 0;
    header_.valid = true;

    // The integrity descriptor is optional: no magic, no verification, and the
    // container is read exactly as it was before this parser knew about trees.
    if (size < kIntegrityDescriptorSize ||
        std::memcmp(data + kOffIntegrityMagic, kIntegrityMagic, 8) != 0) {
        return Status::Ok();
    }

    const uint32_t levels = ReadU32LE(data + kOffHashTreeLevels);
    const uint32_t fanout = ReadU32LE(data + kOffHashTreeFanout);
    const uint64_t tree_offset = ReadU64LE(data + kOffHashTreeOffset);
    const uint64_t tree_length = ReadU64LE(data + kOffHashTreeLength);
    const uint32_t map_entries = ReadU32LE(data + kOffBlockMapEntries);
    const uint64_t map_offset = ReadU64LE(data + kOffBlockMapOffset);

    if (fanout != kHashFanout) {
        return Status::Error(StatusCode::UnsupportedFormat,
                             "XVD hash tree declares an unsupported fanout of " +
                                 std::to_string(fanout) + " digests per node page");
    }
    if (levels == 0 || levels > kMaxHashTreeLevels) {
        return Status::Error(StatusCode::UnsupportedFormat,
                             "XVD hash tree declares " + std::to_string(levels) +
                                 " levels, outside 1 to " + std::to_string(kMaxHashTreeLevels));
    }

    const uint64_t block_count = (header_.user_data_length + kXvdPageSize - 1u) / kXvdPageSize;
    hash_level_nodes_ = HashTreeLevelNodes(block_count);
    if (hash_level_nodes_.size() != levels) {
        return Status::Error(StatusCode::ParseError,
                             "XVD hash tree declares " + std::to_string(levels) +
                                 " levels but its block count needs " +
                                 std::to_string(hash_level_nodes_.size()));
    }
    uint64_t expected_nodes = 0;
    for (uint64_t nodes : hash_level_nodes_) expected_nodes += nodes;
    if (tree_length != expected_nodes * kHashNodePageSize) {
        return Status::Error(StatusCode::ParseError,
                             "XVD hash tree length " + std::to_string(tree_length) +
                                 " does not match the " + std::to_string(expected_nodes) +
                                 " node page(s) its levels hold");
    }
    if (tree_offset < kMinHeaderSize ||
        (header_.drive_size != 0 && tree_offset + tree_length > header_.drive_size)) {
        return Status::Error(StatusCode::ParseError,
                             "XVD hash tree lies outside the image");
    }
    if (RangesOverlap(tree_offset, tree_length, header_.user_data_offset,
                      block_count * kXvdPageSize)) {
        return Status::Error(StatusCode::ParseError,
                             "XVD hash tree overlaps the user-data blocks it describes");
    }

    integrity_.hash_tree_present = true;
    integrity_.hash_tree_levels = levels;
    integrity_.hash_tree_fanout = fanout;
    integrity_.hash_tree_offset = tree_offset;
    integrity_.hash_tree_length = tree_length;
    std::memcpy(integrity_.root_hash.data(), data + kOffIntegrityRootHash, 32);

    if (map_entries > 0) {
        const uint64_t map_length = static_cast<uint64_t>(map_entries) * 4u;
        if (map_entries != block_count) {
            return Status::Error(StatusCode::ParseError,
                                 "XVD mutable block map holds " + std::to_string(map_entries) +
                                     " entries for " + std::to_string(block_count) +
                                     " user-data block(s)");
        }
        if (map_offset < kMinHeaderSize ||
            (header_.drive_size != 0 && map_offset + map_length > header_.drive_size)) {
            return Status::Error(StatusCode::ParseError,
                                 "XVD mutable block map lies outside the image");
        }
        if (RangesOverlap(map_offset, map_length, tree_offset, tree_length) ||
            RangesOverlap(map_offset, map_length, header_.user_data_offset,
                          block_count * kXvdPageSize)) {
            return Status::Error(StatusCode::ParseError,
                                 "XVD mutable block map overlaps the image's own data");
        }
        integrity_.block_map_present = true;
        integrity_.block_map_entries = map_entries;
        integrity_.block_map_offset = map_offset;
    }

    integrity_.present = true;
    return Status::Ok();
}

Status XvdContainer::OpenFile(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return Status::Error(StatusCode::NotFound, "Failed to open XVD file: " + path);
    }

    std::vector<uint8_t> hdr(kMinHeaderSize);
    ifs.read(reinterpret_cast<char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
    if (static_cast<size_t>(ifs.gcount()) < kMinHeaderSize) {
        return Status::Error(StatusCode::UnsupportedFormat, "Truncated XVD header: " + path);
    }

    Status st = ParseHeaderFromBytes(hdr.data(), hdr.size());
    if (!st.ok()) {
        return st;
    }

    path_ = path;
    backing_bytes_.clear();
    memory_backed_ = false;

    st = LoadMutableBlockMap();
    if (!st.ok()) {
        header_.valid = false;
    }
    return st;
}

Status XvdContainer::OpenBytes(std::vector<uint8_t> data) {
    Status st = ParseHeaderFromBytes(data.data(), data.size());
    if (!st.ok()) {
        return st;
    }
    path_.clear();
    backing_bytes_ = std::move(data);
    memory_backed_ = true;

    st = LoadMutableBlockMap();
    if (!st.ok()) {
        header_.valid = false;
    }
    return st;
}

Status XvdContainer::LoadMutableBlockMap() {
    block_map_.clear();
    if (!integrity_.block_map_present) {
        return Status::Ok();
    }

    const size_t entries = integrity_.block_map_entries;
    std::vector<uint8_t> raw(entries * 4u, 0);
    Status st = ReadRawRange(integrity_.block_map_offset, raw.size(), raw.data());
    if (!st.ok()) {
        return st;
    }

    const uint64_t block_count = UserDataBlockCount();
    block_map_.resize(entries);
    for (size_t i = 0; i < entries; ++i) {
        const uint32_t physical = ReadU32LE(raw.data() + i * 4u);
        if (physical >= block_count) {
            block_map_.clear();
            return Status::Error(StatusCode::ParseError,
                                 "XVD mutable block map entry " + std::to_string(i) +
                                     " names block " + std::to_string(physical) +
                                     " outside the user-data region");
        }
        block_map_[i] = physical;
    }
    return Status::Ok();
}

void XvdContainer::SetContentKey(const std::array<uint8_t, 16>& cik) {
    content_key_ = cik;
    has_content_key_ = true;
}

void XvdContainer::ClearContentKey() {
    content_key_.fill(0);
    has_content_key_ = false;
}

uint64_t XvdContainer::UserDataBlockCount() const {
    const uint64_t blocks = (header_.user_data_length + kXvdPageSize - 1u) / kXvdPageSize;
    return blocks == 0 ? 1u : blocks;
}

uint64_t XvdContainer::StoredUserDataBytes() const {
    uint64_t end = header_.drive_size;
    if (memory_backed_) end = std::min<uint64_t>(end, backing_bytes_.size());
    if (integrity_.hash_tree_present) end = std::min<uint64_t>(end, integrity_.hash_tree_offset);
    if (integrity_.block_map_present) end = std::min<uint64_t>(end, integrity_.block_map_offset);
    if (end <= header_.user_data_offset) return 0;
    return end - header_.user_data_offset;
}

uint32_t XvdContainer::ResolvePhysicalBlock(uint64_t logical_block) const {
    if (logical_block < block_map_.size()) {
        return block_map_[static_cast<size_t>(logical_block)];
    }
    return static_cast<uint32_t>(logical_block);
}

Status XvdContainer::ReadRawRange(uint64_t abs_offset, uint64_t size, uint8_t* out_buf) const {
    if (size == 0) return Status::Ok();
    if (memory_backed_) {
        if (abs_offset + size > backing_bytes_.size()) {
            return Status::Error(StatusCode::IoError, "In-memory XVD buffer truncated");
        }
        std::memcpy(out_buf, backing_bytes_.data() + abs_offset, static_cast<size_t>(size));
        return Status::Ok();
    }
    std::ifstream ifs(path_, std::ios::binary);
    if (!ifs) {
        return Status::Error(StatusCode::IoError, "Failed to reopen XVD file: " + path_);
    }
    ifs.seekg(static_cast<std::streamoff>(abs_offset), std::ios::beg);
    ifs.read(reinterpret_cast<char*>(out_buf), static_cast<std::streamsize>(size));
    if (static_cast<uint64_t>(ifs.gcount()) != size) {
        return Status::Error(StatusCode::IoError, "Short read from XVD file: " + path_);
    }
    return Status::Ok();
}

Status XvdContainer::VerifyStoredBlock(uint64_t physical_block, const uint8_t* block_bytes) const {
    if (!integrity_.hash_tree_present) {
        return Status::Error(StatusCode::UnsupportedFormat, "XVD container carries no hash tree");
    }
    if (physical_block >= UserDataBlockCount()) {
        return Status::Error(StatusCode::InvalidArgument,
                             "XVD stored block " + std::to_string(physical_block) +
                                 " is outside the user-data region");
    }
    if (hash_level_nodes_.size() != integrity_.hash_tree_levels) {
        return Status::Error(StatusCode::ParseError,
                             "XVD hash tree lost the level layout it was opened with");
    }

    std::array<uint8_t, 32> digest{};
    if (!ComputeSha256Bytes(block_bytes, kXvdPageSize, digest)) {
        return Status::Error(StatusCode::NotImplemented, "SHA-256 provider unavailable");
    }

    std::vector<uint8_t> node(kHashNodePageSize, 0);
    uint64_t level_base = 0;  // the node index this level starts at
    uint64_t index = physical_block;
    for (size_t level = 0; level < hash_level_nodes_.size(); ++level) {
        const uint64_t node_index = index / kHashFanout;
        const uint64_t entry = index % kHashFanout;
        if (node_index >= hash_level_nodes_[level]) {
            return Status::Error(StatusCode::ParseError,
                                 "XVD hash tree has no node for block " +
                                     std::to_string(physical_block));
        }
        const uint64_t node_abs =
            integrity_.hash_tree_offset + (level_base + node_index) * kHashNodePageSize;
        Status st = ReadRawRange(node_abs, kHashNodePageSize, node.data());
        if (!st.ok()) return st;
        // The digest this block contributes replaces its stored copy, and the
        // whole node page is hashed to produce the digest the level above holds.
        std::memcpy(node.data() + entry * kHashDigestSize, digest.data(), kHashDigestSize);
        if (!ComputeSha256Bytes(node.data(), node.size(), digest)) {
            return Status::Error(StatusCode::NotImplemented, "SHA-256 provider unavailable");
        }
        index = node_index;
        level_base += hash_level_nodes_[level];
    }

    if (std::memcmp(digest.data(), integrity_.root_hash.data(), kHashDigestSize) != 0) {
        ++integrity_stats_.verification_failures;
        return Status::Error(StatusCode::ParseError,
                             "XVD stored block " + std::to_string(physical_block) +
                                 " fails hash-tree verification against the container root hash");
    }
    ++integrity_stats_.pages_verified;
    return Status::Ok();
}

Status XvdContainer::VerifyBlockAt(uint64_t user_data_offset) const {
    if (!header_.valid) {
        return Status::Error(StatusCode::InvalidArgument, "XVD container is not open");
    }
    if (!integrity_.hash_tree_present) {
        return Status::Error(StatusCode::UnsupportedFormat, "XVD container carries no hash tree");
    }
    if (user_data_offset >= header_.user_data_length) {
        return Status::Error(StatusCode::InvalidArgument, "XVD block verification out of user-data bounds");
    }

    const uint64_t physical = ResolvePhysicalBlock(user_data_offset / kXvdPageSize);
    if ((physical + 1u) * kXvdPageSize > StoredUserDataBytes()) {
        return Status::Error(StatusCode::IoError,
                             "XVD stored block " + std::to_string(physical) +
                                 " lies outside the stored user-data region");
    }
    std::vector<uint8_t> block(kXvdPageSize, 0);
    Status st = ReadRawRange(header_.user_data_offset + physical * kXvdPageSize, kXvdPageSize,
                             block.data());
    if (!st.ok()) return st;
    return VerifyStoredBlock(physical, block.data());
}

Status XvdContainer::VerifyHashTree() const {
    if (!header_.valid) {
        return Status::Error(StatusCode::InvalidArgument, "XVD container is not open");
    }
    if (!integrity_.hash_tree_present) {
        return Status::Error(StatusCode::UnsupportedFormat, "XVD container carries no hash tree");
    }

    const uint64_t blocks = UserDataBlockCount();
    const uint64_t stored_bytes = StoredUserDataBytes();
    std::vector<uint8_t> block(kXvdPageSize, 0);
    for (uint64_t b = 0; b < blocks; ++b) {
        if ((b + 1u) * kXvdPageSize > stored_bytes) {
            return Status::Error(StatusCode::IoError,
                                 "XVD stored block " + std::to_string(b) +
                                     " lies outside the stored user-data region");
        }
        Status st = ReadRawRange(header_.user_data_offset + b * kXvdPageSize, kXvdPageSize,
                                 block.data());
        if (!st.ok()) return st;
        st = VerifyStoredBlock(b, block.data());
        if (!st.ok()) return st;
    }
    return Status::Ok();
}

Status XvdContainer::MapMutableBlock(uint32_t logical_block, uint32_t physical_block) {
    if (!header_.valid) {
        return Status::Error(StatusCode::InvalidArgument, "XVD container is not open");
    }
    if (!integrity_.block_map_present) {
        return Status::Error(StatusCode::UnsupportedFormat,
                             "XVD container carries no mutable block map");
    }
    if (logical_block >= block_map_.size()) {
        return Status::Error(StatusCode::InvalidArgument,
                             "XVD logical block " + std::to_string(logical_block) +
                                 " is outside the mutable block map");
    }
    if (physical_block >= UserDataBlockCount()) {
        return Status::Error(StatusCode::InvalidArgument,
                             "XVD physical block " + std::to_string(physical_block) +
                                 " is outside the user-data region");
    }

    block_map_[logical_block] = physical_block;
    ++integrity_stats_.block_remaps;
    // A remap changes what a resident page holds, so the demand-paged cache is
    // dropped with its counters: the next streamed read faults the block again.
    streaming_pages_.Reset();
    return Status::Ok();
}

Status XvdContainer::ReadLogicalBlock(uint64_t logical_block, std::vector<uint8_t>& out_block) const {
    out_block.resize(kXvdPageSize);

    const uint64_t physical = ResolvePhysicalBlock(logical_block);
    const uint64_t stored_bytes = StoredUserDataBytes();
    if ((physical + 1u) * kXvdPageSize > stored_bytes) {
        return Status::Error(StatusCode::IoError,
                             "XVD logical block " + std::to_string(logical_block) +
                                 " maps to stored block " + std::to_string(physical) +
                                 ", outside the " + std::to_string(stored_bytes) +
                                 " stored byte(s) of user data");
    }

    Status st = ReadRawRange(header_.user_data_offset + physical * kXvdPageSize, kXvdPageSize,
                             out_block.data());
    if (!st.ok()) return st;

    // The tree describes the stored bytes, so a remapped block still verifies:
    // the map says where the block lives, the tree says what it holds.
    if (VerifyingPages()) {
        st = VerifyStoredBlock(physical, out_block.data());
        if (!st.ok()) return st;
    }

    if (header_.is_encrypted) {
        std::vector<uint8_t> plain(kXvdPageSize, 0);
        uint8_t iv[16];
        BuildPageIv(header_.content_id, logical_block, iv);
        if (!Aes128CbcCrypt(false, content_key_, iv, out_block.data(), plain.data(), kXvdPageSize)) {
            return Status::Error(StatusCode::IoError,
                                 "AES-128-CBC decryption failed for XVD block " +
                                     std::to_string(logical_block));
        }
        out_block = std::move(plain);
    }
    return Status::Ok();
}

Status XvdContainer::ComputeUserDataSha256(std::array<uint8_t, 32>& out_digest) const {
    std::vector<uint8_t> data;
    auto st = ReadUserData(0, header_.user_data_length, data);
    if (!st.ok()) return st;
    if (!ComputeSha256Bytes(data.data(), data.size(), out_digest)) {
        return Status::Error(StatusCode::NotImplemented, "SHA-256 provider unavailable");
    }
    return Status::Ok();
}

Status XvdContainer::ReadUserData(
    uint64_t offset,
    uint64_t size,
    std::vector<uint8_t>& out_data) const {
    if (!header_.valid) {
        return Status::Error(StatusCode::InvalidArgument, "XVD container is not open");
    }
    if (header_.is_encrypted && !has_content_key_) {
        return Status::Error(
            StatusCode::NotImplemented,
            "Encrypted retail XVD images require a content key (SetContentKey)");
    }
    if (offset > header_.user_data_length || size > header_.user_data_length - offset) {
        return Status::Error(StatusCode::InvalidArgument, "XVD read out of user-data bounds");
    }

    out_data.resize(static_cast<size_t>(size));
    if (size == 0) {
        return Status::Ok();
    }

    // A container with a mutable block map or a hash tree is read block by
    // block, so every logical block is remapped and every stored block it lands
    // on is verified before a byte of it leaves this call.
    if (!block_map_.empty() || VerifyingPages()) {
        const uint64_t first_block = offset / kXvdPageSize;
        const uint64_t last_block = (offset + size - 1u) / kXvdPageSize;
        std::vector<uint8_t> block;
        size_t dst_pos = 0;
        for (uint64_t blk = first_block; blk <= last_block; ++blk) {
            Status st = ReadLogicalBlock(blk, block);
            if (!st.ok()) return st;
            const uint64_t block_off = blk * kXvdPageSize;
            const uint64_t slice_start = (blk == first_block) ? (offset % kXvdPageSize) : 0u;
            const uint64_t slice_end = std::min<uint64_t>(kXvdPageSize, (offset + size) - block_off);
            const size_t copy_len = static_cast<size_t>(slice_end - slice_start);
            std::memcpy(out_data.data() + dst_pos, block.data() + slice_start, copy_len);
            dst_pos += copy_len;
        }
        return Status::Ok();
    }

    if (!header_.is_encrypted) {
        return ReadRawRange(header_.user_data_offset + offset, size, out_data.data());
    }

    // Decrypt 4 KB XVD pages using AES-128-CBC with per-page IV.
    const uint64_t first_page = offset / kXvdPageSize;
    const uint64_t last_page = (offset + size - 1u) / kXvdPageSize;
    std::vector<uint8_t> enc_page(kXvdPageSize);
    std::vector<uint8_t> dec_page(kXvdPageSize);
    size_t dst_pos = 0;

    for (uint64_t pg = first_page; pg <= last_page; ++pg) {
        const uint64_t pg_off = pg * kXvdPageSize;
        auto st = ReadRawRange(header_.user_data_offset + pg_off, kXvdPageSize, enc_page.data());
        if (!st.ok()) return st;

        uint8_t iv[16];
        BuildPageIv(header_.content_id, pg, iv);
        if (!Aes128CbcCrypt(false, content_key_, iv, enc_page.data(), dec_page.data(), kXvdPageSize)) {
            return Status::Error(StatusCode::IoError, "AES-128-CBC decryption failed for XVD page");
        }

        const uint64_t slice_start = (pg == first_page) ? (offset % kXvdPageSize) : 0u;
        const uint64_t slice_end = std::min<uint64_t>(kXvdPageSize, (offset + size) - pg_off);
        const size_t copy_len = static_cast<size_t>(slice_end - slice_start);
        std::memcpy(out_data.data() + dst_pos, dec_page.data() + slice_start, copy_len);
        dst_pos += copy_len;
    }
    return Status::Ok();
}

Status XvdContainer::ReadUserDataStreamed(
    uint64_t offset,
    uint64_t size,
    std::vector<uint8_t>& out_data) const {
    if (!header_.valid) {
        return Status::Error(StatusCode::InvalidArgument, "XVD container is not open");
    }
    if (offset > header_.user_data_length || size > header_.user_data_length - offset) {
        return Status::Error(StatusCode::InvalidArgument, "XVD read out of user-data bounds");
    }

    out_data.resize(static_cast<size_t>(size));
    if (size == 0) {
        return Status::Ok();
    }

    // The reader the tracker faults pages through: one page of the user-data
    // region, decrypted when the image is, remapped and verified through
    // ReadUserData, and short at the end of it so the read-ahead there knows to
    // stop.
    const io::StreamingPageFaultTracker::PageReader reader =
        [this](uint64_t page_offset, uint64_t page_size, std::vector<uint8_t>& out) -> Status {
        if (page_offset >= header_.user_data_length) {
            out.clear();
            return Status::Ok();
        }
        const uint64_t length = std::min<uint64_t>(page_size, header_.user_data_length - page_offset);
        return ReadUserData(page_offset, length, out);
    };

    return streaming_pages_.Read(reader, offset, size, &out_data, nullptr);
}

std::vector<uint8_t> XvdContainer::BuildSyntheticXvd(
    const std::vector<uint8_t>& user_data,
    uint32_t content_type,
    bool mark_encrypted) {
    const uint64_t total_size = kMinHeaderSize + user_data.size();
    std::vector<uint8_t> img(static_cast<size_t>(total_size), 0);

    std::memcpy(img.data() + kMagicOffset, kMagic, 8);
    uint32_t flags = kFlagReadOnly | kFlagDataIntegrityDisabled;
    if (!mark_encrypted) {
        flags |= kFlagEncryptionDisabled;
    }
    WriteU32LE(img.data() + kOffVolumeFlags, flags);
    WriteU32LE(img.data() + kOffFormatVersion, 3);
    WriteU64LE(img.data() + kOffDriveSize, total_size);
    for (size_t i = 0; i < 16; ++i) {
        img[kOffContentId + i] = static_cast<uint8_t>(0xA0u + i);
    }
    WriteU32LE(img.data() + kOffContentType, content_type);
    WriteU32LE(img.data() + kOffEmbeddedXvdLen, 0);
    WriteU64LE(img.data() + kOffUserDataOffset, kMinHeaderSize);
    WriteU64LE(img.data() + kOffUserDataLength, user_data.size());

    if (!user_data.empty()) {
        std::memcpy(img.data() + kMinHeaderSize, user_data.data(), user_data.size());
    }
    return img;
}

std::vector<uint8_t> XvdContainer::BuildSyntheticXvdWithIntegrity(
    const std::vector<uint8_t>& user_data,
    uint32_t content_type,
    const std::vector<uint32_t>& block_map) {
    const uint64_t block_count =
        std::max<uint64_t>(1, (user_data.size() + kXvdPageSize - 1u) / kXvdPageSize);
    const uint64_t stored_bytes = block_count * kXvdPageSize;

    // The table has to be a permutation of the stored blocks: a logical block
    // that named the same stored block twice would not describe the container
    // the tree covers, and the caller gets an empty image instead of one that
    // silently loses data.
    std::vector<uint32_t> map(static_cast<size_t>(block_count));
    for (uint64_t i = 0; i < block_count; ++i) map[static_cast<size_t>(i)] = static_cast<uint32_t>(i);
    if (!block_map.empty()) {
        if (block_map.size() != block_count) return {};
        std::vector<bool> seen(static_cast<size_t>(block_count), false);
        for (size_t i = 0; i < block_map.size(); ++i) {
            if (block_map[i] >= block_count || seen[block_map[i]]) return {};
            seen[block_map[i]] = true;
            map[i] = block_map[i];
        }
    }

    const std::vector<uint64_t> level_nodes = HashTreeLevelNodes(block_count);
    uint64_t tree_nodes = 0;
    for (uint64_t nodes : level_nodes) tree_nodes += nodes;
    const uint64_t tree_length = tree_nodes * kHashNodePageSize;
    const uint64_t tree_offset = AlignUp(kMinHeaderSize + stored_bytes, kXvdPageSize);
    const uint64_t map_offset = AlignUp(tree_offset + tree_length, 16);
    const uint64_t image_size = map_offset + block_count * 4u;

    std::vector<uint8_t> img(static_cast<size_t>(image_size), 0);

    std::memcpy(img.data() + kMagicOffset, kMagic, 8);
    // The image is unencrypted (the caller holds no retail key) and its
    // integrity is on: the tree below covers every stored block, so the header
    // must not carry the flag that says it was disabled.
    WriteU32LE(img.data() + kOffVolumeFlags, kFlagReadOnly | kFlagEncryptionDisabled);
    WriteU32LE(img.data() + kOffFormatVersion, 3);
    WriteU64LE(img.data() + kOffDriveSize, image_size);
    for (size_t i = 0; i < 16; ++i) {
        img[kOffContentId + i] = static_cast<uint8_t>(0xA0u + i);
    }
    WriteU32LE(img.data() + kOffContentType, content_type);
    WriteU32LE(img.data() + kOffEmbeddedXvdLen, 0);
    WriteU64LE(img.data() + kOffUserDataOffset, kMinHeaderSize);
    WriteU64LE(img.data() + kOffUserDataLength, user_data.size());

    if (!user_data.empty()) {
        std::memcpy(img.data() + kMinHeaderSize, user_data.data(), user_data.size());
    }

    // Level 0 is one SHA-256 per stored block; every level above it is one
    // SHA-256 per node page of the level below, written as that level is built.
    std::vector<std::array<uint8_t, 32>> digests(static_cast<size_t>(block_count));
    for (uint64_t b = 0; b < block_count; ++b) {
        if (!ComputeSha256Bytes(img.data() + kMinHeaderSize + b * kXvdPageSize, kXvdPageSize,
                                digests[static_cast<size_t>(b)])) {
            return {};
        }
    }

    uint64_t level_base = 0;  // the node index this level starts at
    std::array<uint8_t, 32> root{};
    for (size_t level = 0; level < level_nodes.size(); ++level) {
        const uint64_t nodes = level_nodes[level];
        std::vector<std::array<uint8_t, 32>> parents(static_cast<size_t>(nodes));
        for (uint64_t n = 0; n < nodes; ++n) {
            std::vector<uint8_t> page(kHashNodePageSize, 0);
            for (uint64_t e = 0; e < kHashFanout; ++e) {
                const uint64_t child = n * kHashFanout + e;
                if (child >= digests.size()) break;
                std::memcpy(page.data() + e * kHashDigestSize,
                            digests[static_cast<size_t>(child)].data(), kHashDigestSize);
            }
            std::memcpy(img.data() + tree_offset + (level_base + n) * kHashNodePageSize,
                        page.data(), kHashNodePageSize);
            if (!ComputeSha256Bytes(page.data(), page.size(), parents[static_cast<size_t>(n)])) {
                return {};
            }
        }
        level_base += nodes;
        digests = std::move(parents);
        root = digests.front();
    }
    std::memcpy(img.data() + kOffIntegrityRootHash, root.data(), kHashDigestSize);

    std::memcpy(img.data() + kOffIntegrityMagic, kIntegrityMagic, 8);
    WriteU32LE(img.data() + kOffHashTreeLevels, static_cast<uint32_t>(level_nodes.size()));
    WriteU32LE(img.data() + kOffHashTreeFanout, kHashFanout);
    WriteU64LE(img.data() + kOffHashTreeOffset, tree_offset);
    WriteU64LE(img.data() + kOffHashTreeLength, tree_length);
    WriteU32LE(img.data() + kOffBlockMapEntries, static_cast<uint32_t>(block_count));
    WriteU64LE(img.data() + kOffBlockMapOffset, map_offset);
    for (uint64_t i = 0; i < block_count; ++i) {
        WriteU32LE(img.data() + map_offset + i * 4u, map[static_cast<size_t>(i)]);
    }

    return img;
}

Status XvdContainer::BuildEncryptedSyntheticXvd(
    const std::vector<uint8_t>& user_data,
    const std::array<uint8_t, 16>& cik,
    std::vector<uint8_t>& out_image,
    uint32_t content_type) {
    const size_t padded_len = ((user_data.size() + kXvdPageSize - 1u) / kXvdPageSize) * kXvdPageSize;
    std::vector<uint8_t> plain(std::max<size_t>(padded_len, kXvdPageSize), 0);
    if (!user_data.empty()) {
        std::memcpy(plain.data(), user_data.data(), user_data.size());
    }

    out_image = BuildSyntheticXvd(plain, content_type, true);
    WriteU64LE(out_image.data() + kOffUserDataLength, user_data.size());

    std::array<uint8_t, 16> cid{};
    for (size_t i = 0; i < 16; ++i) cid[i] = out_image[kOffContentId + i];

    const size_t num_pages = plain.size() / kXvdPageSize;
    for (size_t pg = 0; pg < num_pages; ++pg) {
        uint8_t iv[16];
        BuildPageIv(cid, pg, iv);
        if (!Aes128CbcCrypt(true, cik, iv, plain.data() + pg * kXvdPageSize,
                            out_image.data() + kMinHeaderSize + pg * kXvdPageSize, kXvdPageSize)) {
            return Status::Error(StatusCode::NotImplemented, "AES-128-CBC provider unavailable");
        }
    }
    return Status::Ok();
}

}  // namespace blackwall
