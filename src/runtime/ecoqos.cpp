// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/ecoqos.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall {
namespace runtime {
namespace {

#if defined(_WIN32)
// The flags the headers the runner ships may not declare, so they are defined
// here once. Both come from <powrprof.h>: POWER_THROTTLING_* and the
// PROCESS_POWER_THROTTLING_* values.
#ifndef PROCESS_POWER_THROTTLING_EXECUTION_SPEED
#define PROCESS_POWER_THROTTLING_EXECUTION_SPEED 0x1
#endif
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
#ifndef POWER_THROTTLING_OFF
#define POWER_THROTTLING_OFF 0x1
#endif
#ifndef POWER_THROTTLING_ON
#define POWER_THROTTLING_ON 0x0
#endif
#ifndef POWER_THROTTLING_CURRENT_VERSION
#define POWER_THROTTLING_CURRENT_VERSION 1
#endif
#ifndef POWER_THROTTLING_PROCESS_EXECUTION_SPEED
#define POWER_THROTTLING_PROCESS_EXECUTION_SPEED 0
#endif

struct PowerThrottlingProcessState {
    DWORD Version;
    DWORD ControlMask;
    DWORD StateMask;
};

using ConfigureProcessPowerThrottlingFn =
    BOOL(WINAPI*)(HANDLE, DWORD, DWORD, PVOID, DWORD);

HMODULE Powrprof() {
    static HMODULE module = GetModuleHandleW(L"powrprof.dll");
    return module;
}

ConfigureProcessPowerThrottlingFn ConfigurePowerThrottling() {
    if (HMODULE module = Powrprof(); module != nullptr) {
        return reinterpret_cast<ConfigureProcessPowerThrottlingFn>(
            GetProcAddress(module, "ConfigureProcessPowerThrottling"));
    }
    return nullptr;
}

#endif  // defined(_WIN32)

}  // namespace

bool g_ecoqos_disabled = true;
bool g_timer_resolution_ignored = true;

bool ConfigureEcoQos(EcoQosMode mode) noexcept {
    // Record the requested state so the helpers answer it whether or not the
    // host has a power-throttling API; a host without one answers "nothing to
    // change", which is the requested state itself.
    g_ecoqos_disabled = mode == EcoQosMode::Disabled;
    g_timer_resolution_ignored = true;

#if defined(_WIN32)
    const auto fn = ConfigurePowerThrottling();
    if (fn == nullptr) return true;  // the host has no power-throttling API

    const DWORD flags = PROCESS_POWER_THROTTLING_EXECUTION_SPEED |
                        PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    PowerThrottlingProcessState state{};
    state.Version = POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = flags;
    // Timer resolution is always respected: audio mixer timers are not silently
    // throttled even when execution-speed throttling stays on.
    state.StateMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION |
                      ((mode == EcoQosMode::Enabled ? POWER_THROTTLING_ON
                                                    : POWER_THROTTLING_OFF)
                       & PROCESS_POWER_THROTTLING_EXECUTION_SPEED);

    return fn(GetCurrentProcess(), POWER_THROTTLING_PROCESS_EXECUTION_SPEED, flags,
              &state, sizeof(state)) != FALSE;
#else
    (void)mode;
    return true;
#endif
}

bool EcoQosDisabled() noexcept { return g_ecoqos_disabled; }

bool TimerResolutionIgnored() noexcept { return g_timer_resolution_ignored; }

std::string ConfigurePowerThrottlingFromEnvironment() noexcept {
#if defined(_WIN32)
    const char* value = std::getenv(kDisableEcoqosEnv);
    const bool opt_out = value != nullptr && std::strcmp(value, "0") == 0;
    const EcoQosMode mode = opt_out ? EcoQosMode::Enabled : EcoQosMode::Disabled;
    ConfigureEcoQos(mode);
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer),
                  "ecoqos: execution-speed throttling %s, timer resolution respected",
                  mode == EcoQosMode::Disabled ? "off" : "on");
    return std::string(buffer);
#else
    return "ecoqos: no power-throttling API on this platform";
#endif
}

}  // namespace runtime
}  // namespace blackwall
