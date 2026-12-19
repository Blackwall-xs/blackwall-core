// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #635: the written slot map of the d3d12_xs device and graphics
// command-list proxy vtables. Issue #844 adds the DMA command-list table, the
// IDXGI device proxy and the pipeline-library proxy to the same map.
//
// Every slot of every table is listed here, either in the wired list with the
// method name it routes to, or in the explicit probe ranges. A probe range is
// an intentional hole: the host has no method at that position, so the proxy
// answers E_NOTIMPL and counts the call in the vtable slot telemetry. The
// second table (SDK 0x20004) is the base command-list table shifted two slots
// from 59 onward; its shared prefix, the private-data trio at 3 to 5 included,
// stays at the base positions. The DMA command-list table keeps the shared
// prefix as well, in ID3D12Object order, and the pipeline-library table wires
// all 13 of its ID3D12PipelineLibrary slots.
//
// The builder below fills a map entry for each slot from the two lists. A slot
// that is in neither the wired list nor a probe range keeps an empty name and
// is rejected by D3D12XboxGetVtableSlotMap and by the live table validation in
// the shim. A slot that is in both lists is marked as a probe, which the live
// validation rejects when the table routes it to a wired handler. A table slot
// added without a map entry therefore fails its test instead of turning into an
// unnamed probe.

#include <array>
#include <cstddef>
#include <cstdint>

namespace blackwall::gpu::d3d12x {

inline constexpr uint32_t kDeviceVtableSlotCount = 136;
inline constexpr uint32_t kCmdListVtableSlotCount = 150;
// Issue #844: the other three proxy tables the written slot map now covers.
inline constexpr uint32_t kDmaCmdListVtableSlotCount = 96;
inline constexpr uint32_t kDxgiDeviceVtableSlotCount = 24;
inline constexpr uint32_t kPipelineLibraryVtableSlotCount = 13;

// The name of a wired slot and the slot it occupies.
struct VtableSlotName {
    uint16_t slot;
    const char* name;
};

// A closed range of intentional probe slots, both ends included.
struct VtableProbeRange {
    uint16_t first;
    uint16_t last;
};

// One slot's entry in the map: the slot index, whether it is an intentional
// probe, and its method name (or "probe" for an intentional probe).
struct VtableSlotInfo {
    uint16_t slot = 0;
    bool probe = false;
    const char* name = nullptr;
};

inline constexpr VtableSlotName kWiredDeviceSlots[] = {
    {0, "QueryInterface"},
    {1, "AddRef"},
    {2, "Release"},
    {3, "GetPrivateData"},
    {4, "SetPrivateData"},
    {5, "SetPrivateDataInterface"},
    {6, "SetName"},
    {7, "GetNodeCount"},
    {8, "CreateCommandQueue"},
    {9, "CreateCommandAllocator"},
    {10, "CreateGraphicsPipelineState"},
    {11, "CreateComputePipelineState"},
    {12, "CreateCommandList"},
    {13, "CheckFeatureSupport"},
    {14, "CreateDescriptorHeap"},
    {15, "GetDescriptorHandleIncrementSize"},
    {16, "CreateRootSignature"},
    {17, "CreateConstantBufferView"},
    {18, "CreateShaderResourceView"},
    {19, "CreateUnorderedAccessView"},
    {20, "CreateRenderTargetView"},
    {21, "CreateDepthStencilView"},
    {22, "CreateSampler"},
    {23, "CopyDescriptors"},
    {24, "CopyDescriptorsSimple"},
    {25, "GetResourceAllocationInfo"},
    {26, "GetCustomHeapProperties"},
    {27, "CreateCommittedResource"},
    {28, "CreateHeap"},
    {29, "CreatePlacedResource"},
    {30, "CreateReservedResource"},
    {31, "CreateSharedHandle"},
    {32, "OpenSharedHandle"},
    {33, "OpenSharedHandleByName"},
    {34, "MakeResident"},
    {35, "Evict"},
    {36, "CreateFence"},
    {37, "GetDeviceRemovedReason"},
    {38, "GetCopyableFootprints"},
    {39, "CreateQueryHeap"},
    {40, "SetStablePowerState"},
    {41, "CreateCommandSignature"},
    {42, "GetResourceTiling"},
    {43, "GetAdapterLuid"},
    {44, "CreatePipelineLibrary"},
    {45, "SetResidencyPriority"},
    {47, "CreatePipelineState"},
    {48, "CreateCommandQueueX"},
    {53, "CreateCommittedResource1"},
    {57, "CreatePipelineStateCacheDesc"},
    {61, "CreateSamplerX"},
    {62, "GetRaytracingAccelerationStructurePrebuildInfo"},
    {67, "GetResourceAllocationInfo2"},
    {68, "Slot68XboxInfo"},
    {69, "Slot69XboxSetting"},
    {70, "CreateSrvAtAddressX"},
    {71, "CreatePlacedResource1"},
    {72, "CreatePlacedResource2"},
    {73, "CreateCommandListX"},
    {74, "RegisterPagePool"},
    {75, "UnregisterPagePool"},
    {78, "SetFrameIntervalX"},
    {79, "ScheduleFrameEventX"},
    {80, "WaitFrameEventX"},
    {81, "CreateDerivedPipelineState"},
    {82, "CreatePipelineStateX"},
    {83, "AllocateUploadMemory"},
    {84, "SuspendX"},
    {85, "ResumeX"},
    {86, "CreateDerivedGraphicsPipelineStateX"},
    {108, "GetResourceAllocationInfo2X"},
    {127, "CreateCommittedResourceX"},
    {131, "FlushCacheRangeX"},
    {132, "FlushCacheRangeX"},
    {133, "CreateResourceAtAddressX"},
};

inline constexpr VtableProbeRange kDeviceProbeSlots[] = {
    {46, 46},
    {49, 52},
    {54, 56},
    {58, 60},
    {63, 66},
    {76, 77},
    {87, 107},
    {109, 126},
    {128, 130},
    {134, 135},
};

inline constexpr VtableSlotName kWiredCmdListSlots[] = {
    {0, "QueryInterface"},
    {1, "AddRef"},
    {2, "Release"},
    {3, "GetPrivateData"},
    {4, "SetPrivateData"},
    {5, "SetPrivateDataInterface"},
    {6, "SetName"},
    {8, "GetType"},
    {9, "Close"},
    {10, "Reset"},
    {11, "ClearState"},
    {12, "DrawInstanced"},
    {13, "DrawIndexedInstanced"},
    {14, "Dispatch"},
    {15, "CopyBufferRegion"},
    {16, "CopyTextureRegion"},
    {17, "CopyResource"},
    {18, "CopyTiles"},
    {19, "ResolveSubresource"},
    {20, "IASetPrimitiveTopology"},
    {21, "RSSetViewports"},
    {22, "RSSetScissorRects"},
    {23, "OMSetBlendFactor"},
    {24, "OMSetStencilRef"},
    {25, "SetPipelineState"},
    {26, "ResourceBarrier"},
    {27, "ExecuteBundle"},
    {28, "BeginQuery"},
    {29, "EndQuery"},
    {30, "ResolveQueryData"},
    {31, "SetPredication"},
    {32, "SetDescriptorHeaps"},
    {33, "SetComputeRootSignature"},
    {34, "SetGraphicsRootSignature"},
    {35, "SetComputeRootDescriptorTable"},
    {36, "SetGraphicsRootDescriptorTable"},
    {37, "SetComputeRoot32BitConstant"},
    {38, "SetGraphicsRoot32BitConstant"},
    {39, "SetComputeRoot32BitConstants"},
    {40, "SetGraphicsRoot32BitConstants"},
    {41, "SetComputeRootCBV"},
    {42, "SetGraphicsRootCBV"},
    {43, "SetComputeRootSRV"},
    {44, "SetGraphicsRootSRV"},
    {45, "SetComputeRootUAV"},
    {46, "SetGraphicsRootUAV"},
    {47, "IASetIndexBuffer"},
    {48, "IASetVertexBuffers"},
    {50, "OMSetRenderTargets"},
    {51, "ClearDepthStencilViewTyped"},
    {52, "ClearRenderTargetViewTyped"},
    {53, "ClearUnorderedAccessViewUint"},
    {54, "ClearUnorderedAccessViewFloat"},
    {55, "DiscardResource"},
    {56, "BeginRenderPass"},
    {57, "EndRenderPass"},
    {60, "ExecuteIndirect"},
    {61, "SetMarker"},
    {62, "BeginEvent"},
    {63, "EndEvent"},
    {65, "OMSetDepthBounds"},
    {66, "ResolveSubresourceRegion"},
    {67, "FlushPipelineX"},
    {71, "BuildRaytracingAccelerationStructure"},
    {72, "EmitRaytracingAccelerationStructurePostbuildInfo"},
    {73, "CopyRaytracingAccelerationStructure"},
    {74, "SetPipelineState1"},
    {75, "DispatchRays"},
    {76, "RSSetShadingRate"},
    {77, "RSSetShadingRateImage"},
    {78, "DispatchMesh"},
    {79, "EnhancedBarrier"},
    {83, "CopyTextureRegionX"},
    {84, "OMSetSampleMaskX"},
    {85, "WriteValueImmediate"},
    {86, "WaitOnAddress"},
    {87, "WaitForValue"},
    {129, "SyncTopOfPipeX"},
    {130, "SyncBottomOfPipeX"},
};

inline constexpr VtableProbeRange kCmdListProbeSlots[] = {
    {7, 7},
    {49, 49},
    {58, 59},
    {64, 64},
    {68, 70},
    {80, 82},
    {88, 128},
    {131, 149},
};

// Issue #844: the DMA command-list table. Its shared object prefix (slots 3 to 6)
// carries the private-data trio and SetName, and the copy-list methods follow; a
// console DMA list exposes nothing past ResourceBarrier.
inline constexpr VtableSlotName kWiredDmaCmdListSlots[] = {
    {0, "QueryInterface"},
    {1, "AddRef"},
    {2, "Release"},
    {3, "GetPrivateData"},
    {4, "SetPrivateData"},
    {5, "SetPrivateDataInterface"},
    {6, "SetName"},
    {8, "GetType"},
    {9, "Close"},
    {10, "Reset"},
    {11, "CopyBufferRegion"},
    {12, "CopyTextureRegion"},
    {15, "ResourceBarrier"},
};

inline constexpr VtableProbeRange kDmaCmdListProbeSlots[] = {
    {7, 7},
    {13, 14},
    {16, 95},
};

// Issue #844: the IDXGIDevice proxy keeps IDXGIObject's slot order, so slots 3
// to 5 are SetPrivateData, SetPrivateDataInterface and GetPrivateData, and slot
// 6 is GetParent. Every slot past GetAdapter is an intentional probe.
inline constexpr VtableSlotName kWiredDxgiDeviceSlots[] = {
    {0, "QueryInterface"},
    {1, "AddRef"},
    {2, "Release"},
    {3, "SetPrivateData"},
    {4, "SetPrivateDataInterface"},
    {5, "GetPrivateData"},
    {6, "GetParent"},
    {7, "GetAdapter"},
};

inline constexpr VtableProbeRange kDxgiDeviceProbeSlots[] = {
    {8, 23},
};

// Issue #844: the pipeline-library table follows ID3D12PipelineLibrary's own
// slot order and wires every slot of its 13.
inline constexpr VtableSlotName kWiredPipelineLibrarySlots[] = {
    {0, "QueryInterface"},
    {1, "AddRef"},
    {2, "Release"},
    {3, "GetPrivateData"},
    {4, "SetPrivateData"},
    {5, "SetPrivateDataInterface"},
    {6, "SetName"},
    {7, "GetDevice"},
    {8, "StorePipeline"},
    {9, "LoadGraphicsPipeline"},
    {10, "LoadComputePipeline"},
    {11, "GetSerializedSize"},
    {12, "Serialize"},
};

template <uint32_t SlotCount, size_t WiredCount, size_t ProbeCount>
constexpr std::array<VtableSlotInfo, SlotCount> BuildVtableSlotMap(
    const VtableSlotName (&wired)[WiredCount], const VtableProbeRange (&probes)[ProbeCount]) {
    std::array<VtableSlotInfo, SlotCount> map{};
    for (uint32_t slot = 0; slot < SlotCount; ++slot) {
        map[slot] = VtableSlotInfo{static_cast<uint16_t>(slot), false, nullptr};
    }
    for (size_t i = 0; i < WiredCount; ++i) {
        const VtableSlotName& entry = wired[i];
        if (entry.slot >= SlotCount || entry.name == nullptr || entry.name[0] == '\0') continue;
        map[entry.slot] = VtableSlotInfo{entry.slot, false, entry.name};
    }
    for (size_t i = 0; i < ProbeCount; ++i) {
        const VtableProbeRange& range = probes[i];
        if (range.first > range.last || range.first >= SlotCount) continue;
        const uint32_t last = range.last < SlotCount ? range.last : SlotCount - 1;
        for (uint32_t slot = range.first; slot <= last; ++slot) {
            map[slot] = VtableSlotInfo{static_cast<uint16_t>(slot), true, "probe"};
        }
    }
    return map;
}

// The map of a table that has no probe slots: every slot is in the wired list.
template <uint32_t SlotCount, size_t WiredCount>
constexpr std::array<VtableSlotInfo, SlotCount> BuildWiredOnlyVtableSlotMap(
    const VtableSlotName (&wired)[WiredCount]) {
    std::array<VtableSlotInfo, SlotCount> map{};
    for (uint32_t slot = 0; slot < SlotCount; ++slot) {
        map[slot] = VtableSlotInfo{static_cast<uint16_t>(slot), false, nullptr};
    }
    for (size_t i = 0; i < WiredCount; ++i) {
        const VtableSlotName& entry = wired[i];
        if (entry.slot >= SlotCount || entry.name == nullptr || entry.name[0] == '\0') continue;
        map[entry.slot] = VtableSlotInfo{entry.slot, false, entry.name};
    }
    return map;
}

inline constexpr std::array<VtableSlotInfo, kDeviceVtableSlotCount> kDeviceVtableSlotMap =
    BuildVtableSlotMap<kDeviceVtableSlotCount>(kWiredDeviceSlots, kDeviceProbeSlots);
inline constexpr std::array<VtableSlotInfo, kCmdListVtableSlotCount> kCmdListVtableSlotMap =
    BuildVtableSlotMap<kCmdListVtableSlotCount>(kWiredCmdListSlots, kCmdListProbeSlots);
inline constexpr std::array<VtableSlotInfo, kDmaCmdListVtableSlotCount> kDmaCmdListVtableSlotMap =
    BuildVtableSlotMap<kDmaCmdListVtableSlotCount>(kWiredDmaCmdListSlots, kDmaCmdListProbeSlots);
inline constexpr std::array<VtableSlotInfo, kDxgiDeviceVtableSlotCount> kDxgiDeviceVtableSlotMap =
    BuildVtableSlotMap<kDxgiDeviceVtableSlotCount>(kWiredDxgiDeviceSlots, kDxgiDeviceProbeSlots);
inline constexpr std::array<VtableSlotInfo, kPipelineLibraryVtableSlotCount>
    kPipelineLibraryVtableSlotMap =
        BuildWiredOnlyVtableSlotMap<kPipelineLibraryVtableSlotCount>(kWiredPipelineLibrarySlots);

}  // namespace blackwall::gpu::d3d12x
