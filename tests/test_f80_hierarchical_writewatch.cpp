// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
// F80 - the hierarchical two-level write watch, the placed shadow-buffer
// slabs, the async spill-back promotion and the fence-delayed off-lock
// release.
//
// What is checked here:
//  * the dirty journal keeps its marks in the shard the marked address names,
//    and a take joins them across the shards exactly once (64-way sharded
//    dirty tracking);
//  * marks from several threads at once lose nothing, and two marks in the
//    same shard join rather than duplicate;
//  * the monotonic write counter of a 2 MiB super-chunk rises with every
//    mark, never falls, and the cold-skip plan answers the super-chunks a
//    refresh pass scans in O(1) per super-chunk - one untouched 64 MiB region
//    of 32 super-chunks is 31 skipped and 1 scanned;
//  * the shadow buffers route every call through the shard their guest
//    address names, and a shadow's marked ranges come back byte-exact beside
//    the host watch's own;
//  * the kernel's read-only watch answers the same dirty pages it always
//    did, with its pages striped over the 64 address shards, rejects both
//    range wraparound guards and rolls a failed call back across shards
//    without losing a watch that existed before the call;
//  * Issue #765: the small shadow and streamed range wiring behind the single
//    switch BLACKWALL_SHADOW_SLAB_ALLOCATOR: the switch is exact `1` and read
//    fresh, ShadowSlabWiring carves small requests from bounded slabs and
//    counts per-buffer fallbacks on an oversized request, a zero request and
//    the retention cap, and StreamedRangeWiring wraps the streamed buffer
//    range pool counting carves, fallbacks, slab creates and slab releases;
//    the switch off path is the old per-buffer path;
//  * a promotion pass moves the read-only spilled shadow buffers back oldest
//    first, at most a frame's byte budget of them, and leaves the rest;
//  * a retired resource is named by a poll only once the fence has run past
//    its flights plus the fixed delay, in the order it was retired;
//  * Issue #581: the deferred release wiring the D3D12.X shim drives: with a
//    fake fence, the destroy actions run in retirement order once the fence
//    passes, never while the submission lock is named held, a destroy action
//    may retire another resource, DrainAll runs what is held at teardown, and
//    the counters and the stats line carry queued, released and peak pending.
#include "sx_check.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "blackwall/gpu/coherence.h"
#include "blackwall/kernel/xmem_dirty_watch.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace {

using namespace blackwall;

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kKiB = 1024ull;

// ---------------------------------------------------------------------------
// The sharded dirty journal
// ---------------------------------------------------------------------------

void TestJournalSharding() {
    // 128 MiB: two marks 64 MiB apart land in two different shards, so the
    // take below joins across the shards and not only inside one.
    gpu::ShardedWriteWatchJournal journal(128 * kMiB);
    SX_REQUIRE(journal.super_chunk_count() == 64);

    // Two marks 64 MiB apart never share a shard; two marks inside one do.
    // The striping is modulo the shard count, so the shard of an offset is
    // `(offset / 64 MiB) % 64`: within a 64 MiB region every mark lands in
    // shard 0, which is the point of the second level.
    SX_REQUIRE(gpu::WriteWatchShardOf(0) == 0);
    SX_REQUIRE(gpu::WriteWatchShardOf(64 * kMiB) == 1);
    SX_REQUIRE(gpu::WriteWatchShardOf(63 * kMiB) == 0);
    SX_REQUIRE(gpu::WriteWatchShardOf(64ull * kMiB * 64) == 0);  // wraps past shard 63

    // A mark lands in the one shard its offset names and no other.
    SX_REQUIRE(journal.Mark(0, 4096).ok());
    SX_REQUIRE(journal.ShardRangeCount(0) == 1);
    for (uint32_t shard = 1; shard < gpu::kWatchShardCount; ++shard) {
        SX_REQUIRE(journal.ShardRangeCount(shard) == 0);
    }
    SX_REQUIRE(journal.Mark(64 * kMiB, 8192).ok());
    SX_REQUIRE(journal.ShardRangeCount(0) == 1);
    SX_REQUIRE(journal.ShardRangeCount(1) == 1);

    // The take joins across the shards, in order of offset, byte-exact.
    std::vector<gpu::DirtyRange> ranges;
    SX_REQUIRE(journal.Take(ranges).ok());
    SX_REQUIRE(ranges.size() == 2);
    SX_REQUIRE(ranges[0].offset == 0 && ranges[0].size == 4096);
    SX_REQUIRE(ranges[1].offset == 64 * kMiB && ranges[1].size == 8192);
    SX_REQUIRE(journal.GetStats().shards_with_ranges == 2);

    // Taken once: the next take has nothing, and the shards are empty again.
    SX_REQUIRE(journal.Take(ranges).ok());
    SX_REQUIRE(ranges.empty());
    SX_REQUIRE(journal.ShardRangeCount(0) == 0);

    // A mark past the end is refused; one that runs past it is clipped.
    SX_REQUIRE(!journal.Mark(128 * kMiB, 16).ok());
    SX_REQUIRE(journal.Mark(128 * kMiB - 4096, 8192).ok());
    SX_REQUIRE(journal.Take(ranges).ok());
    SX_REQUIRE(ranges.size() == 1);
    SX_REQUIRE(ranges[0].offset == 128 * kMiB - 4096 && ranges[0].size == 4096);

    // A peek answers without draining.
    SX_REQUIRE(journal.Mark(4096, 4096).ok());
    SX_REQUIRE(journal.Peek(ranges).ok());
    SX_REQUIRE(ranges.size() == 1);
    SX_REQUIRE(journal.Take(ranges).ok());
    SX_REQUIRE(ranges.size() == 1);
    SX_REQUIRE(journal.Take(ranges).ok());
    SX_REQUIRE(ranges.empty());
}

void TestJournalJoining() {
    gpu::ShardedWriteWatchJournal journal(4 * kMiB);
    // Touching marks join; a gap is kept.
    SX_REQUIRE(journal.Mark(0, 4096).ok());
    SX_REQUIRE(journal.Mark(4096, 4096).ok());
    SX_REQUIRE(journal.Mark(8192 + 65536, 4096).ok());
    // The same bytes marked twice stay one range.
    SX_REQUIRE(journal.Mark(0, 8192).ok());
    SX_REQUIRE(journal.ShardRangeCount(0) == 2);
    std::vector<gpu::DirtyRange> ranges;
    SX_REQUIRE(journal.Take(ranges).ok());
    SX_REQUIRE(ranges.size() == 2);
    SX_REQUIRE(ranges[0].offset == 0 && ranges[0].size == 8192);
    SX_REQUIRE(ranges[1].offset == 8192 + 65536 && ranges[1].size == 4096);
}

void TestJournalMonotonicCounters() {
    gpu::ShardedWriteWatchJournal journal(8 * kMiB);
    SX_REQUIRE(journal.super_chunk_count() == 4);
    // One 64 KiB page at offset 1 MiB, which lies in the first 2 MiB
    // super-chunk: the counter of chunk 0 is one, the others zero.
    SX_REQUIRE(journal.Mark(kMiB, 4096).ok());
    SX_REQUIRE(journal.SuperChunkWrites(0) == 1);
    SX_REQUIRE(journal.SuperChunkWrites(1) == 0);
    SX_REQUIRE(journal.SuperChunkWrites(2) == 0);
    SX_REQUIRE(journal.SuperChunkWrites(3) == 0);
    // A mark that spans the 2 MiB boundary bumps both chunks, by the pages
    // it touches in each.
    SX_REQUIRE(journal.Mark(2 * kMiB - 32 * kKiB, 2 * 32 * kKiB).ok());
    SX_REQUIRE(journal.SuperChunkWrites(0) == 1 + 1);   // one page in chunk 0
    SX_REQUIRE(journal.SuperChunkWrites(1) == 1);       // one page in chunk 1
    // A write to an already-dirty page still counts: the counters are
    // monotonic and never reset.
    SX_REQUIRE(journal.Mark(kMiB, 4096).ok());
    SX_REQUIRE(journal.SuperChunkWrites(0) == 3);
    // A mark covering a whole super-chunk counts its 32 pages.
    SX_REQUIRE(journal.Mark(6 * kMiB, 2 * kMiB).ok());
    SX_REQUIRE(journal.SuperChunkWrites(3) == 32);
    SX_REQUIRE(journal.GetStats().pages_counted == 1 + 2 + 1 + 32);
}

void TestJournalColdSkip() {
    gpu::ShardedWriteWatchJournal journal(64 * kMiB);
    std::vector<gpu::DirtyRange> ranges;
    // Nothing written since construction: the whole region is cold.
    gpu::ShardedWriteWatchJournal::ColdSkip plan = journal.PlanColdSkip();
    SX_REQUIRE(plan.total == 32);
    SX_REQUIRE(plan.scan.empty());
    SX_REQUIRE(plan.skipped == 32);

    // One page written: exactly one super-chunk is scanned, 31 skipped. The
    // skip cost one atomic load per super-chunk whatever the region holds.
    SX_REQUIRE(journal.Mark(5 * 2 * kMiB + 4096, 4096).ok());
    plan = journal.PlanColdSkip();
    SX_REQUIRE(plan.scan.size() == 1);
    SX_REQUIRE(plan.scan.front() == 5);
    SX_REQUIRE(plan.skipped == 31);

    // The take is what moves the baseline: after it, the same super-chunk is
    // cold against the snapshot the take just made.
    SX_REQUIRE(journal.Take(ranges).ok());
    plan = journal.PlanColdSkip();
    SX_REQUIRE(plan.scan.empty());
    SX_REQUIRE(plan.skipped == 32);

    // A second write to the same super-chunk moves its counter again; the
    // untouched ones stay cold.
    SX_REQUIRE(journal.Mark(5 * 2 * kMiB + 65536, 4096).ok());
    plan = journal.PlanColdSkip();
    SX_REQUIRE(plan.scan.size() == 1);
    SX_REQUIRE(plan.scan.front() == 5);
    SX_REQUIRE(plan.skipped == 31);
    SX_REQUIRE(journal.GetStats().cold_scanned == 2);  // plans saw 0 + 1 + 0 + 1 scanned
    SX_REQUIRE(journal.GetStats().cold_skipped == 32 + 31 + 32 + 31);
}

void TestJournalConcurrentMarks() {
    gpu::ShardedWriteWatchJournal journal(256 * kMiB);
    // Four threads mark disjoint ranges in four different shards at once.
    // The striping puts the k-th thread's range alone in its shard, so the
    // threads never share a lock - which is what the striping is for - and
    // the take must answer every byte exactly once.
    constexpr uint32_t kThreads = 4;
    constexpr uint64_t kStride = 64 * kMiB;  // one shard apart
    std::vector<std::thread> threads;
    for (uint32_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&journal, t]() {
            for (uint32_t i = 0; i < 64; ++i) {
                const uint64_t offset = t * kStride + i * 4096;
                SX_REQUIRE(journal.Mark(offset, 4096).ok());
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    std::vector<gpu::DirtyRange> ranges;
    SX_REQUIRE(journal.Take(ranges).ok());
    uint64_t bytes = 0;
    for (const gpu::DirtyRange& range : ranges) {
        bytes += range.size;
    }
    SX_REQUIRE(bytes == kThreads * 64 * 4096);
    SX_REQUIRE(journal.GetStats().shards_with_ranges == kThreads);
}

// ---------------------------------------------------------------------------
// The shadow buffers under the sharded journal
// ---------------------------------------------------------------------------

void TestShadowBuffersSharded() {
#if defined(_WIN32)
    if (!gpu::WriteWatch::Supported()) {
        return;
    }
    gpu::ShadowBuffers shadows;
    // Two shadows 64 MiB apart live in different shards and never meet a
    // lock; each take answers only its own shadow's ranges.
    const uint64_t va_a = 0x0000400000000000ull;
    const uint64_t va_b = va_a + 64 * kMiB;
    SX_REQUIRE(gpu::WriteWatchShardOf(va_a) != gpu::WriteWatchShardOf(va_b));
    uint32_t handle_a = 0;
    uint32_t handle_b = 0;
    SX_REQUIRE(shadows.Acquire(va_a, 128 * kKiB, &handle_a).ok());
    SX_REQUIRE(shadows.Acquire(va_b, 128 * kKiB, &handle_b).ok());
    SX_REQUIRE(handle_a != handle_b);
    SX_REQUIRE(shadows.Count() == 2);

    // A mark on one shadow is that shadow's range, byte-exact.
    SX_REQUIRE(shadows.MarkDirty(va_a, 70000, 100).ok());
    SX_REQUIRE(shadows.MarkDirty(va_b, 4096, 8).ok());
    std::vector<gpu::DirtyRange> ranges;
    SX_REQUIRE(shadows.TakeDirtyRanges(va_a, ranges).ok());
    SX_REQUIRE(ranges.size() == 1);
    SX_REQUIRE(ranges.front().offset == 70000 && ranges.front().size == 100);
    SX_REQUIRE(shadows.TakeDirtyRanges(va_b, ranges).ok());
    SX_REQUIRE(ranges.size() == 1);
    SX_REQUIRE(ranges.front().offset == 4096 && ranges.front().size == 8);
    // Reported once.
    SX_REQUIRE(shadows.TakeDirtyRanges(va_a, ranges).ok());
    SX_REQUIRE(ranges.empty());

    // A mark that names no byte of the shadow is not an error and not a
    // range, exactly as before this stage.
    SX_REQUIRE(shadows.MarkDirty(va_a, 128 * kKiB, 16).ok());
    SX_REQUIRE(shadows.MarkDirty(va_a, 0, 0).ok());
    SX_REQUIRE(shadows.TakeDirtyRanges(va_a, ranges).ok());
    SX_REQUIRE(ranges.empty());

    // A read back past the shadow is refused; one inside it answers.
    std::vector<uint8_t> out(16, 0);
    SX_REQUIRE(!shadows.ReadBack(va_a, 128 * kKiB - 8, 16, out.data()).ok());
    SX_REQUIRE(shadows.ReadBack(va_a, 0, 16, out.data()).ok());

    // An unknown address is refused, and Forget drops exactly its own shadow.
    SX_REQUIRE(!shadows.TakeDirtyRanges(0x1234, ranges).ok());
    shadows.Forget(va_a);
    SX_REQUIRE(shadows.Count() == 1);
    SX_REQUIRE(!shadows.TakeDirtyRanges(va_a, ranges).ok());
    SX_REQUIRE(shadows.TakeDirtyRanges(va_b, ranges).ok());
    shadows.Clear();
    SX_REQUIRE(shadows.Count() == 0);
#endif
}

// ---------------------------------------------------------------------------
// The kernel's read-only watch, striped over the same 64 shards
// ---------------------------------------------------------------------------

void TestKernelWatchSharding() {
#if defined(_WIN32)
    if (!XMemDirtyPageWatch::Supported()) {
        return;
    }
    // One region spans three shards: pages at 0, 64 MiB and 128 MiB. The
    // watch stripes them, the writes fault into three different shard locks,
    // and the take still answers every page once, in ascending order.
    void* region = VirtualAlloc(nullptr, 128 * kMiB + 4096,
                                MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    SX_REQUIRE(region != nullptr);
    auto* bytes = static_cast<uint8_t*>(region);
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    SX_REQUIRE(watch.Watch(bytes, 4096, 0xF800, 0).ok());
    SX_REQUIRE(watch.Watch(bytes + 64 * kMiB, 4096, 0xF800, 1).ok());
    SX_REQUIRE(watch.Watch(bytes + 128 * kMiB, 4096, 0xF800, 2).ok());
    SX_REQUIRE(watch.WatchedShardCount() == 3);
    SX_REQUIRE(watch.WatchedPageCountFor(0xF800) == 3);

    std::vector<uint32_t> dirty;
    SX_REQUIRE(watch.TakeDirty(0xF800, dirty).ok());
    SX_REQUIRE(dirty.empty());

    bytes[0] ^= 0xFF;
    bytes[64 * kMiB + 5] ^= 0xFF;
    bytes[128 * kMiB + 9] ^= 0xFF;
    SX_REQUIRE(watch.TakeDirty(0xF800, dirty).ok());
    SX_REQUIRE(dirty.size() == 3);
    SX_REQUIRE(dirty[0] == 0 && dirty[1] == 1 && dirty[2] == 2);
    // Reported once, then re-armed.
    SX_REQUIRE(watch.TakeDirty(0xF800, dirty).ok());
    SX_REQUIRE(dirty.empty());

    watch.Forget(0xF800);
    SX_REQUIRE(watch.WatchedPageCountFor(0xF800) == 0);
    SX_REQUIRE(watch.WatchedShardCount() == 0);
    VirtualFree(region, 0, MEM_RELEASE);
#endif
}

// ---------------------------------------------------------------------------
// Issue #765: the small shadow and streamed range wiring behind one switch
// ---------------------------------------------------------------------------

// Saves one environment variable and puts it back when this object leaves, so
// a switch check cannot leak its spelling into another test in the process.
class ScopedEnvVar {
public:
    explicit ScopedEnvVar(const char* name) : name_(name) {
#if defined(_MSC_VER)
        char* current = nullptr;
        size_t current_bytes = 0;
        if (_dupenv_s(&current, &current_bytes, name_) == 0 && current != nullptr) {
            had_value_ = true;
            value_ = current;
        }
        std::free(current);
#else
        const char* current = std::getenv(name_);
        if (current != nullptr) {
            had_value_ = true;
            value_ = current;
        }
#endif
    }
    ~ScopedEnvVar() { Set(had_value_ ? value_.c_str() : nullptr); }
    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

    void Set(const char* value) {
#if defined(_WIN32)
        _putenv_s(name_, value ? value : "");
#else
        if (value) {
            setenv(name_, value, 1);
        } else {
            unsetenv(name_);
        }
#endif
    }

private:
    const char* name_;
    bool had_value_ = false;
    std::string value_;
};

void TestShadowSlabAllocatorSwitch() {
    ScopedEnvVar env("BLACKWALL_SHADOW_SLAB_ALLOCATOR");
    env.Set(nullptr);
    SX_REQUIRE(!gpu::ShadowSlabAllocatorEnabled());
    env.Set("");
    SX_REQUIRE(!gpu::ShadowSlabAllocatorEnabled());
    env.Set("0");
    SX_REQUIRE(!gpu::ShadowSlabAllocatorEnabled());
    env.Set("true");
    SX_REQUIRE(!gpu::ShadowSlabAllocatorEnabled());
    env.Set("2");
    SX_REQUIRE(!gpu::ShadowSlabAllocatorEnabled());
    env.Set("01");
    SX_REQUIRE(!gpu::ShadowSlabAllocatorEnabled());
    env.Set("1 ");
    SX_REQUIRE(!gpu::ShadowSlabAllocatorEnabled());
    // Exact `1` arms it, and the read is fresh every time.
    env.Set("1");
    SX_REQUIRE(gpu::ShadowSlabAllocatorEnabled());
    env.Set(nullptr);
    SX_REQUIRE(!gpu::ShadowSlabAllocatorEnabled());
}

void TestShadowSlabWiring() {
    // Four small staging requests share one bounded 16 MiB slab at the 64 KiB
    // staging alignment; no request is counted as a per-buffer fallback.
    gpu::ShadowSlabWiring wiring;
    constexpr size_t kSmall = 8 * 1024;
    constexpr size_t kAlign = gpu::kShadowSlabStagingAlignmentBytes;
    gpu::SlabAllocation placed[4];
    for (int i = 0; i < 4; ++i) {
        SX_REQUIRE(wiring.Allocate(kSmall, kAlign, placed[i]));
        SX_REQUIRE(placed[i].kind == gpu::AllocationKind::SlabAllocation);
        SX_REQUIRE(placed[i].slab_id == placed[0].slab_id);
        SX_REQUIRE(placed[i].offset == static_cast<size_t>(i) * kAlign);
    }
    gpu::ShadowSlabWiringStats stats = wiring.Stats();
    SX_REQUIRE(stats.slabs == 1);
    SX_REQUIRE(stats.slab_bytes == 16 * kMiB);
    SX_REQUIRE(stats.live_bytes == 4 * kAlign);
    SX_REQUIRE(stats.carves == 4);
    SX_REQUIRE(stats.fallbacks == 0);

    // An oversized request and a zero request are refused and counted as
    // per-buffer fallbacks; no carve is counted.
    gpu::SlabAllocation refused;
    SX_REQUIRE(!wiring.Allocate(gpu::kShadowSlabStagingMaxBytes + 1, kAlign, refused));
    SX_REQUIRE(wiring.Stats().fallbacks == 1);
    SX_REQUIRE(!wiring.Allocate(0, kAlign, refused));
    SX_REQUIRE(wiring.Stats().fallbacks == 2);
    SX_REQUIRE(wiring.Stats().carves == 4);

    // A released block goes back to its slab and is reused at its old offset.
    SX_REQUIRE(wiring.Free(placed[1]));
    gpu::SlabAllocation reused;
    SX_REQUIRE(wiring.Allocate(kSmall, kAlign, reused));
    SX_REQUIRE(reused.slab_id == placed[0].slab_id);
    SX_REQUIRE(reused.offset == placed[1].offset);
    SX_REQUIRE(wiring.Stats().carves == 5);
    SX_REQUIRE(wiring.Stats().fallbacks == 2);

    // Freeing everything empties the slab, RetireUnusedSlabs retires it, and
    // the retired slab id no longer names a slab the allocator keeps.
    SX_REQUIRE(wiring.HasSlab(placed[0].slab_id));
    SX_REQUIRE(wiring.Free(reused));
    SX_REQUIRE(wiring.Free(placed[0]));
    SX_REQUIRE(wiring.Free(placed[2]));
    SX_REQUIRE(wiring.Free(placed[3]));
    SX_REQUIRE(wiring.Stats().live_bytes == 0);
    SX_REQUIRE(wiring.RetireUnusedSlabs() == 1);
    SX_REQUIRE(!wiring.HasSlab(placed[0].slab_id));
    SX_REQUIRE(wiring.Stats().slabs == 0);
    SX_REQUIRE(wiring.Stats().slab_bytes == 0);
    // A second free that the allocator refuses is answered false.
    SX_REQUIRE(!wiring.Free(placed[0]));
}

// Fills 73 one-mebibyte slabs with one 64 KiB live block each and a 960 KiB
// hole, so the retained-slab cap (`kept <= 2 * live + 64 MiB`) refuses the next
// slab and the allocator answers standalone; the wiring counts that as a
// per-buffer fallback and its out carries no slab.
void TestShadowSlabWiringCapFallback() {
    constexpr size_t kSlab = 1 * kMiB;
    constexpr size_t kBlock = 64 * kKiB;
    constexpr int kSlabs = 73;
    gpu::ShadowSlabWiring wiring(kSlab, kBlock);
    std::vector<gpu::SlabAllocation> kept;
    kept.reserve(kSlabs);
    for (int slab_index = 0; slab_index < kSlabs; ++slab_index) {
        // A 1 MiB request fits only a whole empty slab: open the next one.
        gpu::SlabAllocation whole;
        SX_REQUIRE(wiring.Allocate(kSlab, kBlock, whole));
        SX_REQUIRE(whole.kind == gpu::AllocationKind::SlabAllocation);
        SX_REQUIRE(wiring.Free(whole));
        // First-fit fills every earlier slab's 960 KiB hole (fifteen 64 KiB
        // blocks each) before it reaches the new slab, whose sixteen blocks
        // follow. Keep the new slab's first block at offset 0 live and give
        // the other blocks back, leaving one live block and one 960 KiB hole
        // in every slab.
        const int rest_count = 15 * slab_index + 16;
        std::vector<gpu::SlabAllocation> blocks(rest_count);
        for (int i = 0; i < rest_count; ++i) {
            SX_REQUIRE(wiring.Allocate(kBlock, kBlock, blocks[i]));
        }
        bool kept_new = false;
        for (int i = 0; i < rest_count; ++i) {
            if (!kept_new && blocks[i].slab_id == whole.slab_id && blocks[i].offset == 0) {
                kept.push_back(blocks[i]);
                kept_new = true;
                continue;
            }
            SX_REQUIRE(wiring.Free(blocks[i]));
        }
        SX_REQUIRE(kept_new);
    }
    const gpu::ShadowSlabWiringStats stats = wiring.Stats();
    SX_REQUIRE(stats.slabs == kSlabs);
    SX_REQUIRE(stats.fallbacks == 0);
    SX_REQUIRE(stats.live_bytes == static_cast<uint64_t>(kSlabs) * kBlock);

    // The next 1 MiB request passes the retention cap: standalone, counted.
    gpu::SlabAllocation standalone;
    SX_REQUIRE(!wiring.Allocate(kSlab, kBlock, standalone));
    SX_REQUIRE(standalone.kind == gpu::AllocationKind::StandaloneCommit);
    SX_REQUIRE(standalone.slab_id == gpu::kNullSlabId);
    SX_REQUIRE(wiring.Stats().fallbacks == 1);
    SX_REQUIRE(wiring.Stats().carves == stats.carves);

    // A smaller request still carves from a hole: the fallback was about this
    // request, not the lane being closed.
    gpu::SlabAllocation small;
    SX_REQUIRE(wiring.Allocate(kBlock, kBlock, small));
    SX_REQUIRE(small.offset == kBlock);
    SX_REQUIRE(wiring.Stats().carves == stats.carves + 1);
    SX_REQUIRE(wiring.Stats().fallbacks == 1);

    // Freeing every live carve empties all 73 slabs and retires them.
    SX_REQUIRE(wiring.Free(small));
    for (gpu::SlabAllocation& block : kept) {
        SX_REQUIRE(wiring.Free(block));
    }
    SX_REQUIRE(wiring.Stats().live_bytes == 0);
    SX_REQUIRE(wiring.RetireUnusedSlabs() == static_cast<uint64_t>(kSlabs));
    SX_REQUIRE(wiring.Stats().slabs == 0);
    SX_REQUIRE(wiring.Stats().slab_bytes == 0);
}

void TestStreamedRangeWiring() {
    constexpr uint64_t kSlab = 64 * kKiB;
    uint64_t created = 0;
    uint64_t destroyed = 0;
    std::vector<void*> released;

    gpu::StreamedBufferPoolConfig config;
    config.slab_size_bytes = kSlab;
    config.default_alignment = 256;
    config.max_slabs = 1;  // one slab makes exhaustion reachable
    config.create_slab = [&](uint64_t slab_id, gpu::StreamedBufferSlabHandle& out) {
        ++created;
        out.resource = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000 + slab_id));
        out.gpu_va = 0x10000000ull + slab_id * kSlab;
        out.size_bytes = kSlab;
        return true;
    };
    config.destroy_slab = [&](const gpu::StreamedBufferSlabHandle& handle) {
        ++destroyed;
        released.push_back(handle.resource);
    };

    {
        gpu::StreamedRangeWiring wiring(std::move(config));
        gpu::StreamedBufferRange first;
        gpu::StreamedBufferRange second;
        SX_REQUIRE(wiring.Allocate(4096, 256, first).ok());
        SX_REQUIRE(first.valid());
        SX_REQUIRE(wiring.Allocate(4096, 256, second).ok());
        SX_REQUIRE(second.valid());
        SX_REQUIRE(second.offset >= first.offset + first.size_bytes);
        gpu::StreamedRangeWiringStats stats = wiring.Stats();
        SX_REQUIRE(stats.carves == 2);
        SX_REQUIRE(stats.fallbacks == 0);
        SX_REQUIRE(stats.slabs == 1);
        SX_REQUIRE(stats.slab_bytes == kSlab);
        SX_REQUIRE(stats.slab_creates == 1);
        SX_REQUIRE(stats.slab_releases == 0);

        // Oversized for a slab, zero and a non-power-of-two alignment are
        // refused and counted as per-buffer fallbacks.
        gpu::StreamedBufferRange refused;
        SX_REQUIRE(!wiring.Allocate(kSlab + 1, 256, refused).ok());
        SX_REQUIRE(!wiring.Allocate(0, 256, refused).ok());
        SX_REQUIRE(!wiring.Allocate(64, 3, refused).ok());
        SX_REQUIRE(wiring.Stats().fallbacks == 3);
        SX_REQUIRE(wiring.Stats().carves == 2);

        // Fill the one slab: 14 more 4 KiB ranges beside the first two.
        for (int i = 0; i < 14; ++i) {
            gpu::StreamedBufferRange range;
            SX_REQUIRE(wiring.Allocate(4096, 256, range).ok());
        }
        SX_REQUIRE(wiring.Stats().carves == 16);
        SX_REQUIRE(wiring.Stats().slabs == 1);

        // Slab exhaustion: the ceiling is one slab, so a 17th range is a
        // counted fallback and no second slab is created.
        SX_REQUIRE(!wiring.Allocate(4096, 256, refused).ok());
        SX_REQUIRE(wiring.Stats().fallbacks == 4);
        SX_REQUIRE(wiring.Stats().slabs == 1);
        SX_REQUIRE(wiring.Stats().slab_creates == 1);

        // A range freed above the completed fence stays retired: the lane
        // still answers exhaustion until the fence advances, then the same
        // offset is carved again.
        SX_REQUIRE(wiring.Free(first, 5).ok());
        SX_REQUIRE(!wiring.Allocate(4096, 256, refused).ok());
        SX_REQUIRE(wiring.Stats().fallbacks == 5);
        wiring.RetireCompleted(5);
        gpu::StreamedBufferRange reused;
        SX_REQUIRE(wiring.Allocate(4096, 256, reused).ok());
        SX_REQUIRE(reused.offset == first.offset);
        SX_REQUIRE(wiring.Stats().carves == 17);
        SX_REQUIRE(wiring.Stats().slab_releases == 0);
    }
    // The pool is destroyed with the wiring: its one slab is destroyed once.
    SX_REQUIRE(created == 1);
    SX_REQUIRE(destroyed == 1);
    SX_REQUIRE(released.size() == 1);

    // A slab factory that refuses is a per-request fallback, no slab is
    // counted, and nothing is destroyed because nothing was created.
    uint64_t calls = 0;
    uint64_t destroys = 0;
    gpu::StreamedBufferPoolConfig refusing;
    refusing.slab_size_bytes = kSlab;
    refusing.create_slab = [&](uint64_t, gpu::StreamedBufferSlabHandle&) {
        ++calls;
        return false;
    };
    refusing.destroy_slab = [&](const gpu::StreamedBufferSlabHandle&) { ++destroys; };
    {
        gpu::StreamedRangeWiring wiring(std::move(refusing));
        gpu::StreamedBufferRange refused;
        SX_REQUIRE(!wiring.Allocate(4096, 256, refused).ok());
        SX_REQUIRE(wiring.Stats().fallbacks == 1);
        SX_REQUIRE(wiring.Stats().carves == 0);
        SX_REQUIRE(wiring.Stats().slab_creates == 0);
        SX_REQUIRE(wiring.Stats().slabs == 0);
        SX_REQUIRE(calls == 1);
        SX_REQUIRE(destroys == 0);
    }
    SX_REQUIRE(destroys == 0);
}

// ---------------------------------------------------------------------------
// The async spill-back promotion
// ---------------------------------------------------------------------------

void TestSpillBackPromotion() {
    gpu::SpillBackPromoter promoter;
    // Three read-only spilled shadows, spilled in this order, and one a
    // shader may write through.
    promoter.NoteSpilled(1, 32 * kMiB, true);
    promoter.NoteSpilled(2, 40 * kMiB, true);
    promoter.NoteSpilled(3, 8 * kMiB, true);
    promoter.NoteSpilled(4, 4 * kMiB, false);

    // One frame's pass at the 64 MiB budget: the oldest read-only candidate
    // goes, the next does not fit, and the pass defers it and everything
    // behind it rather than reordering. The dirty candidate is never a
    // candidate at all.
    gpu::SpillBackPlan plan = promoter.Plan();
    SX_REQUIRE(plan.ids.size() == 1);
    SX_REQUIRE(plan.ids.front() == 1);
    SX_REQUIRE(plan.bytes == 32 * kMiB);
    SX_REQUIRE(plan.deferred == 2);
    gpu::SpillBackPromoter::Stats stats = promoter.GetStats();
    SX_REQUIRE(stats.promoted == 1);
    SX_REQUIRE(stats.promoted_bytes == 32 * kMiB);
    SX_REQUIRE(stats.deferred == 2);
    SX_REQUIRE(stats.dirty_skipped == 1);
    SX_REQUIRE(stats.passes == 1);

    // The promotion completed: the candidate is resident, and the next pass
    // packs the budget: 2 (40 MiB) and 3 (8 MiB) both read-only, 48 MiB of
    // the 64 MiB frame budget, nothing deferred.
    promoter.NoteResident(1);
    plan = promoter.Plan();
    SX_REQUIRE(plan.ids.size() == 2);
    SX_REQUIRE(plan.ids.front() == 2);
    SX_REQUIRE(plan.bytes == 48 * kMiB);
    SX_REQUIRE(plan.deferred == 0);

    // A smaller budget defers everything read-only.
    promoter.NoteResident(2);
    plan = promoter.Plan(4 * kMiB);
    SX_REQUIRE(plan.ids.empty());
    SX_REQUIRE(plan.bytes == 0);
    SX_REQUIRE(plan.deferred == 1);

    // A candidate the budget can never hold is deferred on its own, and the
    // pass keeps looking at nothing behind it.
    promoter.NoteSpilled(5, 128 * kMiB, true);
    promoter.NoteSpilled(6, 1 * kMiB, true);
    plan = promoter.Plan(64 * kMiB);
    SX_REQUIRE(plan.ids.size() == 1);
    SX_REQUIRE(plan.ids.front() == 3);
    SX_REQUIRE(plan.deferred == 2);  // 5 and 6: behind the one that stopped the pass

    // The default budget is the issue's 64 MiB per frame. The volatile read
    // keeps the check a runtime one: a constant against a constant is not a
    // test.
    volatile uint64_t frame_budget = gpu::kSpillBackFrameBudgetBytes;
    SX_REQUIRE(frame_budget == 64 * kMiB);
}

// ---------------------------------------------------------------------------
// The fence-delayed off-lock release
// ---------------------------------------------------------------------------

void TestDeferredRelease() {
    gpu::DeferredReleaseQueue queue;
    // Retire at fence 100 with 4 flights in flight: the delay is the flights
    // plus the fixed 64, so the resource is ready at 168.
    queue.Retire(1, 100, 4);
    SX_REQUIRE(queue.PendingCount() == 1);
    SX_REQUIRE(queue.Poll(167).empty());
    std::vector<uint64_t> ready = queue.Poll(168);
    SX_REQUIRE(ready.size() == 1);
    SX_REQUIRE(ready.front() == 1);
    SX_REQUIRE(queue.PendingCount() == 0);
    // Named once.
    SX_REQUIRE(queue.Poll(1000).empty());

    // Zero flights still delays by the fixed margin.
    queue.Retire(2, 10, 0);
    SX_REQUIRE(queue.Poll(10 + gpu::kDeferredReleaseFenceDelay - 1).empty());
    ready = queue.Poll(10 + gpu::kDeferredReleaseFenceDelay);
    SX_REQUIRE(ready.size() == 1 && ready.front() == 2);

    // The poll answers in the order the resources were retired, whatever
    // their fences are.
    queue.Retire(5, 0, 0);
    queue.Retire(6, 0, 0);
    queue.Retire(7, 0, 0);
    ready = queue.Poll(gpu::kDeferredReleaseFenceDelay);
    SX_REQUIRE(ready.size() == 3);
    SX_REQUIRE(ready[0] == 5 && ready[1] == 6 && ready[2] == 7);

    // A second retirement of a pending id keeps the later of the two fences.
    queue.Retire(8, 1000, 0);
    queue.Retire(8, 2000, 0);
    SX_REQUIRE(queue.Poll(1000 + gpu::kDeferredReleaseFenceDelay).empty());
    ready = queue.Poll(2000 + gpu::kDeferredReleaseFenceDelay);
    SX_REQUIRE(ready.size() == 1 && ready.front() == 8);

    // The margin is the issue's own.
    volatile uint64_t fence_delay = gpu::kDeferredReleaseFenceDelay;
    SX_REQUIRE(fence_delay == 64);
    gpu::DeferredReleaseStats stats = queue.GetStats();
    // Six resources were taken; the second retirement of id 8 kept the later
    // fence and took nothing new, and each poll named its id once.
    SX_REQUIRE(stats.retired == 6);
    SX_REQUIRE(stats.released == 6);
}

// ---------------------------------------------------------------------------
// Issue #581: the deferred release wiring the D3D12.X shim drives
// ---------------------------------------------------------------------------
//
// A fake fence stands in for the queue's own: `completed` is the value the test
// advances by hand and the release fence is the queue's arithmetic (current +
// flights + 64). The checks prove the order the destroy actions run in, that
// nothing runs while the submission lock is named held, that a destroy action
// may retire another resource (the wiring holds no lock while the actions
// run), and that the counters carry queued, released and peak pending.

void TestDeferredReleaseWiring() {
    struct FakeFence {
        uint64_t completed = 0;
        void AdvanceTo(uint64_t value) { completed = value; }
    };

    // The switch: exact "1" only, read fresh, and off by default.
    ScopedEnvVar env(gpu::kDeferredReleaseQueueEnvVar);
    env.Set(nullptr);
    SX_REQUIRE(!gpu::DeferredReleaseQueueEnabled());
    env.Set("0");
    SX_REQUIRE(!gpu::DeferredReleaseQueueEnabled());
    env.Set("true");
    SX_REQUIRE(!gpu::DeferredReleaseQueueEnabled());
    env.Set("1 ");
    SX_REQUIRE(!gpu::DeferredReleaseQueueEnabled());
    env.Set("1");
    SX_REQUIRE(gpu::DeferredReleaseQueueEnabled());
    env.Set(nullptr);
    SX_REQUIRE(!gpu::DeferredReleaseQueueEnabled());

    gpu::DeferredReleaseWiring wiring;
    FakeFence fence;
    std::vector<uint64_t> destroyed;
    auto retire_action = [&destroyed](uint64_t id) {
        return gpu::DeferredReleaseWiring::DestroyAction(
            [&destroyed, id]() { destroyed.push_back(id); });
    };

    // Retired at the fake fence's value 100 with four flights in flight: the
    // queue's margin is 64, so the resource goes at 168.
    const uint64_t id1 = wiring.Retire(retire_action(1), 100, 4);
    SX_REQUIRE(id1 != 0);
    SX_REQUIRE(wiring.PendingCount() == 1);

    // Below the release fence nothing runs, and a poll while the submission
    // lock is named held runs nothing either even once the fence has passed.
    fence.AdvanceTo(167);
    SX_REQUIRE(wiring.Poll(fence.completed) == 0);
    SX_REQUIRE(destroyed.empty());
    fence.AdvanceTo(168);
    SX_REQUIRE(wiring.Poll(fence.completed, /*under_submission_lock=*/true) == 0);
    SX_REQUIRE(destroyed.empty());
    SX_REQUIRE(wiring.PendingCount() == 1);
    // Outside the submission lock the poll releases it, once.
    SX_REQUIRE(wiring.Poll(fence.completed, /*under_submission_lock=*/false) == 1);
    SX_REQUIRE(destroyed.size() == 1 && destroyed[0] == 1);
    SX_REQUIRE(wiring.PendingCount() == 0);
    SX_REQUIRE(wiring.Poll(fence.completed) == 0);

    // Three retirements at one fence leave in retirement order.
    destroyed.clear();
    wiring.Retire(retire_action(5), 200, 0);
    wiring.Retire(retire_action(6), 200, 0);
    wiring.Retire(retire_action(7), 200, 0);
    fence.AdvanceTo(200 + gpu::kDeferredReleaseFenceDelay - 1);
    SX_REQUIRE(wiring.Poll(fence.completed) == 0);
    fence.AdvanceTo(200 + gpu::kDeferredReleaseFenceDelay);
    SX_REQUIRE(wiring.Poll(fence.completed) == 3);
    SX_REQUIRE(destroyed.size() == 3);
    SX_REQUIRE(destroyed[0] == 5 && destroyed[1] == 6 && destroyed[2] == 7);

    // A destroy action retires another resource: the wiring holds no lock of
    // its own while the actions run, so the re-entrant retirement lands.
    destroyed.clear();
    const uint64_t reentrant =
        wiring.Retire([&wiring, &destroyed]() {
            destroyed.push_back(10);
            wiring.Retire(gpu::DeferredReleaseWiring::DestroyAction(
                              [&destroyed]() { destroyed.push_back(11); }),
                          0, 0);
        }, 300, 0);
    SX_REQUIRE(reentrant != 0);
    fence.AdvanceTo(300 + gpu::kDeferredReleaseFenceDelay);
    SX_REQUIRE(wiring.Poll(fence.completed) == 1);
    SX_REQUIRE(destroyed.size() == 1 && destroyed[0] == 10);
    // The re-entrant retirement waits for its own fence (0 + 0 + 64).
    SX_REQUIRE(wiring.PendingCount() == 1);
    SX_REQUIRE(wiring.Poll(1000) == 1);
    SX_REQUIRE(destroyed.size() == 2 && destroyed[1] == 11);

    // DrainAll runs what is still held whatever its fence, in retirement
    // order: the device teardown path, where no fence passes any more.
    destroyed.clear();
    wiring.Retire(retire_action(20), 100000, 0);
    wiring.Retire(retire_action(21), 100000, 0);
    SX_REQUIRE(wiring.DrainAll(/*under_submission_lock=*/true) == 0);
    SX_REQUIRE(destroyed.empty());
    SX_REQUIRE(wiring.DrainAll(/*under_submission_lock=*/false) == 2);
    SX_REQUIRE(destroyed.size() == 2 && destroyed[0] == 20 && destroyed[1] == 21);
    SX_REQUIRE(wiring.PendingCount() == 0);

    // A null action retires nothing and answers 0.
    SX_REQUIRE(wiring.Retire(gpu::DeferredReleaseWiring::DestroyAction(), 0, 0) == 0);

    // The counters: eight resources were retired (1, 5, 6, 7, 10, 11, 20, 21),
    // every one of them was released by a poll or the drain, and the most the
    // wiring held at once was the three retired together at fence 200. With
    // the switch off the wiring is never called and every counter stays zero.
    const gpu::DeferredReleaseStats stats = wiring.GetStats();
    SX_REQUIRE(stats.retired == 8);
    SX_REQUIRE(stats.released == 8);
    SX_REQUIRE(stats.pending_peak == 3);

    // The stats line carries the three counts the switch promises.
    SX_REQUIRE(gpu::FormatDeferredReleaseStats(stats) ==
               "defrel_queued=8 defrel_released=8 defrel_peak_pending=3");
}

// ---------------------------------------------------------------------------
// The kernel's read-only watch: overflow rejection and rollback
// ---------------------------------------------------------------------------

void TestKernelWatchOverflowRejection() {
#if defined(_WIN32)
    if (!XMemDirtyPageWatch::Supported()) {
        return;
    }
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    const uint64_t failures_before = watch.PageFailureCount();
    // The last byte of the range wraps past the top of the address space.
    const uintptr_t near_top = UINTPTR_MAX - 4095;
    Status overflow = watch.Watch(reinterpret_cast<void*>(near_top), 8192, 0xF801, 0);
    SX_REQUIRE(!overflow.ok());
    SX_REQUIRE(overflow.code == StatusCode::InvalidArgument);
    // The second guard: the last byte fits in uintptr_t, but the last page
    // ends at the top page and the page span wraps back to zero.
    Status collapsed = watch.Watch(reinterpret_cast<void*>(near_top), 4096, 0xF801, 0);
    SX_REQUIRE(!collapsed.ok());
    SX_REQUIRE(collapsed.code == StatusCode::InvalidArgument);
    // Nothing was recorded and no page was touched: the watch stays clean.
    SX_REQUIRE(watch.WatchedPageCount() == 0);
    SX_REQUIRE(watch.WatchedShardCount() == 0);
    SX_REQUIRE(watch.PageFailureCount() == failures_before);
#endif
}

void TestKernelWatchRollbackClean() {
#if defined(_WIN32)
    if (!XMemDirtyPageWatch::Supported()) {
        return;
    }
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    const uint64_t failures_before = watch.PageFailureCount();
    // Reserve two pages, commit only the first. Watching both protects the
    // first (recorded) and fails on the uncommitted second, so the call must
    // roll back: restore the first page's protection and erase its entry.
    void* reserve = VirtualAlloc(nullptr, 2 * 4096, MEM_RESERVE, PAGE_NOACCESS);
    SX_REQUIRE(reserve != nullptr);
    SX_REQUIRE(VirtualAlloc(reserve, 4096, MEM_COMMIT, PAGE_READWRITE) == reserve);
    Status rolled = watch.Watch(reserve, 2 * 4096, 0xF802, 0);
    SX_REQUIRE(!rolled.ok());
    SX_REQUIRE(rolled.code == StatusCode::DeviceError);
    // The one failing page is counted and the restore succeeded.
    SX_REQUIRE(watch.PageFailureCount() == failures_before + 1);
    // No stale WatchedPage entry survives the rollback.
    SX_REQUIRE(watch.WatchedPageCount() == 0);
    SX_REQUIRE(watch.WatchedShardCount() == 0);
    // The first page is back to the protection it had before the call.
    MEMORY_BASIC_INFORMATION restored{};
    SX_REQUIRE(VirtualQuery(reserve, &restored, sizeof(restored)) == sizeof(restored));
    SX_REQUIRE(restored.Protect == PAGE_READWRITE);
    VirtualFree(reserve, 0, MEM_RELEASE);
#endif
}

void TestKernelWatchCrossShardRollback() {
#if defined(_WIN32)
    if (!XMemDirtyPageWatch::Supported()) {
        return;
    }
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    SX_REQUIRE(watch.WatchedPageCount() == 0);
    const uint64_t failures_before = watch.PageFailureCount();
    const uint64_t faults_before = watch.HandledFaultCount();

    // The watch stripes pages over 64 shards of 64 MiB, so a range that
    // crosses a 64 MiB boundary is protected in two different shards. Reserve
    // 192 MiB without committing it and pick a boundary whose earlier page is
    // not in the last shard, so the failing page's shard is visited after the
    // earlier shard's pages.
    constexpr uintptr_t kShardBytes = 64ull * kMiB;
    constexpr uintptr_t kShardCount = 64;
    constexpr size_t kPageBytes = 4096;
    void* reserve = VirtualAlloc(nullptr, 192 * kMiB, MEM_RESERVE, PAGE_NOACCESS);
    SX_REQUIRE(reserve != nullptr);
    const uintptr_t base = reinterpret_cast<uintptr_t>(reserve);
    uintptr_t boundary = ((base / kShardBytes) + 1) * kShardBytes;
    while (((boundary / kShardBytes - 1) % kShardCount) == kShardCount - 1) {
        boundary += kShardBytes;
    }
    SX_REQUIRE(boundary + kPageBytes <= base + 192 * kMiB);
    const uintptr_t earlier_shard = (boundary / kShardBytes - 1) % kShardCount;
    const uintptr_t later_shard = (boundary / kShardBytes) % kShardCount;
    SX_REQUIRE(earlier_shard + 1 == later_shard);

    // Three pages around the boundary: the two before it are committed, the
    // one at it is left uncommitted so its VirtualProtect fails after the two
    // earlier-shard pages were protected.
    uint8_t* inserted_page = reinterpret_cast<uint8_t*>(boundary - 2 * kPageBytes);
    uint8_t* watched_page = reinterpret_cast<uint8_t*>(boundary - kPageBytes);
    SX_REQUIRE(VirtualAlloc(inserted_page, 2 * kPageBytes, MEM_COMMIT, PAGE_READWRITE) == inserted_page);

    auto protection_of = [](void* page) {
        MEMORY_BASIC_INFORMATION info{};
        const SIZE_T queried = VirtualQuery(page, &info, sizeof(info));
        SX_REQUIRE(queried == sizeof(info));
        return info.Protect;
    };

    // A page watched before the failing call, under its own token and index.
    SX_REQUIRE(watch.Watch(watched_page, kPageBytes, 1, 7).ok());
    SX_REQUIRE(watch.WatchedPageCount() == 1);
    SX_REQUIRE(protection_of(watched_page) == PAGE_READONLY);

    // The failing call covers an unwatched committed page, the page watched
    // before it, and the uncommitted page across the shard boundary.
    Status rolled = watch.Watch(inserted_page, 3 * kPageBytes, 2, 9);
    SX_REQUIRE(!rolled.ok());
    SX_REQUIRE(rolled.code == StatusCode::DeviceError);

    // Exactly the one failing page is counted: both rollback restores worked.
    SX_REQUIRE(watch.PageFailureCount() == failures_before + 1);
    // The entry this call inserted is gone; the earlier watch survives.
    SX_REQUIRE(watch.WatchedPageCount() == 1);
    SX_REQUIRE(watch.WatchedPageCountFor(1) == 1);
    SX_REQUIRE(watch.WatchedPageCountFor(2) == 0);
    SX_REQUIRE(watch.WatchedShardCount() == 1);
    // The inserted page is back to its original protection, the pre-existing
    // watched page stays read-only and watchable.
    SX_REQUIRE(protection_of(inserted_page) == PAGE_READWRITE);
    SX_REQUIRE(protection_of(watched_page) == PAGE_READONLY);

    // The surviving watch is usable: a write faults into the handler and the
    // take reports the pre-existing entry's index.
    watched_page[0] ^= 0x5A;
    SX_REQUIRE(watch.HandledFaultCount() == faults_before + 1);
    std::vector<uint32_t> dirty;
    SX_REQUIRE(watch.TakeDirty(1, dirty).ok());
    SX_REQUIRE(dirty.size() == 1 && dirty[0] == 7);

    watch.Forget(1);
    SX_REQUIRE(watch.WatchedPageCount() == 0);
    SX_REQUIRE(watch.WatchedShardCount() == 0);
    SX_REQUIRE(protection_of(watched_page) == PAGE_READWRITE);
    VirtualFree(reserve, 0, MEM_RELEASE);
#endif
}

}  // namespace

int main() {
    TestJournalSharding();
    TestJournalJoining();
    TestJournalMonotonicCounters();
    TestJournalColdSkip();
    TestJournalConcurrentMarks();
    TestShadowBuffersSharded();
    TestKernelWatchSharding();
    TestKernelWatchOverflowRejection();
    TestKernelWatchRollbackClean();
    TestKernelWatchCrossShardRollback();
    TestShadowSlabAllocatorSwitch();
    TestShadowSlabWiring();
    TestShadowSlabWiringCapFallback();
    TestStreamedRangeWiring();
    TestSpillBackPromotion();
    TestDeferredRelease();
    TestDeferredReleaseWiring();
    std::printf("f80 hierarchical write-watch: all checks passed\n");
    return 0;
}
