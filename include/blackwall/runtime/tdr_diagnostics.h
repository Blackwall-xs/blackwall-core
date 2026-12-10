// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dred_forensics.h"

// Stage CORE-E3: the readable side of a device's TDR diagnostics. What the shim
// captures (the host's removal reason, DRED's own auto-breadcrumb and page-fault
// output, and the software breadcrumb ring) is a set of numbers; this is where
// those numbers become a block of text a log or a crash report can carry, so the
// formatting is one implementation and not one per call site.
namespace blackwall::runtime {

// The name of a `D3D12XBOX_COMMAND_KIND`, or "unknown" for a value this build
// does not know.
const char* CommandKindName(uint32_t kind);

// The name of a device-removal reason. The host's own reasons are
// `DXGI_ERROR_DEVICE_REMOVED`, `DXGI_ERROR_DEVICE_HUNG`,
// `DXGI_ERROR_DEVICE_RESET` and `DXGI_ERROR_DRIVER_INTERNAL_ERROR`; `S_OK` is a
// device that has not been removed.
const char* DeviceRemovalReasonName(int32_t hresult);

// The whole diagnostics block: the removal state and its reason, what DRED
// reported when the host offers it, the counters, and the breadcrumbs oldest
// first. The text ends without a trailing newline so a caller decides where it
// goes.
//
// `forensics` (optional, stage F49) is the full DRED capture: the commands each
// auto-breadcrumb list recorded, the command the GPU stopped on, the device state
// and the page fault's live and freed allocations. A null pointer, or a capture
// that holds nothing, leaves the block exactly as it was before this stage.
std::string FormatTdrSnapshot(const D3D12XBOX_TDR_DIAGNOSTICS& diagnostics,
                              const D3D12XBOX_COMMAND_BREADCRUMB* breadcrumbs,
                              uint32_t breadcrumb_count,
                              const gpu::DredForensics* forensics = nullptr);

}  // namespace blackwall::runtime
