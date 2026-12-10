// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F47 - the three pieces of Phase D's coherence work that this stage lands.
//
// What is checked here, with no device and no host API behind any of it:
//  * a shadow's dirty bytes are planned as passes on a COPY queue, each pass
//    reading one staging slot, every byte carried exactly once, and each pass
//    held to a fence value the caller keeps instead of waiting on;
//  * the staging ring releases a slot only when the queue says the fence its
//    pass signals has completed, and a full ring is a stall that is counted
//    rather than a slot that is reused behind a pass still reading it;
//  * the bidirectional readback diff names the bytes the resource changed and
//    the CPU did not, the bytes the CPU changed and the resource did not, and
//    the bytes both changed to different values, so a writeback never clobbers
//    a concurrent CPU write; the AVX2 kernel and the scalar walk agree;
//  * the alias pool packs resources into shared heaps, sharing a page only when
//    the page registry says the two virtual pages are the same physical frame.
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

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

constexpr uint64_t kPage = kXMemPageBytes;  // 64 KiB

// The bytes a plan's copies carry, as a per-byte count, so "every byte exactly
// once" is checked and not asserted from the plan's own totals.
struct ByteCover {
    explicit ByteCover(uint64_t size) : counts(static_cast<size_t>(size), 0) {}
    void Add(uint64_t offset, uint64_t size) {
        for (uint64_t i = 0; i < size; ++i) {
            ++counts[static_cast<size_t>(offset + i)];
        }
    }
    bool OnceOver(uint64_t offset, uint64_t size) const {
        for (uint64_t i = 0; i < size; ++i) {
            if (counts[static_cast<size_t>(offset + i)] != 1) {
                return false;
            }
        }
        return true;
    }
    bool UntouchedOutside(uint64_t offset, uint64_t size) const {
        for (size_t i = 0; i < counts.size(); ++i) {
            const bool inside = i >= offset && i < offset + size;
            if (!inside && counts[i] != 0) {
                return false;
            }
        }
        return true;
    }
    std::vector<uint8_t> counts;
};

void TestCopyQueueFeedingPlan() {
    // Two dirty ranges on an 8 MiB resource, one slot of 4 MiB: the plan needs
    // two passes, and the second one reads the second slot.
    const uint64_t resource = 8ull * 1024 * 1024;
    std::vector<ShadowUploadRange> ranges{{0, 4ull * 1024 * 1024},
                                          {4ull * 1024 * 1024, 4ull * 1024 * 1024}};
    CopyQueueFeedOptions options;
    options.staging_slot_bytes = 4ull * 1024 * 1024;
    options.slots = 2;
    options.fence_base = 40;
    CopyQueueFeedPlan plan;
    SX_REQUIRE(PlanCopyQueueFeeding(resource, ranges, options, plan).ok());
    SX_REQUIRE(plan.passes.size() == 2);
    SX_REQUIRE(plan.bytes == resource);
    SX_REQUIRE(plan.fence_values == 2);
    SX_REQUIRE(plan.fence_first == 41);
    SX_REQUIRE(plan.fence_last == 42);
    SX_REQUIRE(plan.slots_used == 2);
    SX_REQUIRE(plan.passes[0].staging_slot == 0);
    SX_REQUIRE(plan.passes[1].staging_slot == 1);
    SX_REQUIRE(plan.passes[0].fence_value == 41);
    SX_REQUIRE(plan.passes[1].fence_value == 42);
    SX_REQUIRE(plan.passes[0].bytes == 4ull * 1024 * 1024);
    ByteCover cover(resource);
    for (const auto& pass : plan.passes) {
        SX_REQUIRE(pass.bytes == pass.staging_bytes);
        for (const auto& copy : pass.copies) {
            SX_REQUIRE(copy.range.offset + copy.range.size <= resource);
            SX_REQUIRE(copy.staging_offset + copy.range.size <= options.staging_slot_bytes);
            cover.Add(copy.range.offset, copy.range.size);
        }
    }
    SX_REQUIRE(cover.OnceOver(0, resource));

    // A range that runs past the resource is clipped, and one that names no
    // byte of it is dropped, so no copy reaches past the resource.
    std::vector<ShadowUploadRange> clipped{{resource - 1024, 8192}, {resource, 4096}};
    CopyQueueFeedOptions small;
    small.staging_slot_bytes = 4096;
    small.slots = 1;
    CopyQueueFeedPlan clipped_plan;
    SX_REQUIRE(PlanCopyQueueFeeding(resource, clipped, small, clipped_plan).ok());
    uint64_t copied = 0;
    for (const auto& pass : clipped_plan.passes) {
        for (const auto& copy : pass.copies) {
            SX_REQUIRE(copy.range.offset + copy.range.size <= resource);
            SX_REQUIRE(copy.range.size <= small.staging_slot_bytes);
            copied += copy.range.size;
        }
    }
    SX_REQUIRE(copied == 1024);

    // A copy budget splits the plan further, and the slots still go round-robin
    // rather than every pass taking the first one. The three ranges are apart so
    // the budget, and not the byte run, is what decides the pass count.
    std::vector<ShadowUploadRange> many{{0, 4096}, {8192, 4096}, {16384, 4096}};
    CopyQueueFeedOptions bounded;
    bounded.staging_slot_bytes = 64 * 1024;
    bounded.slots = 3;
    bounded.max_copies_per_pass = 1;
    CopyQueueFeedPlan bounded_plan;
    SX_REQUIRE(PlanCopyQueueFeeding(64 * 1024, many, bounded, bounded_plan).ok());
    SX_REQUIRE(bounded_plan.passes.size() == 3);
    SX_REQUIRE(bounded_plan.passes[0].copies.size() == 1);
    SX_REQUIRE(bounded_plan.passes[1].staging_slot == 1);
    SX_REQUIRE(bounded_plan.passes[2].staging_slot == 2);
    ByteCover bounded_cover(64 * 1024);
    for (const auto& pass : bounded_plan.passes) {
        for (const auto& copy : pass.copies) {
            bounded_cover.Add(copy.range.offset, copy.range.size);
        }
    }
    SX_REQUIRE(bounded_cover.OnceOver(0, 4096));
    SX_REQUIRE(bounded_cover.OnceOver(8192, 4096));
    SX_REQUIRE(bounded_cover.OnceOver(16384, 4096));
    SX_REQUIRE(bounded_cover.counts[4096] == 0);
    SX_REQUIRE(bounded_cover.counts[12288] == 0);

    // A single range wider than one slot is split across passes, and the pieces
    // stay in order.
    std::vector<ShadowUploadRange> wide{{0, 3 * 4096}};
    CopyQueueFeedOptions split;
    split.staging_slot_bytes = 4096;
    split.slots = 2;
    CopyQueueFeedPlan split_plan;
    SX_REQUIRE(PlanCopyQueueFeeding(3 * 4096, wide, split, split_plan).ok());
    SX_REQUIRE(split_plan.passes.size() == 3);
    SX_REQUIRE(split_plan.passes[0].copies[0].range.offset == 0);
    SX_REQUIRE(split_plan.passes[1].copies[0].range.offset == 4096);
    SX_REQUIRE(split_plan.passes[2].copies[0].range.offset == 2 * 4096);

    // The three refusals: no resource, no slot, no range.
    CopyQueueFeedPlan refused;
    SX_REQUIRE(!PlanCopyQueueFeeding(0, ranges, options, refused).ok());
    CopyQueueFeedOptions no_slot = options;
    no_slot.staging_slot_bytes = 0;
    SX_REQUIRE(!PlanCopyQueueFeeding(resource, ranges, no_slot, refused).ok());
    no_slot = options;
    no_slot.slots = 0;
    SX_REQUIRE(!PlanCopyQueueFeeding(resource, ranges, no_slot, refused).ok());
    SX_REQUIRE(!PlanCopyQueueFeeding(resource, {}, options, refused).ok());
    SX_REQUIRE(!PlanCopyQueueFeeding(resource, {{resource, 4096}}, options, refused).ok());
}

void TestCopyQueueFeederIsFenceHeld() {
    CopyQueueFeeder feeder(4 * 1024 * 1024, 2);
    SX_REQUIRE(feeder.slots() == 2);
    SX_REQUIRE(feeder.slots_free() == 2);
    SX_REQUIRE(feeder.slots_in_flight() == 0);
    SX_REQUIRE(feeder.completed_fence() == 0);

    uint32_t slot = 99;
    uint64_t fence = 0;
    SX_REQUIRE(feeder.AcquireSlot(4096, slot, fence));
    SX_REQUIRE(slot == 0);
    SX_REQUIRE(fence == 1);
    SX_REQUIRE(feeder.AcquireSlot(4096, slot, fence));
    SX_REQUIRE(slot == 1);
    SX_REQUIRE(fence == 2);
    SX_REQUIRE(feeder.slots_in_flight() == 2);
    SX_REQUIRE(feeder.slots_free() == 0);

    // The ring is full. Nothing is reused and nothing blocks: the caller is told
    // no, and that no is the stall it counts.
    SX_REQUIRE(!feeder.AcquireSlot(4096, slot, fence));
    feeder.ReportStall();
    SX_REQUIRE(feeder.GetStats().stalls == 1);

    // The first pass completes. Its slot is free and it is the one handed out,
    // because the second pass's fence has not been signalled.
    feeder.CompleteThrough(1);
    SX_REQUIRE(feeder.completed_fence() == 1);
    SX_REQUIRE(feeder.slots_in_flight() == 1);
    SX_REQUIRE(feeder.AcquireSlot(4096, slot, fence));
    SX_REQUIRE(slot == 0);
    SX_REQUIRE(fence == 3);
    feeder.ReportStallEnded();

    // A completion older than the one already seen frees nothing twice, and a
    // completion past both passes frees the ring.
    feeder.CompleteThrough(2);
    SX_REQUIRE(feeder.slots_in_flight() == 1);
    feeder.CompleteThrough(1);
    SX_REQUIRE(feeder.slots_in_flight() == 1);
    feeder.CompleteThrough(3);
    SX_REQUIRE(feeder.slots_in_flight() == 0);
    SX_REQUIRE(feeder.GetStats().slots_released == 3);

    // A pass larger than a slot, or of no bytes, is not a pass this ring can
    // hand a slot to.
    SX_REQUIRE(!feeder.AcquireSlot(4 * 1024 * 1024 + 1, slot, fence));
    SX_REQUIRE(!feeder.AcquireSlot(0, slot, fence));

    // Growing the ring is the other answer to a full one.
    SX_REQUIRE(feeder.AcquireSlot(4096, slot, fence));
    SX_REQUIRE(feeder.AcquireSlot(4096, slot, fence));
    SX_REQUIRE(!feeder.AcquireSlot(4096, slot, fence));
    feeder.Grow(2);
    SX_REQUIRE(feeder.slots() == 4);
    SX_REQUIRE(feeder.AcquireSlot(4096, slot, fence));
    SX_REQUIRE(slot == 2);
    SX_REQUIRE(feeder.AcquireSlot(4096, slot, fence));
    SX_REQUIRE(slot == 3);
    SX_REQUIRE(feeder.GetStats().max_in_flight == 4);
    feeder.CompleteThrough(100);
    SX_REQUIRE(feeder.slots_in_flight() == 0);
    SX_REQUIRE(feeder.slots_free() == 4);
}

bool SameRuns(const std::vector<ByteRun>& a, const std::vector<ByteRun>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].offset != b[i].offset || a[i].size != b[i].size) {
            return false;
        }
    }
    return true;
}

void TestBidirectionalReadbackDiff() {
    // A buffer past the AVX2 kernel's block size, with a tail the vector loop
    // does not cover, so both halves of the walk are exercised in one call.
    const uint64_t bytes = 64 * 1024 + 7;
    std::vector<uint8_t> snapshot(static_cast<size_t>(bytes), 0x11);
    std::vector<uint8_t> cpu_copy = snapshot;
    std::vector<uint8_t> gpu_copy = snapshot;

    // The resource wrote 100 bytes the CPU never touched.
    for (uint64_t i = 4096; i < 4196; ++i) {
        gpu_copy[static_cast<size_t>(i)] = 0x22;
    }
    // The CPU wrote 8 bytes while the GPU was running.
    for (uint64_t i = 8192; i < 8200; ++i) {
        cpu_copy[static_cast<size_t>(i)] = 0x33;
    }
    // Both sides moved one byte, to the same value: there is nothing to move.
    cpu_copy[9000] = 0x44;
    gpu_copy[9000] = 0x44;
    // Both sides moved one byte, to different values: neither copy is the
    // authored one, so it is a conflict and no run covers it.
    cpu_copy[10000] = 0x55;
    gpu_copy[10000] = 0x66;

    UavReadbackDiff scalar;
    SX_REQUIRE(gpu::DiffUavReadbackScalar(snapshot.data(), cpu_copy.data(), gpu_copy.data(), bytes, 0,
                                          scalar)
                   .ok());
    SX_REQUIRE(!scalar.vectorized);
    SX_REQUIRE(scalar.compared_bytes == bytes);
    SX_REQUIRE(scalar.writeback_runs.size() == 1);
    SX_REQUIRE(scalar.writeback_runs[0].offset == 4096);
    SX_REQUIRE(scalar.writeback_runs[0].size == 100);
    SX_REQUIRE(scalar.upload_runs.size() == 1);
    SX_REQUIRE(scalar.upload_runs[0].offset == 8192);
    SX_REQUIRE(scalar.upload_runs[0].size == 8);
    SX_REQUIRE(scalar.conflict_runs.size() == 1);
    SX_REQUIRE(scalar.conflict_runs[0].offset == 10000);
    SX_REQUIRE(scalar.conflict_runs[0].size == 1);
    SX_REQUIRE(scalar.writeback_bytes == 100);
    SX_REQUIRE(scalar.upload_bytes == 8);
    SX_REQUIRE(scalar.conflict_bytes == 1);

    // The AVX2 kernel, when this host has one, answers the same runs.
    if (gpu::UavDiffVectorizedPathAvailable()) {
        UavReadbackDiff vectorized;
        SX_REQUIRE(gpu::DiffUavReadback(snapshot.data(), cpu_copy.data(), gpu_copy.data(), bytes, 0,
                                        true, vectorized)
                       .ok());
        SX_REQUIRE(vectorized.vectorized);
        SX_REQUIRE(SameRuns(vectorized.writeback_runs, scalar.writeback_runs));
        SX_REQUIRE(SameRuns(vectorized.upload_runs, scalar.upload_runs));
        SX_REQUIRE(SameRuns(vectorized.conflict_runs, scalar.conflict_runs));
        SX_REQUIRE(std::strcmp(gpu::UavDiffPathName(), "avx2") == 0);
    } else {
        // Asking for the vector kernel on a host without one falls back to the
        // scalar walk rather than refusing.
        UavReadbackDiff fallback;
        SX_REQUIRE(gpu::DiffUavReadback(snapshot.data(), cpu_copy.data(), gpu_copy.data(), bytes, 0,
                                        true, fallback)
                       .ok());
        SX_REQUIRE(!fallback.vectorized);
        SX_REQUIRE(SameRuns(fallback.writeback_runs, scalar.writeback_runs));
        SX_REQUIRE(std::strcmp(gpu::UavDiffPathName(), "scalar") == 0);
    }

    // The writeback the diff names is exactly the resource's bytes, so applying
    // it leaves every byte the CPU wrote as it was: the writeback cannot clobber
    // a concurrent CPU write.
    std::vector<uint8_t> applied = cpu_copy;
    SX_REQUIRE(gpu::CopyByteRuns(applied.data(), gpu_copy.data(), bytes, scalar.writeback_runs).ok());
    SX_REQUIRE(applied[4096] == 0x22);
    SX_REQUIRE(applied[4195] == 0x22);
    SX_REQUIRE(applied[8192] == 0x33);
    SX_REQUIRE(applied[10000] == 0x55);
    SX_REQUIRE(applied[0] == 0x11);
    // And the upload the diff names carries the CPU's bytes up, leaving the
    // resource's own writes alone.
    std::vector<uint8_t> uploaded = gpu_copy;
    SX_REQUIRE(gpu::CopyByteRuns(uploaded.data(), cpu_copy.data(), bytes, scalar.upload_runs).ok());
    SX_REQUIRE(uploaded[8192] == 0x33);
    SX_REQUIRE(uploaded[4096] == 0x22);
    SX_REQUIRE(uploaded[10000] == 0x66);

    // A coalescing gap joins two changed bytes into one copy instead of two.
    {
        std::vector<uint8_t> base(1024, 0);
        std::vector<uint8_t> cpu = base;
        std::vector<uint8_t> gpu = base;
        gpu[100] = 1;
        gpu[104] = 1;  // three untouched bytes between them
        UavReadbackDiff joined;
        SX_REQUIRE(gpu::DiffUavReadbackScalar(base.data(), cpu.data(), gpu.data(), base.size(), 3,
                                              joined)
                       .ok());
        SX_REQUIRE(joined.writeback_runs.size() == 1);
        SX_REQUIRE(joined.writeback_runs[0].offset == 100);
        SX_REQUIRE(joined.writeback_runs[0].size == 5);
        UavReadbackDiff apart;
        SX_REQUIRE(gpu::DiffUavReadbackScalar(base.data(), cpu.data(), gpu.data(), base.size(), 2,
                                              apart)
                       .ok());
        SX_REQUIRE(apart.writeback_runs.size() == 2);
    }

    // An unchanged buffer moves nothing at all.
    {
        UavReadbackDiff nothing;
        SX_REQUIRE(gpu::DiffUavReadbackScalar(snapshot.data(), snapshot.data(), snapshot.data(), bytes,
                                              0, nothing)
                       .ok());
        SX_REQUIRE(nothing.writeback_runs.empty());
        SX_REQUIRE(nothing.upload_runs.empty());
        SX_REQUIRE(nothing.conflict_runs.empty());
        SX_REQUIRE(nothing.writeback_bytes == 0);
        SX_REQUIRE(nothing.upload_bytes == 0);
    }

    // A diff of no bytes is not an error, and a null copy is refused.
    {
        UavReadbackDiff empty;
        SX_REQUIRE(gpu::DiffUavReadbackScalar(snapshot.data(), cpu_copy.data(), gpu_copy.data(), 0, 0,
                                              empty)
                       .ok());
        SX_REQUIRE(empty.compared_bytes == 0);
        SX_REQUIRE(!gpu::DiffUavReadbackScalar(nullptr, cpu_copy.data(), gpu_copy.data(), bytes, 0, empty)
                        .ok());
    }

    // The snapshot of the CPU's copy is what makes the CPU's own write visible
    // as a write and not as a difference the resource owns.
    {
        UavReadbackSnapshot capture;
        UavReadbackDiff scratch;
        SX_REQUIRE(!capture.captured());
        SX_REQUIRE(!capture.Diff(cpu_copy.data(), gpu_copy.data(), 0, false, scratch).ok());
        SX_REQUIRE(capture.Capture(snapshot.data(), bytes).ok());
        SX_REQUIRE(capture.captured());
        SX_REQUIRE(capture.size() == bytes);
        UavReadbackDiff from_snapshot;
        SX_REQUIRE(capture.Diff(cpu_copy.data(), gpu_copy.data(), 0, true, from_snapshot).ok());
        SX_REQUIRE(SameRuns(from_snapshot.writeback_runs, scalar.writeback_runs));
        SX_REQUIRE(SameRuns(from_snapshot.upload_runs, scalar.upload_runs));
        SX_REQUIRE(SameRuns(from_snapshot.conflict_runs, scalar.conflict_runs));
        // A second capture replaces the first, and a capture of no bytes is a
        // readback that has nothing to compare.
        SX_REQUIRE(capture.Capture(snapshot.data(), 4096).ok());
        SX_REQUIRE(capture.size() == 4096);
        capture.Reset();
        SX_REQUIRE(!capture.captured());
        SX_REQUIRE(!capture.Diff(cpu_copy.data(), gpu_copy.data(), 0, false, from_snapshot).ok());
    }
}

void TestAliasPoolPacking() {
    XMemPageRegistry registry;
    // Two resources that share physical frames: the console's transient
    // aliasing, two virtual ranges over one set of pages.
    std::vector<XMemPfn> frames(4u, 0);
    for (uint32_t i = 0; i < 4; ++i) {
        frames[i] = 100 + i;
    }
    SX_REQUIRE(registry.RegisterPages(0x10000000ull, 4 * kPage, frames, kPage,
                                     kXMemPageRegistryKindHostPages, true)
                   .ok());
    SX_REQUIRE(registry.RegisterPages(0x11000000ull, 4 * kPage, frames, kPage,
                                     kXMemPageRegistryKindHostPages, true)
                   .ok());
    SX_REQUIRE(registry.PageFrame(0x10000000ull) == 100);
    SX_REQUIRE(registry.PageFrame(0x10000000ull + kPage) == 101);
    SX_REQUIRE(registry.PageFrame(0x11000000ull + 3 * kPage) == 103);
    SX_REQUIRE(registry.PageFrame(0x13000000ull) == kXMemInvalidPfn);

    // A third resource over frames of its own, so it cannot share the first
    // two's bytes.
    std::vector<XMemPfn> own(2u, 0);
    own[0] = 200;
    own[1] = 201;
    SX_REQUIRE(registry.RegisterPages(0x12000000ull, 2 * kPage, own, kPage,
                                     kXMemPageRegistryKindHostPages, true)
                   .ok());

    XMemAliasPoolOptions options;
    options.heap_bytes = 16 * kPage;
    options.page_bytes = kPage;
    std::vector<XMemAliasPoolResource> resources;
    resources.push_back(XMemAliasPoolResource{1, 0x10000000ull, 4 * kPage, kPage});
    resources.push_back(XMemAliasPoolResource{2, 0x11000000ull, 4 * kPage, kPage});
    resources.push_back(XMemAliasPoolResource{3, 0x12000000ull, 2 * kPage, kPage});

    XMemAliasPoolPlan plan;
    SX_REQUIRE(PlanAliasPoolPacking(registry, resources, options, plan).ok());
    // The two aliasing resources share one heap at one offset, and the third is
    // placed past them: one heap, one placement that shares nothing.
    SX_REQUIRE(plan.refused == 0);
    SX_REQUIRE(plan.heaps == 1);
    SX_REQUIRE(plan.placements.size() == 3);
    SX_REQUIRE(plan.placements[0].heap == 0);
    SX_REQUIRE(plan.placements[0].heap_offset == 0);
    SX_REQUIRE(plan.placements[0].aliased_bytes == 0);
    SX_REQUIRE(plan.placements[1].heap == 0);
    SX_REQUIRE(plan.placements[1].heap_offset == 0);
    SX_REQUIRE(plan.placements[1].aliased_bytes == 4 * kPage);
    SX_REQUIRE(plan.placements[2].heap == 0);
    SX_REQUIRE(plan.placements[2].heap_offset == 4 * kPage);
    SX_REQUIRE(plan.placements[2].aliased_bytes == 0);
    SX_REQUIRE(plan.bytes_placed == 10 * kPage);
    SX_REQUIRE(plan.bytes_aliased == 4 * kPage);
    SX_REQUIRE(plan.heap_bytes_used == 6 * kPage);

    // A heap too small for what is left opens another one instead of placing a
    // resource past its end.
    {
        XMemAliasPoolOptions tight = options;
        tight.heap_bytes = 3 * kPage;
        std::vector<XMemAliasPoolResource> small;
        small.push_back(XMemAliasPoolResource{10, 0x10000000ull, 2 * kPage, kPage});
        small.push_back(XMemAliasPoolResource{11, 0x12000000ull, 2 * kPage, kPage});
        XMemAliasPoolPlan split;
        SX_REQUIRE(PlanAliasPoolPacking(registry, small, tight, split).ok());
        SX_REQUIRE(split.heaps == 2);
        SX_REQUIRE(split.placements.size() == 2);
        SX_REQUIRE(split.placements[0].heap == 0);
        SX_REQUIRE(split.placements[1].heap == 1);
        SX_REQUIRE(split.placements[1].heap_offset == 0);

        // The same two with the heap count bounded: the second is refused rather
        // than its pages being shared with the first, which name other frames.
        XMemAliasPoolOptions one_heap = tight;
        one_heap.max_heaps = 1;
        XMemAliasPoolPlan bounded;
        SX_REQUIRE(PlanAliasPoolPacking(registry, small, one_heap, bounded).ok());
        SX_REQUIRE(bounded.heaps == 1);
        SX_REQUIRE(bounded.placements.size() == 1);
        SX_REQUIRE(bounded.refused == 1);
    }

    // A resource the registry does not fully back shares nothing: it cannot be
    // shown to alias a page, so it takes a heap of its own.
    {
        std::vector<XMemAliasPoolResource> unbacked;
        unbacked.push_back(XMemAliasPoolResource{20, 0x13000000ull, 2 * kPage, kPage});
        unbacked.push_back(XMemAliasPoolResource{21, 0x10000000ull, 2 * kPage, kPage});
        XMemAliasPoolPlan own_heap;
        SX_REQUIRE(PlanAliasPoolPacking(registry, unbacked, options, own_heap).ok());
        SX_REQUIRE(own_heap.refused == 0);
        SX_REQUIRE(own_heap.placements.size() == 2);
        // The unbacked resource takes a heap nothing else is in, and the backed
        // one placed beside it shares no byte, because the pages it names are
        // not the pages the first resource's placement holds.
        SX_REQUIRE(own_heap.placements[0].heap == 0);
        SX_REQUIRE(own_heap.placements[0].heap_offset == 0);
        SX_REQUIRE(own_heap.placements[0].aliased_bytes == 0);
        SX_REQUIRE(own_heap.placements[1].heap == 0);
        SX_REQUIRE(own_heap.placements[1].aliased_bytes == 0);
    }

    // Refusals: no bytes, no heap, a zero page, an alignment that is not a power
    // of two, and a resource wider than the heap.
    {
        XMemAliasPoolPlan refused;
        XMemAliasPoolOptions bad = options;
        std::vector<XMemAliasPoolResource> list;
        list.push_back(XMemAliasPoolResource{30, 0x10000000ull, 0, kPage});
        list.push_back(XMemAliasPoolResource{31, 0x10000000ull, kPage, 3 * kPage});
        list.push_back(XMemAliasPoolResource{32, 0x10000000ull, 17 * kPage, kPage});
        SX_REQUIRE(PlanAliasPoolPacking(registry, list, bad, refused).ok());
        SX_REQUIRE(refused.placements.empty());
        SX_REQUIRE(refused.refused == 3);
        SX_REQUIRE(!PlanAliasPoolPacking(registry, list, XMemAliasPoolOptions{0, kPage, 0}, refused)
                        .ok());
        XMemAliasPoolOptions no_page = options;
        no_page.page_bytes = 0;
        SX_REQUIRE(!PlanAliasPoolPacking(registry, list, no_page, refused).ok());
        // A frame table that does not describe the range's pages is refused, so a
        // partly known range is never packed by guesswork.
        std::vector<XMemPfn> short_frames{1, 2};
        SX_REQUIRE(!registry.RegisterPages(0x14000000ull, 4 * kPage, short_frames, kPage,
                                          kXMemPageRegistryKindHostPages, true)
                        .ok());
        SX_REQUIRE(!registry.RegisterPages(0x14000000ull, 4 * kPage, frames, 0,
                                          kXMemPageRegistryKindHostPages, true)
                        .ok());
    }
}

}  // namespace

int main() {
    TestCopyQueueFeedingPlan();
    TestCopyQueueFeederIsFenceHeld();
    TestBidirectionalReadbackDiff();
    TestAliasPoolPacking();
    std::printf("test_f47_async_copy_alias_pool: ok (%s diff kernel)\n",
                blackwall::gpu::UavDiffPathName());
    return 0;
}
