// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #618 - producing the playability run evidence record
// (`blackwall.playability.evidence/1`) the verifier of issue #562 reads.
//
// The verifier (`blackwall::bench::VerifyPlayabilityEvidence`,
// include/blackwall/bench/playability.h) judges one record against the Stage 4
// pass bar. This module writes that record from two sources:
//
//   * `RunEvidenceAccumulator`: the live measurements a run takes as it goes.
//     The present pacer feeds it one record per closed frame on its own clock
//     (a sliding presented-fps window over the last 60 s by default, first-frame
//     timing), and the runner's memory telemetry is sampled on a timer for the
//     peak private commit and working set. Its sample buffer is bounded, so a
//     long run keeps no more than `kRunEvidenceMaxWindowSamples` timestamps.
//   * `BuildRunEvidenceRecordFromDirectory`: the offline builder over a run
//     evidence directory holding the artifacts a run wrote (the boot report
//     under `blackwall.boot-report/1`, the frame log, the audio and video sync
//     evidence, the input evidence and the memory measurement). A missing or
//     malformed artifact is refused with its file name and the criterion it
//     feeds; no field is zero-filled or invented.
//
// Both paths emit the one record document through `RunEvidenceRecordJson`, so
// the format is stated once. The record carries the runner's own measurements
// and generic identifiers only: no title name beyond the title id the schema
// requires, no path and no address.
//
// The live writer is behind `BLACKWALL_EVIDENCE_OUT` (path, off by default;
// PR class B: with the switch unset no session exists and every path a run
// took before is unchanged). It is armed by `blackwall boot --evidence-out
// PATH`, which also publishes the tier (`BLACKWALL_EVIDENCE_TIER`) and the
// optional memory budget (`BLACKWALL_EVIDENCE_MEMORY_BUDGET_BYTES`). The
// offline builder is the `blackwall run-evidence` verb.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "blackwall/bench/playability.h"
#include "blackwall/runtime/memory_telemetry.h"

namespace blackwall {

// Schema tags the writer emits and checks.
inline constexpr const char* kRunEvidenceSchema = "blackwall.playability.evidence/1";
inline constexpr const char* kRunEvidenceBootReportSchema = "blackwall.boot-report/1";
inline constexpr const char* kRunEvidenceAvSyncSchema = "blackwall.av-sync.evidence/1";
inline constexpr const char* kRunEvidenceInputSchema = "blackwall.input-evidence/1";
inline constexpr const char* kRunEvidenceMemorySchema = "blackwall.run-memory/1";
inline constexpr const char* kRunEvidenceDirectorySchema = "blackwall.run-evidence-dir/1";

// The switches the live writer reads. `BLACKWALL_TITLE_ID` is the existing
// title id switch the runner already publishes from the package.
inline constexpr char kRunEvidenceOutSwitchName[] = "BLACKWALL_EVIDENCE_OUT";
inline constexpr char kRunEvidenceTierSwitchName[] = "BLACKWALL_EVIDENCE_TIER";
inline constexpr char kRunEvidenceBudgetSwitchName[] = "BLACKWALL_EVIDENCE_MEMORY_BUDGET_BYTES";
inline constexpr char kRunEvidenceTitleIdSwitchName[] = "BLACKWALL_TITLE_ID";

// The artifact names inside one run evidence directory (section 10.3 of
// docs/TITLE_BRINGUP.md).
inline constexpr char kRunEvidenceRunFile[] = "run.json";
inline constexpr char kRunEvidenceBootReportFile[] = "boot-report.json";
inline constexpr char kRunEvidenceFrameLogFile[] = "frame-log.txt";
inline constexpr char kRunEvidenceAvSyncFile[] = "av-sync.json";
inline constexpr char kRunEvidenceInputFile[] = "input.json";
inline constexpr char kRunEvidenceMemoryFile[] = "memory.json";

// The sustained window the accumulator holds, and the cap that bounds its
// sample buffer: 16,384 timestamps covers 60 s at 273 presented frames per
// second, and a faster run keeps the newest samples inside the window.
inline constexpr double kRunEvidenceWindowSeconds =
    bench::kPlayabilitySustainedWindowSeconds;
inline constexpr size_t kRunEvidenceMaxWindowSamples = 16384;

// The shortest gap between two host memory samples taken on the frame path.
inline constexpr int64_t kRunEvidenceMemorySampleIntervalUs = 100000;

struct RunEvidenceConfig {
    std::string title_id;
    bench::PlayabilityTier tier = bench::PlayabilityTier::k60Fps;
    double window_seconds = kRunEvidenceWindowSeconds;
    // 0 leaves `memory.budget_bytes` out of the record rather than inventing one.
    uint64_t memory_budget_bytes = 0;
    size_t max_window_samples = kRunEvidenceMaxWindowSamples;
};

// The sliding presented-fps window, as the sustained criterion reads it.
struct RunEvidenceWindow {
    double presented_fps = 0.0;
    double seconds = 0.0;
    // The number of presented-frame timestamps held in the window.
    uint64_t frames = 0;
};

// The record document's members. A member whose `has_*` flag is false, or
// whose JSON text is empty, is not emitted: a measurement a run did not take
// stays missing instead of being filled with a zero.
struct RunEvidenceRecord {
    std::string title_id;
    bench::PlayabilityTier tier = bench::PlayabilityTier::k60Fps;

    bool boot_has_exit_class = false;
    std::string boot_exit_class;
    bool boot_has_frames_presented = false;
    uint64_t boot_frames_presented = 0;
    bool boot_has_device_lost = false;
    bool boot_device_lost = false;
    // Empty means no fault was recorded and the document states `null`.
    std::string boot_fault;

    double presented_fps = 0.0;
    double sustained_seconds = 0.0;

    bool input_present = false;
    std::string input_json;
    bool audio_present = false;
    std::string audio_json;

    bool memory_measured = false;
    bool has_peak_commit = false;
    uint64_t peak_commit_bytes = 0;
    bool has_budget = false;
    uint64_t budget_bytes = 0;
};

// The record as one `blackwall.playability.evidence/1` JSON document, without
// a trailing newline. Deterministic: the same record always formats to the
// same bytes.
std::string RunEvidenceRecordJson(const RunEvidenceRecord& record);

// The live accumulator. One instance belongs to one run.
class RunEvidenceAccumulator {
public:
    explicit RunEvidenceAccumulator(RunEvidenceConfig config = RunEvidenceConfig{});

    // Memory: the peak private commit and working set are the maxima over
    // every sample taken, so the peak is monotone and never below a sample.
    void SampleMemory(const MemoryTelemetry& telemetry);
    void SampleMemoryBytes(uint64_t working_set_bytes, uint64_t private_commit_bytes);

    // One frame the present pacer closed, with its timestamp on the pacer's
    // own clock. A refused present is counted and leaves the window alone.
    void RecordPacerFrame(int64_t timestamp_us, bool presented);
    // The start of the run on the same clock, for the first-frame timing.
    void MarkRunStart(int64_t timestamp_us);

    void SetExitClass(std::string exit_class);
    void SetDeviceLost(bool device_lost);
    void SetFault(std::string fault);
    void SetInputPresent(bool present);
    // A whole `blackwall.input-evidence/1` document, passed through as the
    // record's `input` member when the caller has one.
    void SetInputEvidenceJson(std::string json);
    void SetAudioPresent(bool present);
    // A whole `blackwall.av-sync.evidence/1` document, passed through as the
    // record's `audio` member.
    void SetAudioEvidenceJson(std::string json);
    void SetMemoryBudgetBytes(uint64_t bytes);

    const RunEvidenceConfig& config() const noexcept { return config_; }
    uint64_t frames_presented() const noexcept { return frames_presented_; }
    uint64_t frames_refused() const noexcept { return frames_refused_; }
    uint64_t memory_samples() const noexcept { return memory_samples_; }
    bool memory_measured() const noexcept { return memory_measured_; }
    uint64_t peak_private_commit_bytes() const noexcept { return peak_private_commit_bytes_; }
    uint64_t peak_working_set_bytes() const noexcept { return peak_working_set_bytes_; }
    size_t window_sample_count() const noexcept { return window_.size(); }
    bool first_frame_seen() const noexcept { return first_frame_seen_; }
    // Milliseconds from the run start to the first presented frame; 0 when
    // either has not happened.
    double first_frame_ms() const noexcept;

    // The presented-frame rate over the last `window_seconds` of the run.
    RunEvidenceWindow SustainedWindow() const;

    // The record the observations taken so far fill.
    RunEvidenceRecord BuildRecord() const;
    std::string RecordJson() const;

private:
    RunEvidenceConfig config_;
    std::deque<int64_t> window_;
    uint64_t frames_presented_ = 0;
    uint64_t frames_refused_ = 0;
    bool run_started_ = false;
    int64_t run_start_us_ = 0;
    bool first_frame_seen_ = false;
    int64_t first_frame_us_ = 0;
    uint64_t memory_samples_ = 0;
    bool memory_measured_ = false;
    uint64_t peak_private_commit_bytes_ = 0;
    uint64_t peak_working_set_bytes_ = 0;
    std::string exit_class_;
    bool device_lost_ = false;
    std::string fault_;
    bool input_present_ = false;
    std::string input_json_;
    bool audio_present_ = false;
    std::string audio_json_;
};

// The process-wide live writer the present pacer feeds. `FromEnvironment`
// answers nullptr while `BLACKWALL_EVIDENCE_OUT` is unset, so a run that did
// not ask for a record pays one cached pointer check per frame and writes
// nothing. With the switch armed, `OnPresent` records each closed frame and
// samples host memory telemetry on the 100 ms timer, and `Finish` (also the
// destructor) writes the record and logs one summary line.
class RunEvidenceSession {
public:
    RunEvidenceSession(RunEvidenceConfig config, std::string output_path);
    ~RunEvidenceSession();
    RunEvidenceSession(const RunEvidenceSession&) = delete;
    RunEvidenceSession& operator=(const RunEvidenceSession&) = delete;

    // The process-wide session, or nullptr when the switch is off, the title
    // id is unset or the tier id is unknown. The answer is cached.
    static RunEvidenceSession* FromEnvironment();

    // One frame the pacer closed on its clock. The first call starts the run's
    // clock for the first-frame timing.
    void OnPresent(int64_t timestamp_us, bool presented);
    // Samples host memory telemetry when at least
    // `kRunEvidenceMemorySampleIntervalUs` passed since the previous sample.
    void SampleMemoryIfDue(int64_t timestamp_us);

    // Takes a final memory sample, writes the record and logs one summary
    // line. Idempotent; answers whether the record reached the file.
    bool Finish();

    const RunEvidenceAccumulator& accumulator() const noexcept { return accumulator_; }
    const std::string& output_path() const noexcept { return output_path_; }

private:
    RunEvidenceAccumulator accumulator_;
    std::string output_path_;
    bool finished_ = false;
    bool wrote_ = false;
    bool sampled_once_ = false;
    int64_t last_memory_sample_us_ = 0;
};

// One build over a run evidence directory.
struct RunEvidenceBuildResult {
    bool ok = false;
    // Why the directory was refused: the artifact's file name and the
    // criterion it feeds, or the field that was missing or malformed.
    std::string error;
    // The `blackwall.playability.evidence/1` document, without a newline.
    std::string record_json;
    std::string title_id;
};

// Reads the run evidence directory at `directory` and builds the record the
// verifier reads at `tier`. Every artifact is required; the boot report, the
// audio document, the input document, the memory measurement and the run
// manifest are field-checked and never invented.
RunEvidenceBuildResult BuildRunEvidenceRecordFromDirectory(const std::string& directory,
                                                           bench::PlayabilityTier tier);

// The CLI behind `blackwall run-evidence <dir> --tier 30fps|60fps --out PATH
// [--json]`. Writes the summary line (and the record with `--json`) to `out`,
// errors to `err`, and answers the process exit code: 0 written, 1 usage,
// 2 missing or invalid input, 3 the output file could not be written.
int RunRunEvidenceCli(int argc, char** argv, std::string* out, std::string* err);

}  // namespace blackwall
