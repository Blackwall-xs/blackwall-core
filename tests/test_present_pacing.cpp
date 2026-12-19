// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F21: the frame schedule behind PresentX, driven with no device, no window and
// no sleep. Every clock, timer wait and vblank wait is injected, so what is
// checked here is the schedule itself: the slot each frame is held to, the missed
// and late frames it counts, the latency it measures, the fallback to the timer
// when the output stops answering, and the absence of a catch-up burst.

#include "blackwall/gpu/present_pacing.h"
#include "sx_check.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using blackwall::gpu::AveragePresentLatencyUs;
using blackwall::gpu::FrameWaitResult;
using blackwall::gpu::PacingConfig;
using blackwall::gpu::PacingMode;
using blackwall::gpu::PacingPath;
using blackwall::gpu::PacingTelemetry;
using blackwall::gpu::PresentPacer;

constexpr int64_t kInterval = 16667;

// Issue #851: the pacer's frame-event timer and bounded vblank waiter read the
// injected clock from their own threads, so the hand-moved clock is atomic and
// every read is one load. The arithmetic and comparison spellings the tests
// already use go through the conversions below.
struct SharedClock {
    std::atomic<int64_t> value{0};
    SharedClock() = default;
    operator int64_t() const { return value.load(std::memory_order_acquire); }
    SharedClock& operator=(int64_t v) {
        value.store(v, std::memory_order_release);
        return *this;
    }
    SharedClock& operator+=(int64_t v) {
        value.fetch_add(v, std::memory_order_acq_rel);
        return *this;
    }
    int64_t load() const { return value.load(std::memory_order_acquire); }
};

// A clock the test moves by hand, and the waits that move it: a timer wait
// jumps to its sleep deadline (the slot less the spin margin), the spin wait
// jumps to the slot itself, and a vblank wait jumps to the next slot one
// refresh away.
struct FakeHost {
    SharedClock now_us;
    std::vector<int64_t> timer_deadlines;
    std::vector<int64_t> spin_deadlines;
    int vblank_calls = 0;
    bool vblank_answers = true;
    int64_t vblank_advance_us = kInterval;
    int64_t spin_overshoot_us = 0;

    PresentPacer MakePacer(const PacingConfig& config) {
        PresentPacer pacer;
        pacer.SetClock([this] { return now_us.load(); });
        pacer.SetTimerWait([this](int64_t deadline_us) {
            timer_deadlines.push_back(deadline_us);
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetSpinWait([this](int64_t deadline_us) {
            spin_deadlines.push_back(deadline_us);
            const int64_t landed = deadline_us + spin_overshoot_us;
            if (landed > now_us) now_us = landed;
        });
        pacer.SetVblankWait([this] {
            ++vblank_calls;
            if (!vblank_answers) return false;
            now_us += vblank_advance_us;
            return true;
        });
        pacer.Configure(config);
        return pacer;
    }
};

// ---------------------------------------------------------------------------
// A title that never asks for an interval is not paced at all.
// ---------------------------------------------------------------------------
void TestUnpaced() {
    FakeHost host;
    PresentPacer pacer = host.MakePacer(PacingConfig{});

    for (int i = 0; i < 5; ++i) {
        SX_REQUIRE(pacer.BeginFrame() == PacingPath::Unpaced);
        host.now_us += 700;
        pacer.EndFrame(true);
    }

    const PacingTelemetry telemetry = pacer.Snapshot();
    SX_REQUIRE(telemetry.frames_presented == 5);
    SX_REQUIRE(telemetry.software_waits == 0);
    SX_REQUIRE(telemetry.vblank_waits == 0);
    SX_REQUIRE(telemetry.missed_frames == 0);
    SX_REQUIRE(telemetry.late_frames == 0);
    SX_REQUIRE(telemetry.pacing_budget_us == 0);
    SX_REQUIRE(telemetry.last_path == PacingPath::Unpaced);
    SX_REQUIRE(host.timer_deadlines.empty());
    SX_REQUIRE(AveragePresentLatencyUs(telemetry) == 700u);
    std::printf("[test_present_pacing] unpaced frames take no slot\n");
}

// ---------------------------------------------------------------------------
// An interval holds each frame to one slot after the frame before it.
// ---------------------------------------------------------------------------
void TestSlotPerInterval() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    config.refresh_hz = 60;
    config.max_latency_intervals = 2;
    PresentPacer pacer = host.MakePacer(config);

    // The first frame is the origin: it takes the schedule's first slot without
    // waiting for one, which is what keeps the first frame of a run from being a
    // miss.
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    SX_REQUIRE(host.now_us == 0);
    pacer.EndFrame(true);

    for (int i = 0; i < 12; ++i) {
        SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
        pacer.EndFrame(true);
    }

    const PacingTelemetry telemetry = pacer.Snapshot();
    SX_REQUIRE(telemetry.frames_presented == 13);
    SX_REQUIRE(telemetry.software_waits == 12);
    SX_REQUIRE(telemetry.missed_frames == 0);
    SX_REQUIRE(telemetry.late_frames == 0);
    SX_REQUIRE(telemetry.pacing_budget_us == static_cast<uint32_t>(kInterval));
    SX_REQUIRE(telemetry.refresh_hz == 60);
    // The clock is where the last slot put it, which is the schedule's arithmetic
    // and not a wall clock: 12 intervals after the origin.
    SX_REQUIRE(host.now_us == 12 * kInterval);
    SX_REQUIRE(host.timer_deadlines.size() == 12);
    std::printf("[test_present_pacing] 13 frames held to 12 intervals\n");
}

// ---------------------------------------------------------------------------
// A frame that arrives in the second half of its own interval is late, one that
// arrives after the slot it should have had has missed slots. A late frame past
// the stall threshold rebases the schedule at the current tick, so the next
// frame waits a whole interval instead of catching up; the frames after a stall
// are never back-to-back.
// ---------------------------------------------------------------------------
void TestLateMissedAndNoCatchUp() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    config.mode = PacingMode::Even;
    PresentPacer pacer = host.MakePacer(config);

    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.OriginUs() == 0);

    // Late: past the slot it was held to but inside its own interval. Past the
    // 2 ms stall threshold, so the schedule rebases at this tick.
    host.now_us += kInterval + kInterval / 2 + 100;
    const int64_t first_stall = host.now_us;
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.Snapshot().late_frames == 1);
    SX_REQUIRE(pacer.Snapshot().missed_frames == 0);
    SX_REQUIRE(pacer.Snapshot().rebase_count == 1);
    SX_REQUIRE(pacer.LastSlotUs() == first_stall);
    SX_REQUIRE(pacer.OriginUs() == first_stall);

    // Missed: two whole slots went by with no frame in them.
    host.now_us += 3 * kInterval;
    const int64_t second_stall = host.now_us;
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.Snapshot().missed_frames == 2);
    SX_REQUIRE(pacer.Snapshot().rebase_count == 2);
    SX_REQUIRE(pacer.LastSlotUs() == second_stall);
    SX_REQUIRE(pacer.OriginUs() == second_stall);

    // The frames after the stall land one whole interval later, never as a
    // catch-up burst.
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    SX_REQUIRE(host.spin_deadlines.back() == second_stall + kInterval);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    SX_REQUIRE(host.spin_deadlines.back() == second_stall + 2 * kInterval);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.Snapshot().missed_frames == 2);
    std::printf("[test_present_pacing] a real stall rebases without a catch-up burst\n");
}

// ---------------------------------------------------------------------------
// With a present target that answers WaitForVBlank, the display's own cadence is
// what holds the frame and the runner's timer is not used at all.
// ---------------------------------------------------------------------------
void TestHardwareVblank() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    config.refresh_hz = 60;
    config.hardware_vblank = true;
    PresentPacer pacer = host.MakePacer(config);

    for (int i = 0; i < 6; ++i) {
        SX_REQUIRE(pacer.BeginFrame() == PacingPath::HardwareVblank);
        pacer.EndFrame(true);
    }

    const PacingTelemetry telemetry = pacer.Snapshot();
    SX_REQUIRE(telemetry.vblank_waits == 6);
    SX_REQUIRE(telemetry.software_waits == 0);
    SX_REQUIRE(telemetry.vblank_failures == 0);
    SX_REQUIRE(telemetry.hardware_vblank);
    SX_REQUIRE(telemetry.last_path == PacingPath::HardwareVblank);
    SX_REQUIRE(telemetry.missed_frames == 0);
    SX_REQUIRE(telemetry.late_frames == 0);
    SX_REQUIRE(host.vblank_calls == 6);
    SX_REQUIRE(host.timer_deadlines.empty());
    // Six vblanks, six intervals: the display is the schedule.
    SX_REQUIRE(host.now_us == 6 * kInterval);
    std::printf("[test_present_pacing] the output's vblank holds the frame\n");
}

// ---------------------------------------------------------------------------
// An output that stops answering is not asked again: the frame falls back to the
// runner's timer, which is what keeps a lost window from turning every later
// present into a failed call.
// ---------------------------------------------------------------------------
void TestVblankFailureFallsBackToTimer() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    config.hardware_vblank = true;
    PresentPacer pacer = host.MakePacer(config);

    SX_REQUIRE(pacer.BeginFrame() == PacingPath::HardwareVblank);
    pacer.EndFrame(true);

    host.vblank_answers = false;
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(host.vblank_calls == 2);

    // From here the timer is the clock: the vblank is not asked a third time.
    for (int i = 0; i < 3; ++i) {
        SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
        pacer.EndFrame(true);
    }
    SX_REQUIRE(host.vblank_calls == 2);

    const PacingTelemetry telemetry = pacer.Snapshot();
    SX_REQUIRE(telemetry.vblank_waits == 2);
    SX_REQUIRE(telemetry.vblank_failures == 1);
    SX_REQUIRE(!telemetry.hardware_vblank);
    SX_REQUIRE(telemetry.software_waits >= 3);
    SX_REQUIRE(telemetry.missed_frames == 0);
    std::printf("[test_present_pacing] a lost output falls back to the timer once\n");
}

// ---------------------------------------------------------------------------
// The latency a run reports is measured from the frame's slot to the end of the
// present, and a present the host refused is counted separately.
// ---------------------------------------------------------------------------
void TestPresentLatency() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    PresentPacer pacer = host.MakePacer(config);

    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    host.now_us += 300;
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.Snapshot().present_latency_us_last == 300u);

    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    host.now_us += 900;
    pacer.EndFrame(false);  // the output refused this one

    const PacingTelemetry telemetry = pacer.Snapshot();
    SX_REQUIRE(telemetry.frames_presented == 1);
    SX_REQUIRE(telemetry.frames_refused == 1);
    SX_REQUIRE(telemetry.present_latency_us_last == 900u);
    SX_REQUIRE(telemetry.present_latency_us_max == 900u);
    SX_REQUIRE(telemetry.present_latency_us_total == 1200u);
    SX_REQUIRE(AveragePresentLatencyUs(telemetry) == 600u);

    // Nothing presented answers an average of zero rather than dividing by it.
    PacingTelemetry empty{};
    SX_REQUIRE(AveragePresentLatencyUs(empty) == 0u);
    std::printf("[test_present_pacing] present latency and refused presents are counted\n");
}

// ---------------------------------------------------------------------------
// Reconfiguring starts a new schedule and a new set of counters, because the
// numbers belong to the interval they were taken under.
// ---------------------------------------------------------------------------
void TestReconfigureAndReset() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    PresentPacer pacer = host.MakePacer(config);

    for (int i = 0; i < 4; ++i) {
        SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
        pacer.EndFrame(true);
    }
    SX_REQUIRE(pacer.Snapshot().frames_presented == 4);

    // The title asks for a different interval: the counters start again from that
    // schedule.
    config.interval_us = 33333;
    pacer.Configure(config);
    SX_REQUIRE(pacer.Snapshot().frames_presented == 0);
    SX_REQUIRE(pacer.Snapshot().pacing_budget_us == 33333u);

    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    // The first frame of a schedule is its origin, so the second one waits a whole
    // interval of the new length.
    const int64_t before = host.now_us;
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    SX_REQUIRE(host.now_us - before == 33333);

    pacer.Reset();
    SX_REQUIRE(pacer.Snapshot().frames_presented == 0);
    SX_REQUIRE(pacer.Snapshot().pacing_budget_us == 33333u);
    std::printf("[test_present_pacing] reconfiguring is a new interval and new counters\n");
}

// ---------------------------------------------------------------------------
// A title that asked for no interval but has an output still gets the display's
// cadence: the refresh rate is what a frame is held to when nothing else says.
// ---------------------------------------------------------------------------
void TestRefreshRateIsTheStatedBudget() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = 8333;  // 120 Hz
    config.refresh_hz = 120;
    config.hardware_vblank = true;
    PresentPacer pacer = host.MakePacer(config);

    SX_REQUIRE(pacer.BeginFrame() == PacingPath::HardwareVblank);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.Snapshot().refresh_hz == 120);
    SX_REQUIRE(pacer.Snapshot().pacing_budget_us == 8333u);
    std::printf("[test_present_pacing] the output's rate is reported beside the budget\n");
}

// ---------------------------------------------------------------------------
// The even frame-start schedule across simulated minutes: at 30, 60 and 120 Hz,
// with a workload that overruns its frame every so often, a real stall rebases
// the grid at the current tick and the frames after it wait whole intervals.
// Consecutive slots are never closer than one interval, so there is no catch-up
// burst and no accumulated drift.
// ---------------------------------------------------------------------------
void TestZeroDriftAcrossMinutes() {
    struct Rate {
        const char* name;
        int64_t interval_us;
    };
    const Rate rates[] = {{"30 Hz", 33333}, {"60 Hz", 16667}, {"120 Hz", 8333}};
    for (const Rate& rate : rates) {
        FakeHost host;
        PacingConfig config{};
        config.interval_us = static_cast<uint32_t>(rate.interval_us);
        config.refresh_hz = static_cast<uint32_t>(1000000 / rate.interval_us);
        PresentPacer pacer = host.MakePacer(config);

        // Three simulated minutes of presents. Most frames do work that fits
        // inside the interval; every so often one overruns past half its
        // interval (a late frame) or past the next slot (a missed one).
        const int64_t minutes = 3;
        const uint64_t frames =
            static_cast<uint64_t>((minutes * 60 * 1000000) / rate.interval_us);
        for (uint64_t i = 0; i < frames; ++i) {
            SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
            pacer.EndFrame(true);

            int64_t work = rate.interval_us * 9 / 10;
            if (i % 97 == 40) {
                work = rate.interval_us + rate.interval_us / 2 + 100;
            } else if (i % 251 == 100) {
                work = rate.interval_us * 2 + rate.interval_us / 3;
            }
            host.now_us += work;
        }

        const PacingTelemetry telemetry = pacer.Snapshot();
        SX_REQUIRE(telemetry.frames_presented == frames);
        // The overruns were absorbed and counted, not smoothed away.
        SX_REQUIRE(telemetry.late_frames > 0);
        SX_REQUIRE(telemetry.missed_frames > 0);
        // And the waits happened: the schedule held frames to slots throughout.
        SX_REQUIRE(host.spin_deadlines.size() > frames / 2);
        // The slots only ever moved forward, never backward and never two to
        // the same tick, and never closer than one interval: no catch-up burst.
        for (size_t d = 1; d < host.spin_deadlines.size(); ++d) {
            SX_REQUIRE(host.spin_deadlines[d] > host.spin_deadlines[d - 1]);
            SX_REQUIRE(host.spin_deadlines[d] - host.spin_deadlines[d - 1] >= rate.interval_us);
        }
        // After the three minutes the next frame is still held a whole interval
        // after the rebased schedule instead of being released immediately.
        const int64_t before_wait = host.now_us;
        SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
        SX_REQUIRE(host.spin_deadlines.back() > before_wait);
        SX_REQUIRE(host.spin_deadlines.back() <= before_wait + rate.interval_us);
        pacer.EndFrame(true);
        std::printf("[test_present_pacing] %s: %llu frames over three simulated minutes,\n"
                    "                      even frame starts, no catch-up\n",
                    rate.name, static_cast<unsigned long long>(frames));
    }
}

// ---------------------------------------------------------------------------
// The hybrid wait: the stretch a wait can hold goes to the timer, and the last
// spin margin is spun on the clock itself. A frame that arrives with less than
// the margin left spins only, and a zero margin hands the whole deadline to the
// timer.
// ---------------------------------------------------------------------------
void TestHybridWaitSplitsSleepAndSpin() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    config.spin_margin_us = 1500;
    PresentPacer pacer = host.MakePacer(config);

    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(host.timer_deadlines.size() == 1);
    SX_REQUIRE(host.timer_deadlines[0] == kInterval - 1500);
    SX_REQUIRE(host.spin_deadlines.size() == 1);
    SX_REQUIRE(host.spin_deadlines[0] == kInterval);

    // Less than the margin left before the next slot: the timer is not asked
    // for a wait it cannot hold, and the spin covers the whole stretch.
    host.now_us = 2 * kInterval - 200;
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(host.timer_deadlines.size() == 1);
    SX_REQUIRE(host.spin_deadlines.size() == 2);
    SX_REQUIRE(host.spin_deadlines[1] == 2 * kInterval);

    // A zero margin hands the whole deadline to the timer. Reconfiguring is a
    // new schedule, so the frame after the reconfiguration is its origin and
    // the one after that waits one whole interval from it.
    config.spin_margin_us = 0;
    pacer.Configure(config);
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    const int64_t origin = pacer.OriginUs();
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(host.timer_deadlines.back() == origin + kInterval);
    SX_REQUIRE(host.spin_deadlines.back() == origin + kInterval);
    std::printf("[test_present_pacing] the hybrid wait splits sleep and spin\n");
}

// ---------------------------------------------------------------------------
// Wake-up error under the stall threshold does not accumulate: every spin
// deadline stays exactly one interval after the last target even when each
// wake lands 250 us late. No rebase happens for that small overshoot.
// ---------------------------------------------------------------------------
void TestAccumulatedWakeErrorDoesNotDrift() {
    FakeHost host;
    host.spin_overshoot_us = 250;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    config.mode = PacingMode::Even;
    PresentPacer pacer = host.MakePacer(config);

    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    constexpr int kFrames = 200;
    for (int k = 1; k <= kFrames; ++k) {
        SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
        SX_REQUIRE(host.spin_deadlines.size() == static_cast<size_t>(k));
        SX_REQUIRE(host.spin_deadlines.back() == static_cast<int64_t>(k) * kInterval);
        pacer.EndFrame(true);
    }
    const PacingTelemetry telemetry = pacer.Snapshot();
    SX_REQUIRE(telemetry.rebase_count == 0);
    SX_REQUIRE(telemetry.late_frames == 0);
    SX_REQUIRE(telemetry.missed_frames == 0);
    // The actual start sits a constant 250 us past the grid, not a growing one.
    SX_REQUIRE(host.now_us == static_cast<int64_t>(kFrames) * kInterval + 250);
    std::printf("[test_present_pacing] wake error stays bounded instead of accumulating\n");
}

// ---------------------------------------------------------------------------
// A frame whose Present or wait timed out is left out of the pacing window, so
// the next frames keep the target they had instead of being released early.
// ---------------------------------------------------------------------------
void TestTimeoutExclusion() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = 10000;
    config.mode = PacingMode::Smooth;
    config.smooth_floor_pct = 100;
    config.window_frames = 2;
    config.min_fps = 0;
    config.stall_rebase_us = 1000000;
    PresentPacer pacer = host.MakePacer(config);

    auto frame = [&](int64_t work_us, bool timed_out = false) {
        SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
        pacer.EndFrame(true, timed_out);
        host.now_us += work_us;
        return pacer.LastIntervalUs();
    };

    frame(20000);
    SX_REQUIRE(frame(20000) == 20000);
    SX_REQUIRE(frame(20000) == 20000);
    // This frame times out; its 500 ms duration must not enter the window.
    SX_REQUIRE(frame(500000, true) == 20000);
    SX_REQUIRE(pacer.Snapshot().timed_out_frames == 1);
    const int64_t recovered = frame(0);
    SX_REQUIRE(recovered == 20000);
    SX_REQUIRE(pacer.Snapshot().timed_out_frames == 1);
    std::printf("[test_present_pacing] a timed-out frame is excluded from the pacing window\n");
}

// ---------------------------------------------------------------------------
// Percentile limiter: the rolling window holds recent frames, the target rises
// by half the gap and falls only by 1.5 percent per frame when the candidate is
// at least 5 percent faster (hysteresis). A fixed-fps interval overrides the
// asked interval when configured.
// ---------------------------------------------------------------------------
void TestPercentileHysteresis() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = 10000;
    config.mode = PacingMode::Percentile;
    config.window_frames = 5;
    config.percentile = 50;
    config.percentile_headroom_pct = 100;
    config.hysteresis_pct = 5;
    config.min_fps = 0;
    config.max_fps = 0;
    config.stall_rebase_us = 1000000;
    PresentPacer pacer = host.MakePacer(config);

    auto frame = [&](int64_t work_us) {
        SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
        const int64_t interval = pacer.LastIntervalUs();
        pacer.EndFrame(true);
        host.now_us += work_us;
        return interval;
    };

    // Fill the five-frame window with 10 ms frames: the target stays at 10 ms.
    for (int i = 0; i < 6; ++i) {
        SX_REQUIRE(frame(10000) == 10000);
    }
    // Drive the median to 20 ms: the target rises by half the gap each frame.
    frame(20000);
    frame(20000);
    frame(20000);
    frame(20000);
    frame(20000);
    const int64_t rise1 = frame(20000);
    const int64_t rise2 = frame(20000);
    const int64_t rise3 = frame(20000);
    SX_REQUIRE(rise1 > 10000 && rise1 < 20000);
    SX_REQUIRE(rise2 > rise1 && rise2 < 20000);
    SX_REQUIRE(rise3 > rise2 && rise3 < 20000);
    const int64_t expected_rise2 = rise1 + (20000 - rise1 + 1) / 2;
    const int64_t expected_rise3 = rise2 + (20000 - rise2 + 1) / 2;
    SX_REQUIRE(rise2 == expected_rise2 || rise2 == expected_rise2 - 1);
    SX_REQUIRE(rise3 == expected_rise3 || rise3 == expected_rise3 - 1);

    // Hysteresis and slow fall on a one-frame window so each sample is direct.
    FakeHost hyst_host;
    PacingConfig hyst{};
    hyst.interval_us = 10000;
    hyst.mode = PacingMode::Percentile;
    hyst.window_frames = 1;
    hyst.percentile = 50;
    hyst.percentile_headroom_pct = 100;
    hyst.hysteresis_pct = 5;
    hyst.min_fps = 0;
    hyst.max_fps = 0;
    hyst.stall_rebase_us = 1000000;
    PresentPacer hyst_pacer = hyst_host.MakePacer(hyst);
    auto hyst_frame = [&](int64_t work_us) {
        SX_REQUIRE(hyst_pacer.BeginFrame() == PacingPath::SoftwareTimer);
        const int64_t interval = hyst_pacer.LastIntervalUs();
        hyst_pacer.EndFrame(true);
        hyst_host.now_us += work_us;
        return interval;
    };
    hyst_frame(20000);
    SX_REQUIRE(hyst_frame(19000) == 20000);  // window sees 20000
    // 19000 is exactly 5 percent below 20000, so hysteresis holds the target.
    SX_REQUIRE(hyst_frame(18000) == 20000);
    // 18000 is more than 5 percent faster: the target falls by 1.5 percent of the gap.
    SX_REQUIRE(hyst_frame(21000) == 19970);
    // A slower candidate rises by half the gap.
    SX_REQUIRE(hyst_frame(10000) == 20485);

    // Fixed-fps interval mode overrides an absent title interval.
    FakeHost fixed_host;
    PacingConfig fixed{};
    fixed.interval_us = 0;
    fixed.fixed_interval_us = 40000;
    fixed.mode = PacingMode::Even;
    PresentPacer fixed_pacer = fixed_host.MakePacer(fixed);
    SX_REQUIRE(fixed_pacer.BeginFrame() == PacingPath::SoftwareTimer);
    SX_REQUIRE(fixed_pacer.LastIntervalUs() == 40000);
    fixed_pacer.EndFrame(true);
    SX_REQUIRE(fixed_pacer.BeginFrame() == PacingPath::SoftwareTimer);
    SX_REQUIRE(fixed_host.spin_deadlines.back() == 40000);
    SX_REQUIRE(fixed_pacer.Snapshot().pacing_budget_us == 40000u);
    fixed_pacer.EndFrame(true);
    std::printf("[test_present_pacing] percentile hysteresis and the fixed interval hold\n");
}

// ---------------------------------------------------------------------------
// Issue #762: the interval period and flags round-trip into the pacer config,
// and the scheduled frame event carries its handle, kind, offset and flags.
// ---------------------------------------------------------------------------
void TestFrameEventConfigRoundTrip() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    config.max_latency_intervals = 3;
    config.interval_flags = 0x5u;
    config.refresh_hz = 60;
    config.mode = PacingMode::Even;
    PresentPacer pacer = host.MakePacer(config);
    SX_REQUIRE(pacer.Config().interval_us == static_cast<uint32_t>(kInterval));
    SX_REQUIRE(pacer.Config().max_latency_intervals == 3u);
    SX_REQUIRE(pacer.Config().interval_flags == 0x5u);

    pacer.ScheduleFrameEvent(1u, 2500u, 0x1234u, 0x7u);
    const auto& event = pacer.FrameEvent();
    SX_REQUIRE(event.armed);
    SX_REQUIRE(event.event_kind == 1u);
    SX_REQUIRE(event.offset_us == 2500u);
    SX_REQUIRE(event.event_handle == 0x1234u);
    SX_REQUIRE(event.flags == 0x7u);
    std::printf("[test_present_pacing] frame interval period, flags and event schedule round-trip\n");
}

// ---------------------------------------------------------------------------
// Issue #762: a synthetic loop of frame-event waits and presents paces at the
// configured interval without waiting past the slot.
// ---------------------------------------------------------------------------
void TestFrameEventWaitPresentLoop() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    config.mode = PacingMode::Even;
    PresentPacer pacer = host.MakePacer(config);

    constexpr int kFrames = 12;
    for (int i = 0; i < kFrames; ++i) {
        PacingPath path = PacingPath::Unpaced;
        SX_REQUIRE(pacer.BeginFrameWithTimeout(0xFFFFFFFFu, &path) == FrameWaitResult::SlotOpened);
        SX_REQUIRE(path == PacingPath::SoftwareTimer);
        pacer.EndFrame(true);
    }
    const PacingTelemetry telemetry = pacer.Snapshot();
    SX_REQUIRE(telemetry.frames_presented == static_cast<uint64_t>(kFrames));
    SX_REQUIRE(telemetry.software_waits == static_cast<uint64_t>(kFrames - 1));
    SX_REQUIRE(telemetry.missed_frames == 0u);
    SX_REQUIRE(telemetry.late_frames == 0u);
    SX_REQUIRE(host.now_us == static_cast<int64_t>(kFrames - 1) * kInterval);
    SX_REQUIRE(host.spin_deadlines.size() == static_cast<size_t>(kFrames - 1));
    for (size_t i = 0; i < host.spin_deadlines.size(); ++i) {
        SX_REQUIRE(host.spin_deadlines[i] == static_cast<int64_t>(i + 1) * kInterval);
        SX_REQUIRE(host.spin_deadlines[i] <= host.now_us);
    }
    std::printf("[test_present_pacing] wait+present loop paces one slot per interval\n");
}

// Issue #851: a signal hook that runs on the pacer's timer thread, so the
// records it takes are guarded and the test waits for them with a bound.
struct SignalLog {
    std::mutex mutex;
    std::condition_variable cv;
    int signals = 0;
    uintptr_t handle = 0;
    int64_t at_us = -1;
    std::thread::id thread;

    void Install(PresentPacer& pacer, const SharedClock& clock) {
        pacer.SetFrameEventSignal([this, &clock](uintptr_t signaled_handle) {
            std::lock_guard<std::mutex> lock(mutex);
            ++signals;
            handle = signaled_handle;
            at_us = clock.load();
            thread = std::this_thread::get_id();
            cv.notify_all();
        });
    }

    bool WaitFor(int expected) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(5),
                           [this, expected] { return signals >= expected; });
    }

    int Count() {
        std::lock_guard<std::mutex> lock(mutex);
        return signals;
    }
};

// ---------------------------------------------------------------------------
// Issue #762: a scheduled event fires the configured offset after the origin,
// delivered by the pacer's timer (issue #851), and a wait whose timeout is
// shorter than the slot returns TimedOut without advancing the schedule, the
// telemetry or the event signal.
// ---------------------------------------------------------------------------
void TestFrameEventOffsetAndTimeout() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    config.mode = PacingMode::Even;
    PresentPacer pacer = host.MakePacer(config);

    SignalLog log;
    log.Install(pacer, host.now_us);
    constexpr uint64_t kOffsetUs = 3000;
    pacer.ScheduleFrameEvent(0u, kOffsetUs, 0xE1u, 0u);

    PacingPath path = PacingPath::Unpaced;
    SX_REQUIRE(pacer.BeginFrameWithTimeout(0xFFFFFFFFu, &path) == FrameWaitResult::SlotOpened);
    // Issue #851: the frame-event wait no longer sleeps to the offset inside
    // itself; the timer thread signals the event once the clock reaches it.
    SX_REQUIRE(host.now_us == 0);
    SX_REQUIRE(log.Count() == 0);
    host.now_us = static_cast<int64_t>(kOffsetUs);
    SX_REQUIRE(log.WaitFor(1));
    {
        std::lock_guard<std::mutex> lock(log.mutex);
        SX_REQUIRE(log.signals == 1);
        SX_REQUIRE(log.handle == 0xE1u);
        SX_REQUIRE(log.at_us == static_cast<int64_t>(kOffsetUs));
    }
    SX_REQUIRE(pacer.OriginUs() == 0);
    pacer.EndFrame(true);

    const PacingTelemetry before_timeout = pacer.Snapshot();
    const int64_t before_deadline = host.now_us;
    SX_REQUIRE(pacer.BeginFrameWithTimeout(5u, &path) == FrameWaitResult::TimedOut);
    SX_REQUIRE(host.now_us == before_deadline + 5000);
    SX_REQUIRE(log.Count() == 1);
    const PacingTelemetry after_timeout = pacer.Snapshot();
    SX_REQUIRE(after_timeout.frames_presented == before_timeout.frames_presented);
    SX_REQUIRE(after_timeout.software_waits == before_timeout.software_waits);
    SX_REQUIRE(after_timeout.missed_frames == before_timeout.missed_frames);
    SX_REQUIRE(after_timeout.late_frames == before_timeout.late_frames);
    SX_REQUIRE(after_timeout.timed_out_frames == before_timeout.timed_out_frames);

    // A zero timeout before the slot is also a timeout and does not wait or
    // move the clock.
    const int64_t zero_start = host.now_us;
    SX_REQUIRE(pacer.BeginFrameWithTimeout(0u, &path) == FrameWaitResult::TimedOut);
    SX_REQUIRE(host.now_us == zero_start);
    SX_REQUIRE(log.Count() == 1);

    // The next infinite wait still takes the original slot one interval after
    // the origin, and the pacer's timer delivers the scheduled event at the
    // offset after that slot.
    SX_REQUIRE(pacer.BeginFrameWithTimeout(0xFFFFFFFFu, &path) == FrameWaitResult::SlotOpened);
    SX_REQUIRE(pacer.LastSlotUs() == kInterval);
    SX_REQUIRE(log.Count() == 1);
    host.now_us = kInterval + static_cast<int64_t>(kOffsetUs);
    SX_REQUIRE(log.WaitFor(2));
    {
        std::lock_guard<std::mutex> lock(log.mutex);
        SX_REQUIRE(log.signals == 2);
        SX_REQUIRE(log.at_us == kInterval + static_cast<int64_t>(kOffsetUs));
    }
    pacer.EndFrame(true);
    const PacingTelemetry final_stats = pacer.Snapshot();
    SX_REQUIRE(final_stats.frames_presented == 2u);
    SX_REQUIRE(final_stats.software_waits == 1u);
    SX_REQUIRE(final_stats.missed_frames == 0u);
    SX_REQUIRE(final_stats.late_frames == 0u);
    std::printf("[test_present_pacing] scheduled event fires at its offset and a short wait times out\n");
}

// ---------------------------------------------------------------------------
// Issue #851: one pacer-owned timer delivers the scheduled event at origin plus
// offset. The frame-event wait call returns at the origin without sleeping to
// the offset and without signalling the event inside itself, and the event is
// signalled on the timer thread, so a worker waiting on it is released while
// the title thread is elsewhere. A second origin reuses the same one timer.
// ---------------------------------------------------------------------------
void TestFrameEventTimerDeliversOffTheWaitCall() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    config.mode = PacingMode::Even;
    PresentPacer pacer = host.MakePacer(config);

    SignalLog log;
    log.Install(pacer, host.now_us);
    constexpr uint64_t kOffsetUs = 4000;
    pacer.ScheduleFrameEvent(0u, kOffsetUs, 0xE1u, 0u);
    const std::thread::id caller_thread = std::this_thread::get_id();

    PacingPath path = PacingPath::Unpaced;
    SX_REQUIRE(pacer.BeginFrameWithTimeout(0xFFFFFFFFu, &path) == FrameWaitResult::SlotOpened);
    SX_REQUIRE(path == PacingPath::SoftwareTimer);
    // No clock moved and no event fired inside the frame-event wait call.
    SX_REQUIRE(host.now_us == 0);
    SX_REQUIRE(log.Count() == 0);
    pacer.EndFrame(true);

    // Move the injected clock to the offset: the timer thread observes the
    // deadline and signals the event on its own thread.
    host.now_us = static_cast<int64_t>(kOffsetUs);
    SX_REQUIRE(log.WaitFor(1));
    {
        std::lock_guard<std::mutex> lock(log.mutex);
        SX_REQUIRE(log.signals == 1);
        SX_REQUIRE(log.handle == 0xE1u);
        SX_REQUIRE(log.at_us == static_cast<int64_t>(kOffsetUs));
        SX_REQUIRE(log.thread != caller_thread);
        log.thread = std::thread::id{};
    }

    // A second origin replaces the one pending slot and the same one timer
    // thread delivers it one interval plus the offset later.
    SX_REQUIRE(pacer.BeginFrameWithTimeout(0xFFFFFFFFu, &path) == FrameWaitResult::SlotOpened);
    SX_REQUIRE(pacer.LastSlotUs() == kInterval);
    SX_REQUIRE(host.now_us == kInterval);
    SX_REQUIRE(log.Count() == 1);
    pacer.EndFrame(true);
    host.now_us = kInterval + static_cast<int64_t>(kOffsetUs);
    SX_REQUIRE(log.WaitFor(2));
    {
        std::lock_guard<std::mutex> lock(log.mutex);
        SX_REQUIRE(log.signals == 2);
        SX_REQUIRE(log.at_us == kInterval + static_cast<int64_t>(kOffsetUs));
        SX_REQUIRE(log.thread != caller_thread);
    }
    std::printf("[test_present_pacing] one pacer-owned timer signals the frame event at the offset off the wait call\n");
}

// ---------------------------------------------------------------------------
// Issue #851: a hardware vblank wait is given a deadline. An injected hook that
// never answers is abandoned at the bound, the present opens on the timer path
// within that bound and the timeout is counted (a subset of the vblank
// failures). A watchdog releases the hook after five seconds so the unbounded
// path this test guards against fails cleanly instead of hanging the suite.
// ---------------------------------------------------------------------------
void TestVblankTimeoutFallsBackToTimer() {
    struct BlockedVblank {
        std::mutex mutex;
        std::condition_variable cv;
        bool release = false;
        int calls = 0;
        int returns = 0;
    };
    auto blocked = std::make_shared<BlockedVblank>();
    FakeHost host;
    PacingConfig config{};
    config.interval_us = 4000;
    config.hardware_vblank = true;
    config.mode = PacingMode::Even;
    PresentPacer pacer = host.MakePacer(config);
    pacer.SetVblankWait([blocked] {
        std::unique_lock<std::mutex> lock(blocked->mutex);
        ++blocked->calls;
        blocked->cv.wait(lock, [&] { return blocked->release; });
        ++blocked->returns;
        blocked->cv.notify_all();
        return true;
    });
    std::thread watchdog([blocked] {
        std::unique_lock<std::mutex> lock(blocked->mutex);
        if (!blocked->cv.wait_for(lock, std::chrono::seconds(5),
                                  [&] { return blocked->release; })) {
            blocked->release = true;
            blocked->cv.notify_all();
        }
    });

    const auto start = std::chrono::steady_clock::now();
    const PacingPath first_path = pacer.BeginFrame();
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const PacingTelemetry telemetry = pacer.Snapshot();
    SX_REQUIRE(first_path == PacingPath::SoftwareTimer);
    SX_REQUIRE(elapsed_ms < 2000.0);
    SX_REQUIRE(telemetry.vblank_waits == 1);
    SX_REQUIRE(telemetry.vblank_timeouts == 1);
    SX_REQUIRE(telemetry.vblank_failures == 1);
    SX_REQUIRE(!telemetry.hardware_vblank);
    SX_REQUIRE(telemetry.last_path == PacingPath::SoftwareTimer);
    {
        std::lock_guard<std::mutex> lock(blocked->mutex);
        SX_REQUIRE(blocked->calls == 1);
    }
    pacer.EndFrame(true);

    // The output is not asked a second time for this schedule: the next frame
    // opens on the timer path and the blocked hook keeps its one call.
    const int64_t before = host.now_us;
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    SX_REQUIRE(host.now_us > before);
    SX_REQUIRE(pacer.Snapshot().vblank_waits == 1);
    SX_REQUIRE(pacer.Snapshot().vblank_timeouts == 1);
    {
        std::lock_guard<std::mutex> lock(blocked->mutex);
        SX_REQUIRE(blocked->calls == 1);
    }
    pacer.EndFrame(true);

    // Release the stuck hook and let both helper threads finish before the
    // host state goes away.
    {
        std::lock_guard<std::mutex> lock(blocked->mutex);
        blocked->release = true;
        blocked->cv.notify_all();
    }
    watchdog.join();
    for (int i = 0; i < 2000; ++i) {
        {
            std::lock_guard<std::mutex> lock(blocked->mutex);
            if (blocked->returns >= 1) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    {
        std::lock_guard<std::mutex> lock(blocked->mutex);
        SX_REQUIRE(blocked->returns == 1);
    }
    std::printf("[test_present_pacing] a silent vblank times out to the timer path within the bound\n");
}

}  // namespace

int main() {
    TestUnpaced();
    TestSlotPerInterval();
    TestLateMissedAndNoCatchUp();
    TestZeroDriftAcrossMinutes();
    TestHybridWaitSplitsSleepAndSpin();
    TestHardwareVblank();
    TestVblankFailureFallsBackToTimer();
    TestPresentLatency();
    TestReconfigureAndReset();
    TestRefreshRateIsTheStatedBudget();
    TestAccumulatedWakeErrorDoesNotDrift();
    TestTimeoutExclusion();
    TestPercentileHysteresis();
    TestFrameEventConfigRoundTrip();
    TestFrameEventWaitPresentLoop();
    TestFrameEventOffsetAndTimeout();
    TestFrameEventTimerDeliversOffTheWaitCall();
    TestVblankTimeoutFallsBackToTimer();
    std::printf("[test_present_pacing] OK\n");
    return 0;
}
