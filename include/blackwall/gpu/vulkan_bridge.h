// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The full D3D12.X command-list to Vulkan command bridge.
//
// `vulkan_translate.h` turns one piece of console state into Vulkan state.
// This module turns a whole recorded frame's command stream into the command
// list that would be recorded on Vulkan: the bindless descriptor set 0, the
// push constants, the enhanced barriers, the indirect draws and dispatches and
// the mesh shader dispatch. It is the whole-list counterpart of the per-state
// translation, and like it, it is pure and needs no device.
//
// What the bridge cannot take on a host is reported instead of dropped. Every
// command that becomes something Vulkan can record is emitted; every command
// that would need a feature the host lacks (`VK_EXT_mesh_shader`, indirect
// draws, descriptor indexing) is left out of the list and named in
// `Translation::unsupported` together with the feature it needs. A caller that
// records the list can therefore refuse the frame, and a test can assert the
// gap instead of a silent no-op.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "blackwall/gpu/frame_capture.h"
#include "blackwall/gpu/vulkan_translate.h"

namespace blackwall::gpu::bridge {

// The device features the translation branches on.
struct Features {
    bool bindless_descriptor_indexing = true;
    bool enhanced_barriers = true;
    bool indirect_draw = true;
    bool mesh_shader = false;
};

// What the bridge emits. One entry per Vulkan command the frame becomes.
enum class Op : std::uint32_t {
    kBindPipeline = 0,
    kBindDescriptorSet = 1,
    kPushConstants = 2,
    kPipelineBarrier = 3,
    kDrawIndexed = 4,
    kDrawIndexedIndirect = 5,
    kDispatch = 6,
    kDispatchIndirect = 7,
    kDrawMeshTasks = 8,
    kCopyBuffer = 9,
    kDrawIndirect = 10,
};

std::string_view OpName(Op op);

// The stages a push constant update is visible to. Vulkan binds push constants
// for a set of stages, and the console's root constants belong to the stage the
// root signature was made for.
constexpr std::uint32_t kStageVertex = 0x00000001u;
constexpr std::uint32_t kStageFragment = 0x00000010u;
constexpr std::uint32_t kStageCompute = 0x00000020u;
constexpr std::uint32_t kStageMesh = 0x00000080u;  // VK_SHADER_STAGE_MESH_BIT_EXT

// One translated Vulkan command. As with a capture record, a field the op does
// not use stays at its default.
struct Command {
    Op op = Op::kBindPipeline;
    // The recorded call this command came from, so a timing entry and a marker
    // window can be traced back to one line of a capture.
    std::uint32_t sequence = 0;
    // kBindPipeline: the console pipeline snapshot the state came from.
    std::uint32_t pipeline = 0;
    // kBindDescriptorSet: always set 0, the console's bindless table.
    std::uint32_t set = 0;
    std::uint32_t first_binding = 0;
    std::uint32_t descriptor_count = 0;
    // The console descriptor index the table starts at. It becomes the
    // descriptor write's destination index inside the set's array binding.
    std::uint32_t descriptor_base = 0;
    // kBindDescriptorSet: the Vulkan descriptor type the console kind becomes.
    std::uint32_t descriptor_type = 0;
    // kPushConstants.
    std::uint32_t stage_mask = 0;
    std::uint32_t constant_offset = 0;
    std::vector<std::uint8_t> constants;
    // kPipelineBarrier: the VkPipelineStageFlagBits / VkAccessFlagBits on each
    // side, and the image layouts when the barrier is an image barrier.
    std::uint32_t src_stage = 0;
    std::uint32_t src_access = 0;
    std::uint32_t dst_stage = 0;
    std::uint32_t dst_access = 0;
    std::uint32_t old_layout = vk::kImageLayoutUndefined;
    std::uint32_t new_layout = vk::kImageLayoutUndefined;
    bool image = false;
    // kCopyBuffer, kDrawIndexedIndirect, kDispatchIndirect: the resource and
    // the window inside it.
    std::uint32_t resource = 0;
    std::uint32_t resource_destination = 0;
    std::uint64_t offset = 0;
    std::uint64_t destination_offset = 0;
    std::uint64_t size = 0;
    // Indirect commands: how many commands the buffer holds and the stride.
    std::uint32_t draw_count = 0;
    std::uint32_t stride = 0;
    // kDrawIndexed.
    std::uint32_t index_count = 0;
    std::uint32_t instance_count = 1;
    std::uint32_t first_index = 0;
    std::int32_t base_vertex = 0;
    std::uint32_t first_instance = 0;
    // kDispatch, kDispatchMesh.
    std::uint32_t groups[3] = {0, 0, 0};
};

// A debug marker the title set. Vulkan carries the same marker through its
// debug-utils channel, which is not part of the command list this module
// records, so a label is kept beside the commands and names the window of the
// list it was set in: that is what makes a per-draw timing report readable.
struct Label {
    std::uint32_t sequence = 0;
    std::string text;
};

// The result of translating one frame.
struct Translation {
    std::vector<Command> commands;
    // The console commands the host cannot take, each with the reason.
    std::vector<std::string> unsupported;
    // The title's markers, in the order they were recorded.
    std::vector<Label> labels;
    // Whether every recorded call became a command.
    bool complete = true;
};

// Translates a captured frame into the Vulkan command list it becomes.
Translation TranslateFrame(const capture::Frame& frame, const Features& features);

// --- The pieces, separately testable ----------------------------------------

// The VkPipelineStageFlagBits a console barrier scope becomes.
std::uint32_t TranslateBarrierSync(capture::BarrierSync sync);

// The VkAccessFlagBits a console barrier access becomes.
std::uint32_t TranslateBarrierAccess(capture::BarrierAccess access);

// The VkImageLayout a console resource state becomes for an image barrier.
std::uint32_t TranslateStateLayout(capture::ResourceState state, bool depth);

// The description of one table of the console's bindless set 0: a single array
// binding holding the table's descriptors. The console names the table by its
// root parameter, which is the binding index here, because that is the order a
// root signature's parameters are read back in.
struct DescriptorTableLayout {
    std::uint32_t binding = 0;
    std::uint32_t count = 1;
    std::uint32_t descriptor_type = vk::kDescriptorTypeUniformBuffer;
    std::uint32_t stage_mask = kStageVertex | kStageFragment | kStageCompute;
};

DescriptorTableLayout TranslateDescriptorTable(const capture::FrameCall& call);

// Whether the frame needs a feature the caller's `Features` does not have. The
// translation asks this per command so a frame is refused as a whole when one
// of its calls cannot be recorded, instead of half-recorded.
bool RequiresMeshShader(const capture::FrameCall& call);
bool RequiresIndirectBuffer(const capture::FrameCall& call);

}  // namespace blackwall::gpu::bridge
