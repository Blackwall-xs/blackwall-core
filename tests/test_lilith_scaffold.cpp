// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>

#include "blackwall/version.hpp"
#include "lilith_scaffold.hpp"
#include "sx_check.h"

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

    // CLI argument parsing.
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

        const char* argv_bad[] = {"lilith", "--unknown-flag"};
        SX_REQUIRE(lilith::ParseCliArgs(2, argv_bad, err) == lilith::CliAction::kError);
        SX_REQUIRE(!err.empty());

        const std::string help = lilith::FormatHelpText();
        SX_REQUIRE(help.find("--version") != std::string::npos);
        SX_REQUIRE(help.find("--help") != std::string::npos);
    }

    // Blackwall Design System v1.3.0 palette tokens and RGBA conversion.
    {
        SX_REQUIRE(lilith::Palette::kBackground == 0x080808FFU);
        SX_REQUIRE(lilith::Palette::kPanel == 0x121212FFU);
        SX_REQUIRE(lilith::Palette::kAccentPrimary == 0xE50914FFU);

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

    std::cout << "[test_lilith_scaffold] PASSED (" << banner << ")\n";
    return 0;
}
