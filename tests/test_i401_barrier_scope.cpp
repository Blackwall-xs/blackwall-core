// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers issue #401: the barrier decisions a command list makes before it asks
// the host for anything.
//
// Every check here runs without a device, because the decision layer holds no
// device: a barrier is a decision over the state a list believes a resource is
// in and the keys it knows apart. Seven groups.
//
//  * The switch. Only the exact value "1" arms the wiring, and the environment
//    is read fresh on every consultation, so a run without it takes the barrier
//    calls it took before this layer existed.
//  * Scoping. A drain scoped to resources is refused when the list has no
//    resource to scope it to, when the title named a range nothing owns, when the
//    stage pair is not a handoff this layer admits, and when there are more
//    resources than one barrier should carry.
//  * Coalescing. Two transitions of one subresource with nothing between them
//    are one, a pair that returns the subresource to where it started is none,
//    and a state the batch was handed is never rewritten.
//  * One call. The plan says which slot emits what, so a settled transition is
//    handed to the host once, and a barrier that is not a transition cuts the
//    call so nothing folds across it.
//  * Depth and colour, tracked apart. A copy of a depth texture is its own
//    resource: a later write to the depth texture leaves the copy alone, a
//    barrier on one is not a barrier on the other, and the pair shares no
//    barrier domain.
//  * Buffer barriers. An enhanced buffer barrier is passed through with the stage
//    pair the guest gave it, folded only when a repeat matches its raw words, and
//    dropped when it names no stage at all.
//  * Coherence at emission. A transition into a readable state consults the map:
//    a sync of a key with a pending write is paid, a sync of a key with nothing
//    pending is skipped and counted, and a write to a depth texture leaves the
//    colour copy made from it with nothing pending. A copy keys each side on
//    what the resource is, never on a state word of 0.

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "blackwall/gpu/barrier_scope.h"

#include "sx_check.h"

using namespace blackwall::gpu::barriers;

namespace {

// The switch lives in this process's environment so the test flips the real one
// the shim reads. An empty value removes the variable on Windows, which is what
// `_putenv_s` does, so absent and empty answer the same.
void SetSwitch(const char* value) {
#if defined(_MSC_VER)
    _putenv_s(kScopeSwitchEnvVar, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(kScopeSwitchEnvVar);
    } else {
        setenv(kScopeSwitchEnvVar, value, 1);
    }
#endif
}

// ---------------------------------------------------------------------------
// 0. The switch
// ---------------------------------------------------------------------------

void TestSwitchIsOptIn() {
    SX_REQUIRE(!BarrierScopeSwitchIsOn(nullptr));
    SX_REQUIRE(!BarrierScopeSwitchIsOn(""));
    SX_REQUIRE(BarrierScopeSwitchIsOn("1"));
    SX_REQUIRE(!BarrierScopeSwitchIsOn("0"));
    SX_REQUIRE(!BarrierScopeSwitchIsOn("true"));
    SX_REQUIRE(!BarrierScopeSwitchIsOn("on"));
    SX_REQUIRE(!BarrierScopeSwitchIsOn(" 1"));
    SX_REQUIRE(!BarrierScopeSwitchIsOn("1 "));
    SX_REQUIRE(!BarrierScopeSwitchIsOn("11"));
    SX_REQUIRE(!BarrierScopeSwitchIsOn("01"));

    // Off by default, and read fresh on every call so a test can flip it.
    SetSwitch(nullptr);
    SX_REQUIRE(!BarrierScopeWiringEnabled());
    SetSwitch("");
    SX_REQUIRE(!BarrierScopeWiringEnabled());
    SetSwitch("0");
    SX_REQUIRE(!BarrierScopeWiringEnabled());
    SetSwitch("true");
    SX_REQUIRE(!BarrierScopeWiringEnabled());
    SetSwitch("1");
    SX_REQUIRE(BarrierScopeWiringEnabled());
    SetSwitch(nullptr);
    SX_REQUIRE(!BarrierScopeWiringEnabled());
}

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
// 2. Scoping a drain to resources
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
}

// ---------------------------------------------------------------------------
// 3. Coalescing transitions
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
// 4. One barrier call
// ---------------------------------------------------------------------------

CallBarrier TransitionAt(const BarrierKey& key, uint32_t before, uint32_t after) {
    CallBarrier barrier;
    barrier.kind = CallBarrierKind::Transition;
    barrier.key = key;
    barrier.before = before;
    barrier.after = after;
    return barrier;
}

CallBarrier UavBarrier() {
    CallBarrier barrier;
    barrier.kind = CallBarrierKind::Uav;
    return barrier;
}

CallBarrier AliasingBarrier() {
    CallBarrier barrier;
    barrier.kind = CallBarrierKind::Aliasing;
    return barrier;
}

// Counts the slots of a plan that hand the host a transition.
size_t SettledTransitions(const BarrierCallPlan& plan) {
    size_t count = 0;
    for (const CallSlot& slot : plan.slots()) {
        if (slot.verdict == CallSlotVerdict::EmitSettled) count += 1;
    }
    return count;
}

void TestTwoTransitionsOfOneSubresourceHandTheHostOneBarrier() {
    // The case the review demonstrated: one call, subresource 0 twice, no
    // barrier of any kind between them. The pair folds into one op, and the host
    // is handed it once. A second copy would declare a StateBefore the first copy
    // had already left behind.
    const BarrierKey key{g_render_target, 0, Plane::Color};
    BarrierCallPlan plan;
    plan.Add(TransitionAt(key, kStateCommon, kStateCopyDest));
    plan.Add(TransitionAt(key, kStateCopyDest, kStateCommon));
    plan.Finish();

    // A round trip with nothing between it is no transition at all.
    SX_REQUIRE(plan.emitted() == 0);
    SX_REQUIRE(plan.cancelled() == 1);

    // The same two requests with a state between them fold into one barrier.
    BarrierCallPlan folded;
    folded.Add(TransitionAt(key, kStateCommon, kStateCopyDest));
    folded.Add(TransitionAt(key, kStateCopyDest, kStateUav));
    folded.Finish();
    SX_REQUIRE(folded.emitted() == 1);
    SX_REQUIRE(SettledTransitions(folded) == 1);
    SX_REQUIRE(folded.folded() == 1);
    SX_REQUIRE(folded.slots()[0].verdict == CallSlotVerdict::EmitSettled);
    SX_REQUIRE(folded.slots()[0].before == kStateCommon);
    SX_REQUIRE(folded.slots()[0].after == kStateUav);
    // The request the fold stands for records nothing of its own.
    SX_REQUIRE(folded.slots()[1].verdict == CallSlotVerdict::Drop);
}

void TestANonTransitionBarrierCutsTheFold() {
    // The review's interleaving: a request of the key, a barrier of another kind
    // that orders it, and the key again. Nothing may fold across the barrier, so
    // the host is handed two transitions and the barrier between them.
    const BarrierKey key{g_render_target, 0, Plane::Color};
    BarrierCallPlan plan;
    plan.Add(TransitionAt(key, kStateCommon, kStateCopyDest));
    plan.Add(UavBarrier());
    plan.Add(TransitionAt(key, kStateCopyDest, kStateCommon));
    plan.Finish();

    SX_REQUIRE(plan.slots().size() == 3);
    SX_REQUIRE(plan.emitted() == 3);
    SX_REQUIRE(plan.folded() == 0);
    SX_REQUIRE(plan.cancelled() == 0);
    SX_REQUIRE(plan.slots()[0].verdict == CallSlotVerdict::EmitSettled);
    SX_REQUIRE(plan.slots()[0].before == kStateCommon);
    SX_REQUIRE(plan.slots()[0].after == kStateCopyDest);
    SX_REQUIRE(plan.slots()[1].verdict == CallSlotVerdict::Emit);
    SX_REQUIRE(plan.slots()[2].verdict == CallSlotVerdict::EmitSettled);
    SX_REQUIRE(plan.slots()[2].before == kStateCopyDest);
    SX_REQUIRE(plan.slots()[2].after == kStateCommon);
}

void TestAnAliasingBarrierAlsoCutsTheFold() {
    const BarrierKey key{g_buffer_a, kAllSubresources, Plane::Buffer};
    BarrierCallPlan plan;
    plan.Add(TransitionAt(key, kStateCommon, kStateCopyDest));
    plan.Add(AliasingBarrier());
    plan.Add(TransitionAt(key, kStateCopyDest, kStateUav));
    plan.Finish();
    SX_REQUIRE(plan.emitted() == 3);
    SX_REQUIRE(plan.folded() == 0);
}

void TestABarrierThatCarriesNothingDoesNotCutTheFold() {
    // A barrier the shim could not translate never reaches the host, so it sits
    // between nothing and nothing may fold across it.
    const BarrierKey key{g_render_target, 0, Plane::Color};
    CallBarrier dropped = UavBarrier();
    dropped.carries = false;
    BarrierCallPlan plan;
    plan.Add(TransitionAt(key, kStateCommon, kStateCopyDest));
    plan.Add(dropped);
    plan.Add(TransitionAt(key, kStateCopyDest, kStateUav));
    plan.Finish();
    SX_REQUIRE(plan.emitted() == 1);
    SX_REQUIRE(plan.folded() == 1);
    SX_REQUIRE(plan.slots()[0].after == kStateUav);
    SX_REQUIRE(plan.slots()[1].verdict == CallSlotVerdict::Drop);
}

void TestAFoldKeepsTheOrderOfTheOtherKeys() {
    const BarrierKey a{g_render_target, 0, Plane::Color};
    const BarrierKey b{g_color_copy, 0, Plane::Color};
    BarrierCallPlan plan;
    plan.Add(TransitionAt(a, kStateCommon, kStateCopyDest));
    plan.Add(TransitionAt(b, kStateCommon, kStateCopySource));
    plan.Add(TransitionAt(a, kStateCopyDest, kStateUav));
    plan.Finish();
    SX_REQUIRE(plan.emitted() == 2);
    // The settled op of `a` is emitted where `a` was first recorded, before `b`.
    SX_REQUIRE(plan.slots()[0].verdict == CallSlotVerdict::EmitSettled);
    SX_REQUIRE(plan.slots()[0].before == kStateCommon);
    SX_REQUIRE(plan.slots()[0].after == kStateUav);
    SX_REQUIRE(plan.slots()[1].verdict == CallSlotVerdict::EmitSettled);
    SX_REQUIRE(plan.slots()[1].before == kStateCommon);
    SX_REQUIRE(plan.slots()[1].after == kStateCopySource);
    SX_REQUIRE(plan.slots()[2].verdict == CallSlotVerdict::Drop);
}

void TestATransitionThatChangesNothingIsNotEmitted() {
    const BarrierKey key{g_render_target, 0, Plane::Color};
    BarrierCallPlan plan;
    plan.Add(TransitionAt(key, kStateCopySource, kStateCopySource));
    plan.Finish();
    SX_REQUIRE(plan.emitted() == 0);
    SX_REQUIRE(plan.redundant() == 1);
}

void TestThePlanKeepsATransitionThatNamesNoResource() {
    // A transition with no resource is the caller's, emitted as it arrived: the
    // plan does not invent a key for it.
    BarrierCallPlan plan;
    CallBarrier barrier = TransitionAt(BarrierKey{}, kStateCommon, kStateUav);
    plan.Add(barrier);
    plan.Finish();
    SX_REQUIRE(plan.emitted() == 1);
    SX_REQUIRE(plan.slots()[0].verdict == CallSlotVerdict::Emit);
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
    // Before the reset: one sync the map pays for the written key and one it
    // skips for a key with nothing pending.
    SX_REQUIRE(map.SyncNeeded(depth));
    SX_REQUIRE(!map.SyncNeeded(BarrierKey{g_buffer_a, kAllSubresources, Plane::Buffer}));
    SX_REQUIRE(map.reads() == 2);
    SX_REQUIRE(map.skipped_syncs() == 1);
    map.Reset();
    SX_REQUIRE(map.copies_tracked() == 0);
    SX_REQUIRE(!map.PendingWrite(depth));
    SX_REQUIRE(map.independence_saves() == 0);
    SX_REQUIRE(map.reads() == 0);
    SX_REQUIRE(map.skipped_syncs() == 0);
}

// ---------------------------------------------------------------------------
// 6b. Coherence at emission
// ---------------------------------------------------------------------------

void TestPlaneOfCopyComesFromWhatTheResourceIs() {
    // A depth-format texture is a depth plane whatever state word a copy would
    // carry. The old keying passed state 0 and so put it on the colour plane.
    SX_REQUIRE(PlaneOfCopy(false, true, false, false) == Plane::Depth);
    SX_REQUIRE(PlaneOfCopy(false, true, true, false) == Plane::Depth);
    // A colour copy of it names no depth part and stays a colour plane.
    SX_REQUIRE(PlaneOfCopy(false, false, false, false) == Plane::Color);
    // A format with only a stencil part keys on the stencil plane.
    SX_REQUIRE(PlaneOfCopy(false, false, true, false) == Plane::Stencil);
    // A typeless depth-capable format is a depth plane only when the list
    // recorded a depth state for it.
    SX_REQUIRE(PlaneOfCopy(false, false, false, true) == Plane::Depth);
    // A buffer has one plane whatever else is set.
    SX_REQUIRE(PlaneOfCopy(true, false, false, true) == Plane::Buffer);
    SX_REQUIRE(PlaneOfCopy(true, true, true, false) == Plane::Buffer);
}

void TestACopyKeysADepthSourceOnTheDepthPlane() {
    // The counter is the PoC: the state-0 keying records the edge on the colour
    // plane, so the depth texture's write (its transitions are keyed on the
    // depth plane) finds no edge and saves nothing. The resource-derived keying
    // records the edge on the depth plane and the write saves one.
    const BarrierKey depth_plane{g_depth_texture, kAllSubresources, Plane::Depth};
    const BarrierKey copy_plane{g_color_copy, kAllSubresources, Plane::Color};
    const BarrierKey old_depth_key{g_depth_texture, kAllSubresources, Plane::Color};
    const BarrierKey old_copy_key{g_color_copy, kAllSubresources, Plane::Color};

    ResourceCoherenceMap old_map;
    old_map.NoteCopy(old_depth_key, old_copy_key);
    old_map.NoteWrite(depth_plane);
    SX_REQUIRE(!old_map.Derived(depth_plane, copy_plane));
    SX_REQUIRE(old_map.independence_saves() == 0);

    ResourceCoherenceMap map;
    map.NoteCopy(depth_plane, copy_plane);
    SX_REQUIRE(map.Derived(depth_plane, copy_plane));
    map.NoteWrite(depth_plane);
    SX_REQUIRE(map.independence_saves() == 1);
}

void TestADepthWriteSkipsASyncOnItsUnrelatedColourCopy() {
    ResourceCoherenceMap map;
    const BarrierKey depth{g_depth_texture, kAllSubresources, Plane::Depth};
    const BarrierKey copy{g_color_copy, kAllSubresources, Plane::Color};

    // The copy is made from the depth texture, then synced by a read-state
    // transition: the map holds a pending write, so the sync is paid.
    map.NoteCopy(depth, copy);
    const CoherenceDecision copy_sync = PlanCoherenceSync(map, copy, false);
    SX_REQUIRE(copy_sync.verdict == CoherenceVerdict::Sync);
    SX_REQUIRE(copy_sync.read_map);
    SX_REQUIRE(!map.PendingWrite(copy));

    // The depth texture is written again. The emission records the write and
    // does not read the map; the write does not reach the copy.
    const CoherenceDecision depth_write = PlanCoherenceSync(map, depth, true);
    SX_REQUIRE(depth_write.verdict == CoherenceVerdict::Write);
    SX_REQUIRE(!depth_write.read_map);
    SX_REQUIRE(map.independence_saves() == 1);
    SX_REQUIRE(map.PendingWrite(depth));
    SX_REQUIRE(!map.PendingWrite(copy));

    // The colour copy's next read-state transition consults the map and skips
    // the sync: the depth write left nothing pending on the copy.
    const size_t reads_before = map.reads();
    const size_t skipped_before = map.skipped_syncs();
    const CoherenceDecision copy_after_depth_write = PlanCoherenceSync(map, copy, false);
    SX_REQUIRE(copy_after_depth_write.verdict == CoherenceVerdict::SkippedSync);
    SX_REQUIRE(copy_after_depth_write.read_map);
    SX_REQUIRE(map.reads() == reads_before + 1);
    SX_REQUIRE(map.skipped_syncs() == skipped_before + 1);

    // The depth texture's own read-state transition is a sync it does owe, and
    // the same map read count grew once more.
    const CoherenceDecision depth_sync = PlanCoherenceSync(map, depth, false);
    SX_REQUIRE(depth_sync.verdict == CoherenceVerdict::Sync);
    SX_REQUIRE(map.reads() == reads_before + 2);
    SX_REQUIRE(map.skipped_syncs() == skipped_before + 1);
    SX_REQUIRE(!map.PendingWrite(depth));

    std::printf(
        "i489 coherence: depth write saves=%zu, copy syncs paid=1 skipped=%zu, map reads=%zu\n",
        map.independence_saves(), map.skipped_syncs(), map.reads());
}

void TestSyncOfAKeyWithAPendingWriteIsPaid() {
    ResourceCoherenceMap map;
    const BarrierKey copy{g_color_copy, kAllSubresources, Plane::Color};
    // A write followed by a read-state transition: the sync is owed and clears
    // the pending write, and only the second read-state transition skips.
    SX_REQUIRE(PlanCoherenceSync(map, copy, true).verdict == CoherenceVerdict::Write);
    SX_REQUIRE(map.PendingWrite(copy));
    SX_REQUIRE(PlanCoherenceSync(map, copy, false).verdict == CoherenceVerdict::Sync);
    SX_REQUIRE(!map.PendingWrite(copy));
    SX_REQUIRE(PlanCoherenceSync(map, copy, false).verdict == CoherenceVerdict::SkippedSync);
    SX_REQUIRE(map.reads() == 2);
    SX_REQUIRE(map.skipped_syncs() == 1);
}

void TestASkippedSyncReadsTheMapAndAnInvalidKeyDoesNot() {
    ResourceCoherenceMap map;
    // A key that names no resource reaches no map entry.
    const CoherenceDecision invalid = PlanCoherenceSync(map, BarrierKey{}, false);
    SX_REQUIRE(invalid.verdict == CoherenceVerdict::SkippedSync);
    SX_REQUIRE(!invalid.read_map);
    SX_REQUIRE(map.reads() == 0);
    SX_REQUIRE(map.skipped_syncs() == 0);

    // A real key with nothing pending is a read of the map and a skipped sync.
    const CoherenceDecision empty = PlanCoherenceSync(map, ColorCopyKey(), false);
    SX_REQUIRE(empty.verdict == CoherenceVerdict::SkippedSync);
    SX_REQUIRE(empty.read_map);
    SX_REQUIRE(map.reads() == 1);
    SX_REQUIRE(map.skipped_syncs() == 1);
}

void TestEveryCoherenceVerdictHasAName() {
    SX_REQUIRE(CoherenceVerdictName(CoherenceVerdict::Write) != nullptr);
    SX_REQUIRE(CoherenceVerdictName(CoherenceVerdict::Sync) != nullptr);
    SX_REQUIRE(CoherenceVerdictName(CoherenceVerdict::SkippedSync) != nullptr);
}

// ---------------------------------------------------------------------------
// 6. Buffer barriers
// ---------------------------------------------------------------------------

void TestAPureUavBufferBarrierKeepsTheStagePairTheGuestGaveIt() {
    // The producer side of the barrier is every write the queue may order before
    // it. A command list cannot name that set when it records the barrier, so the
    // stage pair is the guest's and the layer keeps it.
    BufferBarrierRequest request;
    request.resource = g_buffer_a;
    request.sync_before = kStageAll;
    request.sync_after = kStageAll;
    request.access_before = kAccessUnorderedAccess;
    request.access_after = kAccessUnorderedAccess;
    const BufferBarrierPlan plan = PlanBufferBarrier(request);
    SX_REQUIRE(plan.verdict == BufferVerdict::Kept);
    SX_REQUIRE(plan.sync_before == kStageAll);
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
    const BufferBarrierPlan plan = PlanBufferBarrier(request);
    SX_REQUIRE(plan.verdict == BufferVerdict::Kept);
    SX_REQUIRE(plan.sync_before == kStageAll);
    SX_REQUIRE(plan.access_after == kAccessCopyDest);
}

void TestABufferBarrierWithNoStageIsDropped() {
    BufferBarrierRequest request;
    request.resource = g_buffer_a;
    const BufferBarrierPlan plan = PlanBufferBarrier(request);
    SX_REQUIRE(plan.verdict == BufferVerdict::Redundant);
    SX_REQUIRE(!plan.records());
}

void TestAnUnmappedButNonzeroSyncWordIsNotDropped() {
    // D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO
    // (0x4000) and the VIDEO_* bits are never mapped into a stage class, so a
    // barrier carrying one of them classes to nothing on both sides yet names real
    // guest work. Such a barrier survives planning instead of being dropped as if
    // it named nothing.
    BufferBarrierRequest request;
    request.resource = g_buffer_a;
    request.sync_before_raw = 0x4000u;
    request.sync_after_raw = 0x100000u;
    const BufferBarrierPlan plan = PlanBufferBarrier(request);
    SX_REQUIRE(plan.verdict == BufferVerdict::Kept);
    SX_REQUIRE(plan.records());
}

void TestARepeatedBufferBarrierIsFolded() {
    BufferBarrierBatch batch;
    BufferBarrierRequest request;
    request.resource = g_buffer_a;
    request.sync_before = kStageAll;
    request.sync_after = kStageAll;
    request.access_before = kAccessUnorderedAccess;
    request.access_after = kAccessUnorderedAccess;
    // The same four raw words on both sides: the same barrier, said twice.
    request.sync_before_raw = 0x10u;
    request.sync_after_raw = 0x20u;
    request.access_before_raw = 0x04u;
    request.access_after_raw = 0x04u;
    SX_REQUIRE(batch.Add(request).records());
    SX_REQUIRE(batch.Add(request).verdict == BufferVerdict::Folded);
    SX_REQUIRE(batch.ops().size() == 1);
    SX_REQUIRE(batch.folded() == 1);
    SX_REQUIRE(batch.ops()[0].sync_before == kStageAll);

    // A different resource is a different barrier.
    BufferBarrierRequest other = request;
    other.resource = g_buffer_b;
    SX_REQUIRE(batch.Add(other).records());
    SX_REQUIRE(batch.ops().size() == 2);
}

void TestTwoBufferBarriersWithEqualClassesAndDifferentRawWordsAreTwo() {
    // The classes this layer holds collapse distinct bits of the guest's words:
    // vertex shading, pixel shading and compute shading are all one stage class.
    // Two barriers of one buffer and range can therefore be equal as classes and
    // ask the queue to wait for different work. Folding them would drop one
    // side's producer wait, which is a silent race, so the raw words decide.
    BufferBarrierBatch batch;
    BufferBarrierRequest vertex_wait;
    vertex_wait.resource = g_buffer_a;
    vertex_wait.sync_before = kStageAllShading;
    vertex_wait.sync_after = kStageAllShading;
    vertex_wait.access_before = kAccessUnorderedAccess;
    vertex_wait.access_after = kAccessUnorderedAccess;
    vertex_wait.sync_before_raw = 0x10u;
    vertex_wait.sync_after_raw = 0x20u;
    vertex_wait.access_before_raw = 0x04u;
    vertex_wait.access_after_raw = 0x04u;
    BufferBarrierRequest pixel_wait = vertex_wait;
    pixel_wait.sync_before_raw = 0x20u;

    SX_REQUIRE(batch.Add(vertex_wait).records());
    SX_REQUIRE(batch.Add(pixel_wait).records());
    SX_REQUIRE(batch.ops().size() == 2);
    SX_REQUIRE(batch.folded() == 0);
    // Each kept barrier is the guest's own, so both waits reach the host.
    SX_REQUIRE(batch.ops()[0].sync_before_raw == 0x10u);
    SX_REQUIRE(batch.ops()[1].sync_before_raw == 0x20u);

    // A different access word is also a different barrier.
    BufferBarrierBatch accesses;
    BufferBarrierRequest read = vertex_wait;
    BufferBarrierRequest write = vertex_wait;
    write.access_after_raw = 0x08u;
    SX_REQUIRE(accesses.Add(read).records());
    SX_REQUIRE(accesses.Add(write).records());
    SX_REQUIRE(accesses.ops().size() == 2);
}

void TestTwoAccessesOfOneBufferAreTwoBarriers() {
    BufferBarrierBatch batch;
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
    TestSwitchIsOptIn();

    TestPlaneOfEveryResourceShape();
    TestKeyIdentityIncludesSubresourceAndPlane();
    TestOnlyTheSameKeySharesADomain();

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

    TestTwoTransitionsOfOneSubresourceHandTheHostOneBarrier();
    TestANonTransitionBarrierCutsTheFold();
    TestAnAliasingBarrierAlsoCutsTheFold();
    TestABarrierThatCarriesNothingDoesNotCutTheFold();
    TestAFoldKeepsTheOrderOfTheOtherKeys();
    TestATransitionThatChangesNothingIsNotEmitted();
    TestThePlanKeepsATransitionThatNamesNoResource();

    TestAWriteToDepthLeavesItsColourCopyAlone();
    TestAColourCopyWriteLeavesTheDepthTextureAlone();
    TestACopyMarksBothTheCopyAndTheDerivation();
    TestACopyReplacesItsOwnEdgeRatherThanAddingOne();
    TestTheMapForgetsEverythingOnReset();

    TestPlaneOfCopyComesFromWhatTheResourceIs();
    TestACopyKeysADepthSourceOnTheDepthPlane();
    TestADepthWriteSkipsASyncOnItsUnrelatedColourCopy();
    TestSyncOfAKeyWithAPendingWriteIsPaid();
    TestASkippedSyncReadsTheMapAndAnInvalidKeyDoesNot();
    TestEveryCoherenceVerdictHasAName();

    TestAPureUavBufferBarrierKeepsTheStagePairTheGuestGaveIt();
    TestABufferBarrierThatChangesAccessIsPassedThrough();
    TestABufferBarrierWithNoStageIsDropped();
    TestAnUnmappedButNonzeroSyncWordIsNotDropped();
    TestARepeatedBufferBarrierIsFolded();
    TestTwoBufferBarriersWithEqualClassesAndDifferentRawWordsAreTwo();
    TestTwoAccessesOfOneBufferAreTwoBarriers();

    std::printf("test_i401_barrier_scope: all checks passed\n");
    return 0;
}
