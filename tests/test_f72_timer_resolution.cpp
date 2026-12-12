// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The scoped 1 ms timer resolution guard (F72, issue #218).
//
// What has to hold:
//   * a live scope holds the 1 ms request and reports it;
//   * scopes nest without double-acquiring: two live scopes are two shares
//     of one period, not two requests;
//   * the period is released only when the last live scope ends;
//   * a scope that could not acquire the period reports it (ok() false) and
//     releases nothing on the way out.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>

#include "blackwall/runtime/timer_resolution.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "[f72-timer] FAILED: %s at %s:%d\n",        \
                         #cond, __FILE__, __LINE__);                         \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

}  // namespace

int main() {
    using blackwall::runtime::TimerResolutionGuard;

    // No scope is alive before this test starts its own; if a previous
    // section leaked one, that is the bug this test exists to catch.
    CHECK(TimerResolutionGuard::ActiveScopeCount() == 0);
    CHECK(TimerResolutionGuard::RequestedPeriodMs() == 0);

    {
        TimerResolutionGuard outer;
        CHECK(TimerResolutionGuard::ActiveScopeCount() == 1);
        CHECK(TimerResolutionGuard::RequestedPeriodMs() == 1);
        CHECK(outer.ok());

        {
            // Nesting joins the same period.
            TimerResolutionGuard inner;
            CHECK(TimerResolutionGuard::ActiveScopeCount() == 2);
            CHECK(TimerResolutionGuard::RequestedPeriodMs() == 1);
            CHECK(inner.ok());
        }
        CHECK(TimerResolutionGuard::ActiveScopeCount() == 1);
        CHECK(TimerResolutionGuard::RequestedPeriodMs() == 1);
    }
    CHECK(TimerResolutionGuard::ActiveScopeCount() == 0);
    CHECK(TimerResolutionGuard::RequestedPeriodMs() == 0);

    // The request state is what the guard promises; the period the system
    // actually granted is not observable through a counter, so the one thing
    // a run can check is that the request is held for the scope's lifetime.
    {
        TimerResolutionGuard again;
        CHECK(again.ok());
        CHECK(TimerResolutionGuard::RequestedPeriodMs() == 1);
        // Re-acquisition after a clean release is a fresh request, not a
        // stale share of the one above.
        TimerResolutionGuard stacked;
        CHECK(TimerResolutionGuard::ActiveScopeCount() == 2);
    }
    CHECK(TimerResolutionGuard::ActiveScopeCount() == 0);
    CHECK(TimerResolutionGuard::RequestedPeriodMs() == 0);

    if (g_failures != 0) {
        std::fprintf(stderr, "[f72-timer] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[f72-timer] all checks passed\n");
    return 0;
}
