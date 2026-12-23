// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace blackwall {

// Issue #404: a sparse 3-level radix table of page bits.
//
// The dirty-page journal needs to answer "which pages changed since the last
// ask" over address ranges that can span gigabytes while only a handful of
// pages are watched or written. A flat bitmap of the whole 48-bit address space
// is 8 GiB of bits; a map of every watched page turns a sparse scan into a walk
// of every entry. This table keeps a bit per 4 KiB host page and allocates only
// the branches that are used:
//
//   * level 0, the root, holds 512 pointers (9 index bits);
//   * level 1 holds 256 pointers per node (8 index bits);
//   * level 2 is a 64 KiB leaf bitmap (2^19 bits = 8192 64-bit words).
//
// 9 + 8 + 19 = 36 page-index bits, which at 4 KiB per page covers the whole
// 48-bit address space Windows and Linux lay user mappings in. A leaf is
// allocated the first time a page in its 2 GiB span is set and freed when its
// last bit clears, so the cost of a sparse table follows the pages it holds.
// Iteration walks the branches in address order and visits only the words that
// are non-zero.
class PageBits {
public:
    static constexpr uint32_t kPageShift = 12;
    static constexpr uint64_t kPageBytes = 1ull << kPageShift;
    static constexpr uint32_t kAddressBits = 48;
    static constexpr uint32_t kPageIndexBits = kAddressBits - kPageShift;  // 36
    static constexpr uint32_t kRootBits = 9;
    static constexpr uint32_t kMidBits = 8;
    static constexpr uint32_t kLeafBits = kPageIndexBits - kRootBits - kMidBits;  // 19
    static constexpr uint32_t kRootCount = 1u << kRootBits;   // 512
    static constexpr uint32_t kMidCount = 1u << kMidBits;     // 256
    static constexpr uint64_t kLeafBitCount = 1ull << kLeafBits;  // 524288 bits
    static constexpr size_t kLeafWordCount = static_cast<size_t>(kLeafBitCount / 64);
    static constexpr size_t kLeafBytes = kLeafWordCount * sizeof(uint64_t);  // 64 KiB
    static constexpr uint32_t kLevels = 3;

    static_assert(kRootCount * kMidCount * kLeafBitCount == (1ull << kPageIndexBits),
                  "the three levels cover the 36-bit page index");
    static_assert(kLeafBytes == 64u * 1024u, "a leaf is a 64 KiB bitmap");

    PageBits() = default;
    PageBits(PageBits&&) noexcept = default;
    PageBits& operator=(PageBits&&) noexcept = default;
    PageBits(const PageBits&) = delete;
    PageBits& operator=(const PageBits&) = delete;

    // Whether `address` is inside the 48-bit range this table indexes.
    static bool Covers(uint64_t address) noexcept {
        return (address >> kAddressBits) == 0;
    }

    // Issue #1065: allocates the leaf that holds `address` without setting its
    // bit, so a signal handler can later set the bit without allocating. Once
    // RetainLeaves is on, Clear keeps the allocated branches so that set stays
    // valid for the lifetime of the watch.
    bool Reserve(uint64_t address) {
        uint64_t page_index = 0;
        if (!PageIndex(address, page_index)) {
            return false;
        }
        const uint32_t root_index = RootIndexOf(page_index);
        const uint32_t mid_index = MidIndexOf(page_index);
        if (!root_) {
            root_ = std::make_unique<RootLevel>();
        }
        std::unique_ptr<MidLevel>& mid = (*root_)[root_index];
        if (!mid) {
            mid = std::make_unique<MidLevel>();
        }
        std::unique_ptr<LeafLevel>& leaf = mid->leaves[mid_index];
        if (!leaf) {
            leaf = std::make_unique<LeafLevel>();
            ++leaf_count_;
            ++mid->leaf_count;
        }
        return true;
    }

    // Keeps the allocated branches after their last bit clears. Used with
    // Reserve by the Linux signal backend, whose handler cannot allocate.
    void RetainLeaves(bool retain) noexcept { retain_leaves_ = retain; }

    // Sets the bit of a page whose leaf was reserved. Never allocates, so it is
    // async-signal-safe; answers false when the branch is missing or the bit
    // was already set.
    bool SetReserved(uint64_t address) noexcept {
        uint64_t page_index = 0;
        if (!PageIndex(address, page_index) || !root_) {
            return false;
        }
        const std::unique_ptr<MidLevel>& mid = (*root_)[RootIndexOf(page_index)];
        if (!mid) {
            return false;
        }
        const std::unique_ptr<LeafLevel>& leaf = mid->leaves[MidIndexOf(page_index)];
        if (!leaf) {
            return false;
        }
        const uint64_t leaf_index = LeafIndexOf(page_index);
        const size_t word_index = static_cast<size_t>(leaf_index >> 6);
        const uint64_t mask = 1ull << (leaf_index & 63u);
        if ((leaf->words[word_index] & mask) != 0) {
            return false;
        }
        leaf->words[word_index] |= mask;
        ++leaf->set_count;
        ++set_count_;
        return true;
    }

    // Sets the bit of the page holding `address`. Answers true when the bit was
    // clear and is set now, false when it was already set or the address is out
    // of range.
    bool Set(uint64_t address) {
        uint64_t page_index = 0;
        if (!PageIndex(address, page_index)) {
            return false;
        }
        const uint32_t root_index = RootIndexOf(page_index);
        const uint32_t mid_index = MidIndexOf(page_index);
        const uint64_t leaf_index = LeafIndexOf(page_index);
        if (!root_) {
            root_ = std::make_unique<RootLevel>();
        }
        std::unique_ptr<MidLevel>& mid = (*root_)[root_index];
        if (!mid) {
            mid = std::make_unique<MidLevel>();
        }
        std::unique_ptr<LeafLevel>& leaf = mid->leaves[mid_index];
        if (!leaf) {
            leaf = std::make_unique<LeafLevel>();
            ++leaf_count_;
            ++mid->leaf_count;
        }
        const size_t word_index = static_cast<size_t>(leaf_index >> 6);
        const uint64_t mask = 1ull << (leaf_index & 63u);
        if ((leaf->words[word_index] & mask) != 0) {
            return false;
        }
        leaf->words[word_index] |= mask;
        ++leaf->set_count;
        ++set_count_;
        return true;
    }

    // Clears the bit of the page holding `address`. Answers true when the bit
    // was set. Empty leaves and empty middle nodes are released as they empty.
    bool Clear(uint64_t address) {
        uint64_t page_index = 0;
        if (!PageIndex(address, page_index) || !root_) {
            return false;
        }
        const uint32_t root_index = RootIndexOf(page_index);
        std::unique_ptr<MidLevel>& mid = (*root_)[root_index];
        if (!mid) {
            return false;
        }
        const uint32_t mid_index = MidIndexOf(page_index);
        std::unique_ptr<LeafLevel>& leaf = mid->leaves[mid_index];
        if (!leaf) {
            return false;
        }
        const uint64_t leaf_index = LeafIndexOf(page_index);
        const size_t word_index = static_cast<size_t>(leaf_index >> 6);
        const uint64_t mask = 1ull << (leaf_index & 63u);
        if ((leaf->words[word_index] & mask) == 0) {
            return false;
        }
        leaf->words[word_index] &= ~mask;
        --leaf->set_count;
        --set_count_;
        if (!retain_leaves_ && leaf->set_count == 0) {
            leaf.reset();
            --leaf_count_;
            --mid->leaf_count;
        }
        if (!retain_leaves_ && mid->leaf_count == 0) {
            mid.reset();
        }
        return true;
    }

    // Whether the page holding `address` is set.
    bool Test(uint64_t address) const noexcept {
        uint64_t page_index = 0;
        if (!PageIndex(address, page_index) || !root_) {
            return false;
        }
        const std::unique_ptr<MidLevel>& mid = (*root_)[RootIndexOf(page_index)];
        if (!mid) {
            return false;
        }
        const std::unique_ptr<LeafLevel>& leaf = mid->leaves[MidIndexOf(page_index)];
        if (!leaf) {
            return false;
        }
        const uint64_t leaf_index = LeafIndexOf(page_index);
        const size_t word_index = static_cast<size_t>(leaf_index >> 6);
        const uint64_t mask = 1ull << (leaf_index & 63u);
        return (leaf->words[word_index] & mask) != 0;
    }

    // Visits every set bit in ascending address order. `fn` takes the page base
    // address (the address rounded down to the 4 KiB page). The callback must
    // not mutate the table; collect and clear afterwards when it has to.
    template <typename Fn>
    void ForEachSetBit(Fn&& fn) const {
        if (!root_) {
            return;
        }
        for (uint32_t root_index = 0; root_index < kRootCount; ++root_index) {
            const std::unique_ptr<MidLevel>& mid = (*root_)[root_index];
            if (!mid) {
                continue;
            }
            for (uint32_t mid_index = 0; mid_index < kMidCount; ++mid_index) {
                const std::unique_ptr<LeafLevel>& leaf = mid->leaves[mid_index];
                if (!leaf) {
                    continue;
                }
                for (size_t word_index = 0; word_index < kLeafWordCount; ++word_index) {
                    uint64_t word = leaf->words[word_index];
                    while (word != 0) {
                        const uint32_t bit = static_cast<uint32_t>(std::countr_zero(word));
                        const uint64_t leaf_index =
                            (static_cast<uint64_t>(word_index) << 6) | bit;
                        const uint64_t page_index =
                            (static_cast<uint64_t>(root_index) << (kMidBits + kLeafBits)) |
                            (static_cast<uint64_t>(mid_index) << kLeafBits) |
                            leaf_index;
                        fn(page_index << kPageShift);
                        word &= word - 1;
                    }
                }
            }
        }
    }

    // Collects the set page base addresses into `out_pages` in ascending order.
    // The table is not modified.
    void CollectSetPages(std::vector<uint64_t>& out_pages) const {
        out_pages.clear();
        out_pages.reserve(set_count_);
        ForEachSetBit([&out_pages](uint64_t page) { out_pages.push_back(page); });
    }

    size_t SetBitCount() const noexcept { return set_count_; }
    size_t LeafCount() const noexcept { return leaf_count_; }
    bool Empty() const noexcept { return set_count_ == 0; }

    void ClearAll() noexcept {
        root_.reset();
        set_count_ = 0;
        leaf_count_ = 0;
    }

private:
    struct LeafLevel {
        std::array<uint64_t, kLeafWordCount> words{};
        uint32_t set_count = 0;
    };
    struct MidLevel {
        std::array<std::unique_ptr<LeafLevel>, kMidCount> leaves{};
        uint32_t leaf_count = 0;
    };
    using RootLevel = std::array<std::unique_ptr<MidLevel>, kRootCount>;

    static bool PageIndex(uint64_t address, uint64_t& out_page_index) noexcept {
        if (!Covers(address)) {
            return false;
        }
        out_page_index = address >> kPageShift;
        return true;
    }
    static uint32_t RootIndexOf(uint64_t page_index) noexcept {
        return static_cast<uint32_t>((page_index >> (kMidBits + kLeafBits)) &
                                     (kRootCount - 1));
    }
    static uint32_t MidIndexOf(uint64_t page_index) noexcept {
        return static_cast<uint32_t>((page_index >> kLeafBits) & (kMidCount - 1));
    }
    static uint64_t LeafIndexOf(uint64_t page_index) noexcept {
        return page_index & (kLeafBitCount - 1);
    }

    std::unique_ptr<RootLevel> root_;
    size_t set_count_ = 0;
    size_t leaf_count_ = 0;
    bool retain_leaves_ = false;
};

}  // namespace blackwall
