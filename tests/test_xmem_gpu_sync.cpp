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
//    when the region is freed;
//  * F30, with no host API behind it: a shadow larger than the staging chunk is
//    planned as several bounded passes that carry every byte exactly once, the
//    shadow pool is held to the device's budget and drops the least recently used
//    one to make room, a heap placement that aliases is told from one that runs
//    past the heap or lands unaligned, and the process-wide page registry both
//    shims share counts what it is given.
#include "sx_check.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "blackwall/gpu/coherence.h"
#include "blackwall/kernel/xmem_mapping.h"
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

// ---------------------------------------------------------------------------
// F30: the plans the shims run, checked with no device and no host API
// ---------------------------------------------------------------------------

void TestChunkedStagingPlan() {
    using blackwall::gpu::kShadowStagingChunkBytes;
    using blackwall::gpu::PlanChunkedShadowStaging;
    using blackwall::gpu::ShadowStageCopy;
    using blackwall::gpu::ShadowUploadRange;

    std::vector<ShadowUploadRange> ranges;
    std::vector<ShadowStageCopy> copies;

    // A resource with no size, a staging buffer with no room and an empty plan
    // are refused rather than answered with a plan that copies nothing.
    ranges = {ShadowUploadRange{0, 4096}};
    SX_REQUIRE(!PlanChunkedShadowStaging(0, ranges, 4096, copies).ok());
    SX_REQUIRE(!PlanChunkedShadowStaging(8192, ranges, 0, copies).ok());
    SX_REQUIRE(!PlanChunkedShadowStaging(8192, {}, 4096, copies).ok());
    ranges = {ShadowUploadRange{8192, 16}};
    SX_REQUIRE(!PlanChunkedShadowStaging(8192, ranges, 4096, copies).ok());

    // A range larger than the staging buffer is carried in order, in as many
    // pieces as it takes, each of them inside the buffer.
    ranges = {ShadowUploadRange{0, 10 * 1024 * 1024}};
    SX_REQUIRE(PlanChunkedShadowStaging(10 * 1024 * 1024, ranges, kShadowStagingChunkBytes,
                                        copies)
                   .ok());
    SX_REQUIRE(copies.size() == 3);
    uint64_t covered = 0;
    uint32_t batch = 0;
    for (const ShadowStageCopy& copy : copies) {
        SX_REQUIRE(copy.range.size <= kShadowStagingChunkBytes);
        SX_REQUIRE(copy.range.offset == covered);
        SX_REQUIRE(copy.batch >= batch);
        batch = copy.batch;
        covered += copy.range.size;
    }
    SX_REQUIRE(covered == 10ull * 1024 * 1024);
    SX_REQUIRE(batch == 2);

    // Two ranges that fit in one pass share it, and their staging extents do not
    // overlap; the third does not fit and starts the next pass.
    ranges = {ShadowUploadRange{0, 2048}, ShadowUploadRange{8192, 2048},
              ShadowUploadRange{16384, 4096}};
    SX_REQUIRE(PlanChunkedShadowStaging(32768, ranges, 4096, copies).ok());
    SX_REQUIRE(copies.size() == 3);
    SX_REQUIRE(copies[0].batch == 0);
    SX_REQUIRE(copies[0].staging_offset == 0);
    SX_REQUIRE(copies[1].batch == 0);
    SX_REQUIRE(copies[1].staging_offset == 2048);
    SX_REQUIRE(copies[2].batch == 1);
    SX_REQUIRE(copies[2].staging_offset == 0);

    // A range that exactly fills what is left of a pass shares it; one byte more
    // starts the next pass rather than overlapping the bytes already staged.
    ranges = {ShadowUploadRange{0, 3072}, ShadowUploadRange{4096, 1024}};
    SX_REQUIRE(PlanChunkedShadowStaging(8192, ranges, 4096, copies).ok());
    SX_REQUIRE(copies.size() == 2);
    SX_REQUIRE(copies[0].batch == 0);
    SX_REQUIRE(copies[1].batch == 0);
    SX_REQUIRE(copies[1].staging_offset == 3072);
    ranges = {ShadowUploadRange{0, 3072}, ShadowUploadRange{4096, 1025}};
    SX_REQUIRE(PlanChunkedShadowStaging(8192, ranges, 4096, copies).ok());
    SX_REQUIRE(copies.size() == 3);
    SX_REQUIRE(copies[2].batch == 1);
    SX_REQUIRE(copies[2].staging_offset == 0);
    SX_REQUIRE(copies[2].range.offset == 4096 + 1024);

    // A range that runs past the resource is clipped to it, and a range that
    // starts past it is dropped.
    ranges = {ShadowUploadRange{1024, 8192}, ShadowUploadRange{65536, 1024}};
    SX_REQUIRE(PlanChunkedShadowStaging(4096, ranges, 4096, copies).ok());
    SX_REQUIRE(copies.size() == 1);
    SX_REQUIRE(copies[0].range.offset == 1024);
    SX_REQUIRE(copies[0].range.size == 3072);

    // Every byte of every range is carried exactly once, whatever the split.
    ranges = {ShadowUploadRange{0, 5000}, ShadowUploadRange{5000, 3000},
              ShadowUploadRange{9000, 1000}};
    SX_REQUIRE(PlanChunkedShadowStaging(16384, ranges, 1024, copies).ok());
    uint64_t total = 0;
    for (size_t i = 0; i < copies.size(); ++i) {
        SX_REQUIRE(copies[i].range.size <= 1024);
        total += copies[i].range.size;
        if (i != 0) {
            // In order and never overlapping: a pass cannot stage a byte twice.
            const uint64_t previous_end =
                copies[i - 1].range.offset + copies[i - 1].range.size;
            SX_REQUIRE(copies[i].range.offset >= previous_end);
        }
    }
    SX_REQUIRE(total == 9000);
}

void TestShadowResidency() {
    using blackwall::gpu::DecideShadowResidency;

    // A device that answers no budget falls back to the caller's ceiling, and a
    // request under it is admitted with nothing evicted.
    auto decision = DecideShadowResidency(0, 0, 1024, 4096);
    SX_REQUIRE(decision.admit);
    SX_REQUIRE(decision.evict_bytes == 0);
    SX_REQUIRE(decision.pool_limit == 4096);

    // A budget of 100 MiB admits shadows up to half of it.
    const uint64_t budget = 100ull * 1024 * 1024;
    decision = DecideShadowResidency(budget, 0, 10ull * 1024 * 1024, 0);
    SX_REQUIRE(decision.admit);
    SX_REQUIRE(decision.evict_bytes == 0);
    SX_REQUIRE(decision.pool_limit == budget / 2);

    // A request that overruns the pool is admitted by evicting exactly the
    // overflow, and never by evicting more than it needs.
    decision = DecideShadowResidency(budget, budget / 2 - 1024, 4096, 0);
    SX_REQUIRE(decision.admit);
    SX_REQUIRE(decision.evict_bytes == 3072);

    // A request larger than the pool's whole limit can never fit, so it is
    // refused rather than paid for with every other shadow.
    decision = DecideShadowResidency(budget, 0, budget / 2 + 1, 0);
    SX_REQUIRE(!decision.admit);

    // A request of no bytes is nothing to admit and nothing to evict.
    decision = DecideShadowResidency(budget, 0, 0, 0);
    SX_REQUIRE(!decision.admit);
    SX_REQUIRE(decision.evict_bytes == 0);
}

void TestHeapPlacement() {
    using blackwall::gpu::HeapPlacement;
    using blackwall::gpu::HeapPlacementOutcome;
    using blackwall::gpu::PlanHeapPlacement;

    const uint64_t heap = 1024 * 1024;
    std::vector<HeapPlacement> existing;

    // A range inside an empty heap is placed and aliases nothing.
    auto plan = PlanHeapPlacement(heap, 65536, 0, 65536, existing);
    SX_REQUIRE(plan.outcome == HeapPlacementOutcome::Placed);
    SX_REQUIRE(plan.aliased_bytes == 0);

    // A second placement at the same offset is the console's transient reuse.
    existing = {HeapPlacement{0, 65536}};
    plan = PlanHeapPlacement(heap, 65536, 0, 65536, existing);
    SX_REQUIRE(plan.outcome == HeapPlacementOutcome::Aliased);
    SX_REQUIRE(plan.aliased_bytes == 65536);

    // A partial overlap aliases only the bytes it shares, and a placement that
    // overlaps two others sums both.
    existing = {HeapPlacement{0, 65536}, HeapPlacement{131072, 65536}};
    plan = PlanHeapPlacement(heap, 32768, 32768, 131072, existing);
    SX_REQUIRE(plan.outcome == HeapPlacementOutcome::Aliased);
    SX_REQUIRE(plan.aliased_bytes == 32768 + 32768);

    // A placement beside them aliases nothing.
    plan = PlanHeapPlacement(heap, 65536, 262144, 65536, existing);
    SX_REQUIRE(plan.outcome == HeapPlacementOutcome::Placed);

    // A range that runs past the heap is out of range, including one whose end
    // would wrap.
    plan = PlanHeapPlacement(heap, 65536, heap - 65536, 131072, existing);
    SX_REQUIRE(plan.outcome == HeapPlacementOutcome::OutOfRange);
    plan = PlanHeapPlacement(heap, 1, heap - 1024, 4096, existing);
    SX_REQUIRE(plan.outcome == HeapPlacementOutcome::OutOfRange);
    plan = PlanHeapPlacement(heap, 0, ~0ull - 1, 4, existing);
    SX_REQUIRE(plan.outcome == HeapPlacementOutcome::Refused ||
               plan.outcome == HeapPlacementOutcome::OutOfRange);

    // An offset that is not a multiple of the alignment is refused as such.
    plan = PlanHeapPlacement(heap, 65536, 32768, 65536, existing);
    SX_REQUIRE(plan.outcome == HeapPlacementOutcome::Misaligned);

    // A zero size, a zero heap and an alignment that is not a power of two
    // cannot describe a placement.
    SX_REQUIRE(PlanHeapPlacement(heap, 65536, 0, 0, existing).outcome ==
               HeapPlacementOutcome::Refused);
    SX_REQUIRE(PlanHeapPlacement(0, 65536, 0, 65536, existing).outcome ==
               HeapPlacementOutcome::Refused);
    SX_REQUIRE(PlanHeapPlacement(heap, 65535, 0, 65536, existing).outcome ==
               HeapPlacementOutcome::Refused);

    // A placement of the heap's whole size fits exactly.
    plan = PlanHeapPlacement(heap, heap, 0, heap, {});
    SX_REQUIRE(plan.outcome == HeapPlacementOutcome::Placed);
}

void TestSharedPageRegistry() {
    auto& registry = blackwall::SharedXMemPageRegistry();
    registry.Clear();
    SX_REQUIRE(registry.Count() == 0);

    // A host page range and a GPU heap are counted apart, and the frames are
    // the console's 64 KiB ones.
    SX_REQUIRE(registry
                   .Register(0x10000000ull, 256 * 1024, blackwall::kXMemPageRegistryKindHostPages,
                             true)
                   .ok());
    SX_REQUIRE(registry
                   .Register(0x20000000ull, 3 * 1024 * 1024,
                             blackwall::kXMemPageRegistryKindGpuHeap, true)
                   .ok());
    SX_REQUIRE(registry.Count() == 2);
    auto snapshot = registry.Snapshot();
    SX_REQUIRE(snapshot.ranges == 2);
    SX_REQUIRE(snapshot.host_ranges == 1);
    SX_REQUIRE(snapshot.heap_ranges == 1);
    SX_REQUIRE(snapshot.bytes == 256 * 1024 + 3 * 1024 * 1024);
    SX_REQUIRE(snapshot.pages == 4 + 48);
    SX_REQUIRE(snapshot.gpu_ranges == 2);
    SX_REQUIRE(snapshot.gpu_bytes == snapshot.bytes);

    // Registering a base again replaces the record it had rather than counting
    // it twice, and a range of no bytes is refused.
    SX_REQUIRE(registry
                   .Register(0x10000000ull, 64 * 1024, blackwall::kXMemPageRegistryKindHostPages,
                             true)
                   .ok());
    SX_REQUIRE(registry.Count() == 2);
    SX_REQUIRE(registry.Snapshot().pages == 1 + 48);
    SX_REQUIRE(!registry.Register(0, 0, blackwall::kXMemPageRegistryKindHostPages, false).ok());

    // An unknown base is not a range and the error says so; the other ranges are
    // untouched by the refusal.
    SX_REQUIRE(!registry.Unregister(0x30000000ull).ok());
    SX_REQUIRE(registry.Count() == 2);
    SX_REQUIRE(registry.Unregister(0x10000000ull).ok());
    SX_REQUIRE(registry.Count() == 1);
    registry.Clear();
    SX_REQUIRE(registry.Count() == 0);
}

}  // namespace

int main() {
    TestChunkedStagingPlan();
    TestShadowResidency();
    TestHeapPlacement();
    TestSharedPageRegistry();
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
