// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F77 - the content-addressed mip upload deduplication store.
//
// A title that re-uploads the same bytes frame after frame - a static mip a
// streaming system touches again, a video frame the decoder wrote twice, an
// atlas tile a UI redraws - pays the same staging write and the same GPU copy
// every time. The store keeps what one upload put in a staging buffer, keyed
// by the content itself rather than by the resource: the FNV-1a hash of the
// subresource's linear rows plus its dimensions and format. A later upload
// whose bytes hash to a kept entry, and whose bytes compare equal against the
// kept staging copy, is served from the kept copy instead of staged again.
//
// The key is content, so two subresources of different textures with the same
// bytes deduplicate against each other, and a hash collision cannot serve the
// wrong bytes: the caller compares the new rows against the kept staging bytes
// before it reuses them, and a mismatch is treated as a miss.
//
// The store is safe to read from several threads: Lookup and LookupCopy take
// the shared side of a std::shared_mutex, and insert, trim and compaction take
// the exclusive side. The kept bytes and entry count are atomic counters, so
// the background compaction can run in bounded slices (CompactSlice) and report
// how much is kept without scanning the map.
//
// Lookup returns a borrowed pointer into the store; LookupCopy takes a copy by
// value under the shared lock. A caller that can race a writer (an insert, trim,
// compaction, clear or reconfigure on another thread) must use LookupCopy: the
// borrowed pointer and the `retained` handle it names are only valid until the
// next mutating call.
//
// The kept copies are bounded two ways. An LRU trim cap,
// `BLACKWALL_KEPT_MIPS_MB`, evicts the least recently used entries when their
// bytes together would pass the cap. And when the store is given a
// `VramBudgetTracker` (stage F48), every entry is charged to the tracker's
// `kCache` class under the entry's own id, so a shrinking budget evicts kept
// mips through the same 4-class eviction the placed textures go through. An
// insert the tracker refuses keeps nothing: the upload itself is unaffected,
// only its deduplication is.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <shared_mutex>
#include <vector>

#include "blackwall/kernel/xmem_mapping.h"

namespace blackwall::gpu {

// What one upload is keyed by. Everything here is a plain value, so the store
// is testable with no device and no D3D12 header: `format` is the DXGI format
// as the integer the layout already carries.
struct MipContentKey {
    uint64_t hash = 0;      // FNV-1a over the linear rows' own bytes
    uint32_t width = 0;     // the mip's width, in texels
    uint32_t height = 0;    // the mip's height, in texels
    uint32_t slice = 0;     // the array or depth slice the rows come from
    uint32_t format = 0;    // the DXGI format as a plain integer
    uint32_t row_count = 0; // the rows the kept staging range holds
    uint32_t row_pitch = 0; // the staging row pitch
    uint32_t row_bytes = 0; // the bytes of one row's own content

    bool operator==(const MipContentKey& other) const {
        return hash == other.hash && width == other.width && height == other.height &&
               slice == other.slice && format == other.format && row_count == other.row_count &&
               row_pitch == other.row_pitch && row_bytes == other.row_bytes;
    }
    bool operator!=(const MipContentKey& other) const { return !(*this == other); }
    bool operator<(const MipContentKey& other) const {
        if (hash != other.hash) return hash < other.hash;
        if (width != other.width) return width < other.width;
        if (height != other.height) return height < other.height;
        if (slice != other.slice) return slice < other.slice;
        if (format != other.format) return format < other.format;
        if (row_count != other.row_count) return row_count < other.row_count;
        if (row_pitch != other.row_pitch) return row_pitch < other.row_pitch;
        return row_bytes < other.row_bytes;
    }
};

// FNV-1a 64 over `row_count` rows of `row_bytes` bytes each, taken from a
// buffer whose rows are `row_pitch` apart. The pitch padding is not hashed: a
// staging buffer's alignment is not the content.
uint64_t MipContentHash(const void* rows, uint32_t row_count, uint32_t row_pitch,
                        uint32_t row_bytes);

// Byte comparison of one upload's rows against a kept staging copy, row by
// row, content bytes only. This is what turns a hash match into a safe reuse.
bool MipRowsMatch(const void* rows, uint32_t row_count, uint32_t row_pitch, uint32_t row_bytes,
                  const void* kept_rows, uint32_t kept_row_pitch);

// The cap the store trims to, read from `BLACKWALL_KEPT_MIPS_MB` by the caller
// and passed in as plain bytes here. The default stands in for a run that set
// no cap: 64 MiB of kept mips.
inline constexpr uint64_t kMipDedupDefaultCapBytes = 64ull * 1024ull * 1024ull;

// One kept mip. `retained` is the caller's own handle to the staging bytes
// (a mapped buffer and its offset, in the shim), released through the store's
// release callback when the entry leaves.
struct MipDedupEntry {
    uint64_t id = 0;
    MipContentKey key{};
    uint64_t bytes = 0;
    void* retained = nullptr;
    // Snapshot of the LRU stamp. The store keeps the live stamp atomically in
    // its own entry so a lookup under the shared lock can bump it, and the
    // release callback sees the latest stamp.
    uint64_t last_use = 0;
};

using MipDedupReleaseFn = std::function<void(const MipDedupEntry& entry)>;

class MipDedupStore {
public:
    struct Options {
        // The bytes the kept mips may hold together. Zero means unbounded,
        // which a run should not ask for; the default is the 64 MiB cap.
        uint64_t cap_bytes = kMipDedupDefaultCapBytes;
    };

    // Binds the cap, the optional F48 tracker and the release callback. The
    // entries already held keep their ids and their budget reservations.
    void Configure(const Options& options, VramBudgetTracker* budget = nullptr,
                   MipDedupReleaseFn release = nullptr);

    // The kept mip for `key`, or null. A hit bumps the entry's LRU stamp.
    //
    // Lifetime: the returned pointer points at the store's own entry, and the
    // `retained` handle it carries is owned by the store and handed to the
    // release callback when the entry leaves. The pointer and `retained` are
    // valid only until the next mutating call (Insert, Trim, CompactSlice,
    // Clear or Configure) and must not be dereferenced while a writer can run:
    // an eviction releases `retained` under the exclusive lock, so a reader
    // holding the pointer past that point reads a freed entry. Use LookupCopy
    // when another thread may mutate the store.
    const MipDedupEntry* Lookup(const MipContentKey& key);

    // The kept mip for `key`, copied out by value under the shared lock, or
    // false on a miss. A hit bumps the entry's LRU stamp and the copy carries
    // the stamp this lookup observed in `out.last_use`. The entry fields in
    // `out` stay valid after the lock is released, whatever a writer evicts
    // afterwards; `out.retained` is still the store-owned handle, so the caller
    // must not use it after the entry can have been evicted (a hit is only a
    // safe reuse while no writer can evict that id).
    bool LookupCopy(const MipContentKey& key, MipDedupEntry& out);

    // The callback `LookupCopyAnd` runs with the hit entry while the store's
    // shared lock is still held. It must not call back into the store.
    using RetainedCopyFn = std::function<void(const MipDedupEntry& entry)>;

    // Like `LookupCopy`, and additionally invokes `copy_retained` with the hit
    // entry while the shared lock is still held. That lets a caller copy data
    // owned by the `retained` handle (a shared-ownership wrapper, for example)
    // before an eviction can run the release callback, so the caller never
    // dereferences a store-owned pointer after the lock drops. The hit
    // accounting and LRU bump are the same as `LookupCopy`; on a miss `out` is
    // untouched and `copy_retained` is not called.
    bool LookupCopyAnd(const MipContentKey& key, MipDedupEntry& out,
                       const RetainedCopyFn& copy_retained);

    // Keeps one fresh upload. The LRU entries are trimmed until the new bytes
    // fit the cap, the budget tracker (when one is bound) is charged the
    // entry's bytes in `kCache` under the entry's id, and the evictions that
    // charging causes come back through the release callback. Answers false,
    // keeps nothing and counts a refusal when the tracker refuses the charge
    // and nothing it may evict frees enough.
    bool Insert(const MipContentKey& key, void* retained, uint64_t bytes);

    // Evicts least-recently-used entries until the held bytes are at or under
    // `target_bytes`. Answers how many entries left.
    size_t Trim(uint64_t target_bytes);

    // One bounded compaction step, meant for a background maintenance thread.
    // It evicts at most `max_entries` least-recently-used entries while the
    // held bytes are above `target_bytes`, and answers how far it got. A slice
    // with `max_entries == 0` does nothing and reports `more` from the current
    // size. `held_bytes` is read from the store's atomic kept-byte counter.
    struct CompactionSlice {
        size_t max_entries = 0;
        uint64_t target_bytes = 0;
    };
    struct CompactionSliceResult {
        bool ran = false;
        size_t entries_removed = 0;
        uint64_t bytes_removed = 0;
        uint64_t held_bytes = 0;
        bool more = false;
    };
    CompactionSliceResult CompactSlice(const CompactionSlice& slice);

    // Evicts everything, through the release callback.
    void Clear();

    uint64_t HeldBytes() const;

    size_t EntryCount() const;
    uint64_t CapBytes() const;
    struct Stats {
        uint64_t lookups = 0;
        uint64_t hits = 0;
        uint64_t inserts = 0;
        // Entries the cap or the budget evicted, and their bytes.
        uint64_t evicted = 0;
        uint64_t evicted_bytes = 0;
        // Inserts refused (the cap cannot fit the entry at all, or the budget
        // tracker refused and nothing evictable freed enough).
        uint64_t refused = 0;
        uint64_t trims = 0;
    };

    Stats GetStats() const;

private:
    // The map value: the public entry plus the live LRU stamp, atomic so a
    // Lookup under the shared lock can bump it without the exclusive lock.
    struct StoredEntry {
        MipDedupEntry entry{};
        std::atomic<uint64_t> last_use{0};
        StoredEntry() = default;
        StoredEntry(const StoredEntry&) = delete;
        StoredEntry& operator=(const StoredEntry&) = delete;
    };

    mutable std::shared_mutex mutex_;
    Options options_{};
    // id -> entry. The map's id order is not the LRU order; the stored entry's
    // atomic `last_use` is.
    std::map<uint64_t, StoredEntry> entries_;
    uint64_t next_id_ = 1;
    std::atomic<uint64_t> use_clock_{0};
    // Kept bytes and entry count, atomically tracked so HeldBytes() and
    // EntryCount() never need the exclusive lock.
    std::atomic<uint64_t> held_bytes_{0};
    std::atomic<uint64_t> entry_count_{0};
    VramBudgetTracker* budget_ = nullptr;
    MipDedupReleaseFn release_;
    std::atomic<uint64_t> lookups_{0};
    std::atomic<uint64_t> hits_{0};
    std::atomic<uint64_t> inserts_{0};
    std::atomic<uint64_t> evicted_{0};
    std::atomic<uint64_t> evicted_bytes_{0};
    std::atomic<uint64_t> refused_{0};
    std::atomic<uint64_t> trims_{0};

    // Removes an entry and releases its retained bytes. Caller holds the
    // exclusive lock.
    void DropEntry(uint64_t id);
    // The bytes held, read with the caller's lock already held.
    uint64_t HeldBytesLocked() const;
    // LRU-evicts until `HeldBytesLocked() + extra` fits the cap. Answers the
    // bytes freed. Caller holds the exclusive lock.
    uint64_t MakeRoomLocked(uint64_t extra);
    // The least-recently-used entry's id, or entries_.end() when empty.
    // Caller holds the exclusive lock.
    std::map<uint64_t, StoredEntry>::iterator OldestLocked();
};

// The switch and the cap, in the shim's style: the store is opt-in (class B,
// off by default) and the cap is what `BLACKWALL_KEPT_MIPS_MB` names.
//
//   BLACKWALL_KEPT_MIPS=1          keep uploaded mips and deduplicate against
//                                  them across frames
//   BLACKWALL_KEPT_MIPS_MB=<n>     the LRU trim cap, in MiB (default 64)
bool MipDedupSwitchIsOn(const char* value) noexcept;
uint64_t MipDedupCapFromValue(const char* value) noexcept;

}  // namespace blackwall::gpu
