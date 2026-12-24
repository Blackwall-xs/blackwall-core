// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #649: the session metadata line for the frame log, built at boot from
// runner state and handed to the frame log writer once.

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/frame_log_session.h"

#include <cstdlib>
#include <ctime>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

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

// Issue #934: one-time store for the late session update. The hook records the
// first known swap-chain extent and selected device description once; the
// writer takes the pending update once and emits one `#session_update` line.
// A separate recorded flag keeps a second hook call from re-arming the update
// after the writer already took it.
FrameLogSessionUpdate g_pending_update{};
bool g_update_recorded = false;

// Writes or clears the internal session transport variable. Both the Win32
// environment block (inherited by a child process) and the C runtime copy
// (read by getenv in every module of this process) are updated together, the
// same way the runner publishes its other switches.
void SetSessionEnvironmentValue(const std::string& value) noexcept {
#if defined(_WIN32)
    SetEnvironmentVariableA(kFrameLogSessionEnvName, value.empty() ? nullptr : value.c_str());
    _putenv_s(kFrameLogSessionEnvName, value.c_str());
#else
    if (value.empty()) {
        unsetenv(kFrameLogSessionEnvName);
    } else {
        setenv(kFrameLogSessionEnvName, value.c_str(), 1);
    }
#endif
}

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

void UpdateFrameLogSessionSwapchain(uint32_t width, uint32_t height,
                                    const std::string& adapter) noexcept {
    // Once when first known: a later call (a resize or a second device) does
    // not rewrite the update the run already recorded, and a zero extent is
    // not a known render size so it does not consume the one-time slot.
    if (g_update_recorded || width == 0 || height == 0) return;
    FrameLogSessionUpdate update{};
    update.present = true;
    update.schema_version = kFrameLogSessionMetadataVersion;
    update.resolution = std::to_string(width) + "x" + std::to_string(height);
    const std::string sanitized = SanitizeSessionValue(adapter);
    update.adapter = sanitized.empty() ? std::string("unknown") : sanitized;
    g_pending_update = update;
    g_update_recorded = true;
}

FrameLogSessionUpdate TakePendingFrameLogSessionUpdate() noexcept {
    FrameLogSessionUpdate taken = g_pending_update;
    g_pending_update = FrameLogSessionUpdate{};
    return taken;
}

std::string SessionBuildId() {
    // Issue #1105: the session build id is the configure-time commit, with a
    // "-dirty" suffix when the worktree was dirty at configure time.
    std::string id(kBuildCommit);
    if (kBuildDirty) id += "-dirty";
    const std::string sanitized = SanitizeSessionValue(id);
    return sanitized.empty() ? std::string("unknown") : sanitized;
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
    const FrameLogSessionMetadata metadata = BuildSessionMetadataFromBoot(input);
    SetSessionMetadata(metadata);
    // Issue #649: the production writer runs in the d3d12_xs shim module (its
    // own copy of the pending store) and, in a child-process boot, in another
    // process, so the metadata also travels encoded as the exact session line
    // in the internal runner environment variable. The writer reads and
    // consumes that copy; the in-module store stays as the fallback for tests
    // and for a same-module writer. Metadata that cannot be encoded publishes
    // nothing, so the writer emits no session line.
    const std::string encoded = FrameLogSessionHeaderLine(metadata);
    if (encoded.empty()) return;
    SetSessionEnvironmentValue(encoded);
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
    g_pending_update = FrameLogSessionUpdate{};
    g_update_recorded = false;
    // A test starts from a clean state on both channels: the store and the
    // internal environment variable a previous publish may have left behind.
    SetSessionEnvironmentValue(std::string());
}

}  // namespace blackwall
