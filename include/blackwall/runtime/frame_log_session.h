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

// Sanitizes one session value to the no-space charset. Returns the value
// unchanged when every character is encodable, or an empty string when the
// value contains a space, a control character or DEL, so the caller can fail
// closed.
std::string SanitizeSessionValue(const std::string& value);

// The build this binary was produced from: kVersionBanner when it carries a
// changelist/hash, else the build literal "0.1.0".
std::string SessionBuildId();

// The session start as ISO-8601 UTC from the system clock, e.g.
// "2026-12-17T12:00:00Z".
std::string SessionStartUtc();

// One-time session metadata store. The runner hands the metadata in once at
// boot; FrameLogWriter::FromEnvironment() reads it before writing the header,
// so the session line lands before the first record. Calling SetSessionMetadata
// after the writer has already been armed is a no-op (one-time enforcement).
void SetSessionMetadata(const FrameLogSessionMetadata& metadata) noexcept;
FrameLogSessionMetadata TakePendingSessionMetadata() noexcept;

}  // namespace blackwall
