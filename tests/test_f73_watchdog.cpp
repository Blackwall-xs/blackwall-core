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

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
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
    CHECK(found >= 1);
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
