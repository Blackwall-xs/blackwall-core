// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// F37: the XVD container's integrity and mutable block-mapping surface.
//
// The synthetic containers this test builds carry a SHA-256 hash tree over
// their stored 4 KiB blocks and a mutable logical-block to physical-block
// table, in the layout `src/loader/xvd_container.cpp` documents.  Nothing here
// claims anything about a retail image: the tree and the table are this
// parser's own layout on caller-keyed and unencrypted containers, and retail
// key acquisition stays out of scope (ADR 0003).  What is checked is the
// promise the read path makes: a stored block that does not match the tree is
// refused instead of returned, and a block that is remapped is read from where
// the mutable table says it is.

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/loader/xvd_container.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_xvd_container] FAILED: " #cond                  \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                       \
    do {                                                                        \
        const auto _a = (a);                                                    \
        const auto _b = (b);                                                    \
        if (!(_a == _b)) {                                                      \
            std::cerr << "[test_xvd_container] FAILED: " #a " == " #b           \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__ \
                      << "\n";                                                  \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

constexpr uint64_t kBlock = blackwall::XvdContainer::kBlockSize;

// A payload whose every block is distinct, so a block read from the wrong
// place cannot be mistaken for the right one.
std::vector<uint8_t> BlockPayload(uint64_t blocks) {
    std::vector<uint8_t> data(static_cast<size_t>(blocks * kBlock), 0);
    for (uint64_t b = 0; b < blocks; ++b) {
        for (uint64_t i = 0; i < kBlock; ++i) {
            data[static_cast<size_t>(b * kBlock + i)] =
                static_cast<uint8_t>(((b + 1u) * 37u + i * 11u) & 0xFFu);
        }
    }
    return data;
}

std::vector<uint8_t> SliceOf(const std::vector<uint8_t>& data, uint64_t offset, uint64_t size) {
    return std::vector<uint8_t>(data.begin() + static_cast<size_t>(offset),
                                data.begin() + static_cast<size_t>(offset + size));
}

int StatusIs(const blackwall::Status& status, blackwall::StatusCode expected) {
    if (status.code == expected) return 0;
    std::cerr << "[test_xvd_container] status " << static_cast<int>(status.code)
              << " instead of " << static_cast<int>(expected) << ": " << status.message
              << "\n";
    return 1;
}

// 1. A container whose hash tree verifies: every stored block reads back, and
//    the read path counts the blocks it checked against the root hash.
int TestValidHashTree() {
    const std::vector<uint8_t> payload = BlockPayload(8);
    const std::vector<uint8_t> image =
        blackwall::XvdContainer::BuildSyntheticXvdWithIntegrity(payload);
    SX_CHECK(!image.empty());

    blackwall::XvdContainer xvd;
    SX_CHECK(xvd.OpenBytes(image).ok());
    SX_CHECK(xvd.Header().has_data_integrity);
    SX_CHECK(xvd.Header().user_data_length == payload.size());

    const blackwall::XvdIntegrityInfo& info = xvd.Integrity();
    SX_CHECK(info.present);
    SX_CHECK(info.hash_tree_present);
    SX_CHECK_EQ(info.hash_tree_fanout, blackwall::XvdContainer::kHashTreeFanout);
    SX_CHECK_EQ(info.hash_tree_levels, 1u);
    SX_CHECK_EQ(info.hash_tree_length, 4096ull);
    SX_CHECK(info.block_map_present);
    SX_CHECK_EQ(info.block_map_entries, 8u);
    const std::array<uint8_t, 32> zero_root{};
    SX_CHECK(info.root_hash != zero_root);

    std::vector<uint8_t> read_back;
    SX_CHECK(xvd.ReadUserData(0, payload.size(), read_back).ok());
    SX_CHECK(read_back == payload);
    SX_CHECK_EQ(xvd.IntegrityStats().pages_verified, 8u);
    SX_CHECK_EQ(xvd.IntegrityStats().verification_failures, 0u);

    // The last block, asked about by the offset the caller would read, verifies
    // on its own as well, and the whole-container pass checks every block once.
    SX_CHECK(xvd.VerifyBlockAt(7 * kBlock + 17).ok());
    SX_CHECK_EQ(xvd.IntegrityStats().pages_verified, 9u);
    SX_CHECK(xvd.VerifyHashTree().ok());
    SX_CHECK_EQ(xvd.IntegrityStats().pages_verified, 17u);
    SX_CHECK_EQ(xvd.IntegrityStats().verification_failures, 0u);
    SX_CHECK(xvd.VerifyBlockAt(payload.size()).code == blackwall::StatusCode::InvalidArgument);
    return 0;
}

// 2. 130 blocks need two levels (2 node pages, then 1), so the walk from a leaf
//    to the root hash crosses a level boundary and lands in the second node
//    page of level 0 for the last blocks.
int TestMultiLevelHashTree() {
    constexpr uint64_t kBlocks = 130;
    const std::vector<uint8_t> payload = BlockPayload(kBlocks);
    const std::vector<uint8_t> image =
        blackwall::XvdContainer::BuildSyntheticXvdWithIntegrity(payload);
    SX_CHECK(!image.empty());

    blackwall::XvdContainer xvd;
    SX_CHECK(xvd.OpenBytes(image).ok());
    SX_CHECK_EQ(xvd.Integrity().hash_tree_levels, 2u);
    SX_CHECK_EQ(xvd.Integrity().hash_tree_length, 3ull * 4096ull);

    std::vector<uint8_t> tail;
    SX_CHECK(xvd.ReadUserData((kBlocks - 1) * kBlock, kBlock, tail).ok());
    SX_CHECK(tail == SliceOf(payload, (kBlocks - 1) * kBlock, kBlock));

    std::vector<uint8_t> across;
    SX_CHECK(xvd.ReadUserData(127 * kBlock, 3 * kBlock, across).ok());
    SX_CHECK(across == SliceOf(payload, 127 * kBlock, 3 * kBlock));
    SX_CHECK_EQ(xvd.IntegrityStats().pages_verified, 4u);

    SX_CHECK(xvd.VerifyBlockAt((kBlocks - 1) * kBlock).ok());
    return 0;
}

// 3. A single flipped byte in a stored block is refused, whichever read path
//    reaches it, and the container says it refused it.  Turning the check off
//    returns the tampered bytes, which is what proves the tree caught them.
int TestTamperedPageRejected() {
    const std::vector<uint8_t> payload = BlockPayload(8);
    std::vector<uint8_t> image = blackwall::XvdContainer::BuildSyntheticXvdWithIntegrity(payload);
    SX_CHECK(!image.empty());

    constexpr size_t kTamperedBlock = 3;
    constexpr size_t kTamperedByte = 0x1000 + kTamperedBlock * 4096 + 9;
    image[kTamperedByte] ^= 0x5Au;

    blackwall::XvdContainer xvd;
    SX_CHECK(xvd.OpenBytes(image).ok());

    std::vector<uint8_t> out;
    SX_CHECK_EQ(StatusIs(xvd.ReadUserData(kTamperedBlock * kBlock, kBlock, out),
                         blackwall::StatusCode::ParseError),
                0);
    SX_CHECK_EQ(StatusIs(xvd.VerifyBlockAt(kTamperedBlock * kBlock),
                         blackwall::StatusCode::ParseError),
                0);
    SX_CHECK_EQ(xvd.IntegrityStats().verification_failures, 2u);

    // A range that spans the tampered block fails as a whole, and the blocks
    // around it still read.
    SX_CHECK(!xvd.ReadUserData(kTamperedBlock * kBlock - 512, 2 * kBlock, out).ok());
    SX_CHECK(xvd.ReadUserData(4 * kBlock, kBlock, out).ok());
    SX_CHECK(out == SliceOf(payload, 4 * kBlock, kBlock));

    // The demand-paged path goes through the same check.
    SX_CHECK(!xvd.ReadUserDataStreamed(kTamperedBlock * kBlock, kBlock, out).ok());

    // The whole-container pass stops at the same block.
    SX_CHECK_EQ(StatusIs(xvd.VerifyHashTree(), blackwall::StatusCode::ParseError), 0);

    // The check is the thing refusing it: with the check off the same read
    // returns the tampered bytes.
    xvd.SetIntegrityVerificationEnabled(false);
    SX_CHECK(xvd.ReadUserData(kTamperedBlock * kBlock, kBlock, out).ok());
    std::vector<uint8_t> expected = SliceOf(payload, kTamperedBlock * kBlock, kBlock);
    expected[9] ^= 0x5Au;
    SX_CHECK(out == expected);
    xvd.SetIntegrityVerificationEnabled(true);
    SX_CHECK(!xvd.ReadUserData(kTamperedBlock * kBlock, kBlock, out).ok());
    return 0;
}

// 4. The mutable table is parsed and applied: a reversed table makes logical
//    block 0 read stored block 3, and a runtime remap moves it again without
//    rechanging the tree, because the tree describes where the bytes are
//    stored rather than which logical block reads them.
int TestMutableBlockRemap() {
    const std::vector<uint8_t> payload = BlockPayload(4);
    const std::vector<uint32_t> reversed{3, 2, 1, 0};
    const std::vector<uint8_t> image =
        blackwall::XvdContainer::BuildSyntheticXvdWithIntegrity(payload, 1, reversed);
    SX_CHECK(!image.empty());

    blackwall::XvdContainer xvd;
    SX_CHECK(xvd.OpenBytes(image).ok());
    SX_CHECK(xvd.HasBlockMap());
    const std::vector<uint32_t>& map = xvd.BlockMap();
    SX_CHECK_EQ(map.size(), 4u);
    SX_CHECK(map[0] == 3u && map[1] == 2u && map[2] == 1u && map[3] == 0u);

    std::vector<uint8_t> out;
    SX_CHECK(xvd.ReadUserData(0, kBlock, out).ok());
    SX_CHECK(out == SliceOf(payload, 3 * kBlock, kBlock));
    SX_CHECK(xvd.ReadUserData(2 * kBlock, kBlock, out).ok());
    SX_CHECK(out == SliceOf(payload, 1 * kBlock, kBlock));
    SX_CHECK_EQ(xvd.IntegrityStats().pages_verified, 2u);
    SX_CHECK_EQ(xvd.IntegrityStats().verification_failures, 0u);

    // A streamed read of logical block 0 lands on stored block 3 too.
    SX_CHECK(xvd.ReadUserDataStreamed(0, kBlock, out).ok());
    SX_CHECK(out == SliceOf(payload, 3 * kBlock, kBlock));

    // The runtime remap: logical block 0 now reads stored block 0, and the
    // resident page the stream just kept is dropped rather than served stale.
    SX_CHECK(xvd.MapMutableBlock(0, 0).ok());
    SX_CHECK_EQ(xvd.IntegrityStats().block_remaps, 1u);
    SX_CHECK(xvd.ReadUserDataStreamed(0, kBlock, out).ok());
    SX_CHECK(out == SliceOf(payload, 0, kBlock));

    // Out-of-range remaps are refused, not clamped.
    SX_CHECK(xvd.MapMutableBlock(4, 0).code == blackwall::StatusCode::InvalidArgument);
    SX_CHECK(xvd.MapMutableBlock(0, 4).code == blackwall::StatusCode::InvalidArgument);
    SX_CHECK_EQ(xvd.IntegrityStats().block_remaps, 1u);

    // A remap onto a stored block with other content changes what the logical
    // block reads, and the tree still passes it: it describes the stored block.
    SX_CHECK(xvd.MapMutableBlock(1, 0).ok());
    SX_CHECK(xvd.ReadUserData(kBlock, kBlock, out).ok());
    SX_CHECK(out == SliceOf(payload, 0, kBlock));
    return 0;
}

// 5. A container without a descriptor is read exactly as it was before: no
//    tree, no table, and the two new entry points say so instead of guessing.
int TestLegacyContainerUnchanged() {
    std::vector<uint8_t> payload(5000);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>((i * 7u + 13u) & 0xFFu);
    }
    const std::vector<uint8_t> image = blackwall::XvdContainer::BuildSyntheticXvd(payload);

    blackwall::XvdContainer xvd;
    SX_CHECK(xvd.OpenBytes(image).ok());
    SX_CHECK(!xvd.Integrity().present);
    SX_CHECK(!xvd.HasHashTree());
    SX_CHECK(!xvd.HasBlockMap());
    SX_CHECK_EQ(StatusIs(xvd.VerifyHashTree(), blackwall::StatusCode::UnsupportedFormat), 0);
    SX_CHECK(xvd.BlockMap().empty());

    std::vector<uint8_t> out;
    SX_CHECK(xvd.ReadUserData(0, payload.size(), out).ok());
    SX_CHECK(out == payload);
    SX_CHECK_EQ(StatusIs(xvd.VerifyBlockAt(0), blackwall::StatusCode::UnsupportedFormat), 0);
    SX_CHECK_EQ(StatusIs(xvd.MapMutableBlock(0, 0), blackwall::StatusCode::UnsupportedFormat), 0);
    SX_CHECK_EQ(xvd.IntegrityStats().pages_verified, 0u);
    return 0;
}

// 6. A payload that is not a whole number of blocks is padded to one, and the
//    padding is never handed out: the caller still sees its own 5000 bytes.
int TestUnpaddedTail() {
    std::vector<uint8_t> payload(5000);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>((i * 29u + 3u) & 0xFFu);
    }
    const std::vector<uint8_t> image =
        blackwall::XvdContainer::BuildSyntheticXvdWithIntegrity(payload);
    SX_CHECK(!image.empty());

    blackwall::XvdContainer xvd;
    SX_CHECK(xvd.OpenBytes(image).ok());
    SX_CHECK_EQ(xvd.Integrity().block_map_entries, 2u);
    SX_CHECK_EQ(xvd.Header().user_data_length, payload.size());

    std::vector<uint8_t> out;
    SX_CHECK(xvd.ReadUserData(0, payload.size(), out).ok());
    SX_CHECK(out == payload);

    // The last 904 bytes live in the second block, whose tail is padding.
    SX_CHECK(xvd.ReadUserData(4096, 904, out).ok());
    SX_CHECK(out == SliceOf(payload, 4096, 904));
    SX_CHECK(xvd.ReadUserData(5000, 1, out).code == blackwall::StatusCode::InvalidArgument);
    SX_CHECK_EQ(xvd.IntegrityStats().pages_verified, 3u);
    return 0;
}

// 7. A block map that is not a permutation of the stored blocks is refused by
//    the builder rather than quietly written into an image that loses data.
int TestBuilderRejectsBadMap() {
    const std::vector<uint8_t> payload = BlockPayload(3);
    SX_CHECK(blackwall::XvdContainer::BuildSyntheticXvdWithIntegrity(payload, 1, {0, 1}).empty());
    SX_CHECK(blackwall::XvdContainer::BuildSyntheticXvdWithIntegrity(payload, 1, {0, 0, 1}).empty());
    SX_CHECK(blackwall::XvdContainer::BuildSyntheticXvdWithIntegrity(payload, 1, {0, 1, 3}).empty());
    SX_CHECK(!blackwall::XvdContainer::BuildSyntheticXvdWithIntegrity(payload, 1, {2, 0, 1}).empty());
    return 0;
}

// 8. The file-backed half: the block map is read from disk once the image is
//    open, the tree is walked from disk on every read, and a flipped byte on
//    disk is refused the same way an in-memory one is.
int TestFileBackedContainer() {
    const std::vector<uint8_t> payload = BlockPayload(3);
    const std::vector<uint32_t> rotated{1, 2, 0};
    const std::vector<uint8_t> image =
        blackwall::XvdContainer::BuildSyntheticXvdWithIntegrity(payload, 1, rotated);
    SX_CHECK(!image.empty());

    const std::filesystem::path dir =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "test_xvd_container_tmp";
    std::filesystem::create_directories(dir);
    const std::filesystem::path good_path = dir / "hashtree.xvd";
    {
        std::ofstream ofs(good_path, std::ios::binary);
        SX_CHECK(ofs.good());
        ofs.write(reinterpret_cast<const char*>(image.data()),
                  static_cast<std::streamsize>(image.size()));
    }

    blackwall::XvdContainer xvd;
    SX_CHECK(xvd.OpenFile(good_path.string()).ok());
    SX_CHECK_EQ(xvd.BlockMap().size(), 3u);
    std::vector<uint8_t> out;
    SX_CHECK(xvd.ReadUserData(0, kBlock, out).ok());
    SX_CHECK(out == SliceOf(payload, kBlock, kBlock));

    std::vector<uint8_t> tampered = image;
    tampered[0x1000 + 2 * 4096 + 41] ^= 0xFFu;
    const std::filesystem::path bad_path = dir / "hashtree-tampered.xvd";
    {
        std::ofstream ofs(bad_path, std::ios::binary);
        SX_CHECK(ofs.good());
        ofs.write(reinterpret_cast<const char*>(tampered.data()),
                  static_cast<std::streamsize>(tampered.size()));
    }

    blackwall::XvdContainer bad;
    SX_CHECK(bad.OpenFile(bad_path.string()).ok());
    // Logical block 1 maps to stored block 2, which is the tampered one.
    SX_CHECK_EQ(StatusIs(bad.ReadUserData(kBlock, kBlock, out),
                         blackwall::StatusCode::ParseError),
                0);
    SX_CHECK(bad.ReadUserData(0, kBlock, out).ok());

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return 0;
}

// 9. A container whose tree is intact but whose root hash was replaced fails
//    every block it is asked for, so the descriptor itself is part of the
//    check rather than a decoration.
int TestTamperedRootHash() {
    std::vector<uint8_t> image =
        blackwall::XvdContainer::BuildSyntheticXvdWithIntegrity(BlockPayload(4));
    SX_CHECK(!image.empty());
    image[0x290] ^= 0x01u;  // the first byte of the root hash

    blackwall::XvdContainer xvd;
    SX_CHECK(xvd.OpenBytes(image).ok());
    std::vector<uint8_t> out;
    SX_CHECK_EQ(StatusIs(xvd.ReadUserData(0, kBlock, out), blackwall::StatusCode::ParseError), 0);
    SX_CHECK(xvd.IntegrityStats().verification_failures > 0u);
    return 0;
}

}  // namespace

int main() {
    int failed = 0;
    failed += TestValidHashTree();
    failed += TestMultiLevelHashTree();
    failed += TestTamperedPageRejected();
    failed += TestMutableBlockRemap();
    failed += TestLegacyContainerUnchanged();
    failed += TestUnpaddedTail();
    failed += TestBuilderRejectsBadMap();
    failed += TestFileBackedContainer();
    failed += TestTamperedRootHash();

    if (failed != 0) {
        std::cerr << "[test_xvd_container] " << failed << " check group(s) failed\n";
        return 1;
    }
    std::cout << "[test_xvd_container] XVD hash tree and mutable block map checks passed.\n";
    return 0;
}
