// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/kernel/xmemory.h"
#include "blackwall/kernel/xmem_dirty_watch.h"
#include "blackwall/kernel/xmem_release_queue.h"
#include "blackwall/kernel/xmem_sections_detail.h"
#include "blackwall/loader/console_insn.h"
#include "blackwall/runtime/console_alloc.h"

#include <algorithm>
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

#if defined(_WIN32)
// The host's write watch: the pages of the region are watched, and the
// writes of a thread that goes through them are told.
constexpr DWORD kMemWriteWatch = 0x00200000;
#endif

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
    (void)base;
    (void)size;
    return Status::Error(StatusCode::NotImplemented, "Write watching needs Windows");
#endif
}

// The host page the read-only dirty-page watch answers for: the console's
// 64 KiB frame is sixteen of them.
constexpr uint64_t kWatchPageBytes = 4096;

// One frame of a physical region, in the region's own coordinates.
constexpr uint64_t kPhysicalPageBytes = 65536;

}  // namespace

const char* XMemChangeKindName(XMemChangeKind kind) noexcept {
    switch (kind) {
        case XMemChangeKind::Allocate: return "allocate";
        case XMemChangeKind::Free: return "free";
        case XMemChangeKind::Map: return "map";
        case XMemChangeKind::Unmap: return "unmap";
        case XMemChangeKind::Dirty: return "dirty";
        case XMemChangeKind::Count: break;
    }
    return "unknown";
}

UnifiedMemoryManager::UnifiedMemoryManager(XMemSectionOptions options)
    : options_(std::move(options)) {}

UnifiedMemoryManager::~UnifiedMemoryManager() {
    // Issue #404: the manager's table lock is released before any platform
    // teardown call, so a destructor never holds the allocation lock across
    // UnmapViewOfFile, VirtualFree or a section close.
    std::unordered_map<GpuVirtualAddress, UnifiedMemoryBlock> blocks;
    std::unordered_map<uint64_t, PhysicalMemoryRegion> physical;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        blocks.swap(blocks_);
        physical.swap(physical_);
    }
    for (auto& [va, block] : blocks) {
        (void)va;
        if (block.phys_id != 0) {
#if defined(_WIN32)
            UnmapViewOfFile(block.host_ptr);
#endif
        } else {
#if defined(_WIN32)
            if (block.host_virtual_alloc) {
                VirtualFree(block.host_ptr, 0, MEM_RELEASE);
            } else {
                FreeAligned(block.host_ptr);
            }
#else
            FreeAligned(block.host_ptr);
#endif
        }
    }
    for (auto& [pid, region] : physical) {
        (void)pid;
        detail::XMemSectionBacking backing;
        backing.section = region.os_handle;
        backing.path = std::move(region.file_path);
        detail::CloseSectionBacking(backing);
    }
    console_insn::InvalidatePermissionCache();
}

void UnifiedMemoryManager::Emit(XMemChange change,
                               const std::vector<XMemByteRange>* dirty) const {
    XMemChangeSink sink;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sink = sink_;
    }
    if (!sink) {
        return;
    }
    change.dirty = dirty;
    sink(change);
}

void UnifiedMemoryManager::SetChangeSink(XMemChangeSink sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    sink_ = std::move(sink);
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
    bool host_virtual_alloc = false;
#if defined(_WIN32)
    // Issue #1074: an opt-in 2 MiB physical block takes host MEM_LARGE_PAGES
    // when the privilege is available. The switch is off by default and the
    // helper's ordinary 64 KiB fallback is released before the aligned
    // allocator path below, so unprivileged hosts keep the existing backing.
    if (!mem && !gpu_visible && page_size == MemoryPageSize::Page2MB) {
        const hle::LargePageSupport& support = hle::HostLargePageSupport();
        if (support.available) {
            const hle::ConsoleLargePageAllocation allocation =
                hle::AllocateHostConsoleLargePage(nullptr, aligned_size,
                                                  MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, true,
                                                  support);
            if (allocation.used_large_pages) {
                mem = allocation.address;
                host_virtual_alloc = true;
            } else if (allocation.address != nullptr) {
                VirtualFree(allocation.address, 0, MEM_RELEASE);
            }
        }
    }
#endif
    if (!mem) {
        mem = AllocAligned(aligned_size, alignment);
    }
    if (!mem) {
        return Status::Error(StatusCode::OutOfMemory, "Unified memory allocation failed");
    }
    std::memset(mem, 0, aligned_size);

    GpuVirtualAddress va = 0;
    UnifiedMemoryBlock block{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // The address is derived under the table lock: reading next_gpu_va_
        // before the lock let two concurrent allocations pick the same address
        // and overwrite each other's block record.
        va = AlignUp(static_cast<size_t>(next_gpu_va_), alignment);
        next_gpu_va_ = va + aligned_size;

        block.host_ptr = mem;
        block.gpu_va = va;
        block.size = aligned_size;
        block.page_size = page_size;
        block.gpu_visible = gpu_visible;
        block.write_combined = write_combined;
        block.write_watched = watched;
        block.host_virtual_alloc = host_virtual_alloc;

        blocks_[va] = block;
        total_allocated_bytes_ += aligned_size;
    }
    out_block = block;
    XMemChange change;
    change.kind = XMemChangeKind::Allocate;
    change.gpu_va = va;
    change.host_ptr = mem;
    change.size = aligned_size;
    Emit(change);
    console_insn::InvalidatePermissionCache();
    return Status::Ok();
}

Status UnifiedMemoryManager::Free(GpuVirtualAddress gpu_va) {
    size_t size = 0;
    void* host = nullptr;
    bool watched = false;
    bool host_virtual_alloc = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = blocks_.find(gpu_va);
        if (it == blocks_.end()) {
            return Status::Error(StatusCode::NotFound, "Unknown GPU virtual address");
        }
        if (it->second.phys_id != 0) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "Aliased mapping must be released via UnmapVirtual");
        }
        size = it->second.size;
        host = it->second.host_ptr;
        watched = it->second.write_watched;
        host_virtual_alloc = it->second.host_virtual_alloc;
        total_allocated_bytes_ -= size;
        blocks_.erase(it);
    }
    // Issue #404: the VirtualFree (or aligned free) runs after the table lock
    // is dropped, on the bounded background release queue. Under memory
    // pressure the queue runs it inline so the bytes return before the caller
    // asks for more.
    if (host) {
        XMemReleaseQueue::Instance().Enqueue(
            [host, watched, host_virtual_alloc]() {
#if defined(_WIN32)
                if (host_virtual_alloc) {
                    VirtualFree(host, 0, MEM_RELEASE);
                    return;
                }
#endif
                if (watched) {
                    FreeWatched(host);
                } else {
                    FreeAligned(host);
                }
            },
            size);
    }
    console_insn::InvalidatePermissionCache();
    XMemChange change;
    change.kind = XMemChangeKind::Free;
    change.gpu_va = gpu_va;
    change.host_ptr = host;
    change.size = size;
    Emit(change);
    return Status::Ok();
}

Status UnifiedMemoryManager::TakeDirtyRanges(
    GpuVirtualAddress gpu_va,
    std::vector<std::pair<uint64_t, uint64_t>>& out) const {
    out.clear();
    XMemChange change;
    std::vector<XMemByteRange> ranges;
    XMemChangeSink sink;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = blocks_.find(gpu_va);
        if (it == blocks_.end()) {
            return Status::Error(StatusCode::NotFound, "Unknown GPU virtual address");
        }
        if (!it->second.write_watched) {
            return Status::Error(StatusCode::NotImplemented, "The memory is not watched");
        }
        const Status watched = WatchedDirtyRanges(it->second.host_ptr, it->second.size, out);
        if (!watched.ok() || out.empty()) {
            return watched;
        }
        // The subscriber hears the same ranges the caller does, in the shape
        // the rest of the memory layer uses. The sink is copied here and
        // called with the lock dropped, so it may call back into the manager.
        sink = sink_;
        change.kind = XMemChangeKind::Dirty;
        change.gpu_va = gpu_va;
        change.host_ptr = it->second.host_ptr;
        change.size = it->second.size;
        ranges.reserve(out.size());
        for (const auto& [offset, size] : out) {
            ranges.push_back(XMemByteRange{offset, size});
        }
    }
    if (sink) {
        change.dirty = &ranges;
        sink(change);
    }
    return Status::Ok();
}

Status UnifiedMemoryManager::TakePhysicalDirtyRanges(uint64_t phys_id,
                                                    std::vector<XMemByteRange>& out) {
    out.clear();
    if (!options_.dirty_page_tracking) {
        return Status::Error(StatusCode::NotImplemented,
                             "The run did not ask for the read-only dirty-page watch");
    }
    std::vector<uint32_t> pages;
    const Status taken = XMemDirtyPageWatch::Instance().TakeDirty(phys_id, pages);
    if (!taken.ok()) {
        return taken;
    }
    size_t region_size = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = physical_.find(phys_id);
        if (it == physical_.end()) {
            return Status::Error(StatusCode::NotFound, "Unknown physical memory region");
        }
        region_size = it->second.size;
    }
    for (uint32_t page : pages) {
        const uint64_t offset = static_cast<uint64_t>(page) * kPhysicalPageBytes;
        if (offset >= region_size) {
            continue;
        }
        const uint64_t bytes = std::min<uint64_t>(kPhysicalPageBytes, region_size - offset);
        if (!out.empty() && out.back().offset + out.back().size == offset) {
            out.back().size += bytes;
            continue;
        }
        out.push_back(XMemByteRange{offset, bytes});
    }
    if (!out.empty()) {
        XMemChange change;
        change.kind = XMemChangeKind::Dirty;
        change.size = region_size;
        change.phys_id = phys_id;
        Emit(change, &out);
    }
    return Status::Ok();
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
    // The region's backing is a section: the pagefile by default, a file in
    // the run's own directory when the run asked for one, so the physical
    // memory of a title can be larger than the pagefile and can be trimmed
    // back to nothing when the region is freed.
    detail::XMemSectionBacking backing;
    const Status made = detail::CreateSectionBacking(aligned_size, options_, backing);
    if (!made.ok()) {
        return made;
    }

    const uint64_t pid = next_phys_id_++;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        PhysicalMemoryRegion region{};
        region.phys_id = pid;
        region.size = aligned_size;
        region.page_size = page_size;
        region.gpu_visible = gpu_visible;
        region.os_handle = backing.section;
        region.file_path = std::move(backing.path);
        physical_[pid] = std::move(region);
        total_physical_bytes_ += aligned_size;
    }
    out_phys_id = pid;

    XMemChange change;
    change.kind = XMemChangeKind::Allocate;
    change.size = aligned_size;
    change.phys_id = pid;
    Emit(change);
    return Status::Ok();
}

Status UnifiedMemoryManager::FreePhysical(uint64_t phys_id) {
    size_t size = 0;
    detail::XMemSectionBacking backing;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = physical_.find(phys_id);
        if (it == physical_.end()) {
            return Status::Error(StatusCode::NotFound, "Unknown physical memory region");
        }
        if (it->second.active_mappings != 0) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "Cannot free physical region with active virtual mappings");
        }
        size = it->second.size;
        backing.section = it->second.os_handle;
        backing.path = std::move(it->second.file_path);
        total_physical_bytes_ -= size;
        physical_.erase(it);
    }
    // Issue #404: the watch forget and the section close run off the table
    // lock. The close stays synchronous because a caller that frees a physical
    // region expects its section file to be gone when the call returns.
    XMemDirtyPageWatch::Instance().Forget(phys_id);
    detail::CloseSectionBacking(backing);
    console_insn::InvalidatePermissionCache();
    XMemChange change;
    change.kind = XMemChangeKind::Free;
    change.size = size;
    change.phys_id = phys_id;
    Emit(change);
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
    UnifiedMemoryBlock block{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto pit = physical_.find(phys_id);
        if (pit == physical_.end()) {
            return Status::Error(StatusCode::NotFound, "Unknown physical memory region");
        }
        PhysicalMemoryRegion& region = pit->second;
        if ((phys_offset % kPhysicalPageBytes) != 0) {
            return Status::Error(StatusCode::InvalidArgument, "Physical offset must be 64 KB aligned");
        }
        const size_t aligned_size = AlignUp(size, static_cast<size_t>(region.page_size));
        if (phys_offset > region.size || aligned_size > region.size - phys_offset) {
            return Status::Error(StatusCode::InvalidArgument, "Virtual mapping exceeds physical region bounds");
        }

#if defined(_WIN32)
        const DWORD off_hi = static_cast<DWORD>((static_cast<uint64_t>(phys_offset) >> 32) & 0xFFFFFFFFu);
        const DWORD off_lo = static_cast<DWORD>(phys_offset & 0xFFFFFFFFu);
        void* view = MapViewOfFile(static_cast<HANDLE>(region.os_handle), FILE_MAP_ALL_ACCESS, off_hi, off_lo,
                                   aligned_size);
        if (!view) {
            return Status::Error(StatusCode::OutOfMemory, "MapViewOfFile failed for physical-virtual alias");
        }
#else
        void* view = static_cast<uint8_t*>(region.os_handle) + phys_offset;
#endif

        const size_t alignment = static_cast<size_t>(region.page_size);
        const GpuVirtualAddress va = AlignUp(static_cast<size_t>(next_gpu_va_), alignment);
        next_gpu_va_ = va + aligned_size;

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

        // A view of a physical page is where a title's writes to it happen,
        // and the host cannot watch a section view: every 64 KiB frame of the
        // view is protected read-only, under the region's id and the frame's
        // offset in the region, so a write through this view and a write
        // through any other view of the same frame name the same frame.
        if (options_.dirty_page_tracking) {
            const size_t frames = aligned_size / kPhysicalPageBytes;
            const uint32_t first_frame = static_cast<uint32_t>(phys_offset / kPhysicalPageBytes);
            for (size_t i = 0; i < frames; ++i) {
                const size_t bytes = std::min<size_t>(static_cast<size_t>(kPhysicalPageBytes),
                                                      aligned_size - i * kPhysicalPageBytes);
                (void)XMemDirtyPageWatch::Instance().Watch(
                    static_cast<uint8_t*>(view) + i * kPhysicalPageBytes, bytes, phys_id,
                    static_cast<uint32_t>(first_frame + i));
            }
        }
    }
    out_block = block;
    console_insn::InvalidatePermissionCache();

    XMemChange change;
    change.kind = XMemChangeKind::Map;
    change.gpu_va = block.gpu_va;
    change.host_ptr = block.host_ptr;
    change.size = block.size;
    change.phys_id = phys_id;
    change.phys_offset = phys_offset;
    Emit(change);
    return Status::Ok();
}

Status UnifiedMemoryManager::UnmapVirtual(GpuVirtualAddress gpu_va) {
    UnifiedMemoryBlock block{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = blocks_.find(gpu_va);
        if (it == blocks_.end() || it->second.phys_id == 0) {
            return Status::Error(StatusCode::NotFound, "Unknown aliased virtual address");
        }
        block = it->second;
        auto pit = physical_.find(it->second.phys_id);
        if (pit != physical_.end() && pit->second.active_mappings > 0) {
            --pit->second.active_mappings;
        }
        // The pages leave the watch before the view does: an address that no
        // longer holds the frame must not be re-protected for it.
        if (options_.dirty_page_tracking) {
            XMemDirtyPageWatch::Instance().Unwatch(block.host_ptr, block.size);
        }
#if defined(_WIN32)
        UnmapViewOfFile(block.host_ptr);
#endif
        total_allocated_bytes_ -= block.size;
        blocks_.erase(it);
    }
    console_insn::InvalidatePermissionCache();

    XMemChange change;
    change.kind = XMemChangeKind::Unmap;
    change.gpu_va = gpu_va;
    change.host_ptr = block.host_ptr;
    change.size = block.size;
    change.phys_id = block.phys_id;
    change.phys_offset = block.phys_offset;
    Emit(change);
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

// ---------------------------------------------------------------------------
// Where the physical memory lives, and the pages a view was written to
// ---------------------------------------------------------------------------

const char* UnifiedMemoryManager::SectionBackingName() const noexcept {
    return XMemSectionBackingName(options_);
}

size_t UnifiedMemoryManager::FileBackedSectionCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t live = 0;
    for (const auto& entry : physical_) {
        if (entry.second.os_handle && !entry.second.file_path.empty()) {
            ++live;
        }
    }
    return live;
}

std::string UnifiedMemoryManager::PhysicalSectionPath(uint64_t phys_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = physical_.find(phys_id);
    if (it == physical_.end()) {
        return std::string();
    }
    return it->second.file_path;
}

size_t UnifiedMemoryManager::WatchedPageCount() const {
    if (!options_.dirty_page_tracking) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    size_t pages = 0;
    for (const auto& entry : physical_) {
        pages += XMemDirtyPageWatch::Instance().WatchedPageCountFor(entry.first);
    }
    return pages;
}

uint64_t UnifiedMemoryManager::DirtyFaultCount() const {
    if (!options_.dirty_page_tracking) {
        return 0;
    }
    return XMemDirtyPageWatch::Instance().HandledFaultCount();
}

}  // namespace blackwall
