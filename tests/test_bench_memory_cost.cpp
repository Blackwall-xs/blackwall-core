// M1: page-op cost and bytes copied per frame, both read from N4's metrics.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "blackwall/bench/benchmark.h"
#include "sx_check.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using blackwall::XMemMetricsSnapshot;
using blackwall::XMemPageOp;
using blackwall::bench::ComputeCopyTrafficReport;
using blackwall::bench::ComputePageOpCost;
using blackwall::bench::CopyTrafficRecorder;
using blackwall::bench::CopyTrafficReport;
using blackwall::bench::PageOpCostReport;

bool Near(double actual, double expected, double tolerance) {
    return std::fabs(actual - expected) <= tolerance;
}

size_t OpIndex(XMemPageOp op) {
    return static_cast<size_t>(op);
}

// Two reservations and four commits, with the aggregate the metrics block
// keeps beside the per-kind rows.
XMemMetricsSnapshot SampleSnapshot() {
    XMemMetricsSnapshot snapshot{};
    snapshot.ops[OpIndex(XMemPageOp::Reserve)] = {2, 4000, 2500};
    snapshot.ops[OpIndex(XMemPageOp::Commit)] = {4, 8000, 3000};
    snapshot.ops[OpIndex(XMemPageOp::Unmap)] = {0, 0, 0};
    snapshot.page_ops = 6;
    snapshot.page_op_total_ns = 12000;
    snapshot.page_op_max_ns = 3000;
    snapshot.bytes_copied_total = 196608;
    snapshot.bytes_copied_frame = 65536;
    snapshot.frames = 3;
    return snapshot;
}

void TestPageOpCostRows() {
    const PageOpCostReport report = ComputePageOpCost(SampleSnapshot());
    SX_REQUIRE(report.page_ops == 6);
    SX_REQUIRE(Near(report.total_ms, 0.012, 1e-9));
    SX_REQUIRE(Near(report.average_us, 2.0, 1e-9));
    SX_REQUIRE(Near(report.max_us, 3.0, 1e-9));

    // One row per operation that ran, in the enum's order, and no row for the
    // one that did not.
    SX_REQUIRE(report.rows.size() == 2);
    SX_REQUIRE(report.rows[0].op == "reserve");
    SX_REQUIRE(report.rows[0].count == 2);
    SX_REQUIRE(Near(report.rows[0].average_us, 2.0, 1e-9));
    SX_REQUIRE(Near(report.rows[0].max_us, 2.5, 1e-9));
    SX_REQUIRE(report.rows[1].op == "commit");
    SX_REQUIRE(report.rows[1].count == 4);
    SX_REQUIRE(Near(report.rows[1].average_us, 2.0, 1e-9));
    SX_REQUIRE(Near(report.rows[1].max_us, 3.0, 1e-9));
}

void TestPageOpCostOfNothing() {
    const PageOpCostReport report = ComputePageOpCost(XMemMetricsSnapshot{});
    SX_REQUIRE(report.page_ops == 0);
    SX_REQUIRE(report.total_ms == 0.0);
    // An average of no operations is not zero microseconds of work; it is no
    // measurement, and it must not divide by zero on the way out.
    SX_REQUIRE(report.average_us == 0.0);
    SX_REQUIRE(report.rows.empty());
}

void TestCopyTrafficOfNothing() {
    const CopyTrafficReport report = ComputeCopyTrafficReport({});
    SX_REQUIRE(report.frames == 0);
    SX_REQUIRE(report.bytes_total == 0);
    SX_REQUIRE(report.bytes_per_frame_mean == 0);
    SX_REQUIRE(report.bytes_per_frame_peak == 0);
    SX_REQUIRE(report.mebibytes_per_frame == 0.0);
}

void TestCopyTrafficSamples() {
    const uint64_t kib = 1024;
    const CopyTrafficReport report = ComputeCopyTrafficReport({0, 64 * kib, 128 * kib});
    SX_REQUIRE(report.frames == 3);
    SX_REQUIRE(report.bytes_total == 192 * kib);
    SX_REQUIRE(report.bytes_per_frame_mean == 64 * kib);
    SX_REQUIRE(report.bytes_per_frame_peak == 128 * kib);
    // Nearest rank over 3 samples: ceil(0.95 * 3) = 3, the largest.
    SX_REQUIRE(report.bytes_per_frame_p95 == 128 * kib);
    SX_REQUIRE(Near(report.mebibytes_per_frame, 0.0625, 1e-9));
}

void TestCopyTrafficIsNotRoundedUp() {
    // Ten bytes over four frames is two whole bytes per frame; the report says
    // 2, not 3, because a report is not a budget.
    const CopyTrafficReport report = ComputeCopyTrafficReport({1, 2, 3, 4});
    SX_REQUIRE(report.frames == 4);
    SX_REQUIRE(report.bytes_per_frame_mean == 2);
}

void TestCopyTrafficKeepsZeroFrames() {
    // A frame that copied nothing is a reading: it is the result "the copy
    // stopped", not a missing sample.
    const CopyTrafficReport report = ComputeCopyTrafficReport({4096, 0, 0, 0});
    SX_REQUIRE(report.frames == 4);
    SX_REQUIRE(report.bytes_per_frame_mean == 1024);
    SX_REQUIRE(report.bytes_per_frame_peak == 4096);
}

void TestCopyTrafficRecorder() {
    CopyTrafficRecorder recorder;
    XMemMetricsSnapshot snapshot = SampleSnapshot();
    recorder.RecordFrame(snapshot);
    snapshot.bytes_copied_frame = 0;
    recorder.RecordFrame(snapshot);
    SX_REQUIRE(recorder.FrameCount() == 2);

    const CopyTrafficReport report = recorder.Report();
    SX_REQUIRE(report.frames == 2);
    SX_REQUIRE(report.bytes_total == 65536);
    SX_REQUIRE(report.bytes_per_frame_mean == 32768);
    SX_REQUIRE(report.bytes_per_frame_peak == 65536);

    recorder.Reset();
    SX_REQUIRE(recorder.FrameCount() == 0);
}

}  // namespace

int main() {
    TestPageOpCostRows();
    TestPageOpCostOfNothing();
    TestCopyTrafficOfNothing();
    TestCopyTrafficSamples();
    TestCopyTrafficIsNotRoundedUp();
    TestCopyTrafficKeepsZeroFrames();
    TestCopyTrafficRecorder();
    std::printf("test_bench_memory_cost: all checks passed\n");
    return 0;
}
