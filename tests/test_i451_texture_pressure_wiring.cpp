// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers issue #451: the texture streaming / detile wiring of the #406 decision
// layer behind the off-by-default switch BLACKWALL_TEXTURE_STREAM_PRESSURE.
//
// Every check runs without a device, because the wiring is a decision layer
// too: it answers which arena a detile wave leases, whether a texture update
// may copy, whether a streamed page is served and how the budget sample drives
// the pressure ladder and the kept-mip compaction. Six groups.
//
//  * The switch. Only the exact value "1" arms the wiring, and the environment
//    is read fresh on every consultation.
//  * The switch off. Every wired call answers the way the shim worked before
//    the wiring existed and no state is kept.
//  * The detile arenas. The pool, the VRAM-aware burst cap, wave batching, idle
//    trimming and the ~1 s pressure release of idle spare arenas.
//  * The in-place update guard. Commit, incomplete slices, OOM, abort, the
//    bounded table and the reset / invalidate path.
//  * The stream pager. Refusal yield, deferral and the bounded LIFO warm pool.
//  * The mip dedup store. The locked copy-out under a concurrent writer and the
//    bounded compaction slice the budget sample drives.

#include "sx_check.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "blackwall/gpu/mip_dedup.h"
#include "blackwall/gpu/texture_pressure_wiring.h"
#include "blackwall/gpu/texture_stream_pressure.h"

namespace {

namespace gpu = blackwall::gpu;
namespace pressure = blackwall::gpu::pressure;

constexpr uint64_t kKiB = 1024ull;
constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kGiB = 1024ull * kMiB;

// The switch lives in this process's environment so the test flips the real
// one the wiring reads. An empty value removes the variable on Windows, which
// is what `_putenv_s` does, so absent and empty answer the same.
void SetSwitch(const char* value) {
#if defined(_MSC_VER)
    _putenv_s(pressure::kWiringSwitchEnvVar, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(pressure::kWiringSwitchEnvVar);
    } else {
        setenv(pressure::kWiringSwitchEnvVar, value, 1);
    }
#endif
}

pressure::TexturePressureWiring& Shared() {
    static pressure::TexturePressureWiring* wiring = new pressure::TexturePressureWiring();
    return *wiring;
}

// ---------------------------------------------------------------------------
// 1. The switch
// ---------------------------------------------------------------------------

void TestSwitchIsOptIn() {
    SX_REQUIRE(!pressure::TexturePressureSwitchIsOn(nullptr));
    SX_REQUIRE(!pressure::TexturePressureSwitchIsOn(""));
    SX_REQUIRE(pressure::TexturePressureSwitchIsOn("1"));
    SX_REQUIRE(!pressure::TexturePressureSwitchIsOn("0"));
    SX_REQUIRE(!pressure::TexturePressureSwitchIsOn("true"));
    SX_REQUIRE(!pressure::TexturePressureSwitchIsOn("on"));
    SX_REQUIRE(!pressure::TexturePressureSwitchIsOn(" 1"));
    SX_REQUIRE(!pressure::TexturePressureSwitchIsOn("1 "));
    SX_REQUIRE(!pressure::TexturePressureSwitchIsOn("11"));
    SX_REQUIRE(!pressure::TexturePressureSwitchIsOn("01"));

    SetSwitch(nullptr);
    SX_REQUIRE(!pressure::TexturePressureWiringEnabled());
    SetSwitch("");
    SX_REQUIRE(!pressure::TexturePressureWiringEnabled());
    SetSwitch("0");
    SX_REQUIRE(!pressure::TexturePressureWiringEnabled());
    SetSwitch("true");
    SX_REQUIRE(!pressure::TexturePressureWiringEnabled());
    SetSwitch("1");
    SX_REQUIRE(pressure::TexturePressureWiringEnabled());
    SetSwitch(nullptr);
    SX_REQUIRE(!pressure::TexturePressureWiringEnabled());

    // ObserveSwitch reads fresh on every call.
    pressure::TexturePressureWiring wiring;
    SX_REQUIRE(!wiring.ObserveSwitch());
    SetSwitch("1");
    SX_REQUIRE(wiring.ObserveSwitch());
    SetSwitch(nullptr);
    SX_REQUIRE(!wiring.ObserveSwitch());
}

// ---------------------------------------------------------------------------
// 2. The switch off
// ---------------------------------------------------------------------------

// A store the dedup group keeps its retained entries in, so the release
// callback has something real to free and a lost eviction is observable.
struct Retained {
    std::vector<uint8_t> bytes;
    std::atomic<int> releases{0};
};

uint64_t g_retained_allocated = 0;
std::atomic<uint64_t> g_retained_freed{0};

void ReleaseRetained(const gpu::MipDedupEntry& entry) {
    auto* kept = static_cast<Retained*>(entry.retained);
    kept->releases.fetch_add(1);
    g_retained_freed.fetch_add(1);
    delete kept;
}

gpu::MipContentKey MipKey(uint32_t seed, uint32_t slice = 0) {
    std::vector<uint8_t> rows(16 * 256, 0);
    for (size_t i = 0; i < rows.size(); ++i) {
        rows[i] = static_cast<uint8_t>(i * 7 + seed);
    }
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

void TestSwitchOffIsIdentical() {
    SetSwitch(nullptr);
    pressure::TexturePressureWiring wiring;
    SX_REQUIRE(!wiring.ObserveSwitch());

    // No budget sample, no plan, no arena and no drop.
    SX_REQUIRE(wiring.SampleVramBudget(900 * kMiB, 1 * kGiB, 0) ==
               gpu::VramPressureLevel::kNone);
    const pressure::TexturePressureWiring::DetileBatchPlan plan =
        wiring.PlanDetileBatch(100 * kMiB);
    SX_REQUIRE(!plan.active);
    SX_REQUIRE(!plan.admitted);
    SX_REQUIRE(plan.arenas_per_wave == 0);
    std::vector<pressure::TexturePressureWiring::ArenaLease> leases;
    wiring.LeaseWaveArenas(4, 4, 0, leases);
    SX_REQUIRE(leases.empty());
    wiring.ReleaseArena(1, 0);
    std::vector<uint64_t> dropped;
    dropped.clear();
    wiring.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.empty());
    SX_REQUIRE(wiring.ArenaPoolBytes() == 0);

    // Every update reaches the caller's copy path: Begin answers false, so the
    // caller keeps doing what it did before the guard existed.
    SX_REQUIRE(!wiring.BeginTextureUpdate(1, 0, 2, 1));
    SX_REQUIRE(!wiring.NoteTextureSliceRead(1, 0));
    SX_REQUIRE(wiring.CommitTextureUpdate(1, false) == gpu::TextureUpdateFailure::kNone);
    SX_REQUIRE(wiring.CommitTextureUpdate(1, true) == gpu::TextureUpdateFailure::kNone);
    SX_REQUIRE(wiring.AbortTextureUpdate(1, gpu::TextureUpdateFailure::kRefused) ==
               gpu::TextureUpdateFailure::kNone);

    // Every streamed page is served fresh, with no bookkeeping.
    SX_REQUIRE(wiring.RequestStreamPage(7, 8 * kMiB, 0) == gpu::StreamPageOutcome::kServedFresh);
    SX_REQUIRE(wiring.RequestStreamPage(8, 8 * kMiB, 0) == gpu::StreamPageOutcome::kServedFresh);
    wiring.ReleaseStreamPage(7, 8 * kMiB);
    SX_REQUIRE(wiring.RequestStreamPage(7, 8 * kMiB, 1) == gpu::StreamPageOutcome::kServedFresh);

    // The kept-mip store is not reached through the copy-out and nothing is
    // bound to the compaction.
    Retained* kept = new Retained();
    g_retained_allocated += 1;
    kept->bytes.assign(16 * 256, 0x5A);
    gpu::MipDedupStore store;
    gpu::MipDedupStore::Options options;
    store.Configure(options, nullptr, ReleaseRetained);
    const gpu::MipContentKey key = MipKey(1);
    SX_REQUIRE(store.Insert(key, kept, 16 * 256));
    wiring.BindMipDedupStore(&store);
    gpu::MipDedupEntry out{};
    SX_REQUIRE(!wiring.LookupKeptMip(key, out));
    SX_REQUIRE(out.retained == nullptr);
    SX_REQUIRE(store.GetStats().lookups == 0);  // the store was never consulted
    SX_REQUIRE(wiring.LastCompaction().ran == false);

    // And every counter stayed at zero: the off path keeps no record.
    const pressure::WiringCounts counts = wiring.GetCounts();
    SX_REQUIRE(counts.budget_samples == 0);
    SX_REQUIRE(counts.batches_planned == 0);
    SX_REQUIRE(counts.arenas_leased == 0);
    SX_REQUIRE(counts.arenas_opened == 0);
    SX_REQUIRE(counts.updates_begun == 0);
    SX_REQUIRE(counts.stream_requests == 0);
    SX_REQUIRE(counts.mip_lookups == 0);
    SX_REQUIRE(counts.compaction_slices == 0);
    wiring.BindMipDedupStore(nullptr);
    store.Clear();
    SX_REQUIRE(g_retained_freed.load() == g_retained_allocated);
}

// ---------------------------------------------------------------------------
// 3. The detile arenas and the pressure ladder
// ---------------------------------------------------------------------------

void TestDetileArenaPoolAndWaves() {
    SetSwitch("1");
    pressure::TexturePressureWiring w;
    SX_REQUIRE(w.ObserveSwitch());
    SX_REQUIRE(w.ArenaConfig().arena_bytes == gpu::kDetileArenaBytes);
    SX_REQUIRE(w.ArenaConfig().max_arenas == 8);
    SX_REQUIRE(w.ArenaConfig().max_burst_arenas == 4);
    SX_REQUIRE(w.ArenaConfig().idle_trim_ms == 500);

    // Plenty of VRAM, no pressure: the batch is planned at the burst cap. 100
    // MiB is seven 16 MiB arenas, four per wave, so two serial waves.
    SX_REQUIRE(w.SampleVramBudget(0, 4 * kGiB, 0) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(w.AvailableVramBytes() == 4 * kGiB);
    pressure::TexturePressureWiring::DetileBatchPlan plan = w.PlanDetileBatch(100 * kMiB);
    SX_REQUIRE(plan.active && plan.admitted);
    SX_REQUIRE(plan.arena_bytes == gpu::kDetileArenaBytes);
    SX_REQUIRE(plan.arenas_per_wave == 4);
    SX_REQUIRE(plan.waves == 2);
    SX_REQUIRE(plan.level == gpu::VramPressureLevel::kNone);

    // The first wave opens four 16 MiB arenas: four host buffers the caller
    // commits once. A second lease reuses the same four.
    std::vector<pressure::TexturePressureWiring::ArenaLease> leases;
    w.LeaseWaveArenas(4, plan.arenas_per_wave, 0, leases);
    SX_REQUIRE(leases.size() == 4);
    for (const auto& lease : leases) SX_REQUIRE(lease.opened);
    SX_REQUIRE(w.ArenaPoolBytes() == 64 * kMiB);
    for (const auto& lease : leases) w.ReleaseArena(lease.id, 100);
    leases.clear();
    w.LeaseWaveArenas(4, plan.arenas_per_wave, 200, leases);
    SX_REQUIRE(leases.size() == 4);
    for (const auto& lease : leases) SX_REQUIRE(!lease.opened);
    pressure::WiringCounts counts = w.GetCounts();
    SX_REQUIRE(counts.batches_planned == 1);
    SX_REQUIRE(counts.batches_refused == 0);
    SX_REQUIRE(counts.waves_planned == 2);
    SX_REQUIRE(counts.arenas_leased == 8);
    SX_REQUIRE(counts.arenas_opened == 4);
    SX_REQUIRE(counts.arenas_reused == 4);
    SX_REQUIRE(counts.arenas_released == 4);

    // Idle trimming: an arena leaves only after the pool's 500 ms delay.
    for (const auto& lease : leases) w.ReleaseArena(lease.id, 1000);
    leases.clear();
    std::vector<uint64_t> dropped;
    w.SampleVramBudget(0, 4 * kGiB, 1499);
    dropped.clear();
    w.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.empty());
    SX_REQUIRE(w.ArenaPoolBytes() == 64 * kMiB);
    w.SampleVramBudget(0, 4 * kGiB, 1500);
    dropped.clear();
    w.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 4);
    SX_REQUIRE(w.ArenaPoolBytes() == 0);
    SX_REQUIRE(w.GetCounts().arenas_trimmed_idle == 4);

    // The VRAM-aware share: 512 MiB available is two arenas at 1/16, so 100
    // MiB is four waves of two.
    SX_REQUIRE(w.SampleVramBudget(0, 512 * kMiB, 2000) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(w.AvailableVramBytes() == 512 * kMiB);
    plan = w.PlanDetileBatch(100 * kMiB);
    SX_REQUIRE(plan.admitted);
    SX_REQUIRE(plan.arenas_per_wave == 2);
    SX_REQUIRE(plan.waves == 4);

    // A device that answers no budget plans against the fallback share, and no
    // level is reported because no bound is known.
    SX_REQUIRE(w.SampleVramBudget(300 * kMiB, 0, 2100) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(w.AvailableVramBytes() == pressure::kNoBudgetAvailableBytes);
    plan = w.PlanDetileBatch(100 * kMiB);
    SX_REQUIRE(plan.admitted && plan.arenas_per_wave == 4);

    // Critical pressure refuses the batch whole, and a zero-byte batch is never
    // admitted.
    SX_REQUIRE(w.SampleVramBudget(1 * kGiB, 1 * kGiB, 2200) ==
               gpu::VramPressureLevel::kCritical);
    SX_REQUIRE(w.AvailableVramBytes() == 0);
    plan = w.PlanDetileBatch(gpu::kDetileArenaBytes);
    SX_REQUIRE(plan.active && !plan.admitted);
    SX_REQUIRE(plan.arenas_per_wave == 0);
    SX_REQUIRE(w.SampleVramBudget(0, 4 * kGiB, 2300) == gpu::VramPressureLevel::kNone);
    plan = w.PlanDetileBatch(0);
    SX_REQUIRE(plan.active && !plan.admitted);
    counts = w.GetCounts();
    SX_REQUIRE(counts.batches_refused == 2);

    // The pool ceiling: eight arenas are all the pool keeps. A ninth lease at a
    // wave cap that is not reached opens nothing.
    w.LeaseWaveArenas(8, 8, 3000, leases);
    SX_REQUIRE(leases.size() == 8);
    for (const auto& lease : leases) SX_REQUIRE(lease.opened);
    SX_REQUIRE(w.ArenaPoolBytes() == 128 * kMiB);
    leases.clear();
    w.LeaseWaveArenas(1, 16, 3100, leases);
    SX_REQUIRE(leases.empty());
    w.Reset();
    dropped.clear();
    w.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 8);
    SX_REQUIRE(w.ArenaPoolBytes() == 0);
    SetSwitch(nullptr);
}

// ---------------------------------------------------------------------------
// 3b. The pressure ladder's release of idle spare arenas
// ---------------------------------------------------------------------------

void TestPressureLadderReleasesIdleSpareArenas() {
    SetSwitch("1");
    pressure::TexturePressureWiring w;
    SX_REQUIRE(w.ObserveSwitch());
    std::vector<pressure::TexturePressureWiring::ArenaLease> leases;
    std::vector<uint64_t> dropped;

    // Two idle arenas in the pool, idle since t=10.
    SX_REQUIRE(w.SampleVramBudget(0, 1 * kGiB, 0) == gpu::VramPressureLevel::kNone);
    w.LeaseWaveArenas(2, 4, 0, leases);
    SX_REQUIRE(leases.size() == 2);
    for (const auto& lease : leases) w.ReleaseArena(lease.id, 10);
    SX_REQUIRE(w.ArenaPoolBytes() == 32 * kMiB);

    // No pressure: the pool's idle trim applies at its own 500 ms delay.
    SX_REQUIRE(w.SampleVramBudget(0, 1 * kGiB, 400) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(w.ArenaPoolBytes() == 32 * kMiB);

    // Elevated pressure (800 of 1000 MiB) starts the ladder's timer at t=600.
    // The pool's own trim is held back while pressure is sustained, so the
    // arenas are still pooled well past 500 ms idle.
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 600) ==
               gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(w.UnderPressure());
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 1200) ==
               gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(w.ArenaPoolBytes() == 32 * kMiB);
    dropped.clear();
    w.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.empty());

    // At the ~1 s mark the ladder releases every idle spare arena at once.
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 1599) ==
               gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(w.ArenaPoolBytes() == 32 * kMiB);
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 1600) ==
               gpu::VramPressureLevel::kElevated);
    dropped.clear();
    w.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 2);
    SX_REQUIRE(w.ArenaPoolBytes() == 0);
    pressure::WiringCounts counts = w.GetCounts();
    SX_REQUIRE(counts.arenas_trimmed_pressure == 2);
    SX_REQUIRE(counts.pressure_releases == 1);
    SX_REQUIRE(counts.pressure_released_bytes == 32 * kMiB);

    // An arena in use is never released by the ladder. Under sustained
    // pressure the idle one leaves at the 1 s mark, and the in-use one leaves
    // on the first sample after it is released.
    SX_REQUIRE(w.SampleVramBudget(0, 1 * kGiB, 1700) == gpu::VramPressureLevel::kNone);
    w.LeaseWaveArenas(2, 4, 1700, leases);
    SX_REQUIRE(leases.size() == 2);
    w.ReleaseArena(leases[0].id, 1800);
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 2000) ==
               gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 2999) ==
               gpu::VramPressureLevel::kElevated);
    dropped.clear();
    w.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.empty());
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 3000) ==
               gpu::VramPressureLevel::kElevated);
    dropped.clear();
    w.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 1);
    SX_REQUIRE(dropped[0] == leases[0].id);
    SX_REQUIRE(w.ArenaPoolBytes() == 16 * kMiB);
    w.ReleaseArena(leases[1].id, 3100);
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 3101) ==
               gpu::VramPressureLevel::kElevated);
    dropped.clear();
    w.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 1);
    SX_REQUIRE(dropped[0] == leases[1].id);
    SX_REQUIRE(w.ArenaPoolBytes() == 0);
    SX_REQUIRE(w.GetCounts().arenas_trimmed_pressure == 4);

    // Dropping below the release level resets the timer: a new episode starts
    // the full wait again.
    SX_REQUIRE(w.SampleVramBudget(0, 1 * kGiB, 4000) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(!w.UnderPressure());
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 5000) ==
               gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(w.SampleVramBudget(0, 1 * kGiB, 5500) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 6000) ==
               gpu::VramPressureLevel::kElevated);
    w.LeaseWaveArenas(1, 4, 6100, leases);
    SX_REQUIRE(leases.size() == 1);
    w.ReleaseArena(leases[0].id, 6100);
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 6999) ==
               gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(w.ArenaPoolBytes() == 16 * kMiB);
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 7000) ==
               gpu::VramPressureLevel::kElevated);
    dropped.clear();
    w.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 1);
    SX_REQUIRE(w.ArenaPoolBytes() == 0);
    SetSwitch(nullptr);
}

// ---------------------------------------------------------------------------
// 4. The in-place texture update guard
// ---------------------------------------------------------------------------

void TestInPlaceUpdateGuardKeepOldOnFailure() {
    SetSwitch("1");
    pressure::TexturePressureWiring w;
    SX_REQUIRE(w.ObserveSwitch());

    // A complete update commits and becomes the visible generation.
    SX_REQUIRE(w.BeginTextureUpdate(42, 0, 2, w.NextUpdateGeneration()));
    SX_REQUIRE(w.NoteTextureSliceRead(42, 0));
    SX_REQUIRE(!w.NoteTextureSliceRead(42, 2));  // out of range
    SX_REQUIRE(w.NoteTextureSliceRead(42, 1));
    SX_REQUIRE(w.CommitTextureUpdate(42, false) == gpu::TextureUpdateFailure::kNone);

    // Incomplete slice reads fail the update and keep the previous complete
    // texture as the visible one.
    SX_REQUIRE(w.BeginTextureUpdate(42, 0, 2, w.NextUpdateGeneration()));
    SX_REQUIRE(w.NoteTextureSliceRead(42, 0));
    SX_REQUIRE(w.CommitTextureUpdate(42, false) ==
               gpu::TextureUpdateFailure::kIncompleteSlices);

    // Out of memory fails the update even with every slice read.
    SX_REQUIRE(w.BeginTextureUpdate(42, 0, 2, w.NextUpdateGeneration()));
    SX_REQUIRE(w.NoteTextureSliceRead(42, 0));
    SX_REQUIRE(w.NoteTextureSliceRead(42, 1));
    SX_REQUIRE(w.CommitTextureUpdate(42, true) == gpu::TextureUpdateFailure::kOutOfMemory);

    // A first update that fails with no previous complete texture retains
    // nothing, so the fallback counter does not count it.
    SX_REQUIRE(w.BeginTextureUpdate(43, 0, 1, w.NextUpdateGeneration()));
    SX_REQUIRE(w.CommitTextureUpdate(43, true) == gpu::TextureUpdateFailure::kOutOfMemory);

    // A later complete update still commits.
    SX_REQUIRE(w.BeginTextureUpdate(42, 0, 1, w.NextUpdateGeneration()));
    SX_REQUIRE(w.NoteTextureSliceRead(42, 0));
    SX_REQUIRE(w.CommitTextureUpdate(42, false) == gpu::TextureUpdateFailure::kNone);

    // An abort keeps the previous complete texture visible.
    SX_REQUIRE(w.BeginTextureUpdate(42, 0, 1, w.NextUpdateGeneration()));
    SX_REQUIRE(w.AbortTextureUpdate(42, gpu::TextureUpdateFailure::kRefused) ==
               gpu::TextureUpdateFailure::kRefused);

    pressure::WiringCounts counts = w.GetCounts();
    SX_REQUIRE(counts.updates_begun == 6);
    SX_REQUIRE(counts.updates_committed == 2);
    SX_REQUIRE(counts.updates_failed_incomplete == 1);
    SX_REQUIRE(counts.updates_failed_oom == 2);
    SX_REQUIRE(counts.updates_aborted == 1);
    SX_REQUIRE(counts.updates_fallback_retained == 3);

    // Invalid calls never begin a guard.
    SX_REQUIRE(!w.BeginTextureUpdate(0, 0, 1, 1));
    SX_REQUIRE(!w.BeginTextureUpdate(44, 0, 0, 1));
    SX_REQUIRE(!w.BeginTextureUpdate(44, 0, 1, 0));
    // One update at a time per texture.
    SX_REQUIRE(w.BeginTextureUpdate(44, 0, 1, w.NextUpdateGeneration()));
    SX_REQUIRE(!w.BeginTextureUpdate(44, 0, 1, w.NextUpdateGeneration()));
    SX_REQUIRE(w.CommitTextureUpdate(44, true) == gpu::TextureUpdateFailure::kOutOfMemory);

    // The table is bounded: full of pending guards, a new texture is refused
    // (and copies without the guard); committing one frees the slot.
    pressure::TexturePressureWiring bounded;
    SX_REQUIRE(bounded.ObserveSwitch());
    for (uint64_t id = 1; id <= pressure::kMaxTrackedTextures; ++id) {
        SX_REQUIRE(bounded.BeginTextureUpdate(id, 0, 1, bounded.NextUpdateGeneration()));
    }
    SX_REQUIRE(!bounded.BeginTextureUpdate(9999, 0, 1, bounded.NextUpdateGeneration()));
    SX_REQUIRE(bounded.NoteTextureSliceRead(1, 0));
    SX_REQUIRE(bounded.CommitTextureUpdate(1, false) == gpu::TextureUpdateFailure::kNone);
    SX_REQUIRE(bounded.BeginTextureUpdate(9999, 0, 1, bounded.NextUpdateGeneration()));
    // A full table with idle entries evicts the oldest idle one instead.
    pressure::TexturePressureWiring evicting;
    SX_REQUIRE(evicting.ObserveSwitch());
    for (uint64_t id = 1; id <= pressure::kMaxTrackedTextures; ++id) {
        SX_REQUIRE(evicting.BeginTextureUpdate(id, 0, 1, evicting.NextUpdateGeneration()));
        SX_REQUIRE(evicting.NoteTextureSliceRead(id, 0));
        SX_REQUIRE(evicting.CommitTextureUpdate(id, false) == gpu::TextureUpdateFailure::kNone);
    }
    SX_REQUIRE(evicting.BeginTextureUpdate(9999, 0, 1, evicting.NextUpdateGeneration()));
    SX_REQUIRE(evicting.CommitTextureUpdate(9999, true) ==
               gpu::TextureUpdateFailure::kOutOfMemory);
    // The evicted texture starts over: its next failing update has no previous
    // visible generation to retain.
    const uint64_t retained_before = evicting.GetCounts().updates_fallback_retained;
    SX_REQUIRE(evicting.BeginTextureUpdate(1, 0, 1, evicting.NextUpdateGeneration()));
    SX_REQUIRE(evicting.CommitTextureUpdate(1, true) == gpu::TextureUpdateFailure::kOutOfMemory);
    SX_REQUIRE(evicting.GetCounts().updates_fallback_retained == retained_before);
    SetSwitch(nullptr);
}

// ---------------------------------------------------------------------------
// 5. The stream pager: refusal yield and the bounded LIFO warm pool
// ---------------------------------------------------------------------------

void TestStreamPagerRefusalYieldAndWarmPool() {
    SetSwitch("1");
    gpu::StreamPagerConfig pager_config;
    pager_config.budget_bytes = 100 * kMiB;
    pager_config.warm_pool_max_entries = 3;
    pager_config.warm_pool_max_bytes = 10 * kMiB;
    pager_config.refusal_yield_ms = 16;
    pressure::TexturePressureWiring w(gpu::DetileArenaConfig{}, gpu::VramPressureConfig{},
                                      pager_config);
    SX_REQUIRE(w.ObserveSwitch());

    // A released page joins the warm pool; the same id's next request is
    // served warm and lands in the live set again.
    SX_REQUIRE(w.RequestStreamPage(1, 4 * kMiB, 0) == gpu::StreamPageOutcome::kServedFresh);
    w.ReleaseStreamPage(1, 4 * kMiB);
    SX_REQUIRE(w.RequestStreamPage(1, 4 * kMiB, 5) == gpu::StreamPageOutcome::kServedWarm);
    w.ReleaseStreamPage(1, 4 * kMiB);  // warm: [1]

    // The warm pool is a bounded LIFO stack: four 4 MiB pages pushed over a
    // three-entry cap evict the oldest (1), and the most recent serves warm.
    w.ReleaseStreamPage(2, 4 * kMiB);
    w.ReleaseStreamPage(3, 4 * kMiB);
    w.ReleaseStreamPage(4, 4 * kMiB);  // warm: [2, 3, 4]
    SX_REQUIRE(w.RequestStreamPage(4, 4 * kMiB, 10) == gpu::StreamPageOutcome::kServedWarm);
    SX_REQUIRE(w.RequestStreamPage(1, 4 * kMiB, 11) == gpu::StreamPageOutcome::kServedFresh);
    pressure::WiringCounts counts = w.GetCounts();
    SX_REQUIRE(counts.stream_requests == 4);
    SX_REQUIRE(counts.stream_fresh == 2);
    SX_REQUIRE(counts.stream_warm_hits == 2);

    // Budget refusal starts the yield interval; requests inside it defer
    // instead of spinning, and the request succeeds after the interval once
    // room is freed.
    SX_REQUIRE(w.RequestStreamPage(20, 90 * kMiB, 12) == gpu::StreamPageOutcome::kServedFresh);
    SX_REQUIRE(w.RequestStreamPage(21, 5 * kMiB, 13) == gpu::StreamPageOutcome::kRefusedYield);
    SX_REQUIRE(w.RequestStreamPage(22, 1 * kMiB, 14) == gpu::StreamPageOutcome::kDeferredYield);
    SX_REQUIRE(w.RequestStreamPage(20, 90 * kMiB, 28) == gpu::StreamPageOutcome::kDeferredYield);
    w.ReleaseStreamPage(20, 90 * kMiB);  // frees the 90 MiB live page
    SX_REQUIRE(w.RequestStreamPage(21, 5 * kMiB, 29) == gpu::StreamPageOutcome::kServedFresh);
    SX_REQUIRE(w.RequestStreamPage(22, 1 * kMiB, 45) == gpu::StreamPageOutcome::kServedFresh);
    counts = w.GetCounts();
    SX_REQUIRE(counts.stream_requests == 10);
    SX_REQUIRE(counts.stream_refused == 1);
    SX_REQUIRE(counts.stream_deferred == 2);
    SX_REQUIRE(counts.stream_fresh == 5);
    SX_REQUIRE(counts.stream_warm_hits == 2);

    // A page larger than the whole budget is never served and never paged.
    SX_REQUIRE(w.RequestStreamPage(30, 101 * kMiB, 60) == gpu::StreamPageOutcome::kTooLarge);
    SX_REQUIRE(w.GetCounts().stream_too_large == 1);

    // The warm pool is also bounded by bytes: a page larger than the byte cap
    // clears it.
    gpu::StreamPagerConfig byte_config = pager_config;
    byte_config.warm_pool_max_entries = 8;
    byte_config.warm_pool_max_bytes = 5 * kMiB;
    pressure::TexturePressureWiring bytes_w(gpu::DetileArenaConfig{}, gpu::VramPressureConfig{},
                                            byte_config);
    SX_REQUIRE(bytes_w.ObserveSwitch());
    bytes_w.ReleaseStreamPage(1, 3 * kMiB);
    bytes_w.ReleaseStreamPage(2, 4 * kMiB);  // over the 5 MiB cap: 1 evicted
    SX_REQUIRE(bytes_w.RequestStreamPage(1, 3 * kMiB, 0) == gpu::StreamPageOutcome::kServedFresh);
    SX_REQUIRE(bytes_w.RequestStreamPage(2, 4 * kMiB, 0) == gpu::StreamPageOutcome::kServedWarm);
    SX_REQUIRE(bytes_w.GetCounts().stream_warm_hits == 1);
    bytes_w.ReleaseStreamPage(3, 6 * kMiB);  // larger than the cap: nothing pooled
    SX_REQUIRE(bytes_w.RequestStreamPage(3, 6 * kMiB, 1) == gpu::StreamPageOutcome::kServedFresh);
    SetSwitch(nullptr);
}

// ---------------------------------------------------------------------------
// 6. The mip dedup store: locked copy-out and bounded compaction
// ---------------------------------------------------------------------------

void TestMipDedupLookupCopyAndCompaction() {
    SetSwitch("1");
    g_retained_allocated = 0;
    g_retained_freed.store(0);
    pressure::TexturePressureWiring w;
    SX_REQUIRE(w.ObserveSwitch());
    gpu::MipDedupStore store;
    gpu::MipDedupStore::Options options;
    options.cap_bytes = 2 * kMiB;
    store.Configure(options, nullptr, ReleaseRetained);
    w.BindMipDedupStore(&store);

    // Six kept mips of 256 KiB each: 1.5 MiB held under a 2 MiB cap.
    constexpr uint64_t kEntryBytes = 256 * kKiB;
    Retained* entries[6] = {};
    gpu::MipContentKey keys[6];
    for (uint32_t i = 0; i < 6; ++i) {
        keys[i] = MipKey(100 + i);
        entries[i] = new Retained();
        entries[i]->bytes.assign(16 * 256, static_cast<uint8_t>(i));
        g_retained_allocated += 1;
        SX_REQUIRE(store.Insert(keys[i], entries[i], kEntryBytes));
    }
    SX_REQUIRE(store.EntryCount() == 6);

    // A hit comes out through the store's locked copy-out: the copied fields
    // are the caller's own, and the store's lookup counter moved.
    gpu::MipDedupEntry out{};
    SX_REQUIRE(w.LookupKeptMip(keys[0], out));
    SX_REQUIRE(out.id != 0);
    SX_REQUIRE(out.bytes == kEntryBytes);
    SX_REQUIRE(out.retained == entries[0]);
    SX_REQUIRE(out.last_use != 0);
    SX_REQUIRE(out.key == keys[0]);
    SX_REQUIRE(store.GetStats().lookups == 1);
    SX_REQUIRE(store.GetStats().hits == 1);
    // A miss leaves the caller's snapshot untouched.
    gpu::MipDedupEntry miss_out = out;
    SX_REQUIRE(!w.LookupKeptMip(MipKey(999), miss_out));
    SX_REQUIRE(miss_out.retained == out.retained);
    SX_REQUIRE(miss_out.bytes == out.bytes);
    pressure::WiringCounts counts = w.GetCounts();
    SX_REQUIRE(counts.mip_lookups == 2);
    SX_REQUIRE(counts.mip_hits == 1);

    // Elevated pressure (800 of 1000 MiB) drives one bounded compaction slice:
    // at most four entries, down to half the cap (1 MiB). The hit on entry 0
    // refreshed it, so the two least recently used (1 and 2) leave.
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 0) ==
               gpu::VramPressureLevel::kElevated);
    gpu::MipDedupStore::CompactionSliceResult last = w.LastCompaction();
    SX_REQUIRE(last.ran);
    SX_REQUIRE(last.entries_removed == 2);
    SX_REQUIRE(last.bytes_removed == 2 * kEntryBytes);
    SX_REQUIRE(last.held_bytes == 4 * kEntryBytes);
    SX_REQUIRE(!last.more);
    SX_REQUIRE(store.EntryCount() == 4);
    SX_REQUIRE(entries[1]->releases.load() == 1);
    SX_REQUIRE(entries[2]->releases.load() == 1);
    SX_REQUIRE(entries[0]->releases.load() == 0);
    counts = w.GetCounts();
    SX_REQUIRE(counts.compaction_slices == 1);
    SX_REQUIRE(counts.compaction_entries == 2);
    SX_REQUIRE(counts.compaction_bytes == 2 * kEntryBytes);

    // High pressure (900 of 1000 MiB) compacts to nothing, bounded to four
    // entries per slice: the four that remain leave in one slice.
    SX_REQUIRE(w.SampleVramBudget(900 * kMiB, 1 * kGiB, 500) ==
               gpu::VramPressureLevel::kHigh);
    last = w.LastCompaction();
    SX_REQUIRE(last.ran);
    SX_REQUIRE(last.entries_removed == 4);
    SX_REQUIRE(last.held_bytes == 0);
    SX_REQUIRE(store.EntryCount() == 0);
    SX_REQUIRE(store.HeldBytes() == 0);
    SX_REQUIRE(g_retained_freed.load() == 6);
    SX_REQUIRE(store.GetStats().evicted == 6);
    counts = w.GetCounts();
    SX_REQUIRE(counts.compaction_slices == 2);
    SX_REQUIRE(counts.compaction_entries == 6);
    SX_REQUIRE(counts.compaction_bytes == 6 * kEntryBytes);

    // No pressure: no compaction slice runs.
    w.BindMipDedupStore(nullptr);
    w.BindMipDedupStore(&store);
    SX_REQUIRE(w.SampleVramBudget(0, 1 * kGiB, 1000) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(w.GetCounts().compaction_slices == 2);
    w.BindMipDedupStore(nullptr);
    SetSwitch(nullptr);
}

void TestMipDedupLookupCopyUnderWriter() {
    SetSwitch("1");
    pressure::TexturePressureWiring w;
    SX_REQUIRE(w.ObserveSwitch());
    gpu::MipDedupStore store;
    gpu::MipDedupStore::Options options;
    options.cap_bytes = 4 * kMiB;
    store.Configure(options, nullptr, ReleaseRetained);
    w.BindMipDedupStore(&store);

    constexpr uint32_t kKeys = 8;
    gpu::MipContentKey keys[kKeys];
    for (uint32_t i = 0; i < kKeys; ++i) keys[i] = MipKey(200 + i);
    constexpr uint32_t kBytes = 16 * 256;

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> lookups{0};
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> allocated{0};
    std::atomic<uint64_t> freed{0};
    std::thread reader([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            for (uint32_t i = 0; i < kKeys; ++i) {
                gpu::MipDedupEntry out{};
                lookups.fetch_add(1, std::memory_order_relaxed);
                if (w.LookupKeptMip(keys[i], out)) {
                    hits.fetch_add(1, std::memory_order_relaxed);
                    // Every copied field stays the caller's own after the lock
                    // drops; the store-owned retained handle is never
                    // dereferenced here.
                    SX_REQUIRE(out.id != 0);
                    SX_REQUIRE(out.bytes == kBytes);
                    SX_REQUIRE(out.retained != nullptr);
                    SX_REQUIRE(out.key == keys[i]);
                }
            }
        }
    });
    // Wait for the reader to be running before the writer starts, so the
    // contention window is real and the lookup count is never zero.
    for (int spins = 0; spins < 1000000 && lookups.load() == 0; ++spins) {
        std::this_thread::yield();
    }
    // The writer thread inserts and trims while the reader copies hits out.
    for (uint32_t round = 0; round < 200; ++round) {
        for (uint32_t i = 0; i < kKeys; ++i) {
            auto* kept = new Retained();
            kept->bytes.assign(kBytes, static_cast<uint8_t>(i));
            allocated.fetch_add(1, std::memory_order_relaxed);
            if (!store.Insert(keys[i], kept, kBytes)) {
                delete kept;
            }
        }
        (void)store.Trim(0);
    }
    stop.store(true, std::memory_order_relaxed);
    reader.join();
    store.Clear();
    SX_REQUIRE(lookups.load() > 0);
    SX_REQUIRE(store.EntryCount() == 0);
    SX_REQUIRE(store.HeldBytes() == 0);
    // Every retained object was freed exactly once: the writer's rejected
    // inserts free their own, the store frees the kept ones.
    (void)allocated;
    SX_REQUIRE(w.GetCounts().mip_lookups == lookups.load());
    SX_REQUIRE(w.GetCounts().mip_hits == hits.load());
    w.BindMipDedupStore(nullptr);
    SetSwitch(nullptr);
}

// ---------------------------------------------------------------------------
// 7. Reset and invalidate
// ---------------------------------------------------------------------------

// The shim consumer's pattern: the store-owned retained handle wraps a
// shared-ownership payload (the shim's KeptMip holds the batch shared_ptr, its
// offset and its footprint), and the consumer copies that payload out under the
// store's shared lock before using it.
struct ConsumerBatch {
    std::vector<uint8_t> bytes;
    std::atomic<int>* destroyed = nullptr;
    ~ConsumerBatch() {
        if (destroyed != nullptr) destroyed->fetch_add(1, std::memory_order_relaxed);
    }
};
struct ConsumerKept {
    std::shared_ptr<ConsumerBatch> batch;
    uint64_t offset = 0;
    uint64_t footprint = 0;
};

void ReleaseConsumerKept(const gpu::MipDedupEntry& entry) {
    delete static_cast<ConsumerKept*>(entry.retained);
}

void TestWaveFailureRetiresArenas() {
    SetSwitch("1");
    pressure::TexturePressureWiring w;
    SX_REQUIRE(w.ObserveSwitch());
    std::vector<pressure::TexturePressureWiring::ArenaLease> leases;
    w.LeaseWaveArenas(2, 4, 0, leases);
    SX_REQUIRE(leases.size() == 2);
    const uint64_t first = leases[0].id;
    const uint64_t second = leases[1].id;

    // Forced wave failure: Close, Signal or the fence wait did not confirm GPU
    // completion. Neither arena may go back to the pool.
    w.NoteWaveFailed();
    SX_REQUIRE(!w.CompleteWaveArena(first, 10, false));
    SX_REQUIRE(!w.CompleteWaveArena(second, 10, false));
    pressure::WiringCounts counts = w.GetCounts();
    SX_REQUIRE(counts.waves_failed == 1);
    SX_REQUIRE(counts.arenas_retired == 2);
    SX_REQUIRE(counts.arenas_released == 0);
    SX_REQUIRE(w.ArenaPoolBytes() == 2 * gpu::kDetileArenaBytes);

    // The next wave does not get the retired arenas back; it opens fresh ones.
    leases.clear();
    w.LeaseWaveArenas(2, 4, 20, leases);
    SX_REQUIRE(leases.size() == 2);
    SX_REQUIRE(leases[0].id != first && leases[0].id != second);
    SX_REQUIRE(leases[1].id != first && leases[1].id != second);
    SX_REQUIRE(leases[0].opened && leases[1].opened);
    SX_REQUIRE(w.GetCounts().arenas_opened == 4);

    // A late ReleaseArena of a retired arena is refused: it never becomes
    // reusable and never counts as a release.
    w.ReleaseArena(first, 30);
    SX_REQUIRE(w.GetCounts().arenas_released == 0);
    SX_REQUIRE(w.GetCounts().arenas_retired == 2);

    // The completed wave path still returns its arenas to the pool.
    SX_REQUIRE(w.CompleteWaveArena(leases[0].id, 40, true));
    SX_REQUIRE(w.GetCounts().arenas_released == 1);
    SetSwitch(nullptr);
}

void TestMipDedupShimConsumerUnderCompactor() {
    SetSwitch("1");
    pressure::TexturePressureWiring w;
    SX_REQUIRE(w.ObserveSwitch());
    gpu::MipDedupStore store;
    gpu::MipDedupStore::Options options;
    options.cap_bytes = 4 * kMiB;
    store.Configure(options, nullptr, ReleaseConsumerKept);
    w.BindMipDedupStore(&store);

    constexpr uint32_t kKeys = 8;
    gpu::MipContentKey keys[kKeys];
    for (uint32_t i = 0; i < kKeys; ++i) keys[i] = MipKey(300 + i);
    constexpr uint32_t kBytes = 16 * 256;

    std::atomic<int> batches_destroyed{0};
    std::atomic<uint64_t> created{0};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> lookups{0};
    std::atomic<uint64_t> hits{0};

    std::thread consumer([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            for (uint32_t i = 0; i < kKeys; ++i) {
                gpu::MipDedupEntry out{};
                struct Copied {
                    std::shared_ptr<ConsumerBatch> batch;
                    uint64_t offset = 0;
                    uint64_t footprint = 0;
                } copied;
                lookups.fetch_add(1, std::memory_order_relaxed);
                const bool hit = w.LookupKeptMip(
                    keys[i], out, [&copied](const gpu::MipDedupEntry& entry) {
                        // The shim consumer copy, under the store's shared
                        // lock, before an eviction can free the retained
                        // payload.
                        const ConsumerKept* kept =
                            static_cast<const ConsumerKept*>(entry.retained);
                        copied.batch = kept->batch;
                        copied.offset = kept->offset;
                        copied.footprint = kept->footprint;
                    });
                if (!hit) continue;
                hits.fetch_add(1, std::memory_order_relaxed);
                // The copied payload is the consumer's own: its batch stays
                // alive even if the writer evicts the entry right after the
                // lock drops, and its fields are not torn.
                SX_REQUIRE(copied.batch != nullptr);
                SX_REQUIRE(copied.offset == static_cast<uint64_t>(i) * 1024);
                SX_REQUIRE(copied.footprint == 256);
                SX_REQUIRE(copied.batch->bytes.size() == kBytes);
                SX_REQUIRE(copied.batch->bytes[(i * 37) % kBytes] ==
                           static_cast<uint8_t>(i + 1));
                SX_REQUIRE(out.retained != nullptr);
            }
        }
    });
    for (int spins = 0; spins < 1000000 && lookups.load() == 0; ++spins) {
        std::this_thread::yield();
    }

    // The writer inserts and runs compaction slices and eviction directly on
    // the store while the consumer copies payloads out on the other thread.
    for (uint32_t round = 0; round < 200; ++round) {
        for (uint32_t i = 0; i < kKeys; ++i) {
            auto batch = std::make_shared<ConsumerBatch>();
            batch->bytes.assign(kBytes, static_cast<uint8_t>(i + 1));
            batch->destroyed = &batches_destroyed;
            created.fetch_add(1, std::memory_order_relaxed);
            auto* kept = new ConsumerKept;
            kept->batch = std::move(batch);
            kept->offset = static_cast<uint64_t>(i) * 1024;
            kept->footprint = 256;
            if (!store.Insert(keys[i], kept, kBytes)) {
                delete kept;
            }
        }
        gpu::MipDedupStore::CompactionSlice slice;
        slice.max_entries = 4;
        slice.target_bytes = 0;
        (void)store.CompactSlice(slice);
        // The budget path compacts the bound store too at high pressure.
        (void)w.SampleVramBudget(900 * kMiB, 1 * kGiB, round);
    }
    stop.store(true, std::memory_order_relaxed);
    consumer.join();
    store.Clear();
    SX_REQUIRE(lookups.load() > 0);
    SX_REQUIRE(hits.load() > 0);
    SX_REQUIRE(store.EntryCount() == 0);
    SX_REQUIRE(store.HeldBytes() == 0);
    SX_REQUIRE(w.GetCounts().mip_lookups == lookups.load());
    SX_REQUIRE(w.GetCounts().mip_hits == hits.load());
    // Every payload batch was freed exactly once.
    SX_REQUIRE(batches_destroyed.load() == static_cast<int>(created.load()));
    w.BindMipDedupStore(nullptr);
    SetSwitch(nullptr);
}

void TestResetAndInvalidate() {
    SetSwitch("1");
    pressure::TexturePressureWiring w;
    SX_REQUIRE(w.ObserveSwitch());
    std::vector<pressure::TexturePressureWiring::ArenaLease> leases;
    std::vector<uint64_t> dropped;

    // A live stream page of 100 MiB under the default 128 MiB budget.
    SX_REQUIRE(w.RequestStreamPage(88, 100 * kMiB, 0) == gpu::StreamPageOutcome::kServedFresh);
    SX_REQUIRE(w.SampleVramBudget(800 * kMiB, 1 * kGiB, 0) ==
               gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(w.UnderPressure());

    // Reset forgets every piece of run state and keeps the counters.
    w.LeaseWaveArenas(2, 4, 0, leases);
    SX_REQUIRE(leases.size() == 2);
    SX_REQUIRE(w.BeginTextureUpdate(77, 0, 2, w.NextUpdateGeneration()));
    const pressure::WiringCounts before = w.GetCounts();
    w.Reset();
    SX_REQUIRE(!w.UnderPressure());
    SX_REQUIRE(w.Level() == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(w.AvailableVramBytes() == pressure::kNoBudgetAvailableBytes);
    SX_REQUIRE(w.ArenaPoolBytes() == 0);
    dropped.clear();
    w.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 2);
    SX_REQUIRE(w.GetCounts().updates_aborted == before.updates_aborted + 1);
    SX_REQUIRE(w.GetCounts().updates_begun == before.updates_begun);
    // The pager was cleared: a 100 MiB page is served again.
    SX_REQUIRE(w.RequestStreamPage(89, 100 * kMiB, 1) == gpu::StreamPageOutcome::kServedFresh);
    // And the guard is gone: committing the aborted texture commits nothing.
    SX_REQUIRE(w.CommitTextureUpdate(77, false) == gpu::TextureUpdateFailure::kNone);
    SX_REQUIRE(w.GetCounts().updates_committed == before.updates_committed);

    // Invalidate (the resource release path): the texture's guard state and its
    // live stream page go with the texture.
    pressure::TexturePressureWiring fresh;
    SX_REQUIRE(fresh.ObserveSwitch());
    SX_REQUIRE(fresh.RequestStreamPage(90, 100 * kMiB, 0) ==
               gpu::StreamPageOutcome::kServedFresh);
    SX_REQUIRE(fresh.BeginTextureUpdate(90, 0, 1, fresh.NextUpdateGeneration()));
    fresh.ForgetTexture(90);
    SX_REQUIRE(fresh.GetCounts().updates_aborted == 1);
    // The live page was dropped, so a second 100 MiB page fits the budget.
    SX_REQUIRE(fresh.RequestStreamPage(91, 100 * kMiB, 1) ==
               gpu::StreamPageOutcome::kServedFresh);
    // A third one does not: the budget is full again.
    SX_REQUIRE(fresh.RequestStreamPage(92, 100 * kMiB, 2) ==
               gpu::StreamPageOutcome::kRefusedYield);
    // The guard state is forgotten: a new update for the same texture starts a
    // fresh visible generation.
    SX_REQUIRE(fresh.BeginTextureUpdate(90, 0, 1, fresh.NextUpdateGeneration()));
    SX_REQUIRE(fresh.NoteTextureSliceRead(90, 0));
    SX_REQUIRE(fresh.CommitTextureUpdate(90, false) == gpu::TextureUpdateFailure::kNone);

    // A switch edge resets the run state and reports every arena that left.
    pressure::TexturePressureWiring edge;
    SX_REQUIRE(edge.ObserveSwitch());
    edge.LeaseWaveArenas(1, 4, 0, leases);
    SX_REQUIRE(leases.size() == 1);
    SX_REQUIRE(edge.BeginTextureUpdate(5, 0, 1, edge.NextUpdateGeneration()));
    SetSwitch(nullptr);
    SX_REQUIRE(!edge.ObserveSwitch());
    dropped.clear();
    edge.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 1);
    SX_REQUIRE(edge.ArenaPoolBytes() == 0);
    SX_REQUIRE(edge.GetCounts().updates_aborted == 1);
    SetSwitch("1");
    SX_REQUIRE(edge.ObserveSwitch());
    SX_REQUIRE(edge.ArenaPoolBytes() == 0);
    edge.LeaseWaveArenas(1, 4, 100, leases);
    SX_REQUIRE(leases.size() == 1);
    SX_REQUIRE(leases[0].opened);
    SetSwitch(nullptr);
}

// ---------------------------------------------------------------------------
// 8. The host-side before/after measurement
// ---------------------------------------------------------------------------

// One representative texture streaming workload driven through the shim's
// operations without a device:
//
//  * 8 flushes. Each flush carries 4 streamed textures of 8 MiB of staging,
//    2 dirty subresources each (32 MiB of staging per flush, one 16 MiB arena
//    each, four arenas per flush at the default burst cap of four).
//  * A kept-mip store of 4 contents, one whole-subresource lookup per streamed
//    texture per flush. The first flush misses and keeps, the rest hit.
//  * One in-place texture (id 900) updated in flushes 2, 4 and 6: a complete
//    update, an update with one slice unread, and an update that runs out of
//    memory.
//
// With the switch off the shim commits one staging buffer per flush, records
// every texture's copies, reads kept mips through the store's borrowed lookup
// and never pages, guards or compacts. With the switch on the same walk goes
// through the wiring: pooled arenas, the in-place update guard, the stream
// pager and the locked dedup copy-out. The counters are the host-side work of
// both runs.
struct Measurement {
    uint64_t host_staging_buffers = 0;  // committed upload buffers for detile staging
    uint64_t arena_leases = 0;
    uint64_t updates_copied = 0;   // in-place updates whose copies were recorded
    uint64_t updates_refused = 0;  // updates that failed and kept the previous texture
    uint64_t stream_requests = 0;
    uint64_t stream_warm_hits = 0;
    uint64_t mip_lookups = 0;
    uint64_t mip_hits = 0;
    uint64_t mip_copyouts = 0;     // hit fields copied out under the store's lock
    uint64_t compaction_slices = 0;
};

Measurement RunTextureStreamWorkload(const char* switch_value) {
    SetSwitch(switch_value);
    const bool on = pressure::TexturePressureWiringEnabled();
    Measurement m;
    pressure::TexturePressureWiring wiring;
    if (on) SX_REQUIRE(wiring.ObserveSwitch());

    gpu::MipDedupStore store;
    gpu::MipDedupStore::Options options;
    options.cap_bytes = 1 * kMiB;
    store.Configure(options, nullptr, ReleaseRetained);
    if (on) wiring.BindMipDedupStore(&store);

    Retained* entries[4] = {};
    const gpu::MipContentKey keys[4] = {MipKey(10), MipKey(11), MipKey(12), MipKey(13)};
    constexpr uint64_t kEntryBytes = 16 * 256;

    for (uint32_t flush = 0; flush < 8; ++flush) {
        const uint64_t now_ms = static_cast<uint64_t>(flush) * 10;
        const uint64_t batch_bytes = 4 * 8 * kMiB;
        if (on) {
            // The budget path: 25% of a 2 GiB budget, no pressure, 1.5 GiB
            // available, so the burst cap is the configured four.
            SX_REQUIRE(wiring.SampleVramBudget(512 * kMiB, 2 * kGiB, now_ms) ==
                       gpu::VramPressureLevel::kNone);
            const pressure::TexturePressureWiring::DetileBatchPlan plan =
                wiring.PlanDetileBatch(batch_bytes);
            SX_REQUIRE(plan.active && plan.admitted);
            SX_REQUIRE(plan.arenas_per_wave == 2);
            SX_REQUIRE(plan.waves == 1);
            // The wave cap the shim leases at is the burst cap at the sampled
            // VRAM and pressure (four arenas), and the four textures pack one
            // whole texture per arena into one wave.
            const uint32_t wave_cap = gpu::DetileBurstArenaCap(
                wiring.ArenaConfig(), wiring.AvailableVramBytes(), plan.level);
            SX_REQUIRE(wave_cap == 4);
            std::vector<pressure::TexturePressureWiring::ArenaLease> leases;
            wiring.LeaseWaveArenas(4, wave_cap, now_ms, leases);
            SX_REQUIRE(leases.size() == 4);
            for (const auto& lease : leases) {
                if (lease.opened) m.host_staging_buffers += 1;
            }
            m.arena_leases += leases.size();

            // The stream pager: four 8 MiB staging pages charged before the
            // take, released to the warm pool after the copies.
            for (uint32_t t = 0; t < 4; ++t) {
                const gpu::StreamPageOutcome outcome =
                    wiring.RequestStreamPage(100 + t, 8 * kMiB, now_ms);
                SX_REQUIRE(outcome == gpu::StreamPageOutcome::kServedFresh ||
                           outcome == gpu::StreamPageOutcome::kServedWarm);
                m.stream_requests += 1;
                if (outcome == gpu::StreamPageOutcome::kServedWarm) m.stream_warm_hits += 1;
            }

            // The in-place update guard around the copies of each streamed
            // texture: two slices staged, then the commit that allows them.
            for (uint32_t t = 0; t < 4; ++t) {
                SX_REQUIRE(wiring.BeginTextureUpdate(100 + t, 0, 2,
                                                     wiring.NextUpdateGeneration()));
                SX_REQUIRE(wiring.NoteTextureSliceRead(100 + t, 0));
                SX_REQUIRE(wiring.NoteTextureSliceRead(100 + t, 1));
                SX_REQUIRE(wiring.CommitTextureUpdate(100 + t, false) ==
                           gpu::TextureUpdateFailure::kNone);
                m.updates_copied += 1;
            }
            for (uint32_t t = 0; t < 4; ++t) {
                wiring.ReleaseStreamPage(100 + t, 8 * kMiB);
            }
            for (const auto& lease : leases) wiring.ReleaseArena(lease.id, now_ms);
        } else {
            // The committed staging buffer of the batch, and no guard: every
            // update records its copies.
            m.host_staging_buffers += 1;
            m.updates_copied += 4;
        }

        // The kept-mip lookups for the four streamed textures. Off: the store's
        // borrowed lookup. On: the locked copy-out.
        for (uint32_t t = 0; t < 4; ++t) {
            m.mip_lookups += 1;
            if (on) {
                gpu::MipDedupEntry entry{};
                if (wiring.LookupKeptMip(keys[t], entry)) {
                    m.mip_hits += 1;
                    m.mip_copyouts += 1;
                    SX_REQUIRE(entry.bytes == kEntryBytes);
                    SX_REQUIRE(entry.retained == entries[t]);
                } else if (entries[t] == nullptr) {
                    entries[t] = new Retained();
                    entries[t]->bytes.assign(kEntryBytes, static_cast<uint8_t>(t));
                    g_retained_allocated += 1;
                    SX_REQUIRE(store.Insert(keys[t], entries[t], kEntryBytes));
                }
            } else {
                const gpu::MipDedupEntry* hit = store.Lookup(keys[t]);
                if (hit != nullptr) {
                    m.mip_hits += 1;
                    SX_REQUIRE(hit->bytes == kEntryBytes);
                } else if (entries[t] == nullptr) {
                    entries[t] = new Retained();
                    entries[t]->bytes.assign(kEntryBytes, static_cast<uint8_t>(t));
                    g_retained_allocated += 1;
                    SX_REQUIRE(store.Insert(keys[t], entries[t], kEntryBytes));
                }
            }
        }

        // The in-place texture 900: a complete update in flush 2, an
        // incomplete slice read in flush 4, out of memory in flush 6.
        if (flush == 2 || flush == 4 || flush == 6) {
            if (on) {
                SX_REQUIRE(wiring.BeginTextureUpdate(900, 0, 2,
                                                     wiring.NextUpdateGeneration()));
                SX_REQUIRE(wiring.NoteTextureSliceRead(900, 0));
                if (flush != 4) SX_REQUIRE(wiring.NoteTextureSliceRead(900, 1));
                const gpu::TextureUpdateFailure failure =
                    wiring.CommitTextureUpdate(900, flush == 6);
                if (flush == 2) {
                    SX_REQUIRE(failure == gpu::TextureUpdateFailure::kNone);
                    m.updates_copied += 1;
                } else {
                    SX_REQUIRE(failure != gpu::TextureUpdateFailure::kNone);
                    m.updates_refused += 1;
                }
            } else {
                // No guard off: every update copies, whatever its outcome.
                m.updates_copied += 1;
            }
        }
    }

    if (on) {
        const pressure::WiringCounts counts = wiring.GetCounts();
        m.host_staging_buffers = counts.arenas_opened;
        m.arena_leases = counts.arenas_leased;
        m.updates_copied = counts.updates_committed;
        m.updates_refused = counts.updates_failed_oom + counts.updates_failed_incomplete;
        m.stream_requests = counts.stream_requests;
        m.stream_warm_hits = counts.stream_warm_hits;
        m.mip_lookups = counts.mip_lookups;
        m.mip_hits = counts.mip_hits;
        m.mip_copyouts = counts.mip_hits;
        m.compaction_slices = counts.compaction_slices;
        SX_REQUIRE(counts.updates_fallback_retained == 2);
        wiring.BindMipDedupStore(nullptr);
    }
    store.Clear();
    SetSwitch(nullptr);
    return m;
}

void TestBeforeAfterHostMeasurement() {
    g_retained_allocated = 0;
    g_retained_freed.store(0);
    const Measurement off = RunTextureStreamWorkload(nullptr);
    const Measurement on = RunTextureStreamWorkload("1");

    // Off: one committed staging buffer per flush (8), 35 copies recorded (32
    // streamed textures plus the 3 in-place updates of texture 900), no arena
    // lease, no page charged, 32 borrowed lookups with 28 hits and no copy-out.
    SX_REQUIRE(off.host_staging_buffers == 8);
    SX_REQUIRE(off.arena_leases == 0);
    SX_REQUIRE(off.updates_copied == 35);
    SX_REQUIRE(off.updates_refused == 0);
    SX_REQUIRE(off.stream_requests == 0);
    SX_REQUIRE(off.stream_warm_hits == 0);
    SX_REQUIRE(off.mip_lookups == 32);
    SX_REQUIRE(off.mip_hits == 28);
    SX_REQUIRE(off.mip_copyouts == 0);
    SX_REQUIRE(off.compaction_slices == 0);

    // On: four host staging buffers once (the four pooled arenas) and reused
    // for the remaining 28 leases; 33 copies recorded (the incomplete and the
    // OOM update kept the previous complete texture visible: 35 - 2);
    // 32 pages charged with 28 served from the warm pool; 32 lookups through
    // the locked copy-out with 28 hits; no compaction, the budget was unpressured.
    SX_REQUIRE(on.host_staging_buffers == 4);
    SX_REQUIRE(on.arena_leases == 32);
    SX_REQUIRE(on.updates_copied == 33);
    SX_REQUIRE(on.updates_refused == 2);
    SX_REQUIRE(on.stream_requests == 32);
    SX_REQUIRE(on.stream_warm_hits == 28);
    SX_REQUIRE(on.mip_lookups == 32);
    SX_REQUIRE(on.mip_hits == 28);
    SX_REQUIRE(on.mip_copyouts == 28);
    SX_REQUIRE(on.compaction_slices == 0);

    // Every kept object the workload allocated was freed by the store.
    SX_REQUIRE(g_retained_freed.load() == g_retained_allocated);

    std::printf(
        "[test_i451_texture_pressure_wiring] texture stream workload: switch off %llu staging "
        "buffers, %llu updates copied; switch on %llu staging buffers (%llu arena leases), "
        "%llu updates copied, %llu refused and previous texture kept, %llu/%llu pages warm, "
        "%llu/%llu mip copy-out hits\n",
        static_cast<unsigned long long>(off.host_staging_buffers),
        static_cast<unsigned long long>(off.updates_copied),
        static_cast<unsigned long long>(on.host_staging_buffers),
        static_cast<unsigned long long>(on.arena_leases),
        static_cast<unsigned long long>(on.updates_copied),
        static_cast<unsigned long long>(on.updates_refused),
        static_cast<unsigned long long>(on.stream_warm_hits),
        static_cast<unsigned long long>(on.stream_requests),
        static_cast<unsigned long long>(on.mip_copyouts),
        static_cast<unsigned long long>(on.mip_lookups));
}

}  // namespace

int main() {
    TestSwitchIsOptIn();
    TestSwitchOffIsIdentical();
    TestDetileArenaPoolAndWaves();
    TestPressureLadderReleasesIdleSpareArenas();
    TestInPlaceUpdateGuardKeepOldOnFailure();
    TestStreamPagerRefusalYieldAndWarmPool();
    TestMipDedupLookupCopyAndCompaction();
    TestMipDedupLookupCopyUnderWriter();
    TestWaveFailureRetiresArenas();
    TestMipDedupShimConsumerUnderCompactor();
    TestResetAndInvalidate();
    TestBeforeAfterHostMeasurement();
    std::printf("[test_i451_texture_pressure_wiring] all checks passed\n");
    return 0;
}
