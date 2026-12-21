// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// M3 - the Stage 4 measurement targets and the "measured per title" gate.
//
// Stage 4's exit gate is "measured per title" (PLAN.md, stage 4): a number
// counts once every Stage 4 quantity was measured for one title on one host and
// filed under that title. This header names the quantities, the profile a title
// is judged against and the two gates a report is checked by:
//
//   * the measured-per-title gate: every metric the profile requires has a
//     reading on every adapter the report covers. It is a fact about the run
//     and not a threshold, so it is always enforced and a missing reading is
//     never a pass.
//   * the targets gate: every metric with a threshold in the title's profile is
//     inside it. It is computed on every run and enforced only when the caller
//     asks, because a CI runner is not a measurement host: what a shared runner
//     proves is that the quantities were measured and reported, not that they
//     were fast, and a threshold that a four-core runner misses is a fact about
//     the runner.
//
// A title with no profile is still measured: the measured-per-title gate
// applies and the targets gate has nothing to compare against. The verdict says
// that instead of reporting a pass, because a vacuous pass reads like a clean
// run.
//
// Nothing here reads game data, and no field of a verdict carries a title path,
// a package name or a number taken from a capture: the metrics are the
// harness's own frame loop (docs/BENCHMARKS.md), filed under a title id.

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/coherence.h"
#include "blackwall/runtime/frame_log.h"

namespace blackwall::bench {

// The per-title report the gate reads. Declared here so this header does not
// depend on the whole harness header; `benchmark.h` includes this one.
struct TitleMeasurement;

// Where a report row's numbers came from, written in the report beside its
// cache mode so a stored report says where its numbers came from (issue #650).
// `workload` is the harness's own synthetic frame loop; `frame_log` is a run's
// frame log read offline by `Stage4ReportFromFrameLog`.
inline constexpr char kReportSourceWorkload[] = "workload";
inline constexpr char kReportSourceFrameLog[] = "frame_log";

// The title id a frame-log report is filed under when the caller names none.
inline constexpr char kFrameLogReportTitleId[] = "frame-log";

// Issue #757 / issue #952: the optional per-frame GPU execution time a run
// reports. `Stage4ReportFromFrameLog` fills it from the frame log's `gpu_us`
// records and the synthetic workload fills it from each frame's observed GPU
// interval. `measured` is false for a log without gpu_us (a v1 or v2 log, or a
// v3 log written with the capture switch off) or a workload frame that carried
// no GPU work. It feeds the two GPU time metric rows when measured and never
// changes the frame period.
struct Stage4GpuTime {
    bool measured = false;
    size_t frames = 0;
    double mean_ms = 0.0;
    double p95_ms = 0.0;
    double max_ms = 0.0;
};

// The quantities Stage 4 measures for a title. The order is the order a report
// lists them in, and the names are stable across releases because a stored
// report and the next one are compared by name.
enum class Stage4Metric : uint32_t {
    // The frame loop's own interval, in milliseconds.
    FrameTimeMeanMs = 0,
    FrameTimeP95Ms,
    FrameTimeP99Ms,
    // The frames the runner produced and the frames the presents carried, as
    // two separate numbers (docs/BENCHMARKS.md §1.1).
    RenderedFps,
    PresentedFps,
    // The bytes the memory path copied per frame, mean over the run.
    BytesCopiedPerFrame,
    // This process's own memory: the operating system's peak working set and
    // peak commit for the run.
    PeakRssBytes,
    PeakCommitBytes,
    // The resolution ladder: its rungs, and how many of them render at an
    // internal resolution other than the one output resolution, which is what
    // says the scaling stage was measured and not a single-resolution run
    // filed as a ladder.
    LadderRungs,
    LadderScaledRungs,
    // Issue #952: the per-frame GPU execution time, mean and p95 over the run,
    // in milliseconds. Both are costs and both come from the run's GPU time
    // reading (`Stage4GpuTime`).
    GpuTimeMeanMs,
    GpuTimeP95Ms,
};

// The stable name a report carries for `metric`: `frame_time_mean_ms`,
// `frame_time_p95_ms`, `frame_time_p99_ms`, `rendered_fps`, `presented_fps`,
// `bytes_copied_per_frame`, `peak_rss_bytes`, `peak_commit_bytes`,
// `ladder_rungs`, `ladder_scaled_rungs`, `gpu_time_mean_ms`, `gpu_time_p95_ms`.
const char* Stage4MetricName(Stage4Metric metric) noexcept;

// Whether the metric is a rate that must not fall below its target (`true`:
// fps and rung counts) or a cost that must not rise above it (`false`: times,
// bytes and memory). A threshold read in the wrong direction is a gate that
// passes when the run got worse.
bool Stage4MetricAtLeast(Stage4Metric metric) noexcept;

// The unit the metric's value and threshold are in: `ms`, `fps`, `bytes` or
// `count`. A figure without its unit is a number two readers can disagree
// about. The two GPU time rows are in `ms`.
const char* Stage4MetricUnit(Stage4Metric metric) noexcept;

// One metric's reading and where it stands against the title's target.
struct Stage4MetricResult {
    Stage4Metric metric = Stage4Metric::FrameTimeMeanMs;
    std::string name;
    // Whether the run produced a reading for this metric on every adapter the
    // report covers. A metric with no reading has no `value` either: a zero is
    // a reading of zero, and "not measured" is not one.
    bool measured = false;
    double value = 0.0;
    // Whether the title's profile sets a threshold for this metric.
    bool has_target = false;
    double target = 0.0;
    // Whether the threshold is a floor or a ceiling, from Stage4MetricAtLeast.
    bool at_least = false;
    // Whether `value` is inside the threshold. False when there is no reading or
    // no threshold, so a member is only true when it was compared.
    bool target_met = false;
    // Why the metric has no reading, from the first adapter that lacked one, or
    // why the comparison could not be made. Empty when the metric was measured
    // and compared.
    std::string note;
};

// The verdict of both gates over one measurement.
//
// `targets_met` is false when the profile sets no threshold: a title whose
// targets are not defined yet cannot be said to meet them.
struct Stage4Verdict {
    // The title the measurement was filed under, and the profile it was judged
    // against. Empty `title_id` means the report was not evaluated.
    std::string title_id;
    std::string profile;
    // The generic budget tier the thresholds came from (`30fps` or `60fps`),
    // empty when the profile was selected by title id alone.
    std::string budget_tier;
    // Issue #755: the stable id of the VRAM memory band the three cost
    // ceilings came from (`under-4gib` to `16gib-plus`), empty when no band
    // was selected.
    std::string memory_band;
    // Where the profile's thresholds come from, in one sentence, so a stored
    // report says what it was judged against without the profile file.
    std::string source;
    std::vector<Stage4MetricResult> metrics;
    // The measured-per-title gate: every required metric has a reading on every
    // adapter.
    bool measured_per_title = false;
    // The targets gate as computed, and whether it counted. False when a
    // measured metric is outside its target, when no threshold was set, or
    // when the memory band status (issue #755) is fail.
    bool targets_met = false;
    bool targets_enforced = false;
    // What the two gates concluded, in one sentence, for the report itself.
    std::string summary;

    // Issue #582: the worst adapter's memory budget measurement under the
    // generic VRAM-band policy. False when no adapter carried a memory reading.
    // The band, ceilings and evaluated readings are those of the first adapter
    // that reached the highest overall status, and each per-metric status is
    // the worst across all measured adapters; with one adapter they are that
    // adapter's own measurement.
    bool has_memory_budget = false;
    gpu::MemoryBudgetMeasurement memory_budget{};

    bool Empty() const noexcept { return title_id.empty(); }
};

// The one threshold of one metric, in the metric's own unit: milliseconds for
// the frame-time rows, frames per second for the rate rows, bytes for the
// memory and copy rows, a count for the ladder rows.
struct Stage4Target {
    Stage4Metric metric = Stage4Metric::FrameTimeMeanMs;
    double value = 0.0;
};

// The generic performance budget tiers any title or package can select.
//
// A tier is a shared acceptance bar derived from one frame-rate target, not a
// profile measured for one title. The two tiers are `30fps` and `60fps`; the
// stable id is what a report carries and what `ParseStage4BudgetTier` accepts.
// Selecting a tier needs no synthetic title id and no three-rung ladder.
enum class Stage4BudgetTier : uint32_t {
    Fps30 = 0,
    Fps60,
};

// The stable id of `tier`: `30fps` or `60fps`.
const char* Stage4BudgetTierName(Stage4BudgetTier tier) noexcept;

// Reads a tier id into `out`. The ids are `30fps` and `60fps` (lowercase).
//
// A refused id leaves `out` untouched and returns a named error: `malformed`
// when the text is not a frame rate followed by `fps`, `unknown` when it is one
// but names no tier this build defines, and the message always names the
// refused id and the known tier ids. Both use StatusCode::InvalidArgument.
Status ParseStage4BudgetTier(const std::string& text, Stage4BudgetTier& out);

// Issue #755: the generic VRAM memory band a budget tier's three cost ceilings
// come from.
//
// The band is the adapter's own band, classified from the dedicated VRAM the
// host publishes (`Stage4MemoryBandForDevice`). When the host publishes none
// (zero) the caller may name a band with the documented band option
// (`ParseStage4MemoryBand`); with neither, `has_band` is false and the tier's
// three cost rows stay measured and carry no ceiling, so no band is invented.
struct Stage4MemoryBand {
    bool has_band = false;
    gpu::VramBand band = gpu::VramBand::kUnder4GiB;
};

// The band `dedicated_video_memory` selects, or no band when the host
// publishes none (zero).
Stage4MemoryBand Stage4MemoryBandForDevice(uint64_t dedicated_video_memory) noexcept;

// Reads a band id into `out`. The ids are the five stable band names
// `under-4gib`, `4to6gib`, `6to10gib`, `10to16gib` and `16gib-plus`. A refused
// id leaves `out` untouched and returns StatusCode::InvalidArgument naming the
// refused text and the five known band ids.
Status ParseStage4MemoryBand(const std::string& text, Stage4MemoryBand& out);

// The band a tier's cost ceilings are selected for: the narrowest band among
// the report's adapters that publish dedicated VRAM, else `option` when no
// adapter publishes VRAM, else no band. Narrowest is the smallest published
// dedicated VRAM, because a gate the smallest card passes and a larger one
// misses has not been passed.
Stage4MemoryBand Stage4MemoryBandForMeasurement(const TitleMeasurement& measurement,
                                                const Stage4MemoryBand& option) noexcept;

// The thresholds of one generic tier, each in its metric's own unit: frame
// times in milliseconds, rates in frames per second, rung counts as counts.
//
// The rule is fixed per tier: the mean frame-time ceiling is the frame budget
// (1000 / tier fps), the p95 ceiling is 1.5x the budget and the p99 ceiling is
// 2x the budget; both fps rows have the tier fps as a floor; the ladder needs
// at least one rung and at least zero scaled rungs, so no scaled rung and no
// three-rung synthetic ladder is required. The memory and copy rows carry a
// ceiling only when a memory band was selected (issue #755): the three values
// then come from that band's memory policy, and with no band they stay zero.
struct Stage4TierBudget {
    Stage4BudgetTier tier = Stage4BudgetTier::Fps30;
    // Stable id, `30fps` or `60fps`.
    const char* id = "";
    // Floor, in fps, for the rendered and the presented rate.
    double target_fps = 0.0;
    // Ceiling, in ms, for the mean frame interval.
    double frame_time_mean_ms = 0.0;
    // Ceiling, in ms, for the p95 frame interval.
    double frame_time_p95_ms = 0.0;
    // Ceiling, in ms, for the p99 frame interval.
    double frame_time_p99_ms = 0.0;
    // Issue #952: ceiling, in ms, for the mean per-frame GPU execution time:
    // the frame budget, so the GPU alone cannot fill more than one frame.
    double gpu_time_mean_ms = 0.0;
    // Ceiling, in ms, for the p95 per-frame GPU execution time: 1.5x the frame
    // budget, the same factor the frame-time p95 row uses.
    double gpu_time_p95_ms = 0.0;
    // Floor, in count of rungs, for the resolution ladder.
    double ladder_rungs = 0.0;
    // Floor, in count of rungs, for the scaled rungs of the ladder.
    double ladder_scaled_rungs = 0.0;
    // Issue #755: the memory band the three cost ceilings below came from.
    bool has_memory_band = false;
    gpu::VramBand memory_band = gpu::VramBand::kUnder4GiB;
    // Ceiling, in bytes per frame, for the bytes the memory path copied: the
    // band's tracked GPU ceiling.
    double bytes_copied_per_frame = 0.0;
    // Ceiling, in bytes, for the process peak working set: the band's RSS
    // ceiling.
    double peak_rss_bytes = 0.0;
    // Ceiling, in bytes, for the process peak commit: the band's commit
    // ceiling.
    double peak_commit_bytes = 0.0;
};

// The thresholds of `tier` in every unit above. The two-argument form selects
// no memory band, so the three cost rows stay zero and unthresholded; the
// three-argument form takes the three cost ceilings from the memory policy of
// `band`'s VRAM band.
Stage4TierBudget Stage4TierBudgetFor(Stage4BudgetTier tier) noexcept;
Stage4TierBudget Stage4TierBudgetFor(Stage4BudgetTier tier, const Stage4MemoryBand& band) noexcept;

// The targets one title is measured against.
struct Stage4Targets {
    // The title id the profile belongs to.
    std::string title_id;
    // The generic budget tier that set the thresholds, `30fps` or `60fps`, or
    // empty when the profile came from the title id alone.
    std::string budget_tier;
    // Issue #755: the memory band the three cost ceilings were taken from, and
    // the band an adapter that publishes no dedicated VRAM is judged at. False
    // for a profile that selected no band.
    bool has_memory_band = false;
    gpu::VramBand memory_band = gpu::VramBand::kUnder4GiB;
    // Where the numbers come from: a run of this harness, an ADR, a reference
    // measurement. One sentence, and it reaches the report.
    std::string source;
    // One row per thresholded metric. A metric a profile does not list is
    // required to be measured and is not compared.
    std::vector<Stage4Target> targets;
};

// The built-in profile for `title_id`.
//
// `blackwall-synthetic` - the harness's own frame loop, the title id a run uses
// when it is measuring the harness rather than a game - has thresholds with
// headroom over the M2 recorded ladder, which is the slowest recorded rung of
// each metric: 107.6 rendered fps and 9.292 ms mean frame time at 2560x1440 on
// WARP, 11.233 ms p99, 84.1 MiB observed peak commit. The floor is 60 fps
// (16.7 ms) with the ladder at its three default rungs, so a regression that
// halves the frame rate fails and a runner that is merely slow does not. The
// GPU time rows carry the same 60 fps frame-budget mean ceiling and 1.5x p95
// ceiling (issue #952).
//
// Any other title id gets the generic profile: every Stage 4 metric must be
// measured, no threshold is set, and the verdict says so. That is the state a
// new title starts in: its numbers are collected before its targets are chosen,
// because a target picked before the first measurement is a guess.
Stage4Targets DefaultStage4Targets(const std::string& title_id);

// The targets `tier` sets for `title_id`, whatever the title id is: the generic
// tier wins over any title-id profile, so a title or package can select its
// acceptance bar without the synthetic ladder. `budget_tier` carries the tier
// id into the verdict and the report.
//
// Issue #755: the two-argument form selects no memory band, so the three memory
// and copy rows are measured and carry no ceiling. The three-argument form adds
// them with the ceilings of `band`'s memory policy, and the same band is the
// one a host that publishes no dedicated VRAM is judged at.
Stage4Targets Stage4BudgetTierTargets(const std::string& title_id, Stage4BudgetTier tier);
Stage4Targets Stage4BudgetTierTargets(const std::string& title_id, Stage4BudgetTier tier,
                                      const Stage4MemoryBand& band);

// Judges `measurement` against `targets`, and fills the verdict.
//
// The metric rows are read from the adapter rows, in this order: frame time from
// `frame_time`, the two rates from `rendered` and `presented`, the copies from
// `copies`, the memory from `memory` and the rung counts from `rungs`. A metric
// counts as measured only when every adapter in the report carries a reading,
// so one host's missing number is never hidden behind another host's number.
// The value the threshold is compared with is the worst adapter's: the largest
// cost or the smallest rate, because a gate a fast adapter passes and a slow one
// misses has not been passed.
//
// A ladder rung counts as scaled when its internal render resolution differs
// from the output resolution it is presented onto, in either direction: a rung
// below the output measures a reduced-resolution path and its upscale, and a rung
// above it measures a downscale onto the same target.
//
// `enforce_targets` records the caller's decision in the verdict, and changes
// no reading: the targets gate is computed either way, and `Stage4Passed` is
// what turns the decision into a pass or a failure.
Stage4Verdict EvaluateStage4(const TitleMeasurement& measurement, const Stage4Targets& targets,
                             bool enforce_targets);

// The Stage 4 report of one run, derived from its frame log alone (issue #650).
//
// A real run's only frame telemetry is its frame log, and the same records the
// comparison tool reads (docs/FRAME_LOG.md). The frame periods
// (`cpu_us + gpu_wait_us`) give the mean, p95 and p99 frame times through
// `SummarizeFramePeriods`, the same rule the log's own session summary uses, so
// the two cannot disagree; the report's frame-time row also carries the
// smallest period, the nearest-rank median (`p50_ms`) and the population
// deviation about the mean (`stddev_ms`), the same rules a harness row uses. A
// record carries durations and no wall-clock
// timestamp, so the log's time span is the sum of those periods: `rendered_fps`
// is the record count over that span and `presented_fps` the records without
// the `dropped` flag (a dropped present is a refused present) over the same
// span. A gap in the frame ids and a dropped flag both still count their
// record. A log with no record has nothing to divide by: every metric is then
// unmeasured.
//
// The log carries no copy traffic, no process memory and no resolution ladder,
// so `bytes_copied_per_frame`, `peak_rss_bytes`, `peak_commit_bytes` and both
// ladder rows are left unmeasured with a reason naming the frame log, and the
// measured-per-title gate fails on them exactly as it does on any other missing
// reading. The adapter row is marked `source = frame_log` (the report writes it
// beside `cache_mode`), and the report is judged against `targets` and
// `enforce_targets` with the same verdict, writers and exit codes as a
// synthetic run. An empty `title_id` files the report under
// `kFrameLogReportTitleId`. Issue #757: when the log's records carry `gpu_us`,
// the report's `gpu_time` field carries their mean, p95 and max in
// milliseconds separately from the frame period; issue #952 fills the
// `gpu_time_mean_ms` and `gpu_time_p95_ms` rows from the same reading. Without
// `gpu_us` the field stays unmeasured and the two rows are left unmeasured with
// a reason naming the missing `gpu_us` records.
TitleMeasurement Stage4ReportFromFrameLog(const std::vector<blackwall::FrameLogSample>& samples,
                                          const std::string& title_id,
                                          const Stage4Targets& targets, bool enforce_targets);

// Whether the verdict passes the gates that counted: the measured-per-title gate
// always, and the targets gate only when `targets_enforced` is set.
bool Stage4Passed(const Stage4Verdict& verdict) noexcept;

// One line naming what failed, for a terminal after the report: the summary when
// the verdict passed, and the failed metrics when it did not.
std::string Stage4FailureText(const Stage4Verdict& verdict);

}  // namespace blackwall::bench
