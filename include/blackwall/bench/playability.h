// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #562 - Stage 4 playability acceptance criteria and the run evidence
// verifier.
//
// A title is playable when a run's evidence record satisfies every criterion
// below, judged at one of the generic Stage 4 performance budget tiers:
//
//   boot                  the run wrote a boot report under the
//                         `blackwall.boot-report/1` schema with an exit class
//                         (any non-empty class passes; the vocabulary the live
//                         writer states is in runtime/run_evidence.h)
//   first_frame           at least one frame was presented
//   sustained_frame_rate  the presented frame rate held the selected tier's
//                         floor over a window of at least
//                         kPlayabilitySustainedWindowSeconds
//   frame_pacing          the pacing sample's p95 and p99 frame periods stayed
//                         inside the selected tier's ceilings and its hitch
//                         count stayed inside the hitch budget (at most 1
//                         percent of the sampled frames, rounded down); the
//                         optional `pacing.gpu_p95_us` member, when present,
//                         stayed inside the tier's GPU p95 ceiling, and a
//                         record without it keeps its earlier verdict
//   no_fatal_fault        exit class `clean` (the only class that passes this
//                         criterion), no device loss, no fault recorded
//   input_present         input evidence is present
//   audio_present         audio evidence is present; when the `audio` object
//                         also carries the AV-sync quality members
//                         (`within_budget`, `failure_count`, `underrun_events`,
//                         `overrun_events` and the optional
//                         `worst_drift_samples`), `within_budget` is true and
//                         `failure_count` is zero, and the detail names the
//                         worst drift and the starvation counts. A legacy
//                         record with only `present` keeps the presence-only
//                         pass and names the absent quality fields in the
//                         detail
//   save_present          save evidence is present and both the read-back and
//                         restart round-trip checks passed (`save.present`,
//                         `save.readback_ok` and `save.restart_ok` true)
//   memory_headroom       measured peak commit stayed inside the run's budget,
//                         the VRAM band `budget_status` is not `fail`, a
//                         `memory.growth` report at or above
//                         kPlayabilityMemoryGrowthMinSamples does not flag
//                         growth, and a run longer than
//                         kPlayabilityMemoryGrowthRequiredSeconds carries that
//                         `memory.growth` object with `samples` and
//                         `growth_detected`
//   evidence_completeness every required field of the record is present
//
// The criteria are stated in docs/TITLE_BRINGUP.md and docs/plan/PLAN.md. The
// tiers (`30fps`, `60fps`) are the generic Stage 4 budget tiers of issue #567
// (docs/BENCHMARKS.md section 6.3.1, `Stage4BudgetTier` in
// include/blackwall/bench/targets.h): this module reads the tier by id and uses
// its nominal rate as the sustained floor, and does not restate the tier's
// frame-time, percentile or rung thresholds. The boot report schema tag and its
// fields are the `blackwall.boot-report/1` contract of
// docs/LAUNCHER_REQUIREMENTS.md section 4 (issue #569), not implemented on this
// tree yet.
//
// A record whose schema tag is unknown, or whose tier id is unknown, is
// refused rather than judged: a verdict over a document this build does not
// understand would be a guess. Nothing here reads game data, a package name or
// a user path; the record carries the runner's own measurements and generic
// identifiers.

#include <cstdint>
#include <string>
#include <vector>

namespace blackwall::bench {

// The run evidence record this build verifies, and the verdict document the
// tool writes. A reader refuses either tag when it is not the exact string.
inline constexpr const char* kPlayabilityEvidenceSchema = "blackwall.playability.evidence/1";
inline constexpr const char* kPlayabilityVerdictSchema = "blackwall.playability.verdict/1";

// The schema tag of the boot report embedded in the evidence record.
inline constexpr const char* kPlayabilityBootReportSchema = "blackwall.boot-report/1";

// The shortest measurement window a sustained frame rate may be read over, in
// seconds. One fast frame is not a sustained rate.
inline constexpr double kPlayabilitySustainedWindowSeconds = 60.0;

// The frame-pacing hitch budget: at most one hitch per this many sampled
// frames (1 percent, rounded down by integer division). A hitch is a frame
// period above the frame log's hitch threshold (50 ms by default).
inline constexpr uint64_t kPlayabilityHitchBudgetDenominator = 100;

// A run whose sustained window is longer than this many seconds must carry a
// `memory.growth` object with `samples` and `growth_detected` in its memory
// evidence. Shorter runs may omit the object. The frame-pacing criterion slice
// of issue #741 landed before this memory criterion slice in the same source.
inline constexpr double kPlayabilityMemoryGrowthRequiredSeconds = 300.0;

// The fewest memory samples a growth report needs before its `growth_detected`
// flag can fail memory_headroom. It matches `kMemoryGrowthMinSamples` in
// runtime/memory_telemetry.h; a flag below this sample count is not a valid
// long-run growth report.
inline constexpr uint64_t kPlayabilityMemoryGrowthMinSamples = 3;

// The input latency budget, in presented frames: a change-to-consumer latency
// sample over this many frames fails input_present. The input evidence
// document's `latency_sample_count` and `max_latency_frames` (top level or
// under `high_water`) carry the measurement; when neither is present the
// criterion keeps the legacy presence-only pass and says latency was not
// judged (issue #949).
inline constexpr double kMaxInputLatencyFrames = 2.0;

// The two generic Stage 4 performance budget tiers of issue #567
// (`Stage4BudgetTier` in targets.h). A tier has a nominal rate in its id; its
// full thresholds are the Stage 4 budget tiers of docs/BENCHMARKS.md section
// 6.3.1.
// kMaxInputLatencyFrames is declared above with the other budget constants.
enum class PlayabilityTier : uint32_t {
    k30Fps = 0,
    k60Fps,
};

// The tier id a record names: `30fps` or `60fps`.
const char* PlayabilityTierName(PlayabilityTier tier) noexcept;

// Reads a tier id. Answers false for an unknown or misspelled id.
bool ParsePlayabilityTier(const std::string& text, PlayabilityTier* out) noexcept;

// The sustained frame rate a tier requires, in frames per second: the tier's
// own nominal rate.
double PlayabilityTierFloorFps(PlayabilityTier tier) noexcept;

// The playability criteria, in verdict order.
enum class PlayabilityCriterion : uint32_t {
    Boot = 0,
    FirstFrame,
    SustainedFrameRate,
    FramePacing,
    NoFatalFault,
    InputPresent,
    AudioPresent,
    SavePresent,
    MemoryHeadroom,
    EvidenceCompleteness,
};

// The stable name a verdict carries for `criterion`: `boot`, `first_frame`,
// `sustained_frame_rate`, `frame_pacing`, `no_fatal_fault`, `input_present`,
// `audio_present`, `save_present`, `memory_headroom`, `evidence_completeness`.
const char* PlayabilityCriterionName(PlayabilityCriterion criterion) noexcept;

// One criterion's outcome.
struct PlayabilityCriterionResult {
    PlayabilityCriterion criterion = PlayabilityCriterion::Boot;
    std::string name;
    bool passed = false;
    // One sentence: what the evidence showed or what was wrong.
    std::string detail;
    // The evidence fields this criterion needed and did not find, or found
    // with the wrong type, named by path (`boot_report.frames_presented`).
    std::vector<std::string> missing_fields;
};

enum class PlayabilityStatus : uint32_t {
    kPass = 0,
    kCriteriaFailed,
    kRefused,
};

// The verdict over one evidence record.
struct PlayabilityVerdict {
    PlayabilityStatus status = PlayabilityStatus::kRefused;
    // Why the record was refused: malformed JSON, an unknown schema tag, an
    // unknown tier id. Empty when a verdict was produced.
    std::string error;
    // The schema tag the record carried, the title id it was filed under and
    // the tier it selected. Empty when the record did not reach that field.
    std::string schema;
    std::string title_id;
    std::string tier;
    double tier_floor_fps = 0.0;
    // One entry per criterion, in PlayabilityCriterion order.
    std::vector<PlayabilityCriterionResult> criteria;
    // The union of every criterion's missing fields, in first-seen order.
    std::vector<std::string> missing_fields;
    // One sentence: the outcome, or why the record was refused.
    std::string summary;

    bool passed() const noexcept { return status == PlayabilityStatus::kPass; }
    // 0 every criterion passed, 1 a criterion failed, 2 the record was refused.
    int ExitCode() const noexcept;
    // The row for `criterion`, or null when no verdict was produced.
    const PlayabilityCriterionResult* Find(PlayabilityCriterion criterion) const noexcept;
};

// Verifies one run evidence JSON document. The record format is documented in
// docs/TITLE_BRINGUP.md.
PlayabilityVerdict VerifyPlayabilityEvidence(const std::string& json_text);

// The verdict as one `blackwall.playability.verdict/1` JSON document and as
// the readable text the tool prints.
std::string PlayabilityVerdictJson(const PlayabilityVerdict& verdict);
std::string PlayabilityVerdictText(const PlayabilityVerdict& verdict);

// The CLI behind `blackwall_playability_verify <evidence.json> [--json PATH]`.
// Writes the readable verdict to `out`, an error to `err`, and answers the
// process exit code: 0 pass, 1 a criterion failed, 2 record refused, 3 usage,
// read or output write error.
int RunPlayabilityVerifyCli(int argc, char** argv, std::string* out, std::string* err);

}  // namespace blackwall::bench
