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
// History: `ShadowSlabPool` lived beside this allocator in coherence.h as a
// second slab pool (ADR 0005, docs/plan/adr/0005-two-shadow-slab-allocators.md).
// Issue #765 gave this allocator its first runtime call site (the D3D12.X shim
// carves small shadow staging buffers from it behind
// BLACKWALL_SHADOW_SLAB_ALLOCATOR), so the duplicate ShadowSlabPool was removed
// and this is the single slab pool.
//
// The allocator is device-free: slabs are abstract bookkeeping and the caller
// materialises one host resource per stable slab id. One allocator serves one
// allocation lane and the caller serializes on the lane's own lock. It answers
// with Status, uses stable int64_t slab ids that survive table compaction in
// RetireUnusedSlabs (hence the stable-id lookup below), and exposes
// Allocate/Free/RetireUnusedSlabs/Stats.

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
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

    // True when `slab_id` names a slab the allocator still keeps (false for a
    // retired slab, `kNullSlabId`, or an id never issued). Lets a caller
    // release the host resource behind each retired slab once.
    bool HasSlab(std::int64_t slab_id) const;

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

// ---------------------------------------------------------------------------
// Issue #999: 1536-byte aligned small-buffer GPU_UPLOAD sub-allocator
// ---------------------------------------------------------------------------
//
// A title issues thousands of small transient and upload buffers a frame, and
// one committed GPU_UPLOAD resource per buffer pays the host's per-allocation
// cost for every one of them. `GpuUploadSuballocator` packs the small buffers
// (at or under 48 KiB) into 4 MiB GPU_UPLOAD (CPU-visible VRAM) slabs carved on
// 1536-byte boundaries, the least common multiple of the small alignments the
// usual buffer kinds ask for (LCM(512, 256, 16, 12, 8, 4, 2, 1) = 1536), so a
// small buffer lands without a per-buffer pad. The allocator is device-free
// bookkeeping: a slab is an abstract record and the caller maps a slab id to
// the host GPU_UPLOAD resource it commits.
//
// A host without the GPU_UPLOAD heap (or a run that opted out) reports
// unavailable and every request answers a standalone commit instead, so the
// caller falls back to the committed path it had with nothing to undo. A
// buffer above the 48 KiB threshold is served standalone for the same reason.
// All public methods are thread-safe so concurrent recording threads can share
// one allocator. With the class B switch off the caller keeps its existing
// path and never calls this allocator.

inline constexpr uint64_t kGpuUploadSmallBufferMaxBytes = 48ull * 1024ull;         // 48 KiB
inline constexpr uint64_t kGpuUploadSuballocSlabBytes = 4ull * 1024ull * 1024ull;  // 4 MiB
// LCM(512, 256, 16, 12, 8, 4, 2, 1): every offset this allocator hands out is a
// multiple of it.
inline constexpr uint64_t kGpuUploadSuballocAlignment = 1536ull;

enum class GpuUploadSuballocKind : int {
    // Carved from a GPU_UPLOAD slab; `slab_id` and `offset` are meaningful.
    SlabSuballocation = 0,
    // Fallback: its own commit. `slab_id` is `kNullGpuUploadSlabId`.
    StandaloneCommit = 1,
};

inline constexpr uint64_t kNullGpuUploadSlabId = 0;

// The result of one `GpuUploadSuballocator::Allocate` call.
struct GpuUploadSuballocation {
    GpuUploadSuballocKind kind = GpuUploadSuballocKind::StandaloneCommit;
    uint64_t slab_id = kNullGpuUploadSlabId;  // stable slab handle, never reused
    uint64_t offset = 0;                      // multiple of alignment(), slab kind only
    uint64_t size_bytes = 0;                  // aligned size handed out
    uint64_t requested_bytes = 0;             // size the caller asked for
    uint64_t standalone_token = 0;            // matched by Free on the fallback kind
};

// What the sub-allocator has done, for a statistics call or a test.
struct GpuUploadSuballocStats {
    uint64_t slabs = 0;            // slabs kept right now
    uint64_t committed_bytes = 0;  // slabs * slab_bytes
    uint64_t allocations = 0;      // slab sub-allocations served
    uint64_t reuses = 0;           // served from a block a free had given back
    // First-fit wrapped back to an offset above which a slab had already handed
    // bytes out (a freed early block was reused before fresh tail bytes).
    uint64_t wrap_arounds = 0;
    uint64_t frees = 0;        // slab sub-allocations freed
    uint64_t coalesces = 0;    // adjacent free blocks merged on free
    uint64_t fallbacks = 0;    // served standalone (GPU_UPLOAD unavailable or too big)
    uint64_t refusals = 0;     // invalid requests refused
    uint64_t live_bytes = 0;   // bytes handed out in slabs and not freed
    uint64_t peak_live_bytes = 0;
};

class GpuUploadSuballocator {
public:
    // `slab_bytes` is the size of every GPU_UPLOAD slab the allocator carves;
    // `alignment` is the sub-allocation alignment (1536 bytes by default).
    // Both are normalised to a usable state: a zero or undersized slab becomes
    // `kGpuUploadSuballocSlabBytes`, a zero alignment becomes
    // `kGpuUploadSuballocAlignment`.
    explicit GpuUploadSuballocator(uint64_t slab_bytes = kGpuUploadSuballocSlabBytes,
                                   uint64_t alignment = kGpuUploadSuballocAlignment);

    GpuUploadSuballocator(const GpuUploadSuballocator&) = delete;
    GpuUploadSuballocator& operator=(const GpuUploadSuballocator&) = delete;

    // Whether the GPU_UPLOAD heap is available on this host. When false every
    // request answers `GpuUploadSuballocKind::StandaloneCommit`, so the caller
    // falls back cleanly to the committed path.
    void SetGpuUploadAvailable(bool available) noexcept;
    bool gpu_upload_available() const noexcept;

    // Sub-allocates `bytes` on the alignment. A zero request is refused and
    // counted. A request at or under `kGpuUploadSmallBufferMaxBytes` while
    // GPU_UPLOAD is available is carved from a 1536-byte-aligned free block of a
    // 4 MiB slab (first-fit, creating a slab when none fits); anything larger or
    // a host without GPU_UPLOAD falls back to `StandaloneCommit` with a unique
    // `standalone_token` that `Free` validates.
    Status Allocate(uint64_t bytes, GpuUploadSuballocation& out);

    // Frees a previous allocation. A slab sub-allocation validates the exact
    // live (slab_id, offset, size_bytes) before mutating free lists, so a
    // double free or forged range is refused and counted. A standalone fallback
    // validates its (standalone_token, size_bytes).
    Status Free(const GpuUploadSuballocation& alloc);

    // Retires every wholly free slab and answers the bytes given back.
    uint64_t Trim();

    GpuUploadSuballocStats GetStats() const;

    // Drops every slab, live record and counter; slab ids restart after it.
    void Clear();

    uint64_t slab_bytes() const noexcept;
    uint64_t alignment() const noexcept;
    uint64_t SlabCount() const;
    bool HasSlab(uint64_t slab_id) const;

private:
    struct FreeBlock {
        uint64_t offset = 0;
        uint64_t size = 0;
    };

    struct Slab {
        uint64_t slab_id = kNullGpuUploadSlabId;
        uint64_t size = 0;
        uint64_t high_water = 0;  // highest end offset handed out so far
        uint64_t last_offset = 0; // offset of the most recent allocation
        bool had_allocation = false;
        std::vector<FreeBlock> free_blocks;  // sorted, coalesced
    };

    struct LiveRecord {
        uint64_t slab_id = kNullGpuUploadSlabId;
        uint64_t offset = 0;
        uint64_t size_bytes = 0;
    };

    struct StandaloneRecord {
        uint64_t token = 0;
        uint64_t size_bytes = 0;
    };

    Slab* FindSlabLocked(uint64_t slab_id);
    const Slab* FindSlabLocked(uint64_t slab_id) const;
    void CoalesceLocked(Slab& slab);
    GpuUploadSuballocation AllocateStandaloneLocked(uint64_t aligned_size, uint64_t requested);
    uint64_t AlignUp(uint64_t value, uint64_t alignment) const noexcept;

    mutable std::mutex mutex_;
    uint64_t slab_bytes_;
    uint64_t alignment_;
    std::atomic<bool> gpu_upload_available_{true};
    std::vector<Slab> slabs_;
    std::vector<LiveRecord> live_;
    std::vector<StandaloneRecord> standalones_;
    uint64_t next_slab_id_ = 1;
    uint64_t next_standalone_token_ = 1;
    GpuUploadSuballocStats stats_;
};

// ---------------------------------------------------------------------------
// Issue #999: background standing copy slabs
// ---------------------------------------------------------------------------
//
// A mirrored staging copy of a small resource (under 1 MiB) had its bytes
// allocated and zeroed on the recording thread, so the first copy of each
// frame paid for the allocation and the zero fill on the caller's thread. A
// standing set of pre-allocated, pre-zeroed slabs kept by a background worker
// hands a ready slab to the recording thread instead, and a released slab goes
// back to the worker to be zeroed again before it is handed out.
//
// Concurrent recording threads that need a slab while the standing set is being
// filled share a single maker: the first thread becomes the maker of the refill
// and the others join the in-flight make (counted as dedup waiters) instead of
// each starting a make of their own, so one make runs no matter how many
// threads ask at once. With the class B switch off the caller keeps its
// on-thread allocation and zero-fill path.

inline constexpr uint64_t kStandingCopySlabBytes = 1ull << 20;             // 1 MiB
inline constexpr uint64_t kStandingCopyRequestLimitBytes = 1ull << 20;     // requests are < 1 MiB
inline constexpr uint32_t kStandingCopyDefaultCount = 4;

// A handed-out standing copy slab: its stable id and capacity in bytes.
struct StandingCopySlab {
    uint64_t slab_id = 0;
    uint64_t bytes = 0;
    bool valid() const noexcept { return slab_id != 0; }
};

struct StandingCopySlabStats {
    uint64_t slabs_made = 0;        // slabs allocated so far
    uint64_t slabs_zeroed = 0;      // slabs prepared (allocated or re-zeroed)
    uint64_t zeroed_bytes = 0;      // bytes zero-filled across every preparation
    uint64_t background_makes = 0;  // slabs prepared by the background worker
    uint64_t foreground_makes = 0;  // slabs prepared on a requesting thread
    uint64_t dedup_waiters = 0;     // concurrent requests that joined a make in flight
    uint64_t acquires = 0;          // slabs handed out
    uint64_t releases = 0;          // slabs returned
    uint64_t refusals = 0;          // invalid requests or releases refused
    uint64_t ready = 0;             // zeroed slabs standing ready right now
};

class BackgroundStandingCopySlabs {
public:
    explicit BackgroundStandingCopySlabs(uint64_t slab_bytes = kStandingCopySlabBytes,
                                         uint32_t standing_count = kStandingCopyDefaultCount);
    ~BackgroundStandingCopySlabs();
    BackgroundStandingCopySlabs(const BackgroundStandingCopySlabs&) = delete;
    BackgroundStandingCopySlabs& operator=(const BackgroundStandingCopySlabs&) = delete;

    // Starts the background worker that keeps `standing_count()` zeroed slabs
    // ready. Idempotent; refuses a pool configured with no standing slabs.
    Status Start();
    void Stop();
    bool running() const noexcept;

    // Tops the standing set back up to `standing_count()` zeroed slabs. Single
    // maker: the first caller makes and any concurrent caller joins the make in
    // flight (counted in `dedup_waiters`) instead of starting another. A
    // released slab is re-zeroed before a new one is allocated. Answers the new
    // slabs this call allocated.
    uint64_t EnsureStanding();

    // Hands out a zeroed slab able to hold `bytes`. The request must be positive
    // and smaller than `kStandingCopyRequestLimitBytes` (1 MiB) and fit in one
    // slab; anything else is refused and counted. When no zeroed slab is
    // standing, the caller prepares one through the single-maker path.
    Status Acquire(uint64_t bytes, StandingCopySlab& out);

    // Returns a slab to the pool, which marks it for re-zeroing before it is
    // handed out again. A slab this pool did not hand out, or one already
    // returned, is refused and counted.
    Status Release(const StandingCopySlab& slab);

    // The mirrored staging bytes of a checked-out slab, zeroed when the slab
    // was handed out. Null when the id is unknown or the slab is not checked
    // out.
    uint8_t* SlabData(uint64_t slab_id);
    const uint8_t* SlabData(uint64_t slab_id) const;

    // How many bytes of a slab are non-zero: 0 right after a zeroed slab was
    // handed out, non-zero once the caller wrote into it.
    uint64_t NonZeroBytes(uint64_t slab_id) const;

    StandingCopySlabStats GetStats() const;
    uint64_t slab_bytes() const noexcept;
    uint32_t standing_count() const noexcept;

    // Optional hook run on the maker's thread after a slab is chosen for
    // preparation and before it is zeroed, so a test can hold one make in
    // flight and observe the concurrent callers that join it. Null (the
    // default) changes nothing.
    using MakeHook = std::function<void()>;
    void SetMakeHook(MakeHook hook);

private:
    struct Slab {
        uint64_t slab_id = 0;
        uint64_t bytes = 0;
        bool checked_out = false;
        std::vector<uint8_t> storage;
    };

    struct Preparation {
        bool is_new = true;
        uint64_t slab_id = 0;
        Slab* reused = nullptr;
    };

    // Picks the next slab to prepare: the oldest released slab needing a
    // re-zero, or a new slab id. Called with the lock held and `making_` set by
    // the caller.
    Preparation PickPreparationLocked();
    // Prepares one slab into the standing set. Called with the lock held and
    // `making_` set; releases the lock while the bytes are allocated and
    // zeroed, then re-acquires it.
    void PrepareOneLocked(std::unique_lock<std::mutex>& lock, Preparation prep, bool background);
    uint64_t EnsureStandingInternal(bool background);
    Slab* FindSlabLocked(uint64_t slab_id);
    const Slab* FindSlabLocked(uint64_t slab_id) const;
    void WorkerLoop();

    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    uint64_t slab_bytes_;
    uint32_t standing_count_;
    bool making_ = false;
    bool running_ = false;
    bool stop_ = false;
    std::thread worker_;
    std::vector<std::unique_ptr<Slab>> slabs_;  // stable addresses for SlabData
    std::vector<uint64_t> ready_;               // zeroed slabs ready to hand out
    std::vector<uint64_t> dirty_;               // released slabs needing a re-zero
    MakeHook make_hook_;
    uint64_t next_slab_id_ = 1;
    StandingCopySlabStats stats_;
};

}  // namespace blackwall::gpu
