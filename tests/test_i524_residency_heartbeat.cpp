// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #524: heartbeat-bounded residency waits, device-removal checks
// between slices, a named timeout, the heartbeat time-to-shed signal, idle
// size caps per residency object and shedding outside the residency lock.
// Every check is device-free: the wait runs over a fake fence, the pressure
// layer over a synthetic pager and mip store.
#include "sx_check.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "blackwall/gpu/fence_wait.h"
#include "blackwall/gpu/mip_dedup.h"
#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/texture_pressure_wiring.h"
#include "blackwall/gpu/texture_stream_pressure.h"

namespace {

namespace gpu = blackwall::gpu;
namespace pressure = blackwall::gpu::pressure;

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kGiB = 1024ull * kMiB;

void SetEnv(const char* name, const char* value) {
#if defined(_MSC_VER)
    _putenv_s(name, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

struct FakeFence {
    std::vector<uint32_t> slice_requests;
    uint32_t signal_on_slice = 0;
    int32_t removed_reason = 0;
    uint32_t remove_after_slices = 0;
    uint32_t reason_polls = 0;
    gpu::FenceCompletedState completed = gpu::FenceCompletedState::Pending;
};

blackwall::gpu::FenceSliceResult WaitSlice(void* context, uint32_t slice_ms) {
    auto* fence = static_cast<FakeFence*>(context);
    fence->slice_requests.push_back(slice_ms);
    return fence->signal_on_slice != 0 &&
                   fence->slice_requests.size() >= fence->signal_on_slice
               ? blackwall::gpu::FenceSliceResult::Signalled
               : blackwall::gpu::FenceSliceResult::Timeout;
}

gpu::FenceCompletedState CompletedState(void* context) {
    auto* fence = static_cast<FakeFence*>(context);
    return fence->completed;
}

int32_t RemovedReason(void* context) {
    auto* fence = static_cast<FakeFence*>(context);
    fence->reason_polls += 1;
    if (fence->removed_reason != 0 &&
        fence->slice_requests.size() >= fence->remove_after_slices) {
        return fence->removed_reason;
    }
    return 0;
}

void TestSwitchAndParsing() {
    SX_REQUIRE(!gpu::ResidencyHeartbeatSwitchIsOn(nullptr));
    SX_REQUIRE(!gpu::ResidencyHeartbeatSwitchIsOn(""));
    SX_REQUIRE(gpu::ResidencyHeartbeatSwitchIsOn("1"));
    SX_REQUIRE(!gpu::ResidencyHeartbeatSwitchIsOn("0"));
    SX_REQUIRE(!gpu::ResidencyHeartbeatSwitchIsOn("11"));
    SX_REQUIRE(!gpu::ResidencyHeartbeatSwitchIsOn(" 1"));

    const volatile uint32_t default_ms = gpu::kDefaultResidencyHeartbeatMs;
    SX_REQUIRE(default_ms == 50u);
    SX_REQUIRE(gpu::ResidencyHeartbeatFromValue(nullptr) == default_ms);
    SX_REQUIRE(gpu::ResidencyHeartbeatFromValue("") == default_ms);
    SX_REQUIRE(gpu::ResidencyHeartbeatFromValue("0") == default_ms);
    SX_REQUIRE(gpu::ResidencyHeartbeatFromValue("-5") == default_ms);
    SX_REQUIRE(gpu::ResidencyHeartbeatFromValue("abc") == default_ms);
    SX_REQUIRE(gpu::ResidencyHeartbeatFromValue(" 4") == default_ms);
    SX_REQUIRE(gpu::ResidencyHeartbeatFromValue("25") == 25u);
    SX_REQUIRE(gpu::ResidencyHeartbeatFromValue("999999") == gpu::kResidencyHeartbeatCeilingMs);

    SetEnv(gpu::kResidencyHeartbeatEnvVar, "1");
    SetEnv(gpu::kResidencyHeartbeatMsEnvVar, "25");
    SX_REQUIRE(gpu::ResidencyHeartbeatEnabled());
    SX_REQUIRE(gpu::ResidencyHeartbeatMs() == 25u);
    SetEnv(gpu::kResidencyHeartbeatMsEnvVar, nullptr);
    SX_REQUIRE(gpu::ResidencyHeartbeatMs() == default_ms);
    SetEnv(gpu::kResidencyHeartbeatEnvVar, nullptr);
    SX_REQUIRE(!gpu::ResidencyHeartbeatEnabled());
}

void TestHeartbeatSlicingAndNamedTimeout() {
    // Switch off: the original one-second slicing and Timeout outcome remain.
    SetEnv(gpu::kResidencyHeartbeatEnvVar, nullptr);
    {
        FakeFence fence;
        const gpu::FenceWaitReport report = gpu::WaitResidencyHeartbeat(
            &fence, &WaitSlice, &RemovedReason, 120);
        SX_REQUIRE(report.outcome == gpu::FenceWaitOutcome::Timeout);
        SX_REQUIRE(report.slices == 1);
        SX_REQUIRE(report.waited_ms == 120);
        SX_REQUIRE(fence.slice_requests.size() == 1 && fence.slice_requests[0] == 120);
    }
    SX_REQUIRE(std::strcmp(gpu::FenceWaitOutcomeName(gpu::FenceWaitOutcome::Timeout),
                           "timeout") == 0);
    SX_REQUIRE(gpu::FenceWaitTimedOut(gpu::FenceWaitOutcome::Timeout));

    // Switch on: the budget is spent in 50 ms heartbeats, the remainder last,
    // and the answer is the named HeartbeatTimeout.
    SetEnv(gpu::kResidencyHeartbeatEnvVar, "1");
    SetEnv(gpu::kResidencyHeartbeatMsEnvVar, "50");
    {
        FakeFence fence;
        const gpu::FenceWaitReport report = gpu::WaitResidencyHeartbeat(
            &fence, &WaitSlice, &RemovedReason, 120);
        SX_REQUIRE(report.outcome == gpu::FenceWaitOutcome::HeartbeatTimeout);
        SX_REQUIRE(report.slices == 3);
        SX_REQUIRE(report.waited_ms == 120);
        SX_REQUIRE(fence.slice_requests.size() == 3);
        SX_REQUIRE(fence.slice_requests[0] == 50);
        SX_REQUIRE(fence.slice_requests[1] == 50);
        SX_REQUIRE(fence.slice_requests[2] == 20);
        SX_REQUIRE(fence.reason_polls == 4);
        SX_REQUIRE(std::strcmp(gpu::FenceWaitOutcomeName(report.outcome),
                               "heartbeat_timeout") == 0);
        const std::string line = gpu::FenceWaitSummaryLine(report, 120);
        SX_REQUIRE(line.find("heartbeat_timeout") != std::string::npos);
        SX_REQUIRE(line.find("slices=3") != std::string::npos);
    }

    // A fence that signals on the second heartbeat ends on that slice.
    {
        FakeFence fence;
        fence.signal_on_slice = 2;
        const gpu::FenceWaitReport report = gpu::WaitResidencyHeartbeat(
            &fence, &WaitSlice, &RemovedReason, 500);
        SX_REQUIRE(report.outcome == gpu::FenceWaitOutcome::Signalled);
        SX_REQUIRE(report.slices == 2);
        SX_REQUIRE(report.waited_ms == 100);
    }

    // The ceiling heartbeat still reports the named heartbeat timeout.
    {
        SetEnv(gpu::kResidencyHeartbeatMsEnvVar, "1000");
        FakeFence fence;
        const gpu::FenceWaitReport report = gpu::WaitResidencyHeartbeat(
            &fence, &WaitSlice, &RemovedReason, 120);
        SX_REQUIRE(report.outcome == gpu::FenceWaitOutcome::HeartbeatTimeout);
        SX_REQUIRE(report.slices == 1);
        SX_REQUIRE(report.waited_ms == 120);
    }
    SetEnv(gpu::kResidencyHeartbeatEnvVar, nullptr);
    SetEnv(gpu::kResidencyHeartbeatMsEnvVar, nullptr);
}

void TestDeviceRemovalBetweenHeartbeats() {
    SetEnv(gpu::kResidencyHeartbeatEnvVar, "1");
    SetEnv(gpu::kResidencyHeartbeatMsEnvVar, "50");
    {
        FakeFence fence;
        fence.remove_after_slices = 2;
        fence.removed_reason = static_cast<int32_t>(0x887A0006u);
        const gpu::FenceWaitReport report = gpu::WaitResidencyHeartbeat(
            &fence, &WaitSlice, &RemovedReason, 1000);
        SX_REQUIRE(report.outcome == gpu::FenceWaitOutcome::DeviceRemoved);
        SX_REQUIRE(report.removed_reason == static_cast<int32_t>(0x887A0006u));
        SX_REQUIRE(report.slices == 2);
        SX_REQUIRE(report.waited_ms == 100);
    }
    {
        FakeFence fence;
        fence.removed_reason = static_cast<int32_t>(0x887A0005u);
        const gpu::FenceWaitReport report = gpu::WaitResidencyHeartbeat(
            &fence, &WaitSlice, &RemovedReason, 1000);
        SX_REQUIRE(report.outcome == gpu::FenceWaitOutcome::DeviceRemoved);
        SX_REQUIRE(report.slices == 0);
        SX_REQUIRE(fence.slice_requests.empty());
    }
    SetEnv(gpu::kResidencyHeartbeatEnvVar, nullptr);
    SetEnv(gpu::kResidencyHeartbeatMsEnvVar, nullptr);
}

void TestHeartbeatInvalidValueOutcome() {
    // Switch off: the heartbeat form delegates to the plain sliced wait, and
    // the all-ones completed value still answers InvalidValue at once.
    SetEnv(gpu::kResidencyHeartbeatEnvVar, nullptr);
    gpu::ResetFenceWaitInvalidValueCount();
    {
        FakeFence fence;
        fence.completed = gpu::FenceCompletedState::Invalid;
        const gpu::FenceWaitReport report = gpu::WaitResidencyHeartbeat(
            &fence, &WaitSlice, &RemovedReason, 1000, &CompletedState);
        SX_REQUIRE(report.outcome == gpu::FenceWaitOutcome::InvalidValue);
        SX_REQUIRE(report.slices == 0);
        SX_REQUIRE(report.waited_ms == 0);
        SX_REQUIRE(fence.slice_requests.empty());
        SX_REQUIRE(fence.reason_polls == 0);
    }

    // Switch on: the all-ones value is the named InvalidValue, not a
    // heartbeat timeout, and nothing is waited; a completed value returns
    // Signalled with nothing waited; a pending value still slices by
    // heartbeat.
    SetEnv(gpu::kResidencyHeartbeatEnvVar, "1");
    SetEnv(gpu::kResidencyHeartbeatMsEnvVar, "50");
    {
        FakeFence fence;
        fence.completed = gpu::FenceCompletedState::Invalid;
        const gpu::FenceWaitReport report = gpu::WaitResidencyHeartbeat(
            &fence, &WaitSlice, &RemovedReason, 120, &CompletedState);
        SX_REQUIRE(report.outcome == gpu::FenceWaitOutcome::InvalidValue);
        SX_REQUIRE(report.slices == 0);
        SX_REQUIRE(report.waited_ms == 0);
        SX_REQUIRE(fence.slice_requests.empty());
        SX_REQUIRE(fence.reason_polls == 0);
        SX_REQUIRE(gpu::FenceWaitInvalidValueCount() == 2);
        const std::string line = gpu::FenceWaitInvalidValueReportLine(report, 120);
        SX_REQUIRE(line.find("outcome=invalid_value") != std::string::npos);
        SX_REQUIRE(line.find("invalid_value_count=2") != std::string::npos);
    }
    {
        FakeFence fence;
        fence.completed = gpu::FenceCompletedState::Reached;
        const gpu::FenceWaitReport report = gpu::WaitResidencyHeartbeat(
            &fence, &WaitSlice, &RemovedReason, 120, &CompletedState);
        SX_REQUIRE(report.outcome == gpu::FenceWaitOutcome::Signalled);
        SX_REQUIRE(report.slices == 0);
        SX_REQUIRE(report.waited_ms == 0);
        SX_REQUIRE(fence.slice_requests.empty());
    }
    {
        FakeFence fence;
        fence.signal_on_slice = 2;
        const gpu::FenceWaitReport report = gpu::WaitResidencyHeartbeat(
            &fence, &WaitSlice, &RemovedReason, 500, &CompletedState);
        SX_REQUIRE(report.outcome == gpu::FenceWaitOutcome::Signalled);
        SX_REQUIRE(report.slices == 2);
        SX_REQUIRE(report.waited_ms == 100);
        SX_REQUIRE(fence.slice_requests.size() == 2);
        SX_REQUIRE(fence.slice_requests[0] == 50);
        SX_REQUIRE(fence.slice_requests[1] == 50);
    }
    SetEnv(gpu::kResidencyHeartbeatEnvVar, nullptr);
    SetEnv(gpu::kResidencyHeartbeatMsEnvVar, nullptr);
}

void TestTimeToShedAndIdleCaps() {
    gpu::VramPressureLadder ladder;
    SX_REQUIRE(!ladder.TimeToShed(5000));
    SX_REQUIRE(ladder.Update(800, 1000, 100) == gpu::VramPressureLevel::kElevated);
    SX_REQUIRE(!ladder.TimeToShed(1099));
    SX_REQUIRE(ladder.TimeToShed(1100));
    SX_REQUIRE(ladder.Update(0, 1000, 2000) == gpu::VramPressureLevel::kNone);
    SX_REQUIRE(!ladder.TimeToShed(9000));

    // Per-object idle cap in the stream pager warm pool: a page larger than
    // the cap is not pooled, one at or under the cap still is.
    gpu::StreamPagerConfig config;
    config.warm_pool_max_bytes = 64 * kMiB;
    config.warm_page_max_bytes = 4 * kMiB;
    gpu::TextureStreamPager pager(config);
    SX_REQUIRE(!pager.ReturnToWarmPool(1, 5 * kMiB));
    SX_REQUIRE(pager.GetStats().warm_cap_refusals == 1);
    SX_REQUIRE(pager.WarmCount() == 0);
    SX_REQUIRE(pager.ReturnToWarmPool(2, 4 * kMiB));
    SX_REQUIRE(pager.WarmCount() == 1);
    SX_REQUIRE(pager.WarmBytes() == 4 * kMiB);

    // Per-object idle cap in the PSO residency tracker.
    gpu::PsoResidencyTracker tracker(4096, 2, 2);
    tracker.Track(1, gpu::PsoKind::kGraphics);
    tracker.Track(2, gpu::PsoKind::kGraphics);
    tracker.Track(9, gpu::PsoKind::kCompute);
    SX_REQUIRE(tracker.idle_graphics() == 2);
    SX_REQUIRE(!tracker.IdleOverCap());
    tracker.Track(3, gpu::PsoKind::kGraphics);
    SX_REQUIRE(tracker.idle_graphics() == 3);
    SX_REQUIRE(tracker.IdleOverCap());
    tracker.MarkDrawn(1);
    SX_REQUIRE(tracker.idle_graphics() == 2);
    SX_REQUIRE(!tracker.IdleOverCap());
    // The shed decision runs outside the tracker lock and still takes the
    // undrawn states before the drawn one.
    const std::vector<uint64_t> shed = tracker.GraphicsToShed(2);
    SX_REQUIRE(shed.size() == 2);
    for (const uint64_t key : shed) SX_REQUIRE(key != 1);
    // A zero idle cap keeps the previous uncapped behaviour.
    gpu::PsoResidencyTracker uncapped;
    uncapped.Track(4, gpu::PsoKind::kGraphics);
    SX_REQUIRE(!uncapped.IdleOverCap());
}

struct RetainedMip {
    std::vector<uint8_t> bytes;
};

gpu::MipContentKey MipKey(uint32_t seed) {
    gpu::MipContentKey key;
    key.hash = 0x1000ull + seed;
    key.width = 64;
    key.height = 16;
    key.slice = 0;
    key.format = 28;
    key.row_count = 16;
    key.row_pitch = 256;
    key.row_bytes = 256;
    return key;
}

void TestSheddingOutsideTheLock() {
    SetEnv(pressure::kWiringSwitchEnvVar, "1");
    SetEnv(gpu::kResidencyHeartbeatEnvVar, "1");
    SetEnv(gpu::kResidencyHeartbeatMsEnvVar, "50");
    pressure::TexturePressureWiring wiring;
    SX_REQUIRE(wiring.ObserveSwitch());

    // Two idle arenas are pooled, idle since t=10.
    std::vector<pressure::TexturePressureWiring::ArenaLease> leases;
    SX_REQUIRE(wiring.SampleVramBudget(0, 1 * kGiB, 0) == gpu::VramPressureLevel::kNone);
    wiring.LeaseWaveArenas(2, 4, 0, leases);
    SX_REQUIRE(leases.size() == 2);
    for (const auto& lease : leases) wiring.ReleaseArena(lease.id, 10);
    SX_REQUIRE(wiring.ArenaPoolBytes() == 32 * kMiB);

    // A release callback that calls back into the wiring would deadlock if the
    // compaction still ran under the residency lock.
    gpu::MipDedupStore store;
    gpu::MipDedupStore::Options options;
    options.cap_bytes = 2 * kMiB;
    std::atomic<uint32_t> callback_entry{0};
    std::atomic<uint32_t> reentered{0};
    store.Configure(options, nullptr, [&wiring, &callback_entry, &reentered](
                                         const gpu::MipDedupEntry&) {
        callback_entry.fetch_add(1);
        const pressure::WiringCounts counts = wiring.GetCounts();
        if (counts.budget_samples != 0) reentered.fetch_add(1);
    });
    wiring.BindMipDedupStore(&store);
    std::vector<RetainedMip> retained(6);
    for (uint32_t i = 0; i < 6; ++i) {
        retained[i].bytes.assign(16 * 256, static_cast<uint8_t>(i));
        SX_REQUIRE(store.Insert(MipKey(i), &retained[i], 256 * 1024));
    }

    // High pressure at t=0: compaction runs (outside the lock) while the
    // heartbeat time-to-shed is not due yet, so the idle arenas stay pooled.
    SX_REQUIRE(wiring.SampleVramBudget(900 * kMiB, 1 * kGiB, 0) ==
               gpu::VramPressureLevel::kHigh);
    SX_REQUIRE(callback_entry.load() >= 1);
    SX_REQUIRE(reentered.load() >= 1);
    SX_REQUIRE(wiring.LastCompaction().ran);
    SX_REQUIRE(wiring.ArenaPoolBytes() == 32 * kMiB);

    // Before one second of pressure: still not time to shed.
    SX_REQUIRE(wiring.SampleVramBudget(900 * kMiB, 1 * kGiB, 500) ==
               gpu::VramPressureLevel::kHigh);
    SX_REQUIRE(wiring.ArenaPoolBytes() == 32 * kMiB);
    const pressure::WiringCounts before = wiring.GetCounts();
    SX_REQUIRE(before.heartbeat_sheds_skipped != 0 || before.heartbeat_sheds != 0);

    // At one second the heartbeat time-to-shed is due: the decision is made
    // outside the lock and the idle arenas are released.
    const pressure::TexturePressureWiring::ResidencyShedDecision decision =
        wiring.PollResidencyShed(1000);
    SX_REQUIRE(decision.due);
    SX_REQUIRE(decision.shed);
    SX_REQUIRE(decision.idle_arenas == 2);
    SX_REQUIRE(decision.released_arena_bytes == 32 * kMiB);
    SX_REQUIRE(wiring.ArenaPoolBytes() == 0);
    std::vector<uint64_t> dropped;
    wiring.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 2);
    const pressure::WiringCounts after = wiring.GetCounts();
    SX_REQUIRE(after.heartbeat_sheds == before.heartbeat_sheds + 1);
    SX_REQUIRE(after.compaction_slices >= 1);

    // Idle stream page cap refusal is counted through the wiring too.
    gpu::StreamPagerConfig pager_config;
    pager_config.warm_page_max_bytes = 1 * kMiB;
    pressure::TexturePressureWiring capped(gpu::DetileArenaConfig{}, gpu::VramPressureConfig{},
                                           pager_config);
    SX_REQUIRE(capped.ObserveSwitch());
    SX_REQUIRE(capped.RequestStreamPage(7, 2 * kMiB, 0) ==
               gpu::StreamPageOutcome::kServedFresh);
    capped.ReleaseStreamPage(7, 2 * kMiB);
    SX_REQUIRE(capped.GetCounts().stream_idle_cap_refusals == 1);

    wiring.BindMipDedupStore(nullptr);
    store.Clear();
    SetEnv(pressure::kWiringSwitchEnvVar, nullptr);
    SetEnv(gpu::kResidencyHeartbeatEnvVar, nullptr);
    SetEnv(gpu::kResidencyHeartbeatMsEnvVar, nullptr);
}

}  // namespace

int main() {
    TestSwitchAndParsing();
    TestHeartbeatSlicingAndNamedTimeout();
    TestDeviceRemovalBetweenHeartbeats();
    TestHeartbeatInvalidValueOutcome();
    TestTimeToShedAndIdleCaps();
    TestSheddingOutsideTheLock();
    return 0;
}
