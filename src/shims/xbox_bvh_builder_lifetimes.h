// Blackwall - experimental Xbox Series X|S (Scarlett / Gen 9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// i405: the generation lifetimes, publication and barrier order of the hardware
// DXR builder, kept free of the device so the ordering is unit-tested on its
// own (`tests/test_dxr_rt_cache.cpp`). The shim owns the resources and records
// the commands; this layer decides when a generation may replace another, when
// it becomes the published one, and which barriers a decode, build or copy
// phase records.
//
//   * `StructureGenerations` keeps every acceleration structure generation
//     immutable: a rebuild allocates a fresh result resource and never writes
//     over the published one, because GPU work recorded earlier may still be
//     reading it. A staged generation becomes the published one only once the
//     fence that gated it has signalled (the builder's own queue) or, for a
//     recording on the title's command list whose submission the builder
//     cannot see, at the end of the recording call with the generation it
//     replaces held for the same bounded number of further calls the shim
//     holds every other caller-list resource for. The live structures are
//     indexed by guest address behind a small direct-mapped live cache, so a
//     lookup is one cache probe and, only on a miss, one index lookup.
//   * `PlanBarriers` returns the barriers of one phase in recording order. The
//     shim and the GPU sanitizer both record from the plan, so a barrier sits
//     where the plan says, names the resource the phase wrote, and is never a
//     whole-GPU UAV barrier.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "xbox_bvh_builder_rt_cache.h"

namespace blackwall::bvh::rt {

// ---------------------------------------------------------------------------
// 1. Resource states and barrier plans
// ---------------------------------------------------------------------------
//
// The plan carries the host's D3D12_RESOURCE_STATES words as plain uint32_t so
// this header compiles without d3d12.h. The emitters keep the two spellings
// equal with static asserts where d3d12.h is included, and cast the words back.

namespace states {
inline constexpr uint32_t kCommon = 0x0u;
inline constexpr uint32_t kUnorderedAccess = 0x8u;
inline constexpr uint32_t kNonPixelShaderResource = 0x40u;
inline constexpr uint32_t kCopyDest = 0x400u;
inline constexpr uint32_t kCopySource = 0x800u;
inline constexpr uint32_t kRaytracingAccelerationStructure = 0x400000u;
inline constexpr uint32_t kGenericRead = 0xAC3u;
}  // namespace states


// The phases of one acceleration structure operation.
enum class BarrierPhase : uint8_t {
    // The geometry decode: the sanitize dispatch reading the title's geometry
    // and writing a decoded buffer a structure build then reads.
    kGeometryDecode = 0,
    // A structure build (bottom level or top level).
    kAccelerationBuild = 1,
    // A copy between structures: clone or compaction.
    kAccelerationCopy = 2,
    // A structure serialized into a blob.
    kAccelerationSerialize = 3,
    // A structure deserialized from a blob.
    kAccelerationDeserialize = 4,
};

// The resource a planned barrier names. A barrier of a phase is always scoped
// to one of these roles; the phase's emitter resolves the role to the one
// resource that phase wrote.
enum class BarrierTarget : uint8_t {
    kGeometrySource = 0,        // the title's geometry the decode reads
    kDecodedGeometry = 1,       // the decoded buffer the decode dispatch writes
    kStructureDestination = 2,  // the structure a build, copy or deserialize writes
    kSerializedBlob = 3,        // the buffer a serialize writes
    kCount = 4,
};

// One barrier of a phase. `after_commands` false means it is recorded before
// the phase's commands, true after them. Transitions carry their state pair; a
// UAV barrier carries only the target it drains.
struct PlannedBarrier {
    bool uav = false;
    BarrierTarget target = BarrierTarget::kStructureDestination;
    bool after_commands = true;
    uint32_t state_before = 0;
    uint32_t state_after = 0;
};

// The barriers of one phase, in recording order: every before-commands entry
// first, then every after-commands entry.
struct BarrierPlan {
    BarrierPhase phase = BarrierPhase::kAccelerationBuild;
    std::vector<PlannedBarrier> barriers;
};

// Plans the barriers of one phase.
//
// Decode: the source is read as a shader resource, so when `move_source` is
// set and the source is not already there it is transitioned into the read
// state before the dispatch and put back in `source_state` after it. The
// decoded buffer is written through a UAV, so a UAV barrier on it comes before
// its transition to the state a structure build reads.
//
// Build, copy and deserialize write a structure; serialize writes a blob. Each
// ends with one UAV barrier scoped to the resource it wrote, so the next
// build, copy or shader read sees the write and nothing else on the GPU is
// drained.
inline BarrierPlan PlanBarriers(BarrierPhase phase, bool move_source = false,
                                uint32_t source_state = states::kCommon) {
    BarrierPlan plan;
    plan.phase = phase;
    auto add_transition = [&plan](BarrierTarget target, bool after, uint32_t before,
                                  uint32_t after_state) {
        PlannedBarrier barrier;
        barrier.uav = false;
        barrier.target = target;
        barrier.after_commands = after;
        barrier.state_before = before;
        barrier.state_after = after_state;
        plan.barriers.push_back(barrier);
    };
    auto add_uav = [&plan](BarrierTarget target) {
        PlannedBarrier barrier;
        barrier.uav = true;
        barrier.target = target;
        barrier.after_commands = true;
        plan.barriers.push_back(barrier);
    };
    switch (phase) {
        case BarrierPhase::kGeometryDecode: {
            const bool move = move_source && source_state != states::kNonPixelShaderResource;
            if (move) {
                add_transition(BarrierTarget::kGeometrySource, false, source_state,
                               states::kNonPixelShaderResource);
            }
            add_uav(BarrierTarget::kDecodedGeometry);
            add_transition(BarrierTarget::kDecodedGeometry, true, states::kUnorderedAccess,
                           states::kNonPixelShaderResource);
            if (move) {
                add_transition(BarrierTarget::kGeometrySource, true,
                               states::kNonPixelShaderResource, source_state);
            }
            break;
        }
        case BarrierPhase::kAccelerationBuild:
        case BarrierPhase::kAccelerationCopy:
        case BarrierPhase::kAccelerationDeserialize:
            add_uav(BarrierTarget::kStructureDestination);
            break;
        case BarrierPhase::kAccelerationSerialize:
            add_uav(BarrierTarget::kSerializedBlob);
            break;
    }
    return plan;
}

// Whether a plan is scoped: every barrier names one target of the vocabulary,
// every transition actually changes state, and every UAV barrier sits after the
// commands that wrote its target. The emitters refuse a plan this rejects, so a
// whole-GPU UAV barrier or a barrier recorded before the write cannot come out
// of this layer.
inline bool PlanIsScoped(const BarrierPlan& plan) {
    for (const PlannedBarrier& barrier : plan.barriers) {
        const uint32_t target = static_cast<uint32_t>(barrier.target);
        if (target >= static_cast<uint32_t>(BarrierTarget::kCount)) {
            return false;
        }
        if (barrier.uav) {
            if (!barrier.after_commands) {
                return false;
            }
        } else if (barrier.state_before == barrier.state_after) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// 2. Fence-gated structure generations and the live structure index
// ---------------------------------------------------------------------------

// How many entries the direct-mapped live cache in front of the structure index
// holds. A lookup probes one slot; only a miss reads the index.
inline constexpr size_t kStructureCacheEntries = 16;

template <typename Res>
class StructureGenerations {
public:
    using DestroyFn = std::function<void(Res*)>;

    // One acceleration structure generation. Its `result` resource is written
    // once, by the build or copy recorded for it, and never written again.
    struct Generation {
        uint64_t guest_va = 0;
        Res* result = nullptr;
        uint64_t result_size = 0;
        bool built = false;          // its build completed (published generations)
        bool published = false;      // the generation the live index answers with
        bool on_caller_list = false; // recorded on the title's list, submitted by it
        uint64_t fence_value = 0;    // completion fence of its build, own queue only
    };

    StructureGenerations() = default;
    ~StructureGenerations() { Reset(); }
    StructureGenerations(const StructureGenerations&) = delete;
    StructureGenerations& operator=(const StructureGenerations&) = delete;

    void Configure(DestroyFn destroy) {
        std::lock_guard<std::mutex> lock(mutex_);
        destroy_ = std::move(destroy);
    }

    // Destroys every generation the store still holds. Teardown only: a retired
    // generation whose gate has not passed may still be read by the GPU.
    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (destroy_) {
            for (auto& entry : live_) destroy_(entry.second.result);
            for (const Generation& generation : staged_) destroy_(generation.result);
            for (const Retired& retired : retired_) destroy_(retired.resource);
        }
        live_.clear();
        latest_.clear();
        staged_.clear();
        retired_.clear();
        for (CacheEntry& entry : cache_) entry = CacheEntry{};
    }

    // Advances the retention counter the deferred releases are measured
    // against. One call per recording entry point, like the scratch pool.
    void BeginCall() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++call_;
        SweepLocked(0);
    }

    // The newest generation for a guest address: a staged one when the current
    // batch has staged one, else the published one. One live-cache probe
    // answers a repeated lookup; only a cache miss reads the index.
    bool Find(uint64_t guest_va, Generation* out) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return LookupLocked(guest_va, false, out);
    }

    // The published generation of a guest address, and only that one.
    bool FindLive(uint64_t guest_va, Generation* out) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return LookupLocked(guest_va, true, out);
    }

    // Stages a generation for publication. The store owns `result` from here;
    // the shim must not release it. The staged generation shadows the published
    // one for `Find` (a top level built later in the same batch has to see the
    // bottom level's new address) but not for `FindLive`.
    void Stage(uint64_t guest_va, Res* result, uint64_t result_size, bool on_caller_list) {
        if (result == nullptr) return;
        std::lock_guard<std::mutex> lock(mutex_);
        Generation generation;
        generation.guest_va = guest_va;
        generation.result = result;
        generation.result_size = result_size;
        generation.built = false;
        generation.published = false;
        generation.on_caller_list = on_caller_list;
        staged_.push_back(generation);
        latest_[guest_va] = generation;
        CachePutLocked(guest_va, generation);
        RecordRtDiagnostics({.structure_generations_staged = 1});
    }

    // Publishes every staged generation once the fence `fence_value` that gates
    // the submission has been reached (`completed_fence >= fence_value`).
    // Returns how many generations it published; zero when the fence has not
    // signalled yet and the staged generations keep waiting. The published
    // generation each one replaces is retired, and released here because the
    // queue that could still read it has passed its fence.
    size_t PublishFenced(uint64_t fence_value, uint64_t completed_fence) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (fence_value == 0 || completed_fence < fence_value) {
            return 0;
        }
        const size_t published = PublishLocked(false, fence_value);
        SweepLocked(completed_fence);
        return published;
    }

    // Publishes every staged generation recorded on the title's command list.
    // The builder never sees that list's fence, so the generation it replaces
    // is held for kDeferredGenerations complete further recording calls
    // instead, then released at the start of the recording call after them.
    size_t PublishDeferred() {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t published = PublishLocked(true, 0);
        SweepLocked(0);
        return published;
    }

    // Drops the staged generations without publishing them, for a submission
    // that failed. The published generations stay live.
    void AbandonStaged() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (staged_.empty()) return;
        size_t released = 0;
        for (const Generation& generation : staged_) {
            if (generation.result != nullptr && destroy_) {
                destroy_(generation.result);
                ++released;
            }
        }
        for (const Generation& generation : staged_) {
            const auto live = live_.find(generation.guest_va);
            if (live != live_.end()) {
                latest_[generation.guest_va] = live->second;
            } else {
                latest_.erase(generation.guest_va);
            }
            CacheRefreshLocked(generation.guest_va);
        }
        staged_.clear();
        if (released != 0) {
            RecordRtDiagnostics({.structure_generations_released = released});
        }
    }

    // Retires the generation of `guest_va`: a generation built on the title's
    // list is held for the deferred bound, one built on the builder's own queue
    // is released as soon as `completed_fence` passes its build. Returns
    // whether the address named a generation.
    bool Discard(uint64_t guest_va, uint64_t completed_fence) {
        std::lock_guard<std::mutex> lock(mutex_);
        bool found = false;
        auto live = live_.find(guest_va);
        if (live != live_.end()) {
            RetireLocked(live->second, live->second.on_caller_list,
                         live->second.fence_value);
            live_.erase(live);
            found = true;
        }
        for (auto it = staged_.begin(); it != staged_.end();) {
            if (it->guest_va == guest_va) {
                RetireLocked(*it, it->on_caller_list, it->fence_value);
                it = staged_.erase(it);
            } else {
                ++it;
            }
        }
        latest_.erase(guest_va);
        CacheEntry& slot = cache_[SlotFor(guest_va)];
        if (slot.valid && slot.guest_va == guest_va) slot.valid = false;
        SweepLocked(completed_fence);
        return found;
    }

    size_t live_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return live_.size();
    }
    size_t staged_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return staged_.size();
    }
    size_t retired_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return retired_.size();
    }

    // The slot a guest address hashes to in the live cache. Exposed so a test
    // can pick addresses that collide and prove the eviction path.
    static size_t CacheSlotFor(uint64_t guest_va) {
        return static_cast<size_t>((guest_va >> 4) & (kStructureCacheEntries - 1));
    }

private:
    struct CacheEntry {
        bool valid = false;
        uint64_t guest_va = 0;
        Generation generation;
    };
    struct Retired {
        Res* resource = nullptr;
        bool on_caller_list = false;
        uint64_t fence_value = 0;
        uint64_t release_call = 0;
    };

    static size_t SlotFor(uint64_t guest_va) { return CacheSlotFor(guest_va); }

    void CachePutLocked(uint64_t guest_va, const Generation& generation) {
        CacheEntry& slot = cache_[SlotFor(guest_va)];
        slot.valid = true;
        slot.guest_va = guest_va;
        slot.generation = generation;
    }

    void CacheRefreshLocked(uint64_t guest_va) {
        const auto newest = latest_.find(guest_va);
        if (newest != latest_.end()) {
            CachePutLocked(guest_va, newest->second);
            return;
        }
        CacheEntry& slot = cache_[SlotFor(guest_va)];
        if (slot.valid && slot.guest_va == guest_va) slot.valid = false;
    }

    // One probe of the direct-mapped cache, then the index on a miss.
    bool LookupLocked(uint64_t guest_va, bool live_only, Generation* out) const {
        CacheEntry& slot = cache_[SlotFor(guest_va)];
        if (slot.valid && slot.guest_va == guest_va &&
            (!live_only || slot.generation.published)) {
            RecordRtDiagnostics({.structure_index_cache_hits = 1});
            if (out != nullptr) *out = slot.generation;
            return true;
        }
        const auto newest = latest_.find(guest_va);
        if (newest == latest_.end()) {
            RecordRtDiagnostics({.structure_index_probes = 1});
            return false;
        }
        if (!live_only || newest->second.published) {
            RecordRtDiagnostics({.structure_index_probes = 1});
            slot.valid = true;
            slot.guest_va = guest_va;
            slot.generation = newest->second;
            if (out != nullptr) *out = newest->second;
            return true;
        }
        // A staged generation shadows the published one in the cache; a
        // live-only query asks the published index instead.
        const auto live = live_.find(guest_va);
        RecordRtDiagnostics({.structure_index_probes = 1});
        if (live == live_.end()) return false;
        if (out != nullptr) *out = live->second;
        return true;
    }

    void RetireLocked(const Generation& generation, bool deferred, uint64_t gate_fence) {
        if (generation.result == nullptr) return;
        Retired retired;
        retired.resource = generation.result;
        // A generation recorded on the caller's list, or one with no fence of
        // its own yet, is held for the deferred bound rather than released on
        // a fence that does not cover the title's submission.
        retired.on_caller_list = deferred || generation.on_caller_list || gate_fence == 0;
        retired.fence_value = retired.on_caller_list ? 0 : gate_fence;
        retired.release_call = call_;
        retired_.push_back(retired);
        RecordRtDiagnostics({.structure_generations_retired = 1});
    }

    size_t PublishLocked(bool deferred, uint64_t fence_value) {
        if (staged_.empty()) return 0;
        size_t published = 0;
        for (Generation& generation : staged_) {
            generation.built = true;
            generation.published = true;
            generation.on_caller_list = deferred;
            generation.fence_value = deferred ? 0 : fence_value;
            const auto previous = live_.find(generation.guest_va);
            if (previous != live_.end()) {
                RetireLocked(previous->second, deferred, fence_value);
            }
            live_[generation.guest_va] = generation;
            latest_[generation.guest_va] = generation;
            CachePutLocked(generation.guest_va, generation);
            ++published;
        }
        staged_.clear();
        RtDiagnostics delta;
        delta.structure_generations_published = published;
        delta.structure_publication_batches = 1;
        RecordRtDiagnostics(delta);
        return published;
    }

    void SweepLocked(uint64_t completed_fence) {
        size_t released = 0;
        for (auto it = retired_.begin(); it != retired_.end();) {
            // A caller-list generation is held for kDeferredGenerations complete
            // further recording calls and released at BeginCall of the call after
            // them (call_ - release_call == kDeferredGenerations + 1).
            const bool ready = it->on_caller_list
                                   ? (call_ - it->release_call > kDeferredGenerations)
                                   : (it->fence_value != 0 && completed_fence >= it->fence_value);
            if (!ready) {
                ++it;
                continue;
            }
            if (destroy_) destroy_(it->resource);
            ++released;
            it = retired_.erase(it);
        }
        if (released != 0) {
            RecordRtDiagnostics({.structure_generations_released = released});
        }
    }

    mutable std::mutex mutex_;
    DestroyFn destroy_;
    std::unordered_map<uint64_t, Generation> live_;
    std::unordered_map<uint64_t, Generation> latest_;
    std::vector<Generation> staged_;
    std::vector<Retired> retired_;
    mutable CacheEntry cache_[kStructureCacheEntries];
    uint64_t call_ = 0;
};

}  // namespace blackwall::bvh::rt
