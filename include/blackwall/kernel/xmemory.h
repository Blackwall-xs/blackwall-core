// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/core/types.h"
#include "blackwall/kernel/xmem_sections.h"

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
    // The file behind the section when the run asked for file-backed
    // sections; empty for a pagefile-backed section.
    std::string file_path;
};

// A byte range of a block or a physical region: the first byte and a size.
struct XMemByteRange {
    uint64_t offset = 0;
    uint64_t size = 0;
};

// What the memory layer tells its subscriber about.
enum class XMemChangeKind : uint32_t {
    Allocate = 0,
    Free,
    Map,
    Unmap,
    Dirty,
    Count,
};

const char* XMemChangeKindName(XMemChangeKind kind) noexcept;

// One change of the guest's memory.
//
// `gpu_va`, `host_ptr` and `size` describe the block or mapping the change is
// about; `phys_id` and `phys_offset` name the physical region behind it when
// the change is a physical one. `dirty` is set on a Dirty change only, and
// names the ranges the title wrote since the last time they were asked for;
// it is owned by the caller and is valid for the duration of the call.
struct XMemChange {
    XMemChangeKind kind = XMemChangeKind::Allocate;
    GpuVirtualAddress gpu_va = 0;
    void* host_ptr = nullptr;
    size_t size = 0;
    uint64_t phys_id = 0;
    size_t phys_offset = 0;
    const std::vector<XMemByteRange>* dirty = nullptr;
};

// The subscriber the memory layer reports its changes to: the GPU's side of
// the memory model (`gpu::XMemShadowSync`), which turns them into the shadows
// a submission uploads from.
using XMemChangeSink = std::function<void(const XMemChange&)>;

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
    // Issue #1074: the host pointer came from VirtualAlloc with MEM_LARGE_PAGES
    // and is released with VirtualFree rather than the aligned allocator.
    bool host_virtual_alloc = false;
};

// Emulates Scarlett's unified CPU/GPU virtual address space (64KB/2MB/4MB title memory pools
// and physical-virtual page aliasing).
class UnifiedMemoryManager {
public:
    explicit UnifiedMemoryManager(XMemSectionOptions options = XMemSectionOptionsFromEnvironment());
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

    // The ranges of the physical region `phys_id` the title wrote through a
    // view of it since the last call, in the region's own coordinates. A write
    // through any view of a page - the console aliases one physical page into
    // as many virtual addresses as it likes - is a write to that page, so the
    // ranges do not name a view. Refused when the run did not ask for the
    // read-only dirty-page watch.
    Status TakePhysicalDirtyRanges(uint64_t phys_id, std::vector<XMemByteRange>& out);

    // ------------------------------------------------------------------
    // Where the physical memory lives, and who hears about it
    // ------------------------------------------------------------------

    // The subscriber the changes above are reported to, or an empty function.
    void SetChangeSink(XMemChangeSink sink);

    // The options this manager was made with.
    const XMemSectionOptions& SectionOptions() const noexcept { return options_; }

    // "file-backed" or "pagefile-backed", whichever this manager makes.
    const char* SectionBackingName() const noexcept;

    // The number of physical regions whose section is alive and file-backed.
    size_t FileBackedSectionCount() const;

    // The section file behind a region, empty when the manager is
    // pagefile-backed or the region has no section.
    std::string PhysicalSectionPath(uint64_t phys_id) const;

    // The host pages of this manager's physical views that the read-only watch
    // holds, and the writes the handler has answered.
    size_t WatchedPageCount() const;
    uint64_t DirtyFaultCount() const;

    size_t TotalAllocatedBytes() const;
    size_t ActiveAllocationCount() const;
    size_t TotalPhysicalBytes() const;
    size_t ActivePhysicalCount() const;

private:
    // Tells the subscriber, with the lock not held, so a sink may call back in.
    void Emit(XMemChange change, const std::vector<XMemByteRange>* dirty = nullptr) const;

    mutable std::mutex mutex_;
    GpuVirtualAddress next_gpu_va_ = 0x0000010000000000ull;
    uint64_t next_phys_id_ = 1;
    size_t total_allocated_bytes_ = 0;
    size_t total_physical_bytes_ = 0;
    std::unordered_map<GpuVirtualAddress, UnifiedMemoryBlock> blocks_;
    std::unordered_map<uint64_t, PhysicalMemoryRegion> physical_;
    XMemSectionOptions options_;
    mutable XMemChangeSink sink_;
};

}  // namespace blackwall
