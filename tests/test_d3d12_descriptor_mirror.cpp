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
    std::cout << "[test_d3d12_descriptor_mirror] all checks passed\n";
    return 0;
}
