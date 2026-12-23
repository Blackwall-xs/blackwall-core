// N4 - XMem mapping tests. Synthetic addresses and pages only; no game data.
#include "sx_check.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <csignal>
#include <signal.h>
#include <sys/mman.h>
// Linux gained MAP_FIXED_NOREPLACE in 4.17; older headers do not define it.
#if !defined(MAP_FIXED_NOREPLACE)
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#endif

#include "blackwall/core/config.h"
#include "blackwall/core/memory_hotspots.h"
#include "blackwall/kernel/xmem_dirty_watch.h"
#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/kernel/xmem_release_queue.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "blackwall/gpu/d3d12_backend.h"
// The runner itself is Windows-only (src/runtime/emulator.cpp is not part of the
// standalone host build), so the opt-in assertions below compile only there.
#include "blackwall/runtime/emulator.h"
#endif

namespace {

using namespace blackwall;

#if !defined(__linux__)
// Reserved-but-unused identity addresses, all well outside the host arena.
constexpr uintptr_t kHint64K = 0x0000013000000000ull;
constexpr uintptr_t kHint64KSecond = 0x0000013100000000ull;
constexpr uintptr_t kHint2MB = 0x0000014000000000ull;
#else
// Issue #806: a fixed synthetic hint is only free where the host has not
// already reserved it. AddressSanitizer keeps its shadow and its shadow gap
// mapped across much of the low address space, so a constant that is free on a
// plain host is taken there and a fixed-address reservation at it fails. Each
// hint is probed once with the same fixed-address mapping a reservation makes,
// and the probe gives the range back so the test still reserves it. The
// candidates start above the sanitizer shadow region, step one tebibyte at a
// time and stay below the top-down mappings of the upper address space.
uintptr_t ProbeIdentityHint(uintptr_t start, uint64_t alignment, size_t size) {
    constexpr uintptr_t kStep = 0x0000010000000000ull;
    constexpr uintptr_t kLimit = 0x0000600000000000ull;
    for (uintptr_t candidate = start; candidate < kLimit; candidate += kStep) {
        if (candidate % alignment != 0) {
            continue;
        }
        void* got = mmap(reinterpret_cast<void*>(candidate), size, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (got == MAP_FAILED) {
            continue;
        }
        munmap(got, size);
        if (reinterpret_cast<uintptr_t>(got) != candidate) {
            continue;
        }
        return candidate;
    }
    return 0;
}

const uintptr_t kHint64K =
    ProbeIdentityHint(0x0000100000000000ull, kXMemPageBytes, static_cast<size_t>(kXMemClusterBytes));
const uintptr_t kHint64KSecond =
    ProbeIdentityHint(0x0000140000000000ull, kXMemPageBytes, static_cast<size_t>(kXMemClusterBytes));
const uintptr_t kHint2MB =
    ProbeIdentityHint(0x0000180000000000ull, kXMemClusterBytes, static_cast<size_t>(kXMemClusterBytes));
#endif

// The synthetic identity hints every hinted reservation below uses have to be
// distinct and aligned before any test runs. A function takes them as values
// so a constant hint on the fixed-constant hosts is not a constant condition.
void RequireValidIdentityHints(uintptr_t hint64k, uintptr_t hint64k_second, uintptr_t hint2mb) {
    SX_REQUIRE(hint64k != 0);
    SX_REQUIRE(hint64k_second != 0);
    SX_REQUIRE(hint2mb != 0);
    SX_REQUIRE(hint64k != hint64k_second);
    SX_REQUIRE(hint64k % kXMemPageBytes == 0);
    SX_REQUIRE(hint64k_second % kXMemPageBytes == 0);
    SX_REQUIRE(hint2mb % kXMemClusterBytes == 0);
}

XMemPageSize Page64K() { return XMemPageSize::Page64KB; }

void FillPattern(uint8_t* dst, size_t bytes, uint8_t seed) {
    for (size_t i = 0; i < bytes; ++i) {
        dst[i] = static_cast<uint8_t>(seed + i);
    }
}

// The one frame the store holds beyond the invalid PFN 0. A test that leaves a
// single allocated frame reads its PFN here, including on the copy-fallback
// path, where DescribeSpan (exact-view pages only) cannot name it.
XMemPfn SoleAllocatedPfn(const XMemPhysicalPageStore& store) {
    XMemPfn found = kXMemInvalidPfn;
    size_t count = 0;
    for (XMemPfn pfn = 1; pfn < store.CapacityPages(); ++pfn) {
        if (store.IsAllocated(pfn)) {
            found = pfn;
            ++count;
        }
    }
    SX_REQUIRE(count == 1);
    return found;
}

// ---------------------------------------------------------------------------
// Physical page frame store
// ---------------------------------------------------------------------------

void TestPhysicalPageStore() {
    // Four 2 MiB clusters: 128 x 64 KiB frames, with the invalid PFN 0 reserved.
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    SX_REQUIRE(store.ClusterCount() == 4);
    SX_REQUIRE(store.CapacityPages() == 4 * kXMemClusterPages);
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(store.FreePageCount() == 127);

    std::vector<XMemPfn> pages;
    SX_REQUIRE(store.AllocatePages(5, pages).ok());
    SX_REQUIRE(pages.size() == 5);
    for (XMemPfn pfn : pages) {
        SX_REQUIRE(pfn != kXMemInvalidPfn);
        SX_REQUIRE(store.IsAllocated(pfn));
    }
    SX_REQUIRE(store.UsedPageCount() == 6);
    SX_REQUIRE(!store.IsAllocated(kXMemInvalidPfn));

    // A full-cluster request is one contiguous 2 MiB cluster.
    std::vector<XMemPfn> cluster;
    SX_REQUIRE(store.AllocateCluster(cluster).ok());
    SX_REQUIRE(cluster.size() == kXMemClusterPages);
    SX_REQUIRE(store.IsClusterAligned(cluster.front()));
    for (size_t i = 1; i < cluster.size(); ++i) {
        SX_REQUIRE(cluster[i] == cluster[0] + i);
    }
    SX_REQUIRE(store.UsedPageCount() == 6 + kXMemClusterPages);

    // Page contents survive a store round-trip.
    const uint8_t pattern[16] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
                                 0x90, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0, 0xF0, 0x01};
    SX_REQUIRE(store.CopyPageToStore(pages[1], pattern, sizeof(pattern)).ok());
    uint8_t read_back[16] = {};
    SX_REQUIRE(store.CopyPageFromStore(pages[1], read_back, sizeof(read_back)).ok());
    SX_REQUIRE(std::memcmp(pattern, read_back, sizeof(pattern)) == 0);

    SX_REQUIRE(store.FreePages(cluster).ok());
    SX_REQUIRE(store.FreePages(pages).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(!store.IsAllocated(pages[0]));

    // Invalid frees are refused instead of silently ignored.
    SX_REQUIRE(!store.FreePages({pages[0]}).ok());
    std::vector<XMemPfn> too_many;
    SX_REQUIRE(!store.AllocatePages(store.CapacityPages() + 1, too_many).ok());
    SX_REQUIRE(too_many.empty());
}

// Defect: the reported free frame count has to be reachable by the allocator.
void TestFreeFrameCountIsAllocatable() {
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    SX_REQUIRE(store.CapacityPages() == 128);
    const size_t free_pages = store.FreePageCount();
    SX_REQUIRE(free_pages == 127);

    std::vector<XMemPfn> pages;
    SX_REQUIRE(store.AllocatePages(free_pages, pages).ok());
    SX_REQUIRE(pages.size() == free_pages);
    SX_REQUIRE(store.FreePageCount() == 0);
    SX_REQUIRE(store.UsedPageCount() == store.CapacityPages());
    for (XMemPfn pfn : pages) {
        SX_REQUIRE(pfn != kXMemInvalidPfn);
        SX_REQUIRE(store.IsAllocated(pfn));
    }

    // Nothing is left, so nothing can be handed out, and the store recovers.
    std::vector<XMemPfn> nothing;
    SX_REQUIRE(!store.AllocatePages(1, nothing).ok());
    SX_REQUIRE(store.FreePages(pages).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(store.FreePageCount() == free_pages);
    SX_REQUIRE(store.AllocatePages(free_pages, nothing).ok());
    SX_REQUIRE(store.FreePages(nothing).ok());
}

// Defect: a PFN repeated inside one FreePages call must not double-decrement.
void TestDuplicateFreeIsRejected() {
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    std::vector<XMemPfn> pages;
    SX_REQUIRE(store.AllocatePages(4, pages).ok());
    const size_t used = store.UsedPageCount();

    SX_REQUIRE(!store.FreePages({pages[0], pages[0]}).ok());
    SX_REQUIRE(store.UsedPageCount() == used);
    SX_REQUIRE(store.IsAllocated(pages[0]));

    SX_REQUIRE(!store.FreePages({pages[0], pages[1], pages[1], pages[2]}).ok());
    SX_REQUIRE(store.UsedPageCount() == used);
    for (XMemPfn pfn : pages) {
        SX_REQUIRE(store.IsAllocated(pfn));
    }

    // The accounting is still sound afterwards.
    SX_REQUIRE(store.FreePages(pages).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(store.FreePageCount() == 127);
    SX_REQUIRE(!store.FreePages(pages).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
}

// Waits for a flag with a wall-clock bound. A test that hangs is worse than a
// test that fails, so running out of time fails the test loudly instead of
// blocking forever.
void WaitForFlag(const std::atomic<bool>& flag, const char* what) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!flag.load()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::fprintf(stderr, "concurrent-copy: timed out waiting for %s\n", what);
            std::fflush(stderr);
            SX_REQUIRE(false);
        }
        std::this_thread::yield();
    }
}

// Defect: a copy must not read a cluster backing store that another thread is
// releasing.
//
// This is a smoke test, not a proof. It must not crash, it must make progress,
// and the store's counters must be coherent afterwards. It is NOT evidence that
// no use-after-free happens: the build has no sanitizer (`CMakeLists.txt` sets
// no `-fsanitize` and both CI jobs configure `CMAKE_BUILD_TYPE=Release`), so a
// copy into freed memory would be silent here. On Windows the store lock is the
// only thing involved and a released section handle is not dereferenced by the
// copy, so the test cannot fail there even with the lock removed; the unsafe
// read was the non-Windows `clusters_[cluster].section` pointer.
//
// The progress assertions at the end therefore do not depend on the scheduler:
// the reader announces that it is running before the publisher publishes
// anything, and the first published frame is a handshake that waits, with a
// time bound, until the reader has copied out of it while the cluster is still
// allocated. The remaining iterations stay free-running, so the concurrent
// release pressure this test is for is unchanged.
void TestConcurrentCopyAndClusterRelease() {
    XMemPhysicalPageStore store(2ull * kXMemClusterBytes);
    std::mutex shared_mutex;
    XMemPfn shared = kXMemInvalidPfn;
    std::atomic<int> copies{0};
    std::atomic<int> attempts{0};
    std::atomic<bool> finished{false};
    std::atomic<bool> reader_ready{false};
    std::atomic<bool> consumed{false};

    std::thread reader([&] {
        uint8_t buffer[256];
        FillPattern(buffer, sizeof(buffer), 0x11);
        // The publisher waits for this before it publishes anything, so the
        // reader is known to be running and to have reached the top of its
        // loop. Without it the reader could be scheduled only after every
        // frame had already been published and taken back.
        reader_ready.store(true);
        while (!finished.load()) {
            XMemPfn pfn = kXMemInvalidPfn;
            {
                std::lock_guard<std::mutex> lock(shared_mutex);
                pfn = shared;
            }
            if (pfn == kXMemInvalidPfn) {
                std::this_thread::yield();
                continue;
            }
            // The copy may legitimately fail once the cluster is released. The
            // test only requires that this loop keeps running and that the
            // store keeps its counters consistent.
            ++attempts;
            if (store.CopyPageToStore(pfn, buffer, sizeof(buffer)).ok()) {
                ++copies;
            }
            uint8_t read_back[256] = {};
            store.CopyPageFromStore(pfn, read_back, sizeof(read_back));
            // Reported after the copy attempt, never before: the publisher must
            // not free the cluster between the signal and the copy.
            consumed.store(true);
        }
    });

    WaitForFlag(reader_ready, "the reader thread to start");

    for (int i = 0; i < 2000; ++i) {
        std::vector<XMemPfn> cluster;
        if (!store.AllocateCluster(cluster).ok()) {
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(shared_mutex);
            shared = cluster.front();
        }
        if (i == 0) {
            // The first published frame is a handshake: the cluster is only
            // freed once the reader has copied out of it, so the overlap this
            // test exists for has happened instead of merely being possible.
            WaitForFlag(consumed, "the reader to copy out of the first published frame");
        } else {
            std::this_thread::yield();
        }
        {
            std::lock_guard<std::mutex> lock(shared_mutex);
            shared = kXMemInvalidPfn;
        }
        SX_REQUIRE(store.FreePages(cluster).ok());
    }
    finished.store(true);
    reader.join();

    // The two clusters are 64 pages; PFN 0 stays reserved.
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(store.FreePageCount() == 63);
    // Progress, guaranteed by the handshake above rather than only observed: the
    // reader took work from a live shared frame, and at least one copy of a live
    // frame succeeded while the publisher still held the cluster. An assertion
    // that can fail for a real reason: break the handshake and this goes red.
    SX_REQUIRE(attempts.load() > 0);
    SX_REQUIRE(copies.load() > 0);
}

// ---------------------------------------------------------------------------
// Virtual allocator
// ---------------------------------------------------------------------------

#if defined(__linux__)
// Issue #806: a hintless reservation must not depend on the fixed arena base
// being free. With the allocator's retry window occupied, it has to place the
// reservation at an address the host hands it and keep it aligned.
void TestHintlessReservationEscapesBlockedArena() {
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    // The first hintless 64 KiB candidate is the fixed arena base and the
    // eight failed attempts advance it by one page each. Occupy that window
    // so every fixed candidate fails; if the host has already mapped it (a
    // sanitizer shadow does), that is the same situation and there is nothing
    // of ours to unmap afterwards.
    constexpr uintptr_t kArenaBase = 0x0000010000000000ull;
    constexpr size_t kArenaWindow = static_cast<size_t>(8 * kXMemPageBytes);
    void* blocked = mmap(reinterpret_cast<void*>(kArenaBase), kArenaWindow, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (blocked != MAP_FAILED && reinterpret_cast<uintptr_t>(blocked) != kArenaBase) {
        munmap(blocked, kArenaWindow);
        blocked = MAP_FAILED;
    }
    const bool owned_block = blocked != MAP_FAILED;

    void* base = nullptr;
    const Status st = allocator.Reserve(nullptr, kXMemPageBytes, Page64K(), &base);
    if (owned_block) {
        munmap(blocked, kArenaWindow);
    }
    SX_REQUIRE(st.ok());
    SX_REQUIRE(base != nullptr);
    const uintptr_t placed = reinterpret_cast<uintptr_t>(base);
    SX_REQUIRE(placed % kXMemPageBytes == 0);
    SX_REQUIRE(placed < kArenaBase || placed >= kArenaBase + kArenaWindow);
    SX_REQUIRE(allocator.Release(base, kXMemPageBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
}
#endif

// Defect: a misaligned reservation hint used to be rounded up to the next
// aligned address and reported as a success at the wrong address.
void TestReserveHintContracts() {
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* out = reinterpret_cast<void*>(static_cast<uintptr_t>(0xDEADBEEF));
    Status st = allocator.Reserve(reinterpret_cast<void*>(0x1000), kXMemPageBytes, Page64K(), &out);
    SX_REQUIRE(!st.ok());
    SX_REQUIRE(st.code == StatusCode::InvalidArgument);
    SX_REQUIRE(out == nullptr);
    st = allocator.Reserve(reinterpret_cast<void*>(kHint64K + 0x1000), kXMemPageBytes, Page64K(), &out);
    SX_REQUIRE(!st.ok());
    SX_REQUIRE(out == nullptr);

    // An aligned hint is placed at exactly that address.
    void* hint = reinterpret_cast<void*>(kHint64K);
    SX_REQUIRE(allocator.Reserve(hint, kXMemPageBytes, Page64K(), &out).ok());
    SX_REQUIRE(out == hint);
    SX_REQUIRE(allocator.Release(out, kXMemPageBytes).ok());

    // 2 MiB pages need a 2 MiB aligned hint: 64 KiB alignment is not enough.
    out = nullptr;
    SX_REQUIRE(!allocator.Reserve(reinterpret_cast<void*>(kHint64K + kXMemPageBytes), kXMemClusterBytes,
                                  XMemPageSize::Page2MB, &out)
                   .ok());
    SX_REQUIRE(out == nullptr);

    void* hint2mb = reinterpret_cast<void*>(kHint2MB);
    SX_REQUIRE(allocator.Reserve(hint2mb, kXMemClusterBytes, XMemPageSize::Page2MB, &out).ok());
    SX_REQUIRE(out == hint2mb);
    SX_REQUIRE(allocator.Commit(out, kXMemClusterBytes, XMemPageSize::Page2MB).ok());
    SX_REQUIRE(allocator.MappedPageCount() == kXMemClusterPages);
    SX_REQUIRE(allocator.Release(out, kXMemClusterBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
}

void TestIdentityAllocator() {
    XMemPhysicalPageStore store(16ull * 1024ull * 1024ull);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    // Explicit game VA. The host address returned must be the same value.
    void* hint = reinterpret_cast<void*>(kHint64K);
    void* base = nullptr;
    Status st = allocator.Reserve(hint, static_cast<size_t>(kXMemClusterBytes), Page64K(), &base);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(base != nullptr);
    SX_REQUIRE(reinterpret_cast<uintptr_t>(base) == reinterpret_cast<uintptr_t>(hint));

    st = allocator.Commit(base, static_cast<size_t>(kXMemClusterBytes), Page64K());
    SX_REQUIRE(st.ok());
    SX_REQUIRE(allocator.MappedPageCount() == kXMemClusterPages);
    SX_REQUIRE(store.UsedPageCount() == 1 + kXMemClusterPages);
    SX_REQUIRE(allocator.IsMapped(base));

    // Identity in practice: write through the game address, read it back.
    auto* bytes = static_cast<uint8_t*>(base);
    bytes[0] = 0xC3;
    bytes[12345] = 0x3C;
    bytes[static_cast<size_t>(kXMemClusterBytes) - 1] = 0x99;
    SX_REQUIRE(bytes[0] == 0xC3);
    SX_REQUIRE(bytes[12345] == 0x3C);
    SX_REQUIRE(bytes[static_cast<size_t>(kXMemClusterBytes) - 1] == 0x99);

    // A second reservation must not overlap and keeps identity.
    void* second = nullptr;
    st = allocator.Reserve(nullptr, static_cast<size_t>(2 * kXMemPageBytes), Page64K(), &second);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(reinterpret_cast<uintptr_t>(second) % kXMemPageBytes == 0);
    SX_REQUIRE(reinterpret_cast<uintptr_t>(second) != reinterpret_cast<uintptr_t>(base));

    std::vector<XMemPfn> pages;
    SX_REQUIRE(store.AllocatePages(2, pages).ok());
    std::vector<std::pair<void*, XMemPfn>> entries{
        {second, pages[0]},
        {static_cast<uint8_t*>(second) + kXMemPageBytes, pages[1]},
    };
    st = allocator.MapScatter(entries);
    SX_REQUIRE(st.ok());
    static_cast<uint8_t*>(second)[0] = 0x5E;
    static_cast<uint8_t*>(second)[kXMemPageBytes] = 0xE5;
    SX_REQUIRE(allocator.Unmap(second, 2 * kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == kXMemClusterPages);

    // The PFNs keep their contents after the view is unmapped.
    SX_REQUIRE(allocator.Map(second, pages).ok());
    SX_REQUIRE(static_cast<uint8_t*>(second)[0] == 0x5E);
    SX_REQUIRE(static_cast<uint8_t*>(second)[kXMemPageBytes] == 0xE5);
    SX_REQUIRE(allocator.Unmap(second, 2 * kXMemPageBytes).ok());
    SX_REQUIRE(store.FreePages(pages).ok());
    SX_REQUIRE(allocator.Release(second, 2 * kXMemPageBytes).ok());

    // A range that was never reserved is refused, and a range that is reserved
    // but not aligned for the requested page size is refused by the alignment
    // check rather than by the reservation lookup.
    SX_REQUIRE(!allocator.Commit(reinterpret_cast<void*>(0x1234), kXMemPageBytes, Page64K()).ok());
    const uintptr_t not_aligned = reinterpret_cast<uintptr_t>(base) + kXMemPageBytes;
    const Status misaligned = allocator.Commit(reinterpret_cast<void*>(not_aligned), kXMemClusterBytes,
                                              XMemPageSize::Page2MB);
    SX_REQUIRE(!misaligned.ok());
    SX_REQUIRE(misaligned.code == StatusCode::InvalidArgument);

    // Decommit frees the PFNs and keeps the reservation for a later commit.
    SX_REQUIRE(allocator.Decommit(base, static_cast<size_t>(kXMemClusterBytes)).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 0);
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(allocator.Commit(base, static_cast<size_t>(kXMemClusterBytes), Page64K()).ok());

    // A partially used region releases cleanly.
    SX_REQUIRE(allocator.Release(base, static_cast<size_t>(kXMemClusterBytes)).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(allocator.MappedPageCount() == 0);

    const XMemMetricsSnapshot snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Reserve)].count > 0);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Commit)].count > 0);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Decommit)].count > 0);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Release)].count > 0);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Map)].count > 0);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Scatter)].count > 0);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Unmap)].count > 0);
    // The aggregate counters have to agree with the per-operation counters they
    // are built from: a mismatch means Snapshot() summed the wrong things.
    uint64_t recorded_ops = 0;
    uint64_t recorded_max = 0;
    for (const XMemPageOpStats& stats : snapshot.ops) {
        recorded_ops += stats.count;
        recorded_max = std::max(recorded_max, stats.max_ns);
    }
    SX_REQUIRE(recorded_ops == snapshot.page_ops);
    SX_REQUIRE(recorded_max == snapshot.page_op_max_ns);
    SX_REQUIRE(snapshot.page_ops >= 7);
}

// Issue #771: one physical frame at two game addresses. The binding table keys
// on frame and view with an alias count, so a second bind of one frame adds a
// view instead of being refused. Before this change the table refused the
// second bind because no alias count existed, and tearing down one alias would
// have freed a frame another address still used.
void TestFrameAliasMapping() {
    XMemPhysicalPageStore store(4ull * kXMemClusterBytes);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* base = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64K), 2 * kXMemPageBytes, Page64K(), &base).ok());
    void* other = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64KSecond), 2 * kXMemPageBytes, Page64K(), &other).ok());

    std::vector<XMemPfn> frame;
    SX_REQUIRE(store.AllocatePages(1, frame).ok());
    const size_t baseline = store.UsedPageCount();

    // A PFN that is not allocated at all is still refused.
    SX_REQUIRE(!allocator.Map(base, {kXMemInvalidPfn}).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 0);

    // The same frame at two addresses succeeds: one frame, two views.
    SX_REQUIRE(allocator.MapScatter({{base, frame[0]},
                                     {static_cast<uint8_t*>(base) + kXMemPageBytes, frame[0]}})
                   .ok());
    SX_REQUIRE(allocator.MappedPageCount() == 2);
    SX_REQUIRE(allocator.IsMapped(base));
    SX_REQUIRE(allocator.IsMapped(static_cast<uint8_t*>(base) + kXMemPageBytes));
    // A second bind at an address that already holds a view is still refused.
    SX_REQUIRE(!allocator.Map(base, {frame[0]}).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 2);

    // Metrics carry the alias count: one frame is aliased across two views.
    XMemMetricsSnapshot snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.aliased_frames == 1);
    SX_REQUIRE(snapshot.max_frame_aliases == 2);
    SX_REQUIRE(snapshot.alias_bindings_total == 1);

    if (XMemVirtualAllocator::ExactHostVaSupported()) {
        // Two views of one frame share its pages: a write through one is
        // visible through the other.
        auto* first = static_cast<uint8_t*>(base);
        auto* second = first + kXMemPageBytes;
        FillPattern(first, 4096, 0x41);
        SX_REQUIRE(second[0] == 0x41);
        SX_REQUIRE(second[255] == static_cast<uint8_t>(0x41 + 255));
        second[kXMemPageBytes - 1] = 0x5E;
        SX_REQUIRE(first[kXMemPageBytes - 1] == 0x5E);
    }

    // Freeing one view leaves the other view mapped and valid.
    SX_REQUIRE(allocator.Decommit(base, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 1);
    SX_REQUIRE(!allocator.IsMapped(base));
    SX_REQUIRE(allocator.IsMapped(static_cast<uint8_t*>(base) + kXMemPageBytes));
    snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.aliased_frames == 0);
    SX_REQUIRE(snapshot.max_frame_aliases == 2);
    // Caller-owned frame: not freed while a view is mapped, nor after.
    SX_REQUIRE(store.UsedPageCount() == baseline);
    SX_REQUIRE(store.IsAllocated(frame[0]));

    // The last view goes: one frame, no views left.
    SX_REQUIRE(allocator.Unmap(static_cast<uint8_t*>(base) + kXMemPageBytes, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 0);
    SX_REQUIRE(store.UsedPageCount() == baseline);
    SX_REQUIRE(store.IsAllocated(frame[0]));
    SX_REQUIRE(store.FreePages(frame).ok());
    SX_REQUIRE(store.UsedPageCount() == baseline - 1);

    // The same frame twice in one Map call is two views as well, and a third
    // view at another reservation adds one more alias.
    std::vector<XMemPfn> shared_frame;
    SX_REQUIRE(store.AllocatePages(1, shared_frame).ok());
    const size_t shared_baseline = store.UsedPageCount();
    SX_REQUIRE(allocator.Map(other, {shared_frame[0], shared_frame[0]}).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 2);
    SX_REQUIRE(allocator.Map(base, {shared_frame[0]}).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 3);
    snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.aliased_frames == 1);
    SX_REQUIRE(snapshot.max_frame_aliases == 3);
    SX_REQUIRE(snapshot.alias_bindings_total == 3);
    if (XMemVirtualAllocator::ExactHostVaSupported()) {
        auto* at_base = static_cast<uint8_t*>(base);
        auto* at_other = static_cast<uint8_t*>(other);
        at_base[7] = 0xB3;
        SX_REQUIRE(at_other[7] == 0xB3);
        SX_REQUIRE(at_other[kXMemPageBytes + 7] == 0xB3);
        at_other[kXMemPageBytes * 2 - 1] = 0x4C;
        SX_REQUIRE(at_base[kXMemPageBytes - 1] == 0x4C);
    }
    // Dropping one view leaves two views of the frame alive; unmap of the
    // other reservation drops both of its views in one batch and leaves none.
    SX_REQUIRE(allocator.Decommit(base, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 2);
    snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.aliased_frames == 1);
    SX_REQUIRE(allocator.Unmap(other, 2 * kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 0);
    snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.aliased_frames == 0);
    SX_REQUIRE(store.UsedPageCount() == shared_baseline);
    SX_REQUIRE(store.FreePages(shared_frame).ok());
    SX_REQUIRE(allocator.Release(other, 2 * kXMemPageBytes).ok());
    SX_REQUIRE(allocator.Release(base, 2 * kXMemPageBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
}

// Issue #771: a frame allocated by Commit and bound at a second address by Map.
// The frame belongs to the allocator through every view, so the second view
// keeps its contents when one view goes and the frame returns to the store only
// when the last view is dropped. Dropping two views of the frame in one Unmap
// batch frees the frame once, not zero and not twice.
void TestCommittedFrameAliasReleasesOnLastView() {
    XMemPhysicalPageStore store(4ull * kXMemClusterBytes);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* base = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64K), 2 * kXMemPageBytes, Page64K(), &base).ok());
    void* other = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64KSecond), kXMemPageBytes, Page64K(), &other).ok());
    const size_t baseline = store.UsedPageCount();

    SX_REQUIRE(allocator.Commit(base, kXMemPageBytes, Page64K()).ok());
    SX_REQUIRE(store.UsedPageCount() == baseline + 1);
    const XMemPfn committed = SoleAllocatedPfn(store);

    // Second view over the committed frame at another reservation, third view
    // one page into the committed reservation.
    SX_REQUIRE(allocator.Map(other, {committed}).ok());
    SX_REQUIRE(allocator.Map(static_cast<uint8_t*>(base) + kXMemPageBytes, {committed}).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 3);
    XMemMetricsSnapshot snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.aliased_frames == 1);
    SX_REQUIRE(snapshot.max_frame_aliases == 3);
    SX_REQUIRE(snapshot.alias_bindings_total == 2);

    if (XMemVirtualAllocator::ExactHostVaSupported()) {
        auto* committed_bytes = static_cast<uint8_t*>(base);
        auto* other_bytes = static_cast<uint8_t*>(other);
        committed_bytes[3] = 0x6A;
        SX_REQUIRE(other_bytes[3] == 0x6A);
        SX_REQUIRE(committed_bytes[kXMemPageBytes + 3] == 0x6A);
        other_bytes[kXMemPageBytes - 1] = 0xD1;
        SX_REQUIRE(committed_bytes[kXMemPageBytes - 1] == 0xD1);
    }

    // Freeing the second view leaves the committed frame allocated and mapped.
    SX_REQUIRE(allocator.Unmap(other, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 2);
    SX_REQUIRE(allocator.IsMapped(base));
    SX_REQUIRE(store.UsedPageCount() == baseline + 1);

    // One Unmap drops both remaining views of the committed frame in a single
    // batch: the last alias returns the frame to the store exactly once.
    SX_REQUIRE(allocator.Unmap(base, 2 * kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 0);
    SX_REQUIRE(store.UsedPageCount() == baseline);
    snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.aliased_frames == 0);

    // The same through Decommit: one view dropped, frame held; last view
    // dropped, frame returns to the store.
    SX_REQUIRE(allocator.Commit(base, kXMemPageBytes, Page64K()).ok());
    const XMemPfn recommitted = SoleAllocatedPfn(store);
    SX_REQUIRE(allocator.Map(other, {recommitted}).ok());
    SX_REQUIRE(store.UsedPageCount() == baseline + 1);
    SX_REQUIRE(allocator.Decommit(base, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 1);
    SX_REQUIRE(allocator.IsMapped(other));
    SX_REQUIRE(store.UsedPageCount() == baseline + 1);
    SX_REQUIRE(allocator.Decommit(other, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 0);
    SX_REQUIRE(store.UsedPageCount() == baseline);

    SX_REQUIRE(allocator.Release(other, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.Release(base, 2 * kXMemPageBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
}

// Issue #937: the copy-fallback path keeps one shared backing page per frame,
// keyed by PFN. Two aliases map the same private page, so a write through one
// is visible through the other, the store is seeded once on first bind, and
// the copy-back runs once when the last alias unbinds.
void TestFrameAliasCopyFallback() {
    XMemPhysicalPageStore store(4ull * kXMemClusterBytes);
    XMemMetrics metrics;
    std::vector<XMemPfn> frame;
    SX_REQUIRE(store.AllocatePages(1, frame).ok());
    const size_t baseline = store.UsedPageCount();

    std::vector<uint8_t> seed(kXMemPageBytes);
    FillPattern(seed.data(), seed.size(), 0x33);
    SX_REQUIRE(store.CopyPageToStore(frame[0], seed.data(), seed.size()).ok());

    XMemVirtualAllocator::SetForceCopyFallbackForTest(true);
    {
        XMemVirtualAllocator allocator(store, metrics);
        void* base = nullptr;
        SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64K), kXMemPageBytes, Page64K(), &base).ok());
        void* other = nullptr;
        SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64KSecond), kXMemPageBytes, Page64K(), &other).ok());

        // Two views of one caller-owned frame share the frame's backing page:
        // the first bind copies the store page in once, the second copies zero.
        SX_REQUIRE(allocator.Map(base, {frame[0]}).ok());
        SX_REQUIRE(allocator.Map(other, {frame[0]}).ok());
        SX_REQUIRE(allocator.MappedPageCount() == 2);
        auto* first = static_cast<uint8_t*>(base);
        auto* second = static_cast<uint8_t*>(other);
        SX_REQUIRE(first[0] == 0x33);
        SX_REQUIRE(second[0] == 0x33);
        XMemMetricsSnapshot snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
        SX_REQUIRE(snapshot.aliased_frames == 1);
        SX_REQUIRE(snapshot.max_frame_aliases == 2);
        SX_REQUIRE(snapshot.alias_bindings_total == 1);
        SX_REQUIRE(snapshot.shared_backing_pages == 1);
        SX_REQUIRE(snapshot.shared_backing_pages_total == 1);
        SX_REQUIRE(snapshot.bytes_copied_total == kXMemPageBytes);

        // A write through one alias is visible through the other.
        FillPattern(first, 4096, 0x71);
        for (size_t i = 0; i < 4096; ++i) {
            SX_REQUIRE(second[i] == static_cast<uint8_t>(0x71 + i));
        }
        second[kXMemPageBytes - 1] = 0x92;
        SX_REQUIRE(first[kXMemPageBytes - 1] == 0x92);

        // Dropping one of two aliases only removes its view: no copy-back yet,
        // the shared backing page stays alive, and the other alias is valid.
        SX_REQUIRE(allocator.Unmap(base, kXMemPageBytes).ok());
        SX_REQUIRE(allocator.MappedPageCount() == 1);
        SX_REQUIRE(allocator.IsMapped(other));
        SX_REQUIRE(second[0] == 0x71);
        snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
        SX_REQUIRE(snapshot.aliased_frames == 0);
        SX_REQUIRE(snapshot.shared_backing_pages == 1);
        SX_REQUIRE(snapshot.bytes_copied_total == kXMemPageBytes);
        uint8_t probe[8] = {};
        SX_REQUIRE(store.CopyPageFromStore(frame[0], probe, sizeof(probe)).ok());
        SX_REQUIRE(probe[0] == 0x33);
        SX_REQUIRE(store.UsedPageCount() == baseline);

        // Dropping the last alias copies the shared page back to the store
        // exactly once; the frame stays the caller's to free.
        SX_REQUIRE(allocator.Unmap(other, kXMemPageBytes).ok());
        SX_REQUIRE(allocator.MappedPageCount() == 0);
        snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
        SX_REQUIRE(snapshot.shared_backing_pages == 0);
        SX_REQUIRE(snapshot.shared_backing_pages_total == 1);
        SX_REQUIRE(snapshot.bytes_copied_total == 2 * kXMemPageBytes);
        SX_REQUIRE(store.CopyPageFromStore(frame[0], probe, sizeof(probe)).ok());
        SX_REQUIRE(probe[0] == 0x71);
        SX_REQUIRE(store.UsedPageCount() == baseline);
        SX_REQUIRE(store.FreePages(frame).ok());
        SX_REQUIRE(store.UsedPageCount() == baseline - 1);

        // A committed frame aliased at a second address in fallback mode: the
        // first view dropping leaves the frame allocated, the last returns it.
        SX_REQUIRE(allocator.Commit(base, kXMemPageBytes, Page64K()).ok());
        SX_REQUIRE(store.UsedPageCount() == baseline);
        const XMemPfn committed = SoleAllocatedPfn(store);
        SX_REQUIRE(allocator.Map(other, {committed}).ok());
        SX_REQUIRE(allocator.MappedPageCount() == 2);
        snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
        SX_REQUIRE(snapshot.aliased_frames == 1);
        SX_REQUIRE(snapshot.alias_bindings_total == 2);
        SX_REQUIRE(allocator.Unmap(other, kXMemPageBytes).ok());
        SX_REQUIRE(allocator.MappedPageCount() == 1);
        SX_REQUIRE(store.UsedPageCount() == baseline);
        SX_REQUIRE(allocator.Unmap(base, kXMemPageBytes).ok());
        SX_REQUIRE(allocator.MappedPageCount() == 0);
        SX_REQUIRE(store.UsedPageCount() == baseline - 1);
        SX_REQUIRE(allocator.Release(other, kXMemPageBytes).ok());
        SX_REQUIRE(allocator.Release(base, kXMemPageBytes).ok());

        // Teardown with two views of one committed frame: the destructor drops
        // both fallback views, copies the shared page back once and returns the
        // frame once.
        {
            XMemVirtualAllocator torn_down(store, metrics);
            void* range = nullptr;
            SX_REQUIRE(torn_down.Reserve(nullptr, 2 * kXMemPageBytes, Page64K(), &range).ok());
            SX_REQUIRE(torn_down.Commit(range, kXMemPageBytes, Page64K()).ok());
            SX_REQUIRE(store.UsedPageCount() == baseline);
            const XMemPfn torn_pfn = SoleAllocatedPfn(store);
            SX_REQUIRE(torn_down.Map(static_cast<uint8_t*>(range) + kXMemPageBytes, {torn_pfn}).ok());
            SX_REQUIRE(torn_down.MappedPageCount() == 2);
        }
        SX_REQUIRE(store.UsedPageCount() == baseline - 1);
    }
    XMemVirtualAllocator::SetForceCopyFallbackForTest(false);
    SX_REQUIRE(store.UsedPageCount() == 1);
}

// Defect: Unmap dropped the address-to-PFN binding without returning the frame
// that Commit allocated, so repeated commit/unmap cycles drained the store.
void TestUnmapReturnsCommittedFrames() {
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* base = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64K), 2 * kXMemPageBytes, Page64K(), &base).ok());
    const size_t baseline = store.UsedPageCount();

    SX_REQUIRE(allocator.Commit(base, kXMemPageBytes, Page64K()).ok());
    SX_REQUIRE(store.UsedPageCount() == baseline + 1);
    SX_REQUIRE(allocator.Unmap(base, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 0);
    SX_REQUIRE(store.UsedPageCount() == baseline);

    // The frame goes back on Decommit as well.
    SX_REQUIRE(allocator.Commit(base, kXMemPageBytes, Page64K()).ok());
    SX_REQUIRE(allocator.Decommit(base, kXMemPageBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == baseline);

    // Repeated cycles do not consume the store.
    for (int i = 0; i < 128; ++i) {
        SX_REQUIRE(allocator.Commit(base, kXMemPageBytes, Page64K()).ok());
        SX_REQUIRE(allocator.Unmap(base, kXMemPageBytes).ok());
    }
    SX_REQUIRE(store.UsedPageCount() == baseline);
    SX_REQUIRE(store.FreePageCount() == 127);

    // Unmapping a range with no mapped page reports NotFound.
    const Status unmapped = allocator.Unmap(base, kXMemPageBytes);
    SX_REQUIRE(!unmapped.ok());
    SX_REQUIRE(unmapped.code == StatusCode::NotFound);
    SX_REQUIRE(allocator.Release(base, kXMemPageBytes).ok());
}

// Defect: Decommit had no bounds check against the reservation, so an oversized
// range reached into the neighbouring reservation. The two reservations are
// deliberately adjacent (the second one is hinted at first + 64 KiB), which is
// the layout ChooseFreeVa produces anyway.
void TestDecommitStaysInsideReservation() {
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* first = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64K), kXMemPageBytes, Page64K(), &first).ok());
    void* second = nullptr;
    const uintptr_t neighbour = reinterpret_cast<uintptr_t>(first) + kXMemPageBytes;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(neighbour), kXMemPageBytes, Page64K(), &second).ok());
    SX_REQUIRE(reinterpret_cast<uintptr_t>(second) == neighbour);
    SX_REQUIRE(allocator.Commit(first, kXMemPageBytes, Page64K()).ok());
    SX_REQUIRE(allocator.Commit(second, kXMemPageBytes, Page64K()).ok());

    const size_t used = store.UsedPageCount();
    SX_REQUIRE(allocator.MappedPageCount() == 2);

    const Status too_big = allocator.Decommit(first, 2 * kXMemPageBytes);
    SX_REQUIRE(!too_big.ok());
    SX_REQUIRE(too_big.code == StatusCode::InvalidArgument);
    SX_REQUIRE(allocator.MappedPageCount() == 2);
    SX_REQUIRE(store.UsedPageCount() == used);
    SX_REQUIRE(allocator.IsMapped(first));
    SX_REQUIRE(allocator.IsMapped(second));

    // The same range inside its own reservation is still accepted.
    SX_REQUIRE(allocator.Decommit(first, kXMemPageBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == used - 1);
    SX_REQUIRE(!allocator.IsMapped(first));
    SX_REQUIRE(allocator.IsMapped(second));

    SX_REQUIRE(allocator.Release(first, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.Decommit(second, kXMemPageBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(allocator.Release(second, kXMemPageBytes).ok());
}

// Defect: Unmap had the same missing bounds check as Decommit once had, so an
// oversized unmap unbound and freed the next reservation's pages while its owner
// still held the address. On the exact path it also unmapped the neighbour's
// section view, turning a live game address into an access violation.
void TestUnmapStaysInsideReservation() {
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* first = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64K), kXMemPageBytes, Page64K(), &first).ok());
    void* second = nullptr;
    const uintptr_t neighbour = reinterpret_cast<uintptr_t>(first) + kXMemPageBytes;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(neighbour), kXMemPageBytes, Page64K(), &second).ok());
    SX_REQUIRE(reinterpret_cast<uintptr_t>(second) == neighbour);
    SX_REQUIRE(allocator.Commit(first, kXMemPageBytes, Page64K()).ok());
    SX_REQUIRE(allocator.Commit(second, kXMemPageBytes, Page64K()).ok());

    const size_t used = store.UsedPageCount();
    SX_REQUIRE(used == 3);
    SX_REQUIRE(allocator.MappedPageCount() == 2);

    const Status too_big = allocator.Unmap(first, 4 * kXMemPageBytes);
    SX_REQUIRE(!too_big.ok());
    SX_REQUIRE(too_big.code == StatusCode::InvalidArgument);
    // Nothing changed: neither binding was dropped and neither frame was freed.
    SX_REQUIRE(allocator.MappedPageCount() == 2);
    SX_REQUIRE(store.UsedPageCount() == used);
    SX_REQUIRE(allocator.IsMapped(first));
    SX_REQUIRE(allocator.IsMapped(second));

    // The neighbour's frame is still allocated, so its committed page is still
    // backed: the address its owner holds keeps working.
    auto* neighbour_bytes = static_cast<uint8_t*>(second);
    neighbour_bytes[0] = 0x7A;
    neighbour_bytes[kXMemPageBytes - 1] = 0xA7;
    SX_REQUIRE(neighbour_bytes[0] == 0x7A);
    SX_REQUIRE(neighbour_bytes[kXMemPageBytes - 1] == 0xA7);

    // A range inside the reservation is still accepted.
    SX_REQUIRE(allocator.Unmap(first, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 1);
    SX_REQUIRE(store.UsedPageCount() == used - 1);
    SX_REQUIRE(allocator.IsMapped(second));

    SX_REQUIRE(allocator.Release(first, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.Unmap(second, kXMemPageBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(allocator.Release(second, kXMemPageBytes).ok());
}

// Defect: Release looked the address up as a reservation base, so releasing by
// an address inside the reservation returned NotFound even though the whole
// reservation is dropped anyway.
void TestReleaseByInteriorAddress() {
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* base = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64K), 4 * kXMemPageBytes, Page64K(), &base).ok());
    SX_REQUIRE(allocator.Commit(base, 4 * kXMemPageBytes, Page64K()).ok());
    SX_REQUIRE(store.UsedPageCount() == 5);
    SX_REQUIRE(allocator.MappedPageCount() == 4);

    // The address is one page into the reservation, not its base.
    void* interior = static_cast<uint8_t*>(base) + kXMemPageBytes;
    SX_REQUIRE(allocator.Release(interior, kXMemPageBytes).ok());
    // The whole reservation went: every page is unbound and every frame is back.
    SX_REQUIRE(allocator.MappedPageCount() == 0);
    SX_REQUIRE(store.UsedPageCount() == 1);
    // The reservation is gone as well, so the base is no longer reserved.
    SX_REQUIRE(!allocator.IsMapped(base));
    const Status committed = allocator.Commit(base, kXMemPageBytes, Page64K());
    SX_REQUIRE(!committed.ok());
    SX_REQUIRE(committed.code == StatusCode::NotFound);
}

// Defect: a failed Map left the pages it had already bound in place, so the
// address reported mapped pages for a call that failed.
//
// The rollback is reached here through Map, where a bind can be made to fail on
// demand (the second entry names a frame that is not allocated). Map and
// MapScatter roll their bound pages back through the same RollbackBinding that
// Commit uses, but their frames are caller-owned, so this call exercises the
// unbind half of the decision and frees nothing. The first entry is an alias of
// a frame another address already holds, so the rollback also has to drop only
// the alias it added. The frame-ownership half that Commit adds on top
// is where a frame could be handed back while an address still holds it, and it
// is covered separately by TestFramesToFree, which drives
// blackwall::detail::FramesToFree over every combination of bound and
// unbind-failed frames. The platform failures that half turns on cannot be forced
// from a test without a fault-injection hook, which the production code does not
// have and does not get.
void TestFailedMapRollsBackBindings() {
    XMemPhysicalPageStore store(4ull * kXMemClusterBytes);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* base = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64K), 2 * kXMemPageBytes, Page64K(), &base).ok());
    void* other = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64KSecond), kXMemPageBytes, Page64K(), &other).ok());

    std::vector<XMemPfn> frames;
    SX_REQUIRE(store.AllocatePages(2, frames).ok());
    const size_t used = store.UsedPageCount();

    // One frame at two addresses is legal now, so the bind is made to fail on
    // demand with a frame that is not allocated at all: the first entry binds
    // frames[0], itself an alias of the view at other, and the second entry is
    // refused.
    SX_REQUIRE(allocator.Map(other, {frames[0]}).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 1);

    const Status failed = allocator.Map(base, {frames[0], kXMemInvalidPfn});
    SX_REQUIRE(!failed.ok());
    SX_REQUIRE(failed.code == StatusCode::InvalidArgument);
    // The first page was bound before the failure and had to be rolled back.
    SX_REQUIRE(!allocator.IsMapped(base));
    SX_REQUIRE(allocator.MappedPageCount() == 1);
    SX_REQUIRE(allocator.IsMapped(other));
    // The rollback dropped the alias it added and left the frame's first view
    // with its own count, so the frame is no longer aliased.
    XMemMetricsSnapshot snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.aliased_frames == 0);
    SX_REQUIRE(snapshot.max_frame_aliases == 2);
    SX_REQUIRE(snapshot.alias_bindings_total == 1);
    // Nothing was freed: the frames are caller-owned, and the rollback did not
    // touch the store.
    SX_REQUIRE(store.UsedPageCount() == used);
    SX_REQUIRE(store.IsAllocated(frames[0]));
    SX_REQUIRE(store.IsAllocated(frames[1]));

    // The rolled-back frame is not wedged: it can be bound again, which is
    // exactly what a stale binding (or a frame returned to the store while still
    // bound) would prevent.
    SX_REQUIRE(allocator.Map(base, {frames[0], frames[1]}).ok());
    SX_REQUIRE(allocator.IsMapped(base));
    SX_REQUIRE(allocator.MappedPageCount() == 3);

    SX_REQUIRE(allocator.Decommit(base, 2 * kXMemPageBytes).ok());
    SX_REQUIRE(allocator.Decommit(other, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 0);
    SX_REQUIRE(store.FreePages(frames).ok());
    SX_REQUIRE(allocator.Release(base, 2 * kXMemPageBytes).ok());
    SX_REQUIRE(allocator.Release(other, kXMemPageBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
}

// The frame-ownership decision of a failed bind and of a teardown, driven
// directly with synthetic inputs.
//
// The combination that matters most - a bound frame whose unbind fails - cannot
// be produced through the platform from a test, and a fault-injection hook in the
// production code is not an option. So the decision is a pure function and it is
// checked against explicitly constructed expected lists:
//
//   a bound frame whose unbind succeeded is freed exactly once;
//   a bound frame whose unbind FAILED is not freed at all;
//   a frame that was never bound is freed exactly once;
//   a caller-owned frame is never freed here;
//   no frame is freed twice, and a PFN that appears twice is decided over the
//   whole batch, conservatively, so the store never rejects the batch.
void TestFramesToFree() {
    const auto outcome = [](XMemPfn pfn, bool owned, bool bound, bool unbound) {
        detail::XMemFrameOutcome o;
        o.pfn = pfn;
        o.owned = owned;
        o.bound = bound;
        o.unbound = unbound;
        return o;
    };
    const auto kept = [&outcome](XMemPfn pfn, bool owned, bool bound, bool unbound) {
        detail::XMemFrameOutcome o = outcome(pfn, owned, bound, unbound);
        o.keep_allocated = true;
        return o;
    };

    // Every single-frame combination, each written out by hand.
    SX_REQUIRE(detail::FramesToFree({outcome(11, true, false, false)}) == (std::vector<XMemPfn>{11}));
    SX_REQUIRE(detail::FramesToFree({outcome(11, true, true, true)}) == (std::vector<XMemPfn>{11}));
    SX_REQUIRE(detail::FramesToFree({outcome(11, true, true, false)}).empty());
    SX_REQUIRE(detail::FramesToFree({outcome(11, true, false, true)}) == (std::vector<XMemPfn>{11}));
    SX_REQUIRE(detail::FramesToFree({outcome(11, false, true, true)}).empty());
    SX_REQUIRE(detail::FramesToFree({outcome(11, false, false, false)}).empty());
    SX_REQUIRE(detail::FramesToFree({outcome(kXMemInvalidPfn, true, true, true)}).empty());
    SX_REQUIRE(detail::FramesToFree({}).empty());

    // The shape a failed multi-page Commit produces: the leading frames were
    // bound and rolled back, and the rest were never bound. Frames 11 and 14 come
    // back; 12 and 13 keep their frames allocated because their unbind failed.
    const std::vector<XMemPfn> commit_rollback = detail::FramesToFree({
        outcome(11, true, true, true),
        outcome(12, true, true, false),
        outcome(13, true, true, false),
        outcome(14, true, false, false),
    });
    SX_REQUIRE(commit_rollback == (std::vector<XMemPfn>{11, 14}));

    // The shape Release produces for allocator-owned frames: every frame is
    // bound, and one unbind failed. That frame must not go back to the store.
    const std::vector<XMemPfn> release_teardown = detail::FramesToFree({
        outcome(21, true, true, true),
        outcome(22, true, true, false),
        outcome(23, true, true, true),
    });
    SX_REQUIRE(release_teardown == (std::vector<XMemPfn>{21, 23}));

    // The shape Map produces: caller-owned frames are never freed here, whatever
    // the unbind did.
    SX_REQUIRE(detail::FramesToFree({outcome(31, false, true, true), outcome(32, false, true, false)}).empty());

    // A PFN that appears more than once in the input. The store rejects a whole
    // batch that repeats a frame, atomically, and the never-bound frames of the
    // batch would be lost with it, so the function decides it over the whole
    // list. Expected values below come from the stated rule, not from the
    // implementation.

    // Every occurrence may be freed: the PFN comes back once, in its first
    // position.
    SX_REQUIRE(detail::FramesToFree({outcome(51, true, false, false),
                                     outcome(51, true, true, true)}) == (std::vector<XMemPfn>{51}));
    SX_REQUIRE(detail::FramesToFree({outcome(52, true, true, true),
                                     outcome(53, true, false, false),
                                     outcome(52, true, false, false)}) == (std::vector<XMemPfn>{52, 53}));

    // One occurrence says "keep allocated": the conservative answer wins and the
    // PFN is not returned at all, not even from the occurrence that allowed it.
    SX_REQUIRE(detail::FramesToFree({outcome(54, true, true, true),
                                     outcome(54, true, true, false)}).empty());
    SX_REQUIRE(detail::FramesToFree({outcome(55, true, false, false),
                                     outcome(55, true, true, false),
                                     outcome(56, true, false, false)}) == (std::vector<XMemPfn>{56}));

    // A caller-owned occurrence is a "keep allocated" as well, so it vetoes the
    // PFN for the whole batch.
    SX_REQUIRE(detail::FramesToFree({outcome(57, true, true, true),
                                     outcome(57, false, true, false)}).empty());

    // Input order is kept for the returned entries.
    SX_REQUIRE(detail::FramesToFree({outcome(59, true, false, false),
                                     outcome(58, true, false, false),
                                     outcome(59, true, true, true),
                                     outcome(58, true, true, true)}) == (std::vector<XMemPfn>{59, 58}));

    // Issue #771: a frame another live view or a retained frame table entry
    // still holds stays allocated even when this view's unbind succeeded.
    SX_REQUIRE(detail::FramesToFree({kept(61, true, true, true)}).empty());
    SX_REQUIRE(detail::FramesToFree({kept(62, true, false, false)}).empty());
    // Two views of one owned frame dropped in the same batch and both unbound:
    // the frame comes back once, in its first position.
    SX_REQUIRE(detail::FramesToFree({outcome(63, true, true, true),
                                     outcome(64, true, true, true),
                                     outcome(63, true, true, true)}) == (std::vector<XMemPfn>{63, 64}));
    // One kept occurrence vetoes the PFN for the whole batch, so a frame one
    // remaining view still holds is never freed while that view lives.
    SX_REQUIRE(detail::FramesToFree({outcome(65, true, true, true),
                                     kept(65, true, true, true)}).empty());

    // Exhaustive over three allocator-owned frames, every combination of bound
    // and unbound, compared against a list built from the rule stated above.
    int cases = 0;
    for (int c0 = 0; c0 < 4; ++c0) {
        for (int c1 = 0; c1 < 4; ++c1) {
            for (int c2 = 0; c2 < 4; ++c2) {
                const int combo[3] = {c0, c1, c2};
                const XMemPfn pfns[3] = {41, 42, 43};
                std::vector<detail::XMemFrameOutcome> inputs;
                std::vector<XMemPfn> expected;
                for (int i = 0; i < 3; ++i) {
                    const bool bound = (combo[i] & 1) != 0;
                    const bool unbound = (combo[i] & 2) != 0;
                    inputs.push_back(outcome(pfns[i], true, bound, unbound));
                    if (!bound || unbound) {
                        expected.push_back(pfns[i]);
                    }
                }
                const std::vector<XMemPfn> actual = detail::FramesToFree(inputs);
                SX_REQUIRE(actual.size() == expected.size());
                for (size_t i = 0; i < expected.size(); ++i) {
                    SX_REQUIRE(actual[i] == expected[i]);
                }
                // Stated on its own as well: no frame appears twice in the batch,
                // because FreePages rejects a whole batch that repeats a frame.
                for (size_t i = 0; i < actual.size(); ++i) {
                    for (size_t j = i + 1; j < actual.size(); ++j) {
                        SX_REQUIRE(actual[i] != actual[j]);
                    }
                }
                ++cases;
            }
        }
    }
    SX_REQUIRE(cases == 64);
}

// Defect: a hint-less 2 MiB reservation was only 64 KiB aligned, so Commit with
// Page2MB refused the very address the allocator had just handed out.
void TestHintless2MBReservationIsCommittable() {
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    // A 64 KiB reservation first, so the next hint-less candidate is not 2 MiB
    // aligned by luck: the arena is already one page past its own base.
    void* small = nullptr;
    SX_REQUIRE(allocator.Reserve(nullptr, kXMemPageBytes, Page64K(), &small).ok());
    void* big = nullptr;
    SX_REQUIRE(allocator.Reserve(nullptr, static_cast<size_t>(kXMemClusterBytes), XMemPageSize::Page2MB, &big).ok());
    SX_REQUIRE(reinterpret_cast<uintptr_t>(big) % kXMemClusterBytes == 0);

    const Status committed = allocator.Commit(big, static_cast<size_t>(kXMemClusterBytes), XMemPageSize::Page2MB);
    SX_REQUIRE(committed.ok());
    SX_REQUIRE(allocator.MappedPageCount() == kXMemClusterPages);
    SX_REQUIRE(store.UsedPageCount() == 1 + kXMemClusterPages);
    static_cast<uint8_t*>(big)[0] = 0x4B;
    SX_REQUIRE(static_cast<uint8_t*>(big)[0] == 0x4B);

    SX_REQUIRE(allocator.Release(big, static_cast<size_t>(kXMemClusterBytes)).ok());
    SX_REQUIRE(allocator.Release(small, kXMemPageBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(allocator.MappedPageCount() == 0);
}

// Issue #937: a whole 2 MiB cluster maps as one 2 MiB view where the host
// supports it, and as 32 64 KiB fallback pages where it does not. The counters
// say which path ran, and the view counter drops when the cluster is dropped.
void TestTwoMiBClusterView() {
    XMemPhysicalPageStore store(4ull * kXMemClusterBytes);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);
    const bool supported = XMemVirtualAllocator::TwoMiBViewSupported();
    SX_REQUIRE(supported == XMemVirtualAllocator::ExactHostVaSupported());

    void* base = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint2MB), kXMemClusterBytes,
                                 XMemPageSize::Page2MB, &base)
                   .ok());
    SX_REQUIRE(reinterpret_cast<uintptr_t>(base) == kHint2MB);
    SX_REQUIRE(allocator.Commit(base, kXMemClusterBytes, XMemPageSize::Page2MB).ok());
    SX_REQUIRE(allocator.MappedPageCount() == kXMemClusterPages);

    // Identity holds across the whole cluster on both paths.
    auto* bytes = static_cast<uint8_t*>(base);
    bytes[0] = 0x5A;
    bytes[kXMemPageBytes * 17 + 3] = 0xC7;
    bytes[kXMemClusterBytes - 1] = 0xE1;
    SX_REQUIRE(bytes[0] == 0x5A);
    SX_REQUIRE(bytes[kXMemPageBytes * 17 + 3] == 0xC7);
    SX_REQUIRE(bytes[kXMemClusterBytes - 1] == 0xE1);

    XMemMetricsSnapshot snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.views_2mb == (supported ? 1u : 0u));
    SX_REQUIRE(snapshot.views_2mb_total == (supported ? 1u : 0u));
    SX_REQUIRE(snapshot.shared_backing_pages == (supported ? 0u : kXMemClusterPages));
    SX_REQUIRE(snapshot.shared_backing_pages_total == (supported ? 0u : kXMemClusterPages));

    SX_REQUIRE(allocator.Release(base, kXMemClusterBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 0);
    SX_REQUIRE(store.UsedPageCount() == 1);
    snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.views_2mb == 0);
    SX_REQUIRE(snapshot.views_2mb_total == (supported ? 1u : 0u));
    SX_REQUIRE(snapshot.shared_backing_pages == 0);

    if (supported) {
        // On a host that supports the 2 MiB view, the forced copy fallback
        // proves the 64 KiB fallback path is still there and takes no 2 MiB view.
        XMemVirtualAllocator::SetForceCopyFallbackForTest(true);
        void* fallback = nullptr;
        SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint2MB), kXMemClusterBytes,
                                     XMemPageSize::Page2MB, &fallback)
                       .ok());
        SX_REQUIRE(allocator.Commit(fallback, kXMemClusterBytes, XMemPageSize::Page2MB).ok());
        SX_REQUIRE(allocator.MappedPageCount() == kXMemClusterPages);
        snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
        SX_REQUIRE(snapshot.views_2mb == 0);
        SX_REQUIRE(snapshot.views_2mb_total == 1);
        SX_REQUIRE(snapshot.shared_backing_pages == kXMemClusterPages);
        static_cast<uint8_t*>(fallback)[0] = 0x4B;
        SX_REQUIRE(static_cast<uint8_t*>(fallback)[0] == 0x4B);
        SX_REQUIRE(allocator.Release(fallback, kXMemClusterBytes).ok());
        XMemVirtualAllocator::SetForceCopyFallbackForTest(false);
        SX_REQUIRE(allocator.MappedPageCount() == 0);
        SX_REQUIRE(store.UsedPageCount() == 1);

        // Dropping part of a 2 MiB cluster view splits the rest back into
        // 64 KiB views, so every remaining page stays mapped and valid.
        void* split = nullptr;
        SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint2MB), kXMemClusterBytes,
                                     XMemPageSize::Page2MB, &split)
                       .ok());
        SX_REQUIRE(allocator.Commit(split, kXMemClusterBytes, XMemPageSize::Page2MB).ok());
        static_cast<uint8_t*>(split)[kXMemPageBytes * 2] = 0x6D;
        static_cast<uint8_t*>(split)[kXMemClusterBytes - 1] = 0x7E;
        SX_REQUIRE(allocator.Unmap(static_cast<uint8_t*>(split) + kXMemPageBytes, kXMemPageBytes).ok());
        SX_REQUIRE(allocator.MappedPageCount() == kXMemClusterPages - 1);
        SX_REQUIRE(!allocator.IsMapped(static_cast<uint8_t*>(split) + kXMemPageBytes));
        SX_REQUIRE(static_cast<uint8_t*>(split)[kXMemPageBytes * 2] == 0x6D);
        SX_REQUIRE(static_cast<uint8_t*>(split)[kXMemClusterBytes - 1] == 0x7E);
        snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
        SX_REQUIRE(snapshot.views_2mb == 0);
        SX_REQUIRE(snapshot.views_2mb_total == 2);
        SX_REQUIRE(allocator.Release(split, kXMemClusterBytes).ok());
        SX_REQUIRE(allocator.MappedPageCount() == 0);
        SX_REQUIRE(store.UsedPageCount() == 1);
    }
}

// Issue #1013: a span committed at 2 MiB page size is one whole 2 MiB cluster
// view, and the section promotion reads the span one 64 KiB page at a time.
// DescribeSpan expands the cluster view into its 32 individual views and
// describes every page, so a 2 MiB commit is promotable instead of NotFound.
void TestTwoMiBClusterDescribeSpan() {
    if (!XMemVirtualAllocator::TwoMiBViewSupported()) {
        // The copy fallback binds 64 KiB pages rather than a cluster view, so
        // there is no cluster view to expand.
        return;
    }
    XMemPhysicalPageStore store(4ull * kXMemClusterBytes);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* base = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint2MB), kXMemClusterBytes,
                                 XMemPageSize::Page2MB, &base)
                   .ok());
    SX_REQUIRE(allocator.Commit(base, kXMemClusterBytes, XMemPageSize::Page2MB).ok());
    XMemMetricsSnapshot snapshot =
        metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.views_2mb == 1);

    std::vector<XMemVirtualAllocator::XMemSpanPage> pages;
    SX_REQUIRE(allocator
                   .DescribeSpan(reinterpret_cast<uintptr_t>(base), kXMemClusterBytes, pages)
                   .ok());
    SX_REQUIRE(pages.size() == kXMemClusterPages);
    for (size_t i = 0; i < pages.size(); ++i) {
        SX_REQUIRE(pages[i].va == reinterpret_cast<uintptr_t>(base) + i * kXMemPageBytes);
        SX_REQUIRE(pages[i].pfn != kXMemInvalidPfn);
        if (i > 0) {
            SX_REQUIRE(pages[i].pfn == pages[i - 1].pfn + 1);
        }
    }

    // Every page still maps the frame it describes, at the same address, and
    // the 2 MiB view is gone: the span is 32 individual 64 KiB views now.
    auto* bytes = static_cast<uint8_t*>(base);
    bytes[0] = 0x5A;
    bytes[kXMemPageBytes * 31 + 7] = 0xE1;
    SX_REQUIRE(bytes[0] == 0x5A);
    SX_REQUIRE(bytes[kXMemPageBytes * 31 + 7] == 0xE1);
    SX_REQUIRE(allocator.MappedPageCount() == kXMemClusterPages);
    snapshot = metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.views_2mb == 0);
    SX_REQUIRE(snapshot.views_2mb_total == 1);

    // The frame behind the last described page holds the byte written to it.
    std::vector<uint8_t> readback(kXMemPageBytes, 0);
    SX_REQUIRE(store.CopyPageFromStore(pages[31].pfn, readback.data(), readback.size()).ok());
    SX_REQUIRE(readback[7] == 0xE1);

    // The expanded cluster still unmaps by page and releases whole.
    SX_REQUIRE(allocator.Unmap(bytes + kXMemPageBytes, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == kXMemClusterPages - 1);
    SX_REQUIRE(allocator.Release(base, kXMemClusterBytes).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 0);
    SX_REQUIRE(store.UsedPageCount() == 1);
}

// Issue #1013: an allocator torn down with a demoted 2 MiB cluster releases all
// 32 split 64 KiB placeholders, not only the base one, so the whole 2 MiB range
// is free for the next reservation at the same hint.
void TestDestructorReleasesSplitClusterPlaceholders() {
    if (!XMemVirtualAllocator::TwoMiBViewSupported()) {
        return;
    }
    XMemPhysicalPageStore store(4ull * kXMemClusterBytes);
    XMemMetrics metrics;
    {
        XMemVirtualAllocator allocator(store, metrics);
        void* base = nullptr;
        SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint2MB), kXMemClusterBytes,
                                     XMemPageSize::Page2MB, &base)
                       .ok());
        SX_REQUIRE(allocator.Commit(base, kXMemClusterBytes, XMemPageSize::Page2MB).ok());
        // Unmapping one page splits the cluster into 32 64 KiB placeholders.
        SX_REQUIRE(allocator
                       .Unmap(static_cast<uint8_t*>(base) + kXMemPageBytes, kXMemPageBytes)
                       .ok());
    }
    // Every placeholder of the split cluster is gone, so a fresh allocator can
    // reserve the same 2 MiB at the same hint.
    XMemVirtualAllocator second(store, metrics);
    void* again = nullptr;
    SX_REQUIRE(second
                   .Reserve(reinterpret_cast<void*>(kHint2MB), kXMemClusterBytes,
                            XMemPageSize::Page2MB, &again)
                   .ok());
    SX_REQUIRE(again == reinterpret_cast<void*>(kHint2MB));
    SX_REQUIRE(second.Release(again, kXMemClusterBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
}

// Issue #1013: a small range registered inside a larger one answers its own
// frame for its own addresses, and an address past the small range still finds
// the enclosing range instead of stopping at the smaller range that ends first.
void TestNestedPageRegistryRanges() {
    XMemPageRegistry registry;
    const uint64_t outer_base = 0x20000000ull;
    const std::vector<XMemPfn> outer_frames = {11, 12, 13, 14};
    SX_REQUIRE(registry
                   .RegisterPages(outer_base, outer_frames.size() * kXMemPageBytes, outer_frames,
                                  kXMemPageBytes, kXMemPageRegistryKindHostPages, true)
                   .ok());
    const uint64_t inner_base = outer_base + kXMemPageBytes;
    const std::vector<XMemPfn> inner_frames = {99};
    SX_REQUIRE(registry
                   .RegisterPages(inner_base, kXMemPageBytes, inner_frames, kXMemPageBytes,
                                  kXMemPageRegistryKindHostPages, true)
                   .ok());

    // The inner range shadows the outer one for its own page only.
    SX_REQUIRE(registry.PageFrame(inner_base) == 99);
    SX_REQUIRE(registry.PageFrame(inner_base + 0x4321) == 99);
    // Past the inner range, the enclosing outer range answers.
    SX_REQUIRE(registry.PageFrame(outer_base) == 11);
    SX_REQUIRE(registry.PageFrame(outer_base + 2 * kXMemPageBytes) == 13);
    SX_REQUIRE(registry.PageFrame(outer_base + 3 * kXMemPageBytes + 0x40) == 14);
    // Past the outer range nothing answers.
    SX_REQUIRE(registry.PageFrame(outer_base + outer_frames.size() * kXMemPageBytes) ==
               kXMemInvalidPfn);
}

// The reservation and copy-fallback path has to work where it is the only
// mode, which is every non-Windows host: reserve without a hint, reserve at a
// hint, and round-trip page contents through the copy fallback.
void TestReservationModesAndCopyFallback() {
    XMemPhysicalPageStore store(4ull * kXMemClusterBytes);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* arena = nullptr;
    SX_REQUIRE(allocator.Reserve(nullptr, kXMemPageBytes, Page64K(), &arena).ok());
    SX_REQUIRE(arena != nullptr);
    SX_REQUIRE(reinterpret_cast<uintptr_t>(arena) % kXMemPageBytes == 0);

    void* hinted = nullptr;
    const void* hint = reinterpret_cast<void*>(kHint64KSecond);
    SX_REQUIRE(allocator.Reserve(static_cast<void*>(const_cast<void*>(hint)), kXMemPageBytes, Page64K(), &hinted)
                   .ok());
    SX_REQUIRE(hinted == hint);

    std::vector<XMemPfn> pages;
    SX_REQUIRE(store.AllocatePages(2, pages).ok());
    SX_REQUIRE(allocator.MapScatter({{hinted, pages[0]}, {arena, pages[1]}}).ok());

    // Identity holds on both paths: the game address is the host address.
    auto* hinted_bytes = static_cast<uint8_t*>(hinted);
    auto* arena_bytes = static_cast<uint8_t*>(arena);
    FillPattern(hinted_bytes, 4096, 0x21);
    FillPattern(arena_bytes, 4096, 0x81);
    SX_REQUIRE(hinted_bytes[0] == 0x21);
    SX_REQUIRE(hinted_bytes[255] == static_cast<uint8_t>(0x21 + 255));
    SX_REQUIRE(arena_bytes[0] == 0x81);

    // Unmap copies the pages back into the store on the fallback path.
    SX_REQUIRE(allocator.Unmap(hinted, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.Unmap(arena, kXMemPageBytes).ok());
    uint8_t probe[8] = {};
    SX_REQUIRE(store.CopyPageFromStore(pages[0], probe, sizeof(probe)).ok());
    SX_REQUIRE(probe[0] == 0x21);
    SX_REQUIRE(probe[7] == static_cast<uint8_t>(0x21 + 7));
    SX_REQUIRE(store.CopyPageFromStore(pages[1], probe, sizeof(probe)).ok());
    SX_REQUIRE(probe[0] == 0x81);

    // Remapping returns the same contents through the identity address.
    SX_REQUIRE(allocator.Map(hinted, {pages[0]}).ok());
    SX_REQUIRE(hinted_bytes[0] == 0x21);
    SX_REQUIRE(hinted_bytes[255] == static_cast<uint8_t>(0x21 + 255));
    SX_REQUIRE(allocator.Unmap(hinted, kXMemPageBytes).ok());

    SX_REQUIRE(store.FreePages(pages).ok());
    SX_REQUIRE(allocator.Release(hinted, kXMemPageBytes).ok());
    SX_REQUIRE(allocator.Release(arena, kXMemPageBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
}

// The destructor tears the page views and their reservations down before it
// returns the owned frames to the store, so the store never holds a frame whose
// view is still mapped. What a test can observe of that is the frame count: every
// allocator-owned frame is back in the store once the allocator is gone, in one
// batch the store accepted, and a caller-owned frame is still the caller's. A
// batch that repeated a frame would have been rejected as a whole, which is why
// the count is checked and not only the calls.
void TestDestructorReturnsOwnedFrames() {
    XMemPhysicalPageStore store;
    XMemMetrics metrics;
    const size_t baseline = store.UsedPageCount();

    std::vector<XMemPfn> caller_frames;
    SX_REQUIRE(store.AllocatePages(1, caller_frames).ok());

    {
        XMemVirtualAllocator allocator(store, metrics);
        void* committed = nullptr;
        SX_REQUIRE(allocator.Reserve(nullptr, 2 * kXMemPageBytes, XMemPageSize::Page64KB, &committed).ok());
        SX_REQUIRE(allocator.Commit(committed, 2 * kXMemPageBytes, XMemPageSize::Page64KB).ok());
        void* mapped = nullptr;
        SX_REQUIRE(allocator.Reserve(nullptr, kXMemPageBytes, XMemPageSize::Page64KB, &mapped).ok());
        SX_REQUIRE(allocator.Map(mapped, caller_frames).ok());
        SX_REQUIRE(store.UsedPageCount() == baseline + 3);
    }

    // The two frames Commit allocated are back in the store, exactly once each.
    SX_REQUIRE(store.UsedPageCount() == baseline + 1);
    // The frame Map bound is still the caller's to free.
    SX_REQUIRE(store.IsAllocated(caller_frames[0]));
    SX_REQUIRE(store.FreePages(caller_frames).ok());
    SX_REQUIRE(store.UsedPageCount() == baseline);
}

// Issue #637: a fallback page still bound at allocator teardown is copied back
// to the store before its private view is dropped. The test also covers the
// other two teardown rules: a page already unbound is not copied a second time,
// and the copy count is observable through the copied-byte metric.
void TestDestructorCopiesFallbackPagesToStore() {
    XMemPhysicalPageStore store(4ull * kXMemClusterBytes);
    XMemMetrics metrics;
    std::vector<XMemPfn> pages;
    SX_REQUIRE(store.AllocatePages(2, pages).ok());

    const uint8_t first_seed = 0x37;
    const uint8_t second_seed = 0x91;
    uint64_t before_teardown = 0;
    XMemVirtualAllocator::SetForceCopyFallbackForTest(true);
    {
        XMemVirtualAllocator allocator(store, metrics);
        void* base = nullptr;
        SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64K), 2 * kXMemPageBytes,
                                     Page64K(), &base)
                       .ok());
        SX_REQUIRE(allocator.Map(base, pages).ok());
        // Both fallback binds copied one page in from the store.
        SX_REQUIRE(metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount()).bytes_copied_total ==
                   2 * kXMemPageBytes);

        auto* first = static_cast<uint8_t*>(base);
        auto* second = first + kXMemPageBytes;
        FillPattern(first, kXMemPageBytes, first_seed);
        FillPattern(second, kXMemPageBytes, second_seed);

        // Unbinding the second page copies it back once and removes its binding,
        // so teardown must not copy it again.
        SX_REQUIRE(allocator.Unmap(second, kXMemPageBytes).ok());
        before_teardown =
            metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount()).bytes_copied_total;
        SX_REQUIRE(before_teardown == 3 * kXMemPageBytes);
        SX_REQUIRE(allocator.MappedPageCount() == 1);
    }
    XMemVirtualAllocator::SetForceCopyFallbackForTest(false);

    // Exactly the one still-bound fallback page was copied back at teardown,
    // and no teardown copy failed on this path.
    const XMemMetricsSnapshot after = metrics.Snapshot(0, store.UsedPageCount());
    SX_REQUIRE(after.bytes_copied_total - before_teardown == kXMemPageBytes);
    SX_REQUIRE(after.bytes_copied_total == 4 * kXMemPageBytes);
    SX_REQUIRE(after.failed_copies_total == 0);

    std::vector<uint8_t> readback(kXMemPageBytes);
    SX_REQUIRE(store.CopyPageFromStore(pages[0], readback.data(), readback.size()).ok());
    for (size_t i = 0; i < readback.size(); ++i) {
        SX_REQUIRE(readback[i] == static_cast<uint8_t>(first_seed + i));
    }
    SX_REQUIRE(store.CopyPageFromStore(pages[1], readback.data(), readback.size()).ok());
    for (size_t i = 0; i < readback.size(); ++i) {
        SX_REQUIRE(readback[i] == static_cast<uint8_t>(second_seed + i));
    }

    // Map bound caller-owned frames, so they remain the caller's to free.
    SX_REQUIRE(store.IsAllocated(pages[0]));
    SX_REQUIRE(store.IsAllocated(pages[1]));
    SX_REQUIRE(store.FreePages(pages).ok());
}

// Issue #637: a teardown copy the store refuses is recorded as a failed copy
// in XMemMetrics, the copied-byte total does not move, and the teardown still
// drops the view and finishes. The store test hook makes the refusal happen
// on any host, so the path is exercised on Windows and Linux alike.
void TestDestructorRecordsRefusedCopyFailure() {
    XMemPhysicalPageStore store(4ull * kXMemClusterBytes);
    XMemMetrics metrics;
    std::vector<XMemPfn> pages;
    SX_REQUIRE(store.AllocatePages(1, pages).ok());

    const uint8_t seed = 0x6D;
    uint64_t before_teardown = 0;
    XMemVirtualAllocator::SetForceCopyFallbackForTest(true);
    {
        XMemVirtualAllocator allocator(store, metrics);
        void* base = nullptr;
        SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHint64K), kXMemPageBytes,
                                     Page64K(), &base)
                       .ok());
        SX_REQUIRE(allocator.Map(base, pages).ok());
        before_teardown =
            metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount()).bytes_copied_total;
        SX_REQUIRE(before_teardown == kXMemPageBytes);
        FillPattern(static_cast<uint8_t*>(base), kXMemPageBytes, seed);

        // The store refuses every copy into it from here, so the teardown
        // copy of the still-bound fallback page returns an error.
        store.SetRefuseCopiesToStoreForTest(true);
    }
    store.SetRefuseCopiesToStoreForTest(false);
    XMemVirtualAllocator::SetForceCopyFallbackForTest(false);

    const XMemMetricsSnapshot after = metrics.Snapshot(0, store.UsedPageCount());
    SX_REQUIRE(after.failed_copies_total == 1);
    SX_REQUIRE(after.bytes_copied_total == before_teardown);

    // The refused copy wrote nothing, so the store page still holds its zeros
    // and the caller-owned frame is still the caller's to free.
    std::vector<uint8_t> readback(kXMemPageBytes);
    SX_REQUIRE(store.CopyPageFromStore(pages[0], readback.data(), readback.size()).ok());
    for (size_t i = 0; i < readback.size(); ++i) {
        SX_REQUIRE(readback[i] == 0);
    }
    SX_REQUIRE(store.IsAllocated(pages[0]));
    SX_REQUIRE(store.FreePages(pages).ok());
}

// The exact-host-VA path is unchanged: the view is the store's own section, so
// writes already reach the store and teardown records no copy.
void TestDestructorLeavesExactHostVaPathUnchanged() {
    XMemVirtualAllocator::SetForceCopyFallbackForTest(false);
    if (!XMemVirtualAllocator::ExactHostVaSupported()) {
        return;
    }

    XMemPhysicalPageStore store(4ull * kXMemClusterBytes);
    XMemMetrics metrics;
    std::vector<XMemPfn> pages;
    SX_REQUIRE(store.AllocatePages(1, pages).ok());

    const uint8_t seed = 0x5C;
    {
        XMemVirtualAllocator allocator(store, metrics);
        void* base = nullptr;
        SX_REQUIRE(allocator.Reserve(nullptr, kXMemPageBytes, Page64K(), &base).ok());
        SX_REQUIRE(allocator.Map(base, pages).ok());
        FillPattern(static_cast<uint8_t*>(base), kXMemPageBytes, seed);
        SX_REQUIRE(metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount()).bytes_copied_total == 0);
    }

    // No copy at bind and no copy at teardown on the exact path.
    SX_REQUIRE(metrics.Snapshot(0, store.UsedPageCount()).bytes_copied_total == 0);
    std::vector<uint8_t> readback(kXMemPageBytes);
    SX_REQUIRE(store.CopyPageFromStore(pages[0], readback.data(), readback.size()).ok());
    for (size_t i = 0; i < readback.size(); ++i) {
        SX_REQUIRE(readback[i] == static_cast<uint8_t>(seed + i));
    }
    SX_REQUIRE(store.FreePages(pages).ok());
}

void TestMetricsFrames() {
    XMemMetrics metrics;
    metrics.Record(XMemPageOp::Map, 1000);
    metrics.Record(XMemPageOp::Map, 3000);
    metrics.RecordCopiedBytes(4096);
    metrics.RecordFailedCopy();
    metrics.BeginFrame();
    metrics.EndFrame();
    metrics.RecordCopiedBytes(8192);
    metrics.Record(XMemPageOp::Unmap, 2000);
    metrics.EndFrame();

    const XMemMetricsSnapshot snapshot = metrics.Snapshot(1, 1);
    SX_REQUIRE(snapshot.page_ops == 3);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Map)].count == 2);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Map)].total_ns == 4000);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Map)].max_ns == 3000);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Map)].AverageNs() == 2000);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Unmap)].count == 1);
    SX_REQUIRE(snapshot.page_op_total_ns == 6000);
    SX_REQUIRE(snapshot.page_op_max_ns == 3000);
    SX_REQUIRE(snapshot.bytes_copied_total == 12288);
    SX_REQUIRE(snapshot.failed_copies_total == 1);
    SX_REQUIRE(snapshot.bytes_copied_frame == 8192);
    SX_REQUIRE(snapshot.frames == 2);

    metrics.BeginFrame();
    const XMemMetricsSnapshot rolled = metrics.Snapshot(1, 1);
    SX_REQUIRE(rolled.bytes_copied_frame == 0);
    SX_REQUIRE(rolled.bytes_copied_total == 12288);

    // Frame alias counters: three views over one frame, then dropped back to
    // one and to none. Two binds added an alias, the peak was three views.
    metrics.RecordFrameAlias(1);
    metrics.RecordFrameAlias(2);
    metrics.RecordFrameAlias(3);
    const XMemMetricsSnapshot aliased = metrics.Snapshot(3, 1);
    SX_REQUIRE(aliased.aliased_frames == 1);
    SX_REQUIRE(aliased.max_frame_aliases == 3);
    SX_REQUIRE(aliased.alias_bindings_total == 2);
    metrics.RecordFrameAliasReleased(2);
    SX_REQUIRE(metrics.Snapshot(3, 1).aliased_frames == 1);
    metrics.RecordFrameAliasReleased(1);
    SX_REQUIRE(metrics.Snapshot(3, 1).aliased_frames == 0);
    metrics.RecordFrameAliasReleased(0);
    SX_REQUIRE(metrics.Snapshot(3, 1).aliased_frames == 0);

    metrics.Reset();
    const XMemMetricsSnapshot cleared = metrics.Snapshot(0, 0);
    SX_REQUIRE(cleared.page_ops == 0);
    SX_REQUIRE(cleared.bytes_copied_total == 0);
    SX_REQUIRE(cleared.failed_copies_total == 0);
    SX_REQUIRE(cleared.aliased_frames == 0);
    SX_REQUIRE(cleared.max_frame_aliases == 0);
    SX_REQUIRE(cleared.alias_bindings_total == 0);
}

void TestHeapPlanSelection() {
    // UMA is the only signal that makes an adapter integrated, and it comes
    // from the D3D12 architecture query.
    XMemAdapterMemoryInfo integrated{};
    integrated.description = "synthetic iGPU";
    integrated.dedicated_video_memory = 128ull * 1024ull * 1024ull;
    integrated.shared_system_memory = 8ull * 1024ull * 1024ull * 1024ull;
    integrated.uma = true;
    XMemHeapPlan plan = SelectXMemHeapPlan(integrated);
    SX_REQUIRE(plan.adapter_class == XMemAdapterClass::Integrated);
    SX_REQUIRE(plan.kind == XMemHeapKind::CustomUma);
    SX_REQUIRE(plan.gpu_can_read_identity_pages);
    SX_REQUIRE(!plan.needs_staging_copy);
    SX_REQUIRE(std::string(plan.name) == "uma-identity");

    XMemAdapterMemoryInfo discrete{};
    discrete.description = "synthetic dGPU";
    discrete.dedicated_video_memory = 8ull * 1024ull * 1024ull * 1024ull;
    discrete.shared_system_memory = 16ull * 1024ull * 1024ull * 1024ull;
    plan = SelectXMemHeapPlan(discrete);
    SX_REQUIRE(plan.adapter_class == XMemAdapterClass::Discrete);
    SX_REQUIRE(plan.kind == XMemHeapKind::Default);
    SX_REQUIRE(!plan.gpu_can_read_identity_pages);
    SX_REQUIRE(plan.needs_staging_copy);
    SX_REQUIRE(std::string(plan.name) == "discrete-staged");

    // A discrete card on a big-RAM host: system memory is eight times the
    // VRAM here, and that ratio must not turn the card into an integrated one.
    XMemAdapterMemoryInfo discrete_big_ram{};
    discrete_big_ram.description = "synthetic dGPU on a 64 GiB host";
    discrete_big_ram.dedicated_video_memory = 8ull * 1024ull * 1024ull * 1024ull;
    discrete_big_ram.shared_system_memory = 64ull * 1024ull * 1024ull * 1024ull;
    plan = SelectXMemHeapPlan(discrete_big_ram);
    SX_REQUIRE(plan.adapter_class == XMemAdapterClass::Discrete);
    SX_REQUIRE(plan.kind == XMemHeapKind::Default);
    SX_REQUIRE(!plan.gpu_can_read_identity_pages);
    SX_REQUIRE(plan.needs_staging_copy);

    // A small-VRAM card is discrete as well: little video memory is not UMA.
    XMemAdapterMemoryInfo discrete_small_vram{};
    discrete_small_vram.description = "synthetic small-VRAM dGPU";
    discrete_small_vram.dedicated_video_memory = 256ull * 1024ull * 1024ull;
    discrete_small_vram.shared_system_memory = 32ull * 1024ull * 1024ull * 1024ull;
    plan = SelectXMemHeapPlan(discrete_small_vram);
    SX_REQUIRE(plan.adapter_class == XMemAdapterClass::Discrete);
    SX_REQUIRE(!plan.gpu_can_read_identity_pages);

    XMemAdapterMemoryInfo software{};
    software.software = true;
    plan = SelectXMemHeapPlan(software);
    SX_REQUIRE(plan.adapter_class == XMemAdapterClass::Software);
    SX_REQUIRE(plan.kind == XMemHeapKind::Default);
    SX_REQUIRE(plan.needs_staging_copy);
    SX_REQUIRE(!plan.gpu_can_read_identity_pages);

    // Nothing observed at all: the class is unknown, and the plan is the
    // conservative staged one rather than an optimistic UMA guess.
    XMemAdapterMemoryInfo unknown{};
    unknown.description = "synthetic unclassified adapter";
    SX_REQUIRE(ClassifyXMemAdapter(unknown) == XMemAdapterClass::Unknown);
    plan = SelectXMemHeapPlan(unknown);
    SX_REQUIRE(plan.adapter_class == XMemAdapterClass::Unknown);
    SX_REQUIRE(plan.kind == XMemHeapKind::Default);
    SX_REQUIRE(plan.needs_staging_copy);
    SX_REQUIRE(!plan.gpu_can_read_identity_pages);
    SX_REQUIRE(std::string(plan.name) == "unknown-staged");
}

// ---------------------------------------------------------------------------
// ADR 0004 - the per-range rung policy
// ---------------------------------------------------------------------------

XMemAdapterMemoryInfo DiscreteAdapterInfo() {
    XMemAdapterMemoryInfo info{};
    info.description = "synthetic discrete card";
    info.dedicated_video_memory = 8ull * 1024ull * 1024ull * 1024ull;
    info.has_device13 = true;
    return info;
}

XMemAdapterMemoryInfo IntegratedAdapterInfo() {
    XMemAdapterMemoryInfo info{};
    info.description = "synthetic integrated adapter";
    info.dedicated_video_memory = 128ull * 1024ull * 1024ull;
    info.shared_system_memory = 8ull * 1024ull * 1024ull * 1024ull;
    info.uma = true;
    info.has_device13 = true;
    return info;
}

// A range that satisfies every clause of CanOpenExistingHeap: one whole
// allocation, committed, one protection, cross-adapter, not written by the GPU.
XMemRangeDescriptor OpenableRange(uint64_t base, uint64_t size, XMemRangeClass range_class) {
    XMemRangeDescriptor range{};
    range.base = base;
    range.size = size;
    range.allocation_base = base;
    range.allocation_size = size;
    range.range_class = range_class;
    range.shape = XMemRangeShape::Buffer;
    range.committed = true;
    range.one_protection = true;
    range.cross_adapter_flag = true;
    return range;
}

bool HasReason(const std::string& reason, const char* needle) {
    return reason.find(needle) != std::string::npos;
}

void TestRungTableOnDiscreteAdapter() {
    const XMemAdapterMemoryInfo adapter = DiscreteAdapterInfo();
    XMemRangeDescriptor range{};
    std::string reason;

    // R1, GPU read once: rung 3 when the predicate holds, rung 2 otherwise.
    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R1GpuReadOnce);
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::OpenedHeap);
    SX_REQUIRE(HasReason(reason, "rung3"));
    range.cross_adapter_flag = false;  // P6 fails
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::StagingCopy);
    SX_REQUIRE(HasReason(reason, "P6-cross-adapter-flag"));

    // R2, CPU and GPU both touch: rung 3 when the predicate holds, and the
    // staging copy when it does not. P7 as amended reads only the binding, so a
    // real R2 range keeps its gpu_writes and still opens on rung 3.
    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
    range.gpu_writes = true;
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::OpenedHeap);
    SX_REQUIRE(HasReason(reason, "rung3"));
    range.cross_adapter_flag = false;  // P6 fails, so rung 2 serves it
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::StagingCopy);
    SX_REQUIRE(HasReason(reason, "r2-fallback-copy"));
    SX_REQUIRE(HasReason(reason, "P6-cross-adapter-flag"));
    // A bound RTV, DSV or UAV is still P7, and R2 falls back to the copy, never
    // to a refusal.
    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
    range.gpu_writes = true;
    range.gpu_write_target = true;
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::StagingCopy);
    SX_REQUIRE(HasReason(reason, "r2-fallback-copy"));
    SX_REQUIRE(HasReason(reason, "P7-not-a-gpu-write-target"));

    // R3, texture: rung 2 until the M1 arm measures the ROW_MAJOR sample, then 3.
    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R3Texture);
    range.shape = XMemRangeShape::Texture;
    range.texture_row_major = true;
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::StagingCopy);
    SX_REQUIRE(HasReason(reason, "awaits-m1-arm"));
    SX_REQUIRE(CanOpenExistingHeap(range, adapter, reason));
    XMemRungPolicyOptions promoted{};
    promoted.promote_row_major_texture_to_opened_heap = true;
    SX_REQUIRE(SelectXMemRung(range, adapter, promoted, reason) == XMemRung::OpenedHeap);
    range.texture_row_major = false;  // P5 fails
    SX_REQUIRE(SelectXMemRung(range, adapter, promoted, reason) == XMemRung::StagingCopy);
    SX_REQUIRE(HasReason(reason, "P5-shape"));

    // R4, render target and depth: always the default heap with the copy.
    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R4RenderTarget);
    range.gpu_write_target = true;
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::StagingCopy);
    SX_REQUIRE(HasReason(reason, "write-target-needs-vram"));

    // R5, protection or commit changes: per frame is a copy, a run inside the
    // budget can open, and over the budget is a copy again.
    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R5ProtectionChurn);
    range.protection_changes_last_frame = 1;
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::StagingCopy);
    SX_REQUIRE(HasReason(reason, "protection-change-per-frame"));
    range.protection_changes_last_frame = 0;
    range.run_seconds = 10;
    range.protection_changes_total = 5;
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::OpenedHeap);
    range.protection_changes_total = 11;  // one change per second of runtime
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::StagingCopy);
    SX_REQUIRE(HasReason(reason, "over-protection-budget"));

    // R6, everything else: refused, and the refusal names the failed clause.
    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R6Other);
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::Refused);
    SX_REQUIRE(HasReason(reason, "r6-unclassified"));

    // Rung 1 exists only on an integrated adapter, never on this one.
    const XMemRangeClass classes[] = {
        XMemRangeClass::R1GpuReadOnce, XMemRangeClass::R2CpuAndGpu, XMemRangeClass::R3Texture,
        XMemRangeClass::R4RenderTarget, XMemRangeClass::R5ProtectionChurn, XMemRangeClass::R6Other,
    };
    for (XMemRangeClass range_class : classes) {
        XMemRangeDescriptor each = OpenableRange(0x0000016000000000ull, kXMemClusterBytes, range_class);
        SX_REQUIRE(SelectXMemRung(each, adapter, reason) != XMemRung::CustomUmaHeap);
    }
}

void TestRungTableOnIntegratedAdapter() {
    const XMemAdapterMemoryInfo adapter = IntegratedAdapterInfo();
    std::string reason;

    // Rung 3 is served by rung 1 on a UMA adapter: the identity pages are
    // already GPU-visible and the custom heap costs nothing to open.
    XMemRangeDescriptor range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes,
                                              XMemRangeClass::R1GpuReadOnce);
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::CustomUmaHeap);
    SX_REQUIRE(HasReason(reason, "rung1"));

    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::CustomUmaHeap);
    // A GPU-written R2 range opens on rung 1 here as well, and a range the
    // adapter cannot open takes the copy rather than a refusal.
    range.gpu_writes = true;  // P7 as amended does not refuse this
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::CustomUmaHeap);
    range.cross_adapter_flag = false;  // P6 fails
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::StagingCopy);
    SX_REQUIRE(HasReason(reason, "r2-fallback-copy"));

    // The rows whose table rung is 2 keep rung 2 here.
    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R4RenderTarget);
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::StagingCopy);
    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R3Texture);
    range.shape = XMemRangeShape::Texture;
    range.texture_row_major = true;
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::StagingCopy);

    // R5 inside the budget is copy-free on rung 1.
    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R5ProtectionChurn);
    range.run_seconds = 4;
    range.protection_changes_total = 2;
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::CustomUmaHeap);

    // R6 is refused whatever the adapter is.
    range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R6Other);
    SX_REQUIRE(SelectXMemRung(range, adapter, reason) == XMemRung::Refused);

    // And no range on this adapter takes rung 3: rung 1 replaces it.
    const XMemRangeClass classes[] = {
        XMemRangeClass::R1GpuReadOnce, XMemRangeClass::R2CpuAndGpu, XMemRangeClass::R3Texture,
        XMemRangeClass::R4RenderTarget, XMemRangeClass::R5ProtectionChurn, XMemRangeClass::R6Other,
    };
    for (XMemRangeClass range_class : classes) {
        XMemRangeDescriptor each = OpenableRange(0x0000016000000000ull, kXMemClusterBytes, range_class);
        SX_REQUIRE(SelectXMemRung(each, adapter, reason) != XMemRung::OpenedHeap);
    }
}

void TestPredicateClauses() {
    const XMemAdapterMemoryInfo adapter = DiscreteAdapterInfo();
    const XMemRangeDescriptor openable =
        OpenableRange(0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R1GpuReadOnce);
    std::string clause;
    SX_REQUIRE(CanOpenExistingHeap(openable, adapter, clause));
    SX_REQUIRE(clause.empty());

    // P1: a subrange without ID3D12Device13 has no entry point at all.
    XMemAdapterMemoryInfo no_device13 = adapter;
    no_device13.has_device13 = false;
    XMemRangeDescriptor subrange = openable;
    subrange.base += kXMemClusterBytes;
    subrange.size = kXMemPageBytes;
    SX_REQUIRE(!CanOpenExistingHeap(subrange, no_device13, clause));
    SX_REQUIRE(clause == "P1-interface");
    // A whole allocation does not need the interface.
    SX_REQUIRE(CanOpenExistingHeap(openable, no_device13, clause));

    // P2: alignment and ownership. A 64 KiB aligned subrange inside one
    // allocation is P2's second shape when the interface exists.
    XMemRangeDescriptor unaligned = openable;
    unaligned.base += 1;
    SX_REQUIRE(!CanOpenExistingHeap(unaligned, adapter, clause));
    SX_REQUIRE(clause == "P2-own-allocation");
    subrange.base = openable.allocation_base + 2ull * 1024ull * 1024ull;
    subrange.size = 4ull * 1024ull * 1024ull;
    subrange.allocation_size = 16ull * 1024ull * 1024ull;
    SX_REQUIRE(CanOpenExistingHeap(subrange, adapter, clause));
    subrange.base = openable.allocation_base + subrange.allocation_size;  // past the end
    SX_REQUIRE(!CanOpenExistingHeap(subrange, adapter, clause));
    SX_REQUIRE(clause == "P2-own-allocation");

    // P3 to P8, one at a time.
    XMemRangeDescriptor broken = openable;
    broken.committed = false;
    SX_REQUIRE(!CanOpenExistingHeap(broken, adapter, clause));
    SX_REQUIRE(clause == "P3-committed");

    broken = openable;
    broken.one_protection = false;
    SX_REQUIRE(!CanOpenExistingHeap(broken, adapter, clause));
    SX_REQUIRE(clause == "P4-one-protection");
    broken = openable;
    broken.protection_changes_last_frame = 1;
    SX_REQUIRE(!CanOpenExistingHeap(broken, adapter, clause));
    SX_REQUIRE(clause == "P4-one-protection");

    broken = openable;
    broken.shape = XMemRangeShape::Texture;
    broken.texture_row_major = false;
    SX_REQUIRE(!CanOpenExistingHeap(broken, adapter, clause));
    SX_REQUIRE(clause == "P5-shape");
    broken.texture_row_major = true;
    SX_REQUIRE(CanOpenExistingHeap(broken, adapter, clause));

    broken = openable;
    broken.cross_adapter_flag = false;
    SX_REQUIRE(!CanOpenExistingHeap(broken, adapter, clause));
    SX_REQUIRE(clause == "P6-cross-adapter-flag");

    broken = openable;
    broken.gpu_write_target = true;
    SX_REQUIRE(!CanOpenExistingHeap(broken, adapter, clause));
    SX_REQUIRE(clause == "P7-not-a-gpu-write-target");
    // P7 as amended reads the binding and not `gpu_writes`: an R2 range that
    // reports the GPU writing it is not refused by the predicate any more.
    broken = openable;
    broken.gpu_writes = true;
    SX_REQUIRE(CanOpenExistingHeap(broken, adapter, clause));
    SX_REQUIRE(clause.empty());
    broken.gpu_write_target = true;
    SX_REQUIRE(!CanOpenExistingHeap(broken, adapter, clause));
    SX_REQUIRE(clause == "P7-not-a-gpu-write-target");

    broken = openable;
    broken.size = 5ull * 1024ull * 1024ull * 1024ull;
    broken.allocation_size = broken.size;
    SX_REQUIRE(!CanOpenExistingHeap(broken, adapter, clause));
    SX_REQUIRE(clause == "P8-ceiling");
    XMemRungPolicyOptions raised{};
    raised.existing_heap_ceiling_bytes = 6ull * 1024ull * 1024ull * 1024ull;
    SX_REQUIRE(CanOpenExistingHeap(broken, adapter, raised, clause));
}

void TestRefusalIsVisible() {
    XMemMetrics metrics;
    XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
    std::vector<std::string> lines;
    policy.SetLogSink([&lines](const std::string& line) { lines.push_back(line); });

    const XMemRangeDescriptor refused =
        OpenableRange(0x0000017000000000ull, kXMemClusterBytes, XMemRangeClass::R6Other);
    XMemRangeServed served = policy.Apply(refused);
    SX_REQUIRE(served.rung == XMemRung::Refused);
    SX_REQUIRE(!served.gpu_can_read_identity_pages);
    SX_REQUIRE(served.bytes_copied == 0);
    SX_REQUIRE(served.reason.find("r6") != std::string::npos);

    // The same range again: counted, not logged again.
    policy.Apply(refused);
    SX_REQUIRE(lines.size() == 1);
    SX_REQUIRE(lines[0].find("range refused") != std::string::npos);
    SX_REQUIRE(lines[0].find("R6-other") != std::string::npos);
    SX_REQUIRE(lines[0].find("base=0x0000017000000000") != std::string::npos);

    // A different range of the same class is a different line.
    XMemRangeDescriptor second = refused;
    second.base += kXMemClusterBytes;
    second.allocation_base = second.base;
    policy.Apply(second);
    SX_REQUIRE(lines.size() == 2);

    const XMemMetricsSnapshot snapshot = metrics.Snapshot(0, 0);
    SX_REQUIRE(snapshot.ranges_by_rung[3][static_cast<size_t>(XMemRangeClass::R6Other)] == 3);
    SX_REQUIRE(snapshot.refused_ranges == 3);
    SX_REQUIRE(snapshot.refused_distinct_ranges == 2);

    // The log is bounded: past the cap the refusal is counted and one summary
    // line says the log stopped printing them.
    XMemMetrics capped_metrics;
    XMemRangePolicy capped(capped_metrics, DiscreteAdapterInfo());
    std::vector<std::string> capped_lines;
    capped.SetLogSink([&capped_lines](const std::string& line) { capped_lines.push_back(line); });
    for (int i = 0; i < 100; ++i) {
        XMemRangeDescriptor each = refused;
        each.base = 0x0000018000000000ull + static_cast<uint64_t>(i) * kXMemClusterBytes;
        each.allocation_base = each.base;
        capped.Apply(each);
    }
    SX_REQUIRE(capped.RefusalLog().size() == XMemRangePolicy::kMaxRefusalLogLines);
    SX_REQUIRE(capped.SuppressedRefusalLines() == 100 - XMemRangePolicy::kMaxRefusalLogLines);
    SX_REQUIRE(capped_lines.size() == XMemRangePolicy::kMaxRefusalLogLines + 1);
    SX_REQUIRE(capped_lines.back().find("log capped") != std::string::npos);
    const XMemMetricsSnapshot capped_snapshot = capped_metrics.Snapshot(0, 0);
    SX_REQUIRE(capped_snapshot.refused_ranges == 100);
    SX_REQUIRE(capped_snapshot.refused_distinct_ranges == 100);
}

void TestCopyBytesByClass() {
    // On a discrete adapter rung 2 really stages, so the copy is twice the range
    // and it lands in the class that paid for it.
    XMemMetrics metrics;
    XMemRangePolicy policy(metrics, DiscreteAdapterInfo());

    XMemRangeDescriptor once = OpenableRange(0x0000015000000000ull, kXMemClusterBytes,
                                             XMemRangeClass::R1GpuReadOnce);
    XMemRangeServed served = policy.Apply(once);
    SX_REQUIRE(served.rung == XMemRung::OpenedHeap);
    SX_REQUIRE(served.gpu_can_read_identity_pages);
    SX_REQUIRE(served.bytes_copied == 0);

    XMemRangeDescriptor target = OpenableRange(0x0000015100000000ull, kXMemClusterBytes,
                                                XMemRangeClass::R4RenderTarget);
    target.gpu_write_target = true;
    served = policy.Apply(target);
    SX_REQUIRE(served.rung == XMemRung::StagingCopy);
    SX_REQUIRE(!served.gpu_can_read_identity_pages);
    SX_REQUIRE(served.bytes_copied == 2 * kXMemClusterBytes);

    XMemMetricsSnapshot snapshot = metrics.Snapshot(0, 0);
    SX_REQUIRE(snapshot.bytes_copied_frame == 2 * kXMemClusterBytes);
    SX_REQUIRE(snapshot.bytes_copied_by_class[static_cast<size_t>(XMemRangeClass::R4RenderTarget)] ==
               2 * kXMemClusterBytes);
    SX_REQUIRE(snapshot.bytes_copied_by_class[static_cast<size_t>(XMemRangeClass::R1GpuReadOnce)] == 0);

    // The per-frame counter still rolls on the frame boundary while the total
    // and the per-class figure keep their bytes.
    metrics.BeginFrame();
    snapshot = metrics.Snapshot(0, 0);
    SX_REQUIRE(snapshot.bytes_copied_frame == 0);
    SX_REQUIRE(snapshot.bytes_copied_total == 2 * kXMemClusterBytes);
    SX_REQUIRE(snapshot.bytes_copied_by_class[static_cast<size_t>(XMemRangeClass::R4RenderTarget)] ==
               2 * kXMemClusterBytes);

    // On an integrated adapter rung 2's heap is already system memory, so the
    // same row copies nothing and the metric says so.
    XMemMetrics uma_metrics;
    XMemRangePolicy uma_policy(uma_metrics, IntegratedAdapterInfo());
    target = OpenableRange(0x0000015200000000ull, kXMemClusterBytes, XMemRangeClass::R4RenderTarget);
    target.gpu_write_target = true;
    served = uma_policy.Apply(target);
    SX_REQUIRE(served.rung == XMemRung::StagingCopy);
    SX_REQUIRE(served.bytes_copied == 0);
    SX_REQUIRE(uma_metrics.Snapshot(0, 0).bytes_copied_total == 0);
}

void TestRuntimeRangePolicy() {
    // The runtime owns the policy and rebinds it when the adapter changes, so the
    // runner never selects a rung against a stale adapter.
    XMemRuntime runtime(32ull * 1024ull * 1024ull);
    SX_REQUIRE(runtime.Initialize(DiscreteAdapterInfo()).ok());
    SX_REQUIRE(runtime.Policy().Adapter().has_device13);
    SX_REQUIRE(runtime.Policy().HeapPlan().adapter_class == XMemAdapterClass::Discrete);

    XMemRangeDescriptor range = OpenableRange(0x0000015000000000ull, kXMemClusterBytes,
                                              XMemRangeClass::R1GpuReadOnce);
    const XMemRangeServed served = runtime.Policy().Apply(range);
    SX_REQUIRE(served.rung == XMemRung::OpenedHeap);
    SX_REQUIRE(served.gpu_can_read_identity_pages);
    const XMemMetricsSnapshot snapshot =
        runtime.Metrics().Snapshot(runtime.Allocator().MappedPageCount(), runtime.Store().UsedPageCount());
    SX_REQUIRE(snapshot.ranges_by_rung[2][static_cast<size_t>(XMemRangeClass::R1GpuReadOnce)] == 1);
    SX_REQUIRE(snapshot.refused_ranges == 0);

    SX_REQUIRE(runtime.Initialize(IntegratedAdapterInfo()).ok());
    SX_REQUIRE(runtime.Policy().HeapPlan().adapter_class == XMemAdapterClass::Integrated);
    SX_REQUIRE(runtime.Policy().Apply(range).rung == XMemRung::CustomUmaHeap);

    // The names the log lines and the status output carry.
    SX_REQUIRE(std::string(XMemRungName(XMemRung::CustomUmaHeap)) == "rung1-custom-uma");
    SX_REQUIRE(std::string(XMemRungName(XMemRung::StagingCopy)) == "rung2-staging-copy");
    SX_REQUIRE(std::string(XMemRungName(XMemRung::OpenedHeap)) == "rung3-opened-heap");
    SX_REQUIRE(std::string(XMemRungName(XMemRung::Refused)) == "rung4-refused");
    SX_REQUIRE(std::string(XMemRangeClassName(XMemRangeClass::R4RenderTarget)) == "R4-render-target");
    SX_REQUIRE(XMemRungGpuReadsIdentityPages(XMemRung::CustomUmaHeap));
    SX_REQUIRE(XMemRungGpuReadsIdentityPages(XMemRung::OpenedHeap));
    SX_REQUIRE(!XMemRungGpuReadsIdentityPages(XMemRung::StagingCopy));
    SX_REQUIRE(!XMemRungGpuReadsIdentityPages(XMemRung::Refused));
}

// ---------------------------------------------------------------------------
// Issue #638 - guest XMem allocations routed through the range policy
// ---------------------------------------------------------------------------

XMemGuestHeapOpenFn AcceptingProbe(int* calls, XMemRangeDescriptor* seen,
                                   uintptr_t heap_token = 0xABCD1234u) {
    return [calls, seen, heap_token](const XMemRangeDescriptor& range,
                                     XMemGuestHeapPlacement& placement) {
        if (calls) {
            ++*calls;
        }
        if (seen) {
            *seen = range;
        }
        placement.base = range.base;
        placement.size = range.size;
        placement.heap = reinterpret_cast<void*>(heap_token);
        return XMemProbeOutcome::Ok;
    };
}

void TestGuestRouteSwitch() {
    SX_REQUIRE(!XMemOpenHeapSwitchIsOn(nullptr));
    SX_REQUIRE(!XMemOpenHeapSwitchIsOn(""));
    SX_REQUIRE(!XMemOpenHeapSwitchIsOn("0"));
    SX_REQUIRE(XMemOpenHeapSwitchIsOn("1"));
    SX_REQUIRE(XMemOpenHeapSwitchIsOn("true"));
    SX_REQUIRE(XMemOpenHeapSwitchIsOn("yes"));
    SX_REQUIRE(XMemOpenHeapSwitchIsOn("00"));
    SX_REQUIRE(XMemOpenHeapSwitchIsOn(" 0"));
    SX_REQUIRE(std::string(XMemGuestRouteActionName(XMemGuestRouteAction::Unchanged)) == "unchanged");
    SX_REQUIRE(std::string(XMemGuestRouteActionName(XMemGuestRouteAction::OpenedHeap)) == "opened-heap");
    SX_REQUIRE(std::string(XMemGuestRouteActionName(XMemGuestRouteAction::CustomUmaHeap)) ==
               "custom-uma-heap");
    SX_REQUIRE(std::string(XMemGuestRouteActionName(XMemGuestRouteAction::StagingCopy)) ==
               "staging-copy");
    SX_REQUIRE(std::string(XMemGuestRouteActionName(XMemGuestRouteAction::Refused)) == "refused");
    SX_REQUIRE(std::string(XMemGuestRouteActionName(XMemGuestRouteAction::FellThrough)) ==
               "fell-through");
}

void TestGuestRouteSwitchOff() {
    // With the switch off nothing changes: no policy decision, no counter, no
    // probe call and no refusal line, even with a probe installed.
    XMemMetrics metrics;
    XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
    XMemGuestAllocationRouter router(policy);
    SX_REQUIRE(!router.IsEnabled());
    int probe_calls = 0;
    router.SetHeapOpener(AcceptingProbe(&probe_calls, nullptr));
    SX_REQUIRE(router.HasHeapOpener());

    XMemRangeDescriptor range = MakeXMemGuestAllocationDescriptor(
        0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
    range.allocation_base = 0;
    range.allocation_size = 0;
    const XMemGuestAllocationRoute route = router.Route(range);
    SX_REQUIRE(!route.observed);
    SX_REQUIRE(route.action == XMemGuestRouteAction::Unchanged);
    SX_REQUIRE(probe_calls == 0);
    const XMemGuestAllocationRouter::Stats stats = router.GetStats();
    SX_REQUIRE(stats.observed == 0);
    SX_REQUIRE(stats.opened_heap == 0);
    SX_REQUIRE(stats.probe_ok == 0);
    const XMemMetricsSnapshot snapshot = metrics.Snapshot(0, 0);
    SX_REQUIRE(snapshot.refused_ranges == 0);
    SX_REQUIRE(snapshot.bytes_copied_total == 0);
    for (size_t rung = 0; rung < 4; ++rung) {
        for (size_t cls = 0; cls < static_cast<size_t>(XMemRangeClass::Count); ++cls) {
            SX_REQUIRE(snapshot.ranges_by_rung[rung][cls] == 0);
        }
    }
    SX_REQUIRE(policy.RefusalLog().empty());
}

void TestGuestRouteOpenedHeap() {
    XMemMetrics metrics;
    XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
    XMemGuestAllocationRouter router(policy);
    router.SetEnabled(true);
    SX_REQUIRE(router.IsEnabled());

    // A synthetic guest allocation whose size and alignment match an openable
    // heap: a whole 2 MiB cluster at a 64 KiB aligned base.
    XMemRangeDescriptor range = MakeXMemGuestAllocationDescriptor(
        0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
    range.gpu_writes = true;
    range.allocation_base = 0;  // the router completes the whole allocation
    range.allocation_size = 0;
    int probe_calls = 0;
    XMemRangeDescriptor seen{};
    router.SetHeapOpener(AcceptingProbe(&probe_calls, &seen));

    const XMemGuestAllocationRoute route = router.Route(range);
    SX_REQUIRE(route.observed);
    SX_REQUIRE(route.served.rung == XMemRung::OpenedHeap);
    SX_REQUIRE(route.action == XMemGuestRouteAction::OpenedHeap);
    SX_REQUIRE(route.probe_outcome == XMemProbeOutcome::Ok);
    SX_REQUIRE(route.placement.base == range.base);
    SX_REQUIRE(route.placement.size == kXMemClusterBytes);
    SX_REQUIRE(route.placement.heap != nullptr);
    SX_REQUIRE(probe_calls == 1);
    SX_REQUIRE(seen.base == range.base);
    SX_REQUIRE(seen.size == kXMemClusterBytes);
    SX_REQUIRE(seen.allocation_base == range.base);
    SX_REQUIRE(seen.allocation_size == kXMemClusterBytes);
    SX_REQUIRE(seen.committed);
    SX_REQUIRE(seen.one_protection);
    SX_REQUIRE(seen.cross_adapter_flag);
    SX_REQUIRE(seen.base % kXMemPageBytes == 0);
    SX_REQUIRE(seen.size % kXMemPageBytes == 0);

    XMemGuestAllocationRouter::Stats stats = router.GetStats();
    SX_REQUIRE(stats.observed == 1);
    SX_REQUIRE(stats.opened_heap == 1);
    SX_REQUIRE(stats.opened_heap_bytes == kXMemClusterBytes);
    SX_REQUIRE(stats.probe_ok == 1);
    SX_REQUIRE(stats.fell_through == 0);
    const XMemMetricsSnapshot snapshot = metrics.Snapshot(0, 0);
    SX_REQUIRE(snapshot.ranges_by_rung[2][static_cast<size_t>(XMemRangeClass::R2CpuAndGpu)] == 1);
    SX_REQUIRE(snapshot.bytes_copied_by_class[static_cast<size_t>(XMemRangeClass::R2CpuAndGpu)] == 0);

    // On an integrated adapter the same openable range takes rung 1 and no
    // heap is opened, so the probe is not asked.
    XMemMetrics uma_metrics;
    XMemRangePolicy uma_policy(uma_metrics, IntegratedAdapterInfo());
    XMemGuestAllocationRouter uma_router(uma_policy);
    uma_router.SetEnabled(true);
    int uma_probe_calls = 0;
    uma_router.SetHeapOpener(AcceptingProbe(&uma_probe_calls, nullptr));
    const XMemGuestAllocationRoute uma_route = uma_router.Route(
        MakeXMemGuestAllocationDescriptor(0x0000015100000000ull, kXMemClusterBytes,
                                          XMemRangeClass::R2CpuAndGpu));
    SX_REQUIRE(uma_route.observed);
    SX_REQUIRE(uma_route.served.rung == XMemRung::CustomUmaHeap);
    SX_REQUIRE(uma_route.action == XMemGuestRouteAction::CustomUmaHeap);
    SX_REQUIRE(uma_probe_calls == 0);
    stats = uma_router.GetStats();
    SX_REQUIRE(stats.custom_uma_heap == 1);
    SX_REQUIRE(stats.probe_ok == 0);
    SX_REQUIRE(stats.probe_skipped == 0);
    SX_REQUIRE(uma_metrics.Snapshot(0, 0).ranges_by_rung[0][static_cast<size_t>(
                  XMemRangeClass::R2CpuAndGpu)] == 1);
}

void TestGuestRouteStagingCopy() {
    // A range that cannot open a heap stays on rung 2 and is counted: the copy
    // bytes land in its class, the probe is never asked and the shim path is
    // unchanged.
    const auto expect_staging = [](const XMemRangeDescriptor& input, const char* clause) {
        XMemMetrics metrics;
        XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
        XMemGuestAllocationRouter router(policy);
        router.SetEnabled(true);
        int probe_calls = 0;
        router.SetHeapOpener(AcceptingProbe(&probe_calls, nullptr));
        const XMemGuestAllocationRoute route = router.Route(input);
        SX_REQUIRE(route.observed);
        SX_REQUIRE(route.served.rung == XMemRung::StagingCopy);
        SX_REQUIRE(route.action == XMemGuestRouteAction::StagingCopy);
        SX_REQUIRE(HasReason(route.reason, clause));
        SX_REQUIRE(route.placement.heap == nullptr);
        SX_REQUIRE(probe_calls == 0);
        const XMemGuestAllocationRouter::Stats stats = router.GetStats();
        SX_REQUIRE(stats.observed == 1);
        SX_REQUIRE(stats.staging_copy == 1);
        SX_REQUIRE(stats.opened_heap == 0);
        SX_REQUIRE(stats.fell_through == 0);
        SX_REQUIRE(stats.probe_ok == 0);
        SX_REQUIRE(stats.probe_skipped == 0);
        const XMemMetricsSnapshot snapshot = metrics.Snapshot(0, 0);
        const size_t cls = static_cast<size_t>(input.range_class);
        SX_REQUIRE(snapshot.ranges_by_rung[1][cls] == 1);
        SX_REQUIRE(snapshot.bytes_copied_by_class[cls] == 2 * input.size);
    };

    // Ceiling: 4 GiB openable, one 64 KiB page over it takes rung 2.
    XMemRangeDescriptor over_ceiling = MakeXMemGuestAllocationDescriptor(
        0x0000015000000000ull, kXMemExistingHeapCeilingBytes + kXMemPageBytes,
        XMemRangeClass::R2CpuAndGpu);
    expect_staging(over_ceiling, "P8-ceiling");

    // Alignment: an unaligned size or base is refused by P2.
    XMemRangeDescriptor unaligned_size = MakeXMemGuestAllocationDescriptor(
        0x0000015000000000ull, kXMemClusterBytes + 4096, XMemRangeClass::R1GpuReadOnce);
    expect_staging(unaligned_size, "P2-own-allocation");
    XMemRangeDescriptor unaligned_base = MakeXMemGuestAllocationDescriptor(
        0x0000015000001000ull, kXMemClusterBytes, XMemRangeClass::R1GpuReadOnce);
    expect_staging(unaligned_base, "P2-own-allocation");
    XMemRangeDescriptor empty = MakeXMemGuestAllocationDescriptor(
        0x0000015000000000ull, 0, XMemRangeClass::R1GpuReadOnce);
    XMemMetrics empty_metrics;
    XMemRangePolicy empty_policy(empty_metrics, DiscreteAdapterInfo());
    XMemGuestAllocationRouter empty_router(empty_policy);
    empty_router.SetEnabled(true);
    const XMemGuestAllocationRoute empty_route = empty_router.Route(empty);
    SX_REQUIRE(empty_route.served.rung == XMemRung::StagingCopy);
    SX_REQUIRE(empty_route.action == XMemGuestRouteAction::StagingCopy);
    SX_REQUIRE(empty_router.GetStats().staging_copy == 1);

    // A range that is not committed and a bound GPU write target.
    XMemRangeDescriptor not_committed = MakeXMemGuestAllocationDescriptor(
        0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
    not_committed.committed = false;
    expect_staging(not_committed, "P3-committed");
    XMemRangeDescriptor write_target = MakeXMemGuestAllocationDescriptor(
        0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
    write_target.gpu_write_target = true;
    expect_staging(write_target, "P7-not-a-gpu-write-target");

    // R4 takes rung 2 regardless of the predicate.
    XMemRangeDescriptor render_target = MakeXMemGuestAllocationDescriptor(
        0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R4RenderTarget);
    expect_staging(render_target, "write-target-needs-vram");

    // The exact ceiling is still openable and takes rung 3.
    XMemMetrics ceiling_metrics;
    XMemRangePolicy ceiling_policy(ceiling_metrics, DiscreteAdapterInfo());
    XMemGuestAllocationRouter ceiling_router(ceiling_policy);
    ceiling_router.SetEnabled(true);
    int ceiling_probe_calls = 0;
    ceiling_router.SetHeapOpener(AcceptingProbe(&ceiling_probe_calls, nullptr));
    XMemRangeDescriptor at_ceiling = MakeXMemGuestAllocationDescriptor(
        0x0000015000000000ull, kXMemExistingHeapCeilingBytes, XMemRangeClass::R2CpuAndGpu);
    const XMemGuestAllocationRoute at_ceiling_route = ceiling_router.Route(at_ceiling);
    SX_REQUIRE(at_ceiling_route.served.rung == XMemRung::OpenedHeap);
    SX_REQUIRE(at_ceiling_route.action == XMemGuestRouteAction::OpenedHeap);
    SX_REQUIRE(ceiling_probe_calls == 1);
    SX_REQUIRE(ceiling_router.GetStats().opened_heap == 1);
    SX_REQUIRE(ceiling_metrics.Snapshot(0, 0)
                   .ranges_by_rung[2][static_cast<size_t>(XMemRangeClass::R2CpuAndGpu)] == 1);
}

void TestGuestRouteProbeOutcomes() {
    // A rung 3 decision where the probe does not accept falls through to the
    // current path and is counted under the outcome the probe returned.
    struct Row {
        XMemProbeOutcome outcome;
        const char* reason_tag;
    };
    const Row rows[] = {
        {XMemProbeOutcome::Refused, "probe=refused"},
        {XMemProbeOutcome::Unsupported, "probe=unsupported"},
        {XMemProbeOutcome::Skipped, "probe=skipped"},
        {XMemProbeOutcome::Failed, "probe=failed"},
    };
    for (const Row& row : rows) {
        XMemMetrics metrics;
        XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
        XMemGuestAllocationRouter router(policy);
        router.SetEnabled(true);
        const XMemProbeOutcome outcome = row.outcome;
        router.SetHeapOpener([outcome](const XMemRangeDescriptor&,
                                       XMemGuestHeapPlacement& placement) {
            placement.heap = nullptr;
            return outcome;
        });
        const XMemGuestAllocationRoute route = router.Route(MakeXMemGuestAllocationDescriptor(
            0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu));
        SX_REQUIRE(route.observed);
        SX_REQUIRE(route.served.rung == XMemRung::OpenedHeap);
        SX_REQUIRE(route.action == XMemGuestRouteAction::FellThrough);
        SX_REQUIRE(route.probe_outcome == row.outcome);
        SX_REQUIRE(route.placement.heap == nullptr);
        SX_REQUIRE(HasReason(route.reason, row.reason_tag));
        const XMemGuestAllocationRouter::Stats stats = router.GetStats();
        SX_REQUIRE(stats.fell_through == 1);
        SX_REQUIRE(stats.opened_heap == 0);
        SX_REQUIRE(stats.opened_heap_bytes == 0);
        SX_REQUIRE(stats.probe_ok == 0);
        SX_REQUIRE(metrics.Snapshot(0, 0)
                       .ranges_by_rung[2][static_cast<size_t>(XMemRangeClass::R2CpuAndGpu)] == 1);
    }

    // No probe installed: the rung 3 decision is still recorded and the range
    // falls through, counted as a skipped probe.
    {
        XMemMetrics metrics;
        XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
        XMemGuestAllocationRouter router(policy);
        router.SetEnabled(true);
        SX_REQUIRE(!router.HasHeapOpener());
        const XMemGuestAllocationRoute route = router.Route(MakeXMemGuestAllocationDescriptor(
            0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu));
        SX_REQUIRE(route.served.rung == XMemRung::OpenedHeap);
        SX_REQUIRE(route.action == XMemGuestRouteAction::FellThrough);
        SX_REQUIRE(route.probe_outcome == XMemProbeOutcome::Skipped);
        SX_REQUIRE(HasReason(route.reason, "probe=missing"));
        const XMemGuestAllocationRouter::Stats stats = router.GetStats();
        SX_REQUIRE(stats.fell_through == 1);
        SX_REQUIRE(stats.probe_skipped == 1);
    }

    // R6 is refused and logged by the policy; the opener is never asked.
    {
        XMemMetrics metrics;
        XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
        XMemGuestAllocationRouter router(policy);
        router.SetEnabled(true);
        int probe_calls = 0;
        router.SetHeapOpener(AcceptingProbe(&probe_calls, nullptr));
        const XMemGuestAllocationRoute route = router.Route(MakeXMemGuestAllocationDescriptor(
            0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R6Other));
        SX_REQUIRE(route.served.rung == XMemRung::Refused);
        SX_REQUIRE(route.action == XMemGuestRouteAction::Refused);
        SX_REQUIRE(probe_calls == 0);
        SX_REQUIRE(router.GetStats().refused == 1);
        const XMemMetricsSnapshot snapshot = metrics.Snapshot(0, 0);
        SX_REQUIRE(snapshot.refused_ranges == 1);
        SX_REQUIRE(snapshot.refused_distinct_ranges == 1);
        SX_REQUIRE(policy.RefusalLog().size() == 1);
    }
}

void TestGuestRouteLiveOpenerWithoutDevice() {
    // Issue #767: the live opener with no registered process device answers
    // Skipped at the rung 3 decision and leaves the current shim path alone.
    XMemSetProcessDevice(nullptr);
    XMemMetrics metrics;
    XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
    XMemGuestAllocationRouter router(policy);
    router.SetEnabled(true);
    router.SetHeapOpener(MakeXMemLiveHeapOpener());
    SX_REQUIRE(router.HasHeapOpener());
    const XMemGuestAllocationRoute route = router.Route(MakeXMemGuestAllocationDescriptor(
        0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu));
    SX_REQUIRE(route.observed);
    SX_REQUIRE(route.served.rung == XMemRung::OpenedHeap);
    SX_REQUIRE(route.action == XMemGuestRouteAction::FellThrough);
    SX_REQUIRE(route.probe_outcome == XMemProbeOutcome::Skipped);
    SX_REQUIRE(route.placement.heap == nullptr);
    const XMemGuestAllocationRouter::Stats stats = router.GetStats();
    SX_REQUIRE(stats.probe_skipped == 1);
    SX_REQUIRE(stats.fell_through == 1);
    SX_REQUIRE(stats.opened_heap == 0);
    const XMemMetricsSnapshot snapshot = metrics.Snapshot(0, 0);
    SX_REQUIRE(snapshot.ranges_by_rung[2][static_cast<size_t>(XMemRangeClass::R2CpuAndGpu)] == 1);
}

void TestGuestRouteRuntimeOwned() {
    XMemRuntime runtime(32ull * 1024ull * 1024ull);
    SX_REQUIRE(runtime.Initialize(DiscreteAdapterInfo()).ok());
    XMemGuestAllocationRouter& router = runtime.GuestAllocations();
    SX_REQUIRE(!router.IsEnabled());
    XMemRangeDescriptor range = MakeXMemGuestAllocationDescriptor(
        0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
    SX_REQUIRE(!router.Route(range).observed);

    router.SetEnabled(true);
    int probe_calls = 0;
    router.SetHeapOpener(AcceptingProbe(&probe_calls, nullptr, 0x5A5Aull));
    const XMemGuestAllocationRoute route = router.Route(range);
    SX_REQUIRE(route.action == XMemGuestRouteAction::OpenedHeap);
    SX_REQUIRE(route.placement.heap == reinterpret_cast<void*>(static_cast<uintptr_t>(0x5A5Aull)));
    SX_REQUIRE(probe_calls == 1);
    SX_REQUIRE(router.GetStats().opened_heap == 1);
    const XMemMetricsSnapshot snapshot = runtime.Metrics().Snapshot(0, 0);
    SX_REQUIRE(snapshot.ranges_by_rung[2][static_cast<size_t>(XMemRangeClass::R2CpuAndGpu)] == 1);
}

void TestGuestRoutePlacementOnEveryRung() {
    // Issue #847: a router driven with rungs 1, 2, 3 and 4 records the rung,
    // the placement and the action on every observed call, and a refused range
    // falls through to the page table with a count.
    const uint64_t base = 0x0000015400000000ull;

    // Rung 1: integrated adapter, no heap opened, the range's own placement.
    {
        XMemMetrics metrics;
        XMemRangePolicy policy(metrics, IntegratedAdapterInfo());
        XMemGuestAllocationRouter router(policy);
        router.SetEnabled(true);
        int probe_calls = 0;
        router.SetHeapOpener(AcceptingProbe(&probe_calls, nullptr));
        const XMemRangeDescriptor range = MakeXMemGuestAllocationDescriptor(
            base, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
        const XMemGuestAllocationRoute route = router.Route(range);
        SX_REQUIRE(route.observed);
        SX_REQUIRE(route.served.rung == XMemRung::CustomUmaHeap);
        SX_REQUIRE(route.action == XMemGuestRouteAction::CustomUmaHeap);
        SX_REQUIRE(route.placement.base == base);
        SX_REQUIRE(route.placement.size == kXMemClusterBytes);
        SX_REQUIRE(route.placement.heap == nullptr);
        SX_REQUIRE(probe_calls == 0);
        SX_REQUIRE(router.GetStats().custom_uma_heap == 1);
    }

    // Rung 2: the range cannot open a heap, the page table serves its own
    // base and size and the copy bytes are counted in the class.
    {
        XMemMetrics metrics;
        XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
        XMemGuestAllocationRouter router(policy);
        router.SetEnabled(true);
        XMemRangeDescriptor range = MakeXMemGuestAllocationDescriptor(
            base, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
        range.committed = false;
        const XMemGuestAllocationRoute route = router.Route(range);
        SX_REQUIRE(route.observed);
        SX_REQUIRE(route.served.rung == XMemRung::StagingCopy);
        SX_REQUIRE(route.action == XMemGuestRouteAction::StagingCopy);
        SX_REQUIRE(route.placement.base == base);
        SX_REQUIRE(route.placement.size == kXMemClusterBytes);
        SX_REQUIRE(route.placement.heap == nullptr);
        SX_REQUIRE(router.GetStats().staging_copy == 1);
    }

    // Rung 3: the probe's opened placement is the one recorded.
    {
        XMemMetrics metrics;
        XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
        XMemGuestAllocationRouter router(policy);
        router.SetEnabled(true);
        int probe_calls = 0;
        router.SetHeapOpener(AcceptingProbe(&probe_calls, nullptr, 0x8470ull));
        const XMemGuestAllocationRoute route = router.Route(MakeXMemGuestAllocationDescriptor(
            base, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu));
        SX_REQUIRE(route.observed);
        SX_REQUIRE(route.served.rung == XMemRung::OpenedHeap);
        SX_REQUIRE(route.action == XMemGuestRouteAction::OpenedHeap);
        SX_REQUIRE(route.placement.base == base);
        SX_REQUIRE(route.placement.size == kXMemClusterBytes);
        SX_REQUIRE(route.placement.heap == reinterpret_cast<void*>(static_cast<uintptr_t>(0x8470ull)));
        SX_REQUIRE(probe_calls == 1);
        SX_REQUIRE(router.GetStats().opened_heap == 1);
    }

    // Rung 3 refused by the probe: the placement returns to the range's own
    // base and size and the fall-through is counted.
    {
        XMemMetrics metrics;
        XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
        XMemGuestAllocationRouter router(policy);
        router.SetEnabled(true);
        router.SetHeapOpener([](const XMemRangeDescriptor&, XMemGuestHeapPlacement& placement) {
            placement = {};
            return XMemProbeOutcome::Refused;
        });
        const XMemGuestAllocationRoute route = router.Route(MakeXMemGuestAllocationDescriptor(
            base, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu));
        SX_REQUIRE(route.served.rung == XMemRung::OpenedHeap);
        SX_REQUIRE(route.action == XMemGuestRouteAction::FellThrough);
        SX_REQUIRE(route.placement.base == base);
        SX_REQUIRE(route.placement.size == kXMemClusterBytes);
        SX_REQUIRE(route.placement.heap == nullptr);
        const XMemGuestAllocationRouter::Stats stats = router.GetStats();
        SX_REQUIRE(stats.fell_through == 1);
        SX_REQUIRE(stats.probe_refused == 1);
    }

    // Rung 4: refused and logged, the page table serves the range unchanged
    // and both the router and the policy count the refusal.
    {
        XMemMetrics metrics;
        XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
        XMemGuestAllocationRouter router(policy);
        router.SetEnabled(true);
        const XMemRangeDescriptor range = MakeXMemGuestAllocationDescriptor(
            base, kXMemClusterBytes, XMemRangeClass::R6Other);
        const XMemGuestAllocationRoute route = router.Route(range);
        SX_REQUIRE(route.observed);
        SX_REQUIRE(route.served.rung == XMemRung::Refused);
        SX_REQUIRE(route.action == XMemGuestRouteAction::Refused);
        SX_REQUIRE(route.placement.base == base);
        SX_REQUIRE(route.placement.size == kXMemClusterBytes);
        SX_REQUIRE(route.placement.heap == nullptr);
        SX_REQUIRE(router.GetStats().refused == 1);
        SX_REQUIRE(metrics.Snapshot(0, 0).refused_ranges == 1);
        SX_REQUIRE(!policy.RefusalLog().empty());
    }
}

void TestGuestRouteDescriptorOptions() {
    // Issue #847: the switch parser and the descriptor flags. The descriptor
    // carries the watch and file-backed options only when the switches set
    // them; the default empty options leave both off.
    SX_REQUIRE(!XMemSwitchIsOn(nullptr));
    SX_REQUIRE(!XMemSwitchIsOn(""));
    SX_REQUIRE(!XMemSwitchIsOn("0"));
    SX_REQUIRE(XMemSwitchIsOn("1"));
    SX_REQUIRE(XMemSwitchIsOn("true"));
    SX_REQUIRE(XMemSwitchIsOn("00"));

    const XMemRangeDescriptor plain = MakeXMemGuestAllocationDescriptor(
        0x0000015500000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
    SX_REQUIRE(!plain.dirty_page_watch);
    SX_REQUIRE(!plain.file_backed_sections);

    XMemSectionOptions watch_on;
    watch_on.dirty_page_tracking = true;
    const XMemRangeDescriptor watched = MakeXMemGuestAllocationDescriptor(
        0x0000015500000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu, watch_on);
    SX_REQUIRE(watched.dirty_page_watch);
    SX_REQUIRE(!watched.file_backed_sections);

    XMemSectionOptions file_on;
    file_on.file_backed_sections = true;
    const XMemRangeDescriptor file_backed = MakeXMemGuestAllocationDescriptor(
        0x0000015500000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu, file_on);
    SX_REQUIRE(!file_backed.dirty_page_watch);
    SX_REQUIRE(file_backed.file_backed_sections);

    XMemSectionOptions both;
    both.dirty_page_tracking = true;
    both.file_backed_sections = true;
    const XMemRangeDescriptor armed = MakeXMemGuestAllocationDescriptor(
        0x0000015500000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu, both);
    SX_REQUIRE(armed.dirty_page_watch);
    SX_REQUIRE(armed.file_backed_sections);
}

void TestGuestRouteArmedWatch() {
    // Issue #847: an armed guest allocation registers its range with the dirty
    // watch and reports a watched range on the existing router stats. A
    // descriptor without the options arms nothing.
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    XMemMetrics metrics;
    XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
    XMemGuestAllocationRouter router(policy);
    router.SetEnabled(true);

    const uint64_t armed_base = 0x0000015600000000ull;
    const uint64_t armed_size = kXMemClusterBytes;
    const size_t registered_before = watch.RegisteredRangeCount();
    XMemSectionOptions options;
    options.dirty_page_tracking = true;
    options.file_backed_sections = true;
    XMemRangeDescriptor armed_range = MakeXMemGuestAllocationDescriptor(
        armed_base, armed_size, XMemRangeClass::R2CpuAndGpu, options);
    armed_range.committed = false;  // rung 2, so the shim path serves the range
    const XMemGuestAllocationRoute armed_route = router.Route(armed_range);
    SX_REQUIRE(armed_route.observed);
    SX_REQUIRE(armed_route.served.rung == XMemRung::StagingCopy);
    SX_REQUIRE(armed_route.action == XMemGuestRouteAction::StagingCopy);
    SX_REQUIRE(armed_route.placement.base == armed_base);
    SX_REQUIRE(armed_route.placement.size == armed_size);
    SX_REQUIRE(router.IsRangeWatched(armed_base, armed_size));
    SX_REQUIRE(router.WatchedRangeCount() == 1);
    SX_REQUIRE(watch.IsRangeRegistered(armed_base, armed_size));
    SX_REQUIRE(watch.RegisteredRangeCount() == registered_before + 1);
    const XMemGuestAllocationRouter::Stats armed_stats = router.GetStats();
    SX_REQUIRE(armed_stats.armed_dirty_page_watch == 1);
    SX_REQUIRE(armed_stats.armed_file_backed == 1);
    SX_REQUIRE(armed_stats.watched_ranges == 1);
    SX_REQUIRE(armed_stats.watched_range_bytes == armed_size);

    // A descriptor with the options off arms nothing and counts nothing.
    const uint64_t plain_base = 0x0000015700000000ull;
    const XMemGuestAllocationRoute plain_route = router.Route(MakeXMemGuestAllocationDescriptor(
        plain_base, armed_size, XMemRangeClass::R2CpuAndGpu));
    SX_REQUIRE(plain_route.observed);
    SX_REQUIRE(!router.IsRangeWatched(plain_base, armed_size));
    SX_REQUIRE(router.WatchedRangeCount() == 1);
    SX_REQUIRE(!watch.IsRangeRegistered(plain_base, armed_size));
    const XMemGuestAllocationRouter::Stats plain_stats = router.GetStats();
    SX_REQUIRE(plain_stats.armed_dirty_page_watch == 1);
    SX_REQUIRE(plain_stats.armed_file_backed == 1);
    SX_REQUIRE(plain_stats.watched_ranges == 1);
    SX_REQUIRE(plain_stats.watched_range_bytes == armed_size);

    watch.UnregisterRange(armed_base, armed_size);
    SX_REQUIRE(!watch.IsRangeRegistered(armed_base, armed_size));
    SX_REQUIRE(watch.RegisteredRangeCount() == registered_before);
}

void TestGuestRouteProtectionCounters() {
    // Issue #942: the router counts the section view protections and the
    // guest section backing the shim reports, and a protection failure is
    // counted without moving the protected ranges or watched bytes.
    XMemMetrics metrics;
    XMemRangePolicy policy(metrics, DiscreteAdapterInfo());
    XMemGuestAllocationRouter router(policy);
    const XMemGuestAllocationRouter::Stats before = router.GetStats();
    SX_REQUIRE(before.protected_ranges == 0);
    SX_REQUIRE(before.watched_bytes == 0);
    SX_REQUIRE(before.protection_failures == 0);
    SX_REQUIRE(before.file_backed_sections == 0);
    SX_REQUIRE(before.file_backed_fallbacks == 0);

    router.RecordProtectedRange(kXMemPageBytes);
    router.RecordProtectedRange(2 * kXMemPageBytes);
    router.RecordProtectionFailure();
    router.RecordFileBackedSection(false);
    router.RecordFileBackedSection(true);
    const XMemGuestAllocationRouter::Stats after = router.GetStats();
    SX_REQUIRE(after.protected_ranges == 2);
    SX_REQUIRE(after.watched_bytes == 3 * kXMemPageBytes);
    SX_REQUIRE(after.protection_failures == 1);
    SX_REQUIRE(after.file_backed_sections == 1);
    SX_REQUIRE(after.file_backed_fallbacks == 1);
}

void TestDirtyWatchProtectionCounters() {
    // Issue #942: a successful watch protection moves the protected range and
    // watched byte counters, a write faults, the take reports the frame and
    // re-arms it, and a refused protection moves the page failure counter.
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    const uint64_t ranges_before = watch.ProtectedRangeCount();
    const uint64_t bytes_before = watch.WatchedByteCount();
#if defined(_WIN32)
    void* block = VirtualAlloc(nullptr, 2 * kXMemPageBytes, MEM_RESERVE | MEM_COMMIT,
                               PAGE_READWRITE);
    SX_REQUIRE(block != nullptr);
    const uint64_t token = 0x0000000094200001ull;
    SX_REQUIRE(watch.Watch(block, kXMemPageBytes, token, 7).ok());
    SX_REQUIRE(watch.ProtectedRangeCount() == ranges_before + 1);
    SX_REQUIRE(watch.WatchedByteCount() == bytes_before + kXMemPageBytes);

    auto* view = static_cast<volatile uint8_t*>(block);
    view[0] = 0x5A;  // read-only fault handled by the watch handler
    std::vector<uint32_t> dirty;
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front() == 7);
    dirty.clear();
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.empty());

    view[0] = 0xA5;  // re-armed page faults again
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front() == 7);

    // A range that cannot be protected is refused whole and counted.
    void* reserved = VirtualAlloc(nullptr, kXMemPageBytes, MEM_RESERVE, PAGE_NOACCESS);
    SX_REQUIRE(reserved != nullptr);
    const uint64_t failures_before = watch.PageFailureCount();
    const Status refused = watch.Watch(reserved, kXMemPageBytes, token + 1, 1);
    SX_REQUIRE(!refused.ok());
    SX_REQUIRE(watch.PageFailureCount() > failures_before);
    SX_REQUIRE(watch.ProtectedRangeCount() == ranges_before + 1);
    SX_REQUIRE(watch.WatchedByteCount() == bytes_before + kXMemPageBytes);
    VirtualFree(reserved, 0, MEM_RELEASE);

    watch.Unwatch(block, kXMemPageBytes);
    VirtualFree(block, 0, MEM_RELEASE);
    const uint64_t range_base = 0x0000015900000000ull;
    const uint64_t range_size = 3 * kXMemPageBytes;
    const size_t registered_before = watch.RegisteredRangeCount();
    SX_REQUIRE(watch.RegisterRange(range_base, range_size).ok());
    SX_REQUIRE(watch.IsRangeRegistered(range_base, range_size));
    SX_REQUIRE(watch.RegisteredRangeCount() == registered_before + 1);
    watch.UnregisterRange(range_base, range_size);
    SX_REQUIRE(!watch.IsRangeRegistered(range_base, range_size));
    SX_REQUIRE(watch.RegisteredRangeCount() == registered_before);
#elif defined(__linux__)
    // Issue #1009: the Linux watch protects a range, a write faults into the
    // handler (the signal fallback is forced so the fallback path runs on any
    // host), the take reports the index and re-arms the page, a refused
    // protection moves the page failure counter, and the counters are
    // readable through the shared-view test seam.
    ForceXMemDirtyWatchSignalBackendForTest(true);
    void* block = mmap(nullptr, 2 * kXMemPageBytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    SX_REQUIRE(block != MAP_FAILED);
    const uint64_t token = 0x0000000094200001ull;
    const uint64_t faults_before = watch.HandledFaultCount();
    SX_REQUIRE(watch.Watch(block, kXMemPageBytes, token, 7).ok());
    SX_REQUIRE(watch.ProtectedRangeCount() == ranges_before + 1);
    SX_REQUIRE(watch.WatchedByteCount() == bytes_before + kXMemPageBytes);
    SX_REQUIRE(watch.WatchedPageCountFor(token) >= kXMemPageBytes / 4096);
    SX_REQUIRE(watch.WatchedShardCount() >= 1u);

    auto* view = static_cast<volatile uint8_t*>(block);
    view[0] = 0x5A;  // write fault answered by the SIGSEGV handler
    SX_REQUIRE(view[0] == 0x5A);
    SX_REQUIRE(watch.HandledFaultCount() > faults_before);
    std::vector<uint32_t> dirty;
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front() == 7);
    dirty.clear();
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.empty());

    view[0] = 0xA5;  // re-armed page faults again
    SX_REQUIRE(view[0] == 0xA5);
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front() == 7);

    XMemDirtyWatchSharedView shared = ReadXMemDirtyWatchSharedViewForTest();
    SX_REQUIRE(shared.watched_pages >= kXMemPageBytes / 4096);
    SX_REQUIRE(shared.protected_ranges == ranges_before + 1);
    SX_REQUIRE(shared.watched_bytes == bytes_before + kXMemPageBytes);
    SX_REQUIRE(shared.handled_faults > faults_before);

    // A range with no readable mapping cannot be protected and is refused
    // whole, counted as a page failure with the counters left alone.
    void* unreadable = mmap(nullptr, kXMemPageBytes, PROT_NONE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    SX_REQUIRE(unreadable != MAP_FAILED);
    const uint64_t failures_before = watch.PageFailureCount();
    const Status refused = watch.Watch(unreadable, kXMemPageBytes, token + 1, 1);
    SX_REQUIRE(!refused.ok());
    SX_REQUIRE(watch.PageFailureCount() > failures_before);
    SX_REQUIRE(watch.ProtectedRangeCount() == ranges_before + 1);
    SX_REQUIRE(watch.WatchedByteCount() == bytes_before + kXMemPageBytes);
    munmap(unreadable, kXMemPageBytes);

    // The final unwatch restores the original protection: a write no longer
    // faults and reports nothing.
    watch.Unwatch(block, kXMemPageBytes);
    SX_REQUIRE(watch.WatchedPageCountFor(token) == 0);
    view[0] = 0x3C;
    SX_REQUIRE(view[0] == 0x3C);
    dirty.clear();
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.empty());
    munmap(block, 2 * kXMemPageBytes);

    const uint64_t range_base = 0x0000015900000000ull;
    const uint64_t range_size = 3 * kXMemPageBytes;
    const size_t registered_before = watch.RegisteredRangeCount();
    SX_REQUIRE(watch.RegisterRange(range_base, range_size).ok());
    SX_REQUIRE(watch.IsRangeRegistered(range_base, range_size));
    SX_REQUIRE(watch.RegisteredRangeCount() == registered_before + 1);
    watch.UnregisterRange(range_base, range_size);
    SX_REQUIRE(!watch.IsRangeRegistered(range_base, range_size));
    SX_REQUIRE(watch.RegisteredRangeCount() == registered_before);
#else
    (void)ranges_before;
    (void)bytes_before;
#endif
}

#if defined(__linux__)
void TestLinuxDirtyWatchBackendAndFallback() {
    // Issue #1009: the Linux probe names a usable backend, the signal fallback
    // can be forced so the fallback path is exercised on any host, and the
    // huge-page code switch is opt-in and refuses a range that is not a
    // read-execute 2 MiB aligned code mapping.
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    unsetenv("BLACKWALL_XMEM_HUGE_CODE_PAGES");
    SX_REQUIRE(XMemDirtyPageWatch::Supported());
    const XMemDirtyWatchProbe probe = XMemDirtyPageWatch::Probe();
    SX_REQUIRE(probe.signal_mprotect);
    SX_REQUIRE(probe.backend != XMemDirtyWatchBackend::None);
    if (probe.backend == XMemDirtyWatchBackend::UserfaultfdAsyncWriteProtect) {
        SX_REQUIRE(probe.userfaultfd_async_wp);
        SX_REQUIRE(probe.pagemap_scan);
    } else {
        SX_REQUIRE(probe.backend == XMemDirtyWatchBackend::SignalMprotect);
    }
    SX_REQUIRE(std::strcmp(XMemDirtyPageWatch::BackendName(probe.backend), "none") != 0);

    ForceXMemDirtyWatchSignalBackendForTest(true);
    SX_REQUIRE(XMemDirtyPageWatch::Backend() == XMemDirtyWatchBackend::SignalMprotect);
    SX_REQUIRE(std::strcmp(XMemDirtyPageWatch::BackendName(XMemDirtyWatchBackend::SignalMprotect),
                           "mprotect-sigsegv") == 0);

    const uint64_t collapsed_ranges_before = watch.CollapsedRangeCount();
    const uint64_t collapsed_bytes_before = watch.CollapsedByteCount();
    void* page = mmap(nullptr, kXMemPageBytes, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    SX_REQUIRE(page != MAP_FAILED);
    // The switch is off by default, so the opt-in promotion is refused.
    SX_REQUIRE(!watch.PromoteCodePages(page, kXMemPageBytes).ok());
    SX_REQUIRE(watch.CollapsedRangeCount() == collapsed_ranges_before);
    SX_REQUIRE(watch.CollapsedByteCount() == collapsed_bytes_before);

    // With the switch on, a writable data page is still refused and nothing
    // is collapsed: only read-execute code pages are promoted.
    setenv("BLACKWALL_XMEM_HUGE_CODE_PAGES", "1", 1);
    SX_REQUIRE(!watch.PromoteCodePages(page, kXMemPageBytes).ok());
    SX_REQUIRE(watch.CollapsedRangeCount() == collapsed_ranges_before);
    SX_REQUIRE(watch.CollapsedByteCount() == collapsed_bytes_before);
    if (probe.huge_page_collapse) {
        const size_t two_mib = 2u * 1024u * 1024u;
        void* code = mmap(nullptr, 2 * two_mib, PROT_READ | PROT_EXEC,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        SX_REQUIRE(code != MAP_FAILED);
        const uintptr_t base = reinterpret_cast<uintptr_t>(code);
        const uintptr_t aligned = (base + two_mib - 1) & ~static_cast<uintptr_t>(two_mib - 1);
        // A range that is not 2 MiB aligned is refused.
        SX_REQUIRE(!watch.PromoteCodePages(reinterpret_cast<void*>(aligned + 4096), two_mib).ok());
        const Status promoted = watch.PromoteCodePages(reinterpret_cast<void*>(aligned), two_mib);
        if (promoted.ok()) {
            SX_REQUIRE(watch.CollapsedRangeCount() == collapsed_ranges_before + 1);
            SX_REQUIRE(watch.CollapsedByteCount() == collapsed_bytes_before + two_mib);
        } else {
            // A host that reports collapse but refuses this mapping still
            // leaves the counters alone.
            SX_REQUIRE(watch.CollapsedRangeCount() == collapsed_ranges_before);
            SX_REQUIRE(watch.CollapsedByteCount() == collapsed_bytes_before);
        }
        munmap(code, 2 * two_mib);
    }
    unsetenv("BLACKWALL_XMEM_HUGE_CODE_PAGES");
    munmap(page, kXMemPageBytes);
}
#endif

void TestRuntimeSelfTest() {
    XMemAdapterMemoryInfo adapter{};
    adapter.description = "synthetic";
    adapter.dedicated_video_memory = 8ull * 1024ull * 1024ull * 1024ull;
    XMemRuntime runtime(32ull * 1024ull * 1024ull);
    SX_REQUIRE(runtime.Initialize(adapter).ok());
    SX_REQUIRE(runtime.IsInitialized());

    std::string summary;
    const Status st = runtime.RunSelfTest(summary);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(summary.find("mode=") != std::string::npos);
    SX_REQUIRE(summary.find("page_ops=") != std::string::npos);
    SX_REQUIRE(runtime.Store().UsedPageCount() == 1);
    SX_REQUIRE(runtime.Allocator().MappedPageCount() == 0);
}

#if defined(_WIN32)
void TestI1014SharedRegistryAndWatchFreshView() {
    // Issue #1014: a second client of the registry sees the ranges the first
    // client registered, and a fresh attachment to the PID mapping sees both
    // the registry entry and the watch registration and counters.
    XMemPageRegistry& registry = SharedXMemPageRegistry();
    const size_t count_before = registry.Count();
    const uint64_t base = 0x0000010140000000ull;
    const uint64_t size = 2 * kXMemPageBytes;
    SX_REQUIRE(registry
                   .Register(base, size, kXMemPageRegistryKindHostPages, true)
                   .ok());
    SX_REQUIRE(registry.Count() == count_before + 1);

    XMemPageRegistry second_client;
    SX_REQUIRE(second_client.Count() == count_before + 1);
    SX_REQUIRE(SharedXMemPageRegistryHasRangeFromFreshViewForTest(base, size));
    SX_REQUIRE(registry.Unregister(base).ok());
    SX_REQUIRE(second_client.Count() == count_before);

    const uint64_t pages_base = 0x0000010141000000ull;
    const std::vector<XMemPfn> frames{11, 22, 33};
    SX_REQUIRE(second_client
                   .RegisterPages(pages_base, 3 * kXMemPageBytes, frames, kXMemPageBytes,
                                  kXMemPageRegistryKindHostPages, true)
                   .ok());
    SX_REQUIRE(registry.PageFrame(pages_base + kXMemPageBytes) == 22);
    SX_REQUIRE(second_client.PageFrame(pages_base + 2 * kXMemPageBytes) == 33);
    SX_REQUIRE(registry.Unregister(pages_base).ok());

    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    const uint64_t watch_base = 0x0000010142000000ull;
    const uint64_t watch_size = 2 * kXMemPageBytes;
    const size_t registered_before = watch.RegisteredRangeCount();
    SX_REQUIRE(watch.RegisterRange(watch_base, watch_size).ok());
    XMemDirtyWatchSharedView view = ReadXMemDirtyWatchSharedViewForTest();
    SX_REQUIRE(view.registered_ranges == registered_before + 1);

    void* block = VirtualAlloc(nullptr, kXMemPageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    SX_REQUIRE(block != nullptr);
    const uint64_t protected_before = watch.ProtectedRangeCount();
    const uint64_t bytes_before = watch.WatchedByteCount();
    const uint64_t token = 0x0000010140000001ull;
    SX_REQUIRE(watch.Watch(block, kXMemPageBytes, token, 5).ok());
    view = ReadXMemDirtyWatchSharedViewForTest();
    SX_REQUIRE(view.protected_ranges == protected_before + 1);
    SX_REQUIRE(view.watched_bytes == bytes_before + kXMemPageBytes);
    SX_REQUIRE(view.watched_pages >= 1);
    watch.Unwatch(block, kXMemPageBytes);
    VirtualFree(block, 0, MEM_RELEASE);
    watch.UnregisterRange(watch_base, watch_size);
    SX_REQUIRE(watch.RegisteredRangeCount() == registered_before);
}
#endif

void TestRuntimeIsOptIn() {
    // Class B switch: off by default on every host, so a normal boot never
    // builds the engine.
    EmulatorConfig config{};
    SX_REQUIRE(!config.enable_xmem_mapping);

#if defined(_WIN32)
    // The runner holds no XMem runtime unless the switch is on, so nothing in
    // it runs during a normal boot.
    Emulator emulator(config);
    SX_REQUIRE(emulator.XMem() == nullptr);

    EmulatorConfig switched_on{};
    switched_on.enable_xmem_mapping = true;
    Emulator opted_in(switched_on);
    SX_REQUIRE(opted_in.XMem() == nullptr);  // still only created by BootPackage
#endif
}

#if defined(_WIN32)
void TestD3D12HeapPlanOnAdapter() {
    D3D12Backend backend;
    const Status init = backend.Initialize(true, false);
    SX_REQUIRE(init.ok());

    const auto& d3d = backend.AdapterInfo();
    XMemAdapterMemoryInfo info{};
    info.description = d3d.description;
    info.dedicated_video_memory = d3d.dedicated_video_memory;
    info.shared_system_memory = d3d.shared_system_memory;
    info.software = d3d.is_warp;
    // The device path carries the D3D12 UMA capability; the DXGI-only helper
    // does not, and must not invent it.
    info.uma = d3d.is_uma;
    const XMemAdapterMemoryInfo dxgi_only = QueryXMemAdapterMemoryInfo();
    SX_REQUIRE(!dxgi_only.uma);

    // Issue #767: the live existing-heaps probe caches its support answer per
    // device and opens over a committed range when the adapter reports the
    // feature. A refused range leaves the router on the shim path.
    void* device = backend.NativeDevice();
    XMemClearProcessDevice(device);
    XMemSetProcessDevice(device);
    SX_REQUIRE(XMemProcessDevice() == device);
    const XMemLiveProbeStats probe_before = XMemLiveProbeStatsSnapshot();
    XMemExistingHeapSupport support{};
    const XMemProbeOutcome support_outcome = XMemProbeExistingHeapSupport(device, &support);
    const XMemLiveProbeStats probe_after = XMemLiveProbeStatsSnapshot();
    SX_REQUIRE(probe_after.device_probes == probe_before.device_probes + 1);
    SX_REQUIRE(support_outcome == support.outcome);
    SX_REQUIRE(support_outcome == XMemProbeOutcome::Ok ||
               support_outcome == XMemProbeOutcome::Unsupported);
    XMemExistingHeapSupport cached{};
    SX_REQUIRE(XMemProbeExistingHeapSupport(device, &cached) == support_outcome);
    const XMemLiveProbeStats probe_cached = XMemLiveProbeStatsSnapshot();
    SX_REQUIRE(probe_cached.device_probes == probe_after.device_probes);
    SX_REQUIRE(probe_cached.device_cache_hits == probe_after.device_cache_hits + 1);

    void* region = VirtualAlloc(nullptr, static_cast<size_t>(kXMemClusterBytes),
                                MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    SX_REQUIRE(region != nullptr);
    {
        XMemMetrics live_metrics;
        XMemRangePolicy live_policy(live_metrics, DiscreteAdapterInfo());
        XMemGuestAllocationRouter live_router(live_policy);
        live_router.SetEnabled(true);
        live_router.SetHeapOpener(MakeXMemLiveHeapOpener());
        XMemRangeDescriptor live_range = MakeXMemGuestAllocationDescriptor(
            reinterpret_cast<uint64_t>(region), kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu);
        live_range.gpu_writes = true;
        const XMemGuestAllocationRoute live_route = live_router.Route(live_range);
        SX_REQUIRE(live_route.served.rung == XMemRung::OpenedHeap);
        const XMemLiveProbeStats after_route = XMemLiveProbeStatsSnapshot();
        SX_REQUIRE(after_route.device_probes == probe_cached.device_probes);
        if (support_outcome == XMemProbeOutcome::Ok) {
            SX_REQUIRE(live_route.action == XMemGuestRouteAction::OpenedHeap);
            SX_REQUIRE(live_route.probe_outcome == XMemProbeOutcome::Ok);
            SX_REQUIRE(live_route.placement.heap != nullptr);
            SX_REQUIRE(after_route.opens_ok == probe_cached.opens_ok + 1);
        } else {
            SX_REQUIRE(live_route.action == XMemGuestRouteAction::FellThrough);
            SX_REQUIRE(live_route.probe_outcome == XMemProbeOutcome::Unsupported);
            SX_REQUIRE(live_route.placement.heap == nullptr);
        }
        const XMemGuestAllocationRouter::Stats live_stats = live_router.GetStats();
        SX_REQUIRE(live_stats.opened_heap + live_stats.fell_through == 1);
        SX_REQUIRE(live_stats.fell_through == 1 || live_stats.probe_ok == 1);

        if (support_outcome == XMemProbeOutcome::Ok) {
            const XMemGuestAllocationRoute refused = live_router.Route(MakeXMemGuestAllocationDescriptor(
                0x0000015000000000ull, kXMemClusterBytes, XMemRangeClass::R2CpuAndGpu));
            SX_REQUIRE(refused.served.rung == XMemRung::OpenedHeap);
            SX_REQUIRE(refused.action == XMemGuestRouteAction::FellThrough);
            SX_REQUIRE(refused.probe_outcome == XMemProbeOutcome::Refused);
            SX_REQUIRE(refused.placement.heap == nullptr);
            SX_REQUIRE(live_router.GetStats().probe_refused == 1);
            const XMemLiveProbeStats after_refusal = XMemLiveProbeStatsSnapshot();
            SX_REQUIRE(after_refusal.opens_refused == after_route.opens_refused + 1);
            SX_REQUIRE(after_refusal.device_probes == probe_cached.device_probes);
        }
    }
    XMemClearProcessDevice(device);
    SX_REQUIRE(XMemProcessDevice() == nullptr);
    VirtualFree(region, 0, MEM_RELEASE);

    const XMemHeapPlan plan = SelectXMemHeapPlan(info);
    std::string detail;
    const Status st = backend.ValidateXMemHeapPlan(plan, kXMemClusterBytes, detail);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(detail.find("heap=" + std::string(plan.name)) != std::string::npos);
    // The plan must describe the heap that is really created, so the printed
    // D3D12 properties are checked against the selected kind.
    switch (plan.kind) {
        case XMemHeapKind::CustomUma:
            // D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0
            SX_REQUIRE(detail.find("type=4 cpu=3 pool=1") != std::string::npos);
            break;
        case XMemHeapKind::Upload:
            SX_REQUIRE(detail.find("type=2 ") != std::string::npos);
            break;
        case XMemHeapKind::Default:
        default:
            // D3D12_HEAP_TYPE_DEFAULT
            SX_REQUIRE(detail.find("type=1 ") != std::string::npos);
            break;
    }
}
#endif

#if defined(_WIN32)
void TestI1065DemoteClusterViewRollbackPreservesDirtyWatch() {
    // Issue #1065: a failed partial demote rolls the 2 MiB cluster view back;
    // the dirty watches suspended for the demote come back exactly as they
    // were, including the dirty pages that were pending before it.
    if (!XMemVirtualAllocator::TwoMiBViewSupported()) {
        return;
    }
    XMemSectionOptions options;
    options.dirty_page_tracking = true;
    XMemPhysicalPageStore store(4ull * kXMemClusterBytes, options);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* base = nullptr;
    SX_REQUIRE(allocator
                   .Reserve(reinterpret_cast<void*>(kHint2MB), kXMemClusterBytes,
                            XMemPageSize::Page2MB, &base)
                   .ok());
    SX_REQUIRE(allocator.Commit(base, kXMemClusterBytes, XMemPageSize::Page2MB).ok());
    const size_t watched_before = store.WatchedPageCount();
    SX_REQUIRE(watched_before == kXMemClusterPages * (kXMemPageBytes / 4096));

    auto* bytes = static_cast<uint8_t*>(base);
    bytes[0] = 0x5A;
    bytes[kXMemPageBytes * 5 + 3] = 0x77;

    store.SetRefuseMapPageAtIdentityAfterForTest(3);
    const Status refused = allocator.Unmap(bytes + kXMemPageBytes, kXMemPageBytes);
    SX_REQUIRE(!refused.ok());

    const XMemMetricsSnapshot snapshot =
        metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.views_2mb == 1);
    SX_REQUIRE(store.WatchedPageCount() == watched_before);

    std::vector<XMemPfn> dirty;
    SX_REQUIRE(store.TakeDirtyPages(dirty).ok());
    SX_REQUIRE(dirty.size() == 2);

    // A write after the rollback still faults into the restored watch and is
    // reported by the next take.
    bytes[kXMemPageBytes * 2] = 0x11;
    SX_REQUIRE(store.TakeDirtyPages(dirty).ok());
    SX_REQUIRE(dirty.size() == 1);

    SX_REQUIRE(allocator.Release(base, kXMemClusterBytes).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);
}

void TestI1065SharedSingletonsAcrossModules() {
    // Issue #1065: the profiler, the release queue and the dirty-page watch
    // shards are one instance per process, not one per module. A fresh
    // attachment to each PID mapping sees the local instance, and a second
    // module loaded at runtime sees and mutates the same watch shards.
    MemoryHotspotProfiler& profiler = MemoryHotspotProfiler::Instance();
    XMemReleaseQueue& queue = XMemReleaseQueue::Instance();
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    SX_REQUIRE(ReadMemoryHotspotProfilerSharedPointerForTest() == &profiler);
    SX_REQUIRE(ReadXMemReleaseQueueSharedPointerForTest() == &queue);

    void* block = VirtualAlloc(nullptr, kXMemPageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    SX_REQUIRE(block != nullptr);
    const uint64_t local_token = 0x0000010650000001ull;
    SX_REQUIRE(watch.Watch(block, kXMemPageBytes, local_token, 1).ok());
    SX_REQUIRE(ReadXMemDirtyWatchShardsPointerForTest() != nullptr);
    watch.Unwatch(block, kXMemPageBytes);

    std::string probe_path = std::string(BLACKWALL_BINARY_DIR) +
                             "\\xmem_shared_singleton_probe.dll";
    HMODULE probe = LoadLibraryA(probe_path.c_str());
    SX_REQUIRE(probe != nullptr);
    using PointerFn = const void* (*)();
    using WatchFn = int (*)(void*, size_t, uint64_t);
    using UnwatchFn = void (*)(void*, size_t);
    auto probe_profiler =
        reinterpret_cast<PointerFn>(GetProcAddress(probe, "ProbeSharedMemoryHotspotProfiler"));
    auto probe_queue =
        reinterpret_cast<PointerFn>(GetProcAddress(probe, "ProbeSharedXMemReleaseQueue"));
    auto probe_watch =
        reinterpret_cast<WatchFn>(GetProcAddress(probe, "ProbeSharedWatchPage"));
    auto probe_unwatch =
        reinterpret_cast<UnwatchFn>(GetProcAddress(probe, "ProbeSharedUnwatchPage"));
    SX_REQUIRE(probe_profiler != nullptr);
    SX_REQUIRE(probe_queue != nullptr);
    SX_REQUIRE(probe_watch != nullptr);
    SX_REQUIRE(probe_unwatch != nullptr);
    SX_REQUIRE(probe_profiler() == &profiler);
    SX_REQUIRE(probe_queue() == &queue);

    const uint64_t token = 0x0000010650000002ull;
    SX_REQUIRE(probe_watch(block, kXMemPageBytes, token) == 1);
    SX_REQUIRE(watch.WatchedPageCountFor(token) >= 1);
    auto* view = static_cast<volatile uint8_t*>(block);
    view[0] = 0x5A;
    SX_REQUIRE(view[0] == 0x5A);
    std::vector<uint32_t> dirty;
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front() == 4242);
    probe_unwatch(block, kXMemPageBytes);
    SX_REQUIRE(watch.WatchedPageCountFor(token) == 0);
    VirtualFree(block, 0, MEM_RELEASE);
    // The probe DLL stays loaded: its vectored exception handler is registered
    // for the life of the process.
}
#endif

#if defined(__linux__)
void TestI1065LinuxSignalHandlerSafety() {
    // Issue #1065: the signal fallback installs with SA_ONSTACK and runs on an
    // alternate stack, still answers a write fault and re-arms on take.
    ForceXMemDirtyWatchSignalBackendForTest(true);
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    void* block = mmap(nullptr, kXMemPageBytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    SX_REQUIRE(block != MAP_FAILED);
    const uint64_t token = 0x0000010650000003ull;
    SX_REQUIRE(watch.Watch(block, kXMemPageBytes, token, 9).ok());

    struct sigaction action {};
    SX_REQUIRE(sigaction(SIGSEGV, nullptr, &action) == 0);
    SX_REQUIRE((action.sa_flags & SA_SIGINFO) != 0);
    SX_REQUIRE((action.sa_flags & SA_ONSTACK) != 0);
    stack_t alt_stack {};
    SX_REQUIRE(sigaltstack(nullptr, &alt_stack) == 0);
    SX_REQUIRE((alt_stack.ss_flags & SS_DISABLE) == 0);

    auto* view = static_cast<volatile uint8_t*>(block);
    view[0] = 0x5A;
    SX_REQUIRE(view[0] == 0x5A);
    std::vector<uint32_t> dirty;
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front() == 9);
    watch.Unwatch(block, kXMemPageBytes);
    munmap(block, kXMemPageBytes);
}

void TestI1065UffdPagemapScanNoStaleDirty() {
    // Issue #1065: with the userfaultfd backend a queued page-fault event can
    // arrive after PAGEMAP_SCAN re-armed the page; the next take must not leave
    // a stale dirty bit behind or report a write twice.
    ForceXMemDirtyWatchSignalBackendForTest(false);
    const XMemDirtyWatchProbe probe = XMemDirtyPageWatch::Probe();
    if (!probe.userfaultfd_async_wp || !probe.pagemap_scan) {
        return;
    }
    SX_REQUIRE(XMemDirtyPageWatch::Backend() == XMemDirtyWatchBackend::UserfaultfdAsyncWriteProtect);
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    void* block = mmap(nullptr, 2 * kXMemPageBytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    SX_REQUIRE(block != MAP_FAILED);
    const uint64_t token = 0x0000010650000004ull;
    SX_REQUIRE(watch.Watch(block, kXMemPageBytes, token, 11).ok());
    auto* view = static_cast<volatile uint8_t*>(block);
    view[0] = 0x5A;
    std::vector<uint32_t> dirty;
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front() == 11);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    dirty.clear();
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.empty());
    view[0] = 0xA5;
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front() == 11);
    watch.Unwatch(block, kXMemPageBytes);
    munmap(block, 2 * kXMemPageBytes);
}
#endif

}  // namespace

int main(int argc, char** argv) {
    std::printf("xmem mapping mode: %s\n", XMemVirtualAllocator::MappingModeName());
    RequireValidIdentityHints(kHint64K, kHint64KSecond, kHint2MB);
    const struct {
        const char* name;
        void (*run)();
    } tests[] = {
        {"physical-page-store", TestPhysicalPageStore},
        {"free-frame-count", TestFreeFrameCountIsAllocatable},
        {"duplicate-free", TestDuplicateFreeIsRejected},
        {"concurrent-copy", TestConcurrentCopyAndClusterRelease},
        {"reserve-hint", TestReserveHintContracts},
        {"identity-allocator", TestIdentityAllocator},
        {"frame-alias-mapping", TestFrameAliasMapping},
        {"committed-frame-alias", TestCommittedFrameAliasReleasesOnLastView},
        {"frame-alias-copy-fallback", TestFrameAliasCopyFallback},
        {"unmap-returns-frames", TestUnmapReturnsCommittedFrames},
        {"decommit-bounds", TestDecommitStaysInsideReservation},
        {"unmap-bounds", TestUnmapStaysInsideReservation},
        {"release-interior-address", TestReleaseByInteriorAddress},
        {"failed-map-rollback", TestFailedMapRollsBackBindings},
        {"frames-to-free", TestFramesToFree},
        {"hintless-2mb-reservation", TestHintless2MBReservationIsCommittable},
        {"twomib-cluster-view", TestTwoMiBClusterView},
        {"twomib-cluster-describe-span", TestTwoMiBClusterDescribeSpan},
        {"destructor-split-cluster-placeholders", TestDestructorReleasesSplitClusterPlaceholders},
        {"nested-page-registry-ranges", TestNestedPageRegistryRanges},
#if defined(__linux__)
        {"hintless-arena-blocked", TestHintlessReservationEscapesBlockedArena},
#endif
        {"reservation-modes", TestReservationModesAndCopyFallback},
        {"destructor-teardown", TestDestructorReturnsOwnedFrames},
        {"destructor-copies-fallback", TestDestructorCopiesFallbackPagesToStore},
        {"destructor-refused-copy-failure", TestDestructorRecordsRefusedCopyFailure},
        {"destructor-exact-path-unchanged", TestDestructorLeavesExactHostVaPathUnchanged},
        {"metrics-frames", TestMetricsFrames},
        {"heap-plan-selection", TestHeapPlanSelection},
        {"rung-table-discrete", TestRungTableOnDiscreteAdapter},
        {"rung-table-integrated", TestRungTableOnIntegratedAdapter},
        {"predicate-clauses", TestPredicateClauses},
        {"refusal-is-visible", TestRefusalIsVisible},
        {"copy-bytes-by-class", TestCopyBytesByClass},
        {"runtime-range-policy", TestRuntimeRangePolicy},
        {"guest-route-switch", TestGuestRouteSwitch},
        {"guest-route-switch-off", TestGuestRouteSwitchOff},
        {"guest-route-opened-heap", TestGuestRouteOpenedHeap},
        {"guest-route-staging-copy", TestGuestRouteStagingCopy},
        {"guest-route-probe-outcomes", TestGuestRouteProbeOutcomes},
        {"guest-route-live-opener-no-device", TestGuestRouteLiveOpenerWithoutDevice},
        {"guest-route-runtime-owned", TestGuestRouteRuntimeOwned},
        {"guest-route-placement-every-rung", TestGuestRoutePlacementOnEveryRung},
        {"guest-route-descriptor-options", TestGuestRouteDescriptorOptions},
        {"guest-route-armed-watch", TestGuestRouteArmedWatch},
        {"guest-route-protection-counters", TestGuestRouteProtectionCounters},
        {"dirty-watch-protection-counters", TestDirtyWatchProtectionCounters},
#if defined(__linux__)
        {"linux-dirty-watch-backend", TestLinuxDirtyWatchBackendAndFallback},
#endif
        {"runtime-selftest", TestRuntimeSelfTest},
#if defined(_WIN32)
        {"i1014-shared-registry-and-watch", TestI1014SharedRegistryAndWatchFreshView},
        {"i1065-demote-rollback-dirty-watch", TestI1065DemoteClusterViewRollbackPreservesDirtyWatch},
        {"i1065-shared-singletons-across-modules", TestI1065SharedSingletonsAcrossModules},
#endif
#if defined(__linux__)
        {"i1065-linux-signal-handler-safety", TestI1065LinuxSignalHandlerSafety},
        {"i1065-uffd-pagemap-scan-no-stale-dirty", TestI1065UffdPagemapScanNoStaleDirty},
#endif
        {"runtime-is-opt-in", TestRuntimeIsOptIn},
#if defined(_WIN32)
        {"d3d12-heap-plan-on-adapter", TestD3D12HeapPlanOnAdapter},
#endif
    };
    if (argc > 1) {
        // Run one test by name, so a single regression can be checked alone.
        for (const auto& test : tests) {
            if (std::strcmp(argv[1], test.name) == 0) {
                test.run();
                std::printf("%s passed\n", test.name);
                return 0;
            }
        }
        std::fprintf(stderr, "unknown test: %s\n", argv[1]);
        return 2;
    }
    for (const auto& test : tests) {
        test.run();
    }
    std::printf("xmem mapping tests passed\n");
    return 0;
}
