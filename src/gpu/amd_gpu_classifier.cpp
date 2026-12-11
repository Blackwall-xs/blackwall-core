// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/amd_gpu_classifier.h"

#include <cstdio>

namespace blackwall::gpu {

namespace {

// The device-ID windows the PCI SIG lists assign to the Navi dies. A window is
// the whole block a die was given, so a board this build has never heard of is
// still its die's generation, and the family name is the die rather than a
// marketing name the same die carries in several forms.
//
// `0x73F0` is Navi 33 even though the rest of Navi 33 sits in `0x7480`-`0x749F`:
// the PCI lists give that one ID to Navi 33, so it is matched before the Navi 23
// window, which stops one short of it.
struct AmdDeviceWindow {
    uint32_t first;
    uint32_t last;
    AmdGpuGeneration generation;
    const char* family;
};

constexpr AmdDeviceWindow kAmdDeviceWindows[] = {
    // RDNA 1: Navi 10, Navi 14, Navi 12.
    {0x7310, 0x731F, AmdGpuGeneration::kRdna1, "Navi 10"},
    {0x7340, 0x734F, AmdGpuGeneration::kRdna1, "Navi 14"},
    {0x7360, 0x736F, AmdGpuGeneration::kRdna1, "Navi 12"},
    // RDNA 2: Navi 21, Navi 22, Navi 23.
    {0x73A0, 0x73BF, AmdGpuGeneration::kRdna2, "Navi 21"},
    {0x73C0, 0x73DF, AmdGpuGeneration::kRdna2, "Navi 22"},
    {0x73E0, 0x73EF, AmdGpuGeneration::kRdna2, "Navi 23"},
    {0x73F1, 0x73FF, AmdGpuGeneration::kRdna2, "Navi 23"},
    // RDNA 3: Navi 31, Navi 32, Navi 33.
    {0x7440, 0x745F, AmdGpuGeneration::kRdna3, "Navi 31"},
    {0x7460, 0x747F, AmdGpuGeneration::kRdna3, "Navi 32"},
    {0x73F0, 0x73F0, AmdGpuGeneration::kRdna3, "Navi 33"},
    {0x7480, 0x749F, AmdGpuGeneration::kRdna3, "Navi 33"},
    // RDNA 4: Navi 48, Navi 44.
    {0x7550, 0x755F, AmdGpuGeneration::kRdna4, "Navi 48"},
    {0x7590, 0x759F, AmdGpuGeneration::kRdna4, "Navi 44"},
};

std::string PciAddress(const AmdAdapterIdentity& identity) {
    char text[32] = {};
    std::snprintf(text, sizeof(text), "0x%04X:0x%04X", identity.vendor_id, identity.device_id);
    return text;
}

std::string FamilyClause(const AmdAdapterIdentity& identity) {
    if (identity.family == nullptr || identity.family[0] == '\0') return std::string();
    return std::string(" (") + identity.family + ", " + PciAddress(identity) + ")";
}

}  // namespace

AmdAdapterIdentity ClassifyAmdAdapter(uint32_t vendor_id, uint32_t device_id) {
    AmdAdapterIdentity identity;
    identity.vendor_id = vendor_id;
    identity.device_id = device_id;
    identity.generation = AmdGpuGeneration::kNotAmd;
    identity.family = "";
    if (vendor_id != kAmdVendorId) {
        return identity;
    }
    identity.generation = AmdGpuGeneration::kUnknown;
    for (const AmdDeviceWindow& window : kAmdDeviceWindows) {
        if (device_id < window.first || device_id > window.last) continue;
        identity.generation = window.generation;
        identity.family = window.family;
        return identity;
    }
    return identity;
}

const char* AmdGpuGenerationName(AmdGpuGeneration generation) {
    switch (generation) {
        case AmdGpuGeneration::kNotAmd: return "not AMD";
        case AmdGpuGeneration::kUnknown: return "unknown AMD";
        case AmdGpuGeneration::kRdna1: return "RDNA 1";
        case AmdGpuGeneration::kRdna2: return "RDNA 2";
        case AmdGpuGeneration::kRdna3: return "RDNA 3";
        case AmdGpuGeneration::kRdna4: return "RDNA 4";
    }
    return "unknown AMD";
}

bool AmdGenerationNeedsOptions22(AmdGpuGeneration generation) {
    return generation == AmdGpuGeneration::kRdna3 || generation == AmdGpuGeneration::kRdna4;
}

std::string AmdDriverAgeWarning(const AmdAdapterIdentity& identity, bool options22_supported) {
    if (options22_supported) return std::string();
    if (identity.generation == AmdGpuGeneration::kNotAmd) return std::string();
    if (!AmdGenerationNeedsOptions22(identity.generation)) return std::string();
    std::string text = "AMD ";
    text += AmdGpuGenerationName(identity.generation);
    text += " adapter";
    text += FamilyClause(identity);
    text += " answers no D3D12_OPTIONS22: the installed driver is older than the Agility SDK this "
            "runner targets, so the byte-offset buffer SRV path is unavailable and console buffer "
            "views fall back to their element form. Update the AMD driver before judging a title "
            "run on this adapter.";
    return text;
}

std::string FormatAmdAdapterLine(const AmdAdapterIdentity& identity) {
    std::string text = "AMD adapter generation: ";
    text += AmdGpuGenerationName(identity.generation);
    if (identity.generation == AmdGpuGeneration::kNotAmd) return text;
    const std::string family = FamilyClause(identity);
    if (!family.empty()) text += family;
    return text;
}

// The device-ID windows the PCI SIG lists assign to Intel's discrete Arc
// dies. As with the AMD windows above, the window is the whole block the die
// was given, so an ID this build has never heard of is still its die's
// generation.
//
// Xe-HPG (Alchemist, the DG2 die) spans `0x5690`-`0x56BF`: the desktop cards
// (A770 `0x56A0`, A750 `0x56A1`, A580 `0x56A8`, A380 `0x56A5`, A310 `0x56A6`)
// and the mobile forms sit inside one block. Xe2 (Battlemage, the BMG die)
// spans `0xE200`-`0xE21F`: B580 `0xE20B`, B570 `0xE210` and their siblings.
// An integrated Xe part (Xe-LP, Xe-LPG) answers `kUnknown`: this stage's
// quirks were measured against the discrete dies, and an iGPU held to them on
// no measurement is the guess the classifier refuses to make.
namespace {

struct IntelDeviceWindow {
    uint32_t first;
    uint32_t last;
    IntelGpuGeneration generation;
    const char* family;
};

constexpr IntelDeviceWindow kIntelDeviceWindows[] = {
    {0x5690, 0x56BF, IntelGpuGeneration::kXeHpg, "Xe-HPG"},
    {0xE200, 0xE21F, IntelGpuGeneration::kXe2, "Xe2"},
};

}  // namespace

IntelAdapterIdentity ClassifyIntelAdapter(uint32_t vendor_id, uint32_t device_id) {
    IntelAdapterIdentity identity;
    identity.vendor_id = vendor_id;
    identity.device_id = device_id;
    identity.generation = IntelGpuGeneration::kNotIntel;
    identity.family = "";
    if (vendor_id != kIntelVendorId) {
        return identity;
    }
    identity.generation = IntelGpuGeneration::kUnknown;
    for (const IntelDeviceWindow& window : kIntelDeviceWindows) {
        if (device_id < window.first || device_id > window.last) continue;
        identity.generation = window.generation;
        identity.family = window.family;
        return identity;
    }
    return identity;
}

const char* IntelGpuGenerationName(IntelGpuGeneration generation) {
    switch (generation) {
        case IntelGpuGeneration::kNotIntel: return "not Intel";
        case IntelGpuGeneration::kUnknown: return "unknown Intel";
        case IntelGpuGeneration::kXeHpg: return "Xe-HPG";
        case IntelGpuGeneration::kXe2: return "Xe2";
    }
    return "unknown Intel";
}

bool IntelGenerationNeedsArcQuirks(IntelGpuGeneration generation) {
    return generation == IntelGpuGeneration::kXeHpg ||
           generation == IntelGpuGeneration::kXe2;
}

uint32_t IntelDescriptorHeapCeiling(IntelGpuGeneration generation) {
    // Xe-HPG is the generation where a 2,000,000-slot shader-visible heap
    // fails creation: the driver answers the request with a failure the title
    // sees as a lost device, so the runner never asks for more than 1,000,000
    // slots and serves anything larger through the mirror stage F9 already
    // gives heaps above the host's own limit. Xe2 answers the same ceiling
    // today only as a guard, on the same driver family; an adapter that
    // proves it does not need it can drop the clamp in the stage that
    // measures it.
    if (generation == IntelGpuGeneration::kXeHpg ||
        generation == IntelGpuGeneration::kXe2) {
        return 1000000u;
    }
    return 0u;
}

}  // namespace blackwall::gpu
