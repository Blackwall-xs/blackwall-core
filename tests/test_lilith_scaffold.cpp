// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "blackwall/version.hpp"
#include "lilith_config.hpp"
#include "lilith_env.hpp"
#include "lilith_json.hpp"
#include "lilith_runner.hpp"
#include "lilith_scaffold.hpp"
#include "sx_check.h"

namespace {

struct TempDirGuard {
    std::filesystem::path path;
    explicit TempDirGuard(const char* suffix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("lilith_test_" + std::string(suffix) + "_" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void WriteTextFile(const std::filesystem::path& p, std::string_view text) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    SX_REQUIRE(ofs.is_open());
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    SX_REQUIRE(ofs.good());
}

std::string ReadTextFile(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    SX_REQUIRE(ifs.is_open());
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

}  // namespace

int main() {
    // Single-source SemVer alignment between blackwall-core and Lilith.
    SX_REQUIRE(lilith::kVersionMajor == blackwall::kVersionMajor);
    SX_REQUIRE(lilith::kVersionMinor == blackwall::kVersionMinor);
    SX_REQUIRE(lilith::kVersionPatch == blackwall::kVersionPatch);
    SX_REQUIRE(std::strcmp(lilith::kVersionString, blackwall::kVersionString) == 0);
    SX_REQUIRE(std::strcmp(lilith::kLicenseId, "GPL-3.0-or-later") == 0);

    const std::string banner = lilith::kVersionBanner;
    SX_REQUIRE(banner.find("Lilith ") != std::string::npos);
    SX_REQUIRE(banner.find(lilith::kVersionString) != std::string::npos);
    SX_REQUIRE(banner.find("GPL-3.0-or-later") != std::string::npos);

    // CLI argument parsing including --dry-run / --print-plan.
    {
        std::string err;
        const char* argv_default[] = {"lilith"};
        SX_REQUIRE(lilith::ParseCliArgs(1, argv_default, err) == lilith::CliAction::kRunGui);
        SX_REQUIRE(err.empty());

        const char* argv_ver[] = {"lilith", "--version"};
        SX_REQUIRE(lilith::ParseCliArgs(2, argv_ver, err) == lilith::CliAction::kPrintVersion);
        SX_REQUIRE(err.empty());

        const char* argv_help[] = {"lilith", "--help"};
        SX_REQUIRE(lilith::ParseCliArgs(2, argv_help, err) == lilith::CliAction::kPrintHelp);
        SX_REQUIRE(err.empty());

        lilith::CliOptions opts;
        const char* argv_plan[] = {"lilith", "--print-plan", "--stage", "warmup"};
        SX_REQUIRE(lilith::ParseCliArgs(4, argv_plan, opts, err) == lilith::CliAction::kDryRunPlan);
        SX_REQUIRE(opts.stage == "warmup");
        SX_REQUIRE(err.empty());

        const char* argv_bad[] = {"lilith", "--unknown-flag"};
        SX_REQUIRE(lilith::ParseCliArgs(2, argv_bad, err) == lilith::CliAction::kError);
        SX_REQUIRE(!err.empty());

        const std::string help = lilith::FormatHelpText();
        SX_REQUIRE(help.find("--version") != std::string::npos);
        SX_REQUIRE(help.find("--dry-run") != std::string::npos);
        SX_REQUIRE(help.find("--print-plan") != std::string::npos);
    }

    // Blackwall Design System v1.3.0 palette tokens and RGBA conversion.
    {
        SX_REQUIRE(lilith::Palette::kBackground == 0x080808FFU);
        SX_REQUIRE(lilith::Palette::kPanel == 0x121212FFU);
        SX_REQUIRE(lilith::Palette::kCardGradientTop == 0x161618FFU);
        SX_REQUIRE(lilith::Palette::kCardGradientBottom == 0x121213FFU);
        SX_REQUIRE(lilith::Palette::kProgressTrack == 0x26262AFFU);
        SX_REQUIRE(lilith::Palette::kAccentPrimary == 0xE50914FFU);
        SX_REQUIRE(lilith::Palette::kAccentHover == 0xFF1F29FFU);
        SX_REQUIRE(lilith::Palette::kSignalInfo == 0x22D3EEFFU);
        SX_REQUIRE(lilith::Palette::kSignalWarn == 0xFBBF24FFU);
        SX_REQUIRE(lilith::Palette::kSignalStage == 0xE879F9FFU);
        SX_REQUIRE(lilith::Palette::kSignalPass == 0x4ADE80FFU);
        SX_REQUIRE(lilith::Palette::kSignalFail == 0xF87171FFU);
        SX_REQUIRE(lilith::Palette::kRadiusPill == 999.0f);
        SX_REQUIRE(lilith::Palette::kAccentBarWidth == 3.0f);

        float rgba[4] = {};
        lilith::RgbaToFloat4(lilith::Palette::kAccentPrimary, rgba);
        SX_REQUIRE(std::fabs(rgba[0] - (229.0f / 255.0f)) < 1e-4f);
        SX_REQUIRE(std::fabs(rgba[1] - (9.0f / 255.0f)) < 1e-4f);
        SX_REQUIRE(std::fabs(rgba[2] - (20.0f / 255.0f)) < 1e-4f);
        SX_REQUIRE(std::fabs(rgba[3] - 1.0f) < 1e-4f);
    }

    // DPI scale clamping.
    {
        SX_REQUIRE(lilith::ClampDpiScale(std::numeric_limits<float>::quiet_NaN()) == 1.0f);
        SX_REQUIRE(lilith::ClampDpiScale(0.5f) == 1.0f);
        SX_REQUIRE(lilith::ClampDpiScale(1.0f) == 1.0f);
        SX_REQUIRE(lilith::ClampDpiScale(1.5f) == 1.5f);
        SX_REQUIRE(lilith::ClampDpiScale(2.5f) == 2.5f);
        SX_REQUIRE(lilith::ClampDpiScale(6.0f) == 4.0f);
    }

    // LC-1..LC-7: Config BOM strip, unknown-key preservation, clamping, migration, validation, atomic save.
    {
        SX_REQUIRE(lilith::GetConfigSchemaTable().size() >= 10);

        const std::string bom_json =
            "\xEF\xBB\xBF{\n"
            "  \"schema_version\": 1,\n"
            "  \"gpu_backend\": \"invalid_backend\",\n"
            "  \"frame_cap\": 9999,\n"
            "  \"pipeline_workers\": -5,\n"
            "  \"future_feature_flag\": true,\n"
            "  \"future_nested\": {\"k\": 42}\n"
            "}\n";
        const lilith::ConfigLoadResult loaded = lilith::LoadConfigFromString(bom_json);
        SX_REQUIRE(loaded.ok);
        SX_REQUIRE(loaded.modified_on_load);
        SX_REQUIRE(loaded.config.gpu_backend == "d3d12");
        SX_REQUIRE(loaded.config.frame_cap == 1000);
        SX_REQUIRE(loaded.config.pipeline_workers == 0);
        SX_REQUIRE(loaded.config.unknown_fields.size() == 2);

        const std::string roundtrip = lilith::SerializeConfig(loaded.config);
        const lilith::ConfigLoadResult clean_reload = lilith::LoadConfigFromString(roundtrip);
        SX_REQUIRE(clean_reload.ok);
        SX_REQUIRE(!clean_reload.modified_on_load);
        SX_REQUIRE(clean_reload.config.unknown_fields.size() == 2);
        SX_REQUIRE(clean_reload.config.unknown_fields[0].first == "future_feature_flag");
        SX_REQUIRE(clean_reload.config.unknown_fields[1].first == "future_nested");

        // LC-7: Legacy migration shim.
        const std::string legacy_json = R"({
            "version": 0,
            "runner_exe": "C:\\Games\\blackwall.exe",
            "package_path": "C:\\Games\\Title",
            "renderer": "vulkan"
        })";
        const lilith::ConfigLoadResult migrated = lilith::LoadConfigFromString(legacy_json);
        SX_REQUIRE(migrated.ok);
        SX_REQUIRE(migrated.migrated);
        SX_REQUIRE(migrated.modified_on_load);
        SX_REQUIRE(migrated.config.schema_version == 1);
        SX_REQUIRE(migrated.config.runner_path == "C:\\Games\\blackwall.exe");
        SX_REQUIRE(migrated.config.package_dir == "C:\\Games\\Title");
        SX_REQUIRE(migrated.config.gpu_backend == "vulkan");
    }

    // LC-4 & LC-5: Validation before save and atomic write.
    {
        TempDirGuard tmp("cfg");
        const std::filesystem::path runner_dir = tmp.path / "runner";
        const std::filesystem::path pkg_dir = tmp.path / "pkg";
        const std::filesystem::path cache_dir = tmp.path / "cache";
        const std::filesystem::path data_dir = tmp.path / "data";
        const std::filesystem::path launcher_exe = tmp.path / "lilith.exe";
#if defined(_WIN32)
        const std::filesystem::path runner_exe = runner_dir / "blackwall.exe";
#else
        const std::filesystem::path runner_exe = runner_dir / "blackwall";
#endif
        WriteTextFile(runner_exe, "stub");
        WriteTextFile(launcher_exe, "stub");
        WriteTextFile(pkg_dir / "MicrosoftGame.Config", "<Game></Game>");

        lilith::LauncherConfig cfg;
        cfg.runner_path = runner_exe.string();
        cfg.package_dir = pkg_dir.string();
        cfg.cache_root = cache_dir.string();
        cfg.data_root = data_dir.string();
        cfg.gpu_backend = "vulkan";
        cfg.frame_cap = 60;

        lilith::ConfigValidationOptions vopts;
        vopts.require_runner_path = true;
        vopts.require_package_dir = true;
        vopts.launcher_exe_path = launcher_exe;

        const std::filesystem::path cfg_path = data_dir / "lilith_config.json";
        std::vector<std::string> errs;
        SX_REQUIRE(lilith::SaveConfigToFile(cfg_path, cfg, vopts, errs));
        SX_REQUIRE(errs.empty());
        SX_REQUIRE(std::filesystem::exists(cfg_path));

        // Reject cache_root == runner_dir and leave existing file intact.
        const std::string before_content = ReadTextFile(cfg_path);
        lilith::LauncherConfig bad_cfg = cfg;
        bad_cfg.cache_root = runner_dir.string();
        SX_REQUIRE(!lilith::SaveConfigToFile(cfg_path, bad_cfg, vopts, errs));
        SX_REQUIRE(!errs.empty());
        SX_REQUIRE(ReadTextFile(cfg_path) == before_content);

        // Reject runner_path == launcher_exe.
        bad_cfg = cfg;
        bad_cfg.runner_path = launcher_exe.string();
        SX_REQUIRE(!lilith::SaveConfigToFile(cfg_path, bad_cfg, vopts, errs));
        SX_REQUIRE(!errs.empty());

        // Reject package_dir without MicrosoftGame.Config.
        const std::filesystem::path empty_pkg = tmp.path / "empty_pkg";
        std::filesystem::create_directories(empty_pkg);
        bad_cfg = cfg;
        bad_cfg.package_dir = empty_pkg.string();
        SX_REQUIRE(!lilith::SaveConfigToFile(cfg_path, bad_cfg, vopts, errs));
        SX_REQUIRE(!errs.empty());
    }

    // ENV-1..ENV-7: Unified environment builder, prefix stripping, preservation, and dry-run plan.
    {
        lilith::LauncherConfig cfg;
        cfg.runner_path = "C:\\Blackwall\\blackwall.exe";
        cfg.package_dir = "C:\\Games\\HelloScarlett";
        cfg.gpu_backend = "d3d12";  // default -> must be left UNSET
        cfg.frame_cap = 120;        // non-default -> BLACKWALL_FCAP=120
        cfg.safe_mode = true;       // non-default -> BLACKWALL_SAFE_MODE=1

        const std::vector<std::pair<std::string, std::string>> inherited = {
            {"LILITH_INTERNAL_TOKEN", "secret123"},
            {"LILITH_STAGE", "old"},
            {"BLACKWALL_GPU_BACKEND", "vulkan"},        // stale managed switch -> cleared!
            {"BLACKWALL_USER_CUSTOM", "keep_me"},       // unmanaged BLACKWALL_* -> preserved!
            {"PATH", "C:\\Windows\\System32"},
        };

        const lilith::EnvBuildResult env_play = lilith::BuildChildEnvironment(cfg, inherited);
        const lilith::EnvBuildResult env_warm = lilith::BuildChildEnvironment(cfg, inherited);
        SX_REQUIRE(env_play.env_hash == env_warm.env_hash);

        auto find_env = [&](const std::string& k) -> std::string {
            for (const auto& kv : env_play.env) {
                if (kv.first == k) {
                    return kv.second;
                }
            }
            return "__UNSET__";
        };

        SX_REQUIRE(find_env("LILITH_INTERNAL_TOKEN") == "__UNSET__");
        SX_REQUIRE(find_env("LILITH_STAGE") == "__UNSET__");
        SX_REQUIRE(find_env("BLACKWALL_GPU_BACKEND") == "__UNSET__");
        SX_REQUIRE(find_env("BLACKWALL_FCAP") == "120");
        SX_REQUIRE(find_env("BLACKWALL_SAFE_MODE") == "1");
        SX_REQUIRE(find_env("BLACKWALL_USER_CUSTOM") == "keep_me");
        SX_REQUIRE(find_env("NO_COLOR") == "1");

        const lilith::StageCommand play_cmd = lilith::BuildStageCommand(lilith::LaunchStage::kPlay, cfg);
        SX_REQUIRE(!play_cmd.below_normal_priority);
        SX_REQUIRE(play_cmd.command_line.find("boot") != std::string::npos);
        SX_REQUIRE(play_cmd.command_line.find("--safe-mode") != std::string::npos);

        const lilith::StageCommand warm_cmd =
            lilith::BuildStageCommand(lilith::LaunchStage::kWarmup, cfg, "C:\\Cache\\book", true);
        SX_REQUIRE(warm_cmd.below_normal_priority);
        SX_REQUIRE(warm_cmd.command_line.find("warm-pipeline-cache") != std::string::npos);
        SX_REQUIRE(warm_cmd.command_line.find("--dry-run") != std::string::npos);

        const std::string plan_json = lilith::FormatDryRunPlanJson(cfg, play_cmd, env_play);
        lilith::json::Value plan_val;
        std::string parse_err;
        SX_REQUIRE(lilith::json::Parse(plan_json, plan_val, parse_err));
        SX_REQUIRE(plan_val.Find("schema")->AsStringOr() == "lilith.dry-run-plan/1");
        SX_REQUIRE(plan_val.Find("env_hash")->AsStringOr() == env_play.env_hash);
    }

    // FAC-1..FAC-3: Doctor JSON parsing.
    {
        const std::string doc_ok = R"({
            "schema": "blackwall.doctor/1",
            "gpu": {
                "vendor_id": 4098,
                "dedicated_vram_bytes": 8589934592,
                "shared_system_memory_bytes": 17179869184,
                "is_uma": false,
                "gpu_upload_heap_supported": true,
                "adapter_description": "AMD Radeon RX",
                "recommended_profile": "high",
                "warnings": [],
                "errors": [],
                "future_additive_member": 123
            },
            "agility_sdk": { "feature_tier": "1.614", "warnings": [], "errors": [] },
            "os_memory": { "commit_headroom_bytes": 1000000, "pagefile_warning": false, "warnings": [], "errors": [] },
            "tdr": { "tdr_warning": false, "warnings": [], "errors": [] },
            "summary": { "overall_pass": true, "has_warnings": false, "has_errors": false }
        })";
        lilith::DoctorReport dr;
        std::string err;
        SX_REQUIRE(lilith::ParseDoctorReportJson(doc_ok, dr, err));
        SX_REQUIRE(dr.valid);
        SX_REQUIRE(dr.vendor_id == 4098);
        SX_REQUIRE(dr.dedicated_vram_bytes == 8589934592ULL);
        SX_REQUIRE(dr.overall_pass);

        const std::string doc_bad_schema = R"({"schema": "blackwall.doctor/99"})";
        SX_REQUIRE(!lilith::ParseDoctorReportJson(doc_bad_schema, dr, err));
        SX_REQUIRE(err.find("doctor-unknown-schema") != std::string::npos);

        SX_REQUIRE(!lilith::ParseDoctorReportJson("{not json", dr, err));
        SX_REQUIRE(err.find("doctor-malformed") != std::string::npos);
    }

    // STG-2..STG-3: Warmup summary parsing.
    {
        lilith::WarmupSummary ws;
        std::string fail_name;
        const std::string line_ok =
            "[warmup] dir=C:\\book shard=0/1 entries=10 unique=8 warmed=8 failed=0 skipped_bad=0 "
            "deferred=0 deferred_bytes=0 memory_refused=0 preload_stop=none no_blob=0 shaders=16 bytes=4096 slow=0 elapsed_ms=25";
        SX_REQUIRE(lilith::ParseWarmupSummaryLine(line_ok, false, ws, fail_name));
        SX_REQUIRE(ws.warmed == 8);
        SX_REQUIRE(ws.elapsed_ms == 25);

        const std::string line_failed =
            "[warmup] dir=C:\\book shard=0/1 entries=10 unique=8 warmed=7 failed=1 skipped_bad=0 "
            "deferred=0 deferred_bytes=0 preload_stop=none no_blob=0 shaders=14 bytes=2048 slow=0 elapsed_ms=25";
        SX_REQUIRE(!lilith::ParseWarmupSummaryLine(line_failed, false, ws, fail_name));
        SX_REQUIRE(fail_name == "warmup-failed");

        const std::string line_no_prog =
            "[warmup] dir=C:\\book shard=0/1 entries=5 unique=5 warmed=0 failed=0 skipped_bad=0 "
            "deferred=0 deferred_bytes=0 preload_stop=none no_blob=0 shaders=0 bytes=0 slow=0 elapsed_ms=5";
        SX_REQUIRE(!lilith::ParseWarmupSummaryLine(line_no_prog, false, ws, fail_name));
        SX_REQUIRE(fail_name == "warmup-no-progress");
    }

    // LOG-2..LOG-4: Bounded log buffer & redaction.
    {
        lilith::BoundedLogBuffer buf(3);
        buf.Push(lilith::LogSignal::kInfo, "t", "one");
        buf.Push(lilith::LogSignal::kInfo, "t", "two");
        buf.Push(lilith::LogSignal::kInfo, "t", "three");
        buf.Push(lilith::LogSignal::kInfo, "t", std::string(lilith::kMaxLogLineBytes + 100, 'x'));
        const auto snap = buf.Snapshot();
        SX_REQUIRE(snap.size() == 3);
        SX_REQUIRE(buf.TruncatedCount() == 1);
        SX_REQUIRE(snap.back().text.find("[truncated]") != std::string::npos);

        lilith::RedactionContext rctx;
        rctx.user_name = "Alice";
        rctx.machine_name = "WORKSTATION01";
        rctx.profile_dir = "C:\\Profiles\\Alice";
        const std::string redacted = lilith::RedactSensitiveText(
            "User Alice on WORKSTATION01 at C:\\Profiles\\Alice\\Documents", rctx);
        SX_REQUIRE(redacted.find("Alice") == std::string::npos);
        SX_REQUIRE(redacted.find("WORKSTATION01") == std::string::npos);
        SX_REQUIRE(redacted.find("<USERPROFILE>") != std::string::npos);
    }

    std::cout << "[test_lilith_scaffold] PASSED (" << banner << ")\n";
    return 0;
}
