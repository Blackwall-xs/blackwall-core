// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #562: the Stage 4 playability acceptance criteria and the run evidence
// verifier.
//
// Device-free and offline. The cases cover: the passing fixture, the failing
// criteria (the boot report fields are shared by `boot`, `first_frame` and
// `no_fatal_fault`, so a missing boot report fails those together), both
// generic budget tiers and their floors, the sustained window minimum, a
// malformed record, an unknown evidence schema tag, an unknown boot report
// schema tag and an unknown tier id, unknown members ignored, a non-object
// `boot_report` judged rather than refused, fractional and negative numbers
// named as invalid fields, the named missing fields, the AV-sync quality rule
// of issue #948 in `audio_present` (budget flag and failure count judged when
// the quality members are carried, legacy presence-only records kept passing),
// and the CLI exit codes driven both in-process and through the built
// `blackwall_playability_verify` executable.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <vector>

#include "blackwall/bench/playability.h"
#include "sx_check.h"

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/wait.h>
#endif

namespace {

using blackwall::bench::kPlayabilityBootReportSchema;
using blackwall::bench::kPlayabilityEvidenceSchema;
using blackwall::bench::kPlayabilityMemoryGrowthMinSamples;
using blackwall::bench::kPlayabilityMemoryGrowthRequiredSeconds;
using blackwall::bench::kPlayabilitySustainedWindowSeconds;
using blackwall::bench::kPlayabilityVerdictSchema;
using blackwall::bench::ParsePlayabilityTier;
using blackwall::bench::PlayabilityCriterion;
using blackwall::bench::PlayabilityCriterionName;
using blackwall::bench::PlayabilityCriterionResult;
using blackwall::bench::PlayabilityStatus;
using blackwall::bench::PlayabilityTier;
using blackwall::bench::PlayabilityTierFloorFps;
using blackwall::bench::PlayabilityTierName;
using blackwall::bench::PlayabilityVerdict;
using blackwall::bench::PlayabilityVerdictJson;
using blackwall::bench::PlayabilityVerdictText;
using blackwall::bench::RunPlayabilityVerifyCli;
using blackwall::bench::VerifyPlayabilityEvidence;

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

const PlayabilityCriterionResult& Row(const PlayabilityVerdict& verdict,
                                      PlayabilityCriterion criterion) {
    const PlayabilityCriterionResult* row = verdict.Find(criterion);
    SX_REQUIRE(row != nullptr);
    return *row;
}

bool RowPassed(const PlayabilityVerdict& verdict, PlayabilityCriterion criterion) {
    return Row(verdict, criterion).passed;
}

bool HasMissing(const PlayabilityVerdict& verdict, const std::string& field) {
    for (const std::string& name : verdict.missing_fields) {
        if (name == field) {
            return true;
        }
    }
    return false;
}

std::string Number(double value) {
    char buffer[48];
    if (value == static_cast<double>(static_cast<long long>(value))) {
        std::snprintf(buffer, sizeof(buffer), "%.0f", value);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%.10g", value);
    }
    return buffer;
}

// A run evidence record whose members all start at the passing fixture's value;
// a case overrides or drops the one member it is about.
struct Evidence {
    std::string schema = kPlayabilityEvidenceSchema;
    bool include_title = true;
    std::string title_id = "synthetic-playable-run";
    bool include_tier = true;
    std::string tier = "60fps";
    bool include_boot_report = true;
    bool boot_report_raw = false;
    std::string boot_report_literal = "null";
    std::string boot_schema = kPlayabilityBootReportSchema;
    bool include_exit_class = true;
    std::string exit_class = "clean";
    bool include_frames_presented = true;
    double frames_presented = 3600.0;
    bool include_device_lost = true;
    bool device_lost = false;
    bool include_fault = true;
    bool fault_is_null = true;
    std::string fault;
    bool include_sustained = true;
    double presented_fps = 60.2;
    double sustained_seconds = kPlayabilitySustainedWindowSeconds;
    bool include_pacing = true;
    double pacing_p95_us = 16500.0;
    double pacing_p99_us = 18000.0;
    double pacing_hitches = 0.0;
    double pacing_frames = 3600.0;
    double pacing_seconds = kPlayabilitySustainedWindowSeconds;
    bool include_pacing_gpu_p95 = false;
    double pacing_gpu_p95_us = 20000.0;
    bool include_input = true;
    bool input_present = true;
    bool include_input_latency = true;
    double latency_sample_count = 5.0;
    double max_latency_frames = 1.0;
    bool latency_top_level = true;
    bool include_audio = true;
    bool audio_present = true;
    bool audio_raw = false;
    std::string audio_literal;
    bool include_save = true;
    bool save_present = true;
    bool save_readback_ok = true;
    bool save_restart_ok = true;
    bool include_memory = true;
    bool memory_measured = true;
    double peak_commit_bytes = 3435973836.0;
    double budget_bytes = 8589934592.0;
    bool include_memory_budget_status = true;
    std::string memory_budget_status = "pass";
    bool include_memory_growth = false;
    bool memory_growth_raw = false;
    std::string memory_growth_literal = "null";
    bool include_growth_samples = true;
    double growth_samples = 0.0;
    bool include_growth_detected = true;
    bool growth_detected = false;

    std::string Build() const {
        std::string json = "{\"schema\":\"" + schema + "\"";
        if (include_title) {
            json += ",\"title_id\":\"" + title_id + "\"";
        }
        if (include_tier) {
            json += ",\"tier\":\"" + tier + "\"";
        }
        if (include_boot_report && boot_report_raw) {
            json += ",\"boot_report\":" + boot_report_literal;
        } else if (include_boot_report) {
            json += ",\"boot_report\":{\"schema\":\"" + boot_schema + "\"";
            if (include_exit_class) {
                json += ",\"exit_class\":\"" + exit_class + "\"";
            }
            if (include_frames_presented) {
                json += ",\"frames_presented\":" + Number(frames_presented);
            }
            if (include_device_lost) {
                json += std::string(",\"device_lost\":") + (device_lost ? "true" : "false");
            }
            if (include_fault) {
                json += fault_is_null ? ",\"fault\":null" : ",\"fault\":\"" + fault + "\"";
            }
            json += "}";
        }
        if (include_sustained) {
            json += ",\"sustained\":{\"presented_fps\":" + Number(presented_fps) +
                    ",\"seconds\":" + Number(sustained_seconds) + "}";
        }
        if (include_pacing) {
            json += ",\"pacing\":{\"p95_us\":" + Number(pacing_p95_us) +
                    ",\"p99_us\":" + Number(pacing_p99_us) +
                    ",\"hitches\":" + Number(pacing_hitches) +
                    ",\"frames\":" + Number(pacing_frames) +
                    ",\"seconds\":" + Number(pacing_seconds);
            if (include_pacing_gpu_p95) {
                json += ",\"gpu_p95_us\":" + Number(pacing_gpu_p95_us);
            }
            json += "}";
        }
        if (include_input) {
            json += std::string(",\"input\":{\"present\":") +
                    (input_present ? "true" : "false");
            if (include_input_latency) {
                if (latency_top_level) {
                    json += ",\"latency_sample_count\":" + Number(latency_sample_count) +
                            ",\"max_latency_frames\":" + Number(max_latency_frames);
                } else {
                    json += ",\"high_water\":{\"max_latency_frames\":" +
                            Number(max_latency_frames) +
                            "},\"latency_sample_count\":" + Number(latency_sample_count);
                }
            }
            json += "}";
        }
        if (include_audio) {
            if (audio_raw) {
                json += ",\"audio\":" + audio_literal;
            } else {
                json += std::string(",\"audio\":{\"present\":") +
                        (audio_present ? "true" : "false") + "}";
            }
        }
        if (include_save) {
            json += std::string(",\"save\":{\"schema\":\"blackwall.save-evidence/1\",") +
                    "\"key\":\"save-0123456789abcdef\",\"present\":" +
                    (save_present ? "true" : "false") +
                    ",\"write_count\":2,\"readback_count\":2,\"bytes_written\":4096," +
                    "\"sequence\":6,\"readback_ok\":" +
                    (save_readback_ok ? "true" : "false") + ",\"restart_ok\":" +
                    (save_restart_ok ? "true" : "false") + "}";
        }
        if (include_memory) {
            json += std::string(",\"memory\":{\"measured\":") +
                    (memory_measured ? "true" : "false") +
                    ",\"peak_commit_bytes\":" + Number(peak_commit_bytes) +
                    ",\"budget_bytes\":" + Number(budget_bytes);
            if (include_memory_budget_status) {
                json += ",\"budget_status\":\"" + memory_budget_status + "\"";
            }
            if (include_memory_growth) {
                if (memory_growth_raw) {
                    json += ",\"growth\":" + memory_growth_literal;
                } else {
                    json += ",\"growth\":{";
                    bool wrote = false;
                    if (include_growth_samples) {
                        json += "\"samples\":" + Number(growth_samples);
                        wrote = true;
                    }
                    if (include_growth_detected) {
                        if (wrote) {
                            json += ",";
                        }
                        json += std::string("\"growth_detected\":") +
                                (growth_detected ? "true" : "false");
                    }
                    json += "}";
                }
            }
            json += "}";
        }
        json += "}";
        return json;
    }
};

std::string FixturePath() {
    return std::string(BLACKWALL_SOURCE_DIR) +
           "/tests/fixtures/playability-evidence-pass.json";
}

std::string ReadFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    SX_REQUIRE(file.good());
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

std::string BuildPath(const char* name) {
    return (std::filesystem::path(BLACKWALL_BINARY_DIR) / name).string();
}

void WriteFile(const std::string& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary);
    file << text;
    SX_REQUIRE(file.good());
}

int RunCli(const std::vector<std::string>& args, std::string* out, std::string* err) {
    std::vector<std::string> storage = args;
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>("blackwall_playability_verify"));
    for (std::string& arg : storage) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    out->clear();
    err->clear();
    return RunPlayabilityVerifyCli(static_cast<int>(argv.size() - 1), argv.data(), out, err);
}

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

std::string ToolPath() {
#if defined(_WIN32)
    return BuildPath("blackwall_playability_verify.exe");
#else
    return BuildPath("blackwall_playability_verify");
#endif
}

void TestPassingFixture() {
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(ReadFile(FixturePath()));
    SX_REQUIRE(verdict.status == PlayabilityStatus::kPass);
    SX_REQUIRE(verdict.passed());
    SX_REQUIRE(verdict.ExitCode() == 0);
    SX_REQUIRE(verdict.criteria.size() == 10);
    SX_REQUIRE(verdict.missing_fields.empty());
    SX_REQUIRE(verdict.title_id == "synthetic-playable-run");
    SX_REQUIRE(verdict.tier == "60fps");
    SX_REQUIRE(verdict.tier_floor_fps == 60.0);
    SX_REQUIRE(Contains(verdict.summary, "playable"));
    const PlayabilityCriterion all[] = {
        PlayabilityCriterion::Boot,
        PlayabilityCriterion::FirstFrame,
        PlayabilityCriterion::SustainedFrameRate,
        PlayabilityCriterion::FramePacing,
        PlayabilityCriterion::NoFatalFault,
        PlayabilityCriterion::InputPresent,
        PlayabilityCriterion::AudioPresent,
        PlayabilityCriterion::SavePresent,
        PlayabilityCriterion::MemoryHeadroom,
        PlayabilityCriterion::EvidenceCompleteness,
    };
    for (PlayabilityCriterion criterion : all) {
        SX_REQUIRE(RowPassed(verdict, criterion));
        SX_REQUIRE(Row(verdict, criterion).name == PlayabilityCriterionName(criterion));
        SX_REQUIRE(Row(verdict, criterion).missing_fields.empty());
    }

    const std::string json = PlayabilityVerdictJson(verdict);
    SX_REQUIRE(Contains(json, std::string("\"schema\":\"") + kPlayabilityVerdictSchema + "\""));
    SX_REQUIRE(Contains(json, "\"passed\":true"));
    SX_REQUIRE(Contains(json, "\"status\":\"pass\""));
    SX_REQUIRE(Contains(json, "\"name\":\"sustained_frame_rate\""));
    const std::string text = PlayabilityVerdictText(verdict);
    SX_REQUIRE(Contains(text, "playability verdict: PASS"));
    SX_REQUIRE(Contains(text, "boot: PASS"));
    SX_REQUIRE(Contains(text, "frame_pacing: PASS"));
    SX_REQUIRE(Contains(text, "save_present: PASS"));
    SX_REQUIRE(Contains(text, "evidence_completeness: PASS"));
    SX_REQUIRE(Contains(text, "tier: 60fps"));
    // The passing fixture carries the AV-sync quality members, so the audio
    // criterion judges its budget and names the drift and starvation counts.
    const PlayabilityCriterionResult& audio_row =
        Row(verdict, PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(Contains(audio_row.detail, "within its sync budget"));
    SX_REQUIRE(Contains(audio_row.detail, "worst drift 1 samples"));
    SX_REQUIRE(Contains(audio_row.detail, "underruns 0"));
    SX_REQUIRE(Contains(audio_row.detail, "overruns 0"));
}

// Builds an audio member in the blackwall.av-sync.evidence/1 shape.
std::string AudioQuality(bool within_budget, double failure_count, double underrun_events,
                         double overrun_events, double worst_drift_samples) {
    return std::string("{\"present\":true,\"within_budget\":") +
           (within_budget ? "true" : "false") +
           ",\"failure_count\":" + Number(failure_count) +
           ",\"underrun_events\":" + Number(underrun_events) +
           ",\"overrun_events\":" + Number(overrun_events) +
           ",\"worst_drift_samples\":" + Number(worst_drift_samples) + "}";
}

std::vector<std::string> FailedCriteria(const PlayabilityVerdict& verdict) {
    std::vector<std::string> failed;
    for (const PlayabilityCriterionResult& row : verdict.criteria) {
        if (!row.passed) {
            failed.push_back(row.name);
        }
    }
    return failed;
}

void TestAudioSyncQuality() {
    // Issue #948: an audio object that carries the AV-sync quality members is
    // judged on its budget flag and failure count, and the detail names the
    // worst drift and the starvation counts.
    Evidence inside;
    inside.audio_raw = true;
    inside.audio_literal = AudioQuality(true, 0.0, 0.0, 0.0, 4.0);
    const PlayabilityVerdict inside_verdict = VerifyPlayabilityEvidence(inside.Build());
    SX_REQUIRE(inside_verdict.status == PlayabilityStatus::kPass);
    SX_REQUIRE(inside_verdict.passed());
    SX_REQUIRE(inside_verdict.missing_fields.empty());
    const PlayabilityCriterionResult& inside_row =
        Row(inside_verdict, PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(inside_row.passed);
    SX_REQUIRE(Contains(inside_row.detail, "within its sync budget"));
    SX_REQUIRE(Contains(inside_row.detail, "worst drift 4 samples"));
    SX_REQUIRE(Contains(inside_row.detail, "underruns 0"));
    SX_REQUIRE(Contains(inside_row.detail, "overruns 0"));
    SX_REQUIRE(Contains(inside_row.detail, "failure_count=0"));

    // Allowed underruns (a budget above zero) still pass while within budget,
    // and a negative signed drift is named as measured.
    Evidence allowed_underruns;
    allowed_underruns.audio_raw = true;
    allowed_underruns.audio_literal = AudioQuality(true, 0.0, 2.0, 0.0, -2.0);
    const PlayabilityVerdict allowed_verdict =
        VerifyPlayabilityEvidence(allowed_underruns.Build());
    SX_REQUIRE(allowed_verdict.passed());
    SX_REQUIRE(Contains(Row(allowed_verdict, PlayabilityCriterion::AudioPresent).detail,
                        "underruns 2"));
    SX_REQUIRE(Contains(Row(allowed_verdict, PlayabilityCriterion::AudioPresent).detail,
                        "worst drift -2 samples"));

    // within_budget false fails naming the drift and starvation counts.
    Evidence over_budget;
    over_budget.audio_raw = true;
    over_budget.audio_literal = AudioQuality(false, 1.0, 1.0, 0.0, 120.0);
    const PlayabilityVerdict over_verdict = VerifyPlayabilityEvidence(over_budget.Build());
    SX_REQUIRE(over_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(over_verdict.ExitCode() == 1);
    SX_REQUIRE(!RowPassed(over_verdict, PlayabilityCriterion::AudioPresent));
    const PlayabilityCriterionResult& over_row =
        Row(over_verdict, PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(Contains(over_row.detail, "within_budget=false"));
    SX_REQUIRE(Contains(over_row.detail, "failure_count=1"));
    SX_REQUIRE(Contains(over_row.detail, "worst drift 120 samples"));
    SX_REQUIRE(Contains(over_row.detail, "underruns 1"));
    SX_REQUIRE(over_row.missing_fields.empty());
    SX_REQUIRE(RowPassed(over_verdict, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(Contains(over_verdict.summary, "audio_present"));
    const std::vector<std::string> over_failed = FailedCriteria(over_verdict);
    SX_REQUIRE(over_failed.size() == 1);
    SX_REQUIRE(over_failed[0] == "audio_present");

    // A nonzero failure count fails even when the budget flag says true.
    Evidence counters;
    counters.audio_raw = true;
    counters.audio_literal = AudioQuality(true, 3.0, 0.0, 0.0, 7.0);
    const PlayabilityVerdict counters_verdict = VerifyPlayabilityEvidence(counters.Build());
    SX_REQUIRE(counters_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(counters_verdict, PlayabilityCriterion::AudioPresent));
    SX_REQUIRE(Contains(Row(counters_verdict, PlayabilityCriterion::AudioPresent).detail,
                        "failure_count=3"));
    SX_REQUIRE(Contains(Row(counters_verdict, PlayabilityCriterion::AudioPresent).detail,
                        "worst drift 7 samples"));
    SX_REQUIRE(
        Row(counters_verdict, PlayabilityCriterion::AudioPresent).missing_fields.empty());

    // A drift that is not a whole number is an invalid field.
    Evidence fractional_drift;
    fractional_drift.audio_raw = true;
    fractional_drift.audio_literal = AudioQuality(true, 0.0, 0.0, 0.0, 1.5);
    const PlayabilityVerdict fractional_verdict =
        VerifyPlayabilityEvidence(fractional_drift.Build());
    SX_REQUIRE(!RowPassed(fractional_verdict, PlayabilityCriterion::AudioPresent));
    SX_REQUIRE(HasMissing(fractional_verdict, "audio.worst_drift_samples"));
    SX_REQUIRE(Contains(Row(fractional_verdict, PlayabilityCriterion::AudioPresent).detail,
                        "audio.worst_drift_samples"));

    // A wrong value type fails naming the field, and the field joins the
    // missing union, so evidence_completeness fails with it.
    Evidence wrong_type;
    wrong_type.audio_raw = true;
    wrong_type.audio_literal =
        "{\"present\":true,\"within_budget\":\"yes\",\"failure_count\":0,"
        "\"underrun_events\":0,\"overrun_events\":0,\"worst_drift_samples\":0}";
    const PlayabilityVerdict wrong_verdict = VerifyPlayabilityEvidence(wrong_type.Build());
    SX_REQUIRE(wrong_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(wrong_verdict, PlayabilityCriterion::AudioPresent));
    SX_REQUIRE(HasMissing(wrong_verdict, "audio.within_budget"));
    SX_REQUIRE(Contains(Row(wrong_verdict, PlayabilityCriterion::AudioPresent).detail,
                        "audio.within_budget"));
    SX_REQUIRE(!RowPassed(wrong_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // A negative or fractional count is not a valid failure counter.
    Evidence negative_count;
    negative_count.audio_raw = true;
    negative_count.audio_literal = AudioQuality(true, -1.0, 0.0, 0.0, 0.0);
    const PlayabilityVerdict negative_verdict =
        VerifyPlayabilityEvidence(negative_count.Build());
    SX_REQUIRE(!RowPassed(negative_verdict, PlayabilityCriterion::AudioPresent));
    SX_REQUIRE(HasMissing(negative_verdict, "audio.failure_count"));

    // A record that carries some quality members but not the failure counters
    // is not a legacy record: it fails naming the absent fields.
    Evidence partial;
    partial.audio_raw = true;
    partial.audio_literal = "{\"present\":true,\"within_budget\":true}";
    const PlayabilityVerdict partial_verdict = VerifyPlayabilityEvidence(partial.Build());
    SX_REQUIRE(!RowPassed(partial_verdict, PlayabilityCriterion::AudioPresent));
    SX_REQUIRE(HasMissing(partial_verdict, "audio.failure_count"));
    SX_REQUIRE(HasMissing(partial_verdict, "audio.underrun_events"));
    SX_REQUIRE(HasMissing(partial_verdict, "audio.overrun_events"));
    SX_REQUIRE(Contains(Row(partial_verdict, PlayabilityCriterion::AudioPresent).detail,
                        "audio.failure_count"));

    // A legacy record that carries only the presence flag keeps the old pass
    // and names the absent quality fields in the detail instead of failing.
    Evidence legacy;
    legacy.audio_raw = true;
    legacy.audio_literal = "{\"present\":true}";
    const PlayabilityVerdict legacy_verdict = VerifyPlayabilityEvidence(legacy.Build());
    SX_REQUIRE(legacy_verdict.status == PlayabilityStatus::kPass);
    SX_REQUIRE(legacy_verdict.passed());
    SX_REQUIRE(legacy_verdict.missing_fields.empty());
    const PlayabilityCriterionResult& legacy_row =
        Row(legacy_verdict, PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(legacy_row.passed);
    SX_REQUIRE(Contains(legacy_row.detail, "legacy record"));
    SX_REQUIRE(Contains(legacy_row.detail, "audio.within_budget"));
    SX_REQUIRE(Contains(legacy_row.detail, "audio.failure_count"));
    SX_REQUIRE(Contains(legacy_row.detail, "audio.underrun_events"));
    SX_REQUIRE(Contains(legacy_row.detail, "audio.overrun_events"));
    SX_REQUIRE(RowPassed(legacy_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // Worst drift is optional in the quality path: the counters alone are
    // judged, and the detail says the drift was not recorded.
    Evidence no_drift;
    no_drift.audio_raw = true;
    no_drift.audio_literal =
        "{\"present\":true,\"within_budget\":true,\"failure_count\":0,"
        "\"underrun_events\":0,\"overrun_events\":0}";
    const PlayabilityVerdict no_drift_verdict = VerifyPlayabilityEvidence(no_drift.Build());
    SX_REQUIRE(no_drift_verdict.passed());
    SX_REQUIRE(Contains(Row(no_drift_verdict, PlayabilityCriterion::AudioPresent).detail,
                        "worst drift not recorded"));

    // No audio at all keeps the old failure and detail.
    Evidence no_audio;
    no_audio.audio_present = false;
    const PlayabilityVerdict no_audio_verdict = VerifyPlayabilityEvidence(no_audio.Build());
    SX_REQUIRE(!RowPassed(no_audio_verdict, PlayabilityCriterion::AudioPresent));
    SX_REQUIRE(Contains(Row(no_audio_verdict, PlayabilityCriterion::AudioPresent).detail,
                        "no audio"));
}

void TestTiersAndSustainedFloors() {
    PlayabilityTier tier = PlayabilityTier::k30Fps;
    SX_REQUIRE(ParsePlayabilityTier("30fps", &tier));
    SX_REQUIRE(tier == PlayabilityTier::k30Fps);
    SX_REQUIRE(PlayabilityTierName(tier) == std::string("30fps"));
    SX_REQUIRE(ParsePlayabilityTier("60fps", &tier));
    SX_REQUIRE(tier == PlayabilityTier::k60Fps);
    SX_REQUIRE(PlayabilityTierName(tier) == std::string("60fps"));
    SX_REQUIRE(PlayabilityTierFloorFps(PlayabilityTier::k30Fps) == 30.0);
    SX_REQUIRE(PlayabilityTierFloorFps(PlayabilityTier::k60Fps) == 60.0);
    SX_REQUIRE(!ParsePlayabilityTier("45fps", &tier));
    SX_REQUIRE(!ParsePlayabilityTier("60", &tier));
    SX_REQUIRE(!ParsePlayabilityTier("", &tier));
    SX_REQUIRE(!ParsePlayabilityTier("30fps", nullptr));

    // The 30fps tier passes at 30.2 fps over the full window and fails under its
    // floor; the 60fps tier fails at 45 fps and passes only when it holds its
    // own floor.
    Evidence at_30;
    at_30.tier = "30fps";
    at_30.presented_fps = 30.2;
    const PlayabilityVerdict pass_30 = VerifyPlayabilityEvidence(at_30.Build());
    SX_REQUIRE(pass_30.status == PlayabilityStatus::kPass);
    SX_REQUIRE(pass_30.tier_floor_fps == 30.0);

    Evidence under_30 = at_30;
    under_30.presented_fps = 29.5;
    const PlayabilityVerdict fail_30 = VerifyPlayabilityEvidence(under_30.Build());
    SX_REQUIRE(fail_30.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(fail_30.ExitCode() == 1);
    SX_REQUIRE(!RowPassed(fail_30, PlayabilityCriterion::SustainedFrameRate));
    SX_REQUIRE(Contains(Row(fail_30, PlayabilityCriterion::SustainedFrameRate).detail,
                        "below the 30fps tier floor"));

    Evidence under_60;
    under_60.presented_fps = 45.0;
    const PlayabilityVerdict fail_60 = VerifyPlayabilityEvidence(under_60.Build());
    SX_REQUIRE(fail_60.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(fail_60, PlayabilityCriterion::SustainedFrameRate));
    SX_REQUIRE(RowPassed(fail_60, PlayabilityCriterion::FirstFrame));
    SX_REQUIRE(RowPassed(fail_60, PlayabilityCriterion::NoFatalFault));
    SX_REQUIRE(Contains(fail_60.summary, "sustained_frame_rate"));

    // A fast frame rate measured over a window shorter than the minimum is not
    // a sustained rate.
    Evidence short_window;
    short_window.sustained_seconds = kPlayabilitySustainedWindowSeconds - 10.0;
    const PlayabilityVerdict fail_short = VerifyPlayabilityEvidence(short_window.Build());
    SX_REQUIRE(fail_short.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(fail_short, PlayabilityCriterion::SustainedFrameRate));
    SX_REQUIRE(Contains(Row(fail_short, PlayabilityCriterion::SustainedFrameRate).detail,
                        "shorter than"));
    SX_REQUIRE(RowPassed(fail_short, PlayabilityCriterion::EvidenceCompleteness));
}

void TestFailingBoot() {
    // No boot report at all: the three boot-report criteria fail and name the
    // fields they needed.
    Evidence no_report;
    no_report.include_boot_report = false;
    const PlayabilityVerdict absent = VerifyPlayabilityEvidence(no_report.Build());
    SX_REQUIRE(absent.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(absent.ExitCode() == 1);
    SX_REQUIRE(!RowPassed(absent, PlayabilityCriterion::Boot));
    SX_REQUIRE(!RowPassed(absent, PlayabilityCriterion::FirstFrame));
    SX_REQUIRE(!RowPassed(absent, PlayabilityCriterion::NoFatalFault));
    SX_REQUIRE(HasMissing(absent, "boot_report.exit_class"));
    SX_REQUIRE(HasMissing(absent, "boot_report.frames_presented"));
    SX_REQUIRE(HasMissing(absent, "boot_report.device_lost"));
    SX_REQUIRE(!RowPassed(absent, PlayabilityCriterion::EvidenceCompleteness));

    // An exit class present but not clean: the boot report exists (boot passes)
    // and the fatal-fault criterion fails naming the class.
    Evidence guest_fault;
    guest_fault.exit_class = "guest_fault";
    const PlayabilityVerdict faulted = VerifyPlayabilityEvidence(guest_fault.Build());
    SX_REQUIRE(RowPassed(faulted, PlayabilityCriterion::Boot));
    SX_REQUIRE(!RowPassed(faulted, PlayabilityCriterion::NoFatalFault));
    SX_REQUIRE(Contains(Row(faulted, PlayabilityCriterion::NoFatalFault).detail, "guest_fault"));
    SX_REQUIRE(RowPassed(faulted, PlayabilityCriterion::EvidenceCompleteness));

    // A boot report object with no exit class names the field.
    Evidence no_exit;
    no_exit.include_exit_class = false;
    const PlayabilityVerdict missing = VerifyPlayabilityEvidence(no_exit.Build());
    SX_REQUIRE(!RowPassed(missing, PlayabilityCriterion::Boot));
    SX_REQUIRE(HasMissing(missing, "boot_report.exit_class"));

    // A boot report that is not an object is judged, not refused: its three
    // criteria fail and name the fields they needed.
    for (const char* literal : {"null", "\"absent\""}) {
        Evidence non_object;
        non_object.boot_report_raw = true;
        non_object.boot_report_literal = literal;
        const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(non_object.Build());
        SX_REQUIRE(verdict.status == PlayabilityStatus::kCriteriaFailed);
        SX_REQUIRE(verdict.ExitCode() == 1);
        SX_REQUIRE(!RowPassed(verdict, PlayabilityCriterion::Boot));
        SX_REQUIRE(!RowPassed(verdict, PlayabilityCriterion::FirstFrame));
        SX_REQUIRE(!RowPassed(verdict, PlayabilityCriterion::NoFatalFault));
        SX_REQUIRE(HasMissing(verdict, "boot_report.exit_class"));
        SX_REQUIRE(HasMissing(verdict, "boot_report.frames_presented"));
        SX_REQUIRE(HasMissing(verdict, "boot_report.device_lost"));
        SX_REQUIRE(!RowPassed(verdict, PlayabilityCriterion::EvidenceCompleteness));
    }
}

void TestFailingFirstFrame() {
    Evidence no_frame;
    no_frame.frames_presented = 0.0;
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(no_frame.Build());
    SX_REQUIRE(verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(verdict, PlayabilityCriterion::FirstFrame));
    SX_REQUIRE(Contains(Row(verdict, PlayabilityCriterion::FirstFrame).detail,
                        "no frame was presented"));
    SX_REQUIRE(RowPassed(verdict, PlayabilityCriterion::Boot));
    SX_REQUIRE(RowPassed(verdict, PlayabilityCriterion::EvidenceCompleteness));

    // A fractional or negative frame count is not a count: named as invalid
    // instead of read as "at least one frame".
    Evidence fractional;
    fractional.frames_presented = 1.5;
    const PlayabilityVerdict fractional_verdict = VerifyPlayabilityEvidence(fractional.Build());
    SX_REQUIRE(fractional_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(fractional_verdict, PlayabilityCriterion::FirstFrame));
    SX_REQUIRE(HasMissing(fractional_verdict, "boot_report.frames_presented"));
    SX_REQUIRE(!RowPassed(fractional_verdict, PlayabilityCriterion::EvidenceCompleteness));

    Evidence negative_frames;
    negative_frames.frames_presented = -1.0;
    const PlayabilityVerdict negative_verdict =
        VerifyPlayabilityEvidence(negative_frames.Build());
    SX_REQUIRE(!RowPassed(negative_verdict, PlayabilityCriterion::FirstFrame));
    SX_REQUIRE(HasMissing(negative_verdict, "boot_report.frames_presented"));
    SX_REQUIRE(Contains(Row(negative_verdict, PlayabilityCriterion::FirstFrame).detail,
                        "no valid presented frame count"));
}

void TestFailingFaultCriteria() {
    Evidence lost;
    lost.device_lost = true;
    const PlayabilityVerdict lost_verdict = VerifyPlayabilityEvidence(lost.Build());
    SX_REQUIRE(!RowPassed(lost_verdict, PlayabilityCriterion::NoFatalFault));
    SX_REQUIRE(Contains(Row(lost_verdict, PlayabilityCriterion::NoFatalFault).detail,
                        "device was lost"));

    Evidence faulted;
    faulted.fault_is_null = false;
    faulted.fault = "0x80000003";
    const PlayabilityVerdict fault_verdict = VerifyPlayabilityEvidence(faulted.Build());
    SX_REQUIRE(!RowPassed(fault_verdict, PlayabilityCriterion::NoFatalFault));
    SX_REQUIRE(Contains(Row(fault_verdict, PlayabilityCriterion::NoFatalFault).detail,
                        "fault was recorded"));

    // An empty fault string is no fault; an absent fault member is no fault.
    Evidence empty_fault;
    empty_fault.fault_is_null = false;
    empty_fault.fault.clear();
    SX_REQUIRE(VerifyPlayabilityEvidence(empty_fault.Build()).passed());
    Evidence no_fault_member;
    no_fault_member.include_fault = false;
    SX_REQUIRE(VerifyPlayabilityEvidence(no_fault_member.Build()).passed());
}

void TestFailingInputAndAudio() {
    Evidence no_input;
    no_input.input_present = false;
    const PlayabilityVerdict input_verdict = VerifyPlayabilityEvidence(no_input.Build());
    SX_REQUIRE(input_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(input_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(RowPassed(input_verdict, PlayabilityCriterion::AudioPresent));
    SX_REQUIRE(RowPassed(input_verdict, PlayabilityCriterion::EvidenceCompleteness));

    Evidence no_audio;
    no_audio.audio_present = false;
    const PlayabilityVerdict audio_verdict = VerifyPlayabilityEvidence(no_audio.Build());
    SX_REQUIRE(audio_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(RowPassed(audio_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(!RowPassed(audio_verdict, PlayabilityCriterion::AudioPresent));
    SX_REQUIRE(Contains(audio_verdict.summary, "audio_present"));
}

void TestInputLatency() {
    // Issue #949: in-budget latency passes and names measured frames, sample
    // count and the budget.
    Evidence in_budget;
    const PlayabilityVerdict in_budget_verdict =
        VerifyPlayabilityEvidence(in_budget.Build());
    SX_REQUIRE(in_budget_verdict.passed());
    SX_REQUIRE(RowPassed(in_budget_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(Contains(Row(in_budget_verdict, PlayabilityCriterion::InputPresent).detail,
                        "max_latency_frames=1 frames"));
    SX_REQUIRE(Contains(Row(in_budget_verdict, PlayabilityCriterion::InputPresent).detail,
                        "latency_sample_count=5, budget=2.000 frames"));
    SX_REQUIRE(Contains(Row(in_budget_verdict, PlayabilityCriterion::InputPresent).detail,
                        "budget=2.000 frames"));
    SX_REQUIRE(RowPassed(in_budget_verdict, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(in_budget_verdict.missing_fields.empty());

    // At the budget (2.0 frames) passes.
    Evidence at_budget;
    at_budget.max_latency_frames = 2.0;
    const PlayabilityVerdict at_budget_verdict =
        VerifyPlayabilityEvidence(at_budget.Build());
    SX_REQUIRE(at_budget_verdict.passed());
    SX_REQUIRE(RowPassed(at_budget_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(Contains(Row(at_budget_verdict, PlayabilityCriterion::InputPresent).detail,
                        "max_latency_frames=2 frames"));
    SX_REQUIRE(RowPassed(at_budget_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // Over-budget latency fails naming the measured frames and the budget,
    // and only input_present fails.
    Evidence over_budget;
    over_budget.max_latency_frames = 3.0;
    const PlayabilityVerdict over_verdict =
        VerifyPlayabilityEvidence(over_budget.Build());
    SX_REQUIRE(over_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(over_verdict.ExitCode() == 1);
    SX_REQUIRE(!RowPassed(over_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(Contains(Row(over_verdict, PlayabilityCriterion::InputPresent).detail,
                        "input max latency 3 frames"));
    SX_REQUIRE(Contains(Row(over_verdict, PlayabilityCriterion::InputPresent).detail,
                        "budget of 2.000 frames"));
    SX_REQUIRE(Row(over_verdict, PlayabilityCriterion::InputPresent).missing_fields.empty());
    SX_REQUIRE(RowPassed(over_verdict, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(Contains(over_verdict.summary, "input_present"));
    const std::vector<std::string> over_failed = FailedCriteria(over_verdict);
    SX_REQUIRE(over_failed.size() == 1);
    SX_REQUIRE(over_failed[0] == "input_present");

    // latency_sample_count 0 passes as no latency samples.
    Evidence no_samples;
    no_samples.latency_sample_count = 0.0;
    const PlayabilityVerdict no_samples_verdict =
        VerifyPlayabilityEvidence(no_samples.Build());
    SX_REQUIRE(no_samples_verdict.passed());
    SX_REQUIRE(RowPassed(no_samples_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(Contains(Row(no_samples_verdict, PlayabilityCriterion::InputPresent).detail,
                        "latency_sample_count is 0"));
    SX_REQUIRE(RowPassed(no_samples_verdict, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(no_samples_verdict.missing_fields.empty());

    // max_latency_frames under high_water is judged the same way.
    Evidence high_water_budget;
    high_water_budget.latency_top_level = false;
    high_water_budget.max_latency_frames = 1.0;
    const PlayabilityVerdict high_water_verdict =
        VerifyPlayabilityEvidence(high_water_budget.Build());
    SX_REQUIRE(high_water_verdict.passed());
    SX_REQUIRE(RowPassed(high_water_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(Contains(Row(high_water_verdict, PlayabilityCriterion::InputPresent).detail,
                        "max_latency_frames=1 frames"));

    // Legacy record with only present passes as before.
    Evidence legacy;
    legacy.include_input_latency = false;
    const PlayabilityVerdict legacy_verdict = VerifyPlayabilityEvidence(legacy.Build());
    SX_REQUIRE(legacy_verdict.passed());
    SX_REQUIRE(RowPassed(legacy_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(Contains(Row(legacy_verdict, PlayabilityCriterion::InputPresent).detail,
                        "latency not judged"));
    SX_REQUIRE(RowPassed(legacy_verdict, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(legacy_verdict.missing_fields.empty());

    // Wrong value type for latency_sample_count fails naming the field.
    Evidence bad_count;
    bad_count.include_input_latency = false;
    std::string bad_json = bad_count.Build();
    const std::string present_needle = "\"present\":true";
    const size_t present_at = bad_json.find(present_needle);
    SX_REQUIRE(present_at != std::string::npos);
    bad_json.insert(present_at + present_needle.size(),
                    ",\"latency_sample_count\":\"five\"");
    const PlayabilityVerdict bad_count_verdict =
        VerifyPlayabilityEvidence(bad_json);
    SX_REQUIRE(bad_count_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(bad_count_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(HasMissing(bad_count_verdict, "input.latency_sample_count"));
    SX_REQUIRE(Contains(Row(bad_count_verdict, PlayabilityCriterion::InputPresent).detail,
                        "input.latency_sample_count"));
    SX_REQUIRE(!RowPassed(bad_count_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // Wrong value type for max_latency_frames under high_water fails naming it.
    Evidence bad_max;
    bad_max.latency_top_level = false;
    bad_json = bad_max.Build();
    bad_json = std::regex_replace(bad_json, std::regex("\"max_latency_frames\":1"),
                                  "\"max_latency_frames\":\"slow\"");
    const PlayabilityVerdict bad_max_verdict = VerifyPlayabilityEvidence(bad_json);
    SX_REQUIRE(bad_max_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(bad_max_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(HasMissing(bad_max_verdict, "input.high_water.max_latency_frames"));
    SX_REQUIRE(Contains(Row(bad_max_verdict, PlayabilityCriterion::InputPresent).detail,
                        "input.high_water.max_latency_frames"));
    SX_REQUIRE(!RowPassed(bad_max_verdict, PlayabilityCriterion::EvidenceCompleteness));
}

void TestFailingMemoryHeadroom() {
    Evidence over;
    over.peak_commit_bytes = 12884901888.0;
    over.budget_bytes = 8589934592.0;
    const PlayabilityVerdict over_verdict = VerifyPlayabilityEvidence(over.Build());
    SX_REQUIRE(over_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(over_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(Contains(Row(over_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "exceeds the memory budget"));
    SX_REQUIRE(RowPassed(over_verdict, PlayabilityCriterion::EvidenceCompleteness));

    Evidence unmeasured;
    unmeasured.memory_measured = false;
    const PlayabilityVerdict unmeasured_verdict = VerifyPlayabilityEvidence(unmeasured.Build());
    SX_REQUIRE(!RowPassed(unmeasured_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(Contains(Row(unmeasured_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "not measured"));

    // A zero budget is not a budget: the field is named as invalid.
    Evidence zero_budget;
    zero_budget.budget_bytes = 0.0;
    const PlayabilityVerdict zero_verdict = VerifyPlayabilityEvidence(zero_budget.Build());
    SX_REQUIRE(!RowPassed(zero_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(HasMissing(zero_verdict, "memory.budget_bytes"));

    // A negative peak commit is not a measurement: named as invalid instead of
    // passing as headroom below the budget.
    Evidence negative_peak;
    negative_peak.peak_commit_bytes = -1.0;
    const PlayabilityVerdict negative_verdict =
        VerifyPlayabilityEvidence(negative_peak.Build());
    SX_REQUIRE(negative_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(negative_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(HasMissing(negative_verdict, "memory.peak_commit_bytes"));
    SX_REQUIRE(Contains(Row(negative_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "missing a measured peak or budget"));
    SX_REQUIRE(!RowPassed(negative_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // Issue #756: a passing fixture with a passing band status and no growth
    // object passes memory_headroom and names the status in its detail.
    const PlayabilityVerdict passing = VerifyPlayabilityEvidence(Evidence{}.Build());
    SX_REQUIRE(passing.passed());
    SX_REQUIRE(RowPassed(passing, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(Row(passing, PlayabilityCriterion::MemoryHeadroom).name == "memory_headroom");
    SX_REQUIRE(Contains(Row(passing, PlayabilityCriterion::MemoryHeadroom).detail,
                        "memory.budget_status=pass"));
    SX_REQUIRE(Contains(Row(passing, PlayabilityCriterion::MemoryHeadroom).detail,
                        "memory.growth absent"));

    // A band status of warn passes; only fail fails the criterion.
    Evidence warn;
    warn.memory_budget_status = "warn";
    const PlayabilityVerdict warn_verdict = VerifyPlayabilityEvidence(warn.Build());
    SX_REQUIRE(warn_verdict.passed());
    SX_REQUIRE(RowPassed(warn_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(Contains(Row(warn_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "memory.budget_status=warn"));

    // A band status of fail fails naming memory_headroom and the field.
    Evidence band_fail;
    band_fail.memory_budget_status = "fail";
    const PlayabilityVerdict band_fail_verdict = VerifyPlayabilityEvidence(band_fail.Build());
    SX_REQUIRE(band_fail_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(band_fail_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(Row(band_fail_verdict, PlayabilityCriterion::MemoryHeadroom).name ==
               "memory_headroom");
    SX_REQUIRE(Contains(Row(band_fail_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "memory.budget_status"));
    SX_REQUIRE(Contains(Row(band_fail_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "fail"));
    SX_REQUIRE(Contains(band_fail_verdict.summary, "memory_headroom"));
    SX_REQUIRE(RowPassed(band_fail_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // An unknown band status is invalid, not silently accepted.
    Evidence bad_status;
    bad_status.memory_budget_status = "unknown";
    const PlayabilityVerdict bad_status_verdict = VerifyPlayabilityEvidence(bad_status.Build());
    SX_REQUIRE(!RowPassed(bad_status_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(HasMissing(bad_status_verdict, "memory.budget_status"));
    SX_REQUIRE(Contains(Row(bad_status_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "memory.budget_status"));
    SX_REQUIRE(!RowPassed(bad_status_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // An old record without a band status fails naming the field, never passes.
    Evidence old_record;
    old_record.include_memory_budget_status = false;
    const PlayabilityVerdict old_verdict = VerifyPlayabilityEvidence(old_record.Build());
    SX_REQUIRE(old_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(old_verdict.ExitCode() == 1);
    SX_REQUIRE(!RowPassed(old_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(HasMissing(old_verdict, "memory.budget_status"));
    SX_REQUIRE(Contains(Row(old_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "memory.budget_status"));
    SX_REQUIRE(!RowPassed(old_verdict, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(Contains(old_verdict.summary, "memory_headroom"));

    // A growth report at or above the minimum sample count fails memory_headroom
    // naming the criterion and the growth fields, even on a short run.
    Evidence growth;
    growth.include_memory_growth = true;
    growth.growth_samples = static_cast<double>(kPlayabilityMemoryGrowthMinSamples);
    growth.growth_detected = true;
    const PlayabilityVerdict growth_verdict = VerifyPlayabilityEvidence(growth.Build());
    SX_REQUIRE(growth_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(growth_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(Contains(Row(growth_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "memory.growth.growth_detected"));
    SX_REQUIRE(Contains(Row(growth_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "memory.growth.samples"));
    SX_REQUIRE(Contains(growth_verdict.summary, "memory_headroom"));
    SX_REQUIRE(growth_verdict.missing_fields.empty());
    SX_REQUIRE(RowPassed(growth_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // Below the minimum sample count the flag is not a growth report; a report
    // with growth_detected false also passes.
    Evidence below_min;
    below_min.include_memory_growth = true;
    below_min.growth_samples =
        static_cast<double>(kPlayabilityMemoryGrowthMinSamples - 1);
    below_min.growth_detected = true;
    const PlayabilityVerdict below_min_verdict = VerifyPlayabilityEvidence(below_min.Build());
    SX_REQUIRE(RowPassed(below_min_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(below_min_verdict.passed());
    Evidence no_growth_flag;
    no_growth_flag.include_memory_growth = true;
    no_growth_flag.growth_samples = 120.0;
    no_growth_flag.growth_detected = false;
    const PlayabilityVerdict no_growth_verdict =
        VerifyPlayabilityEvidence(no_growth_flag.Build());
    SX_REQUIRE(no_growth_verdict.passed());
    SX_REQUIRE(Contains(Row(no_growth_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "growth_detected=false"));

    // A run longer than the documented threshold requires a growth object and
    // names every missing growth field. The exact threshold boundary is not a
    // long run.
    Evidence long_run;
    long_run.sustained_seconds = kPlayabilityMemoryGrowthRequiredSeconds;
    SX_REQUIRE(RowPassed(VerifyPlayabilityEvidence(long_run.Build()),
                         PlayabilityCriterion::MemoryHeadroom));
    Evidence long_run_missing;
    long_run_missing.sustained_seconds = kPlayabilityMemoryGrowthRequiredSeconds + 1.0;
    const PlayabilityVerdict long_missing_verdict =
        VerifyPlayabilityEvidence(long_run_missing.Build());
    SX_REQUIRE(long_missing_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(long_missing_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(HasMissing(long_missing_verdict, "memory.growth"));
    SX_REQUIRE(HasMissing(long_missing_verdict, "memory.growth.samples"));
    SX_REQUIRE(HasMissing(long_missing_verdict, "memory.growth.growth_detected"));
    SX_REQUIRE(Contains(Row(long_missing_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "requires memory.growth"));
    SX_REQUIRE(Contains(Row(long_missing_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "300.000"));
    SX_REQUIRE(!RowPassed(long_missing_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // A long run with a valid growth report passes when no growth is flagged,
    // and fails on growth when the tracker flags it.
    Evidence long_report;
    long_report.sustained_seconds = kPlayabilityMemoryGrowthRequiredSeconds + 1.0;
    long_report.include_memory_growth = true;
    long_report.growth_samples = 3.0;
    long_report.growth_detected = false;
    SX_REQUIRE(VerifyPlayabilityEvidence(long_report.Build()).passed());
    long_report.growth_detected = true;
    const PlayabilityVerdict long_growth_verdict =
        VerifyPlayabilityEvidence(long_report.Build());
    SX_REQUIRE(!RowPassed(long_growth_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(Contains(Row(long_growth_verdict, PlayabilityCriterion::MemoryHeadroom).detail,
                        "memory.growth.growth_detected"));

    // A present growth member of the wrong type, or a growth object missing a
    // field, is named as an invalid or missing field instead of passing.
    Evidence growth_not_object;
    growth_not_object.include_memory_growth = true;
    growth_not_object.memory_growth_raw = true;
    growth_not_object.memory_growth_literal = "[]";
    const PlayabilityVerdict growth_type_verdict =
        VerifyPlayabilityEvidence(growth_not_object.Build());
    SX_REQUIRE(!RowPassed(growth_type_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(HasMissing(growth_type_verdict, "memory.growth"));
    SX_REQUIRE(!RowPassed(growth_type_verdict, PlayabilityCriterion::EvidenceCompleteness));
    Evidence growth_missing_field;
    growth_missing_field.include_memory_growth = true;
    growth_missing_field.include_growth_samples = false;
    growth_missing_field.growth_detected = false;
    const PlayabilityVerdict growth_missing_verdict =
        VerifyPlayabilityEvidence(growth_missing_field.Build());
    SX_REQUIRE(!RowPassed(growth_missing_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(HasMissing(growth_missing_verdict, "memory.growth.samples"));
    SX_REQUIRE(!RowPassed(growth_missing_verdict, PlayabilityCriterion::EvidenceCompleteness));
}

void TestEvidenceCompleteness() {
    Evidence no_memory;
    no_memory.include_memory = false;
    const PlayabilityVerdict memory_verdict = VerifyPlayabilityEvidence(no_memory.Build());
    SX_REQUIRE(memory_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(memory_verdict, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(HasMissing(memory_verdict, "memory.measured"));
    SX_REQUIRE(HasMissing(memory_verdict, "memory.peak_commit_bytes"));
    SX_REQUIRE(HasMissing(memory_verdict, "memory.budget_bytes"));
    SX_REQUIRE(HasMissing(memory_verdict, "memory.budget_status"));
    SX_REQUIRE(Contains(Row(memory_verdict, PlayabilityCriterion::EvidenceCompleteness).detail,
                        "memory.measured"));
    SX_REQUIRE(Contains(PlayabilityVerdictText(memory_verdict), "missing: memory.measured"));

    Evidence no_title;
    no_title.include_title = false;
    const PlayabilityVerdict title_verdict = VerifyPlayabilityEvidence(no_title.Build());
    SX_REQUIRE(!RowPassed(title_verdict, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(HasMissing(title_verdict, "title_id"));
    SX_REQUIRE(Contains(PlayabilityVerdictJson(title_verdict), "\"title_id\""));

    // A field of the wrong type is named like a missing one.
    Evidence wrong_type;
    wrong_type.include_input = true;
    std::string json = wrong_type.Build();
    const std::string needle = "\"present\":true";
    const size_t at = json.find(needle);
    SX_REQUIRE(at != std::string::npos);
    json.replace(at, needle.size(), "\"present\":\"yes\"");
    const PlayabilityVerdict type_verdict = VerifyPlayabilityEvidence(json);
    SX_REQUIRE(!RowPassed(type_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(HasMissing(type_verdict, "input.present"));
    SX_REQUIRE(!RowPassed(type_verdict, PlayabilityCriterion::EvidenceCompleteness));
}

void TestUnknownMembersIgnored() {
    std::string json = Evidence{}.Build();
    const std::string title = "\"title_id\":\"synthetic-playable-run\"";
    const size_t title_at = json.find(title);
    SX_REQUIRE(title_at != std::string::npos);
    json.insert(title_at + title.size(), ",\"future_member\":{\"nested\":[1,2,3]}");
    const std::string boot = "{\"schema\":\"blackwall.boot-report/1\"";
    const size_t boot_at = json.find(boot);
    SX_REQUIRE(boot_at != std::string::npos);
    json.insert(boot_at + boot.size(), ",\"future_boot_member\":true");
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(json);
    SX_REQUIRE(verdict.status == PlayabilityStatus::kPass);
    SX_REQUIRE(verdict.passed());
    SX_REQUIRE(verdict.criteria.size() == 10);
    SX_REQUIRE(verdict.missing_fields.empty());
}

void TestSavePresentCriterion() {
    // The passing default record passes save_present and names the criterion.
    const PlayabilityVerdict passing = VerifyPlayabilityEvidence(Evidence{}.Build());
    SX_REQUIRE(passing.passed());
    SX_REQUIRE(RowPassed(passing, PlayabilityCriterion::SavePresent));
    SX_REQUIRE(Row(passing, PlayabilityCriterion::SavePresent).name == "save_present");
    SX_REQUIRE(
        Contains(Row(passing, PlayabilityCriterion::SavePresent).detail, "restart round trip"));

    // An older record without the member parses and fails save_present naming
    // every field it needed, never refusing the record.
    Evidence no_save;
    no_save.include_save = false;
    const PlayabilityVerdict old_record = VerifyPlayabilityEvidence(no_save.Build());
    SX_REQUIRE(old_record.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(old_record.ExitCode() == 1);
    SX_REQUIRE(!RowPassed(old_record, PlayabilityCriterion::SavePresent));
    SX_REQUIRE(
        Contains(Row(old_record, PlayabilityCriterion::SavePresent).detail, "missing or invalid"));
    SX_REQUIRE(HasMissing(old_record, "save.present"));
    SX_REQUIRE(HasMissing(old_record, "save.readback_ok"));
    SX_REQUIRE(HasMissing(old_record, "save.restart_ok"));
    SX_REQUIRE(!RowPassed(old_record, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(Contains(old_record.summary, "save_present"));

    // Present false fails with the no-activity detail.
    Evidence absent;
    absent.save_present = false;
    const PlayabilityVerdict absent_verdict = VerifyPlayabilityEvidence(absent.Build());
    SX_REQUIRE(!RowPassed(absent_verdict, PlayabilityCriterion::SavePresent));
    SX_REQUIRE(Contains(Row(absent_verdict, PlayabilityCriterion::SavePresent).detail,
                        "no save activity"));

    // A failed read-back check fails even with the restart verdict true.
    Evidence no_readback;
    no_readback.save_readback_ok = false;
    const PlayabilityVerdict readback_verdict = VerifyPlayabilityEvidence(no_readback.Build());
    SX_REQUIRE(!RowPassed(readback_verdict, PlayabilityCriterion::SavePresent));
    SX_REQUIRE(Contains(Row(readback_verdict, PlayabilityCriterion::SavePresent).detail,
                        "not read back"));

    // A failed restart check fails with the read-back passed.
    Evidence no_restart;
    no_restart.save_restart_ok = false;
    const PlayabilityVerdict restart_verdict = VerifyPlayabilityEvidence(no_restart.Build());
    SX_REQUIRE(!RowPassed(restart_verdict, PlayabilityCriterion::SavePresent));
    SX_REQUIRE(Contains(Row(restart_verdict, PlayabilityCriterion::SavePresent).detail,
                        "fresh provider"));

    // Both checks false: named as no identical read-back.
    Evidence neither;
    neither.save_readback_ok = false;
    neither.save_restart_ok = false;
    const PlayabilityVerdict neither_verdict = VerifyPlayabilityEvidence(neither.Build());
    SX_REQUIRE(!RowPassed(neither_verdict, PlayabilityCriterion::SavePresent));
    SX_REQUIRE(Contains(Row(neither_verdict, PlayabilityCriterion::SavePresent).detail,
                        "no written save was read back identically"));

    // A save member that is not an object names all three fields.
    std::string json = Evidence{}.Build();
    const std::string needle = "\"save\":{";
    const size_t at = json.find(needle);
    SX_REQUIRE(at != std::string::npos);
    const size_t end = json.find("},\"memory\"", at);
    SX_REQUIRE(end != std::string::npos);
    json.replace(at, end + 1 - at, "\"save\":null");
    const PlayabilityVerdict raw_verdict = VerifyPlayabilityEvidence(json);
    SX_REQUIRE(raw_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(HasMissing(raw_verdict, "save.present"));
    SX_REQUIRE(HasMissing(raw_verdict, "save.readback_ok"));
    SX_REQUIRE(HasMissing(raw_verdict, "save.restart_ok"));
}

void TestFramePacingCriterion() {
    // The passing default record passes frame_pacing and names the criterion.
    const PlayabilityVerdict passing = VerifyPlayabilityEvidence(Evidence{}.Build());
    SX_REQUIRE(passing.passed());
    SX_REQUIRE(RowPassed(passing, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(Row(passing, PlayabilityCriterion::FramePacing).name == "frame_pacing");
    SX_REQUIRE(Contains(Row(passing, PlayabilityCriterion::FramePacing).detail, "within the 60fps tier"));

    // A p95 breach fails naming the criterion and the field, with the p99 still
    // inside the tier ceiling and the evidence complete.
    Evidence p95_breach;
    p95_breach.pacing_p95_us = 26000.0;
    p95_breach.pacing_p99_us = 26000.0;
    const PlayabilityVerdict p95_verdict = VerifyPlayabilityEvidence(p95_breach.Build());
    SX_REQUIRE(p95_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(p95_verdict.ExitCode() == 1);
    SX_REQUIRE(!RowPassed(p95_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(Row(p95_verdict, PlayabilityCriterion::FramePacing).name == "frame_pacing");
    SX_REQUIRE(Contains(Row(p95_verdict, PlayabilityCriterion::FramePacing).detail,
                        "pacing.p95_us"));
    SX_REQUIRE(!Contains(Row(p95_verdict, PlayabilityCriterion::FramePacing).detail,
                         "pacing.p99_us"));
    SX_REQUIRE(Contains(p95_verdict.summary, "frame_pacing"));
    SX_REQUIRE(RowPassed(p95_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // A p99 breach fails naming the field with the p95 inside its ceiling.
    Evidence p99_breach;
    p99_breach.pacing_p95_us = 20000.0;
    p99_breach.pacing_p99_us = 33400.0;
    const PlayabilityVerdict p99_verdict = VerifyPlayabilityEvidence(p99_breach.Build());
    SX_REQUIRE(!RowPassed(p99_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(Contains(Row(p99_verdict, PlayabilityCriterion::FramePacing).detail,
                        "pacing.p99_us"));
    SX_REQUIRE(!Contains(Row(p99_verdict, PlayabilityCriterion::FramePacing).detail,
                         "pacing.p95_us"));
    SX_REQUIRE(Contains(p99_verdict.summary, "frame_pacing"));
    SX_REQUIRE(RowPassed(p99_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // The hitch budget is at most 1 percent of the sampled frames, rounded
    // down: 1000 frames allow 10 hitches, 11 breach it.
    Evidence hitch_edge;
    hitch_edge.pacing_frames = 1000.0;
    hitch_edge.pacing_hitches = 10.0;
    SX_REQUIRE(RowPassed(VerifyPlayabilityEvidence(hitch_edge.Build()),
                         PlayabilityCriterion::FramePacing));
    Evidence hitch_breach = hitch_edge;
    hitch_breach.pacing_hitches = 11.0;
    const PlayabilityVerdict hitch_verdict =
        VerifyPlayabilityEvidence(hitch_breach.Build());
    SX_REQUIRE(!RowPassed(hitch_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(Contains(Row(hitch_verdict, PlayabilityCriterion::FramePacing).detail,
                        "pacing.hitches"));
    SX_REQUIRE(Contains(Row(hitch_verdict, PlayabilityCriterion::FramePacing).detail,
                        "hitch budget of 10"));
    SX_REQUIRE(Contains(hitch_verdict.summary, "frame_pacing"));
    SX_REQUIRE(RowPassed(hitch_verdict, PlayabilityCriterion::EvidenceCompleteness));

    // The selected tier sets the ceilings: the same sample passes at 30fps and
    // fails at 60fps, and the exact ceiling boundary is inclusive.
    Evidence at_30;
    at_30.tier = "30fps";
    at_30.presented_fps = 30.2;
    at_30.pacing_p95_us = 40000.0;
    at_30.pacing_p99_us = 60000.0;
    SX_REQUIRE(RowPassed(VerifyPlayabilityEvidence(at_30.Build()),
                         PlayabilityCriterion::FramePacing));
    Evidence at_60 = at_30;
    at_60.tier = "60fps";
    at_60.presented_fps = 60.2;
    const PlayabilityVerdict at_60_verdict = VerifyPlayabilityEvidence(at_60.Build());
    SX_REQUIRE(!RowPassed(at_60_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(Contains(Row(at_60_verdict, PlayabilityCriterion::FramePacing).detail,
                        "pacing.p95_us"));
    SX_REQUIRE(Contains(Row(at_60_verdict, PlayabilityCriterion::FramePacing).detail,
                        "pacing.p99_us"));

    Evidence p95_edge;
    p95_edge.pacing_p95_us = 25000.0;
    p95_edge.pacing_p99_us = 33000.0;
    SX_REQUIRE(RowPassed(VerifyPlayabilityEvidence(p95_edge.Build()),
                         PlayabilityCriterion::FramePacing));
    Evidence p99_edge = p95_edge;
    p99_edge.pacing_p99_us = 33333.0;
    SX_REQUIRE(RowPassed(VerifyPlayabilityEvidence(p99_edge.Build()),
                         PlayabilityCriterion::FramePacing));
    p99_edge.pacing_p99_us = 33334.0;
    SX_REQUIRE(!RowPassed(VerifyPlayabilityEvidence(p99_edge.Build()),
                          PlayabilityCriterion::FramePacing));

    // An older record without the member parses and fails frame_pacing naming
    // the missing field, never refusing the record.
    Evidence no_pacing;
    no_pacing.include_pacing = false;
    const PlayabilityVerdict old_record = VerifyPlayabilityEvidence(no_pacing.Build());
    SX_REQUIRE(old_record.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(old_record.ExitCode() == 1);
    SX_REQUIRE(!RowPassed(old_record, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(Contains(Row(old_record, PlayabilityCriterion::FramePacing).detail,
                        "missing or invalid"));
    SX_REQUIRE(HasMissing(old_record, "pacing.p95_us"));
    SX_REQUIRE(HasMissing(old_record, "pacing.p99_us"));
    SX_REQUIRE(HasMissing(old_record, "pacing.hitches"));
    SX_REQUIRE(HasMissing(old_record, "pacing.frames"));
    SX_REQUIRE(HasMissing(old_record, "pacing.seconds"));
    SX_REQUIRE(!RowPassed(old_record, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(Contains(old_record.summary, "frame_pacing"));

    // Invalid pacing values are named as invalid fields instead of passing.
    Evidence zero_frames;
    zero_frames.pacing_frames = 0.0;
    const PlayabilityVerdict zero_frames_verdict =
        VerifyPlayabilityEvidence(zero_frames.Build());
    SX_REQUIRE(!RowPassed(zero_frames_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(HasMissing(zero_frames_verdict, "pacing.frames"));
    Evidence fractional;
    fractional.pacing_p95_us = 16500.5;
    const PlayabilityVerdict fractional_verdict =
        VerifyPlayabilityEvidence(fractional.Build());
    SX_REQUIRE(!RowPassed(fractional_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(HasMissing(fractional_verdict, "pacing.p95_us"));
    Evidence zero_seconds;
    zero_seconds.pacing_seconds = 0.0;
    const PlayabilityVerdict zero_seconds_verdict =
        VerifyPlayabilityEvidence(zero_seconds.Build());
    SX_REQUIRE(!RowPassed(zero_seconds_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(HasMissing(zero_seconds_verdict, "pacing.seconds"));
    Evidence hitches_over_frames;
    hitches_over_frames.pacing_frames = 100.0;
    hitches_over_frames.pacing_hitches = 101.0;
    const PlayabilityVerdict over_frames_verdict =
        VerifyPlayabilityEvidence(hitches_over_frames.Build());
    SX_REQUIRE(!RowPassed(over_frames_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(HasMissing(over_frames_verdict, "pacing.hitches"));

    // Issue #952: the optional pacing.gpu_p95_us member. A record without it
    // keeps the exact earlier verdict and detail; a record carrying it inside
    // the tier's GPU p95 ceiling passes and names the GPU reading, and one
    // above the ceiling fails frame_pacing naming the member and the ceiling
    // while evidence_completeness still passes.
    const PlayabilityVerdict legacy = VerifyPlayabilityEvidence(Evidence{}.Build());
    SX_REQUIRE(legacy.passed());
    SX_REQUIRE(Row(legacy, PlayabilityCriterion::FramePacing).detail ==
               Row(passing, PlayabilityCriterion::FramePacing).detail);
    SX_REQUIRE(!HasMissing(legacy, "pacing.gpu_p95_us"));

    Evidence gpu_ok;
    gpu_ok.include_pacing_gpu_p95 = true;
    gpu_ok.pacing_gpu_p95_us = 25000.0;
    const PlayabilityVerdict gpu_ok_verdict = VerifyPlayabilityEvidence(gpu_ok.Build());
    SX_REQUIRE(gpu_ok_verdict.passed());
    SX_REQUIRE(RowPassed(gpu_ok_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(Contains(Row(gpu_ok_verdict, PlayabilityCriterion::FramePacing).detail,
                        "gpu p95"));
    SX_REQUIRE(!HasMissing(gpu_ok_verdict, "pacing.gpu_p95_us"));

    Evidence gpu_breach;
    gpu_breach.include_pacing_gpu_p95 = true;
    gpu_breach.pacing_gpu_p95_us = 25001.0;
    const PlayabilityVerdict gpu_breach_verdict =
        VerifyPlayabilityEvidence(gpu_breach.Build());
    SX_REQUIRE(gpu_breach_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!RowPassed(gpu_breach_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(Contains(Row(gpu_breach_verdict, PlayabilityCriterion::FramePacing).detail,
                        "pacing.gpu_p95_us"));
    SX_REQUIRE(Contains(Row(gpu_breach_verdict, PlayabilityCriterion::FramePacing).detail,
                        "GPU p95 ceiling of 25000.000 us"));
    SX_REQUIRE(RowPassed(gpu_breach_verdict, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(Contains(gpu_breach_verdict.summary, "frame_pacing"));

    // The tier selects the GPU p95 ceiling: 40000 us passes at 30fps and fails
    // at 60fps.
    Evidence gpu_30;
    gpu_30.tier = "30fps";
    gpu_30.presented_fps = 30.2;
    gpu_30.pacing_p95_us = 40000.0;
    gpu_30.pacing_p99_us = 60000.0;
    gpu_30.include_pacing_gpu_p95 = true;
    gpu_30.pacing_gpu_p95_us = 40000.0;
    SX_REQUIRE(RowPassed(VerifyPlayabilityEvidence(gpu_30.Build()),
                         PlayabilityCriterion::FramePacing));
    Evidence gpu_60 = gpu_30;
    gpu_60.tier = "60fps";
    gpu_60.presented_fps = 60.2;
    const PlayabilityVerdict gpu_60_verdict = VerifyPlayabilityEvidence(gpu_60.Build());
    SX_REQUIRE(!RowPassed(gpu_60_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(Contains(Row(gpu_60_verdict, PlayabilityCriterion::FramePacing).detail,
                        "pacing.gpu_p95_us"));

    // An invalid optional value is named as an invalid field and fails the
    // criterion instead of being ignored or refused.
    Evidence gpu_fractional;
    gpu_fractional.include_pacing_gpu_p95 = true;
    gpu_fractional.pacing_gpu_p95_us = 20000.5;
    const PlayabilityVerdict gpu_fractional_verdict =
        VerifyPlayabilityEvidence(gpu_fractional.Build());
    SX_REQUIRE(!RowPassed(gpu_fractional_verdict, PlayabilityCriterion::FramePacing));
    SX_REQUIRE(HasMissing(gpu_fractional_verdict, "pacing.gpu_p95_us"));
}

void TestMalformedAndRefusals() {
    const PlayabilityVerdict truncated = VerifyPlayabilityEvidence("{\"schema\": ");
    SX_REQUIRE(truncated.status == PlayabilityStatus::kRefused);
    SX_REQUIRE(truncated.ExitCode() == 2);
    SX_REQUIRE(!truncated.passed());
    SX_REQUIRE(Contains(truncated.error, "malformed record"));
    SX_REQUIRE(Contains(PlayabilityVerdictText(truncated), "REFUSED"));
    SX_REQUIRE(Contains(PlayabilityVerdictJson(truncated), "\"status\":\"refused\""));

    const PlayabilityVerdict not_object = VerifyPlayabilityEvidence("[1, 2, 3]");
    SX_REQUIRE(not_object.status == PlayabilityStatus::kRefused);

    Evidence unknown_schema;
    unknown_schema.schema = "blackwall.playability.evidence/2";
    const PlayabilityVerdict schema_verdict = VerifyPlayabilityEvidence(unknown_schema.Build());
    SX_REQUIRE(schema_verdict.status == PlayabilityStatus::kRefused);
    SX_REQUIRE(schema_verdict.ExitCode() == 2);
    SX_REQUIRE(Contains(schema_verdict.error, "unknown schema tag"));
    SX_REQUIRE(Contains(schema_verdict.error, "blackwall.playability.evidence/2"));

    Evidence no_schema;
    no_schema.schema.clear();
    // An empty schema string is an unknown tag, not an absent one.
    const PlayabilityVerdict empty_schema = VerifyPlayabilityEvidence(no_schema.Build());
    SX_REQUIRE(empty_schema.status == PlayabilityStatus::kRefused);
    SX_REQUIRE(Contains(empty_schema.error, "unknown schema tag"));

    Evidence unknown_tier;
    unknown_tier.tier = "144fps";
    const PlayabilityVerdict tier_verdict = VerifyPlayabilityEvidence(unknown_tier.Build());
    SX_REQUIRE(tier_verdict.status == PlayabilityStatus::kRefused);
    SX_REQUIRE(tier_verdict.ExitCode() == 2);
    SX_REQUIRE(Contains(tier_verdict.error, "unknown tier id"));
    SX_REQUIRE(Contains(tier_verdict.error, "144fps"));

    Evidence no_tier;
    no_tier.include_tier = false;
    const PlayabilityVerdict missing_tier = VerifyPlayabilityEvidence(no_tier.Build());
    SX_REQUIRE(missing_tier.status == PlayabilityStatus::kRefused);
    SX_REQUIRE(Contains(missing_tier.error, "unknown tier id"));

    Evidence unknown_boot_schema;
    unknown_boot_schema.boot_schema = "blackwall.boot-report/2";
    const PlayabilityVerdict boot_schema_verdict =
        VerifyPlayabilityEvidence(unknown_boot_schema.Build());
    SX_REQUIRE(boot_schema_verdict.status == PlayabilityStatus::kRefused);
    SX_REQUIRE(boot_schema_verdict.ExitCode() == 2);
    SX_REQUIRE(Contains(boot_schema_verdict.error, "unknown boot report schema tag"));

    // A boot report object with no schema, or a schema that is not a string, is
    // refused the same way, not read field by field.
    for (const char* literal : {"{\"exit_class\":\"clean\"}", "{\"schema\":1}",
                               "{\"schema\":null}"}) {
        Evidence bad_boot_schema;
        bad_boot_schema.boot_report_raw = true;
        bad_boot_schema.boot_report_literal = literal;
        const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(bad_boot_schema.Build());
        SX_REQUIRE(verdict.status == PlayabilityStatus::kRefused);
        SX_REQUIRE(verdict.ExitCode() == 2);
        SX_REQUIRE(Contains(verdict.error, "unknown boot report schema tag"));
    }
}

void TestCli() {
    std::string out;
    std::string err;
    SX_REQUIRE(RunCli({FixturePath()}, &out, &err) == 0);
    SX_REQUIRE(Contains(out, "playability verdict: PASS"));
    SX_REQUIRE(err.empty());

    SX_REQUIRE(RunCli({}, &out, &err) == 3);
    SX_REQUIRE(Contains(err, "usage:"));
    SX_REQUIRE(RunCli({"--bogus"}, &out, &err) == 3);
    SX_REQUIRE(RunCli({BuildPath("playability-does-not-exist.json")}, &out, &err) == 3);
    SX_REQUIRE(Contains(err, "cannot read"));
    SX_REQUIRE(RunCli({"--help"}, &out, &err) == 0);
    SX_REQUIRE(Contains(out, "usage:"));

    const std::string failing_path = BuildPath("playability-cli-fail.json");
    Evidence failing;
    failing.presented_fps = 20.0;
    WriteFile(failing_path, failing.Build());
    SX_REQUIRE(RunCli({failing_path}, &out, &err) == 1);
    SX_REQUIRE(Contains(out, "sustained_frame_rate: FAIL"));

    const std::string malformed_path = BuildPath("playability-cli-malformed.json");
    WriteFile(malformed_path, "{ not json");
    SX_REQUIRE(RunCli({malformed_path}, &out, &err) == 2);
    SX_REQUIRE(Contains(out, "REFUSED"));

    const std::string json_path = BuildPath("playability-cli-verdict.json");
    SX_REQUIRE(RunCli({FixturePath(), "--json", json_path}, &out, &err) == 0);
    const std::string written = ReadFile(json_path);
    SX_REQUIRE(Contains(written, std::string("\"schema\":\"") + kPlayabilityVerdictSchema + "\""));
    SX_REQUIRE(Contains(written, "\"passed\":true"));
    std::remove(json_path.c_str());

    // A verdict file that cannot be written is exit 3.
    const std::string unwritable = BuildPath("playability-no-such-dir") + "/verdict.json";
    SX_REQUIRE(RunCli({FixturePath(), "--json", unwritable}, &out, &err) == 3);
    SX_REQUIRE(Contains(err, "cannot write"));

    // The built executable answers the same exit codes as the shared entry point.
    const std::string exe = ToolPath();
    SX_REQUIRE(RunTool(exe, {FixturePath()}) == 0);
    SX_REQUIRE(RunTool(exe, {failing_path}) == 1);
    SX_REQUIRE(RunTool(exe, {malformed_path}) == 2);
    SX_REQUIRE(RunTool(exe, {}) == 3);
    std::remove(failing_path.c_str());
    std::remove(malformed_path.c_str());
}

}  // namespace

int main() {
    TestPassingFixture();
    TestTiersAndSustainedFloors();
    TestFailingBoot();
    TestFailingFirstFrame();
    TestFailingFaultCriteria();
    TestFailingInputAndAudio();
    TestInputLatency();
    TestAudioSyncQuality();
    TestFailingMemoryHeadroom();
    TestFramePacingCriterion();
    TestSavePresentCriterion();
    TestEvidenceCompleteness();
    TestUnknownMembersIgnored();
    TestMalformedAndRefusals();
    TestCli();
    std::printf("test_playability_verifier: all checks passed\n");
    return 0;
}
