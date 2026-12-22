// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #562 - the Stage 4 playability criteria and the run evidence verifier.
//
// The record this reads is the `blackwall.playability.evidence/1` document of
// docs/TITLE_BRINGUP.md: a run's own measurements (the boot report under the
// `blackwall.boot-report/1` schema, a sustained frame-rate window, input,
// audio and save evidence, peak commit against a memory budget, the VRAM band
// budget status and the long-run memory growth report) filed under a title id
// and one of the generic Stage 4 performance budget tiers.
// The verifier names every field it needed and did not find, refuses an
// unknown schema tag or tier id, and never reads game data or a user path.

#include "blackwall/bench/playability.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <utility>

#include "blackwall/bench/targets.h"
#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/memory_telemetry.h"

namespace blackwall::bench {

static_assert(kPlayabilityMemoryGrowthMinSamples ==
                  static_cast<uint64_t>(blackwall::kMemoryGrowthMinSamples),
              "the playability growth sample minimum must match the growth tracker");

namespace {

using diag::Json;

bool IsType(const Json* value, Json::Type type) noexcept {
    return value != nullptr && value->type == type;
}

// A member of `object`, or null when the object is absent or the key is not
// there. Never throws, never guesses a type.
const Json* Member(const Json* object, const char* key) noexcept {
    if (!IsType(object, Json::Type::kObject)) {
        return nullptr;
    }
    return object->Find(key);
}

std::string FormatNumber(double value) {
    char buffer[48];
    std::snprintf(buffer, sizeof(buffer), "%.3f", value);
    return buffer;
}

std::string FormatBytes(double value) {
    char buffer[48];
    std::snprintf(buffer, sizeof(buffer), "%.0f", value);
    return buffer;
}

std::string Join(const std::vector<std::string>& items, const char* separator) {
    std::string text;
    for (size_t index = 0; index < items.size(); ++index) {
        if (index != 0) {
            text += separator;
        }
        text += items[index];
    }
    return text;
}

// Records a field path the evidence did not carry, in the criterion's own list
// and in the verdict's union, once each.
class MissingSink {
public:
    MissingSink(std::vector<std::string>* local, std::vector<std::string>* all)
        : local_(local), all_(all) {}

    void Add(const std::string& path) {
        local_->push_back(path);
        if (std::find(all_->begin(), all_->end(), path) == all_->end()) {
            all_->push_back(path);
        }
    }

    bool String(const Json* object, const char* key, const char* path, std::string* out) {
        const Json* value = Member(object, key);
        if (!IsType(value, Json::Type::kString)) {
            Add(path);
            return false;
        }
        *out = value->text;
        return true;
    }

    bool Bool(const Json* object, const char* key, const char* path, bool* out) {
        const Json* value = Member(object, key);
        if (!IsType(value, Json::Type::kBool)) {
            Add(path);
            return false;
        }
        *out = value->boolean;
        return true;
    }

    bool Number(const Json* object, const char* key, const char* path, double* out) {
        const Json* value = Member(object, key);
        if (!IsType(value, Json::Type::kNumber) || !std::isfinite(value->number)) {
            Add(path);
            return false;
        }
        *out = value->number;
        return true;
    }

    // A count: a finite, non-negative whole number. A fractional or negative
    // value is named as invalid rather than read as a count.
    bool Count(const Json* object, const char* key, const char* path, double* out) {
        const Json* value = Member(object, key);
        if (!IsType(value, Json::Type::kNumber) || !std::isfinite(value->number) ||
            value->number < 0.0 || std::floor(value->number) != value->number) {
            Add(path);
            return false;
        }
        *out = value->number;
        return true;
    }

    // A signed whole number: a finite JSON number with no fractional part. An
    // AV-sync drift measured in samples is signed (audio ahead or behind the
    // picture), so the non-negative Count rule does not fit it.
    bool SignedWhole(const Json* object, const char* key, const char* path, double* out) {
        const Json* value = Member(object, key);
        if (!IsType(value, Json::Type::kNumber) || !std::isfinite(value->number) ||
            std::floor(value->number) != value->number) {
            Add(path);
            return false;
        }
        *out = value->number;
        return true;
    }

private:
    std::vector<std::string>* local_;
    std::vector<std::string>* all_;
};

PlayabilityCriterionResult NewResult(PlayabilityCriterion criterion) {
    PlayabilityCriterionResult result;
    result.criterion = criterion;
    result.name = PlayabilityCriterionName(criterion);
    return result;
}

PlayabilityVerdict Refused(const std::string& error) {
    PlayabilityVerdict verdict;
    verdict.status = PlayabilityStatus::kRefused;
    verdict.error = error;
    verdict.summary = "record refused: " + error;
    return verdict;
}

const char* StatusName(PlayabilityStatus status) noexcept {
    switch (status) {
        case PlayabilityStatus::kPass: return "pass";
        case PlayabilityStatus::kCriteriaFailed: return "fail";
        case PlayabilityStatus::kRefused: return "refused";
    }
    return "refused";
}

const char* UsageText() noexcept {
    return "usage: blackwall_playability_verify <evidence.json> [--json PATH]\n"
           "\n"
           "Verifies one Stage 4 playability run evidence record\n"
           "(blackwall.playability.evidence/1, docs/TITLE_BRINGUP.md) and prints PASS or\n"
           "FAIL for each criterion, with the evidence fields it needed and did not find.\n"
           "\n"
           "  --json PATH   also write the verdict as blackwall.playability.verdict/1 JSON\n"
           "                (\"-\" for stdout)\n"
           "\n"
           "exit status: 0 every criterion passed, 1 a criterion failed, 2 the record was\n"
           "refused (malformed JSON, unknown schema tag, unknown tier id), 3 usage, read\n"
           "or output write error.\n";
}

}  // namespace

const char* PlayabilityTierName(PlayabilityTier tier) noexcept {
    switch (tier) {
        case PlayabilityTier::k30Fps: return "30fps";
        case PlayabilityTier::k60Fps: return "60fps";
    }
    return "60fps";
}

bool ParsePlayabilityTier(const std::string& text, PlayabilityTier* out) noexcept {
    if (out == nullptr) {
        return false;
    }
    if (text == "30fps") {
        *out = PlayabilityTier::k30Fps;
        return true;
    }
    if (text == "60fps") {
        *out = PlayabilityTier::k60Fps;
        return true;
    }
    return false;
}

double PlayabilityTierFloorFps(PlayabilityTier tier) noexcept {
    switch (tier) {
        case PlayabilityTier::k30Fps: return 30.0;
        case PlayabilityTier::k60Fps: return 60.0;
    }
    return 60.0;
}

const char* PlayabilityCriterionName(PlayabilityCriterion criterion) noexcept {
    switch (criterion) {
        case PlayabilityCriterion::Boot: return "boot";
        case PlayabilityCriterion::FirstFrame: return "first_frame";
        case PlayabilityCriterion::SustainedFrameRate: return "sustained_frame_rate";
        case PlayabilityCriterion::FramePacing: return "frame_pacing";
        case PlayabilityCriterion::NoFatalFault: return "no_fatal_fault";
        case PlayabilityCriterion::InputPresent: return "input_present";
        case PlayabilityCriterion::AudioPresent: return "audio_present";
        case PlayabilityCriterion::SavePresent: return "save_present";
        case PlayabilityCriterion::MemoryHeadroom: return "memory_headroom";
        case PlayabilityCriterion::EvidenceCompleteness: return "evidence_completeness";
    }
    return "evidence_completeness";
}

int PlayabilityVerdict::ExitCode() const noexcept {
    switch (status) {
        case PlayabilityStatus::kPass: return 0;
        case PlayabilityStatus::kCriteriaFailed: return 1;
        case PlayabilityStatus::kRefused: return 2;
    }
    return 2;
}

const PlayabilityCriterionResult* PlayabilityVerdict::Find(
    PlayabilityCriterion criterion) const noexcept {
    for (const PlayabilityCriterionResult& row : criteria) {
        if (row.criterion == criterion) {
            return &row;
        }
    }
    return nullptr;
}

PlayabilityVerdict VerifyPlayabilityEvidence(const std::string& json_text) {
    Json doc;
    std::string parse_error;
    if (!Json::Parse(json_text, &doc, &parse_error) || !IsType(&doc, Json::Type::kObject)) {
        return Refused("malformed record: " +
                       (parse_error.empty() ? std::string("the root is not a JSON object")
                                            : parse_error));
    }

    const Json* schema = doc.Find("schema");
    if (!IsType(schema, Json::Type::kString)) {
        return Refused(std::string("unknown schema tag: no string \"schema\" (expected \"") +
                       kPlayabilityEvidenceSchema + "\")");
    }
    if (schema->text != kPlayabilityEvidenceSchema) {
        return Refused("unknown schema tag \"" + schema->text + "\" (expected \"" +
                       kPlayabilityEvidenceSchema + "\")");
    }

    const Json* tier_value = doc.Find("tier");
    PlayabilityTier tier = PlayabilityTier::k60Fps;
    if (!IsType(tier_value, Json::Type::kString)) {
        return Refused("unknown tier id: no string \"tier\" (expected 30fps or 60fps)");
    }
    if (!ParsePlayabilityTier(tier_value->text, &tier)) {
        return Refused("unknown tier id \"" + tier_value->text +
                       "\" (expected 30fps or 60fps)");
    }

    const Json* boot = Member(&doc, "boot_report");
    const Json* input = Member(&doc, "input");
    const Json* audio = Member(&doc, "audio");
    const Json* save = Member(&doc, "save");
    const Json* sustained = Member(&doc, "sustained");
    const Json* pacing = Member(&doc, "pacing");
    const Json* memory = Member(&doc, "memory");

    // The embedded boot report must carry the one schema tag this build reads.
    // A report under any other tag is refused, not read field by field.
    if (IsType(boot, Json::Type::kObject)) {
        const Json* boot_schema = boot->Find("schema");
        if (!IsType(boot_schema, Json::Type::kString)) {
            return Refused(std::string("unknown boot report schema tag: no string "
                                       "\"boot_report.schema\" (expected \"") +
                           kPlayabilityBootReportSchema + "\")");
        }
        if (boot_schema->text != kPlayabilityBootReportSchema) {
            return Refused("unknown boot report schema tag \"" + boot_schema->text +
                           "\" (expected \"" + kPlayabilityBootReportSchema + "\")");
        }
    }

    PlayabilityVerdict verdict;
    verdict.status = PlayabilityStatus::kCriteriaFailed;
    verdict.schema = schema->text;
    verdict.tier = PlayabilityTierName(tier);
    verdict.tier_floor_fps = PlayabilityTierFloorFps(tier);

    const Json* title = doc.Find("title_id");
    bool title_ok = false;
    if (IsType(title, Json::Type::kString) && !title->text.empty()) {
        verdict.title_id = title->text;
        title_ok = true;
    }

    // 1. boot: a boot report exists and states how the run exited.
    {
        PlayabilityCriterionResult row = NewResult(PlayabilityCriterion::Boot);
        MissingSink sink(&row.missing_fields, &verdict.missing_fields);
        std::string exit_class;
        const bool has_exit = sink.String(boot, "exit_class", "boot_report.exit_class", &exit_class);
        if (has_exit && !exit_class.empty()) {
            row.passed = true;
            row.detail = "boot report present, exit_class=" + exit_class;
        } else {
            if (has_exit) {
                sink.Add("boot_report.exit_class");
            }
            row.detail = "the boot report is missing or carries no exit class";
        }
        verdict.criteria.push_back(std::move(row));
    }

    // 2. first_frame: at least one frame was presented.
    {
        PlayabilityCriterionResult row = NewResult(PlayabilityCriterion::FirstFrame);
        MissingSink sink(&row.missing_fields, &verdict.missing_fields);
        double presented = 0.0;
        if (sink.Count(boot, "frames_presented", "boot_report.frames_presented", &presented)) {
            row.passed = presented >= 1.0;
            row.detail = row.passed ? "frames presented: " + FormatBytes(presented)
                                    : "no frame was presented";
        } else {
            row.detail = "the boot report states no valid presented frame count";
        }
        verdict.criteria.push_back(std::move(row));
    }

    // 3. sustained_frame_rate: the selected tier's floor held over the minimum
    // window. The floor comes from the tier id (the nominal rate; the tier's
    // full thresholds are Stage4TierBudgetFor in targets.h, issue #567).
    {
        PlayabilityCriterionResult row = NewResult(PlayabilityCriterion::SustainedFrameRate);
        MissingSink sink(&row.missing_fields, &verdict.missing_fields);
        double fps = 0.0;
        double seconds = 0.0;
        const bool has_fps = sink.Number(sustained, "presented_fps", "sustained.presented_fps", &fps);
        const bool has_seconds = sink.Number(sustained, "seconds", "sustained.seconds", &seconds);
        if (!has_fps || !has_seconds) {
            row.detail = "the sustained frame-rate window is missing";
        } else {
            std::string why;
            if (seconds < kPlayabilitySustainedWindowSeconds) {
                why = "window " + FormatNumber(seconds) + " s is shorter than the " +
                      FormatNumber(kPlayabilitySustainedWindowSeconds) + " s minimum";
            }
            if (fps < verdict.tier_floor_fps) {
                if (!why.empty()) {
                    why += "; ";
                }
                why += "presented " + FormatNumber(fps) + " fps is below the " + verdict.tier +
                       " tier floor of " + FormatNumber(verdict.tier_floor_fps) + " fps";
            }
            row.passed = why.empty();
            row.detail = row.passed
                             ? "presented " + FormatNumber(fps) + " fps over " +
                                   FormatNumber(seconds) + " s, at or above the " + verdict.tier +
                                   " tier floor of " + FormatNumber(verdict.tier_floor_fps) +
                                   " fps"
                             : why;
        }
        verdict.criteria.push_back(std::move(row));
    }

    // frame_pacing: the pacing sample's p95 and p99 frame periods stayed inside
    // the selected tier's ceilings and its hitch count stayed inside the hitch
    // budget. Issue #952 adds an optional `pacing.gpu_p95_us` member: when it
    // is present it must stay inside the tier's GPU p95 ceiling
    // (`gpu_time_p95_ms` converted to microseconds), and a record without it
    // keeps the earlier verdict unchanged. The ceilings come from
    // Stage4TierBudgetFor (issue #567, docs/BENCHMARKS.md section 6.3.1); the
    // hitch budget is at most 1 percent of the sampled frames, rounded down. A
    // record without the optional `pacing` member still parses and fails this
    // criterion naming every field it needed.
    {
        PlayabilityCriterionResult row = NewResult(PlayabilityCriterion::FramePacing);
        MissingSink sink(&row.missing_fields, &verdict.missing_fields);
        double p95_us = 0.0;
        double p99_us = 0.0;
        double hitches = 0.0;
        double frames = 0.0;
        double seconds = 0.0;
        bool has_p95 = sink.Count(pacing, "p95_us", "pacing.p95_us", &p95_us);
        bool has_p99 = sink.Count(pacing, "p99_us", "pacing.p99_us", &p99_us);
        bool has_hitches = sink.Count(pacing, "hitches", "pacing.hitches", &hitches);
        bool has_frames = sink.Count(pacing, "frames", "pacing.frames", &frames);
        bool has_seconds = sink.Number(pacing, "seconds", "pacing.seconds", &seconds);
        const bool gpu_p95_present = Member(pacing, "gpu_p95_us") != nullptr;
        double gpu_p95_us = 0.0;
        bool has_gpu_p95 = false;
        if (gpu_p95_present) {
            has_gpu_p95 = sink.Count(pacing, "gpu_p95_us", "pacing.gpu_p95_us", &gpu_p95_us);
        }
        if (has_frames && frames < 1.0) {
            sink.Add("pacing.frames");
            has_frames = false;
        }
        if (has_seconds && seconds <= 0.0) {
            sink.Add("pacing.seconds");
            has_seconds = false;
        }
        if (has_hitches && has_frames && hitches > frames) {
            sink.Add("pacing.hitches");
            has_hitches = false;
        }
        if (!has_p95 || !has_p99 || !has_hitches || !has_frames || !has_seconds ||
            (gpu_p95_present && !has_gpu_p95)) {
            row.detail = "the frame-pacing statistics are missing or invalid";
        } else {
            const Stage4BudgetTier budget_tier =
                tier == PlayabilityTier::k30Fps ? Stage4BudgetTier::Fps30
                                                : Stage4BudgetTier::Fps60;
            const Stage4TierBudget budget = Stage4TierBudgetFor(budget_tier);
            const double p95_ceiling_us = budget.frame_time_p95_ms * 1000.0;
            const double p99_ceiling_us = budget.frame_time_p99_ms * 1000.0;
            const double gpu_p95_ceiling_us = budget.gpu_time_p95_ms * 1000.0;
            const uint64_t frame_count = static_cast<uint64_t>(frames);
            const uint64_t hitch_budget =
                frame_count / kPlayabilityHitchBudgetDenominator;
            std::string why;
            if (p95_us > p95_ceiling_us) {
                why = "pacing.p95_us " + FormatBytes(p95_us) + " us exceeds the " +
                      verdict.tier + " tier p95 ceiling of " +
                      FormatNumber(p95_ceiling_us) + " us";
            }
            if (p99_us > p99_ceiling_us) {
                if (!why.empty()) {
                    why += "; ";
                }
                why += "pacing.p99_us " + FormatBytes(p99_us) + " us exceeds the " +
                       verdict.tier + " tier p99 ceiling of " +
                       FormatNumber(p99_ceiling_us) + " us";
            }
            if (static_cast<uint64_t>(hitches) > hitch_budget) {
                if (!why.empty()) {
                    why += "; ";
                }
                why += "pacing.hitches " + FormatBytes(hitches) +
                       " exceeds the hitch budget of " + std::to_string(hitch_budget) +
                       " over " + std::to_string(frame_count) +
                       " frames (at most 1 percent)";
            }
            if (has_gpu_p95 && gpu_p95_us > gpu_p95_ceiling_us) {
                if (!why.empty()) {
                    why += "; ";
                }
                why += "pacing.gpu_p95_us " + FormatBytes(gpu_p95_us) +
                       " us exceeds the " + verdict.tier +
                       " tier GPU p95 ceiling of " +
                       FormatNumber(gpu_p95_ceiling_us) + " us";
            }
            row.passed = why.empty();
            if (row.passed) {
                row.detail = "p95 " + FormatBytes(p95_us) + " us and p99 " +
                             FormatBytes(p99_us) + " us within the " + verdict.tier +
                             " tier ceilings (p95 " + FormatNumber(p95_ceiling_us) +
                             " us, p99 " + FormatNumber(p99_ceiling_us) + " us), hitches " +
                             FormatBytes(hitches) + " within budget " +
                             std::to_string(hitch_budget) + " over " +
                             std::to_string(frame_count) + " frames (" +
                             FormatNumber(seconds) + " s)";
                if (has_gpu_p95) {
                    row.detail += "; gpu p95 " + FormatBytes(gpu_p95_us) +
                                  " us within the " + verdict.tier +
                                  " tier GPU p95 ceiling of " +
                                  FormatNumber(gpu_p95_ceiling_us) + " us";
                }
            } else {
                row.detail = why;
            }
        }
        verdict.criteria.push_back(std::move(row));
    }

    // 4. no_fatal_fault: clean exit, no device loss, no fault recorded. The
    //    exit-class vocabulary a record states is `clean` (the only class that
    //    passes this criterion), `guest_exit_nonzero`, `guest_timeout`,
    //    `boot_error` and `unknown` (include/blackwall/runtime/run_evidence.h).
    //    The `boot` criterion above accepts any non-empty class, so every
    //    class other than `clean` passes `boot` and fails this one.
    {
        PlayabilityCriterionResult row = NewResult(PlayabilityCriterion::NoFatalFault);
        MissingSink sink(&row.missing_fields, &verdict.missing_fields);
        std::string exit_class;
        bool device_lost = false;
        const bool has_exit = sink.String(boot, "exit_class", "boot_report.exit_class", &exit_class);
        const bool has_lost = sink.Bool(boot, "device_lost", "boot_report.device_lost", &device_lost);
        const Json* fault = Member(boot, "fault");
        const bool fault_recorded =
            fault != nullptr && fault->type != Json::Type::kNull &&
            !(fault->type == Json::Type::kString && fault->text.empty());
        if (!has_exit || !has_lost) {
            row.detail = "the boot report is missing its exit class or device-lost flag";
        } else if (exit_class != "clean") {
            row.detail = "the run exited as " + exit_class;
        } else if (device_lost) {
            row.detail = "the device was lost during the run";
        } else if (fault_recorded) {
            row.detail = "a fault was recorded during the run";
        } else {
            row.passed = true;
            row.detail = "exit_class=clean, device_lost=false, no fault recorded";
        }
        verdict.criteria.push_back(std::move(row));
    }

    // 5. input_present. Input evidence is present. When the `input` object also
    //    carries latency samples (`latency_sample_count` and `max_latency_frames`,
    //    the latter at top level or under `high_water`), `max_latency_frames` must
    //    not exceed the tier's input latency budget (`kMaxInputLatencyFrames`,
    //    documented in docs/TITLE_BRINGUP.md). A legacy record whose `input` object
    //    carries only `present` keeps the old pass on presence and names the absent
    //    latency fields in the detail instead of failing (issue #949).
    {
        PlayabilityCriterionResult row = NewResult(PlayabilityCriterion::InputPresent);
        MissingSink sink(&row.missing_fields, &verdict.missing_fields);
        bool present = false;
        if (!sink.Bool(input, "present", "input.present", &present)) {
            row.detail = "the record states no input evidence";
        } else if (!present) {
            row.detail = "the run recorded no input";
        } else {
            const Json* latency_count = Member(input, "latency_sample_count");
            const Json* max_latency = Member(input, "max_latency_frames");
            const Json* high_water = Member(input, "high_water");
            const Json* high_water_max_latency =
                IsType(high_water, Json::Type::kObject)
                    ? high_water->Find("max_latency_frames")
                    : nullptr;
            const bool has_sample_count = latency_count != nullptr;
            const bool max_latency_top_level = max_latency != nullptr;
            const bool has_max_latency =
                max_latency_top_level || high_water_max_latency != nullptr;
            const Json* max_latency_object =
                max_latency_top_level ? input : high_water;
            const char* max_latency_path = max_latency_top_level
                ? "input.max_latency_frames"
                : "input.high_water.max_latency_frames";
            if (!has_sample_count && !has_max_latency) {
                row.passed = true;
                row.detail = "input evidence is present (latency_sample_count and "
                             "max_latency_frames absent; latency not judged)";
            } else {
                double sample_count = 0.0;
                double max_frames = 0.0;
                bool count_ok = true;
                bool max_ok = true;
                if (has_sample_count) {
                    count_ok = sink.Count(input, "latency_sample_count",
                                          "input.latency_sample_count",
                                          &sample_count);
                }
                if (has_max_latency) {
                    max_ok = sink.Number(max_latency_object, "max_latency_frames",
                                         max_latency_path, &max_frames);
                }
                if (!count_ok || !max_ok) {
                    row.passed = false;
                    row.detail = "input latency members are missing or invalid: " +
                                 Join(row.missing_fields, ", ");
                } else if (has_sample_count && sample_count == 0.0) {
                    row.passed = true;
                    row.detail = "input evidence is present (latency_sample_count is 0; "
                                 "no latency samples)";
                } else if (has_sample_count && has_max_latency &&
                           sample_count > 0.0) {
                    const double budget = kMaxInputLatencyFrames;
                    if (max_frames > budget) {
                        row.passed = false;
                        row.detail = "input max latency " + FormatBytes(max_frames) +
                                     " frames exceeds the " + verdict.tier +
                                     " tier budget of " + FormatNumber(budget) +
                                     " frames (latency_sample_count=" +
                                     FormatBytes(sample_count) + ")";
                    } else {
                        row.passed = true;
                        row.detail = "input evidence is present within the " +
                                     verdict.tier + " tier latency budget: " +
                                     "max_latency_frames=" + FormatBytes(max_frames) +
                                     " frames, latency_sample_count=" +
                                     FormatBytes(sample_count) + ", budget=" +
                                     FormatNumber(budget) + " frames";
                    }
                } else {
                    row.passed = true;
                    row.detail = "input evidence is present (latency_sample_count and "
                                 "max_latency_frames not both present; latency not judged)";
                }
            }
        }
        verdict.criteria.push_back(std::move(row));
    }

    // 6. audio_present. Audio evidence is present. An audio object that also
    //    carries the AV-sync quality members (`within_budget`, the failure
    //    counters `failure_count`, `underrun_events` and `overrun_events`, and
    //    the optional `worst_drift_samples`) is judged on alignment too: the
    //    budget flag must be true and the failure count zero, and the detail
    //    names the worst drift and the starvation counts. A legacy record that
    //    carries only `present` keeps the old pass on presence and names the
    //    absent quality fields in the detail instead of failing (issue #948).
    {
        PlayabilityCriterionResult row = NewResult(PlayabilityCriterion::AudioPresent);
        MissingSink sink(&row.missing_fields, &verdict.missing_fields);
        bool present = false;
        if (!sink.Bool(audio, "present", "audio.present", &present)) {
            row.detail = "the record states no audio evidence";
        } else if (!present) {
            row.detail = "the run recorded no audio";
        } else {
            const bool has_budget = Member(audio, "within_budget") != nullptr;
            const bool has_failures = Member(audio, "failure_count") != nullptr;
            const bool has_underruns = Member(audio, "underrun_events") != nullptr;
            const bool has_overruns = Member(audio, "overrun_events") != nullptr;
            const bool has_drift = Member(audio, "worst_drift_samples") != nullptr;
            if (!has_budget && !has_failures && !has_underruns && !has_overruns && !has_drift) {
                row.passed = true;
                row.detail =
                    "audio evidence is present (legacy record: audio.within_budget, "
                    "audio.failure_count, audio.underrun_events, audio.overrun_events and "
                    "audio.worst_drift_samples absent; sync quality not judged)";
            } else {
                bool within_budget = false;
                double failure_count = 0.0;
                double underruns = 0.0;
                double overruns = 0.0;
                double drift = 0.0;
                const bool budget_ok =
                    sink.Bool(audio, "within_budget", "audio.within_budget", &within_budget);
                const bool failures_ok =
                    sink.Count(audio, "failure_count", "audio.failure_count", &failure_count);
                const bool underruns_ok =
                    sink.Count(audio, "underrun_events", "audio.underrun_events", &underruns);
                const bool overruns_ok =
                    sink.Count(audio, "overrun_events", "audio.overrun_events", &overruns);
                const bool drift_ok =
                    !has_drift ||
                    sink.SignedWhole(audio, "worst_drift_samples",
                                     "audio.worst_drift_samples", &drift);
                if (!budget_ok || !failures_ok || !underruns_ok || !overruns_ok || !drift_ok) {
                    row.passed = false;
                    row.detail = "the audio sync quality members are missing or invalid: " +
                                 Join(row.missing_fields, ", ");
                } else {
                    const std::string drift_text =
                        has_drift ? FormatBytes(drift) + " samples" : std::string("not recorded");
                    const std::string counts = "worst drift " + drift_text + ", underruns " +
                                               FormatBytes(underruns) + ", overruns " +
                                               FormatBytes(overruns);
                    if (!within_budget || failure_count > 0.0) {
                        row.passed = false;
                        std::string why = "audio is outside its sync budget: ";
                        if (!within_budget) {
                            why += "within_budget=false";
                        }
                        if (failure_count > 0.0) {
                            if (!within_budget) {
                                why += ", ";
                            }
                            why += "failure_count=" + FormatBytes(failure_count);
                        }
                        row.detail = why + "; " + counts;
                    } else {
                        row.passed = true;
                        row.detail = "audio evidence is present within its sync budget: " +
                                     counts + ", failure_count=0";
                    }
                }
            }
        }
        verdict.criteria.push_back(std::move(row));
    }

    // 7. save_present: save evidence is present and both the read-back and the
    //    restart round-trip checks passed. An absent `save` member or one of
    //    the wrong type fails this criterion naming every field it needed.
    {
        PlayabilityCriterionResult row = NewResult(PlayabilityCriterion::SavePresent);
        MissingSink sink(&row.missing_fields, &verdict.missing_fields);
        bool present = false;
        bool readback_ok = false;
        bool restart_ok = false;
        const bool has_present = sink.Bool(save, "present", "save.present", &present);
        const bool has_readback = sink.Bool(save, "readback_ok", "save.readback_ok", &readback_ok);
        const bool has_restart = sink.Bool(save, "restart_ok", "save.restart_ok", &restart_ok);
        if (!has_present || !has_readback || !has_restart) {
            row.detail = "the save evidence is missing or invalid";
        } else if (!present) {
            row.detail = "the run recorded no save activity";
        } else if (!readback_ok && !restart_ok) {
            row.detail = "no written save was read back identically";
        } else if (!readback_ok) {
            row.detail = "the save was not read back identically";
        } else if (!restart_ok) {
            row.detail = "a fresh provider on the same root did not read the save back identically";
        } else {
            row.passed = true;
            row.detail = "save written and read back identically, restart round trip passed";
        }
        verdict.criteria.push_back(std::move(row));
    }

    // 8. memory_headroom: measured peak commit inside the run's memory budget,
    // the VRAM band `budget_status` is not `fail`, a `memory.growth` report at
    // or above the documented minimum sample count does not flag growth, and a
    // run longer than kPlayabilityMemoryGrowthRequiredSeconds carries the
    // growth object. The frame-pacing criterion slice of issue #741 landed
    // before this memory slice in this source.
    {
        PlayabilityCriterionResult row = NewResult(PlayabilityCriterion::MemoryHeadroom);
        MissingSink sink(&row.missing_fields, &verdict.missing_fields);
        bool measured = false;
        double peak = 0.0;
        double budget = 0.0;
        std::string budget_status;
        const bool has_measured =
            sink.Bool(memory, "measured", "memory.measured", &measured);
        bool has_peak =
            sink.Number(memory, "peak_commit_bytes", "memory.peak_commit_bytes", &peak);
        if (has_peak && peak < 0.0) {
            sink.Add("memory.peak_commit_bytes");
            has_peak = false;
        }
        bool has_budget =
            sink.Number(memory, "budget_bytes", "memory.budget_bytes", &budget);
        if (has_budget && budget <= 0.0) {
            sink.Add("memory.budget_bytes");
            has_budget = false;
        }
        bool has_status =
            sink.String(memory, "budget_status", "memory.budget_status", &budget_status);
        if (has_status && budget_status != "pass" && budget_status != "warn" &&
            budget_status != "fail") {
            sink.Add("memory.budget_status");
            has_status = false;
        }

        // The run is long when its sustained window exceeds the documented
        // threshold. A missing or non-numeric sustained.seconds is already
        // named by sustained_frame_rate; here it means the run is not known to
        // be long.
        double sustained_seconds = 0.0;
        const Json* const sustained_seconds_value = Member(sustained, "seconds");
        const bool has_sustained_seconds =
            IsType(sustained_seconds_value, Json::Type::kNumber) &&
            std::isfinite(sustained_seconds_value->number);
        if (has_sustained_seconds) {
            sustained_seconds = sustained_seconds_value->number;
        }
        const bool long_run =
            has_sustained_seconds && sustained_seconds > kPlayabilityMemoryGrowthRequiredSeconds;

        std::string why;
        auto append_reason = [&why](const std::string& reason) {
            if (!why.empty()) {
                why += "; ";
            }
            why += reason;
        };
        if (!has_measured || !has_peak || !has_budget) {
            append_reason("the memory section is missing a measured peak or budget");
        }
        if (!has_status) {
            append_reason("memory.budget_status is missing or invalid");
        }
        if (has_measured && !measured) {
            append_reason("memory was not measured on this run");
        }
        if (has_peak && has_budget && peak > budget) {
            append_reason("peak commit " + FormatBytes(peak) + " bytes exceeds the memory budget " +
                          FormatBytes(budget) + " bytes by " + FormatBytes(peak - budget) +
                          " bytes");
        }
        if (has_status && budget_status == "fail") {
            append_reason("memory.budget_status is fail");
        }

        bool growth_ok = true;
        double growth_samples = 0.0;
        bool growth_detected = false;
        const Json* const growth = Member(memory, "growth");
        if (IsType(growth, Json::Type::kObject)) {
            const bool has_samples =
                sink.Count(growth, "samples", "memory.growth.samples", &growth_samples);
            const bool has_detected = sink.Bool(growth, "growth_detected",
                                               "memory.growth.growth_detected", &growth_detected);
            if (!has_samples || !has_detected) {
                growth_ok = false;
                append_reason("memory.growth is missing valid samples or growth_detected");
            } else if (growth_samples >= static_cast<double>(kPlayabilityMemoryGrowthMinSamples) &&
                       growth_detected) {
                growth_ok = false;
                append_reason("memory.growth.growth_detected is true at memory.growth.samples=" +
                              FormatBytes(growth_samples) + " (minimum " +
                              FormatBytes(static_cast<double>(kPlayabilityMemoryGrowthMinSamples)) +
                              " samples)");
            }
        } else if (IsType(memory, Json::Type::kObject) && memory->Find("growth") != nullptr) {
            growth_ok = false;
            sink.Add("memory.growth");
            sink.Add("memory.growth.samples");
            sink.Add("memory.growth.growth_detected");
            append_reason("memory.growth is not an object");
        } else if (long_run) {
            growth_ok = false;
            sink.Add("memory.growth");
            sink.Add("memory.growth.samples");
            sink.Add("memory.growth.growth_detected");
            append_reason("a run longer than " +
                          FormatNumber(kPlayabilityMemoryGrowthRequiredSeconds) +
                          " s requires memory.growth");
        }

        if (!why.empty() || !growth_ok || !row.missing_fields.empty()) {
            if (why.empty()) {
                why = "the memory evidence is incomplete";
            }
            row.passed = false;
            row.detail = why;
        } else {
            row.passed = true;
            row.detail = "peak commit " + FormatBytes(peak) + " bytes within budget " +
                         FormatBytes(budget) + " bytes (headroom " + FormatBytes(budget - peak) +
                         " bytes); memory.budget_status=" + budget_status +
                         (IsType(growth, Json::Type::kObject)
                              ? "; memory.growth samples=" + FormatBytes(growth_samples) +
                                    ", growth_detected=" + (growth_detected ? "true" : "false")
                              : "; memory.growth absent");
        }
        verdict.criteria.push_back(std::move(row));
    }

    // 9. evidence_completeness: every required field was present and valid.
    {
        PlayabilityCriterionResult row = NewResult(PlayabilityCriterion::EvidenceCompleteness);
        if (!title_ok) {
            if (std::find(verdict.missing_fields.begin(), verdict.missing_fields.end(),
                          "title_id") == verdict.missing_fields.end()) {
                verdict.missing_fields.push_back("title_id");
            }
        }
        row.missing_fields = verdict.missing_fields;
        row.passed = row.missing_fields.empty();
        row.detail = row.passed
                         ? "every required evidence field is present"
                         : std::to_string(row.missing_fields.size()) +
                               " required evidence field(s) missing or invalid: " +
                               Join(row.missing_fields, ", ");
        verdict.criteria.push_back(std::move(row));
    }

    std::vector<std::string> failed;
    for (const PlayabilityCriterionResult& row : verdict.criteria) {
        if (!row.passed) {
            failed.push_back(row.name);
        }
    }
    if (failed.empty()) {
        verdict.status = PlayabilityStatus::kPass;
        verdict.summary = "playable: all " + std::to_string(verdict.criteria.size()) +
                          " criteria passed at the " + verdict.tier + " tier";
    } else {
        verdict.status = PlayabilityStatus::kCriteriaFailed;
        verdict.summary = "not playable: " + std::to_string(failed.size()) +
                          " criterion(s) failed (" + Join(failed, ", ") + ")";
    }
    return verdict;
}

std::string PlayabilityVerdictJson(const PlayabilityVerdict& verdict) {
    Json root = Json::MakeObject();
    root.Set("schema", Json::MakeString(kPlayabilityVerdictSchema));
    root.Set("passed", Json::MakeBool(verdict.passed()));
    root.Set("status", Json::MakeString(StatusName(verdict.status)));
    if (!verdict.error.empty()) {
        root.Set("error", Json::MakeString(verdict.error));
    }
    root.Set("title_id", Json::MakeString(verdict.title_id));
    root.Set("tier", Json::MakeString(verdict.tier));
    root.Set("tier_floor_fps", Json::MakeNumber(verdict.tier_floor_fps));
    Json criteria = Json::MakeArray();
    for (const PlayabilityCriterionResult& row : verdict.criteria) {
        Json item = Json::MakeObject();
        item.Set("name", Json::MakeString(row.name));
        item.Set("passed", Json::MakeBool(row.passed));
        item.Set("detail", Json::MakeString(row.detail));
        Json missing = Json::MakeArray();
        for (const std::string& field : row.missing_fields) {
            missing.Push(Json::MakeString(field));
        }
        item.Set("missing_fields", std::move(missing));
        criteria.Push(std::move(item));
    }
    root.Set("criteria", std::move(criteria));
    Json missing = Json::MakeArray();
    for (const std::string& field : verdict.missing_fields) {
        missing.Push(Json::MakeString(field));
    }
    root.Set("missing_fields", std::move(missing));
    root.Set("summary", Json::MakeString(verdict.summary));
    return root.Dump();
}

std::string PlayabilityVerdictText(const PlayabilityVerdict& verdict) {
    std::string text = "playability verdict: ";
    if (verdict.status == PlayabilityStatus::kRefused) {
        text += "REFUSED\n";
        text += "error: " + verdict.error + "\n";
        text += "summary: " + verdict.summary + "\n";
        return text;
    }
    text += verdict.status == PlayabilityStatus::kPass ? "PASS\n" : "FAIL\n";
    text += "schema: " + verdict.schema + "\n";
    text += "title_id: " + (verdict.title_id.empty() ? std::string("(missing)") : verdict.title_id) +
            "\n";
    text += "tier: " + verdict.tier + " (sustained floor " +
            FormatNumber(verdict.tier_floor_fps) + " fps)\n";
    for (const PlayabilityCriterionResult& row : verdict.criteria) {
        text += row.name + ": " + (row.passed ? "PASS - " : "FAIL - ") + row.detail + "\n";
        if (row.criterion == PlayabilityCriterion::EvidenceCompleteness) {
            continue;
        }
        for (const std::string& field : row.missing_fields) {
            text += "  missing: " + field + "\n";
        }
    }
    if (!verdict.missing_fields.empty()) {
        text += "missing fields: " + Join(verdict.missing_fields, ", ") + "\n";
    }
    text += "summary: " + verdict.summary + "\n";
    return text;
}

int RunPlayabilityVerifyCli(int argc, char** argv, std::string* out, std::string* err) {
    std::string evidence_path;
    std::string json_path;
    for (int index = 1; index < argc; ++index) {
        const std::string arg = argv[index];
        if (arg == "--help" || arg == "-h") {
            *out += UsageText();
            return 0;
        }
        if (arg == "--json") {
            if (index + 1 >= argc) {
                *err += "blackwall_playability_verify: --json needs a path\n";
                *err += UsageText();
                return 3;
            }
            json_path = argv[++index];
            continue;
        }
        if (!arg.empty() && arg[0] == '-') {
            *err += "blackwall_playability_verify: unknown option '" + arg + "'\n";
            *err += UsageText();
            return 3;
        }
        if (!evidence_path.empty()) {
            *err += "blackwall_playability_verify: unexpected argument '" + arg + "'\n";
            *err += UsageText();
            return 3;
        }
        evidence_path = arg;
    }
    if (evidence_path.empty()) {
        *err += "blackwall_playability_verify: no evidence file given\n";
        *err += UsageText();
        return 3;
    }

    std::ifstream file(evidence_path, std::ios::binary);
    if (!file) {
        *err += "blackwall_playability_verify: cannot read '" + evidence_path + "'\n";
        return 3;
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    if (file.bad() || buffer.bad()) {
        *err += "blackwall_playability_verify: error reading '" + evidence_path + "'\n";
        return 3;
    }
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(buffer.str());
    *out += PlayabilityVerdictText(verdict);
    if (!json_path.empty()) {
        const std::string json = PlayabilityVerdictJson(verdict) + "\n";
        if (json_path == "-") {
            *out += json;
        } else {
            std::ofstream json_file(json_path, std::ios::binary);
            json_file << json;
            json_file.flush();
            if (!json_file) {
                *err += "blackwall_playability_verify: cannot write '" + json_path + "'\n";
                return 3;
            }
        }
    }
    return verdict.ExitCode();
}

}  // namespace blackwall::bench
