// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #569: the boot-wide report, one JSON document per boot under the
// `blackwall.boot-report/1` schema.
//
// docs/LAUNCHER_REQUIREMENTS.md section 4 names this document as the
// runner-published record of one boot: exit class, frame counts, fault class
// and device-lost fields, warm-cache statistics, stage timings and the
// switches in effect. It is written whenever a boot asks for one
// (`--report <path>`, `EmulatorConfig::report_path`), on every path a boot can
// leave by: a clean exit, a guest fault, a host fault and an early error that
// stops the boot before the guest is entered.
//
// Nothing here names a title, a package, a guest address or a user path: the
// document is generic and safe to hand to a launcher, a support zip or a run
// evidence verifier. A reader refuses any schema tag other than
// `blackwall.boot-report/1` and tolerates members it does not know, so a newer
// writer still opens on an older reader.

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/core/config.h"
#include "blackwall/core/status.h"
#include "blackwall/gpu/d3d12_xs_vtable_map.h"
#include "blackwall/runtime/crash_report.h"
#include "blackwall/version.hpp"

namespace blackwall::runtime {

// The schema tag this build writes and the only tag its reader accepts.
inline constexpr const char* kBootReportSchema = "blackwall.boot-report/1";

// How the boot left. `Clean` is the only class the playability criteria of
// docs/TITLE_BRINGUP.md section 9 count as a successful boot; every other
// class names why the run ended early.
enum class BootExitClass : uint8_t {
    Clean = 0,      // the guest returned zero and the boot ran to its end
    GuestFault,     // an unhandled exception inside the guest image
    HostFault,      // an unhandled exception outside the guest image
    GuestNonZero,   // the guest returned or exited with a non-zero code
    Timeout,        // a child boot outlived its bounded wait and was stopped
    BootError,      // the boot did not reach the guest (package, loader or init error)
    Stall,          // the frame-stall watchdog ended the run (issue #617)
};

const char* BootExitClassName(BootExitClass exit_class) noexcept;
bool BootExitClassFromName(const std::string& name, BootExitClass* out) noexcept;

// Issue #617: the exit class of a child-process exit code. `timed_out` names
// the bounded wait, a DXGI removal code HostFault, an exception code
// GuestFault, 0 Clean and any other non-zero code GuestNonZero. The frame-stall
// exit code (86) names Stall only when `frame_stall_armed` is true (the
// BLACKWALL_FRAME_STALL_MS switch that arms the watchdog is set): without the
// switch a guest's own exit 86 keeps the pre-#617 GuestNonZero class. The
// watchdog's own in-process exit path states Stall directly.
BootExitClass BootExitClassForProcessExit(bool timed_out, int exit_code,
                                          bool frame_stall_armed = false) noexcept;

// True for the frame-stall watchdog exit code (issue #617).
bool BootCodeNamesFrameStall(uint32_t code) noexcept;

// The fault class of an exception code: "access-violation" for 0xC0000005,
// "illegal-instruction", "breakpoint", "stack-overflow", "fast-fail", "other"
// for any other NTSTATUS error code, and "none" when the code is zero or not
// an exception code. The class is a name, never an address.
const char* BootFaultClassName(uint32_t code) noexcept;

// True for the NTSTATUS breakpoint code and the error-severity codes, so a
// child-process exit code can be told apart from an ordinary non-zero exit.
bool BootCodeNamesFault(uint32_t code) noexcept;

// The device-lost reason of an HRESULT: "none" for S_OK, "removed", "hung",
// "reset" or "driver-internal-error" for the four DXGI removal codes, and
// "unknown" for any other value.
const char* BootDeviceLostReasonName(uint32_t hresult) noexcept;

// True for the four DXGI device-removal codes.
bool BootCodeNamesDeviceLost(uint32_t hresult) noexcept;

// The frame counts the boot observed. `presented`, `refused`, `missed` and
// `late` come from the present schedule; a boot that presented nothing leaves
// them zero.
struct BootFrameCounts {
    uint64_t presented = 0;
    uint64_t refused = 0;
    uint64_t missed = 0;
    uint64_t late = 0;
};

// The warm pipeline book statistics the boot found, from
// `ComputeWarmCacheCoverage`. `measured` is false when the boot had no book
// directory to measure, in which case the counters are zero.
struct BootWarmCacheStats {
    bool measured = false;
    uint64_t recorded_states = 0;
    uint64_t hit_count = 0;
    uint64_t miss_count = 0;
    uint64_t corrupt_count = 0;
    uint64_t blob_bytes = 0;
    double coverage_pct = 0.0;
};

// Issue #768: the silent XAudio2 output fallback fact. `occurred` is true when
// the run created a silent null output engine (no host audio device, or the
// switch forced silence), and `count` is how many silent engines were created.
// The formatter reads the process-wide flag and counter the xaudio2_9 shim
// exports and emits the member only when a fallback occurred, so a run with no
// fallback keeps the pre-#768 document. A reader tolerates the member absent.
struct BootAudioSilentFallback {
    bool occurred = false;
    uint64_t count = 0;
};

// Issue #1109: the memory and frame snapshot the shim captured at the first
// device removal, folded into the report as the additive `device_removal`
// object. `present` is true only when the removal latch answered a non-zero
// reason and the snapshot was published with it; a healthy run leaves it false
// and writes no `device_removal` member. Every figure is a byte count, a count
// or milliseconds, and a figure the host could not answer is zero.
struct BootDeviceRemovalSnapshot {
    bool present = false;
    uint64_t tracked_gpu_bytes = 0;
    uint64_t gpu_budget_bytes = 0;
    uint64_t gpu_usage_bytes = 0;
    uint64_t peak_commit_bytes = 0;
    uint64_t rss_bytes = 0;
    uint64_t frames_presented = 0;
    uint64_t in_flight_compiles = 0;
    uint64_t ms_since_boot = 0;
    uint64_t compiles_created = 0;
    // Issue #1223: the COM cache-record counters at the first removal. An
    // earlier report without these keys reads every one of them as zero.
    uint64_t com_created = 0;
    uint64_t com_reused = 0;
    uint64_t com_resident = 0;
    uint64_t com_swept = 0;
    uint64_t com_ceiling_refused = 0;
};

// Issue #1207: the swapchain creation outcome and the first present attempt
// the d3d12_xs shim published for the run, folded into the report as the
// additive `swapchain` object. `present` is true only when a swapchain
// creation was attempted; a boot that never tried to create one writes no
// `swapchain` member and keeps the earlier document. `result` is a short
// token: "ok" for a created chain, "no-window", "no-factory" or
// "create-failed" for a refusal, and "not-attempted" when nothing was tried.
// `width`, `height` and `format` are the requested DXGI values.
struct BootSwapchainOutcome {
    bool present = false;
    bool created = false;
    std::string result = "not-attempted";
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    bool present_attempted = false;
};

// Issue #1201: one runner environment switch from the settings catalog that is
// set in the process environment, with its value as a short token. A
// path-valued switch carries the token "set" and never the path.
struct BootArmedEnvSwitch {
    std::string name;
    std::string value;
};

// Issue #1201: the armed runner environment switches in effect when the report
// was formatted, emitted as the additive `armed_env_switches` object. `count`
// is how many catalog switches the process environment set, and `switches`
// lists at most 32 of them in sorted name order. `present` is false only for
// a document written before the member existed.
struct BootArmedEnvSwitches {
    bool present = false;
    uint64_t count = 0;
    std::vector<BootArmedEnvSwitch> switches;
};

// One timed stage of the boot, in whole milliseconds.
struct BootStageTiming {
    std::string stage;  // "inspect", "prepare", "map", "guest", "spawn", "wait"
    uint64_t ms = 0;
};

// The switches the boot actually ran with: the four resolved boot-mode
// switches and the runner configuration fields that shape a run. Every value
// is a switch name, a bool, a small number or a short token, except the
// resolved warm cache directory (issue #1155), which is emitted only when a
// profile cache_dir or run directory supplied one.
struct BootSwitches {
    bool headless = false;
    bool in_process = true;
    bool import_routing = true;
    bool tls_slot0_redirect = true;
    bool prefer_warp = false;
    std::string gpu_backend;  // "d3d12" or "vulkan"
    bool trace = false;
    bool boot_trace = false;
    bool stats = false;
    int32_t fps_cap = -1;
    uint32_t max_frames = 0;
    bool force_relocate = false;
    bool xmem_mapping = false;
    bool readiness_gate = false;
    bool frame_log_session = false;
    bool shader_heap_ceiling = false;
    bool thread_placement = false;
    std::string cores;
    std::string reserved_cores;
    std::string guest_cpu_topology;
    // Issue #1155: the resolved warm cache and pipeline book directory, empty
    // when no caller value, profile cache_dir or run directory supplied one.
    std::string warm_cache_dir;
};

// Issue #759: the unclean-end marker the boot found when it started, from the
// documented marker directory (BLACKWALL_UNCLEAN_END_DIR). `marker_found` is
// true when a marker file from a previous run existed; `boot_id` and
// `started_unix_ms` are that marker's own values (empty and zero when none was
// found or it was refused); `safe_mode_retry_armed` is true when the marker
// armed this boot's one-time safe-mode retry. A token, a count and booleans
// only: never a title, a path or an address.
struct BootUncleanEnd {
    bool marker_found = false;
    std::string boot_id;
    uint64_t started_unix_ms = 0;
    bool safe_mode_retry_armed = false;
};

// One boot, as the report carries it.
struct BootReport {
    std::string schema = kBootReportSchema;
    std::string runner_version;  // blackwall::kVersionString
    // Issue #1105: additive build identity, emitted as the "build" object when
    // present. An older document without it parses with present false.
    BuildIdentity build;
    BootExitClass exit_class = BootExitClass::BootError;
    BootFrameCounts frames;
    // Issue #834: how many times the published maximum-frames cap stopped the
    // run cleanly in the shim present path. Emitted as `max_frames_stops` only
    // when non-zero, so an uncapped run keeps the same document.
    uint64_t max_frames_stops = 0;
    std::string fault_class = "none";  // BootFaultClassName
    // The first fault line, empty when no fault was recorded (written as null).
    std::string fault;
    // The exception code as 0x%08X, empty when no fault was recorded (null).
    std::string fault_code;
    // Issue #1208: the last boot stage mark reached, written on every exit
    // path ("inspect", "prepare", "map", "guest", "spawn", "wait", "first
    // state", "first present"). Additive: an older document without the
    // member parses with it empty.
    std::string last_stage;
    bool device_lost = false;
    std::string device_lost_reason = "none";  // BootDeviceLostReasonName
    // Issue #768: emitted as `audio_silent_fallback` only when a fallback
    // occurred; absent from the document when no silent engine was created.
    BootAudioSilentFallback audio_silent_fallback;
    // Issue #1109: the memory and frame snapshot taken at the first removal,
    // emitted as `device_removal` only when a removal was recorded.
    BootDeviceRemovalSnapshot device_removal;
    // Issue #1207: the swapchain creation outcome and first present attempt,
    // emitted as `swapchain` only when a swapchain creation was attempted.
    BootSwapchainOutcome swapchain;
    BootUncleanEnd unclean_end;               // issue #759
    // Issue #1201: the armed runner environment switches.
    BootArmedEnvSwitches armed_env_switches;
    // Issue #1202: the bounded top-N unnamed probe slots a run hit, each named
    // mechanically from its table position and carrying its call count. Emitted
    // as `probe_slots` only when at least one probe was called; a run that
    // called no probe writes no member and keeps the earlier document.
    std::vector<gpu::d3d12x::VtableProbeSlotHit> probe_slots;
    BootWarmCacheStats warm_cache;
    std::vector<BootStageTiming> stages;
    BootSwitches switches;
};

// The switches a boot runs with, from the runner configuration and the
// resolved boot mode. The GPU backend is read from the switch the runner
// publishes (`BLACKWALL_GPU_BACKEND`: "vulkan" or "vkd3d" selects Vulkan,
// anything else D3D12).
BootSwitches EffectiveBootSwitches(const EmulatorConfig& config,
                                   const BootModeSettings& mode);

// The report for a boot that has not finished yet: the schema tag, the runner
// version, the effective switches, exit class BootError and the zeroed
// counters. The runner fills the rest as it observes it.
BootReport MakeBootReport(const EmulatorConfig& config,
                          const BootModeSettings& mode);

// Applies an unhandled exception to the report: the exit class becomes
// GuestFault when `fault_address` lies in the guest window and HostFault
// otherwise; the fault class, the fault code and the fault line come from the
// exception code. The address is compared and never stored, so no guest
// address reaches the document.
void ApplyBootFault(BootReport* report, uint32_t code, uint64_t fault_address);

// Issue #837: applies a device removal the shim's removal latch published:
// sets device_lost true, maps the HRESULT to the report's device_lost_reason,
// and moves a clean report to HostFault so the evidence states a non-clean exit
// class. A zero HRESULT (no removal) leaves every field unchanged.
void ApplyBootDeviceRemoval(BootReport* report, int32_t hresult);

// Issue #1109: attaches the memory and frame snapshot the removal latch
// published with that same first removal. A zeroed `present` snapshot leaves
// the report unchanged, so a run that recorded no removal writes nothing new.
void ApplyBootDeviceRemovalSnapshot(BootReport* report,
                                    const BootDeviceRemovalSnapshot& snapshot);

// Issue #1207: attaches the published swapchain creation outcome. An outcome
// that was never attempted leaves the report unchanged, so a run with no
// swapchain attempt writes nothing new.
void ApplyBootSwapchainOutcome(BootReport* report,
                               const BootSwapchainOutcome& outcome);

// Applies an exception code a child-process guest left behind as its exit
// code: the exit class becomes GuestFault and the fault fields are filled from
// the code, exactly as the crash observer fills them for an in-process fault.
void ApplyBootGuestExitFault(BootReport* report, uint32_t code);

// Measures the warm pipeline book and cache coverage of `book_directory` for
// the boot report. An empty directory, or one that does not exist, answers a
// zeroed report with measured=false rather than failing.
BootWarmCacheStats MeasureBootWarmCache(const std::string& book_directory);

// Issue #1202: the bounded top-N unnamed probe slot hits the loaded d3d12_xs
// shim holds, read through its exported telemetry query. Empty when no shim is
// loaded into this process (the child path, or a boot that never loaded it),
// when no probe was called, or off Windows.
std::vector<gpu::d3d12x::VtableProbeSlotHit> QueryLoadedVtableProbeSlots();

// The report as one pretty-printed JSON document, one member per line, with a
// trailing newline. It carries the members named in the header comment and no
// package name, guest address or path.
std::string FormatBootReportJson(const BootReport& report);

// Writes FormatBootReportJson(report) to `path`. Answers InvalidArgument for an
// empty path and IoError when the file cannot be opened or written, so a
// caller can fail loudly without hiding the boot result.
Status WriteBootReportJson(const std::string& path, const BootReport& report);

// Reads one boot report document. Refuses a document whose schema tag is not
// blackwall.boot-report/1, a malformed document and a known member of the
// wrong type; tolerates members it does not know, so a newer writer still
// opens on an older reader. On refusal answers false and names the reason.
bool ParseBootReportJson(const std::string& text, BootReport* out, std::string* error);

// Issue #848: the exception code the `fault_code` text of a boot report names,
// in the `0x%08X` spelling FormatBootReportJson writes (a `0x` prefix and up to
// eight hex digits, surrounding spaces allowed). Answers false and leaves
// `out` untouched when the text is empty, is another spelling or names a code
// wider than 32 bits, so a reader never mistakes a crafted line for a code.
bool ParseBootReportFaultCode(const std::string& text, uint32_t* out) noexcept;

// Arms the report the last-chance crash filter writes when the process faults
// while a boot is in flight. `pending` is the report as it stands; a fault
// then fills the fault fields from the exception and writes the same document
// to `path`. Disarm clears it; a second arm replaces the first.
void ArmBootReportForFault(const std::string& path, const BootReport& pending);
void DisarmBootReportForFault();
bool BootReportArmedForFault() noexcept;

// The crash reporter's fault observer: fills the armed report from the fault
// and writes it once. A no-op when nothing is armed.
void BootReportCrashObserver(const CrashFaultInfo& info);

}  // namespace blackwall::runtime
