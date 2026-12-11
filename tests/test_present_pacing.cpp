// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F21: the frame schedule behind PresentX, driven with no device, no window and
// no sleep. Every clock, timer wait and vblank wait is injected, so what is
// checked here is the schedule itself: the slot each frame is held to, the missed
// and late frames it counts, the latency it measures, the fallback to the timer
// when the output stops answering, and the absence of a catch-up burst.

#include "blackwall/gpu/present_pacing.h"
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

using blackwall::gpu::AveragePresentLatencyUs;
using blackwall::gpu::PacingConfig;
using blackwall::gpu::PacingPath;
using blackwall::gpu::PacingTelemetry;
using blackwall::gpu::PresentPacer;

constexpr int64_t kInterval = 16667;

// A clock the test moves by hand, and the waits that move it: a timer wait
// jumps to its sleep deadline (the slot less the spin margin), the spin wait
// jumps to the slot itself, and a vblank wait jumps to the next slot one
// refresh away.
struct FakeHost {
    int64_t now_us = 0;
    std::vector<int64_t> timer_deadlines;
    std::vector<int64_t> spin_deadlines;
    int vblank_calls = 0;
    bool vblank_answers = true;
    int64_t vblank_advance_us = kInterval;

    PresentPacer MakePacer(const PacingConfig& config) {
        PresentPacer pacer;
        pacer.SetClock([this] { return now_us; });
        pacer.SetTimerWait([this](int64_t deadline_us) {
            timer_deadlines.push_back(deadline_us);
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetSpinWait([this](int64_t deadline_us) {
            spin_deadlines.push_back(deadline_us);
            if (deadline_us > now_us) now_us = deadline_us;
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
// arrives after the slot it should have had has missed slots, and neither of
// them moves the absolute grid: the frames after them land on the same slots
// they would have landed on had nothing run long, so there is no catch-up burst
// and no drift.
// ---------------------------------------------------------------------------
void TestLateMissedAndNoCatchUp() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    PresentPacer pacer = host.MakePacer(config);

    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.OriginUs() == 0);

    // Late: past the slot it was held to but inside its own interval.
    host.now_us += kInterval + kInterval / 2 + 100;
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.Snapshot().late_frames == 1);
    SX_REQUIRE(pacer.Snapshot().missed_frames == 0);
    // The late frame took its own slot; the grid did not move.
    SX_REQUIRE(pacer.LastSlotUs() == kInterval);

    // Missed: two whole slots went by with no frame in them.
    host.now_us += 3 * kInterval;
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.Snapshot().missed_frames == 2);
    // The frame took the newest slot on the same grid, not a fresh schedule.
    SX_REQUIRE(pacer.LastSlotUs() == 4 * kInterval);
    SX_REQUIRE(pacer.OriginUs() == 0);

    // The frames after the long one land on the slots the grid always had: the
    // first one waits for the next slot (never a burst of back-to-back
    // presents), and the ones after it are one interval apart on the grid.
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    SX_REQUIRE(host.now_us == 5 * kInterval);
    SX_REQUIRE(host.spin_deadlines.back() == 5 * kInterval);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    SX_REQUIRE(host.now_us == 6 * kInterval);
    SX_REQUIRE(host.spin_deadlines.back() == 6 * kInterval);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.Snapshot().missed_frames == 2);
    std::printf("[test_present_pacing] late frames stay on the absolute grid\n");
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
// The absolute grid across simulated minutes: at 30, 60 and 120 Hz, with a
// workload that overruns its frame every so often, every deadline the schedule
// hands out still sits a whole number of intervals from the origin. A schedule
// that re-based on every long frame would have drifted off that grid the first
// time a frame ran long, and the drift would have grown with every one after
// it.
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
        size_t checked_spins = 0;
        size_t checked_timers = 0;
        for (uint64_t i = 0; i < frames; ++i) {
            SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
            // Every deadline the schedule handed out is on the grid: the spin
            // deadlines are the slots themselves, and the timer deadlines are
            // exactly one spin margin below a slot.
            for (size_t d = checked_spins; d < host.spin_deadlines.size(); ++d) {
                SX_REQUIRE(host.spin_deadlines[d] % rate.interval_us == 0);
            }
            checked_spins = host.spin_deadlines.size();
            for (size_t d = checked_timers; d < host.timer_deadlines.size(); ++d) {
                SX_REQUIRE((host.timer_deadlines[d] + config.spin_margin_us) %
                           rate.interval_us == 0);
            }
            checked_timers = host.timer_deadlines.size();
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
        // the same tick: no catch-up burst, ever.
        for (size_t d = 1; d < host.spin_deadlines.size(); ++d) {
            SX_REQUIRE(host.spin_deadlines[d] > host.spin_deadlines[d - 1]);
            SX_REQUIRE(host.spin_deadlines[d] - host.spin_deadlines[d - 1] >= rate.interval_us);
        }
        // After the three minutes the schedule is still the grid it started as:
        // the next frame is held to a slot a whole number of intervals from the
        // origin, the first one after the frame that just presented.
        const int64_t before_wait = host.now_us;
        SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
        const int64_t next_slot = host.spin_deadlines.back();
        SX_REQUIRE(next_slot % rate.interval_us == 0);
        SX_REQUIRE(next_slot > before_wait);
        SX_REQUIRE(next_slot <= before_wait + rate.interval_us);
        pacer.EndFrame(true);
        std::printf("[test_present_pacing] %s: %llu frames over three simulated minutes,\n"
                    "                      every slot on the absolute grid\n",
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
    std::printf("[test_present_pacing] OK\n");
    return 0;
}
