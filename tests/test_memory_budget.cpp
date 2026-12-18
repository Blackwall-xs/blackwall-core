// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #582: memory budget metrics, generic VRAM-band budgets and the
// long-run growth check. Device-free. Covers the band classification and its
// boundaries, the pass/warn/fail thresholds including the exact limits, the
// budget evaluation at the larger of current and peak, the monotonic growth
// math and the tracker (growth flagged, freed allocations not flagged), the
// frame report's memory object and Stage 4 memory budget block, and the session
// record's memory fields, band status and growth drift.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "blackwall/bench/benchmark.h"
#include "blackwall/bench/playability.h"
#include "blackwall/bench/targets.h"
#include "blackwall/gpu/coherence.h"
#include "blackwall/runtime/memory_telemetry.h"
#include "blackwall/runtime/run_evidence.h"
#include "sx_check.h"

namespace {

using blackwall::MemoryGrowthReport;
using blackwall::MemoryGrowthSample;
using blackwall::MemoryGrowthTracker;
using blackwall::MemoryMetricDrift;
using blackwall::MemoryTelemetry;
using blackwall::RunEvidenceAccumulator;
using blackwall::RunEvidenceConfig;
using blackwall::XMemAdapterClass;
using blackwall::bench::AdapterMeasurement;
using blackwall::bench::DefaultStage4Targets;
using blackwall::bench::EvaluateStage4;
using blackwall::bench::PlayabilityStatus;
using blackwall::bench::PlayabilityTier;
using blackwall::bench::ProcessMemoryReport;
using blackwall::bench::Resolution;
using blackwall::bench::Stage4Verdict;
using blackwall::bench::TitleMeasurement;
using blackwall::bench::VerifyPlayabilityEvidence;
using blackwall::bench::WriteTitleJson;
using blackwall::bench::WriteTitleText;
using blackwall::gpu::ClassifyMemoryBudget;
using blackwall::gpu::ClassifyVramBand;
using blackwall::gpu::EvaluateMemoryBudget;
using blackwall::gpu::kMemoryBudgetGiB;
using blackwall::gpu::MemoryBudgetMeasurement;
using blackwall::gpu::MemoryBudgetPolicy;
using blackwall::gpu::MemoryBudgetPolicyForBand;
using blackwall::gpu::MemoryBudgetPolicyForDevice;
using blackwall::gpu::MemoryBudgetStatus;
using blackwall::gpu::MemoryBudgetStatusName;
using blackwall::gpu::MemoryBudgetUsage;
using blackwall::gpu::VramBand;
using blackwall::gpu::VramBandName;

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kGiB = kMemoryBudgetGiB;

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

uint32_t Rank(MemoryBudgetStatus status) {
    return static_cast<uint32_t>(status);
}

void TestBandClassificationBoundaries() {
    // Unknown (zero), UMA and software adapters report no dedicated VRAM and
    // fall to the lowest band rather than the highest.
    SX_REQUIRE(ClassifyVramBand(0) == VramBand::kUnder4GiB);
    SX_REQUIRE(ClassifyVramBand(1) == VramBand::kUnder4GiB);
    SX_REQUIRE(ClassifyVramBand(4 * kGiB - 1) == VramBand::kUnder4GiB);
    SX_REQUIRE(ClassifyVramBand(4 * kGiB) == VramBand::k4To6GiB);
    SX_REQUIRE(ClassifyVramBand(6 * kGiB - 1) == VramBand::k4To6GiB);
    SX_REQUIRE(ClassifyVramBand(6 * kGiB) == VramBand::k6To10GiB);
    SX_REQUIRE(ClassifyVramBand(10 * kGiB - 1) == VramBand::k6To10GiB);
    SX_REQUIRE(ClassifyVramBand(10 * kGiB) == VramBand::k10To16GiB);
    SX_REQUIRE(ClassifyVramBand(16 * kGiB - 1) == VramBand::k10To16GiB);
    SX_REQUIRE(ClassifyVramBand(16 * kGiB) == VramBand::k16GiBPlus);
    SX_REQUIRE(ClassifyVramBand(64 * kGiB) == VramBand::k16GiBPlus);

    SX_REQUIRE(std::string(VramBandName(VramBand::kUnder4GiB)) == "under-4gib");
    SX_REQUIRE(std::string(VramBandName(VramBand::k4To6GiB)) == "4to6gib");
    SX_REQUIRE(std::string(VramBandName(VramBand::k6To10GiB)) == "6to10gib");
    SX_REQUIRE(std::string(VramBandName(VramBand::k10To16GiB)) == "10to16gib");
    SX_REQUIRE(std::string(VramBandName(VramBand::k16GiBPlus)) == "16gib-plus");
    SX_REQUIRE(std::string(MemoryBudgetStatusName(MemoryBudgetStatus::kPass)) == "pass");
    SX_REQUIRE(std::string(MemoryBudgetStatusName(MemoryBudgetStatus::kWarn)) == "warn");
    SX_REQUIRE(std::string(MemoryBudgetStatusName(MemoryBudgetStatus::kFail)) == "fail");
}

void TestBandLimitsTable() {
    const MemoryBudgetPolicy under = MemoryBudgetPolicyForBand(VramBand::kUnder4GiB);
    SX_REQUIRE(under.limits.rss_bytes == 2 * kGiB);
    SX_REQUIRE(under.limits.commit_bytes == 3 * kGiB);
    SX_REQUIRE(under.limits.gpu_bytes == 1 * kGiB);
    SX_REQUIRE(under.warn_permille == 800);

    const MemoryBudgetPolicy four = MemoryBudgetPolicyForBand(VramBand::k4To6GiB);
    SX_REQUIRE(four.limits.rss_bytes == 3 * kGiB);
    SX_REQUIRE(four.limits.commit_bytes == 4 * kGiB);
    SX_REQUIRE(four.limits.gpu_bytes == 2 * kGiB);

    const MemoryBudgetPolicy six = MemoryBudgetPolicyForBand(VramBand::k6To10GiB);
    SX_REQUIRE(six.limits.rss_bytes == 4 * kGiB);
    SX_REQUIRE(six.limits.commit_bytes == 6 * kGiB);
    SX_REQUIRE(six.limits.gpu_bytes == 4 * kGiB);

    const MemoryBudgetPolicy ten = MemoryBudgetPolicyForBand(VramBand::k10To16GiB);
    SX_REQUIRE(ten.limits.rss_bytes == 6 * kGiB);
    SX_REQUIRE(ten.limits.commit_bytes == 8 * kGiB);
    SX_REQUIRE(ten.limits.gpu_bytes == 8 * kGiB);

    const MemoryBudgetPolicy sixteen = MemoryBudgetPolicyForBand(VramBand::k16GiBPlus);
    SX_REQUIRE(sixteen.limits.rss_bytes == 8 * kGiB);
    SX_REQUIRE(sixteen.limits.commit_bytes == 12 * kGiB);
    SX_REQUIRE(sixteen.limits.gpu_bytes == 12 * kGiB);

    // Device policy selects the band first.
    const MemoryBudgetPolicy device = MemoryBudgetPolicyForDevice(8 * kGiB);
    SX_REQUIRE(device.band == VramBand::k6To10GiB);
    SX_REQUIRE(device.limits.gpu_bytes == 4 * kGiB);
}

void TestStatusThresholdsAndBoundaries() {
    const uint64_t limit = 1000;
    SX_REQUIRE(ClassifyMemoryBudget(0, limit) == MemoryBudgetStatus::kPass);
    SX_REQUIRE(ClassifyMemoryBudget(800, limit) == MemoryBudgetStatus::kPass);
    SX_REQUIRE(ClassifyMemoryBudget(801, limit) == MemoryBudgetStatus::kWarn);
    SX_REQUIRE(ClassifyMemoryBudget(1000, limit) == MemoryBudgetStatus::kWarn);
    SX_REQUIRE(ClassifyMemoryBudget(1001, limit) == MemoryBudgetStatus::kFail);

    // The permille scaling is exact and does not overflow at 64-bit ceilings.
    const uint64_t big = 16 * kGiB;
    SX_REQUIRE(ClassifyMemoryBudget((big * 4) / 5, big) == MemoryBudgetStatus::kPass);
    SX_REQUIRE(ClassifyMemoryBudget((big * 4) / 5 + 1, big) == MemoryBudgetStatus::kWarn);
    SX_REQUIRE(ClassifyMemoryBudget(big, big) == MemoryBudgetStatus::kWarn);
    SX_REQUIRE(ClassifyMemoryBudget(big + 1, big) == MemoryBudgetStatus::kFail);

    // A zero limit is an unset budget: zero usage passes, any usage fails.
    SX_REQUIRE(ClassifyMemoryBudget(0, 0) == MemoryBudgetStatus::kPass);
    SX_REQUIRE(ClassifyMemoryBudget(1, 0) == MemoryBudgetStatus::kFail);

    // A threshold above 1000 percent is clamped to the ceiling itself.
    SX_REQUIRE(ClassifyMemoryBudget(limit, limit, 2000) == MemoryBudgetStatus::kPass);
}

void TestEvaluateUsesLargerOfCurrentAndPeak() {
    MemoryBudgetPolicy policy = MemoryBudgetPolicyForBand(VramBand::k6To10GiB);
    MemoryBudgetUsage usage;
    // Current readings are small, peaks cross the warn and fail thresholds.
    usage.rss_bytes = 1 * kGiB;
    usage.peak_rss_bytes = 4 * kGiB;  // 100% of 4 GiB -> warn
    usage.commit_bytes = 1 * kGiB;
    usage.peak_commit_bytes = 6 * kGiB + 1;  // over 6 GiB -> fail
    usage.tracked_gpu_bytes = 2 * kGiB;
    usage.peak_tracked_gpu_bytes = 3 * kGiB;  // <= 80% of 4 GiB -> pass

    const MemoryBudgetMeasurement measured = EvaluateMemoryBudget(usage, policy);
    SX_REQUIRE(measured.band == VramBand::k6To10GiB);
    SX_REQUIRE(measured.rss_bytes == 4 * kGiB);
    SX_REQUIRE(measured.commit_bytes == 6 * kGiB + 1);
    SX_REQUIRE(measured.tracked_gpu_bytes == 3 * kGiB);
    SX_REQUIRE(measured.rss == MemoryBudgetStatus::kWarn);
    SX_REQUIRE(measured.commit == MemoryBudgetStatus::kFail);
    SX_REQUIRE(measured.gpu == MemoryBudgetStatus::kPass);
    SX_REQUIRE(measured.overall == MemoryBudgetStatus::kFail);
    SX_REQUIRE(Rank(measured.overall) == 2);

    // A lower peak never hides a higher current value.
    MemoryBudgetUsage current_high;
    current_high.commit_bytes = 7 * kGiB;
    current_high.peak_commit_bytes = 1 * kGiB;
    const MemoryBudgetMeasurement high = EvaluateMemoryBudget(current_high, policy);
    SX_REQUIRE(high.commit_bytes == 7 * kGiB);
    SX_REQUIRE(high.commit == MemoryBudgetStatus::kFail);
}

void TestMonotonicGrowthMath() {
    using blackwall::DetectMonotonicGrowth;
    const uint64_t tol = 16 * kMiB;
    const std::vector<uint64_t> growing = {100 * kMiB, 108 * kMiB, 117 * kMiB};
    SX_REQUIRE(DetectMonotonicGrowth(growing, tol));
    // Exactly at the tolerance is not above it.
    const std::vector<uint64_t> at_tolerance = {100 * kMiB, 108 * kMiB, 116 * kMiB};
    SX_REQUIRE(!DetectMonotonicGrowth(at_tolerance, tol));
    const std::vector<uint64_t> one_over = {100 * kMiB, 108 * kMiB, 116 * kMiB + 1};
    SX_REQUIRE(DetectMonotonicGrowth(one_over, tol));
    // A drop breaks monotonicity even when the end is still above the start.
    const std::vector<uint64_t> freed_once = {100 * kMiB, 120 * kMiB, 119 * kMiB, 140 * kMiB};
    SX_REQUIRE(!DetectMonotonicGrowth(freed_once, tol));
    // Flat is not growth.
    const std::vector<uint64_t> flat = {100 * kMiB, 100 * kMiB, 100 * kMiB};
    SX_REQUIRE(!DetectMonotonicGrowth(flat, tol));
    // Too few samples is never a trend.
    SX_REQUIRE(!DetectMonotonicGrowth({100 * kMiB, 200 * kMiB}, tol));
    SX_REQUIRE(DetectMonotonicGrowth({100 * kMiB, 200 * kMiB}, tol, 2));
    // Non-decreasing with one strict rise above tolerance counts; a flat prefix
    // followed by a rise still counts.
    SX_REQUIRE(DetectMonotonicGrowth({100 * kMiB, 100 * kMiB, 117 * kMiB}, tol));
    // A fall at the end means allocations were freed and the check passes.
    SX_REQUIRE(!DetectMonotonicGrowth({100 * kMiB, 200 * kMiB, 100 * kMiB}, tol));
}

void TestLongRunTrackerGrowthAndFreed() {
    MemoryGrowthTracker tracker(16 * kMiB);
    // 300 synthetic samples: one 1 MiB allocation per step on every quantity.
    for (int step = 0; step < 300; ++step) {
        MemoryGrowthSample sample;
        sample.rss_bytes = 100 * kMiB + static_cast<uint64_t>(step) * kMiB;
        sample.commit_bytes = 200 * kMiB + static_cast<uint64_t>(step) * kMiB;
        sample.tracked_gpu_bytes = 50 * kMiB + static_cast<uint64_t>(step) * kMiB;
        tracker.Record(sample);
    }
    MemoryGrowthReport report = tracker.Report();
    SX_REQUIRE(report.samples == 300);
    SX_REQUIRE(report.rss.monotonic_growth);
    SX_REQUIRE(report.commit.monotonic_growth);
    SX_REQUIRE(report.tracked_gpu.monotonic_growth);
    SX_REQUIRE(report.growth_detected);
    SX_REQUIRE(report.rss.drift_bytes == 299 * static_cast<int64_t>(kMiB));
    SX_REQUIRE(report.rss.peak_bytes == (100 + 299) * kMiB);
    SX_REQUIRE(report.rss.first_bytes == 100 * kMiB);
    SX_REQUIRE(report.rss.last_bytes == (100 + 299) * kMiB);

    // Freeing every allocation drops the last sample, so monotonic growth is no
    // longer reported even though the last value is still above the first.
    MemoryGrowthSample freed;
    freed.rss_bytes = 100 * kMiB;
    freed.commit_bytes = 200 * kMiB;
    freed.tracked_gpu_bytes = 50 * kMiB;
    tracker.Record(freed);
    report = tracker.Report();
    SX_REQUIRE(!report.rss.monotonic_growth);
    SX_REQUIRE(!report.commit.monotonic_growth);
    SX_REQUIRE(!report.tracked_gpu.monotonic_growth);
    SX_REQUIRE(!report.growth_detected);
    SX_REQUIRE(report.rss.drift_bytes == 0);
    SX_REQUIRE(report.rss.peak_bytes == (100 + 299) * kMiB);

    // Allocate and free every cycle: steady state, no growth flagged.
    MemoryGrowthTracker steady(16 * kMiB);
    for (int step = 0; step < 200; ++step) {
        MemoryGrowthSample sample;
        sample.rss_bytes = 100 * kMiB + ((step % 2) == 0 ? 0 : 8 * kMiB);
        sample.commit_bytes = sample.rss_bytes;
        sample.tracked_gpu_bytes = sample.rss_bytes;
        steady.Record(sample);
    }
    SX_REQUIRE(!steady.Report().growth_detected);

    // Under the tolerance and fewer than the minimum samples: no growth.
    MemoryGrowthTracker small(16 * kMiB);
    small.Record(MemoryGrowthSample{100 * kMiB, 100 * kMiB, 100 * kMiB});
    small.Record(MemoryGrowthSample{108 * kMiB, 108 * kMiB, 108 * kMiB});
    SX_REQUIRE(!small.Report().growth_detected);
    small.Record(MemoryGrowthSample{116 * kMiB, 116 * kMiB, 116 * kMiB});
    SX_REQUIRE(!small.Report().growth_detected);
    small.Record(MemoryGrowthSample{120 * kMiB, 120 * kMiB, 120 * kMiB});
    SX_REQUIRE(small.Report().growth_detected);
}

TitleMeasurement FrameMeasurement() {
    TitleMeasurement measurement;
    measurement.title_id = "synthetic-memory-budget";
    measurement.build = "blackwall test";
    measurement.host = "test host";
    measurement.arms = {"frame-loop"};
    AdapterMeasurement adapter;
    adapter.description = "test adapter";
    adapter.adapter_class = XMemAdapterClass::Discrete;
    adapter.heap_plan = "discrete-staged";
    adapter.needs_staging_copy = true;
    // 12 GiB dedicated VRAM: the 10-16 GiB band (rss 6 GiB, commit 8 GiB,
    // tracked GPU 8 GiB).
    adapter.dedicated_video_memory = 12 * kGiB;
    adapter.shared_system_memory = 16 * kGiB;
    adapter.output_resolution = Resolution{1920, 1080};
    adapter.cache_mode = "warm";
    adapter.frame_time.frames = 10;
    adapter.frame_time.mean_ms = 10.0;
    adapter.frame_time.fps = 100.0;
    adapter.copies.frames = 10;
    adapter.copies.bytes_per_frame_mean = kMiB;
    adapter.rendered.frames = 10;
    adapter.rendered.fps = 100.0;
    adapter.presented.frames = 10;
    adapter.presented.fps = 100.0;
    ProcessMemoryReport& memory = adapter.memory;
    memory.measured = true;
    memory.samples = 10;
    memory.rss_bytes = 1 * kGiB;
    memory.peak_rss_bytes = 2 * kGiB;
    memory.commit_bytes = 5 * kGiB;
    memory.peak_commit_bytes = 7 * kGiB;       // 87.5% of 8 GiB -> warn
    memory.tracked_gpu_bytes = 4 * kGiB;
    memory.peak_tracked_gpu_bytes = 9 * kGiB;  // over 8 GiB -> fail
    adapter.rungs.clear();
    measurement.adapters = {adapter};
    measurement.stage4 =
        EvaluateStage4(measurement, DefaultStage4Targets(measurement.title_id), false);
    return measurement;
}

void TestFrameReportCarriesMemoryBudgetFields() {
    const TitleMeasurement measurement = FrameMeasurement();
    SX_REQUIRE(measurement.stage4.has_memory_budget);
    const MemoryBudgetMeasurement& budget = measurement.stage4.memory_budget;
    SX_REQUIRE(budget.band == VramBand::k10To16GiB);
    SX_REQUIRE(budget.rss == MemoryBudgetStatus::kPass);
    SX_REQUIRE(budget.commit == MemoryBudgetStatus::kWarn);
    SX_REQUIRE(budget.gpu == MemoryBudgetStatus::kFail);
    SX_REQUIRE(budget.overall == MemoryBudgetStatus::kFail);

    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    SX_REQUIRE(Contains(json, "\"tracked_gpu_bytes\": 4294967296"));
    SX_REQUIRE(Contains(json, "\"peak_tracked_gpu_bytes\": 9663676416"));
    SX_REQUIRE(Contains(json, "\"band\": \"10to16gib\""));
    SX_REQUIRE(Contains(json, "\"rss_limit_bytes\": 6442450944"));
    SX_REQUIRE(Contains(json, "\"commit_limit_bytes\": 8589934592"));
    SX_REQUIRE(Contains(json, "\"gpu_limit_bytes\": 8589934592"));
    SX_REQUIRE(Contains(json, "\"rss_status\": \"pass\""));
    SX_REQUIRE(Contains(json, "\"commit_status\": \"warn\""));
    SX_REQUIRE(Contains(json, "\"gpu_status\": \"fail\""));
    SX_REQUIRE(Contains(json, "\"budget_status\": \"fail\""));
    SX_REQUIRE(Contains(json, "\"memory_budget\": {"));
    SX_REQUIRE(Contains(json, "\"status\": \"fail\""));

    std::string text;
    SX_REQUIRE(WriteTitleText(measurement, text).ok());
    SX_REQUIRE(Contains(text, "tracked_gpu_mib"));
    SX_REQUIRE(Contains(text, "10to16gib"));
    SX_REQUIRE(Contains(text, "memory_budget: band=10to16gib status=fail"));
}

void TestFrameReportUnmeasuredOmitsStatus() {
    TitleMeasurement measurement = FrameMeasurement();
    measurement.adapters[0].memory.measured = false;
    measurement.stage4 =
        EvaluateStage4(measurement, DefaultStage4Targets(measurement.title_id), false);
    SX_REQUIRE(!measurement.stage4.has_memory_budget);
    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    SX_REQUIRE(Contains(json, "\"band\": \"10to16gib\""));
    SX_REQUIRE(!Contains(json, "\"budget_status\""));
}

void TestSessionReportCarriesMemoryBudgetAndGrowth() {
    RunEvidenceConfig config;
    config.title_id = "synthetic-memory-budget";
    config.tier = PlayabilityTier::k60Fps;
    config.memory_budget_bytes = 8 * kGiB;
    // 8 GiB dedicated VRAM: the 6-10 GiB band (rss 4 GiB, commit 6 GiB,
    // tracked GPU 4 GiB).
    config.dedicated_video_memory_bytes = 8 * kGiB;
    RunEvidenceAccumulator acc(config);
    acc.MarkRunStart(0);
    acc.SetExitClass("clean");
    acc.SetInputPresent(true);
    acc.SetAudioPresent(true);
    for (int step = 0; step < 120; ++step) {
        const uint64_t grow = static_cast<uint64_t>(step) * kMiB;
        acc.SampleMemoryBytes(1 * kGiB + grow / 4, 6 * kGiB + grow, 4 * kGiB + grow / 2);
    }
    for (int i = 0; i <= 3600; ++i) {
        acc.RecordPacerFrame(static_cast<int64_t>(i) * 1000000 / 60, true);
    }
    const std::string json = acc.RecordJson();
    SX_REQUIRE(Contains(json, "\"rss_bytes\":"));
    SX_REQUIRE(Contains(json, "\"peak_rss_bytes\":"));
    SX_REQUIRE(Contains(json, "\"commit_bytes\":"));
    SX_REQUIRE(Contains(json, "\"peak_commit_bytes\":"));
    SX_REQUIRE(Contains(json, "\"tracked_gpu_bytes\":"));
    SX_REQUIRE(Contains(json, "\"peak_tracked_gpu_bytes\":"));
    SX_REQUIRE(Contains(json, "\"band\":\"6to10gib\""));
    SX_REQUIRE(Contains(json, "\"rss_status\":\"pass\""));
    SX_REQUIRE(Contains(json, "\"commit_status\":\"fail\""));
    SX_REQUIRE(Contains(json, "\"gpu_status\":\"fail\""));
    SX_REQUIRE(Contains(json, "\"budget_status\":\"fail\""));
    SX_REQUIRE(Contains(json, "\"rss_limit_bytes\":4294967296"));
    SX_REQUIRE(Contains(json, "\"commit_limit_bytes\":6442450944"));
    SX_REQUIRE(Contains(json, "\"gpu_limit_bytes\":4294967296"));
    SX_REQUIRE(Contains(json, "\"growth\":{\"samples\":120,\"growth_detected\":true"));
    SX_REQUIRE(Contains(json, "\"commit_drift_bytes\":124780544"));
    // The pre-existing verifier still passes the record's criteria.
    const auto verdict = VerifyPlayabilityEvidence(json);
    SX_REQUIRE(verdict.status == PlayabilityStatus::kPass);

    // Freeing the allocations on the next sample clears the growth flag and
    // the current readings drop while the peaks stay.
    acc.SampleMemoryBytes(1 * kGiB, 1 * kGiB, 1 * kGiB);
    const std::string freed_json = acc.RecordJson();
    SX_REQUIRE(Contains(freed_json, "\"growth_detected\":false"));
    SX_REQUIRE(Contains(freed_json, "\"tracked_gpu_bytes\":1073741824"));
    SX_REQUIRE(Contains(freed_json, "\"peak_tracked_gpu_bytes\":"));
    SX_REQUIRE(acc.MemoryGrowth().growth_detected == false);
}

void TestSessionUnknownVramUsesLowestBand() {
    RunEvidenceConfig config;
    config.title_id = "synthetic-memory-budget";
    config.tier = PlayabilityTier::k60Fps;
    RunEvidenceAccumulator acc(config);
    acc.SetExitClass("clean");
    acc.SetInputPresent(true);
    acc.SetAudioPresent(true);
    acc.SampleMemoryBytes(2 * kGiB, 1 * kGiB);
    const std::string json = acc.RecordJson();
    SX_REQUIRE(Contains(json, "\"band\":\"under-4gib\""));
    SX_REQUIRE(Contains(json, "\"rss_limit_bytes\":2147483648"));
    SX_REQUIRE(Contains(json, "\"rss_status\":\"warn\""));
    SX_REQUIRE(Contains(json, "\"commit_status\":\"pass\""));
}

void TestTelemetrySampleCarriesByteFields() {
    const MemoryTelemetry telemetry = blackwall::SampleMemoryTelemetry();
#if defined(_WIN32)
    SX_REQUIRE(telemetry.rss_bytes > 0);
    SX_REQUIRE(telemetry.peak_rss_bytes >= telemetry.rss_bytes);
    SX_REQUIRE(telemetry.commit_bytes > 0);
    SX_REQUIRE(telemetry.peak_commit_bytes >= telemetry.commit_bytes);
#else
    SX_REQUIRE(telemetry.rss_bytes == 0);
    SX_REQUIRE(telemetry.peak_rss_bytes == 0);
    SX_REQUIRE(telemetry.commit_bytes == 0);
    SX_REQUIRE(telemetry.peak_commit_bytes == 0);
#endif
    // The tracked GPU reading is whatever the shared registry holds; it must
    // equal a fresh snapshot rather than being invented.
    SX_REQUIRE(telemetry.tracked_gpu_bytes == blackwall::SampleTrackedGpuAllocationBytes());
}

}  // namespace

int main() {
    TestBandClassificationBoundaries();
    TestBandLimitsTable();
    TestStatusThresholdsAndBoundaries();
    TestEvaluateUsesLargerOfCurrentAndPeak();
    TestMonotonicGrowthMath();
    TestLongRunTrackerGrowthAndFreed();
    TestFrameReportCarriesMemoryBudgetFields();
    TestFrameReportUnmeasuredOmitsStatus();
    TestSessionReportCarriesMemoryBudgetAndGrowth();
    TestSessionUnknownVramUsesLowestBand();
    TestTelemetrySampleCarriesByteFields();
    std::printf("test_memory_budget: all checks passed\n");
    return 0;
}
