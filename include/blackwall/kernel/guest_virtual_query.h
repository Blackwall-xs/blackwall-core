// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>

#include "blackwall/core/status.h"
#include "blackwall/kernel/virtual_query_cache.h"

namespace blackwall {

// Issue #697: the call-site wiring of VirtualQueryRegionCache.
//
// The cache itself (virtual_query_cache.h) is caller-locked on purpose: a
// query and the invalidation that has to follow it must run under one lock, or
// on one thread. This module owns that lock for the call sites the runner
// wires: the guest memory query behind XMemVirtualQuery, and the VEH
// permission queries in console_insn.cpp.
//
// Invalidation is the documented permission epoch, one counter per process.
// Every map, unmap and protection change path the guest memory layer owns
// bumps it; both caches compare the epoch under their own lock (or on their
// own thread) on every query and drop every slot when it moved, so a cached
// answer never outlives the mapping change that reshaped its range.
//
// The epoch is process-wide, not module-local, because blackwall_core is a
// static library linked into the runner executable and every shim DLL: an
// in-module counter would let the runner's VirtualProtect hook bump one epoch
// while the shim's cache watched another. The counter therefore lives in one
// named page keyed by the process id, the same pattern the low-4 GiB cushion
// uses.

// The permission epoch every map, unmap and protection path bumps. Starts at
// 1 and never returns to 0.
uint64_t GuestPermissionEpoch() noexcept;

// Bumps the permission epoch. Called by the memory layer's invalidation choke
// point (console_insn::InvalidatePermissionCache) on every path that reshapes
// the address space.
void BumpGuestPermissionEpoch() noexcept;

// One VirtualQueryRegionCache behind a mutex, plus the epoch check.
//
// The mutex covers the epoch comparison, the query and any invalidation, so a
// query is ordered against an invalidation that follows it. Slots are keyed by
// the backend and by the address space (the backend's ctx pointer), so one
// cache shared by several address spaces never answers one with another's
// region.
//
// Invariant: the cache holds answers from the current permission epoch only. A
// query that observes a new epoch calls InvalidateAll under the same lock
// before it reaches the backend.
class LockedVirtualQueryCache {
public:
    explicit LockedVirtualQueryCache(VirtualQueryBackendFn backend) noexcept;

    LockedVirtualQueryCache(const LockedVirtualQueryCache&) = delete;
    LockedVirtualQueryCache& operator=(const LockedVirtualQueryCache&) = delete;

    // Answers `address` in `address_space`. `*out_cache_hit`, when non-null,
    // reports whether a cached slot answered. Returns InvalidArgument for a
    // null out_info or a cache constructed with a null backend.
    Status Query(void* address_space, uintptr_t address, VirtualRegionInfo* out_info,
                 bool* out_cache_hit = nullptr);

    // Drops every slot overlapping [address, address + bytes). For an in-module
    // caller that knows the range it just reshaped; the epoch covers the
    // cross-module paths.
    void InvalidateRange(uintptr_t address, size_t bytes) noexcept;

    // Drops every slot and records the current epoch.
    void InvalidateAll() noexcept;

    // Cache counters under the lock.
    VirtualQueryCacheStats Stats() const noexcept;

    // The epoch the cache was last synchronised to; 0 before the first query.
    uint64_t Epoch() const noexcept;

private:
    void SyncEpochLocked(uint64_t epoch) noexcept;

    mutable std::mutex mutex_;
    VirtualQueryRegionCache cache_;
    VirtualQueryBackendFn backend_ = nullptr;
    uint64_t epoch_ = 0;
};

// Process-wide counters for the guest address-space cache. The permission
// epoch moves on every map, unmap and protection change; a cache miss is one
// backend call, counted where the host query actually runs.
struct GuestRegionQueryCounters {
    uint64_t epoch = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t backend_calls = 0;
};

// Queries the region `address` falls in for one address space. On Windows the
// address space is the host process handle, null meaning the current process;
// the handle is the cache ctx, so one cache serves several address spaces
// without mixing answers. Returns the host answer, StatusCode::InvalidArgument
// for a null out_info, or the backend's failure when the host has no answer.
Status QueryGuestAddressSpace(void* address_space, uintptr_t address,
                              VirtualRegionInfo* out_info, bool* out_cache_hit = nullptr);

// Snapshot of the process-wide guest address-space counters.
GuestRegionQueryCounters GuestAddressSpaceQueryCounters() noexcept;

}  // namespace blackwall
