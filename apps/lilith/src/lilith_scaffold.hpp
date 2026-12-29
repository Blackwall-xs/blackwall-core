// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>

#ifndef LILITH_VERSION_MAJOR
#define LILITH_VERSION_MAJOR 0
#endif
#ifndef LILITH_VERSION_MINOR
#define LILITH_VERSION_MINOR 2
#endif
#ifndef LILITH_VERSION_PATCH
#define LILITH_VERSION_PATCH 0
#endif
#ifndef LILITH_VERSION_STRING
#define LILITH_VERSION_STRING "0.2.0"
#endif
#ifndef LILITH_LICENSE
#define LILITH_LICENSE "GPL-3.0-or-later"
#endif

namespace lilith {

inline constexpr int kVersionMajor = LILITH_VERSION_MAJOR;
inline constexpr int kVersionMinor = LILITH_VERSION_MINOR;
inline constexpr int kVersionPatch = LILITH_VERSION_PATCH;
inline constexpr const char* kVersionString = LILITH_VERSION_STRING;
inline constexpr const char* kLicenseId = LILITH_LICENSE;
inline constexpr const char* kVersionBanner =
    "Lilith " LILITH_VERSION_STRING " (" LILITH_LICENSE ")";

// Blackwall Design System v1.3.0 tokens (RGBA8888).
struct Palette {
    static constexpr std::uint32_t kBackground = 0x080808FFU;
    static constexpr std::uint32_t kPanel = 0x121212FFU;
    static constexpr std::uint32_t kSurfaceElevated = 0x171717FFU;
    static constexpr std::uint32_t kCardGradientTop = 0x161618FFU;
    static constexpr std::uint32_t kCardGradientBottom = 0x121213FFU;
    static constexpr std::uint32_t kProgressTrack = 0x26262AFFU;
    static constexpr std::uint32_t kBorderSubtle = 0x1E1E1EFFU;
    static constexpr std::uint32_t kBorderCard = 0x2B2B2FFFU;
    static constexpr std::uint32_t kBorderFocus = 0x47474DFFU;
    static constexpr std::uint32_t kTextPrimary = 0xF2F2F7FFU;
    static constexpr std::uint32_t kTextSecondary = 0xC3C3C9FFU;
    static constexpr std::uint32_t kTextMuted = 0x8E8E93FFU;
    static constexpr std::uint32_t kAccentPrimary = 0xE50914FFU;
    static constexpr std::uint32_t kAccentHover = 0xFF1F29FFU;
    static constexpr std::uint32_t kSignalInfo = 0x22D3EEFFU;
    static constexpr std::uint32_t kSignalWarn = 0xFBBF24FFU;
    static constexpr std::uint32_t kSignalStage = 0xE879F9FFU;
    static constexpr std::uint32_t kSignalPass = 0x4ADE80FFU;
    static constexpr std::uint32_t kSignalFail = 0xF87171FFU;

    static constexpr float kRadiusControl = 4.0f;
    static constexpr float kRadiusPanel = 10.0f;
    static constexpr float kRadiusCard = 16.0f;
    static constexpr float kRadiusPill = 999.0f;
    static constexpr float kAccentBarWidth = 3.0f;
};

enum class CliAction {
    kRunGui,
    kPrintVersion,
    kPrintHelp,
    kDryRunPlan,
    kError,
};

struct CliOptions {
    CliAction action = CliAction::kRunGui;
    std::string stage = "play";
    std::string engine;
    std::string compat_renderer;
    std::string compat_exe_path;
    std::string config_path;
    std::string package_dir;
    std::string runner_path;
};

CliAction ParseCliArgs(int argc, const char* const* argv, std::string& error_out);
CliAction ParseCliArgs(int argc, const char* const* argv, CliOptions& opts_out, std::string& error_out);
std::string FormatHelpText();
float ClampDpiScale(float scale);
void RgbaToFloat4(std::uint32_t rgba, float out[4]);

}  // namespace lilith
