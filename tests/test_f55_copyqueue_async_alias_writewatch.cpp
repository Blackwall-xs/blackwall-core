#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <thread>
#include <chrono>

#include "blackwall/gpu/coherence.h"
#include "blackwall/kernel/xmem_mapping.h"

namespace {

using namespace blackwall;
using gpu::ByteRun;
using gpu::CopyQueueFeedOptions;
using gpu::CopyQueueFeedPlan;
using gpu::CopyQueueFeeder;
using gpu::PlanCopyQueueFeeding;
using gpu::ShadowUploadRange;
using gpu::UavReadbackDiff;
using gpu::UavReadbackSnapshot;
using gpu::kShadowStagingChunkBytes;

constexpr uint64_t kPage = kXMemPageBytes;  // 64 KiB

// The two bounds the runner plans a shadowed buffer's copies with. They are the
// shim's own per-buffer numbers (src/shims/d3d12_xs_shim.cpp), not library
// constants, so the test states them here: a gap of one 4 KiB page is copied as
// one range, and one submission records at most 64 copies for one buffer.
constexpr uint64_t kShadowCoalesceBytes = 4096;
constexpr size_t kMaxShadowRangesPerSubmit = 64;

// Test COPY queue feeder with fence handoff before graphics/compute consumption.
void TestCopyQueueFeederFenceHandoff() {
    CopyQueueFeeder feeder(kShadowStagingChunkBytes, 4);

    SX_REQUIRE(feeder.slots() == 4);
    SX_REQUIRE(feeder.slots_free() == 4);
    SX_REQUIRE(feeder.slots_in_flight() == 0);
    SX_REQUIRE(feeder.completed_fence() == 0);

    uint32_t slot = 99;
    uint64_t fence = 0;

    // Acquire slots for 4 passes
    SX_REQUIRE(feeder.AcquireSlot(1024 * 1024, slot, fence));
    SX_REQUIRE(slot == 0);
    SX_REQUIRE(fence == 1);
    SX_REQUIRE(feeder.slots_in_flight() == 1);

    SX_REQUIRE(feeder.AcquireSlot(2 * 1024 * 1024, slot, fence));
    SX_REQUIRE(slot == 1);
    SX_REQUIRE(fence == 2);

    SX_REQUIRE(feeder.AcquireSlot(3 * 1024 * 1024, slot, fence));
    SX_REQUIRE(slot == 2);
    SX_REQUIRE(fence == 3);

    SX_REQUIRE(feeder.AcquireSlot(4 * 1024 * 1024, slot, fence));
    SX_REQUIRE(slot == 3);
    SX_REQUIRE(fence == 4);

    SX_REQUIRE(feeder.slots_in_flight() == 4);
    SX_REQUIRE(feeder.slots_free() == 0);

    // Ring is full - next acquire should fail
    SX_REQUIRE(!feeder.AcquireSlot(1024 * 1024, slot, fence));
    feeder.ReportStall();
    SX_REQUIRE(feeder.GetStats().stalls == 1);

    // Complete through fence 2 - slots 0 and 1 should be free
    feeder.CompleteThrough(2);
    SX_REQUIRE(feeder.completed_fence() == 2);
    SX_REQUIRE(feeder.slots_in_flight() == 2);
    SX_REQUIRE(feeder.slots_free() == 2);

    // Should be able to acquire again
    SX_REQUIRE(feeder.AcquireSlot(1024 * 1024, slot, fence));
    SX_REQUIRE(slot == 0);
    SX_REQUIRE(fence == 5);

    feeder.CompleteThrough(100);
    SX_REQUIRE(feeder.slots_in_flight() == 0);
    SX_REQUIRE(feeder.slots_free() == 4);
    // `slots_released` counts releases, not acquisitions: slots 0 and 1 came
    // back at fence 2, slot 0 came back a second time at fence 100, and slots 2
    // and 3 came back at fence 100 as well, so five releases over four slots.
    SX_REQUIRE(feeder.GetStats().slots_released == 5);
    feeder.ReportStallEnded();
    SX_REQUIRE(feeder.GetStats().stall_waits == 1);
}

// Test async relay UAV readback with AVX2 byte-run merging and pre-readback snapshot.
void TestAsyncRelayUavReadback() {
    const uint64_t bytes = 128 * 1024;  // 128 KiB, past AVX2 block size

    std::vector<uint8_t> snapshot(static_cast<size_t>(bytes), 0xAA);
    std::vector<uint8_t> cpu_copy = snapshot;
    std::vector<uint8_t> gpu_copy = snapshot;

    // GPU wrote 200 bytes at offset 10000 that CPU didn't touch
    for (uint64_t i = 10000; i < 10200; ++i) {
        gpu_copy[static_cast<size_t>(i)] = 0xBB;
    }

    // CPU wrote 10 bytes at offset 20000 while GPU was running
    for (uint64_t i = 20000; i < 20010; ++i) {
        cpu_copy[static_cast<size_t>(i)] = 0xCC;
    }

    // Both sides changed same byte to different values (conflict)
    cpu_copy[30000] = 0xDD;
    gpu_copy[30000] = 0xEE;

    // Both sides changed same byte to same value (no diff)
    cpu_copy[40000] = 0xFF;
    gpu_copy[40000] = 0xFF;

    // Test scalar path
    UavReadbackDiff scalar;
    SX_REQUIRE(gpu::DiffUavReadbackScalar(snapshot.data(), cpu_copy.data(), gpu_copy.data(), bytes, kShadowCoalesceBytes, scalar).ok());
    SX_REQUIRE(!scalar.vectorized);
    SX_REQUIRE(scalar.compared_bytes == bytes);
    SX_REQUIRE(scalar.writeback_runs.size() >= 1);  // GPU wrote at 10000-10200
    SX_REQUIRE(scalar.upload_runs.size() >= 1);     // CPU wrote at 20000-20010
    SX_REQUIRE(scalar.conflict_runs.size() >= 1);   // Conflict at 30000

    // Test vectorized path if AVX2 available
    if (gpu::UavDiffVectorizedPathAvailable()) {
        UavReadbackDiff vectorized;
        SX_REQUIRE(gpu::DiffUavReadback(snapshot.data(), cpu_copy.data(), gpu_copy.data(), bytes, kShadowCoalesceBytes, true, vectorized).ok());
        SX_REQUIRE(vectorized.vectorized);
        SX_REQUIRE(vectorized.writeback_runs.size() == scalar.writeback_runs.size());
        SX_REQUIRE(vectorized.upload_runs.size() == scalar.upload_runs.size());
        SX_REQUIRE(vectorized.conflict_runs.size() == scalar.conflict_runs.size());

        // Verify runs match
        for (size_t i = 0; i < scalar.writeback_runs.size(); ++i) {
            SX_REQUIRE(vectorized.writeback_runs[i].offset == scalar.writeback_runs[i].offset);
            SX_REQUIRE(vectorized.writeback_runs[i].size == scalar.writeback_runs[i].size);
        }
    }

    // Test UavReadbackSnapshot capture and diff
    UavReadbackSnapshot capture;
    SX_REQUIRE(!capture.captured());
    SX_REQUIRE(capture.Capture(snapshot.data(), bytes).ok());
    SX_REQUIRE(capture.captured());
    SX_REQUIRE(capture.size() == bytes);

    UavReadbackDiff from_snapshot;
    SX_REQUIRE(capture.Diff(cpu_copy.data(), gpu_copy.data(), kShadowCoalesceBytes, true, from_snapshot).ok());
    SX_REQUIRE(from_snapshot.writeback_runs.size() == scalar.writeback_runs.size());
    SX_REQUIRE(from_snapshot.upload_runs.size() == scalar.upload_runs.size());
    SX_REQUIRE(from_snapshot.conflict_runs.size() == scalar.conflict_runs.size());

    // Test that applying writeback doesn't clobber CPU writes
    std::vector<uint8_t> applied = cpu_copy;
    SX_REQUIRE(gpu::CopyByteRuns(applied.data(), gpu_copy.data(), bytes, from_snapshot.writeback_runs).ok());

    // CPU writes should remain
    SX_REQUIRE(applied[20000] == 0xCC);
    SX_REQUIRE(applied[20009] == 0xCC);
    // GPU writes should be applied
    SX_REQUIRE(applied[10000] == 0xBB);
    SX_REQUIRE(applied[10199] == 0xBB);
    // Conflict byte should remain CPU's value
    SX_REQUIRE(applied[30000] == 0xDD);
}

// Test GPU-owned alias pools from PlanAliasPoolPacking plans
void TestGpuOwnedAliasPools() {
    XMemPageRegistry registry;

    // Two resources that share physical frames
    std::vector<XMemPfn> frames(4, 0);
    for (uint32_t i = 0; i < 4; ++i) {
        frames[i] = 100 + i;
    }
    SX_REQUIRE(registry.RegisterPages(0x10000000ull, 4 * kPage, frames, kPage,
                                      kXMemPageRegistryKindHostPages, true).ok());
    SX_REQUIRE(registry.RegisterPages(0x11000000ull, 4 * kPage, frames, kPage,
                                      kXMemPageRegistryKindHostPages, true).ok());

    // Third resource with its own frames
    std::vector<XMemPfn> own(2, 0);
    own[0] = 200;
    own[1] = 201;
    SX_REQUIRE(registry.RegisterPages(0x12000000ull, 2 * kPage, own, kPage,
                                      kXMemPageRegistryKindHostPages, true).ok());

    XMemAliasPoolOptions options;
    options.heap_bytes = 16 * kPage;
    options.page_bytes = kPage;

    std::vector<XMemAliasPoolResource> resources;
    resources.push_back(XMemAliasPoolResource{1, 0x10000000ull, 4 * kPage, kPage});
    resources.push_back(XMemAliasPoolResource{2, 0x11000000ull, 4 * kPage, kPage});
    resources.push_back(XMemAliasPoolResource{3, 0x12000000ull, 2 * kPage, kPage});

    XMemAliasPoolPlan plan;
    SX_REQUIRE(PlanAliasPoolPacking(registry, resources, options, plan).ok());

    SX_REQUIRE(plan.refused == 0);
    SX_REQUIRE(plan.heaps == 1);
    SX_REQUIRE(plan.placements.size() == 3);
    SX_REQUIRE(plan.placements[0].heap == 0);
    SX_REQUIRE(plan.placements[0].heap_offset == 0);
    SX_REQUIRE(plan.placements[1].heap == 0);
    SX_REQUIRE(plan.placements[1].heap_offset == 0);
    SX_REQUIRE(plan.placements[1].aliased_bytes == 4 * kPage);  // Fully aliased
    SX_REQUIRE(plan.placements[2].heap == 0);
    SX_REQUIRE(plan.placements[2].heap_offset == 4 * kPage);
    SX_REQUIRE(plan.placements[2].aliased_bytes == 0);

    // Test creating host heap from alias pool plan
    // (This would require a real D3D12 device, so we just verify the plan structure)
    SX_REQUIRE(plan.bytes_placed == 10 * kPage);
    SX_REQUIRE(plan.bytes_aliased == 4 * kPage);
    SX_REQUIRE(plan.heap_bytes_used == 6 * kPage);
}

// Test 8 MiB write-watch coalescing (ask_ahead)
void TestWriteWatchCoalescing() {
    // Test that dirty ranges within 8 MiB are merged
    std::vector<gpu::DirtyRange> dirty;
    dirty.push_back({0, 4096});
    dirty.push_back({8192, 4096});  // 4 KiB gap

    std::vector<ShadowUploadRange> plan;
    SX_REQUIRE(gpu::PlanShadowUpload(64 * 1024, dirty, kShadowCoalesceBytes, kMaxShadowRangesPerSubmit, plan).ok());

    // The coalescing rule joins two ranges whose gap is no larger than the
    // coalescing distance, so a 4 KiB gap is one range at the default setting.
    SX_REQUIRE(plan.size() == 1);
    SX_REQUIRE(plan[0].offset == 0);
    SX_REQUIRE(plan[0].size == 12288);

    // With 8 MiB coalesce, they should be merged
    std::vector<ShadowUploadRange> plan_coalesced;
    SX_REQUIRE(gpu::PlanShadowUpload(64 * 1024, dirty, 8ull * 1024 * 1024, kMaxShadowRangesPerSubmit, plan_coalesced).ok());
    SX_REQUIRE(plan_coalesced.size() == 1);
    SX_REQUIRE(plan_coalesced[0].offset == 0);
    SX_REQUIRE(plan_coalesced[0].size == 12288);  // 0 to 12288

    // Test ranges just over 8 MiB apart stay separate
    std::vector<gpu::DirtyRange> dirty_far;
    dirty_far.push_back({0, 4096});
    dirty_far.push_back({9ull * 1024 * 1024, 4096});  // 9 MiB gap

    std::vector<ShadowUploadRange> plan_far;
    SX_REQUIRE(gpu::PlanShadowUpload(16ull * 1024 * 1024, dirty_far, 8ull * 1024 * 1024, kMaxShadowRangesPerSubmit, plan_far).ok());
    SX_REQUIRE(plan_far.size() == 2);
}

// Test overlapping CPU/GPU writes with no clobber
void TestOverlappingCpuGpuWritesNoClobber() {
    const uint64_t bytes = 64 * 1024;

    std::vector<uint8_t> snapshot(bytes, 0x11);
    std::vector<uint8_t> cpu_copy = snapshot;
    std::vector<uint8_t> gpu_copy = snapshot;

    // GPU writes range A
    for (uint64_t i = 1000; i < 2000; ++i) {
        gpu_copy[static_cast<size_t>(i)] = 0xAA;
    }

    // CPU writes range B (adjacent to A, but not overlapping)
    for (uint64_t i = 2000; i < 3000; ++i) {
        cpu_copy[static_cast<size_t>(i)] = 0xBB;
    }

    // CPU also writes inside GPU's range (clobber attempt)
    for (uint64_t i = 1500; i < 1600; ++i) {
        cpu_copy[static_cast<size_t>(i)] = 0xCC;  // CPU changed this byte
    }
    // GPU also changed it to different value
    gpu_copy[1550] = 0xDD;  // Conflict!

    UavReadbackDiff diff;
    SX_REQUIRE(gpu::DiffUavReadbackScalar(snapshot.data(), cpu_copy.data(), gpu_copy.data(), bytes, 0, diff).ok());

    // Writeback runs should only cover GPU's exclusive changes (1000-1499, 1551-1999)
    // NOT the CPU's writes (2000-2999) or the conflict (1550)
    bool cpu_range_in_writeback = false;
    for (const auto& run : diff.writeback_runs) {
        if (run.offset <= 2000 && run.offset + run.size > 2000) {
            cpu_range_in_writeback = true;
            break;
        }
        if (run.offset <= 1550 && run.offset + run.size > 1550) {
            cpu_range_in_writeback = true;  // Conflict should not be in writeback
            break;
        }
    }
    SX_REQUIRE(!cpu_range_in_writeback);

    // Upload runs should cover CPU's exclusive changes (2000-2999, plus 1500-1549)
    bool cpu_exclusive_found = false;
    for (const auto& run : diff.upload_runs) {
        if (run.offset <= 2000 && run.offset + run.size > 2000) {
            cpu_exclusive_found = true;
            break;
        }
    }
    SX_REQUIRE(cpu_exclusive_found);

    // Conflict run should cover 1550
    bool conflict_found = false;
    for (const auto& run : diff.conflict_runs) {
        if (run.offset <= 1550 && run.offset + run.size > 1550) {
            conflict_found = true;
            break;
        }
    }
    SX_REQUIRE(conflict_found);

    // Apply writeback and verify CPU writes preserved
    std::vector<uint8_t> applied = cpu_copy;
    SX_REQUIRE(gpu::CopyByteRuns(applied.data(), gpu_copy.data(), bytes, diff.writeback_runs).ok());

    SX_REQUIRE(applied[2000] == 0xBB);  // CPU write preserved
    SX_REQUIRE(applied[2500] == 0xBB);  // CPU write preserved
    SX_REQUIRE(applied[1550] == 0xCC);  // CPU write at conflict byte preserved
    SX_REQUIRE(applied[1000] == 0xAA);  // GPU write applied
    SX_REQUIRE(applied[1999] == 0xAA);  // GPU write applied
}

// Test write-watch coalescing in WriteWatch::TakeDirtyRanges
void TestWriteWatchCoalescingInTakeDirtyRanges() {
    // This tests the internal coalescing in WriteWatch
    // We can't directly test WriteWatch without a real Windows allocation,
    // but we can verify the PlanShadowUpload coalescing behavior
    std::vector<gpu::DirtyRange> dirty;
    dirty.push_back({0, 4096});
    dirty.push_back({4096, 4096});  // Adjacent pages

    std::vector<ShadowUploadRange> plan;
    SX_REQUIRE(gpu::PlanShadowUpload(16 * 1024, dirty, kShadowCoalesceBytes, kMaxShadowRangesPerSubmit, plan).ok());
    SX_REQUIRE(plan.size() == 1);  // Adjacent pages should merge

    // Test 8 MiB gap coalescing
    dirty.clear();
    dirty.push_back({0, 4096});
    dirty.push_back({8ull * 1024 * 1024 - 4096, 4096});  // Just under 8 MiB

    std::vector<ShadowUploadRange> plan_large;
    SX_REQUIRE(gpu::PlanShadowUpload(16ull * 1024 * 1024, dirty, 8ull * 1024 * 1024, kMaxShadowRangesPerSubmit, plan_large).ok());
    SX_REQUIRE(plan_large.size() == 1);  // Within 8 MiB, should merge

    dirty.clear();
    dirty.push_back({0, 4096});
    dirty.push_back({9ull * 1024 * 1024, 4096});  // Over 8 MiB

    std::vector<ShadowUploadRange> plan_large2;
    SX_REQUIRE(gpu::PlanShadowUpload(16ull * 1024 * 1024, dirty, 8ull * 1024 * 1024, kMaxShadowRangesPerSubmit, plan_large2).ok());
    SX_REQUIRE(plan_large2.size() == 2);  // Over 8 MiB, should stay separate
}

}  // namespace

int main() {
    TestCopyQueueFeederFenceHandoff();
    TestAsyncRelayUavReadback();
    TestGpuOwnedAliasPools();
    TestWriteWatchCoalescing();
    TestOverlappingCpuGpuWritesNoClobber();
    TestWriteWatchCoalescingInTakeDirtyRanges();

    std::printf("test_f55_copyqueue_async_alias_writewatch: ok\n");
    return 0;
}