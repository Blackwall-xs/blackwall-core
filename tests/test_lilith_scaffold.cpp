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
#include "lilith_diag.hpp"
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
    static_assert(lilith::kVersionMajor == blackwall::kVersionMajor);
    static_assert(lilith::kVersionMinor == blackwall::kVersionMinor);
    static_assert(lilith::kVersionPatch == blackwall::kVersionPatch);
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
        static_assert(lilith::Palette::kBackground == 0x080808FFU);
        static_assert(lilith::Palette::kPanel == 0x121212FFU);
        static_assert(lilith::Palette::kCardGradientTop == 0x161618FFU);
        static_assert(lilith::Palette::kCardGradientBottom == 0x121213FFU);
        static_assert(lilith::Palette::kProgressTrack == 0x26262AFFU);
        static_assert(lilith::Palette::kAccentPrimary == 0xE50914FFU);
        static_assert(lilith::Palette::kAccentHover == 0xFF1F29FFU);
        static_assert(lilith::Palette::kSignalInfo == 0x22D3EEFFU);
        static_assert(lilith::Palette::kSignalWarn == 0xFBBF24FFU);
        static_assert(lilith::Palette::kSignalStage == 0xE879F9FFU);
        static_assert(lilith::Palette::kSignalPass == 0x4ADE80FFU);
        static_assert(lilith::Palette::kSignalFail == 0xF87171FFU);
        static_assert(lilith::Palette::kRadiusPill == 999.0f);
        static_assert(lilith::Palette::kAccentBarWidth == 3.0f);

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

        const lilith::StageCommand play_cmd = lilith::BuildStageCommand(
            lilith::LaunchStage::kPlay, cfg, {}, false, "C:\\Logs\\run");
        SX_REQUIRE(!play_cmd.below_normal_priority);
        SX_REQUIRE(play_cmd.command_line.find("boot") != std::string::npos);
        SX_REQUIRE(play_cmd.command_line.find("--run-dir") != std::string::npos);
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

    // SAFE-1..SAFE-4 & CRASH-1: Safe-mode retry state machine & unclean-end marker.
    {
        TempDirGuard tmp("safe");
        const std::filesystem::path logs_dir = tmp.path / "logs";
        std::string err;
        SX_REQUIRE(lilith::WriteUncleanEndMarker(logs_dir, "boot-123", false, err));
        const auto marker = lilith::ReadUncleanEndMarker(logs_dir);
        SX_REQUIRE(marker.present);
        SX_REQUIRE(marker.boot_id == "boot-123");
        SX_REQUIRE(!marker.safe_mode);
        lilith::ClearUncleanEndMarker(logs_dir);
        SX_REQUIRE(!lilith::ReadUncleanEndMarker(logs_dir).present);

        // 1. Primary non-zero triggers exactly one safe-mode retry.
        lilith::SafeModeRetryState sm;
        sm.BeginPlaySession(false, true, true);
        bool retry = false;
        lilith::RunResult r1;
        r1.finished = true;
        r1.exit_code = 1;
        r1.outcome = lilith::RunOutcome::kCrashed;
        r1.log_path = logs_dir / "lilith-play-1.log";
        sm.OnPlayExited(r1, retry);
        SX_REQUIRE(retry);
        SX_REQUIRE(sm.InSafeModeRetry());

        // 2. Safe-mode retry failure does NOT trigger a second retry; names both logs.
        lilith::RunResult r2;
        r2.finished = true;
        r2.exit_code = 2;
        r2.outcome = lilith::RunOutcome::kCrashed;
        r2.log_path = logs_dir / "lilith-play-safemode-2.log";
        sm.OnPlayExited(r2, retry);
        SX_REQUIRE(!retry);
        SX_REQUIRE(!sm.InSafeModeRetry());
        const std::string summary = sm.FormatFailureSummary();
        SX_REQUIRE(summary.find("lilith-play-1.log") != std::string::npos);
        SX_REQUIRE(summary.find("lilith-play-safemode-2.log") != std::string::npos);

        // 3. Stopped-by-user never retries.
        sm.BeginPlaySession(false, true, false);
        r1.outcome = lilith::RunOutcome::kStoppedByUser;
        sm.OnPlayExited(r1, retry);
        SX_REQUIRE(!retry);

        // 4. Disabled auto-retry never retries.
        sm.BeginPlaySession(false, false, false);
        r1.outcome = lilith::RunOutcome::kCrashed;
        sm.OnPlayExited(r1, retry);
        SX_REQUIRE(!retry);
    }

    // CRASH-3..CRASH-6: Crash evidence parsing, classification, and DRED policy.
    {
        const std::string ev_json = R"({
            "schema": "blackwall.crash-evidence/1",
            "phase": "guest",
            "timestamp_utc": "2026-12-23T00:00:00Z",
            "process_id": 4242,
            "exception": { "code": "0x887A0005", "name": "DXGI_ERROR_DEVICE_REMOVED" },
            "fault": { "address_class": "guest", "module": "title.exe" },
            "dump_written": true
        })";
        lilith::CrashEvidenceRecord ev;
        std::string err;
        SX_REQUIRE(lilith::ParseCrashEvidenceJson(ev_json, ev, err));
        SX_REQUIRE(ev.present);
        SX_REQUIRE(ev.phase == "guest");
        SX_REQUIRE(ev.exc_code == "0x887A0005");

        lilith::CrashClassificationInput in;
        in.record_present = ev.present;
        in.record_exception_code = ev.exc_code;
        in.device_lost = true;
        in.device_lost_reason = "hung";
        const auto cls = lilith::ClassifyCrashEvidence(in);
        SX_REQUIRE(cls.matched);
        SX_REQUIRE(cls.crash_class == "device-removed");
        SX_REQUIRE(cls.confidence == "high");
        SX_REQUIRE(!cls.actionable_warning.empty());

        lilith::LauncherConfig cfg;
        SX_REQUIRE(lilith::ApplyDredPolicy(cfg, cls, lilith::RunOutcome::kCrashed));
        SX_REQUIRE(cfg.dred_enabled);
        SX_REQUIRE(cfg.dred_countdown == 3);
        SX_REQUIRE(lilith::ApplyDredPolicy(cfg, {}, lilith::RunOutcome::kClean));
        SX_REQUIRE(!cfg.dred_enabled);
        SX_REQUIRE(cfg.dred_countdown == 0);
    }

    // LOG-4, LOG-5, PKG-6: Redaction, support zip + manifest, and single-instance guard.
    {
        TempDirGuard tmp("bundle");
        lilith::RedactionContext rctx;
        rctx.user_name = "Alice";
        rctx.machine_name = "BOX99";
        const std::string home_sample = std::string("C:\\Us") + "ers\\Alice\\Docs";
        const std::string raw =
            "path=" + home_sample + "\n"
            "Authorization: Bearer super_secret_token\n"
            "api_key=ghp_1234567890abcdef123456\n"
            "contact=bob@example.invalid\n"
            "gamertag=PlayerOne\n";
        lilith::RedactionCounts counts;
        const std::string redacted = lilith::RedactSupportText(raw, rctx, counts);
        SX_REQUIRE(redacted.find("Alice") == std::string::npos);
        SX_REQUIRE(redacted.find("super_secret_token") == std::string::npos);
        SX_REQUIRE(redacted.find("ghp_1234567890abcdef123456") == std::string::npos);
        SX_REQUIRE(redacted.find("bob@example.invalid") == std::string::npos);
        SX_REQUIRE(redacted.find("PlayerOne") == std::string::npos);
        SX_REQUIRE(counts.user_folder >= 1);
        SX_REQUIRE(counts.bearer_token >= 1);
        SX_REQUIRE(counts.secret_shaped >= 1);
        SX_REQUIRE(counts.email >= 1);
        SX_REQUIRE(counts.account_id >= 1);

        lilith::LauncherConfig cfg;
        cfg.data_root = tmp.path.string();
        std::vector<lilith::LogEntry> logs = {
            {lilith::LogSignal::kInfo, "test", raw},
        };
        std::filesystem::path zip_path;
        std::filesystem::path bundle_dir;
        std::string exp_err;
        SX_REQUIRE(lilith::ExportSupportBundleZip(
            tmp.path, cfg, logs, "{\"schema\":\"blackwall.doctor/1\"}", {}, zip_path, bundle_dir, exp_err));
        SX_REQUIRE(std::filesystem::exists(zip_path));
        SX_REQUIRE(std::filesystem::exists(bundle_dir / "manifest.json"));
        const std::string manifest_text = ReadTextFile(bundle_dir / "manifest.json");
        SX_REQUIRE(manifest_text.find("blackwall.support-bundle-manifest/1") != std::string::npos);
        const std::string zip_bytes = ReadTextFile(zip_path);
        SX_REQUIRE(zip_bytes.size() > 22);
        SX_REQUIRE(zip_bytes[0] == 'P' && zip_bytes[1] == 'K');

        lilith::SingleInstanceGuard g1;
        std::string g_err;
        SX_REQUIRE(g1.Acquire(tmp.path, g_err));
        lilith::SingleInstanceGuard g2;
        SX_REQUIRE(!g2.Acquire(tmp.path, g_err));
        g1.Release();
        SX_REQUIRE(g2.Acquire(tmp.path, g_err));
    }

    // Blackwall Compatibility engine adapter (config, env, commands, CLI, profile separation).
    {
        std::string err;
        lilith::CliOptions copts;
        const char* argv_compat[] = {
            "lilith", "--print-plan", "--stage", "warmup",
            "--engine", "compatibility",
            "--compat-renderer", "native",
            "--compat-exe", "C:\\Games\\Title\\game.exe",
        };
        SX_REQUIRE(lilith::ParseCliArgs(10, argv_compat, copts, err) == lilith::CliAction::kDryRunPlan);
        SX_REQUIRE(copts.engine == "compatibility");
        SX_REQUIRE(copts.compat_renderer == "native");
        SX_REQUIRE(copts.compat_exe_path == "C:\\Games\\Title\\game.exe");
        SX_REQUIRE(err.empty());

        const char* argv_bad_eng[] = {"lilith", "--engine", "unknown"};
        SX_REQUIRE(lilith::ParseCliArgs(3, argv_bad_eng, copts, err) == lilith::CliAction::kError);
        SX_REQUIRE(!err.empty());

        const std::string help = lilith::FormatHelpText();
        SX_REQUIRE(help.find("--engine") != std::string::npos);
        SX_REQUIRE(help.find("--compat-renderer") != std::string::npos);
        SX_REQUIRE(help.find("--compat-exe") != std::string::npos);

        const std::string bad_compat_json = R"({
            "schema_version": 1,
            "engine": "bogus",
            "compat_renderer": "quantum"
        })";
        const lilith::ConfigLoadResult clamped = lilith::LoadConfigFromString(bad_compat_json);
        SX_REQUIRE(clamped.ok);
        SX_REQUIRE(clamped.modified_on_load);
        SX_REQUIRE(clamped.config.engine == "blackwall");
        SX_REQUIRE(clamped.config.compat_renderer == "auto");

        lilith::LauncherConfig ccfg;
        ccfg.engine = "compatibility";
        ccfg.compat_renderer = "native";
        ccfg.compat_exe_path = "C:\\Games\\Title\\game.exe";
        ccfg.package_dir = "C:\\Games\\Title";
        ccfg.data_root = "C:\\LilithData";
        ccfg.frame_cap = 60;
        ccfg.pipeline_workers = 4;

        const std::string serialized = lilith::SerializeConfig(ccfg);
        const lilith::ConfigLoadResult reloaded = lilith::LoadConfigFromString(serialized);
        SX_REQUIRE(reloaded.ok);
        SX_REQUIRE(!reloaded.modified_on_load);
        SX_REQUIRE(reloaded.config.engine == "compatibility");
        SX_REQUIRE(reloaded.config.compat_renderer == "native");
        SX_REQUIRE(reloaded.config.compat_exe_path == "C:\\Games\\Title\\game.exe");

        const auto bw_prof = lilith::EngineProfileDir("C:\\LilithData", "blackwall");
        const auto compat_prof = lilith::EngineProfileDir("C:\\LilithData", "compatibility");
        SX_REQUIRE(bw_prof != compat_prof);
        SX_REQUIRE(compat_prof.filename() == "compatibility");
        SX_REQUIRE(bw_prof.filename() == "blackwall");

        const std::vector<std::pair<std::string, std::string>> inherited = {
            {"LILITH_STAGE", "stale"},
            {"BWCOMPAT_FRAME_RATE", "999"},
            {"BWCOMPAT_USER_EXTRA", "keep"},
        };
        const lilith::EnvBuildResult cenv = lilith::BuildChildEnvironment(ccfg, inherited);
        auto find_cenv = [&](const std::string& k) -> std::string {
            for (const auto& kv : cenv.env) {
                if (kv.first == k) {
                    return kv.second;
                }
            }
            return "__UNSET__";
        };
        SX_REQUIRE(find_cenv("LILITH_STAGE") == "__UNSET__");
        SX_REQUIRE(find_cenv("BWCOMPAT_GAME_DIR") == "C:\\Games\\Title");
        SX_REQUIRE(find_cenv("BWCOMPAT_CACHE_DIR") == (compat_prof / "cache").string());
        SX_REQUIRE(find_cenv("BWCOMPAT_DATA_DIR") == (compat_prof / "data").string());
        SX_REQUIRE(find_cenv("BWCOMPAT_FRAME_RATE") == "60");
        SX_REQUIRE(find_cenv("BWCOMPAT_USER_EXTRA") == "keep");

        const lilith::StageCommand cplay =
            lilith::BuildStageCommand(lilith::LaunchStage::kPlay, ccfg);
        SX_REQUIRE(cplay.executable == "bwcompat");
        SX_REQUIRE(cplay.command_line.find("run") != std::string::npos);
        SX_REQUIRE(cplay.command_line.find("game.exe") != std::string::npos);
        SX_REQUIRE(cplay.command_line.find("--execute") != std::string::npos);
        SX_REQUIRE(cplay.command_line.find("--unimplemented trap") != std::string::npos);
        SX_REQUIRE(cplay.command_line.find("--console series-x") != std::string::npos);

        const lilith::StageCommand cwarm =
            lilith::BuildStageCommand(lilith::LaunchStage::kWarmup, ccfg, {}, false);
        SX_REQUIRE(cwarm.below_normal_priority);
        SX_REQUIRE(cwarm.command_line.find("prepare-shaders") != std::string::npos);
        SX_REQUIRE(cwarm.command_line.find("--prepare-mode full") != std::string::npos);
        SX_REQUIRE(cwarm.command_line.find("--native") != std::string::npos);
        SX_REQUIRE(cwarm.command_line.find("--jobs 4") != std::string::npos);

        const lilith::StageCommand cdoc =
            lilith::BuildStageCommand(lilith::LaunchStage::kDoctor, ccfg);
        SX_REQUIRE(cdoc.command_line == "bwcompat config");

        const std::string cplan = lilith::FormatDryRunPlanJson(ccfg, cplay, cenv);
        lilith::json::Value cplan_val;
        std::string parse_err;
        SX_REQUIRE(lilith::json::Parse(cplan, cplan_val, parse_err));
        SX_REQUIRE(cplan_val.Find("engine")->AsStringOr() == "compatibility");
        SX_REQUIRE(cplan_val.Find("compat_renderer")->AsStringOr() == "native");
    }

    std::cout << "[test_lilith_scaffold] PASSED (" << banner << ")\n";
    return 0;
}
