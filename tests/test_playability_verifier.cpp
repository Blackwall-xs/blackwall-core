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
// named as invalid fields, the named missing fields, and the CLI exit codes
// driven both in-process and through the built `blackwall_playability_verify`
// executable.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
    bool include_input = true;
    bool input_present = true;
    bool include_audio = true;
    bool audio_present = true;
    bool include_memory = true;
    bool memory_measured = true;
    double peak_commit_bytes = 3435973836.0;
    double budget_bytes = 8589934592.0;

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
        if (include_input) {
            json += std::string(",\"input\":{\"present\":") +
                    (input_present ? "true" : "false") + "}";
        }
        if (include_audio) {
            json += std::string(",\"audio\":{\"present\":") +
                    (audio_present ? "true" : "false") + "}";
        }
        if (include_memory) {
            json += std::string(",\"memory\":{\"measured\":") +
                    (memory_measured ? "true" : "false") +
                    ",\"peak_commit_bytes\":" + Number(peak_commit_bytes) +
                    ",\"budget_bytes\":" + Number(budget_bytes) + "}";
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
    SX_REQUIRE(verdict.criteria.size() == 8);
    SX_REQUIRE(verdict.missing_fields.empty());
    SX_REQUIRE(verdict.title_id == "synthetic-playable-run");
    SX_REQUIRE(verdict.tier == "60fps");
    SX_REQUIRE(verdict.tier_floor_fps == 60.0);
    SX_REQUIRE(Contains(verdict.summary, "playable"));
    const PlayabilityCriterion all[] = {
        PlayabilityCriterion::Boot,
        PlayabilityCriterion::FirstFrame,
        PlayabilityCriterion::SustainedFrameRate,
        PlayabilityCriterion::NoFatalFault,
        PlayabilityCriterion::InputPresent,
        PlayabilityCriterion::AudioPresent,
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
    SX_REQUIRE(Contains(text, "evidence_completeness: PASS"));
    SX_REQUIRE(Contains(text, "tier: 60fps"));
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
    SX_REQUIRE(verdict.criteria.size() == 8);
    SX_REQUIRE(verdict.missing_fields.empty());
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
    TestFailingMemoryHeadroom();
    TestEvidenceCompleteness();
    TestUnknownMembersIgnored();
    TestMalformedAndRefusals();
    TestCli();
    std::printf("test_playability_verifier: all checks passed\n");
    return 0;
}
