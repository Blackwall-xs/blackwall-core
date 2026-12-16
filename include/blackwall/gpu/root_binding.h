// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Direct root-signature binding promotion, same-list pending-write overlap,
// and a bounded cross-list constant buffer pool (issue #402).
//
// A console root signature names single resources through descriptor tables
// as readily as through root descriptors, and the host answers every table
// entry through the shader-visible heap: a descriptor indirection, a heap
// window, and the Bind VRAM the heap costs. A binding the shader reflection
// says is one view at one register has no reason to live in a table. It can be
// promoted into a root descriptor of its own, which names the resource's GPU
// address directly.
//
// Three decisions live here, all over plain values so they run without a
// device and without a title:
//
//  1. Promotion. Reflected bindings are walked once and each one is answered
//     with the reason it was or was not promoted. A sampler, a range of more
//     than one descriptor, a run-time indexed binding, a binding whose byte
//     range the caller cannot name, a duplicate register, a promotion beyond
//     the caller's limit, and a promotion that would push the signature past
//     the host's 64-DWORD budget are each refused for their own stated reason.
//     The decision is signed into a cache digest, so a cached pipeline or lift
//     built under one policy is never answered for another, and the switch is
//     an opt-out (`BLACKWALL_ROOT_BINDING_PROMOTION=0`).
//
//  2. Same-list pending writes. A promoted binding names a GPU address whose
//     bytes may have come from a CPU snapshot. Another op on the same command
//     list can write a byte range of that resource after the snapshot was
//     taken and before the draw that reads the binding, so the tracker keeps
//     the exact ranges written and answers the exact overlap question for the
//     range a binding covers. A cached binding whose range overlaps a pending
//     write, or whose snapshot generation is no longer current, is not used:
//     the caller rebinds it. A tracker that has no room for another range
//     turns conservative and answers every query as stale until it is reset,
//     never as fresh.
//
//  3. Constant buffer pool. A command list that uploads its own constant
//     buffers leaves them behind when it resets, and the next list of the same
//     queue type allocates the same sizes again. The pool is shared across
//     lists: a block a list releases returns to the reusable list of its queue
//     type, the next list of that type takes it back, and the bytes the pool
//     keeps are capped (32 MiB by default). The cached lists are the only
//     blocks eviction may take; a block a list still holds is never evicted.
//
// Nothing here names a title, a capture, a package or a guest offset. The
// bindings, ranges and blocks are the model's own.

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace blackwall {
namespace rdna2 {
struct NativeProgram;
struct ResourceBindings;
}  // namespace rdna2
}  // namespace blackwall

namespace blackwall::gpu::rootbinding {

// ---------------------------------------------------------------------------
// 1. Promotion of reflected bindings into root descriptors
// ---------------------------------------------------------------------------

// The host's root signature budget: 64 DWORDs in total, with a root descriptor
// costing two and a descriptor table costing one.
inline constexpr uint32_t kRootSignatureCostLimitDwords = 64;
inline constexpr uint32_t kRootDescriptorCostDwords = 2;
// A host root signature can hold no more parameters than the budget has DWORDs,
// because every parameter costs at least one.
inline constexpr uint32_t kRootSignatureParameterLimit = 64;
inline constexpr uint32_t kNoRootParameter = 0xFFFFFFFFu;

// The four descriptor classes a shader reflects, in the console descriptor
// range type order (CBV, SRV, UAV, SAMPLER). This is not the order
// `dx.resources` lists its class tables: the lifter's `ResourceClass` is SRV,
// UAV, CBV, SAMPLER, so an adapter must map by name and never by enum value.
enum class ReflectedClass : uint8_t {
    kCbv = 0,
    kSrv = 1,
    kUav = 2,
    kSampler = 3,
};

const char* ReflectedClassName(ReflectedClass cls) noexcept;

// The view shape a reflected binding names. D3D12 root descriptors accept a
// constant buffer or a raw/structured buffer view only; a texture or a typed
// buffer view stays in a descriptor table.
enum class ReflectedViewShape : uint8_t {
    kUnknown = 0,           // reflection states no shape
    kConstantBuffer = 1,    // a CBV's constant buffer
    kRawBuffer = 2,         // a raw (byte address) buffer view
    kStructuredBuffer = 3,  // a structured buffer view
    kTypedBuffer = 4,       // a typed `Buffer<T>` view, not a root descriptor
    kTexture = 5,           // any texture view, not a root descriptor
    kOther = 6,             // any other view, not a root descriptor
};

// One binding as shader reflection reports it. The caller fills the range size
// from the resource the binding names, or leaves it zero when the range is not
// known; the planner never promotes a range it cannot bound because the
// same-list overlap check could not be exact for it.
//
// An SRV or UAV must state `kRawBuffer` or `kStructuredBuffer` in `view_shape`
// to be eligible; any other shape, including `kUnknown`, is refused with
// `kViewNotBuffer`. A CBV is a constant buffer by class and does not need the
// shape to be filled.
struct ReflectedBinding {
    ReflectedClass cls = ReflectedClass::kCbv;
    uint32_t space = 0;
    uint32_t base_register = 0;
    // How many descriptors the binding's range spans. A root descriptor names
    // exactly one view, so a range of more than one stays a table.
    uint32_t count = 1;
    // The console root parameter the binding came from, or `kNoRootParameter`.
    uint32_t root_slot = kNoRootParameter;
    // A D3D12_SHADER_VISIBILITY; 0 is the host's ALL.
    uint32_t visibility = 0;
    // The bytes of the resource the binding covers, or 0 when unknown.
    uint64_t byte_size = 0;
    // The view shape reflection states for the binding.
    ReflectedViewShape view_shape = ReflectedViewShape::kUnknown;
    // A typed view's element type and component count, a structured buffer's
    // stride in bytes; zero when reflection states none.
    uint32_t element_type = 0;
    uint32_t components = 0;
    uint32_t stride = 0;
    // The binding is indexed at run time, so no single GPU address is known at
    // record time.
    bool dynamic_index = false;
    // The console already names the binding as a root descriptor.
    bool already_root = false;
};

// Why one reflected binding was or was not promoted.
enum class PromotionVerdict : uint8_t {
    kPromoted = 0,            // bound through a root descriptor of its own
    kAlreadyRoot = 1,         // the console already binds it as a root descriptor
    kDisabled = 2,            // the run opted out of promotion
    kSampler = 3,             // a sampler has no root descriptor form
    kRangeNotSingle = 4,      // the range spans more than one descriptor
    kDynamicIndex = 5,        // the binding is indexed at run time
    kUnknownRange = 6,        // the covered bytes are not known
    kDuplicateRegister = 7,   // another promoted binding already names it
    kPromotionLimit = 8,      // the caller's promotion limit was reached
    kCostBudget = 9,          // the host's 64-DWORD budget has no room for it
    kViewNotBuffer = 10,      // a texture or typed buffer has no root descriptor form
};

const char* PromotionVerdictName(PromotionVerdict verdict) noexcept;

struct PromotionOptions {
    // On by default; `BLACKWALL_ROOT_BINDING_PROMOTION=0` is the opt-out.
    bool enabled = true;
    // The DWORDs the signature's other parameters already reserve. Promotion
    // never pushes the total past the host's budget.
    uint32_t reserved_cost_dwords = 0;
    // The most bindings one plan promotes; 0 is no limit beyond the budget.
    uint32_t max_promotions = 0;
    // The host root parameter slot the first promoted parameter takes, so a
    // caller that keeps parameters of its own ahead of them can chain the two.
    uint32_t first_root_parameter = 0;
    // The visibility a promoted parameter takes when its binding states none.
    uint32_t default_visibility = 0;
};

// One binding the plan promoted. `root_parameter` is the host slot the caller
// assigns it to in the signature it builds from the plan.
struct PromotedRootDescriptor {
    uint32_t binding_index = 0;
    uint32_t root_parameter = 0;
    ReflectedClass cls = ReflectedClass::kCbv;
    uint32_t space = 0;
    uint32_t shader_register = 0;
    uint32_t visibility = 0;
    uint64_t byte_size = 0;
};

struct BindingDecision {
    uint32_t binding_index = 0;
    PromotionVerdict verdict = PromotionVerdict::kPromoted;
};

// What the promotion planner decided for one reflected binding table.
struct PromotionPlan {
    std::vector<PromotedRootDescriptor> promoted;
    std::vector<BindingDecision> decisions;
    // The DWORDs the promoted parameters cost, and the total with the reserved
    // cost the caller stated.
    uint32_t cost_dwords = 0;
    uint32_t total_cost_dwords = 0;
    // The policy digest the decision was made under, and the digest of the
    // promoted set itself. Both are what a pipeline cache or a lift contract
    // folds in so a cached result built under one plan is not reused for
    // another.
    uint64_t policy_digest = 0;
    uint64_t plan_digest = 0;
};

// Walks the reflected bindings and fills the plan. Every input binding has one
// decision, in input order, whether or not it was promoted. The walk never
// allocates a device object and reads no host state.
PromotionPlan PlanRootBindingPromotion(const ReflectedBinding* bindings, size_t count,
                                       const PromotionOptions& options);
PromotionPlan PlanRootBindingPromotion(const std::vector<ReflectedBinding>& bindings,
                                       const PromotionOptions& options);

// The promotion input the lifter's own resolved bindings answer: one entry per
// non-sampler binding, carrying the class, space, base register, span, view
// shape, element shape and the dynamic-index fact from the program's uses.
// `already_root` is derived from the program's root layout: a binding whose
// root slot is a console root descriptor (CBV, SRV or UAV) is marked already
// root, while a descriptor-table binding is not. Only a constant buffer states
// its size in the lift (its `cbv_size`); an SRV or UAV range is left unknown
// until the caller fills the size from the resource the binding names.
std::vector<ReflectedBinding> ReflectedBindingsFromLift(
    const blackwall::rdna2::NativeProgram& program,
    const blackwall::rdna2::ResourceBindings& bindings);

// The cache digest seed and prime the tree already uses for its cache keys.
inline constexpr uint64_t kDigestSeed = 1469598103934665603ull;
inline constexpr uint64_t kDigestPrime = 1099511628211ull;

// Whether an environment value means the run wants promotion. This is an
// opt-out: absent, empty, and every value except the single character '0'
// leave it on, so a typo cannot silently disable the path.
bool RootBindingPromotionSwitchIsOn(const char* value);
// The same question against `BLACKWALL_ROOT_BINDING_PROMOTION`, read fresh on
// every call so a test can flip it in its own process.
bool RootBindingPromotionEnabled();

// The options a default call uses: promotion on unless the run opted out.
PromotionOptions DefaultPromotionOptions();

// The cache digest of the promotion policy. Two runs that disagree about
// promotion must not share a pipeline-cache entry or a lift contract.
uint64_t RootBindingPolicyDigest(const PromotionOptions& options);

// Folds the promoted set into a cache digest, so a cached pipeline, lift or
// state entry signed against one plan is never answered for another.
uint64_t FoldRootBindingPlanDigest(uint64_t state_digest, const PromotionPlan& plan);

// ---------------------------------------------------------------------------
// 2. Same-list pending writes: exact range-aware overlap
// ---------------------------------------------------------------------------

// The most pending ranges one list tracks. A list that writes more distinct
// ranges than this turns conservative rather than forget one.
inline constexpr size_t kPendingWriteCapacity = 64;

// The byte ranges one command list wrote on the GPU and has not synced since.
//
// The tracker is per list, like the coherence map: it records what the list's
// own recorded ops wrote, and a sync the list recorded drops what the sync
// covers. Two ranges are checked as half-open intervals `[offset, offset +
// size)`, so two writes that touch at a boundary do not overlap and a range
// that starts in the middle of a write does. A size of zero names the rest of
// the resource and is read as unbounded.
//
// Wiring contract: every write the list records into a range a promoted
// binding covers must be reported with `NoteWrite` before the draw that reads
// the binding. `NoteSync` must only be called at the point where the list
// records a sync that genuinely makes the covered bytes current; it is not a
// plain fence. When `NoteSync` drops a pending write it advances `sync_epoch()`,
// and a cached binding recorded before that sync is refused until it is
// re-recorded from the current snapshot, so an old cached address can never be
// revalidated by a sync.
class PendingWriteRanges {
public:
    PendingWriteRanges() = default;

    // Records a write of `size` bytes at `offset` of `resource`. A range that
    // overlaps or touches a pending write of the same resource is joined with
    // it, so one resource's writes do not fill the table one page at a time.
    void NoteWrite(uint64_t resource, uint64_t offset, uint64_t size);

    // Records a sync covering `[offset, offset + size)` of `resource`: the
    // pending writes wholly inside that range are dropped. A pending write that
    // only partly overlaps is kept whole, because a sync over part of a write
    // does not make the rest of it current. A size of zero syncs the whole
    // resource. A sync asserts the covered bytes are current: call it only
    // from the wiring point that records that sync, never as a bare fence. A
    // sync that drops at least one range advances `sync_epoch()`.
    void NoteSync(uint64_t resource, uint64_t offset, uint64_t size);
    void NoteSyncAll(uint64_t resource);

    // Whether any pending write of `resource` overlaps `[offset, offset + size)`.
    // A query of size zero asks about the rest of the resource. After an
    // overflow the answer is always true, which is the conservative reading.
    bool Overlaps(uint64_t resource, uint64_t offset, uint64_t size) const;

    // The same, considering only writes recorded after `since_sequence`. A
    // binding cached at the tracker's current sequence stays usable while an
    // older pending write overlaps it, because that write is ordered before the
    // snapshot the binding was built from; a write recorded after it is not.
    bool OverlapsAfter(uint64_t resource, uint64_t offset, uint64_t size,
                       uint64_t since_sequence) const;

    // A monotonic count of the writes recorded so far. It is never reset, so a
    // sequence read before a `Reset` cannot be mistaken for one after it.
    uint64_t sequence() const noexcept { return sequence_; }

    // A monotonic count of the syncs that dropped a pending write. It is never
    // reset, and `PromotedBindingCache` refuses a binding recorded under an
    // older epoch, so a sync cannot revalidate a stale cached binding.
    uint64_t sync_epoch() const noexcept { return sync_epoch_; }

    // Forgets every pending write. A tracker that overflowed stops being
    // conservative here and nowhere else.
    void Reset();

    bool overflowed() const noexcept { return overflowed_; }
    size_t pending_count() const noexcept { return writes_.size(); }

    struct Stats {
        uint64_t writes = 0;      // NoteWrite calls accepted
        uint64_t coalesced = 0;   // writes joined with a pending range
        uint64_t syncs = 0;       // NoteSync calls that dropped at least one range
        uint64_t overflows = 0;   // writes the bounded table had no room for
    };
    Stats GetStats() const noexcept { return stats_; }

private:
    struct Write {
        uint64_t resource = 0;
        uint64_t offset = 0;
        // Zero names the rest of the resource (unbounded).
        uint64_t size = 0;
        // The sequence the write, or the newest write joined into this range,
        // was recorded at.
        uint64_t seq = 0;
    };

    std::vector<Write> writes_;
    bool overflowed_ = false;
    uint64_t sequence_ = 0;
    uint64_t sync_epoch_ = 0;
    Stats stats_{};
};

// The byte range of one resource a cached or promoted binding covers.
struct BindingRange {
    uint64_t resource = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
};

// The cached promoted bindings of one command list.
//
// A binding is cached together with the range it covers, the generation of the
// CPU snapshot its GPU address was built from, the pending-write sequence and
// the sync epoch at that moment. It may be used again only while no pending
// write recorded after it overlaps its range, the snapshot generation is still
// current, and no later sync has advanced the tracker's epoch; anything else is
// a miss the caller answers by rebinding from the CPU's bytes. A binding the
// cache has no room for is dropped (the oldest first), which is a miss and
// never a stale hit.
class PromotedBindingCache {
public:
    static constexpr size_t kCapacity = 32;

    PromotedBindingCache() = default;

    // Caches the GPU address of `key` over `range`, built from the CPU snapshot
    // at `snapshot_generation`, against the pending writes `pending` holds now.
    // A pending write recorded after this call and overlapping the range makes
    // the binding unusable; an earlier one is ordered before the snapshot and
    // does not. A later `NoteSync` that drops a write advances the pending
    // tracker's sync epoch and also makes the binding unusable. A key already
    // held is replaced in place, which keeps its slot: at capacity the entry
    // evicted is the first inserted, not the least recently used.
    void Record(uint32_t key, const BindingRange& range, const PendingWriteRanges& pending,
                uint64_t snapshot_generation, uint64_t gpu_address);

    // Whether the cached binding may still be published. False when the key is
    // not held, when a pending write recorded after the binding overlaps its
    // range, when its snapshot generation is not the current one, or when a
    // sync has advanced the pending tracker's epoch since it was recorded.
    bool Usable(uint32_t key, const PendingWriteRanges& pending,
                uint64_t current_generation) const;

    // The GPU address recorded for `key`, when the key is held.
    bool Lookup(uint32_t key, uint64_t* out_gpu_address) const;

    // Forgets every cached binding whose range overlaps the given range, and
    // answers how many were dropped.
    uint32_t InvalidateOverlapping(uint64_t resource, uint64_t offset, uint64_t size);

    // Forgets every cached binding whose snapshot generation is not the current
    // one, and answers how many were dropped.
    uint32_t InvalidateStale(uint64_t current_generation);

    void Forget(uint32_t key);
    void Reset();
    size_t count() const noexcept { return entries_.size(); }

    struct Stats {
        uint64_t recorded = 0;
        uint64_t hits = 0;
        uint64_t misses = 0;
        uint64_t invalidated_overlap = 0;
        uint64_t invalidated_snapshot = 0;
        uint64_t invalidated_sync = 0;
        uint64_t evictions = 0;
    };
    Stats GetStats() const noexcept { return stats_; }

private:
    struct Entry {
        uint32_t key = 0;
        BindingRange range;
        uint64_t pending_sequence = 0;
        uint64_t snapshot_generation = 0;
        uint64_t sync_epoch = 0;
        uint64_t gpu_address = 0;
    };

    Entry* Find(uint32_t key);
    const Entry* Find(uint32_t key) const;

    std::vector<Entry> entries_;
    mutable Stats stats_{};
};

// ---------------------------------------------------------------------------
// 3. Bounded cross-list constant buffer pool
// ---------------------------------------------------------------------------

// The bytes the pool may hold across every queue type, live and cached together.
inline constexpr uint64_t kConstantBufferPoolCapBytes = 32ull * 1024ull * 1024ull;
// The placement alignment a constant buffer block is rounded to.
inline constexpr uint64_t kConstantBufferAlignmentBytes = 256ull;
// The smallest and largest block the pool serves. A constant buffer view covers
// at most 64 KiB on the host.
inline constexpr uint64_t kConstantBufferMinBlockBytes = 256ull;
inline constexpr uint64_t kConstantBufferMaxBlockBytes = 64ull * 1024ull;
// 256 B .. 64 KiB in power-of-two classes.
inline constexpr uint32_t kConstantBufferSizeClasses = 9;

// The queue type a list submits to. A block released by a list returns to the
// reusable list of its own type and a later list of that type takes it back.
enum class QueueType : uint32_t {
    kDirect = 0,
    kCompute = 1,
    kCopy = 2,
    Count = 3,
};

const char* QueueTypeName(QueueType type) noexcept;

// The size class a request of `bytes` belongs to, or `kConstantBufferSizeClasses`
// when the request is empty or larger than any block the pool serves. The
// block of class `index` is `kConstantBufferMinBlockBytes << index` bytes.
uint32_t ConstantBufferSizeClassFor(uint64_t bytes) noexcept;
uint64_t ConstantBufferClassBytes(uint32_t size_class) noexcept;

struct ConstantBufferPoolConfig {
    uint64_t cap_bytes = kConstantBufferPoolCapBytes;
    // The most blocks one queue type's reusable list caches; 0 bounds it only
    // by the pool's cap.
    uint32_t max_cached_blocks_per_queue = 0;
};

enum class ConstantBufferPoolOutcome : uint32_t {
    kAcquired = 0,   // a fresh block, counted against the cap
    kReused = 1,     // a block taken from the queue type's reusable list
    kInvalid = 2,    // no bytes, or more bytes than one block holds
    kCapRefused = 3, // the cap cannot hold the block and no cached block was free
};

const char* ConstantBufferPoolOutcomeName(ConstantBufferPoolOutcome outcome) noexcept;

struct ConstantBufferBlock {
    uint32_t id = 0;  // the pool's handle, stable across reuse
    QueueType queue = QueueType::kDirect;
    uint32_t size_class = 0;
    uint64_t bytes = 0;  // the class's block size
    uint64_t requested_bytes = 0;
};

struct ConstantBufferPoolStats {
    uint64_t acquires = 0;       // blocks handed out successfully
    uint64_t reuses = 0;         // those taken from a reusable list
    uint64_t cross_list_reuses = 0;  // reuses by a list other than the one that released the block
    uint64_t releases = 0;       // blocks given back
    uint64_t evictions = 0;      // cached blocks dropped to stay inside a bound
    uint64_t refusals = 0;       // requests the pool could not serve
    uint64_t trimmed_blocks = 0; // cached blocks dropped by Trim
    uint64_t trimmed_bytes = 0;
    uint64_t live_blocks = 0;
    uint64_t live_bytes = 0;
    uint64_t cached_blocks = 0;  // blocks sitting in the reusable lists
    uint64_t cached_bytes = 0;
    uint64_t peak_bytes = 0;     // live and cached together, highest ever
};

// A bounded pool of constant buffer blocks shared across command lists.
//
// A block is acquired for a list of a queue type and released back to that
// type's reusable list. A later list of the same type (the cross-list half)
// takes a cached block of the same size class instead of allocating again. When
// a fresh block would take the pool past its cap, cached blocks are evicted
// least recently used first across every queue type; a block a list still holds
// is never evicted, so a request the live blocks leave no room for is refused
// rather than served by taking VRAM a list is still using. The pool owns no
// host resource: a block is a record the caller maps to its own allocation.
class ConstantBufferPool {
public:
    explicit ConstantBufferPool(ConstantBufferPoolConfig config = {});
    ConstantBufferPool(const ConstantBufferPool&) = delete;
    ConstantBufferPool& operator=(const ConstantBufferPool&) = delete;

    // Hands out a block of at least `bytes` for a list named `list_tag` on
    // `queue`. `list_tag` only tells two lists apart for the reuse counters.
    ConstantBufferPoolOutcome Acquire(uint64_t bytes, QueueType queue, uint64_t list_tag,
                                      ConstantBufferBlock& out);

    // Gives a live block back to its queue type's reusable list. False, with no
    // accounting moved, for a block the pool does not hold or one already
    // released. The live block is found by a linear scan over the live list.
    bool Release(uint32_t id, uint64_t list_tag);

    // Drops every cached block and answers the bytes that gave back. Live
    // blocks keep their bytes and their ids.
    uint64_t Trim();
    // Drops the cached blocks of one queue type.
    uint64_t TrimQueue(QueueType queue);

    // Drops every record. A caller that owns host allocations releases them
    // first: the pool does not know they exist. Ids restart at 1, so the
    // wiring must guarantee no live id crosses a Reset: a stale Release after
    // it could free a fresh live block.
    void Reset();

    ConstantBufferPoolStats GetStats() const;
    uint64_t live_bytes() const;
    uint64_t cached_bytes() const;
    uint64_t total_bytes() const;
    // How many blocks of `size_class` a queue type currently caches.
    uint32_t CachedBlocks(QueueType queue, uint32_t size_class) const;
    // How many blocks a queue type currently caches, whatever the class.
    uint32_t CachedBlocks(QueueType queue) const;

private:
    struct CachedBlock {
        uint32_t id = 0;
        uint32_t size_class = 0;
        uint64_t bytes = 0;
        uint64_t last_use = 0;
        uint64_t last_list = 0;
    };
    struct LiveBlock {
        uint32_t id = 0;
        QueueType queue = QueueType::kDirect;
        uint32_t size_class = 0;
        uint64_t bytes = 0;
        uint64_t requested_bytes = 0;
        uint64_t last_list = 0;
        uint64_t last_use = 0;
    };

    static size_t QueueIndex(QueueType queue) noexcept;
    bool EvictOneLocked();  // evicts the least recently used cached block
    // Drops the least recently used cached block of `queue` and answers its bytes.
    uint64_t DropOldestCachedLocked(QueueType queue);

    ConstantBufferPoolConfig config_{};
    std::vector<LiveBlock> live_;
    std::vector<CachedBlock> cached_[static_cast<size_t>(QueueType::Count)];
    uint64_t live_bytes_ = 0;
    uint64_t cached_bytes_ = 0;
    uint64_t peak_bytes_ = 0;
    uint32_t next_id_ = 1;
    uint64_t clock_ = 0;
    ConstantBufferPoolStats stats_{};
    mutable std::mutex mutex_;
};

}  // namespace blackwall::gpu::rootbinding
