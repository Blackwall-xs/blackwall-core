// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #563: the retail-safe default boot mode. Covers the named modes, the
// four per-title profile keys, the documented precedence (explicit CLI
// override > environment > profile > interactive default) and a synthetic
// guest that reads its own TLS slot 0 and imports a console-only symbol to
// present using the defaults alone.

#include "sx_check.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "blackwall/core/config.h"
#include "blackwall/runtime/emulator.h"
#include "blackwall/runtime/title_profile.h"

namespace {

const char* const kModeEnvNames[] = {
    "BLACKWALL_HEADLESS",
    "BLACKWALL_IN_PROCESS",
    "BLACKWALL_IMPORT_ROUTING",
    "BLACKWALL_TLS_SLOT0_REDIRECT",
};

void ClearModeEnvironment() {
    for (const char* name : kModeEnvNames) {
#if defined(_WIN32)
        SetEnvironmentVariableA(name, nullptr);
        _putenv_s(name, "");
#else
        unsetenv(name);
#endif
    }
}

void SetEnvironment(const char* name, const char* value) {
#if defined(_WIN32)
    SetEnvironmentVariableA(name, value);
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

std::string GetEnvironment(const char* name) {
#if defined(_WIN32)
    char buffer[32] = {};
    const unsigned long size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size == 0 || size >= sizeof(buffer) ? std::string() : std::string(buffer);
#else
    const char* value = std::getenv(name);
    return value == nullptr ? std::string() : std::string(value);
#endif
}

std::string TempProfilePath(std::string_view name) {
    return std::filesystem::temp_directory_path().string() + "\\blackwall_boot_mode_" +
           std::string(name) + ".json";
}

void WriteProfile(const std::string& path, const char* content) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    SX_REQUIRE(file.is_open());
    file << content;
    SX_REQUIRE(file.good());
}

void TestModesAndDefaults() {
    const blackwall::BootModeSettings interactive =
        blackwall::BootModeDefaults(blackwall::BootMode::Interactive);
    SX_REQUIRE(!interactive.headless);
    SX_REQUIRE(interactive.in_process);
    SX_REQUIRE(interactive.import_routing);
    SX_REQUIRE(interactive.tls_slot0_redirect);

    const blackwall::BootModeSettings child =
        blackwall::BootModeDefaults(blackwall::BootMode::ChildProcess);
    SX_REQUIRE(child.headless);
    SX_REQUIRE(!child.in_process);
    SX_REQUIRE(!child.import_routing);
    SX_REQUIRE(!child.tls_slot0_redirect);

    blackwall::BootMode parsed = blackwall::kDefaultBootMode;
    SX_REQUIRE(blackwall::ParseBootModeName("interactive", parsed));
    SX_REQUIRE(parsed == blackwall::BootMode::Interactive);
    SX_REQUIRE(blackwall::ParseBootModeName("child", parsed));
    SX_REQUIRE(parsed == blackwall::BootMode::ChildProcess);
    SX_REQUIRE(blackwall::ParseBootModeName("child-process", parsed));
    SX_REQUIRE(parsed == blackwall::BootMode::ChildProcess);
    SX_REQUIRE(!blackwall::ParseBootModeName("retail", parsed));

    ClearModeEnvironment();
    const blackwall::BootModeSettings defaults =
        blackwall::ResolveBootModeSettings(blackwall::EmulatorConfig{},
                                           blackwall::TitleProfile{});
    SX_REQUIRE(!defaults.headless);
    SX_REQUIRE(defaults.in_process);
    SX_REQUIRE(defaults.import_routing);
    SX_REQUIRE(defaults.tls_slot0_redirect);
}

void TestProfileKeysAndPrecedence() {
    const std::string path = TempProfilePath("PRECEDENCE");
    WriteProfile(path, R"({
  "in_process": false,
  "import_routing": false,
  "tls_slot0_redirect": false,
  "headless": true
})");
    blackwall::TitleProfile profile;
    SX_REQUIRE(blackwall::LoadTitleProfile(path, profile).ok());
    SX_REQUIRE(profile.in_process.has_value() && !*profile.in_process);
    SX_REQUIRE(profile.import_routing.has_value() && !*profile.import_routing);
    SX_REQUIRE(profile.tls_slot0_redirect.has_value() && !*profile.tls_slot0_redirect);
    SX_REQUIRE(profile.headless.has_value() && *profile.headless);

    // Profile values apply when the environment and the CLI are silent.
    ClearModeEnvironment();
    blackwall::BootModeSettings settings =
        blackwall::ResolveBootModeSettings(blackwall::EmulatorConfig{}, profile);
    SX_REQUIRE(settings.headless);
    SX_REQUIRE(!settings.in_process);
    SX_REQUIRE(!settings.import_routing);
    SX_REQUIRE(!settings.tls_slot0_redirect);

    // Environment beats the profile.
    SetEnvironment("BLACKWALL_IN_PROCESS", "1");
    SetEnvironment("BLACKWALL_HEADLESS", "0");
    settings = blackwall::ResolveBootModeSettings(blackwall::EmulatorConfig{}, profile);
    SX_REQUIRE(!settings.headless);
    SX_REQUIRE(settings.in_process);
    SX_REQUIRE(!settings.import_routing);
    SX_REQUIRE(!settings.tls_slot0_redirect);

    // Explicit CLI overrides beat both the environment and the profile.
    blackwall::EmulatorConfig cli;
    cli.in_process = false;
    cli.headless = true;
    cli.import_routing = true;
    settings = blackwall::ResolveBootModeSettings(cli, profile);
    SX_REQUIRE(settings.headless);
    SX_REQUIRE(!settings.in_process);
    SX_REQUIRE(settings.import_routing);
    SX_REQUIRE(!settings.tls_slot0_redirect);

    // The resolved values are published to the environment for the shims and
    // the child-process path, and an explicit profile publish never overwrites
    // an existing environment value.
    ClearModeEnvironment();
    blackwall::PublishProfileEnvironment(profile);
    SX_REQUIRE(GetEnvironment("BLACKWALL_IN_PROCESS") == "0");
    SX_REQUIRE(GetEnvironment("BLACKWALL_IMPORT_ROUTING") == "0");
    SX_REQUIRE(GetEnvironment("BLACKWALL_TLS_SLOT0_REDIRECT") == "0");
    SX_REQUIRE(GetEnvironment("BLACKWALL_HEADLESS") == "1");

    blackwall::TitleProfile opposite;
    opposite.in_process = true;
    opposite.headless = false;
    blackwall::PublishProfileEnvironment(opposite);
    SX_REQUIRE(GetEnvironment("BLACKWALL_IN_PROCESS") == "0");
    SX_REQUIRE(GetEnvironment("BLACKWALL_HEADLESS") == "1");

    ClearModeEnvironment();
    std::remove(path.c_str());
}

#if defined(_WIN32)
void TestDefaultInteractiveBoot() {
    ClearModeEnvironment();
    const std::filesystem::path package_dir =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "packages" / "default_boot_probe";
    SX_REQUIRE(std::filesystem::exists(package_dir / "MicrosoftGame.Config"));

    // Defaults alone: no CLI override, no profile, no mode environment.
    blackwall::EmulatorConfig config;
    blackwall::Emulator emulator(config);
    const blackwall::Status status = emulator.BootPackage(package_dir.string());
    if (!status.ok()) {
        std::fprintf(stderr, "[test_boot_mode_defaults] default boot failed: %s\n",
                     status.message.c_str());
    }
    SX_REQUIRE(status.ok());

    SX_REQUIRE(GetEnvironment("BLACKWALL_HEADLESS") == "0");
    SX_REQUIRE(GetEnvironment("BLACKWALL_IN_PROCESS") == "1");
    SX_REQUIRE(GetEnvironment("BLACKWALL_IMPORT_ROUTING") == "1");
    SX_REQUIRE(GetEnvironment("BLACKWALL_TLS_SLOT0_REDIRECT") == "1");
}
#endif

}  // namespace

int main() {
    TestModesAndDefaults();
    TestProfileKeysAndPrecedence();
#if defined(_WIN32)
    TestDefaultInteractiveBoot();
#endif
    std::printf("[test_boot_mode_defaults] PASSED\n");
    return 0;
}
