// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What a barrier is allowed to drain.
//
// The console lets a title name the work a barrier waits for: a stage pair, an
// access pair and, when it has one, the range the barrier is about. The host's
// legacy barrier calls take none of that. The widest one, an unordered-access
// barrier over every resource (`pResource = nullptr`), drains the whole GPU.
// A list that only dispatched compute pays the same price as a list that drew
// a full frame, so the translation had to choose between correctness and the
// drain.
//
// This layer is the choice. It holds no device and records no command: every
// function is a decision over plain values, so the whole layer is testable
// without a GPU and the shim keeps the D3D12 calls. Three decisions live here.
//
//  * Which stages a drain must wait for. A drain's producer side is exactly the
//    set of stages the command list has recorded so far, so a list that only
//    dispatched names shading stages and not the raster ones it never ran.
//  * Which adjacent transitions collapse. Two transitions of one subresource
//    with nothing between them are one transition, and a pair that returns a
//    subresource to the state it was already in is no transition at all.
//  * Which resources share a barrier domain. A depth texture and a colour copy
//    made from it are different resources with different lifetimes. A write to
//    one never makes the other current, so it never forces a sync on it.
//
// Nothing here names a title, an offset or a console structure. The stage and
// access vocabulary is the barrier model's own, spelled in the words D3D12
// uses for the same four fields.

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace blackwall::gpu::barriers {

// ---------------------------------------------------------------------------
// 1. The stage and access vocabulary
// ---------------------------------------------------------------------------
//
// One bit per stage class a barrier can name on either side, and one per access
// class. The names are the barrier model's; a title's own sync word is not
// decoded into them here, because the shim is what sees the word and knows what
// it recorded.

enum class Stage : uint32_t {
    kStageNone = 0,
    // Raster draws, including a mesh dispatch: work that runs the graphics
    // pipeline's draw stages.
    kStageDraw = 1u << 0,
    // Compute dispatches and ray dispatches: the shading stages that are not
    // reached through a raster draw.
    kStageAllShading = 1u << 1,
    // A clear of an unordered-access view, which writes through the clear path
    // rather than through a shader.
    kStageClearUav = 1u << 2,
    // The copy engine's stages on a DIRECT list.
    kStageCopy = 1u << 3,
    // Render-target writes: a pixel shader with an unordered-access view over a
    // bound render target, and a fixed-function write to one.
    kStageRenderTarget = 1u << 4,
    // Depth-stencil writes.
    kStageDepthStencil = 1u << 5,
    // The resolve and present paths.
    kStageResolve = 1u << 6,
    kStageAll = 0x7Fu,
};

enum class Access : uint32_t {
    kAccessNone = 0,
    // ACCESS_UNORDERED_ACCESS: a shader or a clear reads and writes the range
    // without ordering either side.
    kAccessUnorderedAccess = 1u << 0,
    // ACCESS_COPY_DEST: the copy engine writes the range.
    kAccessCopyDest = 1u << 1,
    // ACCESS_COPY_SOURCE: the copy engine reads the range.
    kAccessCopySource = 1u << 2,
    // ACCESS_SHADER_RESOURCE: a shader reads the range.
    kAccessShaderRead = 1u << 3,
    kAccessRenderTarget = 1u << 4,
    kAccessDepthStencilWrite = 1u << 5,
    kAccessDepthStencilRead = 1u << 6,
    // ACCESS_COMMON, the state a resource sits in when nothing else names it.
    kAccessCommon = 1u << 7,
    kAccessAll = 0xFFu,
};

// The vocabulary at namespace scope, so a request reads as a set of stages and
// not as a list of qualified names.
inline constexpr Stage kStageNone = Stage::kStageNone;
inline constexpr Stage kStageDraw = Stage::kStageDraw;
inline constexpr Stage kStageAllShading = Stage::kStageAllShading;
inline constexpr Stage kStageClearUav = Stage::kStageClearUav;
inline constexpr Stage kStageCopy = Stage::kStageCopy;
inline constexpr Stage kStageRenderTarget = Stage::kStageRenderTarget;
inline constexpr Stage kStageDepthStencil = Stage::kStageDepthStencil;
inline constexpr Stage kStageResolve = Stage::kStageResolve;
inline constexpr Stage kStageAll = Stage::kStageAll;

inline constexpr Access kAccessNone = Access::kAccessNone;
inline constexpr Access kAccessUnorderedAccess = Access::kAccessUnorderedAccess;
inline constexpr Access kAccessCopyDest = Access::kAccessCopyDest;
inline constexpr Access kAccessCopySource = Access::kAccessCopySource;
inline constexpr Access kAccessShaderRead = Access::kAccessShaderRead;
inline constexpr Access kAccessRenderTarget = Access::kAccessRenderTarget;
inline constexpr Access kAccessDepthStencilWrite = Access::kAccessDepthStencilWrite;
inline constexpr Access kAccessDepthStencilRead = Access::kAccessDepthStencilRead;
inline constexpr Access kAccessCommon = Access::kAccessCommon;
inline constexpr Access kAccessAll = Access::kAccessAll;

// Two stages, or two accesses, as one set. The bits are the barrier model's, so
// a pair is the union of its parts and nothing else.
constexpr Stage operator|(Stage a, Stage b) noexcept {
    return static_cast<Stage>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
constexpr Access operator|(Access a, Access b) noexcept {
    return static_cast<Access>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
constexpr Stage operator&(Stage a, Stage b) noexcept {
    return static_cast<Stage>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}
constexpr Access operator&(Access a, Access b) noexcept {
    return static_cast<Access>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}
constexpr Stage& operator|=(Stage& a, Stage b) noexcept { return a = a | b; }
constexpr Access& operator|=(Access& a, Access b) noexcept { return a = a | b; }

// The producer and consumer pairs this layer admits. A pair that is not one of
// these is refused rather than guessed at, and the caller keeps the drain it
// had.
inline constexpr Stage kWriteHandoffProducers =
    kStageDraw | kStageAllShading | kStageClearUav | kStageRenderTarget;
inline constexpr Stage kReadHandoffConsumers =
    kStageAllShading | kStageClearUav | kStageCopy | kStageDraw | kStageResolve;

// Whether every bit of `wanted` is in `have`.
inline constexpr bool Covers(Stage have, Stage wanted) noexcept {
    return (have & wanted) == wanted;
}
inline constexpr bool Covers(Access have, Access wanted) noexcept {
    return (have & wanted) == wanted;
}

// ---------------------------------------------------------------------------
// 2. Which resources share a barrier domain
// ---------------------------------------------------------------------------

// The plane of a resource a barrier can be about. A depth-stencil texture is two
// planes of one subresource, and the copy engine transitions the whole
// subresource, so the two planes never collapse into one another. A colour copy
// made from a depth texture is a plane and a resource of its own.
enum class Plane : uint8_t {
    Color = 0,
    Depth = 1,
    Stencil = 2,
    Buffer = 3,
};

// The subresource word of a barrier that names all of them.
inline constexpr uint32_t kAllSubresources = 0xFFFFFFFFu;

// One resource, subresource and plane: what a barrier can be scoped to.
struct BarrierKey {
    const void* resource = nullptr;
    uint32_t subresource = kAllSubresources;
    Plane plane = Plane::Color;

    BarrierKey() = default;
    BarrierKey(const void* resource_, uint32_t subresource_, Plane plane_)
        : resource(resource_), subresource(subresource_), plane(plane_) {}

    bool operator==(const BarrierKey& other) const noexcept {
        return resource == other.resource && subresource == other.subresource &&
               plane == other.plane;
    }
    bool operator!=(const BarrierKey& other) const noexcept { return !(*this == other); }
    bool valid() const noexcept { return resource != nullptr; }
};

struct BarrierKeyHash {
    size_t operator()(const BarrierKey& key) const noexcept;
};

// The plane a barrier of a resource is about.
//
// `buffer` is true for a buffer, which has one plane and no depth or stencil
// part. `depth_format` and `stencil_format` say which planes a depth-stencil
// resource actually carries, because a format with a depth part and no stencil
// part has one.
Plane PlaneOf(bool is_buffer, bool depth_format, bool stencil_format,
              uint32_t subresource, bool stencil_plane) noexcept;

// Whether two keys belong to the same barrier domain, so a barrier recorded for
// one is a barrier for the other. Only the same key is. A depth texture and the
// colour copy made from it are never in one domain, whatever resource they were
// derived from: the copy holds bytes, not a view of the source.
bool SharesBarrierDomain(const BarrierKey& a, const BarrierKey& b) noexcept;

// ---------------------------------------------------------------------------
// 3. What a full drain may wait for
// ---------------------------------------------------------------------------
//
// A list-wide barrier names no resource, so the only thing a translation can
// narrow is the stage set on the producer side. The producer side of "wait for
// everything the GPU has done" is, for one command list, exactly the stages
// that list recorded before the barrier: a shader cannot write a resource on a
// list that never ran it. That set is a superset of the real producers by
// construction and it is narrower than every stage whenever the list is.

enum class DrainVerdict : uint8_t {
    // The producer side narrowed to the stages the list recorded.
    Narrowed = 0,
    // The list recorded nothing in the requested scope, so the request stands.
    NothingRecorded = 1,
    // The list recorded no stage at all, so there is nothing to narrow to.
    NoStagesRecorded = 2,
    // The caller asked for a scope narrower than the barrier model has.
    EmptyRequest = 3,
};

struct DrainScope {
    DrainVerdict verdict = DrainVerdict::NoStagesRecorded;
    Stage sync_before = kStageNone;
    Stage sync_after = kStageNone;
    Access access_before = kAccessNone;
    Access access_after = kAccessNone;

    bool narrowed() const noexcept { return verdict == DrainVerdict::Narrowed; }
};

// The producer side of a drain, narrowed to what the list recorded.
//
// `recorded` is every stage the list has recorded so far and `requested_before`
// is the stage set the caller would otherwise drain. The result's SyncBefore is
// `recorded & requested_before`, which is a superset of the real producers and
// a subset of the request. The consumer side is never narrowed here: the stages
// after the barrier are not known when it is recorded, so a narrowing of the
// waiter that the caller did not ask for would be a guess. The access fields
// follow the stage narrowing, and they stay what the caller asked for.
DrainScope PlanFullDrain(Stage recorded, Stage requested_before, Stage requested_after,
                         Access access_before, Access access_after) noexcept;

// ---------------------------------------------------------------------------
// 4. Scoping a drain to the resources a list bound
// ---------------------------------------------------------------------------
//
// A drain can be scoped to resources when, and only when, the list knows which
// resources it is about. Three things can be known: the range a title named
// resolved to a resource the list holds, the list bound resources for unordered
// access since the last barrier, or neither. Only the first two are scoping
// evidence; the third keeps the drain.

enum class UavVerdict : uint8_t {
    // The barrier names the resources the list resolved or bound.
    Scoped = 0,
    // The title named a range no resource of the list owns.
    UnresolvedRange = 1,
    // The list has no unordered-access binding to scope the barrier to.
    NoBoundTargets = 2,
    // More resources than one scoped barrier should carry.
    TooManyTargets = 3,
    // The stage pair is not one this layer admits.
    RefusedStagePair = 4,
};

// The most resources one scoped barrier carries before the drain is kept. A
// barrier over four resources is no cheaper than the drain when the drain is
// what the driver turns it into anyway.
inline constexpr uint32_t kMaxScopedTargets = 4;

struct UavScopeRequest {
    Stage producers = kStageNone;
    Stage consumers = kStageNone;
    Access access_before = kAccessUnorderedAccess;
    Access access_after = kAccessUnorderedAccess;
    uint32_t target_count = 0;
    bool range_resolved = true;
};

struct UavScope {
    UavVerdict verdict = UavVerdict::NoBoundTargets;
    Stage sync_before = kStageNone;
    Stage sync_after = kStageNone;
    Access access_before = kAccessNone;
    Access access_after = kAccessNone;

    bool scoped() const noexcept { return verdict == UavVerdict::Scoped; }
};

// Whether a drain may be scoped to the resources the caller holds.
UavScope PlanUavScope(const UavScopeRequest& request) noexcept;

// The name of each verdict, for a trace line and a test message.
const char* UavVerdictName(UavVerdict verdict) noexcept;
const char* DrainVerdictName(DrainVerdict verdict) noexcept;

// ---------------------------------------------------------------------------
// 5. Coalescing transitions
// ---------------------------------------------------------------------------
//
// A batch is the set of transitions one call asked for. Within it, two
// transitions of one key with nothing between them are one transition, and two
// that return the key to the state it already started in are none at all. Across
// calls the batch does not reach, because a command may have run in between and
// only the caller knows what the resource holds by then.

enum class TransitionVerdict : uint8_t {
    // The transition is recorded as planned.
    Record = 0,
    // The barrier names one state on both sides, so it is not a transition.
    SameState = 1,
    // The batch's earlier op for this key was rewritten to end where this one
    // does, so this one records nothing.
    FoldedIntoPrevious = 2,
    // This op and the batch's earlier op for the key cancel out.
    RoundTripCancelled = 3,
};

struct TransitionPlan {
    TransitionVerdict verdict = TransitionVerdict::Record;
    // What the recorded op must say. The before state is the caller's own: this
    // layer never rewrites a StateBefore it did not record itself, because the
    // host's own session is what validates the pair.
    uint32_t before = 0;
    uint32_t after = 0;

    bool records() const noexcept { return verdict == TransitionVerdict::Record; }
};

// One transition of a batch, as the caller asked for it.
struct TransitionRequest {
    BarrierKey key;
    uint32_t before = 0;
    uint32_t after = 0;
};

// One coalesced transition of a batch.
struct PlannedTransition {
    BarrierKey key;
    uint32_t before = 0;
    uint32_t after = 0;
    // How many of the batch's requests this op stands for: 1 for a request
    // recorded on its own, 2 or more for a fold.
    uint32_t folded = 1;
};

// The transitions of one barrier call, coalesced.
//
// The batch rewrites nothing that is already recorded, so it is fed the whole
// call before the host is asked for a barrier. Ordering is preserved: the ops
// come out in the order their first request came in, so two different keys
// never change places.
class TransitionBatch {
public:
    TransitionBatch() = default;

    // Plans one request. The result says whether the key is still recorded by an
    // earlier op of the batch, which is how a fold is reported.
    TransitionPlan Add(const TransitionRequest& request);

    const std::vector<PlannedTransition>& ops() const noexcept { return ops_; }
    size_t requests() const noexcept { return requests_; }
    size_t folded() const noexcept { return folded_; }
    size_t cancelled() const noexcept { return cancelled_; }
    size_t redundant() const noexcept { return redundant_; }
    // The ops the host must be asked for: a batch whose every request was
    // redundant asks for none.
    size_t emitted() const noexcept { return ops_.size(); }

private:
    struct Slot {
        BarrierKey key;
        size_t op_index = 0;
        bool live = false;
    };

    std::vector<PlannedTransition> ops_;
    std::unordered_map<BarrierKey, Slot, BarrierKeyHash> slots_;
    size_t requests_ = 0;
    size_t folded_ = 0;
    size_t cancelled_ = 0;
    size_t redundant_ = 0;
};

// ---------------------------------------------------------------------------
// 6. Depth and colour, tracked apart
// ---------------------------------------------------------------------------
//
// A colour copy of a depth texture is a resource of its own. Once the copy has
// run, the copy holds bytes; a later write to the depth texture changes the
// depth texture and nothing else, so it must not mark the copy as needing a
// sync, and a barrier on the copy must not be taken as a barrier on the depth
// texture. This map keeps the two apart and counts what it kept apart, so a run
// can show the syncs it did not pay for.

class ResourceCoherenceMap {
public:
    void Reset();

    // How many writes have reached the key.
    uint32_t Generation(const BarrierKey& key) const;

    // A write reached the key: its bytes are no longer current for a reader.
    void NoteWrite(const BarrierKey& key);

    // `dest` was copied from `source` at the source's current generation, so the
    // bytes in `dest` are current and it needs no sync until it is written
    // again. The edge is recorded so a later write to `source` is known to leave
    // `dest` alone.
    void NoteCopy(const BarrierKey& source, const BarrierKey& dest);

    // A barrier over the key that makes its bytes current for its readers.
    void NoteSync(const BarrierKey& key);

    // Whether a reader of the key needs a barrier first.
    bool PendingWrite(const BarrierKey& key) const;

    // Whether `dest` was ever copied from `source`.
    bool Derived(const BarrierKey& source, const BarrierKey& dest) const;
    // How many copies were made from `source` and not synced since. A write to
    // `source` does not make any of them current, and this number is what says
    // so; it is reported, not acted on.
    uint32_t UnsynchronisedCopies(const BarrierKey& source) const;
    size_t copies_tracked() const noexcept { return edges_.size(); }
    // How many transitions a write to one key avoided on the copies of another.
    size_t independence_saves() const noexcept { return independence_saves_; }

private:
    struct Entry {
        uint32_t generation = 0;
        bool pending_write = false;
    };
    struct Edge {
        BarrierKey source;
        BarrierKey dest;
        uint32_t source_generation = 0;
        bool synced = false;
    };

    std::unordered_map<BarrierKey, Entry, BarrierKeyHash> entries_;
    std::vector<Edge> edges_;
    size_t independence_saves_ = 0;
};

// ---------------------------------------------------------------------------
// 7. Buffer barriers
// ---------------------------------------------------------------------------
//
// An enhanced buffer barrier names its own stage and access pairs, so a guest
// that sends one is already precise and is passed through. Two shapes are not
// precise and are narrowed here.
//
//  * A pure unordered-access barrier, whose access is the same on both sides,
//    changes no layout: it exists so that writes are visible. Its stage pair can
//    be narrowed to the stages the list has recorded, which is what the pair
//    means.
//  * A barrier that names the same access on both sides and both stages as ALL
//    is the same drain the legacy path calls a UAV barrier.

enum class BufferVerdict : uint8_t {
    // The barrier is passed through unchanged.
    Kept = 0,
    // The stage pair narrowed to what the list recorded.
    Narrowed = 1,
    // A later barrier in the same call covers this one.
    Folded = 2,
    // The barrier changes nothing and is dropped.
    Redundant = 3,
};

struct BufferBarrierRequest {
    const void* resource = nullptr;
    uint64_t offset = 0;
    uint64_t size = ~0ull;
    Stage sync_before = kStageNone;
    Stage sync_after = kStageNone;
    Access access_before = kAccessNone;
    Access access_after = kAccessNone;
};

struct BufferBarrierPlan {
    BufferVerdict verdict = BufferVerdict::Kept;
    Stage sync_before = kStageNone;
    Stage sync_after = kStageNone;
    Access access_before = kAccessNone;
    Access access_after = kAccessNone;

    bool records() const noexcept { return verdict != BufferVerdict::Redundant &&
                                           verdict != BufferVerdict::Folded; }
};

// Plans one buffer barrier of a batch. `recorded` is the stage set the list has
// recorded; a resource that appears twice in the batch with the same access pair
// and the same range is one barrier.
BufferBarrierPlan PlanBufferBarrier(const BufferBarrierRequest& request, Stage recorded);

// The buffer barriers of one call, coalesced. A repeated (resource, range,
// accesses) is one barrier; two barriers with the same resource and different
// accesses are two, because the first changes the layout the second assumes.
class BufferBarrierBatch {
public:
    explicit BufferBarrierBatch(Stage recorded) : recorded_(recorded) {}

    BufferBarrierPlan Add(const BufferBarrierRequest& request);
    const std::vector<BufferBarrierRequest>& ops() const noexcept { return ops_; }
    size_t requests() const noexcept { return requests_; }
    size_t folded() const noexcept { return folded_; }
    size_t redundant() const noexcept { return redundant_; }
    size_t narrowed() const noexcept { return narrowed_; }

private:
    Stage recorded_ = kStageNone;
    std::vector<BufferBarrierRequest> ops_;
    std::vector<BufferBarrierPlan> plans_;
    size_t requests_ = 0;
    size_t folded_ = 0;
    size_t redundant_ = 0;
    size_t narrowed_ = 0;
};

}  // namespace blackwall::gpu::barriers
