// The translation layer's own evidence. No device is created: every rule of the
// SPDX-License-Identifier: GPL-3.0-or-later
// E2, E3 and E4 findings and the V1 DXIL contract is a decision over plain
// values, so the acceptance criteria of N3 are checked here without a GPU.

#include "blackwall/gpu/d3d12x_translate.h"

#include "blackwall/gpu/dxil_bitcode.h"
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using namespace blackwall::gpu::d3d12x;

std::vector<std::uint8_t> MakeDxilContainer() {
    const std::vector<std::uint8_t> bitcode = {'B', 'C', 0xC0, 0xDE, 0x00, 0x00, 0x00, 0x00};
    const std::vector<std::uint8_t> chunk =
        blackwall::dxil::WrapDxilProgram(5, 6, 0, 0x100u, bitcode);
    return blackwall::dxil::BuildDxbcContainer({{"DXIL", chunk}});
}

bool HasDiagnosticContaining(const std::vector<std::string>& diagnostics, const std::string& needle) {
    for (const std::string& line : diagnostics) {
        if (line.find(needle) != std::string::npos) return true;
    }
    return false;
}

// --- 1. Role maps ---------------------------------------------------------

void TestDeviceRoleMapFollowsAnchors() {
    // The four anchors of E2 section 3, measured three positions later than the
    // public declaration order. Nothing else says where a role sits.
    const std::vector<RoleAnchor<DeviceRole>> anchors = {
        {DeviceRole::GetNodeCount, 10},
        {DeviceRole::CheckFeatureSupport, 12},
        {DeviceRole::GetDescriptorHandleIncrementSize, 14},
        {DeviceRole::CreateCommandQueue, 19},
    };
    const RoleMap<DeviceRole> map = ResolveDeviceRoles(anchors);
    SX_REQUIRE(map.complete());
    SX_REQUIRE(map.findings.empty());
    SX_REQUIRE(map.trailing_segment_unconfirmed);
    SX_REQUIRE(map.SlotOf(DeviceRole::Release).value() == 5);
    SX_REQUIRE(map.SlotOf(DeviceRole::GetNodeCount).value() == 10);
    SX_REQUIRE(map.SlotOf(DeviceRole::CheckFeatureSupport).value() == 12);
    SX_REQUIRE(map.SlotOf(DeviceRole::CreateCommandQueue).value() == 19);
    // A trailing role is derived from the last confirmed offset, and the map
    // says so instead of pretending it was measured.
    SX_REQUIRE(map.SlotOf(DeviceRole::ConsoleWaitFrameEvent).has_value());
    SX_REQUIRE(map.MaxSlot() >= map.SlotOf(DeviceRole::ConsoleWaitFrameEvent).value());
}

void TestDeviceRoleMapReportsASegmentThatDisagrees() {
    // Two console methods sit between CheckFeatureSupport and
    // CreateCommandQueue. The anchors show it; the interior cannot be named.
    const std::vector<RoleAnchor<DeviceRole>> anchors = {
        {DeviceRole::GetNodeCount, 7},
        {DeviceRole::CheckFeatureSupport, 9},
        {DeviceRole::CreateCommandQueue, 18},
    };
    const RoleMap<DeviceRole> map = ResolveDeviceRoles(anchors);
    SX_REQUIRE(!map.complete());
    SX_REQUIRE(map.findings.size() == 1);
    SX_REQUIRE(map.findings[0].find("positions") != std::string::npos);
    // Six roles sit between the two anchors in the baseline: they stay open.
    SX_REQUIRE(map.unresolved.size() == 6);
    bool removed_left_unresolved = false;
    for (const DeviceRole role : map.unresolved) {
        if (role == DeviceRole::GetDeviceRemovedReason) removed_left_unresolved = true;
    }
    SX_REQUIRE(removed_left_unresolved);
    SX_REQUIRE(map.SlotOf(DeviceRole::GetAdapterLuid).value() == 8);
    SX_REQUIRE(map.SlotOf(DeviceRole::CreateCommandQueue).value() == 18);
    SX_REQUIRE(!map.SlotOf(DeviceRole::GetDeviceRemovedReason).has_value());
}

void TestDeviceRoleMapRejectsWeakAnchors() {
    // A role without an unambiguous call shape cannot place anything, and two
    // reports of the same anchor are a defect, not a second opinion.
    const std::vector<RoleAnchor<DeviceRole>> anchors = {
        {DeviceRole::AddRef, 1},
        {DeviceRole::GetNodeCount, 7},
        {DeviceRole::GetNodeCount, 70},
    };
    const RoleMap<DeviceRole> map = ResolveDeviceRoles(anchors);
    SX_REQUIRE(!map.complete());
    SX_REQUIRE(map.findings.size() == 2);
    SX_REQUIRE(map.SlotOf(DeviceRole::GetNodeCount).value() == 7);
}

void TestDeviceRoleMapWithoutAnchorsResolvesNothing() {
    const RoleMap<DeviceRole> map = ResolveDeviceRoles({});
    SX_REQUIRE(!map.complete());
    SX_REQUIRE(map.resolved.empty());
    SX_REQUIRE(map.unresolved.size() == DeviceRoleBaseline().size());
    SX_REQUIRE(map.findings.size() == 1);
}

void TestDeviceRoleMapReportsAnAnchorBelowTheBaseline() {
    // The table answers the first anchor before the baseline order leaves room
    // for it: the roles in front of it are unknown, and the ones behind it are
    // not derived from a negative offset.
    const std::vector<RoleAnchor<DeviceRole>> anchors = {{DeviceRole::GetNodeCount, 3}};
    const RoleMap<DeviceRole> map = ResolveDeviceRoles(anchors);
    SX_REQUIRE(!map.complete());
    SX_REQUIRE(map.SlotOf(DeviceRole::GetNodeCount).value() == 3);
    SX_REQUIRE(!map.SlotOf(DeviceRole::Release).has_value());
    SX_REQUIRE(map.unresolved.size() == DeviceRoleBaseline().size() - 1);
}

void TestQueueRoleMap() {
    const std::vector<RoleAnchor<QueueRole>> anchors = {
        {QueueRole::ExecuteCommandLists, 10},
        {QueueRole::Signal, 14},
        {QueueRole::GetTimestampFrequency, 16},
        {QueueRole::GetDesc, 18},
    };
    const RoleMap<QueueRole> map = ResolveQueueRoles(anchors);
    SX_REQUIRE(map.complete());
    SX_REQUIRE(map.SlotOf(QueueRole::PresentX).value() == 21);
    SX_REQUIRE(map.SlotOf(QueueRole::SignalX).value() == 20);
    // The console variants are past every anchor, so they are the roles the map
    // is least sure of, and it says so.
    SX_REQUIRE(map.trailing_segment_unconfirmed);
}

void TestEveryRoleHasAName() {
    for (const DeviceRole role : DeviceRoleBaseline()) {
        SX_REQUIRE(DeviceRoleName(role) != "UnknownDeviceRole");
    }
    for (const QueueRole role : QueueRoleBaseline()) {
        SX_REQUIRE(QueueRoleName(role) != "UnknownQueueRole");
    }
}

// --- 2. Device creation ---------------------------------------------------

void TestDeviceCreationTranslation() {
    ConsoleDeviceRequest request;
    request.version = 0x20004;
    request.process_debug_flags = 0x1;
    request.graphics_queue_ring_bytes = 0x200000;
    request.graphics_scratch_bytes = 0x100000;
    request.compute_scratch_bytes = 0x80000;
    request.prefer_warp = true;

    const PcDevicePlan plan = TranslateDeviceCreation(request);
    SX_REQUIRE(plan.enable_debug_layer);
    SX_REQUIRE(plan.prefer_warp_adapter);
    SX_REQUIRE(plan.fall_back_to_warp);
    SX_REQUIRE(plan.feature_levels.size() == 2);
    SX_REQUIRE(plan.feature_levels[0] == HostFeatureLevel::Level12_0);
    SX_REQUIRE(plan.feature_levels[1] == HostFeatureLevel::Level11_0);
    // The console sizes are carried for the log and never applied.
    SX_REQUIRE(plan.console_ring_bytes == 0x200000);
    SX_REQUIRE(plan.console_graphics_scratch_bytes == 0x100000);
    SX_REQUIRE(plan.console_compute_scratch_bytes == 0x80000);
    SX_REQUIRE(plan.notes.size() == 2);
}

void TestDeviceCreationWithoutDebugFlags() {
    ConsoleDeviceRequest request;
    request.version = 0x20001;
    request.process_debug_flags = 0x2;  // instrumented only
    const PcDevicePlan plan = TranslateDeviceCreation(request);
    SX_REQUIRE(!plan.enable_debug_layer);
    SX_REQUIRE(!plan.prefer_warp_adapter);
    SX_REQUIRE(plan.notes.size() == 1);
    SX_REQUIRE(plan.notes[0].find("instrumented") != std::string::npos);

    const PcDevicePlan bare = TranslateDeviceCreation(ConsoleDeviceRequest{});
    SX_REQUIRE(bare.notes.size() == 1);
    SX_REQUIRE(bare.notes[0].find("no SDK version") != std::string::npos);
}

// --- 3. Queue operations --------------------------------------------------

void TestFenceTranslationPreservesIdentityAndValue() {
    FenceRegistry fences;
    fences.Track(1);
    SX_REQUIRE(fences.Tracks(1));
    SX_REQUIRE(!fences.Tracks(2));
    SX_REQUIRE(fences.size() == 1);

    FenceOp op;
    op.fence_id = 1;
    op.value = 42;
    op.has_flush_word = true;
    op.flush_word = 0x3;

    const PcFenceOp signal = TranslateSignal(op, fences);
    SX_REQUIRE(signal.forward);
    SX_REQUIRE(signal.fence_id == 1);
    SX_REQUIRE(signal.value == 42);
    SX_REQUIRE(signal.flush_word_ignored);
    SX_REQUIRE(signal.diagnostic.empty());

    const PcFenceOp wait = TranslateWait(op, fences);
    SX_REQUIRE(wait.forward);
    SX_REQUIRE(wait.value == 42);
    SX_REQUIRE(!wait.flush_word_ignored);
    SX_REQUIRE(wait.diagnostic.empty());

    // A fence the runner never handed out is reported, and still forwarded:
    // dropping it would turn a shim defect into a stall.
    op.fence_id = 9;
    const PcFenceOp unknown = TranslateSignal(op, fences);
    SX_REQUIRE(unknown.forward);
    SX_REQUIRE(!unknown.diagnostic.empty());
}

void TestSubmissionTranslation() {
    Submission empty;
    const PcSubmission dropped = TranslateExecuteCommandLists(empty);
    SX_REQUIRE(!dropped.forward);
    SX_REQUIRE(!dropped.diagnostic.empty());

    Submission plain;
    plain.list_count = 2;
    const PcSubmission forwarded = TranslateExecuteCommandLists(plain);
    SX_REQUIRE(forwarded.forward);
    SX_REQUIRE(forwarded.list_count == 2);
    SX_REQUIRE(!forwarded.extra_words_logged);
    SX_REQUIRE(forwarded.diagnostic.empty());

    Submission variant;
    variant.list_count = 3;
    variant.has_extra_words = true;
    variant.extra_word_0 = 1;
    const PcSubmission console = TranslateExecuteCommandLists(variant);
    SX_REQUIRE(console.forward);
    SX_REQUIRE(console.extra_words_logged);
    SX_REQUIRE(console.diagnostic.find("logged") != std::string::npos);
}

// --- 4. PresentX ----------------------------------------------------------

PresentTarget ReadyTarget() {
    PresentTarget target;
    target.swap_chain_ready = true;
    target.flip_model = true;
    target.back_buffer_width = 1280;
    target.back_buffer_height = 720;
    target.back_buffer_format = 28;
    target.source_in_present_state = true;
    target.source_width = 1280;
    target.source_height = 720;
    target.source_format = 28;
    return target;
}

void TestPresentReleasePaths() {
    const PcPresentPlan no_planes = PlanPresent(ConsolePresent{}, ReadyTarget());
    SX_REQUIRE(no_planes.kind == PresentPlanKind::Release);
    SX_REQUIRE(no_planes.diagnostics.empty());
    SX_REQUIRE(no_planes.sync_interval == 1);

    PresentPlane plane;
    plane.resource_count = 0;
    ConsolePresent present;
    present.plane_count = 1;
    present.planes = &plane;
    const PcPresentPlan empty_plane = PlanPresent(present, ReadyTarget());
    SX_REQUIRE(empty_plane.kind == PresentPlanKind::Release);

    ConsolePresent malformed;
    malformed.plane_count = 1;
    malformed.planes = nullptr;
    const PcPresentPlan malformed_plan = PlanPresent(malformed, ReadyTarget());
    SX_REQUIRE(malformed_plan.kind == PresentPlanKind::Deferred);
    SX_REQUIRE(!malformed_plan.diagnostics.empty());
}

void TestPresentBlit() {
    int resource = 0;
    PresentPlane plane;
    plane.token = 77;
    plane.resource_count = 1;
    plane.first_resource = &resource;

    ConsolePresent present;
    present.plane_count = 1;
    present.planes = &plane;

    const PcPresentPlan blit = PlanPresent(present, ReadyTarget());
    SX_REQUIRE(blit.kind == PresentPlanKind::Blit);
    SX_REQUIRE(blit.source == &resource);
    SX_REQUIRE(blit.token == 77);
    SX_REQUIRE(!blit.needs_source_transition);
    SX_REQUIRE(!blit.use_source_rect);
    SX_REQUIRE(blit.diagnostics.empty());

    PresentTarget not_presented = ReadyTarget();
    not_presented.source_in_present_state = false;
    const PcPresentPlan transitioned = PlanPresent(present, not_presented);
    SX_REQUIRE(transitioned.kind == PresentPlanKind::Blit);
    SX_REQUIRE(transitioned.needs_source_transition);
    SX_REQUIRE(!transitioned.diagnostics.empty());
}

void TestPresentRegionPaths() {
    int resource = 0;
    PresentPlane plane;
    plane.resource_count = 1;
    plane.first_resource = &resource;
    ConsolePresent present;
    present.plane_count = 1;
    present.planes = &plane;

    PresentTarget scaled = ReadyTarget();
    scaled.source_width = 1920;
    const PcPresentPlan scaled_plan = PlanPresent(present, scaled);
    SX_REQUIRE(scaled_plan.kind == PresentPlanKind::BlitRegion);
    SX_REQUIRE(!scaled_plan.use_source_rect);
    SX_REQUIRE(HasDiagnosticContaining(scaled_plan.diagnostics, "differ in size"));

    plane.has_source_rect = true;
    plane.source_rect.left = 0;
    plane.source_rect.top = 0;
    plane.source_rect.right = 1280;
    plane.source_rect.bottom = 720;
    const PcPresentPlan rect_plan = PlanPresent(present, ReadyTarget());
    SX_REQUIRE(rect_plan.kind == PresentPlanKind::BlitRegion);
    SX_REQUIRE(rect_plan.use_source_rect);
    SX_REQUIRE(rect_plan.source_rect.width() == 1280);
    SX_REQUIRE(rect_plan.source_rect.height() == 720);

    // An empty rectangle is no rectangle.
    plane.source_rect.right = 0;
    const PcPresentPlan empty_rect = PlanPresent(present, ReadyTarget());
    SX_REQUIRE(empty_rect.kind == PresentPlanKind::Blit);
    SX_REQUIRE(HasDiagnosticContaining(empty_rect.diagnostics, "empty source rectangle"));
}

void TestPresentWithoutSwapChain() {
    int resource = 0;
    PresentPlane plane;
    plane.resource_count = 1;
    plane.first_resource = &resource;
    ConsolePresent present;
    present.plane_count = 1;
    present.planes = &plane;

    PresentTarget cold;
    const PcPresentPlan plan = PlanPresent(present, cold);
    SX_REQUIRE(plan.kind == PresentPlanKind::Deferred);
    SX_REQUIRE(!plan.diagnostics.empty());
}

// --- 5. Descriptors -------------------------------------------------------

void TestStrategySelection() {
    const StrategyChoice unmapped =
        SelectDescriptorStrategy(DescriptorStrategy::VaIdentity, false, false);
    SX_REQUIRE(unmapped.effective == DescriptorStrategy::ShadowBindTime);
    SX_REQUIRE(!unmapped.notes.empty());

    const StrategyChoice identity =
        SelectDescriptorStrategy(DescriptorStrategy::VaIdentity, true, true);
    SX_REQUIRE(identity.effective == DescriptorStrategy::VaIdentity);

    const StrategyChoice rewritten_heap =
        SelectDescriptorStrategy(DescriptorStrategy::RealHeapPlusMirror, false, true);
    SX_REQUIRE(rewritten_heap.effective == DescriptorStrategy::ShadowBindTime);

    const StrategyChoice mirrored =
        SelectDescriptorStrategy(DescriptorStrategy::RealHeapPlusMirror, false, false);
    SX_REQUIRE(mirrored.effective == DescriptorStrategy::RealHeapPlusMirror);

    const StrategyChoice shadow = SelectDescriptorStrategy(DescriptorStrategy::ShadowBindTime, true, false);
    SX_REQUIRE(shadow.effective == DescriptorStrategy::ShadowBindTime);
}

void TestHeapPlans() {
    const HeapPlan views =
        PlanDescriptorHeap(DescriptorStrategy::ShadowBindTime, DescriptorKind::TextureShaderResource, true);
    SX_REQUIRE(views.heap_class == DescriptorHeapClass::Views);
    SX_REQUIRE(views.shader_visible);
    SX_REQUIRE(views.needs_scratch_heap);
    SX_REQUIRE(!views.needs_mirror);
    SX_REQUIRE(!views.separate_from_view_heap);
    SX_REQUIRE(views.increment_from_device);

    const HeapPlan samplers =
        PlanDescriptorHeap(DescriptorStrategy::RealHeapPlusMirror, DescriptorKind::Sampler, true);
    SX_REQUIRE(samplers.heap_class == DescriptorHeapClass::Samplers);
    SX_REQUIRE(samplers.shader_visible);
    SX_REQUIRE(samplers.needs_mirror);
    SX_REQUIRE(samplers.separate_from_view_heap);

    // A render target view is consumed by CPU handle: never shader visible.
    const HeapPlan rtv = PlanDescriptorHeap(DescriptorStrategy::ShadowBindTime, DescriptorKind::RenderTargetView, true);
    SX_REQUIRE(rtv.heap_class == DescriptorHeapClass::RenderTargets);
    SX_REQUIRE(!rtv.shader_visible);
    SX_REQUIRE(!rtv.needs_scratch_heap);

    const HeapPlan dsv = PlanDescriptorHeap(DescriptorStrategy::ShadowBindTime, DescriptorKind::DepthStencilView, false);
    SX_REQUIRE(dsv.heap_class == DescriptorHeapClass::DepthStencils);
}

void TestHandleResolution() {
    HeapRegion heap;
    heap.base = 0x1000;
    heap.size = 0x100;
    heap.console_increment = 32;
    heap.kind = DescriptorKind::BufferShaderResource;
    heap.heap_object = true;

    HeapRegion table;
    table.base = 0x8000;
    table.size = 0x200;
    table.console_increment = 64;
    table.kind = DescriptorKind::TextureShaderResource;
    table.heap_object = false;

    HeapRegion unmeasured;
    unmeasured.base = 0x20000;
    unmeasured.size = 0x100;
    unmeasured.console_increment = 0;

    const std::vector<HeapRegion> regions = {heap, table, unmeasured};

    const HandleResolution known = ResolveHandle(0x1040, regions);
    SX_REQUIRE(known.which == HandleCase::KnownHeap);
    SX_REQUIRE(known.region == 0);
    SX_REQUIRE(known.index == 2);

    const HandleResolution handed = ResolveHandle(0x8080, regions);
    SX_REQUIRE(handed.which == HandleCase::HandBuiltTable);
    SX_REQUIRE(handed.region == 1);
    SX_REQUIRE(handed.index == 2);

    // Inside a heap but not on a descriptor boundary: a diagnostic, not a guess.
    const HandleResolution misaligned = ResolveHandle(0x1041, regions);
    SX_REQUIRE(misaligned.which == HandleCase::Unmapped);
    SX_REQUIRE(!misaligned.diagnostic.empty());

    const HandleResolution unknown = ResolveHandle(0x9999, regions);
    SX_REQUIRE(unknown.which == HandleCase::Unmapped);

    const HandleResolution no_increment = ResolveHandle(0x20000, regions);
    SX_REQUIRE(no_increment.which == HandleCase::Unmapped);
    SX_REQUIRE(!no_increment.diagnostic.empty());
}

void TestConstantBufferViewTranslation() {
    CbvRequest request;
    request.title_buffer_location = 0x10100;
    request.title_resource_base = 0x10000;
    request.pc_resource_gpu_va = 0x20000;
    request.pc_resource_size = 0x1000;
    request.requested_size = 0x100;
    request.required_alignment = 0x100;

    const CbvTranslation valid = TranslateConstantBufferView(request);
    SX_REQUIRE(valid.ok);
    SX_REQUIRE(valid.location == 0x20100);
    // The rule of E4 section 6.4: the title's address never reaches the host.
    SX_REQUIRE(valid.location != request.title_buffer_location);
    SX_REQUIRE(valid.size == 0x100);
    SX_REQUIRE(!valid.clamped);

    request.requested_size = 0x2000;
    const CbvTranslation clamped = TranslateConstantBufferView(request);
    SX_REQUIRE(clamped.ok);
    SX_REQUIRE(clamped.clamped);
    SX_REQUIRE(clamped.size == 0xF00);
    SX_REQUIRE(!clamped.diagnostic.empty());

    request.requested_size = 0x100;
    request.title_buffer_location = 0x10110;
    const CbvTranslation unaligned = TranslateConstantBufferView(request);
    SX_REQUIRE(!unaligned.ok);
    SX_REQUIRE(unaligned.diagnostic.find("aligned") != std::string::npos);

    request.title_buffer_location = 0x12000;
    const CbvTranslation past_end = TranslateConstantBufferView(request);
    SX_REQUIRE(!past_end.ok);

    request.title_buffer_location = 0x10100;
    request.requested_size = 0;
    const CbvTranslation empty = TranslateConstantBufferView(request);
    SX_REQUIRE(!empty.ok);
    SX_REQUIRE(!empty.diagnostic.empty());
}

void TestLoudOnce() {
    LoudOnce once;
    SX_REQUIRE(once.FirstSeen("cbv"));
    SX_REQUIRE(!once.FirstSeen("cbv"));
    SX_REQUIRE(once.Count("cbv") == 2);
    SX_REQUIRE(once.Count("other") == 0);
    SX_REQUIRE(once.FirstSeen("other"));
    SX_REQUIRE(once.Distinct() == 2);
}

// --- 6. Shader translation ------------------------------------------------

void TestShaderIntegrationAcceptsV1Output() {
    const std::vector<std::uint8_t> container = MakeDxilContainer();
    SX_REQUIRE(container.size() > 32);

    const std::vector<ChunkInfo> chunks = ParseDxbcChunks(ShaderBlob{container.data(), container.size()});
    SX_REQUIRE(chunks.size() == 1);
    SX_REQUIRE(chunks[0].fourcc == "DXIL");
    SX_REQUIRE(chunks[0].offset + chunks[0].size <= container.size());

    ShaderIntegrationRequest request;
    request.dxil = ShaderBlob{container.data(), container.size()};
    request.stage = ShaderStage::Compute;
    request.entry_point = "main";
    request.dxil_version = 0x100;
    request.bindings = {DescriptorKind::ConstantBufferView, DescriptorKind::TextureShaderResource,
                        DescriptorKind::Sampler};

    const ShaderModule module = IntegrateTranslatedShader(request);
    SX_REQUIRE(module.ok);
    SX_REQUIRE(module.stage == ShaderStage::Compute);
    SX_REQUIRE(module.entry_point == "main");
    SX_REQUIRE(module.bytecode.data == container.data());
    SX_REQUIRE(module.bytecode.size == container.size());
    SX_REQUIRE(!module.diagnostics.empty());

    const BindingLayout layout = PlanBindings(request.bindings);
    SX_REQUIRE(layout.views.size() == 2);
    SX_REQUIRE(layout.samplers.size() == 1);
    SX_REQUIRE(layout.needs_view_heap);
    SX_REQUIRE(layout.needs_sampler_heap);
}

void TestShaderIntegrationRefusesWhatD3D12WouldRefuse() {
    const std::vector<std::uint8_t> container = MakeDxilContainer();
    ShaderIntegrationRequest request;
    request.dxil = ShaderBlob{container.data(), container.size()};
    request.stage = ShaderStage::Pixel;
    request.entry_point = "main";
    request.dxil_version = 0x100;

    ShaderIntegrationRequest empty = request;
    empty.dxil = ShaderBlob{};
    SX_REQUIRE(!IntegrateTranslatedShader(empty).ok);

    // Raw LLVM bitcode is what a translator that skips the container emits.
    const std::vector<std::uint8_t> raw = {'B', 'C', 0xC0, 0xDE, 0x00, 0x00, 0x00, 0x00};
    ShaderIntegrationRequest bitcode = request;
    bitcode.dxil = ShaderBlob{raw.data(), raw.size()};
    const ShaderModule raw_module = IntegrateTranslatedShader(bitcode);
    SX_REQUIRE(!raw_module.ok);
    SX_REQUIRE(HasDiagnosticContaining(raw_module.diagnostics, "raw LLVM bitcode"));

    const std::vector<std::uint8_t> not_a_container = {'h', 'e', 'l', 'l', 'o', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                                       0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    ShaderIntegrationRequest wrong = request;
    wrong.dxil = ShaderBlob{not_a_container.data(), not_a_container.size()};
    const ShaderModule wrong_module = IntegrateTranslatedShader(wrong);
    SX_REQUIRE(!wrong_module.ok);
    SX_REQUIRE(HasDiagnosticContaining(wrong_module.diagnostics, "not a DXBC container"));

    // A container without a DXIL part is not a translated program.
    const std::vector<std::uint8_t> psv_only =
        blackwall::dxil::BuildDxbcContainer({{"PSV0", {1, 2, 3, 4}}});
    ShaderIntegrationRequest no_dxil = request;
    no_dxil.dxil = ShaderBlob{psv_only.data(), psv_only.size()};
    const ShaderModule no_dxil_module = IntegrateTranslatedShader(no_dxil);
    SX_REQUIRE(!no_dxil_module.ok);
    SX_REQUIRE(HasDiagnosticContaining(no_dxil_module.diagnostics, "no DXIL part"));

    ShaderIntegrationRequest no_entry = request;
    no_entry.entry_point.clear();
    SX_REQUIRE(!IntegrateTranslatedShader(no_entry).ok);

    ShaderIntegrationRequest spaced_entry = request;
    spaced_entry.entry_point = "main ps";
    SX_REQUIRE(!IntegrateTranslatedShader(spaced_entry).ok);

    ShaderIntegrationRequest no_version = request;
    no_version.dxil_version = 0;
    SX_REQUIRE(!IntegrateTranslatedShader(no_version).ok);
}

void TestBindingsPlanEmpty() {
    const BindingLayout layout = PlanBindings({});
    SX_REQUIRE(layout.views.empty());
    SX_REQUIRE(layout.samplers.empty());
    SX_REQUIRE(!layout.needs_view_heap);
    SX_REQUIRE(!layout.needs_sampler_heap);

    // A render target view is not a shader binding.
    const BindingLayout with_rtv = PlanBindings({DescriptorKind::RenderTargetView, DescriptorKind::Sampler});
    SX_REQUIRE(with_rtv.views.empty());
    SX_REQUIRE(with_rtv.samplers.size() == 1);
    SX_REQUIRE(!with_rtv.needs_view_heap);
}

// --- 7. Extended console slots, rectangle lists and the bottom of the pipe ---

void TestSampleMaskOverride() {
    // The mask the console's own default holds is already what a one-sample
    // state covers, so nothing is bound.
    SampleMaskRequest full;
    full.mask = kFullSampleMask;
    full.sample_count = 1;
    SampleMaskPlan plan = PlanSampleMaskOverride(full);
    SX_REQUIRE(plan.action == SampleMaskAction::Keep);
    SX_REQUIRE(plan.mask == 1u);
    SX_REQUIRE(plan.diagnostic.empty());

    // A mask that clears one of four samples is carried by a variant.
    SampleMaskRequest odd;
    odd.mask = 0x5u;
    odd.sample_count = 4;
    plan = PlanSampleMaskOverride(odd);
    SX_REQUIRE(plan.action == SampleMaskAction::BindVariant);
    SX_REQUIRE(plan.mask == 0x5u);
    SX_REQUIRE(!plan.bits_dropped);

    // Bits above the target's sample count name samples it does not have.
    SampleMaskRequest wide;
    wide.mask = 0xFFFFFFFFu;
    wide.sample_count = 4;
    plan = PlanSampleMaskOverride(wide);
    SX_REQUIRE(plan.mask == 0xFu);
    SX_REQUIRE(plan.bits_dropped);
    // Every bit the target has is set, so there is still nothing to bind.
    SX_REQUIRE(plan.action == SampleMaskAction::Keep);

    // Thirty-two samples is the whole word and is covered without a shift.
    SampleMaskRequest last_sample;
    last_sample.mask = 0x80000000u;
    last_sample.sample_count = 32;
    plan = PlanSampleMaskOverride(last_sample);
    SX_REQUIRE(plan.mask == 0x80000000u);
    SX_REQUIRE(plan.action == SampleMaskAction::BindVariant);

    // A state with no pixel shader has no mask to override.
    SampleMaskRequest no_ps;
    no_ps.mask = 0u;
    no_ps.sample_count = 4;
    no_ps.pixel_shader_present = false;
    plan = PlanSampleMaskOverride(no_ps);
    SX_REQUIRE(plan.action == SampleMaskAction::Drop);
    SX_REQUIRE(plan.diagnostic.find("no pixel shader") != std::string::npos);

    // A sample count outside one to thirty-two is not a state the host made.
    SampleMaskRequest no_samples;
    no_samples.sample_count = 0;
    plan = PlanSampleMaskOverride(no_samples);
    SX_REQUIRE(plan.action == SampleMaskAction::Drop);
    SampleMaskRequest too_many;
    too_many.sample_count = kMaxRasterizerSamples + 1;
    SX_REQUIRE(PlanSampleMaskOverride(too_many).action == SampleMaskAction::Drop);

    // A mask of zero clears every sample and is a real override.
    SampleMaskRequest none;
    none.mask = 0u;
    none.sample_count = 2;
    plan = PlanSampleMaskOverride(none);
    SX_REQUIRE(plan.action == SampleMaskAction::BindVariant);
    SX_REQUIRE(plan.mask == 0u);
}

void TestDerivedPipelineState() {
    DerivedPipelineRequest request;
    // No base at all.
    DerivedPipelinePlan plan = PlanDerivedPipelineState(request);
    SX_REQUIRE(plan.action == DerivedPipelineAction::Refuse);
    SX_REQUIRE(plan.diagnostic.find("without the base") != std::string::npos);

    // A base and nothing overridden but the console hint: the base is handed
    // back and the hint is noted rather than acted on.
    request.has_base = true;
    request.requests_depth_acceleration = true;
    plan = PlanDerivedPipelineState(request);
    SX_REQUIRE(plan.action == DerivedPipelineAction::ReuseBase);
    SX_REQUIRE(plan.depth_acceleration_ignored);

    // An override needs the description the base was built from.
    request.overridden_states = 2;
    plan = PlanDerivedPipelineState(request);
    SX_REQUIRE(plan.action == DerivedPipelineAction::Refuse);
    SX_REQUIRE(plan.diagnostic.find("description was not kept") != std::string::npos);

    request.base_description_kept = true;
    plan = PlanDerivedPipelineState(request);
    SX_REQUIRE(plan.action == DerivedPipelineAction::RebuildFromBase);
    SX_REQUIRE(plan.diagnostic.empty());
    SX_REQUIRE(plan.depth_acceleration_ignored);

    // Without the hint there is nothing to note.
    request.requests_depth_acceleration = false;
    SX_REQUIRE(!PlanDerivedPipelineState(request).depth_acceleration_ignored);
}

void TestUploadMemoryPlanning() {
    UploadMemoryRequest request;
    request.bytes = 64;
    UploadMemoryPlan plan = PlanUploadMemory(request);
    SX_REQUIRE(plan.ok);
    SX_REQUIRE(!plan.reuse_slice);
    // The console's own alignment is raised to the host's placement alignment.
    SX_REQUIRE(plan.alignment == kUploadMemoryAlignment);
    SX_REQUIRE(plan.size == kUploadMemoryAlignment);

    // A slice with room is reused and no heap is made.
    request.has_slice = true;
    request.remaining_bytes = kUploadMemoryAlignment;
    plan = PlanUploadMemory(request);
    SX_REQUIRE(plan.ok);
    SX_REQUIRE(plan.reuse_slice);
    SX_REQUIRE(plan.size == 0u);

    // The last byte of the slice is what decides it, not the count of bytes.
    request.remaining_bytes = kUploadMemoryAlignment - 1u;
    plan = PlanUploadMemory(request);
    SX_REQUIRE(plan.ok);
    SX_REQUIRE(!plan.reuse_slice);

    // A wider title alignment is kept and the size is rounded to it.
    request = UploadMemoryRequest{};
    request.bytes = 1000;
    request.alignment = 1024;
    plan = PlanUploadMemory(request);
    SX_REQUIRE(plan.ok);
    SX_REQUIRE(plan.alignment == 1024u);
    SX_REQUIRE(plan.size == 1024u);

    // What the host cannot be asked for is refused.
    SX_REQUIRE(!PlanUploadMemory(UploadMemoryRequest{}).ok);
    UploadMemoryRequest bad_alignment;
    bad_alignment.bytes = 16;
    bad_alignment.alignment = 48;
    plan = PlanUploadMemory(bad_alignment);
    SX_REQUIRE(!plan.ok);
    SX_REQUIRE(plan.diagnostic.find("power of two") != std::string::npos);
}

void TestRectListDraws() {
    RectListDraw draw;
    draw.topology = ConsolePrimitiveTopology::TriangleList;
    draw.vertex_count = 7;
    RectListPlan plan = PlanRectListDraw(draw);
    SX_REQUIRE(plan.action == RectListAction::Forward);
    SX_REQUIRE(plan.host_topology == HostTopology::TriangleList);
    SX_REQUIRE(plan.quad_count == 0u);
    SX_REQUIRE(plan.index_count == 0u);
    SX_REQUIRE(plan.expansion_draw_count == 0u);

    // Four vertices are one rectangle: a single quad is the two triangles a
    // four-vertex triangle strip builds, so the strip substitution serves it.
    draw.topology = ConsolePrimitiveTopology::RectangleList;
    draw.vertex_count = 4;
    plan = PlanRectListDraw(draw);
    SX_REQUIRE(plan.action == RectListAction::SubstituteStrip);
    SX_REQUIRE(plan.host_topology == HostTopology::TriangleStrip);
    SX_REQUIRE(plan.quad_count == 1u);
    SX_REQUIRE(plan.index_count == 6u);
    SX_REQUIRE(plan.expansion_draw_count == 1u);
    SX_REQUIRE(plan.diagnostic.empty());

    // Issue #1077: sixteen vertices are four rectangles. One strip over the
    // whole list would connect quad i to quad i+1, so the draw is served by the
    // per-quad expansion: six indices per quad, one four-vertex draw per quad.
    draw.vertex_count = 16;
    plan = PlanRectListDraw(draw);
    SX_REQUIRE(plan.action == RectListAction::ExpandQuads);
    SX_REQUIRE(plan.host_topology == HostTopology::TriangleStrip);
    SX_REQUIRE(plan.quad_count == 4u);
    SX_REQUIRE(plan.index_count == 24u);
    SX_REQUIRE(plan.expansion_draw_count == 4u);
    SX_REQUIRE(plan.diagnostic.empty());

    // A quad list is the same four vertices per primitive and takes the same
    // expansion past one quad.
    draw.topology = ConsolePrimitiveTopology::QuadList;
    plan = PlanRectListDraw(draw);
    SX_REQUIRE(plan.action == RectListAction::ExpandQuads);
    SX_REQUIRE(plan.quad_count == 4u);

    // A single quad of a quad list is still the strip substitution.
    draw.vertex_count = 4;
    SX_REQUIRE(PlanRectListDraw(draw).action == RectListAction::SubstituteStrip);

    // Part of a rectangle is not a rectangle.
    draw.vertex_count = 6;
    plan = PlanRectListDraw(draw);
    SX_REQUIRE(plan.action == RectListAction::Refuse);
    SX_REQUIRE(plan.diagnostic.find("part of a rectangle") != std::string::npos);

    // No rectangles at all.
    draw.vertex_count = 0;
    SX_REQUIRE(PlanRectListDraw(draw).action == RectListAction::Refuse);

    // A draw of no instances records nothing and is not a defect.
    draw.vertex_count = 8;
    draw.instance_count = 0;
    plan = PlanRectListDraw(draw);
    SX_REQUIRE(plan.action == RectListAction::Forward);

    // Issue #1077: a state whose own geometry shader owns the primitive is no
    // longer dropped. The per-quad expansion hands it each quad's own two
    // triangles, one four-vertex strip (or the six-index expansion) per quad.
    draw.instance_count = 1;
    draw.pipeline_has_geometry_shader = true;
    plan = PlanRectListDraw(draw);
    SX_REQUIRE(plan.action == RectListAction::ExpandQuads);
    SX_REQUIRE(plan.quad_count == 2u);
    SX_REQUIRE(plan.expansion_draw_count == 2u);
    SX_REQUIRE(plan.diagnostic.empty());
    // Even a single quad under that state takes the explicit expansion, so the
    // geometry shader is handed triangles rather than a strip primitive.
    draw.vertex_count = 4;
    plan = PlanRectListDraw(draw);
    SX_REQUIRE(plan.action == RectListAction::ExpandQuads);
    SX_REQUIRE(plan.quad_count == 1u);
    SX_REQUIRE(plan.index_count == 6u);

    // An expansion that would not fit 32-bit indices is refused rather than
    // wrapped into indices that name the wrong vertices.
    draw.pipeline_has_geometry_shader = false;
    draw.vertex_count = (0xFFFFFFFFull / 6ull + 1ull) * 4ull;
    plan = PlanRectListDraw(draw);
    SX_REQUIRE(plan.action == RectListAction::Refuse);
    SX_REQUIRE(plan.diagnostic.find("too large") != std::string::npos);

    // Every action has its own name.
    SX_REQUIRE(RectListActionName(RectListAction::Forward) == "Forward");
    SX_REQUIRE(RectListActionName(RectListAction::SubstituteStrip) == "SubstituteStrip");
    SX_REQUIRE(RectListActionName(RectListAction::ExpandQuads) == "ExpandQuads");
    SX_REQUIRE(RectListActionName(RectListAction::Refuse) == "Refuse");
}

void TestRectListIndexExpansion() {
    // Issue #1077: three quads expand to exactly two triangles each, six
    // indices per quad, in the 0,1,2 then 2,1,3 order, and quad i never names a
    // vertex of quad i+1.
    std::vector<std::uint32_t> indices;
    BuildRectListIndices(3, 0, indices);
    SX_REQUIRE(indices.size() == 18u);
    const std::uint32_t expected[18] = {0u, 1u, 2u, 2u, 1u, 3u,
                                        4u, 5u, 6u, 6u, 5u, 7u,
                                        8u, 9u, 10u, 10u, 9u, 11u};
    for (std::size_t i = 0; i < 18u; ++i) SX_REQUIRE(indices[i] == expected[i]);
    // Every quad's six indices name only that quad's four vertices.
    for (std::uint32_t quad = 0; quad < 3u; ++quad) {
        const std::uint32_t base = quad * 4u;
        for (std::uint32_t k = 0; k < 6u; ++k) {
            const std::uint32_t index = indices[quad * 6u + k];
            SX_REQUIRE(index >= base);
            SX_REQUIRE(index < base + 4u);
        }
    }

    // A base vertex shifts every index and nothing else changes.
    BuildRectListIndices(2, 12, indices);
    SX_REQUIRE(indices.size() == 12u);
    SX_REQUIRE(indices[0] == 12u);
    SX_REQUIRE(indices[5] == 15u);
    SX_REQUIRE(indices[6] == 16u);
    SX_REQUIRE(indices[11] == 19u);

    // No quads expand to no indices, and a previous result is replaced.
    BuildRectListIndices(0, 0, indices);
    SX_REQUIRE(indices.empty());
}

void TestBottomOfPipeWritesAndWaits() {
    BottomOfPipeFences fences;
    BottomOfPipeCommand write;
    write.op = BottomOfPipeOp::Write64;
    write.address = 0x1000u;
    write.value = 0x1122334455667788ull;

    // A write nobody armed is the ordinary case: it is applied after the
    // submission.
    BottomOfPipePlan plan = PlanBottomOfPipe({write}, fences);
    SX_REQUIRE(plan.ok());
    SX_REQUIRE(plan.writes.size() == 1);
    SX_REQUIRE(plan.waits.empty());

    // The same value waited for before anything armed it can never complete.
    BottomOfPipeCommand wait = write;
    wait.op = BottomOfPipeOp::Wait64;
    plan = PlanBottomOfPipe({wait}, fences);
    SX_REQUIRE(!plan.ok());
    SX_REQUIRE(plan.refused == 1);
    SX_REQUIRE(plan.notes[0].find("never complete") != std::string::npos);

    // Once the write is queued behind a fence, the wait is honoured and is
    // ordered before the submission.
    BottomOfPipeFence armed;
    armed.id = 7;
    armed.value = 3;
    fences.Arm(write.address, write.value, armed);
    BottomOfPipeFence looked_up;
    SX_REQUIRE(fences.Lookup(write.address, write.value, &looked_up));
    SX_REQUIRE(looked_up.id == 7u);
    SX_REQUIRE(looked_up.value == 3u);
    plan = PlanBottomOfPipe({wait}, fences);
    SX_REQUIRE(plan.ok());
    SX_REQUIRE(plan.waits.size() == 1);
    SX_REQUIRE(plan.writes.empty());

    // A wait for another value on the same address is another value.
    BottomOfPipeCommand other_value = wait;
    other_value.value += 1;
    SX_REQUIRE(!PlanBottomOfPipe({other_value}, fences).ok());

    // Order is kept: writes are applied in the order they were recorded and
    // waits are ordered in theirs.
    BottomOfPipeCommand second = write;
    second.address = 0x2000u;
    plan = PlanBottomOfPipe({write, second}, fences);
    SX_REQUIRE(plan.writes.size() == 2);
    SX_REQUIRE(plan.writes[0].address == 0x1000u);
    SX_REQUIRE(plan.writes[1].address == 0x2000u);

    // A 32-bit write of a wider value keeps its low word and says so.
    BottomOfPipeCommand wide = write;
    wide.op = BottomOfPipeOp::Write32;
    plan = PlanBottomOfPipe({wide}, fences);
    SX_REQUIRE(plan.ok());
    SX_REQUIRE(plan.truncated == 1);
    SX_REQUIRE(plan.writes[0].value == 0x55667788ull);

    // A timestamp is a write of the GPU clock and is counted apart.
    BottomOfPipeCommand timestamp = write;
    timestamp.op = BottomOfPipeOp::Timestamp;
    plan = PlanBottomOfPipe({timestamp}, fences);
    SX_REQUIRE(plan.ok());
    SX_REQUIRE(plan.timestamps == 1);
    SX_REQUIRE(plan.writes.size() == 1);

    // The two addresses the host cannot touch are refused rather than guessed.
    BottomOfPipeCommand unresolved = write;
    unresolved.address_resolves = false;
    plan = PlanBottomOfPipe({unresolved}, fences);
    SX_REQUIRE(!plan.ok());
    SX_REQUIRE(plan.notes[0].find("does not own") != std::string::npos);
    BottomOfPipeCommand no_address = write;
    no_address.address = 0;
    SX_REQUIRE(!PlanBottomOfPipe({no_address}, fences).ok());

    // Nothing recorded is a plan that does nothing.
    plan = PlanBottomOfPipe({}, fences);
    SX_REQUIRE(plan.ok());
    SX_REQUIRE(plan.writes.empty() && plan.waits.empty());
}

// --- 3b. Bulk descriptor copies and table indirection (#174, F44) ---------

void TestBulkCopyNamesItsRules() {
    SX_REQUIRE(CopyRunRuleName(CopyRunRule::Direct) == "direct");
    SX_REQUIRE(CopyRunRuleName(CopyRunRule::StagePerDescriptor) == "stage-per-descriptor");
    SX_REQUIRE(CopyRunRuleName(CopyRunRule::Refused) == "refused");
}

void TestBulkCopyTranslatesAHostToHostRunWhole() {
    // One heap the host made whole: its handles are host memory, so a run of
    // sixteen descriptors is one host copy and nothing is staged.
    const std::vector<DescriptorHeapSpan> spans = {
        {0x1000, 4096, 32, false},
    };
    const std::uint64_t dst[1] = {0x1100};
    const std::uint64_t src[1] = {0x1200};
    const std::uint32_t size[1] = {16};
    const BulkCopyPlan plan = PlanBulkDescriptorCopy(1, dst, size, 1, src, size, 0, spans);
    SX_REQUIRE(plan.ok());
    SX_REQUIRE(!plan.needs_staging);
    SX_REQUIRE(plan.host_type == 0);  // D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
    SX_REQUIRE(plan.segments.size() == 1);
    const CopySegment& segment = plan.segments[0];
    SX_REQUIRE(segment.dst_run == 0 && segment.src_run == 0);
    SX_REQUIRE(segment.dst_offset == 0 && segment.src_offset == 0);
    SX_REQUIRE(segment.count == 16);
    SX_REQUIRE(segment.dst_rule == CopyRunRule::Direct);
    SX_REQUIRE(segment.src_rule == CopyRunRule::Direct);
    SX_REQUIRE(segment.dst_span == 0);
    SX_REQUIRE(!segment.staged());
}

void TestBulkCopyStagesAMirroredRun() {
    // A heap larger than the host's view limit is served through the mirror,
    // whose host slots are not the console's order, so a run from it is placed
    // descriptor by descriptor: the plan says so for every run, and for a run of
    // one just as much, because that descriptor still has to be given a slot.
    const std::vector<DescriptorHeapSpan> spans = {
        {0x40000000ull, 32ull * 1024, 32, true},
    };
    const std::uint64_t dst[2] = {0x40000000ull, 0x40000000ull + 32 * 100};
    const std::uint64_t src[2] = {0x40000000ull + 32 * 4, 0x40000000ull + 32 * 200};
    const std::uint32_t size[2] = {64, 1};
    const BulkCopyPlan plan = PlanBulkDescriptorCopy(2, dst, size, 2, src, size, 3, spans);
    SX_REQUIRE(plan.ok());
    SX_REQUIRE(plan.needs_staging);
    SX_REQUIRE(plan.host_type == 3);  // a console type the host also has
    SX_REQUIRE(plan.segments.size() == 2);
    SX_REQUIRE(plan.segments[0].dst_run == 0 && plan.segments[0].src_run == 0);
    SX_REQUIRE(plan.segments[0].count == 64);
    SX_REQUIRE(plan.segments[0].dst_rule == CopyRunRule::StagePerDescriptor);
    SX_REQUIRE(plan.segments[0].src_rule == CopyRunRule::StagePerDescriptor);
    SX_REQUIRE(plan.segments[1].dst_run == 1 && plan.segments[1].src_run == 1);
    SX_REQUIRE(plan.segments[1].count == 1);
    SX_REQUIRE(plan.segments[1].staged());
}

void TestBulkCopyStreamsRunsThatDoNotLineUp() {
    // D3D12 copies the destination runs and the source runs as two streams of
    // descriptors, so the two lists need not have the same shape: one
    // destination run of eight can be answered by two source runs of four, and
    // the plan splits the destination run where the source runs meet.
    const std::vector<DescriptorHeapSpan> spans = {
        {0x1000, 4096, 32, false},
    };
    const std::uint64_t dst[1] = {0x1100};
    const std::uint32_t dst_size[1] = {8};
    const std::uint64_t src[2] = {0x1200, 0x1300};
    const std::uint32_t src_size[2] = {4, 4};
    const BulkCopyPlan plan = PlanBulkDescriptorCopy(1, dst, dst_size, 2, src, src_size, 0, spans);
    SX_REQUIRE(plan.ok());
    SX_REQUIRE(!plan.needs_staging);
    SX_REQUIRE(plan.segments.size() == 2);
    SX_REQUIRE(plan.segments[0].dst_run == 0 && plan.segments[0].dst_offset == 0);
    SX_REQUIRE(plan.segments[0].src_run == 0 && plan.segments[0].src_offset == 0);
    SX_REQUIRE(plan.segments[0].count == 4);
    SX_REQUIRE(plan.segments[1].dst_run == 0 && plan.segments[1].dst_offset == 4);
    SX_REQUIRE(plan.segments[1].src_run == 1 && plan.segments[1].src_offset == 0);
    SX_REQUIRE(plan.segments[1].count == 4);
}

void TestBulkCopyAcceptsRunsOfNothing() {
    const std::vector<DescriptorHeapSpan> spans = {
        {0x1000, 4096, 32, false},
    };
    // A run of no descriptors is a no-op and not a refusal: D3D12 copies nothing
    // for it, and the runs beside it still move.
    {
        const std::uint64_t dst[2] = {0x1100, 0x1104};
        const std::uint64_t src[2] = {0x1200, 0x1204};
        const std::uint32_t dst_size[2] = {0, 4};
        const std::uint32_t src_size[2] = {0, 4};
        const BulkCopyPlan plan =
            PlanBulkDescriptorCopy(2, dst, dst_size, 2, src, src_size, 0, spans);
        SX_REQUIRE(plan.ok());
        SX_REQUIRE(plan.segments.size() == 1);
        SX_REQUIRE(plan.segments[0].dst_run == 1 && plan.segments[0].src_run == 1);
        SX_REQUIRE(plan.segments[0].count == 4);
    }
    // A call that copies nothing at all is a plan that does nothing, and it is
    // not a refusal either.
    {
        const std::uint64_t start[1] = {0x1100};
        const std::uint32_t zero[1] = {0};
        const BulkCopyPlan plan = PlanBulkDescriptorCopy(1, start, zero, 1, start, zero, 0, spans);
        SX_REQUIRE(plan.ok());
        SX_REQUIRE(plan.segments.empty());
    }
    // A null size array names one descriptor per run, which is what D3D12 reads
    // it as, so two runs of one are two segments of one.
    {
        const std::uint64_t dst[2] = {0x1100, 0x1120};
        const std::uint64_t src[2] = {0x1200, 0x1220};
        const BulkCopyPlan plan = PlanBulkDescriptorCopy(2, dst, nullptr, 2, src, nullptr, 0, spans);
        SX_REQUIRE(plan.ok());
        SX_REQUIRE(plan.segments.size() == 2);
        SX_REQUIRE(plan.segments[0].count == 1);
        SX_REQUIRE(plan.segments[1].count == 1);
    }
}

void TestBulkCopyRefusesWhatItCannotAccount() {
    const std::vector<DescriptorHeapSpan> spans = {
        {0x1000, 4096, 32, false},
    };
    // A run past the end of a mirrored span names descriptors the mirror never
    // placed, and the pool has no slot to answer for them.
    {
        const std::vector<DescriptorHeapSpan> mirrored = {
            {0x40000000ull, 32ull * 16, 32, true},
        };
        const std::uint64_t start[1] = {0x40000000ull + 32 * 15};
        const std::uint32_t size[1] = {4};
        const BulkCopyPlan plan =
            PlanBulkDescriptorCopy(1, start, size, 1, start, size, 0, mirrored);
        SX_REQUIRE(!plan.ok());
        SX_REQUIRE(plan.segments.empty());
        SX_REQUIRE(!plan.diagnostic.empty());
    }
    // A handle that names no span of a mirrored heap is host memory the title
    // computed from a heap the host made whole, so it is copied whole and not
    // refused.
    {
        const std::uint64_t dst[1] = {0x9999};
        const std::uint64_t src[1] = {0x1100};
        const std::uint32_t size[1] = {1};
        const BulkCopyPlan plan = PlanBulkDescriptorCopy(1, dst, size, 1, src, size, 0, spans);
        SX_REQUIRE(plan.ok());
        SX_REQUIRE(plan.segments.size() == 1);
        SX_REQUIRE(plan.segments[0].dst_rule == CopyRunRule::Direct);
        SX_REQUIRE(plan.segments[0].dst_span == kInvalidSpan);
        SX_REQUIRE(!plan.needs_staging);
    }
    // The two streams have to carry the same number of descriptors: eight
    // destinations cannot be answered by four sources.
    {
        const std::uint64_t dst[1] = {0x1100};
        const std::uint64_t src[1] = {0x1200};
        const std::uint32_t dst_size[1] = {8};
        const std::uint32_t src_size[1] = {4};
        const BulkCopyPlan plan =
            PlanBulkDescriptorCopy(1, dst, dst_size, 1, src, src_size, 0, spans);
        SX_REQUIRE(!plan.ok());
        SX_REQUIRE(plan.segments.empty());
        SX_REQUIRE(!plan.diagnostic.empty());
    }
    // A console type past the host's own names CBV_SRV_UAV, which is the clamp
    // every other heap type in the shim already takes.
    {
        const std::uint64_t start[1] = {0x1100};
        const std::uint32_t size[1] = {1};
        const BulkCopyPlan plan = PlanBulkDescriptorCopy(1, start, size, 1, start, size, 7, spans);
        SX_REQUIRE(plan.ok());
        SX_REQUIRE(plan.host_type == 0);
    }
}

void TestTableIndirectionMetadata() {
    // A 64-slot table of 32-byte descriptors: every entry is aligned to 32 bytes
    // (shift 5) and two entries the shader indexes are 32 bytes apart.
    const TableIndirectionPlan table = PlanTableIndirection(64, 32);
    SX_REQUIRE(table.ok);
    SX_REQUIRE(table.slots.size() == 64);
    for (const TableSlotMetadata& slot : table.slots) {
        SX_REQUIRE(slot.alignment_shift == 5);
        SX_REQUIRE(slot.stride == 32);
        SX_REQUIRE(!slot.rtas_structure_marker);
    }
    // A 64-byte table is aligned to 64.
    const TableIndirectionPlan wide = PlanTableIndirection(8, 64);
    SX_REQUIRE(wide.ok);
    SX_REQUIRE(wide.slots.size() == 8);
    SX_REQUIRE(wide.slots[0].alignment_shift == 6);
    SX_REQUIRE(wide.slots[0].stride == 64);
    // Nothing a shader could index is published for a table of no slots or of a
    // descriptor size the runner does not know.
    SX_REQUIRE(!PlanTableIndirection(0, 32).ok);
    SX_REQUIRE(!PlanTableIndirection(4, 48).ok);
    SX_REQUIRE(!PlanTableIndirection(4, 0).ok);

    // Issue #772: the plan names the root parameter the metadata buffer binds
    // at, the host slot after the console signature's own parameters, so no
    // console parameter index moves.
    SX_REQUIRE(table.root_parameter == 0u);
    const TableIndirectionPlan with_console = PlanTableIndirection(6, 32, 3);
    SX_REQUIRE(with_console.ok);
    SX_REQUIRE(with_console.root_parameter == 3u);
    SX_REQUIRE(wide.root_parameter == 0u);

    // The words the metadata buffer carries: three words per slot, the
    // alignment shift, the stride and the acceleration-structure marker.
    const std::vector<std::uint32_t> words = EncodeTableIndirectionMetadata(with_console);
    SX_REQUIRE(words.size() == 6u * kTableIndirectionWordsPerSlot);
    for (std::uint32_t i = 0; i < 6u; ++i) {
        SX_REQUIRE(words[i * kTableIndirectionWordsPerSlot + 0u] == 5u);
        SX_REQUIRE(words[i * kTableIndirectionWordsPerSlot + 1u] == 32u);
        SX_REQUIRE(words[i * kTableIndirectionWordsPerSlot + 2u] == 0u);
    }
    const std::vector<std::uint32_t> wide_words = EncodeTableIndirectionMetadata(wide);
    SX_REQUIRE(wide_words.size() == 8u * kTableIndirectionWordsPerSlot);
    SX_REQUIRE(wide_words[0] == 6u);
    SX_REQUIRE(wide_words[1] == 64u);
    SX_REQUIRE(wide_words[2] == 0u);
    // A refused plan encodes to no words, and a slot that names an
    // acceleration structure carries its marker as the third word.
    SX_REQUIRE(EncodeTableIndirectionMetadata(PlanTableIndirection(0, 32)).empty());
    SX_REQUIRE(EncodeTableIndirectionMetadata(PlanTableIndirection(4, 48)).empty());
    TableIndirectionPlan marked = PlanTableIndirection(2, 64, 1);
    SX_REQUIRE(marked.ok);
    marked.slots[1].rtas_structure_marker = true;
    const std::vector<std::uint32_t> marked_words = EncodeTableIndirectionMetadata(marked);
    SX_REQUIRE(marked_words.size() == 2u * kTableIndirectionWordsPerSlot);
    SX_REQUIRE(marked_words[2] == 0u);
    SX_REQUIRE(marked_words[kTableIndirectionWordsPerSlot + 2u] == 1u);
    SX_REQUIRE(marked.root_parameter == 1u);
}

void TestExtendedSlotNames() {
    for (const SampleMaskAction action : {SampleMaskAction::Keep, SampleMaskAction::BindVariant,
                                         SampleMaskAction::Drop}) {
        SX_REQUIRE(SampleMaskActionName(action) != "Unknown");
    }
    for (const DerivedPipelineAction action : {DerivedPipelineAction::ReuseBase,
                                              DerivedPipelineAction::RebuildFromBase,
                                              DerivedPipelineAction::Refuse}) {
        SX_REQUIRE(DerivedPipelineActionName(action) != "Unknown");
    }
    for (const RectListAction action :
         {RectListAction::Forward, RectListAction::SubstituteStrip, RectListAction::Refuse}) {
        SX_REQUIRE(RectListActionName(action) != "Unknown");
    }
    for (const ConsolePrimitiveTopology topology : {ConsolePrimitiveTopology::TriangleList,
                                                    ConsolePrimitiveTopology::RectangleList,
                                                    ConsolePrimitiveTopology::QuadList}) {
        SX_REQUIRE(ConsolePrimitiveTopologyName(topology) != "Unknown");
    }
    for (const BottomOfPipeOp op : {BottomOfPipeOp::Write32, BottomOfPipeOp::Write64,
                                    BottomOfPipeOp::Wait32, BottomOfPipeOp::Wait64,
                                    BottomOfPipeOp::Timestamp}) {
        SX_REQUIRE(BottomOfPipeOpName(op) != "Unknown");
    }
}

}  // namespace

// --- 4b. PresentX composition, scaling and HDR10 (#152) --------------------

void TestPresentComposition() {
    PresentTarget target = ReadyTarget();

    // One plane is the frame and nothing else: no composition and no scaling.
    PresentPlane frame;
    frame.resource_count = 1;
    frame.first_resource = reinterpret_cast<const void*>(0x1000);
    frame.source_width = 1280;
    frame.source_height = 720;
    ConsolePresent single;
    single.plane_count = 1;
    single.planes = &frame;
    const PresentCompositionPlan plain = PlanPresentComposition(single, target, false);
    SX_REQUIRE(plain.plane_count == 1);
    SX_REQUIRE(!plain.composed);
    SX_REQUIRE(!plain.scaled);
    SX_REQUIRE(plain.planes[0].overlay == false);
    SX_REQUIRE(plain.planes[0].destination.left == 0 && plain.planes[0].destination.top == 0);
    SX_REQUIRE(plain.planes[0].destination.right == 1280 && plain.planes[0].destination.bottom == 720);
    SX_REQUIRE(!plain.hdr10);
    SX_REQUIRE(plain.color_space == PresentColorSpace::RgbFullG22NoneP709);

    // A HUD layer in its own rectangle is composed over the frame.
    PresentPlane hud;
    hud.resource_count = 1;
    hud.first_resource = reinterpret_cast<const void*>(0x2000);
    hud.source_width = 320;
    hud.source_height = 180;
    hud.has_destination_rect = true;
    hud.destination_rect = Rect{880, 480, 1160, 630};  // 280x150, not the layer's 320x180
    PresentPlane planes[2] = {frame, hud};
    ConsolePresent two;
    two.plane_count = 2;
    two.planes = planes;
    const PresentCompositionPlan composed = PlanPresentComposition(two, target, false);
    SX_REQUIRE(composed.plane_count == 2);
    SX_REQUIRE(composed.composed);
    SX_REQUIRE(composed.planes[1].overlay);
    SX_REQUIRE(composed.planes[1].destination.left == 880);
    SX_REQUIRE(composed.planes[1].destination.right == 1160);
    // The layer is not its destination's size, so the composition scales it.
    SX_REQUIRE(composed.planes[1].scale);
    SX_REQUIRE(composed.scaled);
    SX_REQUIRE(!composed.planes[0].scale);

    // A layer that is exactly its destination's size needs no scaling.
    PresentPlane full_hud = hud;
    full_hud.source_width = 320;
    full_hud.source_height = 180;
    full_hud.destination_rect = Rect{0, 0, 320, 180};
    PresentPlane same_size[2] = {frame, full_hud};
    ConsolePresent same;
    same.plane_count = 2;
    same.planes = same_size;
    const PresentCompositionPlan unscaled = PlanPresentComposition(same, target, false);
    SX_REQUIRE(unscaled.composed);
    SX_REQUIRE(!unscaled.planes[1].scale);
    SX_REQUIRE(!unscaled.scaled);

    // A layer outside the back buffer is clamped into it; one entirely outside is
    // not composed at all, and says so.
    PresentPlane clamped = full_hud;
    clamped.destination_rect = Rect{1200, 700, 1500, 900};
    PresentPlane clamped_planes[2] = {frame, clamped};
    ConsolePresent clamp_present;
    clamp_present.plane_count = 2;
    clamp_present.planes = clamped_planes;
    const PresentCompositionPlan clamp_plan = PlanPresentComposition(clamp_present, target, false);
    SX_REQUIRE(clamp_plan.plane_count == 2);
    SX_REQUIRE(clamp_plan.planes[1].destination.right == 1280);
    SX_REQUIRE(clamp_plan.planes[1].destination.bottom == 720);

    PresentPlane off_screen = full_hud;
    off_screen.destination_rect = Rect{2000, 1000, 2100, 1100};
    PresentPlane off_planes[2] = {frame, off_screen};
    ConsolePresent off_present;
    off_present.plane_count = 2;
    off_present.planes = off_planes;
    const PresentCompositionPlan off_plan = PlanPresentComposition(off_present, target, false);
    SX_REQUIRE(off_plan.plane_count == 1);
    SX_REQUIRE(!off_plan.diagnostics.empty());

    // A layer with no resource is skipped, and a present naming more planes than
    // the controller has layers composes the first four and says so.
    PresentPlane empty_layer = full_hud;
    empty_layer.resource_count = 0;
    PresentPlane skip_planes[2] = {frame, empty_layer};
    ConsolePresent skip_present;
    skip_present.plane_count = 2;
    skip_present.planes = skip_planes;
    const PresentCompositionPlan skip_plan = PlanPresentComposition(skip_present, target, false);
    SX_REQUIRE(skip_plan.plane_count == 1);
    SX_REQUIRE(!skip_plan.composed);

    PresentPlane many[6] = {frame, hud, hud, hud, hud, hud};
    for (PresentPlane& plane : many) {
        plane.resource_count = 1;
        plane.first_resource = reinterpret_cast<const void*>(0x3000);
        plane.has_destination_rect = true;
        plane.destination_rect = Rect{0, 0, 64, 64};
    }
    ConsolePresent six;
    six.plane_count = 6;
    six.planes = many;
    const PresentCompositionPlan six_plan = PlanPresentComposition(six, target, true);
    SX_REQUIRE(six_plan.plane_count == kMaxPresentPlanes);
    SX_REQUIRE(!six_plan.diagnostics.empty());

    // HDR10 is a 10-bit back buffer plus the presenter's request, and nothing else.
    PresentTarget hdr_target = ReadyTarget();
    hdr_target.back_buffer_format = 24;  // DXGI_FORMAT_R10G10B10A2_UNORM
    SX_REQUIRE(PlanPresentComposition(single, hdr_target, false).color_space ==
               PresentColorSpace::RgbFullG22NoneP709);
    const PresentCompositionPlan hdr = PlanPresentComposition(single, hdr_target, true);
    SX_REQUIRE(hdr.hdr10);
    SX_REQUIRE(hdr.color_space == PresentColorSpace::RgbFullG2084NoneP2020);
    // A request on an 8-bit chain stays in the sRGB space and says why.
    const PresentCompositionPlan not_hdr = PlanPresentComposition(single, target, true);
    SX_REQUIRE(!not_hdr.hdr10);
    SX_REQUIRE(not_hdr.color_space == PresentColorSpace::RgbFullG22NoneP709);
    SX_REQUIRE(!not_hdr.diagnostics.empty());
}

// --- F71: cross-dimension SRVs, console formats and the upload debounce ---

void TestSrvTranslation() {
    // A matching 2D view of a 2D resource forwards untouched.
    SrvTranslationRequest plain;
    plain.resource_dimension = ResourceDimension::Texture2D;
    plain.resource_format = kFormatB5G6R5Unorm;
    plain.view_dimension = SrvDimension::Texture2D;
    plain.view_format = kFormatB5G6R5Unorm;
    SrvTranslationPlan plan = PlanSrvTranslation(plain);
    SX_REQUIRE(plan.action == SrvTranslationAction::Translate);
    SX_REQUIRE(plan.view_dimension == SrvDimension::Texture2D);
    SX_REQUIRE(plan.view_format == kFormatB5G6R5Unorm);
    // The console's B5G6R5 reads alpha as 1; the desktop's has no fourth
    // channel, so the fourth component is pinned.
    SX_REQUIRE(plan.component_mapping[3] == SrvComponentMapping::ForceValue1);
    SX_REQUIRE(plan.component_mapping[0] == SrvComponentMapping::FromMemory0);
    SX_REQUIRE(EncodeSrvComponentMapping(plan.component_mapping) == 0x1A88u);
    // The encoding of the default mapping, for the rule to be checkable.
    SrvTranslationRequest default_mapping = plain;
    default_mapping.view_format = 32;  // DXGI_FORMAT_R8G8B8A8_UNORM
    plan = PlanSrvTranslation(default_mapping);
    SX_REQUIRE(plan.action == SrvTranslationAction::Forward);

    // A 3D resource viewed as a 2D array: the slice named becomes the W
    // offset, one slice deep.
    SrvTranslationRequest cube_slice;
    cube_slice.resource_dimension = ResourceDimension::Texture3D;
    cube_slice.resource_depth_or_array_size = 6;
    cube_slice.view_dimension = SrvDimension::Texture2DArray;
    cube_slice.view_mip_slice = 2;
    cube_slice.view_array_slice = 4;
    cube_slice.view_array_size = 1;
    cube_slice.view_format = 32;
    plan = PlanSrvTranslation(cube_slice);
    SX_REQUIRE(plan.action == SrvTranslationAction::Translate);
    SX_REQUIRE(plan.view_dimension == SrvDimension::Texture3D);
    SX_REQUIRE(plan.mip_slice == 2);
    SX_REQUIRE(plan.first_w_slice == 4);
    SX_REQUIRE(plan.w_size == 1);

    // A plain 2D view of a 3D resource is the top slice, one deep.
    SrvTranslationRequest plain_2d_of_3d = cube_slice;
    plain_2d_of_3d.view_dimension = SrvDimension::Texture2D;
    plain_2d_of_3d.view_array_slice = 0;
    plan = PlanSrvTranslation(plain_2d_of_3d);
    SX_REQUIRE(plan.action == SrvTranslationAction::Translate);
    SX_REQUIRE(plan.view_dimension == SrvDimension::Texture3D);
    SX_REQUIRE(plan.first_w_slice == 0);
    SX_REQUIRE(plan.w_size == 1);

    // A 2DArray span running past the depth is clamped to what is there.
    SrvTranslationRequest over_run = cube_slice;
    over_run.view_array_slice = 4;
    over_run.view_array_size = 4;
    plan = PlanSrvTranslation(over_run);
    SX_REQUIRE(plan.action == SrvTranslationAction::Translate);
    SX_REQUIRE(plan.first_w_slice == 4);
    SX_REQUIRE(plan.w_size == 2);
    SX_REQUIRE(plan.note.find("clamped") != std::string::npos);

    // A slice past the depth is refused whole: there is nothing to view.
    SrvTranslationRequest past_end = cube_slice;
    past_end.view_array_slice = 6;
    plan = PlanSrvTranslation(past_end);
    SX_REQUIRE(plan.action == SrvTranslationAction::Refuse);
    SX_REQUIRE(!plan.note.empty());

    // A 2D resource viewed as 1D keeps its mip range in the 2D form.
    SrvTranslationRequest one_d_of_2d;
    one_d_of_2d.resource_dimension = ResourceDimension::Texture2D;
    one_d_of_2d.view_dimension = SrvDimension::Texture1D;
    one_d_of_2d.view_mip_slice = 3;
    one_d_of_2d.view_format = 32;
    plan = PlanSrvTranslation(one_d_of_2d);
    SX_REQUIRE(plan.action == SrvTranslationAction::Translate);
    SX_REQUIRE(plan.view_dimension == SrvDimension::Texture2D);
    SX_REQUIRE(plan.mip_slice == 3);

    // A view whose dimension has no equivalent on its resource is refused
    // with the reason, which is what keeps a device removal from forming. A
    // cube view of a 1D resource is the shape the host cannot serve; a cube
    // view of a 2D resource, by contrast, is the host's own cubemap form and
    // is forwarded untouched above.
    SrvTranslationRequest cube_of_1d;
    cube_of_1d.resource_dimension = ResourceDimension::Texture1D;
    cube_of_1d.view_dimension = SrvDimension::TextureCube;
    plan = PlanSrvTranslation(cube_of_1d);
    SX_REQUIRE(plan.action == SrvTranslationAction::Refuse);

    // A cube view of a 2D resource is the host's own cubemap form: forwarded.
    SrvTranslationRequest cube_of_2d;
    cube_of_2d.resource_dimension = ResourceDimension::Texture2D;
    cube_of_2d.view_dimension = SrvDimension::TextureCube;
    plan = PlanSrvTranslation(cube_of_2d);
    SX_REQUIRE(plan.action == SrvTranslationAction::Forward);

    // A buffer is only ever a buffer view: a 2D view of one is refused rather
    // than forwarded to a host that would remove the device over it.
    SrvTranslationRequest buffer_as_2d;
    buffer_as_2d.resource_dimension = ResourceDimension::Buffer;
    buffer_as_2d.view_dimension = SrvDimension::Texture2D;
    plan = PlanSrvTranslation(buffer_as_2d);
    SX_REQUIRE(plan.action == SrvTranslationAction::Refuse);

    // A buffer view of a buffer is forwarded untouched.
    SrvTranslationRequest buffer_as_buffer;
    buffer_as_buffer.resource_dimension = ResourceDimension::Buffer;
    buffer_as_buffer.view_dimension = SrvDimension::Buffer;
    plan = PlanSrvTranslation(buffer_as_buffer);
    SX_REQUIRE(plan.action == SrvTranslationAction::Forward);
}

void TestStencilPlaneSrvFormat() {
    // Plane 0 is not the stencil plane's business.
    StencilPlanePlan plan = PlanStencilPlaneSrvFormat(kFormatD32FloatS8X24Uint, 21, 0);
    SX_REQUIRE(!plan.apply);

    // The stencil plane of a D32S8 resource is viewed as its X-typeless form.
    plan = PlanStencilPlaneSrvFormat(kFormatD32FloatS8X24Uint, 20, 1);
    SX_REQUIRE(plan.apply);
    SX_REQUIRE(plan.view_format == kFormatX32TypelessG8X24Uint);

    // A view that already names the stencil format passes untouched.
    plan = PlanStencilPlaneSrvFormat(kFormatD32FloatS8X24Uint, kFormatX32TypelessG8X24Uint, 1);
    SX_REQUIRE(!plan.apply);

    // The D24S8 family answers the same way with its own formats.
    plan = PlanStencilPlaneSrvFormat(kFormatD24UnormS8Uint, 45, 1);
    SX_REQUIRE(plan.apply);
    SX_REQUIRE(plan.view_format == kFormatX24TypelessG8Uint);

    // A resource that has no stencil plane is left alone.
    plan = PlanStencilPlaneSrvFormat(32, 32, 1);
    SX_REQUIRE(!plan.apply);
}

void TestRenderTargetStandIn() {
    std::string note;
    const std::uint32_t standin = PlanRenderTargetResourceFormat(kFormatR9G9B9E5SharedExp, note);
    SX_REQUIRE(standin == kFormatR11G11B10Float);
    SX_REQUIRE(note.find("R11G11B10") != std::string::npos);

    // Every other format is created as it was named.
    note.clear();
    SX_REQUIRE(PlanRenderTargetResourceFormat(32, note) == 32);
    SX_REQUIRE(note.empty());
}

void TestTextureUploadTiming() {
    // Nothing pending, nothing to decide.
    TextureUploadTimingRequest request;
    request.pending_ns = ~0ull;
    SX_REQUIRE(PlanTextureUploadTiming(request) == TextureUploadTiming::None);

    // A fresh streamed write waits out the debounce.
    request.pending_ns = 0;
    request.dirty_row_fraction = 0.1;
    request.debounce_ns = kDefaultTextureUploadDebounceNs;
    SX_REQUIRE(PlanTextureUploadTiming(request) == TextureUploadTiming::KeepWaiting);
    request.pending_ns = kDefaultTextureUploadDebounceNs - 1;
    SX_REQUIRE(PlanTextureUploadTiming(request) == TextureUploadTiming::KeepWaiting);

    // Past the debounce it uploads.
    request.pending_ns = kDefaultTextureUploadDebounceNs;
    SX_REQUIRE(PlanTextureUploadTiming(request) == TextureUploadTiming::UploadNow);
    request.pending_ns = kDefaultTextureUploadDebounceNs * 4;
    SX_REQUIRE(PlanTextureUploadTiming(request) == TextureUploadTiming::UploadNow);

    // A CPU-written video frame - one write that covers most of the rows -
    // uploads at once whatever the clock says.
    request.pending_ns = 0;
    request.dirty_row_fraction = kVideoFrameDirtyFraction;
    SX_REQUIRE(PlanTextureUploadTiming(request) == TextureUploadTiming::UploadNow);
    request.dirty_row_fraction = 1.0;
    SX_REQUIRE(PlanTextureUploadTiming(request) == TextureUploadTiming::UploadNow);

    // A run that named its own debounce is served by it.
    request.dirty_row_fraction = 0.0;
    request.pending_ns = 1000;
    request.debounce_ns = 999;
    SX_REQUIRE(PlanTextureUploadTiming(request) == TextureUploadTiming::UploadNow);
    request.debounce_ns = 1001;
    SX_REQUIRE(PlanTextureUploadTiming(request) == TextureUploadTiming::KeepWaiting);

    // A debounce of zero is no debounce: the next flush uploads.
    request.pending_ns = 0;
    request.debounce_ns = 0;
    SX_REQUIRE(PlanTextureUploadTiming(request) == TextureUploadTiming::UploadNow);
}

// --- Issue #944: copy shape compatibility ---------------------------------

void TestCopyShapeCompatibility() {
    auto texture2d = []() {
        CopyShape shape;
        shape.dimension = 3;  // Texture2D
        shape.format = 28;    // R8G8B8A8_UNORM
        shape.width = 64;
        shape.height = 64;
        shape.depth_or_array_size = 1;
        shape.mip_levels = 1;
        shape.sample_count = 1;
        shape.subresource = 0;
        return shape;
    };
    auto region = [&]() {
        CopyCompatibilityRequest request;
        request.region = true;
        request.dst = texture2d();
        request.src = texture2d();
        return request;
    };

    // A matching whole-resource copy and a matching region copy are accepted.
    {
        CopyCompatibilityRequest request;
        request.region = false;
        request.dst = texture2d();
        request.src = texture2d();
        const CopyCompatibilityPlan plan = PlanCopyCompatibility(request);
        SX_REQUIRE(plan.kind == CopyPlanKind::CopyResource);
        SX_REQUIRE(plan.reason == CopyRefusalReason::None);
        SX_REQUIRE(!plan.clipped);
    }
    {
        const CopyCompatibilityPlan plan = PlanCopyCompatibility(region());
        SX_REQUIRE(plan.kind == CopyPlanKind::CopyRegion);
        SX_REQUIRE(plan.reason == CopyRefusalReason::None);
        SX_REQUIRE(!plan.clipped);
        SX_REQUIRE(plan.source_box.left == 0u);
        SX_REQUIRE(plan.source_box.right == 64u);
        SX_REQUIRE(plan.source_box.bottom == 64u);
    }

    // A region that runs past the destination origin is clipped inside both.
    {
        CopyCompatibilityRequest request = region();
        request.dst_x = 32;
        request.dst_y = 32;
        const CopyCompatibilityPlan plan = PlanCopyCompatibility(request);
        SX_REQUIRE(plan.kind == CopyPlanKind::CopyRegion);
        SX_REQUIRE(plan.clipped);
        SX_REQUIRE(plan.dst_x == 32u);
        SX_REQUIRE(plan.source_box.right == 32u);
        SX_REQUIRE(plan.source_box.bottom == 32u);
        SX_REQUIRE(plan.source_box.back == 1u);
    }
    // A source box that runs past the source resource is clipped to it.
    {
        CopyCompatibilityRequest request = region();
        request.has_source_box = true;
        request.source_box = {0, 0, 0, 100, 80, 1};
        const CopyCompatibilityPlan plan = PlanCopyCompatibility(request);
        SX_REQUIRE(plan.kind == CopyPlanKind::CopyRegion);
        SX_REQUIRE(plan.clipped);
        SX_REQUIRE(plan.source_box.right == 64u);
        SX_REQUIRE(plan.source_box.bottom == 64u);
    }
    // A region with no intersection is refused with its own reason.
    {
        CopyCompatibilityRequest request = region();
        request.dst_x = 64;
        const CopyCompatibilityPlan plan = PlanCopyCompatibility(request);
        SX_REQUIRE(plan.kind == CopyPlanKind::Refuse);
        SX_REQUIRE(plan.reason == CopyRefusalReason::EmptyRegion);
        request = region();
        request.has_source_box = true;
        request.source_box = {10, 10, 0, 10, 20, 1};
        SX_REQUIRE(PlanCopyCompatibility(request).reason == CopyRefusalReason::EmptyRegion);
    }

    // Whole-resource extents must match.
    {
        CopyCompatibilityRequest request;
        request.region = false;
        request.dst = texture2d();
        request.src = texture2d();
        request.src.width = 128;
        SX_REQUIRE(PlanCopyCompatibility(request).reason == CopyRefusalReason::ExtentMismatch);
    }

    // Unequal sample count is refused.
    {
        CopyCompatibilityRequest request = region();
        request.src.sample_count = 4;
        const CopyCompatibilityPlan plan = PlanCopyCompatibility(request);
        SX_REQUIRE(plan.kind == CopyPlanKind::Refuse);
        SX_REQUIRE(plan.reason == CopyRefusalReason::SampleCountMismatch);
    }

    // A mip or array index past the resource is refused.
    {
        CopyCompatibilityRequest request = region();
        request.dst.depth_or_array_size = 4;
        request.dst.mip_levels = 3;
        request.dst.subresource = 11;  // mip 2 of slice 3
        request.src = request.dst;
        SX_REQUIRE(PlanCopyCompatibility(request).kind == CopyPlanKind::CopyRegion);
        request.dst.subresource = 12;
        request.src.subresource = 12;
        SX_REQUIRE(PlanCopyCompatibility(request).reason ==
                   CopyRefusalReason::SubresourceOutOfRange);
    }
    {
        CopyCompatibilityRequest request = region();
        request.dst.subresource = 1;  // mip 1 of a one-mip texture
        SX_REQUIRE(PlanCopyCompatibility(request).reason ==
                   CopyRefusalReason::SubresourceOutOfRange);
    }

    // Block-compressed against uncompressed, and different uncompressed faces.
    {
        CopyCompatibilityRequest request = region();
        request.src.format = 71;  // BC1_UNORM
        SX_REQUIRE(PlanCopyCompatibility(request).reason ==
                   CopyRefusalReason::BcUncompressedMismatch);
        request.src.format = 10;  // R16G16B16A16_FLOAT
        SX_REQUIRE(PlanCopyCompatibility(request).reason ==
                   CopyRefusalReason::FormatFamilyMismatch);
        request.src.format = 27;  // R8G8B8A8_TYPELESS
        SX_REQUIRE(PlanCopyCompatibility(request).kind == CopyPlanKind::CopyRegion);
        request.src.format = 29;  // R8G8B8A8_UNORM_SRGB
        SX_REQUIRE(PlanCopyCompatibility(request).kind == CopyPlanKind::CopyRegion);
    }

    // A raw buffer against a texture, whole-resource and region alike.
    CopyShape buffer;
    buffer.dimension = 1;
    buffer.format = 0;
    buffer.width = 4096;
    buffer.height = 1;
    buffer.depth_or_array_size = 1;
    {
        CopyCompatibilityRequest request;
        request.region = false;
        request.dst = texture2d();
        request.src = buffer;
        const CopyCompatibilityPlan plan = PlanCopyCompatibility(request);
        SX_REQUIRE(plan.kind == CopyPlanKind::Refuse);
        SX_REQUIRE(plan.reason == CopyRefusalReason::BufferToTexture);
        SX_REQUIRE(CopyRefusalReasonName(plan.reason) == "buffer-to-texture-copy");
        std::swap(request.dst, request.src);
        SX_REQUIRE(PlanCopyCompatibility(request).reason == CopyRefusalReason::TextureToBuffer);
    }
    {
        CopyCompatibilityRequest request = region();
        request.src = buffer;
        SX_REQUIRE(PlanCopyCompatibility(request).reason == CopyRefusalReason::BufferToTexture);
    }

    // Dimensions must agree; a placed footprint takes the other side's shape.
    {
        CopyCompatibilityRequest request = region();
        request.src.dimension = 4;  // Texture3D
        SX_REQUIRE(PlanCopyCompatibility(request).reason == CopyRefusalReason::DimensionMismatch);
        request = region();
        request.src.footprint = true;
        request.src.format = 28;
        request.src.width = 64;
        request.src.height = 64;
        request.src.depth_or_array_size = 1;
        const CopyCompatibilityPlan plan = PlanCopyCompatibility(request);
        SX_REQUIRE(plan.kind == CopyPlanKind::CopyRegion);
        SX_REQUIRE(!plan.clipped);
    }

    // Every outcome has its own name.
    SX_REQUIRE(CopyPlanKindName(CopyPlanKind::CopyResource) == "copy-resource");
    SX_REQUIRE(CopyPlanKindName(CopyPlanKind::CopyRegion) == "copy-region");
    SX_REQUIRE(CopyPlanKindName(CopyPlanKind::Refuse) == "refuse");
    SX_REQUIRE(CopyRefusalReasonName(CopyRefusalReason::SampleCountMismatch) ==
               "sample-count-mismatch");
    SX_REQUIRE(CopyRefusalReasonName(CopyRefusalReason::SubresourceOutOfRange) ==
               "subresource-out-of-range");
    SX_REQUIRE(CopyRefusalReasonName(CopyRefusalReason::BcUncompressedMismatch) ==
               "bc-vs-uncompressed");
    SX_REQUIRE(CopyRefusalReasonName(CopyRefusalReason::EmptyRegion) == "empty-region");
    SX_REQUIRE(CopyRefusalReasonName(CopyRefusalReason::ExtentMismatch) == "extent-mismatch");
}

// --- Issue #928: resolve validation ---------------------------------------

void TestResolveValidationPlan() {
    auto texture2d = []() {
        ResolveShape shape;
        shape.dimension = 3;  // Texture2D
        shape.width = 64;
        shape.height = 64;
        shape.depth_or_array_size = 1;
        shape.mip_levels = 1;
        shape.sample_count = 1;
        shape.subresource = 0;
        return shape;
    };
    auto request = [&]() {
        ResolveValidationRequest r;
        r.dst = texture2d();
        r.src = texture2d();
        r.src.sample_count = 4;
        return r;
    };

    // A matching pair records whole, with the whole selected mip or its rect.
    {
        const ResolveValidationPlan plan = PlanResolveValidation(request());
        SX_REQUIRE(plan.kind == ResolvePlanKind::ResolveWhole);
        SX_REQUIRE(plan.reason == ResolveRefusalReason::None);
        SX_REQUIRE(plan.dst_mip == 0u);
        SX_REQUIRE(plan.src_mip == 0u);
        SX_REQUIRE(plan.rect.left == 0u);
        SX_REQUIRE(plan.rect.top == 0u);
        SX_REQUIRE(plan.rect.right == 64u);
        SX_REQUIRE(plan.rect.bottom == 64u);
    }
    {
        ResolveValidationRequest r = request();
        r.has_source_rect = true;
        r.source_rect = {4, 8, 20, 30};
        const ResolveValidationPlan plan = PlanResolveValidation(r);
        SX_REQUIRE(plan.kind == ResolvePlanKind::ResolveWhole);
        SX_REQUIRE(plan.rect.left == 4u);
        SX_REQUIRE(plan.rect.top == 8u);
        SX_REQUIRE(plan.rect.right == 20u);
        SX_REQUIRE(plan.rect.bottom == 30u);
    }

    // An unlike base extent records a region bounded by both selected mips.
    {
        ResolveValidationRequest r = request();
        r.dst.width = 32;
        r.dst.height = 32;
        const ResolveValidationPlan plan = PlanResolveValidation(r);
        SX_REQUIRE(plan.kind == ResolvePlanKind::ResolveRegion);
        SX_REQUIRE(plan.reason == ResolveRefusalReason::None);
        SX_REQUIRE(plan.rect.left == 0u);
        SX_REQUIRE(plan.rect.top == 0u);
        SX_REQUIRE(plan.rect.right == 32u);
        SX_REQUIRE(plan.rect.bottom == 32u);
    }
    // A rectangle larger than the bounded region is clipped to it.
    {
        ResolveValidationRequest r = request();
        r.dst.width = 32;
        r.dst.height = 32;
        r.has_source_rect = true;
        r.source_rect = {8, 8, 48, 48};
        const ResolveValidationPlan plan = PlanResolveValidation(r);
        SX_REQUIRE(plan.kind == ResolvePlanKind::ResolveRegion);
        SX_REQUIRE(plan.rect.left == 8u);
        SX_REQUIRE(plan.rect.top == 8u);
        SX_REQUIRE(plan.rect.right == 32u);
        SX_REQUIRE(plan.rect.bottom == 32u);
    }
    // An unlike array size also records a region bounded by both mips.
    {
        ResolveValidationRequest r = request();
        r.dst.depth_or_array_size = 2;
        r.src.depth_or_array_size = 1;
        const ResolveValidationPlan plan = PlanResolveValidation(r);
        SX_REQUIRE(plan.kind == ResolvePlanKind::ResolveRegion);
        SX_REQUIRE(plan.rect.right == 64u);
        SX_REQUIRE(plan.rect.bottom == 64u);
    }
    // An unlike mip selection records the region bounded by both selected mips.
    {
        ResolveValidationRequest r = request();
        r.dst.mip_levels = 2;
        r.dst.subresource = 1;  // mip 1: 32x32
        r.src.mip_levels = 1;
        r.src.subresource = 0;  // mip 0: 64x64
        const ResolveValidationPlan plan = PlanResolveValidation(r);
        SX_REQUIRE(plan.kind == ResolvePlanKind::ResolveRegion);
        SX_REQUIRE(plan.dst_mip == 1u);
        SX_REQUIRE(plan.src_mip == 0u);
        SX_REQUIRE(plan.rect.right == 32u);
        SX_REQUIRE(plan.rect.bottom == 32u);
    }

    // A 3D texture is refused, source and destination alike.
    {
        ResolveValidationRequest r = request();
        r.src.dimension = 4;  // Texture3D
        const ResolveValidationPlan plan = PlanResolveValidation(r);
        SX_REQUIRE(plan.kind == ResolvePlanKind::Refuse);
        SX_REQUIRE(plan.reason == ResolveRefusalReason::NotTexture2D);
        r = request();
        r.dst.dimension = 4;
        SX_REQUIRE(PlanResolveValidation(r).reason == ResolveRefusalReason::NotTexture2D);
    }
    // A single-sample source is refused.
    {
        ResolveValidationRequest r = request();
        r.src.sample_count = 1;
        const ResolveValidationPlan plan = PlanResolveValidation(r);
        SX_REQUIRE(plan.kind == ResolvePlanKind::Refuse);
        SX_REQUIRE(plan.reason == ResolveRefusalReason::SingleSampleSource);
    }
    // A destination that is not single-sampled is refused.
    {
        ResolveValidationRequest r = request();
        r.dst.sample_count = 4;
        const ResolveValidationPlan plan = PlanResolveValidation(r);
        SX_REQUIRE(plan.kind == ResolvePlanKind::Refuse);
        SX_REQUIRE(plan.reason == ResolveRefusalReason::DestinationSampleCount);
    }
    // An out-of-range subresource on either side is refused.
    {
        ResolveValidationRequest r = request();
        r.dst.subresource = 2;
        SX_REQUIRE(PlanResolveValidation(r).reason ==
                   ResolveRefusalReason::SubresourceOutOfRange);
        r = request();
        r.src.mip_levels = 2;
        r.src.depth_or_array_size = 2;
        r.src.subresource = 4;  // mips * slices is 4
        SX_REQUIRE(PlanResolveValidation(r).reason ==
                   ResolveRefusalReason::SubresourceOutOfRange);
    }
    // A rectangle outside the selected source mip extent is refused.
    {
        ResolveValidationRequest r = request();
        r.has_source_rect = true;
        r.source_rect = {0, 0, 65, 64};
        SX_REQUIRE(PlanResolveValidation(r).reason ==
                   ResolveRefusalReason::MipExtentOutsideRect);
        r.source_rect = {10, 10, 10, 20};
        SX_REQUIRE(PlanResolveValidation(r).reason ==
                   ResolveRefusalReason::MipExtentOutsideRect);
        r.source_rect = {60, 0, 70, 10};
        SX_REQUIRE(PlanResolveValidation(r).reason ==
                   ResolveRefusalReason::MipExtentOutsideRect);
    }

    // Every outcome has its own name.
    SX_REQUIRE(ResolvePlanKindName(ResolvePlanKind::ResolveWhole) == "resolve-whole");
    SX_REQUIRE(ResolvePlanKindName(ResolvePlanKind::ResolveRegion) == "resolve-region");
    SX_REQUIRE(ResolvePlanKindName(ResolvePlanKind::Refuse) == "refuse");
    SX_REQUIRE(ResolveRefusalReasonName(ResolveRefusalReason::NotTexture2D) ==
               "not-2d-texture");
    SX_REQUIRE(ResolveRefusalReasonName(ResolveRefusalReason::SingleSampleSource) ==
               "single-sample-source");
    SX_REQUIRE(ResolveRefusalReasonName(ResolveRefusalReason::DestinationSampleCount) ==
               "dest-sample-count");
    SX_REQUIRE(ResolveRefusalReasonName(ResolveRefusalReason::SubresourceOutOfRange) ==
               "subresource-out-of-range");
    SX_REQUIRE(ResolveRefusalReasonName(ResolveRefusalReason::MipExtentOutsideRect) ==
               "mip-extent-outside-rect");
}

int main() {
    TestDeviceRoleMapFollowsAnchors();
    TestDeviceRoleMapReportsASegmentThatDisagrees();
    TestDeviceRoleMapRejectsWeakAnchors();
    TestDeviceRoleMapWithoutAnchorsResolvesNothing();
    TestDeviceRoleMapReportsAnAnchorBelowTheBaseline();
    TestQueueRoleMap();
    TestEveryRoleHasAName();
    TestDeviceCreationTranslation();
    TestDeviceCreationWithoutDebugFlags();
    TestFenceTranslationPreservesIdentityAndValue();
    TestSubmissionTranslation();
    TestPresentReleasePaths();
    TestPresentBlit();
    TestPresentRegionPaths();
    TestPresentWithoutSwapChain();
    TestStrategySelection();
    TestHeapPlans();
    TestHandleResolution();
    TestConstantBufferViewTranslation();
    TestLoudOnce();
    TestShaderIntegrationAcceptsV1Output();
    TestShaderIntegrationRefusesWhatD3D12WouldRefuse();
    TestBindingsPlanEmpty();
    TestSampleMaskOverride();
    TestDerivedPipelineState();
    TestUploadMemoryPlanning();
    TestRectListDraws();
    TestRectListIndexExpansion();
    TestPresentComposition();
    TestBottomOfPipeWritesAndWaits();
    TestExtendedSlotNames();
    TestBulkCopyNamesItsRules();
    TestBulkCopyTranslatesAHostToHostRunWhole();
    TestBulkCopyStagesAMirroredRun();
    TestBulkCopyStreamsRunsThatDoNotLineUp();
    TestBulkCopyAcceptsRunsOfNothing();
    TestBulkCopyRefusesWhatItCannotAccount();
    TestTableIndirectionMetadata();
    TestSrvTranslation();
    TestStencilPlaneSrvFormat();
    TestRenderTargetStandIn();
    TestTextureUploadTiming();
    TestCopyShapeCompatibility();
    TestResolveValidationPlan();

    std::printf("test_d3d12x_translate: all checks passed\n");
    return 0;
}
