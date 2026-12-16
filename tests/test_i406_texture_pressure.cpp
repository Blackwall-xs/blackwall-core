// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #406: GPU texture detile scratch arenas, the 4-level VRAM pressure
// ladder, in-place texture update fallback retention, the stream pager's
// bounded LIFO warm pool and refusal yield, and the shared/exclusive mip
// dedup lookup with bounded compaction slices and atomic kept-byte tracking.
// Every check is a plain value or a small bookkeeping object, so the whole
// target runs without a device.
#include "blackwall/gpu/mip_dedup.h"
#include "blackwall/gpu/texture_stream_pressure.h"
#include "sx_check.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace gpu = blackwall::gpu;

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kGiB = 1024ull * kMiB;

void TestPressureLevels() {
    // The four levels at the default thresholds: none below 75% used,
    // elevated from 75%, high from 87.5%, critical from 95% and past budget.
    SX_REQUIRE(gpu::ClassifyVramPressure(0, 1000) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(gpu::ClassifyVramPressure(749, 1000) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(gpu::ClassifyVramPressure(750, 1000) == gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(gpu::ClassifyVramPressure(874, 1000) == gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(gpu::ClassifyVramPressure(875, 1000) == gpu::VramPressureLevel::kHigh);
    SX_REQUIRE(gpu::ClassifyVramPressure(949, 1000) == gpu::VramPressureLevel::kHigh);
    SX_REQUIRE(gpu::ClassifyVramPressure(950, 1000) == gpu::VramPressureLevel::kCritical);
    SX_REQUIRE(gpu::ClassifyVramPressure(1000, 1000) == gpu::VramPressureLevel::kCritical);
    SX_REQUIRE(gpu::ClassifyVramPressure(2000, 1000) == gpu::VramPressureLevel::kCritical);
    // A zero budget means no known bound.
    SX_REQUIRE(gpu::ClassifyVramPressure(123, 0) == gpu::VramPressureLevel::kNone);
    // A large budget still classifies at the exact threshold.
    SX_REQUIRE(gpu::ClassifyVramPressure(75 * kGiB, 100 * kGiB) ==
               gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(gpu::ClassifyVramPressure(74 * kGiB, 100 * kGiB) ==
               gpu::VramPressureLevel::kNone);

    SX_REQUIRE(std::strcmp(gpu::VramPressureLevelName(gpu::VramPressureLevel::kNone), "none") == 0);
    SX_REQUIRE(std::strcmp(gpu::VramPressureLevelName(gpu::VramPressureLevel::kElevated),
                           "elevated") == 0);
    SX_REQUIRE(std::strcmp(gpu::VramPressureLevelName(gpu::VramPressureLevel::kHigh), "high") == 0);
    SX_REQUIRE(std::strcmp(gpu::VramPressureLevelName(gpu::VramPressureLevel::kCritical),
                           "critical") == 0);
}

void TestDetileSizingAndBurstCap() {
    // A 4096x4096 BC7 mip is exactly one 16 MiB arena: 1024 x 1024 blocks of
    // 16 bytes each.
    static_assert(gpu::kDetileArenaBytes == 16ull * 1024ull * 1024ull, "16 MiB arena");
    SX_REQUIRE(gpu::DetileScratchBytesForBc7(4096, 4096) == gpu::kDetileArenaBytes);
    SX_REQUIRE(gpu::DetileScratchBytesForBc7(1024, 512) == 512ull * 1024ull);
    // Partial blocks round up to whole 4x4 blocks.
    SX_REQUIRE(gpu::DetileScratchBytesForBc7(5, 5) == 64);
    SX_REQUIRE(gpu::DetileScratchBytesForBlocks(4, 4, 8) == 8);
    SX_REQUIRE(gpu::DetileScratchBytesForBc7(0, 128) == 0);
    SX_REQUIRE(gpu::DetileScratchBytesForBlocks(128, 128, 0) == 0);

    gpu::DetileArenaConfig config;
    // Plenty of VRAM: the configured burst cap binds.
    SX_REQUIRE(gpu::DetileBurstArenaCap(config, 4 * kGiB,
                                        gpu::VramPressureLevel::kNone) == 4);
    SX_REQUIRE(gpu::DetileBurstArenaCap(config, 4 * kGiB,
                                        gpu::VramPressureLevel::kElevated) == 2);
    SX_REQUIRE(gpu::DetileBurstArenaCap(config, 4 * kGiB,
                                        gpu::VramPressureLevel::kHigh) == 1);
    SX_REQUIRE(gpu::DetileBurstArenaCap(config, 4 * kGiB,
                                        gpu::VramPressureLevel::kCritical) == 0);
    // VRAM-aware: 1 / 16 of available VRAM, in 16 MiB arenas.
    SX_REQUIRE(gpu::DetileBurstArenaCap(config, 512 * kMiB,
                                        gpu::VramPressureLevel::kNone) == 2);
    SX_REQUIRE(gpu::DetileBurstArenaCap(config, 256 * kMiB,
                                        gpu::VramPressureLevel::kNone) == 1);
    SX_REQUIRE(gpu::DetileBurstArenaCap(config, 128 * kMiB,
                                        gpu::VramPressureLevel::kNone) == 0);
    SX_REQUIRE(gpu::DetileBurstArenaCap(config, 0,
                                        gpu::VramPressureLevel::kNone) == 0);

    // Wave batching: 100 MiB is seven arenas, four per wave at no pressure,
    // so two serial waves.
    gpu::DetileWaveRequest request;
    request.bytes = 100 * kMiB;
    request.available_vram_bytes = 4 * kGiB;
    request.pressure = gpu::VramPressureLevel::kNone;
    gpu::DetileWavePlan plan = gpu::PlanDetileWave(config, request);
    SX_REQUIRE(plan.admitted);
    SX_REQUIRE(plan.arena_bytes == gpu::kDetileArenaBytes);
    SX_REQUIRE(plan.arenas_needed == 7);
    SX_REQUIRE(plan.arenas_per_wave == 4);
    SX_REQUIRE(plan.waves == 2);
    SX_REQUIRE(plan.burst_cap_bytes == 4 * gpu::kDetileArenaBytes);

    // One 16 MiB arena is one wave at high pressure.
    request.bytes = gpu::kDetileArenaBytes;
    request.pressure = gpu::VramPressureLevel::kHigh;
    plan = gpu::PlanDetileWave(config, request);
    SX_REQUIRE(plan.admitted);
    SX_REQUIRE(plan.arenas_needed == 1);
    SX_REQUIRE(plan.arenas_per_wave == 1);
    SX_REQUIRE(plan.waves == 1);

    // Four arenas at high pressure take four serial waves.
    request.bytes = 4 * gpu::kDetileArenaBytes;
    plan = gpu::PlanDetileWave(config, request);
    SX_REQUIRE(plan.admitted);
    SX_REQUIRE(plan.arenas_per_wave == 1);
    SX_REQUIRE(plan.waves == 4);

    // Critical pressure admits nothing; a zero-byte wave admits nothing.
    request.pressure = gpu::VramPressureLevel::kCritical;
    plan = gpu::PlanDetileWave(config, request);
    SX_REQUIRE(!plan.admitted);
    SX_REQUIRE(plan.waves == 0);
    request.pressure = gpu::VramPressureLevel::kNone;
    request.bytes = 0;
    SX_REQUIRE(!gpu::PlanDetileWave(config, request).admitted);
}

void TestDetileArenaPool() {
    gpu::DetileArenaConfig config;
    config.idle_trim_ms = 500;
    gpu::DetileScratchArenaPool pool(config);
    gpu::DetileArenaLease lease1;
    gpu::DetileArenaLease lease2;
    gpu::DetileArenaLease lease3;

    // A 1 MiB request still leases one whole 16 MiB arena.
    SX_REQUIRE(pool.Acquire(1 * kMiB, 4, 100, lease1) ==
               gpu::DetileArenaOutcome::kAcquired);
    SX_REQUIRE(lease1.arena_bytes == gpu::kDetileArenaBytes);
    SX_REQUIRE(lease1.bytes == 1 * kMiB);
    SX_REQUIRE(pool.ArenaCount() == 1);
    SX_REQUIRE(pool.InUseCount() == 1);
    SX_REQUIRE(pool.IdleCount() == 0);
    SX_REQUIRE(pool.LiveBytes() == gpu::kDetileArenaBytes);
    // A request past one arena is refused rather than split silently.
    SX_REQUIRE(pool.Acquire(17 * kMiB, 4, 100, lease2) ==
               gpu::DetileArenaOutcome::kOversize);
    SX_REQUIRE(pool.GetStats().refused_oversize == 1);
    // A zero wave cap is throttled.
    SX_REQUIRE(pool.Acquire(kMiB, 0, 100, lease2) ==
               gpu::DetileArenaOutcome::kThrottled);
    // The wave cap bounds live arenas, not pooled ones.
    SX_REQUIRE(pool.Acquire(kMiB, 2, 100, lease2) ==
               gpu::DetileArenaOutcome::kAcquired);
    SX_REQUIRE(pool.ArenaCount() == 2);
    SX_REQUIRE(pool.Acquire(kMiB, 2, 100, lease3) ==
               gpu::DetileArenaOutcome::kThrottled);
    SX_REQUIRE(pool.GetStats().refused_throttled == 2);

    // Releasing stamps the arena idle; a later acquire reuses it before
    // opening another one.
    SX_REQUIRE(pool.Release(lease1.id, 200));
    SX_REQUIRE(!pool.Release(lease1.id, 200));
    SX_REQUIRE(pool.IdleCount() == 1);
    SX_REQUIRE(pool.IdleBytes() == gpu::kDetileArenaBytes);
    SX_REQUIRE(pool.Acquire(kMiB, 4, 300, lease3) ==
               gpu::DetileArenaOutcome::kAcquired);
    SX_REQUIRE(lease3.id == lease1.id);
    SX_REQUIRE(pool.ArenaCount() == 2);
    SX_REQUIRE(pool.GetStats().reused == 1);

    // Idle trimming: an arena leaves only after idle_trim_ms.
    SX_REQUIRE(pool.Release(lease2.id, 1000));
    SX_REQUIRE(pool.TrimIdle(1499) == 0);
    SX_REQUIRE(pool.ArenaCount() == 2);
    SX_REQUIRE(pool.TrimIdle(1500) == 1);
    SX_REQUIRE(pool.ArenaCount() == 1);
    SX_REQUIRE(pool.InUseCount() == 1);
    SX_REQUIRE(pool.GetStats().trimmed_arenas == 1);
    SX_REQUIRE(pool.GetStats().trimmed_bytes == gpu::kDetileArenaBytes);
    SX_REQUIRE(pool.Release(lease3.id, 1600));
    SX_REQUIRE(pool.TrimIdle(2100) == 1);
    SX_REQUIRE(pool.ArenaCount() == 0);
    SX_REQUIRE(pool.LiveBytes() == 0);

    // The pool ceiling refuses a new arena until an idle one exists.
    gpu::DetileArenaConfig small;
    small.max_arenas = 1;
    gpu::DetileScratchArenaPool tiny(small);
    gpu::DetileArenaLease first;
    gpu::DetileArenaLease second;
    SX_REQUIRE(tiny.Acquire(kMiB, 4, 0, first) == gpu::DetileArenaOutcome::kAcquired);
    SX_REQUIRE(tiny.Acquire(kMiB, 4, 0, second) == gpu::DetileArenaOutcome::kCeiling);
    SX_REQUIRE(tiny.GetStats().refused_ceiling == 1);
    SX_REQUIRE(std::strcmp(gpu::DetileArenaOutcomeName(gpu::DetileArenaOutcome::kAcquired),
                           "acquired") == 0);
    SX_REQUIRE(std::strcmp(gpu::DetileArenaOutcomeName(gpu::DetileArenaOutcome::kThrottled),
                           "throttled") == 0);
}

void TestPressureLadderRelease() {
    gpu::VramPressureLadder ladder;
    SX_REQUIRE(ladder.RegisterSpareHeap(1, 4 * kMiB));
    SX_REQUIRE(ladder.RegisterSpareHeap(2, 8 * kMiB));
    SX_REQUIRE(!ladder.RegisterSpareHeap(1, 1 * kMiB));
    SX_REQUIRE(ladder.SpareHeapCount() == 2);
    SX_REQUIRE(ladder.SpareHeapBytes() == 12 * kMiB);
    SX_REQUIRE(ladder.MarkHeapInUse(2));
    SX_REQUIRE(ladder.IdleSpareHeapBytes() == 4 * kMiB);

    // No pressure: nothing is released however long the clock runs.
    SX_REQUIRE(ladder.Update(0, 1000, 0) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(!ladder.UnderPressure());
    SX_REQUIRE(ladder.ReleaseIdleSpareHeaps(5000) == 0);
    SX_REQUIRE(ladder.SpareHeapCount() == 2);

    // Elevated pressure starts the timer at 0; before 1 s nothing leaves.
    SX_REQUIRE(ladder.Update(800, 1000, 0) == gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(ladder.UnderPressure());
    SX_REQUIRE(ladder.PressureSinceMs() == 0);
    SX_REQUIRE(ladder.ReleaseIdleSpareHeaps(999) == 0);
    SX_REQUIRE(ladder.SpareHeapCount() == 2);

    // At 1 s the idle spare heap is released; the in-use heap stays.
    std::vector<uint64_t> released_ids;
    SX_REQUIRE(ladder.ReleaseIdleSpareHeaps(1000, &released_ids) == 4 * kMiB);
    SX_REQUIRE(released_ids.size() == 1 && released_ids[0] == 1);
    SX_REQUIRE(ladder.SpareHeapCount() == 1);
    SX_REQUIRE(ladder.SpareHeapBytes() == 8 * kMiB);
    SX_REQUIRE(ladder.IdleSpareHeapBytes() == 0);

    // The gate is how long the pressure has held, not how long a heap has been
    // idle: a heap marked idle under the same sustained pressure goes on the
    // next pass immediately.
    SX_REQUIRE(ladder.MarkHeapIdle(2));
    SX_REQUIRE(ladder.ReleaseIdleSpareHeaps(1200) == 8 * kMiB);
    SX_REQUIRE(ladder.SpareHeapCount() == 0);

    // Dropping below the release level resets the timer; a new episode starts
    // the full 1 s wait again.
    SX_REQUIRE(ladder.RegisterSpareHeap(3, 1 * kMiB));
    SX_REQUIRE(ladder.Update(800, 1000, 2000) == gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(ladder.Update(0, 1000, 2500) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(!ladder.UnderPressure());
    SX_REQUIRE(ladder.Update(800, 1000, 3000) == gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(ladder.PressureSinceMs() == 3000);
    SX_REQUIRE(ladder.ReleaseIdleSpareHeaps(3999) == 0);
    SX_REQUIRE(ladder.ReleaseIdleSpareHeaps(4000) == 1 * kMiB);

    // Critical pressure also counts as budget pressure.
    SX_REQUIRE(ladder.Update(0, 1000, 4500) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(ladder.RegisterSpareHeap(4, 2 * kMiB));
    SX_REQUIRE(ladder.Update(960, 1000, 5000) == gpu::VramPressureLevel::kCritical);
    SX_REQUIRE(ladder.ReleaseIdleSpareHeaps(5999) == 0);
    SX_REQUIRE(ladder.ReleaseIdleSpareHeaps(6000) == 2 * kMiB);
    SX_REQUIRE(ladder.RemoveSpareHeap(999) == false);
    SX_REQUIRE(ladder.GetStats().released_bytes == 15 * kMiB);
    SX_REQUIRE(ladder.GetStats().releases == 4);
    SX_REQUIRE(ladder.GetStats().deferred > 0);
    SX_REQUIRE(ladder.GetStats().level_changes >= 4);
}

void TestInPlaceUpdateFallback() {
    gpu::InPlaceTextureUpdate update;
    const std::vector<uint8_t> payload1 = {1, 2, 3, 4};
    const std::vector<uint8_t> payload2 = {9, 8, 7, 6};
    const std::vector<uint8_t> payload3 = {5, 5, 5, 5};
    const std::vector<uint8_t> payload4 = {7, 1, 7, 1};
    const std::vector<uint8_t> payload5 = {2, 4, 6, 8};

    // The first complete update commits and becomes the visible generation.
    SX_REQUIRE(update.Begin(7, 0, 2, 1, payload1.data(), payload1.size()));
    SX_REQUIRE(update.Pending());
    SX_REQUIRE(update.NoteSliceRead(0));
    SX_REQUIRE(update.NoteSliceRead(0));  // duplicate counts once
    SX_REQUIRE(update.State().slices_read == 1);
    SX_REQUIRE(update.NoteSliceRead(1));
    SX_REQUIRE(update.NoteSliceRead(2) == false);
    SX_REQUIRE(update.Commit(false));
    SX_REQUIRE(!update.Pending());
    SX_REQUIRE(update.VisibleGeneration() == 1);
    SX_REQUIRE(update.VisiblePayload() == payload1);

    // Incomplete slice reads: the candidate is refused and the previous
    // complete texture stays visible, byte for byte.
    SX_REQUIRE(update.Begin(7, 0, 2, 2, payload2.data(), payload2.size()));
    SX_REQUIRE(update.NoteSliceRead(0));
    SX_REQUIRE(!update.Commit(false));
    SX_REQUIRE(update.VisibleGeneration() == 1);
    SX_REQUIRE(update.VisiblePayload() == payload1);
    SX_REQUIRE(update.State().fallback_visible);
    SX_REQUIRE(update.State().last_failure == gpu::TextureUpdateFailure::kIncompleteSlices);
    SX_REQUIRE(update.GetStats().failed_incomplete == 1);
    SX_REQUIRE(update.GetStats().fallback_retained == 1);

    // OOM with every slice read: still the previous complete texture.
    SX_REQUIRE(update.Begin(7, 0, 2, 3, payload3.data(), payload3.size()));
    SX_REQUIRE(update.NoteSliceRead(0));
    SX_REQUIRE(update.NoteSliceRead(1));
    SX_REQUIRE(!update.Commit(true));
    SX_REQUIRE(update.VisibleGeneration() == 1);
    SX_REQUIRE(update.VisiblePayload() == payload1);
    SX_REQUIRE(update.State().fallback_visible);
    SX_REQUIRE(update.State().last_failure == gpu::TextureUpdateFailure::kOutOfMemory);
    SX_REQUIRE(update.GetStats().failed_oom == 1);
    SX_REQUIRE(update.GetStats().fallback_retained == 2);

    // A later complete update still commits normally.
    SX_REQUIRE(update.Begin(7, 0, 2, 4, payload4.data(), payload4.size()));
    SX_REQUIRE(update.NoteSliceRead(0));
    SX_REQUIRE(update.NoteSliceRead(1));
    SX_REQUIRE(update.Commit(false));
    SX_REQUIRE(update.VisibleGeneration() == 4);
    SX_REQUIRE(update.VisiblePayload() == payload4);
    SX_REQUIRE(!update.State().fallback_visible);
    SX_REQUIRE(update.State().last_failure == gpu::TextureUpdateFailure::kNone);
    SX_REQUIRE(update.GetStats().committed == 2);

    // An aborted update also keeps the previous complete texture visible.
    SX_REQUIRE(update.Begin(7, 0, 2, 5, payload5.data(), payload5.size()));
    SX_REQUIRE(update.NoteSliceRead(0));
    SX_REQUIRE(update.Abort(gpu::TextureUpdateFailure::kIncompleteSlices));
    SX_REQUIRE(!update.Pending());
    SX_REQUIRE(update.VisibleGeneration() == 4);
    SX_REQUIRE(update.VisiblePayload() == payload4);
    SX_REQUIRE(update.State().fallback_visible);
    SX_REQUIRE(update.GetStats().aborted == 1);
    SX_REQUIRE(!update.Commit(false));
    SX_REQUIRE(!update.NoteSliceRead(0));

    // Invalid begins and refusals.
    SX_REQUIRE(!update.Begin(7, 0, 0, 6, payload5.data(), payload5.size()));
    SX_REQUIRE(!update.Begin(7, 0, 2, 6, nullptr, 4));
    SX_REQUIRE(update.Begin(7, 0, 2, 6, payload5.data(), payload5.size()));
    SX_REQUIRE(!update.Begin(7, 0, 2, 7, payload5.data(), payload5.size()));
    SX_REQUIRE(update.Abort(gpu::TextureUpdateFailure::kRefused));

    // An empty payload is allowed: null with a zero byte count stages no bytes.
    gpu::InPlaceTextureUpdate empty_update;
    SX_REQUIRE(empty_update.Begin(7, 0, 1, 1, nullptr, 0));
    SX_REQUIRE(empty_update.CandidatePayload().empty());
    SX_REQUIRE(empty_update.NoteSliceRead(0));
    SX_REQUIRE(empty_update.Commit(false));
    SX_REQUIRE(empty_update.VisibleGeneration() == 1);
    SX_REQUIRE(empty_update.VisiblePayload().empty());

    // A first update that fails with no previous texture keeps nothing, so
    // fallback_visible matches its meaning and no fallback is counted.
    gpu::InPlaceTextureUpdate first_fail;
    SX_REQUIRE(first_fail.Begin(8, 0, 2, 1, payload1.data(), payload1.size()));
    SX_REQUIRE(!first_fail.Commit(true));
    SX_REQUIRE(first_fail.VisibleGeneration() == 0);
    SX_REQUIRE(first_fail.VisiblePayload().empty());
    SX_REQUIRE(!first_fail.State().fallback_visible);
    SX_REQUIRE(first_fail.State().last_failure == gpu::TextureUpdateFailure::kOutOfMemory);
    SX_REQUIRE(first_fail.GetStats().failed_oom == 1);
    SX_REQUIRE(first_fail.GetStats().fallback_retained == 0);

    SX_REQUIRE(std::strcmp(
                   gpu::TextureUpdateFailureName(gpu::TextureUpdateFailure::kOutOfMemory),
                   "out_of_memory") == 0);
    SX_REQUIRE(std::strcmp(
                   gpu::TextureUpdateFailureName(gpu::TextureUpdateFailure::kIncompleteSlices),
                   "incomplete_slices") == 0);
}

void TestStreamPagerWarmPoolAndYield() {
    gpu::StreamPagerConfig config;
    config.budget_bytes = 100 * kMiB;
    config.warm_pool_max_entries = 3;
    config.warm_pool_max_bytes = 10 * kMiB;
    config.refusal_yield_ms = 16;
    gpu::TextureStreamPager pager(config);

    SX_REQUIRE(pager.Request(1, 10 * kMiB, 0) == gpu::StreamPageOutcome::kServedFresh);
    SX_REQUIRE(pager.Request(2, 10 * kMiB, 0) == gpu::StreamPageOutcome::kServedFresh);
    // An id already live is served without charging the budget twice.
    SX_REQUIRE(pager.Request(1, 10 * kMiB, 0) == gpu::StreamPageOutcome::kServedFresh);
    SX_REQUIRE(pager.LiveBytes() == 20 * kMiB);
    SX_REQUIRE(pager.LiveCount() == 2);
    SX_REQUIRE(pager.Release(1) == 10 * kMiB);
    SX_REQUIRE(pager.Release(1) == 0);
    SX_REQUIRE(pager.LiveBytes() == 10 * kMiB);

    // A page still live is refused from the warm pool: pooling it as well
    // would keep the id in both sets and charge the budget twice on a later
    // warm hit. After Release it is accepted.
    SX_REQUIRE(!pager.ReturnToWarmPool(2, 10 * kMiB));
    SX_REQUIRE(pager.WarmCount() == 0);
    SX_REQUIRE(pager.LiveBytes() == 10 * kMiB);
    SX_REQUIRE(pager.Release(2) == 10 * kMiB);
    SX_REQUIRE(pager.ReturnToWarmPool(2, 10 * kMiB));
    SX_REQUIRE(pager.WarmCount() == 1);
    SX_REQUIRE(pager.WarmBytes() == 10 * kMiB);
    // Serving it warm puts it back in the live set, and a second push is
    // refused until it is released again.
    SX_REQUIRE(pager.Request(2, 10 * kMiB, 5) == gpu::StreamPageOutcome::kServedWarm);
    SX_REQUIRE(pager.WarmCount() == 0);
    SX_REQUIRE(!pager.ReturnToWarmPool(2, 10 * kMiB));
    SX_REQUIRE(pager.Release(2) == 10 * kMiB);
    SX_REQUIRE(pager.GetStats().warm_hits == 1);
    SX_REQUIRE(pager.GetStats().warm_pushes == 1);

    // The warm pool is LIFO and bounded by entry count: pushing a fourth
    // entry over a cap of three evicts the oldest, at the front of the stack.
    SX_REQUIRE(pager.ReturnToWarmPool(10, 1 * kMiB));
    SX_REQUIRE(pager.ReturnToWarmPool(11, 2 * kMiB));
    SX_REQUIRE(pager.ReturnToWarmPool(12, 3 * kMiB));
    SX_REQUIRE(pager.WarmCount() == 3);
    SX_REQUIRE(pager.WarmBytes() == 6 * kMiB);
    SX_REQUIRE(pager.WarmEntries().front().id == 10);
    SX_REQUIRE(pager.WarmEntries().back().id == 12);
    SX_REQUIRE(pager.ReturnToWarmPool(13, 4 * kMiB));
    SX_REQUIRE(pager.WarmCount() == 3);
    SX_REQUIRE(pager.WarmBytes() == 9 * kMiB);
    SX_REQUIRE(pager.WarmEntries().front().id == 11);
    SX_REQUIRE(pager.WarmEntries().back().id == 13);
    SX_REQUIRE(pager.GetStats().warm_evictions == 1);

    // A warm hit is served from the pool without touching the budget cold
    // path, and the most recently returned page is the one that served.
    SX_REQUIRE(pager.Request(13, 4 * kMiB, 20) == gpu::StreamPageOutcome::kServedWarm);
    SX_REQUIRE(pager.LiveBytes() == 4 * kMiB);
    SX_REQUIRE(pager.WarmCount() == 2);
    SX_REQUIRE(pager.WarmEntries().back().id == 12);
    SX_REQUIRE(pager.GetStats().warm_hits == 2);

    // The warm pool is also bounded by bytes.
    gpu::StreamPagerConfig byte_cap;
    byte_cap.budget_bytes = 100 * kMiB;
    byte_cap.warm_pool_max_entries = 8;
    byte_cap.warm_pool_max_bytes = 5 * kMiB;
    gpu::TextureStreamPager byte_pager(byte_cap);
    byte_pager.ReturnToWarmPool(1, 3 * kMiB);
    byte_pager.ReturnToWarmPool(2, 4 * kMiB);
    SX_REQUIRE(byte_pager.WarmCount() == 1);
    SX_REQUIRE(byte_pager.WarmBytes() == 4 * kMiB);
    SX_REQUIRE(byte_pager.WarmEntries().back().id == 2);
    byte_pager.ReturnToWarmPool(3, 6 * kMiB);
    SX_REQUIRE(byte_pager.WarmCount() == 0);
    SX_REQUIRE(byte_pager.WarmBytes() == 0);
    SX_REQUIRE(byte_pager.GetStats().warm_evictions == 3);

    // A budget refusal starts the yield interval; requests inside it are
    // deferred instead of retried in a spin, and after it a request succeeds.
    gpu::StreamPagerConfig tight;
    tight.budget_bytes = 20 * kMiB;
    tight.refusal_yield_ms = 16;
    gpu::TextureStreamPager pressure_pager(tight);
    SX_REQUIRE(pressure_pager.Request(20, 15 * kMiB, 0) ==
               gpu::StreamPageOutcome::kServedFresh);
    SX_REQUIRE(pressure_pager.Request(21, 10 * kMiB, 1) ==
               gpu::StreamPageOutcome::kRefusedYield);
    SX_REQUIRE(pressure_pager.Yielding(1));
    SX_REQUIRE(pressure_pager.YieldUntilMs() == 17);
    SX_REQUIRE(pressure_pager.Request(22, 1 * kMiB, 5) ==
               gpu::StreamPageOutcome::kDeferredYield);
    SX_REQUIRE(pressure_pager.Request(21, 10 * kMiB, 16) ==
               gpu::StreamPageOutcome::kDeferredYield);
    SX_REQUIRE(pressure_pager.Release(20) == 15 * kMiB);
    SX_REQUIRE(pressure_pager.Request(21, 10 * kMiB, 17) ==
               gpu::StreamPageOutcome::kServedFresh);
    SX_REQUIRE(pressure_pager.Request(23, 21 * kMiB, 18) ==
               gpu::StreamPageOutcome::kTooLarge);
    SX_REQUIRE(pressure_pager.Request(0, 1 * kMiB, 18) == gpu::StreamPageOutcome::kInvalid);
    const gpu::TextureStreamPager::Stats stats = pressure_pager.GetStats();
    SX_REQUIRE(stats.refused == 1);
    SX_REQUIRE(stats.yields == 1);
    SX_REQUIRE(stats.deferred == 2);
    SX_REQUIRE(stats.fresh == 2);
    SX_REQUIRE(stats.too_large == 1);
    SX_REQUIRE(stats.invalid == 1);
    SX_REQUIRE(std::strcmp(gpu::StreamPageOutcomeName(gpu::StreamPageOutcome::kServedWarm),
                           "served_warm") == 0);
    SX_REQUIRE(std::strcmp(gpu::StreamPageOutcomeName(gpu::StreamPageOutcome::kRefusedYield),
                           "refused_yield") == 0);
}

struct RetainedMip {
    std::vector<uint8_t> bytes;
    std::atomic<int> releases{0};
};

gpu::MipContentKey MipKey(const std::vector<uint8_t>& rows, uint32_t slice) {
    gpu::MipContentKey key;
    key.hash = gpu::MipContentHash(rows.data(), 16, 256, 256);
    key.width = 64;
    key.height = 16;
    key.slice = slice;
    key.format = 28;
    key.row_count = 16;
    key.row_pitch = 256;
    key.row_bytes = 256;
    return key;
}

void TestMipDedupSharedLockAndCompaction() {
    gpu::MipDedupStore store;
    gpu::MipDedupStore::Options options;
    options.cap_bytes = 64 * kMiB;
    store.Configure(options, nullptr, [](const gpu::MipDedupEntry& entry) {
        static_cast<RetainedMip*>(entry.retained)->releases.fetch_add(
            1, std::memory_order_relaxed);
    });
    std::vector<std::unique_ptr<RetainedMip>> retained;
    for (int i = 0; i < 6; ++i) {
        auto item = std::make_unique<RetainedMip>();
        item->bytes.assign(16 * 256, static_cast<uint8_t>(i));
        retained.push_back(std::move(item));
    }
    for (uint32_t i = 0; i < 6; ++i) {
        SX_REQUIRE(store.Insert(MipKey(retained[i]->bytes, i), retained[i].get(), kMiB));
    }
    SX_REQUIRE(store.EntryCount() == 6);
    SX_REQUIRE(store.HeldBytes() == 6 * kMiB);
    SX_REQUIRE(store.CapBytes() == 64 * kMiB);

    // A zero-entry slice does no work and reports the remaining work.
    gpu::MipDedupStore::CompactionSliceResult result = store.CompactSlice({0, 0});
    SX_REQUIRE(!result.ran);
    SX_REQUIRE(result.entries_removed == 0);
    SX_REQUIRE(result.held_bytes == 6 * kMiB);
    SX_REQUIRE(result.more);

    // Lookup takes the shared lock and bumps the hit's LRU stamp, so slice 0
    // survives while slices 1 and 2, the oldest, leave first.
    SX_REQUIRE(store.Lookup(MipKey(retained[0]->bytes, 0)) != nullptr);
    result = store.CompactSlice({2, 0});
    SX_REQUIRE(result.ran);
    SX_REQUIRE(result.entries_removed == 2);
    SX_REQUIRE(result.bytes_removed == 2 * kMiB);
    SX_REQUIRE(result.held_bytes == 4 * kMiB);
    SX_REQUIRE(result.held_bytes == store.HeldBytes());
    SX_REQUIRE(result.more);
    SX_REQUIRE(retained[1]->releases.load() == 1);
    SX_REQUIRE(retained[2]->releases.load() == 1);
    SX_REQUIRE(retained[0]->releases.load() == 0);

    // Two more slices drain the store in bounded steps.
    result = store.CompactSlice({2, 0});
    SX_REQUIRE(result.entries_removed == 2);
    SX_REQUIRE(result.held_bytes == 2 * kMiB);
    SX_REQUIRE(result.more);
    SX_REQUIRE(retained[3]->releases.load() == 1);
    SX_REQUIRE(retained[4]->releases.load() == 1);
    result = store.CompactSlice({2, 0});
    SX_REQUIRE(result.entries_removed == 2);
    SX_REQUIRE(result.held_bytes == 0);
    SX_REQUIRE(!result.more);
    SX_REQUIRE(store.EntryCount() == 0);
    SX_REQUIRE(store.HeldBytes() == 0);
    for (const auto& item : retained) {
        SX_REQUIRE(item->releases.load() == 1);
    }

    // A slice stops at its target even when its entry budget is larger.
    {
        gpu::MipDedupStore target_store;
        gpu::MipDedupStore::Options cap;
        cap.cap_bytes = 64 * kMiB;
        std::vector<std::unique_ptr<RetainedMip>> items;
        target_store.Configure(cap, nullptr, [](const gpu::MipDedupEntry&) {});
        for (int i = 0; i < 4; ++i) {
            auto item = std::make_unique<RetainedMip>();
            item->bytes.assign(16 * 256, static_cast<uint8_t>(0x40 + i));
            items.push_back(std::move(item));
        }
        for (uint32_t i = 0; i < 4; ++i) {
            SX_REQUIRE(
                target_store.Insert(MipKey(items[i]->bytes, i), items[i].get(), kMiB));
        }
        result = target_store.CompactSlice({8, 2 * kMiB});
        SX_REQUIRE(result.entries_removed == 2);
        SX_REQUIRE(result.held_bytes == 2 * kMiB);
        SX_REQUIRE(result.held_bytes == target_store.HeldBytes());
        SX_REQUIRE(!result.more);
        SX_REQUIRE(target_store.EntryCount() == 2);
        target_store.Clear();
    }

    // Concurrent shared lookups while a background thread runs bounded
    // compaction slices. Kept-byte and entry-count tracking are atomic, and
    // every retained entry is released exactly once by the time the store is
    // empty.
    {
        gpu::MipDedupStore concurrent;
        gpu::MipDedupStore::Options cap;
        cap.cap_bytes = 256 * kMiB;
        std::atomic<uint64_t> releases{0};
        concurrent.Configure(cap, nullptr, [&releases](const gpu::MipDedupEntry&) {
            releases.fetch_add(1, std::memory_order_relaxed);
        });
        std::vector<std::unique_ptr<RetainedMip>> pool;
        for (int i = 0; i < 64; ++i) {
            auto item = std::make_unique<RetainedMip>();
            item->bytes.assign(16 * 256, static_cast<uint8_t>(i * 3 + 1));
            pool.push_back(std::move(item));
        }
        for (uint32_t i = 0; i < 64; ++i) {
            SX_REQUIRE(concurrent.Insert(MipKey(pool[i]->bytes, i), pool[i].get(), 64 * 1024));
        }
        std::atomic<bool> stop{false};
        std::thread looker([&concurrent, &pool]() {
            for (uint32_t round = 0; round < 200; ++round) {
                for (uint32_t i = 0; i < 32; ++i) {
                    (void)concurrent.Lookup(MipKey(pool[i]->bytes, i));
                }
            }
        });
        std::thread compactor([&concurrent, &stop]() {
            while (!stop.load(std::memory_order_relaxed)) {
                (void)concurrent.CompactSlice({4, 0});
                std::this_thread::yield();
            }
        });
        looker.join();
        stop.store(true, std::memory_order_relaxed);
        compactor.join();
        concurrent.Trim(0);
        SX_REQUIRE(concurrent.GetStats().lookups == 200ull * 32ull);
        SX_REQUIRE(concurrent.EntryCount() == 0);
        SX_REQUIRE(concurrent.HeldBytes() == 0);
        SX_REQUIRE(releases.load() == 64);
    }
}

void TestMipDedupLookupCopyUnderWriter() {
    // A writer inserts entries and evicts them again, freeing the retained
    // object through the release callback, while a reader takes hits out by
    // value with LookupCopy. The copy is made under the shared lock, so every
    // hit it returns is one complete entry of the current store and never a
    // torn or already-evicted one. The reader never dereferences the copied
    // `retained` handle: only the copied value fields are checked.
    gpu::MipDedupStore store;
    gpu::MipDedupStore::Options options;
    options.cap_bytes = 64 * kMiB;
    std::atomic<uint64_t> allocated{0};
    std::atomic<uint64_t> freed{0};
    store.Configure(options, nullptr, [&freed](const gpu::MipDedupEntry& entry) {
        delete static_cast<RetainedMip*>(entry.retained);
        freed.fetch_add(1, std::memory_order_relaxed);
    });

    constexpr uint32_t kKeys = 8;
    constexpr uint64_t kEntryBytes = 64 * 1024;
    std::vector<std::vector<uint8_t>> rows(kKeys);
    std::vector<gpu::MipContentKey> keys;
    for (uint32_t i = 0; i < kKeys; ++i) {
        rows[i].assign(16 * 256, static_cast<uint8_t>(0x20 + i));
        keys.push_back(MipKey(rows[i], i));
    }

    // A single-entry round trip proves the copy-out carries the hit's fields
    // and the lookup-observed LRU stamp.
    {
        auto* item = new RetainedMip();
        item->bytes = rows[0];
        allocated.fetch_add(1, std::memory_order_relaxed);
        SX_REQUIRE(store.Insert(keys[0], item, kEntryBytes));
        gpu::MipDedupEntry copied;
        SX_REQUIRE(store.LookupCopy(keys[0], copied));
        SX_REQUIRE(copied.bytes == kEntryBytes);
        SX_REQUIRE(copied.retained == item);
        SX_REQUIRE(copied.key == keys[0]);
        SX_REQUIRE(copied.last_use != 0);
        gpu::MipDedupEntry missing;
        SX_REQUIRE(!store.LookupCopy(keys[1], missing));
        store.Trim(0);
        SX_REQUIRE(freed.load() == 1);
    }

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> misses{0};
    std::thread writer([&]() {
        for (int round = 0; round < 400; ++round) {
            for (uint32_t i = 0; i < kKeys; ++i) {
                auto* item = new RetainedMip();
                item->bytes = rows[i];
                allocated.fetch_add(1, std::memory_order_relaxed);
                if (!store.Insert(keys[i], item, kEntryBytes)) {
                    delete item;
                    allocated.fetch_sub(1, std::memory_order_relaxed);
                }
            }
            // Let the reader run against the populated store, then evict
            // everything: the release callback frees each retained object.
            std::this_thread::yield();
            store.Trim(0);
            std::this_thread::yield();
        }
        stop.store(true, std::memory_order_relaxed);
    });
    std::thread reader([&]() {
        gpu::MipDedupEntry out;
        while (!stop.load(std::memory_order_relaxed)) {
            for (uint32_t i = 0; i < kKeys; ++i) {
                out = gpu::MipDedupEntry{};
                if (!store.LookupCopy(keys[i], out)) {
                    misses.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                // Every field of a hit is the one entry that was inserted
                // under this key, complete and consistent.
                SX_REQUIRE(out.id != 0);
                SX_REQUIRE(out.bytes == kEntryBytes);
                SX_REQUIRE(out.retained != nullptr);
                SX_REQUIRE(out.last_use != 0);
                SX_REQUIRE(out.key.hash == keys[i].hash);
                SX_REQUIRE(out.key.slice == keys[i].slice);
                SX_REQUIRE(out.key == keys[i]);
                hits.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });
    writer.join();
    reader.join();
    store.Clear();
    SX_REQUIRE(hits.load() + misses.load() > 0);
    SX_REQUIRE(store.EntryCount() == 0);
    SX_REQUIRE(store.HeldBytes() == 0);
    // Every retained object the writer handed over was released exactly once.
    SX_REQUIRE(freed.load() == allocated.load());
}


}  // namespace

int main() {
    TestPressureLevels();
    TestDetileSizingAndBurstCap();
    TestDetileArenaPool();
    TestPressureLadderRelease();
    TestInPlaceUpdateFallback();
    TestStreamPagerWarmPoolAndYield();
    TestMipDedupSharedLockAndCompaction();
    TestMipDedupLookupCopyUnderWriter();
    std::printf("test_i406_texture_pressure: all checks passed\n");
    return 0;
}
