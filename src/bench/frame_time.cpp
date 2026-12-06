// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M1: frame time, the clock the harness reads, and the arms a measurement can
// belong to.

#include "blackwall/bench/benchmark.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include "statistics.h"

namespace blackwall::bench {
namespace {

// The population standard deviation about `mean`.
double Deviation(const std::vector<double>& samples, double mean) {
    if (samples.empty()) {
        return 0.0;
    }
    double sum = 0.0;
    for (const double sample : samples) {
        const double delta = sample - mean;
        sum += delta * delta;
    }
    return std::sqrt(sum / static_cast<double>(samples.size()));
}

}  // namespace

uint64_t NowNs() noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

const char* ArmName(Arm arm) noexcept {
    switch (arm) {
        case Arm::FrameLoop: return "frame-loop";
        case Arm::R1Rung2VsRung3: return "r1-rung2-vs-rung3";
        case Arm::R2Rung3Faults: return "r2-rung3-faults";
        case Arm::R3RowmajorSample: return "r3-rowmajor-sample";
        default: return "frame-loop";
    }
}

FrameTimeReport ComputeFrameTimeReport(std::vector<double> frame_ms) {
    FrameTimeReport report{};
    report.frames = static_cast<uint64_t>(frame_ms.size());
    if (frame_ms.empty()) {
        return report;
    }

    double total = 0.0;
    for (const double sample : frame_ms) {
        total += sample;
    }
    report.total_ms = total;
    report.mean_ms = total / static_cast<double>(frame_ms.size());
    report.fps = report.mean_ms > 0.0 ? 1000.0 / report.mean_ms : 0.0;
    report.stddev_ms = Deviation(frame_ms, report.mean_ms);

    std::sort(frame_ms.begin(), frame_ms.end());
    report.min_ms = frame_ms.front();
    report.max_ms = frame_ms.back();
    report.p50_ms = detail::NearestRank(frame_ms, 0.50);
    report.p95_ms = detail::NearestRank(frame_ms, 0.95);
    report.p99_ms = detail::NearestRank(frame_ms, 0.99);
    return report;
}

Status FrameTimeRecorder::RecordFrame(uint64_t start_ns, uint64_t end_ns) {
    if (end_ns < start_ns) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The frame's end timestamp is earlier than its start");
    }
    const double ns = static_cast<double>(end_ns - start_ns);
    frame_ms_.push_back(ns / 1'000'000.0);
    return Status::Ok();
}

Status FrameTimeRecorder::RecordFrameMs(double frame_ms) {
    if (!std::isfinite(frame_ms) || frame_ms < 0.0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A frame interval must be a finite number of milliseconds");
    }
    frame_ms_.push_back(frame_ms);
    return Status::Ok();
}

}  // namespace blackwall::bench
