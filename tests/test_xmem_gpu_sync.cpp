// F1 - the memory layer's changes reaching the GPU's side of the memory model.
//
// What is checked here:
//  * an allocation, a mapping, an unmapping and a free each reach the shadow
//    adapter and make or drop the shadow they name;
//  * the frames a title wrote through a view of a physical region are the ones
//    the shadow reports dirty, in the view's own coordinates;
//  * a second view of the same region - the console's aliasing - is marked for
//    the pages it covers and not for the pages it does not;
//  * a block the host allocated reports its writes the same way;
//  * the physical region can live in a file of the run's own, and the file goes
//    when the region is freed.
#include "sx_check.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "blackwall/gpu/coherence.h"
#include "blackwall/kernel/xmemory.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace {

using namespace blackwall;

#if defined(_WIN32)

bool FileExists(const std::string& path) {
    return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::string TestDirectory() {
    return std::string(BLACKWALL_BINARY_DIR) + "\\xmem_shadow_sync_test";
}

void TestShadowsFollowTheMemoryLayer() {
    XMemSectionOptions options;
    options.dirty_page_tracking = true;
    UnifiedMemoryManager memory(options);
    gpu::ShadowBuffers shadows;
    gpu::XMemShadowSync bridge(shadows);
    SX_REQUIRE(bridge.Attach(memory).ok());
    SX_REQUIRE(bridge.attached());

    uint64_t phys_id = 0;
    SX_REQUIRE(memory.AllocatePhysical(256 * 1024, MemoryPageSize::Page64KB, true, phys_id).ok());
    SX_REQUIRE(shadows.Count() == 0);  // a region is not a shadow: a view of it is

    UnifiedMemoryBlock view_a;
    SX_REQUIRE(memory.MapVirtual(phys_id, 0, 256 * 1024, false, view_a).ok());
    SX_REQUIRE(shadows.Count() == 1);

    // Nothing written: no frame is dirty and no shadow range is.
    std::vector<XMemByteRange> dirty;
    SX_REQUIRE(memory.TakePhysicalDirtyRanges(phys_id, dirty).ok());
    SX_REQUIRE(dirty.empty());
    std::vector<gpu::DirtyRange> ranges;
    SX_REQUIRE(bridge.TakeDirtyRanges(view_a.gpu_va, ranges).ok());
    SX_REQUIRE(ranges.empty());

    // A write into the second 64 KiB frame of the region is that frame, and the
    // shadow of the view that covers it is marked with it.
    auto* page_a = static_cast<uint8_t*>(view_a.host_ptr);
    page_a[70000] ^= 0xFF;
    SX_REQUIRE(memory.TakePhysicalDirtyRanges(phys_id, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front().offset == 65536);
    SX_REQUIRE(dirty.front().size == 65536);
    SX_REQUIRE(bridge.TakeDirtyRanges(view_a.gpu_va, ranges).ok());
    SX_REQUIRE(ranges.size() == 1);
    SX_REQUIRE(ranges.front().offset == 65536);
    SX_REQUIRE(ranges.front().size == 65536);
    // Reported once, then the next ask has nothing.
    SX_REQUIRE(bridge.TakeDirtyRanges(view_a.gpu_va, ranges).ok());
    SX_REQUIRE(ranges.empty());

    // A second view of the same region aliases the same frames. A write through
    // it names the frame, and both views' shadows carry it.
    UnifiedMemoryBlock view_b;
    SX_REQUIRE(memory.MapVirtual(phys_id, 0, 128 * 1024, false, view_b).ok());
    SX_REQUIRE(shadows.Count() == 2);
    auto* page_b = static_cast<uint8_t*>(view_b.host_ptr);
    page_b[4096] ^= 0xFF;
    SX_REQUIRE(memory.TakePhysicalDirtyRanges(phys_id, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front().offset == 0);
    SX_REQUIRE(bridge.TakeDirtyRanges(view_a.gpu_va, ranges).ok());
    SX_REQUIRE(ranges.size() == 1);
    SX_REQUIRE(ranges.front().offset == 0);
    SX_REQUIRE(bridge.TakeDirtyRanges(view_b.gpu_va, ranges).ok());
    SX_REQUIRE(ranges.size() == 1);
    SX_REQUIRE(ranges.front().offset == 0);

    // A view that does not cover the frame the title wrote is not marked with
    // it: the third view starts one frame in and is one frame long, and the
    // write lands three frames in.
    SX_REQUIRE(memory.UnmapVirtual(view_b.gpu_va).ok());
    SX_REQUIRE(shadows.Count() == 1);
    UnifiedMemoryBlock view_c;
    SX_REQUIRE(memory.MapVirtual(phys_id, 65536, 65536, false, view_c).ok());
    page_a[196608] ^= 0xFF;
    SX_REQUIRE(memory.TakePhysicalDirtyRanges(phys_id, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front().offset == 196608);
    SX_REQUIRE(bridge.TakeDirtyRanges(view_a.gpu_va, ranges).ok());
    SX_REQUIRE(ranges.size() == 1);
    SX_REQUIRE(ranges.front().offset == 196608);
    SX_REQUIRE(bridge.TakeDirtyRanges(view_c.gpu_va, ranges).ok());
    SX_REQUIRE(ranges.empty());

    // Unmapping a view drops its shadow; the region stays until the last view
    // is gone.
    const gpu::XMemShadowSync::Stats before = bridge.GetStats();
    SX_REQUIRE(memory.UnmapVirtual(view_c.gpu_va).ok());
    SX_REQUIRE(memory.UnmapVirtual(view_a.gpu_va).ok());
    SX_REQUIRE(shadows.Count() == 0);
    SX_REQUIRE(memory.ActivePhysicalCount() == 1);
    SX_REQUIRE(memory.FreePhysical(phys_id).ok());
    SX_REQUIRE(memory.ActivePhysicalCount() == 0);
    const gpu::XMemShadowSync::Stats after = bridge.GetStats();
    SX_REQUIRE(after.unmappings == before.unmappings + 2);
    SX_REQUIRE(after.shadows_dropped == before.shadows_dropped + 2);
    SX_REQUIRE(after.frees == before.frees + 1);
    SX_REQUIRE(after.allocations == 1);
    SX_REQUIRE(after.mappings == 3);
    SX_REQUIRE(after.dirty_changes == 3);
    SX_REQUIRE(after.dirty_bytes > 0);

    // A block the host allocated itself reports its writes the same way, from
    // the host's own write watch.
    UnifiedMemoryBlock block;
    SX_REQUIRE(memory.Allocate(64 * 1024, MemoryPageSize::Page64KB, true, false, block).ok());
    SX_REQUIRE(shadows.Count() == 1);
    std::memset(block.host_ptr, 0xAB, 4096);
    std::vector<std::pair<uint64_t, uint64_t>> block_dirty;
    SX_REQUIRE(memory.TakeDirtyRanges(block.gpu_va, block_dirty).ok());
    SX_REQUIRE(!block_dirty.empty());
    SX_REQUIRE(bridge.TakeDirtyRanges(block.gpu_va, ranges).ok());
    SX_REQUIRE(!ranges.empty());
    SX_REQUIRE(ranges.front().offset == 0);
    SX_REQUIRE(ranges.front().size >= 4096);
    SX_REQUIRE(memory.Free(block.gpu_va).ok());
    SX_REQUIRE(shadows.Count() == 0);

    // Detached, the adapter hears nothing more.
    const gpu::XMemShadowSync::Stats detached = bridge.GetStats();
    bridge.Detach();
    SX_REQUIRE(!bridge.attached());
    uint64_t second = 0;
    SX_REQUIRE(memory.AllocatePhysical(64 * 1024, MemoryPageSize::Page64KB, true, second).ok());
    SX_REQUIRE(bridge.GetStats().allocations == detached.allocations);
    SX_REQUIRE(memory.FreePhysical(second).ok());
}

void TestFileBackedRegionReachesTheShadow() {
    const std::string directory = TestDirectory();
    CreateDirectoryA(directory.c_str(), nullptr);
    WIN32_FIND_DATAA found{};
    HANDLE search = FindFirstFileA((directory + "\\*").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (std::strcmp(found.cFileName, ".") != 0 && std::strcmp(found.cFileName, "..") != 0) {
                DeleteFileA((directory + "\\" + found.cFileName).c_str());
            }
        } while (FindNextFileA(search, &found));
        FindClose(search);
    }

    XMemSectionOptions options;
    options.file_backed_sections = true;
    options.directory = directory;
    options.dirty_page_tracking = true;
    UnifiedMemoryManager memory(options);
    SX_REQUIRE(std::strcmp(memory.SectionBackingName(), "file-backed") == 0);
    SX_REQUIRE(memory.FileBackedSectionCount() == 0);

    uint64_t phys_id = 0;
    SX_REQUIRE(memory.AllocatePhysical(2 * 1024 * 1024, MemoryPageSize::Page2MB, true, phys_id).ok());
    const std::string path = memory.PhysicalSectionPath(phys_id);
    SX_REQUIRE(!path.empty());
    SX_REQUIRE(path.rfind(directory + "\\", 0) == 0);
    SX_REQUIRE(FileExists(path));
    SX_REQUIRE(memory.FileBackedSectionCount() == 1);

    gpu::ShadowBuffers shadows;
    gpu::XMemShadowSync bridge(shadows);
    SX_REQUIRE(bridge.Attach(memory).ok());
    UnifiedMemoryBlock view;
    SX_REQUIRE(memory.MapVirtual(phys_id, 0, 2 * 1024 * 1024, false, view).ok());
    auto* page = static_cast<uint8_t*>(view.host_ptr);
    page[0] ^= 0xFF;
    std::vector<XMemByteRange> dirty;
    SX_REQUIRE(memory.TakePhysicalDirtyRanges(phys_id, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(memory.WatchedPageCount() == (2 * 1024 * 1024 / 4096));
    SX_REQUIRE(memory.DirtyFaultCount() > 0);

    SX_REQUIRE(memory.UnmapVirtual(view.gpu_va).ok());
    SX_REQUIRE(memory.FreePhysical(phys_id).ok());
    SX_REQUIRE(memory.FileBackedSectionCount() == 0);
    SX_REQUIRE(!FileExists(path));
    bridge.Detach();
}

void TestDirtyTrackingIsOptIn() {
    UnifiedMemoryManager memory;  // the environment's options: nothing set
    uint64_t phys_id = 0;
    SX_REQUIRE(memory.AllocatePhysical(64 * 1024, MemoryPageSize::Page64KB, true, phys_id).ok());
    UnifiedMemoryBlock view;
    SX_REQUIRE(memory.MapVirtual(phys_id, 0, 64 * 1024, false, view).ok());
    auto* page = static_cast<uint8_t*>(view.host_ptr);
    page[0] = 0x3C;  // a plain write: no watch, no fault
    SX_REQUIRE(page[0] == 0x3C);
    std::vector<XMemByteRange> dirty;
    const Status taken = memory.TakePhysicalDirtyRanges(phys_id, dirty);
    SX_REQUIRE(!taken.ok());
    SX_REQUIRE(taken.code == StatusCode::NotImplemented);
    SX_REQUIRE(memory.WatchedPageCount() == 0);
    SX_REQUIRE(memory.UnmapVirtual(view.gpu_va).ok());
    SX_REQUIRE(memory.FreePhysical(phys_id).ok());
}

#else

void RunOnWindowsOnly() {
    std::printf("The physical sections and the read-only watch need Windows\n");
}

#endif

}  // namespace

int main() {
#if defined(_WIN32)
    TestDirtyTrackingIsOptIn();
    TestShadowsFollowTheMemoryLayer();
    TestFileBackedRegionReachesTheShadow();
#else
    RunOnWindowsOnly();
#endif
    std::printf("test_xmem_gpu_sync: ok\n");
    return 0;
}
