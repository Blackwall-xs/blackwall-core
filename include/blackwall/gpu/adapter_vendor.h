// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#include "blackwall/gpu/amd_gpu_classifier.h"

// i378: the vendor class of the adapter a run is on, as the DXIL
// pass-through policy needs it.
//
// A lifted module whose dxil.dll Validate call itself fails (a negative
// HRESULT with no operation result, the i339 outcome) carries no verdict on
// the container.  Whether such a module is passed through to the host or
// refused is a policy: `auto` resolves it from the vendor of the adapter the
// run is on - an AMD board passes it through, every other vendor refuses it -
// and `BLACKWALL_DXIL_PASSTHROUGH` can force either side without a rebuild.
// The classification below is decided from the PCI vendor ID alone, so the
// policy's `auto` arm is a pure function; the per-vendor device-ID windows
// stay in `amd_gpu_classifier.h`, untouched.
namespace blackwall::gpu {

// The PCI vendor ID of NVIDIA, beside `kAmdVendorId` and `kIntelVendorId`.
constexpr uint32_t kNvidiaVendorId = 0x10DE;

enum class AdapterVendorClass : uint8_t {
    kUnknown = 0,  // no adapter answered, or one with no vendor ID at all
    kAmd = 1,
    kNvidia = 2,
    kIntel = 3,
    kOther = 4,  // a real adapter of another vendor (WARP's Microsoft ID included)
};

// "amd", "nvidia", "intel", "other" and "unknown".
const char* AdapterVendorClassName(AdapterVendorClass cls) noexcept;

// The class of a PCI vendor ID. Zero answers unknown: an adapter that names
// no vendor is one the policy cannot reason about, and unknown resolves to
// the strict side.
AdapterVendorClass VendorClassFromId(uint32_t vendor_id) noexcept;

// The vendor class of the active DXGI adapter. `prefer_warp` asks for the WARP
// adapter, because a run that prefers the software rasterizer is actually on
// it; a hardware run asks for the high-performance adapter DXGI ranks first.
// The answer is cached once per preferred adapter - one slot for the hardware
// probe and one for the WARP probe - so the two subsystems that ask (the i378
// DXIL pass-through policy at device creation and the i525 compiler guard at
// the first guarded compile) cannot leak one adapter's answer into the other.
// No adapter, a descriptor that fails, or a non-Windows build answers
// `kUnknown`.
AdapterVendorClass ActiveAdapterVendorClass(bool prefer_warp);

}  // namespace blackwall::gpu
