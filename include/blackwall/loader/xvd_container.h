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

class XvdContainer {
public:
    static constexpr size_t kMagicOffset = 0x200;
    static constexpr size_t kMinHeaderSize = 0x1000;
    static constexpr const char* kMagic = "msft-xvd";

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

private:
    Status ParseHeaderFromBytes(const uint8_t* data, size_t size);
    Status ReadRawRange(uint64_t abs_offset, uint64_t size, uint8_t* out_buf) const;

    std::string path_;
    std::vector<uint8_t> backing_bytes_;
    bool memory_backed_ = false;
    bool has_content_key_ = false;
    std::array<uint8_t, 16> content_key_{};
    XvdHeaderInfo header_{};
    // The resident page set of the demand-paged read path.  Mutable so the
    // streaming read can stay const like the plain one: the pages it brings
    // in and the counters it moves are the container's own cache, not part of
    // the image it parses.
    mutable io::StreamingPageFaultTracker streaming_pages_{};
};

}  // namespace blackwall
