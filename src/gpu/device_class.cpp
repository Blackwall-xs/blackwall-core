// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #530: the host adapter's device class and the translator defaults it
// gates. The classification is pure over the raw PCI identifiers, the probed
// maximum wave lane count and the three switch values; the device-creation
// helpers read those from DXGI and D3D12 and publish the answer once for the
// process.

// std::getenv is the switch reader the rest of the tree uses; MSVC marks it
// deprecated without this.
#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/gpu/device_class.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>
#include <dxgi.h>
#include <dxgi1_6.h>
#endif

namespace blackwall::gpu {

namespace {

bool EqualsNoCase(const char* value, const char* word) noexcept {
    if (value == nullptr || word == nullptr) return false;
    while (*value != '\0' && *word != '\0') {
        char a = *value;
        char b = *word;
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
        ++value;
        ++word;
    }
    return *value == '\0' && *word == '\0';
}

}  // namespace

const char* Rdna2ClassSourceName(Rdna2ClassSource source) noexcept {
    switch (source) {
        case Rdna2ClassSource::kRange: return "range";
        case Rdna2ClassSource::kForcedOn: return "forced-on";
        case Rdna2ClassSource::kForcedOff: return "forced-off";
    }
    return "range";
}

const char* WaveLaneSourceName(WaveLaneSource source) noexcept {
    switch (source) {
        case WaveLaneSource::kProbe: return "probe";
        case WaveLaneSource::kForced32: return "forced-32";
        case WaveLaneSource::kForced64: return "forced-64";
    }
    return "probe";
}

const char* PixelLaneSourceName(PixelLaneSource source) noexcept {
    switch (source) {
        case PixelLaneSource::kDeviceClass: return "device-class";
        case PixelLaneSource::kForcedFirstLane: return "forced-first-lane";
        case PixelLaneSource::kForcedPerLane: return "forced-per-lane";
    }
    return "device-class";
}

bool ConservativeRdna2Class(uint32_t vendor_id, uint32_t device_id) noexcept {
    if (vendor_id != kAmdVendorId) return false;
    // The AMD classifier's own PCI-sourced windows: a device ID outside every
    // window answers `kUnknown` there and is not held to the RDNA 2 class.
    return ClassifyAmdAdapter(vendor_id, device_id).generation == AmdGpuGeneration::kRdna2;
}

Rdna2ClassSource ParseRdna2ClassSource(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0') return Rdna2ClassSource::kRange;
    if (EqualsNoCase(value, "on") || std::strcmp(value, "1") == 0 ||
        EqualsNoCase(value, "true") || EqualsNoCase(value, "yes")) {
        return Rdna2ClassSource::kForcedOn;
    }
    if (EqualsNoCase(value, "off") || std::strcmp(value, "0") == 0 ||
        EqualsNoCase(value, "false") || EqualsNoCase(value, "no")) {
        return Rdna2ClassSource::kForcedOff;
    }
    // `auto` in any spelling, and a typo, keep the range check: the default is
    // the strict side and a typo must not silently change it.
    return Rdna2ClassSource::kRange;
}

WaveLaneSource ParseWaveLaneSource(const char* value) noexcept {
    if (value == nullptr) return WaveLaneSource::kProbe;
    if (std::strcmp(value, "32") == 0) return WaveLaneSource::kForced32;
    if (std::strcmp(value, "64") == 0) return WaveLaneSource::kForced64;
    return WaveLaneSource::kProbe;
}

PixelLaneSource ParsePixelLaneSource(const char* value) noexcept {
    if (value == nullptr) return PixelLaneSource::kDeviceClass;
    if (EqualsNoCase(value, "first-lane")) return PixelLaneSource::kForcedFirstLane;
    if (EqualsNoCase(value, "per-lane")) return PixelLaneSource::kForcedPerLane;
    return PixelLaneSource::kDeviceClass;
}

HostDeviceFacts ResolveHostDeviceFacts(const HostDeviceInputs& inputs,
                                       const char* rdna2_override,
                                       const char* wave_override,
                                       const char* pixel_lane_override) noexcept {
    HostDeviceFacts facts;
    facts.vendor_id = inputs.vendor_id;
    facts.device_id = inputs.device_id;
    facts.vendor = VendorClassFromId(inputs.vendor_id);

    facts.rdna2_source = ParseRdna2ClassSource(rdna2_override);
    switch (facts.rdna2_source) {
        case Rdna2ClassSource::kForcedOn:
            facts.rdna2 = true;
            break;
        case Rdna2ClassSource::kForcedOff:
            facts.rdna2 = false;
            break;
        case Rdna2ClassSource::kRange:
        default:
            facts.rdna2 = ConservativeRdna2Class(inputs.vendor_id, inputs.device_id);
            break;
    }

    facts.wave_source = ParseWaveLaneSource(wave_override);
    facts.max_wave_lanes = inputs.max_wave_lanes;
    switch (facts.wave_source) {
        case WaveLaneSource::kForced32:
            facts.max_wave_lanes = 32u;
            break;
        case WaveLaneSource::kForced64:
            facts.max_wave_lanes = 64u;
            break;
        case WaveLaneSource::kProbe:
        default:
            break;
    }

    facts.pixel_lane_source = ParsePixelLaneSource(pixel_lane_override);
    return facts;
}

HostDeviceFacts HostDeviceFactsFromEnvironment(const HostDeviceInputs& inputs) noexcept {
    return ResolveHostDeviceFacts(inputs, std::getenv(kRdna2ClassEnvVar),
                                  std::getenv(kHostWaveEnvVar), std::getenv(kPixelLaneEnvVar));
}

HostLiftDefaults DeriveHostLiftDefaults(const HostDeviceFacts& facts) noexcept {
    HostLiftDefaults defaults;
    // The host wave default: a host whose maximum wave is 32 lanes cannot run a
    // 64-lane module, so the lift asks for the 32-lane host-wave emulation (the
    // caller walks the wave cascade, so a program the emulation cannot place
    // keeps its own wave). A 64-lane host, a narrower software range and an
    // unprobed host all follow the program, which is what the runtime passed
    // before this stage.
    defaults.host_wave_size = facts.max_wave_lanes == 32u ? 32u : 0u;
    // The pixel lane default: the AMD-safe first-lane form. The tree's F25
    // default was already that form on every vendor, so the other vendors keep
    // their behaviour; the switch forces either side.
    switch (facts.pixel_lane_source) {
        case PixelLaneSource::kForcedPerLane:
            defaults.pixel_lane = PixelLaneForm::kPerLane;
            break;
        case PixelLaneSource::kForcedFirstLane:
        case PixelLaneSource::kDeviceClass:
        default:
            defaults.pixel_lane = PixelLaneForm::kFirstLane;
            break;
    }
    defaults.device_class_tag = HostDeviceClassTag(facts);
    return defaults;
}

uint32_t HostDeviceClassTag(const HostDeviceFacts& facts) noexcept {
    uint32_t tag = 0;
    if (facts.vendor == AdapterVendorClass::kAmd) tag |= kDeviceClassAmdBit;
    if (facts.rdna2) tag |= kDeviceClassRdna2Bit;
    return tag;
}

namespace {

std::mutex g_facts_mutex;
HostDeviceFacts g_active_facts{};
bool g_facts_resolved = false;

HostDeviceFacts Publish(HostDeviceFacts facts) {
    {
        std::lock_guard<std::mutex> lock(g_facts_mutex);
        g_active_facts = facts;
        g_facts_resolved = true;
    }
    const std::string line = FormatHostDeviceFactsLine(facts);
    std::fprintf(stderr, "[Blackwall][device] %s\n", line.c_str());
    std::fflush(stderr);
    return facts;
}

}  // namespace

HostDeviceFacts ActiveHostDeviceFacts() noexcept {
    std::lock_guard<std::mutex> lock(g_facts_mutex);
    return g_active_facts;
}

bool HostDeviceFactsResolved() noexcept {
    std::lock_guard<std::mutex> lock(g_facts_mutex);
    return g_facts_resolved;
}

std::string FormatHostDeviceFactsLine(const HostDeviceFacts& facts) {
    const HostLiftDefaults defaults = DeriveHostLiftDefaults(facts);
    char line[384] = {};
    std::snprintf(line, sizeof(line),
                  "host device class: vendor=%s(0x%04X:0x%04X) rdna2=%s(%s) "
                  "max_wave_lanes=%u(%s) host_wave=%u pixel_lane=%s(%s) class_tag=%u",
                  AdapterVendorClassName(facts.vendor), facts.vendor_id, facts.device_id,
                  facts.rdna2 ? "yes" : "no", Rdna2ClassSourceName(facts.rdna2_source),
                  facts.max_wave_lanes, WaveLaneSourceName(facts.wave_source),
                  static_cast<unsigned>(defaults.host_wave_size),
                  defaults.pixel_lane == PixelLaneForm::kPerLane ? "per-lane" : "first-lane",
                  PixelLaneSourceName(facts.pixel_lane_source), defaults.device_class_tag);
    return std::string(line);
}

#if defined(_WIN32)

namespace {

// The PCI identifiers of the DXGI adapter behind a device's LUID, or zeros when
// the adapter cannot be named.
void AdapterIdsFromDevice(ID3D12Device* device, HostDeviceInputs& inputs) {
    if (device == nullptr) return;
    const LUID luid = device->GetAdapterLuid();
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                  reinterpret_cast<void**>(&factory))) ||
        factory == nullptr) {
        return;
    }
    IDXGIFactory4* factory4 = nullptr;
    if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory4),
                                          reinterpret_cast<void**>(&factory4))) &&
        factory4 != nullptr) {
        IDXGIAdapter1* adapter = nullptr;
        if (SUCCEEDED(factory4->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1),
                                                  reinterpret_cast<void**>(&adapter))) &&
            adapter != nullptr) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                inputs.vendor_id = desc.VendorId;
                inputs.device_id = desc.DeviceId;
            }
            adapter->Release();
        }
        factory4->Release();
    }
    factory->Release();
}

}  // namespace

HostDeviceFacts ResolveHostDeviceFactsForDevice(void* d3d12_device) {
    if (d3d12_device == nullptr) return ActiveHostDeviceFacts();
    // The pointer is handed over as `void*` so the header stays free of
    // d3d12.h; ask it for the device interface rather than trusting `void*`.
    IUnknown* unknown = static_cast<IUnknown*>(d3d12_device);
    ID3D12Device* device = nullptr;
    if (FAILED(unknown->QueryInterface(__uuidof(ID3D12Device),
                                       reinterpret_cast<void**>(&device))) ||
        device == nullptr) {
        return ActiveHostDeviceFacts();
    }
    HostDeviceInputs inputs{};
    AdapterIdsFromDevice(device, inputs);
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1,
                                              sizeof(options1)))) {
        inputs.max_wave_lanes = options1.WaveLaneCountMax;
    }
    device->Release();
    return Publish(HostDeviceFactsFromEnvironment(inputs));
}

HostDeviceFacts ResolveHostDeviceFactsForWarmup() {
    if (HostDeviceFactsResolved()) return ActiveHostDeviceFacts();
    HostDeviceInputs inputs{};
    // The same adapter the warm-up's card budget comes from: the one DXGI ranks
    // first for high performance. No device is created here, so the maximum
    // wave lanes stay 0 and the host wave default follows the program.
    IDXGIFactory1* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                     reinterpret_cast<void**>(&factory))) &&
        factory != nullptr) {
        IDXGIAdapter1* adapter = nullptr;
        IDXGIFactory6* factory6 = nullptr;
        if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory6),
                                              reinterpret_cast<void**>(&factory6))) &&
            factory6 != nullptr) {
            factory6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                 __uuidof(IDXGIAdapter1),
                                                 reinterpret_cast<void**>(&adapter));
            factory6->Release();
        }
        if (adapter == nullptr) factory->EnumAdapters1(0, &adapter);
        if (adapter != nullptr) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                inputs.vendor_id = desc.VendorId;
                inputs.device_id = desc.DeviceId;
            }
            adapter->Release();
        }
        factory->Release();
    }
    return Publish(HostDeviceFactsFromEnvironment(inputs));
}

#else  // !_WIN32

HostDeviceFacts ResolveHostDeviceFactsForDevice(void* /*d3d12_device*/) {
    // No DXGI and no D3D12 off Windows: the facts stay as they stand.
    return ActiveHostDeviceFacts();
}

HostDeviceFacts ResolveHostDeviceFactsForWarmup() {
    if (HostDeviceFactsResolved()) return ActiveHostDeviceFacts();
    HostDeviceInputs inputs{};
    return Publish(HostDeviceFactsFromEnvironment(inputs));
}

#endif  // _WIN32

}  // namespace blackwall::gpu
