// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The D3D12.X -> Vulkan command bridge.
//
// Two halves, one file:
//
//   * the translation itself, which needs no device: a recorded frame becomes
//     the list of Vulkan commands it is, and the pieces it is built from (the
//     barrier scopes, the bindless table, the indirect commands, the mesh
//     dispatch) are checked value by value;
//   * the same translated list recorded on the host's own Vulkan device, with
//     the results read back and checked: a bindless table written through the
//     array write, an enhanced barrier, an indirect dispatch and a graphics
//     render pass. That half skips on a host with no Vulkan device, which is
//     what a CI runner without a GPU is.

#include "sx_check.h"
#include "skip_report.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <utility>
#include <vector>

#include "blackwall/gpu/frame_capture.h"
#include "blackwall/gpu/frame_replay.h"
#include "blackwall/gpu/vulkan_backend.h"
#include "blackwall/gpu/vulkan_bridge.h"

namespace {

using blackwall::gpu::bridge::Command;
using blackwall::gpu::bridge::Features;
using blackwall::gpu::bridge::Op;
using blackwall::gpu::bridge::Translation;
using blackwall::gpu::capture::Barrier;
using blackwall::gpu::capture::BarrierAccess;
using blackwall::gpu::capture::BarrierSync;
using blackwall::gpu::capture::DescriptorKind;
using blackwall::gpu::capture::Frame;
using blackwall::gpu::capture::IndirectKind;
using blackwall::gpu::capture::PipelineSnapshot;
using blackwall::gpu::capture::Recorder;
using blackwall::gpu::capture::ResourceKind;
using blackwall::gpu::capture::ResourceState;

// --- The shader binaries -----------------------------------------------------
//
// The project carries no shader compiler, so the SPIR-V the live half submits
// is kept here as words: a compute stage computing `3 * x + 7`, a vertex stage
// that emits an oversized triangle from the vertex index alone and a fragment
// stage that writes opaque green. They are the same three modules
// `test_vulkan_backend.cpp` uses, copied so this test stands on its own.

constexpr uint32_t kComputeSpirv[] = {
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


constexpr uint32_t kVertexSpirv[] = {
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


constexpr uint32_t kFragmentSpirv[] = {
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


// The Vulkan usage bits the live half needs (the project carries no Vulkan
// headers, so the specification's values are spelled out).
constexpr uint32_t kBufferUsageStorage = 0x00000020u;   // STORAGE_BUFFER_BIT
constexpr uint32_t kBufferUsageIndex = 0x00000040u;     // INDEX_BUFFER_BIT
constexpr uint32_t kBufferUsageIndirect = 0x00000100u;  // INDIRECT_BUFFER_BIT
constexpr uint32_t kImageUsageColorAttachment = 0x00000010u;
constexpr uint32_t kImageUsageTransferSrc = 0x00000001u;
constexpr uint32_t kImageUsageDepthStencilAttachment = 0x00000020u;
constexpr uint32_t kFormatR8G8B8A8Unorm = 37u;
constexpr uint32_t kFormatD32Sfloat = 126u;

Features FullFeatures() {
    Features features;
    features.mesh_shader = true;
    return features;
}

// --- 1. The pieces -----------------------------------------------------------

void TestBarrierScopes() {
    // Every console scope becomes a stage mask, and no scope becomes nothing:
    // a mask of zero would be a barrier that orders nothing.
    for (const BarrierSync sync :
         {BarrierSync::kNone, BarrierSync::kAll, BarrierSync::kDraw, BarrierSync::kCompute,
          BarrierSync::kCopy, BarrierSync::kVertexShading, BarrierSync::kPixelShading,
          BarrierSync::kRenderTarget, BarrierSync::kIndirectArgument, BarrierSync::kMeshShading}) {
        SX_REQUIRE(blackwall::gpu::bridge::TranslateBarrierSync(sync) != 0u);
    }
    // The scopes are told apart, and the console's compute scope reaches the
    // compute stage and nothing else.
    SX_REQUIRE(blackwall::gpu::bridge::TranslateBarrierSync(BarrierSync::kCompute) ==
               blackwall::gpu::vk::kPipelineStageComputeShaderBit);
    SX_REQUIRE(blackwall::gpu::bridge::TranslateBarrierSync(BarrierSync::kCopy) ==
               blackwall::gpu::vk::kPipelineStageTransferBit);
    SX_REQUIRE((blackwall::gpu::bridge::TranslateBarrierSync(BarrierSync::kPixelShading) &
                blackwall::gpu::vk::kPipelineStageFragmentShaderBit) != 0u);
    // The mesh scope is the extension's two pipeline stages, checked against
    // the values the specification publishes rather than through the header's
    // names alone: the two names used to hold the shader-stage values (0x40 and
    // 0x80), and a runtime check that read the constant back could not see it.
    static_assert(blackwall::gpu::vk::kPipelineStageTaskShaderBitExt == 0x00080000u,
                  "the task stage is VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT");
    static_assert(blackwall::gpu::vk::kPipelineStageMeshShaderBitExt == 0x00100000u,
                  "the mesh stage is VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT");
    const uint32_t mesh_scope =
        blackwall::gpu::bridge::TranslateBarrierSync(BarrierSync::kMeshShading);
    SX_REQUIRE((mesh_scope & 0x00080000u) != 0u);  // VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT
    SX_REQUIRE((mesh_scope & 0x00100000u) != 0u);  // VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT
    // And it is not the geometry or the fragment stage, which is where the
    // shader-stage values landed it.
    SX_REQUIRE((mesh_scope & 0x00000040u) == 0u);
    SX_REQUIRE((mesh_scope & 0x00000080u) == 0u);

    // The access masks, with the one console access that means "no access" the
    // only one that is allowed to be empty.
    SX_REQUIRE(blackwall::gpu::bridge::TranslateBarrierAccess(BarrierAccess::kNone) == 0u);
    for (const BarrierAccess access :
         {BarrierAccess::kAll, BarrierAccess::kVertexBuffer, BarrierAccess::kIndexBuffer,
          BarrierAccess::kConstantBuffer, BarrierAccess::kShaderResource,
          BarrierAccess::kUnorderedAccess, BarrierAccess::kRenderTarget,
          BarrierAccess::kDepthStencil, BarrierAccess::kIndirectArgument,
          BarrierAccess::kCopySource, BarrierAccess::kCopyDest}) {
        SX_REQUIRE(blackwall::gpu::bridge::TranslateBarrierAccess(access) != 0u);
    }
    SX_REQUIRE(blackwall::gpu::bridge::TranslateBarrierAccess(BarrierAccess::kCopyDest) ==
               blackwall::gpu::vk::kAccessTransferWriteBit);
    SX_REQUIRE(blackwall::gpu::bridge::TranslateBarrierAccess(BarrierAccess::kIndirectArgument) ==
               blackwall::gpu::vk::kAccessIndirectCommandReadBit);

    // A layout follows the console resource state, and a depth state lands on
    // the depth layout rather than the colour one.
    SX_REQUIRE(blackwall::gpu::bridge::TranslateStateLayout(ResourceState::kUnorderedAccess, false) ==
               blackwall::gpu::vk::kImageLayoutGeneral);
    SX_REQUIRE(blackwall::gpu::bridge::TranslateStateLayout(ResourceState::kPixelShaderResource,
                                                           false) ==
               blackwall::gpu::vk::kImageLayoutShaderReadOnlyOptimal);
    SX_REQUIRE(blackwall::gpu::bridge::TranslateStateLayout(ResourceState::kDepthWrite, true) ==
               blackwall::gpu::vk::kImageLayoutDepthStencilAttachmentOptimal);
}

void TestFormatAndLayoutTranslation() {
    using blackwall::gpu::vk::TranslateImageLayout;
    using blackwall::gpu::vk::TranslateResourceFormat;
    using blackwall::gpu::vk::TranslateVertexFormat;
    using blackwall::gpu::vk::TranslateVertexFormatComponents;
    using blackwall::gpu::vk::VertexFormat;
    using VkResourceState = blackwall::gpu::vk::ResourceState;

    // Vertex formats are the specification's VkFormat numbers, not another
    // format's number, and the component counts agree with the format name.
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR32G32B32A32Float) == 109u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR32G32B32A32UInt) == 107u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR32G32B32A32Sint) == 108u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR32G32B32Float) == 106u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR16G16B16A16Float) == 97u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR16G16B16A16UInt) == 95u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR16G16B16A16Sint) == 96u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR16G16B16Float) == 90u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR10G10B10A2Unorm) == 64u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR11G11B10Float) == 122u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR8G8B8A8Unorm) == 37u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR8G8B8A8UInt) == 41u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR8G8B8A8Snorm) == 38u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR16G16Float) == 83u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR16G16Unorm) == 77u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR16G16Snorm) == 78u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR16G16UInt) == 81u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR16Unorm) == 70u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR16Uint) == 74u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR16Sfloat) == 76u);
    SX_REQUIRE(TranslateVertexFormat(VertexFormat::kR8Unorm) == 9u);

    SX_REQUIRE(TranslateVertexFormatComponents(VertexFormat::kR32G32B32Float) == 3u);
    SX_REQUIRE(TranslateVertexFormatComponents(VertexFormat::kR16G16B16Float) == 3u);
    SX_REQUIRE(TranslateVertexFormatComponents(VertexFormat::kR16G16Float) == 2u);
    SX_REQUIRE(TranslateVertexFormatComponents(VertexFormat::kR16G16Unorm) == 2u);
    SX_REQUIRE(TranslateVertexFormatComponents(VertexFormat::kR16G16Snorm) == 2u);
    SX_REQUIRE(TranslateVertexFormatComponents(VertexFormat::kR16G16UInt) == 2u);
    SX_REQUIRE(TranslateVertexFormatComponents(VertexFormat::kR11G11B10Float) == 3u);

    // DXGI depth formats use the depth enum's numbers (55/40/45/20), not the
    // colour formats that sit at the numbers they were once read from.
    SX_REQUIRE(TranslateResourceFormat(55u, true) == 124u);  // D16_UNORM
    SX_REQUIRE(TranslateResourceFormat(40u, true) == 126u);  // D32_FLOAT
    SX_REQUIRE(TranslateResourceFormat(45u, true) == 129u);  // D24_UNORM_S8_UINT
    SX_REQUIRE(TranslateResourceFormat(20u, true) == 130u);  // D32_FLOAT_S8X24_UINT
    SX_REQUIRE(TranslateResourceFormat(24u, true) == 0u);
    SX_REQUIRE(TranslateResourceFormat(28u, true) == 0u);
    SX_REQUIRE(TranslateResourceFormat(46u, true) == 0u);
    SX_REQUIRE(TranslateResourceFormat(2u, false) == 109u);
    SX_REQUIRE(TranslateResourceFormat(10u, false) == 97u);
    SX_REQUIRE(TranslateResourceFormat(28u, false) == 37u);
    SX_REQUIRE(TranslateResourceFormat(29u, false) == 43u);
    SX_REQUIRE(TranslateResourceFormat(87u, false) == 44u);
    SX_REQUIRE(TranslateResourceFormat(91u, false) == 50u);  // B8G8R8A8_UNORM_SRGB
    // Issue #1062: common colour and block-compressed formats.
    SX_REQUIRE(TranslateResourceFormat(24u, false) == 64u);  // R10G10B10A2_UNORM
    SX_REQUIRE(TranslateResourceFormat(26u, false) == 122u);  // R11G11B10_FLOAT
    SX_REQUIRE(TranslateResourceFormat(41u, false) == 100u);  // R32_FLOAT
    SX_REQUIRE(TranslateResourceFormat(34u, false) == 83u);  // R16G16_FLOAT
    SX_REQUIRE(TranslateResourceFormat(71u, false) == 133u);  // BC1_UNORM
    SX_REQUIRE(TranslateResourceFormat(72u, false) == 134u);  // BC1_UNORM_SRGB
    SX_REQUIRE(TranslateResourceFormat(74u, false) == 135u);  // BC2_UNORM
    SX_REQUIRE(TranslateResourceFormat(75u, false) == 136u);  // BC2_UNORM_SRGB
    SX_REQUIRE(TranslateResourceFormat(77u, false) == 137u);  // BC3_UNORM
    SX_REQUIRE(TranslateResourceFormat(78u, false) == 138u);  // BC3_UNORM_SRGB
    SX_REQUIRE(TranslateResourceFormat(80u, false) == 139u);  // BC4_UNORM
    SX_REQUIRE(TranslateResourceFormat(81u, false) == 140u);  // BC4_SNORM
    SX_REQUIRE(TranslateResourceFormat(83u, false) == 141u);  // BC5_UNORM
    SX_REQUIRE(TranslateResourceFormat(84u, false) == 142u);  // BC5_SNORM
    SX_REQUIRE(TranslateResourceFormat(95u, false) == 143u);  // BC6H_UF16
    SX_REQUIRE(TranslateResourceFormat(96u, false) == 144u);  // BC6H_SF16
    SX_REQUIRE(TranslateResourceFormat(98u, false) == 145u);  // BC7_UNORM
    SX_REQUIRE(TranslateResourceFormat(99u, false) == 146u);  // BC7_UNORM_SRGB
    // A depth request never reads the colour table.
    SX_REQUIRE(TranslateResourceFormat(24u, true) == 0u);
    SX_REQUIRE(TranslateResourceFormat(98u, true) == 0u);

    // COMMON is the general-purpose layout, not an attachment-optimal one.
    SX_REQUIRE(TranslateImageLayout(VkResourceState::kCommon, false) == 1u);
    SX_REQUIRE(TranslateImageLayout(VkResourceState::kCommon, true) == 1u);

    // The bridge translates an image barrier with both layouts from the
    // console states, including COMMON's general layout.
    Frame image_frame;
    image_frame.width = 8;
    image_frame.height = 8;
    blackwall::gpu::capture::FrameCall call;
    call.kind = blackwall::gpu::capture::CallKind::kResourceBarrier;
    call.barrier.resource = 7u;
    call.barrier.image = true;
    call.barrier.sync_before = BarrierSync::kCopy;
    call.barrier.sync_after = BarrierSync::kCopy;
    call.barrier.access_before = BarrierAccess::kNone;
    call.barrier.access_after = BarrierAccess::kCopyDest;
    call.barrier.state_before = ResourceState::kCommon;
    call.barrier.state_after = ResourceState::kCopyDest;
    image_frame.calls.push_back(call);
    const Translation translation =
        blackwall::gpu::bridge::TranslateFrame(image_frame, FullFeatures());
    SX_REQUIRE(translation.complete);
    SX_REQUIRE(translation.commands.size() == 1);
    SX_REQUIRE(translation.commands[0].op == Op::kPipelineBarrier);
    SX_REQUIRE(translation.commands[0].image);
    SX_REQUIRE(translation.commands[0].old_layout == 1u);
    SX_REQUIRE(translation.commands[0].new_layout == 7u);
}

void TestDescriptorTableLayout() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    // The frame's first table is the unordered-access one at root parameter 0
    // over two descriptors; its second is one shader resource at parameter 0.
    const auto& first = frame.calls[2];
    SX_REQUIRE(first.kind == blackwall::gpu::capture::CallKind::kSetGraphicsRootDescriptorTable);
    const blackwall::gpu::bridge::DescriptorTableLayout table =
        blackwall::gpu::bridge::TranslateDescriptorTable(first);
    SX_REQUIRE(table.binding == first.root_parameter);
    SX_REQUIRE(table.count == 2);
    SX_REQUIRE(table.descriptor_type == blackwall::gpu::vk::kDescriptorTypeStorageImage);
    // A console table is readable from the vertex, the fragment and the
    // compute stage, so all three are named.
    SX_REQUIRE((table.stage_mask & blackwall::gpu::bridge::kStageVertex) != 0u);
    SX_REQUIRE((table.stage_mask & blackwall::gpu::bridge::kStageFragment) != 0u);
    SX_REQUIRE((table.stage_mask & blackwall::gpu::bridge::kStageCompute) != 0u);

    // A shader-resource table becomes a sampled binding, and a table with no
    // kind is refused rather than mapped to an arbitrary type.
    blackwall::gpu::capture::FrameCall resource_table = first;
    resource_table.descriptor_kind = DescriptorKind::kShaderResource;
    SX_REQUIRE(blackwall::gpu::bridge::TranslateDescriptorTable(resource_table).descriptor_type ==
               blackwall::gpu::vk::kDescriptorTypeCombinedImageSampler);
    resource_table.descriptor_kind = DescriptorKind::kNone;
    const Translation none = blackwall::gpu::bridge::TranslateFrame(
        [&]() {
            Frame one;
            one.width = 8;
            one.height = 8;
            one.calls.push_back(resource_table);
            return one;
        }(),
        Features{});
    SX_REQUIRE(!none.complete);
    SX_REQUIRE(!none.unsupported.empty());
}

void TestTranslatedFrame() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    const Translation translation = blackwall::gpu::bridge::TranslateFrame(frame, FullFeatures());
    SX_REQUIRE(translation.complete);
    SX_REQUIRE(translation.unsupported.empty());
    SX_REQUIRE(translation.labels.size() == 5);
    SX_REQUIRE(translation.labels[0].text == "frame-start");

    std::uint32_t bind_pipeline = 0;
    std::uint32_t bind_table = 0;
    std::uint32_t push_constants = 0;
    std::uint32_t barriers = 0;
    std::uint32_t draws = 0;
    std::uint32_t indirect = 0;
    std::uint32_t mesh = 0;
    std::uint32_t copies = 0;
    for (const Command& command : translation.commands) {
        switch (command.op) {
            case Op::kBindPipeline:
                ++bind_pipeline;
                break;
            case Op::kBindDescriptorSet:
                ++bind_table;
                SX_REQUIRE(command.set == 0);
                break;
            case Op::kPushConstants:
                ++push_constants;
                SX_REQUIRE(!command.constants.empty());
                break;
            case Op::kPipelineBarrier:
                ++barriers;
                // A console barrier carries both sides of the scope.
                SX_REQUIRE(command.src_stage != 0u);
                SX_REQUIRE(command.dst_stage != 0u);
                break;
            case Op::kDrawIndexed:
                ++draws;
                SX_REQUIRE(command.index_count == 3);
                break;
            case Op::kDispatchIndirect:
                ++indirect;
                SX_REQUIRE(command.draw_count == 1);
                SX_REQUIRE(command.stride == 12);
                break;
            case Op::kDrawIndexedIndirect:
                ++indirect;
                SX_REQUIRE(command.stride == 20);
                break;
            case Op::kDrawMeshTasks:
                ++mesh;
                SX_REQUIRE(command.groups[0] == 1);
                break;
            case Op::kCopyBuffer:
                ++copies;
                SX_REQUIRE(command.size == 32);
                break;
            default:
                break;
        }
    }
    SX_REQUIRE(bind_pipeline == 3);
    SX_REQUIRE(bind_table == 2);
    SX_REQUIRE(push_constants == 2);
    SX_REQUIRE(barriers == 4);
    // The frame's graphics draw is the indirect one, so no plain draw is left.
    SX_REQUIRE(draws == 0);
    SX_REQUIRE(indirect == 2);
    SX_REQUIRE(mesh == 1);
    SX_REQUIRE(copies == 1);

    // Every command keeps the recorded call it came from, so a timing entry can
    // be traced back into the capture.
    for (std::size_t index = 0; index < translation.commands.size(); ++index) {
        SX_REQUIRE(translation.commands[index].sequence < frame.calls.size());
        if (index > 0) {
            SX_REQUIRE(translation.commands[index - 1].sequence <=
                       translation.commands[index].sequence);
        }
    }
}

void TestFrameWithoutMesh() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    Features features = FullFeatures();
    features.mesh_shader = false;
    const Translation translation = blackwall::gpu::bridge::TranslateFrame(frame, features);
    SX_REQUIRE(!translation.complete);
    SX_REQUIRE(translation.unsupported.size() == 1);
    SX_REQUIRE(translation.unsupported[0].find("VK_EXT_mesh_shader") != std::string::npos);
    // The mesh dispatch is left out of the list instead of being recorded as a
    // no-op: a caller that cannot take the frame must be able to see that.
    for (const Command& command : translation.commands) {
        SX_REQUIRE(command.op != Op::kDrawMeshTasks);
    }
}

void TestFrameWithoutIndirect() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    Features features = FullFeatures();
    features.indirect_draw = false;
    const Translation translation = blackwall::gpu::bridge::TranslateFrame(frame, features);
    SX_REQUIRE(!translation.complete);
    SX_REQUIRE(translation.unsupported.size() == 2);
    for (const std::string& note : translation.unsupported) {
        SX_REQUIRE(note.find("indirect") != std::string::npos);
    }
}

void TestMissingObjectsAreReported() {
    // A capture that names a pipeline it does not carry cannot be recorded: the
    // bridge says so instead of binding whatever was selected before.
    Frame frame;
    frame.width = 8;
    frame.height = 8;
    blackwall::gpu::capture::FrameCall call;
    call.kind = blackwall::gpu::capture::CallKind::kSetPipelineState;
    call.pipeline = 42;
    frame.calls.push_back(call);
    const Translation translation = blackwall::gpu::bridge::TranslateFrame(frame, FullFeatures());
    SX_REQUIRE(!translation.complete);
    SX_REQUIRE(translation.unsupported.size() == 1);
    SX_REQUIRE(translation.unsupported[0].find("pipeline") != std::string::npos);
}

void TestFeatureQueries() {
    blackwall::gpu::capture::FrameCall mesh;
    mesh.kind = blackwall::gpu::capture::CallKind::kDispatchMesh;
    SX_REQUIRE(blackwall::gpu::bridge::RequiresMeshShader(mesh));
    SX_REQUIRE(!blackwall::gpu::bridge::RequiresIndirectBuffer(mesh));

    blackwall::gpu::capture::FrameCall indirect_mesh;
    indirect_mesh.kind = blackwall::gpu::capture::CallKind::kExecuteIndirect;
    indirect_mesh.indirect_kind = IndirectKind::kDispatchMesh;
    SX_REQUIRE(blackwall::gpu::bridge::RequiresMeshShader(indirect_mesh));
    SX_REQUIRE(blackwall::gpu::bridge::RequiresIndirectBuffer(indirect_mesh));

    blackwall::gpu::capture::FrameCall indirect_draw;
    indirect_draw.kind = blackwall::gpu::capture::CallKind::kExecuteIndirect;
    indirect_draw.indirect_kind = IndirectKind::kDrawIndexed;
    SX_REQUIRE(!blackwall::gpu::bridge::RequiresMeshShader(indirect_draw));
    SX_REQUIRE(blackwall::gpu::bridge::RequiresIndirectBuffer(indirect_draw));

    blackwall::gpu::capture::FrameCall dispatch;
    dispatch.kind = blackwall::gpu::capture::CallKind::kDispatch;
    SX_REQUIRE(!blackwall::gpu::bridge::RequiresMeshShader(dispatch));
    SX_REQUIRE(!blackwall::gpu::bridge::RequiresIndirectBuffer(dispatch));
}

void TestMeshEmulationGraphicsRebind() {
    // Issue #1062: the F66 emulation must bind the graphics pipeline after the
    // compute dispatch and its barriers, so the compute dispatch and the
    // indexed draw do not share one bind point.
    Frame frame;
    frame.width = 16;
    frame.height = 16;
    PipelineSnapshot pipeline;
    pipeline.id = 1;
    pipeline.shaders.mesh = true;
    frame.pipelines.push_back(pipeline);
    blackwall::gpu::capture::ResourceSnapshot resource;
    resource.id = 7;
    resource.kind = ResourceKind::kVertexBuffer;
    frame.resources.push_back(resource);
    blackwall::gpu::capture::FrameCall select;
    select.sequence = 4;
    select.kind = blackwall::gpu::capture::CallKind::kSetPipelineState;
    select.pipeline = 1;
    frame.calls.push_back(select);
    blackwall::gpu::capture::FrameCall mesh;
    mesh.sequence = 9;
    mesh.kind = blackwall::gpu::capture::CallKind::kDispatchMesh;
    mesh.groups[0] = 2;
    mesh.groups[1] = 1;
    mesh.groups[2] = 1;
    frame.calls.push_back(mesh);

    Features features;
    features.mesh_shader = false;
    features.mesh_shader_emulation = true;
    const Translation translation = blackwall::gpu::bridge::TranslateFrame(frame, features);
    SX_REQUIRE(translation.complete);
    SX_REQUIRE(translation.commands.size() == 7);
    SX_REQUIRE(translation.commands[1].op == Op::kBindPipeline);
    SX_REQUIRE(translation.commands[1].stage_mask == blackwall::gpu::bridge::kStageCompute);
    SX_REQUIRE(translation.commands[2].op == Op::kDispatch);
    SX_REQUIRE(translation.commands[3].op == Op::kPipelineBarrier);
    SX_REQUIRE(translation.commands[4].op == Op::kPipelineBarrier);
    SX_REQUIRE(translation.commands[5].op == Op::kBindPipeline);
    SX_REQUIRE(translation.commands[5].stage_mask ==
               (blackwall::gpu::bridge::kStageVertex | blackwall::gpu::bridge::kStageFragment));
    SX_REQUIRE(translation.commands[6].op == Op::kDrawIndexedIndirect);
    SX_REQUIRE(blackwall::gpu::vk::TranslatedBindTargetsCompute(
                   translation.commands[1].stage_mask));
    SX_REQUIRE(blackwall::gpu::vk::TranslatedBindTargetsGraphics(
                   translation.commands[5].stage_mask));
    SX_REQUIRE(!blackwall::gpu::vk::TranslatedBindTargetsGraphics(
                   translation.commands[1].stage_mask));
    SX_REQUIRE(!blackwall::gpu::vk::TranslatedBindTargetsCompute(
                   translation.commands[5].stage_mask));
}

void TestOpNames() {
    for (const Op op :
         {Op::kBindPipeline, Op::kBindDescriptorSet, Op::kPushConstants, Op::kPipelineBarrier,
          Op::kDrawIndexed, Op::kDrawIndexedIndirect, Op::kDispatch, Op::kDispatchIndirect,
          Op::kDrawMeshTasks, Op::kCopyBuffer, Op::kDrawIndirect}) {
        SX_REQUIRE(blackwall::gpu::bridge::OpName(op) != "Unknown");
    }
}

// --- 2. The same list on the host's device ------------------------------------

// The frame the live half executes: a compute dispatch carrying the console's
// root table and its root constants, an enhanced barrier either side of it, a
// copy of the result into a readable buffer, and an indexed graphics draw.
Frame LiveFrame(std::uint32_t* index_buffer_id, std::uint32_t* argument_buffer_id) {
    Recorder recorder;
    recorder.BeginFrame("live-bridge-frame", 16, 16);
    recorder.SetClearColor(0.0f, 0.0f, 1.0f, 1.0f);

    std::vector<std::uint32_t> input(256);
    for (std::uint32_t index = 0; index < 256; ++index) input[index] = index * 5u + 1u;
    std::vector<std::uint32_t> output(256, 0u);
    std::vector<std::uint32_t> readback(256, 0u);
    const std::uint32_t dispatch_arguments[3] = {4, 1, 1};
    const std::uint32_t indices[3] = {0, 1, 2};

    const std::uint32_t input_id = recorder.AddResource(ResourceKind::kStorageBuffer, "sb-input",
                                                        input.data(), input.size() * 4);
    const std::uint32_t output_id = recorder.AddResource(ResourceKind::kStorageBuffer, "sb-output",
                                                         output.data(), output.size() * 4);
    recorder.AddResource(ResourceKind::kStorageBuffer, "sb-readback", readback.data(),
                         readback.size() * 4);
    *argument_buffer_id = recorder.AddResource(ResourceKind::kIndirectArgument, "ia-dispatch",
                                               dispatch_arguments, sizeof(dispatch_arguments));
    *index_buffer_id = recorder.AddResource(ResourceKind::kIndexBuffer, "ib-triangle", indices,
                                            sizeof(indices));
    (void)input_id;

    PipelineSnapshot compute;
    compute.shaders.compute_digest = 0x1234u;
    compute.topology = 0;
    compute.push_constant_bytes = 4;
    const std::uint32_t compute_pipeline = recorder.AddPipeline(compute);

    PipelineSnapshot graphics;
    graphics.shaders.vertex_digest = 0x5678u;
    graphics.shaders.pixel_digest = 0x9abcu;
    graphics.topology = 4;
    const std::uint32_t graphics_pipeline = recorder.AddPipeline(graphics);

    recorder.SetPipelineState(compute_pipeline);
    // Bind the table at a non-zero root parameter so the recorded command's
    // first_binding is non-zero: the backend still has to bind the set at
    // descriptor set 0.
    recorder.SetGraphicsRootDescriptorTable(1, 0, 2, DescriptorKind::kUnorderedAccessView);
    const std::uint32_t zero[1] = {0u};
    recorder.SetGraphicsRoot32BitConstants(0, 0, zero, 1);

    Barrier ready;
    ready.resource = output_id;
    ready.sync_before = BarrierSync::kCopy;
    ready.sync_after = BarrierSync::kCompute;
    ready.access_before = BarrierAccess::kCopyDest;
    ready.access_after = BarrierAccess::kUnorderedAccess;
    ready.state_before = ResourceState::kCopyDest;
    ready.state_after = ResourceState::kUnorderedAccess;
    recorder.ResourceBarrier(ready);

    recorder.ExecuteIndirect(IndirectKind::kDispatch, *argument_buffer_id, 0, 1, 12);
    recorder.SetMarker("compute-done");
    recorder.SetPipelineState(graphics_pipeline);
    recorder.DrawIndexedInstanced(3, 1, 0, 0, 0);
    recorder.Finish();
    return recorder.frame();
}

void RunLiveTranslatedFrame(blackwall::VulkanBackend& vk) {
    std::uint32_t index_buffer_id = 0;
    std::uint32_t argument_buffer_id = 0;
    const Frame frame = LiveFrame(&index_buffer_id, &argument_buffer_id);
    const Translation translation = blackwall::gpu::bridge::TranslateFrame(frame, Features{});
    SX_REQUIRE(translation.complete);
    SX_REQUIRE(!translation.commands.empty());
    bool saw_descriptor_table = false;
    for (const Command& command : translation.commands) {
        if (command.op == Op::kBindDescriptorSet) {
            saw_descriptor_table = true;
            SX_REQUIRE(command.set == 0u);
            SX_REQUIRE(command.first_binding == 1u);
        }
    }
    SX_REQUIRE(saw_descriptor_table);

    // The console's table for this frame is a two-binding one, because the
    // compute stage reads two buffers; the bindless *array* form is exercised
    // beside it below, on the same device.
    std::vector<blackwall::VulkanBackend::DescriptorBinding> table_bindings(2);
    for (std::uint32_t binding = 0; binding < 2; ++binding) {
        table_bindings[binding].binding = binding;
        table_bindings[binding].count = 1;
        table_bindings[binding].descriptor_type = blackwall::gpu::vk::kDescriptorTypeStorageBuffer;
        table_bindings[binding].stages = blackwall::gpu::vk::kShaderStageComputeBit;
    }
    blackwall::VulkanBackend::DescriptorSetLayout table_layout;
    SX_REQUIRE(vk.CreateDescriptorSetLayout(table_bindings, table_layout).ok());
    blackwall::VulkanBackend::DescriptorPool pool;
    SX_REQUIRE(vk.CreateDescriptorPool(1, table_bindings, pool).ok());
    blackwall::VulkanBackend::DescriptorSet table_set;
    SX_REQUIRE(vk.AllocateDescriptorSet(pool, table_layout, table_set).ok());

    // The buffers. The two the dispatch reads and writes carry storage usage,
    // the readback is host visible only, and the argument and index buffers are
    // the ones their command reads.
    constexpr std::uint64_t kByteSize = 256ull * 4ull;
    blackwall::VulkanBackend::BufferDesc storage_desc;
    storage_desc.size = kByteSize;
    storage_desc.usage = kBufferUsageStorage;
    storage_desc.host_visible = true;
    storage_desc.device_local = false;
    blackwall::VulkanBackend::Buffer input_buffer;
    SX_REQUIRE(vk.CreateBuffer(storage_desc, input_buffer).ok());
    std::vector<std::uint32_t> input(256);
    for (std::uint32_t index = 0; index < 256; ++index) input[index] = index * 5u + 1u;
    SX_REQUIRE(input_buffer.Write(input.data(), kByteSize));

    blackwall::VulkanBackend::Buffer output_buffer;
    blackwall::VulkanBackend::BufferDesc device_storage = storage_desc;
    device_storage.host_visible = false;
    device_storage.device_local = true;
    SX_REQUIRE(vk.CreateBuffer(device_storage, output_buffer).ok());

    blackwall::VulkanBackend::BufferDesc readback_desc;
    readback_desc.size = kByteSize;
    readback_desc.usage = 0;
    readback_desc.host_visible = true;
    readback_desc.device_local = false;
    blackwall::VulkanBackend::Buffer readback_buffer;
    SX_REQUIRE(vk.CreateBuffer(readback_desc, readback_buffer).ok());

    blackwall::VulkanBackend::BufferDesc argument_desc;
    argument_desc.size = 12;
    argument_desc.usage = kBufferUsageIndirect;
    argument_desc.host_visible = true;
    argument_desc.device_local = false;
    blackwall::VulkanBackend::Buffer argument_buffer;
    SX_REQUIRE(vk.CreateBuffer(argument_desc, argument_buffer).ok());
    const std::uint32_t arguments[3] = {4, 1, 1};
    SX_REQUIRE(argument_buffer.Write(arguments, sizeof(arguments)));

    blackwall::VulkanBackend::BufferDesc index_desc;
    index_desc.size = 12;
    index_desc.usage = kBufferUsageIndex;
    index_desc.host_visible = true;
    index_desc.device_local = false;
    blackwall::VulkanBackend::Buffer index_buffer;
    SX_REQUIRE(vk.CreateBuffer(index_desc, index_buffer).ok());
    const std::uint32_t indices[3] = {0, 1, 2};
    SX_REQUIRE(index_buffer.Write(indices, sizeof(indices)));

    SX_REQUIRE(vk.WriteDescriptorBuffer(table_set, 0, 0, input_buffer, 0, kByteSize).ok());
    SX_REQUIRE(vk.WriteDescriptorBuffer(table_set, 1, 0, output_buffer, 0, kByteSize).ok());

    // The bindless table: one array binding of four storage descriptors written
    // in a single range. That is the shape the console's heap takes, and the
    // driver accepting the layout, the pool and the write is what this checks.
    {
        std::vector<blackwall::VulkanBackend::DescriptorBinding> bindless(1);
        bindless[0].binding = 0;
        bindless[0].count = 4;
        bindless[0].descriptor_type = blackwall::gpu::vk::kDescriptorTypeStorageBuffer;
        bindless[0].stages = blackwall::gpu::vk::kShaderStageVertexBit |
                             blackwall::gpu::vk::kShaderStageFragmentBit |
                             blackwall::gpu::vk::kShaderStageComputeBit;
        blackwall::VulkanBackend::DescriptorSetLayout bindless_layout;
        SX_REQUIRE(vk.CreateDescriptorSetLayout(bindless, bindless_layout).ok());
        blackwall::VulkanBackend::DescriptorPool bindless_pool;
        SX_REQUIRE(vk.CreateDescriptorPool(1, bindless, bindless_pool).ok());
        blackwall::VulkanBackend::DescriptorSet bindless_set;
        SX_REQUIRE(vk.AllocateDescriptorSet(bindless_pool, bindless_layout, bindless_set).ok());
        SX_REQUIRE(vk.WriteDescriptorBufferRange(bindless_set, 0, 0, input_buffer, 0, kByteSize,
                                                 blackwall::gpu::vk::kDescriptorTypeStorageBuffer, 4)
                       .ok());
        // A range write needs a buffer: an empty handle is refused, not passed
        // to the driver.
        blackwall::VulkanBackend::Buffer empty_buffer;
        SX_REQUIRE(!vk.WriteDescriptorBufferRange(bindless_set, 0, 0, empty_buffer, 0, kByteSize,
                                                 blackwall::gpu::vk::kDescriptorTypeStorageBuffer, 4)
                        .ok());
    }

    // The pipelines, through the backend's own creation path.
    blackwall::VulkanBackend::GraphicsPipelineDesc compute_desc;
    compute_desc.compute_spirv.assign(kComputeSpirv,
                                      kComputeSpirv + sizeof(kComputeSpirv) / sizeof(std::uint32_t));
    compute_desc.push_constant_bytes = 4;
    blackwall::VulkanBackend::Pipeline compute_pipeline;
    const blackwall::Status compute_status =
        vk.CreateComputePipeline(compute_desc, table_layout, compute_pipeline);
    if (!compute_status.ok()) {
        std::cout << "[FAIL] compute pipeline: " << compute_status.message << "\n";
        SX_REQUIRE(false);
    }

    const std::vector<blackwall::VulkanBackend::DescriptorBinding> no_bindings;
    blackwall::VulkanBackend::DescriptorSetLayout graphics_layout;
    SX_REQUIRE(vk.CreateDescriptorSetLayout(no_bindings, graphics_layout).ok());
    blackwall::VulkanBackend::GraphicsPipelineDesc graphics_desc;
    graphics_desc.vertex_spirv.assign(kVertexSpirv,
                                      kVertexSpirv + sizeof(kVertexSpirv) / sizeof(std::uint32_t));
    graphics_desc.fragment_spirv.assign(
        kFragmentSpirv, kFragmentSpirv + sizeof(kFragmentSpirv) / sizeof(std::uint32_t));
    graphics_desc.vertex_binding_count = 0;
    graphics_desc.topology = blackwall::gpu::vk::kPrimitiveTopologyTriangleList;
    graphics_desc.depth_test = true;
    graphics_desc.depth_write = true;
    graphics_desc.depth_compare_op = blackwall::gpu::vk::kCompareOpLessOrEqual;
    graphics_desc.depth_format = kFormatD32Sfloat;
    graphics_desc.dynamic_viewport = true;
    graphics_desc.color_format = kFormatR8G8B8A8Unorm;
    blackwall::VulkanBackend::Pipeline graphics_pipeline;
    const blackwall::Status graphics_status =
        vk.CreateGraphicsPipeline(graphics_desc, graphics_layout, graphics_pipeline);
    if (!graphics_status.ok()) {
        std::cout << "[FAIL] graphics pipeline: " << graphics_status.message << "\n";
        SX_REQUIRE(false);
    }

    // The render target and the buffer its texels are read back through.
    constexpr std::uint32_t kWidth = 16;
    constexpr std::uint32_t kHeight = 16;
    blackwall::VulkanBackend::ImageDesc color_desc;
    color_desc.width = kWidth;
    color_desc.height = kHeight;
    color_desc.format = kFormatR8G8B8A8Unorm;
    color_desc.usage = kImageUsageColorAttachment | kImageUsageTransferSrc;
    blackwall::VulkanBackend::Image target;
    SX_REQUIRE(vk.CreateImage(color_desc, target).ok());
    blackwall::VulkanBackend::ImageDesc depth_desc;
    depth_desc.width = kWidth;
    depth_desc.height = kHeight;
    depth_desc.format = kFormatD32Sfloat;
    depth_desc.usage = kImageUsageDepthStencilAttachment;
    depth_desc.depth_stencil = true;
    blackwall::VulkanBackend::Image depth_target;
    SX_REQUIRE(vk.CreateImage(depth_desc, depth_target).ok());

    blackwall::VulkanBackend::BufferDesc color_readback_desc;
    color_readback_desc.size = static_cast<std::uint64_t>(kWidth) * kHeight * 4u;
    color_readback_desc.usage = 0;
    color_readback_desc.host_visible = true;
    color_readback_desc.device_local = false;
    blackwall::VulkanBackend::Buffer color_readback;
    SX_REQUIRE(vk.CreateBuffer(color_readback_desc, color_readback).ok());

    blackwall::VulkanBackend::FrameObjects objects;
    objects.pipelines.emplace_back(1u, &compute_pipeline);
    objects.pipelines.emplace_back(2u, &graphics_pipeline);
    objects.buffers.emplace_back(argument_buffer_id, &argument_buffer);
    objects.buffers.emplace_back(index_buffer_id, &index_buffer);
    objects.set = &table_set;
    objects.layout = &table_layout;
    // The copy the frame records names the output and the readback buffer; the
    // live frame carries the storage write instead, so the two are mapped here.
    objects.buffers.emplace_back(2u, &output_buffer);
    objects.buffers.emplace_back(3u, &readback_buffer);

    // The list is split at the graphics pipeline bind so the render pass begins
    // between the compute work and the draw, which is the order Vulkan needs.
    Translation compute_part;
    Translation draw_part;
    compute_part.complete = translation.complete;
    draw_part.complete = translation.complete;
    bool in_draw = false;
    for (const Command& command : translation.commands) {
        if (command.op == Op::kBindPipeline && command.pipeline == 2u) in_draw = true;
        if (in_draw) {
            draw_part.commands.push_back(command);
        } else {
            compute_part.commands.push_back(command);
        }
    }
    SX_REQUIRE(!draw_part.commands.empty());
    SX_REQUIRE(!compute_part.commands.empty());

    blackwall::VulkanBackend::CommandList list;
    SX_REQUIRE(vk.BeginCommandList(list).ok());

    // A frame the device cannot take is refused as a whole.
    {
        const Frame with_mesh = blackwall::gpu::capture::SyntheticTitleFrame();
        // The backend records no mesh tasks, so the frame is translated against
        // a device without VK_EXT_mesh_shader and must be refused as a whole.
        const Translation mesh_translation =
            blackwall::gpu::bridge::TranslateFrame(with_mesh, Features{});
        const blackwall::Status refused =
            vk.RecordTranslatedFrame(list, mesh_translation, objects);
        SX_REQUIRE(!refused.ok());
        SX_REQUIRE(refused.message.find("mesh") != std::string::npos);
    }

    // The translated compute list: the set-0 table, the root constants, the
    // enhanced barrier and the indirect dispatch, all as the bridge emitted them.
    const blackwall::Status recorded = vk.RecordTranslatedFrame(list, compute_part, objects);
    if (!recorded.ok()) {
        std::cout << "[FAIL] RecordTranslatedFrame: " << recorded.message << "\n";
        SX_REQUIRE(false);
    }
    // The shader's writes are ordered against the copy that reads them, which
    // is the barrier a console frame records after its dispatch.
    vk.CmdBarrierBuffer(list, output_buffer, blackwall::gpu::vk::kPipelineStageComputeShaderBit,
                        blackwall::gpu::vk::kAccessShaderWriteBit,
                        blackwall::gpu::vk::kPipelineStageTransferBit,
                        blackwall::gpu::vk::kAccessTransferReadBit);
    vk.CmdCopyBuffer(list, output_buffer, readback_buffer, 0, 0, kByteSize);

    vk.CmdTransitionImageLayout(list, target, blackwall::gpu::vk::ResourceState::kCommon,
                                blackwall::gpu::vk::ResourceState::kCommon, false, true);
    vk.CmdTransitionImageLayout(list, depth_target, blackwall::gpu::vk::ResourceState::kDepthWrite,
                                blackwall::gpu::vk::ResourceState::kDepthWrite, true, true);
    blackwall::VulkanBackend::RenderingDesc rendering;
    rendering.width = kWidth;
    rendering.height = kHeight;
    rendering.color_count = 1;
    rendering.colors[0].view = target.NativeView();
    rendering.colors[0].layout = blackwall::gpu::vk::kImageLayoutGeneral;
    rendering.colors[0].clear = true;
    rendering.colors[0].clear_color[2] = 1.0f;
    rendering.colors[0].clear_color[3] = 1.0f;
    rendering.depth_view = depth_target.NativeView();
    rendering.depth_format = kFormatD32Sfloat;
    rendering.depth_clear = true;
    rendering.depth_clear_value = 1.0f;
    vk.CmdBeginRendering(list, rendering);
    vk.CmdBindIndexBuffer(list, index_buffer, 0, true);
    vk.CmdSetViewport(list, 0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight),
                      0.0f, 1.0f);
    vk.CmdSetScissor(list, 0, 0, kWidth / 2, kHeight);
    const blackwall::Status drawn = vk.RecordTranslatedFrame(list, draw_part, objects);
    if (!drawn.ok()) {
        std::cout << "[FAIL] RecordTranslatedFrame(draw): " << drawn.message << "\n";
        SX_REQUIRE(false);
    }
    vk.CmdEndRendering(list);
    // The barrier that moves the render target to the copy source layout is a
    // translated frame image barrier, recorded through RecordTranslatedFrame.
    {
        constexpr std::uint32_t kTargetResource = 77u;
        Translation image_barrier;
        image_barrier.complete = true;
        Command barrier;
        barrier.op = Op::kPipelineBarrier;
        barrier.image = true;
        barrier.resource = kTargetResource;
        barrier.src_stage = blackwall::gpu::vk::kPipelineStageColorAttachmentOutputBit;
        barrier.src_access = blackwall::gpu::vk::kAccessColorAttachmentWriteBit;
        barrier.dst_stage = blackwall::gpu::vk::kPipelineStageTransferBit;
        barrier.dst_access = blackwall::gpu::vk::kAccessTransferReadBit;
        barrier.old_layout = blackwall::gpu::vk::kImageLayoutGeneral;
        barrier.new_layout = blackwall::gpu::vk::kImageLayoutTransferSrcOptimal;
        image_barrier.commands.push_back(barrier);
        objects.images.emplace_back(kTargetResource, &target);
        const blackwall::Status barrier_status =
            vk.RecordTranslatedFrame(list, image_barrier, objects);
        if (!barrier_status.ok()) {
            std::cout << "[FAIL] RecordTranslatedFrame(image): "
                      << barrier_status.message << "\n";
            SX_REQUIRE(false);
        }
    }
    vk.CmdCopyImageToBuffer(list, target, color_readback,
                            blackwall::gpu::vk::ResourceState::kCopySource);
    SX_REQUIRE(vk.EndCommandList(list).ok());
    const blackwall::Status submitted = vk.SubmitAndWait(list);
    if (!submitted.ok()) {
        std::cout << "[FAIL] submit: " << submitted.message << "\n";
        SX_REQUIRE(false);
    }

    // The dispatch's results, one element at a time.
    const void* storage = readback_buffer.Map();
    SX_REQUIRE(storage != nullptr);
    const auto* computed = static_cast<const std::uint32_t*>(storage);
    std::uint32_t mismatches = 0;
    std::uint32_t first_bad = 0;
    for (std::uint32_t index = 0; index < 256; ++index) {
        if (computed[index] != input[index] * 3u + 7u) {
            if (mismatches == 0) first_bad = index;
            ++mismatches;
        }
    }
    if (mismatches != 0) {
        std::cout << "[FAIL] translated dispatch: " << mismatches
                  << " of 256 elements wrong, first at " << first_bad << " (got "
                  << computed[first_bad] << ", expected " << input[first_bad] * 3u + 7u << ")\n";
    }
    SX_REQUIRE(mismatches == 0);
    readback_buffer.Unmap();

    // The render pass's texels: green where the scissor let the draw through,
    // the clear colour everywhere else.
    const void* colors = color_readback.Map();
    SX_REQUIRE(colors != nullptr);
    const auto* texels = static_cast<const std::uint8_t*>(colors);
    std::uint32_t drawn_pixels = 0;
    std::uint32_t cleared_pixels = 0;
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const std::uint8_t* texel = texels + (static_cast<std::size_t>(y) * kWidth + x) * 4u;
            if (x < kWidth / 2) {
                if (texel[1] == 255u && texel[0] == 0u && texel[2] == 0u) ++drawn_pixels;
            } else if (texel[2] == 255u && texel[1] == 0u && texel[0] == 0u) {
                ++cleared_pixels;
            }
        }
    }
    color_readback.Unmap();
    SX_REQUIRE(drawn_pixels == (kWidth / 2) * kHeight);
    SX_REQUIRE(cleared_pixels == (kWidth / 2) * kHeight);
    std::cout << "[PASS] translated frame: 256 dispatch elements and " << drawn_pixels
              << " drawn texels verified on the device\n";
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // The translation needs no device and always runs.
    TestBarrierScopes();
    TestFormatAndLayoutTranslation();
    TestDescriptorTableLayout();
    TestTranslatedFrame();
    TestFrameWithoutMesh();
    TestFrameWithoutIndirect();
    TestMeshEmulationGraphicsRebind();
    TestMissingObjectsAreReported();
    TestFeatureQueries();
    TestOpNames();

    // The same list on the host's device, when the host has one.
    blackwall::VulkanBackend vk;
    const blackwall::Status status = vk.Initialize();
    if (!status.ok()) {
        // The ten device-free checks ran; only the live translated frame was
        // skipped because this host offers no Vulkan device.
        blackwall::test::ReportSkippedPart("test_vulkan_bridge", "live-translated-frame",
                                           status.message);
        blackwall::test::ReportSkipSummary("test_vulkan_bridge", 10u, 1u);
    } else {
        RunLiveTranslatedFrame(vk);
        vk.Shutdown();
        SX_REQUIRE(!vk.IsInitialized());
    }

    std::printf("test_vulkan_bridge: all checks passed\n");
    return 0;
}
