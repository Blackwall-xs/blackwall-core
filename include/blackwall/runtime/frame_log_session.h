// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #649: the session metadata line for the frame log, built at boot from
// runner state and handed to the frame log writer once, before the header is
// written. The line documents the build, the adapter, the resolution, the
// effective frame rate, the run switches and the session start time, all as a
// no-space charset comment so old readers skip it and new readers parse it.
//
// Nothing here names a title, a package, a capture or a user path.

#pragma once

#include <cstdint>
#include <string>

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
// non-ASCII byte (>= 0x80), is replaced with '_'. Leading/trailing '_' runs
// are collapsed to a single '_', and an empty result stays empty. Returns the
// sanitized value, or an empty string when the input is empty.
std::string SanitizeSessionValue(const std::string& value);

// The no-space build this binary was produced from: kVersionBanner sanitized
// to the session charset, or "0.1.0" when the banner carries no encodable
// characters.
std::string SessionBuildId();

// The session start as ISO-8601 UTC from the system clock, e.g.
// "2026-12-17T12:00:00Z".
std::string SessionStartUtc();

// One-time session metadata store. SetSessionMetadata publishes the pending
// metadata once; it does not mark it consumed. TakePendingSessionMetadata
// returns the pending metadata and marks it consumed, so a second take yields
// empty metadata and the metadata can only reach the writer once - before the
// header is written. Calling SetSessionMetadata after TakePendingSessionMetadata
// has run is a no-op (one-time enforcement).
void SetSessionMetadata(const FrameLogSessionMetadata& metadata) noexcept;
FrameLogSessionMetadata TakePendingSessionMetadata() noexcept;

// Test-only: clears the pending metadata and the consumed flag so tests start
// from a clean state. Not for production use.
void ResetPendingSessionMetadataForTests() noexcept;

}  // namespace blackwall
