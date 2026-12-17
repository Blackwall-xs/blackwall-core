// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// F21: the frame schedule behind PresentX.
//
// A present is paced to a slot. The slots are an absolute grid: the schedule
// anchors one origin to the high-resolution monotonic clock at the first frame
// and holds frame k to `origin + k * interval`, where the interval is what the
// title asked for with SetFrameIntervalX, or the display's own refresh period
// when hardware VSync is what holds the frame. Because the slots come from the
// origin and the interval alone, a frame that runs long never moves the grid:
// the slots it displaces are counted as misses and the next present waits for
// the next slot on the same grid, so a run's average rate stays the rate the
// title asked for over minutes instead of sliding below it the way a schedule
// that re-bases on every long frame does. What the pacer also adds over a plain
// sleep is the bookkeeping a run is judged by - the frames presented, the waits
// that were handed to the output, the frames that missed their slot, and how
// long a present took past its slot - and a schedule that never bursts to catch
// up.
//
// The last stretch of a timer wait is busy-spun on the clock itself: a wait
// lands within a scheduler tick of its deadline, and a spin over the final
// `spin_margin_us` (1.5 ms by default) removes that overshoot. The clock, the
// timer wait, the spin wait and the vblank wait are injected, so the whole
// schedule is exercised by a test with no device, no window and no sleep. The
// shim installs the console's present target and its high-resolution timer when
// it makes a swap chain for a title (src/shims/d3d12_xs_shim.cpp).

#ifndef BLACKWALL_GPU_PRESENT_PACING_H
#define BLACKWALL_GPU_PRESENT_PACING_H

#include <cstdint>
#include <functional>

namespace blackwall::gpu {

// How a frame reached its slot.
enum class PacingPath : uint8_t {
    Unpaced = 0,         // no interval: the present is not held back
    SoftwareTimer = 1,   // the runner's own timer held the frame to its slot
    HardwareVblank = 2,  // the display's vblank (IDXGIOutput::WaitForVBlank) held it
};

// What the pacer holds. `interval_us` of zero leaves the frames unpaced, which is
// what a title that never asked for an interval gets.
struct PacingConfig {
    uint32_t interval_us = 0;
    uint32_t refresh_hz = 0;            // the output's own rate, 0 when unknown
    uint32_t max_latency_intervals = 1; // SetFrameIntervalX's `period`
    bool hardware_vblank = false;       // a present target that answers WaitForVBlank
    // The tail of a timer wait that is busy-spun on the clock instead of slept:
    // a waitable timer lands within a scheduler tick of its deadline, and the
    // spin removes that overshoot. Zero waits whole deadlines on the timer.
    uint32_t spin_margin_us = 1500;
};

// The numbers a run reports. `missed_frames` counts slots that went by before the
// present began; `late_frames` counts frames that began after their slot but
// before half an interval had passed (a jitter, not a miss).
struct PacingTelemetry {
    uint64_t frames_presented = 0;
    uint64_t frames_refused = 0;   // the host refused the present
    uint64_t vblank_waits = 0;
    uint64_t vblank_failures = 0;  // the output stopped answering WaitForVBlank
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
};

// The average present latency, or 0 when nothing was presented.
uint64_t AveragePresentLatencyUs(const PacingTelemetry& telemetry);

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

    PresentPacer();

    // Takes the frame interval, the period and the target. The telemetry is
    // cleared, because the numbers belong to the schedule they were taken under.
    void Configure(const PacingConfig& config);
    const PacingConfig& Config() const { return config_; }

    void SetClock(ClockFn clock);
    void SetTimerWait(WaitFn wait);
    void SetSpinWait(WaitFn wait);
    void SetVblankWait(VblankFn wait);

    // Blocks until this frame's slot. Answers the path the frame took.
    PacingPath BeginFrame();

    // Records the frame against the slot BeginFrame held: its latency past the
    // slot, and whether the host took the present.
    void EndFrame(bool presented);

    PacingTelemetry Snapshot() const;
    void Reset();

    // The tick the schedule's slots are measured from, in clock microseconds:
    // frame k is held to `OriginUs() + k * interval`, so the distance between
    // any two slots is a whole number of intervals no matter how many frames
    // ran late.
    int64_t OriginUs() const { return origin_us_; }
    // The slot the last BeginFrame held, in clock microseconds.
    int64_t LastSlotUs() const { return slot_us_; }

private:
    int64_t NowUs() const;
    void SleepTo(int64_t deadline_us);

    PacingConfig config_{};
    ClockFn clock_;
    WaitFn timer_wait_;
    WaitFn spin_wait_;
    VblankFn vblank_wait_;
    // A target that refused WaitForVBlank once is not asked again: a lost output
    // does not turn every later frame into a failed call.
    bool vblank_available_ = false;
    // False until the first slot is taken, so the first frame is not a miss.
    bool started_ = false;
    // The absolute grid: every slot is `origin_us_ + k * interval` for the
    // frame index k, and a late frame advances k past the slots it missed
    // without ever moving the origin. `frame_index_` is the index of the next
    // slot a frame will be held to.
    int64_t origin_us_ = 0;
    uint64_t frame_index_ = 0;
    int64_t slot_us_ = 0;
    int64_t next_slot_us_ = 0;
    PacingTelemetry telemetry_{};
    // The frame log (docs/FRAME_LOG.md) of issue #529: the end of the previous
    // present is where this frame's wait begins, and the slots that elapsed
    // before this frame began are its timeout flag. `EndFrame` appends one
    // record when `BLACKWALL_FRAME_LOG=1`; with the switch off nothing is
    // written and none of these fields is read.
    int64_t previous_end_us_ = 0;
    bool has_previous_end_ = false;
    uint64_t skipped_slots_ = 0;
};

}  // namespace blackwall::gpu

#endif  // BLACKWALL_GPU_PRESENT_PACING_H
