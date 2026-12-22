// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/gpu/present_pacing.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "blackwall/audio/av_sync_live.h"
#include "blackwall/runtime/frame_log.h"
#include "blackwall/runtime/frame_stall_watchdog.h"
#include "blackwall/runtime/run_evidence.h"

namespace blackwall::gpu {
namespace {

// A clock jump larger than this many slots (a suspended process waking hours
// later) stops being counted per slot, so the counter cannot run away.
constexpr uint64_t kMaxCountedSlotSkips = 1000000;
// Frame durations kept in the rolling window are capped at one second.
constexpr uint32_t kMaxSampleUs = 1000000;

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

// Issue #757: the frame log's optional `gpu_us` field is class B: exact `1`
// arms the bounded per-frame GPU timestamp pair, anything else leaves the
// present path reading no tick and writing no gpu_us. Read once per process,
// like the frame log switches it belongs to, and shared with the shim's live
// tick source (issue #922) so one answer arms both.
bool FrameGpuUsCaptureArmed() {
    static const bool armed = [] {
        const char* value = std::getenv(kFrameLogGpuUsSwitchName);
        return value != nullptr && std::strcmp(value, "1") == 0;
    }();
    return armed;
}

// Issue #851: one pacer-owned timer thread that signals the scheduled frame
// event at origin plus offset. The pending queue holds one slot: arming a new
// origin replaces the deadline and handle of the one before it, so a stream of
// frame origins never grows a queue and never creates a timer per call. The
// thread sleeps on the pacer's own clock (the injected clock in a device-free
// test) and wakes on any re-arm or stop, so a scheduled event reaches a thread
// waiting on it while the title thread is elsewhere.
struct PresentPacer::FrameEventTimerState {
    std::mutex mutex;
    std::condition_variable cv;
    std::thread thread;
    bool started = false;
    bool stop = false;
    bool armed = false;
    int64_t due_us = 0;
    uintptr_t handle = 0;
    uint64_t arm_serial = 0;
    ClockFn clock;
    FrameEventSignalFn signal;

    void Run() {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            cv.wait(lock, [this] { return stop || armed; });
            if (stop) return;
            const uint64_t serial = arm_serial;
            const int64_t due = due_us;
            const uintptr_t event_handle = handle;
            const ClockFn clock_fn = clock;
            const FrameEventSignalFn signal_fn = signal;
            for (;;) {
                if (stop) return;
                if (arm_serial != serial) break;  // replaced by a newer origin
                const int64_t remaining = due - (clock_fn ? clock_fn() : 0);
                if (remaining <= 0) {
                    // The one slot is delivered and cleared before the hook
                    // runs, so a hook that schedules again is never lost.
                    armed = false;
                    lock.unlock();
                    if (signal_fn) signal_fn(event_handle);
                    lock.lock();
                    break;
                }
                cv.wait_for(lock, std::chrono::microseconds(remaining),
                            [this, serial] { return stop || arm_serial != serial; });
            }
        }
    }
};

// Issue #851: a small pacer-owned waiter for the blocking hardware vblank hook.
// One thread serves one request at a time and the caller joins it with a
// deadline. A hook that does not answer inside the bound is left running on its
// thread (detached when the pacer dies, because a late display call must not
// hold the destroy); the caller counts the timeout and holds the frame on the
// timer path instead.
class PresentPacer::VblankWaiter
    : public std::enable_shared_from_this<PresentPacer::VblankWaiter> {
public:
    bool Wait(const VblankFn& wait, int64_t timeout_us, bool* timed_out) {
        if (timed_out) *timed_out = false;
        if (timeout_us < 0) timeout_us = 0;
        std::unique_lock<std::mutex> lock(mutex_);
        if (!started_) {
            started_ = true;
            std::shared_ptr<VblankWaiter> self = shared_from_this();
            thread_ = std::thread([self] { self->Run(); });
            // A slow thread start is host scheduling, not a silent display: the
            // deadline begins once the waiter is ready to take the request.
            cv_.wait(lock, [this] { return ready_; });
        }
        pending_job_ = wait;
        has_job_ = true;
        ++generation_;
        const uint64_t my_generation = generation_;
        cv_.notify_all();
        const bool answered = cv_.wait_for(
            lock, std::chrono::microseconds(timeout_us),
            [this, my_generation] {
                return have_done_ && done_generation_ == my_generation;
            });
        if (!answered) {
            if (timed_out) *timed_out = true;
            return false;
        }
        have_done_ = false;
        return job_answer_;
    }

    void Shutdown() {
        std::thread to_join;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            cv_.notify_all();
            if (job_running_) {
                // The hook is still blocked inside the host call: the thread is
                // left to finish on its own and owns a reference to this state.
                if (thread_.joinable()) thread_.detach();
            } else if (thread_.joinable()) {
                to_join = std::move(thread_);
            }
        }
        if (to_join.joinable()) to_join.join();
    }

private:
    void Run() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ready_ = true;
        }
        cv_.notify_all();
        for (;;) {
            VblankFn job;
            uint64_t generation = 0;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return stop_ || has_job_; });
                if (stop_) return;
                job = std::move(pending_job_);
                pending_job_ = nullptr;
                has_job_ = false;
                job_running_ = true;
                generation = generation_;
            }
            const bool answer = job ? job() : false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                job_running_ = false;
                job_answer_ = answer;
                done_generation_ = generation;
                have_done_ = true;
            }
            cv_.notify_all();
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::thread thread_;
    bool started_ = false;
    bool ready_ = false;
    bool stop_ = false;
    bool has_job_ = false;
    bool job_running_ = false;
    bool have_done_ = false;
    bool job_answer_ = false;
    uint64_t generation_ = 0;
    uint64_t done_generation_ = 0;
    VblankFn pending_job_;
};

PresentPacer::PresentPacer() {
    clock_ = &SteadyClockUs;
}

PresentPacer::PresentPacer(PresentPacer&& other) noexcept { SwapState(other); }

PresentPacer& PresentPacer::operator=(PresentPacer&& other) noexcept {
    if (this != &other) {
        // The moved-from temporary takes this pacer's old runtime and stops it
        // in its destructor, so an assigned-over timer is never left unowned.
        PresentPacer moved(std::move(other));
        SwapState(moved);
    }
    return *this;
}

PresentPacer::~PresentPacer() { StopRuntime(); }

void PresentPacer::SwapState(PresentPacer& other) noexcept {
    using std::swap;
    swap(config_, other.config_);
    swap(clock_, other.clock_);
    swap(timer_wait_, other.timer_wait_);
    swap(spin_wait_, other.spin_wait_);
    swap(vblank_wait_, other.vblank_wait_);
    swap(gpu_ticks_, other.gpu_ticks_);
    swap(gpu_pair_, other.gpu_pair_);
    swap(frame_event_signal_, other.frame_event_signal_);
    swap(frame_event_, other.frame_event_);
    swap(live_av_sync_recorder_, other.live_av_sync_recorder_);
    swap(vblank_available_, other.vblank_available_);
    swap(started_, other.started_);
    swap(origin_us_, other.origin_us_);
    swap(slot_us_, other.slot_us_);
    swap(next_target_us_, other.next_target_us_);
    swap(last_start_us_, other.last_start_us_);
    swap(last_interval_us_, other.last_interval_us_);
    swap(target_interval_us_, other.target_interval_us_);
    swap(previous_timed_out_, other.previous_timed_out_);
    swap(window_, other.window_);
    swap(window_count_, other.window_count_);
    swap(window_next_, other.window_next_);
    swap(telemetry_, other.telemetry_);
    swap(previous_end_us_, other.previous_end_us_);
    swap(has_previous_end_, other.has_previous_end_);
    swap(closed_frames_, other.closed_frames_);
    swap(frame_event_timer_, other.frame_event_timer_);
    swap(vblank_waiter_, other.vblank_waiter_);
}

void PresentPacer::StopRuntime() {
    if (frame_event_timer_) {
        std::thread to_join;
        {
            std::lock_guard<std::mutex> lock(frame_event_timer_->mutex);
            frame_event_timer_->stop = true;
            frame_event_timer_->cv.notify_all();
            if (frame_event_timer_->thread.joinable()) {
                to_join = std::move(frame_event_timer_->thread);
            }
        }
        if (to_join.joinable()) to_join.join();
        frame_event_timer_.reset();
    }
    if (vblank_waiter_) {
        vblank_waiter_->Shutdown();
        vblank_waiter_.reset();
    }
}

int64_t PresentPacer::EffectiveAskedIntervalUs() const {
    if (config_.fixed_interval_us > 0) return static_cast<int64_t>(config_.fixed_interval_us);
    return static_cast<int64_t>(config_.interval_us);
}

void PresentPacer::Configure(const PacingConfig& config) {
    config_ = config;
    if (config_.spin_margin_us > 1500) config_.spin_margin_us = 1500;
    // A wait the caller installed is the target; whether the frame is handed to it
    // is this config's decision. A target that refused a wait is asked again after
    // a reconfiguration, because a reconfiguration is the caller stating the
    // output it holds now.
    vblank_available_ = vblank_wait_ != nullptr;
    telemetry_ = PacingTelemetry{};
    telemetry_.pacing_budget_us = static_cast<uint32_t>(EffectiveAskedIntervalUs());
    telemetry_.refresh_hz = config_.refresh_hz;
    telemetry_.hardware_vblank = config_.hardware_vblank && vblank_available_;
    started_ = false;
    origin_us_ = 0;
    slot_us_ = 0;
    next_target_us_ = 0;
    last_start_us_ = 0;
    last_interval_us_ = 0;
    target_interval_us_ = 0.0;
    previous_timed_out_ = false;
    window_count_ = 0;
    window_next_ = 0;
    previous_end_us_ = 0;
    has_previous_end_ = false;
    gpu_pair_ = passes::FrameGpuTimestampPair{};
}

void PresentPacer::SetClock(ClockFn clock) {
    clock_ = clock ? std::move(clock) : ClockFn(&SteadyClockUs);
}

void PresentPacer::SetTimerWait(WaitFn wait) { timer_wait_ = std::move(wait); }

void PresentPacer::SetSpinWait(WaitFn wait) { spin_wait_ = std::move(wait); }

void PresentPacer::SetVblankWait(VblankFn wait) {
    vblank_wait_ = std::move(wait);
    vblank_available_ = vblank_wait_ != nullptr;
    telemetry_.hardware_vblank = config_.hardware_vblank && vblank_available_;
}

void PresentPacer::SetGpuTicks(GpuTickFn ticks) { gpu_ticks_ = std::move(ticks); }

void PresentPacer::SetFrameEventSignal(FrameEventSignalFn signal) {
    frame_event_signal_ = std::move(signal);
}

void PresentPacer::SetLiveAvSyncRecorder(audio::AvSyncLiveRecorder* recorder) {
    live_av_sync_recorder_ = recorder;
}

void PresentPacer::ScheduleFrameEvent(uint32_t event_kind, uint64_t offset_us,
                                      uintptr_t event_handle, uint32_t flags) {
    frame_event_.event_kind = event_kind;
    frame_event_.offset_us = offset_us;
    frame_event_.event_handle = event_handle;
    frame_event_.flags = flags;
    frame_event_.armed = true;
}

void PresentPacer::SampleGpuBegin() {
    if (!FrameGpuUsCaptureArmed() || !gpu_ticks_) return;
    passes::FrameGpuTicks tick{};
    if (gpu_ticks_(&tick)) gpu_pair_.Begin(tick);
}

std::optional<uint64_t> PresentPacer::SampleGpuEnd() {
    if (!FrameGpuUsCaptureArmed() || !gpu_ticks_) return std::nullopt;
    passes::FrameGpuTicks tick{};
    if (!gpu_ticks_(&tick)) {
        // The tick source had no reading: retire any open pair as untimed.
        gpu_pair_.End(passes::FrameGpuTicks{});
        return std::nullopt;
    }
    return gpu_pair_.End(tick);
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

void PresentPacer::ArmScheduledFrameEvent(int64_t origin_us) {
    if (!frame_event_.armed) return;
    // The offset is part of the frame schedule; a value past one second is
    // clamped the way a frame interval past one second is refused.
    const int64_t offset = frame_event_.offset_us > 1000000ull
                               ? 1000000
                               : static_cast<int64_t>(frame_event_.offset_us);
    if (!frame_event_timer_) {
        frame_event_timer_ = std::make_shared<FrameEventTimerState>();
    }
    FrameEventTimerState& timer = *frame_event_timer_;
    std::lock_guard<std::mutex> lock(timer.mutex);
    timer.clock = clock_;
    timer.signal = frame_event_signal_;
    timer.due_us = origin_us + offset;
    timer.handle = frame_event_.event_handle;
    timer.armed = true;
    ++timer.arm_serial;
    if (!timer.started) {
        timer.started = true;
        std::shared_ptr<FrameEventTimerState> self = frame_event_timer_;
        timer.thread = std::thread([self] { self->Run(); });
    }
    timer.cv.notify_all();
}

int64_t PresentPacer::VblankTimeoutUs(int64_t interval_us) const {
    // A healthy display answers inside one refresh period, so the derived bound
    // leaves a second interval of headroom; a display that stops answering
    // still has a finite bound. An explicit vblank_timeout_us is the bound.
    const int64_t derived = interval_us > 0 ? interval_us * 2 : 1;
    int64_t bound = config_.vblank_timeout_us > 0
                        ? static_cast<int64_t>(config_.vblank_timeout_us)
                        : derived;
    if (bound <= 0) bound = 1;
    if (bound > 1000000) bound = 1000000;
    return bound;
}

bool PresentPacer::RunVblankWait(int64_t timeout_us, bool* timed_out) {
    if (timed_out) *timed_out = false;
    if (!vblank_wait_) return false;
    if (!vblank_waiter_) vblank_waiter_ = std::make_shared<VblankWaiter>();
    return vblank_waiter_->Wait(vblank_wait_, timeout_us, timed_out);
}

void PresentPacer::PushSample(uint32_t sample_us) {
    const size_t capacity = static_cast<size_t>(
        std::clamp(config_.window_frames, 1u, static_cast<uint32_t>(kMaxWindowFrames)));
    if (sample_us < 1) sample_us = 1;
    if (sample_us > kMaxSampleUs) sample_us = kMaxSampleUs;
    window_[window_next_] = sample_us;
    window_next_ = (window_next_ + 1) % capacity;
    if (window_count_ < capacity) ++window_count_;
}

uint32_t PresentPacer::MedianSampleUs() const {
    if (window_count_ == 0) return 0;
    std::array<uint32_t, kMaxWindowFrames> sorted{};
    for (size_t i = 0; i < window_count_; ++i) sorted[i] = window_[i];
    std::sort(sorted.begin(), sorted.begin() + static_cast<ptrdiff_t>(window_count_));
    return sorted[window_count_ / 2];
}

uint32_t PresentPacer::PercentileSampleUs(uint32_t pct) const {
    if (window_count_ == 0) return 0;
    std::array<uint32_t, kMaxWindowFrames> sorted{};
    for (size_t i = 0; i < window_count_; ++i) sorted[i] = window_[i];
    std::sort(sorted.begin(), sorted.begin() + static_cast<ptrdiff_t>(window_count_));
    const uint32_t p = std::clamp(pct, 1u, 99u);
    size_t index = window_count_ * static_cast<size_t>(p) / 100;
    if (index >= window_count_) index = window_count_ - 1;
    return sorted[index];
}

double PresentPacer::ClampWanted(double want, double asked_us) const {
    if (want < asked_us) want = asked_us;
    if (config_.max_fps > 0) {
        const double ceiling_us = 1000000.0 / static_cast<double>(config_.max_fps);
        if (want < ceiling_us) want = ceiling_us;
    }
    if (config_.min_fps > 0) {
        const double floor_us = 1000000.0 / static_cast<double>(config_.min_fps);
        const double upper = std::max(floor_us, asked_us);
        if (want > upper) want = upper;
    }
    return want;
}

int64_t PresentPacer::ChooseIntervalUs(int64_t asked_us) {
    const double asked = static_cast<double>(asked_us);
    if (config_.mode == PacingMode::Even) {
        target_interval_us_ = asked;
        return asked_us;
    }
    if (window_count_ == 0) {
        if (config_.mode == PacingMode::Percentile && target_interval_us_ <= 0.0) {
            target_interval_us_ = asked;
        }
        return asked_us;
    }
    if (config_.mode == PacingMode::Smooth) {
        const double want = ClampWanted(
            static_cast<double>(MedianSampleUs()) *
                static_cast<double>(config_.smooth_floor_pct) / 100.0,
            asked);
        target_interval_us_ = want;
        return std::max<int64_t>(1, static_cast<int64_t>(want + 0.5));
    }
    const double sample = static_cast<double>(PercentileSampleUs(config_.percentile));
    const double want = ClampWanted(
        sample * static_cast<double>(config_.percentile_headroom_pct) / 100.0, asked);
    if (target_interval_us_ <= 0.0) {
        target_interval_us_ = want;
    } else if (want > target_interval_us_) {
        target_interval_us_ += (want - target_interval_us_) * 0.5;
    } else if (want <
               target_interval_us_ * (100.0 - static_cast<double>(config_.hysteresis_pct)) / 100.0) {
        target_interval_us_ += (want - target_interval_us_) * 0.015;
    }
    target_interval_us_ = ClampWanted(target_interval_us_, asked);
    return std::max<int64_t>(1, static_cast<int64_t>(target_interval_us_ + 0.5));
}

PacingPath PresentPacer::BeginFrame() {
    PacingPath path = PacingPath::Unpaced;
    (void)BeginFrameWithTimeout(0xFFFFFFFFu, &path);
    return path;
}

FrameWaitResult PresentPacer::BeginFrameWithTimeout(uint32_t timeout_ms, PacingPath* out_path) {
    auto opened = [out_path](PacingPath path) {
        if (out_path) *out_path = path;
        return FrameWaitResult::SlotOpened;
    };
    // Issue #617: while the frame-stall watchdog is armed, the present slot
    // wait is named in the shared wait table. With the switch off this is one
    // cached false check and a destructor that does nothing.
    runtime::FrameStallWaitScope frame_stall_wait(runtime::StallWaitKind::PresentWait, 0,
                                                  "present slot");
    (void)frame_stall_wait;
    // Issue #618: with BLACKWALL_EVIDENCE_OUT armed the run evidence session
    // exists from the first slot a run takes, so a run that presents no frame
    // still records the frames it reached, and the slot's start is the run
    // start the first-frame timing is measured from. With the switch unset
    // this is a cached null pointer and the schedule below is unchanged.
    RunEvidenceSession* evidence = RunEvidenceSession::FromEnvironment();
    const int64_t before = NowUs();
    if (evidence != nullptr) {
        evidence->MarkRunStart(before);
    }
    const int64_t asked = EffectiveAskedIntervalUs();
    if (asked <= 0) {
        started_ = true;
        slot_us_ = before;
        next_target_us_ = before;
        last_start_us_ = before;
        last_interval_us_ = 0;
        previous_timed_out_ = false;
        telemetry_.pacing_budget_us = 0;
        telemetry_.last_path = PacingPath::Unpaced;
        SampleGpuBegin();
        if (frame_event_.armed) {
            ArmScheduledFrameEvent(before);
            last_start_us_ = NowUs();
        }
        return opened(PacingPath::Unpaced);
    }
    // Issue #762: a wait whose timeout is shorter than the next slot expires
    // before the schedule moves. Nothing is recorded, no frame event fires and
    // the next call still reaches the same slot.
    if (timeout_ms != 0xFFFFFFFFu && started_ && next_target_us_ > before) {
        const int64_t deadline = before + static_cast<int64_t>(timeout_ms) * 1000;
        if (deadline < next_target_us_) {
            SleepTo(deadline);
            return FrameWaitResult::TimedOut;
        }
    }
    telemetry_.pacing_budget_us = static_cast<uint32_t>(asked);
    int64_t interval = asked;

    if (!started_) {
        // The first frame anchors the schedule without waiting, so it is never
        // a miss and every later target is a whole interval from this tick.
        started_ = true;
        origin_us_ = before;
        slot_us_ = before;
        next_target_us_ = before + asked;
        last_start_us_ = before;
        last_interval_us_ = asked;
        previous_timed_out_ = false;
    } else {
        // The sample is the completed frame's duration: the time from the last
        // frame start to this call. A frame that timed out is left out so the
        // window does not jump and release the next frames early.
        const int64_t elapsed = before - last_start_us_;
        if (!previous_timed_out_ && elapsed > 0) {
            PushSample(static_cast<uint32_t>(std::min<int64_t>(elapsed, kMaxSampleUs)));
        }
        previous_timed_out_ = false;
        interval = ChooseIntervalUs(asked);
        last_interval_us_ = interval;

        const int64_t target = next_target_us_;
        if (before > target) {
            const int64_t late_by = before - target;
            const int64_t skipped = late_by / interval;
            if (skipped > 0) {
                telemetry_.missed_frames +=
                    static_cast<uint64_t>(skipped) > kMaxCountedSlotSkips
                        ? kMaxCountedSlotSkips
                        : static_cast<uint64_t>(skipped);
            } else if (late_by > interval / 2) {
                ++telemetry_.late_frames;
            }
            if (late_by > static_cast<int64_t>(config_.stall_rebase_us)) {
                // A real stall: rebase at the current tick, so the next frame
                // waits a whole interval instead of catching up.
                ++telemetry_.rebase_count;
                origin_us_ = before;
                slot_us_ = before;
                next_target_us_ = before + interval;
            } else {
                // Small wake-up error is absorbed: the target stays on the
                // previous target plus one interval, so it cannot accumulate.
                slot_us_ = target;
                next_target_us_ = target + interval;
            }
        } else {
            slot_us_ = target;
            next_target_us_ = target + interval;
        }
    }

    if (config_.hardware_vblank && vblank_available_ && vblank_wait_) {
        ++telemetry_.vblank_waits;
        // Issue #851: the vblank hook is a blocking call, so it runs on the
        // pacer's waiter and is joined against a deadline. A display that does
        // not answer inside the bound is counted as a timeout and the frame is
        // held on the timer path instead, exactly like a refusal.
        bool vblank_timed_out = false;
        const bool vblank_answered = RunVblankWait(VblankTimeoutUs(interval), &vblank_timed_out);
        if (vblank_answered) {
            // The display's own cadence is the schedule once it is what holds
            // the frame: the grid re-anchors to the vblank the present landed
            // on, so the latency EndFrame measures is the work after the wait
            // and the slots that follow count from the display rather than from
            // a timer that answers a different clock.
            const int64_t now = NowUs();
            origin_us_ = now;
            slot_us_ = now;
            next_target_us_ = now + interval;
            ArmScheduledFrameEvent(now);
            last_start_us_ = NowUs();
            last_interval_us_ = interval;
            telemetry_.last_path = PacingPath::HardwareVblank;
            SampleGpuBegin();
            return opened(PacingPath::HardwareVblank);
        }
        // The output is gone, refused the wait or missed the deadline: the
        // frame is paced by the timer instead, and the telemetry reports it.
        if (vblank_timed_out) ++telemetry_.vblank_timeouts;
        ++telemetry_.vblank_failures;
        vblank_available_ = false;
        telemetry_.hardware_vblank = false;
    }

    if (slot_us_ > NowUs()) {
        SleepTo(slot_us_);
        ++telemetry_.software_waits;
    }
    ArmScheduledFrameEvent(slot_us_);
    last_start_us_ = NowUs();
    telemetry_.last_path = PacingPath::SoftwareTimer;
    SampleGpuBegin();
    return opened(PacingPath::SoftwareTimer);
}

void PresentPacer::EndFrame(bool presented, bool timed_out) {
    if (timed_out) {
        ++telemetry_.timed_out_frames;
        previous_timed_out_ = true;
    }
    const int64_t now = NowUs();
    const uint64_t latency = now > slot_us_ ? static_cast<uint64_t>(now - slot_us_) : 0;
    // Issue #619: feed the live audio and video sync recorder this closed
    // frame with its timestamp on the same clock. With the switch off this is
    // one cached null pointer check and reads no extra clock.
    audio::AvSyncLiveRecorder* av_sync_recorder =
        live_av_sync_recorder_ != nullptr ? live_av_sync_recorder_
                                          : audio::AvSyncLiveRecorder::FromEnvironment();
    if (av_sync_recorder != nullptr) {
        av_sync_recorder->RecordFrame(now, closed_frames_, presented);
    }
    if (FrameLogWriter* log = FrameLogWriter::FromEnvironment()) {
        // `latency` is the frame after its slot opened; the wait between the
        // previous present's end and this slot is the rest of the period. The
        // timeout flag is the pacer's own per-frame `timed_out`: the caller
        // passes it for a present or fence wait that hit its bound, and the
        // shim passes it for a refused present too. The pacing target is the
        // effective interval the frame was held to (the fixed interval, or the
        // limiter's chosen one), which is 0 while the frame was unpaced.
        const int64_t interval_us = std::max<int64_t>(0, LastIntervalUs());
        FrameLogSample sample{};
        sample.frame = closed_frames_;
        sample.cpu_us = latency;
        sample.gpu_wait_us = has_previous_end_ && slot_us_ > previous_end_us_
                                 ? static_cast<uint64_t>(slot_us_ - previous_end_us_)
                                 : 0;
        sample.pacing_target_us =
            static_cast<uint32_t>(std::min<int64_t>(interval_us, UINT32_MAX));
        sample.present_mode = telemetry_.last_path == PacingPath::HardwareVblank
                                  ? FramePresentMode::HardwareVblank
                                  : telemetry_.last_path == PacingPath::SoftwareTimer
                                        ? FramePresentMode::SoftwareTimer
                                        : FramePresentMode::Unpaced;
        sample.dropped = !presented;
        sample.timeout = timed_out;
        // Issue #757: the optional per-frame GPU execution time, resolved from
        // the bounded timestamp pair the frame opened in BeginFrame. Absent
        // when the switch is off, the tick source is not installed or the pair
        // refused; the frame period above is never redefined by it.
        sample.gpu_us = SampleGpuEnd();
        log->Record(sample);
    }
    // Issue #1000: the lock-free 64-frame CPU flight recorder. The frame gap is
    // the period since the previous closed frame and the pre-submit gap is the
    // frame's own post-slot work this schedule already timed. With the switch
    // off this is one relaxed atomic load and a return.
    {
        const uint64_t frame_gap_us = has_previous_end_ && now > previous_end_us_
                                          ? static_cast<uint64_t>(now - previous_end_us_)
                                          : 0;
        CpuFlightNoteFrame(closed_frames_, frame_gap_us, latency);
    }
    previous_end_us_ = now;
    has_previous_end_ = true;
    ++closed_frames_;
    telemetry_.present_latency_us_last = latency;
    telemetry_.present_latency_us_total += latency;
    telemetry_.present_latency_us_max = std::max(telemetry_.present_latency_us_max, latency);
    if (presented) {
        ++telemetry_.frames_presented;
    } else {
        ++telemetry_.frames_refused;
    }
    // Issue #618: the closed frame feeds the run evidence accumulator's sliding
    // presented-fps window on the clock this schedule already reads. With the
    // evidence switch unset no session exists and nothing is recorded.
    if (RunEvidenceSession* session = RunEvidenceSession::FromEnvironment()) {
        session->OnPresent(now, presented);
    }
}

PacingTelemetry PresentPacer::Snapshot() const { return telemetry_; }

void PresentPacer::Reset() {
    const PacingConfig config = config_;
    Configure(config);
}

}  // namespace blackwall::gpu
