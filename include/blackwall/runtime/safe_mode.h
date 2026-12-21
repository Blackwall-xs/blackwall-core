// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #588: the runner safe-mode switch.
//
// One switch turns off the enumerated risky class B mechanisms the runner owns.
// The set is stated once, in SafeModeDisabledSwitches, and listed in
// docs/ENV_SWITCHES.md (section "Safe-mode set"); tests/test_i588_safe_mode_profile
// reads that list back from the document and fails when the two drift apart.
// The switch is off by default: with it off the runner publishes nothing and
// every mechanism keeps the value its own switch gives it.

#include <vector>

#include "blackwall/core/config.h"
#include "blackwall/runtime/title_profile.h"

namespace blackwall {

// The environment switch that names the resolved safe-mode state. The runner
// publishes 1 or 0 from the resolved mode; an existing value participates in
// the precedence below.
inline constexpr const char* kSafeModeEnvSwitchName = "BLACKWALL_SAFE_MODE";

// The title profile key that accepts safe mode beside the environment switch
// and the explicit CLI flags.
inline constexpr const char* kSafeModeProfileKey = "safe_mode";

// Issue #759: the one-time safe-mode retry flag. The runner sets it to "1" when
// the previous run left an unclean-end marker whose run did not already
// resolve safe mode on; a launcher may set it the same way. It ranks below the
// BLACKWALL_SAFE_MODE environment value and below the explicit CLI override, so
// an explicit --no-safe-mode or BLACKWALL_SAFE_MODE=0 still wins, and above the
// profile key `safe_mode`.
inline constexpr const char* kSafeModeRetryEnvSwitchName = "BLACKWALL_SAFE_MODE_RETRY";

// The risky class B switches a safe-mode run turns off. Every entry is a runner
// switch of docs/ENV_SWITCHES.md that its own reader treats as off for the
// exact value "0"; the runner publishes "0" to each one before the shim or the
// guest starts.
const std::vector<const char*>& SafeModeDisabledSwitches();

// Resolves safe mode with the documented precedence: explicit EmulatorConfig
// override (the --safe-mode and --no-safe-mode CLI flags) > existing
// BLACKWALL_SAFE_MODE environment value > the one-time retry flag
// BLACKWALL_SAFE_MODE_RETRY (only when it parses as on) > title profile key
// `safe_mode` > off. The accepted environment spellings are 1/on/true/yes and
// 0/off/false/no, case-insensitive; an empty or unrecognised value falls
// through to the next source. An explicit no-safe-mode (the CLI flag or
// BLACKWALL_SAFE_MODE=0) therefore always wins over the retry flag.
bool ResolveSafeMode(const EmulatorConfig& config, const TitleProfile& profile) noexcept;

// Issue #759: writes the one-time retry flag BLACKWALL_SAFE_MODE_RETRY as "1"
// (armed) or "0" (consumed). A boot arms it from a stale unclean-end marker
// before resolving safe mode and consumes it once the boot has resolved, so
// one boot is one retry.
void PublishSafeModeRetryArm(bool armed) noexcept;

// Publishes the resolved safe-mode state: BLACKWALL_SAFE_MODE is written as "1"
// or "0", and when safe mode is on every switch in SafeModeDisabledSwitches is
// written as "0" so the reader in the shim or the guest sees the mechanism off
// regardless of an inherited value. When safe mode is off only the state
// variable is written; no mechanism switch is touched.
void PublishSafeModeEnvironment(bool enabled) noexcept;

}  // namespace blackwall
