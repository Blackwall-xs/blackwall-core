// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers issue #443: the render-path wiring of the GPU state shadow and the
// fast-clear/compression resolve transition table behind the off-by-default
// switch BLACKWALL_GPU_STATE_SHADOW.
//
// Every check runs without a device, because the wiring is a decision layer
// too: it answers whether a host call is needed and never makes one. Five
// groups.
//
//  * The switch. Only the exact value "1" arms the wiring, and the environment
//    is read fresh on every consultation, so a test flips it in place.
//  * State writes. With the switch off every write is emitted and nothing is
//    recorded. With it on a write that repeats the value the shadow holds is
//    skipped, a changed value is emitted, an invalidated group is a change
//    again, a reset forgets everything, and a full table reports an overflow
//    instead of hiding a write.
//  * The resolve transition table. With the switch off every resolve and clear
//    is emitted. With it on a surface the table has no record of keeps its
//    first resolve, a repeated read or decompress is suppressed, a render-target
//    write ends a fast clear, an identical full clear after it is suppressed
//    and a clear of a written surface is not, and a released surface starts
//    over. The clears, bound-target notes, transition notes and decompress
//    resolve all build one canonical key (SurfaceKey), so a clear and a draw
//    cannot hide a required decompress resolve behind a split key.
//  * The before/after host-call measurement. One representative recording of
//    state writes, resolves and clears is walked with the switch off and on;
//    the counters are the emitted host calls and the exact numbers of both
//    runs are pinned here.
//  * The Vulkan bridge. A recorded frame whose pipeline binds, descriptor
//    tables and push constants repeat translates to fewer commands with the
//    switch on and to the same list as before with it off.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>

#include "blackwall/gpu/barrier_scope.h"
#include "blackwall/gpu/frame_capture.h"
#include "blackwall/gpu/gpu_state_shadow.h"
#include "blackwall/gpu/state_shadow_wiring.h"
#include "blackwall/gpu/vulkan_bridge.h"

using namespace blackwall::gpu::state;
using blackwall::gpu::barriers::BarrierKey;
using blackwall::gpu::barriers::Plane;
using blackwall::gpu::barriers::kAllSubresources;

namespace {

// The switch lives in this process's environment so the test flips the real
// one the wiring reads. An empty value removes the variable on Windows, which
// is what `_putenv_s` does, so absent and empty answer the same.
void SetSwitch(const char* value) {
#if defined(_MSC_VER)
    _putenv_s(kWiringSwitchEnvVar, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(kWiringSwitchEnvVar);
    } else {
        setenv(kWiringSwitchEnvVar, value, 1);
    }
#endif
}

// A surface key the way the shim builds one: a resource serial, the guest's
// subresource word and a plane.
BarrierKey Surface(uint64_t serial, uint32_t subresource = kAllSubresources,
                   Plane plane = Plane::Color) {
    return BarrierKey{reinterpret_cast<const void*>(static_cast<uintptr_t>(serial)),
                      subresource, plane};
}

// ---------------------------------------------------------------------------
// 1. The switch
// ---------------------------------------------------------------------------

void TestSwitchIsOptIn() {
    // Only the single character '1' arms the wiring. A typo, a word or a value
    // with room around it leaves the render paths as they were.
    SX_REQUIRE(!StateShadowSwitchIsOn(nullptr));
    SX_REQUIRE(!StateShadowSwitchIsOn(""));
    SX_REQUIRE(StateShadowSwitchIsOn("1"));
    SX_REQUIRE(!StateShadowSwitchIsOn("0"));
    SX_REQUIRE(!StateShadowSwitchIsOn("true"));
    SX_REQUIRE(!StateShadowSwitchIsOn("on"));
    SX_REQUIRE(!StateShadowSwitchIsOn(" 1"));
    SX_REQUIRE(!StateShadowSwitchIsOn("1 "));
    SX_REQUIRE(!StateShadowSwitchIsOn("11"));
    SX_REQUIRE(!StateShadowSwitchIsOn("01"));

    // The environment is read fresh on every call.
    SetSwitch(nullptr);
    SX_REQUIRE(!StateShadowWiringEnabled());
    SetSwitch("");
    SX_REQUIRE(!StateShadowWiringEnabled());
    SetSwitch("0");
    SX_REQUIRE(!StateShadowWiringEnabled());
    SetSwitch("true");
    SX_REQUIRE(!StateShadowWiringEnabled());
    SetSwitch("1");
    SX_REQUIRE(StateShadowWiringEnabled());
    SetSwitch(nullptr);
    SX_REQUIRE(!StateShadowWiringEnabled());
}

// ---------------------------------------------------------------------------
// 2. State writes
// ---------------------------------------------------------------------------

void TestStateWritesOffAreIdentical() {
    SetSwitch(nullptr);
    ListStateShadow shadow;
    // Every write reaches the host, every time, and the shadow keeps nothing.
    for (int i = 0; i < 3; ++i) {
        SX_REQUIRE(shadow.NeedsStateWrite(kPipeline, 0, 0x1234));
    }
    SX_REQUIRE(shadow.counts().state_writes_emitted == 3);
    SX_REQUIRE(shadow.counts().state_writes_skipped == 0);
    SX_REQUIRE(shadow.state().tracked() == 0);
    // So does every resolve and every clear.
    SX_REQUIRE(shadow.NeedsResolve(Surface(1), SurfaceConsumer::CopySrc));
    SX_REQUIRE(shadow.NeedsResolve(Surface(1), SurfaceConsumer::CopySrc));
    const SurfaceClearPlan clear = shadow.PlanClear(Surface(1), 7, true, true);
    SX_REQUIRE(!clear.redundant);
    SX_REQUIRE(shadow.counts().resolves_emitted == 2);
    SX_REQUIRE(shadow.counts().resolves_skipped == 0);
    SX_REQUIRE(shadow.counts().clears_emitted == 1);
    SX_REQUIRE(shadow.counts().clears_skipped == 0);
    SX_REQUIRE(shadow.surfaces().tracked() == 0);
}

void TestStateWritesDeduplicateWhenOn() {
    SetSwitch("1");
    ListStateShadow shadow;
    // A first write is a change; the same value again is skipped; a different
    // value is a change.
    SX_REQUIRE(shadow.NeedsStateWrite(kPipeline, 0, 0xA1));
    SX_REQUIRE(!shadow.NeedsStateWrite(kPipeline, 0, 0xA1));
    SX_REQUIRE(shadow.NeedsStateWrite(kPipeline, 0, 0xA2));
    SX_REQUIRE(!shadow.NeedsStateWrite(kPipeline, 0, 0xA2));
    // Another group is another slot: an interleaved write of it leaves the
    // pipeline value held, so binding the same pipeline again is still skipped
    // and the root signature is deduplicated on its own.
    SX_REQUIRE(shadow.NeedsStateWrite(kGraphicsRootSignature, 0, 0x55));
    SX_REQUIRE(!shadow.NeedsStateWrite(kGraphicsRootSignature, 0, 0x55));
    SX_REQUIRE(!shadow.NeedsStateWrite(kPipeline, 0, 0xA2));
    SX_REQUIRE(shadow.counts().state_writes_emitted == 3);
    SX_REQUIRE(shadow.counts().state_writes_skipped == 4);
    // A changed write marks its group dirty for the consumer that reads it.
    SX_REQUIRE(shadow.NeedsStateWrite(kViewportScissor, 0, 0x9));
    SX_REQUIRE(shadow.state().IsDirty(kViewportScissor));
    SX_REQUIRE(HasGroup(shadow.state().dirty(), kViewportScissor));
    SX_REQUIRE(!HasGroup(shadow.state().dirty(), kIndexBuffer));
    // The same value in another slot of the same group is its own slot.
    SX_REQUIRE(shadow.NeedsStateWrite(kViewportScissor, 1, 0x9));
    SX_REQUIRE(shadow.counts().state_writes_emitted == 5);
    SetSwitch(nullptr);
}

void TestInvalidateAndResetPath() {
    SetSwitch("1");
    ListStateShadow shadow;
    SX_REQUIRE(shadow.NeedsStateWrite(kViewportScissor, 0, 9));
    SX_REQUIRE(!shadow.NeedsStateWrite(kViewportScissor, 0, 9));

    // A group the host changed outside the shadow (a clear state, a bundle, a
    // state object) is a change again, and deduplicates from there.
    shadow.Invalidate(kViewportScissor);
    SX_REQUIRE(shadow.NeedsStateWrite(kViewportScissor, 0, 9));
    SX_REQUIRE(!shadow.NeedsStateWrite(kViewportScissor, 0, 9));
    SX_REQUIRE(shadow.state().invalidations() == 1);

    // A list reset forgets what the recording held, so the same write is a
    // change again. The counters are cumulative across the reset.
    const WiringCounts before_reset = shadow.counts();
    shadow.Reset();
    SX_REQUIRE(shadow.state().tracked() == 0);
    SX_REQUIRE(shadow.NeedsStateWrite(kViewportScissor, 0, 9));
    SX_REQUIRE(shadow.counts().state_writes_emitted == before_reset.state_writes_emitted + 1);

    // A switch flipped while the list is being recorded forgets the shadow
    // rather than trusting a partial record: a write applied while the switch
    // was off is never mistaken for the value the host holds.
    SetSwitch(nullptr);
    SX_REQUIRE(shadow.NeedsStateWrite(kViewportScissor, 0, 12));
    SetSwitch("1");
    SX_REQUIRE(shadow.NeedsStateWrite(kViewportScissor, 0, 9));
    SX_REQUIRE(!shadow.NeedsStateWrite(kViewportScissor, 0, 9));
    SetSwitch(nullptr);
}

void TestBoundedShadowNeverHidesAWrite() {
    SetSwitch("1");
    ListStateShadow shadow;
    // Fill the table with distinct slots. Every one of them is a change.
    for (uint32_t i = 0; i < GpuStateShadow::kCapacity; ++i) {
        SX_REQUIRE(shadow.NeedsStateWrite(kViewportScissor, i + 100, i));
    }
    SX_REQUIRE(shadow.state().tracked() == GpuStateShadow::kCapacity);
    // A slot the table has no room for is an overflow: emitted, never treated
    // as unchanged.
    SX_REQUIRE(shadow.NeedsStateWrite(kViewportScissor, 9000, 1));
    SX_REQUIRE(shadow.state().overflows() == 1);
    // A slot the table does hold still deduplicates while the table is full.
    SX_REQUIRE(!shadow.NeedsStateWrite(kViewportScissor, 100, 0));
    SetSwitch(nullptr);
}

// ---------------------------------------------------------------------------
// 3. The resolve transition table
// ---------------------------------------------------------------------------

void TestResolveTableOffIsIdentical() {
    SetSwitch(nullptr);
    ListStateShadow shadow;
    // A surface read twice resolves twice with the switch off, and the shadow
    // records nothing about it.
    SX_REQUIRE(shadow.NeedsResolve(Surface(10), SurfaceConsumer::CopySrc));
    SX_REQUIRE(shadow.NeedsResolve(Surface(10), SurfaceConsumer::CopySrc));
    SX_REQUIRE(shadow.NeedsResolve(Surface(10), SurfaceConsumer::TextureSample));
    SurfaceCompression held = kUncompressed;
    SX_REQUIRE(!shadow.surfaces().StateOf(Surface(10), &held));
    // Passing uses and releasing a surface are no-ops off.
    shadow.NoteUse(Surface(10), SurfaceConsumer::RenderTarget);
    shadow.ReleaseSurface(Surface(10));
    SX_REQUIRE(shadow.surfaces().tracked() == 0);
    SX_REQUIRE(shadow.counts().resolves_emitted == 3);
    SX_REQUIRE(shadow.counts().resolves_skipped == 0);
}

void TestResolveTableOnSuppressesOnlyTheRedundant() {
    SetSwitch("1");
    ListStateShadow shadow;

    // A surface the list has no record of keeps the host resolve the first
    // time, and the use is noted so the next consultation is answered from the
    // table: the same read again emits nothing.
    const BarrierKey read = Surface(11);
    SX_REQUIRE(shadow.NeedsResolve(read, SurfaceConsumer::CopySrc));
    SX_REQUIRE(!shadow.NeedsResolve(read, SurfaceConsumer::CopySrc));
    SX_REQUIRE(!shadow.NeedsResolve(read, SurfaceConsumer::TextureSample));
    SX_REQUIRE(shadow.counts().resolves_emitted == 1);
    SX_REQUIRE(shadow.counts().resolves_skipped == 2);

    // A full clear with fast-clear support installs metadata; the identical
    // clear again is redundant and suppressed; another value is a clear.
    const BarrierKey cleared = Surface(12);
    const SurfaceClearPlan first = shadow.PlanClear(cleared, 77, true, true);
    SX_REQUIRE(!first.redundant);
    SX_REQUIRE(first.op == ResolveOp::ClearToFastClear);
    SX_REQUIRE(shadow.PlanClear(cleared, 77, true, true).redundant);
    SX_REQUIRE(!shadow.PlanClear(cleared, 78, true, true).redundant);
    SX_REQUIRE(shadow.PlanClear(cleared, 78, true, true).redundant);
    // A rect clear is a partial render-target write and is never suppressed.
    const BarrierKey rect = Surface(13);
    SX_REQUIRE(!shadow.PlanClear(rect, 5, false, true).redundant);
    SX_REQUIRE(!shadow.PlanClear(rect, 5, false, true).redundant);
    // Without fast-clear support the clear writes the samples directly and is
    // never suppressed.
    const BarrierKey direct = Surface(14);
    const SurfaceClearPlan direct_plan = shadow.PlanClear(direct, 5, true, false);
    SX_REQUIRE(!direct_plan.redundant);
    SX_REQUIRE(direct_plan.op == ResolveOp::ClearDirect);
    SX_REQUIRE(!shadow.PlanClear(direct, 5, true, false).redundant);

    // A render-target write ends the fast clear: the surface is compressed (the
    // writer needs no resolve), the first reader resolves once, and the second
    // read of the same surface emits nothing.
    const BarrierKey target = Surface(15);
    SX_REQUIRE(!shadow.PlanClear(target, 99, true, true).redundant);
    shadow.NoteUse(target, SurfaceConsumer::RenderTarget);
    SurfaceCompression held = kUncompressed;
    SX_REQUIRE(shadow.surfaces().StateOf(target, &held));
    SX_REQUIRE(held == kCompressed);
    SX_REQUIRE(shadow.NeedsResolve(target, SurfaceConsumer::CopySrc));
    SX_REQUIRE(!shadow.NeedsResolve(target, SurfaceConsumer::CopySrc));
    // The read resolved the surface, so a clear after it is a clear again.
    SX_REQUIRE(!shadow.PlanClear(target, 99, true, true).redundant);
    // A draw into the surface ended the fast clear, so the identical clear
    // after the draw is not suppressed as redundant.
    const BarrierKey drawn = Surface(16);
    SX_REQUIRE(!shadow.PlanClear(drawn, 42, true, true).redundant);
    SX_REQUIRE(shadow.PlanClear(drawn, 42, true, true).redundant);
    shadow.NoteUse(drawn, SurfaceConsumer::RenderTarget);
    SX_REQUIRE(!shadow.PlanClear(drawn, 42, true, true).redundant);

    // Releasing a resource forgets its surface: the next resolve of the same
    // key is a first use again, and a clear is never explained by the release.
    shadow.ReleaseSurface(target);
    SX_REQUIRE(!shadow.surfaces().StateOf(target, &held));
    SX_REQUIRE(shadow.NeedsResolve(target, SurfaceConsumer::CopySrc));
    SX_REQUIRE(!shadow.NeedsResolve(target, SurfaceConsumer::CopySrc));
    SX_REQUIRE(shadow.surfaces().releases() == 1);
    SetSwitch(nullptr);
}

// The shim builds one canonical key per shadowable surface: the serial, the
// whole-resource subresource word and the plane the resource description
// names (SurfacePlaneOf). The clears and bound targets reach it through the
// view registry, the transition notes and the decompress resolve through the
// description, and every site goes through SurfaceKey. A clear followed by a
// draw leaves the surface compressed, so the decompress resolve after it must
// be emitted; a second resolve with no write in between is still skipped.
void TestCanonicalKeyKeepsDecompressAfterWrite() {
    SetSwitch("1");

    // The keys the shim's call sites build for a colour target: the RTV clear
    // and the bound-target note through the view registry, the transition note
    // and the decompress resolve through the resource description. One key.
    const BarrierKey rtv = SurfaceKey(0x200, Plane::Color);
    const BarrierKey resolve = SurfaceKey(0x200, Plane::Color);
    SX_REQUIRE(rtv == resolve);
    SX_REQUIRE(rtv.subresource == kAllSubresources);
    // A key that names one subresource is a different key: that split is what
    // let a resolve miss the clear and the draw.
    SX_REQUIRE(!(Surface(0x200, 0u, Plane::Color) == resolve));

    ListStateShadow shadow;
    // Three frames of the loop the split showed up in: clear through the RTV,
    // draw into the bound target, then the decompress resolve of that surface.
    for (uint32_t frame = 0; frame < 3; ++frame) {
        shadow.Reset();
        SX_REQUIRE(!shadow.PlanClear(rtv, 0xC1, true, true).redundant);
        // The draw writes the bound target: the fast clear ends and the
        // surface is compressed.
        shadow.NoteUse(rtv, SurfaceConsumer::RenderTarget);
        SurfaceCompression held = kUncompressed;
        SX_REQUIRE(shadow.surfaces().StateOf(rtv, &held));
        SX_REQUIRE(held == kCompressed);
        // The decompress resolve after the draw is required and emitted.
        SX_REQUIRE(shadow.NeedsResolve(resolve, SurfaceConsumer::CopySrc));
        // With no write in between, the redundant resolve is still skipped.
        SX_REQUIRE(!shadow.NeedsResolve(resolve, SurfaceConsumer::CopySrc));
        SX_REQUIRE(!shadow.NeedsResolve(resolve, SurfaceConsumer::CopySrc));
    }
    SX_REQUIRE(shadow.counts().clears_emitted == 3);
    SX_REQUIRE(shadow.counts().resolves_emitted == 3);
    SX_REQUIRE(shadow.counts().resolves_skipped == 6);

    // The depth plane takes the same route: the DSV clear, the bound-target
    // note and the decompress resolve of a depth-format texture all name the
    // depth plane through the same key builder.
    const BarrierKey dsv = SurfaceKey(0x201, Plane::Depth);
    const BarrierKey depth_resolve = SurfaceKey(0x201, Plane::Depth);
    SX_REQUIRE(dsv == depth_resolve);
    SX_REQUIRE(dsv.subresource == kAllSubresources);
    SX_REQUIRE(!(dsv == SurfaceKey(0x201, Plane::Color)));
    ListStateShadow depth_shadow;
    SX_REQUIRE(!depth_shadow.PlanClear(dsv, 0xD1, true, true).redundant);
    depth_shadow.NoteUse(dsv, SurfaceConsumer::RenderTarget);
    SX_REQUIRE(depth_shadow.NeedsResolve(depth_resolve, SurfaceConsumer::CopySrc));
    SX_REQUIRE(!depth_shadow.NeedsResolve(depth_resolve, SurfaceConsumer::CopySrc));
    SX_REQUIRE(depth_shadow.counts().resolves_emitted == 1);
    SX_REQUIRE(depth_shadow.counts().resolves_skipped == 1);

    // With the switch off the resolve is emitted both times, as before.
    SetSwitch(nullptr);
    ListStateShadow off_shadow;
    SX_REQUIRE(!off_shadow.PlanClear(rtv, 0xC1, true, true).redundant);
    off_shadow.NoteUse(rtv, SurfaceConsumer::RenderTarget);
    SX_REQUIRE(off_shadow.NeedsResolve(resolve, SurfaceConsumer::CopySrc));
    SX_REQUIRE(off_shadow.NeedsResolve(resolve, SurfaceConsumer::CopySrc));
    SX_REQUIRE(off_shadow.counts().resolves_emitted == 2);
    SX_REQUIRE(off_shadow.counts().resolves_skipped == 0);
    SetSwitch(nullptr);
}

void TestResolveTableOverflowStaysConservative() {
    SetSwitch("1");
    ListStateShadow shadow;
    // Fill the keyed table with surfaces that were each cleared through the
    // fast-clear path.
    for (uint64_t i = 0; i < SurfaceResolveShadow::kCapacity; ++i) {
        SX_REQUIRE(!shadow.PlanClear(Surface(100 + i), 7, true, true).redundant);
    }
    SX_REQUIRE(shadow.surfaces().tracked() == SurfaceResolveShadow::kCapacity);
    // A surface the table has no room for is answered with the conservative
    // resolve on every use: emitted, never claimed current.
    const BarrierKey extra = Surface(900);
    SX_REQUIRE(shadow.NeedsResolve(extra, SurfaceConsumer::CopySrc));
    SX_REQUIRE(shadow.NeedsResolve(extra, SurfaceConsumer::CopySrc));
    SX_REQUIRE(shadow.surfaces().overflowed());
    SX_REQUIRE(shadow.surfaces().untracked_uses() == 2);
    // A clear of it is the direct full clear, which is never suppressed.
    SX_REQUIRE(!shadow.PlanClear(extra, 7, true, true).redundant);
    SX_REQUIRE(shadow.surfaces().untracked_clears() == 1);
    // And it stays that way after a release: a slot freed by Release does not
    // turn a previously overflowed surface into a fresh uncompressed one.
    shadow.ReleaseSurface(Surface(100));
    SX_REQUIRE(shadow.NeedsResolve(extra, SurfaceConsumer::CopySrc));
    SetSwitch(nullptr);
}

// ---------------------------------------------------------------------------
// 4. The before/after host-call measurement
// ---------------------------------------------------------------------------

// One recording of a frame's calls, in the shape the shim's call sites make
// them. Four recordings of sixteen draws each: a clear, repeated state writes
// (the pipeline changes once mid-frame, the root signature, viewport, scissor
// and stencil reference repeat every draw), an identical repeated clear, a draw
// into the bound target, and the decompress resolve a readback of it records.
// The counters of the list are the host calls it decided about, so the same
// walk run with the switch off and on compares like for like.
WiringCounts WalkRepresentativeRecording(const char* switch_value) {
    SetSwitch(switch_value);
    ListStateShadow shadow;
    const BarrierKey target = Surface(0x100);
    const uint32_t clear_tag = 0x51;
    for (uint32_t frame = 0; frame < 4; ++frame) {
        shadow.Reset();  // the host resets and re-records the list each frame
        shadow.PlanClear(target, clear_tag, true, true);
        shadow.PlanClear(target, clear_tag, true, true);  // the identical clear again
        for (uint32_t draw = 0; draw < 16; ++draw) {
            const uint64_t pso = draw < 12 ? 0x1000 : 0x2000;
            shadow.NeedsStateWrite(kPipeline, 0, pso);
            shadow.NeedsStateWrite(kGraphicsRootSignature, 0, 0x77);
            shadow.NeedsStateWrite(kViewportScissor, 0, 0x123456);
            shadow.NeedsStateWrite(kViewportScissor, 1, 0x654321);
            shadow.NeedsStateWrite(kOutputMerger, 1, 0xFF);
            shadow.NoteUse(target, SurfaceConsumer::RenderTarget);
            shadow.NeedsResolve(target, SurfaceConsumer::CopySrc);
        }
        shadow.PlanClear(target, clear_tag, true, true);  // a clear after the draws
    }
    SetSwitch(nullptr);
    return shadow.counts();
}

void TestBeforeAfterHostCallMeasurement() {
    const WiringCounts off = WalkRepresentativeRecording(nullptr);
    const WiringCounts on = WalkRepresentativeRecording("1");

    // With the switch off every call is a host call: 4 frames of (3 clears +
    // 16 draws of 5 state writes + 1 resolve) = 4 * 99 = 396.
    SX_REQUIRE(off.Emitted() == 396);
    SX_REQUIRE(off.Skipped() == 0);
    SX_REQUIRE(off.state_writes_emitted == 320);
    SX_REQUIRE(off.resolves_emitted == 64);
    SX_REQUIRE(off.clears_emitted == 12);

    // With the switch on, the same walk makes 36 host calls and 360 are
    // skipped. Per frame: the first clear (1), the redundant identical clear
    // (skipped), per draw the first pipeline (1), the pipeline change (1), the
    // first root signature, viewport, scissor and stencil reference (4), the
    // first resolve after the compressed write (1), then the clear after the
    // draws (1).
    SX_REQUIRE(on.state_writes_emitted == 24);
    SX_REQUIRE(on.state_writes_skipped == 296);
    SX_REQUIRE(on.resolves_emitted == 4);
    SX_REQUIRE(on.resolves_skipped == 60);
    SX_REQUIRE(on.clears_emitted == 8);
    SX_REQUIRE(on.clears_skipped == 4);
    SX_REQUIRE(on.Emitted() == 36);
    SX_REQUIRE(on.Skipped() == 360);
    SX_REQUIRE(on.Emitted() + on.Skipped() == off.Emitted());

    // The required calls are kept: the first resolve of each frame is emitted,
    // and the clear after the draws is not suppressed by the clear before them.
    SX_REQUIRE(on.resolves_emitted == 4);
    SX_REQUIRE(on.clears_emitted == 8);

    std::printf(
        "[test_i443_state_shadow_wiring] representative recording: switch off %llu host "
        "calls, switch on %llu host calls (%llu skipped: %llu state writes, %llu resolves, "
        "%llu clears)\n",
        static_cast<unsigned long long>(off.Emitted()),
        static_cast<unsigned long long>(on.Emitted()),
        static_cast<unsigned long long>(on.Skipped()),
        static_cast<unsigned long long>(on.state_writes_skipped),
        static_cast<unsigned long long>(on.resolves_skipped),
        static_cast<unsigned long long>(on.clears_skipped));
}

// ---------------------------------------------------------------------------
// 5. The Vulkan bridge
// ---------------------------------------------------------------------------

blackwall::gpu::capture::Frame RepetitiveFrame() {
    using namespace blackwall::gpu::capture;
    Recorder recorder;
    recorder.BeginFrame("wiring-synthetic-frame", 16, 16);
    recorder.SetClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    PipelineSnapshot graphics;
    graphics.shaders.vertex_digest = 0x1111;
    graphics.shaders.pixel_digest = 0x2222;
    graphics.topology = 4;
    graphics.push_constant_bytes = 8;
    const std::uint32_t pipeline_a = recorder.AddPipeline(graphics);
    graphics.shaders.pixel_digest = 0x3333;
    const std::uint32_t pipeline_b = recorder.AddPipeline(graphics);
    const std::uint32_t constants_a[2] = {7, 9};
    const std::uint32_t constants_b[2] = {7, 10};
    const std::uint32_t constants_c[1] = {11};
    // Four draws that bind the same pipeline, the same table and the same
    // constants, the constants twice in a row: a title's state writes repeated
    // every draw.
    for (int draw = 0; draw < 4; ++draw) {
        recorder.SetPipelineState(pipeline_a);
        recorder.SetGraphicsRootDescriptorTable(0, 0, 2, DescriptorKind::kShaderResource);
        recorder.SetGraphicsRoot32BitConstants(0, 0, constants_a, 2);
        recorder.SetGraphicsRoot32BitConstants(0, 0, constants_a, 2);
        recorder.DrawIndexedInstanced(3, 1, 0, 0, 0);
    }
    // A pipeline change, the same table and the same constants again: the
    // pipeline is a change; the table is still bound; the constants are
    // emitted again because a pipeline bind forgets them (another pipeline may
    // declare them differently).
    recorder.SetPipelineState(pipeline_b);
    recorder.SetGraphicsRootDescriptorTable(0, 0, 2, DescriptorKind::kShaderResource);
    recorder.SetGraphicsRoot32BitConstants(0, 0, constants_a, 2);
    recorder.DrawIndexedInstanced(3, 1, 0, 0, 0);
    // Different constants at the same offset are a change.
    recorder.SetGraphicsRoot32BitConstants(0, 0, constants_b, 2);
    // A push at another offset forgets the constant slots, so the constants of
    // offset 0 are emitted again rather than hidden behind the earlier entry.
    recorder.SetGraphicsRoot32BitConstants(0, 4, constants_c, 1);
    recorder.SetGraphicsRoot32BitConstants(0, 0, constants_b, 2);
    recorder.DrawIndexedInstanced(3, 1, 0, 0, 0);
    return recorder.Finish();
}

struct OpCounts {
    std::uint32_t pipeline = 0;
    std::uint32_t table = 0;
    std::uint32_t push = 0;
    std::uint32_t draw = 0;
    std::uint32_t total = 0;
};

OpCounts CountOps(const blackwall::gpu::bridge::Translation& translation) {
    using blackwall::gpu::bridge::Op;
    OpCounts counts;
    for (const auto& command : translation.commands) {
        counts.total += 1;
        switch (command.op) {
            case Op::kBindPipeline: counts.pipeline += 1; break;
            case Op::kBindDescriptorSet: counts.table += 1; break;
            case Op::kPushConstants: counts.push += 1; break;
            case Op::kDrawIndexed: counts.draw += 1; break;
            default: break;
        }
    }
    return counts;
}

void TestVulkanBridgeDeduplicatesStateWritesWhenOn() {
    using blackwall::gpu::bridge::TranslateFrame;
    const blackwall::gpu::capture::Frame frame = RepetitiveFrame();
    const blackwall::gpu::bridge::Features features;

    // Off: the translation is the one the bridge always produced. Every call
    // of the frame becomes its command: 5 pipeline binds, 5 table binds, 12
    // pushes and 6 draws.
    SetSwitch(nullptr);
    const auto off_translation = TranslateFrame(frame, features);
    SX_REQUIRE(off_translation.complete);
    const OpCounts off = CountOps(off_translation);
    SX_REQUIRE(off.pipeline == 5);
    SX_REQUIRE(off.table == 5);
    SX_REQUIRE(off.push == 12);
    SX_REQUIRE(off.draw == 6);
    SX_REQUIRE(off.total == 28);

    // On: the repeated bindings are not emitted. Per the script: the pipeline
    // changes twice (A once, B once) from five binds; the table is bound once
    // from five; four of the twelve pushes are skipped (the repeat of
    // constants_a in each of the four draws, which is the one repeat with no
    // pipeline bind or offset change between), and constants_b, the offset 4
    // push and constants_b at offset 0 again (the forget at another offset
    // makes the last one a change) all remain.
    SetSwitch("1");
    const auto on_translation = TranslateFrame(frame, features);
    SX_REQUIRE(on_translation.complete);
    const OpCounts on = CountOps(on_translation);
    std::printf(
        "[test_i443_state_shadow_wiring] translated Vulkan frame: switch off %u commands "
        "(%u pipeline, %u table, %u push, %u draw), switch on %u commands (%u pipeline, "
        "%u table, %u push, %u draw)\n",
        off.total, off.pipeline, off.table, off.push, off.draw, on.total, on.pipeline,
        on.table, on.push, on.draw);
    SX_REQUIRE(on.pipeline == 2);
    SX_REQUIRE(on.table == 1);
    SX_REQUIRE(on.push == 8);
    SX_REQUIRE(on.draw == 6);
    SX_REQUIRE(on.total == 17);
    SX_REQUIRE(on.total < off.total);
    SetSwitch(nullptr);
}

}  // namespace

int main() {
    TestSwitchIsOptIn();
    TestStateWritesOffAreIdentical();
    TestStateWritesDeduplicateWhenOn();
    TestInvalidateAndResetPath();
    TestBoundedShadowNeverHidesAWrite();
    TestResolveTableOffIsIdentical();
    TestResolveTableOnSuppressesOnlyTheRedundant();
    TestCanonicalKeyKeepsDecompressAfterWrite();
    TestResolveTableOverflowStaysConservative();
    TestBeforeAfterHostCallMeasurement();
    TestVulkanBridgeDeduplicatesStateWritesWhenOn();
    std::printf("[test_i443_state_shadow_wiring] all checks passed\n");
    return 0;
}
