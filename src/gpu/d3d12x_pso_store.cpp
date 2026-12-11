// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/d3d12x_pso_store.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace blackwall::gpu::d3d12x {

namespace {

// FNV-1a over bytes, the hash the deduplication keys on. A 64-bit hash of
// shader bytes is not a guarantee, and nothing here treats it as one: a
// collision costs a duplicate blob in the store, never a wrong blob, because
// every retained blob is also compared byte for byte before it is shared.
std::uint64_t HashBytes(const void* data, size_t bytes) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    std::uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < bytes; ++i) {
        hash ^= p[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

}  // namespace

Status GraphicsPsoStore::Retain(const void* descriptor, size_t descriptor_bytes,
                                const std::vector<std::pair<const void*, size_t>>& shader_blobs,
                                std::uint32_t* out_id) {
    if (out_id) {
        *out_id = 0;
    }
    // Device creation is free-threaded, so the store's vectors are guarded:
    // two states built together must not grow the same vectors.
    std::lock_guard<std::mutex> lock(mutex_);
    if (!descriptor || descriptor_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A state with no description cannot be retained");
    }
    if (shader_blobs.size() > kGraphicsShaderStageCount) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A graphics state names at most five shader stages");
    }

    // The blobs first, so the descriptor's digest names the blobs it shares.
    std::uint32_t blob_ids[kGraphicsShaderStageCount] = {};
    std::uint64_t blob_hashes[kGraphicsShaderStageCount] = {};
    for (size_t stage = 0; stage < shader_blobs.size(); ++stage) {
        const void* bytes = shader_blobs[stage].first;
        const size_t size = shader_blobs[stage].second;
        if (!bytes || size == 0) {
            continue;
        }
        const std::uint64_t hash = HashBytes(bytes, size);
        std::uint32_t id = 0;
        for (size_t i = 0; i < blobs_.size(); ++i) {
            // Hash first, bytes second: a blob is shared only when the bytes
            // are equal, so a hash collision can never hand one stage's
            // program to another.
            if (blobs_[i].hash == hash && blobs_[i].bytes.size() == size &&
                std::memcmp(blobs_[i].bytes.data(), bytes, size) == 0) {
                id = static_cast<std::uint32_t>(i + 1);
                break;
            }
        }
        if (id == 0) {
            Blob blob;
            blob.hash = hash;
            blob.bytes.assign(static_cast<const std::uint8_t*>(bytes),
                              static_cast<const std::uint8_t*>(bytes) + size);
            blobs_.push_back(std::move(blob));
            id = static_cast<std::uint32_t>(blobs_.size());
        }
        blob_ids[stage] = id;
        blob_hashes[stage] = hash;
    }

    // The descriptor's digest: its own bytes plus the blob hashes it names.
    std::uint64_t digest = HashBytes(descriptor, descriptor_bytes);
    for (const std::uint64_t hash : blob_hashes) {
        digest = (digest ^ hash) * 1099511628211ull;
    }
    digest ^= static_cast<std::uint64_t>(descriptor_bytes) * 0x9E3779B97F4A7C15ull;

    for (const auto& [seen_digest, seen_id] : seen_) {
        if (seen_digest != digest) {
            continue;
        }
        const RetainedGraphicsPso& kept = descriptors_[static_cast<size_t>(seen_id - 1)];
        if (kept.descriptor.size() == descriptor_bytes &&
            std::memcmp(kept.descriptor.data(), descriptor, descriptor_bytes) == 0) {
            bool same_blobs = true;
            for (size_t stage = 0; stage < kGraphicsShaderStageCount; ++stage) {
                same_blobs = same_blobs && kept.shader_blob_ids[stage] == blob_ids[stage];
            }
            if (same_blobs) {
                if (out_id) {
                    *out_id = seen_id;
                }
                return Status::Ok();
            }
        }
    }

    RetainedGraphicsPso retained;
    retained.id = static_cast<std::uint32_t>(descriptors_.size() + 1);
    retained.descriptor.assign(static_cast<const std::uint8_t*>(descriptor),
                               static_cast<const std::uint8_t*>(descriptor) + descriptor_bytes);
    for (size_t stage = 0; stage < kGraphicsShaderStageCount; ++stage) {
        retained.shader_blob_ids[stage] = blob_ids[stage];
    }
    descriptors_.push_back(std::move(retained));
    seen_.emplace_back(digest, retained.id);
    if (out_id) {
        *out_id = retained.id;
    }
    return Status::Ok();
}

const RetainedGraphicsPso* GraphicsPsoStore::Find(std::uint32_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (id == 0 || id > descriptors_.size()) {
        return nullptr;
    }
    return &descriptors_[static_cast<size_t>(id - 1)];
}

Status GraphicsPsoStore::ShaderBlob(std::uint32_t blob_id, std::vector<std::uint8_t>& out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (blob_id == 0 || blob_id > blobs_.size()) {
        return Status::Error(StatusCode::NotFound, "No shader blob is retained under that id");
    }
    out = blobs_[static_cast<size_t>(blob_id - 1)].bytes;
    return Status::Ok();
}

size_t GraphicsPsoStore::DescriptorCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return descriptors_.size();
}

size_t GraphicsPsoStore::ShaderBlobCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return blobs_.size();
}

std::uint64_t GraphicsPsoStore::ShaderBlobBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::uint64_t bytes = 0;
    for (const Blob& blob : blobs_) {
        bytes += blob.bytes.size();
    }
    return bytes;
}

void GraphicsPsoStore::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    descriptors_.clear();
    blobs_.clear();
    seen_.clear();
}

const char* DerivedPsoActionName(DerivedPsoAction action) {
    switch (action) {
        case DerivedPsoAction::ReuseBase: return "ReuseBase";
        case DerivedPsoAction::RebuildFromBase: return "RebuildFromBase";
        case DerivedPsoAction::Refuse: return "Refuse";
    }
    return "Unknown";
}

DerivedPsoPlan PlanDerivedGraphicsPipelineStateX(const DerivedPsoRequest& request) {
    DerivedPsoPlan plan;
    plan.depth_acceleration_ignored = request.requests_depth_acceleration;
    if (!request.has_base) {
        plan.action = DerivedPsoAction::Refuse;
        plan.diagnostic = "a derived state without the base it derives from";
        return plan;
    }
    if (request.overridden_states == 0) {
        // Nothing but the hint differs: the base object is the state the
        // title asked for, and handing it back keeps the two from splitting.
        plan.action = DerivedPsoAction::ReuseBase;
        return plan;
    }
    if (request.base_retained_id == 0) {
        plan.action = DerivedPsoAction::Refuse;
        plan.diagnostic =
            "the base state's description is not retained, so there is nothing to rebuild it from";
        return plan;
    }
    plan.action = DerivedPsoAction::RebuildFromBase;
    return plan;
}

}  // namespace blackwall::gpu::d3d12x
