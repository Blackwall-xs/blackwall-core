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
#include <iterator>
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

std::string ReadFileText(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    SX_REQUIRE(file.is_open());
    std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    SX_REQUIRE(!text.empty());
    return text;
}

long long ReportNumber(const std::string& text, const char* key) {
    const std::string needle = std::string("\"") + key + "\": ";
    const size_t pos = text.find(needle);
    if (pos == std::string::npos) return -1;
    return std::strtoll(text.c_str() + pos + needle.size(), nullptr, 10);
}

#if defined(_WIN32)
void TestDefaultInteractiveBoot() {
    ClearModeEnvironment();
    const std::filesystem::path package_dir =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "packages" / "default_boot_probe";
    SX_REQUIRE(std::filesystem::exists(package_dir / "MicrosoftGame.Config"));
    const std::string report_path = TempProfilePath("DEFAULT_BOOT_REPORT");
    std::remove(report_path.c_str());
    const std::string run_report_path = TempProfilePath("DEFAULT_BOOT_RUN_REPORT");
    std::remove(run_report_path.c_str());

    // Defaults alone: no mode override, no profile, no mode environment. The
    // report path is a diagnostic, not one of the four boot-mode switches.
    blackwall::EmulatorConfig config;
    config.report_path = report_path;
    config.run_report_path = run_report_path;
    blackwall::Emulator emulator(config);
    const blackwall::Status status = emulator.BootPackage(package_dir.string());
    if (!status.ok()) {
        std::fprintf(stderr, "[test_boot_mode_defaults] default boot failed: %s\n",
                     status.message.c_str());
    }
    SX_REQUIRE(status.ok());

    // The resolved mode is the interactive default.
    SX_REQUIRE(!emulator.LastBootMode().headless);
    SX_REQUIRE(emulator.LastBootMode().in_process);
    SX_REQUIRE(emulator.LastBootMode().import_routing);
    SX_REQUIRE(emulator.LastBootMode().tls_slot0_redirect);

    // Issue #563 (review N2): the switches actually took effect in the loader,
    // not only resolved. At least one gs:[0x58] site was redirected, and the
    // console-only import was routed into the replacement bucket with the
    // probe's ordinary imports in the Windows bucket, none left as a logged
    // stub because routing was off.
    SX_REQUIRE(emulator.LastBootTlsSlot0SitesPatched() > 0);
    const blackwall::ImportRoutingSummary routing = emulator.LastBootRoutingSummary();
    SX_REQUIRE(routing.replacement > 0);
    SX_REQUIRE(routing.windows_dll > 0);
    SX_REQUIRE(routing.logged_stub == 0);

    // Issue #569: --report, with the interactive defaults, writes the boot
    // report under the blackwall.boot-report/1 schema; the import-routing
    // journal the old --report wrote is asked for separately (--run-report).
    const std::string report = ReadFileText(report_path);
    SX_REQUIRE(report.find("blackwall.boot-report/1") != std::string::npos);
    SX_REQUIRE(report.find("\"exit_class\": \"clean\"") != std::string::npos);
    std::remove(report_path.c_str());
    const std::string run_report = ReadFileText(run_report_path);
    SX_REQUIRE(run_report.find("blackwall.run-report.v1") != std::string::npos);
    SX_REQUIRE(ReportNumber(run_report, "replacement") >= 1);
    SX_REQUIRE(ReportNumber(run_report, "windows_dll") >= 1);
    SX_REQUIRE(ReportNumber(run_report, "logged_stub") == 0);
    std::remove(run_report_path.c_str());

    // Issue #563 (review N1): the four mode variables are the caller's again
    // once the boot returns, back to unset here.
    SX_REQUIRE(GetEnvironment("BLACKWALL_HEADLESS").empty());
    SX_REQUIRE(GetEnvironment("BLACKWALL_IN_PROCESS").empty());
    SX_REQUIRE(GetEnvironment("BLACKWALL_IMPORT_ROUTING").empty());
    SX_REQUIRE(GetEnvironment("BLACKWALL_TLS_SLOT0_REDIRECT").empty());
}

// Issue #563 (review N1): a second boot in the same process must resolve from
// its own explicit overrides and the interactive default, not from what the
// first boot published to the process environment.
void TestSecondBootResolvesFresh() {
    ClearModeEnvironment();
    const std::filesystem::path package_dir =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "packages" / "default_boot_probe";

    blackwall::EmulatorConfig first_config;
    first_config.import_routing = false;
    first_config.tls_slot0_redirect = false;
    first_config.headless = true;
    blackwall::Emulator first(first_config);
    SX_REQUIRE(first.BootPackage(package_dir.string()).ok());
    SX_REQUIRE(first.LastBootMode().headless);
    SX_REQUIRE(first.LastBootMode().in_process);
    SX_REQUIRE(!first.LastBootMode().import_routing);
    SX_REQUIRE(!first.LastBootMode().tls_slot0_redirect);
    SX_REQUIRE(first.LastBootTlsSlot0SitesPatched() == 0);

    blackwall::EmulatorConfig second_config;
    blackwall::Emulator second(second_config);
    const blackwall::Status second_status = second.BootPackage(package_dir.string());
    if (!second_status.ok()) {
        std::fprintf(stderr, "[test_boot_mode_defaults] second boot failed: %s\n",
                     second_status.message.c_str());
    }
    SX_REQUIRE(second_status.ok());
    SX_REQUIRE(!second.LastBootMode().headless);
    SX_REQUIRE(second.LastBootMode().in_process);
    SX_REQUIRE(second.LastBootMode().import_routing);
    SX_REQUIRE(second.LastBootMode().tls_slot0_redirect);
    SX_REQUIRE(second.LastBootTlsSlot0SitesPatched() > 0);
    SX_REQUIRE(second.LastBootRoutingSummary().replacement > 0);
    SX_REQUIRE(second.LastBootRoutingSummary().logged_stub == 0);

    SX_REQUIRE(GetEnvironment("BLACKWALL_HEADLESS").empty());
    SX_REQUIRE(GetEnvironment("BLACKWALL_IN_PROCESS").empty());
    SX_REQUIRE(GetEnvironment("BLACKWALL_IMPORT_ROUTING").empty());
    SX_REQUIRE(GetEnvironment("BLACKWALL_TLS_SLOT0_REDIRECT").empty());
}
#endif

}  // namespace

int main() {
    TestModesAndDefaults();
    TestProfileKeysAndPrecedence();
#if defined(_WIN32)
    TestDefaultInteractiveBoot();
    TestSecondBootResolvesFresh();
#endif
    std::printf("[test_boot_mode_defaults] PASSED\n");
    return 0;
}
