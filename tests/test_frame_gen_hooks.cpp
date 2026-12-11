// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F79: the host-side render-pass hooks a frame's post-render work runs through,
// driven with no device. What is checked here is the contract itself: a frame
// binds one plane of each kind, a pass receives exactly the planes its kind may
// touch, the HUD's own plane reaches only the composite that runs last, and a
// hook that refuses stops the chain before the pass after it runs on a frame
// the refusal left unfinished.

#include "blackwall/gpu/frame_gen_hooks.h"
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using blackwall::gpu::FrameHookChain;
using blackwall::gpu::FramePassInputs;
using blackwall::gpu::FramePassKind;
using blackwall::gpu::FrameResource;
using blackwall::gpu::FrameResourceKind;

// A 1920x1080 render resolution with a 4K output and a half-res HUD, the shapes
// a real frame presents to the chain.
FrameResource MakePlane(FrameResourceKind kind) {
    FrameResource resource{};
    resource.object = reinterpret_cast<void*>(static_cast<uintptr_t>(0xF00D) +
                                              static_cast<uintptr_t>(kind));
    switch (kind) {
        case FrameResourceKind::Color:
        case FrameResourceKind::Depth:
        case FrameResourceKind::MotionVectors:
            resource.width = 1920;
            resource.height = 1080;
            break;
        case FrameResourceKind::Output:
            resource.width = 3840;
            resource.height = 2160;
            break;
        case FrameResourceKind::HudLayer:
            resource.width = 3840;
            resource.height = 2160;
            break;
    }
    resource.state = 0;
    resource.offset = 0;
    resource.kind = kind;
    return resource;
}

// ---------------------------------------------------------------------------
// A plane with no object or no extent is refused, and one plane of each kind is
// what a frame holds: a second binding of a kind replaces the first.
// ---------------------------------------------------------------------------
void TestBinding() {
    FrameHookChain chain;

    FrameResource bad = MakePlane(FrameResourceKind::Color);
    bad.object = nullptr;
    SX_REQUIRE(!chain.Bind(bad));
    bad = MakePlane(FrameResourceKind::Color);
    bad.width = 0;
    SX_REQUIRE(!chain.Bind(bad));
    bad = MakePlane(FrameResourceKind::Color);
    bad.height = 0;
    SX_REQUIRE(!chain.Bind(bad));
    SX_REQUIRE(chain.Find(FrameResourceKind::Color) == nullptr);

    for (const FrameResourceKind kind : {
             FrameResourceKind::Color, FrameResourceKind::Depth,
             FrameResourceKind::MotionVectors, FrameResourceKind::Output,
             FrameResourceKind::HudLayer,
         }) {
        SX_REQUIRE(chain.Bind(MakePlane(kind)));
    }
    for (const FrameResourceKind kind : {
             FrameResourceKind::Color, FrameResourceKind::Depth,
             FrameResourceKind::MotionVectors, FrameResourceKind::Output,
             FrameResourceKind::HudLayer,
         }) {
        const FrameResource* bound = chain.Find(kind);
        SX_REQUIRE(bound != nullptr);
        SX_REQUIRE(bound->kind == kind);
    }
    SX_REQUIRE(chain.Find(FrameResourceKind::Color)->width == 1920);
    SX_REQUIRE(chain.Find(FrameResourceKind::Output)->width == 3840);

    // A resize rebinds: the same kind replaces the plane it bound before.
    FrameResource moved = MakePlane(FrameResourceKind::Color);
    moved.width = 1280;
    moved.height = 720;
    SX_REQUIRE(chain.Bind(moved));
    SX_REQUIRE(chain.Find(FrameResourceKind::Color)->width == 1280);
    SX_REQUIRE(chain.Find(FrameResourceKind::Output)->width == 3840);

    chain.Clear();
    SX_REQUIRE(chain.Find(FrameResourceKind::Color) == nullptr);
    SX_REQUIRE(chain.HookCount(FramePassKind::Upscale) == 0);
    std::printf("[test_frame_gen_hooks] binding refuses empty planes and rebinds by kind\n");
}

// ---------------------------------------------------------------------------
// The HUD-less plane separation: the upscale and the generation passes see the
// render planes and the HUD-less backbuffer, and the HUD's own plane reaches
// only the composite that runs last.
// ---------------------------------------------------------------------------
void TestHudlessPlaneSeparation() {
    FrameHookChain chain;
    for (const FrameResourceKind kind : {
             FrameResourceKind::Color, FrameResourceKind::Depth,
             FrameResourceKind::MotionVectors, FrameResourceKind::Output,
             FrameResourceKind::HudLayer,
         }) {
        SX_REQUIRE(chain.Bind(MakePlane(kind)));
    }

    const FramePassInputs upscale = chain.Inputs(FramePassKind::Upscale);
    SX_REQUIRE(upscale.color == chain.Find(FrameResourceKind::Color));
    SX_REQUIRE(upscale.depth == chain.Find(FrameResourceKind::Depth));
    SX_REQUIRE(upscale.motion_vectors == chain.Find(FrameResourceKind::MotionVectors));
    SX_REQUIRE(upscale.output == chain.Find(FrameResourceKind::Output));
    SX_REQUIRE(upscale.hud == nullptr);

    const FramePassInputs generation = chain.Inputs(FramePassKind::FrameGeneration);
    SX_REQUIRE(generation.color != nullptr);
    SX_REQUIRE(generation.depth != nullptr);
    SX_REQUIRE(generation.motion_vectors != nullptr);
    SX_REQUIRE(generation.output != nullptr);
    SX_REQUIRE(generation.hud == nullptr);

    const FramePassInputs composite = chain.Inputs(FramePassKind::HudComposite);
    SX_REQUIRE(composite.output == chain.Find(FrameResourceKind::Output));
    SX_REQUIRE(composite.hud == chain.Find(FrameResourceKind::HudLayer));
    SX_REQUIRE(composite.color == nullptr);
    SX_REQUIRE(composite.depth == nullptr);
    SX_REQUIRE(composite.motion_vectors == nullptr);

    // A frame with no HUD bound at all leaves the composite's HUD null too: the
    // plane is optional, its exclusion is not.
    FrameHookChain hudless;
    SX_REQUIRE(hudless.Bind(MakePlane(FrameResourceKind::Output)));
    const FramePassInputs bare = hudless.Inputs(FramePassKind::HudComposite);
    SX_REQUIRE(bare.output != nullptr);
    SX_REQUIRE(bare.hud == nullptr);
    std::printf("[test_frame_gen_hooks] the HUD plane reaches only the composite\n");
}

// ---------------------------------------------------------------------------
// Hooks run in registration order, a refusal stops the chain, and a pass with
// no hooks runs nothing.
// ---------------------------------------------------------------------------
void TestHookOrderAndRefusal() {
    FrameHookChain chain;
    SX_REQUIRE(chain.Bind(MakePlane(FrameResourceKind::Color)));
    SX_REQUIRE(chain.Bind(MakePlane(FrameResourceKind::Output)));

    std::vector<std::string> ran;
    SX_REQUIRE(!chain.AddHook(FramePassKind::Upscale, FrameHookChain::HookFn()));
    SX_REQUIRE(chain.AddHook(FramePassKind::Upscale,
                             [&ran](const FramePassInputs& inputs) {
                                 ran.push_back("first");
                                 return inputs.color != nullptr && inputs.hud == nullptr;
                             }));
    SX_REQUIRE(chain.AddHook(FramePassKind::Upscale,
                             [&ran](const FramePassInputs&) {
                                 ran.push_back("second");
                                 return false;  // this pass failed
                             }));
    SX_REQUIRE(chain.AddHook(FramePassKind::Upscale,
                             [&ran](const FramePassInputs&) {
                                 ran.push_back("third");
                                 return true;
                             }));
    SX_REQUIRE(chain.HookCount(FramePassKind::Upscale) == 3);

    // The second hook refused, so the third never ran on the frame it left
    // unfinished, and the pass as a whole answers refused.
    SX_REQUIRE(!chain.Run(FramePassKind::Upscale));
    SX_REQUIRE(ran.size() == 2);
    SX_REQUIRE(ran[0] == "first");
    SX_REQUIRE(ran[1] == "second");

    // A pass with no hooks runs nothing and answers that honestly.
    ran.clear();
    SX_REQUIRE(chain.HookCount(FramePassKind::HudComposite) == 0);
    SX_REQUIRE(!chain.Run(FramePassKind::HudComposite));
    SX_REQUIRE(ran.empty());

    // Every hook answering true runs the whole pass in order.
    SX_REQUIRE(chain.AddHook(FramePassKind::HudComposite,
                             [&ran](const FramePassInputs& inputs) {
                                 ran.push_back(inputs.hud ? "hud" : "hudless");
                                 return true;
                             }));
    // No HUD bound yet: the composite runs with a null HUD plane and answers
    // that it ran.
    SX_REQUIRE(chain.Run(FramePassKind::HudComposite));
    SX_REQUIRE(ran.size() == 1);
    SX_REQUIRE(ran[0] == "hudless");

    SX_REQUIRE(chain.Bind(MakePlane(FrameResourceKind::HudLayer)));
    ran.clear();
    SX_REQUIRE(chain.Run(FramePassKind::HudComposite));
    SX_REQUIRE(ran.size() == 1);
    SX_REQUIRE(ran[0] == "hud");
    std::printf("[test_frame_gen_hooks] hooks run in order and a refusal stops the chain\n");
}

// ---------------------------------------------------------------------------
// A whole frame: the upscale resolves the render planes into the backbuffer,
// the generator interpolates along the motion vectors, and the composite is the
// only pass that sees the HUD - and it reads the backbuffer the first two
// passes left, not a plane they may still rewrite.
// ---------------------------------------------------------------------------
void TestFrameOrder() {
    FrameHookChain chain;
    for (const FrameResourceKind kind : {
             FrameResourceKind::Color, FrameResourceKind::Depth,
             FrameResourceKind::MotionVectors, FrameResourceKind::Output,
             FrameResourceKind::HudLayer,
         }) {
        SX_REQUIRE(chain.Bind(MakePlane(kind)));
    }

    std::vector<const void*> upscaled_into;
    std::vector<const void*> generated_into;
    std::vector<const void*> composited_over;
    SX_REQUIRE(chain.AddHook(FramePassKind::Upscale,
                             [&upscaled_into](const FramePassInputs& inputs) {
                                 upscaled_into.push_back(inputs.output->object);
                                 return inputs.output->width > inputs.color->width;
                             }));
    SX_REQUIRE(chain.AddHook(FramePassKind::FrameGeneration,
                             [&generated_into](const FramePassInputs& inputs) {
                                 generated_into.push_back(inputs.output->object);
                                 return inputs.motion_vectors != nullptr &&
                                        inputs.hud == nullptr;
                             }));
    SX_REQUIRE(chain.AddHook(FramePassKind::HudComposite,
                             [&composited_over](const FramePassInputs& inputs) {
                                 composited_over.push_back(inputs.output->object);
                                 return inputs.hud != nullptr;
                             }));

    SX_REQUIRE(chain.Run(FramePassKind::Upscale));
    SX_REQUIRE(chain.Run(FramePassKind::FrameGeneration));
    SX_REQUIRE(chain.Run(FramePassKind::HudComposite));
    // Every pass wrote the same backbuffer, and the HUD landed on it after the
    // generation was done with it.
    SX_REQUIRE(upscaled_into.size() == 1);
    SX_REQUIRE(generated_into.size() == 1);
    SX_REQUIRE(composited_over.size() == 1);
    SX_REQUIRE(upscaled_into[0] == generated_into[0]);
    SX_REQUIRE(generated_into[0] == composited_over[0]);
    std::printf("[test_frame_gen_hooks] upscale, generation and composite share one backbuffer\n");
}

}  // namespace

int main() {
    TestBinding();
    TestHudlessPlaneSeparation();
    TestHookOrderAndRefusal();
    TestFrameOrder();
    std::printf("[test_frame_gen_hooks] OK\n");
    return 0;
}
