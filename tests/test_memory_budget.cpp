// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #582: memory budget metrics, generic VRAM-band budgets and the
// long-run growth check. Device-free. Covers the band classification and its
// boundaries, the pass/warn/fail thresholds including the exact limits, the
// budget evaluation at the larger of current and peak, the monotonic growth
// math and the tracker (growth flagged, freed allocations not flagged), the
// frame report's memory object and Stage 4 memory budget block, and the session
// record's memory fields, band status and growth drift.

#define _CRT_SECURE_NO_WARNINGS

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "blackwall/bench/benchmark.h"
#include "blackwall/bench/playability.h"
#include "blackwall/bench/targets.h"
#include "blackwall/gpu/coherence.h"
#include "blackwall/runtime/frame_log.h"
#include "blackwall/runtime/memory_telemetry.h"
#include "blackwall/runtime/run_evidence.h"
#include "sx_check.h"

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

using blackwall::MemoryGrowthReport;
using blackwall::MemoryGrowthSample;
using blackwall::MemoryGrowthTracker;
using blackwall::MemoryMetricDrift;
using blackwall::MemoryTelemetry;
using blackwall::BuildRunEvidenceRecordFromDirectory;
using blackwall::FormatFrameLogSample;
using blackwall::FrameLogHeaderLine;
using blackwall::FrameLogSample;
using blackwall::FramePresentMode;
using blackwall::RunEvidenceAccumulator;
using blackwall::RunEvidenceBuildResult;
using blackwall::RunEvidenceConfig;
using blackwall::PublishRunEvidenceDedicatedVideoMemoryBytes;
using blackwall::RunEvidenceSession;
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

class TempDirectory {
public:
    explicit TempDirectory(const char* name) {
        static int counter = 0;
        std::filesystem::path base(BLACKWALL_BINARY_DIR);
#if defined(_WIN32)
        const int pid = _getpid();
#else
        const int pid = static_cast<int>(getpid());
#endif
        dir_ = base / (std::string(name) + "-" + std::to_string(pid) + "-" +
                       std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        std::filesystem::create_directories(dir_, ec);
        SX_REQUIRE(!ec);
    }
    ~TempDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;
    std::string path() const { return dir_.string(); }
    std::filesystem::path file(const char* name) const { return dir_ / name; }

private:
    std::filesystem::path dir_;
};

void WriteFile(const std::filesystem::path& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    SX_REQUIRE(static_cast<bool>(file));
    file << text;
    file.flush();
    SX_REQUIRE(static_cast<bool>(file));
}

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    SX_REQUIRE(static_cast<bool>(file));
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

void SetEnvText(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    if (value[0] == '\0') {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

// One passing run evidence directory whose memory.json carries `memory_json`.
void WriteRunEvidenceFixture(const TempDirectory& temp, const std::string& memory_json) {
    WriteFile(temp.file(blackwall::kRunEvidenceRunFile),
              std::string("{\"schema\":\"") + blackwall::kRunEvidenceDirectorySchema +
                  "\",\"title_id\":\"synthetic-memory-budget\"}");
    WriteFile(temp.file(blackwall::kRunEvidenceBootReportFile),
              std::string("{\"schema\":\"") + blackwall::kRunEvidenceBootReportSchema +
                  "\",\"exit_class\":\"clean\",\"frames_presented\":3700," +
                  "\"device_lost\":false,\"fault\":null}");
    std::string frame_log = FrameLogHeaderLine() + "\n";
    for (uint32_t i = 0; i < 3700; ++i) {
        FrameLogSample sample;
        sample.frame = i;
        sample.cpu_us = 8250;
        sample.gpu_wait_us = 8250;
        sample.pacing_target_us = 16500;
        sample.present_mode = FramePresentMode::SoftwareTimer;
        sample.dropped = false;
        frame_log += FormatFrameLogSample(sample) + "\n";
    }
    WriteFile(temp.file(blackwall::kRunEvidenceFrameLogFile), frame_log);
    WriteFile(temp.file(blackwall::kRunEvidenceAvSyncFile),
              std::string("{\"schema\":\"") + blackwall::kRunEvidenceAvSyncSchema +
                  "\",\"present\":true,\"within_budget\":true,\"frames_presented\":3700," +
                  "\"underrun_events\":0,\"overrun_events\":0,\"failure_count\":0,"
                  "\"worst_drift_samples\":1}");
    WriteFile(temp.file(blackwall::kRunEvidenceInputFile),
              std::string("{\"schema\":\"") + blackwall::kRunEvidenceInputSchema +
                  "\",\"present\":true}");
    WriteFile(temp.file(blackwall::kRunEvidenceSaveFile),
              std::string("{\"schema\":\"") + blackwall::kRunEvidenceSaveSchema +
                  "\",\"key\":\"save-0123456789abcdef\",\"present\":true,"
                  "\"write_count\":1,\"readback_count\":1,\"bytes_written\":4096,"
                  "\"sequence\":4,\"readback_ok\":true,\"restart_ok\":true}");
    WriteFile(temp.file(blackwall::kRunEvidenceMemoryFile), memory_json);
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
    acc.SetSaveEvidenceJson(
        std::string("{\"schema\":\"") + blackwall::kRunEvidenceSaveSchema +
        "\",\"key\":\"save-0123456789abcdef\",\"present\":true,"
        "\"write_count\":1,\"readback_count\":1,\"bytes_written\":4096,"
        "\"sequence\":4,\"readback_ok\":true,\"restart_ok\":true}");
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
    // Issue #756: the verifier now fails the record on both the failed band
    // status and the growth report, naming memory_headroom and both fields.
    const auto verdict = VerifyPlayabilityEvidence(json);
    SX_REQUIRE(verdict.status == PlayabilityStatus::kCriteriaFailed);
    const auto* memory_row = verdict.Find(blackwall::bench::PlayabilityCriterion::MemoryHeadroom);
    SX_REQUIRE(memory_row != nullptr && !memory_row->passed);
    SX_REQUIRE(Contains(memory_row->detail, "memory.budget_status"));
    SX_REQUIRE(Contains(memory_row->detail, "memory.growth.growth_detected"));
    SX_REQUIRE(Contains(verdict.summary, "memory_headroom"));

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

// Regression (PR #738 review B1): a pre-#582 memory.json carries only
// `measured`, `peak_commit_bytes` and `budget_bytes`. The absent RSS and
// tracked GPU metrics must not be emitted as `pass`; the band, ceilings and
// present-metric statuses stay.
void TestDirectoryBuilderPre582MemoryJsonOmitsAbsentStatuses() {
    TempDirectory temp("bw-memory-budget-pre582");
    // 4 GiB peak commit against the under-4gib 3 GiB ceiling: the present
    // metric fails, so the overall status is fail from the present metric only.
    const uint64_t peak_commit = 4 * kGiB;
    const std::string memory_json =
        std::string("{\"schema\":\"") + blackwall::kRunEvidenceMemorySchema +
        "\",\"measured\":true,\"peak_commit_bytes\":" + std::to_string(peak_commit) +
        ",\"budget_bytes\":" + std::to_string(8 * kGiB) + "}";
    WriteRunEvidenceFixture(temp, memory_json);
    const RunEvidenceBuildResult built =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(built.ok);
    // The band and ceilings come from the unknown (zero) dedicated VRAM.
    SX_REQUIRE(Contains(built.record_json, "\"band\":\"under-4gib\""));
    SX_REQUIRE(Contains(built.record_json, "\"rss_limit_bytes\":2147483648"));
    SX_REQUIRE(Contains(built.record_json, "\"commit_limit_bytes\":3221225472"));
    SX_REQUIRE(Contains(built.record_json, "\"gpu_limit_bytes\":1073741824"));
    // Only the present metric gets a status, and the overall status follows it.
    SX_REQUIRE(Contains(built.record_json, "\"commit_status\":\"fail\""));
    SX_REQUIRE(Contains(built.record_json, "\"budget_status\":\"fail\""));
    SX_REQUIRE(!Contains(built.record_json, "\"rss_status\""));
    SX_REQUIRE(!Contains(built.record_json, "\"gpu_status\""));
    SX_REQUIRE(!Contains(built.record_json, "\"rss_bytes\""));
    SX_REQUIRE(!Contains(built.record_json, "\"tracked_gpu_bytes\""));
}

// The same builder with the optional #582 fields present carries every status.
void TestDirectoryBuilderOptionalFieldsPresentCarryStatuses() {
    TempDirectory temp("bw-memory-budget-options");
    const std::string memory_json =
        std::string("{\"schema\":\"") + blackwall::kRunEvidenceMemorySchema +
        "\",\"measured\":true,\"peak_commit_bytes\":" + std::to_string(7 * kGiB) +
        ",\"budget_bytes\":" + std::to_string(8 * kGiB) +
        ",\"rss_bytes\":" + std::to_string(5 * kGiB) +
        ",\"peak_rss_bytes\":" + std::to_string(5 * kGiB) +
        ",\"commit_bytes\":" + std::to_string(7 * kGiB) +
        ",\"tracked_gpu_bytes\":" + std::to_string(9 * kGiB) +
        ",\"peak_tracked_gpu_bytes\":" + std::to_string(9 * kGiB) +
        ",\"dedicated_video_memory_bytes\":" + std::to_string(12 * kGiB) + "}";
    WriteRunEvidenceFixture(temp, memory_json);
    const RunEvidenceBuildResult built =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(built.ok);
    SX_REQUIRE(Contains(built.record_json, "\"band\":\"10to16gib\""));
    SX_REQUIRE(Contains(built.record_json, "\"rss_limit_bytes\":6442450944"));
    SX_REQUIRE(Contains(built.record_json, "\"commit_limit_bytes\":8589934592"));
    SX_REQUIRE(Contains(built.record_json, "\"gpu_limit_bytes\":8589934592"));
    SX_REQUIRE(Contains(built.record_json, "\"rss_bytes\":" + std::to_string(5 * kGiB)));
    SX_REQUIRE(Contains(built.record_json, "\"tracked_gpu_bytes\":" + std::to_string(9 * kGiB)));
    SX_REQUIRE(Contains(built.record_json, "\"rss_status\":\"warn\""));
    SX_REQUIRE(Contains(built.record_json, "\"commit_status\":\"warn\""));
    SX_REQUIRE(Contains(built.record_json, "\"gpu_status\":\"fail\""));
    SX_REQUIRE(Contains(built.record_json, "\"budget_status\":\"fail\""));
}

// Regression (PR #738 review B2): FromEnvironment reads the published
// dedicated VRAM and the live session record lands in the matching band.
void TestFromEnvironmentDedicatedVramSelectsBand() {
    TempDirectory temp("bw-memory-budget-session");
    const std::string out_path = temp.file("evidence.json").string();
    SetEnvText("BLACKWALL_EVIDENCE_OUT", out_path.c_str());
    SetEnvText("BLACKWALL_TITLE_ID", "synthetic-memory-budget");
    SetEnvText("BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES",
               std::to_string(12 * kGiB).c_str());
    SetEnvText("BLACKWALL_EVIDENCE_TIER", "");
    SetEnvText("BLACKWALL_EVIDENCE_MEMORY_BUDGET_BYTES", "");
    RunEvidenceSession* session = RunEvidenceSession::FromEnvironment();
    SX_REQUIRE(session != nullptr);
    SX_REQUIRE(session->accumulator().config().dedicated_video_memory_bytes == 12 * kGiB);
    session->MarkRunStart(0);
    session->OnPresent(1000000, true);
    SX_REQUIRE(session->Finish("clean", false, ""));
    const std::string json = ReadFile(temp.file("evidence.json"));
    // 12 GiB dedicated VRAM: the 10-16 GiB band ceilings, never the
    // under-4gib 2/3/1 GiB ceilings a zero dedicated VRAM would select.
    SX_REQUIRE(Contains(json, "\"band\":\"10to16gib\""));
    SX_REQUIRE(Contains(json, "\"rss_limit_bytes\":6442450944"));
    SX_REQUIRE(Contains(json, "\"commit_limit_bytes\":8589934592"));
    SX_REQUIRE(Contains(json, "\"gpu_limit_bytes\":8589934592"));
    SX_REQUIRE(Contains(json, "\"rss_status\":"));
    SX_REQUIRE(Contains(json, "\"gpu_status\":"));
    SX_REQUIRE(!Contains(json, "\"band\":\"under-4gib\""));
    SetEnvText("BLACKWALL_EVIDENCE_OUT", "");
    SetEnvText("BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES", "");
    SetEnvText("BLACKWALL_TITLE_ID", "");
}

// The publish helper is a no-op while the evidence writer is off and writes
// the byte count into the process environment when it is armed.
// Issue #1078: the dynamic 4-class VRAM budgeter derived from the band policy,
// its frame-cached query, and the Cache -> Placeable -> TitleDemand eviction
// order that never evicts Required.
void TestDynamicVramBudgeterEvictionOrdering() {
    using blackwall::VramBudgetClass;
    using blackwall::VramBudgetInfo;
    using blackwall::VramBudgetPlan;
    using blackwall::gpu::DynamicVramBudgeter;
    using blackwall::gpu::VramClassBudgetPolicy;
    using blackwall::gpu::VramClassBudgetPolicyForBand;
    using blackwall::gpu::VramClassBudgetPolicyForDevice;
    using blackwall::gpu::VramDynamicBudgetFromValue;

    SX_REQUIRE(VramDynamicBudgetFromValue("1"));
    SX_REQUIRE(!VramDynamicBudgetFromValue("0"));
    SX_REQUIRE(!VramDynamicBudgetFromValue("true"));
    SX_REQUIRE(!VramDynamicBudgetFromValue(nullptr));

    // The band policy extends the static tracked-GPU ceiling into four caps
    // whose sum is the band's whole GPU budget.
    const VramClassBudgetPolicy six = VramClassBudgetPolicyForBand(VramBand::k6To10GiB);
    SX_REQUIRE(six.band == VramBand::k6To10GiB);
    SX_REQUIRE(six.total_bytes == 4 * kGiB);
    uint64_t cap_sum = 0;
    for (size_t i = 0; i < blackwall::gpu::kVramBudgetClassCount; ++i) {
        cap_sum += six.class_cap_bytes[i];
    }
    SX_REQUIRE(cap_sum == six.total_bytes);
    SX_REQUIRE(six.class_cap_bytes[static_cast<size_t>(VramBudgetClass::kCache)] ==
               six.total_bytes / 8u);
    SX_REQUIRE(six.class_cap_bytes[static_cast<size_t>(VramBudgetClass::kPlaceable)] ==
               six.total_bytes / 4u);
    SX_REQUIRE(six.class_cap_bytes[static_cast<size_t>(VramBudgetClass::kTitleDemand)] ==
               (six.total_bytes / 8u) * 3u);
    SX_REQUIRE(six.class_cap_bytes[static_cast<size_t>(VramBudgetClass::kRequired)] ==
               six.total_bytes / 4u);
    SX_REQUIRE(VramClassBudgetPolicyForDevice(8 * kGiB).band == VramBand::k6To10GiB);

    VramClassBudgetPolicy policy;
    policy.band = VramBand::kUnder4GiB;
    policy.total_bytes = 1000;
    policy.margin_permille = 1000;
    DynamicVramBudgeter budgeter(policy);
    VramBudgetInfo info;
    info.budget_bytes = 1000;
    const auto first = budgeter.BeginFrame(7, info);
    SX_REQUIRE(first.valid);
    SX_REQUIRE(first.frame == 7u);
    SX_REQUIRE(first.limit_bytes == 1000u);
    uint64_t snapshot_caps = 0;
    for (size_t i = 0; i < blackwall::gpu::kVramBudgetClassCount; ++i) {
        snapshot_caps += first.cap_by_class[i];
    }
    SX_REQUIRE(snapshot_caps == first.limit_bytes);

    SX_REQUIRE(budgeter.Reserve(VramBudgetClass::kCache, 11, 400).admit);
    SX_REQUIRE(budgeter.Reserve(VramBudgetClass::kPlaceable, 12, 300).admit);
    SX_REQUIRE(budgeter.Reserve(VramBudgetClass::kTitleDemand, 13, 200).admit);
    SX_REQUIRE(budgeter.Reserve(VramBudgetClass::kRequired, 14, 100).admit);
    SX_REQUIRE(budgeter.UsedBytes() == 1000u);

    // The budget shrinks on the next frame: the snapshot is recomputed once
    // and repeated queries in the same frame answer the cached snapshot.
    info.budget_bytes = 300;
    const auto second = budgeter.BeginFrame(8, info);
    SX_REQUIRE(second.valid);
    SX_REQUIRE(second.frame == 8u);
    SX_REQUIRE(second.limit_bytes == 300u);
    SX_REQUIRE(second.used_bytes == 1000u);
    SX_REQUIRE(second.over_budget_bytes == 700u);
    SX_REQUIRE(second.required_bytes == 100u);
    SX_REQUIRE(second.evictable_bytes == 900u);
    SX_REQUIRE(second.used_by_class[static_cast<size_t>(VramBudgetClass::kCache)] == 400u);
    const auto cached_first = budgeter.Query();
    const auto cached_second = budgeter.Query();
    SX_REQUIRE(cached_first.frame == 8u && cached_second.frame == 8u);
    SX_REQUIRE(cached_first.over_budget_bytes == 700u);
    SX_REQUIRE(budgeter.QueryCount() >= 2u);

    // The plan evicts Cache first, then Placeable, and never names Required.
    const VramBudgetPlan planned = budgeter.PlanReclaim(VramBudgetClass::kRequired);
    SX_REQUIRE(planned.admit);
    SX_REQUIRE(planned.evicted.size() == 2u);
    SX_REQUIRE(planned.evicted[0].id == 11u);
    SX_REQUIRE(planned.evicted[0].cls == VramBudgetClass::kCache);
    SX_REQUIRE(planned.evicted[0].bytes == 400u);
    SX_REQUIRE(planned.evicted[1].id == 12u);
    SX_REQUIRE(planned.evicted[1].cls == VramBudgetClass::kPlaceable);
    SX_REQUIRE(planned.evicted[1].bytes == 300u);
    SX_REQUIRE(planned.evicted_by_class[static_cast<size_t>(VramBudgetClass::kCache)] == 400u);
    SX_REQUIRE(planned.evicted_by_class[static_cast<size_t>(VramBudgetClass::kPlaceable)] == 300u);
    SX_REQUIRE(planned.evicted_by_class[static_cast<size_t>(VramBudgetClass::kTitleDemand)] == 0u);
    SX_REQUIRE(planned.evicted_by_class[static_cast<size_t>(VramBudgetClass::kRequired)] == 0u);
    SX_REQUIRE(planned.shortfall_bytes == 0u);

    const VramBudgetPlan applied = budgeter.Reclaim(VramBudgetClass::kRequired);
    SX_REQUIRE(applied.evicted.size() == 2u);
    SX_REQUIRE(budgeter.UsedBytes(VramBudgetClass::kCache) == 0u);
    SX_REQUIRE(budgeter.UsedBytes(VramBudgetClass::kPlaceable) == 0u);
    SX_REQUIRE(budgeter.UsedBytes(VramBudgetClass::kTitleDemand) == 200u);
    SX_REQUIRE(budgeter.UsedBytes(VramBudgetClass::kRequired) == 100u);
    SX_REQUIRE(budgeter.UsedBytes() == 300u);

    // A reservation of one class evicts only lower classes: a TitleDemand
    // request may take Cache and Placeable but never TitleDemand or Required.
    DynamicVramBudgeter order(policy);
    info.budget_bytes = 1000;
    (void)order.BeginFrame(1, info);
    SX_REQUIRE(order.Reserve(VramBudgetClass::kCache, 21, 200).admit);
    SX_REQUIRE(order.Reserve(VramBudgetClass::kPlaceable, 22, 200).admit);
    SX_REQUIRE(order.Reserve(VramBudgetClass::kTitleDemand, 23, 300).admit);
    SX_REQUIRE(order.Reserve(VramBudgetClass::kRequired, 24, 100).admit);
    const VramBudgetPlan request = order.Reserve(VramBudgetClass::kTitleDemand, 25, 400);
    SX_REQUIRE(request.admit);
    SX_REQUIRE(request.evicted.size() == 1u);
    SX_REQUIRE(request.evicted[0].id == 21u);
    SX_REQUIRE(request.evicted[0].cls == VramBudgetClass::kCache);
    SX_REQUIRE(order.UsedBytes(VramBudgetClass::kPlaceable) == 200u);
    SX_REQUIRE(order.UsedBytes(VramBudgetClass::kTitleDemand) == 700u);
    SX_REQUIRE(order.UsedBytes(VramBudgetClass::kRequired) == 100u);

    // Required is never evicted: when the evictable classes cannot cover the
    // gap, the reclaim reports the shortfall and leaves Required in place.
    DynamicVramBudgeter required_only(policy);
    (void)required_only.BeginFrame(1, info);
    SX_REQUIRE(required_only.Reserve(VramBudgetClass::kRequired, 31, 400).admit);
    SX_REQUIRE(required_only.Reserve(VramBudgetClass::kCache, 32, 400).admit);
    SX_REQUIRE(required_only.Reserve(VramBudgetClass::kPlaceable, 33, 200).admit);
    info.budget_bytes = 100;
    const auto tight = required_only.BeginFrame(2, info);
    SX_REQUIRE(tight.over_budget_bytes == 900u);
    const VramBudgetPlan pinned = required_only.Reclaim(VramBudgetClass::kRequired);
    SX_REQUIRE(pinned.admit);
    SX_REQUIRE(pinned.evicted.size() == 2u);
    SX_REQUIRE(pinned.shortfall_bytes == 300u);
    SX_REQUIRE(required_only.UsedBytes(VramBudgetClass::kRequired) == 400u);
    SX_REQUIRE(required_only.UsedBytes(VramBudgetClass::kCache) == 0u);
    SX_REQUIRE(required_only.UsedBytes(VramBudgetClass::kPlaceable) == 0u);
    const VramBudgetPlan refused = required_only.Reserve(VramBudgetClass::kTitleDemand, 34, 50);
    SX_REQUIRE(!refused.admit);
    SX_REQUIRE(required_only.UsedBytes(VramBudgetClass::kRequired) == 400u);
}

void TestPublishDedicatedVramEnv() {
    SetEnvText("BLACKWALL_EVIDENCE_OUT", "");
    SetEnvText("BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES", "");
    PublishRunEvidenceDedicatedVideoMemoryBytes(8 * kGiB);
    SX_REQUIRE(std::getenv("BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES") == nullptr);
    SetEnvText("BLACKWALL_EVIDENCE_OUT", "evidence.json");
    PublishRunEvidenceDedicatedVideoMemoryBytes(8 * kGiB);
    const char* published = std::getenv("BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES");
    SX_REQUIRE(published != nullptr);
    SX_REQUIRE(std::string(published) == "8589934592");
    SetEnvText("BLACKWALL_EVIDENCE_OUT", "");
    SetEnvText("BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES", "");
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
    TestDirectoryBuilderPre582MemoryJsonOmitsAbsentStatuses();
    TestDirectoryBuilderOptionalFieldsPresentCarryStatuses();
    TestFromEnvironmentDedicatedVramSelectsBand();
    TestDynamicVramBudgeterEvictionOrdering();
    TestPublishDedicatedVramEnv();
    std::printf("test_memory_budget: all checks passed\n");
    return 0;
}
