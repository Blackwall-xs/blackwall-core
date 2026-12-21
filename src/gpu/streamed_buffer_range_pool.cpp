// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #685: a device-free streamed buffer range pool over abstract slab
// handles. The pool owns no GPU device and no host allocation API: slabs are
// created and released through callbacks, and the pool only carves sub-ranges
// out of them, tracking liveness, fence-deferred retirement and reuse.
//
// Nothing here touches a title, a driver or a host allocation call.

#include "blackwall/gpu/streamed_buffer_range_pool.h"

#include <algorithm>
#include <cstdint>
#include <numeric>

namespace blackwall::gpu {

namespace {

// Rounds `value` up to a multiple of `alignment`. Returns false on overflow.
bool AlignUp(uint64_t value, uint64_t alignment, uint64_t& out) {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        return false;
    }
    const uint64_t mask = alignment - 1;
    if (value > (~uint64_t{0}) - mask) {
        return false;
    }
    out = (value + mask) & ~mask;
    return true;
}

}  // namespace

StreamedBufferRangePool::StreamedBufferRangePool(StreamedBufferPoolConfig config)
    : config_(std::move(config)) {}

StreamedBufferRangePool::~StreamedBufferRangePool() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const Slab& slab : slabs_) {
        if (config_.destroy_slab) {
            config_.destroy_slab(slab.handle);
        }
    }
}

Status StreamedBufferRangePool::Allocate(uint64_t size_bytes,
                                         uint64_t alignment,
                                         StreamedBufferRange& out) {
    out = StreamedBufferRange{};
    std::lock_guard<std::mutex> lock(mutex_);

    // Fail closed: a zero request is never a range.
    if (size_bytes == 0) {
        stats_.failed_allocations++;
        return Status::Error(StatusCode::InvalidArgument, "zero size");
    }
    // Alignment must be a power of two.
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        stats_.failed_allocations++;
        return Status::Error(StatusCode::InvalidArgument,
                             "alignment not a power of two");
    }
    // Overflow-safe align-up of the size itself (size must fit its alignment).
    uint64_t aligned_size = 0;
    if (!AlignUp(size_bytes, alignment, aligned_size)) {
        stats_.failed_allocations++;
        return Status::Error(StatusCode::InvalidArgument, "align up overflow");
    }
    // A request larger than a slab can never fit anywhere.
    if (aligned_size > config_.slab_size_bytes) {
        stats_.failed_allocations++;
        return Status::Error(StatusCode::InvalidArgument,
                             "request larger than slab");
    }

    // First-fit over existing slabs. Each extent base is aligned up to the
    // requested alignment before the fit, so block.offset always lands aligned
    // to the requested alignment and gpu_va = slab.gpu_va + offset is clean.
    for (Slab& slab : slabs_) {
        uint64_t offset = 0;
        if (SlabFits(slab, aligned_size, alignment, offset)) {
            if (Carve(slab, offset, aligned_size, alignment)) {
                stats_.reuse_count++;
            }
            StreamedBufferRange range;
            range.slab_id = slab.id;
            range.resource = slab.handle.resource;
            range.gpu_va = slab.handle.gpu_va + offset;
            range.offset = offset;
            range.size_bytes = aligned_size;
            stats_.live_bytes += aligned_size;
            stats_.allocation_count++;
            out = range;
            return Status::Ok();
        }
    }

    // No existing slab holds a hole: open a new one unless the ceiling stops us.
    if (config_.max_slabs != 0 && slabs_.size() >= config_.max_slabs) {
        stats_.failed_allocations++;
        return Status::Error(StatusCode::OutOfMemory, "slab ceiling reached");
    }

    Slab slab;
    slab.id = next_slab_id_++;
    if (!config_.create_slab ||
        !config_.create_slab(slab.id, slab.handle)) {
        stats_.failed_allocations++;
        return Status::Error(StatusCode::OutOfMemory, "slab creation refused");
    }
    // Validate the slab handle before trusting it: a non-null resource and a
    // size that is at least the configured slab size. The callback handle is
    // kept as given, including its size_bytes, so Free bounds, the fresh
    // extent and the handle passed back to destroy_slab all agree. On error
    // after create_slab succeeded, destroy the slab so nothing leaks.
    if (slab.handle.resource == nullptr ||
        slab.handle.size_bytes < config_.slab_size_bytes) {
        if (config_.destroy_slab) {
            config_.destroy_slab(slab.handle);
        }
        stats_.failed_allocations++;
        return Status::Error(StatusCode::InvalidArgument,
                             "slab handle refused");
    }
    // A fresh slab holds one free extent spanning the whole handle.
    slab.free.push_back(Extent{0, slab.handle.size_bytes});

    uint64_t offset = 0;
    if (!SlabFits(slab, aligned_size, alignment, offset)) {
        // Unreachable under the checks above: a fresh extent starts at 0 and
        // spans at least config_.slab_size_bytes, which is >= aligned_size.
        // Destroy the handle anyway so an invariant break cannot leak a slab.
        if (config_.destroy_slab) {
            config_.destroy_slab(slab.handle);
        }
        stats_.failed_allocations++;
        return Status::Error(StatusCode::OutOfMemory, "fresh slab cannot fit");
    }
    Carve(slab, offset, aligned_size, alignment);
    slabs_.push_back(slab);
    stats_.slab_count++;

    StreamedBufferRange range;
    range.slab_id = slab.id;
    range.resource = slab.handle.resource;
    range.gpu_va = slab.handle.gpu_va + offset;
    range.offset = offset;
    range.size_bytes = aligned_size;
    stats_.live_bytes += aligned_size;
    stats_.allocation_count++;
    out = range;
    return Status::Ok();
}

Status StreamedBufferRangePool::Free(const StreamedBufferRange& range,
                                     uint64_t fence_value) {
    // Validate the range before touching any slab.
    if (!range.valid()) {
        return Status::Error(StatusCode::InvalidArgument, "invalid range");
    }
    if (range.size_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "zero size");
    }
    // Overflow-safe bounds check: offset + size_bytes must not wrap.
    if (range.offset > (~uint64_t{0}) - range.size_bytes) {
        return Status::Error(StatusCode::InvalidArgument, "offset overflow");
    }

    std::lock_guard<std::mutex> lock(mutex_);

    Slab* slab = FindSlab(range.slab_id);
    if (slab == nullptr) {
        return Status::Error(StatusCode::InvalidArgument, "unknown slab id");
    }
    // Bounds are against the handle size the creator returned, not the config.
    if (range.offset + range.size_bytes > slab->handle.size_bytes) {
        return Status::Error(StatusCode::InvalidArgument,
                             "range past slab end");
    }

    // Must be a live allocation at this exact offset and size: find first so
    // the slot is validated before erase, and nothing touches it after erase.
    auto it = slab->live.find(range.offset);
    if (it == slab->live.end() || it->second != range.size_bytes) {
        return Status::Error(StatusCode::InvalidArgument,
                             "not a live allocation");
    }
    slab->live.erase(it);
    stats_.live_bytes -= range.size_bytes;

    if (fence_value <= completed_fence_) {
        ReturnToFreeList(*slab, range.offset, range.size_bytes);
    } else {
        retired_.push_back(Retired{range.slab_id, range.offset,
                                   range.size_bytes, fence_value});
        stats_.retired_bytes += range.size_bytes;
    }
    return Status::Ok();
}

void StreamedBufferRangePool::RetireCompleted(uint64_t completed_fence) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (completed_fence > completed_fence_) {
        completed_fence_ = completed_fence;
    }

    // Rebuild retired_ in place so no entry is read after the vector is
    // resized and a slab that no longer exists is never written to.
    size_t keep = 0;
    for (size_t i = 0; i < retired_.size(); i++) {
        const Retired& r = retired_[i];
        if (r.fence_value <= completed_fence_) {
            Slab* slab = FindSlab(r.slab_id);
            if (slab != nullptr) {
                ReturnToFreeList(*slab, r.offset, r.bytes);
                stats_.retired_bytes -= r.bytes;
            }
        } else {
            retired_[keep++] = r;
        }
    }
    retired_.resize(keep);
}

StreamedBufferRangePoolStats StreamedBufferRangePool::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    StreamedBufferRangePoolStats s = stats_;
    uint64_t free_bytes = 0;
    for (const Slab& slab : slabs_) {
        for (const Extent& e : slab.free) {
            free_bytes += e.bytes;
        }
    }
    s.free_bytes = free_bytes;
    return s;
}

bool StreamedBufferRangePool::SlabFits(const Slab& slab, uint64_t size,
                                       uint64_t alignment,
                                       uint64_t& out_offset) const {
    for (const Extent& e : slab.free) {
        uint64_t base = e.offset;
        // Align the base up to the requested alignment.
        uint64_t mask = alignment - 1;
        uint64_t aligned_base = base;
        if ((base & mask) != 0) {
            if (base > (~uint64_t{0}) - mask) {
                continue;
            }
            aligned_base = (base + mask) & ~mask;
        }
        if (aligned_base < base) {
            continue;
        }
        // Overflow-safe fit check: aligned_base <= extent_end and the request
        // fits inside the remaining bytes of the extent.
        const uint64_t extent_end = e.offset + e.bytes;
        if (aligned_base > extent_end || size > extent_end - aligned_base) {
            continue;
        }
        out_offset = aligned_base;
        return true;
    }
    return false;
}

// Carves `[offset, offset + size)` out of `slab`. Returns true when the piece
// came from a previously released extent, i.e. a reuse rather than a fresh
// slab fill.
bool StreamedBufferRangePool::Carve(Slab& slab, uint64_t offset,
                                    uint64_t size, uint64_t /*alignment*/) {
    bool reused = false;
    // Remove the carved piece from the free list, splitting the extent that
    // contains `offset` into a head and a tail. Copy the extent by value
    // before any erase so the split reads only the copy, never the erased
    // element. The offset is already aligned by SlabFits, so alignment is not
    // consulted here.
    for (size_t i = 0; i < slab.free.size(); i++) {
        const Extent e = slab.free[i];
        if (offset < e.offset) {
            continue;
        }
        const uint64_t head = offset - e.offset;
        if (head >= e.bytes || e.bytes - head < size) {
            continue;
        }
        // `offset` lies inside this extent and the carved piece fits fully.
        reused = e.reused;
        const uint64_t tail = e.bytes - head - size;
        slab.free.erase(slab.free.begin() + static_cast<long long>(i));
        if (head > 0) {
            slab.free.insert(slab.free.begin() + static_cast<long long>(i),
                             Extent{e.offset, head, e.reused});
            i++;
        }
        if (tail > 0) {
            slab.free.insert(slab.free.begin() + static_cast<long long>(i),
                             Extent{offset + size, tail, e.reused});
        }
        break;
    }
    slab.live[offset] = size;
    return reused;
}

void StreamedBufferRangePool::ReturnToFreeList(Slab& slab, uint64_t offset,
                                               uint64_t bytes) {
    // Insert the freed extent and coalesce with neighbours, keeping the list
    // ascending and coalesced. Mark it reused so a later carve out of it counts
    // as a reuse.
    Extent e{offset, bytes, true};
    size_t pos = 0;
    while (pos < slab.free.size() && slab.free[pos].offset < offset) {
        pos++;
    }
    // Coalesce with the previous extent.
    if (pos > 0 && slab.free[pos - 1].offset + slab.free[pos - 1].bytes ==
                     offset) {
        e.offset = slab.free[pos - 1].offset;
        e.bytes += slab.free[pos - 1].bytes;
        e.reused = e.reused || slab.free[pos - 1].reused;
        slab.free.erase(slab.free.begin() +
                        static_cast<long long>(pos - 1));
        pos--;
    }
    // Coalesce with the following extent(s).
    while (pos < slab.free.size() &&
           offset + bytes == slab.free[pos].offset) {
        e.bytes += slab.free[pos].bytes;
        e.reused = e.reused || slab.free[pos].reused;
        slab.free.erase(slab.free.begin() +
                        static_cast<long long>(pos));
    }
    slab.free.insert(slab.free.begin() + static_cast<long long>(pos), e);
}

StreamedBufferRangePool::Slab* StreamedBufferRangePool::FindSlab(uint64_t id) {
    for (Slab& slab : slabs_) {
        if (slab.id == id) {
            return &slab;
        }
    }
    return nullptr;
}

const StreamedBufferRangePool::Slab* StreamedBufferRangePool::FindSlab(
    uint64_t id) const {
    for (const Slab& slab : slabs_) {
        if (slab.id == id) {
            return &slab;
        }
    }
    return nullptr;
}


}  // namespace blackwall::gpu
