// Blackwall - experimental Xbox Series X|S (Scarlett / Gen 9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F67: the two pieces of the hardware DXR builder's per-frame overhead that a
// cache and a pool remove. Both are kept free of D3D12 here so their logic is
// unit-tested on its own (`tests/test_dxr_rt_cache.cpp`); the shim hands them
// the device-specific pieces through the callables a pool is configured with.
//
//   * `StaticBlasCache` remembers, per guest address, the content hash of the
//     static bottom-level structure built (or rehydrated) there last. A build
//     whose hash matches one already built is skipped: the structure the host
//     keeps is the answer a rebuild would produce again. A different hash is
//     the geometry having changed, and the rebuild runs.
//   * `ScratchPool` hands a build its scratch buffer out of a pool keyed by
//     use and size instead of creating and destroying a committed resource
//     per build. A buffer is handed out again only when the fence says the
//     queue is done with it - a recording on the builder's own list is
//     submitted and waited on before its lease is given back - or, for the
//     recordings on a caller's list whose submission the builder cannot see,
//     after the same bounded number of further calls the shim's other
//     caller-list resources are held for.
//
// The counters of both land in one diagnostics slot (`RtDiagnostics`), which
// the tests and the runtime read as one snapshot.

#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace blackwall::bvh::rt {

// The recordings on a caller's command list are submitted by the title's own
// frame, so the pool cannot see when the queue is done with a buffer they
// used. One is handed out again after this many further recording calls, the
// same bound the shim holds its other caller-list resources for.
constexpr uint64_t kDeferredGenerations = 16;

// The idle buffers a pool keeps at most. Beyond this the oldest idle buffer a
// new build could already be handed is destroyed, so one oversized structure
// does not pin its scratch for the life of the process.
constexpr size_t kMaxIdleBuffers = 8;

// What a pooled buffer is for. The uses differ in heap and in the state the
// buffer is created in, so a buffer serves only the use it was made for.
enum class PoolUse : uint32_t {
    kBuildScratch = 0,  // DEFAULT heap, UAV state: the scratch of a structure build
    kUploadRead = 1,    // UPLOAD heap, generic read: bytes the host uploads
};

// The counters of the builder's runtime diagnostics (F67). The pool and the
// cache add into one slot; a snapshot reads it back as one struct. Every
// field is additive except `scratch_pool_high_water`, which is a high-water
// mark: a record raises it to at least the value given.
struct RtDiagnostics {
    uint64_t blas_builds_recorded = 0;     // GPU builds and rehydrations recorded
    uint64_t blas_dedup_hits = 0;          // builds a cache hit skipped
    uint64_t blas_dedup_misses = 0;        // builds with nothing built to match
    uint64_t blas_dedup_invalidations = 0; // builds a content change forced
    uint64_t scratch_pool_acquires = 0;    // leases handed out
    uint64_t scratch_pool_creates = 0;     // buffers the pool had to create
    uint64_t scratch_pool_reuses = 0;      // acquires an existing buffer served
    uint64_t scratch_pool_high_water = 0;  // most leases outstanding at once
    // i405: the structure generations and the live structure index.
    uint64_t structure_generations_staged = 0;     // generations a recording staged
    uint64_t structure_generations_published = 0;  // generations that became live
    uint64_t structure_publication_batches = 0;    // publication passes that published
    uint64_t structure_generations_retired = 0;    // generations replaced or discarded
    uint64_t structure_generations_released = 0;   // retired resources destroyed
    uint64_t structure_index_probes = 0;           // lookups that read the index
    uint64_t structure_index_cache_hits = 0;       // lookups the live cache answered
};

namespace detail {

struct DiagnosticsSlot {
    std::mutex mutex;
    RtDiagnostics diagnostics;
};

inline DiagnosticsSlot& DiagSlot() {
    static DiagnosticsSlot slot;
    return slot;
}

}  // namespace detail

// Adds one round of counters. A field left at zero adds nothing, so a caller
// records only what it knows moved; the high-water field raises the mark.
inline void RecordRtDiagnostics(const RtDiagnostics& delta) {
    detail::DiagnosticsSlot& slot = detail::DiagSlot();
    std::lock_guard<std::mutex> lock(slot.mutex);
    RtDiagnostics& diag = slot.diagnostics;
    diag.blas_builds_recorded += delta.blas_builds_recorded;
    diag.blas_dedup_hits += delta.blas_dedup_hits;
    diag.blas_dedup_misses += delta.blas_dedup_misses;
    diag.blas_dedup_invalidations += delta.blas_dedup_invalidations;
    diag.scratch_pool_acquires += delta.scratch_pool_acquires;
    diag.scratch_pool_creates += delta.scratch_pool_creates;
    diag.scratch_pool_reuses += delta.scratch_pool_reuses;
    if (delta.scratch_pool_high_water > diag.scratch_pool_high_water) {
        diag.scratch_pool_high_water = delta.scratch_pool_high_water;
    }
    diag.structure_generations_staged += delta.structure_generations_staged;
    diag.structure_generations_published += delta.structure_generations_published;
    diag.structure_publication_batches += delta.structure_publication_batches;
    diag.structure_generations_retired += delta.structure_generations_retired;
    diag.structure_generations_released += delta.structure_generations_released;
    diag.structure_index_probes += delta.structure_index_probes;
    diag.structure_index_cache_hits += delta.structure_index_cache_hits;
}

// One read of the counters, copied so the caller does not hold the lock.
inline RtDiagnostics RtDiagnosticsSnapshot() {
    detail::DiagnosticsSlot& slot = detail::DiagSlot();
    std::lock_guard<std::mutex> lock(slot.mutex);
    return slot.diagnostics;
}

// Zeroes every counter. The tests' own, so a test reads only what it caused.
inline void ResetRtDiagnostics() {
    detail::DiagnosticsSlot& slot = detail::DiagSlot();
    std::lock_guard<std::mutex> lock(slot.mutex);
    slot.diagnostics = RtDiagnostics{};
}

// The content hashes of the static bottom-level structures the builder keeps,
// one entry per guest address. An entry exists only for a build whose inputs
// the shim hashed in full (every geometry byte the CPU can read); a build the
// cache cannot vouch for erases the entry instead of storing one, so a hit is
// always a structure the host built from byte-identical geometry.
class StaticBlasCache {
public:
    // What the last build of `dest_va` was. `kHit` means the same content
    // hash was already built there, `kInvalidated` means a structure was
    // built there from different geometry, and `kMiss` means nothing built
    // (or nothing vouched for) is there.
    enum class Look { kHit, kMiss, kInvalidated };

    Look Look(uint64_t dest_va, uint64_t content_hash) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(dest_va);
        if (it == entries_.end() || !it->second.built) {
            RecordRtDiagnostics({.blas_dedup_misses = 1});
            return Look::kMiss;
        }
        if (it->second.hash == content_hash) {
            RecordRtDiagnostics({.blas_dedup_hits = 1});
            return Look::kHit;
        }
        RecordRtDiagnostics({.blas_dedup_invalidations = 1});
        return Look::kInvalidated;
    }

    // Records the content hash of a build that was just recorded on the GPU.
    void Store(uint64_t dest_va, uint64_t content_hash) {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_[dest_va] = Entry{content_hash, true};
    }

    // Drops the entry of `dest_va`: a structure whose content the cache can
    // no longer vouch for, because it was discarded, copied over, or rebuilt
    // by a path the cache does not hash (an update, a validation rebuild).
    void Forget(uint64_t dest_va) {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.erase(dest_va);
    }

private:
    struct Entry {
        uint64_t hash = 0;
        bool built = false;
    };
    std::mutex mutex_;
    std::unordered_map<uint64_t, Entry> entries_;
};

// One handed-out scratch buffer. `bytes` is the size the lease was created
// for, which can be larger than the request a later reuse served.
template <typename Res>
struct ScratchLease {
    Res* resource = nullptr;
    uint64_t bytes = 0;
    PoolUse use = PoolUse::kBuildScratch;
};

// The transient GPU buffers of the builder's recordings, pooled by use and
// size. A buffer of a use and at least the bytes asked for is handed out when
// it is idle and either the fence has already passed the value its last user
// released it at, or `kDeferredGenerations` recording calls have gone by
// since - the second rule is what keeps a caller-list recording's buffers
// alive across the title's own submission, which the builder never sees.
//
// The creation, destruction and fence reading are the caller's (`Configure`),
// so the shim hands in the device's committed-resource maker and the tests
// hand in fakes. A resource the pool holds is destroyed only by the trim
// below or by `Reset`, which is for teardown: a buffer a recording that has
// not run yet still reads is never handed out again and never destroyed.
template <typename Res>
class ScratchPool {
public:
    using MakeFn = std::function<Res*(PoolUse, uint64_t)>;
    using DestroyFn = std::function<void(Res*)>;
    using FenceFn = std::function<uint64_t()>;

    ScratchPool() = default;
    ~ScratchPool() { Reset(); }
    ScratchPool(const ScratchPool&) = delete;
    ScratchPool& operator=(const ScratchPool&) = delete;

    void Configure(MakeFn make, DestroyFn destroy, FenceFn fence_completed) {
        std::lock_guard<std::mutex> lock(mutex_);
        make_ = std::move(make);
        destroy_ = std::move(destroy);
        fence_completed_ = std::move(fence_completed);
    }

    // Destroys every buffer. Teardown only: a buffer a queue may still be
    // reading must not be destroyed here.
    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (destroy_) {
            for (Slot& buffer : buffers_) destroy_(buffer.resource);
        }
        buffers_.clear();
        outstanding_ = 0;
    }

    // Advances the generation the releases of one recording are measured
    // against. One call per recording entry point.
    void BeginCall() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++call_;
    }

    ScratchLease<Res> Acquire(PoolUse use, uint64_t bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        const uint64_t completed = fence_completed_ ? fence_completed_() : 0;
        ScratchLease<Res> lease;
        lease.use = use;
        Slot* best = nullptr;
        for (Slot& buffer : buffers_) {
            if (!buffer.idle || buffer.use != use || buffer.bytes < bytes) continue;
            if (!Reusable(buffer, completed)) continue;
            if (best == nullptr || buffer.bytes < best->bytes) best = &buffer;
        }
        if (best != nullptr) {
            best->idle = false;
            lease.resource = best->resource;
            lease.bytes = best->bytes;
            RecordRtDiagnostics({.scratch_pool_reuses = 1});
        } else if (make_) {
            lease.resource = make_(use, bytes);
            if (lease.resource == nullptr) {
                return lease;
            }
            lease.bytes = bytes;
            buffers_.push_back(Slot{lease.resource, bytes, use, false, call_, 0, false});
            RecordRtDiagnostics({.scratch_pool_creates = 1});
        } else {
            return lease;
        }
        ++outstanding_;
        RecordRtDiagnostics({.scratch_pool_acquires = 1,
                             .scratch_pool_high_water = outstanding_});
        return lease;
    }

    // Gives a lease back. `fenced` says the queue the buffer was recorded for
    // has already been waited on, with `fence_value` the value that was
    // waited for; a caller-list recording releases unfenced and the
    // generation bound decides when the buffer is handed out again.
    void Release(ScratchLease<Res> lease, bool fenced, uint64_t fence_value) {
        if (lease.resource == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (Slot& buffer : buffers_) {
            if (buffer.idle || buffer.resource != lease.resource) continue;
            buffer.idle = true;
            buffer.released_call = call_;
            buffer.released_fence = fence_value;
            buffer.fenced = fenced;
            if (outstanding_ > 0) --outstanding_;
            break;
        }
        Trim();
    }

private:
    struct Slot {
        Res* resource = nullptr;
        uint64_t bytes = 0;
        PoolUse use = PoolUse::kBuildScratch;
        bool idle = false;
        uint64_t released_call = 0;
        uint64_t released_fence = 0;
        bool fenced = false;
    };

    bool Reusable(const Slot& buffer, uint64_t completed_fence) const {
        if (call_ - buffer.released_call >= kDeferredGenerations) return true;
        return buffer.fenced && buffer.released_fence != 0 &&
               completed_fence >= buffer.released_fence;
    }

    // Destroys idle buffers beyond the cap, oldest release first, and only
    // those a new build could already be handed - the same rule a reuse
    // follows, so a buffer a pending recording still reads is neither handed
    // out nor destroyed. Idle buffers that are not yet reusable stay: the
    // pool grows instead of dropping a buffer too early.
    void Trim() {
        for (;;) {
            size_t idle_count = 0;
            for (const Slot& buffer : buffers_) idle_count += buffer.idle ? 1u : 0u;
            if (idle_count <= kMaxIdleBuffers) {
                return;
            }
            const uint64_t completed = fence_completed_ ? fence_completed_() : 0;
            Slot* victim = nullptr;
            for (Slot& buffer : buffers_) {
                if (!buffer.idle || !Reusable(buffer, completed)) continue;
                if (victim == nullptr || buffer.released_call < victim->released_call) {
                    victim = &buffer;
                }
            }
            if (victim == nullptr) {
                return;
            }
            if (destroy_) destroy_(victim->resource);
            buffers_.erase(buffers_.begin() + (victim - buffers_.data()));
        }
    }

    std::mutex mutex_;
    std::vector<Slot> buffers_;
    uint64_t call_ = 0;
    uint64_t outstanding_ = 0;
    MakeFn make_;
    DestroyFn destroy_;
    FenceFn fence_completed_;
};

}  // namespace blackwall::bvh::rt
