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

// A clock the test moves by hand, and the waits that move it: a timer wait jumps
// to its deadline, and a vblank wait jumps to the next slot one refresh away.
struct FakeHost {
    int64_t now_us = 0;
    std::vector<int64_t> timer_deadlines;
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
// arrives after the slot it should have had is missed, and neither leaves a
// catch-up burst behind.
// ---------------------------------------------------------------------------
void TestLateMissedAndNoCatchUp() {
    FakeHost host;
    PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(kInterval);
    PresentPacer pacer = host.MakePacer(config);

    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);

    // Late: past the slot it was held to but inside its own interval.
    host.now_us += kInterval + kInterval / 2 + 100;
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.Snapshot().late_frames == 1);
    SX_REQUIRE(pacer.Snapshot().missed_frames == 0);

    // Missed: a whole interval past the slot it should have had.
    host.now_us += 3 * kInterval;
    SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
    pacer.EndFrame(true);
    SX_REQUIRE(pacer.Snapshot().missed_frames == 1);

    // The schedule restarted at the frame that was actually presented, so the
    // three frames after it take three intervals and never fire back to back.
    const int64_t before = host.now_us;
    for (int i = 0; i < 3; ++i) {
        SX_REQUIRE(pacer.BeginFrame() == PacingPath::SoftwareTimer);
        pacer.EndFrame(true);
    }
    SX_REQUIRE(host.now_us - before == 3 * kInterval);
    SX_REQUIRE(pacer.Snapshot().missed_frames == 1);
    std::printf("[test_present_pacing] a long frame re-bases the schedule instead of bursting\n");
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

}  // namespace

int main() {
    TestUnpaced();
    TestSlotPerInterval();
    TestLateMissedAndNoCatchUp();
    TestHardwareVblank();
    TestVblankFailureFallsBackToTimer();
    TestPresentLatency();
    TestReconfigureAndReset();
    TestRefreshRateIsTheStatedBudget();
    std::printf("[test_present_pacing] OK\n");
    return 0;
}
