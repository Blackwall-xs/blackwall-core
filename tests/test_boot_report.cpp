// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

// Issue #569: the boot-wide report under the `blackwall.boot-report/1` schema.
// Covers the report builder, the JSON reader (it refuses an unknown schema tag
// and tolerates unknown future members), the armed guest-fault writer, a
// missing or unwritable report path that fails loudly without hiding the boot
// result, and two end-to-end boots through the built runner with --report: a
// clean synthetic boot and a faulted synthetic guest.

#include "sx_check.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "blackwall/audio/xaudio2_abi.h"
#include "blackwall/bench/playability.h"
#include "blackwall/core/config.h"
#include "blackwall/gpu/dred_forensics.h"
#include "blackwall/runtime/boot_plan.h"
#include "blackwall/runtime/boot_report.h"
#include "blackwall/runtime/boot_trace.h"
#include "blackwall/runtime/crash_report.h"
#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/diagnose_report.h"
#include "blackwall/runtime/emulator.h"
#include "blackwall/runtime/frame_log.h"
#include "blackwall/runtime/frame_log_session.h"
#include "blackwall/runtime/frame_stall_watchdog.h"
#include "blackwall/runtime/run_evidence.h"
#include "blackwall/runtime/safe_mode.h"
#include "blackwall/runtime/settings_catalog.h"
#include "blackwall/runtime/unclean_end_marker.h"
#include "blackwall/runtime/virtual_drive.h"
#include "blackwall/version.hpp"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

using blackwall::CrashFaultInfo;
using blackwall::runtime::BootExitClass;
using blackwall::runtime::BootReport;

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

std::string ReadText(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    SX_REQUIRE(file.good());
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

std::string BuildPath(const char* name) {
    return (std::filesystem::path(BLACKWALL_BINARY_DIR) / name).string();
}

std::string PackagePath(const char* name) {
    return (std::filesystem::path(BLACKWALL_BINARY_DIR) / "packages" / name).string();
}

std::string TempPath(const char* name) {
    return (std::filesystem::temp_directory_path() / name).string();
}

std::string ReplaceOnce(std::string text, const std::string& from, const std::string& to) {
    const size_t at = text.find(from);
    SX_REQUIRE(at != std::string::npos);
    return text.replace(at, from.size(), to);
}

// Reads the unsigned decimal value after `field` in `text`. The field must be
// present and followed by at least one digit.
uint64_t UnsignedFieldValue(const std::string& text, const char* field) {
    const size_t at = text.find(field);
    SX_REQUIRE(at != std::string::npos);
    const size_t start = at + std::strlen(field);
    size_t i = start;
    uint64_t value = 0;
    for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i) {
        value = value * 10 + static_cast<uint64_t>(text[i] - '0');
    }
    SX_REQUIRE(i > start);
    return value;
}

BootReport CleanReportFixture() {
    blackwall::EmulatorConfig config;
    config.report_path = TempPath("blackwall_boot_report_fixture.json");
    // A user path in an unrelated configuration field must never reach the
    // report: the document carries switches and counts, not paths.
    config.profile_path = std::string("C:/profiles/synthetic/profile.json");
    config.prefer_warp = true;
    config.fps_cap = 60;
    config.max_frames = 4;
    config.core_selection = "0-7";
    config.guest_cpu_topology = "smt-off";
    config.enable_xmem_mapping = true;
    config.boot_trace = true;
    const blackwall::BootModeSettings mode =
        blackwall::BootModeDefaults(blackwall::BootMode::Interactive);
    BootReport report = blackwall::runtime::MakeBootReport(config, mode);
    report.exit_class = BootExitClass::Clean;
    report.frames.presented = 2;
    report.stages = {{"inspect", 2}, {"prepare", 9}, {"map", 31}, {"guest", 120}};
    report.warm_cache.measured = true;
    report.warm_cache.recorded_states = 12;
    report.warm_cache.hit_count = 9;
    report.warm_cache.miss_count = 2;
    report.warm_cache.corrupt_count = 1;
    report.warm_cache.blob_bytes = 123456;
    report.warm_cache.coverage_pct = 75.0;
    return report;
}

void TestCleanReportRoundTrip() {
    const BootReport report = CleanReportFixture();
    const std::string json = blackwall::runtime::FormatBootReportJson(report);

    SX_REQUIRE(Contains(json, "\"schema\": \"blackwall.boot-report/1\""));
    SX_REQUIRE(Contains(json, "\"exit_class\": \"clean\""));
    SX_REQUIRE(Contains(json, "\"frames_presented\": 2"));
    SX_REQUIRE(Contains(json, "\"frames_refused\": 0"));
    SX_REQUIRE(Contains(json, "\"frames_missed\": 0"));
    SX_REQUIRE(Contains(json, "\"frames_late\": 0"));
    SX_REQUIRE(!Contains(json, "max_frames_stops"));
    SX_REQUIRE(Contains(json, "\"fault_class\": \"none\""));
    SX_REQUIRE(Contains(json, "\"fault\": null"));
    SX_REQUIRE(Contains(json, "\"fault_code\": null"));
    SX_REQUIRE(Contains(json, "\"device_lost\": false"));
    SX_REQUIRE(Contains(json, "\"device_lost_reason\": \"none\""));
    SX_REQUIRE(Contains(json, "\"measured\": true"));
    SX_REQUIRE(Contains(json, "\"recorded_states\": 12"));
    SX_REQUIRE(Contains(json, "\"hit_count\": 9"));
    SX_REQUIRE(Contains(json, "\"miss_count\": 2"));
    SX_REQUIRE(Contains(json, "\"corrupt_count\": 1"));
    SX_REQUIRE(Contains(json, "\"blob_bytes\": 123456"));
    SX_REQUIRE(Contains(json, "\"coverage_pct\": 75.000"));
    SX_REQUIRE(Contains(json, "\"stage\": \"inspect\""));
    SX_REQUIRE(Contains(json, "\"stage\": \"map\""));
    SX_REQUIRE(Contains(json, "\"ms\": 31"));
    SX_REQUIRE(Contains(json, "\"headless\": false"));
    SX_REQUIRE(Contains(json, "\"in_process\": true"));
    SX_REQUIRE(Contains(json, "\"import_routing\": true"));
    SX_REQUIRE(Contains(json, "\"tls_slot0_redirect\": true"));
    SX_REQUIRE(Contains(json, "\"prefer_warp\": true"));
    SX_REQUIRE(Contains(json, "\"gpu_backend\": \"d3d12\""));
    SX_REQUIRE(Contains(json, "\"boot_trace\": true"));
    SX_REQUIRE(Contains(json, "\"fps_cap\": 60"));
    SX_REQUIRE(Contains(json, "\"max_frames\": 4"));
    SX_REQUIRE(Contains(json, "\"xmem_mapping\": true"));
    SX_REQUIRE(Contains(json, "\"cores\": \"0-7\""));
    SX_REQUIRE(Contains(json, "\"guest_cpu_topology\": \"smt-off\""));

    // No package name, no guest address and no personal path in the document.
    SX_REQUIRE(!Contains(json, "profile.json"));
    SX_REQUIRE(!Contains(json, "synthetic"));
    SX_REQUIRE(!Contains(json, "C:"));
    SX_REQUIRE(!Contains(json, "0x"));
    SX_REQUIRE(json.find('\\') == std::string::npos);

    BootReport parsed;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(json, &parsed, &error));
    SX_REQUIRE(error.empty());
    SX_REQUIRE(parsed.schema == "blackwall.boot-report/1");
    SX_REQUIRE(parsed.exit_class == BootExitClass::Clean);
    SX_REQUIRE(parsed.frames.presented == 2);
    SX_REQUIRE(parsed.fault_class == "none");
    SX_REQUIRE(parsed.fault.empty());
    SX_REQUIRE(parsed.fault_code.empty());
    SX_REQUIRE(!parsed.device_lost);
    SX_REQUIRE(parsed.device_lost_reason == "none");
    SX_REQUIRE(parsed.warm_cache.measured);
    SX_REQUIRE(parsed.warm_cache.recorded_states == 12);
    SX_REQUIRE(parsed.warm_cache.hit_count == 9);
    SX_REQUIRE(parsed.warm_cache.miss_count == 2);
    SX_REQUIRE(parsed.warm_cache.corrupt_count == 1);
    SX_REQUIRE(parsed.warm_cache.blob_bytes == 123456);
    SX_REQUIRE(parsed.stages.size() == 4);
    SX_REQUIRE(parsed.stages[2].stage == "map");
    SX_REQUIRE(parsed.stages[2].ms == 31);
    SX_REQUIRE(!parsed.switches.headless);
    SX_REQUIRE(parsed.switches.in_process);
    SX_REQUIRE(parsed.switches.prefer_warp);
    SX_REQUIRE(parsed.switches.gpu_backend == "d3d12");
    SX_REQUIRE(parsed.switches.fps_cap == 60);
    SX_REQUIRE(parsed.switches.max_frames == 4);
    SX_REQUIRE(parsed.switches.cores == "0-7");
    SX_REQUIRE(parsed.switches.guest_cpu_topology == "smt-off");
    SX_REQUIRE(parsed.max_frames_stops == 0);

    // Issue #1155: the resolved warm cache directory is additive in the
    // switches object and round-trips; an empty value leaves the document
    // without the member.
    SX_REQUIRE(!Contains(json, "warm_cache_dir"));
    BootReport cached = report;
    cached.switches.warm_cache_dir = "warm-cache-dir";
    const std::string cached_json = blackwall::runtime::FormatBootReportJson(cached);
    SX_REQUIRE(Contains(cached_json, "\"warm_cache_dir\": \"warm-cache-dir\""));
    BootReport cached_parsed;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(cached_json, &cached_parsed, &error));
    SX_REQUIRE(cached_parsed.switches.warm_cache_dir == "warm-cache-dir");

    // Issue #834: the additive maximum-frames stop counter is emitted only when
    // non-zero and reads back whole and refuses a wrong type.
    BootReport capped = report;
    capped.max_frames_stops = 1;
    const std::string capped_json = blackwall::runtime::FormatBootReportJson(capped);
    SX_REQUIRE(Contains(capped_json, "\"max_frames_stops\": 1"));
    BootReport capped_parsed;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(capped_json, &capped_parsed, &error));
    SX_REQUIRE(capped_parsed.max_frames_stops == 1);
    const std::string wrong_stop = ReplaceOnce(
        capped_json, "\"max_frames_stops\": 1", "\"max_frames_stops\": true");
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(wrong_stop, &capped_parsed, &error));
    SX_REQUIRE(Contains(error, "max_frames_stops"));

    // The writer refuses an empty path and an unwritable destination loudly.
    SX_REQUIRE(!blackwall::runtime::WriteBootReportJson("", report).ok());
    const std::string unwritable =
        (std::filesystem::path(TempPath("blackwall_boot_report_missing_dir")) / "report.json")
            .string();
    const blackwall::Status unwritable_status =
        blackwall::runtime::WriteBootReportJson(unwritable, report);
    SX_REQUIRE(!unwritable_status.ok());
    SX_REQUIRE(unwritable_status.code == blackwall::StatusCode::IoError);
    SX_REQUIRE(Contains(unwritable_status.message, "boot report"));
    SX_REQUIRE(!std::filesystem::exists(unwritable));

    // Writing to a real path lands exactly the formatted document.
    const std::string path = TempPath("blackwall_boot_report_clean.json");
    std::remove(path.c_str());
    SX_REQUIRE(blackwall::runtime::WriteBootReportJson(path, report).ok());
    SX_REQUIRE(ReadText(path) == json);
    std::remove(path.c_str());
}

void TestReaderRefusesUnknownSchemaAndToleratesFutureMembers() {
    BootReport report = CleanReportFixture();
    const std::string json = blackwall::runtime::FormatBootReportJson(report);
    BootReport parsed;
    std::string error;

    // An unknown schema tag is refused, naming the tag this build reads.
    const std::string other_schema =
        ReplaceOnce(json, "blackwall.boot-report/1", "blackwall.boot-report/2");
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(other_schema, &parsed, &error));
    SX_REQUIRE(Contains(error, "unknown boot report schema tag"));
    SX_REQUIRE(Contains(error, "blackwall.boot-report/1"));

    // A missing schema member is refused the same way.
    const std::string no_schema =
        ReplaceOnce(json, "  \"schema\": \"blackwall.boot-report/1\",\n", "");
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(no_schema, &parsed, &error));
    SX_REQUIRE(Contains(error, "unknown boot report schema tag"));

    // Unknown members at the top level, in the switches object and in a stage
    // entry are tolerated, and every known member still reads back.
    std::string future = ReplaceOnce(
        json, "    \"guest_cpu_topology\": \"smt-off\"\n  }\n}",
        "    \"guest_cpu_topology\": \"smt-off\",\n    \"future_switch\": 7\n  },\n"
        "  \"future_member\": {\"nested\": [1, 2, {\"deep\": true}]}\n}");
    future = ReplaceOnce(future, "      \"ms\": 2\n", "      \"ms\": 2,\n      \"future_key\": \"x\"\n");
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(future, &parsed, &error));
    SX_REQUIRE(parsed.exit_class == BootExitClass::Clean);
    SX_REQUIRE(parsed.frames.presented == 2);
    SX_REQUIRE(parsed.stages.size() == 4);
    SX_REQUIRE(parsed.stages[0].ms == 2);
    SX_REQUIRE(parsed.switches.guest_cpu_topology == "smt-off");

    // A malformed document and a known member of the wrong type are refused.
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson("{", &parsed, &error));
    const std::string wrong_type = ReplaceOnce(json, "\"device_lost\": false", "\"device_lost\": \"no\"");
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(wrong_type, &parsed, &error));
    SX_REQUIRE(Contains(error, "device_lost"));
    const std::string unknown_exit =
        ReplaceOnce(json, "\"exit_class\": \"clean\"", "\"exit_class\": \"invented\"");
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(unknown_exit, &parsed, &error));
    SX_REQUIRE(Contains(error, "exit class"));

    // A count outside the exact double-integer range is refused, not cast.
    const std::string huge_count =
        ReplaceOnce(json, "\"frames_presented\": 2", "\"frames_presented\": 1e300");
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(huge_count, &parsed, &error));
    SX_REQUIRE(Contains(error, "frames_presented"));
    SX_REQUIRE(Contains(error, "out of range"));
}

void TestFaultedSyntheticGuest() {
    // A fault in the guest window is a guest fault, named by class only.
    BootReport guest = CleanReportFixture();
    guest.stages.clear();
    blackwall::runtime::ApplyBootFault(&guest, 0xC0000005u, blackwall::kGuestBase + 0x9ABCu);
    SX_REQUIRE(guest.exit_class == BootExitClass::GuestFault);
    SX_REQUIRE(guest.fault_class == "access-violation");
    SX_REQUIRE(guest.fault_code == "0xC0000005");
    SX_REQUIRE(guest.fault == "guest access-violation (0xC0000005)");
    const std::string guest_json = blackwall::runtime::FormatBootReportJson(guest);
    SX_REQUIRE(Contains(guest_json, "\"exit_class\": \"guest-fault\""));
    SX_REQUIRE(Contains(guest_json, "\"fault_class\": \"access-violation\""));
    SX_REQUIRE(Contains(guest_json, "\"fault\": \"guest access-violation (0xC0000005)\""));
    SX_REQUIRE(Contains(guest_json, "\"fault_code\": \"0xC0000005\""));
    // The address the fault was at is compared and never stored.
    SX_REQUIRE(!Contains(guest_json, "140000000"));
    SX_REQUIRE(!Contains(guest_json, "9ABC"));
    SX_REQUIRE(!Contains(guest_json, "9abc"));
    SX_REQUIRE(!Contains(guest_json, "0x1400"));

    // The same exception outside the guest window is a host fault.
    BootReport host = CleanReportFixture();
    blackwall::runtime::ApplyBootFault(&host, 0xC0000005u, 0x7FF600001234ull);
    SX_REQUIRE(host.exit_class == BootExitClass::HostFault);
    SX_REQUIRE(host.fault == "host access-violation (0xC0000005)");

    // Fault class names and the child-path classifier.
    SX_REQUIRE(std::string(blackwall::runtime::BootFaultClassName(0)) == "none");
    SX_REQUIRE(std::string(blackwall::runtime::BootFaultClassName(0xC0000005u)) == "access-violation");
    SX_REQUIRE(std::string(blackwall::runtime::BootFaultClassName(0xC000001Du)) ==
               "illegal-instruction");
    SX_REQUIRE(std::string(blackwall::runtime::BootFaultClassName(0x80000003u)) == "breakpoint");
    SX_REQUIRE(std::string(blackwall::runtime::BootFaultClassName(0xC00000FDu)) == "stack-overflow");
    SX_REQUIRE(std::string(blackwall::runtime::BootFaultClassName(0xC0000409u)) == "fast-fail");
    SX_REQUIRE(std::string(blackwall::runtime::BootFaultClassName(0xC0009999u)) == "other");
    SX_REQUIRE(blackwall::runtime::BootCodeNamesFault(0xC0000005u));
    SX_REQUIRE(blackwall::runtime::BootCodeNamesFault(0x80000003u));
    SX_REQUIRE(!blackwall::runtime::BootCodeNamesFault(1));
    SX_REQUIRE(!blackwall::runtime::BootCodeNamesFault(0));
    BootReport child = CleanReportFixture();
    blackwall::runtime::ApplyBootGuestExitFault(&child, 0xC0000005u);
    SX_REQUIRE(child.exit_class == BootExitClass::GuestFault);
    SX_REQUIRE(child.fault_class == "access-violation");

    // Device-lost fields.
    SX_REQUIRE(std::string(blackwall::runtime::BootDeviceLostReasonName(0)) == "none");
    SX_REQUIRE(std::string(blackwall::runtime::BootDeviceLostReasonName(0x887A0005u)) == "removed");
    SX_REQUIRE(std::string(blackwall::runtime::BootDeviceLostReasonName(0x887A0006u)) == "hung");
    SX_REQUIRE(std::string(blackwall::runtime::BootDeviceLostReasonName(0x887A0007u)) == "reset");
    SX_REQUIRE(std::string(blackwall::runtime::BootDeviceLostReasonName(0x887A0020u)) ==
               "driver-internal-error");
    SX_REQUIRE(std::string(blackwall::runtime::BootDeviceLostReasonName(0x1234u)) == "unknown");
    SX_REQUIRE(blackwall::runtime::BootCodeNamesDeviceLost(0x887A0005u));
    SX_REQUIRE(!blackwall::runtime::BootCodeNamesDeviceLost(0x1234u));

    // The armed fault writer: the crash observer fills and writes the report
    // once, then disarms.
    const std::string path = TempPath("blackwall_boot_report_fault.json");
    std::remove(path.c_str());
    BootReport armed = CleanReportFixture();
    armed.switches.max_frames = 0;
    blackwall::runtime::ArmBootReportForFault(path, armed);
    SX_REQUIRE(blackwall::runtime::BootReportArmedForFault());
    blackwall::runtime::BootReportCrashObserver(CrashFaultInfo{0xC0000005u,
                                                              blackwall::kGuestBase + 0x4321u});
    SX_REQUIRE(!blackwall::runtime::BootReportArmedForFault());
    const std::string fault_json = ReadText(path);
    BootReport loaded;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(fault_json, &loaded, &error));
    SX_REQUIRE(loaded.exit_class == BootExitClass::GuestFault);
    SX_REQUIRE(loaded.fault_class == "access-violation");
    SX_REQUIRE(loaded.fault == "guest access-violation (0xC0000005)");
    SX_REQUIRE(!Contains(fault_json, "4321"));
    SX_REQUIRE(!Contains(fault_json, "140000000"));
    // A second fault after the observer disarmed changes nothing.
    blackwall::runtime::BootReportCrashObserver(CrashFaultInfo{0xC0000409u, 0x1000u});
    SX_REQUIRE(ReadText(path) == fault_json);
    blackwall::runtime::DisarmBootReportForFault();
    std::remove(path.c_str());
}

void TestDeviceRemovalBootReportFields() {
    // Issue #837: no removal leaves the device-lost flag false, the reason none
    // and the clean exit class untouched.
    BootReport healthy = CleanReportFixture();
    blackwall::runtime::ApplyBootDeviceRemoval(&healthy, 0);
    SX_REQUIRE(!healthy.device_lost);
    SX_REQUIRE(healthy.device_lost_reason == "none");
    SX_REQUIRE(healthy.exit_class == BootExitClass::Clean);
    SX_REQUIRE(!blackwall::runtime::BootCodeNamesDeviceLost(0));

    // Every host removal reason maps to its report name and a non-clean exit
    // class, and the document carries both.
    struct RemovalCase {
        int32_t hresult;
        const char* reason;
    };
    const RemovalCase cases[] = {
        {static_cast<int32_t>(0x887A0005u), "removed"},
        {static_cast<int32_t>(0x887A0006u), "hung"},
        {static_cast<int32_t>(0x887A0007u), "reset"},
        {static_cast<int32_t>(0x887A0020u), "driver-internal-error"},
        {static_cast<int32_t>(0x1234u), "unknown"},
    };
    for (const RemovalCase& item : cases) {
        BootReport report = CleanReportFixture();
        blackwall::runtime::ApplyBootDeviceRemoval(&report, item.hresult);
        SX_REQUIRE(report.device_lost);
        SX_REQUIRE(report.device_lost_reason == item.reason);
        SX_REQUIRE(report.exit_class == BootExitClass::HostFault);
        const std::string json = blackwall::runtime::FormatBootReportJson(report);
        SX_REQUIRE(Contains(json, "\"device_lost\": true"));
        SX_REQUIRE(Contains(json, "\"device_lost_reason\": \"" + std::string(item.reason) + "\""));
        SX_REQUIRE(Contains(json, "\"exit_class\": \"host-fault\""));
    }

    // A report that already carries a non-clean class keeps its class.
    BootReport guest = CleanReportFixture();
    guest.exit_class = BootExitClass::GuestFault;
    blackwall::runtime::ApplyBootDeviceRemoval(&guest, static_cast<int32_t>(0x887A0005u));
    SX_REQUIRE(guest.device_lost);
    SX_REQUIRE(guest.device_lost_reason == "removed");
    SX_REQUIRE(guest.exit_class == BootExitClass::GuestFault);

    // Issue #1104: the published removal-latch page feeds ApplyBootDeviceRemoval
    // without overwriting the first reason, and a clean reset leaves the boot
    // report healthy.
    blackwall::gpu::ResetDeviceRemovalState();
    blackwall::gpu::DeviceRemovalStateFixed latched;
    blackwall::gpu::ReadDeviceRemovalStateFixed(&latched);
    SX_REQUIRE(latched.readable);
    SX_REQUIRE(!latched.removed);
    SX_REQUIRE(latched.hresult == 0);
    BootReport from_clean_latch = CleanReportFixture();
    if (latched.readable && latched.removed) {
        blackwall::runtime::ApplyBootDeviceRemoval(&from_clean_latch, latched.hresult);
    }
    SX_REQUIRE(!from_clean_latch.device_lost);
    SX_REQUIRE(from_clean_latch.device_lost_reason == "none");
    SX_REQUIRE(from_clean_latch.exit_class == BootExitClass::Clean);

    blackwall::gpu::PublishDeviceRemoval(static_cast<int32_t>(0x887A0005u));
    blackwall::gpu::PublishDeviceRemoval(static_cast<int32_t>(0x887A0006u));
    blackwall::gpu::ReadDeviceRemovalStateFixed(&latched);
    SX_REQUIRE(latched.readable);
    SX_REQUIRE(latched.removed);
    SX_REQUIRE(latched.hresult == static_cast<int32_t>(0x887A0005u));
    BootReport from_latch = CleanReportFixture();
    blackwall::runtime::ApplyBootDeviceRemoval(&from_latch, latched.hresult);
    const std::string latched_json = blackwall::runtime::FormatBootReportJson(from_latch);
    BootReport latched_parsed;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(latched_json, &latched_parsed, &error));
    SX_REQUIRE(latched_parsed.device_lost);
    SX_REQUIRE(latched_parsed.device_lost_reason == "removed");
    SX_REQUIRE(latched_parsed.exit_class == BootExitClass::HostFault);
    blackwall::gpu::ResetDeviceRemovalState();
}

// Issue #1223: the COM cache-record counters a first removal carried ride into
// the boot report and the diagnose report, while an older report without the
// five keys parses unchanged and leaves every counter at zero.
void TestDeviceRemovalComCacheCounters() {
    BootReport report;
    report.exit_class = BootExitClass::HostFault;
    report.device_lost = true;
    report.device_lost_reason = "removed";
    report.device_removal.present = true;
    report.device_removal.tracked_gpu_bytes = 0x1000u;
    report.device_removal.com_created = 11u;
    report.device_removal.com_reused = 7u;
    report.device_removal.com_resident = 4u;
    report.device_removal.com_swept = 2u;
    report.device_removal.com_ceiling_refused = 1u;
    const std::string json = blackwall::runtime::FormatBootReportJson(report);
    SX_REQUIRE(Contains(json, "\"com_created\": 11"));
    SX_REQUIRE(Contains(json, "\"com_reused\": 7"));
    SX_REQUIRE(Contains(json, "\"com_resident\": 4"));
    SX_REQUIRE(Contains(json, "\"com_swept\": 2"));
    SX_REQUIRE(Contains(json, "\"com_ceiling_refused\": 1"));
    BootReport parsed;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(json, &parsed, &error));
    SX_REQUIRE(parsed.device_removal.present);
    SX_REQUIRE(parsed.device_removal.com_created == 11u);
    SX_REQUIRE(parsed.device_removal.com_reused == 7u);
    SX_REQUIRE(parsed.device_removal.com_resident == 4u);
    SX_REQUIRE(parsed.device_removal.com_swept == 2u);
    SX_REQUIRE(parsed.device_removal.com_ceiling_refused == 1u);

    // An older report whose removal object carries none of the new keys parses
    // unchanged and reads every counter as zero.
    const char* const kOldReport =
        "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"host-fault\","
        "\"device_lost\":true,\"device_lost_reason\":\"removed\","
        "\"device_removal\":{\"tracked_gpu_bytes\":4096,\"gpu_budget_bytes\":0,"
        "\"gpu_usage_bytes\":0,\"peak_commit_bytes\":0,\"rss_bytes\":0,"
        "\"frames_presented\":0,\"in_flight_compiles\":0,\"ms_since_boot\":0,"
        "\"compiles_created\":0}}";
    BootReport old_parsed;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(kOldReport, &old_parsed, &error));
    SX_REQUIRE(old_parsed.device_removal.present);
    SX_REQUIRE(old_parsed.device_removal.tracked_gpu_bytes == 4096u);
    SX_REQUIRE(old_parsed.device_removal.com_created == 0u);
    SX_REQUIRE(old_parsed.device_removal.com_reused == 0u);
    SX_REQUIRE(old_parsed.device_removal.com_resident == 0u);
    SX_REQUIRE(old_parsed.device_removal.com_swept == 0u);
    SX_REQUIRE(old_parsed.device_removal.com_ceiling_refused == 0u);

    // The diagnose finding and JSON name the same five counters.
    blackwall::diagnose::DiagnoseOptions options;
    options.package = "synthetic";
    blackwall::diagnose::BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = 0;
    outcome.wall_ms = 900;
    blackwall::diagnose::ArtifactSummary artifacts;
    artifacts.boot_report = json;
    const blackwall::diagnose::DiagnoseReport diagnosed =
        blackwall::diagnose::BuildDiagnoseReport("", options, outcome, artifacts);
    SX_REQUIRE(diagnosed.boot_report.present);
    SX_REQUIRE(diagnosed.boot_report.removal_com_created == 11u);
    SX_REQUIRE(diagnosed.boot_report.removal_com_reused == 7u);
    SX_REQUIRE(diagnosed.boot_report.removal_com_resident == 4u);
    SX_REQUIRE(diagnosed.boot_report.removal_com_swept == 2u);
    SX_REQUIRE(diagnosed.boot_report.removal_com_ceiling_refused == 1u);
    const std::string diagnose_json = blackwall::diagnose::FormatDiagnoseJson(diagnosed);
    SX_REQUIRE(Contains(diagnose_json, "\"com_created\":11"));
    SX_REQUIRE(Contains(diagnose_json, "\"com_reused\":7"));
    SX_REQUIRE(Contains(diagnose_json, "\"com_resident\":4"));
    SX_REQUIRE(Contains(diagnose_json, "\"com_swept\":2"));
    SX_REQUIRE(Contains(diagnose_json, "\"com_ceiling_refused\":1"));
    const std::string diagnose_markdown =
        blackwall::diagnose::FormatDiagnoseMarkdown(diagnosed);
    SX_REQUIRE(Contains(diagnose_markdown,
                        "com_created=11 com_reused=7 com_resident=4 com_swept=2 "
                        "com_ceiling_refused=1"));
}

// Issue #1207: the swapchain outcome page feeds the additive `swapchain`
// object of the boot report. A synthetic refused chain reports its failure
// token and a not-attempted present, a created chain reports its size, format
// and first present attempt, and a report with no attempt writes no member.
void TestBootReportSwapchainOutcome() {
    BootReport clean = CleanReportFixture();
    const std::string clean_json = blackwall::runtime::FormatBootReportJson(clean);
    SX_REQUIRE(!Contains(clean_json, "swapchain"));
    BootReport parsed;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(clean_json, &parsed, &error));
    SX_REQUIRE(!parsed.swapchain.present);

    // The public tokens the report writes for each page result.
    SX_REQUIRE(std::string(blackwall::gpu::SwapchainCreateOutcomeToken(
                   static_cast<int32_t>(blackwall::gpu::SwapchainCreateOutcome::kNotAttempted))) ==
               "not-attempted");
    SX_REQUIRE(std::string(blackwall::gpu::SwapchainCreateOutcomeToken(
                   static_cast<int32_t>(blackwall::gpu::SwapchainCreateOutcome::kCreated))) == "ok");
    SX_REQUIRE(std::string(blackwall::gpu::SwapchainCreateOutcomeToken(
                   static_cast<int32_t>(blackwall::gpu::SwapchainCreateOutcome::kNoWindow))) ==
               "no-window");
    SX_REQUIRE(std::string(blackwall::gpu::SwapchainCreateOutcomeToken(
                   static_cast<int32_t>(blackwall::gpu::SwapchainCreateOutcome::kNoFactory))) ==
               "no-factory");
    SX_REQUIRE(std::string(blackwall::gpu::SwapchainCreateOutcomeToken(
                   static_cast<int32_t>(blackwall::gpu::SwapchainCreateOutcome::kCreateFailed))) ==
               "create-failed");

    // A never-attempted outcome leaves the report unchanged.
    BootReport untouched = CleanReportFixture();
    blackwall::runtime::BootSwapchainOutcome absent;
    blackwall::runtime::ApplyBootSwapchainOutcome(&untouched, absent);
    SX_REQUIRE(!Contains(blackwall::runtime::FormatBootReportJson(untouched), "swapchain"));

    // A synthetic refused swapchain: the failure token and no present attempt.
    blackwall::gpu::ResetSwapchainOutcome();
    blackwall::gpu::SwapchainOutcome refused;
    refused.attempted = true;
    refused.created = false;
    refused.result = blackwall::gpu::SwapchainCreateOutcome::kCreateFailed;
    refused.width = 1920;
    refused.height = 1080;
    refused.format = 28;
    blackwall::gpu::PublishSwapchainOutcome(refused);
    blackwall::gpu::SwapchainOutcomeFixed page;
    blackwall::gpu::ReadSwapchainOutcomeFixed(&page);
    SX_REQUIRE(page.readable);
    SX_REQUIRE(page.attempted);
    SX_REQUIRE(!page.created);
    SX_REQUIRE(page.result ==
               static_cast<int32_t>(blackwall::gpu::SwapchainCreateOutcome::kCreateFailed));
    SX_REQUIRE(page.width == 1920);
    SX_REQUIRE(page.height == 1080);
    SX_REQUIRE(page.format == 28);
    SX_REQUIRE(!page.present_attempted);

    BootReport refused_report = CleanReportFixture();
    blackwall::runtime::BootSwapchainOutcome refused_outcome;
    refused_outcome.present = true;
    refused_outcome.created = page.created;
    refused_outcome.result = blackwall::gpu::SwapchainCreateOutcomeToken(page.result);
    refused_outcome.width = page.width;
    refused_outcome.height = page.height;
    refused_outcome.format = page.format;
    refused_outcome.present_attempted = page.present_attempted;
    blackwall::runtime::ApplyBootSwapchainOutcome(&refused_report, refused_outcome);
    const std::string refused_json = blackwall::runtime::FormatBootReportJson(refused_report);
    SX_REQUIRE(Contains(refused_json, "\"swapchain\": {"));
    SX_REQUIRE(Contains(refused_json, "\"created\": false"));
    SX_REQUIRE(Contains(refused_json, "\"result\": \"create-failed\""));
    SX_REQUIRE(Contains(refused_json, "\"width\": 1920"));
    SX_REQUIRE(Contains(refused_json, "\"height\": 1080"));
    SX_REQUIRE(Contains(refused_json, "\"format\": 28"));
    SX_REQUIRE(Contains(refused_json, "\"present_attempted\": false"));
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(refused_json, &parsed, &error));
    SX_REQUIRE(parsed.swapchain.present);
    SX_REQUIRE(!parsed.swapchain.created);
    SX_REQUIRE(parsed.swapchain.result == "create-failed");
    SX_REQUIRE(parsed.swapchain.width == 1920);
    SX_REQUIRE(parsed.swapchain.height == 1080);
    SX_REQUIRE(parsed.swapchain.format == 28);
    SX_REQUIRE(!parsed.swapchain.present_attempted);

    // A later publish keeps the first outcome; a created chain reports its
    // size and format after a fresh reset, then its first present attempt.
    blackwall::gpu::PublishSwapchainOutcome(refused);
    blackwall::gpu::ReadSwapchainOutcomeFixed(&page);
    SX_REQUIRE(!page.created);
    blackwall::gpu::ResetSwapchainOutcome();
    blackwall::gpu::SwapchainOutcome created;
    created.attempted = true;
    created.created = true;
    created.result = blackwall::gpu::SwapchainCreateOutcome::kCreated;
    created.width = 1280;
    created.height = 720;
    created.format = 28;
    blackwall::gpu::PublishSwapchainOutcome(created);
    blackwall::gpu::PublishSwapchainPresentAttempt();
    blackwall::gpu::ReadSwapchainOutcomeFixed(&page);
    SX_REQUIRE(page.attempted);
    SX_REQUIRE(page.created);
    SX_REQUIRE(page.width == 1280);
    SX_REQUIRE(page.height == 720);
    SX_REQUIRE(page.format == 28);
    SX_REQUIRE(page.present_attempted);

    BootReport created_report = CleanReportFixture();
    blackwall::runtime::BootSwapchainOutcome created_outcome;
    created_outcome.present = true;
    created_outcome.created = page.created;
    created_outcome.result = blackwall::gpu::SwapchainCreateOutcomeToken(page.result);
    created_outcome.width = page.width;
    created_outcome.height = page.height;
    created_outcome.format = page.format;
    created_outcome.present_attempted = page.present_attempted;
    blackwall::runtime::ApplyBootSwapchainOutcome(&created_report, created_outcome);
    const std::string created_json = blackwall::runtime::FormatBootReportJson(created_report);
    SX_REQUIRE(Contains(created_json, "\"created\": true"));
    SX_REQUIRE(Contains(created_json, "\"result\": \"ok\""));
    SX_REQUIRE(Contains(created_json, "\"width\": 1280"));
    SX_REQUIRE(Contains(created_json, "\"height\": 720"));
    SX_REQUIRE(Contains(created_json, "\"format\": 28"));
    SX_REQUIRE(Contains(created_json, "\"present_attempted\": true"));
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(created_json, &parsed, &error));
    SX_REQUIRE(parsed.swapchain.present);
    SX_REQUIRE(parsed.swapchain.created);
    SX_REQUIRE(parsed.swapchain.result == "ok");
    SX_REQUIRE(parsed.swapchain.width == 1280);
    SX_REQUIRE(parsed.swapchain.height == 720);
    SX_REQUIRE(parsed.swapchain.format == 28);
    SX_REQUIRE(parsed.swapchain.present_attempted);

    // A wrong-typed member is refused like every other known member.
    const std::string wrong_type = ReplaceOnce(
        clean_json, "\"device_lost\": false",
        "\"device_lost\": false,\n  \"swapchain\": true");
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(wrong_type, &parsed, &error));
    SX_REQUIRE(Contains(error, "swapchain"));
    blackwall::gpu::ResetSwapchainOutcome();
}

#if defined(_WIN32)
struct ProcessResult {
    bool started = false;
    unsigned long exit_code = 1;
    std::string output;
    std::string leaked_letters;  // mappings the child left behind and the harness removed
};

std::string LowerAscii(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

std::string TrimTargetEnds(std::string value) {
    while (value.size() > 3 && (value.back() == '\\' || value.back() == '/')) {
        value.pop_back();
    }
    return value;
}

// A mapping target has to be compared in canonical absolute form. The package
// argument built by PackagePath mixes separators (CMAKE_BINARY_DIR uses forward
// slashes, path appends with backslashes), while QueryDosDeviceA reports the
// target the runtime mapped, std::filesystem::absolute().string(), which is all
// backslashes. Resolve the long name and the absolute path, fold every
// separator to a backslash, drop trailing separators and compare lowercase, so
// the same folder written two ways compares equal.
std::string NormalizeMappingTarget(const std::string& target) {
    if (target.empty()) return std::string();
    std::error_code ec;
    std::filesystem::path path = std::filesystem::absolute(std::filesystem::path(target), ec);
    if (ec) {
        path = std::filesystem::path(target);
    } else {
        std::error_code canonical_ec;
        const std::filesystem::path canonical =
            std::filesystem::weakly_canonical(path, canonical_ec);
        if (!canonical_ec) path = canonical;
    }
    std::string value = path.lexically_normal().string();
    for (char& c : value) {
        if (c == '/') c = '\\';
    }
    return LowerAscii(TrimTargetEnds(value));
}

bool SameMappingTarget(const std::string& a, const std::string& b) {
    const std::string left = NormalizeMappingTarget(a);
    return !left.empty() && left == NormalizeMappingTarget(b);
}

std::string DriveMarkerPath(char letter) {
    char temp[MAX_PATH + 1] = {};
    const DWORD len = GetTempPathA(MAX_PATH, temp);
    if (len == 0 || len > MAX_PATH) return std::string();
    return std::string(temp) + "blackwall_drive_" + std::string(1, letter) + ".txt";
}

unsigned long ReadDriveMarkerPid(char letter) {
    const std::string marker = DriveMarkerPath(letter);
    if (marker.empty()) return 0;
    std::ifstream file(marker);
    if (!file.good()) return 0;
    std::string line;
    if (!std::getline(file, line)) return 0;
    char* end = nullptr;
    const unsigned long pid = std::strtoul(line.c_str(), &end, 10);
    return end != line.c_str() ? pid : 0;
}

void DeleteDriveMarker(char letter) {
    const std::string marker = DriveMarkerPath(letter);
    if (!marker.empty()) std::remove(marker.c_str());
}

bool QueryMappedTarget(char letter, std::string* target) {
    const char device[3] = {letter, ':', 0};
    char buffer[1024] = {};
    const DWORD len = QueryDosDeviceA(device, buffer, static_cast<DWORD>(sizeof(buffer)));
    if (len == 0) return false;
    std::string value(buffer);
    if (value.size() > 4 && value[0] == '\\' && value[1] == '?' && value[2] == '?' &&
        value[3] == '\\') {
        value = value.substr(4);
    }
    *target = value;
    return true;
}

bool RemoveDosMapping(char letter, const std::string& mapped) {
    const char device[3] = {letter, ':', 0};
    if (DefineDosDeviceA(DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE, device,
                         mapped.c_str()) == 0) {
        const std::string prefixed = "\\??\\" + mapped;
        (void)DefineDosDeviceA(DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE, device,
                               prefixed.c_str());
    }
    std::string still;
    return !QueryMappedTarget(letter, &still);
}

// A killed child cannot release its own package drive mapping. Remove every
// mapping the child left behind (its marker names its pid and the mapping
// targets the package folder) and return the leaked drive letters, so the test
// fails visibly but leaves no stale drive on the host.
std::string ReclaimLeakedChildMappings(const std::string& package_target, unsigned long child_pid) {
    std::string leaked;
    const std::string expected = NormalizeMappingTarget(package_target);
    if (expected.empty() || child_pid == 0) return leaked;
    for (char letter = 'A'; letter <= 'Z'; ++letter) {
        std::string mapped;
        const bool present = QueryMappedTarget(letter, &mapped);
        if (ReadDriveMarkerPid(letter) != child_pid) continue;
        if (present && SameMappingTarget(mapped, expected)) {
            leaked.push_back(letter);
            RemoveDosMapping(letter, mapped);
        }
        std::string still;
        if (!QueryMappedTarget(letter, &still)) {
            DeleteDriveMarker(letter);
        }
    }
    return leaked;
}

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
        const DWORD wait = WaitForSingleObject(pi.hProcess, 180000);
        if (wait == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
        }
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        result.exit_code = static_cast<unsigned long>(exit_code);
        const unsigned long child_pid = static_cast<unsigned long>(pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        const std::string package_target =
            args.size() >= 2 && args[0] == "boot" ? NormalizeMappingTarget(args[1]) : std::string();
        result.leaked_letters = ReclaimLeakedChildMappings(package_target, child_pid);
    }
    result.output = ReadText(log_path);
    return result;
}

std::string RunnerExe() { return BuildPath("blackwall.exe"); }

void TestBootErrorReportCarriesRequestedSwitches() {
    // Review B2: a boot that fails before the mode is resolved still reports
    // the switches the caller requested (--mode child: headless, child process,
    // no import routing, no TLS slot-0 redirect), not the interactive defaults.
    const std::string report_path = TempPath("blackwall_boot_report_runner_boot_error.json");
    const std::string log_path = TempPath("blackwall_boot_report_runner_boot_error.log");
    std::remove(report_path.c_str());
    const std::string missing_package =
        (std::filesystem::path(TempPath("blackwall_boot_report_no_such_package"))).string();
    const ProcessResult failed = RunProcess(
        RunnerExe(),
        {"boot", missing_package, "--mode", "child", "--warp", "--report", report_path},
        log_path);
    SX_REQUIRE(failed.started);
    SX_REQUIRE(failed.exit_code == 1);
    const std::string text = ReadText(report_path);
    BootReport report;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
    SX_REQUIRE(report.exit_class == BootExitClass::BootError);
    SX_REQUIRE(report.switches.headless);
    SX_REQUIRE(!report.switches.in_process);
    SX_REQUIRE(!report.switches.import_routing);
    SX_REQUIRE(!report.switches.tls_slot0_redirect);
    SX_REQUIRE(report.switches.prefer_warp);
    SX_REQUIRE(!Contains(text, "no_such_package"));
    std::remove(report_path.c_str());
    std::remove(log_path.c_str());

    // In-process: explicit config overrides reach the report of a boot that
    // fails at the earliest stage.
    blackwall::EmulatorConfig config;
    config.report_path = TempPath("blackwall_boot_report_inproc_boot_error.json");
    config.headless = false;
    config.in_process = false;
    config.import_routing = false;
    config.tls_slot0_redirect = false;
    std::remove(config.report_path.c_str());
    blackwall::Emulator emulator(config);
    const blackwall::Status status = emulator.BootPackage(missing_package);
    SX_REQUIRE(!status.ok());
    SX_REQUIRE(emulator.LastBootReportStatus().ok());
    const BootReport& inproc = emulator.LastBootReport();
    SX_REQUIRE(inproc.exit_class == BootExitClass::BootError);
    SX_REQUIRE(!inproc.switches.headless);
    SX_REQUIRE(!inproc.switches.in_process);
    SX_REQUIRE(!inproc.switches.import_routing);
    SX_REQUIRE(!inproc.switches.tls_slot0_redirect);
    SX_REQUIRE(std::filesystem::exists(config.report_path));
    std::remove(config.report_path.c_str());

    // In-process: a package that inspects cleanly but targets a non-native
    // device family exits on the early non-native return and still reports the
    // switches the caller requested through EmulatorConfig.
    const std::string nonnative_dir = TempPath("blackwall_boot_report_nonnative_package");
    std::error_code ec;
    std::filesystem::remove_all(nonnative_dir, ec);
    std::filesystem::create_directories(nonnative_dir);
    const std::filesystem::path source_package = PackagePath("default_boot_probe");
    std::filesystem::copy_file(
        source_package / "default_boot_probe.exe",
        std::filesystem::path(nonnative_dir) / "default_boot_probe.exe",
        std::filesystem::copy_options::overwrite_existing);
    const std::string nonnative_config_text = ReplaceOnce(
        ReadText((source_package / "MicrosoftGame.Config").string()),
        "TargetDeviceFamilyForXboxOne=\"XboxGen9\"",
        "TargetDeviceFamilyForXboxOne=\"XboxOneGen9Aware\"");
    {
        std::ofstream nonnative_config_file(
            std::filesystem::path(nonnative_dir) / "MicrosoftGame.Config",
            std::ios::binary);
        nonnative_config_file << nonnative_config_text;
        SX_REQUIRE(nonnative_config_file.good());
    }
    blackwall::EmulatorConfig nonnative_config;
    nonnative_config.report_path = TempPath("blackwall_boot_report_inproc_nonnative.json");
    nonnative_config.headless = true;
    nonnative_config.in_process = true;
    nonnative_config.import_routing = true;
    nonnative_config.tls_slot0_redirect = true;
    std::remove(nonnative_config.report_path.c_str());
    blackwall::Emulator nonnative_emulator(nonnative_config);
    const blackwall::Status nonnative_status = nonnative_emulator.BootPackage(nonnative_dir);
    SX_REQUIRE(!nonnative_status.ok());
    SX_REQUIRE(nonnative_status.code == blackwall::StatusCode::UnsupportedFormat);
    SX_REQUIRE(nonnative_emulator.LastBootReportStatus().ok());
    const BootReport& nonnative = nonnative_emulator.LastBootReport();
    SX_REQUIRE(nonnative.exit_class == BootExitClass::BootError);
    SX_REQUIRE(nonnative.switches.headless);
    SX_REQUIRE(nonnative.switches.in_process);
    SX_REQUIRE(nonnative.switches.import_routing);
    SX_REQUIRE(nonnative.switches.tls_slot0_redirect);
    SX_REQUIRE(std::filesystem::exists(nonnative_config.report_path));
    std::remove(nonnative_config.report_path.c_str());
    std::filesystem::remove_all(nonnative_dir, ec);
}

void TestUnwritablePathKeepsBootResult() {
    // In-process: a clean boot with an unwritable report path still returns the
    // boot result (ok) and names the report failure in its own status.
    blackwall::EmulatorConfig config;
    config.report_path =
        (std::filesystem::path(TempPath("blackwall_boot_report_no_such_dir")) / "report.json")
            .string();
    config.headless = true;
    config.prefer_warp = true;
    blackwall::Emulator emulator(config);
    const blackwall::Status status = emulator.BootPackage(PackagePath("default_boot_probe"));
    SX_REQUIRE(status.ok());
    SX_REQUIRE(!emulator.LastBootReportStatus().ok());
    SX_REQUIRE(emulator.LastBootReport().exit_class == BootExitClass::Clean);
    SX_REQUIRE(emulator.LastBootReport().frames.presented >= 1);
    SX_REQUIRE(!std::filesystem::exists(config.report_path));
}

void TestCleanSyntheticBootThroughRunner() {
    const std::string report_path = TempPath("blackwall_boot_report_runner_clean.json");
    const std::string log_path = TempPath("blackwall_boot_report_runner_clean.log");
    std::remove(report_path.c_str());
    const ProcessResult clean = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--headless", "--warp", "--report", report_path},
        log_path);
    SX_REQUIRE(clean.started);
    if (clean.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] clean boot output:\n%s\n", clean.output.c_str());
    }
    SX_REQUIRE(clean.exit_code == 0);
    // A clean boot releases its package mapping through the scope guard; the
    // harness must not have had to remove a leaked letter.
    SX_REQUIRE(clean.leaked_letters.empty());
    SX_REQUIRE(Contains(clean.output, "Guest exited cleanly"));
    // Issue #617: with BLACKWALL_FRAME_STALL_MS unset the watchdog is off and
    // prints nothing.
    SX_REQUIRE(!Contains(clean.output, "[Blackwall][frame-stall]"));
    const std::string text = ReadText(report_path);
    BootReport report;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
    SX_REQUIRE(report.schema == "blackwall.boot-report/1");
    SX_REQUIRE(report.exit_class == BootExitClass::Clean);
    SX_REQUIRE(report.frames.presented >= 1);
    SX_REQUIRE(!report.device_lost);
    SX_REQUIRE(report.fault_class == "none");
    SX_REQUIRE(report.fault.empty());
    SX_REQUIRE(report.switches.headless);
    SX_REQUIRE(report.switches.in_process);
    SX_REQUIRE(report.switches.prefer_warp);
    bool saw_inspect = false;
    bool saw_guest = false;
    for (const auto& stage : report.stages) {
        if (stage.stage == "inspect") saw_inspect = true;
        if (stage.stage == "guest") saw_guest = true;
    }
    SX_REQUIRE(saw_inspect);
    SX_REQUIRE(saw_guest);
    // Issue #1208: a clean run reports its final stage mark.
    SX_REQUIRE(report.last_stage == "first present");
    SX_REQUIRE(Contains(text, "\"last_stage\": \"first present\""));
    // No package name, package path, binary directory or guest address.
    SX_REQUIRE(!Contains(text, "default_boot_probe"));
    SX_REQUIRE(!Contains(text, BLACKWALL_BINARY_DIR));
    SX_REQUIRE(!Contains(text, "0x1400"));
    std::remove(report_path.c_str());

    // An unwritable report path fails loudly (exit 2) and keeps the clean
    // boot's own message; the boot itself succeeded.
    const std::string unwritable =
        (std::filesystem::path(TempPath("blackwall_boot_report_no_such_dir")) / "report.json")
            .string();
    const ProcessResult failed = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--headless", "--warp", "--report", unwritable},
        log_path);
    SX_REQUIRE(failed.started);
    SX_REQUIRE(failed.exit_code == 2);
    SX_REQUIRE(failed.leaked_letters.empty());
    SX_REQUIRE(Contains(failed.output, "Boot report not written"));
    SX_REQUIRE(Contains(failed.output, "Guest exited cleanly"));
    SX_REQUIRE(!std::filesystem::exists(unwritable));

    // A --report with no path is refused before the boot starts.
    const ProcessResult missing =
        RunProcess(RunnerExe(), {"boot", PackagePath("default_boot_probe"), "--report"}, log_path);
    SX_REQUIRE(missing.started);
    SX_REQUIRE(missing.exit_code == 1);
    SX_REQUIRE(Contains(missing.output, "--report needs a path"));
    std::remove(log_path.c_str());
}

void TestFrameStallWatchdogThroughRunner() {
    // Issue #617: a synthetic guest that presents one frame and then sleeps,
    // booted in-process with the frame-stall switch armed, ends with the named
    // report block, the report file, the stall exit code and a boot report
    // whose exit class is `stall`.
    const std::string report_path = TempPath("blackwall_boot_report_runner_stall.json");
    const std::string evidence_path = TempPath("blackwall_boot_report_runner_stall.evidence.json");
    const std::string stall_path = TempPath("blackwall_frame_stall_runner_report.txt");
    const std::string log_path = TempPath("blackwall_boot_report_runner_stall.log");
    std::remove(report_path.c_str());
    std::remove(evidence_path.c_str());
    std::remove(stall_path.c_str());
    _putenv_s("BLACKWALL_FRAME_STALL_MS", "200");
    _putenv_s("BLACKWALL_FRAME_STALL_GRACE_MS", "0");
    _putenv_s("BLACKWALL_FRAME_STALL_REPORT", stall_path.c_str());
    const ProcessResult stalled = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("stall_probe"), "--headless", "--warp", "--report", report_path,
         "--evidence-out", evidence_path, "--evidence-tier", "30fps"},
        log_path);
    _putenv_s("BLACKWALL_FRAME_STALL_MS", "");
    _putenv_s("BLACKWALL_FRAME_STALL_GRACE_MS", "");
    _putenv_s("BLACKWALL_FRAME_STALL_REPORT", "");
    SX_REQUIRE(stalled.started);
    SX_REQUIRE(stalled.exit_code ==
               static_cast<unsigned long>(blackwall::runtime::kFrameStallExitCode));
    // The TerminateProcess stall exit must release the package drive mapping
    // before the process dies; no stale mapping may remain for the harness to
    // clean up.
    SX_REQUIRE(stalled.leaked_letters.empty());
    SX_REQUIRE(Contains(stalled.output, "[Blackwall][frame-stall] armed"));
    SX_REQUIRE(Contains(stalled.output, "[Blackwall][frame-stall] FRAME STALL"));
    SX_REQUIRE(Contains(stalled.output, "frames_presented="));
    SX_REQUIRE(Contains(stalled.output, "pipeline_compiles_in_flight="));
    SX_REQUIRE(Contains(stalled.output, "shim_result_ring:"));
    SX_REQUIRE(Contains(stalled.output, "thread_dump:"));

    const std::string stall_text = ReadText(stall_path);
    SX_REQUIRE(Contains(stall_text, "[Blackwall][frame-stall] FRAME STALL"));
    SX_REQUIRE(Contains(stall_text, "[Blackwall][frame-stall] end"));
    SX_REQUIRE(!Contains(stall_text, BLACKWALL_BINARY_DIR));
    SX_REQUIRE(!Contains(stall_text, "stall_probe"));
    SX_REQUIRE(!Contains(stall_text, ":\\"));
    std::remove(stall_path.c_str());

    const std::string text = ReadText(report_path);
    BootReport report;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
    SX_REQUIRE(report.exit_class == BootExitClass::Stall);
    SX_REQUIRE(Contains(text, "\"exit_class\": \"stall\""));
    // Issue #794: the watchdog starts before the guest call, so on WARP the
    // first present can land after the 200 ms stall window; the watchdog then
    // reports zero frames presented instead of one. The race decides whether
    // the count is 0 or 1, so do not require at least one. The probe presents
    // exactly one frame, so neither the watchdog's own block nor the boot
    // report's frame count can exceed one, and the exit class above is the
    // field the watchdog owns on every host.
    const uint64_t block_frames = UnsignedFieldValue(stalled.output, "frames_presented=");
    SX_REQUIRE(block_frames <= 1);
    SX_REQUIRE(report.frames.presented <= 1);
    SX_REQUIRE(!report.device_lost);
    SX_REQUIRE(!Contains(text, "stall_probe"));
    SX_REQUIRE(!Contains(text, BLACKWALL_BINARY_DIR));
    // Issue #925: the stall watchdog hook flushes the live evidence session
    // before TerminateProcess with the stall class and the shared page frame
    // count, so the record fails no_fatal_fault naming stall.
    SX_REQUIRE(std::filesystem::exists(evidence_path));
    if (std::filesystem::exists(evidence_path)) {
        const std::string record = ReadText(evidence_path);
        SX_REQUIRE(Contains(record, "\"exit_class\":\"stall\""));
        SX_REQUIRE(Contains(record, "\"frames_presented\":" +
                                    std::to_string(report.frames.presented)));
        const auto verdict = blackwall::bench::VerifyPlayabilityEvidence(record);
        SX_REQUIRE(verdict.error.empty());
        const auto* row =
            verdict.Find(blackwall::bench::PlayabilityCriterion::NoFatalFault);
        SX_REQUIRE(row != nullptr && !row->passed);
        SX_REQUIRE(Contains(row->detail, "stall"));
    }
    std::remove(evidence_path.c_str());
    std::remove(report_path.c_str());
    std::remove(log_path.c_str());
}

void TestChildRunStatePageThroughRunner() {
    // Issue #747: the child-process run-state page. A child that presents three
    // frames reports frames.presented equal to three; a child that loaded the
    // shim and presented nothing reports a ready page with zero frames; a child
    // that stops presenting past the armed stall window exits 86 with a stall
    // boot report and diagnose classifies the run as a stall.
    const std::string log_path = TempPath("blackwall_boot_report_child_run_state.log");
    const std::string report_path = TempPath("blackwall_boot_report_child_run_state.json");

    std::remove(report_path.c_str());
    _putenv_s("BLACKWALL_MAX_FRAMES", "3");
    const ProcessResult three = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--mode", "child", "--headless", "--warp",
         "--report", report_path},
        log_path);
    _putenv_s("BLACKWALL_MAX_FRAMES", "");
    SX_REQUIRE(three.started);
    if (three.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] child three-frame output:\n%s\n",
                     three.output.c_str());
    }
    SX_REQUIRE(three.exit_code == 0);
    SX_REQUIRE(Contains(three.output, "[Blackwall][child-run-state] present=yes"));
    SX_REQUIRE(Contains(three.output, "frames_presented=3"));
    BootReport three_report;
    std::string error;
    const std::string three_text = ReadText(report_path);
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(three_text, &three_report, &error));
    SX_REQUIRE(three_report.exit_class == BootExitClass::Clean);
    SX_REQUIRE(three_report.frames.presented == 3);
    SX_REQUIRE(three_report.frames.refused == 0);
    SX_REQUIRE(!Contains(three_text, "default_boot_probe"));
    std::remove(report_path.c_str());

    // A child that created a device and presented nothing is a measured zero.
    std::remove(report_path.c_str());
    const ProcessResult silent = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("silent_probe"), "--mode", "child", "--headless", "--warp",
         "--report", report_path},
        log_path);
    SX_REQUIRE(silent.started);
    SX_REQUIRE(silent.exit_code == 0);
    SX_REQUIRE(Contains(silent.output, "[Blackwall][child-run-state] present=yes"));
    SX_REQUIRE(Contains(silent.output, "frames_presented=0"));
    BootReport silent_report;
    const std::string silent_text = ReadText(report_path);
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(silent_text, &silent_report, &error));
    SX_REQUIRE(silent_report.exit_class == BootExitClass::Clean);
    SX_REQUIRE(silent_report.frames.presented == 0);
    std::remove(report_path.c_str());

    // A child that stops presenting past the armed stall window exits 86.
    // Issue #759: the watchdog's controlled exit is a clean exit for the
    // unclean-end marker in child mode too, so a stale marker is read and the
    // marker this run writes is deleted by the child stall exit hook.
    const std::string unclean_dir =
        (std::filesystem::temp_directory_path() / "blackwall_boot_report_child_unclean_dir")
            .string();
    {
        std::error_code ec;
        std::filesystem::remove_all(unclean_dir, ec);
        std::filesystem::create_directories(unclean_dir, ec);
        SX_REQUIRE(!ec);
    }
    const std::string marker_path =
        (std::filesystem::path(unclean_dir) / blackwall::runtime::kUncleanEndMarkerFileName)
            .string();
    {
        std::ofstream out(marker_path, std::ios::binary | std::ios::trunc);
        SX_REQUIRE(out.is_open());
        out << "schema=blackwall.unclean-end/1\n"
            << "boot_id=0x0011223344556677\n"
            << "started_unix_ms=1797654000123\n"
            << "safe_mode=0\n";
        SX_REQUIRE(out.good());
    }
    SX_REQUIRE(std::filesystem::exists(marker_path));
    const std::string stall_path = TempPath("blackwall_frame_stall_child_report.txt");
    std::remove(report_path.c_str());
    std::remove(stall_path.c_str());
    _putenv_s("BLACKWALL_UNCLEAN_END_DIR", unclean_dir.c_str());
    _putenv_s("BLACKWALL_FRAME_STALL_MS", "1000");
    _putenv_s("BLACKWALL_FRAME_STALL_GRACE_MS", "0");
    _putenv_s("BLACKWALL_FRAME_STALL_REPORT", stall_path.c_str());
    const ProcessResult stalled = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("stall_probe"), "--mode", "child", "--headless", "--warp",
         "--report", report_path},
        log_path);
    _putenv_s("BLACKWALL_UNCLEAN_END_DIR", "");
    _putenv_s("BLACKWALL_FRAME_STALL_MS", "");
    _putenv_s("BLACKWALL_FRAME_STALL_GRACE_MS", "");
    _putenv_s("BLACKWALL_FRAME_STALL_REPORT", "");
    SX_REQUIRE(stalled.started);
    SX_REQUIRE(stalled.exit_code ==
               static_cast<unsigned long>(blackwall::runtime::kFrameStallExitCode));
    // The stall exit terminates the child and releases the package drive
    // mapping; no stale mapping and no unclean-end marker may remain.
    SX_REQUIRE(stalled.leaked_letters.empty());
    SX_REQUIRE(!std::filesystem::exists(marker_path));
    SX_REQUIRE(Contains(stalled.output, "[Blackwall][unclean-end] previous run ended abnormally"));
    SX_REQUIRE(Contains(stalled.output, "[Blackwall][frame-stall] armed"));
    SX_REQUIRE(Contains(stalled.output, "[Blackwall][frame-stall] FRAME STALL"));
    const std::string stall_text = ReadText(stall_path);
    SX_REQUIRE(Contains(stall_text, "[Blackwall][frame-stall] FRAME STALL"));
    SX_REQUIRE(Contains(stall_text, "[Blackwall][frame-stall] end"));
    std::remove(stall_path.c_str());
    {
        std::error_code ec;
        std::filesystem::remove_all(unclean_dir, ec);
    }
    BootReport stalled_report;
    const std::string stalled_text = ReadText(report_path);
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(stalled_text, &stalled_report, &error));
    SX_REQUIRE(stalled_report.exit_class == BootExitClass::Stall);
    SX_REQUIRE(stalled_report.frames.presented <= 1);
    SX_REQUIRE(stalled_report.unclean_end.marker_found);

    // diagnose classifies the observed stall exit as a stall while the switch
    // is armed.
    _putenv_s("BLACKWALL_FRAME_STALL_MS", "1000");
    blackwall::diagnose::DiagnoseOptions options;
    options.package = "synthetic";
    blackwall::diagnose::BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = static_cast<int>(stalled.exit_code);
    outcome.wall_ms = 1500;
    outcome.log_path = "boot.log";
    const blackwall::diagnose::ArtifactSummary artifacts;
    const blackwall::diagnose::DiagnoseReport diagnosed =
        blackwall::diagnose::BuildDiagnoseReport(stalled.output, options, outcome, artifacts);
    _putenv_s("BLACKWALL_FRAME_STALL_MS", "");
    SX_REQUIRE(diagnosed.boot_exit_class == "stall");
    bool saw_stall = false;
    for (const auto& finding : diagnosed.findings) {
        if (finding.kind == "stall") saw_stall = true;
    }
    SX_REQUIRE(saw_stall);
    std::remove(report_path.c_str());
    std::remove(log_path.c_str());
}

// Issue #926: a child boot's evidence record is finalized by the parent after
// the child is reaped. A child that exits zero leaves a record whose exit
// class is clean and which passes no_fatal_fault; a child that exits non-zero
// records guest_exit_nonzero.
void TestChildEvidenceFinalizeThroughRunner() {
    const std::string log_path = TempPath("blackwall_boot_report_child_evidence.log");
    const std::string record_path = TempPath("blackwall_boot_report_child_evidence.json");
    const auto passed = [](const blackwall::bench::PlayabilityVerdict& verdict,
                           blackwall::bench::PlayabilityCriterion criterion) {
        const auto* row = verdict.Find(criterion);
        return row != nullptr && row->passed;
    };

    std::remove(record_path.c_str());
    _putenv_s("BLACKWALL_MAX_FRAMES", "");
    const ProcessResult clean = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--mode", "child", "--headless", "--warp",
         "--evidence-out", record_path, "--evidence-tier", "30fps"},
        log_path);
    _putenv_s("BLACKWALL_MAX_FRAMES", "");
    SX_REQUIRE(clean.started);
    if (clean.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] child evidence clean output:\n%s\n",
                     clean.output.c_str());
    }
    SX_REQUIRE(clean.exit_code == 0);
    SX_REQUIRE(std::filesystem::exists(record_path));
    {
        const std::string record = ReadText(record_path);
        blackwall::diag::Json doc;
        std::string error;
        SX_REQUIRE(blackwall::diag::Json::Parse(record, &doc, &error));
        const blackwall::diag::Json* boot = doc.Find("boot_report");
        SX_REQUIRE(boot != nullptr);
        const blackwall::diag::Json* exit_class = boot->Find("exit_class");
        SX_REQUIRE(exit_class != nullptr && exit_class->type == blackwall::diag::Json::Type::kString);
        SX_REQUIRE(exit_class->text == "clean");
        SX_REQUIRE(!Contains(record, record_path));
        const blackwall::bench::PlayabilityVerdict verdict =
            blackwall::bench::VerifyPlayabilityEvidence(record);
        SX_REQUIRE(verdict.error.empty());
        SX_REQUIRE(passed(verdict, blackwall::bench::PlayabilityCriterion::Boot));
        SX_REQUIRE(passed(verdict, blackwall::bench::PlayabilityCriterion::NoFatalFault));
    }
    std::remove(record_path.c_str());

    // A child that runs its frame budget out exits 42; the parent reaps it and
    // records guest_exit_nonzero, which fails no_fatal_fault.
    const ProcessResult nonzero = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("unbounded_probe"), "--mode", "child", "--headless", "--warp",
         "--evidence-out", record_path, "--evidence-tier", "30fps"},
        log_path);
    SX_REQUIRE(nonzero.started);
    SX_REQUIRE(nonzero.exit_code == 1);
    SX_REQUIRE(std::filesystem::exists(record_path));
    {
        const std::string record = ReadText(record_path);
        blackwall::diag::Json doc;
        std::string error;
        SX_REQUIRE(blackwall::diag::Json::Parse(record, &doc, &error));
        const blackwall::diag::Json* boot = doc.Find("boot_report");
        SX_REQUIRE(boot != nullptr);
        const blackwall::diag::Json* exit_class = boot->Find("exit_class");
        SX_REQUIRE(exit_class != nullptr && exit_class->type == blackwall::diag::Json::Type::kString);
        SX_REQUIRE(exit_class->text == "guest_exit_nonzero");
        const blackwall::bench::PlayabilityVerdict verdict =
            blackwall::bench::VerifyPlayabilityEvidence(record);
        SX_REQUIRE(verdict.error.empty());
        SX_REQUIRE(!passed(verdict, blackwall::bench::PlayabilityCriterion::NoFatalFault));
    }
    std::remove(record_path.c_str());
    std::remove(log_path.c_str());
}

// Issue #834: the published maximum-frames cap is enforced by the d3d12_xs
// present path. An unbounded synthetic title that ignores BLACKWALL_MAX_FRAMES
// exits cleanly after exactly three presented frames in-process, as a child
// process and under a bounded diagnose boot, with the boot report carrying
// three frames, the clean exit class and the max-frames stop counter; a title
// that still reads the cap works unchanged, and with the switch unset the
// document carries no stop counter. Issue #834 review adds the same title
// presenting on a title-created render thread (in-process, diagnose, matrix)
// and checks the uncapped off-thread run is unchanged, with no unhandled
// exception on the presenting thread.
void TestFrameCapThroughRunner() {
    const std::string report_path = TempPath("blackwall_boot_report_frame_cap.json");
    const std::string evidence_path = TempPath("blackwall_boot_report_frame_cap.evidence.json");
    const std::string log_path = TempPath("blackwall_boot_report_frame_cap.log");
    _putenv_s("BLACKWALL_MAX_FRAMES", "");
    _putenv_s("BLACKWALL_UNBOUNDED_PRESENT_OFF_THREAD", "");

    // In-process: the clean wind-down raises through the guest call and the
    // runner classifies the run Clean with three presented frames.
    std::remove(report_path.c_str());
    const ProcessResult inproc = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("unbounded_probe"), "--headless", "--warp", "--report",
         report_path, "--frames", "3"},
        log_path);
    SX_REQUIRE(inproc.started);
    if (inproc.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] frame cap in-process output:\n%s\n",
                     inproc.output.c_str());
    }
    SX_REQUIRE(inproc.exit_code == 0);
    SX_REQUIRE(inproc.leaked_letters.empty());
    SX_REQUIRE(Contains(inproc.output, "[Blackwall][frame-cap] stop_requested"));
    SX_REQUIRE(Contains(inproc.output, "max_frames=3 frames_presented=3"));
    {
        BootReport report;
        std::string error;
        const std::string text = ReadText(report_path);
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
        SX_REQUIRE(report.exit_class == BootExitClass::Clean);
        SX_REQUIRE(report.frames.presented == 3);
        SX_REQUIRE(report.max_frames_stops == 1);
        SX_REQUIRE(Contains(text, "\"max_frames_stops\": 1"));
        SX_REQUIRE(!report.device_lost);
        SX_REQUIRE(report.fault_class == "none");
        SX_REQUIRE(!Contains(text, "unbounded_probe"));
        SX_REQUIRE(!Contains(text, BLACKWALL_BINARY_DIR));
    }
    std::remove(report_path.c_str());

    // Child process: the shim's clean exit code 0 and the run-state page carry
    // the same three frames and one cap stop. Issue #925: the child frame-cap
    // stop flushes the live evidence session before TerminateProcess, so the
    // record states the clean class and the capped frame count even though no
    // shim unload runs.
    std::remove(evidence_path.c_str());
    const ProcessResult child = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("unbounded_probe"), "--mode", "child", "--headless", "--warp",
         "--report", report_path, "--frames", "3", "--evidence-out", evidence_path,
         "--evidence-tier", "30fps"},
        log_path);
    SX_REQUIRE(child.started);
    if (child.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] frame cap child output:\n%s\n",
                     child.output.c_str());
    }
    SX_REQUIRE(child.exit_code == 0);
    SX_REQUIRE(child.leaked_letters.empty());
    SX_REQUIRE(Contains(child.output, "[Blackwall][child-run-state] present=yes"));
    SX_REQUIRE(Contains(child.output, "frames_presented=3"));
    {
        BootReport report;
        std::string error;
        const std::string text = ReadText(report_path);
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
        SX_REQUIRE(report.exit_class == BootExitClass::Clean);
        SX_REQUIRE(report.frames.presented == 3);
        SX_REQUIRE(report.max_frames_stops == 1);
        SX_REQUIRE(!report.device_lost);
        SX_REQUIRE(report.fault_class == "none");
    }
    SX_REQUIRE(std::filesystem::exists(evidence_path));
    if (std::filesystem::exists(evidence_path)) {
        const std::string record = ReadText(evidence_path);
        SX_REQUIRE(Contains(record, "\"exit_class\":\"clean\""));
        SX_REQUIRE(Contains(record, "\"frames_presented\":3"));
        const auto verdict = blackwall::bench::VerifyPlayabilityEvidence(record);
        SX_REQUIRE(verdict.error.empty());
        const auto* row = verdict.Find(blackwall::bench::PlayabilityCriterion::NoFatalFault);
        SX_REQUIRE(row != nullptr && row->passed);
    }
    std::remove(evidence_path.c_str());
    std::remove(report_path.c_str());

    // A diagnose bounded boot on the unbounded title completes well inside its
    // timeout and folds the clean capped boot report into the diagnose output.
    const std::string diag_dir = TempPath("blackwall_boot_report_frame_cap_diag");
    std::error_code ec;
    std::filesystem::remove_all(diag_dir, ec);
    const auto diag_start = std::chrono::steady_clock::now();
    const ProcessResult diagnosed = RunProcess(
        RunnerExe(),
        {"diagnose", PackagePath("unbounded_probe"), "--frames", "3", "--timeout", "60",
         "--warp", "--out", diag_dir},
        log_path);
    const auto diag_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - diag_start)
                                  .count();
    SX_REQUIRE(diagnosed.started);
    if (diagnosed.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] frame cap diagnose output:\n%s\n",
                     diagnosed.output.c_str());
    }
    SX_REQUIRE(diagnosed.exit_code == 0);
    SX_REQUIRE(diag_elapsed < 30000);
    {
        BootReport report;
        std::string error;
        const std::string boot_text =
            ReadText((std::filesystem::path(diag_dir) / "boot-report.json").string());
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(boot_text, &report, &error));
        SX_REQUIRE(report.exit_class == BootExitClass::Clean);
        SX_REQUIRE(report.frames.presented == 3);
        SX_REQUIRE(report.max_frames_stops == 1);
        const std::string diag_text =
            ReadText((std::filesystem::path(diag_dir) / "diagnose.json").string());
        blackwall::diag::Json doc;
        SX_REQUIRE(blackwall::diag::Json::Parse(diag_text, &doc, &error));
        const blackwall::diag::Json* boot_report = doc.Find("boot_report");
        SX_REQUIRE(boot_report != nullptr);
        const blackwall::diag::Json* exit_class = boot_report->Find("exit_class");
        SX_REQUIRE(exit_class != nullptr && exit_class->text == "clean");
        const blackwall::diag::Json* frames = boot_report->Find("frames_presented");
        SX_REQUIRE(frames != nullptr && frames->number == 3.0);
        const blackwall::diag::Json* stops = boot_report->Find("max_frames_stops");
        SX_REQUIRE(stops != nullptr && stops->number == 1.0);
    }
    std::filesystem::remove_all(diag_dir, ec);

    // Issue #834 review: the same unbounded title presenting on a title-created
    // render thread (the shape a retail title presents in). The in-process stop
    // must not escape that thread as an unhandled exception; the runner ends the
    // boot Clean at three presented frames. The monitor adds a short grace, so
    // the direct run and the bounded diagnose boot both still finish quickly.
    _putenv_s("BLACKWALL_UNBOUNDED_PRESENT_OFF_THREAD", "1");
    std::remove(report_path.c_str());
    std::remove(evidence_path.c_str());
    const ProcessResult off_inproc = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("unbounded_probe"), "--headless", "--warp", "--report",
         report_path, "--frames", "3", "--evidence-out", evidence_path, "--evidence-tier",
         "30fps"},
        log_path);
    SX_REQUIRE(off_inproc.started);
    if (off_inproc.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] frame cap off-thread in-process output:\n%s\n",
                     off_inproc.output.c_str());
    }
    SX_REQUIRE(off_inproc.exit_code == 0);
    SX_REQUIRE(off_inproc.leaked_letters.empty());
    SX_REQUIRE(!Contains(off_inproc.output, "[Blackwall][crash]"));
    SX_REQUIRE(Contains(off_inproc.output, "[Blackwall][frame-cap] stop_requested"));
    SX_REQUIRE(Contains(off_inproc.output, "max_frames=3 frames_presented=3"));
    {
        BootReport report;
        std::string error;
        const std::string text = ReadText(report_path);
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
        SX_REQUIRE(report.exit_class == BootExitClass::Clean);
        SX_REQUIRE(report.frames.presented == 3);
        SX_REQUIRE(report.max_frames_stops == 1);
        SX_REQUIRE(Contains(text, "\"max_frames_stops\": 1"));
        SX_REQUIRE(!report.device_lost);
        SX_REQUIRE(report.fault_class == "none");
    }
    // Issue #925: the off-thread monitor flushes the live evidence session
    // before TerminateProcess with the clean class and the capped frame count.
    SX_REQUIRE(std::filesystem::exists(evidence_path));
    if (std::filesystem::exists(evidence_path)) {
        const std::string record = ReadText(evidence_path);
        SX_REQUIRE(Contains(record, "\"exit_class\":\"clean\""));
        SX_REQUIRE(Contains(record, "\"frames_presented\":3"));
        const auto verdict = blackwall::bench::VerifyPlayabilityEvidence(record);
        SX_REQUIRE(verdict.error.empty());
        const auto* row = verdict.Find(blackwall::bench::PlayabilityCriterion::NoFatalFault);
        SX_REQUIRE(row != nullptr && row->passed);
    }
    std::remove(evidence_path.c_str());
    std::remove(report_path.c_str());

    // Diagnose bounded boot of the off-thread presenting title: the in-process
    // builder forces --in-process, and the fold still sees the Clean report.
    const std::string off_diag_dir = TempPath("blackwall_boot_report_frame_cap_off_diag");
    std::filesystem::remove_all(off_diag_dir, ec);
    const auto off_diag_start = std::chrono::steady_clock::now();
    const ProcessResult off_diagnosed = RunProcess(
        RunnerExe(),
        {"diagnose", PackagePath("unbounded_probe"), "--frames", "3", "--timeout", "60",
         "--warp", "--out", off_diag_dir},
        log_path);
    const auto off_diag_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - off_diag_start)
                                      .count();
    SX_REQUIRE(off_diagnosed.started);
    if (off_diagnosed.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] frame cap off-thread diagnose output:\n%s\n",
                     off_diagnosed.output.c_str());
    }
    SX_REQUIRE(off_diagnosed.exit_code == 0);
    SX_REQUIRE(off_diag_elapsed < 30000);
    SX_REQUIRE(!Contains(off_diagnosed.output, "[Blackwall][crash]"));
    {
        BootReport report;
        std::string error;
        const std::string boot_text =
            ReadText((std::filesystem::path(off_diag_dir) / "boot-report.json").string());
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(boot_text, &report, &error));
        SX_REQUIRE(report.exit_class == BootExitClass::Clean);
        SX_REQUIRE(report.frames.presented == 3);
        SX_REQUIRE(report.max_frames_stops == 1);
        const std::string diag_text =
            ReadText((std::filesystem::path(off_diag_dir) / "diagnose.json").string());
        blackwall::diag::Json doc;
        SX_REQUIRE(blackwall::diag::Json::Parse(diag_text, &doc, &error));
        const blackwall::diag::Json* boot_report = doc.Find("boot_report");
        SX_REQUIRE(boot_report != nullptr);
        const blackwall::diag::Json* exit_class = boot_report->Find("exit_class");
        SX_REQUIRE(exit_class != nullptr && exit_class->text == "clean");
        const blackwall::diag::Json* frames = boot_report->Find("frames_presented");
        SX_REQUIRE(frames != nullptr && frames->number == 3.0);
        const blackwall::diag::Json* stops = boot_report->Find("max_frames_stops");
        SX_REQUIRE(stops != nullptr && stops->number == 1.0);
    }
    std::filesystem::remove_all(off_diag_dir, ec);

    // Matrix bounded boot of the off-thread title: one configuration through the
    // same forced --in-process builder, and the same Clean capped report.
    const std::string off_matrix_dir = TempPath("blackwall_boot_report_frame_cap_off_matrix");
    std::filesystem::remove_all(off_matrix_dir, ec);
    const ProcessResult off_matrix = RunProcess(
        RunnerExe(),
        {"matrix", PackagePath("unbounded_probe"), "--only", "warp", "--frames", "3",
         "--timeout", "60", "--out", off_matrix_dir},
        log_path);
    SX_REQUIRE(off_matrix.started);
    if (off_matrix.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] frame cap off-thread matrix output:\n%s\n",
                     off_matrix.output.c_str());
    }
    SX_REQUIRE(off_matrix.exit_code == 0);
    SX_REQUIRE(!Contains(off_matrix.output, "[Blackwall][crash]"));
    {
        BootReport report;
        std::string error;
        const std::string boot_text =
            ReadText((std::filesystem::path(off_matrix_dir) / "warp" / "boot-report.json")
                         .string());
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(boot_text, &report, &error));
        SX_REQUIRE(report.exit_class == BootExitClass::Clean);
        SX_REQUIRE(report.frames.presented == 3);
        SX_REQUIRE(report.max_frames_stops == 1);
    }
    std::filesystem::remove_all(off_matrix_dir, ec);

    // --frames 0 leaves the off-thread title uncapped: it runs its own budget
    // and returns 42, with no stop request, no counter member and no crash.
    std::remove(report_path.c_str());
    const ProcessResult off_uncapped = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("unbounded_probe"), "--headless", "--warp", "--report",
         report_path, "--frames", "0"},
        log_path);
    SX_REQUIRE(off_uncapped.started);
    SX_REQUIRE(off_uncapped.exit_code != 0);
    SX_REQUIRE(!Contains(off_uncapped.output, "[Blackwall][crash]"));
    SX_REQUIRE(!Contains(off_uncapped.output, "[Blackwall][frame-cap]"));
    {
        BootReport report;
        std::string error;
        const std::string text = ReadText(report_path);
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
        SX_REQUIRE(report.exit_class == BootExitClass::GuestNonZero);
        SX_REQUIRE(report.frames.presented >= 1);
        SX_REQUIRE(report.max_frames_stops == 0);
        SX_REQUIRE(!Contains(text, "max_frames_stops"));
    }
    std::remove(report_path.c_str());
    _putenv_s("BLACKWALL_UNBOUNDED_PRESENT_OFF_THREAD", "");

    // A synthetic title that reads the cap itself still exits cleanly at three
    // frames; the runner reports the same clean class and frame count.
    std::remove(report_path.c_str());
    const ProcessResult reader = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--headless", "--warp", "--report",
         report_path, "--frames", "3"},
        log_path);
    SX_REQUIRE(reader.started);
    if (reader.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] frame cap synthetic reader output:\n%s\n",
                     reader.output.c_str());
    }
    SX_REQUIRE(reader.exit_code == 0);
    SX_REQUIRE(Contains(reader.output, "Guest exited cleanly"));
    {
        BootReport report;
        std::string error;
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(ReadText(report_path), &report, &error));
        SX_REQUIRE(report.exit_class == BootExitClass::Clean);
        SX_REQUIRE(report.frames.presented == 3);
        SX_REQUIRE(report.max_frames_stops == 1);
    }
    std::remove(report_path.c_str());

    // With the switch unset the probe presents its own single frame and the
    // boot report carries no stop counter member at all.
    const ProcessResult uncapped = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--headless", "--warp", "--report",
         report_path},
        log_path);
    SX_REQUIRE(uncapped.started);
    SX_REQUIRE(uncapped.exit_code == 0);
    {
        BootReport report;
        std::string error;
        const std::string text = ReadText(report_path);
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
        SX_REQUIRE(report.exit_class == BootExitClass::Clean);
        SX_REQUIRE(report.frames.presented >= 1);
        SX_REQUIRE(report.max_frames_stops == 0);
        SX_REQUIRE(!Contains(text, "max_frames_stops"));
    }
    std::remove(report_path.c_str());
    std::remove(log_path.c_str());
}

void TestUncleanEndMarkerThroughRunner() {
    // Issue #759: a forced end leaves one marker; the next boot reports it once
    // in the boot report, arms one safe-mode retry, and clears it at its own
    // clean exit; a second boot reports nothing.
    const std::string dir =
        (std::filesystem::temp_directory_path() / "blackwall_boot_report_unclean_dir").string();
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        SX_REQUIRE(!ec);
    }
    const std::string marker_path =
        (std::filesystem::path(dir) / blackwall::runtime::kUncleanEndMarkerFileName).string();
    const std::string log_path = TempPath("blackwall_boot_report_unclean.log");
    auto count_files = [&dir]() {
        size_t count = 0;
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            (void)entry;
            ++count;
        }
        return count;
    };
    auto write_marker = [&marker_path](bool safe_mode) {
        std::ofstream out(marker_path, std::ios::binary | std::ios::trunc);
        SX_REQUIRE(out.is_open());
        out << "schema=blackwall.unclean-end/1\n"
            << "boot_id=0x0011223344556677\n"
            << "started_unix_ms=1797654000123\n"
            << "safe_mode=" << (safe_mode ? "1" : "0") << "\n";
        SX_REQUIRE(out.good());
    };
    auto boot_report_text = [](const std::string& path) {
        BootReport report;
        std::string error;
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(ReadText(path), &report, &error));
        return report;
    };

    _putenv_s("BLACKWALL_UNCLEAN_END_DIR", dir.c_str());

    // 1) A clean boot writes the marker before the guest and deletes it at its
    //    clean exit: nothing is left and the report reports no stale marker.
    const std::string report1 = TempPath("blackwall_boot_report_unclean1.json");
    std::remove(report1.c_str());
    const ProcessResult clean =
        RunProcess(RunnerExe(),
                   {"boot", PackagePath("default_boot_probe"), "--headless", "--warp",
                    "--report", report1},
                   log_path);
    SX_REQUIRE(clean.started);
    if (clean.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] unclean clean boot output:\n%s\n",
                     clean.output.c_str());
    }
    SX_REQUIRE(clean.exit_code == 0);
    SX_REQUIRE(!Contains(clean.output, "[Blackwall][unclean-end]"));
    SX_REQUIRE(!std::filesystem::exists(marker_path));
    {
        const BootReport report = boot_report_text(report1);
        SX_REQUIRE(report.exit_class == BootExitClass::Clean);
        SX_REQUIRE(!report.unclean_end.marker_found);
        SX_REQUIRE(report.unclean_end.boot_id.empty());
        SX_REQUIRE(report.unclean_end.started_unix_ms == 0);
        SX_REQUIRE(!report.unclean_end.safe_mode_retry_armed);
        // The report names no marker directory path.
        SX_REQUIRE(!Contains(ReadText(report1), dir));
    }
    std::remove(report1.c_str());

    // 2) A faulted boot ends abnormally: exactly one marker stays behind, with
    //    no title name and no personal path.
    const std::string fault_report = TempPath("blackwall_boot_report_unclean_fault.json");
    std::remove(fault_report.c_str());
    const ProcessResult faulted =
        RunProcess(RunnerExe(),
                   {"boot", PackagePath("fault_probe"), "--headless", "--warp", "--report",
                    fault_report},
                   log_path);
    SX_REQUIRE(faulted.started);
    SX_REQUIRE(faulted.exit_code != 0);
    SX_REQUIRE(std::filesystem::exists(marker_path));
    SX_REQUIRE(count_files() == 1);
    const std::string marker_text = ReadText(marker_path);
    SX_REQUIRE(Contains(marker_text, "schema=blackwall.unclean-end/1"));
    SX_REQUIRE(Contains(marker_text, "safe_mode=0"));
    SX_REQUIRE(!Contains(marker_text, "fault_probe"));
    SX_REQUIRE(!Contains(marker_text, BLACKWALL_BINARY_DIR));
    // Only the schema line carries a slash; the rest of the record carries no
    // drive letter, separator or path punctuation.
    const size_t schema_line_end = marker_text.find('\n');
    SX_REQUIRE(schema_line_end != std::string::npos);
    const std::string marker_rest = marker_text.substr(schema_line_end + 1);
    SX_REQUIRE(marker_rest.find(':') == std::string::npos);
    SX_REQUIRE(marker_rest.find('/') == std::string::npos);
    SX_REQUIRE(marker_rest.find('\\') == std::string::npos);
    blackwall::runtime::UncleanEndMarker stale;
    std::string parse_error;
    SX_REQUIRE(
        blackwall::runtime::ParseUncleanEndMarker(marker_text, &stale, &parse_error));
    std::remove(fault_report.c_str());

    // 3) The next boot reports the stale marker once, arms the one-time
    //    safe-mode retry (safe mode on) and clears the marker at its own clean
    //    exit.
    const std::string report2 = TempPath("blackwall_boot_report_unclean2.json");
    std::remove(report2.c_str());
    const ProcessResult retry =
        RunProcess(RunnerExe(),
                   {"boot", PackagePath("default_boot_probe"), "--headless", "--warp",
                    "--report", report2},
                   log_path);
    SX_REQUIRE(retry.started);
    if (retry.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] unclean retry boot output:\n%s\n",
                     retry.output.c_str());
    }
    SX_REQUIRE(retry.exit_code == 0);
    SX_REQUIRE(Contains(retry.output, "[Blackwall][unclean-end] previous run ended abnormally"));
    SX_REQUIRE(Contains(retry.output, "boot_id=" + stale.boot_id));
    SX_REQUIRE(Contains(retry.output, "safe_mode_retry=armed"));
    SX_REQUIRE(Contains(retry.output, "[Blackwall][safe-mode] on"));
    {
        const std::string text = ReadText(report2);
        const BootReport report = boot_report_text(report2);
        SX_REQUIRE(report.exit_class == BootExitClass::Clean);
        SX_REQUIRE(report.unclean_end.marker_found);
        SX_REQUIRE(report.unclean_end.boot_id == stale.boot_id);
        SX_REQUIRE(report.unclean_end.started_unix_ms == stale.started_unix_ms);
        SX_REQUIRE(report.unclean_end.safe_mode_retry_armed);
        SX_REQUIRE(!Contains(text, dir));
        SX_REQUIRE(!Contains(text, "default_boot_probe"));
    }
    SX_REQUIRE(!std::filesystem::exists(marker_path));
    std::remove(report2.c_str());

    // 4) A second boot reports nothing and does not arm safe mode again.
    const std::string report3 = TempPath("blackwall_boot_report_unclean3.json");
    std::remove(report3.c_str());
    const ProcessResult second =
        RunProcess(RunnerExe(),
                   {"boot", PackagePath("default_boot_probe"), "--headless", "--warp",
                    "--report", report3},
                   log_path);
    SX_REQUIRE(second.started);
    SX_REQUIRE(second.exit_code == 0);
    SX_REQUIRE(!Contains(second.output, "[Blackwall][unclean-end]"));
    SX_REQUIRE(!Contains(second.output, "[Blackwall][safe-mode] on"));
    {
        const BootReport report = boot_report_text(report3);
        SX_REQUIRE(!report.unclean_end.marker_found);
        SX_REQUIRE(!report.unclean_end.safe_mode_retry_armed);
    }
    SX_REQUIRE(!std::filesystem::exists(marker_path));
    std::remove(report3.c_str());

    // 5) A stale marker whose run already resolved safe mode arms no further
    //    retry: the retry fires once.
    write_marker(true);
    const std::string report4 = TempPath("blackwall_boot_report_unclean4.json");
    std::remove(report4.c_str());
    const ProcessResult once =
        RunProcess(RunnerExe(),
                   {"boot", PackagePath("default_boot_probe"), "--headless", "--warp",
                    "--report", report4},
                   log_path);
    SX_REQUIRE(once.started);
    SX_REQUIRE(once.exit_code == 0);
    SX_REQUIRE(Contains(once.output, "[Blackwall][unclean-end]"));
    SX_REQUIRE(Contains(once.output, "safe_mode_retry=skipped"));
    SX_REQUIRE(!Contains(once.output, "[Blackwall][safe-mode] on"));
    {
        const BootReport report = boot_report_text(report4);
        SX_REQUIRE(report.unclean_end.marker_found);
        SX_REQUIRE(!report.unclean_end.safe_mode_retry_armed);
    }
    SX_REQUIRE(!std::filesystem::exists(marker_path));
    std::remove(report4.c_str());

    // 6) An explicit --no-safe-mode still wins over the armed retry.
    write_marker(false);
    const std::string report5 = TempPath("blackwall_boot_report_unclean5.json");
    std::remove(report5.c_str());
    const ProcessResult no_safe =
        RunProcess(RunnerExe(),
                   {"boot", PackagePath("default_boot_probe"), "--headless", "--warp",
                    "--no-safe-mode", "--report", report5},
                   log_path);
    SX_REQUIRE(no_safe.started);
    SX_REQUIRE(no_safe.exit_code == 0);
    SX_REQUIRE(Contains(no_safe.output, "safe_mode_retry=armed"));
    SX_REQUIRE(!Contains(no_safe.output, "[Blackwall][safe-mode] on"));
    {
        const BootReport report = boot_report_text(report5);
        SX_REQUIRE(report.unclean_end.marker_found);
        SX_REQUIRE(report.unclean_end.safe_mode_retry_armed);
    }
    SX_REQUIRE(!std::filesystem::exists(marker_path));
    std::remove(report5.c_str());

    // 7) The frame-stall watchdog's controlled exit deletes the marker too.
    write_marker(false);
    _putenv_s("BLACKWALL_FRAME_STALL_MS", "200");
    _putenv_s("BLACKWALL_FRAME_STALL_GRACE_MS", "0");
    const ProcessResult stalled =
        RunProcess(RunnerExe(),
                   {"boot", PackagePath("stall_probe"), "--headless", "--warp"}, log_path);
    _putenv_s("BLACKWALL_FRAME_STALL_MS", "");
    _putenv_s("BLACKWALL_FRAME_STALL_GRACE_MS", "");
    SX_REQUIRE(stalled.started);
    SX_REQUIRE(stalled.exit_code ==
               static_cast<unsigned long>(blackwall::runtime::kFrameStallExitCode));
    SX_REQUIRE(!std::filesystem::exists(marker_path));

    // 8) A marker that cannot be written or deleted is logged and never aborts
    //    the boot: a handle on the stale marker that denies delete sharing
    //    makes the replace and the delete fail, and the boot still exits
    //    cleanly.
    write_marker(false);
    HANDLE holder = CreateFileA(marker_path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    SX_REQUIRE(holder != INVALID_HANDLE_VALUE);
    const std::string report6 = TempPath("blackwall_boot_report_unclean6.json");
    std::remove(report6.c_str());
    const ProcessResult locked =
        RunProcess(RunnerExe(),
                   {"boot", PackagePath("default_boot_probe"), "--headless", "--warp",
                    "--report", report6},
                   log_path);
    SX_REQUIRE(locked.started);
    if (locked.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] unclean locked boot output:\n%s\n",
                     locked.output.c_str());
    }
    SX_REQUIRE(locked.exit_code == 0);
    SX_REQUIRE(Contains(locked.output, "[Blackwall][unclean-end] marker not written"));
    SX_REQUIRE(Contains(locked.output, "[Blackwall][unclean-end] marker not deleted on clean exit"));
    {
        const BootReport report = boot_report_text(report6);
        SX_REQUIRE(report.exit_class == BootExitClass::Clean);
    }
    CloseHandle(holder);
    std::remove(marker_path.c_str());
    std::remove(report6.c_str());

    _putenv_s("BLACKWALL_UNCLEAN_END_DIR", "");
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    std::remove(log_path.c_str());
}

void TestFaultedSyntheticGuestThroughRunner() {
    const std::string log_path = TempPath("blackwall_boot_report_runner_fault.log");
    // In-process (interactive default): the guest faults, the crash observer
    // writes the report, and the runner process dies of the same exception.
    const std::string report_path = TempPath("blackwall_boot_report_runner_fault.json");
    const std::string evidence_path =
        TempPath("blackwall_boot_report_runner_fault.evidence.json");
    std::remove(report_path.c_str());
    std::remove(evidence_path.c_str());
    const ProcessResult in_process = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("fault_probe"), "--headless", "--warp", "--report", report_path,
         "--evidence-out", evidence_path, "--evidence-tier", "30fps"},
        log_path);
    SX_REQUIRE(in_process.started);
    SX_REQUIRE(in_process.exit_code != 0);
    SX_REQUIRE(Contains(in_process.output, "[Blackwall][crash]"));
    const std::string text = ReadText(report_path);
    BootReport report;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
    SX_REQUIRE(report.exit_class == BootExitClass::GuestFault);
    SX_REQUIRE(report.fault_class == "access-violation");
    SX_REQUIRE(report.fault_code == "0xC0000005");
    SX_REQUIRE(report.fault == "guest access-violation (0xC0000005)");
    SX_REQUIRE(!report.device_lost);
    // No guest address and no package name in the document.
    SX_REQUIRE(!Contains(text, "fault_probe"));
    SX_REQUIRE(!Contains(text, BLACKWALL_BINARY_DIR));
    SX_REQUIRE(!Contains(text, "140000000"));
    SX_REQUIRE(!Contains(text, "0x14"));
    bool saw_map = false;
    for (const auto& stage : report.stages) {
        if (stage.stage == "map") saw_map = true;
    }
    SX_REQUIRE(saw_map);
    // Issue #1208: the synthetic guest fault reports the stage reached.
    SX_REQUIRE(!report.last_stage.empty());
    SX_REQUIRE(Contains(text, "\"last_stage\":"));
    // Issue #925: the crash path flushes the live evidence session after the
    // crash evidence record is written, naming the crash class and the fault
    // line; the record fails no_fatal_fault naming the crash class.
    SX_REQUIRE(std::filesystem::exists(evidence_path));
    if (std::filesystem::exists(evidence_path)) {
        const std::string record = ReadText(evidence_path);
        SX_REQUIRE(Contains(record, "\"exit_class\":\"crash\""));
        SX_REQUIRE(Contains(record, "ACCESS_VIOLATION"));
        SX_REQUIRE(Contains(record, "0xC0000005"));
        SX_REQUIRE(!Contains(record, "fault_probe"));
        SX_REQUIRE(!Contains(record, BLACKWALL_BINARY_DIR));
        const auto verdict = blackwall::bench::VerifyPlayabilityEvidence(record);
        SX_REQUIRE(verdict.error.empty());
        const auto* boot = verdict.Find(blackwall::bench::PlayabilityCriterion::Boot);
        SX_REQUIRE(boot != nullptr && boot->passed);
        const auto* row = verdict.Find(blackwall::bench::PlayabilityCriterion::NoFatalFault);
        SX_REQUIRE(row != nullptr && !row->passed);
        SX_REQUIRE(Contains(row->detail, "crash"));
    }
    std::remove(evidence_path.c_str());
    std::remove(report_path.c_str());

    // Child-process path: the guest's exit code is the exception code and the
    // report classifies it the same way; the runner exits 1 with its message.
    const std::string child_path = TempPath("blackwall_boot_report_runner_fault_child.json");
    std::remove(child_path.c_str());
    const ProcessResult child = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("fault_probe"), "--mode", "child", "--headless", "--warp", "--report",
         child_path},
        log_path);
    SX_REQUIRE(child.started);
    SX_REQUIRE(child.exit_code == 1);
    SX_REQUIRE(Contains(child.output, "Guest process exited with non-zero code"));
    const std::string child_text = ReadText(child_path);
    BootReport child_report;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(child_text, &child_report, &error));
    SX_REQUIRE(child_report.exit_class == BootExitClass::GuestFault);
    SX_REQUIRE(child_report.fault_class == "access-violation");
    SX_REQUIRE(child_report.fault == "guest access-violation (0xC0000005)");
    // Issue #747: this child never loads the shim, so the run-state page is
    // reported absent and the frames stay zero rather than a measured zero.
    SX_REQUIRE(Contains(child.output, "[Blackwall][child-run-state] present=no"));
    SX_REQUIRE(child_report.frames.presented == 0);
    SX_REQUIRE(child_report.frames.refused == 0);
    // Issue #1208: the child path's final stage mark is the bounded wait.
    SX_REQUIRE(child_report.last_stage == "wait");
    SX_REQUIRE(!Contains(child_text, "fault_probe"));
    SX_REQUIRE(!Contains(child_text, "140000000"));
    SX_REQUIRE(!Contains(child_text, "0x14"));
    std::remove(child_path.c_str());
    std::remove(log_path.c_str());
}

// Issue #777: an environment variable that is unset for one test and restored
// afterwards, so the plan resolution sees a known environment and leaves the
// test process as it found it.
class ScopedEnvVar {
public:
    explicit ScopedEnvVar(const char* name) : name_(name) {
        const char* value = std::getenv(name);
        if (value != nullptr) {
            present_ = true;
            value_ = value;
        }
        Unset();
    }
    ~ScopedEnvVar() {
        if (!present_) {
            Unset();
            return;
        }
        SetEnvironmentVariableA(name_, value_.c_str());
        _putenv_s(name_, value_.c_str());
    }

private:
    void Unset() {
        SetEnvironmentVariableA(name_, nullptr);
        _putenv_s(name_, "");
    }
    const char* name_;
    bool present_ = false;
    std::string value_;
};

bool EnvVarIsSet(const char* name) { return std::getenv(name) != nullptr; }

// Sets an environment variable for one test and restores the test process as it
// found it when the scope ends, on both the Win32 block a child inherits and
// the C runtime copy the test reads.
class ScopedEnvValue {
public:
    explicit ScopedEnvValue(const char* name) : name_(name) {
        const char* value = std::getenv(name);
        if (value != nullptr) {
            present_ = true;
            value_ = value;
        }
    }
    ~ScopedEnvValue() {
        if (present_) {
            SetEnvironmentVariableA(name_, value_.c_str());
            _putenv_s(name_, value_.c_str());
        } else {
            Clear();
        }
    }
    void Set(const std::string& value) {
        SetEnvironmentVariableA(name_, value.c_str());
        _putenv_s(name_, value.c_str());
    }
    void Clear() {
        SetEnvironmentVariableA(name_, nullptr);
        _putenv_s(name_, "");
    }

private:
    const char* name_;
    bool present_ = false;
    std::string value_;
};

// The armed frame log of a real probe boot carries the version header, then
// the session metadata line, then frame 0, and the line appears once and parses
// back through the public reader.
void VerifyArmedSessionLog(const std::string& path, const char* mode) {
    const std::string text = ReadText(path);
    SX_REQUIRE(text.rfind("blackwall-frame-log v3\n", 0) == 0);
    const size_t header_end = text.find('\n');
    SX_REQUIRE(header_end != std::string::npos);
    const size_t session_end = text.find('\n', header_end + 1);
    SX_REQUIRE(session_end != std::string::npos);
    const std::string session_line = text.substr(header_end + 1, session_end - header_end - 1);
    blackwall::FrameLogSessionMetadata parsed{};
    SX_REQUIRE(blackwall::ParseFrameLogSessionMetadata(session_line, &parsed));
    SX_REQUIRE(parsed.present);
    SX_REQUIRE(parsed.schema_version == 1);
    SX_REQUIRE(parsed.build_id == blackwall::SessionBuildId());
    SX_REQUIRE(!parsed.adapter.empty());
    SX_REQUIRE(parsed.resolution == "unknown");
    SX_REQUIRE(parsed.target_fps == 0);
    SX_REQUIRE(Contains(parsed.switches, "BLACKWALL_FRAME_LOG=1"));
    SX_REQUIRE(parsed.session_start_utc.size() == 20);
    SX_REQUIRE(parsed.session_start_utc.back() == 'Z');
    const size_t frame0 = text.find("frame=0 ", session_end);
    SX_REQUIRE(frame0 != std::string::npos);
    SX_REQUIRE(frame0 > session_end);
    SX_REQUIRE(text.find("# blackwall-frame-log session", session_end + 1) == std::string::npos);
    std::vector<blackwall::FrameLogSample> samples;
    blackwall::FrameLogSessionMetadata out{};
    std::string error;
    SX_REQUIRE(blackwall::ReadFrameLogFile(path, &samples, &out, &error));
    SX_REQUIRE(error.empty());
    SX_REQUIRE(out.present);
    SX_REQUIRE(out.build_id == parsed.build_id);
    SX_REQUIRE(samples.size() >= 3);
    SX_REQUIRE(samples[0].frame == 0);
    (void)mode;
}

// Issue #649, production boundary: the real runner boot arms the frame log on
// the synthetic probe, the metadata is built in the runner process, and the
// writer runs in the d3d12_xs shim module (a second copy of the library) and,
// in child mode, in the child process. Both only receive the line through the
// internal environment variable the runner publishes, so this fails if the
// transport is ever module or process local again. A gate-off boot writes the
// header and frame 0 with no session line.
void TestFrameLogSessionThroughRunner() {
    const std::string armed_log = TempPath("blackwall_boot_report_session_armed.log");
    const std::string child_log = TempPath("blackwall_boot_report_session_child.log");
    const std::string off_log = TempPath("blackwall_boot_report_session_off.log");
    const std::string log_path = TempPath("blackwall_boot_report_session_boot.log");
    std::remove(armed_log.c_str());
    std::remove(child_log.c_str());
    std::remove(off_log.c_str());

    ScopedEnvValue frame_log("BLACKWALL_FRAME_LOG");
    ScopedEnvValue frame_log_path("BLACKWALL_FRAME_LOG_PATH");
    ScopedEnvValue session_env("BLACKWALL_FRAME_LOG_SESSION");
    frame_log.Set("1");
    session_env.Clear();

    // Armed in-process boot: the publisher is blackwall.exe, the writer is the
    // d3d12_xs shim DLL inside it.
    frame_log_path.Set(armed_log);
    const ProcessResult inproc = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--warp", "--headless", "--in-process",
         "--frames", "3", "--frame-log-session"},
        log_path);
    SX_REQUIRE(inproc.started);
    if (inproc.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] armed in-process boot output:\n%s\n",
                     inproc.output.c_str());
    }
    SX_REQUIRE(inproc.exit_code == 0);
    SX_REQUIRE(inproc.leaked_letters.empty());
    VerifyArmedSessionLog(armed_log, "in-process");

    // Armed child-process boot: the child inherits the internal variable with
    // the rest of the runner environment and writes the log from its own copy
    // of the shim module.
    frame_log_path.Set(child_log);
    const ProcessResult child = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--mode", "child", "--headless", "--warp",
         "--frames", "3", "--frame-log-session"},
        log_path);
    SX_REQUIRE(child.started);
    if (child.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] armed child boot output:\n%s\n",
                     child.output.c_str());
    }
    SX_REQUIRE(child.exit_code == 0);
    SX_REQUIRE(child.leaked_letters.empty());
    VerifyArmedSessionLog(child_log, "child");

    // Gate off: the same boot without --frame-log-session writes the header
    // then frame 0 and no session line, and reads back with no metadata.
    frame_log_path.Set(off_log);
    const ProcessResult off = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--warp", "--headless", "--in-process",
         "--frames", "2"},
        log_path);
    SX_REQUIRE(off.started);
    if (off.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] gate-off boot output:\n%s\n",
                     off.output.c_str());
    }
    SX_REQUIRE(off.exit_code == 0);
    SX_REQUIRE(off.leaked_letters.empty());
    const std::string off_text = ReadText(off_log);
    SX_REQUIRE(off_text.rfind("blackwall-frame-log v3\n", 0) == 0);
    SX_REQUIRE(!Contains(off_text, "# blackwall-frame-log session"));
    const size_t off_header_end = off_text.find('\n');
    SX_REQUIRE(off_header_end != std::string::npos);
    SX_REQUIRE(off_text.compare(off_header_end + 1, 8, "frame=0 ") == 0);
    std::vector<blackwall::FrameLogSample> off_samples;
    blackwall::FrameLogSessionMetadata off_meta{};
    std::string off_error;
    SX_REQUIRE(blackwall::ReadFrameLogFile(off_log, &off_samples, &off_meta, &off_error));
    SX_REQUIRE(off_error.empty());
    SX_REQUIRE(!off_meta.present);
    SX_REQUIRE(off_samples.size() >= 2);
    SX_REQUIRE(off_samples[0].frame == 0);

    std::remove(armed_log.c_str());
    std::remove(child_log.c_str());
    std::remove(off_log.c_str());
}

void TestBuildIdentityInBootReport() {
    // Issue #1105: the build identity generated at configure time is written
    // as an additive object in the boot report; an older document without it
    // still parses, and a wrong type is refused.
    const blackwall::BuildIdentity current = blackwall::CurrentBuildIdentity();
    SX_REQUIRE(current.present);
    SX_REQUIRE(!current.commit.empty());
    SX_REQUIRE(!current.build_type.empty());
    SX_REQUIRE(!current.compiler.empty());
    SX_REQUIRE(current.date.size() == 20 && current.date.back() == 'Z');
    SX_REQUIRE(current.commit.find('\\') == std::string::npos);
    SX_REQUIRE(current.commit.find('/') == std::string::npos);
    SX_REQUIRE(current.build_type.find('\\') == std::string::npos);
    SX_REQUIRE(current.compiler.find('\\') == std::string::npos);
    SX_REQUIRE(current.date.find('\\') == std::string::npos);

    const BootReport report = CleanReportFixture();
    const std::string json = blackwall::runtime::FormatBootReportJson(report);
    SX_REQUIRE(Contains(json, "\"build\": {"));
    SX_REQUIRE(Contains(json, "\"commit\": \"" + current.commit + "\""));
    SX_REQUIRE(Contains(json, std::string("\"dirty\": ") +
                                   (current.dirty ? "true" : "false")));
    SX_REQUIRE(Contains(json, "\"build_type\": \"" + current.build_type + "\""));
    SX_REQUIRE(Contains(json, "\"compiler\": \"" + current.compiler + "\""));
    SX_REQUIRE(Contains(json, "\"date\": \"" + current.date + "\""));
    BootReport parsed;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(json, &parsed, &error));
    SX_REQUIRE(parsed.build.present);
    SX_REQUIRE(parsed.build.commit == current.commit);
    SX_REQUIRE(parsed.build.dirty == current.dirty);
    SX_REQUIRE(parsed.build.build_type == current.build_type);
    SX_REQUIRE(parsed.build.compiler == current.compiler);
    SX_REQUIRE(parsed.build.date == current.date);

    // An older report without the build object parses with it absent.
    BootReport older = report;
    older.build = blackwall::BuildIdentity{};
    const std::string older_json = blackwall::runtime::FormatBootReportJson(older);
    SX_REQUIRE(!Contains(older_json, "\"build\""));
    BootReport older_parsed;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(older_json, &older_parsed, &error));
    SX_REQUIRE(!older_parsed.build.present);
    SX_REQUIRE(older_parsed.runner_version == report.runner_version);

    // A build member of the wrong type is refused.
    const std::string wrong_build = ReplaceOnce(
        json, "\"build\": {", "\"build\": \"not-an-object\", \"ignored\": {");
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(wrong_build, &parsed, &error));
    SX_REQUIRE(Contains(error, "build"));

    // The generated header carries only the identity constants and no path.
    const std::string header =
        ReadText(BuildPath("generated/blackwall/build_identity.hpp"));
    SX_REQUIRE(Contains(header, "kBuildCommit"));
    SX_REQUIRE(Contains(header, "kBuildDirty"));
    SX_REQUIRE(Contains(header, "kBuildType"));
    SX_REQUIRE(Contains(header, "kBuildCompiler"));
    SX_REQUIRE(Contains(header, "kBuildDate"));
    SX_REQUIRE(!Contains(header, BLACKWALL_SOURCE_DIR));
    SX_REQUIRE(!Contains(header, BLACKWALL_BINARY_DIR));
    SX_REQUIRE(!Contains(header, "Users"));
    SX_REQUIRE(header.find('\\') == std::string::npos);
}

void WriteTextFile(const std::string& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    SX_REQUIRE(out.good());
    out << content;
    SX_REQUIRE(out.good());
}

void TestBootPlanInProcess() {
    // Issue #777: the resolved plan, in process. The environment is cleared so
    // the resolved values come from the configuration and the profile only.
    ScopedEnvVar env_gpu_backend("BLACKWALL_GPU_BACKEND");
    ScopedEnvVar env_safe_mode("BLACKWALL_SAFE_MODE");
    ScopedEnvVar env_package_drive("BLACKWALL_PACKAGE_DRIVE");
    ScopedEnvVar env_headless("BLACKWALL_HEADLESS");
    ScopedEnvVar env_in_process("BLACKWALL_IN_PROCESS");
    ScopedEnvVar env_import_routing("BLACKWALL_IMPORT_ROUTING");
    ScopedEnvVar env_tls_redirect("BLACKWALL_TLS_SLOT0_REDIRECT");
    ScopedEnvVar env_pipeline_book("BLACKWALL_PIPELINE_BOOK");

    const uint32_t in_use_before = blackwall::vfs::PackageDriveLettersInUse();
    const char free_letter = blackwall::vfs::PickPackageDriveLetter('G', in_use_before);
    SX_REQUIRE(free_letter != 0);
    // A letter a real host volume already holds, for the collision check: the
    // system volume letter when it is present, else the first used letter. It
    // stays busy for the whole run, unlike a free letter another parallel test
    // can map for a moment.
    char busy_letter = 0;
    if ((in_use_before & (1u << ('C' - 'A'))) != 0) {
        busy_letter = 'C';
    } else {
        for (char c = 'A'; c <= 'Z'; ++c) {
            if ((in_use_before & (1u << (c - 'A'))) != 0) {
                busy_letter = c;
                break;
            }
        }
    }
    SX_REQUIRE(busy_letter != 0);

    const std::string profile_path = TempPath("blackwall_boot_plan_profile.json");
    WriteTextFile(profile_path,
                  std::string("{\"version\": 1, \"safe_mode\": true, \"headless\": false, ") +
                      "\"import_routing\": false, \"package_drive\": \"" + free_letter +
                      "\"}");

    blackwall::EmulatorConfig config;
    config.profile_path = profile_path;
    config.headless = true;    // explicit flag beats the profile's false
    config.safe_mode = false;  // explicit --no-safe-mode beats the profile's true
    blackwall::runtime::BootPlan plan;
    const blackwall::Status status = blackwall::runtime::ResolveBootPlan(
        PackagePath("default_boot_probe"), config, true, &plan);
    if (!status.ok()) {
        std::fprintf(stderr, "[test_boot_report] boot plan: %s\n", status.message.c_str());
    }
    SX_REQUIRE(status.ok());
    SX_REQUIRE(plan.stage == "play");
    SX_REQUIRE(!plan.title_id.empty());
    SX_REQUIRE(plan.profile_source == "explicit");
    SX_REQUIRE(plan.profile_path_given);
    SX_REQUIRE(plan.profile_path == profile_path);
    SX_REQUIRE(plan.profile_loaded);
    SX_REQUIRE(plan.profile_schema_version == 1);
    SX_REQUIRE(plan.mode.headless);
    SX_REQUIRE(plan.mode.in_process);
    SX_REQUIRE(!plan.mode.import_routing);
    SX_REQUIRE(plan.mode.tls_slot0_redirect);
    SX_REQUIRE(!plan.safe_mode);
    SX_REQUIRE(plan.safe_mode_set.size() == blackwall::SafeModeDisabledSwitches().size());
    SX_REQUIRE(!plan.safe_mode_set.empty());
    SX_REQUIRE(plan.safe_mode_set.front() == "BLACKWALL_COMMIT_VALVE");
    SX_REQUIRE(plan.safe_mode_set.back() == "BLACKWALL_XMEM_OPEN_HEAP");
    SX_REQUIRE(plan.requested_drive == free_letter);
    SX_REQUIRE(plan.available_drive >= 'A' && plan.available_drive <= 'Z');
    SX_REQUIRE(plan.drive_collision == (plan.available_drive != free_letter));
    SX_REQUIRE(!plan.require_drive);
    SX_REQUIRE(!plan.would_refuse);
    SX_REQUIRE(plan.switches.gpu_backend == "vulkan");
    SX_REQUIRE(plan.switches.headless);
    SX_REQUIRE(plan.switches.in_process);
    SX_REQUIRE(!plan.switches.import_routing);
    SX_REQUIRE(plan.switches.warm_cache_dir.empty());
    // No side effects: --vulkan was reported, not published to the process
    // environment.
    SX_REQUIRE(!EnvVarIsSet("BLACKWALL_GPU_BACKEND"));

    const std::string json = blackwall::runtime::FormatBootPlanJson(
        plan, {"boot", PackagePath("default_boot_probe"), "--print-plan"});
    SX_REQUIRE(Contains(json, "\"schema\": \"blackwall.boot-plan/1\""));
    SX_REQUIRE(Contains(json, "\"build\": {"));
    SX_REQUIRE(Contains(json, std::string("\"commit\": \"") + blackwall::kBuildCommit + "\""));
    SX_REQUIRE(plan.build.present);
    SX_REQUIRE(plan.build.commit == blackwall::kBuildCommit);
    SX_REQUIRE(Contains(json, "\"stage\": \"play\""));
    SX_REQUIRE(Contains(json, "\"source\": \"explicit\""));
    SX_REQUIRE(Contains(json, "\"loaded\": true"));
    SX_REQUIRE(Contains(json, "\"schema_version\": 1"));
    SX_REQUIRE(Contains(json, "blackwall_boot_plan_profile.json"));
    SX_REQUIRE(Contains(json, "\"requested\": \"" + std::string(1, free_letter) + "\""));
    SX_REQUIRE(Contains(json, "\"available\": \""));
    SX_REQUIRE(Contains(json, "\"safe_mode\": false"));
    SX_REQUIRE(Contains(json, "\"gpu_backend\": \"vulkan\""));
    SX_REQUIRE(Contains(json, "\"command_line\": \"blackwall boot "));
    // A requested letter the host already holds collides: the available letter
    // is a different one, and --require-drive would refuse the boot. The
    // explicit --package-drive letter beats the profile key.
    blackwall::EmulatorConfig busy_config = config;
    busy_config.package_drive = busy_letter;
    busy_config.require_package_drive = true;
    blackwall::runtime::BootPlan busy_plan;
    const blackwall::Status busy_status = blackwall::runtime::ResolveBootPlan(
        PackagePath("default_boot_probe"), busy_config, false, &busy_plan);
    SX_REQUIRE(busy_status.ok());
    SX_REQUIRE(busy_plan.requested_drive == busy_letter);
    SX_REQUIRE(busy_plan.available_drive >= 'A' && busy_plan.available_drive <= 'Z');
    SX_REQUIRE(busy_plan.available_drive != busy_letter);
    SX_REQUIRE(busy_plan.drive_collision);
    SX_REQUIRE(busy_plan.require_drive);
    SX_REQUIRE(busy_plan.would_refuse);
    const std::string busy_json = blackwall::runtime::FormatBootPlanJson(
        busy_plan, {"boot", PackagePath("default_boot_probe"), "--print-plan"});
    SX_REQUIRE(Contains(busy_json, "\"requested\": \"" + std::string(1, busy_letter) + "\""));
    SX_REQUIRE(Contains(busy_json, "\"collision\": true"));
    SX_REQUIRE(Contains(busy_json, "\"would_refuse\": true"));
    std::remove(profile_path.c_str());

    // Without --profile the default per-title lookup is named by source and no
    // profile path is printed. With --vulkan absent the backend defaults to
    // D3D12 because the environment was cleared.
    blackwall::EmulatorConfig implicit_config;
    blackwall::runtime::BootPlan implicit_plan;
    const blackwall::Status implicit_status = blackwall::runtime::ResolveBootPlan(
        PackagePath("default_boot_probe"), implicit_config, false, &implicit_plan);
    SX_REQUIRE(implicit_status.ok());
    SX_REQUIRE(implicit_plan.profile_source == "title-id");
    SX_REQUIRE(!implicit_plan.profile_path_given);
    SX_REQUIRE(implicit_plan.profile_path.empty());
    SX_REQUIRE(implicit_plan.switches.gpu_backend == "d3d12");
    SX_REQUIRE(implicit_plan.switches.warm_cache_dir.empty());
    const std::string implicit_json = blackwall::runtime::FormatBootPlanJson(
        implicit_plan, {"boot", PackagePath("default_boot_probe"), "--print-plan"});
    SX_REQUIRE(Contains(implicit_json, "\"source\": \"title-id\""));
    SX_REQUIRE(!Contains(implicit_json, "\"path\""));
    SX_REQUIRE(!Contains(implicit_json, "profiles"));
    SX_REQUIRE(!Contains(implicit_json, "warm_cache_dir"));

    // A profile that the schema refuses is refused here with the boot's own
    // message.
    const std::string bad_profile_path = TempPath("blackwall_boot_plan_bad_profile.json");
    WriteTextFile(bad_profile_path, "{\"version\": 1, \"unknown_key\": true}");
    blackwall::EmulatorConfig bad_config;
    bad_config.profile_path = bad_profile_path;
    blackwall::runtime::BootPlan bad_plan;
    const blackwall::Status bad_status = blackwall::runtime::ResolveBootPlan(
        PackagePath("default_boot_probe"), bad_config, false, &bad_plan);
    SX_REQUIRE(!bad_status.ok());
    SX_REQUIRE(Contains(bad_status.message, "title profile rejected:"));
    SX_REQUIRE(Contains(bad_status.message, "unknown title profile key 'unknown_key'"));
    std::remove(bad_profile_path.c_str());

    // Issue #1155: the profile cache_dir key resolves the warm cache directory
    // shown by the plan without publishing anything, an explicit caller value
    // wins over it, the run directory is the fallback when the profile carries
    // no key, and the absent case keeps the plan without the additive member.
    {
        const std::string cache_profile = TempPath("blackwall_boot_plan_cache_profile.json");
        WriteTextFile(cache_profile, "{\"version\": 1, \"cache_dir\": \"plan-profile-cache\"}");
        blackwall::EmulatorConfig cache_config;
        cache_config.profile_path = cache_profile;
        cache_config.run_dir = "plan-run-dir";
        blackwall::runtime::BootPlan cache_plan;
        const blackwall::Status cache_status = blackwall::runtime::ResolveBootPlan(
            PackagePath("default_boot_probe"), cache_config, false, &cache_plan);
        SX_REQUIRE(cache_status.ok());
        SX_REQUIRE(cache_plan.switches.warm_cache_dir == "plan-profile-cache");
        SX_REQUIRE(!EnvVarIsSet("BLACKWALL_PIPELINE_BOOK"));
        const std::string cache_json = blackwall::runtime::FormatBootPlanJson(
            cache_plan, {"boot", PackagePath("default_boot_probe"), "--print-plan"});
        SX_REQUIRE(Contains(cache_json, "\"warm_cache_dir\": \"plan-profile-cache\""));

        // The caller's environment value wins over the profile key.
        SetEnvironmentVariableA("BLACKWALL_PIPELINE_BOOK", "caller-plan-cache");
        _putenv_s("BLACKWALL_PIPELINE_BOOK", "caller-plan-cache");
        blackwall::runtime::BootPlan caller_plan;
        SX_REQUIRE(blackwall::runtime::ResolveBootPlan(
                       PackagePath("default_boot_probe"), cache_config, false, &caller_plan)
                       .ok());
        SX_REQUIRE(caller_plan.switches.warm_cache_dir == "caller-plan-cache");
        SetEnvironmentVariableA("BLACKWALL_PIPELINE_BOOK", nullptr);
        _putenv_s("BLACKWALL_PIPELINE_BOOK", "");

        // A profile without the key falls back to the run directory.
        const std::string plain_profile = TempPath("blackwall_boot_plan_plain_profile.json");
        WriteTextFile(plain_profile, "{\"version\": 1}");
        blackwall::EmulatorConfig run_config;
        run_config.profile_path = plain_profile;
        run_config.run_dir = "plan-run-dir";
        blackwall::runtime::BootPlan run_plan;
        SX_REQUIRE(blackwall::runtime::ResolveBootPlan(
                       PackagePath("default_boot_probe"), run_config, false, &run_plan)
                       .ok());
        SX_REQUIRE(run_plan.switches.warm_cache_dir == "plan-run-dir");
        std::remove(cache_profile.c_str());
        std::remove(plain_profile.c_str());
    }
}

void TestBootPrintPlanThroughRunner() {
    // Issue #777: the built runner prints the resolved plan and exits 0 without
    // mapping the image: no package drive outcome line, no guest exit and no
    // boot report member. The requested letter is one the host already holds,
    // so the plan reports a collision and a different available letter without
    // mapping anything.
    const std::string log_path = TempPath("blackwall_boot_plan_runner.log");
    const uint32_t in_use_before = blackwall::vfs::PackageDriveLettersInUse();
    char busy_letter = 0;
    if ((in_use_before & (1u << ('C' - 'A'))) != 0) {
        busy_letter = 'C';
    } else {
        for (char c = 'A'; c <= 'Z'; ++c) {
            if ((in_use_before & (1u << (c - 'A'))) != 0) {
                busy_letter = c;
                break;
            }
        }
    }
    SX_REQUIRE(busy_letter != 0);
    const std::string letter(1, busy_letter);
    const std::string package = PackagePath("default_boot_probe");
    const std::string profile_path = TempPath("blackwall_boot_plan_runner_profile.json");
    WriteTextFile(profile_path,
                  std::string("{\"version\": 1, \"safe_mode\": true, ") +
                      "\"package_drive\": \"G\"}");

    const ProcessResult ok = RunProcess(
        RunnerExe(),
        {"boot", package, "--print-plan", "--profile", profile_path, "--mode", "interactive",
         "--headless", "--in-process", "--import-routing", "--tls-slot0-redirect",
         "--safe-mode", "--gpu", "--vulkan", "--package-drive", letter, "--thread-placement",
         "--cores", "0-3", "--reserved-cores", "1", "--cpu-topology", "8c16t", "--fcap", "60",
         "--frames", "12", "--xmem-mapping", "--readiness-gate", "--frame-log-session",
         "--shader-heap-ceiling",
         "--trace", "--boot-trace", "--stats", "--force-relocate"},
        log_path);
    SX_REQUIRE(ok.started);
    if (ok.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] print-plan output:\n%s\n", ok.output.c_str());
    }
    SX_REQUIRE(ok.exit_code == 0);
    // The output is the one JSON document and starts at its opening brace.
    SX_REQUIRE(!ok.output.empty() && ok.output.front() == '{');
    SX_REQUIRE(ok.output.back() == '\n');
    SX_REQUIRE(Contains(ok.output, "\"schema\": \"blackwall.boot-plan/1\""));
    SX_REQUIRE(Contains(ok.output, "\"runner_version\":"));
    SX_REQUIRE(Contains(ok.output, "\"build\": {"));
    SX_REQUIRE(Contains(ok.output, std::string("\"commit\": \"") + blackwall::kBuildCommit + "\""));
    SX_REQUIRE(Contains(ok.output, "\"stage\": \"play\""));
    SX_REQUIRE(Contains(ok.output, "\"source\": \"explicit\""));
    SX_REQUIRE(Contains(ok.output, "\"loaded\": true"));
    SX_REQUIRE(Contains(ok.output, "blackwall_boot_plan_runner_profile.json"));
    SX_REQUIRE(Contains(ok.output, "\"headless\": true"));
    SX_REQUIRE(Contains(ok.output, "\"in_process\": true"));
    SX_REQUIRE(Contains(ok.output, "\"import_routing\": true"));
    SX_REQUIRE(Contains(ok.output, "\"tls_slot0_redirect\": true"));
    SX_REQUIRE(Contains(ok.output, "\"safe_mode\": true"));
    SX_REQUIRE(Contains(ok.output, "\"BLACKWALL_COMMIT_VALVE\""));
    SX_REQUIRE(Contains(ok.output, "\"BLACKWALL_XMEM_OPEN_HEAP\""));
    SX_REQUIRE(Contains(ok.output, "\"requested\": \"" + letter + "\""));
    SX_REQUIRE(Contains(ok.output, "\"collision\": true"));
    SX_REQUIRE(Contains(ok.output, "\"require_drive\": false"));
    SX_REQUIRE(Contains(ok.output, "\"would_refuse\": false"));
    const std::string available_marker = "\"available\": \"";
    const size_t available_at = ok.output.find(available_marker);
    SX_REQUIRE(available_at != std::string::npos);
    SX_REQUIRE(available_at + available_marker.size() < ok.output.size());
    const char available_letter = ok.output[available_at + available_marker.size()];
    SX_REQUIRE(available_letter >= 'A' && available_letter <= 'Z');
    SX_REQUIRE(available_letter != busy_letter);
    SX_REQUIRE(Contains(ok.output, "\"prefer_warp\": false"));
    SX_REQUIRE(Contains(ok.output, "\"gpu_backend\": \"vulkan\""));
    SX_REQUIRE(Contains(ok.output, "\"trace\": true"));
    SX_REQUIRE(Contains(ok.output, "\"boot_trace\": true"));
    SX_REQUIRE(Contains(ok.output, "\"stats\": true"));
    SX_REQUIRE(Contains(ok.output, "\"fps_cap\": 60"));
    SX_REQUIRE(Contains(ok.output, "\"max_frames\": 12"));
    SX_REQUIRE(Contains(ok.output, "\"force_relocate\": true"));
    SX_REQUIRE(Contains(ok.output, "\"xmem_mapping\": true"));
    SX_REQUIRE(Contains(ok.output, "\"readiness_gate\": true"));
    SX_REQUIRE(Contains(ok.output, "\"frame_log_session\": true"));
    SX_REQUIRE(Contains(ok.output, "\"shader_heap_ceiling\": true"));
    SX_REQUIRE(Contains(ok.output, "\"thread_placement\": true"));
    SX_REQUIRE(Contains(ok.output, "\"cores\": \"0-3\""));
    SX_REQUIRE(Contains(ok.output, "\"reserved_cores\": \"1\""));
    SX_REQUIRE(Contains(ok.output, "\"guest_cpu_topology\": \"8c16t\""));
    SX_REQUIRE(Contains(ok.output, "\"command_line\": \"blackwall boot "));
    // No map stage ran: no package drive outcome line, no guest exit line and
    // no boot report member.
    SX_REQUIRE(!Contains(ok.output, "[Blackwall][vfs]"));
    SX_REQUIRE(!Contains(ok.output, "status=mapped"));
    SX_REQUIRE(!Contains(ok.output, "Guest exited"));
    SX_REQUIRE(!Contains(ok.output, "\"exit_class\""));
    SX_REQUIRE(!Contains(ok.output, "\"stages\""));

    // A second run without --profile names the default lookup by source and
    // prints no profile path at all.
    const ProcessResult implicit =
        RunProcess(RunnerExe(), {"boot", package, "--print-plan", "--gpu"}, log_path);
    SX_REQUIRE(implicit.started);
    SX_REQUIRE(implicit.exit_code == 0);
    SX_REQUIRE(Contains(implicit.output, "\"schema\": \"blackwall.boot-plan/1\""));
    SX_REQUIRE(Contains(implicit.output, "\"source\": \"title-id\""));
    SX_REQUIRE(!Contains(implicit.output, "\"path\""));
    SX_REQUIRE(!Contains(implicit.output, "profiles"));

    // An unknown switch value is still refused with the normal error.
    const ProcessResult refused = RunProcess(
        RunnerExe(), {"boot", package, "--print-plan", "--mode", "bogus"}, log_path);
    SX_REQUIRE(refused.started);
    SX_REQUIRE(refused.exit_code == 1);
    SX_REQUIRE(Contains(refused.output, "--mode needs interactive or child"));
    SX_REQUIRE(!Contains(refused.output, "blackwall.boot-plan/1"));

    // A malformed profile is refused with the boot's own error and prints no
    // plan.
    const std::string bad_profile_path = TempPath("blackwall_boot_plan_runner_bad.json");
    WriteTextFile(bad_profile_path, "{\"version\": 1, \"unknown_key\": true}");
    const ProcessResult bad_profile = RunProcess(
        RunnerExe(),
        {"boot", package, "--print-plan", "--profile", bad_profile_path}, log_path);
    SX_REQUIRE(bad_profile.started);
    SX_REQUIRE(bad_profile.exit_code == 1);
    SX_REQUIRE(Contains(bad_profile.output, "title profile rejected:"));
    SX_REQUIRE(!Contains(bad_profile.output, "blackwall.boot-plan/1"));

    std::remove(profile_path.c_str());
    std::remove(bad_profile_path.c_str());
    std::remove(log_path.c_str());
}
#endif  // _WIN32

// Issue #768: the silent XAudio2 output fallback is an additive boot-report
// member. Absent when no fallback occurred (the document is unchanged), read
// back when present, and emitted from the shim's process-wide fact when the
// device-free hook drives a mastering voice onto the silent engine.
void TestBootReportAudioSilentFallback() {
    BootReport clean = CleanReportFixture();
    const std::string clean_json = blackwall::runtime::FormatBootReportJson(clean);
    SX_REQUIRE(!Contains(clean_json, "audio_silent_fallback"));
    BootReport parsed;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(clean_json, &parsed, &error));
    SX_REQUIRE(!parsed.audio_silent_fallback.occurred);
    SX_REQUIRE(parsed.audio_silent_fallback.count == 0);

    // A report that carries the fact formats and reads back; the member sits
    // before warm_cache.
    BootReport fact = CleanReportFixture();
    fact.audio_silent_fallback.occurred = true;
    fact.audio_silent_fallback.count = 2;
    const std::string fact_json = blackwall::runtime::FormatBootReportJson(fact);
    SX_REQUIRE(Contains(fact_json, "\"audio_silent_fallback\": {"));
    SX_REQUIRE(Contains(fact_json, "\"occurred\": true"));
    SX_REQUIRE(Contains(fact_json, "\"count\": 2"));
    SX_REQUIRE(fact_json.find("audio_silent_fallback") < fact_json.find("warm_cache"));
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(fact_json, &parsed, &error));
    SX_REQUIRE(parsed.audio_silent_fallback.occurred);
    SX_REQUIRE(parsed.audio_silent_fallback.count == 2);

    // A wrong-typed member is refused like every other known member.
    const std::string wrong_type = ReplaceOnce(
        clean_json, "\"device_lost\": false",
        "\"device_lost\": false,\n  \"audio_silent_fallback\": true");
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(wrong_type, &parsed, &error));
    SX_REQUIRE(Contains(error, "audio_silent_fallback"));

#if defined(_WIN32)
    // The live path: the formatter reads the process-wide fact the xaudio2_9
    // shim exports after the device-free hook forces the silent fallback.
    _putenv_s("BLACKWALL_XAUDIO2_TEST_FORCE_FALLBACK", "1");
    void* guest_engine = nullptr;
    SX_REQUIRE(XAudio2Create(&guest_engine, 0, 0) == 0);
    SX_REQUIRE(guest_engine != nullptr);
    void** vtable = *reinterpret_cast<void***>(guest_engine);
    using CreateMasteringFn = int32_t (WINAPI*)(void*, void**, uint32_t, uint32_t, uint32_t,
                                                const wchar_t*, const void*, uint32_t);
    using ReleaseFn = uint32_t (WINAPI*)(void*);
    void* mastering = nullptr;
    SX_REQUIRE(reinterpret_cast<CreateMasteringFn>(vtable[7])(guest_engine, &mastering, 2u, 48000u,
                                                              0u, nullptr, nullptr, 6u) == 0);
    SX_REQUIRE(mastering != nullptr);
    const std::string live_json = blackwall::runtime::FormatBootReportJson(clean);
    SX_REQUIRE(Contains(live_json, "\"audio_silent_fallback\": {"));
    SX_REQUIRE(Contains(live_json, "\"occurred\": true"));
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(live_json, &parsed, &error));
    SX_REQUIRE(parsed.audio_silent_fallback.occurred);
    SX_REQUIRE(parsed.audio_silent_fallback.count >= 1);
    reinterpret_cast<ReleaseFn>(vtable[2])(guest_engine);
    _putenv_s("BLACKWALL_XAUDIO2_TEST_FORCE_FALLBACK", "0");
#endif
}

// Issue #836: one synthetic boot with --run-dir leaves the run-evidence
// directory the offline builder accepts. Issue #923: the same boot arms the
// live AV-sync producer into av-sync.json, so the directory carries all seven
// artifacts, the document parses as blackwall.av-sync.evidence/1 with present
// true, the builder passes audio_present, an explicit caller path still wins
// and leaves the directory's named skip line, a boot with neither a frame nor
// an audio pass keeps the skip line, and with the flag absent no directory or
// file is created.
void TestRunEvidenceDirectoryThroughRunner() {
    ScopedEnvVar av_sync_env("BLACKWALL_AV_SYNC_EVIDENCE");
    const std::string run_dir =
        (std::filesystem::path(BLACKWALL_BINARY_DIR) / "bw_run_evidence_dir_run").string();
    const std::string record_path = TempPath("blackwall_boot_report_run_evidence_record.json");
    const std::string log_path = TempPath("blackwall_boot_report_run_evidence_dir.log");
    std::error_code ec;
    std::filesystem::remove_all(run_dir, ec);
    std::remove(record_path.c_str());

    const ProcessResult boot = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--headless", "--warp", "--run-dir",
         run_dir, "--frames", "2"},
        log_path);
    SX_REQUIRE(boot.started);
    if (boot.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] run-dir boot output:\n%s\n",
                     boot.output.c_str());
    }
    SX_REQUIRE(boot.exit_code == 0);
    SX_REQUIRE(boot.leaked_letters.empty());
    SX_REQUIRE(Contains(boot.output, "[Blackwall][run-evidence-dir]"));
    SX_REQUIRE(!Contains(boot.output, "skipped av-sync.json"));
    SX_REQUIRE(Contains(boot.output, "av-sync.json present"));
    SX_REQUIRE(Contains(boot.output, "artifacts=7/7"));

    const char* required[] = {
        blackwall::kRunEvidenceRunFile,        blackwall::kRunEvidenceBootReportFile,
        blackwall::kRunEvidenceFrameLogFile,   blackwall::kRunEvidenceInputFile,
        blackwall::kRunEvidenceSaveFile,       blackwall::kRunEvidenceMemoryFile,
        blackwall::kRunEvidenceAvSyncFile,
    };
    for (const char* file : required) {
        const std::filesystem::path path = std::filesystem::path(run_dir) / file;
        SX_REQUIRE(std::filesystem::exists(path));
        const std::string text = ReadText(path.string());
        // No emitted document carries the run directory, the build directory,
        // a directory separator or a user home path, except the boot report's
        // switches.warm_cache_dir (issue #1155), which resolves to the run
        // directory when the profile carries no cache_dir.
        if (std::string(file) == blackwall::kRunEvidenceBootReportFile) {
            SX_REQUIRE(Contains(text, "\"warm_cache_dir\": "));
            // The resolved run directory is the one documented path member
            // (issue #1155); strip that one line before checking the rest of
            // the report for a user home path.
            std::string report_without_cache_dir = text;
            const size_t cache_at = report_without_cache_dir.find("\"warm_cache_dir\": ");
            if (cache_at != std::string::npos) {
                const size_t line_end = report_without_cache_dir.find('\n', cache_at);
                report_without_cache_dir.erase(
                    cache_at, line_end == std::string::npos ? std::string::npos
                                                            : line_end - cache_at);
            }
            SX_REQUIRE(!Contains(report_without_cache_dir, "Users"));
        } else {
            SX_REQUIRE(!Contains(text, run_dir));
            SX_REQUIRE(!Contains(text, BLACKWALL_BINARY_DIR));
            SX_REQUIRE(!Contains(text, "Users"));
            SX_REQUIRE(text.find('\\') == std::string::npos);
        }
    }

    // Every emitted JSON document parses and the live audio document carries
    // the AV-sync schema with present true.
    blackwall::diag::Json doc;
    std::string parse_error;
    for (const char* file : {blackwall::kRunEvidenceRunFile,
                             blackwall::kRunEvidenceBootReportFile,
                             blackwall::kRunEvidenceInputFile,
                             blackwall::kRunEvidenceSaveFile,
                             blackwall::kRunEvidenceMemoryFile}) {
        const std::string text =
            ReadText((std::filesystem::path(run_dir) / file).string());
        SX_REQUIRE(blackwall::diag::Json::Parse(text, &doc, &parse_error));
    }
    {
        const std::string text =
            ReadText((std::filesystem::path(run_dir) / blackwall::kRunEvidenceAvSyncFile)
                         .string());
        SX_REQUIRE(blackwall::diag::Json::Parse(text, &doc, &parse_error));
        const blackwall::diag::Json* schema = doc.Find("schema");
        const blackwall::diag::Json* present = doc.Find("present");
        const blackwall::diag::Json* within_budget = doc.Find("within_budget");
        const blackwall::diag::Json* failure_count = doc.Find("failure_count");
        const blackwall::diag::Json* audio_callbacks = doc.Find("audio_callbacks");
        SX_REQUIRE(schema != nullptr && schema->text == blackwall::kRunEvidenceAvSyncSchema);
        SX_REQUIRE(present != nullptr && present->type == blackwall::diag::Json::Type::kBool &&
                   present->boolean);
        // The synthetic probe presents two frames and feeds no audio pass, so
        // no audio device ever started: the live producer keeps the document
        // within its sync budget with no failure instead of measuring drift
        // against an audio timeline that never ran, and audio_present judges
        // those quality fields and passes.
        SX_REQUIRE(audio_callbacks != nullptr && audio_callbacks->number == 0);
        SX_REQUIRE(within_budget != nullptr &&
                   within_budget->type == blackwall::diag::Json::Type::kBool &&
                   within_budget->boolean);
        SX_REQUIRE(failure_count != nullptr && failure_count->number == 0);
    }
    BootReport parsed_report;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(
        ReadText((std::filesystem::path(run_dir) / blackwall::kRunEvidenceBootReportFile)
                     .string()),
        &parsed_report, &parse_error));
    SX_REQUIRE(parsed_report.exit_class == BootExitClass::Clean);
    SX_REQUIRE(parsed_report.frames.presented == 2);
    SX_REQUIRE(parsed_report.switches.warm_cache_dir == run_dir);
    SX_REQUIRE(parsed_report.build.present);
    SX_REQUIRE(parsed_report.build.commit == blackwall::kBuildCommit);
    SX_REQUIRE(Contains(ReadText((std::filesystem::path(run_dir) /
                                 blackwall::kRunEvidenceFrameLogFile)
                                    .string()),
                        blackwall::kFrameLogHeaderPrefix));

    // The run-evidence verb accepts the directory and writes one record with
    // the live audio document folded whole into its audio member.
    const ProcessResult verb = RunProcess(
        RunnerExe(),
        {"run-evidence", run_dir, "--tier", "30fps", "--out", record_path, "--json"},
        log_path);
    SX_REQUIRE(verb.started);
    SX_REQUIRE(verb.exit_code == 0);
    SX_REQUIRE(Contains(verb.output, "[run-evidence] wrote "));
    const std::string record = ReadText(record_path);
    SX_REQUIRE(!Contains(record, run_dir));
    blackwall::diag::Json record_doc;
    SX_REQUIRE(blackwall::diag::Json::Parse(record, &record_doc, &parse_error));
    const blackwall::diag::Json* build_member = record_doc.Find("build");
    SX_REQUIRE(build_member != nullptr &&
               build_member->type == blackwall::diag::Json::Type::kObject);
    const blackwall::diag::Json* build_commit =
        build_member != nullptr ? build_member->Find("commit") : nullptr;
    SX_REQUIRE(build_commit != nullptr &&
               build_commit->text == blackwall::kBuildCommit);
    const blackwall::diag::Json* audio_member = record_doc.Find("audio");
    SX_REQUIRE(audio_member != nullptr &&
               audio_member->type == blackwall::diag::Json::Type::kObject);
    const blackwall::diag::Json* audio_schema = audio_member->Find("schema");
    const blackwall::diag::Json* audio_present = audio_member->Find("present");
    SX_REQUIRE(audio_schema != nullptr &&
               audio_schema->text == blackwall::kRunEvidenceAvSyncSchema);
    SX_REQUIRE(audio_present != nullptr &&
               audio_present->type == blackwall::diag::Json::Type::kBool &&
               audio_present->boolean);
    const blackwall::bench::PlayabilityVerdict verdict =
        blackwall::bench::VerifyPlayabilityEvidence(record);
    SX_REQUIRE(verdict.status == blackwall::bench::PlayabilityStatus::kCriteriaFailed);
    const auto passed = [&verdict](blackwall::bench::PlayabilityCriterion criterion) {
        const auto* row = verdict.Find(criterion);
        return row != nullptr && row->passed;
    };
    SX_REQUIRE(passed(blackwall::bench::PlayabilityCriterion::Boot));
    SX_REQUIRE(passed(blackwall::bench::PlayabilityCriterion::FirstFrame));
    SX_REQUIRE(passed(blackwall::bench::PlayabilityCriterion::NoFatalFault));
    SX_REQUIRE(passed(blackwall::bench::PlayabilityCriterion::MemoryHeadroom));
    SX_REQUIRE(passed(blackwall::bench::PlayabilityCriterion::EvidenceCompleteness));
    SX_REQUIRE(passed(blackwall::bench::PlayabilityCriterion::AudioPresent));
    const auto* audio_row = verdict.Find(blackwall::bench::PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(audio_row != nullptr && Contains(audio_row->detail, "within its sync budget"));
    // The synthetic probe presents two frames and never reads input or writes a
    // save; those criteria fail from the run's own evidence.
    SX_REQUIRE(!passed(blackwall::bench::PlayabilityCriterion::SustainedFrameRate));
    SX_REQUIRE(!passed(blackwall::bench::PlayabilityCriterion::InputPresent));
    SX_REQUIRE(!passed(blackwall::bench::PlayabilityCriterion::SavePresent));

    // An explicit caller value for the AV-sync switch wins: that path receives
    // the document and the run directory keeps the named skip line.
    {
        ScopedEnvValue explicit_av_sync("BLACKWALL_AV_SYNC_EVIDENCE");
        const std::string caller_path =
            TempPath("blackwall_boot_report_av_sync_caller.json");
        std::remove(caller_path.c_str());
        explicit_av_sync.Set(caller_path);
        const std::string caller_dir =
            (std::filesystem::path(BLACKWALL_BINARY_DIR) / "bw_run_evidence_dir_caller")
                .string();
        std::filesystem::remove_all(caller_dir, ec);
        const ProcessResult caller = RunProcess(
            RunnerExe(),
            {"boot", PackagePath("default_boot_probe"), "--headless", "--warp", "--run-dir",
             caller_dir, "--frames", "2"},
            log_path);
        SX_REQUIRE(caller.started);
        if (caller.exit_code != 0) {
            std::fprintf(stderr, "[test_boot_report] caller AV-sync boot output:\n%s\n",
                         caller.output.c_str());
        }
        SX_REQUIRE(caller.exit_code == 0);
        SX_REQUIRE(caller.leaked_letters.empty());
        SX_REQUIRE(Contains(caller.output, "skipped av-sync.json"));
        SX_REQUIRE(Contains(caller.output, blackwall::kRunEvidenceAudioAbsentReason));
        SX_REQUIRE(Contains(caller.output, "artifacts=6/7"));
        SX_REQUIRE(!Contains(caller.output, "av-sync.json present"));
        SX_REQUIRE(!std::filesystem::exists(
            std::filesystem::path(caller_dir) / blackwall::kRunEvidenceAvSyncFile));
        SX_REQUIRE(std::filesystem::exists(caller_path));
        blackwall::diag::Json caller_doc;
        SX_REQUIRE(blackwall::diag::Json::Parse(ReadText(caller_path), &caller_doc, &parse_error));
        const blackwall::diag::Json* caller_schema = caller_doc.Find("schema");
        const blackwall::diag::Json* caller_present = caller_doc.Find("present");
        SX_REQUIRE(caller_schema != nullptr &&
                   caller_schema->text == blackwall::kRunEvidenceAvSyncSchema);
        SX_REQUIRE(caller_present != nullptr &&
                   caller_present->type == blackwall::diag::Json::Type::kBool &&
                   caller_present->boolean);
        explicit_av_sync.Clear();
        std::filesystem::remove_all(caller_dir, ec);
        std::remove(caller_path.c_str());
    }

    // A boot with neither a presented frame nor an audio pass leaves the
    // document absent and keeps the named skip line.
    {
        const std::string silent_dir =
            (std::filesystem::path(BLACKWALL_BINARY_DIR) / "bw_run_evidence_dir_silent")
                .string();
        std::filesystem::remove_all(silent_dir, ec);
        const ProcessResult silent = RunProcess(
            RunnerExe(),
            {"boot", PackagePath("silent_probe"), "--headless", "--warp", "--run-dir",
             silent_dir},
            log_path);
        SX_REQUIRE(silent.started);
        if (silent.exit_code != 0) {
            std::fprintf(stderr, "[test_boot_report] silent run-dir boot output:\n%s\n",
                         silent.output.c_str());
        }
        SX_REQUIRE(silent.exit_code == 0);
        SX_REQUIRE(silent.leaked_letters.empty());
        SX_REQUIRE(Contains(silent.output, "skipped av-sync.json"));
        SX_REQUIRE(Contains(silent.output, blackwall::kRunEvidenceAudioAbsentReason));
        SX_REQUIRE(!std::filesystem::exists(
            std::filesystem::path(silent_dir) / blackwall::kRunEvidenceAvSyncFile));
        std::filesystem::remove_all(silent_dir, ec);
    }

    // With the flag absent no run-directory line is printed and no directory
    // is created.
    const std::string absent_dir =
        (std::filesystem::path(BLACKWALL_BINARY_DIR) / "bw_run_evidence_dir_absent").string();
    std::filesystem::remove_all(absent_dir, ec);
    const ProcessResult plain = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--headless", "--warp"},
        log_path);
    SX_REQUIRE(plain.started);
    SX_REQUIRE(plain.exit_code == 0);
    SX_REQUIRE(!Contains(plain.output, "[Blackwall][run-evidence-dir]"));
    SX_REQUIRE(!std::filesystem::exists(absent_dir));

    // A --run-dir with no path is a usage error before the boot starts.
    const ProcessResult missing = RunProcess(
        RunnerExe(), {"boot", PackagePath("default_boot_probe"), "--run-dir"}, log_path);
    SX_REQUIRE(missing.started);
    SX_REQUIRE(missing.exit_code == 1);
    SX_REQUIRE(Contains(missing.output, "--run-dir needs a path"));

    std::filesystem::remove_all(run_dir, ec);
    std::filesystem::remove_all(absent_dir, ec);
    std::remove(record_path.c_str());
    std::remove(log_path.c_str());
}

// Issue #935: a slow synthetic boot with the armed run directory writes a
// memory document carrying a growth object of at least three samples and a
// window duration, and the offline builder carries it into the record's memory
// section so memory_headroom passes inside the drift threshold.
void TestRunEvidenceDirectoryMemoryGrowthThroughRunner() {
    ScopedEnvVar av_sync_env("BLACKWALL_AV_SYNC_EVIDENCE");
    const std::string run_dir =
        (std::filesystem::path(BLACKWALL_BINARY_DIR) / "bw_run_evidence_dir_growth").string();
    const std::string log_path = TempPath("blackwall_boot_report_run_evidence_growth.log");
    std::error_code ec;
    std::filesystem::remove_all(run_dir, ec);

    // 30 frames at the 60 Hz pacer interval keep the boot alive for about half
    // a second, so the 100 ms memory timer takes at least three samples.
    const ProcessResult boot = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("default_boot_probe"), "--headless", "--warp", "--run-dir",
         run_dir, "--frames", "30"},
        log_path);
    SX_REQUIRE(boot.started);
    if (boot.exit_code != 0) {
        std::fprintf(stderr, "[test_boot_report] slow run-dir boot output:\n%s\n",
                     boot.output.c_str());
    }
    SX_REQUIRE(boot.exit_code == 0);
    SX_REQUIRE(boot.leaked_letters.empty());

    const std::string memory_path =
        (std::filesystem::path(run_dir) / blackwall::kRunEvidenceMemoryFile).string();
    SX_REQUIRE(std::filesystem::exists(memory_path));
    const std::string memory_text = ReadText(memory_path);
    SX_REQUIRE(!Contains(memory_text, run_dir));
    SX_REQUIRE(!Contains(memory_text, BLACKWALL_BINARY_DIR));
    SX_REQUIRE(!Contains(memory_text, "Users"));
    SX_REQUIRE(memory_text.find('\\') == std::string::npos);
    blackwall::diag::Json memory_doc;
    std::string parse_error;
    SX_REQUIRE(blackwall::diag::Json::Parse(memory_text, &memory_doc, &parse_error));
    const blackwall::diag::Json* schema = memory_doc.Find("schema");
    SX_REQUIRE(schema != nullptr && schema->text == blackwall::kRunEvidenceMemorySchema);
    const blackwall::diag::Json* growth = memory_doc.Find("growth");
    SX_REQUIRE(growth != nullptr &&
               growth->type == blackwall::diag::Json::Type::kObject);
    const blackwall::diag::Json* samples = growth->Find("samples");
    const blackwall::diag::Json* detected = growth->Find("growth_detected");
    const blackwall::diag::Json* window = growth->Find("window_seconds");
    SX_REQUIRE(samples != nullptr &&
               samples->type == blackwall::diag::Json::Type::kNumber &&
               samples->number >= 3.0);
    SX_REQUIRE(detected != nullptr &&
               detected->type == blackwall::diag::Json::Type::kBool);
    SX_REQUIRE(window != nullptr &&
               window->type == blackwall::diag::Json::Type::kNumber &&
               window->number > 0.0);
    SX_REQUIRE(growth->Find("rss_drift_bytes") != nullptr);
    SX_REQUIRE(growth->Find("commit_drift_bytes") != nullptr);
    SX_REQUIRE(growth->Find("gpu_drift_bytes") != nullptr);

    // The builder carries the growth object into the record and memory_headroom
    // passes inside the drift threshold.
    const blackwall::RunEvidenceBuildResult built =
        blackwall::BuildRunEvidenceRecordFromDirectory(
            run_dir, blackwall::bench::PlayabilityTier::k30Fps);
    if (!built.ok) {
        std::fprintf(stderr, "[test_boot_report] slow directory build error: %s\n",
                     built.error.c_str());
    }
    SX_REQUIRE(built.ok);
    SX_REQUIRE(Contains(built.record_json, "\"growth\":{\"samples\":"));
    SX_REQUIRE(Contains(built.record_json, "\"window_seconds\":"));
    const blackwall::bench::PlayabilityVerdict verdict =
        blackwall::bench::VerifyPlayabilityEvidence(built.record_json);
    const auto* memory_row =
        verdict.Find(blackwall::bench::PlayabilityCriterion::MemoryHeadroom);
    if (memory_row == nullptr || !memory_row->passed) {
        std::fprintf(stderr, "[test_boot_report] memory_headroom detail: %s\n",
                     memory_row != nullptr ? memory_row->detail.c_str() : "missing");
    }
    SX_REQUIRE(memory_row != nullptr && memory_row->passed);

    std::filesystem::remove_all(run_dir, ec);
    std::remove(log_path.c_str());
}

// Issue #924: one in-process synthetic probe boot armed with only --evidence-out
// derives the sibling audio, input and save documents beside the record, folds
// them into the live record at Finish, keeps explicit caller document paths and
// their no-sibling rule, and still writes the record when both documents are
// absent.
void TestEvidenceOutFoldsSiblingDocumentsThroughRunner() {
    ScopedEnvVar av_sync_env("BLACKWALL_AV_SYNC_EVIDENCE");
    ScopedEnvVar audio_env("BLACKWALL_AUDIO_EVIDENCE");
    ScopedEnvVar input_env("BLACKWALL_INPUT_EVIDENCE");
    ScopedEnvVar save_env("BLACKWALL_SAVE_EVIDENCE_OUT");
    ScopedEnvVar events_env("BLACKWALL_PROBE_EVENTS");
    ScopedEnvVar refused_env("BLACKWALL_PROBE_REFUSED_PRESENT");
    const std::string log_path = TempPath("blackwall_evidence_out_fold.log");
    const auto remove_record = [](const std::string& record) {
        std::remove(record.c_str());
        std::remove(blackwall::RunEvidenceSiblingPath(record, blackwall::kRunEvidenceAvSyncFile)
                        .c_str());
        std::remove(blackwall::RunEvidenceSiblingPath(record, blackwall::kRunEvidenceInputFile)
                        .c_str());
        std::remove(blackwall::RunEvidenceSiblingPath(record, blackwall::kRunEvidenceSaveFile)
                        .c_str());
    };
    const auto criterion_passed = [](const blackwall::bench::PlayabilityVerdict& verdict,
                                     blackwall::bench::PlayabilityCriterion criterion) {
        const auto* row = verdict.Find(criterion);
        return row != nullptr && row->passed;
    };

    // 1. Only --evidence-out: the probe creates a virtual gamepad reading and
    // mixes one audio buffer per frame, so both sibling documents exist and the
    // record folds them with audio and input present true.
    const std::string record_path = TempPath("blackwall_evidence_out_fold_record.json");
    remove_record(record_path);
    {
        ScopedEnvValue events("BLACKWALL_PROBE_EVENTS");
        events.Set("1");
        const ProcessResult boot = RunProcess(
            RunnerExe(),
            {"boot", PackagePath("default_boot_probe"), "--headless", "--warp", "--frames",
             "2", "--evidence-out", record_path, "--evidence-tier", "30fps"},
            log_path);
        SX_REQUIRE(boot.started);
        if (boot.exit_code != 0) {
            std::fprintf(stderr, "[test_boot_report] evidence-out events boot output:\n%s\n",
                         boot.output.c_str());
        }
        SX_REQUIRE(boot.exit_code == 0);
    }
    SX_REQUIRE(std::filesystem::exists(record_path));
    const std::string audio_sibling =
        blackwall::RunEvidenceSiblingPath(record_path, blackwall::kRunEvidenceAvSyncFile);
    const std::string input_sibling =
        blackwall::RunEvidenceSiblingPath(record_path, blackwall::kRunEvidenceInputFile);
    const std::string save_sibling =
        blackwall::RunEvidenceSiblingPath(record_path, blackwall::kRunEvidenceSaveFile);
    SX_REQUIRE(std::filesystem::exists(audio_sibling));
    SX_REQUIRE(std::filesystem::exists(input_sibling));
    SX_REQUIRE(std::filesystem::exists(save_sibling));
    {
        const std::string record = ReadText(record_path);
        SX_REQUIRE(!Contains(record, record_path));
        blackwall::diag::Json doc;
        std::string error;
        SX_REQUIRE(blackwall::diag::Json::Parse(record, &doc, &error));
        const blackwall::diag::Json* audio = doc.Find("audio");
        const blackwall::diag::Json* input = doc.Find("input");
        const blackwall::diag::Json* audio_schema = audio != nullptr ? audio->Find("schema") : nullptr;
        const blackwall::diag::Json* audio_present = audio != nullptr ? audio->Find("present") : nullptr;
        const blackwall::diag::Json* input_schema = input != nullptr ? input->Find("schema") : nullptr;
        const blackwall::diag::Json* input_present = input != nullptr ? input->Find("present") : nullptr;
        SX_REQUIRE(audio_schema != nullptr &&
                   audio_schema->text == blackwall::kRunEvidenceAvSyncSchema);
        SX_REQUIRE(audio_present != nullptr &&
                   audio_present->type == blackwall::diag::Json::Type::kBool &&
                   audio_present->boolean);
        SX_REQUIRE(input_schema != nullptr &&
                   input_schema->text == blackwall::kRunEvidenceInputSchema);
        SX_REQUIRE(input_present != nullptr &&
                   input_present->type == blackwall::diag::Json::Type::kBool &&
                   input_present->boolean);
        const blackwall::bench::PlayabilityVerdict verdict =
            blackwall::bench::VerifyPlayabilityEvidence(record);
        SX_REQUIRE(verdict.error.empty());
        SX_REQUIRE(criterion_passed(verdict, blackwall::bench::PlayabilityCriterion::AudioPresent));
        SX_REQUIRE(criterion_passed(verdict, blackwall::bench::PlayabilityCriterion::InputPresent));
    }
    remove_record(record_path);

    // 2. Explicit caller document paths win: each path receives its document,
    // the record folds it, and no file appears under a derived sibling name.
    {
        const std::string explicit_record =
            TempPath("blackwall_evidence_out_explicit_record.json");
        const std::string caller_audio = TempPath("blackwall_evidence_out_caller_audio.json");
        const std::string caller_input = TempPath("blackwall_evidence_out_caller_input.json");
        const std::string caller_save = TempPath("blackwall_evidence_out_caller_save.json");
        remove_record(explicit_record);
        std::remove(caller_audio.c_str());
        std::remove(caller_input.c_str());
        std::remove(caller_save.c_str());
        {
            ScopedEnvValue events("BLACKWALL_PROBE_EVENTS");
            events.Set("1");
            ScopedEnvValue audio("BLACKWALL_AUDIO_EVIDENCE");
            audio.Set(caller_audio);
            ScopedEnvValue input("BLACKWALL_INPUT_EVIDENCE");
            input.Set(caller_input);
            ScopedEnvValue save("BLACKWALL_SAVE_EVIDENCE_OUT");
            save.Set(caller_save);
            const ProcessResult boot = RunProcess(
                RunnerExe(),
                {"boot", PackagePath("default_boot_probe"), "--headless", "--warp", "--frames",
                 "2", "--evidence-out", explicit_record, "--evidence-tier", "30fps"},
                log_path);
            SX_REQUIRE(boot.started);
            if (boot.exit_code != 0) {
                std::fprintf(stderr,
                             "[test_boot_report] evidence-out explicit boot output:\n%s\n",
                             boot.output.c_str());
            }
            SX_REQUIRE(boot.exit_code == 0);
        }
        SX_REQUIRE(std::filesystem::exists(explicit_record));
        SX_REQUIRE(std::filesystem::exists(caller_audio));
        SX_REQUIRE(std::filesystem::exists(caller_input));
        SX_REQUIRE(std::filesystem::exists(caller_save));
        SX_REQUIRE(!std::filesystem::exists(
            blackwall::RunEvidenceSiblingPath(explicit_record, blackwall::kRunEvidenceAvSyncFile)));
        SX_REQUIRE(!std::filesystem::exists(
            blackwall::RunEvidenceSiblingPath(explicit_record, blackwall::kRunEvidenceInputFile)));
        SX_REQUIRE(!std::filesystem::exists(
            blackwall::RunEvidenceSiblingPath(explicit_record, blackwall::kRunEvidenceSaveFile)));
        const std::string record = ReadText(explicit_record);
        const blackwall::bench::PlayabilityVerdict verdict =
            blackwall::bench::VerifyPlayabilityEvidence(record);
        SX_REQUIRE(verdict.error.empty());
        SX_REQUIRE(criterion_passed(verdict, blackwall::bench::PlayabilityCriterion::AudioPresent));
        SX_REQUIRE(criterion_passed(verdict, blackwall::bench::PlayabilityCriterion::InputPresent));
        remove_record(explicit_record);
        std::remove(caller_audio.c_str());
        std::remove(caller_input.c_str());
        std::remove(caller_save.c_str());
    }

    // 3. No audio pass and no input event: the probe's refused present still
    // leaves a record, the audio sibling stays absent and the input sibling
    // states present false, so both criteria fail naming the absence.
    {
        const std::string bare_record = TempPath("blackwall_evidence_out_bare_record.json");
        remove_record(bare_record);
        {
            ScopedEnvValue refused("BLACKWALL_PROBE_REFUSED_PRESENT");
            refused.Set("1");
            const ProcessResult boot = RunProcess(
                RunnerExe(),
                {"boot", PackagePath("default_boot_probe"), "--headless", "--warp",
                 "--evidence-out", bare_record, "--evidence-tier", "30fps"},
                log_path);
            SX_REQUIRE(boot.started);
            if (boot.exit_code != 0) {
                std::fprintf(stderr,
                             "[test_boot_report] evidence-out no-event boot output:\n%s\n",
                             boot.output.c_str());
            }
            SX_REQUIRE(boot.exit_code == 0);
        }
        SX_REQUIRE(std::filesystem::exists(bare_record));
        SX_REQUIRE(!std::filesystem::exists(
            blackwall::RunEvidenceSiblingPath(bare_record, blackwall::kRunEvidenceAvSyncFile)));
        const std::string record = ReadText(bare_record);
        blackwall::diag::Json doc;
        std::string error;
        SX_REQUIRE(blackwall::diag::Json::Parse(record, &doc, &error));
        const blackwall::diag::Json* audio = doc.Find("audio");
        const blackwall::diag::Json* input = doc.Find("input");
        const blackwall::diag::Json* audio_present = audio != nullptr ? audio->Find("present") : nullptr;
        const blackwall::diag::Json* input_present = input != nullptr ? input->Find("present") : nullptr;
        SX_REQUIRE(audio_present != nullptr &&
                   audio_present->type == blackwall::diag::Json::Type::kBool &&
                   !audio_present->boolean);
        SX_REQUIRE(input_present != nullptr &&
                   input_present->type == blackwall::diag::Json::Type::kBool &&
                   !input_present->boolean);
        const blackwall::bench::PlayabilityVerdict verdict =
            blackwall::bench::VerifyPlayabilityEvidence(record);
        SX_REQUIRE(verdict.error.empty());
        SX_REQUIRE(!criterion_passed(verdict, blackwall::bench::PlayabilityCriterion::AudioPresent));
        SX_REQUIRE(!criterion_passed(verdict, blackwall::bench::PlayabilityCriterion::InputPresent));
        const auto* audio_row = verdict.Find(blackwall::bench::PlayabilityCriterion::AudioPresent);
        const auto* input_row = verdict.Find(blackwall::bench::PlayabilityCriterion::InputPresent);
        SX_REQUIRE(audio_row != nullptr && Contains(audio_row->detail, "no audio"));
        SX_REQUIRE(input_row != nullptr && Contains(input_row->detail, "no input"));
        remove_record(bare_record);
    }
    std::remove(log_path.c_str());
}

// Issue #924: the derived sibling switches are snapshotted by the boot-mode
// environment guard and restored when the boot returns, so a second boot in the
// same process never inherits the first boot's sibling paths and an explicit
// caller value comes back unchanged.
void TestEvidenceOutDerivedSwitchesRestoredBetweenBoots() {
    ScopedEnvVar av_sync_env("BLACKWALL_AV_SYNC_EVIDENCE");
    ScopedEnvVar audio_env("BLACKWALL_AUDIO_EVIDENCE");
    ScopedEnvVar input_env("BLACKWALL_INPUT_EVIDENCE");
    ScopedEnvVar save_env("BLACKWALL_SAVE_EVIDENCE_OUT");
    const std::string record_path = TempPath("blackwall_evidence_out_restore_record.json");
    std::remove(record_path.c_str());
    blackwall::EmulatorConfig config;
    config.evidence_out_path = record_path;
    config.headless = true;
    config.prefer_warp = true;
    blackwall::Emulator first(config);
    const blackwall::Status first_status = first.BootPackage(PackagePath("default_boot_probe"));
    if (!first_status.ok()) {
        std::fprintf(stderr, "[test_boot_report] first evidence-out restore boot failed: %s\n",
                     first_status.message.c_str());
    }
    SX_REQUIRE(first_status.ok());
    const auto env_empty = [](const char* name) {
        const char* value = std::getenv(name);
        return value == nullptr || value[0] == '\0';
    };
    SX_REQUIRE(env_empty("BLACKWALL_INPUT_EVIDENCE"));
    SX_REQUIRE(env_empty("BLACKWALL_AUDIO_EVIDENCE"));
    SX_REQUIRE(env_empty("BLACKWALL_AV_SYNC_EVIDENCE"));
    SX_REQUIRE(env_empty("BLACKWALL_SAVE_EVIDENCE_OUT"));

    const std::string caller_input = TempPath("blackwall_evidence_out_restore_caller.json");
    std::remove(caller_input.c_str());
    ScopedEnvValue caller("BLACKWALL_INPUT_EVIDENCE");
    caller.Set(caller_input);
    blackwall::Emulator second(config);
    const blackwall::Status second_status = second.BootPackage(PackagePath("default_boot_probe"));
    if (!second_status.ok()) {
        std::fprintf(stderr, "[test_boot_report] second evidence-out restore boot failed: %s\n",
                     second_status.message.c_str());
    }
    SX_REQUIRE(second_status.ok());
    const char* restored = std::getenv("BLACKWALL_INPUT_EVIDENCE");
    SX_REQUIRE(restored != nullptr && caller_input == restored);
    SX_REQUIRE(env_empty("BLACKWALL_AUDIO_EVIDENCE"));
    SX_REQUIRE(env_empty("BLACKWALL_AV_SYNC_EVIDENCE"));
    SX_REQUIRE(env_empty("BLACKWALL_SAVE_EVIDENCE_OUT"));
    caller.Clear();
    std::remove(caller_input.c_str());
    std::remove(record_path.c_str());
    std::remove(blackwall::RunEvidenceSiblingPath(record_path, blackwall::kRunEvidenceAvSyncFile)
                    .c_str());
    std::remove(blackwall::RunEvidenceSiblingPath(record_path, blackwall::kRunEvidenceInputFile)
                    .c_str());
    std::remove(blackwall::RunEvidenceSiblingPath(record_path, blackwall::kRunEvidenceSaveFile)
                    .c_str());
}

// Issue #923: the run directory's AV-sync switch is snapshotted by the
// boot-mode environment guard and restored when the boot returns, so a second
// boot in the same process never inherits the first boot's path and a caller
// value comes back unchanged.
void TestRunEvidenceAvSyncSwitchRestoredBetweenBoots() {
    ScopedEnvVar av_sync_env("BLACKWALL_AV_SYNC_EVIDENCE");
    const std::string run_dir =
        (std::filesystem::path(BLACKWALL_BINARY_DIR) / "bw_run_evidence_av_sync_restore")
            .string();
    std::error_code ec;
    std::filesystem::remove_all(run_dir, ec);

    blackwall::EmulatorConfig config;
    config.run_dir = run_dir;
    config.headless = true;
    config.prefer_warp = true;
    blackwall::Emulator first(config);
    const blackwall::Status first_status =
        first.BootPackage(PackagePath("default_boot_probe"));
    if (!first_status.ok()) {
        std::fprintf(stderr, "[test_boot_report] first restore boot failed: %s\n",
                     first_status.message.c_str());
    }
    SX_REQUIRE(first_status.ok());
    const char* after_first = std::getenv("BLACKWALL_AV_SYNC_EVIDENCE");
    SX_REQUIRE(after_first == nullptr || after_first[0] == '\0');

    // A caller value is put back unchanged after a run-dir boot as well.
    const std::string caller_path =
        TempPath("blackwall_boot_report_av_sync_restore_caller.json");
    std::remove(caller_path.c_str());
    ScopedEnvValue caller_value("BLACKWALL_AV_SYNC_EVIDENCE");
    caller_value.Set(caller_path);
    blackwall::Emulator second(config);
    const blackwall::Status second_status =
        second.BootPackage(PackagePath("default_boot_probe"));
    if (!second_status.ok()) {
        std::fprintf(stderr, "[test_boot_report] second restore boot failed: %s\n",
                     second_status.message.c_str());
    }
    SX_REQUIRE(second_status.ok());
    const char* restored = std::getenv("BLACKWALL_AV_SYNC_EVIDENCE");
    SX_REQUIRE(restored != nullptr && caller_path == restored);
    caller_value.Clear();
    std::remove(caller_path.c_str());
    std::filesystem::remove_all(run_dir, ec);
}

void TestDeviceRemovalProbeThroughRunner() {
    // Issue #837: a synthetic guest removes its own device and reports it
    // through a present call, with the debug-print trap unset, then exits zero.
    // The removal latch publishes the reason and the runner's boot report and
    // live evidence record state the loss with a non-clean exit class.
    const std::string report_path = TempPath("blackwall_boot_report_device_lost.json");
    const std::string evidence_path = TempPath("blackwall_boot_report_device_lost_evidence.json");
    const std::string log_path = TempPath("blackwall_boot_report_device_lost.log");
    std::remove(report_path.c_str());
    std::remove(evidence_path.c_str());
    ScopedEnvVar trap("BLACKWALL_D3D_LOST_TRAP");
    const ProcessResult lost = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("device_lost_probe"), "--headless", "--warp", "--report", report_path,
         "--evidence-out", evidence_path, "--evidence-tier", "30fps"},
        log_path);
    SX_REQUIRE(lost.started);
    if (lost.exit_code != 1) {
        std::fprintf(stderr, "[test_boot_report] device-lost boot output:\n%s\n",
                     lost.output.c_str());
    }
    SX_REQUIRE(lost.exit_code == 1);
    SX_REQUIRE(Contains(lost.output, "Device lost during the guest run"));
    SX_REQUIRE(!Contains(lost.output, "[Blackwall][device-lost] trap installed"));
    // Issue #1110: with the removal-stop switch unset the latch raises no stop.
    SX_REQUIRE(!Contains(lost.output, "[Blackwall][device-lost] stop_requested"));
    const std::string text = ReadText(report_path);
    BootReport report;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
    SX_REQUIRE(report.device_lost);
    SX_REQUIRE(report.device_lost_reason == "removed");
    SX_REQUIRE(report.exit_class == BootExitClass::HostFault);
    SX_REQUIRE(Contains(text, "\"exit_class\": \"host-fault\""));
    SX_REQUIRE(Contains(text, "\"device_lost\": true"));
    SX_REQUIRE(Contains(text, "\"device_lost_reason\": \"removed\""));
    SX_REQUIRE(!Contains(text, "device_lost_probe"));
    SX_REQUIRE(std::filesystem::exists(evidence_path));
    if (std::filesystem::exists(evidence_path)) {
        const std::string record = ReadText(evidence_path);
        SX_REQUIRE(Contains(record, "\"device_lost\":true"));
        SX_REQUIRE(Contains(record, "\"exit_class\":\"device_lost\""));
        SX_REQUIRE(!Contains(record, "\"exit_class\":\"clean\""));
    }
    std::remove(report_path.c_str());
    std::remove(evidence_path.c_str());
    std::remove(log_path.c_str());
}

// Issue #1110: with BLACKWALL_STOP_ON_DEVICE_REMOVAL armed, the first removal
// report in the synthetic device-removal guest raises one stop request that
// takes the frame-cap clean wind-down: the run ends inside the bound with the
// device-lost flag true, the mapped reason, a written boot report and the
// device-lost evidence exit class. In child mode the parent observes the stop
// on the run-state page and finishes with the same class; with the switch
// unset the run and the exit class are the ones the earlier probe test pins.
void TestDeviceRemovalStopThroughRunner() {
#if defined(_WIN32)
    const std::string report_path = TempPath("blackwall_boot_report_removal_stop.json");
    const std::string evidence_path = TempPath("blackwall_boot_report_removal_stop_evidence.json");
    const std::string log_path = TempPath("blackwall_boot_report_removal_stop.log");
    ScopedEnvValue removal_stop("BLACKWALL_STOP_ON_DEVICE_REMOVAL");
    ScopedEnvVar trap("BLACKWALL_D3D_LOST_TRAP");
    _putenv_s("BLACKWALL_MAX_FRAMES", "");
    SetEnvironmentVariableA("BLACKWALL_MAX_FRAMES", nullptr);

    // In-process, switch armed: the removal stop unwinds the guest call and the
    // runner classifies the run with the device-lost exit class.
    removal_stop.Set("1");
    std::remove(report_path.c_str());
    std::remove(evidence_path.c_str());
    const auto inproc_start = std::chrono::steady_clock::now();
    const ProcessResult inproc = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("device_lost_probe"), "--headless", "--warp", "--report",
         report_path, "--evidence-out", evidence_path, "--evidence-tier", "30fps"},
        log_path);
    const auto inproc_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - inproc_start)
                                    .count();
    SX_REQUIRE(inproc.started);
    if (inproc.exit_code != 1) {
        std::fprintf(stderr, "[test_boot_report] removal stop in-process output:\n%s\n",
                     inproc.output.c_str());
    }
    SX_REQUIRE(inproc.exit_code == 1);
    SX_REQUIRE(inproc_elapsed < 30000);
    SX_REQUIRE(Contains(inproc.output, "[Blackwall][device-lost] stop_requested reason=0x887A0005"));
    {
        BootReport report;
        std::string error;
        const std::string text = ReadText(report_path);
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
        SX_REQUIRE(report.device_lost);
        SX_REQUIRE(report.device_lost_reason == "removed");
        SX_REQUIRE(report.exit_class == BootExitClass::HostFault);
        SX_REQUIRE(Contains(text, "\"device_lost\": true"));
        SX_REQUIRE(Contains(text, "\"device_lost_reason\": \"removed\""));
    }
    SX_REQUIRE(std::filesystem::exists(evidence_path));
    if (std::filesystem::exists(evidence_path)) {
        const std::string record = ReadText(evidence_path);
        SX_REQUIRE(Contains(record, "\"device_lost\":true"));
        SX_REQUIRE(Contains(record, "\"exit_class\":\"device_lost\""));
        SX_REQUIRE(!Contains(record, "\"exit_class\":\"clean\""));
    }
    std::remove(report_path.c_str());
    std::remove(evidence_path.c_str());

    // Child process, switch armed: the child notes the stop on the run-state
    // page and the parent finishes with the same device-lost exit class.
    std::remove(report_path.c_str());
    std::remove(evidence_path.c_str());
    const auto child_start = std::chrono::steady_clock::now();
    const ProcessResult child = RunProcess(
        RunnerExe(),
        {"boot", PackagePath("device_lost_probe"), "--mode", "child", "--headless",
         "--warp", "--report", report_path, "--evidence-out", evidence_path,
         "--evidence-tier", "30fps"},
        log_path);
    const auto child_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - child_start)
                                   .count();
    SX_REQUIRE(child.started);
    if (child.exit_code != 1) {
        std::fprintf(stderr, "[test_boot_report] removal stop child output:\n%s\n",
                     child.output.c_str());
    }
    SX_REQUIRE(child.exit_code == 1);
    SX_REQUIRE(child_elapsed < 30000);
    SX_REQUIRE(Contains(child.output, "[Blackwall][child-run-state] present=yes"));
    SX_REQUIRE(Contains(child.output, "device_lost_stops=1"));
    SX_REQUIRE(Contains(child.output, "Device lost during the guest run"));
    {
        BootReport report;
        std::string error;
        const std::string text = ReadText(report_path);
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(text, &report, &error));
        SX_REQUIRE(report.device_lost);
        SX_REQUIRE(report.device_lost_reason == "removed");
        SX_REQUIRE(report.exit_class == BootExitClass::HostFault);
    }
    SX_REQUIRE(std::filesystem::exists(evidence_path));
    if (std::filesystem::exists(evidence_path)) {
        const std::string record = ReadText(evidence_path);
        SX_REQUIRE(Contains(record, "\"exit_class\":\"device_lost\""));
    }
    std::remove(report_path.c_str());
    std::remove(evidence_path.c_str());
    std::remove(log_path.c_str());
#endif
}

void TestVersionOutputThroughRunner() {
    // Issue #1105: the runner's version output names the build commit and the
    // clean or dirty marker beside the unchanged version banner.
    const std::string log_path = TempPath("blackwall_version_output.log");
    const ProcessResult run = RunProcess(RunnerExe(), {"--version"}, log_path);
    SX_REQUIRE(run.started);
    SX_REQUIRE(run.exit_code == 0);
    SX_REQUIRE(Contains(run.output, blackwall::kVersionBanner));
    const std::string marker =
        std::string("commit ") + blackwall::kBuildCommit + " " + blackwall::kBuildDirtyMarker;
    SX_REQUIRE(Contains(run.output, marker));
    std::remove(log_path.c_str());
}

}  // namespace

// Issue #1208: the last completed boot stage is additive, tolerated absent by
// the reader and filled from the live mark on the fault path.
void TestLastStageInBootReport() {
    BootReport report = CleanReportFixture();
    report.last_stage = "first state";
    const std::string json = blackwall::runtime::FormatBootReportJson(report);
    SX_REQUIRE(Contains(json, "\"last_stage\": \"first state\""));
    BootReport parsed;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(json, &parsed, &error));
    SX_REQUIRE(parsed.last_stage == "first state");

    // An older document without the member parses unchanged, with the stage
    // empty, and a wrong type is refused.
    const std::string older = ReplaceOnce(
        json, "  \"last_stage\": \"first state\",\n", "");
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(older, &parsed, &error));
    SX_REQUIRE(parsed.last_stage.empty());
    const std::string wrong_type =
        ReplaceOnce(json, "\"last_stage\": \"first state\"", "\"last_stage\": 7");
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(wrong_type, &parsed, &error));
    SX_REQUIRE(Contains(error, "last_stage"));

    // The live mark reaches the report the crash observer writes.
    const std::string path = TempPath("blackwall_boot_report_last_stage.json");
    std::remove(path.c_str());
    BootReport armed = CleanReportFixture();
    blackwall::SetBootTraceStage("guest");
    SX_REQUIRE(blackwall::CurrentBootTraceStage() == "guest");
    blackwall::runtime::ArmBootReportForFault(path, armed);
    blackwall::runtime::BootReportCrashObserver(CrashFaultInfo{0xC0000005u,
                                                              blackwall::kGuestBase + 0x11u});
    BootReport loaded;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(ReadText(path), &loaded, &error));
    SX_REQUIRE(loaded.exit_class == BootExitClass::GuestFault);
    SX_REQUIRE(loaded.last_stage == "guest");
    blackwall::SetBootTraceStage("");
    std::remove(path.c_str());
}

// Issue #1201: the armed runner environment switches are collected from the
// settings catalog, sorted, bounded, and written as the additive
// `armed_env_switches` object. A path-valued switch is a set flag only.
void TestArmedEnvSwitchesInBootReport() {
    std::vector<std::unique_ptr<ScopedEnvValue>> clean;
    clean.reserve(blackwall::SettingsCatalog::Rows().size());
    for (const blackwall::SettingsCatalogRow& row : blackwall::SettingsCatalog::Rows()) {
        clean.push_back(std::make_unique<ScopedEnvValue>(row.name.c_str()));
        clean.back()->Clear();
    }

    // A path-valued switch is reported as a set flag without the path.
    {
        ScopedEnvValue path_switch("BLACKWALL_AUDIO_EVIDENCE");
        path_switch.Set("C:/synthetic/private/evidence.json");
        BootReport report = CleanReportFixture();
        const std::string json = blackwall::runtime::FormatBootReportJson(report);
        SX_REQUIRE(Contains(json, "\"armed_env_switches\": {"));
        SX_REQUIRE(!Contains(json, "synthetic"));
        BootReport parsed;
        std::string error;
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(json, &parsed, &error));
        SX_REQUIRE(parsed.armed_env_switches.present);
        SX_REQUIRE(parsed.armed_env_switches.count == 1);
        SX_REQUIRE(parsed.armed_env_switches.switches.size() == 1);
        SX_REQUIRE(parsed.armed_env_switches.switches[0].name == "BLACKWALL_AUDIO_EVIDENCE");
        SX_REQUIRE(parsed.armed_env_switches.switches[0].value == "set");
    }

    // Two synthetic switches: written, read back and matched in sorted order;
    // an unset catalog switch is absent.
    const std::string path = TempPath("blackwall_boot_report_armed_env_switches.json");
    std::remove(path.c_str());
    std::string json;
    {
        ScopedEnvValue translate("BLACKWALL_D3D12X_TRANSLATE");
        ScopedEnvValue async_submit("BLACKWALL_ASYNC_SUBMIT");
        translate.Set("1");
        async_submit.Set("1");
        BootReport report = CleanReportFixture();
        SX_REQUIRE(blackwall::runtime::WriteBootReportJson(path, report).ok());
        json = ReadText(path);
        BootReport parsed;
        std::string error;
        SX_REQUIRE(blackwall::runtime::ParseBootReportJson(json, &parsed, &error));
        SX_REQUIRE(parsed.armed_env_switches.present);
        SX_REQUIRE(parsed.armed_env_switches.count == 2);
        SX_REQUIRE(parsed.armed_env_switches.switches.size() == 2);
        SX_REQUIRE(parsed.armed_env_switches.switches[0].name == "BLACKWALL_ASYNC_SUBMIT");
        SX_REQUIRE(parsed.armed_env_switches.switches[0].value == "1");
        SX_REQUIRE(parsed.armed_env_switches.switches[1].name == "BLACKWALL_D3D12X_TRANSLATE");
        SX_REQUIRE(parsed.armed_env_switches.switches[1].value == "1");
        SX_REQUIRE(!Contains(json, "BLACKWALL_BOOT_TRACE"));
    }
    std::remove(path.c_str());

    // An older document without the object parses with the member absent, and
    // a wrong-typed object is refused.
    const std::string marker = "  \"armed_env_switches\": {";
    const size_t at = json.find(marker);
    SX_REQUIRE(at != std::string::npos);
    const size_t end = json.find("\n  },\n", at);
    SX_REQUIRE(end != std::string::npos);
    const std::string older = json.substr(0, at) + json.substr(end + 6);
    BootReport parsed;
    std::string error;
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(older, &parsed, &error));
    SX_REQUIRE(!parsed.armed_env_switches.present);
    SX_REQUIRE(parsed.armed_env_switches.switches.empty());
    const std::string wrong_type = ReplaceOnce(
        older, "\"device_lost\": false,",
        "\"device_lost\": false,\n  \"armed_env_switches\": true,");
    SX_REQUIRE(!blackwall::runtime::ParseBootReportJson(wrong_type, &parsed, &error));
    SX_REQUIRE(Contains(error, "armed_env_switches"));

    // The count bound holds when more switches are set than the stated limit.
    std::vector<std::string> catalog_names;
    std::vector<std::string> catalog_types;
    for (const blackwall::SettingsCatalogRow& row : blackwall::SettingsCatalog::Rows()) {
        catalog_names.push_back(row.name);
        catalog_types.push_back(row.type);
    }
    std::vector<size_t> catalog_order(catalog_names.size());
    for (size_t i = 0; i < catalog_order.size(); ++i) catalog_order[i] = i;
    std::sort(catalog_order.begin(), catalog_order.end(), [&](size_t left, size_t right) {
        return catalog_names[left] < catalog_names[right];
    });
    std::vector<std::string> sorted_names;
    std::vector<std::string> sorted_types;
    for (size_t index : catalog_order) {
        sorted_names.push_back(catalog_names[index]);
        sorted_types.push_back(catalog_types[index]);
    }
    catalog_names = sorted_names;
    const size_t set_count = blackwall::kArmedSettingsSwitchLimit + 8;
    SX_REQUIRE(catalog_names.size() >= set_count);
    std::vector<std::unique_ptr<ScopedEnvValue>> bounded;
    bounded.reserve(set_count);
    for (size_t i = 0; i < set_count; ++i) {
        bounded.push_back(std::make_unique<ScopedEnvValue>(catalog_names[i].c_str()));
        bounded.back()->Set("1");
    }
    BootReport bounded_report = CleanReportFixture();
    const std::string bounded_json = blackwall::runtime::FormatBootReportJson(bounded_report);
    SX_REQUIRE(blackwall::runtime::ParseBootReportJson(bounded_json, &parsed, &error));
    SX_REQUIRE(parsed.armed_env_switches.count == set_count);
    SX_REQUIRE(parsed.armed_env_switches.switches.size() ==
               blackwall::kArmedSettingsSwitchLimit);
    for (size_t i = 0; i < parsed.armed_env_switches.switches.size(); ++i) {
        SX_REQUIRE(parsed.armed_env_switches.switches[i].name == catalog_names[i]);
        SX_REQUIRE(parsed.armed_env_switches.switches[i].value ==
                   (sorted_types[i] == "path" ? "set" : "1"));
    }
}

int main() {
    TestCleanReportRoundTrip();
    TestLastStageInBootReport();
    TestArmedEnvSwitchesInBootReport();
    TestReaderRefusesUnknownSchemaAndToleratesFutureMembers();
    TestFaultedSyntheticGuest();
    TestDeviceRemovalBootReportFields();
    TestDeviceRemovalComCacheCounters();
    TestBootReportSwapchainOutcome();
    TestBuildIdentityInBootReport();
#if defined(_WIN32)
    TestUnwritablePathKeepsBootResult();
    TestRunEvidenceAvSyncSwitchRestoredBetweenBoots();
    TestEvidenceOutDerivedSwitchesRestoredBetweenBoots();
    TestBootErrorReportCarriesRequestedSwitches();
    TestCleanSyntheticBootThroughRunner();
    TestFrameStallWatchdogThroughRunner();
    TestChildRunStatePageThroughRunner();
    TestChildEvidenceFinalizeThroughRunner();
    TestFrameCapThroughRunner();
    TestUncleanEndMarkerThroughRunner();
    TestFaultedSyntheticGuestThroughRunner();
    TestDeviceRemovalProbeThroughRunner();
    TestDeviceRemovalStopThroughRunner();
    TestRunEvidenceDirectoryThroughRunner();
    TestRunEvidenceDirectoryMemoryGrowthThroughRunner();
    TestEvidenceOutFoldsSiblingDocumentsThroughRunner();
    TestBootPlanInProcess();
    TestBootPrintPlanThroughRunner();
    TestVersionOutputThroughRunner();
    TestFrameLogSessionThroughRunner();
#else
    std::printf("[test_boot_report] runner boots are Windows-only; builder and reader tested\n");
#endif
    TestBootReportAudioSilentFallback();
    std::printf("[test_boot_report] PASSED\n");
    return 0;
}
