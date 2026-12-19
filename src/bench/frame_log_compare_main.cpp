// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// `blackwall_frame_log_compare` - the offline comparison of two versioned frame
// logs (docs/FRAME_LOG.md, issues #529, #568, #589, #645, #757 and #855).
//
// It reads a baseline log and a candidate log, prints the frame-time median,
// p95 and p99 of each, the frame-period statistics (mean, p95, p99, 1 percent
// low, max and hitch count), the optional GPU duration (#757: mean, p95 and max
// of `gpu_us`, its own delta, never folded into the frame period), the
// bottleneck verdict (#645: the recorded one
// when the log carries it, else recomputed from the records), the timed-out
// frame count, the pacing-miss count and the synthetic timing windows where
// the candidate's frame time differs from the baseline by more than the
// threshold, and exits non-zero when a requested threshold is exceeded. Logs whose optional session metadata comment
// line (#589) names a different build, adapter, resolution or switch set exit 3
// unless `--allow-mismatch` is passed. Deterministic and offline: no title, no
// device, no clock and no host API, so two runs over the same files agree.

#define _CRT_SECURE_NO_WARNINGS

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "blackwall/runtime/frame_log.h"

namespace {

void PrintUsage() {
    std::printf(
        "usage: blackwall_frame_log_compare --baseline PATH --candidate PATH [options]\n"
        "\n"
        "  --window-threshold-us N   frame-time delta that opens a timing window (default 2000)\n"
        "  --max-median-delta-us N   fail when the candidate median exceeds the baseline by more\n"
        "  --max-p95-delta-us N      fail when the candidate p95 exceeds the baseline by more\n"
        "  --max-windows N           fail when more than N timing windows are found\n"
        "  --hitch-threshold-us N    frame period above which a frame counts as a hitch (default 50000)\n"
        "  --max-period-p95-delta-us N  fail when the candidate frame-period p95 exceeds the baseline by more\n"
        "  --max-period-low1-delta-us N  fail when the candidate frame-period 1 percent low exceeds the baseline by more\n"
        "  --max-hitch-delta N       fail when the candidate hitch count exceeds the baseline by more than N\n"
        "                            (a negative delta budget is accepted; it fails on any regression)\n"
        "  --max-gpu-p95-delta-us N  fail when the candidate GPU p95 exceeds the baseline by more\n"
        "                            (both logs need gpu_us records; otherwise the row is not compared)\n"
        "  --gpu-hitch-threshold-us N  gpu_us above which a frame counts as a GPU hitch\n"
        "  --json PATH               also write the report as JSON (\"-\" for stdout)\n"
        "  --quiet                   print only the threshold verdict\n"
        "  --allow-mismatch          proceed even when baseline and candidate session\n"
        "                            metadata (build, adapter, resolution, switches) differ\n"
        "\n"
        "Exit status: 0 no threshold exceeded, 1 a threshold was exceeded, 2 usage or read\n"
        "error, 3 incompatible session metadata unless --allow-mismatch.\n");
}

bool ParseInt(const char* text, int64_t* out) {
    if (!text || !text[0]) return false;
    char* end = nullptr;
    const long long value = std::strtoll(text, &end, 10);
    if (end == text || *end != '\0') return false;
    *out = static_cast<int64_t>(value);
    return true;
}

struct Options {
    std::string baseline_path;
    std::string candidate_path;
    std::string json_path;
    bool quiet = false;
    bool help = false;
    bool allow_mismatch = false;
    blackwall::FrameLogComparisonOptions comparison{};
};

bool ParseOptions(int argc, char** argv, Options* options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto next = [&](const char** value) {
            if (i + 1 >= argc) return false;
            *value = argv[++i];
            return true;
        };
        const char* value = nullptr;
        int64_t number = 0;
        if (arg == "--baseline" && next(&value)) {
            options->baseline_path = value;
        } else if (arg == "--candidate" && next(&value)) {
            options->candidate_path = value;
        } else if (arg == "--json" && next(&value)) {
            options->json_path = value;
        } else if (arg == "--quiet") {
            options->quiet = true;
        } else if (arg == "--window-threshold-us" && next(&value) && ParseInt(value, &number)) {
            options->comparison.window_threshold_us = number;
        } else if (arg == "--max-median-delta-us" && next(&value) && ParseInt(value, &number)) {
            options->comparison.check_median = true;
            options->comparison.max_median_delta_us = number;
        } else if (arg == "--max-p95-delta-us" && next(&value) && ParseInt(value, &number)) {
            options->comparison.check_p95 = true;
            options->comparison.max_p95_delta_us = number;
        } else if (arg == "--max-windows" && next(&value) && ParseInt(value, &number) && number >= 0) {
            options->comparison.check_windows = true;
            options->comparison.max_windows = static_cast<size_t>(number);
        } else if (arg == "--hitch-threshold-us" && next(&value) && ParseInt(value, &number) &&
                   number >= 0) {
            options->comparison.hitch_threshold_us = static_cast<uint64_t>(number);
        } else if (arg == "--max-period-p95-delta-us" && next(&value) && ParseInt(value, &number)) {
            options->comparison.check_period_p95 = true;
            options->comparison.max_period_p95_delta_us = number;
        } else if (arg == "--max-period-low1-delta-us" && next(&value) && ParseInt(value, &number)) {
            options->comparison.check_period_low1 = true;
            options->comparison.max_period_low1_delta_us = number;
        } else if (arg == "--max-hitch-delta" && next(&value) && ParseInt(value, &number) &&
                   number >= 0) {
            options->comparison.check_hitch_delta = true;
            options->comparison.max_hitch_delta = number;
        } else if (arg == "--max-gpu-p95-delta-us" && next(&value) && ParseInt(value, &number)) {
            options->comparison.check_gpu_p95 = true;
            options->comparison.max_gpu_p95_delta_us = number;
        } else if (arg == "--gpu-hitch-threshold-us" && next(&value) && ParseInt(value, &number) &&
                   number >= 0) {
            options->comparison.gpu_hitch_threshold_us = static_cast<uint64_t>(number);
        } else if (arg == "--allow-mismatch") {
            options->allow_mismatch = true;
        } else if (arg == "--help" || arg == "-h") {
            options->help = true;
            return true;
        } else {
            std::fprintf(stderr, "blackwall_frame_log_compare: bad argument '%s'\n", arg.c_str());
            return false;
        }
    }
    if (options->baseline_path.empty() || options->candidate_path.empty()) {
        std::fprintf(stderr, "blackwall_frame_log_compare: --baseline and --candidate are required\n");
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    if (!ParseOptions(argc, argv, &options)) {
        PrintUsage();
        return 2;
    }
    if (options.help) {
        PrintUsage();
        return 0;
    }
    blackwall::FrameLogSessionMetadata baseline_metadata;
    blackwall::FrameLogSessionMetadata candidate_metadata;
    blackwall::FrameLogSessionSummary baseline_summary;
    blackwall::FrameLogSessionSummary candidate_summary;
    blackwall::BottleneckVerdict baseline_verdict;
    blackwall::BottleneckVerdict candidate_verdict;
    std::vector<blackwall::FrameLogSample> baseline;
    std::vector<blackwall::FrameLogSample> candidate;
    std::string error;
    if (!blackwall::ReadFrameLogFile(options.baseline_path, &baseline, &baseline_summary,
                                     &baseline_metadata, &baseline_verdict, &error)) {
        std::fprintf(stderr, "blackwall_frame_log_compare: baseline: %s\n", error.c_str());
        return 2;
    }
    if (!blackwall::ReadFrameLogFile(options.candidate_path, &candidate, &candidate_summary,
                                     &candidate_metadata, &candidate_verdict, &error)) {
        std::fprintf(stderr, "blackwall_frame_log_compare: candidate: %s\n", error.c_str());
        return 2;
    }

    const std::vector<blackwall::FrameLogSessionMismatch> mismatches =
        blackwall::CompareFrameLogSessionMetadata(baseline_metadata, candidate_metadata);
    const bool incompatible = !mismatches.empty();
    if (incompatible && !options.allow_mismatch) {
        if (!options.quiet) {
            for (const blackwall::FrameLogSessionMismatch& mismatch : mismatches) {
                std::fprintf(stderr,
                             "blackwall_frame_log_compare: session mismatch on %s: baseline '%s', "
                             "candidate '%s'\n",
                             mismatch.field.c_str(), mismatch.baseline_value.c_str(),
                             mismatch.candidate_value.c_str());
            }
        }
        return 3;
    }

    blackwall::FrameLogComparison comparison =
        blackwall::CompareFrameLogs(baseline, candidate, options.comparison);
    // A log that carries its own verdict record reports that verdict; an older
    // log without the line keeps the verdict recomputed from its records.
    if (baseline_verdict.present) comparison.baseline_verdict = baseline_verdict;
    if (candidate_verdict.present) comparison.candidate_verdict = candidate_verdict;
    const bool json_to_stdout = options.json_path == "-";
    // `--json -` is a JSON-only stdout stream: the text report, or the quiet
    // verdict lines, is not mixed into it. The exit status still states the
    // threshold verdict.
    if (!json_to_stdout) {
        const std::string report =
            blackwall::FormatFrameLogComparison(comparison, options.comparison);
        if (options.quiet) {
            for (const std::string& violation : comparison.violations) {
                std::printf("threshold exceeded: %s\n", violation.c_str());
            }
        } else {
            std::fwrite(report.data(), 1, report.size(), stdout);
        }
    }
    if (!options.json_path.empty()) {
        const std::string json =
            blackwall::FormatFrameLogComparisonJson(comparison, options.comparison);
        if (json_to_stdout) {
            if (std::fwrite(json.data(), 1, json.size(), stdout) != json.size()) {
                std::fprintf(stderr, "blackwall_frame_log_compare: cannot write JSON to stdout\n");
                return 2;
            }
        } else {
            std::FILE* file = std::fopen(options.json_path.c_str(), "wb");
            if (!file) {
                std::fprintf(stderr, "blackwall_frame_log_compare: cannot write '%s'\n",
                             options.json_path.c_str());
                return 2;
            }
            const bool wrote = std::fwrite(json.data(), 1, json.size(), file) == json.size();
            const bool closed = std::fclose(file) == 0;
            if (!wrote || !closed) {
                std::fprintf(stderr, "blackwall_frame_log_compare: cannot write '%s'\n",
                             options.json_path.c_str());
                return 2;
            }
        }
    }
    return comparison.ThresholdsExceeded() ? 1 : 0;
}
