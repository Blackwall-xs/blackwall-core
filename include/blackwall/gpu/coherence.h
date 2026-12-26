// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The host's side of the console's memory model.
//
//  * a write watch: the pages the title wrote since the last time they were
//    asked for, so that only those are copied to the host's copy of the
//    memory (the console's shadow) and back;
//  * the shadow buffers themselves: the host's copy of the guest's memory,
//    keyed by the guest's GPU address;
//  * the ranges one submission copies from that copy to the host's resource,
//    and the range one readback copies back, bounded by the resource itself;
//  * the clamping of the arguments of an indirect draw or dispatch: the
//    console counts are bounded by the buffers they name, and a count past
//    the end would have the hardware read past it;
//  * the console's raw descriptors (32 or 64 bytes) decoded into the host's.

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/placed_shadow_slab_allocator.h"
#include "blackwall/gpu/streamed_buffer_range_pool.h"
#include "blackwall/kernel/xmem_mapping.h"

namespace blackwall {
class UnifiedMemoryManager;
struct XMemChange;
}  // namespace blackwall

namespace blackwall::gpu {

// A range of a region, in bytes from its start.
struct DirtyRange {
    uint64_t offset = 0;
    uint64_t size = 0;
};

// ---------------------------------------------------------------------------
// The hierarchical two-level write watch (stage F80): the shapes
// ---------------------------------------------------------------------------
//
// Two costs a bring-up run keeps paying on the path a shadow's dirty bytes
// take, and the two-level watch that answers both:
//
//  * one lock over every watched page and one journal over every dirty range.
//    The kernel's read-only watch holds one mutex over the whole process's
//    watched pages, and the shadow buffers kept one journal per shadow with no
//    lock of their own. A title with several threads writing memory contends
//    on the one lock whatever pages each thread touches, because the lock does
//    not know the writes are miles apart.
//  * a refresh pass that walks a region page by page to learn what changed.
//    A shadow of 256 MiB holds 4096 console pages, and a pass that scans them
//    all pays for the scan even when the title wrote one page of one corner.
//
// The first level is the striping: the address space is cut into 64 MiB
// stripes and each stripe keeps its own lock and its own journal, so two
// threads writing two stripes apart never meet. The second level is the
// super-chunk: every 2 MiB of a region (32 x 64 KiB console pages) carries a
// monotonic write counter the watch never resets, and a refresh pass reads
// one counter per super-chunk - an atomic load, O(1) whatever the region's
// size - and skips the super-chunks whose counter has not moved since the
// pass last looked.

// The 64 address stripes, and the bytes one stripe covers. A stripe is
// `((offset / kWatchShardBytes) % kWatchShardCount)`, so two addresses 4 GiB
// apart share a stripe and two addresses 64 MiB apart never do.
inline constexpr uint32_t kWatchShardCount = 64;
inline constexpr uint64_t kWatchShardBytes = 64ull * 1024ull * 1024ull;

// The console page the watch journals in, and the super-chunk that groups
// them: 2 MiB is 32 x 64 KiB.
inline constexpr uint64_t kWatchConsolePageBytes = 64ull * 1024ull;
inline constexpr uint64_t kWatchSuperChunkBytes = 2ull * 1024ull * 1024ull;
inline constexpr uint32_t kWatchSuperChunkPages = 32;

// The stripe of `offset`, and the super-chunk of `offset` within its region.
uint32_t WriteWatchShardOf(uint64_t offset) noexcept;
uint32_t WriteWatchSuperChunkOf(uint64_t offset) noexcept;

class ShardedWriteWatchJournal;

// A region of memory whose writes the host watches.
//
// The host's `MEM_WRITE_WATCH` pages report the writes of a thread that
// goes through them; the pages are watched one by one, so a region of
// `MEM_WRITE_WATCH` memory answers with the pages that were written since
// the last time they were asked for.
class WriteWatch {
public:
    WriteWatch() = default;
    ~WriteWatch();
    WriteWatch(const WriteWatch&) = delete;
    WriteWatch& operator=(const WriteWatch&) = delete;

    // Whether the host can watch writes at all.
    static bool Supported();

    // Allocates `size` bytes of watched memory.
    Status Allocate(size_t size);

    // Frees the memory.
    void Release();

    void* base() const { return base_; }
    size_t size() const { return size_; }
    bool allocated() const { return base_ != nullptr; }

    // The ranges the title wrote since the last call; the watch is reset,
    // so the next call reports only what was written after it.
    Status TakeDirtyRanges(std::vector<DirtyRange>& out);

    // The same ranges without the reset (F71): the caller that only asks
    // whether anything is pending - the upload debounce does - keeps the
    // writes for the next real take, so a deferred upload never consumes the
    // dirty state it is not uploading yet.
    Status PeekDirtyRanges(std::vector<DirtyRange>& out);

    // Issue #1018: the page buffer and coalescing buffer reused across reads.
    size_t ReadScratchCapacity() const { return read_addresses_.capacity(); }

private:
    void* base_ = nullptr;
    size_t size_ = 0;
    std::vector<void*> read_addresses_;
    std::vector<DirtyRange> coalesced_scratch_;

    // The one read both the take and the peek run: `reset` decides whether
    // GetWriteWatch rearms the watch by the same read (its RESET flag does
    // that atomically with the query, so a write that lands while the caller
    // copies is already owned by the next take, and nothing is ever lost).
    Status ReadRanges(bool reset, std::vector<DirtyRange>& out);
};

// The host's copy of the guest's memory, keyed by the guest's GPU address.
//
// The console keeps a copy of the memory a shader may write to, so that a
// copy of the title's own (the CPU's view) and the GPU's agree; the host
// keeps the same for the memory the title fills and the GPU reads.
class ShadowBuffers {
public:
    ShadowBuffers() = default;
    ~ShadowBuffers();
    ShadowBuffers(const ShadowBuffers&) = delete;
    ShadowBuffers& operator=(const ShadowBuffers&) = delete;

    // The shadow of the `size` bytes of the guest's memory at `guest_va`,
    // made on the first ask.
    Status Acquire(uint64_t guest_va, uint64_t size, uint32_t* out_handle);

    // The ranges the title wrote into the guest's memory since the last
    // call, translated into the shadow's own coordinates.
    Status TakeDirtyRanges(uint64_t guest_va, std::vector<DirtyRange>& out);

    // The bytes of the guest's memory that the shadow holds, copied out.
    Status ReadBack(uint64_t guest_va, uint64_t offset, uint64_t size, void* dst);

    // Marks `[offset, offset + size)` of the shadow of the guest's memory at
    // `guest_va` as written. A caller that watches the pages a title wrote
    // itself - the memory layer's read-only watch over a section view, which
    // the host's write watch cannot cover - names them here, and the next
    // `TakeDirtyRanges` returns them beside its own.
    Status MarkDirty(uint64_t guest_va, uint64_t offset, uint64_t size);

    // The guest's memory is gone.
    void Forget(uint64_t guest_va);
    void Clear();

    // The number of shadows kept.
    size_t Count() const;

private:
    struct Entry {
        uint32_t handle = 0;
        uint64_t size = 0;
        uint64_t guest_va = 0;
        // The ranges the memory layer's read-only watch reported, striped
        // over the 64 address shards and counted per 2 MiB super-chunk by the
        // F80 journal.
        std::unique_ptr<ShardedWriteWatchJournal> journal;
        // The host's copy of the guest's memory.
        std::unique_ptr<WriteWatch> watch;
    };

    // The caller holds the entry's shard mutex.
    Entry* Find(uint64_t guest_va);
    // The shadow buffers are striped over the same 64 address shards the
    // write watch journals in: one lock per 64 MiB stripe, and a shadow's
    // whole record lives under the lock its own address names.
    std::vector<std::unique_ptr<Entry>> entries_[kWatchShardCount];
    mutable std::mutex mutex_[kWatchShardCount];
    std::atomic<uint32_t> next_handle_{1};
};

// A range of a resource, in bytes from its start, that a submission or a
// readback has to copy.
struct ShadowUploadRange {
    uint64_t offset = 0;
    uint64_t size = 0;
};

// The bytes one submission copies for one shadowed buffer.
//
// The console keeps the CPU's and the GPU's view of a buffer equal, so before a
// submission runs, the pages the title wrote since the last one are copied into
// the host's resource. Only those pages are copied: a buffer the title did not
// write costs no copy at all. Two ranges a few untouched bytes apart are joined,
// because one copy that spans the gap is cheaper than two commands.
//
// Each rule is applied here rather than left to the driver, which reports an
// out-of-range copy far from the title code that caused it:
//  - a resource size of zero is refused, and a range that starts at or past the
//    end of the resource is dropped, because it names no byte of it;
//  - a range that runs past the end is clamped to it, and one left with no
//    bytes is dropped;
//  - the ranges come back in order of offset, with nothing counted twice;
//  - `coalesce_bytes` is the gap two ranges may have and still be copied as one;
//  - `max_ranges` bounds how many copies one submission records. When the plan
//    would need more, the gap it is allowed to cross grows until the count fits,
//    so every dirty byte is still copied: a larger copy rather than a write the
//    GPU never sees. Zero means no bound.
Status PlanShadowUpload(
    uint64_t resource_size,
    const std::vector<DirtyRange>& dirty,
    uint64_t coalesce_bytes,
    size_t max_ranges,
    std::vector<ShadowUploadRange>& out);

// The range of a resource one readback copies back into the CPU's copy: the
// bytes asked for, clamped to the resource. A size of zero is the rest of the
// resource from `offset`.
//
// A readback reads what the GPU wrote, which the host's page watch does not
// report (a watched page reports the writes of a thread that goes through it,
// and a GPU write is not one), so the caller asks for the bytes explicitly. The
// bytes it names must be the resource's own: a start at or past the end is
// refused rather than clamped to nothing.
Status PlanShadowReadBack(
    uint64_t resource_size,
    uint64_t offset,
    uint64_t size,
    ShadowUploadRange& out);

// ---------------------------------------------------------------------------
// Chunked staging for a shadow (stage F30)
// ---------------------------------------------------------------------------
//
// A shadow used to hold one host upload buffer of the resource's whole size, so
// a buffer larger than the runner's staging ceiling could not be shadowed at
// all and a large one made the runner allocate a second copy of it in VRAM. The
// staging buffer is now bounded: the bytes a submission carries are copied
// through a buffer of at most `staging_bytes`, in pieces, so the size of a
// shadowed buffer no longer decides how much staging the runner needs.

// The staging a shadow's upload buffer is capped at: past this, a submission
// stages its bytes in several passes, each through the same bounded buffer.
inline constexpr uint64_t kShadowStagingChunkBytes = 4ull * 1024ull * 1024ull;

// Two dirty ranges closer together than `kShadowCoalesceBytes` are copied as one:
// a copy that spans a few untouched bytes costs less than a second copy command,
// and the host's write watch reports whole pages in the first place.
inline constexpr uint64_t kShadowCoalesceBytes = 4096;

// The copies one submission may record for one buffer. `PlanShadowUpload` grows
// its gap rather than drop a range, so this bounds the command count only.
inline constexpr uint64_t kMaxShadowRangesPerSubmit = 64;

// One copy a submission records: the range of the resource, where those bytes
// sit in the staging buffer, and which staging pass carries them. Copies of one
// pass may be staged together, because their staging extents do not overlap.
struct ShadowStageCopy {
    ShadowUploadRange range;
    uint64_t staging_offset = 0;
    uint32_t batch = 0;
};

// Splits `ranges` (already planned against the resource by PlanShadowUpload)
// into the copies a bounded staging buffer can carry.
//
//  - every byte of every range is carried exactly once, in order, and no copy
//    is larger than `staging_bytes`;
//  - the staging extents of one batch do not overlap, so a pass can be staged
//    with one Map and no later write can land on bytes a copy in the same pass
//    still reads;
//  - a range that does not fit in the rest of a batch starts the next one.
//
// A `staging_bytes` of zero, or no ranges at all, is refused rather than
// answered with a plan that copies nothing.
Status PlanChunkedShadowStaging(
    uint64_t resource_size,
    const std::vector<ShadowUploadRange>& ranges,
    uint64_t staging_bytes,
    std::vector<ShadowStageCopy>& out);

// ---------------------------------------------------------------------------
// Shadow residency under the device's own memory budget (stage F30)
// ---------------------------------------------------------------------------
//
// A shadow is a second copy of a title's bytes, so the runner may only keep as
// many as the device can spare. DXGI answers a budget per memory segment
// (`IDXGIAdapter3::QueryVideoMemoryInfo`); the runner keeps shadows inside a
// share of it and drops the least recently used one to make room, instead of
// refusing every buffer past a fixed total.

// The share of the budget shadows may occupy, in permille.
inline constexpr uint32_t kShadowBudgetPermille = 500;

// What one request for a shadow costs the pool.
struct ShadowResidencyDecision {
    // The shadow may be admitted, evicting `evict_bytes` of the oldest ones
    // first. False when the request can never fit, so it is refused rather than
    // paid for with the eviction of every other shadow.
    bool admit = false;
    uint64_t evict_bytes = 0;
    // The bytes the pool may hold under the budget it was asked about.
    uint64_t pool_limit = 0;
};

// Decides whether `request_bytes` may join a pool holding `used_bytes`.
//
//  - a budget of zero is a device that did not answer one: the pool falls back
//    to `hard_ceiling_bytes`, and an unknown ceiling admits the request un-
//    evicted (the hard per-buffer ceiling is applied by the caller);
//  - a request larger than the pool's whole limit is refused, because evicting
//    everything else would still not hold it;
//  - otherwise the request is admitted, and the bytes that have to be evicted
//    are the pool's overflow, which the caller pays by dropping its least
//    recently used shadows.
ShadowResidencyDecision DecideShadowResidency(
    uint64_t budget_bytes,
    uint64_t used_bytes,
    uint64_t request_bytes,
    uint64_t hard_ceiling_bytes);

// ---------------------------------------------------------------------------
// The GPU_UPLOAD backing mode for shadowed buffers (stage F63)
// ---------------------------------------------------------------------------
//
// A shadow copies the bytes the title wrote into the host's resource through a
// staging buffer and a copy command per submission. On a host whose D3D12
// serves a `D3D12_HEAP_TYPE_GPU_UPLOAD` resource - CPU-visible VRAM over
// Resizable BAR on a discrete board, plain L0 on an integrated one - the
// resource itself is one the CPU can write, so the staging buffer and the copy
// command are a round trip the host can skip: the dirty bytes are written
// straight into the mapped resource, and the GPU reads them where they were
// written. The staging path stays for every host without the feature, which is
// what the runner did before this stage, and a run opts out with
// `BLACKWALL_GPU_UPLOAD=0`.

// The most of one buffer the GPU_UPLOAD backing takes. The bound matches the
// per-buffer shadow ceiling the shim applies: a buffer past it is left to the
// title on whichever heap it asked for, because a second copy of its bytes is
// not something the runner holds either way.
inline constexpr uint64_t kGpuUploadMaxBufferBytes = 512ull << 20;

// Why a buffer did or did not take the GPU_UPLOAD backing. The distinction is
// what a report and a test read: a host without the feature and a run that
// opted out look the same from the outside and are not the same decision.
enum class GpuUploadBackingDecision {
    // The buffer takes the backing: its resource goes on a GPU_UPLOAD heap and
    // its shadow writes the dirty bytes straight into the mapped memory.
    kUse,
    // The run opted out with `BLACKWALL_GPU_UPLOAD=0`.
    kDisabledByEnv,
    // The device was never asked, or it answered no: the runtime predates
    // D3D12_OPTIONS16, or the driver has no Resizable BAR path.
    kUnsupported,
    // The feature is there and on, and this buffer does not take it: no bytes,
    // or more than `kGpuUploadMaxBufferBytes` of them.
    kRefused,
};

// Decides whether a buffer the runner is about to create takes the GPU_UPLOAD
// backing. `probed` and `supported` are the device's answer to
// D3D12_OPTIONS16::GPUUploadHeapSupported and whether that answer was read at
// all; `enabled` is the run's opt-out switch; `bytes` is the buffer's size.
GpuUploadBackingDecision DecideGpuUploadBacking(bool probed, bool supported, bool enabled,
                                                uint64_t bytes);

// Whether the run wants the GPU_UPLOAD backing at all. On unless the
// environment says otherwise: `BLACKWALL_GPU_UPLOAD=0` is the opt-out, and any
// other value, an empty one included, leaves the backing on. The device's own
// answer is a separate question the caller asks beside this one.
bool GpuUploadBackingEnabled();

// ---------------------------------------------------------------------------
// Issue #999: small-buffer GPU_UPLOAD sub-allocator and standing copy slabs
// ---------------------------------------------------------------------------
//
// Two fine-grained slab allocators sit behind class B switches, both off by
// default, so a run with the switches unset keeps the existing `VramSlabPool`
// and `PlacedShadowSlabAllocator` paths unchanged.
//
//  * `BLACKWALL_GPU_UPLOAD_SUBALLOC_SLABS` arms the 1536-byte aligned
//    small-buffer GPU_UPLOAD sub-allocator (`GpuUploadSuballocator`, beside the
//    placed shadow slab allocator): small buffers at or under 48 KiB are packed
//    into 4 MiB GPU_UPLOAD (CPU-visible VRAM) slabs and fall back cleanly to a
//    standalone commit when GPU_UPLOAD is unavailable (`DecideGpuUploadBacking`
//    says `kUnsupported`, `kDisabledByEnv` or `kRefused`).
//  * `BLACKWALL_STANDING_COPY_SLABS` arms the background standing copy slabs
//    (`BackgroundStandingCopySlabs`): a background worker pre-allocates and
//    zeroes the mirrored staging slabs that serve copies smaller than 1 MiB,
//    and concurrent recording threads share a single maker rather than each
//    starting a make of their own.
//
// Both switches are exact `1`: an absent, empty or other value leaves the
// mechanism off.

inline constexpr const char* kGpuUploadSuballocSlabsEnvVar =
    "BLACKWALL_GPU_UPLOAD_SUBALLOC_SLABS";
inline constexpr const char* kStandingCopySlabsEnvVar =
    "BLACKWALL_STANDING_COPY_SLABS";

// Exact "1" arms the small-buffer GPU_UPLOAD sub-allocator; any other value or
// unset leaves it off.
bool GpuUploadSuballocSlabsEnabled() noexcept;

// Exact "1" arms the background standing copy slabs; any other value or unset
// leaves it off.
bool StandingCopySlabsEnabled() noexcept;

// Where a small buffer the runner is about to place goes, once the class B
// switch and the host's GPU_UPLOAD answer are both known.
enum class GpuUploadSmallBufferRoute {
    // Packed into a 1536-byte-aligned 4 MiB GPU_UPLOAD slab.
    kSuballocSlab = 0,
    // A standalone commit: GPU_UPLOAD is unavailable, opted out or refused, or
    // the buffer is above the 48 KiB small-buffer threshold.
    kStandaloneCommit = 1,
    // The class B switch is off: the caller keeps its existing path.
    kSwitchOff = 2,
};

const char* GpuUploadSmallBufferRouteName(GpuUploadSmallBufferRoute route) noexcept;

// Decides the small-buffer route. `probed` and `supported` are the device's
// answer to `D3D12_OPTIONS16::GPUUploadHeapSupported` and whether that answer
// was read at all; `enabled` is the GPU_UPLOAD opt-out switch (`true` when the
// run did not opt out); `suballoc_enabled` is the class B switch. With the
// switch off the answer is `kSwitchOff` whatever the host says; with it on, a
// request the GPU_UPLOAD backing refuses or a buffer past the small-buffer
// threshold answers `kStandaloneCommit`, so the caller falls back cleanly.
GpuUploadSmallBufferRoute PlanGpuUploadSmallBuffer(bool probed, bool supported, bool enabled,
                                                   bool suballoc_enabled, uint64_t bytes);

// ---------------------------------------------------------------------------
// The opt-in shared-memory spill guard (issue #754)
// ---------------------------------------------------------------------------
//
// When committed card memory reaches its budget the host driver pages the
// working set into shared memory, and frame times fall with no named cause. A
// counted, opt-in hold turns that invisible slow path into a named event
// before a pool opens a new committed block or slab.
//
// `SharedMemorySpillGuard` is a value type over the card budget, the current
// local usage reading, a hold trigger, a release mark and the opt-in switch.
// Usage under the trigger never holds; usage at or past the trigger holds the
// next committed allocation, counts the hold and the bytes held, and refuses
// another allocation while the hold stands. When a later usage reading drops
// below the release mark the hold is released, the release is counted and the
// next allocation proceeds. An enabled guard with no usable card budget (zero)
// or a zero-byte request refuses and counts the refusal rather than guessing.
// With the switch off every call is a pure no-op and every counter stays zero.
//
// The trigger defaults to the card budget, so usage under the budget never
// holds unless a lower trigger is configured explicitly. The release mark
// defaults to 90 percent of the effective trigger. A pool attached to a guard
// consults it only before a new committed block or slab; reusing an existing
// block or slab is never held.

inline constexpr const char* kSharedMemorySpillGuardEnvVar =
    "BLACKWALL_SHARED_MEMORY_SPILL_GUARD";
inline constexpr uint32_t kSharedMemorySpillReleasePermille = 900;

enum class SharedMemorySpillDecision : uint32_t {
    kAllow = 0,   // proceed with the new committed allocation
    kHold = 1,    // held: local usage is at or past the hold trigger
    kRefuse = 2,  // refused: no usable card budget or invalid request
};

const char* SharedMemorySpillDecisionName(SharedMemorySpillDecision decision) noexcept;

// Exact "1" arms the guard; anything else, an unset variable included, leaves
// it off.
bool SharedMemorySpillGuardSwitchIsOn(const char* value) noexcept;

struct SharedMemorySpillGuardConfig {
    uint64_t card_budget_bytes = 0;
    // Zero derives the trigger from the card budget. A trigger above the budget
    // is clamped to the budget so usage under the budget never holds.
    uint64_t hold_trigger_bytes = 0;
    // Zero derives the release mark as 90 percent of the effective trigger. A
    // mark above the trigger is clamped to the trigger.
    uint64_t release_mark_bytes = 0;
    bool enabled = false;
};

struct SharedMemorySpillGuardStats {
    uint64_t holds = 0;
    uint64_t refusals = 0;
    // Cumulative bytes of the committed allocations held so far.
    uint64_t bytes_held = 0;
    uint64_t releases = 0;
};

// Thread-safe guard and accounting. The caller supplies the local usage reading
// through SetLocalUsage; the guard never queries the host on its own.
class SharedMemorySpillGuard {
public:
    explicit SharedMemorySpillGuard(SharedMemorySpillGuardConfig config = {});

    void Configure(const SharedMemorySpillGuardConfig& config);
    SharedMemorySpillGuardConfig GetConfig() const;

    // Records the current local card usage in bytes. With the switch on and a
    // hold standing, a reading below the release mark releases the hold and
    // counts the release.
    void SetLocalUsage(uint64_t usage_bytes);
    uint64_t LocalUsage() const;

    // Consulted before a new committed allocation of `bytes`. With the switch
    // off this is a pure no-op answering kAllow and moving no counter.
    SharedMemorySpillDecision ConsultNewCommit(uint64_t bytes);

    // Releases a standing hold when the current reading is below the release
    // mark and counts the release once. True when a hold was released here.
    bool ReleaseIfBelowMark();

    bool Holding() const;
    // The bytes of the hold that is standing right now, or zero.
    uint64_t HeldBytes() const;
    uint64_t EffectiveHoldTriggerBytes() const;
    uint64_t EffectiveReleaseMarkBytes() const;

    SharedMemorySpillGuardStats GetStats() const;
    void ResetCounters();

private:
    bool MaybeReleaseLocked();

    mutable std::mutex mutex_;
    SharedMemorySpillGuardConfig config_{};
    uint64_t local_usage_bytes_ = 0;
    bool holding_ = false;
    uint64_t held_bytes_ = 0;
    SharedMemorySpillGuardStats stats_{};
};

// The four counters as one stats-line fragment, pinned by tests:
// "spillguard_holds=<n> spillguard_refusals=<n> spillguard_bytes_held=<n> spillguard_releases=<n>"
std::string FormatSharedMemorySpillGuardStats(const SharedMemorySpillGuardStats& stats);

// ---------------------------------------------------------------------------
// Pooled VRAM slabs for small and transient buffers (stage F38)
// ---------------------------------------------------------------------------
//
// A title makes the same small buffers every frame: a 256-byte constant, a
// 4 KiB vertex range, a short indirect argument list, a staging block for one
// copy. Each of those used to be a committed resource of its own, and a
// committed resource is not free on the host even when it is small - the
// runtime records it, the driver backs it and, when it is released, the work of
// undoing all that runs on a thread the title is waiting on. The console has
// none of that cost, because its memory is one.
//
// The pool below is that one memory, as far as the host allows: one committed
// slab is carved into blocks of a few power-of-two size classes, and a small
// buffer is a block of it. A block that is released comes back to its class's
// free list and is handed out again, so the committed resources a frame makes
// are bounded by its peak use of each class rather than by its buffer count.
//
// What it is not: a slab is a single committed resource, so two blocks of it are
// the same host allocation and a placed-resource alias between them is not a
// real alias. Blocks are for buffers whose bytes the runner does not have to
// place at a title-named offset; a placed resource keeps going through
// `PlanHeapPlacement` and the host's own `CreatePlacedResource`.

// The smallest and largest block a slab serves, and the slab's own size.
inline constexpr uint64_t kVramSlabMinBlockBytes = 256;
inline constexpr uint64_t kVramSlabMaxBlockBytes = 64ull * 1024ull;
inline constexpr uint64_t kVramSlabBytes = 4ull * 1024ull * 1024ull;

// The number of power-of-two classes between the two bounds: 256 B .. 64 KiB.
inline constexpr uint32_t kVramSlabClassCount = 9;

// The size class a request of `bytes` belongs to, or `kVramSlabClassCount` when
// the request is too large to be pooled. The class a block of class `index` is
// `kVramSlabMinBlockBytes << index`.
uint32_t VramSlabClassFor(uint64_t bytes) noexcept;

// The bytes a block of `size_class` holds.
uint64_t VramSlabBlockBytes(uint32_t size_class) noexcept;

// What one block of a slab is.
struct VramSlabBlock {
    bool valid = false;
    uint32_t size_class = 0;
    // The slab the block came from, and the block's index inside it. The byte
    // offset of the block is `index * VramSlabBlockBytes(size_class)`; the
    // size of one slab of that class is `blocks * VramSlabBlockBytes`.
    uint32_t slab = 0;
    uint32_t index = 0;
    uint64_t offset = 0;
    uint64_t bytes = 0;
};

// What the pool has done, for a statistics call or a test.
struct VramSlabPoolStats {
    // Slabs the pool has committed, and the bytes they hold.
    uint64_t slabs = 0;
    uint64_t committed_bytes = 0;
    // Blocks handed out and bytes they hold, at this moment and at the highest
    // the pool has ever been.
    uint64_t blocks_in_use = 0;
    uint64_t bytes_in_use = 0;
    uint64_t peak_bytes_in_use = 0;
    // Allocations served, and the ones served from a block a release had
    // already given back - the reuse the pool exists for.
    uint64_t allocations = 0;
    uint64_t reuses = 0;
    // Requests the pool refused: larger than the largest class, or past the
    // pool's byte budget.
    uint64_t refusals = 0;
    // Slabs released whole because every block of them was free.
    uint64_t trimmed_slabs = 0;
    // The bytes the requests served so far did not use, summed over every
    // allocation the pool has made: the class's block size less the request.
    uint64_t wasted_bytes = 0;
};

// A pool of committed slabs carved into blocks of a few power-of-two classes.
//
// The pool owns no host API: a slab is a record it keeps, and the caller commits
// (and releases) the resource a slab stands for. `CommittedBytes` and `slabs`
// are therefore what the caller has paid for, and `max_bytes` is the bound the
// pool refuses past rather than a bound the host enforces.
class VramSlabPool {
public:
    explicit VramSlabPool(uint64_t max_bytes = 0);
    ~VramSlabPool() = default;
    VramSlabPool(const VramSlabPool&) = delete;
    VramSlabPool& operator=(const VramSlabPool&) = delete;

    // Hands out a block of at least `bytes`. A zero request, one past the
    // largest class, or one that would take the pool past its budget is
    // refused, and every refusal is counted.
    Status Allocate(uint64_t bytes, VramSlabBlock& out);

    // Gives a block back. A block that is not the pool's, or one already given
    // back, is refused and counted, and the pool's accounting does not move.
    Status Release(const VramSlabBlock& block);

    // Releases the slabs whose blocks are all free, and answers how many bytes
    // that gave back. A pool with blocks in flight keeps their slabs.
    uint64_t Trim();

    // Releases wholly free slabs up to `max_bytes` and answers the bytes that
    // gave back. Zero gives back nothing; the existing `Trim` is this with no
    // bound.
    uint64_t TrimBounded(uint64_t max_bytes);

    // The bytes of the slabs whose blocks are all free, the memory a Trim can
    // give back. A slab with a block in flight is not spare.
    uint64_t SpareBytes() const;

    // Whether the slab slot at `index` has been released by a Trim.
    bool IsSlabTrimmed(uint32_t index) const;

    // Drops every record. A caller that owns host resources has to release
    // them first: the pool does not know they exist.
    void Clear();

    uint64_t max_bytes() const;
    void set_max_bytes(uint64_t max_bytes);

    VramSlabPoolStats GetStats() const;
    // Attaches an optional shared-memory spill guard consulted before a new
    // committed slab is made. Null (the default) leaves the pool unchanged.
    void SetSpillGuard(SharedMemorySpillGuard* guard);
    SharedMemorySpillGuard* GetSpillGuard() const;
    // The blocks a slab of `size_class` holds.
    uint32_t BlocksPerSlab(uint32_t size_class) const;
    // The slab slots the pool has made. A slot index is stable for the life of
    // the pool - a trimmed slot is marked, never reused - so a caller that keeps
    // one host resource per slot can index it by the slot a block names.
    size_t SlabSlots() const;

private:
    // One committed slab. `free` is the block map: a set entry is a block no
    // caller holds, so a double release is visible and a trim knows the slab is
    // whole.
    struct FreeBlock {
        uint32_t slab = 0;
        uint32_t index = 0;
    };

    struct Slab {
        uint32_t size_class = 0;
        uint64_t block_bytes = 0;
        uint32_t block_count = 0;
        uint32_t free_count = 0;
        bool trimmed = false;
        std::vector<bool> free;
        // Whether a block has ever been handed out. A block that has is a reuse
        // when it is handed out again; a block that has not is the slab being
        // filled for the first time.
        std::vector<bool> used;
    };

    Slab* FindSlab(uint32_t index);
    const Slab* FindSlab(uint32_t index) const;
    uint32_t NewSlab(uint32_t size_class);
    // Releases wholly free slabs up to `max_bytes` with the pool lock held.
    uint64_t TrimLocked(uint64_t max_bytes);

    uint64_t max_bytes_ = 0;
    // Slabs in creation order. A trimmed slab is marked, not erased, so the
    // index in a block a caller still holds names the slab it named before.
    std::vector<Slab> slabs_;
    // Free blocks per class, as a stack: the last released is the next one out.
    std::vector<FreeBlock> free_blocks_[kVramSlabClassCount];
    uint64_t blocks_in_use_[kVramSlabClassCount]{};
    uint64_t bytes_in_use_[kVramSlabClassCount]{};
    VramSlabPoolStats stats_;
    SharedMemorySpillGuard* spill_guard_ = nullptr;
    mutable std::mutex mutex_;
};

// ---------------------------------------------------------------------------
// Placed resources inside one heap (stage F30)
// ---------------------------------------------------------------------------
//
// The console lets two resources share heap bytes: a transient resource is
// placed at an offset another resource has finished with, and the second one
// costs no memory. The host's placed resources are the same mechanism, so the
// runner places a resource at the offset the title names instead of giving it
// a committed allocation of its own - and the plan below is what tells a
// placement that aliases from one that would run past the heap or land
// unaligned, before the host is asked.

enum class HeapPlacementOutcome : uint32_t {
    Placed = 0,    // the range is inside the heap and aliases nothing
    Aliased,       // the range is inside the heap and shares bytes with a placement
    OutOfRange,    // the range does not fit in the heap
    Misaligned,    // the offset is not a multiple of the resource's alignment
    Refused,       // the request cannot describe a placement at all
};

const char* HeapPlacementOutcomeName(HeapPlacementOutcome outcome) noexcept;

// A range of a heap one placed resource occupies.
struct HeapPlacement {
    uint64_t offset = 0;
    uint64_t size = 0;
};

struct HeapPlacementPlan {
    HeapPlacementOutcome outcome = HeapPlacementOutcome::Refused;
    // The bytes this placement shares with the placements already in the heap.
    // A nonzero value is the transient aliasing the console's memory model is
    // built on, and the bytes it names are the memory the placement saves.
    uint64_t aliased_bytes = 0;
};

// Plans one placement of `size` bytes at `offset` in a heap of `heap_size`
// bytes whose byte-placement alignment is `alignment`.
//
//  - a zero size, a zero heap or an alignment that is neither a power of two
//    nor zero (zero meaning the host's own default alignment) is refused;
//  - an offset that is not a multiple of the alignment is `Misaligned`;
//  - a range that ends past the heap, or whose end wraps, is `OutOfRange`;
//  - a range that overlaps an existing placement is `Aliased`, and the bytes it
//    shares are summed over every placement it overlaps;
//  - everything else is `Placed`.
HeapPlacementPlan PlanHeapPlacement(
    uint64_t heap_size,
    uint64_t alignment,
    uint64_t offset,
    uint64_t size,
    const std::vector<HeapPlacement>& existing);

// The kind of a console descriptor.
enum class ConsoleDescriptorKind : uint32_t {
    kSampler = 0,
    kShaderResource = 1,
    kUnorderedAccess = 2,
    kConstantBuffer = 3,
};

// The console's raw descriptor: 32 or 64 bytes of the title's own writing.
struct ConsoleDescriptor {
    ConsoleDescriptorKind kind = ConsoleDescriptorKind::kSampler;
    // The words of the descriptor, little-endian as the title wrote them.
    uint32_t words[27] = {};
    uint32_t word_count = 0;
    // The payload: the address and the size the descriptor names.
    uint64_t address = 0;
    uint64_t size = 0;
    uint32_t format = 0;
    uint32_t flags = 0;
};

// Whether the console's descriptor of `bytes` at `data` is one the host can
// use, and what it says.
Status DecodeConsoleDescriptor(
    const void* data,
    size_t bytes,
    ConsoleDescriptor& out);

// The host's sampler description of the console's: the console names the
// hardware's sampler fields, the host its own.
struct HostSamplerDesc {
    uint32_t filter = 0;            // the D3D12_FILTER bits
    uint32_t address_u = 3;         // wrap
    uint32_t address_v = 3;
    uint32_t address_w = 3;
    float mip_lod_bias = 0.0f;
    uint32_t max_anisotropy = 1;
    uint32_t comparison_func = 8;   // never
    float border_color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float min_lod = 0.0f;
    float max_lod = 0.0f;
};

// The host's sampler of the console's sampler description (the 27 words the
// console's `CreateSamplerX` takes).
Status DecodeConsoleSampler(const uint32_t words[27], bool aniso_point_mip, HostSamplerDesc& out);

// Issue #833: the console sampler-create slot reads a 27-dword description
// block. A block readable in full whose enumerated fields are in the console's
// domains decodes into the host sampler; a short, unreadable or out-of-domain
// block falls back to the linear-wrap stand-in and is counted.
inline constexpr uint64_t kConsoleSamplerBlockBytes = 27u * 4u;

// Process-wide counters: one block decoded, one block refused by the guard.
struct ConsoleSamplerSlotCounters {
    uint64_t decoded = 0;
    uint64_t fallback = 0;
};
ConsoleSamplerSlotCounters GetConsoleSamplerSlotCounters();
void ResetConsoleSamplerSlotCounters();
void AddConsoleSamplerSlotDecoded();
void AddConsoleSamplerSlotFallback();

// Whether the filter, reduction-mode, address-mode and comparison-function
// words are inside the console's domains. Float fields are not judged here;
// the decoder clamps or falls back for each of them.
bool ConsoleSamplerBlockValid(const uint32_t words[27]);

// The linear-wrap stand-in the slot stages when a block does not decode.
HostSamplerDesc ConsoleLinearWrapSampler();

// The host sampler description the slot stages for a block with
// `readable_bytes` readable behind `words`.
struct ConsoleSamplerSlotPlan {
    HostSamplerDesc desc;
    bool decoded = false;  // false: the linear-wrap stand-in is staged
};
ConsoleSamplerSlotPlan PlanConsoleSamplerSlot(const uint32_t* words,
                                               uint64_t readable_bytes,
                                               bool aniso_point_mip);

// The D3D12_STATIC_BORDER_COLOR number nearest a host sampler description's
// border colour (0 transparent black, 1 opaque black, 2 opaque white).
uint32_t StaticBorderColorOfHostSampler(const HostSamplerDesc& desc);

// The buffer view a decoded console descriptor becomes: the element
// arithmetic the host's buffer views take, which the console's raw size and
// stride do not match on their own.
//
// A stride of zero is a typed view, whose elements are one 32-bit value
// wide; a stride that is not a multiple of four is refused, because the host
// takes no such stride. The element count is bounded by the bytes the
// console sized the descriptor to, so a size that is not a multiple of the
// stride loses its tail. A descriptor of size zero names no elements.
struct HostBufferView {
    uint64_t buffer_location = 0;   // the address the descriptor names
    uint64_t size_in_bytes = 0;     // the bytes the descriptor covers
    uint32_t first_element = 0;
    uint32_t num_elements = 0;
    uint32_t structure_stride = 0;  // 0 for a typed view
};

Status TranslateConsoleBufferView(
    const ConsoleDescriptor& in,
    uint32_t element_stride,
    HostBufferView& out);

// ---------------------------------------------------------------------------
// The byte-offset buffer SRV (stage F27)
// ---------------------------------------------------------------------------
//
// A host buffer SRV is stated in elements: `FirstElement` and `NumElements` are
// 32-bit, so a view that starts past 4 GiB into a buffer, or one whose byte
// range runs past 4 GiB, has no element form at all. Handing the host the view
// anyway is not an error it answers: the driver removes the device, far from the
// descriptor the title wrote. The Agility SDK's
// `D3D12_OPTIONS22::CreateByteOffsetViewsSupported` adds a view dimension that
// states the same range in bytes (`D3D12_SRV_DIMENSION_BUFFER_BYTE_OFFSET`), so
// on an adapter that answers it the view is created as it was written; on one
// that does not, the view is replaced by a null SRV, which a shader reads as
// zeros instead of the device going away.

// The most a buffer SRV stated in elements may cover, which is the range a
// 32-bit element index addresses: 4 GiB.
inline constexpr uint64_t kMaxElementBufferViewBytes = 1ull << 32;

// How a console buffer SRV is created on the host.
struct HostBufferSrvPlan {
    // The view states its range in bytes, which only an adapter that answers
    // `CreateByteOffsetViewsSupported` takes.
    bool byte_offset_views = false;
    // The view is written as a null SRV: no adapter form can hold the range, so
    // the shader reads zeros rather than the device being removed.
    bool sanitized = false;
    // The range, in bytes from the start of the resource.
    uint64_t byte_offset = 0;
    uint64_t byte_size = 0;
    // The same range in the element form, filled even when the byte-offset form
    // is the one that is written (a caller reports both).
    uint32_t first_element = 0;
    uint32_t num_elements = 0;
    uint32_t structure_stride = 0;
};

// The plan for the buffer view a decoded console descriptor becomes.
//
// `first_element` is the element index the descriptor's own decode names (zero
// for every console descriptor this tree has seen) and `resource_offset` is how
// far into the resolved resource the descriptor's address starts. The bytes the
// descriptor covers are the console's own: a view that runs past its resource is
// the title's descriptor and not something this decides, exactly as the element
// translation has always left it.
Status PlanConsoleBufferSrv(
    const ConsoleDescriptor& in,
    uint32_t element_stride,
    uint32_t first_element,
    uint64_t resource_offset,
    bool byte_offset_views_supported,
    HostBufferSrvPlan& out);

// The constant buffer view a decoded console descriptor becomes, under the
// rules the host's own views are held to: a size rounded down to the host's
// placement alignment of 256 bytes, a size of at most 65536 bytes, and a
// location that is refused when the host would not take it.
//
// `resource_size` is what the resource the descriptor names can hold; a
// requested size past it is clamped to it. A resource size of zero is taken
// as unknown, and then only the host's own maximum applies.
struct HostConstantBufferView {
    uint64_t buffer_location = 0;
    uint32_t size_in_bytes = 0;  // 0 until the tail of the buffer is reached
    bool clamped = false;        // the size was cut down to fit
};

Status TranslateConsoleConstantBufferView(
    const ConsoleDescriptor& in,
    uint64_t resource_size,
    HostConstantBufferView& out);

// The arguments of an indirect draw or dispatch, clamped to what the
// buffers they name can hold.
//
// `kind`: 0 = a draw, 1 = a dispatch, 2 = a dispatch of a mesh shader.
// `stride`: the size of one argument record.
// `count`: how many records the command may run.
// `args`: the arguments themselves.
// `buffer_sizes`: the sizes of the buffers the arguments name (the vertex
// and the index buffers of a draw), so that a count past their end is
// clamped to it.
Status ClampIndirectArguments(
    uint32_t kind,
    uint32_t stride,
    uint32_t count,
    uint32_t* args,
    const uint64_t* buffer_sizes,
    size_t buffer_count);

// ---------------------------------------------------------------------------
// The clamping of the indirect arguments the GPU writes
// ---------------------------------------------------------------------------
//
// `ClampIndirectArguments` above serves a record set the CPU can read, which is
// the console's own case: the title keeps its arguments in memory both sides
// see. A title that has its arguments written by a compute shader keeps them in
// a heap the CPU cannot map, so the same bounds have to be applied by a pass the
// GPU runs. What that pass needs is the shape of one record: how long it is,
// which of its words are counts, and what each of those is bounded by. That is
// the plan below, built out of the way the command signature names its own
// arguments, so a record that carries more than one argument (root constants
// ahead of a draw, say) is a record whose other words are never rewritten.

// The threads one group of the clamping program runs. The record a thread
// clamps is decided by its place in the dispatch, so this is also the unit a
// dispatch's coverage is counted in.
inline constexpr uint32_t kIndirectClampThreadsPerGroup = 64;

// The most thread groups one dimension of one dispatch may ask for, which is
// what makes a pass over a very large record set several dispatches.
inline constexpr uint32_t kIndirectClampMaxGroups = 65535;

// The most words of one record a clamping pass rewrites. A record of a draw
// carries two counts, a mesh dispatch three. A signature that would need more is
// refused rather than bounded only in part, because a count left unclamped is
// the count that reads past a buffer.
inline constexpr uint32_t kIndirectClampSiteCount = 4;

// One word of a record the pass rewrites: where it sits, in dwords from the
// start of the record, and the largest value it may hold.
struct IndirectClampSite {
    uint32_t offset_dwords = 0;
    uint32_t limit = 0;
};

// One argument of a command signature, in the order the signature names them.
// The byte sizes are the fixed ones the host's own argument types take, and a
// `kConstant` argument takes the number of dwords the title stated.
enum class IndirectArgument : uint32_t {
    kDraw = 0,                 // DrawArguments, 16 bytes
    kDrawIndexed = 1,          // DrawIndexedArguments, 20 bytes
    kDispatch = 2,             // DispatchArguments, 12 bytes
    kDispatchMesh = 3,         // DispatchMeshArguments, 12 bytes
    kVertexBufferView = 4,     // 16 bytes
    kIndexBufferView = 5,      // 4 bytes
    kConstant = 6,             // `constant_dwords` dwords
    kConstantBufferView = 7,   // 8 bytes
    kShaderResourceView = 8,   // 8 bytes
    kUnorderedAccessView = 9,  // 8 bytes
};

// One argument as the signature described it.
struct IndirectArgumentDesc {
    IndirectArgument type = IndirectArgument::kConstant;
    uint32_t constant_dwords = 0;  // the dwords a `kConstant` argument carries
};

// What a record's counts are bounded by. A bound of zero is no bound, and the
// count is then left exactly as the title's shader wrote it. `max_group_count`
// is the host's own ceiling on one dimension of a dispatch, which is what makes
// an out-of-range dispatch a removal of the device rather than a large draw.
struct IndirectClampLimits {
    uint32_t max_vertex_count = 0;
    uint32_t max_index_count = 0;
    uint32_t max_instance_count = 0;
    uint32_t max_group_count = kIndirectClampMaxGroups;
};

// What one GPU clamping pass has to do.
struct IndirectClampPlan {
    uint32_t kind = 0;      // 0 = a draw, 1 = a dispatch, 2 = a mesh dispatch
    uint32_t stride = 0;    // the bytes of one record
    uint32_t commands = 0;  // how many records the call may run
    uint64_t argument_bytes = 0;
    uint32_t site_count = 0;
    IndirectClampSite sites[kIndirectClampSiteCount] = {};
};

// The bounds of `commands` records of `stride` bytes, each described by the
// arguments the signature names, held to `limits`.
//
// The walk is over the signature's arguments in order, so the words that are
// not counts - the root constants a title puts ahead of a draw, the vertex
// buffer view it names - are never rewritten:
//  - a `DRAW` bounds its vertex count and its instance count;
//  - a `DRAW_INDEXED` bounds its index count and its instance count;
//  - a `DISPATCH` and a `DISPATCH_MESH` bound their three group counts.
// A record whose kinds disagree with `kind` is refused rather than bounded by a
// rule written for a different command.
//
// The size arithmetic is done in 64 bits, so a `commands` near the top of the
// range cannot wrap the bytes the record set occupies. A signature whose
// arguments run past the stride it states is refused: the words after the
// stride belong to the next record.
Status PlanIndirectClamp(
    uint32_t kind,
    uint32_t stride,
    uint32_t commands,
    const IndirectArgumentDesc* descs,
    size_t desc_count,
    const IndirectClampLimits& limits,
    IndirectClampPlan& out);

// The command count a count buffer holds, bounded by the most commands the call
// may run. A count past `max_count` is a call the host refuses and, on some
// drivers, one that runs records the title never wrote.
//
// The count buffer holds one 32-bit word at the offset the call names, so the
// plan for it is one site over a record of one dword.
struct IndirectCountClampPlan {
    uint32_t limit = 0;
    bool clamps = false;  // false when the count needs no bound at all
};

Status PlanIndirectCountClamp(uint32_t max_count, IndirectCountClampPlan& out);

// How many dispatches a clamping pass over `records` records takes. A pass over
// more records than one dispatch may cover is split, with the second dispatch
// starting where the first one stopped, rather than recorded as a dispatch the
// host rejects.
struct IndirectClampDispatches {
    uint32_t dispatches = 0;
    uint32_t thread_groups = 0;         // groups in one full dispatch
    uint32_t records_per_dispatch = 0;  // records one full dispatch covers
};

IndirectClampDispatches PlanIndirectClampDispatches(uint32_t records);

// ---------------------------------------------------------------------------
// Issue #1077: zeroing the unused indirect argument records at list close
// ---------------------------------------------------------------------------
//
// A title records one ExecuteIndirect call over a record set that holds up to
// `max_count` records, of which only the first `effective_count` run: the
// count-buffer word bounded by `max_count`, or all of them when the call reads
// no count buffer. The records past that count are unused, and a record set a
// title allocates once and reuses can hold stale or never-written counts
// there. A stale count-buffer word that opens past the records the title wrote
// turns that garbage into a draw or a dispatch of an undefined size, which the
// host reports as a GPU hang.
//
// Behind the class B switch `BLACKWALL_ZERO_INDIRECT_AT_CLOSE` (exact `1`, off
// by default, read fresh at use) a command list remembers the shape of every
// indirect call it records and, when it closes, zeroes the count words of the
// unused records in the CPU-mappable argument buffer. The count words are the
// ones the command signature names, walked exactly as `PlanIndirectClamp`
// walks them: the vertex or index count and the instance count of a draw, the
// three group counts of a dispatch. Nothing inside the used records is touched.

inline constexpr const char* kZeroIndirectAtCloseEnvVar =
    "BLACKWALL_ZERO_INDIRECT_AT_CLOSE";

// Exact "1" arms the list-close zeroing; any other value or unset leaves it off.
bool ZeroIndirectAtCloseEnabled() noexcept;

// What the list-close zeroing pass writes for one indirect call.
struct IndirectCloseZeroPlan {
    bool ok = false;
    // The count the call may run: the count-buffer word bounded by `commands`,
    // or `commands` when the call reads no count buffer.
    uint32_t effective_count = 0;
    // The records the call holds (`max_count`), unused ones included.
    uint32_t commands = 0;
    // The bytes of one record.
    uint32_t stride = 0;
    // The unused records `[first_unused, first_unused + zeroed_records)`.
    uint32_t first_unused = 0;
    uint32_t zeroed_records = 0;
    // The count words zeroed in each unused record, as dword offsets from the
    // start of the record.
    uint32_t word_count = 0;
    uint32_t word_offsets_dwords[kIndirectClampSiteCount] = {};
    // `zeroed_records * word_count`.
    uint64_t zeroed_words = 0;
};

// Plans the zeroing of the unused records of one indirect call. `kind`,
// `stride`, `commands` and the signature's arguments are the ones
// `PlanIndirectClamp` reads, and the same rules apply: a record whose kinds
// disagree with `kind` is refused, a signature naming no draw or dispatch is
// refused, and a signature whose count words would not fit the site table is
// refused. `effective_count` past `commands` is bounded to `commands`; a call
// with no unused record plans an ok pass that zeroes nothing.
Status PlanIndirectCloseZero(
    uint32_t kind,
    uint32_t stride,
    uint32_t commands,
    uint32_t effective_count,
    const IndirectArgumentDesc* descs,
    size_t desc_count,
    IndirectCloseZeroPlan& out);

// Zeroes the count words `plan` names in the argument buffer starting at the
// call's argument offset. `records_bytes` is how many bytes of the buffer are
// readable from `records` onward; a plan whose records do not fit is refused
// rather than written past the buffer.
Status ApplyIndirectCloseZero(const IndirectCloseZeroPlan& plan, uint8_t* records,
                              uint64_t records_bytes);

// ---------------------------------------------------------------------------
// Issue #1077: bounded descriptor-write pre-copy ahead of use (bufahead)
// ---------------------------------------------------------------------------
//
// A descriptor the title writes may be read by a submission later in the
// frame, and the copy from its write slot into the read view the submission
// names is done on the submission thread at execute time. Bufahead moves part
// of that copy work off the submission path: every descriptor write offers a
// pre-copy entry to a low-priority queue, and the queue drains a strict budget
// per frame (and a smaller one when the frame is idle). Every entry is charged
// against the queue's item and byte caps, so writes can never grow the queue
// without bound: an oversized entry and one that would pass a cap are refused
// and counted instead.

inline constexpr const char* kBufaheadPrecopyEnvVar = "BLACKWALL_BUFAHEAD_PRECOPY";

// Exact "1" arms the descriptor-write pre-copy queue; any other value or unset
// leaves it off.
bool BufaheadPrecopyEnabled() noexcept;

// The caps one pre-copy queue enforces.
struct BufaheadPrecopyBudget {
    // Entries and bytes one frame's drain may spend.
    uint32_t items_per_frame = 16;
    uint64_t bytes_per_frame = 64ull * 1024ull;
    // Entries and bytes the queue may hold at once.
    uint32_t max_queue_items = 256;
    uint64_t max_queue_bytes = 1024ull * 1024ull;
    // The largest single entry the queue accepts.
    uint32_t max_item_bytes = 4096;
};

// One pre-copy the queue holds: the slot that was written, its byte size and
// the generation the write left on it.
struct BufaheadPrecopyEntry {
    uint32_t slot = 0;
    uint32_t bytes = 0;
    uint64_t generation = 0;
};

// The bounded per-frame pre-copy queue. All public methods are thread-safe.
class BufaheadPrecopyQueue {
public:
    explicit BufaheadPrecopyQueue(BufaheadPrecopyBudget budget = BufaheadPrecopyBudget{});
    BufaheadPrecopyQueue(const BufaheadPrecopyQueue&) = delete;
    BufaheadPrecopyQueue& operator=(const BufaheadPrecopyQueue&) = delete;

    // Offers a pre-copy entry. Zero bytes, more than `max_item_bytes`, and an
    // entry that would pass the queue's item or byte cap are refused (counted,
    // the queue unchanged); everything else is queued.
    Status Enqueue(uint32_t slot, uint32_t bytes, uint64_t generation = 0);

    // Starts a new frame: the drained item and byte budgets go back to zero and
    // the frame counter moves.
    void BeginFrame();

    // Drains at most the per-frame item and byte budget, oldest entry first,
    // into `out`. An entry larger than what is left of the frame's byte budget
    // stays queued for the next frame rather than spending past the budget.
    size_t DrainFrame(std::vector<BufaheadPrecopyEntry>& out);

    // Drains at most `idle_items` entries (never more than the per-frame
    // budget) while the frame has idle slack. Empty `out` and zero spent when
    // there is nothing queued.
    size_t DrainIdle(std::vector<BufaheadPrecopyEntry>& out, uint32_t idle_items);

    const BufaheadPrecopyBudget& budget() const noexcept { return budget_; }
    size_t pending_items() const;
    uint64_t pending_bytes() const;
    uint32_t frame_drained_items() const;
    uint64_t frame_drained_bytes() const;

    struct Stats {
        uint64_t enqueued = 0;
        uint64_t enqueued_bytes = 0;
        uint64_t drained = 0;
        uint64_t drained_bytes = 0;
        uint64_t refused_full = 0;      // the queue was at its item or byte cap
        uint64_t refused_invalid = 0;   // zero bytes or more than max_item_bytes
        uint64_t frames = 0;
        uint64_t peak_items = 0;
        uint64_t peak_bytes = 0;
    };
    Stats GetStats() const;

    // Drops every queued entry and resets the per-frame budget. The cumulative
    // counters stay.
    void Reset();

private:
    mutable std::mutex mutex_;
    BufaheadPrecopyBudget budget_;
    std::deque<BufaheadPrecopyEntry> queue_;
    uint64_t queued_bytes_ = 0;
    uint32_t frame_drained_items_ = 0;
    uint64_t frame_drained_bytes_ = 0;
    Stats stats_;
};

// The memory layer's changes, turned into the shadows the GPU reads from.
//
// The kernel's `UnifiedMemoryManager` knows what happens to the guest's memory:
// a block is allocated or freed, a physical region is mapped or unmapped, and -
// through its read-only page watch - which frames of a physical region the
// title wrote. The host's `MEM_WRITE_WATCH` cannot see a section view, so a
// title's write into the memory a shader reads is otherwise invisible until a
// submission copies the whole buffer. This adapter subscribes to those changes
// and keeps one shadow per mapped range, marking the shadow dirty with exactly
// the ranges the memory layer reported, so a submission copies the frames the
// title wrote and nothing else, and a freed or unmapped range's shadow goes
// with it.
class XMemShadowSync {
public:
    explicit XMemShadowSync(ShadowBuffers& shadows);
    ~XMemShadowSync();
    XMemShadowSync(const XMemShadowSync&) = delete;
    XMemShadowSync& operator=(const XMemShadowSync&) = delete;

    // Subscribes to `memory`, replacing whatever subscriber it had. The
    // manager must outlive the subscription or `Detach` must be called first.
    Status Attach(UnifiedMemoryManager& memory);
    void Detach();
    bool attached() const;

    // The shadow of the block or mapping at `guest_va`, made on the first ask.
    Status Acquire(uint64_t guest_va, uint64_t size);

    // The ranges of the block at `guest_va` the title wrote since the last
    // call: what the memory layer reported and what the shadow's own watch
    // saw, joined where they follow each other. A block nothing was written to
    // has none.
    Status TakeDirtyRanges(uint64_t guest_va, std::vector<DirtyRange>& out);

    // What the adapter did, for a log or a test. Every counter is a count of
    // changes the memory layer reported and the adapter acted on.
    struct Stats {
        uint64_t allocations = 0;
        uint64_t frees = 0;
        uint64_t mappings = 0;
        uint64_t unmappings = 0;
        uint64_t dirty_changes = 0;
        uint64_t dirty_bytes = 0;
        uint64_t shadows_dropped = 0;
    };

    Stats GetStats() const;

private:
    void OnChange(const XMemChange& change);

    // One view of a physical region: where it sits in the guest's address
    // space and which part of the region it covers.
    struct View {
        uint64_t gpu_va = 0;
        uint64_t phys_offset = 0;
        uint64_t size = 0;
    };

    ShadowBuffers& shadows_;
    UnifiedMemoryManager* memory_ = nullptr;
    // The views of each physical region, so a dirty frame of the region is
    // named in every view that covers it.
    std::unordered_map<uint64_t, std::vector<View>> views_;
    mutable std::mutex mutex_;
    Stats stats_;
};

// ---------------------------------------------------------------------------
// The GPU-side diffing of a shadow's pages (F10)
// ---------------------------------------------------------------------------
//
// A buffer the CPU compares page by page costs the title thread as much time as
// the buffer is large: reading two copies of 8 MB is 16 MB of memory traffic
// that a compute pass does instead. The pass runs one thread per page, compares
// the page in the shadow snapshot with the page in the resource, and appends the
// index of every page that differs to a report buffer. The CPU then reads the
// report - a count and the page indices - instead of the bytes.
//
// The walk below is the arithmetic of that pass, and the two rules that decide
// whether it is worth running at all: a buffer under `min_gpu_bytes` is cheaper
// to compare on the CPU than to hand to a dispatch, and a pass whose report
// buffer cannot hold one index per page is not run, because a report that
// overflowed its buffer would name pages the caller never learns about.

// The bytes of one page the pass compares, and the threads one group of it runs.
// One thread compares one page, so the group size is also how many pages one
// group of the dispatch covers.
inline constexpr uint64_t kDirtyDiffPageBytes = 4096;
inline constexpr uint32_t kDirtyDiffThreadsPerGroup = 64;

// The most groups one dimension of one dispatch may ask for, which is what makes
// a pass over a very large buffer several dispatches.
inline constexpr uint32_t kDirtyDiffMaxGroups = 65535;

// The most page indices one report buffer holds: one dword of count, then one
// dword of index per reported page.
inline constexpr uint32_t kDirtyDiffMaxReportPages = 16384;

// The size under which the CPU's own comparison is the cheaper of the two. Both
// sides read the same bytes, so this is where a dispatch's own cost stops being
// the smaller one.
inline constexpr uint64_t kDirtyDiffMinBytes = 256 * 1024;

// What one diff pass costs and how much of it there is.
struct DirtyDiffPlan {
    uint64_t page_bytes = kDirtyDiffPageBytes;
    // The pages the buffer is cut into, and the bytes of the last, shorter one.
    uint64_t pages = 0;
    uint64_t tail_bytes = 0;
    uint32_t pages_per_group = kDirtyDiffThreadsPerGroup;
    // The groups one full dispatch runs, and how many dispatches the buffer takes.
    uint32_t groups = 0;
    uint32_t dispatches = 0;
    // The bytes the pass compares (both copies), and the report buffer it writes
    // into: one dword of count and one dword per page.
    uint64_t compare_bytes = 0;
    uint64_t report_bytes = 0;
    // Whether the pass is the cheaper of the two ways to find the dirty pages.
    // False for a buffer a CPU walk reads for less, and false for one whose
    // report would not fit its buffer.
    bool use_gpu = false;
};

// The plan for the diff pass over a shadow of `bytes` bytes.
Status PlanDirtyDiff(
    uint64_t bytes,
    uint64_t page_bytes,
    uint64_t min_gpu_bytes,
    uint64_t max_report_pages,
    DirtyDiffPlan& out);

// ---------------------------------------------------------------------------
// The automatic writeback of what a shader wrote (F10)
// ---------------------------------------------------------------------------
//
// The console's memory is one, so a title reads a buffer a shader wrote by
// reading its address: there is no readback call in the tool's way. The host
// keeps the CPU's copy instead, and a GPU write is only seen once it is copied
// back - which used to be asked for explicitly, for every buffer, whether or not
// a shader had ever been pointed at it.
//
// This tracker is what makes the copy automatic and selective. A command list
// reports the resources it binds where a shader may write through them (a root
// UAV, a UAV in a descriptor table, a copy into the resource), so a writeback
// asked for at the end of a frame knows:
//  - a resource nothing was bound to cannot hold a GPU write the CPU is missing,
//    so its writeback is elided: the CPU's copy is the authority;
//  - a resource bound through a root descriptor was written somewhere in the
//    bytes that descriptor covers, so only those bytes are copied back;
//  - a resource bound through a table, or copied into, has no range the binding
//    names, so the whole resource comes back.
//
// The counters are what a test - and the title's own statistics call - assert
// on: a buffer bound to no shader must leave `ElidedWritebacks` one higher and
// `WritebackBytes` untouched.

// What an automatic writeback decided.
enum class WritebackDecision : uint32_t {
    // Nothing was bound where a shader could write the resource, so nothing the
    // CPU is missing was written to it and no copy is made.
    kElidedGpuOnly = 0,
    // Bound where a shader may write, over the ranges named below.
    kTrackedRanges = 1,
    // Bound where a shader may write, over a range the binding did not name: the
    // whole resource is copied back.
    kFullResource = 2,
};

// What one automatic writeback copies, if anything.
struct WritebackPlan {
    WritebackDecision decision = WritebackDecision::kElidedGpuOnly;
    // The ranges of the resource to copy back, in order and not overlapping.
    std::vector<ShadowUploadRange> ranges;
    // The bytes those ranges cover.
    uint64_t bytes = 0;
    bool writes_back() const { return decision != WritebackDecision::kElidedGpuOnly; }
};

// The resources a command list bound where a shader may write, and the ranges
// those bindings named.
class UavWriteTracker {
public:
    UavWriteTracker() = default;
    ~UavWriteTracker() = default;
    UavWriteTracker(const UavWriteTracker&) = delete;
    UavWriteTracker& operator=(const UavWriteTracker&) = delete;

    // The resource at `guest_va` is bound where a shader may write it. `size` of
    // zero is the rest of the resource from `offset`; a binding whose range the
    // caller cannot name (a descriptor table, a copy into the resource) passes
    // `range_known` false and makes the whole resource come back.
    void NoteBinding(uint64_t guest_va, uint64_t offset, uint64_t size, bool range_known);
    // The same, for a binding that names its own range.
    void NoteBinding(uint64_t guest_va);
    // The bytes a GPU pass proved to differ (the diff above), which narrow a
    // writeback to exactly what a shader changed.
    void NoteRanges(uint64_t guest_va, const std::vector<DirtyRange>& ranges);

    // What a writeback of the resource at `guest_va` copies. Two ranges a
    // `coalesce_bytes` apart are copied as one, and `max_ranges` bounds the
    // count the plan comes back with (zero is no bound).
    WritebackPlan PlanWriteback(uint64_t guest_va,
                                uint64_t resource_size,
                                uint64_t coalesce_bytes,
                                size_t max_ranges);

    // The bindings of the resource have been copied back: the next writeback
    // starts from nothing again.
    void Consume(uint64_t guest_va);

    // The resource is gone.
    void Forget(uint64_t guest_va);
    void Clear();

    // Whether anything was bound where a shader may write the resource.
    bool bound(uint64_t guest_va) const;

    // What the tracker decided, for a statistics call or a test.
    struct Stats {
        // Bindings reported, and the ones whose range was named by the binding.
        uint64_t bindings = 0;
        uint64_t ranged_bindings = 0;
        // The resources a writeback elided because nothing was bound to them,
        // and the bytes those writebacks would have copied.
        uint64_t elided_gpu_only = 0;
        uint64_t elided_bytes = 0;
        // The writebacks that copied tracked ranges, and the bytes they planned.
        uint64_t tracked_writebacks = 0;
        uint64_t tracked_bytes = 0;
        // The writebacks that had to copy the whole resource back.
        uint64_t full_writebacks = 0;
        uint64_t full_bytes = 0;
    };

    Stats GetStats() const;

private:
    struct Entry {
        uint64_t offset = 0;
        uint64_t size = 0;
        bool range_known = true;
        std::vector<DirtyRange> ranges;
    };

    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, Entry> entries_;
    Stats stats_;
};

// ---------------------------------------------------------------------------
// Counted upload bytes and the mid-read give-back (issue #1206)
// ---------------------------------------------------------------------------
//
// The runner counts the upload bytes a frame hands to the upload queue and
// every consumption decision reads that count. A streamed texture whose
// counted bytes stayed on the queue after its resource was released while a
// read of it was still in flight inflated the count until the next frame
// drain, so the per-frame cap, the streaming pressure and the commit valve saw
// pressure that was not there.
//
// Each texture's counted upload bytes live in one record. A release of the
// texture while a read of it is still in flight returns the record's remaining
// counted bytes to the queue, clamped to the bytes the queue holds so the
// queue never goes negative. A record is released once: a second release of
// the same texture returns nothing, and so does a release with no read in
// flight, because the read already consumed those bytes. The store the
// records live in is injected, so the whole ledger runs without a device.

// One texture's counted upload bytes: what the upload queue counts for the
// texture right now, and the reads of it that have begun and not completed.
struct CountedUploadRecord {
    uint64_t counted_bytes = 0;
    uint32_t reads_in_flight = 0;
    bool released = false;
};

// The per-texture counted-bytes store the ledger records into. The runner
// keeps one beside its upload queue; a device-free test injects its own,
// empty or pre-filled. The ledger owns the lock the store is used under.
class CountedUploadStore {
public:
    // The record of `texture_id`, or null when the store holds none.
    CountedUploadRecord* Find(uint64_t texture_id);
    const CountedUploadRecord* Find(uint64_t texture_id) const;
    // The record of `texture_id`, made empty when the store holds none.
    CountedUploadRecord& GetOrCreate(uint64_t texture_id);
    size_t Size() const noexcept { return records_.size(); }
    void Clear() { records_.clear(); }

private:
    std::unordered_map<uint64_t, CountedUploadRecord> records_;
};

// The counted upload byte ledger of one upload queue.
//
// `queue_bytes()` is the count the consumption decisions read. `Charge` adds a
// texture's upload bytes to it, a completed read that leaves no read of the
// texture in flight lets the texture's counted bytes leave it (they were
// consumed, not returned), and `RollFrame` starts the next frame at zero.
// `Release` is the give-back: a texture released while a read of it is still
// in flight returns the bytes it still has counted to the queue.
class UploadByteGiveBack {
public:
    explicit UploadByteGiveBack(CountedUploadStore& store);
    UploadByteGiveBack(const UploadByteGiveBack&) = delete;
    UploadByteGiveBack& operator=(const UploadByteGiveBack&) = delete;

    // The upload queue counts `bytes` more for `texture_id`. A charge on an id
    // whose record was already released starts a fresh record, because the id
    // now names a new resource.
    void Charge(uint64_t texture_id, uint64_t bytes);

    // A read of the texture begins. A read that completes and leaves no read
    // of the texture in flight lets the texture's counted bytes leave the
    // queue; the answer is the bytes that left.
    void BeginRead(uint64_t texture_id);
    uint64_t CompleteRead(uint64_t texture_id);

    // The texture's resource is released. With a read of the texture still in
    // flight the remaining counted bytes go back to the queue, clamped to the
    // bytes the queue holds, and the answer is the bytes returned. A release
    // with no read in flight, an id the store does not hold, and a second
    // release of the same texture answer zero.
    uint64_t Release(uint64_t texture_id);

    // Closes the frame: the queue's counted bytes start the next frame at
    // zero. The texture records stay, because reads can still be in flight.
    void RollFrame();

    uint64_t queue_bytes() const noexcept { return queue_bytes_; }
    uint64_t peak_queue_bytes() const noexcept { return peak_queue_bytes_; }

    struct Stats {
        uint64_t charges = 0;
        uint64_t charged_bytes = 0;
        uint64_t reads_begun = 0;
        uint64_t reads_completed = 0;
        // Bytes a completed read or a release with no read in flight let leave
        // the queue. Neither is a give-back.
        uint64_t drained_bytes = 0;
        // The releases that ran the mid-read give-back, whether or not the
        // clamp left any bytes to return, and the bytes they returned.
        uint64_t release_returns = 0;
        uint64_t returned_bytes = 0;
        // The give-backs a short queue clamped, and the bytes the clamp kept
        // back from the queue.
        uint64_t clamped_returns = 0;
        uint64_t clamped_bytes = 0;
        // Releases of a record already released, and of an id the store does
        // not hold.
        uint64_t double_releases = 0;
        uint64_t unknown_releases = 0;
    };
    Stats GetStats() const;

private:
    CountedUploadStore& store_;
    uint64_t queue_bytes_ = 0;
    uint64_t peak_queue_bytes_ = 0;
    Stats stats_{};
    mutable std::mutex mutex_;
};

// The process-wide give-back totals. Every ledger's give-back adds to them and
// the memory telemetry samples them for its `upload_bytes_returned` and
// `upload_release_returns` fields, which the `[STATS]` line carries.
struct UploadByteGiveBackTotals {
    uint64_t upload_bytes_returned = 0;
    uint64_t upload_release_returns = 0;
};

UploadByteGiveBackTotals SampleUploadByteGiveBackTotals();

// ---------------------------------------------------------------------------
// The multi-pool VRAM texture allocator (stage F48)
// ---------------------------------------------------------------------------
//
// A texture is a placed resource inside a heap, and a heap per texture pays the
// placement alignment on every texture: a 100 KiB texture rounds up to 128 KiB,
// a 40 KiB texture to 64 KiB, and a streamed set of a thousand of them wastes
// more VRAM than the textures hold. The console places a title's textures in a
// small number of large heaps instead, and the allocator below is that shape on
// the host: three pools of fixed blocks, and every texture suballocated inside a
// block at the alignment its pool states.
//
//  - the non-render-target pool holds a texture with no RTV and no DSV: a
//    sampled, a copy source, a UAV-only resource. Blocks are
//    `kTexturePoolBlockBytes` (64 MiB) and placement is
//    `kTexturePlacementAlignment` (64 KiB, the host's
//    `D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT`);
//  - the render-target pool holds a texture with an RTV or a DSV. The consoles
//    keep these apart from sampled textures because the memory's own flags
//    differ, and so does the host: the two pools are separate blocks and a
//    texture cannot alias across them;
//  - the small-texture pool holds a texture whose footprint is at most
//    `kSmallTextureMaxBytes` (128 KiB). Its placement is
//    `kSmallTexturePlacementAlignment` (4 KiB, the host's
//    `D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT`), so a run of small textures
//    packs sixteen to a 64 KiB run instead of one, which is the whole point of
//    the third pool.
//
// The allocator is a decision layer: it hands out a block index and a byte range
// inside it, and makes no host call. The caller creates the host heap a block
// names and places the resource at the offset it answers.

inline constexpr uint64_t kTexturePoolBlockBytes = 64ull * 1024ull * 1024ull;
inline constexpr uint64_t kTexturePlacementAlignment = 64ull * 1024ull;
inline constexpr uint64_t kSmallTexturePlacementAlignment = 4ull * 1024ull;
inline constexpr uint64_t kSmallTextureMaxBytes = 128ull * 1024ull;

enum class TexturePoolClass : uint32_t {
    kNonRenderTarget = 0,    // sampled or UAV-only: 64 MiB blocks, 64 KiB placement
    kRenderTargetDepth = 1,  // an RTV or a DSV: 64 MiB blocks, 64 KiB placement
    kSmallTexture = 2,       // at most 128 KiB: 4 KiB placement
    Count = 3,
};

const char* TexturePoolClassName(TexturePoolClass pool) noexcept;

// The pool a texture belongs to. An RT/DS texture takes the render-target pool
// whatever its size (a small resource cannot carry an RTV or a DSV on the host),
// a texture of at most `small_max_texture_bytes` takes the small-texture pool,
// and everything else takes the non-render-target pool.
TexturePoolClass ClassifyTexturePool(uint64_t size,
                                     bool render_target,
                                     uint64_t small_max_texture_bytes = kSmallTextureMaxBytes) noexcept;

// The 4-class budget class a pool's bytes are charged to, so a caller that holds
// a `blackwall::VramBudgetTracker` (`xmem_mapping.h`) spends the right class: a
// small texture is opportunistic cache, a sampled texture is placeable, and an
// RT/DS texture is title demand. A required reservation is the caller's own, for
// a resource the frame cannot draw without; the pools never make one.
blackwall::VramBudgetClass TexturePoolBudgetClassOf(TexturePoolClass pool) noexcept;

struct TexturePoolConfig {
    uint64_t non_rt_block_bytes = kTexturePoolBlockBytes;
    uint64_t rt_block_bytes = kTexturePoolBlockBytes;
    uint64_t small_block_bytes = kTexturePoolBlockBytes;
    uint64_t non_rt_alignment = kTexturePlacementAlignment;
    uint64_t rt_alignment = kTexturePlacementAlignment;
    uint64_t small_alignment = kSmallTexturePlacementAlignment;
    uint64_t small_max_texture_bytes = kSmallTextureMaxBytes;
    // The blocks one pool may open; zero is as many as the requests need. A
    // bounded pool refuses a request it cannot place rather than growing.
    uint32_t max_blocks_per_pool = 0;
};

// One texture the allocator has to place. `size` is the texture's whole
// footprint (every subresource), not one row.
struct TexturePoolRequest {
    uint64_t id = 0;
    uint64_t size = 0;
    bool render_target = false;
};

enum class TexturePoolOutcome : uint32_t {
    Placed = 0,
    Invalid = 1,      // no bytes, or a texture larger than its pool's block
    OutOfMemory = 2,  // the pool's block ceiling was reached
    // The id is already live. An id names one placement, so a second placement
    // with it is refused rather than shadowing the first: `Free` would name one
    // of the two and the other would hold its bytes until `Reset`.
    DuplicateId = 3,
    // The shared-memory spill guard held the new block this request needed.
    Held = 4,
    // The shared-memory spill guard was armed without a usable card budget.
    GuardRefused = 5,
};

const char* TexturePoolOutcomeName(TexturePoolOutcome outcome) noexcept;

// What one `Trim` gave back: the blocks that carried no live placement, and the
// bytes they held.
struct TexturePoolTrimStats {
    uint32_t blocks_released = 0;
    uint64_t bytes_released = 0;
};

// Where a texture sits. `block` is the pool's own block index, and `offset` is
// the byte the texture starts at inside that block.
struct TexturePoolAllocation {
    uint64_t id = 0;
    TexturePoolClass pool = TexturePoolClass::kNonRenderTarget;
    uint32_t block = 0;
    uint64_t offset = 0;
    uint64_t size = 0;       // the bytes reserved (the request rounded to alignment)
    uint64_t alignment = 0;
    uint64_t block_bytes = 0;
    uint64_t padding_bytes = 0;  // the alignment rounding the placement paid
};

// Three fixed-block pools of placed textures, suballocated with a first-fit hole
// walk per block.
//
// The allocator never moves a texture: a free extent goes back to its block and
// is coalesced with its neighbours, and the next placement of the same size finds
// it. A block is opened only when no existing block holds a hole large enough, so
// a pool of small textures stays in one block until it is genuinely full instead
// of opening a block per texture.
//
// A block that frees its last texture stays open by default, because the next
// texture of that pool usually wants the same hole and closing and reopening it
// would churn the host heap. The bytes it holds are still the pool's VRAM, so the
// allocator reports them (`IdleBlockBytes`) and hands them back on `Trim`, which
// is what a title calls when a level's streamed set is dropped or when the DXGI
// budget says to: a trimmed block is released, and the live placements of the
// pool keep the offsets they already had.
class TexturePoolAllocator {
public:
    explicit TexturePoolAllocator(TexturePoolConfig config = {});
    TexturePoolAllocator(const TexturePoolAllocator&) = delete;
    TexturePoolAllocator& operator=(const TexturePoolAllocator&) = delete;

    // Places the texture. On `Placed` the allocation is filled; on a refusal it
    // is zeroed and nothing is changed in the pool.
    TexturePoolOutcome Allocate(const TexturePoolRequest& request, TexturePoolAllocation& out);

    // Frees the placement with `id`. False when no live placement has that id.
    bool Free(uint64_t id);

    // Releases the placements a budget plan named and reports the bytes the pool
    // gave back. This is the eviction side of the 4-class tracker: the plan says
    // which reservations go, and the pool turns those ids into freed bytes and a
    // trimmed block when the last texture in it is gone. An id the pool does not
    // hold is skipped, because a reservation may stand for a committed resource
    // that is not a pooled texture.
    uint64_t Evict(const blackwall::VramBudgetPlan& plan,
                   TexturePoolTrimStats* trimmed = nullptr);

    // Drops every placement and every block.
    void Reset();

    const TexturePoolConfig& Config() const noexcept { return config_; }
    // Attaches an optional shared-memory spill guard consulted before a new
    // block is committed. Null (the default) leaves the pool unchanged.
    void SetSpillGuard(SharedMemorySpillGuard* guard);
    SharedMemorySpillGuard* GetSpillGuard() const;
    // Issue #1206: attaches the counted upload byte ledger a released texture
    // gives its counted bytes back to. Every placement `Free` or `Evict`
    // releases is handed to the ledger after the pool lock drops, so a texture
    // released while a read of it is still in flight returns its remaining
    // counted bytes to the upload queue. Null (the default) leaves the release
    // path exactly as it was.
    void SetUploadByteLedger(UploadByteGiveBack* ledger);
    UploadByteGiveBack* GetUploadByteLedger() const;
    bool Contains(uint64_t id) const;
    size_t AllocationCount() const;

    struct PoolUsage {
        uint32_t blocks = 0;
        uint64_t block_bytes = 0;  // the bytes the blocks hold
        uint64_t used_bytes = 0;   // the bytes the placements hold
        uint64_t peak_used_bytes = 0;
        // The bytes a hole walk loses to alignment between placements.
        uint64_t padding_bytes = 0;
    };
    PoolUsage Usage(TexturePoolClass pool) const;
    uint64_t UsedBytes() const;
    uint64_t BlockBytes() const;

    // The bytes the pool holds in blocks no live placement sits in, and the whole
    // allocator's own total: the VRAM a `Trim` would give back.
    uint64_t IdleBlockBytes(TexturePoolClass pool) const;
    uint64_t IdleBlockBytes() const;

    // Releases every block that carries no live placement, in all three pools.
    // The live placements keep their block numbers and offsets, so nothing the
    // caller holds changes address; a released block's index stays an empty
    // slot until a later allocation reuses it.
    TexturePoolTrimStats Trim();

    struct Stats {
        uint64_t allocations = 0;
        uint64_t frees = 0;
        uint64_t refused_invalid = 0;
        uint64_t refused_ceiling = 0;
        uint64_t refused_duplicate = 0;
        uint64_t blocks_opened = 0;
        uint64_t blocks_trimmed = 0;
        uint64_t trimmed_bytes = 0;
    };
    Stats GetStats() const;

private:
    struct Extent {
        uint64_t offset = 0;
        uint64_t size = 0;
    };
    struct Block {
        uint64_t bytes = 0;
        // The free extents, ascending and coalesced, that no placement holds.
        std::vector<Extent> free;
        // No placement holds any byte of this block: one free extent, from zero.
        bool idle() const {
            return free.size() == 1 && free[0].offset == 0 && free[0].size == bytes;
        }
    };
    struct Pool {
        std::vector<Block> blocks;
        uint64_t used_bytes = 0;
        uint64_t peak_used_bytes = 0;
        uint64_t padding_bytes = 0;
    };
    struct Live {
        uint64_t id = 0;
        TexturePoolClass pool = TexturePoolClass::kNonRenderTarget;
        uint32_t block = 0;
        uint64_t offset = 0;
        uint64_t size = 0;
    };

    static size_t PoolIndex(TexturePoolClass pool) noexcept;
    uint64_t AlignmentOf(TexturePoolClass pool) const noexcept;
    uint64_t BlockBytesOf(TexturePoolClass pool) const noexcept;
    bool PlaceInBlock(Block& block, uint64_t reserved, uint64_t alignment, uint64_t& out_offset);
    void ReturnExtent(Block& block, uint64_t offset, uint64_t size);
    // The unlocked forms of the public calls; every public entry takes the lock.
    TexturePoolOutcome AllocateLocked(const TexturePoolRequest& request, TexturePoolAllocation& out);
    bool FreeLocked(uint64_t id, uint64_t& out_bytes);
    bool ContainsLocked(uint64_t id) const;
    TexturePoolTrimStats TrimLocked();

    TexturePoolConfig config_{};
    Pool pools_[static_cast<size_t>(TexturePoolClass::Count)];
    std::vector<Live> live_;
    Stats stats_{};
    SharedMemorySpillGuard* spill_guard_ = nullptr;
    UploadByteGiveBack* upload_ledger_ = nullptr;
    mutable std::mutex mutex_;
};

// ---------------------------------------------------------------------------
// The COPY queue a shadow's dirty bytes are fed on (stage F47)
// ---------------------------------------------------------------------------
//
// A submission used to carry its dirty pages on the title's thread: the upload
// buffer was mapped, the copies recorded, the list executed, and the thread
// waited on a fence before the staging buffer could be used again. One pass of
// copies therefore cost one blocking wait, and a frame with several passes cost
// one wait each. The console has no such stall, because its copies are queued.
//
// The copies now go to a queue of their own and are synchronized by fence
// value. A pass is planned, recorded and submitted, and the value its fence
// will reach is what the caller keeps; the staging slot the pass reads is held
// until that value has completed, and a slot is taken back by comparing
// completed values rather than by waiting for one. A caller that runs out of
// slots either grows the ring or waits once for the oldest pass, and the
// difference between the two is what the feeder counts.

// One copy the copy queue records: the bytes of the resource and where they sit
// in the staging slot the pass reads.
struct CopyQueueCopy {
    ShadowUploadRange range;      // the bytes of the resource
    uint64_t staging_offset = 0;  // bytes from the start of the pass's slot
};

// One ExecuteCommandLists on the copy queue.
struct CopyQueuePass {
    uint32_t index = 0;         // 0-based within the plan
    uint32_t staging_slot = 0;  // the slot the pass reads
    uint64_t fence_value = 0;   // the value the queue signals when it has run
    std::vector<CopyQueueCopy> copies;
    uint64_t bytes = 0;         // bytes of the resource it copies
    uint64_t staging_bytes = 0; // bytes of its slot it reads
};

// How the dirty bytes of one resource are fed to the copy queue.
struct CopyQueueFeedOptions {
    // The bytes of one staging slot, which is also the most one pass copies.
    uint64_t staging_slot_bytes = kShadowStagingChunkBytes;
    // The staging slots the caller owns. A pass reads one slot, so a plan over
    // more than one slot's worth of bytes needs more than one pass.
    uint32_t slots = 2;
    // The most copies one pass records; zero is no bound.
    uint32_t max_copies_per_pass = 0;
    // The fence value the queue has already signalled.
    uint64_t fence_base = 0;
};

struct CopyQueueFeedPlan {
    std::vector<CopyQueuePass> passes;
    uint64_t bytes = 0;         // the resource bytes every pass copies together
    uint64_t fence_values = 0;  // distinct fence values the plan needs
    uint64_t fence_first = 0;
    uint64_t fence_last = 0;
    uint32_t slots_used = 0;
};

// Plans the copy queue's passes over the dirty ranges of one resource.
//
//  - every byte of every range is carried exactly once and in order, and each
//    range is clipped to the resource;
//  - a pass reads one staging slot, so a pass carries no more than
//    `staging_slot_bytes` and no more than `max_copies_per_pass` copies;
//  - a range that does not fit in the rest of a slot starts the next pass, and
//    the slots are used round-robin so consecutive passes do not fight over
//    one;
//  - the passes are numbered from zero and their fence values are
//    `fence_base + 1`, `fence_base + 2`, and so on, which is what tells two
//    passes apart without a wait.
//
// A slot size of zero, no slots, or no range is refused rather than answered
// with a plan that copies nothing.
Status PlanCopyQueueFeeding(
    uint64_t resource_size,
    const std::vector<ShadowUploadRange>& ranges,
    const CopyQueueFeedOptions& options,
    CopyQueueFeedPlan& out);

// The staging ring a submission hands its copies to, and the fence values that
// hold each slot.
//
// The feeder never blocks: `AcquireSlot` compares the completed fence value with
// the value each slot is held by and answers false when every slot is still in
// flight. That false is a stall the caller pays for by waiting once, which it
// reports here, or by growing the ring, and the two are counted apart. A slot is
// released by `CompleteThrough` alone, so a caller that mismeasures what the
// queue finished cannot free a slot a pass still reads.
class CopyQueueFeeder {
public:
    explicit CopyQueueFeeder(uint64_t staging_slot_bytes,
                             uint32_t slots = 2);

    // Reserves the next free slot for a pass of `bytes` bytes and answers the
    // fence value that pass will signal. False when every slot is still in
    // flight, or when `bytes` is more than one slot holds.
    bool AcquireSlot(uint64_t bytes, uint32_t& out_slot, uint64_t& out_fence_value);

    // The queue signalled `fence_value`: every slot held by a value at or below
    // it is free again. An older value than the one already completed changes
    // nothing.
    void CompleteThrough(uint64_t fence_value);

    // The caller waited once because every slot was in flight.
    void ReportStall();
    void ReportStallEnded();

    // Adds `slots` slots to the ring, which is the other answer to a full ring.
    void Grow(uint32_t slots);

    uint64_t staging_slot_bytes() const { return staging_slot_bytes_; }
    uint32_t slots() const { return static_cast<uint32_t>(slot_fences_.size()); }
    uint32_t slots_in_flight() const;
    uint32_t slots_free() const;
    uint64_t completed_fence() const { return completed_fence_; }
    // The value the next acquired slot is held by, without acquiring it.
    uint64_t next_fence_value() const { return next_fence_value_; }

    struct Stats {
        uint64_t slots_acquired = 0;
        uint64_t slots_released = 0;
        uint64_t stalls = 0;
        uint64_t stall_waits = 0;
        uint64_t bytes_staged = 0;
        uint32_t max_in_flight = 0;
        uint32_t grown_slots = 0;
    };

    Stats GetStats() const;

private:
    uint64_t staging_slot_bytes_ = 0;
    // The fence value each slot is held by; zero is a free slot.
    std::vector<uint64_t> slot_fences_;
    uint64_t next_fence_value_ = 1;
    uint64_t completed_fence_ = 0;
    bool stalled_ = false;
    Stats stats_;
};

// ---------------------------------------------------------------------------
// The bidirectional byte-run diff of a UAV readback (stage F47)
// ---------------------------------------------------------------------------
//
// A readback copied the whole resource back and then compared it page by page on
// one thread, so a shader that wrote 4 KiB of an 8 MiB buffer cost 8 MiB of copy
// and 16 MiB of comparison. A UAV's writes are sparse and its readback is
// frequent, so the comparison is now a byte-run walk that runs over the AVX2
// kernel when the host has one, and it looks at both directions at once:
//
//  - a byte the resource changed and the CPU's copy did not is written back to
//    the CPU's copy;
//  - a byte the CPU wrote and the resource did not is uploaded to the resource;
//  - a byte both sides changed to different values is a conflict, which is
//    named and counted rather than resolved by overwriting one of them.
//
// The snapshot is what makes the three copies comparable: it is the CPU's copy
// as it stood when the submission was recorded, so a CPU write that happened
// while the GPU was running is told apart from a byte neither side touched.

// One run of bytes a diff asks the caller to move.
struct ByteRun {
    uint64_t offset = 0;
    uint64_t size = 0;
};

// What one bidirectional diff found, as runs in resource coordinates.
struct UavReadbackDiff {
    // The resource's bytes the CPU's copy is missing.
    std::vector<ByteRun> writeback_runs;
    // The CPU's bytes the resource is missing.
    std::vector<ByteRun> upload_runs;
    // The bytes both sides changed to different values. Neither run above
    // covers them, so a caller that ignores this field writes back nothing that
    // would clobber a CPU write it has not seen.
    std::vector<ByteRun> conflict_runs;
    uint64_t writeback_bytes = 0;
    uint64_t upload_bytes = 0;
    uint64_t conflict_bytes = 0;
    uint64_t compared_bytes = 0;
    // Whether the AVX2 kernel ran. False is the scalar walk, which answers the
    // same runs and is the path every host without AVX2 takes.
    bool vectorized = false;
};

// Whether the host can run the AVX2 kernel of the diff: an x86 CPU with AVX2
// and an operating system that saves the wide registers.
bool UavDiffVectorizedPathAvailable() noexcept;

// "avx2" or "scalar", for a log line or a test's own output.
const char* UavDiffPathName() noexcept;

// Diffs three copies of the same `bytes` bytes: the submission's `snapshot`, the
// CPU's copy now, and the resource's `gpu_copy`.
//
// `coalesce_bytes` is the gap two runs may have and still be reported as one, so
// two changed bytes a few untouched bytes apart cost one copy rather than two.
// `use_vector` asks for the AVX2 kernel; it is used only when the host has one,
// and the result says which path ran.
Status DiffUavReadback(const void* snapshot,
                       const void* cpu_copy,
                       const void* gpu_copy,
                       uint64_t bytes,
                       uint64_t coalesce_bytes,
                       bool use_vector,
                       UavReadbackDiff& out);

// The same diff, always on the scalar walk. It is the reference the vector kernel
// is checked against and the path a host without AVX2 takes.
Status DiffUavReadbackScalar(const void* snapshot,
                             const void* cpu_copy,
                             const void* gpu_copy,
                             uint64_t bytes,
                             uint64_t coalesce_bytes,
                             UavReadbackDiff& out);

// Copies the bytes `runs` name from `src` to `dst`. The runs are clipped to
// `bytes`, so a plan made against one buffer cannot read past another.
Status CopyByteRuns(void* dst, const void* src, uint64_t bytes,
                    const std::vector<ByteRun>& runs);

// The CPU's copy as it stood when a submission was recorded.
class UavReadbackSnapshot {
public:
    UavReadbackSnapshot() = default;

    // Copies `bytes` bytes of the CPU's copy. A second call replaces the
    // capture, which is what a new submission does.
    Status Capture(const void* bytes, uint64_t size);

    void Reset();
    bool captured() const { return !bytes_.empty(); }
    uint64_t size() const { return bytes_.size(); }
    const void* data() const { return bytes_.empty() ? nullptr : bytes_.data(); }

    // The diff of the capture against the CPU's copy now and the resource's
    // bytes. Refused when the capture is empty, which is a readback that has no
    // snapshot to compare against.
    Status Diff(const void* cpu_copy,
                const void* gpu_copy,
                uint64_t coalesce_bytes,
                bool use_vector,
                UavReadbackDiff& out) const;

private:
    std::vector<uint8_t> bytes_;
};

// ---------------------------------------------------------------------------
// The hierarchical two-level write watch (stage F80): the journal
// ---------------------------------------------------------------------------
//
// The dirty-page journal of one watched region, striped over the 64 address
// shards and counted per 2 MiB super-chunk.
//
// The journal holds byte-exact ranges - the caller's own bounds, not whole
// pages - so a take answers exactly what was marked, joined where two marks
// touch. The counters are the second level: `Mark` bumps the counter of every
// super-chunk its bytes cover, by the 64 KiB pages the mark touched, and
// nothing ever resets one. A refresh pass that asks `PlanColdSkip` pays one
// atomic load per super-chunk and nothing else.
class ShardedWriteWatchJournal {
public:
    explicit ShardedWriteWatchJournal(uint64_t region_bytes);
    ShardedWriteWatchJournal(const ShardedWriteWatchJournal&) = delete;
    ShardedWriteWatchJournal& operator=(const ShardedWriteWatchJournal&) = delete;

    // Records the write of `[offset, offset + bytes)`. A mark that names no
    // byte of the region, or one that starts past its end, is refused; one
    // that runs past the end is clipped to it.
    Status Mark(uint64_t offset, uint64_t bytes);

    // The ranges marked since the last take, in order of offset and joined
    // where they touch, and the counters snapshotted: the next `PlanColdSkip`
    // skips the super-chunks nothing was written to since this call.
    Status Take(std::vector<DirtyRange>& out);

    // The same answer without the drain (the F71 peek, applied to the
    // journal): the marks stay for the next take.
    Status Peek(std::vector<DirtyRange>& out);

    // Which super-chunks a refresh pass has to scan. A super-chunk whose
    // monotonic counter equals the last take's snapshot is cold: nothing was
    // written to any page of it, and the pass skips it in O(1). The answer
    // names the super-chunks to scan and counts the ones it skips.
    struct ColdSkip {
        std::vector<uint32_t> scan;  // super-chunk indices the pass scans
        uint32_t skipped = 0;        // super-chunks the pass skips
        uint32_t total = 0;          // super-chunks the region has
    };
    ColdSkip PlanColdSkip();

    // The monotonic write counter of one super-chunk: the 64 KiB pages the
    // region's writes have touched in it since the journal was made. A
    // counter never goes down, and a write to a page that was already dirty
    // still bumps it.
    uint64_t SuperChunkWrites(uint32_t super_chunk) const;
    uint32_t super_chunk_count() const noexcept { return super_chunk_count_; }
    uint64_t region_bytes() const noexcept { return region_bytes_; }

    // The ranges one shard holds right now, without taking them. A test's
    // answer to whether a mark landed in the shard its address names.
    size_t ShardRangeCount(uint32_t shard) const;

    struct Stats {
        uint64_t marks = 0;              // Mark calls accepted
        uint64_t bytes_marked = 0;       // bytes the accepted marks covered
        uint64_t takes = 0;
        uint64_t ranges_taken = 0;       // ranges the takes answered
        uint64_t pages_counted = 0;      // 64 KiB pages the marks covered
        uint64_t cold_scanned = 0;       // super-chunks the plans scan
        uint64_t cold_skipped = 0;       // super-chunks the plans skip
        uint32_t shards_with_ranges = 0; // distinct shards holding ranges, as of the last take or peek
    };
    Stats GetStats() const;

private:
    struct Shard {
        // Mutable: a const query (`ShardRangeCount`) takes the same lock the
        // marks take.
        mutable std::mutex mutex;
        // The shard's marked ranges, in order of offset and joined where they
        // touch. A shard's ranges are not contiguous in the region - the
        // striping is modulo the shard count - so a take joins across shards
        // once, after every shard's own ranges are spliced out.
        std::vector<DirtyRange> ranges;
    };

    void MarkLocked(Shard& shard, const DirtyRange& range);
    void SpliceLocked(size_t shard_index, std::vector<DirtyRange>& out,
                      uint32_t& shards_with_ranges);

    uint64_t region_bytes_ = 0;
    uint32_t super_chunk_count_ = 0;
    // The shard is not movable (its mutex is neither), so the array is a
    // fixed one, built once with the journal.
    std::array<Shard, kWatchShardCount> shards_;
    // The monotonic write counter of each super-chunk. One atomic per
    // super-chunk, so `PlanColdSkip` reads them with no lock held. The array
    // is allocated once and never resized: an atomic can neither move nor
    // copy, so a vector of them could not grow.
    std::unique_ptr<std::atomic<uint64_t>[]> super_chunk_writes_;
    // What the last take saw of those counters. `Take` alone writes it, under
    // `take_mutex_`; the plans read it under the same lock.
    std::vector<uint64_t> last_seen_;
    mutable std::mutex take_mutex_;
    // The counters, each its own atomic: a mark takes the lock of its one
    // shard and nothing else.
    std::atomic<uint64_t> marks_{0};
    std::atomic<uint64_t> bytes_marked_{0};
    std::atomic<uint64_t> takes_{0};
    std::atomic<uint64_t> ranges_taken_{0};
    std::atomic<uint64_t> pages_counted_{0};
    std::atomic<uint64_t> cold_scanned_{0};
    std::atomic<uint64_t> cold_skipped_{0};
    std::atomic<uint32_t> shards_with_ranges_{0};
};

// ---------------------------------------------------------------------------
// Issue #998: generation-tagged immutable range tracking
// ---------------------------------------------------------------------------
//
// A streamed or write-combined buffer is finalized once the bytes the title
// wrote have reached the host resource. From that point until a write or an
// unmap invalidates it, the finalized range is immutable at its generation:
// the submission path can skip the write-watch query and the host re-copy for
// it. An invalidation bumps the generation and clears only the touched bytes,
// so syncing resumes exactly where the title wrote again. With the class B
// switch off the caller keeps the existing write-watch and copy path.

inline constexpr const char* kImmutableRangeTrackingEnvVar =
    "BLACKWALL_IMMUTABLE_RANGE_TRACKING";

// Exact "1" arms generation-tagged immutable range tracking; any other value
// or unset leaves it off.
bool ImmutableRangeTrackingEnabled() noexcept;

// One finalized immutable span and the generation it was finalized at.
struct ImmutableRangeSpan {
    uint64_t offset = 0;
    uint64_t size = 0;
    uint64_t generation = 0;
};

// Tracks finalized immutable byte ranges over a region and tags each with the
// generation at which it became immutable. All public methods are thread-safe.
class ImmutableRangeTracker {
public:
    explicit ImmutableRangeTracker(uint64_t region_bytes = 0);

    // Sets the region size and drops every tracked span and counter.
    void Configure(uint64_t region_bytes);

    uint64_t region_bytes() const noexcept;
    // The current generation tag. Invalidation bumps it.
    uint64_t generation() const noexcept;

    // Marks [offset, offset + size) immutable at the current generation,
    // merging touching or overlapping spans. A span past the region is clipped.
    // Answers the generation tag in `out_generation` when asked.
    Status Finalize(uint64_t offset, uint64_t size, uint64_t* out_generation = nullptr);

    // Removes the immutable marking from [offset, offset + size), splitting a
    // spanning range into its untouched head and tail, and bumps the generation.
    // Returns true when it invalidated at least one tracked byte.
    bool Invalidate(uint64_t offset, uint64_t size);

    // Drops every tracked range and bumps the generation. Returns true when
    // there was a tracked range to drop.
    bool InvalidateAll();

    // True when every byte of [offset, offset + size) is finalized immutable.
    bool IsImmutable(uint64_t offset, uint64_t size) const;

    // The generation tag of the immutable span that covers the whole requested
    // range, or false when it is not immutably covered (or spans generations).
    bool RangeGeneration(uint64_t offset, uint64_t size, uint64_t* out_generation) const;

    // False when the whole requested range is immutable, which lets the caller
    // bypass its write-watch query. Counts the skipped query.
    bool ShouldQueryWriteWatch(uint64_t offset, uint64_t size);

    // Drops the immutable portions of each dirty range. A range fully covered
    // by finalized immutable bytes is removed and counted; a partially covered
    // range yields only its non-immutable fragments.
    Status FilterDirtyRanges(const std::vector<DirtyRange>& dirty,
                             std::vector<DirtyRange>& out);

    // The live immutable spans in ascending offset order.
    std::vector<ImmutableRangeSpan> Ranges() const;

    struct Stats {
        uint64_t finalize_calls = 0;
        uint64_t finalized_bytes = 0;
        uint64_t invalidations = 0;
        uint64_t skipped_queries = 0;
        uint64_t filtered_ranges = 0;
        uint64_t filtered_bytes = 0;
    };
    Stats GetStats() const;

    // Clears the spans and counters; the region size stays configured.
    void Reset();

private:
    bool IsImmutableLocked(uint64_t offset, uint64_t size) const;

    mutable std::mutex mutex_;
    uint64_t region_bytes_ = 0;
    uint64_t generation_ = 1;
    std::vector<ImmutableRangeSpan> ranges_;
    Stats stats_;
};

// ---------------------------------------------------------------------------
// Issue #998: list-close transient constant fills
// ---------------------------------------------------------------------------
//
// A title records a root-constant table that lives in the transient pool in
// execute-read memory. Copying those bytes on the queue submission thread
// stalls submission behind the pool; copying them on the recording thread when
// the command list closes moves the work off the submission path. The batch
// stores only the fill descriptors while the list records, then copies the
// bytes once into its stable staging buffer at Commit. With the class B switch
// off the list path does not enqueue any fill.

inline constexpr const char* kListCloseTransientConstEnvVar =
    "BLACKWALL_LIST_CLOSE_TRANSIENT_CONST";

// Exact "1" arms list-close transient constant fills; any other value or unset
// leaves it off.
bool ListCloseTransientConstEnabled() noexcept;

// One constant table fill recorded during list recording: where the data sits
// in the transient pool and which root constant destination it fills.
struct TransientConstantFillRequest {
    uint32_t slot = 0;
    uint32_t dest_dword_offset = 0;
    uint64_t destination = 0;
    const void* source = nullptr;
    uint64_t bytes = 0;
};

// One fill after Commit copied its bytes into the batch's staging buffer.
struct StagedTransientConstantFill {
    uint32_t slot = 0;
    uint32_t dest_dword_offset = 0;
    uint64_t destination = 0;
    uint64_t staging_offset = 0;
    uint64_t bytes = 0;
};

// Queues transient constant table fills while a list records and copies their
// bytes at list close. All public methods are thread-safe.
class ListCloseTransientConstantFills {
public:
    ListCloseTransientConstantFills() = default;
    ListCloseTransientConstantFills(const ListCloseTransientConstantFills&) = delete;
    ListCloseTransientConstantFills& operator=(const ListCloseTransientConstantFills&) = delete;

    // Records one fill. The bytes are not copied here; Commit copies them on
    // the thread that closes the list.
    Status Enqueue(uint32_t slot, uint32_t dest_dword_offset, uint64_t destination,
                   const void* source, uint64_t bytes);

    // Copies every pending fill into the stable staging buffer, in enqueue
    // order, and answers the staged copies in `out`. The pending queue is
    // drained. A batch with no pending fill answers an empty copy list.
    Status Commit(std::vector<StagedTransientConstantFill>& out);

    const void* staged_data() const;
    uint64_t staged_bytes() const;
    size_t pending_count() const;
    bool empty() const;

    // Drops pending fills and the staged buffer. Counters stay cumulative.
    void Reset();

    struct Stats {
        uint64_t enqueued = 0;
        uint64_t closes = 0;
        uint64_t committed_fills = 0;
        uint64_t committed_bytes = 0;
        uint64_t refused = 0;
    };
    Stats GetStats() const;

private:
    mutable std::mutex mutex_;
    std::vector<TransientConstantFillRequest> pending_;
    std::vector<StagedTransientConstantFill> copies_;
    std::vector<uint8_t> staging_;
    Stats stats_;
};

// ---------------------------------------------------------------------------
// Issue #765: the small shadow and streamed range wiring behind one switch
// ---------------------------------------------------------------------------
//
// Two allocators landed unwired in this tree: PlacedShadowSlabAllocator (issue
// #682, small GPU-owned shadow buffers) and StreamedBufferRangePool (issue
// #685, transient sub-ranges over host resource slabs). The duplicate F80
// ShadowSlabPool was removed when this became the first runtime call site, as
// ADR 0005 binds. Issue #765 wires both behind the single class B switch
// BLACKWALL_SHADOW_SLAB_ALLOCATOR (exact `1`, off by default, read fresh on
// every decision). With the switch off the shim takes the per-buffer committed
// paths it always took and none of these counters move.
//
// ShadowSlabWiring serializes one PlacedShadowSlabAllocator lane (the shim
// keeps one lane per device) and counts the requests served from a slab and the
// per-buffer fallbacks when a slab was refused or exhausted. A request over the
// small-shadow threshold or one the retention cap turns into a standalone
// answer is counted as a fallback and the caller keeps its per-buffer path.
//
// StreamedRangeWiring wraps a StreamedBufferRangePool with the same counting
// contract for transient streamed ranges (the packed readback staging range): a
// carved range is a slab carve, and a pool refusal (zero size, alignment
// overflow, request larger than a slab, slab exhaustion or a slab factory that
// refuses) is a per-buffer fallback. Slab creation and destruction go through
// the callbacks the caller supplies; the wrapper counts the slabs and slab
// bytes the callbacks created and released.

inline constexpr std::size_t kShadowSlabStagingAlignmentBytes = 64ull * 1024ull;
inline constexpr std::size_t kShadowSlabStagingMaxBytes = kSmallShadowThresholdBytes;
inline constexpr uint64_t kStreamedRangeSlabBytes = 4ull * 1024ull * 1024ull;
inline constexpr uint64_t kStreamedRangeDefaultAlignment = 256;

bool ShadowSlabAllocatorEnabled() noexcept;

struct ShadowSlabWiringStats {
    uint64_t slabs = 0;          // slabs the allocator keeps
    uint64_t slab_bytes = 0;     // bytes the kept slabs hold
    uint64_t live_bytes = 0;     // bytes the live slab carves hold
    uint64_t carves = 0;         // requests served from a slab
    uint64_t fallbacks = 0;      // requests counted for the per-buffer path
};

class ShadowSlabWiring {
public:
    explicit ShadowSlabWiring(std::size_t slab_bytes = kDefaultShadowSlabBytes,
                              std::size_t alignment = kDefaultShadowAlignment);
    ShadowSlabWiring(const ShadowSlabWiring&) = delete;
    ShadowSlabWiring& operator=(const ShadowSlabWiring&) = delete;

    // Carves `bytes` from a slab. Returns true and fills `out` for a slab
    // allocation; returns false (and counts a fallback) for an oversized
    // request, an allocator refusal, or a standalone answer from the cap.
    bool Allocate(std::size_t bytes, std::size_t alignment, SlabAllocation& out);

    // Returns a slab allocation to its slab. False when the allocator refused it.
    bool Free(const SlabAllocation& alloc);

    // Retires empty slabs and answers how many were retired.
    std::size_t RetireUnusedSlabs();

    // True while the slab id names a slab the allocator still keeps.
    bool HasSlab(std::int64_t slab_id) const;

    ShadowSlabWiringStats Stats() const noexcept;

private:
    PlacedShadowSlabAllocator allocator_;
    uint64_t carves_ = 0;
    uint64_t fallbacks_ = 0;
};

struct StreamedRangeWiringStats {
    uint64_t slabs = 0;          // slabs the pool currently keeps
    uint64_t slab_bytes = 0;     // bytes those slabs hold
    uint64_t carves = 0;         // ranges the pool carved
    uint64_t fallbacks = 0;      // range requests that fell back per buffer
    uint64_t slab_creates = 0;   // slabs the factory created
    uint64_t slab_releases = 0;  // slabs destroyed
};

class StreamedRangeWiring {
public:
    explicit StreamedRangeWiring(StreamedBufferPoolConfig config);
    ~StreamedRangeWiring();
    StreamedRangeWiring(const StreamedRangeWiring&) = delete;
    StreamedRangeWiring& operator=(const StreamedRangeWiring&) = delete;

    Status Allocate(uint64_t bytes, uint64_t alignment, StreamedBufferRange& out);
    Status Free(const StreamedBufferRange& range, uint64_t fence_value = 0);
    void RetireCompleted(uint64_t completed_fence);
    StreamedRangeWiringStats Stats() const;

private:
    // The counters come before the pool: the pool's destructor invokes the
    // destroy_slab callback this wrapper installed, and that callback updates
    // these atomics, so the pool must be destroyed while they are still alive.
    std::atomic<uint64_t> slabs_{0};
    std::atomic<uint64_t> slab_bytes_{0};
    std::atomic<uint64_t> carves_{0};
    std::atomic<uint64_t> fallbacks_{0};
    std::atomic<uint64_t> slab_creates_{0};
    std::atomic<uint64_t> slab_releases_{0};
    std::unique_ptr<StreamedBufferRangePool> pool_;
};

// ---------------------------------------------------------------------------
// The async spill-back promotion (stage F80)
// ---------------------------------------------------------------------------
//
// A shadow buffer the device could not hold in VRAM lives in system memory
// until the pressure clears, and a buffer whose bytes the title only reads -
// a read-only one, nothing a shader writes through - can move back into VRAM
// while the frame runs, because nothing has to be written back to it first.
// The promoter below is the planner of that pass: it orders the spilled
// candidates oldest first, promotes the read-only ones while a per-frame byte
// budget lasts, and leaves the rest spilled for the next frame, so a frame's
// promotions never cost more than the budget names.

// The bytes one frame's promotion pass may spend.
inline constexpr uint64_t kSpillBackFrameBudgetBytes = 64ull * 1024ull * 1024ull;

struct SpillBackPlan {
    // The candidates this pass promotes, oldest first.
    std::vector<uint64_t> ids;
    // The bytes the pass moves.
    uint64_t bytes = 0;
    // The candidates the budget or the writeback rule left spilled.
    uint64_t deferred = 0;
};

// Plans and counts the promotion passes. `NoteSpilled` registers a spilled
// shadow buffer (or updates one it already knows); `NoteResident` retires a
// candidate that was promoted or that no longer is spilled; `Plan` answers
// the pass for one frame.
class SpillBackPromoter {
public:
    SpillBackPromoter() = default;
    SpillBackPromoter(const SpillBackPromoter&) = delete;
    SpillBackPromoter& operator=(const SpillBackPromoter&) = delete;

    void NoteSpilled(uint64_t id, uint64_t bytes, bool read_only);
    void NoteResident(uint64_t id);
    void Forget(uint64_t id);

    // The pass over the candidates the promoter knows, at most `budget_bytes`
    // of them. A candidate a write may land in (not read-only) is never
    // promoted: its bytes would have to be written back first, which is the
    // work the pass exists to avoid. One the budget cannot hold is deferred,
    // and so is every candidate behind it - the pass does not reorder.
    SpillBackPlan Plan(uint64_t budget_bytes = kSpillBackFrameBudgetBytes);

    struct Stats {
        uint64_t registered = 0;       // NoteSpilled calls for new candidates
        uint64_t resident = 0;         // candidates retired by NoteResident
        uint64_t promoted = 0;         // candidates the plans named
        uint64_t promoted_bytes = 0;
        uint64_t deferred = 0;         // candidates the plans left spilled
        uint64_t dirty_skipped = 0;    // candidates a write may land in
        uint64_t passes = 0;
    };
    Stats GetStats() const;

private:
    struct Candidate {
        uint64_t bytes = 0;
        bool read_only = false;
        bool spilled = true;
        uint64_t seq = 0;  // when the candidate was spilled, oldest first
    };
    std::unordered_map<uint64_t, Candidate> candidates_;
    uint64_t next_seq_ = 0;
    // The counters are atomic: `Plan` reads the candidates under the mutex
    // and adds to them after, so a plan never holds the lock while it works.
    struct {
        std::atomic<uint64_t> registered{0};
        std::atomic<uint64_t> resident{0};
        std::atomic<uint64_t> promoted{0};
        std::atomic<uint64_t> promoted_bytes{0};
        std::atomic<uint64_t> deferred{0};
        std::atomic<uint64_t> dirty_skipped{0};
        std::atomic<uint64_t> passes{0};
    } stats_;
    mutable std::mutex mutex_;
};

// ---------------------------------------------------------------------------
// The fence-delayed off-lock release (stage F80)
// ---------------------------------------------------------------------------
//
// A D3D12 resource the runner is done with cannot be released the moment the
// title asks: the GPU may still be reading its bytes, and `Release` called
// under the submission's own work destroys the resource in the middle of the
// work that uses it. The queue below holds a retired resource until the fence
// has run past the work that could touch it - the delay is the flights in
// flight plus a fixed margin - and hands the caller the ids whose time has
// come, so the destruction itself runs outside the submission's locks.

// The fixed part of the delay, added to the frames still in flight.
inline constexpr uint64_t kDeferredReleaseFenceDelay = 64;

struct DeferredReleaseStats {
    uint64_t retired = 0;      // resources the queue took
    uint64_t released = 0;     // resources a poll has named
    size_t pending_peak = 0;   // the most the queue has held at once
};

// The queue holds ids, not resources: the caller keeps its own map of what an
// id names, retires the id when the resource is no longer needed, and destroys
// what `Poll` answers wherever the submission lock is not.
class DeferredReleaseQueue {
public:
    DeferredReleaseQueue() = default;
    DeferredReleaseQueue(const DeferredReleaseQueue&) = delete;
    DeferredReleaseQueue& operator=(const DeferredReleaseQueue&) = delete;

    // Retires `id`. The resource may be released once the fence reaches
    // `current_fence_value + flights + kDeferredReleaseFenceDelay`. A second
    // retirement of an id still pending keeps the later of the two fences.
    void Retire(uint64_t id, uint64_t current_fence_value, uint64_t flights);

    // The ids whose delay the completed fence has run past, in the order they
    // were retired, and gone from the queue. The caller destroys each one
    // outside the submission lock; the queue holds no lock the submission
    // path ever takes.
    std::vector<uint64_t> Poll(uint64_t completed_fence_value);

    // The resources the queue still holds.
    size_t PendingCount() const;
    DeferredReleaseStats GetStats() const;

private:
    struct Pending {
        uint64_t id = 0;
        uint64_t release_fence = 0;
        uint64_t seq = 0;
    };
    std::vector<Pending> pending_;
    uint64_t next_seq_ = 0;
    DeferredReleaseStats stats_;
    mutable std::mutex mutex_;
};

// ---------------------------------------------------------------------------
// The deferred release wiring (issue #581)
// ---------------------------------------------------------------------------
//
// The queue above landed with no caller: a resource proxy the title released
// to zero was destroyed on the spot, under whatever locks the thread that
// called `Release` held, and on a title that churns resources the submitting
// thread stalled behind the destruction. This wiring is the piece the D3D12.X
// shim drives: it owns the queue, keeps the destroy action of each retired
// resource under the id the queue holds, and runs those actions only after the
// fence has passed and only when the caller says the submission lock is not
// held.
//
// Behind `BLACKWALL_DEFERRED_RELEASE_QUEUE` (exact `1`, off by default, read
// fresh on every retirement): with the switch off the shim takes the path it
// took before this wiring existed - the destroy action runs inline and no
// counter of the wiring moves.

// The switch that arms the deferred release. Only the exact value "1" arms it.
inline constexpr const char* kDeferredReleaseQueueEnvVar = "BLACKWALL_DEFERRED_RELEASE_QUEUE";

// "1" arms the deferred release; anything else, unset or empty included,
// leaves it off.
bool DeferredReleaseSwitchIsOn(const char* value) noexcept;

// The switch read fresh from the environment, so a test that flips the
// variable in its own process sees the flip.
bool DeferredReleaseQueueEnabled() noexcept;

// Holds the retired resources of one process. `Retire` names a destroy action
// under a fresh id and hands the id, the current fence value and the flights
// in flight to the queue; `Poll` runs the destroy actions whose fence has run
// past, in retirement order; `DrainAll` runs every action still held when no
// fence will pass any more (device teardown).
//
// Lock rule: the destroy actions never run under a lock of this object, and
// `Poll` and `DrainAll` run nothing while the caller names the submission lock
// as held, so a destroy never lands inside the submission path's locked
// section. The actions are user code: a destroy may retire another resource.
class DeferredReleaseWiring {
public:
    using DestroyAction = std::function<void()>;

    DeferredReleaseWiring() = default;
    DeferredReleaseWiring(const DeferredReleaseWiring&) = delete;
    DeferredReleaseWiring& operator=(const DeferredReleaseWiring&) = delete;

    // Retires one resource. A null action retires nothing and answers 0. The
    // answer is the retirement id, the handle the shim's own table can use.
    uint64_t Retire(DestroyAction destroy, uint64_t current_fence_value, uint64_t flights);

    // Runs the destroy actions whose fence the completed value has run past,
    // in retirement order, with no lock of this object held. While
    // `under_submission_lock` is true nothing runs and every action stays
    // pending for a later poll. Returns how many actions ran.
    size_t Poll(uint64_t completed_fence_value, bool under_submission_lock = false);

    // Runs every destroy action still held, in retirement order, under the
    // same lock rule as `Poll`. Returns how many actions ran.
    size_t DrainAll(bool under_submission_lock = false);

    // The resources the wiring still holds.
    size_t PendingCount() const;
    DeferredReleaseStats GetStats() const;

private:
    size_t RunActions(const std::vector<uint64_t>& ids);

    std::atomic<uint64_t> next_id_{1};
    DeferredReleaseQueue queue_;
    mutable std::mutex actions_mutex_;
    std::unordered_map<uint64_t, DestroyAction> actions_;
};

// The stats line of the wiring: "defrel_queued=<n> defrel_released=<n>
// defrel_peak_pending=<n>" (the resources retired, the ones a poll released
// and the most the wiring held at once).
std::string FormatDeferredReleaseStats(const DeferredReleaseStats& stats);

// ---------------------------------------------------------------------------
// The commit-headroom valve and long-session memory smoother (issue #580)
// ---------------------------------------------------------------------------
//
// A long session keeps caches, staging buffers and buffer shadows with fixed
// lifetimes, so on a 16 GiB machine the process commit climbs toward the limit
// and the failure arrives as an allocation the runner had every chance to
// avoid. The valve is the explicit headroom policy in front of that climb.
//
// `PlanCommitValve` is the decision, taken from the current commit charge and
// a configured commit ceiling:
//
//  * below the approach threshold - `approach_permille` of the ceiling - it
//    does nothing at all;
//  * approaching the ceiling it trims cache victims only, and a bounded step
//    per consultation so one frame does not pay for the whole trim;
//  * at the ceiling it adds staging pools to the victims;
//  * over the ceiling it may drop spillable shadows too, in the same step-free
//    emergency pass, until the commit is back under the ceiling.
//
// Victims are ordered cache first, then staging, then spillable shadows;
// within a category the least recently used goes first, with the id as the
// tie-break. A pool that can be trimmed in byte-sized pieces (the kept-mip
// cache, an idle staging pool) may be taken part-way; a shadow is freed whole.
// Whatever the target could not be met with is reported as deferred bytes, so
// the caller's counters show a trim that has more to do rather than claiming a
// trim that did not happen.
//
// The switch `BLACKWALL_COMMIT_VALVE` arms the valve; only the exact value `1`
// does, and the caller reads it fresh. `BLACKWALL_COMMIT_VALVE_CEILING_BYTES`
// configures the ceiling; with it absent or unusable the running host's own
// commit limit is the ceiling, and a host that cannot answer one refuses
// rather than guessing. `CommitValve` is the stateful wrapper: it accounts the
// checks, trims, trimmed bytes, deferred trims and refusals, and logs exactly
// one bounded line per trim.

// The switch that arms the valve. Only the exact value "1" arms it.
inline constexpr const char* kCommitValveEnvVar = "BLACKWALL_COMMIT_VALVE";
// The ceiling in bytes a run may configure instead of the host's own limit.
inline constexpr const char* kCommitValveCeilingEnvVar = "BLACKWALL_COMMIT_VALVE_CEILING_BYTES";
// The share of the ceiling at which the valve starts trimming, in permille.
inline constexpr uint32_t kCommitValveApproachPermille = 850;
// The share of the ceiling a trim aims to leave the commit at, in permille.
inline constexpr uint32_t kCommitValveLowWaterPermille = 750;
// The most one non-emergency pass trims, so a trim is a bounded slice of work.
inline constexpr uint64_t kCommitValveTrimStepBytes = 256ull * 1024ull * 1024ull;
// The quarter-second throttle shared by the commit checks (the commit valve
// consult and the commit-headroom shed). A caller keeps `last_run_us` in an
// atomic initialised to `kCommitThrottleNeverRunUs`; the first call is always
// due, and a later call is due once `interval_us` has elapsed. A clock that
// reads earlier than `last_run_us` is treated as due rather than stalling the
// check.
inline constexpr int64_t kCommitThrottleNeverRunUs = std::numeric_limits<int64_t>::min();
inline constexpr int64_t kCommitThrottleIntervalUs = 250000;
bool CommitThrottleDue(int64_t last_run_us, int64_t now_us,
                       int64_t interval_us = kCommitThrottleIntervalUs) noexcept;

enum class CommitValveState : uint32_t {
    kBelowThreshold = 0,
    kApproaching = 1,
    kAtLimit = 2,
    kOverLimit = 3,
};

// The order a victim becomes eligible and is dropped in.
enum class CommitValveCategory : uint32_t {
    kCache = 0,
    kStaging = 1,
    kSpillableShadow = 2,
};

const char* CommitValveStateName(CommitValveState state) noexcept;
const char* CommitValveCategoryName(CommitValveCategory category) noexcept;

// "1" arms the valve; anything else, an unset variable included, leaves it off.
bool CommitValveSwitchIsOn(const char* value) noexcept;

// A configured ceiling in bytes: a plain positive decimal number, or zero when
// the value is absent, empty, non-decimal or zero (the host limit applies).
uint64_t CommitValveCeilingFromValue(const char* value);

// The host's total commit limit in bytes (Windows `ullTotalPageFile`), or zero
// on a host that cannot answer one; zero makes the valve refuse to act.
uint64_t HostCommitLimitBytes();

// The commit charge of this process in bytes, or zero on a host that cannot
// answer one; the caller then falls back to the tracked trimmable usage.
uint64_t ProcessCommittedBytes();

struct CommitValveConfig {
    // The commit ceiling in bytes. Zero means no ceiling is configured and
    // every consult is refused.
    uint64_t ceiling_bytes = 0;
    uint32_t approach_permille = kCommitValveApproachPermille;
    uint32_t low_water_permille = kCommitValveLowWaterPermille;
    // Per-pass cap on a non-emergency trim; zero removes the cap.
    uint64_t max_trim_bytes_per_pass = kCommitValveTrimStepBytes;
};

// One trimmable thing the valve may pick: a whole shadow, or an aggregate pool
// (cache, staging) that may be taken part-way.
struct CommitValveCandidate {
    uint64_t id = 0;
    CommitValveCategory category = CommitValveCategory::kCache;
    uint64_t bytes = 0;
    uint64_t last_used_ms = 0;
    // True for a pool the caller can trim by byte count; false for a victim
    // that is freed whole (a shadow). A whole victim is selected even when its
    // bytes carry the plan past the target.
    bool partial_allowed = false;
};

struct CommitValvePlan {
    CommitValveState state = CommitValveState::kBelowThreshold;
    // Bytes that have to be released to bring the commit back to the low water
    // mark. Zero below the threshold or when the consult is refused.
    uint64_t target_trim_bytes = 0;
    // The victims to drop, in the order they were selected. A partial pool
    // carries the byte count to take from it, not its whole size.
    std::vector<CommitValveCandidate> victims;
    uint64_t planned_trim_bytes = 0;
    // Target bytes this pass could not reach (the step cap or not enough
    // eligible victims), deferred to a later consult.
    uint64_t deferred_bytes = 0;
    bool deferred = false;
    // True when no ceiling is configured and nothing was decided.
    bool refused = false;
};

// The pure policy: computes the target trim amount and selects the victims for
// the given commit charge, ceiling and candidate set.
CommitValvePlan PlanCommitValve(uint64_t commit_bytes, const CommitValveConfig& config,
                                const std::vector<CommitValveCandidate>& candidates);

struct CommitValveStats {
    uint64_t checks = 0;
    uint64_t trims = 0;
    uint64_t trimmed_bytes = 0;
    uint64_t deferred_trims = 0;
    uint64_t deferred_bytes = 0;
    uint64_t refusals = 0;
    uint64_t victims_trimmed = 0;
};

// The one bounded line a trim logs.
std::string FormatCommitValveTrimLine(const CommitValvePlan& plan, uint64_t commit_bytes,
                                      uint64_t ceiling_bytes);

// The stateful valve: accounts the counters and logs one line per trim.
class CommitValve {
public:
    using LogSink = std::function<void(const std::string& line)>;

    explicit CommitValve(const CommitValveConfig& config = {});

    void Configure(const CommitValveConfig& config);
    CommitValveConfig GetConfig() const;

    // Replaces the log destination. With none set a trim writes one
    // `[Blackwall][commit-valve]` line to stderr.
    void SetLogSink(LogSink sink);

    // Consults the valve and accounts the plan. The caller applies the victims
    // against its own pools; the valve remembers none of them, so a snapshot of
    // what is left after a trim is what the next consult is given.
    CommitValvePlan Consult(uint64_t commit_bytes,
                            const std::vector<CommitValveCandidate>& candidates);

    CommitValveStats GetStats() const;

private:
    mutable std::mutex mutex_;
    CommitValveConfig config_{};
    LogSink sink_;
    CommitValveStats stats_{};
};


// ---------------------------------------------------------------------------
// Memory budget metrics and generic VRAM-band budgets (issue #582)
// ---------------------------------------------------------------------------
//
// A run reports its process memory (current and peak RSS and commit) and the
// GPU allocation bytes the runner tracks. The generic budget policy turns a
// device's dedicated VRAM into one of five bands and gives every band the same
// three ceilings, so a report on a small card and a report on a large card are
// read against the budget of the card they ran on instead of one fixed number.
//
// The band boundaries reuse the low-VRAM and console figures this tree already
// names: under 4 GiB, 4 to 6 GiB, 6 to 10 GiB, 10 to 16 GiB and 16 GiB or
// more. An unknown, UMA or software adapter reports no dedicated VRAM and
// falls to the lowest band, so an absent figure never reads as the largest
// card.
//
// Every ceiling has the same two thresholds: at or below warn_permille of the
// ceiling (800, 80 percent) the status is pass, above it and at or below the
// ceiling the status is warn, and above the ceiling the status is fail. A
// measurement is evaluated at the larger of its current and peak reading, so a
// peak that came back down still counts against the budget for the run.

inline constexpr uint64_t kMemoryBudgetGiB = 1024ull * 1024ull * 1024ull;
inline constexpr uint64_t kMemoryBudgetBand4GiB = 4ull * kMemoryBudgetGiB;
inline constexpr uint64_t kMemoryBudgetBand6GiB = 6ull * kMemoryBudgetGiB;
inline constexpr uint64_t kMemoryBudgetBand10GiB = 10ull * kMemoryBudgetGiB;
inline constexpr uint64_t kMemoryBudgetBand16GiB = 16ull * kMemoryBudgetGiB;
inline constexpr uint32_t kMemoryBudgetWarnPermille = 800;

enum class VramBand : uint32_t {
    kUnder4GiB = 0,
    k4To6GiB = 1,
    k6To10GiB = 2,
    k10To16GiB = 3,
    k16GiBPlus = 4,
};

// Stable band name: "under-4gib", "4to6gib", "6to10gib", "10to16gib" or
// "16gib-plus".
const char* VramBandName(VramBand band) noexcept;

// The band for `dedicated_vram_bytes`. Zero (unknown, UMA or software) selects
// the lowest band.
VramBand ClassifyVramBand(uint64_t dedicated_vram_bytes) noexcept;

enum class MemoryBudgetStatus : uint32_t {
    kPass = 0,
    kWarn = 1,
    kFail = 2,
};

// Stable status name: "pass", "warn" or "fail".
const char* MemoryBudgetStatusName(MemoryBudgetStatus status) noexcept;

struct MemoryBudgetLimits {
    uint64_t rss_bytes = 0;
    uint64_t commit_bytes = 0;
    uint64_t gpu_bytes = 0;
};

struct MemoryBudgetPolicy {
    VramBand band = VramBand::kUnder4GiB;
    uint32_t warn_permille = kMemoryBudgetWarnPermille;
    MemoryBudgetLimits limits{};
};

// The ceilings of one band:
//   under-4gib   rss 2 GiB  commit 3 GiB  tracked GPU 1 GiB
//   4to6gib      rss 3 GiB  commit 4 GiB  tracked GPU 2 GiB
//   6to10gib     rss 4 GiB  commit 6 GiB  tracked GPU 4 GiB
//   10to16gib    rss 6 GiB  commit 8 GiB  tracked GPU 8 GiB
//   16gib-plus   rss 8 GiB  commit 12 GiB tracked GPU 12 GiB
MemoryBudgetPolicy MemoryBudgetPolicyForBand(VramBand band) noexcept;
MemoryBudgetPolicy MemoryBudgetPolicyForDevice(uint64_t dedicated_vram_bytes) noexcept;

// ---------------------------------------------------------------------------
// Issue #1078: dynamic 4-class VRAM budgeter (class B)
// ---------------------------------------------------------------------------
//
// The static band policy above gives one tracked-GPU ceiling per VRAM band.
// The dynamic budgeter extends that ceiling into four residency classes -
// Cache, Placeable, TitleDemand and Required - with a frame-cached budget
// query and the eviction order Cache -> Placeable -> TitleDemand, never
// evicting Required. Class caps split the band's GPU budget in fixed shares
// (1/8 cache, 1/4 placeable, 3/8 title demand, 1/4 required); the live limit
// comes from the device's reported budget scaled by the margin, or from the
// band policy's ceiling when the device reports none.
//
// The switch is exact "1" and off by default; with it unset no shim allocation
// is charged to the budgeter and no trim is driven by it.

using VramBudgetClass = blackwall::VramBudgetClass;
inline constexpr size_t kVramBudgetClassCount =
    static_cast<size_t>(blackwall::VramBudgetClass::Count);
inline constexpr std::string_view kVramDynamicBudgetEnvVar = "BLACKWALL_VRAM_DYNAMIC_BUDGET";
bool VramDynamicBudgetFromValue(const char* value);

struct VramClassBudgetPolicy {
    VramBand band = VramBand::kUnder4GiB;
    uint64_t total_bytes = 0;
    uint64_t class_cap_bytes[static_cast<size_t>(blackwall::VramBudgetClass::Count)] = {};
    uint32_t margin_permille = blackwall::kVramBudgetDefaultMarginPermille;
};

// The four-class policy of one band, built from MemoryBudgetPolicyForBand's
// tracked-GPU ceiling.
VramClassBudgetPolicy VramClassBudgetPolicyForBand(VramBand band) noexcept;
VramClassBudgetPolicy VramClassBudgetPolicyForDevice(uint64_t dedicated_vram_bytes) noexcept;

// The frame-cached snapshot Query answers. `over_budget_bytes` is
// used_bytes - limit_bytes when positive, zero otherwise; `evictable_bytes`
// excludes the Required class.
struct VramDynamicBudgetSnapshot {
    uint64_t frame = 0;
    bool valid = false;
    VramBand band = VramBand::kUnder4GiB;
    uint64_t limit_bytes = 0;
    uint64_t used_bytes = 0;
    uint64_t over_budget_bytes = 0;
    uint64_t used_by_class[static_cast<size_t>(blackwall::VramBudgetClass::Count)] = {};
    uint64_t cap_by_class[static_cast<size_t>(blackwall::VramBudgetClass::Count)] = {};
    uint64_t evictable_bytes = 0;
    uint64_t required_bytes = 0;
};

// The dynamic 4-class budgeter: a VramBudgetTracker configured from a band
// policy, with the budget query cached per frame. Thread-safe.
class DynamicVramBudgeter {
public:
    DynamicVramBudgeter();
    explicit DynamicVramBudgeter(const VramClassBudgetPolicy& policy,
                                 blackwall::VramBudgetOptions options = {});
    DynamicVramBudgeter(const DynamicVramBudgeter&) = delete;
    DynamicVramBudgeter& operator=(const DynamicVramBudgeter&) = delete;

    void Configure(const VramClassBudgetPolicy& policy,
                   blackwall::VramBudgetOptions options = {});
    void ConfigureForBand(VramBand band, blackwall::VramBudgetOptions options = {});
    void ConfigureForDevice(uint64_t dedicated_vram_bytes,
                            blackwall::VramBudgetOptions options = {});
    VramClassBudgetPolicy Policy() const;
    blackwall::VramBudgetOptions Options() const;

    // Starts a frame: rebinds the tracker to `info` under the configured band
    // policy, recomputes and caches the snapshot, and answers that snapshot.
    // Repeated Query calls in the same frame return the cached value without
    // re-querying the tracker or the device.
    VramDynamicBudgetSnapshot BeginFrame(uint64_t frame_index,
                                         const blackwall::VramBudgetInfo& info);
    VramDynamicBudgetSnapshot Query() const;

    blackwall::VramBudgetPlan Plan(blackwall::VramBudgetClass cls, uint64_t bytes) const;
    blackwall::VramBudgetPlan Reserve(blackwall::VramBudgetClass cls, uint64_t id,
                                      uint64_t bytes);
    bool Release(uint64_t id);
    // Reclaim evicts classes strictly below highest_evictable in the order
    // Cache -> Placeable -> TitleDemand; the default kRequired never evicts a
    // Required reservation.
    blackwall::VramBudgetPlan PlanReclaim(
        blackwall::VramBudgetClass highest_evictable = blackwall::VramBudgetClass::kRequired) const;
    blackwall::VramBudgetPlan Reclaim(
        blackwall::VramBudgetClass highest_evictable = blackwall::VramBudgetClass::kRequired);

    uint64_t UsedBytes(blackwall::VramBudgetClass cls) const;
    uint64_t UsedBytes() const;
    uint64_t LimitBytes() const;
    size_t ReservationCount() const;
    uint64_t QueryCount() const;

private:
    blackwall::VramBudgetOptions EffectiveOptionsLocked() const;
    void FillSnapshotLocked(uint64_t frame);

    mutable std::mutex mutex_;  // dynamic budgeter state
    VramClassBudgetPolicy policy_{};
    blackwall::VramBudgetOptions options_{};
    blackwall::VramBudgetInfo last_info_{};
    blackwall::VramBudgetTracker tracker_{};
    VramDynamicBudgetSnapshot cached_{};
    mutable uint64_t query_count_ = 0;
};

// The status of `used_bytes` against `limit_bytes`: pass at or below 80
// percent, warn above 80 percent up to the limit inclusive, fail above the
// limit. A zero limit is an unset budget: zero usage passes and any usage
// fails. A warn_permille above 1000 is clamped to 1000.
MemoryBudgetStatus ClassifyMemoryBudget(
    uint64_t used_bytes,
    uint64_t limit_bytes,
    uint32_t warn_permille = kMemoryBudgetWarnPermille) noexcept;

struct MemoryBudgetUsage {
    uint64_t rss_bytes = 0;
    uint64_t peak_rss_bytes = 0;
    uint64_t commit_bytes = 0;
    uint64_t peak_commit_bytes = 0;
    uint64_t tracked_gpu_bytes = 0;
    uint64_t peak_tracked_gpu_bytes = 0;
};

struct MemoryBudgetMeasurement {
    VramBand band = VramBand::kUnder4GiB;
    MemoryBudgetLimits limits{};
    // The reading each status was evaluated at: the larger of current and peak.
    uint64_t rss_bytes = 0;
    uint64_t commit_bytes = 0;
    uint64_t tracked_gpu_bytes = 0;
    MemoryBudgetStatus rss = MemoryBudgetStatus::kPass;
    MemoryBudgetStatus commit = MemoryBudgetStatus::kPass;
    MemoryBudgetStatus gpu = MemoryBudgetStatus::kPass;
    MemoryBudgetStatus overall = MemoryBudgetStatus::kPass;
};

// Evaluates the three readings against the policy. `overall` is the worst of
// the three statuses (fail beats warn beats pass).
MemoryBudgetMeasurement EvaluateMemoryBudget(
    const MemoryBudgetUsage& usage,
    const MemoryBudgetPolicy& policy) noexcept;

// ---------------------------------------------------------------------------
// The console address view (d3d12_xs address-view slot)
// ---------------------------------------------------------------------------
//
// The console's address-view creation builds a shader resource view over a
// console address that no resource object names. The runner holds address
// ranges it can back: the resource ranges a title registered and the GPU
// address pools a title created. This planner resolves the record's address
// against those ranges, decides whether a host view can be built, and derives
// the host SRV shape from the record without touching a device.

// The console's address-view record is a fixed 64-byte structure. This tree's
// reading of its fields:
//   +0x00 uint32 format     the view's DXGI_FORMAT word (0 for a structured view)
//   +0x04 uint32 dimension  0 typed buffer, 1 structured buffer, 2 raw buffer
//   +0x08 uint32 stride     structured element stride in bytes, 0 otherwise
//   +0x0C uint32 reserved   must be 0
//   +0x10 uint64 size       bytes the view covers, 0 means to the range's end
//   +0x28 uint64 address    the console address the view names
inline constexpr size_t kConsoleAddressViewBytes = 64;
inline constexpr size_t kNoConsoleAddressRange = static_cast<size_t>(-1);
inline constexpr uint32_t kConsoleAddressSrvFormatR32Typeless = 39;

// One console address range a range registry backs. `host_backed` says a host
// resource serves the range; a range a page pool registers without a host
// resource is carried so the resolver still sees it, but it cannot become a
// host view.
struct ConsoleAddressRange {
    uint64_t base = 0;
    uint64_t size = 0;
    bool host_backed = false;
};

enum class ConsoleAddressSrvOutcome : uint32_t {
    kCreated = 0,   // a host-backed range holds the address
    kUnbacked = 1,  // no host-backed range holds the address
};

// The host SRV an address view becomes, decided device-free.
struct HostAddressSrvPlan {
    ConsoleAddressSrvOutcome outcome = ConsoleAddressSrvOutcome::kUnbacked;
    // The range that resolved the address, or kNoConsoleAddressRange.
    size_t range_index = kNoConsoleAddressRange;
    // The console address the record named.
    uint64_t address = 0;
    // Bytes from the backing range's base to the address.
    uint64_t range_offset = 0;
    // Bytes the view covers after clamping to the range's end.
    uint64_t size_in_bytes = 0;
    // The DXGI format the host SRV is written with (R32_TYPELESS for a raw
    // buffer, DXGI_FORMAT_UNKNOWN value 0 for a structured buffer).
    uint32_t format = 0;
    // 0 typed buffer, 1 structured buffer, 2 raw buffer.
    uint32_t view_dimension = 0;
    uint32_t structure_stride = 0;
    uint32_t first_element = 0;
    uint32_t num_elements = 0;
    bool raw = false;
};

// Plans the host SRV of one console address-view record. A record shorter or
// longer than kConsoleAddressViewBytes, a malformed dimension, a typed view
// with no format, or a structured view with a stride the host cannot take is
// refused with InvalidArgument. An address no host-backed range holds, or a
// null record, is `kUnbacked` with an Ok status: the caller writes the null
// view. When several ranges hold the address, the smallest host-backed range
// wins so a sub-range carving does not lose to a covering parent range.
Status PlanConsoleAddressSrv(
    const void* record,
    size_t record_bytes,
    const ConsoleAddressRange* ranges,
    size_t range_count,
    HostAddressSrvPlan& out);

// ---------------------------------------------------------------------------
// The spare-heap trimmer (issue #752)
// ---------------------------------------------------------------------------
//
// The four pools in this tree keep spare memory for per-frame churn, and each
// has a `Trim` that gives back the slabs and blocks nothing holds: the VRAM
// slab pool, the placed-texture allocator, the placed shadow-slab pool and the
// constant buffer pool. Spare memory is only worth returning while the card is
// under pressure and the churn the spare exists for has gone quiet, so a trim
// on every tick would fight the pool it is meant to help.
//
// `SpareHeapTrimmer` is the gate and the accounting. One tick takes a card
// usage reading and a millisecond clock, and opens only when the switch is on,
// the tick interval has elapsed and the reading is at or past the card target.
// With the gate open each listed pool whose last touch is at least the idle age
// old is trimmed through its own probe and the bytes its `Trim` answers are
// counted per pool; a pool touched inside the idle age is skipped and counted
// with its `Trim` uncalled. A pool with blocks in flight answers its own `Trim`
// (the pools keep those slabs). The switch `BLACKWALL_TRIM_SPARE_HEAP` arms the
// worker in `src/runtime/spare_heap_trim.cpp`; only the exact value `1` does.
// The card target is the warn threshold of the tracked GPU ceiling of the
// device's VRAM band (`SpareHeapTrimCardTargetBytes`). A zero target is unset
// and the gate refuses rather than trimming with no pressure reading.

// The switch that arms the periodic spare-heap trimmer. Only the exact value
// "1" arms it.
inline constexpr const char* kSpareHeapTrimEnvVar = "BLACKWALL_TRIM_SPARE_HEAP";
// How long a pool has to go untouched before its spare memory may be trimmed.
inline constexpr uint64_t kSpareHeapTrimIdleAgeMs = 5000;
// The least time between two trimmer ticks.
inline constexpr uint64_t kSpareHeapTrimTickMs = 1000;
// The most bytes one spare-heap trim pass gives back from one pool. The shim
// trims its VRAM slab pool in bounded passes so one tick cannot reclaim an
// unbounded run of slabs at once.
inline constexpr uint64_t kSpareHeapTrimMaxBytesPerPass = 64ull * 1024ull * 1024ull;

// The pools the trimmer drives, one probe each.
enum class SpareHeapPool : uint32_t {
    kVramSlabs = 0,
    kTextureBlocks = 1,
    kShadowSlabs = 2,
    kConstantBuffers = 3,
};
// One entry per pool kind, indexed by the enum value.
inline constexpr size_t kSpareHeapPoolCount = 4;

// Stable pool name: "vram-slabs", "texture-blocks", "shadow-slabs" or
// "constant-buffers".
const char* SpareHeapPoolName(SpareHeapPool pool) noexcept;

// "1" arms the trimmer; anything else, an unset variable included, leaves it
// off.
bool SpareHeapTrimSwitchIsOn(const char* value) noexcept;

// The card-pressure target in bytes for a device of `dedicated_vram_bytes`:
// the warn threshold (the band policy's warn permille) of the generic tracked
// GPU ceiling of its VRAM band. An unknown or software adapter (zero) selects
// the lowest band, so an absent figure never reads as the largest card.
uint64_t SpareHeapTrimCardTargetBytes(uint64_t dedicated_vram_bytes) noexcept;

struct SpareHeapTrimConfig {
    // Card pressure: a usage reading at or past this many bytes arms the gate.
    // Zero is unset and the gate refuses.
    uint64_t card_target_bytes = 0;
    // A pool is idle once this long has passed since its last touch.
    uint64_t idle_age_ms = kSpareHeapTrimIdleAgeMs;
    // The least time between two ticks; zero ticks every call.
    uint64_t tick_interval_ms = kSpareHeapTrimTickMs;
    // The switch value the caller resolved; false keeps every Trim uncalled.
    bool enabled = false;
};

// One pool as the trimmer sees it: the spare bytes it holds now (what a Trim
// would give back), and the Trim itself, which answers the bytes it returned.
struct SpareHeapPoolProbe {
    SpareHeapPool pool = SpareHeapPool::kVramSlabs;
    // Read on every tick so a probe registered once with the runtime worker
    // sees the pool's live spare bytes. Empty falls back to `spare_bytes`.
    std::function<uint64_t()> spare_reading;
    // A fixed reading for a direct Tick caller that has no live reading.
    uint64_t spare_bytes = 0;
    std::function<uint64_t()> trim;
};

enum class SpareHeapTrimGate : uint32_t {
    // The gate opened: the idle pools were trimmed.
    kRan = 0,
    // The switch was off: no Trim was called.
    kDisabled = 1,
    // The tick came before the tick interval elapsed: no Trim was called.
    kInterval = 2,
    // The card usage reading was below the target (or no target was set): no
    // Trim was called.
    kBelowTarget = 3,
};

// Stable gate name: "ran", "disabled", "interval" or "below-target".
const char* SpareHeapTrimGateName(SpareHeapTrimGate gate) noexcept;

// What one tick decided and did.
struct SpareHeapTrimResult {
    SpareHeapTrimGate gate = SpareHeapTrimGate::kDisabled;
    bool ran = false;
    // The bytes each pool's Trim returned this pass, indexed by SpareHeapPool.
    uint64_t bytes_returned[kSpareHeapPoolCount] = {};
    uint64_t pools_trimmed = 0;
    // Pools the idle-age gate kept out of this pass (touched inside the age).
    uint64_t pools_skipped_active = 0;
    uint64_t bytes_total = 0;
};

// The cumulative counters across every tick of one trimmer.
struct SpareHeapTrimStats {
    uint64_t ticks = 0;
    // Passes the gate let through and the ticks the gate skipped, among them
    // the ticks skipped for each gate reason.
    uint64_t passes = 0;
    uint64_t passes_skipped = 0;
    uint64_t skipped_disabled = 0;
    uint64_t skipped_interval = 0;
    uint64_t skipped_below_target = 0;
    uint64_t pools_trimmed = 0;
    uint64_t pools_skipped_active = 0;
    uint64_t bytes_returned[kSpareHeapPoolCount] = {};
    uint64_t bytes_total = 0;
};

// The one bounded line a pass logs: the gate, the reading, the bytes returned
// per pool and the cumulative passes the gate skipped.
std::string FormatSpareHeapTrimLine(const SpareHeapTrimResult& result,
                                    const SpareHeapTrimStats& stats, uint64_t usage_bytes,
                                    uint64_t card_target_bytes);

// The stateful trimmer: holds the gate state, the per-pool last-touch times
// and the counters. Thread-safe. The caller owns the pools and passes their
// probes to each tick; the trimmer never keeps a probe between ticks.
class SpareHeapTrimmer {
public:
    using LogSink = std::function<void(const std::string& line)>;

    explicit SpareHeapTrimmer(const SpareHeapTrimConfig& config = {});

    void Configure(const SpareHeapTrimConfig& config);
    SpareHeapTrimConfig GetConfig() const;
    // With no sink set a pass that trimmed or skipped a pool writes one
    // `[Blackwall][spare-trim]` line to stderr.
    void SetLogSink(LogSink sink);

    // Records that `pool` served work at `now_ms`; the idle age counts from
    // here. A pool never touched is idle.
    void NotePoolTouched(SpareHeapPool pool, uint64_t now_ms);

    // One periodic tick against a card usage reading. Opens the gate only when
    // enabled, the tick interval has elapsed and `usage_bytes` is at or past
    // the target, and then calls only the probes of pools idle past the age.
    SpareHeapTrimResult Tick(uint64_t now_ms, uint64_t usage_bytes,
                             const std::vector<SpareHeapPoolProbe>& pools);

    SpareHeapTrimStats GetStats() const;

private:
    mutable std::mutex mutex_;
    SpareHeapTrimConfig config_{};
    LogSink sink_;
    SpareHeapTrimStats stats_{};
    uint64_t last_touched_ms_[kSpareHeapPoolCount] = {};
    bool pool_touched_[kSpareHeapPoolCount] = {};
    bool has_ticked_ = false;
    uint64_t last_tick_ms_ = 0;
};

}  // namespace blackwall::gpu
