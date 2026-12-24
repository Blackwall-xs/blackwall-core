// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #649: the session metadata line for the frame log, built at boot from
// runner state and handed to the frame log writer once. The line follows the
// version header and precedes frame 0. It documents the build, the adapter,
// the resolution, the effective frame rate, the run switches and the session
// start time, all as a no-space charset comment so old readers skip it and new
// readers parse it.
//
// Nothing here names a title, a package, a capture or a user path.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/runtime/frame_log.h"

namespace blackwall {

// Builds FrameLogSessionMetadata from injected runner state. Each value is
// sanitized to the documented no-space charset; if any field cannot be
// encoded the result is dropped to empty metadata (present == false).
FrameLogSessionMetadata BuildSessionMetadata(const std::string& build_id,
                                             const std::string& adapter,
                                             const std::string& resolution,
                                             uint32_t target_fps,
                                             const std::string& switches,
                                             const std::string& session_start_utc);

// Sanitizes one session value to the documented ASCII no-space charset: every
// byte that is a space, a control character (< 0x20) or DEL (0x7f), or any
// non-ASCII byte (>= 0x80), is replaced with '_'. ASCII spaces and tabs at both
// ends are trimmed first; interior invalid runs collapse to one '_'; a run at
// the start is dropped and a run at the end leaves one '_'. Returns the
// sanitized value, or an empty string when the input trims to nothing.
std::string SanitizeSessionValue(const std::string& value);

// The no-space build this binary was produced from (issue #1105): the
// configure-time commit, suffixed "-dirty" when the worktree was dirty, or
// "unknown" when the commit could not be encoded.
std::string SessionBuildId();

// The session start as ISO-8601 UTC from the system clock, e.g.
// "2026-12-17T12:00:00Z".
std::string SessionStartUtc();

// The effective target frame rate for the session line, from the published
// BLACKWALL_FCAP value the present pacer reads: a positive decimal is that
// rate in frames per second; unset, empty, "-1", "0", or any other value is 0
// (no fixed target rate).
uint32_t TargetFrameRateFromCap(const std::string& frame_cap) noexcept;

// The resolved runner state the boot session line is built from. Empty strings
// are unset values: an unset adapter or resolution is recorded as "unknown",
// and an unset frame log switch as "0".
struct FrameLogSessionBootInput {
    std::string build_id;           // SessionBuildId()
    std::string adapter;            // adapter description from the device probe
    std::string resolution;         // "WxH" render size, or empty when unknown
    std::string frame_cap;          // effective BLACKWALL_FCAP value
    std::string frame_log_switch;   // effective BLACKWALL_FRAME_LOG value
    // Cache-affecting switches in effect, each formatted "NAME=value", in the
    // warm-manifest table order. Joined into `switches` with ','.
    std::vector<std::string> cache_affecting_switches;
    std::string session_start_utc;  // SessionStartUtc()
};

// Builds the boot session metadata from the resolved runner state: the
// switch field carries BLACKWALL_FRAME_LOG with its effective value followed
// by the cache-affecting switches in effect, joined with ','.
FrameLogSessionMetadata BuildSessionMetadataFromBoot(const FrameLogSessionBootInput& input);

// The off-by-default class B gate: when `enabled` is false nothing is handed
// to the writer, and the boot is byte-identical to one without the session
// line; when it is true the boot metadata is published to the one-time store
// and, encoded as the exact session line, to the internal runner environment
// variable BLACKWALL_FRAME_LOG_SESSION (frame_log.h). The environment copy is
// how the writer module (d3d12_xs) and a child-process writer receive it;
// FrameLogWriter::FromEnvironment consumes it once, and metadata that cannot
// be encoded publishes nothing.
void PublishBootSessionMetadata(bool enabled, const FrameLogSessionBootInput& input) noexcept;

// One-time session metadata store. SetSessionMetadata publishes the pending
// metadata once; it does not mark it consumed. TakePendingSessionMetadata
// returns the pending metadata and marks it consumed, so a second take yields
// empty metadata and the metadata can only reach the writer once - after the
// header is written and before frame 0. Calling SetSessionMetadata after
// TakePendingSessionMetadata has run is a no-op (one-time enforcement).
void SetSessionMetadata(const FrameLogSessionMetadata& metadata) noexcept;
FrameLogSessionMetadata TakePendingSessionMetadata() noexcept;

// Test-only: clears the pending metadata, the late session update and the
// consumed flags so tests start from a clean state. Not for production use.
void ResetPendingSessionMetadataForTests() noexcept;

// Issue #934: the one process-wide late session-metadata update hook. The boot
// session line cannot know the render size (the guest creates its swap chain
// after boot) or the adapter the title selected, so the shim calls this once
// when the swap chain exists and its back-buffer extent is first known. The
// values are sanitized like the boot session values (adapter through
// SanitizeSessionValue, resolution built as "WxH"); the first call with a
// non-zero width and height records the update once and later calls are
// ignored. The frame log writer takes the pending update once and emits one
// `#session_update` comment line; a boot whose swap chain never exists records
// nothing, so its `unknown` resolution stays as the session line wrote it.
void UpdateFrameLogSessionSwapchain(uint32_t width, uint32_t height,
                                    const std::string& adapter) noexcept;

// Takes the pending late session update once, clearing it, so the writer can
// emit at most one `#session_update` line. Returns empty metadata (present ==
// false) when the hook never ran or the update was already taken.
FrameLogSessionUpdate TakePendingFrameLogSessionUpdate() noexcept;

}  // namespace blackwall
