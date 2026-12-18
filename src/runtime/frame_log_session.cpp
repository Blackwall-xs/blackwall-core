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

// A single space or control character anywhere in a value breaks the key=value
// encoding of the session comment line (tokens split on single spaces), so the
// whole field is dropped and the metadata is left empty.
bool ValueEncodes(const std::string& value) {
    for (const char c : value) {
        if (c == ' ' || c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

// One-time store for the session metadata. The runner hands it in once at boot
// and FrameLogWriter consumes it before writing the header.
FrameLogSessionMetadata g_pending_metadata{};
bool g_metadata_consumed = false;

}  // namespace

FrameLogSessionMetadata BuildSessionMetadata(const std::string& build_id,
                                             const std::string& adapter,
                                             const std::string& resolution,
                                             uint32_t target_fps,
                                             const std::string& switches,
                                             const std::string& session_start_utc) {
    if (!ValueEncodes(build_id) || !ValueEncodes(adapter) || !ValueEncodes(resolution) ||
        !ValueEncodes(switches) || !ValueEncodes(session_start_utc)) {
        return FrameLogSessionMetadata{};
    }
    FrameLogSessionMetadata metadata{};
    metadata.present = true;
    metadata.schema_version = kFrameLogSessionMetadataVersion;
    metadata.build_id = build_id;
    metadata.adapter = adapter;
    metadata.resolution = resolution;
    metadata.target_fps = target_fps;
    metadata.switches = switches;
    metadata.session_start_utc = session_start_utc;
    return metadata;
}

std::string SanitizeSessionValue(const std::string& value) {
    return ValueEncodes(value) ? value : std::string();
}

std::string SessionBuildId() {
    return kVersionBanner;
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
    if (g_metadata_consumed) return;
    g_pending_metadata = metadata;
    g_metadata_consumed = true;
}

FrameLogSessionMetadata TakePendingSessionMetadata() noexcept {
    if (g_metadata_consumed) return FrameLogSessionMetadata{};
    g_metadata_consumed = true;
    return g_pending_metadata;
}

}  // namespace blackwall
