// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

// Issue #777: the resolved boot plan of `blackwall boot <package_dir>
// --print-plan`. Resolution reads the same configuration, environment and
// title profile the boot resolver reads and reuses the effective-switch helper
// of the boot report; it maps no image, maps no package drive letter and
// publishes no environment variable.

#include "blackwall/runtime/boot_plan.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "blackwall/runtime/emulator.h"
#include "blackwall/runtime/safe_mode.h"
#include "blackwall/runtime/title_profile.h"
#include "blackwall/runtime/virtual_drive.h"
#include "blackwall/version.hpp"

namespace blackwall::runtime {

namespace {

std::string JsonEscape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    out.push_back('"');
    for (unsigned char ch : text) {
        switch (ch) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::string JsonBool(bool value) {
    return value ? "true" : "false";
}

// The backend name the boot resolver would publish and read: --vulkan wins,
// then an existing BLACKWALL_GPU_BACKEND value, then the profile's
// gpu_backend key, else D3D12. Mirrors EffectiveBootSwitches and
// PublishProfileEnvironment without writing to the process environment.
std::string ResolveGpuBackendName(bool cli_vulkan, const TitleProfile& profile) {
    if (cli_vulkan) return "vulkan";
    const char* env = std::getenv("BLACKWALL_GPU_BACKEND");
    if (env != nullptr && env[0] != '\0') {
        return (std::strcmp(env, "vulkan") == 0 || std::strcmp(env, "vkd3d") == 0) ? "vulkan"
                                                                                   : "d3d12";
    }
    if (profile.gpu_backend.has_value()) {
        return (*profile.gpu_backend == "vulkan" || *profile.gpu_backend == "vkd3d") ? "vulkan"
                                                                                      : "d3d12";
    }
    return "d3d12";
}

// One argument of the printed command line, quoted only when it carries a
// space or a quote so an ordinary invocation stays readable.
std::string QuoteCommandArg(const std::string& arg) {
    if (arg.find_first_of(" \t\"") == std::string::npos) return arg;
    std::string out = "\"";
    for (const char ch : arg) {
        if (ch == '"') out += "\\\"";
        else out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

}  // namespace

Status ResolveBootPlan(const std::string& package_dir, const EmulatorConfig& config,
                       bool cli_vulkan, BootPlan* out) {
    if (out == nullptr) {
        return Status::Error(StatusCode::InvalidArgument, "no destination for the boot plan");
    }
    *out = BootPlan{};
    out->runner_version = kVersionString;
    out->build = CurrentBuildIdentity();
    out->stage = "play";
    out->package_root = std::filesystem::absolute(package_dir).string();

    // Read the package config and PE headers to learn the title id. Inspection
    // opens the package files read-only and maps nothing.
    Emulator inspector;
    PackageInspectionReport report;
    const Status inspected = inspector.InspectPackage(package_dir, report);
    if (!inspected.ok()) return inspected;
    out->title_id = report.config.title_id;

    // The optional title profile: --profile path when given, else the default
    // per-title lookup. The default lookup path is never stored in the plan.
    TitleProfile profile;
    bool profile_loaded = false;
    Status profile_status;
    if (config.profile_path.has_value()) {
        out->profile_source = "explicit";
        out->profile_path_given = true;
        out->profile_path = *config.profile_path;
        profile_status = LoadTitleProfile(*config.profile_path, profile, &profile_loaded);
    } else {
        out->profile_source = "title-id";
        profile_status = LoadTitleProfileForTitleId(out->title_id, profile, &profile_loaded);
    }
    if (!profile_status.ok()) {
        return Status::Error(profile_status.code,
                             "title profile rejected: " + profile_status.message);
    }
    out->profile_loaded = profile_loaded;
    out->profile_schema_version = profile.schema_version;

    // The four boot-mode switches, resolved from the same sources as a boot.
    out->mode = ResolveBootModeSettings(config, profile);

    // Safe mode and the enumerated set it turns off when on.
    out->safe_mode = ResolveSafeMode(config, profile);
    for (const char* name : SafeModeDisabledSwitches()) {
        out->safe_mode_set.push_back(name);
    }

    // The package drive preference: explicit config > environment > profile >
    // the default letter, and the first free letter above it on this host.
    char requested = config.package_drive;
    if (requested == 0) {
        const char* env_text = std::getenv("BLACKWALL_PACKAGE_DRIVE");
        requested = vfs::ParsePackageDriveLetter(env_text != nullptr ? env_text : "");
    }
    if (requested == 0 && profile.package_drive.has_value()) {
        requested = *profile.package_drive;
    }
    if (requested == 0) requested = vfs::kDefaultPackageDriveLetter;
    out->requested_drive = requested;
    out->require_drive = config.require_package_drive || profile.require_drive.value_or(false);
    const uint32_t in_use = vfs::PackageDriveLettersInUse();
    out->available_drive = vfs::PickPackageDriveLetter(requested, in_use);
    out->drive_collision = out->available_drive == 0 || out->available_drive != requested;
    out->would_refuse = out->require_drive && out->drive_collision;

    // The effective switches of the boot report helper. The GPU backend is
    // resolved above instead of read back from the environment, because a plan
    // publishes nothing.
    out->switches = EffectiveBootSwitches(config, out->mode);
    out->switches.gpu_backend = ResolveGpuBackendName(cli_vulkan, profile);
    // Issue #1155: publish nothing, but report the same warm cache directory a
    // boot publishes: caller value, then profile cache_dir, then run directory.
    out->switches.warm_cache_dir = ResolveWarmCacheDirectory(profile, config.run_dir);

    return Status::Ok();
}

std::string FormatBootPlanJson(const BootPlan& plan,
                               const std::vector<std::string>& command_line) {
    std::string out;
    out.reserve(2048);
    out += "{\n";
    out += "  \"schema\": " + JsonEscape(kBootPlanSchema) + ",\n";
    out += "  \"runner_version\": " + JsonEscape(plan.runner_version) + ",\n";
    // Issue #1105: additive build identity object, written when present.
    if (plan.build.present) {
        out += "  \"build\": {\n";
        out += "    \"commit\": " + JsonEscape(plan.build.commit) + ",\n";
        out += "    \"dirty\": " + JsonBool(plan.build.dirty) + ",\n";
        out += "    \"build_type\": " + JsonEscape(plan.build.build_type) + ",\n";
        out += "    \"compiler\": " + JsonEscape(plan.build.compiler) + ",\n";
        out += "    \"date\": " + JsonEscape(plan.build.date) + "\n";
        out += "  },\n";
    }
    out += "  \"stage\": " + JsonEscape(plan.stage) + ",\n";
    out += "  \"package_root\": " + JsonEscape(plan.package_root) + ",\n";
    out += "  \"title_id\": " + JsonEscape(plan.title_id) + ",\n";

    out += "  \"profile\": {\n";
    out += "    \"source\": " + JsonEscape(plan.profile_source) + ",\n";
    out += "    \"loaded\": " + JsonBool(plan.profile_loaded);
    if (plan.profile_path_given) {
        out += ",\n    \"path\": " + JsonEscape(plan.profile_path);
    }
    if (plan.profile_loaded) {
        out += ",\n    \"schema_version\": " + std::to_string(plan.profile_schema_version);
    }
    out += "\n  },\n";

    out += "  \"mode\": {\n";
    out += "    \"headless\": " + JsonBool(plan.mode.headless) + ",\n";
    out += "    \"in_process\": " + JsonBool(plan.mode.in_process) + ",\n";
    out += "    \"import_routing\": " + JsonBool(plan.mode.import_routing) + ",\n";
    out += "    \"tls_slot0_redirect\": " + JsonBool(plan.mode.tls_slot0_redirect) + "\n";
    out += "  },\n";

    out += "  \"safe_mode\": " + JsonBool(plan.safe_mode) + ",\n";
    out += "  \"safe_mode_set\": [";
    for (size_t i = 0; i < plan.safe_mode_set.size(); ++i) {
        out += (i == 0) ? "\n" : ",\n";
        out += "    " + JsonEscape(plan.safe_mode_set[i]);
    }
    if (plan.safe_mode_set.empty()) {
        out += "],\n";
    } else {
        out += "\n  ],\n";
    }

    const std::string requested =
        plan.requested_drive != 0 ? std::string(1, plan.requested_drive) : std::string();
    const std::string available =
        plan.available_drive != 0 ? std::string(1, plan.available_drive) : std::string();
    out += "  \"package_drive\": {\n";
    out += "    \"requested\": " + JsonEscape(requested) + ",\n";
    out += "    \"available\": " + JsonEscape(available) + ",\n";
    out += "    \"collision\": " + JsonBool(plan.drive_collision) + ",\n";
    out += "    \"require_drive\": " + JsonBool(plan.require_drive) + ",\n";
    out += "    \"would_refuse\": " + JsonBool(plan.would_refuse) + "\n";
    out += "  },\n";

    const BootSwitches& sw = plan.switches;
    out += "  \"switches\": {\n";
    out += "    \"headless\": " + JsonBool(sw.headless) + ",\n";
    out += "    \"in_process\": " + JsonBool(sw.in_process) + ",\n";
    out += "    \"import_routing\": " + JsonBool(sw.import_routing) + ",\n";
    out += "    \"tls_slot0_redirect\": " + JsonBool(sw.tls_slot0_redirect) + ",\n";
    out += "    \"prefer_warp\": " + JsonBool(sw.prefer_warp) + ",\n";
    out += "    \"gpu_backend\": " + JsonEscape(sw.gpu_backend) + ",\n";
    out += "    \"trace\": " + JsonBool(sw.trace) + ",\n";
    out += "    \"boot_trace\": " + JsonBool(sw.boot_trace) + ",\n";
    out += "    \"stats\": " + JsonBool(sw.stats) + ",\n";
    out += "    \"fps_cap\": " + std::to_string(sw.fps_cap) + ",\n";
    out += "    \"max_frames\": " + std::to_string(sw.max_frames) + ",\n";
    out += "    \"force_relocate\": " + JsonBool(sw.force_relocate) + ",\n";
    out += "    \"xmem_mapping\": " + JsonBool(sw.xmem_mapping) + ",\n";
    out += "    \"readiness_gate\": " + JsonBool(sw.readiness_gate) + ",\n";
    out += "    \"frame_log_session\": " + JsonBool(sw.frame_log_session) + ",\n";
    out += "    \"shader_heap_ceiling\": " + JsonBool(sw.shader_heap_ceiling) + ",\n";
    out += "    \"thread_placement\": " + JsonBool(sw.thread_placement) + ",\n";
    out += "    \"cores\": " + JsonEscape(sw.cores) + ",\n";
    out += "    \"reserved_cores\": " + JsonEscape(sw.reserved_cores) + ",\n";
    if (sw.warm_cache_dir.empty()) {
        out += "    \"guest_cpu_topology\": " + JsonEscape(sw.guest_cpu_topology) + "\n";
    } else {
        out += "    \"guest_cpu_topology\": " + JsonEscape(sw.guest_cpu_topology) + ",\n";
        out += "    \"warm_cache_dir\": " + JsonEscape(sw.warm_cache_dir) + "\n";
    }
    out += "  },\n";

    std::string command = "blackwall";
    for (const std::string& arg : command_line) {
        command += " " + QuoteCommandArg(arg);
    }
    out += "  \"command_line\": " + JsonEscape(command) + "\n";
    out += "}\n";
    return out;
}

}  // namespace blackwall::runtime
