// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #682 - a device-free slab sub-allocator for small shadow allocations.
//
// A title makes many small GPU shadow buffers (a 256-byte constant here, a
// 4 KiB vertex range there, an indirect argument list after that), and each
// of them used to be its own committed resource - the host's per-allocation
// cost paid for every one of them. This allocator commits abstract 16 MiB
// slabs and carves them into blocks, handing a released block back out and
// counting the reuse. Anything larger than 1 MiB does not fit the slab path
// and falls back to a standalone commit instead.
//
// The allocator is thread-hostile by design: one slab allocator serves one
// allocation lane, and the caller serializes on the lane's own lock. Bookkeeping
// lives here (slab ids, free-block intervals with coalescing, the
// live/kept byte accounting and the retention cap), while a concrete backend
// maps a `slab_id` to real device memory.
//
// All sizes are in bytes. `slab_id` is an opaque handle handed out by `Allocate`
// and consumed by `Free`.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::gpu {

// Sizes the allocator is built around, in bytes.
inline constexpr std::size_t kSmallShadowThresholdBytes = 1024ull * 1024ull;            // 1 MiB
inline constexpr std::size_t kDefaultShadowSlabBytes = 16ull * 1024ull * 1024ull;       // 16 MiB
inline constexpr std::size_t kDefaultShadowAlignment = 64ull * 1024ull;                 // 64 KiB
inline constexpr std::size_t kRetainedSlabHeadroomBytes = 64ull * 1024ull * 1024ull;    // 64 MiB

// The retention cap: a new 16 MiB slab may be created while
// `kept_slab_bytes + slab_bytes <= 2 * live_slab_bytes + kRetainedSlabHeadroomBytes`.
// With `live_slab_bytes == 0` the headroom alone (64 MiB) already covers a
// 16 MiB slab, so an empty allocator can always create its first slab.
inline std::size_t RetainedSlabCapBytes(std::size_t live_slab_bytes) {
    return 2 * live_slab_bytes + kRetainedSlabHeadroomBytes;
}

// How an allocation was served.
enum class AllocationKind : int {
    // Carved out of a slab; `slab_id` and `offset` are meaningful.
    SlabAllocation = 0,
    // Too large for a slab; a standalone commit of its own. `slab_id` is
    // `kNullSlabId` and `offset` is meaningless.
    StandaloneCommit = 1,
};

inline constexpr std::int64_t kNullSlabId = -1;

// The result of one `Allocate` call.
struct SlabAllocation {
    AllocationKind kind = AllocationKind::StandaloneCommit;
    std::int64_t slab_id = kNullSlabId;
    std::size_t offset = 0;          // meaningful only for SlabAllocation
    std::size_t size_bytes = 0;      // the aligned size handed out
    std::size_t alignment = 0;       // the alignment the caller asked for
};

// One slab the allocator keeps. `slab_id` is its index into the slab table.
struct Slab {
    std::int64_t slab_id = kNullSlabId;
    std::size_t size_bytes = 0;
    // Free blocks, each `[offset, offset + size)`, kept sorted and coalesced.
    struct FreeBlock {
        std::size_t offset = 0;
        std::size_t size = 0;
    };
    std::vector<FreeBlock> free_blocks;
};

// Aggregate stats the allocator answers.
struct SlabAllocatorStats {
    std::size_t slab_count = 0;            // slabs currently kept
    std::size_t kept_slab_bytes = 0;       // slab_count * slab_bytes
    std::size_t live_slab_bytes = 0;       // bytes handed out in slabs and not freed
    std::size_t standalone_count = 0;      // live standalone allocations
    std::size_t live_standalone_bytes = 0; // bytes committed standalone and not freed
    std::size_t fallback_count = 0;        // allocations that fell back to StandaloneCommit
};

// `PlacedShadowSlabAllocator` manages abstract 16 MiB slabs. A slab is a block
// of `size_bytes` carved from a free-block interval list; `Free` returns a
// block and coalesces adjacent free blocks. `RetireUnusedSlabs()` drops the
// completely empty slabs.
class PlacedShadowSlabAllocator {
public:
    // `slab_bytes` is the size of every slab the allocator creates; it must be
    // a power of two and at least `kDefaultShadowAlignment`. `alignment` is the
    // default alignment `Allocate` uses when the caller asks for none.
    PlacedShadowSlabAllocator(std::size_t slab_bytes = kDefaultShadowSlabBytes,
                              std::size_t alignment = kDefaultShadowAlignment);

    PlacedShadowSlabAllocator(const PlacedShadowSlabAllocator&) = delete;
    PlacedShadowSlabAllocator& operator=(const PlacedShadowSlabAllocator&) = delete;

    // Allocate `size_bytes` at `alignment` (a power of two; defaults to the
    // constructor's alignment). Rejects `size_bytes == 0`, a non-power-of-two
    // `alignment`, and any overflow with `StatusCode::InvalidArgument`.
    //
    // `aligned_size > kSmallShadowThresholdBytes` is served as
    // `AllocationKind::StandaloneCommit` without touching a slab.
    //
    // Otherwise first-fit over the existing slabs' free blocks, splitting the
    // remainder free block. When no existing slab has space, a new slab is
    // created while the retention cap allows it; otherwise the allocation falls
    // back to `AllocationKind::StandaloneCommit`.
    Status Allocate(std::size_t size_bytes, std::size_t alignment,
                    SlabAllocation* out) noexcept;

    // Allocate `size_bytes` at the constructor's default alignment.
    Status Allocate(std::size_t size_bytes, SlabAllocation* out) noexcept {
        return Allocate(size_bytes, alignment_, out);
    }

    // Free a previous allocation. Slab allocations validate `slab_id` and range,
    // mark the block free, coalesce adjacent free blocks, and decrement
    // `live_slab_bytes`. Standalone allocations decrement
    // `live_standalone_bytes`. Returns `StatusCode::InvalidArgument` for a
    // `SlabAllocation` whose `slab_id` or range does not match a live block.
    Status Free(const SlabAllocation& alloc) noexcept;

    // Retire every completely empty slab, returning the number retired.
    std::size_t RetireUnusedSlabs() noexcept;

    SlabAllocatorStats Stats() const noexcept;

    std::size_t slab_bytes() const noexcept { return slab_bytes_; }
    std::size_t alignment() const noexcept { return alignment_; }

private:
    // Create one slab and append it to the slab table. Returns its new id.
    std::int64_t NewSlab() noexcept;

    // First-fit search over existing slabs; returns the slab index and the free
    // block to carve from, or nullopt when none fits.
    struct Fit {
        std::size_t slab_index;
        std::size_t free_block_index;
    };
    std::optional<Fit> FindFit(std::size_t aligned_size) noexcept;

    bool IsPowerOfTwo(std::size_t v) const noexcept {
        return v != 0 && (v & (v - 1)) == 0;
    }

    std::size_t AlignUp(std::size_t v, std::size_t a) const noexcept {
        return (v + a - 1) & ~(a - 1);
    }

    void Coalesce(Slab& slab) noexcept;

    std::size_t slab_bytes_;
    std::size_t alignment_;
    std::vector<Slab> slabs_;
    std::size_t live_slab_bytes_ = 0;
    std::size_t live_standalone_bytes_ = 0;
    std::size_t standalone_count_ = 0;
    std::size_t fallback_count_ = 0;
    std::size_t next_slab_id_ = 0;
};

}  // namespace blackwall::gpu
