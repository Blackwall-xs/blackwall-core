// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/barrier_scope.h"

#include <cstddef>

namespace blackwall::gpu::barriers {

namespace {

// The planes a depth-stencil resource carries. A format with a depth part and
// no stencil part has one plane, and a subresource barrier over it is a barrier
// over that plane.
struct PlaneSet {
    bool depth = false;
    bool stencil = false;
};

PlaneSet PlanesOf(bool depth_format, bool stencil_format) noexcept {
    return PlaneSet{depth_format, stencil_format};
}

}  // namespace

// ---------------------------------------------------------------------------
// 2. Keys and domains
// ---------------------------------------------------------------------------

size_t BarrierKeyHash::operator()(const BarrierKey& key) const noexcept {
    // The resource pointer is the only wide part. Mixing it with the two small
    // fields keeps one resource's subresources from colliding in a table of a
    // few hundred entries, which is the size a command list reaches.
    uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(key.resource));
    h ^= static_cast<uint64_t>(key.subresource) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h ^= static_cast<uint64_t>(key.plane) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return static_cast<size_t>(h);
}

Plane PlaneOf(bool is_buffer, bool depth_format, bool stencil_format,
              uint32_t subresource, bool stencil_plane) noexcept {
    (void)subresource;
    if (is_buffer) return Plane::Buffer;
    const PlaneSet planes = PlanesOf(depth_format, stencil_format);
    if (planes.depth && planes.stencil) {
        // Both parts are present, so the barrier is about one of them.
        return stencil_plane ? Plane::Stencil : Plane::Depth;
    }
    if (planes.depth) return Plane::Depth;
    if (planes.stencil) return Plane::Stencil;
    return Plane::Color;
}

bool SharesBarrierDomain(const BarrierKey& a, const BarrierKey& b) noexcept {
    // Same resource, same subresource, same plane. A copy of a resource is a
    // different resource, so it is never in the same domain, however it was
    // made: the copy holds the bytes it was given, not a view of the source.
    return a == b;
}

// ---------------------------------------------------------------------------
// 3. Full drains
// ---------------------------------------------------------------------------

DrainScope PlanFullDrain(Stage recorded, Stage requested_before, Stage requested_after,
                         Access access_before, Access access_after) noexcept {
    DrainScope scope;
    scope.sync_after = requested_after;
    scope.access_before = access_before;
    scope.access_after = access_after;

    if (requested_before == kStageNone && requested_after == kStageNone) {
        scope.verdict = DrainVerdict::EmptyRequest;
        scope.sync_before = kStageNone;
        return scope;
    }
    if (recorded == kStageNone) {
        // A list that has recorded nothing has no producer to wait for. The
        // request stands rather than collapsing to nothing, because the stages
        // the barrier names may belong to work this list has not recorded yet.
        scope.verdict = DrainVerdict::NoStagesRecorded;
        scope.sync_before = requested_before;
        return scope;
    }
    const Stage narrowed = recorded & requested_before;
    if (narrowed == Stage::kStageNone) {
        // Nothing this list recorded is in the scope the caller named. The
        // request stands: the caller may be waiting on another list's work,
        // which is exactly what a queue-level barrier carries.
        scope.verdict = DrainVerdict::NothingRecorded;
        scope.sync_before = requested_before;
        return scope;
    }
    scope.verdict = DrainVerdict::Narrowed;
    scope.sync_before = narrowed;
    return scope;
}

const char* DrainVerdictName(DrainVerdict verdict) noexcept {
    switch (verdict) {
        case DrainVerdict::Narrowed: return "narrowed";
        case DrainVerdict::NothingRecorded: return "nothing-recorded";
        case DrainVerdict::NoStagesRecorded: return "no-stages-recorded";
        case DrainVerdict::EmptyRequest: return "empty-request";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// 4. Scoping a drain to resources
// ---------------------------------------------------------------------------

UavScope PlanUavScope(const UavScopeRequest& request) noexcept {
    UavScope scope;
    scope.sync_before = request.producers;
    scope.sync_after = request.consumers;
    scope.access_before = request.access_before;
    scope.access_after = request.access_after;

    if (request.target_count == 0) {
        scope.verdict = request.range_resolved ? UavVerdict::NoBoundTargets
                                              : UavVerdict::UnresolvedRange;
        return scope;
    }
    if (request.target_count > kMaxScopedTargets) {
        scope.verdict = UavVerdict::TooManyTargets;
        return scope;
    }
    // The stage pair must be one this layer admits. The producer side has to be
    // a stage that can write the resource and the consumer side a stage that can
    // read it, or the barrier is over something the model does not describe.
    if (request.producers == kStageNone || request.consumers == kStageNone ||
        !Covers(kWriteHandoffProducers, request.producers) ||
        !Covers(kReadHandoffConsumers, request.consumers)) {
        scope.verdict = UavVerdict::RefusedStagePair;
        return scope;
    }
    // A pure unordered-access barrier needs the access to be the same on both
    // sides; a barrier that changes the access is a transition and belongs to
    // the transition path, where the layout change is what is recorded.
    const bool pure_uav = request.access_before == kAccessUnorderedAccess &&
                          request.access_after == kAccessUnorderedAccess;
    const bool uav_to_copy = Covers(request.access_before, kAccessUnorderedAccess) &&
                             Covers(request.access_after, kAccessCopyDest);
    if (!pure_uav && !uav_to_copy) {
        scope.verdict = UavVerdict::RefusedStagePair;
        return scope;
    }
    scope.verdict = UavVerdict::Scoped;
    return scope;
}

const char* UavVerdictName(UavVerdict verdict) noexcept {
    switch (verdict) {
        case UavVerdict::Scoped: return "scoped";
        case UavVerdict::UnresolvedRange: return "unresolved-range";
        case UavVerdict::NoBoundTargets: return "no-bound-targets";
        case UavVerdict::TooManyTargets: return "too-many-targets";
        case UavVerdict::RefusedStagePair: return "refused-stage-pair";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// 5. Transition coalescing
// ---------------------------------------------------------------------------

TransitionPlan TransitionBatch::Add(const TransitionRequest& request) {
    TransitionPlan plan;
    plan.before = request.before;
    plan.after = request.after;
    requests_ += 1;

    if (!request.key.valid()) {
        // A barrier without a resource is not a transition of anything, so it is
        // left for the caller, which keeps the drain it asked for.
        plan.verdict = TransitionVerdict::SameState;
        return plan;
    }

    if (plan.before == plan.after) {
        plan.verdict = TransitionVerdict::SameState;
        redundant_ += 1;
        return plan;
    }

    auto slot = slots_.find(request.key);
    if (slot != slots_.end() && slot->second.live) {
        PlannedTransition& previous = ops_[slot->second.op_index];
        if (previous.after == request.after) {
            // The batch already leaves the key where this request wants it.
            plan.verdict = TransitionVerdict::FoldedIntoPrevious;
            previous.folded += 1;
            folded_ += 1;
            return plan;
        }
        if (previous.before == request.after) {
            // Adjacent transitions that return the key to the state it was in:
            // nothing between them touched it, so neither records anything. The
            // op leaves the batch and every slot after it moves up one.
            plan.verdict = TransitionVerdict::RoundTripCancelled;
            plan.before = previous.before;
            const size_t removed = slot->second.op_index;
            ops_.erase(ops_.begin() + static_cast<std::ptrdiff_t>(removed));
            for (auto& other : slots_) {
                if (other.second.op_index > removed) other.second.op_index -= 1;
            }
            slot->second.live = false;
            cancelled_ += 1;
            return plan;
        }
        // The batch's earlier op for the key is rewritten to end where this one
        // wants, so the two are one transition.
        previous.after = request.after;
        previous.folded += 1;
        plan.verdict = TransitionVerdict::FoldedIntoPrevious;
        plan.before = previous.before;
        folded_ += 1;
        return plan;
    }

    // A new op. A key that was never named in this batch starts here.
    plan.verdict = TransitionVerdict::Record;
    ops_.push_back(PlannedTransition{request.key, plan.before, plan.after, 1});
    slots_[request.key] = Slot{request.key, ops_.size() - 1, true};
    return plan;
}

// ---------------------------------------------------------------------------
// 6. Depth and colour, tracked apart
// ---------------------------------------------------------------------------

void ResourceCoherenceMap::Reset() {
    entries_.clear();
    edges_.clear();
    independence_saves_ = 0;
}

uint32_t ResourceCoherenceMap::Generation(const BarrierKey& key) const {
    const auto it = entries_.find(key);
    return it == entries_.end() ? 0u : it->second.generation;
}

void ResourceCoherenceMap::NoteWrite(const BarrierKey& key) {
    if (!key.valid()) return;
    Entry& entry = entries_[key];
    entry.generation += 1;
    entry.pending_write = true;
    // A write to a key says nothing about the copies made from it. They were
    // written before this one and hold the bytes they were given, so they are
    // counted as independent rather than marked dirty: that is the sync this
    // map exists to avoid. A copy that was itself written keeps its own state;
    // nothing here touches it.
    for (const auto& edge : edges_) {
        if (edge.source != key) continue;
        if (edge.dest == key) continue;
        independence_saves_ += 1;
    }
}

void ResourceCoherenceMap::NoteCopy(const BarrierKey& source, const BarrierKey& dest) {
    if (!source.valid() || !dest.valid()) return;
    Edge edge;
    edge.source = source;
    edge.dest = dest;
    edge.source_generation = Generation(source);
    edge.synced = false;
    // One edge per (source, dest): a second copy of the same pair replaces the
    // first, because the bytes in `dest` are the ones the second copy wrote.
    for (auto& existing : edges_) {
        if (existing.source == source && existing.dest == dest) {
            existing = edge;
            Entry& dest_entry = entries_[dest];
            dest_entry.generation += 1;
            dest_entry.pending_write = true;
            return;
        }
    }
    edges_.push_back(edge);
    Entry& dest_entry = entries_[dest];
    dest_entry.generation += 1;
    dest_entry.pending_write = true;
}

void ResourceCoherenceMap::NoteSync(const BarrierKey& key) {
    if (!key.valid()) return;
    const auto it = entries_.find(key);
    if (it != entries_.end()) it->second.pending_write = false;
    for (auto& edge : edges_) {
        if (edge.dest == key) edge.synced = true;
    }
}

bool ResourceCoherenceMap::PendingWrite(const BarrierKey& key) const {
    const auto it = entries_.find(key);
    if (it == entries_.end()) return false;
    return it->second.pending_write;
}

bool ResourceCoherenceMap::Derived(const BarrierKey& source, const BarrierKey& dest) const {
    for (const auto& edge : edges_) {
        if (edge.source == source && edge.dest == dest) return true;
    }
    return false;
}

uint32_t ResourceCoherenceMap::UnsynchronisedCopies(const BarrierKey& source) const {
    uint32_t count = 0;
    for (const auto& edge : edges_) {
        if (edge.source != source) continue;
        if (edge.synced) continue;
        count += 1;
    }
    return count;
}

// ---------------------------------------------------------------------------
// 7. Buffer barriers
// ---------------------------------------------------------------------------

BufferBarrierPlan PlanBufferBarrier(const BufferBarrierRequest& request, Stage recorded) {
    BufferBarrierPlan plan;
    plan.sync_before = request.sync_before;
    plan.sync_after = request.sync_after;
    plan.access_before = request.access_before;
    plan.access_after = request.access_after;

    if (request.resource == nullptr) {
        // No resource: this is a global drain, which the transition and UAV
        // paths plan. Nothing to narrow here.
        plan.verdict = BufferVerdict::Kept;
        return plan;
    }
    if (request.sync_before == kStageNone && request.sync_after == kStageNone) {
        plan.verdict = BufferVerdict::Redundant;
        return plan;
    }
    // The access pair decides whether the barrier changes anything. The same
    // access on both sides is the pure visibility barrier, which is what can be
    // narrowed; different accesses describe a layout change the caller owns.
    if (request.access_before != request.access_after) {
        plan.verdict = BufferVerdict::Kept;
        return plan;
    }
    const bool pure_uav = Covers(request.access_before, kAccessUnorderedAccess) &&
                          request.access_before != kAccessNone;
    if (!pure_uav) {
        plan.verdict = BufferVerdict::Kept;
        return plan;
    }
    if (recorded == kStageNone) {
        plan.verdict = BufferVerdict::Kept;
        return plan;
    }
    // Only the producer side narrows. The stages after the barrier are not known
    // when it is recorded, so a consumer side the caller did not narrow itself
    // would be a guess, and a wrong one costs a race rather than a stall.
    const auto narrowed_before = static_cast<Stage>(recorded & request.sync_before);
    if (narrowed_before == kStageNone) {
        plan.verdict = BufferVerdict::Kept;
        return plan;
    }
    plan.sync_before = narrowed_before;
    plan.verdict = BufferVerdict::Narrowed;
    return plan;
}

BufferBarrierPlan BufferBarrierBatch::Add(const BufferBarrierRequest& request) {
    requests_ += 1;
    BufferBarrierPlan plan = PlanBufferBarrier(request, recorded_);
    if (!plan.records()) {
        if (plan.verdict == BufferVerdict::Redundant) redundant_ += 1;
        return plan;
    }
    // A barrier of the same resource, range and access pair already in the batch
    // is the same barrier. A barrier with a different access pair is kept, since
    // it changes the layout the earlier one assumed.
    for (size_t i = 0; i < ops_.size(); ++i) {
        const BufferBarrierRequest& op = ops_[i];
        if (op.resource != request.resource) continue;
        if (op.offset != request.offset || op.size != request.size) continue;
        if (op.access_before != request.access_before) continue;
        if (op.access_after != request.access_after) continue;
        if (op.sync_before != plan.sync_before || op.sync_after != plan.sync_after) continue;
        plan.verdict = BufferVerdict::Folded;
        folded_ += 1;
        return plan;
    }
    if (plan.verdict == BufferVerdict::Narrowed) narrowed_ += 1;
    BufferBarrierRequest recorded = request;
    recorded.sync_before = plan.sync_before;
    recorded.sync_after = plan.sync_after;
    ops_.push_back(recorded);
    plans_.push_back(plan);
    return plan;
}

}  // namespace blackwall::gpu::barriers
