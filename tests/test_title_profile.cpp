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
#include <iostream>
#include <string>
#include <string_view>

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

    std::cout << "[test_title_profile] PASSED\n";
    return 0;
}
