// F9 - the descriptor heap mirror: a console heap larger than the host's view
// limit is served by a bounded host slot pool, the write path takes no lock for
// a resident slot, and the dirty bitset does not block it either. No device is
// needed: the mirror is the decision layer, so it is proven on its own.
#include "sx_check.h"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <thread>
#include <vector>

#include "blackwall/gpu/descriptor_mirror.h"

using namespace blackwall::gpu;

namespace {

// The switch reads only "1", and an unset value leaves the mirror off.
void TheSwitchIsOffByDefault() {
    SX_REQUIRE(!DescriptorMirrorSwitchIsOn(nullptr));
    SX_REQUIRE(!DescriptorMirrorSwitchIsOn(""));
    SX_REQUIRE(!DescriptorMirrorSwitchIsOn("0"));
    SX_REQUIRE(!DescriptorMirrorSwitchIsOn("true"));
    SX_REQUIRE(DescriptorMirrorSwitchIsOn("1"));
    SX_REQUIRE(!kDescriptorMirrorEnabledByDefault);
}

void TheLimitIsParsedOrTheDefaultStays() {
    SX_REQUIRE(HostDescriptorLimitFromValue(nullptr) == kDefaultHostDescriptorLimit);
    SX_REQUIRE(HostDescriptorLimitFromValue("") == kDefaultHostDescriptorLimit);
    SX_REQUIRE(HostDescriptorLimitFromValue("0") == kDefaultHostDescriptorLimit);
    SX_REQUIRE(HostDescriptorLimitFromValue("12x") == kDefaultHostDescriptorLimit);
    SX_REQUIRE(HostDescriptorLimitFromValue("-5") == kDefaultHostDescriptorLimit);
    SX_REQUIRE(HostDescriptorLimitFromValue("1") == 1u);
    SX_REQUIRE(HostDescriptorLimitFromValue("65536") == 65536u);
    SX_REQUIRE(HostDescriptorLimitFromValue("99999999999") == kDefaultHostDescriptorLimit);
}

void TheDirtyBitsetIsMarkedAndDrained() {
    DescriptorDirtyBitset bits;
    bits.Resize(200);
    SX_REQUIRE(bits.slots() == 200u);
    SX_REQUIRE(bits.word_count() == 4u);
    SX_REQUIRE(bits.mark_count() == 0u);

    bits.Mark(0);
    bits.Mark(63);
    bits.Mark(64);
    bits.Mark(199);
    bits.Mark(200);  // past the end: ignored, not a wrap into slot 8
    SX_REQUIRE(bits.mark_count() == 4u);
    SX_REQUIRE(bits.IsMarked(0));
    SX_REQUIRE(bits.IsMarked(63));
    SX_REQUIRE(bits.IsMarked(64));
    SX_REQUIRE(bits.IsMarked(199));
    SX_REQUIRE(!bits.IsMarked(1));
    SX_REQUIRE(!bits.IsMarked(8));

    const std::vector<uint32_t> drained = bits.DrainSlots();
    SX_REQUIRE(drained.size() == 4u);
    SX_REQUIRE(drained[0] == 0u);
    SX_REQUIRE(drained[1] == 63u);
    SX_REQUIRE(drained[2] == 64u);
    SX_REQUIRE(drained[3] == 199u);
    SX_REQUIRE(bits.DrainSlots().empty());

    bits.Mark(7);
    bits.Clear(7);
    SX_REQUIRE(bits.DrainSlots().empty());
}

void TheBitsetTakesConcurrentMarks() {
    DescriptorDirtyBitset bits;
    bits.Resize(64u * 64u);
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&bits, t]() {
            for (uint32_t slot = static_cast<uint32_t>(t); slot < 4096u; slot += 8u) {
                bits.Mark(slot);
            }
        });
    }
    for (std::thread& thread : threads) thread.join();
    SX_REQUIRE(bits.mark_count() == 4096u);
    SX_REQUIRE(bits.DrainSlots().size() == 4096u);
}

// The first write of a slot takes a host slot; a second write of it takes none.
void ResidentWritesDoNotTouchThePool() {
    DescriptorMirror mirror(4096, 256, 4);
    SX_REQUIRE(mirror.console_slots() == 4096u);
    SX_REQUIRE(mirror.host_slots() == 256u);
    SX_REQUIRE(mirror.pooled());
    SX_REQUIRE(mirror.HostSlot(42) == kInvalidDescriptorSlot);

    const DescriptorMirror::WriteTarget first = mirror.BeginWrite(42);
    SX_REQUIRE(first.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(!first.resident);
    mirror.CommitWrite(42);
    SX_REQUIRE(mirror.dirty().IsMarked(42));

    const DescriptorMirror::WriteTarget again = mirror.BeginWrite(42);
    SX_REQUIRE(again.host_slot == first.host_slot);
    SX_REQUIRE(again.resident);
    mirror.CommitWrite(42);

    const DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.writes == 2u);
    SX_REQUIRE(stats.marks == 2u);
    SX_REQUIRE(stats.host_slots_in_use == 1u);
    SX_REQUIRE(stats.evictions == 0u);
    SX_REQUIRE(mirror.TakeClears().empty());
    SX_REQUIRE(mirror.HostSlot(42) == first.host_slot);
}

// Filling a shard past its capacity recycles its least recently used unpinned
// slot and reports it for clearing.
void AFilledShardRecyclesAndClears() {
    DescriptorMirror mirror(1024, 4, 1);
    SX_REQUIRE(mirror.shard_count() == 1u);
    uint32_t first_host = kInvalidDescriptorSlot;
    for (uint32_t slot = 0; slot < 4; ++slot) {
        const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        if (slot == 0) first_host = target.host_slot;
        mirror.CommitWrite(slot);
    }
    SX_REQUIRE(mirror.Stats().host_slots_in_use == 4u);

    // The fifth slot of a pool of four has to take a slot back.
    const DescriptorMirror::WriteTarget fifth = mirror.BeginWrite(4);
    SX_REQUIRE(fifth.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(fifth.recycled);
    mirror.CommitWrite(4);

    const DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.evictions == 1u);
    SX_REQUIRE(stats.host_slots_in_use == 4u);
    SX_REQUIRE(stats.peak_host_slots == 4u);
    SX_REQUIRE(stats.pool_exhaustions == 0u);

    const std::vector<uint32_t> clears = mirror.TakeClears();
    SX_REQUIRE(clears.size() == 1u);
    SX_REQUIRE(clears[0] == first_host);  // the least recently used slot
    SX_REQUIRE(mirror.TakeClears().empty());
    SX_REQUIRE(mirror.Stats().clears == 1u);
    SX_REQUIRE(mirror.HostSlot(0) == kInvalidDescriptorSlot);  // its mapping is gone
}

// A root table names a run of slots, so the run has to be resident and hold its
// host slots while the binding that names it is alive.
void AWindowIsContiguousAndPinned() {
    DescriptorMirror mirror(1024, 64, 1);
    uint32_t host_base = kInvalidDescriptorSlot;
    SX_REQUIRE(mirror.EnsureWindow(100, 8, host_base));
    SX_REQUIRE(host_base != kInvalidDescriptorSlot);

    // The window is one run: every slot of it maps to base + its own offset.
    for (uint32_t offset = 0; offset < 8; ++offset) {
        SX_REQUIRE(mirror.HostSlot(100 + offset) == host_base + offset);
    }
    // Asking for the same window again is refused while it is pinned: a pinned
    // run is never placed a second time.
    uint32_t again = kInvalidDescriptorSlot;
    SX_REQUIRE(!mirror.EnsureWindow(100, 8, again));

    // Fill the rest of the pool. The pinned window must survive every eviction.
    for (uint32_t slot = 0; slot < 1024; ++slot) {
        mirror.BeginWrite(slot);
        mirror.CommitWrite(slot);
    }
    for (uint32_t offset = 0; offset < 8; ++offset) {
        SX_REQUIRE(mirror.HostSlot(100 + offset) == host_base + offset);
    }
    SX_REQUIRE(mirror.Stats().host_slots_in_use <= 64u);

    // A window that would have to take a pinned slot is refused, not moved: 8
    // slots are pinned and a 60-slot window cannot be placed beside them.
    uint32_t refused = kInvalidDescriptorSlot;
    SX_REQUIRE(!mirror.EnsureWindow(200, 60, refused));
    SX_REQUIRE(refused == kInvalidDescriptorSlot);
    // One that fits beside the pinned window is placed.
    uint32_t placed = kInvalidDescriptorSlot;
    SX_REQUIRE(mirror.EnsureWindow(200, 50, placed));
    for (uint32_t offset = 0; offset < 8; ++offset) {
        SX_REQUIRE(mirror.HostSlot(100 + offset) == host_base + offset);
    }
    // The same window again is refused: it is pinned, and a pinned run is never
    // placed twice.
    SX_REQUIRE(!mirror.EnsureWindow(200, 50, refused));
    mirror.ReleaseWindow(200, 50);
    mirror.ReleaseWindow(100, 8);
    const DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.windows_pinned == 2u);
    SX_REQUIRE(stats.windows_refused == 3u);
    SX_REQUIRE(stats.host_slots_in_use <= 64u);
}

// A window larger than the pool is refused rather than placed in pieces.
void AnOversizedWindowIsRefused() {
    DescriptorMirror mirror(4096, 32, 1);
    uint32_t host_base = kInvalidDescriptorSlot;
    SX_REQUIRE(!mirror.EnsureWindow(0, 33, host_base));
    SX_REQUIRE(host_base == kInvalidDescriptorSlot);
    SX_REQUIRE(mirror.Stats().windows_refused == 1u);
    SX_REQUIRE(mirror.EnsureWindow(0, 32, host_base));
}

// The acceptance stress: more than one million console slots, mapped onto a
// bounded host pool, written from several threads at once.
void MoreThanAMillionSlotsUnderConcurrentWrites() {
    constexpr uint32_t kConsoleSlots = 1048576u + 1u;  // just past 1,000,000
    constexpr uint32_t kHostPool = 4096u;
    constexpr uint32_t kThreads = 8u;
    DescriptorMirror mirror(kConsoleSlots, kHostPool);
    SX_REQUIRE(mirror.console_slots() > 1000000u);
    SX_REQUIRE(mirror.pooled());

    std::atomic<uint64_t> writes{0};
    std::vector<std::thread> threads;
    for (uint32_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&mirror, &writes, t]() {
            for (uint32_t slot = t; slot < kConsoleSlots; slot += kThreads) {
                const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
                if (target.host_slot == kInvalidDescriptorSlot) continue;
                mirror.CommitWrite(slot);
                writes.fetch_add(1, std::memory_order_relaxed);
                // A sampled check: every host slot handed out is inside the
                // pool, whatever the pool has had to recycle.
                if ((slot & 0xFFFFu) == 0u) {
                    SX_REQUIRE(target.host_slot < kHostPool);
                }
            }
        });
    }
    for (std::thread& thread : threads) thread.join();

    SX_REQUIRE(writes.load() == mirror.console_slots());
    const DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.writes == mirror.console_slots());
    SX_REQUIRE(stats.host_slots_in_use <= kHostPool);
    SX_REQUIRE(stats.peak_host_slots <= kHostPool);
    SX_REQUIRE(stats.evictions > 0u);
    SX_REQUIRE(stats.clears == 0u);  // nothing has been drained yet
    SX_REQUIRE(stats.pool_exhaustions == 0u);  // a pool that evicts never runs out
    // Every committed write into a slot the pool still held is marked. A slot
    // another thread evicted between its begin and its commit is not resident
    // when the commit lands, so it is not marked: the count is at most one per
    // write and is the record of the writes the mirror still held.
    SX_REQUIRE(mirror.dirty().mark_count() <= mirror.console_slots());
    SX_REQUIRE(mirror.dirty().mark_count() > mirror.console_slots() / 2u);
    SX_REQUIRE(!mirror.TakeClears().empty());
    SX_REQUIRE(mirror.Stats().clears > 0u);

    // Every host slot the mirror still reports is inside the pool.
    for (uint32_t slot = 0; slot < mirror.console_slots(); slot += 4099u) {
        const uint32_t host = mirror.HostSlot(slot);
        SX_REQUIRE(host == kInvalidDescriptorSlot || host < kHostPool);
    }
}

// F56: a slot keeps the token of the resource it names until the slot stops
// naming it, and the caller is told exactly once which tokens it may release.
void RetainedResourcesFollowTheSlot() {
    DescriptorMirror mirror(16, 4, 1);
    const uint64_t kFirst = 0x1111ull;
    const uint64_t kSecond = 0x2222ull;

    const DescriptorMirror::WriteTarget first = mirror.BeginWrite(3);
    SX_REQUIRE(first.host_slot != kInvalidDescriptorSlot);
    mirror.NoteBinding(3, kFirst, DescriptorUavKind::Float);
    mirror.CommitWrite(3);
    SX_REQUIRE(mirror.ResourceToken(3) == kFirst);
    SX_REQUIRE(mirror.NullKind(3) == DescriptorUavKind::Float);
    SX_REQUIRE(mirror.Stats().resources_retained == 1u);

    // The same resource again retains nothing new and releases nothing.
    mirror.NoteBinding(3, kFirst, DescriptorUavKind::Float);
    SX_REQUIRE(mirror.Stats().resources_retained == 1u);
    SX_REQUIRE(mirror.TakeReleasedResources().empty());

    // Overwriting the slot with another resource hands the first token back.
    mirror.NoteBinding(3, kSecond, DescriptorUavKind::Uint);
    SX_REQUIRE(mirror.ResourceToken(3) == kSecond);
    SX_REQUIRE(mirror.NullKind(3) == DescriptorUavKind::Uint);
    SX_REQUIRE(mirror.Stats().resources_retained == 2u);
    SX_REQUIRE(mirror.Stats().resources_released == 1u);
    const std::vector<uint64_t> released = mirror.TakeReleasedResources();
    SX_REQUIRE(released.size() == 1u);
    SX_REQUIRE(released[0] == kFirst);

    // Filling the pool of four and writing once more recycles the least
    // recently used slot, and the token it still named is reported for
    // release at the moment the descriptor stops naming it.
    const uint32_t first_host = mirror.HostSlot(3);
    SX_REQUIRE(first_host != kInvalidDescriptorSlot);
    for (uint32_t slot = 7; slot <= 15; slot += 4) {
        const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        mirror.NoteBinding(slot, 0x9000ull + slot, DescriptorUavKind::None);
        mirror.CommitWrite(slot);
    }
    const DescriptorMirror::WriteTarget fifth = mirror.BeginWrite(1);
    SX_REQUIRE(fifth.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(fifth.host_slot == first_host);  // the pool's oldest slot
    mirror.NoteBinding(1, 0x9001ull, DescriptorUavKind::None);
    mirror.CommitWrite(1);
    const std::vector<uint64_t> evicted = mirror.TakeReleasedResources();
    SX_REQUIRE(evicted.size() == 1u);
    SX_REQUIRE(evicted[0] == kSecond);
    SX_REQUIRE(mirror.ResourceToken(3) == kNoKeptDescriptorResource);
    SX_REQUIRE(mirror.NullKind(3) == DescriptorUavKind::None);
}

// F56: the typed null form a slot is cleared with is the kind the slot held,
// and a recycled slot starts from the untyped form again.
void TypedNullKindsAreKeptAndCleared() {
    DescriptorMirror mirror(16, 4, 1);
    const DescriptorUavKind kinds[4] = {
        DescriptorUavKind::Float, DescriptorUavKind::Uint,
        DescriptorUavKind::RawBuffer, DescriptorUavKind::None};
    for (uint32_t i = 0; i < 4; ++i) {
        const DescriptorMirror::WriteTarget target = mirror.BeginWrite(i);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        mirror.NoteBinding(i, 0x100ull + i, kinds[i]);
        mirror.CommitWrite(i);
        SX_REQUIRE(mirror.NullKind(i) == kinds[i]);
        SX_REQUIRE(mirror.NullKindForHostSlot(target.host_slot) == kinds[i]);
    }

    const DescriptorMirror::WriteTarget fifth = mirror.BeginWrite(8);
    SX_REQUIRE(fifth.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(fifth.recycled);  // the pool of four was full
    mirror.CommitWrite(8);
    // The recycled host slot is cleared back to the untyped form until a new
    // view names a kind again.
    SX_REQUIRE(mirror.NullKindForHostSlot(fifth.host_slot) == DescriptorUavKind::None);
    SX_REQUIRE(!mirror.TakeReleasedResources().empty());
}

// Issue #583: the per-slot kind side table records every kind on a write,
// follows a copy, clears a stale kind with the slot, and reports the kind the
// recycled slot owed for its typed null clear.
void SlotKindSideTableRecordsWritesCopiesAndRecycle() {
    const DescriptorSlotKind kinds[6] = {
        DescriptorSlotKind::ConstantBuffer, DescriptorSlotKind::ShaderResource,
        DescriptorSlotKind::UnorderedAccessFloat, DescriptorSlotKind::UnorderedAccessUint,
        DescriptorSlotKind::UnorderedAccessRaw, DescriptorSlotKind::Sampler};
    DescriptorMirror mirror(16, 12, 1);

    // Nothing written yet: every slot reads Unknown, in range and out of it.
    SX_REQUIRE(mirror.SlotKind(0) == DescriptorSlotKind::Unknown);
    SX_REQUIRE(mirror.SlotKind(15) == DescriptorSlotKind::Unknown);
    SX_REQUIRE(mirror.SlotKind(16) == DescriptorSlotKind::Unknown);
    SX_REQUIRE(mirror.SlotKindForHostSlot(99) == DescriptorSlotKind::Unknown);
    mirror.NoteSlotKind(3, DescriptorSlotKind::ShaderResource);  // no host slot yet
    SX_REQUIRE(mirror.SlotKind(3) == DescriptorSlotKind::Unknown);
    SX_REQUIRE(mirror.Stats().kind_updates == 0u);

    // Every kind is recorded on its host slot and read back.
    for (uint32_t i = 0; i < 6u; ++i) {
        const DescriptorMirror::WriteTarget target = mirror.BeginWrite(i);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        mirror.NoteSlotKind(i, kinds[i]);
        mirror.CommitWrite(i);
        SX_REQUIRE(mirror.SlotKind(i) == kinds[i]);
        SX_REQUIRE(mirror.SlotKindForHostSlot(target.host_slot) == kinds[i]);
        SX_REQUIRE(mirror.NullKind(i) == DescriptorUavKindOfSlotKind(kinds[i]));
        SX_REQUIRE(mirror.NullKindForHostSlot(target.host_slot) ==
                   DescriptorUavKindOfSlotKind(kinds[i]));
    }
    SX_REQUIRE(mirror.Stats().kind_updates == 6u);

    // A wider kind survives an F56 NoteBinding with None, while a UAV kind is
    // still replaced by the null form the binding names.
    mirror.NoteBinding(1, 0x1111ull, DescriptorUavKind::None);
    SX_REQUIRE(mirror.SlotKind(1) == DescriptorSlotKind::ShaderResource);
    mirror.NoteBinding(3, 0x2222ull, DescriptorUavKind::Float);
    SX_REQUIRE(mirror.SlotKind(3) == DescriptorSlotKind::UnorderedAccessFloat);
    mirror.NoteBinding(3, 0x2222ull, DescriptorUavKind::None);
    SX_REQUIRE(mirror.SlotKind(3) == DescriptorSlotKind::Unknown);
    SX_REQUIRE(mirror.NullKind(3) == DescriptorUavKind::None);

    // A kind change on a resident slot overwrites the record: no stale type.
    mirror.NoteSlotKind(0, DescriptorSlotKind::Sampler);
    SX_REQUIRE(mirror.SlotKind(0) == DescriptorSlotKind::Sampler);
    mirror.NoteSlotKind(0, DescriptorSlotKind::ConstantBuffer);
    SX_REQUIRE(mirror.SlotKind(0) == DescriptorSlotKind::ConstantBuffer);

    // A copy carries the source slot's kind to the destination; a source with no
    // resident slot clears the destination's stale kind instead of keeping it.
    const DescriptorMirror::WriteTarget dst = mirror.BeginWrite(10);
    SX_REQUIRE(dst.host_slot != kInvalidDescriptorSlot);
    mirror.NoteSlotKind(10, DescriptorSlotKind::UnorderedAccessUint);
    mirror.NoteSlotKindCopied(1, 10);  // slot 1 is ShaderResource
    SX_REQUIRE(mirror.SlotKind(10) == DescriptorSlotKind::ShaderResource);
    mirror.NoteSlotKindCopied(14, 10);  // slot 14 has no host slot
    SX_REQUIRE(mirror.SlotKind(10) == DescriptorSlotKind::Unknown);

    // Filling the pool and writing one more recycles a slot: every resident
    // slot is made a typed float UAV first, so the clear the recycle reports is
    // known, and the side table entry is cleared with the slot.
    for (uint32_t slot = 0; slot < 12u; ++slot) {
        const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        mirror.NoteSlotKind(slot, DescriptorSlotKind::UnorderedAccessFloat);
        mirror.CommitWrite(slot);
    }
    SX_REQUIRE(mirror.TakeSlotClears().empty());
    const DescriptorMirror::WriteTarget ninth = mirror.BeginWrite(12);
    SX_REQUIRE(ninth.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(ninth.recycled);
    const std::vector<DescriptorSlotClear> clears = mirror.TakeSlotClears();
    SX_REQUIRE(!clears.empty());
    bool saw_typed_clear = false;
    for (const DescriptorSlotClear& clear : clears) {
        if (clear.host_slot == ninth.host_slot) {
            SX_REQUIRE(clear.kind == DescriptorSlotKind::UnorderedAccessFloat);
            saw_typed_clear = true;
        }
    }
    SX_REQUIRE(saw_typed_clear);
    SX_REQUIRE(mirror.SlotKindForHostSlot(ninth.host_slot) == DescriptorSlotKind::Unknown);
    SX_REQUIRE(mirror.NullKindForHostSlot(ninth.host_slot) == DescriptorUavKind::None);
    SX_REQUIRE(mirror.Stats().kind_clears >= 1u);
    mirror.CommitWrite(12);
    // A second write records a new kind on the recycled slot.
    mirror.NoteSlotKind(12, DescriptorSlotKind::ShaderResource);
    SX_REQUIRE(mirror.SlotKind(12) == DescriptorSlotKind::ShaderResource);
}

// F56: a host slot the GPU is still naming is not recycled until the fence
// that named it has completed, and a completion behind the last one never
// moves the mirror's point backwards.
void ASlotInFlightIsRecycledOnlyAfterTheFencePasses() {
    DescriptorMirror mirror(16, 2, 1);
    for (uint32_t slot = 0; slot < 2; ++slot) {
        const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        mirror.NoteBinding(slot, 0x50ull + slot, DescriptorUavKind::Uint);
        mirror.CommitWrite(slot);
    }
    SX_REQUIRE(mirror.pending_retirements() == 0u);

    // The submission names every resident slot; until its fence completes,
    // neither slot may be recycled and the pool answers exhausted.
    mirror.MarkAllInFlight(5);
    SX_REQUIRE(mirror.pending_retirements() == 2u);
    const DescriptorMirror::WriteTarget blocked = mirror.BeginWrite(4);
    SX_REQUIRE(blocked.host_slot == kInvalidDescriptorSlot);
    const DescriptorMirrorStats blocked_stats = mirror.Stats();
    SX_REQUIRE(blocked_stats.delayed_recycles == 2u);
    SX_REQUIRE(blocked_stats.evictions == 0u);

    // One slot alone can be named, to a value ahead of the batch's own.
    mirror.MarkSlotInFlight(1, 7);
    mirror.AdvanceFence(5);
    SX_REQUIRE(mirror.completed_fence() == 5u);
    // Slot 0's fence completed, slot 1's (7) is still ahead of the point.
    SX_REQUIRE(mirror.pending_retirements() == 1u);
    const DescriptorMirror::WriteTarget partial = mirror.BeginWrite(4);
    SX_REQUIRE(partial.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(partial.recycled);
    mirror.NoteBinding(4, 0x60ull, DescriptorUavKind::Float);
    mirror.CommitWrite(4);
    const DescriptorMirrorStats retired_stats = mirror.Stats();
    SX_REQUIRE(retired_stats.evictions == 1u);
    SX_REQUIRE(retired_stats.slots_retired == 1u);

    // A completion behind the last one is ignored, not a rewind.
    mirror.AdvanceFence(1);
    SX_REQUIRE(mirror.completed_fence() == 5u);
    mirror.AdvanceFence(7);
    SX_REQUIRE(mirror.completed_fence() == 7u);
    SX_REQUIRE(mirror.pending_retirements() == 0u);
    const DescriptorMirror::WriteTarget next = mirror.BeginWrite(9);
    SX_REQUIRE(next.host_slot != kInvalidDescriptorSlot);
    mirror.CommitWrite(9);
    SX_REQUIRE(mirror.Stats().slots_retired == 2u);
}

// F56: the device-free arithmetic behind the shim's per-thread RTV/DSV staging
// heaps. One ring per thread and per heap type, so `Allocate` never races
// another thread's cursor; these checks pin the wrap and the counters.
void TheStagingRingWrapsAndCounts() {
    DescriptorStagingRing ring;
    SX_REQUIRE(ring.capacity() == 0u);
    const DescriptorStagingRing::Run empty = ring.Allocate(3);
    SX_REQUIRE(empty.count == 0u);

    ring.Resize(8);
    SX_REQUIRE(ring.capacity() == 8u);
    const DescriptorStagingRing::Run first = ring.Allocate(3);
    SX_REQUIRE(first.first_slot == 0u);
    SX_REQUIRE(first.count == 3u);
    SX_REQUIRE(!first.wrapped);
    const DescriptorStagingRing::Run second = ring.Allocate(4);
    SX_REQUIRE(second.first_slot == 3u);
    SX_REQUIRE(second.count == 4u);
    SX_REQUIRE(!second.wrapped);
    // The tail holds one slot; a run of six wraps to the front and the cursor
    // lands on the slots the front now holds.
    const DescriptorStagingRing::Run third = ring.Allocate(6);
    SX_REQUIRE(third.first_slot == 7u);
    SX_REQUIRE(third.count == 6u);
    SX_REQUIRE(third.wrapped);
    SX_REQUIRE(ring.cursor() == 5u);
    SX_REQUIRE(ring.allocations() == 3u);
    SX_REQUIRE(ring.wraps() == 1u);
    // A run larger than the ring is clamped to it, and still wraps.
    const DescriptorStagingRing::Run whole = ring.Allocate(99);
    SX_REQUIRE(whole.count == 8u);
    SX_REQUIRE(whole.wrapped);
    SX_REQUIRE(ring.allocations() == 4u);
    SX_REQUIRE(ring.wraps() == 2u);
    // A run of none is an empty run that is not counted.
    const DescriptorStagingRing::Run none = ring.Allocate(0);
    SX_REQUIRE(none.count == 0u);
    SX_REQUIRE(ring.allocations() == 4u);
}

}  // namespace

int main() {
    TheSwitchIsOffByDefault();
    TheLimitIsParsedOrTheDefaultStays();
    TheDirtyBitsetIsMarkedAndDrained();
    TheBitsetTakesConcurrentMarks();
    ResidentWritesDoNotTouchThePool();
    AFilledShardRecyclesAndClears();
    AWindowIsContiguousAndPinned();
    AnOversizedWindowIsRefused();
    MoreThanAMillionSlotsUnderConcurrentWrites();
    RetainedResourcesFollowTheSlot();
    TypedNullKindsAreKeptAndCleared();
    SlotKindSideTableRecordsWritesCopiesAndRecycle();
    ASlotInFlightIsRecycledOnlyAfterTheFencePasses();
    TheStagingRingWrapsAndCounts();
    std::cout << "[test_d3d12_descriptor_mirror] all checks passed\n";
    return 0;
}
