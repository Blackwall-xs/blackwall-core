#pragma once

// The console's D3D12.X surface translated onto PC D3D12.
//
// The two APIs share their object model and their documentation, and differ in
// four places: creation, presentation, descriptors and memory. This layer
// holds the translation for the first three; memory belongs to the XMem
// mapping (N4).
//
// Two rules shape every type below.
//
//  * Roles, never positions. A console method is named by what it does
//    (`CreateCommandQueue`, `PresentX`), and the position it occupies in a
//    published table is derived at run time from the public declaration order
//    of the shared interfaces plus the anchor calls whose signatures cannot be
//    mistaken for another method's (the method of E2 section 3, steps M1 and
//    M5). No slot number, byte offset or structure size taken from a title
//    binary appears in this file or in its implementation.
//  * Nothing here needs a device. Every function is a decision over plain
//    values, so the whole layer is testable without a GPU and the shim keeps
//    the D3D12 calls. That split is what lets the translation be reviewed and
//    the shim stay thin.

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace blackwall::gpu::d3d12x {

// ---------------------------------------------------------------------------
// 1. Role maps
// ---------------------------------------------------------------------------
//
// The baseline order of each list is the declaration order of the public
// Direct3D 12 interfaces: `IUnknown`, then `ID3D12Object`, then each numbered
// interface appending its members, which is the order COM fixes for a vtable.
// The console's own methods are appended as an extension layer at the end,
// named but not positioned, exactly as the E2 finding describes them.

enum class DeviceRole : std::uint8_t {
    // IUnknown
    QueryInterface,
    AddRef,
    Release,
    // ID3D12Object
    GetPrivateData,
    SetPrivateData,
    SetPrivateDataInterface,
    SetName,
    // ID3D12Device: identity and capability
    GetNodeCount,
    GetAdapterLuid,
    CheckFeatureSupport,
    GetDeviceRemovedReason,
    GetDescriptorHandleIncrementSize,
    GetResourceAllocationInfo,
    GetCopyableFootprints,
    GetCustomHeapProperties,
    SetStablePowerState,
    // ID3D12Device: execution objects
    CreateCommandQueue,
    CreateCommandAllocator,
    CreateCommandList,
    CreateCommandSignature,
    CreateFence,
    // ID3D12Device: pipeline state
    CreateRootSignature,
    CreateGraphicsPipelineState,
    CreateComputePipelineState,
    // ID3D12Device: memory objects
    CreateHeap,
    CreateCommittedResource,
    CreatePlacedResource,
    CreateReservedResource,
    CreateQueryHeap,
    // ID3D12Device: descriptor heaps and views
    CreateDescriptorHeap,
    CreateConstantBufferView,
    CreateShaderResourceView,
    CreateUnorderedAccessView,
    CreateRenderTargetView,
    CreateDepthStencilView,
    CreateSampler,
    CopyDescriptors,
    CopyDescriptorsSimple,
    // ID3D12Device: residency
    MakeResident,
    Evict,
    // ID3D12Device: sharing
    CreateSharedHandle,
    OpenSharedHandle,
    OpenSharedHandleByName,
    // The numbered interfaces, in the layer order of the E2 finding.
    CreatePipelineLibrary,
    SetEventOnMultipleFenceCompletion,
    SetResidencyPriority,
    CreatePipelineState,
    OpenExistingHeapFromAddress,
    OpenExistingHeapFromFileMapping,
    EnqueueMakeResident,
    CreateCommandList1,
    CreateCommittedResource1,
    CreateHeap1,
    CreateReservedResource1,
    CreateProtectedResourceSession,
    CreateStateObject,
    AddToStateObject,
    GetRaytracingAccelerationStructurePrebuildInfo,
    EnumerateMetaCommands,
    EnumerateMetaCommandParameters,
    CreateMetaCommand,
    CreateLifetimeTracker,
    RemoveDevice,
    CheckDriverMatchingIdentifier,
    SetBackgroundProcessingMode,
    CreateShaderCacheSession,
    ShaderCacheControl,
    CreateCommandQueue1,
    GetResourceAllocationInfo2,
    CreateCommittedResource2,
    CreatePlacedResource1,
    GetCopyableFootprints1,
    CreateSamplerFeedbackUnorderedAccessView,
    // The console extension layer. Its members exist on the console device past
    // the shared prefix; the anchor step places the layer, not any single entry.
    ConsoleSetProcessDebugFlags,
    ConsoleWaitFrameEvent,
    ConsoleSetFrameInterval,
};

enum class QueueRole : std::uint8_t {
    // IUnknown
    QueryInterface,
    AddRef,
    Release,
    // ID3D12Object
    GetPrivateData,
    SetPrivateData,
    SetPrivateDataInterface,
    SetName,
    // ID3D12CommandQueue
    GetDevice,
    UpdateTileMappings,
    CopyTileMappings,
    ExecuteCommandLists,
    SetMarker,
    BeginEvent,
    EndEvent,
    Signal,
    Wait,
    GetTimestampFrequency,
    GetClockCalibration,
    GetDesc,
    // The console extension layer of the queue (E3 sections 3.2 and 6.1).
    ExecuteCommandListsX,
    SignalX,
    PresentX,
};

enum class DescriptorHeapRole : std::uint8_t {
    QueryInterface,
    AddRef,
    Release,
    GetPrivateData,
    SetPrivateData,
    SetPrivateDataInterface,
    SetName,
    GetDevice,
    GetCPUDescriptorHandleForHeapStart,
    GetGPUDescriptorHandleForHeapStart,
};

// The roles the mapping is allowed to anchor on: the call shape has a single
// documented reading, so a confirmed match cannot be confused with a
// neighbouring method (E2 section 3, step M5).
bool IsDeviceAnchor(DeviceRole role);
bool IsQueueAnchor(QueueRole role);

std::string_view DeviceRoleName(DeviceRole role);
std::string_view QueueRoleName(QueueRole role);

const std::vector<DeviceRole>& DeviceRoleBaseline();
const std::vector<QueueRole>& QueueRoleBaseline();
const std::vector<DescriptorHeapRole>& DescriptorHeapRoleBaseline();

// One anchor that the platform probe confirmed: the role, and the position the
// object actually answered it at. A position is measured at run time and is
// never written to a file.
template <typename Role>
struct RoleAnchor {
    Role role{};
    std::uint32_t slot = 0;
};

template <typename Role>
struct RoleSlot {
    Role role{};
    std::uint32_t slot = 0;
};

template <typename Role>
struct RoleMap {
    std::vector<RoleSlot<Role>> resolved;
    std::vector<Role> unresolved;
    // Human-readable statements about the table: an anchor that does not fit,
    // a segment whose length disagrees with the baseline. They name roles and
    // counts and never print a position, so a log or an issue can be pasted
    // without carrying a value measured from a title.
    std::vector<std::string> findings;
    // True while the roles after the last anchor rest on the last confirmed
    // offset rather than on an anchor of their own.
    bool trailing_segment_unconfirmed = false;
    // True when the anchors are all consistent and every role has a position.
    bool complete() const { return findings.empty() && unresolved.empty(); }
    std::optional<std::uint32_t> SlotOf(Role role) const {
        for (const RoleSlot<Role>& entry : resolved) {
            if (entry.role == role) return entry.slot;
        }
        return std::nullopt;
    }
    std::uint32_t MaxSlot() const {
        std::uint32_t top = 0;
        for (const RoleSlot<Role>& entry : resolved) {
            if (entry.slot > top) top = entry.slot;
        }
        return top;
    }
};

// Places every role from the baseline order and the confirmed anchors.
//
// The rules, in order:
//  * an anchor that is not an anchor role, or two anchors on one role, is a
//    finding and is dropped;
//  * roles between two anchors are placed only when the observed distance
//    between those anchors equals the baseline's own distance. A segment that
//    disagrees is a finding and its interior stays unresolved, because a
//    console table that inserts a method inside a shared layer can only be
//    settled by an anchor inside that layer;
//  * roles past the last anchor take the last confirmed offset and are marked
//    unconfirmed.
RoleMap<DeviceRole> ResolveDeviceRoles(const std::vector<RoleAnchor<DeviceRole>>& anchors);
RoleMap<QueueRole> ResolveQueueRoles(const std::vector<RoleAnchor<QueueRole>>& anchors);

}  // namespace blackwall::gpu::d3d12x
