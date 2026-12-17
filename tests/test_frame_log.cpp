// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #529: the versioned frame log and the offline comparison tool.
//
// What has to hold, all device-free and deterministic:
//   * the header carries the version and a reader refuses any other version;
//   * a formatted record parses back to the same sample, and a malformed
//     record is an error rather than a silently dropped line;
//   * the summary reports the nearest-rank median, p95 and p99, the timed-out
//     frame count, the pacing-miss count and the dropped count;
//   * timing windows are maximal runs of consecutive matched frames over the
//     threshold, with the first and last frame index and their sample values;
//   * a requested threshold turns into a violation, in text and in JSON, and
//     the comparison tool exits 1 on it and 0 when it is met;
//   * the writer is armed by `BLACKWALL_FRAME_LOG=1` alone, and the pacer
//     appends one record per closed frame with the timeout and dropped flags.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "blackwall/gpu/present_pacing.h"
#include "blackwall/runtime/frame_log.h"

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/wait.h>
#endif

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

using blackwall::CompareFrameLogs;
using blackwall::FormatFrameLogComparison;
using blackwall::FormatFrameLogComparisonJson;
using blackwall::FormatFrameLogSample;
using blackwall::FrameLogComparisonOptions;
using blackwall::FrameLogHeaderLine;
using blackwall::FrameLogSample;
using blackwall::FrameLogSwitchOn;
using blackwall::FramePresentMode;
using blackwall::FrameTimingWindow;
using blackwall::ParseFrameLogText;
using blackwall::ReadFrameLogFile;
using blackwall::SummarizeFrameLog;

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

// The version is in the header and any other version is refused.
void TestHeaderAndVersion() {
    CHECK(FrameLogHeaderLine() == "blackwall-frame-log v1");
    std::vector<FrameLogSample> samples;
    std::string error;
    CHECK(ParseFrameLogText("blackwall-frame-log v1\n", &samples, &error));
    CHECK(samples.empty() && error.empty());
    CHECK(!ParseFrameLogText("blackwall-frame-log v2\n", &samples, &error));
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
        }
    }
    CHECK(FrameLogSwitchOn("1"));
    CHECK(!FrameLogSwitchOn("0") && !FrameLogSwitchOn("") && !FrameLogSwitchOn(nullptr) &&
          !FrameLogSwitchOn("true"));
    // The writer stays open for the life of the process, so the emitted file is
    // left in the build tree rather than deleted under an open handle.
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

    // No thresholds requested: exit 0, and the JSON report still names the window.
    CHECK(RunTool(tool, with({"--json", json_path})) == 0);
    std::ifstream quiet_in(json_path);
    const std::string quiet_json((std::istreambuf_iterator<char>(quiet_in)),
                                 std::istreambuf_iterator<char>());
    CHECK(quiet_json.find("\"thresholds_exceeded\": false") != std::string::npos);
    CHECK(quiet_json.find("\"first_frame\": 10, \"last_frame\": 14") != std::string::npos);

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

    std::remove(baseline_path.c_str());
    std::remove(candidate_path.c_str());
    std::remove(json_path.c_str());
}

}  // namespace

int main(int argc, char** argv) {
    // Child mode for the switch-off check: the parent cleared the switch in
    // the environment it handed over, so closing frames here must not open the
    // log or create the file.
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

    g_self_exe = argv[0];

    // Arm the log before anything in this process asks for the writer: its
    // answer is cached on first use.
    const std::string emitted = TempPath("test_frame_log_emitted.txt");
    CHECK(SetEnv("BLACKWALL_FRAME_LOG", "1"));
    CHECK(SetEnv("BLACKWALL_FRAME_LOG_PATH", emitted.c_str()));

    TestHeaderAndVersion();
    TestRecordRoundTrip();
    TestSummary();
    TestTimingWindows();
    TestThresholdsAndReports();
    TestPacerEmission();
    TestSwitchOff();
    TestWriterOpenFailure();
    TestToolCli();

    if (g_failures == 0) {
        std::printf("[frame-log] all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "[frame-log] %d check(s) failed\n", g_failures);
    return 1;
}
