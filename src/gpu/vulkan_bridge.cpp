// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/vulkan_bridge.h"

#include <cstring>

#include "blackwall/gpu/state_shadow_wiring.h"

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

void PushU32(std::vector<std::uint8_t>* out, std::uint32_t value) {
    out->push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out->push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
    out->push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFu));
    out->push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFu));
}

// The bit pattern of one float, so the reference geometry is written as the
// bytes a buffer carries rather than as a text form of the number.
std::uint32_t FloatBits(float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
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

// --- Stage F66: the mesh emulation -------------------------------------------

MeshEmulation PlanMeshEmulation(const capture::Frame& frame, const capture::FrameCall& call) {
    MeshEmulation plan;
    plan.sequence = call.sequence;
    plan.pipeline = call.pipeline;
    plan.groups[0] = call.groups[0];
    plan.groups[1] = call.groups[1];
    plan.groups[2] = call.groups[2];
    // The meshlets the dispatch runs, one per work group in the baseline
    // contract. The product is taken in 64 bits so a wide grid cannot wrap it.
    const std::uint64_t meshlets = static_cast<std::uint64_t>(call.groups[0]) *
                                   static_cast<std::uint64_t>(call.groups[1]) *
                                   static_cast<std::uint64_t>(call.groups[2]);
    const std::uint64_t vertex_bytes =
        meshlets * kMeshEmulationVerticesPerMeshlet * kMeshEmulationVertexStride;
    const std::uint64_t index_bytes =
        meshlets * kMeshEmulationIndicesPerMeshlet * sizeof(std::uint32_t);
    const std::uint64_t geometry_bytes = vertex_bytes + index_bytes;
    if (meshlets == 0 || geometry_bytes > kMeshEmulationMaxGeometryBytes) {
        // The caller reads a zero geometry resource as "not planned": the
        // dispatch asks for either nothing or more transient geometry than the
        // ceiling allows.
        return plan;
    }
    plan.meshlet_count = static_cast<std::uint32_t>(meshlets);
    plan.geometry_bytes = geometry_bytes;
    // The first transient pair sits past every id the capture carries. The
    // translation moves each further dispatch's pair two ids along.
    std::uint32_t highest = 0;
    for (const capture::ResourceSnapshot& resource : frame.resources) {
        if (resource.id > highest) {
            highest = resource.id;
        }
    }
    plan.geometry_resource = highest + 1u;
    plan.arguments_resource = highest + 2u;
    return plan;
}

MeshEmulationDraw MeshEmulationDrawFor(const MeshEmulation& plan) {
    MeshEmulationDraw draw;
    draw.index_count = plan.meshlet_count * kMeshEmulationIndicesPerMeshlet;
    return draw;
}

void WriteMeshEmulationDraw(const MeshEmulation& plan, std::vector<std::uint8_t>* out) {
    out->clear();
    const MeshEmulationDraw draw = MeshEmulationDrawFor(plan);
    PushU32(out, draw.index_count);
    PushU32(out, draw.instance_count);
    PushU32(out, draw.start_index_location);
    PushU32(out, static_cast<std::uint32_t>(draw.base_vertex_location));
    PushU32(out, draw.start_instance_location);
}

void WriteMeshEmulationReferenceStreams(const MeshEmulation& plan,
                                        std::vector<std::uint8_t>* vertices,
                                        std::vector<std::uint8_t>* indices) {
    vertices->clear();
    indices->clear();
    vertices->reserve(static_cast<std::size_t>(plan.meshlet_count) *
                      kMeshEmulationVerticesPerMeshlet * kMeshEmulationVertexStride);
    indices->reserve(static_cast<std::size_t>(plan.meshlet_count) *
                     kMeshEmulationIndicesPerMeshlet * sizeof(std::uint32_t));
    for (std::uint32_t meshlet = 0; meshlet < plan.meshlet_count; ++meshlet) {
        for (std::uint32_t corner = 0; corner < kMeshEmulationVerticesPerMeshlet; ++corner) {
            const std::uint32_t vertex = meshlet * kMeshEmulationVerticesPerMeshlet + corner;
            const float position[4] = {0.25f * static_cast<float>(vertex), 1.0f, 0.0f, 1.0f};
            for (const float component : position) {
                PushU32(vertices, FloatBits(component));
            }
        }
        for (std::uint32_t corner = 0; corner < kMeshEmulationIndicesPerMeshlet; ++corner) {
            PushU32(indices, meshlet * kMeshEmulationVerticesPerMeshlet + corner);
        }
    }
}

// --- The whole frame ---------------------------------------------------------

Translation TranslateFrame(const capture::Frame& frame, const Features& features) {
    Translation translation;
    // i443: the state shadow of the list this frame becomes. With
    // BLACKWALL_GPU_STATE_SHADOW off (the default) every command below is
    // emitted exactly as before; with it on, a bind or a push that repeats the
    // value the list already holds is not emitted. The transition table has no
    // part here: a Vulkan barrier is always a layout and hazard transition, so
    // there is no compression metadata for it to resolve.
    blackwall::gpu::state::ListStateShadow state_shadow;
    // The offset the last emitted push constant wrote. A push at another offset
    // forgets the shadow's constant slots first, so an overlapping write can
    // never be hidden behind an entry the host no longer holds.
    std::uint32_t last_push_offset = 0;
    bool has_last_push = false;
    for (std::size_t call_index = 0; call_index < frame.calls.size(); ++call_index) {
        const capture::FrameCall& call = frame.calls[call_index];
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
                has_last_push = false;
                if (state_shadow.NeedsStateWrite(
                        blackwall::gpu::state::kPipeline, 0u,
                        static_cast<std::uint64_t>(call.pipeline))) {
                    translation.commands.push_back(std::move(command));
                }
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
                // The whole table binding is the shadow's value for the slot
                // the table starts at, so binding the same table again costs
                // no host call.
                const std::uint64_t fields[7] = {
                    std::uint64_t{command.set}, std::uint64_t{command.first_binding},
                    std::uint64_t{command.descriptor_count},
                    std::uint64_t{command.descriptor_type},
                    std::uint64_t{command.descriptor_base},
                    std::uint64_t{command.stage_mask}, std::uint64_t{0}};
                const std::uint64_t digest = blackwall::gpu::state::StateWriteDigest(
                    0x4453ull, fields, sizeof(fields), command.first_binding);
                if (state_shadow.NeedsStateWrite(blackwall::gpu::state::kDescriptorTable,
                                                 command.first_binding, digest)) {
                    translation.commands.push_back(std::move(command));
                }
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
                if (!has_last_push || last_push_offset != call.constant_offset) {
                    state_shadow.Invalidate(blackwall::gpu::state::kRootArguments);
                    last_push_offset = call.constant_offset;
                    has_last_push = true;
                }
                const std::uint64_t digest = blackwall::gpu::state::StateWriteDigest(
                    0x5055ull, command.constants.data(), command.constants.size(),
                    (std::uint64_t{command.stage_mask} << 32) | command.constant_offset);
                if (state_shadow.NeedsStateWrite(blackwall::gpu::state::kRootArguments,
                                                 call.constant_offset, digest)) {
                    translation.commands.push_back(std::move(command));
                }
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
                            " is an indirect mesh dispatch, which the emulation does not lower;"
                            " a direct DispatchMesh takes the compute path and the indirect one"
                            " still needs the native mesh path");
                        continue;
                }
                translation.commands.push_back(std::move(command));
                break;
            }

            case capture::CallKind::kDispatchMesh: {
                if (!features.mesh_shader && !features.mesh_shader_emulation) {
                    translation.unsupported.push_back(
                        SequenceOf(call) + " needs VK_EXT_mesh_shader, which the device lacks");
                    break;
                }
                if (!features.mesh_shader_emulation) {
                    Command command = make_command();
                    command.op = Op::kDrawMeshTasks;
                    command.stage_mask = kStageMesh;
                    command.groups[0] = call.groups[0];
                    command.groups[1] = call.groups[1];
                    command.groups[2] = call.groups[2];
                    translation.commands.push_back(std::move(command));
                    break;
                }
                // Stage F66: the emulation. A group count of zero runs
                // nothing, exactly as the console's own dispatch would.
                if (call.groups[0] == 0u || call.groups[1] == 0u || call.groups[2] == 0u) {
                    break;
                }
                // The dispatch runs under the last pipeline state the frame
                // set before it; one with none behind it is refused instead of
                // bound to nothing.
                std::uint32_t pipeline = 0;
                bool pipeline_found = false;
                for (std::size_t before = call_index; before-- > 0;) {
                    if (frame.calls[before].kind == capture::CallKind::kSetPipelineState) {
                        pipeline = frame.calls[before].pipeline;
                        pipeline_found = true;
                        break;
                    }
                }
                if (!pipeline_found) {
                    translation.unsupported.push_back(
                        SequenceOf(call) + " runs before the frame set a pipeline state");
                    break;
                }
                MeshEmulation plan = PlanMeshEmulation(frame, call);
                plan.pipeline = pipeline;
                if (plan.geometry_resource == 0u) {
                    translation.unsupported.push_back(
                        SequenceOf(call) + " asks for more transient geometry than the mesh"
                                       " emulation plans for its buffers");
                    break;
                }
                // Each emulated dispatch of the frame takes its own pair of
                // transient buffers, two ids along from the one before.
                plan.geometry_resource +=
                    2u * static_cast<std::uint32_t>(translation.mesh_emulations.size());
                plan.arguments_resource = plan.geometry_resource + 1u;
                translation.mesh_emulations.push_back(plan);

                // The emulation's compute pipeline stands in for the console
                // pipeline's mesh and amplification programs; the backend
                // binds the compute state it made for that pipeline.
                Command bind = make_command();
                bind.op = Op::kBindPipeline;
                bind.pipeline = plan.pipeline;
                bind.stage_mask = kStageCompute;
                translation.commands.push_back(std::move(bind));

                Command dispatch = make_command();
                dispatch.op = Op::kDispatch;
                dispatch.groups[0] = call.groups[0];
                dispatch.groups[1] = call.groups[1];
                dispatch.groups[2] = call.groups[2];
                translation.commands.push_back(std::move(dispatch));

                // The compute's writes reach the draw as vertex attributes, as
                // indices and as the indirect arguments, so the barriers the
                // emulation records name both sides of each buffer.
                Command geometry_barrier = make_command();
                geometry_barrier.op = Op::kPipelineBarrier;
                geometry_barrier.resource = plan.geometry_resource;
                geometry_barrier.src_stage = vk::kPipelineStageComputeShaderBit;
                geometry_barrier.src_access = vk::kAccessShaderWriteBit;
                geometry_barrier.dst_stage = vk::kPipelineStageVertexInputBit;
                geometry_barrier.dst_access =
                    vk::kAccessVertexAttributeReadBit | vk::kAccessIndexReadBit;
                translation.commands.push_back(std::move(geometry_barrier));

                Command arguments_barrier = make_command();
                arguments_barrier.op = Op::kPipelineBarrier;
                arguments_barrier.resource = plan.arguments_resource;
                arguments_barrier.src_stage = vk::kPipelineStageComputeShaderBit;
                arguments_barrier.src_access = vk::kAccessShaderWriteBit;
                arguments_barrier.dst_stage = vk::kPipelineStageDrawIndirectBit;
                arguments_barrier.dst_access = vk::kAccessIndirectCommandReadBit;
                translation.commands.push_back(std::move(arguments_barrier));

                // Issue #1062: the compute dispatch and the indexed draw do
                // not share one bind point. The graphics pipeline is bound
                // explicitly after the barriers so the draw runs on the
                // graphics bind point the indirect draw needs.
                Command graphics_bind = make_command();
                graphics_bind.op = Op::kBindPipeline;
                graphics_bind.pipeline = plan.pipeline;
                graphics_bind.stage_mask = kStageVertex | kStageFragment;
                translation.commands.push_back(std::move(graphics_bind));

                Command draw = make_command();
                draw.op = Op::kDrawIndexedIndirect;
                draw.resource = plan.arguments_resource;
                draw.draw_count = 1u;
                draw.stride = kMeshEmulationArgumentStride;
                translation.commands.push_back(std::move(draw));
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
