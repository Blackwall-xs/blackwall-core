// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/mip_dedup.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <utility>

namespace blackwall::gpu {

uint64_t MipContentHash(const void* rows, uint32_t row_count, uint32_t row_pitch,
                        uint32_t row_bytes) {
    if (rows == nullptr || row_count == 0 || row_bytes == 0) {
        return 0;
    }
    // FNV-1a 64, over the content bytes of each row in turn. The pitch padding
    // is skipped: it is the staging buffer's alignment, not the content.
    const uint8_t* base = static_cast<const uint8_t*>(rows);
    uint64_t hash = 1469598103934665603ull;
    for (uint32_t row = 0; row < row_count; ++row) {
        const uint8_t* bytes = base + static_cast<size_t>(row) * row_pitch;
        for (uint32_t i = 0; i < row_bytes; ++i) {
            hash ^= bytes[i];
            hash *= 1099511628211ull;
        }
    }
    return hash;
}

bool MipRowsMatch(const void* rows, uint32_t row_count, uint32_t row_pitch, uint32_t row_bytes,
                  const void* kept_rows, uint32_t kept_row_pitch) {
    if (rows == nullptr || kept_rows == nullptr || row_count == 0 || row_bytes == 0) {
        return false;
    }
    const uint8_t* mine = static_cast<const uint8_t*>(rows);
    const uint8_t* kept = static_cast<const uint8_t*>(kept_rows);
    for (uint32_t row = 0; row < row_count; ++row) {
        const uint8_t* a = mine + static_cast<size_t>(row) * row_pitch;
        const uint8_t* b = kept + static_cast<size_t>(row) * kept_row_pitch;
        if (std::memcmp(a, b, row_bytes) != 0) {
            return false;
        }
    }
    return true;
}

void MipDedupStore::Configure(const Options& options, VramBudgetTracker* budget,
                              MipDedupReleaseFn release) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    options_ = options;
    budget_ = budget;
    release_ = std::move(release);
}

std::map<uint64_t, MipDedupStore::StoredEntry>::iterator MipDedupStore::OldestLocked() {
    auto oldest = entries_.begin();
    if (oldest == entries_.end()) {
        return oldest;
    }
    uint64_t oldest_stamp = oldest->second.last_use.load(std::memory_order_relaxed);
    for (auto it = std::next(oldest); it != entries_.end(); ++it) {
        const uint64_t stamp = it->second.last_use.load(std::memory_order_relaxed);
        if (stamp < oldest_stamp) {
            oldest = it;
            oldest_stamp = stamp;
        }
    }
    return oldest;
}

void MipDedupStore::DropEntry(uint64_t id) {
    const auto it = entries_.find(id);
    if (it == entries_.end()) {
        return;
    }
    MipDedupEntry entry = it->second.entry;
    entry.last_use = it->second.last_use.load(std::memory_order_relaxed);
    const uint64_t bytes = entry.bytes;
    entries_.erase(it);
    entry_count_.fetch_sub(1, std::memory_order_acq_rel);
    held_bytes_.fetch_sub(bytes, std::memory_order_acq_rel);
    if (budget_ != nullptr) {
        budget_->Release(entry.id);
    }
    evicted_.fetch_add(1, std::memory_order_relaxed);
    evicted_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    if (release_) {
        release_(entry);
    }
}

uint64_t MipDedupStore::MakeRoomLocked(uint64_t extra) {
    const uint64_t cap = options_.cap_bytes;
    if (cap == 0) {
        return 0;
    }
    uint64_t freed = 0;
    while (!entries_.empty() && HeldBytesLocked() + extra > cap) {
        const auto oldest = OldestLocked();
        const uint64_t id = oldest->first;
        const uint64_t bytes = oldest->second.entry.bytes;
        DropEntry(id);
        freed += bytes;
    }
    return freed;
}

const MipDedupEntry* MipDedupStore::Lookup(const MipContentKey& key) {
    // Shared side: several readers search and bump their hit's LRU stamp
    // without blocking one another. The stamp is atomic in the stored entry.
    std::shared_lock<std::shared_mutex> lock(mutex_);
    lookups_.fetch_add(1, std::memory_order_relaxed);
    for (auto& [id, stored] : entries_) {
        (void)id;
        if (stored.entry.key == key) {
            stored.last_use.store(
                use_clock_.fetch_add(1, std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
            hits_.fetch_add(1, std::memory_order_relaxed);
            return &stored.entry;
        }
    }
    return nullptr;
}

bool MipDedupStore::LookupCopy(const MipContentKey& key, MipDedupEntry& out) {
    return LookupCopyAnd(key, out, RetainedCopyFn{});
}

bool MipDedupStore::LookupCopyAnd(const MipContentKey& key, MipDedupEntry& out,
                                  const RetainedCopyFn& copy_retained) {
    // The copy, and any consumer copy of the retained payload, are taken while
    // the shared lock is held, so they name an entry that still exists and
    // cannot be torn or released by a concurrent writer. Once the lock is
    // released the copy's fields stay the caller's own.
    std::shared_lock<std::shared_mutex> lock(mutex_);
    lookups_.fetch_add(1, std::memory_order_relaxed);
    for (auto& [id, stored] : entries_) {
        (void)id;
        if (stored.entry.key == key) {
            const uint64_t stamp =
                use_clock_.fetch_add(1, std::memory_order_relaxed) + 1;
            stored.last_use.store(stamp, std::memory_order_relaxed);
            hits_.fetch_add(1, std::memory_order_relaxed);
            out = stored.entry;
            out.last_use = stamp;
            if (copy_retained) {
                copy_retained(out);
            }
            return true;
        }
    }
    return false;
}

bool MipDedupStore::Insert(const MipContentKey& key, void* retained, uint64_t bytes) {
    if (retained == nullptr || bytes == 0) {
        refused_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    std::unique_lock<std::shared_mutex> lock(mutex_);
    // A key already kept is a hit the caller should have taken; keeping a
    // second copy of the same content would only spend the cap.
    for (auto& [id, stored] : entries_) {
        (void)id;
        if (stored.entry.key == key) {
            stored.last_use.store(
                use_clock_.fetch_add(1, std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
            hits_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    if (options_.cap_bytes != 0 && bytes > options_.cap_bytes) {
        // One mip bigger than the whole cap can never fit; keep nothing.
        refused_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    MakeRoomLocked(bytes);
    const uint64_t id = next_id_++;
    if (budget_ != nullptr) {
        const VramBudgetPlan plan = budget_->Reserve(VramBudgetClass::kCache, id, bytes);
        if (!plan.admit) {
            // The budget's own evictions are the caller's to act on when the
            // ids are foreign; ours were already dropped by the reserve plan.
            refused_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        for (const VramEvictedReservation& evicted : plan.evicted) {
            if (entries_.count(evicted.id) != 0) {
                DropEntry(evicted.id);
            }
        }
    }
    const uint64_t stamp = use_clock_.fetch_add(1, std::memory_order_relaxed) + 1;
    auto [it, inserted] = entries_.try_emplace(id);
    (void)inserted;
    StoredEntry& slot = it->second;
    slot.entry.id = id;
    slot.entry.key = key;
    slot.entry.bytes = bytes;
    slot.entry.retained = retained;
    slot.entry.last_use = stamp;
    slot.last_use.store(stamp, std::memory_order_relaxed);
    entry_count_.fetch_add(1, std::memory_order_acq_rel);
    held_bytes_.fetch_add(bytes, std::memory_order_acq_rel);
    inserts_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

size_t MipDedupStore::Trim(uint64_t target_bytes) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    trims_.fetch_add(1, std::memory_order_relaxed);
    size_t dropped = 0;
    while (HeldBytesLocked() > target_bytes && !entries_.empty()) {
        const auto oldest = OldestLocked();
        const uint64_t id = oldest->first;
        DropEntry(id);
        ++dropped;
    }
    return dropped;
}

MipDedupStore::CompactionSliceResult MipDedupStore::CompactSlice(const CompactionSlice& slice) {
    CompactionSliceResult result;
    std::unique_lock<std::shared_mutex> lock(mutex_);
    trims_.fetch_add(1, std::memory_order_relaxed);
    result.held_bytes = HeldBytesLocked();
    if (slice.max_entries == 0) {
        result.more = result.held_bytes > slice.target_bytes && !entries_.empty();
        return result;
    }
    result.ran = true;
    // Evict at most `max_entries` least-recently-used entries above the target,
    // so one maintenance slice has a bounded cost whatever the store holds.
    while (result.entries_removed < slice.max_entries &&
           HeldBytesLocked() > slice.target_bytes && !entries_.empty()) {
        const auto oldest = OldestLocked();
        const uint64_t id = oldest->first;
        const uint64_t bytes = oldest->second.entry.bytes;
        DropEntry(id);
        result.entries_removed += 1;
        result.bytes_removed += bytes;
    }
    result.held_bytes = HeldBytesLocked();
    result.more = result.held_bytes > slice.target_bytes && !entries_.empty();
    return result;
}

void MipDedupStore::Clear() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    while (!entries_.empty()) {
        DropEntry(entries_.begin()->first);
    }
}

uint64_t MipDedupStore::HeldBytes() const {
    return held_bytes_.load(std::memory_order_acquire);
}

uint64_t MipDedupStore::HeldBytesLocked() const {
    return held_bytes_.load(std::memory_order_relaxed);
}

size_t MipDedupStore::EntryCount() const {
    return static_cast<size_t>(entry_count_.load(std::memory_order_acquire));
}

uint64_t MipDedupStore::CapBytes() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return options_.cap_bytes;
}

MipDedupStore::Stats MipDedupStore::GetStats() const {
    Stats stats;
    stats.lookups = lookups_.load(std::memory_order_relaxed);
    stats.hits = hits_.load(std::memory_order_relaxed);
    stats.inserts = inserts_.load(std::memory_order_relaxed);
    stats.evicted = evicted_.load(std::memory_order_relaxed);
    stats.evicted_bytes = evicted_bytes_.load(std::memory_order_relaxed);
    stats.refused = refused_.load(std::memory_order_relaxed);
    stats.trims = trims_.load(std::memory_order_relaxed);
    return stats;
}

bool MipDedupSwitchIsOn(const char* value) noexcept {
    return value != nullptr && value[0] == '1';
}

uint64_t MipDedupCapFromValue(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0') {
        return kMipDedupDefaultCapBytes;
    }
    // Plain digits only, in MiB; anything else falls back to the default.
    uint64_t mib = 0;
    for (const char* digit = value; *digit != '\0'; ++digit) {
        if (*digit < '0' || *digit > '9') {
            return kMipDedupDefaultCapBytes;
        }
        const uint64_t digit_value = static_cast<uint64_t>(*digit - '0');
        if (mib > (std::numeric_limits<uint64_t>::max() / 10) - digit_value) {
            return kMipDedupDefaultCapBytes;
        }
        mib = mib * 10 + digit_value;
    }
    if (mib == 0) {
        return kMipDedupDefaultCapBytes;
    }
    const uint64_t bytes = mib * 1024ull * 1024ull;
    // Overflow of the MiB-to-bytes multiply falls back to the default too.
    if (bytes / (1024ull * 1024ull) != mib) {
        return kMipDedupDefaultCapBytes;
    }
    return bytes;
}

}  // namespace blackwall::gpu
