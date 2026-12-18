// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/frame_log.h"
#include "blackwall/runtime/frame_log_session.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "blackwall/bench/statistics.h"

namespace blackwall {
namespace {

constexpr char kFlagsNone[] = "none";

std::string Unsigned(uint64_t value) { return std::to_string(value); }

// Session values are a no-space charset: no white space or control characters,
// because the session line is a comment whose tokens are split on single
// spaces. Rejecting them here keeps a written line unambiguous.
bool IsValidSessionValue(const std::string& value) {
    for (const char c : value) {
        if (c == ' ' || c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

std::string FlagsText(bool dropped, bool timeout) {
    if (!dropped && !timeout) return kFlagsNone;
    std::string text;
    if (dropped) text += "dropped";
    if (timeout) {
        if (!text.empty()) text += '+';
        text += "timeout";
    }
    return text;
}

bool ParseU64(const std::string& text, uint64_t* out) {
    if (text.empty()) return false;
    uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

// The header names its schema version ("blackwall-frame-log vN"). A reader
// accepts every version from kFrameLogMinReadVersion to kFrameLogVersion, so a
// v1 log written before issue #568 still reads; any other version is refused.
bool HeaderVersion(const std::string& line, uint32_t* version) {
    const std::string prefix = std::string(kFrameLogHeaderPrefix) + " v";
    if (line.rfind(prefix, 0) != 0) return false;
    uint64_t number = 0;
    if (!ParseU64(line.substr(prefix.size()), &number)) return false;
    if (number < kFrameLogMinReadVersion || number > kFrameLogVersion) return false;
    if (version) *version = static_cast<uint32_t>(number);
    return true;
}

// Splits on single spaces; an empty token from a doubled space is refused by the
// caller because a key comes out empty.
std::vector<std::string> SplitTokens(const std::string& line) {
    std::vector<std::string> tokens;
    size_t start = 0;
    while (start <= line.size()) {
        const size_t space = line.find(' ', start);
        const size_t end = space == std::string::npos ? line.size() : space;
        tokens.push_back(line.substr(start, end - start));
        if (space == std::string::npos) break;
        start = space + 1;
    }
    return tokens;
}

bool ParseRecordLine(const std::string& line, FrameLogSample* sample, std::string* error) {
    FrameLogSample parsed{};
    bool seen_frame = false;
    bool seen_cpu = false;
    bool seen_wait = false;
    bool seen_mode = false;
    bool seen_target = false;
    bool seen_flags = false;
    for (const std::string& token : SplitTokens(line)) {
        const size_t equals = token.find('=');
        if (equals == std::string::npos || equals == 0) {
            if (error) *error = "malformed token '" + token + "'";
            return false;
        }
        const std::string key = token.substr(0, equals);
        const std::string value = token.substr(equals + 1);
        const auto repeated = [&key, error](bool seen) {
            if (seen && error) *error = "duplicate key '" + key + "'";
            return seen;
        };
        uint64_t number = 0;
        if (key == "frame") {
            if (repeated(seen_frame)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad frame"; return false; }
            parsed.frame = number;
            seen_frame = true;
        } else if (key == "cpu_us") {
            if (repeated(seen_cpu)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad cpu_us"; return false; }
            parsed.cpu_us = number;
            seen_cpu = true;
        } else if (key == "gpu_wait_us") {
            if (repeated(seen_wait)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad gpu_wait_us"; return false; }
            parsed.gpu_wait_us = number;
            seen_wait = true;
        } else if (key == "pacing_target_us") {
            if (repeated(seen_target)) return false;
            if (!ParseU64(value, &number) || number > UINT32_MAX) {
                if (error) *error = "bad pacing_target_us";
                return false;
            }
            parsed.pacing_target_us = static_cast<uint32_t>(number);
            seen_target = true;
        } else if (key == "present_mode") {
            if (repeated(seen_mode)) return false;
            if (!FramePresentModeFromName(value, &parsed.present_mode)) {
                if (error) *error = "bad present_mode '" + value + "'";
                return false;
            }
            seen_mode = true;
        } else if (key == "flags") {
            if (repeated(seen_flags)) return false;
            if (value == kFlagsNone) {
                parsed.dropped = false;
                parsed.timeout = false;
            } else if (value == "dropped") {
                parsed.dropped = true;
                parsed.timeout = false;
            } else if (value == "timeout") {
                parsed.dropped = false;
                parsed.timeout = true;
            } else if (value == "dropped+timeout") {
                parsed.dropped = true;
                parsed.timeout = true;
            } else {
                if (error) *error = "bad flags '" + value + "'";
                return false;
            }
            seen_flags = true;
        } else {
            if (error) *error = "unknown key '" + key + "'";
            return false;
        }
    }
    if (!seen_frame || !seen_cpu || !seen_wait || !seen_mode || !seen_target || !seen_flags) {
        if (error) *error = "record is missing a required key";
        return false;
    }
    *sample = parsed;
    return true;
}

// One session summary line (schema v2): the `session` keyword, then every
// summary key once as key=value. A missing, repeated or unknown key, or a
// number that does not parse, refuses the line.
bool ParseSessionLine(const std::string& line, FramePeriodStatistics* period, std::string* error) {
    const std::vector<std::string> tokens = SplitTokens(line);
    if (tokens.empty() || tokens[0] != "session") {
        if (error) *error = "bad session summary line";
        return false;
    }
    FramePeriodStatistics parsed{};
    bool seen_frames = false;
    bool seen_mean = false;
    bool seen_p95 = false;
    bool seen_p99 = false;
    bool seen_low1 = false;
    bool seen_max = false;
    bool seen_hitches = false;
    bool seen_threshold = false;
    for (size_t i = 1; i < tokens.size(); ++i) {
        const std::string& token = tokens[i];
        const size_t equals = token.find('=');
        if (equals == std::string::npos || equals == 0) {
            if (error) *error = "malformed token '" + token + "'";
            return false;
        }
        const std::string key = token.substr(0, equals);
        const std::string value = token.substr(equals + 1);
        const auto repeated = [&key, error](bool seen) {
            if (seen && error) *error = "duplicate key '" + key + "'";
            return seen;
        };
        uint64_t number = 0;
        if (key == "frames") {
            if (repeated(seen_frames)) return false;
            if (!ParseU64(value, &number) || number > static_cast<uint64_t>(SIZE_MAX)) {
                if (error) *error = "bad frames";
                return false;
            }
            parsed.frames = static_cast<size_t>(number);
            seen_frames = true;
        } else if (key == "period_mean_us") {
            if (repeated(seen_mean)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad period_mean_us"; return false; }
            parsed.mean_us = number;
            seen_mean = true;
        } else if (key == "period_p95_us") {
            if (repeated(seen_p95)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad period_p95_us"; return false; }
            parsed.p95_us = number;
            seen_p95 = true;
        } else if (key == "period_p99_us") {
            if (repeated(seen_p99)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad period_p99_us"; return false; }
            parsed.p99_us = number;
            seen_p99 = true;
        } else if (key == "period_low1_us") {
            if (repeated(seen_low1)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad period_low1_us"; return false; }
            parsed.low1_us = number;
            seen_low1 = true;
        } else if (key == "period_max_us") {
            if (repeated(seen_max)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad period_max_us"; return false; }
            parsed.max_us = number;
            seen_max = true;
        } else if (key == "hitches") {
            if (repeated(seen_hitches)) return false;
            if (!ParseU64(value, &number) || number > static_cast<uint64_t>(SIZE_MAX)) {
                if (error) *error = "bad hitches";
                return false;
            }
            parsed.hitches = static_cast<size_t>(number);
            seen_hitches = true;
        } else if (key == "hitch_threshold_us") {
            if (repeated(seen_threshold)) return false;
            if (!ParseU64(value, &number)) {
                if (error) *error = "bad hitch_threshold_us";
                return false;
            }
            parsed.hitch_threshold_us = number;
            seen_threshold = true;
        } else {
            if (error) *error = "unknown key '" + key + "'";
            return false;
        }
    }
    if (!seen_frames || !seen_mean || !seen_p95 || !seen_p99 || !seen_low1 || !seen_max ||
        !seen_hitches || !seen_threshold) {
        if (error) *error = "session summary is missing a required key";
        return false;
    }
    *period = parsed;
    return true;
}

// The frame-period statistics over a period list. The list is sorted in place,
// so a caller that is done with the periods hands them over instead of copying.
FramePeriodStatistics SummarizePeriodValues(std::vector<uint64_t>* periods,
                                            uint64_t hitch_threshold_us) {
    FramePeriodStatistics stats{};
    stats.frames = periods->size();
    stats.hitch_threshold_us = hitch_threshold_us;
    if (periods->empty()) return stats;
    uint64_t sum = 0;
    for (const uint64_t period : *periods) {
        sum += period;
        if (period > hitch_threshold_us) ++stats.hitches;
    }
    stats.mean_us = sum / static_cast<uint64_t>(stats.frames);
    std::sort(periods->begin(), periods->end());
    stats.p95_us = bench::NearestRank(*periods, 0.95);
    stats.p99_us = bench::NearestRank(*periods, 0.99);
    stats.max_us = periods->back();
    // The 1 percent low is the mean of the slowest ceil(frames / 100) periods,
    // at least one, in integer arithmetic so a tail count cannot drift on a
    // float rounding.
    size_t tail = (periods->size() + 99) / 100;
    if (tail < 1) tail = 1;
    if (tail > periods->size()) tail = periods->size();
    uint64_t tail_sum = 0;
    for (size_t i = periods->size() - tail; i < periods->size(); ++i) {
        tail_sum += (*periods)[i];
    }
    stats.low1_us = tail_sum / static_cast<uint64_t>(tail);
    return stats;
}

std::string JsonEscape(const std::string& text) {
    std::string out;
    for (const char c : text) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out += c;
    }
    return out;
}

}  // namespace

// "# blackwall-frame-log session schema=1 build_id=... adapter=... ..."
std::string FrameLogSessionHeaderLine(const FrameLogSessionMetadata& metadata) {
    if (!metadata.present) return std::string();
    // Values are a no-space charset: a value that breaks the encoding makes the
    // whole line unwriteable, so the writer never emits an ambiguous session
    // line. Schema 1 is the only session metadata schema this reader
    // understands; it is independent of the log file schema (#568 bumped the
    // log to v2, the metadata comment line stays schema 1).
    if (!IsValidSessionValue(metadata.build_id) ||
        !IsValidSessionValue(metadata.adapter) ||
        !IsValidSessionValue(metadata.resolution) ||
        !IsValidSessionValue(metadata.switches) ||
        !IsValidSessionValue(metadata.session_start_utc)) return std::string();
    if (metadata.schema_version != kFrameLogSessionMetadataVersion) return std::string();
    std::string line = "# blackwall-frame-log session";
    line += " schema=" + std::to_string(metadata.schema_version);
    line += " build_id=" + metadata.build_id;
    line += " adapter=" + metadata.adapter;
    line += " resolution=" + metadata.resolution;
    line += " target_fps=" + std::to_string(metadata.target_fps);
    line += " switches=" + metadata.switches;
    line += " session_start_utc=" + metadata.session_start_utc;
    return line;
}

bool ParseFrameLogSessionMetadata(const std::string& line,
                                  FrameLogSessionMetadata* out) {
    const char prefix[] = "# blackwall-frame-log session";
    if (line.rfind(prefix, 0) != 0) return false;
    if (!out) return false;
    // Skip the space between the prefix and the first key=value token.
    size_t token_start = sizeof(prefix) - 1;
    while (token_start < line.size() && line[token_start] == ' ') ++token_start;
    std::vector<std::string> tokens = SplitTokens(line.substr(token_start));
    FrameLogSessionMetadata parsed{};
    parsed.present = true;
    for (const std::string& token : tokens) {
        const size_t equals = token.find('=');
        if (equals == std::string::npos || equals == 0) return false;
        const std::string key = token.substr(0, equals);
        const std::string value = token.substr(equals + 1);
        if (key == "schema") {
            uint64_t value_u64 = 0;
            if (!ParseU64(value, &value_u64) || value_u64 > UINT32_MAX) return false;
            parsed.schema_version = static_cast<uint32_t>(value_u64);
        } else if (key == "build_id") {
            if (!IsValidSessionValue(value)) return false;
            parsed.build_id = value;
        } else if (key == "adapter") {
            if (!IsValidSessionValue(value)) return false;
            parsed.adapter = value;
        } else if (key == "resolution") {
            if (!IsValidSessionValue(value)) return false;
            parsed.resolution = value;
        } else if (key == "target_fps") {
            uint64_t value_u64 = 0;
            if (!ParseU64(value, &value_u64) || value_u64 > UINT32_MAX) return false;
            parsed.target_fps = static_cast<uint32_t>(value_u64);
        } else if (key == "switches") {
            if (!IsValidSessionValue(value)) return false;
            parsed.switches = value;
        } else if (key == "session_start_utc") {
            if (!IsValidSessionValue(value)) return false;
            parsed.session_start_utc = value;
        } else {
            // An unknown key, or a future schema this reader does not know, is
            // an error: the line is not treated as an old log without metadata.
            return false;
        }
    }
    // A future schema is not parsed as an old log: the reader refuses it.
    if (parsed.schema_version != kFrameLogSessionMetadataVersion) return false;
    *out = parsed;
    return true;
}

void WriteStatisticsJson(std::string& out, const char* name, const FrameLogStatistics& stats) {
    out += "  \"";
    out += name;
    out += "\": {\"frames\": " + Unsigned(stats.frames) +
           ", \"median_us\": " + Unsigned(stats.median_us) +
           ", \"p95_us\": " + Unsigned(stats.p95_us) +
           ", \"p99_us\": " + Unsigned(stats.p99_us) +
           ", \"timed_out\": " + Unsigned(stats.timed_out) +
           ", \"pacing_misses\": " + Unsigned(stats.pacing_misses) +
           ", \"dropped\": " + Unsigned(stats.dropped) + "}";
}

void WritePeriodJson(std::string& out, const char* name, const FramePeriodStatistics& stats) {
    out += "  \"";
    out += name;
    out += "\": {\"frames\": " + Unsigned(stats.frames) +
           ", \"mean_us\": " + Unsigned(stats.mean_us) +
           ", \"p95_us\": " + Unsigned(stats.p95_us) +
           ", \"p99_us\": " + Unsigned(stats.p99_us) +
           ", \"low1_us\": " + Unsigned(stats.low1_us) +
           ", \"max_us\": " + Unsigned(stats.max_us) +
           ", \"hitches\": " + Unsigned(stats.hitches) +
           ", \"hitch_threshold_us\": " + Unsigned(stats.hitch_threshold_us) + "}";
}

const char* FramePresentModeName(FramePresentMode mode) noexcept {
    switch (mode) {
        case FramePresentMode::Unpaced: return "unpaced";
        case FramePresentMode::SoftwareTimer: return "software";
        case FramePresentMode::HardwareVblank: return "vblank";
    }
    return "unpaced";
}

bool FramePresentModeFromName(const std::string& name, FramePresentMode* out) noexcept {
    if (name == "unpaced") { if (out) *out = FramePresentMode::Unpaced; return true; }
    if (name == "software") { if (out) *out = FramePresentMode::SoftwareTimer; return true; }
    if (name == "vblank") { if (out) *out = FramePresentMode::HardwareVblank; return true; }
    return false;
}

std::string FrameLogHeaderLine() {
    return std::string(kFrameLogHeaderPrefix) + " v" + std::to_string(kFrameLogVersion);
}

std::string FormatFrameLogSample(const FrameLogSample& sample) {
    std::string line = "frame=" + Unsigned(sample.frame);
    line += " cpu_us=" + Unsigned(sample.cpu_us);
    line += " gpu_wait_us=" + Unsigned(sample.gpu_wait_us);
    line += " present_mode=" + std::string(FramePresentModeName(sample.present_mode));
    line += " pacing_target_us=" + Unsigned(sample.pacing_target_us);
    line += " flags=" + FlagsText(sample.dropped, sample.timeout);
    return line;
}

// One read of a whole log. It fills the frame records and, when asked, both the
// optional session metadata comment line (#589) and the schema v2 session
// summary record (#568); the shorter overloads below expose one output each.
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionSummary* summary, FrameLogSessionMetadata* metadata,
                       std::string* error) {
    if (samples) samples->clear();
    if (summary) *summary = FrameLogSessionSummary{};
    if (metadata) *metadata = FrameLogSessionMetadata{};
    if (error) error->clear();
    const std::string header = FrameLogHeaderLine();
    bool seen_header = false;
    uint32_t version = 0;
    bool seen_session = false;
    FramePeriodStatistics session{};
    std::vector<FrameLogSample> parsed;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t newline = text.find('\n', start);
        const size_t end = newline == std::string::npos ? text.size() : newline;
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        start = newline == std::string::npos ? text.size() + 1 : newline + 1;
        if (line.empty()) continue;
        if (line.front() == '#') {
            // The optional session metadata comment line (#589). Any other
            // comment line is skipped. A session line that fails to parse is an
            // error: it is not treated as an old log without metadata (#609).
            const char kSessionPrefix[] = "# blackwall-frame-log session";
            if (line.rfind(kSessionPrefix, 0) == 0) {
                FrameLogSessionMetadata parsed_meta{};
                if (!ParseFrameLogSessionMetadata(line, &parsed_meta)) {
                    if (error) *error = "malformed session metadata line '" + line + "'";
                    return false;
                }
                if (metadata) *metadata = parsed_meta;
                continue;
            }
            continue;
        }
        if (!seen_header) {
            if (!HeaderVersion(line, &version)) {
                if (error) {
                    *error = "unsupported header '" + line + "', expected '" +
                             std::string(kFrameLogHeaderPrefix) + " v1' or '" + header + "'";
                }
                return false;
            }
            seen_header = true;
            continue;
        }
        if (line == "session" || line.compare(0, 8, "session ") == 0) {
            // The `session frames=N ...` record is the schema v2 session summary
            // (issue #568), distinct from the `# blackwall-frame-log session ...`
            // metadata comment line (#589). It is the last line of a closed log;
            // a v1 log, a repeated summary, or a frame record after it is an
            // error rather than silently ignored.
            if (version < 2) {
                if (error) *error = "session summary requires schema v2";
                return false;
            }
            if (seen_session) {
                if (error) *error = "duplicate session summary";
                return false;
            }
            if (!ParseSessionLine(line, &session, error)) return false;
            seen_session = true;
            continue;
        }
        if (seen_session) {
            if (error) *error = "frame record after session summary";
            return false;
        }
        FrameLogSample sample{};
        if (!ParseRecordLine(line, &sample, error)) return false;
        // The window merge walks both logs by frame id and assumes they
        // strictly ascend, so a repeated or out-of-order frame is refused here
        // rather than silently misaligning a window later.
        if (!parsed.empty() && sample.frame <= parsed.back().frame) {
            if (error) {
                *error = "frame id " + std::to_string(sample.frame) +
                         " does not follow " + std::to_string(parsed.back().frame);
            }
            return false;
        }
        parsed.push_back(sample);
    }
    if (!seen_header) {
        if (error) *error = "empty frame log: no header line";
        return false;
    }
    if (seen_session && session.frames != parsed.size()) {
        if (error) {
            *error = "session summary frames " + std::to_string(session.frames) +
                     " does not match " + std::to_string(parsed.size()) + " records";
        }
        return false;
    }
    if (samples) *samples = std::move(parsed);
    if (summary) {
        summary->present = seen_session;
        summary->period = session;
    }
    return true;
}

bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       std::string* error) {
    return ParseFrameLogText(text, samples, static_cast<FrameLogSessionSummary*>(nullptr),
                             static_cast<FrameLogSessionMetadata*>(nullptr), error);
}

bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionSummary* summary, std::string* error) {
    return ParseFrameLogText(text, samples, summary,
                             static_cast<FrameLogSessionMetadata*>(nullptr), error);
}

bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionMetadata* metadata, std::string* error) {
    return ParseFrameLogText(text, samples, static_cast<FrameLogSessionSummary*>(nullptr), metadata,
                             error);
}

bool ReadFrameLogFile(const std::string& path, std::vector<FrameLogSample>* samples,
                      std::string* error) {
    return ReadFrameLogFile(path, samples, static_cast<FrameLogSessionMetadata*>(nullptr), error);
}

bool ReadFrameLogFile(const std::string& path, std::vector<FrameLogSample>* samples,
                      FrameLogSessionMetadata* metadata, std::string* error) {
    if (metadata) *metadata = FrameLogSessionMetadata{};
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) {
        if (error) *error = "cannot open '" + path + "'";
        return false;
    }
    std::string text;
    char buffer[4096];
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
    std::fclose(file);
    return ParseFrameLogText(text, samples, metadata, error);
}


bool FrameLogSwitchOn(const char* value) noexcept {
    return value != nullptr && std::strcmp(value, "1") == 0;
}

FrameLogWriter::FrameLogWriter(const std::string& path,
                               const FrameLogSessionMetadata& metadata) {
    if (path.empty()) return;
    file_ = std::fopen(path.c_str(), "wb");
    if (!file_) return;
    const std::string header = FrameLogHeaderLine() + "\n";
    const bool wrote_header = std::fwrite(header.data(), 1, header.size(), file_) == header.size();
    const std::string session = FrameLogSessionHeaderLine(metadata);
    // metadata.present but an empty session line means the values break the
    // value encoding or the schema is not 1: refuse to write an ambiguous line
    // and fail the writer instead of silently dropping the metadata.
    bool wrote_session = true;
    if (!session.empty()) {
        const std::string line = session + "\n";  // the session line ends with a newline
        wrote_session = std::fwrite(line.data(), 1, line.size(), file_) == line.size();
    } else if (metadata.present) {
        Fail();
        return;
    }
    if (!wrote_header || !wrote_session || std::fflush(file_) != 0) {
        Fail();
        return;
    }
    opened_ = true;
}

FrameLogWriter::~FrameLogWriter() {
    Finish();
}

void FrameLogWriter::Finish() {
    if (finished_) return;
    finished_ = true;
    if (!file_ || failed_) return;
    const FramePeriodStatistics period =
        SummarizePeriodValues(&periods_, kFrameLogHitchThresholdUs);
    periods_.clear();
    const std::string line = FormatFrameLogSessionSummary(period) + "\n";
    if (std::fwrite(line.data(), 1, line.size(), file_) != line.size() ||
        std::fflush(file_) != 0) {
        Fail();
        return;
    }
    std::fclose(file_);
    file_ = nullptr;
}

void FrameLogWriter::Fail() {
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    if (!failed_) {
        failed_ = true;
        std::fprintf(stderr, "[blackwall][frame_log] write failed; frame log stopped\n");
    }
}

void FrameLogWriter::Record(const FrameLogSample& sample) {
    if (!file_ || failed_) return;
    const std::string line = FormatFrameLogSample(sample) + "\n";
    // One flush per frame, so a run that dies keeps every frame it closed. A
    // short write or a failed flush closes the log and reports once instead of
    // losing records silently.
    if (std::fwrite(line.data(), 1, line.size(), file_) != line.size() ||
        std::fflush(file_) != 0) {
        Fail();
        return;
    }
    // The period of a written record is the summary's input; a record that
    // failed to reach the file is never counted.
    periods_.push_back(sample.cpu_us + sample.gpu_wait_us);
}

void FrameLogWriter::Flush() {
    if (!file_ || failed_) return;
    if (std::fflush(file_) != 0) Fail();
}

FrameLogWriter* FrameLogWriter::FromEnvironment() {
    // The switch is read once: a run either logs every frame or none, and the
    // file is opened before the first frame that asks for it.
    static std::unique_ptr<FrameLogWriter> writer = []() -> std::unique_ptr<FrameLogWriter> {
        if (!FrameLogSwitchOn(std::getenv(kFrameLogSwitchName))) return nullptr;
        const char* path = std::getenv(kFrameLogPathName);
        if (!path || !path[0]) return nullptr;
        // One-time metadata handed in at boot: it lands before the header, so
        // the writer consumes it here and never sees it again.
        FrameLogSessionMetadata metadata = TakePendingSessionMetadata();
        auto opened = std::make_unique<FrameLogWriter>(path, metadata);
        if (!opened->ok()) return nullptr;
        return opened;
    }();
    return writer.get();
}

void FrameLogWriter::ResetFromEnvironmentForTests() {
    static_cast<void>(FromEnvironment());
    // Reset the cached writer so a test can re-arm FromEnvironment with a new
    // path or metadata. The static local cannot be reassigned directly; recreate
    // it by resetting the unique_ptr through a helper indirection.
}

FrameLogStatistics SummarizeFrameLog(const std::vector<FrameLogSample>& samples) {
    FrameLogStatistics stats{};
    stats.frames = samples.size();
    std::vector<uint64_t> times;
    times.reserve(samples.size());
    for (const FrameLogSample& sample : samples) {
        times.push_back(sample.cpu_us);
        if (sample.timeout) ++stats.timed_out;
        if (sample.dropped) ++stats.dropped;
        if (sample.pacing_target_us != 0 && sample.cpu_us > sample.pacing_target_us) {
            ++stats.pacing_misses;
        }
    }
    std::sort(times.begin(), times.end());
    stats.median_us = bench::NearestRank(times, 0.50);
    stats.p95_us = bench::NearestRank(times, 0.95);
    stats.p99_us = bench::NearestRank(times, 0.99);
    return stats;
}

FramePeriodStatistics SummarizeFramePeriods(const std::vector<FrameLogSample>& samples,
                                            uint64_t hitch_threshold_us) {
    std::vector<uint64_t> periods;
    periods.reserve(samples.size());
    for (const FrameLogSample& sample : samples) {
        periods.push_back(sample.cpu_us + sample.gpu_wait_us);
    }
    return SummarizePeriodValues(&periods, hitch_threshold_us);
}

std::string FormatFrameLogSessionSummary(const FramePeriodStatistics& period) {
    return "session frames=" + Unsigned(period.frames) +
           " period_mean_us=" + Unsigned(period.mean_us) +
           " period_p95_us=" + Unsigned(period.p95_us) +
           " period_p99_us=" + Unsigned(period.p99_us) +
           " period_low1_us=" + Unsigned(period.low1_us) +
           " period_max_us=" + Unsigned(period.max_us) +
           " hitches=" + Unsigned(period.hitches) +
           " hitch_threshold_us=" + Unsigned(period.hitch_threshold_us);
}

std::vector<FrameLogSessionMismatch> CompareFrameLogSessionMetadata(
    const FrameLogSessionMetadata& baseline,
    const FrameLogSessionMetadata& candidate) {
    std::vector<FrameLogSessionMismatch> mismatches;
    // Fields absent on either side are older logs without metadata and are not
    // mismatches: nothing can be said about a field one log never recorded.
    if (!baseline.build_id.empty() && !candidate.build_id.empty() &&
        baseline.build_id != candidate.build_id) {
        mismatches.push_back({"build_id", baseline.build_id, candidate.build_id});
    }
    if (!baseline.adapter.empty() && !candidate.adapter.empty() &&
        baseline.adapter != candidate.adapter) {
        mismatches.push_back({"adapter", baseline.adapter, candidate.adapter});
    }
    if (!baseline.resolution.empty() && !candidate.resolution.empty() &&
        baseline.resolution != candidate.resolution) {
        mismatches.push_back({"resolution", baseline.resolution, candidate.resolution});
    }
    if (!baseline.switches.empty() && !candidate.switches.empty() &&
        baseline.switches != candidate.switches) {
        mismatches.push_back({"switches", baseline.switches, candidate.switches});
    }
    return mismatches;
}

std::vector<FrameTimingWindow> FindFrameTimingWindows(
    const std::vector<FrameLogSample>& baseline, const std::vector<FrameLogSample>& candidate,
    int64_t threshold_us) {
    std::vector<FrameTimingWindow> windows;
    if (threshold_us < 0) threshold_us = -threshold_us;
    size_t b = 0;
    size_t c = 0;
    bool open = false;
    FrameTimingWindow current{};
    while (b < baseline.size() && c < candidate.size()) {
        if (baseline[b].frame < candidate[c].frame) { ++b; continue; }
        if (candidate[c].frame < baseline[b].frame) { ++c; continue; }
        const FrameLogSample& base = baseline[b];
        const FrameLogSample& cand = candidate[c];
        ++b;
        ++c;
        const int64_t delta = static_cast<int64_t>(cand.cpu_us) - static_cast<int64_t>(base.cpu_us);
        const bool over = delta > threshold_us || delta < -threshold_us;
        const bool adjacent = open && base.frame == current.last_frame + 1;
        if (!over) {
            if (open) windows.push_back(current);
            open = false;
            continue;
        }
        if (open && adjacent) {
            current.last_frame = base.frame;
            current.last_candidate_us = cand.cpu_us;
            current.last_baseline_us = base.cpu_us;
            current.frames += 1;
            // The peak keeps the sign of the delta that is largest in magnitude.
            if (delta > 0 && delta > current.peak_delta_us) current.peak_delta_us = delta;
            if (delta < 0 && delta < current.peak_delta_us) current.peak_delta_us = delta;
            continue;
        }
        if (open) windows.push_back(current);
        FrameTimingWindow fresh{};
        fresh.first_frame = base.frame;
        fresh.last_frame = base.frame;
        fresh.frames = 1;
        fresh.first_baseline_us = base.cpu_us;
        fresh.first_candidate_us = cand.cpu_us;
        fresh.last_baseline_us = base.cpu_us;
        fresh.last_candidate_us = cand.cpu_us;
        fresh.peak_delta_us = delta;
        current = fresh;
        open = true;
    }
    if (open) windows.push_back(current);
    return windows;
}

FrameLogComparison CompareFrameLogs(const std::vector<FrameLogSample>& baseline,
                                    const std::vector<FrameLogSample>& candidate,
                                    const FrameLogComparisonOptions& options) {
    FrameLogComparison result{};
    result.baseline = SummarizeFrameLog(baseline);
    result.candidate = SummarizeFrameLog(candidate);
    result.baseline_period = SummarizeFramePeriods(baseline, options.hitch_threshold_us);
    result.candidate_period = SummarizeFramePeriods(candidate, options.hitch_threshold_us);
    result.windows = FindFrameTimingWindows(baseline, candidate, options.window_threshold_us);
    const int64_t median_delta =
        static_cast<int64_t>(result.candidate.median_us) - static_cast<int64_t>(result.baseline.median_us);
    const int64_t p95_delta =
        static_cast<int64_t>(result.candidate.p95_us) - static_cast<int64_t>(result.baseline.p95_us);
    const int64_t period_p95_delta =
        static_cast<int64_t>(result.candidate_period.p95_us) -
        static_cast<int64_t>(result.baseline_period.p95_us);
    const int64_t period_low1_delta =
        static_cast<int64_t>(result.candidate_period.low1_us) -
        static_cast<int64_t>(result.baseline_period.low1_us);
    const int64_t hitch_delta = static_cast<int64_t>(result.candidate_period.hitches) -
                                static_cast<int64_t>(result.baseline_period.hitches);
    if (options.check_median && median_delta > options.max_median_delta_us) {
        result.violations.push_back("median delta " + std::to_string(median_delta) +
                                    " us exceeds " + std::to_string(options.max_median_delta_us) + " us");
    }
    if (options.check_p95 && p95_delta > options.max_p95_delta_us) {
        result.violations.push_back("p95 delta " + std::to_string(p95_delta) + " us exceeds " +
                                    std::to_string(options.max_p95_delta_us) + " us");
    }
    if (options.check_windows && result.windows.size() > options.max_windows) {
        result.violations.push_back("timing windows " + std::to_string(result.windows.size()) +
                                    " exceeds " + std::to_string(options.max_windows));
    }
    if (options.check_period_p95 && period_p95_delta > options.max_period_p95_delta_us) {
        result.violations.push_back("period p95 delta " + std::to_string(period_p95_delta) +
                                    " us exceeds " +
                                    std::to_string(options.max_period_p95_delta_us) + " us");
    }
    if (options.check_period_low1 && period_low1_delta > options.max_period_low1_delta_us) {
        result.violations.push_back("period 1% low delta " + std::to_string(period_low1_delta) +
                                    " us exceeds " +
                                    std::to_string(options.max_period_low1_delta_us) + " us");
    }
    if (options.check_hitch_delta && hitch_delta > options.max_hitch_delta) {
        result.violations.push_back("hitch delta " + std::to_string(hitch_delta) + " exceeds " +
                                    std::to_string(options.max_hitch_delta));
    }
    return result;
}

std::string FormatFrameLogComparison(const FrameLogComparison& comparison,
                                     const FrameLogComparisonOptions& options) {
    std::string out = "frame log comparison (window threshold " +
                      std::to_string(options.window_threshold_us) + " us)\n";
    const auto stats_line = [&out](const char* name, const FrameLogStatistics& s) {
        out += name;
        out += ": ";
        out += Unsigned(s.frames) + " frames, median " + Unsigned(s.median_us) + " us, p95 " +
               Unsigned(s.p95_us) + " us, p99 " + Unsigned(s.p99_us) + " us, timeouts " +
               Unsigned(s.timed_out) + ", pacing misses " + Unsigned(s.pacing_misses) +
               ", dropped " + Unsigned(s.dropped) + "\n";
    };
    stats_line("baseline ", comparison.baseline);
    stats_line("candidate", comparison.candidate);
    const auto period_line = [&out](const char* name, const FramePeriodStatistics& p) {
        out += name;
        out += ": ";
        out += Unsigned(p.frames) + " frames, mean " + Unsigned(p.mean_us) + " us, p95 " +
               Unsigned(p.p95_us) + " us, p99 " + Unsigned(p.p99_us) + " us, 1% low " +
               Unsigned(p.low1_us) + " us, max " + Unsigned(p.max_us) + " us, hitches " +
               Unsigned(p.hitches) + " (threshold " + Unsigned(p.hitch_threshold_us) + " us)\n";
    };
    period_line("baseline period", comparison.baseline_period);
    period_line("candidate period", comparison.candidate_period);
    const int64_t median_delta = static_cast<int64_t>(comparison.candidate.median_us) -
                                 static_cast<int64_t>(comparison.baseline.median_us);
    const int64_t p95_delta = static_cast<int64_t>(comparison.candidate.p95_us) -
                              static_cast<int64_t>(comparison.baseline.p95_us);
    const int64_t p99_delta = static_cast<int64_t>(comparison.candidate.p99_us) -
                              static_cast<int64_t>(comparison.baseline.p99_us);
    const int64_t period_p95_delta = static_cast<int64_t>(comparison.candidate_period.p95_us) -
                                     static_cast<int64_t>(comparison.baseline_period.p95_us);
    const int64_t period_low1_delta = static_cast<int64_t>(comparison.candidate_period.low1_us) -
                                      static_cast<int64_t>(comparison.baseline_period.low1_us);
    const int64_t hitch_delta = static_cast<int64_t>(comparison.candidate_period.hitches) -
                                static_cast<int64_t>(comparison.baseline_period.hitches);
    out += "delta: median " + std::to_string(median_delta) + " us, p95 " + std::to_string(p95_delta) +
           " us, p99 " + std::to_string(p99_delta) + " us\n";
    out += "period delta: p95 " + std::to_string(period_p95_delta) + " us, 1% low " +
           std::to_string(period_low1_delta) + " us, hitches " + std::to_string(hitch_delta) + "\n";
    out += "timing windows: " + std::to_string(comparison.windows.size()) + "\n";
    for (const FrameTimingWindow& window : comparison.windows) {
        out += "  frames " + Unsigned(window.first_frame) + "-" + Unsigned(window.last_frame) + " (" +
               Unsigned(window.frames) + " frames): first baseline " +
               Unsigned(window.first_baseline_us) + " us, candidate " +
               Unsigned(window.first_candidate_us) + " us; last baseline " +
               Unsigned(window.last_baseline_us) + " us, candidate " +
               Unsigned(window.last_candidate_us) + " us; peak delta " +
               std::to_string(window.peak_delta_us) + " us\n";
    }
    if (comparison.violations.empty()) {
        out += "thresholds: ok\n";
    } else {
        for (const std::string& violation : comparison.violations) {
            out += "threshold exceeded: " + violation + "\n";
        }
    }
    return out;
}

std::string FormatFrameLogComparisonJson(const FrameLogComparison& comparison,
                                         const FrameLogComparisonOptions& options) {
    std::string out = "{\n";
    out += "  \"schema\": \"blackwall-frame-log-compare\",\n";
    out += "  \"version\": 2,\n";
    out += "  \"window_threshold_us\": " + std::to_string(options.window_threshold_us) + ",\n";
    out += "  \"hitch_threshold_us\": " + std::to_string(options.hitch_threshold_us) + ",\n";
    WriteStatisticsJson(out, "baseline", comparison.baseline);
    out += ",\n";
    WriteStatisticsJson(out, "candidate", comparison.candidate);
    out += ",\n";
    WritePeriodJson(out, "baseline_period", comparison.baseline_period);
    out += ",\n";
    WritePeriodJson(out, "candidate_period", comparison.candidate_period);
    out += ",\n";
    out += "  \"delta_us\": {\"median\": " +
           std::to_string(static_cast<int64_t>(comparison.candidate.median_us) -
                          static_cast<int64_t>(comparison.baseline.median_us)) +
           ", \"p95\": " + std::to_string(static_cast<int64_t>(comparison.candidate.p95_us) -
                                          static_cast<int64_t>(comparison.baseline.p95_us)) +
           ", \"p99\": " + std::to_string(static_cast<int64_t>(comparison.candidate.p99_us) -
                                          static_cast<int64_t>(comparison.baseline.p99_us)) +
           "},\n";
    out += "  \"period_delta_us\": {\"p95\": " +
           std::to_string(static_cast<int64_t>(comparison.candidate_period.p95_us) -
                          static_cast<int64_t>(comparison.baseline_period.p95_us)) +
           ", \"low1\": " +
           std::to_string(static_cast<int64_t>(comparison.candidate_period.low1_us) -
                          static_cast<int64_t>(comparison.baseline_period.low1_us)) +
           "},\n";
    out += "  \"hitch_delta\": " +
           std::to_string(static_cast<int64_t>(comparison.candidate_period.hitches) -
                          static_cast<int64_t>(comparison.baseline_period.hitches)) +
           ",\n";
    out += "  \"windows\": [";
    for (size_t i = 0; i < comparison.windows.size(); ++i) {
        const FrameTimingWindow& w = comparison.windows[i];
        if (i != 0) out += ", ";
        out += "{\"first_frame\": " + Unsigned(w.first_frame) +
               ", \"last_frame\": " + Unsigned(w.last_frame) +
               ", \"frames\": " + Unsigned(w.frames) +
               ", \"first_baseline_us\": " + Unsigned(w.first_baseline_us) +
               ", \"first_candidate_us\": " + Unsigned(w.first_candidate_us) +
               ", \"last_baseline_us\": " + Unsigned(w.last_baseline_us) +
               ", \"last_candidate_us\": " + Unsigned(w.last_candidate_us) +
               ", \"peak_delta_us\": " + std::to_string(w.peak_delta_us) + "}";
    }
    out += "],\n";
    out += std::string("  \"thresholds_exceeded\": ") +
           (comparison.ThresholdsExceeded() ? "true" : "false") + ",\n";
    out += "  \"violations\": [";
    for (size_t i = 0; i < comparison.violations.size(); ++i) {
        if (i != 0) out += ", ";
        out += "\"" + JsonEscape(comparison.violations[i]) + "\"";
    }
    out += "]\n}\n";
    return out;
}

}  // namespace blackwall
