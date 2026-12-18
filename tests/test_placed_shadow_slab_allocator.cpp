// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #682 - `PlacedShadowSlabAllocator`: the placed shadow slab sub-
// allocator. Device-free and portable: no graphics adapter, no WARP, no
// `dxil.dll`, no host API behind it.

#include <cstdint>
#include <cstdio>
#include <vector>

#include "blackwall/gpu/placed_shadow_slab_allocator.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "[shadow-slab] FAILED: %s at %s:%d\n", #cond,   \
                         __FILE__, __LINE__);                                     \
            ++g_failures;                                                         \
        }                                                                         \
    } while (0)

#define CHECK_EQ(a, b)                                                             \
    do {                                                                           \
        const auto& __a = (a);                                                     \
        const auto& __b = (b);                                                     \
        if (!(__a == __b)) {                                                       \
            std::fprintf(stderr, "[shadow-slab] FAILED: %s == %s at %s:%d\n"      \
                             "  left:  %zu\n  right: %zu\n",                      \
                         #a, #b, __FILE__, __LINE__,                             \
                         static_cast<std::size_t>(__a),                          \
                         static_cast<std::size_t>(__b));                         \
            ++g_failures;                                                         \
        }                                                                         \
    } while (0)

std::size_t AlignUp(std::size_t v, std::size_t a) { return (v + a - 1) & ~(a - 1); }

// ---------------------------------------------------------------------------
// Two slab allocations in the same slab must never overlap.
bool Overlaps(const blackwall::gpu::SlabAllocation& a,
              const blackwall::gpu::SlabAllocation& b) {
    if (a.kind != blackwall::gpu::AllocationKind::SlabAllocation ||
        b.kind != blackwall::gpu::AllocationKind::SlabAllocation ||
        a.slab_id != b.slab_id) {
        return false;
    }
    return a.offset < b.offset + b.size_bytes && b.offset < a.offset + a.size_bytes;
}

// ---------------------------------------------------------------------------
// Sub-allocation alignment (default 64 KiB and custom power-of-two) and
// non-overlapping offsets.
void TestAlignmentAndNonOverlap() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc;

    blackwall::gpu::SlabAllocation a;
    CHECK(alloc.Allocate(256, &a).ok());
    CHECK_EQ(a.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(a.offset % blackwall::gpu::kDefaultShadowAlignment, 0ull);
    CHECK_EQ(a.size_bytes, AlignUp(256, blackwall::gpu::kDefaultShadowAlignment));

    // A custom power-of-two alignment (4 KiB) must be honoured.
    blackwall::gpu::SlabAllocation b;
    CHECK(alloc.Allocate(1024, 4096, &b).ok());
    CHECK_EQ(b.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(b.offset % 4096, 0ull);
    CHECK_EQ(b.size_bytes, 4096ull);  // aligned size

    // The two allocations must not overlap and share one slab.
    CHECK_EQ(a.slab_id, b.slab_id);
    CHECK(!Overlaps(a, b));

    // A third small allocation reuses the same slab.
    blackwall::gpu::SlabAllocation c;
    CHECK(alloc.Allocate(512, &c).ok());
    CHECK_EQ(c.slab_id, a.slab_id);
    CHECK(!Overlaps(a, c));
    CHECK(!Overlaps(b, c));
}

// ---------------------------------------------------------------------------
// Free + coalescing + reuse in the same slab.
void TestFreeCoalesceReuse() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc;

    blackwall::gpu::SlabAllocation a;
    CHECK(alloc.Allocate(1024, &a).ok());
    blackwall::gpu::SlabAllocation b;
    CHECK(alloc.Allocate(1024, &b).ok());
    blackwall::gpu::SlabAllocation c;
    CHECK(alloc.Allocate(1024, &c).ok());

    // Free the middle block: its neighbours are still live, so no coalescing
    // with them, but the freed block returns to that slab's free list.
    CHECK(alloc.Free(b).ok());

    // Reuse the freed block for an equal-size allocation: it comes back at the
    // same offset.
    blackwall::gpu::SlabAllocation d;
    CHECK(alloc.Allocate(1024, &d).ok());
    CHECK_EQ(d.offset, b.offset);
    CHECK_EQ(d.slab_id, b.slab_id);

    // Free left, middle and right: they coalesce into one free block spanning
    // all three, so a 3072-byte allocation fits in one slab block at `a`'s
    // offset.
    CHECK(alloc.Free(a).ok());
    CHECK(alloc.Free(c).ok());
    CHECK(alloc.Free(d).ok());
    blackwall::gpu::SlabAllocation e;
    CHECK(alloc.Allocate(3072, &e).ok());
    CHECK_EQ(e.slab_id, a.slab_id);
    CHECK_EQ(e.offset, a.offset);
}

// ---------------------------------------------------------------------------
// Fallback to StandaloneCommit for size > 1 MiB.
void TestStandaloneFallback() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc;

    // 2 MiB > 1 MiB threshold: standalone commit, not a slab.
    blackwall::gpu::SlabAllocation big;
    CHECK(alloc.Allocate(2ull * 1024 * 1024, &big).ok());
    CHECK_EQ(big.kind, blackwall::gpu::AllocationKind::StandaloneCommit);
    CHECK_EQ(big.slab_id, blackwall::gpu::kNullSlabId);

    blackwall::gpu::SlabAllocation small;
    CHECK(alloc.Allocate(256, &small).ok());
    CHECK_EQ(small.kind, blackwall::gpu::AllocationKind::SlabAllocation);

    auto stats = alloc.Stats();
    CHECK_EQ(stats.standalone_count, 1ull);
    CHECK_EQ(stats.live_standalone_bytes, 2ull * 1024 * 1024);

    // Freeing it releases the standalone bytes.
    CHECK(alloc.Free(big).ok());
    stats = alloc.Stats();
    CHECK_EQ(stats.standalone_count, 0ull);
    CHECK_EQ(stats.live_standalone_bytes, 0ull);
}

// ---------------------------------------------------------------------------
// Live-ratio cap fallback: when retained slabs outgrow twice the live bytes
// plus the 64 MiB headroom, adding a new slab is refused and the allocation
// falls back to StandaloneCommit.
void TestRetentionCapFallback() {
    // Small slabs (64 KiB) so the retention math bites quickly.
    blackwall::gpu::PlacedShadowSlabAllocator alloc(64ull * 1024,
                                                     blackwall::gpu::kDefaultShadowAlignment);

    // Keep many allocations live across several slabs.
    // Cap = 2 * live_slab_bytes + 64 MiB. With live = 64 KiB, cap = 128 KiB + 64 MiB.
    // Need kept_slab_bytes + 64 KiB > cap to trigger fallback.
    // 1028 * 64 KiB = 64 MiB + 256 KiB. kept + 64 KiB = 64 MiB + 320 KiB > 64 MiB + 128 KiB.
    std::vector<blackwall::gpu::SlabAllocation> live;
    for (int i = 0; i < 1028; ++i) {
        blackwall::gpu::SlabAllocation a;
        CHECK(alloc.Allocate(64ull * 1024, &a).ok());
        live.push_back(a);
    }

    // Free all but one: kept slabs stay (retention), live bytes shrink to one
    // block (64 KiB), so the cap blocks creating another slab.
    for (size_t i = 1; i < live.size(); ++i) {
        CHECK(alloc.Free(live[i]).ok());
    }

    // Now kept = 1028 * 64 KiB = 64 MiB + 256 KiB.
    // Cap = 2 * 64 KiB + 64 MiB = 64 MiB + 128 KiB.
    // kept + slab_bytes = 64 MiB + 320 KiB > cap, so fallback triggers.
    // Note: 256 bytes with default 64 KiB alignment aligns to 64 KiB, fitting
    // existing free blocks. Use 128 KiB allocation that needs new slab.
    blackwall::gpu::SlabAllocation fallback;
    CHECK(alloc.Allocate(128ull * 1024, &fallback).ok());
    CHECK_EQ(fallback.kind, blackwall::gpu::AllocationKind::StandaloneCommit);

    auto stats = alloc.Stats();
    CHECK_EQ(stats.fallback_count, 1ull);
}

// ---------------------------------------------------------------------------
// RetireUnusedSlabs() reclaiming empty slabs.
void TestRetireUnusedSlabs() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc(16ull * 1024 * 1024,
                                                     blackwall::gpu::kDefaultShadowAlignment);

    std::vector<blackwall::gpu::SlabAllocation> allocs;
    for (int i = 0; i < 3; ++i) {
        blackwall::gpu::SlabAllocation a;
        CHECK(alloc.Allocate(256, &a).ok());
        allocs.push_back(a);
    }
    const std::size_t slabs_before = alloc.Stats().slab_count;

    // Free everything: every slab becomes completely empty.
    for (const auto& a : allocs) {
        CHECK(alloc.Free(a).ok());
    }

    const std::size_t retired = alloc.RetireUnusedSlabs();
    CHECK(retired > 0);
    CHECK_EQ(alloc.Stats().slab_count, slabs_before - retired);
}

// ---------------------------------------------------------------------------
// Invalid arguments fail closed.
void TestInvalidArguments() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc;

    blackwall::gpu::SlabAllocation a;

    // size == 0 fails.
    CHECK(!alloc.Allocate(0, &a).ok());
    CHECK_EQ(a.kind, blackwall::gpu::AllocationKind::StandaloneCommit);

    // Non-power-of-two alignment fails.
    CHECK(!alloc.Allocate(256, 3, &a).ok());
    CHECK(!alloc.Allocate(256, 6, &a).ok());

    // Freeing an unknown slab_id fails.
    blackwall::gpu::SlabAllocation bogus;
    bogus.kind = blackwall::gpu::AllocationKind::SlabAllocation;
    bogus.slab_id = 999999;
    bogus.offset = 0;
    bogus.size_bytes = 256;
    CHECK(!alloc.Free(bogus).ok());

    // Freeing a range outside the slab fails.
    blackwall::gpu::SlabAllocation small;
    CHECK(alloc.Allocate(256, &small).ok());
    blackwall::gpu::SlabAllocation out_of_range = small;
    out_of_range.offset = small.size_bytes; // past the end
    out_of_range.size_bytes = 1;
    CHECK(!alloc.Free(out_of_range).ok());
}

}  // namespace

int main() {
    TestAlignmentAndNonOverlap();
    TestFreeCoalesceReuse();
    TestStandaloneFallback();
    TestRetentionCapFallback();
    TestRetireUnusedSlabs();
    TestInvalidArguments();

    if (g_failures != 0) {
        std::fprintf(stderr, "[shadow-slab] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[shadow-slab] all checks passed\n");
    return 0;
}
