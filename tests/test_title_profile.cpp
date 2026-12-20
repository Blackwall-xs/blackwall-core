// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M141: per-title runtime profile loading. Covers profile parsing, the
// precedence order (CLI/env > profile > default) and missing/malformed
// profile handling. blackwall-core carries no bundled game profiles: this
// test ships none and checks none by name.

#include "sx_check.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "blackwall/runtime/title_profile.h"

namespace {

std::string TempProfilePath(std::string_view title_id) {
    return std::filesystem::temp_directory_path().string() + "\\blackwall_profile_test_" +
           std::string(title_id) + ".json";
}

void WriteProfile(std::string_view path, std::string_view content) {
    std::FILE* file = std::fopen(std::string(path).c_str(), "wb");
    SX_REQUIRE(file != nullptr);
    std::fwrite(content.data(), 1, content.size(), file);
    std::fclose(file);
}

void RemoveProfile(std::string_view path) {
    std::remove(std::string(path).c_str());
}

// Issue #750: environment helpers for the class B switch publication tests.
void SetEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
    SetEnvironmentVariableA(name, value);
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

void UnsetEnvVar(const char* name) {
#if defined(_WIN32)
    SetEnvironmentVariableA(name, nullptr);
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

std::string ReadEnvVar(const char* name) {
#if defined(_WIN32)
    char buffer[64] = {};
    const unsigned long size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size == 0 || size >= sizeof(buffer) ? std::string() : std::string(buffer);
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
#endif
}

// Issue #860: the checked-in title profile examples.
std::string FixturePath(const char* name) {
    return (std::filesystem::path(BLACKWALL_SOURCE_DIR) / "tests" / "fixtures" /
            "title-profile" / name)
        .string();
}

int CountNewlines(const std::string& text) {
    int lines = 0;
    for (const char c : text) {
        if (c == '\n') ++lines;
    }
    return lines;
}

// Issue #860: drives the CLI handler in process with an argv whose argv[0] is
// the `profile` command word, the way main passes it.
struct CliResult {
    int code = -1;
    std::string out;
    std::string err;
};

CliResult RunProfileCli(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.reserve(args.size());
    // RunProfileValidateCli only reads argv; the const_cast mirrors main's argv.
    for (const std::string& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    CliResult result;
    result.code = blackwall::RunProfileValidateCli(static_cast<int>(argv.size()), argv.data(),
                                                  &result.out, &result.err);
    return result;
}

#if defined(_WIN32)
struct RunnerRun {
    bool started = false;
    unsigned long exit_code = 1;
    std::string output;
};

// Issue #860: runs the built runner with the arguments given and returns its
// exit code and combined stdout/stderr. The verb never boots, so the child is
// expected to finish at once.
RunnerRun RunRunner(const std::vector<std::string>& args) {
    RunnerRun result;
    const std::string exe =
        (std::filesystem::path(BLACKWALL_BINARY_DIR) / "blackwall.exe").string();
    const std::string log_path = TempProfilePath("RUNNERLOG860.log");
    std::string command = "\"" + exe + "\"";
    for (const std::string& arg : args) command += " \"" + arg + "\"";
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
        if (WaitForSingleObject(pi.hProcess, 180000) == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
        }
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        result.exit_code = static_cast<unsigned long>(exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    std::ifstream log_file(log_path, std::ios::binary);
    if (log_file.good()) {
        result.output.assign(std::istreambuf_iterator<char>(log_file),
                             std::istreambuf_iterator<char>());
    }
    std::remove(log_path.c_str());
    return result;
}

void TestProfileValidateThroughRunner() {
    const std::string v1_path = FixturePath("valid-v1.json");
    const std::string v0_path = FixturePath("legacy-v0.json");

    // Valid v1 and legacy v0 examples exit 0 with one result line and no boot.
    struct ValidCase {
        std::string path;
        const char* version_text;
    };
    const ValidCase valid_cases[] = {{v1_path, "version=1"}, {v0_path, "version=0"}};
    for (const ValidCase& valid : valid_cases) {
        const RunnerRun ok = RunRunner({"profile", "validate", valid.path});
        SX_REQUIRE(ok.started);
        if (ok.exit_code != 0) {
            std::fprintf(stderr, "[test_title_profile] validate output:\n%s\n", ok.output.c_str());
        }
        SX_REQUIRE(ok.exit_code == 0);
        SX_REQUIRE(CountNewlines(ok.output) == 1);
        SX_REQUIRE(ok.output.find("[profile] valid:") != std::string::npos);
        SX_REQUIRE(ok.output.find("schema=blackwall.title-profile/1") != std::string::npos);
        SX_REQUIRE(ok.output.find(valid.version_text) != std::string::npos);
        // Nothing of a boot: no runner log line, no guest exit, no package read.
        SX_REQUIRE(ok.output.find("[Blackwall]") == std::string::npos);
        SX_REQUIRE(ok.output.find("Guest exited") == std::string::npos);
        SX_REQUIRE(ok.output.find("[boot]") == std::string::npos);
    }

    // Each refusal exits 1 with the named parser reason and no boot line.
    struct Refusal {
        const char* name;
        const char* body;
        const char* reason;
    };
    const Refusal refusals[] = {
        {"RUNUNKNOWN860", "{\"version\": 1, \"unknown_future_knob\": true}",
         "unknown title profile key 'unknown_future_knob'"},
        {"RUNVERSION860", "{\"version\": 2}", "unsupported title profile version 2"},
        {"RUNDUP860", "{\"version\": 1, \"hdr10\": true, \"hdr10\": false}",
         "duplicate title profile key 'hdr10'"},
        {"RUNWRONG860", "{\"version\": 1, \"safe_mode\": \"maybe\"}",
         "invalid title profile value for key 'safe_mode'"},
    };
    for (const Refusal& refusal : refusals) {
        const std::string path = TempProfilePath(refusal.name);
        WriteProfile(path, refusal.body);
        const RunnerRun refused = RunRunner({"profile", "validate", path});
        SX_REQUIRE(refused.started);
        SX_REQUIRE(refused.exit_code == 1);
        SX_REQUIRE(CountNewlines(refused.output) == 1);
        SX_REQUIRE(refused.output.find("[profile] refused:") != std::string::npos);
        SX_REQUIRE(refused.output.find(refusal.reason) != std::string::npos);
        SX_REQUIRE(refused.output.find("[Blackwall]") == std::string::npos);
        RemoveProfile(path);
    }

    // A missing file is refused, never reported valid.
    const std::string absent = TempProfilePath("RUNMISSING860");
    RemoveProfile(absent);
    const RunnerRun missing = RunRunner({"profile", "validate", absent});
    SX_REQUIRE(missing.started);
    SX_REQUIRE(missing.exit_code == 1);
    SX_REQUIRE(missing.output.find("cannot read title profile file") != std::string::npos);

    // Usage errors exit 2 with the usage line.
    const std::vector<std::vector<std::string>> usage_cases = {
        {"profile"},
        {"profile", "bogus", v1_path},
        {"profile", "validate"},
        {"profile", "validate", v1_path, "extra"},
    };
    for (const std::vector<std::string>& args : usage_cases) {
        const RunnerRun usage = RunRunner(args);
        SX_REQUIRE(usage.started);
        SX_REQUIRE(usage.exit_code == 2);
        SX_REQUIRE(CountNewlines(usage.output) == 1);
        SX_REQUIRE(usage.output.find("[profile] usage: blackwall profile validate") !=
                   std::string::npos);
    }
}
#endif

}  // namespace

int main() {
    // --- Parsing: all fields ---
    {
        const std::string path = TempProfilePath("PARSEALL");
        WriteProfile(path, R"({
  "prefer_warp": true,
  "gpu_backend": "vulkan",
  "shader_override_dir": "C:/overrides",
  "skip_bink": false,
  "frame_rate": 60,
  "hdr10": true,
  "present_vsync": false,
  "guest_cpu_topology": "8c16t",
  "in_process": false,
  "import_routing": false,
  "tls_slot0_redirect": false,
  "headless": true
})");

        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(profile.prefer_warp.has_value() && *profile.prefer_warp == true);
        SX_REQUIRE(profile.gpu_backend.has_value() && *profile.gpu_backend == "vulkan");
        SX_REQUIRE(profile.shader_override_dir.has_value() &&
                   *profile.shader_override_dir == "C:/overrides");
        SX_REQUIRE(profile.skip_bink.has_value() && *profile.skip_bink == false);
        SX_REQUIRE(profile.frame_rate.has_value() && *profile.frame_rate == 60);
        SX_REQUIRE(profile.hdr10.has_value() && *profile.hdr10 == true);
        SX_REQUIRE(profile.present_vsync.has_value() && *profile.present_vsync == false);
        SX_REQUIRE(profile.guest_cpu_topology.has_value() && *profile.guest_cpu_topology == "8c16t");
        SX_REQUIRE(profile.in_process.has_value() && *profile.in_process == false);
        SX_REQUIRE(profile.import_routing.has_value() && *profile.import_routing == false);
        SX_REQUIRE(profile.tls_slot0_redirect.has_value() && *profile.tls_slot0_redirect == false);
        SX_REQUIRE(profile.headless.has_value() && *profile.headless == true);
        RemoveProfile(path);
    }

    // --- Parsing: empty object accepted as legacy schema 0 ---
    {
        const std::string path = TempProfilePath("EMPTY");
        WriteProfile(path, "{}");

        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(profile.schema_version == blackwall::kTitleProfileMinVersion);
        SX_REQUIRE(!profile.prefer_warp.has_value());
        RemoveProfile(path);
    }

    // --- Issue #588: unknown keys are refused with the key named ---
    {
        const std::string path = TempProfilePath("UNKNOWNKEY");
        WriteProfile(path, "{\"unknown_future_knob\": 1, \"another\": \"x\"}");
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("unknown title profile key 'unknown_future_knob'") !=
                   std::string::npos);
        RemoveProfile(path);
    }

    // --- Issue #588: versioned schema validation ---
    {
        const std::string path = TempProfilePath("VERSION");
        WriteProfile(path, "{\"version\": 1, \"safe_mode\": true}");
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(profile.schema_version == blackwall::kTitleProfileVersion);
        SX_REQUIRE(profile.safe_mode.has_value() && *profile.safe_mode == true);

        // Version 0 (explicit legacy) accepted and read under the same key set.
        WriteProfile(path, "{\"version\": 0, \"safe_mode\": false}");
        blackwall::TitleProfile legacy;
        st = blackwall::LoadTitleProfile(path, legacy);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(legacy.schema_version == blackwall::kTitleProfileMinVersion);
        SX_REQUIRE(legacy.safe_mode.has_value() && *legacy.safe_mode == false);

        // Unknown version refused with the version and the accepted range named.
        WriteProfile(path, "{\"version\": 2}");
        blackwall::TitleProfile future;
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("unsupported title profile version 2") != std::string::npos);
        SX_REQUIRE(st.message.find("supported: 0 to 1") != std::string::npos);

        // A negative version is refused too.
        WriteProfile(path, "{\"version\": -1}");
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("unsupported title profile version -1") != std::string::npos);

        // A non-numeric version is refused as malformed.
        WriteProfile(path, "{\"version\": \"1\"}");
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("title profile version must be a JSON number") !=
                   std::string::npos);

        // Duplicate keys and a duplicate version are refused.
        WriteProfile(path, "{\"version\": 1, \"hdr10\": true, \"hdr10\": false}");
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("duplicate title profile key 'hdr10'") != std::string::npos);
        WriteProfile(path, "{\"version\": 1, \"version\": 1}");
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("duplicate title profile key 'version'") != std::string::npos);

        // A bad value for an accepted key is still refused.
        WriteProfile(path, "{\"version\": 1, \"safe_mode\": \"maybe\"}");
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("invalid title profile value for key 'safe_mode'") !=
                   std::string::npos);
        RemoveProfile(path);
    }

    // --- Parsing: missing file is not an error ---
    {
        const std::string path = TempProfilePath("DOESNOTEXIST");
        RemoveProfile(path);
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(!profile.prefer_warp.has_value());
    }

    // --- Parsing: malformed JSON ---
    {
        const std::string path = TempProfilePath("MALFORMED");
        WriteProfile(path, "{not json");
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        RemoveProfile(path);
    }

    // --- Parsing: non-object JSON is an error ---
    {
        const std::string path = TempProfilePath("ARRAY");
        WriteProfile(path, "[1, 2, 3]");
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        RemoveProfile(path);
    }

    // --- Precedence: profile field is not published when env already set ---
    {
        const std::string path = TempProfilePath("PRECEDENCE");
        WriteProfile(path, "{\"prefer_warp\": true, \"skip_bink\": false}");
        putenv(const_cast<char*>("BLACKWALL_PREFER_WARP=0"));
        putenv(const_cast<char*>("BLACKWALL_SKIP_BINK=1"));

        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(profile.prefer_warp.has_value() && *profile.prefer_warp == true);
        SX_REQUIRE(profile.skip_bink.has_value() && *profile.skip_bink == false);

        blackwall::PublishProfileEnvironment(profile);
        // Env already set: profile must not override it.
        char buffer[16] = {};
#if defined(_WIN32)
        const unsigned long read1 =
            GetEnvironmentVariableA("BLACKWALL_PREFER_WARP", buffer, sizeof(buffer));
        SX_REQUIRE(read1 != 0 && std::string(buffer) == "0");
        const unsigned long read2 =
            GetEnvironmentVariableA("BLACKWALL_SKIP_BINK", buffer, sizeof(buffer));
        SX_REQUIRE(read2 != 0 && std::string(buffer) == "1");
#else
        const char* v = std::getenv("BLACKWALL_PREFER_WARP");
        SX_REQUIRE(v != nullptr && std::string(v) == "0");
        v = std::getenv("BLACKWALL_SKIP_BINK");
        SX_REQUIRE(v != nullptr && std::string(v) == "1");
#endif
        RemoveProfile(path);
    }

    // --- Precedence: profile field published when env absent ---
    {
        const std::string path = TempProfilePath("PUBLISH");
        WriteProfile(path, "{\"hdr10\": true, \"present_vsync\": false, \"guest_cpu_topology\": \"smt-off\"}");
#if defined(_WIN32)
        SetEnvironmentVariableA("BLACKWALL_HDR10", nullptr);
        SetEnvironmentVariableA("BLACKWALL_PRESENT_VSYNC", nullptr);
        SetEnvironmentVariableA("BLACKWALL_GUEST_CPU_TOPOLOGY", nullptr);
#else
        unsetenv("BLACKWALL_HDR10");
        unsetenv("BLACKWALL_PRESENT_VSYNC");
        unsetenv("BLACKWALL_GUEST_CPU_TOPOLOGY");
#endif

        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        blackwall::PublishProfileEnvironment(profile);
#if defined(_WIN32)
        char buffer[16] = {};
        const unsigned long read1 =
            GetEnvironmentVariableA("BLACKWALL_HDR10", buffer, sizeof(buffer));
        SX_REQUIRE(read1 != 0 && std::string(buffer) == "1");
        const unsigned long read3 =
            GetEnvironmentVariableA("BLACKWALL_PRESENT_VSYNC", buffer, sizeof(buffer));
        SX_REQUIRE(read3 != 0 && std::string(buffer) == "0");
        char topology[16] = {};
        const unsigned long read4 = GetEnvironmentVariableA("BLACKWALL_GUEST_CPU_TOPOLOGY", topology,
                                                            sizeof(topology));
        SX_REQUIRE(read4 != 0 && std::string(topology) == "smt-off");
#else
        const char* v = std::getenv("BLACKWALL_HDR10");
        SX_REQUIRE(v != nullptr && std::string(v) == "1");
        v = std::getenv("BLACKWALL_PRESENT_VSYNC");
        SX_REQUIRE(v != nullptr && std::string(v) == "0");
        v = std::getenv("BLACKWALL_GUEST_CPU_TOPOLOGY");
        SX_REQUIRE(v != nullptr && std::string(v) == "smt-off");
#endif
        RemoveProfile(path);
    }

    // --- Issue #750: the console-parity class B profile keys parse ---
    {
        const std::string path = TempProfilePath("CLASSB");
        WriteProfile(path, R"({
  "version": 1,
  "d3d12x_translate": true,
  "d3d12x_extended_slots": false,
  "d3d12x_format_parity": true,
  "descriptor_mirror": false,
  "gpu_state_shadow": true,
  "pso_evict": false,
  "shader_heap_ceiling": true,
  "spill_arena": false,
  "split_submissions": true,
  "thread_placement": false,
  "vram_slabs": true,
  "xmem_open_heap": false
})");
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(profile.schema_version == blackwall::kTitleProfileVersion);
        SX_REQUIRE(profile.d3d12x_translate.has_value() && *profile.d3d12x_translate == true);
        SX_REQUIRE(profile.d3d12x_extended_slots.has_value() &&
                   *profile.d3d12x_extended_slots == false);
        SX_REQUIRE(profile.d3d12x_format_parity.has_value() &&
                   *profile.d3d12x_format_parity == true);
        SX_REQUIRE(profile.descriptor_mirror.has_value() && *profile.descriptor_mirror == false);
        SX_REQUIRE(profile.gpu_state_shadow.has_value() && *profile.gpu_state_shadow == true);
        SX_REQUIRE(profile.pso_evict.has_value() && *profile.pso_evict == false);
        SX_REQUIRE(profile.shader_heap_ceiling.has_value() &&
                   *profile.shader_heap_ceiling == true);
        SX_REQUIRE(profile.spill_arena.has_value() && *profile.spill_arena == false);
        SX_REQUIRE(profile.split_submissions.has_value() && *profile.split_submissions == true);
        SX_REQUIRE(profile.thread_placement.has_value() && *profile.thread_placement == false);
        SX_REQUIRE(profile.vram_slabs.has_value() && *profile.vram_slabs == true);
        SX_REQUIRE(profile.xmem_open_heap.has_value() && *profile.xmem_open_heap == false);
        RemoveProfile(path);
    }

    // --- Issue #750: a class B key refuses a wrong value type and a duplicate ---
    {
        const std::string path = TempProfilePath("CLASSBBAD");
        blackwall::TitleProfile profile;
        WriteProfile(path, "{\"version\": 1, \"d3d12x_translate\": \"maybe\"}");
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("invalid title profile value for key 'd3d12x_translate'") !=
                   std::string::npos);
        WriteProfile(path, "{\"version\": 1, \"pso_evict\": 5}");
        st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("invalid title profile value for key 'pso_evict'") !=
                   std::string::npos);
        WriteProfile(path, "{\"version\": 1, \"pso_evict\": true, \"pso_evict\": false}");
        st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("duplicate title profile key 'pso_evict'") !=
                   std::string::npos);
        RemoveProfile(path);
    }

    // --- Issue #750: every class B key publishes to its switch when the environment is unset ---
    {
        const std::vector<blackwall::ClassBProfileKey>& keys = blackwall::ClassBProfileKeys();
        SX_REQUIRE(keys.size() == 12);
        for (const blackwall::ClassBProfileKey& key : keys) {
            SX_REQUIRE(std::string(key.env_switch).rfind("BLACKWALL_", 0) == 0);
            UnsetEnvVar(key.env_switch);
            SX_REQUIRE(ReadEnvVar(key.env_switch).empty());
        }

        // All true publishes "1" to every switch; all false publishes "0".
        const std::string path = TempProfilePath("CLASSBPUBLISH");
        std::string all_true = "{\"version\": 1";
        std::string all_false = "{\"version\": 1";
        for (const blackwall::ClassBProfileKey& key : keys) {
            all_true += ", \"" + std::string(key.profile_key) + "\": true";
            all_false += ", \"" + std::string(key.profile_key) + "\": false";
        }
        all_true += "}";
        all_false += "}";

        WriteProfile(path, all_true);
        blackwall::TitleProfile profile;
        SX_REQUIRE(blackwall::LoadTitleProfile(path, profile).ok());
        blackwall::PublishProfileEnvironment(profile);
        for (const blackwall::ClassBProfileKey& key : keys) {
            if (ReadEnvVar(key.env_switch) != "1") {
                std::fprintf(stderr, "[test_title_profile] switch not published as 1: %s=%s\n",
                             key.env_switch, ReadEnvVar(key.env_switch).c_str());
            }
            SX_REQUIRE(ReadEnvVar(key.env_switch) == "1");
        }

        for (const blackwall::ClassBProfileKey& key : keys) UnsetEnvVar(key.env_switch);
        WriteProfile(path, all_false);
        blackwall::TitleProfile profile_false;
        SX_REQUIRE(blackwall::LoadTitleProfile(path, profile_false).ok());
        blackwall::PublishProfileEnvironment(profile_false);
        for (const blackwall::ClassBProfileKey& key : keys) {
            if (ReadEnvVar(key.env_switch) != "0") {
                std::fprintf(stderr, "[test_title_profile] switch not published as 0: %s=%s\n",
                             key.env_switch, ReadEnvVar(key.env_switch).c_str());
            }
            SX_REQUIRE(ReadEnvVar(key.env_switch) == "0");
        }
        for (const blackwall::ClassBProfileKey& key : keys) UnsetEnvVar(key.env_switch);
        RemoveProfile(path);
    }

    // --- Issue #750: precedence explicit CLI > environment > profile key > default ---
    {
        const char* kEnv = "BLACKWALL_SHADER_HEAP_CEILING";
        UnsetEnvVar(kEnv);

        // Default wins when nothing sets the key: off.
        SX_REQUIRE(!blackwall::ResolveClassBSwitch(std::nullopt, std::nullopt, kEnv, false));
        // Profile key beats the default.
        blackwall::TitleProfile profile;
        profile.shader_heap_ceiling = true;
        SX_REQUIRE(blackwall::ResolveClassBSwitch(std::nullopt, profile.shader_heap_ceiling, kEnv, false));
        // Environment beats the profile key, both spellings and case-insensitive.
        SetEnvVar(kEnv, "0");
        SX_REQUIRE(!blackwall::ResolveClassBSwitch(std::nullopt, profile.shader_heap_ceiling, kEnv, false));
        SetEnvVar(kEnv, "OFF");
        SX_REQUIRE(!blackwall::ResolveClassBSwitch(std::nullopt, profile.shader_heap_ceiling, kEnv, false));
        SetEnvVar(kEnv, "yes");
        SX_REQUIRE(blackwall::ResolveClassBSwitch(std::nullopt, std::nullopt, kEnv, false));
        // An unrecognised or empty environment value falls through to the profile key.
        SetEnvVar(kEnv, "maybe");
        SX_REQUIRE(blackwall::ResolveClassBSwitch(std::nullopt, profile.shader_heap_ceiling, kEnv, false));
        SX_REQUIRE(!blackwall::ResolveClassBSwitch(std::nullopt, std::nullopt, kEnv, false));
        SetEnvVar(kEnv, "");
        SX_REQUIRE(blackwall::ResolveClassBSwitch(std::nullopt, profile.shader_heap_ceiling, kEnv, false));
        // Explicit CLI override beats the environment and the profile key.
        SetEnvVar(kEnv, "1");
        SX_REQUIRE(!blackwall::ResolveClassBSwitch(false, profile.shader_heap_ceiling, kEnv, false));
        SetEnvVar(kEnv, "0");
        profile.shader_heap_ceiling = false;
        SX_REQUIRE(blackwall::ResolveClassBSwitch(true, profile.shader_heap_ceiling, kEnv, false));
        UnsetEnvVar(kEnv);

        // Publication: the profile sets the switch only when the environment is
        // unset, so an inherited environment value keeps precedence.
        const std::string path = TempProfilePath("CLASSBPRECEDENCE");
        WriteProfile(path, "{\"version\": 1, \"shader_heap_ceiling\": true}");
        UnsetEnvVar(kEnv);
        blackwall::TitleProfile published;
        SX_REQUIRE(blackwall::LoadTitleProfile(path, published).ok());
        blackwall::PublishProfileEnvironment(published);
        SX_REQUIRE(ReadEnvVar(kEnv) == "1");
        UnsetEnvVar(kEnv);
        SetEnvVar(kEnv, "0");
        blackwall::PublishProfileEnvironment(published);
        SX_REQUIRE(ReadEnvVar(kEnv) == "0");
        UnsetEnvVar(kEnv);
        RemoveProfile(path);
    }

    // --- Issue #860: the schema tag, the checked-in examples and the validate verb ---
    {
        SX_REQUIRE(std::string(blackwall::kTitleProfileSchema) == "blackwall.title-profile/1");
        const std::string v1_path = FixturePath("valid-v1.json");
        const std::string v0_path = FixturePath("legacy-v0.json");

        // Both checked-in examples validate through the one parser.
        int version = -1;
        SX_REQUIRE(blackwall::ValidateTitleProfileFile(v1_path, &version).ok());
        SX_REQUIRE(version == blackwall::kTitleProfileVersion);
        version = -1;
        SX_REQUIRE(blackwall::ValidateTitleProfileFile(v0_path, &version).ok());
        SX_REQUIRE(version == blackwall::kTitleProfileMinVersion);

        // The v1 example parses through the public parser entry into fields.
        std::string v1_text;
        {
            std::ifstream file(v1_path, std::ios::binary);
            SX_REQUIRE(file.good());
            v1_text.assign(std::istreambuf_iterator<char>(file),
                           std::istreambuf_iterator<char>());
        }
        blackwall::TitleProfile parsed;
        int parsed_version = -1;
        SX_REQUIRE(blackwall::ParseTitleProfileJson(v1_text, parsed, &parsed_version).ok());
        SX_REQUIRE(parsed_version == blackwall::kTitleProfileVersion);
        SX_REQUIRE(parsed.prefer_warp.has_value() && *parsed.prefer_warp == true);
        SX_REQUIRE(parsed.gpu_backend.has_value() && *parsed.gpu_backend == "vulkan");
        SX_REQUIRE(parsed.frame_rate.has_value() && *parsed.frame_rate == 60);
        SX_REQUIRE(parsed.package_drive.has_value() && *parsed.package_drive == 'G');
        SX_REQUIRE(parsed.safe_mode.has_value() && *parsed.safe_mode == false);
        SX_REQUIRE(parsed.xmem_open_heap.has_value() && *parsed.xmem_open_heap == false);

        // A missing file is refused by name, unlike the boot loader's optional lookup.
        version = -1;
        const blackwall::Status missing =
            blackwall::ValidateTitleProfileFile(TempProfilePath("NOSUCHFILE860"), &version);
        SX_REQUIRE(!missing.ok());
        SX_REQUIRE(missing.message.find("cannot read title profile file") != std::string::npos);

        // CLI handler: valid v1 and legacy v0 exit 0 with one result line each.
        const CliResult v1_cli = RunProfileCli({"profile", "validate", v1_path});
        SX_REQUIRE(v1_cli.code == 0);
        SX_REQUIRE(v1_cli.err.empty());
        SX_REQUIRE(CountNewlines(v1_cli.out) == 1);
        SX_REQUIRE(v1_cli.out.find("[profile] valid:") != std::string::npos);
        SX_REQUIRE(v1_cli.out.find("schema=blackwall.title-profile/1") != std::string::npos);
        SX_REQUIRE(v1_cli.out.find("version=1") != std::string::npos);
        const CliResult v0_cli = RunProfileCli({"profile", "validate", v0_path});
        SX_REQUIRE(v0_cli.code == 0);
        SX_REQUIRE(v0_cli.err.empty());
        SX_REQUIRE(CountNewlines(v0_cli.out) == 1);
        SX_REQUIRE(v0_cli.out.find("version=0") != std::string::npos);

        // Refusals: exit 1, the parser reason on stderr, one line, nothing on stdout.
        struct Refusal {
            const char* name;
            const char* body;
            const char* reason;
        };
        const Refusal refusals[] = {
            {"UNKNOWNKEY860", "{\"version\": 1, \"unknown_future_knob\": true}",
             "unknown title profile key 'unknown_future_knob'"},
            {"VERSION860", "{\"version\": 2}", "unsupported title profile version 2"},
            {"DUPLICATE860", "{\"version\": 1, \"hdr10\": true, \"hdr10\": false}",
             "duplicate title profile key 'hdr10'"},
            {"WRONGTYPE860", "{\"version\": 1, \"safe_mode\": \"maybe\"}",
             "invalid title profile value for key 'safe_mode'"},
        };
        for (const Refusal& refusal : refusals) {
            const std::string path = TempProfilePath(refusal.name);
            WriteProfile(path, refusal.body);
            const CliResult refused = RunProfileCli({"profile", "validate", path});
            SX_REQUIRE(refused.code == 1);
            SX_REQUIRE(refused.out.empty());
            SX_REQUIRE(CountNewlines(refused.err) == 1);
            SX_REQUIRE(refused.err.find("[profile] refused:") != std::string::npos);
            if (refused.err.find(refusal.reason) == std::string::npos) {
                std::fprintf(stderr, "[test_title_profile] refusal reason missing: %s\n",
                             refused.err.c_str());
            }
            SX_REQUIRE(refused.err.find(refusal.reason) != std::string::npos);
            RemoveProfile(path);
        }

        // Usage errors: exit 2, one usage line on stderr, nothing on stdout.
        const std::vector<std::vector<std::string>> usage_cases = {
            {"profile"},
            {"profile", "bogus", v1_path},
            {"profile", "validate"},
            {"profile", "validate", v1_path, "extra"},
            {"profile", "validate", ""},
        };
        for (const std::vector<std::string>& args : usage_cases) {
            const CliResult usage = RunProfileCli(args);
            SX_REQUIRE(usage.code == 2);
            SX_REQUIRE(usage.out.empty());
            SX_REQUIRE(CountNewlines(usage.err) == 1);
            SX_REQUIRE(usage.err.find("[profile] usage: blackwall profile validate") !=
                       std::string::npos);
        }
    }

#if defined(_WIN32)
    TestProfileValidateThroughRunner();
#endif

    std::cout << "[test_title_profile] PASSED\n";
    return 0;
}
