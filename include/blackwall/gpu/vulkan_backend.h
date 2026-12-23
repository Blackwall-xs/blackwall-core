// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/vulkan_bridge.h"
#include "blackwall/gpu/vulkan_memory_allocator.h"
#include "blackwall/gpu/vulkan_translate.h"

namespace blackwall {

// Issue #1006: present completion and HDR telemetry reported by the backend.
struct VulkanPresentTelemetry {
    uint64_t frames_presented = 0;
    uint64_t present_wait_calls = 0;
    uint64_t present_wait_completions = 0;
    uint64_t present_wait_timeouts = 0;
    uint64_t present_wait_failures = 0;
    uint64_t present_wait_total_ns = 0;
    uint64_t present_wait_last_ns = 0;
    uint64_t present_timing_queries = 0;
    uint64_t present_timing_records = 0;
    uint64_t last_present_id = 0;
    uint64_t last_present_time_ns = 0;
    uint64_t refresh_duration_ns = 0;
    bool present_wait_enabled = false;
    bool present_timing_enabled = false;
    bool hdr10 = false;
};

namespace gpu {
namespace vk {

// Issue #1003: the device-free decisions behind synchronization2 and timeline
// semaphore support. The backend feeds the host's probe into PlanSyncFeatures
// and builds its barriers and timeline submits from PlanSyncBarrier and the
// timeline rules below, so the portable host tests check the same decisions a
// device run takes.
struct SyncFeatureCaps {
    uint32_t api_version_major = 0;
    uint32_t api_version_minor = 0;
    bool synchronization2_extension = false;
    bool timeline_semaphore_extension = false;
    bool synchronization2_feature = false;
    bool timeline_semaphore_feature = false;
};

struct SyncFeaturePlan {
    bool supports_synchronization2 = false;
    bool supports_timeline_semaphore = false;
    bool enable_synchronization2 = false;
    bool enable_timeline_semaphore = false;
    bool enable_synchronization2_extension = false;
    bool enable_timeline_semaphore_extension = false;
};

inline SyncFeaturePlan PlanSyncFeatures(const SyncFeatureCaps& caps) {
    const bool core_sync2 =
        caps.api_version_major > 1u ||
        (caps.api_version_major == 1u && caps.api_version_minor >= 3u);
    const bool core_timeline =
        caps.api_version_major > 1u ||
        (caps.api_version_major == 1u && caps.api_version_minor >= 2u);
    SyncFeaturePlan plan;
    plan.supports_synchronization2 =
        (core_sync2 || caps.synchronization2_extension) &&
        caps.synchronization2_feature;
    plan.supports_timeline_semaphore =
        (core_timeline || caps.timeline_semaphore_extension) &&
        caps.timeline_semaphore_feature;
    plan.enable_synchronization2 = plan.supports_synchronization2;
    plan.enable_timeline_semaphore = plan.supports_timeline_semaphore;
    plan.enable_synchronization2_extension =
        plan.enable_synchronization2 && !core_sync2 &&
        caps.synchronization2_extension;
    plan.enable_timeline_semaphore_extension =
        plan.enable_timeline_semaphore && !core_timeline &&
        caps.timeline_semaphore_extension;
    return plan;
}

struct SyncBarrierPlan {
    uint64_t src_stage = 0;
    uint64_t src_access = 0;
    uint64_t dst_stage = 0;
    uint64_t dst_access = 0;
};

inline SyncBarrierPlan PlanSyncBarrier(uint32_t src_stage, uint32_t src_access,
                                       uint32_t dst_stage, uint32_t dst_access) {
    SyncBarrierPlan plan;
    plan.src_stage = static_cast<uint64_t>(src_stage);
    plan.src_access = static_cast<uint64_t>(src_access);
    plan.dst_stage = static_cast<uint64_t>(dst_stage);
    plan.dst_access = static_cast<uint64_t>(dst_access);
    return plan;
}

// A timeline semaphore value only moves forward. A host or device signal has
// to be strictly above the last value the queue assigned.
inline bool TimelineSignalAdvances(uint64_t current, uint64_t value) {
    return value > current;
}

// A device submit may wait on 0 (no wait), and its signal has to advance the
// queue timeline. A wait and signal in the same submit must target a signal
// above the wait so the submit cannot wait on itself.
inline bool TimelineSubmitValid(uint64_t current, uint64_t wait_value,
                                uint64_t signal_value) {
    if (signal_value == 0u || !TimelineSignalAdvances(current, signal_value)) {
        return false;
    }
    return wait_value == 0u || wait_value < signal_value;
}

// Issue #1004: the device-free decisions behind the descriptor-buffer and
// push-descriptor binding paths. The backend feeds the host's probe into
// PlanDescriptorBufferBinding, lays out and writes descriptors through the
// planning helpers below, and falls back to VkDescriptorSet when the path is
// unavailable. The portable host tests check the same decisions with no Vulkan
// device.

// The environment switch that arms the new binding path. Only exact "1" arms
// it; every other value leaves the legacy descriptor-set path in place.
inline bool DescriptorBufferSwitchArmed(const char* value) {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

struct DescriptorBufferCaps {
    bool descriptor_buffer_extension = false;
    bool descriptor_buffer_feature = false;
    bool push_descriptor_extension = false;
    bool buffer_device_address = false;
    bool properties2_supported = false;
    bool descriptor_buffer_banned = false;
    bool push_descriptor_banned = false;
    bool switch_armed = false;
};

struct DescriptorBufferPlan {
    bool supports_descriptor_buffer = false;
    bool supports_push_descriptors = false;
    bool enable_descriptor_buffer = false;
    bool enable_push_descriptors = false;
    bool fallback_to_descriptor_sets = true;
};

inline DescriptorBufferPlan PlanDescriptorBufferBinding(const DescriptorBufferCaps& caps) {
    DescriptorBufferPlan plan;
    plan.supports_descriptor_buffer =
        caps.properties2_supported && caps.descriptor_buffer_extension &&
        caps.descriptor_buffer_feature && caps.buffer_device_address &&
        !caps.descriptor_buffer_banned;
    plan.supports_push_descriptors =
        caps.properties2_supported && caps.push_descriptor_extension &&
        !caps.push_descriptor_banned;
    plan.enable_descriptor_buffer = caps.switch_armed && plan.supports_descriptor_buffer;
    plan.enable_push_descriptors = caps.switch_armed && plan.supports_push_descriptors;
    plan.fallback_to_descriptor_sets =
        !plan.enable_descriptor_buffer && !plan.enable_push_descriptors;
    return plan;
}

// The subset of VkPhysicalDeviceDescriptorBufferPropertiesEXT the binding path
// uses, in the backend's own form so the planning helpers take no Vulkan ABI.
struct DescriptorBufferProperties {
    uint64_t offset_alignment = 0;
    bool combined_image_sampler_single_array = false;
    bool bufferless_push_descriptors = false;
    uint32_t max_descriptor_buffer_bindings = 0;
    uint32_t max_push_descriptors = 0;
    uint64_t sampler_size = 0;
    uint64_t combined_image_sampler_size = 0;
    uint64_t sampled_image_size = 0;
    uint64_t storage_image_size = 0;
    uint64_t uniform_texel_buffer_size = 0;
    uint64_t storage_texel_buffer_size = 0;
    uint64_t uniform_buffer_size = 0;
    uint64_t storage_buffer_size = 0;
    uint64_t input_attachment_size = 0;
    uint64_t acceleration_structure_size = 0;
    uint64_t max_sampler_range = 0;
    uint64_t max_resource_range = 0;
    uint64_t address_space_size = 0;
};

inline uint64_t DescriptorBufferDescriptorSize(const DescriptorBufferProperties& props,
                                               uint32_t descriptor_type) {
    switch (descriptor_type) {
        case 0u:   // VK_DESCRIPTOR_TYPE_SAMPLER
            return props.sampler_size;
        case 1u:   // VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
            return props.combined_image_sampler_size;
        case 2u:   // VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
            return props.sampled_image_size;
        case 3u:   // VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
            return props.storage_image_size;
        case 4u:   // VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
            return props.uniform_texel_buffer_size;
        case 5u:   // VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER
            return props.storage_texel_buffer_size;
        case 6u:   // VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
        case 8u:   // VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC
            return props.uniform_buffer_size;
        case 7u:   // VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
        case 9u:   // VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC
            return props.storage_buffer_size;
        case 10u:  // VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT
            return props.input_attachment_size;
        case 1000150000u:  // VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR
            return props.acceleration_structure_size;
        default:
            return 0;
    }
}

inline uint64_t AlignDescriptorBufferOffset(uint64_t offset, uint64_t alignment) {
    if (alignment <= 1u) {
        return offset;
    }
    const uint64_t remainder = offset % alignment;
    if (remainder == 0u) {
        return offset;
    }
    const uint64_t add = alignment - remainder;
    if (offset > ~uint64_t{0} - add) {
        return ~uint64_t{0};
    }
    return offset + add;
}

struct DescriptorBufferExtractionPlan {
    bool valid = false;
    uint64_t offset = 0;
    uint64_t bytes = 0;
};

inline DescriptorBufferExtractionPlan PlanDescriptorBufferExtraction(
    uint64_t layout_size, uint64_t binding_offset, uint64_t descriptor_size,
    uint32_t array_index) {
    DescriptorBufferExtractionPlan plan;
    if (layout_size == 0u || descriptor_size == 0u) {
        return plan;
    }
    if (array_index != 0u && descriptor_size > ~uint64_t{0} / array_index) {
        return plan;
    }
    const uint64_t relative = descriptor_size * array_index;
    if (binding_offset > layout_size || relative > layout_size - binding_offset) {
        return plan;
    }
    const uint64_t offset = binding_offset + relative;
    if (descriptor_size > layout_size - offset) {
        return plan;
    }
    plan.valid = true;
    plan.offset = offset;
    plan.bytes = descriptor_size;
    return plan;
}

struct DescriptorBufferSetPlacement {
    uint64_t offset = 0;
    uint64_t size = 0;
};

struct DescriptorBufferLayoutPlan {
    bool valid = false;
    uint64_t total_size = 0;
    std::vector<DescriptorBufferSetPlacement> sets;
};

inline DescriptorBufferLayoutPlan PlanDescriptorBufferLayout(
    uint64_t layout_size, uint64_t alignment, uint32_t set_count,
    uint64_t base_offset = 0) {
    DescriptorBufferLayoutPlan plan;
    if (layout_size == 0u || set_count == 0u) {
        return plan;
    }
    if (alignment == 0u) {
        alignment = 1u;
    }
    const uint64_t first = AlignDescriptorBufferOffset(base_offset, alignment);
    if (first == ~uint64_t{0}) {
        return plan;
    }
    uint64_t cursor = first;
    plan.sets.reserve(set_count);
    for (uint32_t i = 0; i < set_count; ++i) {
        if (cursor > ~uint64_t{0} - layout_size) {
            plan.sets.clear();
            return plan;
        }
        plan.sets.push_back(DescriptorBufferSetPlacement{cursor, layout_size});
        cursor += layout_size;
        const uint64_t aligned = AlignDescriptorBufferOffset(cursor, alignment);
        if (aligned == ~uint64_t{0}) {
            plan.sets.clear();
            return plan;
        }
        cursor = aligned;
    }
    plan.valid = true;
    plan.total_size = cursor;
    return plan;
}

// Sampler descriptor byte interning: identical descriptor bytes are stored
// once and every later write reuses the same byte block.
class SamplerDescriptorInterner {
public:
    static constexpr uint32_t kNoSlot = 0xFFFFFFFFu;

    uint32_t Intern(const void* bytes, uint32_t byte_count) {
        if (bytes == nullptr || byte_count == 0u) {
            return kNoSlot;
        }
        const uint32_t existing = Find(bytes, byte_count);
        if (existing != kNoSlot) {
            ++hits_;
            return existing;
        }
        const auto* data = static_cast<const uint8_t*>(bytes);
        entries_.emplace_back(data, data + byte_count);
        return static_cast<uint32_t>(entries_.size() - 1u);
    }

    uint32_t Find(const void* bytes, uint32_t byte_count) const {
        if (bytes == nullptr || byte_count == 0u) {
            return kNoSlot;
        }
        const auto* data = static_cast<const uint8_t*>(bytes);
        for (uint32_t i = 0; i < entries_.size(); ++i) {
            const std::vector<uint8_t>& entry = entries_[i];
            if (entry.size() == byte_count &&
                std::equal(entry.begin(), entry.end(), data)) {
                return i;
            }
        }
        return kNoSlot;
    }

    const uint8_t* Bytes(uint32_t slot) const {
        if (slot >= entries_.size()) {
            return nullptr;
        }
        return entries_[slot].data();
    }

    uint32_t ByteCount(uint32_t slot) const {
        if (slot >= entries_.size()) {
            return 0u;
        }
        return static_cast<uint32_t>(entries_[slot].size());
    }

    uint32_t InternedCount() const noexcept {
        return static_cast<uint32_t>(entries_.size());
    }

    uint32_t HitCount() const noexcept { return hits_; }

private:
    std::vector<std::vector<uint8_t>> entries_;
    uint32_t hits_ = 0;
};

// Issue #1006: the device-free decisions behind HDR10/PQ swapchain
// negotiation, mastering-display metadata, and present_wait/present_timing
// pacing. The backend feeds its probe into these helpers and the tests check
// the same decisions with no device.

// VkColorSpaceKHR values the swapchain plan chooses between.
inline constexpr uint32_t kColorSpaceSrgbNonlinear = 0u;
inline constexpr uint32_t kColorSpaceHdr10St2084 = 1000104008u;
// VK_FORMAT_UNDEFINED: the surface accepts any format as presented.
inline constexpr uint32_t kFormatUndefinedSurface = 0u;

inline bool IsHdr10PresentFormat(uint32_t format) {
    return format == kFormatR10G10B10A2Unorm || format == kFormatR16G16B16A16Float;
}

struct SwapchainSurfaceFormat {
    uint32_t format = 0;
    uint32_t color_space = kColorSpaceSrgbNonlinear;
};

struct HdrSwapchainCaps {
    bool hdr10_requested = false;
    bool swapchain_colorspace_extension = false;
    bool hdr_metadata_extension = false;
    uint32_t preferred_format = kFormatR8G8B8A8Unorm;
};

struct HdrSwapchainPlan {
    bool hdr10 = false;
    uint32_t format = kFormatR8G8B8A8Unorm;
    uint32_t color_space = kColorSpaceSrgbNonlinear;
    bool apply_hdr_metadata = false;
};

inline HdrSwapchainPlan PlanHdrSwapchain(const HdrSwapchainCaps& caps,
                                         const SwapchainSurfaceFormat* formats,
                                         size_t format_count) {
    HdrSwapchainPlan plan;
    plan.format = caps.preferred_format;
    plan.color_space = kColorSpaceSrgbNonlinear;
    if (formats != nullptr && format_count > 0) {
        bool sdr_match = false;
        bool have_srgb_fallback = false;
        uint32_t srgb_fallback = caps.preferred_format;
        uint32_t first_fallback = caps.preferred_format;
        for (size_t index = 0; index < format_count; ++index) {
            const SwapchainSurfaceFormat& candidate = formats[index];
            if (index == 0 && candidate.format != kFormatUndefinedSurface) {
                first_fallback = candidate.format;
            }
            if (candidate.color_space != kColorSpaceSrgbNonlinear) {
                continue;
            }
            if (!have_srgb_fallback) {
                srgb_fallback = candidate.format == kFormatUndefinedSurface
                                    ? caps.preferred_format
                                    : candidate.format;
                have_srgb_fallback = true;
            }
            if (candidate.format == caps.preferred_format ||
                candidate.format == kFormatUndefinedSurface) {
                plan.format = caps.preferred_format;
                sdr_match = true;
                break;
            }
        }
        if (!sdr_match) {
            plan.format = have_srgb_fallback ? srgb_fallback : first_fallback;
        }
    }
    if (!caps.hdr10_requested || !caps.swapchain_colorspace_extension ||
        !caps.hdr_metadata_extension) {
        return plan;
    }
    bool hdr_match = false;
    uint32_t hdr_format = caps.preferred_format;
    if (formats != nullptr) {
        for (size_t index = 0; index < format_count; ++index) {
            const SwapchainSurfaceFormat& candidate = formats[index];
            if (candidate.color_space != kColorSpaceHdr10St2084) {
                continue;
            }
            if (candidate.format == kFormatUndefinedSurface) {
                if (!hdr_match && IsHdr10PresentFormat(caps.preferred_format)) {
                    hdr_format = caps.preferred_format;
                    hdr_match = true;
                }
                continue;
            }
            if (!IsHdr10PresentFormat(candidate.format)) {
                continue;
            }
            if (candidate.format == caps.preferred_format) {
                hdr_format = candidate.format;
                hdr_match = true;
                break;
            }
            if (!hdr_match) {
                hdr_format = candidate.format;
                hdr_match = true;
            }
        }
    }
    if (hdr_match) {
        plan.hdr10 = true;
        plan.format = hdr_format;
        plan.color_space = kColorSpaceHdr10St2084;
        plan.apply_hdr_metadata = true;
    }
    return plan;
}

struct HdrChromaticity {
    float x = 0.0f;
    float y = 0.0f;
};

struct HdrMasteringMetadata {
    HdrChromaticity red{};
    HdrChromaticity green{};
    HdrChromaticity blue{};
    HdrChromaticity white{};
    float max_luminance = 0.0f;
    float min_luminance = 0.0f;
    float max_content_light_level = 0.0f;
    float max_frame_average_light_level = 0.0f;
};

// BT.2020 primaries with a D65 white point and the 1000 nit grade most HDR10
// surfaces expect.
inline HdrMasteringMetadata DefaultHdr10Metadata() {
    HdrMasteringMetadata metadata;
    metadata.red = HdrChromaticity{0.708f, 0.292f};
    metadata.green = HdrChromaticity{0.170f, 0.797f};
    metadata.blue = HdrChromaticity{0.131f, 0.046f};
    metadata.white = HdrChromaticity{0.3127f, 0.3290f};
    metadata.max_luminance = 1000.0f;
    metadata.min_luminance = 0.01f;
    metadata.max_content_light_level = 1000.0f;
    metadata.max_frame_average_light_level = 400.0f;
    return metadata;
}

struct PresentTimingCaps {
    bool timing_switch_enabled = false;
    bool present_id_extension = false;
    bool present_id_feature = false;
    bool present_wait_extension = false;
    bool present_wait_feature = false;
    bool present_id2_extension = false;
    bool present_id2_feature = false;
    bool surface_capabilities2_extension = false;
    bool calibrated_timestamps_extension = false;
    bool present_timing_extension = false;
    bool present_timing_feature = false;
    bool present_at_absolute_time_feature = false;
    bool present_at_relative_time_feature = false;
};

struct PresentTimingPlan {
    bool supports_present_wait = false;
    bool supports_present_timing = false;
    bool enable_present_id = false;
    bool enable_present_wait = false;
    bool enable_present_id2 = false;
    bool enable_present_timing = false;
    bool absolute_time_pacing = false;
    bool relative_time_pacing = false;
    bool record_telemetry = false;
};

inline PresentTimingPlan PlanPresentTiming(const PresentTimingCaps& caps) {
    PresentTimingPlan plan;
    const bool has_present_id = caps.present_id_extension && caps.present_id_feature;
    const bool has_present_id2 = caps.present_id2_extension && caps.present_id2_feature &&
                                 caps.surface_capabilities2_extension;
    plan.supports_present_wait =
        has_present_id && caps.present_wait_extension && caps.present_wait_feature;
    plan.supports_present_timing =
        caps.present_timing_extension && caps.present_timing_feature &&
        caps.surface_capabilities2_extension && caps.calibrated_timestamps_extension &&
        has_present_id2;
    if (!caps.timing_switch_enabled) {
        return plan;
    }
    plan.enable_present_wait = plan.supports_present_wait;
    plan.enable_present_id = plan.enable_present_wait;
    plan.enable_present_timing = plan.supports_present_timing;
    plan.enable_present_id2 = plan.enable_present_timing;
    plan.absolute_time_pacing =
        plan.enable_present_timing && caps.present_at_absolute_time_feature;
    plan.relative_time_pacing =
        plan.enable_present_timing && caps.present_at_relative_time_feature;
    plan.record_telemetry = plan.enable_present_wait || plan.enable_present_timing;
    return plan;
}

enum class PresentWaitOutcome : uint8_t {
    Completed = 0,
    TimedOut = 1,
    Failed = 2,
};

inline void ApplyPresentWaitResult(VulkanPresentTelemetry& telemetry,
                                   PresentWaitOutcome outcome, uint64_t elapsed_ns) {
    ++telemetry.present_wait_calls;
    telemetry.present_wait_total_ns += elapsed_ns;
    telemetry.present_wait_last_ns = elapsed_ns;
    switch (outcome) {
        case PresentWaitOutcome::Completed:
            ++telemetry.present_wait_completions;
            break;
        case PresentWaitOutcome::TimedOut:
            ++telemetry.present_wait_timeouts;
            break;
        case PresentWaitOutcome::Failed:
            ++telemetry.present_wait_failures;
            break;
    }
}

inline void ApplyPresentTimingSample(VulkanPresentTelemetry& telemetry,
                                     uint64_t present_id, uint64_t present_time_ns) {
    ++telemetry.present_timing_records;
    if (present_id != 0u) {
        telemetry.last_present_id = present_id;
    }
    if (present_time_ns != 0u) {
        telemetry.last_present_time_ns = present_time_ns;
    }
}

// Issue #1061: runner on/off switches arm only on the exact value "1", so
// "false", "off", "no", "0" and an unset variable all leave them disabled.
inline bool EnvSwitchExactOneValue(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

// Issue #1061: what happens to the fence and the acquire/render semaphores of
// a swapchain submit once the submit/wait pair returns. A submit that never
// reached the queue can be destroyed at once; a completed wait hands the
// render semaphore to the swapchain; a timed-out or failed wait might still be
// in flight on the GPU, so the objects must be retired, never destroyed.
enum class SwapchainSyncAction : uint8_t {
    DestroyNow = 0,
    RetireDeferred = 1,
    AdoptRendered = 2,
};

inline SwapchainSyncAction DecideSwapchainSyncAction(bool submitted,
                                                     bool wait_succeeded) {
    if (!submitted) return SwapchainSyncAction::DestroyNow;
    return wait_succeeded ? SwapchainSyncAction::AdoptRendered
                          : SwapchainSyncAction::RetireDeferred;
}

// Issue #1062: the device-free rules that split a translated frame around a
// dynamic rendering pass. A live pass admits draws (and self-dependent
// barriers); compute dispatches, indirect dispatches, buffer copies and
// cross-stage barriers must be recorded outside it, and the pass is resumed
// for the draws that follow. The planner below is one entry per translated
// command so the backend and the host tests take the same decision.
struct RenderPassCommandPlan {
    bool inside_render_pass = false;
    bool begin_before = false;
    bool end_before = false;
};

inline bool IsSelfDependentBarrier(uint32_t src_stage, uint32_t dst_stage) noexcept {
    return src_stage != 0u && src_stage == dst_stage;
}

inline bool TranslatedCommandRecordedInRenderPass(
    const bridge::Command& command) noexcept {
    switch (command.op) {
        case bridge::Op::kDrawIndexed:
        case bridge::Op::kDrawIndexedIndirect:
        case bridge::Op::kDrawIndirect:
        case bridge::Op::kDrawMeshTasks:
            return true;
        case bridge::Op::kPipelineBarrier:
            return IsSelfDependentBarrier(command.src_stage, command.dst_stage);
        default:
            return false;
    }
}

inline bool TranslatedCommandBreaksRenderPass(const bridge::Command& command) noexcept {
    switch (command.op) {
        case bridge::Op::kDispatch:
        case bridge::Op::kDispatchIndirect:
        case bridge::Op::kCopyBuffer:
            return true;
        case bridge::Op::kPipelineBarrier:
            return !IsSelfDependentBarrier(command.src_stage, command.dst_stage);
        default:
            return false;
    }
}

inline std::vector<RenderPassCommandPlan> PlanTranslatedFrameRenderPass(
    const bridge::Translation& translation) {
    std::vector<RenderPassCommandPlan> plan(translation.commands.size());
    bool inside = false;
    for (size_t index = 0; index < translation.commands.size(); ++index) {
        const bool want = TranslatedCommandRecordedInRenderPass(translation.commands[index]);
        plan[index].inside_render_pass = want;
        plan[index].begin_before = want && !inside;
        plan[index].end_before = !want && inside;
        inside = want;
    }
    return plan;
}

// Issue #1062: whether a translated pipeline bind targets the graphics bind
// point or the compute bind point. Stage F66 lowers DispatchMesh into a compute
// dispatch plus an indexed draw, so the same console pipeline binds the
// compute pipeline for the dispatch and the graphics pipeline for the draw.
inline bool TranslatedBindTargetsCompute(uint32_t stage_mask) noexcept {
    return (stage_mask & bridge::kStageCompute) != 0u;
}

inline bool TranslatedBindTargetsGraphics(uint32_t stage_mask) noexcept {
    constexpr uint32_t kGraphicsStages = bridge::kStageVertex | bridge::kStageFragment;
    return (stage_mask & kGraphicsStages) != 0u &&
           (stage_mask & (bridge::kStageCompute | bridge::kStageMesh)) == 0u;
}

// Issue #1062: the device-free routing decision for a translated
// kBindDescriptorSet command. When the descriptor-buffer path is armed and the
// frame carries a descriptor buffer, the set is bound through
// vkCmdBindDescriptorBuffersEXT and vkCmdSetDescriptorBufferOffsetsEXT; when
// only the push-descriptor path is available and the frame carries the
// descriptor payloads, vkCmdPushDescriptorSetKHR is used; otherwise the legacy
// VkDescriptorSet bind stays in place.
enum class DescriptorBindRoute : uint32_t {
    kDescriptorSet = 0,
    kDescriptorBuffer = 1,
    kPushDescriptor = 2,
};

struct DescriptorBindReplayCaps {
    bool descriptor_buffer_enabled = false;
    bool push_descriptor_enabled = false;
    bool descriptor_buffer_carried = false;
    uint32_t push_write_slots = 0;
    bool descriptor_set_carried = false;
};

struct DescriptorBindReplayPlan {
    DescriptorBindRoute route = DescriptorBindRoute::kDescriptorSet;
    bool valid = false;
    bool bind_descriptor_buffer = false;
    uint32_t set = 0;
    uint32_t first_binding = 0;
    uint32_t descriptor_count = 0;
    uint32_t descriptor_base = 0;
    uint32_t descriptor_type = 0;
    uint32_t stage_mask = 0;
    uint32_t push_write_count = 0;
    uint64_t buffer_offset = 0;
};

inline bool IsReplayableDescriptorType(uint32_t descriptor_type) noexcept {
    return descriptor_type <= 10u || descriptor_type == 1000150000u;
}

inline DescriptorBindReplayPlan PlanDescriptorBindReplay(
    const bridge::Command& command, const DescriptorBindReplayCaps& caps,
    uint64_t descriptor_buffer_offset = 0) {
    DescriptorBindReplayPlan plan;
    plan.set = command.set;
    plan.first_binding = command.first_binding;
    plan.descriptor_count = command.descriptor_count;
    plan.descriptor_base = command.descriptor_base;
    plan.descriptor_type = command.descriptor_type;
    plan.stage_mask = command.stage_mask;
    plan.buffer_offset = descriptor_buffer_offset;

    const bool table_shape_ok = command.descriptor_count > 0u &&
                                command.stage_mask != 0u &&
                                IsReplayableDescriptorType(command.descriptor_type);
    if (caps.descriptor_buffer_enabled && caps.descriptor_buffer_carried &&
        table_shape_ok) {
        plan.route = DescriptorBindRoute::kDescriptorBuffer;
        plan.bind_descriptor_buffer = true;
        plan.valid = true;
        return plan;
    }
    const uint64_t write_end = static_cast<uint64_t>(command.descriptor_base) +
                               static_cast<uint64_t>(command.descriptor_count);
    if (caps.push_descriptor_enabled && table_shape_ok && write_end > 0u &&
        write_end <= caps.push_write_slots) {
        plan.route = DescriptorBindRoute::kPushDescriptor;
        plan.push_write_count = command.descriptor_count;
        plan.valid = true;
        return plan;
    }
    plan.route = DescriptorBindRoute::kDescriptorSet;
    plan.valid = caps.descriptor_set_carried;
    return plan;
}

}  // namespace vk
}  // namespace gpu

struct VulkanAdapterInfo {
    std::string description;
    uint32_t api_version_major = 0;
    uint32_t api_version_minor = 0;
    uint32_t api_version_patch = 0;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint32_t device_type = 0;  // VkPhysicalDeviceType
    // VkPhysicalDeviceProperties::driverVersion, vendor-encoded as the driver
    // reports it. The extension quirk table (issue #206) reads it.
    uint32_t driver_version = 0;
    bool supports_ray_tracing_pipeline = false;
    bool supports_acceleration_structure = false;
    bool supports_ray_query = false;
    bool supports_dynamic_rendering = false;
    bool vkd3d_proton_available = false;
    // Stage F60: the extensions the backend takes its modern paths through,
    // as the device reports them (present, before the quirk table speaks).
    bool supports_mesh_shader = false;
    bool supports_graphics_pipeline_library = false;
    bool supports_descriptor_heap = false;
    bool supports_extended_dynamic_state3 = false;
    // Issue #1004: the descriptor-buffer and push-descriptor binding paths,
    // probed from the device and enabled only when the switch is armed.
    bool supports_descriptor_buffer = false;
    bool descriptor_buffer_enabled = false;
    bool supports_push_descriptor = false;
    bool push_descriptor_enabled = false;
    // The same extensions after the quirk table's ban filtering: a probed
    // extension a ban row covers is never enabled, and these are the flags
    // every caller consults.
    bool mesh_shader_enabled = false;
    bool graphics_pipeline_library_enabled = false;
    bool descriptor_heap_enabled = false;
    bool extended_dynamic_state3_enabled = false;
    // Issue #1003: synchronization2 and timeline semaphore support, probed
    // through vkGetPhysicalDeviceFeatures2 and enabled on the device.
    bool supports_synchronization2 = false;
    bool supports_timeline_semaphore = false;
    bool synchronization2_enabled = false;
    bool timeline_semaphore_enabled = false;
    // Issue #1005: sparse virtual arena support, probed and enabled through
    // the core sparseBinding/sparseResidencyBuffer features and vkQueueBindSparse.
    bool supports_sparse_binding = false;
    bool supports_sparse_residency = false;
    bool sparse_binding_enabled = false;
    // Issue #1006: HDR10 swapchain and present-wait/present-timing support.
    bool supports_swapchain_colorspace = false;
    bool supports_hdr_metadata = false;
    bool hdr_metadata_enabled = false;
    bool supports_present_wait = false;
    bool present_wait_enabled = false;
    bool supports_present_timing = false;
    bool present_timing_enabled = false;
    bool present_timing_absolute = false;
    bool present_timing_relative = false;
};

// Cross-platform Vulkan GPU backend (dynamically loads vulkan-1.dll / libvulkan.so.1
// and probes vkd3d-proton availability without requiring a compile-time Vulkan SDK).
//
// The backend speaks Vulkan, not D3D12: the console's objects (its buffers,
// its textures, its descriptors, its pipeline state and its resource
// states) are given here in their console form and are translated into
// Vulkan objects; the translation itself lives in
// `blackwall/gpu/vulkan_translate.h`.
class VulkanBackend {
public:
    VulkanBackend();
    ~VulkanBackend();

    VulkanBackend(const VulkanBackend&) = delete;
    VulkanBackend& operator=(const VulkanBackend&) = delete;

    Status Initialize();
    void Shutdown();
    bool IsInitialized() const noexcept;

    const VulkanAdapterInfo& AdapterInfo() const noexcept { return adapter_info_; }

    // Allocates a command buffer, records an empty primary command buffer, submits
    // it to the graphics/compute queue with a VkFence, and waits for completion.
    Status VerifyCommandSubmission();

    // Creates two host-visible/device-local VkBuffers, allocates VkDeviceMemory,
    // writes a test pattern, records vkCmdCopyBuffer, submits + waits on VkFence,
    // and verifies the copied bytes match on real Vulkan hardware.
    Status VerifyBufferRoundTrip(uint32_t byte_size = 4096u);

    // --- The resources ---------------------------------------------------------

    // The description of a console buffer.
    struct BufferDesc {
        uint64_t size = 0;
        // The VkBufferUsageFlagBits of the buffer.
        uint32_t usage = 0;
        // Whether the host writes it directly (the console's upload heaps).
        bool host_visible = false;
        // Whether it lives on the device (the console's default heaps).
        bool device_local = true;
    };

    // The description of a console texture.
    struct ImageDesc {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t depth = 1;
        // The VkFormat of the texture.
        uint32_t format = gpu::vk::kFormatUndefined;
        // The VkImageUsageFlagBits of the texture.
        uint32_t usage = 0;
        // The number of samples (1 for a console's plain resource).
        uint32_t samples = 1;
        // Whether the texture is a cube map.
        bool cube = false;
        // Whether the texture is a depth stencil one (the console's depth
        // buffers).
        bool depth_stencil = false;
    };

    // A Vulkan buffer with its memory.
    class Buffer {
    public:
        Buffer() = default;
        Buffer(const Buffer&) = delete;
        Buffer& operator=(const Buffer&) = delete;
        Buffer(Buffer&& other) noexcept;
        Buffer& operator=(Buffer&& other) noexcept;
        ~Buffer();

        uint64_t Size() const noexcept { return size_; }
        // The VkBuffer (null when the buffer was not created).
        void* NativeHandle() const noexcept { return handle_; }
        // Maps the memory of a host visible buffer.
        void* Map();
        void Unmap();
        // Copies into a host visible buffer.
        bool Write(const void* data, uint64_t size);

    private:
        friend class VulkanBackend;
        void* handle_ = nullptr;
        void* memory_ = nullptr;
        uint64_t size_ = 0;
        // Issue #1005: where this resource lives inside its memory. A direct
        // allocation has memory_pool_ 0 and offset 0; the slab tiers are 1
        // (card local) and 2 (ReBAR/host visible).
        uint64_t memory_offset_ = 0;
        uint64_t memory_size_ = 0;
        uint32_t memory_slab_ = 0;
        uint8_t memory_pool_ = 0;
        VulkanBackend* owner_ = nullptr;
    };

    // A Vulkan texture with its memory and its view.
    class Image {
    public:
        Image() = default;
        Image(const Image&) = delete;
        Image& operator=(const Image&) = delete;
        Image(Image&& other) noexcept;
        Image& operator=(Image&& other) noexcept;
        ~Image();

        uint32_t Width() const noexcept { return width_; }
        uint32_t Height() const noexcept { return height_; }
        uint32_t Format() const noexcept { return format_; }
        // The VkImage (null when the texture was not created).
        void* NativeHandle() const noexcept { return handle_; }
        // The VkImageView of the texture.
        void* NativeView() const noexcept { return view_; }

    private:
        friend class VulkanBackend;
        void* handle_ = nullptr;
        void* memory_ = nullptr;
        void* view_ = nullptr;
        uint32_t width_ = 0;
        uint32_t height_ = 0;
        uint32_t format_ = 0;
        uint64_t memory_offset_ = 0;
        uint64_t memory_size_ = 0;
        uint32_t memory_slab_ = 0;
        uint8_t memory_pool_ = 0;
        VulkanBackend* owner_ = nullptr;
    };

    // A Vulkan sampler (the console's sampler descriptors).
    class Sampler {
    public:
        Sampler() = default;
        Sampler(const Sampler&) = delete;
        Sampler& operator=(const Sampler&) = delete;
        Sampler(Sampler&& other) noexcept;
        Sampler& operator=(Sampler&& other) noexcept;
        ~Sampler();

        void* NativeHandle() const noexcept { return handle_; }

    private:
        friend class VulkanBackend;
        void* handle_ = nullptr;
        VulkanBackend* owner_ = nullptr;
    };

    Status CreateBuffer(const BufferDesc& desc, Buffer& out);
#if defined(__linux__)
    // Stage F60: imports a dma-buf fd (a /dev/udmabuf guest region) as the
    // memory of a new buffer (VK_EXT_external_memory_dma_buf). The fd is
    // handed over: from a successful import on, the device owns it, and the
    // caller must not close it. The hand-over is `Region::ReleaseFd`, and on
    // failure the fd stays the caller's.
    Status CreateBufferFromDmaBuf(const BufferDesc& desc, int fd, Buffer& out);
#endif
    Status CreateImage(const ImageDesc& desc, Image& out);
    Status CreateSampler(uint32_t filter, uint32_t address_mode, Sampler& out);

    // --- The descriptors -------------------------------------------------------

    // One binding of a descriptor set layout (the console's root signature).
    struct DescriptorBinding {
        uint32_t binding = 0;
        uint32_t count = 1;
        // The VkDescriptorType of the binding.
        uint32_t descriptor_type = gpu::vk::kDescriptorTypeUniformBuffer;
        // The VkShaderStageFlagBits of the stages that read it.
        uint32_t stages = gpu::vk::kShaderStageAllGraphics;
    };

    class DescriptorSetLayout {
    public:
        DescriptorSetLayout() = default;
        DescriptorSetLayout(const DescriptorSetLayout&) = delete;
        DescriptorSetLayout& operator=(const DescriptorSetLayout&) = delete;
        DescriptorSetLayout(DescriptorSetLayout&& other) noexcept;
        DescriptorSetLayout& operator=(DescriptorSetLayout&& other) noexcept;
        ~DescriptorSetLayout();

        void* NativeHandle() const noexcept { return handle_; }

    private:
        friend class VulkanBackend;
        void* handle_ = nullptr;
        VulkanBackend* owner_ = nullptr;
    };

    class DescriptorPool {
    public:
        DescriptorPool() = default;
        DescriptorPool(const DescriptorPool&) = delete;
        DescriptorPool& operator=(const DescriptorPool&) = delete;
        DescriptorPool(DescriptorPool&& other) noexcept;
        DescriptorPool& operator=(DescriptorPool&& other) noexcept;
        ~DescriptorPool();

        void* NativeHandle() const noexcept { return handle_; }

    private:
        friend class VulkanBackend;
        void* handle_ = nullptr;
        VulkanBackend* owner_ = nullptr;
    };

    class DescriptorSet {
    public:
        DescriptorSet() = default;
        DescriptorSet(const DescriptorSet&) = delete;
        DescriptorSet& operator=(const DescriptorSet&) = delete;
        DescriptorSet(DescriptorSet&& other) noexcept;
        DescriptorSet& operator=(DescriptorSet&& other) noexcept;
        ~DescriptorSet();

        void* NativeHandle() const noexcept { return handle_; }

    private:
        friend class VulkanBackend;
        void* handle_ = nullptr;
        VulkanBackend* owner_ = nullptr;
    };

    Status CreateDescriptorSetLayout(const std::vector<DescriptorBinding>& bindings,
                                     DescriptorSetLayout& out);
    Status CreateDescriptorPool(uint32_t max_sets,
                                const std::vector<DescriptorBinding>& bindings,
                                DescriptorPool& out);
    Status AllocateDescriptorSet(const DescriptorPool& pool, const DescriptorSetLayout& layout,
                                 DescriptorSet& out);
    // The descriptor writes of the console's descriptors.
    Status WriteDescriptorBuffer(const DescriptorSet& set, uint32_t binding, uint32_t index,
                                 const Buffer& buffer, uint64_t offset, uint64_t range);
    Status WriteDescriptorImage(const DescriptorSet& set, uint32_t binding, uint32_t index,
                                const Image& image, uint32_t layout);
    Status WriteDescriptorSampler(const DescriptorSet& set, uint32_t binding, uint32_t index,
                                  const Sampler& sampler);
    Status WriteDescriptorCombined(const DescriptorSet& set, uint32_t binding, uint32_t index,
                                   const Image& image, const Sampler& sampler, uint32_t layout);
    // Writes `count` slots of one array binding in a single call: the console's
    // bindless table is a run of descriptors at one binding, and Vulkan's array
    // write takes the run whole. This raises the binding's declared count from
    // one to `count`; the set layout has to declare the array shape.
    Status WriteDescriptorBufferRange(const DescriptorSet& set, uint32_t binding,
                                      uint32_t first_index, const Buffer& buffer, uint64_t offset,
                                      uint64_t range, uint32_t descriptor_type, uint32_t count);

    // --- Descriptor buffers and push descriptors (issue #1004) -----------------

    // A Vulkan buffer used as a host-visible descriptor buffer with its device
    // address. Created only when the descriptor-buffer path is enabled.
    class DescriptorBuffer {
    public:
        DescriptorBuffer() = default;
        DescriptorBuffer(const DescriptorBuffer&) = delete;
        DescriptorBuffer& operator=(const DescriptorBuffer&) = delete;
        DescriptorBuffer(DescriptorBuffer&& other) noexcept;
        DescriptorBuffer& operator=(DescriptorBuffer&& other) noexcept;
        ~DescriptorBuffer();

        uint64_t Size() const noexcept { return size_; }
        uint64_t DeviceAddress() const noexcept { return address_; }
        void* NativeHandle() const noexcept { return handle_; }

    private:
        friend class VulkanBackend;
        void* handle_ = nullptr;
        void* memory_ = nullptr;
        void* mapped_ = nullptr;
        uint64_t size_ = 0;
        uint64_t address_ = 0;
        VulkanBackend* owner_ = nullptr;
    };

    // The descriptor write of vkCmdPushDescriptorSetKHR.
    struct PushDescriptorWrite {
        uint32_t binding = 0;
        uint32_t array_element = 0;
        uint32_t descriptor_type = gpu::vk::kDescriptorTypeStorageBuffer;
        const Buffer* buffer = nullptr;
        uint64_t offset = 0;
        uint64_t range = 0;
        const Image* image = nullptr;
        const Sampler* sampler = nullptr;
        uint32_t image_layout = gpu::vk::kImageLayoutUndefined;
    };

    Status CreateDescriptorBuffer(uint64_t size, DescriptorBuffer& out);
    // Allocates a descriptor buffer sized for one set of the layout.
    Status CreateDescriptorBufferForLayout(const DescriptorSetLayout& layout,
                                           DescriptorBuffer& out);
    // Creates the layout with VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT.
    Status CreateDescriptorBufferLayout(const std::vector<DescriptorBinding>& bindings,
                                        DescriptorSetLayout& out);
    // Creates the layout with VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR.
    Status CreatePushDescriptorSetLayout(const std::vector<DescriptorBinding>& bindings,
                                         DescriptorSetLayout& out);
    Status WriteDescriptorBufferStorage(const DescriptorBuffer& descriptor_buffer,
                                        const DescriptorSetLayout& layout, uint64_t set_offset,
                                        uint32_t binding, uint32_t index, const Buffer& buffer,
                                        uint64_t offset, uint64_t range,
                                        uint32_t descriptor_type =
                                            gpu::vk::kDescriptorTypeStorageBuffer);
    Status WriteDescriptorBufferImage(const DescriptorBuffer& descriptor_buffer,
                                      const DescriptorSetLayout& layout, uint64_t set_offset,
                                      uint32_t binding, uint32_t index, const Image& image,
                                      uint32_t layout_state,
                                      uint32_t descriptor_type =
                                          gpu::vk::kDescriptorTypeSampledImage);
    Status WriteDescriptorBufferSampler(const DescriptorBuffer& descriptor_buffer,
                                        const DescriptorSetLayout& layout, uint64_t set_offset,
                                        uint32_t binding, uint32_t index,
                                        const Sampler& sampler);
    Status WriteDescriptorBufferCombined(const DescriptorBuffer& descriptor_buffer,
                                         const DescriptorSetLayout& layout,
                                         uint64_t set_offset, uint32_t binding, uint32_t index,
                                         const Image& image, const Sampler& sampler,
                                         uint32_t layout_state);
    // --- The pipelines ---------------------------------------------------------

    // One attribute of the vertex input (the console's input layout).
    struct VertexAttribute {
        uint32_t location = 0;
        uint32_t binding = 0;
        uint32_t format = gpu::vk::kFormatUndefined;
        uint32_t offset = 0;
    };

    // The description of a console graphics pipeline state.
    struct GraphicsPipelineDesc {
        // The SPIR-V of the vertex and of the fragment shader.
        std::vector<uint32_t> vertex_spirv;
        std::vector<uint32_t> fragment_spirv;
        std::vector<uint32_t> compute_spirv;
        std::vector<VertexAttribute> vertex_attributes;
        uint32_t vertex_binding_count = 1;
        // The VkPrimitiveTopology of the pipeline.
        uint32_t topology = gpu::vk::kPrimitiveTopologyTriangleList;
        // The depth stencil state.
        bool depth_test = true;
        bool depth_write = true;
        uint32_t depth_compare_op = gpu::vk::kCompareOpLessOrEqual;
        // The blend state of the colour attachment.
        bool blend_enable = false;
        uint32_t blend_src_color = gpu::vk::kBlendFactorOne;
        uint32_t blend_dst_color = gpu::vk::kBlendFactorZero;
        uint32_t blend_color_op = gpu::vk::kBlendOpAdd;
        uint32_t blend_src_alpha = gpu::vk::kBlendFactorOne;
        uint32_t blend_dst_alpha = gpu::vk::kBlendFactorZero;
        uint32_t blend_alpha_op = gpu::vk::kBlendOpAdd;
        // The rasterization state.
        uint32_t cull_mode = 0;
        uint32_t front_face = 0;
        bool line_width_dynamic = false;
        // The number of viewports (the console's viewport array).
        uint32_t viewport_count = 1;
        // Whether the viewport and the scissor are set while recording.
        bool dynamic_viewport = true;
        // Dynamic-rendering attachment formats (VkFormat; 37 = R8G8B8A8_UNORM).
        uint32_t color_format = 37u;
        uint32_t depth_format = 0u;
        // The bytes of root 32-bit constants the pipeline's layout declares.
        // The console keeps them in the root signature; Vulkan has no such
        // object, so the range is declared on the pipeline layout instead and
        // the values are recorded with CmdPushConstants.
        uint32_t push_constant_bytes = 0;
        // Stage F60: the SPIR-V of the mesh stage. Non-empty builds a mesh
        // pipeline (no vertex stage, VK_EXT_mesh_shader), which the console's
        // mesh dispatches run through; empty keeps the vertex pipeline.
        std::vector<uint32_t> mesh_spirv;
        // Stage F60: build the pipeline as two linked
        // VK_EXT_graphics_pipeline_library libraries (vertex input plus
        // pre-rasterization, fragment shader plus fragment output) instead of
        // one monolithic pipeline. Needs the extension enabled and un-banned;
        // refused otherwise.
        bool library_split = false;
    };

    // A Vulkan pipeline (graphics or compute).
    class Pipeline {
    public:
        Pipeline() = default;
        Pipeline(const Pipeline&) = delete;
        Pipeline& operator=(const Pipeline&) = delete;
        Pipeline(Pipeline&& other) noexcept;
        Pipeline& operator=(Pipeline&& other) noexcept;
        ~Pipeline();

        void* NativeHandle() const noexcept { return handle_; }
        void* NativeLayout() const noexcept { return layout_; }
        bool IsCompute() const noexcept { return compute_; }

    private:
        friend class VulkanBackend;
        void* handle_ = nullptr;
        void* layout_ = nullptr;
        void* shader_module_ = nullptr;
        bool compute_ = false;
        VulkanBackend* owner_ = nullptr;
    };

    Status CreateGraphicsPipeline(const GraphicsPipelineDesc& desc,
                                  const DescriptorSetLayout& layout, Pipeline& out);
    Status CreateComputePipeline(const GraphicsPipelineDesc& desc,
                                 const DescriptorSetLayout& layout, Pipeline& out);

    // --- The command lists -----------------------------------------------------

    // A recorded command buffer.
    class CommandList {
    public:
        CommandList() = default;
        CommandList(const CommandList&) = delete;
        CommandList& operator=(const CommandList&) = delete;
        CommandList(CommandList&& other) noexcept;
        CommandList& operator=(CommandList&& other) noexcept;
        ~CommandList();

        void* NativeHandle() const noexcept { return handle_; }

    private:
        friend class VulkanBackend;
        void* handle_ = nullptr;
        void* pool_ = nullptr;
        VulkanBackend* owner_ = nullptr;
    };

    Status BeginCommandList(CommandList& list);
    Status EndCommandList(CommandList& list);
    // Submits the command list and waits for it.
    Status SubmitAndWait(CommandList& list);

    // The recorded commands: the console's command list calls.
    void CmdTransitionBuffer(CommandList& list, const Buffer& buffer, gpu::vk::ResourceState before,
                             gpu::vk::ResourceState after);
    void CmdTransitionImage(CommandList& list, const Image& image, gpu::vk::ResourceState before,
                            gpu::vk::ResourceState after, bool depth);
    void CmdBindPipeline(CommandList& list, const Pipeline& pipeline);
    void CmdBindDescriptorSets(CommandList& list, const Pipeline& pipeline,
                               const DescriptorSetLayout& layout, const DescriptorSet& set,
                               uint32_t first_set);
    void CmdBindDescriptorBuffers(CommandList& list, const DescriptorBuffer& buffer);
    void CmdSetDescriptorBufferOffsets(CommandList& list, const Pipeline& pipeline,
                                       uint32_t first_set, uint32_t buffer_index,
                                       uint64_t offset);
    void CmdPushDescriptorSet(CommandList& list, const Pipeline& pipeline, uint32_t set,
                              const std::vector<PushDescriptorWrite>& writes);
    void CmdSetViewport(CommandList& list, float x, float y, float width, float height,
                        float min_depth, float max_depth);
    void CmdSetScissor(CommandList& list, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
    void CmdBindVertexBuffers(CommandList& list, uint32_t binding, const Buffer& buffer,
                              uint64_t offset);
    void CmdBindIndexBuffer(CommandList& list, const Buffer& buffer, uint64_t offset, bool is_32bit);
    void CmdDraw(CommandList& list, uint32_t vertex_count, uint32_t instance_count,
                 uint32_t first_vertex, uint32_t first_instance);
    void CmdDrawIndexed(CommandList& list, uint32_t index_count, uint32_t instance_count,
                        uint32_t first_index, int32_t vertex_offset, uint32_t first_instance);
    void CmdDispatch(CommandList& list, uint32_t groups_x, uint32_t groups_y, uint32_t groups_z);
    void CmdCopyBuffer(CommandList& list, const Buffer& source, const Buffer& destination,
                       uint64_t source_offset, uint64_t destination_offset, uint64_t size);
    // Writes the console's root 32-bit constants into the pipeline layout's
    // push constant range (the caller passes VkShaderStageFlagBits).
    void CmdPushConstants(CommandList& list, const Pipeline& pipeline, uint32_t stage_mask,
                          uint32_t offset, const void* data, uint32_t size);
    // The console's ExecuteIndirect forms whose arguments live in a buffer.
    void CmdDispatchIndirect(CommandList& list, const Buffer& arguments, uint64_t offset);
    void CmdDrawIndirect(CommandList& list, const Buffer& arguments, uint64_t offset,
                         uint32_t draw_count, uint32_t stride);
    void CmdDrawIndexedIndirect(CommandList& list, const Buffer& arguments, uint64_t offset,
                                uint32_t draw_count, uint32_t stride);

    // --- The swap chain --------------------------------------------------------

    // The description of a console swap chain.
    struct SwapchainDesc {
        // The window (an HWND on Windows).
        void* window = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        // The number of buffers of the console's swap chain.
        uint32_t buffer_count = 2;
        // The VkFormat of the swap chain's images.
        uint32_t format = gpu::vk::kFormatR8G8B8A8Unorm;
        // The D3D12 swap effect.
        uint32_t swap_effect = 4;
        bool srgb = false;
        // Issue #1006: request HDR10/PQ when the surface and device support it.
        bool hdr10 = false;
    };

    // A Vulkan swap chain with its images.
    class Swapchain {
    public:
        Swapchain() = default;
        Swapchain(const Swapchain&) = delete;
        Swapchain& operator=(const Swapchain&) = delete;
        Swapchain(Swapchain&& other) noexcept;
        Swapchain& operator=(Swapchain&& other) noexcept;
        ~Swapchain();

        void* NativeHandle() const noexcept { return handle_; }
        uint32_t ImageCount() const noexcept { return static_cast<uint32_t>(images_.size()); }
        // The image at the index (null when the index is out of range).
        void* NativeImage(uint32_t index) const;
        // The view of the image at the index.
        void* ImageView(uint32_t index) const;
        uint32_t Width() const noexcept { return width_; }
        uint32_t Height() const noexcept { return height_; }
        uint32_t Format() const noexcept { return format_; }
        // Issue #1006: the VkColorSpaceKHR the chain was created with.
        uint32_t ColorSpace() const noexcept { return color_space_; }
        // Whether the chain was created in HDR10/PQ with mastering metadata.
        bool IsHdr10() const noexcept { return hdr10_; }
        bool HdrMetadataApplied() const noexcept { return hdr_metadata_applied_; }
        // Whether present timing is active on this chain.
        bool PresentTimingActive() const noexcept { return present_timing_; }
        uint64_t LastPresentId() const noexcept { return last_present_id_; }
        uint64_t RefreshDurationNs() const noexcept { return refresh_duration_ns_; }

    private:
        friend class VulkanBackend;
        void* handle_ = nullptr;
        void* surface_ = nullptr;
        std::vector<void*> images_;
        std::vector<void*> views_;
        uint32_t width_ = 0;
        uint32_t height_ = 0;
        uint32_t format_ = 0;
        uint32_t color_space_ = gpu::vk::kColorSpaceSrgbNonlinear;
        bool hdr10_ = false;
        bool hdr_metadata_applied_ = false;
        bool present_timing_ = false;
        bool timing_absolute_ = false;
        bool timing_relative_ = false;
        uint32_t timing_stage_mask_ = 0;
        uint64_t timing_time_domain_id_ = 0;
        uint64_t refresh_duration_ns_ = 0;
        uint64_t next_present_id_ = 0;
        uint64_t last_present_id_ = 0;
        uint64_t last_present_time_ns_ = 0;
        // The semaphore the acquire signals and the submit waits on.
        void* semaphore_ = nullptr;
        // The semaphore the submit signals and the present waits on.
        void* render_finished_ = nullptr;
        // The render finished semaphore of the previous present. The
        // presentation engine may hold it when vkQueuePresentKHR returns, so
        // it is kept one present longer instead of being destroyed in use.
        void* retired_semaphore_ = nullptr;
        VulkanBackend* owner_ = nullptr;
    };

    Status CreateSwapchain(const SwapchainDesc& desc, Swapchain& out);
    // Takes the next image of the swap chain (the console's present).
    Status AcquireNextImage(Swapchain& chain, uint32_t* out_index);
    // Submits the command list, waiting on the swap chain's acquire semaphore
    // and signalling its render finished semaphore (the console's
    // ExecuteCommandLists before a present).
    Status SubmitAndWaitForSwapchain(CommandList& list, Swapchain& chain);
    // Presents the image at the index.
    Status Present(Swapchain& chain, uint32_t image_index);
    // Issue #1006: waits for a present id through vkWaitForPresentKHR when the
    // device enables VK_KHR_present_wait. Records the wait in the present
    // telemetry whether it completes, times out or fails.
    Status WaitForPresent(Swapchain& chain, uint64_t present_id,
                          uint64_t timeout_ns = 1000000000ull);
    // The present completion and HDR telemetry of this backend.
    VulkanPresentTelemetry PresentTelemetry() const noexcept;

    // --- The render passes -----------------------------------------------------

    // One colour attachment of a render pass (the console's render target).
    struct ColorAttachment {
        // The VkImageView of the attachment (an Image's view or a swap chain
        // image's).
        void* view = nullptr;
        // The VkImageLayout the attachment is in when the pass runs.
        uint32_t layout = gpu::vk::kImageLayoutColorAttachmentOptimal;
        // Whether the pass clears the attachment instead of loading it.
        bool clear = false;
        // The RGBA clear colour, used when `clear` is set.
        float clear_color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    };

    // The description of a render pass (the console's OMSetRenderTargets and
    // its clear, over one render area of the target).
    struct RenderingDesc {
        uint32_t width = 0;
        uint32_t height = 0;
        // The number of colour attachments (0 to 4).
        uint32_t color_count = 0;
        ColorAttachment colors[4]{};
        // The format of the colour attachments (the pipeline's color_format).
        uint32_t color_format = gpu::vk::kFormatR8G8B8A8Unorm;
        // The depth attachment (optional).
        void* depth_view = nullptr;
        uint32_t depth_format = gpu::vk::kFormatUndefined;
        uint32_t depth_layout = gpu::vk::kImageLayoutDepthStencilAttachmentOptimal;
        bool depth_clear = false;
        float depth_clear_value = 1.0f;
    };

    // Whether the host's device runs the dynamic rendering the render passes
    // are recorded with (VK_KHR_dynamic_rendering).
    bool SupportsRenderPasses() const noexcept {
        return adapter_info_.supports_dynamic_rendering;
    }

    // Stage F60: whether the device records mesh dispatches
    // (VK_EXT_mesh_shader, present and not banned by the quirk table).
    bool SupportsMeshShaders() const noexcept {
        return adapter_info_.mesh_shader_enabled;
    }

    // Stage F60: whether the device builds split pipelines
    // (VK_EXT_graphics_pipeline_library, present and not banned).
    bool SupportsGraphicsPipelineLibrary() const noexcept {
        return adapter_info_.graphics_pipeline_library_enabled;
    }

    // Stage F60: whether the device binds descriptors from heaps
    // (VK_EXT_descriptor_heap, present and not banned). The quirk table bans
    // the extension on every driver observed so far, so this stays false
    // until a driver row leaves the table.
    bool SupportsDescriptorHeaps() const noexcept {
        return adapter_info_.descriptor_heap_enabled;
    }

    // Issue #1004: whether the device enables VK_EXT_descriptor_buffer and
    // VK_KHR_push_descriptor through the capability and switch gate.
    bool SupportsDescriptorBuffers() const noexcept {
        return adapter_info_.descriptor_buffer_enabled;
    }
    bool SupportsPushDescriptors() const noexcept {
        return adapter_info_.push_descriptor_enabled;
    }
    uint32_t DescriptorBufferSamplerInternedCount() const noexcept;
    uint32_t DescriptorBufferSamplerInterningHits() const noexcept;

    // Stage F60: records one mesh dispatch (vkCmdDrawMeshTasksEXT). Needs
    // SupportsMeshShaders(); a mesh pipeline has to be bound first.
    void CmdDrawMeshTasks(CommandList& list, uint32_t groups_x, uint32_t groups_y,
                          uint32_t groups_z);

    // Begins and ends a render pass (the console's render target binding and
    // its clear) without a VkRenderPass object.
    void CmdBeginRendering(CommandList& list, const RenderingDesc& desc);
    void CmdEndRendering(CommandList& list);

    // Transitions a texture for a first use, when the console's resource
    // states do not name the layout it starts from.
    void CmdTransitionImageLayout(CommandList& list, const Image& image,
                                  gpu::vk::ResourceState before,
                                  gpu::vk::ResourceState after, bool depth,
                                  bool discard_contents);
    // Transitions one of the swap chain's images.
    void CmdTransitionSwapchainImage(CommandList& list, const Swapchain& chain, uint32_t index,
                                     gpu::vk::ResourceState before,
                                     gpu::vk::ResourceState after, bool discard_contents);
    // Copies the texels of a texture into a buffer (the console's readback of
    // a render target).
    void CmdCopyImageToBuffer(CommandList& list, const Image& image, const Buffer& destination,
                              gpu::vk::ResourceState state);
    // Copies one of the swap chain's images into a buffer. The image has to be
    // in the copy source layout, which the caller transitions it to (and back
    // out of) itself.
    void CmdCopySwapchainImageToBuffer(CommandList& list, const Swapchain& chain, uint32_t index,
                                       const Buffer& destination, gpu::vk::ResourceState state);

    // --- The translated frame --------------------------------------------------
    //
    // `gpu::bridge::TranslateFrame` turns a recorded D3D12.X frame into the
    // list of Vulkan commands it becomes. The objects those commands name are
    // handed here by the identifier the capture and the bridge carry, and the
    // list is recorded in one call.

    // The objects a translated frame names.
    struct FrameObjects {
        std::vector<std::pair<uint32_t, const Pipeline*>> pipelines;
        std::vector<std::pair<uint32_t, const Buffer*>> buffers;
        // The textures an image barrier names, by the resource id the capture
        // carries. `images` is the canonical list; `textures` is accepted as
        // the same map for callers that name the console resources that way.
        std::vector<std::pair<uint32_t, const Image*>> images;
        std::vector<std::pair<uint32_t, const Image*>> textures;
        // The console's set-0 table and the layout it was allocated from.
        const DescriptorSet* set = nullptr;
        const DescriptorSetLayout* layout = nullptr;
        // The index buffer an indexed draw reads. A capture names the
        // resource but the bind is not one of the recorded call kinds, so a
        // caller that records a whole frame from nothing (the present path)
        // hands it here and the recorder binds it before the first indexed
        // draw. Null when the caller bound it itself.
        const Buffer* index_buffer = nullptr;
        uint32_t index_offset = 0;
        bool index_32bit = true;
        // Issue #1062: the descriptor replay state. A caller that wrote the
        // frame's table into a descriptor buffer hands it over here (with the
        // offset of the set in that buffer); a caller using push descriptors
        // hands the descriptor payloads over indexed by the console descriptor
        // index, so a table starting at descriptor_base picks its slots there.
        const DescriptorBuffer* descriptor_buffer = nullptr;
        uint64_t descriptor_buffer_offset = 0;
        std::vector<PushDescriptorWrite> push_descriptor_writes;
    };

    // Records the command list a translated frame becomes. The list has to
    // have been begun by the caller, and a frame with a command the device
    // cannot take is refused as a whole rather than half recorded.
    Status RecordTranslatedFrame(CommandList& list,
                                 const gpu::bridge::Translation& translation,
                                 const FrameObjects& objects);

    // A buffer barrier with the exact stage and access masks a D3D12.X
    // enhanced barrier translated to (the console does not have the single
    // resource state the plain transition above is built from).
    void CmdBarrierBuffer(CommandList& list, const Buffer& buffer, uint32_t src_stage,
                          uint32_t src_access, uint32_t dst_stage, uint32_t dst_access);

    // An image barrier with the exact stage, access and layout transition a
    // D3D12.X enhanced barrier translated to.
    void CmdBarrierImage(CommandList& list, const Image& image, uint32_t src_stage,
                         uint32_t src_access, uint32_t dst_stage, uint32_t dst_access,
                         uint32_t old_layout, uint32_t new_layout);

    // A global memory barrier with the exact stage and access masks. Routed
    // through VkDependencyInfo/VkMemoryBarrier2 when synchronization2 is on.
    void CmdBarrierMemory(CommandList& list, uint32_t src_stage, uint32_t src_access,
                          uint32_t dst_stage, uint32_t dst_access);

    // --- The live present path ------------------------------------------------
    //
    // A translated D3D12.X frame presented on the swap chain, which is the whole
    // of a console present on Vulkan: take the next image, record the frame's
    // commands inside a dynamic rendering pass over it, submit, and flip it.
    // The frame is refused before an image is taken when its translation is
    // incomplete, so a refused present does not consume a swap chain image.

    struct PresentFrameDesc {
        // The VkFormat of the swap chain's images; the pipeline's own
        // color_format has to agree with it.
        uint32_t color_format = gpu::vk::kFormatR8G8B8A8Unorm;
        bool clear = true;
        float clear_color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        // Whether the whole image is set as the viewport and the scissor. A
        // console frame states neither for its first draw, so the present gives
        // it the render area; a caller that recorded its own states clears it.
        bool set_viewport = true;
        // A host visible buffer the presented image is copied into before the
        // flip, or null. This is how the texels a frame actually left in the
        // swap chain can be checked: the copy is recorded in the same submission
        // as the frame, against the image the present is about to show.
        const Buffer* readback = nullptr;
    };

    // Records and presents one translated frame. `out_image_index` is the swap
    // chain image it landed in (optional).
    Status PresentTranslatedFrame(const gpu::bridge::Translation& translation,
                                  const FrameObjects& objects, Swapchain& chain,
                                  const PresentFrameDesc& desc, uint32_t* out_image_index);

    // Whether the swap chain presentation is available (the surface
    // extensions of the host).
    bool SupportsPresentation() const noexcept { return presentation_supported_; }

    // --- Synchronization2 and timeline semaphores (issue #1003) ---------------

    // Whether the device enables VK_KHR_synchronization2 (core in 1.3).
    bool SupportsSynchronization2() const noexcept {
        return adapter_info_.synchronization2_enabled;
    }

    // Whether the device enables timeline semaphores (core in 1.2).
    bool SupportsTimelineSemaphores() const noexcept {
        return adapter_info_.timeline_semaphore_enabled;
    }

    // Submits the list through vkQueueSubmit2 on the queue's monotonic timeline
    // semaphore: wait_value 0 submits with no wait, otherwise the submit waits
    // until the queue timeline reaches wait_value, and it signals signal_value
    // on the same semaphore. The caller waits on the value (WaitTimeline) before
    // destroying the command list.
    Status SubmitWithTimeline(CommandList& list, uint64_t wait_value, uint64_t signal_value);
    // Host signal of the queue timeline (value must advance the semaphore) and
    // host wait until it reaches value.
    Status SignalTimeline(uint64_t value);
    Status WaitTimeline(uint64_t value, uint64_t timeout_ns = 5000000000ull);
    // Reads the queue timeline's current value through vkGetSemaphoreCounterValue.
    Status ReadTimeline(uint64_t* out_value);

    // --- Slab/ReBAR memory sub-allocation, sparse arena and compaction (#1005) ---

    // Aggregated statistics of the tiered allocator and compaction counters.
    struct MemoryStats {
        uint64_t slab_count = 0;
        uint64_t slab_bytes = 0;
        uint64_t used_bytes = 0;
        uint64_t suballocated_allocations = 0;
        uint64_t direct_allocations = 0;
        uint64_t trimmed_slabs = 0;
        uint64_t trimmed_bytes = 0;
        uint64_t sparse_bound_bytes = 0;
        bool slabs_enabled = false;
        bool sparse_binding_enabled = false;
    };

    MemoryStats GetMemoryStats() const noexcept;
    // Releases idle slabs from the two tiers until the slab bytes are at or
    // below target_bytes; zero releases every idle slab. Bounded by the slab
    // count and never touches a slab with live allocations.
    Status TrimMemory(uint64_t target_bytes = 0);

    // Whether the device enables sparse binding and vkQueueBindSparse.
    bool SupportsSparseBinding() const noexcept {
        return adapter_info_.sparse_binding_enabled;
    }

    struct SparseBufferDesc {
        uint64_t size = 0;
        uint32_t usage = 0;
        // Sparse binding granularity: 64 KiB or 2 MiB.
        uint64_t page_size = gpu::vk::kVulkanSparsePage64K;
    };

    // A sparsely bound buffer whose reserved virtual range may contain holes.
    class SparseBuffer {
    public:
        SparseBuffer() = default;
        SparseBuffer(const SparseBuffer&) = delete;
        SparseBuffer& operator=(const SparseBuffer&) = delete;
        SparseBuffer(SparseBuffer&& other) noexcept;
        SparseBuffer& operator=(SparseBuffer&& other) noexcept;
        ~SparseBuffer();

        uint64_t Size() const noexcept { return size_; }
        uint64_t PageSize() const noexcept { return page_size_; }
        uint64_t BoundBytes() const noexcept;
        uint64_t HoleBytes() const noexcept;
        void* NativeHandle() const noexcept { return handle_; }

    private:
        friend class VulkanBackend;
        void* handle_ = nullptr;
        VulkanBackend* owner_ = nullptr;
        uint64_t size_ = 0;
        uint64_t page_size_ = 0;
        uint32_t memory_type_bits_ = 0;
        std::shared_ptr<gpu::vk::VulkanSparseVirtualArena> arena_;
        std::vector<void*> backing_memory_;
    };

    Status CreateSparseBuffer(const SparseBufferDesc& desc, SparseBuffer& out);
    Status BindSparseRange(SparseBuffer& buffer, uint64_t offset, uint64_t size);
    Status UnbindSparseRange(SparseBuffer& buffer, uint64_t offset, uint64_t size);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    VulkanAdapterInfo adapter_info_{};
    bool presentation_supported_ = false;
};

namespace gpu {

// The name of the variable the shim reads to choose its GPU backend when it
// creates a device ("vulkan" or "vkd3d" selects the Vulkan backend, anything
// else D3D12).
constexpr const char* kGpuBackendEnvVar = "BLACKWALL_GPU_BACKEND";

// Writes that switch into this process's environment. The runner calls it from
// `boot --vulkan` before the package is opened, because the title's device is
// created inside a shim that cannot see the runner's options; nothing else
// writes the variable, so the value published and the value read are one pair a
// test can check.
void PublishGpuBackendSwitch(const char* backend);

}  // namespace gpu

}  // namespace blackwall
