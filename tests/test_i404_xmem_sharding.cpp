// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// Issue #404 - XMem lock and VAD contention:
//   * the 3-level 64 KiB PageBits radix table and its sparse scan;
//   * the bounded 16-slot committed-region cache and its epoch invalidation;
//   * the 32-way sharded XMem page registry;
//   * the 16-way sharded counters and indices;
//   * the bounded background release queue: off-lock execution, the pending
//     byte cap, the memory-pressure bypass and concurrent teardown through the
//     unified memory manager;
//   * the read-only dirty-page watch's sparse PageBits scan with two tokens.
#include "sx_check.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/core/sharded_counter.h"
#include "blackwall/kernel/xmem_dirty_watch.h"
#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/kernel/xmem_page_bits.h"
#include "blackwall/kernel/xmem_region_cache.h"
#include "blackwall/kernel/xmem_release_queue.h"
#include "blackwall/kernel/xmemory.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace {

using namespace blackwall;

constexpr uint64_t kKiB = 1024ull;
constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kGiB = 1024ull * kMiB;

// ---------------------------------------------------------------------------
// PageBits: the 3-level 64 KiB radix table
// ---------------------------------------------------------------------------

void TestPageBitsRadix() {
    static_assert(PageBits::kLevels == 3, "the table has three levels");
    static_assert(PageBits::kLeafBytes == 64u * 1024u, "a leaf is a 64 KiB bitmap");
    static_assert(PageBits::kRootCount == 512, "the root has 9 index bits");
    static_assert(PageBits::kMidCount == 256, "a middle node has 8 index bits");
    static_assert(PageBits::kLeafBitCount == 524288, "a leaf holds 2^19 bits");
    static_assert(PageBits::kLeafWordCount == 8192, "a leaf is 8192 words");

    PageBits bits;
    SX_REQUIRE(bits.Empty());
    SX_REQUIRE(bits.SetBitCount() == 0 && bits.LeafCount() == 0);
    SX_REQUIRE(!bits.Test(0));
    SX_REQUIRE(!bits.Test(kMiB));

    // A page bit is the 4 KiB page holding the address, not the raw address.
    SX_REQUIRE(bits.Set(0x1234));
    SX_REQUIRE(bits.Test(0x1234));
    SX_REQUIRE(bits.Test(0x1FFF));
    SX_REQUIRE(bits.Test(0x1000));
    SX_REQUIRE(bits.SetBitCount() == 1);
    SX_REQUIRE(bits.LeafCount() == 1);
    // Setting the same page again is a no-op.
    SX_REQUIRE(!bits.Set(0x1ABC));
    SX_REQUIRE(bits.SetBitCount() == 1);
    SX_REQUIRE(bits.Clear(0x1FFF));
    SX_REQUIRE(!bits.Clear(0x1234));
    SX_REQUIRE(bits.Empty());
    SX_REQUIRE(bits.LeafCount() == 0);

    // One address in each level boundary and each end of the 48-bit space.
    const uint64_t kMidBoundary = 1ull << 31;    // 2 GiB, next leaf of mid 0
    const uint64_t kRootBoundary = 1ull << 39;   // 512 GiB, next root
    const uint64_t kTopPage = (1ull << 48) - 4096;
    const uint64_t last_leaf_page = kMidBoundary - 4096;
    const uint64_t last_root_page = kRootBoundary - 4096;
    const std::vector<uint64_t> addresses = {
        0,
        4096,
        4096 * 7,
        last_leaf_page,
        kMidBoundary,
        kMidBoundary + 4096,
        last_root_page,
        kRootBoundary,
        kRootBoundary + 8192,
        kTopPage,
    };
    for (uint64_t address : addresses) {
        SX_REQUIRE(PageBits::Covers(address));
        SX_REQUIRE(bits.Set(address));
    }
    for (uint64_t address : addresses) {
        SX_REQUIRE(bits.Test(address));
    }
    SX_REQUIRE(bits.SetBitCount() == addresses.size());
    // The three levels allocated only the leaves the addresses touch: the
    // first five addresses share leaf 0, kMidBoundary and +4 KiB share the leaf
    // at mid 1, the last page of root 0 opens its own, kRootBoundary and +8 KiB
    // share one, and the top page opens the last.
    SX_REQUIRE(bits.LeafCount() == 5);

    // Outside the 48-bit range nothing is stored.
    SX_REQUIRE(!PageBits::Covers(1ull << 48));
    SX_REQUIRE(!bits.Set(1ull << 48));
    SX_REQUIRE(!bits.Test(1ull << 48));
    SX_REQUIRE(bits.SetBitCount() == addresses.size());

    // Sparse iteration visits every set page once, in ascending order.
    std::vector<uint64_t> collected;
    bits.CollectSetPages(collected);
    std::vector<uint64_t> expected;
    expected.reserve(addresses.size());
    for (uint64_t address : addresses) {
        expected.push_back(address & ~(PageBits::kPageBytes - 1));
    }
    std::sort(expected.begin(), expected.end());
    expected.erase(std::unique(expected.begin(), expected.end()), expected.end());
    SX_REQUIRE(collected == expected);

    // Clearing the only bit of a leaf frees that leaf; an empty table frees all.
    PageBits leaves;
    SX_REQUIRE(leaves.Set(0));
    SX_REQUIRE(leaves.LeafCount() == 1);
    SX_REQUIRE(leaves.Set(4096 * 3));
    SX_REQUIRE(leaves.LeafCount() == 1);
    SX_REQUIRE(leaves.Set(kMidBoundary));
    SX_REQUIRE(leaves.LeafCount() == 2);
    SX_REQUIRE(leaves.Clear(kMidBoundary));
    SX_REQUIRE(leaves.LeafCount() == 1);
    SX_REQUIRE(leaves.Clear(0));
    SX_REQUIRE(leaves.LeafCount() == 1);
    SX_REQUIRE(leaves.Clear(4096 * 3));
    SX_REQUIRE(leaves.LeafCount() == 0);
    SX_REQUIRE(leaves.Empty());

    // A dense run over one leaf is scanned as one leaf and every bit comes back.
    PageBits dense;
    constexpr uint64_t kDensePages = 5000;
    for (uint64_t i = 0; i < kDensePages; ++i) {
        SX_REQUIRE(dense.Set(i * PageBits::kPageBytes));
    }
    SX_REQUIRE(dense.SetBitCount() == kDensePages);
    SX_REQUIRE(dense.LeafCount() == 1);
    std::vector<uint64_t> dense_pages;
    dense.CollectSetPages(dense_pages);
    SX_REQUIRE(dense_pages.size() == kDensePages);
    for (uint64_t i = 0; i < kDensePages; ++i) {
        SX_REQUIRE(dense_pages[static_cast<size_t>(i)] == i * PageBits::kPageBytes);
    }
    dense.ClearAll();
    SX_REQUIRE(dense.Empty());
    SX_REQUIRE(dense.LeafCount() == 0);
}

// ---------------------------------------------------------------------------
// The bounded committed-region cache
// ---------------------------------------------------------------------------

XMemRegionInfo MakeRegion(uint64_t base, bool committed = true, bool writable = true) {
    XMemRegionInfo region;
    region.base = static_cast<uintptr_t>(base);
    region.end = static_cast<uintptr_t>(base + 0x1000);
    region.committed = committed;
    region.readable = committed;
    region.writable = writable;
    return region;
}

void TestCommittedRegionCache() {
    static_assert(XMemCommittedRegionCache::kSlots == 16, "the cache is 16 slots");
    XMemCommittedRegionCache cache;
    XMemRegionInfo out;
    SX_REQUIRE(!cache.Lookup(0x1000, 1, out));  // empty

    // Fill all 16 slots: every one is found and the 17th replaces the oldest.
    constexpr uint64_t kEpoch = 7;
    for (uint64_t i = 0; i < XMemCommittedRegionCache::kSlots; ++i) {
        const XMemRegionInfo region = MakeRegion(0x100000 + i * 0x1000, true, (i % 2) == 0);
        cache.Store(kEpoch, region);
    }
    SX_REQUIRE(cache.Size() == XMemCommittedRegionCache::kSlots);
    SX_REQUIRE(cache.Epoch() == kEpoch);
    for (uint64_t i = 0; i < XMemCommittedRegionCache::kSlots; ++i) {
        SX_REQUIRE(cache.Lookup(0x100000 + i * 0x1000 + 0x10, kEpoch, out));
        SX_REQUIRE(out.base == 0x100000 + i * 0x1000);
        SX_REQUIRE(out.writable == ((i % 2) == 0));
        SX_REQUIRE(out.committed && out.readable);
        SX_REQUIRE(out.end == out.base + 0x1000);
    }
    // A gap between regions is a miss.
    SX_REQUIRE(!cache.Lookup(0x0FFFF0, kEpoch, out));

    const XMemRegionInfo seventeenth = MakeRegion(0x900000);
    cache.Store(kEpoch, seventeenth);
    SX_REQUIRE(cache.Size() == XMemCommittedRegionCache::kSlots);  // still bounded
    SX_REQUIRE(cache.Lookup(0x900000, kEpoch, out));
    SX_REQUIRE(!cache.Lookup(0x100000, kEpoch, out));  // the oldest slot went

    // A new epoch invalidates every slot before it can answer.
    SX_REQUIRE(!cache.Lookup(0x900000, kEpoch + 1, out));
    SX_REQUIRE(cache.Size() == 0);
    SX_REQUIRE(cache.Epoch() == kEpoch + 1);
    const XMemRegionInfo fresh = MakeRegion(0x200000, false, false);
    cache.Store(kEpoch + 1, fresh);
    SX_REQUIRE(cache.Lookup(0x200000, kEpoch + 1, out));
    SX_REQUIRE(!out.committed && !out.readable && !out.writable);

    // An explicit invalidate drops the slots; the same epoch then starts empty.
    cache.Invalidate();
    SX_REQUIRE(cache.Size() == 0);
    SX_REQUIRE(!cache.Lookup(0x200000, kEpoch + 1, out));
    // InvalidateIfStale keeps the current epoch's slots and drops an older one.
    cache.Store(kEpoch + 1, fresh);
    cache.InvalidateIfStale(kEpoch + 1);
    SX_REQUIRE(cache.Size() == 1);
    cache.InvalidateIfStale(kEpoch + 2);
    SX_REQUIRE(cache.Size() == 0);
}

// ---------------------------------------------------------------------------
// Sharded counters and indices
// ---------------------------------------------------------------------------

void TestShardedCountersAndIndices() {
    static_assert(kShardedCounterCount == 16, "the counters are 16-way");
    {
        ShardedCounter<16> counter;
        SX_REQUIRE(counter.Value() == 0);
        // Explicit hints land on their own shard.
        for (uint32_t shard = 0; shard < 16; ++shard) {
            counter.Add(shard + 1, shard);
        }
        SX_REQUIRE(counter.Value() == 16 * 17 / 2);
        counter.Reset();
        SX_REQUIRE(counter.Value() == 0);

        constexpr uint32_t kThreads = 8;
        constexpr uint32_t kPerThread = 2000;
        std::vector<std::thread> threads;
        for (uint32_t t = 0; t < kThreads; ++t) {
            threads.emplace_back([&counter, t]() {
                for (uint32_t i = 0; i < kPerThread; ++i) {
                    counter.Add(1, t);
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        SX_REQUIRE(counter.Value() == kThreads * kPerThread);
    }

    {
        ShardedIndex index;
        constexpr uint32_t kThreads = 8;
        constexpr uint32_t kPerThread = 1000;
        std::vector<uint64_t> ids;
        ids.reserve(kThreads * kPerThread);
        std::mutex ids_mutex;
        std::vector<std::thread> threads;
        for (uint32_t t = 0; t < kThreads; ++t) {
            threads.emplace_back([&index, &ids, &ids_mutex, t]() {
                std::vector<uint64_t> local;
                local.reserve(kPerThread);
                for (uint32_t i = 0; i < kPerThread; ++i) {
                    const uint64_t id = index.Next(t);
                    SX_REQUIRE(id != 0);
                    SX_REQUIRE(((id - 1) & 15ull) == t);
                    local.push_back(id);
                }
                std::lock_guard<std::mutex> lock(ids_mutex);
                ids.insert(ids.end(), local.begin(), local.end());
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        SX_REQUIRE(ids.size() == kThreads * kPerThread);
        const std::set<uint64_t> unique(ids.begin(), ids.end());
        SX_REQUIRE(unique.size() == ids.size());

        // With the default hint two calls in one thread are still unique.
        const uint64_t a = index.Next();
        const uint64_t b = index.Next();
        SX_REQUIRE(a != 0 && b != 0 && a != b);
    }
}

// ---------------------------------------------------------------------------
// The 32-way sharded page registry
// ---------------------------------------------------------------------------

void TestRegistrySharding() {
    static_assert(XMemPageRegistry::kShardCount == 32, "the registry is 32-way");
    SX_REQUIRE(XMemPageRegistry::ShardIndexFor(0) != XMemPageRegistry::ShardIndexFor(kGiB));
    SX_REQUIRE(XMemPageRegistry::ShardIndexFor(32 * kGiB) ==
               XMemPageRegistry::ShardIndexFor(0));

    XMemPageRegistry registry;
    SX_REQUIRE(registry.Count() == 0);

    // A single range registered with frames answers its frame from its own
    // shard, and a range that straddles a 1 GiB bucket boundary answers both
    // sides (the cross-shard case the old single map did not have).
    const uint64_t straddle_base = kGiB - 64 * kKiB;
    const std::vector<XMemPfn> straddle_frames = {101, 202};
    SX_REQUIRE(registry
                   .RegisterPages(straddle_base, 2 * 64 * kKiB, straddle_frames, 64 * kKiB,
                                  kXMemPageRegistryKindHostPages, true)
                   .ok());
    SX_REQUIRE(registry.PageFrame(straddle_base) == 101);
    SX_REQUIRE(registry.PageFrame(straddle_base + 64 * kKiB) == 202);
    SX_REQUIRE(registry.PageFrame(straddle_base + 64 * kKiB + 0x1234) == 202);
    SX_REQUIRE(registry.PageFrame(straddle_base + 2 * 64 * kKiB) == kXMemInvalidPfn);
    SX_REQUIRE(registry.Count() == 1);  // two shards hold it but it is one range

    // Replacing the range with a smaller one leaves no stale entry in the
    // second shard it used to occupy.
    const std::vector<XMemPfn> small_frames = {303};
    SX_REQUIRE(registry
                   .RegisterPages(straddle_base, 64 * kKiB, small_frames, 64 * kKiB,
                                  kXMemPageRegistryKindHostPages, true)
                   .ok());
    SX_REQUIRE(registry.PageFrame(straddle_base) == 303);
    SX_REQUIRE(registry.PageFrame(straddle_base + 64 * kKiB) == kXMemInvalidPfn);
    SX_REQUIRE(registry.Count() == 1);

    // Snapshot counts the shared pointer once, however many shards hold it.
    const uint64_t wide_base = 2 * kGiB;
    std::vector<XMemPfn> wide_frames(33);
    for (size_t i = 0; i < wide_frames.size(); ++i) {
        wide_frames[i] = static_cast<XMemPfn>(1000 + i);
    }
    SX_REQUIRE(registry
                   .RegisterPages(wide_base, wide_frames.size() * 64 * kKiB, wide_frames,
                                  64 * kKiB, kXMemPageRegistryKindGpuHeap, true)
                   .ok());
    SX_REQUIRE(registry.Count() == 2);
    XMemPageRegistrySnapshot snapshot = registry.Snapshot();
    SX_REQUIRE(snapshot.ranges == 2);
    SX_REQUIRE(snapshot.bytes == 64 * kKiB + wide_frames.size() * 64 * kKiB);
    SX_REQUIRE(snapshot.heap_ranges == 1);
    SX_REQUIRE(snapshot.host_ranges == 1);
    SX_REQUIRE(snapshot.gpu_ranges == 2);

    // Unregister removes the range from every shard; a second one is NotFound.
    SX_REQUIRE(registry.Unregister(wide_base).ok());
    SX_REQUIRE(!registry.Unregister(wide_base).ok());
    SX_REQUIRE(registry.PageFrame(wide_base + 10 * 64 * kKiB) == kXMemInvalidPfn);
    SX_REQUIRE(registry.Count() == 1);

    // Concurrent readers and writers on one registry: every range registered
    // with frames is either absent or answers its own frames, and none is lost.
    constexpr uint32_t kThreads = 8;
    constexpr uint32_t kPerThread = 32;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (uint32_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&registry, &failures, t]() {
            const uint64_t base =
                16 * kGiB + static_cast<uint64_t>(t) * 64 * kGiB + 4 * kGiB;
            for (uint32_t i = 0; i < kPerThread; ++i) {
                const uint64_t range_base = base + static_cast<uint64_t>(i) * 128 * kKiB;
                const std::vector<XMemPfn> frames = {t * 1000 + i * 2 + 1,
                                                     t * 1000 + i * 2 + 2};
                if (!registry
                         .RegisterPages(range_base, 2 * 64 * kKiB, frames, 64 * kKiB,
                                        kXMemPageRegistryKindHostPages, true)
                         .ok()) {
                    failures.fetch_add(1);
                    continue;
                }
                if (registry.PageFrame(range_base) != frames[0] ||
                    registry.PageFrame(range_base + 64 * kKiB) != frames[1]) {
                    failures.fetch_add(1);
                }
                if (!registry.Unregister(range_base).ok()) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    SX_REQUIRE(failures.load() == 0);
    registry.Clear();
    SX_REQUIRE(registry.Count() == 0);
}

// ---------------------------------------------------------------------------
// The bounded background release queue
// ---------------------------------------------------------------------------

void TestReleaseQueueOffLockAndBound() {
    XMemReleaseQueue& queue = XMemReleaseQueue::Instance();
    queue.ClearPressureOverride();
    queue.ResetPendingCapForTest();
    queue.Flush();
    SX_REQUIRE(queue.PendingCount() == 0);
    SX_REQUIRE(queue.PendingBytes() == 0);
    SX_REQUIRE(queue.PendingCapBytes() == XMemReleaseQueue::kPendingCapBytes);
    static_assert(XMemReleaseQueue::kPendingCapBytes == 256ull * 1024ull * 1024ull,
                  "the pending cap is 256 MiB");

    // Off-lock execution: a small task runs on the queue's worker thread, not
    // on the caller's, and completes before Flush returns.
    const uint64_t completed_before = queue.CompletedCount();
    const uint64_t bypassed_before = queue.BypassedCount();
    const std::thread::id caller = std::this_thread::get_id();
    std::atomic<int> runs{0};
    std::atomic<bool> on_worker{false};
    queue.SetPressureOverride(false);
    queue.Enqueue([&runs, &on_worker, caller]() {
        runs.fetch_add(1);
        on_worker.store(std::this_thread::get_id() != caller);
    }, 4096);
    queue.Flush();
    SX_REQUIRE(runs.load() == 1);
    SX_REQUIRE(on_worker.load());
    SX_REQUIRE(queue.CompletedCount() == completed_before + 1);
    SX_REQUIRE(queue.BypassedCount() == bypassed_before);
    SX_REQUIRE(queue.PendingCount() == 0 && queue.PendingBytes() == 0);

    // The pending byte cap: a task that would cross the cap runs inline on the
    // caller, and one task larger than the whole cap does too.
    queue.SetPendingCapForTest(64);
    SX_REQUIRE(queue.PendingCapBytes() == 64);
    std::atomic<bool> gate{false};
    std::atomic<bool> started{false};
    queue.Enqueue([&gate, &started]() {
        started.store(true);
        while (!gate.load()) {
            std::this_thread::yield();
        }
    }, 48);
    for (int spin = 0; spin < 100000 && !started.load(); ++spin) {
        std::this_thread::yield();
    }
    SX_REQUIRE(started.load());
    SX_REQUIRE(queue.PendingBytes() == 48);
    const uint64_t bypass_count_before = queue.BypassedCount();
    const uint64_t bypass_bytes_before = queue.BypassedBytes();
    std::atomic<bool> inline_ran{false};
    std::atomic<bool> inline_on_caller{false};
    queue.Enqueue([&inline_ran, &inline_on_caller, caller]() {
        inline_ran.store(true);
        inline_on_caller.store(std::this_thread::get_id() == caller);
    }, 32);
    SX_REQUIRE(inline_ran.load());
    SX_REQUIRE(inline_on_caller.load());
    SX_REQUIRE(queue.BypassedCount() == bypass_count_before + 1);
    SX_REQUIRE(queue.BypassedBytes() == bypass_bytes_before + 32);
    SX_REQUIRE(queue.PendingBytes() == 48);  // only the blocked one is pending
    gate.store(true);
    queue.Flush();

    std::atomic<bool> too_big_ran{false};
    queue.Enqueue([&too_big_ran]() { too_big_ran.store(true); }, 1024);
    SX_REQUIRE(too_big_ran.load());
    SX_REQUIRE(queue.BypassedCount() == bypass_count_before + 2);
    queue.ResetPendingCapForTest();
    SX_REQUIRE(queue.PendingCapBytes() == XMemReleaseQueue::kPendingCapBytes);

    // Memory pressure bypasses the queue: the task runs inline before Enqueue
    // returns, and nothing is left pending.
    queue.SetPressureOverride(true);
    SX_REQUIRE(queue.UnderMemoryPressure());
    const uint64_t pressure_bypass_before = queue.BypassedCount();
    std::atomic<bool> pressure_ran{false};
    std::atomic<bool> pressure_on_caller{false};
    queue.Enqueue([&pressure_ran, &pressure_on_caller, caller]() {
        pressure_ran.store(true);
        pressure_on_caller.store(std::this_thread::get_id() == caller);
    }, 4096);
    SX_REQUIRE(pressure_ran.load());
    SX_REQUIRE(pressure_on_caller.load());
    SX_REQUIRE(queue.BypassedCount() == pressure_bypass_before + 1);
    SX_REQUIRE(queue.PendingCount() == 0);
    queue.ClearPressureOverride();

    // Concurrent enqueues all run once, on the one worker, off the callers.
    queue.SetPressureOverride(false);
    const uint64_t completed_before_burst = queue.CompletedCount();
    constexpr uint32_t kThreads = 8;
    constexpr uint32_t kPerThread = 64;
    std::atomic<uint64_t> burst_runs{0};
    std::atomic<uint64_t> burst_on_caller{0};
    std::vector<std::thread> threads;
    for (uint32_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&queue, &burst_runs, &burst_on_caller, caller]() {
            for (uint32_t i = 0; i < kPerThread; ++i) {
                queue.Enqueue([&burst_runs, &burst_on_caller, caller]() {
                    burst_runs.fetch_add(1);
                    if (std::this_thread::get_id() == caller) {
                        burst_on_caller.fetch_add(1);
                    }
                }, 4096);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    queue.Flush();
    SX_REQUIRE(burst_runs.load() == kThreads * kPerThread);
    SX_REQUIRE(burst_on_caller.load() == 0);
    SX_REQUIRE(queue.CompletedCount() == completed_before_burst + kThreads * kPerThread);
    SX_REQUIRE(queue.PendingCount() == 0 && queue.PendingBytes() == 0);
    queue.ClearPressureOverride();
}

void TestOffLockTeardownUnderConcurrency() {
    XMemReleaseQueue& queue = XMemReleaseQueue::Instance();
    queue.ClearPressureOverride();
    queue.SetPressureOverride(false);  // keep the teardown queued, not inline
    queue.Flush();

    // Concurrent allocate/free on one unified manager: every free returns its
    // block to the release queue after the manager's table lock is dropped, so
    // the other threads keep allocating while the teardown runs.
    UnifiedMemoryManager manager;
    constexpr uint32_t kThreads = 4;
    constexpr uint32_t kPerThread = 24;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (uint32_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&manager, &failures]() {
            for (uint32_t i = 0; i < kPerThread; ++i) {
                UnifiedMemoryBlock block;
                if (!manager
                         .Allocate(64 * kKiB, MemoryPageSize::Page64KB, /*gpu_visible=*/true,
                                   /*write_combined=*/false, block)
                         .ok()) {
                    failures.fetch_add(1);
                    continue;
                }
                if (manager.ActiveAllocationCount() == 0) {
                    failures.fetch_add(1);
                }
                if (!manager.Free(block.gpu_va).ok()) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    SX_REQUIRE(failures.load() == 0);
    SX_REQUIRE(manager.ActiveAllocationCount() == 0);
    SX_REQUIRE(manager.TotalAllocatedBytes() == 0);
    queue.Flush();
    SX_REQUIRE(queue.PendingCount() == 0);
    queue.ClearPressureOverride();
}

// ---------------------------------------------------------------------------
// Release on the identity-copy-fallback path
// ---------------------------------------------------------------------------

// Issue #404 review fix: Release on the non-exact path erased the region from
// the allocator under the lock and queued the VirtualFree, so until the worker
// ran the range was reserved in the OS but invisible to the allocator. Release
// now frees the range synchronously off the lock, like the exact placeholder
// path, so a Reserve at the same hint succeeds as soon as Release returns.
void TestCopyFallbackReleaseThenReserveSameHint() {
    const std::string native_mode = XMemVirtualAllocator::MappingModeName();
    XMemVirtualAllocator::SetForceCopyFallbackForTest(true);
    SX_REQUIRE(!XMemVirtualAllocator::ExactHostVaSupported());
    SX_REQUIRE(std::string(XMemVirtualAllocator::MappingModeName()) == "identity-copy-fallback");

    // Hold the release queue worker on a gate task: a release that still
    // depended on the queue could not have run before the next Reserve at the
    // same hint. The fixed release runs off the lock and does not use the queue.
    XMemReleaseQueue& queue = XMemReleaseQueue::Instance();
    queue.ClearPressureOverride();
    queue.Flush();
    queue.SetPressureOverride(false);
    std::atomic<bool> gate{false};
    std::atomic<bool> gate_started{false};
    queue.Enqueue(
        [&gate, &gate_started]() {
            gate_started.store(true);
            while (!gate.load()) {
                std::this_thread::yield();
            }
        },
        1);
    for (int spin = 0; spin < 100000 && !gate_started.load(); ++spin) {
        std::this_thread::yield();
    }
    SX_REQUIRE(gate_started.load());

    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    constexpr uintptr_t kHint = 0x0000015000000000ull;
    constexpr size_t kReservation = 2 * kXMemPageBytes;
    const size_t free_before = store.FreePageCount();

    bool ok = true;
    for (int round = 0; round < 16 && ok; ++round) {
        void* base = nullptr;
        ok = allocator
                 .Reserve(reinterpret_cast<void*>(kHint), kReservation,
                          XMemPageSize::Page64KB, &base)
                 .ok() &&
             reinterpret_cast<uintptr_t>(base) == kHint;
        if (ok) {
            ok = allocator.Commit(base, kReservation, XMemPageSize::Page64KB).ok() &&
                 allocator.MappedPageCount() == 2;
        }
        if (ok) {
            auto* bytes = static_cast<uint8_t*>(base);
            bytes[0] = static_cast<uint8_t>(0x40 + round);
            bytes[kReservation - 1] = static_cast<uint8_t>(0xA0 + round);
            ok = allocator.Release(base, kReservation).ok() &&
                 allocator.MappedPageCount() == 0 &&
                 store.FreePageCount() == free_before;
        }
        // The next round's Reserve at the same hint is the check: it must find
        // the address free in the allocator and in the OS.
    }

    // One last Reserve at the same hint after the loop's final Release.
    if (ok) {
        void* base = nullptr;
        ok = allocator
                 .Reserve(reinterpret_cast<void*>(kHint), kReservation,
                          XMemPageSize::Page64KB, &base)
                 .ok() &&
             reinterpret_cast<uintptr_t>(base) == kHint &&
             allocator.Release(base, kReservation).ok();
    }

    // With no hint the allocator stays healthy and hands out a range outside
    // the released one.
    void* chosen = nullptr;
    if (ok) {
        ok = allocator.Reserve(nullptr, kReservation, XMemPageSize::Page64KB, &chosen).ok() &&
             reinterpret_cast<uintptr_t>(chosen) != kHint &&
             allocator.Release(chosen, kReservation).ok();
    }

    gate.store(true);
    queue.Flush();
    queue.ClearPressureOverride();
    XMemVirtualAllocator::SetForceCopyFallbackForTest(false);

    SX_REQUIRE(ok);
    SX_REQUIRE(store.FreePageCount() == free_before);
    SX_REQUIRE(store.UsedPageCount() == 1);  // only the invalid PFN 0 stays allocated
    SX_REQUIRE(std::string(XMemVirtualAllocator::MappingModeName()) == native_mode);
}

// ---------------------------------------------------------------------------
// The read-only dirty-page watch over the PageBits sparse scan
// ---------------------------------------------------------------------------

void TestDirtyWatchSparseScan() {
#if defined(_WIN32)
    if (!XMemDirtyPageWatch::Supported()) {
        return;
    }
    constexpr size_t kRegionBytes = 8 * kMiB;
    void* region = VirtualAlloc(nullptr, kRegionBytes, MEM_RESERVE, PAGE_NOACCESS);
    SX_REQUIRE(region != nullptr);
    auto* bytes = static_cast<uint8_t*>(region);

    // Sixteen 4 KiB pages, one per 64 KiB frame, alternating between two tokens
    // so the scan must keep one token's dirty bits while answering the other.
    constexpr uint32_t kFrameBytes = 64 * 1024;
    constexpr uint32_t kPages = 16;
    constexpr uint64_t kTokenA = 0xA1A1;
    constexpr uint64_t kTokenB = 0xB2B2;
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    for (uint32_t i = 0; i < kPages; ++i) {
        void* page = bytes + i * kFrameBytes;
        SX_REQUIRE(VirtualAlloc(page, 4096, MEM_COMMIT, PAGE_READWRITE) != nullptr);
        const uint64_t token = (i % 2 == 0) ? kTokenA : kTokenB;
        SX_REQUIRE(watch.Watch(page, 4096, token, i).ok());
    }
    SX_REQUIRE(watch.WatchedPageCountFor(kTokenA) == kPages / 2);
    SX_REQUIRE(watch.WatchedPageCountFor(kTokenB) == kPages / 2);

    // Write every even page of A and every other page of B. The stores fault
    // into the watch handler, which sets one PageBits bit per page.
    for (uint32_t i = 0; i < kPages; i += 2) {
        bytes[i * kFrameBytes] ^= 0x5A;
    }
    for (uint32_t i = 1; i < kPages; i += 4) {
        bytes[i * kFrameBytes] ^= 0xA5;
    }

    std::vector<uint32_t> dirty_a;
    SX_REQUIRE(watch.TakeDirty(kTokenA, dirty_a).ok());
    std::vector<uint32_t> expected_a;
    for (uint32_t i = 0; i < kPages; i += 2) {
        expected_a.push_back(i);
    }
    SX_REQUIRE(dirty_a == expected_a);

    // Taking A must not have cleared B's bits.
    std::vector<uint32_t> dirty_b;
    SX_REQUIRE(watch.TakeDirty(kTokenB, dirty_b).ok());
    std::vector<uint32_t> expected_b = {1, 5, 9, 13};
    SX_REQUIRE(dirty_b == expected_b);

    // Both re-armed: the next take of either token is empty.
    SX_REQUIRE(watch.TakeDirty(kTokenA, dirty_a).ok());
    SX_REQUIRE(dirty_a.empty());
    SX_REQUIRE(watch.TakeDirty(kTokenB, dirty_b).ok());
    SX_REQUIRE(dirty_b.empty());

    // One more write on each token comes back once.
    bytes[0] ^= 0xFF;
    bytes[1 * kFrameBytes] ^= 0xFF;
    SX_REQUIRE(watch.TakeDirty(kTokenA, dirty_a).ok());
    SX_REQUIRE(dirty_a.size() == 1 && dirty_a[0] == 0);
    SX_REQUIRE(watch.TakeDirty(kTokenB, dirty_b).ok());
    SX_REQUIRE(dirty_b.size() == 1 && dirty_b[0] == 1);

    watch.Forget(kTokenA);
    watch.Forget(kTokenB);
    SX_REQUIRE(watch.WatchedPageCountFor(kTokenA) == 0);
    SX_REQUIRE(watch.WatchedPageCountFor(kTokenB) == 0);
    VirtualFree(region, 0, MEM_RELEASE);
#endif
}

}  // namespace

int main() {
    TestPageBitsRadix();
    TestCommittedRegionCache();
    TestShardedCountersAndIndices();
    TestRegistrySharding();
    TestReleaseQueueOffLockAndBound();
    TestOffLockTeardownUnderConcurrency();
    TestCopyFallbackReleaseThenReserveSameHint();
    TestDirtyWatchSparseScan();
    std::printf("i404 xmem sharding: all checks passed\n");
    return 0;
}
