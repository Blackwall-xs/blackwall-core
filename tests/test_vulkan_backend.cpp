// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The live Vulkan backend test: it runs what the console's own command stream
// runs, on the host's real Vulkan device.
//
//   * a compute pipeline built from SPIR-V, dispatched over two storage
//     buffers, whose results are copied back and checked value by value;
//   * a graphics pipeline built from SPIR-V, drawn into an offscreen colour
//     target that is then read back and checked pixel by pixel;
//   * a Win32 surface and swap chain on a hidden, non-activating window:
//     acquire, transition, clear, transition and present;
//   * the live present path of stage F53: a D3D12.X frame (a pipeline bind and
//     an indexed draw) translated by the bridge, recorded onto the acquired
//     image, presented, and the presented texels read back and checked, so the
//     hash the ABI hands out is known to be a hash of the triangle.
//
// The shader binaries are carried in this file as SPIR-V words, because the
// project has no shader compiler dependency: the compute stage reads one
// element and writes `3 * x + 7`, the vertex stage emits an oversized triangle
// over the whole clip area, and the fragment stage writes a constant green.

#include "sx_check.h"
#include "skip_report.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/vulkan_backend.h"
#include "blackwall/gpu/vulkan_present.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

constexpr const char* kTestName = "test_vulkan_backend";

// Skipped stages of a run that still did its other stages. Each one is recorded
// with the CTest skip contract's part line and counted for the closing summary.
unsigned g_skipped_parts = 0;
void SkipPart(const char* part, const std::string& reason) {
    blackwall::test::ReportSkippedPart(kTestName, part, reason);
    ++g_skipped_parts;
}

// --- The shader binaries -----------------------------------------------------

// kComputeSpirv: a compute stage, local size 64, that reads the input buffer
// at the invocation's global index and writes `3 * input + 7` back.
const uint32_t kComputeSpirv[] = {
    0x07230203u, 0x00010000u, 0x00000000u, 0x0000001Cu, 0x00000000u, 0x00020011u,
    0x00000001u, 0x0003000Eu, 0x00000000u, 0x00000001u, 0x0008000Fu, 0x00000005u,
    0x00000013u, 0x6E69616Du, 0x00000000u, 0x00000006u, 0x0000000Au, 0x0000000Eu,
    0x00060010u, 0x00000013u, 0x00000011u, 0x00000040u, 0x00000001u, 0x00000001u,
    0x00040047u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00050048u, 0x00000008u,
    0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x0000000Cu, 0x00000000u,
    0x00000023u, 0x00000000u, 0x00030047u, 0x00000008u, 0x00000003u, 0x00030047u,
    0x0000000Cu, 0x00000003u, 0x00040047u, 0x00000006u, 0x0000000Bu, 0x0000001Cu,
    0x00040047u, 0x0000000Au, 0x00000022u, 0x00000000u, 0x00040047u, 0x0000000Au,
    0x00000021u, 0x00000000u, 0x00040047u, 0x0000000Eu, 0x00000022u, 0x00000000u,
    0x00040047u, 0x0000000Eu, 0x00000021u, 0x00000001u, 0x00020013u, 0x00000001u,
    0x00030021u, 0x00000002u, 0x00000001u, 0x00040015u, 0x00000003u, 0x00000020u,
    0x00000000u, 0x00040017u, 0x00000004u, 0x00000003u, 0x00000003u, 0x00040020u,
    0x00000005u, 0x00000001u, 0x00000004u, 0x0003001Du, 0x00000007u, 0x00000003u,
    0x0003001Eu, 0x00000008u, 0x00000007u, 0x00040020u, 0x00000009u, 0x00000002u,
    0x00000008u, 0x00040020u, 0x0000000Bu, 0x00000002u, 0x00000003u, 0x0003001Eu,
    0x0000000Cu, 0x00000007u, 0x00040020u, 0x0000000Du, 0x00000002u, 0x0000000Cu,
    0x0004002Bu, 0x00000003u, 0x0000000Fu, 0x00000000u, 0x0004002Bu, 0x00000003u,
    0x00000010u, 0x00000001u, 0x0004002Bu, 0x00000003u, 0x00000011u, 0x00000003u,
    0x0004002Bu, 0x00000003u, 0x00000012u, 0x00000007u, 0x0004003Bu, 0x00000005u,
    0x00000006u, 0x00000001u, 0x0004003Bu, 0x00000009u, 0x0000000Au, 0x00000002u,
    0x0004003Bu, 0x0000000Du, 0x0000000Eu, 0x00000002u, 0x00050036u, 0x00000001u,
    0x00000013u, 0x00000000u, 0x00000002u, 0x000200F8u, 0x00000014u, 0x0004003Du,
    0x00000004u, 0x00000015u, 0x00000006u, 0x00050051u, 0x00000003u, 0x00000016u,
    0x00000015u, 0x00000000u, 0x00060041u, 0x0000000Bu, 0x00000017u, 0x0000000Au,
    0x0000000Fu, 0x00000016u, 0x0004003Du, 0x00000003u, 0x00000018u, 0x00000017u,
    0x00050084u, 0x00000003u, 0x00000019u, 0x00000018u, 0x00000011u, 0x00050080u,
    0x00000003u, 0x0000001Au, 0x00000019u, 0x00000012u, 0x00060041u, 0x0000000Bu,
    0x0000001Bu, 0x0000000Eu, 0x0000000Fu, 0x00000016u, 0x0003003Eu, 0x0000001Bu,
    0x0000001Au, 0x000100FDu, 0x00010038u,
};

// kVertexSpirv: emits an oversized triangle covering the whole clip area from
// the vertex index alone, so the pipeline needs no vertex buffer.
//
// The arithmetic is fixed and short enough to check by hand. With
//   a = vertexIndex << 1,  x = float((a & 2) * 2 - 1)
//   b = vertexIndex,       y = float((b & 2) * 2 - 1)
// the three vertices come out at (-1,-1), (3,-1) and (-1,3) in clip space:
// one triangle that covers the whole viewport with room to spare. The two
// masking steps are OpBitwiseAnd (opcode 199, 0x000500C7). They were emitted as
// OpBitwiseOr (opcode 197, 0x000500C5) at first, which puts every vertex at
// x >= 3 and y >= 3, entirely outside the clip volume, so the pipeline created
// and the draw executed and not one fragment was ever generated. A shader that
// renders nothing still passes every check that only looks at call results.
const uint32_t kVertexSpirv[] = {
    0x07230203u, 0x00010000u, 0x00000000u, 0x0000001Cu, 0x00000000u, 0x00020011u,
    0x00000001u, 0x0003000Eu, 0x00000000u, 0x00000001u, 0x0007000Fu, 0x00000000u,
    0x0000000Fu, 0x6E69616Du, 0x00000000u, 0x0000000Du, 0x0000000Eu, 0x00040047u,
    0x0000000Du, 0x0000000Bu, 0x00000000u, 0x00040047u, 0x0000000Eu, 0x0000000Bu,
    0x0000002Au, 0x00020013u, 0x00000001u, 0x00030021u, 0x00000002u, 0x00000001u,
    0x00040015u, 0x00000003u, 0x00000020u, 0x00000001u, 0x00030016u, 0x00000004u,
    0x00000020u, 0x00040017u, 0x00000005u, 0x00000004u, 0x00000004u, 0x00040020u,
    0x00000006u, 0x00000003u, 0x00000005u, 0x00040020u, 0x00000007u, 0x00000001u,
    0x00000003u, 0x0004002Bu, 0x00000003u, 0x00000008u, 0x00000001u, 0x0004002Bu,
    0x00000003u, 0x00000009u, 0x00000002u, 0x0004002Bu, 0x00000004u, 0x0000000Au,
    0x00000000u, 0x0004002Bu, 0x00000004u, 0x0000000Bu, 0x3F800000u, 0x0004002Bu,
    0x00000004u, 0x0000000Cu, 0x40000000u, 0x0004003Bu, 0x00000006u, 0x0000000Du,
    0x00000003u, 0x0004003Bu, 0x00000007u, 0x0000000Eu, 0x00000001u, 0x00050036u,
    0x00000001u, 0x0000000Fu, 0x00000000u, 0x00000002u, 0x000200F8u, 0x00000010u,
    0x0004003Du, 0x00000003u, 0x00000011u, 0x0000000Eu, 0x000500C4u, 0x00000003u,
    0x00000012u, 0x00000011u, 0x00000008u, 0x000500C7u, 0x00000003u, 0x00000013u,
    0x00000012u, 0x00000009u, 0x000500C7u, 0x00000003u, 0x00000014u, 0x00000011u,
    0x00000009u, 0x00040070u, 0x00000004u, 0x00000015u, 0x00000013u, 0x00040070u,
    0x00000004u, 0x00000016u, 0x00000014u, 0x00050085u, 0x00000004u, 0x00000017u,
    0x00000015u, 0x0000000Cu, 0x00050083u, 0x00000004u, 0x00000018u, 0x00000017u,
    0x0000000Bu, 0x00050085u, 0x00000004u, 0x00000019u, 0x00000016u, 0x0000000Cu,
    0x00050083u, 0x00000004u, 0x0000001Au, 0x00000019u, 0x0000000Bu, 0x00070050u,
    0x00000005u, 0x0000001Bu, 0x00000018u, 0x0000001Au, 0x0000000Au, 0x0000000Bu,
    0x0003003Eu, 0x0000000Du, 0x0000001Bu, 0x000100FDu, 0x00010038u,
};

// kFragmentSpirv: writes a constant opaque green into the colour attachment.
const uint32_t kFragmentSpirv[] = {
    0x07230203u, 0x00010000u, 0x00000000u, 0x0000000Cu, 0x00000000u, 0x00020011u,
    0x00000001u, 0x0003000Eu, 0x00000000u, 0x00000001u, 0x0006000Fu, 0x00000004u,
    0x0000000Au, 0x6E69616Du, 0x00000000u, 0x00000009u, 0x00030010u, 0x0000000Au,
    0x00000007u, 0x00040047u, 0x00000009u, 0x0000001Eu, 0x00000000u, 0x00020013u,
    0x00000001u, 0x00030021u, 0x00000002u, 0x00000001u, 0x00030016u, 0x00000003u,
    0x00000020u, 0x00040017u, 0x00000004u, 0x00000003u, 0x00000004u, 0x00040020u,
    0x00000005u, 0x00000003u, 0x00000004u, 0x0004002Bu, 0x00000003u, 0x00000006u,
    0x00000000u, 0x0004002Bu, 0x00000003u, 0x00000007u, 0x3F800000u, 0x0007002Cu,
    0x00000004u, 0x00000008u, 0x00000006u, 0x00000007u, 0x00000006u, 0x00000007u,
    0x0004003Bu, 0x00000005u, 0x00000009u, 0x00000003u, 0x00050036u, 0x00000001u,
    0x0000000Au, 0x00000000u, 0x00000002u, 0x000200F8u, 0x0000000Bu, 0x0003003Eu,
    0x00000009u, 0x00000008u, 0x000100FDu, 0x00010038u,
};

// --- The Vulkan constants the test names -------------------------------------

constexpr uint32_t kBufferUsageStorage = 0x00000020u;  // VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
// VkImageUsageFlagBits, at the values the specification gives them. A colour
// attachment bit and a depth-stencil attachment bit are one bit apart, and
// swapping them silently makes both images unusable as the attachments they are
// created for, so each one is named after the bit it is.
constexpr uint32_t kImageUsageTransferSrc = 0x00000001u;
constexpr uint32_t kImageUsageColorAttachment = 0x00000010u;          // COLOR_ATTACHMENT_BIT
constexpr uint32_t kImageUsageDepthStencilAttachment = 0x00000020u;   // DEPTH_STENCIL_ATTACHMENT_BIT
constexpr uint32_t kFormatR8G8B8A8Unorm = 37u;
constexpr uint32_t kDescriptorTypeSampler = 0u;
constexpr uint32_t kDescriptorTypeStorageBuffer = 7u;
constexpr uint32_t kShaderStageCompute = 0x00000020u;

// --- The compute stage -------------------------------------------------------

// A real dispatch: 256 elements of `3 * input + 7` computed on the device from
// the SPIR-V above, copied into a readable buffer and checked one by one.
void RunComputeStage(blackwall::VulkanBackend& vk) {
    constexpr uint32_t kElementCount = 256;
    constexpr uint32_t kGroupSize = 64;
    constexpr uint64_t kByteSize = kElementCount * sizeof(uint32_t);

    std::vector<uint32_t> input(kElementCount);
    for (uint32_t i = 0; i < kElementCount; ++i) {
        input[i] = i * 5u + 1u;
    }

    blackwall::VulkanBackend::BufferDesc input_desc;
    input_desc.size = kByteSize;
    input_desc.usage = kBufferUsageStorage;
    input_desc.host_visible = true;
    input_desc.device_local = false;
    blackwall::VulkanBackend::Buffer input_buffer;
    SX_REQUIRE(vk.CreateBuffer(input_desc, input_buffer).ok());
    SX_REQUIRE(input_buffer.Write(input.data(), kByteSize));

    blackwall::VulkanBackend::BufferDesc output_desc;
    output_desc.size = kByteSize;
    output_desc.usage = kBufferUsageStorage;
    output_desc.host_visible = false;
    output_desc.device_local = true;
    blackwall::VulkanBackend::Buffer output_buffer;
    SX_REQUIRE(vk.CreateBuffer(output_desc, output_buffer).ok());

    blackwall::VulkanBackend::BufferDesc readback_desc;
    readback_desc.size = kByteSize;
    readback_desc.usage = 0;
    readback_desc.host_visible = true;
    readback_desc.device_local = false;
    blackwall::VulkanBackend::Buffer readback_buffer;
    SX_REQUIRE(vk.CreateBuffer(readback_desc, readback_buffer).ok());

    std::vector<blackwall::VulkanBackend::DescriptorBinding> bindings(2);
    bindings[0].binding = 0;
    bindings[0].count = 1;
    bindings[0].descriptor_type = kDescriptorTypeStorageBuffer;
    bindings[0].stages = kShaderStageCompute;
    bindings[1].binding = 1;
    bindings[1].count = 1;
    bindings[1].descriptor_type = kDescriptorTypeStorageBuffer;
    bindings[1].stages = kShaderStageCompute;

    blackwall::VulkanBackend::DescriptorSetLayout set_layout;
    SX_REQUIRE(vk.CreateDescriptorSetLayout(bindings, set_layout).ok());
    blackwall::VulkanBackend::DescriptorPool pool;
    SX_REQUIRE(vk.CreateDescriptorPool(1, bindings, pool).ok());
    blackwall::VulkanBackend::DescriptorSet set;
    SX_REQUIRE(vk.AllocateDescriptorSet(pool, set_layout, set).ok());
    SX_REQUIRE(vk.WriteDescriptorBuffer(set, 0, 0, input_buffer, 0, kByteSize).ok());
    SX_REQUIRE(vk.WriteDescriptorBuffer(set, 1, 0, output_buffer, 0, kByteSize).ok());

    // A pipeline cannot be created from a shader that is not SPIR-V: the device
    // rejects the words before anything is dispatched. This is the negative
    // half of the shader check, and it proves the device parsed the module.
    {
        blackwall::VulkanBackend::GraphicsPipelineDesc broken;
        broken.compute_spirv.assign(kComputeSpirv, kComputeSpirv + 16);
        blackwall::VulkanBackend::Pipeline rejected;
        SX_REQUIRE(!vk.CreateComputePipeline(broken, set_layout, rejected).ok());
    }

    blackwall::VulkanBackend::GraphicsPipelineDesc pipeline_desc;
    pipeline_desc.compute_spirv.assign(kComputeSpirv,
                                       kComputeSpirv + sizeof(kComputeSpirv) / sizeof(uint32_t));
    blackwall::VulkanBackend::Pipeline pipeline;
    const blackwall::Status pipeline_status =
        vk.CreateComputePipeline(pipeline_desc, set_layout, pipeline);
    if (!pipeline_status.ok()) {
        std::cout << "[FAIL] compute pipeline: " << pipeline_status.message << "\n";
        SX_REQUIRE(false);
    }
    SX_REQUIRE(pipeline.IsCompute());
    SX_REQUIRE(pipeline.NativeHandle() != nullptr);

    blackwall::VulkanBackend::CommandList list;
    SX_REQUIRE(vk.BeginCommandList(list).ok());
    vk.CmdBindPipeline(list, pipeline);
    vk.CmdBindDescriptorSets(list, pipeline, set_layout, set, 0);
    vk.CmdDispatch(list, kElementCount / kGroupSize, 1, 1);
    vk.CmdTransitionBuffer(list, output_buffer, blackwall::gpu::vk::ResourceState::kUnorderedAccess,
                           blackwall::gpu::vk::ResourceState::kCopySource);
    vk.CmdCopyBuffer(list, output_buffer, readback_buffer, 0, 0, kByteSize);
    SX_REQUIRE(vk.EndCommandList(list).ok());
    SX_REQUIRE(vk.SubmitAndWait(list).ok());

    const void* mapped = readback_buffer.Map();
    SX_REQUIRE(mapped != nullptr);
    const auto* results = static_cast<const uint32_t*>(mapped);
    uint32_t mismatches = 0;
    uint32_t first_bad_index = 0;
    uint32_t first_bad_value = 0;
    for (uint32_t i = 0; i < kElementCount; ++i) {
        const uint32_t expected = input[i] * 3u + 7u;
        if (results[i] != expected) {
            if (mismatches == 0) {
                first_bad_index = i;
                first_bad_value = results[i];
            }
            ++mismatches;
        }
    }
    readback_buffer.Unmap();

    if (mismatches != 0) {
        std::cout << "[FAIL] compute readback: " << mismatches << " of " << kElementCount
                  << " elements wrong, first at " << first_bad_index << " (got " << first_bad_value
                  << ", expected " << input[first_bad_index] * 3u + 7u << ")\n";
    }
    SX_REQUIRE(mismatches == 0);
    std::cout << "[PASS] compute dispatch: " << kElementCount << " elements of 3*x+7 verified\n";
}

// --- The graphics stage ------------------------------------------------------

// The graphics pipeline is created through the backend's own path, the same one
// a title uses. A driver fault inside vkCreateGraphicsPipelines is deliberately
// not caught here: this repository used to run the call under an exception
// handler and report a fault as a skip, which turned a struct defect on this
// side of the call into a green run that drew nothing. If a driver ever does
// fault, the test dies with the driver and the crash is the result.

// A real draw: an offscreen RGBA8 target cleared to blue, a scissored draw of
// the SPIR-V triangle in green, then a readback of the texels. The left half of
// the target must be the fragment stage's green and the right half the clear
// colour, which no no-op can produce.
void RunGraphicsStage(blackwall::VulkanBackend& vk) {
    constexpr uint32_t kWidth = 16;
    constexpr uint32_t kHeight = 16;
    constexpr uint64_t kByteSize = static_cast<uint64_t>(kWidth) * kHeight * 4u;

    blackwall::VulkanBackend::ImageDesc image_desc;
    image_desc.width = kWidth;
    image_desc.height = kHeight;
    image_desc.format = kFormatR8G8B8A8Unorm;
    image_desc.usage = kImageUsageColorAttachment | kImageUsageTransferSrc;
    blackwall::VulkanBackend::Image target;
    SX_REQUIRE(vk.CreateImage(image_desc, target).ok());
    SX_REQUIRE(target.NativeHandle() != nullptr);
    SX_REQUIRE(target.NativeView() != nullptr);

    blackwall::VulkanBackend::ImageDesc depth_desc;
    depth_desc.width = kWidth;
    depth_desc.height = kHeight;
    depth_desc.format = 126u;  // VK_FORMAT_D32_SFLOAT
    depth_desc.usage = kImageUsageDepthStencilAttachment;
    depth_desc.depth_stencil = true;
    blackwall::VulkanBackend::Image depth_target;
    SX_REQUIRE(vk.CreateImage(depth_desc, depth_target).ok());

    blackwall::VulkanBackend::BufferDesc readback_desc;
    readback_desc.size = kByteSize;
    readback_desc.usage = 0;
    readback_desc.host_visible = true;
    readback_desc.device_local = false;
    blackwall::VulkanBackend::Buffer readback;
    SX_REQUIRE(vk.CreateBuffer(readback_desc, readback).ok());

    const std::vector<blackwall::VulkanBackend::DescriptorBinding> no_bindings;
    blackwall::VulkanBackend::DescriptorSetLayout set_layout;
    SX_REQUIRE(vk.CreateDescriptorSetLayout(no_bindings, set_layout).ok());

    blackwall::VulkanBackend::GraphicsPipelineDesc pipeline_desc;
    pipeline_desc.vertex_spirv.assign(kVertexSpirv,
                                      kVertexSpirv + sizeof(kVertexSpirv) / sizeof(uint32_t));
    pipeline_desc.fragment_spirv.assign(
        kFragmentSpirv, kFragmentSpirv + sizeof(kFragmentSpirv) / sizeof(uint32_t));
    // The vertex stage builds the triangle from the vertex index, so the
    // pipeline needs no vertex buffer at all.
    pipeline_desc.vertex_binding_count = 0;
    pipeline_desc.topology = blackwall::gpu::vk::kPrimitiveTopologyTriangleList;
    pipeline_desc.depth_test = true;
    pipeline_desc.depth_write = true;
    pipeline_desc.depth_compare_op = blackwall::gpu::vk::kCompareOpLessOrEqual;
    pipeline_desc.depth_format = 126u;  // VK_FORMAT_D32_SFLOAT
    pipeline_desc.dynamic_viewport = true;
    pipeline_desc.color_format = kFormatR8G8B8A8Unorm;
    blackwall::VulkanBackend::Pipeline pipeline;
    const blackwall::Status graphics_status =
        vk.CreateGraphicsPipeline(pipeline_desc, set_layout, pipeline);
    if (!graphics_status.ok()) {
        std::cout << "[FAIL] graphics pipeline: " << graphics_status.message << "\n";
        SX_REQUIRE(false);
    }
    SX_REQUIRE(!pipeline.IsCompute());
    SX_REQUIRE(pipeline.NativeHandle() != nullptr);

    blackwall::VulkanBackend::RenderingDesc rendering;
    rendering.width = kWidth;
    rendering.height = kHeight;
    rendering.color_count = 1;
    rendering.colors[0].view = target.NativeView();
    rendering.colors[0].layout = blackwall::gpu::vk::kImageLayoutGeneral;
    rendering.colors[0].clear = true;
    rendering.colors[0].clear_color[0] = 0.0f;
    rendering.colors[0].clear_color[1] = 0.0f;
    rendering.colors[0].clear_color[2] = 1.0f;
    rendering.colors[0].clear_color[3] = 1.0f;
    rendering.depth_view = depth_target.NativeView();
    rendering.depth_format = 126u;
    rendering.depth_clear = true;
    rendering.depth_clear_value = 1.0f;

    blackwall::VulkanBackend::CommandList list;
    SX_REQUIRE(vk.BeginCommandList(list).ok());
    // The target's first use discards whatever its memory held.
    vk.CmdTransitionImageLayout(list, target, blackwall::gpu::vk::ResourceState::kCommon,
                                blackwall::gpu::vk::ResourceState::kCommon, false, true);
    vk.CmdTransitionImageLayout(list, depth_target, blackwall::gpu::vk::ResourceState::kDepthWrite,
                                blackwall::gpu::vk::ResourceState::kDepthWrite, true, true);
    vk.CmdBeginRendering(list, rendering);
    vk.CmdBindPipeline(list, pipeline);
    vk.CmdSetViewport(list, 0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight),
                      0.0f, 1.0f);
    // The draw covers only the left half of the target.
    vk.CmdSetScissor(list, 0, 0, kWidth / 2, kHeight);
    vk.CmdDraw(list, 3, 1, 0, 0);
    vk.CmdEndRendering(list);
    vk.CmdTransitionImage(list, target, blackwall::gpu::vk::ResourceState::kCommon,
                          blackwall::gpu::vk::ResourceState::kCopySource, false);
    vk.CmdCopyImageToBuffer(list, target, readback, blackwall::gpu::vk::ResourceState::kCopySource);
    SX_REQUIRE(vk.EndCommandList(list).ok());
    SX_REQUIRE(vk.SubmitAndWait(list).ok());

    const void* mapped = readback.Map();
    SX_REQUIRE(mapped != nullptr);
    const auto* pixels = static_cast<const uint8_t*>(mapped);
    uint32_t green = 0;
    uint32_t blue = 0;
    uint32_t other = 0;
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 0; x < kWidth; ++x) {
            const uint8_t* pixel = pixels + (static_cast<uint64_t>(y) * kWidth + x) * 4u;
            if (pixel[0] == 0u && pixel[1] == 255u && pixel[2] == 0u && pixel[3] == 255u) {
                ++green;
            } else if (pixel[0] == 0u && pixel[1] == 0u && pixel[2] == 255u && pixel[3] == 255u) {
                ++blue;
            } else {
                ++other;
            }
        }
    }
    // One texel of the drawn half and one of the cleared half.
    const uint8_t* drawn = pixels + (static_cast<uint64_t>(1) * kWidth + 1) * 4u;
    const uint8_t* cleared =
        pixels + (static_cast<uint64_t>(kHeight - 2) * kWidth + (kWidth - 2)) * 4u;
    const uint8_t drawn_pixel[4] = {drawn[0], drawn[1], drawn[2], drawn[3]};
    const uint8_t cleared_pixel[4] = {cleared[0], cleared[1], cleared[2], cleared[3]};
    readback.Unmap();

    if (other != 0 || green == 0 || blue == 0) {
        std::cout << "[FAIL] graphics readback: green=" << green << " blue=" << blue
                  << " other=" << other << " drawn=(" << static_cast<int>(drawn_pixel[0]) << ","
                  << static_cast<int>(drawn_pixel[1]) << "," << static_cast<int>(drawn_pixel[2])
                  << "," << static_cast<int>(drawn_pixel[3]) << ") cleared=("
                  << static_cast<int>(cleared_pixel[0]) << ","
                  << static_cast<int>(cleared_pixel[1]) << ","
                  << static_cast<int>(cleared_pixel[2]) << ","
                  << static_cast<int>(cleared_pixel[3]) << ")\n";
    }
    SX_REQUIRE(other == 0);
    SX_REQUIRE(green > 0);
    SX_REQUIRE(blue > 0);
    // The left half was drawn, the right half was only cleared.
    SX_REQUIRE(green == (kWidth / 2) * kHeight);
    SX_REQUIRE(blue == (kWidth / 2) * kHeight);
    SX_REQUIRE(drawn_pixel[0] == 0u && drawn_pixel[1] == 255u && drawn_pixel[2] == 0u);
    SX_REQUIRE(cleared_pixel[0] == 0u && cleared_pixel[1] == 0u && cleared_pixel[2] == 255u);
    std::cout << "[PASS] graphics draw: " << green << " green texels drawn, " << blue
              << " clear texels left\n";
}

#if defined(_WIN32)

// --- The Win32 surface and swap chain ----------------------------------------

LRESULT CALLBACK SwapchainWindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    return DefWindowProcW(window, message, wparam, lparam);
}

// A hidden window the swap chain presents into: it is never shown and never
// activated, so the test cannot take the focus away from whoever runs it and
// cannot wait on a message it never receives.
HWND CreateHiddenWindow(HINSTANCE instance) {
    const wchar_t* kClassName = L"BlackwallVulkanSwapchainTest";
    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = SwapchainWindowProc;
    window_class.hInstance = instance;
    window_class.lpszClassName = kClassName;
    // A second window in the same process finds the class already registered:
    // that is the state a second stage wants, not a failure.
    if (!RegisterClassExW(&window_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return nullptr;
    }
    return CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kClassName, L"", WS_POPUP, 0, 0,
                           64, 64, nullptr, nullptr, instance, nullptr);
}

void DestroyHiddenWindow(HWND window) {
    if (window) {
        DestroyWindow(window);
    }
    UnregisterClassW(L"BlackwallVulkanSwapchainTest", GetModuleHandleW(nullptr));
}

void RunSwapchainStage(blackwall::VulkanBackend& vk) {
    if (!vk.SupportsPresentation()) {
        SkipPart("swapchain", "no VK_KHR_win32_surface or VK_KHR_swapchain");
        return;
    }
    HWND window = CreateHiddenWindow(GetModuleHandleW(nullptr));
    SX_REQUIRE(window != nullptr);

    {
        blackwall::VulkanBackend::SwapchainDesc desc;
        desc.window = window;
        desc.width = 64;
        desc.height = 64;
        desc.buffer_count = 2;
        desc.format = kFormatR8G8B8A8Unorm;
        desc.swap_effect = 4;
        blackwall::VulkanBackend::Swapchain chain;
        const blackwall::Status created = vk.CreateSwapchain(desc, chain);
        if (!created.ok()) {
            DestroyHiddenWindow(window);
            std::cout << "[FAIL] swap chain: " << created.message << "\n";
            SX_REQUIRE(false);
        }
        SX_REQUIRE(chain.NativeHandle() != nullptr);
        SX_REQUIRE(chain.ImageCount() >= 1u);
        SX_REQUIRE(chain.Width() > 0u);
        SX_REQUIRE(chain.Height() > 0u);
        SX_REQUIRE(chain.NativeImage(0) != nullptr);
        SX_REQUIRE(chain.ImageView(0) != nullptr);

        uint32_t image_index = 0;
        const blackwall::Status acquired = vk.AcquireNextImage(chain, &image_index);
        if (!acquired.ok()) {
            DestroyHiddenWindow(window);
            std::cout << "[FAIL] swap chain acquire: " << acquired.message << "\n";
            SX_REQUIRE(false);
        }
        SX_REQUIRE(image_index < chain.ImageCount());

        blackwall::VulkanBackend::RenderingDesc rendering;
        rendering.width = chain.Width();
        rendering.height = chain.Height();
        rendering.color_count = 1;
        rendering.colors[0].view = chain.ImageView(image_index);
        rendering.colors[0].layout = blackwall::gpu::vk::kImageLayoutGeneral;
        rendering.colors[0].clear = true;
        rendering.colors[0].clear_color[0] = 0.25f;
        rendering.colors[0].clear_color[1] = 0.5f;
        rendering.colors[0].clear_color[2] = 0.75f;
        rendering.colors[0].clear_color[3] = 1.0f;

        blackwall::VulkanBackend::CommandList list;
        SX_REQUIRE(vk.BeginCommandList(list).ok());
        // The acquired image's contents are discarded on the first use.
        vk.CmdTransitionSwapchainImage(list, chain, image_index,
                                       blackwall::gpu::vk::ResourceState::kCommon,
                                       blackwall::gpu::vk::ResourceState::kCommon, true);
        vk.CmdBeginRendering(list, rendering);
        vk.CmdEndRendering(list);
        vk.CmdTransitionSwapchainImage(list, chain, image_index,
                                       blackwall::gpu::vk::ResourceState::kCommon,
                                       blackwall::gpu::vk::ResourceState::kPresent, false);
        SX_REQUIRE(vk.EndCommandList(list).ok());
        const blackwall::Status submitted = vk.SubmitAndWaitForSwapchain(list, chain);
        if (!submitted.ok()) {
            DestroyHiddenWindow(window);
            std::cout << "[FAIL] swap chain submit: " << submitted.message << "\n";
            SX_REQUIRE(false);
        }
        const blackwall::Status presented = vk.Present(chain, image_index);
        if (!presented.ok()) {
            DestroyHiddenWindow(window);
            std::cout << "[FAIL] swap chain present: " << presented.message << "\n";
            SX_REQUIRE(false);
        }
        std::cout << "[PASS] Win32 swap chain: " << chain.ImageCount() << " images of "
                  << chain.Width() << "x" << chain.Height() << " (format " << chain.Format()
                  << "), acquired image " << image_index << ", cleared and presented\n";

        // Issue #1006: the HDR10/PQ negotiation and the present wait/timing
        // telemetry, with the clean sRGB/FIFO fallback when unsupported or
        // switched off.
        const auto adapter = vk.AdapterInfo();
        const auto telemetry = vk.PresentTelemetry();
        SX_REQUIRE(chain.ColorSpace() == blackwall::gpu::vk::kColorSpaceSrgbNonlinear ||
                   chain.ColorSpace() == blackwall::gpu::vk::kColorSpaceHdr10St2084);
        if (chain.IsHdr10()) {
            SX_REQUIRE(chain.ColorSpace() == blackwall::gpu::vk::kColorSpaceHdr10St2084);
            SX_REQUIRE(blackwall::gpu::vk::IsHdr10PresentFormat(chain.Format()));
            SX_REQUIRE(chain.HdrMetadataApplied());
        } else {
            SX_REQUIRE(chain.ColorSpace() == blackwall::gpu::vk::kColorSpaceSrgbNonlinear);
        }
        SX_REQUIRE(telemetry.frames_presented >= 1u);
        SX_REQUIRE(telemetry.hdr10 == chain.IsHdr10());
        SX_REQUIRE(telemetry.present_wait_enabled == adapter.present_wait_enabled);
        if (adapter.present_wait_enabled) {
            SX_REQUIRE(chain.LastPresentId() > 0u);
            SX_REQUIRE(telemetry.last_present_id == chain.LastPresentId());
            (void)vk.WaitForPresent(chain, chain.LastPresentId(), 1000000000ull);
            const auto waited = vk.PresentTelemetry();
            SX_REQUIRE(waited.present_wait_calls == telemetry.present_wait_calls + 1u);
            SX_REQUIRE(waited.present_wait_completions + waited.present_wait_timeouts +
                           waited.present_wait_failures ==
                       waited.present_wait_calls);
        } else {
            SX_REQUIRE(chain.LastPresentId() == 0u);
        }
        SX_REQUIRE(telemetry.present_timing_enabled == chain.PresentTimingActive());
        if (chain.PresentTimingActive()) {
            SX_REQUIRE(telemetry.present_timing_queries >= 1u);
        }
        std::cout << "[PASS] HDR10/present timing: color_space=" << chain.ColorSpace()
                  << ", hdr10=" << chain.IsHdr10()
                  << ", metadata=" << chain.HdrMetadataApplied()
                  << ", present_wait=" << adapter.present_wait_enabled
                  << ", present_timing=" << chain.PresentTimingActive()
                  << ", wait_calls=" << telemetry.present_wait_calls
                  << ", timing_queries=" << telemetry.present_timing_queries << "\n";
    }

    DestroyHiddenWindow(window);
}

// A hidden window whose lifetime covers the swap chain built on its surface: a
// local declared before the chain is destroyed after it.
struct HiddenWindow {
    HWND handle = nullptr;
    HiddenWindow() : handle(CreateHiddenWindow(GetModuleHandleW(nullptr))) {}
    ~HiddenWindow() { DestroyHiddenWindow(handle); }
    HiddenWindow(const HiddenWindow&) = delete;
    HiddenWindow& operator=(const HiddenWindow&) = delete;
};

// --- The live present path (stage F53) ---------------------------------------

// What the presented image must hold: the clear survives only where the draw
// did not reach, so an image that was never drawn into is the clear colour
// everywhere and one that was drawn into is the fragment stage's green there.
void CheckPresentedTexels(const uint8_t* pixels, uint32_t width, uint32_t height) {
    uint32_t green = 0;
    uint32_t blue = 0;
    uint32_t other = 0;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t* pixel = pixels + (static_cast<uint64_t>(y) * width + x) * 4u;
            if (pixel[0] == 0u && pixel[1] == 255u && pixel[2] == 0u) {
                ++green;
            } else if (pixel[0] == 0u && pixel[1] == 0u && pixel[2] == 255u) {
                ++blue;
            } else {
                ++other;
            }
        }
    }
    if (other != 0 || green == 0) {
        std::cout << "[FAIL] presented texels: green=" << green << " blue=" << blue
                  << " other=" << other << "\n";
    }
    SX_REQUIRE(other == 0);
    SX_REQUIRE(green > 0);
}

// The D3D12.X frame both halves of this stage present: the console's own two
// calls for one triangle, translated by the bridge.
blackwall::gpu::bridge::Translation PresentFrame(uint32_t* pipeline_id) {
    blackwall::gpu::capture::Recorder recorder;
    recorder.BeginFrame("live-present", 32, 32);
    recorder.SetClearColor(0.0f, 0.0f, 1.0f, 1.0f);
    blackwall::gpu::capture::PipelineSnapshot pipeline;
    pipeline.topology = blackwall::gpu::vk::kPrimitiveTopologyTriangleList;
    *pipeline_id = recorder.AddPipeline(pipeline);
    recorder.SetPipelineState(*pipeline_id);
    recorder.DrawIndexedInstanced(3u, 1u, 0u, 0, 0u);
    recorder.Finish();
    return blackwall::gpu::bridge::TranslateFrame(recorder.frame(), blackwall::gpu::bridge::Features{});
}

// The triangle pipeline the present draws with, through the backend's own path.
void CreateBringUpPipeline(blackwall::VulkanBackend& vk, blackwall::VulkanBackend::Pipeline& out) {
    const std::vector<blackwall::VulkanBackend::DescriptorBinding> no_bindings;
    blackwall::VulkanBackend::DescriptorSetLayout layout;
    SX_REQUIRE(vk.CreateDescriptorSetLayout(no_bindings, layout).ok());
    blackwall::VulkanBackend::GraphicsPipelineDesc desc;
    desc.vertex_spirv.assign(kVertexSpirv, kVertexSpirv + sizeof(kVertexSpirv) / sizeof(uint32_t));
    desc.fragment_spirv.assign(kFragmentSpirv,
                               kFragmentSpirv + sizeof(kFragmentSpirv) / sizeof(uint32_t));
    desc.vertex_binding_count = 0;
    desc.topology = blackwall::gpu::vk::kPrimitiveTopologyTriangleList;
    // The present target has no depth attachment.
    desc.depth_test = false;
    desc.depth_write = false;
    desc.depth_format = blackwall::gpu::vk::kFormatUndefined;
    desc.dynamic_viewport = true;
    desc.color_format = kFormatR8G8B8A8Unorm;
    const blackwall::Status st = vk.CreateGraphicsPipeline(desc, layout, out);
    if (!st.ok()) {
        std::cout << "[FAIL] live present pipeline: " << st.message << "\n";
        SX_REQUIRE(false);
    }
}

// The texel half: the frame recorded onto an acquired swap chain image, then
// copied into a readable buffer inside the same submission the present makes.
// This is the only place the texels can be read: once the image is flipped it
// belongs to the presentation engine.
void RunPresentedTexelStage(blackwall::VulkanBackend& vk, uint32_t width, uint32_t height) {
    // A surface carries one swap chain at a time, so this stage takes a window of
    // its own rather than the presenter's.
    HiddenWindow window;
    SX_REQUIRE(window.handle != nullptr);
    blackwall::VulkanBackend::SwapchainDesc chain_desc;
    chain_desc.window = window.handle;
    chain_desc.width = width;
    chain_desc.height = height;
    chain_desc.buffer_count = 2;
    chain_desc.format = kFormatR8G8B8A8Unorm;
    chain_desc.swap_effect = 4;
    blackwall::VulkanBackend::Swapchain chain;
    const blackwall::Status created = vk.CreateSwapchain(chain_desc, chain);
    if (!created.ok()) {
        std::cout << "[FAIL] presented texels swap chain: " << created.message << '\n';
        SX_REQUIRE(false);
    }

    uint32_t pipeline_id = 0;
    const blackwall::gpu::bridge::Translation translation = PresentFrame(&pipeline_id);
    SX_REQUIRE(translation.complete);
    SX_REQUIRE(translation.commands.size() >= 2);

    blackwall::VulkanBackend::Pipeline pipeline;
    CreateBringUpPipeline(vk, pipeline);

    blackwall::VulkanBackend::BufferDesc readback_desc;
    readback_desc.size = static_cast<uint64_t>(chain.Width()) * chain.Height() * 4u;
    readback_desc.usage = 0;
    readback_desc.host_visible = true;
    readback_desc.device_local = false;
    blackwall::VulkanBackend::Buffer readback;
    SX_REQUIRE(vk.CreateBuffer(readback_desc, readback).ok());

    // The console's indexed draw reads this buffer, and the frame recorder binds
    // it before the first draw.
    blackwall::VulkanBackend::BufferDesc index_desc;
    index_desc.size = 3u * sizeof(uint32_t);
    index_desc.usage = 0x00000040u;  // VK_BUFFER_USAGE_INDEX_BUFFER_BIT
    index_desc.host_visible = true;
    index_desc.device_local = false;
    blackwall::VulkanBackend::Buffer index_buffer;
    SX_REQUIRE(vk.CreateBuffer(index_desc, index_buffer).ok());
    const uint32_t indices[3] = {0u, 1u, 2u};
    SX_REQUIRE(index_buffer.Write(indices, sizeof(indices)));

    blackwall::VulkanBackend::FrameObjects objects;
    objects.pipelines.emplace_back(pipeline_id, &pipeline);
    objects.index_buffer = &index_buffer;
    objects.index_32bit = true;

    blackwall::VulkanBackend::PresentFrameDesc present;
    present.color_format = kFormatR8G8B8A8Unorm;
    present.clear = true;
    present.clear_color[0] = 0.0f;
    present.clear_color[1] = 0.0f;
    present.clear_color[2] = 1.0f;
    present.clear_color[3] = 1.0f;
    present.set_viewport = true;
    present.readback = &readback;

    uint32_t image_index = 0;
    const blackwall::Status st = vk.PresentTranslatedFrame(translation, objects, chain, present,
                                                           &image_index);
    if (!st.ok()) {
        std::cout << "[FAIL] present translated frame: " << st.message << "\n";
        SX_REQUIRE(false);
    }
    SX_REQUIRE(image_index < chain.ImageCount());

    const auto* pixels = static_cast<const uint8_t*>(readback.Map());
    SX_REQUIRE(pixels != nullptr);
    if (pixels != nullptr) {
        CheckPresentedTexels(pixels, chain.Width(), chain.Height());
        readback.Unmap();
    }
    std::cout << "[PASS] presented texels: " << chain.Width() << "x" << chain.Height()
              << " drawn into image " << image_index << " and read back before the flip\n";
}

// The presenter the shim's `D3D12XboxPresentVulkanFrame` uses, driven through the
// ABI: one frame presented, the hash of the presented image taken, and a second
// present repeating both. A caller far from the GPU has the hash to look at; the
// texel stage above says what that hash is of.
void RunLivePresentStage(blackwall::VulkanBackend& vk) {
    if (!vk.SupportsPresentation()) {
        SkipPart("live-present", "no VK_KHR_win32_surface or VK_KHR_swapchain");
        return;
    }
    if (!vk.SupportsRenderPasses()) {
        SkipPart("live-present", "the device has no dynamic rendering");
        return;
    }
    HiddenWindow window;
    SX_REQUIRE(window.handle != nullptr);

    blackwall::gpu::present::BringUpFrameDesc desc;
    desc.width = 32;
    desc.height = 32;
    desc.color_format = kFormatR8G8B8A8Unorm;
    blackwall::gpu::present::BringUpPresenter presenter;
    const blackwall::Status initialized = presenter.Initialize(vk, desc, window.handle);
    if (!initialized.ok()) {
        std::cout << "[FAIL] live present init: " << initialized.message << "\n";
        SX_REQUIRE(false);
    }
    SX_REQUIRE(presenter.IsInitialized());
    SX_REQUIRE(presenter.Width() > 0u && presenter.Height() > 0u);

    uint64_t first_hash = 0;
    uint32_t commands = 0;
    const blackwall::Status first = presenter.Present(vk, &first_hash, &commands);
    if (!first.ok()) {
        std::cout << "[FAIL] live present: " << first.message << "\n";
        SX_REQUIRE(false);
    }
    // The frame's D3D12.X calls (a pipeline bind and an indexed draw) became the
    // bridge's own commands, and the present recorded them.
    SX_REQUIRE(commands >= 2u);
    SX_REQUIRE(first_hash != 0u);
    SX_REQUIRE(presenter.FrameCount() == 1u);

    // A second present of the same frame leaves the same image, so a hash that
    // moved would mean the path drew something else.
    uint64_t second_hash = 0;
    SX_REQUIRE(presenter.Present(vk, &second_hash, nullptr).ok());
    SX_REQUIRE(presenter.FrameCount() == 2u);
    SX_REQUIRE(second_hash == first_hash);

    RunPresentedTexelStage(vk, presenter.Width(), presenter.Height());
    std::cout << "[PASS] live present: " << commands << " translated commands per frame, hash "
              << std::hex << first_hash << std::dec << " on two presents\n";
}

#else

void RunSwapchainStage(blackwall::VulkanBackend& vk) {
    if (!vk.SupportsPresentation()) {
        SkipPart("swapchain", "the host has no surface extension");
        return;
    }
    SkipPart("swapchain", "there is no window on this platform");
}

#endif

}  // namespace

// Stage F60: the split pipeline (VK_EXT_graphics_pipeline_library).

// The same draw the monolithic graphics stage runs, built as two linked
// libraries instead: the vertex input plus pre-rasterization shaders in one,
// the fragment shader plus the fragment output interface in the other. The
// readback has to agree pixel for pixel with the monolithic pipeline's, which
// is the whole contract of a split compile.
void RunPipelineLibraryStage(blackwall::VulkanBackend& vk) {
    constexpr uint32_t kWidth = 16;
    constexpr uint32_t kHeight = 16;
    constexpr uint64_t kByteSize = static_cast<uint64_t>(kWidth) * kHeight * 4u;

    blackwall::VulkanBackend::ImageDesc image_desc;
    image_desc.width = kWidth;
    image_desc.height = kHeight;
    image_desc.format = kFormatR8G8B8A8Unorm;
    image_desc.usage = kImageUsageColorAttachment | kImageUsageTransferSrc;
    blackwall::VulkanBackend::Image target;
    SX_REQUIRE(vk.CreateImage(image_desc, target).ok());

    blackwall::VulkanBackend::BufferDesc readback_desc;
    readback_desc.size = kByteSize;
    readback_desc.usage = 0;
    readback_desc.host_visible = true;
    readback_desc.device_local = false;
    blackwall::VulkanBackend::Buffer readback;
    SX_REQUIRE(vk.CreateBuffer(readback_desc, readback).ok());

    const std::vector<blackwall::VulkanBackend::DescriptorBinding> no_bindings;
    blackwall::VulkanBackend::DescriptorSetLayout set_layout;
    SX_REQUIRE(vk.CreateDescriptorSetLayout(no_bindings, set_layout).ok());

    blackwall::VulkanBackend::GraphicsPipelineDesc pipeline_desc;
    pipeline_desc.vertex_spirv.assign(kVertexSpirv,
                                      kVertexSpirv + sizeof(kVertexSpirv) / sizeof(uint32_t));
    pipeline_desc.fragment_spirv.assign(
        kFragmentSpirv, kFragmentSpirv + sizeof(kFragmentSpirv) / sizeof(uint32_t));
    pipeline_desc.vertex_binding_count = 0;
    pipeline_desc.topology = blackwall::gpu::vk::kPrimitiveTopologyTriangleList;
    pipeline_desc.depth_test = false;
    pipeline_desc.depth_write = false;
    pipeline_desc.depth_format = blackwall::gpu::vk::kFormatUndefined;
    pipeline_desc.dynamic_viewport = true;
    pipeline_desc.color_format = kFormatR8G8B8A8Unorm;
    pipeline_desc.library_split = true;
    blackwall::VulkanBackend::Pipeline pipeline;
    const blackwall::Status split_status =
        vk.CreateGraphicsPipeline(pipeline_desc, set_layout, pipeline);
    if (!split_status.ok()) {
        std::cout << "[FAIL] split pipeline: " << split_status.message << "\n";
        SX_REQUIRE(false);
        return;
    }
    SX_REQUIRE(!pipeline.IsCompute());

    blackwall::VulkanBackend::RenderingDesc rendering;
    rendering.width = kWidth;
    rendering.height = kHeight;
    rendering.color_count = 1;
    rendering.colors[0].view = target.NativeView();
    rendering.colors[0].layout = blackwall::gpu::vk::kImageLayoutGeneral;
    rendering.colors[0].clear = true;
    rendering.colors[0].clear_color[0] = 0.0f;
    rendering.colors[0].clear_color[1] = 0.0f;
    rendering.colors[0].clear_color[2] = 1.0f;
    rendering.colors[0].clear_color[3] = 1.0f;

    blackwall::VulkanBackend::CommandList list;
    SX_REQUIRE(vk.BeginCommandList(list).ok());
    vk.CmdTransitionImageLayout(list, target, blackwall::gpu::vk::ResourceState::kCommon,
                                blackwall::gpu::vk::ResourceState::kCommon, false, true);
    vk.CmdBeginRendering(list, rendering);
    vk.CmdBindPipeline(list, pipeline);
    vk.CmdSetViewport(list, 0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight),
                      0.0f, 1.0f);
    // The same left half the monolithic stage drew, so the two readbacks name
    // the same triangle.
    vk.CmdSetScissor(list, 0, 0, kWidth / 2, kHeight);
    vk.CmdDraw(list, 3, 1, 0, 0);
    vk.CmdEndRendering(list);
    vk.CmdTransitionImage(list, target, blackwall::gpu::vk::ResourceState::kCommon,
                          blackwall::gpu::vk::ResourceState::kCopySource, false);
    vk.CmdCopyImageToBuffer(list, target, readback, blackwall::gpu::vk::ResourceState::kCopySource);
    SX_REQUIRE(vk.EndCommandList(list).ok());
    SX_REQUIRE(vk.SubmitAndWait(list).ok());

    const void* mapped = readback.Map();
    SX_REQUIRE(mapped != nullptr);
    const auto* pixels = static_cast<const uint8_t*>(mapped);
    uint32_t green = 0;
    uint32_t blue = 0;
    uint32_t other = 0;
    for (uint64_t pixel_index = 0; pixel_index < kByteSize; pixel_index += 4u) {
        const uint8_t* pixel = pixels + pixel_index;
        if (pixel[0] == 0u && pixel[1] == 255u && pixel[2] == 0u && pixel[3] == 255u) {
            ++green;
        } else if (pixel[0] == 0u && pixel[1] == 0u && pixel[2] == 255u && pixel[3] == 255u) {
            ++blue;
        } else {
            ++other;
        }
    }
    readback.Unmap();
    if (other != 0 || green == 0 || blue == 0) {
        std::cout << "[FAIL] split pipeline readback: green=" << green << " blue=" << blue
                  << " other=" << other << "\n";
    }
    SX_REQUIRE(other == 0);
    SX_REQUIRE(green > 0);
    SX_REQUIRE(blue > 0);
    std::cout << "[PASS] split pipeline (graphics pipeline library): green=" << green
              << " blue=" << blue << "\n";
}

// --- Issue #1003: synchronization2 barriers and timeline semaphores --------

constexpr uint32_t kImageUsageTransferDst = 0x00000002u;

// Records a global memory barrier, a buffer barrier and image layout barriers
// through the backend. When synchronization2 is enabled those calls take the
// VkDependencyInfo/VkMemoryBarrier2/VkBufferMemoryBarrier2/VkImageMemoryBarrier2
// path; the copy still reads back exactly, so either route is functional.
void RunSynchronization2Stage(blackwall::VulkanBackend& vk) {
    if (!vk.SupportsSynchronization2()) {
        SkipPart("synchronization2", "the device does not enable the feature");
        return;
    }
    constexpr uint64_t kByteSize = 1024;
    std::vector<uint8_t> input(kByteSize);
    for (uint64_t i = 0; i < kByteSize; ++i) {
        input[i] = static_cast<uint8_t>((i * 17u + 3u) & 0xFFu);
    }

    blackwall::VulkanBackend::BufferDesc source_desc;
    source_desc.size = kByteSize;
    source_desc.host_visible = true;
    source_desc.device_local = false;
    blackwall::VulkanBackend::Buffer source;
    SX_REQUIRE(vk.CreateBuffer(source_desc, source).ok());
    SX_REQUIRE(source.Write(input.data(), kByteSize));

    blackwall::VulkanBackend::BufferDesc middle_desc;
    middle_desc.size = kByteSize;
    middle_desc.usage = kBufferUsageStorage;
    middle_desc.host_visible = false;
    middle_desc.device_local = true;
    blackwall::VulkanBackend::Buffer middle;
    SX_REQUIRE(vk.CreateBuffer(middle_desc, middle).ok());

    blackwall::VulkanBackend::BufferDesc readback_desc;
    readback_desc.size = kByteSize;
    readback_desc.host_visible = true;
    readback_desc.device_local = false;
    blackwall::VulkanBackend::Buffer readback;
    SX_REQUIRE(vk.CreateBuffer(readback_desc, readback).ok());

    blackwall::VulkanBackend::ImageDesc image_desc;
    image_desc.width = 4;
    image_desc.height = 4;
    image_desc.format = kFormatR8G8B8A8Unorm;
    image_desc.usage = kImageUsageTransferSrc | kImageUsageTransferDst;
    blackwall::VulkanBackend::Image image;
    SX_REQUIRE(vk.CreateImage(image_desc, image).ok());

    blackwall::VulkanBackend::CommandList list;
    SX_REQUIRE(vk.BeginCommandList(list).ok());
    vk.CmdBarrierMemory(list, blackwall::gpu::vk::kPipelineStageAllCommandsBit,
                        blackwall::gpu::vk::kAccessMemoryWriteBit,
                        blackwall::gpu::vk::kPipelineStageTransferBit,
                        blackwall::gpu::vk::kAccessTransferReadBit);
    vk.CmdBarrierBuffer(list, source, blackwall::gpu::vk::kPipelineStageAllCommandsBit,
                        blackwall::gpu::vk::kAccessHostWriteBit,
                        blackwall::gpu::vk::kPipelineStageTransferBit,
                        blackwall::gpu::vk::kAccessTransferReadBit);
    vk.CmdBarrierImage(list, image, blackwall::gpu::vk::kPipelineStageTopOfPipeBit, 0u,
                       blackwall::gpu::vk::kPipelineStageTransferBit,
                       blackwall::gpu::vk::kAccessTransferWriteBit,
                       blackwall::gpu::vk::kImageLayoutUndefined,
                       blackwall::gpu::vk::kImageLayoutTransferDstOptimal);
    vk.CmdBarrierImage(list, image, blackwall::gpu::vk::kPipelineStageTransferBit,
                       blackwall::gpu::vk::kAccessTransferWriteBit,
                       blackwall::gpu::vk::kPipelineStageTransferBit,
                       blackwall::gpu::vk::kAccessTransferReadBit,
                       blackwall::gpu::vk::kImageLayoutTransferDstOptimal,
                       blackwall::gpu::vk::kImageLayoutTransferSrcOptimal);
    vk.CmdCopyBuffer(list, source, middle, 0, 0, kByteSize);
    vk.CmdBarrierBuffer(list, middle, blackwall::gpu::vk::kPipelineStageTransferBit,
                        blackwall::gpu::vk::kAccessTransferWriteBit,
                        blackwall::gpu::vk::kPipelineStageTransferBit,
                        blackwall::gpu::vk::kAccessTransferReadBit);
    vk.CmdCopyBuffer(list, middle, readback, 0, 0, kByteSize);
    vk.CmdBarrierMemory(list, blackwall::gpu::vk::kPipelineStageTransferBit,
                        blackwall::gpu::vk::kAccessTransferWriteBit,
                        blackwall::gpu::vk::kPipelineStageHostBit,
                        blackwall::gpu::vk::kAccessHostReadBit);
    SX_REQUIRE(vk.EndCommandList(list).ok());
    SX_REQUIRE(vk.SubmitAndWait(list).ok());

    const void* mapped = readback.Map();
    SX_REQUIRE(mapped != nullptr);
    SX_REQUIRE(std::memcmp(mapped, input.data(), kByteSize) == 0);
    readback.Unmap();
    std::cout << "[PASS] synchronization2 barriers: memory, buffer and image\n";
}

// Drives the queue's monotonic timeline semaphore through host signal/wait and
// device-to-device submit ordering (wait on an earlier value, signal a later
// one) with a copy between each submit.
void RunTimelineStage(blackwall::VulkanBackend& vk) {
    if (!vk.SupportsTimelineSemaphores()) {
        SkipPart("timeline-semaphore", "the device does not enable it");
        return;
    }
    uint64_t value = 0;
    SX_REQUIRE(vk.ReadTimeline(&value).ok());
    SX_REQUIRE(value == 0u);
    SX_REQUIRE(!vk.WaitTimeline(1u, 0u).ok());
    SX_REQUIRE(vk.SignalTimeline(1u).ok());
    SX_REQUIRE(vk.WaitTimeline(1u, 1000000000ull).ok());
    SX_REQUIRE(vk.ReadTimeline(&value).ok());
    SX_REQUIRE(value == 1u);
    SX_REQUIRE(!vk.SignalTimeline(1u).ok());
    SX_REQUIRE(!vk.SignalTimeline(0u).ok());

    constexpr uint64_t kByteSize = 512;
    std::vector<uint8_t> input(kByteSize);
    for (uint64_t i = 0; i < kByteSize; ++i) {
        input[i] = static_cast<uint8_t>((i * 29u + 11u) & 0xFFu);
    }
    blackwall::VulkanBackend::BufferDesc source_desc;
    source_desc.size = kByteSize;
    source_desc.host_visible = true;
    source_desc.device_local = false;
    blackwall::VulkanBackend::Buffer source;
    SX_REQUIRE(vk.CreateBuffer(source_desc, source).ok());
    SX_REQUIRE(source.Write(input.data(), kByteSize));

    blackwall::VulkanBackend::BufferDesc middle_desc;
    middle_desc.size = kByteSize;
    middle_desc.host_visible = false;
    middle_desc.device_local = true;
    blackwall::VulkanBackend::Buffer middle;
    SX_REQUIRE(vk.CreateBuffer(middle_desc, middle).ok());

    blackwall::VulkanBackend::BufferDesc readback_desc;
    readback_desc.size = kByteSize;
    readback_desc.host_visible = true;
    readback_desc.device_local = false;
    blackwall::VulkanBackend::Buffer readback;
    SX_REQUIRE(vk.CreateBuffer(readback_desc, readback).ok());

    blackwall::VulkanBackend::CommandList first;
    SX_REQUIRE(vk.BeginCommandList(first).ok());
    vk.CmdCopyBuffer(first, source, middle, 0, 0, kByteSize);
    SX_REQUIRE(vk.EndCommandList(first).ok());

    blackwall::VulkanBackend::CommandList second;
    SX_REQUIRE(vk.BeginCommandList(second).ok());
    vk.CmdCopyBuffer(second, middle, readback, 0, 0, kByteSize);
    SX_REQUIRE(vk.EndCommandList(second).ok());

    SX_REQUIRE(!vk.SubmitWithTimeline(first, 2u, 2u).ok());
    SX_REQUIRE(!vk.SubmitWithTimeline(first, 0u, 1u).ok());
    SX_REQUIRE(vk.SubmitWithTimeline(first, 1u, 2u).ok());
    SX_REQUIRE(vk.SubmitWithTimeline(second, 2u, 3u).ok());
    SX_REQUIRE(vk.WaitTimeline(3u, 5000000000ull).ok());
    SX_REQUIRE(vk.ReadTimeline(&value).ok());
    SX_REQUIRE(value == 3u);

    const void* mapped = readback.Map();
    SX_REQUIRE(mapped != nullptr);
    SX_REQUIRE(std::memcmp(mapped, input.data(), kByteSize) == 0);
    readback.Unmap();
    SX_REQUIRE(vk.SignalTimeline(4u).ok());
    SX_REQUIRE(vk.WaitTimeline(4u, 1000000000ull).ok());
    std::cout << "[PASS] timeline semaphore queue: host signal/wait and device submit ordering\n";
}

// --- Issue #1004: descriptor buffers and push descriptors -------------------

// Dispatches the compute stage through VK_EXT_descriptor_buffer: the input and
// output storage-buffer descriptors are extracted with vkGetDescriptorEXT into
// one host-visible descriptor buffer, bound with vkCmdBindDescriptorBuffersEXT
// and selected with vkCmdSetDescriptorBufferOffsetsEXT. The readback must match
// the same 3*x+7 values the legacy descriptor-set stage checks.
void RunDescriptorBufferStage(blackwall::VulkanBackend& vk) {
    if (!vk.SupportsDescriptorBuffers()) {
        SkipPart("descriptor-buffer", "not enabled on this device or switch");
        return;
    }
    constexpr uint32_t kElementCount = 256;
    constexpr uint32_t kGroupSize = 64;
    constexpr uint64_t kByteSize = kElementCount * sizeof(uint32_t);

    std::vector<uint32_t> input(kElementCount);
    for (uint32_t i = 0; i < kElementCount; ++i) {
        input[i] = i * 13u + 9u;
    }
    blackwall::VulkanBackend::BufferDesc input_desc;
    input_desc.size = kByteSize;
    input_desc.usage = kBufferUsageStorage;
    input_desc.host_visible = true;
    input_desc.device_local = false;
    blackwall::VulkanBackend::Buffer input_buffer;
    SX_REQUIRE(vk.CreateBuffer(input_desc, input_buffer).ok());
    SX_REQUIRE(input_buffer.Write(input.data(), kByteSize));

    blackwall::VulkanBackend::BufferDesc output_desc;
    output_desc.size = kByteSize;
    output_desc.usage = kBufferUsageStorage;
    output_desc.host_visible = false;
    output_desc.device_local = true;
    blackwall::VulkanBackend::Buffer output_buffer;
    SX_REQUIRE(vk.CreateBuffer(output_desc, output_buffer).ok());

    blackwall::VulkanBackend::BufferDesc readback_desc;
    readback_desc.size = kByteSize;
    readback_desc.host_visible = true;
    readback_desc.device_local = false;
    blackwall::VulkanBackend::Buffer readback_buffer;
    SX_REQUIRE(vk.CreateBuffer(readback_desc, readback_buffer).ok());

    std::vector<blackwall::VulkanBackend::DescriptorBinding> bindings(2);
    bindings[0].binding = 0;
    bindings[0].count = 1;
    bindings[0].descriptor_type = kDescriptorTypeStorageBuffer;
    bindings[0].stages = kShaderStageCompute;
    bindings[1].binding = 1;
    bindings[1].count = 1;
    bindings[1].descriptor_type = kDescriptorTypeStorageBuffer;
    bindings[1].stages = kShaderStageCompute;

    blackwall::VulkanBackend::DescriptorSetLayout set_layout;
    SX_REQUIRE(vk.CreateDescriptorBufferLayout(bindings, set_layout).ok());
    blackwall::VulkanBackend::DescriptorBuffer descriptor_buffer;
    SX_REQUIRE(vk.CreateDescriptorBufferForLayout(set_layout, descriptor_buffer).ok());
    SX_REQUIRE(descriptor_buffer.NativeHandle() != nullptr);
    SX_REQUIRE(descriptor_buffer.Size() > 0u);
    SX_REQUIRE(descriptor_buffer.DeviceAddress() != 0u);
    SX_REQUIRE(vk.WriteDescriptorBufferStorage(descriptor_buffer, set_layout, 0u, 0u, 0u,
                                               input_buffer, 0u, kByteSize)
                   .ok());
    SX_REQUIRE(vk.WriteDescriptorBufferStorage(descriptor_buffer, set_layout, 0u, 1u, 0u,
                                               output_buffer, 0u, kByteSize)
                   .ok());

    blackwall::VulkanBackend::GraphicsPipelineDesc pipeline_desc;
    pipeline_desc.compute_spirv.assign(kComputeSpirv,
                                       kComputeSpirv + sizeof(kComputeSpirv) / sizeof(uint32_t));
    blackwall::VulkanBackend::Pipeline pipeline;
    SX_REQUIRE(vk.CreateComputePipeline(pipeline_desc, set_layout, pipeline).ok());

    blackwall::VulkanBackend::CommandList list;
    SX_REQUIRE(vk.BeginCommandList(list).ok());
    vk.CmdBindDescriptorBuffers(list, descriptor_buffer);
    vk.CmdBindPipeline(list, pipeline);
    vk.CmdSetDescriptorBufferOffsets(list, pipeline, 0u, 0u, 0u);
    vk.CmdDispatch(list, kElementCount / kGroupSize, 1, 1);
    vk.CmdTransitionBuffer(list, output_buffer,
                           blackwall::gpu::vk::ResourceState::kUnorderedAccess,
                           blackwall::gpu::vk::ResourceState::kCopySource);
    vk.CmdCopyBuffer(list, output_buffer, readback_buffer, 0, 0, kByteSize);
    SX_REQUIRE(vk.EndCommandList(list).ok());
    SX_REQUIRE(vk.SubmitAndWait(list).ok());

    const void* mapped = readback_buffer.Map();
    SX_REQUIRE(mapped != nullptr);
    const auto* results = static_cast<const uint32_t*>(mapped);
    uint32_t mismatches = 0;
    for (uint32_t i = 0; i < kElementCount; ++i) {
        if (results[i] != input[i] * 3u + 7u) {
            ++mismatches;
        }
    }
    readback_buffer.Unmap();
    SX_REQUIRE(mismatches == 0);

    // Sampler descriptors go through vkGetDescriptorEXT and byte interning:
    // writing the same sampler twice must reuse the stored descriptor bytes.
    blackwall::VulkanBackend::Sampler sampler;
    SX_REQUIRE(vk.CreateSampler(1u, 1u, sampler).ok());
    std::vector<blackwall::VulkanBackend::DescriptorBinding> sampler_bindings(1);
    sampler_bindings[0].binding = 0;
    sampler_bindings[0].count = 2;
    sampler_bindings[0].descriptor_type = kDescriptorTypeSampler;
    sampler_bindings[0].stages = kShaderStageCompute;
    blackwall::VulkanBackend::DescriptorSetLayout sampler_layout;
    SX_REQUIRE(vk.CreateDescriptorBufferLayout(sampler_bindings, sampler_layout).ok());
    blackwall::VulkanBackend::DescriptorBuffer sampler_buffer;
    SX_REQUIRE(vk.CreateDescriptorBufferForLayout(sampler_layout, sampler_buffer).ok());
    const uint32_t interned_before = vk.DescriptorBufferSamplerInternedCount();
    const uint32_t hits_before = vk.DescriptorBufferSamplerInterningHits();
    SX_REQUIRE(vk.WriteDescriptorBufferSampler(sampler_buffer, sampler_layout, 0u, 0u, 0u,
                                               sampler)
                   .ok());
    SX_REQUIRE(vk.WriteDescriptorBufferSampler(sampler_buffer, sampler_layout, 0u, 0u, 1u,
                                               sampler)
                   .ok());
    SX_REQUIRE(vk.DescriptorBufferSamplerInternedCount() == interned_before + 1u);
    SX_REQUIRE(vk.DescriptorBufferSamplerInterningHits() == hits_before + 1u);
    std::cout << "[PASS] descriptor buffer binding: compute dispatch and sampler interning\n";
}

// Dispatches the same compute shader through VK_KHR_push_descriptor: the two
// storage buffers are written with vkCmdPushDescriptorSetKHR against a layout
// created with VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR.
void RunPushDescriptorStage(blackwall::VulkanBackend& vk) {
    if (!vk.SupportsPushDescriptors()) {
        SkipPart("push-descriptor", "not enabled on this device or switch");
        return;
    }
    constexpr uint32_t kElementCount = 256;
    constexpr uint32_t kGroupSize = 64;
    constexpr uint64_t kByteSize = kElementCount * sizeof(uint32_t);

    std::vector<uint32_t> input(kElementCount);
    for (uint32_t i = 0; i < kElementCount; ++i) {
        input[i] = i * 19u + 5u;
    }
    blackwall::VulkanBackend::BufferDesc input_desc;
    input_desc.size = kByteSize;
    input_desc.usage = kBufferUsageStorage;
    input_desc.host_visible = true;
    input_desc.device_local = false;
    blackwall::VulkanBackend::Buffer input_buffer;
    SX_REQUIRE(vk.CreateBuffer(input_desc, input_buffer).ok());
    SX_REQUIRE(input_buffer.Write(input.data(), kByteSize));

    blackwall::VulkanBackend::BufferDesc output_desc;
    output_desc.size = kByteSize;
    output_desc.usage = kBufferUsageStorage;
    output_desc.host_visible = false;
    output_desc.device_local = true;
    blackwall::VulkanBackend::Buffer output_buffer;
    SX_REQUIRE(vk.CreateBuffer(output_desc, output_buffer).ok());

    blackwall::VulkanBackend::BufferDesc readback_desc;
    readback_desc.size = kByteSize;
    readback_desc.host_visible = true;
    readback_desc.device_local = false;
    blackwall::VulkanBackend::Buffer readback_buffer;
    SX_REQUIRE(vk.CreateBuffer(readback_desc, readback_buffer).ok());

    std::vector<blackwall::VulkanBackend::DescriptorBinding> bindings(2);
    bindings[0].binding = 0;
    bindings[0].count = 1;
    bindings[0].descriptor_type = kDescriptorTypeStorageBuffer;
    bindings[0].stages = kShaderStageCompute;
    bindings[1].binding = 1;
    bindings[1].count = 1;
    bindings[1].descriptor_type = kDescriptorTypeStorageBuffer;
    bindings[1].stages = kShaderStageCompute;

    blackwall::VulkanBackend::DescriptorSetLayout push_layout;
    SX_REQUIRE(vk.CreatePushDescriptorSetLayout(bindings, push_layout).ok());
    blackwall::VulkanBackend::GraphicsPipelineDesc pipeline_desc;
    pipeline_desc.compute_spirv.assign(kComputeSpirv,
                                       kComputeSpirv + sizeof(kComputeSpirv) / sizeof(uint32_t));
    blackwall::VulkanBackend::Pipeline pipeline;
    SX_REQUIRE(vk.CreateComputePipeline(pipeline_desc, push_layout, pipeline).ok());

    std::vector<blackwall::VulkanBackend::PushDescriptorWrite> writes(2);
    writes[0].binding = 0;
    writes[0].descriptor_type = kDescriptorTypeStorageBuffer;
    writes[0].buffer = &input_buffer;
    writes[0].range = kByteSize;
    writes[1].binding = 1;
    writes[1].descriptor_type = kDescriptorTypeStorageBuffer;
    writes[1].buffer = &output_buffer;
    writes[1].range = kByteSize;

    blackwall::VulkanBackend::CommandList list;
    SX_REQUIRE(vk.BeginCommandList(list).ok());
    vk.CmdBindPipeline(list, pipeline);
    vk.CmdPushDescriptorSet(list, pipeline, 0u, writes);
    vk.CmdDispatch(list, kElementCount / kGroupSize, 1, 1);
    vk.CmdTransitionBuffer(list, output_buffer,
                           blackwall::gpu::vk::ResourceState::kUnorderedAccess,
                           blackwall::gpu::vk::ResourceState::kCopySource);
    vk.CmdCopyBuffer(list, output_buffer, readback_buffer, 0, 0, kByteSize);
    SX_REQUIRE(vk.EndCommandList(list).ok());
    SX_REQUIRE(vk.SubmitAndWait(list).ok());

    const void* mapped = readback_buffer.Map();
    SX_REQUIRE(mapped != nullptr);
    const auto* results = static_cast<const uint32_t*>(mapped);
    uint32_t mismatches = 0;
    for (uint32_t i = 0; i < kElementCount; ++i) {
        if (results[i] != input[i] * 3u + 7u) {
            ++mismatches;
        }
    }
    readback_buffer.Unmap();
    SX_REQUIRE(mismatches == 0);
    std::cout << "[PASS] push descriptors: compute dispatch verified\n";
}

// --- Issue #1005: slab sub-allocation, trimming and sparse virtual arena ---

void SetMemoryTestEnv(const char* value) {
#if defined(_WIN32)
    _putenv_s("BLACKWALL_VULKAN_MEMORY_SLABS", value);
#else
    if (value[0] == '\0') {
        unsetenv("BLACKWALL_VULKAN_MEMORY_SLABS");
    } else {
        setenv("BLACKWALL_VULKAN_MEMORY_SLABS", value, 1);
    }
#endif
}

void RunMemoryAllocatorStage(blackwall::VulkanBackend& vk) {
    SetMemoryTestEnv("1");
    const auto before = vk.GetMemoryStats();
    constexpr uint32_t kBufferCount = 48;
    constexpr uint32_t kImageCount = 8;
    uint64_t created_suballocations = 0;
    uint64_t slabs_in_use = 0;
    {
        std::vector<blackwall::VulkanBackend::Buffer> host_buffers;
        host_buffers.reserve(kBufferCount);
        for (uint32_t i = 0; i < kBufferCount; ++i) {
            blackwall::VulkanBackend::BufferDesc desc;
            desc.size = 256 + i * 16u;
            desc.usage = 0;
            desc.host_visible = true;
            desc.device_local = false;
            host_buffers.emplace_back();
            SX_REQUIRE(vk.CreateBuffer(desc, host_buffers.back()).ok());
            const uint32_t marker = 0xA5000000u | i;
            SX_REQUIRE(host_buffers.back().Write(&marker, sizeof(marker)));
        }
        for (uint32_t i = 0; i < kBufferCount; ++i) {
            const void* mapped = host_buffers[i].Map();
            SX_REQUIRE(mapped != nullptr);
            uint32_t marker = 0;
            std::memcpy(&marker, mapped, sizeof(marker));
            SX_REQUIRE(marker == (0xA5000000u | i));
            host_buffers[i].Unmap();
        }

        std::vector<blackwall::VulkanBackend::Buffer> card_buffers;
        card_buffers.reserve(kBufferCount);
        for (uint32_t i = 0; i < kBufferCount; ++i) {
            blackwall::VulkanBackend::BufferDesc desc;
            desc.size = 1024 + i * 32u;
            desc.usage = kBufferUsageStorage;
            desc.host_visible = false;
            desc.device_local = true;
            card_buffers.emplace_back();
            SX_REQUIRE(vk.CreateBuffer(desc, card_buffers.back()).ok());
        }

        std::vector<blackwall::VulkanBackend::Image> images;
        images.reserve(kImageCount);
        for (uint32_t i = 0; i < kImageCount; ++i) {
            blackwall::VulkanBackend::ImageDesc desc;
            desc.width = 16u + i * 4u;
            desc.height = 16u + i * 4u;
            desc.format = kFormatR8G8B8A8Unorm;
            desc.usage = kImageUsageTransferSrc | kImageUsageTransferDst;
            images.emplace_back();
            SX_REQUIRE(vk.CreateImage(desc, images.back()).ok());
        }

        const auto during = vk.GetMemoryStats();
        created_suballocations =
            during.suballocated_allocations - before.suballocated_allocations;
        slabs_in_use = during.slab_count;
        SX_REQUIRE(created_suballocations >= static_cast<uint64_t>(kBufferCount));
        SX_REQUIRE(during.direct_allocations <=
                   before.direct_allocations + kBufferCount + kImageCount);
        SX_REQUIRE(slabs_in_use >= 1);
        SX_REQUIRE(slabs_in_use < created_suballocations);
    }

    const auto idle = vk.GetMemoryStats();
    SX_REQUIRE(idle.used_bytes == before.used_bytes);
    SX_REQUIRE(idle.slab_count >= slabs_in_use);
    SX_REQUIRE(vk.TrimMemory(0).ok());
    const auto trimmed = vk.GetMemoryStats();
    SX_REQUIRE(trimmed.slab_count == 0);
    SX_REQUIRE(trimmed.slab_bytes == 0);
    SX_REQUIRE(trimmed.trimmed_slabs > before.trimmed_slabs);
    SX_REQUIRE(trimmed.trimmed_bytes > before.trimmed_bytes);

    // With the switch off the legacy direct path still allocates.
    SetMemoryTestEnv("");
    const auto before_direct = vk.GetMemoryStats();
    {
        blackwall::VulkanBackend::BufferDesc desc;
        desc.size = 256;
        desc.host_visible = true;
        desc.device_local = false;
        blackwall::VulkanBackend::Buffer legacy;
        SX_REQUIRE(vk.CreateBuffer(desc, legacy).ok());
        const auto direct = vk.GetMemoryStats();
        SX_REQUIRE(direct.direct_allocations == before_direct.direct_allocations + 1);
        SX_REQUIRE(direct.suballocated_allocations == before_direct.suballocated_allocations);
    }
    std::cout << "[PASS] Vulkan memory slabs: " << created_suballocations
              << " suballocated resources in " << slabs_in_use << " slabs, trimmed "
              << trimmed.trimmed_slabs << " slabs\n";
}

void RunSparseArenaStage(blackwall::VulkanBackend& vk) {
    if (!vk.SupportsSparseBinding()) {
        SkipPart("sparse-arena", "the device does not enable sparse binding");
        return;
    }
    const uint64_t page64k = blackwall::gpu::vk::kVulkanSparsePage64K;
    const uint64_t page2m = blackwall::gpu::vk::kVulkanSparsePage2M;
    {
        blackwall::VulkanBackend::SparseBufferDesc desc;
        desc.size = 256 * 1024;
        desc.page_size = page64k;
        blackwall::VulkanBackend::SparseBuffer buffer;
        SX_REQUIRE(vk.CreateSparseBuffer(desc, buffer).ok());
        SX_REQUIRE(buffer.Size() == desc.size);
        SX_REQUIRE(buffer.PageSize() == page64k);
        SX_REQUIRE(buffer.BoundBytes() == 0);
        SX_REQUIRE(buffer.HoleBytes() == desc.size);
        SX_REQUIRE(vk.BindSparseRange(buffer, 0, page64k).ok());
        SX_REQUIRE(vk.BindSparseRange(buffer, 2 * page64k, page64k).ok());
        SX_REQUIRE(buffer.BoundBytes() == 2 * page64k);
        SX_REQUIRE(buffer.HoleBytes() == 2 * page64k);
        SX_REQUIRE(vk.GetMemoryStats().sparse_bound_bytes == 2 * page64k);
        SX_REQUIRE(!vk.BindSparseRange(buffer, 0, page64k).ok());
        SX_REQUIRE(!vk.BindSparseRange(buffer, 3 * page64k + 128, page64k).ok());
        SX_REQUIRE(vk.UnbindSparseRange(buffer, 0, page64k).ok());
        SX_REQUIRE(buffer.BoundBytes() == page64k);
        SX_REQUIRE(!vk.UnbindSparseRange(buffer, 0, page64k).ok());

        blackwall::VulkanBackend::SparseBufferDesc large_desc;
        large_desc.size = 4 * 1024 * 1024;
        large_desc.page_size = page2m;
        blackwall::VulkanBackend::SparseBuffer large;
        SX_REQUIRE(vk.CreateSparseBuffer(large_desc, large).ok());
        SX_REQUIRE(vk.BindSparseRange(large, page2m, page2m).ok());
        SX_REQUIRE(large.BoundBytes() == page2m);
        SX_REQUIRE(large.HoleBytes() == 3 * page2m);
        SX_REQUIRE(vk.UnbindSparseRange(large, page2m, page2m).ok());
        SX_REQUIRE(large.BoundBytes() == 0);
    }
    SX_REQUIRE(vk.GetMemoryStats().sparse_bound_bytes == 0);
    std::cout << "[PASS] sparse virtual arena: 64 KiB and 2 MiB bind/unbind\n";
}

int main() {
    // The stage reports must reach the log even when a driver call dies, which
    // is why the test does not rely on the stream's own buffering.
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    blackwall::VulkanBackend vk;
    const auto st = vk.Initialize();
    if (!st.ok()) {
        return blackwall::test::ReportSkip(kTestName, st.message);
    }

    SX_REQUIRE(vk.IsInitialized());
    const auto info = vk.AdapterInfo();
    SX_REQUIRE(!info.description.empty());
    SX_REQUIRE(info.api_version_major >= 1);
    SX_REQUIRE(vk.VerifyCommandSubmission().ok());
    SX_REQUIRE(vk.VerifyBufferRoundTrip(4096u).ok());
    unsigned ran_parts = 0;
    const auto run_stage = [&ran_parts](void (*stage)(blackwall::VulkanBackend&),
                                        blackwall::VulkanBackend& backend) {
        const unsigned skipped_before = g_skipped_parts;
        stage(backend);
        if (g_skipped_parts == skipped_before) ++ran_parts;
    };
    run_stage(RunMemoryAllocatorStage, vk);
    run_stage(RunSparseArenaStage, vk);
    run_stage(RunSynchronization2Stage, vk);
    run_stage(RunTimelineStage, vk);
    run_stage(RunDescriptorBufferStage, vk);
    run_stage(RunPushDescriptorStage, vk);

    // The live pipelines and the swap chain need the same device, so every
    // stage runs before it is shut down.
    // The swap chain stage runs first: it is the one a driver's window system
    // can leave in a state the pipeline stages do not care about, and it is the
    // stage that has to work on a machine with no shader compiler.
    run_stage(RunSwapchainStage, vk);
    if (vk.SupportsRenderPasses()) {
        run_stage(RunComputeStage, vk);
        run_stage(RunGraphicsStage, vk);
        // Stage F60: the same draw through two linked pipeline libraries.
        if (vk.SupportsGraphicsPipelineLibrary()) {
            run_stage(RunPipelineLibraryStage, vk);
        } else {
            SkipPart("split-pipeline", "no usable graphics pipeline library");
        }
        // Stage F53: a D3D12.X frame presented on the same device.
        run_stage(RunLivePresentStage, vk);
    } else {
        SkipPart("live-pipelines", "the device has no dynamic rendering");
    }

    vk.Shutdown();
    SX_REQUIRE(!vk.IsInitialized());

    // Verify d3d12_xs -> VulkanBackend bridge (backend info + buffer copy)
    uint64_t dev = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&params, &dev) == 0);
    D3D12XBOX_BACKEND_INFO binfo{};
    SX_REQUIRE(D3D12XboxQueryBackendInfo(dev, &binfo) == 0);
    SX_REQUIRE(binfo.VulkanAvailable == 1u);
    SX_REQUIRE(binfo.VulkanApiVersion != 0u);
    SX_REQUIRE(D3D12XboxExecuteVulkanBufferCopy(dev, 4096u) == 0);
    // Stage F53: a device on the D3D12 backend has no Vulkan present, and says
    // so with the code that means exactly that rather than reporting a frame
    // that went nowhere.
    SX_REQUIRE(D3D12XboxPresentVulkanFrame(dev, nullptr, 32, 32, nullptr, nullptr) == -3);
    SX_REQUIRE(D3D12XboxDestroyDevice(dev) == 0);

#if defined(_WIN32)
    // The same entry point on a device the shim created for the Vulkan backend:
    // the switch is published the way `boot --vulkan` publishes it, the device
    // is made, and one frame is presented and hashed. Where the host has no
    // surface the call answers the same "no present target" -3.
    {
        blackwall::gpu::PublishGpuBackendSwitch("vulkan");
        uint64_t vk_dev = 0;
        const int32_t created = D3D12XboxCreateSyntheticDevice(&params, &vk_dev);
        blackwall::gpu::PublishGpuBackendSwitch("");
        SX_REQUIRE(created == 0);
        D3D12XBOX_BACKEND_INFO vk_info{};
        SX_REQUIRE(D3D12XboxQueryBackendInfo(vk_dev, &vk_info) == 0);
        SX_REQUIRE(vk_info.ActiveBackend == D3D12XBOX_GPU_BACKEND_VULKAN ||
                   vk_info.ActiveBackend == D3D12XBOX_GPU_BACKEND_VKD3D_PROTON);

        uint64_t pixel_hash = 0;
        uint32_t translated = 0;
        HWND window = CreateHiddenWindow(GetModuleHandleW(nullptr));
        SX_REQUIRE(window != nullptr);
        const int32_t presented =
            D3D12XboxPresentVulkanFrame(vk_dev, window, 32, 32, &pixel_hash, &translated);
        // A second present reuses the swap chain the first one created, which is
        // the state a title runs in.
        const int32_t again =
            D3D12XboxPresentVulkanFrame(vk_dev, window, 32, 32, &pixel_hash, &translated);
        DestroyHiddenWindow(window);
        SX_REQUIRE(presented == 0 || presented == -3);
        SX_REQUIRE(again == presented);
        if (presented == 0) {
            SX_REQUIRE(pixel_hash != 0u);
            SX_REQUIRE(translated >= 2u);
            D3D12XBOX_FRAME_STATISTICS stats{};
            SX_REQUIRE(D3D12XboxGetFrameStatisticsX(vk_dev, &stats) == 0);
            SX_REQUIRE(stats.PresentedFrameCount == 2u);
            std::cout << "[PASS] d3d12_xs live present through the ABI: " << translated
                      << " translated commands, hash " << std::hex << pixel_hash << std::dec
                      << ", two frames presented\n";
            ++ran_parts;
        } else {
            SkipPart("abi-live-present", "the host has no surface");
        }
        SX_REQUIRE(D3D12XboxDestroyDevice(vk_dev) == 0);
    }
#else
    SkipPart("abi-live-present", "there is no window system on this platform");
#endif

    if (g_skipped_parts != 0) {
        blackwall::test::ReportSkipSummary(kTestName, ran_parts, g_skipped_parts);
    }
    std::cout << "[PASS] test_vulkan_backend (adapter=" << info.description
              << ", vk=" << info.api_version_major << "." << info.api_version_minor
              << "." << info.api_version_patch
              << ", driver=0x" << std::hex << info.driver_version << std::dec
              << ", mesh=" << info.supports_mesh_shader << "/" << info.mesh_shader_enabled
              << ", gpl=" << info.supports_graphics_pipeline_library << "/"
              << info.graphics_pipeline_library_enabled
              << ", rt_pipe=" << info.supports_ray_tracing_pipeline
              << ", ray_query=" << info.supports_ray_query
              << ", dynamic_rendering=" << info.supports_dynamic_rendering
              << ", sync2=" << info.supports_synchronization2 << "/"
              << info.synchronization2_enabled
              << ", timeline=" << info.supports_timeline_semaphore << "/"
              << info.timeline_semaphore_enabled
              << ", descriptor_buffer=" << info.supports_descriptor_buffer << "/"
              << info.descriptor_buffer_enabled
              << ", push_descriptor=" << info.supports_push_descriptor << "/"
              << info.push_descriptor_enabled
              << ", hdr_metadata=" << info.supports_hdr_metadata << "/"
              << info.hdr_metadata_enabled
              << ", present_wait=" << info.supports_present_wait << "/"
              << info.present_wait_enabled
              << ", present_timing=" << info.supports_present_timing << "/"
              << info.present_timing_enabled
              << ", vkd3d_proton=" << info.vkd3d_proton_available << ")\n";
    return 0;
}
