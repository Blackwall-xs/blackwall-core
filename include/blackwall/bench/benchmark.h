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
#include <map>
#include <string>
#include <vector>

#include "blackwall/bench/targets.h"
#include "blackwall/core/status.h"
#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/version.hpp"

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
// Cold and warm runs
// ---------------------------------------------------------------------------

// Whether a run starts with the translation cache it warmed during its own
// warm-up frames.
//
// `Cold` clears the cache before the recorded frames, modelling a process that
// reaches a title's first frame with no warmed state: the first recorded frame
// translates and later frames reuse the translation. `Warm` keeps the entries
// the warm-up frames produced, so every recorded frame reuses one. The two are
// recorded as separate results because a warmed translation changes both the
// frame time and the commit the run reports.
enum class CacheMode : uint32_t {
    Cold = 0,
    Warm,
};

// The name a report carries for `mode`: `cold` or `warm`.
const char* CacheModeName(CacheMode mode) noexcept;

// How many translations a run looked up and how many it had to decide.
//
// A hit is a range whose rung the cache already held; a miss is one the run
// had to translate through ADR 0004's policy. `entries` is the cache's size at
// the end of the run, which is how many distinct ranges it covers.
//
// Issue #841 adds the additive `shader_cache` and `pso_cache` sub-objects,
// each with the same three counters, over the harness's synthetic shader blob
// set. They are driven by the same cache mode: a warm run keeps what its
// warm-up frames stored, a cold run clears both before the recorded frames.
struct CacheKindStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t entries = 0;
};

struct CacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t entries = 0;
    CacheKindStats shader_cache;
    CacheKindStats pso_cache;
};

// ---------------------------------------------------------------------------
// Internal render resolutions
// ---------------------------------------------------------------------------

// One internal render resolution, in pixels. The width and height are not
// rounded here: the caller decides what a rung is, and a report states it.
struct Resolution {
    uint32_t width = 0;
    uint32_t height = 0;
};

// The ladder the harness runs when the caller names none: 720p, 1080p and
// 1440p, presented onto the one output resolution. Three rungs are the floor
// M2 asks for; a caller may pass however many it wants.
std::vector<Resolution> DefaultResolutionLadder();

// Two resolutions describe the same rung when both dimensions match.
bool operator==(const Resolution& left, const Resolution& right) noexcept;

// The largest 64 KiB page count one synthetic frame's sample range may cover.
// A rung's range is one 64-bit RGBA target of its internal resolution, rounded
// up to whole 64 KiB pages and clamped to this ceiling. 512 pages is 32 MiB,
// which is far past a 1440p target and keeps a test's run small.
inline constexpr uint64_t kMaxBenchPages = 512;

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
// Rendered against presented throughput
// ---------------------------------------------------------------------------

// How fast one side of the frame loop moved, and what it did not present.
//
// `fps` is derived from `frame_ms_mean` (1000 divided by the mean interval), so
// the two never disagree about the drift. `one_percent_low_fps` is the rate the
// slowest 1% of intervals implies: 1000 divided by `frame_ms_p99`. Two separate
// recorders feed this struct, one over rendered frames and one over presents,
// which is why the two can disagree in a run whose present is throttled. A
// frame-log row is the exception: `presented_fps` counts the non-dropped records
// over the period span while `presented_frame_ms_mean` covers every period, so
// on that row the two can disagree.
struct FramerateReport {
    uint64_t frames = 0;
    double fps = 0.0;
    double frame_ms_mean = 0.0;
    // The 1% low frame: the nearest-rank p99 interval of this side.
    double frame_ms_p99 = 0.0;
    double one_percent_low_fps = 0.0;
    // Rendered frames that were not presented (a skipped present).
    uint64_t dropped_presents = 0;
    // Presents that stood in for at least one skipped rendered frame.
    uint64_t coalesced_presents = 0;
    // Presents delayed by the harness's own pacing delay.
    uint64_t paced_presents = 0;
};

// The report of `frame_ms`, the intervals between successive completions of one
// side. An empty sample set gives a zeroed report with `frames` 0. The nearest-
// rank rule is the one every other percentile in the harness uses.
FramerateReport ComputeFramerateReport(std::vector<double> frame_ms);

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
// Process memory
// ---------------------------------------------------------------------------

// One reading of this process's own memory use.
//
// On Windows the numbers come from `GetProcessMemoryInfo` and its
// `PROCESS_MEMORY_COUNTERS_EX` block: `WorkingSetSize`, `PeakWorkingSetSize`,
// `PrivateUsage`, `PeakPagefileUsage` and `PageFaultCount`. On other platforms
// they come from `/proc/self/status` where it exists and are zero where it does
// not, with `measured` false so a zero is never read as a measurement.
struct ProcessMemorySample {
    uint64_t rss_bytes = 0;
    uint64_t peak_rss_bytes = 0;
    uint64_t commit_bytes = 0;
    uint64_t peak_commit_bytes = 0;
    uint64_t page_faults = 0;
    // Issue #582: GPU allocation bytes the runner tracks through the shared
    // XMem page registry, and the largest value the sampler has seen.
    uint64_t tracked_gpu_bytes = 0;
    bool measured = false;
};

// What one run, or one resolution rung, used.
//
// `peak_rss_bytes` and `peak_commit_bytes` are the operating system's own
// lifetime peaks (`PeakWorkingSetSize`, `PeakPagefileUsage`), as the task asks;
// because they are process-lifetime they never fall, so a rung reports the peak
// reached by the end of that rung. `observed_peak_rss_bytes` and
// `observed_peak_commit_bytes` are the maxima the sampler itself saw, which is
// what isolates one rung from the one before it. `page_faults` is the
// `PageFaultCount` delta the run took.
struct ProcessMemoryReport {
    uint64_t samples = 0;
    uint64_t peak_rss_bytes = 0;
    uint64_t peak_commit_bytes = 0;
    uint64_t rss_bytes = 0;
    uint64_t commit_bytes = 0;
    uint64_t observed_peak_rss_bytes = 0;
    uint64_t observed_peak_commit_bytes = 0;
    uint64_t page_faults = 0;
    uint64_t tracked_gpu_bytes = 0;
    uint64_t peak_tracked_gpu_bytes = 0;
    bool measured = false;
};

// One reading of this process's memory use. Never throws; a platform that
// cannot read its own numbers returns a sample with `measured` false.
ProcessMemorySample SampleProcessMemory() noexcept;

// Issue #1024: parse the `/proc/self/status` text the non-Windows reader uses.
// Only VmRSS and VmHWM have a direct twin there, so commit stays zero instead
// of being guessed from RSS; `measured` is false when VmRSS is absent.
ProcessMemorySample ParseLinuxProcessMemoryStatusText(const char* text) noexcept;

// Takes readings and reports the peak and the page-fault delta.
//
// The frame loop samples once per frame; a test records its own samples so the
// report is deterministic. `Sample()` reads the real process, `Record()`
// accepts an injected reading.
class ProcessMemorySampler {
public:
    void Reset() noexcept;
    void Sample() noexcept;
    void Record(const ProcessMemorySample& sample) noexcept;
    ProcessMemoryReport Report() const noexcept;

private:
    uint64_t samples_ = 0;
    ProcessMemorySample first_{};
    ProcessMemorySample last_{};
    bool have_first_ = false;
    bool measured_ = false;
    uint64_t observed_peak_rss_bytes_ = 0;
    uint64_t observed_peak_commit_bytes_ = 0;
    uint64_t peak_rss_bytes_ = 0;
    uint64_t peak_commit_bytes_ = 0;
    uint64_t tracked_gpu_bytes_ = 0;
    uint64_t peak_tracked_gpu_bytes_ = 0;
};

// ---------------------------------------------------------------------------
// The translation cache
// ---------------------------------------------------------------------------

// The fields of a range that decide its rung, gathered as a cache key. Two
// ranges with equal keys take the same rung, so the cache stores one decision
// for both.
struct TranslationKey {
    XMemRangeClass range_class = XMemRangeClass::R6Other;
    XMemRangeShape shape = XMemRangeShape::Buffer;
    bool texture_row_major = false;
    bool cross_adapter_flag = false;
    bool gpu_write_target = false;
    uint64_t size = 0;
};

bool operator<(const TranslationKey& left, const TranslationKey& right) noexcept;
TranslationKey MakeTranslationKey(const XMemRangeDescriptor& range) noexcept;

// The harness's translation cache: the one ADR 0004 rung decision it keeps per
// distinct range shape.
//
// It is the harness's own cache, not a shipped runner cache: the point of a
// cold and a warm run is that a warmed translation changes the frame's cost, so
// the harness holds the translation and a run can start with it empty or full.
class TranslationCache {
public:
    void Clear() noexcept { entries_.clear(); }
    size_t Size() const noexcept { return entries_.size(); }
    bool Lookup(const TranslationKey& key, XMemRangeServed& out) const;
    void Store(const TranslationKey& key, const XMemRangeServed& served);

private:
    std::map<TranslationKey, XMemRangeServed> entries_;
};

// Translates `range` through `cache`, recording a hit or a miss in `stats`.
// A miss calls `policy.Apply` and stores the result; a hit reuses it. The
// metrics block the policy writes to still receives the decision exactly once
// per miss, which is what a real translation cache does.
XMemRangeServed ResolveRange(XMemRangePolicy& policy, TranslationCache& cache,
                             const XMemRangeDescriptor& range, CacheStats& stats);

// What the GPU executed for one rung of a ladder or one side of an arm.
//
// The measurements above describe the frame loop; this describes the D3D12 work
// inside it, which is what separates one arm's rung 2 side from its rung 3 side
// and one ladder rung from the next. A report whose `executed` is false says the
// frame loop ran without a device, and no number in the block is a GPU reading.
struct GpuWorkloadReport {
    // The path the rung ran, e.g. `rung3-opened-heap-read`. Two sides of one arm
    // that report the same path measured the same path twice.
    std::string path;
    // The adapter the device was created on, from its DXGI description.
    std::string adapter;
    // Whether that adapter is WARP rather than hardware.
    bool warp = false;
    // Whether any frame's command list retired on its fence.
    bool executed = false;
    // Frames that retired on a fence value, and how many of those the CPU
    // checked against what it expected from the same frame.
    uint64_t frames = 0;
    uint64_t verified_frames = 0;
    // Draw and dispatch calls the run's command lists recorded.
    uint64_t draws = 0;
    // Pixels the internal render passes wrote, summed over the run's frames.
    uint64_t pixels_rendered = 0;
    // Pixels the upscale passes wrote onto the one fixed output target.
    uint64_t pixels_upscaled = 0;
    // Bytes the GPU's own copy commands moved.
    uint64_t bytes_copied = 0;
    // Bytes the CPU read back and checked.
    uint64_t readback_bytes = 0;
    // The highest fence value a frame completed at.
    uint64_t fence_high_water = 0;
    // The FNV-1a checksum of the last frame's readback. Two paths that moved the
    // same bytes report the same checksum, which is what makes the comparison
    // between an arm's two sides a comparison of the same content.
    uint64_t checksum = 0;
    // The most pages the write watch saw dirty in one frame, and the pages of
    // the watched region the range covers.
    uint64_t dirty_pages = 0;
    uint64_t watched_pages = 0;
    // Whether the host's write watch reported a CPU write to the same region.
    // Without it a reported zero for `dirty_pages` would read as a GPU result
    // when it is only a watch that never worked.
    bool watch_verified = false;
    // The time the run's frames occupied the queue, submission to retirement.
    double gpu_ms = 0.0;
    // `swapchain` when every present went through IDXGISwapChain::Present,
    // `queue-submit` when the frame's own submit and fence wait stood in for it.
    std::string present_path;
    // Why the preferred path was not taken, from the device's own refusal. Empty
    // when it was.
    std::string fallback;
    // Why the CPU's check of a frame's readback disagreed with what the path
    // should have written, from the first such frame. Empty when every frame
    // verified. A mismatch is not a fallback: the path ran and produced the
    // wrong bytes, which `verified_frames` counts and this says why.
    std::string verification;
};

// One rung of the ladder: the same workload at one internal render resolution,
// presented onto the one output resolution.
struct ResolutionRungMeasurement {
    Resolution internal;
    Resolution output;
    // 64 KiB pages the rung's sample range covers, derived from the internal
    // resolution's one 64-bit RGBA target and clamped to kMaxBenchPages.
    uint64_t pages_per_frame = 0;
    std::string cache_mode;
    // The D3D12 internal target this rung rendered into, the one output target
    // it upscaled onto and what the presents cost.
    GpuWorkloadReport gpu;
    FrameTimeReport frame_time;
    PageOpCostReport page_ops;
    CopyTrafficReport copies;
    FramerateReport rendered;
    FramerateReport presented;
    ProcessMemoryReport memory;
    CacheStats cache;
};

// ---------------------------------------------------------------------------
// Adapters
// ---------------------------------------------------------------------------

// One adapter's measurement of one title.
struct AdapterMeasurement {
    std::string description;
    // Issue #1158: host runtime identity from the existing device and module
    // probes. Empty when the run opened no adapter or the probe could not
    // answer; the fields carry no user path and no title data.
    std::string driver_version;
    std::string d3d12_core_version;
    std::string agility_sdk_version;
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

    // M2: the one output resolution the ladder mixed down to, and the cache
    // mode the run started in.
    Resolution output_resolution;
    std::string cache_mode;
    // Where this row's numbers came from, written in the report beside
    // `cache_mode`: `workload` (kReportSourceWorkload) for a harness run and
    // `frame_log` (kReportSourceFrameLog) for a report derived from a frame log
    // (issue #650). Empty on a row a caller built by hand and did not mark.
    std::string source;
    CacheStats cache;
    // The adapter row's own memory reading: the peak and faults of the run that
    // produced `frame_time`, which is the rung that matches the output
    // resolution when a ladder ran.
    ProcessMemoryReport memory;
    // The two throughput counters, filled from the same run: rendered frames
    // and presented frames are recorded by two separate recorders.
    FramerateReport rendered;
    FramerateReport presented;
    // One entry per internal render resolution, in ladder order. Empty when the
    // caller only ran the single M1 workload.
    std::vector<ResolutionRungMeasurement> rungs;
    // Issue #952: the row's own per-frame GPU execution time reading. The
    // synthetic workload fills it from each frame's observed GPU interval and
    // the frame-log bridge from the log's `gpu_us` records; it feeds the two
    // GPU time Stage 4 metric rows and never changes the frame period.
    Stage4GpuTime gpu_time;
};

// ---------------------------------------------------------------------------
// The ADR 0004 experiment arms
// ---------------------------------------------------------------------------

// The range one arm puts on the two rungs it compares. The size is fixed by
// `BenchOptions::arm_range_bytes` rather than derived from a resolution, because
// the ADR names one 64 MiB range.
struct ArmRangeSpec {
    XMemRangeClass range_class = XMemRangeClass::R2CpuAndGpu;
    XMemRangeShape shape = XMemRangeShape::Buffer;
    bool texture_row_major = false;
    bool gpu_writes = false;
    // Whether the rung-3 side of the arm asks the policy to promote a ROW_MAJOR
    // texture to the opened heap. Only `r3-rowmajor-sample` sets it.
    bool promote_row_major_texture = false;
};

// The range an arm runs, from the range class its ADR 0004 row names.
ArmRangeSpec ArmRange(Arm arm) noexcept;

// One rung of one arm: the same range on rung 2 and on rung 3.
struct ArmRungMeasurement {
    // The rung the policy actually took, from `XMemRungName`.
    std::string rung;
    std::string range_class;
    std::string shape;
    bool texture_row_major = false;
    uint64_t range_bytes = 0;
    double duration_seconds = 0.0;
    // The D3D12 work this side ran, which is what distinguishes it from the
    // other side of the same arm.
    GpuWorkloadReport gpu;
    // Rendered frames the run completed, which the ADR calls the draw count.
    uint64_t draw_count = 0;
    FrameTimeReport frame_time;
    PageOpCostReport page_ops;
    CopyTrafficReport copies;
    FramerateReport rendered;
    FramerateReport presented;
    ProcessMemoryReport memory;
    CacheStats cache;
};

// One ADR 0004 arm, run end to end: the hypothesis it tests and the rungs it
// measured.
struct ArmMeasurement {
    Arm arm = Arm::FrameLoop;
    std::string name;
    double duration_seconds = 0.0;
    // The ADR 0004 row this arm moves, in one sentence.
    std::string hypothesis;
    std::vector<ArmRungMeasurement> rungs;
    std::string note;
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
    // Issue #1158: the shared configure-time build identity object, additive
    // beside the `build` string. Written only when `present` is true so an
    // older report keeps its exact earlier shape.
    BuildIdentity build_identity;
    // The host the measurement ran on, without a user path in it.
    std::string host;
    // The arms this measurement covers.
    std::vector<std::string> arms;
    std::vector<AdapterMeasurement> adapters;
    // The ADR 0004 arms this run executed, with their per-rung results. Empty
    // when the run was the frame loop alone.
    std::vector<ArmMeasurement> arm_results;
    // Free-form lines for what the run could not measure. They reach the report
    // unchanged, so a reader learns the gap from the same file as the numbers.
    std::vector<std::string> notes;

    // M3: the Stage 4 verdict this measurement was judged by, from
    // `EvaluateStage4`. Empty `stage4.title_id` means the run was not evaluated,
    // and the report then carries no verdict rather than a pass by default.
    Stage4Verdict stage4;

    // Issue #757 / issue #952: the optional per-frame GPU execution time a
    // frame log carries in `gpu_us`, filled by `Stage4ReportFromFrameLog` when
    // the log measured it. Reported in its own `gpu_time` field beside the
    // Stage 4 rows; the adapter row carries the same reading for the two GPU
    // time metric rows.
    Stage4GpuTime gpu_time;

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

    // M2: the one output resolution the ladder presents onto, and the internal
    // render resolutions it steps through. An empty ladder means
    // DefaultResolutionLadder().
    Resolution output_resolution{1920, 1080};
    std::vector<Resolution> internal_resolutions;

    // Whether a run starts with an empty translation cache or a warmed one.
    CacheMode cache_mode = CacheMode::Warm;

    // The arm to run. `Arm::FrameLoop` runs the resolution ladder; the other
    // three run the ADR 0004 experiment arm of that name.
    Arm arm = Arm::FrameLoop;

    // Run for this many seconds instead of a frame count. Zero means the frame
    // count above decides the length, which is what a unit test uses.
    double duration_seconds = 0.0;

    // One present per this many rendered frames. A divisor above one skips
    // presents, which is how a run shows rendered and presented fps disagreeing.
    uint64_t present_divisor = 1;

    // Milliseconds added before each present. Non-zero paces presents, which is
    // the other way the two counters disagree.
    double present_delay_ms = 0.0;

    // Whether a ladder rung asks for a DXGI swap chain and presents through it.
    // Off by default because a session with no display refuses one, and a host
    // that cannot present must not have its GPU numbers broken by the attempt:
    // the report's `present_path` says which path the presents took.
    bool present_swapchain = false;

    // Bytes the range of an ADR 0004 arm covers. The ADR names 64 MiB; a test
    // sets it smaller so the arm runs inside the test's own second.
    uint64_t arm_range_bytes = 64ull * 1024ull * 1024ull;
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

// Issue #1158: stamps the adapter row's driver_version, d3d12_core_version and
// agility_sdk_version from the host's DXGI driver probe and the D3D12Core
// module probe. A probe that cannot answer leaves its field empty rather than
// guessed, and no user path or title data is recorded.
void FillAdapterHostIdentity(AdapterMeasurement& out);

// Runs the resolution ladder: one synthetic run per internal render resolution,
// all presented onto `options.output_resolution`, recording each rung's frame
// time, rendered and presented throughput, memory and cache counters.
//
// The adapter-level `frame_time`, `page_ops`, `copies`, `rendered`, `presented`
// and `memory` are filled from the rung whose internal resolution matches the
// output resolution, or from the last rung when none does, so the adapter row
// still reads as one measurement while `rungs` holds the ladder.
Status RunResolutionLadder(XMemRuntime& runtime, const BenchOptions& options,
                           AdapterMeasurement& out);

// Runs one ADR 0004 experiment arm: the same range on rung 2 and on rung 3, each
// for the run's length, and fills `out` with both rungs and the hypothesis the
// arm tests. `out.rungs` has two entries unless the adapter prevents a rung.
Status RunArm(XMemRuntime& runtime, const BenchOptions& options, ArmMeasurement& out);

}  // namespace blackwall::bench
