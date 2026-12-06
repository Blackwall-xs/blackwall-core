// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// M1 - the measurement harness.
//
// A run costs four things, and each is measured here from the machinery that
// already produces it rather than from a second copy of it:
//
//   * frame time, from the frame loop's own boundaries (`FrameTimeRecorder`);
//   * page-op cost, from N4's `XMemMetrics` (`ComputePageOpCost`);
//   * the bytes copied per frame, from the same metrics block
//     (`ComputeCopyTrafficReport`);
//   * the adapter class, from N4's `XMemAdapterMemoryInfo`
//     (`CompareAdapters`).
//
// One measurement belongs to one title on one adapter, and a title
// measurement holds the adapters the host offers. `WriteTitleJson` and
// `WriteTitleText` are the per-title reporting format defined in
// `docs/BENCHMARKS.md`.
//
// Nothing here reads game data. The workload is synthetic, every address it
// uses is its own, and a report carries counts, times and adapter sizes only.
// The harness measures the runner's own memory and frame machinery, so a
// number in a report says what a path cost on the host it ran on and nothing
// about a title's content.

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/kernel/xmem_mapping.h"

namespace blackwall::bench {

// The clock every measurement in this file uses: monotonic, nanoseconds since
// an arbitrary origin. Only differences of two readings are meaningful.
uint64_t NowNs() noexcept;

// The measurement arms M1 owns. ADR 0004 names three of them as the runs that
// would move a range class off the rung it is on; a run that is not one of
// those is the frame loop the harness itself drives.
enum class Arm : uint32_t {
    FrameLoop = 0,
    R1Rung2VsRung3,
    R2Rung3Faults,
    R3RowmajorSample,
};

// The name a report carries for `arm`, stable across releases because a
// recorded measurement is compared with the next one by that name.
const char* ArmName(Arm arm) noexcept;

// ---------------------------------------------------------------------------
// Frame time
// ---------------------------------------------------------------------------

// The frame intervals of one run, in milliseconds.
//
// Percentiles are nearest-rank over the sorted intervals: p95 of 100 frames is
// the 95th smallest, and p95 of 20 frames is the 19th. The definition matters
// because a report is compared with an older one, so the same samples must
// always give the same number.
struct FrameTimeReport {
    uint64_t frames = 0;
    double total_ms = 0.0;
    double mean_ms = 0.0;
    double min_ms = 0.0;
    double max_ms = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    // The population standard deviation of the intervals, in milliseconds.
    double stddev_ms = 0.0;
    // The frame rate the mean interval implies, in frames per second.
    double fps = 0.0;
};

// The report of `frame_ms`. An empty sample set gives a zeroed report with
// `frames` 0, so a run that never reached a frame boundary is visible as such
// instead of as a mean of zero.
FrameTimeReport ComputeFrameTimeReport(std::vector<double> frame_ms);

// Collects frame intervals as a frame loop produces them.
//
// The timestamps are arguments and not readings of the clock inside this
// class: a test drives it with synthetic times, and the frame loop decides
// where a frame begins and ends.
class FrameTimeRecorder {
public:
    // Records one frame that ran between the two timestamps. A timestamp pair
    // that runs backwards is refused and records nothing, because an interval
    // that is not a duration would poison every percentile above it.
    Status RecordFrame(uint64_t start_ns, uint64_t end_ns);

    // Records an interval that was measured elsewhere. Negative and non-finite
    // intervals are refused for the same reason.
    Status RecordFrameMs(double frame_ms);

    uint64_t FrameCount() const noexcept { return frame_ms_.size(); }
    void Reset() noexcept { frame_ms_.clear(); }
    FrameTimeReport Report() const { return ComputeFrameTimeReport(frame_ms_); }

private:
    std::vector<double> frame_ms_;
};

// ---------------------------------------------------------------------------
// Page-op cost
// ---------------------------------------------------------------------------

// The cost of one kind of page operation in a run.
struct PageOpCostRow {
    // The operation's name, from `XMemPageOpName`.
    std::string op;
    uint64_t count = 0;
    double total_ms = 0.0;
    double average_us = 0.0;
    double max_us = 0.0;
};

// What the page operations cost, per kind and in total.
//
// Only operations that ran get a row: an operation with a count of zero is
// absent rather than a zero row, so a report does not imply a measurement it
// did not take. The totals are the metrics block's own aggregate, not the sum
// of the rows, because they are the numbers the runner logs.
struct PageOpCostReport {
    std::vector<PageOpCostRow> rows;
    uint64_t page_ops = 0;
    double total_ms = 0.0;
    double average_us = 0.0;
    double max_us = 0.0;
};

PageOpCostReport ComputePageOpCost(const XMemMetricsSnapshot& snapshot);

// ---------------------------------------------------------------------------
// Bytes copied per frame
// ---------------------------------------------------------------------------

// The bytes the memory path copied, one sample per frame.
struct CopyTrafficReport {
    uint64_t frames = 0;
    uint64_t bytes_total = 0;
    // The mean, peak and p95 sample, rounded down to whole bytes. The mean is
    // whole bytes because a report is read by a person, and a fraction of a
    // byte is not a quantity the memory path can move.
    uint64_t bytes_per_frame_mean = 0;
    uint64_t bytes_per_frame_p95 = 0;
    uint64_t bytes_per_frame_peak = 0;
    double mebibytes_per_frame = 0.0;
};

// The report of `per_frame_bytes`. An empty sample set gives a zeroed report
// with `frames` 0; a frame that copied nothing is a sample of zero and is kept,
// because "the copy stopped" is a result and a missing sample is not.
CopyTrafficReport ComputeCopyTrafficReport(std::vector<uint64_t> per_frame_bytes);

// Collects one sample per frame boundary.
//
// The caller rolls the metrics block (`XMemMetrics::BeginFrame` and
// `EndFrame`) and passes the snapshot taken at the end of the frame; the
// sample is that snapshot's `bytes_copied_frame`, which is the counter N4
// rolls at the same boundary.
class CopyTrafficRecorder {
public:
    void RecordFrame(const XMemMetricsSnapshot& snapshot);
    void Reset() noexcept { per_frame_bytes_.clear(); }
    uint64_t FrameCount() const noexcept { return per_frame_bytes_.size(); }
    CopyTrafficReport Report() const { return ComputeCopyTrafficReport(per_frame_bytes_); }

private:
    std::vector<uint64_t> per_frame_bytes_;
};

// ---------------------------------------------------------------------------
// Adapters
// ---------------------------------------------------------------------------

// One adapter's measurement of one title.
struct AdapterMeasurement {
    std::string description;
    XMemAdapterClass adapter_class = XMemAdapterClass::Unknown;
    // The heap plan's name for this adapter, from `XMemHeapPlan::name`.
    std::string heap_plan;
    bool needs_staging_copy = true;
    uint64_t dedicated_video_memory = 0;
    uint64_t shared_system_memory = 0;
    // The rung ADR 0004's table gives the sample range on this adapter. The
    // measured frame carries a staging copy only where the rung names one, so
    // this field is why two adapters can report different copy traffic for the
    // same workload.
    std::string r2_rung;
    FrameTimeReport frame_time;
    PageOpCostReport page_ops;
    CopyTrafficReport copies;
};

// One metric of the integrated-against-discrete comparison.
struct AdapterComparisonValue {
    std::string metric;
    double integrated = 0.0;
    double discrete = 0.0;
    // The discrete value minus the integrated one, in the metric's own unit.
    double delta = 0.0;
    // The discrete value divided by the integrated one, or 0 when the
    // integrated value is 0 and a ratio would not mean anything.
    double ratio = 0.0;
};

// The integrated-against-discrete comparison of one title.
//
// Only the metrics both adapters measured are compared; a metric that is
// missing from either side is left out and the note says why, so a comparison
// never reads as a full one when half of it did not run.
struct AdapterComparison {
    std::string integrated;
    std::string discrete;
    std::vector<AdapterComparisonValue> values;
    std::string note;
};

// Compares the first integrated measurement with the first discrete one. A
// host with one adapter, or with none, gets a note naming what was missing and
// an empty value list.
AdapterComparison CompareAdapters(const std::vector<AdapterMeasurement>& adapters);

// ---------------------------------------------------------------------------
// Per-title report
// ---------------------------------------------------------------------------

// Everything one measurement of one title recorded.
struct TitleMeasurement {
    // The title or synthetic package the measurement belongs to. Required.
    std::string title_id;
    // The runner version and build type the measurement was taken with.
    std::string build;
    // The host the measurement ran on, without a user path in it.
    std::string host;
    // The arms this measurement covers.
    std::vector<std::string> arms;
    std::vector<AdapterMeasurement> adapters;
    // Free-form lines for what the run could not measure. They reach the report
    // unchanged, so a reader learns the gap from the same file as the numbers.
    std::vector<std::string> notes;

    // The comparison the writer reports, computed from `adapters`.
    AdapterComparison Compare() const { return CompareAdapters(adapters); }
};

// The report in the machine-readable format: one JSON object per title, the
// schema `blackwall.bench.title/1` of `docs/BENCHMARKS.md`. A title id that is
// empty and a measurement with no adapter are refused; there is no title to
// report and nothing measured respectively.
Status WriteTitleJson(const TitleMeasurement& measurement, std::string& out);

// The report in the readable format: the same numbers as aligned rows, for a
// person reading a terminal or a pull request.
Status WriteTitleText(const TitleMeasurement& measurement, std::string& out);

// ---------------------------------------------------------------------------
// The synthetic workload
// ---------------------------------------------------------------------------

// What one synthetic run does per frame. The defaults are small enough to run
// inside a test and large enough to produce numbers that are not all zero.
struct BenchOptions {
    // Frames recorded after the warm-up.
    uint64_t frames = 120;
    // Frames run and discarded before the recorded ones, so first-touch page
    // faults and the first commit are not reported as a frame cost.
    uint64_t warmup_frames = 4;
    // 64 KiB pages the frame's sample range covers.
    uint64_t pages_per_frame = 32;
    // Whether the sample range carries D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER,
    // ADR 0004's P6. Every range a real title commits on a host that can open
    // the heap has it; a caller sets this false to measure the same workload on
    // the rung the predicate falls back to where it does not.
    bool sample_cross_adapter = true;
};

// Runs the harness's synthetic frame loop against `runtime` and fills `out`.
//
// One frame reserves, commits, touches and releases one range through the
// allocator N4 owns, asks ADR 0004's policy which rung the range takes, and
// pays the staging copy only where the rung names one. So the same workload
// costs a different number of bytes on two adapters, which is the comparison
// M1 exists to report. Which arm the run belongs to is the report's business:
// the caller names it in `TitleMeasurement::arms`.
//
// The runtime must already be initialized. `runtime` is left as it was found
// apart from its counters, which it accumulates.
Status RunSyntheticBenchmark(XMemRuntime& runtime, const BenchOptions& options,
                             AdapterMeasurement& out);

// The adapters this host offers, for `RunSyntheticBenchmark` to run against.
//
// The class comes from `ClassifyXMemAdapter` on each adapter's own memory
// sizes, with the UMA capability from the D3D12 architecture query where a
// device can be created for the adapter. An empty result means no adapter was
// observable, which is not the same as no adapter being present and is
// reported as such.
std::vector<XMemAdapterMemoryInfo> EnumerateAdapters();

}  // namespace blackwall::bench
