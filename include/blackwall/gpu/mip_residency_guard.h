// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #686 - the in-place mip-residency guard for streamed textures.
//
// A streamed texture is resident over a range of mip levels at a time. The
// guard tracks, per tracked texture, the resident range (`min_mip` /
// `mip_count`), the allocation behind every resident mip and the generation
// of the active chain. It is a decision layer over plain values: no device,
// no title and no guest offset, driven by an injected allocator hook.
//
// Promotion is two-phase. Every mip of the target range is allocated through
// the allocator hook into a staging chain while the active chain is left
// untouched. Only when every allocation succeeded does the guard swap the
// staged chain in as the active one and release the previous chain through
// the release hook. When any allocation fails (VRAM OOM), every staged
// allocation is released and the previous resident mip chain keeps its
// range, its handles, its bytes and its generation; nothing of the failed
// attempt stays behind.
//
// A demotion narrows the resident range in place. The mips outside the target
// range are released and the retained mips keep their handles, so a demotion
// allocates nothing.
//
// The guard is not internally synchronized: one guard serves one streaming
// lane and the caller serializes.
//
// Issue #764 wires the guard into the shim's streamed texture residency path
// behind the class B switch BLACKWALL_MIP_RESIDENCY_GUARD: `StreamedMipResidency`
// keeps one guard per tracked streamed texture, binds the host allocator hook
// the shim provides and routes every promotion and demotion of a streamed
// texture's resident mip range through it. With the switch off nothing is
// tracked, no hook is called and the residency path is unchanged.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::gpu {

// The deepest mip chain a tracked texture may carry. A Direct3D texture tops
// out far below this, and the bound keeps every range addition overflow-free.
inline constexpr uint32_t kMaxMipLevels = 32;

// A contiguous resident mip range: mips `[min_mip, min_mip + mip_count)`.
struct MipRange {
    uint32_t min_mip = 0;
    uint32_t mip_count = 0;
};

// One mip level's allocation: the mip index, its byte footprint and the opaque
// resource and view handles the allocator hook returned for it.
struct MipLevelAllocation {
    uint32_t mip = 0;
    uint64_t bytes = 0;
    uint64_t resource_id = 0;
    uint64_t view_id = 0;
};

// What the guard asks the allocator hook for while preparing a promotion.
struct MipAllocationRequest {
    uint64_t texture_id = 0;
    uint32_t mip = 0;
    uint32_t mip_levels = 0;
    uint64_t bytes = 0;
};

// The allocator hook's answer. `ok` false is an allocation failure (VRAM OOM);
// an `ok` answer with a zero resource or view handle is treated as a malformed
// answer and fails the promotion the same way.
struct MipAllocationResult {
    bool ok = false;
    uint64_t resource_id = 0;
    uint64_t view_id = 0;
};

// Allocates one mip level for the staging chain. Must not call back into the
// guard.
using MipAllocatorFn = std::function<MipAllocationResult(const MipAllocationRequest& request)>;

// Releases one mip level the guard no longer references: a staged allocation
// rolled back after a failed promotion, the previous chain released after a
// committed swap, a demoted mip or a texture released by UntrackTexture. Must
// not call back into the guard.
using MipReleaseFn =
    std::function<void(uint64_t texture_id, const MipLevelAllocation& allocation)>;

// The active state of one tracked texture.
struct MipResidencySnapshot {
    uint64_t texture_id = 0;
    uint32_t mip_levels = 0;
    uint32_t min_mip = 0;
    uint32_t mip_count = 0;
    uint64_t generation = 0;
    // One entry per resident mip, ascending by mip, `mip_count` entries.
    std::vector<MipLevelAllocation> resident;
};

struct MipResidencyStats {
    uint64_t promotions = 0;
    uint64_t demotions = 0;
    uint64_t no_op_requests = 0;
    // Allocations the allocator hook returned ok and non-zero handles for.
    uint64_t allocations = 0;
    // Allocations the hook refused or answered malformed.
    uint64_t allocation_failures = 0;
    uint64_t rollbacks = 0;
    uint64_t rolled_back_allocations = 0;
    // Mips released from a committed chain (after a swap, a demotion or an
    // UntrackTexture). Rolled-back staged allocations are counted in
    // `rolled_back_allocations` instead.
    uint64_t released_mips = 0;
    uint64_t invalid_requests = 0;
};

class MipResidencyGuard {
public:
    MipResidencyGuard() = default;

    // Binds the allocator and release hooks. A null allocator or a null release
    // callback unbinds both hooks, and every later request that needs them
    // fails closed with no state change.
    void SetAllocator(MipAllocatorFn allocate, MipReleaseFn release);

    // Registers a streamed texture. `mip_bytes[i]` is the footprint of mip
    // level `i`, index 0 being the finest mip. Answers InvalidArgument for a
    // zero texture id, an empty or over-deep footprint list, a zero-byte level
    // or an id already tracked. A newly tracked texture has no resident mips.
    Status TrackTexture(uint64_t texture_id, const std::vector<uint64_t>& mip_bytes);

    // Forgets a texture, releasing every resident mip through the release
    // hook. Answers NotFound for an unknown id, and InvalidArgument without
    // changing anything when the texture still has resident mips and no
    // release hook is bound.
    Status UntrackTexture(uint64_t texture_id);

    // Requests `target` as the resident range of a texture.
    //
    //  * NotFound or InvalidArgument, with no state change and no hook call:
    //    an unknown texture, a zero mip count, a range that starts at or past
    //    the texture's mip levels or ends past them, or a promotion with no
    //    allocator hook bound.
    //  * The range already resident: Ok, no allocation and no release.
    //  * A target that adds any mip not currently resident: two-phase
    //    promotion. Every mip of the target range is allocated into staging
    //    through the allocator hook. When all succeed, the staged chain is
    //    swapped in, the previous chain is released and the generation moves
    //    on. On the first failure every staged allocation is released and the
    //    previous chain stays exactly as it was; answers OutOfMemory when the
    //    hook refused the allocation, or InvalidArgument when the hook answered
    //    a zero resource or view handle.
    //  * A strict subset of the resident range: refused with InvalidArgument;
    //    use Demote.
    Status Promote(uint64_t texture_id, MipRange target);

    // Requests `target` as the resident range of a texture.
    //
    //  * NotFound or InvalidArgument, with no state change and no hook call:
    //    an unknown texture, an invalid range, a texture with no resident mips
    //    (nothing to demote), a target that adds any mip not resident (use
    //    Promote), or a demotion with no release hook bound.
    //  * The range already resident: Ok, no allocation and no release.
    //  * A strict subset of the resident range: the mips that leave the range
    //    are released through the release hook, the retained mips keep their
    //    handles and bytes, the range is updated and the generation moves on.
    //    A demotion makes no allocation.
    Status Demote(uint64_t texture_id, MipRange target);

    // Copies the active state of one tracked texture into `out`. Read-only: it
    // touches no counter and no hook. Answers NotFound for an unknown texture
    // and InvalidArgument for a null `out`.
    Status Snapshot(uint64_t texture_id, MipResidencySnapshot* out) const;

    size_t TextureCount() const noexcept { return textures_.size(); }
    MipResidencyStats GetStats() const noexcept { return stats_; }

private:
    struct Texture {
        uint32_t mip_levels = 0;
        std::vector<uint64_t> mip_bytes;
        uint32_t min_mip = 0;
        uint32_t mip_count = 0;
        uint64_t generation = 0;
        std::vector<MipLevelAllocation> resident;
    };

    void RollbackStaged(uint64_t texture_id, std::vector<MipLevelAllocation>& staged);

    MipAllocatorFn allocate_;
    MipReleaseFn release_;
    std::unordered_map<uint64_t, Texture> textures_;
    MipResidencyStats stats_{};
};

// ---------------------------------------------------------------------------
// Issue #764 - the streamed texture mip-residency wiring
// ---------------------------------------------------------------------------

// The variable that arms the wiring. Read fresh on every residency decision.
inline constexpr const char* kMipResidencyGuardEnvVar = "BLACKWALL_MIP_RESIDENCY_GUARD";

// Opt-in: only the exact string "1" arms the wiring. Absent, empty, "0",
// "true", "on", " 1", "11" and anything else leave the residency path as it
// was before the wiring existed.
bool MipResidencyGuardSwitchIsOn(const char* value) noexcept;

// The same question against kMipResidencyGuardEnvVar, read fresh on every call
// so a test can flip it in its own process.
bool MipResidencyGuardEnabled() noexcept;

// The counters the wiring keeps. `promotions` counts committed two-phase
// promotions, `demotions` counts committed in-place demotions, `oom_refusals`
// counts promotions the host allocator refused (the previous chain kept), and
// `invalid_refusals` counts malformed requests and failed-closed promotions.
struct MipResidencyCounters {
    uint64_t promotions = 0;
    uint64_t demotions = 0;
    uint64_t oom_refusals = 0;
    uint64_t invalid_refusals = 0;
};

enum class MipResidencyOutcome : uint8_t {
    kAdmitted = 0,            // the requested mips are resident; the caller proceeds
    kRefusedOutOfMemory = 1,  // promotion refused; the previous resident mips stay
    kRefusedInvalid = 2,      // malformed request or failed-closed promotion
    kDisabled = 3,            // switch off; the residency path is unchanged
};

// What the wiring decided for one streamed texture's residency request.
struct MipResidencyDecision {
    MipResidencyOutcome outcome = MipResidencyOutcome::kDisabled;
    // The resident range after the request; a zero mip count means nothing is
    // resident.
    MipRange resident{};
    bool promoted = false;
    bool demoted = false;
};

// One MipResidencyGuard per tracked streamed texture. The caller binds the
// host allocator hook (a host mip resource per promoted mip) and the release
// hook once; the class serializes its own calls. Not limited to the shim: the
// switch, the request decision and the counters are plain values so the whole
// wiring is testable without a device.
class StreamedMipResidency {
public:
    // Binds the host allocator and release hooks used by every tracked guard.
    // A null allocator or release callback unbinds them, and a later promotion
    // fails closed with no state change. Unbind only with nothing resident, or
    // the resident mips are no longer released by this wiring.
    void SetHostAllocator(MipAllocatorFn allocate, MipReleaseFn release);

    // Reads the switch fresh. A switch edge releases and forgets every tracked
    // texture through the bound hooks; the counters stay cumulative.
    bool ObserveSwitch() noexcept;
    bool Enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }

    // The residency decision for one streamed texture: the mips `dirty_mips`
    // are about to be written and must be resident. `mip_bytes[i]` is the
    // footprint of mip level i. With the switch off answers kDisabled and
    // changes nothing.
    //
    // The first request tracks the texture. The requested range is the hull of
    // `dirty_mips`; unless `allow_demote`, the resident range is hulled in as
    // well so a write never narrows the chain. A target that adds any mip is
    // promoted through the guard's two-phase promoter: when the host allocator
    // fails, every staged allocation is released, the previous resident chain
    // keeps its range, handles, bytes and generation, kRefusedOutOfMemory is
    // counted and answered. With `allow_demote`, a strict subset of the
    // resident range is demoted in place and counted. A range already resident
    // is an un-counted no-op that answers kAdmitted.
    MipResidencyDecision RequestResidency(uint64_t texture_id,
                                          const std::vector<uint64_t>& mip_bytes,
                                          const std::vector<uint32_t>& dirty_mips,
                                          bool allow_demote);

    // Forgets a texture, releasing every resident mip through the release hook
    // and keeping the counters. Answers false for an unknown texture or while
    // the switch is off.
    bool ForgetTexture(uint64_t texture_id);

    // The resident range of one tracked texture; false when the texture is not
    // tracked or the switch is off. Read-only: no counter and no hook.
    bool ResidentRange(uint64_t texture_id, MipRange* out) const;

    size_t TrackedTextureCount() const;
    MipResidencyCounters GetCounters() const;

private:
    struct TrackedTexture {
        MipResidencyGuard guard;
        std::vector<uint64_t> mip_bytes;
        MipRange resident{};
    };

    bool ObserveSwitchLocked() noexcept;
    void ResetLocked();

    mutable std::mutex mutex_;
    std::atomic<bool> enabled_{false};
    MipAllocatorFn allocate_;
    MipReleaseFn release_;
    std::unordered_map<uint64_t, TrackedTexture> textures_;
    MipResidencyCounters counters_{};
};

}  // namespace blackwall::gpu
