// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Adaptive audio rate-stretching (stage F61, issue #207).
//
// A title produces audio on its own clock and the output device consumes it on
// the host's. The two clocks differ by tens of parts per million, and a mixer
// that consumes at exactly the nominal rate therefore drifts: the device queue
// fills when the title's clock is fast and drains to an underrun when it is
// slow, which is heard as a crackle every few minutes.
//
// The fix is to let the consumer's rate wander a little. The console's own
// output engine resamples its output by up to about +/-5000 ppm (0.5%) to hold
// a steady queue depth, which is far below what an ear can hear as pitch
// error (a semitone is 60000 ppm) and enough to absorb every real clock
// difference. This is the same controller for Blackwall's output path: it
// measures the queue latency once per mixing period, and answers the ratio the
// consumer should run at this period so the queue settles at its target.
//
// The control law is a proportional-integral controller on the queue latency
// error, in milliseconds:
//
//   ratio = 1 + clamp(kp * e + ki * integral(e), +/- kMaxRateStretchPpm)
//
// The proportional term moves the queue toward the target (a surplus is
// drained by playing faster), and the integral term removes the offset a
// constant clock difference would otherwise leave: with proportional control
// alone a title clock that is permanently 1000 ppm fast leaves the queue
// sitting above the target by exactly the amount the proportional term needs
// to hold the compensating ratio. The integral winds that compensation in over
// a few seconds and the queue settles on the target.
//
// Everything is deterministic and free of host time: a test drives the same
// measurement/reply cycle with synthetic latencies, which is how the
// convergence behaviour is verified (tests/test_rate_stretcher.cpp).

#include <algorithm>

namespace blackwall::audio {

// The stretch ceiling, in parts per million of the nominal rate. Half a
// percent: the most the console's own output path allows itself, and roughly
// the largest correction that stays inaudible.
inline constexpr double kMaxRateStretchPpm = 5000.0;

// A ±5000 ppm ratio band, as multipliers.
inline constexpr double kMinStretchRatio = 1.0 - kMaxRateStretchPpm * 1e-6;
inline constexpr double kMaxStretchRatio = 1.0 + kMaxRateStretchPpm * 1e-6;

// Clamps a ratio to the ±5000 ppm band the output path is allowed.
inline double ClampStretchRatio(double ratio) noexcept {
    return std::clamp(ratio, kMinStretchRatio, kMaxStretchRatio);
}

class RateStretcher {
public:
    // Re-arms the controller. `sample_rate` is the output rate the queue is
    // measured at, `target_latency_ms` the queue depth to hold (~20 ms on the
    // console's output path) and `period_ms` the mixing period between
    // measurements (10 ms, the console engine's quantum).
    void Reset(double sample_rate, double target_latency_ms = 20.0,
               double period_ms = 10.0) noexcept {
        sample_rate_ = sample_rate > 0.0 ? sample_rate : 48000.0;
        target_latency_ms_ = target_latency_ms > 0.0 ? target_latency_ms : 20.0;
        period_ms_ = period_ms > 0.0 ? period_ms : 10.0;
        integral_ = 0.0;
        ratio_ = 1.0;
        primed_ = false;
    }

    // One measurement/reply cycle: `latency_ms` is the queue depth just
    // measured, the answer is the ratio to consume at until the next
    // measurement. The first call after a Reset only primes the controller (a
    // freshly started stream has no history to correct against) and answers
    // the nominal rate.
    double OnQueueLatency(double latency_ms) noexcept {
        if (!primed_) {
            primed_ = true;
            ratio_ = 1.0;
            return ratio_;
        }
        // The error the controller works on: positive when the queue holds
        // more than the target, which asks for a faster consumption.
        const double error_ms = latency_ms - target_latency_ms_;

        // Proportional: an error of kReactMs milliseconds asks for the full
        // ±5000 ppm, so a 20 ms surplus takes about a second of correction at
        // the cap and small errors move the rate by a few hundred ppm.
        const double p_term = error_ms / kReactMs;

        // Integral: the running average of the error, wound in over a window
        // of kIntegralMs milliseconds of accumulated error. A constant
        // 1000 ppm clock difference holds a 1 ms-scale error, and the integral
        // reaches a 1000 ppm ratio offset after about four seconds of it.
        integral_ += error_ms * (period_ms_ / kIntegralMs);
        // Anti-windup: the integral may never ask for more than the band the
        // proportional term leaves, so a long stall does not store seconds of
        // correction the next measurement would then spend at once.
        integral_ = std::clamp(integral_, -kMaxRateStretchPpm * 1e-6, kMaxRateStretchPpm * 1e-6);

        ratio_ = ClampStretchRatio(1.0 + p_term + integral_);
        return ratio_;
    }

    // The ratio the last measurement answered.
    double CurrentRatio() const noexcept { return ratio_; }

    // The accumulated integral term, for diagnostics and tests.
    double IntegralTerm() const noexcept { return integral_; }

    double target_latency_ms() const noexcept { return target_latency_ms_; }
    double period_ms() const noexcept { return period_ms_; }

    // The queue depth the controller was told to hold, as a frame count at the
    // configured sample rate.
    double target_latency_frames() const noexcept {
        return target_latency_ms_ * sample_rate_ / 1000.0;
    }

private:
    // The error that asks for the full correction band.
    static constexpr double kReactMs = 40.0;
    // The error-time product that asks for the full correction band, in
    // milliseconds of error accumulated over milliseconds of run time.
    static constexpr double kIntegralMs = 4000.0;

    double sample_rate_ = 48000.0;
    double target_latency_ms_ = 20.0;
    double period_ms_ = 10.0;
    double integral_ = 0.0;
    double ratio_ = 1.0;
    bool primed_ = false;
};

}  // namespace blackwall::audio
