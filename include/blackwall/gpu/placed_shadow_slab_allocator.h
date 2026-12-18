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
// `PlacedShadowSlabAllocator` vs `ShadowSlabPool`
// (include/blackwall/gpu/coherence.h:1792-1860, src/gpu/coherence.cpp:2893-3091):
// both carve small shadow buffers out of large slabs, and both are unwired. No
// runtime path calls either one. `ShadowSlabPool` is exercised only by
// tests/test_f80_hierarchical_writewatch.cpp and `PlacedShadowSlabAllocator`
// only by tests/test_placed_shadow_slab_allocator.cpp; the D3D12.X shim does
// not call the F80 slab pool yet (docs/AAA_READINESS.md, F80 entry). Both stay
// in the tree for now under ADR 0005
// (docs/plan/adr/0005-two-shadow-slab-allocators.md), which also binds the
// follow-up: whichever allocator gets the first runtime call site becomes the
// single slab pool and the other is removed.
//
//   * ShadowSlabPool is the thread-safe pool owned by the coherence layer. It
//     guards its state with a mutex, addresses slabs by a stable uint32_t slot
//     that Trim never reuses, keeps an explicit live-placement table, answers
//     with an outcome enum (Placed/Standalone/Refused), and exposes
//     Release/Trim/Reset/GetStats.
//
//   * PlacedShadowSlabAllocator is the thread-hostile, device-free allocator for
//     small shadow allocations (Issue #682). One allocator serves one lane and
//     the caller serializes on the lane's own lock. It answers with Status, uses
//     stable int64_t slab ids that survive table compaction in
//     RetireUnusedSlabs (hence the stable-id lookup above), and exposes
//     Allocate/Free/RetireUnusedSlabs/Stats.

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
    // Opaque per-allocation handle for StandaloneCommit, matched by `Free`;
    // zero for SlabAllocation. A standalone allocation has no slab or offset,
    // so this token gives each one an identity a double free cannot borrow.
    std::size_t standalone_token = 0;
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
    // Allocations served as StandaloneCommit: above the small-shadow threshold
    // or refused a new slab by the retention cap.
    std::size_t fallback_count = 0;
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
    // `AllocationKind::StandaloneCommit` without touching a slab. The
    // constructor normalizes `slab_bytes` to at least
    // `kSmallShadowThresholdBytes`, so every allocation at or below the
    // threshold can be slab-served.
    //
    // Otherwise first-fit over the existing slabs' free blocks, aligning the
    // offset and splitting the head-prefix and tail free blocks around the
    // aligned allocation. When no existing slab has space, a new slab is
    // created while the retention cap allows it; otherwise the allocation
    // falls back to `AllocationKind::StandaloneCommit`. Every standalone
    // allocation carries a unique `standalone_token` that `Free` validates.
    // Returns `StatusCode::OutOfMemory` if the standalone byte accounting
    // would overflow.
    //
    // May allocate memory (slab table, free lists and live tables), so it can
    // throw `std::bad_alloc`; it is deliberately not `noexcept`. Capacity is
    // reserved before any state changes, so a throw leaves the allocator as it
    // was.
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
    // validate the exact live `(standalone_token, size_bytes, alignment)` (and
    // `slab_id == kNullSlabId`, `offset == 0`) against the live standalone
    // table and reject a double free or forged size the same way. May allocate
    // memory (the freed block joins a slab free list that can grow); the slot
    // is reserved before any mutation. Deliberately not `noexcept`.
    Status Free(const SlabAllocation& alloc);

    // Retire every completely empty slab, returning the number retired.
    // Compacts the slab table without renumbering any live slab's `slab_id`;
    // a kept slab is moved only when its table position changes. Deliberately
    // not `noexcept`.
    std::size_t RetireUnusedSlabs();

    SlabAllocatorStats Stats() const noexcept;

    std::size_t slab_bytes() const noexcept { return slab_bytes_; }
    std::size_t alignment() const noexcept { return alignment_; }

private:
    // Create one slab and append it to the slab table. Returns its new stable
    // id. May allocate memory (vector push); deliberately not `noexcept`.
    std::int64_t NewSlab();

    // Record one standalone allocation and answer its unique token. The live
    // record is pushed before any accounting changes, so a throw changes no
    // state. Returns `OutOfMemory` when the byte accounting would overflow.
    Status AllocateStandalone(std::size_t aligned_size, std::size_t alignment,
                              SlabAllocation* out);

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

    // One live standalone allocation, kept so Free validates the exact token,
    // size and alignment before mutating standalone accounting.
    struct StandaloneRecord {
        std::size_t token = 0;
        std::size_t size_bytes = 0;
        std::size_t alignment = 0;
    };

    std::size_t slab_bytes_;
    std::size_t alignment_;
    std::vector<Slab> slabs_;
    // Live slab sub-allocations, keyed implicitly by (slab_id, offset, size).
    std::vector<LiveAllocation> live_allocations_;
    // Live standalone allocations, matched by (token, size_bytes, alignment).
    std::vector<StandaloneRecord> live_standalones_;
    std::size_t live_slab_bytes_ = 0;
    std::size_t live_standalone_bytes_ = 0;
    std::size_t standalone_count_ = 0;
    std::size_t fallback_count_ = 0;
    std::int64_t next_slab_id_ = 0;
    std::size_t next_standalone_token_ = 1;
};

}  // namespace blackwall::gpu
