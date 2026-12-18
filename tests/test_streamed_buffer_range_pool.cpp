// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #685: the streamed buffer range pool. Device-free: slabs are created
// and released through callbacks, so no GPU device and no host API sit behind
// any of it.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <vector>

#include "blackwall/gpu/streamed_buffer_range_pool.h"

namespace {

using blackwall::gpu::StreamedBufferPoolConfig;
using blackwall::gpu::StreamedBufferRange;
using blackwall::gpu::StreamedBufferRangePool;
using blackwall::gpu::StreamedBufferSlabHandle;
using blackwall::StatusCode;

// A slab factory that hands out contiguous host memory as a fake GPU VA slab.
// The i-th slab gets gpu_va = base + i * slab_size and size_bytes = slab_size.
struct FakeFabric {
    uint64_t slab_size = 4ull * 1024ull * 1024ull;
    uint64_t base = 0x100000000ull;  // 4 GiB, well clear of the low 4 GiB.
    uint64_t next_id = 1;
    uint64_t creations = 0;
    uint64_t destructions = 0;
    std::vector<StreamedBufferSlabHandle> slabs;

    bool Create(uint64_t slab_id, StreamedBufferSlabHandle& out) {
        creations++;
        out.resource = reinterpret_cast<void*>(
            static_cast<uintptr_t>(base) +
            static_cast<uintptr_t>((slab_id - 1) * slab_size));
        out.gpu_va = base + (slab_id - 1) * slab_size;
        out.size_bytes = slab_size;
        slabs.push_back(out);
        return true;
    }

    void Destroy(const StreamedBufferSlabHandle& /*h*/) {
        destructions++;
    }
};

StreamedBufferPoolConfig MakeConfig(FakeFabric& fab, size_t max_slabs = 0) {
    StreamedBufferPoolConfig c;
    c.slab_size_bytes = fab.slab_size;
    c.default_alignment = 256;
    c.max_slabs = max_slabs;
    c.create_slab = [&fab](uint64_t id, StreamedBufferSlabHandle& out) {
        return fab.Create(id, out);
    };
    c.destroy_slab = [&fab](const StreamedBufferSlabHandle& h) {
        fab.Destroy(h);
    };
    return c;
}

void TestAlignmentAndGpuVa() {
    FakeFabric fab;
    StreamedBufferRangePool pool(MakeConfig(fab));

    // Explicit alignment 4096 on a fresh slab: offset must be a multiple of
    // 4096, and gpu_va == slab.gpu_va + offset.
    StreamedBufferRange r2;
    SX_REQUIRE(pool.Allocate(4096, 4096, r2).ok());
    SX_REQUIRE(r2.valid());
    SX_REQUIRE(r2.slab_id == 1);
    SX_REQUIRE(r2.offset == 0);
    SX_REQUIRE(r2.offset % 4096 == 0);
    SX_REQUIRE(r2.gpu_va == fab.base + r2.offset);
    SX_REQUIRE(r2.size_bytes == 4096);
    SX_REQUIRE(r2.resource != nullptr);

    // Default alignment 256 after a live block: first-fit aligns the free
    // extent's base up to 256.
    StreamedBufferRange r;
    SX_REQUIRE(pool.Allocate(1024, 256, r).ok());
    SX_REQUIRE(r.valid());
    SX_REQUIRE(r.slab_id == 1);
    SX_REQUIRE(r.offset % 256 == 0);
    SX_REQUIRE(r.gpu_va == fab.base + r.offset);
    SX_REQUIRE(r.size_bytes == 1024);
    SX_REQUIRE(r.resource != nullptr);

    // Non-power-of-two alignment is refused.
    StreamedBufferRange r3;
    SX_REQUIRE(!pool.Allocate(1024, 300, r3).ok());
    SX_REQUIRE(!r3.valid());

    // Zero size is refused.
    StreamedBufferRange r4;
    SX_REQUIRE(!pool.Allocate(0, 256, r4).ok());
    SX_REQUIRE(!r4.valid());

    // A request larger than a slab is refused.
    StreamedBufferRange r5;
    SX_REQUIRE(!pool.Allocate(fab.slab_size + 1, 256, r5).ok());
    SX_REQUIRE(!r5.valid());
}

void TestNonOverlappingAndFirstFit() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab));

    // Carve the slab into several ranges; none may overlap another.
    StreamedBufferRange a, b, c, d;
    SX_REQUIRE(pool.Allocate(256, 256, a).ok());
    SX_REQUIRE(pool.Allocate(512, 256, b).ok());
    SX_REQUIRE(pool.Allocate(128, 256, c).ok());
    SX_REQUIRE(pool.Allocate(64, 256, d).ok());

    auto contains_overlap = [](const StreamedBufferRange& x,
                               const StreamedBufferRange& y) {
        return !(x.offset + x.size_bytes <= y.offset ||
                 y.offset + y.size_bytes <= x.offset);
    };
    SX_REQUIRE(!contains_overlap(a, b));
    SX_REQUIRE(!contains_overlap(a, c));
    SX_REQUIRE(!contains_overlap(a, d));
    SX_REQUIRE(!contains_overlap(b, c));
    SX_REQUIRE(!contains_overlap(b, d));
    SX_REQUIRE(!contains_overlap(c, d));

    // gpu_va == slab.gpu_va + offset for every range.
    SX_REQUIRE(a.gpu_va == fab.base + a.offset);
    SX_REQUIRE(b.gpu_va == fab.base + b.offset);
    SX_REQUIRE(c.gpu_va == fab.base + c.offset);
    SX_REQUIRE(d.gpu_va == fab.base + d.offset);
}

void TestFreeAndCoalescing() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab));

    StreamedBufferRange a, b, c;
    SX_REQUIRE(pool.Allocate(256, 256, a).ok());
    SX_REQUIRE(pool.Allocate(512, 256, b).ok());
    SX_REQUIRE(pool.Allocate(256, 256, c).ok());

    // Free the middle one: it becomes a hole between two live blocks.
    SX_REQUIRE(pool.Free(b).ok());

    // A 512-byte request fits into b's freed hole, reusing it.
    StreamedBufferRange e;
    SX_REQUIRE(pool.Allocate(512, 256, e).ok());
    SX_REQUIRE(e.valid());
    SX_REQUIRE(e.offset == b.offset);
    SX_REQUIRE(e.size_bytes == b.size_bytes);

    // Free a then e: they are adjacent (a is [0, 256), e is [256, 768)), so
    // they coalesce into one extent [0, 768).
    SX_REQUIRE(pool.Free(a).ok());
    SX_REQUIRE(pool.Free(e).ok());
    SX_REQUIRE(!pool.Free(e).ok());

    // Free c: [768, 1024) adjoins the [0, 768) extent, so the whole slab
    // coalesces into one free extent ([1024, 4096) was already free).
    SX_REQUIRE(pool.Free(c).ok());

    // Now the whole slab is free and coalesced into one extent: a full-slab
    // request fits.
    StreamedBufferRange f;
    SX_REQUIRE(pool.Allocate(4096, 256, f).ok());
    SX_REQUIRE(f.valid());
    SX_REQUIRE(f.offset == 0);
    SX_REQUIRE(f.size_bytes == 4096);
}

void TestOutOfBoundsAndDoubleFree() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab));

    StreamedBufferRange a;
    SX_REQUIRE(pool.Allocate(256, 256, a).ok());

    // A range whose slab id is unknown is refused.
    StreamedBufferRange bad_slab = a;
    bad_slab.slab_id = 999;
    SX_REQUIRE(!pool.Free(bad_slab).ok());

    // A range whose offset+size runs past the slab is refused (overflow safe).
    StreamedBufferRange oob = a;
    oob.offset = 4096;
    oob.size_bytes = 1;
    SX_REQUIRE(!pool.Free(oob).ok());

    // A range that was never allocated at its offset is refused.
    StreamedBufferRange never = a;
    never.offset = 9999;
    never.size_bytes = 4;
    SX_REQUIRE(!pool.Free(never).ok());

    // Double-free of a live range after it is already free is refused.
    SX_REQUIRE(pool.Free(a).ok());
    SX_REQUIRE(!pool.Free(a).ok());
}

void TestFenceDeferredRetirement() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab, 1));

    // Fill the first 3072 bytes, leaving [3072, 4096) free.
    StreamedBufferRange a, b, c;
    SX_REQUIRE(pool.Allocate(1024, 256, a).ok());
    SX_REQUIRE(pool.Allocate(1024, 256, b).ok());
    SX_REQUIRE(pool.Allocate(1024, 256, c).ok());

    // Free a at fence 10 while the completed fence is 0: a retires instead of
    // returning to the free list. A 1024-byte request still succeeds from the
    // free remainder at [3072, 4096), not from retired a.
    SX_REQUIRE(pool.Free(a, 10).ok());
    StreamedBufferRange e;
    SX_REQUIRE(pool.Allocate(1024, 256, e).ok());
    SX_REQUIRE(e.valid());
    SX_REQUIRE(e.offset != a.offset);

    // Advance the completed fence to 10: a's retirement returns as a free hole
    // at [0, 1024).
    pool.RetireCompleted(10);
    StreamedBufferRange f;
    SX_REQUIRE(pool.Allocate(1024, 256, f).ok());
    SX_REQUIRE(f.valid());
    SX_REQUIRE(f.offset == a.offset);

    // The slab is now full again: a fresh 1024-byte request is refused (the
    // slab ceiling of one blocks a new slab).
    StreamedBufferRange g;
    SX_REQUIRE(!pool.Allocate(1024, 256, g).ok());
    SX_REQUIRE(!g.valid());

    // Fence-deferred retirement: free f at fence 20. It retires and stays
    // unavailable until the completed fence reaches 20.
    SX_REQUIRE(pool.Free(f, 20).ok());
    pool.RetireCompleted(15);
    StreamedBufferRange h;
    SX_REQUIRE(!pool.Allocate(1024, 256, h).ok());
    SX_REQUIRE(!h.valid());

    // Advance to 20: f's retirement returns and the request succeeds.
    pool.RetireCompleted(20);
    StreamedBufferRange i;
    SX_REQUIRE(pool.Allocate(1024, 256, i).ok());
    SX_REQUIRE(i.valid());
}

void TestReuseCounts() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab));

    StreamedBufferRange a, b;
    SX_REQUIRE(pool.Allocate(256, 256, a).ok());
    SX_REQUIRE(pool.Allocate(256, 256, b).ok());

    SX_REQUIRE(pool.Free(a).ok());
    SX_REQUIRE(pool.Free(b).ok());

    // Re-allocating from a freed hole is a reuse.
    StreamedBufferRange c;
    SX_REQUIRE(pool.Allocate(256, 256, c).ok());
    SX_REQUIRE(pool.Stats().reuse_count >= 1);
}

void TestSlabExhaustion() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab, 1));

    // Fill the slab.
    std::vector<StreamedBufferRange> ranges;
    for (int i = 0; i < 16; i++) {
        StreamedBufferRange r;
        SX_REQUIRE(pool.Allocate(256, 256, r).ok());
        ranges.push_back(r);
    }

    // Slab ceiling reached: no second slab may be created.
    StreamedBufferRange extra;
    SX_REQUIRE(!pool.Allocate(256, 256, extra).ok());
    SX_REQUIRE(!extra.valid());
    SX_REQUIRE(fab.creations == 1);
}

void TestStats() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab));

    StreamedBufferRange a;
    SX_REQUIRE(pool.Allocate(1024, 256, a).ok());

    auto s = pool.Stats();
    SX_REQUIRE(s.slab_count == 1);
    SX_REQUIRE(s.live_bytes == 1024);
    SX_REQUIRE(s.free_bytes == 4096 - 1024);
    SX_REQUIRE(s.allocation_count == 1);
    SX_REQUIRE(s.failed_allocations == 0);
}

}  // namespace

int main() {
    TestAlignmentAndGpuVa();
    TestNonOverlappingAndFirstFit();
    TestFreeAndCoalescing();
    TestOutOfBoundsAndDoubleFree();
    TestFenceDeferredRetirement();
    TestReuseCounts();
    TestSlabExhaustion();
    TestStats();
    std::printf("test_streamed_buffer_range_pool: ok\n");
    return 0;
}
