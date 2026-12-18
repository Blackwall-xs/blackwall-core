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

// Configurable mock region for the keying and boundary tests. The same ctx is
// reused across queries so the test can assert exactly how many times the
// backend ran.
struct RegionConfig {
    uintptr_t base = 0;
    size_t size = 0;
    uint32_t protect = 0x4;
    int calls = 0;
    uintptr_t last_address = 0;
};

blackwall::Status FillFromConfig(RegionConfig* cfg, uintptr_t address,
                                 blackwall::VirtualRegionInfo* out_info) {
    ++cfg->calls;
    cfg->last_address = address;
    if (out_info == nullptr) {
        return blackwall::Status::Error(blackwall::StatusCode::InvalidArgument,
                                        "config mock: out_info is null");
    }
    out_info->base_address = cfg->base;
    out_info->region_size = cfg->size;
    out_info->state = 0x1000;
    out_info->protect = cfg->protect;
    out_info->type = 0x20000;
    out_info->allocation_base = cfg->base;
    out_info->allocation_protect = cfg->protect;
    return blackwall::Status::Ok();
}

blackwall::Status ConfigBackend(void* ctx, uintptr_t address,
                                blackwall::VirtualRegionInfo* out_info) {
    return FillFromConfig(static_cast<RegionConfig*>(ctx), address, out_info);
}

// A second, distinct backend function: its machine code and its answer differ
// from ConfigBackend (type is MEM_MAPPED) so the two pointers can never
// collapse to one address under identical-code folding.
blackwall::Status AlternateBackend(void* ctx, uintptr_t address,
                                   blackwall::VirtualRegionInfo* out_info) {
    RegionConfig* cfg = static_cast<RegionConfig*>(ctx);
    ++cfg->calls;
    cfg->last_address = address;
    if (out_info == nullptr) {
        return blackwall::Status::Error(blackwall::StatusCode::InvalidArgument,
                                        "alternate mock: out_info is null");
    }
    out_info->base_address = cfg->base;
    out_info->region_size = cfg->size;
    out_info->state = 0x1000;
    out_info->protect = cfg->protect;
    out_info->type = 0x40000;
    out_info->allocation_base = cfg->base;
    out_info->allocation_protect = cfg->protect;
    return blackwall::Status::Ok();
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
    // A hit requires the same backend. A second backend on the same address
    // must miss and call its own function, not answer the first backend's
    // cached region.
    // ------------------------------------------------------------------
    {
        RegionConfig cfg_a{};
        cfg_a.base = kBase;
        cfg_a.size = kRegionSize;
        cfg_a.protect = 0x4;
        RegionConfig cfg_b{};
        cfg_b.base = kBase;
        cfg_b.size = 0x8000;
        cfg_b.protect = 0x2;

        blackwall::VirtualQueryRegionCache cache;
        blackwall::VirtualRegionInfo info{};
        bool hit = true;

        SX_REQUIRE(cache.Query(kBase, ConfigBackend, &cfg_a, &info, &hit).ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(cfg_a.calls == 1);
        SX_REQUIRE(info.type == 0x20000);
        SX_REQUIRE(info.protect == 0x4);
        SX_REQUIRE(info.region_size == kRegionSize);

        // Same address, different backend and ctx: must be a miss answered by
        // AlternateBackend with its own region.
        SX_REQUIRE(
            cache.Query(kBase, AlternateBackend, &cfg_b, &info, &hit).ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(cfg_a.calls == 1);
        SX_REQUIRE(cfg_b.calls == 1);
        SX_REQUIRE(cfg_b.last_address == kBase);
        SX_REQUIRE(info.type == 0x40000);
        SX_REQUIRE(info.protect == 0x2);
        SX_REQUIRE(info.region_size == 0x8000);

        // Both slots are live and each backend still answers with its own
        // region on a hit.
        SX_REQUIRE(cache.Query(kBase, ConfigBackend, &cfg_a, &info, &hit).ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(cfg_a.calls == 1);
        SX_REQUIRE(info.type == 0x20000);
        SX_REQUIRE(info.protect == 0x4);
        SX_REQUIRE(info.region_size == kRegionSize);

        SX_REQUIRE(
            cache.Query(kBase, AlternateBackend, &cfg_b, &info, &hit).ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(cfg_b.calls == 1);
        SX_REQUIRE(info.type == 0x40000);
        SX_REQUIRE(info.protect == 0x2);
        SX_REQUIRE(info.region_size == 0x8000);

        const blackwall::VirtualQueryCacheStats s = cache.Stats();
        SX_REQUIRE(s.hits == 2);
        SX_REQUIRE(s.misses == 2);
        SX_REQUIRE(s.evictions == 0);
        SX_REQUIRE(s.invalidations == 0);
    }

    // ------------------------------------------------------------------
    // A hit requires the same ctx: the same backend function with two ctx
    // pointers keeps two independent slots and never crosses answers.
    // ------------------------------------------------------------------
    {
        RegionConfig ctx_a{};
        ctx_a.base = kBase;
        ctx_a.size = kRegionSize;
        ctx_a.protect = 0x4;
        RegionConfig ctx_b{};
        ctx_b.base = kBase;
        ctx_b.size = 0x8000;
        ctx_b.protect = 0x20;

        blackwall::VirtualQueryRegionCache cache;
        blackwall::VirtualRegionInfo info{};
        bool hit = true;

        SX_REQUIRE(cache.Query(kBase, ConfigBackend, &ctx_a, &info, &hit).ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(ctx_a.calls == 1);
        SX_REQUIRE(info.protect == 0x4);

        SX_REQUIRE(cache.Query(kBase, ConfigBackend, &ctx_b, &info, &hit).ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(ctx_a.calls == 1);
        SX_REQUIRE(ctx_b.calls == 1);
        SX_REQUIRE(ctx_b.last_address == kBase);
        SX_REQUIRE(info.protect == 0x20);
        SX_REQUIRE(info.region_size == 0x8000);

        SX_REQUIRE(cache.Query(kBase, ConfigBackend, &ctx_a, &info, &hit).ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(ctx_a.calls == 1);
        SX_REQUIRE(info.protect == 0x4);
        SX_REQUIRE(info.region_size == kRegionSize);

        SX_REQUIRE(cache.Query(kBase, ConfigBackend, &ctx_b, &info, &hit).ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(ctx_b.calls == 1);
        SX_REQUIRE(info.protect == 0x20);
        SX_REQUIRE(info.region_size == 0x8000);

        const blackwall::VirtualQueryCacheStats s = cache.Stats();
        SX_REQUIRE(s.hits == 2);
        SX_REQUIRE(s.misses == 2);
    }

    // ------------------------------------------------------------------
    // A slot at UINTPTR_MAX (a one-byte region in the last byte of the address
    // space) is cached, hits, and is invalidated by InvalidateRange at the top.
    // ------------------------------------------------------------------
    {
        RegionConfig top{};
        top.base = UINTPTR_MAX;
        top.size = 1;
        top.protect = 0x4;

        blackwall::VirtualQueryRegionCache cache;
        blackwall::VirtualRegionInfo info{};
        bool hit = true;

        SX_REQUIRE(cache.Query(UINTPTR_MAX, ConfigBackend, &top, &info, &hit)
                          .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(top.calls == 1);
        SX_REQUIRE(info.base_address == UINTPTR_MAX);
        SX_REQUIRE(info.region_size == 1);

        SX_REQUIRE(cache.Query(UINTPTR_MAX, ConfigBackend, &top, &info, &hit)
                          .ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(top.calls == 1);

        // A non-overlapping range just below the slot leaves it cached.
        cache.InvalidateRange(UINTPTR_MAX - 1, 1);
        SX_REQUIRE(cache.Query(UINTPTR_MAX, ConfigBackend, &top, &info, &hit)
                          .ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(top.calls == 1);

        // A one-byte range at UINTPTR_MAX invalidates the slot.
        cache.InvalidateRange(UINTPTR_MAX, 1);
        SX_REQUIRE(cache.Query(UINTPTR_MAX, ConfigBackend, &top, &info, &hit)
                          .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(top.calls == 2);

        const blackwall::VirtualQueryCacheStats s = cache.Stats();
        SX_REQUIRE(s.hits == 2);
        SX_REQUIRE(s.misses == 2);
        SX_REQUIRE(s.invalidations == 2);
    }

    // ------------------------------------------------------------------
    // A cached region ending exactly at 2^64, and ranges ending at 2^64.
    // ------------------------------------------------------------------
    {
        constexpr uintptr_t kTopPage = UINTPTR_MAX - 0xFFF;  // ends at 2^64
        RegionConfig top{};
        top.base = kTopPage;
        top.size = 0x1000;
        top.protect = 0x4;

        blackwall::VirtualQueryRegionCache cache;
        blackwall::VirtualRegionInfo info{};
        bool hit = true;

        // Cache the region whose last byte is UINTPTR_MAX.
        SX_REQUIRE(cache.Query(kTopPage, ConfigBackend, &top, &info, &hit)
                          .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(top.calls == 1);
        SX_REQUIRE(info.base_address == kTopPage);
        SX_REQUIRE(info.region_size == 0x1000);

        // Its last byte is contained.
        SX_REQUIRE(cache.Query(UINTPTR_MAX, ConfigBackend, &top, &info, &hit)
                          .ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(top.calls == 1);

        // Control: a range immediately below the region leaves it cached.
        cache.InvalidateRange(kTopPage - 0x1000, 0x1000);
        SX_REQUIRE(cache.Query(kTopPage, ConfigBackend, &top, &info, &hit)
                          .ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(top.calls == 1);

        // A range ending exactly at 2^64 invalidates the slot ending at 2^64.
        cache.InvalidateRange(kTopPage, 0x1000);
        SX_REQUIRE(cache.Query(UINTPTR_MAX, ConfigBackend, &top, &info, &hit)
                          .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(top.calls == 2);

        // The miss above re-cached the region, so this one hits.
        SX_REQUIRE(cache.Query(kTopPage, ConfigBackend, &top, &info, &hit)
                          .ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(top.calls == 2);

        // A range whose inclusive end clamps at UINTPTR_MAX invalidates it.
        cache.InvalidateRange(kTopPage, UINTPTR_MAX);  // would wrap 2^64
        SX_REQUIRE(cache.Query(kTopPage, ConfigBackend, &top, &info, &hit)
                          .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(top.calls == 3);

        // A range that ends one byte below the top still covers the whole
        // region below UINTPTR_MAX and invalidates it.
        cache.InvalidateRange(0, UINTPTR_MAX);
        SX_REQUIRE(cache.Query(kTopPage, ConfigBackend, &top, &info, &hit)
                          .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(top.calls == 4);
    }

    // ------------------------------------------------------------------
    // A hit refreshes LRU order: touching the oldest slot spares it from the
    // next eviction, which takes the slot behind it.
    // ------------------------------------------------------------------
    {
        constexpr uintptr_t kRegion1 = 0x100000000ULL;
        constexpr uintptr_t kStride = 0x100000000ULL;  // 4 GiB apart
        RegionTable table{};
        blackwall::VirtualQueryRegionCache cache;
        blackwall::VirtualRegionInfo info{};
        bool hit = true;

        // Fill all 16 slots with regions 0..15.
        for (int i = 0; i < 16; ++i) {
            const uintptr_t base =
                kRegion1 + static_cast<uintptr_t>(i) * kStride;
            SX_REQUIRE(cache.Query(base, RegionBackend, &table, &info, &hit)
                              .ok());
            SX_REQUIRE(!hit);
        }

        // Hit region 0 (the oldest slot): this must make it most-recently-used.
        table.called = false;
        SX_REQUIRE(cache.Query(kRegion1, RegionBackend, &table, &info, &hit)
                          .ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(!table.called);
        SX_REQUIRE(cache.Stats().hits == 1);
        SX_REQUIRE(cache.Stats().evictions == 0);

        // Insert region 16: the eviction takes region 1 (now the LRU), not 0.
        SX_REQUIRE(cache
                       .Query(kRegion1 + 16ULL * kStride, RegionBackend,
                              &table, &info, &hit)
                       .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(cache.Stats().evictions == 1);

        // Region 0 survived the eviction and still hits.
        table.called = false;
        SX_REQUIRE(cache.Query(kRegion1, RegionBackend, &table, &info, &hit)
                          .ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(!table.called);

        // Region 1 was the LRU after the refresh and is now a miss.
        table.called = false;
        SX_REQUIRE(cache
                       .Query(kRegion1 + 1ULL * kStride, RegionBackend,
                              &table, &info, &hit)
                       .ok());
        SX_REQUIRE(!hit);
        SX_REQUIRE(table.called);
        SX_REQUIRE(table.last_address == kRegion1 + 1ULL * kStride);

        // Region 16 is cached.
        table.called = false;
        SX_REQUIRE(cache
                       .Query(kRegion1 + 16ULL * kStride, RegionBackend,
                              &table, &info, &hit)
                       .ok());
        SX_REQUIRE(hit);
        SX_REQUIRE(!table.called);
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
