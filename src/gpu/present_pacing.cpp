// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/present_pacing.h"

#include <algorithm>
#include <chrono>
#include <thread>

#include "blackwall/runtime/frame_log.h"

namespace blackwall::gpu {
namespace {

// A clock jump larger than this many slots (a suspended process waking hours
// later) stops being counted per slot, so the counter cannot run away; the grid
// itself is unaffected, because the frame index advances by the real count.
constexpr uint64_t kMaxCountedSlotSkips = 1000000;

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
    origin_us_ = 0;
    frame_index_ = 0;
    slot_us_ = 0;
    next_slot_us_ = 0;
    previous_end_us_ = 0;
    has_previous_end_ = false;
    skipped_slots_ = 0;
}

void PresentPacer::SetClock(ClockFn clock) {
    clock_ = clock ? std::move(clock) : ClockFn(&SteadyClockUs);
}

void PresentPacer::SetTimerWait(WaitFn wait) { timer_wait_ = std::move(wait); }

void PresentPacer::SetSpinWait(WaitFn wait) { spin_wait_ = std::move(wait); }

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
    // The hybrid wait: hand the stretch that a wait can hold to the timer (or
    // the OS sleep) and busy-spin the last `spin_margin_us` on the clock itself,
    // so a scheduler tick of overshoot cannot push the present past its slot.
    int64_t margin = static_cast<int64_t>(config_.spin_margin_us);
    const int64_t remaining = deadline_us - NowUs();
    if (margin > remaining) margin = remaining;
    if (margin < 0) margin = 0;
    const int64_t sleep_deadline = deadline_us - margin;
    if (sleep_deadline > NowUs()) {
        if (timer_wait_) {
            timer_wait_(sleep_deadline);
        } else {
            const int64_t left = sleep_deadline - NowUs();
            if (left > 0) {
                std::this_thread::sleep_until(std::chrono::steady_clock::now() +
                                              std::chrono::microseconds(left));
            }
        }
    }
    if (spin_wait_) {
        spin_wait_(deadline_us);
        return;
    }
    while (NowUs() < deadline_us) std::this_thread::yield();
}

PacingPath PresentPacer::BeginFrame() {
    const int64_t interval = static_cast<int64_t>(config_.interval_us);
    const int64_t before = NowUs();
    skipped_slots_ = 0;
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
        // The first frame is the origin: it takes the schedule's slot 0 without
        // waiting for one, which is what keeps the first frame of a run from
        // being a miss, and every later slot is a whole interval from this tick
        // for the rest of the schedule.
        started_ = true;
        origin_us_ = before;
        frame_index_ = 1;
        slot_us_ = before;
        next_slot_us_ = before + interval;
    } else {
        // The frame's slot on the absolute grid. A frame that arrives late
        // counts the slots that went by before it and takes the newest one:
        // the grid itself never moves, so the frames after it land on the same
        // slots they would have landed on had nothing run long, and the run's
        // average rate stays the interval the title asked for.
        int64_t slot = origin_us_ + static_cast<int64_t>(frame_index_) * interval;
        if (before > slot) {
            const int64_t skipped = (before - slot) / interval;
            if (skipped <= 0) {
                // The title was already past the slot when it asked to present,
                // but still inside its own interval: a frame past the first half
                // of it is a late frame, not a miss.
                if (before > slot + interval / 2) ++telemetry_.late_frames;
            } else {
                // Whole slots went by with no frame in them.
                const uint64_t counted = static_cast<uint64_t>(skipped) > kMaxCountedSlotSkips
                                             ? kMaxCountedSlotSkips
                                             : static_cast<uint64_t>(skipped);
                telemetry_.missed_frames += counted;
                skipped_slots_ = counted;
                frame_index_ += static_cast<uint64_t>(skipped);
                slot = origin_us_ + static_cast<int64_t>(frame_index_) * interval;
            }
            slot_us_ = slot;
            next_slot_us_ = slot + interval;
        } else {
            slot_us_ = slot;
            next_slot_us_ = slot + interval;
        }
        ++frame_index_;
    }

    if (config_.hardware_vblank && vblank_available_ && vblank_wait_) {
        ++telemetry_.vblank_waits;
        if (vblank_wait_()) {
            // The display's own cadence is the schedule once it is what holds
            // the frame: the grid re-anchors to the vblank the present landed
            // on, so the latency EndFrame measures is the work after the wait
            // and the slots that follow count from the display rather than from
            // a timer that answers a different clock.
            const int64_t now = NowUs();
            origin_us_ = now;
            frame_index_ = 1;
            slot_us_ = now;
            next_slot_us_ = now + interval;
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
    if (FrameLogWriter* log = FrameLogWriter::FromEnvironment()) {
        // `latency` is the frame after its slot opened; the wait between the
        // previous present's end and this slot is the rest of the period.
        FrameLogSample sample{};
        sample.frame = telemetry_.frames_presented + telemetry_.frames_refused;
        sample.cpu_us = latency;
        sample.gpu_wait_us = has_previous_end_ && slot_us_ > previous_end_us_
                                 ? static_cast<uint64_t>(slot_us_ - previous_end_us_)
                                 : 0;
        sample.pacing_target_us = config_.interval_us;
        sample.present_mode = telemetry_.last_path == PacingPath::HardwareVblank
                                  ? FramePresentMode::HardwareVblank
                                  : telemetry_.last_path == PacingPath::SoftwareTimer
                                        ? FramePresentMode::SoftwareTimer
                                        : FramePresentMode::Unpaced;
        sample.dropped = !presented;
        sample.timeout = skipped_slots_ > 0;
        log->Record(sample);
    }
    previous_end_us_ = now;
    has_previous_end_ = true;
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
