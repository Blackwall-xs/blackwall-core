// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "blackwall/core/types.h"
#include "blackwall/gpu/shader_heap.h"

namespace blackwall {

struct EmulatorConfig {
    bool headless = true;
    bool prefer_warp = false;
    bool enable_debug_layer = false;
    bool trace = false;
    // N12 start-up trace switch (--boot-trace). Off by default: with the switch
    // off nothing is recorded, no IAT slot is bound to a tracing thunk, and the
    // run prints the report it printed before.
    bool boot_trace = false;
    bool stats = false;
    int32_t fps_cap = -1;  // --fcap: frames per second, 0 = no cap, -1 = the title's own rate
    bool in_process = false;
    bool force_relocate = false;
    // N4 mapping engine switch (--xmem-mapping). Off by default: with the
    // switch off the runner does not build the engine and nothing in it runs.
    bool enable_xmem_mapping = false;
    // N6 pipeline readiness gate switch (--readiness-gate). Off by default
    // until the state machine is stable: with the switch off no gate is built,
    // input is never held or refused, and nothing is logged.
    bool enable_readiness_gate = false;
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
    // E1 import routing, off by default (PeMapOptions::import_routing).
    bool import_routing = false;
    // F33 guest TLS slot-0 redirection, off by default
    // (PeMapOptions::redirect_tls_slot0). With the switch off nothing is
    // patched and the title's TLS is reached exactly as before.
    bool tls_slot0_redirect = false;
    // Post-run route and stub report. Written only when asked for explicitly:
    // empty means no report, "-" means none as well.
    std::string report_path;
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
};

}  // namespace blackwall
