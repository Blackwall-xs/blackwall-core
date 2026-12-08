// M3: the Stage 4 measurement targets and the "measured per title" gate.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "blackwall/bench/benchmark.h"
#include "blackwall/bench/targets.h"
#include "sx_check.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

using blackwall::XMemAdapterClass;
using blackwall::bench::AdapterMeasurement;
using blackwall::bench::DefaultStage4Targets;
using blackwall::bench::EvaluateStage4;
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
    std::printf("test_bench_targets: all checks passed\n");
    return 0;
}
