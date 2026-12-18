// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #685: a device-free streamed buffer range pool over abstract slab
// handles. The pool owns no GPU device and no host allocation API: slabs are
// created and released through callbacks, and the pool only carves sub-ranges
// out of them, tracking liveness, fence-deferred retirement and reuse.
//
// Nothing here touches a title, a driver or a host allocation call.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::gpu {

// An opaque slab the pool carves ranges out of. The caller supplies resource,
// gpu_va and size_bytes through create_slab.
struct StreamedBufferSlabHandle {
    void* resource = nullptr;
    uint64_t gpu_va = 0;
    uint64_t size_bytes = 0;
};

// Configuration for the pool. slab_size_bytes is the minimum slab size the
// pool accepts; max_slabs of 0 means unlimited. create_slab is invoked with a
// fresh slab id and must fill the handle or return false to refuse. The
// returned handle is kept as given: its resource must be non-null and its
// size_bytes at least slab_size_bytes, and both Free bounds and the fresh free
// extent use that size_bytes. A null resource or undersized handle is refused
// and destroy_slab is called once with the handle as returned, so nothing
// leaks and no slab is retained. destroy_slab is invoked for every slab the
// pool kept when the pool is destroyed, with the size_bytes the creator gave.
//
// create_slab and destroy_slab must not re-enter the pool (directly or
// indirectly) while the pool holds its internal mutex; re-entrancy deadlocks.
struct StreamedBufferPoolConfig {
    uint64_t slab_size_bytes = 4ull * 1024ull * 1024ull;
    uint64_t default_alignment = 256;
    size_t max_slabs = 0;
    std::function<bool(uint64_t slab_id, StreamedBufferSlabHandle& out)> create_slab;
    std::function<void(const StreamedBufferSlabHandle&)> destroy_slab;
};

// One sub-allocation out of a slab. valid() is false for the default value and
// for any range the pool refused to hand out.
struct StreamedBufferRange {
    uint64_t slab_id = 0;
    void* resource = nullptr;
    uint64_t gpu_va = 0;
    uint64_t offset = 0;
    uint64_t size_bytes = 0;

    bool valid() const noexcept { return resource != nullptr && size_bytes > 0; }
};

// What the pool has done, for a statistics call or a test.
struct StreamedBufferRangePoolStats {
    uint64_t slab_count = 0;
    uint64_t live_bytes = 0;
    uint64_t free_bytes = 0;
    uint64_t retired_bytes = 0;
    uint64_t allocation_count = 0;
    uint64_t reuse_count = 0;
    uint64_t failed_allocations = 0;
};

// A pool of slabs sub-allocated into ranges with first-fit, coalescing free
// lists and fence-deferred retirement. All public methods are thread-safe.
class StreamedBufferRangePool {
public:
    explicit StreamedBufferRangePool(StreamedBufferPoolConfig config);
    ~StreamedBufferRangePool();

    StreamedBufferRangePool(const StreamedBufferRangePool&) = delete;
    StreamedBufferRangePool& operator=(const StreamedBufferRangePool&) = delete;

    // Sub-allocates size_bytes at `alignment` from a slab. The carved size is
    // size_bytes rounded up to `alignment`, and the range's size_bytes is that
    // rounded size. Fails closed on a zero size, a non-power-of-two alignment,
    // an alignment overflow, a request larger than a slab, or slab exhaustion.
    // On success out holds slab_id, resource, gpu_va = slab.gpu_va + offset,
    // offset and the rounded size_bytes.
    Status Allocate(uint64_t size_bytes, uint64_t alignment,
                    StreamedBufferRange& out);

    // Gives a range back. Validates the slab id, size_bytes > 0, and an
    // overflow-safe offset + size_bytes <= the handle size the creator
    // returned, and rejects a range that is not currently live (double-free or
    // never allocated). When fence_value
    // is at or below the completed fence the bytes return to the free list and
    // coalesce at once; otherwise they are queued for fence retirement.
    Status Free(const StreamedBufferRange& range, uint64_t fence_value = 0);

    // Returns every retired range whose fence_value is at or below
    // completed_fence to its slab's free list and coalesces, and advances the
    // pool's completed fence.
    void RetireCompleted(uint64_t completed_fence);

    StreamedBufferRangePoolStats Stats() const;

    // The pool's completed fence, advanced by RetireCompleted and consulted by
    // Free to decide immediate release versus fence retirement.
    uint64_t completed_fence() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return completed_fence_;
    }

private:
    struct Extent {
        uint64_t offset = 0;
        uint64_t bytes = 0;
        // True when this extent came from a freed allocation, so a later
        // carve out of it counts as a reuse.
        bool reused = false;
    };

    struct Slab {
        uint64_t id = 0;
        StreamedBufferSlabHandle handle;
        std::vector<Extent> free;    // ascending, coalesced
        std::unordered_map<uint64_t, uint64_t> live;  // offset -> size
    };

    // SlabFits uses `alignment` (the effective alignment of the request, not
    // the pool default) to align the extent base and to bound the fit without
    // uint64 overflow.
    bool SlabFits(const Slab& slab, uint64_t size, uint64_t alignment,
                  uint64_t& out_offset) const;
    // Carves `[offset, offset + size)` out of `slab`. The caller passes an
    // offset already aligned to the request alignment by SlabFits; the
    // alignment parameter is accepted for symmetry and not consulted here.
    // Returns true when the piece came from a previously released extent, i.e.
    // a reuse rather than a fresh slab fill.
    bool Carve(Slab& slab, uint64_t offset, uint64_t size,
               uint64_t alignment);
    void ReturnToFreeList(Slab& slab, uint64_t offset, uint64_t bytes);
    Slab* FindSlab(uint64_t id);
    const Slab* FindSlab(uint64_t id) const;

    StreamedBufferPoolConfig config_;
    // Guard for slabs_, retired_, stats_, completed_fence_. create_slab and
    // destroy_slab callbacks run while it is held and must not re-enter.
    mutable std::mutex mutex_;
    uint64_t completed_fence_ = 0;
    uint64_t next_slab_id_ = 1;
    std::vector<Slab> slabs_;
    // Guarded by mutex_.
    // Retired ranges awaiting a fence, in release order.
    struct Retired {
        uint64_t slab_id = 0;
        uint64_t offset = 0;
        uint64_t bytes = 0;
        uint64_t fence_value = 0;
    };
    std::vector<Retired> retired_;
    StreamedBufferRangePoolStats stats_;
    // Guarded by mutex_.
};

}  // namespace blackwall::gpu
