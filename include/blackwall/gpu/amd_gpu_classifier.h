// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

// Stage F49: which AMD GPU generation an adapter is, from its PCI identifiers.
//
// The console this runner targets is an AMD RDNA 2 part, and the D3D12 paths
// this tree takes depend on the generation: an RDNA 3 or RDNA 4 driver that is
// older than the Agility SDK answers no `D3D12_OPTIONS22`, and the byte-offset
// buffer SRV path (stage F27) then falls back to the element form. A report that
// says "RDNA 2" for a 7900 XTX, or that says nothing at all, hides exactly the
// case that needs an updated driver, so the probe classifies the adapter here
// and states the generation it found.
//
// The vendor and device IDs come from the PCI SIG lists for the Navi parts. An
// ID outside every window answers `kUnknown` with no family name rather than a
// guess: a wrong generation in a driver-age warning is worse than silence.
namespace blackwall::gpu {

// PCI vendor ID of AMD/ATI.
constexpr uint32_t kAmdVendorId = 0x1002;

enum class AmdGpuGeneration : uint8_t {
    kNotAmd = 0,   // another vendor
    kUnknown = 1,  // AMD, but no Navi window this build knows
    kRdna1 = 2,
    kRdna2 = 3,
    kRdna3 = 4,
    kRdna4 = 5,
};

struct AmdAdapterIdentity {
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    AmdGpuGeneration generation = AmdGpuGeneration::kNotAmd;
    // The die the device ID names ("Navi 21"), or empty when no window matched.
    const char* family = "";
};

// The generation and die of a `(vendor, device)` pair.
AmdAdapterIdentity ClassifyAmdAdapter(uint32_t vendor_id, uint32_t device_id);

// "RDNA 1", "RDNA 2", "RDNA 3", "RDNA 4", "not AMD" and "unknown AMD".
const char* AmdGpuGenerationName(AmdGpuGeneration generation);

// Whether a generation is new enough that a driver which answers no
// `D3D12_OPTIONS22` is behind. RDNA 3 and 4 are; RDNA 1 and 2 predate the
// interface and are not held to it.
bool AmdGenerationNeedsOptions22(AmdGpuGeneration generation);

// The warning a run prints for an adapter whose driver is older than its
// generation needs, or an empty string when there is nothing to say. It names
// the die, the PCI identifiers and what the missing interface costs.
std::string AmdDriverAgeWarning(const AmdAdapterIdentity& identity, bool options22_supported);

// One line naming the adapter the way a log wants it, for a probe report.
std::string FormatAmdAdapterLine(const AmdAdapterIdentity& identity);

}  // namespace blackwall::gpu
