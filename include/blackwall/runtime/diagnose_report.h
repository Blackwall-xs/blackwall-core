// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #422: one `blackwall diagnose <package>` command.
//
// A bring-up run already records four kinds of forensics, each behind its own
// switch and each written as text for a human reading a log: the start-up
// trace, the shim-result ring the fault tracer prints, the sync-object trace,
// and the thread sampler. This module turns one bounded run's log into one
// ranked report, JSON and Markdown, derived from the same value.
//
// The aggregation is pure: every function below reads text and value types and
// touches no device, no window and no guest. The caller owns the boot and the
// files; a test feeds recorded log blocks and asserts the ranking without
// starting anything. Nothing here names a title, a package, a capture or a
// guest offset: the ranges and classes come from the lines the runner itself
// wrote.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/runtime/bounded_boot.h"
#include "blackwall/runtime/crash_classification.h"

namespace blackwall::diagnose {

// What one diagnose run asked for. The caller fills it from the command line.
struct DiagnoseOptions {
    std::string package;
    std::string output_dir;
    // The bounded boot: the child is terminated when this elapses.
    unsigned timeout_seconds = 120;
    unsigned sample_interval_ms = 1000;
    unsigned frames = 1;
    bool prefer_warp = false;
    // Issue #769: the boot's own launch flags, passed through to the bounded
    // boot. All unset by default, so a run without them is unchanged.
    bool safe_mode = false;
    std::string profile_path;
    std::string package_drive;
    // Issue #848: the path the bounded boot writes its `blackwall.boot-report/1`
    // document to, passed as `--report <path>`. Empty means no report is
    // requested, so the boot argument list is the one it always built.
    std::string report_path;
};

// Issue #769: the launch flags the bounded boot ran with, resolved from the
// command line. Defaults mean no flag was given and the boot is unchanged.
struct BootFlags {
    bool safe_mode = false;
    std::string profile;        // title profile path, empty when unset
    std::string package_drive;  // one uppercase letter A-Z, empty when unset
    unsigned frames = 1;
};

// The bounded boot's own outcome, as the runner observed it. It is the shared
// bounded-child outcome so the diagnose and matrix commands speak the same
// value.
using BootOutcome = blackwall::runtime::BoundedBootOutcome;

// What the run left in the artifact directory: the DXIL dump the offline batch
// can judge, the refused-state dumps, and any minidump the fault path wrote.
struct ArtifactSummary {
    uint64_t dxil_modules = 0;
    uint64_t pso_states = 0;
    uint64_t minidumps = 0;
    // The text of the newest `blackwall.crash-evidence/1` record beside the
    // dumps (issue #624), empty when the run left none.
    std::string crash_evidence;
    // Issue #848: the text of the `blackwall.boot-report/1` document the
    // bounded boot wrote at the path its `--report` argument named, empty when
    // the run left none.
    std::string boot_report;
    // Issue #954: the raw text of the unclean-end marker file
    // (`BLACKWALL_UNCLEAN_END_DIR` / `blackwall-unclean-end.marker`), empty
    // when the switch is unset or the marker is missing; never fails the run.
    std::string unclean_end_marker;
};

// The newest crash evidence record the fault path wrote, folded into the
// diagnose document. `present` is true only when the text parsed as a
// `blackwall.crash-evidence/1` object; a malformed or missing record folds
// nothing and never fails the report.
// Issue #766: one entry of the evidence record's `av_trace` object, the tail
// of the AV trace ring the fault path copied: the call token (`api`), its short
// detail and the result it returned.
struct AvTraceEvidenceEntry {
    uint64_t seq = 0;
    std::string api;
    std::string detail;
    std::string result;
};

// The evidence record's `av_trace` object. `present` is true only when the
// record carried an object; an older record without the member keeps the
// diagnose output unchanged. `entries` is bounded to `kCrashEvidenceAvTraceMax`.
struct AvTraceEvidence {
    bool present = false;
    bool enabled = false;
    bool readable = true;
    uint64_t recorded = 0;
    std::vector<AvTraceEvidenceEntry> entries;
};

// The evidence record's `dred` object: the deep capture switch and whether a
// device creation asked the runtime for the capture.
struct DredEvidence {
    bool present = false;
    bool armed = false;
    bool capture_requested = false;
    bool readable = true;
    bool settings = false;
    bool settings1 = false;
    bool auto_breadcrumbs = false;
    bool page_fault = false;
    bool breadcrumb_context = false;
};

// Issue #954: the unclean-end marker the diagnose run read from
// `BLACKWALL_UNCLEAN_END_DIR`, folded into the report and into the crash
// classification input. `present` is true only when the marker existed and
// parsed as `blackwall.unclean-end/1`; `malformed` is true when the file
// existed but the reader refused it, in which case `present` stays false and
// the report emits nothing new.
struct UncleanEndInfo {
    bool present = false;
    bool malformed = false;
    uint64_t malformed_count = 0;
    std::string boot_id;
    uint64_t started_unix_ms = 0;
    bool safe_mode = false;
};

// Issue #1201: one armed runner environment switch the boot report carried.
struct DiagnoseArmedEnvSwitch {
    std::string name;
    std::string value;
};

// Issue #848: the bounded boot's own `blackwall.boot-report/1` document folded
// into the diagnose report. `state` is "parsed" when the artifact parsed,
// "missing" when the run requested a report and none was written, "malformed"
// when the reader refused the document, and empty when no report was
// requested, so an older fixture keeps the prior output shape. `present` is
// true only in the parsed state. The fields below are the ones the crash
// classifier reads from the report in preference to the log scrape.
struct BootReportInfo {
    bool present = false;
    std::string state;              // "parsed", "missing" or "malformed"
    std::string error;              // refusal reason, malformed only
    std::string exit_class;         // BootExitClassName
    std::string fault_class;        // BootFaultClassName
    std::string fault_code;         // the report's own "0x%08X" text or empty
    uint32_t fault_code_value = 0;  // the same code as a number, 0 when none
    std::string fault;              // the first fault line, empty when none
    // Issue #1208: the last boot stage mark the report carried, empty when the
    // document was written before the member existed.
    std::string last_stage;
    bool device_lost = false;
    std::string device_lost_reason;
    // Issue #834: the boot report's presented frame count and maximum-frames
    // cap stop count, set only when the document carried a non-zero value so
    // an older fixture keeps its shape.
    bool has_frames_presented = false;
    uint64_t frames_presented = 0;
    bool has_max_frames_stops = false;
    uint64_t max_frames_stops = 0;
    // Issue #1109: the memory and frame snapshot the boot report carries in
    // its additive `device_removal` object, set only when the document carried
    // one so an older fixture keeps its shape.
    bool has_device_removal = false;
    uint64_t removal_tracked_gpu_bytes = 0;
    uint64_t removal_gpu_budget_bytes = 0;
    uint64_t removal_gpu_usage_bytes = 0;
    uint64_t removal_peak_commit_bytes = 0;
    uint64_t removal_rss_bytes = 0;
    uint64_t removal_frames_presented = 0;
    uint64_t removal_in_flight_compiles = 0;
    uint64_t removal_ms_since_boot = 0;
    uint64_t removal_compiles_created = 0;
    // Issue #1223: the COM cache-record counters the boot report's removal
    // snapshot carried; all zero when the report stated none of them.
    uint64_t removal_com_created = 0;
    uint64_t removal_com_reused = 0;
    uint64_t removal_com_resident = 0;
    uint64_t removal_com_swept = 0;
    uint64_t removal_com_ceiling_refused = 0;
    // Issue #1201: the armed runner environment switches the boot report
    // carried in its additive `armed_env_switches` object, set only when the
    // document carried one so an older fixture keeps its shape.
    bool has_armed_env_switches = false;
    uint64_t armed_env_switches_count = 0;
    std::vector<DiagnoseArmedEnvSwitch> armed_env_switches;
};

// The number of `av_trace` entries a diagnose report keeps from one record.
inline constexpr size_t kCrashEvidenceAvTraceMax = 16;

struct CrashEvidenceInfo {
    bool present = false;
    std::string schema;
    std::string phase;
    std::string exception_code;
    std::string exception_name;
    std::string address_class;
    std::string module;
    std::string module_offset;
    bool dump_written = false;
    std::vector<std::string> frames;
    std::vector<std::string> switches;
    AvTraceEvidence av_trace;
    DredEvidence dred;
};

// One stub thunk that ran, keyed by `dll!symbol`, with its highest hit count.
struct StubHit {
    std::string symbol;
    uint64_t hits = 0;
};

// One class of refused state, grouped by the runner's own category and a
// reason with its volatile parts (addresses, counts) folded out, so ten
// refusals of one shape rank as one class and not as ten rows.
struct RefusalClass {
    std::string category;  // "pso-desc", "cache-record", "cache-block", "dxil"
    std::string reason;
    uint64_t count = 0;
    std::string example;  // the first raw line, so the class can be checked
};

// One sync object the run created and never signalled, with the threads the
// sampler last saw waiting on it.
struct SyncObject {
    std::string kind;    // "semaphore", "event", "thread"
    std::string handle;  // canonical 0x... form
    std::string caller;  // the guest call site the trace named
    int64_t initial = 0;
    uint64_t signals = 0;
    uint64_t waiters = 0;
};

// One group of threads whose last sampled stack is the same chain.
struct WaitGroup {
    std::string rip;
    std::string chain;  // rip -> caller, the sampled frames joined
    std::string wait_handle;
    uint32_t threads = 0;
};

// The terminating fault, as the first-chance tracer and the crash report left
// it in the log.
struct FaultInfo {
    bool present = false;
    uint32_t code = 0;
    std::string code_name;
    std::string address;
    std::string rip;
    std::string guest_rva;  // from the crash report's own guest frame, when present
    std::vector<std::string> guest_stack;
    std::vector<std::string> host_stack;
    std::string last_shim;  // the ring's newest "shim[...]" line
    std::string last_call;  // the start-up trace's last routed call
    std::string last_import;
    std::string last_import_route;
    std::string boot_trace;  // the formatted trace block, verbatim
};

// One ranked row, so a reader (or an agent) never has to compare sections by
// hand: the fault first, then the refusals that fed it, then the objects and
// threads it left behind, then the stubs that ran.
struct Finding {
    std::string kind;  // "fault", "refusal", "sync", "wait-chain", "stub", "stall", "audio", "boot-report"
    int64_t score = 0;
    std::string title;
    std::string detail;
};

struct DiagnoseReport {
    std::string package;
    // Issue #769: the launch flags the bounded boot ran with, emitted as a
    // `boot_flags` object in JSON and on the Markdown header.
    BootFlags boot_flags;
    BootOutcome boot;
    // Issue #617: the boot's exit class from the bounded outcome's exit code
    // (`clean`, `guest-fault`, ..., `stall`); a frame-stall exit names `stall`
    // and adds a ranked finding.
    std::string boot_exit_class;
    ArtifactSummary artifacts;
    // The runner's periodic pipeline-cache totals line (a snapshot every 256
    // records, not the final tally), when it printed one.
    std::string pso_cache_summary;
    // Issue #616: the host pipeline compiles the stall bound refused, counted
    // from the shim's `[Blackwall][pipeline] compile_stalled` lines. Each line
    // is one compile whose caller stopped waiting at `BLACKWALL_PIPELINE_STALL_MS`.
    uint64_t stalled_compiles = 0;
    // Issue #768: silent XAudio2 output engines the run fell back to, counted
    // from the shim's `[Blackwall][xaudio2_9] silent output fallback:` lines.
    // Every sample of such a run was discarded; a positive count adds one
    // ranked `audio` finding.
    uint64_t silent_audio_fallbacks = 0;
    FaultInfo fault;
    CrashEvidenceInfo crash_evidence;
    // Issue #848: the bounded boot's own report, folded when the run wrote one
    // and the caller named a report path; an empty state keeps the prior shape.
    BootReportInfo boot_report;
    // Issue #758: the crash evidence classified by the first-match rule table
    // over the evidence record, the boot fields and the device-lost state.
    // `matched` is false on a run that ended clean with nothing to classify,
    // where the JSON and Markdown emit nothing new.
    runtime::CrashClassification crash_classification;
    // Issue #954: the unclean-end marker the run read from
    // `BLACKWALL_UNCLEAN_END_DIR`, folded into the report and into the crash
    // classification input.
    UncleanEndInfo unclean_end;
    std::vector<RefusalClass> refusals;  // ranked, most frequent first
    std::vector<SyncObject> unreleased;  // ranked, most waiters first
    std::vector<WaitGroup> wait_groups;  // ranked, most threads first
    std::vector<StubHit> stubs;          // ranked, most hits first
    std::vector<Finding> findings;       // ranked, highest score first
    std::string verdict;                 // one line, stated from the evidence
};

// Builds the report from one run's log and the outcome the caller observed.
// Pure: no file, process or device is touched.
DiagnoseReport BuildDiagnoseReport(const std::string& log_text,
                                   const DiagnoseOptions& options,
                                   const BootOutcome& outcome,
                                   const ArtifactSummary& artifacts);

// Issue #769: appends the launch flags a bounded boot may carry (safe mode,
// title profile, package drive) to an argument list that already ends with the
// frame budget. Absent flags append nothing, so the list is unchanged.
void AppendBootLaunchFlags(bool safe_mode, const std::string& profile_path,
                           const std::string& package_drive,
                           std::vector<std::string>* args);

// Issue #769: the bounded boot's argument list (after the executable) for one
// diagnose run, including the launch flags the options set. Issue #848: a
// report path appends `--report <path>`; empty appends nothing.
std::vector<std::string> BuildDiagnoseBootArgs(const DiagnoseOptions& options);

// Issue #1200: the result of classifying a saved run directory offline. The
// boot report is required; the newest crash-evidence record, the unclean-end
// marker and the run-evidence record are optional, and an unparsable one is
// refused with its file name and the reason instead of being guessed.
struct DiagnoseOfflineResult {
    bool ok = false;
    int exit_code = 1;  // 0 ok, 1 missing or unparsable artifact, 2 empty directory
    std::string error;  // named reason, empty when ok
    DiagnoseReport report;
};

// Reads one saved run directory and classifies its crash evidence through the
// same rule table the live diagnose path calls. Device free: file reads only.
DiagnoseOfflineResult DiagnoseFromRunDirectory(const std::string& run_dir);

// The offline diagnose entry: `blackwall diagnose --from-run DIR [--out DIR]`.
// Prints the same JSON document and Markdown report the live path formats and
// optionally writes them into --out. Answers the process exit code.
int RunDiagnoseFromRunCommand(int argc, char** argv);

// The report as one JSON document (no trailing newline).
std::string FormatDiagnoseJson(const DiagnoseReport& report);

// The report as Markdown, from the same value the JSON carries (no trailing
// newline), so the two can never disagree about a rank or a count.
std::string FormatDiagnoseMarkdown(const DiagnoseReport& report);

// The command: `blackwall diagnose <package> [--timeout S] [--out DIR]
// [--warp] [--sample-ms N] [--frames N] [--safe-mode] [--profile PATH]
// [--package-drive LETTER]`. Runs the bounded headless boot with the forensics
// armed, aggregates what it left, and writes the two reports and the artifacts.
// Answers the process exit code.
int RunDiagnoseCommand(int argc, char** argv);

}  // namespace blackwall::diagnose
