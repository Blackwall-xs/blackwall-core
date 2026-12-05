// N4 - XMem mapping engine tests. Synthetic addresses and pages only; no game data.
#include "sx_check.h"

#include <string>
#include <vector>

#include "blackwall/kernel/xmem_mapping.h"

namespace {

using namespace blackwall;

void TestPhysicalPageStore() {
    // Four 2 MiB clusters: 128 x 64 KiB frames, with PFN 0 reserved.
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull);
    SX_REQUIRE(store.ClusterCount() == 4);
    SX_REQUIRE(store.CapacityPages() == 4 * kXMemClusterPages);
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(store.FreePageCount() == store.CapacityPages() - 1);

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
}

void TestIdentityAllocator() {
    XMemPhysicalPageStore store(16ull * 1024ull * 1024ull);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    // Explicit game VA. The host address returned must be the same value.
    void* hint = reinterpret_cast<void*>(0x0000012000000000ull);
    void* base = nullptr;
    Status st = allocator.Reserve(hint, static_cast<size_t>(kXMemClusterBytes), XMemPageSize::Page2MB, &base);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(base != nullptr);
    SX_REQUIRE(reinterpret_cast<uintptr_t>(base) == reinterpret_cast<uintptr_t>(hint));

    st = allocator.Commit(base, static_cast<size_t>(kXMemClusterBytes), XMemPageSize::Page2MB);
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
    st = allocator.Reserve(nullptr, static_cast<size_t>(2 * kXMemPageBytes), XMemPageSize::Page64KB, &second);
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

    // Decommit frees the PFNs and keeps the reservation for a later commit.
    SX_REQUIRE(allocator.Decommit(base, static_cast<size_t>(kXMemClusterBytes)).ok());
    SX_REQUIRE(allocator.MappedPageCount() == 0);
    SX_REQUIRE(store.UsedPageCount() == 1);
    SX_REQUIRE(allocator.Commit(base, static_cast<size_t>(kXMemClusterBytes), XMemPageSize::Page2MB).ok());
    SX_REQUIRE(allocator.Release(base, static_cast<size_t>(kXMemClusterBytes)).ok());
    SX_REQUIRE(store.UsedPageCount() == 1);

    // Misaligned and out-of-range requests are refused.
    void* bad = nullptr;
    SX_REQUIRE(allocator.Reserve(nullptr, 100, XMemPageSize::Page64KB, &bad).ok());
    SX_REQUIRE(reinterpret_cast<uintptr_t>(bad) % kXMemPageBytes == 0);
    SX_REQUIRE(!allocator.Commit(reinterpret_cast<void*>(0x1234), kXMemPageBytes, XMemPageSize::Page64KB).ok());

    const XMemMetricsSnapshot snapshot =
        metrics.Snapshot(allocator.MappedPageCount(), store.UsedPageCount());
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Reserve)].count >= 2);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Commit)].count >= 2);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Map)].count >= 1);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Scatter)].count >= 1);
    SX_REQUIRE(snapshot.ops[static_cast<size_t>(XMemPageOp::Unmap)].count >= 2);
    SX_REQUIRE(snapshot.page_ops >= 9);
    SX_REQUIRE(snapshot.page_op_max_ns >= snapshot.ops[0].max_ns);
}

void TestMetricsFrames() {
    XMemMetrics metrics;
    metrics.Record(XMemPageOp::Map, 1000);
    metrics.RecordCopiedBytes(4096);
    metrics.BeginFrame();
    metrics.EndFrame();
    metrics.RecordCopiedBytes(8192);
    metrics.Record(XMemPageOp::Unmap, 2000);
    metrics.EndFrame();

    const XMemMetricsSnapshot snapshot = metrics.Snapshot(1, 1);
    SX_REQUIRE(snapshot.page_ops == 2);
    SX_REQUIRE(snapshot.bytes_copied_total == 12288);
    SX_REQUIRE(snapshot.bytes_copied_frame == 8192);
    SX_REQUIRE(snapshot.frames == 2);

    metrics.BeginFrame();
    const XMemMetricsSnapshot rolled = metrics.Snapshot(1, 1);
    SX_REQUIRE(rolled.bytes_copied_frame == 0);
    SX_REQUIRE(rolled.bytes_copied_total == 12288);
}

}  // namespace

int main() {
    TestPhysicalPageStore();
    TestIdentityAllocator();
    TestMetricsFrames();
    return 0;
}
