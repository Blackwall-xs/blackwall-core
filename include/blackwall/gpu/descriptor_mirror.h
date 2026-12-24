// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F9 - a console descriptor heap is mirrored into a host heap that may be
// smaller than it, and the mirror is lock-free on the write path.
//
// A console shader-visible heap can name more than 1,000,000 descriptors, while
// a host adapter at D3D12 resource-binding Tier 3 stops at 1,000,000 views per
// heap type. Handing a console heap's size straight to the host therefore
// fails on those adapters, and a title that fills such a heap does not see why.
// The mirror here is the layer in between: every console slot has a virtual
// identity of its own, a host slot is handed to it when the title writes it, and
// the host slot is returned to a shared pool when the slot has to make room for
// another. That is what lets a heap larger than the host limit be served by a
// bounded host pool, with the pool's size stated once and the console's slot
// count left as it was.
//
// Two things in here are lock-free on the write path:
//
//   * a sharded slot table, where a console slot's host slot is published with
//     one atomic compare-and-swap and read back with one atomic load, so a
//     write of a slot that is already resident never takes a lock at all, and
//   * a dirty-slot bitset, one atomic word per 64 slots, where marking a written
//     slot is a `fetch_or` and a drain is an `exchange` per word, so a consumer
//     that wants the slots written since it last looked never blocks a writer.
//
// The lock that does exist is per shard and only taken when a slot has to be
// given a host slot for the first time, freed, or evicted. Two threads writing
// different shards never wait for each other, and a thread whose slot is
// already resident never waits for anyone.
//
// A host slot handed back to the pool is cleared before it is handed out again.
// The clearing is not done here - this file owns no device - but the mirror
// reports every recycled host slot through `TakeClears`, and the caller writes
// a null constant-buffer view over it. A recycled slot therefore never keeps a
// view of a resource that may already be gone.
//
// Issue #647: built with `twin_slots` on, the pool is split into a read half and
// a write half at one fixed offset. The read slot is what a submitted list
// names; the write twin is where a title's descriptor write lands. A write
// therefore never changes a read slot a list still names. Every committed write
// bumps the pair's generation, and one sync before an execute call drains the
// dirty bitset and copies back only the slots whose generation is ahead of the
// generation last synced. A resource destroy marks every slot that named the
// resource stale, so the next sync copies it again.
//
// Issue #773: an eviction candidate that was asked for again while resident is
// not evicted on the pass that reaches it. Its one-bit asked-again mark is
// consumed and the slot is promoted to the shard tail (the shard cursor moves
// past it). A later pass that reaches it without a new ask evicts it, counted
// as a re-eviction; a pinned slot is skipped before its mark is read, so a
// pinned window behaves as before.
//
// Issue #938: a title GPU handle computed over a twinned pool's upper half
// names a write twin, so `TranslateGpuHandleSlot` maps it to the pair's read
// slot or reports it untranslatable and counts it; a window ensured or moved
// on a twinned mirror carries the pair's write generation and synced mark with
// it; and `DrainReleasedResources` drains the released-resource list in
// bounded batches for the COM mirror execute path, counting what it drained.
//
// Nothing in this file reads a title, and no value here comes from one. The
// switch is off until a run asks for it: `kDescriptorMirrorEnabledByDefault` is
// the single place the default is written down, and with it off no heap is
// pooled, no bit is set and no slot is tracked, with one exception: a
// shader-visible heap larger than the effective view-heap limit is still made
// at the limit and pooled through the mirror, because the clamp a lifted shader
// carries names that limit's null slot (issue #531, `PlanConsoleDescriptorHeap`).

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace blackwall::gpu {

// The switch and the two values that reach the shim through the environment.
// The shim is a DLL with its own copy of this library and never sees the
// runner's configuration, so the runner publishes these before any title or
// shim is loaded and the shim reads them here.
inline constexpr std::string_view kDescriptorMirrorEnvVar = "BLACKWALL_DESCRIPTOR_MIRROR";
inline constexpr std::string_view kDescriptorHostLimitEnvVar = "BLACKWALL_DESCRIPTOR_HOST_LIMIT";

// The default is off: mirroring is a class B change.
inline constexpr bool kDescriptorMirrorEnabledByDefault = false;

// The host's own ceiling on a shader-visible heap, one million views. It is the
// D3D12 Tier 3 limit, and it is the number a console heap above it has to be
// brought under. It is ours to state, not measured: the adapter's real limit is
// read by the shim where the shim can, and this is the fallback a run without
// one uses.
inline constexpr uint32_t kDefaultHostDescriptorLimit = 1000000u;

// The smallest pool the mirror will build. A pool below a table's own window
// cannot serve a root descriptor table at all, so a configuration that names
// less gets this instead of a pool that refuses everything.
inline constexpr uint32_t kMinHostDescriptorPool = 64u;

// Issue #531: the view-heap limit as a contract with the translated shaders.
//
// The effective limit is a ceiling on every shader-visible host view heap: a
// CBV/SRV/UAV or sampler heap whose count exceeds it is built at the limit and
// served through a DescriptorMirror, whether or not BLACKWALL_DESCRIPTOR_MIRROR
// is armed, and the top `kDescriptorNullBankSlots` slots of the limit are
// reserved as a bank of typed null views (issue #583): the last slot holds the
// generic null (a null CBV, or a point sampler on a sampler heap) and the four
// below it hold the SRV, float UAV, uint UAV and raw UAV nulls. The shim writes
// the bank once when the heap is made, no console descriptor is placed in it,
// and the mirror pools only the slots before the bank, so every valid index
// below the limit maps to its own console descriptor. A view index a shader
// computes past the pool is clamped to the null slot of the kind the access
// declares, so the read returns a typed null view instead of a handle outside
// the heap, and a kind with no metadata falls back to the generic null slot.
// The limit is probed once before the first pipeline is translated, because a
// translated module carries the clamp it was built with, and the same limit is
// folded into the lift cache key so a run under another limit never reuses an
// entry made under this one. An index statically known to be inside the heap is
// left untouched: the clamp emits nothing for it.
//
// The ceiling is why `PlanConsoleDescriptorHeap` exists: a heap larger than the
// limit is never built whole, so the clamp bound the emitter writes and the
// null slot the heap actually carries cannot drift apart.

// The null slot index of a heap with `limit` slots: the last one.
inline constexpr uint32_t DescriptorNullSlotOf(uint32_t limit) noexcept {
    return limit == 0u ? 0u : limit - 1u;
}

// What the probe resolved: the effective host view-heap limit and the null slot
// the clamp names, plus whether the value came from the switch or the default.
struct DescriptorViewHeapLimit {
    uint32_t limit = kDefaultHostDescriptorLimit;
    uint32_t null_slot = kDefaultHostDescriptorLimit - 1u;
    bool from_environment = false;
};

// How many shards the slot table and the pool are cut into. A write picks the
// shard its console slot hashes to; sizeof(std::mutex) times this is the whole
// synchronization cost of the mirror.
inline constexpr uint32_t kDescriptorMirrorShardCount = 64u;

// The value both the mapping table and the pool use for "no slot".
inline constexpr uint32_t kInvalidDescriptorSlot = 0xFFFFFFFFu;

// Only "1" arms the mirror; an unset or other value leaves it off, which is how
// every other off-by-default switch in this tree reads.
bool DescriptorMirrorSwitchIsOn(const char* value);

// The host limit a published value names. A value that is absent, empty, not a
// plain decimal number or zero is not a limit and leaves the default in place.
uint32_t HostDescriptorLimitFromValue(const char* value);

// Issue #531: the effective host view-heap limit a published switch value names:
// the value `HostDescriptorLimitFromValue` reads, raised to `kMinHostDescriptorPool`.
uint32_t EffectiveHostDescriptorLimit(const char* value) noexcept;

// The pure probe: the effective limit and its null slot for a published value.
DescriptorViewHeapLimit ResolveDescriptorViewHeapLimit(const char* published) noexcept;

// The one line the probe logs, naming the effective limit, the null slot and
// whether the switch or the default answered.
std::string DescriptorViewHeapLimitLine(const DescriptorViewHeapLimit& resolved);

// The process probe, run before the first pipeline is translated: it resolves
// `BLACKWALL_DESCRIPTOR_HOST_LIMIT` once, records the answer and logs one line.
// Every later call answers the recorded value without logging again.
DescriptorViewHeapLimit ProbedDescriptorViewHeapLimit();

// Runs the probe again from the environment, records the new answer and logs
// it. Tests use it to pin that a switch change moves the limit and the lift
// key; the runner never needs it.
DescriptorViewHeapLimit ReprobeDescriptorViewHeapLimit();

// Issue #531, untyped form: an index before the null bank is answered unchanged,
// one inside the bank or past the heap becomes the generic null slot (limit - 1).
uint32_t ClampViewIndexToNullSlot(uint32_t index, uint32_t limit) noexcept;

// Issue #531: how one console descriptor heap is realized on the host. Both
// heap-creation paths of the shim (the COM device and the handle API) decide
// through this pure function, so the heap the shim makes and the bound the
// emitter clamps to cannot disagree.
//
// A shader-visible CBV/SRV/UAV or sampler heap whose console count exceeds the
// effective limit is mirrored whether or not the switch is armed: the host
// heap is made at the limit, its last slot is the reserved null slot, and the
// mirror pools the limit - 1 slots before it. The armed switch and the F65
// adapter ceiling add pooling for heaps the limit ceiling does not cover (a
// non-shader-visible view heap above the limit, or a heap the adapter driver
// refuses at the console count); neither removes it.
struct ConsoleDescriptorHeapPlan {
    // True when the heap is served through a DescriptorMirror.
    bool mirrored = false;
    // Slots of the host heap: the effective limit when mirrored, else the
    // console heap's own count.
    uint32_t host_descriptors = 0;
    // The reserved generic null slot, limit - 1. 0 when not mirrored.
    uint32_t null_slot = 0;
    // Issue #583: the first reserved typed-null slot (the mirror pool ends
    // here) and the number of reserved null slots at the top of the heap.
    uint32_t null_first_slot = 0;
    uint32_t null_bank_slots = 0;
    // Host slots the DescriptorMirror pools: limit - kDescriptorNullBankSlots,
    // the slots before the null bank. 0 when not mirrored.
    uint32_t pool_slots = 0;
    // Which rule asked for the mirror: the effective limit as a ceiling, the
    // armed switch, the adapter ceiling (or any combination).
    bool limit_ceiling = false;
    bool switch_mirror = false;
    bool adapter_ceiling = false;
};

// The plan for one console heap. `view_or_sampler_heap` is true for the two
// heap types a root table can name (CBV/SRV/UAV and sampler); any other type is
// never mirrored. `effective_limit` is raised to `kMinHostDescriptorPool` when
// a caller passes less, exactly as `EffectiveHostDescriptorLimit` floors it.
ConsoleDescriptorHeapPlan PlanConsoleDescriptorHeap(uint32_t console_descriptors,
                                                    bool shader_visible,
                                                    bool view_or_sampler_heap,
                                                    bool mirror_armed,
                                                    uint32_t effective_limit,
                                                    uint32_t adapter_ceiling) noexcept;

// Issue #1103: the console slot a CPU descriptor handle names inside one heap's
// guest descriptor range. The range starts at the first handle a title can
// compute for the heap (the registered title-memory base for a title-memory
// heap, mirrored or not, and the virtual base for a mirrored heap the host made
// whole) and ends `range_end` bytes later at the heap's own stride. False when
// the stride is zero, the range is empty, or the handle lies outside it. The
// mirror lookup and the non-mirrored title-memory translation both index
// through this one function, so a title-memory heap's handles are indexed from
// the base the title registered whichever path serves it.
inline bool GuestDescriptorHandleSlot(uint64_t handle, uint64_t range_begin,
                                      uint64_t range_end, uint32_t increment,
                                      uint32_t& out_console_slot) noexcept {
    if (increment == 0 || range_end <= range_begin || handle < range_begin ||
        handle >= range_end) {
        return false;
    }
    const uint64_t index = (handle - range_begin) / increment;
    if (index > 0xFFFFFFFFull) return false;
    out_console_slot = static_cast<uint32_t>(index);
    return true;
}

// Issue #1103: whether a host CPU descriptor handle lies inside one registered
// host heap's CPU slot range: `host_slots` slots of `increment` bytes starting
// at `host_begin`. The descriptor write path asks this of every handle after
// translation, and refuses and counts a handle no registered host heap holds
// instead of forwarding it to the driver.
inline bool HostDescriptorHandleInRange(uint64_t handle, uint64_t host_begin,
                                        uint32_t host_slots, uint32_t increment) noexcept {
    if (increment == 0 || host_slots == 0 || handle < host_begin) return false;
    return handle - host_begin <
           static_cast<uint64_t>(host_slots) * static_cast<uint64_t>(increment);
}

// F56: the typed null form a cleared UAV slot is written as. A driver that
// validates the type of a null view against the shader's declared type removes
// the device for a mismatch, so the type the slot held is remembered and the
// clear is written as that type rather than as one generic null.
enum class DescriptorUavKind : uint8_t {
    None = 0,     // not a UAV slot: cleared with a null CBV/SRV (or a sampler)
    Float = 1,    // typed float null UAV
    Uint = 2,     // typed uint null UAV
    RawBuffer = 3  // raw or structured buffer null UAV
};

// Issue #583: the kind of descriptor a mirrored slot holds, kept in a side table
// beside the host-slot mapping. F56 kept only the typed null a UAV clears with;
// this is the wider kind of every mirrored slot, recorded on writes and copies
// and cleared to Unknown when the slot is recycled, so a recycled slot or a
// computed index selects the null view of the right type instead of one generic
// null CBV.
enum class DescriptorSlotKind : uint8_t {
    Unknown = 0,                // no metadata: the generic null CBV fallback
    ConstantBuffer = 1,         // CBV: null-written as an empty CBV
    ShaderResource = 2,         // SRV: null-written as a null buffer SRV
    UnorderedAccessFloat = 3,   // float UAV: null-written as R32_FLOAT
    UnorderedAccessUint = 4,    // integer UAV: null-written as R32_UINT
    UnorderedAccessRaw = 5,     // raw/structured UAV: R32_TYPELESS
    Sampler = 6                 // sampler: null-written as a point sampler
};

// The F56 clear form a slot kind maps to, and back. Every non-UAV kind answers
// DescriptorUavKind::None, which clears as the untyped null view.
DescriptorUavKind DescriptorUavKindOfSlotKind(DescriptorSlotKind kind) noexcept;
DescriptorSlotKind DescriptorSlotKindOfUavKind(DescriptorUavKind kind) noexcept;

// What a slot that was recycled owed for its clear: the host slot the caller
// must write a null view at, and the kind that null view must have.
struct DescriptorSlotClear {
    uint32_t host_slot = kInvalidDescriptorSlot;
    DescriptorSlotKind kind = DescriptorSlotKind::Unknown;
};

// Issue #583: the null bank reserved at the top of a mirrored host heap, and
// the typed clamp the lifter emits for a computed heap index.
//
// One generic null slot was not enough: a driver may validate a null view
// against the type the shader declares, so an SRV or UAV access clamped to a
// null CBV could be rejected or misread. The top of the heap is therefore a
// bank of typed null slots, written once when the heap is made:
//
//   slot limit - 1   the generic null and the CBV null (null CBV, or a point
//                    sampler on a sampler heap)
//   slot limit - 2   the SRV null (null buffer SRV)
//   slot limit - 3   the typed float UAV null (R32_FLOAT)
//   slot limit - 4   the typed uint UAV null (R32_UINT)
//   slot limit - 5   the raw UAV null (R32_TYPELESS)
//
// The mirror pools the slots before the bank (limit - kDescriptorNullBankSlots),
// so no console descriptor is ever placed inside it. A sampler heap reserves the
// same five slots and writes only the generic one, so one plan serves both heap
// types.
inline constexpr uint32_t kDescriptorNullBankSlots = 5u;

// The ordinal of `kind` in the null bank, counted from the top of the heap: 0 is
// the generic/CBV/sampler slot, then SRV, float UAV, uint UAV and raw UAV. An
// unrecognised kind takes 0, the generic fallback.
uint32_t DescriptorNullSlotOrdinal(DescriptorSlotKind kind) noexcept;

// The first slot of the null bank, which is also the size of the mirror pool:
// `limit` minus the bank, or 0 for a limit too small to hold one.
uint32_t DescriptorFirstNullSlot(uint32_t limit) noexcept;

// The reserved null slot of `kind` in a heap of `limit` slots: limit - 1 -
// ordinal(kind). A limit shorter than the bank answers the heap's first slot.
uint32_t DescriptorNullSlotForKind(uint32_t limit, DescriptorSlotKind kind) noexcept;

// Issue #583, typed form: an index before the null bank is answered unchanged;
// an index inside the bank or past the heap becomes the bank slot of `kind`, so
// the read returns that kind's typed null view. Unknown answers the generic
// null slot (limit - 1) of the untyped clamp.
uint32_t ClampViewIndexToTypedNullSlot(uint32_t index, uint32_t limit,
                                       DescriptorSlotKind kind) noexcept;

// The shape of the access a computed heap index serves, as far as the program's
// metadata states it. `resource_class` is the DXIL handle class the lowering
// names (0 SRV, 1 UAV, 2 CBV, 3 sampler). `element_type` is a
// `blackwall::rdna2::ComponentType`, `dxil_kind` a `blackwall::rdna2::ResourceKind`
// and `stride` a structured buffer's byte stride; each is 0 when the program
// states none.
struct DescriptorAccessShape {
    uint8_t resource_class = 0;
    uint32_t element_type = 0;
    uint32_t dxil_kind = 0;
    uint32_t stride = 0;
    bool has_metadata = false;
};

// Issue #583: the typed null kind a computed heap index selects for an access.
// The class alone settles SRV, CBV and sampler; a UAV needs the program's
// metadata to say float, uint or raw, and a UAV whose metadata is absent answers
// Unknown, the generic null fallback.
DescriptorSlotKind DescriptorSlotKindForAccess(const DescriptorAccessShape& shape) noexcept;

// The opaque token a slot keeps for the resource it views. Zero is "nothing",
// which is what a null view records and what the mirror starts every slot with.
inline constexpr uint64_t kNoKeptDescriptorResource = 0;
// The device-free arithmetic behind the shim's per-thread CPU-only RTV/DSV
// staging descriptor heaps. One instance per thread and per heap type: `Allocate`
// is the only writer of the cursor, so a thread never contends with another
// thread for a staging slot at all. A run that asks for more slots than the ring
// holds wraps to the front and reports the wrap, which is safe because a D3D12
// command list copies the RTV/DSV descriptors it is given when it records them.
class DescriptorStagingRing {
public:
    struct Run {
        uint32_t first_slot = 0;
        uint32_t count = 0;
        // True when the run wrapped past the end of the ring.
        bool wrapped = false;
    };

    DescriptorStagingRing() = default;
    explicit DescriptorStagingRing(uint32_t capacity) { Resize(capacity); }
    DescriptorStagingRing(const DescriptorStagingRing&) = delete;
    DescriptorStagingRing& operator=(const DescriptorStagingRing&) = delete;

    // Sizes the ring and resets the cursor. A capacity of zero makes every
    // allocation an empty run.
    void Resize(uint32_t capacity);

    uint32_t capacity() const noexcept { return capacity_; }
    uint32_t cursor() const noexcept { return cursor_; }

    // The next `count` consecutive staging slots. A count larger than the ring
    // is clamped to its capacity; the run is the longest consecutive stretch
    // that fits, wrapping to the front when the tail is too short. A caller
    // therefore gets the same slots back only after a whole ring has passed.
    Run Allocate(uint32_t count);

    // How many calls were served and how many of them wrapped. A test pins both
    // to the arithmetic, and a run reports them beside the descriptor counters.
    uint64_t allocations() const noexcept { return allocations_.load(std::memory_order_relaxed); }
    uint64_t wraps() const noexcept { return wraps_.load(std::memory_order_relaxed); }

private:
    uint32_t capacity_ = 0;
    uint32_t cursor_ = 0;
    std::atomic<uint64_t> allocations_{0};
    std::atomic<uint64_t> wraps_{0};
};
// A bitset of written console slots, one atomic word per 64 slots.
//
// `Mark` is a single `fetch_or` and `IsMarked` is a single load, so neither
// takes a lock and neither can fail because another slot is being drained.
// `DrainSlots` exchanges every word to zero and returns the slots the words
// named; a write that lands during a drain either appears in that drain or in
// the next one, never in neither.
class DescriptorDirtyBitset {
public:
    DescriptorDirtyBitset() = default;
    DescriptorDirtyBitset(const DescriptorDirtyBitset&) = delete;
    DescriptorDirtyBitset& operator=(const DescriptorDirtyBitset&) = delete;

    // Sizes the bitset. Slots past the new size are dropped; a slot that was
    // marked before a grow keeps its mark.
    void Resize(uint32_t slots);

    uint32_t slots() const noexcept { return slots_; }
    uint32_t word_count() const noexcept { return word_count_; }

    void Mark(uint32_t slot) noexcept;
    bool IsMarked(uint32_t slot) const noexcept;
    void Clear(uint32_t slot) noexcept;

    // Every marked slot, oldest word first, with the words cleared.
    std::vector<uint32_t> DrainSlots();

    // How many marks were ever made, so a run can say the write path was
    // actually exercised without draining it.
    uint64_t mark_count() const noexcept { return marks_.load(std::memory_order_relaxed); }

private:
    std::unique_ptr<std::atomic<uint64_t>[]> words_;
    uint32_t slots_ = 0;
    uint32_t word_count_ = 0;
    std::atomic<uint64_t> marks_{0};
};

// What one mirrored heap did, as counters a run reports and a test pins.
struct DescriptorMirrorStats {
    // Every BeginWrite that answered with a host slot.
    uint64_t writes = 0;
    // The writes that reached the dirty bitset.
    uint64_t marks = 0;
    // Host slots taken back from a console slot to make room.
    uint64_t evictions = 0;
    // Issue #773: eviction candidates whose asked-again mark let them be
    // promoted to the shard tail instead of evicted, and evictions of a slot
    // that had already spent that second chance.
    uint64_t second_chance_promotions = 0;
    uint64_t re_evictions = 0;
    // Host slots reported through TakeClears.
    uint64_t clears = 0;
    // Begins that found no host slot and no evictable one.
    uint64_t pool_exhaustions = 0;
    // Windows made resident and refused.
    uint64_t windows_pinned = 0;
    uint64_t windows_refused = 0;
    // The highest number of host slots in use at once.
    uint64_t peak_host_slots = 0;
    // Host slots in use at the moment the snapshot was taken.
    uint64_t host_slots_in_use = 0;
    // F56: resource tokens the mirror kept (a slot began naming a resource) and
    // the ones it handed back to the caller to release (a slot was overwritten
    // or retired). A run that reports these can say the retention path ran.
    uint64_t resources_retained = 0;
    uint64_t resources_released = 0;
    // Host slots recycled only after the fence that named them had completed.
    uint64_t slots_retired = 0;
    // Evictions refused because the candidate slot was still in flight; the
    // next pass recycles it once `AdvanceFence` reaches its value.
    uint64_t delayed_recycles = 0;
    // Issue #583: side-table kind records made on writes and copies, and stale
    // kinds cleared when a host slot was recycled. One relaxed byte store each,
    // so the side table adds no lock and no shared cache line to a write.
    uint64_t kind_updates = 0;
    uint64_t kind_clears = 0;
    // Issue #647: slots an execute-time sync copied from their write twin into
    // their read view, sync calls refused because another sync was in progress,
    // and slots a resource destroy marked stale.
    uint64_t synced_slots = 0;
    uint64_t refused_double_sync = 0;
    uint64_t stale_marks = 0;
    // Issue #938: upper-half GPU handle slots `TranslateGpuHandleSlot` mapped
    // to their read slot, and upper-half handles it could not map (reported
    // untranslatable), plus the released resource tokens the COM mirror
    // execute path has drained from the released list in bounded batches.
    uint64_t gpu_handles_translated = 0;
    uint64_t gpu_handles_untranslated = 0;
    uint64_t released_drained = 0;
};

// Issue #938: the bounded drain the COM mirror execute path runs per
// submission. A batch bound keeps the execute path O(1) in the number of
// released tokens; the rest wait for the next execute call.
inline constexpr uint32_t kComMirrorReleasedDrainBudget = 64u;

// Issue #938: what a title GPU descriptor handle's host slot resolved to.
// `host_slot` is the slot a submitted list should name: the pair's read slot
// for an upper-half write twin, the slot itself otherwise. `translated` is true
// when an upper-half handle was mapped down to its read slot; `untranslatable`
// is true when an upper-half handle named a slot with no resident read pair (or
// past the pool), was left as it came and was counted in
// `gpu_handles_untranslated`. An untwinned mirror answers every handle
// unchanged with both flags false, exactly as it did before.
struct DescriptorGpuHandleTranslation {
    uint32_t host_slot = kInvalidDescriptorSlot;
    bool translated = false;
    bool untranslatable = false;
};

// Issue #647: one slot an execute-time sync copies from its write twin into its
// read view. `read_slot` is the host slot a submitted list names, `twin_slot`
// is the host slot the title wrote, `generation` is the write generation the
// read view now holds, and `life` is the pair's life epoch when the pass was
// built: a pair recycled since then has a new epoch and the copy is refused.
struct DescriptorMirrorSync {
    uint32_t console_slot = kInvalidDescriptorSlot;
    uint32_t read_slot = kInvalidDescriptorSlot;
    uint32_t twin_slot = kInvalidDescriptorSlot;
    uint64_t generation = 0;
    uint64_t life = 0;
};

// Issue #647: the copy callback `CopySyncedSlot` runs with the pair protected.
using DescriptorMirrorCopyFn = void (*)(void* context, const DescriptorMirrorSync& entry);

// Issue #647: the minimal re-sync set of one SyncBeforeExecute call. `slots` is
// empty when nothing changed since the last sync, which is the pristine path
// and emits no sync. `drained` is how many slots the dirty bitset named before
// the generation compare. `refused` is true when another sync was already in
// progress: the call did nothing and counted one refused double-sync.
struct DescriptorMirrorSyncPass {
    std::vector<DescriptorMirrorSync> slots;
    uint32_t drained = 0;
    bool refused = false;
};

// The mirror of one console descriptor heap over a bounded host slot pool.
//
// The mapping is one atomic word per console slot: 0 means the slot has no host
// slot, any other value is the host slot plus one. A console slot is given a
// host slot the first time it is written; a write of a resident slot changes
// nothing in the pool and takes no lock. Host slots are allocated and freed per
// shard, so the freeze is one shard's mutex and never the whole heap.
//
// A window is a run of console slots a root descriptor table names. A table is
// a run of host descriptors and the host has no notion of a discontiguous one,
// so `EnsureWindow` makes the run resident, pins it, and answers the host slot
// it starts at. Pinned slots are never evicted; a window that cannot be made
// resident is refused rather than silently moved.
class DescriptorMirror {
public:
    struct WriteTarget {
        // The host slot the console slot must be written at, or
        // `kInvalidDescriptorSlot` when the pool had no room.
        uint32_t host_slot = kInvalidDescriptorSlot;
        // True when the slot already held this console descriptor, so the write
        // is a rewrite of a resident slot and no pool work was done.
        bool resident = false;
        // True when the pool took another console slot's host slot to answer,
        // so the caller owes a clear for it (reported through TakeClears too).
        bool recycled = false;
        // Issue #647: the read slot of the pair, which is what a submitted list
        // names. With twin slots on it differs from `host_slot`, the write twin;
        // with them off the two are the same slot.
        uint32_t read_slot = kInvalidDescriptorSlot;
    };

    // Issue #647: `twin_slots` splits the host pool into a read half and a write
    // half, each of `host_slots / 2` slots, with the twin of read slot `i` at
    // `i + host_slots / 2`. A pool of fewer than two slots cannot form a pair
    // and stays untwinned. With twins off every slot is its own twin and every
    // method behaves as it did before.
    DescriptorMirror(uint32_t console_slots, uint32_t host_slots,
                     uint32_t shard_count = kDescriptorMirrorShardCount,
                     bool twin_slots = false);

    // The host slot `console_slot` is written at: its write twin when twins are
    // on, the slot itself otherwise. A resident slot answers with its own write
    // slot; a slot with none is given a pair, evicting the shard's least
    // recently used unpinned slot when the shard is full. Issue #773: an
    // eviction candidate asked for again while resident is promoted to the shard
    // tail once instead of evicted; a second pass with no new ask evicts it.
    // The read slot of the pair is never answered here and never changes on a
    // write.
    WriteTarget BeginWrite(uint32_t console_slot);

    // Records a completed write into `console_slot`: the generation bump on the
    // pair, the dirty bit and the write counter. A slot the caller never got a
    // host slot for is ignored, and so is one another thread evicted between
    // `BeginWrite` and this call: the mark is the record of a write into a
    // resident slot, not of an attempt.
    void CommitWrite(uint32_t console_slot);

    // Issue #647: true when the pool is split into read slots and write twins.
    bool twin_slots() const noexcept { return twin_offset_ != 0; }
    // Issue #647: true when the pair side arrays (generation, synced mark and
    // life epoch) were allocated, which only happens with twins on. With twins
    // off the constructor allocates none of them, so an unarmed mirror pays no
    // extra memory for #647.
    bool twin_arrays_allocated() const noexcept { return slot_generation_ != nullptr; }
    // The write twin of a host slot: the slot itself when twins are off, and
    // the slot itself again when it is already a twin.
    uint32_t TwinOfHostSlot(uint32_t host_slot) const noexcept;
    // Issue #938: translates a GPU descriptor handle's slot as a console title
    // computed it over the heap's host GPU start. With twins off the slot is
    // answered unchanged and no counter moves. With twins on, a slot in the
    // lower (read) half is answered unchanged, an upper-half slot whose read
    // pair is resident is mapped to that read slot and counted in
    // `gpu_handles_translated`, and any other upper-half slot (no resident
    // pair, or past the pool) is reported untranslatable, left unchanged and
    // counted in `gpu_handles_untranslated`.
    DescriptorGpuHandleTranslation TranslateGpuHandleSlot(uint32_t slot) const noexcept;
    // The write twin the console slot's writes land in, or
    // `kInvalidDescriptorSlot` when the console slot has no pair.
    uint32_t TwinSlot(uint32_t console_slot) const noexcept;
    // The write generation of a console slot: bumped on every committed write
    // and on every stale mark. 0 when the console slot has no host slot or
    // twins are off.
    uint64_t SlotGeneration(uint32_t console_slot) const noexcept;
    // The generation last copied into the read view, 0 when never synced or
    // when twins are off.
    uint64_t LastSyncedGeneration(uint32_t console_slot) const noexcept;
    // True when the console slot is resident and its writes since the last
    // sync have not been copied into its read view. False when twins are off.
    bool SlotStale(uint32_t console_slot) const noexcept;
    // Marks every resident slot that names `resource_token` stale, so the next
    // sync copies it again, and answers how many slots were marked. A token of
    // `kNoKeptDescriptorResource` marks nothing, a mirror with twins off
    // answers 0 at once (there is no read view to refresh), and a mirror that
    // keeps no resource token answers 0 without scanning the pool.
    uint32_t MarkResourceStale(uint64_t resource_token);
    // Issue #647: the one-at-a-time sync gate. TryBeginSync answers false and
    // counts one refused double-sync when a sync is already in progress; a
    // caller that got true owes EndSync. SyncBeforeExecute runs both itself.
    bool TryBeginSync();
    void EndSync();
    // Issue #647: the one sync an execute call runs. It drains the dirty bitset
    // once, keeps only the slots whose write generation differs from the
    // generation last synced (the write-watch compare), records the pass and
    // answers the minimal set to re-copy from twin to read. The generation
    // compare, the entry and the synced mark are taken under the owning shard's
    // mutex, the mutex a recycle runs under, so a pair recycled by a concurrent
    // BeginWrite cannot receive a synced mark from its previous life. With twins
    // off it does nothing and answers an empty pass without draining.
    DescriptorMirrorSyncPass SyncBeforeExecute();
    // Issue #647: performs the copy of one sync entry with its pair protected:
    // the owning shard's mutex is held from the re-check to the return of
    // `copy`, so the pair cannot be recycled or given to another console slot
    // while it is copied. Answers false without calling `copy` when the pair no
    // longer belongs to the entry's console slot, has started a new life (its
    // epoch moved), no longer holds the entry's generation, or is not the pair
    // the pass recorded as synced. A refused entry leaves the slot stale for
    // the next sync.
    bool CopySyncedSlot(const DescriptorMirrorSync& entry, DescriptorMirrorCopyFn copy,
                        void* context);
    // Issue #647: a test seam. When set, `SyncBeforeExecute` calls it for each
    // drained console slot just before it takes the owning shard's mutex to
    // re-read the pair, so a test can recycle the pair at a fixed point. The
    // shim and the runner never set it.
    void SetSyncHook(std::function<void(uint32_t)> hook) { sync_hook_ = std::move(hook); }

    // Makes `count` console slots starting at `base` resident and contiguous,
    // pinning them, and answers the host slot the run starts at. A window that
    // cannot be made resident - the pool has no free run in the window's shard,
    // or a slot of it is pinned by another window - is refused: a pinned run is
    // never moved, and a binding that wants to name it again releases it first.
    // Issue #938: on a twinned mirror the pair's write generation and synced
    // mark travel with a slot when the window is ensured or moved, so a moved
    // pair is not mistaken for an unsynced one.
    bool EnsureWindow(uint32_t base, uint32_t count, uint32_t& host_base);

    // Releases a window claimed by EnsureWindow. The slots stay resident; they
    // are only unpinned, so a later eviction may take them.
    void ReleaseWindow(uint32_t base, uint32_t count);

    // The host slot a console slot currently maps to, or `kInvalidDescriptorSlot`.
    uint32_t HostSlot(uint32_t console_slot) const noexcept;

    // The host slots recycled since the last call, in the order they were
    // recycled, each of which the caller must clear before it is written again.
    std::vector<uint32_t> TakeClears();

    // Issue #583: the same list with the kind each recycled slot held, so the
    // caller writes the typed null of that kind over it. Draining either list
    // drains both.
    std::vector<DescriptorSlotClear> TakeSlotClears();
    // F56: records what a completed write into `console_slot` names. The
    // `resource_token` is opaque to the mirror - the shim's handle for the
    // resource it keeps a reference to - and `null_kind` is the typed null the
    // slot is cleared with when the pool recycles it. A token of
    // `kNoKeptDescriptorResource` records a null view. A different nonzero token
    // overwriting the slot reports the old one through `TakeReleasedResources`,
    // so the caller releases the reference at the moment the descriptor stops
    // naming it. Issue #583: the UAV forms update the slot-kind side table when
    // the recorded kind differs (one write records one kind update even when a
    // NoteSlotKind call already recorded the same kind), and a `None` clears a
    // stale UAV kind without disturbing a CBV, SRV or sampler kind a
    // NoteSlotKind call recorded.
    void NoteBinding(uint32_t console_slot, uint64_t resource_token,
                     DescriptorUavKind null_kind);

    // Issue #583: records the kind of descriptor `console_slot` now holds. A
    // console slot with no host slot is ignored: the side table lives with the
    // host slot and is cleared when the host slot is recycled.
    void NoteSlotKind(uint32_t console_slot, DescriptorSlotKind kind);

    // The kind the console slot (or a host slot) holds; Unknown when the slot
    // has no host slot or its kind was cleared with the slot.
    DescriptorSlotKind SlotKind(uint32_t console_slot) const noexcept;
    DescriptorSlotKind SlotKindForHostSlot(uint32_t host_slot) const noexcept;

    // Issue #583: a descriptor copied from one console slot to another carries
    // its kind with it. A source with no resident slot records Unknown at the
    // destination, so a stale kind is cleared by the copy.
    void NoteSlotKindCopied(uint32_t source_console_slot, uint32_t dest_console_slot);

    // The resource token `console_slot` currently views, or
    // `kNoKeptDescriptorResource`.
    uint64_t ResourceToken(uint32_t console_slot) const noexcept;

    // The typed null form the console slot (or its host slot) is cleared with.
    DescriptorUavKind NullKind(uint32_t console_slot) const noexcept;
    DescriptorUavKind NullKindForHostSlot(uint32_t host_slot) const noexcept;

    // The tokens whose kept reference the caller may release now, because the
    // slots naming them have been overwritten or retired. Each token is reported
    // once; the caller still holds the reference until it sees the token here.
    std::vector<uint64_t> TakeReleasedResources();

    // Issue #938: drains at most `budget` tokens from the released-resource
    // list, oldest first, for the COM mirror execute path. A budget of zero
    // drains nothing. Each drained token leaves the list and is counted in
    // `released_drained`; tokens past the budget wait for the next call.
    std::vector<uint64_t> DrainReleasedResources(uint32_t budget);

    // Every token still kept. A heap dropping its mirror uses this to release
    // the whole set rather than leaking the last reference of each resource.
    std::vector<uint64_t> TakeAllResourceTokens();

    // F56 / Issue #1017: the fence that names every host slot currently
    // resident. The shim calls this before it submits the lists that name the
    // heap. `queue_id` names the reporting queue and defaults to 0 for a single
    // queue caller; each queue's fence values are tracked independently so one
    // queue's completion value cannot retire another queue's in-flight slots.
    void MarkAllInFlight(uint64_t fence_value, uint64_t queue_id = 0);
    void MarkSlotInFlight(uint32_t console_slot, uint64_t fence_value,
                          uint64_t queue_id = 0);

    // F56 / Issue #1017: the reporting queue's completion point. Every pending
    // fence of `queue_id` at or below `completed_value` completes; a slot is
    // recyclable once every pending fence up to the token that named it has
    // completed. A value behind the last one for that queue is ignored, so two
    // queues that report out of order cannot move the mirror backwards.
    void AdvanceFence(uint64_t completed_value, uint64_t queue_id = 0);
    uint64_t completed_fence() const noexcept {
        return completed_fence_.load(std::memory_order_acquire);
    }
    // Host slots whose in-flight fence has not completed yet.
    uint32_t pending_retirements() const noexcept;

    const DescriptorDirtyBitset& dirty() const noexcept { return dirty_; }
    DescriptorMirrorStats Stats() const;
    uint32_t console_slots() const noexcept { return console_slots_; }
    uint32_t host_slots() const noexcept { return host_slots_; }
    uint32_t shard_count() const noexcept { return shard_count_; }
    // True when the console heap is larger than the host pool, which is the
    // case the pool exists for.
    bool pooled() const noexcept { return console_slots_ > host_slots_; }

private:
    // One shard: a contiguous run of host slots and everything that decides
    // which of them is free.
    struct Shard {
        uint32_t first = 0;   // first host slot of the shard
        uint32_t count = 0;   // host slots in the shard
        mutable std::mutex mutex;
        std::unique_ptr<std::atomic<uint64_t>[]> used;  // one bit per host slot
        uint32_t used_words = 0;
        uint32_t free_slots = 0;
        uint32_t cursor = 0;  // round-robin start of the next scan
    };

    Shard& ShardForConsole(uint32_t console_slot) noexcept;
    const Shard& ShardForConsole(uint32_t console_slot) const noexcept;

    bool IsUsed(const Shard& shard, uint32_t index) const noexcept;
    void SetUsed(Shard& shard, uint32_t index, bool used) noexcept;
    // The shard that owns `host_slot`, or null when the slot is outside the
    // pool. A stray host slot is released through the shard that owns it, not
    // the shard its console slot hashes to.
    Shard* ShardForHostSlot(uint32_t host_slot) noexcept;

    // Takes a host slot in `shard` for `console_slot`, evicting an unpinned slot
    // when the shard is full. The shard's mutex must be held. `evicted` is set
    // true only when an existing slot was recycled to answer this allocation.
    uint32_t AllocateLocked(Shard& shard, uint32_t console_slot, bool* evicted = nullptr);

    // Gives `host_slot` back to its shard, unpublishing it from the console slot
    // that held it. The shard's mutex must be held. `clear` says the slot must
    // be reported to the caller to be cleared.
    void ReleaseLocked(Shard& shard, uint32_t host_slot, bool clear);
    uint32_t NextShardCursor(const Shard& shard) const noexcept;
    void NoteSlotTaken(const Shard& shard, uint32_t host_slot);

    // Records the resource a slot was naming for the caller to release. Called
    // with the shard's mutex held; the list itself has its own lock.
    void NoteResourceReleased(uint32_t host_slot);

    bool IsSlotSafeToRecycle(uint32_t host_slot) const noexcept;
    // Issue #1063: true while a pending fence named `host_slot`. Called with
    // fence_mutex_ held.
    bool SlotBlockedByPendingLocked(uint32_t host_slot) const noexcept;

    // Issue #773: the per-host-slot second-chance state. Bit 0 is the asked-again
    // mark, set when a resident console slot is written again; bit 1 records
    // that the slot already spent that mark on a promotion, so the next pass
    // evicts it without needing another bit. A recycle clears both.
    static constexpr uint8_t kSecondChanceAskedAgain = 0x01u;
    static constexpr uint8_t kSecondChancePromoted = 0x02u;
    void NoteSlotAskedAgain(uint32_t host_slot) noexcept;
    uint32_t EvictSlotLocked(Shard& shard, uint32_t index, uint32_t console_slot);

    // Issue #647: the slots the pool may hand out as pairs, which is the twin
    // offset when twins are on and the whole pool when they are off.
    uint32_t pair_slots() const noexcept {
        return twin_offset_ == 0 ? host_slots_ : twin_offset_;
    }
    // The read slot a console slot maps to, or `kInvalidDescriptorSlot`.
    uint32_t ReadSlotOf(uint32_t console_slot) const noexcept;

    uint32_t console_slots_ = 0;
    uint32_t host_slots_ = 0;
    uint32_t shard_count_ = 1;
    // Issue #647: the twin offset (and pair count), 0 when twins are off.
    uint32_t twin_offset_ = 0;

    // console slot -> host slot + 1, or 0 for none.
    std::unique_ptr<std::atomic<uint32_t>[]> mapping_;
    // host slot -> console slot + 1, or 0 for none.
    std::unique_ptr<std::atomic<uint32_t>[]> owner_;
    // host slot -> how many windows have it pinned.
    std::unique_ptr<std::atomic<uint32_t>[]> pins_;
    // F56: host slot -> the opaque token of the resource it views (0 for a null
    // view), the typed null form that clears it, and the last submission that
    // named it. The fence array is what delays a recycle until the GPU has
    // finished with the descriptor the slot held.
    std::unique_ptr<std::atomic<uint64_t>[]> slot_resource_;
    // Issue #583: host slot -> the kind of descriptor it holds (Unknown when
    // cleared). The F56 UAV clear form is derived from this one record.
    std::unique_ptr<std::atomic<uint8_t>[]> slot_kind_;
    std::unique_ptr<std::atomic<uint64_t>[]> slot_fence_;
    // Issue #773: host slot -> the one-byte second-chance state (asked-again and
    // promoted bits). One byte per host slot, cleared when the slot is taken.
    std::unique_ptr<std::atomic<uint8_t>[]> slot_second_chance_;
    // Issue #647: read slot -> the generation its writes have brought it to,
    // the generation last copied into the read view, and the pair's life epoch
    // bumped on every recycle. A slot is re-synced when the two generations
    // differ. The three arrays are allocated only when twins are on (sized to
    // the pair count); with twins off they stay null.
    std::unique_ptr<std::atomic<uint64_t>[]> slot_generation_;
    std::unique_ptr<std::atomic<uint64_t>[]> slot_synced_;
    std::unique_ptr<std::atomic<uint64_t>[]> slot_epoch_;

    // The shards are held by pointer because a mutex is neither copyable nor
    // movable, and a vector of them is not reallocatable.
    std::vector<std::unique_ptr<Shard>> shards_;

    DescriptorDirtyBitset dirty_;

    mutable std::mutex clear_mutex_;
    std::vector<DescriptorSlotClear> clears_;

    mutable std::mutex released_mutex_;
    std::deque<uint64_t> released_resources_;

    // Issue #1017: pending per-queue fences are held in a table keyed by a
    // monotonic token. Issue #1063: each entry records the host slots it named
    // (a MarkAllInFlight batch covers every slot resident at its allocation
    // sequence, a MarkSlotInFlight names one host slot), so a slow queue only
    // blocks the slots it actually named instead of every newer token.
    struct PendingFence {
        uint64_t queue_id = 0;
        uint64_t fence_value = 0;
        bool covers_all_used = false;
        uint64_t alloc_seq_limit = 0;
        uint32_t host_slot = kInvalidDescriptorSlot;
    };
    mutable std::mutex fence_mutex_;
    std::map<uint64_t, PendingFence> pending_fences_;
    std::map<uint64_t, uint64_t> queue_completed_;
    uint64_t next_fence_token_ = 0;
    // Issue #1063: every host slot allocation takes a monotonic sequence, and
    // a MarkAllInFlight entry covers the slots whose sequence is at or below
    // the value captured when the mark was issued. A slot allocated after the
    // mark carries a newer sequence and is not blocked by that older pending
    // mark.
    std::unique_ptr<std::atomic<uint64_t>[]> slot_alloc_seq_;
    std::atomic<uint64_t> next_alloc_seq_{0};

    std::atomic<uint64_t> completed_fence_{0};
    std::atomic<uint64_t> resources_retained_{0};
    std::atomic<uint64_t> resources_released_{0};
    std::atomic<uint64_t> slots_retired_{0};
    std::atomic<uint64_t> delayed_recycles_{0};
    std::atomic<uint64_t> kind_updates_{0};
    std::atomic<uint64_t> kind_clears_{0};

    // Issue #647: the one-at-a-time sync gate and its counters, plus the number
    // of resident slots that hold a resource token, so a resource destroy with
    // nothing to mark does not scan the pool.
    std::mutex sync_mutex_;
    std::atomic<uint64_t> synced_slots_{0};
    std::atomic<uint64_t> refused_double_sync_{0};
    std::atomic<uint64_t> stale_marks_{0};
    std::atomic<uint32_t> token_slots_{0};
    std::function<void(uint32_t)> sync_hook_;

    // Issue #938: the GPU handle translation counters and the bounded released
    // resource drain counter. The translation counters are mutable because a
    // translation is a read of the pool that records what it answered.
    mutable std::atomic<uint64_t> gpu_handles_translated_{0};
    mutable std::atomic<uint64_t> gpu_handles_untranslated_{0};
    std::atomic<uint64_t> released_drained_{0};

    std::atomic<uint64_t> writes_{0};
    std::atomic<uint64_t> marks_{0};
    std::atomic<uint64_t> evictions_{0};
    std::atomic<uint64_t> second_chance_promotions_{0};
    std::atomic<uint64_t> re_evictions_{0};
    std::atomic<uint64_t> clears_reported_{0};
    std::atomic<uint64_t> exhaustions_{0};
    std::atomic<uint64_t> windows_pinned_{0};
    std::atomic<uint64_t> windows_refused_{0};
    std::atomic<uint64_t> in_use_{0};
    std::atomic<uint64_t> peak_in_use_{0};
};


}  // namespace blackwall::gpu
