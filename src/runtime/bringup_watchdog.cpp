// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/bringup_watchdog.h"

#include <cstdlib>

#include "blackwall/runtime/thread_dump.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wct.h>

#include <cstring>

namespace blackwall::runtime {

namespace {

constexpr uint32_t kDefaultThresholdMs = 5000;
constexpr uint32_t kDefaultPollMs = 1000;

unsigned EnvUnsigned(const char* name, unsigned fallback) {
    const char* text = std::getenv(name);
    if (!text || text[0] == '\0') return fallback;
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || value <= 0) return fallback;
    return static_cast<unsigned>(value);
}

// Copies a thread's name, if it set one, into the fixed report slot. Fails
// quietly: a nameless thread is the common case and not worth a warning.
void CopyThreadName(uint32_t thread_id, char (&out)[64]) {
    out[0] = 0;
    HANDLE thread = OpenThread(
        /*THREAD_QUERY_LIMITED_INFORMATION*/ 0x0800, FALSE, thread_id);
    if (!thread) return;
    PWSTR name = nullptr;
    if (GetThreadDescription(thread, &name) && name) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, name, -1, out,
                                              static_cast<int>(sizeof(out) - 1),
                                              nullptr, nullptr);
        if (bytes <= 0) out[0] = 0;
    }
    if (name) LocalFree(name);
    CloseHandle(thread);
}

// The cycle WCT reports is a chain of lock and thread nodes; the thread ids
// along it are what the report carries, in the order the chain names them.
// The chain closes back to the first thread, which is why the same id can
// appear twice; the second occurrence is kept, because it is the proof of the
// cycle, but the report's thread_count counts distinct threads.
unsigned ChainThreadIds(const WAITCHAIN_NODE_INFO* nodes, DWORD node_count,
                        DeadlockReport* report) {
    unsigned written = 0;
    for (DWORD i = 0; i < node_count && written < DeadlockReport::kMaxChain;
         ++i) {
        if (nodes[i].ObjectType != WctThreadType) continue;
        const uint32_t id = nodes[i].ThreadObject.ThreadId;
        bool seen = false;
        for (unsigned j = 0; j < written; ++j) {
            if (report->thread_ids[j] == id) {
                seen = true;
                break;
            }
        }
        if (seen) continue;
        report->thread_ids[written] = id;
        CopyThreadName(id, report->thread_names[written]);
        ++written;
    }
    return written;
}

}  // namespace

unsigned WatchdogThresholdMs() {
    return EnvUnsigned("BLACKWALL_WATCHDOG_THRESHOLD_MS", kDefaultThresholdMs);
}

unsigned WatchdogPollMs() {
    return EnvUnsigned("BLACKWALL_WATCHDOG_POLL_MS", kDefaultPollMs);
}

bool WatchdogWantedByEnvironment() {
    const char* text = std::getenv("BLACKWALL_WATCHDOG");
    return text && text[0] == '1';
}

unsigned ScanForDeadlocks(uint32_t threshold_ms, DeadlockReport* reports,
                          unsigned max_reports) {
    if (!reports || max_reports == 0) return 0;
    unsigned found = 0;
    // One synchronous session covers the whole scan; the async session form
    // is for callouts this tool does not use.
    HWCT session = OpenThreadWaitChainSession(/*Flags*/ 0, /*callback*/ nullptr);
    if (!session) return 0;

    uint32_t ids[256];
    const unsigned thread_count = ListThreadIds(ids, 256);
    for (unsigned i = 0; i < thread_count && i < 256; ++i) {
        DWORD node_count = WCT_MAX_NODE_COUNT;
        WAITCHAIN_NODE_INFO nodes[WCT_MAX_NODE_COUNT];
        BOOL is_cycle = FALSE;
        std::memset(nodes, 0, sizeof(nodes));
        // Local chains only: the out-of-proc and COM flags would make the
        // scan hang on exactly the kind of stall it is looking for.
        if (!GetThreadWaitChain(session, /*Context*/ 0, /*Flags*/ 0, ids[i],
                                &node_count, nodes, &is_cycle)) {
            continue;
        }
        if (!is_cycle) continue;
        DeadlockReport report;
        std::memset(&report, 0, sizeof(report));
        report.thread_count = ChainThreadIds(nodes, node_count, &report);
        // The wait time of the first thread node in the chain is what has
        // been stuck so far; a threshold filters cycles that appeared and
        // resolved between two scans.
        report.wait_time_ms = 0;
        for (DWORD j = 0; j < node_count; ++j) {
            if (nodes[j].ObjectType == WctThreadType) {
                report.wait_time_ms = nodes[j].ThreadObject.WaitTime;
                break;
            }
        }
        if (threshold_ms != 0 && report.wait_time_ms < threshold_ms) continue;
        if (found < max_reports) {
            reports[found++] = report;
        } else {
            ++found;
        }
    }
    CloseThreadWaitChainSession(session);
    return found;
}

size_t FormatDeadlockReport(const DeadlockReport& report, char* out, size_t cap) {
    if (!out || cap == 0) return 0;
    size_t used = 0;
    auto append = [&](const char* text, size_t len) {
        if (used + len > cap - 1) len = cap - 1 - used;
        std::memcpy(out + used, text, len);
        used += len;
    };
    append("WATCHDOG: deadlock cycle:", 25);
    for (unsigned i = 0; i < report.thread_count; ++i) {
        char piece[96];
        const int len = std::snprintf(piece, sizeof(piece), " thread %u '%s'",
                                      static_cast<unsigned>(report.thread_ids[i]),
                                      report.thread_names[i]);
        if (len > 0) append(piece, static_cast<size_t>(len));
        if (i == 0 && report.wait_time_ms != 0) {
            const int wait_len = std::snprintf(piece, sizeof(piece),
                                               " (wait %u ms)",
                                               static_cast<unsigned>(
                                                   report.wait_time_ms));
            if (wait_len > 0) append(piece, static_cast<size_t>(wait_len));
        }
        if (i + 1 < report.thread_count) append(" ->", 3);
    }
    append("\n", 1);
    out[used] = 0;
    return used;
}

namespace {

// The stop event: the loop waits on it with the poll interval as its timeout,
// so a stop request lands within one poll and the thread exits cleanly.
HANDLE g_stop_event = nullptr;

DWORD WINAPI WatchdogThread(void* /*parameter*/) {
    const unsigned threshold = WatchdogThresholdMs();
    const unsigned poll = WatchdogPollMs();
    for (;;) {
        const DWORD waited = WaitForSingleObject(g_stop_event, poll);
        if (waited == WAIT_OBJECT_0) break;
        DeadlockReport reports[4];
        const unsigned found = ScanForDeadlocks(threshold, reports, 4);
        if (found == 0) continue;
        char line[512];
        for (unsigned i = 0; i < found && i < 4; ++i) {
            const size_t bytes = FormatDeadlockReport(reports[i], line,
                                                      sizeof(line));
            WriteRawHandle(RawStderrHandle(), line, bytes);
        }
        // The full all-thread dump follows the summary once per detection, so
        // a single stuck run leaves the whole picture on stderr.
        char dump[16384];
        unsigned dumped = 0;
        DumpAllThreadsText(/*include_self*/ true, dump, sizeof(dump), &dumped);
        WriteRawHandle(RawStderrHandle(), dump, dumped);
        static_cast<void>(dumped);
    }
    return 0;
}

HANDLE g_watchdog_thread = nullptr;
volatile LONG g_watchdog_running = 0;

}  // namespace

bool StartBringupWatchdog() {
    if (!WatchdogWantedByEnvironment()) return false;
    if (InterlockedCompareExchange(&g_watchdog_running, 1, 0) != 0) return true;
    if (!g_stop_event) {
        g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!g_stop_event) {
            InterlockedExchange(&g_watchdog_running, 0);
            return false;
        }
    }
    ResetEvent(g_stop_event);
    g_watchdog_thread =
        CreateThread(nullptr, 0, &WatchdogThread, nullptr, 0, nullptr);
    if (!g_watchdog_thread) {
        InterlockedExchange(&g_watchdog_running, 0);
        return false;
    }
    return true;
}

void StopBringupWatchdog() {
    if (!g_watchdog_thread) return;
    if (g_stop_event) {
        SetEvent(g_stop_event);
    }
    // Issue #1066: close the thread handle and the stop event only once the
    // thread has actually exited. A wait that times out leaves a live thread
    // behind, and closing its handle there orphans it while a later stop
    // could no longer join it.
    if (WaitForSingleObject(g_watchdog_thread, WatchdogPollMs() + 5000) != WAIT_OBJECT_0) {
        return;
    }
    CloseHandle(g_watchdog_thread);
    g_watchdog_thread = nullptr;
    if (g_stop_event) {
        CloseHandle(g_stop_event);
        g_stop_event = nullptr;
    }
    InterlockedExchange(&g_watchdog_running, 0);
}

bool BringupWatchdogRunning() {
    return g_watchdog_running != 0;
}

}  // namespace blackwall::runtime

#else  // !_WIN32

namespace blackwall::runtime {

unsigned WatchdogThresholdMs() { return 5000; }
unsigned WatchdogPollMs() { return 1000; }
bool WatchdogWantedByEnvironment() { return false; }
unsigned ScanForDeadlocks(uint32_t, DeadlockReport*, unsigned) { return 0; }
size_t FormatDeadlockReport(const DeadlockReport&, char* out, size_t cap) {
    if (out && cap) out[0] = 0;
    return 0;
}
bool StartBringupWatchdog() { return false; }
void StopBringupWatchdog() {}
bool BringupWatchdogRunning() { return false; }

}  // namespace blackwall::runtime

#endif  // _WIN32
