// M1: frame time measurement - the clock, the statistics and the recorder.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "blackwall/bench/benchmark.h"
#include "sx_check.h"

#include <cmath>
#include <string>
#include <vector>

namespace {

using blackwall::StatusCode;
using blackwall::bench::ComputeFrameTimeReport;
using blackwall::bench::FrameTimeRecorder;
using blackwall::bench::FrameTimeReport;
using blackwall::bench::NowNs;

bool Near(double actual, double expected, double tolerance) {
    return std::fabs(actual - expected) <= tolerance;
}

// 1 to 100 milliseconds: every percentile has a value a reader can check by
// counting, which is the point of pinning the nearest-rank rule.
std::vector<double> OneToOneHundredMs() {
    std::vector<double> samples;
    for (int value = 1; value <= 100; ++value) {
        samples.push_back(static_cast<double>(value));
    }
    return samples;
}

void TestEmptySampleSet() {
    const FrameTimeReport report = ComputeFrameTimeReport({});
    SX_REQUIRE(report.frames == 0);
    SX_REQUIRE(report.mean_ms == 0.0);
    SX_REQUIRE(report.min_ms == 0.0);
    SX_REQUIRE(report.max_ms == 0.0);
    SX_REQUIRE(report.p95_ms == 0.0);
    SX_REQUIRE(report.fps == 0.0);
    SX_REQUIRE(report.stddev_ms == 0.0);
}

void TestKnownSampleSet() {
    const FrameTimeReport report = ComputeFrameTimeReport(OneToOneHundredMs());
    SX_REQUIRE(report.frames == 100);
    SX_REQUIRE(Near(report.mean_ms, 50.5, 1e-9));
    SX_REQUIRE(Near(report.total_ms, 5050.0, 1e-9));
    SX_REQUIRE(Near(report.min_ms, 1.0, 1e-9));
    SX_REQUIRE(Near(report.max_ms, 100.0, 1e-9));
    // Nearest rank over 100 samples: the 50th, 95th and 99th smallest.
    SX_REQUIRE(Near(report.p50_ms, 50.0, 1e-9));
    SX_REQUIRE(Near(report.p95_ms, 95.0, 1e-9));
    SX_REQUIRE(Near(report.p99_ms, 99.0, 1e-9));
    SX_REQUIRE(Near(report.fps, 1000.0 / 50.5, 1e-9));
    // The population standard deviation of 1..100 is sqrt((n^2 - 1) / 12).
    SX_REQUIRE(Near(report.stddev_ms, std::sqrt((100.0 * 100.0 - 1.0) / 12.0), 1e-9));
}

void TestOrderDoesNotMatter() {
    std::vector<double> samples = OneToOneHundredMs();
    std::vector<double> reversed(samples.rbegin(), samples.rend());
    const FrameTimeReport forward = ComputeFrameTimeReport(samples);
    const FrameTimeReport backward = ComputeFrameTimeReport(reversed);
    SX_REQUIRE(Near(forward.p95_ms, backward.p95_ms, 1e-9));
    SX_REQUIRE(Near(forward.mean_ms, backward.mean_ms, 1e-9));
    SX_REQUIRE(Near(forward.stddev_ms, backward.stddev_ms, 1e-9));
}

void TestRecorderTimestamps() {
    FrameTimeRecorder recorder;
    SX_REQUIRE(recorder.RecordFrame(1'000'000'000ull, 1'016'666'667ull).ok());
    SX_REQUIRE(recorder.RecordFrame(1'016'666'667ull, 1'033'333'334ull).ok());
    SX_REQUIRE(recorder.FrameCount() == 2);

    const FrameTimeReport report = recorder.Report();
    SX_REQUIRE(report.frames == 2);
    SX_REQUIRE(Near(report.mean_ms, 16.666667, 1e-6));
    SX_REQUIRE(Near(report.fps, 60.0, 1e-3));

    recorder.Reset();
    SX_REQUIRE(recorder.FrameCount() == 0);
    SX_REQUIRE(recorder.Report().frames == 0);
}

void TestRecorderRefusals() {
    FrameTimeRecorder recorder;
    // A clock that ran backwards is not a duration.
    const blackwall::Status backwards = recorder.RecordFrame(2'000'000'000ull, 1'999'999'999ull);
    SX_REQUIRE(!backwards.ok());
    SX_REQUIRE(backwards.code == StatusCode::InvalidArgument);
    SX_REQUIRE(recorder.FrameCount() == 0);

    SX_REQUIRE(!recorder.RecordFrameMs(-1.0).ok());
    SX_REQUIRE(!recorder.RecordFrameMs(std::nan("")).ok());
    SX_REQUIRE(!recorder.RecordFrameMs(HUGE_VAL).ok());
    SX_REQUIRE(recorder.FrameCount() == 0);

    // A zero-length frame is a reading, not an error: it says the loop did no
    // measurable work between the two boundaries.
    SX_REQUIRE(recorder.RecordFrameMs(0.0).ok());
    SX_REQUIRE(recorder.FrameCount() == 1);
}

void TestClockIsMonotonic() {
    const uint64_t first = NowNs();
    const uint64_t second = NowNs();
    SX_REQUIRE(second >= first);
}

void TestArmNames() {
    SX_REQUIRE(std::string(blackwall::bench::ArmName(blackwall::bench::Arm::FrameLoop)) == "frame-loop");
    SX_REQUIRE(std::string(blackwall::bench::ArmName(blackwall::bench::Arm::R1Rung2VsRung3)) ==
               "r1-rung2-vs-rung3");
    SX_REQUIRE(std::string(blackwall::bench::ArmName(blackwall::bench::Arm::R2Rung3Faults)) ==
               "r2-rung3-faults");
    SX_REQUIRE(std::string(blackwall::bench::ArmName(blackwall::bench::Arm::R3RowmajorSample)) ==
               "r3-rowmajor-sample");
}

}  // namespace

int main() {
    TestEmptySampleSet();
    TestKnownSampleSet();
    TestOrderDoesNotMatter();
    TestRecorderTimestamps();
    TestRecorderRefusals();
    TestClockIsMonotonic();
    TestArmNames();
    std::printf("test_bench_frame_time: all checks passed\n");
    return 0;
}
