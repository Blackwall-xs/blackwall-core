// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/present_pacing.h"

#include <algorithm>
#include <chrono>
#include <thread>

namespace blackwall::gpu {
namespace {

int64_t SteadyClockUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

uint64_t AveragePresentLatencyUs(const PacingTelemetry& telemetry) {
    const uint64_t frames = telemetry.frames_presented + telemetry.frames_refused;
    if (frames == 0) return 0;
    return telemetry.present_latency_us_total / frames;
}

PresentPacer::PresentPacer() {
    clock_ = &SteadyClockUs;
}

void PresentPacer::Configure(const PacingConfig& config) {
    config_ = config;
    // A wait the caller installed is the target; whether the frame is handed to it
    // is this config's decision. A target that refused a wait is asked again after
    // a reconfiguration, because a reconfiguration is the caller stating the
    // output it holds now.
    vblank_available_ = vblank_wait_ != nullptr;
    telemetry_ = PacingTelemetry{};
    telemetry_.pacing_budget_us = config_.interval_us;
    telemetry_.refresh_hz = config_.refresh_hz;
    telemetry_.hardware_vblank = config_.hardware_vblank && vblank_available_;
    started_ = false;
    slot_us_ = 0;
    next_slot_us_ = 0;
}

void PresentPacer::SetClock(ClockFn clock) {
    clock_ = clock ? std::move(clock) : ClockFn(&SteadyClockUs);
}

void PresentPacer::SetTimerWait(WaitFn wait) { timer_wait_ = std::move(wait); }

void PresentPacer::SetVblankWait(VblankFn wait) {
    vblank_wait_ = std::move(wait);
    // A target to wait on is the whole condition: whether it is used is decided
    // by the config the caller set.
    vblank_available_ = vblank_wait_ != nullptr;
    telemetry_.hardware_vblank = config_.hardware_vblank && vblank_available_;
}

int64_t PresentPacer::NowUs() const {
    return clock_ ? clock_() : SteadyClockUs();
}

void PresentPacer::SleepTo(int64_t deadline_us) {
    if (timer_wait_) {
        timer_wait_(deadline_us);
        return;
    }
    const int64_t remaining = deadline_us - NowUs();
    if (remaining <= 0) return;
    std::this_thread::sleep_until(std::chrono::steady_clock::now() +
                                  std::chrono::microseconds(remaining));
}

PacingPath PresentPacer::BeginFrame() {
    const int64_t interval = static_cast<int64_t>(config_.interval_us);
    const int64_t before = NowUs();
    if (interval <= 0) {
        started_ = true;
        slot_us_ = before;
        next_slot_us_ = before;
        telemetry_.pacing_budget_us = 0;
        telemetry_.last_path = PacingPath::Unpaced;
        return PacingPath::Unpaced;
    }
    telemetry_.pacing_budget_us = config_.interval_us;

    if (!started_) {
        started_ = true;
        slot_us_ = before;
        next_slot_us_ = before + interval;
    } else {
        slot_us_ = next_slot_us_;
        next_slot_us_ = slot_us_ + interval;
        if (before > slot_us_ + interval / 2) {
            // The title was already past the slot when it asked to present. A
            // slot it never used is a miss; a frame inside the second half of its
            // own interval is late and still counted against that slot.
            if (before >= next_slot_us_) {
                ++telemetry_.missed_frames;
            } else {
                ++telemetry_.late_frames;
            }
            // No catch-up burst: the schedule restarts at the frame that is
            // actually being presented.
            slot_us_ = before;
            next_slot_us_ = before + interval;
        }
    }

    if (config_.hardware_vblank && vblank_available_ && vblank_wait_) {
        ++telemetry_.vblank_waits;
        if (vblank_wait_()) {
            // The display's own cadence is the schedule once it is what holds the
            // frame: the slot is the vblank the present landed on, so the latency
            // EndFrame measures is the work after the wait and the next slot
            // counts from the display rather than from a drifting timer.
            slot_us_ = NowUs();
            next_slot_us_ = slot_us_ + interval;
            telemetry_.last_path = PacingPath::HardwareVblank;
            return PacingPath::HardwareVblank;
        }
        // The output is gone or refused the wait: the frame is paced by the timer
        // instead, and the refusal is what the telemetry reports.
        ++telemetry_.vblank_failures;
        vblank_available_ = false;
        telemetry_.hardware_vblank = false;
    }

    if (slot_us_ > NowUs()) {
        SleepTo(slot_us_);
        ++telemetry_.software_waits;
    }
    telemetry_.last_path = PacingPath::SoftwareTimer;
    return PacingPath::SoftwareTimer;
}

void PresentPacer::EndFrame(bool presented) {
    const int64_t now = NowUs();
    const uint64_t latency = now > slot_us_ ? static_cast<uint64_t>(now - slot_us_) : 0;
    telemetry_.present_latency_us_last = latency;
    telemetry_.present_latency_us_total += latency;
    telemetry_.present_latency_us_max = std::max(telemetry_.present_latency_us_max, latency);
    if (presented) {
        ++telemetry_.frames_presented;
    } else {
        ++telemetry_.frames_refused;
    }
}

PacingTelemetry PresentPacer::Snapshot() const { return telemetry_; }

void PresentPacer::Reset() {
    const PacingConfig config = config_;
    Configure(config);
}

}  // namespace blackwall::gpu
