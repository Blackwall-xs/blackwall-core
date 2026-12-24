// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

// Issue #529: the versioned frame log and the offline comparison tool.
// Issue #568: frame-period statistics, hitch counts and period thresholds.
// Issue #757: schema v3, the optional per-frame `gpu_us` field, the bounded
// timestamp pair and the GPU duration reported beside the frame period.
// Issue #649: the session metadata comment line built at boot, its device-free
// builder, the class B gate, the one-time store and the real present-pacer
// path from boot metadata to a written line before frame 0.
//
// What has to hold, all device-free and deterministic:
//   * the header carries the version; a reader accepts v1 and v2 and refuses
//     any other version;
//   * a formatted record parses back to the same sample, and a malformed
//     record is an error rather than a silently dropped line;
//   * the summary reports the nearest-rank median, p95 and p99, the timed-out
//     frame count, the pacing-miss count and the dropped count;
//   * the frame-period statistics report mean, p95, p99, 1 percent low, max
//     and hitch count over `cpu_us + gpu_wait_us`, against hand-computed
//     values for steady, hitched and variable series;
//   * a closed v2 log ends with one session summary line, and a malformed,
//     duplicated or misplaced summary is refused;
//   * timing windows are maximal runs of consecutive matched frames over the
//     threshold, with the first and last frame index and their sample values;
//   * a requested threshold turns into a violation, in text and in JSON, and
//     the comparison tool exits 1 on it and 0 when it is met;
//   * the writer is armed by `BLACKWALL_FRAME_LOG=1` alone, and the pacer
//     appends one record per closed frame with the timeout and dropped flags.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/gpu/pass_profiler.h"
#include "blackwall/gpu/present_pacing.h"
#include "blackwall/core/config.h"
#include "blackwall/runtime/frame_log.h"
#include "blackwall/runtime/frame_log_session.h"
#include "blackwall/version.hpp"

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/wait.h>
#endif

// Issue #1000: thread-local allocation counting for the flight recorder hot
// path. Only the thread that arms the flag counts, so the background formatter
// thread of the recorder and the test's own setup never contribute.
namespace {
thread_local bool t_count_allocations = false;
thread_local std::size_t t_allocations = 0;
}  // namespace

void* operator new(std::size_t size) {
    if (t_count_allocations) ++t_allocations;
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) throw std::bad_alloc();
    return memory;
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

namespace {

int g_failures = 0;
std::string g_self_exe;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "[frame-log] FAILED: %s at %s:%d\n", #cond, __FILE__, \
                         __LINE__);                                                      \
            ++g_failures;                                                            \
        }                                                                            \
    } while (0)

using blackwall::BottleneckRule;
using blackwall::BottleneckRuleHit;
using blackwall::BottleneckRunSummary;
using blackwall::BottleneckThreadRole;
using blackwall::BottleneckVerdict;
using blackwall::BuildSessionMetadata;
using blackwall::BuildSessionMetadataFromBoot;
using blackwall::EmulatorConfig;
using blackwall::FrameLogSessionBootInput;
using blackwall::CompareFrameLogs;
using blackwall::CompareFrameLogSessionMetadata;
using blackwall::EvaluateBottleneckVerdict;
using blackwall::FormatFrameLogBottleneckVerdict;
using blackwall::FormatFrameLogComparison;
using blackwall::ParseFrameLogVerdict;
using blackwall::PublishBootSessionMetadata;
using blackwall::TargetFrameRateFromCap;
using blackwall::SummarizeBottleneckRun;
using blackwall::FormatFrameLogComparisonJson;
using blackwall::FormatFrameLogSample;
using blackwall::FormatFrameLogSessionSummary;
using blackwall::FrameLogComparisonOptions;
using blackwall::FrameLogHeaderLine;
using blackwall::FrameLogSample;
using blackwall::FrameLogSessionMetadata;
using blackwall::FrameLogSessionSummary;
using blackwall::FrameLogSwitchOn;
using blackwall::FramePeriodStatistics;
using blackwall::FramePresentMode;
using blackwall::FrameTimingWindow;
using blackwall::SanitizeSessionValue;
using blackwall::SetSessionMetadata;
using blackwall::TakePendingSessionMetadata;
using blackwall::ParseFrameLogText;
using blackwall::ReadFrameLogFile;
using blackwall::ResetPendingSessionMetadataForTests;
using blackwall::SessionBuildId;
using blackwall::SessionStartUtc;
using blackwall::SummarizeFrameLog;
using blackwall::SummarizeFramePeriods;
using blackwall::gpu::passes::FrameGpuQueryResult;
using blackwall::gpu::passes::FrameGpuQueryPort;
using blackwall::gpu::passes::FrameGpuTickAdapter;
using blackwall::gpu::passes::FrameGpuTicks;
using blackwall::gpu::passes::FrameGpuTimestampPair;
using blackwall::gpu::passes::kFrameGpuMaxUs;
using blackwall::gpu::passes::ResolveFrameGpuUs;

FrameLogSample MakeSample(uint64_t frame, uint64_t cpu_us) {
    FrameLogSample sample{};
    sample.frame = frame;
    sample.cpu_us = cpu_us;
    sample.gpu_wait_us = cpu_us / 4;
    sample.pacing_target_us = 16667;
    sample.present_mode = FramePresentMode::SoftwareTimer;
    return sample;
}

std::string LogText(const std::vector<FrameLogSample>& samples) {
    std::string text = FrameLogHeaderLine() + "\n";
    for (const FrameLogSample& sample : samples) text += FormatFrameLogSample(sample) + "\n";
    return text;
}

std::string TempPath(const char* name) {
    return (std::filesystem::path(BLACKWALL_BINARY_DIR) / name).string();
}

std::string ToolPath() {
#if defined(_WIN32)
    return TempPath("blackwall_frame_log_compare.exe");
#else
    return TempPath("blackwall_frame_log_compare");
#endif
}

bool SetEnv(const char* name, const char* value) {
#if defined(_WIN32)
    return _putenv_s(name, value) == 0;
#else
    return value && value[0] ? setenv(name, value, 1) == 0 : unsetenv(name) == 0;
#endif
}

void WriteFile(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

// Runs the comparison tool without a shell and answers its exit status, so a
// path with a space or a quote cannot change the command that runs.
int RunTool(const std::string& exe, const std::vector<std::string>& args) {
#if defined(_WIN32)
    std::vector<const char*> argv;
    argv.push_back(exe.c_str());
    for (const std::string& arg : args) argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    return static_cast<int>(_spawnv(_P_WAIT, exe.c_str(), argv.data()));
#else
    std::string command = "\"" + exe + "\"";
    for (const std::string& arg : args) command += " \"" + arg + "\"";
    const int result = std::system(command.c_str());
    return WIFEXITED(result) ? WEXITSTATUS(result) : -1;
#endif
}

// Runs the tool through a pipe and captures its stdout, so the JSON-only
// stdout contract of `--json -` can be checked.
int RunToolCapture(const std::string& exe, const std::vector<std::string>& args,
                   std::string* output) {
    // `call` keeps cmd from stripping the outer quotes of a quoted executable
    // path when _popen hands the string to `cmd /c`.
#if defined(_WIN32)
    std::string command = "call \"" + exe + "\"";
#else
    std::string command = "\"" + exe + "\"";
#endif
    for (const std::string& arg : args) command += " \"" + arg + "\"";
#if defined(_WIN32)
    std::FILE* pipe = _popen(command.c_str(), "rb");
#else
    std::FILE* pipe = popen(command.c_str(), "r");
#endif
    if (!pipe) return -1;
    char buffer[4096];
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), pipe)) > 0) {
        output->append(buffer, read);
    }
#if defined(_WIN32)
    return _pclose(pipe);
#else
    const int status = pclose(pipe);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

// The writer emits v3; a reader accepts v1, v2 and v3 and refuses any other
// version.
void TestHeaderAndVersion() {
    CHECK(FrameLogHeaderLine() == "blackwall-frame-log v3");
    std::vector<FrameLogSample> samples;
    std::string error;
    CHECK(ParseFrameLogText("blackwall-frame-log v1\n", &samples, &error));
    CHECK(samples.empty() && error.empty());
    CHECK(ParseFrameLogText("blackwall-frame-log v2\n", &samples, &error));
    CHECK(samples.empty() && error.empty());
    CHECK(ParseFrameLogText("blackwall-frame-log v3\n", &samples, &error));
    CHECK(samples.empty() && error.empty());
    CHECK(!ParseFrameLogText("blackwall-frame-log v4\n", &samples, &error));
    CHECK(!error.empty());
    CHECK(!ParseFrameLogText("blackwall-frame-log v0\n", &samples, &error));
    CHECK(!error.empty());
    CHECK(!ParseFrameLogText("", &samples, &error));
    CHECK(!ParseFrameLogText("frame=0 cpu_us=1\n", &samples, &error));
}

// A record survives the round trip; a broken one is an error, not a skip.
void TestRecordRoundTrip() {
    FrameLogSample sample = MakeSample(7, 12345);
    sample.gpu_wait_us = 4321;
    sample.pacing_target_us = 8333;
    sample.present_mode = FramePresentMode::HardwareVblank;
    sample.dropped = true;
    sample.timeout = true;
    const std::string line = FormatFrameLogSample(sample);
    CHECK(line == "frame=7 cpu_us=12345 gpu_wait_us=4321 present_mode=vblank "
                  "pacing_target_us=8333 flags=dropped+timeout");
    std::vector<FrameLogSample> samples;
    std::string error;
    CHECK(ParseFrameLogText("blackwall-frame-log v1\n# comment\n\n" + line + "\n", &samples, &error));
    CHECK(samples.size() == 1);
    CHECK(samples.size() == 1 && samples[0].frame == 7 && samples[0].cpu_us == 12345 &&
          samples[0].gpu_wait_us == 4321 && samples[0].pacing_target_us == 8333 &&
          samples[0].present_mode == FramePresentMode::HardwareVblank && samples[0].dropped &&
          samples[0].timeout);

    const std::vector<std::string> bad = {
        "frame=0 cpu_us=1 gpu_wait_us=0 present_mode=software",  // missing keys
        "frame=x cpu_us=1 gpu_wait_us=0 present_mode=software pacing_target_us=1 flags=none",
        "frame=0 cpu_us=1 gpu_wait_us=0 present_mode=vrr pacing_target_us=1 flags=none",
        "frame=0 cpu_us=1 gpu_wait_us=0 present_mode=software pacing_target_us=1 flags=late",
        "frame=0 cpu_us=1 gpu_wait_us=0 present_mode=software pacing_target_us=1 flags=none extra=1",
        // A repeated key in one record is refused, not last-value-wins.
        "frame=0 frame=1 cpu_us=1 gpu_wait_us=0 present_mode=software pacing_target_us=1 flags=none",
        "frame=0 cpu_us=1 cpu_us=2 gpu_wait_us=0 present_mode=software pacing_target_us=1 flags=none",
    };
    for (const std::string& record : bad) {
        std::string record_error;
        CHECK(!ParseFrameLogText("blackwall-frame-log v1\n" + record + "\n", &samples, &record_error));
        CHECK(!record_error.empty());
        CHECK(samples.empty());
    }

    // Frame ids must strictly ascend: the window merge walks both logs by id,
    // so a repeated or out-of-order frame is refused at parse time.
    const std::string first = "frame=0 cpu_us=1 gpu_wait_us=0 present_mode=software pacing_target_us=1 flags=none";
    const std::string fifth = "frame=5 cpu_us=1 gpu_wait_us=0 present_mode=software pacing_target_us=1 flags=none";
    CHECK(!ParseFrameLogText("blackwall-frame-log v1\n" + first + "\n" + first + "\n", &samples, &error));
    CHECK(!error.empty() && samples.empty());
    CHECK(!ParseFrameLogText("blackwall-frame-log v1\n" + fifth + "\n" + first + "\n", &samples, &error));
    CHECK(!error.empty() && samples.empty());
    CHECK(ParseFrameLogText("blackwall-frame-log v1\n" + first + "\n" + fifth + "\n", &samples, &error));
    CHECK(samples.size() == 2 && samples[0].frame == 0 && samples[1].frame == 5);
}

// Nearest-rank percentiles and the three counters, at the harness's own rule.
void TestSummary() {
    std::vector<FrameLogSample> samples;
    for (uint64_t i = 0; i < 100; ++i) {
        FrameLogSample sample = MakeSample(i, 1000 + i);  // 1000 .. 1099
        sample.pacing_target_us = 1050;
        sample.timeout = (i == 5 || i == 50 || i == 99);
        sample.dropped = (i == 6 || i == 7);
        samples.push_back(sample);
    }
    const blackwall::FrameLogStatistics stats = SummarizeFrameLog(samples);
    CHECK(stats.frames == 100);
    CHECK(stats.median_us == 1049);
    CHECK(stats.p95_us == 1094);
    CHECK(stats.p99_us == 1098);
    CHECK(stats.timed_out == 3);
    CHECK(stats.dropped == 2);
    CHECK(stats.pacing_misses == 49);  // 1051 .. 1099

    const blackwall::FrameLogStatistics empty = SummarizeFrameLog({});
    CHECK(empty.frames == 0 && empty.median_us == 0 && empty.p95_us == 0 && empty.p99_us == 0);
    // A target of zero is unpaced, so it is never a miss.
    FrameLogSample unpaced = MakeSample(0, 999999);
    unpaced.pacing_target_us = 0;
    CHECK(SummarizeFrameLog({unpaced}).pacing_misses == 0);
}

// Frame-period statistics over `cpu_us + gpu_wait_us`: steady, hitched and
// variable series against hand-computed values; the hitch threshold is strict
// and configurable.
void TestFramePeriodStatistics() {
    // Steady: 100 frames of 16667 us, split between cpu_us and gpu_wait_us.
    std::vector<FrameLogSample> steady;
    for (uint64_t i = 0; i < 100; ++i) {
        FrameLogSample sample = MakeSample(i, 12000);
        sample.gpu_wait_us = 4667;
        steady.push_back(sample);
    }
    const FramePeriodStatistics steady_stats = SummarizeFramePeriods(steady);
    CHECK(steady_stats.frames == 100);
    CHECK(steady_stats.mean_us == 16667);
    CHECK(steady_stats.p95_us == 16667);
    CHECK(steady_stats.p99_us == 16667);
    CHECK(steady_stats.low1_us == 16667);
    CHECK(steady_stats.max_us == 16667);
    CHECK(steady_stats.hitches == 0);
    CHECK(steady_stats.hitch_threshold_us == 50000);

    // Hitched: three 60000 us hitches among the 100 steady frames.
    std::vector<FrameLogSample> hitched = steady;
    hitched[4].cpu_us = 30000;
    hitched[4].gpu_wait_us = 30000;
    hitched[50].cpu_us = 60000;
    hitched[50].gpu_wait_us = 0;
    hitched[99].cpu_us = 20000;
    hitched[99].gpu_wait_us = 40000;
    const FramePeriodStatistics hitched_stats = SummarizeFramePeriods(hitched);
    CHECK(hitched_stats.frames == 100);
    // 97 * 16667 + 3 * 60000 = 1796699; / 100 = 17966 (floored).
    CHECK(hitched_stats.mean_us == 17966);
    // Ranks 1..97 are 16667, ranks 98..100 are 60000.
    CHECK(hitched_stats.p95_us == 16667);  // rank ceil(0.95 * 100) = 95
    CHECK(hitched_stats.p99_us == 60000);  // rank ceil(0.99 * 100) = 99
    CHECK(hitched_stats.low1_us == 60000);  // slowest ceil(100 / 100) = 1
    CHECK(hitched_stats.max_us == 60000);
    CHECK(hitched_stats.hitches == 3);
    // The threshold is strict: a period equal to it is not a hitch.
    CHECK(SummarizeFramePeriods(hitched, 60000).hitches == 0);
    CHECK(SummarizeFramePeriods(hitched, 59999).hitches == 3);
    CHECK(SummarizeFramePeriods(hitched, 60000).p99_us == 60000);

    // Variable: 200 frames whose periods are 1..200 us, split between the two
    // halves of the period.
    std::vector<FrameLogSample> variable;
    for (uint64_t i = 1; i <= 200; ++i) {
        FrameLogSample sample = MakeSample(i - 1, i / 2);
        sample.gpu_wait_us = i - i / 2;
        variable.push_back(sample);
    }
    const FramePeriodStatistics var = SummarizeFramePeriods(variable);
    CHECK(var.frames == 200);
    CHECK(var.mean_us == 100);  // 20100 / 200 = 100 (floored)
    CHECK(var.p95_us == 190);   // rank ceil(0.95 * 200) = 190
    CHECK(var.p99_us == 198);   // rank ceil(0.99 * 200) = 198
    CHECK(var.low1_us == 199);  // slowest 2: (199 + 200) / 2 = 199.5 floored
    CHECK(var.max_us == 200);
    CHECK(var.hitches == 0);

    // Empty series answers zeros.
    const FramePeriodStatistics none = SummarizeFramePeriods({});
    CHECK(none.frames == 0 && none.mean_us == 0 && none.p95_us == 0 && none.p99_us == 0 &&
          none.low1_us == 0 && none.max_us == 0 && none.hitches == 0);
}

// A closed writer appends one session summary line; a reader accepts v1 and
// v2 and refuses a malformed, duplicated or misplaced summary.
void TestSessionSummaryRecord() {
    const std::string path = TempPath("test_frame_log_summary.txt");
    std::remove(path.c_str());
    std::vector<FrameLogSample> series;
    for (uint64_t i = 0; i < 10; ++i) {
        FrameLogSample sample = MakeSample(i, 10000);
        sample.gpu_wait_us = 6667;  // 16667 us period
        if (i == 3) {
            sample.cpu_us = 30000;
            sample.gpu_wait_us = 30000;  // one 60000 us hitch
        }
        series.push_back(sample);
    }
    {
        blackwall::FrameLogWriter writer(path);
        CHECK(writer.ok());
        for (const FrameLogSample& sample : series) writer.Record(sample);
        writer.Flush();
        writer.Finish();
        CHECK(writer.ok());  // a clean finish is not a write failure
        writer.Finish();     // idempotent: no second summary line
    }
    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    CHECK(text.rfind("blackwall-frame-log v3\n", 0) == 0);
    // No record carried gpu_us: the v3 summary line keeps the v2 shape and no
    // gpu block is written.
    CHECK(text.find(" gpu_frames=") == std::string::npos);
    std::vector<FrameLogSample> samples;
    std::string error;
    FrameLogSessionSummary summary;
    CHECK(ParseFrameLogText(text, &samples, &summary, &error));
    CHECK(error.empty());
    CHECK(samples.size() == 10);
    CHECK(summary.present);
    CHECK(summary.period.frames == 10);
    // 9 periods of 16667 us and one of 60000 us: 210003 / 10 = 21000.
    CHECK(summary.period.mean_us == 21000);
    CHECK(summary.period.p95_us == 60000);
    CHECK(summary.period.p99_us == 60000);
    CHECK(summary.period.low1_us == 60000);
    CHECK(summary.period.max_us == 60000);
    CHECK(summary.period.hitches == 1);
    CHECK(summary.period.hitch_threshold_us == 50000);
    CHECK(FormatFrameLogSessionSummary(summary.period) ==
          "session frames=10 period_mean_us=21000 period_p95_us=60000 period_p99_us=60000 "
          "period_low1_us=60000 period_max_us=60000 hitches=1 hitch_threshold_us=50000");
    const FramePeriodStatistics recomputed = SummarizeFramePeriods(samples);
    CHECK(recomputed.mean_us == summary.period.mean_us &&
          recomputed.p95_us == summary.period.p95_us &&
          recomputed.p99_us == summary.period.p99_us &&
          recomputed.low1_us == summary.period.low1_us &&
          recomputed.max_us == summary.period.max_us &&
          recomputed.hitches == summary.period.hitches);
    // The summary is the log's last line, exactly once.
    const size_t position = text.find("session ");
    CHECK(position != std::string::npos && position > text.rfind("frame=", position));
    CHECK(text.find("session ", position + 1) == std::string::npos);

    // A v1 log parses with no summary, and so does a v2 log cut off before the
    // writer closed; a zero-frame v2 log is the header then the summary.
    const std::string one = FormatFrameLogSample(series[0]);
    CHECK(ParseFrameLogText("blackwall-frame-log v1\n" + one + "\n", &samples, &summary, &error));
    CHECK(samples.size() == 1 && !summary.present);
    CHECK(ParseFrameLogText("blackwall-frame-log v2\n" + one + "\n", &samples, &summary, &error));
    CHECK(samples.size() == 1 && !summary.present);
    const std::string zero_line = FormatFrameLogSessionSummary(FramePeriodStatistics{});
    CHECK(ParseFrameLogText("blackwall-frame-log v2\n" + zero_line + "\n", &samples, &summary,
                            &error));
    CHECK(samples.empty() && summary.present && summary.period.frames == 0);

    // Refusals: the summary is a v2 record and the log's last line.
    const std::string session_line = FormatFrameLogSessionSummary(SummarizeFramePeriods(series));
    const std::vector<std::string> bad_texts = {
        "blackwall-frame-log v1\n" + session_line + "\n",                          // v1: no summary
        "blackwall-frame-log v2\n" + session_line + "\n" + session_line + "\n",  // duplicated
        "blackwall-frame-log v2\n" + one + "\n" + session_line + "\n" + one + "\n",
        "blackwall-frame-log v2\n" + one + "\n" + session_line + "\n",  // 1 record, 10 frames
        "blackwall-frame-log v2\nsession frames=0 period_mean_us=0\n",
        "blackwall-frame-log v2\n" + zero_line + " extra=1\n",
        "blackwall-frame-log v2\n" + zero_line + " frames=0\n",
        "blackwall-frame-log v2\nsession frames=0 period_mean_us=0 period_p95_us=0 "
        "period_p99_us=0 period_low1_us=0 period_max_us=0 hitches=x hitch_threshold_us=0\n",
    };
    for (const std::string& bad : bad_texts) {
        std::string record_error;
        samples.assign(1, series[0]);
        CHECK(!ParseFrameLogText(bad, &samples, &summary, &record_error));
        CHECK(!record_error.empty());
        CHECK(samples.empty());
        CHECK(!summary.present);
    }
    std::remove(path.c_str());
}

// Frame-period statistics and period thresholds in the comparison, including a
// pacing-bound change that leaves cpu_us (and so the v1 percentiles) untouched.
void TestPeriodComparison() {
    std::vector<FrameLogSample> baseline;
    std::vector<FrameLogSample> candidate;
    for (uint64_t i = 0; i < 100; ++i) {
        FrameLogSample sample = MakeSample(i, 8000);
        sample.gpu_wait_us = 8667;  // 16667 us period
        baseline.push_back(sample);
        if (i == 20 || i == 40 || i == 60 || i == 70 || i == 80 || i == 90) {
            sample.gpu_wait_us += 43333;  // 60000 us period, cpu_us unchanged
        }
        candidate.push_back(sample);
    }
    FrameLogComparisonOptions options;
    options.window_threshold_us = 2000;
    const blackwall::FrameLogComparison quiet = CompareFrameLogs(baseline, candidate, options);
    CHECK(quiet.baseline_period.frames == 100 && quiet.candidate_period.frames == 100);
    CHECK(quiet.baseline_period.mean_us == 16667 && quiet.baseline_period.max_us == 16667);
    CHECK(quiet.baseline_period.hitches == 0);
    // 94 * 16667 + 6 * 60000 = 1926698; / 100 = 19266.
    CHECK(quiet.candidate_period.mean_us == 19266);
    CHECK(quiet.candidate_period.p95_us == 60000);  // rank 95 lands on the first hitch
    CHECK(quiet.candidate_period.p99_us == 60000);
    CHECK(quiet.candidate_period.low1_us == 60000);
    CHECK(quiet.candidate_period.max_us == 60000);
    CHECK(quiet.candidate_period.hitches == 6);
    // The frame-time summary and the timing windows miss it: cpu_us never moved.
    CHECK(quiet.candidate.p95_us == 8000 && quiet.baseline.p95_us == 8000);
    CHECK(quiet.windows.empty());
    CHECK(!quiet.ThresholdsExceeded());

    FrameLogComparisonOptions strict = options;
    strict.check_period_p95 = true;
    strict.max_period_p95_delta_us = 1000;
    strict.check_period_low1 = true;
    strict.max_period_low1_delta_us = 1000;
    strict.check_hitch_delta = true;
    strict.max_hitch_delta = 0;
    const blackwall::FrameLogComparison failed = CompareFrameLogs(baseline, candidate, strict);
    CHECK(failed.ThresholdsExceeded());
    CHECK(failed.violations.size() == 3);
    if (failed.violations.size() == 3) {
        CHECK(failed.violations[0] == "period p95 delta 43333 us exceeds 1000 us");
        CHECK(failed.violations[1] == "period 1% low delta 43333 us exceeds 1000 us");
        CHECK(failed.violations[2] == "hitch delta 6 exceeds 0");
    }
    const std::string text = FormatFrameLogComparison(failed, strict);
    CHECK(text.find("baseline period: 100 frames, mean 16667 us, p95 16667 us, p99 16667 us, "
                    "1% low 16667 us, max 16667 us, hitches 0 (threshold 50000 us)") !=
          std::string::npos);
    CHECK(text.find("candidate period: 100 frames, mean 19266 us, p95 60000 us, p99 60000 us, "
                    "1% low 60000 us, max 60000 us, hitches 6 (threshold 50000 us)") !=
          std::string::npos);
    CHECK(text.find("period delta: p95 43333 us, 1% low 43333 us, hitches 6") !=
          std::string::npos);
    CHECK(text.find("threshold exceeded: period p95 delta 43333 us exceeds 1000 us") !=
          std::string::npos);

    const std::string json = FormatFrameLogComparisonJson(failed, strict);
    CHECK(json.find("\"version\": 2") != std::string::npos);
    CHECK(json.find("\"hitch_threshold_us\": 50000") != std::string::npos);
    CHECK(json.find("\"baseline_period\": {\"frames\": 100, \"mean_us\": 16667, \"p95_us\": "
                    "16667, \"p99_us\": 16667, \"low1_us\": 16667, \"max_us\": 16667, "
                    "\"hitches\": 0, \"hitch_threshold_us\": 50000}") != std::string::npos);
    CHECK(json.find("\"candidate_period\": {\"frames\": 100, \"mean_us\": 19266, \"p95_us\": "
                    "60000, \"p99_us\": 60000, \"low1_us\": 60000, \"max_us\": 60000, "
                    "\"hitches\": 6, \"hitch_threshold_us\": 50000}") != std::string::npos);
    CHECK(json.find("\"period_delta_us\": {\"p95\": 43333, \"low1\": 43333}") !=
          std::string::npos);
    CHECK(json.find("\"hitch_delta\": 6") != std::string::npos);

    // The hitch threshold is configurable and strict; a faster candidate is not
    // a period regression.
    FrameLogComparisonOptions at_threshold = options;
    at_threshold.hitch_threshold_us = 60000;
    CHECK(CompareFrameLogs(baseline, candidate, at_threshold).candidate_period.hitches == 0);
    FrameLogComparisonOptions below_threshold = options;
    below_threshold.hitch_threshold_us = 59999;
    CHECK(CompareFrameLogs(baseline, candidate, below_threshold).candidate_period.hitches == 6);
    CHECK(!CompareFrameLogs(candidate, baseline, strict).ThresholdsExceeded());
}

// Windows: runs of consecutive matched frames over the threshold, both ways.
void TestTimingWindows() {
    std::vector<FrameLogSample> baseline;
    std::vector<FrameLogSample> candidate;
    for (uint64_t i = 0; i < 30; ++i) {
        baseline.push_back(MakeSample(i, 8000));
        uint64_t cpu = 8000;
        if (i >= 10 && i <= 14) cpu = 13000;              // +5000, one run of five
        if (i == 20) cpu = 10000;                         // +2000, exactly the threshold
        if (i == 3 || i == 4) cpu = 4000;                 // -4000, a faster run
        candidate.push_back(MakeSample(i, cpu));
    }
    const std::vector<FrameTimingWindow> windows =
        blackwall::FindFrameTimingWindows(baseline, candidate, 2000);
    CHECK(windows.size() == 2);
    if (windows.size() == 2) {
        const FrameTimingWindow& faster = windows[0];
        CHECK(faster.first_frame == 3 && faster.last_frame == 4 && faster.frames == 2);
        CHECK(faster.first_baseline_us == 8000 && faster.first_candidate_us == 4000);
        CHECK(faster.last_baseline_us == 8000 && faster.last_candidate_us == 4000);
        CHECK(faster.peak_delta_us == -4000);
        const FrameTimingWindow& slow = windows[1];
        CHECK(slow.first_frame == 10 && slow.last_frame == 14 && slow.frames == 5);
        CHECK(slow.first_baseline_us == 8000 && slow.first_candidate_us == 13000);
        CHECK(slow.last_baseline_us == 8000 && slow.last_candidate_us == 13000);
        CHECK(slow.peak_delta_us == 5000);
    }
    // A gap below the threshold splits a run into two windows.
    candidate[12].cpu_us = 8000;
    const std::vector<FrameTimingWindow> split =
        blackwall::FindFrameTimingWindows(baseline, candidate, 2000);
    CHECK(split.size() == 3);
    if (split.size() == 3) {
        CHECK(split[1].first_frame == 10 && split[1].last_frame == 11);
        CHECK(split[2].first_frame == 13 && split[2].last_frame == 14);
    }
    // Unmatched frames are ignored and never form a window.
    std::vector<FrameLogSample> shorter(candidate.begin(), candidate.begin() + 12);
    CHECK(blackwall::FindFrameTimingWindows(baseline, shorter, 2000).size() == 2);
    CHECK(blackwall::FindFrameTimingWindows({}, candidate, 2000).empty());
}

// Thresholds become violations in the text and JSON reports.
void TestThresholdsAndReports() {
    std::vector<FrameLogSample> baseline;
    std::vector<FrameLogSample> candidate;
    for (uint64_t i = 0; i < 30; ++i) {
        baseline.push_back(MakeSample(i, 8000));
        candidate.push_back(MakeSample(i, (i >= 10 && i <= 14) ? 13000 : 8000));
    }
    FrameLogComparisonOptions options;
    options.window_threshold_us = 2000;
    const blackwall::FrameLogComparison quiet = CompareFrameLogs(baseline, candidate, options);
    CHECK(!quiet.ThresholdsExceeded());
    CHECK(quiet.windows.size() == 1);
    CHECK(quiet.candidate.p95_us == 13000 && quiet.baseline.p95_us == 8000);

    FrameLogComparisonOptions strict = options;
    strict.check_p95 = true;
    strict.max_p95_delta_us = 1000;
    strict.check_median = true;
    strict.max_median_delta_us = 1000;  // median stays 8000: not exceeded
    strict.check_windows = true;
    strict.max_windows = 0;
    const blackwall::FrameLogComparison failed = CompareFrameLogs(baseline, candidate, strict);
    CHECK(failed.ThresholdsExceeded());
    CHECK(failed.violations.size() == 2);
    const std::string text = FormatFrameLogComparison(failed, strict);
    CHECK(text.find("threshold exceeded: p95 delta 5000 us exceeds 1000 us") != std::string::npos);
    CHECK(text.find("frames 10-14 (5 frames): first baseline 8000 us, candidate 13000 us") !=
          std::string::npos);
    const std::string ok_text = FormatFrameLogComparison(quiet, options);
    CHECK(ok_text.find("thresholds: ok") != std::string::npos);

    const std::string json = FormatFrameLogComparisonJson(failed, strict);
    CHECK(json.find("\"schema\": \"blackwall-frame-log-compare\"") != std::string::npos);
    CHECK(json.find("\"thresholds_exceeded\": true") != std::string::npos);
    CHECK(json.find("\"first_frame\": 10, \"last_frame\": 14, \"frames\": 5") != std::string::npos);
    CHECK(json.find("\"peak_delta_us\": 5000") != std::string::npos);
    const std::string quiet_json = FormatFrameLogComparisonJson(quiet, options);
    CHECK(quiet_json.find("\"thresholds_exceeded\": false") != std::string::npos);
}

// SessionBuildId is the configure-time commit (with -dirty when the worktree
// was dirty) sanitized to a no-space ASCII value.
void TestSessionBuildId() {
    using blackwall::SanitizeSessionValue;
    using blackwall::SessionBuildId;
    std::string expected(blackwall::kBuildCommit);
    if (blackwall::kBuildDirty) expected += "-dirty";
    expected = SanitizeSessionValue(expected);
    if (expected.empty()) expected = "unknown";
    const std::string id = SessionBuildId();
    CHECK(!id.empty());
    CHECK(id == expected);
    CHECK(!id.empty() && id.find(' ') == std::string::npos);
    for (const char c : id) {
        const unsigned char byte = static_cast<unsigned char>(c);
        CHECK(byte > 0x20 && byte != 0x7f && byte < 0x80);
    }
}

// SessionStartUtc is ISO-8601 UTC with no space, control or non-ASCII byte.
void TestSessionStartUtc() {
    using blackwall::SessionStartUtc;
    const std::string utc = SessionStartUtc();
    CHECK(utc.size() == 20);
    CHECK(utc[4] == '-' && utc[7] == '-' && utc[10] == 'T');
    CHECK(utc[13] == ':' && utc[16] == ':' && utc[19] == 'Z');
    for (const char c : utc) {
        const unsigned char byte = static_cast<unsigned char>(c);
        CHECK(byte > 0x20 && byte != 0x7f && byte < 0x80);
    }
}

// The builder fills every field from the injected values, sanitizes invalid
// bytes to the documented charset, and fails closed on a field that leaves
// nothing to encode.
void TestSessionBuilder() {
    using blackwall::BuildSessionMetadata;
    using blackwall::SanitizeSessionValue;

    FrameLogSessionMetadata metadata = BuildSessionMetadata(
        "cl-1234", "Gen9", "1920x1080", 60, "BLACKWALL_FRAME_LOG=1",
        "2026-12-17T12:00:00Z");
    CHECK(metadata.present);
    CHECK(metadata.schema_version == 1);
    CHECK(metadata.build_id == "cl-1234");
    CHECK(metadata.adapter == "Gen9");
    CHECK(metadata.resolution == "1920x1080");
    CHECK(metadata.target_fps == 60);
    CHECK(metadata.switches == "BLACKWALL_FRAME_LOG=1");
    CHECK(metadata.session_start_utc == "2026-12-17T12:00:00Z");

    // Unpaced run reports target_fps 0.
    FrameLogSessionMetadata unpaced = BuildSessionMetadata(
        "cl-1234", "Gen9", "1920x1080", 0, "BLACKWALL_FRAME_LOG=1",
        "2026-12-17T12:00:00Z");
    CHECK(unpaced.present);
    CHECK(unpaced.target_fps == 0);

    // Sanitize replaces invalid bytes with '_' and collapses runs, instead of
    // dropping the whole field.
    FrameLogSessionMetadata spaced = BuildSessionMetadata(
        "cl 1234", "Gen 9", "1920 x1080", 60,
        "BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64",
        "2026-12-17T12:00:00Z");
    CHECK(spaced.present);
    CHECK(spaced.build_id == "cl_1234");
    CHECK(spaced.adapter == "Gen_9");
    CHECK(spaced.resolution == "1920_x1080");
    CHECK(spaced.switches == "BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64");

    // Leading or trailing spaces are trimmed, never encoded as '_'.
    FrameLogSessionMetadata trimmed = BuildSessionMetadata(
        " cl-1234 ", "Gen9", "1920x1080", 60, "BLACKWALL_FRAME_LOG=1",
        "2026-12-17T12:00:00Z");
    CHECK(trimmed.build_id == "cl-1234");

    // A non-ASCII byte is replaced; the field still encodes.
    FrameLogSessionMetadata nonascii = BuildSessionMetadata(
        "cl-\xe2\x98\x85-1234", "Gen9", "1920x1080", 60, "BLACKWALL_FRAME_LOG=1",
        "2026-12-17T12:00:00Z");
    CHECK(nonascii.present);
    CHECK(nonascii.build_id == "cl-_-1234");

    // A control character is replaced.
    FrameLogSessionMetadata control = BuildSessionMetadata(
        "cl-1234\x01", "Gen9", "1920x1080", 60, "BLACKWALL_FRAME_LOG=1",
        "2026-12-17T12:00:00Z");
    CHECK(control.present);
    CHECK(control.build_id == "cl-1234_");

    // Fail closed: a non-empty field that leaves nothing to encode drops the
    // whole metadata instead of emitting an empty value.
    FrameLogSessionMetadata blank = BuildSessionMetadata(
        "   ", "Gen9", "1920x1080", 60, "BLACKWALL_FRAME_LOG=1",
        "2026-12-17T12:00:00Z");
    CHECK(!blank.present);
    CHECK(blackwall::FrameLogSessionHeaderLine(blank).empty());

    // Sanitize keeps encodable values and replaces the rest.
    CHECK(SanitizeSessionValue("Gen9") == "Gen9");
    CHECK(SanitizeSessionValue("cl 1234") == "cl_1234");
    CHECK(SanitizeSessionValue("").empty());
    CHECK(SanitizeSessionValue("a  b") == "a_b");
    CHECK(SanitizeSessionValue(" Gen9 ") == "Gen9");
    CHECK(SanitizeSessionValue("a\x7f" "b") == "a_b");
    CHECK(SanitizeSessionValue("a\x80" "b") == "a_b");
}

// The target rate comes from the effective BLACKWALL_FCAP value: a positive
// decimal is a fixed rate; unset, -1, 0 or garbage is no fixed target.
void TestSessionTargetFrameRate() {
    using blackwall::TargetFrameRateFromCap;
    CHECK(TargetFrameRateFromCap("60") == 60);
    CHECK(TargetFrameRateFromCap("144") == 144);
    CHECK(TargetFrameRateFromCap("0") == 0);
    CHECK(TargetFrameRateFromCap("-1") == 0);
    CHECK(TargetFrameRateFromCap("") == 0);
    CHECK(TargetFrameRateFromCap("60fps") == 0);
    CHECK(TargetFrameRateFromCap(" 60") == 0);
    CHECK(TargetFrameRateFromCap("4294967296") == 0);
}

// Device-free boot builder: every field comes from the resolved runner state,
// including the real BLACKWALL_FRAME_LOG value, the effective frame cap, the
// cache-affecting switches and the documented "unknown" placeholders.
void TestSessionBootBuilder() {
    using blackwall::BuildSessionMetadataFromBoot;
    using blackwall::FrameLogSessionBootInput;
    using blackwall::FrameLogSessionMetadata;

    FrameLogSessionBootInput input;
    input.build_id = "Blackwall_0.1.0_(GPL-3.0-or-later)";
    input.adapter = "AMD Radeon RX 7900 XTX";
    input.resolution.clear();  // the runner knows no render size at boot
    input.frame_cap = "60";
    input.frame_log_switch = "1";
    input.cache_affecting_switches = {"BLACKWALL_PIXEL_LANE=64",
                                      "BLACKWALL_GPU_BACKEND=vulkan"};
    input.session_start_utc = "2026-12-17T12:00:00Z";
    FrameLogSessionMetadata metadata = BuildSessionMetadataFromBoot(input);
    CHECK(metadata.present);
    CHECK(metadata.build_id == "Blackwall_0.1.0_(GPL-3.0-or-later)");
    CHECK(metadata.adapter == "AMD_Radeon_RX_7900_XTX");
    CHECK(metadata.resolution == "unknown");
    CHECK(metadata.target_fps == 60);
    CHECK(metadata.switches ==
          "BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64,BLACKWALL_GPU_BACKEND=vulkan");
    CHECK(metadata.session_start_utc == "2026-12-17T12:00:00Z");

    // An unset frame log switch records 0; an unset adapter and an explicit
    // resolution keep their own values.
    input.adapter.clear();
    input.resolution = "1920x1080";
    input.frame_cap = "-1";
    input.frame_log_switch.clear();
    input.cache_affecting_switches.clear();
    metadata = BuildSessionMetadataFromBoot(input);
    CHECK(metadata.present);
    CHECK(metadata.adapter == "unknown");
    CHECK(metadata.resolution == "1920x1080");
    CHECK(metadata.target_fps == 0);
    CHECK(metadata.switches == "BLACKWALL_FRAME_LOG=0");

    // A switch value other than exact "1" is off, exactly as the writer reads
    // it; a profile-published cap is the target rate.
    input.frame_cap = "120";
    input.frame_log_switch = "0";
    metadata = BuildSessionMetadataFromBoot(input);
    CHECK(metadata.target_fps == 120);
    CHECK(metadata.switches == "BLACKWALL_FRAME_LOG=0");
}

// Class B gate off/on, the one-time store and the test reset hook.
void TestSessionGateOffAndOn() {
    using blackwall::EmulatorConfig;
    using blackwall::FrameLogSessionBootInput;
    using blackwall::FrameLogSessionMetadata;
    using blackwall::PublishBootSessionMetadata;
    using blackwall::ResetPendingSessionMetadataForTests;
    using blackwall::SetSessionMetadata;
    using blackwall::TakePendingSessionMetadata;

    // Off by default: the runner config carries the switch off.
    CHECK(!EmulatorConfig{}.enable_frame_log_session);

    FrameLogSessionBootInput input;
    input.build_id = "cl-1234";
    input.adapter = "Gen9";
    input.resolution = "1920x1080";
    input.frame_cap = "60";
    input.frame_log_switch = "1";
    input.cache_affecting_switches = {"BLACKWALL_PIXEL_LANE=64"};
    input.session_start_utc = "2026-12-17T12:00:00Z";

    // Gate off: nothing pending, nothing in the environment, nothing written
    // by the take.
    ResetPendingSessionMetadataForTests();
    PublishBootSessionMetadata(false, input);
    CHECK(!TakePendingSessionMetadata().present);
    {
        const char* off_env = std::getenv(blackwall::kFrameLogSessionEnvName);
        CHECK(off_env == nullptr || off_env[0] == '\0');
    }

    // Gate on: the metadata is published once and taken once. The production
    // publish also encodes the line into the internal environment variable the
    // writer module and a child process read.
    ResetPendingSessionMetadataForTests();
    PublishBootSessionMetadata(true, input);
    const char* published_env = std::getenv(blackwall::kFrameLogSessionEnvName);
    CHECK(published_env != nullptr);
    blackwall::FrameLogSessionMetadata from_env{};
    CHECK(blackwall::ParseFrameLogSessionMetadata(published_env != nullptr ? published_env : "",
                                                  &from_env));
    CHECK(from_env.present);
    CHECK(from_env.build_id == "cl-1234");
    CHECK(from_env.adapter == "Gen9");
    CHECK(from_env.resolution == "1920x1080");
    CHECK(from_env.target_fps == 60);
    CHECK(from_env.switches == "BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64");
    CHECK(from_env.session_start_utc == "2026-12-17T12:00:00Z");
    const FrameLogSessionMetadata taken = TakePendingSessionMetadata();
    CHECK(taken.present);
    CHECK(taken.build_id == "cl-1234");
    CHECK(taken.adapter == "Gen9");
    CHECK(taken.resolution == "1920x1080");
    CHECK(taken.target_fps == 60);
    CHECK(taken.switches == "BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64");
    CHECK(taken.session_start_utc == "2026-12-17T12:00:00Z");
    // Consumed: a second take yields empty metadata.
    CHECK(!TakePendingSessionMetadata().present);

    // Setting metadata after the take is a no-op: nothing pending.
    SetSessionMetadata(taken);
    CHECK(!TakePendingSessionMetadata().present);

    // The test reset hook really clears both the pending metadata and the
    // consumed flag, so a fresh publish reaches the take again.
    ResetPendingSessionMetadataForTests();
    CHECK(!TakePendingSessionMetadata().present);
    ResetPendingSessionMetadataForTests();
    PublishBootSessionMetadata(true, input);
    CHECK(TakePendingSessionMetadata().present);
    // Leave the process environment and the store clean for the next test.
    ResetPendingSessionMetadataForTests();
}

// A direct writer emits the header, then the session line, then frame 0, and
// only one session line. A log without metadata carries no session line.
void TestSessionWriterLineOrdering() {
    using blackwall::FrameLogSessionMetadata;
    using blackwall::FrameLogWriter;
    using blackwall::ReadFrameLogFile;

    const std::string path = TempPath("test_frame_log_session_before_frame0.txt");
    std::remove(path.c_str());

    FrameLogSessionMetadata metadata{};
    metadata.present = true;
    metadata.build_id = "cl-1234";
    metadata.adapter = "Gen9";
    metadata.resolution = "1920x1080";
    metadata.target_fps = 60;
    metadata.switches = "BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64";
    metadata.session_start_utc = "2026-12-17T12:00:00Z";
    {
        FrameLogWriter writer(path, metadata);
        CHECK(writer.ok());
        writer.Record(MakeSample(0, 500));
        writer.Record(MakeSample(1, 12345));
        writer.Finish();
    }
    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    const size_t header_pos = text.find("blackwall-frame-log v3");
    const size_t session_pos = text.find("# blackwall-frame-log session");
    const size_t frame0_pos = text.find("frame=0");
    CHECK(header_pos == 0);
    CHECK(session_pos != std::string::npos);
    CHECK(session_pos > header_pos);
    CHECK(frame0_pos != std::string::npos);
    CHECK(frame0_pos > session_pos);
    CHECK(text.find("# blackwall-frame-log session", session_pos + 1) == std::string::npos);
    CHECK(text.find("BLACKWALL_PIXEL_LANE=64", session_pos) != std::string::npos);

    std::vector<FrameLogSample> samples;
    FrameLogSessionMetadata out{};
    std::string error;
    CHECK(ReadFrameLogFile(path, &samples, &out, &error));
    CHECK(error.empty());
    CHECK(out.present);
    CHECK(out.switches == "BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64");
    std::remove(path.c_str());

    // No metadata: the log has the header and the first record, no session
    // line, and parses back with metadata absent.
    const std::string plain_path = TempPath("test_frame_log_session_absent.txt");
    std::remove(plain_path.c_str());
    {
        FrameLogWriter writer(plain_path);
        CHECK(writer.ok());
        writer.Record(MakeSample(0, 500));
        writer.Finish();
    }
    std::ifstream plain_in(plain_path, std::ios::binary);
    const std::string plain((std::istreambuf_iterator<char>(plain_in)),
                            std::istreambuf_iterator<char>());
    CHECK(plain.rfind("blackwall-frame-log v3\n", 0) == 0);
    CHECK(plain.find("# blackwall-frame-log session") == std::string::npos);
    samples.clear();
    out = FrameLogSessionMetadata{};
    CHECK(ReadFrameLogFile(plain_path, &samples, &out, &error));
    CHECK(!out.present);
    std::remove(plain_path.c_str());
}

// A writer asked for metadata it cannot encode fails closed: header only, no
// ambiguous session line, and the writer reports not-ok. A parser refuses a
// hand-written session line that carries a non-ASCII byte.
void TestSessionMalformedMetadataRefused() {
    using blackwall::FrameLogSessionMetadata;
    using blackwall::FrameLogWriter;
    using blackwall::ParseFrameLogSessionMetadata;

    const std::string path = TempPath("test_frame_log_session_malformed.txt");
    std::remove(path.c_str());
    FrameLogSessionMetadata bad{};
    bad.present = true;
    bad.build_id = "cl 1234";  // space: not encodable
    bad.adapter = "Gen9";
    bad.resolution = "1920x1080";
    bad.target_fps = 60;
    bad.switches = "BLACKWALL_FRAME_LOG=1";
    bad.session_start_utc = "2026-12-17T12:00:00Z";
    {
        FrameLogWriter writer(path, bad);
        CHECK(!writer.ok());
    }
    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    CHECK(text.rfind("blackwall-frame-log v3\n", 0) == 0);
    CHECK(text.find("# blackwall-frame-log session") == std::string::npos);

    FrameLogSessionMetadata parsed{};
    CHECK(!ParseFrameLogSessionMetadata(
        "# blackwall-frame-log session schema=1 build_id=cl-1234 adapter=Gen9 "
        "resolution=1920x1080 target_fps=60 switches=BLACKWALL_FRAME_LOG=1 "
        "session_start_utc=2026-12-17T12:00:00Z ok=1",
        &parsed));
    CHECK(!ParseFrameLogSessionMetadata(
        "# blackwall-frame-log session schema=1 build_id=cl-\x80-1234 adapter=Gen9 "
        "resolution=1920x1080 target_fps=60 switches=BLACKWALL_FRAME_LOG=1 "
        "session_start_utc=2026-12-17T12:00:00Z",
        &parsed));
    std::remove(path.c_str());
}

// End to end: the child process publishes boot metadata first (gate on), then
// closes frame 0 and frame 1 through the real present pacer, which asks
// FrameLogWriter::FromEnvironment for the writer. The parent checks the file:
// version header, then exactly one session line that parses back, then frame 0.
void TestSessionEndToEndThroughPacer() {
    using blackwall::FrameLogSessionMetadata;
    using blackwall::ParseFrameLogSessionMetadata;
    using blackwall::ReadFrameLogFile;

    const std::string path = TempPath("test_frame_log_session_e2e.txt");
    std::remove(path.c_str());
    const int rc = RunTool(g_self_exe, {"--session-e2e-child", path});
    CHECK(rc == 0);

    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    const size_t header_end = text.find('\n');
    CHECK(header_end != std::string::npos);
    CHECK(text.rfind("blackwall-frame-log v3\n", 0) == 0);
    const size_t session_end = text.find('\n', header_end + 1);
    CHECK(session_end != std::string::npos);
    const std::string session_line = text.substr(header_end + 1, session_end - header_end - 1);
    FrameLogSessionMetadata parsed{};
    CHECK(ParseFrameLogSessionMetadata(session_line, &parsed));
    CHECK(parsed.present);
    CHECK(parsed.schema_version == 1);
    CHECK(parsed.build_id == "cl-1234");
    CHECK(parsed.adapter == "Gen_9_Adapter");
    CHECK(parsed.resolution == "unknown");
    CHECK(parsed.target_fps == 60);
    CHECK(parsed.switches ==
          "BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64,BLACKWALL_GPU_BACKEND=vulkan");
    CHECK(parsed.session_start_utc == "2026-12-17T12:00:00Z");
    // Frame 0 follows the session line, and the session line appears once.
    const size_t frame0_pos = text.find("frame=0 ", session_end);
    CHECK(frame0_pos != std::string::npos);
    CHECK(frame0_pos > session_end);
    CHECK(text.find("# blackwall-frame-log session", session_end + 1) == std::string::npos);

    std::vector<FrameLogSample> samples;
    FrameLogSessionMetadata out{};
    std::string error;
    CHECK(ReadFrameLogFile(path, &samples, &out, &error));
    CHECK(error.empty());
    CHECK(out.present);
    CHECK(out.build_id == "cl-1234");
    CHECK(!samples.empty() && samples[0].frame == 0);
    std::remove(path.c_str());
}

// The writer was already opened (no metadata pending) before metadata is set:
// the later set is a no-op and the file carries no session line. The child
// returns 0 only if the store was already consumed by the writer.
void TestSessionWriterOpenedBeforeMetadata() {
    const std::string path = TempPath("test_frame_log_session_opened_first.txt");
    std::remove(path.c_str());
    const int rc = RunTool(g_self_exe, {"--session-consumed-child", path});
    CHECK(rc == 0);
    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    CHECK(text.rfind("blackwall-frame-log v3\n", 0) == 0);
    CHECK(text.find("# blackwall-frame-log session") == std::string::npos);
    CHECK(text.find("frame=0 ") != std::string::npos);
    std::remove(path.c_str());
}

// Cross-process transport: the parent publishes the boot metadata through the
// production publish path (which encodes the session line into the internal
// environment variable), then spawns a child that never sets or publishes any
// metadata in its own module. Only the inherited environment carries the line;
// the child closes frame 0 and frame 1 through the real present pacer, so the
// writer must take the metadata from the variable, consume it and write the
// header, then the session line, then frame 0.
void TestSessionCrossProcessEnvironmentTransport() {
    using blackwall::FrameLogSessionMetadata;
    using blackwall::ParseFrameLogSessionMetadata;
    using blackwall::ReadFrameLogFile;

    const std::string path = TempPath("test_frame_log_session_env_transport.txt");
    std::remove(path.c_str());
    ResetPendingSessionMetadataForTests();

    FrameLogSessionBootInput input;
    input.build_id = "cl-1234";
    input.adapter = "Gen 9 Adapter";
    input.resolution.clear();
    input.frame_cap = "60";
    input.frame_log_switch = "1";
    input.cache_affecting_switches = {"BLACKWALL_PIXEL_LANE=64",
                                      "BLACKWALL_GPU_BACKEND=vulkan"};
    input.session_start_utc = "2026-12-17T12:00:00Z";
    PublishBootSessionMetadata(true, input);

    const char* encoded = std::getenv(blackwall::kFrameLogSessionEnvName);
    CHECK(encoded != nullptr);
    FrameLogSessionMetadata published{};
    CHECK(ParseFrameLogSessionMetadata(encoded != nullptr ? encoded : "", &published));
    CHECK(published.present);
    CHECK(published.build_id == "cl-1234");
    CHECK(published.adapter == "Gen_9_Adapter");
    CHECK(published.resolution == "unknown");
    CHECK(published.target_fps == 60);
    CHECK(published.switches ==
          "BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64,BLACKWALL_GPU_BACKEND=vulkan");
    CHECK(published.session_start_utc == "2026-12-17T12:00:00Z");

    const int rc = RunTool(g_self_exe, {"--session-env-child", path});
    // The child inherited a copy; the parent resets its own channels after the
    // spawn so later tests start clean.
    ResetPendingSessionMetadataForTests();
    CHECK(rc == 0);

    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    const size_t header_end = text.find('\n');
    CHECK(header_end != std::string::npos);
    CHECK(text.rfind("blackwall-frame-log v3\n", 0) == 0);
    const size_t session_end = text.find('\n', header_end + 1);
    CHECK(session_end != std::string::npos);
    const std::string session_line = text.substr(header_end + 1, session_end - header_end - 1);
    FrameLogSessionMetadata parsed{};
    CHECK(ParseFrameLogSessionMetadata(session_line, &parsed));
    CHECK(parsed.present);
    CHECK(parsed.schema_version == 1);
    CHECK(parsed.build_id == "cl-1234");
    CHECK(parsed.adapter == "Gen_9_Adapter");
    CHECK(parsed.resolution == "unknown");
    CHECK(parsed.target_fps == 60);
    CHECK(parsed.switches ==
          "BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64,BLACKWALL_GPU_BACKEND=vulkan");
    CHECK(parsed.session_start_utc == "2026-12-17T12:00:00Z");
    // Frame 0 follows the session line, and the session line appears once.
    const size_t frame0_pos = text.find("frame=0 ", session_end);
    CHECK(frame0_pos != std::string::npos);
    CHECK(frame0_pos > session_end);
    CHECK(text.find("# blackwall-frame-log session", session_end + 1) == std::string::npos);

    std::vector<FrameLogSample> samples;
    FrameLogSessionMetadata out{};
    std::string error;
    CHECK(ReadFrameLogFile(path, &samples, &out, &error));
    CHECK(error.empty());
    CHECK(out.present);
    CHECK(out.build_id == "cl-1234");
    CHECK(!samples.empty() && samples[0].frame == 0);
    std::remove(path.c_str());
}

// A malformed value in the internal session variable fails closed: the writer
// opens no log at all (no header, no partial or made-up session line) and the
// variable is consumed. The child process is fresh so the writer is not cached.
void TestSessionMalformedEnvironmentFailsClosed() {
    const std::string path = TempPath("test_frame_log_session_env_malformed.txt");
    std::remove(path.c_str());
    const int rc = RunTool(g_self_exe, {"--session-malformed-env-child", path});
    CHECK(rc == 0);
    std::ifstream in(path, std::ios::binary);
    CHECK(!in.good());
    std::remove(path.c_str());
}

// The compare tool exits 3 on a mismatched build_id, adapter, resolution or
// switches, 0 when they match and 3 is allowed with --allow-mismatch.
void TestCompareExits3OnMismatch() {
    const std::string baseline_path = TempPath("test_frame_log_compare_base.txt");
    const std::string candidate_path = TempPath("test_frame_log_compare_cand.txt");
    std::remove(baseline_path.c_str());
    std::remove(candidate_path.c_str());

    std::vector<FrameLogSample> single;
    single.push_back(MakeSample(0, 1000));
    const std::string header = FrameLogHeaderLine() + "\n";
    const auto write_session = [&](const std::string& path, const char* build_id,
                                   const char* adapter, const char* resolution,
                                   const char* switches) {
        FrameLogSessionMetadata metadata{};
        metadata.present = true;
        metadata.build_id = build_id;
        metadata.adapter = adapter;
        metadata.resolution = resolution;
        metadata.target_fps = 60;
        metadata.switches = switches;
        metadata.session_start_utc = "2026-12-17T12:00:00Z";
        WriteFile(path, header + blackwall::FrameLogSessionHeaderLine(metadata) + "\n" +
                          blackwall::FormatFrameLogSample(single[0]) + "\n");
    };
    write_session(baseline_path, "cl-1234", "Gen9", "1920x1080", "BLACKWALL_FRAME_LOG=1");
    write_session(candidate_path, "cl-1234", "Gen9", "1920x1080", "BLACKWALL_FRAME_LOG=1");
    const std::string tool = ToolPath();
    const std::vector<std::string> common = {"--baseline", baseline_path, "--candidate",
                                             candidate_path};
    CHECK(RunTool(tool, common) == 0);

    const char* variants[4][4] = {
        {"cl-9999", "Gen9", "1920x1080", "BLACKWALL_FRAME_LOG=1"},
        {"cl-1234", "Other", "1920x1080", "BLACKWALL_FRAME_LOG=1"},
        {"cl-1234", "Gen9", "1280x720", "BLACKWALL_FRAME_LOG=1"},
        {"cl-1234", "Gen9", "1920x1080", "BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64"},
    };
    for (const auto& variant : variants) {
        write_session(candidate_path, variant[0], variant[1], variant[2], variant[3]);
        CHECK(RunTool(tool, common) == 3);
    }
    std::vector<std::string> allow = common;
    allow.push_back("--allow-mismatch");
    CHECK(RunTool(tool, allow) == 0);
    std::remove(baseline_path.c_str());
    std::remove(candidate_path.c_str());
}

void TestSessionMetadata() {
    using blackwall::FrameLogSessionMetadata;
    using blackwall::CompareFrameLogSessionMetadata;
    using blackwall::ParseFrameLogSessionMetadata;

    // A full metadata line parses back exactly.
    FrameLogSessionMetadata parsed{};
    CHECK(ParseFrameLogSessionMetadata(
              "# blackwall-frame-log session schema=1 build_id=cl-1234 adapter=Gen9 "
              "resolution=1920x1080 target_fps=60 switches=BLACKWALL_FRAME_LOG=1 "
              "session_start_utc=2026-12-17T12:00:00Z",
              &parsed));
    CHECK(parsed.present);
    CHECK(parsed.schema_version == 1);
    CHECK(parsed.build_id == "cl-1234");
    CHECK(parsed.adapter == "Gen9");
    CHECK(parsed.resolution == "1920x1080");
    CHECK(parsed.target_fps == 60);
    CHECK(parsed.switches == "BLACKWALL_FRAME_LOG=1");
    CHECK(parsed.session_start_utc == "2026-12-17T12:00:00Z");

    // Formatting and parsing agree.
    FrameLogSessionMetadata metadata{};
    metadata.present = true;
    metadata.build_id = "cl-1234";
    metadata.adapter = "Gen9";
    metadata.resolution = "1920x1080";
    metadata.target_fps = 60;
    metadata.switches = "BLACKWALL_FRAME_LOG=1";
    metadata.session_start_utc = "2026-12-17T12:00:00Z";
    const std::string line = blackwall::FrameLogSessionHeaderLine(metadata);
    CHECK(line == "# blackwall-frame-log session schema=1 build_id=cl-1234 adapter=Gen9 "
                  "resolution=1920x1080 target_fps=60 switches=BLACKWALL_FRAME_LOG=1 "
                  "session_start_utc=2026-12-17T12:00:00Z");
    FrameLogSessionMetadata round_tripped{};
    CHECK(ParseFrameLogSessionMetadata(line, &round_tripped));
    CHECK(round_tripped.present);
    CHECK(round_tripped.build_id == metadata.build_id);
    CHECK(round_tripped.adapter == metadata.adapter);
    CHECK(round_tripped.resolution == metadata.resolution);
    CHECK(round_tripped.target_fps == metadata.target_fps);
    CHECK(round_tripped.switches == metadata.switches);
    CHECK(round_tripped.session_start_utc == metadata.session_start_utc);

    // Empty metadata formats to nothing and parses as absent.
    FrameLogSessionMetadata absent{};
    CHECK(blackwall::FrameLogSessionHeaderLine(absent).empty());
    CHECK(!absent.present);

    // A comment that is not a session line leaves *out unchanged on failure: a
    // valid session line parsed earlier is not reset by an ordinary comment.
    const FrameLogSessionMetadata unchanged = parsed;
    CHECK(!ParseFrameLogSessionMetadata("# just a comment", &parsed));
    CHECK(parsed.present == unchanged.present);
    CHECK(parsed.build_id == unchanged.build_id);
    CHECK(parsed.adapter == unchanged.adapter);
    CHECK(parsed.resolution == unchanged.resolution);
    CHECK(parsed.target_fps == unchanged.target_fps);
    CHECK(parsed.switches == unchanged.switches);
    CHECK(parsed.session_start_utc == unchanged.session_start_utc);

    // Malformed metadata is refused and leaves *out unchanged.
    const std::vector<std::string> bad = {
        "# blackwall-frame-log session schema=abc build_id=x adapter=x resolution=x "
        "target_fps=0 switches=x session_start_utc=x",
        "# blackwall-frame-log session build_id=x adapter=x resolution=x switches=x "
        "session_start_utc=x bogus=1",
        // A value with a space breaks the no-space charset encoding.
        "# blackwall-frame-log session schema=1 build_id=cl 1234 adapter=Gen9 "
        "resolution=1920x1080 target_fps=60 switches=BLACKWALL_FRAME_LOG=1 "
        "session_start_utc=2026-12-17T12:00:00Z",
        // An unknown key is refused: it is not treated as an old log.
        "# blackwall-frame-log session schema=1 build_id=cl-1234 adapter=Gen9 "
        "resolution=1920x1080 target_fps=60 switches=BLACKWALL_FRAME_LOG=1 "
        "session_start_utc=2026-12-17T12:00:00Z title=x",
        // A future schema is refused: it is not treated as an old log.
        "# blackwall-frame-log session schema=2 build_id=cl-1234 adapter=Gen9 "
        "resolution=1920x1080 target_fps=60 switches=BLACKWALL_FRAME_LOG=1 "
        "session_start_utc=2026-12-17T12:00:00Z",
    };
    for (const std::string& record : bad) {
        const FrameLogSessionMetadata before = parsed;
        CHECK(!ParseFrameLogSessionMetadata(record, &parsed));
        CHECK(parsed.present == before.present);
        CHECK(parsed.build_id == before.build_id);
    }

    // Identical sessions produce no mismatches.
    FrameLogSessionMetadata a = metadata;
    FrameLogSessionMetadata b = metadata;
    CHECK(CompareFrameLogSessionMetadata(a, b).empty());

    // Each mismatch class is named, and absent fields on either side are not
    // mismatches (older logs that never recorded them).
    FrameLogSessionMetadata baseline = metadata;
    FrameLogSessionMetadata candidate = metadata;
    candidate.build_id = "cl-9999";
    CHECK(CompareFrameLogSessionMetadata(baseline, candidate).size() == 1);
    CHECK(CompareFrameLogSessionMetadata(baseline, candidate)[0].field == "build_id");

    baseline = metadata;
    candidate = metadata;
    candidate.adapter = "Other";
    CHECK(CompareFrameLogSessionMetadata(baseline, candidate)[0].field == "adapter");

    baseline = metadata;
    candidate = metadata;
    candidate.resolution = "3840x2160";
    CHECK(CompareFrameLogSessionMetadata(baseline, candidate)[0].field == "resolution");

    baseline = metadata;
    candidate = metadata;
    candidate.switches = "BLACKWALL_FRAME_LOG=0";
    CHECK(CompareFrameLogSessionMetadata(baseline, candidate)[0].field == "switches");

    // Absent on one side is not a mismatch.
    baseline = metadata;
    candidate = metadata;
    candidate.build_id.clear();
    CHECK(CompareFrameLogSessionMetadata(baseline, candidate).empty());

    baseline = metadata;
    candidate = metadata;
    baseline.build_id.clear();
    CHECK(CompareFrameLogSessionMetadata(baseline, candidate).empty());

    // A log with no metadata at all matches any other log.
    baseline = FrameLogSessionMetadata{};
    candidate = metadata;
    CHECK(CompareFrameLogSessionMetadata(baseline, candidate).empty());
}

// Issue #934: the late session update hook records the swap-chain extent and
// the selected device description once, the writer emits one `#session_update`
// line beside the session line, the parser prefers its values and the compare
// tool agrees on them. A boot whose swap chain never exists keeps `unknown`,
// and older schema logs without the line still parse and compare as before.
void TestSessionSwapchainUpdate() {
    using blackwall::CompareFrameLogSessionMetadata;
    using blackwall::FrameLogSessionMetadata;
    using blackwall::FrameLogSessionUpdate;
    using blackwall::FrameLogSessionUpdateLine;
    using blackwall::FrameLogWriter;
    using blackwall::ParseFrameLogSessionUpdate;
    using blackwall::ReadFrameLogFile;
    using blackwall::TakePendingFrameLogSessionUpdate;
    using blackwall::UpdateFrameLogSessionSwapchain;

    // The late update line formats and parses back, and malformed, future,
    // incomplete or unknown-key lines are refused without touching the output.
    FrameLogSessionUpdate update{};
    update.present = true;
    update.resolution = "1280x720";
    update.adapter = "Gen9_Device";
    const std::string update_line = FrameLogSessionUpdateLine(update);
    CHECK(update_line == "#session_update schema=1 resolution=1280x720 adapter=Gen9_Device");
    FrameLogSessionUpdate parsed_update{};
    CHECK(ParseFrameLogSessionUpdate(update_line, &parsed_update));
    CHECK(parsed_update.present);
    CHECK(parsed_update.schema_version == 1);
    CHECK(parsed_update.resolution == "1280x720");
    CHECK(parsed_update.adapter == "Gen9_Device");
    const FrameLogSessionUpdate unchanged = parsed_update;
    CHECK(!ParseFrameLogSessionUpdate(
        "#session_update schema=2 resolution=1280x720 adapter=Gen9_Device", &parsed_update));
    CHECK(parsed_update.resolution == unchanged.resolution);
    CHECK(!ParseFrameLogSessionUpdate("#session_update schema=1 resolution=1280x720",
                                     &parsed_update));
    CHECK(!ParseFrameLogSessionUpdate(
        "#session_update schema=1 resolution=1280x720 adapter=Gen9_Device extra=1",
        &parsed_update));
    CHECK(!ParseFrameLogSessionUpdate("#session_update schema=1 resolution=1280 720 adapter=Gen9",
                                     &parsed_update));
    CHECK(!ParseFrameLogSessionUpdate("#session_update schema=1 resolution=1280x720 adapter=a b",
                                     &parsed_update));
    CHECK(parsed_update.resolution == unchanged.resolution);

    FrameLogSessionMetadata metadata{};
    metadata.present = true;
    metadata.build_id = "cl-1234";
    metadata.adapter = "BootAdapter";
    metadata.resolution = "unknown";
    metadata.target_fps = 60;
    metadata.switches = "BLACKWALL_FRAME_LOG=1";
    metadata.session_start_utc = "2026-12-17T12:00:00Z";

    // Synthetic swap-chain update: the hook records the first known extent and
    // selected adapter once (sanitizing the adapter like the boot session
    // values), and the writer emits the late update line carrying them beside
    // the session line.
    const std::string path = TempPath("test_frame_log_session_update.txt");
    std::remove(path.c_str());
    ResetPendingSessionMetadataForTests();
    UpdateFrameLogSessionSwapchain(1280, 720, "Gen 9 Device");
    // A later call is ignored: the update is recorded once when first known.
    UpdateFrameLogSessionSwapchain(3840, 2160, "Other Device");
    {
        FrameLogWriter writer(path, metadata);
        CHECK(writer.ok());
        writer.Record(MakeSample(0, 500));
        writer.Record(MakeSample(1, 600));
        writer.Finish();
    }
    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    const std::string expected_update =
        "#session_update schema=1 resolution=1280x720 adapter=Gen_9_Device\n";
    const size_t update_pos = text.find(expected_update);
    CHECK(update_pos != std::string::npos);
    CHECK(text.find(expected_update, update_pos + 1) == std::string::npos);
    const size_t session_pos = text.find("# blackwall-frame-log session");
    const size_t frame0_pos = text.find("frame=0 ");
    CHECK(session_pos != std::string::npos);
    CHECK(update_pos > session_pos);
    CHECK(frame0_pos != std::string::npos);
    CHECK(frame0_pos > update_pos);
    // The boot session line still carries its own boot values.
    CHECK(text.find("resolution=unknown") != std::string::npos);
    CHECK(text.find("adapter=BootAdapter") != std::string::npos);

    std::vector<FrameLogSample> samples;
    FrameLogSessionMetadata out{};
    std::string error;
    CHECK(ReadFrameLogFile(path, &samples, &out, &error));
    CHECK(error.empty());
    CHECK(out.present);
    CHECK(out.build_id == "cl-1234");
    CHECK(out.late_update.present);
    CHECK(out.late_update.resolution == "1280x720");
    CHECK(out.late_update.adapter == "Gen_9_Device");
    // The parser and the comparison prefer the late values over the boot ones.
    CHECK(out.resolution == "1280x720");
    CHECK(out.adapter == "Gen_9_Device");
    CHECK(samples.size() == 2 && samples[0].frame == 0);
    // The one-time take is spent after the writer emitted the update.
    CHECK(!TakePendingFrameLogSessionUpdate().present);
    std::remove(path.c_str());

    // A malformed or repeated late update line is a read error, not skipped.
    {
        std::vector<FrameLogSample> dup_samples;
        FrameLogSessionMetadata dup_meta{};
        std::string dup_error;
        const std::string duplicated =
            FrameLogHeaderLine() + "\n" + blackwall::FrameLogSessionHeaderLine(metadata) + "\n" +
            update_line + "\n" + update_line + "\n" + FormatFrameLogSample(MakeSample(0, 500)) + "\n";
        CHECK(!ParseFrameLogText(duplicated, &dup_samples, &dup_meta, &dup_error));
        CHECK(dup_error.find("duplicate session update") != std::string::npos);
        const std::string malformed =
            FrameLogHeaderLine() + "\n" + blackwall::FrameLogSessionHeaderLine(metadata) + "\n" +
            "#session_update schema=1 resolution=1280x720\n" +
            FormatFrameLogSample(MakeSample(0, 500)) + "\n";
        CHECK(!ParseFrameLogText(malformed, &dup_samples, &dup_meta, &dup_error));
    }

    // A boot whose swap chain never exists records no update: the session
    // line keeps `unknown` and the log carries no late update line.
    ResetPendingSessionMetadataForTests();
    const std::string no_swap_path = TempPath("test_frame_log_session_no_swapchain.txt");
    std::remove(no_swap_path.c_str());
    {
        FrameLogWriter writer(no_swap_path, metadata);
        CHECK(writer.ok());
        writer.Record(MakeSample(0, 500));
        writer.Finish();
    }
    std::ifstream no_swap_in(no_swap_path, std::ios::binary);
    const std::string no_swap_text((std::istreambuf_iterator<char>(no_swap_in)),
                                   std::istreambuf_iterator<char>());
    CHECK(no_swap_text.find("#session_update") == std::string::npos);
    samples.clear();
    out = FrameLogSessionMetadata{};
    error.clear();
    CHECK(ReadFrameLogFile(no_swap_path, &samples, &out, &error));
    CHECK(error.empty());
    CHECK(out.present);
    CHECK(!out.late_update.present);
    CHECK(out.resolution == "unknown");
    CHECK(out.adapter == "BootAdapter");
    std::remove(no_swap_path.c_str());

    // An update that arrives after the writer opened (between frame records)
    // is still emitted once, before the next frame record.
    ResetPendingSessionMetadataForTests();
    const std::string late_path = TempPath("test_frame_log_session_update_late.txt");
    std::remove(late_path.c_str());
    {
        FrameLogWriter writer(late_path, metadata);
        CHECK(writer.ok());
        writer.Record(MakeSample(0, 500));
        UpdateFrameLogSessionSwapchain(1920, 1080, "Late Adapter");
        writer.Record(MakeSample(1, 600));
        writer.Finish();
    }
    std::ifstream late_in(late_path, std::ios::binary);
    const std::string late_text((std::istreambuf_iterator<char>(late_in)),
                                std::istreambuf_iterator<char>());
    const std::string late_update =
        "#session_update schema=1 resolution=1920x1080 adapter=Late_Adapter\n";
    const size_t late_update_pos = late_text.find(late_update);
    CHECK(late_update_pos != std::string::npos);
    CHECK(late_update_pos > late_text.find("frame=0 "));
    CHECK(late_update_pos < late_text.find("frame=1 "));
    CHECK(late_text.find(late_update, late_update_pos + 1) == std::string::npos);
    samples.clear();
    out = FrameLogSessionMetadata{};
    error.clear();
    CHECK(ReadFrameLogFile(late_path, &samples, &out, &error));
    CHECK(error.empty());
    CHECK(out.late_update.present);
    CHECK(out.resolution == "1920x1080");
    CHECK(out.adapter == "Late_Adapter");
    std::remove(late_path.c_str());

    // Compare tool agreement: two logs with the same boot session line (both
    // resolution=unknown) whose late updates differ are reported as a
    // resolution mismatch (exit 3); matching late updates pass.
    const std::string baseline_path = TempPath("test_frame_log_session_update_base.txt");
    const std::string candidate_path = TempPath("test_frame_log_session_update_cand.txt");
    std::remove(baseline_path.c_str());
    std::remove(candidate_path.c_str());
    const auto write_updated_log = [&metadata](const std::string& log_path, uint32_t width,
                                               uint32_t height, const char* adapter) {
        ResetPendingSessionMetadataForTests();
        UpdateFrameLogSessionSwapchain(width, height, adapter);
        FrameLogWriter writer(log_path, metadata);
        if (!writer.ok()) return false;
        writer.Record(MakeSample(0, 500));
        writer.Finish();
        return true;
    };
    CHECK(write_updated_log(baseline_path, 1280, 720, "Gen 9 Device"));
    CHECK(write_updated_log(candidate_path, 1280, 720, "Gen 9 Device"));
    const std::string tool = ToolPath();
    const std::vector<std::string> common = {"--baseline", baseline_path, "--candidate",
                                             candidate_path};
    CHECK(RunTool(tool, common) == 0);
    // Same boot line, different late resolution: compare prefers the late value.
    CHECK(write_updated_log(candidate_path, 1920, 1080, "Gen 9 Device"));
    CHECK(RunTool(tool, common) == 3);
    // The metadata comparison itself names the late resolution mismatch.
    samples.clear();
    out = FrameLogSessionMetadata{};
    error.clear();
    CHECK(ReadFrameLogFile(baseline_path, &samples, &out, &error));
    FrameLogSessionMetadata candidate_meta{};
    CHECK(ReadFrameLogFile(candidate_path, &samples, &candidate_meta, &error));
    bool named_resolution = false;
    bool named_adapter = false;
    for (const blackwall::FrameLogSessionMismatch& mismatch :
         CompareFrameLogSessionMetadata(out, candidate_meta)) {
        if (mismatch.field == "resolution" && mismatch.baseline_value == "1280x720" &&
            mismatch.candidate_value == "1920x1080") {
            named_resolution = true;
        }
    }
    CHECK(named_resolution);
    // Same boot line, different late adapter: compare prefers the late value.
    CHECK(write_updated_log(candidate_path, 1280, 720, "Other Device"));
    CHECK(RunTool(tool, common) == 3);
    candidate_meta = FrameLogSessionMetadata{};
    error.clear();
    CHECK(ReadFrameLogFile(candidate_path, &samples, &candidate_meta, &error));
    for (const blackwall::FrameLogSessionMismatch& mismatch :
         CompareFrameLogSessionMetadata(out, candidate_meta)) {
        if (mismatch.field == "adapter" && mismatch.baseline_value == "Gen_9_Device" &&
            mismatch.candidate_value == "Other_Device") {
            named_adapter = true;
        }
    }
    CHECK(named_adapter);
    std::remove(baseline_path.c_str());
    std::remove(candidate_path.c_str());

    // Older schema logs still parse: a v1 log with no session metadata and a
    // v3 log with the session line but no late update.
    std::vector<FrameLogSample> old_samples;
    FrameLogSessionMetadata old_meta{};
    std::string old_error;
    const std::string old_v1 =
        "blackwall-frame-log v1\n"
        "frame=0 cpu_us=500 gpu_wait_us=0 present_mode=software pacing_target_us=16667 flags=none\n";
    CHECK(ParseFrameLogText(old_v1, &old_samples, &old_meta, &old_error));
    CHECK(old_samples.size() == 1);
    CHECK(!old_meta.present);
    CHECK(!old_meta.late_update.present);
    CHECK(old_meta.resolution.empty());
    const std::string old_v3 =
        "blackwall-frame-log v3\n"
        "# blackwall-frame-log session schema=1 build_id=cl-1234 adapter=Gen9 "
        "resolution=1920x1080 target_fps=60 switches=BLACKWALL_FRAME_LOG=1 "
        "session_start_utc=2026-12-17T12:00:00Z\n"
        "frame=0 cpu_us=500 gpu_wait_us=0 present_mode=software pacing_target_us=16667 flags=none\n";
    CHECK(ParseFrameLogText(old_v3, &old_samples, &old_meta, &old_error));
    CHECK(old_meta.present);
    CHECK(!old_meta.late_update.present);
    CHECK(old_meta.adapter == "Gen9");
    CHECK(old_meta.resolution == "1920x1080");
    ResetPendingSessionMetadataForTests();
}

// Issue #757: the schema v3 optional gpu_us field, its session summary block,
// the refusals and the GPU duration summarized beside the frame period.
void TestGpuUsRecordAndSummary() {
    // A v3 record with gpu_us round trips; a record without it keeps the v2
    // line shape and reads back with the field absent.
    FrameLogSample sample = MakeSample(3, 9000);
    sample.gpu_us = 4200;
    const std::string line = FormatFrameLogSample(sample);
    CHECK(line == "frame=3 cpu_us=9000 gpu_wait_us=2250 gpu_us=4200 present_mode=software "
                  "pacing_target_us=16667 flags=none");
    FrameLogSample plain = MakeSample(4, 9000);
    const std::string plain_line = FormatFrameLogSample(plain);
    CHECK(plain_line == "frame=4 cpu_us=9000 gpu_wait_us=2250 present_mode=software "
                        "pacing_target_us=16667 flags=none");
    std::vector<FrameLogSample> samples;
    std::string error;
    CHECK(ParseFrameLogText("blackwall-frame-log v3\n" + line + "\n" + plain_line + "\n",
                            &samples, &error));
    CHECK(error.empty() && samples.size() == 2);
    CHECK(samples.size() == 2 && samples[0].gpu_us.has_value() && *samples[0].gpu_us == 4200 &&
          samples[1].frame == 4 && !samples[1].gpu_us.has_value());

    // A v2 log is accepted and treats the field as absent; a v2 or v1 record
    // that carries gpu_us is refused rather than silently dropped.
    CHECK(ParseFrameLogText("blackwall-frame-log v2\n" + plain_line + "\n", &samples, &error));
    CHECK(samples.size() == 1 && !samples[0].gpu_us.has_value());
    CHECK(!ParseFrameLogText("blackwall-frame-log v2\n" + line + "\n", &samples, &error));
    CHECK(!error.empty() && samples.empty());
    CHECK(!ParseFrameLogText("blackwall-frame-log v1\n" + line + "\n", &samples, &error));
    CHECK(!error.empty() && samples.empty());

    // Malformed values, a repeated key and a non-decimal value are refused.
    const std::vector<std::string> bad_records = {
        "frame=0 cpu_us=1 gpu_wait_us=0 gpu_us=x present_mode=software pacing_target_us=1 flags=none",
        "frame=0 cpu_us=1 gpu_wait_us=0 gpu_us=-5 present_mode=software pacing_target_us=1 flags=none",
        "frame=0 cpu_us=1 gpu_wait_us=0 gpu_us=99999999999999999999999 present_mode=software "
        "pacing_target_us=1 flags=none",
        "frame=0 cpu_us=1 gpu_wait_us=0 gpu_us=1 gpu_us=2 present_mode=software "
        "pacing_target_us=1 flags=none",
    };
    for (const std::string& record : bad_records) {
        std::string record_error;
        CHECK(!ParseFrameLogText("blackwall-frame-log v3\n" + record + "\n", &samples,
                                 &record_error));
        CHECK(!record_error.empty() && samples.empty());
    }

    // The GPU summary is its own series beside the frame period: the period
    // rules over cpu_us + gpu_wait_us do not move when gpu_us changes.
    std::vector<FrameLogSample> series;
    for (uint64_t i = 0; i < 100; ++i) {
        FrameLogSample frame = MakeSample(i, 10000);
        frame.gpu_wait_us = 6667;  // 16667 us period
        frame.gpu_us = 2000 + i;   // 2000 .. 2099 us GPU
        series.push_back(frame);
    }
    const FramePeriodStatistics period = SummarizeFramePeriods(series);
    CHECK(period.frames == 100 && period.mean_us == 16667 && period.p95_us == 16667 &&
          period.max_us == 16667 && period.hitches == 0);
    CHECK(period.gpu_frames == 100);
    CHECK(period.gpu_mean_us == 2049);
    CHECK(period.gpu_p95_us == 2094);
    CHECK(period.gpu_max_us == 2099);
    // A series without gpu_us reports zero GPU frames and zero figures.
    std::vector<FrameLogSample> no_gpu = series;
    for (FrameLogSample& frame : no_gpu) frame.gpu_us.reset();
    const FramePeriodStatistics absent = SummarizeFramePeriods(no_gpu);
    CHECK(absent.frames == 100 && absent.gpu_frames == 0 && absent.gpu_mean_us == 0 &&
          absent.gpu_p95_us == 0 && absent.gpu_max_us == 0);

    // The writer's v3 session summary carries the GPU block only when records
    // carried gpu_us, and the reader checks the block against the records.
    const std::string path = TempPath("test_frame_log_gpu_summary.txt");
    std::remove(path.c_str());
    {
        blackwall::FrameLogWriter writer(path);
        CHECK(writer.ok());
        for (const FrameLogSample& frame : series) writer.Record(frame);
        writer.Finish();
    }
    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    CHECK(text.rfind("blackwall-frame-log v3\n", 0) == 0);
    CHECK(text.find(" gpu_frames=100 gpu_mean_us=2049 gpu_p95_us=2094 gpu_max_us=2099") !=
          std::string::npos);
    FrameLogSessionSummary summary;
    CHECK(ParseFrameLogText(text, &samples, &summary, &error));
    CHECK(samples.size() == 100 && summary.present);
    CHECK(summary.period.gpu_frames == 100 && summary.period.gpu_mean_us == 2049 &&
          summary.period.gpu_p95_us == 2094 && summary.period.gpu_max_us == 2099);
    CHECK(FormatFrameLogSessionSummary(summary.period) ==
          "session frames=100 period_mean_us=16667 period_p95_us=16667 period_p99_us=16667 "
          "period_low1_us=16667 period_max_us=16667 hitches=0 hitch_threshold_us=50000 "
          "gpu_frames=100 gpu_mean_us=2049 gpu_p95_us=2094 gpu_max_us=2099");
    std::remove(path.c_str());

    // Refusals: a GPU block in a v2 summary, a partial group, a zero gpu frame
    // count and a gpu_frames count that disagrees with the records.
    const std::string one = FormatFrameLogSample(series[0]);
    const std::string gpu_block = " gpu_frames=1 gpu_mean_us=2000 gpu_p95_us=2000 gpu_max_us=2000";
    const std::string gpu_session =
        "session frames=1 period_mean_us=16667 period_p95_us=16667 period_p99_us=16667 "
        "period_low1_us=16667 period_max_us=16667 hitches=0 hitch_threshold_us=50000" + gpu_block;
    const std::string zero_gpu_session =
        "session frames=1 period_mean_us=16667 period_p95_us=16667 period_p99_us=16667 "
        "period_low1_us=16667 period_max_us=16667 hitches=0 hitch_threshold_us=50000 "
        "gpu_frames=0 gpu_mean_us=0 gpu_p95_us=0 gpu_max_us=0";
    const std::string partial_gpu_session =
        "session frames=1 period_mean_us=16667 period_p95_us=16667 period_p99_us=16667 "
        "period_low1_us=16667 period_max_us=16667 hitches=0 hitch_threshold_us=50000 "
        "gpu_frames=1 gpu_mean_us=2000 gpu_p95_us=2000";
    const std::vector<std::string> bad_logs = {
        "blackwall-frame-log v2\n" + one + "\n" + gpu_session + "\n",
        "blackwall-frame-log v3\n" + one + "\n" + gpu_session + " gpu_max_us=2000\n",
        "blackwall-frame-log v3\n" + one + "\n" + partial_gpu_session + "\n",
        "blackwall-frame-log v3\n" + one + "\n" + zero_gpu_session + "\n",
        "blackwall-frame-log v3\n" + plain_line + "\n" + gpu_session + "\n",
    };
    for (const std::string& bad : bad_logs) {
        std::string bad_error;
        CHECK(!ParseFrameLogText(bad, &samples, &summary, &bad_error));
        CHECK(!bad_error.empty() && samples.empty());
    }
}

// Issue #757: the tick path of the bounded per-frame timestamp pair, tested
// with injected ticks and no device.
void TestFrameGpuTimestampPair() {
    // Tick pairs become integer microseconds (rounded down).
    CHECK(ResolveFrameGpuUs(1000, 2000, 1000000).has_value());
    CHECK(ResolveFrameGpuUs(1000, 2000, 1000000).value() == 1000);
    CHECK(ResolveFrameGpuUs(0, 15, 10000000).value() == 1);  // 1.5 us floors to 1
    // Refusals: zero frequency, a non-advancing pair, and a span at or over
    // the bound; never a negative or clamped duration.
    CHECK(!ResolveFrameGpuUs(1000, 2000, 0).has_value());
    CHECK(!ResolveFrameGpuUs(2000, 2000, 1000000).has_value());
    CHECK(!ResolveFrameGpuUs(2000, 1000, 1000000).has_value());
    CHECK(!ResolveFrameGpuUs(0, kFrameGpuMaxUs, 1000000).has_value());
    CHECK(ResolveFrameGpuUs(0, kFrameGpuMaxUs - 1, 1000000).has_value());

    // The bounded pair: one pair of two query slots, one frame in flight.
    FrameGpuTimestampPair pair;
    CHECK(!pair.open() && pair.used_queries() == 0);
    FrameGpuTicks begin{1000, 1000000};
    CHECK(pair.Begin(begin));
    CHECK(pair.open() && pair.used_queries() == 2);
    CHECK(!pair.Begin(begin));  // a second frame cannot start before the first ends
    const std::optional<uint64_t> us = pair.End(FrameGpuTicks{3500, 1000000});
    CHECK(us.has_value() && *us == 2500);
    CHECK(!pair.open() && pair.used_queries() == 0);
    // An end with no open begin is untimed; the pair stays ready.
    CHECK(!pair.End(FrameGpuTicks{4000, 1000000}).has_value());
    CHECK(!pair.Begin(FrameGpuTicks{0, 0}));  // zero frequency refused
    CHECK(!pair.open() && pair.used_queries() == 0);
    // A frequency that changes between the two ticks is refused and the slots
    // are still returned.
    CHECK(pair.Begin(begin));
    CHECK(!pair.End(FrameGpuTicks{2000, 2000000}).has_value());
    CHECK(!pair.open() && pair.used_queries() == 0);
    // A disjoint pair is refused as untimed and the pair is reusable.
    CHECK(pair.Begin(begin));
    CHECK(!pair.End(FrameGpuTicks{500, 1000000}).has_value());
    CHECK(!pair.open() && pair.used_queries() == 0);
    CHECK(pair.Begin(begin) && pair.End(FrameGpuTicks{2000, 1000000}).value() == 1000);
}

// Issue #922: a device-free queue port over injected query results. One
// queued result answers each frame's TryReadPrevious, and RecordBegin can
// refuse the way an adapter without timestamp support answers.
class FakeFrameGpuQueryPort final : public FrameGpuQueryPort {
public:
    std::vector<FrameGpuQueryResult> results;
    size_t next = 0;
    bool record_supported = true;
    int begin_calls = 0;
    int end_calls = 0;
    bool TryReadPrevious(FrameGpuQueryResult* out) override {
        if (out == nullptr) return false;
        if (next >= results.size()) {
            *out = FrameGpuQueryResult{};
            return false;
        }
        *out = results[next++];
        return out->available;
    }
    bool RecordBegin() override {
        ++begin_calls;
        return record_supported;
    }
    void RecordEnd() override { ++end_calls; }
};

// Issue #922: the device-free tick adapter over injected query results: a
// normal pair, a disjoint answer, a frequency change, a span over the ceiling,
// a pair below the ceiling and an adapter with no timestamp support.
void TestFrameGpuTickAdapter() {
    FrameGpuTickAdapter adapter;
    FakeFrameGpuQueryPort port;
    FrameGpuTicks tick{};
    // No previous pair yet: the begin sample refuses (counted) and records the
    // new frame's begin; the end sample answers nothing.
    CHECK(!adapter.SampleBegin(&port, &tick));
    CHECK(!adapter.SampleEnd(&port, &tick));
    CHECK(adapter.refused_total() == 1 && adapter.resolved_total() == 0 && !adapter.pending());
    CHECK(port.begin_calls == 1 && port.end_calls == 1);

    FrameGpuQueryResult normal;
    normal.available = true;
    normal.begin = FrameGpuTicks{1000, 1000000};
    normal.end = FrameGpuTicks{3500, 1000000};
    port.results.push_back(normal);
    CHECK(adapter.SampleBegin(&port, &tick));
    CHECK(tick.ticks == 1000 && tick.frequency_hz == 1000000);
    CHECK(adapter.pending() && adapter.resolved_total() == 1 && adapter.refused_total() == 1);
    FrameGpuTicks end{};
    CHECK(adapter.SampleEnd(&port, &end));
    CHECK(end.ticks == 3500 && end.frequency_hz == 1000000);
    CHECK(!adapter.pending());
    const std::optional<uint64_t> us = ResolveFrameGpuUs(1000, 3500, 1000000);
    CHECK(us.has_value() && *us == 2500);

    // Disjoint: the end tick does not advance past the begin tick.
    FrameGpuQueryResult disjoint = normal;
    disjoint.begin.ticks = 4000;
    disjoint.end.ticks = 2000;
    port.results.push_back(disjoint);
    CHECK(!adapter.SampleBegin(&port, &tick));
    CHECK(!adapter.SampleEnd(&port, &tick));
    CHECK(adapter.refused_total() == 2 && adapter.resolved_total() == 1);

    // A frequency change between the two edges is refused.
    FrameGpuQueryResult changed = normal;
    changed.end.frequency_hz = 2000000;
    port.results.push_back(changed);
    CHECK(!adapter.SampleBegin(&port, &tick));
    CHECK(!adapter.SampleEnd(&port, &tick));
    CHECK(adapter.refused_total() == 3 && adapter.resolved_total() == 1);

    // A span at or over the 10 s ceiling is refused; one below is accepted.
    FrameGpuQueryResult over = normal;
    over.begin.ticks = 0;
    over.end.ticks = kFrameGpuMaxUs;
    port.results.push_back(over);
    CHECK(!adapter.SampleBegin(&port, &tick));
    CHECK(!adapter.SampleEnd(&port, &tick));
    CHECK(adapter.refused_total() == 4 && adapter.resolved_total() == 1);
    FrameGpuQueryResult under = normal;
    under.begin.ticks = 0;
    under.end.ticks = kFrameGpuMaxUs - 1;
    port.results.push_back(under);
    CHECK(adapter.SampleBegin(&port, &tick));
    CHECK(adapter.SampleEnd(&port, &tick));
    CHECK(adapter.resolved_total() == 2 && adapter.refused_total() == 4);

    // An adapter with no timestamp support records nothing and refuses each
    // frame; a null port is refused, never dereferenced.
    FakeFrameGpuQueryPort unsupported;
    unsupported.record_supported = false;
    FrameGpuTickAdapter bare;
    for (int frame = 0; frame < 3; ++frame) {
        CHECK(!bare.SampleBegin(&unsupported, &tick));
        CHECK(!bare.SampleEnd(&unsupported, &tick));
    }
    CHECK(bare.resolved_total() == 0 && bare.refused_total() == 3);
    CHECK(unsupported.begin_calls == 3 && unsupported.end_calls == 3);
    CHECK(!bare.SampleBegin(nullptr, &tick));
    CHECK(!bare.SampleEnd(nullptr, &tick));
}

// Issue #922: the tick adapter through the present pacer and the frame log. A
// fresh child process arms the switch, drives six frames over injected query
// results (one unavailable, two normal, then disjoint, a frequency change and
// a span over the ceiling) and the parent reads the records the pacer wrote.
void TestFrameGpuTickAdapterThroughPacer() {
    const std::string path = TempPath("test_frame_log_gpu_adapter.txt");
    std::remove(path.c_str());
    const int rc = RunTool(g_self_exe, {"--gpu-tick-adapter-child", path});
    CHECK(rc == 0);
    std::vector<FrameLogSample> samples;
    std::string error;
    CHECK(ReadFrameLogFile(path, &samples, &error));
    CHECK(samples.size() == 6);
    if (samples.size() == 6) {
        CHECK(!samples[0].gpu_us.has_value());
        CHECK(samples[1].gpu_us.has_value() && *samples[1].gpu_us == 2500);
        CHECK(samples[2].gpu_us.has_value() && *samples[2].gpu_us == 2000);
        CHECK(!samples[3].gpu_us.has_value());
        CHECK(!samples[4].gpu_us.has_value());
        CHECK(!samples[5].gpu_us.has_value());
    }
    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    CHECK(text.find("gpu_frames=2 gpu_mean_us=2250 gpu_p95_us=2500 gpu_max_us=2500") !=
          std::string::npos);
    std::remove(path.c_str());
}

// Issue #922: an adapter with no timestamp support writes no gpu_us record and
// no GPU session block, and counts one refusal per frame.
void TestFrameGpuTickAdapterUnsupported() {
    const std::string path = TempPath("test_frame_log_gpu_adapter_unsupported.txt");
    std::remove(path.c_str());
    const int rc = RunTool(g_self_exe, {"--gpu-tick-adapter-unsupported-child", path});
    CHECK(rc == 0);
    std::vector<FrameLogSample> samples;
    std::string error;
    CHECK(ReadFrameLogFile(path, &samples, &error));
    CHECK(samples.size() == 3);
    for (const FrameLogSample& sample : samples) CHECK(!sample.gpu_us.has_value());
    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    CHECK(text.find("gpu_us=") == std::string::npos);
    CHECK(text.find("gpu_frames=") == std::string::npos);
    std::remove(path.c_str());
}

// The pacer appends a record per closed frame when the switch is armed.
void TestPacerEmission() {
    using blackwall::gpu::PacingConfig;
    using blackwall::gpu::PacingMode;
    using blackwall::gpu::PresentPacer;
    const std::string path = TempPath("test_frame_log_emitted.txt");
    std::remove(path.c_str());

    int64_t now_us = 0;
    PresentPacer pacer;
    pacer.SetClock([&now_us] { return now_us; });
    pacer.SetTimerWait([&now_us](int64_t deadline_us) {
        if (deadline_us > now_us) now_us = deadline_us;
    });
    pacer.SetSpinWait([&now_us](int64_t deadline_us) {
        if (deadline_us > now_us) now_us = deadline_us;
    });
    // Issue #757: the injected GPU tick source returns one 1000-tick span per
    // closed frame at 1 MHz, so each frame's gpu_us is 1000 us.
    uint64_t gpu_tick = 0;
    pacer.SetGpuTicks([&gpu_tick](FrameGpuTicks* tick) {
        gpu_tick += 1000;
        tick->ticks = gpu_tick;
        tick->frequency_hz = 1000000;
        return true;
    });

    // The pacer's even schedule holds each target one interval after the last.
    // A frame that starts past the stall threshold rebases the schedule at the
    // current tick instead of catching up.
    PacingConfig even{};
    even.interval_us = 16667;
    even.mode = PacingMode::Even;
    pacer.Configure(even);

    // Frame 0 anchors the schedule at 0; its present ends at 500.
    pacer.BeginFrame();
    now_us += 500;
    pacer.EndFrame(true);
    // Frame 1 begins at 60500, past the target 16667 by more than stall_rebase,
    // so the schedule rebases at 60500: its slot is now, cpu_us is 0 and the
    // wait is the 60000 us since the previous present ended. The caller flags
    // it timed out (a bounded present wait that hit its bound).
    now_us = 60500;
    pacer.BeginFrame();
    pacer.EndFrame(true, true);
    // Frame 2 waits for the next slot (60500 + 16667 = 77167) and is refused.
    // The shim passes timed_out || !presented for a refused present, so the
    // record carries dropped+timeout.
    pacer.BeginFrame();
    pacer.EndFrame(false, true);

    // A reconfiguration keeps the record index ascending and the pacing target
    // follows the effective interval: fixed_interval_us selects 8333 here.
    PacingConfig fixed{};
    fixed.interval_us = 16667;
    fixed.fixed_interval_us = 8333;
    fixed.mode = PacingMode::Even;
    pacer.Configure(fixed);
    pacer.BeginFrame();
    now_us += 200;
    pacer.EndFrame(true);

    // Smooth mode chooses its own effective interval: with one 20000 us sample
    // in the window, the target becomes 92 percent of it, 18400 us.
    PacingConfig smooth{};
    smooth.interval_us = 16667;
    smooth.mode = PacingMode::Smooth;
    pacer.Configure(smooth);
    pacer.BeginFrame();
    pacer.EndFrame(true);
    now_us += 20000;
    pacer.BeginFrame();
    pacer.EndFrame(true);

    std::vector<FrameLogSample> samples;
    std::string error;
    CHECK(ReadFrameLogFile(path, &samples, &error));
    CHECK(samples.size() == 6);
    if (samples.size() == 6) {
        CHECK(samples[0].frame == 0 && samples[0].cpu_us == 500 && samples[0].gpu_wait_us == 0);
        CHECK(!samples[0].timeout && !samples[0].dropped);
        CHECK(samples[0].pacing_target_us == 16667);
        CHECK(samples[1].frame == 1);
        CHECK(samples[1].timeout && !samples[1].dropped);
        CHECK(samples[1].cpu_us == 0);           // rebased slot at 60500
        CHECK(samples[1].gpu_wait_us == 60000);  // 60500 - previous end 500
        CHECK(samples[1].pacing_target_us == 16667);
        CHECK(samples[2].frame == 2);
        CHECK(samples[2].timeout && samples[2].dropped);
        CHECK(samples[2].cpu_us == 0);
        CHECK(samples[2].gpu_wait_us == 16667);  // slot 77167 - previous end 60500
        CHECK(samples[2].pacing_target_us == 16667);
        CHECK(samples[3].frame == 3);
        CHECK(!samples[3].timeout && !samples[3].dropped);
        CHECK(samples[3].cpu_us == 200);
        CHECK(samples[3].gpu_wait_us == 0);
        CHECK(samples[3].pacing_target_us == 8333);   // effective fixed interval
        CHECK(samples[4].frame == 4);
        CHECK(samples[4].cpu_us == 0 && samples[4].gpu_wait_us == 0);
        CHECK(samples[4].pacing_target_us == 16667);
        CHECK(samples[5].frame == 5);
        CHECK(samples[5].cpu_us == 0);
        CHECK(samples[5].gpu_wait_us == 20000);
        CHECK(samples[5].pacing_target_us == 18400);  // smooth limiter interval
        for (const FrameLogSample& sample : samples) {
            CHECK(sample.present_mode == FramePresentMode::SoftwareTimer);
            // Issue #757: the record carries the resolved GPU time, separate
            // from the period (cpu_us + gpu_wait_us) it never changes.
            CHECK(sample.gpu_us.has_value() && *sample.gpu_us == 1000);
        }
    }
    CHECK(FrameLogSwitchOn("1"));
    CHECK(!FrameLogSwitchOn("0") && !FrameLogSwitchOn("") && !FrameLogSwitchOn(nullptr) &&
          !FrameLogSwitchOn("true"));
    // The writer stays open for the life of the process, so the emitted file is
    // left in the build tree rather than deleted under an open handle.
}

// Issue #757: with BLACKWALL_FRAME_LOG=1 but BLACKWALL_FRAME_LOG_GPU_US off, a
// tick source installed on the pacer writes no gpu_us. The switch is cached
// per process, so the check runs in a child process.
void TestGpuUsSwitchOff() {
    const std::string path = TempPath("test_frame_log_gpu_switch_off.txt");
    std::remove(path.c_str());
    CHECK(SetEnv("BLACKWALL_FRAME_LOG", "1"));
    CHECK(SetEnv("BLACKWALL_FRAME_LOG_PATH", path.c_str()));
    CHECK(SetEnv("BLACKWALL_FRAME_LOG_GPU_US", "0"));
    const int rc = RunTool(g_self_exe, {"--gpu-switch-off-child", path});
    CHECK(rc == 0);
    std::vector<FrameLogSample> samples;
    std::string error;
    CHECK(ReadFrameLogFile(path, &samples, &error));
    CHECK(samples.size() == 1 && !samples[0].gpu_us.has_value());
    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    CHECK(text.find("gpu_us=") == std::string::npos);
    CHECK(text.find("gpu_frames=") == std::string::npos);
    std::remove(path.c_str());
    CHECK(SetEnv("BLACKWALL_FRAME_LOG_GPU_US", "1"));
}

// With the switch off, the pacer closes frames without opening the log. The
// writer caches its answer per process, so this runs in a child process whose
// environment has the switch off.
void TestSwitchOff() {
    const std::string path = TempPath("test_frame_log_unarmed.txt");
    std::remove(path.c_str());
    CHECK(SetEnv("BLACKWALL_FRAME_LOG", "0"));
    CHECK(SetEnv("BLACKWALL_FRAME_LOG_PATH", path.c_str()));
    const int rc = RunTool(g_self_exe, {"--unarmed-child", path});
    CHECK(SetEnv("BLACKWALL_FRAME_LOG", "1"));
    CHECK(rc == 0);
    CHECK(!std::filesystem::exists(path));
}

// A writer that cannot open its file reports not ok instead of writing silently.
void TestWriterOpenFailure() {
    blackwall::FrameLogWriter empty("");
    CHECK(!empty.ok());
    blackwall::FrameLogWriter missing(TempPath("no_such_dir_529/test_frame_log.txt"));
    CHECK(!missing.ok());
}

// A two-frame log written with metadata reads back two samples with intact
// metadata, and the session header line ends with a newline.
void TestWriterRoundTrip() {
    using blackwall::FrameLogSessionMetadata;
    const std::string path = TempPath("test_frame_log_writer_roundtrip.txt");
    std::remove(path.c_str());

    FrameLogSessionMetadata metadata{};
    metadata.present = true;
    metadata.build_id = "cl-1234";
    metadata.adapter = "Gen9";
    metadata.resolution = "1920x1080";
    metadata.target_fps = 60;
    metadata.switches = "BLACKWALL_FRAME_LOG=1";
    metadata.session_start_utc = "2026-12-17T12:00:00Z";

    blackwall::FrameLogWriter writer(path, metadata);
    CHECK(writer.ok());
    writer.Record(MakeSample(0, 500));
    writer.Record(MakeSample(1, 12345));
    writer.Flush();

    std::vector<FrameLogSample> samples;
    FrameLogSessionMetadata out{};
    std::string error;
    CHECK(ReadFrameLogFile(path, &samples, &out, &error));
    CHECK(error.empty());
    CHECK(samples.size() == 2);
    CHECK(samples[0].frame == 0 && samples[0].cpu_us == 500);
    CHECK(samples[1].frame == 1 && samples[1].cpu_us == 12345);
    CHECK(out.present);
    CHECK(out.build_id == "cl-1234");
    CHECK(out.adapter == "Gen9");
    CHECK(out.resolution == "1920x1080");
    CHECK(out.target_fps == 60);
    CHECK(out.switches == "BLACKWALL_FRAME_LOG=1");
    CHECK(out.session_start_utc == "2026-12-17T12:00:00Z");

    // A metadata value with a space is never written: the writer refuses to
    // emit an ambiguous session line.
    FrameLogSessionMetadata bad = metadata;
    bad.build_id = "cl 1234";
    blackwall::FrameLogWriter broken(TempPath("test_frame_log_writer_space.txt"), bad);
    CHECK(!broken.ok());
}

// End to end: the built tool over two synthetic files, its exit codes and JSON.
void TestToolCli() {
    const std::string baseline_path = TempPath("test_frame_log_baseline.txt");
    const std::string candidate_path = TempPath("test_frame_log_candidate.txt");
    const std::string json_path = TempPath("test_frame_log_report.json");
    std::vector<FrameLogSample> baseline;
    std::vector<FrameLogSample> candidate;
    for (uint64_t i = 0; i < 30; ++i) {
        baseline.push_back(MakeSample(i, 8000));
        candidate.push_back(MakeSample(i, (i >= 10 && i <= 14) ? 13000 : 8000));
    }
    WriteFile(baseline_path, LogText(baseline));
    WriteFile(candidate_path, LogText(candidate));

    const std::string tool = ToolPath();
    const std::vector<std::string> common = {"--baseline", baseline_path, "--candidate",
                                             candidate_path, "--quiet"};
    const auto with = [&common](std::vector<std::string> extra) {
        std::vector<std::string> args = common;
        args.insert(args.end(), extra.begin(), extra.end());
        return args;
    };

    // Session metadata comparison uses separate temp files so the threshold
    // JSON tests below keep the 30-frame baseline and candidate.
    const std::string session_baseline_path = TempPath("test_frame_log_session_baseline.txt");
    const std::string session_candidate_path = TempPath("test_frame_log_session_candidate.txt");
    std::vector<blackwall::FrameLogSample> single;
    single.push_back(MakeSample(0, 1000));
    const std::string header = FrameLogHeaderLine() + "\n";
    blackwall::FrameLogSessionMetadata same{};
    same.present = true;
    same.build_id = "cl-1234";
    same.adapter = "Gen9";
    same.resolution = "1920x1080";
    same.target_fps = 60;
    same.switches = "BLACKWALL_FRAME_LOG=1";
    same.session_start_utc = "2026-12-17T12:00:00Z";
    const std::string session_line = blackwall::FrameLogSessionHeaderLine(same) + "\n";
    WriteFile(session_baseline_path,
              header + session_line + blackwall::FormatFrameLogSample(single[0]) + "\n");
    WriteFile(session_candidate_path,
              header + session_line + blackwall::FormatFrameLogSample(single[0]) + "\n");
    const auto session_common = std::vector<std::string>{"--baseline", session_baseline_path,
                                                         "--candidate", session_candidate_path};
    const auto session_with = [&session_common](std::vector<std::string> extra) {
        std::vector<std::string> args = session_common;
        args.insert(args.end(), extra.begin(), extra.end());
        return args;
    };

    // Identical sessions pass.
    CHECK(RunTool(tool, session_with({})) == 0);

    blackwall::FrameLogSessionMetadata different = same;
    different.build_id = "cl-9999";
    const std::string different_session = blackwall::FrameLogSessionHeaderLine(different) + "\n";
    WriteFile(session_candidate_path,
              header + different_session + blackwall::FormatFrameLogSample(single[0]) + "\n");
    CHECK(RunTool(tool, session_with({})) == 3);
    CHECK(RunTool(tool, session_with({"--allow-mismatch"})) == 0);

    // Older logs without metadata match anything and never exit 3.
    WriteFile(session_baseline_path,
              header + blackwall::FormatFrameLogSample(single[0]) + "\n");
    WriteFile(session_candidate_path,
              header + different_session + blackwall::FormatFrameLogSample(single[0]) + "\n");
    CHECK(RunTool(tool, session_with({})) == 0);
    WriteFile(session_baseline_path,
              header + session_line + blackwall::FormatFrameLogSample(single[0]) + "\n");
    WriteFile(session_candidate_path,
              header + blackwall::FormatFrameLogSample(single[0]) + "\n");
    CHECK(RunTool(tool, session_with({})) == 0);

    std::remove(session_baseline_path.c_str());
    std::remove(session_candidate_path.c_str());

    // No thresholds requested: exit 0, and the JSON report still names the window.
    CHECK(RunTool(tool, with({"--json", json_path})) == 0);
    std::ifstream quiet_in(json_path);
    const std::string quiet_json((std::istreambuf_iterator<char>(quiet_in)),
                                 std::istreambuf_iterator<char>());
    CHECK(quiet_json.find("\"thresholds_exceeded\": false") != std::string::npos);
    CHECK(quiet_json.find("\"first_frame\": 10, \"last_frame\": 14") != std::string::npos);
    CHECK(quiet_json.find("\"version\": 2") != std::string::npos);
    CHECK(quiet_json.find("\"baseline_period\": {\"frames\": 30, \"mean_us\": 10000, \"p95_us\": "
                          "10000, \"p99_us\": 10000, \"low1_us\": 10000, \"max_us\": 10000, "
                          "\"hitches\": 0, \"hitch_threshold_us\": 50000}") !=
          std::string::npos);
    CHECK(quiet_json.find("\"candidate_period\": {\"frames\": 30, \"mean_us\": 11041, \"p95_us\": "
                          "16250, \"p99_us\": 16250, \"low1_us\": 16250, \"max_us\": 16250, "
                          "\"hitches\": 0, \"hitch_threshold_us\": 50000}") !=
          std::string::npos);

    // Frame-period thresholds: the candidate's period p95 and 1% low are
    // 16250 us against 10000 us (a 6250 us delta).
    CHECK(RunTool(tool, with({"--max-period-p95-delta-us", "1000"})) == 1);
    CHECK(RunTool(tool, with({"--max-period-p95-delta-us", "6250"})) == 0);
    CHECK(RunTool(tool, with({"--max-period-low1-delta-us", "1000"})) == 1);
    CHECK(RunTool(tool, with({"--max-period-low1-delta-us", "6250"})) == 0);
    // At the default 50 ms threshold neither log has a hitch; at 12000 us the
    // candidate's five 16250 us frames are hitches and the baseline's 10000 us
    // frames are not, a hitch delta of five.
    CHECK(RunTool(tool, with({"--max-hitch-delta", "0"})) == 0);
    CHECK(RunTool(tool, with({"--hitch-threshold-us", "12000", "--max-hitch-delta", "5"})) == 0);
    CHECK(RunTool(tool, with({"--hitch-threshold-us", "12000", "--max-hitch-delta", "4"})) == 1);
    // A malformed period threshold is a usage error.
    CHECK(RunTool(tool, with({"--hitch-threshold-us", "-1"})) == 2);
    CHECK(RunTool(tool, with({"--max-hitch-delta", "-1"})) == 2);
    CHECK(RunTool(tool, with({"--max-period-p95-delta-us"})) == 2);
    // The period delta budgets take any signed number: a negative budget is
    // accepted as written and fails on any candidate delta above it.
    CHECK(RunTool(tool, with({"--max-period-p95-delta-us", "-1"})) == 1);
    CHECK(RunTool(tool, with({"--max-period-low1-delta-us", "-1"})) == 1);

    // A p95 threshold the run exceeds: exit 1 and the JSON says so.
    CHECK(RunTool(tool, with({"--max-p95-delta-us", "1000", "--json", json_path})) == 1);
    std::ifstream json_in(json_path);
    const std::string json((std::istreambuf_iterator<char>(json_in)),
                           std::istreambuf_iterator<char>());
    CHECK(json.find("\"thresholds_exceeded\": true") != std::string::npos);
    CHECK(json.find("\"p95 delta 5000 us exceeds 1000 us\"") != std::string::npos);

    // The same threshold met: exit 0.
    CHECK(RunTool(tool, with({"--max-p95-delta-us", "5000"})) == 0);
    CHECK(RunTool(tool, with({"--max-windows", "0"})) == 1);
    // A missing file is a usage/read error, not a quiet pass.
    CHECK(RunTool(tool, {"--baseline", baseline_path, "--candidate",
                         TempPath("test_frame_log_absent.txt"), "--quiet"}) == 2);

    // Help is a normal exit, not a usage error.
    CHECK(RunTool(tool, {"--help"}) == 0);
    CHECK(RunTool(tool, {"-h"}) == 0);

    // `--json -` is a JSON-only stdout stream: no text report and no quiet
    // verdict line is mixed into it, even when a threshold fires.
    std::string captured;
    CHECK(RunToolCapture(tool,
                         with({"--max-p95-delta-us", "1000", "--json", "-"}), &captured) == 1);
    CHECK(captured.rfind("{", 0) == 0);
    CHECK(captured.find("frame log comparison") == std::string::npos);
    CHECK(captured.find("threshold exceeded") == std::string::npos);
    CHECK(captured.find("\"thresholds_exceeded\": true") != std::string::npos);
    std::string captured_full;
    CHECK(RunToolCapture(tool,
                         {"--baseline", baseline_path, "--candidate", candidate_path,
                          "--max-p95-delta-us", "1000", "--json", "-"},
                         &captured_full) == 1);
    CHECK(captured_full.rfind("{", 0) == 0);
    CHECK(captured_full.find("frame log comparison") == std::string::npos);
    CHECK(captured_full.find("\"thresholds_exceeded\": true") != std::string::npos);

    // The tool reads both schema versions: a v1 baseline and a v2 candidate
    // that ends with its session summary line.
    const std::string v1_path = TempPath("test_frame_log_baseline_v1.txt");
    const std::string v2_path = TempPath("test_frame_log_candidate_v2.txt");
    std::string v1_text = "blackwall-frame-log v1\n";
    for (const FrameLogSample& sample : baseline) {
        v1_text += FormatFrameLogSample(sample) + "\n";
    }
    WriteFile(v1_path, v1_text);
    WriteFile(v2_path, LogText(candidate) +
                           FormatFrameLogSessionSummary(SummarizeFramePeriods(candidate)) + "\n");
    CHECK(RunTool(tool, {"--baseline", v1_path, "--candidate", v2_path, "--quiet",
                         "--max-period-p95-delta-us", "6250", "--max-hitch-delta", "0"}) == 0);
    std::remove(v1_path.c_str());
    std::remove(v2_path.c_str());

    std::remove(baseline_path.c_str());
    std::remove(candidate_path.c_str());
    std::remove(json_path.c_str());
}

// Issue #645: the pure bottleneck verdict, its nine ordered rules, its
// insufficient-evidence guard and its optional frame-log record.
void TestBottleneckVerdict() {
    std::vector<FrameLogSample> period_bound;
    for (uint64_t i = 0; i < 120; ++i) {
        FrameLogSample sample = MakeSample(i, 8000);
        sample.gpu_wait_us = 26667;  // period 34667 us, over the 20 ms line
        period_bound.push_back(sample);
    }
    const BottleneckVerdict base =
        EvaluateBottleneckVerdict(SummarizeBottleneckRun(period_bound));
    CHECK(base.present && !base.insufficient_evidence && base.has_rule);
    CHECK(base.rule == BottleneckRule::PeriodBound);
    CHECK(base.thread_name == "runner-pacing");
    CHECK(base.thread_role == BottleneckThreadRole::RunnerThread);
    CHECK(base.rules.size() == 1);
    CHECK(base.rules.size() == 1 && base.rules[0].rule == BottleneckRule::PeriodBound);
    CHECK(base.rules.size() == 1 &&
          base.rules[0].evidence.find("p95_period_us=34667") != std::string::npos);
    CHECK(base.frames == 120 && base.min_frames == 60);
    CHECK(base.p95_period_us == 34667 && base.max_period_us == 34667);
    CHECK(base.slow_frames == 120);
    CHECK(base.has_attributed_frame && base.attributed_frame == 0);
    CHECK(base.attributed_period_us == 34667);
    CHECK(base.attributed_role == BottleneckThreadRole::RunnerThread);
    CHECK(base.compile_count == 0 && !base.compile_burst);

    // A compile spike in the same slow window fires compile-burst ahead of
    // period-bound per the documented order, and both carry their evidence.
    BottleneckRunSummary compiled = SummarizeBottleneckRun(period_bound);
    compiled.frame_compiles.assign(compiled.frame_period_us.size(), 0);
    compiled.frame_compiles[5] = 1;
    compiled.frame_compiles[6] = 1;
    const BottleneckVerdict burst = EvaluateBottleneckVerdict(compiled);
    CHECK(burst.has_rule && burst.rule == BottleneckRule::CompileBurst);
    CHECK(burst.compile_count == 2 && burst.compile_burst);
    CHECK(burst.thread_name == "runner-compile");
    CHECK(burst.thread_role == BottleneckThreadRole::RunnerThread);
    CHECK(burst.rules.size() == 2);
    CHECK(burst.rules.size() == 2 && burst.rules[0].rule == BottleneckRule::CompileBurst &&
          burst.rules[1].rule == BottleneckRule::PeriodBound);
    CHECK(burst.rules.size() == 2 &&
          burst.rules[0].evidence.find("compiles_in_slow_frames=2") != std::string::npos);
    // One compile below the burst threshold does not fire.
    compiled.frame_compiles[6] = 0;
    const BottleneckVerdict one_compile = EvaluateBottleneckVerdict(compiled);
    CHECK(!one_compile.compile_burst);
    CHECK(one_compile.rule == BottleneckRule::PeriodBound);

    // Below the minimum window the verdict is insufficient evidence and never
    // guesses; the boundary itself evaluates.
    std::vector<FrameLogSample> short_series(period_bound.begin(), period_bound.begin() + 59);
    const BottleneckVerdict insufficient =
        EvaluateBottleneckVerdict(SummarizeBottleneckRun(short_series));
    CHECK(insufficient.present && insufficient.insufficient_evidence);
    CHECK(!insufficient.has_rule && insufficient.rules.empty());
    CHECK(insufficient.thread_name == "none" &&
          insufficient.thread_role == BottleneckThreadRole::Unknown);
    CHECK(!insufficient.has_attributed_frame);
    const BottleneckVerdict empty = EvaluateBottleneckVerdict(BottleneckRunSummary{});
    CHECK(empty.present && empty.insufficient_evidence && empty.frames == 0);
    CHECK(empty.rules.empty() && !empty.has_attributed_frame);
    std::vector<FrameLogSample> minimum(period_bound.begin(), period_bound.begin() + 60);
    const BottleneckVerdict at_minimum =
        EvaluateBottleneckVerdict(SummarizeBottleneckRun(minimum));
    CHECK(!at_minimum.insufficient_evidence && at_minimum.has_rule);

    // Steady 60 Hz paced frames are within budget: no rule fires.
    std::vector<FrameLogSample> steady;
    for (uint64_t i = 0; i < 100; ++i) {
        FrameLogSample sample = MakeSample(i, 8000);
        sample.gpu_wait_us = 8667;
        steady.push_back(sample);
    }
    const BottleneckVerdict quiet = EvaluateBottleneckVerdict(SummarizeBottleneckRun(steady));
    CHECK(!quiet.insufficient_evidence && !quiet.has_rule && quiet.rules.empty());
    CHECK(quiet.thread_name == "none" && quiet.thread_role == BottleneckThreadRole::Unknown);
    CHECK(quiet.has_attributed_frame && quiet.attributed_period_us == 16667);

    // Each remaining rule fires on its own input.
    BottleneckRunSummary timeout_run = SummarizeBottleneckRun(steady);
    timeout_run.timeout_frames = 1;
    const BottleneckVerdict timeout = EvaluateBottleneckVerdict(timeout_run);
    CHECK(timeout.rule == BottleneckRule::PresentTimeout);
    CHECK(timeout.thread_name == "runner-present");
    CHECK(timeout.rules.size() == 1 &&
          timeout.rules[0].evidence.find("timeout_frames=1") != std::string::npos);
    BottleneckRunSummary dropped_run = SummarizeBottleneckRun(steady);
    dropped_run.dropped_frames = 1;
    const BottleneckVerdict dropped = EvaluateBottleneckVerdict(dropped_run);
    CHECK(dropped.rule == BottleneckRule::PresentDropped);
    CHECK(dropped.thread_role == BottleneckThreadRole::RunnerThread);
    const uint64_t total = 16667 * 100;
    BottleneckRunSummary runner_wait = SummarizeBottleneckRun(steady);
    runner_wait.has_wait_evidence = true;
    runner_wait.runner_wait_us = total;
    const BottleneckVerdict wait = EvaluateBottleneckVerdict(runner_wait);
    CHECK(wait.rule == BottleneckRule::RunnerWait);
    CHECK(wait.thread_name == "runner-wait");
    BottleneckRunSummary title_wait = SummarizeBottleneckRun(steady);
    title_wait.has_wait_evidence = true;
    title_wait.title_wait_us = total;
    const BottleneckVerdict wait_title = EvaluateBottleneckVerdict(title_wait);
    CHECK(wait_title.rule == BottleneckRule::TitleWait);
    CHECK(wait_title.thread_name == "title-main");
    CHECK(wait_title.thread_role == BottleneckThreadRole::TitleThread);

    std::vector<FrameLogSample> cpu_bound;
    for (uint64_t i = 0; i < 100; ++i) {
        FrameLogSample sample = MakeSample(i, 20000);
        sample.gpu_wait_us = 1000;
        cpu_bound.push_back(sample);
    }
    const BottleneckVerdict cpu = EvaluateBottleneckVerdict(SummarizeBottleneckRun(cpu_bound));
    CHECK(cpu.rule == BottleneckRule::TitleCpuBound);
    CHECK(cpu.thread_name == "title-main");
    CHECK(cpu.thread_role == BottleneckThreadRole::TitleThread);
    CHECK(cpu.rules.size() == 1 &&
          cpu.rules[0].evidence.find("p95_cpu_us=20000") != std::string::npos);

    // Regression (issue #645 review): a 120-frame log with p95 period 25000 us
    // (40 fps) and the title CPU share as the larger half at or under 16667 us
    // must still fire a rule, and a writer-produced log of that series must
    // record period-bound instead of rule=none.
    std::vector<FrameLogSample> title_half_slow;
    for (uint64_t i = 0; i < 120; ++i) {
        FrameLogSample sample = MakeSample(i, 14000);
        sample.gpu_wait_us = 11000;  // period 25000 us, title CPU the larger half
        title_half_slow.push_back(sample);
    }
    const BottleneckVerdict title_half =
        EvaluateBottleneckVerdict(SummarizeBottleneckRun(title_half_slow));
    CHECK(title_half.present && !title_half.insufficient_evidence && title_half.has_rule);
    CHECK(title_half.frames == 120 && title_half.p95_period_us == 25000);
    CHECK(title_half.max_period_us == 25000 && title_half.slow_frames == 120);
    CHECK(title_half.rule == BottleneckRule::PeriodBound);
    CHECK(title_half.thread_name == "runner-pacing");
    CHECK(title_half.thread_role == BottleneckThreadRole::RunnerThread);
    CHECK(title_half.rules.size() == 1 && title_half.rules[0].rule == BottleneckRule::PeriodBound);
    CHECK(title_half.rules.size() == 1 &&
          title_half.rules[0].evidence.find("p95_period_us=25000") != std::string::npos);
    CHECK(title_half.attributed_period_us == 25000 && title_half.attributed_frame == 0);
    CHECK(title_half.attributed_role == BottleneckThreadRole::TitleThread);
    const std::string title_half_line = FormatFrameLogBottleneckVerdict(title_half);
    CHECK(title_half_line.rfind("verdict insufficient=0 rule=period-bound thread=runner-pacing ", 0) ==
          0);
    const std::string title_half_writer_path = TempPath("test_frame_log_title_half_slow.txt");
    std::remove(title_half_writer_path.c_str());
    {
        blackwall::FrameLogWriter writer(title_half_writer_path);
        CHECK(writer.ok());
        for (const FrameLogSample& sample : title_half_slow) writer.Record(sample);
        writer.Finish();
        CHECK(writer.ok());
    }
    std::ifstream title_half_in(title_half_writer_path, std::ios::binary);
    const std::string title_half_written((std::istreambuf_iterator<char>(title_half_in)),
                                         std::istreambuf_iterator<char>());
    std::vector<FrameLogSample> title_half_samples;
    BottleneckVerdict title_half_log_verdict;
    std::string title_half_error;
    CHECK(ParseFrameLogText(title_half_written, &title_half_samples, &title_half_log_verdict,
                            &title_half_error));
    CHECK(title_half_samples.size() == 120 && title_half_log_verdict.present);
    CHECK(title_half_log_verdict.rule == BottleneckRule::PeriodBound);
    CHECK(title_half_log_verdict.p95_period_us == 25000 && title_half_log_verdict.has_rule);
    std::remove(title_half_writer_path.c_str());

    BottleneckRunSummary draws = SummarizeBottleneckRun(steady);
    draws.has_draw_count = true;
    draws.draw_calls = 100 * 499;
    CHECK(!EvaluateBottleneckVerdict(draws).has_rule);
    draws.draw_calls = 100 * 500;
    const BottleneckVerdict draw = EvaluateBottleneckVerdict(draws);
    CHECK(draw.rule == BottleneckRule::DrawBound);
    CHECK(draw.thread_name == "title-render");
    CHECK(draw.thread_role == BottleneckThreadRole::TitleThread);

    std::vector<FrameLogSample> slow_frame = steady;
    slow_frame[50].cpu_us = 50000;
    slow_frame[50].gpu_wait_us = 40000;  // one 90000 us isolated spike
    const BottleneckVerdict slow = EvaluateBottleneckVerdict(SummarizeBottleneckRun(slow_frame));
    CHECK(slow.rule == BottleneckRule::SlowFrame);
    CHECK(slow.p95_period_us <= 20000 && slow.max_period_us == 90000);
    CHECK(slow.has_attributed_frame && slow.attributed_frame == 50);
    CHECK(slow.attributed_period_us == 90000);
    CHECK(slow.attributed_role == BottleneckThreadRole::TitleThread);
    CHECK(slow.thread_name == "title-main");
    CHECK(slow.rules.size() == 1 &&
          slow.rules[0].evidence.find("frame=50") != std::string::npos);

    // Rule order: the first eight rules fire together in documented order.
    BottleneckRunSummary all{};
    all.frame_period_us.assign(120, 34667);
    all.frame_cpu_us.assign(120, 17000);
    all.frame_compiles.assign(120, 0);
    all.frame_compiles[0] = 2;
    all.timeout_frames = 2;
    all.dropped_frames = 2;
    all.has_wait_evidence = true;
    all.runner_wait_us = 1200000;
    all.title_wait_us = 1200000;
    all.has_draw_count = true;
    all.draw_calls = 120 * 500;
    const BottleneckVerdict ordered = EvaluateBottleneckVerdict(all);
    CHECK(ordered.rules.size() == 8);
    if (ordered.rules.size() == 8) {
        CHECK(ordered.rules[0].rule == BottleneckRule::CompileBurst);
        CHECK(ordered.rules[1].rule == BottleneckRule::PresentTimeout);
        CHECK(ordered.rules[2].rule == BottleneckRule::PresentDropped);
        CHECK(ordered.rules[3].rule == BottleneckRule::RunnerWait);
        CHECK(ordered.rules[4].rule == BottleneckRule::TitleWait);
        CHECK(ordered.rules[5].rule == BottleneckRule::PeriodBound);
        CHECK(ordered.rules[6].rule == BottleneckRule::TitleCpuBound);
        CHECK(ordered.rules[7].rule == BottleneckRule::DrawBound);
    }
    CHECK(ordered.rule == BottleneckRule::CompileBurst);
    CHECK(ordered.thread_name == "runner-compile");

    // Format and parse round trip, including the fired-rule evidence.
    const std::string base_line = FormatFrameLogBottleneckVerdict(base);
    CHECK(base_line.rfind("verdict insufficient=0 rule=period-bound thread=runner-pacing ", 0) == 0);
    CHECK(base_line.find("rules=period-bound[") != std::string::npos);
    BottleneckVerdict parsed{};
    std::string error;
    CHECK(ParseFrameLogVerdict(base_line, &parsed, &error));
    CHECK(error.empty() && parsed.present && parsed.has_rule);
    CHECK(parsed.rule == BottleneckRule::PeriodBound);
    CHECK(parsed.thread_name == "runner-pacing");
    CHECK(parsed.rules.size() == 1 && parsed.rules[0].evidence == base.rules[0].evidence);
    CHECK(parsed.frames == 120 && parsed.p95_period_us == 34667);
    CHECK(parsed.has_attributed_frame && parsed.attributed_frame == 0);
    const std::string burst_line = FormatFrameLogBottleneckVerdict(burst);
    CHECK(ParseFrameLogVerdict(burst_line, &parsed, &error));
    CHECK(parsed.rule == BottleneckRule::CompileBurst && parsed.rules.size() == 2);
    CHECK(parsed.compile_count == 2 && parsed.compile_burst);
    const std::string insufficient_line = FormatFrameLogBottleneckVerdict(insufficient);
    CHECK(ParseFrameLogVerdict(insufficient_line, &parsed, &error));
    CHECK(parsed.insufficient_evidence && !parsed.has_rule && parsed.rules.empty());
    CHECK(parsed.thread_role == BottleneckThreadRole::Unknown);

    // A log with a verdict record parses it; an old log without the line parses
    // as before with `present == false` and the same frames and summary.
    const std::string old_log =
        LogText(period_bound) + FormatFrameLogSessionSummary(SummarizeFramePeriods(period_bound)) +
        "\n";
    std::vector<FrameLogSample> samples;
    FrameLogSessionSummary summary;
    blackwall::FrameLogSessionMetadata metadata;
    BottleneckVerdict log_verdict;
    CHECK(ParseFrameLogText(old_log, &samples, &summary, &metadata, &log_verdict, &error));
    CHECK(samples.size() == 120 && summary.present && !log_verdict.present);
    CHECK(ParseFrameLogText(old_log, &samples, &log_verdict, &error));
    CHECK(samples.size() == 120 && !log_verdict.present);
    const std::string new_log =
        LogText(period_bound) + base_line + "\n" +
        FormatFrameLogSessionSummary(SummarizeFramePeriods(period_bound)) + "\n";
    CHECK(ParseFrameLogText(new_log, &samples, &summary, &metadata, &log_verdict, &error));
    CHECK(samples.size() == 120 && summary.present && log_verdict.present);
    CHECK(log_verdict.rule == BottleneckRule::PeriodBound);

    // The writer emits the verdict line before the session summary.
    const std::string writer_path = TempPath("test_frame_log_verdict_writer.txt");
    std::remove(writer_path.c_str());
    {
        blackwall::FrameLogWriter writer(writer_path);
        CHECK(writer.ok());
        for (const FrameLogSample& sample : period_bound) writer.Record(sample);
        writer.Finish();
        CHECK(writer.ok());
    }
    std::ifstream in(writer_path, std::ios::binary);
    const std::string written((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    const size_t verdict_pos = written.find("verdict ");
    const size_t session_pos = written.find("session ");
    CHECK(verdict_pos != std::string::npos && session_pos != std::string::npos);
    CHECK(verdict_pos < session_pos);
    CHECK(ParseFrameLogText(written, &samples, &summary, &metadata, &log_verdict, &error));
    CHECK(samples.size() == 120 && summary.present && log_verdict.present);
    CHECK(log_verdict.rule == BottleneckRule::PeriodBound);
    std::remove(writer_path.c_str());

    // Malformed verdict records and misplaced lines are refused.
    const std::vector<std::string> bad_lines = {
        "verdict",
        base_line + " extra=1",
        "verdict insufficient=0 rule=period-bound thread=runner-pacing role=runner frames=1",
        FormatFrameLogBottleneckVerdict(base) + " frames=1",
        "verdict insufficient=0 rule=made-up thread=runner-pacing role=runner frames=1 "
        "min_frames=60 p95_period_us=0 max_period_us=0 slow_frames=0 compiles=0 "
        "compile_burst=0 attr_frame=none attr_period_us=0 attr_role=unknown rules=none",
        "verdict insufficient=1 rule=period-bound thread=none role=unknown frames=0 "
        "min_frames=60 p95_period_us=0 max_period_us=0 slow_frames=0 compiles=0 "
        "compile_burst=0 attr_frame=none attr_period_us=0 attr_role=unknown rules=none",
        "verdict insufficient=0 rule=period-bound thread=none role=unknown frames=1 "
        "min_frames=60 p95_period_us=0 max_period_us=0 slow_frames=0 compiles=0 "
        "compile_burst=0 attr_frame=none attr_period_us=0 attr_role=unknown rules=none",
        "verdict insufficient=0 rule=none thread=none role=unknown frames=1 "
        "min_frames=60 p95_period_us=0 max_period_us=0 slow_frames=0 compiles=0 "
        "compile_burst=0 attr_frame=none attr_period_us=0 attr_role=unknown "
        "rules=period-bound[x=1]",
        "verdict insufficient=0 rule=period-bound thread=none role=sideways frames=1 "
        "min_frames=60 p95_period_us=0 max_period_us=0 slow_frames=0 compiles=0 "
        "compile_burst=0 attr_frame=none attr_period_us=0 attr_role=unknown "
        "rules=period-bound[x=1]",
    };
    for (const std::string& bad : bad_lines) {
        std::string bad_error;
        BottleneckVerdict rejected{};
        CHECK(!ParseFrameLogVerdict(bad, &rejected, &bad_error));
        CHECK(!bad_error.empty());
    }
    const std::string one = FormatFrameLogSample(period_bound[0]);
    const std::string session_line = FormatFrameLogSessionSummary(SummarizeFramePeriods(period_bound));
    const std::vector<std::string> bad_logs = {
        "blackwall-frame-log v1\n" + one + "\n" + base_line + "\n",
        "blackwall-frame-log v2\n" + one + "\n" + base_line + "\n" + base_line + "\n",
        "blackwall-frame-log v2\n" + one + "\n" + session_line + "\n" + base_line + "\n",
        "blackwall-frame-log v2\n" + one + "\n" + base_line + "\n" + one + "\n",
    };
    for (const std::string& bad : bad_logs) {
        std::string bad_error;
        samples.assign(1, period_bound[0]);
        log_verdict = base;
        CHECK(!ParseFrameLogText(bad, &samples, &log_verdict, &bad_error));
        CHECK(!bad_error.empty() && samples.empty() && !log_verdict.present);
    }
}

// ---------------------------------------------------------------------------
// Issue #1000: the lock-free 64-frame CPU frame-gap flight recorder.
// ---------------------------------------------------------------------------
struct FlightSnapshotCapture {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::string> blocks;

    void Add(const std::string& text) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            blocks.push_back(text);
        }
        cv.notify_all();
    }

    bool WaitFor(std::size_t count, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, timeout, [&] { return blocks.size() >= count; });
    }

    std::string At(std::size_t index) {
        std::lock_guard<std::mutex> lock(mutex);
        return index < blocks.size() ? blocks[index] : std::string();
    }

    std::size_t Count() {
        std::lock_guard<std::mutex> lock(mutex);
        return blocks.size();
    }
};

void TestCpuFlightRecorderSwitch() {
    CHECK(!blackwall::CpuFlightRecorderSwitchOn(nullptr));
    CHECK(!blackwall::CpuFlightRecorderSwitchOn(""));
    CHECK(!blackwall::CpuFlightRecorderSwitchOn("0"));
    CHECK(!blackwall::CpuFlightRecorderSwitchOn("true"));
    CHECK(!blackwall::CpuFlightRecorderSwitchOn("01"));
    CHECK(blackwall::CpuFlightRecorderSwitchOn("1"));

    blackwall::CpuFlightSnapshot snapshot{};
    snapshot.sequence = 7;
    snapshot.trigger_frame = 42;
    snapshot.trigger_frame_gap_us = 34000;
    snapshot.trigger_pre_submit_gap_us = 21000;
    snapshot.frame_gap_exceeded = true;
    snapshot.pre_submit_gap_exceeded = true;
    snapshot.count = 2;
    snapshot.frames[0].frame = 41;
    snapshot.frames[0].timestamp_us = 1000;
    snapshot.frames[0].frame_gap_us = 16667;
    snapshot.frames[0].pre_submit_gap_us = 500;
    snapshot.frames[1].frame = 42;
    snapshot.frames[1].timestamp_us = 35000;
    snapshot.frames[1].frame_gap_us = 34000;
    snapshot.frames[1].pre_submit_gap_us = 21000;
    const std::string text = blackwall::FormatCpuFlightSnapshot(snapshot);
    CHECK(text.find("[Blackwall][cpu-flight] snapshot=7 trigger_frame=42 ") == 0);
    CHECK(text.find("frame_gap_exceeded=1 pre_submit_gap_exceeded=1 armed=0 frames=2") !=
          std::string::npos);
    CHECK(text.find("\nframe=41 timestamp_us=1000 frame_gap_us=16667 pre_submit_gap_us=500") !=
          std::string::npos);
    CHECK(text.find("\nframe=42 timestamp_us=35000 frame_gap_us=34000 pre_submit_gap_us=21000") !=
          std::string::npos);
    CHECK(text.find("\nframe=42 ", text.find("\nframe=42 ") + 1) == std::string::npos);
}

void TestCpuFlightRecorderZeroAllocationSteadyState() {
    using blackwall::CpuFlightRecorder;
    auto clock_us = std::make_shared<std::atomic<uint64_t>>(1000);
    FlightSnapshotCapture capture;
    CpuFlightRecorder recorder;
    recorder.SetClock([clock_us]() { return clock_us->load(std::memory_order_relaxed); });
    recorder.SetSink([&capture](const std::string& text) { capture.Add(text); });
    recorder.Start();

    // The allocation counter itself is live: a deliberate heap allocation on
    // this thread is counted, so a zero reading below is a real measurement.
    t_allocations = 0;
    t_count_allocations = true;
    {
        std::string deliberate(256, 'x');
        CHECK(!deliberate.empty());
    }
    t_count_allocations = false;
    CHECK(t_allocations > 0);

    t_allocations = 0;
    t_count_allocations = true;
    for (uint64_t frame = 0; frame < 256; ++frame) {
        clock_us->fetch_add(16667, std::memory_order_relaxed);
        recorder.RecordFrame(frame, 16667, 1000);
    }
    // One gap over the threshold stays allocation free too: the snapshot copy
    // lands in the fixed two-slot mailbox.
    clock_us->fetch_add(16667, std::memory_order_relaxed);
    recorder.RecordFrame(256, 33501, 1000);
    t_count_allocations = false;
    const std::size_t allocations = t_allocations;
    CHECK(allocations == 0);
    CHECK(recorder.suppressed_count() == 0);
    CHECK(capture.WaitFor(1, std::chrono::seconds(3)));
    CHECK(recorder.snapshot_count() == 1);
    recorder.Stop();
}

void TestCpuFlightRecorderGapTriggerAndCooldown() {
    using blackwall::CpuFlightRecorder;
    auto clock_us = std::make_shared<std::atomic<uint64_t>>(1000000);
    FlightSnapshotCapture capture;
    CpuFlightRecorder recorder;
    recorder.SetClock([clock_us]() { return clock_us->load(std::memory_order_relaxed); });
    recorder.SetSink([&capture](const std::string& text) { capture.Add(text); });
    recorder.Start();

    // Steady frames under both thresholds keep the recorder quiet.
    for (uint64_t frame = 0; frame < 70; ++frame) {
        clock_us->fetch_add(16667, std::memory_order_relaxed);
        recorder.RecordFrame(frame, 16667, 1000);
    }
    // Exactly at the threshold does not trigger: a gap must exceed it. The
    // trigger decision is synchronous on the recording thread, so nothing is
    // queued to the mailbox; the first snapshot below being frame 71 proves no
    // snapshot was published for this frame.
    clock_us->fetch_add(16667, std::memory_order_relaxed);
    recorder.RecordFrame(70, 33500, 1000);
    CHECK(capture.Count() == 0);
    CHECK(recorder.suppressed_count() == 0);

    // Over the frame-gap threshold: one snapshot of the last 64 frames, oldest
    // first, carrying the triggering frame as newest.
    clock_us->fetch_add(16667, std::memory_order_relaxed);
    recorder.RecordFrame(71, 33501, 1000);
    CHECK(capture.WaitFor(1, std::chrono::seconds(3)));
    const std::string first = capture.At(0);
    CHECK(first.find("[Blackwall][cpu-flight] snapshot=1 trigger_frame=71 ") == 0);
    CHECK(first.find("frame_gap_us=33501 pre_submit_gap_us=1000 ") != std::string::npos);
    CHECK(first.find("frame_gap_exceeded=1 pre_submit_gap_exceeded=0 armed=0 frames=64") !=
          std::string::npos);
    CHECK(first.find("\nframe=8 ") != std::string::npos);
    CHECK(first.find("\nframe=71 ") != std::string::npos);
    CHECK(first.find("\nframe=7 ") == std::string::npos);

    // Cooldown: a second big gap inside 1000 ms is suppressed, not queued. The
    // suppression counter moves on the recording thread, so the check is
    // immediate and the second snapshot being frame 73 proves nothing was
    // queued for frame 72.
    clock_us->fetch_add(20000, std::memory_order_relaxed);
    recorder.RecordFrame(72, 40000, 1000);
    CHECK(capture.Count() == 1);
    CHECK(recorder.suppressed_count() == 1);

    // After the cooldown a pre-submit gap over 20 ms triggers the next snapshot.
    clock_us->fetch_add(2000000, std::memory_order_relaxed);
    recorder.RecordFrame(73, 16667, 20001);
    CHECK(capture.WaitFor(2, std::chrono::seconds(3)));
    const std::string second = capture.At(1);
    CHECK(second.find("[Blackwall][cpu-flight] snapshot=2 trigger_frame=73 ") == 0);
    CHECK(second.find("frame_gap_us=16667 pre_submit_gap_us=20001 ") != std::string::npos);
    CHECK(second.find("frame_gap_exceeded=0 pre_submit_gap_exceeded=1 armed=0 frames=64") !=
          std::string::npos);
    CHECK(second.find("\nframe=10 ") != std::string::npos);
    CHECK(second.find("\nframe=73 ") != std::string::npos);

    // Exactly at the pre-submit threshold does not trigger either. The explicit
    // arm below is snapshot 3 and the only armed snapshot, which proves frame 74
    // published nothing.
    clock_us->fetch_add(2000000, std::memory_order_relaxed);
    recorder.RecordFrame(74, 16667, 20000);
    CHECK(capture.Count() == 2);

    // An explicit arm snapshots without a gap and marks the snapshot armed.
    recorder.TriggerSnapshot(true);
    CHECK(capture.WaitFor(3, std::chrono::seconds(3)));
    const std::string armed = capture.At(2);
    CHECK(armed.find("[Blackwall][cpu-flight] snapshot=3 trigger_frame=74 ") == 0);
    CHECK(armed.find("armed=1 frames=64") != std::string::npos);
    CHECK(recorder.snapshot_count() == 3);
    recorder.Stop();
}

void TestCpuFlightRecorderMailboxDropsOldest() {
    using blackwall::CpuFlightRecorder;
    auto clock_us = std::make_shared<std::atomic<uint64_t>>(0);
    CpuFlightRecorder recorder;  // not started: the mailbox fills and is bounded
    recorder.SetClock([clock_us]() { return clock_us->load(std::memory_order_relaxed); });
    for (uint64_t frame = 0; frame < 8; ++frame) {
        clock_us->fetch_add(5000000, std::memory_order_relaxed);
        recorder.RecordFrame(frame, 40000, 1000);
    }
    // Two mailbox slots hold the first two snapshots; the third overwrites the
    // older one and is counted as suppressed. Nothing grows without bound.
    CHECK(recorder.snapshot_count() == 0);
    CHECK(recorder.suppressed_count() == 6);
    recorder.Stop();
}

// Issue #1064: frame production, clock replacement and explicit snapshots race
// from several threads. The copy lock serializes the ring, the clock and the
// snapshot copy, so the formatter still emits well formed blocks and Stop joins
// the formatter thread cleanly.
void TestCpuFlightRecorderConcurrentProducers() {
    using blackwall::CpuFlightRecorder;
    auto clock_us = std::make_shared<std::atomic<uint64_t>>(1000000);
    FlightSnapshotCapture capture;
    CpuFlightRecorder recorder;
    recorder.SetClock([clock_us]() { return clock_us->load(std::memory_order_relaxed); });
    recorder.SetSink([&capture](const std::string& text) { capture.Add(text); });
    recorder.Start();

    std::atomic<bool> done{false};
    std::atomic<uint64_t> recorded{0};
    std::thread clock_thread([&] {
        while (!done.load(std::memory_order_acquire)) {
            clock_us->fetch_add(16667, std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });
    constexpr int kProducers = 4;
    constexpr int kIterations = 500;
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            for (int i = 0; i < kIterations; ++i) {
                const uint64_t frame = static_cast<uint64_t>(p) * 100000 + static_cast<uint64_t>(i);
                const uint64_t gap = (i % 17 == 0) ? 40000 : 16667;
                const uint64_t pre_submit = (i % 23 == 0) ? 25000 : 500;
                recorder.RecordFrame(frame, gap, pre_submit);
                if (i % 97 == 0) recorder.TriggerSnapshot(false);
                if (i % 131 == 0) {
                    recorder.SetClock(
                        [clock_us]() { return clock_us->load(std::memory_order_relaxed); });
                }
                recorded.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (std::thread& producer : producers) producer.join();
    done.store(true, std::memory_order_release);
    clock_thread.join();
    recorder.TriggerSnapshot(true);
    CHECK(recorded.load() == static_cast<uint64_t>(kProducers) * kIterations);
    CHECK(capture.WaitFor(1, std::chrono::seconds(3)));
    CHECK(recorder.snapshot_count() >= 1);
    const std::size_t blocks = capture.Count();
    for (std::size_t i = 0; i < blocks; ++i) {
        const std::string block = capture.At(i);
        CHECK(block.find("[Blackwall][cpu-flight] snapshot=") == 0);
        CHECK(block.find("frames=") != std::string::npos);
        CHECK(block.find("\nframe=") != std::string::npos);
    }
    recorder.Stop();
    CHECK(recorder.snapshot_count() >= 1);
}

}  // namespace

int main(int argc, char** argv) {
    // Child mode for the switch-off check: the parent cleared the switch in
    // the environment it handed over, so closing frames here must not open the
    // log or create the file.
    if (argc >= 3 && std::strcmp(argv[1], "--gpu-switch-off-child") == 0) {
        // Issue #757: BLACKWALL_FRAME_LOG=1 with BLACKWALL_FRAME_LOG_GPU_US=0
        // and a tick source installed: the log is written and the record
        // carries no gpu_us because the switch is off.
        using blackwall::gpu::PacingConfig;
        using blackwall::gpu::PacingMode;
        using blackwall::gpu::PresentPacer;
        int64_t now_us = 0;
        PresentPacer pacer;
        pacer.SetClock([&now_us] { return now_us; });
        pacer.SetTimerWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetSpinWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        uint64_t gpu_tick = 0;
        pacer.SetGpuTicks([&gpu_tick](FrameGpuTicks* tick) {
            gpu_tick += 1000;
            tick->ticks = gpu_tick;
            tick->frequency_hz = 1000000;
            return true;
        });
        PacingConfig config{};
        config.interval_us = 16667;
        config.mode = PacingMode::Even;
        pacer.Configure(config);
        pacer.BeginFrame();
        now_us += 500;
        pacer.EndFrame(true);
        if (blackwall::FrameLogWriter::FromEnvironment() == nullptr) return 1;
        return 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "--session-env-child") == 0) {
        // Fresh process that never publishes or sets the session metadata in
        // its own module: the only copy of the line is the internal environment
        // variable the parent's production publish wrote, which this child
        // inherited. Closing frame 0 and frame 1 through the real present pacer
        // asks the writer for the log, which must take the metadata from the
        // variable, write the line before frame 0 and consume the variable.
        if (!SetEnv("BLACKWALL_FRAME_LOG", "1")) return 1;
        if (!SetEnv("BLACKWALL_FRAME_LOG_PATH", argv[2])) return 1;
        const char* inherited = std::getenv(blackwall::kFrameLogSessionEnvName);
        if (inherited == nullptr || inherited[0] == '\0') return 3;
        // The module-local store is empty in this process.
        if (blackwall::TakePendingSessionMetadata().present) return 4;
        using blackwall::gpu::PacingConfig;
        using blackwall::gpu::PacingMode;
        using blackwall::gpu::PresentPacer;
        int64_t now_us = 0;
        PresentPacer pacer;
        pacer.SetClock([&now_us] { return now_us; });
        pacer.SetTimerWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetSpinWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        PacingConfig config{};
        config.interval_us = 16667;
        config.mode = PacingMode::Even;
        pacer.Configure(config);
        pacer.BeginFrame();
        now_us += 500;
        pacer.EndFrame(true);
        pacer.BeginFrame();
        now_us += 500;
        pacer.EndFrame(true);
        if (blackwall::FrameLogWriter::FromEnvironment() == nullptr) return 2;
        // The writer consumed the environment copy.
        const char* left = std::getenv(blackwall::kFrameLogSessionEnvName);
        if (left != nullptr && left[0] != '\0') return 5;
        return 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "--session-malformed-env-child") == 0) {
        // Fresh process with a malformed session value in the internal
        // environment variable: the writer must fail closed, open no log and
        // consume the variable.
        if (!SetEnv("BLACKWALL_FRAME_LOG", "1")) return 1;
        if (!SetEnv("BLACKWALL_FRAME_LOG_PATH", argv[2])) return 1;
        if (!SetEnv(blackwall::kFrameLogSessionEnvName,
                    "# blackwall-frame-log session schema=1 build_id=cl-1234 unknown_key=1")) {
            return 1;
        }
        if (blackwall::FrameLogWriter::FromEnvironment() != nullptr) return 2;
        const char* left = std::getenv(blackwall::kFrameLogSessionEnvName);
        if (left != nullptr && left[0] != '\0') return 3;
        if (std::FILE* file = std::fopen(argv[2], "rb")) {
            std::fclose(file);
            return 4;
        }
        return 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "--session-e2e-child") == 0) {
        // Fresh process: the boot path publishes the session metadata first,
        // then closing frame 0 and frame 1 through the present pacer asks the
        // writer for the log, which must write the line before frame 0.
        if (!SetEnv("BLACKWALL_FRAME_LOG", "1")) return 1;
        if (!SetEnv("BLACKWALL_FRAME_LOG_PATH", argv[2])) return 1;
        blackwall::ResetPendingSessionMetadataForTests();
        blackwall::FrameLogSessionBootInput input;
        input.build_id = "cl-1234";
        input.adapter = "Gen 9 Adapter";
        input.resolution.clear();
        input.frame_cap = "60";
        const char* armed = std::getenv(blackwall::kFrameLogSwitchName);
        input.frame_log_switch = armed != nullptr ? armed : "";
        input.cache_affecting_switches = {"BLACKWALL_PIXEL_LANE=64",
                                          "BLACKWALL_GPU_BACKEND=vulkan"};
        input.session_start_utc = "2026-12-17T12:00:00Z";
        blackwall::PublishBootSessionMetadata(true, input);
        using blackwall::gpu::PacingConfig;
        using blackwall::gpu::PacingMode;
        using blackwall::gpu::PresentPacer;
        int64_t now_us = 0;
        PresentPacer pacer;
        pacer.SetClock([&now_us] { return now_us; });
        pacer.SetTimerWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetSpinWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        PacingConfig config{};
        config.interval_us = 16667;
        config.mode = PacingMode::Even;
        pacer.Configure(config);
        pacer.BeginFrame();
        now_us += 500;
        pacer.EndFrame(true);
        pacer.BeginFrame();
        now_us += 500;
        pacer.EndFrame(true);
        // The writer consumed the pending metadata; a second take is empty.
        if (blackwall::FrameLogWriter::FromEnvironment() == nullptr) return 2;
        if (blackwall::TakePendingSessionMetadata().present) return 3;
        return 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "--session-consumed-child") == 0) {
        // The writer opens with no metadata pending (the take marks the store
        // consumed), and a set afterwards must not reach the file.
        if (!SetEnv("BLACKWALL_FRAME_LOG", "1")) return 1;
        if (!SetEnv("BLACKWALL_FRAME_LOG_PATH", argv[2])) return 1;
        blackwall::ResetPendingSessionMetadataForTests();
        if (blackwall::FrameLogWriter::FromEnvironment() == nullptr) return 2;
        blackwall::FrameLogSessionMetadata late{};
        late.present = true;
        late.build_id = "cl-1234";
        late.adapter = "Gen9";
        late.resolution = "unknown";
        late.target_fps = 60;
        late.switches = "BLACKWALL_FRAME_LOG=1";
        late.session_start_utc = "2026-12-17T12:00:00Z";
        blackwall::SetSessionMetadata(late);
        if (blackwall::TakePendingSessionMetadata().present) return 3;
        using blackwall::gpu::PacingConfig;
        using blackwall::gpu::PacingMode;
        using blackwall::gpu::PresentPacer;
        int64_t now_us = 0;
        PresentPacer pacer;
        pacer.SetClock([&now_us] { return now_us; });
        pacer.SetTimerWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetSpinWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        PacingConfig config{};
        config.interval_us = 16667;
        config.mode = PacingMode::Even;
        pacer.Configure(config);
        pacer.BeginFrame();
        now_us += 500;
        pacer.EndFrame(true);
        return 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "--unarmed-child") == 0) {

        using blackwall::gpu::PacingConfig;
        using blackwall::gpu::PacingMode;
        using blackwall::gpu::PresentPacer;
        int64_t now_us = 0;
        PresentPacer pacer;
        pacer.SetClock([&now_us] { return now_us; });
        pacer.SetTimerWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetSpinWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        PacingConfig config{};
        config.interval_us = 16667;
        config.mode = PacingMode::Even;
        pacer.Configure(config);
        pacer.BeginFrame();
        now_us += 500;
        pacer.EndFrame(true);
        pacer.BeginFrame();
        pacer.EndFrame(true);
        if (blackwall::FrameLogWriter::FromEnvironment() != nullptr) return 1;
        if (std::filesystem::exists(argv[2])) return 2;
        return 0;
    }

    if (argc >= 3 && std::strcmp(argv[1], "--gpu-tick-adapter-child") == 0) {
        // Issue #922: fresh process with the frame-log and GPU-time switches
        // armed; six frames over injected query results drive the adapter
        // through the real present pacer.
        using blackwall::gpu::PacingConfig;
        using blackwall::gpu::PacingMode;
        using blackwall::gpu::PresentPacer;
        if (!SetEnv("BLACKWALL_FRAME_LOG", "1")) return 1;
        if (!SetEnv("BLACKWALL_FRAME_LOG_PATH", argv[2])) return 1;
        if (!SetEnv("BLACKWALL_FRAME_LOG_GPU_US", "1")) return 1;
        FakeFrameGpuQueryPort port;
        FrameGpuQueryResult unavailable;
        port.results.push_back(unavailable);
        auto add = [&port](uint64_t begin, uint64_t end, uint64_t end_hz) {
            FrameGpuQueryResult result;
            result.available = true;
            result.begin = FrameGpuTicks{begin, 1000000};
            result.end = FrameGpuTicks{end, end_hz};
            port.results.push_back(result);
        };
        add(1000, 3500, 1000000);          // 2500 us
        add(1000, 3000, 1000000);          // 2000 us
        add(4000, 2000, 1000000);          // disjoint
        add(1000, 3000, 2000000);          // frequency change
        add(0, kFrameGpuMaxUs, 1000000);   // span over the ceiling
        FrameGpuTickAdapter adapter;
        bool expect_begin = true;
        int64_t now_us = 0;
        PresentPacer pacer;
        pacer.SetClock([&now_us] { return now_us; });
        pacer.SetTimerWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetSpinWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetGpuTicks([&adapter, &port, &expect_begin](FrameGpuTicks* tick) {
            if (expect_begin) {
                expect_begin = false;
                return adapter.SampleBegin(&port, tick);
            }
            expect_begin = true;
            return adapter.SampleEnd(&port, tick);
        });
        PacingConfig config{};
        config.interval_us = 16667;
        config.mode = PacingMode::Even;
        pacer.Configure(config);
        for (int frame = 0; frame < 6; ++frame) {
            pacer.BeginFrame();
            now_us += 100;
            pacer.EndFrame(true);
        }
        if (adapter.resolved_total() != 2 || adapter.refused_total() != 4) return 3;
        if (adapter.pending()) return 4;
        return 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "--gpu-tick-adapter-unsupported-child") == 0) {
        // Issue #922: fresh process with the switch armed and a port that has
        // no timestamp support: no record carries gpu_us and every frame is a
        // counted refusal.
        using blackwall::gpu::PacingConfig;
        using blackwall::gpu::PacingMode;
        using blackwall::gpu::PresentPacer;
        if (!SetEnv("BLACKWALL_FRAME_LOG", "1")) return 1;
        if (!SetEnv("BLACKWALL_FRAME_LOG_PATH", argv[2])) return 1;
        if (!SetEnv("BLACKWALL_FRAME_LOG_GPU_US", "1")) return 1;
        FakeFrameGpuQueryPort port;
        port.record_supported = false;
        FrameGpuTickAdapter adapter;
        bool expect_begin = true;
        int64_t now_us = 0;
        PresentPacer pacer;
        pacer.SetClock([&now_us] { return now_us; });
        pacer.SetTimerWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetSpinWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetGpuTicks([&adapter, &port, &expect_begin](FrameGpuTicks* tick) {
            if (expect_begin) {
                expect_begin = false;
                return adapter.SampleBegin(&port, tick);
            }
            expect_begin = true;
            return adapter.SampleEnd(&port, tick);
        });
        PacingConfig config{};
        config.interval_us = 16667;
        config.mode = PacingMode::Even;
        pacer.Configure(config);
        for (int frame = 0; frame < 3; ++frame) {
            pacer.BeginFrame();
            now_us += 100;
            pacer.EndFrame(true);
        }
        if (adapter.resolved_total() != 0 || adapter.refused_total() != 3) return 3;
        if (port.begin_calls != 3 || port.end_calls != 3) return 4;
        return 0;
    }

    g_self_exe = argv[0];

    TestCpuFlightRecorderSwitch();
    TestCpuFlightRecorderZeroAllocationSteadyState();
    TestCpuFlightRecorderGapTriggerAndCooldown();
    TestCpuFlightRecorderMailboxDropsOldest();
    TestCpuFlightRecorderConcurrentProducers();

    // Arm the log before anything in this process asks for the writer: its
    // answer is cached on first use.
    const std::string emitted = TempPath("test_frame_log_emitted.txt");
    CHECK(SetEnv("BLACKWALL_FRAME_LOG", "1"));
    CHECK(SetEnv("BLACKWALL_FRAME_LOG_PATH", emitted.c_str()));
    CHECK(SetEnv("BLACKWALL_FRAME_LOG_GPU_US", "1"));

    TestHeaderAndVersion();
    TestRecordRoundTrip();
    TestSessionBuildId();
    TestSessionStartUtc();
    TestSessionBuilder();
    TestSessionTargetFrameRate();
    TestSessionBootBuilder();
    TestSessionGateOffAndOn();
    TestSessionWriterLineOrdering();
    TestSessionMalformedMetadataRefused();
    TestSessionEndToEndThroughPacer();
    TestSessionWriterOpenedBeforeMetadata();
    TestSessionCrossProcessEnvironmentTransport();
    TestSessionMalformedEnvironmentFailsClosed();
    TestCompareExits3OnMismatch();
    TestGpuUsRecordAndSummary();
    TestFrameGpuTimestampPair();
    TestFrameGpuTickAdapter();
    TestFrameGpuTickAdapterThroughPacer();
    TestFrameGpuTickAdapterUnsupported();
    TestSessionMetadata();
    TestSessionSwapchainUpdate();
    TestSummary();
    TestFramePeriodStatistics();
    TestSessionSummaryRecord();
    TestPeriodComparison();
    TestBottleneckVerdict();
    TestTimingWindows();
    TestThresholdsAndReports();
    TestPacerEmission();
    TestGpuUsSwitchOff();
    TestSwitchOff();
    TestWriterOpenFailure();
    TestWriterRoundTrip();
    TestToolCli();

    if (g_failures == 0) {
        std::printf("[frame-log] all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "[frame-log] %d check(s) failed\n", g_failures);
    return 1;
}
