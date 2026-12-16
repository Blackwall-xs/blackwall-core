// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/barrier_scope.h"

#include <cstddef>
#include <cstdlib>

namespace blackwall::gpu::barriers {

// ---------------------------------------------------------------------------
// 0. The switch
// ---------------------------------------------------------------------------

bool BarrierScopeSwitchIsOn(const char* value) noexcept {
    // Opt-in: the one exact value "1" arms the wiring. Everything else,
    // including a value that only starts with a 1 or carries spaces, leaves the
    // barrier paths unchanged.
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool BarrierScopeWiringEnabled() noexcept {
    // Read on every call rather than cached: a test that flips the variable in
    // its own process must see the flip, and one environment read per barrier
    // call is not the switched-off path's cost to hide.
#if defined(_MSC_VER)
    char* value = nullptr;
    size_t value_bytes = 0;
    if (_dupenv_s(&value, &value_bytes, kScopeSwitchEnvVar) != 0) {
        value = nullptr;
    }
    const bool enabled = BarrierScopeSwitchIsOn(value);
    std::free(value);
    return enabled;
#else
    return BarrierScopeSwitchIsOn(std::getenv(kScopeSwitchEnvVar));
#endif
}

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

Plane PlaneOfCopy(bool is_buffer, bool depth_format, bool stencil_format,
                  bool state_names_depth) noexcept {
    if (is_buffer) return Plane::Buffer;
    if (depth_format || stencil_format) {
        // The copy engine moves the whole subresource, so a depth-capable
        // format keys on its depth plane and never on the colour plane.
        return depth_format ? Plane::Depth : Plane::Stencil;
    }
    // A format that names no depth part is still a depth texture when the list
    // recorded it in a depth state: a typeless depth-capable format.
    return state_names_depth ? Plane::Depth : Plane::Color;
}

bool SharesBarrierDomain(const BarrierKey& a, const BarrierKey& b) noexcept {
    // Same resource, same subresource, same plane. A copy of a resource is a
    // different resource, so it is never in the same domain, however it was
    // made: the copy holds the bytes it was given, not a view of the source.
    return a == b;
}

// ---------------------------------------------------------------------------
// 3. Scoping a drain to resources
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
// 4. Transition coalescing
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
// 5. Planning one barrier call
// ---------------------------------------------------------------------------

namespace {

// Whether a barrier of `kind` can fold across nothing at all: only a transition
// reaches the batch, so every other kind closes the current segment.
bool CutsSegment(CallBarrierKind kind) noexcept {
    return kind != CallBarrierKind::Transition;
}

}  // namespace

void BarrierCallPlan::Add(const CallBarrier& barrier) {
    const size_t index = slots_.size();
    slots_.push_back(CallSlot{});

    if (!barrier.carries) {
        // Nothing of this barrier reaches the host, so nothing of it can sit
        // between two requests either.
        return;
    }

    if (CutsSegment(barrier.kind)) {
        // A barrier of another kind, or a global one, orders work the batch
        // cannot see. Nothing may fold across it.
        CloseSegment();
        slots_[index].verdict = CallSlotVerdict::Emit;
        return;
    }

    if (!barrier.key.valid()) {
        // A transition that names no resource is the caller's, emitted as it
        // arrived. It still cuts the segment: it is a barrier of something.
        CloseSegment();
        slots_[index].verdict = CallSlotVerdict::Emit;
        return;
    }

    const TransitionPlan plan = batch_.Add(
        TransitionRequest{barrier.key, barrier.before, barrier.after});
    switch (plan.verdict) {
        case TransitionVerdict::Record: {
            // The op is the segment's, and this slot is where the host hears
            // about it.
            Pending& pending = pending_[barrier.key];
            pending.slot = index;
            pending.before = plan.before;
            pending.after = plan.after;
            pending.live = true;
            // The slot is settled when the segment closes: a later request can
            // still rewrite this op, and one can cancel it out.
            break;
        }
        case TransitionVerdict::FoldedIntoPrevious: {
            // The op keeps its slot; only the state it ends in moves.
            const auto it = pending_.find(barrier.key);
            if (it != pending_.end()) {
                it->second.before = plan.before;
                it->second.after = plan.after;
            }
            folded_ += 1;
            break;
        }
        case TransitionVerdict::RoundTripCancelled: {
            // The op this request cancelled is gone from the batch, so its slot
            // records nothing.
            const auto it = pending_.find(barrier.key);
            if (it != pending_.end()) it->second.live = false;
            cancelled_ += 1;
            break;
        }
        case TransitionVerdict::SameState:
            redundant_ += 1;
            break;
    }
}

void BarrierCallPlan::Finish() { CloseSegment(); }

size_t BarrierCallPlan::emitted() const noexcept {
    size_t count = 0;
    for (const CallSlot& slot : slots_) {
        if (slot.verdict != CallSlotVerdict::Drop) count += 1;
    }
    return count;
}

void BarrierCallPlan::CloseSegment() {
    // Every live op is named at the slot of its first request, with the state the
    // segment settled on. A fold that rewrote the op is heard here and nowhere
    // else, so one request never becomes two barriers.
    for (const auto& entry : pending_) {
        if (!entry.second.live) continue;
        CallSlot& slot = slots_[entry.second.slot];
        slot.verdict = CallSlotVerdict::EmitSettled;
        slot.before = entry.second.before;
        slot.after = entry.second.after;
    }
    pending_.clear();
    batch_ = TransitionBatch{};
}

// ---------------------------------------------------------------------------
// 6. Depth and colour, tracked apart
// ---------------------------------------------------------------------------

void ResourceCoherenceMap::Reset() {
    entries_.clear();
    edges_.clear();
    independence_saves_ = 0;
    reads_ = 0;
    skipped_syncs_ = 0;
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

bool ResourceCoherenceMap::SyncNeeded(const BarrierKey& key) {
    reads_ += 1;
    const bool needed = PendingWrite(key);
    if (!needed) skipped_syncs_ += 1;
    return needed;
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

CoherenceDecision PlanCoherenceSync(ResourceCoherenceMap& map, const BarrierKey& key,
                                    bool writes) {
    CoherenceDecision decision;
    if (!key.valid()) {
        // A key that names no resource reaches no map entry, so there is nothing
        // to read and nothing to make current.
        decision.verdict = CoherenceVerdict::SkippedSync;
        return decision;
    }
    if (writes) {
        // A write makes the key stale whatever the map held, so the map is told
        // and not read.
        map.NoteWrite(key);
        decision.verdict = CoherenceVerdict::Write;
        return decision;
    }
    decision.read_map = true;
    if (map.SyncNeeded(key)) {
        map.NoteSync(key);
        decision.verdict = CoherenceVerdict::Sync;
        return decision;
    }
    decision.verdict = CoherenceVerdict::SkippedSync;
    return decision;
}

const char* CoherenceVerdictName(CoherenceVerdict verdict) noexcept {
    switch (verdict) {
        case CoherenceVerdict::Write: return "write";
        case CoherenceVerdict::Sync: return "sync";
        case CoherenceVerdict::SkippedSync: return "skipped-sync";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// 7. Buffer barriers
// ---------------------------------------------------------------------------

BufferBarrierPlan PlanBufferBarrier(const BufferBarrierRequest& request) {
    BufferBarrierPlan plan;
    plan.sync_before = request.sync_before;
    plan.sync_after = request.sync_after;
    plan.access_before = request.access_before;
    plan.access_after = request.access_after;

    // The only barrier this layer removes on its own is one that names no stage
    // at all on both raw words: it orders nothing, so it changes nothing. Every
    // other barrier is the guest's, stage pair and access pair included. A stage
    // class this layer does not map (raytracing post-build info, video sync,
    // split) names real guest work even when it classes to nothing, so a
    // barrier whose classes are unmapped but whose raw words are nonzero survives
    // planning instead of being dropped as if it named nothing. A producer-side
    // narrowing would need the set of every write the queue may order before the
    // barrier, and a command list cannot answer that at record time.
    if (request.sync_before == kStageNone && request.sync_after == kStageNone &&
        request.sync_before_raw == 0 && request.sync_after_raw == 0) {
        plan.verdict = BufferVerdict::Redundant;
        return plan;
    }
    plan.verdict = BufferVerdict::Kept;
    return plan;
}

BufferBarrierPlan BufferBarrierBatch::Add(const BufferBarrierRequest& request) {
    requests_ += 1;
    BufferBarrierPlan plan = PlanBufferBarrier(request);
    if (!plan.records()) {
        if (plan.verdict == BufferVerdict::Redundant) redundant_ += 1;
        return plan;
    }
    // A barrier of the same resource, range and all four raw words already in the
    // batch is the same barrier. A barrier that differs in any of them is kept:
    // a different access pair changes the layout the earlier one assumed, and a
    // different raw word names a different producer or consumer set even when it
    // classes the same (every shading stage is one class, so vertex shading and
    // pixel shading compare equal as classes and are not the same wait). The
    // classes are compared too, which is redundant for the kept barrier and
    // cheap, so a request built without raw words still folds with itself.
    for (size_t i = 0; i < ops_.size(); ++i) {
        const BufferBarrierRequest& op = ops_[i];
        if (op.resource != request.resource) continue;
        if (op.offset != request.offset || op.size != request.size) continue;
        if (op.access_before != request.access_before) continue;
        if (op.access_after != request.access_after) continue;
        if (op.sync_before != plan.sync_before || op.sync_after != plan.sync_after) continue;
        if (op.sync_before_raw != request.sync_before_raw) continue;
        if (op.sync_after_raw != request.sync_after_raw) continue;
        if (op.access_before_raw != request.access_before_raw) continue;
        if (op.access_after_raw != request.access_after_raw) continue;
        plan.verdict = BufferVerdict::Folded;
        folded_ += 1;
        return plan;
    }
    BufferBarrierRequest recorded = request;
    recorded.sync_before = plan.sync_before;
    recorded.sync_after = plan.sync_after;
    ops_.push_back(recorded);
    plans_.push_back(plan);
    return plan;
}

}  // namespace blackwall::gpu::barriers
