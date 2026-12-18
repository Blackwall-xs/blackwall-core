// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#include "blackwall/kernel/virtual_query_cache.h"

#include <cstdint>

namespace blackwall {

namespace {

// Inclusive last byte of [base, base + size). `size` must be non-zero. When
// base + size would reach past 2^64 (which only an overflowing caller can
// supply) the range is clamped to end at UINTPTR_MAX, which is also the exact
// answer for a region that legitimately ends at 2^64.
uintptr_t LastByte(uintptr_t base, size_t size) noexcept {
    const uintptr_t span = static_cast<uintptr_t>(size - 1);
    return span > UINTPTR_MAX - base ? UINTPTR_MAX : base + span;
}

}  // namespace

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

    const size_t slot = FindSlot(address, backend, ctx);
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

    Insert(info, backend, ctx);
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

    // Inclusive bounds so an end at 2^64 stays representable: a slot or range
    // whose last byte is UINTPTR_MAX must still match.
    const uintptr_t last = LastByte(address, bytes);

    for (Slot& slot : slots_) {
        if (!slot.valid) {
            continue;
        }
        // Overlap test on inclusive bounds:
        // [slot.base, slot.last] intersects [address, last].
        const uintptr_t slot_base = slot.info.base_address;
        const uintptr_t slot_last =
            LastByte(slot_base, slot.info.region_size);
        if (address <= slot_last && slot_base <= last) {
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

size_t VirtualQueryRegionCache::FindSlot(uintptr_t address,
                                         VirtualQueryBackendFn backend,
                                         void* ctx) const noexcept {
    for (size_t i = 0; i < kCapacity; ++i) {
        const Slot& slot = slots_[i];
        if (!slot.valid) {
            continue;
        }
        // A slot answers only the backend and ctx that filled it.
        if (slot.backend != backend || slot.ctx != ctx) {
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

void VirtualQueryRegionCache::Insert(const VirtualRegionInfo& info,
                                     VirtualQueryBackendFn backend,
                                     void* ctx) noexcept {
    if (info.region_size == 0) {
        return;
    }
    // Overflow-safe: region_size - 1 <= UINTPTR_MAX - base_address means the
    // last byte is representable, including a region ending exactly at 2^64.
    if (static_cast<uintptr_t>(info.region_size - 1) >
        UINTPTR_MAX - info.base_address) {
        return;
    }

    for (Slot& slot : slots_) {
        if (!slot.valid) {
            slot.valid = true;
            slot.backend = backend;
            slot.ctx = ctx;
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
    slots_[evict].backend = backend;
    slots_[evict].ctx = ctx;
    slots_[evict].info = info;
    Touch(slots_[evict]);
}

}  // namespace blackwall
