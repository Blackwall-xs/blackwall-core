// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

// Issue #569 - the boot-wide report under the `blackwall.boot-report/1` schema.
//
// The report is pure data: the runner fills a BootReport as the boot runs and
// this module formats, writes and reads it. The JSON reader reuses the small
// parser the diagnostic tool already ships (`blackwall::diag::Json`), so a
// malformed document is refused by the same rules as every other document the
// runner reads, and a member this build does not know is ignored.

#include "blackwall/runtime/boot_report.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>

#include "blackwall/audio/xaudio2_abi.h"
#if defined(_MSC_VER)
// The shared ABI header carries anonymous structs and unions, which MSVC /W4
// reports as C4201; the warning is turned off for that include only.
#pragma warning(push)
#pragma warning(disable : 4201)
#endif
#include "blackwall/gpu/d3d12_xs_abi.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#include "blackwall/core/atomic_write.h"
#include "blackwall/gpu/warm_manifest.h"
#include "blackwall/runtime/boot_trace.h"
#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/frame_stall_watchdog.h"
#include "blackwall/runtime/settings_catalog.h"
#include "blackwall/version.hpp"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace blackwall::runtime {

namespace {

std::string JsonEscape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    out.push_back('"');
    for (unsigned char ch : text) {
        switch (ch) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::string JsonStringOrNull(const std::string& value) {
    return value.empty() ? std::string("null") : JsonEscape(value);
}

std::string JsonBool(bool value) {
    return value ? "true" : "false";
}

std::string JsonCount(uint64_t value) {
    return std::to_string(static_cast<unsigned long long>(value));
}

// The armed report the crash observer writes. The observer runs on whatever
// thread faulted and at most once per fault: the exchange of the armed flag
// makes the second caller a no-op even if two threads fault together.
std::string g_fault_path;
BootReport g_fault_report;
std::atomic<bool> g_fault_armed{false};

// Fills the exit class and the fault fields of one fault. `guest` names which
// side faulted; the address itself is never part of what is stored.
void FillFaultFields(BootReport* report, bool guest, uint32_t code) {
    report->exit_class = guest ? BootExitClass::GuestFault : BootExitClass::HostFault;
    if (code == 0) {
        report->fault_class = "none";
        report->fault.clear();
        report->fault_code.clear();
        return;
    }
    report->fault_class = BootFaultClassName(code);
    char hex[16] = {};
    std::snprintf(hex, sizeof(hex), "0x%08X", code);
    report->fault_code = hex;
    report->fault = std::string(guest ? "guest " : "host ") + report->fault_class + " (" +
                    report->fault_code + ")";
}

// Issue #768: the silent XAudio2 output fallback fact as the loaded xaudio2_9
// shim holds it. The shim is a DLL with its own copy of this library, so its
// process-wide flag and counter are reachable only through the query it
// exports; the formatter asks the module already loaded into this process. No
// module loaded (the child path, or a boot that never called audio) leaves the
// fact false, and the report emits no member.
BootAudioSilentFallback QueryAudioSilentFallback() {
    BootAudioSilentFallback fact;
#if defined(_WIN32)
    HMODULE shim = GetModuleHandleA("xaudio2_9.dll");
    if (shim == nullptr) return fact;
    using QuerySilentStatsFn = int32_t (*)(XAUDIO2_SILENT_OUTPUT_STATS*);
    const QuerySilentStatsFn query = reinterpret_cast<QuerySilentStatsFn>(
        GetProcAddress(shim, "BlackwallXAudio2SilentOutputStats"));
    if (query == nullptr) return fact;
    XAUDIO2_SILENT_OUTPUT_STATS stats{};
    if (query(&stats) != 0) return fact;
    fact.count = stats.SilentFallbacks;
    fact.occurred = stats.SilentFallback != 0 || stats.SilentFallbacks != 0;
#endif
    return fact;
}

// Issue #1201: the armed runner environment switches the settings catalog
// knows, read from the process environment when the report is formatted.
BootArmedEnvSwitches QueryArmedEnvSwitches() {
    BootArmedEnvSwitches fact;
    fact.present = true;
    const blackwall::ArmedSettingsSwitches collected =
        blackwall::CollectArmedSettingsSwitches();
    fact.count = collected.total;
    for (const blackwall::ArmedSettingsSwitch& armed : collected.switches) {
        fact.switches.push_back(BootArmedEnvSwitch{armed.name, armed.value});
    }
    return fact;
}

// Issue #1202: the top-N unnamed probe slot hits as the loaded d3d12_xs shim
// counts them. The shim is a DLL with its own copy of the library, so the
// counters are reachable only through the telemetry query it exports; the
// formatter and the live evidence writer ask the module already loaded into
// this process. No module loaded leaves the list empty.
std::vector<gpu::d3d12x::VtableProbeSlotHit> QueryLoadedVtableProbeSlotsImpl() {
    std::vector<gpu::d3d12x::VtableProbeSlotHit> out;
#if defined(_WIN32)
    const HMODULE shim = GetModuleHandleA("d3d12_xs.dll");
    if (shim == nullptr) return out;
    using TelemetryFn = int32_t (*)(D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY*, uint32_t, uint32_t*);
    const TelemetryFn query = reinterpret_cast<TelemetryFn>(
        GetProcAddress(shim, "D3D12XboxGetVtableSlotTelemetry"));
    if (query == nullptr) return out;
    uint32_t count = 0;
    if (query(nullptr, 0, &count) != 0 || count == 0) return out;
    // A corrupt or runaway count never allocates unbounded memory here.
    const uint32_t bounded = count > 4096u ? 4096u : count;
    std::vector<D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY> entries(bounded);
    uint32_t filled = 0;
    if (query(entries.data(), bounded, &filled) != 0) return out;
    if (filled > bounded) filled = bounded;
    std::vector<gpu::d3d12x::VtableProbeCount> counts;
    counts.reserve(filled);
    for (uint32_t i = 0; i < filled; ++i) {
        gpu::d3d12x::VtableProbeCount entry;
        entry.interface_kind = entries[i].InterfaceKind;
        entry.slot = entries[i].Slot;
        entry.calls = entries[i].CallCount;
        counts.push_back(entry);
    }
    out = gpu::d3d12x::BuildVtableProbeSlotTopN(counts);
#endif
    return out;
}

constexpr uint32_t kDxgiDeviceRemoved = 0x887A0005u;
constexpr uint32_t kDxgiDeviceHung = 0x887A0006u;
constexpr uint32_t kDxgiDeviceReset = 0x887A0007u;
constexpr uint32_t kDxgiDriverInternalError = 0x887A0020u;

}  // namespace

std::vector<gpu::d3d12x::VtableProbeSlotHit> QueryLoadedVtableProbeSlots() {
    return QueryLoadedVtableProbeSlotsImpl();
}

const char* BootExitClassName(BootExitClass exit_class) noexcept {
    switch (exit_class) {
        case BootExitClass::Clean: return "clean";
        case BootExitClass::GuestFault: return "guest-fault";
        case BootExitClass::HostFault: return "host-fault";
        case BootExitClass::GuestNonZero: return "guest-exit-nonzero";
        case BootExitClass::Timeout: return "timeout";
        case BootExitClass::BootError: return "boot-error";
        case BootExitClass::Stall: return "stall";
    }
    return "boot-error";
}

bool BootExitClassFromName(const std::string& name, BootExitClass* out) noexcept {
    if (out == nullptr) return false;
    const BootExitClass classes[] = {
        BootExitClass::Clean,   BootExitClass::GuestFault, BootExitClass::HostFault,
        BootExitClass::GuestNonZero, BootExitClass::Timeout, BootExitClass::BootError,
        BootExitClass::Stall,
    };
    for (BootExitClass candidate : classes) {
        if (name == BootExitClassName(candidate)) {
            *out = candidate;
            return true;
        }
    }
    return false;
}

bool BootCodeNamesFrameStall(uint32_t code) noexcept {
    return static_cast<int>(code) == kFrameStallExitCode;
}

BootExitClass BootExitClassForProcessExit(bool timed_out, int exit_code,
                                          bool frame_stall_armed) noexcept {
    if (timed_out) return BootExitClass::Timeout;
    if (exit_code == 0) return BootExitClass::Clean;
    const uint32_t code = static_cast<uint32_t>(exit_code);
    if (frame_stall_armed && BootCodeNamesFrameStall(code)) return BootExitClass::Stall;
    if (BootCodeNamesDeviceLost(code)) return BootExitClass::HostFault;
    if (BootCodeNamesFault(code)) return BootExitClass::GuestFault;
    return BootExitClass::GuestNonZero;
}

const char* BootFaultClassName(uint32_t code) noexcept {
    if (code == 0) return "none";
    switch (code) {
        case 0x80000003u: return "breakpoint";
        case 0xC0000005u: return "access-violation";
        case 0xC000001Du: return "illegal-instruction";
        case 0xC00000FDu: return "stack-overflow";
        case 0xC0000409u: return "fast-fail";
        default: break;
    }
    // Any other NTSTATUS error-severity code (0xC0000000) is still a fault,
    // just not one this build names.
    if ((code & 0xF0000000u) == 0xC0000000u) return "other";
    return "none";
}

bool BootCodeNamesFault(uint32_t code) noexcept {
    return code == 0x80000003u ||
           std::strcmp(BootFaultClassName(code), "none") != 0;
}

const char* BootDeviceLostReasonName(uint32_t hresult) noexcept {
    switch (hresult) {
        case 0: return "none";
        case kDxgiDeviceRemoved: return "removed";
        case kDxgiDeviceHung: return "hung";
        case kDxgiDeviceReset: return "reset";
        case kDxgiDriverInternalError: return "driver-internal-error";
        default: return "unknown";
    }
}

bool BootCodeNamesDeviceLost(uint32_t hresult) noexcept {
    return hresult == kDxgiDeviceRemoved || hresult == kDxgiDeviceHung ||
           hresult == kDxgiDeviceReset || hresult == kDxgiDriverInternalError;
}

void ApplyBootDeviceRemoval(BootReport* report, int32_t hresult) {
    if (report == nullptr || hresult == 0) return;
    report->device_lost = true;
    report->device_lost_reason = BootDeviceLostReasonName(static_cast<uint32_t>(hresult));
    if (report->exit_class == BootExitClass::Clean) {
        report->exit_class = BootExitClass::HostFault;
    }
}

void ApplyBootDeviceRemovalSnapshot(BootReport* report,
                                    const BootDeviceRemovalSnapshot& snapshot) {
    if (report == nullptr || !snapshot.present) return;
    report->device_removal = snapshot;
}

void ApplyBootSwapchainOutcome(BootReport* report,
                               const BootSwapchainOutcome& outcome) {
    if (report == nullptr || !outcome.present) return;
    report->swapchain = outcome;
}

BootSwitches EffectiveBootSwitches(const EmulatorConfig& config,
                                   const BootModeSettings& mode) {
    BootSwitches switches;
    switches.headless = mode.headless;
    switches.in_process = mode.in_process;
    switches.import_routing = mode.import_routing;
    switches.tls_slot0_redirect = mode.tls_slot0_redirect;
    switches.prefer_warp = config.prefer_warp;
    const char* gpu_backend = std::getenv("BLACKWALL_GPU_BACKEND");
    switches.gpu_backend =
        (gpu_backend != nullptr &&
         (std::strcmp(gpu_backend, "vulkan") == 0 || std::strcmp(gpu_backend, "vkd3d") == 0))
            ? "vulkan"
            : "d3d12";
    switches.trace = config.trace;
    switches.boot_trace = config.boot_trace;
    switches.stats = config.stats;
    switches.fps_cap = config.fps_cap;
    switches.max_frames = config.max_frames;
    switches.force_relocate = config.force_relocate;
    switches.xmem_mapping = config.enable_xmem_mapping;
    switches.readiness_gate = config.enable_readiness_gate;
    switches.frame_log_session = config.enable_frame_log_session;
    switches.shader_heap_ceiling = config.enable_shader_heap_ceiling;
    switches.thread_placement = config.enable_thread_placement;
    switches.cores = config.core_selection;
    switches.reserved_cores = config.reserved_cores;
    switches.guest_cpu_topology = config.guest_cpu_topology;
    // Issue #1155: an existing BLACKWALL_PIPELINE_BOOK value is the caller's
    // directory; the boot publishes a resolved profile or run directory before
    // this helper is called.
    const char* warm_cache_dir = std::getenv("BLACKWALL_PIPELINE_BOOK");
    switches.warm_cache_dir = warm_cache_dir != nullptr ? warm_cache_dir : "";
    return switches;
}

BootReport MakeBootReport(const EmulatorConfig& config, const BootModeSettings& mode) {
    BootReport report;
    report.schema = kBootReportSchema;
    report.runner_version = kVersionString;
    report.build = CurrentBuildIdentity();
    report.exit_class = BootExitClass::BootError;
    report.switches = EffectiveBootSwitches(config, mode);
    return report;
}

void ApplyBootFault(BootReport* report, uint32_t code, uint64_t fault_address) {
    if (report == nullptr) return;
    const bool guest = fault_address >= kGuestBase && fault_address < kGuestLimit;
    FillFaultFields(report, guest, code);
}

void ApplyBootGuestExitFault(BootReport* report, uint32_t code) {
    if (report == nullptr) return;
    FillFaultFields(report, true, code);
}

BootWarmCacheStats MeasureBootWarmCache(const std::string& book_directory) {
    BootWarmCacheStats stats;
    if (book_directory.empty()) return stats;
    std::error_code ec;
    if (!std::filesystem::exists(book_directory, ec) || ec) return stats;
    const gpu::WarmCacheCoverageReport coverage = gpu::ComputeWarmCacheCoverage(book_directory);
    stats.measured = true;
    stats.recorded_states = coverage.recorded_states;
    stats.hit_count = coverage.hit_count;
    stats.miss_count = coverage.miss_count;
    stats.corrupt_count = coverage.corrupt_count;
    stats.blob_bytes = coverage.blob_bytes;
    stats.coverage_pct = coverage.coverage_pct;
    return stats;
}

std::string FormatBootReportJson(const BootReport& report) {
    std::string out;
    out.reserve(1024);
    out += "{\n";
    out += "  \"schema\": " + JsonEscape(report.schema) + ",\n";
    out += "  \"runner_version\": " + JsonEscape(report.runner_version) + ",\n";
    // Issue #1105: additive build identity object, written when the report
    // carries one; an older document without it keeps its earlier shape.
    if (report.build.present) {
        out += "  \"build\": {\n";
        out += "    \"commit\": " + JsonEscape(report.build.commit) + ",\n";
        out += "    \"dirty\": " + JsonBool(report.build.dirty) + ",\n";
        out += "    \"build_type\": " + JsonEscape(report.build.build_type) + ",\n";
        out += "    \"compiler\": " + JsonEscape(report.build.compiler) + ",\n";
        out += "    \"date\": " + JsonEscape(report.build.date) + "\n";
        out += "  },\n";
    }
    out += "  \"exit_class\": " + JsonEscape(BootExitClassName(report.exit_class)) + ",\n";
    out += "  \"frames_presented\": " + JsonCount(report.frames.presented) + ",\n";
    out += "  \"frames_refused\": " + JsonCount(report.frames.refused) + ",\n";
    out += "  \"frames_missed\": " + JsonCount(report.frames.missed) + ",\n";
    out += "  \"frames_late\": " + JsonCount(report.frames.late) + ",\n";
    // Issue #834: additive member written only when the frame cap stopped the
    // run, so a run with the switch unset keeps the earlier document.
    if (report.max_frames_stops != 0) {
        out += "  \"max_frames_stops\": " + JsonCount(report.max_frames_stops) + ",\n";
    }
    out += "  \"fault_class\": " + JsonEscape(report.fault_class) + ",\n";
    out += "  \"fault\": " + JsonStringOrNull(report.fault) + ",\n";
    out += "  \"fault_code\": " + JsonStringOrNull(report.fault_code) + ",\n";
    // Issue #1208: additive last stage mark, written on every exit path.
    out += "  \"last_stage\": " + JsonStringOrNull(report.last_stage) + ",\n";
    out += "  \"device_lost\": " + JsonBool(report.device_lost) + ",\n";
    out += "  \"device_lost_reason\": " + JsonEscape(report.device_lost_reason) + ",\n";

    // Issue #1202: additive member, written only when at least one unnamed
    // probe slot was called; a run that called no probe keeps the earlier
    // document. The loaded shim is asked first, and the report's own list is
    // used when no shim answered (a parsed or synthetic document).
    std::vector<gpu::d3d12x::VtableProbeSlotHit> probe_slots = report.probe_slots;
    const std::vector<gpu::d3d12x::VtableProbeSlotHit> live_probes =
        QueryLoadedVtableProbeSlotsImpl();
    if (!live_probes.empty()) probe_slots = live_probes;
    if (probe_slots.size() > gpu::d3d12x::kVtableProbeSlotTopN) {
        probe_slots.resize(gpu::d3d12x::kVtableProbeSlotTopN);
    }
    if (!probe_slots.empty()) {
        out += "  \"probe_slots\": [\n";
        for (size_t i = 0; i < probe_slots.size(); ++i) {
            out += "    {\n";
            out += "      \"descriptor\": " + JsonEscape(probe_slots[i].descriptor) + ",\n";
            out += "      \"calls\": " + JsonCount(probe_slots[i].calls) + "\n";
            out += "    }";
            out += (i + 1 < probe_slots.size()) ? ",\n" : "\n";
        }
        out += "  ],\n";
    }

    // Issue #1109: additive member, written only when the removal latch
    // published a memory and frame snapshot with the first removal; a healthy
    // run writes no device-removal block and keeps the earlier document.
    if (report.device_removal.present) {
        const BootDeviceRemovalSnapshot& removal = report.device_removal;
        out += "  \"device_removal\": {\n";
        out += "    \"tracked_gpu_bytes\": " + JsonCount(removal.tracked_gpu_bytes) + ",\n";
        out += "    \"gpu_budget_bytes\": " + JsonCount(removal.gpu_budget_bytes) + ",\n";
        out += "    \"gpu_usage_bytes\": " + JsonCount(removal.gpu_usage_bytes) + ",\n";
        out += "    \"peak_commit_bytes\": " + JsonCount(removal.peak_commit_bytes) + ",\n";
        out += "    \"rss_bytes\": " + JsonCount(removal.rss_bytes) + ",\n";
        out += "    \"frames_presented\": " + JsonCount(removal.frames_presented) + ",\n";
        out += "    \"in_flight_compiles\": " + JsonCount(removal.in_flight_compiles) + ",\n";
        out += "    \"ms_since_boot\": " + JsonCount(removal.ms_since_boot) + ",\n";
        out += "    \"compiles_created\": " + JsonCount(removal.compiles_created) + ",\n";
        // Issue #1223: the COM cache-record counters at that same removal.
        out += "    \"com_created\": " + JsonCount(removal.com_created) + ",\n";
        out += "    \"com_reused\": " + JsonCount(removal.com_reused) + ",\n";
        out += "    \"com_resident\": " + JsonCount(removal.com_resident) + ",\n";
        out += "    \"com_swept\": " + JsonCount(removal.com_swept) + ",\n";
        out += "    \"com_ceiling_refused\": " + JsonCount(removal.com_ceiling_refused) + "\n";
        out += "  },\n";
    }

    // Issue #1207: additive member, written only when the shim attempted a
    // swapchain; a run that never tried to create one keeps the earlier
    // document byte for byte.
    if (report.swapchain.present) {
        const BootSwapchainOutcome& chain = report.swapchain;
        out += "  \"swapchain\": {\n";
        out += "    \"created\": " + JsonBool(chain.created) + ",\n";
        out += "    \"result\": " + JsonEscape(chain.result) + ",\n";
        out += "    \"width\": " + JsonCount(chain.width) + ",\n";
        out += "    \"height\": " + JsonCount(chain.height) + ",\n";
        out += "    \"format\": " + JsonCount(chain.format) + ",\n";
        out += "    \"present_attempted\": " + JsonBool(chain.present_attempted) + "\n";
        out += "  },\n";
    }

    // Issue #1201: additive armed environment switches object, always written
    // by this build. A report that carries a collected member keeps it; a
    // live report reads the catalog switches from the process environment.
    const BootArmedEnvSwitches armed_env = report.armed_env_switches.present
                                               ? report.armed_env_switches
                                               : QueryArmedEnvSwitches();
    out += "  \"armed_env_switches\": {\n";
    out += "    \"count\": " + JsonCount(armed_env.count) + ",\n";
    out += "    \"switches\": [";
    if (!armed_env.switches.empty()) {
        out += "\n";
        for (size_t i = 0; i < armed_env.switches.size(); ++i) {
            out += "      {\n";
            out += "        \"name\": " + JsonEscape(armed_env.switches[i].name) + ",\n";
            out += "        \"value\": " + JsonEscape(armed_env.switches[i].value) + "\n";
            out += "      }";
            out += (i + 1 < armed_env.switches.size()) ? ",\n" : "\n";
        }
        out += "    ";
    }
    out += "]\n";
    out += "  },\n";

    // Issue #768: additive member, written only when the run fell back to the
    // silent XAudio2 output engine; a run with no fallback keeps the earlier
    // document byte for byte.
    BootAudioSilentFallback silent_fallback = report.audio_silent_fallback;
    const BootAudioSilentFallback live_fallback = QueryAudioSilentFallback();
    if (live_fallback.occurred) {
        silent_fallback.occurred = true;
        if (live_fallback.count > silent_fallback.count) silent_fallback.count = live_fallback.count;
    }
    if (silent_fallback.occurred || silent_fallback.count != 0) {
        if (silent_fallback.count == 0) silent_fallback.count = 1;
        out += "  \"audio_silent_fallback\": {\n";
        out += "    \"occurred\": true,\n";
        out += "    \"count\": " + JsonCount(silent_fallback.count) + "\n";
        out += "  },\n";
    }

    out += "  \"unclean_end\": {\n";
    out += "    \"marker_found\": " + JsonBool(report.unclean_end.marker_found) + ",\n";
    out += "    \"boot_id\": " + JsonStringOrNull(report.unclean_end.boot_id) + ",\n";
    out += "    \"started_unix_ms\": " + JsonCount(report.unclean_end.started_unix_ms) +
           ",\n";
    out += "    \"safe_mode_retry_armed\": " +
           JsonBool(report.unclean_end.safe_mode_retry_armed) + "\n";
    out += "  },\n";

    char pct[32] = {};
    std::snprintf(pct, sizeof(pct), "%.3f", report.warm_cache.coverage_pct);
    out += "  \"warm_cache\": {\n";
    out += "    \"measured\": " + JsonBool(report.warm_cache.measured) + ",\n";
    out += "    \"recorded_states\": " + JsonCount(report.warm_cache.recorded_states) + ",\n";
    out += "    \"hit_count\": " + JsonCount(report.warm_cache.hit_count) + ",\n";
    out += "    \"miss_count\": " + JsonCount(report.warm_cache.miss_count) + ",\n";
    out += "    \"corrupt_count\": " + JsonCount(report.warm_cache.corrupt_count) + ",\n";
    out += "    \"blob_bytes\": " + JsonCount(report.warm_cache.blob_bytes) + ",\n";
    out += "    \"coverage_pct\": ";
    out += pct;
    out += "\n";
    out += "  },\n";

    out += "  \"stages\": [";
    if (!report.stages.empty()) {
        out += "\n";
        for (size_t i = 0; i < report.stages.size(); ++i) {
            out += "    {\n";
            out += "      \"stage\": " + JsonEscape(report.stages[i].stage) + ",\n";
            out += "      \"ms\": " + JsonCount(report.stages[i].ms) + "\n";
            out += "    }";
            out += (i + 1 < report.stages.size()) ? ",\n" : "\n";
        }
        out += "  ";
    }
    out += "],\n";

    const BootSwitches& sw = report.switches;
    out += "  \"switches\": {\n";
    out += "    \"headless\": " + JsonBool(sw.headless) + ",\n";
    out += "    \"in_process\": " + JsonBool(sw.in_process) + ",\n";
    out += "    \"import_routing\": " + JsonBool(sw.import_routing) + ",\n";
    out += "    \"tls_slot0_redirect\": " + JsonBool(sw.tls_slot0_redirect) + ",\n";
    out += "    \"prefer_warp\": " + JsonBool(sw.prefer_warp) + ",\n";
    out += "    \"gpu_backend\": " + JsonEscape(sw.gpu_backend) + ",\n";
    out += "    \"trace\": " + JsonBool(sw.trace) + ",\n";
    out += "    \"boot_trace\": " + JsonBool(sw.boot_trace) + ",\n";
    out += "    \"stats\": " + JsonBool(sw.stats) + ",\n";
    out += "    \"fps_cap\": " + std::to_string(sw.fps_cap) + ",\n";
    out += "    \"max_frames\": " + std::to_string(sw.max_frames) + ",\n";
    out += "    \"force_relocate\": " + JsonBool(sw.force_relocate) + ",\n";
    out += "    \"xmem_mapping\": " + JsonBool(sw.xmem_mapping) + ",\n";
    out += "    \"readiness_gate\": " + JsonBool(sw.readiness_gate) + ",\n";
    out += "    \"frame_log_session\": " + JsonBool(sw.frame_log_session) + ",\n";
    out += "    \"shader_heap_ceiling\": " + JsonBool(sw.shader_heap_ceiling) + ",\n";
    out += "    \"thread_placement\": " + JsonBool(sw.thread_placement) + ",\n";
    out += "    \"cores\": " + JsonEscape(sw.cores) + ",\n";
    out += "    \"reserved_cores\": " + JsonEscape(sw.reserved_cores) + ",\n";
    if (sw.warm_cache_dir.empty()) {
        out += "    \"guest_cpu_topology\": " + JsonEscape(sw.guest_cpu_topology) + "\n";
    } else {
        out += "    \"guest_cpu_topology\": " + JsonEscape(sw.guest_cpu_topology) + ",\n";
        out += "    \"warm_cache_dir\": " + JsonEscape(sw.warm_cache_dir) + "\n";
    }
    out += "  }\n";
    out += "}\n";
    return out;
}

Status WriteBootReportJson(const std::string& path, const BootReport& report) {
    if (path.empty()) {
        return Status::Error(StatusCode::InvalidArgument, "Boot report path is empty");
    }
    const std::string text = FormatBootReportJson(report);
    // Review N1: written beside the target and replaced under the retry policy
    // every other persisted document uses, so a reader racing the write sees
    // the previous complete document or the new one, never a torn one.
    const AtomicWriteOutcome outcome =
        WriteFileAtomicWithRetry(path, text.data(), text.size());
    if (!outcome.ok) {
        if (outcome.attempts == 0) {
            return Status::Error(StatusCode::IoError,
                                 "Cannot open boot report for writing: " + path);
        }
        return Status::Error(StatusCode::IoError, "Failed while writing boot report: " + path);
    }
    return Status::Ok();
}

bool ParseBootReportJson(const std::string& text, BootReport* out, std::string* error) {
    std::string local_error;
    std::string* err = error != nullptr ? error : &local_error;
    err->clear();
    if (out == nullptr) {
        *err = "no destination for the boot report";
        return false;
    }
    diag::Json doc;
    if (!diag::Json::Parse(text, &doc, err)) return false;
    if (doc.type != diag::Json::Type::kObject) {
        *err = "boot report is not a JSON object";
        return false;
    }
    const diag::Json* schema = doc.Find("schema");
    if (schema == nullptr || schema->type != diag::Json::Type::kString) {
        *err = std::string("unknown boot report schema tag: no string \"schema\" (expected \"") +
               kBootReportSchema + "\")";
        return false;
    }
    if (schema->text != kBootReportSchema) {
        *err = "unknown boot report schema tag \"" + schema->text + "\" (expected \"" +
               kBootReportSchema + "\")";
        return false;
    }

    BootReport report;
    report.schema = schema->text;

    const diag::Json* exit_class = doc.Find("exit_class");
    if (exit_class == nullptr || exit_class->type != diag::Json::Type::kString) {
        *err = "boot report has no string \"exit_class\"";
        return false;
    }
    if (!BootExitClassFromName(exit_class->text, &report.exit_class)) {
        *err = "unknown boot report exit class \"" + exit_class->text + "\"";
        return false;
    }

    auto read_string = [&](const diag::Json* object, const char* key,
                           std::string* target) -> bool {
        const diag::Json* value = object->Find(key);
        if (value == nullptr || value->type == diag::Json::Type::kNull) return true;
        if (value->type != diag::Json::Type::kString) {
            *err = std::string("boot report member \"") + key + "\" is not a string";
            return false;
        }
        *target = value->text;
        return true;
    };
    auto read_bool = [&](const diag::Json* object, const char* key, bool* target) -> bool {
        const diag::Json* value = object->Find(key);
        if (value == nullptr) return true;
        if (value->type != diag::Json::Type::kBool) {
            *err = std::string("boot report member \"") + key + "\" is not a bool";
            return false;
        }
        *target = value->boolean;
        return true;
    };
    auto read_count = [&](const diag::Json* object, const char* key, uint64_t* target) -> bool {
        const diag::Json* value = object->Find(key);
        if (value == nullptr) return true;
        if (value->type != diag::Json::Type::kNumber || !std::isfinite(value->number) ||
            value->number < 0.0 || std::floor(value->number) != value->number) {
            *err = std::string("boot report member \"") + key +
                   "\" is not a whole non-negative number";
            return false;
        }
        // Review N3: refuse a count outside the exact double-integer range
        // instead of casting an out-of-range double to uint64_t.
        if (value->number > 9007199254740991.0) {
            *err = std::string("boot report member \"") + key + "\" is out of range";
            return false;
        }
        *target = static_cast<uint64_t>(value->number);
        return true;
    };

    if (!read_string(&doc, "runner_version", &report.runner_version)) return false;
    // Issue #1105: additive build identity object; an older document without
    // it parses with an absent identity and a wrong type is refused.
    const diag::Json* build = doc.Find("build");
    if (build != nullptr) {
        if (build->type != diag::Json::Type::kObject) {
            *err = "boot report member \"build\" is not an object";
            return false;
        }
        report.build.present = true;
        if (!read_string(build, "commit", &report.build.commit)) return false;
        if (!read_bool(build, "dirty", &report.build.dirty)) return false;
        if (!read_string(build, "build_type", &report.build.build_type)) return false;
        if (!read_string(build, "compiler", &report.build.compiler)) return false;
        if (!read_string(build, "date", &report.build.date)) return false;
    }
    if (!read_count(&doc, "frames_presented", &report.frames.presented)) return false;
    if (!read_count(&doc, "frames_refused", &report.frames.refused)) return false;
    if (!read_count(&doc, "frames_missed", &report.frames.missed)) return false;
    if (!read_count(&doc, "frames_late", &report.frames.late)) return false;
    // Issue #834: optional additive member; an older document reads zero.
    if (!read_count(&doc, "max_frames_stops", &report.max_frames_stops)) return false;
    if (!read_string(&doc, "fault_class", &report.fault_class)) return false;
    if (!read_string(&doc, "fault", &report.fault)) return false;
    if (!read_string(&doc, "fault_code", &report.fault_code)) return false;
    // Issue #1208: optional additive stage mark; an older document reads empty.
    if (!read_string(&doc, "last_stage", &report.last_stage)) return false;
    if (!read_bool(&doc, "device_lost", &report.device_lost)) return false;
    if (!read_string(&doc, "device_lost_reason", &report.device_lost_reason)) return false;

    // Issue #1202: the probe slot list is optional; an older document without
    // it carries no entries, a malformed entry is refused.
    const diag::Json* probe_slots = doc.Find("probe_slots");
    if (probe_slots != nullptr) {
        if (probe_slots->type != diag::Json::Type::kArray) {
            *err = "boot report member \"probe_slots\" is not an array";
            return false;
        }
        for (const diag::Json& item : probe_slots->array) {
            if (item.type != diag::Json::Type::kObject) {
                *err = "boot report member \"probe_slots\" carries a non-object entry";
                return false;
            }
            const diag::Json* descriptor = item.Find("descriptor");
            if (descriptor == nullptr || descriptor->type != diag::Json::Type::kString ||
                descriptor->text.empty()) {
                *err = "boot report probe_slots entry has no descriptor string";
                return false;
            }
            uint64_t calls = 0;
            if (!read_count(&item, "calls", &calls) || calls == 0) {
                *err = "boot report probe_slots entry has no whole positive calls count";
                return false;
            }
            if (report.probe_slots.size() < gpu::d3d12x::kVtableProbeSlotTopN) {
                gpu::d3d12x::VtableProbeSlotHit hit;
                hit.descriptor = descriptor->text;
                hit.calls = calls;
                report.probe_slots.push_back(hit);
            }
        }
    }

    // Issue #1109: the device-removal snapshot is optional; an older document
    // without it parses with an absent snapshot and a wrong type is refused.
    const diag::Json* device_removal = doc.Find("device_removal");
    if (device_removal != nullptr) {
        if (device_removal->type != diag::Json::Type::kObject) {
            *err = "boot report member \"device_removal\" is not an object";
            return false;
        }
        report.device_removal.present = true;
        if (!read_count(device_removal, "tracked_gpu_bytes",
                        &report.device_removal.tracked_gpu_bytes)) return false;
        if (!read_count(device_removal, "gpu_budget_bytes",
                        &report.device_removal.gpu_budget_bytes)) return false;
        if (!read_count(device_removal, "gpu_usage_bytes",
                        &report.device_removal.gpu_usage_bytes)) return false;
        if (!read_count(device_removal, "peak_commit_bytes",
                        &report.device_removal.peak_commit_bytes)) return false;
        if (!read_count(device_removal, "rss_bytes", &report.device_removal.rss_bytes)) {
            return false;
        }
        if (!read_count(device_removal, "frames_presented",
                        &report.device_removal.frames_presented)) return false;
        if (!read_count(device_removal, "in_flight_compiles",
                        &report.device_removal.in_flight_compiles)) return false;
        if (!read_count(device_removal, "ms_since_boot",
                        &report.device_removal.ms_since_boot)) return false;
        if (!read_count(device_removal, "compiles_created",
                        &report.device_removal.compiles_created)) return false;
        // Issue #1223: the COM cache-record counters are additive; an older
        // document without them reads every one of them as zero.
        if (!read_count(device_removal, "com_created",
                        &report.device_removal.com_created)) return false;
        if (!read_count(device_removal, "com_reused",
                        &report.device_removal.com_reused)) return false;
        if (!read_count(device_removal, "com_resident",
                        &report.device_removal.com_resident)) return false;
        if (!read_count(device_removal, "com_swept",
                        &report.device_removal.com_swept)) return false;
        if (!read_count(device_removal, "com_ceiling_refused",
                        &report.device_removal.com_ceiling_refused)) return false;
    }

    // Issue #1207: the swapchain outcome is optional; an older document
    // without it parses with an absent outcome and a wrong type is refused.
    const diag::Json* swapchain = doc.Find("swapchain");
    if (swapchain != nullptr) {
        if (swapchain->type != diag::Json::Type::kObject) {
            *err = "boot report member \"swapchain\" is not an object";
            return false;
        }
        report.swapchain.present = true;
        if (!read_bool(swapchain, "created", &report.swapchain.created)) return false;
        if (!read_string(swapchain, "result", &report.swapchain.result)) return false;
        uint64_t width = 0;
        uint64_t height = 0;
        uint64_t format = 0;
        if (!read_count(swapchain, "width", &width)) return false;
        if (!read_count(swapchain, "height", &height)) return false;
        if (!read_count(swapchain, "format", &format)) return false;
        if (width > 0xFFFFFFFFull || height > 0xFFFFFFFFull || format > 0xFFFFFFFFull) {
            *err = "boot report member \"swapchain\" size or format is out of range";
            return false;
        }
        report.swapchain.width = static_cast<uint32_t>(width);
        report.swapchain.height = static_cast<uint32_t>(height);
        report.swapchain.format = static_cast<uint32_t>(format);
        if (!read_bool(swapchain, "present_attempted",
                       &report.swapchain.present_attempted)) return false;
    }

    // Issue #768: the silent fallback member is optional; an older document
    // without it reads a false, zero fact.
    const diag::Json* audio_fallback = doc.Find("audio_silent_fallback");
    if (audio_fallback != nullptr) {
        if (audio_fallback->type != diag::Json::Type::kObject) {
            *err = "boot report member \"audio_silent_fallback\" is not an object";
            return false;
        }
        if (!read_bool(audio_fallback, "occurred", &report.audio_silent_fallback.occurred)) return false;
        if (!read_count(audio_fallback, "count", &report.audio_silent_fallback.count)) return false;
    }

    // Issue #1201: the armed environment switches object is optional; an older
    // document without it parses with present false, and a wrong type is
    // refused.
    const diag::Json* armed_env = doc.Find("armed_env_switches");
    if (armed_env != nullptr) {
        if (armed_env->type != diag::Json::Type::kObject) {
            *err = "boot report member \"armed_env_switches\" is not an object";
            return false;
        }
        report.armed_env_switches.present = true;
        if (!read_count(armed_env, "count", &report.armed_env_switches.count)) return false;
        const diag::Json* switches = armed_env->Find("switches");
        if (switches != nullptr) {
            if (switches->type != diag::Json::Type::kArray) {
                *err = "boot report member \"armed_env_switches.switches\" is not an array";
                return false;
            }
            for (const diag::Json& entry : switches->array) {
                if (entry.type != diag::Json::Type::kObject) {
                    *err = "an \"armed_env_switches\" entry is not an object";
                    return false;
                }
                const diag::Json* name = entry.Find("name");
                const diag::Json* value = entry.Find("value");
                if (name == nullptr || name->type != diag::Json::Type::kString ||
                    value == nullptr || value->type != diag::Json::Type::kString) {
                    *err = "an \"armed_env_switches\" entry has no string name or value";
                    return false;
                }
                report.armed_env_switches.switches.push_back(
                    BootArmedEnvSwitch{name->text, value->text});
            }
        }
    }

    // Issue #759: the unclean-end members are additive; a document written
    // before them parses with the defaults, a wrong type is refused.
    const diag::Json* unclean = doc.Find("unclean_end");
    if (unclean != nullptr) {
        if (unclean->type != diag::Json::Type::kObject) {
            *err = "boot report member \"unclean_end\" is not an object";
            return false;
        }
        if (!read_bool(unclean, "marker_found", &report.unclean_end.marker_found)) {
            return false;
        }
        if (!read_string(unclean, "boot_id", &report.unclean_end.boot_id)) return false;
        if (!read_count(unclean, "started_unix_ms", &report.unclean_end.started_unix_ms)) {
            return false;
        }
        if (!read_bool(unclean, "safe_mode_retry_armed",
                       &report.unclean_end.safe_mode_retry_armed)) {
            return false;
        }
    }

    const diag::Json* warm = doc.Find("warm_cache");
    if (warm != nullptr) {
        if (warm->type != diag::Json::Type::kObject) {
            *err = "boot report member \"warm_cache\" is not an object";
            return false;
        }
        if (!read_bool(warm, "measured", &report.warm_cache.measured)) return false;
        if (!read_count(warm, "recorded_states", &report.warm_cache.recorded_states)) return false;
        if (!read_count(warm, "hit_count", &report.warm_cache.hit_count)) return false;
        if (!read_count(warm, "miss_count", &report.warm_cache.miss_count)) return false;
        if (!read_count(warm, "corrupt_count", &report.warm_cache.corrupt_count)) return false;
        if (!read_count(warm, "blob_bytes", &report.warm_cache.blob_bytes)) return false;
        const diag::Json* pct = warm->Find("coverage_pct");
        if (pct != nullptr) {
            if (pct->type != diag::Json::Type::kNumber || !std::isfinite(pct->number)) {
                *err = "boot report member \"coverage_pct\" is not a number";
                return false;
            }
            report.warm_cache.coverage_pct = pct->number;
        }
    }

    const diag::Json* stages = doc.Find("stages");
    if (stages != nullptr) {
        if (stages->type != diag::Json::Type::kArray) {
            *err = "boot report member \"stages\" is not an array";
            return false;
        }
        for (const diag::Json& entry : stages->array) {
            if (entry.type != diag::Json::Type::kObject) {
                *err = "a \"stages\" entry is not an object";
                return false;
            }
            const diag::Json* name = entry.Find("stage");
            if (name == nullptr || name->type != diag::Json::Type::kString) {
                *err = "a \"stages\" entry has no string \"stage\"";
                return false;
            }
            BootStageTiming timing;
            timing.stage = name->text;
            if (!read_count(&entry, "ms", &timing.ms)) return false;
            report.stages.push_back(timing);
        }
    }

    const diag::Json* switches = doc.Find("switches");
    if (switches != nullptr) {
        if (switches->type != diag::Json::Type::kObject) {
            *err = "boot report member \"switches\" is not an object";
            return false;
        }
        BootSwitches& sw = report.switches;
        if (!read_bool(switches, "headless", &sw.headless)) return false;
        if (!read_bool(switches, "in_process", &sw.in_process)) return false;
        if (!read_bool(switches, "import_routing", &sw.import_routing)) return false;
        if (!read_bool(switches, "tls_slot0_redirect", &sw.tls_slot0_redirect)) return false;
        if (!read_bool(switches, "prefer_warp", &sw.prefer_warp)) return false;
        if (!read_string(switches, "gpu_backend", &sw.gpu_backend)) return false;
        if (!read_bool(switches, "trace", &sw.trace)) return false;
        if (!read_bool(switches, "boot_trace", &sw.boot_trace)) return false;
        if (!read_bool(switches, "stats", &sw.stats)) return false;
        if (!read_bool(switches, "force_relocate", &sw.force_relocate)) return false;
        if (!read_bool(switches, "xmem_mapping", &sw.xmem_mapping)) return false;
        if (!read_bool(switches, "readiness_gate", &sw.readiness_gate)) return false;
        if (!read_bool(switches, "frame_log_session", &sw.frame_log_session)) return false;
        if (!read_bool(switches, "shader_heap_ceiling", &sw.shader_heap_ceiling)) return false;
        if (!read_bool(switches, "thread_placement", &sw.thread_placement)) return false;
        if (!read_string(switches, "cores", &sw.cores)) return false;
        if (!read_string(switches, "reserved_cores", &sw.reserved_cores)) return false;
        if (!read_string(switches, "guest_cpu_topology", &sw.guest_cpu_topology)) return false;
        if (!read_string(switches, "warm_cache_dir", &sw.warm_cache_dir)) return false;

        const diag::Json* fps = switches->Find("fps_cap");
        if (fps != nullptr) {
            if (fps->type != diag::Json::Type::kNumber || !std::isfinite(fps->number) ||
                std::floor(fps->number) != fps->number || fps->number < -2147483648.0 ||
                fps->number > 2147483647.0) {
                *err = "boot report member \"fps_cap\" is not a whole 32-bit number";
                return false;
            }
            sw.fps_cap = static_cast<int32_t>(fps->number);
        }
        uint64_t max_frames = sw.max_frames;
        if (!read_count(switches, "max_frames", &max_frames)) return false;
        if (max_frames > 4294967295ull) {
            *err = "boot report member \"max_frames\" is out of range";
            return false;
        }
        sw.max_frames = static_cast<uint32_t>(max_frames);
    }

    *out = report;
    return true;
}

bool ParseBootReportFaultCode(const std::string& text, uint32_t* out) noexcept {
    if (out == nullptr || text.size() < 3) return false;
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t')) ++begin;
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;
    if (end - begin < 3) return false;
    if (text[begin] != '0' || (text[begin + 1] != 'x' && text[begin + 1] != 'X')) return false;
    uint64_t value = 0;
    for (size_t i = begin + 2; i < end; ++i) {
        const char ch = text[i];
        int digit = -1;
        if (ch >= '0' && ch <= '9') digit = ch - '0';
        else if (ch >= 'a' && ch <= 'f') digit = 10 + (ch - 'a');
        else if (ch >= 'A' && ch <= 'F') digit = 10 + (ch - 'A');
        if (digit < 0) return false;
        value = (value << 4) | static_cast<uint64_t>(digit);
        if (value > 0xFFFFFFFFull) return false;
    }
    *out = static_cast<uint32_t>(value);
    return true;
}

void ArmBootReportForFault(const std::string& path, const BootReport& pending) {
    if (path.empty() || path == "-") {
        DisarmBootReportForFault();
        return;
    }
    g_fault_path = path;
    g_fault_report = pending;
    g_fault_armed.store(true, std::memory_order_release);
}

void DisarmBootReportForFault() {
    g_fault_armed.store(false, std::memory_order_release);
}

bool BootReportArmedForFault() noexcept {
    return g_fault_armed.load(std::memory_order_acquire);
}

void BootReportCrashObserver(const CrashFaultInfo& info) {
    if (!g_fault_armed.exchange(false, std::memory_order_acq_rel)) return;
    BootReport report = g_fault_report;
    // Issue #1208: the stage mark at the moment of the fault names where the
    // boot died, past whatever the armed snapshot carried.
    const std::string live_stage = CurrentBootTraceStage();
    if (!live_stage.empty()) report.last_stage = live_stage;
    ApplyBootFault(&report, info.code, info.fault_address);
    (void)WriteBootReportJson(g_fault_path, report);
}

}  // namespace blackwall::runtime
