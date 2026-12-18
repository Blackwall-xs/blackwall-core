// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#include "blackwall/kernel/virtual_query_cache.h"

#include <cstdint>

namespace blackwall {

Status VirtualQueryRegionCache::Query(uintptr_t address,
                                      VirtualQueryBackendFn backend,
                                      void* ctx, VirtualRegionInfo* out_info,
                                      bool* out_cache_hit) {
    if (out_info == nullptr) {
        return Status::Error(StatusCode::InvalidArgument,
                             "VirtualQueryRegionCache::Query: out_info is null");
    }
    if (backend == nullptr) {
        return Status::Error(StatusCode::InvalidArgument,
                             "VirtualQueryRegionCache::Query: backend is null");
    }

    const size_t slot = FindSlot(address);
    if (slot != kCapacity) {
        Slot& hit = slots_[slot];
        Touch(hit);
        *out_info = hit.info;
        ++stats_.hits;
        if (out_cache_hit != nullptr) {
            *out_cache_hit = true;
        }
        return Status::Ok();
    }

    ++stats_.misses;

    VirtualRegionInfo info{};
    const Status status = backend(ctx, address, &info);
    if (!status.ok()) {
        return status;
    }

    Insert(info);
    *out_info = info;
    if (out_cache_hit != nullptr) {
        *out_cache_hit = false;
    }
    return Status::Ok();
}

void VirtualQueryRegionCache::InvalidateRange(uintptr_t address,
                                              size_t bytes) noexcept {
    if (bytes == 0) {
        ++stats_.invalidations;
        return;
    }

    // Clamp the exclusive end at UINTPTR_MAX so a caller-supplied size can
    // never wrap the address space.
    const uintptr_t end =
        (bytes - 1 > UINTPTR_MAX - address) ? UINTPTR_MAX : address + bytes;

    for (Slot& slot : slots_) {
        if (!slot.valid) {
            continue;
        }
        // Overlap test: [slot.base, slot.base + slot.size) ∩ [address, end)
        const uintptr_t slot_end =
            (slot.info.region_size - 1 > UINTPTR_MAX - slot.info.base_address)
                ? UINTPTR_MAX
                : slot.info.base_address + slot.info.region_size;
        if (address < slot_end && slot.info.base_address < end) {
            slot = Slot{};
        }
    }

    ++stats_.invalidations;
}

void VirtualQueryRegionCache::InvalidateAll() noexcept {
    for (Slot& slot : slots_) {
        slot = Slot{};
    }
    ++stats_.invalidations;
}

size_t VirtualQueryRegionCache::FindSlot(uintptr_t address) const noexcept {
    for (size_t i = 0; i < kCapacity; ++i) {
        const Slot& slot = slots_[i];
        if (!slot.valid) {
            continue;
        }
        // Overflow-safe containment: (address - base) < region_size.
        if (address >= slot.info.base_address &&
            (address - slot.info.base_address) < slot.info.region_size) {
            return i;
        }
    }
    return kCapacity;
}

size_t VirtualQueryRegionCache::PickEvictSlot() const noexcept {
    size_t best = kCapacity;
    uint64_t best_recency = 0;
    for (size_t i = 0; i < kCapacity; ++i) {
        if (!slots_[i].valid) {
            continue;
        }
        if (best == kCapacity || slots_[i].recency < best_recency) {
            best = i;
            best_recency = slots_[i].recency;
        }
    }
    return best;
}

void VirtualQueryRegionCache::Touch(Slot& slot) noexcept {
    slot.recency = next_recency_++;
}

void VirtualQueryRegionCache::Insert(const VirtualRegionInfo& info) noexcept {
    if (info.region_size == 0) {
        return;
    }
    // Overflow-safe: region_size - 1 <= UINTPTR_MAX - base_address means
    // base_address + region_size cannot wrap.
    if (info.region_size - 1 > UINTPTR_MAX - info.base_address) {
        return;
    }

    for (Slot& slot : slots_) {
        if (!slot.valid) {
            slot.valid = true;
            slot.info = info;
            Touch(slot);
            return;
        }
    }

    const size_t evict = PickEvictSlot();
    if (evict == kCapacity) {
        return;
    }
    ++stats_.evictions;
    slots_[evict].valid = true;
    slots_[evict].info = info;
    Touch(slots_[evict]);
}

}  // namespace blackwall
