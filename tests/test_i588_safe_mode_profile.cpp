// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #588: the runner safe-mode switch and the versioned title profile
// validation. Covers the documented safe-mode set (the drift check reads the
// switch rows of docs/ENV_SWITCHES.md), the resolve precedence, the published
// environment, the versioned profile validation and precedence with explicit
// CLI flags, and a synthetic boot with safe mode on that still reaches present.

#include "sx_check.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

#include "blackwall/core/config.h"
#include "blackwall/runtime/boot_report.h"
#include "blackwall/runtime/emulator.h"
#include "blackwall/runtime/safe_mode.h"
#include "blackwall/runtime/title_profile.h"

namespace {

std::string Trim(std::string_view text) {
    size_t start = 0;
    while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start]))) ++start;
    size_t end = text.size();
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return std::string(text.substr(start, end - start));
}

std::string ReadText(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

void WriteText(const std::string& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    SX_REQUIRE(out.is_open());
    out << content;
    SX_REQUIRE(out.good());
}

// The runner switch table: lines between "## Runner switches" and "## Test and
// synthetic-title switches" that start with "| `BLACKWALL_".
std::vector<std::string> ParseRunnerSwitchRows(const std::string& doc) {
    const size_t runner_at = doc.find("## Runner switches");
    const size_t test_at = doc.find("## Test and synthetic-title switches");
    SX_REQUIRE(runner_at != std::string::npos);
    SX_REQUIRE(test_at != std::string::npos && test_at > runner_at);
    const std::string section = doc.substr(runner_at, test_at - runner_at);
    std::vector<std::string> names;
    size_t pos = 0;
    while (pos < section.size()) {
        const size_t nl = section.find('\n', pos);
        const std::string line =
            (nl == std::string::npos) ? section.substr(pos) : section.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? section.size() : nl + 1;
        const std::string trimmed = Trim(line);
        const std::string prefix = "| `BLACKWALL_";
        if (trimmed.rfind(prefix, 0) != 0) continue;
        const size_t close = trimmed.find('`', 3);
        SX_REQUIRE(close != std::string::npos);
        names.push_back(trimmed.substr(3, close - 3));
    }
    return names;
}

// The documented safe-mode set: the bullets of the "## Safe-mode set" section,
// up to the next level-two heading.
std::vector<std::string> ParseSafeModeSetDoc(const std::string& doc) {
    const size_t section_at = doc.find("## Safe-mode set");
    SX_REQUIRE(section_at != std::string::npos);
    const size_t next = doc.find("\n## ", section_at + 1);
    const std::string section =
        (next == std::string::npos) ? doc.substr(section_at) : doc.substr(section_at, next - section_at);
    std::vector<std::string> names;
    size_t pos = 0;
    while (pos < section.size()) {
        const size_t nl = section.find('\n', pos);
        const std::string line =
            (nl == std::string::npos) ? section.substr(pos) : section.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? section.size() : nl + 1;
        const std::string trimmed = Trim(line);
        const std::string prefix = "- `BLACKWALL_";
        if (trimmed.rfind(prefix, 0) != 0) continue;
        const size_t close = trimmed.find('`', 3);
        SX_REQUIRE(close != std::string::npos);
        names.push_back(trimmed.substr(3, close - 3));
    }
    return names;
}

std::string EnvSwitchDocPath() {
    return (std::filesystem::path(BLACKWALL_SOURCE_DIR) / "docs" / "ENV_SWITCHES.md").string();
}

// The drift check itself: same size, same order, same names. Kept separate so
// the mutation assertions below run the real comparison instead of comparing
// two copies of the documented list.
bool SafeModeSetMatches(const std::vector<std::string>& documented,
                        const std::vector<const char*>& implemented) {
    if (documented.size() != implemented.size()) return false;
    for (size_t i = 0; i < implemented.size(); ++i) {
        if (documented[i] != implemented[i]) {
            std::fprintf(stderr, "[test_i588] safe-mode drift at %zu: doc=%s code=%s\n", i,
                         documented[i].c_str(), implemented[i]);
            return false;
        }
    }
    return true;
}

void TestSafeModeSetMatchesDocumentation() {
    const std::string doc = ReadText(EnvSwitchDocPath());
    SX_REQUIRE(!doc.empty());

    const std::vector<std::string> rows = ParseRunnerSwitchRows(doc);
    SX_REQUIRE(!rows.empty());
    const std::vector<std::string> documented = ParseSafeModeSetDoc(doc);

    const std::vector<const char*>& implemented = blackwall::SafeModeDisabledSwitches();
    SX_REQUIRE(!implemented.empty());
    // Same size, same order, same names.
    SX_REQUIRE(SafeModeSetMatches(documented, implemented));

    // Issue #861: the two class B switches a title profile can arm are named
    // entries of the set, so a profile cannot keep either one on under safe
    // mode.
    auto in_set = [&implemented](const char* name) {
        for (const char* entry : implemented) {
            if (std::string(entry) == name) return true;
        }
        return false;
    };
    SX_REQUIRE(in_set("BLACKWALL_D3D12X_EXTENDED_SLOTS"));
    SX_REQUIRE(in_set("BLACKWALL_GPU_STATE_SHADOW"));

    // No duplicate entry, every entry is a documented runner switch row, and
    // the safe-mode switch itself is a row and not one of its own disabled set.
    bool saw_safe_mode_row = false;
    for (const char* name : implemented) {
        SX_REQUIRE(std::string(name) != blackwall::kSafeModeEnvSwitchName);
        bool found = false;
        for (const std::string& row : rows) {
            if (row == name) { found = true; break; }
        }
        if (!found) {
            std::fprintf(stderr, "[test_i588] safe-mode switch is not a documented row: %s\n", name);
        }
        SX_REQUIRE(found);
        size_t occurrences = 0;
        for (const char* other : implemented) {
            if (std::string(other) == name) ++occurrences;
        }
        SX_REQUIRE(occurrences == 1);
    }
    for (const std::string& row : rows) {
        if (row == blackwall::kSafeModeEnvSwitchName) saw_safe_mode_row = true;
    }
    SX_REQUIRE(saw_safe_mode_row);

    // Mutation: re-run the drift check over a set with one name removed and a
    // set with one name renamed; both must fail the check.
    std::vector<std::string> drifted = documented;
    drifted.pop_back();
    SX_REQUIRE(!SafeModeSetMatches(drifted, implemented));
    drifted = documented;
    drifted[0] = "BLACKWALL_NOT_A_REAL_SWITCH";
    SX_REQUIRE(!SafeModeSetMatches(drifted, implemented));
}

#if defined(_WIN32)
const char* kSafeModeNames[] = {"BLACKWALL_SAFE_MODE", "BLACKWALL_CONSOLE_RESERVATION",
                                "BLACKWALL_SHADOW_BUFFERS", "BLACKWALL_TEXTURE_DETILE",
                                "BLACKWALL_UAV_WRITEBACK", "BLACKWALL_GPU_UPLOAD",
                                "BLACKWALL_PSO_BLOB_CACHE",
                                "BLACKWALL_ROOT_BINDING_PROMOTION",
                                "BLACKWALL_D3D12X_TRANSLATE",
                                "BLACKWALL_D3D12X_EXTENDED_SLOTS",
                                "BLACKWALL_GPU_STATE_SHADOW"};

void ClearEnvironment() {
    for (const char* name : kSafeModeNames) {
        SetEnvironmentVariableA(name, nullptr);
        _putenv_s(name, "");
    }
}

void SetEnvironment(const char* name, const char* value) {
    SetEnvironmentVariableA(name, value);
    _putenv_s(name, value);
}

std::string GetEnvironment(const char* name) {
    char buffer[64] = {};
    const unsigned long size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size == 0 || size >= sizeof(buffer) ? std::string() : std::string(buffer);
}
#else
void ClearEnvironment() {}
void SetEnvironment(const char*, const char*) {}
std::string GetEnvironment(const char*) { return {}; }
#endif

void TestResolveAndPublish() {
    ClearEnvironment();
    SX_REQUIRE(!blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, blackwall::TitleProfile{}));

    // Profile key turns it on when environment and explicit override are silent.
    blackwall::TitleProfile profile;
    profile.safe_mode = true;
    SX_REQUIRE(blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, profile));

    // Environment beats the profile.
    SetEnvironment("BLACKWALL_SAFE_MODE", "0");
    SX_REQUIRE(!blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, profile));
    SetEnvironment("BLACKWALL_SAFE_MODE", "YES");
    SX_REQUIRE(blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, profile));

    // Explicit CLI override beats both.
    blackwall::EmulatorConfig cli_off;
    cli_off.safe_mode = false;
    SX_REQUIRE(!blackwall::ResolveSafeMode(cli_off, profile));
    blackwall::EmulatorConfig cli_on;
    cli_on.safe_mode = true;
    SetEnvironment("BLACKWALL_SAFE_MODE", "off");
    SX_REQUIRE(blackwall::ResolveSafeMode(cli_on, profile));

    // Accepted spellings and the fall-through on an unrecognised value.
    ClearEnvironment();
    for (const char* on : {"1", "true", "on", "yes", "TRUE", "Yes"}) {
        SetEnvironment("BLACKWALL_SAFE_MODE", on);
        SX_REQUIRE(blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, blackwall::TitleProfile{}));
    }
    for (const char* off : {"0", "false", "off", "no", "OFF", "No"}) {
        SetEnvironment("BLACKWALL_SAFE_MODE", off);
        SX_REQUIRE(!blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, profile));
    }
    SetEnvironment("BLACKWALL_SAFE_MODE", "maybe");
    SX_REQUIRE(blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, profile));
    SX_REQUIRE(!blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, blackwall::TitleProfile{}));
    SetEnvironment("BLACKWALL_SAFE_MODE", "");
    SX_REQUIRE(blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, profile));

    // Publishing safe mode on writes 0 to every switch in the set, even one
    // that was inherited as 1, and writes the state variable as 1.
    ClearEnvironment();
    SetEnvironment("BLACKWALL_SHADOW_BUFFERS", "1");
    SetEnvironment("BLACKWALL_D3D12X_TRANSLATE", "1");
    blackwall::PublishSafeModeEnvironment(true);
    SX_REQUIRE(GetEnvironment("BLACKWALL_SAFE_MODE") == "1");
    for (const char* name : blackwall::SafeModeDisabledSwitches()) {
        if (GetEnvironment(name) != "0") {
            std::fprintf(stderr, "[test_i588] switch not cleared: %s=%s\n", name,
                         GetEnvironment(name).c_str());
        }
        SX_REQUIRE(GetEnvironment(name) == "0");
    }

    // Publishing safe mode off writes the state variable as 0 and touches no
    // mechanism switch.
    ClearEnvironment();
    SetEnvironment("BLACKWALL_SHADOW_BUFFERS", "1");
    blackwall::PublishSafeModeEnvironment(false);
    SX_REQUIRE(GetEnvironment("BLACKWALL_SAFE_MODE") == "0");
    SX_REQUIRE(GetEnvironment("BLACKWALL_SHADOW_BUFFERS") == "1");
    ClearEnvironment();
}

#if defined(_WIN32)

std::string TempPath(const char* name) {
    return (std::filesystem::temp_directory_path() / name).string();
}

std::string PackagePath(const char* name) {
    return (std::filesystem::path(BLACKWALL_BINARY_DIR) / "packages" / name).string();
}

std::string RunnerExe() {
    return (std::filesystem::path(BLACKWALL_BINARY_DIR) / "blackwall.exe").string();
}

struct ProcessResult {
    bool started = false;
    unsigned long exit_code = 1;
    std::string output;
};

ProcessResult RunProcess(const std::string& exe, const std::vector<std::string>& args,
                         const std::string& log_path) {
    ProcessResult result;
    std::string command = "\"" + exe + "\"";
    for (const std::string& arg : args) {
        command += " \"" + arg + "\"";
    }
    SECURITY_ATTRIBUTES inheritable = {};
    inheritable.nLength = sizeof(inheritable);
    inheritable.bInheritHandle = TRUE;
    HANDLE log = CreateFileA(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &inheritable, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    SX_REQUIRE(log != INVALID_HANDLE_VALUE);
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = log;
    si.hStdError = log;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi = {};
    const BOOL created = CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE, 0,
                                        nullptr, nullptr, &si, &pi);
    CloseHandle(log);
    if (created) {
        result.started = true;
        WaitForSingleObject(pi.hProcess, 180000);
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        result.exit_code = static_cast<unsigned long>(exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    result.output = ReadText(log_path);
    return result;
}

// Issue #750: a title profile key that arms a class B switch in the safe-mode
// disabled set is overridden when safe mode is on. The call order is the one
// Emulator::BootPackage uses: PublishProfileEnvironment first, then
// ResolveSafeMode and PublishSafeModeEnvironment.
void TestProfileClassBKeysYieldToSafeMode() {
    const std::string profile_path = TempPath("blackwall_i750_classb_profile.json");
    // The class B switches outnumber kSafeModeNames, so clear every one of them
    // before each phase; a value left by an earlier test would win over the
    // profile publication and hide a broken override.
    auto clear_class_b = []() {
        for (const blackwall::ClassBProfileKey& key : blackwall::ClassBProfileKeys()) {
            SetEnvironmentVariableA(key.env_switch, nullptr);
            _putenv_s(key.env_switch, "");
        }
    };

    // Safe mode on: the profile arms the switches as 1, then safe mode writes
    // 0 to every switch in its disabled set.
    ClearEnvironment();
    clear_class_b();
    WriteText(profile_path, R"({"version": 1, "safe_mode": true,
  "d3d12x_extended_slots": true, "d3d12x_format_parity": true,
  "d3d12x_translate": true, "descriptor_mirror": true,
  "gpu_state_shadow": true, "pso_evict": true,
  "shader_heap_ceiling": true, "spill_arena": true,
  "split_submissions": true, "thread_placement": true,
  "vram_slabs": true, "xmem_open_heap": true})");
    blackwall::TitleProfile safe_profile;
    SX_REQUIRE(blackwall::LoadTitleProfile(profile_path, safe_profile).ok());
    blackwall::PublishProfileEnvironment(safe_profile);
    SX_REQUIRE(GetEnvironment("BLACKWALL_D3D12X_TRANSLATE") == "1");
    SX_REQUIRE(GetEnvironment("BLACKWALL_DESCRIPTOR_MIRROR") == "1");
    SX_REQUIRE(GetEnvironment("BLACKWALL_SHADER_HEAP_CEILING") == "1");
    SX_REQUIRE(GetEnvironment("BLACKWALL_VRAM_SLABS") == "1");
    // Issue #861: the profile arms both newer switches first, so the 0 below is
    // the safe-mode override and not an absent value.
    SX_REQUIRE(GetEnvironment("BLACKWALL_D3D12X_EXTENDED_SLOTS") == "1");
    SX_REQUIRE(GetEnvironment("BLACKWALL_GPU_STATE_SHADOW") == "1");
    const bool safe_mode = blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, safe_profile);
    SX_REQUIRE(safe_mode);
    blackwall::PublishSafeModeEnvironment(safe_mode);
    for (const char* name : blackwall::SafeModeDisabledSwitches()) {
        if (GetEnvironment(name) != "0") {
            std::fprintf(stderr, "[test_i588] profile-armed switch not overridden: %s=%s\n",
                         name, GetEnvironment(name).c_str());
        }
        SX_REQUIRE(GetEnvironment(name) == "0");
    }
    // Issue #861: safe mode with a profile enabling each of the two newer
    // class B switches publishes the disabled value for them.
    SX_REQUIRE(GetEnvironment("BLACKWALL_D3D12X_EXTENDED_SLOTS") == "0");
    SX_REQUIRE(GetEnvironment("BLACKWALL_GPU_STATE_SHADOW") == "0");
    // A class B key outside the safe-mode set keeps the value the profile gave it.
    SX_REQUIRE(GetEnvironment("BLACKWALL_PSO_EVICT") == "1");
    SX_REQUIRE(GetEnvironment("BLACKWALL_THREAD_PLACEMENT") == "1");

    // Control: safe mode off writes only the state variable, so the profile
    // arming stands.
    ClearEnvironment();
    clear_class_b();
    WriteText(profile_path, R"({"version": 1, "safe_mode": false,
  "d3d12x_translate": true, "descriptor_mirror": true})");
    blackwall::TitleProfile plain_profile;
    SX_REQUIRE(blackwall::LoadTitleProfile(profile_path, plain_profile).ok());
    blackwall::PublishProfileEnvironment(plain_profile);
    SX_REQUIRE(!blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, plain_profile));
    blackwall::PublishSafeModeEnvironment(false);
    SX_REQUIRE(GetEnvironment("BLACKWALL_D3D12X_TRANSLATE") == "1");
    SX_REQUIRE(GetEnvironment("BLACKWALL_DESCRIPTOR_MIRROR") == "1");

    std::remove(profile_path.c_str());
    ClearEnvironment();
}

void TestSyntheticBootReachesPresentWithSafeModeOn() {
    // In-process: safe mode on still boots the synthetic probe to a present.
    ClearEnvironment();
    const std::string report_path = TempPath("blackwall_i588_inproc_report.json");
    std::remove(report_path.c_str());
    blackwall::EmulatorConfig config;
    config.safe_mode = true;
    config.headless = true;
    config.prefer_warp = true;
    config.report_path = report_path;
    blackwall::Emulator emulator(config);
    const blackwall::Status status = emulator.BootPackage(PackagePath("default_boot_probe"));
    if (!status.ok()) {
        std::fprintf(stderr, "[test_i588] safe-mode boot failed: %s\n", status.message.c_str());
    }
    SX_REQUIRE(status.ok());
    SX_REQUIRE(emulator.LastBootSafeMode());
    SX_REQUIRE(emulator.LastBootReport().frames.presented >= 1);
    SX_REQUIRE(emulator.LastBootReport().exit_class == blackwall::runtime::BootExitClass::Clean);
    // The caller's environment is restored after the boot.
    SX_REQUIRE(GetEnvironment("BLACKWALL_SAFE_MODE").empty());
    SX_REQUIRE(GetEnvironment("BLACKWALL_SHADOW_BUFFERS").empty());
    std::remove(report_path.c_str());

    // Safe mode off by default: the resolved state is off.
    blackwall::EmulatorConfig plain_config;
    plain_config.headless = true;
    plain_config.prefer_warp = true;
    blackwall::Emulator plain(plain_config);
    SX_REQUIRE(plain.BootPackage(PackagePath("default_boot_probe")).ok());
    SX_REQUIRE(!plain.LastBootSafeMode());
}

bool HasTitleImageLineContaining(const std::string& text, const std::string& needle) {
    size_t pos = 0;
    const std::string prefix = "[Blackwall][console] range=title-image";
    while ((pos = text.find(prefix, pos)) != std::string::npos) {
        const size_t end = text.find('\n', pos);
        const std::string line =
            (end == std::string::npos) ? text.substr(pos) : text.substr(pos, end - pos);
        if (line.find(needle) != std::string::npos) return true;
        pos = (end == std::string::npos) ? text.size() : end + 1;
    }
    return false;
}

bool HasReservedTitleImageLine(const std::string& text) {
    return HasTitleImageLineContaining(text, "outcome=reserved");
}

// The entry step reserves the guest title image window at its fixed base with
// VirtualAlloc. A host address-space collision refuses that fixed-base range:
// the entry step logs outcome=refused with this reason and the boot continues,
// as documented. Any other refusal reason is a runner answer, not a host
// collision.
bool HasHostRefusedTitleImageLine(const std::string& text) {
    size_t pos = 0;
    const std::string prefix = "[Blackwall][console] range=title-image";
    while ((pos = text.find(prefix, pos)) != std::string::npos) {
        const size_t end = text.find('\n', pos);
        const std::string line =
            (end == std::string::npos) ? text.substr(pos) : text.substr(pos, end - pos);
        if (line.find("outcome=refused") != std::string::npos &&
            line.find("reason=\"reserve failed\"") != std::string::npos) {
            return true;
        }
        pos = (end == std::string::npos) ? text.size() : end + 1;
    }
    return false;
}

// Runs the built runner and expects the entry step to reserve the title image
// range. Windows randomizes the base of the process heap and the other private
// mappings across a range that covers the guest window, so a rare child starts
// with a mapping already inside the window; the entry step then correctly logs
// the host refusal and the boot continues. Each retry is a fresh process with
// a fresh address layout, so a retry on that host refusal is independent,
// while a missing console line (the entry step skipped the reservation) or any
// other refusal stays a hard failure.
constexpr int kTitleImageReservationAttempts = 8;

ProcessResult RunExpectingReservedTitleImage(const std::vector<std::string>& args,
                                             const std::string& log_path) {
    ProcessResult run;
    for (int attempt = 1; attempt <= kTitleImageReservationAttempts; ++attempt) {
        run = RunProcess(RunnerExe(), args, log_path);
        if (!run.started || run.exit_code != 0) return run;
        if (HasReservedTitleImageLine(run.output)) return run;
        if (!HasHostRefusedTitleImageLine(run.output)) return run;
        std::fprintf(stderr,
                     "[test_i588] title image range refused by the host address layout "
                     "(attempt %d of %d), retrying in a fresh process\n",
                     attempt, kTitleImageReservationAttempts);
    }
    return run;
}

void TestSafeModeConsoleReservationEntry() {
    const std::string log_path = TempPath("blackwall_i588_console.log");
    const std::string package = PackagePath("default_boot_probe");

    // The line parsers agree with the documented line shapes and never match
    // each other's outcome or the summary line.
    const std::string reserved_line =
        "[Blackwall][console] range=title-image base=0x0000000140000000 bytes=134217728 "
        "outcome=reserved purpose=\"guest title image window\"\n";
    const std::string host_refused_line =
        "[Blackwall][console] range=title-image base=0x0000000140000000 bytes=134217728 "
        "outcome=refused reason=\"reserve failed\" purpose=\"guest title image window\"\n";
    const std::string summary_line =
        "[Blackwall][console] reservation reserved=1 refused=1 "
        "ranges=title-image:refused,low4g-cushion:reserved\n";
    SX_REQUIRE(HasReservedTitleImageLine(reserved_line));
    SX_REQUIRE(!HasHostRefusedTitleImageLine(reserved_line));
    SX_REQUIRE(HasHostRefusedTitleImageLine(host_refused_line));
    SX_REQUIRE(!HasReservedTitleImageLine(host_refused_line));
    SX_REQUIRE(!HasReservedTitleImageLine(summary_line));
    SX_REQUIRE(!HasHostRefusedTitleImageLine(summary_line));

    // 1) Inherited BLACKWALL_CONSOLE_RESERVATION=1 with --safe-mode: the entry
    //    step resolves safe mode from the flag and reserves no range.
    ClearEnvironment();
    SetEnvironment("BLACKWALL_CONSOLE_RESERVATION", "1");
    ProcessResult run = RunProcess(RunnerExe(),
                                   {"boot", package, "--headless", "--warp", "--safe-mode"},
                                   log_path);
    SX_REQUIRE(run.started);
    if (run.exit_code != 0) {
        std::fprintf(stderr, "[test_i588] console --safe-mode output:\n%s\n", run.output.c_str());
    }
    SX_REQUIRE(run.exit_code == 0);
    SX_REQUIRE(!Contains(run.output, "[Blackwall][console]"));

    // 2) Inherited BLACKWALL_CONSOLE_RESERVATION=1 with BLACKWALL_SAFE_MODE=1:
    //    the entry step resolves safe mode from the environment and reserves
    //    no range.
    ClearEnvironment();
    SetEnvironment("BLACKWALL_CONSOLE_RESERVATION", "1");
    SetEnvironment("BLACKWALL_SAFE_MODE", "1");
    run = RunProcess(RunnerExe(), {"boot", package, "--headless", "--warp"}, log_path);
    SX_REQUIRE(run.started);
    if (run.exit_code != 0) {
        std::fprintf(stderr, "[test_i588] console env safe-mode output:\n%s\n",
                     run.output.c_str());
    }
    SX_REQUIRE(run.exit_code == 0);
    SX_REQUIRE(!Contains(run.output, "[Blackwall][console]"));

    // 3) --no-safe-mode overrides BLACKWALL_SAFE_MODE=1, so the entry step
    //    reserves the title image range as it does with safe mode off.
    ClearEnvironment();
    SetEnvironment("BLACKWALL_CONSOLE_RESERVATION", "1");
    SetEnvironment("BLACKWALL_SAFE_MODE", "1");
    run = RunExpectingReservedTitleImage(
        {"boot", package, "--headless", "--warp", "--no-safe-mode"}, log_path);
    SX_REQUIRE(run.started);
    if (run.exit_code != 0 || !HasReservedTitleImageLine(run.output)) {
        std::fprintf(stderr, "[test_i588] console --no-safe-mode output:\n%s\n",
                     run.output.c_str());
    }
    SX_REQUIRE(run.exit_code == 0);
    SX_REQUIRE(HasReservedTitleImageLine(run.output));

    // 4) Safe mode off by default: the entry step reserves the title image
    //    range when the inherited switch is on.
    ClearEnvironment();
    SetEnvironment("BLACKWALL_CONSOLE_RESERVATION", "1");
    run = RunExpectingReservedTitleImage({"boot", package, "--headless", "--warp"}, log_path);
    SX_REQUIRE(run.started);
    if (run.exit_code != 0 || !HasReservedTitleImageLine(run.output)) {
        std::fprintf(stderr, "[test_i588] console safe-mode-off output:\n%s\n",
                     run.output.c_str());
    }
    SX_REQUIRE(run.exit_code == 0);
    SX_REQUIRE(HasReservedTitleImageLine(run.output));

    std::remove(log_path.c_str());
    ClearEnvironment();
}

void TestExplicitCliFlagsAndProfilePrecedence() {
    const std::string log_path = TempPath("blackwall_i588_cli.log");
    const std::string report_path = TempPath("blackwall_i588_cli_report.json");
    const std::string profile_path = TempPath("blackwall_i588_profile.json");
    const std::string package = PackagePath("default_boot_probe");

    // 1) Explicit --safe-mode beats an environment value of 0 and a profile
    //    value of false: the run boots to a present with safe mode on.
    ClearEnvironment();
    WriteText(profile_path, R"({"version": 1, "safe_mode": false})");
    SetEnvironment("BLACKWALL_SAFE_MODE", "0");
    std::remove(report_path.c_str());
    ProcessResult run = RunProcess(RunnerExe(),
                                   {"boot", package, "--headless", "--warp", "--safe-mode",
                                    "--profile", profile_path, "--report", report_path},
                                   log_path);
    SX_REQUIRE(run.started);
    if (run.exit_code != 0) {
        std::fprintf(stderr, "[test_i588] --safe-mode run output:\n%s\n", run.output.c_str());
    }
    SX_REQUIRE(run.exit_code == 0);
    SX_REQUIRE(Contains(run.output, "[Blackwall][safe-mode] on"));
    {
        blackwall::runtime::BootReport report;
        std::string error;
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(ReadText(report_path), &report, &error));
        SX_REQUIRE(report.frames.presented >= 1);
        SX_REQUIRE(report.exit_class == blackwall::runtime::BootExitClass::Clean);
    }
    std::remove(report_path.c_str());

    // 2) Explicit --no-safe-mode beats an environment value of 1 and a profile
    //    value of true.
    ClearEnvironment();
    WriteText(profile_path, R"({"version": 1, "safe_mode": true})");
    SetEnvironment("BLACKWALL_SAFE_MODE", "1");
    run = RunProcess(RunnerExe(),
                     {"boot", package, "--headless", "--warp", "--no-safe-mode", "--profile",
                      profile_path},
                     log_path);
    SX_REQUIRE(run.started);
    SX_REQUIRE(run.exit_code == 0);
    SX_REQUIRE(!Contains(run.output, "[Blackwall][safe-mode] on"));

    // 3) The profile key alone turns safe mode on (no flag, no environment).
    ClearEnvironment();
    WriteText(profile_path, R"({"version": 1, "safe_mode": true})");
    run = RunProcess(RunnerExe(),
                     {"boot", package, "--headless", "--warp", "--profile", profile_path},
                     log_path);
    SX_REQUIRE(run.started);
    SX_REQUIRE(run.exit_code == 0);
    SX_REQUIRE(Contains(run.output, "[Blackwall][safe-mode] on"));

    // 4) The environment alone turns safe mode on.
    ClearEnvironment();
    std::remove(profile_path.c_str());
    SetEnvironment("BLACKWALL_SAFE_MODE", "on");
    run = RunProcess(RunnerExe(), {"boot", package, "--headless", "--warp"}, log_path);
    SX_REQUIRE(run.started);
    SX_REQUIRE(run.exit_code == 0);
    SX_REQUIRE(Contains(run.output, "[Blackwall][safe-mode] on"));

    // 5) An unknown profile version is refused with a clear error and the boot
    //    does not start.
    ClearEnvironment();
    WriteText(profile_path, R"({"version": 2, "safe_mode": true})");
    run = RunProcess(RunnerExe(),
                     {"boot", package, "--headless", "--warp", "--profile", profile_path},
                     log_path);
    SX_REQUIRE(run.started);
    SX_REQUIRE(run.exit_code == 1);
    SX_REQUIRE(Contains(run.output, "title profile rejected"));
    SX_REQUIRE(Contains(run.output, "unsupported title profile version 2"));
    SX_REQUIRE(!Contains(run.output, "Guest exited cleanly"));

    // 6) An unknown profile key is refused with the key named.
    WriteText(profile_path, R"({"version": 1, "no_such_knob": true})");
    run = RunProcess(RunnerExe(),
                     {"boot", package, "--headless", "--warp", "--profile", profile_path},
                     log_path);
    SX_REQUIRE(run.started);
    SX_REQUIRE(run.exit_code == 1);
    SX_REQUIRE(Contains(run.output, "title profile rejected"));
    SX_REQUIRE(Contains(run.output, "unknown title profile key 'no_such_knob'"));
    SX_REQUIRE(!Contains(run.output, "Guest exited cleanly"));

    // 7) A legacy unversioned profile (schema version 0) is still accepted.
    WriteText(profile_path, R"({"safe_mode": true})");
    run = RunProcess(RunnerExe(),
                     {"boot", package, "--headless", "--warp", "--profile", profile_path},
                     log_path);
    SX_REQUIRE(run.started);
    SX_REQUIRE(run.exit_code == 0);
    SX_REQUIRE(Contains(run.output, "[Blackwall][safe-mode] on"));

    std::remove(profile_path.c_str());
    std::remove(log_path.c_str());
    ClearEnvironment();
}

#endif  // _WIN32

}  // namespace

int main() {
    TestSafeModeSetMatchesDocumentation();
    TestResolveAndPublish();
#if defined(_WIN32)
    TestProfileClassBKeysYieldToSafeMode();
    TestSyntheticBootReachesPresentWithSafeModeOn();
    TestSafeModeConsoleReservationEntry();
    TestExplicitCliFlagsAndProfilePrecedence();
#endif
    std::printf("[test_i588_safe_mode_profile] PASSED\n");
    return 0;
}
