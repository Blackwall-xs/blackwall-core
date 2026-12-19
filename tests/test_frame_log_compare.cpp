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
// Issue #757: the tool prints the GPU duration beside the frame period, the
// frame period and its delta do not move when gpu_us changes, and a malformed
// gpu_us makes the tool exit 2.
// Issue #855: the GPU p95 delta budget passes within budget, fails naming the
// metric and delta when exceeded, reports the GPU rows as not compared with a
// named reason when either log is a v2 log without gpu_us (keeping the exit
// the other thresholds give), and the optional GPU hitch threshold counts
// records strictly above it; the JSON report carries the GPU members.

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

std::string V2LogText(const std::vector<FrameLogSample>& samples) {
    std::string text = "blackwall-frame-log v2\n";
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

void TestGpuDurationInComparison() {
    const std::string baseline_path = TempPath("test_frame_log_compare_gpu_baseline.txt");
    const std::string candidate_path = TempPath("test_frame_log_compare_gpu_candidate.txt");
    std::vector<FrameLogSample> baseline;
    std::vector<FrameLogSample> candidate;
    for (uint64_t i = 0; i < 100; ++i) {
        FrameLogSample base = MakeSample(i, 10000, 6667);  // 16667 us period
        FrameLogSample cand = MakeSample(i, 10000, 6667);  // same period, same cpu_us
        base.gpu_us = 3000;
        cand.gpu_us = 5000;  // a GPU-bound regression, the period unchanged
        baseline.push_back(base);
        candidate.push_back(cand);
    }
    WriteFile(baseline_path, LogText(baseline));
    WriteFile(candidate_path, LogText(candidate));

    std::string output;
    const int rc = RunToolCapture(
        ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path}, &output);
    CHECK(rc == 0);
    // The frame period block and its delta are exactly what a log without
    // gpu_us reports: the GPU time never redefines the period.
    CHECK(output.find("baseline period: 100 frames, mean 16667 us, p95 16667 us, p99 16667 us, "
                      "1% low 16667 us, max 16667 us, hitches 0 (threshold 50000 us)") !=
          std::string::npos);
    CHECK(output.find("candidate period: 100 frames, mean 16667 us, p95 16667 us, p99 16667 us, "
                      "1% low 16667 us, max 16667 us, hitches 0 (threshold 50000 us)") !=
          std::string::npos);
    CHECK(output.find("period delta: p95 0 us, 1% low 0 us, hitches 0") != std::string::npos);
    CHECK(output.find("delta: median 0 us, p95 0 us, p99 0 us") != std::string::npos);
    // The GPU duration is reported on its own lines and its own delta.
    CHECK(output.find("baseline gpu: 100 frames, mean 3000 us, p95 3000 us, max 3000 us") !=
          std::string::npos);
    CHECK(output.find("candidate gpu: 100 frames, mean 5000 us, p95 5000 us, max 5000 us") !=
          std::string::npos);
    CHECK(output.find("gpu delta: mean 2000 us, p95 2000 us") != std::string::npos);

    // JSON: the optional GPU block rides inside the period object only for the
    // log that measured it.
    std::string json;
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path,
                                      "--json", "-"}, &json) == 0);
    CHECK(json.find("\"baseline_period\": {\"frames\": 100, \"mean_us\": 16667, "
                    "\"p95_us\": 16667, \"p99_us\": 16667, \"low1_us\": 16667, "
                    "\"max_us\": 16667, \"hitches\": 0, \"hitch_threshold_us\": 50000, "
                    "\"gpu_frames\": 100, \"gpu_mean_us\": 3000, \"gpu_p95_us\": 3000, "
                    "\"gpu_max_us\": 3000}") != std::string::npos);
    CHECK(json.find("\"gpu_mean_us\": 5000") != std::string::npos);

    // A baseline without gpu_us reports the GPU duration as not measured and no
    // GPU delta; the period block is still the same.
    std::vector<FrameLogSample> plain = baseline;
    for (FrameLogSample& sample : plain) sample.gpu_us.reset();
    WriteFile(baseline_path, LogText(plain));
    output.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path},
                         &output) == 0);
    CHECK(output.find("baseline gpu: not measured (no gpu_us records)") != std::string::npos);
    CHECK(output.find("candidate gpu: 100 frames, mean 5000 us") != std::string::npos);
    CHECK(output.find("gpu delta:") == std::string::npos);
    CHECK(output.find("period delta: p95 0 us, 1% low 0 us, hitches 0") != std::string::npos);

    // A malformed gpu_us is a read error: exit 2, no report.
    std::string bad = LogText(candidate);
    bad.replace(bad.find("gpu_us=5000"), 11, "gpu_us=abc");
    WriteFile(candidate_path, bad);
    output.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path},
                         &output) == 2);
    CHECK(output.find("frame log comparison") == std::string::npos);

    std::remove(baseline_path.c_str());
    std::remove(candidate_path.c_str());
}

void TestGpuBudgetInComparison() {
    const std::string baseline_path = TempPath("test_frame_log_compare_gpu_budget_baseline.txt");
    const std::string candidate_path = TempPath("test_frame_log_compare_gpu_budget_candidate.txt");
    // Both logs carry gpu_us: baseline 3000 us, candidate 5000 us, the frame
    // period and the CPU work unchanged, so the GPU delta is the whole change.
    std::vector<FrameLogSample> baseline;
    std::vector<FrameLogSample> candidate;
    std::vector<FrameLogSample> plain;
    for (uint64_t i = 0; i < 100; ++i) {
        FrameLogSample base = MakeSample(i, 10000, 6667);
        base.gpu_us = 3000;
        FrameLogSample cand = MakeSample(i, 10000, 6667);
        cand.gpu_us = 5000;
        baseline.push_back(base);
        candidate.push_back(cand);
        plain.push_back(MakeSample(i, 10000, 6667));
    }
    WriteFile(baseline_path, LogText(baseline));
    WriteFile(candidate_path, LogText(candidate));

    // Within budget: the GPU p95 delta is 2000 us and the budget is 2500 us.
    std::string output;
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path,
                                      "--max-gpu-p95-delta-us", "2500"}, &output) == 0);
    CHECK(output.find("gpu delta: mean 2000 us, p95 2000 us") != std::string::npos);
    CHECK(output.find("gpu p95: delta 2000 us, budget 2500 us") != std::string::npos);
    CHECK(output.find("thresholds: ok") != std::string::npos);
    CHECK(output.find("threshold exceeded:") == std::string::npos);

    // Over budget: exit 1 and the violation names the metric and the delta.
    output.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path,
                                      "--max-gpu-p95-delta-us", "1000"}, &output) == 1);
    CHECK(output.find("gpu p95: delta 2000 us, budget 1000 us") != std::string::npos);
    CHECK(output.find("threshold exceeded: gpu p95 delta 2000 us exceeds 1000 us") !=
          std::string::npos);

    // JSON: the GPU members on both sides of the budget.
    std::string json;
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path,
                                      "--max-gpu-p95-delta-us", "2500", "--json", "-"},
                         &json) == 0);
    CHECK(json.find("\"gpu_compared\": true") != std::string::npos);
    CHECK(json.find("\"gpu_delta_us\": {\"mean\": 2000, \"p95\": 2000}") != std::string::npos);
    CHECK(json.find("\"gpu_p95_budget_us\": 2500") != std::string::npos);
    CHECK(json.find("\"thresholds_exceeded\": false") != std::string::npos);
    CHECK(json.find("gpu_not_compared_reason") == std::string::npos);
    json.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path,
                                      "--max-gpu-p95-delta-us", "1000", "--json", "-"},
                         &json) == 1);
    CHECK(json.find("\"thresholds_exceeded\": true") != std::string::npos);
    CHECK(json.find("gpu p95 delta 2000 us exceeds 1000 us") != std::string::npos);

    // A faster GPU in the candidate is not a regression: a zero budget passes.
    std::vector<FrameLogSample> faster = candidate;
    for (FrameLogSample& sample : faster) sample.gpu_us = 2000;
    WriteFile(candidate_path, LogText(faster));
    output.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path,
                                      "--max-gpu-p95-delta-us", "0"}, &output) == 0);
    CHECK(output.find("gpu p95: delta -1000 us, budget 0 us") != std::string::npos);

    // With no GPU option the text and JSON keep the shape they had before the
    // GPU members existed.
    WriteFile(candidate_path, LogText(candidate));
    output.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path},
                         &output) == 0);
    CHECK(output.find("gpu p95:") == std::string::npos);
    CHECK(output.find("gpu hitches:") == std::string::npos);
    json.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path,
                                      "--json", "-"}, &json) == 0);
    CHECK(json.find("gpu_compared") == std::string::npos);
    CHECK(json.find("gpu_delta_us") == std::string::npos);

    // The optional GPU hitch threshold: records strictly above it count, on
    // both logs, in the text line and in the JSON report.
    std::vector<FrameLogSample> hitch_base;
    std::vector<FrameLogSample> hitch_cand;
    for (uint64_t i = 0; i < 100; ++i) {
        FrameLogSample base = MakeSample(i, 10000, 6667);
        base.gpu_us = i < 2 ? 8000 : 1000;
        FrameLogSample cand = MakeSample(i, 10000, 6667);
        cand.gpu_us = i < 5 ? 8000 : 1000;
        hitch_base.push_back(base);
        hitch_cand.push_back(cand);
    }
    WriteFile(baseline_path, LogText(hitch_base));
    WriteFile(candidate_path, LogText(hitch_cand));
    output.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path,
                                      "--gpu-hitch-threshold-us", "6000"}, &output) == 0);
    CHECK(output.find("baseline gpu: 100 frames, mean 1140 us, p95 1000 us, max 8000 us, "
                      "hitches 2 (threshold 6000 us)") != std::string::npos);
    CHECK(output.find("candidate gpu: 100 frames, mean 1350 us, p95 1000 us, max 8000 us, "
                      "hitches 5 (threshold 6000 us)") != std::string::npos);
    json.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path,
                                      "--gpu-hitch-threshold-us", "6000", "--json", "-"},
                         &json) == 0);
    CHECK(json.find("\"gpu_hitches\": {\"baseline\": 2, \"candidate\": 5, \"threshold_us\": "
                    "6000}") != std::string::npos);
    // A threshold equal to the value is not a hitch (strictly above).
    output.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path,
                                      "--gpu-hitch-threshold-us", "8000"}, &output) == 0);
    CHECK(output.find("hitches 0 (threshold 8000 us)") != std::string::npos);
    // A negative GPU hitch threshold is a usage error, like --hitch-threshold-us.
    output.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", candidate_path,
                                      "--gpu-hitch-threshold-us", "-1"}, &output) == 2);

    // A v2 log on either side carries no gpu_us: the GPU row is reported not
    // compared with a named reason and the exit stays what the other thresholds
    // give (0 here, the previous exit), never a silent pass and never a new
    // failure.
    const std::string v2_path = TempPath("test_frame_log_compare_gpu_budget_v2.txt");
    WriteFile(v2_path, V2LogText(plain));
    WriteFile(baseline_path, LogText(baseline));
    WriteFile(candidate_path, LogText(candidate));

    // Baseline is v2, candidate is v3 with GPU time.
    output.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", v2_path, "--candidate", candidate_path,
                                      "--max-gpu-p95-delta-us", "0"}, &output) == 0);
    CHECK(output.find("gpu p95: not compared (baseline log carries no gpu_us records)") !=
          std::string::npos);
    CHECK(output.find("gpu delta:") == std::string::npos);
    CHECK(output.find("thresholds: ok") != std::string::npos);
    json.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", v2_path, "--candidate", candidate_path,
                                      "--max-gpu-p95-delta-us", "0", "--json", "-"}, &json) == 0);
    CHECK(json.find("\"gpu_compared\": false") != std::string::npos);
    CHECK(json.find("\"gpu_not_compared_reason\": \"baseline log carries no gpu_us records\"") !=
          std::string::npos);
    CHECK(json.find("\"gpu_p95_budget_us\": 0") != std::string::npos);
    CHECK(json.find("gpu_delta_us") == std::string::npos);
    CHECK(json.find("\"thresholds_exceeded\": false") != std::string::npos);

    // Candidate is v2, baseline is v3 with GPU time; an existing threshold
    // fails here, so the exit is the previous exit and not a GPU row failure.
    output.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", v2_path,
                                      "--max-gpu-p95-delta-us", "0",
                                      "--max-p95-delta-us", "-1"}, &output) == 1);
    CHECK(output.find("gpu p95: not compared (candidate log carries no gpu_us records)") !=
          std::string::npos);
    CHECK(output.find("threshold exceeded: p95 delta 0 us exceeds -1 us") != std::string::npos);
    CHECK(output.find("threshold exceeded: gpu p95") == std::string::npos);

    // Both sides without GPU time: the reason names both logs, and the GPU
    // hitch row is not compared too.
    WriteFile(baseline_path, V2LogText(plain));
    output.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", v2_path,
                                      "--max-gpu-p95-delta-us", "0",
                                      "--gpu-hitch-threshold-us", "4000"}, &output) == 0);
    CHECK(output.find("gpu p95: not compared (baseline and candidate logs carry no gpu_us "
                      "records)") != std::string::npos);
    CHECK(output.find("gpu hitches: not compared (baseline and candidate logs carry no gpu_us "
                      "records)") != std::string::npos);
    json.clear();
    CHECK(RunToolCapture(ToolPath(), {"--baseline", baseline_path, "--candidate", v2_path,
                                      "--max-gpu-p95-delta-us", "0",
                                      "--gpu-hitch-threshold-us", "4000", "--json", "-"},
                         &json) == 0);
    CHECK(json.find("\"gpu_compared\": false") != std::string::npos);
    CHECK(json.find("gpu_hitches") == std::string::npos);
    CHECK(json.find("\"thresholds_exceeded\": false") != std::string::npos);

    std::remove(baseline_path.c_str());
    std::remove(candidate_path.c_str());
    std::remove(v2_path.c_str());
}

}  // namespace

int main() {
    TestVerdictInComparison();
    TestGpuDurationInComparison();
    TestGpuBudgetInComparison();
    if (g_failures == 0) {
        std::printf("[frame-log-compare] all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "[frame-log-compare] %d check(s) failed\n", g_failures);
    return 1;
}
