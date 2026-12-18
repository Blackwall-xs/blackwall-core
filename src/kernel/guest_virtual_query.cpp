// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#include "blackwall/kernel/guest_virtual_query.h"

#include <atomic>
#include <string>

#include "blackwall/core/memory_hotspots.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall {
namespace {

enum class SharedCounter : uint32_t {
    Hits = 0,
    Misses = 1,
    BackendCalls = 2,
};

#if defined(_WIN32)

// One page, mapped by every module of the process (blackwall_core is a static
// library linked into the runner and into each shim DLL), holding the
// permission epoch and the guest address-space counters. The name carries the
// process id, so the page belongs to this process alone.
struct SharedQueryState {
    volatile LONG64 epoch;
    volatile LONG64 hits;
    volatile LONG64 misses;
    volatile LONG64 backend_calls;
};

SharedQueryState* SharedQueryStatePage() noexcept {
    static SharedQueryState* page = []() -> SharedQueryState* {
        const std::wstring name = std::wstring(L"Local\\BlackwallGuestRegionQuery-") +
                                  std::to_wstring(GetCurrentProcessId());
        SharedQueryState* mapped = nullptr;
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedQueryState), name.c_str());
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                       sizeof(SharedQueryState));
            if (view != nullptr) {
                mapped = static_cast<SharedQueryState*>(view);
            }
            // The handle is deliberately kept open for the life of the process:
            // the page has to outlive every other module that maps it.
        }
        if (mapped != nullptr) {
            InterlockedCompareExchange64(&mapped->epoch, 1, 0);
            return mapped;
        }
        // A host that refused the mapping still keeps a module-local page, so
        // the epoch and the counters stay consistent inside this module.
        static SharedQueryState local{};
        InterlockedCompareExchange64(&local.epoch, 1, 0);
        return &local;
    }();
    return page;
}

volatile LONG64* CounterField(SharedQueryState* state, SharedCounter which) noexcept {
    switch (which) {
        case SharedCounter::Hits:
            return &state->hits;
        case SharedCounter::Misses:
            return &state->misses;
        case SharedCounter::BackendCalls:
            return &state->backend_calls;
    }
    return nullptr;
}

uint64_t LoadEpoch() noexcept {
    return static_cast<uint64_t>(
        InterlockedCompareExchange64(&SharedQueryStatePage()->epoch, 0, 0));
}

void IncrementEpoch() noexcept {
    InterlockedIncrement64(&SharedQueryStatePage()->epoch);
}

void IncrementCounter(SharedCounter which) noexcept {
    volatile LONG64* field = CounterField(SharedQueryStatePage(), which);
    if (field != nullptr) {
        InterlockedIncrement64(field);
    }
}

uint64_t LoadCounter(SharedCounter which) noexcept {
    volatile LONG64* field = CounterField(SharedQueryStatePage(), which);
    if (field == nullptr) {
        return 0;
    }
    return static_cast<uint64_t>(InterlockedCompareExchange64(field, 0, 0));
}

#else

// One module per process outside Windows, so plain atomics carry the epoch and
// the counters.
std::atomic<uint64_t> g_epoch{1};
std::atomic<uint64_t> g_hits{0};
std::atomic<uint64_t> g_misses{0};
std::atomic<uint64_t> g_backend_calls{0};

uint64_t LoadEpoch() noexcept {
    return g_epoch.load(std::memory_order_acquire);
}

void IncrementEpoch() noexcept {
    g_epoch.fetch_add(1, std::memory_order_acq_rel);
}

void IncrementCounter(SharedCounter which) noexcept {
    switch (which) {
        case SharedCounter::Hits:
            g_hits.fetch_add(1, std::memory_order_relaxed);
            return;
        case SharedCounter::Misses:
            g_misses.fetch_add(1, std::memory_order_relaxed);
            return;
        case SharedCounter::BackendCalls:
            g_backend_calls.fetch_add(1, std::memory_order_relaxed);
            return;
    }
}

uint64_t LoadCounter(SharedCounter which) noexcept {
    switch (which) {
        case SharedCounter::Hits:
            return g_hits.load(std::memory_order_relaxed);
        case SharedCounter::Misses:
            return g_misses.load(std::memory_order_relaxed);
        case SharedCounter::BackendCalls:
            return g_backend_calls.load(std::memory_order_relaxed);
    }
    return 0;
}

#endif

#if defined(_WIN32)

// The host region query the guest address-space cache sits in front of. `ctx`
// is the address space handle; null names the current process.
Status HostAddressSpaceBackend(void* ctx, uintptr_t address, VirtualRegionInfo* out_info) {
    IncrementCounter(SharedCounter::BackendCalls);
    const HANDLE process = ctx != nullptr ? static_cast<HANDLE>(ctx) : GetCurrentProcess();
    MEMORY_BASIC_INFORMATION mbi{};
    {
        MemoryStallTimer timer(MemoryStallKind::VirtualQuery);
        if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(address), &mbi, sizeof(mbi)) == 0) {
            return Status::Error(StatusCode::NotFound, "VirtualQueryEx found no region");
        }
    }
    out_info->base_address = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    out_info->region_size = static_cast<size_t>(mbi.RegionSize);
    out_info->state = mbi.State;
    out_info->protect = mbi.Protect;
    out_info->type = mbi.Type;
    out_info->allocation_base = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
    out_info->allocation_protect = mbi.AllocationProtect;
    out_info->partition_id = mbi.PartitionId;
    return Status::Ok();
}

#else

Status HostAddressSpaceBackend(void* /*ctx*/, uintptr_t /*address*/,
                               VirtualRegionInfo* /*out_info*/) {
    return Status::Error(StatusCode::NotImplemented,
                         "The host region query needs Windows");
}

#endif

LockedVirtualQueryCache& GuestAddressSpaceCache() {
    static LockedVirtualQueryCache cache(&HostAddressSpaceBackend);
    return cache;
}

}  // namespace

uint64_t GuestPermissionEpoch() noexcept {
    return LoadEpoch();
}

void BumpGuestPermissionEpoch() noexcept {
    IncrementEpoch();
}

LockedVirtualQueryCache::LockedVirtualQueryCache(VirtualQueryBackendFn backend) noexcept
    : backend_(backend) {}

void LockedVirtualQueryCache::SyncEpochLocked(uint64_t epoch) noexcept {
    if (epoch_ == 0) {
        epoch_ = epoch;
        return;
    }
    if (epoch != epoch_) {
        cache_.InvalidateAll();
        epoch_ = epoch;
    }
}

Status LockedVirtualQueryCache::Query(void* address_space, uintptr_t address,
                                      VirtualRegionInfo* out_info, bool* out_cache_hit) {
    if (out_info == nullptr) {
        return Status::Error(StatusCode::InvalidArgument,
                             "LockedVirtualQueryCache::Query: out_info is null");
    }
    if (backend_ == nullptr) {
        return Status::Error(StatusCode::InvalidArgument,
                             "LockedVirtualQueryCache::Query: backend is null");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    SyncEpochLocked(GuestPermissionEpoch());
    return cache_.Query(address, backend_, address_space, out_info, out_cache_hit);
}

void LockedVirtualQueryCache::InvalidateRange(uintptr_t address, size_t bytes) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.InvalidateRange(address, bytes);
}

void LockedVirtualQueryCache::InvalidateAll() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.InvalidateAll();
    const uint64_t epoch = GuestPermissionEpoch();
    if (epoch != 0) {
        epoch_ = epoch;
    }
}

VirtualQueryCacheStats LockedVirtualQueryCache::Stats() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return cache_.Stats();
}

uint64_t LockedVirtualQueryCache::Epoch() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return epoch_;
}

Status QueryGuestAddressSpace(void* address_space, uintptr_t address,
                              VirtualRegionInfo* out_info, bool* out_cache_hit) {
    bool hit = false;
    const Status status =
        GuestAddressSpaceCache().Query(address_space, address, out_info, &hit);
    if (status.ok()) {
        IncrementCounter(hit ? SharedCounter::Hits : SharedCounter::Misses);
    }
    if (out_cache_hit != nullptr) {
        *out_cache_hit = hit;
    }
    return status;
}

GuestRegionQueryCounters GuestAddressSpaceQueryCounters() noexcept {
    GuestRegionQueryCounters counters;
    counters.epoch = LoadEpoch();
    counters.hits = LoadCounter(SharedCounter::Hits);
    counters.misses = LoadCounter(SharedCounter::Misses);
    counters.backend_calls = LoadCounter(SharedCounter::BackendCalls);
    return counters;
}

}  // namespace blackwall
