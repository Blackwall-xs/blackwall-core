// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lilith_config.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lilith {

// ENV-1: Launcher-reserved environment prefix stripped from all child spawns.
// Never "BLACKWALL_".
inline constexpr const char* kLauncherEnvPrefix = "LILITH_";

enum class LaunchStage {
    kPlay,
    kWarmup,
    kDoctor,
};

struct EnvMappingRow {
    const char* setting_key;
    const char* runner_switch;
    const char* type;
    const char* default_value;
    const char* accepted_values;
    const char* launch_effect;
};

// Single mapping table from launcher settings to BLACKWALL_* runner switches.
const std::vector<EnvMappingRow>& GetEnvMappingTable();

struct EnvBuildResult {
    std::vector<std::pair<std::string, std::string>> env;
    std::vector<std::pair<std::string, std::string>> blackwall_switches;
    std::string env_hash;
};

struct StageCommand {
    LaunchStage stage = LaunchStage::kPlay;
    std::string executable;
    std::vector<std::string> args;
    std::string command_line;
    bool below_normal_priority = false;
};

const char* LaunchStageName(LaunchStage stage);

// Captures the current process environment as key-value pairs.
std::vector<std::pair<std::string, std::string>> CaptureProcessEnvironment();

// ENV-1..ENV-5: Unified environment builder shared by Play, Warm-up, Doctor, and --dry-run/--print-plan.
EnvBuildResult BuildChildEnvironment(
    const LauncherConfig& cfg,
    const std::vector<std::pair<std::string, std::string>>& inherited_env,
    const std::filesystem::path& unclean_end_dir = {});

// Builds the argument list and quoted command line for a stage.
StageCommand BuildStageCommand(
    LaunchStage stage,
    const LauncherConfig& cfg,
    const std::filesystem::path& book_dir = {},
    bool dry_run = false,
    const std::filesystem::path& run_dir = {});

// ENV-7: Formats the headless --dry-run / --print-plan JSON document without spawning anything.
std::string FormatDryRunPlanJson(
    const LauncherConfig& cfg,
    const StageCommand& cmd,
    const EnvBuildResult& env_res);

}  // namespace lilith
