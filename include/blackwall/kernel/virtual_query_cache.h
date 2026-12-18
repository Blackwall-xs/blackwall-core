// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "blackwall/core/status.h"

namespace blackwall {

// One region answer, as a host region query (e.g. VirtualQuery) reports it.
// Intentionally portable: no <windows.h> is required to include this header.
struct VirtualRegionInfo {
    uintptr_t base_address = 0;
    size_t region_size = 0;
    uint32_t state = 0;
    uint32_t protect = 0;
    uint32_t type = 0;
    uintptr_t allocation_base = 0;
    uint32_t allocation_protect = 0;
    // The host MBI's PartitionId (0 on a client host). Carried so the XMem
    // query answer keeps the field the pre-cache memcpy copied.
    uint16_t partition_id = 0;
};

// Backend invoked on a cache miss. Returns Status::Ok() and fills *out_info
// when the address resolves to a region.
using VirtualQueryBackendFn = Status (*)(void* ctx, uintptr_t address,
                                         VirtualRegionInfo* out_info);

// Aggregate counters for the region cache.
struct VirtualQueryCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t evictions = 0;
    uint64_t invalidations = 0;
};

// Bounded 16-slot cache of host region-query answers.
//
// A miss calls the backend once and caches the region the address falls in.
// Each slot records the backend function and the `ctx` pointer that produced
// it. A hit requires the same backend and the same `ctx` as the
// query, so a cache shared by two backends or two address spaces never answers
// one with the other's region. Hits avoid the kernel round-trip. Slots are
// ordered by recency (a monotonically increasing counter assigned on every hit
// and insert), so the least-recently-used slot is evicted when the cache is
// full. Every address comparison is overflow-safe and treats the address space
// as inclusive: a region or range whose last byte is UINTPTR_MAX (an end at
// 2^64) is represented without wrapping.
//
// Thread safety: the cache is not internally synchronized. The caller owns the
// lock, or uses one cache per thread. Every member, including Query, the two
// invalidators and Stats, must be called under that same lock or on that same
// thread. The cache takes no internal lock because the query paths it serves
// already hold their own lock or thread-local state, and a caller that performs
// a query followed by an invalidation needs both under the same lock to be
// ordered; an internal lock could not provide that.
class VirtualQueryRegionCache {
public:
    static constexpr size_t kCapacity = 16;

    VirtualQueryRegionCache() = default;

    // Answers `address` from the cache when possible, otherwise through
    // `backend`. A cached slot matches only when it was filled by the same
    // `backend` function and the same `ctx` pointer. Rejects a null `out_info`
    // or a null `backend` with StatusCode::InvalidArgument. On success
    // `*out_info` holds the region and `*out_cache_hit` (when non-null) reports
    // whether the answer was cached.
    Status Query(uintptr_t address, VirtualQueryBackendFn backend, void* ctx,
                 VirtualRegionInfo* out_info, bool* out_cache_hit = nullptr);

    // Drops every cached slot overlapping [address, address + bytes), whatever
    // backend or ctx filled it. A zero `bytes` is a no-op. The range end is an
    // inclusive last byte clamped at UINTPTR_MAX, so a caller-supplied size can
    // never wrap the address space and a range ending at 2^64 still matches a
    // slot whose last byte is UINTPTR_MAX. Increments stats_.invalidations once
    // per call.
    void InvalidateRange(uintptr_t address, size_t bytes) noexcept;

    // Drops every cached slot. Increments stats_.invalidations once.
    void InvalidateAll() noexcept;

    VirtualQueryCacheStats Stats() const noexcept { return stats_; }

private:
    struct Slot {
        bool valid = false;
        uint64_t recency = 0;
        VirtualQueryBackendFn backend = nullptr;
        void* ctx = nullptr;
        VirtualRegionInfo info{};
    };

    // Returns the index of a valid slot filled by `backend` and `ctx` and
    // containing `address`, or kCapacity.
    size_t FindSlot(uintptr_t address, VirtualQueryBackendFn backend,
                    void* ctx) const noexcept;
    // Returns the index of the valid slot with the smallest recency, or
    // kCapacity when no slot is valid.
    size_t PickEvictSlot() const noexcept;
    // Marks `slot` as most-recently-used.
    void Touch(Slot& slot) noexcept;
    // Inserts `info` for `backend` and `ctx`, reusing a free slot or evicting
    // the LRU slot.
    void Insert(const VirtualRegionInfo& info, VirtualQueryBackendFn backend,
                void* ctx) noexcept;

    std::array<Slot, kCapacity> slots_{};
    uint64_t next_recency_ = 1;
    VirtualQueryCacheStats stats_{};
};

}  // namespace blackwall
