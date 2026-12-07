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

constexpr size_t kXvdPageSize = 4096;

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
    return Status::Ok();
}

Status XvdContainer::OpenBytes(std::vector<uint8_t> data) {
    Status st = ParseHeaderFromBytes(data.data(), data.size());
    if (!st.ok()) {
        return st;
    }
    path_.clear();
    backing_bytes_ = std::move(data);
    memory_backed_ = true;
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
    // region, decrypted when the image is, and short at the end of it so the
    // read-ahead there knows to stop.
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

constexpr size_t kXvdPageSize = 4096;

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

}  // namespace blackwall
