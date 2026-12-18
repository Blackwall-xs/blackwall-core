// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #682 - `PlacedShadowSlabAllocator`: a device-free slab sub-allocator
// for small shadow allocations.

#include "blackwall/gpu/placed_shadow_slab_allocator.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace blackwall::gpu {

PlacedShadowSlabAllocator::PlacedShadowSlabAllocator(
    std::size_t slab_bytes, std::size_t alignment)
    : slab_bytes_(slab_bytes), alignment_(alignment) {
    // A slab of zero bytes or one not a power of two cannot be carved, and an
    // alignment that is not a power of two cannot be honoured. Both are
    // programming errors, reported closed rather than silently misallocating.
    // (The constructor cannot return a Status, so it normalises to a usable
    // state: a zero slab becomes the default slab, and a bad alignment becomes
    // the default alignment.)
    if (slab_bytes_ == 0 || !IsPowerOfTwo(slab_bytes_)) {
        slab_bytes_ = kDefaultShadowSlabBytes;
    }
    // Enforce Finding 4: a slab must be at least the small-shadow threshold so
    // no sub-allocation ever exceeds a slab, and at least the alignment so the
    // alignment mask fits.
    if (slab_bytes_ < kSmallShadowThresholdBytes) {
        slab_bytes_ = kSmallShadowThresholdBytes;
    }
    if (slab_bytes_ < alignment_ || !IsPowerOfTwo(alignment_)) {
        alignment_ = kDefaultShadowAlignment;
    }
}

std::int64_t PlacedShadowSlabAllocator::NewSlab() {
    Slab slab;
    slab.slab_id = next_slab_id_++;
    slab.size_bytes = slab_bytes_;
    slab.free_blocks.push_back(Slab::FreeBlock{0, slab_bytes_});
    slabs_.push_back(std::move(slab));
    return slabs_.back().slab_id;
}

std::optional<PlacedShadowSlabAllocator::Fit>
PlacedShadowSlabAllocator::FindFit(std::size_t aligned_size,
                                   std::size_t alignment) {
    for (std::size_t i = 0; i < slabs_.size(); ++i) {
        const Slab& slab = slabs_[i];
        for (std::size_t j = 0; j < slab.free_blocks.size(); ++j) {
            const Slab::FreeBlock& block = slab.free_blocks[j];
            const std::size_t aligned_offset = AlignUp(block.offset, alignment);
            if (aligned_offset < block.offset) {
                // AlignUp overflowed: this block cannot serve the alignment.
                continue;
            }
            const std::size_t end = aligned_offset + aligned_size;
            if (end < aligned_offset) {
                // Overflow: cannot fit.
                continue;
            }
            if (end <= block.offset + block.size) {
                return Fit{i, j};
            }
        }
    }
    return std::nullopt;
}

void PlacedShadowSlabAllocator::Coalesce(Slab& slab) noexcept {
    if (slab.free_blocks.empty()) {
        return;
    }
    std::size_t write = 0;
    for (std::size_t read = 1; read < slab.free_blocks.size(); ++read) {
        Slab::FreeBlock& cur = slab.free_blocks[write];
        const Slab::FreeBlock& nxt = slab.free_blocks[read];
        if (cur.offset + cur.size == nxt.offset) {
            cur.size += nxt.size;
        } else {
            ++write;
            slab.free_blocks[write] = nxt;
        }
    }
    slab.free_blocks.resize(write + 1);
}

Status PlacedShadowSlabAllocator::Allocate(std::size_t size_bytes,
                                           std::size_t alignment,
                                           SlabAllocation* out) {
    if (out == nullptr) {
        return Status::Error(StatusCode::InvalidArgument,
                             "Allocate: out parameter is null");
    }
    *out = SlabAllocation{};

    if (size_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "Allocate: size_bytes is zero");
    }
    if (alignment == 0 || !IsPowerOfTwo(alignment)) {
        return Status::Error(StatusCode::InvalidArgument,
                             "Allocate: alignment is not a power of two");
    }

    // Overflow guard: the aligned size must not wrap around size_t.
    const std::size_t aligned_size = AlignUp(size_bytes, alignment);
    if (aligned_size < size_bytes) {
        return Status::Error(StatusCode::InvalidArgument,
                             "Allocate: size_bytes overflows alignment");
    }

    // Anything larger than the small-shadow threshold is a standalone commit.
    if (aligned_size > kSmallShadowThresholdBytes) {
        out->kind = AllocationKind::StandaloneCommit;
        out->slab_id = kNullSlabId;
        out->offset = 0;
        out->size_bytes = aligned_size;
        out->alignment = alignment;
        ++standalone_count_;
        live_standalone_bytes_ += aligned_size;
        ++fallback_count_;
        return Status::Ok();
    }

    // Finding 4: an allocation that cannot fit in a slab cannot be slab-served.
    if (aligned_size > slab_bytes_) {
        out->kind = AllocationKind::StandaloneCommit;
        out->slab_id = kNullSlabId;
        out->offset = 0;
        out->size_bytes = aligned_size;
        out->alignment = alignment;
        ++standalone_count_;
        live_standalone_bytes_ += aligned_size;
        ++fallback_count_;
        return Status::Ok();
    }

    // First-fit over the existing slabs' free blocks, splitting the head-prefix
    // and tail free blocks around the aligned allocation.
    if (const std::optional<Fit> fit = FindFit(aligned_size, alignment);
        fit.has_value()) {
        Slab& slab = slabs_[fit->slab_index];
        Slab::FreeBlock& block = slab.free_blocks[fit->free_block_index];
        const std::size_t aligned_offset = AlignUp(block.offset, alignment);
        out->kind = AllocationKind::SlabAllocation;
        out->slab_id = slab.slab_id;
        out->offset = aligned_offset;
        out->size_bytes = aligned_size;
        out->alignment = alignment;

        // Split the head prefix (bytes before the aligned offset) stays free.
        const std::size_t head = aligned_offset - block.offset;
        // Tail starts after the allocation.
        const std::size_t tail_start = aligned_offset + aligned_size;
        const std::size_t tail_size =
            (block.offset + block.size) - tail_start;

        slab.free_blocks.erase(slab.free_blocks.begin() +
                               fit->free_block_index);
        if (tail_size != 0) {
            slab.free_blocks.insert(slab.free_blocks.begin() +
                                    fit->free_block_index,
                                    Slab::FreeBlock{tail_start, tail_size});
        }
        if (head != 0) {
            slab.free_blocks.insert(slab.free_blocks.begin() +
                                    fit->free_block_index,
                                    Slab::FreeBlock{block.offset, head});
        }
        Coalesce(slab);

        live_allocations_.push_back(LiveAllocation{slab.slab_id,
                                                   aligned_offset,
                                                   aligned_size});
        live_slab_bytes_ += aligned_size;
        return Status::Ok();
    }

    // No existing slab has space. Create a new one while the retention cap
    // allows it; otherwise fall back to a standalone commit.
    const std::size_t kept_slab_bytes = slabs_.size() * slab_bytes_;
    const std::size_t cap = RetainedSlabCapBytes(live_slab_bytes_);
    if (kept_slab_bytes + slab_bytes_ <= cap) {
        const std::int64_t new_id = NewSlab();
        Slab& slab = slabs_.back();
        Slab::FreeBlock& block = slab.free_blocks.front();
        out->kind = AllocationKind::SlabAllocation;
        out->slab_id = new_id;
        out->offset = block.offset;  // block starts at 0; aligned below
        out->size_bytes = aligned_size;
        out->alignment = alignment;
        const std::size_t aligned_offset = AlignUp(block.offset, alignment);
        out->offset = aligned_offset;
        block.offset = aligned_offset + aligned_size;
        block.size = slab_bytes_ - block.offset;
        if (block.size == 0) {
            slab.free_blocks.clear();
        }
        live_allocations_.push_back(LiveAllocation{new_id,
                                                   aligned_offset,
                                                   aligned_size});
        live_slab_bytes_ += aligned_size;
        return Status::Ok();
    }

    out->kind = AllocationKind::StandaloneCommit;
    out->slab_id = kNullSlabId;
    out->offset = 0;
    out->size_bytes = aligned_size;
    out->alignment = alignment;
    ++standalone_count_;
    live_standalone_bytes_ += aligned_size;
    ++fallback_count_;
    return Status::Ok();
}

Status PlacedShadowSlabAllocator::Free(const SlabAllocation& alloc) {
    if (alloc.kind == AllocationKind::StandaloneCommit) {
        if (alloc.size_bytes == 0) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "Free: standalone allocation has zero size");
        }
        if (live_standalone_bytes_ < alloc.size_bytes ||
            standalone_count_ == 0) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "Free: standalone allocation not tracked");
        }
        live_standalone_bytes_ -= alloc.size_bytes;
        --standalone_count_;
        return Status::Ok();
    }

    // Finding 3 + Finding 5: slab allocations validate the exact live
    // (slab_id, offset, size_bytes) against the live-allocation table BEFORE
    // mutating free lists or live_slab_bytes_. Look up the slab by stable
    // slab_id, never by table index (RetireUnusedSlabs compacts the table).
    const std::optional<std::size_t> slab_index = FindSlabIndex(alloc.slab_id);
    if (!slab_index.has_value()) {
        return Status::Error(StatusCode::InvalidArgument,
                             "Free: unknown slab_id");
    }
    Slab& slab = slabs_[*slab_index];

    // The allocation must be recorded as live: exact (slab_id, offset, size).
    auto live_it = std::find_if(live_allocations_.begin(),
                                live_allocations_.end(),
                                [&](const LiveAllocation& live) {
                                    return live.slab_id == alloc.slab_id &&
                                           live.offset == alloc.offset &&
                                           live.size_bytes == alloc.size_bytes;
                                });
    if (live_it == live_allocations_.end()) {
        return Status::Error(StatusCode::InvalidArgument,
                             "Free: no live allocation matches "
                             "(slab_id, offset, size_bytes)");
    }

    // Range sanity against the slab.
    if (alloc.offset > slab.size_bytes ||
        slab.size_bytes - alloc.offset < alloc.size_bytes) {
        return Status::Error(StatusCode::InvalidArgument,
                             "Free: allocation range outside the slab");
    }

    // Remove the live record before mutating free lists (atomicity of the
    // free: if anything below threw we'd have already removed, but nothing
    // below throws).
    live_allocations_.erase(live_it);

    // Return the block and coalesce adjacent free blocks.
    Slab::FreeBlock freed{alloc.offset, alloc.size_bytes};
    slab.free_blocks.push_back(freed);
    std::sort(slab.free_blocks.begin(), slab.free_blocks.end(),
              [](const Slab::FreeBlock& a, const Slab::FreeBlock& b) {
                  return a.offset < b.offset;
              });
    Coalesce(slab);

    if (live_slab_bytes_ < alloc.size_bytes) {
        return Status::Error(StatusCode::InvalidArgument,
                             "Free: live slab bytes underflow");
    }
    live_slab_bytes_ -= alloc.size_bytes;
    return Status::Ok();
}

std::size_t PlacedShadowSlabAllocator::RetireUnusedSlabs() {
    std::size_t retired = 0;
    std::size_t write = 0;
    for (std::size_t read = 0; read < slabs_.size(); ++read) {
        const Slab& slab = slabs_[read];
        bool completely_empty = false;
        if (slab.free_blocks.size() == 1 &&
            slab.free_blocks.front().offset == 0 &&
            slab.free_blocks.front().size == slab.size_bytes) {
            completely_empty = true;
        }
        if (completely_empty) {
            ++retired;
            continue;
        }
        slabs_[write] = std::move(slabs_[read]);
        ++write;
    }
    slabs_.resize(write);
    return retired;
}

std::optional<std::size_t>
PlacedShadowSlabAllocator::FindSlabIndex(std::int64_t slab_id) const {
    if (slab_id == kNullSlabId) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < slabs_.size(); ++i) {
        if (slabs_[i].slab_id == slab_id) {
            return i;
        }
    }
    return std::nullopt;
}

SlabAllocatorStats PlacedShadowSlabAllocator::Stats() const noexcept {
    SlabAllocatorStats stats;
    stats.slab_count = slabs_.size();
    stats.kept_slab_bytes = slabs_.size() * slab_bytes_;
    stats.live_slab_bytes = live_slab_bytes_;
    stats.standalone_count = standalone_count_;
    stats.live_standalone_bytes = live_standalone_bytes_;
    stats.fallback_count = fallback_count_;
    return stats;
}

}  // namespace blackwall::gpu
