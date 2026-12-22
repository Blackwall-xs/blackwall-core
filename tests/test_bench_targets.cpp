// M3: the Stage 4 measurement targets and the "measured per title" gate.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "blackwall/bench/benchmark.h"
#include "blackwall/bench/targets.h"
#include "sx_check.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using blackwall::StatusCode;
using blackwall::Status;
using blackwall::XMemAdapterClass;
using blackwall::bench::AdapterMeasurement;
using blackwall::bench::DefaultStage4Targets;
using blackwall::bench::EvaluateStage4;
using blackwall::bench::ParseStage4BudgetTier;
using blackwall::bench::ParseStage4MemoryBand;
using blackwall::bench::Stage4BudgetTier;
using blackwall::bench::Stage4BudgetTierName;
using blackwall::bench::Stage4BudgetTierTargets;
using blackwall::bench::Stage4MemoryBand;
using blackwall::bench::Stage4MemoryBandForDevice;
using blackwall::bench::Stage4MemoryBandForMeasurement;
using blackwall::bench::Stage4FailureText;
using blackwall::bench::Stage4Target;
using blackwall::bench::Stage4TierBudget;
using blackwall::bench::Stage4TierBudgetFor;
using blackwall::bench::Resolution;
using blackwall::bench::ResolutionRungMeasurement;
using blackwall::bench::Stage4Metric;
using blackwall::bench::Stage4MetricAtLeast;
using blackwall::bench::Stage4MetricName;
using blackwall::bench::Stage4MetricResult;
using blackwall::bench::Stage4MetricUnit;
using blackwall::bench::Stage4Passed;
using blackwall::bench::Stage4Targets;
using blackwall::bench::Stage4Verdict;
using blackwall::bench::TitleMeasurement;
using blackwall::bench::WriteTitleJson;
using blackwall::bench::WriteTitleText;

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

const Stage4MetricResult* FindMetric(const Stage4Verdict& verdict, Stage4Metric metric) {
    for (const Stage4MetricResult& row : verdict.metrics) {
        if (row.metric == metric) {
            return &row;
        }
    }
    return nullptr;
}

void AddRung(AdapterMeasurement& adapter, uint32_t width, uint32_t height, Resolution output) {
    ResolutionRungMeasurement rung{};
    rung.internal = Resolution{width, height};
    rung.output = output;
    rung.cache_mode = "warm";
    rung.frame_time.frames = 100;
    rung.frame_time.mean_ms = 5.0;
    rung.frame_time.p95_ms = 7.0;
    rung.frame_time.p99_ms = 9.0;
    rung.rendered.frames = 100;
    rung.rendered.fps = 200.0;
    rung.presented.frames = 100;
    rung.presented.fps = 200.0;
    adapter.rungs.push_back(rung);
}

// An adapter row with a reading of every Stage 4 metric: the state the
// measured-per-title gate exists to recognise.
AdapterMeasurement CompleteAdapter(const std::string& description, double fps) {
    AdapterMeasurement adapter{};
    adapter.description = description;
    adapter.adapter_class = XMemAdapterClass::Discrete;
    adapter.heap_plan = "discrete-staged";
    adapter.needs_staging_copy = true;
    adapter.output_resolution = Resolution{1920, 1080};
    adapter.cache_mode = "warm";
    adapter.frame_time.frames = 100;
    adapter.frame_time.mean_ms = 1000.0 / fps;
    adapter.frame_time.p95_ms = 1.2 * (1000.0 / fps);
    adapter.frame_time.p99_ms = 1.5 * (1000.0 / fps);
    adapter.frame_time.fps = fps;
    adapter.copies.frames = 100;
    adapter.copies.bytes_per_frame_mean = 2ull * 1024ull * 1024ull;
    adapter.rendered.frames = 100;
    adapter.rendered.fps = fps;
    adapter.presented.frames = 100;
    adapter.presented.fps = fps;
    adapter.memory.measured = true;
    adapter.memory.samples = 100;
    adapter.memory.rss_bytes = 48ull * 1024ull * 1024ull;
    adapter.memory.commit_bytes = 56ull * 1024ull * 1024ull;
    adapter.memory.peak_rss_bytes = 64ull * 1024ull * 1024ull;
    adapter.memory.peak_commit_bytes = 80ull * 1024ull * 1024ull;
    // Issue #952: a measured per-frame GPU execution time inside the synthetic
    // profile's and both tiers' GPU time ceilings.
    adapter.gpu_time.measured = true;
    adapter.gpu_time.frames = 100;
    adapter.gpu_time.mean_ms = 4.0;
    adapter.gpu_time.p95_ms = 6.0;
    adapter.gpu_time.max_ms = 8.0;
    AddRung(adapter, 1280, 720, adapter.output_resolution);
    AddRung(adapter, 1920, 1080, adapter.output_resolution);
    AddRung(adapter, 2560, 1440, adapter.output_resolution);
    return adapter;
}

TitleMeasurement CompleteMeasurement(const std::string& title_id) {
    TitleMeasurement measurement{};
    measurement.title_id = title_id;
    measurement.build = "blackwall test (release)";
    measurement.host = "test host";
    measurement.arms = {"frame-loop"};
    measurement.adapters.push_back(CompleteAdapter("test adapter", 200.0));
    return measurement;
}

bool Near(double value, double expected) {
    return std::fabs(value - expected) < 1e-9;
}

const Stage4Target* FindTarget(const Stage4Targets& targets, Stage4Metric metric) {
    for (const Stage4Target& target : targets.targets) {
        if (target.metric == metric) {
            return &target;
        }
    }
    return nullptr;
}

// An adapter row at a chosen frame time and its tail percentiles, with the
// same complete set of readings CompleteAdapter provides.
AdapterMeasurement AdapterAt(double mean_ms, double p95_ms, double p99_ms) {
    AdapterMeasurement adapter = CompleteAdapter("test adapter", 1000.0 / mean_ms);
    adapter.frame_time.mean_ms = mean_ms;
    adapter.frame_time.p95_ms = p95_ms;
    adapter.frame_time.p99_ms = p99_ms;
    adapter.frame_time.fps = 1000.0 / mean_ms;
    adapter.rendered.fps = 1000.0 / mean_ms;
    adapter.presented.fps = 1000.0 / mean_ms;
    return adapter;
}

TitleMeasurement MeasurementAt(double mean_ms, double p95_ms, double p99_ms) {
    TitleMeasurement measurement = CompleteMeasurement("some-title");
    measurement.adapters[0] = AdapterAt(mean_ms, p95_ms, p99_ms);
    return measurement;
}

void TestSyntheticProfileSetsEveryMetric() {
    const Stage4Targets targets = DefaultStage4Targets("blackwall-synthetic");
    SX_REQUIRE(targets.title_id == "blackwall-synthetic");
    SX_REQUIRE(!targets.source.empty());
    // One threshold per Stage 4 metric: a profile that misses one leaves the
    // report silent about it rather than failing it. Issue #952 adds the two
    // GPU time rows, so the profile now sets twelve thresholds.
    SX_REQUIRE(targets.targets.size() == 12);
    SX_REQUIRE(FindTarget(targets, Stage4Metric::GpuTimeMeanMs) != nullptr);
    SX_REQUIRE(FindTarget(targets, Stage4Metric::GpuTimeP95Ms) != nullptr);
}

void TestGenericProfileSetsNoThreshold() {
    const Stage4Targets targets = DefaultStage4Targets("some-new-title");
    SX_REQUIRE(targets.title_id == "some-new-title");
    SX_REQUIRE(targets.targets.empty());
    SX_REQUIRE(!targets.source.empty());
}

void TestMetricNamesUnitsAndDirections() {
    SX_REQUIRE(std::string(Stage4MetricName(Stage4Metric::FrameTimeMeanMs)) == "frame_time_mean_ms");
    SX_REQUIRE(std::string(Stage4MetricName(Stage4Metric::PeakCommitBytes)) == "peak_commit_bytes");
    SX_REQUIRE(std::string(Stage4MetricName(Stage4Metric::LadderScaledRungs)) ==
               "ladder_scaled_rungs");
    SX_REQUIRE(std::string(Stage4MetricName(Stage4Metric::GpuTimeMeanMs)) ==
               "gpu_time_mean_ms");
    SX_REQUIRE(std::string(Stage4MetricName(Stage4Metric::GpuTimeP95Ms)) ==
               "gpu_time_p95_ms");
    SX_REQUIRE(std::string(Stage4MetricUnit(Stage4Metric::FrameTimeP99Ms)) == "ms");
    SX_REQUIRE(std::string(Stage4MetricUnit(Stage4Metric::GpuTimeMeanMs)) == "ms");
    SX_REQUIRE(std::string(Stage4MetricUnit(Stage4Metric::GpuTimeP95Ms)) == "ms");
    SX_REQUIRE(std::string(Stage4MetricUnit(Stage4Metric::PresentedFps)) == "fps");
    SX_REQUIRE(std::string(Stage4MetricUnit(Stage4Metric::BytesCopiedPerFrame)) == "bytes");
    SX_REQUIRE(std::string(Stage4MetricUnit(Stage4Metric::LadderRungs)) == "count");
    // A rate is a floor and a cost is a ceiling: reading either backwards is a
    // gate that passes when the run got worse.
    SX_REQUIRE(Stage4MetricAtLeast(Stage4Metric::RenderedFps));
    SX_REQUIRE(Stage4MetricAtLeast(Stage4Metric::PresentedFps));
    SX_REQUIRE(Stage4MetricAtLeast(Stage4Metric::LadderRungs));
    SX_REQUIRE(!Stage4MetricAtLeast(Stage4Metric::FrameTimeMeanMs));
    SX_REQUIRE(!Stage4MetricAtLeast(Stage4Metric::BytesCopiedPerFrame));
    SX_REQUIRE(!Stage4MetricAtLeast(Stage4Metric::PeakRssBytes));
    SX_REQUIRE(!Stage4MetricAtLeast(Stage4Metric::GpuTimeMeanMs));
    SX_REQUIRE(!Stage4MetricAtLeast(Stage4Metric::GpuTimeP95Ms));
}

void TestCompleteMeasurementPassesBothGates() {
    const TitleMeasurement measurement = CompleteMeasurement("blackwall-synthetic");
    const Stage4Verdict verdict =
        EvaluateStage4(measurement, DefaultStage4Targets(measurement.title_id), true);
    SX_REQUIRE(verdict.measured_per_title);
    SX_REQUIRE(verdict.targets_met);
    SX_REQUIRE(Stage4Passed(verdict));
    SX_REQUIRE(verdict.metrics.size() == 12);
    const Stage4MetricResult* gpu_mean = FindMetric(verdict, Stage4Metric::GpuTimeMeanMs);
    const Stage4MetricResult* gpu_p95 = FindMetric(verdict, Stage4Metric::GpuTimeP95Ms);
    SX_REQUIRE(gpu_mean != nullptr && gpu_mean->measured && gpu_mean->value == 4.0);
    SX_REQUIRE(gpu_p95 != nullptr && gpu_p95->measured && gpu_p95->value == 6.0);
    SX_REQUIRE(gpu_mean->has_target && gpu_mean->target_met);
    SX_REQUIRE(gpu_p95->has_target && gpu_p95->target_met);
    // The worst adapter's ladder is three rungs with two of them at an internal
    // resolution other than the output, which is the floor the profile states.
    const Stage4MetricResult* rungs = FindMetric(verdict, Stage4Metric::LadderRungs);
    SX_REQUIRE(rungs != nullptr && rungs->measured && rungs->value == 3.0);
    const Stage4MetricResult* scaled = FindMetric(verdict, Stage4Metric::LadderScaledRungs);
    SX_REQUIRE(scaled != nullptr && scaled->measured && scaled->value == 2.0);
    SX_REQUIRE(Contains(verdict.summary, "measured per title: PASS"));
    SX_REQUIRE(Contains(verdict.summary, "targets: PASS"));
}

void TestMissingReadingFailsTheMeasuredGate() {
    TitleMeasurement measurement = CompleteMeasurement("blackwall-synthetic");
    measurement.adapters[0].memory.measured = false;
    const Stage4Verdict verdict =
        EvaluateStage4(measurement, DefaultStage4Targets(measurement.title_id), false);
    SX_REQUIRE(!verdict.measured_per_title);
    SX_REQUIRE(!Stage4Passed(verdict));
    const Stage4MetricResult* rss = FindMetric(verdict, Stage4Metric::PeakRssBytes);
    SX_REQUIRE(rss != nullptr && !rss->measured);
    // The note names the adapter that had no reading, because "not measured" on
    // its own does not say which host is missing the number.
    SX_REQUIRE(Contains(rss->note, "test adapter"));
    SX_REQUIRE(Contains(verdict.summary, "FAIL"));
    SX_REQUIRE(Contains(verdict.summary, "peak_rss_bytes"));
}

void TestNoAdapterIsNotACleanRun() {
    TitleMeasurement measurement{};
    measurement.title_id = "blackwall-synthetic";
    const Stage4Verdict verdict =
        EvaluateStage4(measurement, DefaultStage4Targets(measurement.title_id), false);
    SX_REQUIRE(!verdict.measured_per_title);
    SX_REQUIRE(!verdict.targets_met);
    SX_REQUIRE(!Stage4Passed(verdict));
    SX_REQUIRE(Contains(verdict.summary, "no adapter was measured"));
}

void TestTargetMissReportedAndOnlyEnforcedWhenAsked() {
    TitleMeasurement measurement = CompleteMeasurement("blackwall-synthetic");
    // 30 fps is below the profile's 60 fps floor and its 16.667 ms mean frame.
    measurement.adapters[0] = CompleteAdapter("slow adapter", 30.0);
    const Stage4Targets targets = DefaultStage4Targets(measurement.title_id);

    const Stage4Verdict reported = EvaluateStage4(measurement, targets, false);
    SX_REQUIRE(reported.measured_per_title);
    SX_REQUIRE(!reported.targets_met);
    SX_REQUIRE(!reported.targets_enforced);
    // A shared runner is not a measurement host: the miss is reported, and the
    // run passes because the caller did not ask for the thresholds to count.
    SX_REQUIRE(Stage4Passed(reported));
    SX_REQUIRE(Contains(reported.summary, "not enforced on this run"));
    const Stage4MetricResult* fps = FindMetric(reported, Stage4Metric::RenderedFps);
    SX_REQUIRE(fps != nullptr && fps->has_target && !fps->target_met);
    SX_REQUIRE(fps->value == 30.0);

    const Stage4Verdict enforced = EvaluateStage4(measurement, targets, true);
    SX_REQUIRE(!Stage4Passed(enforced));
    SX_REQUIRE(Contains(enforced.summary, "targets: FAIL"));
}

void TestWorstAdapterDecidesTheValue() {
    TitleMeasurement measurement = CompleteMeasurement("blackwall-synthetic");
    measurement.adapters.push_back(CompleteAdapter("fast adapter", 300.0));
    measurement.adapters[0] = CompleteAdapter("slow adapter", 30.0);
    const Stage4Verdict verdict =
        EvaluateStage4(measurement, DefaultStage4Targets(measurement.title_id), false);
    // The floor is the slow adapter's rate and the ceiling is the fast one's
    // copies; a gate a fast adapter passes and a slow one misses has not been
    // passed.
    SX_REQUIRE(FindMetric(verdict, Stage4Metric::RenderedFps)->value == 30.0);
    SX_REQUIRE(FindMetric(verdict, Stage4Metric::FrameTimeMeanMs)->value > 30.0);
    SX_REQUIRE(!verdict.targets_met);
}

void TestGenericTitleNeedsTheMeasurementOnly() {
    TitleMeasurement measurement = CompleteMeasurement("some-new-title");
    const Stage4Targets targets = DefaultStage4Targets(measurement.title_id);
    const Stage4Verdict verdict = EvaluateStage4(measurement, targets, false);
    SX_REQUIRE(verdict.measured_per_title);
    // No thresholds means no targets gate: a vacuous pass would read like a
    // clean run.
    SX_REQUIRE(!verdict.targets_met);
    SX_REQUIRE(Stage4Passed(verdict));
    SX_REQUIRE(Contains(verdict.summary, "no threshold is defined"));
    for (const Stage4MetricResult& row : verdict.metrics) {
        SX_REQUIRE(!row.has_target);
    }

    // Asking for thresholds on a title that has none is not a pass either: the
    // run cannot claim to have met targets that were never written.
    const Stage4Verdict enforced = EvaluateStage4(measurement, targets, true);
    SX_REQUIRE(enforced.measured_per_title);
    SX_REQUIRE(!Stage4Passed(enforced));
    SX_REQUIRE(Contains(enforced.summary, "no threshold profile"));
}

void TestZeroCopyIsAReading() {
    TitleMeasurement measurement = CompleteMeasurement("blackwall-synthetic");
    measurement.adapters[0].copies.bytes_per_frame_mean = 0;
    const Stage4Verdict verdict =
        EvaluateStage4(measurement, DefaultStage4Targets(measurement.title_id), false);
    const Stage4MetricResult* copies = FindMetric(verdict, Stage4Metric::BytesCopiedPerFrame);
    // A frame that copied nothing is a sample of zero, and the gate reads it as
    // one: only a run that took no sample at all is unmeasured.
    SX_REQUIRE(copies != nullptr && copies->measured && copies->value == 0.0);
    SX_REQUIRE(copies->target_met);
    SX_REQUIRE(verdict.measured_per_title);
}

void TestFullResolutionLadderCountsNoScaledRung() {
    TitleMeasurement measurement = CompleteMeasurement("blackwall-synthetic");
    measurement.adapters[0].rungs.clear();
    AddRung(measurement.adapters[0], 1920, 1080, measurement.adapters[0].output_resolution);
    const Stage4Verdict verdict =
        EvaluateStage4(measurement, DefaultStage4Targets(measurement.title_id), false);
    const Stage4MetricResult* scaled = FindMetric(verdict, Stage4Metric::LadderScaledRungs);
    SX_REQUIRE(scaled != nullptr && scaled->measured && scaled->value == 0.0);
    // Zero scaled rungs is a reading, and it is below the two the profile asks
    // for, so the targets gate says so.
    SX_REQUIRE(!scaled->target_met);
    SX_REQUIRE(!verdict.targets_met);
}

void TestVerdictTravelsInBothReports() {
    TitleMeasurement measurement = CompleteMeasurement("blackwall-synthetic");
    measurement.stage4 =
        EvaluateStage4(measurement, DefaultStage4Targets(measurement.title_id), true);

    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    SX_REQUIRE(Contains(json, "\"stage4\""));
    SX_REQUIRE(Contains(json, "\"profile\": \"blackwall-synthetic\""));
    SX_REQUIRE(Contains(json, "\"measured_per_title\": true"));
    SX_REQUIRE(Contains(json, "\"targets_met\": true"));
    SX_REQUIRE(Contains(json, "\"metric\": \"ladder_scaled_rungs\""));
    SX_REQUIRE(Contains(json, "\"unit\": \"ms\""));

    std::string text;
    SX_REQUIRE(WriteTitleText(measurement, text).ok());
    SX_REQUIRE(Contains(text, "stage 4 measurement targets"));
    SX_REQUIRE(Contains(text, "verdict: PASS"));
    SX_REQUIRE(Contains(text, "peak_commit_bytes"));
    SX_REQUIRE(Contains(text, "MiB"));

    // A run that was not evaluated carries no verdict at all, rather than a
    // block that reads like a pass.
    TitleMeasurement unevaluated = CompleteMeasurement("blackwall-synthetic");
    std::string unevaluated_text;
    SX_REQUIRE(WriteTitleText(unevaluated, unevaluated_text).ok());
    SX_REQUIRE(!Contains(unevaluated_text, "stage 4 measurement targets"));
}

void TestUnmeasuredMetricWritesNoValue() {
    TitleMeasurement measurement = CompleteMeasurement("blackwall-synthetic");
    measurement.adapters[0].rungs.clear();
    measurement.stage4 =
        EvaluateStage4(measurement, DefaultStage4Targets(measurement.title_id), false);
    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    // The rung rows are the only unmeasured metrics here: they are written with
    // `"measured": false` and no value member beside them.
    SX_REQUIRE(Contains(json, "\"metric\": \"ladder_rungs\""));
    SX_REQUIRE(Contains(json, "\"measured\": false"));
    SX_REQUIRE(!Contains(json, "\"measured_per_title\": true"));
}

void TestBudgetTiersExposeThresholds() {
    SX_REQUIRE(std::string(Stage4BudgetTierName(Stage4BudgetTier::Fps30)) == "30fps");
    SX_REQUIRE(std::string(Stage4BudgetTierName(Stage4BudgetTier::Fps60)) == "60fps");

    const Stage4TierBudget thirty = Stage4TierBudgetFor(Stage4BudgetTier::Fps30);
    const Stage4TierBudget sixty = Stage4TierBudgetFor(Stage4BudgetTier::Fps60);
    SX_REQUIRE(std::string(thirty.id) == "30fps");
    SX_REQUIRE(std::string(sixty.id) == "60fps");

    // Units: fps floors, ms ceilings, rung counts. The mean ceiling is the
    // frame budget (1000 / fps), p95 is 1.5x it and p99 is 2x it.
    SX_REQUIRE(Near(thirty.target_fps, 30.0));
    SX_REQUIRE(Near(thirty.frame_time_mean_ms, 1000.0 / 30.0));
    SX_REQUIRE(Near(thirty.frame_time_p95_ms, 1.5 * 1000.0 / 30.0));
    SX_REQUIRE(Near(thirty.frame_time_p99_ms, 2.0 * 1000.0 / 30.0));
    SX_REQUIRE(Near(sixty.target_fps, 60.0));
    SX_REQUIRE(Near(sixty.frame_time_mean_ms, 1000.0 / 60.0));
    SX_REQUIRE(Near(sixty.frame_time_p95_ms, 25.0));
    SX_REQUIRE(Near(sixty.frame_time_p99_ms, 2.0 * 1000.0 / 60.0));
    // Issue #952: both tiers set GPU time ceilings at the frame budget for the
    // mean and 1.5x the budget for the p95.
    SX_REQUIRE(Near(thirty.gpu_time_mean_ms, 1000.0 / 30.0));
    SX_REQUIRE(Near(thirty.gpu_time_p95_ms, 1.5 * 1000.0 / 30.0));
    SX_REQUIRE(Near(sixty.gpu_time_mean_ms, 1000.0 / 60.0));
    SX_REQUIRE(Near(sixty.gpu_time_p95_ms, 25.0));
    // A generic tier needs one ladder rung and no scaled rung: the synthetic
    // three-rung ladder is not part of the tier.
    SX_REQUIRE(thirty.ladder_rungs == 1.0 && thirty.ladder_scaled_rungs == 0.0);
    SX_REQUIRE(sixty.ladder_rungs == 1.0 && sixty.ladder_scaled_rungs == 0.0);

    const Stage4BudgetTier tiers[] = {Stage4BudgetTier::Fps30, Stage4BudgetTier::Fps60};
    for (const Stage4BudgetTier tier : tiers) {
        const Stage4TierBudget budget = Stage4TierBudgetFor(tier);
        const Stage4Targets targets = Stage4BudgetTierTargets("any-package", tier);
        SX_REQUIRE(targets.title_id == "any-package");
        SX_REQUIRE(targets.budget_tier == budget.id);
        SX_REQUIRE(Contains(targets.source, budget.id));
        // Frame-time, GPU-time, percentile and rung rows all carry a
        // threshold; the memory and copy rows belong to the harness, not to a
        // tier. Issue #952 adds the two GPU time rows to both tiers.
        SX_REQUIRE(targets.targets.size() == 9);
        const Stage4Target* mean = FindTarget(targets, Stage4Metric::FrameTimeMeanMs);
        const Stage4Target* p95 = FindTarget(targets, Stage4Metric::FrameTimeP95Ms);
        const Stage4Target* p99 = FindTarget(targets, Stage4Metric::FrameTimeP99Ms);
        const Stage4Target* rendered = FindTarget(targets, Stage4Metric::RenderedFps);
        const Stage4Target* presented = FindTarget(targets, Stage4Metric::PresentedFps);
        const Stage4Target* rungs = FindTarget(targets, Stage4Metric::LadderRungs);
        const Stage4Target* scaled = FindTarget(targets, Stage4Metric::LadderScaledRungs);
        const Stage4Target* gpu_mean = FindTarget(targets, Stage4Metric::GpuTimeMeanMs);
        const Stage4Target* gpu_p95 = FindTarget(targets, Stage4Metric::GpuTimeP95Ms);
        SX_REQUIRE(mean != nullptr && Near(mean->value, budget.frame_time_mean_ms));
        SX_REQUIRE(p95 != nullptr && Near(p95->value, budget.frame_time_p95_ms));
        SX_REQUIRE(p99 != nullptr && Near(p99->value, budget.frame_time_p99_ms));
        SX_REQUIRE(rendered != nullptr && Near(rendered->value, budget.target_fps));
        SX_REQUIRE(presented != nullptr && Near(presented->value, budget.target_fps));
        SX_REQUIRE(rungs != nullptr && rungs->value == budget.ladder_rungs);
        SX_REQUIRE(scaled != nullptr && scaled->value == budget.ladder_scaled_rungs);
        SX_REQUIRE(gpu_mean != nullptr && Near(gpu_mean->value, budget.gpu_time_mean_ms));
        SX_REQUIRE(gpu_p95 != nullptr && Near(gpu_p95->value, budget.gpu_time_p95_ms));
        SX_REQUIRE(FindTarget(targets, Stage4Metric::BytesCopiedPerFrame) == nullptr);
        SX_REQUIRE(FindTarget(targets, Stage4Metric::PeakRssBytes) == nullptr);
        SX_REQUIRE(FindTarget(targets, Stage4Metric::PeakCommitBytes) == nullptr);
    }
}

void TestBudgetTierSelectionAndRefusal() {
    Stage4BudgetTier tier = Stage4BudgetTier::Fps60;
    SX_REQUIRE(ParseStage4BudgetTier("30fps", tier).ok());
    SX_REQUIRE(tier == Stage4BudgetTier::Fps30);
    SX_REQUIRE(ParseStage4BudgetTier("60fps", tier).ok());
    SX_REQUIRE(tier == Stage4BudgetTier::Fps60);

    // A well-formed id this build does not define is refused by name, and the
    // caller's tier is left untouched.
    Stage4BudgetTier untouched = Stage4BudgetTier::Fps60;
    const Status unknown = ParseStage4BudgetTier("45fps", untouched);
    SX_REQUIRE(unknown.code == StatusCode::InvalidArgument);
    SX_REQUIRE(Contains(unknown.message, "unknown"));
    SX_REQUIRE(Contains(unknown.message, "45fps"));
    SX_REQUIRE(Contains(unknown.message, "30fps"));
    SX_REQUIRE(Contains(unknown.message, "60fps"));
    SX_REQUIRE(untouched == Stage4BudgetTier::Fps60);

    const char* malformed[] = {"", "30", "fps", "30fpsx", "thirtyfps", " 30fps",
                               "30FPS", "-30fps", "30.0fps"};
    for (const char* text : malformed) {
        Stage4BudgetTier kept = Stage4BudgetTier::Fps30;
        const Status status = ParseStage4BudgetTier(text, kept);
        SX_REQUIRE(status.code == StatusCode::InvalidArgument);
        SX_REQUIRE(Contains(status.message, "malformed"));
        SX_REQUIRE(Contains(status.message, text));
        SX_REQUIRE(Contains(status.message, "30fps"));
        SX_REQUIRE(Contains(status.message, "60fps"));
        SX_REQUIRE(kept == Stage4BudgetTier::Fps30);
    }

    // A tier applies to any title id, and it wins over the synthetic profile
    // when selected for the synthetic id too.
    const Stage4Targets generic = Stage4BudgetTierTargets("some-new-title", Stage4BudgetTier::Fps30);
    SX_REQUIRE(generic.title_id == "some-new-title");
    SX_REQUIRE(generic.budget_tier == "30fps");
    const Stage4Targets over_synthetic =
        Stage4BudgetTierTargets("blackwall-synthetic", Stage4BudgetTier::Fps30);
    SX_REQUIRE(over_synthetic.budget_tier == "30fps");
    SX_REQUIRE(FindTarget(over_synthetic, Stage4Metric::LadderRungs)->value == 1.0);
    SX_REQUIRE(DefaultStage4Targets("blackwall-synthetic").budget_tier.empty());
}

void TestBudgetTierThresholdPassAndFail() {
    const Stage4Targets thirty = Stage4BudgetTierTargets("some-title", Stage4BudgetTier::Fps30);
    const Stage4Targets sixty = Stage4BudgetTierTargets("some-title", Stage4BudgetTier::Fps60);

    // A 30 fps run that holds its budget passes the 30 fps tier and misses the
    // 60 fps tier on every frame-time and rate row.
    TitleMeasurement run30 = MeasurementAt(33.0, 49.0, 65.0);
    const Stage4Verdict at30 = EvaluateStage4(run30, thirty, true);
    SX_REQUIRE(at30.measured_per_title);
    SX_REQUIRE(at30.targets_met);
    SX_REQUIRE(Stage4Passed(at30));
    const Stage4Verdict at30_vs_60 = EvaluateStage4(run30, sixty, true);
    SX_REQUIRE(!at30_vs_60.targets_met);
    SX_REQUIRE(!Stage4Passed(at30_vs_60));
    SX_REQUIRE(!FindMetric(at30_vs_60, Stage4Metric::FrameTimeMeanMs)->target_met);
    SX_REQUIRE(!FindMetric(at30_vs_60, Stage4Metric::FrameTimeP95Ms)->target_met);
    SX_REQUIRE(!FindMetric(at30_vs_60, Stage4Metric::FrameTimeP99Ms)->target_met);
    SX_REQUIRE(!FindMetric(at30_vs_60, Stage4Metric::RenderedFps)->target_met);
    SX_REQUIRE(!FindMetric(at30_vs_60, Stage4Metric::PresentedFps)->target_met);

    // A 60 fps run passes the 60 fps tier.
    TitleMeasurement run60 = MeasurementAt(16.0, 24.0, 32.0);
    const Stage4Verdict at60 = EvaluateStage4(run60, sixty, true);
    SX_REQUIRE(at60.measured_per_title);
    SX_REQUIRE(at60.targets_met);
    SX_REQUIRE(Stage4Passed(at60));

    // Each ceiling and floor of the 30 fps tier can fail the run on its own.
    struct Miss {
        double mean_ms;
        double p95_ms;
        double p99_ms;
        Stage4Metric metric;
    };
    const Miss misses[] = {
        {34.0, 49.0, 65.0, Stage4Metric::FrameTimeMeanMs},
        {32.0, 51.0, 65.0, Stage4Metric::FrameTimeP95Ms},
        {32.0, 49.0, 67.0, Stage4Metric::FrameTimeP99Ms},
    };
    for (const Miss& miss : misses) {
        const TitleMeasurement slow = MeasurementAt(miss.mean_ms, miss.p95_ms, miss.p99_ms);
        const Stage4Verdict verdict = EvaluateStage4(slow, thirty, true);
        SX_REQUIRE(verdict.measured_per_title);
        SX_REQUIRE(!verdict.targets_met);
        SX_REQUIRE(!Stage4Passed(verdict));
        const Stage4MetricResult* row = FindMetric(verdict, miss.metric);
        SX_REQUIRE(row != nullptr && row->has_target && !row->target_met);
        // The unthresholded memory and copy rows are measured without a target.
        const Stage4MetricResult* copies = FindMetric(verdict, Stage4Metric::BytesCopiedPerFrame);
        SX_REQUIRE(copies != nullptr && copies->measured && !copies->has_target);
    }

    // A rate below the tier floor fails while the frame-time rows stay inside
    // their ceilings: a dropped present is a failed floor, not a time miss.
    TitleMeasurement paced = MeasurementAt(32.0, 49.0, 65.0);
    paced.adapters[0].rendered.fps = 29.0;
    paced.adapters[0].presented.fps = 29.0;
    const Stage4Verdict paced_verdict = EvaluateStage4(paced, thirty, true);
    SX_REQUIRE(paced_verdict.measured_per_title);
    SX_REQUIRE(!paced_verdict.targets_met);
    SX_REQUIRE(!Stage4Passed(paced_verdict));
    SX_REQUIRE(FindMetric(paced_verdict, Stage4Metric::FrameTimeMeanMs)->target_met);
    SX_REQUIRE(!FindMetric(paced_verdict, Stage4Metric::RenderedFps)->target_met);
    SX_REQUIRE(!FindMetric(paced_verdict, Stage4Metric::PresentedFps)->target_met);
}

void TestBudgetTierDoesNotNeedTheSyntheticLadder() {
    // One rung at the output resolution: no scaled rung, no three-rung ladder.
    // The tier accepts it; the synthetic profile misses on the rung floors.
    TitleMeasurement single = MeasurementAt(16.0, 24.0, 32.0);
    single.title_id = "blackwall-synthetic";
    single.adapters[0].rungs.clear();
    AddRung(single.adapters[0], 1920, 1080, single.adapters[0].output_resolution);

    const Stage4Targets sixty =
        Stage4BudgetTierTargets("blackwall-synthetic", Stage4BudgetTier::Fps60);
    const Stage4Verdict tier_verdict = EvaluateStage4(single, sixty, true);
    SX_REQUIRE(tier_verdict.measured_per_title);
    SX_REQUIRE(tier_verdict.targets_met);
    SX_REQUIRE(Stage4Passed(tier_verdict));
    SX_REQUIRE(FindMetric(tier_verdict, Stage4Metric::LadderRungs)->value == 1.0);
    SX_REQUIRE(FindMetric(tier_verdict, Stage4Metric::LadderScaledRungs)->value == 0.0);
    SX_REQUIRE(FindMetric(tier_verdict, Stage4Metric::LadderScaledRungs)->target_met);

    const Stage4Verdict synthetic = EvaluateStage4(single, DefaultStage4Targets("blackwall-synthetic"), true);
    SX_REQUIRE(synthetic.measured_per_title);
    SX_REQUIRE(!synthetic.targets_met);
    SX_REQUIRE(!FindMetric(synthetic, Stage4Metric::LadderRungs)->target_met);
    SX_REQUIRE(!FindMetric(synthetic, Stage4Metric::LadderScaledRungs)->target_met);
}

void TestBudgetTierTravelsInBothReports() {
    TitleMeasurement measurement = MeasurementAt(33.0, 49.0, 65.0);
    measurement.title_id = "some-title";
    measurement.stage4 = EvaluateStage4(
        measurement, Stage4BudgetTierTargets("some-title", Stage4BudgetTier::Fps30), true);
    SX_REQUIRE(measurement.stage4.budget_tier == "30fps");
    SX_REQUIRE(Contains(measurement.stage4.summary, "budget tier: 30fps"));

    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    SX_REQUIRE(Contains(json, "\"budget_tier\": \"30fps\""));
    SX_REQUIRE(Contains(json, "\"profile\": \"some-title\""));

    std::string text;
    SX_REQUIRE(WriteTitleText(measurement, text).ok());
    SX_REQUIRE(Contains(text, "budget_tier: 30fps"));
    SX_REQUIRE(Contains(text, "verdict: PASS"));

    // A report judged against a title-id profile carries an empty tier.
    TitleMeasurement plain = CompleteMeasurement("blackwall-synthetic");
    plain.stage4 =
        EvaluateStage4(plain, DefaultStage4Targets(plain.title_id), true);
    std::string plain_json;
    SX_REQUIRE(WriteTitleJson(plain, plain_json).ok());
    SX_REQUIRE(Contains(plain_json, "\"budget_tier\": \"\""));
    std::string plain_text;
    SX_REQUIRE(WriteTitleText(plain, plain_text).ok());
    SX_REQUIRE(!Contains(plain_text, "budget_tier:"));
}

void TestMemoryBandCeilingsComeFromTheBandPolicy() {
    // Issue #755: the three cost ceilings of a tier come from the memory policy
    // of the selected band, and no published VRAM selects no band.
    const Stage4MemoryBand band = Stage4MemoryBandForDevice(16ull * 1024ull * 1024ull * 1024ull);
    SX_REQUIRE(band.has_band);
    SX_REQUIRE(band.band == blackwall::gpu::VramBand::k16GiBPlus);
    SX_REQUIRE(!Stage4MemoryBandForDevice(0).has_band);

    const blackwall::gpu::MemoryBudgetPolicy policy =
        blackwall::gpu::MemoryBudgetPolicyForBand(band.band);
    const Stage4TierBudget budget = Stage4TierBudgetFor(Stage4BudgetTier::Fps60, band);
    SX_REQUIRE(budget.has_memory_band);
    SX_REQUIRE(Near(budget.bytes_copied_per_frame, static_cast<double>(policy.limits.gpu_bytes)));
    SX_REQUIRE(Near(budget.peak_rss_bytes, static_cast<double>(policy.limits.rss_bytes)));
    SX_REQUIRE(Near(budget.peak_commit_bytes, static_cast<double>(policy.limits.commit_bytes)));

    const Stage4Targets targets =
        Stage4BudgetTierTargets("any-package", Stage4BudgetTier::Fps60, band);
    SX_REQUIRE(targets.has_memory_band);
    SX_REQUIRE(targets.memory_band == band.band);
    SX_REQUIRE(targets.targets.size() == 12);
    SX_REQUIRE(Contains(targets.source, "16gib-plus"));
    const Stage4Target* copies = FindTarget(targets, Stage4Metric::BytesCopiedPerFrame);
    const Stage4Target* rss = FindTarget(targets, Stage4Metric::PeakRssBytes);
    const Stage4Target* commit = FindTarget(targets, Stage4Metric::PeakCommitBytes);
    SX_REQUIRE(copies != nullptr &&
               Near(copies->value, static_cast<double>(policy.limits.gpu_bytes)));
    SX_REQUIRE(rss != nullptr && Near(rss->value, static_cast<double>(policy.limits.rss_bytes)));
    SX_REQUIRE(commit != nullptr &&
               Near(commit->value, static_cast<double>(policy.limits.commit_bytes)));

    // A second band moves all three ceilings: the policy is per band.
    const Stage4MemoryBand low = Stage4MemoryBandForDevice(1ull * 1024ull * 1024ull * 1024ull);
    SX_REQUIRE(low.has_band && low.band == blackwall::gpu::VramBand::kUnder4GiB);
    const Stage4Targets low_targets =
        Stage4BudgetTierTargets("any-package", Stage4BudgetTier::Fps60, low);
    SX_REQUIRE(FindTarget(low_targets, Stage4Metric::PeakRssBytes)->value <
               FindTarget(targets, Stage4Metric::PeakRssBytes)->value);
    SX_REQUIRE(FindTarget(low_targets, Stage4Metric::PeakCommitBytes)->value <
               FindTarget(targets, Stage4Metric::PeakCommitBytes)->value);
    SX_REQUIRE(FindTarget(low_targets, Stage4Metric::BytesCopiedPerFrame)->value <
               FindTarget(targets, Stage4Metric::BytesCopiedPerFrame)->value);
}

void TestTierWithoutBandMeasuresTheThreeRows() {
    // A tier with no band still measures the three cost rows and invents no
    // ceiling for them.
    const Stage4Targets targets = Stage4BudgetTierTargets("some-title", Stage4BudgetTier::Fps30);
    SX_REQUIRE(!targets.has_memory_band);
    SX_REQUIRE(targets.targets.size() == 9);
    const Stage4TierBudget budget = Stage4TierBudgetFor(Stage4BudgetTier::Fps30);
    SX_REQUIRE(!budget.has_memory_band);
    SX_REQUIRE(budget.bytes_copied_per_frame == 0.0 && budget.peak_rss_bytes == 0.0 &&
               budget.peak_commit_bytes == 0.0);

    TitleMeasurement run = MeasurementAt(32.0, 49.0, 65.0);
    const Stage4Verdict verdict = EvaluateStage4(run, targets, true);
    SX_REQUIRE(verdict.memory_band.empty());
    for (const Stage4Metric metric : {Stage4Metric::BytesCopiedPerFrame,
                                      Stage4Metric::PeakRssBytes,
                                      Stage4Metric::PeakCommitBytes}) {
        const Stage4MetricResult* row = FindMetric(verdict, metric);
        SX_REQUIRE(row != nullptr && row->measured && !row->has_target);
    }
    SX_REQUIRE(verdict.targets_met);
}

void TestMemoryBandSelection() {
    const Stage4MemoryBand option =
        Stage4MemoryBandForDevice(16ull * 1024ull * 1024ull * 1024ull);
    // No adapter publishes VRAM: the documented band option, or no band when
    // the caller named none.
    TitleMeasurement none = CompleteMeasurement("some-title");
    none.adapters[0].dedicated_video_memory = 0;
    SX_REQUIRE(!Stage4MemoryBandForMeasurement(none, Stage4MemoryBand{}).has_band);
    const Stage4MemoryBand from_option = Stage4MemoryBandForMeasurement(none, option);
    SX_REQUIRE(from_option.has_band);
    SX_REQUIRE(from_option.band == blackwall::gpu::VramBand::k16GiBPlus);

    // An adapter that publishes dedicated VRAM selects its own band, and the
    // narrowest adapter decides when the report covers several.
    none.adapters[0].dedicated_video_memory = 8ull * 1024ull * 1024ull * 1024ull;
    const Stage4MemoryBand from_adapter = Stage4MemoryBandForMeasurement(none, option);
    SX_REQUIRE(from_adapter.has_band);
    SX_REQUIRE(from_adapter.band == blackwall::gpu::VramBand::k6To10GiB);
    none.adapters.push_back(CompleteAdapter("small card", 200.0));
    none.adapters[1].dedicated_video_memory = 4ull * 1024ull * 1024ull * 1024ull;
    const Stage4MemoryBand narrowest = Stage4MemoryBandForMeasurement(none, option);
    SX_REQUIRE(narrowest.has_band);
    SX_REQUIRE(narrowest.band == blackwall::gpu::VramBand::k4To6GiB);
}

void TestParseMemoryBand() {
    const char* names[] = {"under-4gib", "4to6gib", "6to10gib", "10to16gib", "16gib-plus"};
    for (const char* name : names) {
        Stage4MemoryBand band{};
        SX_REQUIRE(ParseStage4MemoryBand(name, band).ok());
        SX_REQUIRE(band.has_band);
        SX_REQUIRE(std::string(blackwall::gpu::VramBandName(band.band)) == name);
    }
    const char* refused[] = {"", "16gib", "16GiB-plus", "under4gib", "unknown"};
    for (const char* text : refused) {
        Stage4MemoryBand kept = Stage4MemoryBandForDevice(1ull * 1024ull * 1024ull * 1024ull);
        const Status status = ParseStage4MemoryBand(text, kept);
        SX_REQUIRE(status.code == StatusCode::InvalidArgument);
        SX_REQUIRE(Contains(status.message, text));
        SX_REQUIRE(Contains(status.message, "16gib-plus"));
        SX_REQUIRE(kept.has_band);
        SX_REQUIRE(kept.band == blackwall::gpu::VramBand::kUnder4GiB);
    }
}

void TestMemoryBandFailFlipsTargetsMet() {
    // 8 GiB of dedicated VRAM selects the 6to10gib band: RSS 4 GiB, commit
    // 6 GiB, tracked GPU 4 GiB.
    const Stage4MemoryBand band = Stage4MemoryBandForDevice(8ull * 1024ull * 1024ull * 1024ull);
    const Stage4Targets targets =
        Stage4BudgetTierTargets("some-title", Stage4BudgetTier::Fps60, band);
    TitleMeasurement run = MeasurementAt(16.0, 24.0, 32.0);
    run.adapters[0].dedicated_video_memory = 8ull * 1024ull * 1024ull * 1024ull;
    run.adapters[0].memory.tracked_gpu_bytes = 1ull * 1024ull * 1024ull * 1024ull;
    run.adapters[0].memory.peak_tracked_gpu_bytes = 1ull * 1024ull * 1024ull * 1024ull;

    const Stage4Verdict passing = EvaluateStage4(run, targets, true);
    SX_REQUIRE(passing.has_memory_budget);
    SX_REQUIRE(passing.memory_budget.overall == blackwall::gpu::MemoryBudgetStatus::kPass);
    SX_REQUIRE(passing.memory_band == "6to10gib");
    SX_REQUIRE(passing.targets_met);
    SX_REQUIRE(Stage4Passed(passing));
    const Stage4MetricResult* copies = FindMetric(passing, Stage4Metric::BytesCopiedPerFrame);
    SX_REQUIRE(copies != nullptr && copies->has_target && copies->target_met);
    SX_REQUIRE(Near(copies->target, static_cast<double>(4ull * blackwall::gpu::kMemoryBudgetGiB)));
    SX_REQUIRE(FindMetric(passing, Stage4Metric::PeakRssBytes)->target_met);
    SX_REQUIRE(FindMetric(passing, Stage4Metric::PeakCommitBytes)->target_met);

    // A tracked GPU allocation above the band's GPU ceiling fails the band
    // while every metric row stays inside its ceiling: the targets gate cannot
    // be met, because the memory band status is a gate input.
    run.adapters[0].memory.peak_tracked_gpu_bytes = 5ull * blackwall::gpu::kMemoryBudgetGiB;
    const Stage4Verdict failed = EvaluateStage4(run, targets, true);
    SX_REQUIRE(failed.memory_budget.overall == blackwall::gpu::MemoryBudgetStatus::kFail);
    SX_REQUIRE(failed.memory_budget.gpu == blackwall::gpu::MemoryBudgetStatus::kFail);
    SX_REQUIRE(!failed.targets_met);
    SX_REQUIRE(!Stage4Passed(failed));
    SX_REQUIRE(Contains(failed.summary, "memory band 6to10gib status is fail (gpu)"));
    for (const Stage4MetricResult& row : failed.metrics) {
        SX_REQUIRE(!row.has_target || row.target_met);
    }
    SX_REQUIRE(Contains(Stage4FailureText(failed),
                        "memory_budget: band 6to10gib status fail (gpu)"));

    // Reported and not enforced: targets_met is still false and the run passes
    // because the caller did not ask for the thresholds to count.
    const Stage4Verdict reported = EvaluateStage4(run, targets, false);
    SX_REQUIRE(!reported.targets_met);
    SX_REQUIRE(Stage4Passed(reported));
    SX_REQUIRE(Contains(reported.summary, "not enforced on this run"));
}

void TestBandOptionGovernsUnpublishedVram() {
    // A host that publishes no dedicated VRAM is judged at the band option:
    // the option supplies both the three ceilings and the band the memory
    // budget status is evaluated at.
    const Stage4MemoryBand high =
        Stage4MemoryBandForDevice(16ull * 1024ull * 1024ull * 1024ull);
    const Stage4MemoryBand low =
        Stage4MemoryBandForDevice(1ull * 1024ull * 1024ull * 1024ull);
    const Stage4Targets high_targets =
        Stage4BudgetTierTargets("some-title", Stage4BudgetTier::Fps60, high);
    const Stage4Targets low_targets =
        Stage4BudgetTierTargets("some-title", Stage4BudgetTier::Fps60, low);

    TitleMeasurement run = MeasurementAt(16.0, 24.0, 32.0);
    run.adapters[0].dedicated_video_memory = 0;
    // 5 GiB peak RSS is inside the 16gib-plus RSS ceiling (8 GiB) and above
    // the under-4gib one (2 GiB).
    run.adapters[0].memory.rss_bytes = 5ull * blackwall::gpu::kMemoryBudgetGiB;
    run.adapters[0].memory.peak_rss_bytes = 5ull * blackwall::gpu::kMemoryBudgetGiB;

    const Stage4Verdict at_high = EvaluateStage4(run, high_targets, true);
    SX_REQUIRE(at_high.memory_budget.band == blackwall::gpu::VramBand::k16GiBPlus);
    SX_REQUIRE(at_high.memory_budget.overall == blackwall::gpu::MemoryBudgetStatus::kPass);
    SX_REQUIRE(at_high.memory_band == "16gib-plus");
    SX_REQUIRE(FindMetric(at_high, Stage4Metric::PeakRssBytes)->target_met);
    SX_REQUIRE(at_high.targets_met);
    SX_REQUIRE(Stage4Passed(at_high));

    const Stage4Verdict at_low = EvaluateStage4(run, low_targets, true);
    SX_REQUIRE(at_low.memory_budget.band == blackwall::gpu::VramBand::kUnder4GiB);
    SX_REQUIRE(at_low.memory_budget.rss == blackwall::gpu::MemoryBudgetStatus::kFail);
    SX_REQUIRE(at_low.memory_band == "under-4gib");
    SX_REQUIRE(!FindMetric(at_low, Stage4Metric::PeakRssBytes)->target_met);
    SX_REQUIRE(!at_low.targets_met);
    SX_REQUIRE(!Stage4Passed(at_low));
    SX_REQUIRE(Contains(at_low.summary, "memory band under-4gib status is fail (rss)"));
}

void TestGpuTimeRowsUseTierCeilingsAndNamedReasons() {
    // Issue #952: both tiers threshold the two GPU time rows at most, and a
    // reading above a ceiling misses that row while the others stay met.
    const Stage4Targets thirty = Stage4BudgetTierTargets("some-title", Stage4BudgetTier::Fps30);
    const Stage4Targets sixty = Stage4BudgetTierTargets("some-title", Stage4BudgetTier::Fps60);
    TitleMeasurement run = MeasurementAt(16.0, 24.0, 32.0);
    run.adapters[0].gpu_time.mean_ms = 15.0;
    run.adapters[0].gpu_time.p95_ms = 24.0;

    const Stage4Verdict pass = EvaluateStage4(run, thirty, true);
    SX_REQUIRE(pass.measured_per_title);
    SX_REQUIRE(pass.targets_met);
    SX_REQUIRE(FindMetric(pass, Stage4Metric::GpuTimeMeanMs)->at_least == false);
    SX_REQUIRE(FindMetric(pass, Stage4Metric::GpuTimeP95Ms)->at_least == false);
    SX_REQUIRE(Contains(pass.summary, "targets: PASS"));

    run.adapters[0].gpu_time.p95_ms = 26000.0 / 1000.0;
    const Stage4Verdict p95_miss = EvaluateStage4(run, sixty, true);
    SX_REQUIRE(p95_miss.measured_per_title);
    SX_REQUIRE(!p95_miss.targets_met);
    const Stage4MetricResult* gpu_p95 = FindMetric(p95_miss, Stage4Metric::GpuTimeP95Ms);
    const Stage4MetricResult* gpu_mean = FindMetric(p95_miss, Stage4Metric::GpuTimeMeanMs);
    SX_REQUIRE(gpu_p95 != nullptr && gpu_p95->has_target && !gpu_p95->target_met);
    SX_REQUIRE(gpu_mean != nullptr && gpu_mean->has_target && gpu_mean->target_met);
    SX_REQUIRE(!Stage4Passed(p95_miss));

    // A missed GPU mean ceiling misses too, and the 30fps tier accepts both
    // GPU time values that the 60fps tier refuses.
    run.adapters[0].gpu_time.mean_ms = 30.0;
    run.adapters[0].gpu_time.p95_ms = 40.0;
    const Stage4Verdict at_30_gpu = EvaluateStage4(run, thirty, true);
    SX_REQUIRE(FindMetric(at_30_gpu, Stage4Metric::GpuTimeMeanMs)->target_met);
    SX_REQUIRE(FindMetric(at_30_gpu, Stage4Metric::GpuTimeP95Ms)->target_met);
    const Stage4Verdict at_60_gpu = EvaluateStage4(run, sixty, true);
    SX_REQUIRE(!FindMetric(at_60_gpu, Stage4Metric::GpuTimeMeanMs)->target_met);
    SX_REQUIRE(!FindMetric(at_60_gpu, Stage4Metric::GpuTimeP95Ms)->target_met);
    run.adapters[0].gpu_time.mean_ms = 40.0;
    run.adapters[0].gpu_time.p95_ms = 40.0;
    SX_REQUIRE(!FindMetric(EvaluateStage4(run, thirty, true), Stage4Metric::GpuTimeMeanMs)->target_met);
    SX_REQUIRE(FindMetric(EvaluateStage4(run, thirty, true), Stage4Metric::GpuTimeP95Ms)->target_met);

    // A row with no GPU time reading is unmeasured with a reason naming the
    // missing reading instead of a value of zero.
    TitleMeasurement no_gpu = CompleteMeasurement("some-title");
    no_gpu.adapters[0].gpu_time = blackwall::bench::Stage4GpuTime{};
    const Stage4Verdict missing = EvaluateStage4(no_gpu, sixty, false);
    SX_REQUIRE(!missing.measured_per_title);
    for (const Stage4Metric metric :
         {Stage4Metric::GpuTimeMeanMs, Stage4Metric::GpuTimeP95Ms}) {
        const Stage4MetricResult* row = FindMetric(missing, metric);
        SX_REQUIRE(row != nullptr && !row->measured);
        SX_REQUIRE(Contains(row->note, "GPU execution time"));
        SX_REQUIRE(Contains(row->note, "test adapter"));
    }
}

}  // namespace

int main() {
    TestSyntheticProfileSetsEveryMetric();
    TestGenericProfileSetsNoThreshold();
    TestMetricNamesUnitsAndDirections();
    TestCompleteMeasurementPassesBothGates();
    TestMissingReadingFailsTheMeasuredGate();
    TestNoAdapterIsNotACleanRun();
    TestTargetMissReportedAndOnlyEnforcedWhenAsked();
    TestWorstAdapterDecidesTheValue();
    TestGenericTitleNeedsTheMeasurementOnly();
    TestZeroCopyIsAReading();
    TestFullResolutionLadderCountsNoScaledRung();
    TestVerdictTravelsInBothReports();
    TestUnmeasuredMetricWritesNoValue();
    TestBudgetTiersExposeThresholds();
    TestBudgetTierSelectionAndRefusal();
    TestBudgetTierThresholdPassAndFail();
    TestBudgetTierDoesNotNeedTheSyntheticLadder();
    TestBudgetTierTravelsInBothReports();
    TestMemoryBandCeilingsComeFromTheBandPolicy();
    TestTierWithoutBandMeasuresTheThreeRows();
    TestMemoryBandSelection();
    TestParseMemoryBand();
    TestMemoryBandFailFlipsTargetsMet();
    TestBandOptionGovernsUnpublishedVram();
    TestGpuTimeRowsUseTierCeilingsAndNamedReasons();
    std::printf("test_bench_targets: all checks passed\n");
    return 0;
}
