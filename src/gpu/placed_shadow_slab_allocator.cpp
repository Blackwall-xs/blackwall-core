// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #682 - `PlacedShadowSlabAllocator`: a device-free slab sub-allocator
// for small shadow allocations.

#include "blackwall/gpu/placed_shadow_slab_allocator.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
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
    slab.slab_id = next_slab_id_;
    slab.size_bytes = slab_bytes_;
    slab.free_blocks.push_back(Slab::FreeBlock{0, slab_bytes_});
    slabs_.push_back(std::move(slab));
    // Only consume the id once the push succeeded, so a throw leaves the
    // id counter unchanged.
    ++next_slab_id_;
    return slabs_.back().slab_id;
}

Status PlacedShadowSlabAllocator::AllocateStandalone(
    std::size_t aligned_size, std::size_t alignment, SlabAllocation* out) {
    if (aligned_size > std::size_t(-1) - live_standalone_bytes_) {
        return Status::Error(StatusCode::OutOfMemory,
                             "Allocate: standalone byte accounting would "
                             "overflow");
    }
    const std::size_t token = next_standalone_token_;
    // Push the live record before touching any accounting: if the vector
    // grows and throws, no state has changed.
    live_standalones_.push_back(
        StandaloneRecord{token, aligned_size, alignment});
    next_standalone_token_ = token + 1;
    live_standalone_bytes_ += aligned_size;
    ++standalone_count_;
    ++fallback_count_;
    out->kind = AllocationKind::StandaloneCommit;
    out->slab_id = kNullSlabId;
    out->offset = 0;
    out->size_bytes = aligned_size;
    out->alignment = alignment;
    out->standalone_token = token;
    return Status::Ok();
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
        return AllocateStandalone(aligned_size, alignment, out);
    }

    // First-fit over the existing slabs' free blocks, splitting the head-prefix
    // and tail free blocks around the aligned allocation.
    if (const std::optional<Fit> fit = FindFit(aligned_size, alignment);
        fit.has_value()) {
        Slab& slab = slabs_[fit->slab_index];
        const std::size_t block_index = fit->free_block_index;
        // Capture the block fields before erase: the reference returned by the
        // vector is invalidated by erase and by the inserts that follow.
        const std::size_t block_offset = slab.free_blocks[block_index].offset;
        const std::size_t block_size = slab.free_blocks[block_index].size;
        const std::size_t aligned_offset = AlignUp(block_offset, alignment);
        const std::size_t head = aligned_offset - block_offset;
        const std::size_t tail_start = aligned_offset + aligned_size;
        const std::size_t tail_size =
            (block_offset + block_size) - tail_start;

        // Reserve both tables before any mutation, so the inserts and the live
        // record push cannot throw after the free list has changed.
        const std::size_t inserts =
            (tail_size != 0 ? 1u : 0u) + (head != 0 ? 1u : 0u);
        slab.free_blocks.reserve(slab.free_blocks.size() - 1 + inserts);
        live_allocations_.reserve(live_allocations_.size() + 1);

        slab.free_blocks.erase(slab.free_blocks.begin() + block_index);
        if (tail_size != 0) {
            slab.free_blocks.insert(slab.free_blocks.begin() + block_index,
                                    Slab::FreeBlock{tail_start, tail_size});
        }
        if (head != 0) {
            slab.free_blocks.insert(slab.free_blocks.begin() + block_index,
                                    Slab::FreeBlock{block_offset, head});
        }
        Coalesce(slab);

        live_allocations_.push_back(LiveAllocation{slab.slab_id,
                                                   aligned_offset,
                                                   aligned_size});
        live_slab_bytes_ += aligned_size;

        out->kind = AllocationKind::SlabAllocation;
        out->slab_id = slab.slab_id;
        out->offset = aligned_offset;
        out->size_bytes = aligned_size;
        out->alignment = alignment;
        return Status::Ok();
    }

    // No existing slab has space. Create a new one while the retention cap
    // allows it; otherwise fall back to a standalone commit. The cap check is
    // written without adding kept bytes to slab_bytes_ so it cannot overflow;
    // a kept-byte count that would overflow already exceeds any real cap.
    const std::size_t cap = RetainedSlabCapBytes(live_slab_bytes_);
    const bool kept_overflow = slabs_.size() > (std::size_t(-1) / slab_bytes_);
    const std::size_t kept_slab_bytes =
        kept_overflow ? std::size_t(-1) : slabs_.size() * slab_bytes_;
    if (!kept_overflow && kept_slab_bytes <= cap &&
        slab_bytes_ <= cap - kept_slab_bytes) {
        // Reserve the live record before NewSlab so the only remaining
        // allocation (the slab table push) happens before any state changes.
        live_allocations_.reserve(live_allocations_.size() + 1);
        const std::int64_t new_id = NewSlab();
        Slab& slab = slabs_.back();
        Slab::FreeBlock& block = slab.free_blocks.front();
        // A fresh slab starts at offset 0, which is aligned to every power of
        // two, so the first allocation is placed at 0 and the tail stays free.
        block.offset = aligned_size;
        block.size = slab_bytes_ - aligned_size;
        if (block.size == 0) {
            slab.free_blocks.clear();
        }
        live_allocations_.push_back(LiveAllocation{new_id, 0, aligned_size});
        live_slab_bytes_ += aligned_size;

        out->kind = AllocationKind::SlabAllocation;
        out->slab_id = new_id;
        out->offset = 0;
        out->size_bytes = aligned_size;
        out->alignment = alignment;
        return Status::Ok();
    }

    return AllocateStandalone(aligned_size, alignment, out);
}

Status PlacedShadowSlabAllocator::Free(const SlabAllocation& alloc) {
    if (alloc.kind == AllocationKind::StandaloneCommit) {
        if (alloc.size_bytes == 0) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "Free: standalone allocation has zero size");
        }
        if (alloc.slab_id != kNullSlabId || alloc.offset != 0) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "Free: standalone allocation has slab fields");
        }
        // Exact match against a live standalone record, so a double free of A
        // cannot consume B's record and a forged size is rejected before any
        // accounting moves.
        auto record_it = std::find_if(
            live_standalones_.begin(), live_standalones_.end(),
            [&](const StandaloneRecord& record) {
                return record.token == alloc.standalone_token &&
                       record.size_bytes == alloc.size_bytes &&
                       record.alignment == alloc.alignment;
            });
        if (record_it == live_standalones_.end()) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "Free: no live standalone allocation matches "
                                 "(standalone_token, size_bytes, alignment)");
        }
        const std::size_t size_bytes = record_it->size_bytes;
        if (live_standalone_bytes_ < size_bytes || standalone_count_ == 0) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "Free: standalone accounting underflow");
        }
        live_standalones_.erase(record_it);
        live_standalone_bytes_ -= size_bytes;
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

    // The accounting guard runs before any mutation; once the live record
    // matched it is an internal invariant check, not a reachable error path.
    if (live_slab_bytes_ < alloc.size_bytes) {
        return Status::Error(StatusCode::InvalidArgument,
                             "Free: live slab bytes underflow");
    }

    // Reserve the free-list slot before mutating the live table or the free
    // list, so a throw leaves the slab and the live table as they were.
    slab.free_blocks.reserve(slab.free_blocks.size() + 1);

    // Remove the live record, then return the block and coalesce adjacent free
    // blocks. Neither step can throw now.
    live_allocations_.erase(live_it);

    Slab::FreeBlock freed{alloc.offset, alloc.size_bytes};
    slab.free_blocks.push_back(freed);
    std::sort(slab.free_blocks.begin(), slab.free_blocks.end(),
              [](const Slab::FreeBlock& a, const Slab::FreeBlock& b) {
                  return a.offset < b.offset;
              });
    Coalesce(slab);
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
        // Never self-move-assign: on the first kept slab write == read, and a
        // self-move of the free_blocks vector can empty it.
        if (write != read) {
            slabs_[write] = std::move(slabs_[read]);
        }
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

bool PlacedShadowSlabAllocator::HasSlab(std::int64_t slab_id) const {
    return FindSlabIndex(slab_id).has_value();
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

// ---------------------------------------------------------------------------
// Issue #999: 1536-byte aligned small-buffer GPU_UPLOAD sub-allocator
// ---------------------------------------------------------------------------

GpuUploadSuballocator::GpuUploadSuballocator(uint64_t slab_bytes, uint64_t alignment)
    : slab_bytes_(slab_bytes), alignment_(alignment) {
    if (alignment_ == 0) {
        alignment_ = kGpuUploadSuballocAlignment;
    }
    // A slab has to hold at least two small buffers and at least one aligned
    // block, or the allocator could not carve or reuse a freed block. A slab
    // that cannot is normalised to the 4 MiB default.
    const uint64_t minimum_slab = kGpuUploadSmallBufferMaxBytes * 2;
    if (slab_bytes_ < minimum_slab || slab_bytes_ < alignment_) {
        slab_bytes_ = kGpuUploadSuballocSlabBytes;
    }
}

uint64_t GpuUploadSuballocator::AlignUp(uint64_t value, uint64_t alignment) const noexcept {
    if (alignment == 0) {
        return value;
    }
    const uint64_t remainder = value % alignment;
    if (remainder == 0) {
        return value;
    }
    const uint64_t add = alignment - remainder;
    if (value > std::numeric_limits<uint64_t>::max() - add) {
        return 0;  // overflow sentinel: 0 is never a wrapped non-zero value
    }
    return value + add;
}

void GpuUploadSuballocator::SetGpuUploadAvailable(bool available) noexcept {
    gpu_upload_available_.store(available, std::memory_order_relaxed);
}

bool GpuUploadSuballocator::gpu_upload_available() const noexcept {
    return gpu_upload_available_.load(std::memory_order_relaxed);
}

GpuUploadSuballocator::Slab* GpuUploadSuballocator::FindSlabLocked(uint64_t slab_id) {
    for (Slab& slab : slabs_) {
        if (slab.slab_id == slab_id) {
            return &slab;
        }
    }
    return nullptr;
}

const GpuUploadSuballocator::Slab* GpuUploadSuballocator::FindSlabLocked(uint64_t slab_id) const {
    for (const Slab& slab : slabs_) {
        if (slab.slab_id == slab_id) {
            return &slab;
        }
    }
    return nullptr;
}

void GpuUploadSuballocator::CoalesceLocked(Slab& slab) {
    if (slab.free_blocks.size() < 2) {
        return;
    }
    std::size_t write = 0;
    for (std::size_t read = 1; read < slab.free_blocks.size(); ++read) {
        FreeBlock& current = slab.free_blocks[write];
        const FreeBlock& next = slab.free_blocks[read];
        if (current.offset + current.size == next.offset) {
            current.size += next.size;
            ++stats_.coalesces;
        } else {
            ++write;
            slab.free_blocks[write] = next;
        }
    }
    slab.free_blocks.resize(write + 1);
}

GpuUploadSuballocation GpuUploadSuballocator::AllocateStandaloneLocked(uint64_t aligned_size,
                                                                       uint64_t requested) {
    const uint64_t token = next_standalone_token_;
    ++next_standalone_token_;
    standalones_.push_back(StandaloneRecord{token, aligned_size});
    ++stats_.fallbacks;
    GpuUploadSuballocation out;
    out.kind = GpuUploadSuballocKind::StandaloneCommit;
    out.slab_id = kNullGpuUploadSlabId;
    out.offset = 0;
    out.size_bytes = aligned_size;
    out.requested_bytes = requested;
    out.standalone_token = token;
    return out;
}

Status GpuUploadSuballocator::Allocate(uint64_t bytes, GpuUploadSuballocation& out) {
    out = GpuUploadSuballocation{};
    out.requested_bytes = bytes;
    std::lock_guard<std::mutex> lock(mutex_);

    if (bytes == 0) {
        ++stats_.refusals;
        return Status::Error(StatusCode::InvalidArgument,
                             "GpuUploadSuballocator: zero-byte request");
    }
    const uint64_t aligned_size = AlignUp(bytes, alignment_);
    if (aligned_size == 0) {
        ++stats_.refusals;
        return Status::Error(StatusCode::InvalidArgument,
                             "GpuUploadSuballocator: size overflows the alignment");
    }

    // A host without the GPU_UPLOAD heap, or a buffer above the small-buffer
    // threshold, falls back to a standalone commit.
    if (!gpu_upload_available() || bytes > kGpuUploadSmallBufferMaxBytes ||
        aligned_size > slab_bytes_) {
        out = AllocateStandaloneLocked(aligned_size, bytes);
        return Status::Ok();
    }

    // First-fit over the kept slabs' free blocks on the 1536-byte boundary.
    for (Slab& slab : slabs_) {
        for (std::size_t i = 0; i < slab.free_blocks.size(); ++i) {
            const FreeBlock block = slab.free_blocks[i];
            const uint64_t offset = AlignUp(block.offset, alignment_);
            if (offset == 0 && block.offset != 0) {
                continue;  // AlignUp overflowed: this block cannot serve
            }
            if (offset < block.offset) {
                continue;
            }
            const uint64_t head = offset - block.offset;
            if (head > block.size) {
                continue;
            }
            if (block.size - head < aligned_size) {
                continue;
            }
            const uint64_t tail_start = offset + aligned_size;
            const uint64_t tail = block.offset + block.size - tail_start;

            // Reserve the live record before any mutation, so a vector growth
            // cannot leave the free list carved with no live record.
            live_.reserve(live_.size() + 1);
            slab.free_blocks.erase(slab.free_blocks.begin() +
                                   static_cast<std::ptrdiff_t>(i));
            if (tail != 0) {
                slab.free_blocks.insert(slab.free_blocks.begin() +
                                            static_cast<std::ptrdiff_t>(i),
                                        FreeBlock{tail_start, tail});
            }
            if (head != 0) {
                slab.free_blocks.insert(slab.free_blocks.begin() +
                                            static_cast<std::ptrdiff_t>(i),
                                        FreeBlock{block.offset, head});
            }

            const bool reuse = offset < slab.high_water;
            if (reuse) {
                ++stats_.reuses;
                if (slab.had_allocation && offset < slab.last_offset) {
                    ++stats_.wrap_arounds;
                }
            }
            slab.high_water = std::max(slab.high_water, offset + aligned_size);
            slab.last_offset = offset;
            slab.had_allocation = true;

            live_.push_back(LiveRecord{slab.slab_id, offset, aligned_size});
            ++stats_.allocations;
            stats_.live_bytes += aligned_size;
            stats_.peak_live_bytes = std::max(stats_.peak_live_bytes, stats_.live_bytes);

            out.kind = GpuUploadSuballocKind::SlabSuballocation;
            out.slab_id = slab.slab_id;
            out.offset = offset;
            out.size_bytes = aligned_size;
            out.requested_bytes = bytes;
            out.standalone_token = 0;
            return Status::Ok();
        }
    }

    // No kept slab has room: commit one more 4 MiB GPU_UPLOAD slab and place
    // the allocation at offset 0, which is aligned to every alignment.
    const uint64_t new_id = next_slab_id_;
    slabs_.reserve(slabs_.size() + 1);
    live_.reserve(live_.size() + 1);
    Slab slab;
    slab.slab_id = new_id;
    slab.size = slab_bytes_;
    slab.high_water = aligned_size;
    slab.last_offset = 0;
    slab.had_allocation = true;
    if (slab_bytes_ > aligned_size) {
        slab.free_blocks.push_back(FreeBlock{aligned_size, slab_bytes_ - aligned_size});
    }
    slabs_.push_back(std::move(slab));
    ++next_slab_id_;
    live_.push_back(LiveRecord{new_id, 0, aligned_size});
    ++stats_.allocations;
    stats_.live_bytes += aligned_size;
    stats_.peak_live_bytes = std::max(stats_.peak_live_bytes, stats_.live_bytes);
    stats_.slabs = slabs_.size();
    stats_.committed_bytes = slabs_.size() * slab_bytes_;

    out.kind = GpuUploadSuballocKind::SlabSuballocation;
    out.slab_id = new_id;
    out.offset = 0;
    out.size_bytes = aligned_size;
    out.requested_bytes = bytes;
    out.standalone_token = 0;
    return Status::Ok();
}

Status GpuUploadSuballocator::Free(const GpuUploadSuballocation& alloc) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (alloc.kind == GpuUploadSuballocKind::StandaloneCommit) {
        if (alloc.size_bytes == 0 || alloc.slab_id != kNullGpuUploadSlabId ||
            alloc.offset != 0) {
            ++stats_.refusals;
            return Status::Error(StatusCode::InvalidArgument,
                                 "GpuUploadSuballocator: malformed standalone fallback");
        }
        auto record_it = std::find_if(
            standalones_.begin(), standalones_.end(),
            [&](const StandaloneRecord& record) {
                return record.token == alloc.standalone_token &&
                       record.size_bytes == alloc.size_bytes;
            });
        if (record_it == standalones_.end()) {
            ++stats_.refusals;
            return Status::Error(StatusCode::InvalidArgument,
                                 "GpuUploadSuballocator: no live standalone fallback matches");
        }
        standalones_.erase(record_it);
        return Status::Ok();
    }

    Slab* slab = FindSlabLocked(alloc.slab_id);
    if (slab == nullptr) {
        ++stats_.refusals;
        return Status::Error(StatusCode::InvalidArgument,
                             "GpuUploadSuballocator: unknown slab id");
    }
    auto live_it = std::find_if(
        live_.begin(), live_.end(), [&](const LiveRecord& record) {
            return record.slab_id == alloc.slab_id && record.offset == alloc.offset &&
                   record.size_bytes == alloc.size_bytes;
        });
    if (live_it == live_.end()) {
        ++stats_.refusals;
        return Status::Error(StatusCode::InvalidArgument,
                             "GpuUploadSuballocator: no live sub-allocation matches");
    }
    if (alloc.offset > slab->size || slab->size - alloc.offset < alloc.size_bytes) {
        ++stats_.refusals;
        return Status::Error(StatusCode::InvalidArgument,
                             "GpuUploadSuballocator: sub-allocation range outside the slab");
    }
    if (stats_.live_bytes < alloc.size_bytes) {
        ++stats_.refusals;
        return Status::Error(StatusCode::InvalidArgument,
                             "GpuUploadSuballocator: live byte accounting underflow");
    }

    live_.erase(live_it);
    slab->free_blocks.push_back(FreeBlock{alloc.offset, alloc.size_bytes});
    std::sort(slab->free_blocks.begin(), slab->free_blocks.end(),
              [](const FreeBlock& a, const FreeBlock& b) { return a.offset < b.offset; });
    CoalesceLocked(*slab);
    stats_.live_bytes -= alloc.size_bytes;
    ++stats_.frees;
    return Status::Ok();
}

uint64_t GpuUploadSuballocator::Trim() {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t retired_bytes = 0;
    std::size_t write = 0;
    for (std::size_t read = 0; read < slabs_.size(); ++read) {
        Slab& slab = slabs_[read];
        const bool wholly_free = slab.free_blocks.size() == 1 &&
                                 slab.free_blocks.front().offset == 0 &&
                                 slab.free_blocks.front().size == slab.size;
        if (wholly_free) {
            retired_bytes += slab.size;
            continue;
        }
        if (write != read) {
            slabs_[write] = std::move(slabs_[read]);
        }
        ++write;
    }
    slabs_.resize(write);
    stats_.slabs = slabs_.size();
    stats_.committed_bytes = slabs_.size() * slab_bytes_;
    return retired_bytes;
}

GpuUploadSuballocStats GpuUploadSuballocator::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    GpuUploadSuballocStats stats = stats_;
    stats.slabs = slabs_.size();
    stats.committed_bytes = slabs_.size() * slab_bytes_;
    return stats;
}

void GpuUploadSuballocator::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    slabs_.clear();
    live_.clear();
    standalones_.clear();
    next_slab_id_ = 1;
    next_standalone_token_ = 1;
    stats_ = GpuUploadSuballocStats{};
}

uint64_t GpuUploadSuballocator::slab_bytes() const noexcept { return slab_bytes_; }

uint64_t GpuUploadSuballocator::alignment() const noexcept { return alignment_; }

uint64_t GpuUploadSuballocator::SlabCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slabs_.size();
}

bool GpuUploadSuballocator::HasSlab(uint64_t slab_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return FindSlabLocked(slab_id) != nullptr;
}

// ---------------------------------------------------------------------------
// Issue #999: background standing copy slabs
// ---------------------------------------------------------------------------

BackgroundStandingCopySlabs::BackgroundStandingCopySlabs(uint64_t slab_bytes,
                                                         uint32_t standing_count)
    : slab_bytes_(slab_bytes), standing_count_(standing_count) {
    if (slab_bytes_ == 0) {
        slab_bytes_ = kStandingCopySlabBytes;
    }
    if (slab_bytes_ > kStandingCopyRequestLimitBytes) {
        slab_bytes_ = kStandingCopyRequestLimitBytes;
    }
}

BackgroundStandingCopySlabs::~BackgroundStandingCopySlabs() {
    Stop();
}

Status BackgroundStandingCopySlabs::Start() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (standing_count_ == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "BackgroundStandingCopySlabs: standing count is zero");
    }
    if (running_) {
        return Status::Ok();
    }
    stop_ = false;
    running_ = true;
    worker_ = std::thread([this]() { WorkerLoop(); });
    return Status::Ok();
}

void BackgroundStandingCopySlabs::Stop() {
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ && !worker_.joinable()) {
            return;
        }
        stop_ = true;
        running_ = false;
        to_join = std::move(worker_);
    }
    cv_.notify_all();
    if (to_join.joinable()) {
        to_join.join();
    }
}

bool BackgroundStandingCopySlabs::running() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}

BackgroundStandingCopySlabs::Slab* BackgroundStandingCopySlabs::FindSlabLocked(uint64_t slab_id) {
    for (const std::unique_ptr<Slab>& slab : slabs_) {
        if (slab->slab_id == slab_id) {
            return slab.get();
        }
    }
    return nullptr;
}

const BackgroundStandingCopySlabs::Slab* BackgroundStandingCopySlabs::FindSlabLocked(
    uint64_t slab_id) const {
    for (const std::unique_ptr<Slab>& slab : slabs_) {
        if (slab->slab_id == slab_id) {
            return slab.get();
        }
    }
    return nullptr;
}

BackgroundStandingCopySlabs::Preparation
BackgroundStandingCopySlabs::PickPreparationLocked() {
    Preparation prep;
    if (!dirty_.empty()) {
        // Re-zero a released slab before allocating a new one, so a pool that
        // stays busy keeps its slab count flat.
        const uint64_t id = dirty_.front();
        dirty_.erase(dirty_.begin());
        Slab* slab = FindSlabLocked(id);
        if (slab != nullptr && !slab->checked_out) {
            prep.is_new = false;
            prep.slab_id = id;
            prep.reused = slab;
            return prep;
        }
    }
    prep.is_new = true;
    prep.slab_id = next_slab_id_;
    ++next_slab_id_;
    prep.reused = nullptr;
    return prep;
}

void BackgroundStandingCopySlabs::PrepareOneLocked(std::unique_lock<std::mutex>& lock,
                                                   Preparation prep, bool background) {
    MakeHook hook = make_hook_;
    const uint64_t slab_bytes = slab_bytes_;
    const uint64_t slab_id = prep.slab_id;
    const bool is_new = prep.is_new;
    Slab* reused = prep.reused;
    lock.unlock();
    try {
        if (hook) {
            hook();
        }
        if (is_new) {
            std::vector<uint8_t> fresh(static_cast<std::size_t>(slab_bytes),
                                       static_cast<uint8_t>(0));
            lock.lock();
            auto slab = std::make_unique<Slab>();
            slab->slab_id = slab_id;
            slab->bytes = slab_bytes;
            slab->storage = std::move(fresh);
            slabs_.push_back(std::move(slab));
            ready_.push_back(slab_id);
            ++stats_.slabs_made;
        } else {
            std::fill(reused->storage.begin(), reused->storage.end(), static_cast<uint8_t>(0));
            lock.lock();
            ready_.push_back(slab_id);
        }
    } catch (...) {
        // The caller clears `making_` once the exception leaves it; relock so
        // the unique_lock is released the way the caller expects.
        lock.lock();
        throw;
    }
    ++stats_.slabs_zeroed;
    stats_.zeroed_bytes += slab_bytes;
    if (background) {
        ++stats_.background_makes;
    } else {
        ++stats_.foreground_makes;
    }
}

uint64_t BackgroundStandingCopySlabs::EnsureStandingInternal(bool background) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (standing_count_ == 0) {
        return 0;
    }
    uint64_t made_before = 0;
    bool was_maker = false;
    for (;;) {
        if (ready_.size() >= standing_count_ && dirty_.empty()) {
            break;
        }
        if (making_) {
            // Single maker: join the make already in flight instead of
            // starting a second one, and re-check once it finishes.
            ++stats_.dedup_waiters;
            cv_.wait(lock, [this]() { return !making_; });
            continue;
        }
        if (!was_maker) {
            made_before = stats_.slabs_made;
            was_maker = true;
        }
        making_ = true;
        try {
            // Re-zero every released slab and top the ready set back up to the
            // standing count before the maker role is released.
            while (ready_.size() < standing_count_ || !dirty_.empty()) {
                Preparation prep = PickPreparationLocked();
                PrepareOneLocked(lock, prep, background);
            }
        } catch (...) {
            making_ = false;
            cv_.notify_all();
            throw;
        }
        making_ = false;
        cv_.notify_all();
    }
    return was_maker ? stats_.slabs_made - made_before : 0;
}

uint64_t BackgroundStandingCopySlabs::EnsureStanding() {
    return EnsureStandingInternal(false);
}

void BackgroundStandingCopySlabs::WorkerLoop() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        if (stop_) {
            break;
        }
        if (!making_ && standing_count_ != 0 &&
            (ready_.size() < standing_count_ || !dirty_.empty())) {
            lock.unlock();
            EnsureStandingInternal(true);
            lock.lock();
            continue;
        }
        cv_.wait(lock, [this]() {
            return stop_ || (!making_ && standing_count_ != 0 &&
                             (ready_.size() < standing_count_ || !dirty_.empty()));
        });
    }
}

Status BackgroundStandingCopySlabs::Acquire(uint64_t bytes, StandingCopySlab& out) {
    out = StandingCopySlab{};
    std::unique_lock<std::mutex> lock(mutex_);
    if (bytes == 0 || bytes >= kStandingCopyRequestLimitBytes || bytes > slab_bytes_) {
        ++stats_.refusals;
        return Status::Error(StatusCode::InvalidArgument,
                             "BackgroundStandingCopySlabs: request is empty or not under 1 MiB");
    }
    for (;;) {
        if (!ready_.empty()) {
            const uint64_t id = ready_.back();
            ready_.pop_back();
            Slab* slab = FindSlabLocked(id);
            if (slab == nullptr) {
                continue;
            }
            slab->checked_out = true;
            ++stats_.acquires;
            out.slab_id = id;
            out.bytes = slab->bytes;
            // Wake the background worker to put a zeroed slab back in its place.
            cv_.notify_all();
            return Status::Ok();
        }
        if (making_) {
            ++stats_.dedup_waiters;
            cv_.wait(lock, [this]() { return !making_; });
            continue;
        }
        // No zeroed slab is standing: prepare exactly one on this thread.
        making_ = true;
        try {
            Preparation prep = PickPreparationLocked();
            PrepareOneLocked(lock, prep, /*background=*/false);
        } catch (...) {
            making_ = false;
            cv_.notify_all();
            throw;
        }
        making_ = false;
        cv_.notify_all();
    }
}

Status BackgroundStandingCopySlabs::Release(const StandingCopySlab& slab) {
    std::lock_guard<std::mutex> lock(mutex_);
    Slab* record = FindSlabLocked(slab.slab_id);
    if (record == nullptr || record->bytes != slab.bytes || !record->checked_out) {
        ++stats_.refusals;
        return Status::Error(StatusCode::InvalidArgument,
                             "BackgroundStandingCopySlabs: unknown or already released slab");
    }
    record->checked_out = false;
    dirty_.push_back(slab.slab_id);
    ++stats_.releases;
    cv_.notify_all();
    return Status::Ok();
}

uint8_t* BackgroundStandingCopySlabs::SlabData(uint64_t slab_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    Slab* slab = FindSlabLocked(slab_id);
    if (slab == nullptr || !slab->checked_out) {
        return nullptr;
    }
    return slab->storage.data();
}

const uint8_t* BackgroundStandingCopySlabs::SlabData(uint64_t slab_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Slab* slab = FindSlabLocked(slab_id);
    if (slab == nullptr || !slab->checked_out) {
        return nullptr;
    }
    return slab->storage.data();
}

uint64_t BackgroundStandingCopySlabs::NonZeroBytes(uint64_t slab_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Slab* slab = FindSlabLocked(slab_id);
    if (slab == nullptr) {
        return 0;
    }
    uint64_t non_zero = 0;
    for (const uint8_t byte : slab->storage) {
        if (byte != 0) {
            ++non_zero;
        }
    }
    return non_zero;
}

StandingCopySlabStats BackgroundStandingCopySlabs::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    StandingCopySlabStats stats = stats_;
    stats.ready = ready_.size();
    return stats;
}

uint64_t BackgroundStandingCopySlabs::slab_bytes() const noexcept { return slab_bytes_; }

uint32_t BackgroundStandingCopySlabs::standing_count() const noexcept { return standing_count_; }

void BackgroundStandingCopySlabs::SetMakeHook(MakeHook hook) {
    std::lock_guard<std::mutex> lock(mutex_);
    make_hook_ = std::move(hook);
}

}  // namespace blackwall::gpu
