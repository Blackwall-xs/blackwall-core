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

namespace blackwall::bench {

// The per-title report the gate reads. Declared here so this header does not
// depend on the whole harness header; `benchmark.h` includes this one.
struct TitleMeasurement;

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
};

// The stable name a report carries for `metric`: `frame_time_mean_ms`,
// `frame_time_p95_ms`, `frame_time_p99_ms`, `rendered_fps`, `presented_fps`,
// `bytes_copied_per_frame`, `peak_rss_bytes`, `peak_commit_bytes`,
// `ladder_rungs`, `ladder_scaled_rungs`.
const char* Stage4MetricName(Stage4Metric metric) noexcept;

// Whether the metric is a rate that must not fall below its target (`true`:
// fps and rung counts) or a cost that must not rise above it (`false`: times,
// bytes and memory). A threshold read in the wrong direction is a gate that
// passes when the run got worse.
bool Stage4MetricAtLeast(Stage4Metric metric) noexcept;

// The unit the metric's value and threshold are in: `ms`, `fps`, `bytes` or
// `count`. A figure without its unit is a number two readers can disagree
// about.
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
    // Where the profile's thresholds come from, in one sentence, so a stored
    // report says what it was judged against without the profile file.
    std::string source;
    std::vector<Stage4MetricResult> metrics;
    // The measured-per-title gate: every required metric has a reading on every
    // adapter.
    bool measured_per_title = false;
    // The targets gate as computed, and whether it counted.
    bool targets_met = false;
    bool targets_enforced = false;
    // What the two gates concluded, in one sentence, for the report itself.
    std::string summary;

    bool Empty() const noexcept { return title_id.empty(); }
};

// The one threshold of one metric, in the metric's own unit: milliseconds for
// the frame-time rows, frames per second for the rate rows, bytes for the
// memory and copy rows, a count for the ladder rows.
struct Stage4Target {
    Stage4Metric metric = Stage4Metric::FrameTimeMeanMs;
    double value = 0.0;
};

// The targets one title is measured against.
struct Stage4Targets {
    // The title id the profile belongs to.
    std::string title_id;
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
// halves the frame rate fails and a runner that is merely slow does not.
//
// Any other title id gets the generic profile: every Stage 4 metric must be
// measured, no threshold is set, and the verdict says so. That is the state a
// new title starts in: its numbers are collected before its targets are chosen,
// because a target picked before the first measurement is a guess.
Stage4Targets DefaultStage4Targets(const std::string& title_id);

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

// Whether the verdict passes the gates that counted: the measured-per-title gate
// always, and the targets gate only when `targets_enforced` is set.
bool Stage4Passed(const Stage4Verdict& verdict) noexcept;

// One line naming what failed, for a terminal after the report: the summary when
// the verdict passed, and the failed metrics when it did not.
std::string Stage4FailureText(const Stage4Verdict& verdict);

}  // namespace blackwall::bench
