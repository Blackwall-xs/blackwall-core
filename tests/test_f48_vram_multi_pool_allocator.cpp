// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F48 - the multi-pool VRAM texture allocator and the 4-class DXGI budget.
//
// What is checked here, with no device and no host API behind any of it:
//  * a texture is routed to the pool its shape names: an RTV/DSV texture to the
//    render-target pool, a texture of at most 128 KiB to the small-texture pool,
//    and everything else to the non-render-target pool;
//  * placements are aligned to the pool's own alignment (64 KiB for the two
//    large pools, 4 KiB for the small one), a block is opened only when no
//    existing block holds a hole, and a 64 MiB block is shared by many textures
//    instead of one heap being made per texture;
//  * a freed extent goes back to its block and is coalesced with its neighbours,
//    so the next placement reuses it and a run of small textures never grows a
//    block apiece;
//  * the refusals - no bytes, a texture larger than a block, and a pool whose
//    block ceiling is reached - change nothing in the pool;
//  * the 4-class budget spends the DXGI margin, evicts Cache first, then
//    Placeable, then TitleDemand, never evicts Required, and a refused reservation
//    leaves the ledger untouched;
//  * the two compose: a required reservation evicts the pooled cache and
//    placeable textures, and freeing those placements returns the pool bytes.
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <vector>

#include "blackwall/gpu/coherence.h"
#include "blackwall/kernel/xmem_mapping.h"

namespace {

using namespace blackwall;
using gpu::ClassifyTexturePool;
using gpu::TexturePoolAllocation;
using gpu::TexturePoolAllocator;
using gpu::TexturePoolClass;
using gpu::TexturePoolConfig;
using gpu::TexturePoolOutcome;
using gpu::TexturePoolRequest;

constexpr uint64_t kKiB = 1024ull;
constexpr uint64_t kMiB = 1024ull * 1024ull;

bool Aligned(uint64_t value, uint64_t alignment) { return (value % alignment) == 0; }

void TestClassification() {
    // An RT/DS texture is the render-target pool at any size, because a small
    // resource cannot carry an RTV or a DSV on the host.
    SX_REQUIRE(ClassifyTexturePool(4 * kMiB, true) == TexturePoolClass::kRenderTargetDepth);
    SX_REQUIRE(ClassifyTexturePool(8 * kKiB, true) == TexturePoolClass::kRenderTargetDepth);
    // The small pool's boundary is inclusive of the maximum and stops one byte
    // past it.
    SX_REQUIRE(ClassifyTexturePool(128 * kKiB, false) == TexturePoolClass::kSmallTexture);
    SX_REQUIRE(ClassifyTexturePool(128 * kKiB + 1, false) == TexturePoolClass::kNonRenderTarget);
    SX_REQUIRE(ClassifyTexturePool(4 * kMiB, false) == TexturePoolClass::kNonRenderTarget);
    // A zero size is not classified as small by the helper; the allocator refuses
    // it before the pool is chosen.
    SX_REQUIRE(ClassifyTexturePool(0, false) == TexturePoolClass::kNonRenderTarget);

    // The budget class each pool's bytes are charged to.
    SX_REQUIRE(gpu::TexturePoolBudgetClassOf(TexturePoolClass::kSmallTexture) ==
               VramBudgetClass::kCache);
    SX_REQUIRE(gpu::TexturePoolBudgetClassOf(TexturePoolClass::kNonRenderTarget) ==
               VramBudgetClass::kPlaceable);
    SX_REQUIRE(gpu::TexturePoolBudgetClassOf(TexturePoolClass::kRenderTargetDepth) ==
               VramBudgetClass::kTitleDemand);
}

void TestNonRenderTargetPacksOneBlock() {
    TexturePoolAllocator pools;
    TexturePoolAllocation first;
    TexturePoolAllocation second;
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{1, 1 * kMiB, false}, first) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{2, 2 * kMiB, false}, second) ==
               TexturePoolOutcome::Placed);

    // Both are non-render-target textures and both live in the first block, one
    // after the other at the 64 KiB placement alignment.
    SX_REQUIRE(first.pool == TexturePoolClass::kNonRenderTarget);
    SX_REQUIRE(second.pool == TexturePoolClass::kNonRenderTarget);
    SX_REQUIRE(first.block == 0);
    SX_REQUIRE(second.block == 0);
    SX_REQUIRE(first.offset == 0);
    SX_REQUIRE(second.offset == 1 * kMiB);
    SX_REQUIRE(Aligned(first.offset, gpu::kTexturePlacementAlignment));
    SX_REQUIRE(Aligned(second.offset, gpu::kTexturePlacementAlignment));
    SX_REQUIRE(first.block_bytes == gpu::kTexturePoolBlockBytes);

    const auto usage = pools.Usage(TexturePoolClass::kNonRenderTarget);
    SX_REQUIRE(usage.blocks == 1);
    SX_REQUIRE(usage.used_bytes == 3 * kMiB);
    SX_REQUIRE(pools.UsedBytes() == 3 * kMiB);
    SX_REQUIRE(pools.BlockBytes() == gpu::kTexturePoolBlockBytes);
}

void TestSmallPoolSuballocates() {
    TexturePoolAllocator pools;
    // Ten 8 KiB textures are the same size and pack sixteen to a 64 KiB run at the
    // 4 KiB small alignment.
    std::vector<TexturePoolAllocation> out;
    uint64_t expected_offset = 0;
    for (uint64_t i = 0; i < 10; ++i) {
        TexturePoolAllocation allocation;
        SX_REQUIRE(pools.Allocate(TexturePoolRequest{100 + i, 8 * kKiB, false}, allocation) ==
                   TexturePoolOutcome::Placed);
        SX_REQUIRE(allocation.pool == TexturePoolClass::kSmallTexture);
        SX_REQUIRE(allocation.block == 0);
        SX_REQUIRE(allocation.alignment == gpu::kSmallTexturePlacementAlignment);
        SX_REQUIRE(allocation.offset == expected_offset);
        SX_REQUIRE(Aligned(allocation.offset, gpu::kSmallTexturePlacementAlignment));
        expected_offset += 8 * kKiB;
        out.push_back(allocation);
    }
    SX_REQUIRE(pools.Usage(TexturePoolClass::kSmallTexture).blocks == 1);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kSmallTexture).used_bytes == 80 * kKiB);

    // A 4 KiB request between two 8 KiB ones is aligned to 4 KiB and gets its own
    // slot without moving anything.
    TexturePoolAllocation odd;
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{200, 4 * kKiB, false}, odd) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(odd.offset == 80 * kKiB);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kSmallTexture).used_bytes == 84 * kKiB);
}

void TestRenderTargetPoolIsSeparate() {
    TexturePoolAllocator pools;
    TexturePoolAllocation sampled;
    TexturePoolAllocation depth;
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{1, 4 * kMiB, false}, sampled) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{2, 4 * kMiB, true}, depth) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(sampled.pool == TexturePoolClass::kNonRenderTarget);
    SX_REQUIRE(depth.pool == TexturePoolClass::kRenderTargetDepth);
    // The RT/DS texture opens its own block, so its offset is zero and the
    // non-render-target pool is untouched.
    SX_REQUIRE(depth.block == 0);
    SX_REQUIRE(depth.offset == 0);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kNonRenderTarget).used_bytes == 4 * kMiB);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kRenderTargetDepth).used_bytes == 4 * kMiB);
    SX_REQUIRE(pools.BlockBytes() == 2 * gpu::kTexturePoolBlockBytes);
}

void TestFreeReusesAndCoalesces() {
    TexturePoolConfig config;
    config.non_rt_block_bytes = 8 * kMiB;
    TexturePoolAllocator pools(config);

    TexturePoolAllocation a{};
    TexturePoolAllocation b{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{1, 1 * kMiB, false}, a) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{2, 1 * kMiB, false}, b) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(a.offset == 0);
    SX_REQUIRE(b.offset == 1 * kMiB);

    // Freeing the first leaves a one MiB hole that the next placement reuses
    // instead of opening a block or placing past the live one.
    SX_REQUIRE(pools.Free(1));
    SX_REQUIRE(!pools.Contains(1));
    TexturePoolAllocation c{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{3, 1 * kMiB, false}, c) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(c.offset == 0);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kNonRenderTarget).blocks == 1);

    // Free both 1 MiB placements beside each other and a 2 MiB request reuses the
    // coalesced extent at zero.
    SX_REQUIRE(pools.Free(3));
    SX_REQUIRE(pools.Free(2));
    TexturePoolAllocation d{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{4, 2 * kMiB, false}, d) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(d.offset == 0);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kNonRenderTarget).blocks == 1);
    SX_REQUIRE(pools.UsedBytes() == 2 * kMiB);

    // Freeing an unknown id is a no-op.
    SX_REQUIRE(!pools.Free(999));
}

void TestSpillsToSecondBlock() {
    TexturePoolConfig config;
    config.non_rt_block_bytes = 1 * kMiB;
    TexturePoolAllocator pools(config);

    TexturePoolAllocation first{};
    TexturePoolAllocation second{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{1, 1 * kMiB, false}, first) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(first.block == 0);
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{2, 1 * kMiB, false}, second) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(second.block == 1);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kNonRenderTarget).blocks == 2);

    // A smaller request still fits a freed block before a new one is opened.
    SX_REQUIRE(pools.Free(1));
    TexturePoolAllocation half{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{3, 512 * kKiB, false}, half) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(half.block == 0);
    SX_REQUIRE(half.offset == 0);
}

void TestRefusals() {
    TexturePoolConfig config;
    config.non_rt_block_bytes = 4 * kMiB;
    config.max_blocks_per_pool = 1;
    TexturePoolAllocator pools(config);

    // No bytes.
    TexturePoolAllocation out;
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{1, 0, false}, out) ==
               TexturePoolOutcome::Invalid);
    SX_REQUIRE(out.size == 0);
    // A texture larger than a fixed block has no block to sit in.
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{2, 4 * kMiB + 1, false}, out) ==
               TexturePoolOutcome::Invalid);
    // A bounded pool refuses a request it cannot place rather than growing.
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{3, 4 * kMiB, false}, out) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{4, 4 * kMiB, false}, out) ==
               TexturePoolOutcome::OutOfMemory);
    // The refusal changed nothing: one block and one placement.
    SX_REQUIRE(pools.Usage(TexturePoolClass::kNonRenderTarget).blocks == 1);
    SX_REQUIRE(pools.AllocationCount() == 1);
    const auto stats = pools.GetStats();
    SX_REQUIRE(stats.refused_invalid == 2);
    SX_REQUIRE(stats.refused_ceiling == 1);

    // A non-power-of-two alignment is refused rather than rounded.
    TexturePoolConfig bad;
    bad.non_rt_alignment = 3 * kKiB;
    TexturePoolAllocator broken(bad);
    SX_REQUIRE(broken.Allocate(TexturePoolRequest{5, 1 * kMiB, false}, out) ==
               TexturePoolOutcome::Invalid);
}

void TestBudgetLimit() {
    VramBudgetInfo info;
    VramBudgetOptions options;
    options.margin_permille = 900;
    // No budget and no ceiling is an unknown pool.
    SX_REQUIRE(VramBudgetLimit(info, options) == 0);
    // A ceiling stands in for a device that answers no budget, and the margin is
    // the share of it the tracker hands out (90% here, not 900 MiB).
    options.hard_ceiling_bytes = 1 * 1024 * kMiB;
    SX_REQUIRE(VramBudgetLimit(info, options) == (1 * 1024 * kMiB) * 900 / 1000);
    // The budget wins when the device answers one, and a margin above one
    // thousand is the whole budget.
    info.budget_bytes = 8 * 1024 * kMiB;
    SX_REQUIRE(VramBudgetLimit(info, options) == 8 * 1024 * kMiB * 900 / 1000);
    VramBudgetOptions whole;
    whole.margin_permille = 3000;
    SX_REQUIRE(VramBudgetLimit(info, whole) == 8 * 1024 * kMiB);
    // A huge budget does not overflow the split.
    info.budget_bytes = (1ull << 42);
    SX_REQUIRE(VramBudgetLimit(info, whole) == (1ull << 42));
}

void TestBudgetClassesAndEviction() {
    const uint64_t giB = 1024 * kMiB;
    VramBudgetInfo info;
    info.budget_bytes = 1 * giB;
    VramBudgetOptions options;
    options.margin_permille = 1000;  // the whole budget, so the arithmetic is exact
    VramBudgetTracker budget(options);
    budget.Configure(info, options);

    // Within the limit, nothing is evicted.
    VramBudgetPlan early = budget.Reserve(VramBudgetClass::kCache, 1, 400 * kMiB);
    SX_REQUIRE(early.admit);
    SX_REQUIRE(early.evicted.empty());
    SX_REQUIRE(budget.UsedBytes() == 400 * kMiB);

    SX_REQUIRE(budget.Reserve(VramBudgetClass::kPlaceable, 2, 400 * kMiB).admit);
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kTitleDemand, 3, 100 * kMiB).admit);
    SX_REQUIRE(budget.UsedBytes() == 900 * kMiB);

    // A required reservation over the limit evicts Cache first, oldest first, and
    // stops as soon as the request fits: the 400 MiB cache reservation covers the
    // 176 MiB overflow, so the placeable and title-demand reservations survive.
    VramBudgetPlan required = budget.Reserve(VramBudgetClass::kRequired, 4, 300 * kMiB);
    SX_REQUIRE(required.admit);
    SX_REQUIRE(required.evicted.size() == 1);
    SX_REQUIRE(required.evicted[0].id == 1);
    SX_REQUIRE(required.evicted[0].cls == VramBudgetClass::kCache);
    SX_REQUIRE(required.evicted_total == 400 * kMiB);
    SX_REQUIRE(required.evicted_by_class[static_cast<size_t>(VramBudgetClass::kCache)] == 400 * kMiB);
    SX_REQUIRE(budget.UsedBytes() == 800 * kMiB);
    SX_REQUIRE(budget.UsedBytes(VramBudgetClass::kRequired) == 300 * kMiB);
    // The evicted reservation is gone whether or not the caller has freed it, so a
    // late release answers false.
    SX_REQUIRE(!budget.Release(1));
    SX_REQUIRE(budget.Release(4));

    // A cache reservation cannot evict anything: it is the lowest class, so it is
    // refused rather than evicting a class below it (there is none).
    VramBudgetTracker cache_only(options);
    cache_only.Configure(info, options);
    SX_REQUIRE(cache_only.Reserve(VramBudgetClass::kPlaceable, 10, 600 * kMiB).admit);
    SX_REQUIRE(cache_only.Reserve(VramBudgetClass::kCache, 11, 400 * kMiB).admit);
    VramBudgetPlan refused = cache_only.Reserve(VramBudgetClass::kCache, 12, 100 * kMiB);
    SX_REQUIRE(!refused.admit);
    SX_REQUIRE(refused.shortfall_bytes == 76 * kMiB);
    SX_REQUIRE(refused.evicted.empty());
    // The refused request left the ledger untouched.
    SX_REQUIRE(cache_only.UsedBytes() == 1000 * kMiB);

    // A required reservation evicts title demand, but a title-demand reservation
    // does not evict another title-demand one.
    VramBudgetTracker demand(options);
    demand.Configure(info, options);
    SX_REQUIRE(demand.Reserve(VramBudgetClass::kTitleDemand, 20, 500 * kMiB).admit);
    VramBudgetPlan keep = demand.Reserve(VramBudgetClass::kRequired, 21, 600 * kMiB);
    SX_REQUIRE(keep.admit);
    SX_REQUIRE(keep.evicted.size() == 1);
    SX_REQUIRE(keep.evicted[0].id == 20);
    SX_REQUIRE(demand.UsedBytes() == 600 * kMiB);

    VramBudgetTracker demand_only(options);
    demand_only.Configure(info, options);
    SX_REQUIRE(demand_only.Reserve(VramBudgetClass::kTitleDemand, 30, 600 * kMiB).admit);
    VramBudgetPlan stalled = demand_only.Reserve(VramBudgetClass::kTitleDemand, 31, 500 * kMiB);
    SX_REQUIRE(!stalled.admit);
    SX_REQUIRE(stalled.shortfall_bytes == 76 * kMiB);
    SX_REQUIRE(demand_only.UsedBytes() == 600 * kMiB);
}

void TestBudgetRefusals() {
    const uint64_t giB = 1024 * kMiB;
    VramBudgetInfo info;
    info.budget_bytes = 1 * giB;
    VramBudgetOptions options;
    options.margin_permille = 1000;

    VramBudgetTracker budget(options);
    budget.Configure(info, options);

    // A request larger than the whole limit is refused instead of evicting
    // everything and still not fitting.
    VramBudgetPlan too_big = budget.Reserve(VramBudgetClass::kRequired, 1, 2 * giB);
    SX_REQUIRE(!too_big.admit);
    SX_REQUIRE(too_big.shortfall_bytes == 1 * giB);
    SX_REQUIRE(budget.UsedBytes() == 0);
    SX_REQUIRE(budget.ReservationCount() == 0);

    // Even after evicting every class it may evict, a request can still be short,
    // and that refusal changes nothing. A required reservation cannot evict
    // required, so 900 MiB over a held 300 MiB required is 176 MiB short.
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kRequired, 2, 300 * kMiB).admit);
    VramBudgetPlan short_plan = budget.Reserve(VramBudgetClass::kRequired, 3, 900 * kMiB);
    SX_REQUIRE(!short_plan.admit);
    SX_REQUIRE(short_plan.shortfall_bytes == 176 * kMiB);
    SX_REQUIRE(budget.UsedBytes() == 300 * kMiB);

    // The plan-only call decides the same way and never touches the ledger.
    VramBudgetPlan planned = budget.Plan(VramBudgetClass::kRequired, 900 * kMiB);
    SX_REQUIRE(!planned.admit);
    SX_REQUIRE(planned.limit_bytes == 1 * giB);
    SX_REQUIRE(budget.UsedBytes() == 300 * kMiB);

    const auto stats = budget.GetStats();
    SX_REQUIRE(stats.refused == 2);
    SX_REQUIRE(stats.reservations == 1);
}

void TestBudgetConfigureShrinks() {
    const uint64_t giB = 1024 * kMiB;
    VramBudgetInfo info;
    info.budget_bytes = 1 * giB;
    VramBudgetOptions options;
    options.margin_permille = 1000;
    VramBudgetTracker budget(options);
    budget.Configure(info, options);
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kCache, 1, 500 * kMiB).admit);

    // The device reports a smaller budget, and the ledger keeps what it holds; the
    // next reservation is the one that pays for the gap.
    info.budget_bytes = 300 * kMiB;
    budget.Configure(info, options);
    SX_REQUIRE(budget.UsedBytes() == 500 * kMiB);
    SX_REQUIRE(budget.LimitBytes() == 300 * kMiB);
    VramBudgetPlan shrunk = budget.Reserve(VramBudgetClass::kTitleDemand, 2, 100 * kMiB);
    SX_REQUIRE(shrunk.admit);
    SX_REQUIRE(shrunk.evicted.size() == 1);
    SX_REQUIRE(shrunk.evicted[0].id == 1);
    SX_REQUIRE(budget.UsedBytes() == 100 * kMiB);
    SX_REQUIRE(budget.Info().budget_bytes == 300 * kMiB);
}

void TestPoolsIntoBudget() {
    // The pools and the budget compose: a required reservation evicts the pooled
    // cache and placeable textures, and freeing those placements returns the pool
    // bytes the eviction named.
    TexturePoolAllocator pools;
    std::vector<uint64_t> small_ids;
    for (uint64_t i = 0; i < 3; ++i) {
        TexturePoolAllocation allocation;
        SX_REQUIRE(pools.Allocate(TexturePoolRequest{100 + i, 8 * kKiB, false}, allocation) ==
                   TexturePoolOutcome::Placed);
        SX_REQUIRE(allocation.pool == TexturePoolClass::kSmallTexture);
        small_ids.push_back(100 + i);
    }
    // A texture past the 128 KiB small-texture ceiling takes the non-RT pool, and
    // one under a block fits it.
    TexturePoolAllocation large;
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{200, 40 * kMiB, false}, large) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(large.pool == TexturePoolClass::kNonRenderTarget);

    const uint64_t held_by_pools = pools.UsedBytes();
    SX_REQUIRE(held_by_pools == 24 * kKiB + 40 * kMiB);

    const uint64_t giB = 1024 * kMiB;
    VramBudgetInfo info;
    info.budget_bytes = 1 * giB;
    VramBudgetOptions options;
    options.margin_permille = 1000;
    VramBudgetTracker budget(options);
    budget.Configure(info, options);

    // Charge each placement to its pool's class.
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kCache, 100, 8 * kKiB).admit);
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kCache, 101, 8 * kKiB).admit);
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kCache, 102, 8 * kKiB).admit);
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kPlaceable, 200, 40 * kMiB).admit);
    SX_REQUIRE(budget.UsedBytes() == held_by_pools);

    // A full-budget required reservation evicts the cache first, then the
    // placeable, and admits with the exact bytes it needed.
    VramBudgetPlan plan = budget.Reserve(VramBudgetClass::kRequired, 300, 1 * giB);
    SX_REQUIRE(plan.admit);
    SX_REQUIRE(plan.evicted.size() == 4);
    // The three small textures are evicted before the placeable one.
    SX_REQUIRE(plan.evicted[0].cls == VramBudgetClass::kCache);
    SX_REQUIRE(plan.evicted[1].cls == VramBudgetClass::kCache);
    SX_REQUIRE(plan.evicted[2].cls == VramBudgetClass::kCache);
    SX_REQUIRE(plan.evicted[3].id == 200);
    SX_REQUIRE(plan.evicted[3].cls == VramBudgetClass::kPlaceable);
    SX_REQUIRE(plan.evicted_total >= held_by_pools);
    SX_REQUIRE(budget.UsedBytes() == 1 * giB);

    // Free exactly what the plan named, then confirm the pool bytes are gone.
    for (const VramEvictedReservation& evicted : plan.evicted) {
        SX_REQUIRE(pools.Free(evicted.id));
        SX_REQUIRE(!pools.Contains(evicted.id));
    }
    SX_REQUIRE(pools.UsedBytes() == 0);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kSmallTexture).used_bytes == 0);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kNonRenderTarget).used_bytes == 0);
}

}  // namespace

int main() {
    TestClassification();
    TestNonRenderTargetPacksOneBlock();
    TestSmallPoolSuballocates();
    TestRenderTargetPoolIsSeparate();
    TestFreeReusesAndCoalesces();
    TestSpillsToSecondBlock();
    TestRefusals();
    TestBudgetLimit();
    TestBudgetClassesAndEviction();
    TestBudgetRefusals();
    TestBudgetConfigureShrinks();
    TestPoolsIntoBudget();
    std::printf("test_f48_vram_multi_pool_allocator: ok\n");
    return 0;
}
