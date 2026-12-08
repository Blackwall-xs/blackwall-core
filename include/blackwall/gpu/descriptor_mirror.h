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
// Nothing in this file reads a title, and no value here comes from one. The
// switch is off until a run asks for it: `kDescriptorMirrorEnabledByDefault` is
// the single place the default is written down, and with it off no heap is
// pooled, no bit is set and no slot is tracked.

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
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
    };

    DescriptorMirror(uint32_t console_slots, uint32_t host_slots,
                     uint32_t shard_count = kDescriptorMirrorShardCount);

    // The host slot `console_slot` is written at. A resident slot answers with
    // its own host slot; a slot with none is given one, evicting the shard's
    // least recently used unpinned slot when the shard is full.
    WriteTarget BeginWrite(uint32_t console_slot);

    // Records a completed write into `console_slot`: the dirty bit and the
    // write counter. A slot the caller never got a host slot for is ignored, and
    // so is one another thread evicted between `BeginWrite` and this call: the
    // mark is the record of a write into a resident slot, not of an attempt.
    void CommitWrite(uint32_t console_slot);

    // Makes `count` console slots starting at `base` resident and contiguous,
    // pinning them, and answers the host slot the run starts at. A window that
    // cannot be made resident - the pool has no free run in the window's shard,
    // or a slot of it is pinned by another window - is refused: a pinned run is
    // never moved, and a binding that wants to name it again releases it first.
    bool EnsureWindow(uint32_t base, uint32_t count, uint32_t& host_base);

    // Releases a window claimed by EnsureWindow. The slots stay resident; they
    // are only unpinned, so a later eviction may take them.
    void ReleaseWindow(uint32_t base, uint32_t count);

    // The host slot a console slot currently maps to, or `kInvalidDescriptorSlot`.
    uint32_t HostSlot(uint32_t console_slot) const noexcept;

    // The host slots recycled since the last call, in the order they were
    // recycled, each of which the caller must clear before it is written again.
    std::vector<uint32_t> TakeClears();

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

    // Takes a host slot in `shard` for `console_slot`, evicting an unpinned slot
    // when the shard is full. The shard's mutex must be held.
    uint32_t AllocateLocked(Shard& shard, uint32_t console_slot);

    // Gives `host_slot` back to its shard, unpublishing it from the console slot
    // that held it. The shard's mutex must be held. `clear` says the slot must
    // be reported to the caller to be cleared.
    void ReleaseLocked(Shard& shard, uint32_t host_slot, bool clear);

    uint32_t NextShardCursor(const Shard& shard) const noexcept;
    void NoteSlotTaken(const Shard& shard, uint32_t host_slot);

    uint32_t console_slots_ = 0;
    uint32_t host_slots_ = 0;
    uint32_t shard_count_ = 1;

    // console slot -> host slot + 1, or 0 for none.
    std::unique_ptr<std::atomic<uint32_t>[]> mapping_;
    // host slot -> console slot + 1, or 0 for none.
    std::unique_ptr<std::atomic<uint32_t>[]> owner_;
    // host slot -> how many windows have it pinned.
    std::unique_ptr<std::atomic<uint32_t>[]> pins_;

    // The shards are held by pointer because a mutex is neither copyable nor
    // movable, and a vector of them is not reallocatable.
    std::vector<std::unique_ptr<Shard>> shards_;

    DescriptorDirtyBitset dirty_;

    mutable std::mutex clear_mutex_;
    std::vector<uint32_t> clears_;

    std::atomic<uint64_t> writes_{0};
    std::atomic<uint64_t> marks_{0};
    std::atomic<uint64_t> evictions_{0};
    std::atomic<uint64_t> clears_reported_{0};
    std::atomic<uint64_t> exhaustions_{0};
    std::atomic<uint64_t> windows_pinned_{0};
    std::atomic<uint64_t> windows_refused_{0};
    std::atomic<uint64_t> in_use_{0};
    std::atomic<uint64_t> peak_in_use_{0};
};

}  // namespace blackwall::gpu
