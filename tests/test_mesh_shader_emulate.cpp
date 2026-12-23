// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Stage F66 - the compute mesh-shader emulation.
//
// What is checked here:
//  * the plan of one emulated `DispatchMesh`: the meshlet count the group
//    counts name, the transient pair past the capture's own resources, the
//    geometry bytes the baseline shape needs, and the two refusals (a group
//    count of zero runs nothing, a grid past the ceiling is named);
//  * the translated frame: the emulated path emits the bind, the compute
//    dispatch, the two barriers and the indexed indirect draw, and the frame
//    stays complete; the native path and the refusal are unchanged;
//  * the geometry contract: the draw record and the reference vertex and
//    index streams, recomputed in this test and compared byte for byte;
//  * the probe side: the tier names, the `BLACKWALL_EMULATE_MESH_SHADERS`
//    parse and the policy the capabilities select.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "blackwall/gpu/d3d12_core_probe.h"
#include "blackwall/gpu/vulkan_bridge.h"

namespace {

using namespace blackwall::gpu;

// A frame with one mesh pipeline, one resource and one `DispatchMesh` call.
capture::Frame MeshFrame(uint32_t groups_x, uint32_t groups_y, uint32_t groups_z) {
    capture::Frame frame;
    frame.width = 8;
    frame.height = 8;
    capture::PipelineSnapshot pipeline;
    pipeline.id = 1;
    pipeline.shaders.mesh = true;
    frame.pipelines.push_back(pipeline);
    capture::ResourceSnapshot resource;
    resource.id = 7;
    resource.kind = capture::ResourceKind::kVertexBuffer;
    resource.name = "capture-resource";
    frame.resources.push_back(resource);
    capture::FrameCall select;
    select.sequence = 4;
    select.kind = capture::CallKind::kSetPipelineState;
    select.pipeline = 1;
    frame.calls.push_back(select);
    capture::FrameCall mesh;
    mesh.sequence = 9;
    mesh.kind = capture::CallKind::kDispatchMesh;
    mesh.groups[0] = groups_x;
    mesh.groups[1] = groups_y;
    mesh.groups[2] = groups_z;
    frame.calls.push_back(mesh);
    return frame;
}

bridge::Features EmulatingFeatures() {
    bridge::Features features;
    features.mesh_shader = false;
    features.mesh_shader_emulation = true;
    return features;
}

void TestEmulatedSequence() {
    const capture::Frame frame = MeshFrame(2, 1, 1);
    const bridge::Translation translation = bridge::TranslateFrame(frame, EmulatingFeatures());
    SX_REQUIRE(translation.complete);
    SX_REQUIRE(translation.unsupported.empty());
    SX_REQUIRE(translation.mesh_emulations.size() == 1);
    const bridge::MeshEmulation& emulated = translation.mesh_emulations.front();
    SX_REQUIRE(emulated.sequence == 9);
    SX_REQUIRE(emulated.pipeline == 1);
    SX_REQUIRE(emulated.meshlet_count == 2);
    // The transient pair sits past the capture's own resource id 7.
    SX_REQUIRE(emulated.geometry_resource == 8);
    SX_REQUIRE(emulated.arguments_resource == 9);
    // Two meshlets of three float4 vertices and three uint32 indices.
    SX_REQUIRE(emulated.geometry_bytes == 2u * (3u * 16u + 3u * 4u));

    // One command for the pipeline state the frame set, then the six the
    // emulation lowers the dispatch into (issue #1062 adds the explicit
    // graphics bind before the indexed draw).
    SX_REQUIRE(translation.commands.size() == 7);
    SX_REQUIRE(translation.commands[0].op == bridge::Op::kBindPipeline);
    SX_REQUIRE(translation.commands[0].pipeline == 1);
    SX_REQUIRE(translation.commands[0].sequence == 4);
    SX_REQUIRE(translation.commands[1].op == bridge::Op::kBindPipeline);
    SX_REQUIRE(translation.commands[1].pipeline == 1);
    SX_REQUIRE(translation.commands[1].stage_mask == bridge::kStageCompute);
    SX_REQUIRE(translation.commands[2].op == bridge::Op::kDispatch);
    SX_REQUIRE(translation.commands[2].groups[0] == 2);
    SX_REQUIRE(translation.commands[2].groups[1] == 1);
    SX_REQUIRE(translation.commands[2].groups[2] == 1);
    SX_REQUIRE(translation.commands[3].op == bridge::Op::kPipelineBarrier);
    SX_REQUIRE(translation.commands[3].resource == emulated.geometry_resource);
    SX_REQUIRE(translation.commands[3].src_stage == vk::kPipelineStageComputeShaderBit);
    SX_REQUIRE(translation.commands[3].src_access == vk::kAccessShaderWriteBit);
    SX_REQUIRE(translation.commands[3].dst_stage == vk::kPipelineStageVertexInputBit);
    SX_REQUIRE(translation.commands[3].dst_access ==
               (vk::kAccessVertexAttributeReadBit | vk::kAccessIndexReadBit));
    SX_REQUIRE(translation.commands[4].op == bridge::Op::kPipelineBarrier);
    SX_REQUIRE(translation.commands[4].resource == emulated.arguments_resource);
    SX_REQUIRE(translation.commands[4].src_stage == vk::kPipelineStageComputeShaderBit);
    SX_REQUIRE(translation.commands[4].src_access == vk::kAccessShaderWriteBit);
    SX_REQUIRE(translation.commands[4].dst_stage == vk::kPipelineStageDrawIndirectBit);
    SX_REQUIRE(translation.commands[4].dst_access == vk::kAccessIndirectCommandReadBit);
    SX_REQUIRE(translation.commands[5].op == bridge::Op::kBindPipeline);
    SX_REQUIRE(translation.commands[5].pipeline == 1);
    SX_REQUIRE(translation.commands[5].stage_mask ==
               (bridge::kStageVertex | bridge::kStageFragment));
    SX_REQUIRE(translation.commands[6].op == bridge::Op::kDrawIndexedIndirect);
    SX_REQUIRE(translation.commands[6].resource == emulated.arguments_resource);
    SX_REQUIRE(translation.commands[6].draw_count == 1);
    SX_REQUIRE(translation.commands[6].stride == bridge::kMeshEmulationArgumentStride);
    // Every command of the lowering carries the call it came from.
    for (std::size_t index = 1; index < translation.commands.size(); ++index) {
        SX_REQUIRE(translation.commands[index].sequence == 9);
    }
}

void TestDrawRecord() {
    const capture::Frame frame = MeshFrame(2, 1, 1);
    const bridge::MeshEmulation plan = bridge::PlanMeshEmulation(frame, frame.calls.back());
    SX_REQUIRE(plan.meshlet_count == 2);
    const bridge::MeshEmulationDraw draw = bridge::MeshEmulationDrawFor(plan);
    SX_REQUIRE(draw.index_count == 6);
    SX_REQUIRE(draw.instance_count == 1);
    SX_REQUIRE(draw.start_index_location == 0);
    SX_REQUIRE(draw.base_vertex_location == 0);
    SX_REQUIRE(draw.start_instance_location == 0);
    std::vector<uint8_t> record;
    bridge::WriteMeshEmulationDraw(plan, &record);
    SX_REQUIRE(record.size() == bridge::kMeshEmulationArgumentStride);
    // The five dwords, little endian, the console's argument order.
    const uint32_t words[5] = {6, 1, 0, 0, 0};
    for (uint32_t index = 0; index < 5; ++index) {
        uint32_t value = 0;
        std::memcpy(&value, record.data() + index * 4u, 4u);
        SX_REQUIRE(value == words[index]);
    }
}

void TestReferenceStreams() {
    const capture::Frame frame = MeshFrame(2, 1, 1);
    const bridge::MeshEmulation plan = bridge::PlanMeshEmulation(frame, frame.calls.back());
    std::vector<uint8_t> vertices;
    std::vector<uint8_t> indices;
    bridge::WriteMeshEmulationReferenceStreams(plan, &vertices, &indices);
    // The recomputation this test owns: one float4 position per vertex, then
    // the indices, meshlet by meshlet.
    const uint32_t meshlets = plan.meshlet_count;
    SX_REQUIRE(meshlets == 2);
    SX_REQUIRE(vertices.size() == meshlets * 3u * 16u);
    SX_REQUIRE(indices.size() == meshlets * 3u * 4u);
    for (uint32_t meshlet = 0; meshlet < meshlets; ++meshlet) {
        for (uint32_t corner = 0; corner < 3u; ++corner) {
            const uint32_t vertex = meshlet * 3u + corner;
            const float position[4] = {0.25f * static_cast<float>(vertex), 1.0f, 0.0f, 1.0f};
            for (uint32_t component = 0; component < 4u; ++component) {
                uint32_t bits = 0;
                std::memcpy(&bits, &position[component], 4u);
                uint32_t read = 0;
                std::memcpy(&read, vertices.data() + vertex * 16u + component * 4u, 4u);
                SX_REQUIRE(read == bits);
            }
        }
        for (uint32_t corner = 0; corner < 3u; ++corner) {
            uint32_t index = 0;
            std::memcpy(&index, indices.data() + (meshlet * 3u + corner) * 4u, 4u);
            SX_REQUIRE(index == meshlet * 3u + corner);
        }
    }
}

void TestNativePathUnchanged() {
    const capture::Frame frame = MeshFrame(2, 1, 1);
    bridge::Features features;
    features.mesh_shader = true;
    const bridge::Translation translation = bridge::TranslateFrame(frame, features);
    SX_REQUIRE(translation.complete);
    SX_REQUIRE(translation.unsupported.empty());
    SX_REQUIRE(translation.mesh_emulations.empty());
    SX_REQUIRE(translation.commands.size() == 2);
    SX_REQUIRE(translation.commands[1].op == bridge::Op::kDrawMeshTasks);
    SX_REQUIRE(translation.commands[1].groups[0] == 2);
}

void TestRefusalWithoutEmulation() {
    const capture::Frame frame = MeshFrame(2, 1, 1);
    bridge::Features features;
    const bridge::Translation translation = bridge::TranslateFrame(frame, features);
    SX_REQUIRE(!translation.complete);
    SX_REQUIRE(translation.unsupported.size() == 1);
    SX_REQUIRE(translation.unsupported[0].find("VK_EXT_mesh_shader") != std::string::npos);
    SX_REQUIRE(translation.mesh_emulations.empty());
}

void TestZeroGroupsIsNothing() {
    const capture::Frame frame = MeshFrame(0, 1, 1);
    const bridge::Translation translation = bridge::TranslateFrame(frame, EmulatingFeatures());
    SX_REQUIRE(translation.complete);
    SX_REQUIRE(translation.unsupported.empty());
    // The pipeline state the frame set still binds; the dispatch itself adds
    // nothing.
    SX_REQUIRE(translation.commands.size() == 1);
    SX_REQUIRE(translation.commands[0].op == bridge::Op::kBindPipeline);
    SX_REQUIRE(translation.mesh_emulations.empty());
}

void TestOversizedGridIsRefused() {
    const capture::Frame frame = MeshFrame(65535, 65535, 65535);
    const bridge::Translation translation = bridge::TranslateFrame(frame, EmulatingFeatures());
    SX_REQUIRE(!translation.complete);
    SX_REQUIRE(translation.unsupported.size() == 1);
    SX_REQUIRE(translation.unsupported[0].find("transient geometry") != std::string::npos);
    // The pipeline state the frame set still binds; the refused dispatch adds
    // nothing.
    SX_REQUIRE(translation.commands.size() == 1);
    SX_REQUIRE(translation.mesh_emulations.empty());
}

void TestTwoDispatchesTakeTheirOwnBuffers() {
    capture::Frame frame = MeshFrame(2, 1, 1);
    capture::FrameCall second;
    second.sequence = 10;
    second.kind = capture::CallKind::kDispatchMesh;
    second.groups[0] = 1;
    second.groups[1] = 1;
    second.groups[2] = 1;
    frame.calls.push_back(second);
    const bridge::Translation translation = bridge::TranslateFrame(frame, EmulatingFeatures());
    SX_REQUIRE(translation.complete);
    SX_REQUIRE(translation.mesh_emulations.size() == 2);
    SX_REQUIRE(translation.mesh_emulations[0].geometry_resource == 8);
    SX_REQUIRE(translation.mesh_emulations[0].arguments_resource == 9);
    SX_REQUIRE(translation.mesh_emulations[1].geometry_resource == 10);
    SX_REQUIRE(translation.mesh_emulations[1].arguments_resource == 11);
}

void TestIndirectMeshBoundary() {
    capture::Frame frame = MeshFrame(2, 1, 1);
    capture::FrameCall indirect;
    indirect.sequence = 11;
    indirect.kind = capture::CallKind::kExecuteIndirect;
    indirect.indirect_kind = capture::IndirectKind::kDispatchMesh;
    indirect.resource = 7;
    indirect.argument_stride = 12;
    indirect.max_command_count = 1;
    frame.calls.push_back(indirect);
    const bridge::Translation translation = bridge::TranslateFrame(frame, EmulatingFeatures());
    SX_REQUIRE(!translation.complete);
    SX_REQUIRE(translation.unsupported.size() == 1);
    SX_REQUIRE(translation.unsupported[0].find("indirect mesh dispatch") != std::string::npos);
    // The predicate that names the native path's need still holds for the call.
    SX_REQUIRE(bridge::RequiresMeshShader(indirect));
}

void TestEmulationPolicy() {
    using blackwall::MeshEmulationOverride;
    SX_REQUIRE(blackwall::ParseMeshEmulationOverride(nullptr) == MeshEmulationOverride::kDefault);
    SX_REQUIRE(blackwall::ParseMeshEmulationOverride("") == MeshEmulationOverride::kDefault);
    SX_REQUIRE(blackwall::ParseMeshEmulationOverride("0") == MeshEmulationOverride::kForceOff);
    SX_REQUIRE(blackwall::ParseMeshEmulationOverride("off") == MeshEmulationOverride::kForceOff);
    SX_REQUIRE(blackwall::ParseMeshEmulationOverride("false") == MeshEmulationOverride::kForceOff);
    SX_REQUIRE(blackwall::ParseMeshEmulationOverride("1") == MeshEmulationOverride::kForceOn);
    SX_REQUIRE(blackwall::ParseMeshEmulationOverride("true") == MeshEmulationOverride::kForceOn);

    blackwall::D3D12CoreCapabilities caps;
    // An unprobed host is unknown: the emulation waits for an answer.
    caps.mesh_shader_probed = false;
    caps.mesh_shader_tier = 0;
    SX_REQUIRE(!blackwall::MeshShaderEmulationForRun(caps));
    // A probed tier of zero is the host the emulation exists for.
    caps.mesh_shader_probed = true;
    SX_REQUIRE(blackwall::MeshShaderEmulationForRun(caps));
    // A host with the tier keeps its native path.
    caps.mesh_shader_tier = 1;
    SX_REQUIRE(!blackwall::MeshShaderEmulationForRun(caps));
}

void TestTierNames() {
    // The named tier values are the enumeration the build's SDK declares (a
    // newer SDK renumbered them once already), so the test asks for the two
    // ends of that enumeration through the probe's own answer on a live device
    // and checks the unknown spelling here.
    SX_REQUIRE(!blackwall::MeshShaderTierName(0).empty());
    SX_REQUIRE(!blackwall::MeshShaderTierName(1).empty());
    SX_REQUIRE(blackwall::MeshShaderTierName(0xFFFFu).find("unknown (65535)") != std::string::npos);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    TestEmulatedSequence();
    TestDrawRecord();
    TestReferenceStreams();
    TestNativePathUnchanged();
    TestRefusalWithoutEmulation();
    TestZeroGroupsIsNothing();
    TestOversizedGridIsRefused();
    TestTwoDispatchesTakeTheirOwnBuffers();
    TestIndirectMeshBoundary();
    TestEmulationPolicy();
    TestTierNames();
    std::printf("test_mesh_shader_emulate: all checks passed\n");
    return 0;
}
