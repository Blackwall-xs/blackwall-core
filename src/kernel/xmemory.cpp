// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/kernel/xmemory.h"

#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#include <malloc.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace blackwall {

namespace {

size_t AlignUp(size_t value, size_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

void* AllocAligned(size_t size, size_t alignment) {
#if defined(_WIN32)
    return _aligned_malloc(size, alignment);
#else
    void* ptr = nullptr;
    if (posix_memalign(&ptr, alignment, size) != 0) {
        return nullptr;
    }
    return ptr;
#endif
}

void FreeAligned(void* ptr) {
#if defined(_WIN32)
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

// The host's write watch: the pages of the region are watched, and the
// writes of a thread that goes through them are told.
constexpr DWORD kMemWriteWatch = 0x00200000;

// A region of watched memory: the pages the title wrote are known.
void* AllocWatched(size_t size) {
#if defined(_WIN32)
    return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT | kMemWriteWatch, PAGE_READWRITE);
#else
    (void)size;
    return nullptr;
#endif
}

void FreeWatched(void* ptr) {
#if defined(_WIN32)
    if (ptr) {
        VirtualFree(ptr, 0, MEM_RELEASE);
    }
#else
    (void)ptr;
#endif
}

// The ranges of a watched region the title wrote since the last call.
Status WatchedDirtyRanges(void* base, size_t size,
                          std::vector<std::pair<uint64_t, uint64_t>>& out) {
    out.clear();
#if defined(_WIN32)
    if (!base || size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "There is no watched memory");
    }
    constexpr size_t kPageSize = 4096;
    const size_t pages = (size + kPageSize - 1) / kPageSize;
    std::vector<void*> addresses(pages, nullptr);
    ULONG_PTR count = static_cast<ULONG_PTR>(pages);
    DWORD granularity = 0;
    // Reading the watch resets it.
    if (GetWriteWatch(0x01 /* WRITE_WATCH_FLAG_RESET */, base, size, addresses.data(), &count,
                      &granularity) != 0) {
        return Status::Error(StatusCode::InvalidArgument, "The watch could not be read");
    }
    uint64_t first = 0;
    uint64_t last = 0;
    bool open = false;
    for (ULONG_PTR i = 0; i < count; ++i) {
        const auto* address = static_cast<const uint8_t*>(addresses[i]);
        const uint64_t offset = static_cast<uint64_t>(address - static_cast<const uint8_t*>(base));
        if (open && offset == last) {
            last = offset + granularity;
            continue;
        }
        if (open) {
            out.emplace_back(first, last - first);
        }
        first = offset;
        last = offset + granularity;
        open = true;
    }
    if (open) {
        out.emplace_back(first, last - first);
    }
    for (auto& range : out) {
        if (range.first + range.second > size) {
            range.second = size > range.first ? size - range.first : 0;
        }
    }
    return Status::Ok();
#else
    return Status::Error(StatusCode::NotImplemented, "Write watching needs Windows");
#endif
}

}  // namespace

UnifiedMemoryManager::UnifiedMemoryManager() = default;

UnifiedMemoryManager::~UnifiedMemoryManager() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [va, block] : blocks_) {
        if (block.phys_id != 0) {
#if defined(_WIN32)
            UnmapViewOfFile(block.host_ptr);
#endif
        } else {
            FreeAligned(block.host_ptr);
        }
    }
    blocks_.clear();
    for (auto& [pid, region] : physical_) {
#if defined(_WIN32)
        if (region.os_handle) CloseHandle(static_cast<HANDLE>(region.os_handle));
#else
        FreeAligned(region.os_handle);
#endif
    }
    physical_.clear();
}

Status UnifiedMemoryManager::Allocate(size_t size,
                                      MemoryPageSize page_size,
                                      bool gpu_visible,
                                      bool write_combined,
                                      UnifiedMemoryBlock& out_block) {
    if (size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "Allocation size must be > 0");
    }

    const size_t alignment = static_cast<size_t>(page_size);
    const size_t aligned_size = AlignUp(size, alignment);
    // The memory the GPU may write is watched: the pages the title wrote
    // are then known, so that only those are copied to the host's copy of
    // the memory and back.
    void* mem = gpu_visible ? AllocWatched(aligned_size) : nullptr;
    const bool watched = mem != nullptr;
    if (!mem) {
        mem = AllocAligned(aligned_size, alignment);
    }
    if (!mem) {
        return Status::Error(StatusCode::OutOfMemory, "Unified memory allocation failed");
    }
    std::memset(mem, 0, aligned_size);

    std::lock_guard<std::mutex> lock(mutex_);
    const GpuVirtualAddress va = AlignUp(static_cast<size_t>(next_gpu_va_), alignment);
    next_gpu_va_ = va + aligned_size;

    UnifiedMemoryBlock block{};
    block.host_ptr = mem;
    block.gpu_va = va;
    block.size = aligned_size;
    block.page_size = page_size;
    block.gpu_visible = gpu_visible;
    block.write_combined = write_combined;
    block.write_watched = watched;

    blocks_[va] = block;
    total_allocated_bytes_ += aligned_size;
    out_block = block;
    return Status::Ok();
}

Status UnifiedMemoryManager::Free(GpuVirtualAddress gpu_va) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = blocks_.find(gpu_va);
    if (it == blocks_.end()) {
        return Status::Error(StatusCode::NotFound, "Unknown GPU virtual address");
    }
    if (it->second.phys_id != 0) {
        return Status::Error(StatusCode::InvalidArgument, "Aliased mapping must be released via UnmapVirtual");
    }
    if (it->second.write_watched) {
        FreeWatched(it->second.host_ptr);
    } else {
        FreeAligned(it->second.host_ptr);
    }
    total_allocated_bytes_ -= it->second.size;
    blocks_.erase(it);
    return Status::Ok();
}

Status UnifiedMemoryManager::TakeDirtyRanges(
    GpuVirtualAddress gpu_va,
    std::vector<std::pair<uint64_t, uint64_t>>& out) const {
    out.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = blocks_.find(gpu_va);
    if (it == blocks_.end()) {
        return Status::Error(StatusCode::NotFound, "Unknown GPU virtual address");
    }
    if (!it->second.write_watched) {
        return Status::Error(StatusCode::NotImplemented, "The memory is not watched");
    }
    return WatchedDirtyRanges(it->second.host_ptr, it->second.size, out);
}

Status UnifiedMemoryManager::AllocatePhysical(size_t size,
                                              MemoryPageSize page_size,
                                              bool gpu_visible,
                                              uint64_t& out_phys_id) {
    if (size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "Physical allocation size must be > 0");
    }
    const size_t alignment = static_cast<size_t>(page_size);
    const size_t aligned_size = AlignUp(size, alignment);
#if defined(_WIN32)
    const DWORD hi = static_cast<DWORD>((static_cast<uint64_t>(aligned_size) >> 32) & 0xFFFFFFFFu);
    const DWORD lo = static_cast<DWORD>(aligned_size & 0xFFFFFFFFu);
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, hi, lo, nullptr);
    if (!mapping) {
        return Status::Error(StatusCode::OutOfMemory, "CreateFileMappingW failed for physical region");
    }
    void* os_handle = static_cast<void*>(mapping);
#else
    void* os_handle = AllocAligned(aligned_size, alignment);
    if (!os_handle) {
        return Status::Error(StatusCode::OutOfMemory, "Physical allocation failed");
    }
    std::memset(os_handle, 0, aligned_size);
#endif

    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t pid = next_phys_id_++;
    PhysicalMemoryRegion region{};
    region.phys_id = pid;
    region.size = aligned_size;
    region.page_size = page_size;
    region.gpu_visible = gpu_visible;
    region.os_handle = os_handle;
    physical_[pid] = region;
    total_physical_bytes_ += aligned_size;
    out_phys_id = pid;
    return Status::Ok();
}

Status UnifiedMemoryManager::FreePhysical(uint64_t phys_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = physical_.find(phys_id);
    if (it == physical_.end()) {
        return Status::Error(StatusCode::NotFound, "Unknown physical memory region");
    }
    if (it->second.active_mappings != 0) {
        return Status::Error(StatusCode::InvalidArgument, "Cannot free physical region with active virtual mappings");
    }
#if defined(_WIN32)
    if (it->second.os_handle) CloseHandle(static_cast<HANDLE>(it->second.os_handle));
#else
    FreeAligned(it->second.os_handle);
#endif
    total_physical_bytes_ -= it->second.size;
    physical_.erase(it);
    return Status::Ok();
}

Status UnifiedMemoryManager::MapVirtual(uint64_t phys_id,
                                        size_t phys_offset,
                                        size_t size,
                                        bool write_combined,
                                        UnifiedMemoryBlock& out_block) {
    if (size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "Mapping size must be > 0");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto pit = physical_.find(phys_id);
    if (pit == physical_.end()) {
        return Status::Error(StatusCode::NotFound, "Unknown physical memory region");
    }
    PhysicalMemoryRegion& region = pit->second;
    const size_t granularity = 65536;  // Win32 MapViewOfFile allocation granularity (64 KB).
    if ((phys_offset % granularity) != 0) {
        return Status::Error(StatusCode::InvalidArgument, "Physical offset must be 64 KB aligned");
    }
    const size_t aligned_size = AlignUp(size, static_cast<size_t>(region.page_size));
    if (phys_offset > region.size || aligned_size > region.size - phys_offset) {
        return Status::Error(StatusCode::InvalidArgument, "Virtual mapping exceeds physical region bounds");
    }

#if defined(_WIN32)
    const DWORD off_hi = static_cast<DWORD>((static_cast<uint64_t>(phys_offset) >> 32) & 0xFFFFFFFFu);
    const DWORD off_lo = static_cast<DWORD>(phys_offset & 0xFFFFFFFFu);
    void* view = MapViewOfFile(static_cast<HANDLE>(region.os_handle), FILE_MAP_ALL_ACCESS, off_hi, off_lo, aligned_size);
    if (!view) {
        return Status::Error(StatusCode::OutOfMemory, "MapViewOfFile failed for physical-virtual alias");
    }
#else
    void* view = static_cast<uint8_t*>(region.os_handle) + phys_offset;
#endif

    const size_t alignment = static_cast<size_t>(region.page_size);
    const GpuVirtualAddress va = AlignUp(static_cast<size_t>(next_gpu_va_), alignment);
    next_gpu_va_ = va + aligned_size;

    UnifiedMemoryBlock block{};
    block.host_ptr = view;
    block.gpu_va = va;
    block.size = aligned_size;
    block.page_size = region.page_size;
    block.gpu_visible = region.gpu_visible;
    block.write_combined = write_combined;
    block.phys_id = phys_id;
    block.phys_offset = phys_offset;

    blocks_[va] = block;
    ++region.active_mappings;
    total_allocated_bytes_ += aligned_size;
    out_block = block;
    return Status::Ok();
}

Status UnifiedMemoryManager::UnmapVirtual(GpuVirtualAddress gpu_va) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = blocks_.find(gpu_va);
    if (it == blocks_.end() || it->second.phys_id == 0) {
        return Status::Error(StatusCode::NotFound, "Unknown aliased virtual address");
    }
    auto pit = physical_.find(it->second.phys_id);
    if (pit != physical_.end() && pit->second.active_mappings > 0) {
        --pit->second.active_mappings;
    }
#if defined(_WIN32)
    UnmapViewOfFile(it->second.host_ptr);
#endif
    total_allocated_bytes_ -= it->second.size;
    blocks_.erase(it);
    return Status::Ok();
}

bool UnifiedMemoryManager::LookupByGpuVa(GpuVirtualAddress gpu_va,
                                         UnifiedMemoryBlock& out_block) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [base_va, block] : blocks_) {
        if (gpu_va >= base_va && gpu_va < base_va + block.size) {
            out_block = block;
            return true;
        }
    }
    return false;
}

size_t UnifiedMemoryManager::TotalAllocatedBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_allocated_bytes_;
}

size_t UnifiedMemoryManager::ActiveAllocationCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return blocks_.size();
}

size_t UnifiedMemoryManager::TotalPhysicalBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_physical_bytes_;
}

size_t UnifiedMemoryManager::ActivePhysicalCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return physical_.size();
}

}  // namespace blackwall
