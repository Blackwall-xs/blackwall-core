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

// Issue #647: with twins off every slot is its own twin, and a pool of one slot
// cannot form a read/write pair so it stays untwinned too.
void TwinsAreOffByDefault() {
    DescriptorMirror plain(64, 8, 1);
    SX_REQUIRE(!plain.twin_slots());
    const DescriptorMirror::WriteTarget target = plain.BeginWrite(3);
    SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(target.read_slot == target.host_slot);
    SX_REQUIRE(plain.TwinOfHostSlot(target.host_slot) == target.host_slot);
    SX_REQUIRE(plain.TwinSlot(3) == target.host_slot);

    DescriptorMirror tiny(64, 1, 1, true);
    SX_REQUIRE(!tiny.twin_slots());
    SX_REQUIRE(tiny.TwinOfHostSlot(0) == 0u);
}

// Issue #647: writing a slot while a list holds its read view never changes the
// read slot. The write lands in the pair's write twin at one fixed offset away,
// the generation moves, and only a sync copies the twin into the read view.
void TwinWritesNeverChangeTheReadSlot() {
    DescriptorMirror mirror(1024, 32, 1, true);
    SX_REQUIRE(mirror.twin_slots());
    SX_REQUIRE(mirror.host_slots() == 32u);
    // 16 pairs: read slots 0..15 and write twins 16..31 at one fixed offset.
    SX_REQUIRE(mirror.TwinOfHostSlot(0) == 16u);
    SX_REQUIRE(mirror.TwinOfHostSlot(15) == 31u);
    SX_REQUIRE(mirror.TwinOfHostSlot(16) == 16u);
    SX_REQUIRE(mirror.TwinSlot(7) == kInvalidDescriptorSlot);  // no host slot yet
    SX_REQUIRE(mirror.SlotGeneration(7) == 0u);
    SX_REQUIRE(!mirror.SlotStale(7));

    const DescriptorMirror::WriteTarget first = mirror.BeginWrite(7);
    SX_REQUIRE(first.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(first.read_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(first.read_slot < 16u);
    SX_REQUIRE(first.host_slot == first.read_slot + 16u);  // the write twin
    SX_REQUIRE(first.host_slot != first.read_slot);
    mirror.CommitWrite(7);
    SX_REQUIRE(mirror.HostSlot(7) == first.read_slot);  // the published read slot
    SX_REQUIRE(mirror.TwinSlot(7) == first.host_slot);
    SX_REQUIRE(mirror.SlotGeneration(7) == 1u);
    SX_REQUIRE(mirror.LastSyncedGeneration(7) == 0u);
    SX_REQUIRE(mirror.SlotStale(7));

    // A list holds the read view now. The next write answers the same twin and
    // the read slot is the same slot it was: the write never touches it.
    const DescriptorMirror::WriteTarget second = mirror.BeginWrite(7);
    SX_REQUIRE(second.host_slot == first.host_slot);
    SX_REQUIRE(second.read_slot == first.read_slot);
    SX_REQUIRE(second.resident);
    mirror.CommitWrite(7);
    SX_REQUIRE(mirror.HostSlot(7) == first.read_slot);
    SX_REQUIRE(mirror.TwinSlot(7) == first.host_slot);
    SX_REQUIRE(mirror.SlotGeneration(7) == 2u);   // the write bumped the pair
    SX_REQUIRE(mirror.LastSyncedGeneration(7) == 0u);  // the read view did not
    SX_REQUIRE(mirror.Stats().writes == 2u);
    SX_REQUIRE(mirror.Stats().host_slots_in_use == 1u);

    // The sync copies the pair once and records the generation it copied; the
    // read slot is still the same slot after it.
    const DescriptorMirrorSyncPass pass = mirror.SyncBeforeExecute();
    SX_REQUIRE(!pass.refused);
    SX_REQUIRE(pass.slots.size() == 1u);
    SX_REQUIRE(pass.slots[0].console_slot == 7u);
    SX_REQUIRE(pass.slots[0].read_slot == first.read_slot);
    SX_REQUIRE(pass.slots[0].twin_slot == first.host_slot);
    SX_REQUIRE(pass.slots[0].generation == 2u);
    SX_REQUIRE(mirror.LastSyncedGeneration(7) == 2u);
    SX_REQUIRE(!mirror.SlotStale(7));
    SX_REQUIRE(mirror.HostSlot(7) == first.read_slot);
    SX_REQUIRE(mirror.Stats().synced_slots == 1u);
}

// Issue #647: the next execute re-syncs only the slot that was written since the
// last one, and a write that committed nothing names nothing.
void TheNextExecuteResyncsOnlyTheChangedSlot() {
    DescriptorMirror mirror(1024, 64, 1, true);
    const uint32_t slots[3] = {3u, 9u, 40u};
    for (uint32_t slot : slots) {
        SX_REQUIRE(mirror.BeginWrite(slot).host_slot != kInvalidDescriptorSlot);
        mirror.CommitWrite(slot);
    }
    const DescriptorMirrorSyncPass first = mirror.SyncBeforeExecute();
    SX_REQUIRE(first.slots.size() == 3u);
    SX_REQUIRE(first.drained == 3u);
    SX_REQUIRE(first.slots[0].console_slot == 3u);
    SX_REQUIRE(first.slots[1].console_slot == 9u);
    SX_REQUIRE(first.slots[2].console_slot == 40u);
    SX_REQUIRE(mirror.Stats().synced_slots == 3u);

    // Write one of the three again: only that slot is in the next set.
    const DescriptorMirror::WriteTarget again = mirror.BeginWrite(9);
    mirror.CommitWrite(9);
    const DescriptorMirrorSyncPass second = mirror.SyncBeforeExecute();
    SX_REQUIRE(second.slots.size() == 1u);
    SX_REQUIRE(second.drained == 1u);
    SX_REQUIRE(second.slots[0].console_slot == 9u);
    SX_REQUIRE(second.slots[0].read_slot == again.read_slot);
    SX_REQUIRE(second.slots[0].twin_slot == again.host_slot);
    SX_REQUIRE(second.slots[0].generation == 2u);
    SX_REQUIRE(mirror.Stats().synced_slots == 4u);

    // A commit into a slot that has no host slot is ignored and names nothing.
    mirror.CommitWrite(999u);
    const DescriptorMirrorSyncPass quiet = mirror.SyncBeforeExecute();
    SX_REQUIRE(quiet.slots.empty());
    SX_REQUIRE(quiet.drained == 0u);
    SX_REQUIRE(mirror.Stats().synced_slots == 4u);
}

// Issue #647: destroying the source resource marks the slot stale and the next
// sync remakes it, though nothing wrote the slot since the last sync.
void ADestroyedResourceMarksTheSlotStaleAndTheNextSyncRemakesIt() {
    DescriptorMirror mirror(64, 16, 1, true);
    const uint64_t kResource = 0xABCDull;
    const uint64_t kOther = 0x1234ull;
    SX_REQUIRE(mirror.BeginWrite(2).host_slot != kInvalidDescriptorSlot);
    mirror.NoteSlotKind(2, DescriptorSlotKind::UnorderedAccessFloat);
    mirror.NoteBinding(2, kResource, DescriptorUavKind::Float);
    mirror.CommitWrite(2);
    const uint32_t read_slot = mirror.HostSlot(2);
    const uint32_t twin_slot = mirror.TwinSlot(2);

    const DescriptorMirrorSyncPass first = mirror.SyncBeforeExecute();
    SX_REQUIRE(first.slots.size() == 1u);
    SX_REQUIRE(!mirror.SlotStale(2));
    SX_REQUIRE(mirror.SyncBeforeExecute().slots.empty());

    // A destroy of a resource no slot names marks nothing, and the null token
    // never marks anything.
    SX_REQUIRE(mirror.MarkResourceStale(kOther) == 0u);
    SX_REQUIRE(!mirror.SlotStale(2));
    SX_REQUIRE(mirror.SyncBeforeExecute().slots.empty());
    SX_REQUIRE(mirror.MarkResourceStale(kNoKeptDescriptorResource) == 0u);

    // The destroy of the resource the slot names marks it stale, and the next
    // sync carries it again on the same read slot and write twin.
    SX_REQUIRE(mirror.MarkResourceStale(kResource) == 1u);
    SX_REQUIRE(mirror.SlotStale(2));
    SX_REQUIRE(mirror.Stats().stale_marks == 1u);
    const DescriptorMirrorSyncPass remade = mirror.SyncBeforeExecute();
    SX_REQUIRE(remade.slots.size() == 1u);
    SX_REQUIRE(remade.slots[0].console_slot == 2u);
    SX_REQUIRE(remade.slots[0].read_slot == read_slot);
    SX_REQUIRE(remade.slots[0].twin_slot == twin_slot);
    SX_REQUIRE(remade.slots[0].generation == mirror.SlotGeneration(2));
    SX_REQUIRE(!mirror.SlotStale(2));
    SX_REQUIRE(mirror.Stats().synced_slots == 2u);
    SX_REQUIRE(mirror.SyncBeforeExecute().slots.empty());

    // A destroy with no resource token held anywhere answers without a scan.
    DescriptorMirror empty_mirror(64, 16, 1, true);
    SX_REQUIRE(empty_mirror.BeginWrite(1).host_slot != kInvalidDescriptorSlot);
    empty_mirror.CommitWrite(1);
    SX_REQUIRE(empty_mirror.MarkResourceStale(kResource) == 0u);
    SX_REQUIRE(empty_mirror.Stats().stale_marks == 0u);
}

// Issue #647: the pristine path emits no sync, and once a slot is synced a
// second sync with no write in between emits nothing either.
void ThePristinePathEmitsNoSync() {
    DescriptorMirror mirror(256, 32, 2, true);
    const DescriptorMirrorSyncPass fresh = mirror.SyncBeforeExecute();
    SX_REQUIRE(!fresh.refused);
    SX_REQUIRE(fresh.slots.empty());
    SX_REQUIRE(fresh.drained == 0u);
    DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.synced_slots == 0u);
    SX_REQUIRE(stats.refused_double_sync == 0u);
    SX_REQUIRE(stats.stale_marks == 0u);

    SX_REQUIRE(mirror.BeginWrite(4).host_slot != kInvalidDescriptorSlot);
    mirror.CommitWrite(4);
    SX_REQUIRE(mirror.SyncBeforeExecute().slots.size() == 1u);
    const DescriptorMirrorSyncPass quiet = mirror.SyncBeforeExecute();
    SX_REQUIRE(quiet.slots.empty());
    SX_REQUIRE(quiet.drained == 0u);
    stats = mirror.Stats();
    SX_REQUIRE(stats.synced_slots == 1u);
    SX_REQUIRE(stats.marks == 1u);
}

// Issue #647: one sync runs at a time. A sync while another is in progress is
// refused whole and counted, and the refused call does not drain the bitset.
void ASyncIsRefusedWhileAnotherOneRuns() {
    DescriptorMirror mirror(128, 16, 1, true);
    SX_REQUIRE(mirror.BeginWrite(1).host_slot != kInvalidDescriptorSlot);
    mirror.CommitWrite(1);
    SX_REQUIRE(mirror.TryBeginSync());
    const DescriptorMirrorSyncPass refused = mirror.SyncBeforeExecute();
    SX_REQUIRE(refused.refused);
    SX_REQUIRE(refused.slots.empty());
    SX_REQUIRE(refused.drained == 0u);
    SX_REQUIRE(mirror.Stats().refused_double_sync == 1u);
    SX_REQUIRE(mirror.SlotStale(1));  // the refused call synced nothing
    mirror.EndSync();
    const DescriptorMirrorSyncPass pass = mirror.SyncBeforeExecute();
    SX_REQUIRE(!pass.refused);
    SX_REQUIRE(pass.slots.size() == 1u);
    SX_REQUIRE(!mirror.SlotStale(1));
    SX_REQUIRE(mirror.Stats().refused_double_sync == 1u);
}

// Issue #647: two threads writing different shards still do not block. One
// thread writes console slots of shard 0 and the other console slots of shard 1
// while a third syncs; both streams complete, every write lands inside its own
// shard's pairs, and the sync is never refused.
void TwoThreadsWritingDifferentShardsDoNotBlock() {
    constexpr uint32_t kConsoleSlots = 4096u;
    constexpr uint32_t kHostSlots = 32u;  // 16 pairs, two shards of 8 pairs
    DescriptorMirror mirror(kConsoleSlots, kHostSlots, 2, true);

    // Discover which console slots land in which shard from the pair they get:
    // shard 0 owns read slots 0..7 and shard 1 owns read slots 8..15.
    std::vector<uint32_t> shard_slots[2];
    for (uint32_t slot = 0;
         slot < 256u && (shard_slots[0].size() < 16u || shard_slots[1].size() < 16u); ++slot) {
        const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        const uint32_t shard = target.read_slot < 8u ? 0u : 1u;
        if (shard_slots[shard].size() < 16u) shard_slots[shard].push_back(slot);
        mirror.CommitWrite(slot);
    }
    SX_REQUIRE(shard_slots[0].size() == 16u);
    SX_REQUIRE(shard_slots[1].size() == 16u);

    std::atomic<uint64_t> writes{0};
    std::atomic<uint64_t> exhausted{0};
    std::atomic<bool> wrong_half{false};
    auto run = [&](uint32_t shard) {
        for (uint32_t round = 0; round < 2000u; ++round) {
            for (uint32_t slot : shard_slots[shard]) {
                const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
                if (target.host_slot == kInvalidDescriptorSlot) {
                    exhausted.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const bool in_half = shard == 0u ? target.read_slot < 8u : target.read_slot >= 8u;
                if (!in_half) wrong_half.store(true, std::memory_order_relaxed);
                mirror.CommitWrite(slot);
                writes.fetch_add(1, std::memory_order_relaxed);
            }
        }
    };
    std::atomic<bool> done{false};
    std::atomic<bool> syncer_ran{false};
    std::atomic<uint64_t> sync_calls{0};
    std::atomic<uint64_t> sync_refused{0};
    std::thread syncer([&]() {
        while (!done.load(std::memory_order_acquire)) {
            const DescriptorMirrorSyncPass pass = mirror.SyncBeforeExecute();
            if (pass.refused) sync_refused.fetch_add(1, std::memory_order_relaxed);
            sync_calls.fetch_add(1, std::memory_order_relaxed);
            syncer_ran.store(true, std::memory_order_release);
        }
    });
    // Let the syncer complete one pass before the writers start, so the count
    // of sync calls is never zero by scheduling accident.
    while (!syncer_ran.load(std::memory_order_acquire)) std::this_thread::yield();
    std::thread first(run, 0u);
    std::thread second(run, 1u);
    first.join();
    second.join();
    done.store(true, std::memory_order_release);
    syncer.join();

    SX_REQUIRE(!wrong_half.load());
    SX_REQUIRE(exhausted.load() == 0u);
    SX_REQUIRE(writes.load() == 2u * 2000u * 16u);
    SX_REQUIRE(sync_refused.load() == 0u);
    SX_REQUIRE(sync_calls.load() > 0u);
    const DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.pool_exhaustions == 0u);
    SX_REQUIRE(stats.peak_host_slots <= 16u);
    SX_REQUIRE(stats.host_slots_in_use <= 16u);
    SX_REQUIRE(stats.marks >= writes.load());
    SX_REQUIRE(stats.refused_double_sync == 0u);
    SX_REQUIRE(stats.synced_slots > 0u);

    // Every console slot of each shard that is still resident kept a read slot
    // and a twin inside its own shard's range: neither thread's writes evicted
    // the other's read slots.
    const DescriptorMirrorSyncPass last = mirror.SyncBeforeExecute();
    SX_REQUIRE(!last.refused);
    uint32_t residents_checked = 0u;
    for (uint32_t shard = 0u; shard < 2u; ++shard) {
        const uint32_t read_lo = shard == 0u ? 0u : 8u;
        const uint32_t read_hi = shard == 0u ? 8u : 16u;
        const uint32_t twin_lo = read_lo + 16u;
        const uint32_t twin_hi = read_hi + 16u;
        for (uint32_t slot : shard_slots[shard]) {
            const uint32_t read = mirror.HostSlot(slot);
            if (read == kInvalidDescriptorSlot) continue;
            SX_REQUIRE(read >= read_lo && read < read_hi);
            const uint32_t twin = mirror.TwinSlot(slot);
            SX_REQUIRE(twin >= twin_lo && twin < twin_hi);
            SX_REQUIRE(!mirror.SlotStale(slot));
            ++residents_checked;
        }
    }
    SX_REQUIRE(residents_checked > 0u);
}

// Issue #647, fix2: with twins off the pair side arrays are never allocated and
// the new #647 paths do no work: no generation, no synced mark, no stale scan,
// and a sync answers an empty pass without draining the dirty bitset.
void AnUnarmedMirrorAllocatesNoTwinArraysAndDoesNoSyncWork() {
    DescriptorMirror plain(1000000, 1024, 8);
    SX_REQUIRE(!plain.twin_slots());
    SX_REQUIRE(!plain.twin_arrays_allocated());
    DescriptorMirror twinned(1024, 32, 1, true);
    SX_REQUIRE(twinned.twin_slots());
    SX_REQUIRE(twinned.twin_arrays_allocated());

    const uint64_t kResource = 0x77ull;
    const DescriptorMirror::WriteTarget target = plain.BeginWrite(5);
    SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(target.host_slot == target.read_slot);
    SX_REQUIRE(plain.TwinSlot(5) == target.host_slot);
    plain.NoteSlotKind(5, DescriptorSlotKind::UnorderedAccessFloat);
    plain.NoteBinding(5, kResource, DescriptorUavKind::Float);
    plain.CommitWrite(5);
    SX_REQUIRE(plain.SlotGeneration(5) == 0u);
    SX_REQUIRE(plain.LastSyncedGeneration(5) == 0u);
    SX_REQUIRE(!plain.SlotStale(5));
    SX_REQUIRE(plain.MarkResourceStale(kResource) == 0u);
    const DescriptorMirrorSyncPass pass = plain.SyncBeforeExecute();
    SX_REQUIRE(!pass.refused);
    SX_REQUIRE(pass.slots.empty());
    SX_REQUIRE(pass.drained == 0u);
    SX_REQUIRE(plain.dirty().IsMarked(5));  // an untwinned sync drains nothing

    DescriptorMirrorSync entry;
    entry.console_slot = 5u;
    entry.read_slot = target.host_slot;
    entry.twin_slot = target.host_slot;
    struct NoCopy {
        uint32_t calls = 0;
    } no_copy;
    auto copy = [](void* context, const DescriptorMirrorSync&) {
        ++static_cast<NoCopy*>(context)->calls;
    };
    SX_REQUIRE(!plain.CopySyncedSlot(entry, copy, &no_copy));
    SX_REQUIRE(no_copy.calls == 0u);

    const DescriptorMirrorStats stats = plain.Stats();
    SX_REQUIRE(stats.synced_slots == 0u);
    SX_REQUIRE(stats.refused_double_sync == 0u);
    SX_REQUIRE(stats.stale_marks == 0u);
    // A one-slot pool asked for twins stays untwinned and allocates no arrays.
    DescriptorMirror tiny(64, 1, 1, true);
    SX_REQUIRE(!tiny.twin_slots());
    SX_REQUIRE(!tiny.twin_arrays_allocated());
}

// Issue #647, fix2: a pair recycled between the drain and the synced store must
// not receive a synced mark from its previous life. One shard holds one pair, so
// a write for a second console slot recycles it; the hook fires at the point a
// concurrent BeginWrite on a full shard interleaved with the unlocked load in
// the unfixed code, and the new owner's first commit must be returned by the
// next sync.
void SyncNeverStoresAStaleGenerationIntoARecycledPair() {
    DescriptorMirror mirror(64, 2, 1, true);
    SX_REQUIRE(mirror.twin_slots());
    const DescriptorMirror::WriteTarget victim = mirror.BeginWrite(0);
    SX_REQUIRE(victim.read_slot == 0u);
    SX_REQUIRE(victim.host_slot == 1u);
    mirror.CommitWrite(0);
    SX_REQUIRE(mirror.SlotGeneration(0) == 1u);

    const uint32_t new_owner_slot = 8u;
    bool fired = false;
    uint32_t new_read_slot = kInvalidDescriptorSlot;
    mirror.SetSyncHook([&](uint32_t console_slot) {
        if (fired || console_slot != 0u) return;
        fired = true;
        const DescriptorMirror::WriteTarget recycled = mirror.BeginWrite(new_owner_slot);
        SX_REQUIRE(recycled.host_slot != kInvalidDescriptorSlot);
        new_read_slot = recycled.read_slot;
        mirror.CommitWrite(new_owner_slot);
    });
    const DescriptorMirrorSyncPass pass = mirror.SyncBeforeExecute();
    mirror.SetSyncHook(nullptr);
    SX_REQUIRE(fired);
    SX_REQUIRE(new_read_slot == 0u);  // the same pair started a new life
    SX_REQUIRE(pass.slots.empty());   // nothing declares the recycled pair synced
    SX_REQUIRE(mirror.HostSlot(0) == kInvalidDescriptorSlot);
    SX_REQUIRE(mirror.HostSlot(new_owner_slot) == 0u);
    SX_REQUIRE(mirror.SlotGeneration(new_owner_slot) == 1u);
    SX_REQUIRE(mirror.LastSyncedGeneration(new_owner_slot) == 0u);
    SX_REQUIRE(mirror.SlotStale(new_owner_slot));

    const DescriptorMirrorSyncPass next = mirror.SyncBeforeExecute();
    SX_REQUIRE(next.slots.size() == 1u);
    SX_REQUIRE(next.slots[0].console_slot == new_owner_slot);
    SX_REQUIRE(next.slots[0].read_slot == 0u);
    SX_REQUIRE(next.slots[0].twin_slot == 1u);
    SX_REQUIRE(next.slots[0].generation == 1u);
    SX_REQUIRE(!mirror.SlotStale(new_owner_slot));
}

// Issue #647, fix2: the copy of a pass entry runs with the pair protected. An
// entry whose pair was rewritten or recycled since the pass is refused without
// calling the copy, and the new owner's first commit is still synced next.
void CopySyncedSlotRefusesAPairThatChangedLifeOrGeneration() {
    DescriptorMirror mirror(64, 2, 1, true);
    SX_REQUIRE(mirror.BeginWrite(3).read_slot == 0u);
    mirror.CommitWrite(3);
    const DescriptorMirrorSyncPass pass = mirror.SyncBeforeExecute();
    SX_REQUIRE(pass.slots.size() == 1u);
    const DescriptorMirrorSync entry = pass.slots[0];
    SX_REQUIRE(entry.generation == 1u);

    struct CopyLog {
        uint32_t calls = 0;
        uint32_t read_slot = kInvalidDescriptorSlot;
        uint32_t twin_slot = kInvalidDescriptorSlot;
    } log;
    auto copy = [](void* context, const DescriptorMirrorSync& e) {
        auto* l = static_cast<CopyLog*>(context);
        ++l->calls;
        l->read_slot = e.read_slot;
        l->twin_slot = e.twin_slot;
    };
    SX_REQUIRE(mirror.CopySyncedSlot(entry, copy, &log));
    SX_REQUIRE(log.calls == 1u);
    SX_REQUIRE(log.read_slot == 0u);
    SX_REQUIRE(log.twin_slot == 1u);

    // A write after the pass bumps the generation: the entry is refused and the
    // next sync carries the new generation.
    SX_REQUIRE(mirror.BeginWrite(3).host_slot == 1u);
    mirror.CommitWrite(3);
    SX_REQUIRE(!mirror.CopySyncedSlot(entry, copy, &log));
    SX_REQUIRE(log.calls == 1u);
    const DescriptorMirrorSyncPass second = mirror.SyncBeforeExecute();
    SX_REQUIRE(second.slots.size() == 1u);
    SX_REQUIRE(second.slots[0].generation == 2u);
    const DescriptorMirrorSync second_entry = second.slots[0];

    // A recycle hands the pair to a new console slot whose first commit is
    // generation 1 again: the old entry is refused by its life epoch.
    const DescriptorMirror::WriteTarget recycled = mirror.BeginWrite(9);
    SX_REQUIRE(recycled.read_slot == 0u);
    SX_REQUIRE(recycled.host_slot == 1u);
    mirror.CommitWrite(9);
    SX_REQUIRE(mirror.SlotGeneration(9) == 1u);
    SX_REQUIRE(!mirror.CopySyncedSlot(second_entry, copy, &log));
    SX_REQUIRE(log.calls == 1u);
    const DescriptorMirrorSyncPass third = mirror.SyncBeforeExecute();
    SX_REQUIRE(third.slots.size() == 1u);
    SX_REQUIRE(third.slots[0].console_slot == 9u);
    SX_REQUIRE(third.slots[0].generation == 1u);
}

// Issue #773: a slot chosen for eviction that was re-asked while resident gets
// one second-chance promotion to the shard tail instead of being evicted, and
// a later pass that reaches it without a new ask evicts it as a re-eviction.
void SecondChancePromotesAReAskedSlotToTheShardTail() {
    DescriptorMirror mirror(64, 4, 1);
    uint32_t host_of[4] = {};
    for (uint32_t slot = 0; slot < 4; ++slot) {
        const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        host_of[slot] = target.host_slot;
        mirror.CommitWrite(slot);
    }
    SX_REQUIRE(mirror.Stats().host_slots_in_use == 4u);

    // Re-ask console slot 0 while it is resident: its host slot earns the mark.
    const DescriptorMirror::WriteTarget ask = mirror.BeginWrite(0);
    SX_REQUIRE(ask.resident);
    SX_REQUIRE(ask.host_slot == host_of[0]);
    mirror.CommitWrite(0);

    // The next allocation scans host slots 0, 1, 2 and 3 in turn. Host slot 0 is
    // re-asked, so it is promoted and skipped; host slot 1 is evicted instead.
    const DescriptorMirror::WriteTarget fourth = mirror.BeginWrite(4);
    SX_REQUIRE(fourth.host_slot == host_of[1]);
    SX_REQUIRE(fourth.recycled);
    mirror.CommitWrite(4);
    DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.evictions == 1u);
    SX_REQUIRE(stats.second_chance_promotions == 1u);
    SX_REQUIRE(stats.re_evictions == 0u);
    SX_REQUIRE(mirror.HostSlot(0) == host_of[0]);  // promoted, not evicted
    SX_REQUIRE(mirror.HostSlot(1) == kInvalidDescriptorSlot);
    SX_REQUIRE(mirror.HostSlot(4) == host_of[1]);
    const std::vector<uint32_t> clears = mirror.TakeClears();
    SX_REQUIRE(clears.size() == 1u);
    SX_REQUIRE(clears[0] == host_of[1]);

    // The promoted slot moved to the shard tail: the next two evictions take the
    // fresh slots 2 and 3 before the promoted slot is reached again.
    const DescriptorMirror::WriteTarget fifth = mirror.BeginWrite(5);
    SX_REQUIRE(fifth.host_slot == host_of[2]);
    mirror.CommitWrite(5);
    const DescriptorMirror::WriteTarget sixth = mirror.BeginWrite(6);
    SX_REQUIRE(sixth.host_slot == host_of[3]);
    mirror.CommitWrite(6);
    stats = mirror.Stats();
    SX_REQUIRE(stats.evictions == 3u);
    SX_REQUIRE(stats.second_chance_promotions == 1u);
    SX_REQUIRE(stats.re_evictions == 0u);
    SX_REQUIRE(mirror.HostSlot(0) == host_of[0]);

    // The next pass reaches the promoted slot with no new ask: it is evicted and
    // counted as a re-eviction.
    const DescriptorMirror::WriteTarget seventh = mirror.BeginWrite(7);
    SX_REQUIRE(seventh.host_slot == host_of[0]);
    SX_REQUIRE(seventh.recycled);
    mirror.CommitWrite(7);
    stats = mirror.Stats();
    SX_REQUIRE(stats.evictions == 4u);
    SX_REQUIRE(stats.second_chance_promotions == 1u);
    SX_REQUIRE(stats.re_evictions == 1u);
    SX_REQUIRE(stats.pool_exhaustions == 0u);
    SX_REQUIRE(mirror.HostSlot(0) == kInvalidDescriptorSlot);
    SX_REQUIRE(mirror.HostSlot(7) == host_of[0]);
}

// Issue #773: when every candidate of the shard was asked for again, the pass
// promotes them all and the second pass in the same call evicts one of them.
void SecondChanceSecondPassEvictsWhenEveryCandidateWasReAsked() {
    DescriptorMirror mirror(16, 2, 1);
    uint32_t host_of[2] = {};
    for (uint32_t slot = 0; slot < 2; ++slot) {
        const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        host_of[slot] = target.host_slot;
        mirror.CommitWrite(slot);
    }
    SX_REQUIRE(mirror.BeginWrite(0).resident);
    SX_REQUIRE(mirror.BeginWrite(1).resident);

    const DescriptorMirror::WriteTarget third = mirror.BeginWrite(2);
    SX_REQUIRE(third.host_slot == host_of[0]);
    SX_REQUIRE(third.recycled);
    mirror.CommitWrite(2);
    DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.second_chance_promotions == 2u);
    SX_REQUIRE(stats.evictions == 1u);
    SX_REQUIRE(stats.re_evictions == 1u);
    SX_REQUIRE(stats.pool_exhaustions == 0u);
    SX_REQUIRE(mirror.HostSlot(0) == kInvalidDescriptorSlot);
    SX_REQUIRE(mirror.HostSlot(1) == host_of[1]);  // the other promoted slot stays

    // The remaining promoted slot is evicted on the next pass without a re-ask.
    const DescriptorMirror::WriteTarget fourth = mirror.BeginWrite(3);
    SX_REQUIRE(fourth.host_slot == host_of[1]);
    mirror.CommitWrite(3);
    stats = mirror.Stats();
    SX_REQUIRE(stats.second_chance_promotions == 2u);
    SX_REQUIRE(stats.evictions == 2u);
    SX_REQUIRE(stats.re_evictions == 2u);
    SX_REQUIRE(mirror.HostSlot(1) == kInvalidDescriptorSlot);
}

// Issue #773: a pinned window is skipped before its second-chance mark is read,
// so a pinned slot is never promoted, never evicted and the counters stay put.
void SecondChanceLeavesPinnedSlotsAsBefore() {
    DescriptorMirror mirror(32, 4, 1);
    uint32_t host_base = kInvalidDescriptorSlot;
    SX_REQUIRE(mirror.EnsureWindow(10, 2, host_base));
    SX_REQUIRE(mirror.HostSlot(10) == host_base);
    SX_REQUIRE(mirror.HostSlot(11) == host_base + 1u);
    // Re-ask both pinned slots: a pinned candidate still spends no second chance.
    SX_REQUIRE(mirror.BeginWrite(10).resident);
    SX_REQUIRE(mirror.BeginWrite(11).resident);
    const DescriptorMirror::WriteTarget first_free = mirror.BeginWrite(20);
    const DescriptorMirror::WriteTarget second_free = mirror.BeginWrite(21);
    SX_REQUIRE(first_free.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(second_free.host_slot != kInvalidDescriptorSlot);
    mirror.CommitWrite(20);
    mirror.CommitWrite(21);

    const DescriptorMirror::WriteTarget evicted = mirror.BeginWrite(22);
    SX_REQUIRE(evicted.host_slot == first_free.host_slot);
    SX_REQUIRE(evicted.recycled);
    mirror.CommitWrite(22);
    const DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.windows_pinned == 1u);
    SX_REQUIRE(stats.second_chance_promotions == 0u);
    SX_REQUIRE(stats.re_evictions == 0u);
    SX_REQUIRE(stats.evictions == 1u);
    SX_REQUIRE(mirror.HostSlot(10) == host_base);
    SX_REQUIRE(mirror.HostSlot(11) == host_base + 1u);
    SX_REQUIRE(mirror.HostSlot(20) == kInvalidDescriptorSlot);
    mirror.ReleaseWindow(10, 2);
}

// Issue #773: a promotion keeps the twin pair, the slot kind and the resource
// token of the slot it saves, while the evicted slot keeps the landed recycle
// clear contract and the next sync still names the promoted slot's pair.
void SecondChanceKeepsTwinAndSideTableContracts() {
    DescriptorMirror mirror(64, 8, 1, true);
    SX_REQUIRE(mirror.twin_slots());  // 4 pairs: read 0..3, twins 4..7
    uint32_t read_of[4] = {};
    const uint64_t kToken0 = 0x773000ull + 0u;
    const uint64_t kToken1 = 0x773000ull + 1u;
    for (uint32_t slot = 0; slot < 4; ++slot) {
        const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        read_of[slot] = target.read_slot;
        SX_REQUIRE(target.host_slot == target.read_slot + 4u);
        mirror.NoteSlotKind(slot, slot == 0 ? DescriptorSlotKind::ShaderResource
                                            : DescriptorSlotKind::ConstantBuffer);
        mirror.NoteBinding(slot, slot == 0 ? kToken0 : kToken1, DescriptorUavKind::None);
        mirror.CommitWrite(slot);
    }
    SX_REQUIRE(mirror.BeginWrite(0).resident);  // re-ask slot 0
    mirror.CommitWrite(0);

    // Slot 0 is promoted, slot 1 is evicted and its pair goes to console slot 4.
    const DescriptorMirror::WriteTarget fifth = mirror.BeginWrite(4);
    SX_REQUIRE(fifth.read_slot == read_of[1]);
    SX_REQUIRE(fifth.host_slot == read_of[1] + 4u);
    SX_REQUIRE(fifth.recycled);
    mirror.CommitWrite(4);
    const DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.second_chance_promotions == 1u);
    SX_REQUIRE(stats.evictions == 1u);
    SX_REQUIRE(stats.re_evictions == 0u);
    SX_REQUIRE(stats.kind_clears >= 1u);

    // The promoted slot keeps its read slot, write twin, kind and token; the
    // evicted slot's kind is cleared and its token is reported for release.
    SX_REQUIRE(mirror.HostSlot(0) == read_of[0]);
    SX_REQUIRE(mirror.TwinSlot(0) == read_of[0] + 4u);
    SX_REQUIRE(mirror.SlotKind(0) == DescriptorSlotKind::ShaderResource);
    SX_REQUIRE(mirror.ResourceToken(0) == kToken0);
    SX_REQUIRE(mirror.HostSlot(1) == kInvalidDescriptorSlot);
    SX_REQUIRE(mirror.SlotKindForHostSlot(read_of[1]) == DescriptorSlotKind::Unknown);
    const std::vector<uint64_t> released = mirror.TakeReleasedResources();
    SX_REQUIRE(released.size() == 1u);
    SX_REQUIRE(released[0] == kToken1);

    // The promoted slot is still resident on its pair, so the next sync names it.
    const DescriptorMirrorSyncPass pass = mirror.SyncBeforeExecute();
    bool saw_promoted = false;
    for (const DescriptorMirrorSync& entry : pass.slots) {
        if (entry.console_slot == 0u) {
            SX_REQUIRE(entry.read_slot == read_of[0]);
            SX_REQUIRE(entry.twin_slot == read_of[0] + 4u);
            saw_promoted = true;
        }
    }
    SX_REQUIRE(saw_promoted);
}

// Issue #938: a GPU handle naming an upper-half write-twin slot maps to the
// pair's read slot; an upper-half handle with no resident pair is reported
// untranslatable and counted; an untwinned mirror answers every handle as it
// came and moves no counter.
void UpperHalfTwinHandleResolvesToReadSlotAndUntranslatableIsCounted() {
    DescriptorMirror plain(64, 32, 1, false);
    const DescriptorGpuHandleTranslation plain_low = plain.TranslateGpuHandleSlot(5);
    SX_REQUIRE(plain_low.host_slot == 5u);
    SX_REQUIRE(!plain_low.translated);
    SX_REQUIRE(!plain_low.untranslatable);
    const DescriptorGpuHandleTranslation plain_high = plain.TranslateGpuHandleSlot(20);
    SX_REQUIRE(plain_high.host_slot == 20u);
    SX_REQUIRE(!plain_high.translated);
    SX_REQUIRE(!plain_high.untranslatable);
    const DescriptorGpuHandleTranslation plain_past = plain.TranslateGpuHandleSlot(999);
    SX_REQUIRE(plain_past.host_slot == 999u);
    SX_REQUIRE(!plain_past.translated);
    SX_REQUIRE(!plain_past.untranslatable);
    SX_REQUIRE(plain.Stats().gpu_handles_translated == 0u);
    SX_REQUIRE(plain.Stats().gpu_handles_untranslated == 0u);

    DescriptorMirror mirror(64, 32, 1, true);
    SX_REQUIRE(mirror.twin_slots());
    // No pair is resident yet: an upper-half handle cannot be mapped.
    const DescriptorGpuHandleTranslation absent = mirror.TranslateGpuHandleSlot(16);
    SX_REQUIRE(absent.untranslatable);
    SX_REQUIRE(!absent.translated);
    SX_REQUIRE(absent.host_slot == 16u);
    SX_REQUIRE(mirror.Stats().gpu_handles_untranslated == 1u);

    const DescriptorMirror::WriteTarget target = mirror.BeginWrite(7);
    SX_REQUIRE(target.read_slot < 16u);
    SX_REQUIRE(target.host_slot == target.read_slot + 16u);
    mirror.CommitWrite(7);

    // The upper-half handle names the write twin and resolves to the read slot.
    const DescriptorGpuHandleTranslation twin =
        mirror.TranslateGpuHandleSlot(target.host_slot);
    SX_REQUIRE(twin.translated);
    SX_REQUIRE(!twin.untranslatable);
    SX_REQUIRE(twin.host_slot == target.read_slot);
    SX_REQUIRE(twin.host_slot != target.host_slot);
    // A lower-half handle is already a read slot and stays unchanged.
    const DescriptorGpuHandleTranslation read =
        mirror.TranslateGpuHandleSlot(target.read_slot);
    SX_REQUIRE(read.host_slot == target.read_slot);
    SX_REQUIRE(!read.translated);
    SX_REQUIRE(!read.untranslatable);

    // An upper-half slot whose read pair is not resident, and a slot past the
    // pool, are both reported untranslatable and counted.
    const uint32_t missing_read = target.read_slot == 0u ? 1u : 0u;
    const DescriptorGpuHandleTranslation missing =
        mirror.TranslateGpuHandleSlot(missing_read + 16u);
    SX_REQUIRE(missing.untranslatable);
    SX_REQUIRE(!missing.translated);
    const DescriptorGpuHandleTranslation past = mirror.TranslateGpuHandleSlot(32u);
    SX_REQUIRE(past.untranslatable);
    SX_REQUIRE(!past.translated);
    const DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.gpu_handles_translated == 1u);
    SX_REQUIRE(stats.gpu_handles_untranslated == 3u);
}

// Issue #938: a twinned window ensured or moved carries the pair's generation
// and synced mark with the slot, and the moved pair is synced from its new
// read slot at the generation it had already reached.
void MovedWindowKeepsTwinGenerationAndSyncedMark() {
    DescriptorMirror mirror(64, 16, 1, true);
    SX_REQUIRE(mirror.twin_slots());  // 8 pairs: read 0..7, twins 8..15
    const DescriptorMirror::WriteTarget first = mirror.BeginWrite(10);
    SX_REQUIRE(first.read_slot == 0u);
    SX_REQUIRE(first.host_slot == 8u);
    mirror.CommitWrite(10);
    const DescriptorMirrorSyncPass first_pass = mirror.SyncBeforeExecute();
    SX_REQUIRE(first_pass.slots.size() == 1u);
    SX_REQUIRE(first_pass.slots[0].read_slot == 0u);
    SX_REQUIRE(mirror.SlotGeneration(10) == 1u);
    SX_REQUIRE(mirror.LastSyncedGeneration(10) == 1u);
    SX_REQUIRE(!mirror.SlotStale(10));

    // Ensuring a window over console slot 10 moves its pair from read slot 0 to
    // the first free run, read slots 1 and 2.
    uint32_t host_base = kInvalidDescriptorSlot;
    SX_REQUIRE(mirror.EnsureWindow(10, 2, host_base));
    SX_REQUIRE(host_base == 1u);
    SX_REQUIRE(mirror.HostSlot(10) == 1u);
    SX_REQUIRE(mirror.TwinSlot(10) == 9u);
    SX_REQUIRE(mirror.SlotGeneration(10) == 1u);
    SX_REQUIRE(mirror.LastSyncedGeneration(10) == 1u);
    SX_REQUIRE(!mirror.SlotStale(10));

    // A write now makes the pair stale; moving the window again carries the
    // ahead generation and the old synced mark to the new read slot.
    SX_REQUIRE(mirror.BeginWrite(10).resident);
    mirror.CommitWrite(10);
    SX_REQUIRE(mirror.SlotGeneration(10) == 2u);
    SX_REQUIRE(mirror.LastSyncedGeneration(10) == 1u);
    SX_REQUIRE(mirror.SlotStale(10));
    mirror.ReleaseWindow(10, 2);
    SX_REQUIRE(mirror.EnsureWindow(10, 2, host_base));
    SX_REQUIRE(host_base == 3u);
    SX_REQUIRE(mirror.HostSlot(10) == 3u);
    SX_REQUIRE(mirror.TwinSlot(10) == 11u);
    SX_REQUIRE(mirror.SlotGeneration(10) == 2u);
    SX_REQUIRE(mirror.LastSyncedGeneration(10) == 1u);
    SX_REQUIRE(mirror.SlotStale(10));

    const DescriptorMirrorSyncPass second_pass = mirror.SyncBeforeExecute();
    SX_REQUIRE(!second_pass.refused);
    SX_REQUIRE(second_pass.slots.size() == 1u);
    SX_REQUIRE(second_pass.slots[0].console_slot == 10u);
    SX_REQUIRE(second_pass.slots[0].read_slot == 3u);
    SX_REQUIRE(second_pass.slots[0].twin_slot == 11u);
    SX_REQUIRE(second_pass.slots[0].generation == 2u);
    SX_REQUIRE(mirror.LastSyncedGeneration(10) == 2u);
    SX_REQUIRE(!mirror.SlotStale(10));
    mirror.ReleaseWindow(10, 2);
}

// Issue #938: the COM mirror execute path drains the released-resource list in
// bounded batches, oldest first, and reports the drained count. This is the
// drain `SyncMirroredHeapsBeforeExecute` runs once per COM submission.
void ComMirrorExecuteDrainsReleasedTokensInBoundedBatches() {
    DescriptorMirror mirror(64, 8, 1, true);
    const DescriptorMirror::WriteTarget target = mirror.BeginWrite(0);
    SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
    mirror.CommitWrite(0);
    const uint64_t kTokens = kComMirrorReleasedDrainBudget + 15u;
    for (uint64_t token = 1; token <= kTokens + 1u; ++token) {
        mirror.NoteBinding(0, token, DescriptorUavKind::None);
    }
    DescriptorMirrorStats stats = mirror.Stats();
    SX_REQUIRE(stats.resources_released == kTokens);
    SX_REQUIRE(stats.released_drained == 0u);
    // A zero budget drains nothing and does not move the counter.
    SX_REQUIRE(mirror.DrainReleasedResources(0).empty());
    SX_REQUIRE(mirror.Stats().released_drained == 0u);

    const std::vector<uint64_t> first =
        mirror.DrainReleasedResources(kComMirrorReleasedDrainBudget);
    SX_REQUIRE(first.size() == kComMirrorReleasedDrainBudget);
    SX_REQUIRE(first.front() == 1u);
    SX_REQUIRE(first.back() == kComMirrorReleasedDrainBudget);
    stats = mirror.Stats();
    SX_REQUIRE(stats.released_drained == kComMirrorReleasedDrainBudget);

    const std::vector<uint64_t> rest =
        mirror.DrainReleasedResources(kComMirrorReleasedDrainBudget);
    SX_REQUIRE(rest.size() == kTokens - kComMirrorReleasedDrainBudget);
    SX_REQUIRE(rest.front() == kComMirrorReleasedDrainBudget + 1u);
    SX_REQUIRE(rest.back() == kTokens);
    SX_REQUIRE(mirror.DrainReleasedResources(kComMirrorReleasedDrainBudget).empty());
    SX_REQUIRE(mirror.Stats().released_drained == kTokens);
}

// Issue #1017: the adapter ceiling shown in the heap plan also bounds the
// host heap size, its null slot and the mirror pool.
void PlanConsoleDescriptorHeapClampsToAdapterCeiling() {
    const ConsoleDescriptorHeapPlan clamped =
        PlanConsoleDescriptorHeap(500000u, true, true, false, 1000000u, 262144u);
    SX_REQUIRE(clamped.mirrored);
    SX_REQUIRE(clamped.adapter_ceiling);
    SX_REQUIRE(!clamped.limit_ceiling);
    SX_REQUIRE(clamped.host_descriptors == 262144u);
    SX_REQUIRE(clamped.null_slot == 262143u);
    SX_REQUIRE(clamped.null_first_slot == 262144u - kDescriptorNullBankSlots);
    SX_REQUIRE(clamped.pool_slots == 262144u - kDescriptorNullBankSlots);

    // The limit still wins when it is the lower of the two ceilings.
    const ConsoleDescriptorHeapPlan limited =
        PlanConsoleDescriptorHeap(2000000u, true, true, false, 4096u, 900000u);
    SX_REQUIRE(limited.mirrored);
    SX_REQUIRE(limited.limit_ceiling);
    SX_REQUIRE(limited.adapter_ceiling);
    SX_REQUIRE(limited.host_descriptors == 4096u);
    SX_REQUIRE(limited.null_slot == 4095u);
}

// Issue #1017: fewer host pairs than shards clamps the shard count to the pair
// count, so console slots distribute over the pairs that exist; a pool with no
// pairs still answers every operation safely.
void SmallPoolShardCountIsClampedAndEmptyPoolIsSafe() {
    DescriptorMirror twinned(64u, 4u, 64u, true);  // 2 pairs, 64 requested shards
    SX_REQUIRE(twinned.twin_slots());
    SX_REQUIRE(twinned.shard_count() == 2u);
    bool seen_read_zero = false;
    bool seen_read_one = false;
    for (uint32_t slot = 0u; slot < 32u; ++slot) {
        const DescriptorMirror::WriteTarget target = twinned.BeginWrite(slot);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        SX_REQUIRE(target.read_slot < 2u);
        if (target.read_slot == 0u) seen_read_zero = true;
        if (target.read_slot == 1u) seen_read_one = true;
        twinned.CommitWrite(slot);
    }
    SX_REQUIRE(seen_read_zero);
    SX_REQUIRE(seen_read_one);

    DescriptorMirror plain(64u, 3u, 64u);  // 3 shards of one slot
    SX_REQUIRE(plain.shard_count() == 3u);
    bool seen_host[3] = {false, false, false};
    for (uint32_t slot = 0u; slot < 32u; ++slot) {
        const DescriptorMirror::WriteTarget target = plain.BeginWrite(slot);
        SX_REQUIRE(target.host_slot < 3u);
        seen_host[target.host_slot] = true;
        plain.CommitWrite(slot);
    }
    SX_REQUIRE(seen_host[0] && seen_host[1] && seen_host[2]);

    DescriptorMirror empty(16u, 0u, 64u);
    SX_REQUIRE(empty.host_slots() == 0u);
    const DescriptorMirror::WriteTarget none = empty.BeginWrite(0u);
    SX_REQUIRE(none.host_slot == kInvalidDescriptorSlot);
    uint32_t host_base = 0u;
    SX_REQUIRE(!empty.EnsureWindow(0u, 1u, host_base));
    SX_REQUIRE(host_base == kInvalidDescriptorSlot);
    empty.MarkAllInFlight(5u);
    empty.AdvanceFence(5u);
    SX_REQUIRE(empty.pending_retirements() == 0u);
}

// Issue #1017: queue B's slots waiting on its fence 2 are not unlocked by
// queue A reporting fence 100, in either submission order.
void MultiQueueFencesDoNotRetireAnotherQueuesSlots() {
    DescriptorMirror mirror(16u, 2u, 1u);
    for (uint32_t slot = 0u; slot < 2u; ++slot) {
        SX_REQUIRE(mirror.BeginWrite(slot).host_slot != kInvalidDescriptorSlot);
        mirror.CommitWrite(slot);
    }
    const uint64_t kQueueA = 1u;
    const uint64_t kQueueB = 2u;
    mirror.MarkAllInFlight(2u, kQueueB);
    mirror.MarkAllInFlight(100u, kQueueA);
    mirror.AdvanceFence(100u, kQueueA);
    SX_REQUIRE(mirror.pending_retirements() == 2u);
    const DescriptorMirror::WriteTarget blocked = mirror.BeginWrite(4u);
    SX_REQUIRE(blocked.host_slot == kInvalidDescriptorSlot);

    // Queue B's own completion releases the slots.
    mirror.AdvanceFence(2u, kQueueB);
    SX_REQUIRE(mirror.pending_retirements() == 0u);
    const DescriptorMirror::WriteTarget allowed = mirror.BeginWrite(4u);
    SX_REQUIRE(allowed.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(allowed.recycled);

    // The reverse submission order behaves the same way.
    DescriptorMirror reverse(16u, 2u, 1u);
    for (uint32_t slot = 0u; slot < 2u; ++slot) {
        SX_REQUIRE(reverse.BeginWrite(slot).host_slot != kInvalidDescriptorSlot);
        reverse.CommitWrite(slot);
    }
    reverse.MarkAllInFlight(100u, kQueueA);
    reverse.MarkAllInFlight(2u, kQueueB);
    reverse.AdvanceFence(100u, kQueueA);
    SX_REQUIRE(reverse.pending_retirements() == 2u);
    SX_REQUIRE(reverse.BeginWrite(4u).host_slot == kInvalidDescriptorSlot);
    reverse.AdvanceFence(1u, kQueueB);
    SX_REQUIRE(reverse.pending_retirements() == 2u);
    reverse.AdvanceFence(2u, kQueueB);
    SX_REQUIRE(reverse.pending_retirements() == 0u);
}

// Issue #1017: EnsureWindow does not evict an unpinned slot while its fence is
// still in flight, and places the window once the fence has passed.
void EnsureWindowDoesNotEvictInFlightSlots() {
    DescriptorMirror mirror(32u, 4u, 1u);
    uint32_t hosts[4] = {};
    for (uint32_t slot = 0u; slot < 4u; ++slot) {
        const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
        SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
        hosts[slot] = target.host_slot;
        mirror.CommitWrite(slot);
    }
    mirror.MarkAllInFlight(5u);
    uint32_t host_base = 123u;
    SX_REQUIRE(!mirror.EnsureWindow(10u, 2u, host_base));
    SX_REQUIRE(host_base == kInvalidDescriptorSlot);
    SX_REQUIRE(mirror.Stats().windows_refused == 1u);
    for (uint32_t slot = 0u; slot < 4u; ++slot) {
        SX_REQUIRE(mirror.HostSlot(slot) == hosts[slot]);
    }
    SX_REQUIRE(mirror.pending_retirements() == 4u);

    mirror.AdvanceFence(5u);
    SX_REQUIRE(mirror.EnsureWindow(10u, 2u, host_base));
    SX_REQUIRE(host_base != kInvalidDescriptorSlot);
    SX_REQUIRE(mirror.HostSlot(10u) == host_base);
    SX_REQUIRE(mirror.HostSlot(11u) == host_base + 1u);
    mirror.ReleaseWindow(10u, 2u);
}

// Issue #1017: recycled reports only the eviction this allocation performed,
// not a clear an earlier eviction left pending in the clear list.
void BeginWriteRecycledTracksItsOwnEviction() {
    auto shard_of = [](uint32_t console_slot, uint32_t shards) {
        uint32_t h = console_slot * 2654435761u;
        h ^= h >> 16;
        return h % shards;
    };
    DescriptorMirror mirror(128u, 4u, 4u);  // four shards, one host slot each
    SX_REQUIRE(mirror.shard_count() == 4u);
    uint32_t first = kInvalidDescriptorSlot;
    uint32_t second = kInvalidDescriptorSlot;
    uint32_t other = kInvalidDescriptorSlot;
    for (uint32_t slot = 0u; slot < mirror.console_slots(); ++slot) {
        const uint32_t shard = shard_of(slot, 4u);
        if (first == kInvalidDescriptorSlot) {
            first = slot;
            const uint32_t first_shard = shard;
            for (uint32_t candidate = slot + 1u; candidate < mirror.console_slots(); ++candidate) {
                const uint32_t candidate_shard = shard_of(candidate, 4u);
                if (candidate_shard == first_shard && second == kInvalidDescriptorSlot) {
                    second = candidate;
                } else if (candidate_shard != first_shard && other == kInvalidDescriptorSlot) {
                    other = candidate;
                }
                if (second != kInvalidDescriptorSlot && other != kInvalidDescriptorSlot) break;
            }
            break;
        }
    }
    SX_REQUIRE(second != kInvalidDescriptorSlot);
    SX_REQUIRE(other != kInvalidDescriptorSlot);
    SX_REQUIRE(mirror.BeginWrite(first).host_slot != kInvalidDescriptorSlot);
    mirror.CommitWrite(first);
    const DescriptorMirror::WriteTarget evicting = mirror.BeginWrite(second);
    SX_REQUIRE(evicting.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(evicting.recycled);
    mirror.CommitWrite(second);
    // The eviction above left a clear pending in the clear list, while the
    // other shard still has its host slot free.
    const DescriptorMirror::WriteTarget first_on_other = mirror.BeginWrite(other);
    SX_REQUIRE(first_on_other.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(!first_on_other.recycled);  // free slot, no eviction of its own
    mirror.CommitWrite(other);
    SX_REQUIRE(!mirror.TakeSlotClears().empty());
}

// A copy with a null callback is refused and nothing is called.
void CopySyncedSlotRefusesAMissingCallback() {
    DescriptorMirror mirror(64, 4, 1, true);
    SX_REQUIRE(mirror.BeginWrite(1).host_slot != kInvalidDescriptorSlot);
    mirror.CommitWrite(1);
    const DescriptorMirrorSyncPass pass = mirror.SyncBeforeExecute();
    SX_REQUIRE(pass.slots.size() == 1u);
    SX_REQUIRE(!mirror.CopySyncedSlot(pass.slots[0], nullptr, nullptr));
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

// Issue #1063: a slow copy queue's pending batch covers only the slots that
// were resident when it was issued. A newer slot on the fast queue recycles
// without waiting behind the slow queue's fence.
void SlowQueueDoesNotHeadOfLineBlockANewerSlot() {
    DescriptorMirror mirror(8u, 2u, 1u);
    const uint64_t kSlowCopyQueue = 11u;
    const uint64_t kFastGraphicsQueue = 12u;
    const DescriptorMirror::WriteTarget first = mirror.BeginWrite(0u);
    SX_REQUIRE(first.host_slot != kInvalidDescriptorSlot);
    mirror.CommitWrite(0u);

    mirror.MarkAllInFlight(100u, kSlowCopyQueue);
    const DescriptorMirror::WriteTarget second = mirror.BeginWrite(1u);
    SX_REQUIRE(second.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(second.host_slot != first.host_slot);
    mirror.CommitWrite(1u);

    // The graphics submission names both resident slots after the new one was
    // allocated, then completes. The slow copy batch still names only the first
    // slot, so the second one is recyclable while the copy queue is pending.
    mirror.MarkAllInFlight(1u, kFastGraphicsQueue);
    mirror.AdvanceFence(1u, kFastGraphicsQueue);
    SX_REQUIRE(mirror.pending_retirements() == 1u);
    const DescriptorMirror::WriteTarget recycled = mirror.BeginWrite(2u);
    SX_REQUIRE(recycled.host_slot == second.host_slot);
    SX_REQUIRE(recycled.recycled);
    mirror.CommitWrite(2u);

    // The slow copy queue's completion releases the older slot too.
    mirror.AdvanceFence(100u, kSlowCopyQueue);
    SX_REQUIRE(mirror.pending_retirements() == 0u);
}

// Issue #1063: an individual MarkSlotInFlight names only its slot, and a later
// mark does not lose an earlier queue's pending claim on the same slot.
void IndividualSlotFencesTrackEachQueue() {
    DescriptorMirror mirror(16u, 4u, 1u);
    const DescriptorMirror::WriteTarget a = mirror.BeginWrite(0u);
    const DescriptorMirror::WriteTarget b = mirror.BeginWrite(1u);
    SX_REQUIRE(a.host_slot != kInvalidDescriptorSlot);
    SX_REQUIRE(b.host_slot != kInvalidDescriptorSlot);
    mirror.CommitWrite(0u);
    mirror.CommitWrite(1u);
    const uint64_t kCopyQueue = 21u;
    const uint64_t kComputeQueue = 22u;
    mirror.MarkSlotInFlight(0u, 10u, kCopyQueue);
    mirror.MarkSlotInFlight(0u, 1u, kComputeQueue);
    mirror.MarkSlotInFlight(1u, 5u, kCopyQueue);
    SX_REQUIRE(mirror.pending_retirements() == 2u);

    mirror.AdvanceFence(1u, kComputeQueue);
    SX_REQUIRE(mirror.pending_retirements() == 2u);
    mirror.AdvanceFence(5u, kCopyQueue);
    SX_REQUIRE(mirror.pending_retirements() == 1u);
    mirror.AdvanceFence(10u, kCopyQueue);
    SX_REQUIRE(mirror.pending_retirements() == 0u);
}

// Issue #1063: concurrent MarkSlotInFlight and AdvanceFence calls leave the
// slot safe once every queue's fence has completed, and never let an older
// preempted token publish over a newer one.
void ConcurrentSlotFencesFinishClean() {
    DescriptorMirror mirror(16u, 2u, 1u);
    const DescriptorMirror::WriteTarget target = mirror.BeginWrite(0u);
    SX_REQUIRE(target.host_slot != kInvalidDescriptorSlot);
    mirror.CommitWrite(0u);
    std::vector<std::thread> threads;
    for (uint64_t q = 1u; q <= 4u; ++q) {
        threads.emplace_back([&mirror, q]() {
            for (uint64_t i = 1u; i <= 256u; ++i) {
                mirror.MarkSlotInFlight(0u, i, q);
                mirror.AdvanceFence(i, q);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    SX_REQUIRE(mirror.pending_retirements() == 0u);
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
    TwinsAreOffByDefault();
    TwinWritesNeverChangeTheReadSlot();
    TheNextExecuteResyncsOnlyTheChangedSlot();
    ADestroyedResourceMarksTheSlotStaleAndTheNextSyncRemakesIt();
    ThePristinePathEmitsNoSync();
    ASyncIsRefusedWhileAnotherOneRuns();
    TwoThreadsWritingDifferentShardsDoNotBlock();
    AnUnarmedMirrorAllocatesNoTwinArraysAndDoesNoSyncWork();
    SyncNeverStoresAStaleGenerationIntoARecycledPair();
    CopySyncedSlotRefusesAPairThatChangedLifeOrGeneration();
    SecondChancePromotesAReAskedSlotToTheShardTail();
    SecondChanceSecondPassEvictsWhenEveryCandidateWasReAsked();
    SecondChanceLeavesPinnedSlotsAsBefore();
    SecondChanceKeepsTwinAndSideTableContracts();
    UpperHalfTwinHandleResolvesToReadSlotAndUntranslatableIsCounted();
    MovedWindowKeepsTwinGenerationAndSyncedMark();
    ComMirrorExecuteDrainsReleasedTokensInBoundedBatches();
    PlanConsoleDescriptorHeapClampsToAdapterCeiling();
    SmallPoolShardCountIsClampedAndEmptyPoolIsSafe();
    MultiQueueFencesDoNotRetireAnotherQueuesSlots();
    SlowQueueDoesNotHeadOfLineBlockANewerSlot();
    IndividualSlotFencesTrackEachQueue();
    ConcurrentSlotFencesFinishClean();
    EnsureWindowDoesNotEvictInFlightSlots();
    BeginWriteRecycledTracksItsOwnEviction();
    CopySyncedSlotRefusesAMissingCallback();
    TheStagingRingWrapsAndCounts();
    std::cout << "[test_d3d12_descriptor_mirror] all checks passed\n";
    return 0;
}
