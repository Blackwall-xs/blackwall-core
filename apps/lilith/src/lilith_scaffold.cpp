// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lilith_scaffold.hpp"

#include <cmath>
#include <cstring>

namespace lilith {

CliAction ParseCliArgs(int argc, const char* const* argv, std::string& error_out) {
    error_out.clear();
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (arg == nullptr) {
            continue;
        }
        if (std::strcmp(arg, "--version") == 0 || std::strcmp(arg, "-V") == 0) {
            return CliAction::kPrintVersion;
        }
        if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            return CliAction::kPrintHelp;
        }
        error_out = std::string("Unknown option: ") + arg;
        return CliAction::kError;
    }
    return CliAction::kRunGui;
}

std::string FormatHelpText() {
    return std::string(kVersionBanner) +
           "\n"
           "Usage: lilith [options]\n"
           "\n"
           "Options:\n"
           "  -h, --help     Show this help message and exit\n"
           "  -V, --version  Show version information and exit\n";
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
