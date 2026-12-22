// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1003: the device-free decisions behind VK_KHR_synchronization2 and
// VK_KHR_timeline_semaphore. The same planning helpers the Vulkan backend feeds
// from its physical-device probe and barrier/submit paths are checked here with
// no loader, no display and no GPU, so the portable Linux host target and the
// Windows CPU target cover the feature fallback, barrier masks and monotonic
// timeline rules.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>

#include "blackwall/gpu/vulkan_backend.h"

namespace {

using blackwall::gpu::vk::PlanSyncBarrier;
using blackwall::gpu::vk::PlanSyncFeatures;
using blackwall::gpu::vk::SyncBarrierPlan;
using blackwall::gpu::vk::SyncFeatureCaps;
using blackwall::gpu::vk::SyncFeaturePlan;
using blackwall::gpu::vk::TimelineSignalAdvances;
using blackwall::gpu::vk::TimelineSubmitValid;

void TestFeatureProbeAndFallback() {
    // Vulkan 1.0 with neither extension and neither feature enabled: both
    // paths stay off and the backend keeps the legacy barrier/semaphore path.
    SyncFeatureCaps absent;
    absent.api_version_major = 1;
    absent.api_version_minor = 0;
    const SyncFeaturePlan off = PlanSyncFeatures(absent);
    SX_REQUIRE(!off.supports_synchronization2);
    SX_REQUIRE(!off.supports_timeline_semaphore);
    SX_REQUIRE(!off.enable_synchronization2);
    SX_REQUIRE(!off.enable_timeline_semaphore);
    SX_REQUIRE(!off.enable_synchronization2_extension);
    SX_REQUIRE(!off.enable_timeline_semaphore_extension);

    // Vulkan 1.2 core carries timeline semaphores but not synchronization2.
    SyncFeatureCaps core12;
    core12.api_version_major = 1;
    core12.api_version_minor = 2;
    core12.timeline_semaphore_feature = true;
    const SyncFeaturePlan only_timeline = PlanSyncFeatures(core12);
    SX_REQUIRE(!only_timeline.supports_synchronization2);
    SX_REQUIRE(only_timeline.supports_timeline_semaphore);
    SX_REQUIRE(only_timeline.enable_timeline_semaphore);
    SX_REQUIRE(!only_timeline.enable_timeline_semaphore_extension);

    // Vulkan 1.3 core carries both without enabling either extension.
    SyncFeatureCaps core13;
    core13.api_version_major = 1;
    core13.api_version_minor = 3;
    core13.synchronization2_feature = true;
    core13.timeline_semaphore_feature = true;
    const SyncFeaturePlan core_both = PlanSyncFeatures(core13);
    SX_REQUIRE(core_both.supports_synchronization2);
    SX_REQUIRE(core_both.supports_timeline_semaphore);
    SX_REQUIRE(core_both.enable_synchronization2);
    SX_REQUIRE(core_both.enable_timeline_semaphore);
    SX_REQUIRE(!core_both.enable_synchronization2_extension);
    SX_REQUIRE(!core_both.enable_timeline_semaphore_extension);

    // Vulkan 1.1 can still take both through the KHR extensions.
    SyncFeatureCaps extension;
    extension.api_version_major = 1;
    extension.api_version_minor = 1;
    extension.synchronization2_extension = true;
    extension.timeline_semaphore_extension = true;
    extension.synchronization2_feature = true;
    extension.timeline_semaphore_feature = true;
    const SyncFeaturePlan ext_both = PlanSyncFeatures(extension);
    SX_REQUIRE(ext_both.supports_synchronization2);
    SX_REQUIRE(ext_both.supports_timeline_semaphore);
    SX_REQUIRE(ext_both.enable_synchronization2_extension);
    SX_REQUIRE(ext_both.enable_timeline_semaphore_extension);

    // An extension alone, or a feature bit reported without the extension or
    // core version that carries it, never enables the path.
    SyncFeatureCaps ext_without_feature = extension;
    ext_without_feature.synchronization2_feature = false;
    ext_without_feature.timeline_semaphore_feature = false;
    const SyncFeaturePlan refused = PlanSyncFeatures(ext_without_feature);
    SX_REQUIRE(!refused.supports_synchronization2);
    SX_REQUIRE(!refused.supports_timeline_semaphore);
    SX_REQUIRE(!refused.enable_synchronization2_extension);
    SX_REQUIRE(!refused.enable_timeline_semaphore_extension);

    SyncFeatureCaps feature_without_api = absent;
    feature_without_api.synchronization2_feature = true;
    feature_without_api.timeline_semaphore_feature = true;
    const SyncFeaturePlan api_refused = PlanSyncFeatures(feature_without_api);
    SX_REQUIRE(!api_refused.enable_synchronization2);
    SX_REQUIRE(!api_refused.enable_timeline_semaphore);
}

void TestBarrierMasks() {
    // 64-bit synchronization2 masks keep every legacy stage/access bit and
    // preserve zero masks for a one-sided barrier.
    const SyncBarrierPlan all = PlanSyncBarrier(
        blackwall::gpu::vk::kPipelineStageAllCommandsBit,
        blackwall::gpu::vk::kAccessMemoryWriteBit,
        blackwall::gpu::vk::kPipelineStageComputeShaderBit,
        blackwall::gpu::vk::kAccessShaderReadBit |
            blackwall::gpu::vk::kAccessShaderWriteBit);
    SX_REQUIRE(all.src_stage == 0x00010000u);
    SX_REQUIRE(all.src_access == 0x00010000u);
    SX_REQUIRE(all.dst_stage == 0x00000800u);
    SX_REQUIRE(all.dst_access == 0x00000060u);

    const SyncBarrierPlan image = PlanSyncBarrier(
        blackwall::gpu::vk::kPipelineStageTransferBit,
        blackwall::gpu::vk::kAccessTransferWriteBit,
        blackwall::gpu::vk::kPipelineStageFragmentShaderBit,
        blackwall::gpu::vk::kAccessShaderReadBit);
    SX_REQUIRE(image.src_stage == 0x00001000u);
    SX_REQUIRE(image.src_access == 0x00001000u);
    SX_REQUIRE(image.dst_stage == 0x00000080u);
    SX_REQUIRE(image.dst_access == 0x00000020u);

    const SyncBarrierPlan empty = PlanSyncBarrier(0u, 0u, 0u, 0u);
    SX_REQUIRE(empty.src_stage == 0u);
    SX_REQUIRE(empty.src_access == 0u);
    SX_REQUIRE(empty.dst_stage == 0u);
    SX_REQUIRE(empty.dst_access == 0u);
}

void TestTimelineRules() {
    // Host and device signals must move the queue timeline strictly forward.
    SX_REQUIRE(TimelineSignalAdvances(0u, 1u));
    SX_REQUIRE(TimelineSignalAdvances(4u, 5u));
    SX_REQUIRE(!TimelineSignalAdvances(4u, 4u));
    SX_REQUIRE(!TimelineSignalAdvances(4u, 3u));
    SX_REQUIRE(!TimelineSignalAdvances(0u, 0u));

    // A submit with no wait only needs a fresh signal value.
    SX_REQUIRE(TimelineSubmitValid(0u, 0u, 1u));
    SX_REQUIRE(!TimelineSubmitValid(0u, 0u, 0u));
    SX_REQUIRE(!TimelineSubmitValid(2u, 0u, 1u));

    // Device-to-device ordering waits on an earlier value and signals a later
    // one; a signal at or below the wait would deadlock the submit.
    SX_REQUIRE(TimelineSubmitValid(1u, 1u, 2u));
    SX_REQUIRE(TimelineSubmitValid(0u, 1u, 2u));
    SX_REQUIRE(!TimelineSubmitValid(1u, 2u, 2u));
    SX_REQUIRE(!TimelineSubmitValid(1u, 3u, 2u));
    SX_REQUIRE(!TimelineSubmitValid(1u, 1u, 1u));
}

}  // namespace

int main() {
    TestFeatureProbeAndFallback();
    TestBarrierMasks();
    TestTimelineRules();
    std::puts("test_vulkan_sync2: all checks passed");
    return 0;
}
