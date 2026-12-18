// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #645: the bottleneck verdict printed by the offline comparison tool.
//
// What has to hold, all device-free and deterministic:
//   * a period-bound synthetic series printed by the tool names that verdict,
//     its evidence, the attributed slow frame and the background compile line;
//   * a log carrying a compile-burst verdict record prints that rule ahead of
//     period-bound with its compile evidence;
//   * a short series prints insufficient evidence and no guessed rule;
//   * a 25000 us period series whose title CPU share is the larger half but at
//     or under 16667 us prints period-bound, never within budget;
//   * an older log without the verdict record still parses and is judged from
//     its records;
//   * a malformed verdict record makes the tool exit 2 as a read error.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "blackwall/runtime/frame_log.h"

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/wait.h>
#endif

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "[frame-log-compare] FAILED: %s at %s:%d\n", #cond, \
                         __FILE__, __LINE__);                                            \
            ++g_failures;                                                            \
        }                                                                            \
    } while (0)

using blackwall::BottleneckRule;
using blackwall::BottleneckRunSummary;
using blackwall::BottleneckVerdict;
using blackwall::EvaluateBottleneckVerdict;
using blackwall::FormatFrameLogBottleneckVerdict;
using blackwall::FormatFrameLogSample;
using blackwall::FormatFrameLogSessionSummary;
using blackwall::FrameLogHeaderLine;
using blackwall::FrameLogSample;
using blackwall::FramePresentMode;
using blackwall::SummarizeBottleneckRun;
using blackwall::SummarizeFramePeriods;

FrameLogSample MakeSample(uint64_t frame, uint64_t cpu_us, uint64_t wait_us) {
    FrameLogSample sample{};
    sample.frame = frame;
    sample.cpu_us = cpu_us;
    sample.gpu_wait_us = wait_us;
    sample.pacing_target_us = 16667;
    sample.present_mode = FramePresentMode::SoftwareTimer;
    return sample;
}

std::string LogText(const std::vector<FrameLogSample>& samples) {
    std::string text = FrameLogHeaderLine() + "\n";
    for (const FrameLogSample& sample : samples) text += FormatFrameLogSample(sample) + "\n";
    text += FormatFrameLogSessionSummary(SummarizeFramePeriods(samples)) + "\n";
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

void WriteFile(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

int RunToolCapture(const std::string& exe, const std::vector<std::string>& args,
                   std::string* output) {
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

std::vector<FrameLogSample> PeriodBoundSeries(uint64_t frames) {
    std::vector<FrameLogSample> samples;
    samples.reserve(frames);
    for (uint64_t i = 0; i < frames; ++i) {
        samples.push_back(MakeSample(i, 8000, 26667));  // 34667 us period
    }
    return samples;
}

void TestVerdictInComparison() {
    const std::string baseline_path = TempPath("test_frame_log_compare_baseline.txt");
    const std::string candidate_path = TempPath("test_frame_log_compare_candidate.txt");
    const std::vector<FrameLogSample> series = PeriodBoundSeries(120);
    WriteFile(baseline_path, LogText(series));
    WriteFile(candidate_path, LogText(series));

    std::string output;
    const int rc = RunToolCapture(
        ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path}, &output);
    CHECK(rc == 0);
    CHECK(output.find("baseline verdict: period-bound (runner thread, role runner-pacing)") !=
          std::string::npos);
    CHECK(output.find("candidate verdict: period-bound (runner thread, role runner-pacing)") !=
          std::string::npos);
    CHECK(output.find("rule fired: period-bound evidence: p95_period_us=34667") !=
          std::string::npos);
    CHECK(output.find("attributed slow frame: frame 0, period 34667 us (runner thread)") !=
          std::string::npos);
    CHECK(output.find("background compiles: 0") != std::string::npos);

    // A recorded verdict with a compile burst in the slow window is printed as
    // recorded, ahead of period-bound, with the compile line marked as a burst.
    BottleneckRunSummary compiled = SummarizeBottleneckRun(series);
    compiled.frame_compiles.assign(compiled.frame_period_us.size(), 0);
    compiled.frame_compiles[3] = 1;
    compiled.frame_compiles[4] = 1;
    const BottleneckVerdict burst = EvaluateBottleneckVerdict(compiled);
    CHECK(burst.rule == BottleneckRule::CompileBurst);
    std::string recorded =
        "blackwall-frame-log v2\n";
    for (const FrameLogSample& sample : series) {
        recorded += FormatFrameLogSample(sample) + "\n";
    }
    recorded += FormatFrameLogBottleneckVerdict(burst) + "\n";
    recorded += FormatFrameLogSessionSummary(SummarizeFramePeriods(series)) + "\n";
    WriteFile(candidate_path, recorded);

    output.clear();
    CHECK(RunToolCapture(ToolPath(),
                         {"--baseline", baseline_path, "--candidate", candidate_path}, &output) ==
          0);
    CHECK(output.find("baseline verdict: period-bound") != std::string::npos);
    CHECK(output.find("candidate verdict: compile-burst (runner thread, role runner-compile)") !=
          std::string::npos);
    CHECK(output.find("rule fired: compile-burst evidence: compiles_in_slow_frames=2") !=
          std::string::npos);
    CHECK(output.find("rule fired: period-bound") != std::string::npos);
    CHECK(output.find("background compiles: 2 (burst in slow window)") != std::string::npos);

    // A short series below the minimum window prints insufficient evidence and
    // never names a rule.
    const std::vector<FrameLogSample> short_series = PeriodBoundSeries(10);
    WriteFile(candidate_path, LogText(short_series));
    output.clear();
    CHECK(RunToolCapture(ToolPath(),
                         {"--baseline", baseline_path, "--candidate", candidate_path}, &output) ==
          0);
    CHECK(output.find("candidate verdict: insufficient evidence (frames 10, minimum 60)") !=
          std::string::npos);
    const size_t candidate_pos = output.find("candidate verdict:");
    CHECK(candidate_pos != std::string::npos &&
          output.find("rule fired:", candidate_pos) == std::string::npos);
    CHECK(output.find("candidate verdict: period-bound") == std::string::npos);

    // A 25000 us period series (40 fps) with title CPU as the larger share at
    // or under 16667 us must not read within budget: the recomputed verdict is
    // period-bound.
    std::vector<FrameLogSample> title_half_series;
    for (uint64_t i = 0; i < 120; ++i) {
        title_half_series.push_back(MakeSample(i, 14000, 11000));  // 25000 us period
    }
    WriteFile(candidate_path, LogText(title_half_series));
    output.clear();
    CHECK(RunToolCapture(ToolPath(),
                         {"--baseline", baseline_path, "--candidate", candidate_path}, &output) ==
          0);
    CHECK(output.find("candidate verdict: period-bound (runner thread, role runner-pacing)") !=
          std::string::npos);
    CHECK(output.find("rule fired: period-bound evidence: p95_period_us=25000") !=
          std::string::npos);
    CHECK(output.find("candidate verdict: within budget") == std::string::npos);

    // A malformed verdict record is a read error: exit 2, no report.
    std::string malformed = "blackwall-frame-log v2\n";
    for (const FrameLogSample& sample : series) {
        malformed += FormatFrameLogSample(sample) + "\n";
    }
    malformed += "verdict insufficient=0 rule=bogus\n";
    WriteFile(candidate_path, malformed);
    output.clear();
    CHECK(RunToolCapture(ToolPath(),
                         {"--baseline", baseline_path, "--candidate", candidate_path}, &output) ==
          2);
    CHECK(output.find("frame log comparison") == std::string::npos);

    std::remove(baseline_path.c_str());
    std::remove(candidate_path.c_str());
}

}  // namespace

int main() {
    TestVerdictInComparison();
    if (g_failures == 0) {
        std::printf("[frame-log-compare] all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "[frame-log-compare] %d check(s) failed\n", g_failures);
    return 1;
}
