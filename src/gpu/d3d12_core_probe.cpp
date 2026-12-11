// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/d3d12_core_probe.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <d3d12.h>
#  include <dxgi1_6.h>
#endif

namespace blackwall {

namespace {

D3D12CoreCapabilities g_last_probe;
bool g_has_probe = false;

#if defined(_WIN32)

// The runner's own announcement, read from its image rather than from a
// variable in this translation unit: a build that does not export the two
// symbols has nothing to find, and a build that does is read exactly as the
// D3D12 loader will read it.
D3D12AgilityAnnouncement ReadOwnAnnouncement() {
    D3D12AgilityAnnouncement announcement;
    HMODULE self = GetModuleHandleW(nullptr);
    if (!self) {
        return announcement;
    }
    // The exports are `const UINT D3D12SDKVersion` and `const char*
    // D3D12SDKPath`; the version is read as a pointer to the constant, the path
    // as a pointer to the pointer.
    const auto version = reinterpret_cast<const UINT*>(
        reinterpret_cast<const void*>(GetProcAddress(self, "D3D12SDKVersion")));
    const auto path = reinterpret_cast<const char* const*>(
        reinterpret_cast<const void*>(GetProcAddress(self, "D3D12SDKPath")));
    if (!version || !path) {
        return announcement;
    }
    announcement.announced = true;
    announcement.sdk_version = static_cast<uint32_t>(*version);
    if (*path) {
        announcement.sdk_path = *path;
    }
    return announcement;
}

std::string WideToUtf8(const wchar_t* text) {
    if (!text || !*text) {
        return std::string();
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) {
        return std::string();
    }
    std::string out(static_cast<size_t>(bytes - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), bytes, nullptr, nullptr);
    return out;
}

// The Agility SDK's D3D12_OPTIONS22, asked for by value: an SDK older than the
// one that introduced it stops its D3D12_FEATURE before this number and answers
// E_INVALIDARG, which is the "not this one" the probe reads as unsupported.
constexpr uint32_t kFeatureOptions22 = 65;

// The head of `D3D12_FEATURE_DATA_D3D12_OPTIONS22`, which is all this reads: the
// structure opens with two BOOLs and the second is the one that matters. The SDK
// appends the rest, and `CheckFeatureSupport` wants exactly the size the loaded
// runtime knows, so the probe offers the sizes a runtime can declare and keeps
// the first one it answers. A structure that grows in front of these two fields
// instead would be read as the wrong answer, so the fields are taken in the
// order the SDK documents them and a refused size is simply tried next.
struct Options22Head {
    int32_t shader_execution_reordering_actually_reorders;
    int32_t create_byte_offset_views_supported;
};

// Whether the device creates byte-offset buffer views, and whether it answered
// the question at all. The answer is not a requirement of a run: it selects
// between two ways of writing the same view.
bool ProbeCreateByteOffsetViews(ID3D12Device* device, bool& supported) {
    static constexpr UINT kSizes[] = {16u, 24u, 32u, 48u, 64u};
    for (UINT size : kSizes) {
        if (size < sizeof(Options22Head)) {
            continue;
        }
        std::vector<uint8_t> answer(size, 0);
        const HRESULT hr = device->CheckFeatureSupport(
            static_cast<D3D12_FEATURE>(kFeatureOptions22), answer.data(), size);
        if (FAILED(hr)) {
            continue;
        }
        Options22Head head{};
        std::memcpy(&head, answer.data(), sizeof(head));
        supported = head.create_byte_offset_views_supported != 0;
        return true;
    }
    supported = false;
    return false;
}

// Whether the device serves a GPU upload heap, and whether it answered the
// question at all. The answer decides nothing by itself: a run opts out with
// `BLACKWALL_GPU_UPLOAD=0`, and the shim falls back to the DEFAULT heap when
// the host refuses a resource it did offer to take.
bool ProbeGpuUploadHeap(ID3D12Device* device, bool& supported) {
#if defined(_WIN32)
    if (!device) {
        supported = false;
        return false;
    }
    // D3D12_FEATURE_DATA_D3D12_OPTIONS16, asked for by value: a runtime older
    // than the one that introduced it stops its D3D12_FEATURE before this
    // number and answers E_INVALIDARG, which is the "not this one" the probe
    // reads as unsupported. The struct is two BOOLs, the second the one that
    // matters, and the size-probe walk keeps the first size the loaded runtime
    // answers, the same walk the OPTIONS22 probe above takes.
    constexpr uint32_t kFeatureOptions16 = 45;
    struct Options16Head {
        int32_t dynamic_depth_bias_supported;
        int32_t gpu_upload_heap_supported;
    };
    static_assert(sizeof(Options16Head) == 8, "OPTIONS16 opens with two BOOLs");
    static constexpr UINT kSizes[] = {8u, 16u, 24u, 32u};
    for (UINT size : kSizes) {
        if (size < sizeof(Options16Head)) {
            continue;
        }
        std::vector<uint8_t> answer(size, 0);
        const HRESULT hr = device->CheckFeatureSupport(
            static_cast<D3D12_FEATURE>(kFeatureOptions16), answer.data(), size);
        if (FAILED(hr)) {
            continue;
        }
        Options16Head head{};
        std::memcpy(&head, answer.data(), sizeof(head));
        supported = head.gpu_upload_heap_supported != 0;
        return true;
    }
    supported = false;
    return false;
#else
    (void)device;
    supported = false;
    return false;
#endif
}

// Stage F49: which adapter the device was made on. The device's own LUID is the
// only thing that maps a device to an adapter, so the LUID is asked for and the
// factory enumerates the adapter it belongs to; the PCI identifiers that come
// back are what the AMD classifier reads. A host that refuses any step leaves the
// fields zero, and the report then says no adapter was identified instead of
// naming a generation it never read.
void ProbeAdapterIdentity(ID3D12Device* device, D3D12CoreCapabilities& out) {
    if (!device) {
        return;
    }
    const LUID luid = device->GetAdapterLuid();
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) ||
        !factory) {
        return;
    }
    IDXGIAdapter1* adapter = nullptr;
    // `EnumAdapterByLuid` belongs to IDXGIFactory4, which every runtime this runner
    // targets answers; one that does not leaves the adapter unnamed.
    IDXGIFactory4* factory4 = nullptr;
    if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory4),
                                          reinterpret_cast<void**>(&factory4))) &&
        factory4) {
        factory4->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1),
                                   reinterpret_cast<void**>(&adapter));
        factory4->Release();
    }
    factory->Release();
    if (!adapter) {
        return;
    }
    DXGI_ADAPTER_DESC1 desc{};
    if (SUCCEEDED(adapter->GetDesc1(&desc))) {
        out.adapter_vendor_id = desc.VendorId;
        out.adapter_device_id = desc.DeviceId;
        out.adapter_name = WideToUtf8(desc.Description);
        out.amd_identity = gpu::ClassifyAmdAdapter(desc.VendorId, desc.DeviceId);
        out.intel_identity = gpu::ClassifyIntelAdapter(desc.VendorId, desc.DeviceId);
    }
    adapter->Release();
}


// Read the version resource of a specific module path (not necessarily loaded).
// Returns the four version parts and the formatted string, or leaves them zero/empty on failure.
void ReadModuleVersionAtPath(const wchar_t* module_path, D3D12CoreCapabilities& out) {
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(module_path, &handle);
    if (size == 0) {
        return;
    }
    std::vector<uint8_t> buffer(size);
    if (!GetFileVersionInfoW(module_path, 0, size, buffer.data())) {
        return;
    }
    VS_FIXEDFILEINFO* info = nullptr;
    UINT info_size = 0;
    if (!VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void**>(&info), &info_size) || !info) {
        return;
    }
    out.version_major = static_cast<uint16_t>(HIWORD(info->dwFileVersionMS));
    out.version_minor = static_cast<uint16_t>(LOWORD(info->dwFileVersionMS));
    out.version_build = static_cast<uint16_t>(HIWORD(info->dwFileVersionLS));
    out.version_revision = static_cast<uint16_t>(LOWORD(info->dwFileVersionLS));
    char text[64] = {};
    std::snprintf(text, sizeof(text), "%u.%u.%u.%u", out.version_major, out.version_minor,
                  out.version_build, out.version_revision);
    out.core_version = text;
}

// Probe the colocated D3D12\D3D12Core.dll (the Agility SDK runtime) for its
// VS_FIXEDFILEINFO version. The file version follows the pattern 1.<SDK>.<patch>.0,
// so the SDK version is the minor component. Returns true if the colocated DLL
// was found and read, false if missing or unreadable (fallback to System32).
bool ProbeColocatedD3D12Core(D3D12CoreCapabilities& out) {
    wchar_t exe_path[MAX_PATH * 2] = {};
    const DWORD exe_written = GetModuleFileNameW(nullptr, exe_path, MAX_PATH * 2);
    if (exe_written == 0 || exe_written >= MAX_PATH * 2) {
        return false;
    }
    // Find the directory containing the executable.
    wchar_t* last_slash = wcsrchr(exe_path, L'\\');
    if (!last_slash) {
        return false;
    }
    *last_slash = L'\0';
    // Append D3D12\D3D12Core.dll
    wcscat_s(exe_path, L"\\D3D12\\D3D12Core.dll");

    DWORD attrs = GetFileAttributesW(exe_path);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }

    ReadModuleVersionAtPath(exe_path, out);
    if (out.core_version.empty()) {
        return false;
    }
    out.core_path = WideToUtf8(exe_path);
    // The file version is 1.<SDK>.<patch>.0, so SDK version = minor component
    out.agility.announced = true;
    out.agility.sdk_version = out.version_minor;
    out.agility.sdk_path = ".\\D3D12\\";
    return true;
}

// The module's file version, from its version resource. A module without one
// (a dump build) leaves every part zero and the string empty, which the report
// states rather than inventing a version.
void ReadModuleVersion(const wchar_t* module_path, D3D12CoreCapabilities& out) {
    ReadModuleVersionAtPath(module_path, out);
}

#endif  // _WIN32

}  // namespace

Status ProbeD3D12Core(D3D12CoreCapabilities& out) {
#if defined(_WIN32)
    // The D3D12 loader loads D3D12Core.dll when the first device is made, so a
    // probe before that finds no module and says so instead of failing: the
    // announcement is still readable, and that is what decides which module
    // will be loaded.
    out = D3D12CoreCapabilities{};
    out.agility = ReadOwnAnnouncement();

    // First, probe the colocated D3D12\D3D12Core.dll (Agility SDK runtime)
    // by reading its VS_FIXEDFILEINFO version resource directly from disk.
    // This works before any D3D12 initialization and determines the exact
    // D3D12SDKVersion the colocated runtime provides.
    bool has_colocated = ProbeColocatedD3D12Core(out);

    // If no colocated runtime, fall back to checking what's loaded (which
    // happens after device creation) or the System32 inbox runtime.
    if (!has_colocated) {
        HMODULE core = GetModuleHandleW(L"D3D12Core.dll");
        if (!core) {
            // No D3D12Core.dll loaded yet - this is expected before device creation.
            // The announcement (if any) still determines which runtime will load.
            return Status::Ok();
        }
        wchar_t path[MAX_PATH * 2] = {};
        constexpr DWORD kPathBytes = static_cast<DWORD>(MAX_PATH * 2);
        const DWORD written = GetModuleFileNameW(core, path, kPathBytes);
        if (written == 0 || written >= kPathBytes) {
            return Status::Error(StatusCode::DeviceError, "The path of the loaded D3D12Core.dll could not be read");
        }
        out.core_path = WideToUtf8(path);
        ReadModuleVersion(path, out);
    }
    return Status::Ok();
#else
    (void)out;
    return Status::Error(StatusCode::NotImplemented, "D3D12 is a Windows API");
#endif
}
Status ProbeD3D12Device(void* device, D3D12CoreCapabilities& out) {
#if defined(_WIN32)
    if (!device) {
        return Status::Error(StatusCode::InvalidArgument, "A capability probe needs a device");
    }
    auto* d3d_device = static_cast<ID3D12Device*>(device);

    // The shader model is asked for one platform level at a time, newest
    // first: the query answers E_INVALIDARG for a level the device does not
    // have, and the newest one it answers is the level its shaders use.
    // The level is asked for by value: an SDK older than the one a build uses
    // still understands the query, and a level it does not know is answered
    // with E_INVALIDARG, which is exactly the "not this one" this walks past.
    constexpr uint32_t kModels[] = {0x69, 0x68, 0x67, 0x66, 0x65, 0x64,
                                    0x63, 0x62, 0x61, 0x60, 0x51};
    for (uint32_t model : kModels) {
        D3D12_FEATURE_DATA_SHADER_MODEL supported{};
        supported.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(model);
        if (SUCCEEDED(d3d_device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &supported,
                                                      sizeof(supported)))) {
            out.highest_shader_model = static_cast<uint32_t>(supported.HighestShaderModel);
            break;
        }
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (SUCCEEDED(d3d_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)))) {
        out.resource_binding_tier = static_cast<uint32_t>(options.ResourceBindingTier);
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
    if (SUCCEEDED(d3d_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5)))) {
        out.raytracing_tier = static_cast<uint32_t>(options5.RaytracingTier);
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1{};
    if (SUCCEEDED(d3d_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1, sizeof(options1)))) {
        out.wave_lane_min = options1.WaveLaneCountMin;
        out.wave_lane_max = options1.WaveLaneCountMax;
        // Stage F65: the same answer carries the 64-bit integer operations a
        // lifted module may use, and, with shader model 6.6, their atomics.
        out.int64_shader_ops_supported = options1.Int64ShaderOps != 0;
        out.int64_shader_ops_probed = true;
    }

    // Stage F65: the pixel-shader barycentrics a lifted program may ask for.
    // A runtime that predates `D3D12_OPTIONS3` refuses the check, and the
    // feature then reads as unsupported rather than guessed.
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options3{};
    if (SUCCEEDED(d3d_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options3, sizeof(options3)))) {
        out.barycentrics_supported = options3.BarycentricsSupported != 0;
        out.barycentrics_probed = true;
    }

    // Stage F66: the mesh shader tier. A runtime that predates the query
    // refuses it, which is recorded as not probed instead of as a tier of
    // zero, so the emulation policy does not lower a dispatch on a host whose
    // answer was never read.
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7{};
    if (SUCCEEDED(d3d_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7,
                                                  sizeof(options7)))) {
        out.mesh_shader_tier = static_cast<uint32_t>(options7.MeshShaderTier);
        out.mesh_shader_probed = true;
    }

    // F27: the Agility SDK's byte-offset buffer views. A runtime that predates
    // D3D12_OPTIONS22 refuses the check, and the runner then writes a range it
    // cannot place in elements as a null SRV instead of asking for a view that
    // removes the device.
    out.byte_offset_views_probed = ProbeCreateByteOffsetViews(
        d3d_device, out.create_byte_offset_views_supported);

    // F63: the GPU upload heap (Resizable BAR). A runtime that predates
    // D3D12_OPTIONS16 refuses the check, and the runner then keeps every buffer
    // on the DEFAULT heap and copies its bytes through staging, which is what
    // it did before this stage.
    out.gpu_upload_heap_probed = ProbeGpuUploadHeap(
        d3d_device, out.gpu_upload_heap_supported);

    // F49: the adapter behind the device, so a report can say which AMD
    // generation a run was measured on and whether its driver is behind.
    ProbeAdapterIdentity(d3d_device, out);

    out.device_queried = true;
    return Status::Ok();
#else
    (void)device;
    (void)out;
    return Status::Error(StatusCode::NotImplemented, "D3D12 is a Windows API");
#endif
}

Status ProbeD3D12Capabilities(void* device, D3D12CoreCapabilities& out) {
    const Status module = ProbeD3D12Core(out);
    if (!module.ok()) {
        return module;
    }
    const Status queried = ProbeD3D12Device(device, out);
    if (queried.ok()) {
        g_last_probe = out;
        g_has_probe = true;
    }
    return queried;
}

std::string ShaderModelName(uint32_t shader_model) {
    if (shader_model == 0) {
        return "unknown";
    }
    char text[32] = {};
    std::snprintf(text, sizeof(text), "%u.%u", (shader_model >> 4) & 0xF, shader_model & 0xF);
    return text;
}

std::string ResourceBindingTierName(uint32_t tier) {
    switch (tier) {
        case 1: return "tier 1";
        case 2: return "tier 2";
        case 3: return "tier 3";
        default: break;
    }
    char text[32] = {};
    std::snprintf(text, sizeof(text), "unknown (%u)", tier);
    return text;
}

std::string RaytracingTierName(uint32_t tier) {
    switch (tier) {
        case 10: return "1.0";
        case 11: return "1.1";
        case 12: return "1.2";
        default: break;
    }
    char text[32] = {};
    std::snprintf(text, sizeof(text), "unknown (%u)", tier);
    return text;
}

std::string MeshShaderTierName(uint32_t tier) {
#if defined(_WIN32)
    // The tier values are the enumeration the build's own SDK declares. A newer
    // SDK has renumbered them once already, so the names follow the constants
    // the query was compiled with rather than literals this file could
    // silently drift away from.
    if (tier == static_cast<uint32_t>(D3D12_MESH_SHADER_TIER_NOT_SUPPORTED)) {
        return "not supported";
    }
    if (tier == static_cast<uint32_t>(D3D12_MESH_SHADER_TIER_1)) {
        return "tier 1";
    }
#else
    if (tier == 0u) {
        return "not supported";
    }
    if (tier == 1u) {
        return "tier 1";
    }
#endif
    char text[32] = {};
    std::snprintf(text, sizeof(text), "unknown (%u)", tier);
    return text;
}

MeshEmulationOverride ParseMeshEmulationOverride(const char* value) {
    if (value == nullptr || value[0] == '\0') {
        return MeshEmulationOverride::kDefault;
    }
    // `0`, `off` and `false` are the explicit off: a run that wants to see the
    // refusal a host without the extension gets says so.
    if ((value[0] == '0' && value[1] == '\0') || std::strcmp(value, "off") == 0 ||
        std::strcmp(value, "false") == 0) {
        return MeshEmulationOverride::kForceOff;
    }
    return MeshEmulationOverride::kForceOn;
}

bool MeshShaderEmulationForRun(const D3D12CoreCapabilities& caps) {
    static constexpr char kMeshEmulationVariable[] = "BLACKWALL_EMULATE_MESH_SHADERS";
#if defined(_MSC_VER)
    // `_dupenv_s` is the spelling this translation unit's /W4 answers; the
    // buffer it hands back is the caller's to free.
    char* value = nullptr;
    size_t value_bytes = 0;
    if (_dupenv_s(&value, &value_bytes, kMeshEmulationVariable) != 0) {
        value = nullptr;
    }
    const MeshEmulationOverride forced = ParseMeshEmulationOverride(value);
    std::free(value);
#else
    const MeshEmulationOverride forced =
        ParseMeshEmulationOverride(std::getenv(kMeshEmulationVariable));
#endif
    if (forced == MeshEmulationOverride::kForceOn) {
        return true;
    }
    if (forced == MeshEmulationOverride::kForceOff) {
        return false;
    }
    // The default: only a host whose answer was read and named no tier. An
    // unprobed host is unknown, and the emulation is not turned on for it.
    return caps.mesh_shader_probed && caps.mesh_shader_tier == 0;
}

std::vector<std::string> MissingD3D12Capabilities(const D3D12CoreCapabilities& caps,
                                                 const D3D12CoreRequirements& requirements) {
    std::vector<std::string> missing;
    if (!caps.device_queried) {
        missing.push_back("no D3D12 device was probed, so no capability could be checked");
        return missing;
    }
    if (caps.highest_shader_model < requirements.shader_model) {
        missing.push_back("Shader Model " + ShaderModelName(requirements.shader_model) + " is required, the host has " +
                          ShaderModelName(caps.highest_shader_model));
    }
    if (caps.resource_binding_tier < requirements.resource_binding_tier) {
        missing.push_back("Resource Binding " + ResourceBindingTierName(requirements.resource_binding_tier) +
                          " is required, the host has " + ResourceBindingTierName(caps.resource_binding_tier));
    }
    if (caps.raytracing_tier < requirements.raytracing_tier) {
        missing.push_back("DXR " + RaytracingTierName(requirements.raytracing_tier) +
                          " is required, the host has " + RaytracingTierName(caps.raytracing_tier));
    }
    if (caps.wave_lane_max < requirements.wave_lane_min ||
        (caps.wave_lane_max != 0 && caps.wave_lane_min == 0)) {
        char text[128] = {};
        std::snprintf(text, sizeof(text), "a wave of at least %u lanes is required, the host has %u..%u",
                      requirements.wave_lane_min, caps.wave_lane_min, caps.wave_lane_max);
        missing.push_back(text);
    }
    if (requirements.require_agility_announcement && !caps.agility.announced) {
        missing.push_back("an Agility SDK runtime is required, but the executable exports neither "
                          "D3D12SDKVersion nor D3D12SDKPath");
    }
    return missing;
}

std::string D3D12DriverAgeWarning(const D3D12CoreCapabilities& caps) {
    if (!caps.device_queried) return std::string();
    return gpu::AmdDriverAgeWarning(caps.amd_identity, caps.create_byte_offset_views_supported);
}

uint32_t D3D12DescriptorHeapCeiling(const D3D12CoreCapabilities& caps) {
    return gpu::IntelDescriptorHeapCeiling(caps.intel_identity.generation);
}

bool D3D12NeedsLdsWaveFences(const D3D12CoreCapabilities& caps) {
    return gpu::IntelGenerationNeedsArcQuirks(caps.intel_identity.generation);
}

bool D3D12BarycentricsSupported(const D3D12CoreCapabilities& caps) {
    return caps.barycentrics_probed && caps.barycentrics_supported;
}

bool D3D12Int64ShaderOpsSupported(const D3D12CoreCapabilities& caps) {
    return caps.int64_shader_ops_probed && caps.int64_shader_ops_supported;
}

std::string FormatD3D12CoreReport(const D3D12CoreCapabilities& caps,
                                 const D3D12CoreRequirements& requirements) {
    std::string report;
    char line[512] = {};

    report += "D3D12 runtime: ";
    if (caps.core_path.empty()) {
        report += "D3D12Core.dll is not loaded (the inbox runtime loads it with the first device)";
    } else {
        report += caps.core_path;
    }
    report += "\n";
    if (!caps.core_version.empty()) {
        std::snprintf(line, sizeof(line), "D3D12Core version: %s\n", caps.core_version.c_str());
        report += line;
    }
    if (caps.agility.announced) {
        std::snprintf(line, sizeof(line), "Agility SDK: announced version %u, path \"%s\"\n",
                      caps.agility.sdk_version, caps.agility.sdk_path.c_str());
        report += line;
        // Determine feature tier from SDK version
        if (caps.agility.sdk_version >= 620) {
            report += "Agility SDK feature tier: 1.620+ (ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)\n";
        } else if (caps.agility.sdk_version >= 614) {
            report += "Agility SDK feature tier: 1.614+ (ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)\n";
        } else {
            std::snprintf(line, sizeof(line), "Agility SDK feature tier: 1.%u (may lack ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)\n",
                          caps.agility.sdk_version);
            report += line;
        }
    } else {
        report += "Agility SDK: not announced (the executable exports no D3D12SDKVersion/D3D12SDKPath)\n";
        report += "Agility SDK feature tier: inbox runtime (no ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)\n";
    }
    if (caps.device_queried) {
        if (caps.adapter_vendor_id != 0 || caps.adapter_device_id != 0) {
            std::snprintf(line, sizeof(line), "Adapter: %s (0x%04X:0x%04X)\n",
                          caps.adapter_name.empty() ? "unnamed" : caps.adapter_name.c_str(),
                          caps.adapter_vendor_id, caps.adapter_device_id);
            report += line;
            report += gpu::FormatAmdAdapterLine(caps.amd_identity);
            report += "\n";
            // Stage F65: an Intel board is named the same way, with the quirks
            // the run applies on it, because a report that states only the AMD
            // line hides the one vendor whose answers differ.
            if (caps.intel_identity.generation != gpu::IntelGpuGeneration::kNotIntel) {
                report += "Intel adapter generation: ";
                report += gpu::IntelGpuGenerationName(caps.intel_identity.generation);
                if (caps.intel_identity.family != nullptr &&
                    caps.intel_identity.family[0] != '\0') {
                    char pci[32] = {};
                    std::snprintf(pci, sizeof(pci), " (0x%04X:0x%04X)", caps.adapter_vendor_id,
                                  caps.adapter_device_id);
                    report += pci;
                }
                report += "\n";
                if (gpu::IntelGenerationNeedsArcQuirks(caps.intel_identity.generation)) {
                    std::snprintf(line, sizeof(line),
                                  "Arc quirks: LDS wave fences on, descriptor heap ceiling %u slots\n",
                                  D3D12DescriptorHeapCeiling(caps));
                    report += line;
                }
            }
        } else {
            report += "Adapter: not identified (the device's LUID named no adapter)\n";
        }
        std::snprintf(line, sizeof(line),
                      "Capabilities: Shader Model %s, Resource Binding %s, DXR %s, wave lanes %u..%u\n",
                      ShaderModelName(caps.highest_shader_model).c_str(),
                      ResourceBindingTierName(caps.resource_binding_tier).c_str(),
                      RaytracingTierName(caps.raytracing_tier).c_str(), caps.wave_lane_min,
                      caps.wave_lane_max);
        report += line;
    } else {
        report += "Adapter: not identified (no device)\n";
        report += "Capabilities: not queried (no device)\n";
    }
    const std::string driver_warning = D3D12DriverAgeWarning(caps);
    if (!driver_warning.empty()) {
        report += "Warning: " + driver_warning + "\n";
    }
    if (caps.byte_offset_views_probed) {
        report += caps.create_byte_offset_views_supported
                      ? "Byte-offset buffer views: supported (D3D12_OPTIONS22)\n"
                      : "Byte-offset buffer views: not supported (D3D12_OPTIONS22 says no)\n";
    } else if (caps.device_queried) {
        report += "Byte-offset buffer views: not supported (the runtime answers no D3D12_OPTIONS22)\n";
    }
    if (caps.gpu_upload_heap_probed) {
        report += caps.gpu_upload_heap_supported
                      ? "GPU upload heap (ReBAR): supported (D3D12_OPTIONS16)\n"
                      : "GPU upload heap (ReBAR): not supported (D3D12_OPTIONS16 says no)\n";
    } else if (caps.device_queried) {
        report += "GPU upload heap (ReBAR): not supported (the runtime answers no D3D12_OPTIONS16)\n";
    }
    // Stage F65: the optional shader features a lifted module may ask for,
    // stated the way a missing one costs, so a run that refuses a feature
    // names the answer it read rather than a silence.
    if (caps.barycentrics_probed) {
        report += caps.barycentrics_supported
                      ? "Pixel-shader barycentrics: supported (D3D12_OPTIONS3)\n"
                      : "Pixel-shader barycentrics: not supported (D3D12_OPTIONS3 says no)\n";
    } else if (caps.device_queried) {
        report += "Pixel-shader barycentrics: not supported (the runtime answers no D3D12_OPTIONS3)\n";
    }
    if (caps.int64_shader_ops_probed) {
        report += caps.int64_shader_ops_supported
                      ? "64-bit integer shader ops: supported (D3D12_OPTIONS1)\n"
                      : "64-bit integer shader ops: not supported (D3D12_OPTIONS1 says no)\n";
    } else if (caps.device_queried) {
        report += "64-bit integer shader ops: not supported (the runtime answers no D3D12_OPTIONS1)\n";
    }
    const std::vector<std::string> missing = MissingD3D12Capabilities(caps, requirements);
    if (missing.empty()) {
        report += "Required capabilities: all present\n";
    } else {
        report += "Required capabilities missing:\n";
        for (const std::string& reason : missing) {
            report += "  - " + reason + "\n";
        }
    }
    return report;
}
const D3D12CoreCapabilities& LastProbedD3D12Capabilities() {
    return g_last_probe;
}

bool HasProbedD3D12Capabilities() {
    return g_has_probe;
}

}  // namespace blackwall
