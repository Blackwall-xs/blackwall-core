// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/gpu_state_shadow.h"

#include <cstddef>

namespace blackwall::gpu::state {

// ---------------------------------------------------------------------------
// 1. Dirty state groups
// ---------------------------------------------------------------------------

const char* StateWriteVerdictName(StateWriteVerdict verdict) noexcept {
    switch (verdict) {
        case StateWriteVerdict::Changed: return "changed";
        case StateWriteVerdict::Unchanged: return "unchanged";
        case StateWriteVerdict::Overflow: return "overflow";
        case StateWriteVerdict::NoGroup: return "no-group";
    }
    return "unknown";
}

GpuStateShadow::Entry* GpuStateShadow::Find(StateGroup group, uint32_t slot) noexcept {
    for (size_t i = 0; i < count_; ++i) {
        if (entries_[i].group == group && entries_[i].slot == slot) return &entries_[i];
    }
    return nullptr;
}

const GpuStateShadow::Entry* GpuStateShadow::Find(StateGroup group,
                                                  uint32_t slot) const noexcept {
    for (size_t i = 0; i < count_; ++i) {
        if (entries_[i].group == group && entries_[i].slot == slot) return &entries_[i];
    }
    return nullptr;
}

void GpuStateShadow::Reset() noexcept {
    for (size_t i = 0; i < count_; ++i) entries_[i] = Entry{};
    count_ = 0;
    dirty_ = kGroupNone;
    writes_ = 0;
    changed_ = 0;
    deduplicated_ = 0;
    overflows_ = 0;
    invalidations_ = 0;
}

StateWriteVerdict GpuStateShadow::Write(StateGroup group, uint32_t slot,
                                        uint64_t value) noexcept {
    if (group == kGroupNone) {
        // A write that names no group has no host state to be about. It is not
        // counted as a deduplication either, because nothing was compared.
        return StateWriteVerdict::NoGroup;
    }
    writes_ += 1;

    if (Entry* entry = Find(group, slot)) {
        if (entry->value == value) {
            // The host already holds this value. The group is not marked dirty,
            // whether or not an earlier write in this batch marked it: a dirty
            // group from a different value stays dirty, and a clean group stays
            // clean across the draw the previous batch flushed.
            deduplicated_ += 1;
            return StateWriteVerdict::Unchanged;
        }
        entry->value = value;
        dirty_ |= group;
        changed_ += 1;
        return StateWriteVerdict::Changed;
    }

    if (count_ == kCapacity) {
        // The table is full. The old value is unknown, so the write cannot be
        // deduplicated: mark the group dirty and say so. An already tracked
        // slot was found above and still deduplicates while the table is full.
        dirty_ |= group;
        overflows_ += 1;
        return StateWriteVerdict::Overflow;
    }

    entries_[count_] = Entry{group, slot, value};
    count_ += 1;
    dirty_ |= group;
    changed_ += 1;
    return StateWriteVerdict::Changed;
}

bool GpuStateShadow::Lookup(StateGroup group, uint32_t slot, uint64_t* out) const noexcept {
    const Entry* entry = Find(group, slot);
    if (entry == nullptr) return false;
    if (out != nullptr) *out = entry->value;
    return true;
}

StateGroup GpuStateShadow::ConsumeDirty(StateGroup groups) noexcept {
    const StateGroup hit = dirty_ & groups;
    dirty_ = dirty_ & ~groups;
    return hit;
}

void GpuStateShadow::Invalidate(StateGroup groups) noexcept {
    if (groups == kGroupNone) return;
    size_t kept = 0;
    for (size_t i = 0; i < count_; ++i) {
        if ((entries_[i].group & groups) != kGroupNone) continue;
        entries_[kept++] = entries_[i];
    }
    for (size_t i = kept; i < count_; ++i) entries_[i] = Entry{};
    count_ = kept;
    dirty_ |= groups;
    invalidations_ += 1;
}

// ---------------------------------------------------------------------------
// 2. Surface compression and fast-clear states
// ---------------------------------------------------------------------------

const char* ResolveOpName(ResolveOp op) noexcept {
    switch (op) {
        case ResolveOp::None: return "none";
        case ResolveOp::Decompress: return "decompress";
        case ResolveOp::ExpandFastClear: return "expand-fast-clear";
        case ResolveOp::ClearToFastClear: return "clear-to-fast-clear";
        case ResolveOp::ClearDirect: return "clear-direct";
        case ResolveOp::ResolveUnknown: return "resolve-unknown";
    }
    return "unknown";
}

const char* SurfaceCompressionName(SurfaceCompression state) noexcept {
    switch (state) {
        case SurfaceCompression::Uncompressed: return "uncompressed";
        case SurfaceCompression::Compressed: return "compressed";
        case SurfaceCompression::FastCleared: return "fast-cleared";
    }
    return "unknown";
}

const char* SurfaceConsumerName(SurfaceConsumer consumer) noexcept {
    switch (consumer) {
        case SurfaceConsumer::RenderTarget: return "render-target";
        case SurfaceConsumer::TextureSample: return "texture-sample";
        case SurfaceConsumer::ComputeRead: return "compute-read";
        case SurfaceConsumer::ComputeWrite: return "compute-write";
        case SurfaceConsumer::CpuReadback: return "cpu-readback";
        case SurfaceConsumer::Scanout: return "scanout";
        case SurfaceConsumer::CopySrc: return "copy-src";
        case SurfaceConsumer::CopyDst: return "copy-dst";
    }
    return "unknown";
}

namespace {

constexpr size_t StateIndex(SurfaceCompression state) noexcept {
    return static_cast<size_t>(state);
}

constexpr size_t ConsumerIndex(SurfaceConsumer consumer) noexcept {
    return static_cast<size_t>(consumer);
}

// The transition table. The rows are the compression state the surface is in,
// the columns the consumer about to touch it.
//
//  * Uncompressed is the identity: no state, no consumer needs a transition.
//  * Compressed keeps a render target on the compression-aware write path and
//    resolves the samples for every other consumer, which leaves the surface
//    uncompressed.
//  * FastCleared expands the clear value for every sample reader, and a render
//    target write ends the fast clear at its first partial write without a
//    resolve: the surface becomes compressed, not uncompressed, because the
//    render-target write path understands compression metadata but the write no
//    longer covers the whole surface.
//
// The table is exhaustive over every state and consumer, and `UseTableIsSound`
// checks it at compile time so a missing or inconsistent cell cannot build.
constexpr SurfaceUsePlan kUseTable[kSurfaceCompressionCount][kSurfaceConsumerCount] = {
    // Uncompressed: every consumer is a no-op.
    {
        SurfaceUsePlan{ResolveOp::None, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::None, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::None, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::None, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::None, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::None, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::None, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::None, SurfaceCompression::Uncompressed},
    },
    // Compressed.
    {
        SurfaceUsePlan{ResolveOp::None, SurfaceCompression::Compressed},
        SurfaceUsePlan{ResolveOp::Decompress, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::Decompress, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::Decompress, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::Decompress, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::Decompress, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::Decompress, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::Decompress, SurfaceCompression::Uncompressed},
    },
    // FastCleared.
    {
        SurfaceUsePlan{ResolveOp::None, SurfaceCompression::Compressed},
        SurfaceUsePlan{ResolveOp::ExpandFastClear, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::ExpandFastClear, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::ExpandFastClear, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::ExpandFastClear, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::ExpandFastClear, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::ExpandFastClear, SurfaceCompression::Uncompressed},
        SurfaceUsePlan{ResolveOp::ExpandFastClear, SurfaceCompression::Uncompressed},
    },
};

constexpr bool IsResolveOp(ResolveOp op) noexcept {
    return op == ResolveOp::Decompress || op == ResolveOp::ExpandFastClear ||
           op == ResolveOp::ResolveUnknown;
}

constexpr bool UseTableIsSound() noexcept {
    for (size_t s = 0; s < kSurfaceCompressionCount; ++s) {
        for (size_t c = 0; c < kSurfaceConsumerCount; ++c) {
            const SurfaceUsePlan plan = kUseTable[s][c];
            const auto state = static_cast<SurfaceCompression>(s);
            const auto consumer = static_cast<SurfaceConsumer>(c);

            // An uncompressed surface never needs a transition and stays
            // uncompressed.
            if (state == SurfaceCompression::Uncompressed &&
                (plan.op != ResolveOp::None ||
                 plan.after != SurfaceCompression::Uncompressed)) {
                return false;
            }
            // A transition exists only out of a compressed or fast-cleared state
            // and always lands uncompressed.
            if (IsResolveOp(plan.op) &&
                (state == SurfaceCompression::Uncompressed ||
                 plan.after != SurfaceCompression::Uncompressed)) {
                return false;
            }
            // The op names the metadata it resolves: a compressed surface is
            // decompressed, a fast-cleared one is expanded.
            if (state == SurfaceCompression::Compressed && IsResolveOp(plan.op) &&
                plan.op != ResolveOp::Decompress) {
                return false;
            }
            if (state == SurfaceCompression::FastCleared && IsResolveOp(plan.op) &&
                plan.op != ResolveOp::ExpandFastClear) {
                return false;
            }
            // A compressed or fast-cleared surface has a transition whenever the
            // op is not a resolve.
            if (state != SurfaceCompression::Uncompressed && !IsResolveOp(plan.op) &&
                plan.op != ResolveOp::None) {
                return false;
            }
            if (consumer == SurfaceConsumer::RenderTarget) {
                // A render-target write is compression-aware: never a resolve,
                // compressed stays compressed, and a fast clear ends compressed.
                if (plan.op != ResolveOp::None) return false;
                const SurfaceCompression expected =
                    state == SurfaceCompression::FastCleared ? SurfaceCompression::Compressed
                                                             : state;
                if (plan.after != expected) return false;
            } else {
                // Every other consumer reads samples and leaves the surface
                // uncompressed.
                if (plan.after != SurfaceCompression::Uncompressed) return false;
                if (state == SurfaceCompression::Compressed &&
                    plan.op != ResolveOp::Decompress) {
                    return false;
                }
                if (state == SurfaceCompression::FastCleared &&
                    plan.op != ResolveOp::ExpandFastClear) {
                    return false;
                }
            }
        }
    }
    return true;
}

static_assert(sizeof(kUseTable) / sizeof(kUseTable[0]) == kSurfaceCompressionCount,
              "the resolve table must have one row per compression state");
static_assert(sizeof(kUseTable[0]) / sizeof(kUseTable[0][0]) == kSurfaceConsumerCount,
              "the resolve table must have one column per consumer");
static_assert(UseTableIsSound(),
              "the fast-clear/compression resolve table must be sound in every cell");

}  // namespace

SurfaceUsePlan PlanSurfaceUse(SurfaceCompression state, SurfaceConsumer consumer) noexcept {
    const size_t s = StateIndex(state);
    const size_t c = ConsumerIndex(consumer);
    if (s >= kSurfaceCompressionCount || c >= kSurfaceConsumerCount) {
        // A state or consumer outside the table cannot be answered from it. The
        // conservative answer resolves rather than claiming the surface is
        // current.
        return SurfaceUsePlan{ResolveOp::ResolveUnknown, SurfaceCompression::Uncompressed};
    }
    return kUseTable[s][c];
}

SurfaceClearPlan PlanSurfaceClear(SurfaceCompression state, bool full_surface,
                                  bool fast_clear_supported, bool same_clear_tag) noexcept {
    if (full_surface && fast_clear_supported && state == SurfaceCompression::FastCleared &&
        same_clear_tag) {
        // The surface already holds this clear value through its metadata and
        // the fast-clear path is supported. The clear writes nothing new, so it
        // is suppressed. Without fast-clear support the clear is not suppressed:
        // the caller cannot keep the surface fast-cleared and must write the
        // samples directly.
        return SurfaceClearPlan{ResolveOp::None, SurfaceCompression::FastCleared, true};
    }
    if (full_surface && fast_clear_supported) {
        // A full clear writes every sample, so it needs no resolve of whatever
        // the surface held: it installs new fast-clear metadata over it.
        return SurfaceClearPlan{ResolveOp::ClearToFastClear, SurfaceCompression::FastCleared,
                                false};
    }
    if (full_surface) {
        // No fast-clear path: the clear writes the samples directly and no
        // compression metadata survives a full-surface overwrite.
        return SurfaceClearPlan{ResolveOp::ClearDirect, SurfaceCompression::Uncompressed, false};
    }
    // A rect clear is a partial render-target write. It needs no resolve, and it
    // ends a fast clear the same way a render-target use does: the surface stays
    // compressed, or becomes compressed when it was fast-cleared.
    if (state == SurfaceCompression::FastCleared) {
        return SurfaceClearPlan{ResolveOp::None, SurfaceCompression::Compressed, false};
    }
    return SurfaceClearPlan{ResolveOp::None, state, false};
}

// ---------------------------------------------------------------------------
// 3. Per-surface tracking
// ---------------------------------------------------------------------------

void SurfaceResolveTracker::Reset() noexcept {
    state_ = kUncompressed;
    clear_tag_ = 0;
    has_clear_tag_ = false;
    resolves_ = 0;
    fast_clears_ = 0;
    direct_clears_ = 0;
    redundant_clears_ = 0;
}

SurfaceClearPlan SurfaceResolveTracker::OnClear(uint32_t clear_tag, bool full_surface,
                                               bool fast_clear_supported) noexcept {
    const bool same_tag = has_clear_tag_ && clear_tag_ == clear_tag;
    const SurfaceClearPlan plan =
        PlanSurfaceClear(state_, full_surface, fast_clear_supported, same_tag);

    if (plan.redundant) {
        redundant_clears_ += 1;
    } else if (plan.op == ResolveOp::ClearToFastClear) {
        fast_clears_ += 1;
    } else if (plan.op == ResolveOp::ClearDirect) {
        direct_clears_ += 1;
    }

    state_ = plan.after;
    if (state_ == SurfaceCompression::FastCleared && !plan.redundant) {
        clear_tag_ = clear_tag;
        has_clear_tag_ = true;
    } else if (state_ != SurfaceCompression::FastCleared) {
        // The clear tag describes fast-clear metadata. No metadata is live in
        // any other state, so keeping the tag would let a later clear with the
        // same value look redundant when the surface no longer holds it.
        has_clear_tag_ = false;
        clear_tag_ = 0;
    }
    return plan;
}

ResolveOp SurfaceResolveTracker::OnUse(SurfaceConsumer consumer) noexcept {
    const SurfaceUsePlan plan = PlanSurfaceUse(state_, consumer);
    if (plan.resolves()) resolves_ += 1;
    state_ = plan.after;
    if (state_ != SurfaceCompression::FastCleared) {
        // Any use that leaves the fast-cleared state ends the metadata it lived
        // in, so the tag must not survive to a later clear.
        has_clear_tag_ = false;
        clear_tag_ = 0;
    }
    return plan.op;
}

SurfaceResolveShadow::Entry* SurfaceResolveShadow::Find(
    const barriers::BarrierKey& surface) noexcept {
    for (size_t i = 0; i < count_; ++i) {
        if (entries_[i].key == surface) return &entries_[i];
    }
    return nullptr;
}

const SurfaceResolveShadow::Entry* SurfaceResolveShadow::Find(
    const barriers::BarrierKey& surface) const noexcept {
    for (size_t i = 0; i < count_; ++i) {
        if (entries_[i].key == surface) return &entries_[i];
    }
    return nullptr;
}

void SurfaceResolveShadow::Reset() noexcept {
    for (size_t i = 0; i < count_; ++i) entries_[i] = Entry{};
    count_ = 0;
    overflowed_ = false;
    untracked_uses_ = 0;
    untracked_clears_ = 0;
    resolves_ = 0;
    releases_ = 0;
}

ResolveOp SurfaceResolveShadow::OnUse(const barriers::BarrierKey& surface,
                                      SurfaceConsumer consumer) noexcept {
    Entry* entry = surface.valid() ? Find(surface) : nullptr;
    if (entry == nullptr) {
        if (!surface.valid() || overflowed_ || count_ == kCapacity) {
            // Nothing can be remembered about this surface. Resolving every use
            // is the answer that cannot be wrong: it never claims metadata that
            // may be stale is already current. A valid surface that finds the
            // table full makes the limit sticky, so a later Release cannot
            // promote a previously overflowed surface to a fresh tracker.
            if (surface.valid()) overflowed_ = true;
            untracked_uses_ += 1;
            return ResolveOp::ResolveUnknown;
        }
        entries_[count_] = Entry{surface, SurfaceResolveTracker{}};
        entry = &entries_[count_];
        count_ += 1;
    }
    const ResolveOp op = entry->tracker.OnUse(consumer);
    if (op == ResolveOp::Decompress || op == ResolveOp::ExpandFastClear ||
        op == ResolveOp::ResolveUnknown) {
        resolves_ += 1;
    }
    return op;
}

SurfaceClearPlan SurfaceResolveShadow::OnClear(const barriers::BarrierKey& surface,
                                              uint32_t clear_tag, bool full_surface,
                                              bool fast_clear_supported) noexcept {
    Entry* entry = surface.valid() ? Find(surface) : nullptr;
    if (entry == nullptr) {
        if (!surface.valid() || overflowed_ || count_ == kCapacity) {
            if (surface.valid()) overflowed_ = true;
            untracked_clears_ += 1;
            // A clear of a surface the table cannot hold is answered with the
            // direct full clear, which leaves it in the known uncompressed state
            // the next clear or use can name. A partial clear changes nothing the
            // table can record, so it is answered with no transition.
            if (!full_surface) {
                return SurfaceClearPlan{ResolveOp::None, SurfaceCompression::Uncompressed,
                                        false};
            }
            return SurfaceClearPlan{ResolveOp::ClearDirect, SurfaceCompression::Uncompressed,
                                    false};
        }
        entries_[count_] = Entry{surface, SurfaceResolveTracker{}};
        entry = &entries_[count_];
        count_ += 1;
    }
    return entry->tracker.OnClear(clear_tag, full_surface, fast_clear_supported);
}

bool SurfaceResolveShadow::StateOf(const barriers::BarrierKey& surface,
                                   SurfaceCompression* out) const noexcept {
    const Entry* entry = Find(surface);
    if (entry == nullptr) return false;
    if (out != nullptr) *out = entry->tracker.state();
    return true;
}

void SurfaceResolveShadow::Release(const barriers::BarrierKey& surface) noexcept {
    for (size_t i = 0; i < count_; ++i) {
        if (entries_[i].key != surface) continue;
        for (size_t j = i + 1; j < count_; ++j) entries_[j - 1] = entries_[j];
        entries_[count_ - 1] = Entry{};
        count_ -= 1;
        releases_ += 1;
        return;
    }
}

}  // namespace blackwall::gpu::state
