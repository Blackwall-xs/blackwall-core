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

const char* CacheModeName(CacheMode mode) noexcept {
    switch (mode) {
        case CacheMode::Cold: return "cold";
        case CacheMode::Warm: return "warm";
        default: return "warm";
    }
}

std::vector<Resolution> DefaultResolutionLadder() {
    // The canonical three rungs from the task: 720p, 1080p and 1440p, all
    // presented onto the one output resolution. Three is the floor M2 asks for
    // and the floor a report's ladder table is worth reading at.
    return {Resolution{1280, 720}, Resolution{1920, 1080}, Resolution{2560, 1440}};
}

bool operator==(const Resolution& left, const Resolution& right) noexcept {
    return left.width == right.width && left.height == right.height;
}

ArmRangeSpec ArmRange(Arm arm) noexcept {
    ArmRangeSpec spec{};
    switch (arm) {
        case Arm::R1Rung2VsRung3:
            // ADR 0004 R1: command buffers and data the GPU reads once.
            spec.range_class = XMemRangeClass::R1GpuReadOnce;
            spec.shape = XMemRangeShape::Buffer;
            spec.gpu_writes = false;
            break;
        case Arm::R2Rung3Faults:
            // ADR 0004 R2: a buffer the GPU writes and the CPU reads back.
            spec.range_class = XMemRangeClass::R2CpuAndGpu;
            spec.shape = XMemRangeShape::Buffer;
            spec.gpu_writes = true;
            break;
        case Arm::R3RowmajorSample:
            // ADR 0004 R3: one ROW_MAJOR sampled texture. The rung-3 side of
            // the arm is the promotion the ADR gates behind this measurement.
            spec.range_class = XMemRangeClass::R3Texture;
            spec.shape = XMemRangeShape::Texture;
            spec.texture_row_major = true;
            spec.gpu_writes = false;
            spec.promote_row_major_texture = true;
            break;
        case Arm::FrameLoop:
        default:
            // The frame loop's own sample range is R2 with the cross-adapter
            // flag, which is what the M1 workload commits.
            spec.range_class = XMemRangeClass::R2CpuAndGpu;
            spec.shape = XMemRangeShape::Buffer;
            spec.gpu_writes = true;
            break;
    }
    return spec;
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

FramerateReport ComputeFramerateReport(std::vector<double> frame_ms) {
    FramerateReport report{};
    report.frames = static_cast<uint64_t>(frame_ms.size());
    if (frame_ms.empty()) {
        return report;
    }

    double total = 0.0;
    for (const double sample : frame_ms) {
        total += sample;
    }
    report.frame_ms_mean = total / static_cast<double>(frame_ms.size());
    report.fps = report.frame_ms_mean > 0.0 ? 1000.0 / report.frame_ms_mean : 0.0;

    std::sort(frame_ms.begin(), frame_ms.end());
    report.frame_ms_p99 = detail::NearestRank(frame_ms, 0.99);
    // The 1% low is the rate the slowest 1% of intervals implies. A p99 of
    // zero would divide by zero, so it reports zero rather than infinity.
    report.one_percent_low_fps =
        report.frame_ms_p99 > 0.0 ? 1000.0 / report.frame_ms_p99 : 0.0;
    return report;
}

}  // namespace blackwall::bench
