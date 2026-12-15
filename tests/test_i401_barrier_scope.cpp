// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers issue #401: the barrier decisions a command list makes before it asks
// the host for anything.
//
// Every check here runs without a device, because the decision layer holds no
// device: a barrier is a decision over the stages a list recorded, the state it
// believes a resource is in, and the keys it knows apart. Four groups.
//
//  * Scoping. A full drain's producer side narrows to the stages the list
//    recorded and never to nothing; a drain scoped to resources is refused when
//    the list has no resource to scope it to, when the title named a range
//    nothing owns, when the stage pair is not a handoff this layer admits, and
//    when there are more resources than one barrier should carry.
//  * Coalescing. Two transitions of one subresource with nothing between them
//    are one, a pair that returns the subresource to where it started is none,
//    and a state the batch was handed is never rewritten.
//  * Depth and colour, tracked apart. A copy of a depth texture is its own
//    resource: a later write to the depth texture leaves the copy alone, a
//    barrier on one is not a barrier on the other, and the pair shares no
//    barrier domain.
//  * Buffer barriers. An enhanced buffer barrier is passed through when it
//    changes access, narrowed when it does not, folded when it repeats, and
//    dropped when it names no stage at all.

#include <cstdint>
#include <cstdio>

#include "blackwall/gpu/barrier_scope.h"

#include "sx_check.h"

using namespace blackwall::gpu::barriers;

namespace {

// Stand-ins for host resources. Only their addresses matter.
int g_depth_texture_object = 0;
int g_color_copy_object = 0;
int g_buffer_a_object = 0;
int g_buffer_b_object = 0;
int g_render_target_object = 0;

const void* const g_depth_texture = &g_depth_texture_object;
const void* const g_color_copy = &g_color_copy_object;
const void* const g_buffer_a = &g_buffer_a_object;
const void* const g_buffer_b = &g_buffer_b_object;
const void* const g_render_target = &g_render_target_object;

// A state word, in the shape the host uses for one. The value only has to be
// distinct; this layer never reads it.
constexpr uint32_t kStateCommon = 0;
constexpr uint32_t kStateUav = 1u << 2;
constexpr uint32_t kStateCopyDest = 1u << 3;
constexpr uint32_t kStateCopySource = 1u << 4;

BarrierKey DepthKey(const void* resource = g_depth_texture) {
    return BarrierKey{resource, 0, Plane::Depth};
}
BarrierKey ColorCopyKey(const void* resource = g_color_copy) {
    return BarrierKey{resource, 0, Plane::Color};
}

// ---------------------------------------------------------------------------
// 1. Keys, planes and domains
// ---------------------------------------------------------------------------

void TestPlaneOfEveryResourceShape() {
    // A buffer has one plane whatever its format fields say.
    SX_REQUIRE(PlaneOf(true, false, false, kAllSubresources, false) == Plane::Buffer);
    // A colour texture is a colour plane.
    SX_REQUIRE(PlaneOf(false, false, false, 0, false) == Plane::Color);
    // A depth-only format has a depth plane, and no stencil plane to name.
    SX_REQUIRE(PlaneOf(false, true, false, 0, false) == Plane::Depth);
    SX_REQUIRE(PlaneOf(false, true, false, 0, true) == Plane::Depth);
    // A combined format carries both, so the barrier says which one it is.
    SX_REQUIRE(PlaneOf(false, true, true, 0, false) == Plane::Depth);
    SX_REQUIRE(PlaneOf(false, true, true, 0, true) == Plane::Stencil);
}

void TestKeyIdentityIncludesSubresourceAndPlane() {
    const BarrierKey whole{g_depth_texture, kAllSubresources, Plane::Depth};
    const BarrierKey mip0{g_depth_texture, 0, Plane::Depth};
    const BarrierKey stencil{g_depth_texture, 0, Plane::Stencil};
    SX_REQUIRE(whole != mip0);
    SX_REQUIRE(mip0 != stencil);
    SX_REQUIRE((mip0 == BarrierKey{g_depth_texture, 0, Plane::Depth}));
    SX_REQUIRE(whole.valid());
    SX_REQUIRE(!BarrierKey{}.valid());
}

void TestOnlyTheSameKeySharesADomain() {
    const BarrierKey depth = DepthKey();
    const BarrierKey copy = ColorCopyKey();
    SX_REQUIRE(SharesBarrierDomain(depth, DepthKey()));
    SX_REQUIRE(!SharesBarrierDomain(depth, copy));
    // The bias toward caution: two subresources of one texture are different
    // domains, because a barrier of one says nothing about the other.
    SX_REQUIRE(!SharesBarrierDomain(BarrierKey{g_depth_texture, 0, Plane::Depth},
                                    BarrierKey{g_depth_texture, 1, Plane::Depth}));
    // The stencil plane of one subresource is not the depth plane of it.
    SX_REQUIRE(!SharesBarrierDomain(BarrierKey{g_depth_texture, 0, Plane::Depth},
                                    BarrierKey{g_depth_texture, 0, Plane::Stencil}));
}

// ---------------------------------------------------------------------------
// 2. Scoping a full drain
// ---------------------------------------------------------------------------

void TestAFullDrainNarrowsToTheStagesTheListRecorded() {
    // A list that only dispatched compute and copied. Its drain waits for those
    // stages and not for the raster ones it never ran.
    const DrainScope scope = PlanFullDrain(kStageAllShading | kStageCopy, kStageAll, kStageAll,
                                           kAccessUnorderedAccess, kAccessUnorderedAccess);
    SX_REQUIRE(scope.narrowed());
    SX_REQUIRE(scope.verdict == DrainVerdict::Narrowed);
    SX_REQUIRE(scope.sync_before == (kStageAllShading | kStageCopy));
    // The consumer side is never narrowed by this layer: the stages after the
    // barrier are not known when it is recorded.
    SX_REQUIRE(scope.sync_after == kStageAll);
    SX_REQUIRE(scope.access_before == kAccessUnorderedAccess);
}

void TestAFullDrainNeverNarrowsToNothing() {
    // The list recorded nothing, so there is no producer to narrow to and the
    // request stands. A queue-level barrier names another list's work.
    const DrainScope empty = PlanFullDrain(kStageNone, kStageAll, kStageAll,
                                           kAccessUnorderedAccess, kAccessUnorderedAccess);
    SX_REQUIRE(!empty.narrowed());
    SX_REQUIRE(empty.verdict == DrainVerdict::NoStagesRecorded);
    SX_REQUIRE(empty.sync_before == kStageAll);

    // The list ran work, but none of it in the scope the caller named.
    const DrainScope outside = PlanFullDrain(kStageCopy, kStageAllShading, kStageAllShading,
                                             kAccessUnorderedAccess, kAccessUnorderedAccess);
    SX_REQUIRE(!outside.narrowed());
    SX_REQUIRE(outside.verdict == DrainVerdict::NothingRecorded);
    SX_REQUIRE(outside.sync_before == kStageAllShading);
}

void TestAFullDrainWithNoScopeAtAllIsNamed() {
    const DrainScope scope = PlanFullDrain(kStageDraw, kStageNone, kStageNone, kAccessNone,
                                           kAccessNone);
    SX_REQUIRE(scope.verdict == DrainVerdict::EmptyRequest);
    SX_REQUIRE(!scope.narrowed());
}

void TestADrainNarrowedToAPartialRequestKeepsTheIntersection() {
    // The caller waits for draw and shading work; the list recorded draw, copy
    // and clear. Only the recorded part of the request survives.
    const DrainScope scope = PlanFullDrain(kStageDraw | kStageCopy | kStageClearUav,
                                           kStageDraw | kStageAllShading, kStageCopy,
                                           kAccessUnorderedAccess, kAccessCopyDest);
    SX_REQUIRE(scope.narrowed());
    SX_REQUIRE(scope.sync_before == kStageDraw);
    SX_REQUIRE(scope.sync_after == kStageCopy);
    SX_REQUIRE(scope.access_after == kAccessCopyDest);
}

// ---------------------------------------------------------------------------
// 3. Scoping a drain to resources
// ---------------------------------------------------------------------------

void TestADrainToResourcesIsScopedWhenTheListHoldsThem() {
    UavScopeRequest request;
    request.producers = kStageDraw | kStageAllShading;
    request.consumers = kStageClearUav | kStageCopy;
    request.access_before = kAccessUnorderedAccess;
    request.access_after = kAccessCopyDest;
    request.target_count = 2;
    const UavScope scope = PlanUavScope(request);
    SX_REQUIRE(scope.scoped());
    SX_REQUIRE(scope.verdict == UavVerdict::Scoped);
    SX_REQUIRE(scope.sync_before == (kStageDraw | kStageAllShading));
    SX_REQUIRE(scope.sync_after == (kStageClearUav | kStageCopy));
    SX_REQUIRE(scope.access_before == kAccessUnorderedAccess);
    SX_REQUIRE(scope.access_after == kAccessCopyDest);
}

void TestADrainStaysBroadWhenThereIsNothingToScopeItTo() {
    UavScopeRequest request;
    request.producers = kStageAllShading;
    request.consumers = kStageCopy;
    request.target_count = 0;
    request.range_resolved = false;
    const UavScope unresolved = PlanUavScope(request);
    SX_REQUIRE(!unresolved.scoped());
    SX_REQUIRE(unresolved.verdict == UavVerdict::UnresolvedRange);

    request.range_resolved = true;
    const UavScope unbound = PlanUavScope(request);
    SX_REQUIRE(!unbound.scoped());
    SX_REQUIRE(unbound.verdict == UavVerdict::NoBoundTargets);
}

void TestADrainStaysBroadPastTheTargetLimit() {
    UavScopeRequest request;
    request.producers = kStageAllShading;
    request.consumers = kStageCopy;
    request.target_count = kMaxScopedTargets;
    SX_REQUIRE(PlanUavScope(request).scoped());
    request.target_count = kMaxScopedTargets + 1;
    SX_REQUIRE(PlanUavScope(request).verdict == UavVerdict::TooManyTargets);
}

void TestAStagePairThatIsNotAHandoffIsRefused() {
    // A pure copy-source producer is not a stage that writes an unordered
    // access view, so the pair is not one this layer describes.
    UavScopeRequest request;
    request.producers = kStageCopy;
    request.consumers = kStageCopy;
    request.target_count = 1;
    SX_REQUIRE(PlanUavScope(request).verdict == UavVerdict::RefusedStagePair);

    // An access pair that changes an unordered-access view into something other
    // than a copy destination is a transition, not a scoped barrier.
    request.producers = kStageAllShading;
    request.consumers = kStageCopy;
    request.access_after = kAccessShaderRead;
    SX_REQUIRE(PlanUavScope(request).verdict == UavVerdict::RefusedStagePair);
}

void TestEveryVerdictHasAName() {
    SX_REQUIRE(UavVerdictName(UavVerdict::Scoped) != nullptr);
    SX_REQUIRE(UavVerdictName(UavVerdict::UnresolvedRange) != nullptr);
    SX_REQUIRE(UavVerdictName(UavVerdict::NoBoundTargets) != nullptr);
    SX_REQUIRE(UavVerdictName(UavVerdict::TooManyTargets) != nullptr);
    SX_REQUIRE(UavVerdictName(UavVerdict::RefusedStagePair) != nullptr);
    SX_REQUIRE(DrainVerdictName(DrainVerdict::Narrowed) != nullptr);
    SX_REQUIRE(DrainVerdictName(DrainVerdict::NothingRecorded) != nullptr);
    SX_REQUIRE(DrainVerdictName(DrainVerdict::NoStagesRecorded) != nullptr);
    SX_REQUIRE(DrainVerdictName(DrainVerdict::EmptyRequest) != nullptr);
}

// ---------------------------------------------------------------------------
// 4. Coalescing transitions
// ---------------------------------------------------------------------------

void TestAdjacentTransitionsOfOneSubresourceBecomeOne() {
    const BarrierKey key{g_render_target, 0, Plane::Color};
    TransitionBatch batch;
    SX_REQUIRE(batch.Add(TransitionRequest{key, kStateCommon, kStateCopyDest}).records());
    const TransitionPlan second =
        batch.Add(TransitionRequest{key, kStateCopyDest, kStateCopySource});
    SX_REQUIRE(second.verdict == TransitionVerdict::FoldedIntoPrevious);
    SX_REQUIRE(batch.emitted() == 1);
    SX_REQUIRE(batch.requests() == 2);
    SX_REQUIRE(batch.folded() == 1);
    // The one op that survives spans the whole batch.
    SX_REQUIRE(batch.ops()[0].before == kStateCommon);
    SX_REQUIRE(batch.ops()[0].after == kStateCopySource);
    SX_REQUIRE(batch.ops()[0].folded == 2);
}

void TestARoundTripWithNothingBetweenItIsNoTransition() {
    const BarrierKey key{g_render_target, 0, Plane::Color};
    TransitionBatch batch;
    SX_REQUIRE(batch.Add(TransitionRequest{key, kStateCommon, kStateCopyDest}).records());
    const TransitionPlan back =
        batch.Add(TransitionRequest{key, kStateCopyDest, kStateCommon});
    SX_REQUIRE(back.verdict == TransitionVerdict::RoundTripCancelled);
    SX_REQUIRE(batch.emitted() == 0);
    SX_REQUIRE(batch.cancelled() == 1);
}

void TestARoundTripCancelsOnlyItsOwnKey() {
    const BarrierKey a{g_render_target, 0, Plane::Color};
    const BarrierKey b{g_color_copy, 0, Plane::Color};
    TransitionBatch batch;
    SX_REQUIRE(batch.Add(TransitionRequest{a, kStateCommon, kStateCopyDest}).records());
    SX_REQUIRE(batch.Add(TransitionRequest{b, kStateCommon, kStateCopySource}).records());
    // The second transition of `a` returns it to where it started. The other
    // key's transition sat between them and touches nothing of `a`, so the pair
    // still cancels.
    SX_REQUIRE(!batch.Add(TransitionRequest{a, kStateCopyDest, kStateCommon}).records());
    SX_REQUIRE(batch.emitted() == 1);
    SX_REQUIRE(batch.cancelled() == 1);
    // The surviving barrier is the other key's, and its place in the batch did
    // not change when the cancelled one left.
    SX_REQUIRE(batch.ops()[0].key == b);
    SX_REQUIRE(batch.ops()[0].before == kStateCommon);
    SX_REQUIRE(batch.ops()[0].after == kStateCopySource);
}

void TestATransitionWithOneStateOnBothSidesRecordsNothing() {
    const BarrierKey key{g_render_target, 0, Plane::Color};
    TransitionBatch batch;
    const TransitionPlan plan =
        batch.Add(TransitionRequest{key, kStateCopySource, kStateCopySource});
    SX_REQUIRE(plan.verdict == TransitionVerdict::SameState);
    SX_REQUIRE(batch.emitted() == 0);
    SX_REQUIRE(batch.redundant() == 1);
}

void TestABarrierWithoutAResourceIsLeftToTheCaller() {
    TransitionBatch batch;
    const TransitionPlan plan = batch.Add(TransitionRequest{BarrierKey{}, 1, 2});
    SX_REQUIRE(!plan.records());
    SX_REQUIRE(batch.emitted() == 0);
}

void TestTheBatchNeverRewritesABeforeStateItWasGiven() {
    const BarrierKey key{g_render_target, 0, Plane::Color};
    TransitionBatch batch;
    // The batch has no opinion about where the key is: the host's own session is
    // what validates the pair, so the before state is the caller's, unchanged.
    const TransitionPlan plan = batch.Add(TransitionRequest{key, kStateUav, kStateCopySource});
    SX_REQUIRE(plan.records());
    SX_REQUIRE(plan.before == kStateUav);
    SX_REQUIRE(plan.after == kStateCopySource);
    SX_REQUIRE(batch.ops()[0].before == kStateUav);
}

// ---------------------------------------------------------------------------
// 5. Depth and colour, tracked apart
// ---------------------------------------------------------------------------

void TestAWriteToDepthLeavesItsColourCopyAlone() {
    ResourceCoherenceMap map;
    const BarrierKey depth = DepthKey();
    const BarrierKey copy = ColorCopyKey();
    // The copy is made from the depth texture, and is current once made.
    map.NoteCopy(depth, copy);
    map.NoteSync(copy);
    SX_REQUIRE(!map.PendingWrite(copy));
    SX_REQUIRE(map.Derived(depth, copy));

    const uint32_t depth_generation = map.Generation(depth);
    map.NoteWrite(depth);
    SX_REQUIRE(map.Generation(depth) == depth_generation + 1);
    // The depth texture needs a sync; the copy does not, because it holds the
    // bytes it was given and this write did not reach them.
    SX_REQUIRE(map.PendingWrite(depth));
    SX_REQUIRE(!map.PendingWrite(copy));
    SX_REQUIRE(map.independence_saves() == 1);
}

void TestAColourCopyWriteLeavesTheDepthTextureAlone() {
    ResourceCoherenceMap map;
    const BarrierKey depth = DepthKey();
    const BarrierKey copy = ColorCopyKey();
    map.NoteCopy(depth, copy);
    map.NoteSync(depth);
    map.NoteSync(copy);
    map.NoteWrite(copy);
    SX_REQUIRE(map.PendingWrite(copy));
    SX_REQUIRE(!map.PendingWrite(depth));
}

void TestACopyMarksBothTheCopyAndTheDerivation() {
    ResourceCoherenceMap map;
    const BarrierKey depth = DepthKey();
    const BarrierKey copy = ColorCopyKey();
    map.NoteWrite(depth);
    map.NoteSync(depth);
    SX_REQUIRE(!map.PendingWrite(depth));
    map.NoteCopy(depth, copy);
    // The copy wrote bytes, so it needs a barrier before a reader takes them.
    SX_REQUIRE(map.PendingWrite(copy));
    SX_REQUIRE(map.copies_tracked() == 1);
    SX_REQUIRE(map.UnsynchronisedCopies(depth) == 1);
    map.NoteSync(copy);
    SX_REQUIRE(map.UnsynchronisedCopies(depth) == 0);
}

void TestACopyReplacesItsOwnEdgeRatherThanAddingOne() {
    ResourceCoherenceMap map;
    const BarrierKey depth = DepthKey();
    const BarrierKey copy = ColorCopyKey();
    map.NoteCopy(depth, copy);
    const uint32_t generation = map.Generation(copy);
    map.NoteCopy(depth, copy);
    SX_REQUIRE(map.copies_tracked() == 1);
    SX_REQUIRE(map.Generation(copy) == generation + 1);
    SX_REQUIRE(map.PendingWrite(copy));
}

void TestTheMapForgetsEverythingOnReset() {
    ResourceCoherenceMap map;
    const BarrierKey depth = DepthKey();
    map.NoteCopy(depth, ColorCopyKey());
    map.NoteWrite(depth);
    map.Reset();
    SX_REQUIRE(map.copies_tracked() == 0);
    SX_REQUIRE(!map.PendingWrite(depth));
    SX_REQUIRE(map.independence_saves() == 0);
}

// ---------------------------------------------------------------------------
// 6. Buffer barriers
// ---------------------------------------------------------------------------

void TestAPureUavBufferBarrierNarrowsToTheRecordedStages() {
    BufferBarrierRequest request;
    request.resource = g_buffer_a;
    request.sync_before = kStageAll;
    request.sync_after = kStageAll;
    request.access_before = kAccessUnorderedAccess;
    request.access_after = kAccessUnorderedAccess;
    const BufferBarrierPlan plan = PlanBufferBarrier(request, kStageAllShading | kStageCopy);
    SX_REQUIRE(plan.verdict == BufferVerdict::Narrowed);
    SX_REQUIRE(plan.sync_before == (kStageAllShading | kStageCopy));
    // The consumer side is never narrowed by this layer: the work after the
    // barrier is not known when it is recorded.
    SX_REQUIRE(plan.sync_after == kStageAll);
    SX_REQUIRE(plan.access_before == kAccessUnorderedAccess);
    SX_REQUIRE(plan.access_after == kAccessUnorderedAccess);
}

void TestABufferBarrierThatChangesAccessIsPassedThrough() {
    BufferBarrierRequest request;
    request.resource = g_buffer_a;
    request.sync_before = kStageAll;
    request.sync_after = kStageAll;
    request.access_before = kAccessUnorderedAccess;
    request.access_after = kAccessCopyDest;
    const BufferBarrierPlan plan = PlanBufferBarrier(request, kStageAllShading);
    SX_REQUIRE(plan.verdict == BufferVerdict::Kept);
    SX_REQUIRE(plan.sync_before == kStageAll);
    SX_REQUIRE(plan.access_after == kAccessCopyDest);
}

void TestABufferBarrierWithNothingRecordedIsPassedThrough() {
    BufferBarrierRequest request;
    request.resource = g_buffer_a;
    request.sync_before = kStageAll;
    request.sync_after = kStageAll;
    request.access_before = kAccessUnorderedAccess;
    request.access_after = kAccessUnorderedAccess;
    const BufferBarrierPlan plan = PlanBufferBarrier(request, kStageNone);
    SX_REQUIRE(plan.verdict == BufferVerdict::Kept);
    SX_REQUIRE(plan.sync_before == kStageAll);
}

void TestABufferBarrierWithNoStageIsDropped() {
    BufferBarrierRequest request;
    request.resource = g_buffer_a;
    const BufferBarrierPlan plan = PlanBufferBarrier(request, kStageAllShading);
    SX_REQUIRE(plan.verdict == BufferVerdict::Redundant);
    SX_REQUIRE(!plan.records());
}

void TestARepeatedBufferBarrierIsFolded() {
    BufferBarrierBatch batch(kStageAllShading | kStageCopy);
    BufferBarrierRequest request;
    request.resource = g_buffer_a;
    request.sync_before = kStageAll;
    request.sync_after = kStageAll;
    request.access_before = kAccessUnorderedAccess;
    request.access_after = kAccessUnorderedAccess;
    SX_REQUIRE(batch.Add(request).records());
    SX_REQUIRE(batch.Add(request).verdict == BufferVerdict::Folded);
    SX_REQUIRE(batch.ops().size() == 1);
    SX_REQUIRE(batch.folded() == 1);
    SX_REQUIRE(batch.narrowed() == 1);

    // A different resource is a different barrier.
    BufferBarrierRequest other = request;
    other.resource = g_buffer_b;
    SX_REQUIRE(batch.Add(other).records());
    SX_REQUIRE(batch.ops().size() == 2);
}

void TestTwoAccessesOfOneBufferAreTwoBarriers() {
    BufferBarrierBatch batch(kStageAllShading | kStageCopy);
    BufferBarrierRequest first;
    first.resource = &g_buffer_a;
    first.sync_before = kStageAll;
    first.sync_after = kStageAll;
    first.access_before = kAccessUnorderedAccess;
    first.access_after = kAccessUnorderedAccess;
    BufferBarrierRequest second = first;
    second.access_after = kAccessCopyDest;
    SX_REQUIRE(batch.Add(first).records());
    SX_REQUIRE(batch.Add(second).records());
    SX_REQUIRE(batch.ops().size() == 2);
    SX_REQUIRE(batch.folded() == 0);
}

}  // namespace

int main() {
    TestPlaneOfEveryResourceShape();
    TestKeyIdentityIncludesSubresourceAndPlane();
    TestOnlyTheSameKeySharesADomain();

    TestAFullDrainNarrowsToTheStagesTheListRecorded();
    TestAFullDrainNeverNarrowsToNothing();
    TestAFullDrainWithNoScopeAtAllIsNamed();
    TestADrainNarrowedToAPartialRequestKeepsTheIntersection();

    TestADrainToResourcesIsScopedWhenTheListHoldsThem();
    TestADrainStaysBroadWhenThereIsNothingToScopeItTo();
    TestADrainStaysBroadPastTheTargetLimit();
    TestAStagePairThatIsNotAHandoffIsRefused();
    TestEveryVerdictHasAName();

    TestAdjacentTransitionsOfOneSubresourceBecomeOne();
    TestARoundTripWithNothingBetweenItIsNoTransition();
    TestARoundTripCancelsOnlyItsOwnKey();
    TestATransitionWithOneStateOnBothSidesRecordsNothing();
    TestTheBatchNeverRewritesABeforeStateItWasGiven();
    TestABarrierWithoutAResourceIsLeftToTheCaller();

    TestAWriteToDepthLeavesItsColourCopyAlone();
    TestAColourCopyWriteLeavesTheDepthTextureAlone();
    TestACopyMarksBothTheCopyAndTheDerivation();
    TestACopyReplacesItsOwnEdgeRatherThanAddingOne();
    TestTheMapForgetsEverythingOnReset();

    TestAPureUavBufferBarrierNarrowsToTheRecordedStages();
    TestABufferBarrierThatChangesAccessIsPassedThrough();
    TestABufferBarrierWithNothingRecordedIsPassedThrough();
    TestABufferBarrierWithNoStageIsDropped();
    TestARepeatedBufferBarrierIsFolded();
    TestTwoAccessesOfOneBufferAreTwoBarriers();

    std::printf("test_i401_barrier_scope: all checks passed\n");
    return 0;
}
