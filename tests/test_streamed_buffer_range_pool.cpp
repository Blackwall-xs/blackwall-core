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

// Alignment on a non-fresh slab: free a middle block, then allocate with a
// larger alignment than the freed hole's base, so the carve splits a head
// prefix and hands back an offset aligned to the requested alignment inside
// the hole, with gpu_va = slab.gpu_va + offset.
void TestNonFreshSlabAlignment() {
    FakeFabric fab;
    fab.slab_size = 4096;
    // One slab only: forces reuse of freed holes instead of opening new slabs.
    StreamedBufferRangePool pool(MakeConfig(fab, 1));

    // Pack the slab so freeing b leaves a hole whose base (256) is not
    // aligned to the request alignment (512), exercising a head-prefix split.
    StreamedBufferRange a, b, c;
    SX_REQUIRE(pool.Allocate(256, 256, a).ok());   // [0, 256)
    SX_REQUIRE(pool.Allocate(768, 256, b).ok());    // [256, 1024)
    SX_REQUIRE(pool.Allocate(3072, 256, c).ok());   // [1024, 4096), slab full
    SX_REQUIRE(a.offset == 0);
    SX_REQUIRE(b.offset == 256);
    SX_REQUIRE(c.offset == 1024);

    // Free b: [256, 1024) becomes a hole, base 256 not 512-aligned.
    SX_REQUIRE(pool.Free(b).ok());

    // A 512-aligned 256-byte request cannot start at 256; its aligned base is
    // 512, inside the hole, so the carve lands at 512 and splits off a head
    // prefix [256, 512), leaving tail [768, 1024).
    // The size is rounded up to the 512-byte alignment: [512, 1024).
    StreamedBufferRange d;
    SX_REQUIRE(pool.Allocate(256, 512, d).ok());
    SX_REQUIRE(d.valid());
    SX_REQUIRE(d.offset == 512);
    SX_REQUIRE(d.offset % 512 == 0);
    SX_REQUIRE(d.gpu_va == fab.base + d.offset);
    SX_REQUIRE(d.size_bytes == 512);

    // The head prefix [256, 512) is still free: a 256-byte request at 256
    // alignment carves from 256 (aligned to 256), reusing the head, and
    // consumes it entirely.
    StreamedBufferRange e;
    SX_REQUIRE(pool.Allocate(256, 256, e).ok());
    SX_REQUIRE(e.valid());
    SX_REQUIRE(e.offset == 256);
    SX_REQUIRE(e.size_bytes == 256);

    // Nothing is left between d and c: the slab is now full.
    StreamedBufferRange g;
    SX_REQUIRE(!pool.Allocate(64, 256, g).ok());
    SX_REQUIRE(!g.valid());
}

// AlignUp overflow: a size so close to UINT64_MAX that rounding up overflows.
void TestAlignUpOverflow() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab));

    // 2^64 - 255 rounded up to 256 is 2^64, which overflows uint64_t.
    StreamedBufferRange o;
    SX_REQUIRE(!pool.Allocate(UINT64_C(18446744073709551441), 256, o).ok());
    SX_REQUIRE(!o.valid());
    SX_REQUIRE(pool.Stats().failed_allocations == 1);
}

// Free with offset + size overflowing uint64_t is refused before any slab
// lookup (fail-closed, no use after erase).
void TestFreeUint64Overflow() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab));

    StreamedBufferRange a;
    SX_REQUIRE(pool.Allocate(256, 256, a).ok());

    StreamedBufferRange ovf = a;
    ovf.offset = UINT64_C(18446744073709551615);  // UINT64_MAX
    ovf.size_bytes = 1;
    SX_REQUIRE(!pool.Free(ovf).ok());

    ovf = a;
    ovf.offset = UINT64_MAX - 100;
    ovf.size_bytes = 200;
    SX_REQUIRE(!pool.Free(ovf).ok());

    // a itself is still live: freeing it normally still works.
    SX_REQUIRE(pool.Free(a).ok());
}

// Multi-slab allocation with per-slab GPU VA: each new slab gets its own
// gpu_va base, and ranges handed out of different slabs carry their slab's
// gpu_va + offset, never colliding across slabs.
void TestMultiSlabPerSlabGpuVa() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab, 2));

    StreamedBufferRange a, b;
    SX_REQUIRE(pool.Allocate(4096, 256, a).ok());   // slab 1, full
    SX_REQUIRE(pool.Allocate(4096, 256, b).ok());   // slab 2, full

    SX_REQUIRE(a.slab_id == 1);
    SX_REQUIRE(b.slab_id == 2);
    SX_REQUIRE(a.gpu_va == fab.base + a.offset);
    SX_REQUIRE(b.gpu_va == fab.base + fab.slab_size + b.offset);
    SX_REQUIRE(a.gpu_va != b.gpu_va);
    SX_REQUIRE(a.resource != b.resource);
    SX_REQUIRE(a.offset == 0);
    SX_REQUIRE(b.offset == 0);
    SX_REQUIRE(a.size_bytes == 4096);
    SX_REQUIRE(b.size_bytes == 4096);
}

// create_slab refusal: a factory that returns false fails the allocation
// closed and creates no slab.
void TestCreateSlabRefusal() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferPoolConfig c = MakeConfig(fab);
    c.max_slabs = 2;
    int creations = 0;
    bool refused = false;
    c.create_slab = [&fab, &creations, &refused](uint64_t id, StreamedBufferSlabHandle& out) {
        creations++;
        if (creations > 1) {
            refused = true;
            return false;
        }
        return fab.Create(id, out);
    };

    {
        StreamedBufferRangePool pool(c);
        StreamedBufferRange first;
        SX_REQUIRE(pool.Allocate(4096, 256, first).ok());  // slab 1, full

        // Second slab: factory refuses (slab 1 is full, so a new slab is needed).
        StreamedBufferRange second;
        SX_REQUIRE(!pool.Allocate(256, 256, second).ok());
        SX_REQUIRE(!second.valid());
        SX_REQUIRE(refused);
        // One successful creation (slab 1) plus one refused attempt (slab 2).
        SX_REQUIRE(creations == 2);
        SX_REQUIRE(pool.Stats().slab_count == 1);
        SX_REQUIRE(pool.Stats().failed_allocations == 1);
        // Factory refusal returns no handle, so nothing is destroyed yet.
        SX_REQUIRE(fab.destructions == 0);
    }
    // Teardown destroys the one slab that was kept, exactly once.
    SX_REQUIRE(fab.destructions == 1);
}

// Boundary: a range whose offset + size_bytes == slab_size is valid; one byte
// past is refused. Also a zero-size Free and an invalid (default) Free are
// refused.
void TestBoundaryAndOverflow() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab));

    StreamedBufferRange a;
    SX_REQUIRE(pool.Allocate(4096, 256, a).ok());  // exactly the whole slab
    SX_REQUIRE(a.offset == 0);
    SX_REQUIRE(a.size_bytes == 4096);
    SX_REQUIRE(a.offset + a.size_bytes == fab.slab_size);

    // Free at the exact slab end is fine (it was live).
    SX_REQUIRE(pool.Free(a).ok());

    // One byte past the slab end is refused (overflow-safe).
    StreamedBufferRange oob = a;
    oob.offset = 4096;
    oob.size_bytes = 1;
    SX_REQUIRE(!pool.Free(oob).ok());

    // Default-constructed (invalid) range is refused.
    StreamedBufferRange empty;
    SX_REQUIRE(!pool.Free(empty).ok());

    // Zero-size Free is refused.
    StreamedBufferRange zer = a;
    zer.size_bytes = 0;
    SX_REQUIRE(!pool.Free(zer).ok());
}

// Carve head/tail regression (Issue #717): freeing two ranges leaves a hole
// and a tail, and a 512-aligned carve inside the hole must split it into a
// head and a tail built from the copied extent. A stale reference used after
// erase lost the head [256, 512) and handed out [1536, 1792) twice.
void TestCarveOverlapRegression() {
    FakeFabric fab;
    fab.slab_size = 4096;
    StreamedBufferRangePool pool(MakeConfig(fab, 1));

    StreamedBufferRange a, b, c, d;
    SX_REQUIRE(pool.Allocate(256, 256, a).ok());   // [0, 256)
    SX_REQUIRE(pool.Allocate(1024, 256, b).ok());  // [256, 1280)
    SX_REQUIRE(pool.Allocate(256, 256, c).ok());   // [1280, 1536)
    SX_REQUIRE(pool.Allocate(2560, 256, d).ok());  // [1536, 4096)
    SX_REQUIRE(a.offset == 0);
    SX_REQUIRE(b.offset == 256);
    SX_REQUIRE(c.offset == 1280);
    SX_REQUIRE(d.offset == 1536);

    SX_REQUIRE(pool.Free(b).ok());
    SX_REQUIRE(pool.Free(d).ok());

    // The carve starts at 512 inside the freed hole [256, 1280) and its size
    // is rounded up to 512, so [512, 1024) is carved and both the head
    // [256, 512) and the tail [1024, 1280) stay free.
    StreamedBufferRange e;
    SX_REQUIRE(pool.Allocate(256, 512, e).ok());
    SX_REQUIRE(e.valid());
    SX_REQUIRE(e.offset == 512);
    SX_REQUIRE(e.size_bytes == 512);

    // The head extent [256, 512) must still be there and be handed out first.
    StreamedBufferRange f;
    SX_REQUIRE(pool.Allocate(256, 256, f).ok());
    SX_REQUIRE(f.offset == 256);
    SX_REQUIRE(f.size_bytes == 256);

    // Fill the rest of the slab: every live range must be distinct and
    // non-overlapping, and the free bytes must end at zero.
    std::vector<StreamedBufferRange> live = {a, c, e, f};
    auto overlaps = [](const StreamedBufferRange& x,
                       const StreamedBufferRange& y) {
        return !(x.offset + x.size_bytes <= y.offset ||
                 y.offset + y.size_bytes <= x.offset);
    };
    int extra = 0;
    for (;;) {
        StreamedBufferRange r;
        if (!pool.Allocate(256, 256, r).ok()) {
            break;
        }
        for (const StreamedBufferRange& l : live) {
            SX_REQUIRE(!overlaps(l, r));
        }
        live.push_back(r);
        extra++;
        SX_REQUIRE(extra <= 16);
    }
    // a(256) + c(256) + e(512) + f(256) = 1280 live, 2816 free = 11 * 256.
    SX_REQUIRE(extra == 11);
    uint64_t live_total = 0;
    for (const StreamedBufferRange& l : live) {
        live_total += l.size_bytes;
    }
    SX_REQUIRE(live_total == 4096);
    auto s = pool.Stats();
    SX_REQUIRE(s.slab_count == 1);
    SX_REQUIRE(s.live_bytes == 4096);
    SX_REQUIRE(s.free_bytes == 0);
    SX_REQUIRE(s.failed_allocations == 1);
}

// Oversized handle: create_slab returns an 8192-byte handle while the config
// says 4096. The handle is kept as given: the fresh extent spans 8192, Free
// accepts a range past the config size but inside the handle, and destroy_slab
// receives the original 8192.
void TestSlabHandleOversized() {
    StreamedBufferPoolConfig c;
    c.slab_size_bytes = 4096;
    c.default_alignment = 256;
    std::vector<uint64_t> destroyed_sizes;
    uint64_t creations = 0;
    c.create_slab = [&creations](uint64_t id, StreamedBufferSlabHandle& out) {
        creations++;
        out.resource =
            reinterpret_cast<void*>(static_cast<uintptr_t>(0x200000000ull));
        out.gpu_va = 0x200000000ull + (id - 1) * 8192;
        out.size_bytes = 8192;
        return true;
    };
    c.destroy_slab = [&destroyed_sizes](const StreamedBufferSlabHandle& h) {
        destroyed_sizes.push_back(h.size_bytes);
    };
    {
        StreamedBufferRangePool pool(c);
        std::vector<StreamedBufferRange> ranges;
        for (int i = 0; i < 32; i++) {
            StreamedBufferRange r;
            SX_REQUIRE(pool.Allocate(256, 256, r).ok());
            SX_REQUIRE(r.slab_id == 1);
            SX_REQUIRE(r.offset == static_cast<uint64_t>(i) * 256);
            ranges.push_back(r);
        }
        SX_REQUIRE(creations == 1);
        auto s = pool.Stats();
        SX_REQUIRE(s.slab_count == 1);
        SX_REQUIRE(s.live_bytes == 8192);
        SX_REQUIRE(s.free_bytes == 0);
        // Range at [4096, 4352): past the config size, inside the handle.
        SX_REQUIRE(pool.Free(ranges[16]).ok());
        SX_REQUIRE(pool.Stats().live_bytes == 8192 - 256);
        SX_REQUIRE(destroyed_sizes.empty());
    }
    SX_REQUIRE(destroyed_sizes.size() == 1);
    SX_REQUIRE(destroyed_sizes[0] == 8192);
}

// Handle refusal: a null resource and an undersized handle are refused, each
// destroys the returned handle exactly once, and no slab is retained.
void TestSlabHandleRefusal() {
    // Null resource handle.
    {
        StreamedBufferPoolConfig c;
        c.slab_size_bytes = 4096;
        c.default_alignment = 256;
        std::vector<uint64_t> destroyed_sizes;
        uint64_t creations = 0;
        c.create_slab = [&creations](uint64_t, StreamedBufferSlabHandle& out) {
            creations++;
            out.resource = nullptr;
            out.gpu_va = 0x300000000ull;
            out.size_bytes = 4096;
            return true;
        };
        c.destroy_slab = [&destroyed_sizes](const StreamedBufferSlabHandle& h) {
            destroyed_sizes.push_back(h.size_bytes);
        };
        {
            StreamedBufferRangePool pool(c);
            StreamedBufferRange r;
            auto st = pool.Allocate(256, 256, r);
            SX_REQUIRE(!st.ok());
            SX_REQUIRE(st.code == StatusCode::InvalidArgument);
            SX_REQUIRE(!r.valid());
            SX_REQUIRE(creations == 1);
            SX_REQUIRE(destroyed_sizes.size() == 1);
            SX_REQUIRE(destroyed_sizes[0] == 4096);
            auto s = pool.Stats();
            SX_REQUIRE(s.slab_count == 0);
            SX_REQUIRE(s.failed_allocations == 1);
        }
        // Teardown must not destroy the refused slab a second time.
        SX_REQUIRE(destroyed_sizes.size() == 1);
    }
    // Undersized handle: refused and destroyed once; the next valid slab works.
    {
        StreamedBufferPoolConfig c;
        c.slab_size_bytes = 4096;
        c.default_alignment = 256;
        std::vector<uint64_t> destroyed_sizes;
        uint64_t creations = 0;
        c.create_slab = [&creations](uint64_t id, StreamedBufferSlabHandle& out) {
            creations++;
            out.resource =
                reinterpret_cast<void*>(static_cast<uintptr_t>(0x300000000ull));
            out.gpu_va = 0x300000000ull + id * 4096;
            out.size_bytes = (creations == 1) ? 2048 : 4096;
            return true;
        };
        c.destroy_slab = [&destroyed_sizes](const StreamedBufferSlabHandle& h) {
            destroyed_sizes.push_back(h.size_bytes);
        };
        {
            StreamedBufferRangePool pool(c);
            StreamedBufferRange first;
            auto st = pool.Allocate(256, 256, first);
            SX_REQUIRE(!st.ok());
            SX_REQUIRE(st.code == StatusCode::InvalidArgument);
            SX_REQUIRE(!first.valid());
            SX_REQUIRE(creations == 1);
            SX_REQUIRE(destroyed_sizes.size() == 1);
            SX_REQUIRE(destroyed_sizes[0] == 2048);
            SX_REQUIRE(pool.Stats().slab_count == 0);

            // No slab from the refused handle was retained: the next
            // allocation creates a fresh slab and succeeds.
            StreamedBufferRange second;
            SX_REQUIRE(pool.Allocate(256, 256, second).ok());
            SX_REQUIRE(second.valid());
            SX_REQUIRE(second.slab_id == 2);
            SX_REQUIRE(creations == 2);
            SX_REQUIRE(destroyed_sizes.size() == 1);
            SX_REQUIRE(pool.Stats().slab_count == 1);
            SX_REQUIRE(pool.Stats().failed_allocations == 1);
        }
        SX_REQUIRE(destroyed_sizes.size() == 2);
        SX_REQUIRE(destroyed_sizes[0] == 2048);
        SX_REQUIRE(destroyed_sizes[1] == 4096);
    }
}

// SlabFits overflow: with a slab at 0xFFFFFFFFFFFFF000, two 2^63 requests
// must not wrap aligned_base + size to 0 and overlap a live range.
void TestSlabFitsOverflow() {
    const uint64_t slab = UINT64_C(0xFFFFFFFFFFFFF000);
    FakeFabric fab;
    fab.slab_size = slab;
    fab.base = 0x100000000ull;
    StreamedBufferRangePool pool(MakeConfig(fab, 1));

    const uint64_t half = UINT64_C(1) << 63;
    StreamedBufferRange a;
    SX_REQUIRE(pool.Allocate(half, half, a).ok());
    SX_REQUIRE(a.valid());
    SX_REQUIRE(a.offset == 0);
    SX_REQUIRE(a.size_bytes == half);

    // The remaining tail is slab - 2^63 bytes, short of another 2^63 request.
    StreamedBufferRange b;
    SX_REQUIRE(!pool.Allocate(half, half, b).ok());
    SX_REQUIRE(!b.valid());

    // A small request starts at the tail base (2^63), never at 0 over the
    // first live range.
    StreamedBufferRange c;
    SX_REQUIRE(pool.Allocate(256, 256, c).ok());
    SX_REQUIRE(c.valid());
    SX_REQUIRE(c.offset == half);
    SX_REQUIRE(c.size_bytes == 256);
    SX_REQUIRE(a.offset + a.size_bytes == c.offset);

    auto s = pool.Stats();
    SX_REQUIRE(s.slab_count == 1);
    SX_REQUIRE(s.live_bytes == half + 256);
    SX_REQUIRE(s.free_bytes == slab - half - 256);
    SX_REQUIRE(s.failed_allocations == 1);
}

// Exhaustion fail-closed: with max_slabs = 1 and a full slab, every further
// allocation fails and no second slab is created; destroy is still called
// once for the one slab at pool teardown.
void TestExhaustionFailClosed() {
    FakeFabric fab;
    fab.slab_size = 4096;
    {
        StreamedBufferRangePool pool(MakeConfig(fab, 1));
        std::vector<StreamedBufferRange> ranges;
        for (int i = 0; i < 16; i++) {
            StreamedBufferRange r;
            SX_REQUIRE(pool.Allocate(256, 256, r).ok());
            ranges.push_back(r);
        }
        StreamedBufferRange extra;
        SX_REQUIRE(!pool.Allocate(256, 256, extra).ok());
        SX_REQUIRE(!extra.valid());
        SX_REQUIRE(fab.creations == 1);
        SX_REQUIRE(fab.destructions == 0);  // pool still alive
    }
    // Teardown destroys the one slab exactly once: no leak, no double destroy.
    SX_REQUIRE(fab.destructions == 1);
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
    TestNonFreshSlabAlignment();
    TestAlignUpOverflow();
    TestFreeUint64Overflow();
    TestMultiSlabPerSlabGpuVa();
    TestCreateSlabRefusal();
    TestBoundaryAndOverflow();
    TestCarveOverlapRegression();
    TestSlabHandleOversized();
    TestSlabHandleRefusal();
    TestSlabFitsOverflow();
    TestExhaustionFailClosed();
    std::printf("test_streamed_buffer_range_pool: ok\n");
    return 0;
}
