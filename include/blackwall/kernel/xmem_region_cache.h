// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace blackwall {

// One committed-region answer, as the host's region query reports it.
struct XMemRegionInfo {
    uintptr_t base = 0;
    uintptr_t end = 0;  // exclusive
    bool committed = false;
    bool readable = false;
    bool writable = false;

    bool Contains(uintptr_t va) const noexcept { return va >= base && va < end; }
};

// Issue #404: a bounded thread-local cache of committed-region answers.
//
// The VEH emulator asks whether an address is committed, readable or writable
// on hot paths, and each miss is a kernel `VirtualQuery` that takes the
// process's VAD lock. The F75 cache held one region per thread; a thread that
// alternates between two or more regions paid a query every line. This cache
// keeps a fixed 16 slots per thread, keyed by the global permission epoch, so
// the common case is a bounded linear scan over at most 16 small records and no
// kernel round-trip. Any root or mapping change bumps the epoch, and a lookup
// with a different epoch drops the whole cache; the slot count never grows.
class XMemCommittedRegionCache {
public:
    static constexpr size_t kSlots = 16;

    XMemCommittedRegionCache() = default;

    // Finds the cached region holding `va` for `epoch`. A different epoch
    // clears the cache first, so stale answers never outlive an invalidation.
    bool Lookup(uintptr_t va, uint64_t epoch, XMemRegionInfo& out) noexcept {
        if (epoch == 0) {
            return false;
        }
        if (epoch != epoch_) {
            Reset(epoch);
            return false;
        }
        for (size_t i = 0; i < filled_; ++i) {
            if (slots_[i].valid && slots_[i].region.Contains(va)) {
                out = slots_[i].region;
                return true;
            }
        }
        return false;
    }

    // Stores one region for `epoch`. Past 16 slots the oldest slot is replaced,
    // so the cache stays bounded whatever the workload does.
    void Store(uint64_t epoch, const XMemRegionInfo& region) noexcept {
        if (epoch == 0) {
            return;
        }
        if (epoch != epoch_) {
            Reset(epoch);
        }
        if (filled_ < kSlots) {
            slots_[filled_].region = region;
            slots_[filled_].valid = true;
            ++filled_;
            next_replace_ = filled_ % kSlots;
            return;
        }
        slots_[next_replace_].region = region;
        slots_[next_replace_].valid = true;
        next_replace_ = (next_replace_ + 1) % kSlots;
    }

    // Drops every cached slot. The next lookup with any epoch starts empty.
    void Invalidate() noexcept {
        for (Slot& slot : slots_) {
            slot = Slot{};
        }
        filled_ = 0;
        next_replace_ = 0;
        epoch_ = 0;
    }

    // Drops the slots only when `epoch` names a new permission generation.
    void InvalidateIfStale(uint64_t epoch) noexcept {
        if (epoch != epoch_) {
            Reset(epoch);
        }
    }

    uint64_t Epoch() const noexcept { return epoch_; }
    size_t Size() const noexcept { return filled_; }

private:
    struct Slot {
        XMemRegionInfo region{};
        bool valid = false;
    };

    void Reset(uint64_t epoch) noexcept {
        for (Slot& slot : slots_) {
            slot = Slot{};
        }
        filled_ = 0;
        next_replace_ = 0;
        epoch_ = epoch;
    }

    std::array<Slot, kSlots> slots_{};
    size_t filled_ = 0;
    size_t next_replace_ = 0;
    uint64_t epoch_ = 0;
};

}  // namespace blackwall
