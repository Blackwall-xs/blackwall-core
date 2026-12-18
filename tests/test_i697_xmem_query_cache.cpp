// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #697: the call-site wiring of VirtualQueryRegionCache into the guest
// memory query (XMemVirtualQuery) and VEH permission query paths.
//
// Three things are proven here, device-free:
//
//  1. the locked cache wrapper: miss then hit, range and whole invalidation, a
//     permission epoch bump dropping every slot, one address space never
//     answering another, the 16-slot bound, and concurrent use without a fault;
//  2. the wired guest memory path: XMemVirtualQuery answers from the cache, and
//     a map, unmap, protection change or physical-page remap through the XMem
//     and HLE hooks invalidates it before the next answer (the remap test);
//  3. the A/B measurement: the direct host VirtualQueryEx call main's
//     XMemVirtualQuery made against the cached XMemVirtualQuery on this branch,
//     same process, same addresses, with hits, misses, backend calls and time;
//  4. the partial-failure branches: a host change that lands before a later
//     step fails still moves the epoch, so the next query misses.

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/kernel/guest_virtual_query.h"
#include "blackwall/kernel/xmem_dirty_watch.h"
#include "blackwall/runtime/low4g_cushion.h"
#include "sx_check.h"

#if defined(_WIN32)
#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable: 4201)
#  include "blackwall/gdk/xgameruntime_abi.h"
#  pragma warning(pop)
#else
#  include "blackwall/gdk/xgameruntime_abi.h"
#endif
// The protection change goes through the HLE hook the title's imports reach,
// so the invalidation under test is the one the hook runs.
extern "C" BOOL WINAPI HleVirtualProtect(LPVOID address, SIZE_T size, DWORD new_prot,
                                         DWORD* old_prot);
extern "C" LPVOID WINAPI HleVirtualAlloc(LPVOID address, SIZE_T size, DWORD alloc_type,
                                         DWORD protect);
#endif

namespace {

using blackwall::GuestRegionQueryCounters;
using blackwall::LockedVirtualQueryCache;
using blackwall::Status;
using blackwall::StatusCode;
using blackwall::VirtualRegionInfo;

constexpr uint32_t kMemCommit = 0x1000u;
constexpr uint32_t kMemPrivate = 0x20000u;
#if defined(_WIN32)
constexpr uint32_t kMemReserve = 0x2000u;
constexpr uint32_t kMemFree = 0x10000u;
#endif

// ---------------------------------------------------------------------------
// 1. The locked cache wrapper against a fake backend
// ---------------------------------------------------------------------------

struct FakeSpace {
    uintptr_t base = 0;
    size_t size = 0;
    uint32_t protect = 0;
};

std::atomic<uint64_t> g_fake_calls{0};

Status FakeBackend(void* ctx, uintptr_t address, VirtualRegionInfo* out_info) {
    g_fake_calls.fetch_add(1, std::memory_order_relaxed);
    const FakeSpace* space = static_cast<const FakeSpace*>(ctx);
    if (space == nullptr || address < space->base ||
        address - space->base >= static_cast<uintptr_t>(space->size)) {
        return Status::Error(StatusCode::NotFound, "fake backend: outside the space");
    }
    out_info->base_address = space->base;
    out_info->region_size = space->size;
    out_info->state = kMemCommit;
    out_info->protect = space->protect;
    out_info->type = kMemPrivate;
    out_info->allocation_base = space->base;
    out_info->allocation_protect = space->protect;
    return Status::Ok();
}

struct RegionTable {
    std::vector<FakeSpace> regions;
};

Status TableBackend(void* ctx, uintptr_t address, VirtualRegionInfo* out_info) {
    g_fake_calls.fetch_add(1, std::memory_order_relaxed);
    const RegionTable* table = static_cast<const RegionTable*>(ctx);
    if (table == nullptr) {
        return Status::Error(StatusCode::InvalidArgument, "table backend: null table");
    }
    for (const FakeSpace& region : table->regions) {
        if (address >= region.base &&
            address - region.base < static_cast<uintptr_t>(region.size)) {
            out_info->base_address = region.base;
            out_info->region_size = region.size;
            out_info->state = kMemCommit;
            out_info->protect = region.protect;
            out_info->type = kMemPrivate;
            out_info->allocation_base = region.base;
            out_info->allocation_protect = region.protect;
            return Status::Ok();
        }
    }
    return Status::Error(StatusCode::NotFound, "table backend: no region holds the address");
}

void TestLockedCache() {
    FakeSpace space_a{0x100000000ULL, 0x20000ULL, 0x04u};
    FakeSpace space_b{0x200000000ULL, 0x8000ULL, 0x02u};
    LockedVirtualQueryCache cache(&FakeBackend);

    // Miss then hit.
    VirtualRegionInfo info;
    bool hit = true;
    const uint64_t calls_before = g_fake_calls.load();
    SX_REQUIRE(cache.Query(&space_a, space_a.base + 0x1000, &info, &hit).ok());
    SX_REQUIRE(!hit);
    SX_REQUIRE(g_fake_calls.load() == calls_before + 1);
    SX_REQUIRE(info.base_address == space_a.base && info.region_size == space_a.size);
    SX_REQUIRE(cache.Query(&space_a, space_a.base + 0x8000, &info, &hit).ok());
    SX_REQUIRE(hit);
    SX_REQUIRE(g_fake_calls.load() == calls_before + 1);
    SX_REQUIRE(cache.Stats().misses == 1 && cache.Stats().hits == 1);

    // One address space never answers another: same address number, another
    // ctx and another region shape.
    SX_REQUIRE(cache.Query(&space_b, space_b.base + 0x1000, &info, &hit).ok());
    SX_REQUIRE(!hit);
    SX_REQUIRE(info.base_address == space_b.base && info.region_size == space_b.size &&
               info.protect == space_b.protect);
    SX_REQUIRE(cache.Query(&space_b, space_b.base, &info, &hit).ok());
    SX_REQUIRE(hit);
    SX_REQUIRE(info.region_size == space_b.size);
    SX_REQUIRE(cache.Query(&space_a, space_a.base, &info, &hit).ok());
    SX_REQUIRE(hit);
    SX_REQUIRE(info.region_size == space_a.size);

    // InvalidateRange: a non-overlapping range keeps the slot, an overlapping
    // one drops it.
    cache.InvalidateRange(space_a.base + space_a.size, 0x1000);
    SX_REQUIRE(cache.Query(&space_a, space_a.base + 0x1000, &info, &hit).ok());
    SX_REQUIRE(hit);
    const uint64_t before_range_drop = g_fake_calls.load();
    cache.InvalidateRange(space_a.base + 0x1000, 0x1000);
    SX_REQUIRE(cache.Query(&space_a, space_a.base + 0x1000, &info, &hit).ok());
    SX_REQUIRE(!hit);
    SX_REQUIRE(g_fake_calls.load() == before_range_drop + 1);

    // A permission epoch bump drops every slot before the next answer.
    SX_REQUIRE(cache.Query(&space_a, space_a.base, &info, &hit).ok());
    SX_REQUIRE(hit);
    const uint64_t epoch_before = blackwall::GuestPermissionEpoch();
    blackwall::BumpGuestPermissionEpoch();
    SX_REQUIRE(blackwall::GuestPermissionEpoch() != epoch_before);
    const uint64_t before_epoch_drop = g_fake_calls.load();
    SX_REQUIRE(cache.Query(&space_a, space_a.base, &info, &hit).ok());
    SX_REQUIRE(!hit);
    SX_REQUIRE(g_fake_calls.load() == before_epoch_drop + 1);
    SX_REQUIRE(cache.Query(&space_a, space_a.base, &info, &hit).ok());
    SX_REQUIRE(hit);

    // InvalidateAll drops every slot.
    cache.InvalidateAll();
    SX_REQUIRE(cache.Query(&space_a, space_a.base, &info, &hit).ok());
    SX_REQUIRE(!hit);
    SX_REQUIRE(cache.Query(&space_b, space_b.base, &info, &hit).ok());
    SX_REQUIRE(!hit);

    // Invalid arguments never reach the backend.
    const uint64_t before_invalid = g_fake_calls.load();
    SX_REQUIRE(cache.Query(&space_a, space_a.base, nullptr, &hit).code ==
               StatusCode::InvalidArgument);
    SX_REQUIRE(g_fake_calls.load() == before_invalid);
    LockedVirtualQueryCache no_backend(nullptr);
    VirtualRegionInfo unused;
    SX_REQUIRE(no_backend.Query(&space_a, space_a.base, &unused, &hit).code ==
               StatusCode::InvalidArgument);

    // The 16-slot bound: 17 regions, the first one is evicted.
    RegionTable table;
    for (uintptr_t i = 0; i < 17; ++i) {
        table.regions.push_back(FakeSpace{0x300000000ULL + i * 0x1000ULL, 0x1000ULL, 0x04u});
    }
    LockedVirtualQueryCache bounded(&TableBackend);
    for (uintptr_t i = 0; i < 17; ++i) {
        SX_REQUIRE(bounded.Query(&table, table.regions[i].base, &info, &hit).ok());
        SX_REQUIRE(!hit);
    }
    SX_REQUIRE(bounded.Stats().misses == 17);
    SX_REQUIRE(bounded.Stats().evictions == 1);
    SX_REQUIRE(bounded.Query(&table, table.regions[0].base, &info, &hit).ok());
    SX_REQUIRE(!hit);
    SX_REQUIRE(bounded.Query(&table, table.regions[16].base, &info, &hit).ok());
    SX_REQUIRE(hit);

    // Concurrent use of one locked cache: four threads query and invalidate,
    // and the mutex keeps every access ordered.
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&cache, &space_a]() {
            VirtualRegionInfo local;
            bool local_hit = false;
            for (int n = 0; n < 2000; ++n) {
                (void)cache.Query(&space_a, space_a.base + 0x1000, &local, &local_hit);
                if ((n % 64) == 0) {
                    cache.InvalidateRange(space_a.base, 0x1000);
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    SX_REQUIRE(cache.Stats().hits + cache.Stats().misses > 0);
    std::printf("[test_i697_xmem_query_cache] locked cache: PASSED\n");
}

#if defined(_WIN32)

// ---------------------------------------------------------------------------
// 2. The wired guest memory path and the remap invalidation
// ---------------------------------------------------------------------------

// 128 KiB of 64 KiB-page placeholder shape, matching test_tier12_parity.
constexpr uint32_t kReserve64kFlags = 0x00002000u | 0x20400000u;

// Primes the process-wide guest address-space cache for one address (miss
// then hit) and returns the counters right after the hit.
GuestRegionQueryCounters PrimeGuestQuery(void* address, VirtualRegionInfo* out_info) {
    bool hit = true;
    SX_REQUIRE(blackwall::QueryGuestAddressSpace(
                   GetCurrentProcess(), reinterpret_cast<uintptr_t>(address), out_info, &hit)
                   .ok());
    SX_REQUIRE(!hit);
    SX_REQUIRE(blackwall::QueryGuestAddressSpace(
                   GetCurrentProcess(), reinterpret_cast<uintptr_t>(address), out_info, &hit)
                   .ok());
    SX_REQUIRE(hit);
    return blackwall::GuestAddressSpaceQueryCounters();
}

// The epoch must have moved past `epoch_before` and the next query for the
// same address must miss and return the host's new answer.
void RequireGuestCacheInvalidated(void* address, uint64_t epoch_before,
                                  const GuestRegionQueryCounters& before,
                                  VirtualRegionInfo* out_info) {
    SX_REQUIRE(blackwall::GuestPermissionEpoch() > epoch_before);
    bool hit = true;
    SX_REQUIRE(blackwall::QueryGuestAddressSpace(
                   GetCurrentProcess(), reinterpret_cast<uintptr_t>(address), out_info, &hit)
                   .ok());
    SX_REQUIRE(!hit);
    const GuestRegionQueryCounters after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(after.backend_calls == before.backend_calls + 1);
}

void TestGuestMemoryInvalidation() {
    // Map through the XMem export: a fresh commit answers committed, the
    // repeat answer hits, and the HLE protection hook invalidates it.
    void* base = XMemVirtualAlloc(nullptr, 128u * 1024u, kMemReserve | kMemCommit, 3ull,
                                  PAGE_READWRITE);
    SX_REQUIRE(base != nullptr);

    GuestRegionQueryCounters before = blackwall::GuestAddressSpaceQueryCounters();
    XMEM_MEMORY_BASIC_INFORMATION mbi{};
    SX_REQUIRE(XMemVirtualQuery(nullptr, base, &mbi) == 1);
    GuestRegionQueryCounters after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(after.backend_calls == before.backend_calls + 1);
    SX_REQUIRE(after.hits == before.hits);
    SX_REQUIRE(mbi.State == MEM_COMMIT);
    SX_REQUIRE(mbi.Protect == PAGE_READWRITE);
    SX_REQUIRE(mbi.XMemFlags == 3ull);
    SX_REQUIRE(reinterpret_cast<uintptr_t>(mbi.BaseAddress) <=
                   reinterpret_cast<uintptr_t>(base) &&
               reinterpret_cast<uintptr_t>(base) <
                   reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize);

    before = after;
    SX_REQUIRE(XMemVirtualQuery(nullptr, base, &mbi) == 1);
    after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.hits == before.hits + 1);
    SX_REQUIRE(after.backend_calls == before.backend_calls);

    // Protection change: the HLE hook bumps the epoch, so the next answer is a
    // miss and carries the new protection.
    DWORD old_protect = 0;
    SX_REQUIRE(HleVirtualProtect(base, 4096, PAGE_READONLY, &old_protect));
    before = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(XMemVirtualQuery(nullptr, base, &mbi) == 1);
    after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(after.backend_calls == before.backend_calls + 1);
    SX_REQUIRE(mbi.Protect == PAGE_READONLY);
    SX_REQUIRE(XMemVirtualQuery(nullptr, base, &mbi) == 1);
    SX_REQUIRE(blackwall::GuestAddressSpaceQueryCounters().hits == after.hits + 1);

    SX_REQUIRE(HleVirtualProtect(base, 4096, PAGE_READWRITE, &old_protect));
    SX_REQUIRE(XMemVirtualQuery(nullptr, base, &mbi) == 1);
    SX_REQUIRE(mbi.Protect == PAGE_READWRITE);
    SX_REQUIRE(XMemVirtualQuery(nullptr, base, &mbi) == 1);
    SX_REQUIRE(mbi.Protect == PAGE_READWRITE);

    // Unmap: the released range answers MEM_FREE and the cache re-queries.
    SX_REQUIRE(XMemVirtualFree(base, 0, MEM_RELEASE));
    before = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(XMemVirtualQuery(nullptr, base, &mbi) == 1);
    after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(after.backend_calls == before.backend_calls + 1);
    SX_REQUIRE(mbi.State == kMemFree);

    // Remap invalidation: reserve a 64 KiB-page range, observe it reserved, map
    // physical pages into it, then remap it to the other physical page. Every
    // step moves the region answer and must drop the cached one.
    size_t count = 2;
    size_t pages[2] = {0, 0};
    SX_REQUIRE(XMemAllocatePhysicalPages(3ull, &count, pages) == 1);
    SX_REQUIRE(count == 2 && pages[0] != 0 && pages[1] != 0);

    void* reserve = XMemVirtualAlloc(nullptr, 2u * 65536u, kReserve64kFlags, 3ull, 0x01u);
    SX_REQUIRE(reserve != nullptr);
    before = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(XMemVirtualQuery(nullptr, reserve, &mbi) == 1);
    after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(mbi.State == MEM_RESERVE);
    SX_REQUIRE(XMemVirtualQuery(nullptr, reserve, &mbi) == 1);
    SX_REQUIRE(blackwall::GuestAddressSpaceQueryCounters().hits == after.hits + 1);

    SX_REQUIRE(XMemMapPhysicalPages(reserve, 2, pages) == reserve);
    before = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(XMemVirtualQuery(nullptr, reserve, &mbi) == 1);
    after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(after.backend_calls == before.backend_calls + 1);
    SX_REQUIRE(mbi.State == MEM_COMMIT);
    SX_REQUIRE(mbi.Protect == PAGE_READWRITE);

    // Unmap the pages, then remap the same range to the other physical page:
    // each step reshapes the region the query reports.
    SX_REQUIRE(XMemMapPhysicalPages(reserve, 2, nullptr) == reserve);
    before = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(XMemVirtualQuery(nullptr, reserve, &mbi) == 1);
    after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(mbi.State == MEM_RESERVE);

    size_t swapped[2] = {pages[1], pages[0]};
    SX_REQUIRE(XMemMapPhysicalPages(reserve, 2, swapped) == reserve);
    before = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(XMemVirtualQuery(nullptr, reserve, &mbi) == 1);
    after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(mbi.State == MEM_COMMIT);
    SX_REQUIRE(XMemMapPhysicalPages(reserve, 2, nullptr) == reserve);
    SX_REQUIRE(XMemVirtualQuery(nullptr, reserve, &mbi) == 1);
    SX_REQUIRE(mbi.State == MEM_RESERVE);

    SX_REQUIRE(XMemVirtualFree(reserve, 0, MEM_RELEASE));
    before = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(XMemVirtualQuery(nullptr, reserve, &mbi) == 1);
    after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(mbi.State == kMemFree);
    SX_REQUIRE(XMemFreePhysicalPages(2, pages) == 1);

    // XMemUnmapPhysicalPages also releases a mapped range; the epoch moves and
    // the next query is a miss.
    count = 1;
    size_t one_page = 0;
    SX_REQUIRE(XMemAllocatePhysicalPages(3ull, &count, &one_page) == 1);
    void* mapped = XMemVirtualAlloc(nullptr, 65536u, kReserve64kFlags, 3ull, 0x01u);
    SX_REQUIRE(mapped != nullptr);
    SX_REQUIRE(XMemMapPhysicalPages(mapped, 1, &one_page) == mapped);
    SX_REQUIRE(XMemVirtualQuery(nullptr, mapped, &mbi) == 1);
    SX_REQUIRE(mbi.State == MEM_COMMIT);
    SX_REQUIRE(XMemMapPhysicalPages(mapped, 1, nullptr) == mapped);
    const uint64_t epoch_before_unmap = blackwall::GuestAddressSpaceQueryCounters().epoch;
    SX_REQUIRE(XMemUnmapPhysicalPages(mapped, 1) == 1);
    SX_REQUIRE(blackwall::GuestAddressSpaceQueryCounters().epoch > epoch_before_unmap);
    before = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(XMemVirtualQuery(nullptr, mapped, &mbi) == 1);
    after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(mbi.State == kMemFree);
    SX_REQUIRE(XMemFreePhysicalPages(1, &one_page) == 1);

    // The dirty-page watch re-arms a watched page read-only, and that
    // protection change moves the epoch too: the next query re-asks the host.
    void* watch_block = VirtualAlloc(nullptr, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    SX_REQUIRE(watch_block != nullptr);
    SX_REQUIRE(XMemVirtualQuery(nullptr, watch_block, &mbi) == 1);
    SX_REQUIRE(XMemVirtualQuery(nullptr, watch_block, &mbi) == 1);
    SX_REQUIRE(blackwall::XMemDirtyPageWatch::Instance().Watch(watch_block, 4096, 0x697ull, 0).ok());
    before = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(XMemVirtualQuery(nullptr, watch_block, &mbi) == 1);
    after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(after.backend_calls == before.backend_calls + 1);
    SX_REQUIRE(mbi.Protect == PAGE_READONLY);
    blackwall::XMemDirtyPageWatch::Instance().Unwatch(watch_block, 4096);
    before = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(XMemVirtualQuery(nullptr, watch_block, &mbi) == 1);
    after = blackwall::GuestAddressSpaceQueryCounters();
    SX_REQUIRE(after.misses == before.misses + 1);
    SX_REQUIRE(mbi.Protect == PAGE_READWRITE);
    SX_REQUIRE(VirtualFree(watch_block, 0, MEM_RELEASE) != 0);

    std::printf("[test_i697_xmem_query_cache] guest invalidation and remap: PASSED\n");
}

// ---------------------------------------------------------------------------
// 3. Partial-failure branches: a host change that lands before a later step
//    fails must still move the epoch and invalidate the cache
// ---------------------------------------------------------------------------

// Branch (a): the plain-commit loop of XMemMapPhysicalPages. A 64 KiB plain
// reservation is followed by a free block and the call maps two pages, so the
// first block commits (a host change) and the walk then fails on the second.
// The call returns nullptr with the first block still committed; the epoch
// must have moved with the successful commit.
void TestPartialFailurePlainCommitBump() {
    size_t count = 2;
    size_t pages[2] = {0, 0};
    SX_REQUIRE(XMemAllocatePhysicalPages(3ull, &count, pages) == 1);
    SX_REQUIRE(count == 2 && pages[0] != 0 && pages[1] != 0);

    void* plain = nullptr;
    for (int attempt = 0; attempt < 8 && plain == nullptr; ++attempt) {
        void* hole = VirtualAlloc(nullptr, 2u * 65536u, MEM_RESERVE, PAGE_READWRITE);
        if (hole == nullptr) continue;
        SX_REQUIRE(VirtualFree(hole, 0, MEM_RELEASE) != 0);
        void* first = VirtualAlloc(hole, 65536u, MEM_RESERVE, PAGE_READWRITE);
        if (first != hole) {
            if (first != nullptr) SX_REQUIRE(VirtualFree(first, 0, MEM_RELEASE) != 0);
            continue;
        }
        MEMORY_BASIC_INFORMATION next{};
        if (VirtualQuery(reinterpret_cast<char*>(first) + 65536u, &next, sizeof(next)) != 0 &&
            next.State == MEM_FREE) {
            plain = first;
        } else {
            SX_REQUIRE(VirtualFree(first, 0, MEM_RELEASE) != 0);
        }
    }
    SX_REQUIRE(plain != nullptr);

    VirtualRegionInfo info;
    const GuestRegionQueryCounters before = PrimeGuestQuery(plain, &info);
    SX_REQUIRE(info.state == MEM_RESERVE);
    const uint64_t epoch_before = blackwall::GuestPermissionEpoch();

    SX_REQUIRE(XMemMapPhysicalPages(plain, 2, pages) == nullptr);

    RequireGuestCacheInvalidated(plain, epoch_before, before, &info);
    SX_REQUIRE(info.state == MEM_COMMIT);
    MEMORY_BASIC_INFORMATION beyond{};
    SX_REQUIRE(VirtualQuery(reinterpret_cast<char*>(plain) + 65536u, &beyond, sizeof(beyond)) != 0);
    SX_REQUIRE(beyond.State == MEM_FREE);

    SX_REQUIRE(VirtualFree(plain, 0, MEM_RELEASE) != 0);
    SX_REQUIRE(XMemFreePhysicalPages(2, pages) == 1);
}

// Branch (b): placeholder replacement. A 128 KiB placeholder is mapped with
// three pages from two allocations, so the work splits into two runs: run 1 is
// one page from its own section and replaces the first 64 KiB placeholder with
// a real view, run 2 is two consecutive pages from the other section and asks
// for a 128 KiB view at the remaining 64 KiB placeholder, which the host
// refuses. mapped_placeholder ends false, so the epoch must have moved with run
// 1's replacement.
void TestPartialFailurePlaceholderBump() {
    size_t count_a = 1;
    size_t page_a = 0;
    SX_REQUIRE(XMemAllocatePhysicalPages(3ull, &count_a, &page_a) == 1);
    SX_REQUIRE(count_a == 1 && page_a != 0);
    size_t count_b = 2;
    size_t pages_b[2] = {0, 0};
    SX_REQUIRE(XMemAllocatePhysicalPages(3ull, &count_b, pages_b) == 1);
    SX_REQUIRE(count_b == 2 && pages_b[0] != 0 && pages_b[1] != 0);

    void* reserve = XMemVirtualAlloc(nullptr, 2u * 65536u, kReserve64kFlags, 3ull, 0x01u);
    SX_REQUIRE(reserve != nullptr);

    VirtualRegionInfo info;
    const GuestRegionQueryCounters before = PrimeGuestQuery(reserve, &info);
    SX_REQUIRE(info.state == MEM_RESERVE);
    const uint64_t epoch_before = blackwall::GuestPermissionEpoch();

    size_t plan[3] = {page_a, pages_b[0], pages_b[1]};
    SX_REQUIRE(XMemMapPhysicalPages(reserve, 3, plan) == nullptr);

    RequireGuestCacheInvalidated(reserve, epoch_before, before, &info);
    SX_REQUIRE(info.state == MEM_COMMIT);

    // Run 1 left a view over the first 64 KiB; the second 64 KiB is still a
    // placeholder and is released on its own.
    SX_REQUIRE(UnmapViewOfFile(reserve) != 0);
    SX_REQUIRE(VirtualFree(reinterpret_cast<char*>(reserve) + 65536u, 0, MEM_RELEASE) != 0);
    SX_REQUIRE(XMemFreePhysicalPages(1, &page_a) == 1);
    SX_REQUIRE(XMemFreePhysicalPages(2, pages_b) == 1);
}

// Branch (c): HleVirtualAlloc releases the low-4 GiB cushion when a low
// reservation finds no room, then retries the placement. The request here is
// reserve-only and just under 4 GiB at a taken address, so the retry cannot
// fit below the limit and the call returns nullptr after the cushion's host
// reservation is already free; the epoch must have moved with the release.
void TestPartialFailureCushionReleaseBump() {
    char* previous = nullptr;
    size_t previous_length = 0;
    _dupenv_s(&previous, &previous_length, "BLACKWALL_LOW4G_CUSHION");
    const bool had_previous = previous != nullptr;
    const std::string saved(previous != nullptr ? previous : "");
    std::free(previous);
    _putenv_s("BLACKWALL_LOW4G_CUSHION", "");

    SX_REQUIRE(blackwall::runtime::EnsureLow4gCushionBeforeDevice());
    void* cushion = blackwall::runtime::ProcessLow4gCushionBase();
    SX_REQUIRE(cushion != nullptr);

    VirtualRegionInfo info;
    const GuestRegionQueryCounters before = PrimeGuestQuery(cushion, &info);
    SX_REQUIRE(info.state == MEM_RESERVE);
    const uint64_t epoch_before = blackwall::GuestPermissionEpoch();

    int stack_probe = 0;
    const SIZE_T request_bytes =
        static_cast<SIZE_T>(blackwall::runtime::kLow4gCushionLimitBytes - 0x10000ull);
    SX_REQUIRE(HleVirtualAlloc(&stack_probe, request_bytes, MEM_RESERVE, PAGE_READWRITE) ==
               nullptr);

    SX_REQUIRE(blackwall::runtime::ProcessLow4gCushionBase() == nullptr);
    RequireGuestCacheInvalidated(cushion, epoch_before, before, &info);
    SX_REQUIRE(info.state == kMemFree);

    _putenv_s("BLACKWALL_LOW4G_CUSHION", had_previous ? saved.c_str() : "");
}

// ---------------------------------------------------------------------------
// 4. A/B measurement: main's direct host call against the cached path
// ---------------------------------------------------------------------------

void TestAbMeasurement() {
    constexpr size_t kBlockBytes = 2u * 1024u * 1024u;
    void* block = VirtualAlloc(nullptr, kBlockBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    SX_REQUIRE(block != nullptr);

    constexpr size_t kAddressCount = 8;
    uintptr_t addresses[kAddressCount];
    for (size_t i = 0; i < kAddressCount; ++i) {
        addresses[i] = reinterpret_cast<uintptr_t>(block) + i * (256u * 1024u);
    }

    // Warm the cache and make sure both arms resolve the block.
    volatile uint64_t sink = 0;
    for (size_t i = 0; i < kAddressCount; ++i) {
        XMEM_MEMORY_BASIC_INFORMATION mbi{};
        SX_REQUIRE(XMemVirtualQuery(nullptr, reinterpret_cast<const void*>(addresses[i]), &mbi) == 1);
        MEMORY_BASIC_INFORMATION host{};
        SX_REQUIRE(VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addresses[i]),
                                  &host, sizeof(host)) != 0);
    }

    const GuestRegionQueryCounters warm_counters = blackwall::GuestAddressSpaceQueryCounters();
    constexpr uint64_t kIterations = 100000;
    uint64_t control_ns = 0;
    uint64_t candidate_ns = 0;
    for (int round = 0; round < 3; ++round) {
        // Control arm: the exact host call main's XMemVirtualQuery made.
        const auto control_start = std::chrono::steady_clock::now();
        for (uint64_t i = 0; i < kIterations; ++i) {
            MEMORY_BASIC_INFORMATION host{};
            const uintptr_t address = addresses[i % kAddressCount];
            const SIZE_T queried =
                VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), &host,
                               sizeof(host));
            sink += queried + host.State;
        }
        control_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - control_start)
                .count());

        // Candidate arm: the cached XMem export on this branch.
        const auto candidate_start = std::chrono::steady_clock::now();
        for (uint64_t i = 0; i < kIterations; ++i) {
            XMEM_MEMORY_BASIC_INFORMATION mbi{};
            const uintptr_t address = addresses[i % kAddressCount];
            const int32_t answered = XMemVirtualQuery(
                nullptr, reinterpret_cast<const void*>(address), &mbi);
            sink += static_cast<uint64_t>(answered) + mbi.State;
        }
        candidate_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - candidate_start)
                .count());
    }

    const GuestRegionQueryCounters counters = blackwall::GuestAddressSpaceQueryCounters();
    const uint64_t total_queries = kIterations * 3;
    const uint64_t ab_hits = counters.hits - warm_counters.hits;
    const uint64_t ab_misses = counters.misses - warm_counters.misses;
    const uint64_t ab_backend_calls = counters.backend_calls - warm_counters.backend_calls;
    SX_REQUIRE(ab_hits == total_queries);  // the warm cache answered every query
    SX_REQUIRE(ab_misses == 0);
    SX_REQUIRE(ab_backend_calls == 0);
    const uint64_t control_ns_per_op = control_ns / total_queries;
    const uint64_t candidate_ns_per_op = candidate_ns / total_queries;
    const double speedup = candidate_ns == 0
                               ? 0.0
                               : static_cast<double>(control_ns) /
                                     static_cast<double>(candidate_ns);
    std::printf(
        "[test_i697_xmem_query_cache] A/B iterations=%llu control_direct_ns_per_op=%llu "
        "candidate_cached_ns_per_op=%llu speedup=%.2f ab_hits=%llu ab_misses=%llu "
        "ab_backend_calls=%llu total_hits=%llu total_misses=%llu "
        "total_backend_calls=%llu epoch=%llu\n",
        static_cast<unsigned long long>(total_queries),
        static_cast<unsigned long long>(control_ns_per_op),
        static_cast<unsigned long long>(candidate_ns_per_op), speedup,
        static_cast<unsigned long long>(ab_hits),
        static_cast<unsigned long long>(ab_misses),
        static_cast<unsigned long long>(ab_backend_calls),
        static_cast<unsigned long long>(counters.hits),
        static_cast<unsigned long long>(counters.misses),
        static_cast<unsigned long long>(counters.backend_calls),
        static_cast<unsigned long long>(counters.epoch));
    SX_REQUIRE(sink != 0);
    VirtualFree(block, 0, MEM_RELEASE);
}

#endif  // _WIN32

}  // namespace

int main() {
    TestLockedCache();
#if defined(_WIN32)
    TestGuestMemoryInvalidation();
    TestPartialFailurePlainCommitBump();
    TestPartialFailurePlaceholderBump();
    TestPartialFailureCushionReleaseBump();
    TestAbMeasurement();
#endif
    std::printf("[test_i697_xmem_query_cache] PASSED\n");
    return 0;
}
