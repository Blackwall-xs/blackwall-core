// M2: rendered against presented throughput, process memory, the resolution
// ladder, cold and warm cache modes, and the three ADR 0004 arms.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "blackwall/bench/benchmark.h"
#include "sx_check.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#endif

namespace {

using blackwall::StatusCode;
using blackwall::XMemAdapterMemoryInfo;
using blackwall::bench::AdapterMeasurement;
using blackwall::bench::Arm;
using blackwall::bench::TitleMeasurement;
using blackwall::bench::WriteTitleJson;
using blackwall::bench::WriteTitleText;
using blackwall::bench::ArmMeasurement;
using blackwall::bench::ArmName;
using blackwall::bench::ArmRange;
using blackwall::bench::BenchOptions;
using blackwall::bench::CacheMode;
using blackwall::bench::CacheModeName;
using blackwall::bench::ComputeFramerateReport;
using blackwall::bench::DefaultResolutionLadder;
using blackwall::bench::FramerateReport;
using blackwall::bench::kMaxBenchPages;
using blackwall::bench::ParseLinuxProcessMemoryStatusText;
using blackwall::bench::ProcessMemoryReport;
using blackwall::bench::ProcessMemorySample;
using blackwall::bench::ProcessMemorySampler;
using blackwall::bench::Resolution;
using blackwall::bench::RunArm;
using blackwall::bench::RunResolutionLadder;
using blackwall::bench::RunSyntheticBenchmark;
using blackwall::bench::SampleProcessMemory;

// A 256 MiB page store keeps a test from reserving the runtime's default 13 GiB
// ceiling while leaving room for an arm's range and its staging copy.
constexpr uint64_t kTestStoreBytes = 256ull * 1024ull * 1024ull;

bool Near(double actual, double expected, double tolerance) {
    return std::fabs(actual - expected) <= tolerance;
}

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

XMemAdapterMemoryInfo DiscreteAdapter() {
    XMemAdapterMemoryInfo adapter{};
    adapter.description = "synthetic discrete adapter";
    adapter.dedicated_video_memory = 8ull * 1024ull * 1024ull * 1024ull;
    adapter.shared_system_memory = 16ull * 1024ull * 1024ull * 1024ull;
    return adapter;
}

BenchOptions SmallRun() {
    BenchOptions options{};
    options.frames = 6;
    options.warmup_frames = 2;
    options.pages_per_frame = 4;
    return options;
}

void TestFramerateReport() {
    const FramerateReport report = ComputeFramerateReport({10.0, 10.0, 10.0, 10.0, 20.0});
    SX_REQUIRE(report.frames == 5);
    SX_REQUIRE(Near(report.frame_ms_mean, 12.0, 1e-9));
    SX_REQUIRE(Near(report.fps, 1000.0 / 12.0, 1e-9));
    // Nearest rank: ceil(0.99 * 5) = 5, so the 1% low is the slowest sample.
    SX_REQUIRE(Near(report.frame_ms_p99, 20.0, 1e-9));
    SX_REQUIRE(Near(report.one_percent_low_fps, 50.0, 1e-9));

    const FramerateReport empty = ComputeFramerateReport({});
    SX_REQUIRE(empty.frames == 0);
    SX_REQUIRE(Near(empty.fps, 0.0, 1e-9));
}

void TestFramerateGrowsWithAThrottle() {
    // One sample of ten milliseconds and the next of a hundred is the signature
    // a throttled present leaves: the mean rises and the 1% low falls with it.
    const FramerateReport report = ComputeFramerateReport({10.0, 100.0});
    SX_REQUIRE(report.one_percent_low_fps < report.fps);
    SX_REQUIRE(Near(report.frame_ms_p99, 100.0, 1e-9));
}

void TestProcessMemorySampleIsMeasured() {
    const ProcessMemorySample sample = SampleProcessMemory();
#if defined(_WIN32)
    SX_REQUIRE(sample.measured);
    SX_REQUIRE(sample.rss_bytes > 0);
    SX_REQUIRE(sample.peak_rss_bytes >= sample.rss_bytes);
#else
    // A platform without a reader is allowed to say so, but it must not claim a
    // measurement it did not take.
    if (sample.measured) {
        SX_REQUIRE(sample.rss_bytes > 0);
    }
#endif
}

void TestLinuxProcessMemoryParser() {
    const char* status =
        "Name:\tblackwall\n"
        "VmRSS:\t   100 kB\n"
        "VmHWM:\t   250 kB\n";
    const ProcessMemorySample sample = ParseLinuxProcessMemoryStatusText(status);
    SX_REQUIRE(sample.measured);
    SX_REQUIRE(sample.rss_bytes == 100ull * 1024ull);
    SX_REQUIRE(sample.peak_rss_bytes == 250ull * 1024ull);
    // Issue #1024: /proc/self/status has no commit twin, so commit stays zero
    // rather than copying rss_bytes into it.
    SX_REQUIRE(sample.commit_bytes == 0);
    SX_REQUIRE(sample.peak_commit_bytes == 0);

    const ProcessMemorySample no_peak =
        ParseLinuxProcessMemoryStatusText("VmRSS:\t 64 kB\n");
    SX_REQUIRE(no_peak.measured);
    SX_REQUIRE(no_peak.rss_bytes == 64ull * 1024ull);
    SX_REQUIRE(no_peak.peak_rss_bytes == no_peak.rss_bytes);
    SX_REQUIRE(no_peak.commit_bytes == 0);

    SX_REQUIRE(!ParseLinuxProcessMemoryStatusText("Name:\tblackwall\n").measured);
    SX_REQUIRE(!ParseLinuxProcessMemoryStatusText(nullptr).measured);
}

void TestProcessMemorySampler() {
    ProcessMemorySampler sampler;
    ProcessMemorySample first{};
    first.measured = true;
    first.rss_bytes = 100;
    first.peak_rss_bytes = 120;
    first.commit_bytes = 200;
    first.peak_commit_bytes = 220;
    first.page_faults = 10;
    sampler.Record(first);

    // An unmeasured reading must not be counted as a sample of zero.
    ProcessMemorySample absent{};
    sampler.Record(absent);

    ProcessMemorySample second{};
    second.measured = true;
    second.rss_bytes = 150;
    second.peak_rss_bytes = 180;
    second.commit_bytes = 260;
    second.peak_commit_bytes = 300;
    second.page_faults = 40;
    sampler.Record(second);

    const ProcessMemoryReport report = sampler.Report();
    SX_REQUIRE(report.measured);
    SX_REQUIRE(report.samples == 2);
    SX_REQUIRE(report.rss_bytes == 150);
    SX_REQUIRE(report.observed_peak_rss_bytes == 150);
    SX_REQUIRE(report.peak_rss_bytes == 180);
    SX_REQUIRE(report.commit_bytes == 260);
    SX_REQUIRE(report.observed_peak_commit_bytes == 260);
    SX_REQUIRE(report.peak_commit_bytes == 300);
    SX_REQUIRE(report.page_faults == 30);
}

void TestArmNamesAndRanges() {
    SX_REQUIRE(std::string(ArmName(Arm::R1Rung2VsRung3)) == "r1-rung2-vs-rung3");
    SX_REQUIRE(std::string(ArmName(Arm::R2Rung3Faults)) == "r2-rung3-faults");
    SX_REQUIRE(std::string(ArmName(Arm::R3RowmajorSample)) == "r3-rowmajor-sample");
    SX_REQUIRE(std::string(ArmName(Arm::FrameLoop)) == "frame-loop");

    const auto r1 = ArmRange(Arm::R1Rung2VsRung3);
    SX_REQUIRE(r1.range_class == blackwall::XMemRangeClass::R1GpuReadOnce);
    SX_REQUIRE(!r1.gpu_writes);

    const auto r2 = ArmRange(Arm::R2Rung3Faults);
    SX_REQUIRE(r2.range_class == blackwall::XMemRangeClass::R2CpuAndGpu);
    SX_REQUIRE(r2.gpu_writes);

    const auto r3 = ArmRange(Arm::R3RowmajorSample);
    SX_REQUIRE(r3.range_class == blackwall::XMemRangeClass::R3Texture);
    SX_REQUIRE(r3.shape == blackwall::XMemRangeShape::Texture);
    SX_REQUIRE(r3.texture_row_major);
    SX_REQUIRE(r3.promote_row_major_texture);

    SX_REQUIRE(std::string(CacheModeName(CacheMode::Cold)) == "cold");
    SX_REQUIRE(std::string(CacheModeName(CacheMode::Warm)) == "warm");
}

void TestDefaultLadderHasThreeRungs() {
    const std::vector<Resolution> ladder = DefaultResolutionLadder();
    SX_REQUIRE(ladder.size() >= 3);
    SX_REQUIRE(ladder[0] == (Resolution{1280, 720}));
    SX_REQUIRE(ladder[1] == (Resolution{1920, 1080}));
    SX_REQUIRE(ladder[2] == (Resolution{2560, 1440}));
}

void TestResolutionLadder() {
    blackwall::XMemRuntime runtime(kTestStoreBytes);
    SX_REQUIRE(runtime.Initialize(DiscreteAdapter()).ok());

    BenchOptions options = SmallRun();
    options.frames = 4;
    options.warmup_frames = 1;
    options.output_resolution = Resolution{1280, 720};
    // Three small rungs keep the test quick while still changing the range.
    options.internal_resolutions = {Resolution{320, 180}, Resolution{640, 360},
                                    Resolution{960, 540}};

    AdapterMeasurement measured{};
    SX_REQUIRE(RunResolutionLadder(runtime, options, measured).ok());
    SX_REQUIRE(measured.rungs.size() == 3);
    SX_REQUIRE(measured.output_resolution == (Resolution{1280, 720}));

    uint64_t previous_pages = 0;
    bool any_executed = false;
    for (const auto& rung : measured.rungs) {
        SX_REQUIRE(rung.pages_per_frame > previous_pages);
        previous_pages = rung.pages_per_frame;
        SX_REQUIRE(rung.frame_time.frames == 4);
        SX_REQUIRE(rung.copies.frames == 4);
        SX_REQUIRE(rung.output == (Resolution{1280, 720}));
        SX_REQUIRE(rung.rendered.frames == 4);
        SX_REQUIRE(rung.cache_mode == "warm");
        any_executed = any_executed || rung.gpu.executed;
    }

    // Each rung is a real D3D12 render: an internal target of that rung's own
    // resolution, a pass into it, an upscale onto the one fixed output target,
    // and a fence value the frame retired on. A host with no D3D12 device
    // reports `executed` false and has no GPU numbers to check.
    if (any_executed) {
        uint64_t previous_pixels = 0;
        std::vector<uint64_t> checksums;
        for (const auto& rung : measured.rungs) {
            SX_REQUIRE(rung.gpu.executed);
            SX_REQUIRE(rung.gpu.frames == rung.frame_time.frames);
            SX_REQUIRE(rung.gpu.verified_frames == rung.gpu.frames);
            SX_REQUIRE(rung.gpu.fence_high_water > 0);
            SX_REQUIRE(!rung.gpu.present_path.empty());
            SX_REQUIRE(!rung.gpu.adapter.empty());
            // One internal pass and one upscale pass per frame.
            SX_REQUIRE(rung.gpu.draws == 2 * rung.gpu.frames);
            // The internal pass wrote the rung's own resolution and the upscale
            // wrote the one fixed output resolution.
            SX_REQUIRE(rung.gpu.pixels_rendered ==
                       static_cast<uint64_t>(rung.internal.width) * rung.internal.height *
                           rung.gpu.frames);
            SX_REQUIRE(rung.gpu.pixels_upscaled ==
                       static_cast<uint64_t>(rung.output.width) * rung.output.height *
                           rung.gpu.frames);
            // A different internal target is a different amount of GPU work.
            SX_REQUIRE(rung.gpu.pixels_rendered > previous_pixels);
            previous_pixels = rung.gpu.pixels_rendered;
            SX_REQUIRE(rung.gpu.checksum != 0);
            checksums.push_back(rung.gpu.checksum);
        }
        // Two rungs of different resolutions cannot have rendered the same
        // pixels, so their readbacks differ.
        for (size_t left = 0; left < checksums.size(); ++left) {
            for (size_t right = left + 1; right < checksums.size(); ++right) {
                SX_REQUIRE(checksums[left] != checksums[right]);
            }
        }
    }
    // The last rung stands in for the adapter row when no rung matches the
    // output resolution.
    SX_REQUIRE(measured.frame_time.frames == measured.rungs.back().frame_time.frames);
}

void TestColdAndWarmCache() {
    blackwall::XMemRuntime warm_runtime(kTestStoreBytes);
    SX_REQUIRE(warm_runtime.Initialize(DiscreteAdapter()).ok());
    BenchOptions warm_options = SmallRun();
    warm_options.cache_mode = CacheMode::Warm;
    AdapterMeasurement warm{};
    SX_REQUIRE(RunSyntheticBenchmark(warm_runtime, warm_options, warm).ok());
    SX_REQUIRE(warm.cache_mode == "warm");
    SX_REQUIRE(warm.cache.misses == 0);
    SX_REQUIRE(warm.cache.hits == warm_options.frames);
    // Issue #841: four synthetic shader blobs and four PSO states are looked
    // up every recorded frame, and a warm run keeps the warm-up entries.
    SX_REQUIRE(warm.cache.shader_cache.hits == 4 * warm_options.frames);
    SX_REQUIRE(warm.cache.shader_cache.misses == 0);
    SX_REQUIRE(warm.cache.shader_cache.entries == 4);
    SX_REQUIRE(warm.cache.pso_cache.hits == 4 * warm_options.frames);
    SX_REQUIRE(warm.cache.pso_cache.misses == 0);
    SX_REQUIRE(warm.cache.pso_cache.entries == 4);

    blackwall::XMemRuntime cold_runtime(kTestStoreBytes);
    SX_REQUIRE(cold_runtime.Initialize(DiscreteAdapter()).ok());
    BenchOptions cold_options = warm_options;
    cold_options.cache_mode = CacheMode::Cold;
    AdapterMeasurement cold{};
    SX_REQUIRE(RunSyntheticBenchmark(cold_runtime, cold_options, cold).ok());
    SX_REQUIRE(cold.cache_mode == "cold");
    // The cold run clears the cache after warm-up, so the first recorded frame
    // translates and the rest reuse it.
    SX_REQUIRE(cold.cache.misses == 1);
    SX_REQUIRE(cold.cache.hits == cold_options.frames - 1);
    SX_REQUIRE(cold.cache.entries == 1);
    SX_REQUIRE(cold.cache.shader_cache.misses == 4);
    SX_REQUIRE(cold.cache.shader_cache.hits == 4 * (cold_options.frames - 1));
    SX_REQUIRE(cold.cache.shader_cache.entries == 4);
    SX_REQUIRE(cold.cache.pso_cache.misses == 4);
    SX_REQUIRE(cold.cache.pso_cache.hits == 4 * (cold_options.frames - 1));
    SX_REQUIRE(cold.cache.pso_cache.entries == 4);
}

void TestRenderedAndPresentedDisagree() {
    blackwall::XMemRuntime runtime(kTestStoreBytes);
    SX_REQUIRE(runtime.Initialize(DiscreteAdapter()).ok());
    BenchOptions options = SmallRun();
    options.frames = 20;
    options.warmup_frames = 2;
    options.present_divisor = 2;
    AdapterMeasurement measured{};
    SX_REQUIRE(RunSyntheticBenchmark(runtime, options, measured).ok());

    // Twenty rendered frames, one present every second frame, so ten presents
    // and ten dropped ones.
    SX_REQUIRE(measured.rendered.frames == 20);
    SX_REQUIRE(measured.rendered.dropped_presents == 10);
    SX_REQUIRE(measured.presented.frames <= 10);
    SX_REQUIRE(measured.rendered.coalesced_presents > 0);
    // The two counters are two counters: a throttled present makes them differ.
    SX_REQUIRE(measured.presented.fps > 0.0);
    SX_REQUIRE(measured.rendered.fps > measured.presented.fps);
    // The 1% low belongs to the same samples as the frame time.
    SX_REQUIRE(Near(measured.rendered.frame_ms_p99, measured.frame_time.p99_ms, 1e-9));
    SX_REQUIRE(Near(measured.rendered.one_percent_low_fps,
                    1000.0 / measured.rendered.frame_ms_p99, 1e-6));
}

void TestRungIsReportedForTheSingleRun() {
    blackwall::XMemRuntime runtime(kTestStoreBytes);
    SX_REQUIRE(runtime.Initialize(DiscreteAdapter()).ok());
    AdapterMeasurement measured{};
    SX_REQUIRE(RunSyntheticBenchmark(runtime, SmallRun(), measured).ok());
    SX_REQUIRE(measured.rungs.size() == 1);
    SX_REQUIRE(measured.rungs[0].pages_per_frame == SmallRun().pages_per_frame);
    SX_REQUIRE(measured.memory.measured);
}

void TestRefusesMorePagesThanTheCeiling() {
    blackwall::XMemRuntime runtime(kTestStoreBytes);
    SX_REQUIRE(runtime.Initialize(DiscreteAdapter()).ok());
    BenchOptions options = SmallRun();
    options.pages_per_frame = kMaxBenchPages + 1;
    AdapterMeasurement measured{};
    const blackwall::Status status = RunSyntheticBenchmark(runtime, options, measured);
    SX_REQUIRE(!status.ok());
    SX_REQUIRE(status.code == StatusCode::InvalidArgument);
}

void TestArmRefusesTheFrameLoop() {
    blackwall::XMemRuntime runtime(kTestStoreBytes);
    SX_REQUIRE(runtime.Initialize(DiscreteAdapter()).ok());
    BenchOptions options = SmallRun();
    options.arm = Arm::FrameLoop;
    ArmMeasurement arm{};
    SX_REQUIRE(!RunArm(runtime, options, arm).ok());
}

void RunOneArm(Arm which) {
    blackwall::XMemRuntime runtime(kTestStoreBytes);
    SX_REQUIRE(runtime.Initialize(DiscreteAdapter()).ok());
    BenchOptions options = SmallRun();
    options.arm = which;
    // A short duration and a small range keep the smoke run quick; the real arm
    // runs 60 s on a 64 MiB range.
    options.duration_seconds = 0.03;
    options.arm_range_bytes = 256ull * 1024ull;
    ArmMeasurement arm{};
    SX_REQUIRE(RunArm(runtime, options, arm).ok());
    SX_REQUIRE(arm.name == ArmName(which));
    SX_REQUIRE(!arm.hypothesis.empty());
    SX_REQUIRE(arm.rungs.size() == 2);
    SX_REQUIRE(arm.rungs[0].rung == "rung2-staging-copy");
    SX_REQUIRE(arm.rungs[1].rung == "rung3-opened-heap");
    for (const auto& rung : arm.rungs) {
        SX_REQUIRE(rung.draw_count >= 1);
        SX_REQUIRE(rung.duration_seconds > 0.0);
        SX_REQUIRE(rung.range_bytes == options.arm_range_bytes);
    }
    // The staging rung copies twice the range; the opened heap copies nothing.
    SX_REQUIRE(arm.rungs[0].copies.bytes_per_frame_mean == 2 * options.arm_range_bytes);
    SX_REQUIRE(arm.rungs[1].copies.bytes_per_frame_mean == 0);

    // Both sides executed their own D3D12 path, and the two paths are not the
    // same work twice: rung 2 moves the whole range through the GPU, rung 3
    // moves only what it reads back.
    if (arm.rungs[0].gpu.executed || arm.rungs[1].gpu.executed) {
        for (const auto& rung : arm.rungs) {
            SX_REQUIRE(rung.gpu.executed);
            SX_REQUIRE(rung.gpu.frames >= 1);
            SX_REQUIRE(rung.gpu.fence_high_water > 0);
            SX_REQUIRE(rung.gpu.draws >= 1);
            SX_REQUIRE(rung.gpu.checksum != 0);
            SX_REQUIRE(rung.gpu.dirty_pages <= rung.gpu.watched_pages);
            // A watched region whose watch never worked would report zero dirty
            // pages for a reason that has nothing to do with the GPU.
            if (rung.gpu.watched_pages > 0) {
                SX_REQUIRE(rung.gpu.watch_verified);
            }
        }
        SX_REQUIRE(arm.rungs[0].gpu.path != arm.rungs[1].gpu.path);
        // Both sides moved the same bytes through the GPU, so a readback of one
        // is a readback of the other: the two paths preserve the range.
        if (arm.rungs[0].gpu.verified_frames == arm.rungs[0].gpu.frames &&
            arm.rungs[1].gpu.verified_frames == arm.rungs[1].gpu.frames) {
            SX_REQUIRE(arm.rungs[0].gpu.checksum == arm.rungs[1].gpu.checksum);
        }
        if (arm.rungs[1].gpu.fallback.empty()) {
            // Per frame, because a duration-limited run does not give both sides
            // the same number of frames.
            const uint64_t rung2_bytes = arm.rungs[0].gpu.bytes_copied / arm.rungs[0].gpu.frames;
            const uint64_t rung3_bytes = arm.rungs[1].gpu.bytes_copied / arm.rungs[1].gpu.frames;
            SX_REQUIRE(rung3_bytes < rung2_bytes);
        }
    }
}

void TestAllArms() {
    RunOneArm(Arm::R1Rung2VsRung3);
    RunOneArm(Arm::R2Rung3Faults);
    RunOneArm(Arm::R3RowmajorSample);
}

void TestJsonAndTextCoverM2() {
    TitleMeasurement measurement{};
    measurement.title_id = "m2-synthetic";
    measurement.build = "blackwall 0.1.0 (release)";
    measurement.host = "test host";
    measurement.arms = {"frame-loop"};

    AdapterMeasurement adapter{};
    adapter.description = "synthetic discrete adapter";
    adapter.adapter_class = blackwall::XMemAdapterClass::Discrete;
    adapter.heap_plan = "discrete-staged";
    adapter.r2_rung = "rung3-opened-heap";
    adapter.output_resolution = Resolution{1920, 1080};
    adapter.cache_mode = "warm";
    adapter.cache = blackwall::bench::CacheStats{4, 0, 1};
    adapter.rendered.fps = 120.0;
    adapter.presented.fps = 60.0;
    adapter.memory.measured = true;
    adapter.memory.peak_rss_bytes = 1024;
    adapter.memory.peak_commit_bytes = 2048;
    blackwall::bench::ResolutionRungMeasurement rung{};
    rung.internal = Resolution{1280, 720};
    rung.output = Resolution{1920, 1080};
    rung.pages_per_frame = 57;
    rung.cache_mode = "warm";
    rung.rendered.fps = 200.0;
    rung.presented.fps = 190.0;
    rung.memory.peak_rss_bytes = 1024;
    rung.gpu.path = "resolution-ladder-internal-upscale";
    rung.gpu.adapter = "synthetic discrete adapter";
    rung.gpu.executed = true;
    rung.gpu.frames = 4;
    rung.gpu.verified_frames = 4;
    rung.gpu.draws = 8;
    rung.gpu.pixels_rendered = 921600;
    rung.gpu.pixels_upscaled = 8294400;
    rung.gpu.fence_high_water = 5;
    rung.gpu.checksum = 1234567;
    rung.gpu.present_path = "queue-submit";
    adapter.rungs = {rung};
    measurement.adapters = {adapter};

    ArmMeasurement arm{};
    arm.arm = Arm::R2Rung3Faults;
    arm.name = "r2-rung3-faults";
    arm.hypothesis = "rung 3 serves an R2 range without a readback stall";
    arm.duration_seconds = 0.05;
    blackwall::bench::ArmRungMeasurement arm_rung{};
    arm_rung.rung = "rung3-opened-heap";
    arm_rung.range_class = "R2-cpu-and-gpu";
    arm_rung.shape = "buffer";
    arm_rung.range_bytes = 4096;
    arm_rung.draw_count = 7;
    arm_rung.gpu.path = "rung3-gpu-write-in-place";
    arm_rung.gpu.executed = true;
    arm_rung.gpu.frames = 3;
    arm_rung.gpu.verified_frames = 3;
    arm_rung.gpu.draws = 3;
    arm_rung.gpu.fence_high_water = 4;
    arm_rung.gpu.checksum = 7654321;
    arm_rung.gpu.dirty_pages = 12;
    arm_rung.gpu.watched_pages = 64;
    arm.rungs = {arm_rung};
    measurement.arm_results = {arm};

    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    SX_REQUIRE(json.front() == '{');
    SX_REQUIRE(json.back() == '\n');
    SX_REQUIRE(Contains(json, "\"schema\": \"blackwall.bench.title/1\""));
    SX_REQUIRE(Contains(json, "\"rendered_fps\": 120.000"));
    SX_REQUIRE(Contains(json, "\"presented_fps\": 60.000"));
    SX_REQUIRE(Contains(json, "\"rendered_one_percent_low_fps\""));
    SX_REQUIRE(Contains(json, "\"presented_frame_ms_p99\""));
    SX_REQUIRE(Contains(json, "\"memory\": {"));
    SX_REQUIRE(Contains(json, "\"peak_rss_bytes\": 1024"));
    SX_REQUIRE(Contains(json, "\"peak_commit_bytes\": 2048"));
    SX_REQUIRE(Contains(json, "\"cache_mode\": \"warm\""));
    SX_REQUIRE(Contains(json, "\"output_resolution\": {"));
    SX_REQUIRE(Contains(json, "\"pages_per_frame\": 57"));
    SX_REQUIRE(Contains(json, "\"rungs\": ["));
    SX_REQUIRE(Contains(json, "\"arm_results\": ["));
    SX_REQUIRE(Contains(json, "\"hypothesis\""));
    SX_REQUIRE(Contains(json, "\"range_class\": \"R2-cpu-and-gpu\""));
    SX_REQUIRE(Contains(json, "\"gpu\": {"));
    SX_REQUIRE(Contains(json, "\"path\": \"resolution-ladder-internal-upscale\""));
    SX_REQUIRE(Contains(json, "\"path\": \"rung3-gpu-write-in-place\""));
    SX_REQUIRE(Contains(json, "\"verified_frames\": 3"));
    SX_REQUIRE(Contains(json, "\"pixels_rendered\": 921600"));
    SX_REQUIRE(Contains(json, "\"pixels_upscaled\": 8294400"));
    SX_REQUIRE(Contains(json, "\"fence_high_water\": 5"));
    SX_REQUIRE(Contains(json, "\"checksum\": 7654321"));
    SX_REQUIRE(Contains(json, "\"dirty_pages\": 12"));
    SX_REQUIRE(Contains(json, "\"present_path\": \"queue-submit\""));

    std::string text;

    SX_REQUIRE(WriteTitleText(measurement, text).ok());
    SX_REQUIRE(Contains(text, "rendered vs presented fps"));
    SX_REQUIRE(Contains(text, "process memory"));
    SX_REQUIRE(Contains(text, "resolution ladder (internal -> output)"));
    SX_REQUIRE(Contains(text, "resolution ladder D3D12 work"));
    SX_REQUIRE(Contains(text, "resolution-ladder-internal-upscale"));
    SX_REQUIRE(Contains(text, "ADR 0004 arms"));
    SX_REQUIRE(Contains(text, "arm: r2-rung3-faults"));
    SX_REQUIRE(Contains(text, "1280x720"));
    SX_REQUIRE(Contains(text, "rung3-opened-heap"));
    SX_REQUIRE(Contains(text, "rung3-gpu-write-in-place"));
}

#if defined(_WIN32)
std::string BenchPath(const char* name) {
    return (std::filesystem::path(BLACKWALL_BINARY_DIR) / name).string();
}

std::string ReadTextFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    std::string text;
    char buffer[4096];
    while (file.read(buffer, sizeof(buffer))) {
        text.append(buffer, static_cast<size_t>(file.gcount()));
    }
    text.append(buffer, static_cast<size_t>(file.gcount()));
    return text;
}

int RunBench(const std::string& exe, const std::vector<std::string>& args) {
    std::vector<const char*> argv;
    argv.push_back(exe.c_str());
    for (const std::string& arg : args) {
        argv.push_back(arg.c_str());
    }
    argv.push_back(nullptr);
    return static_cast<int>(_spawnv(_P_WAIT, exe.c_str(), argv.data()));
}
#endif

void TestArmCliSkipsStage4ByDefault() {
#if defined(_WIN32)
    const std::string exe = BenchPath("blackwall_bench.exe");
    const std::string default_json = BenchPath("bench-arm-default.json");
    SX_REQUIRE(RunBench(exe, {"--arm", "r1-rung2-vs-rung3", "--duration-s", "0.01",
                              "--json", default_json}) == 0);
    const std::string default_text = ReadTextFile(default_json);
    SX_REQUIRE(Contains(default_text, "\"arm_results\""));
    SX_REQUIRE(!Contains(default_text, "\"stage4\""));
    SX_REQUIRE(Contains(default_text, "arm-scoped by default"));
    std::remove(default_json.c_str());

    const std::string no_stage4_json = BenchPath("bench-arm-no-stage4.json");
    SX_REQUIRE(RunBench(exe, {"--arm", "r1-rung2-vs-rung3", "--duration-s", "0.01",
                              "--no-stage4", "--json", no_stage4_json}) == 0);
    SX_REQUIRE(!Contains(ReadTextFile(no_stage4_json), "\"stage4\""));
    std::remove(no_stage4_json.c_str());

    const std::string require_json = BenchPath("bench-arm-require-targets.json");
    SX_REQUIRE(RunBench(exe, {"--arm", "r1-rung2-vs-rung3", "--duration-s", "0.01",
                              "--require-targets", "--json", require_json}) == 2);
    const std::string require_text = ReadTextFile(require_json);
    SX_REQUIRE(Contains(require_text, "\"stage4\""));
    SX_REQUIRE(Contains(require_text, "\"measured_per_title\": false"));
    std::remove(require_json.c_str());
#endif
}

}  // namespace

int main() {
    TestFramerateReport();
    TestFramerateGrowsWithAThrottle();
    TestProcessMemorySampleIsMeasured();
    TestLinuxProcessMemoryParser();
    TestProcessMemorySampler();
    TestArmNamesAndRanges();
    TestDefaultLadderHasThreeRungs();
    TestResolutionLadder();
    TestColdAndWarmCache();
    TestRenderedAndPresentedDisagree();
    TestRungIsReportedForTheSingleRun();
    TestRefusesMorePagesThanTheCeiling();
    TestArmRefusesTheFrameLoop();
    TestAllArms();
    TestArmCliSkipsStage4ByDefault();
    TestJsonAndTextCoverM2();
    std::printf("test_bench_extended: all checks passed\n");
    return 0;
}
