// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// F21: the frame schedule behind PresentX.
//
// A present is paced to a slot. Frame 0 anchors the schedule and each frame
// k is held to the previous target plus the effective interval, so a wake-up
// that lands a little past its target does not accumulate into a slow drift.
// A late frame that is past the stall threshold rebases the schedule at the
// current tick: the next frame is a whole interval later and there is no
// catch-up burst. The last stretch of a timer wait is busy-spun on the clock
// itself: a wait lands within a scheduler tick of its deadline, and a spin
// over the final `spin_margin_us` (1.5 ms by default) removes that overshoot.
//
// The limiter mode shapes the interval. Smooth mode (the default when a cap is
// enabled) holds a frame only when it is faster than a fraction of the recent
// median frame time, so a slow or jittery frame is not held longer. Percentile
// mode adapts a rolling-window percentile with fast rise and slow, hysteretic
// fall. Even mode is the plain fixed-interval schedule. A frame whose Present
// or wait timed out is excluded from the pacing window. The clock, timer wait,
// spin wait and vblank wait are injected, so the schedule is tested with no
// device and no sleep.
//
// Issue #851: the hardware vblank wait is given a deadline. The pacer runs the
// injected vblank hook on a small pacer-owned waiter and joins it with a
// bounded wait (`PacingConfig::vblank_timeout_us`, two frame intervals when
// zero); a display that does not answer inside the bound is
// counted as a vblank timeout and the frame is held on the runner's timer
// instead. A scheduled frame event is delivered by one pacer-owned timer, armed
// at the frame origin and signalling the event at origin plus offset, so the
// event reaches a worker or audio thread waiting on it even while the title
// thread is busy and without the frame-event wait call holding the frame. The
// pending event queue holds one slot: a new origin replaces the previous
// deadline and handle.

#ifndef BLACKWALL_GPU_PRESENT_PACING_H
#define BLACKWALL_GPU_PRESENT_PACING_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include "blackwall/gpu/pass_profiler.h"

namespace blackwall::audio {
class AvSyncLiveRecorder;
}

namespace blackwall::gpu {

// How a frame reached its slot.
enum class PacingPath : uint8_t {
    Unpaced = 0,         // no interval: the present is not held back
    SoftwareTimer = 1,   // the runner's own timer held the frame to its slot
    HardwareVblank = 2,  // the display's vblank (IDXGIOutput::WaitForVBlank) held it
};

// How the effective interval is chosen when a cap is enabled.
enum class PacingMode : uint8_t {
    Smooth = 0,      // even pacing, holding only fast frames relative to the recent median
    Even = 1,        // plain even frame-start pacing on the asked interval
    Percentile = 2,  // rolling-window percentile limiter with hysteresis
};

// What a finite frame-event wait did. A timeout leaves the schedule and the
// token stream untouched, so the next call still sees the same slot.
enum class FrameWaitResult : uint8_t {
    SlotOpened = 0,
    TimedOut = 1,
};

// Issue #762: what ScheduleFrameEventX registered for the frame origin. The
// pacer signals the handle offset microseconds after the origin slot opens.
struct FrameEventConfig {
    uint32_t event_kind = 0;   // D3D12XBOX_FRAME_EVENT_ORIGIN / VSYNC
    uint32_t flags = 0;
    uint64_t offset_us = 0;
    uintptr_t event_handle = 0;
    bool armed = false;
};

// What the pacer holds. `interval_us` of zero leaves the frames unpaced, which is
// what a title that never asked for an interval gets, unless a fixed interval is
// selected by the switch.
struct PacingConfig {
    uint32_t interval_us = 0;
    uint32_t refresh_hz = 0;            // the output's own rate, 0 when unknown
    uint32_t max_latency_intervals = 1; // SetFrameIntervalX's `period`
    uint32_t interval_flags = 0;        // SetFrameIntervalX's `flags`
    bool hardware_vblank = false;       // a present target that answers WaitForVBlank
    // The tail of a timer wait that is busy-spun on the clock instead of slept:
    // a waitable timer lands within a scheduler tick of its deadline, and the
    // spin removes that overshoot. Zero waits whole deadlines on the timer.
    uint32_t spin_margin_us = 1500;
    PacingMode mode = PacingMode::Smooth;
    // Non-zero selects a fixed-fps interval independent of the title's own.
    uint32_t fixed_interval_us = 0;
    // Percent of the recent median below which smooth mode holds a frame.
    uint32_t smooth_floor_pct = 92;
    // Rolling window size, percentile and headroom for percentile mode.
    uint32_t window_frames = 90;
    uint32_t percentile = 85;
    uint32_t percentile_headroom_pct = 103;
    // Percent faster that a candidate must be before the target falls.
    uint32_t hysteresis_pct = 5;
    // Frame-rate bounds applied to the chosen interval. Zero disables a bound.
    uint32_t min_fps = 15;
    uint32_t max_fps = 0;
    // Lateness past the target that counts as a real stall and rebases the grid.
    uint32_t stall_rebase_us = 2000;
    // Issue #851: the deadline a hardware vblank wait is given, in
    // microseconds. Zero derives the bound as two frame intervals (one refresh
    // period plus scheduling headroom, so a healthy display always answers),
    // so a display that stops answering cannot hold the frame thread without a
    // bound; a positive value is capped at one second.
    uint32_t vblank_timeout_us = 0;
};

// The numbers a run reports. `missed_frames` counts slots that went by before the
// present began; `late_frames` counts frames that began after their slot but
// before half an interval had passed (a jitter, not a miss).
struct PacingTelemetry {
    uint64_t frames_presented = 0;
    uint64_t frames_refused = 0;   // the host refused the present
    uint64_t vblank_waits = 0;
    uint64_t vblank_failures = 0;  // the output stopped answering WaitForVBlank
    // Issue #851: the subset of the vblank failures that hit the wait deadline
    // and fell to the timer path.
    uint64_t vblank_timeouts = 0;
    uint64_t software_waits = 0;
    uint64_t missed_frames = 0;
    uint64_t late_frames = 0;
    uint64_t present_latency_us_last = 0;
    uint64_t present_latency_us_max = 0;
    uint64_t present_latency_us_total = 0;
    uint32_t pacing_budget_us = 0;
    uint32_t refresh_hz = 0;
    bool hardware_vblank = false;
    PacingPath last_path = PacingPath::Unpaced;
    uint64_t timed_out_frames = 0;  // excluded from the pacing window
    uint64_t rebase_count = 0;
};

// The average present latency, or 0 when nothing was presented.
uint64_t AveragePresentLatencyUs(const PacingTelemetry& telemetry);

// Issue #757: the class B switch BLACKWALL_FRAME_LOG_GPU_US arms the per-frame
// GPU tick path. Exact `1` arms it and anything else, absent or empty, leaves
// the pacer reading no tick and writing no gpu_us. Read once per process; the
// shim consults this same answer before it installs its live tick source, so
// the pacer and the source agree and an unarmed run allocates no query heap.
bool FrameGpuUsCaptureArmed();

class PresentPacer {
public:
    // Microseconds on a monotonic clock.
    using ClockFn = std::function<int64_t()>;
    // Blocks until the deadline (microseconds, same clock as ClockFn).
    using WaitFn = std::function<void(int64_t deadline_us)>;
    // Blocks until the next vblank. Answers false when the present target is
    // gone or refuses to wait, which is not fatal: the frame is paced by the
    // timer from then on.
    using VblankFn = std::function<bool()>;
    // Issue #757: one GPU timestamp reading and its queue frequency, injected
    // the way the clock is. Answers false when no tick is available, and the
    // frame carries no `gpu_us`. The present path reads no tick with the
    // BLACKWALL_FRAME_LOG_GPU_US switch off.
    using GpuTickFn = std::function<bool(passes::FrameGpuTicks* tick)>;
    // Issue #762: signals a scheduled frame event. In the shim this is SetEvent
    // on the handle the title passed to ScheduleFrameEventX; a device-free test
    // installs its own hook and reads the clock when it is called.
    using FrameEventSignalFn = std::function<void(uintptr_t event_handle)>;

    PresentPacer();
    // Issue #851: the pacer owns a frame-event timer thread and a bounded vblank
    // waiter. Both are stopped when the pacer dies; moving a pacer hands them
    // over, and a pacer is never copied.
    PresentPacer(PresentPacer&& other) noexcept;
    PresentPacer& operator=(PresentPacer&& other) noexcept;
    PresentPacer(const PresentPacer&) = delete;
    PresentPacer& operator=(const PresentPacer&) = delete;
    ~PresentPacer();

    // Takes the frame interval, the period and the target. The telemetry is
    // cleared, because the numbers belong to the schedule they were taken under.
    void Configure(const PacingConfig& config);
    const PacingConfig& Config() const { return config_; }

    void SetClock(ClockFn clock);
    void SetTimerWait(WaitFn wait);
    void SetSpinWait(WaitFn wait);
    void SetVblankWait(VblankFn wait);
    // Installs the per-frame GPU tick source. With no source, or with
    // BLACKWALL_FRAME_LOG_GPU_US off, `EndFrame` records no `gpu_us`.
    void SetGpuTicks(GpuTickFn ticks);
    // Issue #762: installs the hook that signals a scheduled frame event.
    void SetFrameEventSignal(FrameEventSignalFn signal);
    // Issue #619: installs a live audio and video sync recorder to feed from
    // EndFrame. When none is installed, EndFrame uses the process-wide
    // recorder FromEnvironment answers (nullptr with the switch off).
    void SetLiveAvSyncRecorder(audio::AvSyncLiveRecorder* recorder);

    // Blocks until this frame's slot. Answers the path the frame took.
    PacingPath BeginFrame();
    // Issue #762: the frame-event wait. `timeout_ms` is UINT32_MAX for an
    // infinite wait; a shorter wait that expires before the slot opens returns
    // TimedOut without touching the schedule, the telemetry or the event hook.
    FrameWaitResult BeginFrameWithTimeout(uint32_t timeout_ms,
                                          PacingPath* out_path = nullptr);

    // Issue #762: records the event handle, kind, offset and flags to signal at
    // each frame origin, delivered by the pacer's one frame-event timer at origin
    // plus offset (issue #851). The schedule stays armed until replaced.
    void ScheduleFrameEvent(uint32_t event_kind, uint64_t offset_us,
                            uintptr_t event_handle, uint32_t flags = 0);
    const FrameEventConfig& FrameEvent() const { return frame_event_; }

    // Records the frame against the slot BeginFrame held: its latency past the
    // slot, and whether the host took the present. A timed-out frame is counted
    // and its duration stays out of the pacing window.
    void EndFrame(bool presented, bool timed_out = false);

    PacingTelemetry Snapshot() const;
    void Reset();

    // The tick the schedule was anchored to, in clock microseconds. It moves
    // only when a real stall rebases the schedule or a vblank re-anchors it.
    int64_t OriginUs() const { return origin_us_; }
    // The slot the last BeginFrame held, in clock microseconds.
    int64_t LastSlotUs() const { return slot_us_; }
    // The interval chosen for the last paced frame, 0 while unpaced.
    int64_t LastIntervalUs() const { return last_interval_us_; }

private:
    static constexpr size_t kMaxWindowFrames = 256;

    // Issue #851: the pacer's one frame-event timer and its bounded vblank
    // waiter, both defined in src/gpu/present_pacing.cpp.
    struct FrameEventTimerState;
    class VblankWaiter;

    int64_t NowUs() const;
    void SleepTo(int64_t deadline_us);
    // Issue #851: arms the pacer-owned timer for `origin_us` plus the recorded
    // event offset instead of sleeping in the caller and signalling inline.
    void ArmScheduledFrameEvent(int64_t origin_us);
    // The deadline a vblank wait is given for a frame of `interval_us`.
    int64_t VblankTimeoutUs(int64_t interval_us) const;
    // Runs the injected vblank hook on the bounded waiter. Answers the hook's
    // answer, or false with `*timed_out` set when the deadline passed first.
    bool RunVblankWait(int64_t timeout_us, bool* timed_out);
    void StopRuntime();
    void SwapState(PresentPacer& other) noexcept;
    int64_t EffectiveAskedIntervalUs() const;
    void PushSample(uint32_t sample_us);
    uint32_t MedianSampleUs() const;
    uint32_t PercentileSampleUs(uint32_t pct) const;
    int64_t ChooseIntervalUs(int64_t asked_us);
    double ClampWanted(double want, double asked_us) const;
    // Issue #757: opens the frame's GPU timestamp pair on the begin tick and
    // resolves it on the end tick. Both are no-ops with the switch off or no
    // injected tick source.
    void SampleGpuBegin();
    std::optional<uint64_t> SampleGpuEnd();

    PacingConfig config_{};
    ClockFn clock_;
    WaitFn timer_wait_;
    WaitFn spin_wait_;
    VblankFn vblank_wait_;
    GpuTickFn gpu_ticks_;
    passes::FrameGpuTimestampPair gpu_pair_;
    FrameEventSignalFn frame_event_signal_;
    FrameEventConfig frame_event_{};
    // A target that refused WaitForVBlank once is not asked again: a lost output
    // does not turn every later frame into a failed call.
    bool vblank_available_ = false;
    // False until the first slot is taken, so the first frame is not a miss.
    bool started_ = false;
    int64_t origin_us_ = 0;
    int64_t slot_us_ = 0;
    int64_t next_target_us_ = 0;
    int64_t last_start_us_ = 0;
    int64_t last_interval_us_ = 0;
    double target_interval_us_ = 0.0;
    bool previous_timed_out_ = false;
    std::array<uint32_t, kMaxWindowFrames> window_{};
    size_t window_count_ = 0;
    size_t window_next_ = 0;
    PacingTelemetry telemetry_{};
    // The frame log (docs/FRAME_LOG.md) of issue #529: the end of the previous
    // present is where this frame's wait begins, and `closed_frames_` is the
    // record index, kept across `Configure` so one log stays ascending when the
    // shim reconfigures the schedule mid-run. `EndFrame` appends one record
    // when `BLACKWALL_FRAME_LOG=1`; with the switch off nothing is written and
    // no extra clock is read.
    int64_t previous_end_us_ = 0;
    bool has_previous_end_ = false;
    uint64_t closed_frames_ = 0;
    // Issue #619: the injected live audio and video sync recorder, or nullptr
    // to follow the process-wide one. One cached pointer check per EndFrame.
    audio::AvSyncLiveRecorder* live_av_sync_recorder_ = nullptr;
    // Issue #851: created lazily on the first scheduled frame event and the
    // first hardware vblank wait; both outlive a `Configure`.
    std::shared_ptr<FrameEventTimerState> frame_event_timer_;
    std::shared_ptr<VblankWaiter> vblank_waiter_;
};

}  // namespace blackwall::gpu

#endif  // BLACKWALL_GPU_PRESENT_PACING_H
