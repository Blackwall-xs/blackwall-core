// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lilith_env.hpp"
#include "lilith_json.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdint>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
extern char** environ;
#endif

namespace lilith {

namespace {

std::string ToUpperAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return out;
}

bool StartsWithCaseInsensitive(std::string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(text[i])) !=
            std::toupper(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool EqualsCaseInsensitive(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(a[i])) !=
            std::toupper(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool IsManagedSwitch(std::string_view key) {
    for (const auto& row : GetEnvMappingTable()) {
        if (EqualsCaseInsensitive(key, row.runner_switch)) {
            return true;
        }
    }
    return false;
}

bool IsManagedCompatSwitch(std::string_view key) {
    return EqualsCaseInsensitive(key, "BWCOMPAT_GAME_DIR") ||
           EqualsCaseInsensitive(key, "BWCOMPAT_CACHE_DIR") ||
           EqualsCaseInsensitive(key, "BWCOMPAT_DATA_DIR") ||
           EqualsCaseInsensitive(key, "BWCOMPAT_FRAME_RATE");
}

bool IsSecretLikeKey(std::string_view key) {
    const std::string upper = ToUpperAscii(key);
    return upper.find("SECRET") != std::string::npos ||
           upper.find("TOKEN") != std::string::npos ||
           upper.find("PASSWORD") != std::string::npos ||
           upper.find("API_KEY") != std::string::npos ||
           upper.find("PRIVATE_KEY") != std::string::npos;
}

std::string ComputeFnv1a64Hex(const std::vector<std::pair<std::string, std::string>>& items) {
    std::uint64_t hash = 14695981039346656037ULL;
    constexpr std::uint64_t kPrime = 1099511628211ULL;
    auto feed = [&](std::string_view sv) {
        for (unsigned char c : sv) {
            hash ^= c;
            hash *= kPrime;
        }
    };
    for (const auto& kv : items) {
        feed(kv.first);
        feed("=");
        feed(kv.second);
        feed("\n");
    }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(hash));
    return std::string(buf);
}

std::string QuoteArg(std::string_view arg) {
    if (arg.empty()) {
        return "\"\"";
    }
    const bool needs_quotes =
        arg.find_first_of(" \t\n\v\"") != std::string_view::npos;
    if (!needs_quotes) {
        return std::string(arg);
    }
    std::string out;
    out.push_back('"');
    for (char c : arg) {
        if (c == '"') {
            out += "\\\"";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

}  // namespace

const std::vector<EnvMappingRow>& GetEnvMappingTable() {
    static const std::vector<EnvMappingRow> kTable = {
        {"gpu_backend", "BLACKWALL_GPU_BACKEND", "enum", "d3d12 (unset)", "d3d12, vulkan", "play, warm-up"},
        {"frame_cap", "BLACKWALL_FCAP", "integer", "-1 (unset)", "[-1, 1000]", "play"},
        {"pipeline_workers", "BLACKWALL_PIPELINE_WORKERS", "integer", "0 (unset)", "[0, 128]", "play, warm-up"},
        {"save_root", "BLACKWALL_SAVE_ROOT", "path", "unset", "absolute directory", "play"},
        {"safe_mode", "BLACKWALL_SAFE_MODE", "bool", "false (unset)", "1 or unset", "play"},
        {"dred_enabled", "BLACKWALL_DRED", "bool", "false (unset)", "1 or unset", "play"},
        {"unclean_end_dir", "BLACKWALL_UNCLEAN_END_DIR", "path", "unset", "absolute directory", "play"},
    };
    return kTable;
}

const char* LaunchStageName(LaunchStage stage) {
    switch (stage) {
        case LaunchStage::kPlay: return "play";
        case LaunchStage::kWarmup: return "warm-up";
        case LaunchStage::kDoctor: return "diagnostics";
    }
    return "play";
}

std::vector<std::pair<std::string, std::string>> CaptureProcessEnvironment() {
    std::vector<std::pair<std::string, std::string>> out;
#if defined(_WIN32)
    LPWCH env_block = GetEnvironmentStringsW();
    if (env_block == nullptr) {
        return out;
    }
    for (const wchar_t* cur = env_block; *cur != L'\0';) {
        const std::wstring entry(cur);
        cur += entry.size() + 1;
        const std::size_t eq = entry.find(L'=');
        if (eq == std::wstring::npos || eq == 0) {
            continue;
        }
        auto to_utf8 = [](const std::wstring& ws) -> std::string {
            if (ws.empty()) {
                return {};
            }
            const int len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
            if (len <= 0) {
                return {};
            }
            std::string s(static_cast<std::size_t>(len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), s.data(), len, nullptr, nullptr);
            return s;
        };
        out.emplace_back(to_utf8(entry.substr(0, eq)), to_utf8(entry.substr(eq + 1)));
    }
    FreeEnvironmentStringsW(env_block);
#else
    if (environ != nullptr) {
        for (char** cur = environ; *cur != nullptr; ++cur) {
            const std::string_view entry(*cur);
            const std::size_t eq = entry.find('=');
            if (eq == std::string_view::npos || eq == 0) {
                continue;
            }
            out.emplace_back(std::string(entry.substr(0, eq)), std::string(entry.substr(eq + 1)));
        }
    }
#endif
    return out;
}

EnvBuildResult BuildChildEnvironment(
    const LauncherConfig& cfg,
    const std::vector<std::pair<std::string, std::string>>& inherited_env,
    const std::filesystem::path& unclean_end_dir) {
    EnvBuildResult result;

    const bool is_compat = (cfg.engine == "compatibility");

    // ENV-1, ENV-2, ENV-3: Strip LILITH_* and managed switches for the active engine,
    // while preserving user-defined switches outside the managed set.
    for (const auto& kv : inherited_env) {
        if (kv.first.empty()) {
            continue;
        }
        if (StartsWithCaseInsensitive(kv.first, kLauncherEnvPrefix)) {
            continue;
        }
        if (is_compat ? IsManagedCompatSwitch(kv.first) : IsManagedSwitch(kv.first)) {
            continue;
        }
        if (EqualsCaseInsensitive(kv.first, "NO_COLOR")) {
            continue;
        }
        result.env.push_back(kv);
    }

    if (is_compat) {
        const std::filesystem::path profile_dir =
            EngineProfileDir(std::filesystem::path(cfg.data_root), "compatibility");
        if (!cfg.package_dir.empty()) {
            result.env.emplace_back("BWCOMPAT_GAME_DIR", cfg.package_dir);
        }
        if (!cfg.cache_root.empty()) {
            result.env.emplace_back("BWCOMPAT_CACHE_DIR",
                                    (std::filesystem::path(cfg.cache_root) / "compatibility").string());
        } else if (!cfg.data_root.empty()) {
            result.env.emplace_back("BWCOMPAT_CACHE_DIR", (profile_dir / "cache").string());
        }
        if (!cfg.data_root.empty()) {
            result.env.emplace_back("BWCOMPAT_DATA_DIR", (profile_dir / "data").string());
        }
        if (cfg.frame_cap >= 0) {
            result.env.emplace_back("BWCOMPAT_FRAME_RATE", std::to_string(cfg.frame_cap));
        }
        (void)unclean_end_dir;
    } else {
        // Write back non-default managed switches only (ENV-2).
        if (cfg.gpu_backend == "vulkan") {
            result.env.emplace_back("BLACKWALL_GPU_BACKEND", "vulkan");
        }
        if (cfg.frame_cap >= 0) {
            result.env.emplace_back("BLACKWALL_FCAP", std::to_string(cfg.frame_cap));
        }
        if (cfg.pipeline_workers > 0) {
            result.env.emplace_back("BLACKWALL_PIPELINE_WORKERS", std::to_string(cfg.pipeline_workers));
        }
        if (!cfg.save_root.empty()) {
            result.env.emplace_back("BLACKWALL_SAVE_ROOT", cfg.save_root);
        }
        if (cfg.safe_mode) {
            result.env.emplace_back("BLACKWALL_SAFE_MODE", "1");
        }
        if (cfg.dred_enabled) {
            result.env.emplace_back("BLACKWALL_DRED", "1");
        }
        if (!unclean_end_dir.empty()) {
            result.env.emplace_back("BLACKWALL_UNCLEAN_END_DIR", unclean_end_dir.string());
        }
    }

    // ENV-5: Colour is turned off.
    result.env.emplace_back("NO_COLOR", "1");

    std::sort(result.env.begin(), result.env.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    for (const auto& kv : result.env) {
        if (is_compat ? StartsWithCaseInsensitive(kv.first, "BWCOMPAT_")
                      : StartsWithCaseInsensitive(kv.first, "BLACKWALL_")) {
            result.blackwall_switches.push_back(kv);
        }
    }
    result.env_hash = ComputeFnv1a64Hex(result.blackwall_switches);
    return result;
}

StageCommand BuildStageCommand(
    LaunchStage stage,
    const LauncherConfig& cfg,
    const std::filesystem::path& book_dir,
    bool dry_run,
    const std::filesystem::path& run_dir) {
    StageCommand cmd;
    cmd.stage = stage;
    const bool is_compat = (cfg.engine == "compatibility");
    cmd.executable = cfg.runner_path.empty() ? (is_compat ? "bwcompat" : "blackwall") : cfg.runner_path;

    if (is_compat) {
        switch (stage) {
            case LaunchStage::kPlay: {
                const std::string target =
                    cfg.compat_exe_path.empty() ? cfg.package_dir : cfg.compat_exe_path;
                cmd.args.push_back("run");
                cmd.args.push_back(target);
                cmd.args.push_back("--execute");
                cmd.args.push_back("--unimplemented");
                cmd.args.push_back("trap");
                cmd.args.push_back("--console");
                cmd.args.push_back("series-x");
                cmd.below_normal_priority = false;
                break;
            }
            case LaunchStage::kWarmup: {
                cmd.args.push_back("prepare-shaders");
                if (!book_dir.empty()) {
                    cmd.args.push_back(book_dir.string());
                } else if (!cfg.package_dir.empty()) {
                    cmd.args.push_back(cfg.package_dir);
                }
                cmd.args.push_back("--prepare-mode");
                cmd.args.push_back(dry_run ? "fast" : "full");
                if (cfg.compat_renderer == "native") {
                    cmd.args.push_back("--native");
                }
                if (cfg.pipeline_workers > 0) {
                    cmd.args.push_back("--jobs");
                    cmd.args.push_back(std::to_string(cfg.pipeline_workers));
                }
                cmd.below_normal_priority = true;
                break;
            }
            case LaunchStage::kDoctor:
                cmd.args.push_back("config");
                cmd.below_normal_priority = false;
                break;
        }
    } else {
        switch (stage) {
            case LaunchStage::kPlay:
                cmd.args.push_back("boot");
                cmd.args.push_back(cfg.package_dir);
                if (!run_dir.empty()) {
                    cmd.args.push_back("--run-dir");
                    cmd.args.push_back(run_dir.string());
                }
                if (cfg.safe_mode) {
                    cmd.args.push_back("--safe-mode");
                }
                cmd.below_normal_priority = false;
                break;
            case LaunchStage::kWarmup:
                cmd.args.push_back("warm-pipeline-cache");
                cmd.args.push_back(book_dir.string());
                if (cfg.pipeline_workers > 0) {
                    cmd.args.push_back("--workers");
                    cmd.args.push_back(std::to_string(cfg.pipeline_workers));
                }
                if (dry_run) {
                    cmd.args.push_back("--dry-run");
                }
                cmd.below_normal_priority = true;
                break;
            case LaunchStage::kDoctor:
                cmd.args.push_back("--doctor");
                cmd.args.push_back("--json");
                cmd.below_normal_priority = false;
                break;
        }
    }

    cmd.command_line = QuoteArg(cmd.executable);
    for (const auto& a : cmd.args) {
        cmd.command_line.push_back(' ');
        cmd.command_line += QuoteArg(a);
    }
    return cmd;
}

std::string FormatDryRunPlanJson(
    const LauncherConfig& cfg,
    const StageCommand& cmd,
    const EnvBuildResult& env_res) {
    json::Value root = json::Value::MakeObject();
    root.Set("schema", json::Value::MakeString("lilith.dry-run-plan/1"));
    root.Set("engine", json::Value::MakeString(cfg.engine));
    if (cfg.engine == "compatibility") {
        root.Set("compat_renderer", json::Value::MakeString(cfg.compat_renderer));
    }
    root.Set("stage", json::Value::MakeString(LaunchStageName(cmd.stage)));
    root.Set("executable", json::Value::MakeString(cmd.executable));
    root.Set("command_line", json::Value::MakeString(cmd.command_line));
    root.Set("below_normal_priority", json::Value::MakeBool(cmd.below_normal_priority));
    root.Set("package_dir", json::Value::MakeString(cfg.package_dir));
    root.Set("env_hash", json::Value::MakeString(env_res.env_hash));

    json::Value switches = json::Value::MakeObject();
    for (const auto& kv : env_res.blackwall_switches) {
        if (IsSecretLikeKey(kv.first)) {
            switches.Set(kv.first, json::Value::MakeString("[REDACTED]"));
        } else {
            switches.Set(kv.first, json::Value::MakeString(kv.second));
        }
    }
    root.Set("environment", std::move(switches));
    return json::Serialize(root, 2);
}

}  // namespace lilith
