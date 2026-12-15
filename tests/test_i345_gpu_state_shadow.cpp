// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers issue #345: the GPU state shadow and the fast-clear/compression resolve
// transition table.
//
// Every check runs without a device, because both layers are decisions over
// plain values and touch no host object. Five groups.
//
//  * Dirty groups. A state write marks its group, a repeated value does not,
//    a draw and a dispatch consume only the groups each reads, and an
//    invalidation makes the next identical write dirty again.
//  * Bounded shadow. The table allocates nothing, holds a fixed number of
//    slots, and a slot it has no room for is conservatively dirty rather than
//    silently deduplicated.
//  * Resolve table. Every compression state and consumer pair is checked:
//    a render target never needs a resolve, a reader always resolves the
//    metadata it found, and every resolve leaves the surface uncompressed.
//  * Per-surface tracking. Repeated read-only uses resolve once, an identical
//    full clear is suppressed only when fast-clear is supported, a partial
//    clear ends the fast clear, the clear tag never survives a state that
//    cannot hold it, and a released surface starts fresh.
//  * Exhaustive sequences. Every sequence of clears and uses up to length five
//    is walked against the invariants above, and the keyed shadow's overflow
//    answer is the conservative resolve, which stays sticky across a Release
//    until Reset.

#include <cstdint>
#include <cstdio>
#include <type_traits>

#include "blackwall/gpu/gpu_state_shadow.h"

#include "sx_check.h"

using namespace blackwall::gpu::state;
using blackwall::gpu::barriers::BarrierKey;
using blackwall::gpu::barriers::Plane;
using blackwall::gpu::barriers::kAllSubresources;

// Both layers are plain values: no dynamic member, no destructor to run, so no
// operation can allocate. The shadow's storage is the fixed array it declares.
static_assert(std::is_trivially_copyable_v<GpuStateShadow>);
static_assert(std::is_trivially_destructible_v<GpuStateShadow>);
static_assert(std::is_trivially_copyable_v<SurfaceResolveTracker>);
static_assert(std::is_trivially_copyable_v<SurfaceResolveShadow>);
static_assert(std::is_trivially_destructible_v<SurfaceResolveShadow>);
static_assert(GpuStateShadow::kCapacity >= 16);
static_assert(SurfaceResolveShadow::kCapacity >= 8);

namespace {

// Stand-ins for host resources. Only their addresses matter.
int g_surface_a_object = 0;
int g_surface_b_object = 0;
int g_surface_c_object = 0;
const void* const g_surface_a = &g_surface_a_object;
const void* const g_surface_b = &g_surface_b_object;
const void* const g_surface_c = &g_surface_c_object;

BarrierKey SurfaceKey(const void* resource, uint32_t subresource = 0) {
    return BarrierKey{resource, subresource, Plane::Color};
}

constexpr SurfaceConsumer kReadConsumers[] = {
    SurfaceConsumer::TextureSample, SurfaceConsumer::ComputeRead,
    SurfaceConsumer::CpuReadback,  SurfaceConsumer::Scanout,
    SurfaceConsumer::CopySrc,      SurfaceConsumer::ComputeWrite,
    SurfaceConsumer::CopyDst,
};

constexpr SurfaceConsumer kAllConsumers[] = {
    SurfaceConsumer::RenderTarget,  SurfaceConsumer::TextureSample,
    SurfaceConsumer::ComputeRead,   SurfaceConsumer::ComputeWrite,
    SurfaceConsumer::CpuReadback,   SurfaceConsumer::Scanout,
    SurfaceConsumer::CopySrc,       SurfaceConsumer::CopyDst,
};

constexpr SurfaceCompression kAllStates[] = {
    SurfaceCompression::Uncompressed,
    SurfaceCompression::Compressed,
    SurfaceCompression::FastCleared,
};

// ---------------------------------------------------------------------------
// 1. Dirty state groups
// ---------------------------------------------------------------------------

void TestAFirstWriteMarksItsGroupDirty() {
    GpuStateShadow shadow;
    SX_REQUIRE(shadow.dirty() == kGroupNone);
    SX_REQUIRE(shadow.Write(kPipeline, 0, 7) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.dirty() == kPipeline);
    SX_REQUIRE(shadow.IsDirty(kPipeline));
    SX_REQUIRE(!shadow.IsDirty(kVertexInput));
    SX_REQUIRE(shadow.tracked() == 1);
    SX_REQUIRE(shadow.writes() == 1);
    SX_REQUIRE(shadow.changed() == 1);
    SX_REQUIRE(shadow.deduplicated() == 0);
}

void TestARepeatedValueIsDeduplicatedWithinABatch() {
    GpuStateShadow shadow;
    SX_REQUIRE(shadow.Write(kViewportScissor, 0, 42) == StateWriteVerdict::Changed);
    const StateGroup dirty_after_first = shadow.dirty();
    SX_REQUIRE(shadow.Write(kViewportScissor, 0, 42) == StateWriteVerdict::Unchanged);
    SX_REQUIRE(shadow.dirty() == dirty_after_first);
    SX_REQUIRE(shadow.deduplicated() == 1);
    SX_REQUIRE(shadow.changed() == 1);
    SX_REQUIRE(shadow.writes() == 2);
    SX_REQUIRE(shadow.tracked() == 1);
}

void TestARepeatedValueIsDeduplicatedAcrossBatches() {
    GpuStateShadow shadow;
    SX_REQUIRE(shadow.Write(kPipeline, 0, 11) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.ConsumeDirty(kGraphicsDirtyGroups) == kPipeline);
    SX_REQUIRE(shadow.dirty() == kGroupNone);

    // The draw consumed the group, but the host still holds the value. Writing
    // it again is not a change and must not mark the group dirty for the next
    // draw.
    SX_REQUIRE(shadow.Write(kPipeline, 0, 11) == StateWriteVerdict::Unchanged);
    SX_REQUIRE(shadow.dirty() == kGroupNone);
    SX_REQUIRE(shadow.deduplicated() == 1);

    // A different value is a change again.
    SX_REQUIRE(shadow.Write(kPipeline, 0, 12) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.dirty() == kPipeline);
    SX_REQUIRE(shadow.changed() == 2);
}

void TestDirtyGroupsAreConsumedOnlyByTheMaskThatReadsThem() {
    GpuStateShadow shadow;
    SX_REQUIRE(shadow.Write(kPipeline, 0, 1) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.Write(kViewportScissor, 0, 2) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.Write(kDescriptorTable, 0, 3) == StateWriteVerdict::Changed);

    // A dispatch flushes the pipeline, root and descriptor groups but not a
    // viewport write, which no dispatch reads.
    const StateGroup for_compute = shadow.ConsumeDirty(kComputeDirtyGroups);
    SX_REQUIRE(for_compute == (kPipeline | kDescriptorTable));
    SX_REQUIRE(shadow.dirty() == kViewportScissor);

    // The next draw still sees the viewport write, and only it.
    const StateGroup for_graphics = shadow.ConsumeDirty(kGraphicsDirtyGroups);
    SX_REQUIRE(for_graphics == kViewportScissor);
    SX_REQUIRE(shadow.dirty() == kGroupNone);
}

void TestTheGraphicsAndComputeRootSignaturesAreDistinctGroups() {
    GpuStateShadow shadow;
    SX_REQUIRE(shadow.Write(kGraphicsRootSignature, 0, 0xA) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.ConsumeDirty(kComputeDirtyGroups) == kGroupNone);
    SX_REQUIRE(shadow.IsDirty(kGraphicsRootSignature));
    SX_REQUIRE(shadow.ConsumeDirty(kGraphicsDirtyGroups) == kGraphicsRootSignature);

    SX_REQUIRE(shadow.Write(kComputeRootSignature, 0, 0xB) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.ConsumeDirty(kGraphicsDirtyGroups) == kGroupNone);
    SX_REQUIRE(shadow.ConsumeDirty(kComputeDirtyGroups) == kComputeRootSignature);
}

void TestTheSameSlotInTwoGroupsIsTrackedApart() {
    GpuStateShadow shadow;
    SX_REQUIRE(shadow.Write(kVertexInput, 0, 1) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.Write(kIndexBuffer, 0, 2) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.tracked() == 2);
    SX_REQUIRE(shadow.dirty() == (kVertexInput | kIndexBuffer));

    uint64_t value = 0;
    SX_REQUIRE(shadow.Lookup(kVertexInput, 0, &value));
    SX_REQUIRE(value == 1);
    SX_REQUIRE(shadow.Lookup(kIndexBuffer, 0, &value));
    SX_REQUIRE(value == 2);

    // A rewrite of one leaves the other where it was.
    shadow.ConsumeDirty();
    SX_REQUIRE(shadow.Write(kVertexInput, 0, 3) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.Write(kIndexBuffer, 0, 2) == StateWriteVerdict::Unchanged);
    SX_REQUIRE(shadow.dirty() == kVertexInput);
}

void TestChangingOneSlotLeavesItsNeighboursClean() {
    GpuStateShadow shadow;
    SX_REQUIRE(shadow.Write(kOutputMerger, 0, 100) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.Write(kOutputMerger, 1, 200) == StateWriteVerdict::Changed);
    shadow.ConsumeDirty();

    SX_REQUIRE(shadow.Write(kOutputMerger, 0, 100) == StateWriteVerdict::Unchanged);
    SX_REQUIRE(shadow.Write(kOutputMerger, 1, 201) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.dirty() == kOutputMerger);
    SX_REQUIRE(shadow.changed() == 3);
    SX_REQUIRE(shadow.deduplicated() == 1);
}

void TestInvalidateMakesTheNextIdenticalWriteDirtyAgain() {
    GpuStateShadow shadow;
    SX_REQUIRE(shadow.Write(kRootArguments, 0, 5) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.Write(kViewportScissor, 0, 9) == StateWriteVerdict::Changed);
    shadow.ConsumeDirty();

    // A root signature change loses the root arguments the shadow recorded. The
    // next write of the same value must reach the host, not be deduplicated.
    shadow.Invalidate(kRootArguments);
    SX_REQUIRE(shadow.IsDirty(kRootArguments));
    SX_REQUIRE(!shadow.IsDirty(kViewportScissor));
    SX_REQUIRE(shadow.invalidations() == 1);
    SX_REQUIRE(shadow.Write(kRootArguments, 0, 5) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.dirty() == kRootArguments);

    // The viewport write was not invalidated and still deduplicates.
    SX_REQUIRE(shadow.Write(kViewportScissor, 0, 9) == StateWriteVerdict::Unchanged);
    SX_REQUIRE(shadow.dirty() == kRootArguments);
}

void TestResetForgetsEverythingAndZeroesTheCounters() {
    GpuStateShadow shadow;
    SX_REQUIRE(shadow.Write(kPipeline, 0, 1) == StateWriteVerdict::Changed);
    SX_REQUIRE(shadow.Write(kPipeline, 0, 1) == StateWriteVerdict::Unchanged);
    shadow.Invalidate(kPipeline);
    shadow.Reset();
    SX_REQUIRE(shadow.tracked() == 0);
    SX_REQUIRE(shadow.dirty() == kGroupNone);
    SX_REQUIRE(shadow.writes() == 0);
    SX_REQUIRE(shadow.changed() == 0);
    SX_REQUIRE(shadow.deduplicated() == 0);
    SX_REQUIRE(shadow.overflows() == 0);
    SX_REQUIRE(shadow.invalidations() == 0);
    // After a reset the same value is a first write again.
    SX_REQUIRE(shadow.Write(kPipeline, 0, 1) == StateWriteVerdict::Changed);
}

void TestAWriteWithNoGroupRecordsNothing() {
    GpuStateShadow shadow;
    SX_REQUIRE(shadow.Write(kGroupNone, 0, 1) == StateWriteVerdict::NoGroup);
    SX_REQUIRE(shadow.dirty() == kGroupNone);
    SX_REQUIRE(shadow.tracked() == 0);
    SX_REQUIRE(shadow.writes() == 0);
}

void TestEveryWriteVerdictHasAName() {
    SX_REQUIRE(StateWriteVerdictName(StateWriteVerdict::Changed) != nullptr);
    SX_REQUIRE(StateWriteVerdictName(StateWriteVerdict::Unchanged) != nullptr);
    SX_REQUIRE(StateWriteVerdictName(StateWriteVerdict::Overflow) != nullptr);
    SX_REQUIRE(StateWriteVerdictName(StateWriteVerdict::NoGroup) != nullptr);
}

// ---------------------------------------------------------------------------
// 2. The bounded shadow
// ---------------------------------------------------------------------------

void TestTheShadowIsBoundedAndAnOverflowIsConservativelyDirty() {
    GpuStateShadow shadow;
    // Fill the table with distinct slots of one group.
    for (uint32_t i = 0; i < GpuStateShadow::kCapacity; ++i) {
        SX_REQUIRE(shadow.Write(kDescriptorTable, i, i + 1) == StateWriteVerdict::Changed);
    }
    SX_REQUIRE(shadow.tracked() == GpuStateShadow::kCapacity);
    shadow.ConsumeDirty();

    // A slot the table has no room for is not guessed at. It is reported as an
    // overflow and the group is dirty, so the host sees the write.
    const uint32_t overflowing_slot = static_cast<uint32_t>(GpuStateShadow::kCapacity);
    SX_REQUIRE(shadow.Write(kDescriptorTable, overflowing_slot, 99) ==
               StateWriteVerdict::Overflow);
    SX_REQUIRE(shadow.IsDirty(kDescriptorTable));
    SX_REQUIRE(shadow.tracked() == GpuStateShadow::kCapacity);
    SX_REQUIRE(shadow.overflows() == 1);

    // Writing the overflowing slot again is still an overflow, not an unchanged
    // write: the shadow never stored the value, so it cannot say it repeats.
    shadow.ConsumeDirty();
    SX_REQUIRE(shadow.Write(kDescriptorTable, overflowing_slot, 99) ==
               StateWriteVerdict::Overflow);
    SX_REQUIRE(shadow.IsDirty(kDescriptorTable));
    SX_REQUIRE(shadow.overflows() == 2);

    // A slot the table already holds still deduplicates while the table is full.
    shadow.ConsumeDirty();
    SX_REQUIRE(shadow.Write(kDescriptorTable, 0, 1) == StateWriteVerdict::Unchanged);
    SX_REQUIRE(!shadow.IsDirty(kDescriptorTable));

    // An overflow in one group does not mark another group dirty.
    SX_REQUIRE(shadow.Write(kPipeline, 0, 5) == StateWriteVerdict::Overflow);
    SX_REQUIRE(shadow.IsDirty(kPipeline));
}

void TestLookupReturnsTheLastWrittenValueOnlyWhileHeld() {
    GpuStateShadow shadow;
    uint64_t value = 0;
    SX_REQUIRE(!shadow.Lookup(kPipeline, 3, &value));
    shadow.Write(kPipeline, 3, 0xDEADull);
    SX_REQUIRE(shadow.Lookup(kPipeline, 3, &value));
    SX_REQUIRE(value == 0xDEADull);
    shadow.Write(kPipeline, 3, 0xBEEFull);
    SX_REQUIRE(shadow.Lookup(kPipeline, 3, &value));
    SX_REQUIRE(value == 0xBEEFull);
    shadow.Invalidate(kPipeline);
    SX_REQUIRE(!shadow.Lookup(kPipeline, 3, &value));
}

// ---------------------------------------------------------------------------
// 3. The resolve table
// ---------------------------------------------------------------------------

void TestTheUseTableIsExhaustiveAndSound() {
    for (const SurfaceCompression state : kAllStates) {
        SX_REQUIRE(SurfaceCompressionName(state) != nullptr);
        for (const SurfaceConsumer consumer : kAllConsumers) {
            SX_REQUIRE(SurfaceConsumerName(consumer) != nullptr);
            const SurfaceUsePlan plan = PlanSurfaceUse(state, consumer);
            SX_REQUIRE(ResolveOpName(plan.op) != nullptr);

            if (state == SurfaceCompression::Uncompressed) {
                // Nothing to resolve and nothing to change.
                SX_REQUIRE(plan.op == ResolveOp::None);
                SX_REQUIRE(plan.after == SurfaceCompression::Uncompressed);
                SX_REQUIRE(!plan.resolves());
            }

            if (plan.resolves()) {
                SX_REQUIRE(state != SurfaceCompression::Uncompressed);
                SX_REQUIRE(plan.after == SurfaceCompression::Uncompressed);
            }

            if (consumer == SurfaceConsumer::RenderTarget) {
                // The render-target write path understands compression: it never
                // resolves, keeps a compressed surface compressed, and ends a
                // fast clear into the compressed state.
                SX_REQUIRE(plan.op == ResolveOp::None);
                SX_REQUIRE(!plan.resolves());
                if (state == SurfaceCompression::FastCleared) {
                    SX_REQUIRE(plan.after == SurfaceCompression::Compressed);
                } else {
                    SX_REQUIRE(plan.after == state);
                }
            } else {
                // Every other consumer reads the samples and leaves the surface
                // uncompressed.
                SX_REQUIRE(plan.after == SurfaceCompression::Uncompressed);
                if (state == SurfaceCompression::Compressed) {
                    SX_REQUIRE(plan.op == ResolveOp::Decompress);
                } else if (state == SurfaceCompression::FastCleared) {
                    SX_REQUIRE(plan.op == ResolveOp::ExpandFastClear);
                } else {
                    SX_REQUIRE(plan.op == ResolveOp::None);
                }
            }
        }
    }
}

void TestReadOnlyConsumersAreClassified() {
    SX_REQUIRE(IsReadOnlyConsumer(SurfaceConsumer::TextureSample));
    SX_REQUIRE(IsReadOnlyConsumer(SurfaceConsumer::ComputeRead));
    SX_REQUIRE(IsReadOnlyConsumer(SurfaceConsumer::CpuReadback));
    SX_REQUIRE(IsReadOnlyConsumer(SurfaceConsumer::Scanout));
    SX_REQUIRE(IsReadOnlyConsumer(SurfaceConsumer::CopySrc));
    SX_REQUIRE(!IsReadOnlyConsumer(SurfaceConsumer::RenderTarget));
    SX_REQUIRE(!IsReadOnlyConsumer(SurfaceConsumer::ComputeWrite));
    SX_REQUIRE(!IsReadOnlyConsumer(SurfaceConsumer::CopyDst));
}

void TestEveryResolveOpHasAName() {
    SX_REQUIRE(ResolveOpName(ResolveOp::None) != nullptr);
    SX_REQUIRE(ResolveOpName(ResolveOp::Decompress) != nullptr);
    SX_REQUIRE(ResolveOpName(ResolveOp::ExpandFastClear) != nullptr);
    SX_REQUIRE(ResolveOpName(ResolveOp::ClearToFastClear) != nullptr);
    SX_REQUIRE(ResolveOpName(ResolveOp::ClearDirect) != nullptr);
    SX_REQUIRE(ResolveOpName(ResolveOp::ResolveUnknown) != nullptr);
}

// ---------------------------------------------------------------------------
// 4. Per-surface tracking
// ---------------------------------------------------------------------------

void TestACompressedSurfaceResolvesOnceAndNotOnRepeatedReads() {
    for (const SurfaceConsumer consumer : kReadConsumers) {
        SurfaceResolveTracker tracker;
        // A full fast clear installs fast-clear metadata, then a render-target
        // write ends it into the compressed state without a resolve.
        const SurfaceClearPlan clear = tracker.OnClear(0x11u, true, true);
        SX_REQUIRE(clear.op == ResolveOp::ClearToFastClear);
        SX_REQUIRE(tracker.state() == SurfaceCompression::FastCleared);
        SX_REQUIRE(tracker.OnUse(SurfaceConsumer::RenderTarget) == ResolveOp::None);
        SX_REQUIRE(tracker.state() == SurfaceCompression::Compressed);
        SX_REQUIRE(tracker.resolves() == 0);

        // The first read decompresses; the next two reads of the same surface
        // emit nothing at all.
        SX_REQUIRE(tracker.OnUse(consumer) == ResolveOp::Decompress);
        SX_REQUIRE(tracker.state() == SurfaceCompression::Uncompressed);
        SX_REQUIRE(tracker.resolves() == 1);
        SX_REQUIRE(tracker.OnUse(consumer) == ResolveOp::None);
        SX_REQUIRE(tracker.OnUse(consumer) == ResolveOp::None);
        SX_REQUIRE(tracker.resolves() == 1);
    }
}

void TestAFastClearedSurfaceExpandsOnceAndNotOnRepeatedReads() {
    for (const SurfaceConsumer consumer : kReadConsumers) {
        SurfaceResolveTracker tracker;
        SX_REQUIRE(tracker.OnClear(0x22u, true, true).op == ResolveOp::ClearToFastClear);
        SX_REQUIRE(tracker.state() == SurfaceCompression::FastCleared);
        SX_REQUIRE(tracker.has_clear_tag());
        SX_REQUIRE(tracker.clear_tag() == 0x22u);

        SX_REQUIRE(tracker.OnUse(consumer) == ResolveOp::ExpandFastClear);
        SX_REQUIRE(tracker.state() == SurfaceCompression::Uncompressed);
        SX_REQUIRE(!tracker.has_clear_tag());
        SX_REQUIRE(tracker.resolves() == 1);
        for (int i = 0; i < 4; ++i) {
            SX_REQUIRE(tracker.OnUse(consumer) == ResolveOp::None);
        }
        SX_REQUIRE(tracker.resolves() == 1);
    }
}

void TestReadsAcrossDifferentConsumersResolveOnlyOnce() {
    SurfaceResolveTracker tracker;
    tracker.OnClear(1u, true, true);
    SX_REQUIRE(tracker.OnUse(SurfaceConsumer::TextureSample) == ResolveOp::ExpandFastClear);
    SX_REQUIRE(tracker.OnUse(SurfaceConsumer::ComputeRead) == ResolveOp::None);
    SX_REQUIRE(tracker.OnUse(SurfaceConsumer::CpuReadback) == ResolveOp::None);
    SX_REQUIRE(tracker.OnUse(SurfaceConsumer::Scanout) == ResolveOp::None);
    SX_REQUIRE(tracker.OnUse(SurfaceConsumer::CopySrc) == ResolveOp::None);
    SX_REQUIRE(tracker.resolves() == 1);
}

void TestARenderTargetWriteEndsFastClearWithoutAResolve() {
    SurfaceResolveTracker tracker;
    tracker.OnClear(7u, true, true);
    SX_REQUIRE(tracker.OnUse(SurfaceConsumer::RenderTarget) == ResolveOp::None);
    SX_REQUIRE(tracker.state() == SurfaceCompression::Compressed);
    SX_REQUIRE(tracker.resolves() == 0);
    // A second render-target use leaves it compressed: nothing to resolve.
    SX_REQUIRE(tracker.OnUse(SurfaceConsumer::RenderTarget) == ResolveOp::None);
    SX_REQUIRE(tracker.state() == SurfaceCompression::Compressed);
    // A reader then pays the one decompress.
    SX_REQUIRE(tracker.OnUse(SurfaceConsumer::TextureSample) == ResolveOp::Decompress);
    SX_REQUIRE(tracker.resolves() == 1);
}

void TestARedundantIdenticalClearIsSuppressed() {
    SurfaceResolveTracker tracker;
    const SurfaceClearPlan first = tracker.OnClear(0x1234u, true, true);
    SX_REQUIRE(!first.redundant);
    SX_REQUIRE(first.op == ResolveOp::ClearToFastClear);
    SX_REQUIRE(tracker.fast_clears() == 1);

    const SurfaceClearPlan repeat = tracker.OnClear(0x1234u, true, true);
    SX_REQUIRE(repeat.redundant);
    SX_REQUIRE(repeat.op == ResolveOp::None);
    SX_REQUIRE(repeat.after == SurfaceCompression::FastCleared);
    SX_REQUIRE(tracker.redundant_clears() == 1);
    SX_REQUIRE(tracker.fast_clears() == 1);
    SX_REQUIRE(tracker.state() == SurfaceCompression::FastCleared);

    // A clear to a different value is a real clear again.
    const SurfaceClearPlan other = tracker.OnClear(0x5678u, true, true);
    SX_REQUIRE(!other.redundant);
    SX_REQUIRE(other.op == ResolveOp::ClearToFastClear);
    SX_REQUIRE(tracker.clear_tag() == 0x5678u);
    SX_REQUIRE(tracker.fast_clears() == 2);
}

void TestTheClearTagCannotSurviveIntoAnotherState() {
    SurfaceResolveTracker tracker;
    tracker.OnClear(9u, true, true);
    SX_REQUIRE(tracker.OnUse(SurfaceConsumer::TextureSample) == ResolveOp::ExpandFastClear);
    SX_REQUIRE(!tracker.has_clear_tag());
    // The surface no longer holds the fast clear, so a second clear to the same
    // value is a real clear, not a suppressed one.
    const SurfaceClearPlan clear = tracker.OnClear(9u, true, true);
    SX_REQUIRE(!clear.redundant);
    SX_REQUIRE(clear.op == ResolveOp::ClearToFastClear);
    SX_REQUIRE(tracker.redundant_clears() == 0);
}

void TestAPartialClearEndsFastClearAndIsNotFastCleared() {
    SurfaceResolveTracker tracker;
    tracker.OnClear(3u, true, true);
    const SurfaceClearPlan partial = tracker.OnClear(3u, false, true);
    SX_REQUIRE(!partial.redundant);
    SX_REQUIRE(partial.op == ResolveOp::None);
    SX_REQUIRE(partial.after == SurfaceCompression::Compressed);
    SX_REQUIRE(tracker.state() == SurfaceCompression::Compressed);
    SX_REQUIRE(!tracker.has_clear_tag());

    // A partial clear of a compressed surface leaves it compressed.
    const SurfaceClearPlan again = tracker.OnClear(3u, false, true);
    SX_REQUIRE(again.op == ResolveOp::None);
    SX_REQUIRE(again.after == SurfaceCompression::Compressed);

    // A partial clear of an uncompressed surface leaves it uncompressed.
    SurfaceResolveTracker fresh;
    const SurfaceClearPlan fresh_plan = fresh.OnClear(1u, false, true);
    SX_REQUIRE(fresh_plan.op == ResolveOp::None);
    SX_REQUIRE(fresh_plan.after == SurfaceCompression::Uncompressed);
    SX_REQUIRE(fresh.state() == SurfaceCompression::Uncompressed);
}

void TestAClearWithoutFastClearSupportWritesDirectly() {
    SurfaceResolveTracker tracker;
    const SurfaceClearPlan from_uncompressed = tracker.OnClear(1u, true, false);
    SX_REQUIRE(from_uncompressed.op == ResolveOp::ClearDirect);
    SX_REQUIRE(from_uncompressed.after == SurfaceCompression::Uncompressed);
    SX_REQUIRE(tracker.state() == SurfaceCompression::Uncompressed);
    SX_REQUIRE(tracker.direct_clears() == 1);

    // A compressed surface cleared directly needs no decompress: the clear
    // overwrites every sample.
    tracker.OnClear(2u, true, true);
    tracker.OnUse(SurfaceConsumer::RenderTarget);
    SX_REQUIRE(tracker.state() == SurfaceCompression::Compressed);
    const SurfaceClearPlan from_compressed = tracker.OnClear(2u, true, false);
    SX_REQUIRE(from_compressed.op == ResolveOp::ClearDirect);
    SX_REQUIRE(from_compressed.after == SurfaceCompression::Uncompressed);
    SX_REQUIRE(tracker.state() == SurfaceCompression::Uncompressed);
    SX_REQUIRE(tracker.direct_clears() == 2);
}

void TestAClearWithoutFastClearSupportIsNeverSuppressed() {
    SurfaceResolveTracker tracker;
    SX_REQUIRE(tracker.OnClear(0xAAu, true, true).op == ResolveOp::ClearToFastClear);
    SX_REQUIRE(tracker.state() == SurfaceCompression::FastCleared);
    SX_REQUIRE(tracker.has_clear_tag());

    // The same value on a surface without fast-clear support must not be
    // suppressed: the surface cannot stay fast-cleared when the caller says the
    // fast-clear path is unavailable. The clear writes the samples directly.
    const SurfaceClearPlan direct = tracker.OnClear(0xAAu, true, false);
    SX_REQUIRE(!direct.redundant);
    SX_REQUIRE(direct.op == ResolveOp::ClearDirect);
    SX_REQUIRE(direct.after == SurfaceCompression::Uncompressed);
    SX_REQUIRE(tracker.state() == SurfaceCompression::Uncompressed);
    SX_REQUIRE(!tracker.has_clear_tag());
    SX_REQUIRE(tracker.redundant_clears() == 0);
    SX_REQUIRE(tracker.direct_clears() == 1);

    // The table itself pins the precedence: suppression needs fast-clear
    // support, everything else is a direct clear.
    const SurfaceClearPlan unsupported = PlanSurfaceClear(
        SurfaceCompression::FastCleared, true, false, true);
    SX_REQUIRE(!unsupported.redundant);
    SX_REQUIRE(unsupported.op == ResolveOp::ClearDirect);
    SX_REQUIRE(unsupported.after == SurfaceCompression::Uncompressed);

    const SurfaceClearPlan supported =
        PlanSurfaceClear(SurfaceCompression::FastCleared, true, true, true);
    SX_REQUIRE(supported.redundant);
    SX_REQUIRE(supported.op == ResolveOp::None);
    SX_REQUIRE(supported.after == SurfaceCompression::FastCleared);

    // After the direct clear the surface is uncompressed and the next use of
    // the same clear value is a real clear again.
    const SurfaceClearPlan again = tracker.OnClear(0xAAu, true, true);
    SX_REQUIRE(!again.redundant);
    SX_REQUIRE(again.op == ResolveOp::ClearToFastClear);
}

void TestTrackerResetStartsFresh() {
    SurfaceResolveTracker tracker;
    tracker.OnClear(4u, true, true);
    tracker.OnUse(SurfaceConsumer::TextureSample);
    tracker.Reset();
    SX_REQUIRE(tracker.state() == SurfaceCompression::Uncompressed);
    SX_REQUIRE(!tracker.has_clear_tag());
    SX_REQUIRE(tracker.resolves() == 0);
    SX_REQUIRE(tracker.fast_clears() == 0);
    SX_REQUIRE(tracker.redundant_clears() == 0);
    // The same clear value is a real clear after a reset, not a suppressed one.
    SX_REQUIRE(!tracker.OnClear(4u, true, true).redundant);
}

// ---------------------------------------------------------------------------
// 5. Keyed shadow and exhaustive sequences
// ---------------------------------------------------------------------------

void TestTheKeyedShadowTracksSurfacesApart() {
    SurfaceResolveShadow shadow;
    const BarrierKey a = SurfaceKey(g_surface_a);
    const BarrierKey b = SurfaceKey(g_surface_b);
    const BarrierKey a_copy = SurfaceKey(g_surface_a, 1);

    SX_REQUIRE(shadow.OnClear(a, 1u, true, true).op == ResolveOp::ClearToFastClear);
    SX_REQUIRE(shadow.OnClear(b, 2u, true, true).op == ResolveOp::ClearToFastClear);
    SX_REQUIRE(shadow.tracked() == 2);

    // The first read of `a` expands it, the first read of `b` expands it, and a
    // second read of either emits nothing.
    SX_REQUIRE(shadow.OnUse(a, SurfaceConsumer::TextureSample) == ResolveOp::ExpandFastClear);
    SX_REQUIRE(shadow.OnUse(b, SurfaceConsumer::TextureSample) == ResolveOp::ExpandFastClear);
    SX_REQUIRE(shadow.OnUse(a, SurfaceConsumer::TextureSample) == ResolveOp::None);
    SX_REQUIRE(shadow.OnUse(b, SurfaceConsumer::Scanout) == ResolveOp::None);
    SX_REQUIRE(shadow.resolves() == 2);

    // Another subresource of the same resource is a key of its own.
    SurfaceCompression state = SurfaceCompression::FastCleared;
    SX_REQUIRE(!shadow.StateOf(a_copy, &state));
    SX_REQUIRE(state == SurfaceCompression::FastCleared);
    SX_REQUIRE(shadow.OnUse(a_copy, SurfaceConsumer::TextureSample) == ResolveOp::None);
    SX_REQUIRE(shadow.tracked() == 3);
}

void TestTheKeyedShadowSeparatesDepthAndColourPlanes() {
    SurfaceResolveShadow shadow;
    const BarrierKey depth{g_surface_a, 0, Plane::Depth};
    const BarrierKey stencil{g_surface_a, 0, Plane::Stencil};
    const BarrierKey colour{g_surface_a, 0, Plane::Color};
    shadow.OnClear(depth, 1u, true, true);
    shadow.OnUse(depth, SurfaceConsumer::RenderTarget);
    SX_REQUIRE(shadow.OnUse(depth, SurfaceConsumer::TextureSample) == ResolveOp::Decompress);
    // The stencil and colour keys of the same resource were never touched.
    SX_REQUIRE(shadow.OnUse(stencil, SurfaceConsumer::TextureSample) == ResolveOp::None);
    SX_REQUIRE(shadow.OnUse(colour, SurfaceConsumer::TextureSample) == ResolveOp::None);
    SX_REQUIRE(shadow.resolves() == 1);
}

void TestReleasedSurfaceStartsFresh() {
    SurfaceResolveShadow shadow;
    const BarrierKey a = SurfaceKey(g_surface_a);
    shadow.OnClear(a, 5u, true, true);
    SX_REQUIRE(shadow.OnClear(a, 5u, true, true).redundant);
    SX_REQUIRE(shadow.OnUse(a, SurfaceConsumer::RenderTarget) == ResolveOp::None);
    SurfaceCompression state = SurfaceCompression::Uncompressed;
    SX_REQUIRE(shadow.StateOf(a, &state));
    SX_REQUIRE(state == SurfaceCompression::Compressed);

    // The resource is released and a new one reuses its address. The old
    // compressed state and clear tag must not survive: the same clear value is
    // a real clear again and a use of the fresh surface resolves nothing.
    shadow.Release(a);
    SX_REQUIRE(shadow.tracked() == 0);
    SX_REQUIRE(shadow.releases() == 1);
    SX_REQUIRE(!shadow.StateOf(a, nullptr));
    SX_REQUIRE(shadow.OnUse(a, SurfaceConsumer::TextureSample) == ResolveOp::None);
    const SurfaceClearPlan fresh_clear = shadow.OnClear(a, 5u, true, true);
    SX_REQUIRE(!fresh_clear.redundant);
    SX_REQUIRE(fresh_clear.op == ResolveOp::ClearToFastClear);
}

void TestAnOverflowedSurfaceIsAnsweredConservatively() {
    SurfaceResolveShadow shadow;
    BarrierKey keys[SurfaceResolveShadow::kCapacity];
    int objects[SurfaceResolveShadow::kCapacity] = {};
    for (size_t i = 0; i < SurfaceResolveShadow::kCapacity; ++i) {
        keys[i] = SurfaceKey(&objects[i]);
        SX_REQUIRE(shadow.OnUse(keys[i], SurfaceConsumer::TextureSample) == ResolveOp::None);
    }
    SX_REQUIRE(shadow.tracked() == SurfaceResolveShadow::kCapacity);

    // The table is full, so the next surface cannot be tracked. Every use of it
    // is resolved rather than being treated as already current.
    const BarrierKey extra = SurfaceKey(g_surface_c);
    SX_REQUIRE(shadow.OnUse(extra, SurfaceConsumer::TextureSample) == ResolveOp::ResolveUnknown);
    SX_REQUIRE(shadow.OnUse(extra, SurfaceConsumer::TextureSample) == ResolveOp::ResolveUnknown);
    SX_REQUIRE(shadow.untracked_uses() == 2);
    SX_REQUIRE(shadow.OnClear(extra, 1u, true, true).op == ResolveOp::ClearDirect);
    SX_REQUIRE(shadow.untracked_clears() == 1);
    SX_REQUIRE(shadow.tracked() == SurfaceResolveShadow::kCapacity);

    // The surfaces the table does hold are unaffected.
    SX_REQUIRE(shadow.OnUse(keys[0], SurfaceConsumer::TextureSample) == ResolveOp::None);
}

void TestAnOverflowedSurfaceStaysConservativeAfterARelease() {
    SurfaceResolveShadow shadow;
    SX_REQUIRE(!shadow.overflowed());
    BarrierKey keys[SurfaceResolveShadow::kCapacity];
    int objects[SurfaceResolveShadow::kCapacity] = {};
    for (size_t i = 0; i < SurfaceResolveShadow::kCapacity; ++i) {
        keys[i] = SurfaceKey(&objects[i]);
        SX_REQUIRE(shadow.OnUse(keys[i], SurfaceConsumer::TextureSample) == ResolveOp::None);
    }

    // The table is full. A render-target write of the overflowed surface is
    // answered conservatively and may have left it compressed.
    SX_REQUIRE(!shadow.overflowed());
    const BarrierKey extra = SurfaceKey(g_surface_c);
    SX_REQUIRE(shadow.OnUse(extra, SurfaceConsumer::RenderTarget) == ResolveOp::ResolveUnknown);
    SX_REQUIRE(shadow.overflowed());
    SX_REQUIRE(shadow.untracked_uses() == 1);

    // Releasing another surface frees a slot, but the overflowed surface must
    // not be inserted as a fresh uncompressed tracker: the read would skip the
    // decompress of whatever the render-target write left behind. The limit is
    // sticky for the lifetime of the shadow, so the freed slot stays unused
    // and a re-used key is conservative too.
    shadow.Release(keys[0]);
    SX_REQUIRE(shadow.tracked() == SurfaceResolveShadow::kCapacity - 1);
    SX_REQUIRE(shadow.OnUse(extra, SurfaceConsumer::TextureSample) ==
               ResolveOp::ResolveUnknown);
    SX_REQUIRE(shadow.OnUse(keys[0], SurfaceConsumer::TextureSample) ==
               ResolveOp::ResolveUnknown);
    SX_REQUIRE(shadow.tracked() == SurfaceResolveShadow::kCapacity - 1);
    SX_REQUIRE(shadow.untracked_uses() == 3);

    // Only Reset clears the sticky overflow and lets tracking resume.
    shadow.Reset();
    SX_REQUIRE(!shadow.overflowed());
    SX_REQUIRE(shadow.OnUse(extra, SurfaceConsumer::TextureSample) == ResolveOp::None);
    SX_REQUIRE(shadow.tracked() == 1);
}

void TestAnOverflowedPartialClearStaysConservativeAfterARelease() {
    SurfaceResolveShadow shadow;
    BarrierKey keys[SurfaceResolveShadow::kCapacity];
    int objects[SurfaceResolveShadow::kCapacity] = {};
    for (size_t i = 0; i < SurfaceResolveShadow::kCapacity; ++i) {
        keys[i] = SurfaceKey(&objects[i]);
        SX_REQUIRE(shadow.OnUse(keys[i], SurfaceConsumer::TextureSample) == ResolveOp::None);
    }

    // A partial clear of an overflowed surface changes nothing the table can
    // record, and it marks the limit sticky.
    const BarrierKey extra = SurfaceKey(g_surface_c);
    const SurfaceClearPlan overflow_clear = shadow.OnClear(extra, 7u, false, true);
    SX_REQUIRE(overflow_clear.op == ResolveOp::None);
    SX_REQUIRE(!overflow_clear.redundant);
    SX_REQUIRE(shadow.overflowed());
    SX_REQUIRE(shadow.untracked_clears() == 1);

    // After a Release the surface is still unknown: the partial clear may have
    // gone over a compressed surface and no state was recorded for it.
    shadow.Release(keys[0]);
    SX_REQUIRE(shadow.tracked() == SurfaceResolveShadow::kCapacity - 1);
    SX_REQUIRE(shadow.OnUse(extra, SurfaceConsumer::TextureSample) ==
               ResolveOp::ResolveUnknown);
    SX_REQUIRE(shadow.tracked() == SurfaceResolveShadow::kCapacity - 1);
    SX_REQUIRE(shadow.untracked_uses() == 1);
}

void TestAnInvalidKeyIsAnsweredConservatively() {
    SurfaceResolveShadow shadow;
    const BarrierKey invalid{};
    SX_REQUIRE(shadow.OnUse(invalid, SurfaceConsumer::TextureSample) ==
               ResolveOp::ResolveUnknown);
    SX_REQUIRE(shadow.OnClear(invalid, 1u, true, true).op == ResolveOp::ClearDirect);
    SX_REQUIRE(shadow.OnClear(invalid, 1u, false, true).op == ResolveOp::None);
    SX_REQUIRE(shadow.tracked() == 0);
}

void TestTheKeyedShadowResetForgetsTracksAndCounters() {
    SurfaceResolveShadow shadow;
    shadow.OnClear(SurfaceKey(g_surface_a), 1u, true, true);
    shadow.OnUse(SurfaceKey(g_surface_a), SurfaceConsumer::TextureSample);
    shadow.Reset();
    SX_REQUIRE(shadow.tracked() == 0);
    SX_REQUIRE(shadow.resolves() == 0);
    SX_REQUIRE(shadow.untracked_uses() == 0);
    SX_REQUIRE(shadow.untracked_clears() == 0);
    SX_REQUIRE(shadow.releases() == 0);
    SX_REQUIRE(shadow.OnUse(SurfaceKey(g_surface_a), SurfaceConsumer::TextureSample) ==
               ResolveOp::None);
}

// One event of the exhaustive sequence walk. The first four are clears, the
// rest are uses by one consumer each.
enum class Event : uint8_t {
    ClearFullFastTagA = 0,
    ClearFullFastTagB = 1,
    ClearFullDirect = 2,
    ClearPartial = 3,
    UseRenderTarget = 4,
    UseTextureSample = 5,
    UseComputeRead = 6,
    UseComputeWrite = 7,
    UseCpuReadback = 8,
    UseScanout = 9,
    UseCopySrc = 10,
    UseCopyDst = 11,
};
constexpr size_t kEventCount = 12;

SurfaceConsumer ConsumerOfEvent(Event event) {
    switch (event) {
        case Event::UseRenderTarget: return SurfaceConsumer::RenderTarget;
        case Event::UseTextureSample: return SurfaceConsumer::TextureSample;
        case Event::UseComputeRead: return SurfaceConsumer::ComputeRead;
        case Event::UseComputeWrite: return SurfaceConsumer::ComputeWrite;
        case Event::UseCpuReadback: return SurfaceConsumer::CpuReadback;
        case Event::UseScanout: return SurfaceConsumer::Scanout;
        case Event::UseCopySrc: return SurfaceConsumer::CopySrc;
        case Event::UseCopyDst: return SurfaceConsumer::CopyDst;
        default: return SurfaceConsumer::RenderTarget;
    }
}

// Applies one event to `tracker` and checks every invariant that must hold for
// the step. Returns true so a caller can use it in an expression.
bool CheckStep(SurfaceResolveTracker& tracker, Event event) {
    if (event == Event::ClearFullFastTagA || event == Event::ClearFullFastTagB ||
        event == Event::ClearFullDirect || event == Event::ClearPartial) {
        const SurfaceCompression before = tracker.state();
        const bool had_tag = tracker.has_clear_tag();
        const uint32_t old_tag = tracker.clear_tag();
        const uint32_t tag = event == Event::ClearFullFastTagB ? 2u : 1u;
        const bool full = event != Event::ClearPartial;
        const bool fast = event != Event::ClearFullDirect;
        const SurfaceClearPlan plan = tracker.OnClear(tag, full, fast);
        const SurfaceClearPlan expected =
            PlanSurfaceClear(before, full, fast, had_tag && old_tag == tag);
        SX_REQUIRE(plan.op == expected.op);
        SX_REQUIRE(plan.after == expected.after);
        SX_REQUIRE(plan.redundant == expected.redundant);
        // A clear never resolves.
        SX_REQUIRE(!(plan.op == ResolveOp::Decompress || plan.op == ResolveOp::ExpandFastClear ||
                     plan.op == ResolveOp::ResolveUnknown));
        SX_REQUIRE(tracker.state() == plan.after);
        // A tag exists if and only if the surface is fast-cleared.
        SX_REQUIRE(tracker.has_clear_tag() ==
                   (tracker.state() == SurfaceCompression::FastCleared));
        // A suppressed clear leaves the surface exactly where it was.
        if (plan.redundant) {
            SX_REQUIRE(before == SurfaceCompression::FastCleared);
            SX_REQUIRE(plan.op == ResolveOp::None);
            SX_REQUIRE(tracker.state() == before);
            SX_REQUIRE(tracker.clear_tag() == old_tag);
        }
        return true;
    }

    const SurfaceConsumer consumer = ConsumerOfEvent(event);
    const SurfaceCompression before = tracker.state();
    const ResolveOp op = tracker.OnUse(consumer);
    const SurfaceUsePlan expected = PlanSurfaceUse(before, consumer);
    SX_REQUIRE(op == expected.op);
    SX_REQUIRE(tracker.state() == expected.after);

    if (before == SurfaceCompression::Uncompressed) SX_REQUIRE(op == ResolveOp::None);
    if (consumer == SurfaceConsumer::RenderTarget) {
        SX_REQUIRE(op == ResolveOp::None);
        const SurfaceCompression after_wanted =
            before == SurfaceCompression::FastCleared ? SurfaceCompression::Compressed : before;
        SX_REQUIRE(tracker.state() == after_wanted);
    } else {
        // A sample consumer resolves the metadata it found exactly once and
        // leaves the surface uncompressed.
        SX_REQUIRE(tracker.state() == SurfaceCompression::Uncompressed);
        if (before == SurfaceCompression::Compressed) SX_REQUIRE(op == ResolveOp::Decompress);
        if (before == SurfaceCompression::FastCleared) {
            SX_REQUIRE(op == ResolveOp::ExpandFastClear);
        }
        if (IsReadOnlyConsumer(consumer)) {
            // Repeating the same read costs nothing.
            SurfaceResolveTracker probe = tracker;
            SX_REQUIRE(probe.OnUse(consumer) == ResolveOp::None);
        }
    }
    SX_REQUIRE(tracker.has_clear_tag() ==
               (tracker.state() == SurfaceCompression::FastCleared));
    return true;
}

struct SequenceCounts {
    uint64_t sequences = 0;
    uint64_t steps = 0;
    uint64_t resolves = 0;
};

void WalkSequences(SurfaceResolveTracker tracker, Event event, int remaining,
                   SequenceCounts& counts) {
    const uint32_t resolves_before = tracker.resolves();
    CheckStep(tracker, event);
    counts.steps += 1;
    const uint32_t gained = tracker.resolves() - resolves_before;
    SX_REQUIRE(gained <= 1);
    counts.resolves += gained;
    if (remaining <= 1) {
        counts.sequences += 1;
        return;
    }
    for (size_t next = 0; next < kEventCount; ++next) {
        WalkSequences(tracker, static_cast<Event>(next), remaining - 1, counts);
    }
}

void TestEveryShortSequenceOfClearsAndUsesIsSound() {
    SequenceCounts counts;
    for (size_t first = 0; first < kEventCount; ++first) {
        SurfaceResolveTracker tracker;
        WalkSequences(tracker, static_cast<Event>(first), 5, counts);
    }
    // 12^5 sequences of length 5, and every prefix of one to five events was
    // walked, so the step count is the sum of the powers of 12 up to the fifth.
    uint64_t expected_sequences = 1;
    uint64_t expected_steps = 0;
    uint64_t power = 1;
    for (int i = 1; i <= 5; ++i) {
        power *= 12;
        expected_steps += power;
        expected_sequences = power;
    }
    SX_REQUIRE(counts.sequences == expected_sequences);
    SX_REQUIRE(counts.steps == expected_steps);
    SX_REQUIRE(counts.resolves > 0);
    std::printf("  exhaustive sequences: %llu sequences, %llu steps, %llu resolves\n",
                static_cast<unsigned long long>(counts.sequences),
                static_cast<unsigned long long>(counts.steps),
                static_cast<unsigned long long>(counts.resolves));
}

}  // namespace

int main() {
    TestAFirstWriteMarksItsGroupDirty();
    TestARepeatedValueIsDeduplicatedWithinABatch();
    TestARepeatedValueIsDeduplicatedAcrossBatches();
    TestDirtyGroupsAreConsumedOnlyByTheMaskThatReadsThem();
    TestTheGraphicsAndComputeRootSignaturesAreDistinctGroups();
    TestTheSameSlotInTwoGroupsIsTrackedApart();
    TestChangingOneSlotLeavesItsNeighboursClean();
    TestInvalidateMakesTheNextIdenticalWriteDirtyAgain();
    TestResetForgetsEverythingAndZeroesTheCounters();
    TestAWriteWithNoGroupRecordsNothing();
    TestEveryWriteVerdictHasAName();

    TestTheShadowIsBoundedAndAnOverflowIsConservativelyDirty();
    TestLookupReturnsTheLastWrittenValueOnlyWhileHeld();

    TestTheUseTableIsExhaustiveAndSound();
    TestReadOnlyConsumersAreClassified();
    TestEveryResolveOpHasAName();

    TestACompressedSurfaceResolvesOnceAndNotOnRepeatedReads();
    TestAFastClearedSurfaceExpandsOnceAndNotOnRepeatedReads();
    TestReadsAcrossDifferentConsumersResolveOnlyOnce();
    TestARenderTargetWriteEndsFastClearWithoutAResolve();
    TestARedundantIdenticalClearIsSuppressed();
    TestTheClearTagCannotSurviveIntoAnotherState();
    TestAPartialClearEndsFastClearAndIsNotFastCleared();
    TestAClearWithoutFastClearSupportWritesDirectly();
    TestAClearWithoutFastClearSupportIsNeverSuppressed();
    TestTrackerResetStartsFresh();

    TestTheKeyedShadowTracksSurfacesApart();
    TestTheKeyedShadowSeparatesDepthAndColourPlanes();
    TestReleasedSurfaceStartsFresh();
    TestAnOverflowedSurfaceIsAnsweredConservatively();
    TestAnOverflowedSurfaceStaysConservativeAfterARelease();
    TestAnOverflowedPartialClearStaysConservativeAfterARelease();
    TestAnInvalidKeyIsAnsweredConservatively();
    TestTheKeyedShadowResetForgetsTracksAndCounters();
    TestEveryShortSequenceOfClearsAndUsesIsSound();

    std::printf("test_i345_gpu_state_shadow: all checks passed\n");
    return 0;
}
