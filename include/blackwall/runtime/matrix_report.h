// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #424: the automated A/B subsystem isolation matrix (`blackwall matrix`).
//
// One bounded headless boot per safe isolation toggle, all with the same
// package, frame budget and timeout. The planning, the per-run aggregation and
// the diffing are pure: they read a configuration, an outcome and the child's
// log text, and touch no device, no window and no guest. The process boundary
// lives in `matrix_command.cpp`, which runs the children and calls this module;
// a test feeds recorded log blocks and asserts the table and the diff without
// starting anything. Nothing here names a title, a package, a capture or a
// guest offset: the addresses come from the lines the runner itself wrote.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "blackwall/runtime/bounded_boot.h"

namespace blackwall::matrix {

// What one matrix run asked for. The caller fills it from the command line.
struct MatrixOptions {
    std::string package;
    std::string output_dir;
    // Every configuration gets the same bounded boot.
    unsigned timeout_seconds = 120;
    unsigned sample_interval_ms = 1000;
    unsigned frames = 1;
    // Issue #769: launch flags forwarded to every configuration's bounded
    // boot. All unset by default, so a run without them is unchanged.
    bool safe_mode = false;
    std::string profile_path;
    std::string package_drive;
};

// One configuration of the matrix: the baseline, or exactly one isolation
// toggle on top of the baseline boot.
struct MatrixConfig {
    std::string id;      // stable name used in the table and JSON
    std::string toggle;  // the flag or environment assignment, "(none)" for baseline
    bool prefer_warp = false;
    bool vulkan = false;
    std::vector<std::pair<std::string, std::string>> env;  // child-only overrides
};

// The fixed plan, baseline first: the host adapter with no toggle, then WARP,
// Vulkan, and the three environment switches the runner already answers.
std::vector<MatrixConfig> PlanMatrixConfigs();

// The planned configurations with `ids` selected, in plan order. An empty
// `ids` selects every configuration. Answers false and leaves `out` empty when
// an id is not in the plan.
bool SelectMatrixConfigs(const std::vector<std::string>& ids,
                         std::vector<MatrixConfig>* out);

// Issue #848: the path one configuration's bounded boot writes its
// `blackwall.boot-report/1` document to, inside the run's artifact directory
// (`<output_dir>/<config.id>/boot-report.json`). Empty when the options named
// no artifact directory, so the boot arguments stay unchanged.
std::string MatrixBootReportPath(const MatrixOptions& options,
                                 const MatrixConfig& config);

// The boot arguments after the executable for one configuration, sharing the
// diagnose command's bounded headless boot flags. Issue #848: a named artifact
// directory appends `--report <path>`; without one the list is unchanged.
std::vector<std::string> BuildMatrixBootArgs(const MatrixOptions& options,
                                             const MatrixConfig& config);

// One configuration's result, aggregated from its bounded boot and the log the
// child wrote.
struct MatrixRunResult {
    MatrixConfig config;
    runtime::BoundedBootOutcome boot;
    // "not-started", "clean", "fault", "timeout" or "exit-nonzero".
    std::string failure_kind;
    std::string fault_name;   // e.g. "ACCESS_VIOLATION", empty without a fault
    std::string fault_code;   // e.g. "0xc0000005", empty without a fault
    std::string fault_rva;    // guest RVA of the terminating fault, empty when none
    std::string trap_rva;     // guest RVA of the last skipped assertion trap, empty when none
    uint64_t frames_rendered = 0;  // highest present index the child's trace printed
    std::string verdict;      // one line, stated from the evidence
};

// Builds one configuration's result. Pure: the diagnose aggregation supplies
// the fault and the RVA extraction; this module reads the present and trap
// lines only.
MatrixRunResult BuildMatrixRunResult(const MatrixConfig& config,
                                     const MatrixOptions& options,
                                     const runtime::BoundedBootOutcome& boot,
                                     const std::string& log_text);

// How one configuration differs from the baseline. `changed_fields` names the
// failure-mode fields that differ (failure_kind, timed_out, exit_code,
// fault_code, fault_rva, trap_rva); `frames_delta` and `changes_progress`
// record the rendered-frame difference separately, because getting further
// before the same fault is progress and not a different failure mode.
struct MatrixDiff {
    std::string id;
    std::string toggle;
    bool changes_failure_mode = false;
    std::vector<std::string> changed_fields;
    bool changes_progress = false;
    int64_t frames_delta = 0;
    std::string summary;  // one line
};

// Diffs every result against the baseline (the `baseline` config when present,
// otherwise the first result). The baseline's own row carries no change.
std::vector<MatrixDiff> DiffMatrixResults(const std::vector<MatrixRunResult>& results);

// The comparison as one JSON document (no trailing newline).
std::string FormatMatrixJson(const MatrixOptions& options,
                             const std::vector<MatrixRunResult>& results,
                             const std::vector<MatrixDiff>& diffs);

// The comparison as a text table and a verdict line (no trailing newline),
// derived from the same values the JSON carries.
std::string FormatMatrixText(const MatrixOptions& options,
                             const std::vector<MatrixRunResult>& results,
                             const std::vector<MatrixDiff>& diffs);

// The id of the configuration the diffs use as their reference.
std::string BaselineId(const std::vector<MatrixRunResult>& results);

// The command: `blackwall matrix <package> [options]`. Runs one bounded boot
// per selected configuration, aggregates each, and writes `matrix.json` and
// `matrix.txt` under the artifact directory. Answers the process exit code.
// Issue #769: `--safe-mode`, `--profile PATH`, `--package-drive LETTER` and
// `--frames N` reach every configuration's bounded boot.
int RunMatrixCommand(int argc, char** argv);

}  // namespace blackwall::matrix
