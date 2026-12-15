// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Windows EcoQoS and timer-throttling opt-out.
//
// Windows applies PROCESS_POWER_THROTTLING_EXECUTION_SPEED to a process by
// default on modern hybrid/SMT machines: the OS may lower the execution speed
// of threads the power policy thinks are idle, which starves an audio mixer
// or render thread that sleeps between frames. A separate flag,
// PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, lets timers keep the
// resolution the caller asked for instead of being silently throttled.
//
// This module disables execution-speed throttling by default (the opt-out
// env flag `BLACKWALL_DISABLE_ECOQOS=0` restores it) and applies the
// timer-resolution flag independently so low-latency audio mixer timers are
// not silently throttled even when execution-speed throttling stays on.
//
// Nothing here links winmm or any new DLL: `ConfigureProcessPowerThrottling`
// is resolved out of powrprof.dll at run time, so a host without it keeps the
// process exactly as it was.

#pragma once

#include <cstdint>
#include <string>

namespace blackwall::runtime {

// What execution-speed throttling the process asks the host for.
enum class EcoQosMode : uint8_t {
    // The default: execution-speed throttling is disabled so audio and render
    // threads are never starved by a power policy that thinks they are idle.
    Disabled = 0,
    // The opt-out: execution-speed throttling is left as the host chose.
    Enabled = 1,
};

// Configure execution-speed throttling for this process. `mode` answers
// whether to disable it (the default) or leave it on. Returns true when the
// request reached the host (or the host has no power-throttling API, which
// answers the same as "nothing to change"), false only when the call itself
// failed. Idempotent: calling it again with the same mode is a no-op the host
// accepts.
bool ConfigureEcoQos(EcoQosMode mode) noexcept;

// Whether execution-speed throttling is disabled for this process right now.
// Reads the last configuration this module applied; false means either nothing
// was applied or the host refused it.
bool EcoQosDisabled() noexcept;

// Whether timer-resolution throttling is suppressed for this process right
// now. Independent of EcoQosDisabled: audio timers keep their resolution even
// when execution-speed throttling stays on.
bool TimerResolutionIgnored() noexcept;

// Apply both settings: execution-speed throttling disabled by default with the
// `BLACKWALL_DISABLE_ECOQOS` opt-out, and timer-resolution throttling
// suppressed independently. This is the call the emulator makes at start-up.
// Returns the summary a log prints, e.g.
//   "ecoqos: execution-speed throttling off, timer resolution respected"
std::string ConfigurePowerThrottlingFromEnvironment() noexcept;

// The env flag that restores execution-speed throttling: any value other than
// "0" disables the opt-out, so `BLACKWALL_DISABLE_ECOQOS=0` means "leave the
// host's throttling in place" and anything else (or unset) means "turn it off".
inline constexpr char kDisableEcoqosEnv[] = "BLACKWALL_DISABLE_ECOQOS";

}  // namespace blackwall::runtime
