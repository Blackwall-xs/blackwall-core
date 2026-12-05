// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/core/types.h"

namespace blackwall {

enum class MemoryPageSize : uint64_t {
    Page4KB = 4096,
    Page64KB = 65536,
    Page2MB = 2ull * 1024ull * 1024ull,
    Page4MB = 4ull * 1024ull * 1024ull,
};

struct PhysicalMemoryRegion {
    uint64_t phys_id = 0;
    size_t size = 0;
    MemoryPageSize page_size = MemoryPageSize::Page64KB;
    bool gpu_visible = true;
    size_t active_mappings = 0;
    void* os_handle = nullptr;
};

struct UnifiedMemoryBlock {
    void* host_ptr = nullptr;
    GpuVirtualAddress gpu_va = 0;
    size_t size = 0;
    MemoryPageSize page_size = MemoryPageSize::Page64KB;
    bool gpu_visible = true;
    bool write_combined = false;
    uint64_t phys_id = 0;
    size_t phys_offset = 0;
    // The memory is watched: the pages the title wrote are known.
    bool write_watched = false;
};

// Emulates Scarlett's unified CPU/GPU virtual address space (64KB/2MB/4MB title memory pools
// and physical-virtual page aliasing).
class UnifiedMemoryManager {
public:
    UnifiedMemoryManager();
    ~UnifiedMemoryManager();

    UnifiedMemoryManager(const UnifiedMemoryManager&) = delete;
    UnifiedMemoryManager& operator=(const UnifiedMemoryManager&) = delete;

    Status Allocate(size_t size,
                    MemoryPageSize page_size,
                    bool gpu_visible,
                    bool write_combined,
                    UnifiedMemoryBlock& out_block);

    Status Free(GpuVirtualAddress gpu_va);

    // Physical-virtual aliasing (Xbox MEM_GRAPHICS / 64 KB & 4 MB physical pages).
    Status AllocatePhysical(size_t size,
                            MemoryPageSize page_size,
                            bool gpu_visible,
                            uint64_t& out_phys_id);
    Status FreePhysical(uint64_t phys_id);
    Status MapVirtual(uint64_t phys_id,
                      size_t phys_offset,
                      size_t size,
                      bool write_combined,
                      UnifiedMemoryBlock& out_block);
    Status UnmapVirtual(GpuVirtualAddress gpu_va);

    bool LookupByGpuVa(GpuVirtualAddress gpu_va, UnifiedMemoryBlock& out_block) const;

    // The ranges of the block at `gpu_va` the title wrote since the last
    // time they were asked for (the first byte and past the last).  The
    // watch is reset, so the next call reports only what was written
    // after it.  A block that is not watched has no ranges.
    Status TakeDirtyRanges(GpuVirtualAddress gpu_va,
                           std::vector<std::pair<uint64_t, uint64_t>>& out) const;

    size_t TotalAllocatedBytes() const;
    size_t ActiveAllocationCount() const;
    size_t TotalPhysicalBytes() const;
    size_t ActivePhysicalCount() const;

private:
    mutable std::mutex mutex_;
    GpuVirtualAddress next_gpu_va_ = 0x0000010000000000ull;
    uint64_t next_phys_id_ = 1;
    size_t total_allocated_bytes_ = 0;
    size_t total_physical_bytes_ = 0;
    std::unordered_map<GpuVirtualAddress, UnifiedMemoryBlock> blocks_;
    std::unordered_map<uint64_t, PhysicalMemoryRegion> physical_;
};

}  // namespace blackwall
