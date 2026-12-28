// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #635: the written slot map of the d3d12_xs device and graphics
// command-list proxy vtables. Issue #844 extends the same map to the DMA
// command-list table, the IDXGI device proxy and the pipeline-library proxy.
// Device-free: no host device is created here.
//
// The map header lists every slot of both tables, either wired to a named
// method or in an explicit probe range. This test proves three things:
//
//  * the map is complete and agrees with the map the shim exports, including
//    the exact slot counts and the wired and probe totals;
//  * the shipped tables route each slot according to the map: probe entries
//    land on the counted probe handler template, wired entries do not, and no
//    wired handler is the probe handler of any slot;
//  * the newly filled slots answer through their proxy dispatch before any
//    host object exists: called with a null self the private-data trio and the
//    shared-handle trio refuse with E_INVALIDARG instead of the probe's
//    E_NOTIMPL, and no counted probe is recorded for them. A slot the map marks
//    as a probe still answers E_NOTIMPL and is counted, so the counted probes
//    that are intentional stay in place.

#if defined(_MSC_VER)
// The shared ABI header carries anonymous structs and unions, which MSVC /W4
// reports as C4201; the test turns the warning off for that include only.
#pragma warning(push)
#pragma warning(disable : 4201)
#endif
#include "blackwall/gpu/d3d12_xs_abi.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#include "blackwall/gpu/d3d12_xs_vtable_map.h"
#include "blackwall/runtime/boot_report.h"
#include "blackwall/runtime/run_evidence.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#define SX_CHECK(cond)                                                                  \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::cerr << "[test_d3d12x_vtable_slot_map] FAILED: " #cond " at line "     \
                      << __LINE__ << "\n";                                              \
            return 1;                                                                   \
        }                                                                               \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                               \
    do {                                                                                \
        const auto _a = (a);                                                            \
        const auto _b = (b);                                                            \
        if (!(_a == _b)) {                                                              \
            std::cerr << "[test_d3d12x_vtable_slot_map] FAILED: " #a " == " #b          \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__         \
                      << "\n";                                                          \
            return 1;                                                                   \
        }                                                                               \
    } while (0)

namespace {

using namespace blackwall::gpu::d3d12x;

constexpr intptr_t kInvalidArg = static_cast<intptr_t>(static_cast<int32_t>(0x80070057u));
constexpr intptr_t kNotImplemented = static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));

// A virtual dispatched through the map's own type to prove the routing of the
// slots this issue filled, with the host object absent.
using SlotFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
using CreateSharedHandleFn =
    intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);

struct MapCounts {
    uint32_t wired = 0;
    uint32_t probe = 0;
};

int CheckTableMap(uint32_t interface_kind, const VtableSlotInfo* header_map, size_t header_count,
                  const char* who, MapCounts* out_counts) {
    uint32_t exported_count = 0;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotMap(interface_kind, nullptr, 0, &exported_count), 0);
    SX_CHECK_EQ(static_cast<size_t>(exported_count), header_count);

    std::vector<D3D12XBOX_VTABLE_SLOT_MAP_ENTRY> entries(exported_count);
    uint32_t filled_count = 0;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotMap(interface_kind, entries.data(), exported_count,
                                          &filled_count),
                0);
    SX_CHECK_EQ(filled_count, exported_count);

    // A capacity smaller than the table is honoured and still reports the whole
    // count, the way the telemetry query does.
    std::vector<D3D12XBOX_VTABLE_SLOT_MAP_ENTRY> partial(3);
    uint32_t partial_count = 0;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotMap(interface_kind, partial.data(), 3, &partial_count), 0);
    SX_CHECK_EQ(partial_count, exported_count);
    for (uint32_t i = 0; i < 3; ++i) {
        SX_CHECK_EQ(partial[i].Slot, entries[i].Slot);
        SX_CHECK(std::strcmp(partial[i].Name, entries[i].Name) == 0);
    }

    MapCounts counts;
    std::vector<void*> probe_handlers;
    std::vector<void*> wired_handlers;
    for (uint32_t slot = 0; slot < exported_count; ++slot) {
        const D3D12XBOX_VTABLE_SLOT_MAP_ENTRY& entry = entries[slot];
        SX_CHECK_EQ(entry.Slot, slot);
        SX_CHECK(entry.Name[0] != '\0');
        // The DLL's map is the header's map.
        SX_CHECK_EQ(entry.Slot, static_cast<uint32_t>(header_map[slot].slot));
        SX_CHECK_EQ(std::string(entry.Name), std::string(header_map[slot].Name()));
        const uint32_t expected_state = header_map[slot].probe
                                            ? D3D12XBOX_VTABLE_SLOT_STATE_PROBE
                                            : D3D12XBOX_VTABLE_SLOT_STATE_WIRED;
        SX_CHECK_EQ(entry.State, expected_state);
        if (entry.State == D3D12XBOX_VTABLE_SLOT_STATE_PROBE) {
            counts.probe += 1;
            // Issue #1202: every probe slot resolves to the mechanical
            // descriptor of its table position, which the DLL exports too.
            const VtableProbeDescriptor expected =
                MakeVtableProbeDescriptor(interface_kind, slot);
            SX_CHECK(entry.Name[0] != '\0');
            SX_CHECK(std::strcmp(entry.Name, expected.c_str()) == 0);
            SX_CHECK(header_map[slot].Name() != nullptr);
            SX_CHECK(std::strcmp(header_map[slot].Name(), expected.c_str()) == 0);
        } else {
            SX_CHECK_EQ(entry.State, D3D12XBOX_VTABLE_SLOT_STATE_WIRED);
            counts.wired += 1;
            SX_CHECK(std::strcmp(entry.Name, "probe") != 0);
        }

        void* handler = nullptr;
        SX_CHECK_EQ(D3D12XboxGetVtableSlotHandler(interface_kind, slot, &handler), 0);
        SX_CHECK(handler != nullptr);
        if (entry.State == D3D12XBOX_VTABLE_SLOT_STATE_PROBE) {
            probe_handlers.push_back(handler);
        } else {
            wired_handlers.push_back(handler);
        }
    }
    // Slot routing: a wired slot never lands on a handler that any probe slot
    // uses, so no named slot is silently answered by the probe stub.
    for (size_t i = 0; i < wired_handlers.size(); ++i) {
        for (size_t j = 0; j < probe_handlers.size(); ++j) {
            SX_CHECK(wired_handlers[i] != probe_handlers[j]);
        }
    }
    // A slot past the end and a null out pointer are dispatched as errors, not
    // read past the table.
    void* handler = nullptr;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotHandler(interface_kind, exported_count, &handler), -1);
    SX_CHECK(handler == nullptr);
    SX_CHECK_EQ(D3D12XboxGetVtableSlotHandler(interface_kind, 0, nullptr), -1);

    std::cout << "[test_d3d12x_vtable_slot_map] " << who << ": " << exported_count
              << " slots, " << counts.wired << " wired, " << counts.probe << " probes\n";
    if (out_counts) *out_counts = counts;
    return 0;
}

int CheckFilledSlotsThroughDispatch(uint32_t interface_kind, const char* who) {
    // The private-data trio: called with a null self the proxy refuses with
    // E_INVALIDARG because the host object is absent, which only a wired
    // private-data handler does. The counted probe would answer E_NOTIMPL.
    for (uint32_t slot = 3; slot <= 5; ++slot) {
        void* handler = nullptr;
        SX_CHECK_EQ(D3D12XboxGetVtableSlotHandler(interface_kind, slot, &handler), 0);
        SX_CHECK(handler != nullptr);
        const intptr_t hr = reinterpret_cast<SlotFn>(handler)(nullptr, 0, 0, 0);
        SX_CHECK_EQ(hr, kInvalidArg);
    }
    // The device's shared-handle trio is wired at the host-order positions 31
    // to 33. Slot 31 takes five arguments after self, so it is dispatched
    // through its own full signature; slots 32 and 33 take three.
    if (interface_kind == D3D12XBOX_VTABLE_INTERFACE_DEVICE) {
        void* create_handler = nullptr;
        SX_CHECK_EQ(D3D12XboxGetVtableSlotHandler(interface_kind, 31, &create_handler), 0);
        SX_CHECK(create_handler != nullptr);
        const intptr_t create_hr = reinterpret_cast<CreateSharedHandleFn>(create_handler)(
            nullptr, 0, 0, 0, 0, 0);
        SX_CHECK_EQ(create_hr, kInvalidArg);
        for (uint32_t slot = 32; slot <= 33; ++slot) {
            void* handler = nullptr;
            SX_CHECK_EQ(D3D12XboxGetVtableSlotHandler(interface_kind, slot, &handler), 0);
            SX_CHECK(handler != nullptr);
            const intptr_t hr = reinterpret_cast<SlotFn>(handler)(nullptr, 0, 0, 0);
            SX_CHECK_EQ(hr, kInvalidArg);
        }
    }
    (void)who;
    return 0;
}

int CheckProbesStayedCounted() {
    SX_CHECK_EQ(D3D12XboxResetVtableSlotTelemetry(), 0);

    // Every slot this issue filled answers as wired with a null self and none
    // of them is counted as a probe.
    if (CheckFilledSlotsThroughDispatch(D3D12XBOX_VTABLE_INTERFACE_DEVICE, "device") != 0) return 1;
    if (CheckFilledSlotsThroughDispatch(D3D12XBOX_VTABLE_INTERFACE_GRAPHICS_COMMAND_LIST,
                                        "command list") != 0) {
        return 1;
    }
    if (CheckFilledSlotsThroughDispatch(D3D12XBOX_VTABLE_INTERFACE_DMA_COMMAND_LIST,
                                        "DMA command list") != 0) {
        return 1;
    }
    if (CheckFilledSlotsThroughDispatch(D3D12XBOX_VTABLE_INTERFACE_DXGI_DEVICE, "DXGI device") !=
        0) {
        return 1;
    }
    if (CheckFilledSlotsThroughDispatch(D3D12XBOX_VTABLE_INTERFACE_PIPELINE_LIBRARY,
                                        "pipeline library") != 0) {
        return 1;
    }
    uint32_t probes = 0;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotTelemetry(nullptr, 0, &probes), 0);
    SX_CHECK_EQ(probes, uint32_t{0});

    // An intentional probe slot still answers E_NOTIMPL and is counted with its
    // slot and interface. Device slot 46 is one the map marks as a probe; the
    // DMA table's slot 7 and the DXGI device's slot 8 are the same, each under
    // its own interface kind.
    void* probe_handler = nullptr;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotHandler(D3D12XBOX_VTABLE_INTERFACE_DEVICE, 46,
                                              &probe_handler),
                0);
    SX_CHECK(probe_handler != nullptr);
    SX_CHECK_EQ(reinterpret_cast<SlotFn>(probe_handler)(nullptr, 0, 0, 0), kNotImplemented);
    void* dma_probe_handler = nullptr;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotHandler(D3D12XBOX_VTABLE_INTERFACE_DMA_COMMAND_LIST, 7,
                                              &dma_probe_handler),
                0);
    SX_CHECK(dma_probe_handler != nullptr);
    SX_CHECK_EQ(reinterpret_cast<SlotFn>(dma_probe_handler)(nullptr, 0, 0, 0), kNotImplemented);
    void* dxgi_probe_handler = nullptr;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotHandler(D3D12XBOX_VTABLE_INTERFACE_DXGI_DEVICE, 8,
                                              &dxgi_probe_handler),
                0);
    SX_CHECK(dxgi_probe_handler != nullptr);
    SX_CHECK_EQ(reinterpret_cast<SlotFn>(dxgi_probe_handler)(nullptr, 0, 0, 0), kNotImplemented);

    D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY entries[8] = {};
    uint32_t count = 0;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotTelemetry(entries, 8, &count), 0);
    SX_CHECK_EQ(count, uint32_t{3});
    // The telemetry lists the probes in interface kind order: device, DMA
    // command list, DXGI device.
    SX_CHECK_EQ(entries[0].InterfaceKind, uint32_t{D3D12XBOX_VTABLE_INTERFACE_DEVICE});
    SX_CHECK_EQ(entries[0].Slot, uint32_t{46});
    SX_CHECK_EQ(entries[0].CallCount, uint64_t{1});
    SX_CHECK_EQ(entries[1].InterfaceKind,
                uint32_t{D3D12XBOX_VTABLE_INTERFACE_DMA_COMMAND_LIST});
    SX_CHECK_EQ(entries[1].Slot, uint32_t{7});
    SX_CHECK_EQ(entries[1].CallCount, uint64_t{1});
    SX_CHECK_EQ(entries[2].InterfaceKind, uint32_t{D3D12XBOX_VTABLE_INTERFACE_DXGI_DEVICE});
    SX_CHECK_EQ(entries[2].Slot, uint32_t{8});
    SX_CHECK_EQ(entries[2].CallCount, uint64_t{1});
    SX_CHECK_EQ(D3D12XboxResetVtableSlotTelemetry(), 0);
    return 0;
}

}  // namespace

// Issue #1202: one probe driven through the synthetic table reaches the run
// evidence and the boot report as a bounded top-N entry with its count, and a
// run that called no probe carries neither member.
int CheckProbeSlotsInEvidence() {
    SX_CHECK_EQ(D3D12XboxResetVtableSlotTelemetry(), 0);
    // No probe called yet: neither the boot report nor the record names one.
    {
        blackwall::runtime::BootReport report;
        report.runner_version = "test";
        report.exit_class = blackwall::runtime::BootExitClass::Clean;
        const std::string json = blackwall::runtime::FormatBootReportJson(report);
        SX_CHECK(json.find("probe_slots") == std::string::npos);
    }
    {
        blackwall::RunEvidenceAccumulator accumulator;
        const std::string json = accumulator.RecordJson();
        SX_CHECK(json.find("probe_slots") == std::string::npos);
    }

    // Drive device probe slot 46 twice and command-list probe slot 88 once.
    void* device_probe = nullptr;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotHandler(D3D12XBOX_VTABLE_INTERFACE_DEVICE, 46,
                                              &device_probe),
                0);
    SX_CHECK(device_probe != nullptr);
    SX_CHECK_EQ(reinterpret_cast<SlotFn>(device_probe)(nullptr, 0, 0, 0), kNotImplemented);
    SX_CHECK_EQ(reinterpret_cast<SlotFn>(device_probe)(nullptr, 0, 0, 0), kNotImplemented);
    void* list_probe = nullptr;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotHandler(
                    D3D12XBOX_VTABLE_INTERFACE_GRAPHICS_COMMAND_LIST, 88, &list_probe),
                0);
    SX_CHECK(list_probe != nullptr);
    SX_CHECK_EQ(reinterpret_cast<SlotFn>(list_probe)(nullptr, 0, 0, 0), kNotImplemented);

    // The boot report carries the top-N list, ordered by call count.
    {
        blackwall::runtime::BootReport report;
        report.runner_version = "test";
        report.exit_class = blackwall::runtime::BootExitClass::Clean;
        const std::string json = blackwall::runtime::FormatBootReportJson(report);
        SX_CHECK(json.find("\"probe_slots\"") != std::string::npos);
        SX_CHECK(json.find("device.probe[46]") != std::string::npos);
        SX_CHECK(json.find("command_list.probe[88]") != std::string::npos);
        SX_CHECK(json.find("\"calls\": 2") != std::string::npos);
        SX_CHECK(json.find("\"calls\": 1") != std::string::npos);
        SX_CHECK(json.find("device.probe[46]") < json.find("command_list.probe[88]"));
        blackwall::runtime::BootReport parsed;
        std::string error;
        SX_CHECK(blackwall::runtime::ParseBootReportJson(json, &parsed, &error));
        SX_CHECK_EQ(parsed.probe_slots.size(), size_t{2});
        SX_CHECK(parsed.probe_slots[0].descriptor == "device.probe[46]");
        SX_CHECK_EQ(parsed.probe_slots[0].calls, uint64_t{2});
        SX_CHECK(parsed.probe_slots[1].descriptor == "command_list.probe[88]");
        SX_CHECK_EQ(parsed.probe_slots[1].calls, uint64_t{1});
    }

    // The live run evidence record carries the same list with its counts.
    {
        blackwall::RunEvidenceAccumulator accumulator;
        const std::string json = accumulator.RecordJson();
        SX_CHECK(json.find("\"probe_slots\"") != std::string::npos);
        SX_CHECK(json.find("{\"descriptor\":\"device.probe[46]\",\"calls\":2}") !=
                 std::string::npos);
        SX_CHECK(json.find("{\"descriptor\":\"command_list.probe[88]\",\"calls\":1}") !=
                 std::string::npos);
    }

    // The bounded top-N list drops zero counts, orders by count descending and
    // keeps at most kVtableProbeSlotTopN entries.
    {
        std::vector<VtableProbeCount> counts;
        counts.push_back({kVtableInterfaceDevice, 46, 0});
        for (uint32_t index = 0; index < 12; ++index) {
            counts.push_back({kVtableInterfaceCommandList, 90 + index,
                              static_cast<uint64_t>(index + 1)});
        }
        const std::vector<VtableProbeSlotHit> top = BuildVtableProbeSlotTopN(counts);
        SX_CHECK_EQ(top.size(), kVtableProbeSlotTopN);
        SX_CHECK_EQ(top[0].calls, uint64_t{12});
        SX_CHECK(top[0].descriptor == "command_list.probe[101]");
        SX_CHECK_EQ(top[top.size() - 1].calls, uint64_t{5});
    }

    SX_CHECK_EQ(D3D12XboxResetVtableSlotTelemetry(), 0);
    return 0;
}

int main() {
    // The header's own map is complete before the DLL is asked anything.
    static_assert(kDeviceVtableSlotMap.size() == kDeviceVtableSlotCount);
    static_assert(kCmdListVtableSlotMap.size() == kCmdListVtableSlotCount);
    static_assert(kDmaCmdListVtableSlotMap.size() == kDmaCmdListVtableSlotCount);
    static_assert(kDxgiDeviceVtableSlotMap.size() == kDxgiDeviceVtableSlotCount);
    static_assert(kPipelineLibraryVtableSlotMap.size() == kPipelineLibraryVtableSlotCount);
    // Issue #1202: every slot, probe or wired, resolves to a non-empty name;
    // a probe slot resolves to the mechanical descriptor of its table position.
    for (size_t i = 0; i < kDeviceVtableSlotMap.size(); ++i) {
        SX_CHECK_EQ(kDeviceVtableSlotMap[i].slot, static_cast<uint16_t>(i));
        SX_CHECK(kDeviceVtableSlotMap[i].Name() != nullptr);
        SX_CHECK(kDeviceVtableSlotMap[i].Name()[0] != '\0');
        if (kDeviceVtableSlotMap[i].probe) {
            SX_CHECK(std::strcmp(kDeviceVtableSlotMap[i].Name(),
                                 MakeVtableProbeDescriptor(kVtableInterfaceDevice,
                                                           static_cast<uint32_t>(i))
                                     .c_str()) == 0);
        }
    }
    for (size_t i = 0; i < kCmdListVtableSlotMap.size(); ++i) {
        SX_CHECK_EQ(kCmdListVtableSlotMap[i].slot, static_cast<uint16_t>(i));
        SX_CHECK(kCmdListVtableSlotMap[i].Name() != nullptr);
        SX_CHECK(kCmdListVtableSlotMap[i].Name()[0] != '\0');
        if (kCmdListVtableSlotMap[i].probe) {
            SX_CHECK(std::strcmp(kCmdListVtableSlotMap[i].Name(),
                                 MakeVtableProbeDescriptor(kVtableInterfaceCommandList,
                                                           static_cast<uint32_t>(i))
                                     .c_str()) == 0);
        }
    }
    for (size_t i = 0; i < kDmaCmdListVtableSlotMap.size(); ++i) {
        SX_CHECK_EQ(kDmaCmdListVtableSlotMap[i].slot, static_cast<uint16_t>(i));
        SX_CHECK(kDmaCmdListVtableSlotMap[i].Name() != nullptr);
        SX_CHECK(kDmaCmdListVtableSlotMap[i].Name()[0] != '\0');
        if (kDmaCmdListVtableSlotMap[i].probe) {
            SX_CHECK(std::strcmp(kDmaCmdListVtableSlotMap[i].Name(),
                                 MakeVtableProbeDescriptor(kVtableInterfaceDmaCommandList,
                                                           static_cast<uint32_t>(i))
                                     .c_str()) == 0);
        }
    }
    for (size_t i = 0; i < kDxgiDeviceVtableSlotMap.size(); ++i) {
        SX_CHECK_EQ(kDxgiDeviceVtableSlotMap[i].slot, static_cast<uint16_t>(i));
        SX_CHECK(kDxgiDeviceVtableSlotMap[i].Name() != nullptr);
        SX_CHECK(kDxgiDeviceVtableSlotMap[i].Name()[0] != '\0');
        if (kDxgiDeviceVtableSlotMap[i].probe) {
            SX_CHECK(std::strcmp(kDxgiDeviceVtableSlotMap[i].Name(),
                                 MakeVtableProbeDescriptor(kVtableInterfaceDxgiDevice,
                                                           static_cast<uint32_t>(i))
                                     .c_str()) == 0);
        }
    }
    for (size_t i = 0; i < kPipelineLibraryVtableSlotMap.size(); ++i) {
        SX_CHECK_EQ(kPipelineLibraryVtableSlotMap[i].slot, static_cast<uint16_t>(i));
        SX_CHECK(kPipelineLibraryVtableSlotMap[i].name != nullptr);
        SX_CHECK(kPipelineLibraryVtableSlotMap[i].name[0] != '\0');
        SX_CHECK(!kPipelineLibraryVtableSlotMap[i].probe);
    }

    MapCounts device_counts;
    MapCounts list_counts;
    MapCounts dma_counts;
    MapCounts dxgi_counts;
    MapCounts library_counts;
    if (CheckTableMap(D3D12XBOX_VTABLE_INTERFACE_DEVICE, kDeviceVtableSlotMap.data(),
                      kDeviceVtableSlotMap.size(), "device", &device_counts) != 0) {
        return 1;
    }
    if (CheckTableMap(D3D12XBOX_VTABLE_INTERFACE_GRAPHICS_COMMAND_LIST,
                      kCmdListVtableSlotMap.data(), kCmdListVtableSlotMap.size(), "command list",
                      &list_counts) != 0) {
        return 1;
    }
    if (CheckTableMap(D3D12XBOX_VTABLE_INTERFACE_DMA_COMMAND_LIST,
                      kDmaCmdListVtableSlotMap.data(), kDmaCmdListVtableSlotMap.size(),
                      "DMA command list", &dma_counts) != 0) {
        return 1;
    }
    if (CheckTableMap(D3D12XBOX_VTABLE_INTERFACE_DXGI_DEVICE, kDxgiDeviceVtableSlotMap.data(),
                      kDxgiDeviceVtableSlotMap.size(), "DXGI device", &dxgi_counts) != 0) {
        return 1;
    }
    if (CheckTableMap(D3D12XBOX_VTABLE_INTERFACE_PIPELINE_LIBRARY,
                      kPipelineLibraryVtableSlotMap.data(), kPipelineLibraryVtableSlotMap.size(),
                      "pipeline library", &library_counts) != 0) {
        return 1;
    }
    // The issue's counts after the private-data and shared-handle holes were
    // filled: 136 device slots with 75 wired and 61 probes, 150 command-list
    // slots with 79 wired and 71 probes. Issue #844 adds the DMA command list
    // (96 slots: 13 wired, 83 probes), the DXGI device (24: 8 wired, 16 probes)
    // and the pipeline library (13: 13 wired, 0 probes).
    SX_CHECK_EQ(device_counts.wired, uint32_t{75});
    SX_CHECK_EQ(device_counts.probe, uint32_t{61});
    SX_CHECK_EQ(list_counts.wired, uint32_t{79});
    SX_CHECK_EQ(list_counts.probe, uint32_t{71});
    SX_CHECK_EQ(dma_counts.wired, uint32_t{13});
    SX_CHECK_EQ(dma_counts.probe, uint32_t{83});
    SX_CHECK_EQ(dxgi_counts.wired, uint32_t{8});
    SX_CHECK_EQ(dxgi_counts.probe, uint32_t{16});
    SX_CHECK_EQ(library_counts.wired, uint32_t{13});
    SX_CHECK_EQ(library_counts.probe, uint32_t{0});

    // The newly filled slots are named in both maps.
    SX_CHECK(std::strcmp(kDeviceVtableSlotMap[3].name, "GetPrivateData") == 0);
    SX_CHECK(std::strcmp(kDeviceVtableSlotMap[4].name, "SetPrivateData") == 0);
    SX_CHECK(std::strcmp(kDeviceVtableSlotMap[5].name, "SetPrivateDataInterface") == 0);
    SX_CHECK(std::strcmp(kDeviceVtableSlotMap[31].name, "CreateSharedHandle") == 0);
    SX_CHECK(std::strcmp(kDeviceVtableSlotMap[32].name, "OpenSharedHandle") == 0);
    SX_CHECK(std::strcmp(kDeviceVtableSlotMap[33].name, "OpenSharedHandleByName") == 0);
    SX_CHECK(std::strcmp(kCmdListVtableSlotMap[3].name, "GetPrivateData") == 0);
    SX_CHECK(std::strcmp(kCmdListVtableSlotMap[4].name, "SetPrivateData") == 0);
    SX_CHECK(std::strcmp(kCmdListVtableSlotMap[5].name, "SetPrivateDataInterface") == 0);

    // Issue #844: the three newly mapped tables name the private-data trio and
    // the name-setting slot where each interface declares it.
    SX_CHECK(std::strcmp(kDmaCmdListVtableSlotMap[3].name, "GetPrivateData") == 0);
    SX_CHECK(std::strcmp(kDmaCmdListVtableSlotMap[4].name, "SetPrivateData") == 0);
    SX_CHECK(std::strcmp(kDmaCmdListVtableSlotMap[5].name, "SetPrivateDataInterface") == 0);
    SX_CHECK(std::strcmp(kDmaCmdListVtableSlotMap[6].name, "SetName") == 0);
    SX_CHECK(std::strcmp(kDxgiDeviceVtableSlotMap[3].name, "SetPrivateData") == 0);
    SX_CHECK(std::strcmp(kDxgiDeviceVtableSlotMap[4].name, "SetPrivateDataInterface") == 0);
    SX_CHECK(std::strcmp(kDxgiDeviceVtableSlotMap[5].name, "GetPrivateData") == 0);
    SX_CHECK(std::strcmp(kDxgiDeviceVtableSlotMap[6].name, "GetParent") == 0);
    SX_CHECK(std::strcmp(kPipelineLibraryVtableSlotMap[3].name, "GetPrivateData") == 0);
    SX_CHECK(std::strcmp(kPipelineLibraryVtableSlotMap[4].name, "SetPrivateData") == 0);
    SX_CHECK(std::strcmp(kPipelineLibraryVtableSlotMap[5].name, "SetPrivateDataInterface") ==
             0);
    SX_CHECK(std::strcmp(kPipelineLibraryVtableSlotMap[6].name, "SetName") == 0);

    // An interface kind without a map and a null out pointer are dispatched as
    // errors.
    uint32_t count = 0;
    SX_CHECK_EQ(D3D12XboxGetVtableSlotMap(D3D12XBOX_VTABLE_INTERFACE_COMMAND_QUEUE, nullptr, 0,
                                          &count),
                -2);
    SX_CHECK_EQ(D3D12XboxGetVtableSlotMap(99, nullptr, 0, &count), -2);

    if (CheckProbesStayedCounted() != 0) return 1;
    if (CheckProbeSlotsInEvidence() != 0) return 1;

    // The shared-handle stats surface starts at zero after a reset (the
    // null-self dispatch of the shared-handle trio above counted refusals) and
    // answers a null out pointer with an error.
    SX_CHECK_EQ(D3D12XboxResetSharedHandleStats(), 0);
    D3D12XBOX_SHARED_HANDLE_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetSharedHandleStats(&stats), 0);
    SX_CHECK_EQ(stats.Created, uint32_t{0});
    SX_CHECK_EQ(stats.Opened, uint32_t{0});
    SX_CHECK_EQ(stats.NamedOpened, uint32_t{0});
    SX_CHECK_EQ(stats.Refusals, uint32_t{0});
    SX_CHECK_EQ(D3D12XboxGetSharedHandleStats(nullptr), -1);

    std::cout << "test_d3d12x_vtable_slot_map: all checks passed\n";
    return 0;
}
