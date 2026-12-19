// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #759: the runner-owned unclean-end marker (docs/LAUNCHER_REQUIREMENTS.md
// SAFE-4).
//
// One small text record the runner writes into the documented directory
// BLACKWALL_UNCLEAN_END_DIR before the guest starts, and deletes only when the
// boot leaves cleanly (a clean guest return and the frame-stall watchdog's
// controlled exit). A forced end (power loss, a killed process, a hang the user
// ends) leaves the file behind. The next boot reads it once, reports it in the
// boot report and arms one safe-mode retry, then writes its own marker over the
// same file, so the directory always holds at most one marker.
//
// The record carries no title name, no package name and no path: a schema tag,
// a per-boot id token, the UTC start time in whole milliseconds and the
// safe-mode state of the run that wrote it. A marker written by a run that
// already resolved safe mode on does not arm another retry, so the retry is
// one-time.
//
// Every filesystem answer here is a Status the caller logs. Nothing in this
// module aborts a boot.

#include <cstdint>
#include <string>

#include "blackwall/core/status.h"

namespace blackwall::runtime {

// The schema tag the marker carries and the parser accepts.
inline constexpr const char* kUncleanEndMarkerSchema = "blackwall.unclean-end/1";

// The one marker file name inside the marker directory.
inline constexpr const char* kUncleanEndMarkerFileName = "blackwall-unclean-end.marker";

// The documented directory switch. Unset or empty leaves the marker off: no
// file is read, written or deleted and the boot is the one it was before issue
// #759.
inline constexpr const char* kUncleanEndMarkerDirSwitch = "BLACKWALL_UNCLEAN_END_DIR";

struct UncleanEndMarker {
    std::string schema = kUncleanEndMarkerSchema;
    std::string boot_id;           // "0x" and 16 hex digits, unique per boot
    uint64_t started_unix_ms = 0;  // UTC milliseconds since the Unix epoch
    bool safe_mode = false;        // the run that wrote it resolved safe mode on
};

// What one read of the marker directory found.
struct UncleanEndMarkerRead {
    bool found = false;  // a marker file exists
    bool valid = false;  // it parsed as blackwall.unclean-end/1
    std::string boot_id;
    uint64_t started_unix_ms = 0;
    bool safe_mode = false;
    // Why an existing marker was refused. Never carries a path.
    std::string error;
};

// The marker file path inside `directory`; empty when `directory` is empty.
std::string UncleanEndMarkerPath(const std::string& directory);

// The record as the documented `key=value` lines, one per line, trailing
// newline. Only the four keys below are written: schema, boot_id,
// started_unix_ms, safe_mode.
std::string FormatUncleanEndMarker(const UncleanEndMarker& marker);

// Parses one marker record. Refuses another schema tag, a missing or duplicate
// key, a boot id that is not `0x` plus hex digits, a non-decimal start time and
// a safe_mode that is not 0 or 1. Unknown keys are ignored so a newer writer
// still opens on an older reader.
bool ParseUncleanEndMarker(const std::string& text, UncleanEndMarker* out,
                           std::string* error);

// A fresh marker for this boot: the id token is derived from the process id,
// the UTC clock, the process uptime and a per-process counter, and `safe_mode`
// is the state the boot resolved.
UncleanEndMarker MakeUncleanEndMarker(bool safe_mode);

// The marker directory the process environment names; empty when the switch is
// unset or blank.
std::string UncleanEndDirFromEnvironment();

// Writes the one marker atomically (a temporary file beside it, then a replace
// under the shared retry policy). Creates the directory when it is missing.
// InvalidArgument for an empty directory; IoError when it cannot be written.
Status WriteUncleanEndMarker(const std::string& directory, const UncleanEndMarker& marker);

// Reads the marker in `directory`. A directory with no marker answers
// found=false; an unreadable or malformed marker answers found=true and
// valid=false with the reason, never a failure. An empty directory answers
// found=false.
UncleanEndMarkerRead ReadUncleanEndMarker(const std::string& directory);

// Deletes the marker. A missing marker is Ok; a delete that fails answers
// IoError.
Status ClearUncleanEndMarker(const std::string& directory);

}  // namespace blackwall::runtime
