// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #618 - producing the playability run evidence record
// (`blackwall.playability.evidence/1`) the verifier of issue #562 reads.
//
// Device-free and offline. The cases cover: a passing run evidence directory
// per artifact and the record `VerifyPlayabilityEvidence` accepts at the 60 fps
// tier; one fixture directory per criterion with that criterion failed and the
// rest passing; a missing artifact refused with its file name and the criterion
// it feeds; a wrong schema tag refused; a path-like title id refused; the
// record carrying no path; byte-identical output on two runs; the accumulator's
// injected-clock 60 s boot, short window, sliding window, monotone peak commit,
// bounded sample buffer and full-length window above 273 presented fps, first
// present slot run start, unstated budget; a non-zero exit never recorded as
// `clean` (explicit finish, destructor fallback and runner-published class);
// the `blackwall run-evidence` CLI exit codes driven in-process; the built
// `blackwall_playability_verify` tool run over the writer's own output; and
// issue #836: an absent av-sync.json is an honest audio absence and the
// run-evidence directory emitter's run manifest and memory documents parse
// without a path.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/bench/playability.h"
#include "blackwall/input/input_evidence.h"
#include "blackwall/runtime/child_run_state.h"
#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/frame_log.h"
#include "blackwall/runtime/run_evidence.h"
#include "blackwall/runtime/save_evidence.h"
#include "sx_check.h"

#if defined(_WIN32)
#include <io.h>
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using blackwall::FrameLogSample;
using blackwall::FrameLogHeaderLine;
using blackwall::FormatFrameLogSample;
using blackwall::MemoryTelemetry;
using blackwall::RunEvidenceAccumulator;
using blackwall::RunEvidenceBuildResult;
using blackwall::RunEvidenceConfig;
using blackwall::RunEvidenceRecord;
using blackwall::RunEvidenceWindow;
using blackwall::RunRunEvidenceCli;
using blackwall::RunEvidenceSession;
using blackwall::FinalizeChildRunEvidenceRecord;
using blackwall::FlushRunEvidenceOnExit;
using blackwall::RunEvidenceExitClassForChildExit;
using blackwall::RunEvidenceExitFlush;
using blackwall::BuildRunEvidenceRecordFromDirectory;
using blackwall::PrepareRunEvidenceDirectory;
using blackwall::DeriveRunEvidenceSiblingPaths;
using blackwall::PublishRunEvidenceSiblingPaths;
using blackwall::RunEvidenceDirectoryPath;
using blackwall::RunEvidenceMemoryGrowth;
using blackwall::RunEvidenceSiblingPath;
using blackwall::RunEvidenceSiblingPaths;
using blackwall::RunEvidenceMemoryJson;
using blackwall::RunEvidenceRunManifestJson;
using blackwall::WriteRunEvidenceMemoryJson;
using blackwall::WriteRunEvidenceRunManifest;
using blackwall::kRunEvidenceAudioAbsentReason;
using blackwall::kRunEvidenceAvSyncFile;
using blackwall::kRunEvidenceAvSyncSchema;
using blackwall::kRunEvidenceBootReportFile;
using blackwall::kRunEvidenceBootReportSchema;
using blackwall::kRunEvidenceDirectorySchema;
using blackwall::kRunEvidenceFrameLogFile;
using blackwall::kRunEvidenceInputFile;
using blackwall::kRunEvidenceInputSchema;
using blackwall::kRunEvidenceMaxWindowSamples;
using blackwall::kRunEvidenceMemoryFile;
using blackwall::kRunEvidenceMemorySchema;
using blackwall::kRunEvidenceRunFile;
using blackwall::kRunEvidenceSaveFile;
using blackwall::kRunEvidenceSaveSchema;
using blackwall::kRunEvidenceSchema;
using blackwall::bench::kPlayabilityEvidenceSchema;
using blackwall::bench::PlayabilityCriterion;
using blackwall::bench::PlayabilityStatus;
using blackwall::bench::PlayabilityTier;
using blackwall::bench::PlayabilityVerdict;
using blackwall::bench::PlayabilityTierName;
using blackwall::bench::VerifyPlayabilityEvidence;

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

class TempDirectory {
public:
    explicit TempDirectory(const char* name) {
        static int counter = 0;
        std::filesystem::path base(BLACKWALL_BINARY_DIR);
#if defined(_WIN32)
        const int pid = _getpid();
#else
        const int pid = static_cast<int>(getpid());
#endif
        dir_ = base / (std::string(name) + "-" + std::to_string(pid) + "-" +
                       std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        std::filesystem::create_directories(dir_, ec);
        SX_REQUIRE(!ec);
    }
    ~TempDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;
    std::string path() const { return dir_.string(); }
    std::filesystem::path file(const char* name) const { return dir_ / name; }

private:
    std::filesystem::path dir_;
};

void SetEnvText(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    if (value[0] == '\0') {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

std::string GetEnvText(const char* name) {
#if defined(_WIN32)
    char* value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) {
        return {};
    }
    std::string out(value);
    std::free(value);
    return out;
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
#endif
}

void WriteFile(const std::filesystem::path& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    SX_REQUIRE(static_cast<bool>(file));
    file << text;
    file.flush();
    SX_REQUIRE(static_cast<bool>(file));
}

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    SX_REQUIRE(static_cast<bool>(file));
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// A frame log of `frames` paced frames whose periods sum to `period_us` each,
// written with the real frame-log formatter so the builder reads a log the
// runner's own writer would produce.
std::string FrameLogText(uint32_t frames, uint64_t period_us, uint32_t drop_every = 0) {
    std::string text = FrameLogHeaderLine() + "\n";
    for (uint32_t i = 0; i < frames; ++i) {
        FrameLogSample sample;
        sample.frame = i;
        sample.cpu_us = period_us / 2;
        sample.gpu_wait_us = period_us - sample.cpu_us;
        sample.pacing_target_us = static_cast<uint32_t>(period_us);
        sample.present_mode = blackwall::FramePresentMode::SoftwareTimer;
        sample.dropped = drop_every != 0 && (i % drop_every) == (drop_every - 1);
        text += FormatFrameLogSample(sample) + "\n";
    }
    return text;
}

// A frame log of `periods` frames, one per period in microseconds, written
// with the real frame-log formatter.
std::string FrameLogTextFromPeriods(const std::vector<uint64_t>& periods) {
    std::string text = FrameLogHeaderLine() + "\n";
    for (size_t i = 0; i < periods.size(); ++i) {
        FrameLogSample sample;
        sample.frame = i;
        sample.cpu_us = periods[i];
        sample.gpu_wait_us = 0;
        sample.pacing_target_us = static_cast<uint32_t>(periods[i]);
        sample.present_mode = blackwall::FramePresentMode::SoftwareTimer;
        text += FormatFrameLogSample(sample) + "\n";
    }
    return text;
}

std::string BootReportText(const std::string& exit_class, uint64_t frames_presented,
                           bool device_lost, const std::string& fault) {
    std::string json = "{\"schema\":\"" + std::string(kRunEvidenceBootReportSchema) +
                       "\",\"exit_class\":\"" + exit_class + "\",\"frames_presented\":" +
                       std::to_string(frames_presented) + ",\"device_lost\":";
    json += device_lost ? "true" : "false";
    json += ",\"fault\":";
    json += fault.empty() ? std::string("null") : "\"" + fault + "\"";
    json += "}";
    return json;
}

std::string AvSyncText(bool present) {
    return std::string("{\"schema\":\"") + kRunEvidenceAvSyncSchema +
           "\",\"present\":" + (present ? "true" : "false") +
           ",\"within_budget\":true,\"frames_presented\":3700,\"underrun_events\":0,"
           "\"overrun_events\":0,\"failure_count\":0,\"worst_drift_samples\":1}";
}

std::string InputText(bool present) {
    return std::string("{\"schema\":\"") + kRunEvidenceInputSchema + "\",\"present\":" +
           (present ? "true" : "false") + "}";
}

std::string SaveEvidenceText(bool present, bool readback_ok, bool restart_ok) {
    return std::string("{\"schema\":\"") + kRunEvidenceSaveSchema +
           "\",\"key\":\"save-0123456789abcdef\",\"present\":" +
           (present ? "true" : "false") +
           ",\"write_count\":1,\"readback_count\":2,\"bytes_written\":4096,"
           "\"sequence\":4,\"readback_ok\":" +
           (readback_ok ? "true" : "false") + ",\"restart_ok\":" +
           (restart_ok ? "true" : "false") + "}";
}

std::string MemoryText(bool measured, uint64_t peak, uint64_t budget,
                       uint64_t dedicated_vram = 16ull * 1024ull * 1024ull * 1024ull) {
    std::string json = std::string("{\"schema\":\"") + kRunEvidenceMemorySchema +
                       "\",\"measured\":" + (measured ? "true" : "false");
    if (measured) {
        json += ",\"peak_commit_bytes\":" + std::to_string(peak);
        json += ",\"budget_bytes\":" + std::to_string(budget);
        // Issue #756: the fixture states a 16 GiB adapter so the generic
        // VRAM-band commit ceiling (12 GiB) gives a passing budget_status
        // around the 8 GiB explicit budget.
        json += ",\"dedicated_video_memory_bytes\":" + std::to_string(dedicated_vram);
    }
    json += "}";
    return json;
}

std::string RunText(const std::string& title_id) {
    return std::string("{\"schema\":\"") + kRunEvidenceDirectorySchema + "\",\"title_id\":\"" +
           title_id + "\"}";
}

// The passing run evidence directory, with one artifact overridable per case.
struct RunFixture {
    std::string run = RunText("synthetic-playable-run");
    std::string boot_report = BootReportText("clean", 3700, false, "");
    // 3700 frames at 16.5 ms: 61.05 s, 60.606 presented fps.
    std::string frame_log = FrameLogText(3700, 16500);
    std::string av_sync = AvSyncText(true);
    std::string input = InputText(true);
    std::string save = SaveEvidenceText(true, true, true);
    std::string memory = MemoryText(true, 3435973836ull, 8589934592ull);
};

void WriteFixture(const TempDirectory& temp, const RunFixture& fixture) {
    WriteFile(temp.file(kRunEvidenceRunFile), fixture.run);
    WriteFile(temp.file(kRunEvidenceBootReportFile), fixture.boot_report);
    WriteFile(temp.file(kRunEvidenceFrameLogFile), fixture.frame_log);
    WriteFile(temp.file(kRunEvidenceAvSyncFile), fixture.av_sync);
    WriteFile(temp.file(kRunEvidenceInputFile), fixture.input);
    WriteFile(temp.file(kRunEvidenceSaveFile), fixture.save);
    WriteFile(temp.file(kRunEvidenceMemoryFile), fixture.memory);
}

PlayabilityVerdict VerifyBuilt(const RunEvidenceBuildResult& result) {
    SX_REQUIRE(result.ok);
    return VerifyPlayabilityEvidence(result.record_json);
}

bool CriterionPassed(const PlayabilityVerdict& verdict, PlayabilityCriterion criterion) {
    const auto* row = verdict.Find(criterion);
    SX_REQUIRE(row != nullptr);
    return row->passed;
}

void ExpectOnlyFailure(const PlayabilityVerdict& verdict, PlayabilityCriterion expected) {
    SX_REQUIRE(verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(verdict.ExitCode() == 1);
    for (const auto& row : verdict.criteria) {
        if (row.criterion == expected) {
            SX_REQUIRE(!row.passed);
        } else if (row.criterion != PlayabilityCriterion::EvidenceCompleteness &&
                   row.criterion != PlayabilityCriterion::Boot) {
            // `boot` and `evidence_completeness` legitimately share fields with
            // other criteria; the caller checks those where relevant.
            SX_REQUIRE(row.passed);
        }
    }
}

// ---------------------------------------------------------------------------
// The directory builder
// ---------------------------------------------------------------------------

void TestPassFixtureAcceptedAt60Fps() {
    TempDirectory temp("bw-run-evidence-pass");
    WriteFixture(temp, RunFixture{});
    const RunEvidenceBuildResult first =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(first.ok);
    SX_REQUIRE(first.title_id == "synthetic-playable-run");
    SX_REQUIRE(Contains(first.record_json, std::string("\"schema\":\"") + kRunEvidenceSchema + "\""));
    SX_REQUIRE(Contains(first.record_json, "\"tier\":\"60fps\""));
    // The audio evidence travels whole, extra members included.
    SX_REQUIRE(Contains(first.record_json, "\"within_budget\":true"));

    const PlayabilityVerdict verdict = VerifyBuilt(first);
    SX_REQUIRE(verdict.status == PlayabilityStatus::kPass);
    SX_REQUIRE(verdict.passed());
    SX_REQUIRE(verdict.ExitCode() == 0);
    SX_REQUIRE(verdict.criteria.size() == 10);
    SX_REQUIRE(verdict.missing_fields.empty());
    SX_REQUIRE(verdict.tier == "60fps");
    SX_REQUIRE(verdict.title_id == "synthetic-playable-run");
    const auto* sustained = verdict.Find(PlayabilityCriterion::SustainedFrameRate);
    SX_REQUIRE(sustained != nullptr && sustained->passed);
    const auto* pacing = verdict.Find(PlayabilityCriterion::FramePacing);
    SX_REQUIRE(pacing != nullptr && pacing->passed);
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::SavePresent));
    // The save.json document travels whole as the record's save member.
    SX_REQUIRE(Contains(first.record_json,
                        "\"save\":{\"schema\":\"blackwall.save-evidence/1\",\"key\":"
                        "\"save-0123456789abcdef\",\"present\":true,"
                        "\"write_count\":1,\"readback_count\":2,\"bytes_written\":4096,"
                        "\"sequence\":4,\"readback_ok\":true,\"restart_ok\":true}"));
    // The frame log's period statistics fill the record's pacing object.
    SX_REQUIRE(Contains(first.record_json,
                        "\"pacing\":{\"p95_us\":16500,\"p99_us\":16500,\"hitches\":0,"
                        "\"frames\":3700,\"seconds\":61.050}"));

    // The produced document carries no path, no directory separator and no
    // address (the schema tags' own `/1` suffix is not a path).
    SX_REQUIRE(!Contains(first.record_json, temp.path()));
    SX_REQUIRE(!Contains(first.record_json, "\\"));
    SX_REQUIRE(!Contains(first.record_json, ":/"));
    SX_REQUIRE(!Contains(first.record_json, "0x"));
    SX_REQUIRE(!Contains(first.record_json, "record.json"));

    // Byte-identical output on two runs.
    const RunEvidenceBuildResult second =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(second.ok);
    SX_REQUIRE(second.record_json == first.record_json);
}

void TestSlowFixturePassesAt30FpsOnly() {
    TempDirectory temp("bw-run-evidence-tier30");
    RunFixture fixture;
    // 3700 frames at 33 ms: 122.1 s, 30.303 presented fps.
    fixture.frame_log = FrameLogText(3700, 33000);
    fixture.boot_report = BootReportText("clean", 3700, false, "");
    WriteFixture(temp, fixture);

    const PlayabilityVerdict at60 =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    SX_REQUIRE(!CriterionPassed(at60, PlayabilityCriterion::SustainedFrameRate));
    const auto* row60 = at60.Find(PlayabilityCriterion::SustainedFrameRate);
    SX_REQUIRE(row60 != nullptr && Contains(row60->detail, "below the 60fps tier floor"));

    const PlayabilityVerdict at30 =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k30Fps));
    SX_REQUIRE(at30.status == PlayabilityStatus::kPass);
    SX_REQUIRE(at30.tier == "30fps");
    SX_REQUIRE(at30.ExitCode() == 0);
}

void TestPacingDerivedFromFrameLog() {
    // 100 frames: 90 at 16 ms, 9 at 20 ms and 1 at 30 ms. Sum 1.65 s; nearest
    // rank p95 and p99 are both the 20 ms band; no period is over 50 ms.
    TempDirectory temp("bw-run-evidence-pacing");
    RunFixture fixture;
    std::vector<uint64_t> periods(90, 16000);
    periods.insert(periods.end(), 9, 20000);
    periods.push_back(30000);
    fixture.frame_log = FrameLogTextFromPeriods(periods);
    fixture.boot_report = BootReportText("clean", 100, false, "");
    WriteFixture(temp, fixture);
    const RunEvidenceBuildResult result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(result.ok);
    SX_REQUIRE(Contains(result.record_json,
                        "\"pacing\":{\"p95_us\":20000,\"p99_us\":20000,\"hitches\":0,"
                        "\"frames\":100,\"seconds\":1.650}"));
    const PlayabilityVerdict verdict = VerifyBuilt(result);
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::FramePacing));
    // The 1.65 s window still fails the 60 s sustained criterion.
    SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::SustainedFrameRate));

    // A log with no frame records carries no period statistics: pacing stays
    // absent honestly and the verifier names the missing fields.
    TempDirectory empty("bw-run-evidence-pacing-empty");
    RunFixture empty_fixture;
    empty_fixture.frame_log = FrameLogHeaderLine() + "\n";
    empty_fixture.boot_report = BootReportText("clean", 0, false, "");
    WriteFixture(empty, empty_fixture);
    const RunEvidenceBuildResult empty_result =
        BuildRunEvidenceRecordFromDirectory(empty.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(empty_result.ok);
    SX_REQUIRE(!Contains(empty_result.record_json, "\"pacing\""));
    const PlayabilityVerdict empty_verdict = VerifyBuilt(empty_result);
    SX_REQUIRE(!CriterionPassed(empty_verdict, PlayabilityCriterion::FramePacing));
    bool names_p95 = false;
    for (const std::string& field : empty_verdict.missing_fields) {
        if (field == "pacing.p95_us") names_p95 = true;
    }
    SX_REQUIRE(names_p95);

    // 4 of 100 periods over 50 ms: a hitch count over the 1 percent budget,
    // reported by the built record at the 30 fps tier where p95 and p99 pass.
    TempDirectory hitched("bw-run-evidence-pacing-hitched");
    RunFixture hitched_fixture;
    std::vector<uint64_t> hitched_periods(96, 16000);
    hitched_periods.insert(hitched_periods.end(), 4, 60000);
    hitched_fixture.frame_log = FrameLogTextFromPeriods(hitched_periods);
    hitched_fixture.boot_report = BootReportText("clean", 100, false, "");
    WriteFixture(hitched, hitched_fixture);
    const PlayabilityVerdict hitched_verdict = VerifyBuilt(
        BuildRunEvidenceRecordFromDirectory(hitched.path(), PlayabilityTier::k30Fps));
    SX_REQUIRE(!CriterionPassed(hitched_verdict, PlayabilityCriterion::FramePacing));
    const auto* hitched_row = hitched_verdict.Find(PlayabilityCriterion::FramePacing);
    SX_REQUIRE(hitched_row != nullptr);
    SX_REQUIRE(Contains(hitched_row->detail, "pacing.hitches"));
    SX_REQUIRE(!Contains(hitched_row->detail, "pacing.p95_us"));
    SX_REQUIRE(!Contains(hitched_row->detail, "pacing.p99_us"));
}

void TestDegradedBootFailsBoot() {
    TempDirectory temp("bw-run-evidence-boot");
    RunFixture fixture;
    fixture.boot_report = BootReportText("", 3700, false, "");
    WriteFixture(temp, fixture);
    const PlayabilityVerdict verdict =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    SX_REQUIRE(verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(verdict.ExitCode() == 1);
    SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::Boot));
    SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::FirstFrame));
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::SustainedFrameRate));
}

void TestDegradedFirstFrameFailsFirstFrame() {
    TempDirectory temp("bw-run-evidence-first-frame");
    RunFixture fixture;
    fixture.boot_report = BootReportText("clean", 0, false, "");
    WriteFixture(temp, fixture);
    const PlayabilityVerdict verdict =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    ExpectOnlyFailure(verdict, PlayabilityCriterion::FirstFrame);
    const auto* row = verdict.Find(PlayabilityCriterion::FirstFrame);
    SX_REQUIRE(row != nullptr && Contains(row->detail, "no frame was presented"));
}

void TestDegradedShortWindowFailsSustainedByName() {
    TempDirectory temp("bw-run-evidence-short-window");
    RunFixture fixture;
    // 300 frames at 16.5 ms: 4.95 s at 60.606 fps. The rate holds; the window
    // does not.
    fixture.frame_log = FrameLogText(300, 16500);
    fixture.boot_report = BootReportText("clean", 300, false, "");
    WriteFixture(temp, fixture);
    const PlayabilityVerdict verdict =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    ExpectOnlyFailure(verdict, PlayabilityCriterion::SustainedFrameRate);
    const auto* row = verdict.Find(PlayabilityCriterion::SustainedFrameRate);
    SX_REQUIRE(row != nullptr);
    SX_REQUIRE(Contains(row->detail, "shorter than the 60.000 s minimum"));
    SX_REQUIRE(Contains(row->detail, "4.950"));
}

void TestDegradedFaultFailsNoFatalFault() {
    TempDirectory temp("bw-run-evidence-fault");
    RunFixture device_lost;
    device_lost.boot_report = BootReportText("clean", 3700, true, "");
    WriteFixture(temp, device_lost);
    const PlayabilityVerdict lost =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    ExpectOnlyFailure(lost, PlayabilityCriterion::NoFatalFault);
    const auto* lost_row = lost.Find(PlayabilityCriterion::NoFatalFault);
    SX_REQUIRE(lost_row != nullptr && Contains(lost_row->detail, "device was lost"));

    RunFixture faulted;
    faulted.boot_report = BootReportText("clean", 3700, false, "access violation");
    WriteFixture(temp, faulted);
    const PlayabilityVerdict fault =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    ExpectOnlyFailure(fault, PlayabilityCriterion::NoFatalFault);

    RunFixture crashed;
    crashed.boot_report = BootReportText("crash", 3700, false, "");
    WriteFixture(temp, crashed);
    const PlayabilityVerdict crash =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    ExpectOnlyFailure(crash, PlayabilityCriterion::NoFatalFault);
}

void TestDegradedInputAndAudio() {
    TempDirectory temp("bw-run-evidence-input-audio");
    RunFixture no_input;
    no_input.input = InputText(false);
    WriteFixture(temp, no_input);
    const PlayabilityVerdict input_verdict =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    ExpectOnlyFailure(input_verdict, PlayabilityCriterion::InputPresent);

    RunFixture no_audio;
    no_audio.av_sync = AvSyncText(false);
    WriteFixture(temp, no_audio);
    const PlayabilityVerdict audio_verdict =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    ExpectOnlyFailure(audio_verdict, PlayabilityCriterion::AudioPresent);
}

void TestDegradedSaveEvidence() {
    TempDirectory temp("bw-run-evidence-save-degraded");
    RunFixture no_activity;
    no_activity.save = SaveEvidenceText(false, false, false);
    WriteFixture(temp, no_activity);
    const PlayabilityVerdict absent_verdict =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    ExpectOnlyFailure(absent_verdict, PlayabilityCriterion::SavePresent);
    const auto* absent_row = absent_verdict.Find(PlayabilityCriterion::SavePresent);
    SX_REQUIRE(absent_row != nullptr && Contains(absent_row->detail, "no save activity"));

    RunFixture no_readback;
    no_readback.save = SaveEvidenceText(true, false, true);
    WriteFixture(temp, no_readback);
    const PlayabilityVerdict readback_verdict =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    ExpectOnlyFailure(readback_verdict, PlayabilityCriterion::SavePresent);
    const auto* readback_row = readback_verdict.Find(PlayabilityCriterion::SavePresent);
    SX_REQUIRE(readback_row != nullptr && Contains(readback_row->detail, "not read back"));

    RunFixture no_restart;
    no_restart.save = SaveEvidenceText(true, true, false);
    WriteFixture(temp, no_restart);
    const PlayabilityVerdict restart_verdict =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    ExpectOnlyFailure(restart_verdict, PlayabilityCriterion::SavePresent);
    const auto* restart_row = restart_verdict.Find(PlayabilityCriterion::SavePresent);
    SX_REQUIRE(restart_row != nullptr && Contains(restart_row->detail, "fresh provider"));
}

// Issue #835: the additive restart_scope and ledger_ignored members of the
// save evidence document. An older save.json without them still parses (the
// passing fixture above proves it); a document that carries them passes
// through whole; an unknown restart_scope value or a non-count ledger_ignored
// is refused naming save.json.
void TestSaveEvidenceAdditiveMembers() {
    {
        TempDirectory temp("bw-run-evidence-save-ledger");
        RunFixture fixture;
        fixture.save =
            "{\"schema\":\"blackwall.save-evidence/1\",\"key\":\"save-0123456789abcdef\","
            "\"present\":true,\"write_count\":0,\"readback_count\":1,\"bytes_written\":0,"
            "\"sequence\":2,\"readback_ok\":true,\"restart_ok\":true,"
            "\"restart_scope\":\"cross_process\",\"ledger_ignored\":1}";
        WriteFixture(temp, fixture);
        const RunEvidenceBuildResult result =
            BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
        const PlayabilityVerdict verdict = VerifyBuilt(result);
        SX_REQUIRE(verdict.status == PlayabilityStatus::kPass);
        SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::SavePresent));
        SX_REQUIRE(Contains(result.record_json, "\"restart_scope\":\"cross_process\""));
        SX_REQUIRE(Contains(result.record_json, "\"ledger_ignored\":1"));
    }
    {
        TempDirectory temp("bw-run-evidence-save-process-scope");
        RunFixture fixture;
        fixture.save =
            "{\"schema\":\"blackwall.save-evidence/1\",\"key\":\"save-0123456789abcdef\","
            "\"present\":true,\"write_count\":1,\"readback_count\":1,\"bytes_written\":4,"
            "\"sequence\":4,\"readback_ok\":true,\"restart_ok\":true,"
            "\"restart_scope\":\"process\",\"ledger_ignored\":0}";
        WriteFixture(temp, fixture);
        const PlayabilityVerdict verdict =
            VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
        SX_REQUIRE(verdict.status == PlayabilityStatus::kPass);
    }
    {
        TempDirectory temp("bw-run-evidence-save-scope-bad");
        RunFixture fixture;
        fixture.save =
            "{\"schema\":\"blackwall.save-evidence/1\",\"key\":\"save-0123456789abcdef\","
            "\"present\":true,\"write_count\":1,\"readback_count\":1,\"bytes_written\":4,"
            "\"sequence\":4,\"readback_ok\":true,\"restart_ok\":true,"
            "\"restart_scope\":\"global\"}";
        WriteFixture(temp, fixture);
        const RunEvidenceBuildResult result =
            BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(Contains(result.error, "save.json"));
        SX_REQUIRE(Contains(result.error, "restart_scope"));
    }
    {
        TempDirectory temp("bw-run-evidence-save-ledger-bad");
        RunFixture fixture;
        fixture.save =
            "{\"schema\":\"blackwall.save-evidence/1\",\"key\":\"save-0123456789abcdef\","
            "\"present\":true,\"write_count\":1,\"readback_count\":1,\"bytes_written\":4,"
            "\"sequence\":4,\"readback_ok\":true,\"restart_ok\":true,"
            "\"ledger_ignored\":\"one\"}";
        WriteFixture(temp, fixture);
        const RunEvidenceBuildResult result =
            BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(Contains(result.error, "save.json"));
        SX_REQUIRE(Contains(result.error, "ledger_ignored"));
    }
}

void TestDegradedMemoryOverBudgetAndUnmeasured() {
    TempDirectory temp("bw-run-evidence-memory");
    RunFixture over;
    over.memory = MemoryText(true, 9000000000ull, 8589934592ull);
    WriteFixture(temp, over);
    const PlayabilityVerdict over_verdict =
        VerifyBuilt(BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps));
    ExpectOnlyFailure(over_verdict, PlayabilityCriterion::MemoryHeadroom);

    // An unmeasured memory reading invents no peak and no budget: the verifier
    // names both missing fields and fails evidence_completeness with them.
    RunFixture unmeasured;
    unmeasured.memory = MemoryText(false, 0, 0);
    WriteFixture(temp, unmeasured);
    const RunEvidenceBuildResult result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    const PlayabilityVerdict unmeasured_verdict = VerifyBuilt(result);
    SX_REQUIRE(unmeasured_verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(!CriterionPassed(unmeasured_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(!CriterionPassed(unmeasured_verdict, PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(!Contains(result.record_json, "peak_commit_bytes"));
    SX_REQUIRE(!Contains(result.record_json, "budget_bytes"));
    bool names_peak = false;
    bool names_budget = false;
    for (const std::string& field : unmeasured_verdict.missing_fields) {
        if (field == "memory.peak_commit_bytes") names_peak = true;
        if (field == "memory.budget_bytes") names_budget = true;
    }
    SX_REQUIRE(names_peak);
    SX_REQUIRE(names_budget);
}

void TestMissingArtifactNamesFileAndCriterion() {
    struct Case {
        const char* file;
        const char* criterion;
    };
    const Case cases[] = {
        {kRunEvidenceRunFile, "evidence_completeness"},
        {kRunEvidenceBootReportFile, "first_frame"},
        {kRunEvidenceFrameLogFile, "sustained_frame_rate"},
        {kRunEvidenceInputFile, "input_present"},
        {kRunEvidenceSaveFile, "save_present"},
        {kRunEvidenceMemoryFile, "memory_headroom"},
    };
    for (const Case& item : cases) {
        TempDirectory temp("bw-run-evidence-missing");
        WriteFixture(temp, RunFixture{});
        std::error_code ec;
        std::filesystem::remove(temp.file(item.file), ec);
        SX_REQUIRE(!ec);
        const RunEvidenceBuildResult result =
            BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(Contains(result.error, item.file));
        SX_REQUIRE(Contains(result.error, item.criterion));
        SX_REQUIRE(Contains(result.error, "missing artifact"));
    }
}

// Issue #836: no boot audio evidence producer exists yet, so the emitter skips
// av-sync.json with a named reason. The builder accepts its absence as audio
// absent (the record's audio member states present false, never an invented
// audio document) and the verifier fails only audio_present naming it.
void TestAbsentAudioEvidenceIsAudioAbsentNotRefused() {
    TempDirectory temp("bw-run-evidence-audio-absent");
    WriteFixture(temp, RunFixture{});
    std::error_code ec;
    std::filesystem::remove(temp.file(kRunEvidenceAvSyncFile), ec);
    SX_REQUIRE(!ec);
    const RunEvidenceBuildResult result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(result.ok);
    SX_REQUIRE(Contains(result.record_json, "\"audio\":{\"present\":false}"));
    const PlayabilityVerdict verdict = VerifyBuilt(result);
    SX_REQUIRE(verdict.status == PlayabilityStatus::kCriteriaFailed);
    ExpectOnlyFailure(verdict, PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::EvidenceCompleteness));
    const auto* row = verdict.Find(PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(row != nullptr && Contains(row->detail, "no audio"));
    SX_REQUIRE(Contains(verdict.summary, "audio_present"));
    SX_REQUIRE(std::string(kRunEvidenceAudioAbsentReason) == "no-audio-evidence-document");
}

// Issue #836: the emitter's run manifest and memory documents. The run manifest
// carries only the schema and the title id and refuses a path-like id; the
// memory document states measured false rather than zero-filling, and takes the
// generic VRAM-band commit ceiling when no budget was stated.
void TestRunEvidenceDirectoryEmitterDocuments() {
    TempDirectory temp("bw-run-evidence-dir-emitter");
    const std::string nested = (std::filesystem::path(temp.path()) / "nested" / "run").string();
    std::string error = "unset";
    SX_REQUIRE(PrepareRunEvidenceDirectory(nested, &error));
    SX_REQUIRE(std::filesystem::is_directory(nested));
    SX_REQUIRE(error.empty());

    error.clear();
    const std::string manifest = RunEvidenceRunManifestJson("synthetic-playable-run", &error);
    SX_REQUIRE(error.empty());
    SX_REQUIRE(manifest == std::string("{\"schema\":\"") + kRunEvidenceDirectorySchema +
                               "\",\"title_id\":\"synthetic-playable-run\"}");
    SX_REQUIRE(!Contains(manifest, temp.path()));
    error.clear();
    SX_REQUIRE(RunEvidenceRunManifestJson("../leak/title", &error).empty());
    SX_REQUIRE(Contains(error, "title_id"));
    error.clear();
    SX_REQUIRE(WriteRunEvidenceRunManifest(nested, "synthetic-playable-run", &error));
    SX_REQUIRE(error.empty());
    SX_REQUIRE(ReadFile(std::filesystem::path(nested) / kRunEvidenceRunFile) == manifest + "\n");

    MemoryTelemetry telemetry;
    telemetry.rss_bytes = 1000;
    telemetry.peak_rss_bytes = 2000;
    telemetry.commit_bytes = 500;
    telemetry.peak_commit_bytes = 4000;
    telemetry.tracked_gpu_bytes = 300;
    const std::string measured = RunEvidenceMemoryJson(telemetry, 8000, 0);
    SX_REQUIRE(Contains(measured, std::string("{\"schema\":\"") + kRunEvidenceMemorySchema +
                                          "\",\"measured\":true"));
    SX_REQUIRE(Contains(measured, "\"peak_commit_bytes\":4000"));
    SX_REQUIRE(Contains(measured, "\"budget_bytes\":8000"));
    SX_REQUIRE(Contains(measured, "\"rss_bytes\":1000"));
    SX_REQUIRE(Contains(measured, "\"peak_rss_bytes\":2000"));
    SX_REQUIRE(Contains(measured, "\"commit_bytes\":500"));
    SX_REQUIRE(Contains(measured, "\"tracked_gpu_bytes\":300"));
    // No stated budget takes the generic policy commit ceiling for the band:
    // 6to10gib commits up to 6 GiB.
    const std::string policy_budget =
        RunEvidenceMemoryJson(telemetry, 0, 6ull * 1024ull * 1024ull * 1024ull);
    SX_REQUIRE(Contains(policy_budget, "\"budget_bytes\":6442450944"));
    SX_REQUIRE(Contains(policy_budget, "\"dedicated_video_memory_bytes\":6442450944"));
    const MemoryTelemetry empty;
    const std::string unmeasured = RunEvidenceMemoryJson(empty, 8000, 0);
    SX_REQUIRE(unmeasured == std::string("{\"schema\":\"") + kRunEvidenceMemorySchema +
                                     "\",\"measured\":false}");
    error.clear();
    SX_REQUIRE(WriteRunEvidenceMemoryJson(nested, telemetry, 8000, 0, &error));
    SX_REQUIRE(error.empty());
    SX_REQUIRE(ReadFile(std::filesystem::path(nested) / kRunEvidenceMemoryFile) ==
               measured + "\n");
    SX_REQUIRE(!Contains(measured, temp.path()));
    SX_REQUIRE(RunEvidenceDirectoryPath(nested, kRunEvidenceRunFile) ==
               (std::filesystem::path(nested) / kRunEvidenceRunFile).string());
}

// Issue #935: the run-directory memory document carries an optional growth
// object, the single-sample document keeps today's shape, and the offline
// builder carries the growth object into the record's memory section so the
// growth verdict passes inside tolerance and fails naming it above tolerance.
void TestMemoryDocumentGrowthObject() {
    TempDirectory temp("bw-run-evidence-memory-growth");
    MemoryTelemetry telemetry;
    telemetry.rss_bytes = 1000;
    telemetry.peak_rss_bytes = 2000;
    telemetry.commit_bytes = 500;
    telemetry.peak_commit_bytes = 4000;
    telemetry.tracked_gpu_bytes = 300;

    // A single-sample document validates under its schema tag, carries no
    // growth object and carries no user path.
    const std::string single = RunEvidenceMemoryJson(telemetry, 8000, 0);
    blackwall::diag::Json single_doc;
    std::string parse_error;
    SX_REQUIRE(blackwall::diag::Json::Parse(single, &single_doc, &parse_error));
    const blackwall::diag::Json* single_schema = single_doc.Find("schema");
    SX_REQUIRE(single_schema != nullptr &&
               single_schema->text == kRunEvidenceMemorySchema);
    SX_REQUIRE(single_doc.Find("growth") == nullptr);
    SX_REQUIRE(!Contains(single, "growth"));
    SX_REQUIRE(!Contains(single, temp.path()));
    SX_REQUIRE(!Contains(single, "Users"));
    SX_REQUIRE(single.find('\\') == std::string::npos);
    // One sample through the growth argument is still below the two-sample
    // threshold and omits the object.
    RunEvidenceMemoryGrowth one;
    one.samples = 1;
    SX_REQUIRE(!Contains(RunEvidenceMemoryJson(telemetry, 8000, 0, &one), "growth"));

    // Two or more samples emit the growth object with the drift bytes and the
    // window duration.
    RunEvidenceMemoryGrowth many;
    many.samples = 4;
    many.growth_detected = false;
    many.rss_drift_bytes = 1024;
    many.commit_drift_bytes = -2048;
    many.gpu_drift_bytes = 0;
    many.window_seconds = 0.5;
    const std::string with_growth = RunEvidenceMemoryJson(telemetry, 8000, 0, &many);
    SX_REQUIRE(Contains(with_growth,
                        "\"growth\":{\"samples\":4,\"growth_detected\":false,"
                        "\"rss_drift_bytes\":1024,\"commit_drift_bytes\":-2048,"
                        "\"gpu_drift_bytes\":0,\"window_seconds\":0.500}"));
    SX_REQUIRE(blackwall::diag::Json::Parse(with_growth, &single_doc, &parse_error));
    SX_REQUIRE(single_doc.Find("growth") != nullptr);

    // The builder accepts a single-sample memory document as today and emits no
    // growth member.
    RunFixture single_fixture;
    WriteFixture(temp, single_fixture);
    const RunEvidenceBuildResult single_result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(single_result.ok);
    SX_REQUIRE(!Contains(single_result.record_json, "\"growth\""));

    // A growth object inside tolerance is carried into the record and passes
    // memory_headroom.
    RunFixture inside;
    inside.memory =
        std::string("{\"schema\":\"") + kRunEvidenceMemorySchema +
        "\",\"measured\":true,\"peak_commit_bytes\":3435973836,\"budget_bytes\":8589934592,"
        "\"dedicated_video_memory_bytes\":17179869184,\"growth\":{\"samples\":6,"
        "\"growth_detected\":false,\"rss_drift_bytes\":1048576,\"commit_drift_bytes\":2097152,"
        "\"gpu_drift_bytes\":0,\"window_seconds\":0.500}}";
    WriteFixture(temp, inside);
    const RunEvidenceBuildResult inside_result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(inside_result.ok);
    SX_REQUIRE(Contains(inside_result.record_json,
                        "\"growth\":{\"samples\":6,\"growth_detected\":false,"
                        "\"rss_drift_bytes\":1048576,\"commit_drift_bytes\":2097152,"
                        "\"gpu_drift_bytes\":0,\"window_seconds\":0.500}"));
    const PlayabilityVerdict inside_verdict = VerifyBuilt(inside_result);
    SX_REQUIRE(CriterionPassed(inside_verdict, PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(inside_verdict.passed());

    // Drift above the 16 MiB tolerance with the growth flag set fails
    // memory_headroom naming the growth field.
    RunFixture drifted;
    drifted.memory =
        std::string("{\"schema\":\"") + kRunEvidenceMemorySchema +
        "\",\"measured\":true,\"peak_commit_bytes\":3435973836,\"budget_bytes\":8589934592,"
        "\"dedicated_video_memory_bytes\":17179869184,\"growth\":{\"samples\":6,"
        "\"growth_detected\":true,\"rss_drift_bytes\":33554432,\"commit_drift_bytes\":33554432,"
        "\"gpu_drift_bytes\":0,\"window_seconds\":0.500}}";
    WriteFixture(temp, drifted);
    const RunEvidenceBuildResult drifted_result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(drifted_result.ok);
    SX_REQUIRE(Contains(drifted_result.record_json, "\"growth_detected\":true"));
    SX_REQUIRE(Contains(drifted_result.record_json, "\"commit_drift_bytes\":33554432"));
    const PlayabilityVerdict drifted_verdict = VerifyBuilt(drifted_result);
    SX_REQUIRE(drifted_verdict.status == PlayabilityStatus::kCriteriaFailed);
    const auto* memory_row =
        drifted_verdict.Find(PlayabilityCriterion::MemoryHeadroom);
    SX_REQUIRE(memory_row != nullptr && !memory_row->passed);
    SX_REQUIRE(Contains(memory_row->detail, "memory.growth.samples"));
    SX_REQUIRE(Contains(memory_row->detail, "memory.growth.growth_detected"));
    SX_REQUIRE(Contains(drifted_verdict.summary, "memory_headroom"));

    // A growth object of the wrong type is refused naming the artifact and the
    // field, never silently dropped.
    RunFixture malformed;
    malformed.memory =
        std::string("{\"schema\":\"") + kRunEvidenceMemorySchema +
        "\",\"measured\":true,\"peak_commit_bytes\":3435973836,\"budget_bytes\":8589934592,"
        "\"growth\":[]}";
    WriteFixture(temp, malformed);
    const RunEvidenceBuildResult malformed_result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(!malformed_result.ok);
    SX_REQUIRE(Contains(malformed_result.error, "memory.json"));
    SX_REQUIRE(Contains(malformed_result.error, "memory.growth"));
}

void TestWrongSchemaTagsAndFieldsRefused() {
    struct Case {
        const char* file;
        const char* bad_text;
    };
    const Case cases[] = {
        {kRunEvidenceRunFile,
         "{\"schema\":\"blackwall.run-evidence-dir/9\",\"title_id\":\"synthetic\"}"},
        {kRunEvidenceBootReportFile,
         "{\"schema\":\"blackwall.boot-report/2\",\"exit_class\":\"clean\",\"frames_presented\":1,"
         "\"device_lost\":false}"},
        {kRunEvidenceAvSyncFile,
         "{\"schema\":\"blackwall.av-sync.evidence/9\",\"present\":true}"},
        {kRunEvidenceInputFile,
         "{\"schema\":\"blackwall.input-evidence/9\",\"present\":true}"},
        {kRunEvidenceSaveFile,
         "{\"schema\":\"blackwall.save-evidence/9\",\"key\":\"save-0123456789abcdef\","
         "\"present\":true,\"write_count\":1,\"readback_count\":1,\"bytes_written\":1,"
         "\"sequence\":1,\"readback_ok\":true,\"restart_ok\":true}"},
        {kRunEvidenceMemoryFile,
         "{\"schema\":\"blackwall.run-memory/9\",\"measured\":true,\"peak_commit_bytes\":1,"
         "\"budget_bytes\":2}"},
    };
    for (const Case& item : cases) {
        TempDirectory temp("bw-run-evidence-schema");
        WriteFixture(temp, RunFixture{});
        WriteFile(temp.file(item.file), item.bad_text);
        const RunEvidenceBuildResult result =
            BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(Contains(result.error, item.file));
        SX_REQUIRE(Contains(result.error, "schema"));
    }

    // A field of the wrong type is refused too, and a path-like title id is
    // never written into the record.
    {
        TempDirectory temp("bw-run-evidence-fields");
        RunFixture fixture;
        fixture.boot_report = BootReportText("clean", 3700, false, "");
        fixture.memory =
            std::string("{\"schema\":\"") + kRunEvidenceMemorySchema +
            "\",\"measured\":true,\"peak_commit_bytes\":\"big\",\"budget_bytes\":2}";
        WriteFixture(temp, fixture);
        const RunEvidenceBuildResult result =
            BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(Contains(result.error, "peak_commit_bytes"));
    }
    // A truncated or member-invalid save.json is refused naming the artifact
    // and the criterion, never read as an empty save.
    {
        TempDirectory temp("bw-run-evidence-save-truncated");
        RunFixture fixture;
        fixture.save = "{\"schema\":\"blackwall.save-evidence/1\",\"key\":\"save-0123456789abcdef\"";
        WriteFixture(temp, fixture);
        const RunEvidenceBuildResult result =
            BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(Contains(result.error, "save.json"));
        SX_REQUIRE(Contains(result.error, "invalid artifact"));
    }
    {
        TempDirectory temp("bw-run-evidence-save-fields");
        RunFixture fixture;
        fixture.save =
            "{\"schema\":\"blackwall.save-evidence/1\",\"key\":\"save-0123456789abcdef\","
            "\"present\":true,\"write_count\":\"two\",\"readback_count\":1,"
            "\"bytes_written\":1,\"sequence\":1,\"readback_ok\":true,\"restart_ok\":true}";
        WriteFixture(temp, fixture);
        const RunEvidenceBuildResult result =
            BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(Contains(result.error, "save.json"));
        SX_REQUIRE(Contains(result.error, "required member"));
    }
    {
        TempDirectory temp("bw-run-evidence-title-path");
        RunFixture fixture;
        fixture.run = RunText("../leak/title");
        WriteFixture(temp, fixture);
        const RunEvidenceBuildResult result =
            BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(Contains(result.error, "title_id"));
    }
    {
        TempDirectory temp("bw-run-evidence-not-a-dir");
        const RunEvidenceBuildResult result = BuildRunEvidenceRecordFromDirectory(
            (std::filesystem::path(temp.path()) / "absent").string(), PlayabilityTier::k60Fps);
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(Contains(result.error, "directory"));
    }
}

// ---------------------------------------------------------------------------
// The live accumulator
// ---------------------------------------------------------------------------

RunEvidenceConfig PassConfig() {
    RunEvidenceConfig config;
    config.title_id = "synthetic-playable-run";
    config.tier = PlayabilityTier::k60Fps;
    config.memory_budget_bytes = 8589934592ull;
    return config;
}

constexpr uint64_t kMiB = 1024ull * 1024ull;

void ArmPassingRun(RunEvidenceAccumulator* acc) {
    acc->SetExitClass("clean");
    acc->SetInputPresent(true);
    acc->SetAudioPresent(true);
    acc->SetSaveEvidenceJson(SaveEvidenceText(true, true, true));
    acc->SampleMemoryBytes(128ull * kMiB, 2048ull * kMiB);
}

void TestAccumulatorSynthetic60sPassesAt60Fps() {
    RunEvidenceAccumulator acc(PassConfig());
    acc.MarkRunStart(0);
    ArmPassingRun(&acc);
    // 3601 presented frames at 60 Hz over exactly 60 s, injected clock.
    for (int i = 0; i <= 3600; ++i) {
        acc.RecordPacerFrame(static_cast<int64_t>(i) * 1000000 / 60, true);
    }
    const RunEvidenceWindow window = acc.SustainedWindow();
    SX_REQUIRE(window.frames == 3601u);
    SX_REQUIRE(window.seconds >= 60.0 && window.seconds <= 60.000001);
    SX_REQUIRE(window.presented_fps >= 60.0 && window.presented_fps <= 60.000001);
    SX_REQUIRE(acc.frames_presented() == 3601u);
    SX_REQUIRE(acc.window_sample_count() == 3601u);

    const std::string json = acc.RecordJson();
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(json);
    SX_REQUIRE(verdict.status == PlayabilityStatus::kPass);
    SX_REQUIRE(verdict.passed());
    SX_REQUIRE(verdict.ExitCode() == 0);
    SX_REQUIRE(verdict.title_id == "synthetic-playable-run");
    SX_REQUIRE(verdict.tier == "60fps");
    SX_REQUIRE(Contains(json, std::string("\"schema\":\"") + kRunEvidenceSchema + "\""));
    // The record carries the id the schema requires and no path or address.
    SX_REQUIRE(!Contains(json, "\\"));
    SX_REQUIRE(!Contains(json, ":/"));
    SX_REQUIRE(!Contains(json, "0x"));

    // Byte-identical output on two emissions of the same observations.
    SX_REQUIRE(acc.RecordJson() == json);
}

void TestAccumulatorShortRunFailsSustained() {
    RunEvidenceAccumulator acc(PassConfig());
    acc.MarkRunStart(0);
    ArmPassingRun(&acc);
    // 301 frames over 5 s at 60 Hz: the rate holds, the window does not.
    for (int i = 0; i <= 300; ++i) {
        acc.RecordPacerFrame(static_cast<int64_t>(i) * 1000000 / 60, true);
    }
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(acc.RecordJson());
    SX_REQUIRE(verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(verdict.ExitCode() == 1);
    const auto* row = verdict.Find(PlayabilityCriterion::SustainedFrameRate);
    SX_REQUIRE(row != nullptr);
    SX_REQUIRE(!row->passed);
    SX_REQUIRE(Contains(row->detail, "shorter than the 60.000 s minimum"));
    SX_REQUIRE(Contains(row->detail, "5.000"));
    for (const auto& other : verdict.criteria) {
        if (other.criterion != PlayabilityCriterion::SustainedFrameRate) {
            SX_REQUIRE(other.passed);
        }
    }
}

void TestAccumulatorPeakCommitMonotone() {
    RunEvidenceAccumulator acc(PassConfig());
    const uint64_t samples_mib[] = {100, 500, 300, 700, 200};
    uint64_t previous_peak = 0;
    uint64_t expected_peak = 0;
    for (const uint64_t mib : samples_mib) {
        acc.SampleMemoryBytes(mib * kMiB, mib * kMiB);
        expected_peak = std::max(expected_peak, mib * kMiB);
        // The peak is monotone and never below any sampled point.
        SX_REQUIRE(acc.peak_private_commit_bytes() >= previous_peak);
        SX_REQUIRE(acc.peak_private_commit_bytes() >= mib * kMiB);
        SX_REQUIRE(acc.peak_private_commit_bytes() == expected_peak);
        previous_peak = acc.peak_private_commit_bytes();
    }
    SX_REQUIRE(acc.memory_samples() == 5u);
    SX_REQUIRE(acc.peak_private_commit_bytes() == 700ull * kMiB);
    SX_REQUIRE(acc.memory_measured());

    // The runner's own whole-MiB telemetry feeds the same maxima.
    MemoryTelemetry telemetry;
    telemetry.ram_mb = 2048;
    telemetry.committed_mb = 1024;
    acc.SampleMemory(telemetry);
    SX_REQUIRE(acc.peak_private_commit_bytes() == 1024ull * kMiB);
    SX_REQUIRE(acc.peak_working_set_bytes() == 2048ull * kMiB);
    SX_REQUIRE(acc.memory_samples() == 6u);
}

// Issue #1015: the accumulator reports the true running maximum of the tracked
// GPU bytes, not the instantaneous reading, and the memory document states
// both: the peak comes from the sampler's peak when it has one and falls back
// to the instantaneous reading only when no peak was recorded.
void TestAccumulatorPeakTrackedGpuBytes() {
    RunEvidenceAccumulator acc(PassConfig());
    acc.SetExitClass("clean");
    acc.SampleMemoryBytes(64ull * kMiB, 256ull * kMiB, 100ull * kMiB);
    SX_REQUIRE(acc.tracked_gpu_bytes() == 100ull * kMiB);
    SX_REQUIRE(acc.peak_tracked_gpu_bytes() == 100ull * kMiB);
    acc.SampleMemoryBytes(64ull * kMiB, 256ull * kMiB, 400ull * kMiB);
    acc.SampleMemoryBytes(64ull * kMiB, 256ull * kMiB, 150ull * kMiB);
    SX_REQUIRE(acc.tracked_gpu_bytes() == 150ull * kMiB);
    SX_REQUIRE(acc.peak_tracked_gpu_bytes() == 400ull * kMiB);
    const std::string json = acc.RecordJson();
    SX_REQUIRE(Contains(json, "\"tracked_gpu_bytes\":157286400"));
    SX_REQUIRE(Contains(json, "\"peak_tracked_gpu_bytes\":419430400"));

    MemoryTelemetry telemetry;
    telemetry.rss_bytes = 1000;
    telemetry.peak_rss_bytes = 2000;
    telemetry.commit_bytes = 500;
    telemetry.peak_commit_bytes = 4000;
    telemetry.tracked_gpu_bytes = 150;
    telemetry.peak_tracked_gpu_bytes = 400;
    const std::string doc = RunEvidenceMemoryJson(telemetry, 8000, 0);
    SX_REQUIRE(Contains(doc, "\"tracked_gpu_bytes\":150"));
    SX_REQUIRE(Contains(doc, "\"peak_tracked_gpu_bytes\":400"));
    telemetry.peak_tracked_gpu_bytes = 0;
    const std::string fallback = RunEvidenceMemoryJson(telemetry, 8000, 0);
    SX_REQUIRE(Contains(fallback, "\"peak_tracked_gpu_bytes\":150"));

    // A telemetry sample carrying an explicit peak raises the accumulator's
    // running maximum without overwriting the instantaneous reading.
    RunEvidenceAccumulator telemetry_acc(PassConfig());
    telemetry_acc.SampleMemory(telemetry);
    telemetry.tracked_gpu_bytes = 300;
    telemetry.peak_tracked_gpu_bytes = 900;
    telemetry_acc.SampleMemory(telemetry);
    SX_REQUIRE(telemetry_acc.tracked_gpu_bytes() == 300u);
    SX_REQUIRE(telemetry_acc.peak_tracked_gpu_bytes() == 900u);
}

void TestAccumulatorWindowSlidesOverLastMinute() {
    RunEvidenceAccumulator acc(PassConfig());
    acc.MarkRunStart(0);
    ArmPassingRun(&acc);
    // 60 s at 60 Hz, then 60 s at 30 Hz: the window holds only the last 60 s.
    for (int i = 0; i <= 3600; ++i) {
        acc.RecordPacerFrame(static_cast<int64_t>(i) * 1000000 / 60, true);
    }
    for (int i = 1; i <= 1800; ++i) {
        acc.RecordPacerFrame(60000000 + static_cast<int64_t>(i) * 1000000 / 30, true);
    }
    const RunEvidenceWindow window = acc.SustainedWindow();
    SX_REQUIRE(window.seconds >= 60.0 && window.seconds <= 60.0001);
    SX_REQUIRE(window.presented_fps >= 29.99 && window.presented_fps <= 30.001);
    SX_REQUIRE(acc.frames_presented() == 5401u);
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(acc.RecordJson());
    const auto* row = verdict.Find(PlayabilityCriterion::SustainedFrameRate);
    SX_REQUIRE(row != nullptr && !row->passed);
    SX_REQUIRE(Contains(row->detail, "below the 60fps tier floor"));
}

void TestAccumulatorMemoryIsBounded() {
    RunEvidenceAccumulator acc(PassConfig());
    ArmPassingRun(&acc);
    // 100,000 frames at 1 ms over 100 s: far more than the timestamp buffer
    // holds (16,384 covers the last 16.383 s at this rate). The window still
    // spans the last 60 s because the frames the buffer evicts while they are
    // inside the window are counted in the bucket ring.
    for (int i = 0; i < 100000; ++i) {
        acc.RecordPacerFrame(static_cast<int64_t>(i) * 1000, true);
    }
    SX_REQUIRE(acc.frames_presented() == 100000u);
    SX_REQUIRE(acc.window_sample_count() == kRunEvidenceMaxWindowSamples);
    const RunEvidenceWindow window = acc.SustainedWindow();
    SX_REQUIRE(window.seconds >= 60.0 && window.seconds <= 60.0001);
    SX_REQUIRE(window.presented_fps >= 999.0 && window.presented_fps <= 1001.0);
    SX_REQUIRE(window.frames > kRunEvidenceMaxWindowSamples);
    SX_REQUIRE(window.frames >= 59900u && window.frames <= 60100u);
    // The real verifier passes the sustained criterion, and the whole record,
    // over that run at the 60 fps tier.
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(acc.RecordJson());
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::SustainedFrameRate));
    SX_REQUIRE(verdict.status == PlayabilityStatus::kPass);

    RunEvidenceConfig small = PassConfig();
    small.max_window_samples = 8;
    RunEvidenceAccumulator bounded(small);
    for (int i = 0; i < 100; ++i) {
        bounded.RecordPacerFrame(static_cast<int64_t>(i) * 16667, true);
    }
    SX_REQUIRE(bounded.window_sample_count() == 8u);
    // The whole 1.65 s short window is still counted, though the timestamp
    // buffer held only the last 8 samples.
    const RunEvidenceWindow small_window = bounded.SustainedWindow();
    SX_REQUIRE(small_window.seconds >= 1.64 && small_window.seconds <= 1.66);
    SX_REQUIRE(small_window.frames == 100u);
    SX_REQUIRE(small_window.presented_fps >= 59.0 && small_window.presented_fps <= 61.0);
}

void TestAccumulatorFirstFrameTimingAndRefusals() {
    RunEvidenceAccumulator acc(PassConfig());
    acc.MarkRunStart(1000000);
    acc.RecordPacerFrame(1000000, false);
    SX_REQUIRE(!acc.first_frame_seen());
    SX_REQUIRE(acc.first_frame_ms() == 0.0);
    SX_REQUIRE(acc.frames_refused() == 1u);
    SX_REQUIRE(acc.frames_presented() == 0u);
    SX_REQUIRE(acc.window_sample_count() == 0u);
    acc.RecordPacerFrame(1016500, true);
    SX_REQUIRE(acc.first_frame_seen());
    SX_REQUIRE(acc.first_frame_ms() == 16.5);
    // A refused present stays out of the window and the presented count.
    acc.RecordPacerFrame(1066500, false);
    SX_REQUIRE(acc.frames_refused() == 2u);
    SX_REQUIRE(acc.frames_presented() == 1u);
    SX_REQUIRE(acc.window_sample_count() == 1u);
}

void TestAccumulatorInventsNoZeroFilledFields() {
    RunEvidenceConfig config;
    config.title_id = "synthetic-playable-run";
    config.tier = PlayabilityTier::k60Fps;
    // No memory sample and no budget stated.
    RunEvidenceAccumulator acc(config);
    acc.MarkRunStart(0);
    acc.SetExitClass("clean");
    for (int i = 0; i <= 3600; ++i) {
        acc.RecordPacerFrame(static_cast<int64_t>(i) * 1000000 / 60, true);
    }
    const std::string json = acc.RecordJson();
    SX_REQUIRE(Contains(json, "\"measured\":false"));
    SX_REQUIRE(!Contains(json, "peak_commit_bytes"));
    SX_REQUIRE(!Contains(json, "budget_bytes"));
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(json);
    SX_REQUIRE(verdict.status == PlayabilityStatus::kCriteriaFailed);
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::Boot));
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::SustainedFrameRate));
    SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::AudioPresent));
    SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::SavePresent));
    SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::MemoryHeadroom));

    // Measured with no budget: the peak travels, the budget is not invented.
    RunEvidenceAccumulator measured(config);
    measured.SetExitClass("clean");
    measured.SampleMemoryBytes(64ull * kMiB, 1024ull * kMiB);
    measured.SetAudioEvidenceJson(AvSyncText(true));
    measured.SetInputEvidenceJson(InputText(true));
    const std::string measured_json = measured.RecordJson();
    SX_REQUIRE(Contains(measured_json, "\"peak_commit_bytes\":1073741824"));
    SX_REQUIRE(!Contains(measured_json, "budget_bytes"));
    SX_REQUIRE(Contains(measured_json, "\"within_budget\":true"));
    const PlayabilityVerdict measured_verdict = VerifyPlayabilityEvidence(measured_json);
    SX_REQUIRE(CriterionPassed(measured_verdict, PlayabilityCriterion::AudioPresent));
    SX_REQUIRE(CriterionPassed(measured_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(!CriterionPassed(measured_verdict, PlayabilityCriterion::SavePresent));
    SX_REQUIRE(!CriterionPassed(measured_verdict, PlayabilityCriterion::MemoryHeadroom));
}

void TestSessionWritesRecordOnFinish() {
    TempDirectory temp("bw-run-evidence-session");
    RunEvidenceConfig config = PassConfig();
    const std::string out_path = (std::filesystem::path(temp.path()) / "record.json").string();
    {
        RunEvidenceSession session(config, out_path);
        // The run starts when the pacer opens its first slot; the first frame
        // closes 16.5 ms later.
        session.MarkRunStart(1000000);
        for (int i = 0; i <= 3600; ++i) {
            session.OnPresent(1016500 + static_cast<int64_t>(i) * 1000000 / 60, true);
        }
        SX_REQUIRE(session.observed());
        SX_REQUIRE(session.accumulator().first_frame_ms() == 16.5);
        SX_REQUIRE(session.Finish(blackwall::kRunEvidenceExitClean));
        SX_REQUIRE(session.Finish(blackwall::kRunEvidenceExitClean));  // idempotent
    }
    const std::string written = ReadFile(out_path);
    SX_REQUIRE(Contains(written, "\"exit_class\":\"clean\""));
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
    SX_REQUIRE(verdict.title_id == "synthetic-playable-run");
    SX_REQUIRE(verdict.tier == "60fps");
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::Boot));
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::FirstFrame));
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::SustainedFrameRate));
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::MemoryHeadroom));
    // The live writer measures frames and memory only: input and audio evidence
    // stay absent until their producers wire in, and the record says so.
    SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::AudioPresent));
    SX_REQUIRE(!Contains(written, out_path));
}

void TestSessionNonZeroExitDoesNotClaimClean() {
    TempDirectory temp("bw-run-evidence-session-nonzero");
    const std::string out_path = (std::filesystem::path(temp.path()) / "record.json").string();
    {
        RunEvidenceSession session(PassConfig(), out_path);
        session.MarkRunStart(0);
        for (int i = 0; i <= 3600; ++i) {
            session.OnPresent(static_cast<int64_t>(i) * 1000000 / 60, true);
        }
        SX_REQUIRE(session.Finish(blackwall::kRunEvidenceExitGuestNonZero));
    }
    const std::string written = ReadFile(out_path);
    SX_REQUIRE(Contains(written, "\"exit_class\":\"guest_exit_nonzero\""));
    SX_REQUIRE(!Contains(written, "\"exit_class\":\"clean\""));
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::Boot));
    SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));
    const auto* row = verdict.Find(PlayabilityCriterion::NoFatalFault);
    SX_REQUIRE(row != nullptr);
    SX_REQUIRE(Contains(row->detail, "guest_exit_nonzero"));
    SX_REQUIRE(verdict.status == PlayabilityStatus::kCriteriaFailed);
}

void TestSessionDestructorFallbackNeverClaimsClean() {
    TempDirectory temp("bw-run-evidence-session-fallback");
    // A session destroyed without an explicit Finish and without a class the
    // runner published writes `unknown`, never `clean`.
    SetEnvText(blackwall::kRunEvidenceExitClassSwitchName, "");
    const std::string unknown_path =
        (std::filesystem::path(temp.path()) / "unknown.json").string();
    {
        RunEvidenceSession session(PassConfig(), unknown_path);
        for (int i = 0; i <= 60; ++i) {
            session.OnPresent(static_cast<int64_t>(i) * 16667, true);
        }
    }
    const std::string unknown_written = ReadFile(unknown_path);
    SX_REQUIRE(Contains(unknown_written, "\"exit_class\":\"unknown\""));
    SX_REQUIRE(!Contains(unknown_written, "\"exit_class\":\"clean\""));
    const PlayabilityVerdict unknown_verdict = VerifyPlayabilityEvidence(unknown_written);
    SX_REQUIRE(CriterionPassed(unknown_verdict, PlayabilityCriterion::Boot));
    SX_REQUIRE(!CriterionPassed(unknown_verdict, PlayabilityCriterion::NoFatalFault));

    // The non-clean class the runner published for the process reaches the
    // fallback and is stated in the record.
    const std::string published_path =
        (std::filesystem::path(temp.path()) / "published.json").string();
    SetEnvText(blackwall::kRunEvidenceExitClassSwitchName,
               blackwall::kRunEvidenceExitGuestNonZero);
    {
        RunEvidenceSession session(PassConfig(), published_path);
        for (int i = 0; i <= 60; ++i) {
            session.OnPresent(static_cast<int64_t>(i) * 16667, true);
        }
    }
    SetEnvText(blackwall::kRunEvidenceExitClassSwitchName, "");
    const std::string published_written = ReadFile(published_path);
    SX_REQUIRE(Contains(published_written, "\"exit_class\":\"guest_exit_nonzero\""));
    SX_REQUIRE(!Contains(published_written, "\"exit_class\":\"clean\""));

    // A session that observed no frame writes no record at all, so a module
    // that only created the session cannot overwrite another module's record.
    const std::string empty_path = (std::filesystem::path(temp.path()) / "empty.json").string();
    {
        RunEvidenceSession session(PassConfig(), empty_path);
        SX_REQUIRE(!session.observed());
    }
    SX_REQUIRE(!std::filesystem::exists(empty_path));
}

void TestSessionFirstFrameTimingUsesFirstSlot() {
    TempDirectory temp("bw-run-evidence-session-first-frame");
    const std::string out_path = (std::filesystem::path(temp.path()) / "record.json").string();
    RunEvidenceSession session(PassConfig(), out_path);
    session.MarkRunStart(1000000);
    session.MarkRunStart(5000000);  // a later slot does not move the run start
    session.OnPresent(1016500, true);
    session.OnPresent(1066500, false);
    SX_REQUIRE(session.observed());
    SX_REQUIRE(session.accumulator().first_frame_seen());
    SX_REQUIRE(session.accumulator().first_frame_ms() == 16.5);
    SX_REQUIRE(session.accumulator().frames_refused() == 1u);
    SX_REQUIRE(session.Finish(blackwall::kRunEvidenceExitClean));
}

// Issue #1015: the process-wide live session re-arms per boot. A second
// in-process boot with its own record path builds a new session instead of
// keeping the first boot's session, the explicit reset drops the session, and
// the output switch unset leaves no session at all.
void TestSessionReArmsPerEnvironment() {
    TempDirectory temp("bw-run-evidence-rearm");
    const std::string first_path = temp.file("first.json").string();
    const std::string second_path = temp.file("second.json").string();
    SetEnvText(blackwall::kRunEvidenceTitleIdSwitchName, "synthetic-playable-run");
    SetEnvText(blackwall::kRunEvidenceTierSwitchName, "60fps");
    SetEnvText(blackwall::kRunEvidenceOutSwitchName, first_path.c_str());
    blackwall::ResetRunEvidenceDeviceLost();
    blackwall::ResetRunEvidenceSession();

    RunEvidenceSession* first = RunEvidenceSession::FromEnvironment();
    SX_REQUIRE(first != nullptr);
    SX_REQUIRE(first->output_path() == first_path);
    first->MarkRunStart(0);
    for (int i = 0; i <= 30; ++i) {
        first->OnPresent(static_cast<int64_t>(i) * 1000000 / 60, true);
    }
    SX_REQUIRE(first->Finish(blackwall::kRunEvidenceExitClean));
    // The same switches answer the same session.
    SX_REQUIRE(RunEvidenceSession::FromEnvironment() == first);

    // A second boot with a new output path re-arms on its own.
    SetEnvText(blackwall::kRunEvidenceOutSwitchName, second_path.c_str());
    RunEvidenceSession* second = RunEvidenceSession::FromEnvironment();
    SX_REQUIRE(second != nullptr);
    SX_REQUIRE(second->output_path() == second_path);
    second->MarkRunStart(0);
    for (int i = 0; i <= 12; ++i) {
        second->OnPresent(static_cast<int64_t>(i) * 16667, true);
    }
    SX_REQUIRE(second->Finish(blackwall::kRunEvidenceExitGuestNonZero));
    SX_REQUIRE(RunEvidenceSession::FromEnvironment() == second);

    // Each record keeps its own exit class, frame count and output path.
    const std::string first_written = ReadFile(first_path);
    SX_REQUIRE(Contains(first_written, "\"exit_class\":\"clean\""));
    SX_REQUIRE(Contains(first_written, "\"frames_presented\":31"));
    const std::string second_written = ReadFile(second_path);
    SX_REQUIRE(Contains(second_written, "\"exit_class\":\"guest_exit_nonzero\""));
    SX_REQUIRE(Contains(second_written, "\"frames_presented\":13"));
    SX_REQUIRE(!Contains(first_written, second_path));

    // The explicit reset drops the cached session so a third boot arms its own.
    blackwall::ResetRunEvidenceSession();
    const std::string third_path = temp.file("third.json").string();
    SetEnvText(blackwall::kRunEvidenceOutSwitchName, third_path.c_str());
    RunEvidenceSession* third = RunEvidenceSession::FromEnvironment();
    SX_REQUIRE(third != nullptr);
    SX_REQUIRE(third->output_path() == third_path);
    third->MarkRunStart(0);
    third->OnPresent(16667, true);
    SX_REQUIRE(third->Finish(blackwall::kRunEvidenceExitClean));
    SX_REQUIRE(Contains(ReadFile(third_path), "\"exit_class\":\"clean\""));

    // With the output switch unset no session exists and the cached one is gone.
    SetEnvText(blackwall::kRunEvidenceOutSwitchName, "");
    SX_REQUIRE(RunEvidenceSession::FromEnvironment() == nullptr);
    SX_REQUIRE(RunEvidenceSession::FromEnvironment() == nullptr);
    SetEnvText(blackwall::kRunEvidenceTitleIdSwitchName, "");
    SetEnvText(blackwall::kRunEvidenceTierSwitchName, "");
    blackwall::ResetRunEvidenceSession();
}

// Issue #1015: the presenter feed and a terminating flush run on different
// threads and share the accumulator. The session mutex keeps the frame window,
// the bucket ring, the growth tracker and the record write consistent; the
// record states the terminating class and the supplied peak GPU reading.
void TestSessionConcurrentFeedAndFlush() {
    TempDirectory temp("bw-run-evidence-concurrent");
    const std::string out_path = temp.file("concurrent.json").string();
    SetEnvText(blackwall::kRunEvidenceTitleIdSwitchName, "synthetic-playable-run");
    SetEnvText(blackwall::kRunEvidenceTierSwitchName, "60fps");
    SetEnvText(blackwall::kRunEvidenceOutSwitchName, out_path.c_str());
    blackwall::ResetRunEvidenceDeviceLost();
    blackwall::ResetRunEvidenceSession();
    RunEvidenceSession* session = RunEvidenceSession::FromEnvironment();
    SX_REQUIRE(session != nullptr);
    session->MarkRunStart(0);

    std::atomic<bool> flush_ok{false};
    std::thread feeder([session]() {
        for (int i = 0; i < 5000; ++i) {
            session->OnPresent(static_cast<int64_t>(i + 1) * 16667, true);
        }
    });
    std::thread flusher([&flush_ok]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        RunEvidenceExitFlush observation;
        observation.exit_class = blackwall::kRunEvidenceExitStall;
        observation.observed_frames_presented = 4000;
        observation.has_memory_sample = true;
        observation.memory_sample.commit_bytes = 512ull * 1024ull * 1024ull;
        observation.memory_sample.peak_commit_bytes = 512ull * 1024ull * 1024ull;
        observation.memory_sample.tracked_gpu_bytes = 64ull * 1024ull * 1024ull;
        observation.memory_sample.peak_tracked_gpu_bytes = 128ull * 1024ull * 1024ull;
        flush_ok.store(FlushRunEvidenceOnExit(observation), std::memory_order_release);
    });
    feeder.join();
    flusher.join();
    SX_REQUIRE(flush_ok.load(std::memory_order_acquire));
    SX_REQUIRE(session->Finish(blackwall::kRunEvidenceExitClean));

    const std::string written = ReadFile(out_path);
    SX_REQUIRE(Contains(written, "\"exit_class\":\"stall\""));
    SX_REQUIRE(Contains(written, "\"tracked_gpu_bytes\":67108864"));
    SX_REQUIRE(Contains(written, "\"peak_tracked_gpu_bytes\":134217728"));
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::Boot));
    SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));

    SetEnvText(blackwall::kRunEvidenceOutSwitchName, "");
    SetEnvText(blackwall::kRunEvidenceTitleIdSwitchName, "");
    SetEnvText(blackwall::kRunEvidenceTierSwitchName, "");
    blackwall::ResetRunEvidenceSession();
}

// Issue #744: one short synthetic session finished cleanly, with optional
// device-lost and fault arguments. Each call writes `out_path`.
bool RunLiveSession(const std::string& out_path, bool device_lost = false,
                    const std::string& fault = {}) {
    RunEvidenceSession session(PassConfig(), out_path);
    session.MarkRunStart(0);
    for (int i = 0; i <= 30; ++i) {
        session.OnPresent(static_cast<int64_t>(i) * 1000000 / 60, true);
    }
    return session.Finish(blackwall::kRunEvidenceExitClean, device_lost, fault);
}

// Issue #744: at session finish the armed input evidence document is read and
// folded into `input.present` and the input object; an unset switch leaves the
// record as it was, and a missing or malformed document never breaks the
// record.
void TestSessionFoldsArmedInputEvidence() {
    TempDirectory temp("bw-run-evidence-live-input");
    const std::string input_path = temp.file("input-live.json").string();
    const std::string out_path = temp.file("record.json").string();
    WriteFile(input_path,
              std::string("{\"schema\":\"") + kRunEvidenceInputSchema +
                  "\",\"present\":true,\"counts\":{\"gamepad\":{\"polls\":24}},"
                  "\"latency_sample_count\":1}");
    SetEnvText("BLACKWALL_INPUT_EVIDENCE", input_path.c_str());
    SX_REQUIRE(RunLiveSession(out_path));
    SetEnvText("BLACKWALL_INPUT_EVIDENCE", "");
    const std::string written = ReadFile(out_path);
    SX_REQUIRE(Contains(written, "\"input\":{\"schema\":\"blackwall.input-evidence/1\""));
    SX_REQUIRE(Contains(written, "\"present\":true"));
    SX_REQUIRE(Contains(written, "\"polls\":24"));
    SX_REQUIRE(Contains(written, "\"latency_sample_count\":1"));
    SX_REQUIRE(!Contains(written, input_path));
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
    SX_REQUIRE(verdict.error.empty());
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::InputPresent));

    // The input switch unset writes today's minimal member.
    const std::string unset_path = temp.file("unset.json").string();
    SX_REQUIRE(RunLiveSession(unset_path));
    const std::string unset_written = ReadFile(unset_path);
    SX_REQUIRE(Contains(unset_written, "\"input\":{\"present\":false}"));
    SX_REQUIRE(!Contains(unset_written, "blackwall.input-evidence/1"));
    const PlayabilityVerdict unset_verdict = VerifyPlayabilityEvidence(unset_written);
    SX_REQUIRE(unset_verdict.error.empty());
    SX_REQUIRE(!CriterionPassed(unset_verdict, PlayabilityCriterion::InputPresent));

    // A valid document whose present is false is folded whole and still fails
    // input_present.
    const std::string false_path = temp.file("input-false.json").string();
    WriteFile(false_path, InputText(false));
    SetEnvText("BLACKWALL_INPUT_EVIDENCE", false_path.c_str());
    const std::string false_out = temp.file("false.json").string();
    SX_REQUIRE(RunLiveSession(false_out));
    SetEnvText("BLACKWALL_INPUT_EVIDENCE", "");
    const std::string false_written = ReadFile(false_out);
    SX_REQUIRE(Contains(false_written, "\"input\":{\"schema\":\"blackwall.input-evidence/1\""));
    const PlayabilityVerdict false_verdict = VerifyPlayabilityEvidence(false_written);
    SX_REQUIRE(false_verdict.error.empty());
    SX_REQUIRE(!CriterionPassed(false_verdict, PlayabilityCriterion::InputPresent));

    // A missing file and every malformed shape leave input.present false and a
    // record the verifier still parses.
    const std::string missing = (std::filesystem::path(temp.path()) / "no-such.json").string();
    SetEnvText("BLACKWALL_INPUT_EVIDENCE", missing.c_str());
    const std::string missing_out = temp.file("missing.json").string();
    SX_REQUIRE(RunLiveSession(missing_out));
    SetEnvText("BLACKWALL_INPUT_EVIDENCE", "");
    {
        const std::string missing_written = ReadFile(missing_out);
        SX_REQUIRE(Contains(missing_written, "\"input\":{\"present\":false}"));
        const PlayabilityVerdict missing_verdict = VerifyPlayabilityEvidence(missing_written);
        SX_REQUIRE(missing_verdict.error.empty());
        SX_REQUIRE(!CriterionPassed(missing_verdict, PlayabilityCriterion::InputPresent));
    }
    const char* const bad_documents[] = {
        "{\"schema\":\"blackwall.input-evidence/1\",\"present\":true",
        "not json",
        "[]",
        "{\"schema\":\"blackwall.input-evidence/9\",\"present\":true}",
        "{\"schema\":\"blackwall.input-evidence/1\",\"present\":\"yes\"}",
        "{\"schema\":\"blackwall.input-evidence/1\"}",
    };
    int bad_index = 0;
    for (const char* bad : bad_documents) {
        const std::string bad_path =
            temp.file(("input-bad-" + std::to_string(bad_index++) + ".json").c_str()).string();
        WriteFile(bad_path, bad);
        SetEnvText("BLACKWALL_INPUT_EVIDENCE", bad_path.c_str());
        const std::string bad_out =
            temp.file(("bad-" + std::to_string(bad_index) + ".json").c_str()).string();
        SX_REQUIRE(RunLiveSession(bad_out));
        SetEnvText("BLACKWALL_INPUT_EVIDENCE", "");
        const std::string bad_written = ReadFile(bad_out);
        SX_REQUIRE(Contains(bad_written, "\"input\":{\"present\":false}"));
        const PlayabilityVerdict bad_verdict = VerifyPlayabilityEvidence(bad_written);
        SX_REQUIRE(bad_verdict.error.empty());
        SX_REQUIRE(!CriterionPassed(bad_verdict, PlayabilityCriterion::InputPresent));
    }
}

// Issue #744: the audio evidence document named by BLACKWALL_AUDIO_EVIDENCE is
// folded the same way, and a bad document leaves audio.present false.
void TestSessionFoldsArmedAudioEvidence() {
    TempDirectory temp("bw-run-evidence-live-audio");
    const std::string audio_path = temp.file("audio-live.json").string();
    WriteFile(audio_path, AvSyncText(true));
    SetEnvText("BLACKWALL_AUDIO_EVIDENCE", audio_path.c_str());
    const std::string out_path = temp.file("record.json").string();
    SX_REQUIRE(RunLiveSession(out_path));
    SetEnvText("BLACKWALL_AUDIO_EVIDENCE", "");
    const std::string written = ReadFile(out_path);
    SX_REQUIRE(Contains(written, "\"audio\":{\"schema\":\"blackwall.av-sync.evidence/1\""));
    SX_REQUIRE(Contains(written, "\"within_budget\":true"));
    SX_REQUIRE(Contains(written, "\"worst_drift_samples\":1"));
    SX_REQUIRE(!Contains(written, audio_path));
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
    SX_REQUIRE(verdict.error.empty());
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::AudioPresent));

    // Unset: the minimal audio member of today.
    const std::string unset_path = temp.file("unset.json").string();
    SX_REQUIRE(RunLiveSession(unset_path));
    const std::string unset_written = ReadFile(unset_path);
    SX_REQUIRE(Contains(unset_written, "\"audio\":{\"present\":false}"));
    SX_REQUIRE(!Contains(unset_written, "blackwall.av-sync.evidence/1"));
    const PlayabilityVerdict unset_verdict = VerifyPlayabilityEvidence(unset_written);
    SX_REQUIRE(unset_verdict.error.empty());
    SX_REQUIRE(!CriterionPassed(unset_verdict, PlayabilityCriterion::AudioPresent));

    // A valid document whose present is false is folded whole and still fails.
    const std::string false_path = temp.file("audio-false.json").string();
    WriteFile(false_path, AvSyncText(false));
    SetEnvText("BLACKWALL_AUDIO_EVIDENCE", false_path.c_str());
    const std::string false_out = temp.file("false.json").string();
    SX_REQUIRE(RunLiveSession(false_out));
    SetEnvText("BLACKWALL_AUDIO_EVIDENCE", "");
    {
        const std::string false_written = ReadFile(false_out);
        SX_REQUIRE(Contains(false_written, "\"audio\":{\"schema\":\"blackwall.av-sync.evidence/1\""));
        const PlayabilityVerdict false_verdict = VerifyPlayabilityEvidence(false_written);
        SX_REQUIRE(false_verdict.error.empty());
        SX_REQUIRE(!CriterionPassed(false_verdict, PlayabilityCriterion::AudioPresent));
    }

    // Missing and malformed documents never crash and never write invalid JSON.
    const std::string missing = (std::filesystem::path(temp.path()) / "no-such.json").string();
    SetEnvText("BLACKWALL_AUDIO_EVIDENCE", missing.c_str());
    const std::string missing_out = temp.file("missing.json").string();
    SX_REQUIRE(RunLiveSession(missing_out));
    SetEnvText("BLACKWALL_AUDIO_EVIDENCE", "");
    {
        const std::string missing_written = ReadFile(missing_out);
        SX_REQUIRE(Contains(missing_written, "\"audio\":{\"present\":false}"));
        const PlayabilityVerdict missing_verdict = VerifyPlayabilityEvidence(missing_written);
        SX_REQUIRE(missing_verdict.error.empty());
        SX_REQUIRE(!CriterionPassed(missing_verdict, PlayabilityCriterion::AudioPresent));
    }
    const char* const bad_documents[] = {
        "{\"schema\":\"blackwall.av-sync.evidence/1\",\"present\":true",
        "{oops",
        "42",
        "{\"schema\":\"blackwall.input-evidence/1\",\"present\":true}",
        "{\"schema\":\"blackwall.av-sync.evidence/1\",\"present\":1}",
        "{\"schema\":\"blackwall.av-sync.evidence/1\"}",
    };
    int bad_index = 0;
    for (const char* bad : bad_documents) {
        const std::string bad_path =
            temp.file(("audio-bad-" + std::to_string(bad_index++) + ".json").c_str()).string();
        WriteFile(bad_path, bad);
        SetEnvText("BLACKWALL_AUDIO_EVIDENCE", bad_path.c_str());
        const std::string bad_out =
            temp.file(("bad-" + std::to_string(bad_index) + ".json").c_str()).string();
        SX_REQUIRE(RunLiveSession(bad_out));
        SetEnvText("BLACKWALL_AUDIO_EVIDENCE", "");
        const std::string bad_written = ReadFile(bad_out);
        SX_REQUIRE(Contains(bad_written, "\"audio\":{\"present\":false}"));
        const PlayabilityVerdict bad_verdict = VerifyPlayabilityEvidence(bad_written);
        SX_REQUIRE(bad_verdict.error.empty());
        SX_REQUIRE(!CriterionPassed(bad_verdict, PlayabilityCriterion::AudioPresent));
    }
}

// Issue #744: a session finished with a device-lost state writes
// device_lost true and fails no_fatal_fault, with the fault line carried in
// the record; the process-wide flag the trap and the present path set reaches
// Finish the same way, and a reset clears it.
void TestSessionDeviceLostFlagAndFault() {
    TempDirectory temp("bw-run-evidence-live-lost");

    // Device-lost state passed straight into Finish.
    const std::string explicit_path = temp.file("explicit.json").string();
    const std::string explicit_fault = "device lost: present returned 0x887A0005";
    SX_REQUIRE(RunLiveSession(explicit_path, true, explicit_fault));
    {
        const std::string written = ReadFile(explicit_path);
        SX_REQUIRE(Contains(written, "\"device_lost\":true"));
        SX_REQUIRE(Contains(written, "\"fault\":\"" + explicit_fault + "\""));
        const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
        SX_REQUIRE(verdict.error.empty());
        SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));
        const auto* row = verdict.Find(PlayabilityCriterion::NoFatalFault);
        SX_REQUIRE(row != nullptr);
        SX_REQUIRE(Contains(row->detail, "device was lost"));
    }

    // A fault line alone also fails no_fatal_fault.
    const std::string fault_path = temp.file("fault.json").string();
    SX_REQUIRE(RunLiveSession(fault_path, false, "host fault line"));
    {
        const std::string written = ReadFile(fault_path);
        SX_REQUIRE(Contains(written, "\"device_lost\":false"));
        SX_REQUIRE(Contains(written, "\"fault\":\"host fault line\""));
        const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
        SX_REQUIRE(verdict.error.empty());
        SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));
        const auto* row = verdict.Find(PlayabilityCriterion::NoFatalFault);
        SX_REQUIRE(row != nullptr);
        SX_REQUIRE(Contains(row->detail, "a fault was recorded"));
    }

    // The process-wide flag and fault line the device-lost trap and the present
    // path set reach a clean Finish in this process.
    SetEnvText("BLACKWALL_EVIDENCE_OUT", temp.file("armed.json").string().c_str());
    blackwall::ResetRunEvidenceDeviceLost();
    SX_REQUIRE(!blackwall::RunEvidenceDeviceLostObserved());
    SX_REQUIRE(blackwall::RunEvidenceDeviceLostFaultLine().empty());
    blackwall::NoteRunEvidenceDeviceLost("device lost trap: removing device");
    SX_REQUIRE(blackwall::RunEvidenceDeviceLostObserved());
    SX_REQUIRE(blackwall::RunEvidenceDeviceLostFaultLine() == "device lost trap: removing device");
    const std::string process_path = temp.file("process.json").string();
    SX_REQUIRE(RunLiveSession(process_path));
    {
        const std::string written = ReadFile(process_path);
        SX_REQUIRE(Contains(written, "\"device_lost\":true"));
        SX_REQUIRE(Contains(written, "\"fault\":\"device lost trap: removing device\""));
        const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
        SX_REQUIRE(verdict.error.empty());
        SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));
    }

    // The first recorded line is kept and a long line is bounded; the record it
    // reaches is still valid JSON.
    blackwall::ResetRunEvidenceDeviceLost();
    blackwall::NoteRunEvidenceDeviceLost("first line");
    blackwall::NoteRunEvidenceDeviceLost("second line");
    SX_REQUIRE(blackwall::RunEvidenceDeviceLostFaultLine() == "first line");
    blackwall::ResetRunEvidenceDeviceLost();
    const std::string long_line(400, 'x');
    blackwall::NoteRunEvidenceDeviceLost(long_line.c_str());
    const std::string bounded = blackwall::RunEvidenceDeviceLostFaultLine();
    SX_REQUIRE(bounded.size() == blackwall::kRunEvidenceFaultLineCapacity - 1);
    const std::string bounded_path = temp.file("bounded.json").string();
    SX_REQUIRE(RunLiveSession(bounded_path));
    {
        const std::string written = ReadFile(bounded_path);
        SX_REQUIRE(Contains(written, "\"fault\":\"" + bounded + "\""));
        const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
        SX_REQUIRE(verdict.error.empty());
        SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));
    }

    // Reset clears the flag: a fresh session is clean again.
    blackwall::ResetRunEvidenceDeviceLost();
    SX_REQUIRE(!blackwall::RunEvidenceDeviceLostObserved());
    SX_REQUIRE(blackwall::RunEvidenceDeviceLostFaultLine().empty());
    const std::string clean_path = temp.file("clean.json").string();
    SX_REQUIRE(RunLiveSession(clean_path));
    SetEnvText("BLACKWALL_EVIDENCE_OUT", "");
    {
        const std::string written = ReadFile(clean_path);
        SX_REQUIRE(Contains(written, "\"device_lost\":false"));
        SX_REQUIRE(Contains(written, "\"fault\":null"));
        const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
        SX_REQUIRE(verdict.error.empty());
        SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));
    }
}

void TestExitClassForBootStatus() {
    using blackwall::Status;
    using blackwall::StatusCode;
    SX_REQUIRE(std::string(blackwall::RunEvidenceExitClassForBootStatus(Status::Ok())) ==
               blackwall::kRunEvidenceExitClean);
    SX_REQUIRE(std::string(blackwall::RunEvidenceExitClassForBootStatus(Status::Error(
                   StatusCode::DeviceError,
                   "In-process guest exited with non-zero code: 3 (0x00000003)"))) ==
               blackwall::kRunEvidenceExitGuestNonZero);
    SX_REQUIRE(std::string(blackwall::RunEvidenceExitClassForBootStatus(Status::Error(
                   StatusCode::DeviceError,
                   "Guest process exited with non-zero code: 3 (0x00000003)"))) ==
               blackwall::kRunEvidenceExitGuestNonZero);
    SX_REQUIRE(std::string(blackwall::RunEvidenceExitClassForBootStatus(Status::Error(
                   StatusCode::DeviceError,
                   "Guest process did not exit within 60 seconds and was stopped"))) ==
               blackwall::kRunEvidenceExitGuestTimeout);
    SX_REQUIRE(std::string(blackwall::RunEvidenceExitClassForBootStatus(
                   Status::Error(StatusCode::NotFound, "Package executable missing"))) ==
               blackwall::kRunEvidenceExitBootError);
}

// ---------------------------------------------------------------------------
// The CLI and the built verifier
// ---------------------------------------------------------------------------

int RunCliProcess(const std::vector<std::string>& args, std::string* out, std::string* err) {
    std::vector<std::string> storage = args;
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>("run-evidence"));
    for (std::string& arg : storage) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    out->clear();
    err->clear();
    return RunRunEvidenceCli(static_cast<int>(argv.size() - 1), argv.data(), out, err);
}

std::string BuildPath(const char* name) {
    return (std::filesystem::path(BLACKWALL_BINARY_DIR) / name).string();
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

std::string VerifierToolPath() {
#if defined(_WIN32)
    return BuildPath("blackwall_playability_verify.exe");
#else
    return BuildPath("blackwall_playability_verify");
#endif
}

void TestCliExitCodes() {
    TempDirectory temp("bw-run-evidence-cli");
    WriteFixture(temp, RunFixture{});
    const std::string out_path = (std::filesystem::path(temp.path()) / "record.json").string();
    std::string out;
    std::string err;

    SX_REQUIRE(RunCliProcess({temp.path(), "--tier", "60fps", "--out", out_path}, &out, &err) == 0);
    SX_REQUIRE(err.empty());
    SX_REQUIRE(Contains(out, "[run-evidence] wrote "));
    SX_REQUIRE(Contains(out, "title_id=synthetic-playable-run"));
    SX_REQUIRE(Contains(out, "tier=60fps"));
    const std::string expected =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps).record_json + "\n";
    SX_REQUIRE(ReadFile(out_path) == expected);

    // Byte-identical output on a second CLI run into a second file.
    const std::string out_path2 = (std::filesystem::path(temp.path()) / "record2.json").string();
    SX_REQUIRE(RunCliProcess({temp.path(), "--tier", "60fps", "--out", out_path2, "--json"}, &out,
                             &err) == 0);
    SX_REQUIRE(ReadFile(out_path2) == expected);
    SX_REQUIRE(Contains(out, std::string("\"schema\":\"") + kPlayabilityEvidenceSchema + "\""));

    // Usage errors: exit 1.
    SX_REQUIRE(RunCliProcess({}, &out, &err) == 1);
    SX_REQUIRE(RunCliProcess({"--tier", "60fps", "--out", out_path}, &out, &err) == 1);
    SX_REQUIRE(RunCliProcess({temp.path(), "--tier", "60fps"}, &out, &err) == 1);
    SX_REQUIRE(RunCliProcess({temp.path(), "--out", out_path}, &out, &err) == 1);
    SX_REQUIRE(RunCliProcess({temp.path(), "--tier", "45fps", "--out", out_path}, &out, &err) == 1);
    SX_REQUIRE(RunCliProcess({temp.path(), "--tier", "60fps", "--out", out_path, "--bogus"},
                             &out, &err) == 1);
    SX_REQUIRE(RunCliProcess({temp.path(), "a-second-dir", "--tier", "60fps", "--out", out_path},
                             &out, &err) == 1);

    // Missing or invalid input: exit 2, naming the artifact and its criterion.
    {
        TempDirectory missing("bw-run-evidence-cli-missing");
        WriteFixture(missing, RunFixture{});
        std::error_code ec;
        std::filesystem::remove(missing.file(kRunEvidenceInputFile), ec);
        SX_REQUIRE(!ec);
        SX_REQUIRE(RunCliProcess({missing.path(), "--tier", "60fps", "--out", out_path}, &out,
                                 &err) == 2);
        SX_REQUIRE(Contains(err, "input.json"));
        SX_REQUIRE(Contains(err, "input_present"));
    }
    {
        // Issue #836: an absent av-sync.json is audio absence, not a refusal:
        // the verb accepts the directory and writes the record failing audio.
        TempDirectory absent_audio("bw-run-evidence-cli-audio-absent");
        RunFixture fixture;
        WriteFixture(absent_audio, fixture);
        std::error_code ec;
        std::filesystem::remove(absent_audio.file(kRunEvidenceAvSyncFile), ec);
        SX_REQUIRE(!ec);
        SX_REQUIRE(RunCliProcess({absent_audio.path(), "--tier", "60fps", "--out", out_path},
                                 &out, &err) == 0);
        SX_REQUIRE(Contains(ReadFile(out_path), "\"audio\":{\"present\":false}"));
    }
    {
        TempDirectory wrong_schema("bw-run-evidence-cli-schema");
        RunFixture fixture;
        fixture.av_sync = "{\"schema\":\"blackwall.av-sync.evidence/9\",\"present\":true}";
        WriteFixture(wrong_schema, fixture);
        SX_REQUIRE(RunCliProcess({wrong_schema.path(), "--tier", "60fps", "--out", out_path}, &out,
                                 &err) == 2);
        SX_REQUIRE(Contains(err, "av-sync.json"));
    }
    {
        TempDirectory absent("bw-run-evidence-cli-absent");
        const std::string nowhere = (std::filesystem::path(absent.path()) / "none").string();
        SX_REQUIRE(RunCliProcess({nowhere, "--tier", "60fps", "--out", out_path}, &out, &err) == 2);
    }

    // The output cannot be written: exit 3.
    const std::string bad_out =
        (std::filesystem::path(temp.path()) / "no-such-dir" / "record.json").string();
    SX_REQUIRE(RunCliProcess({temp.path(), "--tier", "60fps", "--out", bad_out}, &out, &err) == 3);
}

void TestBuiltVerifierAcceptsWriterOutput() {
    TempDirectory temp("bw-run-evidence-verify");
    WriteFixture(temp, RunFixture{});
    const std::string record = (std::filesystem::path(temp.path()) / "record.json").string();
    std::string out;
    std::string err;
    SX_REQUIRE(RunCliProcess({temp.path(), "--tier", "60fps", "--out", record}, &out, &err) == 0);
    SX_REQUIRE(RunTool(VerifierToolPath(), {record}) == 0);

    // A degraded sustained window fails the built verifier at exit 1.
    RunFixture degraded;
    degraded.frame_log = FrameLogText(300, 16500);
    degraded.boot_report = BootReportText("clean", 300, false, "");
    WriteFixture(temp, degraded);
    SX_REQUIRE(RunCliProcess({temp.path(), "--tier", "60fps", "--out", record}, &out, &err) == 0);
    SX_REQUIRE(RunTool(VerifierToolPath(), {record}) == 1);

    // A run evidence directory that cannot be built leaves the verifier nothing
    // to pass on; the CLI refused it at exit 2 before writing.
    std::error_code ec;
    std::filesystem::remove(temp.file(kRunEvidenceInputFile), ec);
    SX_REQUIRE(!ec);
    SX_REQUIRE(RunCliProcess({temp.path(), "--tier", "60fps", "--out", record}, &out, &err) == 2);
}

// Issue #941: the directory-built record carries the four optional matrix key
// members (`host_class`, `adapter`, `date`, `runner_version`) when the boot
// report states them, and each is emitted only when present. A record lacking
// one still parses but the matrix tool refuses it naming the missing field.
void TestDirectoryRecordMatrixFields() {
    TempDirectory temp("bw-run-evidence-matrix-fields");
    RunFixture fixture;
    fixture.boot_report = BootReportText("clean", 3700, false, "");
    fixture.boot_report = std::string("{\"schema\":\"") + kRunEvidenceBootReportSchema +
                          "\",\"runner_version\":\"0.1.0\",\"exit_class\":\"clean\","
                          "\"frames_presented\":3700,\"device_lost\":false,"
                          "\"host_class\":\"windows-warp\",\"adapter\":\"warp-basic-render-driver\","
                          "\"date\":\"2026-12-18\",\"fault\":null}";
    WriteFixture(temp, fixture);
    const RunEvidenceBuildResult result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(result.ok);
    SX_REQUIRE(Contains(result.record_json, "\"host_class\":\"windows-warp\""));
    SX_REQUIRE(Contains(result.record_json, "\"adapter\":\"warp-basic-render-driver\""));
    SX_REQUIRE(Contains(result.record_json, "\"date\":\"2026-12-18\""));
    SX_REQUIRE(Contains(result.record_json, "\"runner_version\":\"0.1.0\""));
    const PlayabilityVerdict verdict = VerifyBuilt(result);
    SX_REQUIRE(verdict.status == PlayabilityStatus::kPass);
    SX_REQUIRE(verdict.passed());
    SX_REQUIRE(verdict.ExitCode() == 0);

    // Each member stays absent when the boot report omits it.
    RunFixture bare;
    bare.boot_report = BootReportText("clean", 3700, false, "");
    WriteFixture(temp, bare);
    const RunEvidenceBuildResult bare_result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(bare_result.ok);
    SX_REQUIRE(!Contains(bare_result.record_json, "\"host_class\""));
    SX_REQUIRE(!Contains(bare_result.record_json, "\"adapter\""));
    SX_REQUIRE(!Contains(bare_result.record_json, "\"date\""));
    SX_REQUIRE(!Contains(bare_result.record_json, "\"runner_version\""));
    const PlayabilityVerdict bare_verdict = VerifyBuilt(bare_result);
    SX_REQUIRE(bare_verdict.status == PlayabilityStatus::kPass);
}

// Issue #1202: the boot report's bounded top-N unnamed probe slot list is read
// additively into the run evidence record, the descriptor strings keep their
// mechanical table-position form and a malformed list is refused.
void TestProbeSlotsBootReportMembers() {
    TempDirectory temp("bw-run-evidence-probe-slots");
    RunFixture fixture;
    fixture.boot_report =
        std::string("{\"schema\":\"") + kRunEvidenceBootReportSchema +
        "\",\"exit_class\":\"clean\",\"frames_presented\":3700,"
        "\"device_lost\":false,\"fault\":null,\"probe_slots\":["
        "{\"descriptor\":\"device.probe[46]\",\"calls\":2},"
        "{\"descriptor\":\"command_list.probe[88]\",\"calls\":1}]}";
    WriteFixture(temp, fixture);
    const RunEvidenceBuildResult result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(result.ok);
    SX_REQUIRE(Contains(result.record_json,
                        "\"probe_slots\":[{\"descriptor\":\"device.probe[46]\",\"calls\":2},"
                        "{\"descriptor\":\"command_list.probe[88]\",\"calls\":1}]"));
    const PlayabilityVerdict verdict = VerifyBuilt(result);
    SX_REQUIRE(verdict.status == PlayabilityStatus::kPass);

    // A boot report without the member keeps the record without the member.
    fixture.boot_report = BootReportText("clean", 3700, false, "");
    WriteFixture(temp, fixture);
    const RunEvidenceBuildResult bare_result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(bare_result.ok);
    SX_REQUIRE(!Contains(bare_result.record_json, "\"probe_slots\""));

    // A zero call count is refused as malformed.
    fixture.boot_report =
        std::string("{\"schema\":\"") + kRunEvidenceBootReportSchema +
        "\",\"exit_class\":\"clean\",\"frames_presented\":3700,"
        "\"device_lost\":false,\"fault\":null,\"probe_slots\":["
        "{\"descriptor\":\"device.probe[46]\",\"calls\":0}]}";
    WriteFixture(temp, fixture);
    const RunEvidenceBuildResult bad_result =
        BuildRunEvidenceRecordFromDirectory(temp.path(), PlayabilityTier::k60Fps);
    SX_REQUIRE(!bad_result.ok);
    SX_REQUIRE(Contains(bad_result.error, "boot_report.probe_slots"));

    // The live accumulator without a loaded d3d12_xs shim states no member.
    RunEvidenceConfig config = PassConfig();
    RunEvidenceAccumulator acc(config);
    acc.MarkRunStart(0);
    ArmPassingRun(&acc);
    SX_REQUIRE(!Contains(acc.RecordJson(), "\"probe_slots\""));
}

// Issue #941: the live accumulator states the four matrix key members when the
// config sets them and emits each only when set.
void TestAccumulatorMatrixFields() {
    RunEvidenceConfig config = PassConfig();
    config.host_class = "windows-warp";
    config.adapter = "warp-basic-render-driver";
    RunEvidenceAccumulator acc(config);
    acc.MarkRunStart(0);
    ArmPassingRun(&acc);
    acc.SetDate("2026-12-18");
    acc.SetRunnerVersion("0.1.0");
    for (int i = 0; i <= 3600; ++i) {
        acc.RecordPacerFrame(static_cast<int64_t>(i) * 1000000 / 60, true);
    }
    const std::string json = acc.RecordJson();
    SX_REQUIRE(Contains(json, "\"host_class\":\"windows-warp\""));
    SX_REQUIRE(Contains(json, "\"adapter\":\"warp-basic-render-driver\""));
    SX_REQUIRE(Contains(json, "\"date\":\"2026-12-18\""));
    SX_REQUIRE(Contains(json, "\"runner_version\":\"0.1.0\""));
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(json);
    SX_REQUIRE(verdict.status == PlayabilityStatus::kPass);
    SX_REQUIRE(verdict.passed());
    SX_REQUIRE(verdict.ExitCode() == 0);

    // An accumulator with no matrix members set emits none of them.
    RunEvidenceConfig bare;
    bare.title_id = "synthetic-playable-run";
    bare.tier = PlayabilityTier::k60Fps;
    RunEvidenceAccumulator empty(bare);
    empty.MarkRunStart(0);
    for (int i = 0; i <= 30; ++i) {
        empty.RecordPacerFrame(static_cast<int64_t>(i) * 1000000 / 60, true);
    }
    const std::string empty_json = empty.RecordJson();
    SX_REQUIRE(!Contains(empty_json, "\"host_class\""));
    SX_REQUIRE(!Contains(empty_json, "\"adapter\""));
    SX_REQUIRE(!Contains(empty_json, "\"date\""));
    SX_REQUIRE(!Contains(empty_json, "\"runner_version\""));
}

// Issue #926: the child-process exit class mapping. Zero is clean, a non-zero
// exit is guest_exit_nonzero, the frame-stall code 86 is stall only while the
// watchdog switch is armed, and the bounded wait timeout is guest_timeout.
void TestExitClassForChildExit() {
    SX_REQUIRE(std::string(RunEvidenceExitClassForChildExit(false, 0, false)) ==
               blackwall::kRunEvidenceExitClean);
    SX_REQUIRE(std::string(RunEvidenceExitClassForChildExit(false, 42, false)) ==
               blackwall::kRunEvidenceExitGuestNonZero);
    SX_REQUIRE(std::string(RunEvidenceExitClassForChildExit(false, 86, false)) ==
               blackwall::kRunEvidenceExitGuestNonZero);
    SX_REQUIRE(std::string(RunEvidenceExitClassForChildExit(false, 86, true)) ==
               blackwall::kRunEvidenceExitStall);
    SX_REQUIRE(std::string(RunEvidenceExitClassForChildExit(true, 0, false)) ==
               blackwall::kRunEvidenceExitGuestTimeout);
}

// A child record as the shim writes it when it unloads: the exit class is
// unknown (the runner's class was not available in the guest process).
std::string ChildRecordText(const std::string& exit_class, uint64_t frames = 3700) {
    RunEvidenceRecord record;
    record.title_id = "synthetic-playable-run";
    record.tier = PlayabilityTier::k60Fps;
    record.boot_has_exit_class = true;
    record.boot_exit_class = exit_class;
    record.boot_has_frames_presented = true;
    record.boot_frames_presented = frames;
    record.boot_has_device_lost = true;
    record.boot_device_lost = false;
    record.presented_fps = 60.0;
    record.sustained_seconds = 60.0;
    record.input_present = false;
    record.audio_present = false;
    record.memory_measured = false;
    return RunEvidenceRecordJson(record) + "\n";
}

blackwall::runtime::ChildRunStateSnapshot ChildWithInputAndSave() {
    blackwall::runtime::ChildRunStateSnapshot child;
    child.present = true;
    child.frames_presented = 120;
    child.input_presented_frames = 120;
    child.input_devices_connected[0] = 1;
    child.input_polls[0] = 40;
    child.input_readings[0] = 40;
    child.input_changes[0] = 2;
    child.input_changes_recorded = 2;
    child.save.key = "save-0123456789abcdef";
    child.save.present = true;
    child.save.write_count = 1;
    child.save.readback_count = 1;
    child.save.bytes_written = 64;
    child.save.sequence = 4;
    child.save.readback_ok = true;
    child.save.restart_ok = true;
    return child;
}

#if defined(_WIN32)
// Captures stderr so the one corruption log line can be checked as printed.
class ChildEvidenceStderrCapture {
public:
    explicit ChildEvidenceStderrCapture(const std::filesystem::path& path) : path_(path) {
        std::fflush(stderr);
        saved_ = _dup(_fileno(stderr));
        SX_REQUIRE(saved_ >= 0);
        SX_REQUIRE(fopen_s(&file_, path_.string().c_str(), "w+") == 0);
        SX_REQUIRE(file_ != nullptr);
        SX_REQUIRE(_dup2(_fileno(file_), _fileno(stderr)) == 0);
    }
    ~ChildEvidenceStderrCapture() {
        if (saved_ >= 0) {
            std::fflush(stderr);
            _dup2(saved_, _fileno(stderr));
            _close(saved_);
        }
        if (file_ != nullptr) std::fclose(file_);
    }
    std::string Stop() {
        if (saved_ >= 0) {
            std::fflush(stderr);
            _dup2(saved_, _fileno(stderr));
            _close(saved_);
            saved_ = -1;
        }
        if (file_ != nullptr) {
            std::fclose(file_);
            file_ = nullptr;
        }
        return ReadFile(path_);
    }

private:
    std::filesystem::path path_;
    std::FILE* file_ = nullptr;
    int saved_ = -1;
};
#endif

// Issue #926: the parent finalizes the child's evidence record. The exit class
// maps from the observed exit code, the guest input and save counters merge in,
// a record that already carries a class or wrote no counters stays untouched,
// and a corrupt record is left byte-identical with one log line.
void TestFinalizeChildRunEvidenceRecord() {
    TempDirectory temp("bw-run-evidence-child-finalize");
    const blackwall::runtime::ChildRunStateSnapshot counters = ChildWithInputAndSave();
    const blackwall::runtime::ChildRunStateSnapshot empty_child;

    // Clean exit with guest input and save counters: the record passes
    // no_fatal_fault, input_present and save_present.
    {
        const std::string path = temp.file("clean.json").string();
        WriteFile(path, ChildRecordText(blackwall::kRunEvidenceExitUnknown));
        SX_REQUIRE(FinalizeChildRunEvidenceRecord(path, blackwall::kRunEvidenceExitClean,
                                                  counters));
        const std::string written = ReadFile(path);
        SX_REQUIRE(Contains(written, "\"exit_class\":\"clean\""));
        SX_REQUIRE(Contains(written, "\"schema\":\"blackwall.input-evidence/1\""));
        SX_REQUIRE(Contains(written, "\"polls\":40"));
        SX_REQUIRE(Contains(written, "\"schema\":\"blackwall.save-evidence/1\""));
        SX_REQUIRE(Contains(written, "\"key\":\"save-0123456789abcdef\""));
        SX_REQUIRE(Contains(written, "\"write_count\":1"));
        SX_REQUIRE(Contains(written, "\"readback_ok\":true"));
        SX_REQUIRE(Contains(written, "\"restart_ok\":true"));
        SX_REQUIRE(!Contains(written, path));
        const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
        SX_REQUIRE(verdict.error.empty());
        SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));
        SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::InputPresent));
        SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::SavePresent));
    }

    // Non-zero and stall exits state their classes and fail no_fatal_fault.
    {
        const std::string path = temp.file("nonzero.json").string();
        WriteFile(path, ChildRecordText(blackwall::kRunEvidenceExitUnknown));
        SX_REQUIRE(FinalizeChildRunEvidenceRecord(
            path, RunEvidenceExitClassForChildExit(false, 42, false), empty_child));
        const std::string written = ReadFile(path);
        SX_REQUIRE(Contains(written, "\"exit_class\":\"guest_exit_nonzero\""));
        const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
        SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));
    }
    {
        const std::string path = temp.file("stall.json").string();
        WriteFile(path, ChildRecordText(blackwall::kRunEvidenceExitUnknown));
        SX_REQUIRE(FinalizeChildRunEvidenceRecord(
            path, RunEvidenceExitClassForChildExit(false, 86, true), empty_child));
        const std::string written = ReadFile(path);
        SX_REQUIRE(Contains(written, "\"exit_class\":\"stall\""));
        const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
        SX_REQUIRE(!CriterionPassed(verdict, PlayabilityCriterion::NoFatalFault));
    }

    // A record that already carries a determined exit class is untouched whole,
    // even when the child counters are present.
    {
        const std::string path = temp.file("already-set.json").string();
        const std::string original = ChildRecordText(blackwall::kRunEvidenceExitClean);
        WriteFile(path, original);
        SX_REQUIRE(!FinalizeChildRunEvidenceRecord(path, blackwall::kRunEvidenceExitGuestNonZero,
                                                   counters));
        SX_REQUIRE(ReadFile(path) == original);
    }

    // An in-process style record (clean, no child page) is left unchanged.
    {
        const std::string path = temp.file("in-process.json").string();
        const std::string original = ChildRecordText(blackwall::kRunEvidenceExitClean);
        WriteFile(path, original);
        SX_REQUIRE(!FinalizeChildRunEvidenceRecord(path, blackwall::kRunEvidenceExitClean,
                                                   empty_child));
        SX_REQUIRE(ReadFile(path) == original);
    }

    // A child that wrote no counters keeps the record's input and save members.
    {
        const std::string path = temp.file("no-counters.json").string();
        WriteFile(path, ChildRecordText(blackwall::kRunEvidenceExitUnknown));
        blackwall::runtime::ChildRunStateSnapshot quiet;
        quiet.present = true;
        SX_REQUIRE(FinalizeChildRunEvidenceRecord(path, blackwall::kRunEvidenceExitClean, quiet));
        const std::string written = ReadFile(path);
        SX_REQUIRE(Contains(written, "\"exit_class\":\"clean\""));
        SX_REQUIRE(Contains(written, "\"input\":{\"present\":false}"));
        SX_REQUIRE(!Contains(written, "\"save\""));
    }

    // A corrupt record is left byte-identical with one log line.
    {
        const std::string path = temp.file("corrupt.json").string();
        const std::string original = "{not json";
        WriteFile(path, original);
#if defined(_WIN32)
        ChildEvidenceStderrCapture capture(temp.file("corrupt.err"));
#endif
        SX_REQUIRE(!FinalizeChildRunEvidenceRecord(path, blackwall::kRunEvidenceExitClean,
                                                   counters));
#if defined(_WIN32)
        const std::string logged = capture.Stop();
        SX_REQUIRE(Contains(logged, "[Blackwall][run-evidence] child record not finalized:"));
        size_t lines = 0;
        for (char ch : logged) {
            if (ch == '\n') ++lines;
        }
        SX_REQUIRE(lines == 1);
#endif
        SX_REQUIRE(ReadFile(path) == original);
    }
}

// Issue #926: the page layout version 3 carries the guest input counters and
// the fixed save-counter block; a version mismatch reads as absent, and the
// guest input and save paths mirror their counters while the page is armed.
// Issue #1110: layout version 4 appends the device-removal stop counters after
// the seqlock, so version 3 now reads as absent and the stop note mirrors the
// first removal reason.
// Issue #924: the sibling artifact path beside a live evidence record is
// derived from the record's own name, and the sibling arming helper fills the
// AV-sync producer, audio fold, input and save switches only when the caller
// named none; an explicit caller value wins and leaves no derived sibling.
void TestRunEvidenceSiblingPathDerivation() {
    TempDirectory temp("bw-run-evidence-sibling-paths");
    const std::string record = temp.file("record.json").string();
    const std::filesystem::path record_path(record);
    const std::string av = RunEvidenceSiblingPath(record, kRunEvidenceAvSyncFile);
    const std::string input = RunEvidenceSiblingPath(record, kRunEvidenceInputFile);
    const std::string save = RunEvidenceSiblingPath(record, kRunEvidenceSaveFile);
    SX_REQUIRE(std::filesystem::path(av).parent_path() == record_path.parent_path());
    SX_REQUIRE(std::filesystem::path(av).filename().string() == "record.av-sync.json");
    SX_REQUIRE(std::filesystem::path(input).parent_path() == record_path.parent_path());
    SX_REQUIRE(std::filesystem::path(input).filename().string() == "record.input.json");
    SX_REQUIRE(std::filesystem::path(save).parent_path() == record_path.parent_path());
    SX_REQUIRE(std::filesystem::path(save).filename().string() == "record.save.json");
    const RunEvidenceSiblingPaths derived = DeriveRunEvidenceSiblingPaths(record);
    SX_REQUIRE(derived.av_sync_path == av);
    SX_REQUIRE(derived.audio_path == av);
    SX_REQUIRE(derived.input_path == input);
    SX_REQUIRE(derived.save_path == save);

    // A record with no extension derives from its file name, and an empty
    // record path or artifact answers empty.
    const std::string bare = temp.file("record").string();
    SX_REQUIRE(std::filesystem::path(RunEvidenceSiblingPath(bare, kRunEvidenceInputFile)).filename()
                   .string() == "record.input.json");
    SX_REQUIRE(RunEvidenceSiblingPath("", kRunEvidenceInputFile).empty());
    SX_REQUIRE(RunEvidenceSiblingPath(record, "").empty());
    const RunEvidenceSiblingPaths none = DeriveRunEvidenceSiblingPaths("");
    SX_REQUIRE(none.av_sync_path.empty() && none.audio_path.empty());
    SX_REQUIRE(none.input_path.empty() && none.save_path.empty());
}

void TestPublishRunEvidenceSiblingPaths() {
    TempDirectory temp("bw-run-evidence-sibling-arm");
    const std::string record = temp.file("record.json").string();
    const std::string caller_audio = temp.file("caller-audio.json").string();
    const std::string caller_av = temp.file("caller-av-sync.json").string();
    const std::string caller_input = temp.file("caller-input.json").string();
    const std::string caller_save = temp.file("caller-save.json").string();
    const auto clear_all = [&]() {
        SetEnvText("BLACKWALL_AV_SYNC_EVIDENCE", "");
        SetEnvText("BLACKWALL_AUDIO_EVIDENCE", "");
        SetEnvText("BLACKWALL_INPUT_EVIDENCE", "");
        SetEnvText("BLACKWALL_SAVE_EVIDENCE_OUT", "");
    };
    const auto env_text = [](const char* name) { return GetEnvText(name); };
    clear_all();

    // Unset caller switches: every derived sibling is armed.
    RunEvidenceSiblingPaths paths = PublishRunEvidenceSiblingPaths(record);
    SX_REQUIRE(paths.av_sync_path == RunEvidenceSiblingPath(record, kRunEvidenceAvSyncFile));
    SX_REQUIRE(paths.audio_path == paths.av_sync_path);
    SX_REQUIRE(paths.input_path == RunEvidenceSiblingPath(record, kRunEvidenceInputFile));
    SX_REQUIRE(paths.save_path == RunEvidenceSiblingPath(record, kRunEvidenceSaveFile));
    SX_REQUIRE(env_text("BLACKWALL_AV_SYNC_EVIDENCE") == paths.av_sync_path);
    SX_REQUIRE(env_text("BLACKWALL_AUDIO_EVIDENCE") == paths.audio_path);
    SX_REQUIRE(env_text("BLACKWALL_INPUT_EVIDENCE") == paths.input_path);
    SX_REQUIRE(env_text("BLACKWALL_SAVE_EVIDENCE_OUT") == paths.save_path);

    // An explicit audio fold path wins and the producer follows it rather than
    // deriving a sibling; an explicit AV-sync path does the same the other way.
    clear_all();
    SetEnvText("BLACKWALL_AUDIO_EVIDENCE", caller_audio.c_str());
    paths = PublishRunEvidenceSiblingPaths(record);
    SX_REQUIRE(paths.audio_path == caller_audio);
    SX_REQUIRE(paths.av_sync_path == caller_audio);
    SX_REQUIRE(env_text("BLACKWALL_AV_SYNC_EVIDENCE") == caller_audio);
    SX_REQUIRE(env_text("BLACKWALL_AUDIO_EVIDENCE") == caller_audio);

    clear_all();
    SetEnvText("BLACKWALL_AV_SYNC_EVIDENCE", caller_av.c_str());
    paths = PublishRunEvidenceSiblingPaths(record);
    SX_REQUIRE(paths.av_sync_path == caller_av);
    SX_REQUIRE(paths.audio_path == caller_av);
    SX_REQUIRE(env_text("BLACKWALL_AUDIO_EVIDENCE") == caller_av);

    // Explicit input and save paths are kept and no derived sibling is armed.
    clear_all();
    SetEnvText("BLACKWALL_INPUT_EVIDENCE", caller_input.c_str());
    SetEnvText("BLACKWALL_SAVE_EVIDENCE_OUT", caller_save.c_str());
    paths = PublishRunEvidenceSiblingPaths(record);
    SX_REQUIRE(paths.input_path == caller_input);
    SX_REQUIRE(paths.save_path == caller_save);
    SX_REQUIRE(env_text("BLACKWALL_INPUT_EVIDENCE") == caller_input);
    SX_REQUIRE(env_text("BLACKWALL_SAVE_EVIDENCE_OUT") == caller_save);

    // An empty record path leaves every switch untouched and answers empty.
    clear_all();
    paths = PublishRunEvidenceSiblingPaths("");
    SX_REQUIRE(paths.av_sync_path.empty() && paths.audio_path.empty());
    SX_REQUIRE(paths.input_path.empty() && paths.save_path.empty());
    SX_REQUIRE(env_text("BLACKWALL_AV_SYNC_EVIDENCE").empty());
    SX_REQUIRE(env_text("BLACKWALL_AUDIO_EVIDENCE").empty());
    SX_REQUIRE(env_text("BLACKWALL_INPUT_EVIDENCE").empty());
    SX_REQUIRE(env_text("BLACKWALL_SAVE_EVIDENCE_OUT").empty());
    clear_all();
}

// Issue #924: the live session folds the sibling documents beside its record
// when the switches are unset, an explicit caller path still wins, and an
// absent document leaves the record written with the criteria failing.
void TestSessionFoldsDerivedSiblingDocuments() {
    TempDirectory temp("bw-run-evidence-derived-fold");
    SetEnvText("BLACKWALL_AUDIO_EVIDENCE", "");
    SetEnvText("BLACKWALL_INPUT_EVIDENCE", "");

    const std::string out_path = temp.file("record.json").string();
    WriteFile(RunEvidenceSiblingPath(out_path, kRunEvidenceAvSyncFile), AvSyncText(true));
    WriteFile(RunEvidenceSiblingPath(out_path, kRunEvidenceInputFile), InputText(true));
    SX_REQUIRE(RunLiveSession(out_path));
    const std::string written = ReadFile(out_path);
    SX_REQUIRE(Contains(written, "\"audio\":{\"schema\":\"blackwall.av-sync.evidence/1\""));
    SX_REQUIRE(Contains(written, "\"input\":{\"schema\":\"blackwall.input-evidence/1\""));
    const PlayabilityVerdict verdict = VerifyPlayabilityEvidence(written);
    SX_REQUIRE(verdict.error.empty());
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(CriterionPassed(verdict, PlayabilityCriterion::AudioPresent));

    // Explicit caller paths win over sibling documents of the same record.
    const std::string explicit_out = temp.file("explicit.json").string();
    WriteFile(RunEvidenceSiblingPath(explicit_out, kRunEvidenceAvSyncFile), AvSyncText(false));
    WriteFile(RunEvidenceSiblingPath(explicit_out, kRunEvidenceInputFile), InputText(false));
    const std::string caller_audio = temp.file("caller-audio.json").string();
    const std::string caller_input = temp.file("caller-input.json").string();
    WriteFile(caller_audio, AvSyncText(true));
    WriteFile(caller_input, InputText(true));
    SetEnvText("BLACKWALL_AUDIO_EVIDENCE", caller_audio.c_str());
    SetEnvText("BLACKWALL_INPUT_EVIDENCE", caller_input.c_str());
    SX_REQUIRE(RunLiveSession(explicit_out));
    SetEnvText("BLACKWALL_AUDIO_EVIDENCE", "");
    SetEnvText("BLACKWALL_INPUT_EVIDENCE", "");
    const std::string explicit_written = ReadFile(explicit_out);
    const PlayabilityVerdict explicit_verdict = VerifyPlayabilityEvidence(explicit_written);
    SX_REQUIRE(explicit_verdict.error.empty());
    SX_REQUIRE(CriterionPassed(explicit_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(CriterionPassed(explicit_verdict, PlayabilityCriterion::AudioPresent));

    // No sibling document at all: the record is still written and both
    // criteria fail naming the absent evidence.
    const std::string absent_out = temp.file("absent.json").string();
    SX_REQUIRE(RunLiveSession(absent_out));
    const std::string absent_written = ReadFile(absent_out);
    SX_REQUIRE(Contains(absent_written, "\"audio\":{\"present\":false}"));
    SX_REQUIRE(Contains(absent_written, "\"input\":{\"present\":false}"));
    const PlayabilityVerdict absent_verdict = VerifyPlayabilityEvidence(absent_written);
    SX_REQUIRE(absent_verdict.error.empty());
    SX_REQUIRE(!CriterionPassed(absent_verdict, PlayabilityCriterion::InputPresent));
    SX_REQUIRE(!CriterionPassed(absent_verdict, PlayabilityCriterion::AudioPresent));
    const auto* input_row = absent_verdict.Find(PlayabilityCriterion::InputPresent);
    const auto* audio_row = absent_verdict.Find(PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(input_row != nullptr && Contains(input_row->detail, "no input"));
    SX_REQUIRE(audio_row != nullptr && Contains(audio_row->detail, "no audio"));
}

void TestChildRunStateGuestCounters() {
#if defined(_WIN32)
    using blackwall::runtime::ChildRunStatePage;
    using blackwall::runtime::ChildRunStateSnapshot;
    ChildRunStatePage page;
    SX_REQUIRE(page.Create());
    page.SetVersionForTest(2);
    SX_REQUIRE(!page.Read().present);
    SetEnvText(blackwall::runtime::kChildRunStateSwitchName, page.name().c_str());
    blackwall::runtime::ChildRunStateResetForTest();
    blackwall::runtime::ChildRunStateMarkReady();
    SX_REQUIRE(!page.Read().present);
    page.SetVersionForTest(3);
    blackwall::runtime::ChildRunStateResetForTest();
    blackwall::runtime::ChildRunStateMarkReady();
    SX_REQUIRE(!page.Read().present);
    page.SetVersionForTest(4);
    blackwall::runtime::ChildRunStateResetForTest();
    blackwall::runtime::ChildRunStateMarkReady();
    SX_REQUIRE(page.Read().present);

    blackwall::input::InputEvidenceNoteDeviceConnected(blackwall::input::InputKind::Gamepad);
    blackwall::input::InputEvidenceNoteReading(blackwall::input::InputKind::Gamepad, true, 1, 1);
    blackwall::input::InputEvidenceNoteReading(blackwall::input::InputKind::Gamepad, false, 1, 1);
    blackwall::input::InputEvidenceNotePresentedFrame();
    const std::string save_root = "bw-child-save-root";
    const blackwall::save_evidence::SaveEvidenceProviderToken first =
        blackwall::save_evidence::SaveEvidenceNoteProviderOpened("bw-child-save", save_root);
    const uint8_t bytes[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    blackwall::save_evidence::SaveEvidenceNoteBlobWritten(first, "container", "blob", bytes,
                                                          sizeof(bytes));
    const blackwall::save_evidence::SaveEvidenceProviderToken second =
        blackwall::save_evidence::SaveEvidenceNoteProviderOpened("bw-child-save", save_root);
    blackwall::save_evidence::SaveEvidenceNoteBlobRead(second, "container", "blob", bytes,
                                                       sizeof(bytes));

    const ChildRunStateSnapshot snapshot = page.Read();
    SX_REQUIRE(snapshot.present);
    SX_REQUIRE(snapshot.input_devices_connected[0] == 1);
    SX_REQUIRE(snapshot.input_polls[0] == 2);
    SX_REQUIRE(snapshot.input_readings[0] == 2);
    SX_REQUIRE(snapshot.input_changes[0] == 1);
    SX_REQUIRE(snapshot.input_presented_frames == 1);
    SX_REQUIRE(snapshot.input_changes_recorded == 1);
    SX_REQUIRE(snapshot.save.present);
    SX_REQUIRE(snapshot.save.key.rfind("save-", 0) == 0);
    SX_REQUIRE(snapshot.save.key.size() == 21);
    SX_REQUIRE(snapshot.save.write_count == 1);
    SX_REQUIRE(snapshot.save.readback_count == 1);
    SX_REQUIRE(snapshot.save.bytes_written == sizeof(bytes));
    SX_REQUIRE(snapshot.save.sequence == 4);
    SX_REQUIRE(snapshot.save.readback_ok);
    SX_REQUIRE(snapshot.save.restart_ok);
    SX_REQUIRE(!snapshot.save.restart_cross_process);
    SX_REQUIRE(snapshot.device_lost_stops == 0);
    SX_REQUIRE(snapshot.device_lost_hresult == 0);

    // Issue #1110: the first device-removal stop notes its reason, a later
    // stop counts but keeps the first reason.
    blackwall::runtime::ChildRunStateNoteDeviceLostStop(static_cast<int32_t>(0x887A0005u));
    blackwall::runtime::ChildRunStateNoteDeviceLostStop(static_cast<int32_t>(0x887A0006u));
    const ChildRunStateSnapshot stop_snapshot = page.Read();
    SX_REQUIRE(stop_snapshot.device_lost_stops == 2);
    SX_REQUIRE(stop_snapshot.device_lost_hresult == static_cast<int32_t>(0x887A0005u));

    const blackwall::input::InputEvidenceSnapshot input_snapshot =
        blackwall::input::SnapshotInputEvidenceForChild(snapshot);
    SX_REQUIRE(input_snapshot.present);
    SX_REQUIRE(input_snapshot.counts[0].devices_connected == 1);
    SX_REQUIRE(input_snapshot.counts[0].polls == 2);
    SX_REQUIRE(input_snapshot.counts[0].readings == 2);
    SX_REQUIRE(input_snapshot.counts[0].changes == 1);
    SX_REQUIRE(input_snapshot.presented_frames == 1);
    SX_REQUIRE(input_snapshot.changes_recorded == 1);
    const blackwall::save_evidence::SaveEvidenceSnapshot save_snapshot =
        blackwall::save_evidence::SnapshotSaveEvidenceForChild(snapshot);
    SX_REQUIRE(save_snapshot.present);
    SX_REQUIRE(save_snapshot.key == snapshot.save.key);
    SX_REQUIRE(save_snapshot.readback_ok);
    SX_REQUIRE(save_snapshot.restart_ok);
    SX_REQUIRE(save_snapshot.restart_scope ==
               blackwall::save_evidence::kSaveRestartScopeProcess);

    SetEnvText(blackwall::runtime::kChildRunStateSwitchName, "");
    blackwall::runtime::ChildRunStateResetForTest();
#else
    blackwall::runtime::ChildRunStatePage page;
    SX_REQUIRE(!page.Create());
    SX_REQUIRE(!page.Read().present);
#endif
}

#if defined(_WIN32)
// Issue #925: the flush entry point child. It arms the process-wide evidence
// session through the environment, feeds three pacer frames, then calls the
// exported flush twice and the normal Finish once, proving the flush states the
// supplied class, raises the frame count to the observed one without lowering
// it, records the supplied memory sample, and writes one record and one
// summary line across the repeated calls and the normal Finish.
int RunFlushChildProcess(int argc, char** argv) {
    if (argc < 7) return 2;
    const std::string out_path = argv[2];
    SetEnvText("BLACKWALL_EVIDENCE_OUT", out_path.c_str());
    SetEnvText("BLACKWALL_TITLE_ID", "synthetic-playable-run");
    SetEnvText("BLACKWALL_EVIDENCE_TIER", "60fps");
    blackwall::ResetRunEvidenceDeviceLost();
    const std::string capture_path = argv[6];
    ChildEvidenceStderrCapture capture(capture_path);
    bool verdict = false;
    bool finish_verdict = false;
    {
        RunEvidenceSession* session = RunEvidenceSession::FromEnvironment();
        if (session == nullptr) return 5;
        session->MarkRunStart(0);
        for (int i = 0; i < 3; ++i) {
            session->OnPresent(static_cast<int64_t>(i + 1) * 16667, true);
        }
        RunEvidenceExitFlush observation;
        observation.exit_class = argv[3];
        observation.observed_frames_presented = std::strtoull(argv[4], nullptr, 10);
        observation.has_memory_sample = true;
        observation.memory_sample.rss_bytes = 128ull * 1024ull * 1024ull;
        observation.memory_sample.peak_rss_bytes = 128ull * 1024ull * 1024ull;
        observation.memory_sample.commit_bytes = 1024ull * 1024ull * 1024ull;
        observation.memory_sample.peak_commit_bytes = 1024ull * 1024ull * 1024ull;
        if (std::string(argv[5]) == "crash-fault") {
            observation.fault =
                "crash ACCESS_VIOLATION (0xC0000005) phase=unhandled";
        } else if (std::string(argv[5]) != "-") {
            observation.fault = argv[5];
        }
        const bool first = FlushRunEvidenceOnExit(observation);
        const bool repeated = FlushRunEvidenceOnExit(observation);
        finish_verdict = session->Finish(blackwall::kRunEvidenceExitClean);
        verdict = first && repeated;
    }
    const std::string logged = capture.Stop();
    size_t summary_lines = 0;
    for (size_t pos = logged.find("[Blackwall][run-evidence] wrote record");
         pos != std::string::npos;
         pos = logged.find("[Blackwall][run-evidence] wrote record", pos + 1)) {
        ++summary_lines;
    }
    if (!verdict) return 3;
    if (!finish_verdict) return 4;
    if (summary_lines != 1) return 6;
    SetEnvText("BLACKWALL_EVIDENCE_OUT", "");
    return 0;
}

int RunSelfFlushChild(const std::vector<std::string>& args) {
    std::vector<std::string> storage = args;
    std::vector<const char*> argv;
    argv.push_back("test_run_evidence");
    for (std::string& arg : storage) {
        argv.push_back(arg.c_str());
    }
    argv.push_back(nullptr);
    char* executable = nullptr;
    if (_get_pgmptr(&executable) != 0 || executable == nullptr) {
        return -1;
    }
    return static_cast<int>(_spawnv(_P_WAIT, executable, argv.data()));
}
#endif

// Issue #925: the exported flush entry point finalizes the live session from
// the termination paths. Need the stall class with the observed shared page
// frame count and supplied memory sample, the clean frame-cap class, and the
// crash class naming the fault that fails no_fatal_fault; repeated flush and
// the normal Finish after it write one record and one summary line.
void TestFlushOnTerminatedExit() {
#if defined(_WIN32)
    TempDirectory temp("bw-run-evidence-flush");
    const auto run_case = [&](const char* name, const char* exit_class, const char* frames,
                              const char* fault) {
        const std::string out_path =
            temp.file((std::string(name) + ".json").c_str()).string();
        const std::string capture_path =
            temp.file((std::string(name) + ".err").c_str()).string();
        const int code = RunSelfFlushChild({"--evidence-flush-child", out_path, exit_class,
                                            frames, fault, capture_path});
        SX_REQUIRE(code == 0);
        return ReadFile(out_path);
    };

    // Stall watchdog exit: stall class, the observed frame count (7) replaces
    // the pacer count (3), the fault stays absent and no_fatal_fault fails.
    const std::string stall =
        run_case("stall", blackwall::kRunEvidenceExitStall, "7", "-");
    SX_REQUIRE(Contains(stall, "\"exit_class\":\"stall\""));
    SX_REQUIRE(Contains(stall, "\"frames_presented\":7"));
    SX_REQUIRE(Contains(stall, "\"peak_commit_bytes\":1073741824"));
    SX_REQUIRE(Contains(stall, "\"fault\":null"));
    const PlayabilityVerdict stall_verdict = VerifyPlayabilityEvidence(stall);
    SX_REQUIRE(stall_verdict.error.empty());
    SX_REQUIRE(CriterionPassed(stall_verdict, PlayabilityCriterion::Boot));
    SX_REQUIRE(!CriterionPassed(stall_verdict, PlayabilityCriterion::NoFatalFault));
    const auto* stall_row = stall_verdict.Find(PlayabilityCriterion::NoFatalFault);
    SX_REQUIRE(stall_row != nullptr);
    SX_REQUIRE(Contains(stall_row->detail, "stall"));

    // Frame-cap exit: clean class, observed capped frame count, passes
    // no_fatal_fault and keeps the supplied memory sample.
    const std::string cap =
        run_case("cap", blackwall::kRunEvidenceExitClean, "3", "-");
    SX_REQUIRE(Contains(cap, "\"exit_class\":\"clean\""));
    SX_REQUIRE(Contains(cap, "\"frames_presented\":3"));
    SX_REQUIRE(Contains(cap, "\"peak_commit_bytes\":1073741824"));
    const PlayabilityVerdict cap_verdict = VerifyPlayabilityEvidence(cap);
    SX_REQUIRE(cap_verdict.error.empty());
    SX_REQUIRE(CriterionPassed(cap_verdict, PlayabilityCriterion::NoFatalFault));

    // Crash exit: crash class names the fault line, fails no_fatal_fault, and
    // a lower supplied frame count (2) never lowers the pacer count (3).
    const std::string crash =
        run_case("crash", blackwall::kRunEvidenceExitCrash, "2", "crash-fault");
    SX_REQUIRE(Contains(crash, "\"exit_class\":\"crash\""));
    SX_REQUIRE(Contains(crash,
                        "\"fault\":\"crash ACCESS_VIOLATION (0xC0000005) phase=unhandled\""));
    SX_REQUIRE(Contains(crash, "\"frames_presented\":3"));
    const PlayabilityVerdict crash_verdict = VerifyPlayabilityEvidence(crash);
    SX_REQUIRE(crash_verdict.error.empty());
    SX_REQUIRE(CriterionPassed(crash_verdict, PlayabilityCriterion::Boot));
    SX_REQUIRE(!CriterionPassed(crash_verdict, PlayabilityCriterion::NoFatalFault));
    const auto* crash_row = crash_verdict.Find(PlayabilityCriterion::NoFatalFault);
    SX_REQUIRE(crash_row != nullptr);
    SX_REQUIRE(Contains(crash_row->detail, "crash"));
#endif
}

}  // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    if (argc > 1 && std::string(argv[1]) == "--evidence-flush-child") {
        return RunFlushChildProcess(argc, argv);
    }
#else
    (void)argc;
    (void)argv;
#endif
    TestPassFixtureAcceptedAt60Fps();
    TestPacingDerivedFromFrameLog();
    TestSlowFixturePassesAt30FpsOnly();
    TestDegradedBootFailsBoot();
    TestDegradedFirstFrameFailsFirstFrame();
    TestDegradedShortWindowFailsSustainedByName();
    TestDegradedFaultFailsNoFatalFault();
    TestDegradedInputAndAudio();
    TestDegradedSaveEvidence();
    TestSaveEvidenceAdditiveMembers();
    TestDegradedMemoryOverBudgetAndUnmeasured();
    TestMissingArtifactNamesFileAndCriterion();
    TestAbsentAudioEvidenceIsAudioAbsentNotRefused();
    TestRunEvidenceDirectoryEmitterDocuments();
    TestMemoryDocumentGrowthObject();
    TestWrongSchemaTagsAndFieldsRefused();
    TestAccumulatorSynthetic60sPassesAt60Fps();
    TestAccumulatorShortRunFailsSustained();
    TestAccumulatorPeakCommitMonotone();
    TestAccumulatorPeakTrackedGpuBytes();
    TestAccumulatorWindowSlidesOverLastMinute();
    TestAccumulatorMemoryIsBounded();
    TestAccumulatorFirstFrameTimingAndRefusals();
    TestAccumulatorInventsNoZeroFilledFields();
    TestSessionWritesRecordOnFinish();
    TestSessionNonZeroExitDoesNotClaimClean();
    TestSessionDestructorFallbackNeverClaimsClean();
    TestSessionFirstFrameTimingUsesFirstSlot();
    TestSessionReArmsPerEnvironment();
    TestSessionConcurrentFeedAndFlush();
    TestSessionFoldsArmedInputEvidence();
    TestSessionFoldsArmedAudioEvidence();
    TestSessionDeviceLostFlagAndFault();
    TestExitClassForBootStatus();
    TestCliExitCodes();
    TestBuiltVerifierAcceptsWriterOutput();
    TestDirectoryRecordMatrixFields();
    TestProbeSlotsBootReportMembers();
    TestAccumulatorMatrixFields();
    TestExitClassForChildExit();
    TestFinalizeChildRunEvidenceRecord();
    TestRunEvidenceSiblingPathDerivation();
    TestPublishRunEvidenceSiblingPaths();
    TestSessionFoldsDerivedSiblingDocuments();
    TestChildRunStateGuestCounters();
    TestFlushOnTerminatedExit();
    std::printf("test_run_evidence: all checks passed\n");
    return 0;
}
