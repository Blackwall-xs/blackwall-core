// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The translation of the console's D3D12.X state into Vulkan.
//
// The Vulkan backend does not speak D3D12: the shim's own objects (the
// console's descriptors, the console's resource states, the console's
// pipeline state) are turned into Vulkan objects here.  The functions are
// pure: they take the console's state and give the Vulkan state, so they
// can be checked without a device.
//
// The Vulkan constants are the ones of the specification (the project
// carries no compile-time Vulkan SDK dependency).

#include <cstdint>

namespace blackwall::gpu {

// The Vulkan constants the translation needs.
namespace vk {

using Flags = uint32_t;

// VkFormat (the subset the console's resources use).
constexpr uint32_t kFormatUndefined = 0;
constexpr uint32_t kFormatR8Unorm = 9;
constexpr uint32_t kFormatR8Uint = 13;
constexpr uint32_t kFormatR8G8B8A8Unorm = 37;
constexpr uint32_t kFormatR8G8B8A8Snorm = 38;
constexpr uint32_t kFormatR8G8B8A8Uint = 41;
constexpr uint32_t kFormatR8G8B8A8Srgb = 43;
constexpr uint32_t kFormatB8G8R8A8Unorm = 44;
constexpr uint32_t kFormatB8G8R8A8Srgb = 50;
constexpr uint32_t kFormatR16Unorm = 70;
constexpr uint32_t kFormatR16Uint = 74;
constexpr uint32_t kFormatR16Sfloat = 76;
constexpr uint32_t kFormatR16G16Unorm = 77;
constexpr uint32_t kFormatR16G16Snorm = 78;
constexpr uint32_t kFormatR16G16Uint = 81;
constexpr uint32_t kFormatR16G16Sfloat = 83;
constexpr uint32_t kFormatR16G16B16Sfloat = 90;
constexpr uint32_t kFormatR16G16B16A16Uint = 95;
constexpr uint32_t kFormatR16G16B16A16Sint = 96;
constexpr uint32_t kFormatR16G16B16A16Float = 97;
constexpr uint32_t kFormatR32Uint = 98;
constexpr uint32_t kFormatR32Sfloat = 100;
constexpr uint32_t kFormatR32G32B32Sfloat = 106;
constexpr uint32_t kFormatR32G32B32A32Uint = 107;
constexpr uint32_t kFormatR32G32B32A32Sint = 108;
constexpr uint32_t kFormatR32G32B32A32Float = 109;
constexpr uint32_t kFormatR10G10B10A2Unorm = 64;
constexpr uint32_t kFormatR11G11B10Float = 122;
// Block-compressed colour formats (BC1 through BC7).
constexpr uint32_t kFormatBc1RgbaUnormBlock = 133;
constexpr uint32_t kFormatBc1RgbaSrgbBlock = 134;
constexpr uint32_t kFormatBc2UnormBlock = 135;
constexpr uint32_t kFormatBc2SrgbBlock = 136;
constexpr uint32_t kFormatBc3UnormBlock = 137;
constexpr uint32_t kFormatBc3SrgbBlock = 138;
constexpr uint32_t kFormatBc4UnormBlock = 139;
constexpr uint32_t kFormatBc4SnormBlock = 140;
constexpr uint32_t kFormatBc5UnormBlock = 141;
constexpr uint32_t kFormatBc5SnormBlock = 142;
constexpr uint32_t kFormatBc6hUfloatBlock = 143;
constexpr uint32_t kFormatBc6hSfloatBlock = 144;
constexpr uint32_t kFormatBc7UnormBlock = 145;
constexpr uint32_t kFormatBc7SrgbBlock = 146;
constexpr uint32_t kFormatD16Unorm = 124;
constexpr uint32_t kFormatD32Float = 126;
constexpr uint32_t kFormatD24UnormS8Uint = 129;
constexpr uint32_t kFormatD32S8Float = 130;

// VkImageType / VkImageTiling / VkImageUsageFlagBits.
constexpr uint32_t kImageType2D = 1;
constexpr uint32_t kImageType3D = 2;
constexpr uint32_t kImageTilingOptimal = 0;
constexpr uint32_t kImageTilingLinear = 1;
constexpr uint32_t kImageUsageTransferSrcBit = 0x00000001u;
constexpr uint32_t kImageUsageTransferDstBit = 0x00000002u;
constexpr uint32_t kImageUsageSampledBit = 0x00000004u;
constexpr uint32_t kImageUsageStorageBit = 0x00000008u;
// These two are one bit apart and were written the other way round for a
// while, so a colour target was created as a depth target and a depth target as
// a colour target. The values are the specification's.
constexpr uint32_t kImageUsageColorAttachmentBit = 0x00000010u;
constexpr uint32_t kImageUsageDepthStencilAttachmentBit = 0x00000020u;
constexpr uint32_t kImageUsageInputAttachmentBit = 0x00000080u;

// VkShaderStageFlagBits.
constexpr uint32_t kShaderStageVertexBit = 0x00000001u;
constexpr uint32_t kShaderStageTessellationControlBit = 0x00000002u;
constexpr uint32_t kShaderStageTessellationEvaluationBit = 0x00000004u;
constexpr uint32_t kShaderStageGeometryBit = 0x00000008u;
constexpr uint32_t kShaderStageFragmentBit = 0x00000010u;
constexpr uint32_t kShaderStageComputeBit = 0x00000020u;
// Stage F60: VK_EXT_mesh_shader's task and mesh stages.
constexpr uint32_t kShaderStageTaskBit = 0x00000040u;
constexpr uint32_t kShaderStageMeshBit = 0x00000080u;
constexpr uint32_t kShaderStageAllGraphics = 0x0000001Fu;

// VkPipelineStageFlagBits.
//
// These are the specification's values, in the specification's order. They
// were once written one bit low from the vertex stage down (the draw-indirect
// and vertex-input bits were left out of the sequence), which put a barrier's
// vertex, fragment and early/late-test scopes on their neighbours; every value
// here is now the published one, and `kPipelineStageAllGraphicsBit` is the
// union the specification gives it, so a scope check by mask keeps working.
constexpr uint32_t kPipelineStageTopOfPipeBit = 0x00000001u;
constexpr uint32_t kPipelineStageDrawIndirectBit = 0x00000002u;
constexpr uint32_t kPipelineStageVertexInputBit = 0x00000004u;
constexpr uint32_t kPipelineStageVertexShaderBit = 0x00000008u;
constexpr uint32_t kPipelineStageTessellationControlShaderBit = 0x00000010u;
constexpr uint32_t kPipelineStageTessellationEvaluationShaderBit = 0x00000020u;
constexpr uint32_t kPipelineStageGeometryShaderBit = 0x00000040u;
constexpr uint32_t kPipelineStageFragmentShaderBit = 0x00000080u;
constexpr uint32_t kPipelineStageEarlyFragmentTestsBit = 0x00000100u;
constexpr uint32_t kPipelineStageLateFragmentTestsBit = 0x00000200u;
constexpr uint32_t kPipelineStageColorAttachmentOutputBit = 0x00000400u;
constexpr uint32_t kPipelineStageComputeShaderBit = 0x00000800u;
constexpr uint32_t kPipelineStageTransferBit = 0x00001000u;
constexpr uint32_t kPipelineStageBottomOfPipeBit = 0x00002000u;
constexpr uint32_t kPipelineStageHostBit = 0x00004000u;
constexpr uint32_t kPipelineStageAllGraphicsBit = 0x00008000u;
constexpr uint32_t kPipelineStageAllCommandsBit = 0x00010000u;
// VK_EXT_mesh_shader adds the two task/mesh stages past the core list.  They
// are 0x00080000 and 0x00100000, not the shader-stage bits that carry the same
// names (VK_SHADER_STAGE_TASK_BIT_EXT is 0x40 and VK_SHADER_STAGE_MESH_BIT_EXT
// is 0x80): the two sets are numbered apart.  These two started out as the
// shader-stage values, so a mesh scope ordered the geometry and fragment stages
// and the pipeline stages the extension defines were never named at all.
constexpr uint32_t kPipelineStageTaskShaderBitExt = 0x00080000u;
constexpr uint32_t kPipelineStageMeshShaderBitExt = 0x00100000u;

// VkAccessFlagBits.
constexpr uint32_t kAccessIndirectCommandReadBit = 0x00000001u;
constexpr uint32_t kAccessIndexReadBit = 0x00000002u;
constexpr uint32_t kAccessVertexAttributeReadBit = 0x00000004u;
constexpr uint32_t kAccessUniformReadBit = 0x00000008u;
constexpr uint32_t kAccessInputAttachmentReadBit = 0x00000010u;
constexpr uint32_t kAccessShaderReadBit = 0x00000020u;
constexpr uint32_t kAccessShaderWriteBit = 0x00000040u;
constexpr uint32_t kAccessColorAttachmentReadBit = 0x00000080u;
constexpr uint32_t kAccessColorAttachmentWriteBit = 0x00000100u;
constexpr uint32_t kAccessDepthStencilAttachmentReadBit = 0x00000200u;
constexpr uint32_t kAccessDepthStencilAttachmentWriteBit = 0x00000400u;
constexpr uint32_t kAccessTransferReadBit = 0x00000800u;
constexpr uint32_t kAccessTransferWriteBit = 0x00001000u;
constexpr uint32_t kAccessHostReadBit = 0x00002000u;
constexpr uint32_t kAccessHostWriteBit = 0x00004000u;
constexpr uint32_t kAccessMemoryReadBit = 0x00008000u;
constexpr uint32_t kAccessMemoryWriteBit = 0x00010000u;

// VkDescriptorType.
constexpr uint32_t kDescriptorTypeSampler = 0;
constexpr uint32_t kDescriptorTypeCombinedImageSampler = 1;
constexpr uint32_t kDescriptorTypeSampledImage = 2;
constexpr uint32_t kDescriptorTypeStorageImage = 3;
constexpr uint32_t kDescriptorTypeUniformBuffer = 6;
constexpr uint32_t kDescriptorTypeStorageBuffer = 7;
constexpr uint32_t kDescriptorTypeUniformBufferDynamic = 8;
constexpr uint32_t kDescriptorTypeStorageBufferDynamic = 9;
constexpr uint32_t kDescriptorTypeInputAttachment = 10;

// VkPrimitiveTopology.
constexpr uint32_t kPrimitiveTopologyPointList = 0;
constexpr uint32_t kPrimitiveTopologyLineList = 1;
constexpr uint32_t kPrimitiveTopologyLineStrip = 2;
constexpr uint32_t kPrimitiveTopologyTriangleList = 3;
constexpr uint32_t kPrimitiveTopologyTriangleStrip = 4;
constexpr uint32_t kPrimitiveTopologyTriangleFan = 5;

// VkBlendFactor / VkBlendOp.
constexpr uint32_t kBlendFactorZero = 0;
constexpr uint32_t kBlendFactorOne = 1;
constexpr uint32_t kBlendFactorSrcColor = 2;
constexpr uint32_t kBlendFactorOneMinusSrcColor = 3;
constexpr uint32_t kBlendFactorDstColor = 4;
constexpr uint32_t kBlendFactorOneMinusDstColor = 5;
constexpr uint32_t kBlendFactorSrcAlpha = 6;
constexpr uint32_t kBlendFactorOneMinusSrcAlpha = 7;
constexpr uint32_t kBlendFactorDstAlpha = 8;
constexpr uint32_t kBlendFactorOneMinusDstAlpha = 9;
constexpr uint32_t kBlendFactorConstantColor = 10;
constexpr uint32_t kBlendFactorOneMinusConstantColor = 11;
constexpr uint32_t kBlendFactorConstantAlpha = 12;
constexpr uint32_t kBlendFactorOneMinusConstantAlpha = 13;
constexpr uint32_t kBlendFactorSrcAlphaSaturate = 14;
constexpr uint32_t kBlendOpAdd = 0;
constexpr uint32_t kBlendOpSubtract = 1;
constexpr uint32_t kBlendOpReverseSubtract = 2;
constexpr uint32_t kBlendOpMin = 3;
constexpr uint32_t kBlendOpMax = 4;

// VkCompareOp.
constexpr uint32_t kCompareOpNever = 0;
constexpr uint32_t kCompareOpLess = 1;
constexpr uint32_t kCompareOpEqual = 2;
constexpr uint32_t kCompareOpLessOrEqual = 3;
constexpr uint32_t kCompareOpGreater = 4;
constexpr uint32_t kCompareOpNotEqual = 5;
constexpr uint32_t kCompareOpGreaterOrEqual = 6;
constexpr uint32_t kCompareOpAlways = 7;

// VkImageLayout.
constexpr uint32_t kImageLayoutUndefined = 0;
constexpr uint32_t kImageLayoutGeneral = 1;
constexpr uint32_t kImageLayoutColorAttachmentOptimal = 2;
constexpr uint32_t kImageLayoutDepthStencilAttachmentOptimal = 3;
constexpr uint32_t kImageLayoutShaderReadOnlyOptimal = 5;
constexpr uint32_t kImageLayoutTransferSrcOptimal = 6;
constexpr uint32_t kImageLayoutTransferDstOptimal = 7;
constexpr uint32_t kImageLayoutPresentSrcKHR = 1000001002u;

// VkDynamicState.
constexpr uint32_t kDynamicStateViewport = 0;
constexpr uint32_t kDynamicStateScissor = 1;
constexpr uint32_t kDynamicStateLineWidth = 2;
constexpr uint32_t kDynamicStateDepthBias = 3;

// The console's D3D12 resource states.
enum class ResourceState : uint32_t {
    kCommon = 0,
    kVertexAndIndexBuffer = 1,
    kUnorderedAccess = 2,
    kDepthWrite = 3,
    kDepthRead = 4,
    kNonPixelShaderResource = 5,
    kPixelShaderResource = 6,
    kStreamOut = 7,
    kIndirectArgument = 8,
    kCopyDest = 9,
    kCopySource = 10,
    kResolveDest = 11,
    kResolveSource = 12,
    kPresent = 13,
    kGenericRead = 14,
};

// The console's D3D12 descriptor kinds.
enum class DescriptorKind : uint32_t {
    kNone = 0,
    kConstantBuffer = 1,
    kConstantBufferView = 2,
    kShaderResource = 3,
    kUnorderedAccessView = 4,
    kSampler = 5,
    kInputAttachment = 6,
};

// The console's D3D12 primitive topologies.
enum class PrimitiveTopology : uint32_t {
    kUndefined = 0,
    kPointList = 1,
    kLineList = 2,
    kLineStrip = 3,
    kTriangleList = 4,
    kTriangleStrip = 5,
    kTriangleFan = 6,
};

// The console's D3D12 comparison functions.
enum class CompareFunction : uint32_t {
    kNever = 1,
    kLess = 2,
    kEqual = 3,
    kLessOrEqual = 4,
    kGreater = 5,
    kNotEqual = 6,
    kGreaterOrEqual = 7,
    kAlways = 8,
};

// The console's D3D12 blend operations.
enum class BlendOperation : uint32_t {
    kAdd = 1,
    kSubtract = 2,
    kReverseSubtract = 3,
    kMin = 4,
    kMax = 5,
};

// The console's D3D12 blend factors.
enum class BlendFactor : uint32_t {
    kZero = 1,
    kOne = 2,
    kSrcColor = 3,
    kInverseSrcColor = 4,
    kSrcAlpha = 5,
    kInverseSrcAlpha = 6,
    kDestColor = 7,
    kInverseDestColor = 8,
    kDestAlpha = 9,
    kInverseDestAlpha = 10,
    kSrcAlphaSaturate = 11,
    kBlendFactor = 12,
    kInverseBlendFactor = 13,
    kSrc1Color = 14,
    kInverseSrc1Color = 15,
    kSrc1Alpha = 16,
    kInverseSrc1Alpha = 17,
};

// The console's D3D12 vertex formats (the subset the translation knows).
enum class VertexFormat : uint32_t {
    kUndefined = 0,
    kR32G32B32A32Float = 2,
    kR32G32B32A32UInt = 3,
    kR32G32B32A32Sint = 4,
    kR32G32B32Float = 5,
    kR16G16B16A16Float = 10,
    kR16G16B16A16UInt = 11,
    kR16G16B16A16Sint = 12,
    kR16G16B16Float = 13,
    kR10G10B10A2Unorm = 24,
    kR11G11B10Float = 26,
    kR8G8B8A8Unorm = 28,
    kR8G8B8A8UInt = 29,
    kR8G8B8A8Snorm = 30,
    kR16G16Float = 32,
    kR16G16Unorm = 34,
    kR16G16Snorm = 35,
    kR16G16UInt = 36,
    kR16Unorm = 40,
    kR16Uint = 41,
    kR16Sfloat = 42,
    kR8Unorm = 27,
};

// The barrier a resource transition becomes.
struct Barrier {
    // The VkPipelineStageFlagBits of the source and of the destination.
    uint32_t src_stage = 0;
    // The VkAccessFlagBits of the source and of the destination.
    uint32_t src_access = 0;
    uint32_t dst_stage = 0;
    uint32_t dst_access = 0;
    // Whether the barrier is an image barrier (a texture) or a memory
    // barrier (a buffer).
    bool image = false;
    // The old and the new layout of an image.
    uint32_t old_layout = kImageLayoutUndefined;
    uint32_t new_layout = kImageLayoutUndefined;
};

// The barrier of a D3D12 resource transition.  `is_depth` tells a depth
// stencil resource from a colour one, `is_image` a texture from a buffer.
Barrier TranslateTransition(ResourceState before, ResourceState after, bool is_depth = false,
                            bool is_image = false);

// The layout a D3D12 resource state maps to in Vulkan.
uint32_t TranslateImageLayout(ResourceState state, bool is_depth);

// The access flags a D3D12 resource state maps to.
uint32_t TranslateAccess(ResourceState state);

// The pipeline stages a D3D12 resource state maps to.
uint32_t TranslateStage(ResourceState state);

// The Vulkan descriptor type of a console descriptor kind.
uint32_t TranslateDescriptorType(DescriptorKind kind);

// The Vulkan topology of a console primitive topology.
uint32_t TranslateTopology(PrimitiveTopology topology);

// The Vulkan compare op of a console comparison function.
uint32_t TranslateCompareOp(CompareFunction function);

// The Vulkan blend op of a console blend operation.
uint32_t TranslateBlendOp(BlendOperation operation);

// The Vulkan blend factor of a console blend factor.
uint32_t TranslateBlendFactor(BlendFactor factor);

// The Vulkan format of a console vertex format.
uint32_t TranslateVertexFormat(VertexFormat format);

// The size in bytes of a console vertex format.
uint32_t TranslateVertexFormatSize(VertexFormat format);

// The number of components of a console vertex format.
uint32_t TranslateVertexFormatComponents(VertexFormat format);

// The Vulkan format of a console resource format (the depth-stencil and
// the colour formats the console uses for its render targets).
uint32_t TranslateResourceFormat(uint32_t d3d12_format, bool is_depth);

// The image usage flags of a console swap chain.
uint32_t TranslateSwapchainUsage(uint32_t buffer_count, bool allow_srgb);

// The presentation mode of a console swap effect: the FIFO mode always
// exists, the others need the extensions.
const char* TranslatePresentMode(uint32_t swap_effect, bool* out_uses_ma);

// The number of images the console's swap chain has.
uint32_t TranslateSwapchainImageCount(uint32_t buffer_count);

}  // namespace vk
}  // namespace blackwall::gpu
