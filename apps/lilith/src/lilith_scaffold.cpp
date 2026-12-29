// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lilith_scaffold.hpp"

#include <cmath>
#include <cstring>

namespace lilith {

CliAction ParseCliArgs(int argc, const char* const* argv, std::string& error_out) {
    CliOptions opts;
    return ParseCliArgs(argc, argv, opts, error_out);
}

CliAction ParseCliArgs(int argc, const char* const* argv, CliOptions& opts_out, std::string& error_out) {
    error_out.clear();
    opts_out = CliOptions{};
    bool want_plan = false;

    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (arg == nullptr) {
            continue;
        }
        if (std::strcmp(arg, "--version") == 0 || std::strcmp(arg, "-V") == 0) {
            opts_out.action = CliAction::kPrintVersion;
            return opts_out.action;
        }
        if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            opts_out.action = CliAction::kPrintHelp;
            return opts_out.action;
        }
        if (std::strcmp(arg, "--dry-run") == 0 || std::strcmp(arg, "--print-plan") == 0) {
            want_plan = true;
            continue;
        }
        auto next_val = [&](const char* flag, std::string& dst) -> bool {
            if (i + 1 >= argc || argv[i + 1] == nullptr) {
                error_out = std::string("Missing value for ") + flag;
                return false;
            }
            dst = argv[++i];
            return true;
        };
        if (std::strcmp(arg, "--stage") == 0) {
            if (!next_val("--stage", opts_out.stage)) {
                opts_out.action = CliAction::kError;
                return opts_out.action;
            }
            if (opts_out.stage != "play" && opts_out.stage != "warmup" && opts_out.stage != "doctor") {
                error_out = "Invalid --stage '" + opts_out.stage + "' (expected play, warmup, or doctor)";
                opts_out.action = CliAction::kError;
                return opts_out.action;
            }
            continue;
        }
        if (std::strcmp(arg, "--engine") == 0) {
            if (!next_val("--engine", opts_out.engine)) {
                opts_out.action = CliAction::kError;
                return opts_out.action;
            }
            if (opts_out.engine != "blackwall" && opts_out.engine != "compatibility") {
                error_out = "Invalid --engine '" + opts_out.engine + "' (expected blackwall or compatibility)";
                opts_out.action = CliAction::kError;
                return opts_out.action;
            }
            continue;
        }
        if (std::strcmp(arg, "--compat-renderer") == 0) {
            if (!next_val("--compat-renderer", opts_out.compat_renderer)) {
                opts_out.action = CliAction::kError;
                return opts_out.action;
            }
            if (opts_out.compat_renderer != "auto" &&
                opts_out.compat_renderer != "translated" &&
                opts_out.compat_renderer != "native") {
                error_out = "Invalid --compat-renderer '" + opts_out.compat_renderer +
                            "' (expected auto, translated, or native)";
                opts_out.action = CliAction::kError;
                return opts_out.action;
            }
            continue;
        }
        if (std::strcmp(arg, "--compat-exe") == 0) {
            if (!next_val("--compat-exe", opts_out.compat_exe_path)) {
                opts_out.action = CliAction::kError;
                return opts_out.action;
            }
            continue;
        }
        if (std::strcmp(arg, "--config") == 0) {
            if (!next_val("--config", opts_out.config_path)) {
                opts_out.action = CliAction::kError;
                return opts_out.action;
            }
            continue;
        }
        if (std::strcmp(arg, "--package") == 0) {
            if (!next_val("--package", opts_out.package_dir)) {
                opts_out.action = CliAction::kError;
                return opts_out.action;
            }
            continue;
        }
        if (std::strcmp(arg, "--runner") == 0) {
            if (!next_val("--runner", opts_out.runner_path)) {
                opts_out.action = CliAction::kError;
                return opts_out.action;
            }
            continue;
        }
        error_out = std::string("Unknown option: ") + arg;
        opts_out.action = CliAction::kError;
        return opts_out.action;
    }

    opts_out.action = want_plan ? CliAction::kDryRunPlan : CliAction::kRunGui;
    return opts_out.action;
}

std::string FormatHelpText() {
    return std::string(kVersionBanner) +
           "\n"
           "Usage: lilith [options]\n"
           "\n"
           "Options:\n"
           "  -h, --help          Show this help message and exit\n"
           "  -V, --version       Show version information and exit\n"
           "  --dry-run           Print the resolved launch plan and exit without spawning\n"
           "  --print-plan        Alias for --dry-run\n"
           "  --stage <stage>     Stage for --dry-run: play (default), warmup, or doctor\n"
           "  --engine <engine>   Engine to run: blackwall (default) or compatibility\n"
           "  --compat-renderer <mode>  Compatibility renderer: auto (default), translated, or native\n"
           "  --compat-exe <path> Title executable for Blackwall Compatibility\n"
           "  --config <path>     Override launcher configuration file path\n"
           "  --package <dir>     Override title package directory\n"
           "  --runner <path>     Override blackwall runner executable path\n";
}

float ClampDpiScale(float scale) {
    if (!std::isfinite(scale) || scale < 1.0f) {
        return 1.0f;
    }
    if (scale > 4.0f) {
        return 4.0f;
    }
    return scale;
}

void RgbaToFloat4(std::uint32_t rgba, float out[4]) {
    out[0] = static_cast<float>((rgba >> 24U) & 0xFFU) / 255.0f;
    out[1] = static_cast<float>((rgba >> 16U) & 0xFFU) / 255.0f;
    out[2] = static_cast<float>((rgba >> 8U) & 0xFFU) / 255.0f;
    out[3] = static_cast<float>(rgba & 0xFFU) / 255.0f;
}

}  // namespace lilith
