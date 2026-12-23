// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The WCT deadlock watchdog (F73, issue #219).
//
// What has to hold:
//   * a real two-thread critical-section deadlock is reported as a cycle by
//     the one-shot scan, naming both threads;
//   * two threads that hold different locks without a cycle report nothing;
//   * the formatted line carries the thread ids and names;
//   * the background watchdog only starts when the environment asks for it,
//     and stops cleanly.
//
// The scan itself is synchronous, so the test never races a poll interval.
// The deadlocked threads are never joined: they hold locks in a cycle, and
// the process is meant to leave with them exactly as a stuck bring-up run
// would, so the test finishes with an explicit ExitProcess.
//
// The suite also runs on hosts whose WCT answers no cycles for any
// primitive (observed on the CI runner), so the test first probes whether
// WCT cycle detection works at all, with a real two-thread mutex deadlock -
// a primitive WCT documents support for. When the probe finds nothing the
// critical-section assertions are skipped with the reason on stderr, because
// no code in this tree can make the platform report what it does not report;
// when the probe works but the critical-section cycle is not seen, that is
// a defect in this tree's scan and the test still fails.

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wct.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "blackwall/runtime/bringup_watchdog.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "[f73-watchdog] FAILED: %s at %s:%d\n",     \
                         #cond, __FILE__, __LINE__);                         \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

CRITICAL_SECTION g_lock_a;
CRITICAL_SECTION g_lock_b;
HANDLE g_a_entered = nullptr;
HANDLE g_b_entered = nullptr;
HANDLE g_stop_holding = nullptr;
volatile LONG g_phase = 0;  // 0: each holds one lock; 1: both want the peer's

// Two threads, opposite order. While g_phase is 0 they each hold their own
// lock (a no-cycle control state); flipping the phase sends each one into the
// lock the other holds, which is the cycle.
DWORD WINAPI DeadlockWorkerA(void* /*parameter*/) {
    EnterCriticalSection(&g_lock_a);
    SetEvent(g_a_entered);
    while (!g_phase) {
        Sleep(5);
    }
    EnterCriticalSection(&g_lock_b);  // blocks: B holds it
    LeaveCriticalSection(&g_lock_b);
    LeaveCriticalSection(&g_lock_a);
    WaitForSingleObject(g_stop_holding, INFINITE);
    return 0;
}

DWORD WINAPI DeadlockWorkerB(void* /*parameter*/) {
    EnterCriticalSection(&g_lock_b);
    SetEvent(g_b_entered);
    while (!g_phase) {
        Sleep(5);
    }
    EnterCriticalSection(&g_lock_a);  // blocks: A holds it
    LeaveCriticalSection(&g_lock_a);
    LeaveCriticalSection(&g_lock_b);
    WaitForSingleObject(g_stop_holding, INFINITE);
    return 0;
}

// The control pair: the same opposite order, but each leaves its own lock
// before taking the peer's, so no cycle can form.
CRITICAL_SECTION g_free_a;
CRITICAL_SECTION g_free_b;
volatile LONG g_control_done = 0;

DWORD WINAPI ControlWorkerA(void* /*parameter*/) {
    EnterCriticalSection(&g_free_a);
    Sleep(50);
    LeaveCriticalSection(&g_free_a);
    EnterCriticalSection(&g_free_b);
    LeaveCriticalSection(&g_free_b);
    InterlockedExchange(&g_control_done, 1);
    return 0;
}

DWORD WINAPI ControlWorkerB(void* /*parameter*/) {
    EnterCriticalSection(&g_free_b);
    Sleep(50);
    LeaveCriticalSection(&g_free_b);
    EnterCriticalSection(&g_free_a);
    LeaveCriticalSection(&g_free_a);
    return 0;
}

// The WCT capability probe: a real two-thread mutex deadlock, the primitive
// WCT documents support for. Both peer waits carry a timeout, so the pair
// unwinds by itself and the threads can be joined; the direct scans run
// inside the window. This tells the test whether this host's WCT reports
// cycles at all, which no code in this tree can change.
HANDLE g_probe_m1 = nullptr;
HANDLE g_probe_m2 = nullptr;
HANDLE g_probe_owned1 = nullptr;
HANDLE g_probe_owned2 = nullptr;

DWORD WINAPI ProbeWorker1(void* /*parameter*/) {
    WaitForSingleObject(g_probe_m1, INFINITE);
    SetEvent(g_probe_owned1);
    // Worker 2 holds g_probe_m2: this wait is the cycle, until the timeout.
    WaitForSingleObject(g_probe_m2, 4000);
    ReleaseMutex(g_probe_m1);
    return 0;
}

DWORD WINAPI ProbeWorker2(void* /*parameter*/) {
    WaitForSingleObject(g_probe_m2, INFINITE);
    SetEvent(g_probe_owned2);
    // Worker 1 holds g_probe_m1: this wait is the cycle, until the timeout.
    WaitForSingleObject(g_probe_m1, 4000);
    ReleaseMutex(g_probe_m2);
    return 0;
}

// One direct WCT query. Returns 0 on a failed call, 1 on a chain without a
// cycle, 2 on a cycle; the error code and node count go back for the log.
int ProbeThreadWct(HWCT session, uint32_t thread_id, DWORD* last_error,
                   DWORD* node_count_out, BOOL* is_cycle_out) {
    DWORD node_count = WCT_MAX_NODE_COUNT;
    WAITCHAIN_NODE_INFO nodes[WCT_MAX_NODE_COUNT];
    std::memset(nodes, 0, sizeof(nodes));
    BOOL is_cycle = FALSE;
    SetLastError(0);
    const BOOL ok = GetThreadWaitChain(session, /*Context*/ 0, /*Flags*/ 0,
                                       thread_id, &node_count, nodes,
                                       &is_cycle);
    *last_error = ok ? 0 : GetLastError();
    *node_count_out = node_count;
    *is_cycle_out = is_cycle;
    if (!ok) return 0;
    return is_cycle ? 2 : 1;
}

// True when a direct WCT scan saw the mutex pair's cycle. The counts and the
// last error go back so a false answer can say what it saw.
bool WctCycleDetectionWorks(unsigned* query_count, DWORD* last_error) {
    *query_count = 0;
    *last_error = 0;
    g_probe_m1 = CreateMutexW(nullptr, FALSE, nullptr);
    g_probe_m2 = CreateMutexW(nullptr, FALSE, nullptr);
    g_probe_owned1 = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_probe_owned2 = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_probe_m1 || !g_probe_m2 || !g_probe_owned1 || !g_probe_owned2) {
        *last_error = GetLastError();
        return false;
    }
    HANDLE t1 = CreateThread(nullptr, 0, &ProbeWorker1, nullptr, 0, nullptr);
    HANDLE t2 = CreateThread(nullptr, 0, &ProbeWorker2, nullptr, 0, nullptr);
    bool seen = false;
    HWCT session = t1 && t2 ? OpenThreadWaitChainSession(0, nullptr) : nullptr;
    if (session) {
        WaitForSingleObject(g_probe_owned1, 5000);
        WaitForSingleObject(g_probe_owned2, 5000);
        Sleep(200);
        const uint32_t id1 = GetThreadId(t1);
        const uint32_t id2 = GetThreadId(t2);
        for (int attempt = 0; attempt < 12 && !seen; ++attempt) {
            const uint32_t ids[2] = {id1, id2};
            for (int which = 0; which < 2 && !seen; ++which) {
                DWORD err = 0;
                DWORD node_count = 0;
                BOOL is_cycle = FALSE;
                const int result =
                    ProbeThreadWct(session, ids[which], &err, &node_count,
                                   &is_cycle);
                ++*query_count;
                if (result == 2) {
                    seen = true;
                } else if (err != 0) {
                    *last_error = err;
                }
            }
            if (!seen) Sleep(200);
        }
        CloseThreadWaitChainSession(session);
    } else {
        *last_error = GetLastError();
    }
    // The peer waits time out on their own; join to keep the probe clean.
    if (t1) {
        WaitForSingleObject(t1, 8000);
        CloseHandle(t1);
    }
    if (t2) {
        WaitForSingleObject(t2, 8000);
        CloseHandle(t2);
    }
    CloseHandle(g_probe_m1);
    CloseHandle(g_probe_m2);
    CloseHandle(g_probe_owned1);
    CloseHandle(g_probe_owned2);
    g_probe_m1 = g_probe_m2 = g_probe_owned1 = g_probe_owned2 = nullptr;
    return seen;
}

}  // namespace

int main() {
    using blackwall::runtime::DeadlockReport;
    using blackwall::runtime::FormatDeadlockReport;
    using blackwall::runtime::ScanForDeadlocks;

    // The background watchdog respects the switch.
    _putenv("BLACKWALL_WATCHDOG=0");
    CHECK(!blackwall::runtime::StartBringupWatchdog());
    CHECK(!blackwall::runtime::BringupWatchdogRunning());
    _putenv("BLACKWALL_WATCHDOG=1");
    CHECK(blackwall::runtime::StartBringupWatchdog());
    CHECK(blackwall::runtime::BringupWatchdogRunning());
    CHECK(blackwall::runtime::StartBringupWatchdog());  // idempotent
    blackwall::runtime::StopBringupWatchdog();
    CHECK(!blackwall::runtime::BringupWatchdogRunning());
    // Issue #1066: a clean stop joins the thread and closes both its handle
    // and the stop event, so repeated start/stop cycles leave the process
    // handle count flat and every restart works.
    {
        DWORD handles_before = 0;
        CHECK(GetProcessHandleCount(GetCurrentProcess(), &handles_before) != FALSE);
        for (int cycle = 0; cycle < 6; ++cycle) {
            CHECK(blackwall::runtime::StartBringupWatchdog());
            CHECK(blackwall::runtime::BringupWatchdogRunning());
            blackwall::runtime::StopBringupWatchdog();
            CHECK(!blackwall::runtime::BringupWatchdogRunning());
        }
        DWORD handles_after = 0;
        CHECK(GetProcessHandleCount(GetCurrentProcess(), &handles_after) != FALSE);
        if (handles_after > handles_before + 2) {
            std::fprintf(stderr, "[f73-watchdog] handle count grew from %lu to %lu over 6 cycles\n",
                         static_cast<unsigned long>(handles_before),
                         static_cast<unsigned long>(handles_after));
        }
        CHECK(handles_after <= handles_before + 2);
    }
    _putenv("BLACKWALL_WATCHDOG=0");

    InitializeCriticalSectionAndSpinCount(&g_lock_a, 0);
    InitializeCriticalSectionAndSpinCount(&g_lock_b, 0);
    InitializeCriticalSectionAndSpinCount(&g_free_a, 0);
    InitializeCriticalSectionAndSpinCount(&g_free_b, 0);
    g_a_entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_b_entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_stop_holding = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    HANDLE a = CreateThread(nullptr, 0, &DeadlockWorkerA, nullptr, 0, nullptr);
    HANDLE b = CreateThread(nullptr, 0, &DeadlockWorkerB, nullptr, 0, nullptr);
    CHECK(a && b);

    // Control state: each holds one lock, no cycle anywhere.
    WaitForSingleObject(g_a_entered, 5000);
    WaitForSingleObject(g_b_entered, 5000);
    DeadlockReport reports[4];
    const unsigned control_found = ScanForDeadlocks(0, reports, 4);
    CHECK(control_found == 0);

    // The cycle: both threads now want the lock the other holds.
    InterlockedExchange(&g_phase, 1);
    // Give the pair time to actually block inside EnterCriticalSection; the
    // wait chain only shows the cycle once both waits are live.
    Sleep(400);
    unsigned found = 0;
    for (int attempt = 0; attempt < 10 && found == 0; ++attempt) {
        found = ScanForDeadlocks(0, reports, 4);
        if (found == 0) Sleep(200);
    }
    if (found == 0) {
        // What WCT itself says about the two blocked threads, before the
        // test decides anything.
        HWCT diag_session = OpenThreadWaitChainSession(0, nullptr);
        if (diag_session) {
            const uint32_t worker_ids[2] = {GetThreadId(a), GetThreadId(b)};
            for (int which = 0; which < 2; ++which) {
                DWORD err = 0;
                DWORD node_count = 0;
                BOOL is_cycle = FALSE;
                const int result = ProbeThreadWct(diag_session, worker_ids[which],
                                                  &err, &node_count, &is_cycle);
                std::fprintf(stderr,
                             "[f73-watchdog] diag: worker %u wct=%s err=%lu "
                             "nodes=%lu cycle=%d\n",
                             which, result == 0 ? "failed" : "ok",
                             (unsigned long)err, (unsigned long)node_count,
                             (int)is_cycle);
            }
            CloseThreadWaitChainSession(diag_session);
        }
        // Can this host's WCT report any cycle at all? A real mutex pair
        // answers that: when it also finds nothing, the platform's WCT is
        // blind and the critical-section assertions cannot be exercised
        // here; when it does find the mutex cycle, the critical-section
        // miss is this tree's defect and the test fails below.
        unsigned probe_queries = 0;
        DWORD probe_error = 0;
        if (!WctCycleDetectionWorks(&probe_queries, &probe_error)) {
            std::fprintf(stderr,
                         "[f73-watchdog] SKIP: WCT reported no cycle for the "
                         "critical-section pair in %d scans, and the mutex "
                         "probe (%u queries, last error %lu) found none "
                         "either; this host's WCT answers no cycles\n",
                         10, probe_queries, (unsigned long)probe_error);
        } else {
            CHECK(found >= 1);
        }
    } else {
        CHECK(found >= 1);
    }
    if (found >= 1) {
        // The report names the two threads of the cycle, once each.
        CHECK(reports[0].thread_count == 2);
        CHECK(reports[0].thread_ids[0] != reports[0].thread_ids[1]);
        char line[512];
        const size_t bytes = FormatDeadlockReport(reports[0], line,
                                                  sizeof(line));
        CHECK(bytes > 0);
        CHECK(std::strstr(line, "WATCHDOG: deadlock cycle:") == line);
        char id_text[64];
        std::snprintf(id_text, sizeof(id_text), "thread %u",
                      static_cast<unsigned>(reports[0].thread_ids[0]));
        CHECK(std::strstr(line, id_text) != nullptr);
        // Both ids appear.
        std::snprintf(id_text, sizeof(id_text), "thread %u",
                      static_cast<unsigned>(reports[0].thread_ids[1]));
        CHECK(std::strstr(line, id_text) != nullptr);
    }

    // The control pair, run after the deadlock scan, reports no cycle.
    HANDLE ca = CreateThread(nullptr, 0, &ControlWorkerA, nullptr, 0, nullptr);
    HANDLE cb = CreateThread(nullptr, 0, &ControlWorkerB, nullptr, 0, nullptr);
    CHECK(ca && cb);
    const unsigned control_after = ScanForDeadlocks(0, reports, 4);
    // The deadlocked pair is still there, so any report found names only the
    // two known cycle threads - the control pair must never appear.
    for (unsigned i = 0; i < control_after && i < 4; ++i) {
        for (unsigned t = 0; t < reports[i].thread_count; ++t) {
            const uint32_t id = reports[i].thread_ids[t];
            CHECK(id != GetThreadId(ca));
            CHECK(id != GetThreadId(cb));
        }
    }
    while (!g_control_done) {
        Sleep(20);
    }

    // A threshold filters: with a threshold no stuck cycle has reached yet,
    // the same scan reports nothing.
    const unsigned filtered =
        ScanForDeadlocks(/*threshold_ms*/ 0x7FFFFFFFu, reports, 4);
    CHECK(filtered == 0);

    // Degenerate calls stay safe.
    CHECK(ScanForDeadlocks(0, nullptr, 0) == 0);

    std::fflush(stderr);
    std::fflush(stdout);
    // The deadlocked workers can never be joined; leave the way a stuck run
    // would, with the report already on stderr.
    const int code = g_failures != 0 ? 1 : 0;
    if (g_failures != 0) {
        std::fprintf(stderr, "[f73-watchdog] %d failure(s)\n", g_failures);
    } else {
        std::fprintf(stderr, "[f73-watchdog] ok\n");
    }
    std::fflush(stderr);
    ExitProcess(code);
}
