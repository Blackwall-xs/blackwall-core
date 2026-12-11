// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/vulkan_quirks.h"

namespace blackwall::gpu {

namespace {

// One row per extension per vendor (or kVendorAny). The lookup scans in order
// and returns the first vendor match, so keep vendor-specific rows above any
// kVendorAny row for the same extension.
constexpr ExtensionBan kExtensionBans[] = {
    // Split pipeline compilation: in this branch a fragment-only library
    // loses its entry point at link time, so the pipeline builds but draws
    // nothing (driver triage). Unban when a stable branch carries the fix.
    {"VK_EXT_graphics_pipeline_library", kVendorNvidia, 0u,
     EncodeNvidiaDriverVersion(529u, 255u, 63u, 63u),
     "fragment-only library loses its entry point at link time below 530"},

    // Extended dynamic state 3: on this range the rasterizer state set
    // dynamically is dropped after the first draw of a command buffer
    // (driver triage). Bounded both ways: 23.x and 24.3+ are fine.
    {"VK_EXT_extended_dynamic_state3", kVendorAmd,
     EncodeAmdDriverVersion(24u, 0u, 0u), EncodeAmdDriverVersion(24u, 2u, 255u, 63u),
     "dynamic rasterizer state is dropped after the first draw on 24.0 to 24.2"},

    // Graphics pipeline library: on this vendor's Windows driver, enabling
    // the extension at device creation breaks the plain compute dispatch -
    // the backend's own compute stage wrote nothing on every run while the
    // extension was enabled, and wrote correctly on every run with it off
    // (Radeon RX 6750 XT, Vulkan driverVersion 0x800161, driver triage
    // 2026-12-11). The split pipelines themselves compile and draw; the
    // failure is the ordinary dispatch beside them, so the extension stays
    // off until a stable branch carries the fix. RADV needs its own triage
    // before this row lifts or narrows.
    {"VK_EXT_graphics_pipeline_library", kVendorAmd, 0u, kDriverVersionAny,
     "enabling the extension breaks later compute dispatch on the observed Windows driver"},

    // Descriptor heap: banned everywhere for now. The binding path reports
    // out-of-memory on the first bind on every driver observed so far, on
    // all three vendors, so no vendor row is justified yet.
    {"VK_EXT_descriptor_heap", kVendorAny, 0u, kDriverVersionAny,
     "first bind reports out-of-memory on every observed driver"},
};

}  // namespace

DecodedDriverVersion DecodeNvidiaDriverVersion(uint32_t raw) {
    return DecodedDriverVersion{(raw >> 22) & 0x3FFu, (raw >> 14) & 0xFFu,
                                (raw >> 6) & 0xFFu, raw & 0x3Fu};
}

DecodedDriverVersion DecodeAmdDriverVersion(uint32_t raw) {
    return DecodedDriverVersion{(raw >> 22) & 0x3FFu, (raw >> 14) & 0xFFu,
                                (raw >> 6) & 0xFFu, raw & 0x3Fu};
}

const ExtensionBan* FindExtensionBan(std::string_view extension,
                                     uint32_t vendor_id, uint32_t driver_version) {
    for (const ExtensionBan& ban : kExtensionBans) {
        if (extension != ban.extension) {
            continue;
        }
        if (ban.vendor_id != kVendorAny && ban.vendor_id != vendor_id) {
            continue;
        }
        if (driver_version < ban.driver_min) {
            continue;
        }
        if (ban.driver_max != kDriverVersionAny && driver_version > ban.driver_max) {
            continue;
        }
        return &ban;
    }
    return nullptr;
}

bool ExtensionBanned(std::string_view extension, uint32_t vendor_id,
                     uint32_t driver_version) {
    return FindExtensionBan(extension, vendor_id, driver_version) != nullptr;
}

}  // namespace blackwall::gpu
