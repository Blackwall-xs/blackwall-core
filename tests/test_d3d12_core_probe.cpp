// F3 - the host's D3D12 runtime, probed instead of assumed.
//
// What is checked here:
//  * the names the D3D12 feature values are spelled as;
//  * every requirement a host can miss is reported, with the required value and
//    the value found, and a host that meets them all reports none;
//  * the formatted block says where the runtime came from and what was missing;
//  * a live WARP device answers the five capability queries (the mesh shader
//    tier of stage F66 is the fifth), the probe names the
//    D3D12Core.dll that is loaded and its file version, and the last probe the
//    process made is the one the backend recorded when it created its device.
#include "skip_report.h"
#include "sx_check.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <d3d12.h>
#endif

#include "blackwall/gpu/d3d12_backend.h"
#include "blackwall/gpu/d3d12_core_probe.h"

namespace {

using namespace blackwall;

// Set when the host offers no GPU upload heap, so the device half is recorded
// as a skipped part through the CTest skip contract.
bool g_gpu_upload_skipped = false;

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

bool AnyContains(const std::vector<std::string>& lines, const std::string& needle) {
    return std::any_of(lines.begin(), lines.end(),
                       [&](const std::string& line) { return Contains(line, needle); });
}

D3D12CoreCapabilities GoodHost() {
    D3D12CoreCapabilities caps;
    caps.device_queried = true;
    caps.highest_shader_model = 0x66;
    caps.resource_binding_tier = 3;
    caps.raytracing_tier = 11;
    caps.wave_lane_min = 32;
    caps.wave_lane_max = 64;
    return caps;
}

void TestNames() {
    SX_REQUIRE(ShaderModelName(0x66) == "6.6");
    SX_REQUIRE(ShaderModelName(0x65) == "6.5");
    SX_REQUIRE(ShaderModelName(0x51) == "5.1");
    SX_REQUIRE(ShaderModelName(0) == "unknown");
    SX_REQUIRE(ResourceBindingTierName(1) == "tier 1");
    SX_REQUIRE(ResourceBindingTierName(3) == "tier 3");
    SX_REQUIRE(Contains(ResourceBindingTierName(9), "unknown (9)"));
    SX_REQUIRE(RaytracingTierName(10) == "1.0");
    SX_REQUIRE(RaytracingTierName(11) == "1.1");
    SX_REQUIRE(Contains(RaytracingTierName(7), "unknown (7)"));
}

void TestMissingRequirements() {
    // A host that has everything is missing nothing.
    SX_REQUIRE(MissingD3D12Capabilities(GoodHost()).empty());

    // Each requirement is reported on its own, naming both values.
    D3D12CoreCapabilities shader = GoodHost();
    shader.highest_shader_model = 0x65;
    std::vector<std::string> missing = MissingD3D12Capabilities(shader);
    SX_REQUIRE(missing.size() == 1);
    SX_REQUIRE(Contains(missing.front(), "6.6"));
    SX_REQUIRE(Contains(missing.front(), "6.5"));

    D3D12CoreCapabilities binding = GoodHost();
    binding.resource_binding_tier = 2;
    missing = MissingD3D12Capabilities(binding);
    SX_REQUIRE(missing.size() == 1);
    SX_REQUIRE(Contains(missing.front(), "tier 3"));
    SX_REQUIRE(Contains(missing.front(), "tier 2"));

    D3D12CoreCapabilities raytracing = GoodHost();
    raytracing.raytracing_tier = 10;
    missing = MissingD3D12Capabilities(raytracing);
    SX_REQUIRE(missing.size() == 1);
    SX_REQUIRE(Contains(missing.front(), "DXR 1.1"));
    SX_REQUIRE(Contains(missing.front(), "1.0"));

    D3D12CoreCapabilities wave = GoodHost();
    wave.wave_lane_min = 16;
    wave.wave_lane_max = 16;
    missing = MissingD3D12Capabilities(wave);
    SX_REQUIRE(missing.size() == 1);
    SX_REQUIRE(Contains(missing.front(), "32"));

    // Several misses are all named, one line each.
    D3D12CoreCapabilities none = GoodHost();
    none.highest_shader_model = 0x60;
    none.resource_binding_tier = 1;
    none.raytracing_tier = 0;
    missing = MissingD3D12Capabilities(none);
    SX_REQUIRE(missing.size() == 3);

    // A probe with no device has not checked anything and says so.
    D3D12CoreCapabilities unprobed;
    missing = MissingD3D12Capabilities(unprobed);
    SX_REQUIRE(missing.size() == 1);
    SX_REQUIRE(Contains(missing.front(), "no D3D12 device"));

    // An Agility SDK runtime is optional unless the run asks for one.
    D3D12CoreCapabilities inbox = GoodHost();
    SX_REQUIRE(MissingD3D12Capabilities(inbox).empty());
    D3D12CoreRequirements require_sdk;
    require_sdk.require_agility_announcement = true;
    missing = MissingD3D12Capabilities(inbox, require_sdk);
    SX_REQUIRE(missing.size() == 1);
    SX_REQUIRE(Contains(missing.front(), "D3D12SDKVersion"));
}

void TestReport() {
    D3D12CoreCapabilities caps = GoodHost();
    caps.core_path = "C:\\Windows\\System32\\D3D12Core.dll";
    caps.core_version = "10.0.22621.1";
    caps.version_major = 10;
    caps.version_minor = 0;
    caps.version_build = 22621;
    caps.version_revision = 1;
    std::string report = FormatD3D12CoreReport(caps);
    SX_REQUIRE(Contains(report, "D3D12Core.dll"));
    SX_REQUIRE(Contains(report, "10.0.22621.1"));
    SX_REQUIRE(Contains(report, "Shader Model 6.6"));
    SX_REQUIRE(Contains(report, "tier 3"));
    SX_REQUIRE(Contains(report, "DXR 1.1"));
    SX_REQUIRE(Contains(report, "32..64"));
    SX_REQUIRE(Contains(report, "not announced"));
    SX_REQUIRE(Contains(report, "all present"));

    D3D12CoreCapabilities misses = caps;
    misses.highest_shader_model = 0x65;
    report = FormatD3D12CoreReport(misses);
    SX_REQUIRE(Contains(report, "Required capabilities missing"));
    SX_REQUIRE(Contains(report, "6.6"));

    // F63: the GPU upload heap line follows the probe's own answer, and a run
    // that asked no device prints neither answer.
    D3D12CoreCapabilities rebar = caps;
    rebar.gpu_upload_heap_probed = true;
    rebar.gpu_upload_heap_supported = true;
    report = FormatD3D12CoreReport(rebar);
    SX_REQUIRE(Contains(report, "GPU upload heap (ReBAR): supported (D3D12_OPTIONS16)"));

    D3D12CoreCapabilities no_rebar = caps;
    no_rebar.gpu_upload_heap_probed = true;
    no_rebar.gpu_upload_heap_supported = false;
    report = FormatD3D12CoreReport(no_rebar);
    SX_REQUIRE(Contains(report, "GPU upload heap (ReBAR): not supported (D3D12_OPTIONS16 says no)"));

    D3D12CoreCapabilities unanswered = caps;
    report = FormatD3D12CoreReport(unanswered);
    // A device that was asked and answered nothing (a runtime without the
    // OPTIONS16 query) reports the same answer a "no" does: the staging path.
    // Only a run with no device at all prints neither line.
    SX_REQUIRE(Contains(report,
                        "GPU upload heap (ReBAR): not supported (the runtime answers no "
                        "D3D12_OPTIONS16)"));
    D3D12CoreCapabilities no_device;
    report = FormatD3D12CoreReport(no_device);
    SX_REQUIRE(!Contains(report, "GPU upload heap"));

    D3D12CoreCapabilities unloaded;
    report = FormatD3D12CoreReport(unloaded);
    SX_REQUIRE(Contains(report, "not loaded"));
    SX_REQUIRE(Contains(report, "not queried"));
    SX_REQUIRE(Contains(report, "no D3D12 device"));
}

void TestLiveProbe() {
    // The module half needs no device. This test process has not created one
    // yet, so nothing is loaded; the announcement is whatever the build made.
    D3D12CoreCapabilities before;
    SX_REQUIRE(ProbeD3D12Core(before).ok());
    SX_REQUIRE(before.core_path.empty());
    SX_REQUIRE(before.agility.announced == (before.agility.sdk_version > 0));
    if (before.agility.announced) {
        SX_REQUIRE(!before.agility.sdk_path.empty());
    }
    SX_REQUIRE(!before.device_queried);

    // A real device answers the five queries. WARP is what CI has, and the
    // assertions are the ones that hold for any conformant device rather than
    // for one adapter.
    D3D12Backend backend;
    const Status initialized = backend.Initialize(true, false);
    SX_REQUIRE(initialized.ok());
    SX_REQUIRE(backend.NativeDevice() != nullptr);

    const D3D12CoreCapabilities& last = LastProbedD3D12Capabilities();
    SX_REQUIRE(HasProbedD3D12Capabilities());
    SX_REQUIRE(last.device_queried);
    SX_REQUIRE(last.highest_shader_model >= 0x60);
    SX_REQUIRE(last.resource_binding_tier >= 1);
    SX_REQUIRE(last.wave_lane_min >= 1);
    SX_REQUIRE(last.wave_lane_max >= last.wave_lane_min);
    // Stage F66: the mesh tier is one of the answers a conformant runtime
    // gives when it knows the query. The tier itself is adapter-dependent, so
    // only that the answer arrived is required; the value is printed for the
    // run's own report.
    SX_REQUIRE(last.mesh_shader_probed);
    std::printf("mesh shader tier: %s (%u)\n",
                blackwall::MeshShaderTierName(last.mesh_shader_tier).c_str(),
                last.mesh_shader_tier);
    SX_REQUIRE(!last.core_path.empty());
    SX_REQUIRE(last.core_path.size() >= 12);
    // The module the D3D12 loader resolved is named as the runtime, whatever
    // case the file system reports.
    std::string lowered = last.core_path;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    SX_REQUIRE(Contains(lowered, "d3d12core.dll"));
    SX_REQUIRE(!last.core_version.empty());

    // The same answers come from a probe taken directly from the device.
    D3D12CoreCapabilities direct;
    SX_REQUIRE(ProbeD3D12Capabilities(backend.NativeDevice(), direct).ok());
    SX_REQUIRE(direct.highest_shader_model == last.highest_shader_model);
    SX_REQUIRE(direct.resource_binding_tier == last.resource_binding_tier);
    SX_REQUIRE(direct.raytracing_tier == last.raytracing_tier);
    SX_REQUIRE(direct.wave_lane_min == last.wave_lane_min);
    SX_REQUIRE(direct.core_path == last.core_path);

    // F63: a device answers the GPU upload heap question or refuses it, and
    // either way the probe says which of the two happened. The answer itself is
    // the host's, not the runner's: a WARP device and a driver without
    // Resizable BAR both answer no, and that is the finding, not a failure.
    SX_REQUIRE(last.gpu_upload_heap_probed == direct.gpu_upload_heap_probed);
    SX_REQUIRE(last.gpu_upload_heap_supported == direct.gpu_upload_heap_supported);
    if (last.gpu_upload_heap_probed) {
        std::string report = FormatD3D12CoreReport(last);
        SX_REQUIRE(Contains(report, "GPU upload heap (ReBAR): "));
        SX_REQUIRE(Contains(report, last.gpu_upload_heap_supported ? "supported"
                                                                   : "not supported"));
    }

    // The adapter info the backend publishes carries the same answers.
    const D3D12AdapterInfo& info = backend.AdapterInfo();
    SX_REQUIRE(info.shader_model == last.highest_shader_model);
    SX_REQUIRE(info.resource_binding_tier == last.resource_binding_tier);
    SX_REQUIRE(info.wave_lane_min == last.wave_lane_min);

    // A device the probe cannot ask is refused, and the last good probe stands.
    D3D12CoreCapabilities refused;
    const Status no_device = ProbeD3D12Capabilities(nullptr, refused);
    SX_REQUIRE(!no_device.ok());
    SX_REQUIRE(LastProbedD3D12Capabilities().device_queried);
}

void TestFallbackBehavior() {
    // Test that ProbeD3D12Core falls back gracefully when no colocated DLL exists.
    D3D12CoreCapabilities caps;
    SX_REQUIRE(ProbeD3D12Core(caps).ok());
    // Without colocated DLL and without loaded module, core_path should be empty.
    // The announcement should reflect the build configuration.
    SX_REQUIRE(caps.agility.announced == (caps.agility.sdk_version > 0));
}

void TestCapabilityReporting() {
    // Test that the formatted report includes feature tier information.
    D3D12CoreCapabilities caps = GoodHost();
    caps.core_path = "C:\\Windows\\System32\\D3D12Core.dll";
    caps.core_version = "6.2.22621.5415";
    caps.version_major = 6;
    caps.version_minor = 2;
    caps.version_build = 22621;
    caps.version_revision = 5415;
    caps.agility.announced = true;
    caps.agility.sdk_version = 614;
    caps.agility.sdk_path = ".\\D3D12\\";
    std::string report = FormatD3D12CoreReport(caps);
    SX_REQUIRE(Contains(report, "D3D12Core.dll"));
    SX_REQUIRE(Contains(report, "6.2.22621.5415"));
    SX_REQUIRE(Contains(report, "Agility SDK: announced version 614"));
    SX_REQUIRE(Contains(report, "Agility SDK feature tier: 1.614+"));
    SX_REQUIRE(Contains(report, "ID3D12Device15"));
    SX_REQUIRE(Contains(report, "Enhanced Barriers"));
    SX_REQUIRE(Contains(report, "D3D12_OPTIONS22"));

    // Test inbox runtime report
    D3D12CoreCapabilities inbox = GoodHost();
    inbox.core_path = "C:\\Windows\\System32\\D3D12Core.dll";
    inbox.core_version = "10.0.22621.1";
    inbox.agility.announced = false;
    report = FormatD3D12CoreReport(inbox);
    SX_REQUIRE(Contains(report, "Agility SDK: not announced"));
    SX_REQUIRE(Contains(report, "inbox runtime"));
    SX_REQUIRE(Contains(report, "no ID3D12Device15"));
}

void TestGpuUploadAllocation() {
    // The backing is a host feature, not a requirement of a run: a device that
    // answers no, or a runtime that predates the question, is the fallback path
    // this stage keeps working, so the allocation is driven only where the
    // probe said yes. Everything below is skipped on such a host, which is what
    // CI without Resizable BAR gets.
    D3D12Backend backend;
    SX_REQUIRE(backend.Initialize(true, false).ok());
    SX_REQUIRE(backend.NativeDevice() != nullptr);
    D3D12CoreCapabilities caps;
    SX_REQUIRE(ProbeD3D12Capabilities(backend.NativeDevice(), caps).ok());
    if (!caps.gpu_upload_heap_probed || !caps.gpu_upload_heap_supported) {
        blackwall::test::ReportSkippedPart("test_d3d12_core_probe", "gpu-upload-heap",
                                           "gpu upload heap unsupported on this host");
        g_gpu_upload_skipped = true;
        return;
    }

    // A buffer on the GPU upload heap is made, mapped, written and read back
    // through the same mapping, which is the whole of the zero-copy path: the
    // CPU's bytes are the GPU's bytes, with no staging resource between them.
    ID3D12Device* device = static_cast<ID3D12Device*>(backend.NativeDevice());
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 256;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* res = nullptr;
    SX_REQUIRE(SUCCEEDED(device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(&res))));
    SX_REQUIRE(res != nullptr);

    static constexpr uint8_t kPattern[32] = {
        0xF6, 0x3C, 0x0F, 0xF3, 0x6C, 0xC3, 0x36, 0x63, 0x99, 0x66, 0xA5, 0x5A,
        0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
        0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
    const D3D12_RANGE no_read{0, 0};
    void* mapped = nullptr;
    SX_REQUIRE(SUCCEEDED(res->Map(0, &no_read, &mapped)));
    SX_REQUIRE(mapped != nullptr);
    std::memcpy(mapped, kPattern, sizeof(kPattern));
    std::memcpy(static_cast<uint8_t*>(mapped) + 128, kPattern, sizeof(kPattern));
    const D3D12_RANGE written{0, 160};
    res->Unmap(0, &written);

    // The read comes back through a fresh map, which is what a flush that
    // writes and a shader that reads see: one memory, both sides.
    void* reread = nullptr;
    SX_REQUIRE(SUCCEEDED(res->Map(0, nullptr, &reread)));
    SX_REQUIRE(reread != nullptr);
    SX_REQUIRE(std::memcmp(reread, kPattern, sizeof(kPattern)) == 0);
    SX_REQUIRE(std::memcmp(static_cast<const uint8_t*>(reread) + 128, kPattern,
                           sizeof(kPattern)) == 0);
    const D3D12_RANGE no_write{0, 0};
    res->Unmap(0, &no_write);
    res->Release();

    // A resource the GPU upload heap cannot serve is refused, which is the
    // validation the shim's own fallback rides on: the caller retries on the
    // DEFAULT heap and the run carries on.
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    ID3D12Resource* refused = nullptr;
    const HRESULT refused_hr = device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(&refused));
    SX_REQUIRE(FAILED(refused_hr));
    SX_REQUIRE(refused == nullptr);
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
}

}  // namespace

int main() {
    TestNames();
    TestMissingRequirements();
    TestReport();
    TestLiveProbe();
    TestFallbackBehavior();
    TestCapabilityReporting();
#if defined(_WIN32)
    TestGpuUploadAllocation();
#endif
    if (g_gpu_upload_skipped) {
        blackwall::test::ReportSkipSummary("test_d3d12_core_probe", 6u, 1u);
    }
    std::printf("test_d3d12_core_probe: ok\n");
    return 0;
}