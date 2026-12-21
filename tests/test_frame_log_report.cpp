// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #650: the Stage 4 report built from a run's frame log
// (`Stage4ReportFromFrameLog` and `blackwall_bench --from-frame-log`).
//
// Device-free and offline. The cases cover: hand-built logs against
// hand-computed mean, min, max, p50, p95, p99, the population deviation and the
// two rates; the frame-time row in both writers; the record count keeping a
// gap in the frame ids and a dropped flag; a truncated v1 and v2 log
// recomputing the statistics; every metric listed in section 6.1 order with the
// unmeasured rows carrying a frame-log reason and failing the measured-per-
// title gate; both budget tiers against their documented thresholds; a report
// with no title id; determinism over two runs; and the built `blackwall_bench`
// writing the JSON and the readable form with exit codes 0, 1 and 2.
// Issue #757: a v3 log whose records carry `gpu_us` exposes the optional GPU
// execution time as a measured field beside the Stage 4 rows, never inside the
// frame period; a log without it leaves the field unmeasured. Issue #952: the
// `gpu_time_mean_ms` and `gpu_time_p95_ms` rows are filled from those same
// records, and a log without `gpu_us` leaves both rows unmeasured with a named
// reason.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "blackwall/bench/benchmark.h"
#include "blackwall/runtime/frame_log.h"
#include "sx_check.h"

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/wait.h>
#endif

namespace {

using blackwall::FrameLogSample;
using blackwall::FrameLogSessionSummary;
using blackwall::FramePresentMode;
using blackwall::ParseFrameLogText;
using blackwall::bench::AdapterMeasurement;
using blackwall::bench::DefaultStage4Targets;
using blackwall::bench::FrameTimeReport;
using blackwall::bench::Stage4BudgetTier;
using blackwall::bench::Stage4BudgetTierTargets;
using blackwall::bench::Stage4Metric;
using blackwall::bench::Stage4MetricName;
using blackwall::bench::Stage4MetricResult;
using blackwall::bench::Stage4Passed;
using blackwall::bench::Stage4ReportFromFrameLog;
using blackwall::bench::Stage4Targets;
using blackwall::bench::Stage4TierBudget;
using blackwall::bench::Stage4TierBudgetFor;
using blackwall::bench::Stage4Verdict;
using blackwall::bench::TitleMeasurement;
using blackwall::bench::WriteTitleJson;
using blackwall::bench::WriteTitleText;

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

bool Near(double actual, double expected, double tolerance = 1e-9) {
    return std::fabs(actual - expected) <= tolerance;
}

FrameLogSample Sample(uint64_t frame, uint64_t cpu_us, uint64_t gpu_wait_us = 0) {
    FrameLogSample sample{};
    sample.frame = frame;
    sample.cpu_us = cpu_us;
    sample.gpu_wait_us = gpu_wait_us;
    sample.present_mode = FramePresentMode::SoftwareTimer;
    return sample;
}

std::string LogText(const char* header, const std::vector<FrameLogSample>& samples) {
    std::string text = std::string(header) + "\n";
    for (const FrameLogSample& sample : samples) {
        text += blackwall::FormatFrameLogSample(sample) + "\n";
    }
    return text;
}

const Stage4MetricResult* FindMetric(const Stage4Verdict& verdict, Stage4Metric metric) {
    for (const Stage4MetricResult& row : verdict.metrics) {
        if (row.metric == metric) {
            return &row;
        }
    }
    return nullptr;
}

std::string BuildPath(const char* name) {
    return (std::filesystem::path(BLACKWALL_BINARY_DIR) / name).string();
}

std::string ToolPath() {
#if defined(_WIN32)
    return BuildPath("blackwall_bench.exe");
#else
    return BuildPath("blackwall_bench");
#endif
}

void WriteFile(const std::string& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary);
    file << text;
    SX_REQUIRE(file.good());
}

std::string ReadFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    std::string text;
    char buffer[4096];
    while (file.read(buffer, sizeof(buffer))) {
        text.append(buffer, static_cast<size_t>(file.gcount()));
    }
    text.append(buffer, static_cast<size_t>(file.gcount()));
    return text;
}

// Runs the built benchmark without a shell and answers its exit status.
int RunTool(const std::string& exe, const std::vector<std::string>& args) {
#if defined(_WIN32)
    std::vector<const char*> argv;
    argv.push_back(exe.c_str());
    for (const std::string& arg : args) {
        argv.push_back(arg.c_str());
    }
    argv.push_back(nullptr);
    return static_cast<int>(_spawnv(_P_WAIT, exe.c_str(), argv.data()));
#else
    std::string command = "\"" + exe + "\"";
    for (const std::string& arg : args) {
        command += " \"" + arg + "\"";
    }
    const int result = std::system(command.c_str());
    return WIFEXITED(result) ? WEXITSTATUS(result) : -1;
#endif
}

// Runs the built benchmark through a pipe and captures its stdout, so the
// readable report the CLI prints can be checked.
int RunToolCapture(const std::string& exe, const std::vector<std::string>& args,
                   std::string* output) {
#if defined(_WIN32)
    std::string command = "call \"" + exe + "\"";
#else
    std::string command = "\"" + exe + "\"";
#endif
    for (const std::string& arg : args) {
        command += " \"" + arg + "\"";
    }
    output->clear();
#if defined(_WIN32)
    std::FILE* pipe = _popen(command.c_str(), "rb");
#else
    std::FILE* pipe = popen(command.c_str(), "r");
#endif
    if (!pipe) {
        return -1;
    }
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

// Splits one readable table line on runs of spaces, so a row compares cell by
// cell whatever the column widths of the report are.
std::vector<std::string> SplitCells(const std::string& line) {
    std::vector<std::string> cells;
    std::string cell;
    for (const char ch : line) {
        if (ch == ' ') {
            if (!cell.empty()) {
                cells.push_back(cell);
                cell.clear();
            }
        } else {
            cell += ch;
        }
    }
    if (!cell.empty()) {
        cells.push_back(cell);
    }
    return cells;
}

// The first data row of the readable frame-time table: the row under the
// header that names the frames, min, max and percentile columns. The cells are
// adapter, frames, mean_ms, min_ms, max_ms, p50_ms, p95_ms, p99_ms, fps.
std::vector<std::string> ReadableFrameTimeRow(const std::string& text) {
    std::vector<std::string> row;
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t end = text.find('\n', pos);
        const std::string line =
            text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        if (Contains(line, "frames") && Contains(line, "min_ms") && Contains(line, "p50_ms") &&
            Contains(line, "p99_ms")) {
            // The header is followed by its dashed rule and then the rows.
            size_t row_pos = end == std::string::npos ? text.size() : end + 1;
            const size_t rule_end = text.find('\n', row_pos);
            row_pos = rule_end == std::string::npos ? text.size() : rule_end + 1;
            const size_t row_end = text.find('\n', row_pos);
            const std::vector<std::string> cells = SplitCells(text.substr(
                row_pos,
                row_end == std::string::npos ? std::string::npos : row_end - row_pos));
            // The adapter cell can hold a space ("frame log"): everything
            // before the eight numeric columns is the adapter name.
            if (cells.size() >= 9) {
                std::string adapter;
                for (size_t index = 0; index + 8 < cells.size(); ++index) {
                    if (!adapter.empty()) {
                        adapter += ' ';
                    }
                    adapter += cells[index];
                }
                row.push_back(adapter);
                for (size_t index = cells.size() - 8; index < cells.size(); ++index) {
                    row.push_back(cells[index]);
                }
            }
            break;
        }
        if (end == std::string::npos) {
            break;
        }
        pos = end + 1;
    }
    SX_REQUIRE(!row.empty());
    return row;
}

// A steady log: `count` records that each last `period_us`, with the period
// split between the slot work and the schedule wait so the sum is exercised.
std::vector<FrameLogSample> SteadyLog(uint64_t count, uint64_t period_us) {
    std::vector<FrameLogSample> samples;
    for (uint64_t index = 0; index < count; ++index) {
        const uint64_t cpu_us = period_us - period_us / 4;
        const uint64_t gpu_wait_us = period_us - cpu_us;
        samples.push_back(Sample(index, cpu_us, gpu_wait_us));
    }
    return samples;
}

void TestSteadyLogYieldsHandComputedNumbers() {
    // 100 records of 8 ms of slot work plus 2 ms of wait: a 10 ms period each,
    // a 1 s span, 100 rendered and 100 presented frames per second.
    const std::vector<FrameLogSample> samples = SteadyLog(100, 10000);
    const TitleMeasurement measurement =
        Stage4ReportFromFrameLog(samples, "steady-title",
                                 DefaultStage4Targets("steady-title"), false);
    SX_REQUIRE(measurement.title_id == "steady-title");
    SX_REQUIRE(measurement.adapters.size() == 1);
    const AdapterMeasurement& adapter = measurement.adapters[0];
    SX_REQUIRE(adapter.source == "frame_log");
    SX_REQUIRE(adapter.frame_time.frames == 100);
    SX_REQUIRE(Near(adapter.frame_time.mean_ms, 10.0));
    // Every period is 10 ms: the smallest, the largest, the median and the
    // mean are 10.0 ms and the series does not deviate at all (review B1).
    SX_REQUIRE(Near(adapter.frame_time.min_ms, 10.0));
    SX_REQUIRE(Near(adapter.frame_time.max_ms, 10.0));
    SX_REQUIRE(Near(adapter.frame_time.p50_ms, 10.0));
    SX_REQUIRE(Near(adapter.frame_time.p95_ms, 10.0));
    SX_REQUIRE(Near(adapter.frame_time.p99_ms, 10.0));
    SX_REQUIRE(Near(adapter.frame_time.stddev_ms, 0.0));
    SX_REQUIRE(adapter.rendered.frames == 100);
    SX_REQUIRE(Near(adapter.rendered.fps, 100.0));
    SX_REQUIRE(adapter.presented.frames == 100);
    SX_REQUIRE(Near(adapter.presented.fps, 100.0));
    SX_REQUIRE(adapter.rendered.dropped_presents == 0);

    const Stage4Verdict& verdict = measurement.stage4;
    SX_REQUIRE(verdict.metrics.size() == 12);
    const Stage4Metric order[] = {
        Stage4Metric::FrameTimeMeanMs,    Stage4Metric::FrameTimeP95Ms,
        Stage4Metric::FrameTimeP99Ms,     Stage4Metric::RenderedFps,
        Stage4Metric::PresentedFps,       Stage4Metric::BytesCopiedPerFrame,
        Stage4Metric::PeakRssBytes,       Stage4Metric::PeakCommitBytes,
        Stage4Metric::LadderRungs,        Stage4Metric::LadderScaledRungs,
        Stage4Metric::GpuTimeMeanMs,      Stage4Metric::GpuTimeP95Ms,
    };
    for (size_t index = 0; index < 12; ++index) {
        SX_REQUIRE(verdict.metrics[index].metric == order[index]);
        SX_REQUIRE(verdict.metrics[index].name == Stage4MetricName(order[index]));
    }
    const double expected[] = {10.0, 10.0, 10.0, 100.0, 100.0};
    const Stage4Metric measured_rows[] = {
        Stage4Metric::FrameTimeMeanMs, Stage4Metric::FrameTimeP95Ms,
        Stage4Metric::FrameTimeP99Ms,  Stage4Metric::RenderedFps,
        Stage4Metric::PresentedFps,
    };
    for (size_t index = 0; index < 5; ++index) {
        const Stage4MetricResult* row = FindMetric(verdict, measured_rows[index]);
        SX_REQUIRE(row != nullptr && row->measured);
        SX_REQUIRE(Near(row->value, expected[index]));
        SX_REQUIRE(row->note.empty());
    }
    // A log with no gpu_us leaves the two GPU time rows unmeasured, and the
    // note names the missing records rather than showing a zero GPU time.
    for (const Stage4Metric metric :
         {Stage4Metric::GpuTimeMeanMs, Stage4Metric::GpuTimeP95Ms}) {
        const Stage4MetricResult* row = FindMetric(verdict, metric);
        SX_REQUIRE(row != nullptr && !row->measured);
        SX_REQUIRE(Contains(row->note, "gpu_us"));
        SX_REQUIRE(Contains(row->note, "frame log"));
    }
}

void TestVariablePeriodsPercentilesAndRates() {
    // Periods 1000, 2000, ..., 100000 us: ten distinct periods of 1 ms steps.
    // Every tenth record splits its period across cpu_us and gpu_wait_us.
    std::vector<FrameLogSample> samples;
    uint64_t total_us = 0;
    for (uint64_t index = 1; index <= 100; ++index) {
        const uint64_t period_us = 1000 * index;
        total_us += period_us;
        if (index % 10 == 0) {
            samples.push_back(Sample(index - 1, period_us / 2, period_us - period_us / 2));
        } else {
            samples.push_back(Sample(index - 1, period_us, 0));
        }
    }
    // Three refused presents: the rendered count keeps every record and the
    // presented count keeps the other ninety-seven.
    samples[9].dropped = true;
    samples[19].dropped = true;
    samples[29].dropped = true;

    SX_REQUIRE(total_us == 5050000);
    const TitleMeasurement measurement =
        Stage4ReportFromFrameLog(samples, "variable-title",
                                 DefaultStage4Targets("variable-title"), false);
    const AdapterMeasurement& adapter = measurement.adapters[0];
    // Mean 50500 us, nearest-rank p95 = the 95th smallest (95000 us), p99 = the
    // 99th smallest (99000 us).
    SX_REQUIRE(adapter.frame_time.frames == 100);
    SX_REQUIRE(Near(adapter.frame_time.mean_ms, 50.5));
    // Periods of 1..100 ms: the smallest is 1 ms, the largest 100 ms and the
    // nearest-rank median (the 50th smallest) 50 ms. The population deviation
    // about the mean is sqrt(833.25) ms (review B1).
    SX_REQUIRE(Near(adapter.frame_time.min_ms, 1.0));
    SX_REQUIRE(Near(adapter.frame_time.max_ms, 100.0));
    SX_REQUIRE(Near(adapter.frame_time.p50_ms, 50.0));
    SX_REQUIRE(Near(adapter.frame_time.stddev_ms, 28.86607004772212, 1e-9));
    SX_REQUIRE(Near(adapter.frame_time.p95_ms, 95.0));
    SX_REQUIRE(Near(adapter.frame_time.p99_ms, 99.0));
    // Span 5.05 s: 100 records over it is 19.80198 fps, 97 over it is
    // 19.20792 fps.
    SX_REQUIRE(Near(adapter.rendered.fps, 100.0 / 5.05));
    SX_REQUIRE(Near(adapter.presented.fps, 97.0 / 5.05));
    SX_REQUIRE(adapter.rendered.frames == 100);
    SX_REQUIRE(adapter.presented.frames == 97);
    SX_REQUIRE(adapter.rendered.dropped_presents == 3);

    const Stage4Verdict& verdict = measurement.stage4;
    SX_REQUIRE(Near(FindMetric(verdict, Stage4Metric::FrameTimeMeanMs)->value, 50.5));
    SX_REQUIRE(Near(FindMetric(verdict, Stage4Metric::FrameTimeP95Ms)->value, 95.0));
    SX_REQUIRE(Near(FindMetric(verdict, Stage4Metric::FrameTimeP99Ms)->value, 99.0));
    SX_REQUIRE(Near(FindMetric(verdict, Stage4Metric::RenderedFps)->value, 100.0 / 5.05));
    SX_REQUIRE(Near(FindMetric(verdict, Stage4Metric::PresentedFps)->value, 97.0 / 5.05));
}

// Review B1: the frame-time row of a frame-log report carries the whole series
// (min, max, median and population deviation), not the zeros a missing reading
// leaves, in the JSON and in the readable form.
void TestFrameTimeDetailRowThroughBothWriters() {
    // Steady 100 x 10 ms.
    const std::vector<FrameLogSample> steady = SteadyLog(100, 10000);
    const TitleMeasurement steady_measurement =
        Stage4ReportFromFrameLog(steady, "steady-title", DefaultStage4Targets("steady-title"),
                                 false);
    const FrameTimeReport& steady_report = steady_measurement.adapters[0].frame_time;
    SX_REQUIRE(Near(steady_report.min_ms, 10.0));
    SX_REQUIRE(Near(steady_report.max_ms, 10.0));
    SX_REQUIRE(Near(steady_report.p50_ms, 10.0));
    SX_REQUIRE(Near(steady_report.stddev_ms, 0.0));

    std::string steady_json;
    SX_REQUIRE(WriteTitleJson(steady_measurement, steady_json).ok());
    SX_REQUIRE(Contains(steady_json, "\"min_ms\": 10.000"));
    SX_REQUIRE(Contains(steady_json, "\"max_ms\": 10.000"));
    SX_REQUIRE(Contains(steady_json, "\"p50_ms\": 10.000"));
    SX_REQUIRE(Contains(steady_json, "\"stddev_ms\": 0.000"));

    std::string steady_text;
    SX_REQUIRE(WriteTitleText(steady_measurement, steady_text).ok());
    const std::vector<std::string> steady_row = ReadableFrameTimeRow(steady_text);
    SX_REQUIRE(steady_row.size() == 9);
    SX_REQUIRE(steady_row[0] == "frame log");
    SX_REQUIRE(steady_row[1] == "100");
    // Columns 2..7 are mean_ms, min_ms, max_ms, p50_ms, p95_ms and p99_ms.
    for (size_t column = 2; column <= 7; ++column) {
        SX_REQUIRE(steady_row[column] == "10.000");
    }
    SX_REQUIRE(steady_row[8] == "100.0");

    // Variable periods of 1, 2, ..., 100 ms.
    std::vector<FrameLogSample> variable;
    for (uint64_t index = 1; index <= 100; ++index) {
        const uint64_t period_us = 1000 * index;
        if (index % 10 == 0) {
            variable.push_back(Sample(index - 1, period_us / 2, period_us - period_us / 2));
        } else {
            variable.push_back(Sample(index - 1, period_us, 0));
        }
    }
    const TitleMeasurement variable_measurement =
        Stage4ReportFromFrameLog(variable, "variable-title",
                                 DefaultStage4Targets("variable-title"), false);
    const FrameTimeReport& variable_report = variable_measurement.adapters[0].frame_time;
    SX_REQUIRE(Near(variable_report.min_ms, 1.0));
    SX_REQUIRE(Near(variable_report.max_ms, 100.0));
    SX_REQUIRE(Near(variable_report.p50_ms, 50.0));
    SX_REQUIRE(Near(variable_report.stddev_ms, 28.86607004772212, 1e-9));

    std::string variable_json;
    SX_REQUIRE(WriteTitleJson(variable_measurement, variable_json).ok());
    SX_REQUIRE(Contains(variable_json, "\"min_ms\": 1.000"));
    SX_REQUIRE(Contains(variable_json, "\"max_ms\": 100.000"));
    SX_REQUIRE(Contains(variable_json, "\"p50_ms\": 50.000"));
    SX_REQUIRE(Contains(variable_json, "\"stddev_ms\": 28.866"));

    std::string variable_text;
    SX_REQUIRE(WriteTitleText(variable_measurement, variable_text).ok());
    const std::vector<std::string> variable_row = ReadableFrameTimeRow(variable_text);
    SX_REQUIRE(variable_row.size() == 9);
    SX_REQUIRE(variable_row[0] == "frame log");
    SX_REQUIRE(variable_row[1] == "100");
    SX_REQUIRE(variable_row[2] == "50.500");
    SX_REQUIRE(variable_row[3] == "1.000");
    SX_REQUIRE(variable_row[4] == "100.000");
    SX_REQUIRE(variable_row[5] == "50.000");
    SX_REQUIRE(variable_row[6] == "95.000");
    SX_REQUIRE(variable_row[7] == "99.000");
    SX_REQUIRE(variable_row[8] == "19.8");

    // The readable table names the same columns the row fills.
    SX_REQUIRE(Contains(steady_text, "min_ms"));
    SX_REQUIRE(Contains(steady_text, "max_ms"));
    SX_REQUIRE(Contains(steady_text, "p50_ms"));
}

void TestGapAndDroppedRecordStillCount() {
    // Frame ids 0, 2, 5 and 9: gaps in the sequence, and frame 5's present was
    // refused. Every record still counts, in the frame periods and the rendered
    // count; only the presented count leaves the dropped one out.
    std::vector<FrameLogSample> samples;
    samples.push_back(Sample(0, 12000, 8000));
    samples.push_back(Sample(2, 12000, 8000));
    FrameLogSample dropped = Sample(5, 12000, 8000);
    dropped.dropped = true;
    samples.push_back(dropped);
    samples.push_back(Sample(9, 12000, 8000));
    std::vector<FrameLogSample> parsed;
    std::string error;
    SX_REQUIRE(ParseFrameLogText(LogText("blackwall-frame-log v2", samples), &parsed, &error));
    SX_REQUIRE(parsed.size() == 4);

    const TitleMeasurement measurement =
        Stage4ReportFromFrameLog(parsed, "", DefaultStage4Targets(""), false);
    // No title id: the report is filed under the generic frame-log id.
    SX_REQUIRE(measurement.title_id == "frame-log");
    const AdapterMeasurement& adapter = measurement.adapters[0];
    SX_REQUIRE(adapter.frame_time.frames == 4);
    SX_REQUIRE(Near(adapter.frame_time.mean_ms, 20.0));
    // Four 20 ms periods span 0.08 s: 4 / 0.08 = 50 rendered fps and
    // 3 / 0.08 = 37.5 presented fps.
    SX_REQUIRE(Near(adapter.rendered.fps, 50.0));
    SX_REQUIRE(Near(adapter.presented.fps, 37.5));
    SX_REQUIRE(adapter.rendered.frames == 4);
    SX_REQUIRE(adapter.presented.frames == 3);
    SX_REQUIRE(adapter.rendered.dropped_presents == 1);
}

void TestTruncatedV1AndV2RecomputeStatistics() {
    const std::vector<FrameLogSample> samples = SteadyLog(10, 10000);
    std::vector<FrameLogSample> v1_samples;
    std::vector<FrameLogSample> v2_samples;
    FrameLogSessionSummary v1_summary{};
    FrameLogSessionSummary v2_summary{};
    std::string error;
    SX_REQUIRE(ParseFrameLogText(LogText("blackwall-frame-log v1", samples), &v1_samples,
                                 &v1_summary, &error));
    SX_REQUIRE(v1_samples.size() == 10);
    SX_REQUIRE(!v1_summary.present);
    // A v2 log cut off before the writer closed carries no session line.
    SX_REQUIRE(ParseFrameLogText(LogText("blackwall-frame-log v2", samples), &v2_samples,
                                 &v2_summary, &error));
    SX_REQUIRE(v2_samples.size() == 10);
    SX_REQUIRE(!v2_summary.present);

    const TitleMeasurement from_v1 =
        Stage4ReportFromFrameLog(v1_samples, "recomputed", DefaultStage4Targets("recomputed"),
                                 false);
    const TitleMeasurement from_v2 =
        Stage4ReportFromFrameLog(v2_samples, "recomputed", DefaultStage4Targets("recomputed"),
                                 false);
    for (const TitleMeasurement* measurement : {&from_v1, &from_v2}) {
        const AdapterMeasurement& adapter = measurement->adapters[0];
        SX_REQUIRE(adapter.frame_time.frames == 10);
        SX_REQUIRE(Near(adapter.frame_time.mean_ms, 10.0));
        SX_REQUIRE(Near(adapter.rendered.fps, 100.0));
        SX_REQUIRE(Near(adapter.presented.fps, 100.0));
    }
    std::string v1_json;
    std::string v2_json;
    SX_REQUIRE(WriteTitleJson(from_v1, v1_json).ok());
    SX_REQUIRE(WriteTitleJson(from_v2, v2_json).ok());
    SX_REQUIRE(v1_json == v2_json);
}

void TestGpuUsOptionalMeasuredField() {
    // A v3 log whose records carry gpu_us: the frame period is unchanged and
    // the GPU time is reported in its own field.
    std::vector<FrameLogSample> samples;
    for (uint64_t i = 0; i < 100; ++i) {
        FrameLogSample sample = Sample(i, 10000, 6667);  // 16667 us period
        sample.gpu_us = 3000 + i * 10;                   // 3000 .. 3990 us GPU
        samples.push_back(sample);
    }
    std::vector<FrameLogSample> parsed;
    std::string error;
    SX_REQUIRE(ParseFrameLogText(LogText("blackwall-frame-log v3", samples), &parsed, &error));
    TitleMeasurement with_gpu =
        Stage4ReportFromFrameLog(parsed, "gpu-title", DefaultStage4Targets("gpu-title"), false);
    const AdapterMeasurement& adapter = with_gpu.adapters[0];
    SX_REQUIRE(Near(adapter.frame_time.mean_ms, 16.667));
    SX_REQUIRE(Near(adapter.frame_time.p95_ms, 16.667));
    SX_REQUIRE(with_gpu.gpu_time.measured);
    SX_REQUIRE(with_gpu.gpu_time.frames == 100);
    // Mean of 3000 + 10 * i for i in [0, 99] is 3495 us; p95 nearest rank is
    // the 95th value 3940 us; max 3990 us.
    SX_REQUIRE(Near(with_gpu.gpu_time.mean_ms, 3.495));
    SX_REQUIRE(Near(with_gpu.gpu_time.p95_ms, 3.940));
    SX_REQUIRE(Near(with_gpu.gpu_time.max_ms, 3.990));
    // Issue #952: the two GPU time rows are filled from the same gpu_us
    // records, with the mean and p95 in milliseconds and an at-most direction.
    const Stage4MetricResult* gpu_mean =
        FindMetric(with_gpu.stage4, Stage4Metric::GpuTimeMeanMs);
    const Stage4MetricResult* gpu_p95 =
        FindMetric(with_gpu.stage4, Stage4Metric::GpuTimeP95Ms);
    SX_REQUIRE(gpu_mean != nullptr && gpu_mean->measured && !gpu_mean->at_least);
    SX_REQUIRE(gpu_p95 != nullptr && gpu_p95->measured && !gpu_p95->at_least);
    SX_REQUIRE(Near(gpu_mean->value, 3.495));
    SX_REQUIRE(Near(gpu_p95->value, 3.940));
    SX_REQUIRE(gpu_mean->name == "gpu_time_mean_ms");
    SX_REQUIRE(gpu_p95->name == "gpu_time_p95_ms");
    SX_REQUIRE(with_gpu.stage4.metrics.size() == 12);

    // A log without gpu_us reports the same twelve rows and leaves both GPU
    // time rows unmeasured with a reason naming the missing gpu_us records.
    std::vector<FrameLogSample> no_gpu = parsed;
    for (FrameLogSample& sample : no_gpu) sample.gpu_us.reset();
    const TitleMeasurement without_gpu = Stage4ReportFromFrameLog(
        no_gpu, "gpu-title", DefaultStage4Targets("gpu-title"), false);
    SX_REQUIRE(!without_gpu.gpu_time.measured);
    SX_REQUIRE(with_gpu.stage4.metrics.size() == without_gpu.stage4.metrics.size());
    for (size_t i = 0; i < with_gpu.stage4.metrics.size(); ++i) {
        SX_REQUIRE(with_gpu.stage4.metrics[i].name == without_gpu.stage4.metrics[i].name);
        const Stage4Metric metric = with_gpu.stage4.metrics[i].metric;
        if (metric == Stage4Metric::GpuTimeMeanMs || metric == Stage4Metric::GpuTimeP95Ms) {
            continue;
        }
        SX_REQUIRE(with_gpu.stage4.metrics[i].value == without_gpu.stage4.metrics[i].value);
    }
    for (const Stage4Metric metric :
         {Stage4Metric::GpuTimeMeanMs, Stage4Metric::GpuTimeP95Ms}) {
        const Stage4MetricResult* row = FindMetric(without_gpu.stage4, metric);
        SX_REQUIRE(row != nullptr && !row->measured);
        SX_REQUIRE(!row->note.empty());
        SX_REQUIRE(Contains(row->note, "gpu_us"));
        SX_REQUIRE(Contains(row->note, "frame log"));
    }

    // The writers carry the gpu_time object when measured and leave a report
    // without it with no gpu_time object or section, while the metric rows
    // still name the two GPU time rows.
    std::string with_json;
    std::string without_json;
    SX_REQUIRE(WriteTitleJson(with_gpu, with_json).ok());
    SX_REQUIRE(WriteTitleJson(without_gpu, without_json).ok());
    SX_REQUIRE(Contains(with_json, "\"gpu_time\": {"));
    SX_REQUIRE(Contains(with_json, "\"mean_ms\": 3.495"));
    SX_REQUIRE(!Contains(without_json, "\"gpu_time\": {"));
    SX_REQUIRE(Contains(without_json, "\"metric\": \"gpu_time_mean_ms\""));
    SX_REQUIRE(Contains(without_json, "\"metric\": \"gpu_time_p95_ms\""));
    SX_REQUIRE(Contains(without_json, "the frame log carries no gpu_us record"));
    std::string with_text;
    std::string without_text;
    SX_REQUIRE(WriteTitleText(with_gpu, with_text).ok());
    SX_REQUIRE(WriteTitleText(without_gpu, without_text).ok());
    SX_REQUIRE(Contains(with_text, "frame-log gpu time (ms)"));
    SX_REQUIRE(!Contains(without_text, "frame-log gpu time"));
    SX_REQUIRE(Contains(without_text, "gpu_time_mean_ms"));

    // An older v2 log carrying no gpu_us leaves the field and both rows
    // unmeasured.
    std::vector<FrameLogSample> v2;
    SX_REQUIRE(ParseFrameLogText(LogText("blackwall-frame-log v2", no_gpu), &v2, &error));
    const TitleMeasurement from_v2 =
        Stage4ReportFromFrameLog(v2, "gpu-title", DefaultStage4Targets("gpu-title"), false);
    SX_REQUIRE(!from_v2.gpu_time.measured);
    SX_REQUIRE(!FindMetric(from_v2.stage4, Stage4Metric::GpuTimeMeanMs)->measured);
    SX_REQUIRE(Contains(FindMetric(from_v2.stage4, Stage4Metric::GpuTimeMeanMs)->note,
                        "gpu_us"));
}

void TestMissingMetricsReportUnmeasuredAndFailTheGate() {
    const std::vector<FrameLogSample> samples = SteadyLog(100, 10000);
    const TitleMeasurement measurement =
        Stage4ReportFromFrameLog(samples, "unmeasured-title",
                                 DefaultStage4Targets("unmeasured-title"), false);
    const Stage4Verdict& verdict = measurement.stage4;
    const Stage4Metric missing[] = {
        Stage4Metric::BytesCopiedPerFrame,
        Stage4Metric::PeakRssBytes,
        Stage4Metric::PeakCommitBytes,
        Stage4Metric::LadderRungs,
        Stage4Metric::LadderScaledRungs,
        Stage4Metric::GpuTimeMeanMs,
        Stage4Metric::GpuTimeP95Ms,
    };
    for (const Stage4Metric metric : missing) {
        const Stage4MetricResult* row = FindMetric(verdict, metric);
        SX_REQUIRE(row != nullptr);
        SX_REQUIRE(!row->measured);
        // The reason names the frame log as the source of the gap, not the host.
        SX_REQUIRE(Contains(row->note, "frame log"));
        SX_REQUIRE(Contains(row->note, "frame log'"));
    }
    // The rule stays in targets.cpp: an unmeasured metric fails the
    // measured-per-title gate, so the frame-log report never passes it.
    SX_REQUIRE(!verdict.measured_per_title);
    SX_REQUIRE(!verdict.targets_met);
    SX_REQUIRE(!Stage4Passed(verdict));
    SX_REQUIRE(Contains(verdict.summary, "measured per title: FAIL"));
    SX_REQUIRE(Contains(verdict.summary, "7 of 12 Stage 4 metrics have no reading"));

    // A log with no record at all measures nothing: every row is unmeasured.
    const TitleMeasurement empty =
        Stage4ReportFromFrameLog({}, "empty-title", DefaultStage4Targets("empty-title"), false);
    SX_REQUIRE(empty.stage4.metrics.size() == 12);
    for (const Stage4MetricResult& row : empty.stage4.metrics) {
        SX_REQUIRE(!row.measured);
        SX_REQUIRE(!row.note.empty());
    }
    SX_REQUIRE(!Stage4Passed(empty.stage4));
}

void TestBothTiersCarryDocumentedThresholds() {
    // A steady 10 ms log is inside both tiers' frame-time ceilings and above
    // both fps floors; the ladder rows are still unmeasured, so the verdict is
    // a measured-per-title failure whatever the tier.
    const std::vector<FrameLogSample> samples = SteadyLog(100, 10000);
    const Stage4BudgetTier tiers[] = {Stage4BudgetTier::Fps30, Stage4BudgetTier::Fps60};
    for (const Stage4BudgetTier tier : tiers) {
        const Stage4TierBudget budget = Stage4TierBudgetFor(tier);
        const Stage4Targets targets = Stage4BudgetTierTargets("some-title", tier);
        const TitleMeasurement measurement =
            Stage4ReportFromFrameLog(samples, "some-title", targets, true);
        const Stage4Verdict& verdict = measurement.stage4;
        SX_REQUIRE(verdict.profile == "some-title");
        SX_REQUIRE(verdict.budget_tier == budget.id);
        SX_REQUIRE(Contains(verdict.summary, "budget tier: " + std::string(budget.id)));

        const Stage4MetricResult* mean = FindMetric(verdict, Stage4Metric::FrameTimeMeanMs);
        const Stage4MetricResult* p95 = FindMetric(verdict, Stage4Metric::FrameTimeP95Ms);
        const Stage4MetricResult* p99 = FindMetric(verdict, Stage4Metric::FrameTimeP99Ms);
        const Stage4MetricResult* rendered = FindMetric(verdict, Stage4Metric::RenderedFps);
        const Stage4MetricResult* presented = FindMetric(verdict, Stage4Metric::PresentedFps);
        const Stage4MetricResult* rungs = FindMetric(verdict, Stage4Metric::LadderRungs);
        const Stage4MetricResult* scaled = FindMetric(verdict, Stage4Metric::LadderScaledRungs);
        const Stage4MetricResult* gpu_mean = FindMetric(verdict, Stage4Metric::GpuTimeMeanMs);
        const Stage4MetricResult* gpu_p95 = FindMetric(verdict, Stage4Metric::GpuTimeP95Ms);
        SX_REQUIRE(mean->has_target && Near(mean->target, budget.frame_time_mean_ms) && !mean->at_least);
        SX_REQUIRE(p95->has_target && Near(p95->target, budget.frame_time_p95_ms) && !p95->at_least);
        SX_REQUIRE(p99->has_target && Near(p99->target, budget.frame_time_p99_ms) && !p99->at_least);
        SX_REQUIRE(rendered->has_target && Near(rendered->target, budget.target_fps) &&
                   rendered->at_least);
        SX_REQUIRE(presented->has_target && Near(presented->target, budget.target_fps) &&
                   presented->at_least);
        SX_REQUIRE(rungs->has_target && Near(rungs->target, budget.ladder_rungs) && rungs->at_least);
        SX_REQUIRE(scaled->has_target && Near(scaled->target, budget.ladder_scaled_rungs) &&
                   scaled->at_least);
        // Issue #952: both tiers threshold the GPU time rows at most; the
        // steady log carries no gpu_us, so the rows stay unmeasured.
        SX_REQUIRE(gpu_mean->has_target && Near(gpu_mean->target, budget.gpu_time_mean_ms) &&
                   !gpu_mean->at_least);
        SX_REQUIRE(gpu_p95->has_target && Near(gpu_p95->target, budget.gpu_time_p95_ms) &&
                   !gpu_p95->at_least);
        SX_REQUIRE(!gpu_mean->measured && Contains(gpu_mean->note, "gpu_us"));
        SX_REQUIRE(!gpu_p95->measured && Contains(gpu_p95->note, "gpu_us"));
        // The 10 ms periods and 100 fps settle the measured rows as met, and
        // the tier leaves the memory and copy rows unthresholded.
        SX_REQUIRE(mean->measured && mean->target_met);
        SX_REQUIRE(p95->measured && p95->target_met);
        SX_REQUIRE(p99->measured && p99->target_met);
        SX_REQUIRE(rendered->measured && rendered->target_met);
        SX_REQUIRE(presented->measured && presented->target_met);
        SX_REQUIRE(!FindMetric(verdict, Stage4Metric::BytesCopiedPerFrame)->has_target);
        SX_REQUIRE(!FindMetric(verdict, Stage4Metric::PeakRssBytes)->has_target);
        SX_REQUIRE(!FindMetric(verdict, Stage4Metric::PeakCommitBytes)->has_target);
        // The ladder rows have no reading, so the measured gate fails and the
        // targets gate cannot be met either.
        SX_REQUIRE(!rungs->measured && !scaled->measured);
        SX_REQUIRE(!verdict.measured_per_title);
        SX_REQUIRE(!verdict.targets_met);
        SX_REQUIRE(!Stage4Passed(verdict));
    }
    // The two tiers differ as documented: the 30 fps mean ceiling is twice the
    // 60 fps one.
    SX_REQUIRE(Near(Stage4TierBudgetFor(Stage4BudgetTier::Fps30).frame_time_mean_ms,
                    1000.0 / 30.0));
    SX_REQUIRE(Near(Stage4TierBudgetFor(Stage4BudgetTier::Fps60).frame_time_mean_ms,
                    1000.0 / 60.0));
}

void TestReportIsDeterministicAndCarriesTheSource() {
    const std::vector<FrameLogSample> samples = SteadyLog(60, 10000);
    const Stage4Targets targets = DefaultStage4Targets("deterministic-title");
    const TitleMeasurement first =
        Stage4ReportFromFrameLog(samples, "deterministic-title", targets, false);
    const TitleMeasurement second =
        Stage4ReportFromFrameLog(samples, "deterministic-title", targets, false);
    std::string first_json;
    std::string second_json;
    SX_REQUIRE(WriteTitleJson(first, first_json).ok());
    SX_REQUIRE(WriteTitleJson(second, second_json).ok());
    SX_REQUIRE(first_json == second_json);
    std::string first_text;
    std::string second_text;
    SX_REQUIRE(WriteTitleText(first, first_text).ok());
    SX_REQUIRE(WriteTitleText(second, second_text).ok());
    SX_REQUIRE(first_text == second_text);

    // The JSON carries the source beside the cache mode, so a stored report
    // says where its numbers came from.
    SX_REQUIRE(Contains(first_json, "\"source\": \"frame_log\""));
    const size_t cache_mode = first_json.find("\"cache_mode\": \"\"");
    const size_t source = first_json.find("\"source\": \"frame_log\"");
    SX_REQUIRE(cache_mode != std::string::npos);
    SX_REQUIRE(source != std::string::npos && source > cache_mode);
    // Every metric in section 6.1 order, with the unmeasured ones naming none of
    // their values.
    SX_REQUIRE(Contains(first_json, "\"metric\": \"frame_time_mean_ms\""));
    SX_REQUIRE(Contains(first_json, "\"metric\": \"bytes_copied_per_frame\""));
    SX_REQUIRE(Contains(first_json, "\"metric\": \"ladder_scaled_rungs\""));
    SX_REQUIRE(Contains(first_json, "\"metric\": \"gpu_time_mean_ms\""));
    SX_REQUIRE(Contains(first_json, "\"metric\": \"gpu_time_p95_ms\""));
    SX_REQUIRE(Contains(first_json, "\"measured_per_title\": false"));
    SX_REQUIRE(Contains(first_json, "\"note\": \"adapter 'frame log': the frame log records no copy traffic\""));
    SX_REQUIRE(Contains(first_text, "source"));
    SX_REQUIRE(Contains(first_text, "frame_log"));
    SX_REQUIRE(Contains(first_text, "stage 4 measurement targets"));
    SX_REQUIRE(Contains(first_text, "verdict: FAIL"));
}

void TestCliWritesJsonAndReadableForm() {
    const std::string log_path = BuildPath("frame-log-report-fixture.log");
    WriteFile(log_path, LogText("blackwall-frame-log v2", SteadyLog(100, 10000)));

    // Default run: no title id is required and the measured-per-title gate
    // fails on the rows a frame log cannot carry, which is exit 2.
    const std::string exe = ToolPath();
    SX_REQUIRE(RunTool(exe, {"--from-frame-log", log_path}) == 2);
    std::string readable;
    RunToolCapture(exe, {"--from-frame-log", log_path}, &readable);
    SX_REQUIRE(Contains(readable, "blackwall bench: frame-log"));
    SX_REQUIRE(Contains(readable, "frame_log"));
    SX_REQUIRE(Contains(readable, "stage 4 measurement targets"));
    SX_REQUIRE(Contains(readable, "verdict: FAIL"));
    SX_REQUIRE(Contains(readable, "bytes_copied_per_frame"));
    SX_REQUIRE(Contains(readable, "peak_rss_bytes"));
    SX_REQUIRE(Contains(readable, "ladder_rungs"));

    // A title id, the JSON form and a tier: the same verdict, the tier named in
    // the report.
    const std::string json_path = BuildPath("frame-log-report-cli.json");
    SX_REQUIRE(RunTool(exe, {"--from-frame-log", log_path, "--title", "cli-title", "--json",
                             json_path, "--budget-tier", "60fps"}) == 2);
    const std::string json = ReadFile(json_path);
    SX_REQUIRE(Contains(json, "\"title_id\": \"cli-title\""));
    SX_REQUIRE(Contains(json, "\"source\": \"frame_log\""));
    SX_REQUIRE(Contains(json, "\"budget_tier\": \"60fps\""));
    SX_REQUIRE(Contains(json, "\"profile\": \"cli-title\""));
    SX_REQUIRE(Contains(json, "\"metric\": \"frame_time_mean_ms\""));
    SX_REQUIRE(Contains(json, "\"measured_per_title\": false"));
    SX_REQUIRE(Contains(json, "\"measured\": false"));
    // The steady fixture's frame-time row carries 10 ms throughout, not the
    // zeros an unassigned field leaves (review B1).
    SX_REQUIRE(Contains(json, "\"min_ms\": 10.000"));
    SX_REQUIRE(Contains(json, "\"max_ms\": 10.000"));
    SX_REQUIRE(Contains(json, "\"p50_ms\": 10.000"));
    SX_REQUIRE(Contains(json, "\"stddev_ms\": 0.000"));
    const std::vector<std::string> readable_row = ReadableFrameTimeRow(readable);
    SX_REQUIRE(readable_row.size() == 9);
    SX_REQUIRE(readable_row[3] == "10.000" && readable_row[4] == "10.000" &&
               readable_row[5] == "10.000");
    std::string titled;
    RunToolCapture(exe, {"--from-frame-log", log_path, "--title", "cli-title"}, &titled);
    SX_REQUIRE(Contains(titled, "blackwall bench: cli-title"));
    std::remove(json_path.c_str());

    // --no-stage4 skips the verdict and its gate: the report form is written
    // and the run exits 0.
    const std::string no_stage4_json = BuildPath("frame-log-report-no-stage4.json");
    SX_REQUIRE(RunTool(exe, {"--from-frame-log", log_path, "--no-stage4", "--json",
                             no_stage4_json}) == 0);
    const std::string plain = ReadFile(no_stage4_json);
    SX_REQUIRE(!Contains(plain, "\"stage4\""));
    SX_REQUIRE(Contains(plain, "\"source\": \"frame_log\""));
    std::string plain_text;
    RunToolCapture(exe, {"--from-frame-log", log_path, "--no-stage4"}, &plain_text);
    SX_REQUIRE(!Contains(plain_text, "stage 4 measurement targets"));
    std::remove(no_stage4_json.c_str());

    // Two runs over the same log write identical reports.
    const std::string first_json = BuildPath("frame-log-report-run1.json");
    const std::string second_json = BuildPath("frame-log-report-run2.json");
    SX_REQUIRE(RunTool(exe, {"--from-frame-log", log_path, "--json", first_json}) == 2);
    SX_REQUIRE(RunTool(exe, {"--from-frame-log", log_path, "--json", second_json}) == 2);
    SX_REQUIRE(ReadFile(first_json) == ReadFile(second_json));
    std::remove(first_json.c_str());
    std::remove(second_json.c_str());

    // A log that is missing or malformed is a read failure: exit 1.
    SX_REQUIRE(RunTool(exe, {"--from-frame-log", BuildPath("frame-log-does-not-exist.log")}) == 1);
    const std::string bad_path = BuildPath("frame-log-report-bad.log");
    WriteFile(bad_path, "blackwall-frame-log v9\nframe=0 cpu_us=1 gpu_wait_us=0\n");
    SX_REQUIRE(RunTool(exe, {"--from-frame-log", bad_path}) == 1);
    std::remove(bad_path.c_str());
    // A flag with no value is a usage failure, also exit 1, and so is an empty
    // path: the flag was given, so the run must not fall through to the
    // synthetic workload.
    SX_REQUIRE(RunTool(exe, {"--from-frame-log"}) == 1);
    SX_REQUIRE(RunTool(exe, {"--from-frame-log", ""}) == 1);

    std::remove(log_path.c_str());
}

}  // namespace

int main() {
    TestSteadyLogYieldsHandComputedNumbers();
    TestVariablePeriodsPercentilesAndRates();
    TestFrameTimeDetailRowThroughBothWriters();
    TestGapAndDroppedRecordStillCount();
    TestTruncatedV1AndV2RecomputeStatistics();
    TestGpuUsOptionalMeasuredField();
    TestMissingMetricsReportUnmeasuredAndFailTheGate();
    TestBothTiersCarryDocumentedThresholds();
    TestReportIsDeterministicAndCarriesTheSource();
    TestCliWritesJsonAndReadableForm();
    std::printf("test_frame_log_report: all checks passed\n");
    return 0;
}
