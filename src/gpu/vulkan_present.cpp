// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/vulkan_present.h"

#include <cstring>
#include <vector>

#include "blackwall/gpu/frame_capture.h"
#include "blackwall/gpu/vulkan_bridge.h"

namespace blackwall::gpu::present {
namespace {

// The shader binaries. The project carries no shader compiler, so the two
// stages are carried here as SPIR-V words: the vertex stage emits an oversized
// triangle over the whole clip area from the vertex index alone (no vertex
// buffer), and the fragment stage writes opaque green into the attachment. They
// are the modules `test_vulkan_backend` and `test_vulkan_bridge` draw with.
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

// FNV-1a over the texels the frame left in the presented image. One number is
// enough here: the test knows the two colours the image can hold, and a hash
// that changes with the frame is what a wrong draw or a missing draw breaks.
uint64_t Fnv1a(const uint8_t* bytes, size_t size) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t index = 0; index < size; ++index) {
        hash ^= bytes[index];
        hash *= 0x100000001b3ull;
    }
    return hash;
}

// VK_BUFFER_USAGE_INDEX_BUFFER_BIT. The project carries no Vulkan headers, so
// the specification's value is spelled out where it is used.
constexpr uint32_t kBufferUsageIndexBit = 0x00000040u;

}  // namespace

struct BringUpPresenter::Impl {
    VulkanBackend::Swapchain chain;
    VulkanBackend::DescriptorSetLayout layout;
    VulkanBackend::Pipeline pipeline;
    // The triangle is drawn indexed, as the console draws it, so the frame names
    // the three indices the vertex stage builds its corners from.
    VulkanBackend::Buffer index_buffer;
    VulkanBackend::Buffer readback;
    BringUpFrameDesc desc;
    uint32_t frames = 0;
    bool initialized = false;
};

BringUpPresenter::BringUpPresenter() : impl_(std::make_unique<Impl>()) {}
BringUpPresenter::~BringUpPresenter() = default;

Status BringUpPresenter::Initialize(VulkanBackend& backend, const BringUpFrameDesc& desc,
                                    void* window) {
    if (impl_->initialized) {
        return Status::Error(StatusCode::InvalidArgument, "the presenter is already initialized");
    }
    if (!backend.IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    if (desc.width == 0 || desc.height == 0) {
        return Status::Error(StatusCode::InvalidArgument, "the present target has no area");
    }
    if (!backend.SupportsPresentation()) {
        return Status::Error(StatusCode::DeviceError,
                             "the host has no swap chain extension to present with");
    }
    if (!backend.SupportsRenderPasses()) {
        return Status::Error(StatusCode::DeviceError,
                             "the device has no dynamic rendering, which the present records into");
    }
    if (!window) {
        return Status::Error(StatusCode::InvalidArgument, "the present target has no window");
    }

    VulkanBackend::SwapchainDesc chain_desc;
    chain_desc.window = window;
    chain_desc.width = desc.width;
    chain_desc.height = desc.height;
    chain_desc.buffer_count = 2;
    chain_desc.format = desc.color_format;
    chain_desc.swap_effect = 4;
    chain_desc.hdr10 = desc.hdr10;
    Status st = backend.CreateSwapchain(chain_desc, impl_->chain);
    if (!st.ok()) {
        return st;
    }

    // The frame's pipeline layout declares no binding: the bring-up triangle
    // reads nothing, which is what keeps the present path independent of the
    // descriptor translation.
    const std::vector<VulkanBackend::DescriptorBinding> no_bindings;
    st = backend.CreateDescriptorSetLayout(no_bindings, impl_->layout);
    if (!st.ok()) {
        return st;
    }

    VulkanBackend::GraphicsPipelineDesc pipeline_desc;
    pipeline_desc.vertex_spirv.assign(kVertexSpirv,
                                      kVertexSpirv + sizeof(kVertexSpirv) / sizeof(uint32_t));
    pipeline_desc.fragment_spirv.assign(
        kFragmentSpirv, kFragmentSpirv + sizeof(kFragmentSpirv) / sizeof(uint32_t));
    pipeline_desc.vertex_binding_count = 0;
    pipeline_desc.topology = vk::kPrimitiveTopologyTriangleList;
    // The present target has no depth attachment, and a pipeline that tests
    // depth without one is refused by the driver.
    pipeline_desc.depth_test = false;
    pipeline_desc.depth_write = false;
    pipeline_desc.depth_format = vk::kFormatUndefined;
    pipeline_desc.dynamic_viewport = true;
    // Issue #1006: the pipeline and the present pass have to name the format
    // the swap chain settled on, which is HDR10/PQ when the surface offered it.
    pipeline_desc.color_format = impl_->chain.Format();
    st = backend.CreateGraphicsPipeline(pipeline_desc, impl_->layout, impl_->pipeline);
    if (!st.ok()) {
        return st;
    }

    VulkanBackend::BufferDesc index_desc;
    index_desc.size = 3u * sizeof(uint32_t);
    index_desc.usage = kBufferUsageIndexBit;
    index_desc.host_visible = true;
    index_desc.device_local = false;
    st = backend.CreateBuffer(index_desc, impl_->index_buffer);
    if (!st.ok()) {
        return st;
    }
    const uint32_t indices[3] = {0u, 1u, 2u};
    if (!impl_->index_buffer.Write(indices, sizeof(indices))) {
        return Status::Error(StatusCode::DeviceError, "the index buffer could not be written");
    }

    // The readback the presented image is copied into. The swap chain settles
    // the extent it actually got, so the buffer is sized from the chain rather
    // than from the request.
    VulkanBackend::BufferDesc readback_desc;
    const uint64_t bytes_per_pixel =
        impl_->chain.Format() == vk::kFormatR16G16B16A16Float ? 8u : 4u;
    readback_desc.size =
        static_cast<uint64_t>(impl_->chain.Width()) * impl_->chain.Height() * bytes_per_pixel;
    readback_desc.usage = 0;
    readback_desc.host_visible = true;
    readback_desc.device_local = false;
    st = backend.CreateBuffer(readback_desc, impl_->readback);
    if (!st.ok()) {
        return st;
    }

    impl_->desc = desc;
    impl_->initialized = true;
    return Status::Ok();
}

Status BringUpPresenter::Present(VulkanBackend& backend, uint64_t* out_pixel_hash,
                                 uint32_t* out_translated_commands) {
    if (!impl_->initialized) {
        return Status::Error(StatusCode::InvalidArgument, "the presenter was not initialized");
    }
    if (out_pixel_hash != nullptr) {
        *out_pixel_hash = 0;
    }
    if (out_translated_commands != nullptr) {
        *out_translated_commands = 0;
    }

    // The frame the console records: it selects its pipeline state and draws one
    // indexed triangle, which is the shortest stream a title's present can carry
    // and the one the bridge has a command for.
    capture::Recorder recorder;
    recorder.BeginFrame("vulkan-bringup-present", impl_->chain.Width(), impl_->chain.Height());
    recorder.SetClearColor(impl_->desc.clear_color[0], impl_->desc.clear_color[1],
                           impl_->desc.clear_color[2], impl_->desc.clear_color[3]);
    capture::PipelineSnapshot pipeline;
    pipeline.topology = vk::kPrimitiveTopologyTriangleList;
    const uint32_t pipeline_id = recorder.AddPipeline(pipeline);
    recorder.SetPipelineState(pipeline_id);
    recorder.DrawIndexedInstanced(3u, 1u, 0u, 0, 0u);
    recorder.Finish();

    bridge::Features features;
    const bridge::Translation translation = bridge::TranslateFrame(recorder.frame(), features);

    VulkanBackend::FrameObjects objects;
    objects.pipelines.emplace_back(pipeline_id, &impl_->pipeline);
    objects.index_buffer = &impl_->index_buffer;
    objects.index_32bit = true;

    VulkanBackend::PresentFrameDesc present;
    present.color_format = impl_->chain.Format();
    present.clear = true;
    for (uint32_t component = 0; component < 4; ++component) {
        present.clear_color[component] = impl_->desc.clear_color[component];
    }
    present.set_viewport = true;
    present.readback = &impl_->readback;

    const Status st = backend.PresentTranslatedFrame(translation, objects, impl_->chain, present,
                                                     nullptr);
    if (!st.ok()) {
        return st;
    }
    ++impl_->frames;
    if (out_translated_commands != nullptr) {
        *out_translated_commands = static_cast<uint32_t>(translation.commands.size());
    }

    if (out_pixel_hash != nullptr) {
        const auto* bytes = static_cast<const uint8_t*>(impl_->readback.Map());
        if (bytes == nullptr) {
            return Status::Error(StatusCode::DeviceError,
                                 "the presented image could not be read back");
        }
        const size_t size = static_cast<size_t>(impl_->readback.Size());
        *out_pixel_hash = Fnv1a(bytes, size);
        impl_->readback.Unmap();
    }
    return Status::Ok();
}

bool BringUpPresenter::IsInitialized() const noexcept { return impl_->initialized; }
uint32_t BringUpPresenter::Width() const noexcept { return impl_->chain.Width(); }
uint32_t BringUpPresenter::Height() const noexcept { return impl_->chain.Height(); }
uint32_t BringUpPresenter::FrameCount() const noexcept { return impl_->frames; }

}  // namespace blackwall::gpu::present
