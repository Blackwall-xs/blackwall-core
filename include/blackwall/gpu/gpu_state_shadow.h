// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The GPU state shadow and the fast-clear/compression resolve transition table.
//
// Two costs a recorded frame keeps paying are avoidable without touching the
// host: a state write that repeats the value the host already holds, and a
// resolve or decompress recorded for a surface that is already in the layout the
// consumer needs. Both are decisions over plain values, so both live here,
// without a device, and the caller keeps the host calls.
//
//  * The state shadow keeps the last value written to each slot of a state
//    group and a mask of the groups written since the last draw or dispatch. A
//    write that repeats the value already held changes nothing and does not mark
//    its group dirty, within a batch and across the batches after it. The table
//    is a fixed-size inline array: a write allocates nothing, and a slot the
//    table has no room for is reported as an overflow and treated as dirty
//    rather than as unchanged, so a bounded table can lose a deduplication but
//    never hide a state change.
//
//  * The resolve table maps a surface's compression state (uncompressed,
//    compressed, fast-cleared) and the consumer about to touch it to the one
//    transition that must be emitted before that use, or none. The table is
//    fixed at compile time and checked there: every cell is sound, every
//    consumer that reads samples leaves the surface uncompressed, and a
//    render-target write ends a fast clear without a resolve. A per-surface
//    tracker applies the table and updates the state, so a second read of the
//    surface that the first read already decompressed emits nothing, and a
//    clear of an already fast-cleared surface with the same clear value is
//    suppressed instead of reinstalling metadata it already has. The keyed
//    shadow over several surfaces is bounded the same way as the state shadow:
//    a surface it has no room for is answered with a conservative resolve on
//    every use, never with a stale claim that it is already resolved.
//
// This is dormant code: no render path calls it yet and it sits behind no
// switch. Wiring the call sites behind an off-by-default switch, with a boot
// check and a measured before/after host-call count, is tracked in issue #443.
//
// Nothing here names a title, a capture or a guest offset. The states and
// consumers are the model's own.

#include <cstddef>
#include <cstdint>

#include "blackwall/gpu/barrier_scope.h"

namespace blackwall::gpu::state {

// ---------------------------------------------------------------------------
// 1. Dirty state groups
// ---------------------------------------------------------------------------
//
// One bit per group of state a draw or dispatch binds. A group is the unit of
// invalidation: a write marks its group, and a consumer that flushes its state
// asks for the groups it reads. Graphics and compute share the pipeline and the
// root arguments but not the root signature, so the two masks name each side's
// groups and overlap only where the host state is actually shared.

enum class StateGroup : uint32_t {
    kNone = 0,
    // The bound pipeline state object.
    kPipeline = 1u << 0,
    // The graphics and compute root signatures, bound through separate slots.
    kGraphicsRootSignature = 1u << 1,
    kComputeRootSignature = 1u << 2,
    // Root constants and root descriptor tables.
    kRootArguments = 1u << 3,
    // A shader-visible descriptor table binding.
    kDescriptorTable = 1u << 4,
    // Vertex buffers and input layout, read by a draw only.
    kVertexInput = 1u << 5,
    kIndexBuffer = 1u << 6,
    // Render target and depth-stencil bindings, read by a draw only.
    kRenderTargets = 1u << 7,
    kViewportScissor = 1u << 8,
    // Blend factor, stencil reference and sample mask, read by a draw only.
    kOutputMerger = 1u << 9,
    kAll = 0x3FFu,
};

inline constexpr StateGroup kGroupNone = StateGroup::kNone;
inline constexpr StateGroup kPipeline = StateGroup::kPipeline;
inline constexpr StateGroup kGraphicsRootSignature = StateGroup::kGraphicsRootSignature;
inline constexpr StateGroup kComputeRootSignature = StateGroup::kComputeRootSignature;
inline constexpr StateGroup kRootArguments = StateGroup::kRootArguments;
inline constexpr StateGroup kDescriptorTable = StateGroup::kDescriptorTable;
inline constexpr StateGroup kVertexInput = StateGroup::kVertexInput;
inline constexpr StateGroup kIndexBuffer = StateGroup::kIndexBuffer;
inline constexpr StateGroup kRenderTargets = StateGroup::kRenderTargets;
inline constexpr StateGroup kViewportScissor = StateGroup::kViewportScissor;
inline constexpr StateGroup kOutputMerger = StateGroup::kOutputMerger;
inline constexpr StateGroup kAllGroups = StateGroup::kAll;

constexpr StateGroup operator|(StateGroup a, StateGroup b) noexcept {
    return static_cast<StateGroup>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
constexpr StateGroup operator&(StateGroup a, StateGroup b) noexcept {
    return static_cast<StateGroup>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}
constexpr StateGroup operator~(StateGroup a) noexcept {
    return static_cast<StateGroup>(~static_cast<uint32_t>(a));
}
constexpr StateGroup& operator|=(StateGroup& a, StateGroup b) noexcept { return a = a | b; }

// Whether every bit of `group` is in `mask`.
inline constexpr bool HasGroup(StateGroup mask, StateGroup group) noexcept {
    return (mask & group) == group;
}

// What a draw flushes: the graphics root signature, the vertex and render
// target groups, and the groups shared with compute.
inline constexpr StateGroup kGraphicsDirtyGroups =
    kPipeline | kGraphicsRootSignature | kRootArguments | kDescriptorTable | kVertexInput |
    kIndexBuffer | kRenderTargets | kViewportScissor | kOutputMerger;

// What a dispatch flushes. A viewport write or a render-target bind does not
// reach a dispatch, so it stays dirty for the next draw.
inline constexpr StateGroup kComputeDirtyGroups =
    kPipeline | kComputeRootSignature | kRootArguments | kDescriptorTable;

enum class StateWriteVerdict : uint8_t {
    // The value differs from the one the shadow held: the group is dirty.
    Changed = 0,
    // The value is the one already held: the write changes nothing.
    Unchanged = 1,
    // The bounded table had no room for this slot. The group is marked dirty
    // conservatively and the write is not deduplicated.
    Overflow = 2,
    // The write named no group, so it records nothing.
    NoGroup = 3,
};

const char* StateWriteVerdictName(StateWriteVerdict verdict) noexcept;

// The shadow of the host's bound state for one command list.
//
// The table is an inline fixed-size array and every method is noexcept: no
// write allocates, so a per-draw state write cannot fail on memory. `kCapacity`
// is the most slots the shadow remembers at once, across all groups.
class GpuStateShadow {
public:
    static constexpr size_t kCapacity = 48;

    void Reset() noexcept;

    // Records one write of `slot` in `group`. A group is normally one bit; a
    // mask is accepted and marks every group in it. `slot` is the caller's token
    // for the slot within its group.
    StateWriteVerdict Write(StateGroup group, uint32_t slot, uint64_t value) noexcept;

    // The last value written to a slot, when the shadow still holds it.
    bool Lookup(StateGroup group, uint32_t slot, uint64_t* out) const noexcept;

    // The groups written and not yet consumed.
    StateGroup dirty() const noexcept { return dirty_; }
    bool IsDirty(StateGroup group) const noexcept { return (dirty_ & group) != kGroupNone; }

    // The groups in `groups` that are dirty; they are cleared, and dirty groups
    // outside the mask are kept for the consumer that reads them.
    StateGroup ConsumeDirty(StateGroup groups) noexcept;
    // Every dirty group, cleared.
    StateGroup ConsumeDirty() noexcept { return ConsumeDirty(kAllGroups); }

    // Drops the tracked slots of `groups` and marks them dirty. The host state
    // they described is no longer what the shadow says (a root signature change
    // loses its root arguments, a pipeline switch can reset state), so the next
    // write of the same value must be treated as a change.
    void Invalidate(StateGroup groups) noexcept;

    size_t tracked() const noexcept { return count_; }
    uint64_t writes() const noexcept { return writes_; }
    uint64_t changed() const noexcept { return changed_; }
    uint64_t deduplicated() const noexcept { return deduplicated_; }
    uint64_t overflows() const noexcept { return overflows_; }
    uint64_t invalidations() const noexcept { return invalidations_; }

private:
    struct Entry {
        StateGroup group = kGroupNone;
        uint32_t slot = 0;
        uint64_t value = 0;
    };

    Entry* Find(StateGroup group, uint32_t slot) noexcept;
    const Entry* Find(StateGroup group, uint32_t slot) const noexcept;

    Entry entries_[kCapacity];
    size_t count_ = 0;
    StateGroup dirty_ = kGroupNone;
    uint64_t writes_ = 0;
    uint64_t changed_ = 0;
    uint64_t deduplicated_ = 0;
    uint64_t overflows_ = 0;
    uint64_t invalidations_ = 0;
};

// ---------------------------------------------------------------------------
// 2. Surface compression and fast-clear states
// ---------------------------------------------------------------------------
//
// A surface is in one of three states:
//
//  * Uncompressed: its samples are the truth and no compression metadata is
//    live.
//  * Compressed: its samples are held under compression metadata. A
//    compression-aware writer (a render target) can keep writing, but a reader
//    that reads samples through a view or the copy engine must first have the
//    metadata resolved into the samples.
//  * FastCleared: the whole surface holds a clear value recorded once in
//    metadata, and no sample has been written since. A compression-aware writer
//    ends the fast clear at its first partial write; a reader must first expand
//    the clear value into the samples.
//
// A resolve is only ever needed on a transition out of Compressed or
// FastCleared into Uncompressed, and only the first consumer pays for it: the
// state the table leaves behind is Uncompressed, so the next read of the same
// surface emits nothing.

enum class SurfaceCompression : uint8_t {
    Uncompressed = 0,
    Compressed = 1,
    FastCleared = 2,
};
inline constexpr uint32_t kSurfaceCompressionCount = 3;
inline constexpr SurfaceCompression kUncompressed = SurfaceCompression::Uncompressed;
inline constexpr SurfaceCompression kCompressed = SurfaceCompression::Compressed;
inline constexpr SurfaceCompression kFastCleared = SurfaceCompression::FastCleared;

// How a consumer touches the surface. RenderTarget is the one compression-aware
// writer; every other consumer reads samples, and a compute write or a copy
// destination is a partial write over whatever samples the surface already
// holds, so it has to resolve before it writes.
enum class SurfaceConsumer : uint8_t {
    RenderTarget = 0,
    TextureSample = 1,
    ComputeRead = 2,
    ComputeWrite = 3,
    CpuReadback = 4,
    Scanout = 5,
    CopySrc = 6,
    CopyDst = 7,
};
inline constexpr uint32_t kSurfaceConsumerCount = 8;

// Whether a consumer reads samples out of the surface. A read-only consumer
// leaves the surface uncompressed and never reinstates compression.
inline constexpr bool IsReadOnlyConsumer(SurfaceConsumer consumer) noexcept {
    switch (consumer) {
        case SurfaceConsumer::TextureSample:
        case SurfaceConsumer::ComputeRead:
        case SurfaceConsumer::CpuReadback:
        case SurfaceConsumer::Scanout:
        case SurfaceConsumer::CopySrc:
            return true;
        case SurfaceConsumer::RenderTarget:
        case SurfaceConsumer::ComputeWrite:
        case SurfaceConsumer::CopyDst:
            return false;
    }
    return false;
}

enum class ResolveOp : uint8_t {
    // No transition is needed before the use.
    None = 0,
    // Resolve compression metadata into the samples; the surface is uncompressed
    // afterwards.
    Decompress = 1,
    // Expand a fast-clear value into the samples; the surface is uncompressed
    // afterwards.
    ExpandFastClear = 2,
    // A full-surface clear that installs fast-clear metadata and writes no
    // samples.
    ClearToFastClear = 3,
    // A full-surface clear that writes the samples directly; the surface is
    // uncompressed afterwards.
    ClearDirect = 4,
    // The bounded shadow has no record of the surface, so it cannot say what
    // the surface holds. A resolve is emitted on every use until a clear gives
    // the surface a known state; this is the conservative answer that never
    // claims stale metadata is current.
    ResolveUnknown = 5,
};

const char* ResolveOpName(ResolveOp op) noexcept;
const char* SurfaceCompressionName(SurfaceCompression state) noexcept;
const char* SurfaceConsumerName(SurfaceConsumer consumer) noexcept;

struct SurfaceUsePlan {
    ResolveOp op = ResolveOp::None;
    SurfaceCompression after = SurfaceCompression::Uncompressed;
    // The transition is a resolve the caller must record before the use.
    bool resolves() const noexcept {
        return op == ResolveOp::Decompress || op == ResolveOp::ExpandFastClear ||
               op == ResolveOp::ResolveUnknown;
    }
};

// The transition a use of a surface needs, from the compression state the
// surface is in and the consumer about to touch it. Pure and total over the
// three states and eight consumers; the table behind it is checked at compile
// time.
SurfaceUsePlan PlanSurfaceUse(SurfaceCompression state, SurfaceConsumer consumer) noexcept;

struct SurfaceClearPlan {
    ResolveOp op = ResolveOp::None;
    SurfaceCompression after = SurfaceCompression::Uncompressed;
    // A full clear with the same clear value on an already fast-cleared surface
    // that supports the fast-clear path. The surface already holds it, so the
    // clear can be skipped. A surface without fast-clear support is never
    // suppressed: its clear writes the samples directly.
    bool redundant = false;
};

// The transition a clear needs.
//
// `full_surface` is false for a clear of a set of rectangles, which is a partial
// render-target write and never installs fast-clear metadata.
// `fast_clear_supported` says whether the surface may use the fast-clear path at
// all. `same_clear_tag` says the clear value is the one the surface is already
// fast-cleared to; the caller only knows that for a surface the tracker holds.
// A matching full clear is suppressed as redundant only when
// `fast_clear_supported` is true. Without fast-clear support the full clear
// writes the samples directly and the surface is uncompressed afterwards.
SurfaceClearPlan PlanSurfaceClear(SurfaceCompression state, bool full_surface,
                                  bool fast_clear_supported, bool same_clear_tag) noexcept;

// The compression state of one surface across the uses and clears of a command
// list. It applies the transition table and updates the state, so a use that
// finds the surface already in the state it needs emits nothing.
class SurfaceResolveTracker {
public:
    void Reset() noexcept;

    SurfaceClearPlan OnClear(uint32_t clear_tag, bool full_surface,
                             bool fast_clear_supported) noexcept;
    ResolveOp OnUse(SurfaceConsumer consumer) noexcept;

    SurfaceCompression state() const noexcept { return state_; }
    uint32_t clear_tag() const noexcept { return clear_tag_; }
    bool has_clear_tag() const noexcept { return has_clear_tag_; }

    uint32_t resolves() const noexcept { return resolves_; }
    uint32_t fast_clears() const noexcept { return fast_clears_; }
    uint32_t direct_clears() const noexcept { return direct_clears_; }
    uint32_t redundant_clears() const noexcept { return redundant_clears_; }

private:
    SurfaceCompression state_ = kUncompressed;
    uint32_t clear_tag_ = 0;
    bool has_clear_tag_ = false;
    uint32_t resolves_ = 0;
    uint32_t fast_clears_ = 0;
    uint32_t direct_clears_ = 0;
    uint32_t redundant_clears_ = 0;
};

// The resolve state of several surfaces of one command list, keyed the same way
// as the barrier layer's keys so that a depth texture and the colour copy made
// from it are tracked apart. Bounded and inline: the table holds `kCapacity`
// surfaces and no operation allocates.
//
// A surface the table has never seen starts uncompressed, which is the state a
// fresh resource is in before any clear or write. A surface the table has no
// room for is not guessed at: every use of it is answered with ResolveUnknown.
// Once a valid surface could not be tracked because the table was full, the
// shadow accepts no new surfaces until Reset, so a slot freed by Release never
// turns a previously overflowed surface into a fresh uncompressed one.
class SurfaceResolveShadow {
public:
    static constexpr size_t kCapacity = 32;

    void Reset() noexcept;

    // A use of `surface` by `consumer`. The returned op is the resolve that must
    // be recorded before the use, or None.
    ResolveOp OnUse(const barriers::BarrierKey& surface, SurfaceConsumer consumer) noexcept;

    // A clear of `surface`. See PlanSurfaceClear for the flags.
    SurfaceClearPlan OnClear(const barriers::BarrierKey& surface, uint32_t clear_tag,
                             bool full_surface, bool fast_clear_supported) noexcept;

    // The state of a tracked surface. Returns false and leaves `out` untouched
    // when the surface is not in the table.
    bool StateOf(const barriers::BarrierKey& surface, SurfaceCompression* out) const noexcept;

    // Forgets `surface`. The caller uses this when the resource behind the key
    // is released: a new resource at the same address starts uncompressed, so
    // the old state and clear tag must not survive the reuse. After an overflow
    // the freed slot is not reused for new surfaces until Reset.
    void Release(const barriers::BarrierKey& surface) noexcept;

    size_t tracked() const noexcept { return count_; }
    // True once a valid surface could not be tracked because the table was
    // full. No new surface is inserted until Reset.
    bool overflowed() const noexcept { return overflowed_; }
    uint64_t untracked_uses() const noexcept { return untracked_uses_; }
    uint64_t untracked_clears() const noexcept { return untracked_clears_; }
    uint64_t resolves() const noexcept { return resolves_; }
    uint64_t releases() const noexcept { return releases_; }

private:
    struct Entry {
        barriers::BarrierKey key;
        SurfaceResolveTracker tracker;
    };

    Entry* Find(const barriers::BarrierKey& surface) noexcept;
    const Entry* Find(const barriers::BarrierKey& surface) const noexcept;

    Entry entries_[kCapacity];
    size_t count_ = 0;
    bool overflowed_ = false;
    uint64_t untracked_uses_ = 0;
    uint64_t untracked_clears_ = 0;
    uint64_t resolves_ = 0;
    uint64_t releases_ = 0;
};

}  // namespace blackwall::gpu::state
