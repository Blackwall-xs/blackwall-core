// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/frame_gen_hooks.h"

namespace blackwall::gpu {
namespace {

size_t KindIndex(FrameResourceKind kind) { return static_cast<size_t>(kind); }

size_t PassIndex(FramePassKind pass) { return static_cast<size_t>(pass); }

}  // namespace

bool FrameHookChain::Bind(const FrameResource& resource) {
    if (!resource.object || resource.width == 0 || resource.height == 0) return false;
    const size_t index = KindIndex(resource.kind);
    resources_[index] = resource;
    bound_[index] = true;
    return true;
}

const FrameResource* FrameHookChain::Find(FrameResourceKind kind) const {
    const size_t index = KindIndex(kind);
    return bound_[index] ? &resources_[index] : nullptr;
}

bool FrameHookChain::AddHook(FramePassKind pass, HookFn hook) {
    if (!hook) return false;
    hooks_[PassIndex(pass)].push_back(std::move(hook));
    return true;
}

size_t FrameHookChain::HookCount(FramePassKind pass) const {
    return hooks_[PassIndex(pass)].size();
}

FramePassInputs FrameHookChain::Inputs(FramePassKind pass) const {
    FramePassInputs inputs{};
    switch (pass) {
        case FramePassKind::Upscale:
            // The upscaler resolves the render-resolution colour into the
            // HUD-less backbuffer, guided by depth and motion vectors.
            inputs.color = Find(FrameResourceKind::Color);
            inputs.depth = Find(FrameResourceKind::Depth);
            inputs.motion_vectors = Find(FrameResourceKind::MotionVectors);
            inputs.output = Find(FrameResourceKind::Output);
            break;
        case FramePassKind::FrameGeneration:
            // The generator interpolates the colour along the motion vectors
            // into the backbuffer, with depth for disocclusion. The HUD plane
            // is not among its inputs: an interpolated UI is a smeared UI.
            inputs.color = Find(FrameResourceKind::Color);
            inputs.depth = Find(FrameResourceKind::Depth);
            inputs.motion_vectors = Find(FrameResourceKind::MotionVectors);
            inputs.output = Find(FrameResourceKind::Output);
            break;
        case FramePassKind::HudComposite:
            // The composite is the only pass the HUD's own plane reaches, and
            // it runs over the finished frame rather than over a plane a
            // generate pass may still rewrite.
            inputs.output = Find(FrameResourceKind::Output);
            inputs.hud = Find(FrameResourceKind::HudLayer);
            break;
    }
    return inputs;
}

bool FrameHookChain::Run(FramePassKind pass) {
    const FramePassInputs inputs = Inputs(pass);
    bool ran = false;
    for (const HookFn& hook : hooks_[PassIndex(pass)]) {
        if (!hook || !hook(inputs)) return false;
        ran = true;
    }
    return ran;
}

void FrameHookChain::Clear() {
    for (size_t i = 0; i < kKindCount; ++i) {
        resources_[i] = FrameResource{};
        bound_[i] = false;
    }
    for (size_t i = 0; i < kPassCount; ++i) hooks_[i].clear();
}

}  // namespace blackwall::gpu
