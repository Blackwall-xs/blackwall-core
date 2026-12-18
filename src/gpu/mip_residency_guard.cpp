// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #686 - `MipResidencyGuard`: the in-place mip-residency guard for
// streamed textures. Device-free and portable: no graphics adapter, no WARP,
// no host API behind it.

#include "blackwall/gpu/mip_residency_guard.h"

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

}  // namespace blackwall::gpu
