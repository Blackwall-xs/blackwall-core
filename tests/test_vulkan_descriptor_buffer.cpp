// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1004: the device-free decisions behind the VK_EXT_descriptor_buffer and
// VK_KHR_push_descriptor binding paths. The backend feeds its probe into
// PlanDescriptorBufferBinding, extracts descriptor bytes through the same
// planning helpers, and falls back to VkDescriptorSet when the switch is off
// or the device cannot support the path. The checks below run with no loader,
// no display and no GPU.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

#include "blackwall/gpu/vulkan_backend.h"

namespace {

using blackwall::gpu::vk::AlignDescriptorBufferOffset;
using blackwall::gpu::vk::DescriptorBufferCaps;
using blackwall::gpu::vk::DescriptorBufferDescriptorSize;
using blackwall::gpu::vk::DescriptorBufferExtractionPlan;
using blackwall::gpu::vk::DescriptorBufferLayoutPlan;
using blackwall::gpu::vk::DescriptorBufferPlan;
using blackwall::gpu::vk::DescriptorBufferProperties;
using blackwall::gpu::vk::DescriptorBufferSwitchArmed;
using blackwall::gpu::vk::PlanDescriptorBufferBinding;
using blackwall::gpu::vk::PlanDescriptorBufferExtraction;
using blackwall::gpu::vk::PlanDescriptorBufferLayout;
using blackwall::gpu::vk::SamplerDescriptorInterner;

void TestSwitchGate() {
    SX_REQUIRE(DescriptorBufferSwitchArmed("1"));
    SX_REQUIRE(!DescriptorBufferSwitchArmed(nullptr));
    SX_REQUIRE(!DescriptorBufferSwitchArmed(""));
    SX_REQUIRE(!DescriptorBufferSwitchArmed("0"));
    SX_REQUIRE(!DescriptorBufferSwitchArmed("01"));
    SX_REQUIRE(!DescriptorBufferSwitchArmed("10"));
    SX_REQUIRE(!DescriptorBufferSwitchArmed("true"));
    SX_REQUIRE(!DescriptorBufferSwitchArmed("1 "));
    SX_REQUIRE(!DescriptorBufferSwitchArmed(" 1"));
}

void TestBindingPlan() {
    DescriptorBufferCaps full;
    full.descriptor_buffer_extension = true;
    full.descriptor_buffer_feature = true;
    full.push_descriptor_extension = true;
    full.buffer_device_address = true;
    full.properties2_supported = true;
    full.switch_armed = true;

    // Both paths are supported by the device and enabled by the switch.
    const DescriptorBufferPlan enabled = PlanDescriptorBufferBinding(full);
    SX_REQUIRE(enabled.supports_descriptor_buffer);
    SX_REQUIRE(enabled.supports_push_descriptors);
    SX_REQUIRE(enabled.enable_descriptor_buffer);
    SX_REQUIRE(enabled.enable_push_descriptors);
    SX_REQUIRE(!enabled.fallback_to_descriptor_sets);

    // A supported device with the switch off stays on VkDescriptorSet.
    DescriptorBufferCaps disarmed = full;
    disarmed.switch_armed = false;
    const DescriptorBufferPlan fallback = PlanDescriptorBufferBinding(disarmed);
    SX_REQUIRE(fallback.supports_descriptor_buffer);
    SX_REQUIRE(fallback.supports_push_descriptors);
    SX_REQUIRE(!fallback.enable_descriptor_buffer);
    SX_REQUIRE(!fallback.enable_push_descriptors);
    SX_REQUIRE(fallback.fallback_to_descriptor_sets);

    // Descriptor buffer needs properties2, the extension, the feature, buffer
    // device address and no quirk-table ban.
    DescriptorBufferCaps variant = full;
    variant.properties2_supported = false;
    DescriptorBufferPlan plan = PlanDescriptorBufferBinding(variant);
    SX_REQUIRE(!plan.supports_descriptor_buffer);
    SX_REQUIRE(!plan.supports_push_descriptors);
    SX_REQUIRE(!plan.enable_descriptor_buffer);
    SX_REQUIRE(!plan.enable_push_descriptors);
    SX_REQUIRE(plan.fallback_to_descriptor_sets);

    variant = full;
    variant.descriptor_buffer_extension = false;
    plan = PlanDescriptorBufferBinding(variant);
    SX_REQUIRE(!plan.supports_descriptor_buffer);
    SX_REQUIRE(plan.supports_push_descriptors);
    SX_REQUIRE(!plan.enable_descriptor_buffer);
    SX_REQUIRE(plan.enable_push_descriptors);
    SX_REQUIRE(!plan.fallback_to_descriptor_sets);

    variant = full;
    variant.descriptor_buffer_feature = false;
    plan = PlanDescriptorBufferBinding(variant);
    SX_REQUIRE(!plan.supports_descriptor_buffer);
    SX_REQUIRE(!plan.enable_descriptor_buffer);
    SX_REQUIRE(plan.enable_push_descriptors);

    variant = full;
    variant.buffer_device_address = false;
    plan = PlanDescriptorBufferBinding(variant);
    SX_REQUIRE(!plan.supports_descriptor_buffer);
    SX_REQUIRE(plan.supports_push_descriptors);
    SX_REQUIRE(!plan.enable_descriptor_buffer);
    SX_REQUIRE(plan.enable_push_descriptors);

    variant = full;
    variant.descriptor_buffer_banned = true;
    plan = PlanDescriptorBufferBinding(variant);
    SX_REQUIRE(!plan.supports_descriptor_buffer);
    SX_REQUIRE(!plan.enable_descriptor_buffer);
    SX_REQUIRE(plan.enable_push_descriptors);

    // Push descriptors need only properties2 and the extension, with the ban
    // applied independently of the descriptor buffer path.
    variant = full;
    variant.push_descriptor_extension = false;
    plan = PlanDescriptorBufferBinding(variant);
    SX_REQUIRE(plan.enable_descriptor_buffer);
    SX_REQUIRE(!plan.supports_push_descriptors);
    SX_REQUIRE(!plan.enable_push_descriptors);

    variant = full;
    variant.push_descriptor_banned = true;
    plan = PlanDescriptorBufferBinding(variant);
    SX_REQUIRE(plan.enable_descriptor_buffer);
    SX_REQUIRE(!plan.supports_push_descriptors);
    SX_REQUIRE(!plan.enable_push_descriptors);

    // Nothing supported and no switch: the explicit legacy fallback.
    const DescriptorBufferPlan none = PlanDescriptorBufferBinding(DescriptorBufferCaps{});
    SX_REQUIRE(!none.supports_descriptor_buffer);
    SX_REQUIRE(!none.supports_push_descriptors);
    SX_REQUIRE(!none.enable_descriptor_buffer);
    SX_REQUIRE(!none.enable_push_descriptors);
    SX_REQUIRE(none.fallback_to_descriptor_sets);
}

void TestDescriptorSizes() {
    DescriptorBufferProperties props;
    props.sampler_size = 11;
    props.combined_image_sampler_size = 22;
    props.sampled_image_size = 33;
    props.storage_image_size = 44;
    props.uniform_texel_buffer_size = 55;
    props.storage_texel_buffer_size = 66;
    props.uniform_buffer_size = 77;
    props.storage_buffer_size = 88;
    props.input_attachment_size = 99;
    props.acceleration_structure_size = 111;

    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 0u) == 11);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 1u) == 22);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 2u) == 33);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 3u) == 44);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 4u) == 55);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 5u) == 66);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 6u) == 77);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 7u) == 88);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 8u) == 77);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 9u) == 88);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 10u) == 99);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 1000150000u) == 111);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 11u) == 0);
    SX_REQUIRE(DescriptorBufferDescriptorSize(props, 100u) == 0);
}

void TestAlignmentAndLayout() {
    SX_REQUIRE(AlignDescriptorBufferOffset(0, 0) == 0);
    SX_REQUIRE(AlignDescriptorBufferOffset(7, 1) == 7);
    SX_REQUIRE(AlignDescriptorBufferOffset(7, 8) == 8);
    SX_REQUIRE(AlignDescriptorBufferOffset(8, 8) == 8);
    SX_REQUIRE(AlignDescriptorBufferOffset(9, 8) == 16);
    SX_REQUIRE(AlignDescriptorBufferOffset(32, 32) == 32);
    SX_REQUIRE(AlignDescriptorBufferOffset(33, 32) == 64);

    const uint64_t max = std::numeric_limits<uint64_t>::max();
    SX_REQUIRE(AlignDescriptorBufferOffset(max, 8) == max);
    SX_REQUIRE(AlignDescriptorBufferOffset(max - 3, 8) == max);

    // A zero layout or zero set count cannot be placed.
    SX_REQUIRE(!PlanDescriptorBufferLayout(0, 32, 1).valid);
    SX_REQUIRE(!PlanDescriptorBufferLayout(16, 32, 0).valid);
    // A zero alignment behaves like alignment 1.
    const DescriptorBufferLayoutPlan unaligned = PlanDescriptorBufferLayout(16, 0, 2, 0);
    SX_REQUIRE(unaligned.valid);
    SX_REQUIRE(unaligned.sets.size() == 2);
    SX_REQUIRE(unaligned.sets[0].offset == 0);
    SX_REQUIRE(unaligned.sets[1].offset == 16);
    SX_REQUIRE(unaligned.total_size == 32);

    // 16-byte layout with 32-byte alignment: each set starts aligned and the
    // total reserves the padding after the last set.
    const DescriptorBufferLayoutPlan aligned = PlanDescriptorBufferLayout(16, 32, 2, 0);
    SX_REQUIRE(aligned.valid);
    SX_REQUIRE(aligned.sets.size() == 2);
    SX_REQUIRE(aligned.sets[0].offset == 0);
    SX_REQUIRE(aligned.sets[1].offset == 32);
    SX_REQUIRE(aligned.total_size == 64);

    // A non-zero base offset is aligned before the first set.
    const DescriptorBufferLayoutPlan shifted = PlanDescriptorBufferLayout(24, 32, 2, 17);
    SX_REQUIRE(shifted.valid);
    SX_REQUIRE(shifted.sets[0].offset == 32);
    SX_REQUIRE(shifted.sets[1].offset == 64);
    SX_REQUIRE(shifted.total_size == 96);

    // Overflowing the address space is refused.
    SX_REQUIRE(!PlanDescriptorBufferLayout(max, 1, 2, 0).valid);
    SX_REQUIRE(!PlanDescriptorBufferLayout(16, 32, 1, max - 1).valid);
}

void TestExtractionPlan() {
    const DescriptorBufferExtractionPlan first = PlanDescriptorBufferExtraction(256, 0, 32, 0);
    SX_REQUIRE(first.valid);
    SX_REQUIRE(first.offset == 0);
    SX_REQUIRE(first.bytes == 32);

    const DescriptorBufferExtractionPlan later = PlanDescriptorBufferExtraction(256, 64, 32, 2);
    SX_REQUIRE(later.valid);
    SX_REQUIRE(later.offset == 128);
    SX_REQUIRE(later.bytes == 32);

    const DescriptorBufferExtractionPlan last = PlanDescriptorBufferExtraction(256, 224, 32, 0);
    SX_REQUIRE(last.valid);
    SX_REQUIRE(last.offset == 224);

    // Empty layout or zero descriptor size cannot produce bytes.
    SX_REQUIRE(!PlanDescriptorBufferExtraction(0, 0, 32, 0).valid);
    SX_REQUIRE(!PlanDescriptorBufferExtraction(256, 0, 0, 0).valid);
    // The binding offset must lie within the layout.
    SX_REQUIRE(!PlanDescriptorBufferExtraction(256, 257, 32, 0).valid);
    // Array index multiplication and the final copy must stay inside.
    SX_REQUIRE(!PlanDescriptorBufferExtraction(256, 64, 32, 7).valid);
    SX_REQUIRE(!PlanDescriptorBufferExtraction(256, 240, 32, 0).valid);
    SX_REQUIRE(!PlanDescriptorBufferExtraction(
                    std::numeric_limits<uint64_t>::max(), 0,
                    std::numeric_limits<uint64_t>::max() / 2u + 1u, 2u)
                    .valid);
}

void TestSamplerInterning() {
    SamplerDescriptorInterner interner;
    const uint8_t first[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const uint8_t second[8] = {8, 7, 6, 5, 4, 3, 2, 1};
    const uint8_t short_bytes[4] = {1, 2, 3, 4};

    SX_REQUIRE(interner.Intern(nullptr, 8) == SamplerDescriptorInterner::kNoSlot);
    SX_REQUIRE(interner.Intern(first, 0) == SamplerDescriptorInterner::kNoSlot);
    SX_REQUIRE(interner.InternedCount() == 0);
    SX_REQUIRE(interner.HitCount() == 0);

    const uint32_t slot = interner.Intern(first, sizeof(first));
    SX_REQUIRE(slot != SamplerDescriptorInterner::kNoSlot);
    SX_REQUIRE(interner.InternedCount() == 1);
    SX_REQUIRE(interner.HitCount() == 0);
    SX_REQUIRE(interner.Find(first, sizeof(first)) == slot);
    SX_REQUIRE(interner.Find(second, sizeof(second)) == SamplerDescriptorInterner::kNoSlot);
    SX_REQUIRE(interner.Bytes(slot) != nullptr);
    SX_REQUIRE(interner.ByteCount(slot) == sizeof(first));
    SX_REQUIRE(std::memcmp(interner.Bytes(slot), first, sizeof(first)) == 0);

    // The same bytes return the same slot and count as a hit.
    const uint32_t same = interner.Intern(first, sizeof(first));
    SX_REQUIRE(same == slot);
    SX_REQUIRE(interner.InternedCount() == 1);
    SX_REQUIRE(interner.HitCount() == 1);

    // Different bytes, including a prefix and an extension of an existing block,
    // each get their own slot.
    const uint32_t other = interner.Intern(second, sizeof(second));
    SX_REQUIRE(other != SamplerDescriptorInterner::kNoSlot);
    SX_REQUIRE(other != slot);
    SX_REQUIRE(interner.InternedCount() == 2);
    SX_REQUIRE(interner.HitCount() == 1);

    const uint32_t short_slot = interner.Intern(short_bytes, sizeof(short_bytes));
    SX_REQUIRE(short_slot != SamplerDescriptorInterner::kNoSlot);
    SX_REQUIRE(short_slot != slot);
    SX_REQUIRE(interner.InternedCount() == 3);
    SX_REQUIRE(interner.HitCount() == 1);
    SX_REQUIRE(interner.ByteCount(short_slot) == sizeof(short_bytes));

    // Out-of-range reads are empty rather than invalid memory.
    SX_REQUIRE(interner.Bytes(interner.InternedCount()) == nullptr);
    SX_REQUIRE(interner.ByteCount(interner.InternedCount()) == 0);
    SX_REQUIRE(interner.Find(nullptr, 8) == SamplerDescriptorInterner::kNoSlot);
    SX_REQUIRE(interner.Find(first, 0) == SamplerDescriptorInterner::kNoSlot);
}

}  // namespace

int main() {
    TestSwitchGate();
    TestBindingPlan();
    TestDescriptorSizes();
    TestAlignmentAndLayout();
    TestExtractionPlan();
    TestSamplerInterning();
    std::puts("test_vulkan_descriptor_buffer: all checks passed");
    return 0;
}
