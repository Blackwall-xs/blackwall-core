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
//  * a budget that shrank is reclaimed with no new request (`Reclaim`), which
//    walks the same rank order and answers what it could not free, and
//    re-reserving a live id replaces it instead of double counting it;
//  * the two compose: a required reservation evicts the pooled cache and
//    placeable textures, `TexturePoolAllocator::Evict` turns the plan's ids into
//    freed bytes, and the blocks the frees emptied are trimmed;
//  * a block that frees its last texture is reported as idle VRAM and given back
//    by `Trim`, while the placements that remain keep their addresses, and an id
//    that is already live is refused rather than shadowing the first placement.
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
using gpu::TexturePoolTrimStats;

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

void TestDuplicateIdRefused() {
    TexturePoolAllocator pools;
    TexturePoolAllocation first{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{1, 8 * kKiB, false}, first) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(first.pool == TexturePoolClass::kSmallTexture);

    // The same id again is refused before the pool is touched, whatever the size
    // and whichever pool it would take, so `Free` keeps naming exactly one
    // placement.
    TexturePoolAllocation clash{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{1, 4 * kMiB, false}, clash) ==
               TexturePoolOutcome::DuplicateId);
    SX_REQUIRE(clash.size == 0);
    SX_REQUIRE(pools.AllocationCount() == 1);
    SX_REQUIRE(pools.UsedBytes() == 8 * kKiB);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kNonRenderTarget).blocks == 0);

    const auto stats = pools.GetStats();
    SX_REQUIRE(stats.refused_duplicate == 1);
    SX_REQUIRE(stats.refused_invalid == 0);

    // Once freed the id is free to use again, and it lands in the hole it left.
    SX_REQUIRE(pools.Free(1));
    TexturePoolAllocation reused{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{1, 8 * kKiB, false}, reused) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(reused.offset == first.offset);
}

void TestIdleBlocksAndTrim() {
    TexturePoolConfig config;
    config.non_rt_block_bytes = 1 * kMiB;
    config.small_block_bytes = 64 * kKiB;
    TexturePoolAllocator pools(config);

    TexturePoolAllocation a{};
    TexturePoolAllocation b{};
    TexturePoolAllocation small{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{1, 1 * kMiB, false}, a) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{2, 1 * kMiB, false}, b) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{3, 8 * kKiB, false}, small) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(b.block == 1);
    SX_REQUIRE(pools.BlockBytes() == 2 * kMiB + 64 * kKiB);
    SX_REQUIRE(pools.IdleBlockBytes() == 0);

    // Freeing the only texture of the second block makes it idle but does not
    // release it: the bytes are reported, and the block is still there for the
    // next placement.
    SX_REQUIRE(pools.Free(2));
    SX_REQUIRE(pools.IdleBlockBytes(TexturePoolClass::kNonRenderTarget) == 1 * kMiB);
    SX_REQUIRE(pools.IdleBlockBytes() == 1 * kMiB);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kNonRenderTarget).blocks == 2);

    // A trim releases exactly the idle block and nothing that holds a placement.
    const TexturePoolTrimStats trimmed = pools.Trim();
    SX_REQUIRE(trimmed.blocks_released == 1);
    SX_REQUIRE(trimmed.bytes_released == 1 * kMiB);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kNonRenderTarget).blocks == 1);
    SX_REQUIRE(pools.BlockBytes() == 1 * kMiB + 64 * kKiB);
    SX_REQUIRE(pools.IdleBlockBytes() == 0);
    // The live placements keep their ids and their bytes.
    SX_REQUIRE(pools.Contains(1));
    SX_REQUIRE(pools.Contains(3));
    SX_REQUIRE(pools.UsedBytes() == 1 * kMiB + 8 * kKiB);

    // A second trim with nothing idle releases nothing.
    const TexturePoolTrimStats again = pools.Trim();
    SX_REQUIRE(again.blocks_released == 0);
    SX_REQUIRE(again.bytes_released == 0);

    // The surviving placement sits in the block that is now block 0 of its pool: a
    // trim renumbers the blocks after a released one and never moves a placement.
    // A request that does not fit beside it opens a new block after it.
    TexturePoolAllocation third{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{4, 512 * kKiB, false}, third) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(third.block == 1);
    SX_REQUIRE(third.offset == 0);
    SX_REQUIRE(pools.Free(1));
    SX_REQUIRE(pools.Free(4));
    SX_REQUIRE(pools.IdleBlockBytes(TexturePoolClass::kNonRenderTarget) == 2 * kMiB);
    // The small block still carries a live texture, so only the two non-render-target
    // blocks are given back.
    const TexturePoolTrimStats last = pools.Trim();
    SX_REQUIRE(last.blocks_released == 2);
    SX_REQUIRE(last.bytes_released == 2 * kMiB);
    SX_REQUIRE(pools.BlockBytes() == 64 * kKiB);
    SX_REQUIRE(pools.UsedBytes() == 8 * kKiB);
    SX_REQUIRE(pools.AllocationCount() == 1);

    const auto stats = pools.GetStats();
    SX_REQUIRE(stats.blocks_trimmed == 3);
    SX_REQUIRE(stats.trimmed_bytes == 3 * kMiB);
}

void TestEvictFromPlan() {
    TexturePoolConfig config;
    config.small_block_bytes = 64 * kKiB;
    config.non_rt_block_bytes = 1 * kMiB;
    TexturePoolAllocator pools(config);

    // Two small textures share one small block, so freeing only one of them does
    // not empty it; the non-render-target texture is alone in its block.
    TexturePoolAllocation small_a{};
    TexturePoolAllocation small_b{};
    TexturePoolAllocation large{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{10, 8 * kKiB, false}, small_a) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{11, 8 * kKiB, false}, small_b) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{20, 512 * kKiB, false}, large) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(pools.BlockBytes() == 64 * kKiB + 1 * kMiB);

    // A budget plan that evicts the cache and the placeable reservation.
    VramBudgetPlan plan;
    plan.admit = true;
    VramEvictedReservation one;
    one.id = 10;
    one.cls = VramBudgetClass::kCache;
    one.bytes = 8 * kKiB;
    VramEvictedReservation two;
    two.id = 20;
    two.cls = VramBudgetClass::kPlaceable;
    two.bytes = 512 * kKiB;
    plan.evicted.push_back(one);
    plan.evicted.push_back(two);
    plan.evicted_total = 520 * kKiB;

    TexturePoolTrimStats trimmed;
    const uint64_t freed = pools.Evict(plan, &trimmed);
    SX_REQUIRE(freed == 520 * kKiB);
    SX_REQUIRE(!pools.Contains(10));
    SX_REQUIRE(!pools.Contains(20));
    // The small block still holds one texture, so it stays; the block the large
    // texture emptied is trimmed.
    SX_REQUIRE(trimmed.blocks_released == 1);
    SX_REQUIRE(trimmed.bytes_released == 1 * kMiB);
    SX_REQUIRE(pools.BlockBytes() == 64 * kKiB);
    SX_REQUIRE(pools.UsedBytes() == 8 * kKiB);

    // An id the pool does not hold, or one a plan names twice, is skipped and not
    // counted twice.
    VramBudgetPlan foreign;
    VramEvictedReservation unknown;
    unknown.id = 999;
    unknown.cls = VramBudgetClass::kCache;
    unknown.bytes = 8 * kKiB;
    foreign.evicted.push_back(unknown);
    foreign.evicted.push_back(unknown);
    SX_REQUIRE(pools.Evict(foreign) == 0);
    SX_REQUIRE(pools.UsedBytes() == 8 * kKiB);
}

void TestBudgetReclaim() {
    // A one-thousand MiB device, so the reservations below spend it exactly.
    const uint64_t whole = 1000 * kMiB;
    VramBudgetInfo info;
    info.budget_bytes = whole;
    VramBudgetOptions options;
    options.margin_permille = 1000;
    VramBudgetTracker budget(options);
    budget.Configure(info, options);

    SX_REQUIRE(budget.Reserve(VramBudgetClass::kCache, 1, 200 * kMiB).admit);
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kCache, 2, 200 * kMiB).admit);
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kPlaceable, 3, 300 * kMiB).admit);
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kTitleDemand, 4, 200 * kMiB).admit);
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kRequired, 5, 100 * kMiB).admit);
    SX_REQUIRE(budget.UsedBytes() == whole);

    // Nothing is over the limit, so no reclaim is needed and nothing is named.
    SX_REQUIRE(budget.PlanReclaim(VramBudgetClass::kRequired).evicted.empty());
    SX_REQUIRE(budget.Reclaim(VramBudgetClass::kRequired).evicted.empty());
    SX_REQUIRE(budget.UsedBytes() == whole);

    // The device reports 400 MiB: 600 MiB has to go. A reclaim bounded at
    // title-demand evicts the two cache reservations and then the placeable one,
    // oldest first, and leaves title demand and required alone.
    info.budget_bytes = 400 * kMiB;
    budget.Configure(info, options);
    const VramBudgetPlan planned = budget.PlanReclaim(VramBudgetClass::kTitleDemand);
    SX_REQUIRE(planned.admit);
    SX_REQUIRE(planned.limit_bytes == 400 * kMiB);
    SX_REQUIRE(planned.evicted.size() == 3);
    SX_REQUIRE(planned.evicted[0].id == 1);
    SX_REQUIRE(planned.evicted[1].id == 2);
    SX_REQUIRE(planned.evicted[2].id == 3);
    SX_REQUIRE(planned.evicted_total == 700 * kMiB);
    SX_REQUIRE(planned.evicted_by_class[static_cast<size_t>(VramBudgetClass::kCache)] ==
               400 * kMiB);
    SX_REQUIRE(planned.shortfall_bytes == 0);
    // The plan did not touch the ledger; the apply does.
    SX_REQUIRE(budget.UsedBytes() == whole);

    const VramBudgetPlan applied = budget.Reclaim(VramBudgetClass::kTitleDemand);
    SX_REQUIRE(applied.evicted.size() == 3);
    SX_REQUIRE(budget.UsedBytes() == 300 * kMiB);
    SX_REQUIRE(budget.UsedBytes(VramBudgetClass::kCache) == 0);
    SX_REQUIRE(budget.UsedBytes(VramBudgetClass::kTitleDemand) == 200 * kMiB);
    SX_REQUIRE(budget.UsedBytes(VramBudgetClass::kRequired) == 100 * kMiB);
    // The required reservation is still live and releaseable.
    SX_REQUIRE(budget.Release(5));

    // A reclaim bounded at cache names nothing: cache cannot evict itself, and the
    // shortfall is the whole gap.
    VramBudgetTracker tight(options);
    tight.Configure(info, options);
    SX_REQUIRE(tight.Reserve(VramBudgetClass::kCache, 10, 300 * kMiB).admit);
    SX_REQUIRE(tight.Reserve(VramBudgetClass::kRequired, 11, 100 * kMiB).admit);
    info.budget_bytes = 200 * kMiB;
    tight.Configure(info, options);
    const VramBudgetPlan empty = tight.Reclaim(VramBudgetClass::kCache);
    SX_REQUIRE(empty.evicted.empty());
    SX_REQUIRE(empty.shortfall_bytes == 200 * kMiB);
    SX_REQUIRE(tight.UsedBytes() == 400 * kMiB);

    // A reclaim bounded at required walks every evictable class and stops as soon
    // as the ledger is back under the limit: the 300 MiB cache reservation covers
    // the 300 MiB gap, so the required reservation survives.
    info.budget_bytes = 100 * kMiB;
    tight.Configure(info, options);
    const VramBudgetPlan partial = tight.Reclaim(VramBudgetClass::kRequired);
    SX_REQUIRE(partial.admit);
    SX_REQUIRE(partial.evicted.size() == 1);
    SX_REQUIRE(partial.evicted[0].cls == VramBudgetClass::kCache);
    SX_REQUIRE(partial.evicted_total == 300 * kMiB);
    SX_REQUIRE(partial.shortfall_bytes == 0);
    SX_REQUIRE(tight.UsedBytes() == 100 * kMiB);

    // Past the required class there is nothing left to give, so a reclaim that
    // cannot close the gap still returns what it can and names the rest.
    info.budget_bytes = 50 * kMiB;
    tight.Configure(info, options);
    const VramBudgetPlan stuck = tight.Reclaim(VramBudgetClass::kRequired);
    SX_REQUIRE(stuck.admit);
    SX_REQUIRE(stuck.evicted.empty());
    SX_REQUIRE(stuck.shortfall_bytes == 50 * kMiB);
    SX_REQUIRE(tight.UsedBytes() == 100 * kMiB);

    // An unknown budget reclaims nothing at all.
    VramBudgetInfo unknown;
    VramBudgetTracker open(options);
    open.Configure(unknown, options);
    SX_REQUIRE(open.Reserve(VramBudgetClass::kRequired, 20, whole).admit);
    SX_REQUIRE(open.Reclaim(VramBudgetClass::kRequired).evicted.empty());
    SX_REQUIRE(open.UsedBytes() == whole);

    const auto stats = budget.GetStats();
    SX_REQUIRE(stats.reclaims == 1);
    SX_REQUIRE(stats.reclaimed_bytes == 700 * kMiB);
}

void TestBudgetReplacesLiveId() {
    const uint64_t giB = 1024 * kMiB;
    VramBudgetInfo info;
    info.budget_bytes = 1 * giB;
    VramBudgetOptions options;
    options.margin_permille = 1000;
    VramBudgetTracker budget(options);
    budget.Configure(info, options);

    SX_REQUIRE(budget.Reserve(VramBudgetClass::kPlaceable, 1, 400 * kMiB).admit);
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kCache, 2, 400 * kMiB).admit);
    SX_REQUIRE(budget.UsedBytes() == 800 * kMiB);

    // Re-reserving the same id at a larger size measures the replacement, not the
    // old reservation plus the new one, and does not evict the reservation that is
    // being replaced.
    const VramBudgetPlan grown = budget.Reserve(VramBudgetClass::kPlaceable, 1, 600 * kMiB);
    SX_REQUIRE(grown.admit);
    SX_REQUIRE(grown.evicted.empty());
    SX_REQUIRE(budget.UsedBytes() == 1000 * kMiB);
    SX_REQUIRE(budget.ReservationCount() == 2);

    // A replacement larger than the whole limit cannot fit even an empty ledger,
    // so it is refused, and the reservation it would have replaced is put back
    // exactly where it was: the ledger and the count are what they were before.
    const VramBudgetPlan refused = budget.Reserve(VramBudgetClass::kPlaceable, 1, 1100 * kMiB);
    SX_REQUIRE(!refused.admit);
    SX_REQUIRE(budget.UsedBytes() == 1000 * kMiB);
    SX_REQUIRE(budget.UsedBytes(VramBudgetClass::kPlaceable) == 600 * kMiB);
    SX_REQUIRE(budget.ReservationCount() == 2);
    SX_REQUIRE(budget.UsedBytes(VramBudgetClass::kCache) == 400 * kMiB);

    // Shrinking a reservation returns the difference to the ledger.
    SX_REQUIRE(budget.Reserve(VramBudgetClass::kPlaceable, 1, 100 * kMiB).admit);
    SX_REQUIRE(budget.UsedBytes() == 500 * kMiB);
    SX_REQUIRE(budget.UsedBytes(VramBudgetClass::kPlaceable) == 100 * kMiB);

    const auto stats = budget.GetStats();
    SX_REQUIRE(stats.replaced == 2);
    SX_REQUIRE(stats.reservations == 4);
    SX_REQUIRE(stats.refused == 1);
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
    TestBudgetReclaim();
    TestBudgetReplacesLiveId();
    TestDuplicateIdRefused();
    TestIdleBlocksAndTrim();
    TestEvictFromPlan();
    TestPoolsIntoBudget();
    std::printf("test_f48_vram_multi_pool_allocator: ok\n");
    return 0;
}
