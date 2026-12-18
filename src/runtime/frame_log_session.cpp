// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #649: the session metadata line for the frame log, built at boot from
// runner state and handed to the frame log writer once, before the header is
// written.

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/frame_log_session.h"

#include <ctime>

#include "blackwall/version.hpp"

namespace blackwall {

namespace {

// A session value may contain no space, control character (< 0x20), DEL
// (0x7f) or non-ASCII byte (>= 0x80): the session line is a comment whose
// tokens are key=value split on single spaces. Replace each invalid byte with
// '_', collapse runs of '_' into one, so a value keeps its identity while
// staying encodable.
std::string SanitizeValueChars(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    bool prev_underscore = false;
    for (const char c : value) {
        const bool invalid = c == ' ' || c < 0x20 || c == 0x7f || static_cast<unsigned char>(c) >= 0x80;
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
    // Drop a trailing underscore so values like "Gen 9 " don't end on '_'.
    if (!out.empty() && out.back() == '_') out.pop_back();
    return out;
}

// One-time store for the session metadata. SetSessionMetadata publishes the
// pending metadata once without marking it consumed; TakePendingSessionMetadata
// returns it and marks it consumed, so a second take yields empty metadata and
// the metadata can reach FrameLogWriter only once - before the header is
// written.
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
    if (!session_start_utc.empty() && metadata.session_start_utc.empty()) return FrameLogSessionMetadata{};
    return metadata;
}

std::string SanitizeSessionValue(const std::string& value) {
    return SanitizeValueChars(value);
}

std::string SessionBuildId() {
    return SanitizeSessionValue(kVersionBanner);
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

void SetSessionMetadata(const FrameLogSessionMetadata& metadata) noexcept {
    if (g_metadata_taken) return;
    g_pending_metadata = metadata;
}

FrameLogSessionMetadata TakePendingSessionMetadata() noexcept {
    g_metadata_taken = true;
    return g_pending_metadata;
}

void ResetPendingSessionMetadataForTests() noexcept {
    g_pending_metadata = FrameLogSessionMetadata{};
    g_metadata_taken = false;
}

}  // namespace blackwall
