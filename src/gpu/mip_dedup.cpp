// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/mip_dedup.h"

#include <algorithm>
#include <cstring>
#include <limits>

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
    std::lock_guard<std::mutex> lock(mutex_);
    options_ = options;
    budget_ = budget;
    release_ = std::move(release);
}

void MipDedupStore::DropEntry(uint64_t id) {
    const auto it = entries_.find(id);
    if (it == entries_.end()) {
        return;
    }
    const MipDedupEntry entry = it->second;
    entries_.erase(it);
    if (budget_ != nullptr) {
        budget_->Release(entry.id);
    }
    stats_.evicted += 1;
    stats_.evicted_bytes += entry.bytes;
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
        // Least recently used first: the smallest `last_use` stamp goes.
        auto oldest = entries_.begin();
        for (auto it = std::next(oldest); it != entries_.end(); ++it) {
            if (it->second.last_use < oldest->second.last_use) {
                oldest = it;
            }
        }
        const uint64_t bytes = oldest->second.bytes;
        DropEntry(oldest->first);
        freed += bytes;
    }
    return freed;
}

const MipDedupEntry* MipDedupStore::Lookup(const MipContentKey& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.lookups += 1;
    for (auto& [id, entry] : entries_) {
        (void)id;
        if (entry.key == key) {
            entry.last_use = ++use_clock_;
            stats_.hits += 1;
            return &entry;
        }
    }
    return nullptr;
}

bool MipDedupStore::Insert(const MipContentKey& key, void* retained, uint64_t bytes) {
    if (retained == nullptr || bytes == 0) {
        stats_.refused += 1;
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    // A key already kept is a hit the caller should have taken; keeping a
    // second copy of the same content would only spend the cap.
    for (auto& [id, entry] : entries_) {
        (void)id;
        if (entry.key == key) {
            entry.last_use = ++use_clock_;
            stats_.hits += 1;
            return false;
        }
    }
    if (options_.cap_bytes != 0 && bytes > options_.cap_bytes) {
        // One mip bigger than the whole cap can never fit; keep nothing.
        stats_.refused += 1;
        return false;
    }
    MakeRoomLocked(bytes);
    const uint64_t id = next_id_++;
    if (budget_ != nullptr) {
        const VramBudgetPlan plan = budget_->Reserve(VramBudgetClass::kCache, id, bytes);
        if (!plan.admit) {
            // The budget's own evictions are the caller's to act on when the
            // ids are foreign; ours were already dropped by the reserve plan.
            stats_.refused += 1;
            return false;
        }
        for (const VramEvictedReservation& evicted : plan.evicted) {
            if (entries_.count(evicted.id) != 0) {
                DropEntry(evicted.id);
            }
        }
    }
    MipDedupEntry entry;
    entry.id = id;
    entry.key = key;
    entry.bytes = bytes;
    entry.retained = retained;
    entry.last_use = ++use_clock_;
    entries_[id] = entry;
    stats_.inserts += 1;
    return true;
}

size_t MipDedupStore::Trim(uint64_t target_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.trims += 1;
    size_t dropped = 0;
    while (HeldBytesLocked() > target_bytes && !entries_.empty()) {
        auto oldest = entries_.begin();
        for (auto it = std::next(oldest); it != entries_.end(); ++it) {
            if (it->second.last_use < oldest->second.last_use) {
                oldest = it;
            }
        }
        DropEntry(oldest->first);
        ++dropped;
    }
    return dropped;
}

void MipDedupStore::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    while (!entries_.empty()) {
        DropEntry(entries_.begin()->first);
    }
}

uint64_t MipDedupStore::HeldBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return HeldBytesLocked();
}

uint64_t MipDedupStore::HeldBytesLocked() const {
    uint64_t held = 0;
    for (const auto& [id, entry] : entries_) {
        (void)id;
        held += entry.bytes;
    }
    return held;
}

size_t MipDedupStore::EntryCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

uint64_t MipDedupStore::CapBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return options_.cap_bytes;
}

MipDedupStore::Stats MipDedupStore::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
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
