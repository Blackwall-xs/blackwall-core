// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/io/streaming_pagefault.h"

namespace blackwall {

// Xbox Virtual Disk (XVD / XVC) header metadata.
// Retail Xbox Series X|S packages are encrypted XVDs; Blackwall parses the
// public header layout and supports reading unencrypted XVDs (e.g., Dev Mode /
// synthetic test containers) while cleanly reporting encrypted retail images.
struct XvdHeaderInfo {
    bool valid = false;
    uint32_t format_version = 0;
    uint32_t content_type = 0;
    uint32_t volume_flags = 0;
    uint64_t drive_size = 0;
    uint64_t user_data_offset = 0;
    uint64_t user_data_length = 0;
    uint32_t embedded_xvd_length = 0;
    bool is_encrypted = false;
    bool has_data_integrity = false;
    std::array<uint8_t, 16> content_id{};
    std::string magic;
};

// The integrity and block-mapping descriptor a container carries when its
// header names one.  A container with neither is read exactly as before: no
// page is hashed and logical block N is stored block N.
struct XvdIntegrityInfo {
    // True when the header carried a descriptor this parser accepted.
    bool present = false;
    // The hash tree over the stored user-data blocks.
    bool hash_tree_present = false;
    uint32_t hash_tree_levels = 0;
    uint32_t hash_tree_fanout = 0;
    uint64_t hash_tree_offset = 0;
    uint64_t hash_tree_length = 0;
    std::array<uint8_t, 32> root_hash{};
    // The mutable logical-block to physical-block table.
    bool block_map_present = false;
    uint32_t block_map_entries = 0;
    uint64_t block_map_offset = 0;
};

// What the container's read path verified and remapped.  The counters are
// deterministic: the same reads over the same image always report the same
// numbers.
struct XvdIntegrityStats {
    // Stored blocks checked against the hash tree.
    uint64_t pages_verified = 0;
    // Stored blocks the hash tree refused.
    uint64_t verification_failures = 0;
    // Runtime block remaps applied to the mutable table.
    uint64_t block_remaps = 0;
};

class XvdContainer {
public:
    static constexpr size_t kMagicOffset = 0x200;
    static constexpr size_t kMinHeaderSize = 0x1000;
    static constexpr const char* kMagic = "msft-xvd";

    // The user-data block ("page") the hash tree and the block map work in.
    static constexpr uint32_t kBlockSize = 4096;
    // SHA-256 digests per 4 KiB hash-tree node page (32 bytes each).
    static constexpr uint32_t kHashTreeFanout = 128;
    // The deepest hash tree this parser accepts (retail images use 1 to 3).
    static constexpr uint32_t kMaxHashTreeLevels = 8;

    // Volume flag bits (publicly documented XVD header flags).
    static constexpr uint32_t kFlagReadOnly = 1u << 0;
    static constexpr uint32_t kFlagEncryptionDisabled = 1u << 1;
    static constexpr uint32_t kFlagDataIntegrityDisabled = 1u << 2;

    Status OpenFile(const std::string& path);
    Status OpenBytes(std::vector<uint8_t> data);

    bool IsOpen() const { return header_.valid; }
    const XvdHeaderInfo& Header() const { return header_; }
    const std::string& Path() const { return path_; }

    // Supplies a 128-bit Content Key (CIK) for decrypting encrypted XVC/XVD user-data pages.
    void SetContentKey(const std::array<uint8_t, 16>& cik);
    void ClearContentKey();

    // Computes SHA-256 of the user-data region (requires decryption key if encrypted).
    Status ComputeUserDataSha256(std::array<uint8_t, 32>& out_digest) const;

    // The integrity and block-mapping descriptor, and whether it is there.
    const XvdIntegrityInfo& Integrity() const { return integrity_; }
    bool HasHashTree() const { return integrity_.hash_tree_present; }
    bool HasBlockMap() const { return integrity_.block_map_present; }

    // Whether a read hashes the stored blocks it touches against the tree.  On
    // when the container carries one, so a tampered page cannot be read by
    // default; a caller that wants the raw bytes can turn it off.
    void SetIntegrityVerificationEnabled(bool enabled) { verify_integrity_ = enabled; }
    bool IntegrityVerificationEnabled() const { return verify_integrity_; }

    // Verifies, against the root hash, the stored block that backs the logical
    // user-data offset.  Fails with UnsupportedFormat when the container has no
    // hash tree and with ParseError when the block does not match.
    Status VerifyBlockAt(uint64_t user_data_offset) const;

    // Walks the whole hash tree: every stored block is hashed and walked up its
    // own path to the root, and the first block that does not match ends the
    // pass.  A load-time integrity check, at the cost of hashing the container.
    Status VerifyHashTree() const;

    // The logical-block to physical-block table.  Empty when the container
    // carries none, in which case logical block N is stored block N.
    const std::vector<uint32_t>& BlockMap() const { return block_map_; }

    // Maps a logical block of the mutable region onto another stored block at
    // runtime, as a title does to its mutable data, and drops the resident
    // streaming pages so the next read sees the new block.
    Status MapMutableBlock(uint32_t logical_block, uint32_t physical_block);

    const XvdIntegrityStats& IntegrityStats() const { return integrity_stats_; }

    // Reads bytes from the user-data region of the XVD (decrypting if CIK is set).
    Status ReadUserData(uint64_t offset, uint64_t size, std::vector<uint8_t>& out_data) const;

    // Reads the same region the way a streaming title does: the 4 KiB pages a
    // range touches are faulted in on demand, kept resident inside the
    // tracker's budget and counted.  Pages that are still resident are served
    // without touching the image again.
    Status ReadUserDataStreamed(uint64_t offset, uint64_t size, std::vector<uint8_t>& out_data) const;

    // The demand-paged view of this container, and its counters.
    const io::StreamingPageFaultTracker& StreamingPages() const { return streaming_pages_; }
    io::StreamingPageFaultTracker& StreamingPages() { return streaming_pages_; }

    // Builds an unencrypted synthetic XVD image in memory for autonomous testing.
    static std::vector<uint8_t> BuildSyntheticXvd(
        const std::vector<uint8_t>& user_data,
        uint32_t content_type = 1,
        bool mark_encrypted = false);

    // Builds an AES-128-CBC encrypted synthetic XVD image (4 KB pages) for testing.
    static Status BuildEncryptedSyntheticXvd(
        const std::vector<uint8_t>& user_data,
        const std::array<uint8_t, 16>& cik,
        std::vector<uint8_t>& out_image,
        uint32_t content_type = 1);

    // Builds an unencrypted synthetic XVD whose user data is page-padded and
    // carry a SHA-256 hash tree over the stored blocks, plus a mutable block
    // map.  `block_map` is the physical block each logical block reads from and
    // has to be a permutation of [0, block_count); empty means the identity.
    // Rejects a map that is not a permutation by returning an empty image.
    static std::vector<uint8_t> BuildSyntheticXvdWithIntegrity(
        const std::vector<uint8_t>& user_data,
        uint32_t content_type = 1,
        const std::vector<uint32_t>& block_map = {});

private:
    Status ParseHeaderFromBytes(const uint8_t* data, size_t size);
    Status ReadRawRange(uint64_t abs_offset, uint64_t size, uint8_t* out_buf) const;
    // Reads the mutable block map the header names, once the backing store is known.
    Status LoadMutableBlockMap();
    // Maps a logical block through the mutable table (identity when there is none).
    uint32_t ResolvePhysicalBlock(uint64_t logical_block) const;
    // The number of user-data blocks the container describes, and the bytes of
    // the stored user-data region (padding included).
    uint64_t UserDataBlockCount() const;
    uint64_t StoredUserDataBytes() const;
    // Whether the read path hashes the stored blocks it touches.
    bool VerifyingPages() const {
        return integrity_.hash_tree_present && verify_integrity_ && header_.has_data_integrity;
    }
    // Reads one stored block, verifies it against the hash tree when enabled and
    // decrypts it when the image is encrypted.
    Status ReadLogicalBlock(uint64_t logical_block, std::vector<uint8_t>& out_block) const;
    // Hashes one stored block and walks the tree up to the root hash.
    Status VerifyStoredBlock(uint64_t physical_block, const uint8_t* block_bytes) const;

    std::string path_;
    std::vector<uint8_t> backing_bytes_;
    bool memory_backed_ = false;
    bool has_content_key_ = false;
    std::array<uint8_t, 16> content_key_{};
    XvdHeaderInfo header_{};
    XvdIntegrityInfo integrity_{};
    // Node pages per hash-tree level, level 0 first, as the descriptor laid them out.
    std::vector<uint64_t> hash_level_nodes_{};
    std::vector<uint32_t> block_map_{};
    bool verify_integrity_ = true;
    mutable XvdIntegrityStats integrity_stats_{};
    // The resident page set of the demand-paged read path.  Mutable so the
    // streaming read can stay const like the plain one: the pages it brings
    // in and the counters it moves are the container's own cache, not part of
    // the image it parses.
    mutable io::StreamingPageFaultTracker streaming_pages_{};
};

}  // namespace blackwall
