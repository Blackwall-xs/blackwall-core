// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #649: the session metadata line for the frame log, built at boot from
// runner state and handed to the frame log writer once.

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/frame_log_session.h"

#include <ctime>

#include "blackwall/version.hpp"

namespace blackwall {

namespace {

// A session value may contain no space, control character (< 0x20), DEL
// (0x7f) or non-ASCII byte (>= 0x80): the session line is a comment whose
// tokens are key=value split on single spaces. ASCII spaces and tabs at both
// ends are trimmed first, so " Gen9 " becomes "Gen9" instead of "_Gen9_".
// Interior invalid bytes are replaced with one '_' (a run collapses to one
// underscore), a leading invalid run is dropped and a trailing invalid run
// leaves one '_', so a value keeps its identity while staying encodable.
std::string SanitizeValueChars(const std::string& value) {
    size_t first = 0;
    while (first < value.size() && (value[first] == ' ' || value[first] == '\t')) ++first;
    size_t last = value.size();
    while (last > first && (value[last - 1] == ' ' || value[last - 1] == '\t')) --last;
    std::string out;
    out.reserve(last - first);
    bool prev_underscore = false;
    for (size_t i = first; i < last; ++i) {
        const char c = value[i];
        const unsigned char byte = static_cast<unsigned char>(c);
        const bool invalid = byte <= 0x20 || byte == 0x7f || byte >= 0x80;
        if (invalid) {
            if (!prev_underscore && !out.empty()) {
                out.push_back('_');
                prev_underscore = true;
            }
            continue;
        }
        out.push_back(c);
        prev_underscore = false;
    }
    return out;
}

// One-time store for the session metadata. SetSessionMetadata publishes the
// pending metadata once without marking it consumed; TakePendingSessionMetadata
// returns it and marks it consumed, so a second take yields empty metadata and
// the metadata can reach FrameLogWriter only once - after the version header
// is written and before frame 0. A set after the take is a no-op.
FrameLogSessionMetadata g_pending_metadata{};
bool g_metadata_taken = false;

}  // namespace

FrameLogSessionMetadata BuildSessionMetadata(const std::string& build_id,
                                             const std::string& adapter,
                                             const std::string& resolution,
                                             uint32_t target_fps,
                                             const std::string& switches,
                                             const std::string& session_start_utc) {
    FrameLogSessionMetadata metadata{};
    metadata.present = true;
    metadata.schema_version = kFrameLogSessionMetadataVersion;
    metadata.build_id = SanitizeSessionValue(build_id);
    metadata.adapter = SanitizeSessionValue(adapter);
    metadata.resolution = SanitizeSessionValue(resolution);
    metadata.target_fps = target_fps;
    metadata.switches = SanitizeSessionValue(switches);
    metadata.session_start_utc = SanitizeSessionValue(session_start_utc);
    // Fail closed: if any field could not be encoded (empty after sanitizing a
    // non-empty input), drop the whole metadata to empty.
    if (!build_id.empty() && metadata.build_id.empty()) return FrameLogSessionMetadata{};
    if (!adapter.empty() && metadata.adapter.empty()) return FrameLogSessionMetadata{};
    if (!resolution.empty() && metadata.resolution.empty()) return FrameLogSessionMetadata{};
    if (!switches.empty() && metadata.switches.empty()) return FrameLogSessionMetadata{};
    if (!session_start_utc.empty() && metadata.session_start_utc.empty()) {
        return FrameLogSessionMetadata{};
    }
    return metadata;
}

std::string SanitizeSessionValue(const std::string& value) {
    return SanitizeValueChars(value);
}

std::string SessionBuildId() {
    const std::string id = SanitizeSessionValue(kVersionBanner);
    return id.empty() ? std::string("0.1.0") : id;
}

std::string SessionStartUtc() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
#if defined(_WIN32)
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    char text[32];
    const size_t written = std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return written > 0 ? std::string(text) : std::string();
}

uint32_t TargetFrameRateFromCap(const std::string& frame_cap) noexcept {
    // The runner publishes BLACKWALL_FCAP as a plain decimal: a positive rate
    // is a fixed frame rate in frames per second, "-1" leaves the title's own
    // interval alone and "0" turns pacing off. Anything else, including an
    // empty value or trailing text, means no fixed target.
    if (frame_cap.empty()) return 0;
    uint64_t value = 0;
    for (const char c : frame_cap) {
        if (c < '0' || c > '9') return 0;
        value = value * 10 + static_cast<uint64_t>(c - '0');
        if (value > 0xFFFFFFFFull) return 0;
    }
    return static_cast<uint32_t>(value);
}

FrameLogSessionMetadata BuildSessionMetadataFromBoot(const FrameLogSessionBootInput& input) {
    const std::string adapter = input.adapter.empty() ? std::string("unknown") : input.adapter;
    const std::string resolution =
        input.resolution.empty() ? std::string("unknown") : input.resolution;
    std::string switches = std::string(kFrameLogSwitchName) + "=" +
                           (FrameLogSwitchOn(input.frame_log_switch.c_str()) ? "1" : "0");
    for (const std::string& entry : input.cache_affecting_switches) {
        if (entry.empty()) continue;
        switches += ",";
        switches += entry;
    }
    return BuildSessionMetadata(input.build_id, adapter, resolution,
                                TargetFrameRateFromCap(input.frame_cap), switches,
                                input.session_start_utc);
}

void PublishBootSessionMetadata(bool enabled, const FrameLogSessionBootInput& input) noexcept {
    if (!enabled) return;
    SetSessionMetadata(BuildSessionMetadataFromBoot(input));
}

void SetSessionMetadata(const FrameLogSessionMetadata& metadata) noexcept {
    if (g_metadata_taken) return;
    g_pending_metadata = metadata;
}

FrameLogSessionMetadata TakePendingSessionMetadata() noexcept {
    g_metadata_taken = true;
    FrameLogSessionMetadata taken = g_pending_metadata;
    g_pending_metadata = FrameLogSessionMetadata{};
    return taken;
}

void ResetPendingSessionMetadataForTests() noexcept {
    g_pending_metadata = FrameLogSessionMetadata{};
    g_metadata_taken = false;
}

}  // namespace blackwall
