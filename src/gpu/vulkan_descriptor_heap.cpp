// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#include "blackwall/gpu/vulkan_descriptor_heap.h"

#include <cstring>

#include "blackwall/gpu/vulkan_quirks.h"

namespace blackwall::gpu::desc_heap {
namespace {

// FNV-1a over the sampler bytes. The table is small and the bytes are the
// descriptor's own, so a plain hash with linear probing keeps the lookup
// one pass and the answer stable for one byte sequence.
uint64_t HashBytes(const void* bytes, uint32_t byte_count) {
    const auto* data = static_cast<const uint8_t*>(bytes);
    uint64_t hash = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < byte_count; ++i) {
        hash ^= data[i];
        hash *= 0x100000001b3ull;
    }
    return hash;
}

constexpr uint32_t kNoSlot = DescriptorHeaps::kNoSlot;

}  // namespace

HeapGate GateDescriptorHeap(bool supported, uint32_t vendor_id, uint32_t driver_version) {
    HeapGate gate;
    gate.supported = supported;
    gate.banned = supported && ExtensionBanned("VK_EXT_descriptor_heap", vendor_id, driver_version);
    gate.enabled = gate.supported && !gate.banned;
    return gate;
}

DescriptorHeaps::DescriptorHeaps(uint32_t resource_capacity, uint32_t sampler_capacity)
    : resource_capacity_(resource_capacity), sampler_capacity_(sampler_capacity) {
    // A heap with no sampler room carries no table; the buckets are one per
    // capacity slot, which keeps a full heap probing at most its own length.
    if (sampler_capacity_ > 0) {
        buckets_.assign(sampler_capacity_, kNoSlot);
        samplers_.resize(sampler_capacity_);
    }
}

bool DescriptorHeaps::AllocateResource(uint32_t* out_slot) {
    if (out_slot == nullptr || resource_count_ >= resource_capacity_) {
        return false;
    }
    // Persistent slots: the next index, never reused.
    *out_slot = resource_count_++;
    return true;
}

bool DescriptorHeaps::InternSampler(const void* bytes, uint32_t byte_count, uint32_t* out_slot) {
    if (bytes == nullptr || byte_count == 0 || out_slot == nullptr) {
        return false;
    }
    const uint32_t existing = FindSampler(bytes, byte_count);
    if (existing != kNoSlot) {
        *out_slot = existing;
        return true;
    }
    if (sampler_count_ >= sampler_capacity_) {
        return false;
    }
    const uint32_t slot = sampler_count_++;
    samplers_[slot].assign(static_cast<const uint8_t*>(bytes),
                           static_cast<const uint8_t*>(bytes) + byte_count);
    // The bucket walk: from the hash onward, the first empty bucket holds the
    // new slot. Every slot is occupied once and never freed, so the table
    // only ever fills.
    uint32_t bucket = static_cast<uint32_t>(HashBytes(bytes, byte_count) % sampler_capacity_);
    while (buckets_[bucket] != kNoSlot) {
        bucket = (bucket + 1u) % sampler_capacity_;
    }
    buckets_[bucket] = slot;
    *out_slot = slot;
    return true;
}

uint32_t DescriptorHeaps::FindSampler(const void* bytes, uint32_t byte_count) const {
    if (bytes == nullptr || byte_count == 0 || sampler_capacity_ == 0) {
        return kNoSlot;
    }
    // Linear probing from the hash onward. The probe is bounded by the
    // capacity: a full table has no empty bucket to stop at, so an unbounded
    // walk would spin forever on absent bytes. Every occupied slot is
    // reachable within capacity steps either way.
    uint32_t bucket = static_cast<uint32_t>(HashBytes(bytes, byte_count) % sampler_capacity_);
    for (uint32_t probe = 0; probe < sampler_capacity_; ++probe) {
        if (buckets_[bucket] == kNoSlot) {
            break;
        }
        const uint32_t slot = buckets_[bucket];
        const std::vector<uint8_t>& held = samplers_[slot];
        if (held.size() == byte_count &&
            std::memcmp(held.data(), bytes, byte_count) == 0) {
            return slot;
        }
        bucket = (bucket + 1u) % sampler_capacity_;
    }
    return kNoSlot;
}

}  // namespace blackwall::gpu::desc_heap
