// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M1: what the page operations cost and how many bytes the memory path copied
// per frame. Both read N4's `XMemMetrics` block; neither runs a second counter
// beside it.

#include <algorithm>
#include <cmath>

#include "blackwall/bench/benchmark.h"
#include "blackwall/bench/statistics.h"

namespace blackwall::bench {
namespace {

constexpr double kNanosecondsPerMillisecond = 1'000'000.0;
constexpr double kNanosecondsPerMicrosecond = 1'000.0;
constexpr double kBytesPerMebibyte = 1024.0 * 1024.0;

double ToMilliseconds(uint64_t nanoseconds) {
    return static_cast<double>(nanoseconds) / kNanosecondsPerMillisecond;
}

double ToMicroseconds(uint64_t nanoseconds) {
    return static_cast<double>(nanoseconds) / kNanosecondsPerMicrosecond;
}

// The average cost of `count` operations that took `total_ns`, in microseconds.
double AverageMicroseconds(uint64_t count, uint64_t total_ns) {
    if (count == 0) {
        return 0.0;
    }
    return ToMicroseconds(total_ns) / static_cast<double>(count);
}

PageOpCostRow MakeRow(const char* op, const XMemPageOpStats& stats) {
    PageOpCostRow row{};
    row.op = op ? op : "";
    row.count = stats.count;
    row.total_ms = ToMilliseconds(stats.total_ns);
    row.average_us = AverageMicroseconds(stats.count, stats.total_ns);
    row.max_us = ToMicroseconds(stats.max_ns);
    return row;
}

}  // namespace

PageOpCostReport ComputePageOpCost(const XMemMetricsSnapshot& snapshot) {
    PageOpCostReport report{};
    report.page_ops = snapshot.page_ops;
    report.total_ms = ToMilliseconds(snapshot.page_op_total_ns);
    report.average_us = AverageMicroseconds(snapshot.page_ops, snapshot.page_op_total_ns);
    report.max_us = ToMicroseconds(snapshot.page_op_max_ns);

    const size_t op_count = static_cast<size_t>(XMemPageOp::Count);
    for (size_t index = 0; index < op_count; ++index) {
        const XMemPageOpStats& stats = snapshot.ops[index];
        if (stats.count == 0) {
            // An operation that never ran gets no row: a zero row would read as
            // a measurement of zero cost rather than as an absent one.
            continue;
        }
        report.rows.push_back(MakeRow(XMemPageOpName(static_cast<XMemPageOp>(index)), stats));
    }
    return report;
}

void CopyTrafficRecorder::RecordFrame(const XMemMetricsSnapshot& snapshot) {
    per_frame_bytes_.push_back(snapshot.bytes_copied_frame);
}

CopyTrafficReport ComputeCopyTrafficReport(std::vector<uint64_t> per_frame_bytes) {
    CopyTrafficReport report{};
    report.frames = static_cast<uint64_t>(per_frame_bytes.size());
    if (per_frame_bytes.empty()) {
        return report;
    }

    uint64_t total = 0;
    for (const uint64_t bytes : per_frame_bytes) {
        total += bytes;
    }
    report.bytes_total = total;
    report.bytes_per_frame_mean = total / report.frames;
    report.mebibytes_per_frame = static_cast<double>(report.bytes_per_frame_mean) / kBytesPerMebibyte;

    std::sort(per_frame_bytes.begin(), per_frame_bytes.end());
    report.bytes_per_frame_peak = per_frame_bytes.back();
    report.bytes_per_frame_p95 = NearestRank(per_frame_bytes, 0.95);
    return report;
}

}  // namespace blackwall::bench
