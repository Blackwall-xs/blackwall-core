// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "blackwall/core/types.h"
#include "blackwall/gpu/shader_heap.h"

namespace blackwall {

// The named boot modes. Interactive is the retail-safe default: in-process
// mapping, import routing, TLS slot-0 redirection and a visible present window.
// ChildProcess keeps the legacy child-process path selectable.
enum class BootMode : uint8_t { Interactive, ChildProcess };

// The four boot-mode switches one mode resolves to.
struct BootModeSettings {
    bool headless = false;
    bool in_process = true;
    bool import_routing = true;
    bool tls_slot0_redirect = true;
};

inline constexpr BootMode kDefaultBootMode = BootMode::Interactive;

inline constexpr BootModeSettings BootModeDefaults(BootMode mode) noexcept {
    switch (mode) {
        case BootMode::ChildProcess:
            return BootModeSettings{true, false, false, false};
        case BootMode::Interactive:
        default:
            return BootModeSettings{};
    }
}

inline bool ParseBootModeName(std::string_view name, BootMode& out) noexcept {
    if (name == "interactive") {
        out = BootMode::Interactive;
        return true;
    }
    if (name == "child" || name == "child-process") {
        out = BootMode::ChildProcess;
        return true;
    }
    return false;
}

struct EmulatorConfig {
    // Boot mode overrides. Empty falls through to the process environment,
    // then the title profile, then the interactive default; a set value is an
    // explicit override (CLI flag or caller) and wins over both.
    std::optional<bool> headless;
    std::optional<bool> in_process;
    std::optional<bool> import_routing;
    std::optional<bool> tls_slot0_redirect;
    bool prefer_warp = false;
    bool enable_debug_layer = false;
    bool trace = false;
    // N12 start-up trace switch (--boot-trace). Off by default: with the switch
    // off nothing is recorded, no IAT slot is bound to a tracing thunk, and the
    // run prints the report it printed before.
    bool boot_trace = false;
    bool stats = false;
    int32_t fps_cap = -1;  // --fcap: frames per second, 0 = no cap, -1 = the title's own rate
    bool force_relocate = false;
    // N4 mapping engine switch (--xmem-mapping). Off by default: with the
    // switch off the runner does not build the engine and nothing in it runs.
    bool enable_xmem_mapping = false;
    // N6 pipeline readiness gate switch (--readiness-gate). Off by default
    // until the state machine is stable: with the switch off no gate is built,
    // input is never held or refused, and nothing is logged.
    bool enable_readiness_gate = false;
    // Issue #649: hand the frame-log session metadata line to the writer once
    // at boot, right after the version header and before frame 0. Off by
    // default: no session line is handed in and every run is unchanged until a
    // caller opts in.
    bool enable_frame_log_session = false;
    uint32_t render_width = 320;
    uint32_t render_height = 240;
    uint32_t max_frames = 0;  // 0 = unlimited / controlled by guest
    DeviceType emulated_device = DeviceType::XboxScarlettAnaconda;
    RaytracingBackend rt_backend = RaytracingBackend::Auto;
    // N7 shader-heap ceiling switch (--shader-heap-ceiling). Off by default:
    // with the switch off no shader byte is counted, nothing is refused and no
    // refusal line is written, and every compile is the driver call it was
    // before. The default itself lives once, beside the ceiling it guards.
    bool enable_shader_heap_ceiling = gpu::kShaderHeapCeilingEnabledByDefault;
    // N7 shader-heap ceiling. The setting, its default, its floor and its
    // headroom fraction are defined once, in blackwall/gpu/shader_heap.h; this
    // field only carries the values this run applies, and the switch and the
    // limit are published from it, so a caller that changes the ceiling does not
    // define a second one. Only the limit crosses to the shim: the floor and the
    // headroom fraction are not published, and the shim applies the header's
    // values for both.
    gpu::ShaderHeapCeiling shader_heap;
    std::string shim_directory;
    // Issue #569: the boot report path (--report). Empty or "-" means no
    // report. When set, one blackwall.boot-report/1 document is written on
    // every boot exit path; an unwritable path is reported without hiding the
    // boot result.
    std::string report_path;
    // Post-run route and stub report (--run-report). Written only when asked
    // for explicitly: empty means no report, "-" means none as well.
    std::string run_report_path;
    // Issue #618: the playability run evidence record writer (--evidence-out
    // PATH, off by default). With the path empty no session is armed, the
    // runner publishes none of the evidence switches and a run writes no
    // record. The tier (--evidence-tier 30fps|60fps) and the optional memory
    // budget (--evidence-memory-budget-bytes N) travel beside it.
    std::string evidence_out_path;
    std::string evidence_tier;
    std::string evidence_memory_budget_bytes;
    // Issue #836: the opt-in run evidence directory (--run-dir DIR, off by
    // default). Empty leaves the boot unchanged and creates no file. When set,
    // one boot writes its run artifacts under the run-evidence builder's exact
    // names, arms the frame log, input and save producers into that directory
    // for the duration of the boot, and writes run.json and memory.json itself.
    std::string run_dir;
    std::string in_process_entry = "ScarlettGuestMain";
    std::string rt_dump_path;
    std::string raster_dump_path;
    // F52 host CPU placement switch (--thread-placement). Off by default: with
    // the switch off a console affinity mask is the host call it always was and
    // the runner's own threads are scheduled by the host.
    bool enable_thread_placement = false;
    // The BLACKWALL_CORES setting: empty = automatic, "off" = no placement, a
    // number = that many processors, a list (for example "0-7,16-23") = exactly
    // those. Only names which processors placement may use.
    std::string core_selection;
    // The BLACKWALL_RESERVED_CORES setting: host physical cores kept for the
    // runner's render and system threads and excluded from every guest-visible
    // mask. Empty = none reserved.
    std::string reserved_cores;
    // The BLACKWALL_GUEST_CPU_TOPOLOGY setting: empty = the console shape
    // (seven cores, fourteen logical processors with SMT); "off" = the host's
    // own calls answer; "smt-off" or "<cores>c<threads>t" overrides the shape.
    std::string guest_cpu_topology;
    // M141: explicit per-title profile path (--profile). When set it replaces
    // the default profiles/<title_id>.json lookup. Optional: absent means no
    // profile is applied.
    std::optional<std::string> profile_path;
    // Issue #621: the package drive letter the run prefers (--package-drive,
    // BLACKWALL_PACKAGE_DRIVE or a profile's package_drive key). 0 means none
    // given: resolve from the environment, then the profile, then 'G'.
    char package_drive = 0;
    // Issue #621: --require-drive refuses to boot when the preferred letter
    // cannot be mapped to the package folder instead of picking a free one.
    bool require_package_drive = false;
    // Issue #588: the safe-mode override (--safe-mode / --no-safe-mode). Empty
    // falls through to the process environment, then the title profile key
    // `safe_mode`, then off; a set value is an explicit override and wins over
    // both. When safe mode resolves on the runner turns off the enumerated
    // class B mechanisms listed by SafeModeDisabledSwitches.
    std::optional<bool> safe_mode;
};

}  // namespace blackwall
