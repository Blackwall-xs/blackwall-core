// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Atomic persistence for the runner's settings, caches and learned tables.
//
// A file is written under a temporary name in the same directory and moved
// over the target in one call, so a crash leaves the old file or the new one
// and never a torn one. On Windows an antivirus scanner or the search indexer
// can hold a just-written file for a few milliseconds and make the replace fail
// with ERROR_ACCESS_DENIED or ERROR_SHARING_VIOLATION. Those are transient: the
// replace is retried with a short bounded backoff instead of losing the write.

#include <cstddef>
#include <cstdint>
#include <string>

namespace blackwall {

struct AtomicWriteOptions {
    // Total replace attempts, the first one included.
    unsigned max_attempts = 6;
    // Delay before the first retry; doubled on each later retry and capped.
    unsigned base_delay_ms = 5;
};

struct AtomicWriteOutcome {
    bool ok = false;
    // Attempts made: every open, write, close or replace attempt the call
    // spent, the first one included (issue #1015: a failure before the replace
    // counts too).
    unsigned attempts = 0;
    // Platform error of the last failed attempt (Win32 code on Windows, errno on
    // other hosts); 0 on success.
    unsigned long last_error = 0;
};

// Moves an already written temporary file over the final path, retrying the
// replace when the failure is a transient lock or access denial.
AtomicWriteOutcome ReplaceFileWithRetry(const std::string& temp_path,
                                        const std::string& final_path,
                                        const AtomicWriteOptions& options = {});

// Writes `bytes` to a temporary file beside `final_path` and replaces the
// final file with it under the same retry policy. The temporary file is always
// removed when the write or the replace fails for good.
AtomicWriteOutcome WriteFileAtomicWithRetry(const std::string& final_path,
                                            const void* bytes,
                                            size_t size,
                                            const AtomicWriteOptions& options = {});

// True when a platform error from a replace is worth retrying: another process
// held the target open for a moment, not a wrong path or a corrupted volume.
bool IsTransientReplaceError(unsigned long platform_error);

}  // namespace blackwall
