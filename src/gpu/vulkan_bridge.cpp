// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/vulkan_bridge.h"

namespace blackwall::gpu::bridge {
namespace {

// The capture's resource state and the Vulkan translation's resource state are
// the console's own enumeration in both places: the capture keeps the console's
// number so a file carries no Vulkan value, and this is the one place the two
// are joined.
vk::ResourceState ToTranslationState(capture::ResourceState state) {
    return static_cast<vk::ResourceState>(static_cast<std::uint32_t>(state));
}

// The console's descriptor kind, in the Vulkan translation's own vocabulary.
vk::DescriptorKind ToTranslationKind(capture::DescriptorKind kind) {
    return static_cast<vk::DescriptorKind>(static_cast<std::uint32_t>(kind));
}

void AddBytes(std::vector<std::uint8_t>* out, const std::uint32_t* words, std::size_t count) {
    for (std::size_t index = 0; index < count; ++index) {
        const std::uint32_t word = words[index];
        out->push_back(static_cast<std::uint8_t>(word & 0xFFu));
        out->push_back(static_cast<std::uint8_t>((word >> 8) & 0xFFu));
        out->push_back(static_cast<std::uint8_t>((word >> 16) & 0xFFu));
        out->push_back(static_cast<std::uint8_t>((word >> 24) & 0xFFu));
    }
}

// The pipeline a frame's call runs under, or null when the capture names one it
// does not carry. A capture always carries its pipelines (the writer will not
// write a call that names a missing one), so this is the check a hand-edited
// file runs into.
const capture::PipelineSnapshot* PipelineOf(const capture::Frame& frame, std::uint32_t id) {
    return frame.FindPipeline(id);
}

std::string SequenceOf(const capture::FrameCall& call) {
    return "call " + std::to_string(call.sequence) + " (" +
           std::string(capture::CallKindName(call.kind)) + ")";
}

}  // namespace

std::string_view OpName(Op op) {
    switch (op) {
        case Op::kBindPipeline:
            return "BindPipeline";
        case Op::kBindDescriptorSet:
            return "BindDescriptorSet";
        case Op::kPushConstants:
            return "PushConstants";
        case Op::kPipelineBarrier:
            return "PipelineBarrier";
        case Op::kDrawIndexed:
            return "DrawIndexed";
        case Op::kDrawIndexedIndirect:
            return "DrawIndexedIndirect";
        case Op::kDispatch:
            return "Dispatch";
        case Op::kDispatchIndirect:
            return "DispatchIndirect";
        case Op::kDrawMeshTasks:
            return "DrawMeshTasks";
        case Op::kCopyBuffer:
            return "CopyBuffer";
        case Op::kDrawIndirect:
            return "DrawIndirect";
    }
    return "Unknown";
}

// --- The pieces --------------------------------------------------------------

std::uint32_t TranslateBarrierSync(capture::BarrierSync sync) {
    switch (sync) {
        case capture::BarrierSync::kNone:
            // A console barrier with no scope on one side becomes the pipe's
            // ends, which is what Vulkan has for "no stage".
            return vk::kPipelineStageTopOfPipeBit;
        case capture::BarrierSync::kAll:
            return vk::kPipelineStageAllCommandsBit;
        case capture::BarrierSync::kDraw:
            return vk::kPipelineStageAllGraphicsBit | vk::kPipelineStageDrawIndirectBit;
        case capture::BarrierSync::kCompute:
            return vk::kPipelineStageComputeShaderBit;
        case capture::BarrierSync::kCopy:
            return vk::kPipelineStageTransferBit;
        case capture::BarrierSync::kVertexShading:
            return vk::kPipelineStageVertexShaderBit |
                   vk::kPipelineStageTessellationControlShaderBit |
                   vk::kPipelineStageTessellationEvaluationShaderBit |
                   vk::kPipelineStageGeometryShaderBit;
        case capture::BarrierSync::kPixelShading:
            return vk::kPipelineStageFragmentShaderBit | vk::kPipelineStageEarlyFragmentTestsBit |
                   vk::kPipelineStageLateFragmentTestsBit | vk::kPipelineStageColorAttachmentOutputBit;
        case capture::BarrierSync::kRenderTarget:
            return vk::kPipelineStageColorAttachmentOutputBit;
        case capture::BarrierSync::kIndirectArgument:
            return vk::kPipelineStageDrawIndirectBit;
        case capture::BarrierSync::kMeshShading:
            return vk::kPipelineStageTaskShaderBitExt | vk::kPipelineStageMeshShaderBitExt;
    }
    return vk::kPipelineStageTopOfPipeBit;
}

std::uint32_t TranslateBarrierAccess(capture::BarrierAccess access) {
    switch (access) {
        case capture::BarrierAccess::kNone:
            return 0;
        case capture::BarrierAccess::kAll:
            return vk::kAccessMemoryReadBit | vk::kAccessMemoryWriteBit;
        case capture::BarrierAccess::kVertexBuffer:
            return vk::kAccessVertexAttributeReadBit;
        case capture::BarrierAccess::kIndexBuffer:
            return vk::kAccessIndexReadBit;
        case capture::BarrierAccess::kConstantBuffer:
            return vk::kAccessUniformReadBit;
        case capture::BarrierAccess::kShaderResource:
            return vk::kAccessShaderReadBit;
        case capture::BarrierAccess::kUnorderedAccess:
            return vk::kAccessShaderReadBit | vk::kAccessShaderWriteBit;
        case capture::BarrierAccess::kRenderTarget:
            return vk::kAccessColorAttachmentReadBit | vk::kAccessColorAttachmentWriteBit;
        case capture::BarrierAccess::kDepthStencil:
            return vk::kAccessDepthStencilAttachmentReadBit |
                   vk::kAccessDepthStencilAttachmentWriteBit;
        case capture::BarrierAccess::kIndirectArgument:
            return vk::kAccessIndirectCommandReadBit;
        case capture::BarrierAccess::kCopySource:
            return vk::kAccessTransferReadBit;
        case capture::BarrierAccess::kCopyDest:
            return vk::kAccessTransferWriteBit;
    }
    return 0;
}

std::uint32_t TranslateStateLayout(capture::ResourceState state, bool depth) {
    return vk::TranslateImageLayout(ToTranslationState(state), depth);
}

DescriptorTableLayout TranslateDescriptorTable(const capture::FrameCall& call) {
    DescriptorTableLayout layout;
    // The console's bindless table is set 0 and its root parameter is the
    // binding, so a title that binds its SRV table at root parameter 2 reads
    // back on binding 2 with the array shape it declared.
    layout.binding = call.root_parameter;
    layout.count = call.descriptor_count > 0 ? call.descriptor_count : 1u;
    layout.descriptor_type =
        vk::TranslateDescriptorType(ToTranslationKind(call.descriptor_kind));
    layout.stage_mask = kStageVertex | kStageFragment | kStageCompute;
    return layout;
}

bool RequiresMeshShader(const capture::FrameCall& call) {
    if (call.kind == capture::CallKind::kDispatchMesh) return true;
    return call.kind == capture::CallKind::kExecuteIndirect &&
           call.indirect_kind == capture::IndirectKind::kDispatchMesh;
}

bool RequiresIndirectBuffer(const capture::FrameCall& call) {
    return call.kind == capture::CallKind::kExecuteIndirect;
}

// --- The whole frame ---------------------------------------------------------

Translation TranslateFrame(const capture::Frame& frame, const Features& features) {
    Translation translation;
    for (const capture::FrameCall& call : frame.calls) {
        // Every command carries the call it came from, so a timing entry and a
        // marker window are traced back to one line of the capture.
        const auto make_command = [&call]() {
            Command command;
            command.sequence = call.sequence;
            return command;
        };
        switch (call.kind) {
            case capture::CallKind::kSetMarker:
                translation.labels.push_back(Label{call.sequence, call.marker});
                break;

            case capture::CallKind::kSetPipelineState: {
                if (PipelineOf(frame, call.pipeline) == nullptr) {
                    translation.unsupported.push_back(SequenceOf(call) +
                                                     " names a pipeline the capture does not carry");
                    break;
                }
                Command command = make_command();
                command.op = Op::kBindPipeline;
                command.pipeline = call.pipeline;
                translation.commands.push_back(std::move(command));
                break;
            }

            case capture::CallKind::kSetGraphicsRootDescriptorTable: {
                if (!features.bindless_descriptor_indexing) {
                    translation.unsupported.push_back(
                        SequenceOf(call) + " needs descriptor indexing, which the device lacks");
                    break;
                }
                if (call.descriptor_kind == capture::DescriptorKind::kNone) {
                    translation.unsupported.push_back(SequenceOf(call) +
                                                     " names a table with no descriptor kind");
                    break;
                }
                const DescriptorTableLayout table = TranslateDescriptorTable(call);
                Command command = make_command();
                command.op = Op::kBindDescriptorSet;
                command.set = 0;
                command.first_binding = table.binding;
                command.descriptor_count = table.count;
                command.descriptor_type = table.descriptor_type;
                command.descriptor_base = call.descriptor_base;
                command.stage_mask = table.stage_mask;
                translation.commands.push_back(std::move(command));
                break;
            }

            case capture::CallKind::kSetGraphicsRoot32BitConstants: {
                Command command = make_command();
                command.op = Op::kPushConstants;
                // Root constants belong to the stage the root signature was
                // made for; a graphics root signature's are visible to both
                // the vertex and the fragment stage, which is what Vulkan's
                // merged range has to name.
                command.stage_mask = kStageVertex | kStageFragment;
                command.constant_offset = call.constant_offset;
                command.constants.reserve(call.constants.size() * 4);
                AddBytes(&command.constants, call.constants.data(), call.constants.size());
                translation.commands.push_back(std::move(command));
                break;
            }

            case capture::CallKind::kResourceBarrier: {
                const capture::Barrier& barrier = call.barrier;
                Command command = make_command();
                command.op = Op::kPipelineBarrier;
                command.image = barrier.image;
                command.resource = barrier.resource;
                command.src_stage = TranslateBarrierSync(barrier.sync_before);
                command.src_access = TranslateBarrierAccess(barrier.access_before);
                command.dst_stage = TranslateBarrierSync(barrier.sync_after);
                command.dst_access = TranslateBarrierAccess(barrier.access_after);
                if (barrier.image) {
                    // The console's enhanced barrier names a layout on each
                    // side through its resource state; the access above is what
                    // the sync flags say, so the layout is read from the state
                    // the record also carries.
                    command.old_layout =
                        TranslateStateLayout(barrier.state_before, barrier.state_before ==
                                                                      capture::ResourceState::kDepthWrite ||
                                                                  barrier.state_before ==
                                                                      capture::ResourceState::kDepthRead);
                    command.new_layout =
                        TranslateStateLayout(barrier.state_after, barrier.state_after ==
                                                                     capture::ResourceState::kDepthWrite ||
                                                                 barrier.state_after ==
                                                                     capture::ResourceState::kDepthRead);
                }
                translation.commands.push_back(std::move(command));
                break;
            }

            case capture::CallKind::kDrawIndexedInstanced: {
                Command command = make_command();
                command.op = Op::kDrawIndexed;
                command.index_count = call.index_count;
                command.instance_count = call.instance_count;
                command.first_index = call.first_index;
                command.base_vertex = call.base_vertex;
                command.first_instance = call.first_instance;
                translation.commands.push_back(std::move(command));
                break;
            }

            case capture::CallKind::kDispatch: {
                Command command = make_command();
                command.op = Op::kDispatch;
                command.groups[0] = call.groups[0];
                command.groups[1] = call.groups[1];
                command.groups[2] = call.groups[2];
                translation.commands.push_back(std::move(command));
                break;
            }

            case capture::CallKind::kExecuteIndirect: {
                if (!features.indirect_draw) {
                    translation.unsupported.push_back(
                        SequenceOf(call) + " needs an indirect draw, which the device lacks");
                    break;
                }
                if (frame.FindResource(call.resource) == nullptr) {
                    translation.unsupported.push_back(
                        SequenceOf(call) + " names an argument buffer the capture does not carry");
                    break;
                }
                Command command = make_command();
                command.resource = call.resource;
                command.offset = call.offset;
                command.draw_count = call.max_command_count;
                command.stride = call.argument_stride;
                switch (call.indirect_kind) {
                    case capture::IndirectKind::kDispatch:
                        command.op = Op::kDispatchIndirect;
                        break;
                    case capture::IndirectKind::kDrawIndexed:
                        command.op = Op::kDrawIndexedIndirect;
                        break;
                    case capture::IndirectKind::kDraw:
                        command.op = Op::kDrawIndirect;
                        break;
                    case capture::IndirectKind::kDispatchMesh:
                        translation.unsupported.push_back(
                            SequenceOf(call) +
                            " is an indirect mesh dispatch, which this bridge does not emit yet");
                        continue;
                }
                translation.commands.push_back(std::move(command));
                break;
            }

            case capture::CallKind::kDispatchMesh: {
                if (!features.mesh_shader) {
                    translation.unsupported.push_back(
                        SequenceOf(call) + " needs VK_EXT_mesh_shader, which the device lacks");
                    break;
                }
                Command command = make_command();
                command.op = Op::kDrawMeshTasks;
                command.stage_mask = kStageMesh;
                command.groups[0] = call.groups[0];
                command.groups[1] = call.groups[1];
                command.groups[2] = call.groups[2];
                translation.commands.push_back(std::move(command));
                break;
            }

            case capture::CallKind::kCopyBufferRegion: {
                if (frame.FindResource(call.resource) == nullptr ||
                    frame.FindResource(call.resource_destination) == nullptr) {
                    translation.unsupported.push_back(
                        SequenceOf(call) + " copies a buffer the capture does not carry");
                    break;
                }
                Command command = make_command();
                command.op = Op::kCopyBuffer;
                command.resource = call.resource;
                command.resource_destination = call.resource_destination;
                command.offset = call.offset;
                command.destination_offset = call.destination_offset;
                command.size = call.size;
                translation.commands.push_back(std::move(command));
                break;
            }
        }
    }
    translation.complete = translation.unsupported.empty();
    return translation;
}

}  // namespace blackwall::gpu::bridge
