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
using blackwall::bench::Stage4BudgetTier;
using blackwall::bench::Stage4BudgetTierName;
using blackwall::bench::Stage4BudgetTierTargets;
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
    // report silent about it rather than failing it.
    SX_REQUIRE(targets.targets.size() == 10);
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
    SX_REQUIRE(std::string(Stage4MetricUnit(Stage4Metric::FrameTimeP99Ms)) == "ms");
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
}

void TestCompleteMeasurementPassesBothGates() {
    const TitleMeasurement measurement = CompleteMeasurement("blackwall-synthetic");
    const Stage4Verdict verdict =
        EvaluateStage4(measurement, DefaultStage4Targets(measurement.title_id), true);
    SX_REQUIRE(verdict.measured_per_title);
    SX_REQUIRE(verdict.targets_met);
    SX_REQUIRE(Stage4Passed(verdict));
    SX_REQUIRE(verdict.metrics.size() == 10);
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
        // Frame-time, percentile and rung rows all carry a threshold; the
        // memory and copy rows belong to the harness, not to a tier.
        SX_REQUIRE(targets.targets.size() == 7);
        const Stage4Target* mean = FindTarget(targets, Stage4Metric::FrameTimeMeanMs);
        const Stage4Target* p95 = FindTarget(targets, Stage4Metric::FrameTimeP95Ms);
        const Stage4Target* p99 = FindTarget(targets, Stage4Metric::FrameTimeP99Ms);
        const Stage4Target* rendered = FindTarget(targets, Stage4Metric::RenderedFps);
        const Stage4Target* presented = FindTarget(targets, Stage4Metric::PresentedFps);
        const Stage4Target* rungs = FindTarget(targets, Stage4Metric::LadderRungs);
        const Stage4Target* scaled = FindTarget(targets, Stage4Metric::LadderScaledRungs);
        SX_REQUIRE(mean != nullptr && Near(mean->value, budget.frame_time_mean_ms));
        SX_REQUIRE(p95 != nullptr && Near(p95->value, budget.frame_time_p95_ms));
        SX_REQUIRE(p99 != nullptr && Near(p99->value, budget.frame_time_p99_ms));
        SX_REQUIRE(rendered != nullptr && Near(rendered->value, budget.target_fps));
        SX_REQUIRE(presented != nullptr && Near(presented->value, budget.target_fps));
        SX_REQUIRE(rungs != nullptr && rungs->value == budget.ladder_rungs);
        SX_REQUIRE(scaled != nullptr && scaled->value == budget.ladder_scaled_rungs);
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
    std::printf("test_bench_targets: all checks passed\n");
    return 0;
}
