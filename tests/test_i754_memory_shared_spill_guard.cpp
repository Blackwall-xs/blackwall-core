// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #754: the opt-in shared-memory spill guard. Device-free: the guard
// value type, its switch-off no-op, the hold/refusal/release decisions, the
// stats-line fragment, and the three allocation paths of the texture pool and
// the VRAM slab pool that consult the guard before a new committed allocation.
#include "sx_check.h"

#include <cstdint>
#include <string>

#include "blackwall/gpu/coherence.h"

namespace {

using blackwall::gpu::FormatSharedMemorySpillGuardStats;
using blackwall::gpu::SharedMemorySpillDecision;
using blackwall::gpu::SharedMemorySpillGuard;
using blackwall::gpu::SharedMemorySpillGuardConfig;
using blackwall::gpu::SharedMemorySpillGuardStats;
using blackwall::gpu::TexturePoolAllocation;
using blackwall::gpu::TexturePoolAllocator;
using blackwall::gpu::TexturePoolConfig;
using blackwall::gpu::TexturePoolOutcome;
using blackwall::gpu::TexturePoolRequest;
using blackwall::gpu::VramSlabBlock;
using blackwall::gpu::VramSlabPool;
using blackwall::gpu::kVramSlabBytes;

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kKiB = 1024ull;

SharedMemorySpillGuardConfig ArmedConfig(uint64_t budget) {
    SharedMemorySpillGuardConfig config;
    config.card_budget_bytes = budget;
    config.enabled = true;
    return config;
}

void TestSwitchAndDecisionNames() {
    SX_REQUIRE(blackwall::gpu::SharedMemorySpillGuardSwitchIsOn("1"));
    SX_REQUIRE(!blackwall::gpu::SharedMemorySpillGuardSwitchIsOn(nullptr));
    SX_REQUIRE(!blackwall::gpu::SharedMemorySpillGuardSwitchIsOn(""));
    SX_REQUIRE(!blackwall::gpu::SharedMemorySpillGuardSwitchIsOn("0"));
    SX_REQUIRE(!blackwall::gpu::SharedMemorySpillGuardSwitchIsOn("on"));
    SX_REQUIRE(!blackwall::gpu::SharedMemorySpillGuardSwitchIsOn("true"));
    SX_REQUIRE(!blackwall::gpu::SharedMemorySpillGuardSwitchIsOn(" 1"));
    SX_REQUIRE(!blackwall::gpu::SharedMemorySpillGuardSwitchIsOn("11"));

    SX_REQUIRE(std::string(blackwall::gpu::SharedMemorySpillDecisionName(
                   SharedMemorySpillDecision::kAllow)) == "allow");
    SX_REQUIRE(std::string(blackwall::gpu::SharedMemorySpillDecisionName(
                   SharedMemorySpillDecision::kHold)) == "hold");
    SX_REQUIRE(std::string(blackwall::gpu::SharedMemorySpillDecisionName(
                   SharedMemorySpillDecision::kRefuse)) == "refuse");
    SX_REQUIRE(std::string(blackwall::gpu::TexturePoolOutcomeName(TexturePoolOutcome::Held)) ==
               "held");
    SX_REQUIRE(std::string(blackwall::gpu::TexturePoolOutcomeName(
                   TexturePoolOutcome::GuardRefused)) == "guard-refused");

    // The trigger defaults to the card budget and the release mark to 90 percent
    // of the trigger. An explicit trigger above the budget and a release mark
    // above the trigger are clamped so usage under the budget never holds.
    SharedMemorySpillGuard guard(ArmedConfig(1000));
    SX_REQUIRE(guard.EffectiveHoldTriggerBytes() == 1000);
    SX_REQUIRE(guard.EffectiveReleaseMarkBytes() == 900);
    SharedMemorySpillGuardConfig high = ArmedConfig(1000);
    high.hold_trigger_bytes = 5000;
    high.release_mark_bytes = 9000;
    guard.Configure(high);
    SX_REQUIRE(guard.EffectiveHoldTriggerBytes() == 1000);
    SX_REQUIRE(guard.EffectiveReleaseMarkBytes() == 1000);
    SharedMemorySpillGuardConfig custom = ArmedConfig(1000);
    custom.hold_trigger_bytes = 700;
    custom.release_mark_bytes = 600;
    guard.Configure(custom);
    SX_REQUIRE(guard.EffectiveHoldTriggerBytes() == 700);
    SX_REQUIRE(guard.EffectiveReleaseMarkBytes() == 600);
}

void TestSwitchOffIsPureNoOp() {
    // A disabled guard with a tiny budget and a reading far past it still lets
    // every allocation through and moves no counter.
    SharedMemorySpillGuardConfig off = ArmedConfig(1);
    off.enabled = false;
    SharedMemorySpillGuard guard(off);
    guard.SetLocalUsage(1ull << 40);
    for (int i = 0; i < 4; ++i) {
        SX_REQUIRE(guard.ConsultNewCommit(4096) == SharedMemorySpillDecision::kAllow);
    }
    SX_REQUIRE(!guard.ReleaseIfBelowMark());
    SX_REQUIRE(!guard.Holding());
    SX_REQUIRE(guard.HeldBytes() == 0);
    const SharedMemorySpillGuardStats stats = guard.GetStats();
    SX_REQUIRE(stats.holds == 0);
    SX_REQUIRE(stats.refusals == 0);
    SX_REQUIRE(stats.bytes_held == 0);
    SX_REQUIRE(stats.releases == 0);
    SX_REQUIRE(FormatSharedMemorySpillGuardStats(stats) ==
               "spillguard_holds=0 spillguard_refusals=0 spillguard_bytes_held=0 "
               "spillguard_releases=0");

    // With the switch off a pool attached to the guard opens blocks and slabs
    // exactly as the pool without a guard does.
    TexturePoolConfig texture_config;
    texture_config.non_rt_block_bytes = 4 * kMiB;
    TexturePoolAllocator textures(texture_config);
    textures.SetSpillGuard(&guard);
    SX_REQUIRE(textures.GetSpillGuard() == &guard);
    TexturePoolAllocation placement;
    SX_REQUIRE(textures.Allocate(TexturePoolRequest{1, 4 * kMiB, false}, placement) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(textures.Usage(blackwall::gpu::TexturePoolClass::kNonRenderTarget).blocks == 1);

    VramSlabPool slabs;
    slabs.SetSpillGuard(&guard);
    SX_REQUIRE(slabs.GetSpillGuard() == &guard);
    VramSlabBlock block;
    SX_REQUIRE(slabs.Allocate(256, block).ok());
    SX_REQUIRE(slabs.GetStats().slabs == 1);
    SX_REQUIRE(guard.GetStats().holds == 0 && guard.GetStats().refusals == 0 &&
               guard.GetStats().releases == 0);
}

void TestUnderBudgetNeverHolds() {
    SharedMemorySpillGuard guard(ArmedConfig(1000));
    // One byte under the budget still proceeds and no counter moves.
    guard.SetLocalUsage(999);
    SX_REQUIRE(guard.ConsultNewCommit(4096) == SharedMemorySpillDecision::kAllow);
    SX_REQUIRE(!guard.Holding());
    SX_REQUIRE(guard.GetStats().holds == 0);
    SX_REQUIRE(guard.GetStats().bytes_held == 0);

    // At the budget exactly the next committed allocation is held and counted.
    guard.SetLocalUsage(1000);
    SX_REQUIRE(guard.ConsultNewCommit(4096) == SharedMemorySpillDecision::kHold);
    SX_REQUIRE(guard.Holding());
    SX_REQUIRE(guard.HeldBytes() == 4096);
    SharedMemorySpillGuardStats stats = guard.GetStats();
    SX_REQUIRE(stats.holds == 1);
    SX_REQUIRE(stats.bytes_held == 4096);
    SX_REQUIRE(stats.refusals == 0);
    SX_REQUIRE(stats.releases == 0);

    // Past the budget a fresh guard holds too.
    SharedMemorySpillGuard over(ArmedConfig(1000));
    over.SetLocalUsage(1200);
    SX_REQUIRE(over.ConsultNewCommit(128) == SharedMemorySpillDecision::kHold);
    SX_REQUIRE(over.GetStats().holds == 1);
    SX_REQUIRE(over.GetStats().bytes_held == 128);
}

void TestHoldRefusalAndRelease() {
    SharedMemorySpillGuard guard(ArmedConfig(1000));
    guard.SetLocalUsage(1200);
    SX_REQUIRE(guard.ConsultNewCommit(8192) == SharedMemorySpillDecision::kHold);
    SX_REQUIRE(guard.Holding());

    // A second new committed allocation while the hold stands is refused and
    // counted, and does not replace the bytes of the standing hold.
    SX_REQUIRE(guard.ConsultNewCommit(1024) == SharedMemorySpillDecision::kRefuse);
    SX_REQUIRE(guard.GetStats().holds == 1);
    SX_REQUIRE(guard.GetStats().refusals == 1);
    SX_REQUIRE(guard.GetStats().bytes_held == 8192);
    SX_REQUIRE(guard.HeldBytes() == 8192);

    // At the release mark (not below it) the hold still stands.
    guard.SetLocalUsage(900);
    SX_REQUIRE(guard.Holding());
    SX_REQUIRE(guard.GetStats().releases == 0);

    // One byte below the release mark releases the hold and counts it once.
    guard.SetLocalUsage(899);
    SX_REQUIRE(!guard.Holding());
    SX_REQUIRE(guard.HeldBytes() == 0);
    SX_REQUIRE(guard.GetStats().releases == 1);
    SX_REQUIRE(guard.GetStats().bytes_held == 8192);
    SX_REQUIRE(!guard.ReleaseIfBelowMark());

    // The released allocation path proceeds on the next consult.
    SX_REQUIRE(guard.ConsultNewCommit(2048) == SharedMemorySpillDecision::kAllow);
    SX_REQUIRE(guard.GetStats().holds == 1);
    SX_REQUIRE(guard.GetStats().refusals == 1);
    SX_REQUIRE(guard.GetStats().releases == 1);

    // A second hold and release cycle accumulates the counters.
    guard.SetLocalUsage(1500);
    SX_REQUIRE(guard.ConsultNewCommit(512) == SharedMemorySpillDecision::kHold);
    SX_REQUIRE(guard.GetStats().holds == 2);
    SX_REQUIRE(guard.GetStats().bytes_held == 8192 + 512);
    guard.SetLocalUsage(10);
    SX_REQUIRE(!guard.Holding());
    SX_REQUIRE(guard.GetStats().releases == 2);
}

void TestRefusalWithoutBudgetOrBytes() {
    SharedMemorySpillGuard no_budget(ArmedConfig(0));
    SX_REQUIRE(no_budget.ConsultNewCommit(4096) == SharedMemorySpillDecision::kRefuse);
    SX_REQUIRE(no_budget.GetStats().refusals == 1);
    SX_REQUIRE(no_budget.GetStats().holds == 0);
    SX_REQUIRE(!no_budget.Holding());

    SharedMemorySpillGuard guard(ArmedConfig(4096));
    guard.SetLocalUsage(1);
    SX_REQUIRE(guard.ConsultNewCommit(0) == SharedMemorySpillDecision::kRefuse);
    SX_REQUIRE(guard.GetStats().refusals == 1);
    SX_REQUIRE(guard.ConsultNewCommit(64) == SharedMemorySpillDecision::kAllow);
    SX_REQUIRE(guard.GetStats().holds == 0);
}

void TestTexturePoolConsultsGuardBeforeNewBlock() {
    TexturePoolConfig config;
    config.non_rt_block_bytes = 4 * kMiB;
    TexturePoolAllocator pools(config);
    SharedMemorySpillGuard guard(ArmedConfig(4 * kMiB));
    pools.SetSpillGuard(&guard);

    TexturePoolAllocation first;
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{1, 4 * kMiB, false}, first) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(pools.Usage(blackwall::gpu::TexturePoolClass::kNonRenderTarget).blocks == 1);
    SX_REQUIRE(guard.GetStats().holds == 0);

    // At the budget the next request that needs a new committed block is held.
    guard.SetLocalUsage(4 * kMiB);
    TexturePoolAllocation second;
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{2, 4 * kMiB, false}, second) ==
               TexturePoolOutcome::Held);
    SX_REQUIRE(second.size == 0);
    SX_REQUIRE(pools.Usage(blackwall::gpu::TexturePoolClass::kNonRenderTarget).blocks == 1);
    SX_REQUIRE(pools.AllocationCount() == 1);
    SX_REQUIRE(guard.GetStats().holds == 1);
    SX_REQUIRE(guard.GetStats().bytes_held == 4 * kMiB);

    // A placement that fits an existing block is not a new committed allocation
    // and is not held even with the guard holding a future block.
    SX_REQUIRE(pools.Free(1));
    TexturePoolAllocation reused;
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{3, 4 * kMiB, false}, reused) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(reused.block == 0);
    SX_REQUIRE(guard.GetStats().holds == 1);
    SX_REQUIRE(guard.GetStats().releases == 0);

    // Dropping below the release mark releases the hold and lets the next new
    // block proceed.
    guard.SetLocalUsage(1 * kMiB);
    SX_REQUIRE(guard.GetStats().releases == 1);
    TexturePoolAllocation third;
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{4, 4 * kMiB, false}, third) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(third.block == 1);
    SX_REQUIRE(pools.Usage(blackwall::gpu::TexturePoolClass::kNonRenderTarget).blocks == 2);
    SX_REQUIRE(guard.GetStats().holds == 1);

    // An armed guard without a budget refuses a new block and counts it.
    TexturePoolAllocator refused_pool(config);
    SharedMemorySpillGuard no_budget(ArmedConfig(0));
    refused_pool.SetSpillGuard(&no_budget);
    TexturePoolAllocation refused;
    SX_REQUIRE(refused_pool.Allocate(TexturePoolRequest{5, 1 * kMiB, false}, refused) ==
               TexturePoolOutcome::GuardRefused);
    SX_REQUIRE(refused_pool.AllocationCount() == 0);
    SX_REQUIRE(no_budget.GetStats().refusals == 1);

    // The stats-line fragment carries the four counters.
    SX_REQUIRE(FormatSharedMemorySpillGuardStats(guard.GetStats()) ==
               "spillguard_holds=1 spillguard_refusals=0 spillguard_bytes_held=4194304 "
               "spillguard_releases=1");
}

void TestSlabPoolConsultsGuardBeforeNewSlab() {
    VramSlabPool pool;
    SharedMemorySpillGuard guard(ArmedConfig(kVramSlabBytes));
    pool.SetSpillGuard(&guard);

    VramSlabBlock block;
    SX_REQUIRE(pool.Allocate(256, block).ok());
    SX_REQUIRE(pool.GetStats().slabs == 1);
    SX_REQUIRE(pool.GetStats().committed_bytes == kVramSlabBytes);
    SX_REQUIRE(guard.GetStats().holds == 0);

    // At the budget a request for another class that needs a new slab is held.
    guard.SetLocalUsage(kVramSlabBytes);
    VramSlabBlock held;
    SX_REQUIRE(!pool.Allocate(1024, held).ok());
    SX_REQUIRE(!held.valid);
    SX_REQUIRE(pool.GetStats().slabs == 1);
    SX_REQUIRE(pool.GetStats().committed_bytes == kVramSlabBytes);
    SX_REQUIRE(guard.GetStats().holds == 1);
    SX_REQUIRE(guard.GetStats().bytes_held == kVramSlabBytes);

    // A block of a class whose slab already exists is reuse, not a new commit,
    // and is served while the hold stands.
    VramSlabBlock same_class;
    SX_REQUIRE(pool.Allocate(256, same_class).ok());
    SX_REQUIRE(pool.GetStats().slabs == 1);
    SX_REQUIRE(guard.GetStats().holds == 1);
    SX_REQUIRE(guard.GetStats().releases == 0);

    // Dropping below the release mark releases the hold and the next new slab
    // proceeds.
    guard.SetLocalUsage(kVramSlabBytes * 8 / 10);
    SX_REQUIRE(guard.GetStats().releases == 1);
    VramSlabBlock next_class;
    SX_REQUIRE(pool.Allocate(1024, next_class).ok());
    SX_REQUIRE(pool.GetStats().slabs == 2);
    SX_REQUIRE(pool.GetStats().committed_bytes == 2 * kVramSlabBytes);
    SX_REQUIRE(guard.GetStats().holds == 1);

    // An armed guard without a budget refuses the new slab and counts it.
    VramSlabPool refused_pool;
    SharedMemorySpillGuard no_budget(ArmedConfig(0));
    refused_pool.SetSpillGuard(&no_budget);
    VramSlabBlock refused;
    SX_REQUIRE(!refused_pool.Allocate(256, refused).ok());
    SX_REQUIRE(refused_pool.GetStats().slabs == 0);
    SX_REQUIRE(no_budget.GetStats().refusals == 1);
}

}  // namespace

int main() {
    TestSwitchAndDecisionNames();
    TestSwitchOffIsPureNoOp();
    TestUnderBudgetNeverHolds();
    TestHoldRefusalAndRelease();
    TestRefusalWithoutBudgetOrBytes();
    TestTexturePoolConsultsGuardBeforeNewBlock();
    TestSlabPoolConsultsGuardBeforeNewSlab();
    return 0;
}
