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
//     timing from the first present slot the pacer opens), and the runner's
//     memory telemetry is sampled on a timer for the peak private commit and
//     working set. Memory stays bounded at any frame rate: the retained
//     timestamp buffer holds at most `kRunEvidenceMaxWindowSamples` samples and
//     the in-window frame count is carried by a fixed ring of
//     `kRunEvidenceWindowBucketUs` time buckets that counts the frames the
//     timestamp buffer evicted, so the window still spans the last 60 s above
//     the rate the timestamp buffer alone could cover.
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
// PATH`, which also publishes the tier (`BLACKWALL_EVIDENCE_TIER`), the
// optional memory budget (`BLACKWALL_EVIDENCE_MEMORY_BUDGET_BYTES`) and the
// selected adapter's dedicated VRAM
// (`BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES`, issue #582). The
// offline builder is the `blackwall run-evidence` verb.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "blackwall/bench/playability.h"
#include "blackwall/core/status.h"
#include "blackwall/gpu/d3d12_xs_vtable_map.h"
#include "blackwall/runtime/child_run_state.h"
#include "blackwall/runtime/memory_telemetry.h"
#include "blackwall/runtime/save_evidence.h"
#include "blackwall/version.hpp"

namespace blackwall {

// Schema tags the writer emits and checks.
inline constexpr const char* kRunEvidenceSchema = "blackwall.playability.evidence/1";
inline constexpr const char* kRunEvidenceBootReportSchema = "blackwall.boot-report/1";
inline constexpr const char* kRunEvidenceAvSyncSchema = "blackwall.av-sync.evidence/1";
inline constexpr const char* kRunEvidenceInputSchema = "blackwall.input-evidence/1";
inline constexpr const char* kRunEvidenceMemorySchema = "blackwall.run-memory/1";
inline constexpr const char* kRunEvidenceDirectorySchema = "blackwall.run-evidence-dir/1";
// Issue #742: the schema of the save evidence document and the save.json
// directory artifact.
inline constexpr const char* kRunEvidenceSaveSchema = save_evidence::kSaveEvidenceSchema;

// The switches the live writer reads. `BLACKWALL_TITLE_ID` is the existing
// title id switch the runner already publishes from the package.
inline constexpr char kRunEvidenceOutSwitchName[] = "BLACKWALL_EVIDENCE_OUT";
inline constexpr char kRunEvidenceTierSwitchName[] = "BLACKWALL_EVIDENCE_TIER";
inline constexpr char kRunEvidenceBudgetSwitchName[] = "BLACKWALL_EVIDENCE_MEMORY_BUDGET_BYTES";
// Issue #582: the selected adapter's dedicated VRAM in bytes, used to
// classify the generic VRAM band of the live record. Absent, empty or
// non-decimal leaves the device unknown and the lowest band.
inline constexpr char kRunEvidenceDedicatedVramSwitchName[] =
    "BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES";
inline constexpr char kRunEvidenceTitleIdSwitchName[] = "BLACKWALL_TITLE_ID";
// Issue #744: the path of one `blackwall.av-sync.evidence/1` document the live
// session folds into the record's `audio` member at run end.
inline constexpr char kRunEvidenceAudioEvidenceSwitchName[] = "BLACKWALL_AUDIO_EVIDENCE";

// Issue #744: the largest fault line the process-wide device-lost state stores,
// including the terminating NUL. Longer lines are truncated.
inline constexpr size_t kRunEvidenceFaultLineCapacity = 160;

// The artifact names inside one run evidence directory (section 10.3 of
// docs/TITLE_BRINGUP.md).
inline constexpr char kRunEvidenceRunFile[] = "run.json";
inline constexpr char kRunEvidenceBootReportFile[] = "boot-report.json";
inline constexpr char kRunEvidenceFrameLogFile[] = "frame-log.txt";
inline constexpr char kRunEvidenceAvSyncFile[] = "av-sync.json";
inline constexpr char kRunEvidenceInputFile[] = "input.json";
inline constexpr char kRunEvidenceMemoryFile[] = "memory.json";
inline constexpr char kRunEvidenceSaveFile[] = "save.json";

// Issue #836: the opt-in run evidence directory emitter behind `blackwall boot
// --run-dir DIR`. One boot writes the artifacts it produced under the builder's
// exact names above, so `blackwall run-evidence <dir>` is reachable from a real
// run. Issue #923: the emitter also arms the live AV-sync producer to
// av-sync.json unless the caller named its own path; when no frame or audio
// pass was observed, or an explicit caller path received the document, the
// file stays absent, the named reason below is logged, the builder accepts the
// directory with audio evidence absent and the verifier names audio_present.
inline constexpr char kRunEvidenceAudioAbsentReason[] = "no-audio-evidence-document";

// Issue #1228: the named refusal a bounded boot records in its boot log when
// the child guest could not be contained in a kill-on-close job object. The
// reason line is `[Blackwall][child-job] skipped
// reason=child-job-containment-refused stage=<stage> error=<code>`; the run
// evidence record layout is unchanged and the child still runs on the bounded
// fallback path with its own exit code.
inline constexpr char kRunEvidenceChildJobRefusalReason[] = "child-job-containment-refused";
// Formats the named refusal line for a failed job setup stage (`stage` is one
// of the kChildJobRefusal* names, `error` the Win32 error code).
std::string FormatRunEvidenceChildJobRefusal(const char* stage, unsigned long error);

// Creates the run evidence directory (and parents) when a boot asked for one.
// Answers false with an error naming the failure when it cannot be created.
bool PrepareRunEvidenceDirectory(const std::string& directory, std::string* error);
// The path of one artifact inside the run evidence directory. The path is only
// handed to the boot's own artifact producers, never written into a document.
std::string RunEvidenceDirectoryPath(const std::string& directory, const char* file);
// Issue #923: arm the live AV-sync evidence producer from a run evidence
// directory. When `BLACKWALL_AV_SYNC_EVIDENCE` is unset or empty, publishes it
// to the directory's av-sync.json path (both the Win32 environment block and
// the C runtime copy) and answers the path now in effect. An explicit caller
// value is left untouched and answered instead, so its path receives the
// document and the run directory keeps its named skip line. An empty directory
// leaves the switch untouched and answers empty. The boot-mode environment
// guard snapshots the switch before this runs and restores it on return.
std::string PublishRunEvidenceAvSyncPath(const std::string& directory);
// Issue #924: the sibling artifact path beside one live evidence record. For a
// record at `dir/name.json` and artifact `av-sync.json`, answers
// `dir/name.av-sync.json`; a path with no extension answers the same shape from
// its file name. Empty record path or artifact answers empty.
std::string RunEvidenceSiblingPath(const std::string& record_path, const char* artifact);
// Issue #924: the audio, AV-sync, input and save artifact paths beside one live
// evidence record.
struct RunEvidenceSiblingPaths {
    std::string av_sync_path;
    std::string audio_path;
    std::string input_path;
    std::string save_path;
};
// Issue #924: derives the sibling artifact paths beside `record_path`.
RunEvidenceSiblingPaths DeriveRunEvidenceSiblingPaths(const std::string& record_path);
// Issue #924: arms the AV-sync producer, the audio fold, the input evidence and
// the save evidence switches to the sibling artifact paths beside `record_path`
// when the caller named no path for them (both the Win32 environment block and
// the C runtime copy), so one --evidence-out flag lets the live record fold the
// documents the same run produces. An explicit caller value wins and is left
// untouched; when the caller named only one of the AV-sync producer path and
// the audio fold path, the other follows it instead of deriving a sibling. An
// empty record path leaves every switch untouched and answers empty paths. The
// boot-mode environment guard snapshots these switches before this runs and
// restores them when the boot returns. Answers the paths now in effect.
RunEvidenceSiblingPaths PublishRunEvidenceSiblingPaths(const std::string& record_path);
// The run manifest (`run.json`) carrying only the schema and the title id.
// Refuses an empty or path-like title id: the document carries no path and no
// title name beyond the title id contract. Empty on refusal, error set.
std::string RunEvidenceRunManifestJson(const std::string& title_id, std::string* error);
// Writes `run.json` into the run evidence directory. Answers whether it wrote.
bool WriteRunEvidenceRunManifest(const std::string& directory, const std::string& title_id,
                                 std::string* error);
// Issue #935: the optional growth object of the run-directory memory document.
// A boot that sampled its memory at least twice states the sample count, the
// drift of resident, commit and tracked video memory, the growth verdict and
// the window duration between the first and last sample. Fewer than two samples
// omit the object so a single-sample document keeps the shape it had.
struct RunEvidenceMemoryGrowth {
    uint64_t samples = 0;
    bool growth_detected = false;
    int64_t rss_drift_bytes = 0;
    int64_t commit_drift_bytes = 0;
    int64_t gpu_drift_bytes = 0;
    double window_seconds = 0.0;
};

// The memory measurement document (`memory.json`, `blackwall.run-memory/1`).
// Measured only when host telemetry answered a process figure; a run that
// measured nothing emits `measured: false` and invents no peak or budget. A
// zero `budget_bytes` takes the generic VRAM-band commit ceiling for
// `dedicated_video_memory_bytes` (issue #582). When `growth` is non-null and
// carries at least two samples, the optional `growth` object of issue #935 is
// emitted after the measurement members.
std::string RunEvidenceMemoryJson(const MemoryTelemetry& telemetry, uint64_t budget_bytes,
                                  uint64_t dedicated_video_memory_bytes,
                                  const RunEvidenceMemoryGrowth* growth = nullptr);
// Writes `memory.json` into the run evidence directory.
bool WriteRunEvidenceMemoryJson(const std::string& directory, const MemoryTelemetry& telemetry,
                                uint64_t budget_bytes, uint64_t dedicated_video_memory_bytes,
                                std::string* error);
// Writes `memory.json` with the optional growth object of issue #935.
bool WriteRunEvidenceMemoryJson(const std::string& directory, const MemoryTelemetry& telemetry,
                                uint64_t budget_bytes, uint64_t dedicated_video_memory_bytes,
                                const RunEvidenceMemoryGrowth* growth, std::string* error);

// The exit classes the record's `boot_report.exit_class` states. The verifier
// (`src/bench/playability.cpp`) accepts any non-empty class for `boot` and
// passes `no_fatal_fault` only when the class is exactly `clean` with
// `device_lost` false and no fault recorded, so every other class fails
// `no_fatal_fault` while `boot` still passes. The live writer states one of:
//   clean               the guest exited with code 0
//   guest_exit_nonzero  the guest process or in-process guest exited non-zero
//   guest_timeout       the guest did not exit inside the runner's limit
//   device_lost         the removal latch recorded a lost device (issue #837)
//   boot_error          the boot failed before a guest exit status
//   stall               the frame-stall watchdog ended the run (issue #617)
//   crash               the crash fault path ended the run (issue #925)
//   unknown             the session ended without a class from the runner
inline constexpr char kRunEvidenceExitClean[] = "clean";
inline constexpr char kRunEvidenceExitGuestNonZero[] = "guest_exit_nonzero";
inline constexpr char kRunEvidenceExitGuestTimeout[] = "guest_timeout";
inline constexpr char kRunEvidenceExitDeviceLost[] = "device_lost";
inline constexpr char kRunEvidenceExitBootError[] = "boot_error";
inline constexpr char kRunEvidenceExitStall[] = "stall";
inline constexpr char kRunEvidenceExitCrash[] = "crash";
inline constexpr char kRunEvidenceExitUnknown[] = "unknown";

// The process variable the runner (`src/runtime/emulator.cpp`) publishes the
// real exit class into when a record is armed. The present pacer runs in the
// shim module, which links its own copy of this writer, so this is how the
// runner's exit class reaches the session that holds the measurements.
inline constexpr char kRunEvidenceExitClassSwitchName[] = "BLACKWALL_EVIDENCE_EXIT_CLASS";

// Maps a boot status to the exit class above: `clean` only when the status is
// ok, `guest_exit_nonzero` and `guest_timeout` for the runner's non-zero guest
// exit and child-process timeout statuses, and `boot_error` for any other
// failure.
const char* RunEvidenceExitClassForBootStatus(const Status& status);

// Issue #926: maps a reaped child-process exit to the record's exit class:
// `guest_timeout` when the bounded wait expired, `clean` for exit code 0,
// `stall` for the frame-stall exit code while the watchdog switch is armed,
// and `guest_exit_nonzero` for every other non-zero guest exit.
const char* RunEvidenceExitClassForChildExit(bool timed_out, int exit_code,
                                             bool frame_stall_armed = false);

// Issue #926: finalizes the evidence record a child-process boot wrote when
// its shim unloaded, after the parent reaped the child. The record at
// `record_path` (the path the evidence-out switch named) is parsed with the
// JSON parser and field-checked; an absent or `unknown` exit class is replaced
// with `exit_class`, the guest input and save counters carried by
// `child_run_state` are merged into the `input` and `save` members when the
// child wrote any, and the document is rewritten atomically. A record that
// already carries a determined exit class, and one whose counters are empty,
// are left as they were; a missing, unreadable, malformed or wrong-schema
// record is left untouched with one log line for a corrupt one. Answers true
// only when the record was rewritten.
bool FinalizeChildRunEvidenceRecord(const std::string& record_path,
                                    const std::string& exit_class,
                                    const runtime::ChildRunStateSnapshot& child_run_state);

// Issue #744: the process-wide device-lost state. The device-lost trap and the
// present path record it, and any module's RunEvidenceSession::Finish folds it
// into `boot_report.device_lost` and `boot_report.fault`. The flag and a bounded
// fault line live in one page every module of the process maps (keyed by the
// process id), written without allocation so the trap callback can record it
// inside the exception dispatch. The first recorded fault line is kept; later
// ones are dropped. With `BLACKWALL_EVIDENCE_OUT` unset, Note is inert and the
// page is never mapped.
void NoteRunEvidenceDeviceLost(const char* fault_line);
// True when the process-wide flag was set since the last reset.
bool RunEvidenceDeviceLostObserved();
// The first fault line recorded since the last reset, empty when none was.
std::string RunEvidenceDeviceLostFaultLine();
// Clears the flag and the fault line for a new run. Called once at boot start
// when the evidence writer is armed, and by tests.
void ResetRunEvidenceDeviceLost();

// The sustained window the accumulator holds. Memory is bounded at any rate:
// the retained timestamp buffer holds at most kRunEvidenceMaxWindowSamples
// timestamps (16,384 x 8 bytes = 128 KiB, covering 60 s at 273 presented frames
// per second), and the frames the cap evicts while still inside the window are
// counted in a fixed ring of time buckets, one per kRunEvidenceWindowBucketUs
// (6,000 counters at 60 s = 48 KiB), so the total stays about 176 KiB. The
// window start and presented-frame count are tracked independently of the
// retained timestamps, so a run faster than 273 presented frames per second
// still reports the full window instead of a shortened one.
inline constexpr double kRunEvidenceWindowSeconds =
    bench::kPlayabilitySustainedWindowSeconds;
inline constexpr size_t kRunEvidenceMaxWindowSamples = 16384;
inline constexpr int64_t kRunEvidenceWindowBucketUs = 10000;

// The shortest gap between two host memory samples taken on the frame path.
inline constexpr int64_t kRunEvidenceMemorySampleIntervalUs = 100000;

struct RunEvidenceConfig {
    std::string title_id;
    bench::PlayabilityTier tier = bench::PlayabilityTier::k60Fps;
    double window_seconds = kRunEvidenceWindowSeconds;
    // 0 leaves `memory.budget_bytes` out of the record rather than inventing one.
    uint64_t memory_budget_bytes = 0;
    // Issue #582: the adapter's dedicated VRAM, used to classify the generic
    // VRAM band. Zero (unknown or UMA) selects the lowest band.
    uint64_t dedicated_video_memory_bytes = 0;
    // Issue #941: the adapter description the boot probe named.
    std::string adapter;
    // Issue #941: the Stage 4 host class this run's adapter classifies into.
    std::string host_class;
    size_t max_window_samples = kRunEvidenceMaxWindowSamples;
};

// The sliding presented-fps window, as the sustained criterion reads it.
struct RunEvidenceWindow {
    double presented_fps = 0.0;
    double seconds = 0.0;
    // The number of presented frames counted in the window: the retained
    // timestamps, plus any older in-window frames counted in the bucket ring
    // once the timestamp buffer overflowed.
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

    // Issue #741: the frame-period statistics sample the verifier's
    // `frame_pacing` criterion reads. Absent (has_pacing false) when no frame
    // period could be measured, so the record never zero-fills the member.
    bool has_pacing = false;
    uint64_t pacing_p95_us = 0;
    uint64_t pacing_p99_us = 0;
    uint64_t pacing_hitches = 0;
    uint64_t pacing_frames = 0;
    double pacing_seconds = 0.0;
    // Issue #952: the optional GPU p95 member of the pacing object. Written
    // only when the frames carried gpu_us, so a record without GPU time keeps
    // its earlier pacing shape.
    bool has_pacing_gpu_p95 = false;
    uint64_t pacing_gpu_p95_us = 0;

    bool input_present = false;
    std::string input_json;
    bool audio_present = false;
    std::string audio_json;

    // Issue #742: the `blackwall.save-evidence/1` document the verifier's
    // `save_present` criterion reads. Absent (has_save false) when no save
    // evidence was produced, so the record never invents a save.
    bool has_save = false;
    std::string save_json;

    bool memory_measured = false;
    bool has_peak_commit = false;
    uint64_t peak_commit_bytes = 0;
    bool has_budget = false;
    uint64_t budget_bytes = 0;

    // Issue #582: current and peak process memory and tracked GPU allocation
    // bytes, the generic VRAM-band budget status and the long-run drift.
    bool has_rss = false;
    uint64_t rss_bytes = 0;
    bool has_peak_rss = false;
    uint64_t peak_rss_bytes = 0;
    bool has_commit = false;
    uint64_t commit_bytes = 0;
    bool has_tracked_gpu = false;
    uint64_t tracked_gpu_bytes = 0;
    bool has_peak_tracked_gpu = false;
    uint64_t peak_tracked_gpu_bytes = 0;
    bool has_band = false;
    std::string band;
    bool has_budget_status = false;
    std::string budget_status;
    // A metric's status is emitted only when that metric has a reading: an
    // absent metric is never reported as a pass.
    bool has_rss_status = false;
    std::string rss_status;
    std::string commit_status;
    bool has_gpu_status = false;
    std::string gpu_status;
    uint64_t rss_budget_bytes = 0;
    uint64_t commit_budget_bytes = 0;
    uint64_t gpu_budget_bytes = 0;
    bool has_growth = false;
    uint64_t growth_samples = 0;
    bool growth_detected = false;
    int64_t rss_drift_bytes = 0;
    int64_t commit_drift_bytes = 0;
    int64_t gpu_drift_bytes = 0;
    // Issue #935: the window duration a directory-built growth object states.
    bool has_growth_window = false;
    double growth_window_seconds = 0.0;
    // Issue #941: optional matrix key members, emitted only when known.
    bool has_host_class = false;
    std::string host_class;
    bool has_adapter = false;
    std::string adapter;
    bool has_date = false;
    std::string date;
    bool has_runner_version = false;
    std::string runner_version;
    // Issue #1105: additive build identity, emitted as the "build" object when
    // present. An older record or boot report without it stays valid.
    BuildIdentity build;
    // Issue #1202: the bounded top-N unnamed probe slot hits a run called,
    // each named mechanically from its table position. Absent (empty) when no
    // probe was called, so the record states no probe_slots member.
    std::vector<gpu::d3d12x::VtableProbeSlotHit> probe_slots;
};

// The record as one `blackwall.playability.evidence/1` JSON document, without
// a trailing newline. Deterministic: the same record always formats to the
// same bytes.
std::string RunEvidenceRecordJson(const RunEvidenceRecord& record);

// The live accumulator. One instance belongs to one run.
class RunEvidenceAccumulator {
public:
    explicit RunEvidenceAccumulator(RunEvidenceConfig config = RunEvidenceConfig{});

    // Issue #1015: every method is thread safe. The live session feeds the
    // accumulator from the presenter thread and the terminating paths (frame
    // stall watchdog, frame cap monitor) finalize it from their own thread, so
    // the window, the bucket ring, the growth tracker and the peak figures are
    // serialized by one mutex.

    // Memory: the peak private commit and working set are the maxima over
    // every sample taken, so the peak is monotone and never below a sample.
    void SampleMemory(const MemoryTelemetry& telemetry);
    void SampleMemoryBytes(uint64_t working_set_bytes, uint64_t private_commit_bytes);
    void SampleMemoryBytes(uint64_t working_set_bytes, uint64_t private_commit_bytes,
                           uint64_t tracked_gpu_bytes);

    // One frame the present pacer closed, with its timestamp on the pacer's
    // own clock. A refused present is counted and leaves the window alone.
    void RecordPacerFrame(int64_t timestamp_us, bool presented);
    // The start of the run on the same clock, for the first-frame timing.
    void MarkRunStart(int64_t timestamp_us);

    // Issue #925: raises the presented frame count to the observation a
    // terminating path took from a shared page. Never lowers it and never
    // changes the sliding window, so the pacer feed stays the only source of
    // frame timing.
    void NoteObservedFramesPresented(uint64_t frames_presented) noexcept;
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
    // A whole `blackwall.save-evidence/1` document, passed through as the
    // record's `save` member.
    void SetSaveEvidenceJson(std::string json);
    void SetMemoryBudgetBytes(uint64_t bytes);
    // Issue #582: the adapter's dedicated VRAM, which selects the generic
    // VRAM-band budget. Zero (unknown or software) keeps the lowest band.
    void SetDedicatedVideoMemoryBytes(uint64_t bytes);
    // Issue #941: the adapter description the boot probe named.
    void SetAdapter(std::string adapter);
    // Issue #941: the Stage 4 host class this run's adapter classifies into.
    void SetHostClass(std::string host_class);
    // Issue #941: the UTC date the record is filed under.
    void SetDate(std::string date);
    // Issue #941: the runner version banner the record states.
    void SetRunnerVersion(std::string runner_version);
    // Issue #1105: the build identity the record states.
    void SetBuildIdentity(const BuildIdentity& build);

    const RunEvidenceConfig& config() const noexcept { return config_; }
    uint64_t frames_presented() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return frames_presented_;
    }
    uint64_t frames_refused() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return frames_refused_;
    }
    uint64_t memory_samples() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return memory_samples_;
    }
    bool memory_measured() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return memory_measured_;
    }
    uint64_t peak_private_commit_bytes() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return peak_private_commit_bytes_;
    }
    uint64_t peak_working_set_bytes() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return peak_working_set_bytes_;
    }
    uint64_t rss_bytes() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return rss_bytes_;
    }
    uint64_t commit_bytes() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return commit_bytes_;
    }
    uint64_t tracked_gpu_bytes() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return tracked_gpu_bytes_;
    }
    uint64_t peak_tracked_gpu_bytes() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return peak_tracked_gpu_bytes_;
    }
    MemoryGrowthReport MemoryGrowth() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return growth_.Report();
    }
    size_t window_sample_count() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return window_.size();
    }
    bool first_frame_seen() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return first_frame_seen_;
    }
    // Milliseconds from the run start to the first presented frame; 0 when
    // either has not happened.
    double first_frame_ms() const noexcept;

    // The presented-frame rate over the last `window_seconds` of the run. The
    // window start and frame count are tracked independently of the retained
    // timestamps, so the window keeps its full length above the rate the
    // timestamp buffer covers.
    RunEvidenceWindow SustainedWindow() const;

    // The record the observations taken so far fill.
    RunEvidenceRecord BuildRecord() const;
    std::string RecordJson() const;

private:
    // Issue #1015: the unlocked bodies, called with mutex_ held.
    void SampleMemoryBytesLocked(uint64_t working_set_bytes, uint64_t private_commit_bytes,
                                 uint64_t tracked_gpu_bytes, uint64_t peak_tracked_gpu_bytes);
    RunEvidenceWindow SustainedWindowLocked() const;
    RunEvidenceRecord BuildRecordLocked() const;

    mutable std::mutex mutex_;
    RunEvidenceConfig config_;
    std::deque<int64_t> window_;
    uint64_t frames_presented_ = 0;
    uint64_t frames_refused_ = 0;
    // Once the timestamp buffer overflows, the in-window frames are counted in
    // a fixed ring of kRunEvidenceWindowBucketUs buckets and the window is read
    // from the ring instead of the retained timestamps alone.
    bool window_overflowed_ = false;
    bool bucket_seen_ = false;
    int64_t newest_bucket_ = 0;
    std::vector<uint64_t> window_buckets_;
    bool run_started_ = false;
    int64_t run_start_us_ = 0;
    bool first_frame_seen_ = false;
    int64_t first_frame_us_ = 0;
    uint64_t memory_samples_ = 0;
    bool memory_measured_ = false;
    uint64_t rss_bytes_ = 0;
    uint64_t peak_private_commit_bytes_ = 0;
    uint64_t peak_working_set_bytes_ = 0;
    uint64_t peak_rss_bytes_ = 0;
    uint64_t commit_bytes_ = 0;
    uint64_t tracked_gpu_bytes_ = 0;
    uint64_t peak_tracked_gpu_bytes_ = 0;
    MemoryGrowthTracker growth_;
    std::string exit_class_;
    bool device_lost_ = false;
    std::string fault_;
    bool input_present_ = false;
    std::string input_json_;
    bool audio_present_ = false;
    std::string audio_json_;
    std::string save_json_;
    // Issue #941: the date and runner version Finish stamps on the record.
    RunEvidenceRecord record_;
};

// Issue #582: publish the selected adapter's dedicated VRAM in bytes into the
// process environment (`BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES`) so
// the live session's band reflects the adapter the device was created on. A
// no-op while `BLACKWALL_EVIDENCE_OUT` is unset.
void PublishRunEvidenceDedicatedVideoMemoryBytes(uint64_t bytes);
// Issue #941: writes the current UTC date as YYYY-MM-DD into `out`.
std::string RunEvidenceCurrentDateUtc(std::string* out);
// Issue #941: the boot probe adapter description the live writer's config
// states (the adapter the device was created on).

// Issue #925: the observations one terminating path supplies to the live
// session. `exit_class` is the class the terminator states, `observed_frames_presented`
// is the presented frame count the terminator observed (the writer keeps the
// larger of it and its own count), `has_memory_sample` carries one memory
// reading taken at termination in `memory_sample`, `fault` names the fault
// line the terminator knows (empty keeps the process-wide device-lost fault
// line), and `device_lost` states a lost device.
struct RunEvidenceExitFlush {
    std::string exit_class;
    uint64_t observed_frames_presented = 0;
    bool has_memory_sample = false;
    MemoryTelemetry memory_sample;
    std::string fault;
    bool device_lost = false;
};
// Issue #925: the one exported flush entry point for termination paths that
// end the process without returning through the runner entry point (the
// frame-stall watchdog hook, the off-thread frame-cap monitor, the child
// frame-cap stop and the crash path). It finalizes the process-wide live
// session with the supplied exit class, observed frame count and memory
// sample, writes the record once and logs one summary line. Idempotent with
// Finish: whichever runs first writes the record and the other only answers
// whether the record reached the file. Answers false when no session is armed
// or the record could not be written.
bool FlushRunEvidenceOnExit(const RunEvidenceExitFlush& observation);

// Issue #1015: drops the process-wide live session `FromEnvironment` cached so
// a repeated in-process boot re-arms it from the current switches instead of
// keeping the first boot's session for the life of the process. A session that
// observed frames and was never finished still writes its destructor-fallback
// record when it is dropped. `FromEnvironment` also rebinds on its own whenever
// the switches it read changed, and answers nullptr while the output switch is
// unset.
void ResetRunEvidenceSession();

// The process-wide live writer the present pacer feeds. `FromEnvironment`
// answers nullptr while `BLACKWALL_EVIDENCE_OUT` is unset, so a run that did
// not ask for a record pays one cached pointer check per frame and writes
// nothing. With the switch armed, `OnPresent` records each closed frame and
// samples host memory telemetry on the 100 ms timer, and `Finish` writes the
// record with the real exit class and logs one summary line. The destructor is
// only a fallback: it writes a record for a session that observed frames but
// was never finished, stating the exit class the runner published
// (`BLACKWALL_EVIDENCE_EXIT_CLASS`) or `unknown`, never `clean` on its own. A
// session that observed nothing writes no record.
class RunEvidenceSession {
public:
    RunEvidenceSession(RunEvidenceConfig config, std::string output_path);
    ~RunEvidenceSession();
    RunEvidenceSession(const RunEvidenceSession&) = delete;
    RunEvidenceSession& operator=(const RunEvidenceSession&) = delete;

    // The process-wide session, or nullptr when the switch is off, the title
    // id is unset or the tier id is unknown. The answer is cached.
    static RunEvidenceSession* FromEnvironment();

    // The first present slot the pacer opens on its clock: the run start the
    // first-frame timing is measured from. Later calls are ignored.
    void MarkRunStart(int64_t timestamp_us);
    // Issue #582: the adapter's dedicated VRAM in bytes for this session, which
    // selects the generic VRAM-band budget of the written record.
    void SetDedicatedVideoMemoryBytes(uint64_t bytes);
    // One frame the pacer closed on its clock.
    void OnPresent(int64_t timestamp_us, bool presented);
    // Samples host memory telemetry when at least
    // `kRunEvidenceMemorySampleIntervalUs` passed since the previous sample.
    void SampleMemoryIfDue(int64_t timestamp_us);

    // Ends the run with the exit class the runner observed (one of the
    // kRunEvidenceExit* classes, and device-lost and fault state where the
    // runner knows it), folds the armed input and audio evidence documents and
    // the process-wide device-lost flag, takes a final memory sample, writes
    // the record and logs one summary line. An empty class is recorded as
    // `unknown`. Idempotent; answers whether the record reached the file.
    bool Finish(const std::string& exit_class, bool device_lost = false,
                const std::string& fault = {});

    // True once the session observed any closed frame (presented or refused).
    bool observed() const noexcept;

    const RunEvidenceAccumulator& accumulator() const noexcept { return accumulator_; }
    const std::string& output_path() const noexcept { return output_path_; }

private:
    friend bool FlushRunEvidenceOnExit(const RunEvidenceExitFlush& observation);
    bool FlushOnExit(const RunEvidenceExitFlush& observation);
    bool FinishInternal(const std::string& exit_class, bool device_lost,
                        const std::string& fault, const MemoryTelemetry* memory_sample,
                        bool take_live_memory_sample);
    // Issue #1015: the unlocked finalization body, called with mutex_ held.
    bool FinishInternalLocked(const std::string& exit_class, bool device_lost,
                              const std::string& fault, const MemoryTelemetry* memory_sample,
                              bool take_live_memory_sample);
    // Issue #1015: the unlocked due-sample body, called with mutex_ held.
    void SampleMemoryIfDueLocked(int64_t timestamp_us);

    // Issue #1015: serializes the presenter feed (OnPresent, SampleMemoryIfDue)
    // against the terminating paths (FlushOnExit, Finish) and the destructor.
    mutable std::mutex mutex_;
    RunEvidenceAccumulator accumulator_;
    std::string output_path_;
    bool finished_ = false;
    bool wrote_ = false;
    bool run_started_ = false;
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
// verifier reads at `tier`. Every artifact is field-checked and never invented.
// Issue #836 made `av-sync.json` optional; issue #923 arms the live AV-sync
// producer into it from `--run-dir`, so a boot that presented a frame or fed
// an audio pass writes it. When it is absent (no frame or audio pass, or an
// explicit caller path took the document) the record's audio member states
// `present: false`, the verifier fails `audio_present` naming audio absence,
// and a present but malformed file is still refused naming the artifact and
// criterion.
RunEvidenceBuildResult BuildRunEvidenceRecordFromDirectory(const std::string& directory,
                                                           bench::PlayabilityTier tier);

// The CLI behind `blackwall run-evidence <dir> --tier 30fps|60fps --out PATH
// [--json]`. Writes the summary line (and the record with `--json`) to `out`,
// errors to `err`, and answers the process exit code: 0 written, 1 usage,
// 2 missing or invalid input, 3 the output file could not be written.
int RunRunEvidenceCli(int argc, char** argv, std::string* out, std::string* err);

}  // namespace blackwall
