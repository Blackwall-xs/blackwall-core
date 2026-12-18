// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #683: a bounded 16-slot cache of host VirtualQuery answers. Device-free
// and deterministic: a mock VirtualQueryBackendFn records every invocation so
// the test can assert precisely when the kernel is (and is not) called.

#include <cstdint>
#include <cstdio>

#include "blackwall/kernel/virtual_query_cache.h"
#include "sx_check.h"

namespace {

// A fixed, page-aligned region the mock answers for. Every query inside it
// resolves to this same region, so repeated queries hit the cache.
constexpr uintptr_t kBase = 0x100000000ULL;
constexpr uintptr_t kRegionSize = 0x20000ULL;  // 128 KiB

// Size used by the per-address mock backend for the LRU test.
constexpr uintptr_t kSize = 0x1000ULL;

struct CallLog {
    uintptr_t address = 0;
    bool called = false;
};

// Mock backend: records its input address and answers kBase/kRegionSize.
blackwall::Status MockBackend(void* ctx, uintptr_t address,
                              blackwall::VirtualRegionInfo* out_info) {
    CallLog* log = static_cast<CallLog*>(ctx);
    log->address = address;
    log->called = true;
    if (out_info == nullptr) {
        return blackwall::Status::Error(blackwall::StatusCode::InvalidArgument,
                                        "mock: out_info is null");
    }
    out_info->base_address = kBase;
    out_info->region_size = kRegionSize;
    out_info->state = 0x1000;   // MEM_COMMIT
    out_info->protect = 0x4;    // PAGE_READONLY
    out_info->type = 0x20000;   // MEM_PRIVATE
    out_info->allocation_base = kBase;
    out_info->allocation_protect = 0x4;
    return blackwall::Status::Ok();
}

// Per-address mock backend: answers each queried address as its own region of
// size kSize starting at that address. Used for the LRU eviction test.
struct RegionTable {
    uintptr_t last_address = 0;
    bool called = false;
};
blackwall::Status RegionBackend(void* ctx, uintptr_t address,
                                blackwall::VirtualRegionInfo* out_info) {
    RegionTable* table = static_cast<RegionTable*>(ctx);
    table->last_address = address;
    table->called = true;
    if (out_info == nullptr) {
        return blackwall::Status::Error(blackwall::StatusCode::InvalidArgument,
                                        "region mock: out_info is null");
    }
    out_info->base_address = address;
    out_info->region_size = kSize;
    out_info->state = 0x1000;
    out_info->protect = 0x4;
    out_info->type = 0x20000;
    out_info->allocation_base = address;
    out_info->allocation_protect = 0x4;
    return blackwall::Status::Ok();
}

bool InfoEquals(const blackwall::VirtualRegionInfo& a,
                const blackwall::VirtualRegionInfo& b) {
    return a.base_address == b.base_address &&
           a.region_size == b.region_size &&
           a.state == b.state && a.protect == b.protect &&
           a.type == b.type && a.allocation_base == b.allocation_base &&
           a.allocation_protect == b.allocation_protect;
}

}  // namespace

int main() {
    blackwall::VirtualRegionInfo expected{};
    expected.base_address = kBase;
    expected.region_size = kRegionSize;
    expected.state = 0x1000;
    expected.protect = 0x4;
    expected.type = 0x20000;
    expected.allocation_base = kBase;
    expected.allocation_protect = 0x4;

    // ------------------------------------------------------------------
    // Cache miss followed by cache hits within [base, base + size).
    // ------------------------------------------------------------------
    {
        CallLog log{};
        blackwall::VirtualQueryRegionCache cache;
        bool hit = false;
        blackwall::VirtualRegionInfo info{};

        // First query inside the region: a miss, backend invoked once.
        SX_REQUIRE(cache.Query(kBase, MockBackend, &log, &info, &hit).ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(log.called);
        SX_REQUIRE(log.address == kBase);
        SX_REQUIRE(InfoEquals(info, expected));

        // Every address in [base, base + size) hits the cache and the backend
        // is not invoked again.
        const uintptr_t probe[] = {
            kBase, kBase + 1, kBase + kRegionSize / 2,
            kBase + kRegionSize - 1,
        };
        for (uintptr_t addr : probe) {
            log.called = false;
            hit = false;
            SX_REQUIRE(cache.Query(addr, MockBackend, &log, &info, &hit).ok());
            SX_REQUIRE(hit);
            SX_REQUIRE(!log.called);
            SX_REQUIRE(InfoEquals(info, expected));
        }

        // Just past the end is a new miss.
        log.called = false;
        SX_REQUIRE(cache.Query(kBase + kRegionSize, MockBackend, &log, &info,
                               &hit).ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(log.called);
        SX_REQUIRE(log.address == kBase + kRegionSize);

        const blackwall::VirtualQueryCacheStats s = cache.Stats();
        SX_REQUIRE(s.hits == 4);
        SX_REQUIRE(s.misses == 2);
        SX_REQUIRE(s.evictions == 0);
        SX_REQUIRE(s.invalidations == 0);
    }

    // ------------------------------------------------------------------
    // Bounded 16-slot LRU eviction when querying 17+ distinct regions.
    // ------------------------------------------------------------------
    {
        // 17 regions laid out far apart so none contains another.
        constexpr uintptr_t kRegion1 = 0x100000000ULL;
        constexpr uintptr_t kStride = 0x100000000ULL;  // 4 GiB apart

        RegionTable table{};
        blackwall::VirtualQueryRegionCache cache;

        // Query 17 distinct regions, one slot per region.
        for (int i = 0; i < 17; ++i) {
            const uintptr_t base = kRegion1 + static_cast<uintptr_t>(i) * kStride;
            table.called = false;
            blackwall::VirtualRegionInfo info{};
            bool hit = false;
            SX_REQUIRE(cache.Query(base, RegionBackend, &table, &info,
                                   &hit).ok());
            SX_REQUIRE(!hit);
            SX_REQUIRE(table.called);
            SX_REQUIRE(table.last_address == base);
            SX_REQUIRE(info.base_address == base);
            SX_REQUIRE(info.region_size == kSize);
        }

        const blackwall::VirtualQueryCacheStats s1 = cache.Stats();
        SX_REQUIRE(s1.misses == 17);
        SX_REQUIRE(s1.hits == 0);
        SX_REQUIRE(s1.evictions == 1);  // 17th insert evicts the LRU (slot 0)

        // The first region (slot 0, evicted) is now a miss again; the most
        // recently inserted (region 16) is still cached and a hit.
        table.called = false;
        blackwall::VirtualRegionInfo info{};
        bool hit = false;
        SX_REQUIRE(cache.Query(kRegion1, RegionBackend, &table, &info, &hit)
                          .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(table.called);
        SX_REQUIRE(table.last_address == kRegion1);

        table.called = false;
        hit = false;
        SX_REQUIRE(cache.Query(kRegion1 + 16ULL * kStride, RegionBackend, &table,
                               &info, &hit).ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(!table.called);
    }

    // ------------------------------------------------------------------
    // InvalidateRange evicts only overlapping regions and is overflow-safe.
    // ------------------------------------------------------------------
    {
        RegionTable table{};
        blackwall::VirtualQueryRegionCache cache;

        // Cache two non-overlapping regions.
        constexpr uintptr_t r1_base = 0x100000000ULL;
        constexpr uintptr_t r2_base = 0x200000000ULL;

        blackwall::VirtualRegionInfo info{};
        bool hit = false;
        SX_REQUIRE(cache.Query(r1_base, RegionBackend, &table, &info, &hit)
                          .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(table.called);
        SX_REQUIRE(table.last_address == r1_base);
        SX_REQUIRE(cache.Query(r2_base, RegionBackend, &table, &info, &hit)
                          .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(table.called);
        SX_REQUIRE(table.last_address == r2_base);

        // Invalidate a range overlapping only r1.
        cache.InvalidateRange(r1_base + 100, 500);

        // r1 is now a miss again; r2 is untouched and still a hit.
        table.called = false;
        hit = false;
        SX_REQUIRE(cache.Query(r1_base, RegionBackend, &table, &info, &hit)
                          .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(table.called);
        SX_REQUIRE(table.last_address == r1_base);

        table.called = false;
        hit = false;
        SX_REQUIRE(cache.Query(r2_base, RegionBackend, &table, &info, &hit)
                          .ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(!table.called);

        const blackwall::VirtualQueryCacheStats s = cache.Stats();
        SX_REQUIRE(s.invalidations == 1);
    }

    // InvalidateRange with bytes == 0 is a no-op and still counts.
    {
        blackwall::VirtualQueryRegionCache cache;
        cache.InvalidateRange(0x1000ULL, 0);
        SX_REQUIRE(cache.Stats().invalidations == 1);
    }

    // Overflow-safe end clamping: bytes so large that address + bytes wraps
    // must not crash or mis-invalidate.
    {
        blackwall::VirtualQueryRegionCache cache;
        constexpr uintptr_t kNearTop = UINTPTR_MAX - 4096;
        cache.InvalidateRange(kNearTop, UINTPTR_MAX);  // would wrap
        SX_REQUIRE(cache.Stats().invalidations == 1);
    }

    // ------------------------------------------------------------------
    // InvalidateAll clears every slot.
    // ------------------------------------------------------------------
    {
        CallLog log{};
        blackwall::VirtualQueryRegionCache cache;

        blackwall::VirtualRegionInfo info{};
        bool hit = false;
        SX_REQUIRE(cache.Query(0x100000000ULL, MockBackend, &log, &info,
                               &hit).ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(cache.Query(0x200000000ULL, MockBackend, &log, &info,
                               &hit).ok());
        SX_REQUIRE(!hit);

        cache.InvalidateAll();

        log.called = false;
        hit = false;
        SX_REQUIRE(cache.Query(0x100000000ULL, MockBackend, &log, &info,
                               &hit).ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(log.called);

        log.called = false;
        hit = false;
        SX_REQUIRE(cache.Query(0x200000000ULL, MockBackend, &log, &info,
                               &hit).ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(log.called);

        SX_REQUIRE(cache.Stats().invalidations == 1);
    }

    // ------------------------------------------------------------------
    // Invalid arguments fail closed.
    // ------------------------------------------------------------------
    {
        CallLog log{};
        blackwall::VirtualQueryRegionCache cache;

        blackwall::VirtualRegionInfo info{};
        bool hit = false;

        SX_REQUIRE(!cache.Query(0x100000000ULL, nullptr, &log, &info, &hit)
                          .ok());
        SX_REQUIRE(cache.Query(0x100000000ULL, nullptr, &log, &info, &hit)
                          .code == blackwall::StatusCode::InvalidArgument);
        SX_REQUIRE(!log.called);

        SX_REQUIRE(!cache.Query(0x100000000ULL, MockBackend, &log, nullptr,
                                &hit).ok());
        SX_REQUIRE(cache.Query(0x100000000ULL, MockBackend, &log, nullptr,
                               &hit)
                          .code == blackwall::StatusCode::InvalidArgument);
        SX_REQUIRE(!log.called);

        SX_REQUIRE(cache.Stats().misses == 0);
        SX_REQUIRE(cache.Stats().hits == 0);
    }

    std::printf("[test_virtual_query_cache] PASSED\n");
    return 0;
}
