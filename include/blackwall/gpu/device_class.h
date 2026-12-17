// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

#include "blackwall/gpu/adapter_vendor.h"
#include "blackwall/gpu/amd_gpu_classifier.h"

// Issue #530: the host adapter's device class, resolved once at device creation,
// and the translator defaults that class gates.
//
// The facts are small and fixed for a run:
//
//  - the vendor class of the active adapter (AMD or another vendor), from its
//    PCI vendor ID (`adapter_vendor.h`);
//  - the conservative RDNA 2 generation class: true only for an AMD adapter
//    whose device ID sits inside the RDNA 2 windows the PCI SIG lists give the
//    Navi 2x dies (`ClassifyAmdAdapter`). An AMD ID outside every window (an
//    older part, an RDNA 1/3/4 part, a device ID of 0) or another vendor's
//    adapter is not RDNA 2: the class is never guessed. `BLACKWALL_RDNA2_CLASS`
//    forces either side;
//  - the maximum wave lanes the host reports
//    (`D3D12_FEATURE_DATA_D3D12_OPTIONS1::WaveLaneCountMax`), 0 before a device
//    answered. `BLACKWALL_HOST_WAVE` pins it to 32 or 64.
//
// No per-title rules live here and no device-ID table is spelled again: the
// RDNA 2 range check is the AMD classifier's own PCI-sourced windows.
//
// What the facts gate for a lift (`HostLiftDefaults`), each folded into the
// translation cache key (the lift's options digest) so a module lifted under
// one device class is never reused under another:
//
//  - the host wave default (`LiftOptions::host_wave_size`): 32 when the host's
//    maximum wave is 32 lanes, so a 64-lane console program is translated for
//    32-lane host waves; 0 on a 64-lane host or an unprobed one, which follows
//    the program. The lift walks its wave cascade when it asks for 32, so a
//    program the emulation cannot place keeps its own wave instead of turning
//    the host default into a new refusal;
//  - the pixel lane form (`LiftOptions::pixel_heap_index`): the AMD-safe
//    first-lane form (a pixel program's heap index scalarized to the wave's
//    first active lane, the uniform handle AMD's D3D12 runtime wants). That
//    was already the tree's default on every vendor, so auto resolves to it on
//    both classes and other vendors keep their behaviour;
//    `BLACKWALL_PIXEL_LANE` forces either side;
//  - the device class tag (`LiftOptions::host_device_class_tag`): the vendor
//    AMD bit and the RDNA 2 class bit, so forcing the class through
//    `BLACKWALL_RDNA2_CLASS` moves the lift key even before a choice differs.
namespace blackwall::gpu {

// PCI vendor ID of Microsoft's software adapter (WARP), beside the AMD, NVIDIA
// and Intel IDs the vendor classifier knows.
inline constexpr uint32_t kMicrosoftVendorId = 0x1414;

inline constexpr const char* kRdna2ClassEnvVar = "BLACKWALL_RDNA2_CLASS";
inline constexpr const char* kHostWaveEnvVar = "BLACKWALL_HOST_WAVE";
inline constexpr const char* kPixelLaneEnvVar = "BLACKWALL_PIXEL_LANE";

// How the RDNA 2 class was decided.
enum class Rdna2ClassSource : uint8_t {
    kRange = 0,      // the conservative PCI device-ID range check (the default)
    kForcedOn = 1,   // BLACKWALL_RDNA2_CLASS forces the class on
    kForcedOff = 2,  // BLACKWALL_RDNA2_CLASS forces the class off
};

// Where the maximum wave lane count came from.
enum class WaveLaneSource : uint8_t {
    kProbe = 0,     // the device's D3D12_OPTIONS1 answer, 0 when none was asked
    kForced32 = 1,  // BLACKWALL_HOST_WAVE=32
    kForced64 = 2,  // BLACKWALL_HOST_WAVE=64
};

// The pixel heap-index form a lift emits. The values are the ones
// `rdna2::LiftOptions::PixelHeapIndex` numbers, so the mapping is a cast.
enum class PixelLaneForm : uint8_t {
    kFirstLane = 0,  // the wave's first active lane (AMD-safe uniform handle)
    kPerLane = 1,    // the lane's own index, non-uniform (the console's form)
};

// Where the pixel lane form came from.
enum class PixelLaneSource : uint8_t {
    kDeviceClass = 0,      // the device class's safe default
    kForcedFirstLane = 1,  // BLACKWALL_PIXEL_LANE=first-lane
    kForcedPerLane = 2,    // BLACKWALL_PIXEL_LANE=per-lane
};

// The raw host inputs a device creation hands over, before the switches.
struct HostDeviceInputs {
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint32_t max_wave_lanes = 0;  // D3D12_OPTIONS1 WaveLaneCountMax, 0 unknown
};

// The resolved facts of the adapter a run is on.
struct HostDeviceFacts {
    AdapterVendorClass vendor = AdapterVendorClass::kUnknown;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    bool rdna2 = false;
    Rdna2ClassSource rdna2_source = Rdna2ClassSource::kRange;
    uint32_t max_wave_lanes = 0;
    WaveLaneSource wave_source = WaveLaneSource::kProbe;
    PixelLaneSource pixel_lane_source = PixelLaneSource::kDeviceClass;
};

// The bits `HostDeviceClassTag` sets.
inline constexpr uint32_t kDeviceClassAmdBit = 1u << 0;
inline constexpr uint32_t kDeviceClassRdna2Bit = 1u << 1;

// What the translator derives from the facts for one lift.
struct HostLiftDefaults {
    uint8_t host_wave_size = 0;  // LiftOptions::host_wave_size
    PixelLaneForm pixel_lane = PixelLaneForm::kFirstLane;
    uint32_t device_class_tag = 0;  // LiftOptions::host_device_class_tag
};

const char* Rdna2ClassSourceName(Rdna2ClassSource source) noexcept;
const char* WaveLaneSourceName(WaveLaneSource source) noexcept;
const char* PixelLaneSourceName(PixelLaneSource source) noexcept;

// The conservative RDNA 2 generation class of a `(vendor, device)` pair: true
// only for an AMD adapter whose device ID sits inside the RDNA 2 window of the
// AMD classifier. Never a guess: every other ID, AMD or not, answers false.
bool ConservativeRdna2Class(uint32_t vendor_id, uint32_t device_id) noexcept;

// The switches. `BLACKWALL_RDNA2_CLASS` accepts `on`/`1`/`true`/`yes` and
// `off`/`0`/`false`/`no`, case-insensitive; unset, empty, `auto` or an
// unparseable value is the range check. `BLACKWALL_HOST_WAVE` accepts exactly
// `32` or `64`; anything else is the probed value. `BLACKWALL_PIXEL_LANE`
// accepts `first-lane` or `per-lane`, case-insensitive; anything else is the
// device class's default.
Rdna2ClassSource ParseRdna2ClassSource(const char* value) noexcept;
WaveLaneSource ParseWaveLaneSource(const char* value) noexcept;
PixelLaneSource ParsePixelLaneSource(const char* value) noexcept;

// The facts from the raw PCI identifiers, the probed maximum wave lane count
// and the raw switch values. Pure: the same inputs answer the same facts.
HostDeviceFacts ResolveHostDeviceFacts(const HostDeviceInputs& inputs,
                                       const char* rdna2_override,
                                       const char* wave_override,
                                       const char* pixel_lane_override) noexcept;

// The same, reading the three switches from the process environment.
HostDeviceFacts HostDeviceFactsFromEnvironment(const HostDeviceInputs& inputs) noexcept;

// The translator choices the facts gate. Pure over the facts, which already
// carry the switches.
HostLiftDefaults DeriveHostLiftDefaults(const HostDeviceFacts& facts) noexcept;

// The device class tag the lift key folds: bit 0 for an AMD vendor, bit 1 for
// the RDNA 2 class. 0 for another vendor (or unresolved facts).
uint32_t HostDeviceClassTag(const HostDeviceFacts& facts) noexcept;

// The process-wide facts the translator defaults read. Before any device
// exists they are unresolved: vendor unknown, no RDNA 2 class, no wave-lane
// answer, which derives the choices the tree had before this stage (the
// program's own wave, the first-lane pixel form, class tag 0).
HostDeviceFacts ActiveHostDeviceFacts() noexcept;
bool HostDeviceFactsResolved() noexcept;

// Resolves the facts of the adapter behind a live D3D12 device (its LUID's
// DXGI description and the device's D3D12_OPTIONS1 wave lanes), publishes them
// and logs one line. A null device, or a non-Windows build, publishes nothing
// and answers the active facts as they stand.
HostDeviceFacts ResolveHostDeviceFactsForDevice(void* d3d12_device);

// Resolves the facts of the high-performance adapter DXGI ranks first, for the
// offline warm-up: vendor and device class from the DXGI description, the
// wave lane count only when a device already answered it in this process (the
// offline warm-up creates none, so it stays 0 and the host wave default
// follows the program). Does nothing when the process already resolved its
// facts. Publishes and logs one line.
HostDeviceFacts ResolveHostDeviceFactsForWarmup();

// One line naming the facts and the choices they derive, for the log.
std::string FormatHostDeviceFactsLine(const HostDeviceFacts& facts);

}  // namespace blackwall::gpu
