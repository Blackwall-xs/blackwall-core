// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace blackwall {
namespace gpu {
namespace vk {

// Issue #1005: class B switch, off by default. Exact "1" arms the tiered
// slab/ReBAR sub-allocator in VulkanBackend; any other value or an unset
// variable keeps the direct per-resource allocation path.
constexpr const char* kVulkanMemorySlabsEnvVar = "BLACKWALL_VULKAN_MEMORY_SLABS";

inline bool VulkanMemorySlabsEnabledValue(std::string_view value) {
    return value == "1";
}

// The two slab tiers the backend keeps apart: card-only device local memory
// that the host cannot map, and ReBAR/host-visible memory used for uploads.
constexpr uint64_t kVulkanDeviceLocalSlabBytes = 16ull * 1024ull * 1024ull;
constexpr uint64_t kVulkanReBarSlabBytes = 64ull * 1024ull * 1024ull;
constexpr uint64_t kVulkanSparsePage64K = 64ull * 1024ull;
constexpr uint64_t kVulkanSparsePage2M = 2ull * 1024ull * 1024ull;

enum class VulkanMemoryTier : uint8_t {
    kCardLocal = 0,
    kReBarHostVisible = 1,
};

struct VulkanMemoryPlan {
    bool use_slab = false;
    bool direct_fallback = false;
    VulkanMemoryTier tier = VulkanMemoryTier::kCardLocal;
    uint64_t slab_bytes = 0;
};

inline VulkanMemoryTier VulkanMemoryTierFor(bool host_visible) {
    return host_visible ? VulkanMemoryTier::kReBarHostVisible
                        : VulkanMemoryTier::kCardLocal;
}

inline uint64_t VulkanSlabBytesForTier(VulkanMemoryTier tier) {
    return tier == VulkanMemoryTier::kReBarHostVisible
               ? kVulkanReBarSlabBytes
               : kVulkanDeviceLocalSlabBytes;
}

inline VulkanMemoryPlan PlanVulkanMemory(bool slabs_enabled, bool host_visible, uint64_t size) {
    VulkanMemoryPlan plan;
    plan.tier = VulkanMemoryTierFor(host_visible);
    plan.slab_bytes = VulkanSlabBytesForTier(plan.tier);
    if (!slabs_enabled || size == 0 || size > plan.slab_bytes) {
        plan.use_slab = false;
        plan.direct_fallback = size != 0;
        return plan;
    }
    plan.use_slab = true;
    return plan;
}

inline bool IsValidVulkanSparsePageSize(uint64_t page_size) {
    return page_size == kVulkanSparsePage64K || page_size == kVulkanSparsePage2M;
}

struct VulkanSlabAllocation {
    uint32_t slab_index = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
};

struct VulkanSlabHeapStats {
    uint64_t slab_count = 0;
    uint64_t slab_bytes = 0;
    uint64_t used_bytes = 0;
    uint64_t live_blocks = 0;
    uint64_t allocations = 0;
    uint64_t frees = 0;
    uint64_t failed_allocations = 0;
    uint64_t trimmed_slabs = 0;
    uint64_t trimmed_bytes = 0;
};

struct VulkanSlabTrim {
    std::vector<uint32_t> slab_indices;
    std::vector<void*> handles;
    uint64_t bytes = 0;
    uint64_t slab_count = 0;
};

// First-fit, coalescing sub-allocator over fixed-size slabs. The heap itself
// never calls Vulkan: the backend allocates a slab memory object, adds it with
// AddSlab, and frees the handles Trim or DrainAll returns. Every public method
// holds the heap's own mutex (issue #1061), so concurrent allocate, free, trim
// and stats calls cannot corrupt the slab list or the counters.
class VulkanSlabHeap {
public:
    VulkanSlabHeap() = default;
    VulkanSlabHeap(uint64_t slab_bytes, uint64_t min_alignment) {
        Configure(slab_bytes, min_alignment);
    }

    void Configure(uint64_t slab_bytes, uint64_t min_alignment) {
        std::lock_guard<std::mutex> lock(mutex_);
        slabs_.clear();
        slab_bytes_ = slab_bytes;
        min_alignment_ = min_alignment > 0 ? min_alignment : 1;
        stats_ = {};
    }

    uint64_t SlabBytes() const noexcept { return slab_bytes_; }
    uint64_t MinAlignment() const noexcept { return min_alignment_; }

    bool AddSlab(void* handle, uint64_t capacity, uint32_t* out_index) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (capacity == 0 || out_index == nullptr) return false;
        uint32_t index = static_cast<uint32_t>(slabs_.size());
        for (uint32_t i = 0; i < slabs_.size(); ++i) {
            if (!slabs_[i].active) {
                index = i;
                break;
            }
        }
        if (index == slabs_.size()) slabs_.emplace_back();
        Slab& slab = slabs_[index];
        slab = Slab{};
        slab.handle = handle;
        slab.capacity = capacity;
        slab.active = true;
        slab.free_extents.push_back(FreeExtent{0, capacity});
        stats_.slab_count++;
        stats_.slab_bytes += capacity;
        *out_index = index;
        return true;
    }

    bool Allocate(uint64_t size, uint64_t alignment, VulkanSlabAllocation* out) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (out == nullptr || size == 0) return false;
        const uint64_t align = alignment == 0 ? min_alignment_
                                              : (alignment < min_alignment_ ? min_alignment_
                                                                            : alignment);
        for (uint32_t i = 0; i < slabs_.size(); ++i) {
            Slab& slab = slabs_[i];
            if (!slab.active) continue;
            for (size_t e = 0; e < slab.free_extents.size(); ++e) {
                const FreeExtent extent = slab.free_extents[e];
                uint64_t offset = 0;
                if (!AlignUp(extent.offset, align, &offset)) continue;
                const uint64_t extent_end = extent.offset + extent.size;
                if (offset < extent.offset || offset > extent_end ||
                    size > extent_end - offset) {
                    continue;
                }
                slab.free_extents.erase(slab.free_extents.begin() +
                                        static_cast<std::ptrdiff_t>(e));
                if (offset > extent.offset) {
                    slab.free_extents.push_back(FreeExtent{extent.offset, offset - extent.offset});
                }
                const uint64_t end = offset + size;
                if (end < extent_end) {
                    slab.free_extents.push_back(FreeExtent{end, extent_end - end});
                }
                SortAndCoalesce(slab.free_extents);
                slab.live[offset] = size;
                slab.used += size;
                slab.live_blocks++;
                stats_.used_bytes += size;
                stats_.live_blocks++;
                stats_.allocations++;
                out->slab_index = i;
                out->offset = offset;
                out->size = size;
                return true;
            }
        }
        stats_.failed_allocations++;
        return false;
    }

    bool Free(const VulkanSlabAllocation& allocation) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (allocation.slab_index >= slabs_.size()) return false;
        Slab& slab = slabs_[allocation.slab_index];
        if (!slab.active) return false;
        auto it = slab.live.find(allocation.offset);
        if (it == slab.live.end() || it->second != allocation.size) return false;
        slab.live.erase(it);
        slab.used -= allocation.size;
        slab.live_blocks--;
        InsertExtent(slab.free_extents, FreeExtent{allocation.offset, allocation.size});
        stats_.used_bytes -= allocation.size;
        stats_.live_blocks--;
        stats_.frees++;
        return true;
    }

    bool IsSlabEmpty(uint32_t slab_index) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (slab_index >= slabs_.size()) return false;
        const Slab& slab = slabs_[slab_index];
        return slab.active && slab.live.empty();
    }

    void* SlabHandle(uint32_t slab_index) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (slab_index >= slabs_.size() || !slabs_[slab_index].active) return nullptr;
        return slabs_[slab_index].handle;
    }

    // Releases idle slabs from the highest slab index down until the heap is
    // at or below target_bytes, or every idle slab is gone when target_bytes is
    // zero. The returned handles are the memory objects the caller must free.
    VulkanSlabTrim Trim(uint64_t target_bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        VulkanSlabTrim result;
        uint64_t total_bytes = stats_.slab_bytes;
        for (uint32_t i = static_cast<uint32_t>(slabs_.size()); i > 0; --i) {
            const uint32_t index = i - 1;
            Slab& slab = slabs_[index];
            if (!slab.active || !slab.live.empty()) continue;
            if (target_bytes != 0 && total_bytes <= target_bytes) break;
            result.slab_indices.push_back(index);
            result.handles.push_back(slab.handle);
            result.bytes += slab.capacity;
            result.slab_count++;
            total_bytes -= slab.capacity;
            stats_.trimmed_slabs++;
            stats_.trimmed_bytes += slab.capacity;
            stats_.slab_count--;
            stats_.slab_bytes -= slab.capacity;
            slab = Slab{};
            if (target_bytes != 0 && total_bytes <= target_bytes) break;
        }
        return result;
    }

    // Reports every live slab handle without touching free blocks. Used at
    // device shutdown before the device is destroyed.
    VulkanSlabTrim DrainAll() {
        std::lock_guard<std::mutex> lock(mutex_);
        VulkanSlabTrim result;
        for (uint32_t i = 0; i < slabs_.size(); ++i) {
            Slab& slab = slabs_[i];
            if (!slab.active) continue;
            result.slab_indices.push_back(i);
            result.handles.push_back(slab.handle);
            result.bytes += slab.capacity;
            result.slab_count++;
            slab = Slab{};
        }
        stats_ = {};
        return result;
    }

    VulkanSlabHeapStats Stats() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return stats_;
    }

private:
    struct FreeExtent {
        uint64_t offset = 0;
        uint64_t size = 0;
    };
    struct Slab {
        void* handle = nullptr;
        uint64_t capacity = 0;
        bool active = false;
        uint64_t used = 0;
        uint64_t live_blocks = 0;
        std::vector<FreeExtent> free_extents;
        std::map<uint64_t, uint64_t> live;
    };

    static bool AlignUp(uint64_t value, uint64_t alignment, uint64_t* out) {
        if (alignment == 0) return false;
        const uint64_t mask = alignment - 1;
        if ((alignment & mask) == 0) {
            if (value > UINT64_MAX - mask) return false;
            *out = (value + mask) & ~mask;
            return true;
        }
        const uint64_t remainder = value % alignment;
        if (remainder == 0) {
            *out = value;
            return true;
        }
        const uint64_t add = alignment - remainder;
        if (value > UINT64_MAX - add) return false;
        *out = value + add;
        return true;
    }

    static void SortAndCoalesce(std::vector<FreeExtent>& extents) {
        for (size_t i = 1; i < extents.size(); ++i) {
            FreeExtent item = extents[i];
            size_t j = i;
            while (j > 0 && extents[j - 1].offset > item.offset) {
                extents[j] = extents[j - 1];
                --j;
            }
            extents[j] = item;
        }
        std::vector<FreeExtent> merged;
        for (const FreeExtent& e : extents) {
            if (!merged.empty() && merged.back().offset + merged.back().size == e.offset) {
                merged.back().size += e.size;
            } else {
                merged.push_back(e);
            }
        }
        extents.swap(merged);
    }

    static void InsertExtent(std::vector<FreeExtent>& extents, FreeExtent extent) {
        extents.push_back(extent);
        SortAndCoalesce(extents);
    }

    mutable std::mutex mutex_;
    std::vector<Slab> slabs_;
    uint64_t slab_bytes_ = 0;
    uint64_t min_alignment_ = 1;
    VulkanSlabHeapStats stats_{};
};

struct VulkanSparseBinding {
    uint64_t resource_offset = 0;
    uint64_t size = 0;
    uint64_t memory_id = 0;
    uint64_t memory_offset = 0;

    uint64_t End() const noexcept { return resource_offset + size; }
};

// Device-free reserved virtual range: bound spans of 64 KiB or 2 MiB pages
// separated by sparse holes, with overlap, alignment and range validation.
class VulkanSparseVirtualArena {
public:
    VulkanSparseVirtualArena() = default;
    VulkanSparseVirtualArena(uint64_t virtual_size, uint64_t page_size)
        : virtual_size_(virtual_size), page_size_(page_size) {}

    bool Valid() const noexcept {
        return virtual_size_ != 0 && IsValidVulkanSparsePageSize(page_size_);
    }
    uint64_t VirtualSize() const noexcept { return virtual_size_; }
    uint64_t PageSize() const noexcept { return page_size_; }

    bool Bind(uint64_t offset, uint64_t size, uint64_t memory_id, uint64_t memory_offset) {
        if (!Valid() || size == 0 || !Aligned(offset) || !Aligned(size)) return false;
        if (offset > virtual_size_ || size > virtual_size_ - offset) return false;
        const uint64_t end = offset + size;
        auto next = bindings_.lower_bound(offset);
        if (next != bindings_.end() && next->first < end) return false;
        if (next != bindings_.begin()) {
            auto prev = std::prev(next);
            if (prev->second.End() > offset) return false;
        }
        VulkanSparseBinding binding;
        binding.resource_offset = offset;
        binding.size = size;
        binding.memory_id = memory_id;
        binding.memory_offset = memory_offset;
        bindings_[offset] = binding;
        return true;
    }

    // Removes the bound pieces inside [offset, offset + size). A partial
    // removal splits a binding, keeping the memory offset of each remaining
    // piece; removed pieces are appended to out_unbound for the backend's
    // sparse unbind submission.
    bool Unbind(uint64_t offset, uint64_t size,
                std::vector<VulkanSparseBinding>* out_unbound = nullptr) {
        if (!Valid() || size == 0 || !Aligned(offset) || !Aligned(size)) return false;
        if (offset > virtual_size_ || size > virtual_size_ - offset) return false;
        const uint64_t end = offset + size;
        std::vector<VulkanSparseBinding> matches;
        for (auto it = bindings_.begin(); it != bindings_.end();) {
            const VulkanSparseBinding& b = it->second;
            if (b.End() <= offset) {
                ++it;
                continue;
            }
            if (b.resource_offset >= end) break;
            matches.push_back(b);
            it = bindings_.erase(it);
        }
        if (matches.empty()) return false;
        bool removed_any = false;
        for (const VulkanSparseBinding& b : matches) {
            const uint64_t cut_start = b.resource_offset > offset ? b.resource_offset : offset;
            const uint64_t b_end = b.End();
            const uint64_t cut_end = b_end < end ? b_end : end;
            if (cut_start >= cut_end) {
                bindings_[b.resource_offset] = b;
                continue;
            }
            removed_any = true;
            VulkanSparseBinding cut;
            cut.resource_offset = cut_start;
            cut.size = cut_end - cut_start;
            cut.memory_id = b.memory_id;
            cut.memory_offset = b.memory_offset + (cut_start - b.resource_offset);
            if (out_unbound != nullptr) out_unbound->push_back(cut);
            if (cut_start > b.resource_offset) {
                VulkanSparseBinding left;
                left.resource_offset = b.resource_offset;
                left.size = cut_start - b.resource_offset;
                left.memory_id = b.memory_id;
                left.memory_offset = b.memory_offset;
                bindings_[left.resource_offset] = left;
            }
            if (cut_end < b_end) {
                VulkanSparseBinding right;
                right.resource_offset = cut_end;
                right.size = b_end - cut_end;
                right.memory_id = b.memory_id;
                right.memory_offset = b.memory_offset + (cut_end - b.resource_offset);
                bindings_[right.resource_offset] = right;
            }
        }
        return removed_any;
    }

    bool IsBound(uint64_t offset) const {
        auto it = bindings_.upper_bound(offset);
        if (it == bindings_.begin()) return false;
        --it;
        return offset >= it->second.resource_offset && offset < it->second.End();
    }

    uint64_t BoundBytes() const {
        uint64_t total = 0;
        for (const auto& entry : bindings_) total += entry.second.size;
        return total;
    }

    uint64_t HoleBytes() const {
        const uint64_t bound = BoundBytes();
        return bound >= virtual_size_ ? 0 : virtual_size_ - bound;
    }

    bool Validate() const {
        if (!Valid()) return false;
        uint64_t cursor = 0;
        for (const auto& entry : bindings_) {
            const VulkanSparseBinding& b = entry.second;
            if (b.resource_offset != entry.first || b.size == 0 ||
                !Aligned(b.resource_offset) || !Aligned(b.size) ||
                b.resource_offset < cursor || b.End() > virtual_size_ ||
                b.End() < b.resource_offset) {
                return false;
            }
            cursor = b.End();
        }
        return true;
    }

    const std::map<uint64_t, VulkanSparseBinding>& Bindings() const noexcept {
        return bindings_;
    }

private:
    bool Aligned(uint64_t value) const noexcept {
        return page_size_ != 0 && (value % page_size_) == 0;
    }

    uint64_t virtual_size_ = 0;
    uint64_t page_size_ = 0;
    std::map<uint64_t, VulkanSparseBinding> bindings_;
};

}  // namespace vk
}  // namespace gpu
}  // namespace blackwall
