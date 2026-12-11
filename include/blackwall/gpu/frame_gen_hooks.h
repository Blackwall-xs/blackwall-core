// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// F79: the host-side render-pass hooks a frame's post-render work runs through.
//
// A frame that is upscaled or frame-generated is built from four planes the 3D
// pass leaves behind - the render-resolution colour, its depth, the motion
// vectors, and the backbuffer those are resolved into - plus the one plane the
// UI owns. The hook chain below is the contract between the runner and whatever
// runs those passes: FidelityFX FSR (src/shims/ffx_upscaler_shim.cpp), a vendor
// upscaler a host plugs in, or the runner's own motion-vector frame generation.
// A pass receives exactly the planes its kind may touch, so the passes that
// interpolate or resolve always see the HUD-less backbuffer and the HUD's own
// plane reaches only the composite that runs last - which is what keeps UI
// overlays from being upscaled, interpolated or smeared along with the frame.
//
// The chain holds no device state: a resource is an opaque object pointer, a
// size, the resource state it is in and the byte offset of the plane inside it,
// so the same interface serves D3D12 resources, backend images and CPU buffers.
// One chain is one frame; a new frame binds its planes anew.

#ifndef BLACKWALL_GPU_FRAME_GEN_HOOKS_H
#define BLACKWALL_GPU_FRAME_GEN_HOOKS_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace blackwall::gpu {

// The planes a frame's post-render passes read or write. A frame binds at most
// one of each: a second binding of a kind replaces the first, because a plane
// is bound once per frame and a resize rebinds it.
enum class FrameResourceKind : uint8_t {
    Color = 0,         // the render-resolution RGBA8 the 3D pass wrote
    Depth = 1,         // render-resolution depth, 0 at the near plane, 1 at the far
    MotionVectors = 2, // render-resolution, two floats per pixel
    Output = 3,        // the backbuffer the passes resolve into, HUD-less
    HudLayer = 4,      // the UI's own plane, composited after generation
};

struct FrameResource {
    void* object = nullptr;       // ID3D12Resource*, a backend image, a CPU buffer
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t state = 0;           // D3D12_RESOURCE_STATES the resource is in, 0 when none
    uint64_t offset = 0;          // byte offset of the plane inside the resource
    FrameResourceKind kind = FrameResourceKind::Color;
};

// The three passes a frame runs after its 3D work, in the order a frame runs
// them.
enum class FramePassKind : uint8_t {
    Upscale = 0,        // FidelityFX FSR or a vendor upscaler
    FrameGeneration = 1, // motion-vector interpolation into the slots between frames
    HudComposite = 2,   // the UI over the finished frame
};

// The planes one pass may touch. The HUD plane is null for the first two: it
// reaches only the composite, which is the HUD-less plane separation the
// interface exists to hold.
struct FramePassInputs {
    const FrameResource* color = nullptr;
    const FrameResource* depth = nullptr;
    const FrameResource* motion_vectors = nullptr;
    const FrameResource* output = nullptr;
    const FrameResource* hud = nullptr;
};

class FrameHookChain {
public:
    // One pluggable pass implementation. Answers false when the pass failed,
    // which stops the chain: a frame whose upscale failed must not be
    // frame-generated on top of.
    using HookFn = std::function<bool(const FramePassInputs&)>;

    // Binds one of the frame's planes. Refuses a null object or a plane with
    // no extent; a binding of a kind already bound replaces it.
    bool Bind(const FrameResource& resource);
    // The plane of that kind this frame has bound, or null.
    const FrameResource* Find(FrameResourceKind kind) const;

    // Registers a hook on a pass, appended after the ones already there.
    // Refuses an empty function.
    bool AddHook(FramePassKind pass, HookFn hook);
    size_t HookCount(FramePassKind pass) const;

    // The planes that pass may touch.
    FramePassInputs Inputs(FramePassKind pass) const;

    // Runs a pass's hooks in registration order, handing each the pass's
    // inputs, and stops at the first refusal. Answers true only when at least
    // one hook ran and every one that ran answered true.
    bool Run(FramePassKind pass);

    // Drops every binding and hook: the chain is one frame's, and a new frame
    // starts empty.
    void Clear();

private:
    static constexpr size_t kKindCount = 5;
    static constexpr size_t kPassCount = 3;

    FrameResource resources_[kKindCount] = {};
    bool bound_[kKindCount] = {};
    std::vector<HookFn> hooks_[kPassCount];
};

}  // namespace blackwall::gpu

#endif  // BLACKWALL_GPU_FRAME_GEN_HOOKS_H
