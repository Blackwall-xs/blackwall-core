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
// and consumed by `Free`. It is stable for the life of the slab: `RetireUnusedSlabs`
// compacts the slab table but never reuses or renumbers a live slab's id, so a
// `slab_id` obtained from `Allocate` remains valid for `Free` even after
// retirement. Look up the slab by `slab_id`, never by table index.
//
// `PlacedShadowSlabAllocator` vs `ShadowSlabPool` (include/blackwall/gpu/coherence.h):
// both carve small shadow buffers out of large slabs, but they are different
// layers and are intentionally kept separate (Issue #700, Finding 1):
//
//   * ShadowSlabPool is the thread-safe, device-facing pool used by the D3D12
//     coherence layer. It guards its state with a mutex, addresses slabs by a
//     stable uint32_t slot that is never reused after Trim, answers with an
//     outcome enum (Placed/Standalone/Refused), keeps an explicit live-placement
//     table, and exposes Release/Trim/Reset/GetStats. It is the runtime D3D12
//     shadow slab pool (see coherence.h:1753-1855 and coherence.cpp:2893-3090).
//
//   * PlacedShadowSlabAllocator is the thread-hostile, device-free allocator for
//     small shadow allocations (Issue #682). One allocator serves one lane and
//     the caller serializes on the lane's own lock. It answers with Status, uses
//     an int64_t slab_id, compacts the slab table in RetireUnusedSlabs (hence
//     the stable-id lookup above), and exposes Allocate/Free/RetireUnusedSlabs/Stats.
//
// Neither duplicates the other: removing PlacedShadowSlabAllocator would drop
// the Issue #682 lane allocator this issue fixes; removing ShadowSlabPool would
// break the D3D12 coherence layer that relies on its mutex, Trim and live table.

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

// The retention cap: a new slab may be created while
// `kept_slab_bytes + slab_bytes <= 2 * live_slab_bytes + kRetainedSlabHeadroomBytes`.
// With `live_slab_bytes == 0` the headroom alone (64 MiB) already covers a
// 16 MiB slab, so an empty allocator can always create its first slab.
inline std::size_t RetainedSlabCapBytes(std::size_t live_slab_bytes) {
    // Guard `2 * live_slab_bytes` against overflow: a live set that large
    // means the cap is effectively unbounded, so allow creation.
    if (live_slab_bytes > (std::size_t(-1) - kRetainedSlabHeadroomBytes) / 2) {
        return std::size_t(-1);
    }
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

// One slab the allocator keeps. `slab_id` is a stable handle assigned at
// creation and never renumbered, even when `RetireUnusedSlabs` compacts the
// slab table. The slab's position in `slabs_` is not its id.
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

// One live slab sub-allocation, kept so `Free` validates the exact
// `(slab_id, offset, size_bytes)` before mutating free lists or byte
// accounting. This rejects forged ranges and double-frees cleanly.
struct LiveAllocation {
    std::int64_t slab_id = kNullSlabId;
    std::size_t offset = 0;
    std::size_t size_bytes = 0;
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

// `PlacedShadowSlabAllocator` manages abstract slabs of `slab_bytes`. A slab is
// carved from a first-fit free-block interval list; the handed-out offset is
// aligned to the requested alignment, splitting any head-prefix free block
// before the aligned allocation and any tail free block after it. `Free`
// returns a block and coalesces adjacent free blocks. `RetireUnusedSlabs()`
// drops the completely empty slabs.
class PlacedShadowSlabAllocator {
public:
    // `slab_bytes` is the size of every slab the allocator creates; it must be
    // a power of two and at least `kDefaultShadowAlignment`. It is also forced
    // to be at least `kSmallShadowThresholdBytes` so no sub-allocation can
    // exceed a slab. `alignment` is the default alignment `Allocate` uses when
    // the caller asks for none.
    PlacedShadowSlabAllocator(std::size_t slab_bytes = kDefaultShadowSlabBytes,
                              std::size_t alignment = kDefaultShadowAlignment);

    PlacedShadowSlabAllocator(const PlacedShadowSlabAllocator&) = delete;
    PlacedShadowSlabAllocator& operator=(const PlacedShadowSlabAllocator&) = delete;

    // Allocate `size_bytes` at `alignment` (a power of two; defaults to the
    // constructor's alignment). Rejects `size_bytes == 0`, a non-power-of-two
    // `alignment`, and any overflow with `StatusCode::InvalidArgument`.
    //
    // `aligned_size > kSmallShadowThresholdBytes` is served as
    // `AllocationKind::StandaloneCommit` without touching a slab. An
    // `aligned_size` larger than a slab cannot be slab-served and falls back to
    // StandaloneCommit when the retention cap refuses a new slab.
    //
    // Otherwise first-fit over the existing slabs' free blocks, aligning the
    // offset and splitting the head-prefix and tail free blocks around the
    // aligned allocation. When no existing slab has space, a new slab is
    // created while the retention cap allows it; otherwise the allocation
    // falls back to `AllocationKind::StandaloneCommit`.
    //
    // May allocate memory (slab table / live table), so it can throw
    // `std::bad_alloc`; it is deliberately not `noexcept`.
    Status Allocate(std::size_t size_bytes, std::size_t alignment,
                    SlabAllocation* out);

    // Allocate `size_bytes` at the constructor's default alignment.
    Status Allocate(std::size_t size_bytes, SlabAllocation* out) {
        return Allocate(size_bytes, alignment_, out);
    }

    // Free a previous allocation. Slab allocations validate the exact live
    // `(slab_id, offset, size_bytes)` against the live-allocation table before
    // mutating free lists or `live_slab_bytes_`, rejecting forged ranges and
    // double-frees with `StatusCode::InvalidArgument`. Standalone allocations
    // decrement `live_standalone_bytes`. May allocate memory (live-table
    // removal can compact); deliberately not `noexcept`.
    Status Free(const SlabAllocation& alloc);

    // Retire every completely empty slab, returning the number retired.
    // Compacts the slab table without renumbering any live slab's `slab_id`.
    // May allocate memory (table move); deliberately not `noexcept`.
    std::size_t RetireUnusedSlabs();

    SlabAllocatorStats Stats() const noexcept;

    std::size_t slab_bytes() const noexcept { return slab_bytes_; }
    std::size_t alignment() const noexcept { return alignment_; }

private:
    // Create one slab and append it to the slab table. Returns its new stable
    // id. May allocate memory (vector push); deliberately not `noexcept`.
    std::int64_t NewSlab();

    // First-fit search over existing slabs. Returns the slab index and the free
    // block into which `aligned_size` fits at `alignment`, or nullopt when none
    // fits. The block must hold the aligned offset plus the aligned size.
    struct Fit {
        std::size_t slab_index;
        std::size_t free_block_index;
    };
    std::optional<Fit> FindFit(std::size_t aligned_size, std::size_t alignment);

    // Locate the slab table position for a stable `slab_id`, or nullopt when
    // no slab carries that id (e.g. after RetireUnusedSlabs compacted the table
    // or the id was never issued). Never use table index as slab_id.
    std::optional<std::size_t> FindSlabIndex(std::int64_t slab_id) const;

    void Coalesce(Slab& slab) noexcept;

    bool IsPowerOfTwo(std::size_t v) const noexcept {
        return v != 0 && (v & (v - 1)) == 0;
    }

    std::size_t AlignUp(std::size_t v, std::size_t a) const noexcept {
        return (v + a - 1) & ~(a - 1);
    }

    std::size_t slab_bytes_;
    std::size_t alignment_;
    std::vector<Slab> slabs_;
    // Live slab sub-allocations, keyed implicitly by (slab_id, offset, size).
    std::vector<LiveAllocation> live_allocations_;
    std::size_t live_slab_bytes_ = 0;
    std::size_t live_standalone_bytes_ = 0;
    std::size_t standalone_count_ = 0;
    std::size_t fallback_count_ = 0;
    std::int64_t next_slab_id_ = 0;
};

}  // namespace blackwall::gpu
