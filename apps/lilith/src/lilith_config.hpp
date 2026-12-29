// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lilith_json.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lilith {

inline constexpr int kConfigSchemaVersion = 1;

enum class ConfigFieldType {
    kInt,
    kBool,
    kEnum,
    kPath,
    kString,
};

struct ConfigFieldDesc {
    const char* key;
    ConfigFieldType type;
    const char* default_value;
    std::int64_t min_int;
    std::int64_t max_int;
    const char* allowed_values;  // comma-separated for enums, or nullptr
    const char* validator_rule;
};

// LC-6: Single ordered table holding every launcher config key, type, default,
// clamp bounds, and validator rule.
const std::vector<ConfigFieldDesc>& GetConfigSchemaTable();

struct LauncherConfig {
    int schema_version = kConfigSchemaVersion;
    std::string engine = "blackwall";
    std::string compat_renderer = "auto";
    std::string compat_exe_path;
    std::string runner_path;
    std::string package_dir;
    std::string cache_root;
    std::string data_root;
    std::string save_root;
    std::string gpu_backend = "d3d12";
    int frame_cap = -1;
    int pipeline_workers = 0;
    bool safe_mode = false;
    bool auto_safe_mode_retry = true;
    bool dred_enabled = false;
    int dred_countdown = 0;
    std::string last_warmup_env_hash;
    std::string last_warmup_utc;

    // LC-1: Unknown keys preserved in memory and round-tripped on save.
    std::vector<std::pair<std::string, json::Value>> unknown_fields;
};

struct ConfigLoadResult {
    bool ok = false;
    bool modified_on_load = false;
    bool migrated = false;
    LauncherConfig config;
    std::vector<std::string> warnings;
    std::string error;
};

struct ConfigValidationOptions {
    bool require_runner_path = false;
    bool require_package_dir = false;
    std::filesystem::path launcher_exe_path;
};

// Returns true if `package_dir` exists, is a directory, and contains
// MicrosoftGame.Config (case-insensitive check).
bool ValidatePackageDirectory(const std::filesystem::path& package_dir, std::string& error_out);

// Checks whether `dir` is absolute, exists as a directory (or can be created if
// create_if_missing is true), and is writable.
bool IsDirectoryWritable(const std::filesystem::path& dir, bool create_if_missing, std::string& error_out);

// LC-1, LC-2, LC-3, LC-7: Parses, migrates, and clamps a config JSON string.
ConfigLoadResult LoadConfigFromString(std::string_view json_text);

// Serializes `cfg` (including unknown_fields) to JSON.
std::string SerializeConfig(const LauncherConfig& cfg);

// LC-4: Validates `cfg` before saving. Returns human-readable errors and writes nothing on failure.
bool ValidateConfigForSave(
    const LauncherConfig& cfg,
    const ConfigValidationOptions& opts,
    std::vector<std::string>& errors_out);

// LC-5: Atomic file write (same-dir temp file, flush/sync, bounded-retry replace).
bool AtomicWriteFile(
    const std::filesystem::path& dest,
    std::string_view content,
    std::string& error_out,
    int max_retries = 5);

// Loads config from disk; if missing, returns defaults without writing.
// LC-3: Rewrites the file ONLY if `modified_on_load` is true (clamp/migration).
ConfigLoadResult LoadConfigFromFile(
    const std::filesystem::path& path,
    const ConfigValidationOptions& opts = {});

// Validates (LC-4) and atomically writes (LC-5) `cfg` to `path`.
bool SaveConfigToFile(
    const std::filesystem::path& path,
    const LauncherConfig& cfg,
    const ConfigValidationOptions& opts,
    std::vector<std::string>& errors_out);

// Returns default launcher data directory (e.g. %LOCALAPPDATA%/Blackwall/Lilith on Windows).
std::filesystem::path DefaultLauncherDataDir();
std::filesystem::path DefaultConfigPath();
// Returns isolated per-engine profile directory under data_root (saves, shader cache, logs).
std::filesystem::path EngineProfileDir(const std::filesystem::path& data_root, std::string_view engine);

}  // namespace lilith
