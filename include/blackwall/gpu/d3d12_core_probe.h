// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/amd_gpu_classifier.h"

// What the host's D3D12 runtime actually is, at the moment a device is made.
//
// A Gen9 title's shaders are SM 6.6, its descriptor tables are resource binding
// tier 3 and its ray tracing is DXR 1.1. The host provides those through
// D3D12Core.dll, which is either the inbox one the operating system ships or
// the one the application announces with the Agility SDK's `D3D12SDKVersion`
// and `D3D12SDKPath` exports. Which one loaded, and whether it actually has the
// tiers the console needs, is not something a title can be left to discover one
// failed call at a time: the probe below names the module, its file version, the
// announced SDK version and every capability the runner asks for, and answers a
// list of the ones that are missing with the value that was required and the one
// that was found.
namespace blackwall {

// The version of an Agility SDK the runner can announce, read back from its own
// image. Zero when the executable exports neither `D3D12SDKVersion` nor
// `D3D12SDKPath`, which is the inbox-runtime path.
struct D3D12AgilityAnnouncement {
    bool announced = false;
    uint32_t sdk_version = 0;
    std::string sdk_path;  // as exported, e.g. ".\\D3D12\\"
};

// The host's D3D12 runtime and the capabilities this runner asks of it.
struct D3D12CoreCapabilities {
    // The D3D12Core.dll that is loaded in the process: its full path and the
    // four parts of its file version. Empty and zero when none is loaded yet.
    std::string core_path;
    std::string core_version;
    uint16_t version_major = 0;
    uint16_t version_minor = 0;
    uint16_t version_build = 0;
    uint16_t version_revision = 0;

    // What the runner's own executable exports.
    D3D12AgilityAnnouncement agility;

    // The device's answers, as the D3D12 feature queries state them.
    uint32_t highest_shader_model = 0;  // D3D12_SHADER_MODEL value: 0x66 is 6.6
    uint32_t resource_binding_tier = 0; // D3D12_RESOURCE_BINDING_TIER
    uint32_t raytracing_tier = 0;       // D3D12_RAYTRACING_TIER: 10 is 1.0, 11 is 1.1
    uint32_t wave_lane_min = 0;
    uint32_t wave_lane_max = 0;

    // Stage F66: the mesh shader tier the device answered
    // (`D3D12_FEATURE_DATA_D3D12_OPTIONS7::MeshShaderTier`). A false
    // `mesh_shader_probed` means the runtime refused the query, not that the
    // tier is zero, so the emulation policy treats an unprobed host as unknown
    // rather than as one without mesh shaders.
    uint32_t mesh_shader_tier = 0;
    bool mesh_shader_probed = false;

    // D3D12_OPTIONS22::CreateByteOffsetViewsSupported (Agility SDK), which says
    // whether the device creates a buffer SRV whose range is stated in bytes
    // (`D3D12_SRV_DIMENSION_BUFFER_BYTE_OFFSET`). It is false on a runtime whose
    // D3D12_FEATURE stops before D3D12_OPTIONS22, which is every inbox runtime so
    // far, and on a driver the check refuses; `byte_offset_views_probed` says
    // which of the two a run saw.
    bool create_byte_offset_views_supported = false;
    bool byte_offset_views_probed = false;

    // Stage F63: D3D12_OPTIONS16::GPUUploadHeapSupported, which says whether the
    // device serves a D3D12_HEAP_TYPE_GPU_UPLOAD resource - CPU-visible VRAM
    // over Resizable BAR on a discrete board, plain L0 on an integrated one.
    // A runtime whose D3D12_FEATURE stops before D3D12_OPTIONS16, or a driver
    // without the feature, answers no; `gpu_upload_heap_probed` says which of
    // the two a run saw, and a run that has not asked a device has neither.
    bool gpu_upload_heap_supported = false;
    bool gpu_upload_heap_probed = false;

    // Stage F49: the adapter the device was made on, from DXGI's own description
    // of it. The PCI identifiers are what the AMD classifier reads, and the
    // description is the marketing name a report prints beside them.
    uint32_t adapter_vendor_id = 0;
    uint32_t adapter_device_id = 0;
    std::string adapter_name;
    // The classification of those identifiers: RDNA 1 to 4, another vendor, or an
    // AMD ID no Navi window this build knows.
    gpu::AmdAdapterIdentity amd_identity;
    // Stage F65: the same identifiers read as Intel's, for the Arc quirks the
    // runner applies on an Xe-HPG or Xe2 board. Not an Intel adapter answers
    // `kNotIntel`.
    gpu::IntelAdapterIdentity intel_identity;

    // Stage F65: the optional shader features a lifted module may ask for,
    // each answered by `CheckFeatureSupport` and each false when the device
    // was never asked. `barycentrics_supported` is `D3D12_OPTIONS3`'s answer;
    // `int64_shader_ops_supported` is `D3D12_OPTIONS1`'s, which covers the
    // 64-bit integer operations and, with shader model 6.6, their atomics.
    bool barycentrics_supported = false;
    bool barycentrics_probed = false;
    bool int64_shader_ops_supported = false;
    bool int64_shader_ops_probed = false;

    // Whether a device answered the questions above. A probe of the module
    // alone leaves this false and the capability fields zero.
    bool device_queried = false;
};

// What a run needs of the host before a Gen9 title's feature set can be served.
struct D3D12CoreRequirements {
    uint32_t shader_model = 0x66;       // SM 6.6
    uint32_t resource_binding_tier = 3;  // Tier 3
    uint32_t raytracing_tier = 11;       // DXR 1.1
    uint32_t wave_lane_min = 32;         // at least one 32-wide wave
    // An announcement is not required for the inbox runtime to work, so the
    // default does not demand one; a run that wants the Agility SDK says so.
    bool require_agility_announcement = false;
};

// Reads the D3D12Core.dll loaded in this process and the runner's own
// announcement. The module half needs no device, so it can be read before one
// is created (which is when the announced path matters).
Status ProbeD3D12Core(D3D12CoreCapabilities& out);
// Fills the device-dependent half from a live `ID3D12Device*`, handed over as
// `void*` so d3d12.h stays out of this header. `device` null is refused.
Status ProbeD3D12Device(void* device, D3D12CoreCapabilities& out);

// Both halves in one call: the module first, then the device over it. A device
// that cannot be asked refuses with the status of the failed query, and the
// fields it could not fill stay zero rather than being guessed.
Status ProbeD3D12Capabilities(void* device, D3D12CoreCapabilities& out);

// Every requirement `caps` does not meet, one line each, naming the required
// value and the value found. An empty list is a host that meets them all.
std::vector<std::string> MissingD3D12Capabilities(const D3D12CoreCapabilities& caps,
                                                 const D3D12CoreRequirements& requirements = {});

// Stage F49: the warning a run prints when the adapter's driver is older than
// its generation needs, which is the case an AMD RDNA 3 or RDNA 4 board falls
// into when it answers no `D3D12_OPTIONS22`. An empty string means there is
// nothing to say about this adapter.
std::string D3D12DriverAgeWarning(const D3D12CoreCapabilities& caps);

// Stage F65: the Arc decisions a run and the shim both read, written once so
// they cannot drift apart. Each reads only `caps`, so a test can build the
// capabilities by hand and check the decision without a device.
//
// `D3D12DescriptorHeapCeiling` is the largest descriptor count a heap
// creation may name on this adapter: 1,000,000 on Xe-HPG and Xe2, where a
// 2,000,000-slot heap fails creation, and 0 when no clamp applies. A shim
// that clamps a heap to the ceiling serves the console's own slot count
// through the descriptor mirror, exactly as it already serves heaps above
// the host's own limit.
//
// `D3D12NeedsLdsWaveFences` says whether the lifted modules have to fence
// after a group-shared store: true on an Xe-HPG or Xe2 board, whose driver
// otherwise reads another wave's store only after a full group barrier, which
// is the 8x8 checkerboard the shadow compute leaves when the fence is
// missing. A device that was never probed answers false: the runner does not
// slow every host down for a card it never saw.
//
// `D3D12BarycentricsSupported` and `D3D12Int64ShaderOpsSupported` are the
// optional shader features a lifted module may use, guarded: each answers the
// device's own `CheckFeatureSupport` answer, and false when the device was
// never asked, so a caller that skips the probe gets the conservative answer
// rather than a guess.
uint32_t D3D12DescriptorHeapCeiling(const D3D12CoreCapabilities& caps);
bool D3D12NeedsLdsWaveFences(const D3D12CoreCapabilities& caps);
bool D3D12BarycentricsSupported(const D3D12CoreCapabilities& caps);
bool D3D12Int64ShaderOpsSupported(const D3D12CoreCapabilities& caps);

// The formatted block a log line or a diagnostics dump prints: where the
// runtime came from, which version it is, the adapter and its AMD generation,
// the four capabilities, and, when there are any, the misses and the driver-age
// warning.
std::string FormatD3D12CoreReport(const D3D12CoreCapabilities& caps,
                                 const D3D12CoreRequirements& requirements = {});

// The names D3D12 uses, spelled as the API declares them ("6.6", "tier 3",
// "1.1"). An unknown value is stated as "unknown (<value>)".
std::string ShaderModelName(uint32_t shader_model);
std::string ResourceBindingTierName(uint32_t tier);
std::string RaytracingTierName(uint32_t tier);
// Stage F66: the mesh shader tier, as `D3D12_MESH_SHADER_TIER` spells it.
std::string MeshShaderTierName(uint32_t tier);

// Stage F66: the run-level mesh policy. `BLACKWALL_EMULATE_MESH_SHADERS`
// forces the compute emulation on a host that has mesh shaders, or explicitly
// off on one that has none; left alone, a probed tier of zero is what turns
// the emulation on, because that is the host it exists for.
enum class MeshEmulationOverride {
    kDefault = 0,  // the probed tier decides
    kForceOn = 1,
    kForceOff = 2,
};

// Reads one value of `BLACKWALL_EMULATE_MESH_SHADERS`. Unset, empty and the
// words `0`, `off` and `false` are the default and the explicit off; anything
// else is the explicit on.
MeshEmulationOverride ParseMeshEmulationOverride(const char* value);

// Whether a run on a host with these capabilities lowers mesh dispatches to
// the compute path. The variable is read on every call, so a run can change it
// between two probes of its own.
bool MeshShaderEmulationForRun(const D3D12CoreCapabilities& caps);

// The capabilities of the last device this process probed, and whether one has
// been probed at all. The backend fills it when it creates its device, so a
// shim or a test can read what the host offered without creating another one.
const D3D12CoreCapabilities& LastProbedD3D12Capabilities();
bool HasProbedD3D12Capabilities();

}  // namespace blackwall
