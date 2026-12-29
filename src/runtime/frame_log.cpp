// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/frame_log.h"
#include "blackwall/runtime/frame_log_session.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "blackwall/bench/statistics.h"

#include "diag_process_state.h"

namespace blackwall {
namespace {

constexpr char kFlagsNone[] = "none";

std::string Unsigned(uint64_t value) { return std::to_string(value); }

// Session values are a no-space ASCII charset: no white space, control
// character or non-ASCII byte, because the session line is a comment whose
// tokens are split on single spaces. Rejecting them here keeps a written line
// unambiguous and keeps the comparison tool comparing the same encoded values
// the builder produces.
bool IsValidSessionValue(const std::string& value) {
    for (const char c : value) {
        const unsigned char byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte == 0x7f || byte >= 0x80) return false;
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

bool ParseRecordLine(const std::string& line, uint32_t version, FrameLogSample* sample,
                     std::string* error) {
    FrameLogSample parsed{};
    bool seen_frame = false;
    bool seen_cpu = false;
    bool seen_wait = false;
    bool seen_gpu = false;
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
        } else if (key == "gpu_us") {
            // The optional GPU execution time is a schema v3 field (issue #757);
            // a v1 or v2 record that carries it is refused rather than silently
            // read as an old record.
            if (version < 3) {
                if (error) *error = "gpu_us requires schema v3";
                return false;
            }
            if (repeated(seen_gpu)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad gpu_us"; return false; }
            parsed.gpu_us = number;
            seen_gpu = true;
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
bool ParseSessionLine(const std::string& line, uint32_t version, FramePeriodStatistics* period,
                      std::string* error) {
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
    bool seen_gpu_frames = false;
    bool seen_gpu_mean = false;
    bool seen_gpu_p95 = false;
    bool seen_gpu_max = false;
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
        } else if (key == "gpu_frames" || key == "gpu_mean_us" || key == "gpu_p95_us" ||
                   key == "gpu_max_us") {
            // The optional GPU block is a schema v3 addition (issue #757). It is
            // a group of four keys written together when any record carried
            // `gpu_us`; a v1 or v2 session line cannot carry it.
            if (version < 3) {
                if (error) *error = "gpu summary requires schema v3";
                return false;
            }
            if (key == "gpu_frames") {
                if (repeated(seen_gpu_frames)) return false;
                if (!ParseU64(value, &number) || number > static_cast<uint64_t>(SIZE_MAX)) {
                    if (error) *error = "bad gpu_frames";
                    return false;
                }
                parsed.gpu_frames = static_cast<size_t>(number);
                seen_gpu_frames = true;
            } else if (key == "gpu_mean_us") {
                if (repeated(seen_gpu_mean)) return false;
                if (!ParseU64(value, &number)) { if (error) *error = "bad gpu_mean_us"; return false; }
                parsed.gpu_mean_us = number;
                seen_gpu_mean = true;
            } else if (key == "gpu_p95_us") {
                if (repeated(seen_gpu_p95)) return false;
                if (!ParseU64(value, &number)) { if (error) *error = "bad gpu_p95_us"; return false; }
                parsed.gpu_p95_us = number;
                seen_gpu_p95 = true;
            } else {
                if (repeated(seen_gpu_max)) return false;
                if (!ParseU64(value, &number)) { if (error) *error = "bad gpu_max_us"; return false; }
                parsed.gpu_max_us = number;
                seen_gpu_max = true;
            }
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
    const bool any_gpu = seen_gpu_frames || seen_gpu_mean || seen_gpu_p95 || seen_gpu_max;
    if (any_gpu && !(seen_gpu_frames && seen_gpu_mean && seen_gpu_p95 && seen_gpu_max)) {
        if (error) *error = "session summary gpu keys must be written together";
        return false;
    }
    if (any_gpu && parsed.gpu_frames == 0) {
        if (error) *error = "session summary gpu block with no gpu frames";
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

// The optional GPU execution-time summary over the records that carried
// `gpu_us` (issue #757). Its own series, reported beside the frame period and
// never folded into it. Mean is rounded down, p95 is the nearest rank, max the
// largest; zero frames leaves every figure zero.
void SummarizeGpuValues(std::vector<uint64_t>* gpu, FramePeriodStatistics* stats) {
    if (gpu->empty()) return;
    uint64_t sum = 0;
    for (const uint64_t value : *gpu) sum += value;
    std::sort(gpu->begin(), gpu->end());
    stats->gpu_frames = gpu->size();
    stats->gpu_mean_us = sum / static_cast<uint64_t>(gpu->size());
    stats->gpu_p95_us = bench::NearestRank(*gpu, 0.95);
    stats->gpu_max_us = gpu->back();
}

std::string JsonEscape(const std::string& text) {
    std::string out;
    for (const char c : text) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out += c;
    }
    return out;
}

std::string RulesText(const BottleneckVerdict& verdict) {
    if (verdict.rules.empty()) return "none";
    std::string text;
    for (size_t i = 0; i < verdict.rules.size(); ++i) {
        if (i != 0) text += ';';
        text += BottleneckRuleName(verdict.rules[i].rule);
        text += '[';
        text += verdict.rules[i].evidence;
        text += ']';
    }
    return text;
}

bool ParseRuleList(const std::string& text, std::vector<BottleneckRuleHit>* out,
                   std::string* error) {
    out->clear();
    if (text == "none") return true;
    if (text.empty()) {
        if (error) *error = "empty verdict rule list";
        return false;
    }
    size_t start = 0;
    while (start <= text.size()) {
        const size_t semi = text.find(';', start);
        const size_t end = semi == std::string::npos ? text.size() : semi;
        const std::string item = text.substr(start, end - start);
        const size_t open = item.find('[');
        if (open == std::string::npos || open == 0 || item.back() != ']') {
            if (error) *error = "malformed verdict rule '" + item + "'";
            return false;
        }
        BottleneckRule rule{};
        if (!BottleneckRuleFromName(item.substr(0, open), &rule)) {
            if (error) *error = "unknown verdict rule '" + item.substr(0, open) + "'";
            return false;
        }
        const std::string evidence = item.substr(open + 1, item.size() - open - 2);
        if (evidence.empty() || evidence.find('[') != std::string::npos ||
            evidence.find(']') != std::string::npos) {
            if (error) *error = "malformed verdict rule evidence";
            return false;
        }
        out->push_back({rule, evidence});
        if (semi == std::string::npos) break;
        start = semi + 1;
    }
    return true;
}

uint64_t QuarterCeil(uint64_t value) {
    return value / 4 + (value % 4 != 0 ? 1 : 0);
}

}  // namespace

const char* BottleneckRuleName(BottleneckRule rule) noexcept {
    switch (rule) {
        case BottleneckRule::CompileBurst: return "compile-burst";
        case BottleneckRule::PresentTimeout: return "present-timeout";
        case BottleneckRule::PresentDropped: return "present-dropped";
        case BottleneckRule::RunnerWait: return "runner-wait";
        case BottleneckRule::TitleWait: return "title-wait";
        case BottleneckRule::PeriodBound: return "period-bound";
        case BottleneckRule::TitleCpuBound: return "title-cpu-bound";
        case BottleneckRule::DrawBound: return "draw-bound";
        case BottleneckRule::SlowFrame: return "slow-frame";
    }
    return "period-bound";
}

bool BottleneckRuleFromName(const std::string& name, BottleneckRule* out) noexcept {
    static const BottleneckRule kRules[kFrameLogBottleneckRuleCount] = {
        BottleneckRule::CompileBurst,   BottleneckRule::PresentTimeout,
        BottleneckRule::PresentDropped, BottleneckRule::RunnerWait,
        BottleneckRule::TitleWait,      BottleneckRule::PeriodBound,
        BottleneckRule::TitleCpuBound,  BottleneckRule::DrawBound,
        BottleneckRule::SlowFrame,
    };
    for (const BottleneckRule rule : kRules) {
        if (name == BottleneckRuleName(rule)) {
            if (out) *out = rule;
            return true;
        }
    }
    return false;
}

const char* BottleneckThreadRoleName(BottleneckThreadRole role) noexcept {
    switch (role) {
        case BottleneckThreadRole::Unknown: return "unknown";
        case BottleneckThreadRole::TitleThread: return "title";
        case BottleneckThreadRole::RunnerThread: return "runner";
    }
    return "unknown";
}

bool BottleneckThreadRoleFromName(const std::string& name,
                                  BottleneckThreadRole* out) noexcept {
    if (name == "unknown") { if (out) *out = BottleneckThreadRole::Unknown; return true; }
    if (name == "title") { if (out) *out = BottleneckThreadRole::TitleThread; return true; }
    if (name == "runner") { if (out) *out = BottleneckThreadRole::RunnerThread; return true; }
    return false;
}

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

// Issue #934: "#session_update schema=1 resolution=1920x1080 adapter=Gen9".
// A `#` comment line, so an older reader skips it and an older log without it
// parses and compares exactly as before.
std::string FrameLogSessionUpdateLine(const FrameLogSessionUpdate& update) {
    if (!update.present) return std::string();
    if (update.schema_version != kFrameLogSessionMetadataVersion) return std::string();
    if (update.resolution.empty() || !IsValidSessionValue(update.resolution)) {
        return std::string();
    }
    if (update.adapter.empty() || !IsValidSessionValue(update.adapter)) return std::string();
    std::string line = kFrameLogSessionUpdatePrefix;
    line += " schema=" + std::to_string(update.schema_version);
    line += " resolution=" + update.resolution;
    line += " adapter=" + update.adapter;
    return line;
}

bool ParseFrameLogSessionUpdate(const std::string& line, FrameLogSessionUpdate* out) {
    if (!out) return false;
    const std::string prefix = kFrameLogSessionUpdatePrefix;
    if (line.rfind(prefix, 0) != 0) return false;
    // The prefix must be the whole keyword: "#session_update_extra" is an
    // ordinary comment, not a malformed update line.
    if (line.size() > prefix.size() && line[prefix.size()] != ' ') return false;
    if (line.size() == prefix.size()) return false;
    size_t token_start = prefix.size();
    while (token_start < line.size() && line[token_start] == ' ') ++token_start;
    if (token_start >= line.size()) return false;
    FrameLogSessionUpdate parsed{};
    parsed.present = true;
    bool seen_schema = false;
    bool seen_resolution = false;
    bool seen_adapter = false;
    for (const std::string& token : SplitTokens(line.substr(token_start))) {
        const size_t equals = token.find('=');
        if (equals == std::string::npos || equals == 0) return false;
        const std::string key = token.substr(0, equals);
        const std::string value = token.substr(equals + 1);
        if (key == "schema") {
            if (seen_schema) return false;
            uint64_t number = 0;
            if (!ParseU64(value, &number) || number > UINT32_MAX) return false;
            parsed.schema_version = static_cast<uint32_t>(number);
            seen_schema = true;
        } else if (key == "resolution") {
            if (seen_resolution) return false;
            if (value.empty() || !IsValidSessionValue(value)) return false;
            parsed.resolution = value;
            seen_resolution = true;
        } else if (key == "adapter") {
            if (seen_adapter) return false;
            if (value.empty() || !IsValidSessionValue(value)) return false;
            parsed.adapter = value;
            seen_adapter = true;
        } else {
            return false;
        }
    }
    if (!seen_schema || !seen_resolution || !seen_adapter) return false;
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
           ", \"hitch_threshold_us\": " + Unsigned(stats.hitch_threshold_us);
    // Issue #757: the optional GPU block rides inside the same period object,
    // present only when the log carried gpu_us, so a log without GPU time keeps
    // the exact shape a pre-#757 reader saw.
    if (stats.gpu_frames > 0) {
        out += ", \"gpu_frames\": " + Unsigned(stats.gpu_frames) +
               ", \"gpu_mean_us\": " + Unsigned(stats.gpu_mean_us) +
               ", \"gpu_p95_us\": " + Unsigned(stats.gpu_p95_us) +
               ", \"gpu_max_us\": " + Unsigned(stats.gpu_max_us);
    }
    out += "}";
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

BottleneckVerdict EvaluateBottleneckVerdict(const BottleneckRunSummary& run) {
    BottleneckVerdict verdict{};
    verdict.present = true;
    verdict.frames = run.frame_period_us.size();
    verdict.min_frames = kFrameLogBottleneckMinFrames;
    verdict.thread_name = "none";
    if (verdict.frames == 0) {
        verdict.insufficient_evidence = true;
        return verdict;
    }

    const bool has_cpu = run.frame_cpu_us.size() == run.frame_period_us.size();
    uint64_t total_period = 0;
    uint64_t max_period = 0;
    size_t max_index = 0;
    for (size_t i = 0; i < run.frame_period_us.size(); ++i) {
        const uint64_t period = run.frame_period_us[i];
        total_period += period;
        if (period > kFrameLogBottleneckSlowPeriodUs) ++verdict.slow_frames;
        if (period > max_period) {
            max_period = period;
            max_index = i;
        }
    }
    std::vector<uint64_t> sorted_periods = run.frame_period_us;
    std::sort(sorted_periods.begin(), sorted_periods.end());
    verdict.p95_period_us = bench::NearestRank(sorted_periods, 0.95);
    verdict.max_period_us = max_period;

    uint64_t total_cpu = 0;
    uint64_t p95_cpu = 0;
    if (has_cpu) {
        std::vector<uint64_t> sorted_cpu = run.frame_cpu_us;
        for (const uint64_t cpu : run.frame_cpu_us) total_cpu += cpu;
        std::sort(sorted_cpu.begin(), sorted_cpu.end());
        p95_cpu = bench::NearestRank(sorted_cpu, 0.95);
    }
    const bool total_wait_known = has_cpu && total_period >= total_cpu;
    const uint64_t total_wait = total_wait_known ? total_period - total_cpu : 0;

    const bool has_compiles = run.frame_compiles.size() == run.frame_period_us.size();
    uint64_t slow_window_compiles = 0;
    if (has_compiles) {
        for (size_t i = 0; i < run.frame_compiles.size(); ++i) {
            verdict.compile_count += run.frame_compiles[i];
            if (run.frame_period_us[i] > kFrameLogBottleneckSlowPeriodUs) {
                slow_window_compiles += run.frame_compiles[i];
            }
        }
    }
    verdict.compile_burst =
        has_compiles && slow_window_compiles >= kFrameLogBottleneckCompileBurstCount;

    if (verdict.frames < verdict.min_frames) {
        // Below the minimum window the verdict never guesses: no rule fires and
        // no thread is named.
        verdict.insufficient_evidence = true;
        return verdict;
    }

    // Attribute the slowest frame once the window is wide enough to judge.
    verdict.has_attributed_frame = true;
    verdict.attributed_frame = max_index;
    verdict.attributed_period_us = max_period;
    const uint64_t attributed_cpu = has_cpu ? run.frame_cpu_us[max_index] : 0;
    const uint64_t attributed_wait =
        has_cpu && max_period >= attributed_cpu ? max_period - attributed_cpu : max_period;
    const bool attributed_title = has_cpu && attributed_cpu > attributed_wait;
    verdict.attributed_role =
        attributed_title ? BottleneckThreadRole::TitleThread : BottleneckThreadRole::RunnerThread;

    const size_t flag_threshold =
        verdict.frames * kFrameLogBottleneckFlagPercent / 100 > 0
            ? verdict.frames * kFrameLogBottleneckFlagPercent / 100
            : 1;
    const auto push = [&verdict](BottleneckRule rule, std::string evidence) {
        verdict.rules.push_back({rule, std::move(evidence)});
    };

    if (verdict.compile_burst) {
        push(BottleneckRule::CompileBurst,
             "compiles_in_slow_frames=" + Unsigned(slow_window_compiles) +
                 ",compiles_total=" + Unsigned(verdict.compile_count) +
                 ",slow_frames=" + Unsigned(verdict.slow_frames));
    }
    if (run.timeout_frames >= flag_threshold) {
        push(BottleneckRule::PresentTimeout,
             "timeout_frames=" + Unsigned(run.timeout_frames) +
                 ",frames=" + Unsigned(verdict.frames));
    }
    if (run.dropped_frames >= flag_threshold) {
        push(BottleneckRule::PresentDropped,
             "dropped_frames=" + Unsigned(run.dropped_frames) +
                 ",frames=" + Unsigned(verdict.frames));
    }
    const uint64_t wait_threshold = QuarterCeil(total_period);
    if (run.has_wait_evidence && run.runner_wait_us > 0 &&
        run.runner_wait_us >= wait_threshold) {
        push(BottleneckRule::RunnerWait,
             "runner_wait_us=" + Unsigned(run.runner_wait_us) +
                 ",total_period_us=" + Unsigned(total_period));
    }
    if (run.has_wait_evidence && run.title_wait_us > 0 &&
        run.title_wait_us >= wait_threshold) {
        push(BottleneckRule::TitleWait,
             "title_wait_us=" + Unsigned(run.title_wait_us) +
                 ",total_period_us=" + Unsigned(total_period));
    }
    // A p95 period over the slow-period line always fires at least one rule:
    // period-bound when the title CPU share does not own the overrun (p95 CPU
    // at or under its line, or no CPU split) or when the wait share is at
    // least half the period, and title-cpu-bound otherwise. Within budget is
    // reserved for runs whose p95 period is at or under the line.
    const bool period_over = verdict.p95_period_us > kFrameLogBottleneckSlowPeriodUs;
    const bool title_cpu_over = has_cpu && p95_cpu > kFrameLogBottleneckTitleCpuUs;
    const bool wait_dominates = !total_wait_known || total_wait >= total_cpu;
    if (period_over && (!title_cpu_over || wait_dominates)) {
        push(BottleneckRule::PeriodBound,
             "p95_period_us=" + Unsigned(verdict.p95_period_us) +
                 ",wait_us=" +
                 (total_wait_known ? Unsigned(total_wait) : std::string("unknown")) +
                 ",total_period_us=" + Unsigned(total_period));
    }
    if (title_cpu_over) {
        push(BottleneckRule::TitleCpuBound,
             "p95_cpu_us=" + Unsigned(p95_cpu) +
                 ",threshold_us=" + Unsigned(kFrameLogBottleneckTitleCpuUs));
    }
    if (run.has_draw_count &&
        run.draw_calls >= static_cast<uint64_t>(verdict.frames) *
                              kFrameLogBottleneckDrawsPerFrame) {
        push(BottleneckRule::DrawBound,
             "draw_calls=" + Unsigned(run.draw_calls) +
                 ",frames=" + Unsigned(verdict.frames) +
                 ",threshold_per_frame=" + Unsigned(kFrameLogBottleneckDrawsPerFrame));
    }
    if (verdict.max_period_us > kFrameLogBottleneckSlowPeriodUs &&
        verdict.p95_period_us <= kFrameLogBottleneckSlowPeriodUs) {
        push(BottleneckRule::SlowFrame,
             "frame=" + Unsigned(max_index) + ",period_us=" + Unsigned(max_period) +
                 ",cpu_us=" + Unsigned(attributed_cpu) +
                 ",wait_us=" + Unsigned(attributed_wait));
    }

    if (verdict.rules.empty()) {
        verdict.has_rule = false;
        return verdict;
    }
    verdict.has_rule = true;
    verdict.rule = verdict.rules.front().rule;
    switch (verdict.rule) {
        case BottleneckRule::CompileBurst:
            verdict.thread_name = "runner-compile";
            verdict.thread_role = BottleneckThreadRole::RunnerThread;
            break;
        case BottleneckRule::PresentTimeout:
        case BottleneckRule::PresentDropped:
            verdict.thread_name = "runner-present";
            verdict.thread_role = BottleneckThreadRole::RunnerThread;
            break;
        case BottleneckRule::RunnerWait:
            verdict.thread_name = "runner-wait";
            verdict.thread_role = BottleneckThreadRole::RunnerThread;
            break;
        case BottleneckRule::TitleWait:
        case BottleneckRule::TitleCpuBound:
            verdict.thread_name = "title-main";
            verdict.thread_role = BottleneckThreadRole::TitleThread;
            break;
        case BottleneckRule::PeriodBound:
            verdict.thread_name = "runner-pacing";
            verdict.thread_role = BottleneckThreadRole::RunnerThread;
            break;
        case BottleneckRule::DrawBound:
            verdict.thread_name = "title-render";
            verdict.thread_role = BottleneckThreadRole::TitleThread;
            break;
        case BottleneckRule::SlowFrame:
            verdict.thread_name = attributed_title ? "title-main" : "runner-pacing";
            verdict.thread_role = verdict.attributed_role;
            break;
    }
    return verdict;
}

BottleneckRunSummary SummarizeBottleneckRun(const std::vector<FrameLogSample>& samples) {
    BottleneckRunSummary run;
    run.frame_period_us.reserve(samples.size());
    run.frame_cpu_us.reserve(samples.size());
    for (const FrameLogSample& sample : samples) {
        run.frame_period_us.push_back(sample.cpu_us + sample.gpu_wait_us);
        run.frame_cpu_us.push_back(sample.cpu_us);
        if (sample.dropped) ++run.dropped_frames;
        if (sample.timeout) ++run.timeout_frames;
    }
    return run;
}

std::string FormatFrameLogBottleneckVerdict(const BottleneckVerdict& verdict) {
    std::string line = "verdict insufficient=";
    line += verdict.insufficient_evidence ? "1" : "0";
    line += " rule=";
    line += verdict.has_rule && !verdict.insufficient_evidence
                ? BottleneckRuleName(verdict.rule)
                : "none";
    line += " thread=" + (verdict.thread_name.empty() ? std::string("none") : verdict.thread_name);
    line += " role=";
    line += BottleneckThreadRoleName(verdict.thread_role);
    line += " frames=" + Unsigned(verdict.frames);
    line += " min_frames=" + Unsigned(verdict.min_frames);
    line += " p95_period_us=" + Unsigned(verdict.p95_period_us);
    line += " max_period_us=" + Unsigned(verdict.max_period_us);
    line += " slow_frames=" + Unsigned(verdict.slow_frames);
    line += " compiles=" + Unsigned(verdict.compile_count);
    line += " compile_burst=";
    line += verdict.compile_burst ? "1" : "0";
    line += " attr_frame=";
    line += verdict.has_attributed_frame ? Unsigned(verdict.attributed_frame) : std::string("none");
    line += " attr_period_us=" + Unsigned(verdict.attributed_period_us);
    line += " attr_role=";
    line += BottleneckThreadRoleName(verdict.attributed_role);
    line += " rules=" + RulesText(verdict);
    return line;
}

bool ParseFrameLogVerdict(const std::string& line, BottleneckVerdict* out,
                          std::string* error) {
    if (!out) {
        if (error) *error = "no verdict output";
        return false;
    }
    const std::vector<std::string> tokens = SplitTokens(line);
    if (tokens.empty() || tokens.front() != "verdict") {
        if (error) *error = "bad verdict record line";
        return false;
    }
    BottleneckVerdict parsed{};
    parsed.present = true;
    parsed.min_frames = kFrameLogBottleneckMinFrames;
    bool seen_insufficient = false;
    bool seen_rule = false;
    bool seen_thread = false;
    bool seen_role = false;
    bool seen_frames = false;
    bool seen_min = false;
    bool seen_p95 = false;
    bool seen_max = false;
    bool seen_slow = false;
    bool seen_compiles = false;
    bool seen_burst = false;
    bool seen_attr_frame = false;
    bool seen_attr_period = false;
    bool seen_attr_role = false;
    bool seen_rules = false;
    std::string primary_rule = "none";
    for (size_t i = 1; i < tokens.size(); ++i) {
        const std::string& token = tokens[i];
        const size_t equals = token.find('=');
        if (equals == std::string::npos || equals == 0) {
            if (error) *error = "malformed verdict token '" + token + "'";
            return false;
        }
        const std::string key = token.substr(0, equals);
        const std::string value = token.substr(equals + 1);
        const auto repeated = [&key, error](bool seen) {
            if (seen && error) *error = "duplicate verdict key '" + key + "'";
            return seen;
        };
        uint64_t number = 0;
        if (key == "insufficient") {
            if (repeated(seen_insufficient)) return false;
            if (value != "0" && value != "1") {
                if (error) *error = "bad verdict insufficient";
                return false;
            }
            parsed.insufficient_evidence = value == "1";
            seen_insufficient = true;
        } else if (key == "rule") {
            if (repeated(seen_rule)) return false;
            if (value == "none") {
                primary_rule = "none";
            } else if (BottleneckRuleFromName(value, &parsed.rule)) {
                primary_rule = value;
            } else {
                if (error) *error = "unknown verdict rule '" + value + "'";
                return false;
            }
            seen_rule = true;
        } else if (key == "thread") {
            if (repeated(seen_thread)) return false;
            if (value.empty()) {
                if (error) *error = "bad verdict thread";
                return false;
            }
            parsed.thread_name = value;
            seen_thread = true;
        } else if (key == "role") {
            if (repeated(seen_role)) return false;
            if (!BottleneckThreadRoleFromName(value, &parsed.thread_role)) {
                if (error) *error = "bad verdict role '" + value + "'";
                return false;
            }
            seen_role = true;
        } else if (key == "frames") {
            if (repeated(seen_frames)) return false;
            if (!ParseU64(value, &number) || number > static_cast<uint64_t>(SIZE_MAX)) {
                if (error) *error = "bad verdict frames";
                return false;
            }
            parsed.frames = static_cast<size_t>(number);
            seen_frames = true;
        } else if (key == "min_frames") {
            if (repeated(seen_min)) return false;
            if (!ParseU64(value, &number) || number > static_cast<uint64_t>(SIZE_MAX)) {
                if (error) *error = "bad verdict min_frames";
                return false;
            }
            parsed.min_frames = static_cast<size_t>(number);
            seen_min = true;
        } else if (key == "p95_period_us") {
            if (repeated(seen_p95)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad verdict p95_period_us"; return false; }
            parsed.p95_period_us = number;
            seen_p95 = true;
        } else if (key == "max_period_us") {
            if (repeated(seen_max)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad verdict max_period_us"; return false; }
            parsed.max_period_us = number;
            seen_max = true;
        } else if (key == "slow_frames") {
            if (repeated(seen_slow)) return false;
            if (!ParseU64(value, &number) || number > static_cast<uint64_t>(SIZE_MAX)) {
                if (error) *error = "bad verdict slow_frames";
                return false;
            }
            parsed.slow_frames = static_cast<size_t>(number);
            seen_slow = true;
        } else if (key == "compiles") {
            if (repeated(seen_compiles)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad verdict compiles"; return false; }
            parsed.compile_count = number;
            seen_compiles = true;
        } else if (key == "compile_burst") {
            if (repeated(seen_burst)) return false;
            if (value != "0" && value != "1") {
                if (error) *error = "bad verdict compile_burst";
                return false;
            }
            parsed.compile_burst = value == "1";
            seen_burst = true;
        } else if (key == "attr_frame") {
            if (repeated(seen_attr_frame)) return false;
            if (value == "none") {
                parsed.has_attributed_frame = false;
            } else if (ParseU64(value, &number)) {
                parsed.has_attributed_frame = true;
                parsed.attributed_frame = number;
            } else {
                if (error) *error = "bad verdict attr_frame";
                return false;
            }
            seen_attr_frame = true;
        } else if (key == "attr_period_us") {
            if (repeated(seen_attr_period)) return false;
            if (!ParseU64(value, &number)) { if (error) *error = "bad verdict attr_period_us"; return false; }
            parsed.attributed_period_us = number;
            seen_attr_period = true;
        } else if (key == "attr_role") {
            if (repeated(seen_attr_role)) return false;
            if (!BottleneckThreadRoleFromName(value, &parsed.attributed_role)) {
                if (error) *error = "bad verdict attr_role '" + value + "'";
                return false;
            }
            seen_attr_role = true;
        } else if (key == "rules") {
            if (repeated(seen_rules)) return false;
            if (!ParseRuleList(value, &parsed.rules, error)) return false;
            seen_rules = true;
        } else {
            if (error) *error = "unknown verdict key '" + key + "'";
            return false;
        }
    }
    if (!seen_insufficient || !seen_rule || !seen_thread || !seen_role || !seen_frames ||
        !seen_min || !seen_p95 || !seen_max || !seen_slow || !seen_compiles || !seen_burst ||
        !seen_attr_frame || !seen_attr_period || !seen_attr_role || !seen_rules) {
        if (error) *error = "verdict record is missing a required key";
        return false;
    }
    if (parsed.insufficient_evidence) {
        if (primary_rule != "none" || !parsed.rules.empty()) {
            if (error) *error = "insufficient verdict carries a rule";
            return false;
        }
        parsed.has_rule = false;
    } else if (parsed.rules.empty()) {
        if (primary_rule != "none") {
            if (error) *error = "verdict rule not in rules list";
            return false;
        }
        parsed.has_rule = false;
    } else {
        if (primary_rule != BottleneckRuleName(parsed.rules.front().rule)) {
            if (error) *error = "verdict rule does not match the first fired rule";
            return false;
        }
        parsed.has_rule = true;
        parsed.rule = parsed.rules.front().rule;
    }
    *out = parsed;
    return true;
}

std::string FrameLogHeaderLine() {
    return std::string(kFrameLogHeaderPrefix) + " v" + std::to_string(kFrameLogVersion);
}

std::string FormatFrameLogSample(const FrameLogSample& sample) {
    std::string line = "frame=" + Unsigned(sample.frame);
    line += " cpu_us=" + Unsigned(sample.cpu_us);
    line += " gpu_wait_us=" + Unsigned(sample.gpu_wait_us);
    // The optional GPU execution time is written only when the record carries
    // one, so a log captured with the GPU switch off keeps the v2 line shape.
    if (sample.gpu_us.has_value()) line += " gpu_us=" + Unsigned(*sample.gpu_us);
    line += " present_mode=" + std::string(FramePresentModeName(sample.present_mode));
    line += " pacing_target_us=" + Unsigned(sample.pacing_target_us);
    line += " flags=" + FlagsText(sample.dropped, sample.timeout);
    return line;
}

// One read of a whole log. It fills the frame records and, when asked, the
// optional session metadata comment line (#589), the schema v2 session summary
// record (#568) and the optional bottleneck verdict record (#645); the shorter
// overloads below expose one output each.
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionSummary* summary, FrameLogSessionMetadata* metadata,
                       BottleneckVerdict* verdict, std::string* error) {
    if (samples) samples->clear();
    if (summary) *summary = FrameLogSessionSummary{};
    if (metadata) *metadata = FrameLogSessionMetadata{};
    if (verdict) *verdict = BottleneckVerdict{};
    if (error) error->clear();
    const std::string header = FrameLogHeaderLine();
    bool seen_header = false;
    uint32_t version = 0;
    bool seen_session = false;
    bool seen_verdict = false;
    bool seen_update = false;
    FramePeriodStatistics session{};
    BottleneckVerdict parsed_verdict{};
    FrameLogSessionUpdate parsed_update{};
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
            // Issue #934: the late session update comment line sits beside the
            // session line. A malformed or repeated update line is refused
            // instead of skipped as an ordinary comment, so a broken update is
            // never silently dropped from the comparison.
            const std::string update_prefix = kFrameLogSessionUpdatePrefix;
            if (line.rfind(update_prefix, 0) == 0 &&
                (line.size() == update_prefix.size() ||
                 line[update_prefix.size()] == ' ')) {
                if (seen_update) {
                    if (error) *error = "duplicate session update record";
                    return false;
                }
                FrameLogSessionUpdate update{};
                if (!ParseFrameLogSessionUpdate(line, &update)) {
                    if (error) *error = "malformed session update line '" + line + "'";
                    return false;
                }
                parsed_update = update;
                seen_update = true;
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
        if (line == "verdict" || line.compare(0, 8, "verdict ") == 0) {
            // The optional bottleneck verdict record (#645) is a schema v2
            // record written after the frame records and before the session
            // summary. It is refused in a v1 log, when repeated, or after the
            // session summary.
            if (version < 2) {
                if (error) *error = "verdict record requires schema v2";
                return false;
            }
            if (seen_verdict) {
                if (error) *error = "duplicate verdict record";
                return false;
            }
            if (seen_session) {
                if (error) *error = "verdict record after session summary";
                return false;
            }
            if (!ParseFrameLogVerdict(line, &parsed_verdict, error)) return false;
            parsed_verdict.present = true;
            seen_verdict = true;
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
            if (!ParseSessionLine(line, version, &session, error)) return false;
            seen_session = true;
            continue;
        }
        if (seen_session) {
            if (error) *error = "frame record after session summary";
            return false;
        }
        if (seen_verdict) {
            if (error) *error = "frame record after verdict record";
            return false;
        }
        FrameLogSample sample{};
        if (!ParseRecordLine(line, version, &sample, error)) return false;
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
    size_t gpu_records = 0;
    for (const FrameLogSample& sample : parsed) {
        if (sample.gpu_us.has_value()) ++gpu_records;
    }
    if (seen_session && session.gpu_frames != 0 && session.gpu_frames != gpu_records) {
        if (error) {
            *error = "session summary gpu_frames " + std::to_string(session.gpu_frames) +
                     " does not match " + std::to_string(gpu_records) + " gpu_us records";
        }
        return false;
    }
    if (samples) *samples = std::move(parsed);
    if (summary) {
        summary->present = seen_session;
        summary->period = session;
    }
    if (verdict) *verdict = parsed_verdict;
    if (metadata && seen_update) {
        // Issue #934: the late update takes precedence over the boot session
        // line's adapter and resolution (which records `unknown` for a render
        // size boot cannot know). Applied after the whole pass so line order
        // does not matter; a boot whose swap chain never existed carries no
        // update line and keeps its session values, `unknown` included.
        metadata->late_update = parsed_update;
        if (!parsed_update.resolution.empty()) metadata->resolution = parsed_update.resolution;
        if (!parsed_update.adapter.empty()) metadata->adapter = parsed_update.adapter;
    }
    return true;
}

bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       std::string* error) {
    return ParseFrameLogText(text, samples, static_cast<FrameLogSessionSummary*>(nullptr),
                             static_cast<FrameLogSessionMetadata*>(nullptr),
                             static_cast<BottleneckVerdict*>(nullptr), error);
}

bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionSummary* summary, std::string* error) {
    return ParseFrameLogText(text, samples, summary,
                             static_cast<FrameLogSessionMetadata*>(nullptr),
                             static_cast<BottleneckVerdict*>(nullptr), error);
}

bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionMetadata* metadata, std::string* error) {
    return ParseFrameLogText(text, samples, static_cast<FrameLogSessionSummary*>(nullptr), metadata,
                             static_cast<BottleneckVerdict*>(nullptr), error);
}

bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       BottleneckVerdict* verdict, std::string* error) {
    return ParseFrameLogText(text, samples, static_cast<FrameLogSessionSummary*>(nullptr),
                             static_cast<FrameLogSessionMetadata*>(nullptr), verdict, error);
}

bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionSummary* summary, FrameLogSessionMetadata* metadata,
                       std::string* error) {
    return ParseFrameLogText(text, samples, summary, metadata,
                             static_cast<BottleneckVerdict*>(nullptr), error);
}

bool ReadFrameLogFile(const std::string& path, std::vector<FrameLogSample>* samples,
                      std::string* error) {
    return ReadFrameLogFile(path, samples, static_cast<FrameLogSessionSummary*>(nullptr),
                            static_cast<FrameLogSessionMetadata*>(nullptr),
                            static_cast<BottleneckVerdict*>(nullptr), error);
}

bool ReadFrameLogFile(const std::string& path, std::vector<FrameLogSample>* samples,
                      FrameLogSessionMetadata* metadata, std::string* error) {
    return ReadFrameLogFile(path, samples, static_cast<FrameLogSessionSummary*>(nullptr), metadata,
                            static_cast<BottleneckVerdict*>(nullptr), error);
}

bool ReadFrameLogFile(const std::string& path, std::vector<FrameLogSample>* samples,
                      FrameLogSessionSummary* summary, FrameLogSessionMetadata* metadata,
                      BottleneckVerdict* verdict, std::string* error) {
    if (metadata) *metadata = FrameLogSessionMetadata{};
    if (verdict) *verdict = BottleneckVerdict{};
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
    return ParseFrameLogText(text, samples, summary, metadata, verdict, error);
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
    has_session_line_ = metadata.present;
    EmitSessionUpdateIfPending();
}

FrameLogWriter::~FrameLogWriter() {
    Finish();
}

void FrameLogWriter::Finish() {
    if (finished_) return;
    finished_ = true;
    if (!file_ || failed_) return;
    // Issue #934: an update that arrived after the last record still lands
    // before the verdict and summary records.
    EmitSessionUpdateIfPending();
    if (!file_ || failed_) return;
    std::vector<uint64_t> periods;
    periods.reserve(samples_.size());
    std::vector<uint64_t> gpu;
    for (const FrameLogSample& sample : samples_) {
        periods.push_back(sample.cpu_us + sample.gpu_wait_us);
        if (sample.gpu_us.has_value()) gpu.push_back(*sample.gpu_us);
    }
    FramePeriodStatistics period = SummarizePeriodValues(&periods, kFrameLogHitchThresholdUs);
    SummarizeGpuValues(&gpu, &period);
    const BottleneckVerdict verdict =
        EvaluateBottleneckVerdict(SummarizeBottleneckRun(samples_));
    samples_.clear();
    const std::string verdict_line = FormatFrameLogBottleneckVerdict(verdict) + "\n";
    const std::string line = FormatFrameLogSessionSummary(period) + "\n";
    if (std::fwrite(verdict_line.data(), 1, verdict_line.size(), file_) != verdict_line.size() ||
        std::fwrite(line.data(), 1, line.size(), file_) != line.size() ||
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
    // Issue #934: emit the late session update once, before the first frame
    // record that follows the swap-chain creation.
    EmitSessionUpdateIfPending();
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
    // The records that reached the file feed the summary and the verdict; a
    // record that failed to write is never counted.
    samples_.push_back(sample);
}

void FrameLogWriter::Flush() {
    if (!file_ || failed_) return;
    EmitSessionUpdateIfPending();
    if (!file_ || failed_) return;
    if (std::fflush(file_) != 0) Fail();
}

// Issue #934: writes the one late session update comment line when the hook
// recorded one and the log carries a session metadata line to sit beside. The
// pending update is taken once; a log without a session line discards it and
// keeps the exact byte shape it had before, so a gate-off boot writes no update
// line either.
void FrameLogWriter::EmitSessionUpdateIfPending() {
    if (!file_ || failed_ || update_written_) return;
    const FrameLogSessionUpdate update = TakePendingFrameLogSessionUpdate();
    if (!update.present) return;
    if (!has_session_line_) return;
    const std::string line = FrameLogSessionUpdateLine(update);
    if (line.empty()) return;
    const std::string terminated = line + "\n";
    if (std::fwrite(terminated.data(), 1, terminated.size(), file_) != terminated.size() ||
        std::fflush(file_) != 0) {
        Fail();
        return;
    }
    update_written_ = true;
}

// Clears the internal session transport variable from this process after the
// writer has consumed it, so one boot hands the metadata over exactly once.
void ConsumeFrameLogSessionEnvironment() noexcept {
#if defined(_WIN32)
    SetEnvironmentVariableA(kFrameLogSessionEnvName, nullptr);
    _putenv_s(kFrameLogSessionEnvName, "");
#else
    unsetenv(kFrameLogSessionEnvName);
#endif
}

FrameLogWriter* FrameLogWriter::FromEnvironment() {
    // The switch is read once: a run either logs every frame or none, and the
    // file is opened before the first frame that asks for it.
    static std::unique_ptr<FrameLogWriter> writer = []() -> std::unique_ptr<FrameLogWriter> {
        if (!FrameLogSwitchOn(std::getenv(kFrameLogSwitchName))) return nullptr;
        const char* path = std::getenv(kFrameLogPathName);
        if (!path || !path[0]) return nullptr;
        // Issue #649: one-time metadata handed in at boot, transported from the
        // runner in the internal environment variable so it reaches the writer
        // module (the d3d12_xs shim) and a child-process writer too. The value
        // is consumed here, written right after the version header and before
        // frame 0, and never seen again. A malformed value fails closed: no
        // log is opened and no partial or made-up session line is written.
        // With the variable absent or empty the in-module pending store is the
        // fallback for tests and same-module callers.
        FrameLogSessionMetadata metadata{};
        const char* encoded = std::getenv(kFrameLogSessionEnvName);
        if (encoded != nullptr && encoded[0] != '\0') {
            const std::string line(encoded);
            ConsumeFrameLogSessionEnvironment();
            // Both channels are spent together, so a same-module writer that
            // published through the environment spends its store as well and
            // the one-time contract holds whichever path delivered the line.
            (void)TakePendingSessionMetadata();
            if (!ParseFrameLogSessionMetadata(line, &metadata)) {
                std::fprintf(stderr,
                             "[blackwall][frame_log] malformed %s value; frame log not opened\n",
                             kFrameLogSessionEnvName);
                return nullptr;
            }
        } else {
            if (encoded != nullptr) ConsumeFrameLogSessionEnvironment();
            metadata = TakePendingSessionMetadata();
        }
        auto opened = std::make_unique<FrameLogWriter>(path, metadata);
        if (!opened->ok()) return nullptr;
        return opened;
    }();
    return writer.get();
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
    std::vector<uint64_t> gpu;
    periods.reserve(samples.size());
    for (const FrameLogSample& sample : samples) {
        periods.push_back(sample.cpu_us + sample.gpu_wait_us);
        if (sample.gpu_us.has_value()) gpu.push_back(*sample.gpu_us);
    }
    FramePeriodStatistics stats = SummarizePeriodValues(&periods, hitch_threshold_us);
    SummarizeGpuValues(&gpu, &stats);
    return stats;
}

std::string FormatFrameLogSessionSummary(const FramePeriodStatistics& period) {
    std::string line = "session frames=" + Unsigned(period.frames) +
                       " period_mean_us=" + Unsigned(period.mean_us) +
                       " period_p95_us=" + Unsigned(period.p95_us) +
                       " period_p99_us=" + Unsigned(period.p99_us) +
                       " period_low1_us=" + Unsigned(period.low1_us) +
                       " period_max_us=" + Unsigned(period.max_us) +
                       " hitches=" + Unsigned(period.hitches) +
                       " hitch_threshold_us=" + Unsigned(period.hitch_threshold_us);
    // The optional GPU block is written only when records carried gpu_us, so a
    // log without GPU time keeps the v2 session line.
    if (period.gpu_frames > 0) {
        line += " gpu_frames=" + Unsigned(period.gpu_frames) +
                " gpu_mean_us=" + Unsigned(period.gpu_mean_us) +
                " gpu_p95_us=" + Unsigned(period.gpu_p95_us) +
                " gpu_max_us=" + Unsigned(period.gpu_max_us);
    }
    return line;
}

// ---------------------------------------------------------------------------
// Issue #1000: the lock-free 64-frame CPU frame-gap flight recorder.
// ---------------------------------------------------------------------------
namespace {

struct CpuFlightRingSlot {
    std::atomic<uint64_t> frame{0};
    std::atomic<uint64_t> timestamp_us{0};
    std::atomic<uint64_t> frame_gap_us{0};
    std::atomic<uint64_t> pre_submit_gap_us{0};
};

// Mailbox slot states: 0 empty, 1 being written or read, 2 full.
struct CpuFlightMailboxSlot {
    std::atomic<uint32_t> state{0};
    CpuFlightSnapshot snapshot{};
};

std::atomic<CpuFlightRecorder*>& CpuFlightProcessSlot() noexcept {
    return diag_process::SharedDiagState().cpu_flight_recorder;
}

std::mutex& CpuFlightProcessMutex() {
    static std::mutex mutex;
    return mutex;
}

CpuFlightRecorder* g_process_flight_recorder = nullptr;

// Registered by FromEnvironment so the background formatter thread is told to
// stop and joined during an orderly process exit.
void StopProcessCpuFlightRecorderAtExit() {
    if (g_process_flight_recorder != nullptr) {
        g_process_flight_recorder->Stop();
    }
}

}  // namespace

struct CpuFlightRecorder::State {
    Config config{};
    ClockFn clock;
    SinkFn sink;

    // The 64-frame ring: the recording thread is the only writer, each slot
    // field is a relaxed atomic and the mailbox copy reads them relaxed too.
    std::array<CpuFlightRingSlot, kCpuFlightRecorderRingFrames> ring{};
    uint64_t write_count = 0;
    std::atomic_flag copy_flag = ATOMIC_FLAG_INIT;

    // The two-slot lock-free mailbox between the recording path and the
    // background formatter thread.
    std::array<CpuFlightMailboxSlot, kCpuFlightRecorderMailboxSlots> mailbox{};
    std::atomic<uint64_t> sequence{0};
    std::atomic<uint64_t> next_trigger_us{0};
    std::atomic<uint64_t> snapshots{0};
    std::atomic<uint64_t> suppressed{0};

    // Formatter thread lifecycle: control path only, never touched on the hot
    // path.
    std::thread formatter;
    std::atomic<bool> running{false};
    std::mutex control_mutex;
    std::mutex sink_mutex;

    uint64_t NowUs() const {
        if (clock) return clock();
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }

    void SpinLockCopy() noexcept {
        while (copy_flag.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
    }
    void SpinUnlockCopy() noexcept { copy_flag.clear(std::memory_order_release); }

    void EmitIntoMailbox(const CpuFlightSnapshot& snapshot) noexcept {
        for (int attempt = 0; attempt < 3; ++attempt) {
            for (std::size_t i = 0; i < kCpuFlightRecorderMailboxSlots; ++i) {
                CpuFlightMailboxSlot& slot = mailbox[i];
                uint32_t expected = 0;
                if (slot.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel,
                                                       std::memory_order_relaxed)) {
                    slot.snapshot = snapshot;
                    slot.state.store(2, std::memory_order_release);
                    return;
                }
            }
            // Both slots are full: drop the older one (slot 0) to make room for
            // this snapshot; a slot the formatter holds right now is left alone.
            CpuFlightMailboxSlot& oldest = mailbox[0];
            uint32_t expected = 2;
            if (oldest.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel,
                                                     std::memory_order_relaxed)) {
                oldest.snapshot = snapshot;
                oldest.state.store(2, std::memory_order_release);
                suppressed.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            std::this_thread::yield();
        }
        suppressed.fetch_add(1, std::memory_order_relaxed);
    }

    // Caller holds the copy lock. Copies the ring oldest first into a fixed
    // snapshot and publishes it to the mailbox; allocates nothing.
    void PublishSnapshot(bool armed) noexcept {
        CpuFlightSnapshot snapshot{};
        snapshot.sequence = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
        snapshot.armed_snapshot = armed;
        const uint64_t count = write_count < kCpuFlightRecorderRingFrames
                                   ? write_count
                                   : kCpuFlightRecorderRingFrames;
        snapshot.count = static_cast<uint32_t>(count);
        if (count > 0) {
            const uint64_t newest = (write_count - 1) % kCpuFlightRecorderRingFrames;
            snapshot.trigger_frame = ring[newest].frame.load(std::memory_order_relaxed);
            snapshot.trigger_frame_gap_us =
                ring[newest].frame_gap_us.load(std::memory_order_relaxed);
            snapshot.trigger_pre_submit_gap_us =
                ring[newest].pre_submit_gap_us.load(std::memory_order_relaxed);
            snapshot.frame_gap_exceeded =
                snapshot.trigger_frame_gap_us > config.frame_gap_threshold_us;
            snapshot.pre_submit_gap_exceeded =
                snapshot.trigger_pre_submit_gap_us > config.pre_submit_gap_threshold_us;
            const uint64_t start = write_count >= kCpuFlightRecorderRingFrames
                                       ? write_count % kCpuFlightRecorderRingFrames
                                       : 0;
            for (uint64_t i = 0; i < count; ++i) {
                const CpuFlightRingSlot& slot =
                    ring[(start + i) % kCpuFlightRecorderRingFrames];
                CpuFlightFrame& out = snapshot.frames[i];
                out.frame = slot.frame.load(std::memory_order_relaxed);
                out.timestamp_us = slot.timestamp_us.load(std::memory_order_relaxed);
                out.frame_gap_us = slot.frame_gap_us.load(std::memory_order_relaxed);
                out.pre_submit_gap_us = slot.pre_submit_gap_us.load(std::memory_order_relaxed);
            }
        }
        EmitIntoMailbox(snapshot);
    }

    void Deliver(const std::string& text) {
        snapshots.fetch_add(1, std::memory_order_relaxed);
        SinkFn sink_copy;
        {
            std::lock_guard<std::mutex> lock(sink_mutex);
            sink_copy = sink;
        }
        if (sink_copy) {
            sink_copy(text);
        } else {
            std::fprintf(stderr, "%s\n", text.c_str());
        }
    }

    void FormatterLoop() {
        while (running.load(std::memory_order_acquire)) {
            bool did_work = false;
            for (std::size_t i = 0; i < kCpuFlightRecorderMailboxSlots; ++i) {
                CpuFlightMailboxSlot& slot = mailbox[i];
                uint32_t expected = 2;
                if (slot.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel,
                                                       std::memory_order_relaxed)) {
                    CpuFlightSnapshot snapshot = slot.snapshot;
                    slot.state.store(0, std::memory_order_release);
                    Deliver(FormatCpuFlightSnapshot(snapshot));
                    did_work = true;
                }
            }
            if (!did_work) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

bool CpuFlightRecorderSwitchOn(const char* value) noexcept {
    return value != nullptr && std::strcmp(value, "1") == 0;
}

std::atomic<bool>& CpuFlightRecorderArmedFlag() noexcept {
    auto& shared = diag_process::SharedDiagState();
    static const bool resolved = [] {
        auto& state = diag_process::SharedDiagState();
        bool expected = false;
        if (state.cpu_flight_resolved.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel, std::memory_order_acquire)) {
            state.cpu_flight_armed.store(
                CpuFlightRecorderSwitchOn(std::getenv(kCpuFlightRecorderSwitchName)),
                std::memory_order_release);
        }
        return true;
    }();
    (void)resolved;
    return shared.cpu_flight_armed;
}

std::string FormatCpuFlightSnapshot(const CpuFlightSnapshot& snapshot) {
    std::string out;
    out.reserve(160 + 96 * static_cast<std::size_t>(snapshot.count));
    char line[192] = {};
    std::snprintf(line, sizeof(line),
                  "[Blackwall][cpu-flight] snapshot=%llu trigger_frame=%llu "
                  "frame_gap_us=%llu pre_submit_gap_us=%llu frame_gap_exceeded=%u "
                  "pre_submit_gap_exceeded=%u armed=%u frames=%u",
                  static_cast<unsigned long long>(snapshot.sequence),
                  static_cast<unsigned long long>(snapshot.trigger_frame),
                  static_cast<unsigned long long>(snapshot.trigger_frame_gap_us),
                  static_cast<unsigned long long>(snapshot.trigger_pre_submit_gap_us),
                  snapshot.frame_gap_exceeded ? 1u : 0u,
                  snapshot.pre_submit_gap_exceeded ? 1u : 0u,
                  snapshot.armed_snapshot ? 1u : 0u, static_cast<unsigned>(snapshot.count));
    out += line;
    for (uint32_t i = 0; i < snapshot.count; ++i) {
        const CpuFlightFrame& frame = snapshot.frames[i];
        std::snprintf(line, sizeof(line),
                      "\nframe=%llu timestamp_us=%llu frame_gap_us=%llu "
                      "pre_submit_gap_us=%llu",
                      static_cast<unsigned long long>(frame.frame),
                      static_cast<unsigned long long>(frame.timestamp_us),
                      static_cast<unsigned long long>(frame.frame_gap_us),
                      static_cast<unsigned long long>(frame.pre_submit_gap_us));
        out += line;
    }
    return out;
}

CpuFlightRecorder::CpuFlightRecorder() : CpuFlightRecorder(Config{}) {}

CpuFlightRecorder::CpuFlightRecorder(Config config) : state_(std::make_unique<State>()) {
    state_->config = config;
}

CpuFlightRecorder::~CpuFlightRecorder() { Stop(); }

void CpuFlightRecorder::Start() {
    if (!state_) return;
    State& state = *state_;
    std::lock_guard<std::mutex> lock(state.control_mutex);
    if (state.running.load(std::memory_order_acquire)) return;
    state.running.store(true, std::memory_order_release);
    state.formatter = std::thread([&state] { state.FormatterLoop(); });
}

void CpuFlightRecorder::Stop() {
    if (!state_) return;
    State& state = *state_;
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(state.control_mutex);
        if (!state.running.load(std::memory_order_acquire)) return;
        state.running.store(false, std::memory_order_release);
        worker = std::move(state.formatter);
    }
    if (worker.joinable()) worker.join();
}

void CpuFlightRecorder::SetClock(ClockFn clock) {
    if (!state_) return;
    State& state = *state_;
    state.SpinLockCopy();
    state.clock = std::move(clock);
    state.SpinUnlockCopy();
}

void CpuFlightRecorder::SetSink(SinkFn sink) {
    if (!state_) return;
    std::lock_guard<std::mutex> lock(state_->sink_mutex);
    state_->sink = std::move(sink);
}

void CpuFlightRecorder::RecordFrame(uint64_t frame, uint64_t frame_gap_us,
                                    uint64_t pre_submit_gap_us) noexcept {
    if (!state_) return;
    State& state = *state_;
    // The ring, write_count and clock all live under the copy lock now that
    // TriggerSnapshot and other frame producers may run concurrently.
    state.SpinLockCopy();
    const uint64_t timestamp = state.NowUs();
    CpuFlightRingSlot& slot = state.ring[state.write_count % kCpuFlightRecorderRingFrames];
    slot.frame.store(frame, std::memory_order_relaxed);
    slot.timestamp_us.store(timestamp, std::memory_order_relaxed);
    slot.frame_gap_us.store(frame_gap_us, std::memory_order_relaxed);
    slot.pre_submit_gap_us.store(pre_submit_gap_us, std::memory_order_relaxed);
    ++state.write_count;

    const bool frame_gap_hit = frame_gap_us > state.config.frame_gap_threshold_us;
    const bool pre_submit_hit = pre_submit_gap_us > state.config.pre_submit_gap_threshold_us;
    if (frame_gap_hit || pre_submit_hit) {
        if (timestamp < state.next_trigger_us.load(std::memory_order_relaxed)) {
            state.suppressed.fetch_add(1, std::memory_order_relaxed);
        } else {
            state.next_trigger_us.store(timestamp + state.config.cooldown_us,
                                        std::memory_order_relaxed);
            state.PublishSnapshot(false);
        }
    }
    state.SpinUnlockCopy();
}

void CpuFlightRecorder::TriggerSnapshot(bool ignore_cooldown) noexcept {
    if (!state_) return;
    State& state = *state_;
    state.SpinLockCopy();
    const uint64_t timestamp = state.NowUs();
    if (!ignore_cooldown &&
        timestamp < state.next_trigger_us.load(std::memory_order_relaxed)) {
        state.suppressed.fetch_add(1, std::memory_order_relaxed);
        state.SpinUnlockCopy();
        return;
    }
    state.next_trigger_us.store(timestamp + state.config.cooldown_us,
                                std::memory_order_relaxed);
    state.PublishSnapshot(true);
    state.SpinUnlockCopy();
}

uint64_t CpuFlightRecorder::snapshot_count() const noexcept {
    return state_ ? state_->snapshots.load(std::memory_order_relaxed) : 0;
}

uint64_t CpuFlightRecorder::suppressed_count() const noexcept {
    return state_ ? state_->suppressed.load(std::memory_order_relaxed) : 0;
}

CpuFlightRecorder* CpuFlightRecorder::FromEnvironment() {
    std::atomic<CpuFlightRecorder*>& slot = CpuFlightProcessSlot();
    CpuFlightRecorder* existing = slot.load(std::memory_order_acquire);
    if (existing != nullptr) return existing;
    (void)CpuFlightRecorderArmedFlag();
    if (!CpuFlightRecorderArmed()) return nullptr;
    std::lock_guard<std::mutex> lock(CpuFlightProcessMutex());
    existing = slot.load(std::memory_order_acquire);
    if (existing != nullptr) return existing;
    auto* recorder = new CpuFlightRecorder();
    recorder->Start();
    g_process_flight_recorder = recorder;
    std::atexit(&StopProcessCpuFlightRecorderAtExit);
    slot.store(recorder, std::memory_order_release);
    return recorder;
}

std::vector<FrameLogSessionMismatch> CompareFrameLogSessionMetadata(
    const FrameLogSessionMetadata& baseline,
    const FrameLogSessionMetadata& candidate) {
    std::vector<FrameLogSessionMismatch> mismatches;
    // Issue #934: the late session update takes precedence over the boot
    // session values in the comparability verdict. The parser already applies
    // it to the metadata fields; the preference is repeated here so metadata
    // assembled by a caller with a late update follows the same rule.
    const auto effective_adapter = [](const FrameLogSessionMetadata& metadata)
        -> const std::string& {
        if (metadata.late_update.present && !metadata.late_update.adapter.empty()) {
            return metadata.late_update.adapter;
        }
        return metadata.adapter;
    };
    const auto effective_resolution = [](const FrameLogSessionMetadata& metadata)
        -> const std::string& {
        if (metadata.late_update.present && !metadata.late_update.resolution.empty()) {
            return metadata.late_update.resolution;
        }
        return metadata.resolution;
    };
    const std::string& baseline_adapter = effective_adapter(baseline);
    const std::string& candidate_adapter = effective_adapter(candidate);
    const std::string& baseline_resolution = effective_resolution(baseline);
    const std::string& candidate_resolution = effective_resolution(candidate);
    // Fields absent on either side are older logs without metadata and are not
    // mismatches: nothing can be said about a field one log never recorded.
    if (!baseline.build_id.empty() && !candidate.build_id.empty() &&
        baseline.build_id != candidate.build_id) {
        mismatches.push_back({"build_id", baseline.build_id, candidate.build_id});
    }
    if (!baseline_adapter.empty() && !candidate_adapter.empty() &&
        baseline_adapter != candidate_adapter) {
        mismatches.push_back({"adapter", baseline_adapter, candidate_adapter});
    }
    if (!baseline_resolution.empty() && !candidate_resolution.empty() &&
        baseline_resolution != candidate_resolution) {
        mismatches.push_back({"resolution", baseline_resolution, candidate_resolution});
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
    result.baseline_verdict = EvaluateBottleneckVerdict(SummarizeBottleneckRun(baseline));
    result.candidate_verdict = EvaluateBottleneckVerdict(SummarizeBottleneckRun(candidate));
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
    // Issue #855: the GPU duration rows exist only when both logs carry gpu_us
    // records. Either log without them names the reason and raises no GPU
    // violation, so the GPU budget can never pass a log that measured no GPU
    // time silently.
    const bool baseline_gpu = result.baseline_period.gpu_frames > 0;
    const bool candidate_gpu = result.candidate_period.gpu_frames > 0;
    result.gpu_compared = baseline_gpu && candidate_gpu;
    if (!result.gpu_compared) {
        if (!baseline_gpu && !candidate_gpu) {
            result.gpu_not_compared_reason =
                "baseline and candidate logs carry no gpu_us records";
        } else if (!baseline_gpu) {
            result.gpu_not_compared_reason = "baseline log carries no gpu_us records";
        } else {
            result.gpu_not_compared_reason = "candidate log carries no gpu_us records";
        }
    }
    if (options.gpu_hitch_threshold_us.has_value()) {
        const uint64_t gpu_threshold = *options.gpu_hitch_threshold_us;
        for (const FrameLogSample& sample : baseline) {
            if (sample.gpu_us.has_value() && *sample.gpu_us > gpu_threshold) {
                ++result.baseline_gpu_hitches;
            }
        }
        for (const FrameLogSample& sample : candidate) {
            if (sample.gpu_us.has_value() && *sample.gpu_us > gpu_threshold) {
                ++result.candidate_gpu_hitches;
            }
        }
    }
    const int64_t gpu_p95_delta =
        static_cast<int64_t>(result.candidate_period.gpu_p95_us) -
        static_cast<int64_t>(result.baseline_period.gpu_p95_us);
    if (options.check_gpu_p95 && result.gpu_compared &&
        gpu_p95_delta > options.max_gpu_p95_delta_us) {
        result.violations.push_back("gpu p95 delta " + std::to_string(gpu_p95_delta) +
                                    " us exceeds " +
                                    std::to_string(options.max_gpu_p95_delta_us) + " us");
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
    const auto gpu_line = [&out, &options](const char* name, const FramePeriodStatistics& p,
                                           size_t hitches) {
        out += name;
        out += ": ";
        if (p.gpu_frames == 0) {
            out += "not measured (no gpu_us records)\n";
            return;
        }
        out += Unsigned(p.gpu_frames) + " frames, mean " + Unsigned(p.gpu_mean_us) + " us, p95 " +
               Unsigned(p.gpu_p95_us) + " us, max " + Unsigned(p.gpu_max_us) + " us";
        if (options.gpu_hitch_threshold_us.has_value()) {
            out += ", hitches " + Unsigned(hitches) + " (threshold " +
                   Unsigned(*options.gpu_hitch_threshold_us) + " us)";
        }
        out += "\n";
    };
    gpu_line("baseline gpu", comparison.baseline_period, comparison.baseline_gpu_hitches);
    gpu_line("candidate gpu", comparison.candidate_period, comparison.candidate_gpu_hitches);
    const auto verdict_block = [&out](const char* name, const BottleneckVerdict& v) {
        out += name;
        if (!v.present) {
            out += " verdict: (absent)\n";
            return;
        }
        out += " verdict: ";
        if (v.insufficient_evidence) {
            out += "insufficient evidence (frames " + Unsigned(v.frames) + ", minimum " +
                   Unsigned(v.min_frames) + ")\n";
        } else if (!v.has_rule) {
            out += "within budget (no rule fired, frames " + Unsigned(v.frames) + ")\n";
        } else {
            out += std::string(BottleneckRuleName(v.rule)) + " (" +
                   (v.thread_role == BottleneckThreadRole::TitleThread ? "title thread" :
                                                                          "runner thread") +
                   ", role " + v.thread_name + ")\n";
            for (const BottleneckRuleHit& hit : v.rules) {
                out += "  rule fired: " + std::string(BottleneckRuleName(hit.rule)) +
                       " evidence: " + hit.evidence + "\n";
            }
        }
        if (v.has_attributed_frame) {
            out += "  attributed slow frame: frame " + Unsigned(v.attributed_frame) +
                   ", period " + Unsigned(v.attributed_period_us) + " us (" +
                   (v.attributed_role == BottleneckThreadRole::TitleThread ? "title thread" :
                                                                            "runner thread") +
                   ")\n";
        }
        out += "  background compiles: " + Unsigned(v.compile_count);
        if (v.compile_burst) out += " (burst in slow window)";
        out += "\n";
    };
    verdict_block("baseline", comparison.baseline_verdict);
    verdict_block("candidate", comparison.candidate_verdict);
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
    // The GPU duration delta is reported on its own line and only when both
    // logs measured it; the frame period delta above is untouched by it.
    if (comparison.baseline_period.gpu_frames > 0 && comparison.candidate_period.gpu_frames > 0) {
        const int64_t gpu_mean_delta =
            static_cast<int64_t>(comparison.candidate_period.gpu_mean_us) -
            static_cast<int64_t>(comparison.baseline_period.gpu_mean_us);
        const int64_t gpu_p95_delta =
            static_cast<int64_t>(comparison.candidate_period.gpu_p95_us) -
            static_cast<int64_t>(comparison.baseline_period.gpu_p95_us);
        out += "gpu delta: mean " + std::to_string(gpu_mean_delta) + " us, p95 " +
               std::to_string(gpu_p95_delta) + " us\n";
    }
    // Issue #855: the GPU p95 budget row names the metric and the delta when
    // both logs measured GPU time, and names why it was not compared when
    // either log carried no gpu_us record instead of leaving the row out.
    if (options.check_gpu_p95) {
        if (comparison.gpu_compared) {
            const int64_t gpu_p95_delta =
                static_cast<int64_t>(comparison.candidate_period.gpu_p95_us) -
                static_cast<int64_t>(comparison.baseline_period.gpu_p95_us);
            out += "gpu p95: delta " + std::to_string(gpu_p95_delta) + " us, budget " +
                   std::to_string(options.max_gpu_p95_delta_us) + " us\n";
        } else {
            out += "gpu p95: not compared (" + comparison.gpu_not_compared_reason + ")\n";
        }
    }
    if (options.gpu_hitch_threshold_us.has_value() && !comparison.gpu_compared) {
        out += "gpu hitches: not compared (" + comparison.gpu_not_compared_reason + ")\n";
    }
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
    // Issue #855: the GPU rows are additive and appear only when a GPU option
    // is requested, so a report with no GPU option keeps the exact shape it
    // had before. When either log carries no gpu_us record the report says
    // not compared with the named reason instead of reporting a delta.
    const bool gpu_hitch_requested = options.gpu_hitch_threshold_us.has_value();
    if (options.check_gpu_p95 || gpu_hitch_requested) {
        out += std::string("  \"gpu_compared\": ") +
               (comparison.gpu_compared ? "true" : "false") + ",\n";
        if (!comparison.gpu_compared) {
            out += "  \"gpu_not_compared_reason\": \"" +
                   JsonEscape(comparison.gpu_not_compared_reason) + "\",\n";
        } else {
            out += "  \"gpu_delta_us\": {\"mean\": " +
                   std::to_string(static_cast<int64_t>(comparison.candidate_period.gpu_mean_us) -
                                  static_cast<int64_t>(comparison.baseline_period.gpu_mean_us)) +
                   ", \"p95\": " +
                   std::to_string(static_cast<int64_t>(comparison.candidate_period.gpu_p95_us) -
                                  static_cast<int64_t>(comparison.baseline_period.gpu_p95_us)) +
                   "},\n";
        }
        if (options.check_gpu_p95) {
            out += "  \"gpu_p95_budget_us\": " +
                   std::to_string(options.max_gpu_p95_delta_us) + ",\n";
        }
        if (gpu_hitch_requested && comparison.gpu_compared) {
            out += "  \"gpu_hitches\": {\"baseline\": " +
                   Unsigned(comparison.baseline_gpu_hitches) + ", \"candidate\": " +
                   Unsigned(comparison.candidate_gpu_hitches) + ", \"threshold_us\": " +
                   Unsigned(*options.gpu_hitch_threshold_us) + "},\n";
        }
    }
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
