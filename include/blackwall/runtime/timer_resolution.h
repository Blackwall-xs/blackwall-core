// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

// Scoped 1 ms Windows timer resolution for guest execution.
//
// The console runs its multimedia timers at 1 ms and a title's audio and
// mixer threads sleep on that clock. A desktop Windows process starts at the
// system's 15.6 ms default, so a `Sleep(1)` on the guest side slips to the
// next clock tick and a mixer that budgets one millisecond waits sixteen.
// While guest execution is active the runner holds the timer period at 1 ms
// with `timeBeginPeriod(1)` and gives it back afterwards.
//
// The guard is reference counted: scopes nest without calling
// `timeBeginPeriod` twice, and the period is released only when the last
// live scope ends. `timeBeginPeriod` is resolved out of winmm.dll at run
// time, so nothing new is linked.

namespace blackwall::runtime {

class TimerResolutionGuard {
public:
    // Acquires the 1 ms period (or joins a scope that already holds it).
    TimerResolutionGuard();
    // Releases this scope's share; the period itself goes back when the last
    // live scope ends.
    ~TimerResolutionGuard();

    TimerResolutionGuard(const TimerResolutionGuard&) = delete;
    TimerResolutionGuard& operator=(const TimerResolutionGuard&) = delete;

    // True when this process is holding (or is covered by) a 1 ms period.
    bool ok() const noexcept { return active_; }

    // How many live scopes hold the period right now. Zero means the system
    // default is in force and nothing here changed it.
    static size_t ActiveScopeCount() noexcept;

    // The period the live scopes request, in milliseconds: 1 while any scope
    // is alive, 0 otherwise. What the system actually grants is not
    // observable here.
    static uint32_t RequestedPeriodMs() noexcept;

private:
    bool active_ = false;
};

}  // namespace blackwall::runtime
