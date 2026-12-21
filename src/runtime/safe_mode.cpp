// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #588: the runner safe-mode switch and the enumerated set of risky
// class B mechanisms a safe-mode run turns off.

#include "blackwall/runtime/safe_mode.h"

#include <cctype>
#include <cstdlib>
#include <string>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace blackwall {

namespace {

// Mirrors the boot resolver's accepted spellings for the mode switches.
bool ParseSafeModeEnvironmentBool(const char* text, bool& out) {
    if (text == nullptr || *text == '\0') return false;
    std::string lower(text);
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (lower == "1" || lower == "true" || lower == "on" || lower == "yes") {
        out = true;
        return true;
    }
    if (lower == "0" || lower == "false" || lower == "off" || lower == "no") {
        out = false;
        return true;
    }
    return false;
}

void SetProcessEnvironmentValue(const char* name, const char* value) noexcept {
#if defined(_WIN32)
    SetEnvironmentVariableA(name, value);
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

}  // namespace

const std::vector<const char*>& SafeModeDisabledSwitches() {
    // Ordered the way docs/ENV_SWITCHES.md orders its switch table. The drift
    // test compares this list, element by element, with the documented set.
    static const std::vector<const char*> kSwitches = {
        "BLACKWALL_COMMIT_VALVE",
        "BLACKWALL_CONSOLE_RESERVATION",
        "BLACKWALL_D3D12X_EXTENDED_SLOTS",
        "BLACKWALL_D3D12X_FORMAT_PARITY",
        "BLACKWALL_D3D12X_TRANSLATE",
        "BLACKWALL_DESCRIPTOR_MIRROR",
        "BLACKWALL_GPU_DIFF",
        "BLACKWALL_GPU_STATE_SHADOW",
        "BLACKWALL_GPU_UPLOAD",
        "BLACKWALL_GPUVA_FAULTS",
        "BLACKWALL_PSO_BLOB_CACHE",
        "BLACKWALL_ROOT_BINDING_PROMOTION",
        "BLACKWALL_SHADER_HEAP_CEILING",
        "BLACKWALL_SHADOW_BUFFERS",
        "BLACKWALL_SPILL_ARENA",
        "BLACKWALL_SPLIT_SUBMISSIONS",
        "BLACKWALL_TEXTURE_DETILE",
        "BLACKWALL_UAV_WRITEBACK",
        "BLACKWALL_VRAM_SLABS",
        "BLACKWALL_XMEM_OPEN_HEAP",
    };
    return kSwitches;
}

bool ResolveSafeMode(const EmulatorConfig& config, const TitleProfile& profile) noexcept {
    if (config.safe_mode.has_value()) return *config.safe_mode;
    bool env_value = false;
    if (ParseSafeModeEnvironmentBool(std::getenv(kSafeModeEnvSwitchName), env_value)) {
        return env_value;
    }
    // Issue #759: the one-time retry flag arms safe mode once. It ranks below
    // the explicit override and BLACKWALL_SAFE_MODE, so an explicit
    // no-safe-mode still wins, and above the title profile key.
    bool retry_value = false;
    if (ParseSafeModeEnvironmentBool(std::getenv(kSafeModeRetryEnvSwitchName), retry_value) &&
        retry_value) {
        return true;
    }
    if (profile.safe_mode.has_value()) return *profile.safe_mode;
    return false;
}

void PublishSafeModeRetryArm(bool armed) noexcept {
    SetProcessEnvironmentValue(kSafeModeRetryEnvSwitchName, armed ? "1" : "0");
}

void PublishSafeModeEnvironment(bool enabled) noexcept {
    SetProcessEnvironmentValue(kSafeModeEnvSwitchName, enabled ? "1" : "0");
    if (!enabled) return;
    for (const char* name : SafeModeDisabledSwitches()) {
        SetProcessEnvironmentValue(name, "0");
    }
}

}  // namespace blackwall
