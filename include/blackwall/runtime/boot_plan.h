// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #777: the resolved boot plan printed by `blackwall boot <package_dir>
// --print-plan`, the headless flag set of docs/LAUNCHER_REQUIREMENTS.md ENV-7.
//
// The plan is resolved from the same runner configuration, process environment
// and optional title profile the boot resolver reads: the four boot-mode flags,
// the resolved safe mode and its enumerated disabled set, the requested and
// available package drive letter and the effective switches of the boot report
// helper. Resolving a plan maps no guest image, maps no package drive letter,
// reserves no console address range, publishes no environment variable and
// creates no window, so it is safe to run before a launch and inside a support
// report. The document carries no personal path: the profile path is printed
// only when --profile was given explicitly, and the default per-title lookup
// prints only its source.

#include <string>
#include <vector>

#include "blackwall/core/config.h"
#include "blackwall/core/status.h"
#include "blackwall/runtime/boot_report.h"

namespace blackwall::runtime {

// The schema tag this build writes and the only tag the plan reader accepts.
inline constexpr const char* kBootPlanSchema = "blackwall.boot-plan/1";

// One resolved boot plan. Every value is a switch name, a small number, a
// letter or a short token; the package root and an explicit profile path are
// the only paths, and both come straight from the caller's command line.
struct BootPlan {
    std::string runner_version;
    // Issue #1105: additive build identity written as the "build" object.
    BuildIdentity build;
    std::string stage = "play";
    std::string package_root;  // absolute package directory given on the command line
    std::string title_id;      // from the package config; never a title name
    // Title profile resolution. "explicit" for --profile, "title-id" for the
    // default per-title lookup, "none" when no title id could be resolved.
    std::string profile_source = "none";
    bool profile_loaded = false;
    bool profile_path_given = false;
    std::string profile_path;      // set only when --profile was given
    int profile_schema_version = 0;
    // The four boot-mode switches, resolved with documented precedence.
    BootModeSettings mode;
    // Safe mode and the enumerated class B set a safe-mode run turns off.
    bool safe_mode = false;
    std::vector<std::string> safe_mode_set;
    // The package drive letter the run prefers and the letter it would take on
    // this host, resolved without mapping anything.
    char requested_drive = 0;
    char available_drive = 0;
    bool drive_collision = false;
    bool require_drive = false;
    bool would_refuse = false;  // require_drive and the request cannot be mapped
    // The effective switches of EffectiveBootSwitches, with the GPU backend
    // resolved without publishing to the process environment.
    BootSwitches switches;
};

// Resolves one boot plan for `package_dir` from the parsed runner `config`.
// `cli_vulkan` states whether --vulkan was given: the boot publishes it to the
// environment, the plan reports it without publishing. Reads the package
// config and PE headers to learn the title id and the host drive mask to learn
// the available letter; maps nothing and writes nothing. A malformed title
// profile is refused with the same "title profile rejected: ..." message the
// boot reports, and a package that cannot be inspected is refused with the
// inspection error.
Status ResolveBootPlan(const std::string& package_dir, const EmulatorConfig& config,
                       bool cli_vulkan, BootPlan* out);

// The plan as one pretty-printed blackwall.boot-plan/1 JSON document, one
// member per line, with a trailing newline. `command_line` is the argv slice
// of the runner invocation (`boot`, the package and the flags); the program
// name is written as the generic `blackwall` so no user path is printed.
std::string FormatBootPlanJson(const BootPlan& plan,
                               const std::vector<std::string>& command_line);

}  // namespace blackwall::runtime
