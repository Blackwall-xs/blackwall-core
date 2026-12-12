// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/timer_resolution.h"

#include <mutex>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <mmsystem.h>
#endif

namespace blackwall::runtime {
namespace {

// The period the guest clock expects. The console's multimedia timers run at
// 1 ms; that is the number every scope asks for.
constexpr uint32_t kGuestPeriodMs = 1;

// Live scopes. Under the mutex: a scope that arrives while the first one is
// still asking for the period must not observe a count that says the period
// is held when the request actually failed.
std::mutex& StateMutex() {
    static std::mutex m;
    return m;
}

size_t g_active_scopes = 0;

#if defined(_WIN32)
// Resolved out of winmm.dll at first use, so no new link dependency and no
// failure mode beyond "the period stays where it was". A process that never
// touched winmm has it not loaded, so the handle is loaded on demand.
using BeginPeriodFn = UINT(WINAPI*)(UINT);
using EndPeriodFn = UINT(WINAPI*)(UINT);

HMODULE Winmm() {
    static HMODULE module = []() -> HMODULE {
        HMODULE loaded = GetModuleHandleW(L"winmm.dll");
        return loaded ? loaded : LoadLibraryW(L"winmm.dll");
    }();
    return module;
}

BeginPeriodFn BeginPeriod() {
    static BeginPeriodFn fn = []() -> BeginPeriodFn {
        const HMODULE winmm = Winmm();
        return winmm ? reinterpret_cast<BeginPeriodFn>(
                           reinterpret_cast<void*>(GetProcAddress(winmm, "timeBeginPeriod")))
                     : nullptr;
    }();
    return fn;
}

EndPeriodFn EndPeriod() {
    static EndPeriodFn fn = []() -> EndPeriodFn {
        const HMODULE winmm = Winmm();
        return winmm ? reinterpret_cast<EndPeriodFn>(
                           reinterpret_cast<void*>(GetProcAddress(winmm, "timeEndPeriod")))
                     : nullptr;
    }();
    return fn;
}
#endif  // _WIN32

}  // namespace

TimerResolutionGuard::TimerResolutionGuard() {
    std::lock_guard<std::mutex> lock(StateMutex());
#if defined(_WIN32)
    if (g_active_scopes == 0) {
        const BeginPeriodFn begin = BeginPeriod();
        if (begin == nullptr || begin(kGuestPeriodMs) != TIMERR_NOERROR) {
            // Without the period the guest sleeps on the system clock, as it
            // did before this guard existed. Nothing to release later.
            return;
        }
    }
#endif
    ++g_active_scopes;
    active_ = true;
}

TimerResolutionGuard::~TimerResolutionGuard() {
    std::lock_guard<std::mutex> lock(StateMutex());
    if (!active_) {
        return;
    }
    --g_active_scopes;
    active_ = false;
#if defined(_WIN32)
    if (g_active_scopes == 0) {
        const EndPeriodFn end = EndPeriod();
        if (end != nullptr) {
            end(kGuestPeriodMs);
        }
    }
#endif
}

size_t TimerResolutionGuard::ActiveScopeCount() noexcept {
    std::lock_guard<std::mutex> lock(StateMutex());
    return g_active_scopes;
}

uint32_t TimerResolutionGuard::RequestedPeriodMs() noexcept {
    std::lock_guard<std::mutex> lock(StateMutex());
    return g_active_scopes != 0 ? kGuestPeriodMs : 0;
}

}  // namespace blackwall::runtime
