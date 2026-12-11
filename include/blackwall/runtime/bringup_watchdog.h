// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

// The stall watchdog for bring-up forensics.
//
// A bring-up hang is a deadlock more often than a bug in the runner itself:
// the guest took a lock in the wrong order, or the host's HLE took one the
// guest already held. Windows' Wait Chain Traversal API (WCT) answers, for any
// thread of this process, the chain of locks it waits on and the threads that
// own them, and says outright when the chain closes into a cycle. The watchdog
// here wraps it: opt-in (`BLACKWALL_WATCHDOG=1`), one WCT session for the
// whole scan, a configurable threshold (default 5 s) a cycle has to have been
// seen for before it is reported, and one log line naming the threads and
// their names (GetThreadDescription) when the threshold is met.
//
// The one-shot scan is a separate entry point so a test can arrange a real
// two-thread deadlock and ask for the report directly, without timing the
// background thread against it.

namespace blackwall::runtime {

/// One reported deadlock cycle: the thread ids along the chain, in chain
/// order, and each thread's name when it has one (empty string otherwise).
struct DeadlockReport {
    static constexpr unsigned kMaxChain = 16;
    uint32_t thread_ids[kMaxChain];
    char thread_names[kMaxChain][64];
    unsigned thread_count;
    /// The wait time, in ms, WCT reported for the first thread of the cycle.
    uint32_t wait_time_ms;
};

/// The environment switches:
///   BLACKWALL_WATCHDOG=1              the background watchdog runs at all
///   BLACKWALL_WATCHDOG_THRESHOLD_MS   a cycle must persist this long before
///                                     it is reported (default 5000)
///   BLACKWALL_WATCHDOG_POLL_MS        how often the scan runs (default 1000)
unsigned WatchdogThresholdMs();
unsigned WatchdogPollMs();
bool WatchdogWantedByEnvironment();

/// Scans every thread of this process once and fills `reports` with the
/// cycles whose wait time is at least `threshold_ms` (0 reports every cycle
/// found). Returns the number of cycles written. Threads still running or
/// waiting without a cycle produce nothing.
unsigned ScanForDeadlocks(uint32_t threshold_ms, DeadlockReport* reports,
                          unsigned max_reports);

/// Formats one report as the log line the watchdog writes, for example
/// "WATCHDOG: deadlock cycle: thread 1234 'RenderThread' (wait 5123 ms) -> "
/// "thread 5678 'GameThread' -> thread 1234". Writes at most `cap` bytes and
/// NUL-terminates.
size_t FormatDeadlockReport(const DeadlockReport& report, char* out, size_t cap);

/// Starts the background watchdog when the environment asks for it. Returns
/// true when the watchdog thread is running afterwards. Calling it again
/// while it runs returns true without starting a second thread.
bool StartBringupWatchdog();

/// Stops the background watchdog and joins its thread. Safe to call when it
/// never started.
void StopBringupWatchdog();

/// True between a successful StartBringupWatchdog and StopBringupWatchdog.
bool BringupWatchdogRunning();

}  // namespace blackwall::runtime
