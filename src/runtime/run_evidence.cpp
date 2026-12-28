// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #618 - the playability run evidence writer: the live accumulator the
// present pacer and the memory telemetry feed, and the offline directory
// builder behind `blackwall run-evidence`. The record format is stated once, in
// RunEvidenceRecordJson, and is the `blackwall.playability.evidence/1` document
// of docs/TITLE_BRINGUP.md section 10.1 that `VerifyPlayabilityEvidence` reads.

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/run_evidence.h"
#include "blackwall/version.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "blackwall/audio/av_sync_live.h"
#include "blackwall/core/atomic_write.h"
#include "blackwall/gpu/coherence.h"
#include "blackwall/input/input_evidence.h"
#include "blackwall/runtime/boot_report.h"
#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/frame_log.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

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

// A signed whole number inside the exact-integer range (issue #935 drift bytes).
bool SignedCountMember(const Json* object, const char* key, int64_t* out) {
    const Json* value = Member(object, key);
    if (value == nullptr || value->type != Json::Type::kNumber || !std::isfinite(value->number) ||
        value->number < -kMaxExactInteger || value->number > kMaxExactInteger ||
        std::floor(value->number) != value->number) {
        return false;
    }
    *out = static_cast<int64_t>(value->number);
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

// Issue #744: one page every module of the process maps, keyed by the process
// id, holding the device-lost flag and the first fault line. The writers run
// inside an exception-dispatch callback, so nothing here allocates after the
// page is mapped once at boot start.
struct SharedDeviceLost {
    std::atomic<uint32_t> claimed;
    std::atomic<uint32_t> length;
    std::atomic<uint32_t> lost;
    char fault[kRunEvidenceFaultLineCapacity];
};

static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "the shared device-lost page needs lock-free 32-bit atomics");

SharedDeviceLost* SharedDeviceLostPage() {
#if defined(_WIN32)
    static SharedDeviceLost* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        wchar_t name[64];
        std::swprintf(name, 64, L"Local\\BlackwallDeviceLost-%lu",
                      static_cast<unsigned long>(GetCurrentProcessId()));
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedDeviceLost), name);
        void* view = nullptr;
        if (mapping != nullptr && mapping != INVALID_HANDLE_VALUE) {
            view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedDeviceLost));
        }
        // The mapping handle stays open for the life of the process so every
        // module that maps the same named section reaches the same memory.
        if (view != nullptr) {
            page = static_cast<SharedDeviceLost*>(view);
        }
    });
    static SharedDeviceLost local{};
    return page != nullptr ? page : &local;
#else
    static SharedDeviceLost local{};
    return &local;
#endif
}

// Issue #924: the armed document path when the caller named one, otherwise the
// sibling artifact beside the live record. An explicit caller value always
// wins over the derived sibling name.
std::string ResolveEvidenceDocumentPath(const char* switch_name, const std::string& record_path,
                                        const char* artifact) {
    const char* armed = std::getenv(switch_name);
    if (armed != nullptr && armed[0] != '\0') {
        return armed;
    }
    return RunEvidenceSiblingPath(record_path, artifact);
}

// Issue #744: reads one armed evidence document and validates it before it is
// folded into the record. A missing, malformed, wrong-schema or present-less
// document leaves the member at its default and logs one line naming the
// switch; the record is never written with invalid JSON. The document is
// re-serialized through the parser, so only a whole JSON object reaches the
// record. Issue #924: when the switch is unset or empty, the sibling artifact
// beside the record is read instead, so a derived document folds the same way.
bool FoldArmedEvidenceDocument(const char* switch_name, const std::string& record_path,
                               const char* artifact, const char* schema, bool* present,
                               std::string* json) {
    const std::string path = ResolveEvidenceDocumentPath(switch_name, record_path, artifact);
    if (path.empty()) {
        return false;
    }
    std::string text;
    if (!ReadTextFile(std::filesystem::path(path), &text)) {
        std::fprintf(stderr,
                     "[Blackwall][run-evidence] %s not folded: document is missing or unreadable\n",
                     switch_name);
        std::fflush(stderr);
        return false;
    }
    Json doc;
    std::string parse_error;
    if (!Json::Parse(text, &doc, &parse_error) || doc.type != Json::Type::kObject) {
        std::fprintf(stderr, "[Blackwall][run-evidence] %s not folded: document is not a JSON object\n",
                     switch_name);
        std::fflush(stderr);
        return false;
    }
    std::string tag;
    if (!StringMember(&doc, "schema", &tag) || tag != schema) {
        std::fprintf(stderr,
                     "[Blackwall][run-evidence] %s not folded: schema is not \"%s\"\n",
                     switch_name, schema);
        std::fflush(stderr);
        return false;
    }
    bool value = false;
    if (!BoolMember(&doc, "present", &value)) {
        std::fprintf(stderr,
                     "[Blackwall][run-evidence] %s not folded: present is missing or not a boolean\n",
                     switch_name);
        std::fflush(stderr);
        return false;
    }
    *present = value;
    *json = doc.Dump();
    return true;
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

// The time bucket a timestamp falls in, floored so a negative injected clock
// stays monotone.
int64_t WindowBucketIndex(int64_t timestamp_us) {
    const int64_t quotient = timestamp_us / kRunEvidenceWindowBucketUs;
    return (timestamp_us % kRunEvidenceWindowBucketUs < 0) ? quotient - 1 : quotient;
}

size_t WindowBucketSlot(int64_t bucket, int64_t ring_size) {
    const int64_t slot = bucket % ring_size;
    return static_cast<size_t>(slot < 0 ? slot + ring_size : slot);
}

const char* RunEvidenceCliUsage() {
    return "usage: blackwall run-evidence <dir> --tier 30fps|60fps --out PATH [--json]\n"
           "  Reads one run evidence directory (boot-report.json, frame-log.txt,\n"
           "  av-sync.json, input.json, save.json, memory.json, run.json) and\n"
           "  writes one blackwall.playability.evidence/1 record the verifier\n"
           "  reads.\n"
           "  Exit codes: 0 written, 1 usage, 2 missing or invalid input,\n"
           "  3 the output file could not be written.\n";
}

}  // namespace

// ---------------------------------------------------------------------------
// Issue #836: the run evidence directory emitter behind `--run-dir DIR`
// ---------------------------------------------------------------------------

bool PrepareRunEvidenceDirectory(const std::string& directory, std::string* error) {
    if (error != nullptr) error->clear();
    if (directory.empty()) {
        if (error != nullptr) *error = "run evidence directory path is empty";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(directory), ec);
    if (ec || !std::filesystem::is_directory(directory, ec) || ec) {
        if (error != nullptr) {
            *error = "cannot create the run evidence directory" +
                     (ec ? ": " + ec.message() : std::string());
        }
        return false;
    }
    return true;
}

std::string RunEvidenceDirectoryPath(const std::string& directory, const char* file) {
    return (std::filesystem::path(directory) / file).string();
}

namespace {

std::string CurrentSwitchValue(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
}

void PublishSwitch(const char* name, const std::string& value) {
#if defined(_WIN32)
    SetEnvironmentVariableA(name, value.c_str());
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

}  // namespace

std::string PublishRunEvidenceAvSyncPath(const std::string& directory) {
    const char* current = std::getenv(audio::kAvSyncEvidenceSwitchName);
    if (current != nullptr && current[0] != '\0') {
        return current;
    }
    if (directory.empty()) {
        return {};
    }
    const std::string path = RunEvidenceDirectoryPath(directory, kRunEvidenceAvSyncFile);
    PublishSwitch(audio::kAvSyncEvidenceSwitchName, path);
    return path;
}

std::string RunEvidenceSiblingPath(const std::string& record_path, const char* artifact) {
    if (record_path.empty() || artifact == nullptr || artifact[0] == '\0') {
        return {};
    }
    const std::filesystem::path record(record_path);
    const std::string filename = record.filename().string();
    if (filename.empty()) {
        return {};
    }
    std::string stem = record.stem().string();
    if (stem.empty()) {
        stem = filename;
    }
    return (record.parent_path() / (stem + "." + artifact)).string();
}

RunEvidenceSiblingPaths DeriveRunEvidenceSiblingPaths(const std::string& record_path) {
    RunEvidenceSiblingPaths paths;
    if (record_path.empty()) {
        return paths;
    }
    paths.av_sync_path = RunEvidenceSiblingPath(record_path, kRunEvidenceAvSyncFile);
    paths.audio_path = paths.av_sync_path;
    paths.input_path = RunEvidenceSiblingPath(record_path, kRunEvidenceInputFile);
    paths.save_path = RunEvidenceSiblingPath(record_path, kRunEvidenceSaveFile);
    return paths;
}

RunEvidenceSiblingPaths PublishRunEvidenceSiblingPaths(const std::string& record_path) {
    RunEvidenceSiblingPaths paths;
    if (record_path.empty()) {
        return paths;
    }
    const RunEvidenceSiblingPaths derived = DeriveRunEvidenceSiblingPaths(record_path);

    // Issue #924: the AV-sync producer path and the audio fold path name the
    // same document. An explicit caller value on either one wins and the other
    // follows it rather than deriving a sibling; with neither named both arm to
    // the derived sibling beside the record.
    const std::string current_av = CurrentSwitchValue(audio::kAvSyncEvidenceSwitchName);
    const std::string current_audio = CurrentSwitchValue(kRunEvidenceAudioEvidenceSwitchName);
    if (!current_av.empty()) {
        if (current_audio.empty()) {
            PublishSwitch(kRunEvidenceAudioEvidenceSwitchName, current_av);
        }
        paths.av_sync_path = current_av;
        paths.audio_path = current_av;
    } else if (!current_audio.empty()) {
        PublishSwitch(audio::kAvSyncEvidenceSwitchName, current_audio);
        paths.av_sync_path = current_audio;
        paths.audio_path = current_audio;
    } else {
        PublishSwitch(audio::kAvSyncEvidenceSwitchName, derived.av_sync_path);
        PublishSwitch(kRunEvidenceAudioEvidenceSwitchName, derived.audio_path);
        paths.av_sync_path = derived.av_sync_path;
        paths.audio_path = derived.audio_path;
    }

    const std::string current_input = CurrentSwitchValue(input::kInputEvidenceSwitchName);
    if (!current_input.empty()) {
        paths.input_path = current_input;
    } else {
        PublishSwitch(input::kInputEvidenceSwitchName, derived.input_path);
        paths.input_path = derived.input_path;
    }

    const std::string current_save = CurrentSwitchValue(save_evidence::kSaveEvidenceSwitchName);
    if (!current_save.empty()) {
        paths.save_path = current_save;
    } else {
        PublishSwitch(save_evidence::kSaveEvidenceSwitchName, derived.save_path);
        paths.save_path = derived.save_path;
    }
    return paths;
}

std::string RunEvidenceRunManifestJson(const std::string& title_id, std::string* error) {
    if (error != nullptr) error->clear();
    if (IsPathLike(title_id)) {
        if (error != nullptr) {
            *error = "title_id is empty or carries a path or whitespace";
        }
        return {};
    }
    return std::string("{\"schema\":\"") + kRunEvidenceDirectorySchema +
           "\",\"title_id\":" + Quote(title_id) + "}";
}

namespace {

bool WriteRunEvidenceTextFile(const std::string& directory, const char* file,
                              const std::string& text, std::string* error) {
    if (error != nullptr) error->clear();
    const std::filesystem::path path = std::filesystem::path(directory) / file;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        if (error != nullptr) *error = std::string("cannot write ") + file;
        return false;
    }
    out << text;
    out.put('\n');
    out.flush();
    if (!out) {
        if (error != nullptr) *error = std::string("error writing ") + file;
        return false;
    }
    return true;
}

}  // namespace

bool WriteRunEvidenceRunManifest(const std::string& directory, const std::string& title_id,
                                 std::string* error) {
    const std::string json = RunEvidenceRunManifestJson(title_id, error);
    if (json.empty()) return false;
    return WriteRunEvidenceTextFile(directory, kRunEvidenceRunFile, json, error);
}

std::string RunEvidenceMemoryJson(const MemoryTelemetry& telemetry, uint64_t budget_bytes,
                                  uint64_t dedicated_video_memory_bytes,
                                  const RunEvidenceMemoryGrowth* growth) {
    const uint64_t peak_commit =
        telemetry.peak_commit_bytes > 0 ? telemetry.peak_commit_bytes : telemetry.commit_bytes;
    const uint64_t peak_rss =
        telemetry.peak_rss_bytes > 0 ? telemetry.peak_rss_bytes : telemetry.rss_bytes;
    const bool measured = peak_commit > 0 || peak_rss > 0 || telemetry.commit_bytes > 0 ||
                          telemetry.rss_bytes > 0;
    std::string out = std::string("{\"schema\":\"") + kRunEvidenceMemorySchema +
                      "\",\"measured\":" + (measured ? "true" : "false");
    if (!measured) {
        out += "}";
        return out;
    }
    // A budget the caller stated wins; otherwise the generic VRAM-band policy
    // of issue #582 states the commit ceiling for the adapter band. Never zero.
    const uint64_t budget =
        budget_bytes > 0
            ? budget_bytes
            : gpu::MemoryBudgetPolicyForDevice(dedicated_video_memory_bytes).limits.commit_bytes;
    out += ",\"peak_commit_bytes\":" + std::to_string(peak_commit);
    out += ",\"budget_bytes\":" + std::to_string(budget);
    if (telemetry.rss_bytes > 0) {
        out += ",\"rss_bytes\":" + std::to_string(telemetry.rss_bytes);
    }
    if (peak_rss > 0) {
        out += ",\"peak_rss_bytes\":" + std::to_string(peak_rss);
    }
    if (telemetry.commit_bytes > 0) {
        out += ",\"commit_bytes\":" + std::to_string(telemetry.commit_bytes);
    }
    // Issue #1015: the peak is the running maximum the sampler observed, never
    // the instantaneous reading unless no higher reading was recorded. A
    // sampler that keeps no peak leaves the field zero and the instantaneous
    // reading is the only figure available.
    const uint64_t peak_tracked_gpu =
        telemetry.peak_tracked_gpu_bytes > telemetry.tracked_gpu_bytes
            ? telemetry.peak_tracked_gpu_bytes
            : telemetry.tracked_gpu_bytes;
    if (telemetry.tracked_gpu_bytes > 0 || peak_tracked_gpu > 0) {
        if (telemetry.tracked_gpu_bytes > 0) {
            out += ",\"tracked_gpu_bytes\":" + std::to_string(telemetry.tracked_gpu_bytes);
        }
        out += ",\"peak_tracked_gpu_bytes\":" + std::to_string(peak_tracked_gpu);
    }
    if (dedicated_video_memory_bytes > 0) {
        out += ",\"dedicated_video_memory_bytes\":" +
               std::to_string(dedicated_video_memory_bytes);
    }
    // Issue #935: fewer than two samples keep the single-sample document shape.
    if (growth != nullptr && growth->samples >= 2) {
        out += ",\"growth\":{\"samples\":" + std::to_string(growth->samples);
        out += ",\"growth_detected\":";
        out += growth->growth_detected ? "true" : "false";
        out += ",\"rss_drift_bytes\":" + std::to_string(growth->rss_drift_bytes);
        out += ",\"commit_drift_bytes\":" + std::to_string(growth->commit_drift_bytes);
        out += ",\"gpu_drift_bytes\":" + std::to_string(growth->gpu_drift_bytes);
        const double window = growth->window_seconds > 0.0 ? growth->window_seconds : 0.0;
        out += ",\"window_seconds\":" + Fixed3(window);
        out += "}";
    }
    out += "}";
    return out;
}

bool WriteRunEvidenceMemoryJson(const std::string& directory, const MemoryTelemetry& telemetry,
                                uint64_t budget_bytes, uint64_t dedicated_video_memory_bytes,
                                const RunEvidenceMemoryGrowth* growth, std::string* error) {
    const std::string json =
        RunEvidenceMemoryJson(telemetry, budget_bytes, dedicated_video_memory_bytes, growth);
    return WriteRunEvidenceTextFile(directory, kRunEvidenceMemoryFile, json, error);
}

bool WriteRunEvidenceMemoryJson(const std::string& directory, const MemoryTelemetry& telemetry,
                                uint64_t budget_bytes, uint64_t dedicated_video_memory_bytes,
                                std::string* error) {
    return WriteRunEvidenceMemoryJson(directory, telemetry, budget_bytes,
                                      dedicated_video_memory_bytes, nullptr, error);
}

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

    // Issue #1202: additive member, emitted only when at least one unnamed
    // probe slot was called; a record with no probe hit keeps its earlier
    // shape. The list is bounded to the top N entries.
    if (!record.probe_slots.empty()) {
        const size_t count =
            record.probe_slots.size() < gpu::d3d12x::kVtableProbeSlotTopN
                ? record.probe_slots.size()
                : gpu::d3d12x::kVtableProbeSlotTopN;
        out += ",\"probe_slots\":[";
        for (size_t i = 0; i < count; ++i) {
            if (i != 0) out += ",";
            out += "{\"descriptor\":";
            out += Quote(record.probe_slots[i].descriptor);
            out += ",\"calls\":";
            out += std::to_string(record.probe_slots[i].calls);
            out += "}";
        }
        out += "]";
    }

    out += ",\"sustained\":{\"presented_fps\":";
    out += Fixed3(record.presented_fps);
    out += ",\"seconds\":";
    out += Fixed3(record.sustained_seconds);
    out += "}";
    if (record.has_host_class) {
        out += ",\"host_class\":";
        out += Quote(record.host_class);
    }
    if (record.has_adapter) {
        out += ",\"adapter\":";
        out += Quote(record.adapter);
    }
    if (record.has_date) {
        out += ",\"date\":";
        out += Quote(record.date);
    }
    if (record.has_runner_version) {
        out += ",\"runner_version\":";
        out += Quote(record.runner_version);
    }
    // Issue #1105: additive build identity, emitted when the record carries it.
    if (record.build.present) {
        out += ",\"build\":{\"commit\":";
        out += Quote(record.build.commit);
        out += ",\"dirty\":";
        out += record.build.dirty ? "true" : "false";
        out += ",\"build_type\":";
        out += Quote(record.build.build_type);
        out += ",\"compiler\":";
        out += Quote(record.build.compiler);
        out += ",\"date\":";
        out += Quote(record.build.date);
        out += "}";
    }

    if (record.has_pacing) {
        out += ",\"pacing\":{\"p95_us\":";
        out += std::to_string(record.pacing_p95_us);
        out += ",\"p99_us\":";
        out += std::to_string(record.pacing_p99_us);
        out += ",\"hitches\":";
        out += std::to_string(record.pacing_hitches);
        out += ",\"frames\":";
        out += std::to_string(record.pacing_frames);
        out += ",\"seconds\":";
        out += Fixed3(record.pacing_seconds);
        if (record.has_pacing_gpu_p95) {
            out += ",\"gpu_p95_us\":";
            out += std::to_string(record.pacing_gpu_p95_us);
        }
        out += "}";
    }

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

    if (record.has_save && !record.save_json.empty()) {
        out += ",\"save\":";
        out += record.save_json;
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
    if (record.has_rss) {
        out += ",\"rss_bytes\":" + std::to_string(record.rss_bytes);
    }
    if (record.has_peak_rss) {
        out += ",\"peak_rss_bytes\":" + std::to_string(record.peak_rss_bytes);
    }
    if (record.has_commit) {
        out += ",\"commit_bytes\":" + std::to_string(record.commit_bytes);
    }
    if (record.has_tracked_gpu) {
        out += ",\"tracked_gpu_bytes\":" + std::to_string(record.tracked_gpu_bytes);
    }
    if (record.has_peak_tracked_gpu) {
        out += ",\"peak_tracked_gpu_bytes\":" + std::to_string(record.peak_tracked_gpu_bytes);
    }
    if (record.has_band) {
        out += ",\"band\":" + Quote(record.band);
    }
    if (record.has_budget_status) {
        out += ",\"budget_status\":" + Quote(record.budget_status);
        // Issue #582 review B1: a status is emitted only for a metric with a
        // reading; an absent metric stays missing instead of claiming a pass.
        if (record.has_rss_status) {
            out += ",\"rss_status\":" + Quote(record.rss_status);
        }
        out += ",\"commit_status\":" + Quote(record.commit_status);
        if (record.has_gpu_status) {
            out += ",\"gpu_status\":" + Quote(record.gpu_status);
        }
        out += ",\"rss_limit_bytes\":" + std::to_string(record.rss_budget_bytes);
        out += ",\"commit_limit_bytes\":" + std::to_string(record.commit_budget_bytes);
        out += ",\"gpu_limit_bytes\":" + std::to_string(record.gpu_budget_bytes);
    }
    if (record.has_growth) {
        out += ",\"growth\":{\"samples\":" + std::to_string(record.growth_samples);
        out += ",\"growth_detected\":";
        out += record.growth_detected ? "true" : "false";
        out += ",\"rss_drift_bytes\":" + std::to_string(record.rss_drift_bytes);
        out += ",\"commit_drift_bytes\":" + std::to_string(record.commit_drift_bytes);
        out += ",\"gpu_drift_bytes\":" + std::to_string(record.gpu_drift_bytes);
        // Issue #935: a directory-built growth object carries the window
        // duration; the live accumulator record keeps its existing shape.
        if (record.has_growth_window) {
            out += ",\"window_seconds\":" + Fixed3(record.growth_window_seconds);
        }
        out += "}";
    }
    out += "}}";
    return out;
}

// ---------------------------------------------------------------------------
// The live accumulator
// ---------------------------------------------------------------------------

RunEvidenceAccumulator::RunEvidenceAccumulator(RunEvidenceConfig config)
    : config_(std::move(config)), record_() {
    if (config_.max_window_samples == 0) {
        config_.max_window_samples = 1;
    }
    if (!(config_.window_seconds > 0.0)) {
        config_.window_seconds = kRunEvidenceWindowSeconds;
    }
    const double bucket_count = std::ceil(config_.window_seconds * 1000000.0 /
                                          static_cast<double>(kRunEvidenceWindowBucketUs));
    window_buckets_.assign(static_cast<size_t>(bucket_count) + 2u, 0u);
}

void RunEvidenceAccumulator::SampleMemoryBytes(uint64_t working_set_bytes,
                                               uint64_t private_commit_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    SampleMemoryBytesLocked(working_set_bytes, private_commit_bytes, tracked_gpu_bytes_,
                            peak_tracked_gpu_bytes_);
}

void RunEvidenceAccumulator::SampleMemoryBytes(uint64_t working_set_bytes,
                                               uint64_t private_commit_bytes,
                                               uint64_t tracked_gpu_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    SampleMemoryBytesLocked(working_set_bytes, private_commit_bytes, tracked_gpu_bytes,
                            std::max(peak_tracked_gpu_bytes_, tracked_gpu_bytes));
}

void RunEvidenceAccumulator::SampleMemoryBytesLocked(uint64_t working_set_bytes,
                                                     uint64_t private_commit_bytes,
                                                     uint64_t tracked_gpu_bytes,
                                                     uint64_t peak_tracked_gpu_bytes) {
    ++memory_samples_;
    memory_measured_ = true;
    rss_bytes_ = working_set_bytes;
    commit_bytes_ = private_commit_bytes;
    tracked_gpu_bytes_ = tracked_gpu_bytes;
    peak_rss_bytes_ = std::max(peak_rss_bytes_, working_set_bytes);
    peak_working_set_bytes_ = std::max(peak_working_set_bytes_, working_set_bytes);
    peak_private_commit_bytes_ = std::max(peak_private_commit_bytes_, private_commit_bytes);
    peak_tracked_gpu_bytes_ = std::max(peak_tracked_gpu_bytes_, peak_tracked_gpu_bytes);
    MemoryGrowthSample sample;
    sample.rss_bytes = working_set_bytes;
    sample.commit_bytes = private_commit_bytes;
    sample.tracked_gpu_bytes = tracked_gpu_bytes;
    growth_.Record(sample);
}

void RunEvidenceAccumulator::SampleMemory(const MemoryTelemetry& telemetry) {
    const uint64_t rss = telemetry.rss_bytes > 0
                             ? telemetry.rss_bytes
                             : telemetry.ram_mb * kBytesPerMiB;
    const uint64_t commit = telemetry.commit_bytes > 0
                                ? telemetry.commit_bytes
                                : telemetry.committed_mb * kBytesPerMiB;
    const uint64_t peak_tracked = std::max(telemetry.tracked_gpu_bytes,
                                           telemetry.peak_tracked_gpu_bytes);
    std::lock_guard<std::mutex> lock(mutex_);
    SampleMemoryBytesLocked(rss, commit, telemetry.tracked_gpu_bytes, peak_tracked);
}

void RunEvidenceAccumulator::RecordPacerFrame(int64_t timestamp_us, bool presented) {
    std::lock_guard<std::mutex> lock(mutex_);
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
    // The bucket ring counts every presented frame of the last window_seconds
    // independently of the timestamp buffer, so the window does not shorten
    // when the buffer cap evicts samples that are still inside the window.
    if (!window_buckets_.empty()) {
        const int64_t bucket = WindowBucketIndex(stamp);
        const int64_t ring_size = static_cast<int64_t>(window_buckets_.size());
        if (!bucket_seen_) {
            bucket_seen_ = true;
            newest_bucket_ = bucket;
            std::fill(window_buckets_.begin(), window_buckets_.end(), 0u);
        } else if (bucket > newest_bucket_) {
            if (bucket - newest_bucket_ >= ring_size) {
                std::fill(window_buckets_.begin(), window_buckets_.end(), 0u);
            } else {
                for (int64_t b = newest_bucket_ + 1; b <= bucket; ++b) {
                    window_buckets_[WindowBucketSlot(b, ring_size)] = 0u;
                }
            }
            newest_bucket_ = bucket;
        }
        ++window_buckets_[WindowBucketSlot(bucket, ring_size)];
    }
    window_.push_back(stamp);
    const int64_t window_us = static_cast<int64_t>(config_.window_seconds * 1000000.0);
    const int64_t cutoff = stamp - window_us;
    while (!window_.empty() && window_.front() < cutoff) {
        window_.pop_front();
    }
    while (window_.size() > config_.max_window_samples) {
        window_.pop_front();
        window_overflowed_ = true;
    }
}

void RunEvidenceAccumulator::MarkRunStart(int64_t timestamp_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    run_started_ = true;
    run_start_us_ = timestamp_us;
}

void RunEvidenceAccumulator::NoteObservedFramesPresented(uint64_t frames_presented) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (frames_presented > frames_presented_) {
        frames_presented_ = frames_presented;
    }
}

void RunEvidenceAccumulator::SetExitClass(std::string exit_class) {
    std::lock_guard<std::mutex> lock(mutex_);
    exit_class_ = std::move(exit_class);
}

void RunEvidenceAccumulator::SetDeviceLost(bool device_lost) {
    std::lock_guard<std::mutex> lock(mutex_);
    device_lost_ = device_lost;
}

void RunEvidenceAccumulator::SetFault(std::string fault) {
    std::lock_guard<std::mutex> lock(mutex_);
    fault_ = std::move(fault);
}

void RunEvidenceAccumulator::SetInputPresent(bool present) {
    std::lock_guard<std::mutex> lock(mutex_);
    input_present_ = present;
}

void RunEvidenceAccumulator::SetInputEvidenceJson(std::string json) {
    std::lock_guard<std::mutex> lock(mutex_);
    input_json_ = std::move(json);
}

void RunEvidenceAccumulator::SetAudioPresent(bool present) {
    std::lock_guard<std::mutex> lock(mutex_);
    audio_present_ = present;
}

void RunEvidenceAccumulator::SetAudioEvidenceJson(std::string json) {
    std::lock_guard<std::mutex> lock(mutex_);
    audio_json_ = std::move(json);
}

void RunEvidenceAccumulator::SetSaveEvidenceJson(std::string json) {
    std::lock_guard<std::mutex> lock(mutex_);
    save_json_ = std::move(json);
}

void RunEvidenceAccumulator::SetMemoryBudgetBytes(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.memory_budget_bytes = bytes;
}

void RunEvidenceAccumulator::SetDedicatedVideoMemoryBytes(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.dedicated_video_memory_bytes = bytes;
}

void RunEvidenceAccumulator::SetAdapter(std::string adapter) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.adapter = std::move(adapter);
    record_.adapter = config_.adapter;
    record_.has_adapter = !config_.adapter.empty();
}

void RunEvidenceAccumulator::SetHostClass(std::string host_class) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.host_class = std::move(host_class);
    record_.host_class = config_.host_class;
    record_.has_host_class = !config_.host_class.empty();
}

void RunEvidenceAccumulator::SetDate(std::string date) {
    std::lock_guard<std::mutex> lock(mutex_);
    record_.has_date = !date.empty();
    record_.date = std::move(date);
}

void RunEvidenceAccumulator::SetRunnerVersion(std::string runner_version) {
    std::lock_guard<std::mutex> lock(mutex_);
    record_.has_runner_version = !runner_version.empty();
    record_.runner_version = std::move(runner_version);
}

void RunEvidenceAccumulator::SetBuildIdentity(const BuildIdentity& build) {
    std::lock_guard<std::mutex> lock(mutex_);
    record_.build = build;
}

double RunEvidenceAccumulator::first_frame_ms() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!first_frame_seen_ || !run_started_ || first_frame_us_ < run_start_us_) {
        return 0.0;
    }
    return static_cast<double>(first_frame_us_ - run_start_us_) / 1000.0;
}

RunEvidenceWindow RunEvidenceAccumulator::SustainedWindow() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return SustainedWindowLocked();
}

RunEvidenceWindow RunEvidenceAccumulator::SustainedWindowLocked() const {
    RunEvidenceWindow window;
    if (window_.empty()) {
        return window;
    }
    const int64_t newest_us = window_.back();
    if (!window_overflowed_) {
        window.frames = static_cast<uint64_t>(window_.size());
        if (window_.size() < 2u) {
            return window;
        }
        const int64_t span_us = newest_us - window_.front();
        if (span_us <= 0) {
            return window;
        }
        window.seconds = static_cast<double>(span_us) / 1000000.0;
        window.presented_fps = static_cast<double>(window_.size() - 1u) / window.seconds;
        return window;
    }
    // The timestamp buffer overflowed: the window is the last window_seconds
    // ending at the newest presented frame, and the presented-frame count is
    // the bucket ring's sum over that window, so frames the buffer evicted are
    // still counted.
    const int64_t window_us = static_cast<int64_t>(config_.window_seconds * 1000000.0);
    const int64_t earliest_us = std::min(first_frame_us_, newest_us);
    const int64_t start_us = std::max(earliest_us, newest_us - window_us);
    const int64_t span_us = newest_us - start_us;
    if (span_us <= 0) {
        return window;
    }
    uint64_t frames = 0;
    if (bucket_seen_ && !window_buckets_.empty()) {
        const int64_t ring_size = static_cast<int64_t>(window_buckets_.size());
        const int64_t oldest_bucket = WindowBucketIndex(start_us);
        const int64_t first_bucket = std::max(oldest_bucket, newest_bucket_ - ring_size + 1);
        for (int64_t b = first_bucket; b <= newest_bucket_; ++b) {
            frames += window_buckets_[WindowBucketSlot(b, ring_size)];
        }
    }
    window.frames = frames;
    window.seconds = static_cast<double>(span_us) / 1000000.0;
    if (frames >= 2u) {
        window.presented_fps = static_cast<double>(frames - 1u) / window.seconds;
    }
    return window;
}

RunEvidenceRecord RunEvidenceAccumulator::BuildRecord() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return BuildRecordLocked();
}

RunEvidenceRecord RunEvidenceAccumulator::BuildRecordLocked() const {
    RunEvidenceRecord record;
    record.title_id = config_.title_id;
    record.tier = config_.tier;
    record.host_class = config_.host_class;
    record.adapter = config_.adapter;
    record.has_host_class = !config_.host_class.empty();
    record.has_adapter = !config_.adapter.empty();
    record.has_date = !record_.date.empty();
    record.date = record_.date;
    record.has_runner_version = !record_.runner_version.empty();
    record.runner_version = record_.runner_version;
    record.build = record_.build;
    // Issue #1202: the loaded shim's bounded top-N probe slot hits, empty when
    // no probe was called or no shim is loaded.
    record.probe_slots = runtime::QueryLoadedVtableProbeSlots();
    record.boot_has_exit_class = true;
    record.boot_exit_class = exit_class_;
    record.boot_has_frames_presented = true;
    record.boot_frames_presented = frames_presented_;
    record.boot_has_device_lost = true;
    record.boot_device_lost = device_lost_;
    record.boot_fault = fault_;
    const RunEvidenceWindow window = SustainedWindowLocked();
    record.presented_fps = window.presented_fps;
    record.sustained_seconds = window.seconds;
    // Issue #741: the pacing sample over the retained timestamps: the periods
    // between consecutive retained frames. Absent until two retained frames
    // span a positive interval.
    if (window_.size() >= 2u) {
        std::vector<FrameLogSample> pacing_samples;
        pacing_samples.reserve(window_.size() - 1u);
        for (size_t index = 1; index < window_.size(); ++index) {
            FrameLogSample sample;
            sample.cpu_us = static_cast<uint64_t>(window_[index] - window_[index - 1]);
            pacing_samples.push_back(sample);
        }
        const FramePeriodStatistics period = SummarizeFramePeriods(pacing_samples);
        const double pacing_seconds =
            static_cast<double>(window_.back() - window_.front()) / 1000000.0;
        if (period.frames > 0u && pacing_seconds > 0.0) {
            record.has_pacing = true;
            record.pacing_p95_us = period.p95_us;
            record.pacing_p99_us = period.p99_us;
            record.pacing_hitches = period.hitches;
            record.pacing_frames = static_cast<uint64_t>(period.frames);
            record.pacing_seconds = pacing_seconds;
            if (period.gpu_frames > 0u) {
                record.has_pacing_gpu_p95 = true;
                record.pacing_gpu_p95_us = period.gpu_p95_us;
            }
        }
    }
    record.input_present = input_present_;
    record.input_json = input_json_;
    record.audio_present = audio_present_;
    record.audio_json = audio_json_;
    if (!save_json_.empty()) {
        record.has_save = true;
        record.save_json = save_json_;
    } else if (save_evidence::SaveEvidenceArmed()) {
        // The save shim runs in its own module; its counters reach this
        // snapshot through the process-shared page.
        record.has_save = true;
        record.save_json =
            save_evidence::FormatSaveEvidenceJson(save_evidence::SnapshotSaveEvidence());
    }
    record.memory_measured = memory_measured_;
    record.has_peak_commit = memory_measured_;
    record.peak_commit_bytes = peak_private_commit_bytes_;
    record.has_budget = config_.memory_budget_bytes > 0;
    record.budget_bytes = config_.memory_budget_bytes;
    if (memory_measured_) {
        record.has_rss = true;
        record.rss_bytes = rss_bytes_;
        record.has_peak_rss = true;
        record.peak_rss_bytes = peak_rss_bytes_;
        record.has_commit = true;
        record.commit_bytes = commit_bytes_;
        record.has_tracked_gpu = true;
        record.tracked_gpu_bytes = tracked_gpu_bytes_;
        record.has_peak_tracked_gpu = true;
        record.peak_tracked_gpu_bytes = peak_tracked_gpu_bytes_;
        const gpu::MemoryBudgetPolicy policy =
            gpu::MemoryBudgetPolicyForDevice(config_.dedicated_video_memory_bytes);
        gpu::MemoryBudgetUsage usage;
        usage.rss_bytes = rss_bytes_;
        usage.peak_rss_bytes = peak_rss_bytes_;
        usage.commit_bytes = commit_bytes_;
        usage.peak_commit_bytes = peak_private_commit_bytes_;
        usage.tracked_gpu_bytes = tracked_gpu_bytes_;
        usage.peak_tracked_gpu_bytes = peak_tracked_gpu_bytes_;
        const gpu::MemoryBudgetMeasurement measured = gpu::EvaluateMemoryBudget(usage, policy);
        record.has_band = true;
        record.band = gpu::VramBandName(measured.band);
        record.has_budget_status = true;
        record.budget_status = gpu::MemoryBudgetStatusName(measured.overall);
        record.has_rss_status = true;
        record.rss_status = gpu::MemoryBudgetStatusName(measured.rss);
        record.commit_status = gpu::MemoryBudgetStatusName(measured.commit);
        record.has_gpu_status = true;
        record.gpu_status = gpu::MemoryBudgetStatusName(measured.gpu);
        record.rss_budget_bytes = measured.limits.rss_bytes;
        record.commit_budget_bytes = measured.limits.commit_bytes;
        record.gpu_budget_bytes = measured.limits.gpu_bytes;
        if (memory_samples_ >= 2) {
            const MemoryGrowthReport growth = growth_.Report();
            record.has_growth = true;
            record.growth_samples = growth.samples;
            record.growth_detected = growth.growth_detected;
            record.rss_drift_bytes = growth.rss.drift_bytes;
            record.commit_drift_bytes = growth.commit.drift_bytes;
            record.gpu_drift_bytes = growth.tracked_gpu.drift_bytes;
        }
    }
    return record;
}

std::string RunEvidenceAccumulator::RecordJson() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return RunEvidenceRecordJson(BuildRecordLocked());
}

// ---------------------------------------------------------------------------
// The live session armed by BLACKWALL_EVIDENCE_OUT
// ---------------------------------------------------------------------------

const char* RunEvidenceExitClassForBootStatus(const Status& status) {
    if (status.ok()) {
        return kRunEvidenceExitClean;
    }
    if (status.code == StatusCode::DeviceError) {
        if (status.message.find("did not exit within") != std::string::npos) {
            return kRunEvidenceExitGuestTimeout;
        }
        if (status.message.find("non-zero code") != std::string::npos) {
            return kRunEvidenceExitGuestNonZero;
        }
    }
    return kRunEvidenceExitBootError;
}

const char* RunEvidenceExitClassForChildExit(bool timed_out, int exit_code,
                                             bool frame_stall_armed) {
    if (timed_out) return kRunEvidenceExitGuestTimeout;
    if (exit_code == 0) return kRunEvidenceExitClean;
    if (frame_stall_armed &&
        runtime::BootCodeNamesFrameStall(static_cast<uint32_t>(exit_code))) {
        return kRunEvidenceExitStall;
    }
    return kRunEvidenceExitGuestNonZero;
}

namespace {

Json* MutableMember(Json* object, const char* key) {
    if (object == nullptr || object->type != Json::Type::kObject) return nullptr;
    for (auto& member : object->members) {
        if (member.first == key) return &member.second;
    }
    return nullptr;
}

bool ChildWroteInputCounters(const input::InputEvidenceSnapshot& snapshot) {
    if (snapshot.present) return true;
    for (uint32_t k = 0; k < input::kInputEvidenceKindCount; ++k) {
        const input::InputKindCounts& counts = snapshot.counts[k];
        if (counts.devices_connected != 0 || counts.polls != 0 || counts.readings != 0 ||
            counts.changes != 0 || counts.disconnects != 0) {
            return true;
        }
    }
    return false;
}

bool ChildWroteSaveCounters(const save_evidence::SaveEvidenceSnapshot& snapshot) {
    return snapshot.present || snapshot.write_count != 0 || snapshot.readback_count != 0 ||
           snapshot.bytes_written != 0 || snapshot.sequence != 0 || snapshot.readback_ok ||
           snapshot.restart_ok || snapshot.ledger_ignored != 0 || !snapshot.key.empty();
}

void LogChildRecordNotFinalized(const char* reason) {
    std::fprintf(stderr, "[Blackwall][run-evidence] child record not finalized: %s\n", reason);
    std::fflush(stderr);
}

}  // namespace

// Issue #1228: the named refusal line the bounded boot writes into the run's
// boot log when its child job object could not be created, configured or
// assigned. The line names the stage and the Win32 error; the run evidence
// record layout stays the one it was before.
std::string FormatRunEvidenceChildJobRefusal(const char* stage, unsigned long error) {
    std::string line = "[Blackwall][child-job] skipped reason=";
    line += kRunEvidenceChildJobRefusalReason;
    line += " stage=";
    line += (stage != nullptr && stage[0] != '\0') ? stage : "unknown";
    line += " error=";
    line += std::to_string(error);
    return line;
}

bool FinalizeChildRunEvidenceRecord(const std::string& record_path,
                                    const std::string& exit_class,
                                    const runtime::ChildRunStateSnapshot& child_run_state) {
    if (record_path.empty()) return false;
    std::string text;
    if (!ReadTextFile(std::filesystem::path(record_path), &text)) {
        return false;
    }
    Json doc;
    std::string parse_error;
    if (!Json::Parse(text, &doc, &parse_error) || doc.type != Json::Type::kObject) {
        LogChildRecordNotFinalized("document is not a JSON object");
        return false;
    }
    std::string schema;
    if (!StringMember(&doc, "schema", &schema) || schema != kRunEvidenceSchema) {
        LogChildRecordNotFinalized("schema is not the run evidence schema");
        return false;
    }
    Json* boot = MutableMember(&doc, "boot_report");
    if (boot == nullptr || boot->type != Json::Type::kObject) {
        LogChildRecordNotFinalized("boot_report is missing or not an object");
        return false;
    }
    std::string existing_class;
    const Json* existing = Member(boot, "exit_class");
    if (existing == nullptr || existing->type != Json::Type::kString) {
        LogChildRecordNotFinalized("boot_report.exit_class is missing or not a string");
        return false;
    }
    existing_class = existing->text;
    if (!existing_class.empty() && existing_class != kRunEvidenceExitUnknown) {
        // The record already carries a determined exit class: leave it alone.
        return false;
    }
    boot->Set("exit_class", Json::MakeString(exit_class.empty() ? std::string(kRunEvidenceExitUnknown)
                                                                : exit_class));
    if (child_run_state.present) {
        const input::InputEvidenceSnapshot input_snapshot =
            input::SnapshotInputEvidenceForChild(child_run_state);
        if (ChildWroteInputCounters(input_snapshot)) {
            Json input_doc;
            if (Json::Parse(input::FormatInputEvidenceJson(input_snapshot), &input_doc,
                            &parse_error) &&
                input_doc.type == Json::Type::kObject) {
                doc.Set("input", std::move(input_doc));
            }
        }
        const save_evidence::SaveEvidenceSnapshot save_snapshot =
            save_evidence::SnapshotSaveEvidenceForChild(child_run_state);
        if (ChildWroteSaveCounters(save_snapshot)) {
            Json save_doc;
            if (Json::Parse(save_evidence::FormatSaveEvidenceJson(save_snapshot), &save_doc,
                            &parse_error) &&
                save_doc.type == Json::Type::kObject) {
                doc.Set("save", std::move(save_doc));
            }
        }
    }
    std::string out = doc.Dump();
    out.push_back('\n');
    const AtomicWriteOutcome outcome =
        WriteFileAtomicWithRetry(record_path, out.data(), out.size());
    if (!outcome.ok) {
        LogChildRecordNotFinalized("record could not be rewritten atomically");
        return false;
    }
    return true;
}

// Issue #744: the process-wide device-lost flag and fault line.
void NoteRunEvidenceDeviceLost(const char* fault_line) {
    const char* out_path = std::getenv(kRunEvidenceOutSwitchName);
    if (out_path == nullptr || out_path[0] == '\0') {
        return;
    }
    SharedDeviceLost* page = SharedDeviceLostPage();
    const bool first = page->claimed.exchange(1u, std::memory_order_acq_rel) == 0u;
    if (first) {
        size_t length = 0;
        if (fault_line != nullptr) {
            while (length + 1 < kRunEvidenceFaultLineCapacity && fault_line[length] != '\0') {
                if (fault_line[length] == '\r' || fault_line[length] == '\n') {
                    break;
                }
                page->fault[length] = fault_line[length];
                ++length;
            }
        }
        page->fault[length] = '\0';
        page->length.store(static_cast<uint32_t>(length), std::memory_order_release);
    }
    page->lost.store(1u, std::memory_order_release);
}

bool RunEvidenceDeviceLostObserved() {
    return SharedDeviceLostPage()->lost.load(std::memory_order_acquire) != 0u;
}

std::string RunEvidenceDeviceLostFaultLine() {
    SharedDeviceLost* page = SharedDeviceLostPage();
    if (page->lost.load(std::memory_order_acquire) == 0u) {
        return {};
    }
    uint32_t length = page->length.load(std::memory_order_acquire);
    if (length >= kRunEvidenceFaultLineCapacity) {
        length = static_cast<uint32_t>(kRunEvidenceFaultLineCapacity - 1);
    }
    return std::string(page->fault, page->fault + length);
}

void ResetRunEvidenceDeviceLost() {
    SharedDeviceLost* page = SharedDeviceLostPage();
    page->claimed.store(0u, std::memory_order_relaxed);
    page->length.store(0u, std::memory_order_relaxed);
    page->fault[0] = '\0';
    page->lost.store(0u, std::memory_order_release);
}

RunEvidenceSession::RunEvidenceSession(RunEvidenceConfig config, std::string output_path)
    : accumulator_(std::move(config)), output_path_(std::move(output_path)) {}

RunEvidenceSession::~RunEvidenceSession() {
    bool finished = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        finished = finished_;
    }
    if (finished || !observed()) {
        // A run that never closed a frame writes no record, so a module that
        // merely created the session cannot overwrite another module's record.
        return;
    }
    // Fallback only: the runner did not call Finish for this session. The
    // record still states the class the runner published for this process, or
    // `unknown` when it published none; the destructor never claims `clean` on
    // its own.
    std::string exit_class = kRunEvidenceExitUnknown;
    if (const char* published = std::getenv(kRunEvidenceExitClassSwitchName)) {
        if (published[0] != '\0') {
            exit_class = published;
        }
    }
    (void)Finish(exit_class);
}

bool RunEvidenceSession::observed() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return accumulator_.frames_presented() + accumulator_.frames_refused() > 0u;
}

void RunEvidenceSession::MarkRunStart(int64_t timestamp_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (finished_ || run_started_) {
        return;
    }
    run_started_ = true;
    accumulator_.MarkRunStart(timestamp_us);
}

void PublishRunEvidenceDedicatedVideoMemoryBytes(uint64_t bytes) {
    const char* out_path = std::getenv(kRunEvidenceOutSwitchName);
    if (out_path == nullptr || out_path[0] == '\0') {
        return;
    }
    const std::string value = std::to_string(bytes);
#if defined(_WIN32)
    _putenv_s(kRunEvidenceDedicatedVramSwitchName, value.c_str());
#else
    setenv(kRunEvidenceDedicatedVramSwitchName, value.c_str(), 1);
#endif
}

std::string RunEvidenceCurrentDateUtc(std::string* out) {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
#if defined(_WIN32)
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    char buffer[16];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &utc);
    *out = buffer;
    return buffer;
}

void RunEvidenceSession::SetDedicatedVideoMemoryBytes(uint64_t bytes) {
    accumulator_.SetDedicatedVideoMemoryBytes(bytes);
}

namespace {

// Issue #1015: the process-wide live session and the switch set it was built
// from. A repeated in-process boot either calls ResetRunEvidenceSession or
// changes the switches, and either way the cached session is dropped and a new
// one is armed from the current switches instead of keeping the first boot's
// session for the life of the process.
std::mutex g_env_session_mutex;
std::unique_ptr<RunEvidenceSession> g_env_session;
std::string g_env_session_key;

std::string RunEvidenceEnvironmentKey(const char* out_path, const char* title,
                                      const char* tier, const char* budget,
                                      const char* vram) {
    std::string key;
    const auto append = [&key](const char* value) {
        if (value != nullptr) key += value;
        key.push_back('\0');
    };
    append(out_path);
    append(title);
    append(tier);
    append(budget);
    append(vram);
    return key;
}

}  // namespace

void ResetRunEvidenceSession() {
    std::lock_guard<std::mutex> lock(g_env_session_mutex);
    g_env_session.reset();
    g_env_session_key.clear();
}

RunEvidenceSession* RunEvidenceSession::FromEnvironment() {
    // The switches are read once per session: a run either writes one record or
    // none. With BLACKWALL_EVIDENCE_OUT unset no session exists, and any
    // session an earlier in-process boot armed is dropped so the next boot
    // reads its own switches.
    std::lock_guard<std::mutex> lock(g_env_session_mutex);
    const char* out_path = std::getenv(kRunEvidenceOutSwitchName);
    if (out_path == nullptr || out_path[0] == '\0') {
        g_env_session.reset();
        g_env_session_key.clear();
        return nullptr;
    }
    const char* title = std::getenv(kRunEvidenceTitleIdSwitchName);
    const char* tier_text = std::getenv(kRunEvidenceTierSwitchName);
    const char* budget_text = std::getenv(kRunEvidenceBudgetSwitchName);
    const char* vram_text = std::getenv(kRunEvidenceDedicatedVramSwitchName);
    const std::string key =
        RunEvidenceEnvironmentKey(out_path, title, tier_text, budget_text, vram_text);
    if (g_env_session != nullptr && g_env_session_key == key) {
        return g_env_session.get();
    }
    // A different switch set (or no session yet): drop the previous session
    // first. Its destructor still writes the fallback record of a session that
    // observed frames and was never finished, so an earlier boot is not lost.
    g_env_session.reset();
    g_env_session_key.clear();
    if (title == nullptr || title[0] == '\0') {
        std::fprintf(stderr,
                     "[Blackwall][run-evidence] no record written: %s is unset\n",
                     kRunEvidenceTitleIdSwitchName);
        std::fflush(stderr);
        return nullptr;
    }
    RunEvidenceConfig config;
    config.title_id = title;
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
    uint64_t budget = 0;
    if (budget_text != nullptr && budget_text[0] != '\0' &&
        ParseDecimalUint64(budget_text, &budget)) {
        config.memory_budget_bytes = budget;
    }
    uint64_t dedicated_vram = 0;
    if (vram_text != nullptr && vram_text[0] != '\0' &&
        ParseDecimalUint64(vram_text, &dedicated_vram)) {
        config.dedicated_video_memory_bytes = dedicated_vram;
    }
    g_env_session = std::make_unique<RunEvidenceSession>(std::move(config), out_path);
    g_env_session_key = key;
    return g_env_session.get();
}

void RunEvidenceSession::OnPresent(int64_t timestamp_us, bool presented) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (finished_) {
        return;
    }
    accumulator_.RecordPacerFrame(timestamp_us, presented);
    SampleMemoryIfDueLocked(timestamp_us);
}

void RunEvidenceSession::SampleMemoryIfDue(int64_t timestamp_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    SampleMemoryIfDueLocked(timestamp_us);
}

void RunEvidenceSession::SampleMemoryIfDueLocked(int64_t timestamp_us) {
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

bool RunEvidenceSession::Finish(const std::string& exit_class, bool device_lost,
                                const std::string& fault) {
    std::lock_guard<std::mutex> lock(mutex_);
    return FinishInternalLocked(exit_class, device_lost, fault, nullptr, true);
}

// Issue #925: the shared finalization used by Finish and the termination flush.
// `memory_sample` is folded when supplied; otherwise `take_live_memory_sample`
// decides whether a live host reading is taken, so the terminating paths can
// pass the reading they observed and the normal Finish keeps its sampling.
bool RunEvidenceSession::FinishInternal(const std::string& exit_class, bool device_lost,
                                        const std::string& fault,
                                        const MemoryTelemetry* memory_sample,
                                        bool take_live_memory_sample) {
    std::lock_guard<std::mutex> lock(mutex_);
    return FinishInternalLocked(exit_class, device_lost, fault, memory_sample,
                                take_live_memory_sample);
}

bool RunEvidenceSession::FinishInternalLocked(const std::string& exit_class, bool device_lost,
                                              const std::string& fault,
                                              const MemoryTelemetry* memory_sample,
                                              bool take_live_memory_sample) {
    if (finished_) {
        return wrote_;
    }
    finished_ = true;
    // The exit class comes from the runner that observed the run: `clean` only
    // for a clean guest exit, the guest's own failure class otherwise, and
    // `unknown` when no class reached the session. The record never claims a
    // clean exit the runner did not state.
    accumulator_.SetExitClass(exit_class.empty() ? std::string(kRunEvidenceExitUnknown)
                                                 : exit_class);
    // Issue #744: a device loss the trap or the present path recorded in the
    // process-wide state reaches the record from whichever module finishes the
    // session, and the first recorded fault line fills `fault` when the caller
    // passed none.
    const bool lost = device_lost || RunEvidenceDeviceLostObserved();
    std::string fault_line = fault;
    if (fault_line.empty()) {
        fault_line = RunEvidenceDeviceLostFaultLine();
    }
    accumulator_.SetDeviceLost(lost);
    if (!fault_line.empty()) {
        accumulator_.SetFault(std::move(fault_line));
    }
    // Issue #744: fold the armed input and audio evidence documents. A missing
    // or malformed document leaves the member at its default and never blocks
    // the record from being written.
    bool input_present = false;
    std::string input_json;
    if (FoldArmedEvidenceDocument(input::kInputEvidenceSwitchName, output_path_,
                                  kRunEvidenceInputFile, kRunEvidenceInputSchema, &input_present,
                                  &input_json)) {
        accumulator_.SetInputPresent(input_present);
        accumulator_.SetInputEvidenceJson(std::move(input_json));
    }
    bool audio_present = false;
    std::string audio_json;
    if (FoldArmedEvidenceDocument(kRunEvidenceAudioEvidenceSwitchName, output_path_,
                                  kRunEvidenceAvSyncFile, kRunEvidenceAvSyncSchema, &audio_present,
                                  &audio_json)) {
        accumulator_.SetAudioPresent(audio_present);
        accumulator_.SetAudioEvidenceJson(std::move(audio_json));
    }
    // Issue #941: the live writer states host_class and adapter from config
    // (set from the boot probe adapter description and Stage 4 classifier), the
    // UTC date and the runner version banner. Each is emitted only when set.
    std::string date;
    RunEvidenceCurrentDateUtc(&date);
    accumulator_.SetDate(std::move(date));
    accumulator_.SetRunnerVersion(std::string(blackwall::kVersionBanner));
    accumulator_.SetBuildIdentity(blackwall::CurrentBuildIdentity());
    if (memory_sample != nullptr) {
        accumulator_.SampleMemory(*memory_sample);
    } else if (take_live_memory_sample) {
        accumulator_.SampleMemory(SampleMemoryTelemetry());
    }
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
                 "[Blackwall][run-evidence] wrote record title_id=%s tier=%s exit_class=%s "
                 "frames_presented=%llu peak_commit_bytes=%llu\n",
                 accumulator_.config().title_id.c_str(),
                 bench::PlayabilityTierName(accumulator_.config().tier),
                 exit_class.empty() ? kRunEvidenceExitUnknown : exit_class.c_str(),
                 static_cast<unsigned long long>(accumulator_.frames_presented()),
                 static_cast<unsigned long long>(accumulator_.peak_private_commit_bytes()));
    std::fflush(stderr);
    return true;
}

// Issue #925: finalize the live session from a terminating path. The session
// is idempotent with Finish, so a run writes one record whichever path reaches
// it first. A second flush only answers whether the record reached the file.
bool RunEvidenceSession::FlushOnExit(const RunEvidenceExitFlush& observation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (finished_) {
        return wrote_;
    }
    if (observation.observed_frames_presented > 0) {
        accumulator_.NoteObservedFramesPresented(observation.observed_frames_presented);
    }
    const MemoryTelemetry* supplied =
        observation.has_memory_sample ? &observation.memory_sample : nullptr;
    return FinishInternalLocked(observation.exit_class, observation.device_lost,
                                observation.fault, supplied, false);
}

bool FlushRunEvidenceOnExit(const RunEvidenceExitFlush& observation) {
    const char* out_path = std::getenv(kRunEvidenceOutSwitchName);
    if (out_path == nullptr || out_path[0] == '\0') {
        return false;
    }
    RunEvidenceSession* session = RunEvidenceSession::FromEnvironment();
    if (session == nullptr) {
        return false;
    }
    return session->FlushOnExit(observation);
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
    // Issue #941: the optional matrix key members the boot report may state.
    // The boot-report reader tolerates unknown members, so these are read
    // additively and left absent when the file does not carry them.
    if (StringMember(&boot_doc, "runner_version", &record.runner_version)) {
        record.has_runner_version = !record.runner_version.empty();
    }
    if (StringMember(&boot_doc, "host_class", &record.host_class)) {
        record.has_host_class = !record.host_class.empty();
    }
    if (StringMember(&boot_doc, "adapter", &record.adapter)) {
        record.has_adapter = !record.adapter.empty();
    }
    if (StringMember(&boot_doc, "date", &record.date)) {
        record.has_date = !record.date.empty();
    }
    // Issue #1202: the optional bounded top-N unnamed probe slot hits the boot
    // report carries, read additively; a boot report without the member leaves
    // the record with no probe_slots member.
    if (const Json* probe_slots = Member(&boot_doc, "probe_slots")) {
        if (probe_slots->type != Json::Type::kArray) {
            return Refuse(std::string("invalid artifact ") + kRunEvidenceBootReportFile +
                          ": boot_report.probe_slots is not an array");
        }
        for (const Json& item : probe_slots->array) {
            if (item.type != Json::Type::kObject) {
                return Refuse(std::string("invalid artifact ") + kRunEvidenceBootReportFile +
                              ": boot_report.probe_slots carries a non-object entry");
            }
            const Json* descriptor = Member(&item, "descriptor");
            if (descriptor == nullptr || descriptor->type != Json::Type::kString ||
                descriptor->text.empty()) {
                return Refuse(std::string("invalid artifact ") + kRunEvidenceBootReportFile +
                              ": boot_report.probe_slots entry has no descriptor string");
            }
            uint64_t calls = 0;
            if (!CountMember(&item, "calls", &calls) || calls == 0) {
                return Refuse(std::string("invalid artifact ") + kRunEvidenceBootReportFile +
                              ": boot_report.probe_slots entry has no whole positive calls "
                              "count");
            }
            if (record.probe_slots.size() < gpu::d3d12x::kVtableProbeSlotTopN) {
                gpu::d3d12x::VtableProbeSlotHit hit;
                hit.descriptor = descriptor->text;
                hit.calls = calls;
                record.probe_slots.push_back(hit);
            }
        }
    }
    // Issue #1105: the build identity the boot report carries, read
    // additively; a boot report without it leaves the member absent.
    if (const Json* build = Member(&boot_doc, "build")) {
        if (build->type == Json::Type::kObject) {
            BuildIdentity identity;
            identity.present = true;
            if (StringMember(build, "commit", &identity.commit)) {
                BoolMember(build, "dirty", &identity.dirty);
                StringMember(build, "build_type", &identity.build_type);
                StringMember(build, "compiler", &identity.compiler);
                StringMember(build, "date", &identity.date);
                if (!identity.commit.empty()) record.build = std::move(identity);
            }
        }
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
    // Issue #741: derive the frame-pacing statistics from the frame log's
    // periods. Use the hitch threshold the log's own summary was taken at when
    // it carries one, the frame log default otherwise. A log with no frame
    // records has no period statistics, so `pacing` stays absent instead of
    // being zero-filled.
    const uint64_t hitch_threshold =
        session.present ? session.period.hitch_threshold_us : kFrameLogHitchThresholdUs;
    const FramePeriodStatistics period = SummarizeFramePeriods(samples, hitch_threshold);
    if (period.frames > 0u && seconds > 0.0) {
        record.has_pacing = true;
        record.pacing_p95_us = period.p95_us;
        record.pacing_p99_us = period.p99_us;
        record.pacing_hitches = static_cast<uint64_t>(period.hitches);
        record.pacing_frames = static_cast<uint64_t>(period.frames);
        record.pacing_seconds = seconds;
        if (period.gpu_frames > 0u) {
            record.has_pacing_gpu_p95 = true;
            record.pacing_gpu_p95_us = period.gpu_p95_us;
        }
    }

    // 4. av-sync.json: the audio and video sync evidence (audio_present),
    //    passed through whole as the record's audio member. Issue #923 arms the
    //    live AV-sync producer to this file from --run-dir, so a boot that
    //    observed a frame or audio pass writes it; when it is absent (no
    //    observed event, or an explicit caller path took the document) the
    //    record's audio member states present false and the verifier fails
    //    audio_present naming audio absence. A present but malformed file is
    //    still refused.
    {
        const std::filesystem::path av_path = root / kRunEvidenceAvSyncFile;
        if (std::filesystem::exists(av_path, ec) && !ec) {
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
        }
    }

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

    // 6. save.json: the save evidence (save_present). Required like every
    //    other artifact: a missing, truncated or malformed file is refused
    //    naming the file and the criterion, never zero-filled. The document
    //    is passed through whole as the record's `save` member.
    if (!LoadArtifact(root, kRunEvidenceSaveFile, "save_present", &text, &refused)) {
        return refused;
    }
    Json save_doc;
    if (!ParseTaggedObject(kRunEvidenceSaveFile, text, kRunEvidenceSaveSchema, &save_doc,
                           &refused)) {
        return refused;
    }
    {
        const auto refuse_save = [](const char* why) {
            return Refuse(std::string("invalid artifact ") + kRunEvidenceSaveFile + ": " + why);
        };
        std::string save_key;
        if (!StringMember(&save_doc, "key", &save_key)) {
            return refuse_save("key is missing or not a string");
        }
        if (!save_key.empty() && IsPathLike(save_key)) {
            return refuse_save("key carries a path or whitespace");
        }
        const auto is_bool = [&save_doc](const char* key) {
            bool value = false;
            return BoolMember(&save_doc, key, &value);
        };
        const auto is_count = [&save_doc](const char* key) {
            uint64_t value = 0;
            return CountMember(&save_doc, key, &value);
        };
        if (!is_bool("present") || !is_count("write_count") ||
            !is_count("readback_count") || !is_count("bytes_written") ||
            !is_count("sequence") || !is_bool("readback_ok") || !is_bool("restart_ok")) {
            return refuse_save("a required member is missing or has the wrong type");
        }
        // Issue #835: additive members an older save.json does not carry. When
        // present they must hold the documented type and value.
        if (const Json* scope = Member(&save_doc, "restart_scope")) {
            if (scope->type != Json::Type::kString ||
                (scope->text != save_evidence::kSaveRestartScopeProcess &&
                 scope->text != save_evidence::kSaveRestartScopeCrossProcess)) {
                return refuse_save("restart_scope is not process or cross_process");
            }
        }
        if (Member(&save_doc, "ledger_ignored") != nullptr && !is_count("ledger_ignored")) {
            return refuse_save("ledger_ignored is not a whole count");
        }
    }
    record.has_save = true;
    record.save_json = save_doc.Dump();

    // 7. memory.json: the memory measurement (memory_headroom). A measured run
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
        uint64_t dedicated_vram = 0;
        const auto optional_count = [&](const char* key, bool* has, uint64_t* value) -> bool {
            if (Member(&memory_doc, key) == nullptr) {
                return true;
            }
            if (!CountMember(&memory_doc, key, value)) {
                return false;
            }
            *has = true;
            return true;
        };
        if (!optional_count("rss_bytes", &record.has_rss, &record.rss_bytes) ||
            !optional_count("peak_rss_bytes", &record.has_peak_rss, &record.peak_rss_bytes) ||
            !optional_count("commit_bytes", &record.has_commit, &record.commit_bytes) ||
            !optional_count("tracked_gpu_bytes", &record.has_tracked_gpu,
                            &record.tracked_gpu_bytes) ||
            !optional_count("peak_tracked_gpu_bytes", &record.has_peak_tracked_gpu,
                            &record.peak_tracked_gpu_bytes)) {
            return Refuse(std::string("invalid artifact ") + kRunEvidenceMemoryFile +
                          ": an optional memory count has the wrong type");
        }
        bool has_dedicated = false;
        if (!optional_count("dedicated_video_memory_bytes", &has_dedicated, &dedicated_vram)) {
            return Refuse(std::string("invalid artifact ") + kRunEvidenceMemoryFile +
                          ": memory.dedicated_video_memory_bytes is not a whole count");
        }
        // Issue #935: carry the optional growth object into the record's memory
        // section. A single-sample document has none and keeps today's shape.
        if (const Json* growth = Member(&memory_doc, "growth")) {
            if (growth->type != Json::Type::kObject) {
                return Refuse(std::string("invalid artifact ") + kRunEvidenceMemoryFile +
                              ": memory.growth is not an object");
            }
            uint64_t growth_samples = 0;
            bool growth_detected = false;
            if (!CountMember(growth, "samples", &growth_samples)) {
                return Refuse(std::string("invalid artifact ") + kRunEvidenceMemoryFile +
                              ": memory.growth.samples is missing or not a whole count");
            }
            if (!BoolMember(growth, "growth_detected", &growth_detected)) {
                return Refuse(std::string("invalid artifact ") + kRunEvidenceMemoryFile +
                              ": memory.growth.growth_detected is missing or not a boolean");
            }
            int64_t rss_drift = 0;
            int64_t commit_drift = 0;
            int64_t gpu_drift = 0;
            const auto optional_signed = [&](const char* key, int64_t* value) -> bool {
                if (Member(growth, key) == nullptr) {
                    return true;
                }
                return SignedCountMember(growth, key, value);
            };
            if (!optional_signed("rss_drift_bytes", &rss_drift) ||
                !optional_signed("commit_drift_bytes", &commit_drift) ||
                !optional_signed("gpu_drift_bytes", &gpu_drift)) {
                return Refuse(std::string("invalid artifact ") + kRunEvidenceMemoryFile +
                              ": memory.growth drift bytes is not a signed whole count");
            }
            bool has_window = false;
            double window_seconds = 0.0;
            if (const Json* window = Member(growth, "window_seconds")) {
                if (window->type != Json::Type::kNumber || !std::isfinite(window->number) ||
                    window->number < 0.0) {
                    return Refuse(std::string("invalid artifact ") + kRunEvidenceMemoryFile +
                                  ": memory.growth.window_seconds is not a non-negative number");
                }
                has_window = true;
                window_seconds = window->number;
            }
            record.has_growth = true;
            record.growth_samples = growth_samples;
            record.growth_detected = growth_detected;
            record.rss_drift_bytes = rss_drift;
            record.commit_drift_bytes = commit_drift;
            record.gpu_drift_bytes = gpu_drift;
            record.has_growth_window = has_window;
            record.growth_window_seconds = window_seconds;
        }
        const gpu::MemoryBudgetPolicy policy = gpu::MemoryBudgetPolicyForDevice(dedicated_vram);
        gpu::MemoryBudgetUsage usage;
        usage.rss_bytes = record.rss_bytes;
        usage.peak_rss_bytes = record.peak_rss_bytes;
        usage.commit_bytes = record.commit_bytes;
        usage.peak_commit_bytes = record.peak_commit_bytes;
        usage.tracked_gpu_bytes = record.tracked_gpu_bytes;
        usage.peak_tracked_gpu_bytes = record.peak_tracked_gpu_bytes;
        const gpu::MemoryBudgetMeasurement measured = gpu::EvaluateMemoryBudget(usage, policy);
        record.has_band = true;
        record.band = gpu::VramBandName(measured.band);
        // Issue #582 review B1: a pre-#582 memory.json carries only peak
        // commit, so absent RSS and tracked GPU metrics are not emitted as
        // pass. The overall status is the worst of the emitted metrics only.
        const bool rss_present = record.has_rss || record.has_peak_rss;
        const bool gpu_present = record.has_tracked_gpu || record.has_peak_tracked_gpu;
        record.has_budget_status = true;
        record.has_rss_status = rss_present;
        record.has_gpu_status = gpu_present;
        if (rss_present) {
            record.rss_status = gpu::MemoryBudgetStatusName(measured.rss);
        }
        record.commit_status = gpu::MemoryBudgetStatusName(measured.commit);
        if (gpu_present) {
            record.gpu_status = gpu::MemoryBudgetStatusName(measured.gpu);
        }
        gpu::MemoryBudgetStatus overall = measured.commit;
        if (rss_present) {
            overall = std::max(overall, measured.rss);
        }
        if (gpu_present) {
            overall = std::max(overall, measured.gpu);
        }
        record.budget_status = gpu::MemoryBudgetStatusName(overall);
        record.rss_budget_bytes = measured.limits.rss_bytes;
        record.commit_budget_bytes = measured.limits.commit_bytes;
        record.gpu_budget_bytes = measured.limits.gpu_bytes;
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
