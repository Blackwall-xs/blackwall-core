// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #686 - `MipResidencyGuard`: the in-place mip-residency guard for
// streamed textures. Device-free and portable: no graphics adapter, no WARP,
// no host API behind it.

#include "blackwall/gpu/mip_residency_guard.h"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <utility>

namespace blackwall::gpu {
namespace {

bool RangeIsValid(MipRange range, uint32_t mip_levels) noexcept {
    if (range.mip_count == 0) {
        return false;
    }
    if (range.min_mip >= mip_levels) {
        return false;
    }
    return range.mip_count <= mip_levels - range.min_mip;
}

}  // namespace

void MipResidencyGuard::SetAllocator(MipAllocatorFn allocate, MipReleaseFn release) {
    if (!allocate || !release) {
        allocate_ = nullptr;
        release_ = nullptr;
        return;
    }
    allocate_ = std::move(allocate);
    release_ = std::move(release);
}

Status MipResidencyGuard::TrackTexture(uint64_t texture_id,
                                       const std::vector<uint64_t>& mip_bytes) {
    if (texture_id == 0) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument, "TrackTexture: texture id is zero");
    }
    if (mip_bytes.empty() || mip_bytes.size() > kMaxMipLevels) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "TrackTexture: mip level count is outside 1..32");
    }
    for (uint64_t bytes : mip_bytes) {
        if (bytes == 0) {
            stats_.invalid_requests += 1;
            return Status::Error(StatusCode::InvalidArgument,
                                 "TrackTexture: a mip level has zero bytes");
        }
    }
    if (textures_.find(texture_id) != textures_.end()) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "TrackTexture: texture id is already tracked");
    }
    Texture texture;
    texture.mip_levels = static_cast<uint32_t>(mip_bytes.size());
    texture.mip_bytes = mip_bytes;
    textures_.emplace(texture_id, std::move(texture));
    return Status::Ok();
}

Status MipResidencyGuard::UntrackTexture(uint64_t texture_id) {
    auto it = textures_.find(texture_id);
    if (it == textures_.end()) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::NotFound, "UntrackTexture: texture is not tracked");
    }
    if (!it->second.resident.empty() && !release_) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "UntrackTexture: no release hook is bound");
    }
    if (release_) {
        for (const MipLevelAllocation& allocation : it->second.resident) {
            release_(texture_id, allocation);
            stats_.released_mips += 1;
        }
    }
    textures_.erase(it);
    return Status::Ok();
}

void MipResidencyGuard::RollbackStaged(uint64_t texture_id,
                                       std::vector<MipLevelAllocation>& staged) {
    for (auto it = staged.rbegin(); it != staged.rend(); ++it) {
        release_(texture_id, *it);
        stats_.rolled_back_allocations += 1;
    }
    staged.clear();
    stats_.rollbacks += 1;
}

Status MipResidencyGuard::Promote(uint64_t texture_id, MipRange target) {
    auto it = textures_.find(texture_id);
    if (it == textures_.end()) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::NotFound, "Promote: texture is not tracked");
    }
    Texture& texture = it->second;
    if (!RangeIsValid(target, texture.mip_levels)) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "Promote: target mip range is out of bounds");
    }
    if (texture.mip_count != 0 && target.min_mip == texture.min_mip &&
        target.mip_count == texture.mip_count) {
        stats_.no_op_requests += 1;
        return Status::Ok();
    }
    const uint32_t current_end = texture.min_mip + texture.mip_count;
    const uint32_t target_end = target.min_mip + target.mip_count;
    const bool is_subset = texture.mip_count != 0 && target.min_mip >= texture.min_mip &&
                           target_end <= current_end;
    if (is_subset) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "Promote: target mip range is smaller than the resident range");
    }
    if (!allocate_ || !release_) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "Promote: no allocator hook is bound");
    }

    std::vector<MipLevelAllocation> staged;
    staged.reserve(target.mip_count);
    for (uint32_t offset = 0; offset < target.mip_count; ++offset) {
        const uint32_t mip = target.min_mip + offset;
        MipAllocationRequest request;
        request.texture_id = texture_id;
        request.mip = mip;
        request.mip_levels = texture.mip_levels;
        request.bytes = texture.mip_bytes[mip];
        const MipAllocationResult result = allocate_(request);
        if (!result.ok) {
            stats_.allocation_failures += 1;
            RollbackStaged(texture_id, staged);
            return Status::Error(StatusCode::OutOfMemory, "Promote: mip allocation failed");
        }
        if (result.resource_id == 0 || result.view_id == 0) {
            stats_.allocation_failures += 1;
            RollbackStaged(texture_id, staged);
            return Status::Error(StatusCode::InvalidArgument,
                                 "Promote: allocator answered no resource or view handle");
        }
        MipLevelAllocation allocation;
        allocation.mip = mip;
        allocation.bytes = request.bytes;
        allocation.resource_id = result.resource_id;
        allocation.view_id = result.view_id;
        staged.push_back(allocation);
        stats_.allocations += 1;
    }

    // Commit: swap the staged chain in and only then release the previous one.
    std::vector<MipLevelAllocation> previous = std::move(texture.resident);
    texture.resident = std::move(staged);
    texture.min_mip = target.min_mip;
    texture.mip_count = target.mip_count;
    texture.generation += 1;
    for (const MipLevelAllocation& allocation : previous) {
        release_(texture_id, allocation);
        stats_.released_mips += 1;
    }
    stats_.promotions += 1;
    return Status::Ok();
}

Status MipResidencyGuard::Demote(uint64_t texture_id, MipRange target) {
    auto it = textures_.find(texture_id);
    if (it == textures_.end()) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::NotFound, "Demote: texture is not tracked");
    }
    Texture& texture = it->second;
    if (!RangeIsValid(target, texture.mip_levels)) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "Demote: target mip range is out of bounds");
    }
    if (texture.mip_count == 0) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "Demote: texture has no resident mip chain");
    }
    if (target.min_mip == texture.min_mip && target.mip_count == texture.mip_count) {
        stats_.no_op_requests += 1;
        return Status::Ok();
    }
    const uint32_t current_end = texture.min_mip + texture.mip_count;
    const uint32_t target_end = target.min_mip + target.mip_count;
    const bool is_subset =
        target.min_mip >= texture.min_mip && target_end <= current_end;
    if (!is_subset) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "Demote: target mip range adds mip levels, use Promote");
    }
    if (!release_) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "Demote: no release hook is bound");
    }

    std::vector<MipLevelAllocation> kept;
    kept.reserve(target.mip_count);
    for (const MipLevelAllocation& allocation : texture.resident) {
        if (allocation.mip >= target.min_mip && allocation.mip < target_end) {
            kept.push_back(allocation);
        } else {
            release_(texture_id, allocation);
            stats_.released_mips += 1;
        }
    }
    texture.resident = std::move(kept);
    texture.min_mip = target.min_mip;
    texture.mip_count = target.mip_count;
    texture.generation += 1;
    stats_.demotions += 1;
    return Status::Ok();
}

Status MipResidencyGuard::Snapshot(uint64_t texture_id, MipResidencySnapshot* out) const {
    if (out == nullptr) {
        return Status::Error(StatusCode::InvalidArgument, "Snapshot: out parameter is null");
    }
    auto it = textures_.find(texture_id);
    if (it == textures_.end()) {
        return Status::Error(StatusCode::NotFound, "Snapshot: texture is not tracked");
    }
    const Texture& texture = it->second;
    out->texture_id = texture_id;
    out->mip_levels = texture.mip_levels;
    out->min_mip = texture.min_mip;
    out->mip_count = texture.mip_count;
    out->generation = texture.generation;
    out->resident = texture.resident;
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// Issue #764 - the streamed texture mip-residency wiring
// ---------------------------------------------------------------------------

bool MipResidencyGuardSwitchIsOn(const char* value) noexcept {
    // Opt-in: the one exact value "1" arms the wiring.
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool MipResidencyGuardEnabled() noexcept {
    // Read on every call rather than cached: a test that flips the variable in
    // its own process must see the flip.
#if defined(_MSC_VER)
    char* value = nullptr;
    size_t value_bytes = 0;
    if (_dupenv_s(&value, &value_bytes, kMipResidencyGuardEnvVar) != 0) {
        value = nullptr;
    }
    const bool enabled = MipResidencyGuardSwitchIsOn(value);
    std::free(value);
    return enabled;
#else
    return MipResidencyGuardSwitchIsOn(std::getenv(kMipResidencyGuardEnvVar));
#endif
}

void StreamedMipResidency::SetHostAllocator(MipAllocatorFn allocate, MipReleaseFn release) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!allocate || !release) {
        allocate_ = nullptr;
        release_ = nullptr;
    } else {
        allocate_ = std::move(allocate);
        release_ = std::move(release);
    }
    // Every tracked guard follows the binding, so unbinding fails closed for
    // the textures already tracked too.
    for (auto& entry : textures_) {
        entry.second.guard.SetAllocator(allocate_, release_);
    }
}

bool StreamedMipResidency::ObserveSwitchLocked() noexcept {
    const bool enabled = MipResidencyGuardEnabled();
    if (enabled != enabled_.load(std::memory_order_acquire)) {
        // A switch edge forgets everything the other side tracked, releasing
        // every resident mip through the bound hook. The counters stay.
        ResetLocked();
        enabled_.store(enabled, std::memory_order_release);
    }
    return enabled;
}

bool StreamedMipResidency::ObserveSwitch() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return ObserveSwitchLocked();
}

void StreamedMipResidency::ResetLocked() {
    for (auto& entry : textures_) {
        (void)entry.second.guard.UntrackTexture(entry.first);
    }
    textures_.clear();
}

MipResidencyDecision StreamedMipResidency::RequestResidency(
    uint64_t texture_id, const std::vector<uint64_t>& mip_bytes,
    const std::vector<uint32_t>& dirty_mips, bool allow_demote) {
    std::lock_guard<std::mutex> lock(mutex_);
    MipResidencyDecision decision;
    if (!ObserveSwitchLocked()) {
        decision.outcome = MipResidencyOutcome::kDisabled;
        return decision;
    }
    const auto refuse_invalid = [this, &decision]() {
        counters_.invalid_refusals += 1;
        decision.outcome = MipResidencyOutcome::kRefusedInvalid;
        return decision;
    };
    if (texture_id == 0 || mip_bytes.empty() || mip_bytes.size() > kMaxMipLevels ||
        dirty_mips.empty()) {
        return refuse_invalid();
    }
    for (const uint64_t bytes : mip_bytes) {
        if (bytes == 0) {
            return refuse_invalid();
        }
    }
    // The hull of the mips the write needs resident.
    uint32_t low = dirty_mips[0];
    uint32_t high = dirty_mips[0];
    for (const uint32_t mip : dirty_mips) {
        if (mip >= mip_bytes.size()) {
            return refuse_invalid();
        }
        low = std::min(low, mip);
        high = std::max(high, mip);
    }
    auto it = textures_.find(texture_id);
    if (it == textures_.end()) {
        TrackedTexture tracked;
        tracked.guard.SetAllocator(allocate_, release_);
        const Status tracked_status = tracked.guard.TrackTexture(texture_id, mip_bytes);
        if (!tracked_status.ok()) {
            return refuse_invalid();
        }
        tracked.mip_bytes = mip_bytes;
        it = textures_.emplace(texture_id, std::move(tracked)).first;
    } else if (it->second.mip_bytes != mip_bytes) {
        // The footprint of a tracked texture never changes.
        return refuse_invalid();
    }
    TrackedTexture& tracked = it->second;
    MipRange target{low, high - low + 1u};
    if (!allow_demote && tracked.resident.mip_count != 0) {
        const uint32_t resident_end = tracked.resident.min_mip + tracked.resident.mip_count;
        const uint32_t target_end = target.min_mip + target.mip_count;
        target.min_mip = std::min(target.min_mip, tracked.resident.min_mip);
        target.mip_count = std::max(target_end, resident_end) - target.min_mip;
    }
    decision.resident = tracked.resident;
    if (tracked.resident.mip_count != 0 && tracked.resident.min_mip == target.min_mip &&
        tracked.resident.mip_count == target.mip_count) {
        decision.outcome = MipResidencyOutcome::kAdmitted;
        return decision;
    }
    const uint32_t resident_end = tracked.resident.min_mip + tracked.resident.mip_count;
    const uint32_t target_end = target.min_mip + target.mip_count;
    const bool is_subset = tracked.resident.mip_count != 0 &&
                           target.min_mip >= tracked.resident.min_mip &&
                           target_end <= resident_end;
    if (is_subset) {
        const Status status = tracked.guard.Demote(texture_id, target);
        if (!status.ok()) {
            return refuse_invalid();
        }
        tracked.resident = target;
        decision.resident = target;
        decision.demoted = true;
        decision.outcome = MipResidencyOutcome::kAdmitted;
        counters_.demotions += 1;
        return decision;
    }
    const Status status = tracked.guard.Promote(texture_id, target);
    if (status.ok()) {
        tracked.resident = target;
        decision.resident = target;
        decision.promoted = true;
        decision.outcome = MipResidencyOutcome::kAdmitted;
        counters_.promotions += 1;
        return decision;
    }
    // The guard left the previous chain whole: every staged allocation was
    // released and the resident range, handles and bytes did not move.
    if (status.code == StatusCode::OutOfMemory) {
        counters_.oom_refusals += 1;
        decision.outcome = MipResidencyOutcome::kRefusedOutOfMemory;
    } else {
        counters_.invalid_refusals += 1;
        decision.outcome = MipResidencyOutcome::kRefusedInvalid;
    }
    decision.resident = tracked.resident;
    return decision;
}

bool StreamedMipResidency::ForgetTexture(uint64_t texture_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ObserveSwitchLocked()) {
        return false;
    }
    const auto it = textures_.find(texture_id);
    if (it == textures_.end()) {
        return false;
    }
    const Status status = it->second.guard.UntrackTexture(texture_id);
    textures_.erase(it);
    return status.ok();
}

bool StreamedMipResidency::ResidentRange(uint64_t texture_id, MipRange* out) const {
    if (out == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled_.load(std::memory_order_acquire)) {
        return false;
    }
    const auto it = textures_.find(texture_id);
    if (it == textures_.end()) {
        return false;
    }
    *out = it->second.resident;
    return true;
}

size_t StreamedMipResidency::TrackedTextureCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return textures_.size();
}

MipResidencyCounters StreamedMipResidency::GetCounters() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return counters_;
}

}  // namespace blackwall::gpu
