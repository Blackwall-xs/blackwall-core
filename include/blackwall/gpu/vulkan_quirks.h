// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#pragma once

// The Vulkan extension quirk table (issue #206, scope item 4).
//
// Some driver revisions ship extensions that misbehave in ways the runner
// cannot work around at call time. The table below is the declarative record
// of those bans: which extension, on which vendor, on which driver version
// range, and why. Device initialisation consults it before it enables an
// extension, so a known-bad combination never reaches pipeline creation.
//
// The table is data, not code. An entry lands with a driver triage note and
// leaves when the upstream fix ships in a stable branch. A reason describes
// the observed failure; it does not speculate about driver internals.

#include <cstdint>
#include <string_view>

namespace blackwall::gpu {

// PCI vendor IDs the table names.
constexpr uint32_t kVendorAny = 0u;
constexpr uint32_t kVendorAmd = 0x1002u;
constexpr uint32_t kVendorNvidia = 0x10DEu;
constexpr uint32_t kVendorIntel = 0x8086u;

// An open-ended driver range upper bound.
constexpr uint32_t kDriverVersionAny = 0u;

struct ExtensionBan {
    const char* extension;
    uint32_t vendor_id;
    uint32_t driver_min;  // inclusive, vendor-encoded as the driver reports it
    uint32_t driver_max;  // inclusive, kDriverVersionAny = no upper bound
    const char* reason;
};

// True when the extension is banned for this vendor and driver version.
// The descriptor-buffer and push-descriptor paths (issue #1004) consult the
// same table for VK_EXT_descriptor_buffer and VK_KHR_push_descriptor before
// either extension joins the device create request.
bool ExtensionBanned(std::string_view extension, uint32_t vendor_id,
                     uint32_t driver_version);

// The matching ban entry, or nullptr. ExtensionBanned() is this without the
// reason, for callers that only need the on/off answer.
const ExtensionBan* FindExtensionBan(std::string_view extension,
                                     uint32_t vendor_id, uint32_t driver_version);

// VkPhysicalDeviceProperties::driverVersion is vendor-encoded. The table
// entries and the tests are written against the two layouts below. NVIDIA
// packs 10:8:8:6, major first; the third field is the driver branch. AMD
// packs the same widths, and the third field is the patch release.

struct DecodedDriverVersion {
    uint32_t major;
    uint32_t minor;
    uint32_t patch;  // NVIDIA: driver branch
    uint32_t revision;
};

constexpr uint32_t EncodeNvidiaDriverVersion(uint32_t major, uint32_t minor,
                                             uint32_t branch = 0u,
                                             uint32_t revision = 0u) {
    return ((major & 0x3FFu) << 22) | ((minor & 0xFFu) << 14) |
           ((branch & 0xFFu) << 6) | (revision & 0x3Fu);
}

constexpr uint32_t EncodeAmdDriverVersion(uint32_t major, uint32_t minor,
                                          uint32_t patch, uint32_t revision = 0u) {
    return ((major & 0x3FFu) << 22) | ((minor & 0xFFu) << 14) |
           ((patch & 0xFFu) << 6) | (revision & 0x3Fu);
}

DecodedDriverVersion DecodeNvidiaDriverVersion(uint32_t raw);
DecodedDriverVersion DecodeAmdDriverVersion(uint32_t raw);

}  // namespace blackwall::gpu
