// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The live present a synthetic bring-up title runs on the Vulkan backend.
//
// `VulkanBackend::PresentTranslatedFrame` presents a frame that is already
// translated. Something has to record that frame, and a title records it
// through D3D12.X, so this module is the D3D12.X side of the present path: the
// console's own call sequence (`SetPipelineState` then `DrawIndexedInstanced`)
// for the bring-up triangle, translated by `gpu::bridge` and presented on the
// window the caller hands over. It is the Vulkan counterpart of the D3D12
// raster `D3D12Backend::RenderTestTriangle` draws, and it is what proves the
// present path end to end without a retail title.
//
// What it is not: a title's own command list. The shim does not record a
// title's recorded lists into a capture yet, so the frame here is this
// repository's, and the honest limit is stated in docs/TIER3_PROGRESS.md.

#include <cstdint>
#include <memory>

#include "blackwall/core/status.h"
#include "blackwall/gpu/vulkan_backend.h"

namespace blackwall::gpu::present {

// What the bring-up frame is: the render area and the clear it starts from. The
// fragment stage writes opaque green, and its module is what carries that
// colour: the shader module is not compiled here (the project has no shader
// compiler), so the colour is a property of the module below rather than of this
// description.
struct BringUpFrameDesc {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t color_format = vk::kFormatR8G8B8A8Unorm;
    float clear_color[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    // Issue #1006: request HDR10/PQ on a surface that offers it; a surface
    // without HDR10 support stays in the sRGB fallback.
    bool hdr10 = false;
};

// One window's present path, created once and presented once per frame.
//
// The objects it owns (the swap chain, the pipeline, the readback buffer) belong
// to the backend it was initialized with, so it has to be destroyed before that
// backend is.
class BringUpPresenter {
public:
    BringUpPresenter();
    ~BringUpPresenter();

    BringUpPresenter(const BringUpPresenter&) = delete;
    BringUpPresenter& operator=(const BringUpPresenter&) = delete;

    // Creates the swap chain on `window`, the pipeline that draws the triangle
    // and the buffer the presented image is read back through.
    Status Initialize(VulkanBackend& backend, const BringUpFrameDesc& desc, void* window);

    // Records the bring-up frame, presents it, and hashes the texels the frame
    // left in the presented image. `out_translated_commands` (optional) is how
    // many Vulkan commands the D3D12.X frame became.
    Status Present(VulkanBackend& backend, uint64_t* out_pixel_hash,
                   uint32_t* out_translated_commands);

    bool IsInitialized() const noexcept;
    uint32_t Width() const noexcept;
    uint32_t Height() const noexcept;
    uint32_t FrameCount() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace blackwall::gpu::present
