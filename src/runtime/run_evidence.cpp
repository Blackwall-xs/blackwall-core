// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #618 - the playability run evidence writer: the live accumulator the
// present pacer and the memory telemetry feed, and the offline directory
// builder behind `blackwall run-evidence`. The record format is stated once, in
// RunEvidenceRecordJson, and is the `blackwall.playability.evidence/1` document
// of docs/TITLE_BRINGUP.md section 10.1 that `VerifyPlayabilityEvidence` reads.

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/run_evidence.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/frame_log.h"

namespace blackwall {

namespace {

using diag::Json;

// The largest whole number a JSON reader holds exactly in a double (2^53), and
// the ceiling every count and byte figure is checked against.
constexpr double kMaxExactInteger = 9007199254740992.0;
constexpr uint64_t kBytesPerMiB = 1024ull * 1024ull;

std::string Quote(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
    for (const unsigned char ch : text) {
        switch (ch) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(ch));
                    out += buffer;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::string Fixed3(double value) {
    char buffer[48];
    std::snprintf(buffer, sizeof(buffer), "%.3f", value);
    return buffer;
}

const Json* Member(const Json* object, const char* key) noexcept {
    if (object == nullptr || object->type != Json::Type::kObject) {
        return nullptr;
    }
    return object->Find(key);
}

bool StringMember(const Json* object, const char* key, std::string* out) {
    const Json* value = Member(object, key);
    if (value == nullptr || value->type != Json::Type::kString) {
        return false;
    }
    *out = value->text;
    return true;
}

bool BoolMember(const Json* object, const char* key, bool* out) {
    const Json* value = Member(object, key);
    if (value == nullptr || value->type != Json::Type::kBool) {
        return false;
    }
    *out = value->boolean;
    return true;
}

// A whole, non-negative, finite number inside the exact-integer range.
bool CountMember(const Json* object, const char* key, uint64_t* out) {
    const Json* value = Member(object, key);
    if (value == nullptr || value->type != Json::Type::kNumber || !std::isfinite(value->number) ||
        value->number < 0.0 || value->number > kMaxExactInteger ||
        std::floor(value->number) != value->number) {
        return false;
    }
    *out = static_cast<uint64_t>(value->number);
    return true;
}

bool ReadTextFile(const std::filesystem::path& path, std::string* out) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return false;
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    if (file.bad() || buffer.bad()) {
        return false;
    }
    *out = buffer.str();
    return true;
}

RunEvidenceBuildResult Refuse(std::string error) {
    RunEvidenceBuildResult result;
    result.ok = false;
    result.error = std::move(error);
    return result;
}

// One artifact of the run evidence directory: its name, the criteria it feeds
// and the text it read. A missing or unreadable file is refused here, naming
// the artifact and the criteria.
bool LoadArtifact(const std::filesystem::path& directory, const char* file, const char* criteria,
                  std::string* text, RunEvidenceBuildResult* refused) {
    const std::filesystem::path path = directory / file;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        *refused = Refuse(std::string("missing artifact ") + file + " (criterion: " + criteria + ")");
        return false;
    }
    if (!ReadTextFile(path, text)) {
        *refused = Refuse(std::string("unreadable artifact ") + file + " (criterion: " + criteria + ")");
        return false;
    }
    return true;
}

// Parses one artifact as a JSON object and checks its schema tag.
bool ParseTaggedObject(const char* file, const std::string& text, const char* expected_tag,
                       Json* out, RunEvidenceBuildResult* refused) {
    std::string parse_error;
    if (!Json::Parse(text, out, &parse_error) || out->type != Json::Type::kObject) {
        *refused = Refuse(std::string("invalid artifact ") + file + ": " +
                          (parse_error.empty() ? std::string("the root is not a JSON object")
                                               : parse_error));
        return false;
    }
    std::string schema;
    if (!StringMember(out, "schema", &schema)) {
        *refused = Refuse(std::string("invalid artifact ") + file +
                          ": no string schema tag (expected \"" + expected_tag + "\")");
        return false;
    }
    if (schema != expected_tag) {
        *refused = Refuse(std::string("invalid artifact ") + file + ": schema \"" + schema +
                          "\" is not \"" + expected_tag + "\"");
        return false;
    }
    return true;
}

bool IsPathLike(const std::string& text) {
    if (text.empty()) {
        return true;
    }
    for (const char ch : text) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        if (ch == '/' || ch == '\\' || ch == ':' || byte < 0x20 || ch == ' ') {
            return true;
        }
    }
    return false;
}

bool ParseDecimalUint64(const char* text, uint64_t* out) {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    uint64_t value = 0;
    for (const char* p = text; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        value = value * 10u + static_cast<uint64_t>(*p - '0');
        if (static_cast<double>(value) > kMaxExactInteger) {
            return false;
        }
    }
    *out = value;
    return true;
}

const char* RunEvidenceCliUsage() {
    return "usage: blackwall run-evidence <dir> --tier 30fps|60fps --out PATH [--json]\n"
           "  Reads one run evidence directory (boot-report.json, frame-log.txt,\n"
           "  av-sync.json, input.json, memory.json, run.json) and writes one\n"
           "  blackwall.playability.evidence/1 record the verifier reads.\n"
           "  Exit codes: 0 written, 1 usage, 2 missing or invalid input,\n"
           "  3 the output file could not be written.\n";
}

}  // namespace

// ---------------------------------------------------------------------------
// The record document
// ---------------------------------------------------------------------------

std::string RunEvidenceRecordJson(const RunEvidenceRecord& record) {
    std::string out = "{";
    out += "\"schema\":";
    out += Quote(kRunEvidenceSchema);
    if (!record.title_id.empty()) {
        out += ",\"title_id\":";
        out += Quote(record.title_id);
    }
    out += ",\"tier\":";
    out += Quote(bench::PlayabilityTierName(record.tier));

    out += ",\"boot_report\":{\"schema\":";
    out += Quote(kRunEvidenceBootReportSchema);
    if (record.boot_has_exit_class) {
        out += ",\"exit_class\":";
        out += Quote(record.boot_exit_class);
    }
    if (record.boot_has_frames_presented) {
        out += ",\"frames_presented\":";
        out += std::to_string(record.boot_frames_presented);
    }
    if (record.boot_has_device_lost) {
        out += ",\"device_lost\":";
        out += record.boot_device_lost ? "true" : "false";
    }
    out += ",\"fault\":";
    out += record.boot_fault.empty() ? std::string("null") : Quote(record.boot_fault);
    out += "}";

    out += ",\"sustained\":{\"presented_fps\":";
    out += Fixed3(record.presented_fps);
    out += ",\"seconds\":";
    out += Fixed3(record.sustained_seconds);
    out += "}";

    out += ",\"input\":";
    if (!record.input_json.empty()) {
        out += record.input_json;
    } else {
        out += "{\"present\":";
        out += record.input_present ? "true" : "false";
        out += "}";
    }

    out += ",\"audio\":";
    if (!record.audio_json.empty()) {
        out += record.audio_json;
    } else {
        out += "{\"present\":";
        out += record.audio_present ? "true" : "false";
        out += "}";
    }

    out += ",\"memory\":{\"measured\":";
    out += record.memory_measured ? "true" : "false";
    if (record.has_peak_commit) {
        out += ",\"peak_commit_bytes\":";
        out += std::to_string(record.peak_commit_bytes);
    }
    if (record.has_budget) {
        out += ",\"budget_bytes\":";
        out += std::to_string(record.budget_bytes);
    }
    out += "}}";
    return out;
}

// ---------------------------------------------------------------------------
// The live accumulator
// ---------------------------------------------------------------------------

RunEvidenceAccumulator::RunEvidenceAccumulator(RunEvidenceConfig config)
    : config_(std::move(config)) {
    if (config_.max_window_samples == 0) {
        config_.max_window_samples = 1;
    }
    if (!(config_.window_seconds > 0.0)) {
        config_.window_seconds = kRunEvidenceWindowSeconds;
    }
}

void RunEvidenceAccumulator::SampleMemoryBytes(uint64_t working_set_bytes,
                                               uint64_t private_commit_bytes) {
    ++memory_samples_;
    memory_measured_ = true;
    peak_private_commit_bytes_ = std::max(peak_private_commit_bytes_, private_commit_bytes);
    peak_working_set_bytes_ = std::max(peak_working_set_bytes_, working_set_bytes);
}

void RunEvidenceAccumulator::SampleMemory(const MemoryTelemetry& telemetry) {
    SampleMemoryBytes(telemetry.ram_mb * kBytesPerMiB, telemetry.committed_mb * kBytesPerMiB);
}

void RunEvidenceAccumulator::RecordPacerFrame(int64_t timestamp_us, bool presented) {
    if (!presented) {
        ++frames_refused_;
        return;
    }
    ++frames_presented_;
    if (!first_frame_seen_) {
        first_frame_seen_ = true;
        first_frame_us_ = timestamp_us;
    }
    // The pacer's clock is monotonic; a timestamp that arrives out of order is
    // pinned to the newest sample so the window stays ascending.
    const int64_t stamp = window_.empty() ? timestamp_us : std::max(timestamp_us, window_.back());
    window_.push_back(stamp);
    const int64_t window_us = static_cast<int64_t>(config_.window_seconds * 1000000.0);
    const int64_t cutoff = stamp - window_us;
    while (!window_.empty() && window_.front() < cutoff) {
        window_.pop_front();
    }
    while (window_.size() > config_.max_window_samples) {
        window_.pop_front();
    }
}

void RunEvidenceAccumulator::MarkRunStart(int64_t timestamp_us) {
    run_started_ = true;
    run_start_us_ = timestamp_us;
}

void RunEvidenceAccumulator::SetExitClass(std::string exit_class) {
    exit_class_ = std::move(exit_class);
}

void RunEvidenceAccumulator::SetDeviceLost(bool device_lost) { device_lost_ = device_lost; }

void RunEvidenceAccumulator::SetFault(std::string fault) { fault_ = std::move(fault); }

void RunEvidenceAccumulator::SetInputPresent(bool present) { input_present_ = present; }

void RunEvidenceAccumulator::SetInputEvidenceJson(std::string json) {
    input_json_ = std::move(json);
}

void RunEvidenceAccumulator::SetAudioPresent(bool present) { audio_present_ = present; }

void RunEvidenceAccumulator::SetAudioEvidenceJson(std::string json) {
    audio_json_ = std::move(json);
}

void RunEvidenceAccumulator::SetMemoryBudgetBytes(uint64_t bytes) {
    config_.memory_budget_bytes = bytes;
}

double RunEvidenceAccumulator::first_frame_ms() const noexcept {
    if (!first_frame_seen_ || !run_started_ || first_frame_us_ < run_start_us_) {
        return 0.0;
    }
    return static_cast<double>(first_frame_us_ - run_start_us_) / 1000.0;
}

RunEvidenceWindow RunEvidenceAccumulator::SustainedWindow() const {
    RunEvidenceWindow window;
    window.frames = static_cast<uint64_t>(window_.size());
    if (window_.size() < 2u) {
        return window;
    }
    const int64_t span_us = window_.back() - window_.front();
    if (span_us <= 0) {
        return window;
    }
    window.seconds = static_cast<double>(span_us) / 1000000.0;
    window.presented_fps = static_cast<double>(window_.size() - 1u) / window.seconds;
    return window;
}

RunEvidenceRecord RunEvidenceAccumulator::BuildRecord() const {
    RunEvidenceRecord record;
    record.title_id = config_.title_id;
    record.tier = config_.tier;
    record.boot_has_exit_class = true;
    record.boot_exit_class = exit_class_;
    record.boot_has_frames_presented = true;
    record.boot_frames_presented = frames_presented_;
    record.boot_has_device_lost = true;
    record.boot_device_lost = device_lost_;
    record.boot_fault = fault_;
    const RunEvidenceWindow window = SustainedWindow();
    record.presented_fps = window.presented_fps;
    record.sustained_seconds = window.seconds;
    record.input_present = input_present_;
    record.input_json = input_json_;
    record.audio_present = audio_present_;
    record.audio_json = audio_json_;
    record.memory_measured = memory_measured_;
    record.has_peak_commit = memory_measured_;
    record.peak_commit_bytes = peak_private_commit_bytes_;
    record.has_budget = config_.memory_budget_bytes > 0;
    record.budget_bytes = config_.memory_budget_bytes;
    return record;
}

std::string RunEvidenceAccumulator::RecordJson() const {
    return RunEvidenceRecordJson(BuildRecord());
}

// ---------------------------------------------------------------------------
// The live session armed by BLACKWALL_EVIDENCE_OUT
// ---------------------------------------------------------------------------

RunEvidenceSession::RunEvidenceSession(RunEvidenceConfig config, std::string output_path)
    : accumulator_(std::move(config)), output_path_(std::move(output_path)) {}

RunEvidenceSession::~RunEvidenceSession() { Finish(); }

RunEvidenceSession* RunEvidenceSession::FromEnvironment() {
    // The switches are read once: a run either writes one record or none. With
    // BLACKWALL_EVIDENCE_OUT unset the cached answer is nullptr and nothing
    // else changes.
    static std::unique_ptr<RunEvidenceSession> session =
        []() -> std::unique_ptr<RunEvidenceSession> {
        const char* out_path = std::getenv(kRunEvidenceOutSwitchName);
        if (out_path == nullptr || out_path[0] == '\0') {
            return nullptr;
        }
        const char* title = std::getenv(kRunEvidenceTitleIdSwitchName);
        if (title == nullptr || title[0] == '\0') {
            std::fprintf(stderr,
                         "[Blackwall][run-evidence] no record written: %s is unset\n",
                         kRunEvidenceTitleIdSwitchName);
            std::fflush(stderr);
            return nullptr;
        }
        RunEvidenceConfig config;
        config.title_id = title;
        const char* tier_text = std::getenv(kRunEvidenceTierSwitchName);
        if (tier_text != nullptr && tier_text[0] != '\0') {
            if (!bench::ParsePlayabilityTier(tier_text, &config.tier)) {
                std::fprintf(stderr,
                             "[Blackwall][run-evidence] no record written: unknown tier id "
                             "'%s' (expected 30fps or 60fps)\n",
                             tier_text);
                std::fflush(stderr);
                return nullptr;
            }
        }
        const char* budget_text = std::getenv(kRunEvidenceBudgetSwitchName);
        uint64_t budget = 0;
        if (budget_text != nullptr && budget_text[0] != '\0' &&
            ParseDecimalUint64(budget_text, &budget)) {
            config.memory_budget_bytes = budget;
        }
        return std::make_unique<RunEvidenceSession>(std::move(config), out_path);
    }();
    return session.get();
}

void RunEvidenceSession::OnPresent(int64_t timestamp_us, bool presented) {
    if (finished_) {
        return;
    }
    if (accumulator_.frames_presented() == 0 && accumulator_.frames_refused() == 0) {
        // The first present the pacer closes is where this run's frame clock
        // starts for the first-frame timing.
        accumulator_.MarkRunStart(timestamp_us);
    }
    accumulator_.RecordPacerFrame(timestamp_us, presented);
    SampleMemoryIfDue(timestamp_us);
}

void RunEvidenceSession::SampleMemoryIfDue(int64_t timestamp_us) {
    if (finished_) {
        return;
    }
    if (sampled_once_ &&
        timestamp_us - last_memory_sample_us_ < kRunEvidenceMemorySampleIntervalUs) {
        return;
    }
    accumulator_.SampleMemory(SampleMemoryTelemetry());
    last_memory_sample_us_ = timestamp_us;
    sampled_once_ = true;
}

bool RunEvidenceSession::Finish() {
    if (finished_) {
        return wrote_;
    }
    finished_ = true;
    // The session is finished at normal process shutdown, so the boot report
    // this path can honestly state is a clean exit with no fault recorded. A
    // run that dies writes no record rather than a claimed one.
    accumulator_.SetExitClass("clean");
    accumulator_.SampleMemory(SampleMemoryTelemetry());
    const std::string json = accumulator_.RecordJson();
    std::ofstream file(output_path_, std::ios::binary | std::ios::trunc);
    bool wrote = false;
    if (file) {
        file << json << "\n";
        file.flush();
        wrote = static_cast<bool>(file);
    }
    if (!wrote) {
        std::fprintf(stderr, "[Blackwall][run-evidence] cannot write the run evidence record\n");
        std::fflush(stderr);
        return false;
    }
    wrote_ = true;
    std::fprintf(stderr,
                 "[Blackwall][run-evidence] wrote record title_id=%s tier=%s frames_presented=%llu "
                 "peak_commit_bytes=%llu\n",
                 accumulator_.config().title_id.c_str(),
                 bench::PlayabilityTierName(accumulator_.config().tier),
                 static_cast<unsigned long long>(accumulator_.frames_presented()),
                 static_cast<unsigned long long>(accumulator_.peak_private_commit_bytes()));
    std::fflush(stderr);
    return true;
}

// ---------------------------------------------------------------------------
// The offline directory builder
// ---------------------------------------------------------------------------

RunEvidenceBuildResult BuildRunEvidenceRecordFromDirectory(const std::string& directory,
                                                           bench::PlayabilityTier tier) {
    const std::filesystem::path root(directory);
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec) || ec) {
        return Refuse("missing run evidence directory");
    }

    RunEvidenceRecord record;
    record.tier = tier;
    RunEvidenceBuildResult refused;
    std::string text;

    // 1. run.json: the title id the record is filed under
    //    (evidence_completeness).
    if (!LoadArtifact(root, kRunEvidenceRunFile, "evidence_completeness", &text, &refused)) {
        return refused;
    }
    Json run_doc;
    if (!ParseTaggedObject(kRunEvidenceRunFile, text, kRunEvidenceDirectorySchema, &run_doc,
                           &refused)) {
        return refused;
    }
    if (!StringMember(&run_doc, "title_id", &record.title_id) || record.title_id.empty()) {
        return Refuse(std::string("invalid artifact ") + kRunEvidenceRunFile +
                      ": title_id is missing");
    }
    if (IsPathLike(record.title_id)) {
        return Refuse(std::string("invalid artifact ") + kRunEvidenceRunFile +
                      ": title_id carries a path or whitespace");
    }

    // 2. boot-report.json: the boot report under blackwall.boot-report/1
    //    (boot, first_frame, no_fatal_fault). Its members are passed through
    //    as the file states them and never invented.
    if (!LoadArtifact(root, kRunEvidenceBootReportFile, "boot, first_frame, no_fatal_fault", &text,
                      &refused)) {
        return refused;
    }
    Json boot_doc;
    if (!ParseTaggedObject(kRunEvidenceBootReportFile, text, kRunEvidenceBootReportSchema,
                           &boot_doc, &refused)) {
        return refused;
    }
    record.boot_has_exit_class =
        StringMember(&boot_doc, "exit_class", &record.boot_exit_class);
    if (!record.boot_has_exit_class) {
        return Refuse(std::string("invalid artifact ") + kRunEvidenceBootReportFile +
                      ": boot_report.exit_class is missing or not a string");
    }
    record.boot_has_frames_presented =
        CountMember(&boot_doc, "frames_presented", &record.boot_frames_presented);
    if (!record.boot_has_frames_presented) {
        return Refuse(std::string("invalid artifact ") + kRunEvidenceBootReportFile +
                      ": boot_report.frames_presented is missing or not a whole count");
    }
    record.boot_has_device_lost = BoolMember(&boot_doc, "device_lost", &record.boot_device_lost);
    if (!record.boot_has_device_lost) {
        return Refuse(std::string("invalid artifact ") + kRunEvidenceBootReportFile +
                      ": boot_report.device_lost is missing or not a boolean");
    }
    const Json* fault = Member(&boot_doc, "fault");
    if (fault != nullptr && fault->type != Json::Type::kNull) {
        if (fault->type != Json::Type::kString) {
            return Refuse(std::string("invalid artifact ") + kRunEvidenceBootReportFile +
                          ": boot_report.fault is neither null nor a string");
        }
        record.boot_fault = fault->text;
    }

    // 3. frame-log.txt: the sustained window, computed from the frame records
    //    (sustained_frame_rate). The window is the session's whole measured
    //    span: the sum of every frame period, and the frames whose present the
    //    host did not refuse.
    if (!LoadArtifact(root, kRunEvidenceFrameLogFile, "sustained_frame_rate", &text, &refused)) {
        return refused;
    }
    std::vector<FrameLogSample> samples;
    FrameLogSessionSummary session;
    std::string frame_log_error;
    if (!ParseFrameLogText(text, &samples, &session, &frame_log_error)) {
        return Refuse(std::string("invalid artifact ") + kRunEvidenceFrameLogFile + ": " +
                      (frame_log_error.empty() ? std::string("the log could not be read")
                                               : frame_log_error));
    }
    uint64_t presented = 0;
    uint64_t period_us = 0;
    for (const FrameLogSample& sample : samples) {
        if (!sample.dropped) {
            ++presented;
        }
        period_us += sample.cpu_us + sample.gpu_wait_us;
    }
    const double seconds = static_cast<double>(period_us) / 1000000.0;
    record.presented_fps =
        seconds > 0.0 ? static_cast<double>(presented) / seconds : 0.0;
    record.sustained_seconds = seconds;

    // 4. av-sync.json: the audio and video sync evidence (audio_present),
    //    passed through whole as the record's audio member.
    if (!LoadArtifact(root, kRunEvidenceAvSyncFile, "audio_present", &text, &refused)) {
        return refused;
    }
    Json av_doc;
    if (!ParseTaggedObject(kRunEvidenceAvSyncFile, text, kRunEvidenceAvSyncSchema, &av_doc,
                           &refused)) {
        return refused;
    }
    if (!BoolMember(&av_doc, "present", &record.audio_present)) {
        return Refuse(std::string("invalid artifact ") + kRunEvidenceAvSyncFile +
                      ": audio.present is missing or not a boolean");
    }
    record.audio_json = av_doc.Dump();

    // 5. input.json: the input evidence (input_present), passed through whole
    //    as the record's input member.
    if (!LoadArtifact(root, kRunEvidenceInputFile, "input_present", &text, &refused)) {
        return refused;
    }
    Json input_doc;
    if (!ParseTaggedObject(kRunEvidenceInputFile, text, kRunEvidenceInputSchema, &input_doc,
                           &refused)) {
        return refused;
    }
    if (!BoolMember(&input_doc, "present", &record.input_present)) {
        return Refuse(std::string("invalid artifact ") + kRunEvidenceInputFile +
                      ": input.present is missing or not a boolean");
    }
    record.input_json = input_doc.Dump();

    // 6. memory.json: the memory measurement (memory_headroom). A measured run
    //    must carry its peak commit and budget; an unmeasured one states only
    //    that it was not measured, and the verifier names the fields it lacks.
    if (!LoadArtifact(root, kRunEvidenceMemoryFile, "memory_headroom", &text, &refused)) {
        return refused;
    }
    Json memory_doc;
    if (!ParseTaggedObject(kRunEvidenceMemoryFile, text, kRunEvidenceMemorySchema, &memory_doc,
                           &refused)) {
        return refused;
    }
    if (!BoolMember(&memory_doc, "measured", &record.memory_measured)) {
        return Refuse(std::string("invalid artifact ") + kRunEvidenceMemoryFile +
                      ": memory.measured is missing or not a boolean");
    }
    if (record.memory_measured) {
        record.has_peak_commit =
            CountMember(&memory_doc, "peak_commit_bytes", &record.peak_commit_bytes);
        if (!record.has_peak_commit) {
            return Refuse(std::string("invalid artifact ") + kRunEvidenceMemoryFile +
                          ": memory.peak_commit_bytes is missing or not a whole count");
        }
        record.has_budget = CountMember(&memory_doc, "budget_bytes", &record.budget_bytes);
        if (!record.has_budget || record.budget_bytes == 0) {
            return Refuse(std::string("invalid artifact ") + kRunEvidenceMemoryFile +
                          ": memory.budget_bytes is missing or not a positive count");
        }
    }

    RunEvidenceBuildResult result;
    result.ok = true;
    result.title_id = record.title_id;
    result.record_json = RunEvidenceRecordJson(record);
    return result;
}

// ---------------------------------------------------------------------------
// The CLI behind `blackwall run-evidence`
// ---------------------------------------------------------------------------

int RunRunEvidenceCli(int argc, char** argv, std::string* out, std::string* err) {
    std::string directory;
    std::string out_path;
    std::string tier_text;
    bool json_out = false;
    for (int index = 1; index < argc; ++index) {
        const std::string arg = argv[index];
        if (arg == "--help" || arg == "-h") {
            *out += RunEvidenceCliUsage();
            return 0;
        }
        if (arg == "--tier") {
            if (index + 1 >= argc) {
                *err += "blackwall run-evidence: --tier needs an id\n";
                *err += RunEvidenceCliUsage();
                return 1;
            }
            tier_text = argv[++index];
            continue;
        }
        if (arg == "--out") {
            if (index + 1 >= argc) {
                *err += "blackwall run-evidence: --out needs a path\n";
                *err += RunEvidenceCliUsage();
                return 1;
            }
            out_path = argv[++index];
            continue;
        }
        if (arg == "--json") {
            json_out = true;
            continue;
        }
        if (!arg.empty() && arg[0] == '-') {
            *err += "blackwall run-evidence: unknown option '" + arg + "'\n";
            *err += RunEvidenceCliUsage();
            return 1;
        }
        if (!directory.empty()) {
            *err += "blackwall run-evidence: unexpected argument '" + arg + "'\n";
            *err += RunEvidenceCliUsage();
            return 1;
        }
        directory = arg;
    }
    if (directory.empty()) {
        *err += "blackwall run-evidence: no run evidence directory given\n";
        *err += RunEvidenceCliUsage();
        return 1;
    }
    if (tier_text.empty()) {
        *err += "blackwall run-evidence: --tier is required (30fps or 60fps)\n";
        *err += RunEvidenceCliUsage();
        return 1;
    }
    bench::PlayabilityTier tier = bench::PlayabilityTier::k60Fps;
    if (!bench::ParsePlayabilityTier(tier_text, &tier)) {
        *err += "blackwall run-evidence: unknown tier id '" + tier_text +
                "' (expected 30fps or 60fps)\n";
        *err += RunEvidenceCliUsage();
        return 1;
    }
    if (out_path.empty()) {
        *err += "blackwall run-evidence: --out is required\n";
        *err += RunEvidenceCliUsage();
        return 1;
    }

    const RunEvidenceBuildResult result = BuildRunEvidenceRecordFromDirectory(directory, tier);
    if (!result.ok) {
        *err += "blackwall run-evidence: " + result.error + "\n";
        return 2;
    }
    std::ofstream file(out_path, std::ios::binary | std::ios::trunc);
    if (!file) {
        *err += "blackwall run-evidence: cannot write '" + out_path + "'\n";
        return 3;
    }
    file << result.record_json << "\n";
    file.flush();
    if (!file) {
        *err += "blackwall run-evidence: error writing '" + out_path + "'\n";
        return 3;
    }
    *out += "[run-evidence] wrote " + out_path + " title_id=" + result.title_id +
            " tier=" + bench::PlayabilityTierName(tier) + "\n";
    if (json_out) {
        *out += result.record_json + "\n";
    }
    return 0;
}

}  // namespace blackwall
