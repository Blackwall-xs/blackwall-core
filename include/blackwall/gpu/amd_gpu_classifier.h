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

// Stage F65: which Intel GPU generation an adapter is, from its PCI
// identifiers.
//
// The runner's lifted DXIL and its heap sizes were written against AMD and
// NVIDIA host adapters. An Intel Arc board is the one remaining discrete
// vendor a bring-up host can present, and its drivers answer two ways the
// others do not: a group-shared store one wave wrote is not read by another
// wave unless the module fences after it (the 8x8 checkerboard the shadow
// compute leaves when it does not), and a 2,000,000-slot shader-visible heap
// fails creation where every other vendor's driver accepts it. Both quirks
// are decided here, from the PCI identifiers, so a report and a run read the
// same answer.
//
// As with the AMD classifier, an Intel ID outside every window answers
// `kUnknown` with no family name rather than a guess.

// PCI vendor ID of Intel.
constexpr uint32_t kIntelVendorId = 0x8086;

enum class IntelGpuGeneration : uint8_t {
    kNotIntel = 0,  // another vendor
    kUnknown = 1,   // Intel, but no window this build knows
    kXeHpg = 2,     // Arc discrete, Alchemist
    kXe2 = 3,       // Arc discrete, Battlemage
};

struct IntelAdapterIdentity {
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    IntelGpuGeneration generation = IntelGpuGeneration::kNotIntel;
    // The generation's architecture name ("Xe-HPG"), or empty when no window
    // matched.
    const char* family = "";
};

// The generation and architecture of a `(vendor, device)` pair.
IntelAdapterIdentity ClassifyIntelAdapter(uint32_t vendor_id, uint32_t device_id);

// "Xe-HPG", "Xe2", "not Intel" and "unknown Intel".
const char* IntelGpuGenerationName(IntelGpuGeneration generation);

// Whether the generation is one whose drivers need the runner's Arc quirks:
// the lifted modules' LDS wave fences and the descriptor-heap ceiling. Xe-HPG
// and Xe2 are; an Intel generation no window named is not held to what this
// build measured.
bool IntelGenerationNeedsArcQuirks(IntelGpuGeneration generation);

// The largest descriptor count a heap creation may name on this generation,
// because its driver refuses a shader-visible heap of 2,000,000 slots where
// the other vendors accept one. 0 when no clamp applies: the caller then asks
// the host for the count the title named, exactly as before this stage.
uint32_t IntelDescriptorHeapCeiling(IntelGpuGeneration generation);

}  // namespace blackwall::gpu
