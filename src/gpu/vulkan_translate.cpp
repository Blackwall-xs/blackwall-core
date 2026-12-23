// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/vulkan_translate.h"

namespace blackwall::gpu::vk {
namespace {

// The D3D12 swap effects.
constexpr uint32_t kSwapEffectFlipSequential = 3;
constexpr uint32_t kSwapEffectFlipDiscard = 4;
constexpr uint32_t kSwapEffectBuffer = 5;
constexpr uint32_t kSwapEffectBufferAndFlipSequential = 6;
constexpr uint32_t kSwapEffectBufferAndFlipDiscard = 7;

}  // namespace

uint32_t TranslateAccess(ResourceState state) {
    switch (state) {
        case ResourceState::kVertexAndIndexBuffer:
            return kAccessVertexAttributeReadBit | kAccessIndexReadBit;
        case ResourceState::kUnorderedAccess:
            return kAccessShaderReadBit | kAccessShaderWriteBit;
        case ResourceState::kDepthWrite:
            return kAccessDepthStencilAttachmentReadBit |
                   kAccessDepthStencilAttachmentWriteBit;
        case ResourceState::kDepthRead:
            return kAccessDepthStencilAttachmentReadBit;
        case ResourceState::kNonPixelShaderResource:
            return kAccessShaderReadBit;
        case ResourceState::kPixelShaderResource:
            return kAccessShaderReadBit;
        case ResourceState::kStreamOut:
            return kAccessShaderWriteBit | kAccessTransferWriteBit;
        case ResourceState::kIndirectArgument:
            return kAccessIndirectCommandReadBit;
        case ResourceState::kCopyDest:
            return kAccessTransferWriteBit;
        case ResourceState::kCopySource:
            return kAccessTransferReadBit;
        case ResourceState::kResolveDest:
            return kAccessColorAttachmentWriteBit | kAccessTransferWriteBit;
        case ResourceState::kResolveSource:
            return kAccessColorAttachmentReadBit | kAccessTransferReadBit;
        case ResourceState::kPresent:
            return 0;
        case ResourceState::kGenericRead:
            return kAccessShaderReadBit | kAccessTransferReadBit;
        case ResourceState::kCommon:
        default:
            return 0;
    }
}

uint32_t TranslateStage(ResourceState state) {
    switch (state) {
        case ResourceState::kVertexAndIndexBuffer:
            return kPipelineStageVertexShaderBit;
        case ResourceState::kUnorderedAccess:
            return kPipelineStageAllGraphicsBit;
        case ResourceState::kDepthWrite:
            return kPipelineStageEarlyFragmentTestsBit | kPipelineStageLateFragmentTestsBit;
        case ResourceState::kDepthRead:
            return kPipelineStageEarlyFragmentTestsBit | kPipelineStageLateFragmentTestsBit;
        case ResourceState::kNonPixelShaderResource:
            return kPipelineStageAllGraphicsBit;
        case ResourceState::kPixelShaderResource:
            return kPipelineStageFragmentShaderBit;
        case ResourceState::kStreamOut:
            return kPipelineStageTransferBit;
        case ResourceState::kIndirectArgument:
            return kPipelineStageDrawIndirectBit;
        case ResourceState::kCopyDest:
        case ResourceState::kCopySource:
        case ResourceState::kResolveDest:
        case ResourceState::kResolveSource:
            return kPipelineStageTransferBit;
        case ResourceState::kPresent:
            return kPipelineStageBottomOfPipeBit;
        case ResourceState::kGenericRead:
            return kPipelineStageAllCommandsBit;
        case ResourceState::kCommon:
        default:
            return kPipelineStageTopOfPipeBit;
    }
}

uint32_t TranslateImageLayout(ResourceState state, bool is_depth) {
    switch (state) {
        case ResourceState::kDepthWrite:
        case ResourceState::kDepthRead:
            return kImageLayoutDepthStencilAttachmentOptimal;
        case ResourceState::kUnorderedAccess:
            return kImageLayoutGeneral;
        case ResourceState::kNonPixelShaderResource:
        case ResourceState::kPixelShaderResource:
            return kImageLayoutShaderReadOnlyOptimal;
        case ResourceState::kCopyDest:
        case ResourceState::kResolveDest:
            return kImageLayoutTransferDstOptimal;
        case ResourceState::kCopySource:
        case ResourceState::kResolveSource:
            return kImageLayoutTransferSrcOptimal;
        case ResourceState::kPresent:
            return kImageLayoutPresentSrcKHR;
        case ResourceState::kCommon:
        default:
            // D3D12 COMMON is the general-purpose layout, not an attachment
            // layout: a resource in COMMON may be used by any stage without
            // assuming how it will be bound next.
            (void)is_depth;
            return kImageLayoutGeneral;
    }
}

Barrier TranslateTransition(ResourceState before, ResourceState after, bool is_depth, bool is_image) {
    Barrier barrier;
    barrier.src_stage = TranslateStage(before);
    barrier.src_access = TranslateAccess(before);
    barrier.dst_stage = TranslateStage(after);
    barrier.dst_access = TranslateAccess(after);
    barrier.image = is_image;
    if (is_image) {
        barrier.old_layout = TranslateImageLayout(before, is_depth);
        barrier.new_layout = TranslateImageLayout(after, is_depth);
    }
    return barrier;
}

uint32_t TranslateDescriptorType(DescriptorKind kind) {
    switch (kind) {
        case DescriptorKind::kSampler:
            return kDescriptorTypeSampler;
        case DescriptorKind::kShaderResource:
            return kDescriptorTypeCombinedImageSampler;
        case DescriptorKind::kUnorderedAccessView:
            return kDescriptorTypeStorageImage;
        case DescriptorKind::kConstantBuffer:
            return kDescriptorTypeUniformBuffer;
        case DescriptorKind::kConstantBufferView:
            return kDescriptorTypeStorageBuffer;
        case DescriptorKind::kInputAttachment:
            return kDescriptorTypeInputAttachment;
        case DescriptorKind::kNone:
        default:
            return kDescriptorTypeUniformBuffer;
    }
}

uint32_t TranslateTopology(PrimitiveTopology topology) {
    switch (topology) {
        case PrimitiveTopology::kPointList:
            return kPrimitiveTopologyPointList;
        case PrimitiveTopology::kLineList:
            return kPrimitiveTopologyLineList;
        case PrimitiveTopology::kLineStrip:
            return kPrimitiveTopologyLineStrip;
        case PrimitiveTopology::kTriangleList:
            return kPrimitiveTopologyTriangleList;
        case PrimitiveTopology::kTriangleStrip:
            return kPrimitiveTopologyTriangleStrip;
        case PrimitiveTopology::kTriangleFan:
            return kPrimitiveTopologyTriangleFan;
        case PrimitiveTopology::kUndefined:
        default:
            return kPrimitiveTopologyTriangleList;
    }
}

uint32_t TranslateCompareOp(CompareFunction function) {
    switch (function) {
        case CompareFunction::kNever:
            return kCompareOpNever;
        case CompareFunction::kLess:
            return kCompareOpLess;
        case CompareFunction::kEqual:
            return kCompareOpEqual;
        case CompareFunction::kLessOrEqual:
            return kCompareOpLessOrEqual;
        case CompareFunction::kGreater:
            return kCompareOpGreater;
        case CompareFunction::kNotEqual:
            return kCompareOpNotEqual;
        case CompareFunction::kGreaterOrEqual:
            return kCompareOpGreaterOrEqual;
        case CompareFunction::kAlways:
            return kCompareOpAlways;
        default:
            return kCompareOpAlways;
    }
}

uint32_t TranslateBlendOp(BlendOperation operation) {
    switch (operation) {
        case BlendOperation::kAdd:
            return kBlendOpAdd;
        case BlendOperation::kSubtract:
            return kBlendOpSubtract;
        case BlendOperation::kReverseSubtract:
            return kBlendOpReverseSubtract;
        case BlendOperation::kMin:
            return kBlendOpMin;
        case BlendOperation::kMax:
            return kBlendOpMax;
        default:
            return kBlendOpAdd;
    }
}

uint32_t TranslateBlendFactor(BlendFactor factor) {
    switch (factor) {
        case BlendFactor::kZero:
            return kBlendFactorZero;
        case BlendFactor::kOne:
            return kBlendFactorOne;
        case BlendFactor::kSrcColor:
            return kBlendFactorSrcColor;
        case BlendFactor::kInverseSrcColor:
            return kBlendFactorOneMinusSrcColor;
        case BlendFactor::kSrcAlpha:
            return kBlendFactorSrcAlpha;
        case BlendFactor::kInverseSrcAlpha:
            return kBlendFactorOneMinusSrcAlpha;
        case BlendFactor::kDestColor:
            return kBlendFactorDstColor;
        case BlendFactor::kInverseDestColor:
            return kBlendFactorOneMinusDstColor;
        case BlendFactor::kDestAlpha:
            return kBlendFactorDstAlpha;
        case BlendFactor::kInverseDestAlpha:
            return kBlendFactorOneMinusDstAlpha;
        case BlendFactor::kSrcAlphaSaturate:
            return kBlendFactorSrcAlphaSaturate;
        case BlendFactor::kBlendFactor:
            return kBlendFactorConstantColor;
        case BlendFactor::kInverseBlendFactor:
            return kBlendFactorOneMinusConstantColor;
        case BlendFactor::kSrc1Color:
            return kBlendFactorSrcColor;
        case BlendFactor::kInverseSrc1Color:
            return kBlendFactorOneMinusSrcColor;
        case BlendFactor::kSrc1Alpha:
            return kBlendFactorSrcAlpha;
        case BlendFactor::kInverseSrc1Alpha:
            return kBlendFactorOneMinusSrcAlpha;
        default:
            return kBlendFactorOne;
    }
}

uint32_t TranslateVertexFormat(VertexFormat format) {
    switch (format) {
        case VertexFormat::kR32G32B32A32Float:
            return kFormatR32G32B32A32Float;
        case VertexFormat::kR32G32B32A32UInt:
            return kFormatR32G32B32A32Uint;
        case VertexFormat::kR32G32B32A32Sint:
            return kFormatR32G32B32A32Sint;
        case VertexFormat::kR32G32B32Float:
            return kFormatR32G32B32Sfloat;
        case VertexFormat::kR16G16B16A16Float:
            return kFormatR16G16B16A16Float;
        case VertexFormat::kR16G16B16A16UInt:
            return kFormatR16G16B16A16Uint;
        case VertexFormat::kR16G16B16A16Sint:
            return kFormatR16G16B16A16Sint;
        case VertexFormat::kR16G16B16Float:
            return kFormatR16G16B16Sfloat;
        case VertexFormat::kR10G10B10A2Unorm:
            return kFormatR10G10B10A2Unorm;
        case VertexFormat::kR11G11B10Float:
            return kFormatR11G11B10Float;
        case VertexFormat::kR8G8B8A8Unorm:
            return kFormatR8G8B8A8Unorm;
        case VertexFormat::kR8G8B8A8UInt:
            return kFormatR8G8B8A8Uint;
        case VertexFormat::kR8G8B8A8Snorm:
            return kFormatR8G8B8A8Snorm;
        case VertexFormat::kR16G16Float:
            return kFormatR16G16Sfloat;
        case VertexFormat::kR16G16Unorm:
            return kFormatR16G16Unorm;
        case VertexFormat::kR16G16Snorm:
            return kFormatR16G16Snorm;
        case VertexFormat::kR16G16UInt:
            return kFormatR16G16Uint;
        case VertexFormat::kR16Unorm:
            return kFormatR16Unorm;
        case VertexFormat::kR16Uint:
            return kFormatR16Uint;
        case VertexFormat::kR16Sfloat:
            return kFormatR16Sfloat;
        case VertexFormat::kR8Unorm:
            return kFormatR8Unorm;
        case VertexFormat::kUndefined:
        default:
            return kFormatUndefined;
    }
}

uint32_t TranslateVertexFormatSize(VertexFormat format) {
    switch (format) {
        case VertexFormat::kR32G32B32A32Float:
        case VertexFormat::kR32G32B32A32UInt:
        case VertexFormat::kR32G32B32A32Sint:
            return 16;
        case VertexFormat::kR32G32B32Float:
            return 12;
        case VertexFormat::kR16G16B16A16Float:
        case VertexFormat::kR16G16B16A16UInt:
        case VertexFormat::kR16G16B16A16Sint:
        case VertexFormat::kR16G16B16Float:
            return 8;
        case VertexFormat::kR10G10B10A2Unorm:
            return 4;
        case VertexFormat::kR11G11B10Float:
            return 4;
        case VertexFormat::kR8G8B8A8Unorm:
        case VertexFormat::kR8G8B8A8UInt:
        case VertexFormat::kR8G8B8A8Snorm:
            return 4;
        case VertexFormat::kR16G16Float:
        case VertexFormat::kR16G16Unorm:
        case VertexFormat::kR16G16Snorm:
        case VertexFormat::kR16G16UInt:
            return 4;
        case VertexFormat::kR16Unorm:
        case VertexFormat::kR16Uint:
        case VertexFormat::kR16Sfloat:
            return 2;
        case VertexFormat::kR8Unorm:
            return 1;
        case VertexFormat::kUndefined:
        default:
            return 0;
    }
}

uint32_t TranslateVertexFormatComponents(VertexFormat format) {
    switch (format) {
        case VertexFormat::kR32G32B32A32Float:
        case VertexFormat::kR32G32B32A32UInt:
        case VertexFormat::kR32G32B32A32Sint:
        case VertexFormat::kR16G16B16A16Float:
        case VertexFormat::kR16G16B16A16UInt:
        case VertexFormat::kR16G16B16A16Sint:
        case VertexFormat::kR8G8B8A8Unorm:
        case VertexFormat::kR8G8B8A8UInt:
        case VertexFormat::kR8G8B8A8Snorm:
        case VertexFormat::kR10G10B10A2Unorm:
            return 4;
        case VertexFormat::kR32G32B32Float:
        case VertexFormat::kR16G16B16Float:
        case VertexFormat::kR11G11B10Float:
            return 3;
        case VertexFormat::kR16G16Float:
        case VertexFormat::kR16G16Unorm:
        case VertexFormat::kR16G16Snorm:
        case VertexFormat::kR16G16UInt:
            return 2;
        case VertexFormat::kR16Unorm:
        case VertexFormat::kR16Uint:
        case VertexFormat::kR16Sfloat:
            return 1;
        case VertexFormat::kR8Unorm:
            return 1;
        case VertexFormat::kUndefined:
        default:
            return 0;
    }
}

uint32_t TranslateResourceFormat(uint32_t d3d12_format, bool is_depth) {
    if (is_depth) {
        switch (d3d12_format) {
            case 55:  // DXGI_FORMAT_D16_UNORM
                return kFormatD16Unorm;
            case 40:  // DXGI_FORMAT_D32_FLOAT
                return kFormatD32Float;
            case 45:  // DXGI_FORMAT_D24_UNORM_S8_UINT
                return kFormatD24UnormS8Uint;
            case 20:  // DXGI_FORMAT_D32_FLOAT_S8X24_UINT
                return kFormatD32S8Float;
            default:
                return kFormatUndefined;
        }
    }
    switch (d3d12_format) {
        case 2:   // DXGI_FORMAT_R32G32B32A32_FLOAT
            return kFormatR32G32B32A32Float;
        case 10:  // DXGI_FORMAT_R16G16B16A16_FLOAT
            return kFormatR16G16B16A16Float;
        case 24:  // DXGI_FORMAT_R10G10B10A2_UNORM
            return kFormatR10G10B10A2Unorm;
        case 26:  // DXGI_FORMAT_R11G11B10_FLOAT
            return kFormatR11G11B10Float;
        case 28:  // DXGI_FORMAT_R8G8B8A8_UNORM
            return kFormatR8G8B8A8Unorm;
        case 29:  // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
            return kFormatR8G8B8A8Srgb;
        case 34:  // DXGI_FORMAT_R16G16_FLOAT
            return kFormatR16G16Sfloat;
        case 41:  // DXGI_FORMAT_R32_FLOAT
            return kFormatR32Sfloat;
        case 71:  // DXGI_FORMAT_BC1_UNORM
            return kFormatBc1RgbaUnormBlock;
        case 72:  // DXGI_FORMAT_BC1_UNORM_SRGB
            return kFormatBc1RgbaSrgbBlock;
        case 74:  // DXGI_FORMAT_BC2_UNORM
            return kFormatBc2UnormBlock;
        case 75:  // DXGI_FORMAT_BC2_UNORM_SRGB
            return kFormatBc2SrgbBlock;
        case 77:  // DXGI_FORMAT_BC3_UNORM
            return kFormatBc3UnormBlock;
        case 78:  // DXGI_FORMAT_BC3_UNORM_SRGB
            return kFormatBc3SrgbBlock;
        case 80:  // DXGI_FORMAT_BC4_UNORM
            return kFormatBc4UnormBlock;
        case 81:  // DXGI_FORMAT_BC4_SNORM
            return kFormatBc4SnormBlock;
        case 83:  // DXGI_FORMAT_BC5_UNORM
            return kFormatBc5UnormBlock;
        case 84:  // DXGI_FORMAT_BC5_SNORM
            return kFormatBc5SnormBlock;
        case 87:  // DXGI_FORMAT_B8G8R8A8_UNORM
            return kFormatB8G8R8A8Unorm;
        case 91:  // DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
            return kFormatB8G8R8A8Srgb;
        case 95:  // DXGI_FORMAT_BC6H_UF16
            return kFormatBc6hUfloatBlock;
        case 96:  // DXGI_FORMAT_BC6H_SF16
            return kFormatBc6hSfloatBlock;
        case 98:  // DXGI_FORMAT_BC7_UNORM
            return kFormatBc7UnormBlock;
        case 99:  // DXGI_FORMAT_BC7_UNORM_SRGB
            return kFormatBc7SrgbBlock;
        default:
            return kFormatUndefined;
    }
}

uint32_t TranslateSwapchainUsage(uint32_t buffer_count, bool allow_srgb) {
    uint32_t usage = kImageUsageColorAttachmentBit | kImageUsageTransferDstBit |
                     kImageUsageTransferSrcBit;
    if (buffer_count > 1) {
        usage |= kImageUsageTransferSrcBit;
    }
    (void)allow_srgb;
    return usage;
}

const char* TranslatePresentMode(uint32_t swap_effect, bool* out_uses_ma) {
    bool uses_ma = false;
    const char* mode = "VK_PRESENT_MODE_FIFO_KHR";
    switch (swap_effect) {
        case kSwapEffectFlipSequential:
        case kSwapEffectFlipDiscard:
            // The flip modes need VK_KHR_present_mode_fifo_relaxed only for
            // the relaxed FIFO; the strict FIFO is the core mode.
            mode = "VK_PRESENT_MODE_FIFO_KHR";
            break;
        case kSwapEffectBuffer:
        case kSwapEffectBufferAndFlipSequential:
        case kSwapEffectBufferAndFlipDiscard:
            mode = "VK_PRESENT_MODE_MAILBOX_KHR";
            uses_ma = true;
            break;
        default:
            mode = "VK_PRESENT_MODE_FIFO_KHR";
            break;
    }
    if (out_uses_ma) {
        *out_uses_ma = uses_ma;
    }
    return mode;
}

uint32_t TranslateSwapchainImageCount(uint32_t buffer_count) {
    // The console's swap chains have two or three buffers; Vulkan wants at
    // least two (the FIFO mode needs an odd count to alternate).
    if (buffer_count < 2) {
        return 2;
    }
    if (buffer_count > 8) {
        return 8;
    }
    return buffer_count;
}

}  // namespace blackwall::gpu::vk
