// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F61 (issue #207): the adaptive audio rate-stretching controller.
//
// The controller is driven here exactly as the output path drives it, one
// measurement per mixing period, over a simulated queue: a title produces
// frames at its own clock and the device consumes at the nominal rate times
// the ratio the controller answered. The clock difference between the two is
// the drift under test. Convergence means the queue settles on the ~20 ms
// target and stays there, without leaving the +/-5000 ppm band and without an
// underrun.
//
// One property of ppm-scale stretching is worth stating, because the tests are
// built around it: the correction band is half a percent, so it evens out
// clock drift and absorbs small surges, but it cannot drain a large surplus
// quickly - a one-second surplus takes hundreds of seconds at the cap. Large
// surges are the title's own doing and are not this controller's job; the
// tests therefore disturb the queue by the scale the mechanism acts on
// (tens of milliseconds), which is also the scale a mixer period lives in.

#include "blackwall/audio/rate_stretcher.h"

#include "sx_check.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {

using blackwall::audio::ClampStretchRatio;
using blackwall::audio::kMaxRateStretchPpm;
using blackwall::audio::kMaxStretchRatio;
using blackwall::audio::kMinStretchRatio;
using blackwall::audio::RateStretcher;

constexpr double kRate = 48000.0;   // frames per second, both clocks' nominal
constexpr double kPeriodMs = 10.0;  // the mixing period
constexpr double kTargetMs = 20.0;  // the queue depth to hold
constexpr double kTargetFrames = kRate * kTargetMs / 1000.0;

// One simulated run. The title produces at the nominal rate shifted by the
// drift (its own clock, in parts per million), the device consumes at the
// nominal rate times the ratio the controller answers each period (the host's
// clock). `start_frames` seeds the queue. Answers the final queue latency in
// milliseconds, the worst queue depth seen, and whether the queue ran dry.
struct SimResult {
    double final_latency_ms = 0.0;
    double min_latency_ms = 0.0;
    double max_latency_ms = 0.0;
    bool underran = false;
};

template <typename DriftFn>
SimResult Simulate(DriftFn&& drift_of_period, double start_frames, int periods) {
    RateStretcher s;
    s.Reset(kRate, kTargetMs, kPeriodMs);
    SimResult out;
    double queue = start_frames;
    for (int i = 0; i < periods; ++i) {
        const double latency_ms = queue / kRate * 1000.0;
        const double ratio = s.OnQueueLatency(latency_ms);
        SX_REQUIRE(ratio >= kMinStretchRatio - 1e-12);
        SX_REQUIRE(ratio <= kMaxStretchRatio + 1e-12);
        // Production: the title's clock. Consumption: the device's clock at
        // the stretched ratio.
        queue += kRate * (1.0 + drift_of_period(i) * 1e-6) * (kPeriodMs / 1000.0);
        queue -= kRate * ratio * (kPeriodMs / 1000.0);
        if (queue < 0.0) {
            out.underran = true;
            queue = 0.0;
        }
        out.min_latency_ms = i == 0 ? queue / kRate * 1000.0
                                    : std::min(out.min_latency_ms, queue / kRate * 1000.0);
        out.max_latency_ms = std::max(out.max_latency_ms, queue / kRate * 1000.0);
    }
    out.final_latency_ms = queue / kRate * 1000.0;
    return out;
}

SimResult SimulateConstant(double drift_ppm, double start_frames, int periods) {
    return Simulate([drift_ppm](int) { return drift_ppm; }, start_frames, periods);
}

void TestClampAndBand() {
    SX_REQUIRE(ClampStretchRatio(1.0) == 1.0);
    SX_REQUIRE(ClampStretchRatio(0.5) == kMinStretchRatio);
    SX_REQUIRE(ClampStretchRatio(2.0) == kMaxStretchRatio);
    // The band width is a compile-time fact; a run-time check on it would be
    // a constant condition, which the warning policy refuses.
    static_assert(kMaxStretchRatio == 1.0 + kMaxRateStretchPpm * 1e-6);
    static_assert(kMinStretchRatio == 1.0 - kMaxRateStretchPpm * 1e-6);
    static_assert(kMaxRateStretchPpm == 5000.0);

    RateStretcher s;
    s.Reset(kRate, kTargetMs, kPeriodMs);
    s.OnQueueLatency(kTargetMs);  // prime
    // A queue several seconds deep, and an empty queue, both pin at the band
    // edge: the controller never asks for more than half a percent.
    SX_REQUIRE(s.OnQueueLatency(5000.0) == kMaxStretchRatio);
    SX_REQUIRE(s.OnQueueLatency(0.0) == kMinStretchRatio);
}

void TestPrimeAndReset() {
    RateStretcher s;
    s.Reset(kRate);
    SX_REQUIRE(s.target_latency_ms() == 20.0);
    SX_REQUIRE(s.period_ms() == 10.0);
    SX_REQUIRE(s.target_latency_frames() == 960.0);
    // The first measurement only primes: the nominal rate comes back.
    SX_REQUIRE(s.OnQueueLatency(100.0) == 1.0);
    // The second acts on the error it just saw.
    SX_REQUIRE(s.OnQueueLatency(100.0) == kMaxStretchRatio);
    // A reset returns to the nominal rate and forgets the integral.
    s.Reset(kRate);
    SX_REQUIRE(s.IntegralTerm() == 0.0);
    SX_REQUIRE(s.CurrentRatio() == 1.0);
    SX_REQUIRE(s.OnQueueLatency(100.0) == 1.0);
}

void TestHoldsTargetUnderDrift() {
    // The steady state the mechanism exists for: the queue sits on the target
    // and a clock difference between the title and the device does not move
    // it. Every constant drift the band can hold must settle within half a
    // millisecond of the target and stay off the underrun edge.
    const double drifts[] = {-2000.0, -1000.0, -500.0, 0.0, 500.0, 1000.0, 2000.0, 4000.0};
    for (double drift : drifts) {
        const SimResult r = SimulateConstant(drift, kTargetFrames, 3000);
        SX_REQUIRE(!r.underran);
        SX_REQUIRE(std::fabs(r.final_latency_ms - kTargetMs) <= 0.5);
        // The hold must not have needed to leave the band's neighbourhood:
        // the queue never fell more than a period under the target.
        SX_REQUIRE(r.min_latency_ms >= kTargetMs - kPeriodMs);
    }
}

void TestRecoversFromSurge() {
    // A title that queues one extra mixing period (10 ms) ahead: the
    // controller drains the surplus at the stretch cap and settles back on
    // the target, in seconds, not minutes, and never drains past it into an
    // underrun.
    const SimResult r = SimulateConstant(0.0, kTargetFrames + kRate * kPeriodMs / 1000.0, 2500);
    SX_REQUIRE(!r.underran);
    SX_REQUIRE(std::fabs(r.final_latency_ms - kTargetMs) <= 0.5);
    SX_REQUIRE(r.max_latency_ms <= kTargetMs + kPeriodMs + 1e-9);
}

void TestRecoversFromDeficit() {
    // The mirror case: the queue drops one mixing period under the target
    // (a device hiccup ate 10 ms). The controller slows consumption until the
    // title's own production refills it, then holds the target again.
    const SimResult r = SimulateConstant(0.0, kTargetFrames - kRate * kPeriodMs / 1000.0, 2500);
    SX_REQUIRE(!r.underran);
    SX_REQUIRE(std::fabs(r.final_latency_ms - kTargetMs) <= 0.5);
}

void TestWanderingDrift() {
    // A clock error that wanders rather than sitting at a constant, the shape
    // a temperature-dependent crystal gives: no constant ratio is right for
    // long, and the queue still stays near the target.
    const SimResult r = Simulate([](int i) { return 1500.0 * std::sin(i * 0.01); },
                                 kTargetFrames, 6000);
    SX_REQUIRE(!r.underran);
    SX_REQUIRE(r.max_latency_ms - kTargetMs <= 2.0);
    SX_REQUIRE(kTargetMs - r.min_latency_ms <= 2.0);
}

void TestDeterminism() {
    // The same measurement sequence answers the same ratios: the controller
    // holds no state the simulation does not know about.
    RateStretcher a;
    RateStretcher b;
    a.Reset(kRate);
    b.Reset(kRate);
    const double inputs[] = {0.0, 5.0, 20.0, 44.0, 21.0, 19.0, 3.0, 20.0, 20.0, 20.0};
    for (double in : inputs) {
        SX_REQUIRE(a.OnQueueLatency(in) == b.OnQueueLatency(in));
    }
}

}  // namespace

int main() {
    TestClampAndBand();
    TestPrimeAndReset();
    TestHoldsTargetUnderDrift();
    TestRecoversFromSurge();
    TestRecoversFromDeficit();
    TestWanderingDrift();
    TestDeterminism();
    std::puts("test_rate_stretcher: all checks passed");
    return 0;
}
