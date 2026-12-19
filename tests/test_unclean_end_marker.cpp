// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #759: the runner-owned unclean-end marker and the one-time safe-mode
// retry. Device-free: the marker record and its write, stale read, clean clear
// and second-boot behaviour in a temporary directory, a refused delete that
// never fails, the boot report unclean_end members and the documented retry
// precedence over the profile key with an explicit no-safe-mode still winning.

#include "sx_check.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include "blackwall/core/config.h"
#include "blackwall/runtime/boot_report.h"
#include "blackwall/runtime/safe_mode.h"
#include "blackwall/runtime/title_profile.h"
#include "blackwall/runtime/unclean_end_marker.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

using blackwall::runtime::UncleanEndMarker;
using blackwall::runtime::UncleanEndMarkerRead;

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

std::string ReadText(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void WriteRawText(const std::string& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    SX_REQUIRE(out.is_open());
    out << content;
    SX_REQUIRE(out.good());
}

std::string FreshDir(const char* name) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / name;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(!ec);
    return dir.string();
}

std::string ChildPath(const std::string& dir, const char* name) {
    return (std::filesystem::path(dir) / name).string();
}

void RemoveDir(const std::string& dir) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void SetEnvironment(const char* name, const char* value) {
#if defined(_WIN32)
    SetEnvironmentVariableA(name, value);
    _putenv_s(name, value);
#else
    if (value == nullptr || *value == '\0') {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

std::string GetEnvironment(const char* name) {
#if defined(_WIN32)
    char buffer[512] = {};
    const unsigned long size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size == 0 || size >= sizeof(buffer) ? std::string() : std::string(buffer);
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
#endif
}

void ClearRetryEnvironment() {
    SetEnvironment(blackwall::kSafeModeEnvSwitchName, "");
    SetEnvironment(blackwall::kSafeModeRetryEnvSwitchName, "");
    SetEnvironment(blackwall::runtime::kUncleanEndMarkerDirSwitch, "");
}

void TestMarkerRecordRoundTrip() {
    const UncleanEndMarker first = blackwall::runtime::MakeUncleanEndMarker(false);
    const UncleanEndMarker second = blackwall::runtime::MakeUncleanEndMarker(true);
    SX_REQUIRE(first.schema == blackwall::runtime::kUncleanEndMarkerSchema);
    SX_REQUIRE(first.boot_id.size() == 18);
    SX_REQUIRE(first.boot_id[0] == '0' && first.boot_id[1] == 'x');
    SX_REQUIRE(first.started_unix_ms > 0);
    SX_REQUIRE(!first.safe_mode);
    SX_REQUIRE(second.safe_mode);
    // The boot id token is unique per boot.
    SX_REQUIRE(first.boot_id != second.boot_id);

    const std::string text = blackwall::runtime::FormatUncleanEndMarker(first);
    SX_REQUIRE(Contains(text, "schema=blackwall.unclean-end/1\n"));
    SX_REQUIRE(Contains(text, "boot_id=" + first.boot_id + "\n"));
    SX_REQUIRE(Contains(text, "started_unix_ms=" +
                                  std::to_string(first.started_unix_ms) + "\n"));
    SX_REQUIRE(Contains(text, "safe_mode=0\n"));
    // The record carries no title, package, guest address or path: four keys,
    // a hex token, a decimal count and a bit. Only the schema line carries a
    // slash; the rest has no drive letter, separator or path punctuation.
    size_t lines = 0;
    for (char ch : text) {
        if (ch == '\n') ++lines;
    }
    SX_REQUIRE(lines == 4);
    const size_t schema_line_end = text.find('\n');
    SX_REQUIRE(schema_line_end != std::string::npos);
    const std::string rest = text.substr(schema_line_end + 1);
    SX_REQUIRE(rest.find(':') == std::string::npos);
    SX_REQUIRE(rest.find('/') == std::string::npos);
    SX_REQUIRE(rest.find('\\') == std::string::npos);

    UncleanEndMarker parsed;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseUncleanEndMarker(text, &parsed, &error));
    SX_REQUIRE(parsed.boot_id == first.boot_id);
    SX_REQUIRE(parsed.started_unix_ms == first.started_unix_ms);
    SX_REQUIRE(!parsed.safe_mode);
    SX_REQUIRE(error.empty());

    const std::string safe_text = blackwall::runtime::FormatUncleanEndMarker(second);
    SX_REQUIRE(blackwall::runtime::ParseUncleanEndMarker(safe_text, &parsed, &error));
    SX_REQUIRE(parsed.safe_mode);
    SX_REQUIRE(parsed.boot_id == second.boot_id);

    // A newer writer may add keys; an older reader ignores them.
    SX_REQUIRE(blackwall::runtime::ParseUncleanEndMarker(text + "future_key=1\n", &parsed,
                                                         &error));
    SX_REQUIRE(parsed.boot_id == first.boot_id);

    // Refusals: a missing destination, another schema tag, a missing key, a
    // repeated key, a malformed boot id, a non-decimal time, a bad bit and a
    // line that is not key=value.
    SX_REQUIRE(!blackwall::runtime::ParseUncleanEndMarker(text, nullptr, &error));
    const char* refused[] = {
        "schema=blackwall.unclean-end/2\nboot_id=0x0123456789ABCDEF\n"
        "started_unix_ms=1\nsafe_mode=0\n",
        "schema=blackwall.unclean-end/1\nboot_id=0x0123456789ABCDEF\nstarted_unix_ms=1\n",
        "schema=blackwall.unclean-end/1\nboot_id=0x0123456789ABCDEF\n"
        "started_unix_ms=1\nsafe_mode=0\nboot_id=0x0123456789ABCDEF\n",
        "schema=blackwall.unclean-end/1\nboot_id=not-a-token\nstarted_unix_ms=1\nsafe_mode=0\n",
        "schema=blackwall.unclean-end/1\nboot_id=0x0123456789ABCDEF\n"
        "started_unix_ms=12ms\nsafe_mode=0\n",
        "schema=blackwall.unclean-end/1\nboot_id=0x0123456789ABCDEF\nstarted_unix_ms=1\n"
        "safe_mode=true\n",
        "schema=blackwall.unclean-end/1\ngarbage line\n",
        "",
    };
    for (const char* bad : refused) {
        error.clear();
        SX_REQUIRE(!blackwall::runtime::ParseUncleanEndMarker(bad, &parsed, &error));
        SX_REQUIRE(!error.empty());
    }
}

void TestWriteStaleReadCleanClearSecondBoot() {
    const std::string dir = FreshDir("blackwall_unclean_end_unit");
    SX_REQUIRE(blackwall::runtime::UncleanEndMarkerPath(dir) ==
               ChildPath(dir, blackwall::runtime::kUncleanEndMarkerFileName));

    // An empty directory has no stale marker.
    UncleanEndMarkerRead read = blackwall::runtime::ReadUncleanEndMarker(dir);
    SX_REQUIRE(!read.found);
    SX_REQUIRE(!read.valid);

    // Boot 1 starts: it writes exactly one marker before the guest starts.
    const UncleanEndMarker first = blackwall::runtime::MakeUncleanEndMarker(false);
    SX_REQUIRE(blackwall::runtime::WriteUncleanEndMarker(dir, first).ok());
    size_t file_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        (void)entry;
        ++file_count;
    }
    SX_REQUIRE(file_count == 1);
    const std::string marker_path = blackwall::runtime::UncleanEndMarkerPath(dir);
    SX_REQUIRE(std::filesystem::exists(marker_path));
    const std::string marker_text = ReadText(marker_path);
    SX_REQUIRE(marker_text == blackwall::runtime::FormatUncleanEndMarker(first));
    SX_REQUIRE(!Contains(marker_text, "default_boot_probe"));

    // Boot 1 ends abnormally: the marker stays, and boot 2's stale read finds
    // it once with its own values.
    read = blackwall::runtime::ReadUncleanEndMarker(dir);
    SX_REQUIRE(read.found);
    SX_REQUIRE(read.valid);
    SX_REQUIRE(read.boot_id == first.boot_id);
    SX_REQUIRE(read.started_unix_ms == first.started_unix_ms);
    SX_REQUIRE(!read.safe_mode);
    SX_REQUIRE(read.error.empty());

    // Boot 2 reaches the guest: it writes its own marker over the same single
    // file, so there is still exactly one marker.
    const UncleanEndMarker second = blackwall::runtime::MakeUncleanEndMarker(true);
    SX_REQUIRE(blackwall::runtime::WriteUncleanEndMarker(dir, second).ok());
    file_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        (void)entry;
        ++file_count;
    }
    SX_REQUIRE(file_count == 1);
    read = blackwall::runtime::ReadUncleanEndMarker(dir);
    SX_REQUIRE(read.found);
    SX_REQUIRE(read.valid);
    SX_REQUIRE(read.boot_id == second.boot_id);
    SX_REQUIRE(read.safe_mode);

    // Boot 2 exits cleanly: the marker is deleted, and a second clear is a
    // harmless no-op.
    SX_REQUIRE(blackwall::runtime::ClearUncleanEndMarker(dir).ok());
    SX_REQUIRE(!std::filesystem::exists(marker_path));
    SX_REQUIRE(blackwall::runtime::ClearUncleanEndMarker(dir).ok());

    // Boot 3 starts: nothing is left to report.
    read = blackwall::runtime::ReadUncleanEndMarker(dir);
    SX_REQUIRE(!read.found);
    SX_REQUIRE(!read.valid);

    // The marker path becomes an existing directory: a stale read still says
    // found with valid=false, never a failure.
    std::error_code ec;
    std::filesystem::create_directories(marker_path, ec);
    SX_REQUIRE(!ec);
    read = blackwall::runtime::ReadUncleanEndMarker(dir);
    SX_REQUIRE(read.found);
    SX_REQUIRE(!read.valid);
    SX_REQUIRE(!read.error.empty());
    RemoveDir(dir);
}

void TestMalformedMarkerIsRefused() {
    const std::string dir = FreshDir("blackwall_unclean_end_bad");
    WriteRawText(blackwall::runtime::UncleanEndMarkerPath(dir),
                 "schema=blackwall.unclean-end/9\nboot_id=0x1\nstarted_unix_ms=1\n"
                 "safe_mode=0\n");
    const UncleanEndMarkerRead read = blackwall::runtime::ReadUncleanEndMarker(dir);
    SX_REQUIRE(read.found);
    SX_REQUIRE(!read.valid);
    SX_REQUIRE(!read.error.empty());
    // The reason names no path.
    SX_REQUIRE(!Contains(read.error, dir));
    RemoveDir(dir);
}

void TestEmptyDirectoryIsInert() {
    UncleanEndMarker marker = blackwall::runtime::MakeUncleanEndMarker(false);
    SX_REQUIRE(!blackwall::runtime::WriteUncleanEndMarker("", marker).ok());
    const UncleanEndMarkerRead read = blackwall::runtime::ReadUncleanEndMarker("");
    SX_REQUIRE(!read.found);
    SX_REQUIRE(blackwall::runtime::ClearUncleanEndMarker("").ok());
}

void TestDeleteFailureIsReported() {
    // A marker path that is a non-empty directory cannot be replaced or
    // removed: both the write and the clear answer IoError and nothing throws.
    const std::string dir = FreshDir("blackwall_unclean_end_fail");
    const std::string marker_path = blackwall::runtime::UncleanEndMarkerPath(dir);
    std::error_code ec;
    std::filesystem::create_directories(marker_path, ec);
    SX_REQUIRE(!ec);
    WriteRawText(ChildPath(marker_path, "holder.txt"), "x");
    const UncleanEndMarker marker = blackwall::runtime::MakeUncleanEndMarker(false);
    const blackwall::Status write_status =
        blackwall::runtime::WriteUncleanEndMarker(dir, marker);
    SX_REQUIRE(!write_status.ok());
    const blackwall::Status clear_status = blackwall::runtime::ClearUncleanEndMarker(dir);
    SX_REQUIRE(!clear_status.ok());
    RemoveDir(dir);

#if defined(_WIN32)
    // A marker another process holds open without delete sharing cannot be
    // replaced or deleted: both answer a failure while the handle is held, and
    // both work again once it is closed.
    const std::string held_dir = FreshDir("blackwall_unclean_end_held");
    SX_REQUIRE(blackwall::runtime::WriteUncleanEndMarker(held_dir, marker).ok());
    const std::string held_path = blackwall::runtime::UncleanEndMarkerPath(held_dir);
    HANDLE holder = CreateFileA(held_path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    SX_REQUIRE(holder != INVALID_HANDLE_VALUE);
    SX_REQUIRE(!blackwall::runtime::ClearUncleanEndMarker(held_dir).ok());
    SX_REQUIRE(std::filesystem::exists(held_path));
    SX_REQUIRE(!blackwall::runtime::WriteUncleanEndMarker(held_dir, marker).ok());
    CloseHandle(holder);
    SX_REQUIRE(blackwall::runtime::ClearUncleanEndMarker(held_dir).ok());
    RemoveDir(held_dir);

    // A directory path that is a regular file cannot hold a marker.
    const std::string file_dir = FreshDir("blackwall_unclean_end_filedir");
    const std::string as_file = ChildPath(file_dir, "not_a_directory");
    WriteRawText(as_file, "x");
    SX_REQUIRE(!blackwall::runtime::WriteUncleanEndMarker(as_file, marker).ok());
    RemoveDir(file_dir);
#endif
}

void TestEnvironmentSwitch() {
    ClearRetryEnvironment();
    SX_REQUIRE(blackwall::runtime::UncleanEndDirFromEnvironment().empty());
    SetEnvironment(blackwall::runtime::kUncleanEndMarkerDirSwitch, "  marker-dir  ");
    SX_REQUIRE(blackwall::runtime::UncleanEndDirFromEnvironment() == "marker-dir");
    SetEnvironment(blackwall::runtime::kUncleanEndMarkerDirSwitch, "");
    SX_REQUIRE(blackwall::runtime::UncleanEndDirFromEnvironment().empty());
}

void TestOneTimeSafeModeRetryPrecedence() {
    ClearRetryEnvironment();
    SX_REQUIRE(!blackwall::ResolveSafeMode(blackwall::EmulatorConfig{},
                                           blackwall::TitleProfile{}));
    SX_REQUIRE(GetEnvironment(blackwall::kSafeModeRetryEnvSwitchName).empty());

    // The retry flag arms safe mode once, with no profile and no other source.
    blackwall::PublishSafeModeRetryArm(true);
    SX_REQUIRE(GetEnvironment(blackwall::kSafeModeRetryEnvSwitchName) == "1");
    SX_REQUIRE(blackwall::ResolveSafeMode(blackwall::EmulatorConfig{},
                                          blackwall::TitleProfile{}));
    // It ranks above the profile key.
    blackwall::TitleProfile profile_off;
    profile_off.safe_mode = false;
    SX_REQUIRE(blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, profile_off));

    // An explicit no-safe-mode still wins: the CLI override and an explicit
    // BLACKWALL_SAFE_MODE=0 both beat the retry flag.
    blackwall::EmulatorConfig cli_off;
    cli_off.safe_mode = false;
    SX_REQUIRE(!blackwall::ResolveSafeMode(cli_off, blackwall::TitleProfile{}));
    blackwall::TitleProfile profile_on;
    profile_on.safe_mode = true;
    SX_REQUIRE(!blackwall::ResolveSafeMode(cli_off, profile_on));
    SetEnvironment(blackwall::kSafeModeEnvSwitchName, "0");
    SX_REQUIRE(!blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, profile_on));
    SetEnvironment(blackwall::kSafeModeEnvSwitchName, "");
    SX_REQUIRE(blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, profile_on));

    // The flag is consumed after one boot: written 0, it falls through.
    blackwall::PublishSafeModeRetryArm(false);
    SX_REQUIRE(GetEnvironment(blackwall::kSafeModeRetryEnvSwitchName) == "0");
    SX_REQUIRE(!blackwall::ResolveSafeMode(blackwall::EmulatorConfig{},
                                           blackwall::TitleProfile{}));
    SX_REQUIRE(blackwall::ResolveSafeMode(blackwall::EmulatorConfig{}, profile_on));

    // A later boot that inherits the arm behaves as armed again; the flag is a
    // plain switch the launcher may also set.
    SetEnvironment(blackwall::kSafeModeRetryEnvSwitchName, "on");
    SX_REQUIRE(blackwall::ResolveSafeMode(blackwall::EmulatorConfig{},
                                          blackwall::TitleProfile{}));
    SetEnvironment(blackwall::kSafeModeRetryEnvSwitchName, "off");
    SX_REQUIRE(!blackwall::ResolveSafeMode(blackwall::EmulatorConfig{},
                                           blackwall::TitleProfile{}));
    ClearRetryEnvironment();
}

void TestBootReportUncleanEndMembers() {
    blackwall::runtime::BootReport report;
    report.runner_version = "0.0.0-test";
    report.exit_class = blackwall::runtime::BootExitClass::Clean;
    report.unclean_end.marker_found = true;
    report.unclean_end.boot_id = "0x0011223344556677";
    report.unclean_end.started_unix_ms = 1797654000123ull;
    report.unclean_end.safe_mode_retry_armed = true;
    const std::string json = blackwall::runtime::FormatBootReportJson(report);
    SX_REQUIRE(Contains(json, "\"unclean_end\": {"));
    SX_REQUIRE(Contains(json, "\"marker_found\": true"));
    SX_REQUIRE(Contains(json, "\"boot_id\": \"0x0011223344556677\""));
    SX_REQUIRE(Contains(json, "\"started_unix_ms\": 1797654000123"));
    SX_REQUIRE(Contains(json, "\"safe_mode_retry_armed\": true"));

    blackwall::runtime::BootReport parsed;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(json, &parsed, &error));
    SX_REQUIRE(parsed.unclean_end.marker_found);
    SX_REQUIRE(parsed.unclean_end.boot_id == "0x0011223344556677");
    SX_REQUIRE(parsed.unclean_end.started_unix_ms == 1797654000123ull);
    SX_REQUIRE(parsed.unclean_end.safe_mode_retry_armed);

    // A clean report with no stale marker writes null and false and reads back
    // as defaults.
    blackwall::runtime::BootReport quiet;
    quiet.runner_version = "0.0.0-test";
    const std::string quiet_json = blackwall::runtime::FormatBootReportJson(quiet);
    SX_REQUIRE(Contains(quiet_json, "\"marker_found\": false"));
    SX_REQUIRE(Contains(quiet_json, "\"boot_id\": null"));
    SX_REQUIRE(Contains(quiet_json, "\"started_unix_ms\": 0"));
    SX_REQUIRE(Contains(quiet_json, "\"safe_mode_retry_armed\": false"));
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(quiet_json, &parsed, &error));
    SX_REQUIRE(!parsed.unclean_end.marker_found);
    SX_REQUIRE(parsed.unclean_end.boot_id.empty());

    // A document written before the members existed parses with the defaults.
    const std::string base =
        "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"clean\"}";
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(base, &parsed, &error));
    SX_REQUIRE(!parsed.unclean_end.marker_found);
    SX_REQUIRE(parsed.unclean_end.started_unix_ms == 0);
    SX_REQUIRE(!parsed.unclean_end.safe_mode_retry_armed);

    // Wrong types are refused and the reason names the member.
    const std::string prefix =
        "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"clean\",\"unclean_end\":";
    const char* refused[] = {
        "5}",
        "{\"marker_found\":\"yes\"}}",
        "{\"boot_id\":5}}",
        "{\"started_unix_ms\":-1}}",
        "{\"started_unix_ms\":1.5}}",
        "{\"safe_mode_retry_armed\":\"1\"}}",
    };
    for (const char* tail : refused) {
        error.clear();
        SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(prefix + tail, &parsed, &error));
        SX_REQUIRE(!error.empty());
    }
    // A well-formed unclean_end object alone parses.
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(
        prefix + "{\"marker_found\":true,\"boot_id\":\"0x1\",\"started_unix_ms\":7,"
                 "\"safe_mode_retry_armed\":true}}",
        &parsed, &error));
    SX_REQUIRE(parsed.unclean_end.marker_found);
    SX_REQUIRE(parsed.unclean_end.boot_id == "0x1");
    SX_REQUIRE(parsed.unclean_end.started_unix_ms == 7);
    SX_REQUIRE(parsed.unclean_end.safe_mode_retry_armed);
}

}  // namespace

int main() {
    TestMarkerRecordRoundTrip();
    TestEmptyDirectoryIsInert();
    TestWriteStaleReadCleanClearSecondBoot();
    TestMalformedMarkerIsRefused();
    TestDeleteFailureIsReported();
    TestEnvironmentSwitch();
    TestOneTimeSafeModeRetryPrecedence();
    TestBootReportUncleanEndMembers();
    ClearRetryEnvironment();
    std::printf("[test_unclean_end_marker] PASSED\n");
    return 0;
}
