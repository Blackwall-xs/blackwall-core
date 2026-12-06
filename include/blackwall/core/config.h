// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

#include "blackwall/core/types.h"

namespace blackwall {

struct EmulatorConfig {
    bool headless = true;
    bool prefer_warp = false;
    bool enable_debug_layer = false;
    bool trace = false;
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
    std::string shim_directory;
    // E1 import routing, off by default (PeMapOptions::import_routing).
    bool import_routing = false;
    // Post-run route and stub report. Written only when asked for explicitly:
    // empty means no report, "-" means none as well.
    std::string report_path;
    std::string in_process_entry = "ScarlettGuestMain";
    std::string rt_dump_path;
    std::string raster_dump_path;
};

}  // namespace blackwall
