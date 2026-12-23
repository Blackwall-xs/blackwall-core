// The decision half of the console-to-PC D3D12 translation.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Every function here answers a question the shim would otherwise answer with
// a constant or with a comment. Nothing allocates a device, calls a driver or
// reads a title binary, which is why the rules of the E2, E3 and E4 findings
// can be tested on any machine.

#include "blackwall/gpu/d3d12x_translate.h"

#include "blackwall/gpu/d3d12x_out_of_line.h"

#include <algorithm>
#include <cstring>

namespace blackwall::gpu::d3d12x {
namespace {

constexpr std::uint32_t kDebugFlag = 0x1;  // the public D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG
constexpr std::uint32_t kInstrumentedFlag = 0x2;

std::uint32_t ReadU32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

template <typename Role>
bool BaselineIndexOf(const std::vector<Role>& baseline, Role role, std::size_t* out) {
    for (std::size_t i = 0; i < baseline.size(); ++i) {
        if (baseline[i] == role) {
            *out = i;
            return true;
        }
    }
    return false;
}

template <typename Role>
struct Confirmed {
    Role role{};
    std::size_t baseline_index = 0;
    std::uint32_t slot = 0;
    std::int64_t offset = 0;
};

template <typename Role>
RoleMap<Role> ResolveRolesImpl(const std::vector<Role>& baseline,
                               const std::vector<RoleAnchor<Role>>& anchors,
                               bool (*is_anchor)(Role),
                               std::string_view (*role_name)(Role)) {
    RoleMap<Role> map;

    std::vector<Confirmed<Role>> confirmed;
    for (const RoleAnchor<Role>& anchor : anchors) {
        std::size_t index = 0;
        if (!BaselineIndexOf(baseline, anchor.role, &index)) {
            map.findings.push_back(std::string(role_name(anchor.role)) +
                                   " is not a role of this object and was ignored");
            continue;
        }
        if (!is_anchor(anchor.role)) {
            map.findings.push_back(std::string(role_name(anchor.role)) +
                                   " has no unambiguous call shape, so it cannot anchor the map");
            continue;
        }
        bool duplicate = false;
        for (const Confirmed<Role>& entry : confirmed) {
            if (entry.role == anchor.role) duplicate = true;
        }
        if (duplicate) {
            map.findings.push_back(std::string(role_name(anchor.role)) +
                                   " was reported twice; the second report was ignored");
            continue;
        }
        Confirmed<Role> entry;
        entry.role = anchor.role;
        entry.baseline_index = index;
        entry.slot = anchor.slot;
        entry.offset = static_cast<std::int64_t>(anchor.slot) - static_cast<std::int64_t>(index);
        confirmed.push_back(entry);
    }

    if (confirmed.empty()) {
        map.findings.push_back("no anchor was confirmed, so no role has a position");
        map.unresolved = baseline;
        map.trailing_segment_unconfirmed = true;
        return map;
    }

    std::stable_sort(confirmed.begin(), confirmed.end(),
                     [](const Confirmed<Role>& a, const Confirmed<Role>& b) {
                         return a.baseline_index < b.baseline_index;
                     });

    auto place = [&map, &baseline](std::size_t index, std::int64_t offset) {
        const std::int64_t slot = static_cast<std::int64_t>(index) + offset;
        if (slot < 0) return false;
        map.resolved.push_back(RoleSlot<Role>{baseline[index], static_cast<std::uint32_t>(slot)});
        return true;
    };

    for (std::size_t a = 0; a < confirmed.size(); ++a) {
        const Confirmed<Role>& cur = confirmed[a];
        if (a + 1 < confirmed.size() && confirmed[a + 1].slot <= cur.slot) {
            map.findings.push_back("two anchors were reported at the same or at a decreasing position; " +
                                   std::string(role_name(cur.role)) + " and " +
                                   std::string(role_name(confirmed[a + 1].role)) +
                                   " cannot both be right");
        }

        if (a == 0) {
            // From the start of the table to the first anchor.
            if (cur.offset < 0) {
                map.findings.push_back(
                    "the first anchor answers before the baseline order leaves room for it; the roles "
                    "before it stay unresolved");
                for (std::size_t i = 0; i < cur.baseline_index; ++i) map.unresolved.push_back(baseline[i]);
            } else {
                for (std::size_t i = 0; i < cur.baseline_index; ++i) place(i, cur.offset);
            }
        } else {
            const Confirmed<Role>& prev = confirmed[a - 1];
            const std::size_t expected = cur.baseline_index - prev.baseline_index;
            const std::size_t observed = static_cast<std::size_t>(cur.slot - prev.slot);
            if (expected == observed) {
                for (std::size_t i = prev.baseline_index + 1; i < cur.baseline_index; ++i) {
                    place(i, cur.offset);
                }
            } else {
                map.findings.push_back(
                    "between " + std::string(role_name(prev.role)) + " and " + std::string(role_name(cur.role)) +
                    " the baseline order has " + std::to_string(expected) + " positions and the table has " +
                    std::to_string(observed) + "; the roles between them stay unresolved");
                for (std::size_t i = prev.baseline_index + 1; i < cur.baseline_index; ++i) {
                    map.unresolved.push_back(baseline[i]);
                }
            }
        }

        place(cur.baseline_index, cur.offset);
    }

    // The roles past the last anchor: the offset is the last confirmed one, so
    // their positions are derived rather than measured.
    const Confirmed<Role>& last = confirmed.back();
    if (last.offset >= 0) {
        for (std::size_t i = last.baseline_index + 1; i < baseline.size(); ++i) place(i, last.offset);
        map.trailing_segment_unconfirmed = true;
    } else {
        for (std::size_t i = last.baseline_index + 1; i < baseline.size(); ++i) map.unresolved.push_back(baseline[i]);
    }

    std::sort(map.resolved.begin(), map.resolved.end(),
              [](const RoleSlot<Role>& a, const RoleSlot<Role>& b) { return a.slot < b.slot; });
    std::sort(map.unresolved.begin(), map.unresolved.end(),
              [&baseline](Role a, Role b) {
                  std::size_t ia = 0;
                  std::size_t ib = 0;
                  BaselineIndexOf(baseline, a, &ia);
                  BaselineIndexOf(baseline, b, &ib);
                  return ia < ib;
              });
    return map;
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. Role maps
// ---------------------------------------------------------------------------

bool IsDeviceAnchor(DeviceRole role) {
    // The four anchors of E2 section 3, step M5.
    switch (role) {
        case DeviceRole::GetNodeCount:
        case DeviceRole::GetDescriptorHandleIncrementSize:
        case DeviceRole::CheckFeatureSupport:
        case DeviceRole::CreateCommandQueue:
            return true;
        default:
            return false;
    }
}

bool IsQueueAnchor(QueueRole role) {
    // The queue's own equivalents: a write to one caller-owned block, a write to
    // one counter, a count with an array, a fence and a value.
    switch (role) {
        case QueueRole::ExecuteCommandLists:
        case QueueRole::Signal:
        case QueueRole::GetTimestampFrequency:
        case QueueRole::GetDesc:
            return true;
        default:
            return false;
    }
}

std::string_view DeviceRoleName(DeviceRole role) {
    switch (role) {
        case DeviceRole::QueryInterface: return "QueryInterface";
        case DeviceRole::AddRef: return "AddRef";
        case DeviceRole::Release: return "Release";
        case DeviceRole::GetPrivateData: return "GetPrivateData";
        case DeviceRole::SetPrivateData: return "SetPrivateData";
        case DeviceRole::SetPrivateDataInterface: return "SetPrivateDataInterface";
        case DeviceRole::SetName: return "SetName";
        case DeviceRole::GetNodeCount: return "GetNodeCount";
        case DeviceRole::GetAdapterLuid: return "GetAdapterLuid";
        case DeviceRole::CheckFeatureSupport: return "CheckFeatureSupport";
        case DeviceRole::GetDeviceRemovedReason: return "GetDeviceRemovedReason";
        case DeviceRole::GetDescriptorHandleIncrementSize: return "GetDescriptorHandleIncrementSize";
        case DeviceRole::GetResourceAllocationInfo: return "GetResourceAllocationInfo";
        case DeviceRole::GetCopyableFootprints: return "GetCopyableFootprints";
        case DeviceRole::GetCustomHeapProperties: return "GetCustomHeapProperties";
        case DeviceRole::SetStablePowerState: return "SetStablePowerState";
        case DeviceRole::CreateCommandQueue: return "CreateCommandQueue";
        case DeviceRole::CreateCommandAllocator: return "CreateCommandAllocator";
        case DeviceRole::CreateCommandList: return "CreateCommandList";
        case DeviceRole::CreateCommandSignature: return "CreateCommandSignature";
        case DeviceRole::CreateFence: return "CreateFence";
        case DeviceRole::CreateRootSignature: return "CreateRootSignature";
        case DeviceRole::CreateGraphicsPipelineState: return "CreateGraphicsPipelineState";
        case DeviceRole::CreateComputePipelineState: return "CreateComputePipelineState";
        case DeviceRole::CreateHeap: return "CreateHeap";
        case DeviceRole::CreateCommittedResource: return "CreateCommittedResource";
        case DeviceRole::CreatePlacedResource: return "CreatePlacedResource";
        case DeviceRole::CreateReservedResource: return "CreateReservedResource";
        case DeviceRole::CreateQueryHeap: return "CreateQueryHeap";
        case DeviceRole::CreateDescriptorHeap: return "CreateDescriptorHeap";
        case DeviceRole::CreateConstantBufferView: return "CreateConstantBufferView";
        case DeviceRole::CreateShaderResourceView: return "CreateShaderResourceView";
        case DeviceRole::CreateUnorderedAccessView: return "CreateUnorderedAccessView";
        case DeviceRole::CreateRenderTargetView: return "CreateRenderTargetView";
        case DeviceRole::CreateDepthStencilView: return "CreateDepthStencilView";
        case DeviceRole::CreateSampler: return "CreateSampler";
        case DeviceRole::CopyDescriptors: return "CopyDescriptors";
        case DeviceRole::CopyDescriptorsSimple: return "CopyDescriptorsSimple";
        case DeviceRole::MakeResident: return "MakeResident";
        case DeviceRole::Evict: return "Evict";
        case DeviceRole::CreateSharedHandle: return "CreateSharedHandle";
        case DeviceRole::OpenSharedHandle: return "OpenSharedHandle";
        case DeviceRole::OpenSharedHandleByName: return "OpenSharedHandleByName";
        case DeviceRole::CreatePipelineLibrary: return "CreatePipelineLibrary";
        case DeviceRole::SetEventOnMultipleFenceCompletion: return "SetEventOnMultipleFenceCompletion";
        case DeviceRole::SetResidencyPriority: return "SetResidencyPriority";
        case DeviceRole::CreatePipelineState: return "CreatePipelineState";
        case DeviceRole::OpenExistingHeapFromAddress: return "OpenExistingHeapFromAddress";
        case DeviceRole::OpenExistingHeapFromFileMapping: return "OpenExistingHeapFromFileMapping";
        case DeviceRole::EnqueueMakeResident: return "EnqueueMakeResident";
        case DeviceRole::CreateCommandList1: return "CreateCommandList1";
        case DeviceRole::CreateCommittedResource1: return "CreateCommittedResource1";
        case DeviceRole::CreateHeap1: return "CreateHeap1";
        case DeviceRole::CreateReservedResource1: return "CreateReservedResource1";
        case DeviceRole::CreateProtectedResourceSession: return "CreateProtectedResourceSession";
        case DeviceRole::CreateStateObject: return "CreateStateObject";
        case DeviceRole::AddToStateObject: return "AddToStateObject";
        case DeviceRole::GetRaytracingAccelerationStructurePrebuildInfo:
            return "GetRaytracingAccelerationStructurePrebuildInfo";
        case DeviceRole::EnumerateMetaCommands: return "EnumerateMetaCommands";
        case DeviceRole::EnumerateMetaCommandParameters: return "EnumerateMetaCommandParameters";
        case DeviceRole::CreateMetaCommand: return "CreateMetaCommand";
        case DeviceRole::CreateLifetimeTracker: return "CreateLifetimeTracker";
        case DeviceRole::RemoveDevice: return "RemoveDevice";
        case DeviceRole::CheckDriverMatchingIdentifier: return "CheckDriverMatchingIdentifier";
        case DeviceRole::SetBackgroundProcessingMode: return "SetBackgroundProcessingMode";
        case DeviceRole::CreateShaderCacheSession: return "CreateShaderCacheSession";
        case DeviceRole::ShaderCacheControl: return "ShaderCacheControl";
        case DeviceRole::CreateCommandQueue1: return "CreateCommandQueue1";
        case DeviceRole::GetResourceAllocationInfo2: return "GetResourceAllocationInfo2";
        case DeviceRole::CreateCommittedResource2: return "CreateCommittedResource2";
        case DeviceRole::CreatePlacedResource1: return "CreatePlacedResource1";
        case DeviceRole::GetCopyableFootprints1: return "GetCopyableFootprints1";
        case DeviceRole::CreateSamplerFeedbackUnorderedAccessView: return "CreateSamplerFeedbackUnorderedAccessView";
        case DeviceRole::ConsoleSetProcessDebugFlags: return "ConsoleSetProcessDebugFlags";
        case DeviceRole::ConsoleWaitFrameEvent: return "ConsoleWaitFrameEvent";
        case DeviceRole::ConsoleSetFrameInterval: return "ConsoleSetFrameInterval";
    }
    return "UnknownDeviceRole";
}

std::string_view QueueRoleName(QueueRole role) {
    switch (role) {
        case QueueRole::QueryInterface: return "QueryInterface";
        case QueueRole::AddRef: return "AddRef";
        case QueueRole::Release: return "Release";
        case QueueRole::GetPrivateData: return "GetPrivateData";
        case QueueRole::SetPrivateData: return "SetPrivateData";
        case QueueRole::SetPrivateDataInterface: return "SetPrivateDataInterface";
        case QueueRole::SetName: return "SetName";
        case QueueRole::GetDevice: return "GetDevice";
        case QueueRole::UpdateTileMappings: return "UpdateTileMappings";
        case QueueRole::CopyTileMappings: return "CopyTileMappings";
        case QueueRole::ExecuteCommandLists: return "ExecuteCommandLists";
        case QueueRole::SetMarker: return "SetMarker";
        case QueueRole::BeginEvent: return "BeginEvent";
        case QueueRole::EndEvent: return "EndEvent";
        case QueueRole::Signal: return "Signal";
        case QueueRole::Wait: return "Wait";
        case QueueRole::GetTimestampFrequency: return "GetTimestampFrequency";
        case QueueRole::GetClockCalibration: return "GetClockCalibration";
        case QueueRole::GetDesc: return "GetDesc";
        case QueueRole::ExecuteCommandListsX: return "ExecuteCommandListsX";
        case QueueRole::SignalX: return "SignalX";
        case QueueRole::PresentX: return "PresentX";
    }
    return "UnknownQueueRole";
}

const std::vector<DeviceRole>& DeviceRoleBaseline() {
    static const std::vector<DeviceRole> baseline = [] {
        std::vector<DeviceRole> roles;
        for (std::uint32_t i = 0; i <= static_cast<std::uint32_t>(DeviceRole::ConsoleSetFrameInterval); ++i) {
            roles.push_back(static_cast<DeviceRole>(i));
        }
        return roles;
    }();
    return baseline;
}

const std::vector<QueueRole>& QueueRoleBaseline() {
    static const std::vector<QueueRole> baseline = [] {
        std::vector<QueueRole> roles;
        for (std::uint32_t i = 0; i <= static_cast<std::uint32_t>(QueueRole::PresentX); ++i) {
            roles.push_back(static_cast<QueueRole>(i));
        }
        return roles;
    }();
    return baseline;
}

const std::vector<DescriptorHeapRole>& DescriptorHeapRoleBaseline() {
    static const std::vector<DescriptorHeapRole> baseline = [] {
        std::vector<DescriptorHeapRole> roles;
        for (std::uint32_t i = 0; i <= static_cast<std::uint32_t>(DescriptorHeapRole::GetGPUDescriptorHandleForHeapStart);
             ++i) {
            roles.push_back(static_cast<DescriptorHeapRole>(i));
        }
        return roles;
    }();
    return baseline;
}

RoleMap<DeviceRole> ResolveDeviceRoles(const std::vector<RoleAnchor<DeviceRole>>& anchors) {
    return ResolveRolesImpl<DeviceRole>(DeviceRoleBaseline(), anchors, &IsDeviceAnchor, &DeviceRoleName);
}

RoleMap<QueueRole> ResolveQueueRoles(const std::vector<RoleAnchor<QueueRole>>& anchors) {
    return ResolveRolesImpl<QueueRole>(QueueRoleBaseline(), anchors, &IsQueueAnchor, &QueueRoleName);
}

// ---------------------------------------------------------------------------
// 2. Device creation
// ---------------------------------------------------------------------------

std::string_view HostFeatureLevelName(HostFeatureLevel level) {
    switch (level) {
        case HostFeatureLevel::Level12_1: return "12_1";
        case HostFeatureLevel::Level12_0: return "12_0";
        case HostFeatureLevel::Level11_1: return "11_1";
        case HostFeatureLevel::Level11_0: return "11_0";
    }
    return "unknown";
}

PcDevicePlan TranslateDeviceCreation(const ConsoleDeviceRequest& request) {
    PcDevicePlan plan;

    plan.enable_debug_layer = (request.process_debug_flags & kDebugFlag) != 0;
    plan.prefer_warp_adapter = request.prefer_warp;
    plan.fall_back_to_warp = true;

    // The shared surface the runner needs is 12_0 (bindless tables, DXR
    // interfaces behind optional tiers). 12_1 is not requested: asking for it
    // on a host without it fails the whole creation instead of the feature.
    plan.feature_levels = {HostFeatureLevel::Level12_0, HostFeatureLevel::Level11_0};

    // The console sizes are carried, never applied: the PC has no command ring
    // and no scratch memory of its own, and inventing an equivalent would put a
    // console number into a host allocation.
    plan.console_ring_bytes = request.graphics_queue_ring_bytes;
    plan.console_graphics_scratch_bytes = request.graphics_scratch_bytes;
    plan.console_compute_scratch_bytes = request.compute_scratch_bytes;
    if (request.graphics_queue_ring_bytes != 0) {
        plan.notes.push_back("the title's queue ring size is recorded, not applied: the host owns its ring");
    }
    if (request.graphics_scratch_bytes != 0 || request.compute_scratch_bytes != 0) {
        plan.notes.push_back("the title's scratch sizes are recorded, not applied: the host owns its scratch memory");
    }
    if ((request.process_debug_flags & kInstrumentedFlag) != 0) {
        plan.notes.push_back("the instrumented debug flag has no host equivalent; only the debug layer is enabled");
    }
    if (request.version == 0) {
        plan.notes.push_back("the creation block names no SDK version; the unversioned role baseline is used");
    }
    return plan;
}

// ---------------------------------------------------------------------------
// 3. Command queue operations
// ---------------------------------------------------------------------------

std::string_view QueueKindName(QueueKind kind) {
    switch (kind) {
        case QueueKind::Direct: return "direct";
        case QueueKind::Compute: return "compute";
        case QueueKind::Copy: return "copy";
    }
    return "unknown";
}

void FenceRegistry::Track(std::uint64_t fence_id) { tracked_[fence_id] = true; }

bool FenceRegistry::Tracks(std::uint64_t fence_id) const { return tracked_.find(fence_id) != tracked_.end(); }

PcFenceOp TranslateSignal(const FenceOp& op, const FenceRegistry& fences) {
    PcFenceOp out;
    out.fence_id = op.fence_id;
    out.value = op.value;
    out.flush_word_ignored = op.has_flush_word;
    if (!fences.Tracks(op.fence_id)) {
        out.diagnostic =
            "a signal names a fence the runner did not create; forwarded as-is so the title cannot hang, "
            "but the fence identity is a shim defect";
    }
    out.forward = true;
    return out;
}

PcFenceOp TranslateWait(const FenceOp& op, const FenceRegistry& fences) {
    PcFenceOp out = TranslateSignal(op, fences);
    out.diagnostic.clear();
    out.flush_word_ignored = false;
    if (!fences.Tracks(op.fence_id)) {
        out.diagnostic =
            "a wait names a fence the runner did not create; forwarded as-is, which is the only answer that "
            "cannot turn a shim defect into a stall";
    }
    return out;
}

PcSubmission TranslateExecuteCommandLists(const Submission& submission) {
    PcSubmission out;
    out.list_count = submission.list_count;
    out.extra_words_logged = submission.has_extra_words;
    out.forward = submission.list_count != 0;
    if (!out.forward) {
        out.diagnostic = "a submission with no command lists is dropped";
        return out;
    }
    if (submission.has_extra_words) {
        out.diagnostic = "the console submission variant carries words after the count and the array; "
                         "they are logged and not acted on";
    }
    return out;
}

// ---------------------------------------------------------------------------
// 4. PresentX
// ---------------------------------------------------------------------------

std::string_view PresentPlanKindName(PresentPlanKind kind) {
    switch (kind) {
        case PresentPlanKind::Release: return "release";
        case PresentPlanKind::Blit: return "blit";
        case PresentPlanKind::BlitRegion: return "blit-region";
        case PresentPlanKind::Deferred: return "deferred";
    }
    return "unknown";
}

PcPresentPlan PlanPresent(const ConsolePresent& present, const PresentTarget& target) {
    PcPresentPlan plan;
    plan.sync_interval = 1;

    if (present.plane_count == 0) {
        // A present with no planes is the teardown call of E3 section 6.1.
        plan.kind = PresentPlanKind::Release;
        return plan;
    }
    if (present.planes == nullptr) {
        plan.kind = PresentPlanKind::Deferred;
        plan.diagnostics.push_back("a present names planes but carries no plane parameters; the frame is dropped");
        return plan;
    }

    const PresentPlane& plane = present.planes[0];
    plan.plane_index = 0;
    plan.token = plane.token;

    if (plane.resource_count == 0 || plane.first_resource == nullptr) {
        plan.kind = PresentPlanKind::Release;
        return plan;
    }
    plan.source = plane.first_resource;

    if (!target.swap_chain_ready) {
        plan.kind = PresentPlanKind::Deferred;
        plan.diagnostics.push_back("the runner has no swap chain yet; the frame is dropped and the loop keeps running");
        return plan;
    }
    if (!target.flip_model) {
        plan.diagnostics.push_back("the runner's swap chain is not the flip model; presentation is still valid but "
                                   "the presented frame may not be the one the title finished");
    }
    if (!target.source_in_present_state) {
        plan.needs_source_transition = true;
        plan.diagnostics.push_back("the presented resource is not in the present state; a transition is inserted "
                                   "around the copy");
    }

    const bool rect_usable = plane.has_source_rect && !plane.source_rect.empty();
    if (plane.has_source_rect && !rect_usable) {
        plan.diagnostics.push_back("the plane carries an empty source rectangle; it is treated as no rectangle");
    }
    const bool same_extent = target.source_width == target.back_buffer_width &&
                             target.source_height == target.back_buffer_height;
    const bool same_format = target.source_format == target.back_buffer_format;

    if (same_extent && same_format && !rect_usable) {
        plan.kind = PresentPlanKind::Blit;
        return plan;
    }
    if (!same_extent || !same_format) {
        plan.diagnostics.push_back("the presented resource and the back buffer differ in size or format; "
                                   "the copy takes the source rectangle");
    }
    plan.kind = PresentPlanKind::BlitRegion;
    plan.use_source_rect = rect_usable;
    plan.source_rect = plane.source_rect;
    return plan;
}

PresentCompositionPlan PlanPresentComposition(const ConsolePresent& present,
                                             const PresentTarget& target,
                                             bool hdr_requested) {
    PresentCompositionPlan plan;

    // The colour space first: a 10-bit frame the presenter asked to send as HDR
    // is presented in HDR10 (PQ over Rec.2020), and everything else stays in the
    // sRGB space the desktop composites in.
    constexpr std::uint32_t kR10G10B10A2Unorm = 24;
    plan.hdr10 = hdr_requested && target.back_buffer_format == kR10G10B10A2Unorm;
    plan.color_space = plan.hdr10 ? PresentColorSpace::RgbFullG2084NoneP2020
                                  : PresentColorSpace::RgbFullG22NoneP709;
    if (hdr_requested && !plan.hdr10 &&
        target.back_buffer_format != 0) {
        plan.diagnostics.push_back(
            "HDR10 was asked for but the back buffer is not a 10-bit format; the frame is presented in sRGB");
    }

    if (present.planes == nullptr || present.plane_count == 0) {
        if (hdr_requested) {
            plan.diagnostics.push_back("a present with no planes has nothing to compose");
        }
        return plan;
    }

    // Plane 0 is the frame and covers the whole back buffer; the layers after it
    // are the console's hardware planes, which land in their own rectangle and are
    // drawn over the frame.
    for (std::size_t i = 0; i < present.plane_count; ++i) {
        if (plan.plane_count == kMaxPresentPlanes) {
            plan.diagnostics.push_back("the present names more planes than the display controller has layers; "
                                       "the extra planes are not composed");
            break;
        }
        const PresentPlane& plane = present.planes[i];
        if (plane.resource_count == 0 || plane.first_resource == nullptr) {
            plan.diagnostics.push_back("a plane carries no resource; it is not composed");
            continue;
        }
        PresentPlanePlacement placement;
        placement.plane_index = i;
        placement.overlay = i != 0;
        placement.source_width = plane.source_width;
        placement.source_height = plane.source_height;
        if (i == 0 || !plane.has_destination_rect) {
            placement.destination = Rect{0, 0, static_cast<std::int32_t>(target.back_buffer_width),
                                        static_cast<std::int32_t>(target.back_buffer_height)};
            if (i != 0) {
                plan.diagnostics.push_back("an overlay plane carries no destination rectangle; it covers the frame");
            }
        } else {
            if (plane.destination_rect.empty()) {
                plan.diagnostics.push_back("an overlay plane carries an empty destination rectangle; it is not composed");
                continue;
            }
            // Clamp the layer into the back buffer: a rectangle outside it is a
            // title bug, and a clamped one still puts the HUD where it belongs.
            Rect dest = plane.destination_rect;
            dest.left = std::max<std::int32_t>(0, dest.left);
            dest.top = std::max<std::int32_t>(0, dest.top);
            dest.right = std::min<std::int32_t>(static_cast<std::int32_t>(target.back_buffer_width), dest.right);
            dest.bottom = std::min<std::int32_t>(static_cast<std::int32_t>(target.back_buffer_height), dest.bottom);
            if (dest.empty()) {
                plan.diagnostics.push_back("an overlay plane lies outside the back buffer; it is not composed");
                continue;
            }
            placement.destination = dest;
        }
        const std::uint32_t source_w =
            plane.source_width != 0 ? plane.source_width
                                    : static_cast<std::uint32_t>(plane.source_rect.width() > 0
                                                                     ? plane.source_rect.width()
                                                                     : placement.destination.width());
        const std::uint32_t source_h =
            plane.source_height != 0 ? plane.source_height
                                     : static_cast<std::uint32_t>(plane.source_rect.height() > 0
                                                                      ? plane.source_rect.height()
                                                                      : placement.destination.height());
        placement.source_width = source_w;
        placement.source_height = source_h;
        placement.scale = source_w != 0 && source_h != 0 &&
                          (source_w != static_cast<std::uint32_t>(placement.destination.width()) ||
                           source_h != static_cast<std::uint32_t>(placement.destination.height()));
        if (placement.scale) plan.scaled = true;
        if (placement.overlay) plan.composed = true;
        plan.planes[plan.plane_count++] = placement;
    }
    return plan;
}

// ---------------------------------------------------------------------------
// 5. Descriptors
// ---------------------------------------------------------------------------

std::string_view DescriptorStrategyName(DescriptorStrategy strategy) {
    switch (strategy) {
        case DescriptorStrategy::RealHeapPlusMirror: return "real-heap-plus-mirror";
        case DescriptorStrategy::ShadowBindTime: return "shadow-and-bind-time";
        case DescriptorStrategy::VaIdentity: return "va-identity";
    }
    return "unknown";
}

StrategyChoice SelectDescriptorStrategy(DescriptorStrategy requested,
                                        bool va_identity_available,
                                        bool title_writes_heap_memory) {
    StrategyChoice choice;
    switch (requested) {
        case DescriptorStrategy::VaIdentity:
            if (!va_identity_available) {
                choice.effective = DescriptorStrategy::ShadowBindTime;
                choice.notes.push_back(
                    "address-space identity is not mapped, so the title's addresses are not host addresses; "
                    "bind-time translation is used instead");
            } else {
                choice.effective = DescriptorStrategy::VaIdentity;
                choice.notes.push_back(
                    "the title's address is a host address; a handle still has to be resolved to its heap before "
                    "a table bind");
            }
            break;
        case DescriptorStrategy::RealHeapPlusMirror:
            if (title_writes_heap_memory) {
                choice.effective = DescriptorStrategy::ShadowBindTime;
                choice.notes.push_back(
                    "the title writes descriptor memory directly, which a mirror cannot observe; "
                    "bind-time translation is used instead");
            } else {
                choice.effective = DescriptorStrategy::RealHeapPlusMirror;
                choice.notes.push_back("a host heap is mirrored; the mirror is refreshed before every bind");
            }
            break;
        case DescriptorStrategy::ShadowBindTime:
        default:
            choice.effective = DescriptorStrategy::ShadowBindTime;
            choice.notes.push_back("every descriptor is rebuilt at bind time, which is the one place the CBV "
                                   "rules can be applied to all of them");
            break;
    }
    return choice;
}

DescriptorHeapClass HeapClassOf(DescriptorKind kind) {
    switch (kind) {
        case DescriptorKind::Sampler:
            return DescriptorHeapClass::Samplers;
        case DescriptorKind::RenderTargetView:
            return DescriptorHeapClass::RenderTargets;
        case DescriptorKind::DepthStencilView:
            return DescriptorHeapClass::DepthStencils;
        default:
            return DescriptorHeapClass::Views;
    }
}

std::string_view DescriptorKindName(DescriptorKind kind) {
    switch (kind) {
        case DescriptorKind::ConstantBufferView: return "cbv";
        case DescriptorKind::BufferShaderResource: return "buffer-srv";
        case DescriptorKind::TextureShaderResource: return "texture-srv";
        case DescriptorKind::BufferUnorderedAccess: return "buffer-uav";
        case DescriptorKind::TextureUnorderedAccess: return "texture-uav";
        case DescriptorKind::Sampler: return "sampler";
        case DescriptorKind::RenderTargetView: return "rtv";
        case DescriptorKind::DepthStencilView: return "dsv";
    }
    return "unknown";
}

HeapPlan PlanDescriptorHeap(DescriptorStrategy strategy, DescriptorKind kind, bool shader_visible) {
    HeapPlan plan;
    plan.heap_class = HeapClassOf(kind);
    const bool can_be_shader_visible =
        plan.heap_class == DescriptorHeapClass::Views || plan.heap_class == DescriptorHeapClass::Samplers;
    plan.shader_visible = shader_visible && can_be_shader_visible;
    plan.separate_from_view_heap = plan.heap_class == DescriptorHeapClass::Samplers;
    plan.needs_mirror = strategy == DescriptorStrategy::RealHeapPlusMirror;
    plan.needs_scratch_heap = strategy == DescriptorStrategy::ShadowBindTime && plan.shader_visible;
    // A render target or depth view is consumed by CPU handle on the command
    // list: it never needs a shader-visible copy.
    return plan;
}

std::string_view HandleCaseName(HandleCase which) {
    switch (which) {
        case HandleCase::KnownHeap: return "known-heap";
        case HandleCase::HandBuiltTable: return "hand-built-table";
        case HandleCase::Unmapped: return "unmapped";
    }
    return "unknown";
}

HandleResolution ResolveHandle(std::uint64_t address, const std::vector<HeapRegion>& regions) {
    for (std::size_t i = 0; i < regions.size(); ++i) {
        const HeapRegion& region = regions[i];
        if (address < region.base || address >= region.base + region.size) continue;

        HandleResolution out;
        out.region = i;
        if (region.console_increment == 0) {
            out.which = HandleCase::Unmapped;
            out.diagnostic = "the address is inside a tracked region whose console increment was never measured; "
                             "no index can be derived from it";
            return out;
        }
        const std::uint64_t offset = address - region.base;
        if (offset % region.console_increment != 0) {
            out.which = HandleCase::Unmapped;
            out.diagnostic = "the address is inside a tracked region but not on a descriptor boundary; "
                             "the region's console increment does not divide the offset";
            return out;
        }
        out.index = offset / region.console_increment;
        out.which = region.heap_object ? HandleCase::KnownHeap : HandleCase::HandBuiltTable;
        return out;
    }

    HandleResolution out;
    out.which = HandleCase::Unmapped;
    out.diagnostic = "the address is not inside any region the runner tracks; it is a diagnostic, not a crash";
    return out;
}

CbvTranslation TranslateConstantBufferView(const CbvRequest& request) {
    CbvTranslation out;
    const std::uint64_t alignment = request.required_alignment == 0 ? 1u : request.required_alignment;

    if (request.title_buffer_location < request.title_resource_base) {
        out.diagnostic = "the view's address is below the allocation it is supposed to belong to";
        return out;
    }
    const std::uint64_t offset = request.title_buffer_location - request.title_resource_base;
    if (offset >= request.pc_resource_size) {
        out.diagnostic = "the view's address falls past the end of the translated resource";
        return out;
    }
    if (offset % alignment != 0 || request.pc_resource_gpu_va % alignment != 0) {
        out.diagnostic = "the view is not aligned to the host's constant-buffer placement alignment";
        return out;
    }
    if (request.requested_size == 0) {
        out.diagnostic = "a constant buffer view with no size cannot be created";
        return out;
    }

    std::uint64_t size = request.requested_size;
    const std::uint64_t available = request.pc_resource_size - offset;
    if (size > available) {
        size = available;
        out.clamped = true;
    }
    size = (size / alignment) * alignment;
    if (size == 0) {
        out.diagnostic = "the clamped view size is zero; the resource has no room left for the view";
        return out;
    }

    out.ok = true;
    out.offset = offset;
    out.size = static_cast<std::uint32_t>(size);
    // The host address is the resource's own, never the title's. This is the
    // rule that keeps the CBV off the INVALID_CALL path of E4 section 6.
    out.location = request.pc_resource_gpu_va + offset;
    if (out.clamped) {
        out.diagnostic = "the view's size ran past the end of the resource and was clamped to its last alignment unit";
    }
    return out;
}

bool LoudOnce::FirstSeen(const std::string& key) {
    std::uint64_t& count = counts_[key];
    ++count;
    return count == 1;
}

std::uint64_t LoudOnce::Count(const std::string& key) const {
    const auto it = counts_.find(key);
    return it == counts_.end() ? 0 : it->second;
}

// ---------------------------------------------------------------------------
// 6. Shader translation
// ---------------------------------------------------------------------------

std::string_view ShaderStageName(ShaderStage stage) {
    switch (stage) {
        case ShaderStage::Vertex: return "vs";
        case ShaderStage::Hull: return "hs";
        case ShaderStage::Domain: return "ds";
        case ShaderStage::Geometry: return "gs";
        case ShaderStage::Pixel: return "ps";
        case ShaderStage::Compute: return "cs";
        case ShaderStage::Amplification: return "as";
        case ShaderStage::Mesh: return "ms";
    }
    return "unknown";
}

std::vector<ChunkInfo> ParseDxbcChunks(ShaderBlob container) {
    std::vector<ChunkInfo> chunks;
    if (container.empty() || container.size < 32) return chunks;
    const std::uint8_t* p = container.data;
    if (std::memcmp(p, "DXBC", 4) != 0) return chunks;

    const std::uint32_t total = ReadU32(p + 24);
    const std::uint32_t count = ReadU32(p + 28);
    if (total > container.size || count == 0 || count > 64) return chunks;

    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t offset_at = 32 + static_cast<std::size_t>(i) * 4;
        if (offset_at + 4 > total) return chunks;
        const std::uint32_t chunk_at = ReadU32(p + offset_at);
        if (static_cast<std::uint64_t>(chunk_at) + 8 > total) return chunks;
        ChunkInfo info;
        for (int c = 0; c < 4; ++c) {
            const char ch = static_cast<char>(p[chunk_at + static_cast<std::uint32_t>(c)]);
            info.fourcc.push_back(ch == '\0' ? ' ' : ch);
        }
        info.size = ReadU32(p + chunk_at + 4);
        info.offset = chunk_at + 8;
        if (static_cast<std::uint64_t>(info.offset) + info.size > total) return chunks;
        chunks.push_back(info);
    }
    return chunks;
}

ShaderModule IntegrateTranslatedShader(const ShaderIntegrationRequest& request) {
    ShaderModule module;
    module.stage = request.stage;
    module.entry_point = request.entry_point;
    module.dxil_version = request.dxil_version;

    if (request.dxil.empty()) {
        module.diagnostics.push_back("no DXIL blob was handed to the translation");
        return module;
    }
    if (request.dxil.size >= 4 && std::memcmp(request.dxil.data, "BC\xC0\xDE", 4) == 0) {
        module.diagnostics.push_back(
            "the translator returned raw LLVM bitcode; it must be wrapped as a DXIL program and placed in a "
            "DXBC container before the host sees it");
        return module;
    }
    if (request.dxil.size < 4 || std::memcmp(request.dxil.data, "DXBC", 4) != 0) {
        module.diagnostics.push_back("the blob is not a DXBC container");
        return module;
    }

    const std::vector<ChunkInfo> chunks = ParseDxbcChunks(request.dxil);
    std::string parts;
    bool has_dxil = false;
    for (const ChunkInfo& chunk : chunks) {
        if (!parts.empty()) parts += ",";
        parts += chunk.fourcc;
        if (chunk.fourcc == "DXIL") has_dxil = true;
    }
    if (chunks.empty()) {
        module.diagnostics.push_back("the container's chunk table could not be read");
        return module;
    }
    if (!has_dxil) {
        module.diagnostics.push_back("the container has no DXIL part (parts seen: " + parts + ")");
        return module;
    }
    if (request.entry_point.empty()) {
        module.diagnostics.push_back("the program names no entry point");
        return module;
    }
    if (request.entry_point.size() > 128 ||
        request.entry_point.find_first_of(" \t\r\n") != std::string::npos) {
        module.diagnostics.push_back("the entry point is not a plain shader entry name");
        return module;
    }
    if (request.dxil_version == 0) {
        module.diagnostics.push_back("the translator reported no DXIL version");
        return module;
    }

    module.ok = true;
    module.bytecode = request.dxil;
    module.diagnostics.push_back("the container is forwarded unchanged; it is what a D3D12_SHADER_BYTECODE carries");
    return module;
}

BindingLayout PlanBindings(const std::vector<DescriptorKind>& bindings) {
    BindingLayout layout;
    for (DescriptorKind kind : bindings) {
        switch (HeapClassOf(kind)) {
            case DescriptorHeapClass::Samplers:
                layout.samplers.push_back(kind);
                break;
            case DescriptorHeapClass::Views:
                layout.views.push_back(kind);
                break;
            default:
                // A render target or depth view is not a shader binding.
                break;
        }
    }
    layout.needs_view_heap = !layout.views.empty();
    layout.needs_sampler_heap = !layout.samplers.empty();
    return layout;
}

// ---------------------------------------------------------------------------
// 7. Extended console slots, rectangle lists and the bottom of the pipe
// ---------------------------------------------------------------------------

std::string_view SampleMaskActionName(SampleMaskAction action) {
    switch (action) {
        case SampleMaskAction::Keep: return "Keep";
        case SampleMaskAction::BindVariant: return "BindVariant";
        case SampleMaskAction::Drop: return "Drop";
    }
    return "Unknown";
}

SampleMaskPlan PlanSampleMaskOverride(const SampleMaskRequest& request) {
    SampleMaskPlan plan;
    // A target has one to 32 samples, and a count outside that is a state the
    // host would have refused, so the mask names bits that cannot exist.
    if (request.sample_count == 0 || request.sample_count > kMaxRasterizerSamples) {
        plan.action = SampleMaskAction::Drop;
        plan.diagnostic = "a sample mask for a sample count of " +
                          std::to_string(request.sample_count) + " cannot be bound";
        return plan;
    }
    const std::uint32_t covered =
        request.sample_count == kMaxRasterizerSamples
            ? kFullSampleMask
            : ((1u << request.sample_count) - 1u);
    plan.mask = request.mask & covered;
    // A bit for a sample the target does not have is not a sample the draw can
    // cover, so it is dropped rather than carried to a state that has no field
    // for it. The plan says so once, because the title asked for it.
    if (plan.mask != request.mask) {
        plan.bits_dropped = true;
        plan.diagnostic = "the sample mask named samples this target does not have";
    }
    if (!request.pixel_shader_present) {
        plan.action = SampleMaskAction::Drop;
        plan.diagnostic = "a state with no pixel shader carries no mask to override";
        return plan;
    }
    if (plan.mask == covered) {
        // The state the draw runs under already covers every sample it has, so
        // there is nothing to bind and the draw keeps its own mask.
        plan.action = SampleMaskAction::Keep;
        plan.diagnostic.clear();
        return plan;
    }
    plan.action = SampleMaskAction::BindVariant;
    return plan;
}

std::string_view DerivedPipelineActionName(DerivedPipelineAction action) {
    switch (action) {
        case DerivedPipelineAction::ReuseBase: return "ReuseBase";
        case DerivedPipelineAction::RebuildFromBase: return "RebuildFromBase";
        case DerivedPipelineAction::Refuse: return "Refuse";
    }
    return "Unknown";
}

DerivedPipelinePlan PlanDerivedPipelineState(const DerivedPipelineRequest& request) {
    DerivedPipelinePlan plan;
    // The hint is not part of any PC pipeline state, so it is noted whatever the
    // rest of the call does. A title that asks for it still gets a state.
    plan.depth_acceleration_ignored = request.requests_depth_acceleration;
    if (!request.has_base) {
        plan.action = DerivedPipelineAction::Refuse;
        plan.diagnostic = "a derived state without the base it derives from";
        return plan;
    }
    if (request.overridden_states == 0) {
        // Nothing but the hint differs: the base object is the state the title
        // asked for, and handing it back keeps the two from splitting.
        plan.action = DerivedPipelineAction::ReuseBase;
        return plan;
    }
    if (!request.base_description_kept) {
        plan.action = DerivedPipelineAction::Refuse;
        plan.diagnostic =
            "the base state's description was not kept, so there is nothing to rebuild it from";
        return plan;
    }
    plan.action = DerivedPipelineAction::RebuildFromBase;
    return plan;
}

UploadMemoryPlan PlanUploadMemory(const UploadMemoryRequest& request) {
    UploadMemoryPlan plan;
    if (request.bytes == 0) {
        plan.diagnostic = "an upload of no bytes has no slice to hand out";
        return plan;
    }
    std::uint64_t alignment = request.alignment != 0 ? request.alignment : kUploadMemoryAlignment;
    if ((alignment & (alignment - 1)) != 0) {
        plan.diagnostic = "an upload alignment of " + std::to_string(alignment) +
                          " is not a power of two";
        return plan;
    }
    // The console's ring alignment is below the host's placement alignment, and
    // a slice the host would refuse to place is not a slice.
    if (alignment < kUploadMemoryAlignment) alignment = kUploadMemoryAlignment;
    plan.alignment = alignment;
    const std::uint64_t rounded = (request.bytes + alignment - 1) / alignment * alignment;
    if (rounded < request.bytes) {
        plan.diagnostic = "the aligned size of the request does not fit in 64 bits";
        return plan;
    }
    if (request.has_slice && rounded <= request.remaining_bytes) {
        plan.ok = true;
        plan.reuse_slice = true;
        return plan;
    }
    plan.ok = true;
    plan.size = rounded;
    return plan;
}

std::string_view ConsolePrimitiveTopologyName(ConsolePrimitiveTopology topology) {
    switch (topology) {
        case ConsolePrimitiveTopology::TriangleList: return "TriangleList";
        case ConsolePrimitiveTopology::RectangleList: return "RectangleList";
        case ConsolePrimitiveTopology::QuadList: return "QuadList";
    }
    return "Unknown";
}

std::string_view RectListActionName(RectListAction action) {
    switch (action) {
        case RectListAction::Forward: return "Forward";
        case RectListAction::SubstituteStrip: return "SubstituteStrip";
        case RectListAction::ExpandQuads: return "ExpandQuads";
        case RectListAction::Refuse: return "Refuse";
    }
    return "Unknown";
}

void BuildRectListIndices(std::uint32_t quad_count, std::uint32_t first_vertex,
                          std::vector<std::uint32_t>& out) {
    out.clear();
    if (quad_count == 0) return;
    out.reserve(static_cast<std::size_t>(quad_count) * kRectListIndicesPerQuad);
    for (std::uint32_t quad = 0; quad < quad_count; ++quad) {
        const std::uint32_t base = first_vertex + quad * kRectListVerticesPerQuad;
        // The two triangles of the quad's four vertices, in the same winding a
        // four-vertex triangle strip builds: (0,1,2) and (2,1,3).
        out.push_back(base + 0u);
        out.push_back(base + 1u);
        out.push_back(base + 2u);
        out.push_back(base + 2u);
        out.push_back(base + 1u);
        out.push_back(base + 3u);
    }
}

RectListPlan PlanRectListDraw(const RectListDraw& draw) {
    RectListPlan plan;
    if (draw.topology == ConsolePrimitiveTopology::TriangleList) {
        plan.action = RectListAction::Forward;
        return plan;
    }
    // A rectangle list and a quad list both name four vertices for one closed
    // quad. A single quad is still the two triangles a four-vertex triangle
    // strip builds, so the draw is issued with that topology and no vertex is
    // read twice, no shader is added and no vertex is renumbered. More than one
    // quad cannot be served by one strip: without primitive restart the strip
    // connects quad i to quad i+1 with a triangle neither quad names.
    plan.host_topology = HostTopology::TriangleStrip;
    if (draw.instance_count == 0) {
        // A draw of no instances assembles nothing, so there is nothing to
        // substitute and nothing to refuse.
        plan.action = RectListAction::Forward;
        plan.host_topology = HostTopology::TriangleList;
        return plan;
    }
    if (draw.vertex_count == 0) {
        plan.action = RectListAction::Refuse;
        plan.diagnostic = "a rectangle list of no rectangles";
        return plan;
    }
    if ((draw.vertex_count % kRectListVerticesPerQuad) != 0) {
        plan.action = RectListAction::Refuse;
        plan.diagnostic = "a rectangle list of " + std::to_string(draw.vertex_count) +
                          " vertices names part of a rectangle";
        return plan;
    }
    const std::uint64_t quad_count = draw.vertex_count / kRectListVerticesPerQuad;
    // Issue #1077: the expansion names six indices per quad in 32-bit index
    // arithmetic. A list whose expansion would not fit that range is refused
    // rather than wrapped into indices that name the wrong vertices.
    if (quad_count > 0xFFFFFFFFull / kRectListIndicesPerQuad) {
        plan.action = RectListAction::Refuse;
        plan.diagnostic = "a rectangle list of " + std::to_string(draw.vertex_count) +
                          " vertices is too large to expand into 32-bit indices";
        return plan;
    }
    plan.quad_count = static_cast<std::uint32_t>(quad_count);
    plan.index_count = plan.quad_count * kRectListIndicesPerQuad;
    plan.expansion_draw_count = plan.quad_count;
    if (quad_count == 1u && !draw.pipeline_has_geometry_shader) {
        plan.action = RectListAction::SubstituteStrip;
        return plan;
    }
    // Issue #1077: more than one quad, or a pipeline that brings its own
    // geometry shader. The explicit expansion names two triangles per quad over
    // that quad's own four vertices, so quad i is never connected to quad i+1
    // and a guest geometry shader sees the quad's own triangles rather than one
    // long strip. The shim issues the expansion as one four-vertex strip draw
    // per quad, which builds the same two triangles per quad without an index
    // buffer, so the host assembler stays a triangle strip and the expansion
    // draw count says how many of them are recorded.
    plan.action = RectListAction::ExpandQuads;
    plan.host_topology = HostTopology::TriangleStrip;
    return plan;
}

std::string_view BottomOfPipeOpName(BottomOfPipeOp op) {
    switch (op) {
        case BottomOfPipeOp::Write32: return "Write32";
        case BottomOfPipeOp::Write64: return "Write64";
        case BottomOfPipeOp::Wait32: return "Wait32";
        case BottomOfPipeOp::Wait64: return "Wait64";
        case BottomOfPipeOp::Timestamp: return "Timestamp";
    }
    return "Unknown";
}

void BottomOfPipeFences::Arm(std::uint64_t address, std::uint64_t value, BottomOfPipeFence fence) {
    armed_[address][value] = fence;
}

bool BottomOfPipeFences::Lookup(std::uint64_t address,
                                std::uint64_t value,
                                BottomOfPipeFence* fence) const {
    const auto address_it = armed_.find(address);
    if (address_it == armed_.end()) return false;
    const auto value_it = address_it->second.find(value);
    if (value_it == address_it->second.end()) return false;
    if (fence) *fence = value_it->second;
    return true;
}

BottomOfPipePlan PlanBottomOfPipe(const std::vector<BottomOfPipeCommand>& commands,
                                  const BottomOfPipeFences& fences) {
    BottomOfPipePlan plan;
    for (const BottomOfPipeCommand& command : commands) {
        const bool is_wait = command.op == BottomOfPipeOp::Wait32 || command.op == BottomOfPipeOp::Wait64;
        if (command.address == 0) {
            plan.refused += 1;
            plan.notes.push_back(std::string(BottomOfPipeOpName(command.op)) +
                                 " on no address is dropped");
            continue;
        }
        if (!command.address_resolves) {
            // The host can only write or wait on memory it owns, and a guess at
            // what an unknown address names would corrupt it.
            plan.refused += 1;
            plan.notes.push_back(std::string(BottomOfPipeOpName(command.op)) +
                                 " on an address the runner does not own is dropped");
            continue;
        }
        if (is_wait) {
            BottomOfPipeFence fence;
            if (!fences.Lookup(command.address, command.value, &fence)) {
                plan.refused += 1;
                plan.notes.push_back(std::string(BottomOfPipeOpName(command.op)) +
                                     " on a value no write armed would never complete, and is dropped");
                continue;
            }
            plan.waits.push_back(command);
            continue;
        }
        if (command.op == BottomOfPipeOp::Timestamp) {
            plan.timestamps += 1;
            plan.writes.push_back(command);
            continue;
        }
        if (command.op == BottomOfPipeOp::Write32 && (command.value >> 32) != 0) {
            // A 32-bit write of a wider value keeps its low word, which is what
            // the console's copy does with the bytes it is given.
            plan.truncated += 1;
            BottomOfPipeCommand truncated = command;
            truncated.value &= 0xFFFFFFFFull;
            plan.writes.push_back(truncated);
            continue;
        }
        plan.writes.push_back(command);
    }
    return plan;
}

// ---------------------------------------------------------------------------
// F43: the out-of-line command-list header
// ---------------------------------------------------------------------------
// A console list writes a recorded command into its own packet buffer while the
// buffer has room, and calls the vtable slot when it does not. Both halves of
// that test are read from the proxy header, so a runner that only implements the
// COM methods has to make sure no room is ever reported: the device says
// commands are out of line, and the cursor has already reached the end pointer.
//
// A pointer that names nothing counts as no room, because a fast path that would
// have to dereference it to learn its length cannot run either. That is the
// state a proxy of this tree holds; the flag alone answers false first, so the
// two conditions fail independently.
bool InlinePacketAllowed(bool out_of_line, const std::uint8_t* put,
                         const std::uint8_t* limit) {
    if (out_of_line) return false;
    if (put == nullptr || limit == nullptr) return false;
    return put < limit;
}

// ---------------------------------------------------------------------------
// F44: bulk descriptor copies through the mirror, and table indirection
// ---------------------------------------------------------------------------

std::string_view CopyRunRuleName(CopyRunRule rule) {
    switch (rule) {
        case CopyRunRule::Direct: return "direct";
        case CopyRunRule::StagePerDescriptor: return "stage-per-descriptor";
        case CopyRunRule::Refused: return "refused";
    }
    return "refused";
}

namespace {

// The span a console handle address falls inside, or kInvalidSpan. A span with
// no console increment names no descriptor at all, so it is skipped rather than
// divided by.
std::size_t FindSpan(std::uint64_t address, const std::vector<DescriptorHeapSpan>& spans) {
    for (std::size_t i = 0; i < spans.size(); ++i) {
        const DescriptorHeapSpan& span = spans[i];
        if (span.console_increment == 0u || span.size == 0u) continue;
        if (address >= span.base && address < span.base + span.size) return i;
    }
    return kInvalidSpan;
}

// Resolves one run against the spans. A run that runs past the end of a
// mirrored span is refused, because the descriptors past the end are not ones
// the mirror placed and copying them would read host memory the title never
// wrote. A run of no descriptors names nothing and is not a refusal: D3D12
// copies nothing for it, and the stream walk below produces no segment for it.
CopyRunPlan ResolveCopyRun(std::uint64_t start, std::uint32_t count,
                           const std::vector<DescriptorHeapSpan>& spans) {
    CopyRunPlan run;
    run.count = count;
    const std::size_t span = FindSpan(start, spans);
    if (span == kInvalidSpan) {
        // Host memory: a heap the host made whole hands the title its own CPU
        // start, so this handle is already the address the copy writes.
        run.rule = CopyRunRule::Direct;
        return run;
    }
    const DescriptorHeapSpan& s = spans[span];
    const std::uint64_t first_slot = (start - s.base) / s.console_increment;
    const std::uint64_t slots = s.size / s.console_increment;
    if (first_slot + count > slots) {
        run.rule = CopyRunRule::Refused;
        run.span = span;
        run.first_slot = first_slot;
        run.diagnostic = "the run of " + std::to_string(count) +
                         " descriptors starts at slot " + std::to_string(first_slot) +
                         " but its span holds " + std::to_string(slots);
        return run;
    }
    run.span = span;
    run.first_slot = first_slot;
    // A mirrored heap's host slots are not the console's order, so a run from it
    // is placed by the mirror descriptor by descriptor; a run of host memory is
    // the host's own order and goes to the copy whole.
    run.rule = s.mirrored ? CopyRunRule::StagePerDescriptor : CopyRunRule::Direct;
    return run;
}

}  // namespace

BulkCopyPlan PlanBulkDescriptorCopy(std::uint32_t num_dst_runs,
                                    const std::uint64_t* dst_starts,
                                    const std::uint32_t* dst_sizes,
                                    std::uint32_t num_src_runs,
                                    const std::uint64_t* src_starts,
                                    const std::uint32_t* src_sizes,
                                    std::uint32_t type_raw,
                                    const std::vector<DescriptorHeapSpan>& spans) {
    BulkCopyPlan plan;
    // The console's copy type names nothing the host knows past its three heap
    // types, so a value of four or more is CBV_SRV_UAV, which is the clamp the
    // shim applies to every heap type it is handed.
    plan.host_type = type_raw >= 4u ? 0u : type_raw;

    // A null size array names one descriptor per run, which is what D3D12 reads
    // it as.
    const auto run_size = [](const std::uint32_t* sizes, std::uint32_t index) {
        return sizes ? sizes[index] : 1u;
    };

    // D3D12 reads the destination runs as one stream of descriptors and the
    // source runs as another, then copies the two against each other: the run
    // counts need not match, only the total number of descriptors on each side.
    std::uint64_t dst_total = 0;
    std::uint64_t src_total = 0;
    for (std::uint32_t i = 0; i < num_dst_runs; ++i) dst_total += run_size(dst_sizes, i);
    for (std::uint32_t i = 0; i < num_src_runs; ++i) src_total += run_size(src_sizes, i);
    if (dst_total != src_total) {
        plan.any_refused = true;
        plan.diagnostic = "the copy names " + std::to_string(dst_total) +
                          " destination descriptors and " + std::to_string(src_total) +
                          " source descriptors, and a bulk copy moves as many of one as of the other";
        return plan;
    }

    // Every run is resolved before any of it is copied: a call one run cannot be
    // answered for is refused whole rather than half translated.
    std::vector<CopyRunPlan> dst_runs;
    std::vector<CopyRunPlan> src_runs;
    dst_runs.reserve(num_dst_runs);
    src_runs.reserve(num_src_runs);
    for (std::uint32_t i = 0; i < num_dst_runs; ++i) {
        dst_runs.push_back(ResolveCopyRun(dst_starts ? dst_starts[i] : 0u,
                                          run_size(dst_sizes, i), spans));
        if (dst_runs.back().rule == CopyRunRule::Refused) {
            plan.any_refused = true;
            plan.diagnostic = dst_runs.back().diagnostic;
        }
    }
    for (std::uint32_t i = 0; i < num_src_runs; ++i) {
        src_runs.push_back(ResolveCopyRun(src_starts ? src_starts[i] : 0u,
                                          run_size(src_sizes, i), spans));
        if (src_runs.back().rule == CopyRunRule::Refused) {
            plan.any_refused = true;
            if (plan.diagnostic.empty()) plan.diagnostic = src_runs.back().diagnostic;
        }
    }
    if (plan.any_refused) {
        plan.diagnostic += "\nthe whole copy is refused: a partly translated copy leaves half a heap written";
        return plan;
    }

    // Walk the two streams together, one segment per stretch where they line up.
    std::size_t di = 0;
    std::size_t si = 0;
    std::uint64_t dst_used = 0;
    std::uint64_t src_used = 0;
    while (di < dst_runs.size() && si < src_runs.size()) {
        const std::uint64_t dst_left = dst_runs[di].count - dst_used;
        const std::uint64_t src_left = src_runs[si].count - src_used;
        // A run of no descriptors takes part in nothing, so it is stepped over
        // rather than being refused: D3D12 copies nothing for it.
        if (dst_left == 0u) {
            ++di;
            dst_used = 0;
            continue;
        }
        if (src_left == 0u) {
            ++si;
            src_used = 0;
            continue;
        }
        const std::uint64_t count = dst_left < src_left ? dst_left : src_left;
        CopySegment segment;
        segment.dst_run = di;
        segment.src_run = si;
        segment.dst_offset = dst_used;
        segment.src_offset = src_used;
        segment.count = count;
        segment.dst_rule = dst_runs[di].rule;
        segment.src_rule = src_runs[si].rule;
        segment.dst_span = dst_runs[di].span;
        segment.src_span = src_runs[si].span;
        if (segment.staged()) plan.needs_staging = true;
        plan.segments.push_back(segment);
        dst_used += count;
        src_used += count;
        if (dst_used == dst_runs[di].count) {
            ++di;
            dst_used = 0;
        }
        if (src_used == src_runs[si].count) {
            ++si;
            src_used = 0;
        }
    }
    return plan;
}

TableIndirectionPlan PlanTableIndirection(std::uint32_t slot_count, std::uint32_t slot_bytes,
                                          std::uint32_t console_parameters) {
    TableIndirectionPlan plan;
    if (slot_count == 0u) {
        plan.diagnostic = "a bindless table of no slots has no indirection";
        return plan;
    }
    // The two descriptor sizes a console table is built from. Anything else is
    // not a table this metadata describes, and stating a shift for it would tell
    // a shader to index memory that is not there.
    if (slot_bytes != 32u && slot_bytes != 64u) {
        plan.diagnostic = "a table of " + std::to_string(slot_bytes) +
                          "-byte descriptors names no descriptor size the runner knows";
        return plan;
    }
    const std::uint32_t alignment_shift = slot_bytes == 64u ? 6u : 5u;
    plan.slots.reserve(slot_count);
    for (std::uint32_t i = 0; i < slot_count; ++i) {
        TableSlotMetadata slot;
        slot.alignment_shift = alignment_shift;
        // A shader indexes a table by descriptor, so two entries are one
        // descriptor apart. Nothing here names an acceleration structure: which
        // slot does is a property of the table the title built, not of the
        // metadata, so every slot starts clear of that marker.
        slot.stride = slot_bytes;
        slot.rtas_structure_marker = false;
        plan.slots.push_back(slot);
    }
    // Issue #772: the metadata parameter sits after the console's own
    // parameters, so the console's slot order and every index the title uses
    // stay where they were.
    plan.root_parameter = console_parameters;
    plan.ok = true;
    return plan;
}

std::vector<std::uint32_t> EncodeTableIndirectionMetadata(const TableIndirectionPlan& plan) {
    std::vector<std::uint32_t> words;
    if (!plan.ok) {
        return words;
    }
    words.reserve(static_cast<std::size_t>(plan.slots.size()) * kTableIndirectionWordsPerSlot);
    for (const TableSlotMetadata& slot : plan.slots) {
        words.push_back(slot.alignment_shift);
        words.push_back(slot.stride);
        words.push_back(slot.rtas_structure_marker ? 1u : 0u);
    }
    return words;
}

// ---------------------------------------------------------------------------
// F71: cross-dimension SRVs, console-only formats and derived pipeline states
// ---------------------------------------------------------------------------
//
// The rules, in the order a call meets them:
//
//  * a 3D resource viewed as a 2D array keeps its slices as W offsets: the
//    desktop refuses a 2DArray view of a 3D resource, and the console's 2D
//    slice `s` of mip `m` is the 3D view's mip `m` at W offset `s`, one
//    slice deep. A plain 2D view of a 3D resource is the same with slice 0
//    and depth 1 - the console's own semantic for "the top slice".
//  * a 2D resource viewed as 1D keeps its mip range: the desktop refuses a
//    1D view of a 2D resource, and the mip fields carry over one to one.
//  * a view whose dimension already matches the resource passes through
//    untouched, whatever its format: this layer translates shape, not taste.
//  * `B5G6R5` has no alpha channel on the desktop but the console's titles
//    read one and expect it to be 1, so the view maps the fourth shader
//    component to a forced 1 and keeps the format.
//  * a depth-stencil plane slice names one plane of the resource: plane 0 is
//    the depth plane's own view format, plane 1 the stencil plane's, which
//    is the form the desktop requires a plane view to take.

SrvTranslationPlan PlanSrvTranslation(const SrvTranslationRequest& request) {
    SrvTranslationPlan plan;
    plan.view_dimension = request.view_dimension;
    plan.view_format = request.view_format;
    for (int i = 0; i < 4; ++i) {
        plan.component_mapping[i] = request.component_mapping[i];
    }

    // The format rules first: they compose with the shape rules, and a view
    // the shape accepts may still need its alpha pinned.
    if (request.view_format == kFormatB5G6R5Unorm) {
        // The console's 16-bit B5G6R5 reads alpha as 1; the desktop's has no
        // fourth channel at all, so the mapping pins it.
        plan.component_mapping[3] = SrvComponentMapping::ForceValue1;
        plan.note = "B5G6R5 alpha pinned to 1";
    }
    const StencilPlanePlan stencil =
        PlanStencilPlaneSrvFormat(request.resource_format, request.view_format,
                                  request.view_plane_slice);
    if (stencil.apply) {
        plan.view_format = stencil.view_format;
        if (plan.note.empty()) {
            plan.note = stencil.note;
        } else {
            plan.note += "; " + stencil.note;
        }
    }

    const bool shape_matches =
        (request.resource_dimension == ResourceDimension::Texture3D &&
         request.view_dimension == SrvDimension::Texture3D) ||
        (request.resource_dimension == ResourceDimension::Texture2D &&
         (request.view_dimension == SrvDimension::Texture2D ||
          request.view_dimension == SrvDimension::Texture2DArray ||
          request.view_dimension == SrvDimension::Texture2DMS ||
          request.view_dimension == SrvDimension::Texture2DMSArray ||
          request.view_dimension == SrvDimension::TextureCube ||
          request.view_dimension == SrvDimension::TextureCubeArray)) ||
        (request.resource_dimension == ResourceDimension::Texture1D &&
         (request.view_dimension == SrvDimension::Texture1D ||
          request.view_dimension == SrvDimension::Texture1DArray)) ||
        (request.resource_dimension == ResourceDimension::Buffer &&
         request.view_dimension == SrvDimension::Buffer);

    if (shape_matches) {
        plan.action = plan.note.empty() ? SrvTranslationAction::Forward
                                        : SrvTranslationAction::Translate;
        return plan;
    }

    if (request.resource_dimension == ResourceDimension::Texture3D) {
        // A 3D resource is only ever a 3D view on the desktop; the console's
        // 2D (array) view of one is rewritten into the 3D view whose W span
        // is the slices the 2D form named.
        if (request.view_dimension != SrvDimension::Texture2D &&
            request.view_dimension != SrvDimension::Texture2DArray) {
            plan.action = SrvTranslationAction::Refuse;
            plan.note = "a 3D resource viewed as dimension " +
                        std::to_string(static_cast<std::uint32_t>(request.view_dimension)) +
                        " has no host equivalent";
            return plan;
        }
        plan.action = SrvTranslationAction::Translate;
        plan.view_dimension = SrvDimension::Texture3D;
        plan.mip_slice = request.view_mip_slice;
        plan.first_w_slice =
            request.view_dimension == SrvDimension::Texture2DArray ? request.view_array_slice : 0;
        plan.w_size =
            request.view_dimension == SrvDimension::Texture2DArray ? request.view_array_size : 1;
        plan.note += plan.note.empty() ? "" : "; ";
        plan.note +=
            "the desktop 3D view reads the whole W extent of the mip it names, so the slice "
            "selection is a documented gap";
        if (plan.first_w_slice >= request.resource_depth_or_array_size) {
            plan.action = SrvTranslationAction::Refuse;
            plan.note = "the 2D slice named is past the 3D resource's depth";
            plan.view_dimension = request.view_dimension;
            return plan;
        }
        if (plan.first_w_slice + plan.w_size > request.resource_depth_or_array_size) {
            plan.w_size = request.resource_depth_or_array_size - plan.first_w_slice;
            plan.note += plan.note.empty() ? "" : "; ";
            plan.note += "W span clamped to the resource's depth";
        }
        return plan;
    }

    if (request.resource_dimension == ResourceDimension::Texture2D &&
        request.view_dimension == SrvDimension::Texture1D) {
        // A 2D resource is only ever a 2D-family view on the desktop; the
        // console's 1D view of one keeps its mip range in the 2D form.
        plan.action = SrvTranslationAction::Translate;
        plan.view_dimension = SrvDimension::Texture2D;
        plan.mip_slice = request.view_mip_slice;
        plan.note += plan.note.empty() ? "" : "; ";
        plan.note += "1D view of a 2D resource rewritten as 2D";
        return plan;
    }

    plan.action = SrvTranslationAction::Refuse;
    plan.note = "a view of dimension " +
                std::to_string(static_cast<std::uint32_t>(request.view_dimension)) +
                " on a resource of dimension " +
                std::to_string(static_cast<std::uint32_t>(request.resource_dimension)) +
                " has no host equivalent";
    return plan;
}

std::uint32_t PlanRenderTargetResourceFormat(std::uint32_t console_format, std::string& note) {
    note.clear();
    if (console_format == kFormatR9G9B9E5SharedExp) {
        // The console renders to R9G9B9E5; the desktop refuses an RTV on it.
        // The stand-in is the other 32-bit shared-format colour surface the
        // host does render to, and the precision move is the cost of the
        // stand-in, so it is named here and in the run log.
        note = "R9G9B9E5 render target served as R11G11B10_FLOAT (the stand-in)";
        return kFormatR11G11B10Float;
    }
    return console_format;
}

StencilPlanePlan PlanStencilPlaneSrvFormat(std::uint32_t resource_format,
                                           std::uint32_t requested_format,
                                           std::uint32_t plane_slice) {
    StencilPlanePlan plan;
    if (plane_slice == 0) {
        return plan;
    }
    // The plane-1 (stencil) view format of each combined depth-stencil
    // family. Plane 0 keeps the family's own depth view format, which is what
    // the resource already names; only the stencil plane needs the rewrite.
    std::uint32_t stencil_format = 0;
    const char* family = "";
    if (resource_format == kFormatD32FloatS8X24Uint || resource_format == kFormatR32FloatX8X24Typeless) {
        stencil_format = kFormatX32TypelessG8X24Uint;
        family = "D32S8";
    } else if (resource_format == kFormatD24UnormS8Uint || resource_format == kFormatR24UnormX8Typeless) {
        stencil_format = kFormatX24TypelessG8Uint;
        family = "D24S8";
    } else {
        return plan;
    }
    if (requested_format == stencil_format) {
        return plan;
    }
    plan.apply = true;
    plan.view_format = stencil_format;
    plan.note = std::string("stencil plane of a ") + family +
                " resource viewed as its X-typeless stencil format";
    return plan;
}

std::uint32_t EncodeSrvComponentMapping(const SrvComponentMapping (&mapping)[4]) {
    // The host's own encode rule: three bits per component, the first
    // component lowest, and the always-set bit at the top so a zero-filled
    // descriptor is never mistaken for a mapping.
    std::uint32_t encoded = 0;
    for (int i = 0; i < 4; ++i) {
        encoded |= (static_cast<std::uint32_t>(mapping[i]) & 0x7u) << (3u * static_cast<unsigned>(i));
    }
    encoded |= 1u << 12;
    return encoded;
}

// ---------------------------------------------------------------------------
// Copy shape compatibility (issue #944)
// ---------------------------------------------------------------------------

std::string_view CopyPlanKindName(CopyPlanKind kind) {
    switch (kind) {
        case CopyPlanKind::CopyResource:
            return "copy-resource";
        case CopyPlanKind::CopyRegion:
            return "copy-region";
        case CopyPlanKind::Refuse:
            return "refuse";
    }
    return "refuse";
}

std::string_view CopyRefusalReasonName(CopyRefusalReason reason) {
    switch (reason) {
        case CopyRefusalReason::None:
            return "none";
        case CopyRefusalReason::DimensionMismatch:
            return "dimension-mismatch";
        case CopyRefusalReason::BufferToTexture:
            return "buffer-to-texture-copy";
        case CopyRefusalReason::TextureToBuffer:
            return "texture-to-buffer-copy";
        case CopyRefusalReason::FormatFamilyMismatch:
            return "format-family-mismatch";
        case CopyRefusalReason::BcUncompressedMismatch:
            return "bc-vs-uncompressed";
        case CopyRefusalReason::SampleCountMismatch:
            return "sample-count-mismatch";
        case CopyRefusalReason::SubresourceOutOfRange:
            return "subresource-out-of-range";
        case CopyRefusalReason::ExtentMismatch:
            return "extent-mismatch";
        case CopyRefusalReason::EmptyRegion:
            return "empty-region";
    }
    return "none";
}

namespace {

// A format family groups the typeless format of a layout with its typed,
// srgb and depth forms. Block-compressed families are their own groups so a
// BC1 texture can never copy against an uncompressed RGBA8 one.
std::uint32_t FormatFamilyOf(std::uint32_t format) {
    if (format >= 70u && format <= 72u) return 1001u;  // BC1
    if (format >= 73u && format <= 75u) return 1002u;  // BC2
    if (format >= 76u && format <= 78u) return 1003u;  // BC3
    if (format >= 79u && format <= 81u) return 1004u;  // BC4
    if (format >= 82u && format <= 84u) return 1005u;  // BC5
    if (format >= 94u && format <= 96u) return 1006u;  // BC6H
    if (format >= 97u && format <= 99u) return 1007u;  // BC7
    if (format >= 1u && format <= 4u) return 2001u;    // R32G32B32A32
    if (format >= 5u && format <= 8u) return 2002u;    // R32G32B32
    if (format >= 9u && format <= 14u) return 2003u;   // R16G16B16A16
    if (format >= 15u && format <= 18u) return 2004u;  // R32G32
    if (format >= 19u && format <= 22u) return 2005u;  // R32G8X24
    if (format >= 23u && format <= 25u) return 2006u;  // R10G10B10A2
    if (format == 26u) return 2007u;                   // R11G11B10_FLOAT
    if (format >= 27u && format <= 32u) return 2008u;  // R8G8B8A8
    if (format >= 33u && format <= 38u) return 2009u;  // R16G16
    if (format >= 39u && format <= 43u) return 2010u;  // R32 and D32_FLOAT
    if (format >= 44u && format <= 47u) return 2011u;  // R24G8 and D24S8
    if (format >= 48u && format <= 52u) return 2012u;  // R8G8
    if (format >= 53u && format <= 59u) return 2013u;  // R16 and D16_UNORM
    if (format >= 60u && format <= 64u) return 2014u;  // R8
    if (format == 65u) return 2015u;                   // A8
    if (format == 66u) return 2016u;                   // R1
    if (format == 67u) return 2017u;                   // R9G9B9E5
    if (format == 68u) return 2018u;                   // R8G8_B8G8
    if (format == 69u) return 2019u;                   // G8R8_G8B8
    if (format == 85u) return 2020u;                   // B5G6R5
    if (format == 86u) return 2021u;                   // B5G5R5A1
    if (format == 87u || format == 90u || format == 91u) return 2022u;  // B8G8R8A8
    if (format == 88u || format == 92u || format == 93u) return 2023u;  // B8G8R8X8
    if (format == 89u) return 2024u;                   // XR_BIAS_A2
    // Video and packed formats beyond the numbered table are exact matches only.
    return format == 0u ? 0u : 3000u + format;
}

bool IsBcFamily(std::uint32_t family) {
    return family >= 1001u && family <= 1007u;
}

bool FormatCompatible(std::uint32_t dst_format, std::uint32_t src_format,
                      CopyRefusalReason* out_reason) {
    if (dst_format == src_format) return true;
    const std::uint32_t dst_family = FormatFamilyOf(dst_format);
    const std::uint32_t src_family = FormatFamilyOf(src_format);
    if (dst_family == 0u || src_family == 0u) {
        *out_reason = CopyRefusalReason::FormatFamilyMismatch;
        return false;
    }
    if (dst_family == src_family) return true;
    *out_reason = (IsBcFamily(dst_family) != IsBcFamily(src_family))
                      ? CopyRefusalReason::BcUncompressedMismatch
                      : CopyRefusalReason::FormatFamilyMismatch;
    return false;
}

bool SubresourceInRange(const CopyShape& shape, std::uint32_t* out_mip) {
    *out_mip = 0;
    if (shape.footprint) return true;
    if (shape.dimension == static_cast<std::uint32_t>(ResourceDimension::Buffer)) {
        return shape.subresource == 0;
    }
    const std::uint32_t mips = std::max(1u, shape.mip_levels);
    const std::uint32_t slices =
        shape.dimension == static_cast<std::uint32_t>(ResourceDimension::Texture3D)
            ? 1u
            : std::max(1u, shape.depth_or_array_size);
    const std::uint64_t total = static_cast<std::uint64_t>(mips) * slices;
    if (static_cast<std::uint64_t>(shape.subresource) >= total) return false;
    *out_mip = shape.subresource % mips;
    return true;
}

void MipExtent(const CopyShape& shape, std::uint32_t mip, std::uint32_t* out_w,
               std::uint32_t* out_h, std::uint32_t* out_d) {
    const std::uint32_t shift = std::min(mip, 31u);
    *out_w = std::max(1u, shape.width >> shift);
    *out_h = 1u;
    *out_d = 1u;
    if (shape.footprint || shape.dimension == static_cast<std::uint32_t>(ResourceDimension::Texture2D) ||
        shape.dimension == static_cast<std::uint32_t>(ResourceDimension::Texture3D)) {
        *out_h = std::max(1u, shape.height >> shift);
    }
    if (shape.dimension == static_cast<std::uint32_t>(ResourceDimension::Texture3D)) {
        *out_d = std::max(1u, shape.depth_or_array_size >> shift);
    }
}

CopyCompatibilityPlan RefuseCopy(CopyCompatibilityPlan plan, CopyRefusalReason reason) {
    plan.kind = CopyPlanKind::Refuse;
    plan.reason = reason;
    plan.clipped = false;
    return plan;
}

}  // namespace

CopyCompatibilityPlan PlanCopyCompatibility(const CopyCompatibilityRequest& request) {
    CopyCompatibilityPlan plan;
    const CopyShape& dst = request.dst;
    const CopyShape& src = request.src;

    // A placed footprint states texture data over a buffer, so it takes the
    // other side's dimension; a resource copy or a region whose two resources
    // disagree is a dimension mismatch, and a raw buffer against a texture is
    // the buffer-to-texture refusal.
    std::uint32_t dst_dimension = dst.dimension;
    std::uint32_t src_dimension = src.dimension;
    if (dst.footprint && !src.footprint) {
        dst_dimension = src_dimension;
    } else if (!dst.footprint && src.footprint) {
        src_dimension = dst_dimension;
    }
    if (dst_dimension == 0u || src_dimension == 0u || dst_dimension != src_dimension) {
        if (src_dimension == static_cast<std::uint32_t>(ResourceDimension::Buffer) &&
            dst_dimension != static_cast<std::uint32_t>(ResourceDimension::Buffer)) {
            return RefuseCopy(plan, CopyRefusalReason::BufferToTexture);
        }
        if (dst_dimension == static_cast<std::uint32_t>(ResourceDimension::Buffer) &&
            src_dimension != static_cast<std::uint32_t>(ResourceDimension::Buffer)) {
            return RefuseCopy(plan, CopyRefusalReason::TextureToBuffer);
        }
        return RefuseCopy(plan, CopyRefusalReason::DimensionMismatch);
    }

    if (dst.sample_count != src.sample_count) {
        return RefuseCopy(plan, CopyRefusalReason::SampleCountMismatch);
    }

    CopyRefusalReason format_reason = CopyRefusalReason::None;
    if (!FormatCompatible(dst.format, src.format, &format_reason)) {
        return RefuseCopy(plan, format_reason);
    }

    std::uint32_t dst_mip = 0;
    std::uint32_t src_mip = 0;
    if (!SubresourceInRange(dst, &dst_mip) || !SubresourceInRange(src, &src_mip)) {
        return RefuseCopy(plan, CopyRefusalReason::SubresourceOutOfRange);
    }

    if (!request.region) {
        if (dst.width != src.width || dst.height != src.height ||
            dst.depth_or_array_size != src.depth_or_array_size) {
            return RefuseCopy(plan, CopyRefusalReason::ExtentMismatch);
        }
        plan.kind = CopyPlanKind::CopyResource;
        plan.reason = CopyRefusalReason::None;
        return plan;
    }

    std::uint32_t src_w = 0;
    std::uint32_t src_h = 0;
    std::uint32_t src_d = 0;
    MipExtent(src, src_mip, &src_w, &src_h, &src_d);
    std::uint32_t dst_w = 0;
    std::uint32_t dst_h = 0;
    std::uint32_t dst_d = 0;
    MipExtent(dst, dst_mip, &dst_w, &dst_h, &dst_d);

    CopyBox box;
    if (request.has_source_box) {
        box = request.source_box;
    } else {
        box.left = 0;
        box.top = 0;
        box.front = 0;
        box.right = src_w;
        box.bottom = src_h;
        box.back = src_d;
    }
    if (box.right <= box.left || box.bottom <= box.top || box.back <= box.front) {
        return RefuseCopy(plan, CopyRefusalReason::EmptyRegion);
    }
    if (box.left >= src_w || box.top >= src_h || box.front >= src_d ||
        request.dst_x >= dst_w || request.dst_y >= dst_h || request.dst_z >= dst_d) {
        return RefuseCopy(plan, CopyRefusalReason::EmptyRegion);
    }

    const std::uint32_t box_w = box.right - box.left;
    const std::uint32_t box_h = box.bottom - box.top;
    const std::uint32_t box_d = box.back - box.front;
    const std::uint32_t copy_w = std::min({box_w, src_w - box.left, dst_w - request.dst_x});
    const std::uint32_t copy_h = std::min({box_h, src_h - box.top, dst_h - request.dst_y});
    const std::uint32_t copy_d = std::min({box_d, src_d - box.front, dst_d - request.dst_z});
    if (copy_w == 0u || copy_h == 0u || copy_d == 0u) {
        return RefuseCopy(plan, CopyRefusalReason::EmptyRegion);
    }

    plan.kind = CopyPlanKind::CopyRegion;
    plan.reason = CopyRefusalReason::None;
    plan.clipped = copy_w != box_w || copy_h != box_h || copy_d != box_d;
    plan.dst_x = request.dst_x;
    plan.dst_y = request.dst_y;
    plan.dst_z = request.dst_z;
    plan.source_box.left = box.left;
    plan.source_box.top = box.top;
    plan.source_box.front = box.front;
    plan.source_box.right = box.left + copy_w;
    plan.source_box.bottom = box.top + copy_h;
    plan.source_box.back = box.front + copy_d;
    return plan;
}

// ---------------------------------------------------------------------------
// Resolve validation (issue #928)
// ---------------------------------------------------------------------------

std::string_view ResolvePlanKindName(ResolvePlanKind kind) {
    switch (kind) {
        case ResolvePlanKind::ResolveWhole:
            return "resolve-whole";
        case ResolvePlanKind::ResolveRegion:
            return "resolve-region";
        case ResolvePlanKind::Refuse:
            return "refuse";
    }
    return "refuse";
}

std::string_view ResolveRefusalReasonName(ResolveRefusalReason reason) {
    switch (reason) {
        case ResolveRefusalReason::None:
            return "none";
        case ResolveRefusalReason::NotTexture2D:
            return "not-2d-texture";
        case ResolveRefusalReason::SingleSampleSource:
            return "single-sample-source";
        case ResolveRefusalReason::DestinationSampleCount:
            return "dest-sample-count";
        case ResolveRefusalReason::SubresourceOutOfRange:
            return "subresource-out-of-range";
        case ResolveRefusalReason::MipExtentOutsideRect:
            return "mip-extent-outside-rect";
    }
    return "none";
}

namespace {

bool ResolveSubresourceInRange(const ResolveShape& shape, std::uint32_t* out_mip) {
    *out_mip = 0;
    const std::uint32_t mips = std::max(1u, shape.mip_levels);
    const std::uint32_t slices = std::max(1u, shape.depth_or_array_size);
    const std::uint64_t total = static_cast<std::uint64_t>(mips) * slices;
    if (static_cast<std::uint64_t>(shape.subresource) >= total) return false;
    *out_mip = shape.subresource % mips;
    return true;
}

void ResolveMipExtent(const ResolveShape& shape, std::uint32_t mip, std::uint32_t* out_w,
                      std::uint32_t* out_h) {
    const std::uint32_t shift = std::min(mip, 31u);
    *out_w = std::max(1u, shape.width >> shift);
    *out_h = std::max(1u, shape.height >> shift);
}

ResolveValidationPlan RefuseResolve(ResolveValidationPlan plan, ResolveRefusalReason reason) {
    plan.kind = ResolvePlanKind::Refuse;
    plan.reason = reason;
    return plan;
}

}  // namespace

ResolveValidationPlan PlanResolveValidation(const ResolveValidationRequest& request) {
    ResolveValidationPlan plan;
    const ResolveShape& dst = request.dst;
    const ResolveShape& src = request.src;
    constexpr std::uint32_t kTexture2D =
        static_cast<std::uint32_t>(ResourceDimension::Texture2D);

    if (dst.dimension != kTexture2D || src.dimension != kTexture2D) {
        return RefuseResolve(plan, ResolveRefusalReason::NotTexture2D);
    }
    if (src.sample_count <= 1u) {
        return RefuseResolve(plan, ResolveRefusalReason::SingleSampleSource);
    }
    if (dst.sample_count != 1u) {
        return RefuseResolve(plan, ResolveRefusalReason::DestinationSampleCount);
    }

    std::uint32_t dst_mip = 0;
    std::uint32_t src_mip = 0;
    if (!ResolveSubresourceInRange(dst, &dst_mip) ||
        !ResolveSubresourceInRange(src, &src_mip)) {
        return RefuseResolve(plan, ResolveRefusalReason::SubresourceOutOfRange);
    }
    plan.dst_mip = dst_mip;
    plan.src_mip = src_mip;

    std::uint32_t src_w = 0;
    std::uint32_t src_h = 0;
    std::uint32_t dst_w = 0;
    std::uint32_t dst_h = 0;
    ResolveMipExtent(src, src_mip, &src_w, &src_h);
    ResolveMipExtent(dst, dst_mip, &dst_w, &dst_h);

    ResolveRect rect;
    if (request.has_source_rect) {
        rect = request.source_rect;
    } else {
        rect.left = 0;
        rect.top = 0;
        rect.right = src_w;
        rect.bottom = src_h;
    }
    if (rect.right <= rect.left || rect.bottom <= rect.top || rect.left >= src_w ||
        rect.top >= src_h || rect.right > src_w || rect.bottom > src_h) {
        return RefuseResolve(plan, ResolveRefusalReason::MipExtentOutsideRect);
    }

    const bool matching = dst.width == src.width && dst.height == src.height &&
                          dst.depth_or_array_size == src.depth_or_array_size &&
                          dst_mip == src_mip;
    if (matching) {
        plan.kind = ResolvePlanKind::ResolveWhole;
        plan.reason = ResolveRefusalReason::None;
        plan.rect = rect;
        return plan;
    }

    // Unlike base extents, array size or mip selection: bound the region by
    // both selected mips.
    const std::uint32_t bound_w = std::min(src_w, dst_w);
    const std::uint32_t bound_h = std::min(src_h, dst_h);
    const std::uint32_t left = std::min(rect.left, bound_w);
    const std::uint32_t top = std::min(rect.top, bound_h);
    const std::uint32_t right = std::min(rect.right, bound_w);
    const std::uint32_t bottom = std::min(rect.bottom, bound_h);
    if (right <= left || bottom <= top) {
        return RefuseResolve(plan, ResolveRefusalReason::MipExtentOutsideRect);
    }
    plan.kind = ResolvePlanKind::ResolveRegion;
    plan.reason = ResolveRefusalReason::None;
    plan.rect.left = left;
    plan.rect.top = top;
    plan.rect.right = right;
    plan.rect.bottom = bottom;
    return plan;
}

// ---------------------------------------------------------------------------
// F71: the placed-texture upload debounce
// ---------------------------------------------------------------------------

TextureUploadTiming PlanTextureUploadTiming(const TextureUploadTimingRequest& request) {
    if (request.pending_ns == ~0ull) {
        return TextureUploadTiming::None;
    }
    if (request.dirty_row_fraction >= kVideoFrameDirtyFraction) {
        // One write that covers most of the texture is a CPU-written frame:
        // uploading it now is what the frame's own cadence wants.
        return TextureUploadTiming::UploadNow;
    }
    // A debounce of zero is no debounce: every pending write uploads at the
    // next flush, which is the behaviour this path had before the stage.
    const std::uint64_t debounce = request.debounce_ns;
    if (request.pending_ns >= debounce) {
        return TextureUploadTiming::UploadNow;
    }
    return TextureUploadTiming::KeepWaiting;
}

}  // namespace blackwall::gpu::d3d12x
