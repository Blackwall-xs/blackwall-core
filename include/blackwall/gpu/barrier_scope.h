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
// without a GPU and the shim keeps the D3D12 calls. Four decisions live here.
//
//  * How one barrier call is emitted. Its transitions are planned together, so
//    two of one subresource with nothing between them are one transition and a
//    pair that returns a subresource to the state it was already in is none, and
//    the plan says which slot of the call each settled barrier is emitted at.
//  * Which resources a drain may be scoped to. A sync point names the range it is
//    about; when that range belongs to a resource the runner holds, the barrier
//    can name it instead of every buffer of the GPU.
//  * Which resources share a barrier domain. A depth texture and a colour copy
//    made from it are different resources with different lifetimes. A write to
//    one never makes the other current, so it never forces a sync on it.
//  * Which buffer barriers of one enhanced call are the same barrier.
//
// What this layer does not do is narrow the stage set of a barrier to what a
// command list recorded, and that is deliberate. A barrier's producer side is
// every write the queue may order before it, and the stages one list recorded
// are not a superset of those writes: a bundle executes stages it never noted, a
// copy-tile, a resolve-query or a typed clear writes without passing a stage
// entry point, and a command list recorded later can be submitted earlier, so
// its work is ordered before this barrier and is invisible here. A stage set
// narrowed on record-time evidence is therefore a guess whose failure mode is a
// silent race, so the guest's own stage pair is what the host is handed.
//
// Whether the shim consults any of these decisions is opt-in and off by default:
// the environment variable `BLACKWALL_GPU_BARRIER_SCOPE` arms the wiring only
// when its value is exactly "1", and it is read fresh on every consultation.
// With the switch off the shim emits the barriers it emitted before this layer
// existed: a sync point's drain is the whole-GPU pair, every transition of a
// call is handed to the host, and an enhanced call's buffer barriers are passed
// through.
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
// 0. The switch
// ---------------------------------------------------------------------------

// The variable that arms the wiring. Read fresh on every consultation.
inline constexpr const char* kScopeSwitchEnvVar = "BLACKWALL_GPU_BARRIER_SCOPE";

// Whether an environment value arms the wiring. Opt-in: only the exact string
// "1" does. Absent, empty, "0", "true", "on", " 1" and anything else leave
// the barrier paths as they were.
bool BarrierScopeSwitchIsOn(const char* value) noexcept;

// The same question against `BLACKWALL_GPU_BARRIER_SCOPE`, read fresh on every
// call so a test can flip it in its own process.
bool BarrierScopeWiringEnabled() noexcept;

// ---------------------------------------------------------------------------
// 1. The stage and access vocabulary
// ---------------------------------------------------------------------------
//
// One bit per stage class a barrier can name on either side, and one per access
// class. The shim is what sees the guest's sync and access words and classes them
// into these bits; the word itself is carried beside them, on the request that
// holds a barrier, because a class collapses distinct bits (every shading stage
// is one class) and a decision that has to tell two barriers apart is made on the
// word, not on the class.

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

// The plane a copy edge keys a resource on.
//
// A copy call carries no state word of its own, so the state a resource sits in
// when it is copied is whatever the list last recorded for it, often nothing at
// all (state 0). The plane therefore comes from what the resource is: a buffer
// is a buffer plane, a depth-format texture is a depth plane whatever state
// word a copy would carry, and a colour copy of it is a colour plane of its own.
// `state_names_depth` is the last state the list recorded for the resource and is
// consulted only when the format names neither a depth nor a stencil part (a
// typeless depth-capable texture).
Plane PlaneOfCopy(bool is_buffer, bool depth_format, bool stencil_format,
                  bool state_names_depth) noexcept;

// Whether two keys belong to the same barrier domain, so a barrier recorded for
// one is a barrier for the other. Only the same key is. A depth texture and the
// colour copy made from it are never in one domain, whatever resource they were
// derived from: the copy holds bytes, not a view of the source.
bool SharesBarrierDomain(const BarrierKey& a, const BarrierKey& b) noexcept;

// ---------------------------------------------------------------------------
// 3. Scoping a drain to the resources a list bound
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

// ---------------------------------------------------------------------------
// 4. Coalescing transitions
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
// 5. Planning one barrier call
// ---------------------------------------------------------------------------
//
// A call's transitions are planned together and the host is asked for each
// settled state once. Planning them together is only sound while nothing else
// can touch a key between its two requests, and the batch cannot see the
// barriers that can: only transitions are fed to it, so a barrier of another
// kind, or a global one, that sits between two requests of one key is invisible
// to it. The call is therefore cut into segments at every barrier that is not a
// transition, and each segment is planned on its own.
//
// The other shape the review allowed is emitting the settled op at the last live
// slot of its key instead of holding the batch still. Both respect the recorded
// dependency; closing the segment also keeps a settled barrier where the caller
// first recorded it, so it never lands after work it was recorded before. That is
// the shape taken here.

enum class CallBarrierKind : uint8_t {
    // A legacy transition of one key.
    Transition = 0,
    // An unordered-access barrier, which is a barrier of every unordered-access
    // resource of the GPU.
    Uav = 1,
    // An aliasing barrier, which no filter applies to.
    Aliasing = 2,
};

// One barrier of a call, as the caller asked for it.
struct CallBarrier {
    CallBarrierKind kind = CallBarrierKind::Transition;
    // The key of a transition. Unused by the other two kinds.
    BarrierKey key;
    // Whether the caller could translate this barrier into a host one. A barrier
    // it could not translate carries nothing, so it is dropped and it cuts no
    // segment: nothing of it reaches the host.
    bool carries = true;
    uint32_t before = 0;
    uint32_t after = 0;
};

enum class CallSlotVerdict : uint8_t {
    // The barrier reaches the host as the call asked for it.
    Emit = 0,
    // A transition: the host is handed this segment's settled op here, once.
    EmitSettled = 1,
    // Nothing reaches the host for this slot.
    Drop = 2,
};

// What one slot of the call emits.
struct CallSlot {
    CallSlotVerdict verdict = CallSlotVerdict::Drop;
    uint32_t before = 0;
    uint32_t after = 0;
};

// One barrier call, planned slot by slot.
//
// Every slot of the call gets a verdict, so the caller walks its own array once
// and hands the host exactly the barriers the plan keeps. A settled op is named
// at one slot and dropped at the others, which is what stops a folded transition
// from being emitted more than once with a state the first copy has already left
// behind.
class BarrierCallPlan {
public:
    void Add(const CallBarrier& barrier);

    // Settles the last segment. Idempotent, and required before the slots are
    // read: a fold can still rewrite its op until the segment closes.
    void Finish();

    const std::vector<CallSlot>& slots() const noexcept { return slots_; }
    // How many barriers the host is asked for.
    size_t emitted() const noexcept;
    size_t folded() const noexcept { return folded_; }
    size_t cancelled() const noexcept { return cancelled_; }
    size_t redundant() const noexcept { return redundant_; }

private:
    struct Pending {
        size_t slot = 0;
        uint32_t before = 0;
        uint32_t after = 0;
        bool live = false;
    };

    void CloseSegment();

    std::vector<CallSlot> slots_;
    std::unordered_map<BarrierKey, Pending, BarrierKeyHash> pending_;
    TransitionBatch batch_;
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

    // The emission's question for a sync: does the key hold a pending write
    // that a reader would miss? Every call is counted as a read of the map, and
    // a false answer is counted as a sync the map kept apart.
    bool SyncNeeded(const BarrierKey& key);

    // Whether `dest` was ever copied from `source`.
    bool Derived(const BarrierKey& source, const BarrierKey& dest) const;
    // How many copies were made from `source` and not synced since. A write to
    // `source` does not make any of them current, and this number is what says
    // so; it is reported, not acted on.
    uint32_t UnsynchronisedCopies(const BarrierKey& source) const;
    size_t copies_tracked() const noexcept { return edges_.size(); }
    // How many writes to one key found a copy derived from it and left it alone.
    size_t independence_saves() const noexcept { return independence_saves_; }
    // How many times the emission consulted the map about a sync.
    size_t reads() const noexcept { return reads_; }
    // How many syncs the map answered were not needed.
    size_t skipped_syncs() const noexcept { return skipped_syncs_; }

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
    size_t reads_ = 0;
    size_t skipped_syncs_ = 0;
};

// 6b. Consulting the map when a transition is emitted
//
// A transition into a writable state is a write: the key's bytes are stale from
// here and its readers owe a sync. A transition into any other state is the sync
// that makes the key's bytes current for its readers, and whether that sync is
// owed is a question only the map can answer. When the map holds no pending
// write for the key, nothing was written that a reader could miss, so the
// emission skips the sync and counts the save. A write to one key never reaches
// the copies derived from it, so a write to a depth texture leaves the colour
// copy made from it with nothing pending and the copy's next sync is skipped.
//
// The host barrier is not the map's to drop. A transition also sets the layout
// and the state the host validates, so every transition the plan keeps is still
// handed to the host; what the consult skips is the coherence sync beside it.
// Every read-state transition reads the map and every read is counted, so a test
// can show the consultations and the syncs they skipped.

enum class CoherenceVerdict : uint8_t {
    // The transition ends in a writable state: the key is stale for its readers.
    Write = 0,
    // The transition reads the key and the map holds a pending write: the sync
    // makes the bytes current.
    Sync = 1,
    // The transition reads the key and the map holds nothing pending: the sync
    // is redundant and is skipped.
    SkippedSync = 2,
};

struct CoherenceDecision {
    CoherenceVerdict verdict = CoherenceVerdict::SkippedSync;
    // Whether the decision read the map. A write records bytes going stale
    // whatever the map held, so it does not read.
    bool read_map = false;
};

// Plans the coherence side of one transition of `key`. A write records a write;
// any other state is the sync the map decides. `writes` is the caller's own
// classification of the destination state in the barrier model's words. A key
// that names no resource reaches no map entry, so it reads nothing and skips.
CoherenceDecision PlanCoherenceSync(ResourceCoherenceMap& map, const BarrierKey& key,
                                    bool writes);

// The name of each coherence verdict, for a trace line and a test message.
const char* CoherenceVerdictName(CoherenceVerdict verdict) noexcept;

// ---------------------------------------------------------------------------
// 7. Buffer barriers
// ---------------------------------------------------------------------------
//
// An enhanced buffer barrier names its own stage and access pairs, so a guest
// that sends one is already precise and is handed to the host with the words it
// gave. This section removes two shapes and narrows nothing.
//
//  * A barrier that names no stage on either side orders nothing, so it is
//    dropped.
//  * A barrier that repeats an earlier one of the same call - same resource,
//    same range, and the same four raw words the guest recorded - is that same
//    barrier, and it is emitted once.
//
// The repeat test compares the guest's raw words, not the stage and access
// classes held beside them. A class collapses distinct bits: every shading stage
// is one class, so a barrier whose producer side is vertex shading and one whose
// producer side is pixel shading compare equal as classes while asking the queue
// to wait for different work. Folding those two would drop one side's wait, so
// only barriers whose words match exactly are one barrier.

enum class BufferVerdict : uint8_t {
    // The barrier is passed through unchanged.
    Kept = 0,
    // An earlier barrier in the same call is the same barrier.
    Folded = 1,
    // The barrier names no stage, so it changes nothing and is dropped.
    Redundant = 2,
};

struct BufferBarrierRequest {
    const void* resource = nullptr;
    uint64_t offset = 0;
    uint64_t size = ~0ull;
    Stage sync_before = kStageNone;
    Stage sync_after = kStageNone;
    Access access_before = kAccessNone;
    Access access_after = kAccessNone;
    // The guest's own sync and access words, before they were classed into the
    // four fields above. Two barriers are the same barrier only when these
    // match as well: the classes collapse distinct bits, so equal classes are
    // not equal requests.
    uint32_t sync_before_raw = 0;
    uint32_t sync_after_raw = 0;
    uint32_t access_before_raw = 0;
    uint32_t access_after_raw = 0;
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

// Plans one buffer barrier of a call. A barrier that names no stage at all
// changes nothing, and every other barrier is passed through exactly as the guest
// recorded it: its stage pair is the guest's, not this layer's to narrow.
BufferBarrierPlan PlanBufferBarrier(const BufferBarrierRequest& request);

// The buffer barriers of one call, coalesced. A repeat of the same resource, the
// same range and all four raw words is one barrier. Two barriers with the same
// resource and different accesses are two, because the first changes the layout
// the second assumes; two with the same classes and different raw words are two
// as well, because the words name different producer and consumer sets.
class BufferBarrierBatch {
public:
    BufferBarrierBatch() = default;

    BufferBarrierPlan Add(const BufferBarrierRequest& request);
    const std::vector<BufferBarrierRequest>& ops() const noexcept { return ops_; }
    size_t requests() const noexcept { return requests_; }
    size_t folded() const noexcept { return folded_; }
    size_t redundant() const noexcept { return redundant_; }

private:
    std::vector<BufferBarrierRequest> ops_;
    std::vector<BufferBarrierPlan> plans_;
    size_t requests_ = 0;
    size_t folded_ = 0;
    size_t redundant_ = 0;
};

}  // namespace blackwall::gpu::barriers
