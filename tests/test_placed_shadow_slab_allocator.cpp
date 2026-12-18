// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #700 and Issue #715 - regression tests for the placed shadow slab
// sub-allocator. Covers Findings 1-5: stable slab_id lookup across
// RetireUnusedSlabs, alignment carving (head/tail split), slab sizing guards,
// live-allocation validation in Free, and overflow/noexcept hygiene, plus the
// Issue #715 follow-ups: head-prefix reuse at the original offset, the retire
// compaction self-move, standalone allocation validation with two live records,
// a forged smaller slab sub-range, and the 64 KiB slab normalized to 1 MiB.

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

#define CHECK_NE(a, b)                                                             \
    do {                                                                           \
        const auto& __a = (a);                                                     \
        const auto& __b = (b);                                                     \
        if (!(__a != __b)) {                                                       \
            std::fprintf(stderr, "[shadow-slab] FAILED: %s != %s at %s:%d\n"      \
                             "  left:  %zu\n  right: %zu\n",                      \
                         #a, #b, __FILE__, __LINE__,                             \
                         static_cast<std::size_t>(__a),                          \
                         static_cast<std::size_t>(__b));                         \
            ++g_failures;                                                         \
        }                                                                         \
    } while (0)

#define CHECK_OK(stmt)                                                             \
    do {                                                                           \
        const auto __s = (stmt);                                                   \
        if (!__s.ok()) {                                                           \
            std::fprintf(stderr, "[shadow-slab] FAILED: %s not ok at %s:%d (code %d)\n",\
                         #stmt, __FILE__, __LINE__, static_cast<int>(__s.code));\
            ++g_failures;                                                          \
        }                                                                         \
    } while (0)

#define CHECK_FAIL(stmt)                                                           \
    do {                                                                           \
        const auto __s = (stmt);                                                   \
        if (__s.ok()) {                                                            \
            std::fprintf(stderr, "[shadow-slab] FAILED: %s unexpectedly ok at "  \
                             "%s:%d\n", #stmt, __FILE__, __LINE__);               \
            ++g_failures;                                                          \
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
    CHECK_OK(alloc.Allocate(256, &a));
    CHECK_EQ(a.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(a.offset % blackwall::gpu::kDefaultShadowAlignment, 0ull);
    CHECK_EQ(a.size_bytes, AlignUp(256, blackwall::gpu::kDefaultShadowAlignment));

    // A custom power-of-two alignment (4 KiB) must be honoured.
    blackwall::gpu::SlabAllocation b;
    CHECK_OK(alloc.Allocate(1024, 4096, &b));
    CHECK_EQ(b.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(b.offset % 4096, 0ull);
    CHECK_EQ(b.size_bytes, 4096ull);  // aligned size

    // The two allocations must not overlap and share one slab.
    CHECK_EQ(a.slab_id, b.slab_id);
    CHECK(!Overlaps(a, b));

    // A third small allocation reuses the same slab.
    blackwall::gpu::SlabAllocation c;
    CHECK_OK(alloc.Allocate(512, &c));
    CHECK_EQ(c.slab_id, a.slab_id);
    CHECK(!Overlaps(a, c));
    CHECK(!Overlaps(b, c));
}

// ---------------------------------------------------------------------------
// Finding 2: alignment carving splits the head-prefix free block before the
// aligned allocation and the tail free block after it.
void TestAlignmentCarvingSplitsHeadAndTail() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc(
        blackwall::gpu::kDefaultShadowSlabBytes,
        blackwall::gpu::kDefaultShadowAlignment);

    // Place a 4 KiB block at offset 0 so the next free block starts at 4 KiB.
    blackwall::gpu::SlabAllocation first;
    CHECK_OK(alloc.Allocate(4096, &first));
    CHECK_EQ(first.offset, 0ull);
    CHECK_EQ(first.size_bytes, blackwall::gpu::kDefaultShadowAlignment);

    // Allocate 256 bytes at 64 KiB alignment after the first 64 KiB block:
    // the aligned offset is the start of the remaining free block, so this
    // split has no head prefix, and the tail stays free after it. The head
    // prefix case is pinned in TestHeadPrefixReusedAtOriginalOffset.
    blackwall::gpu::SlabAllocation aligned;
    CHECK_OK(alloc.Allocate(256, blackwall::gpu::kDefaultShadowAlignment, &aligned));
    CHECK_EQ(aligned.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(aligned.slab_id, first.slab_id);
    CHECK_EQ(aligned.offset, blackwall::gpu::kDefaultShadowAlignment);
    // size_bytes is the aligned size handed out, not the requested size.
    CHECK_EQ(aligned.size_bytes,
             AlignUp(256ull, blackwall::gpu::kDefaultShadowAlignment));

    // Freeing the aligned block returns its region to the free list; a
    // subsequent allocation reuses that merged region at the same offset.
    CHECK_OK(alloc.Free(aligned));
    blackwall::gpu::SlabAllocation reused;
    CHECK_OK(alloc.Allocate(AlignUp(blackwall::gpu::kDefaultShadowAlignment + 256,
                                    blackwall::gpu::kDefaultShadowAlignment),
                            &reused));
    CHECK_EQ(reused.slab_id, first.slab_id);
    CHECK_EQ(reused.offset, first.offset + first.size_bytes);
}

// ---------------------------------------------------------------------------
// Finding 2: a later stricter alignment must be honoured even after a looser
// one carved the slab (Allocate(4096, 4096) then Allocate(1, 65536)).
void TestLaterStricterAlignment() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc(
        blackwall::gpu::kDefaultShadowSlabBytes, 4096);

    blackwall::gpu::SlabAllocation a;
    CHECK_OK(alloc.Allocate(4096, 4096, &a));
    CHECK_EQ(a.offset % 4096, 0ull);

    // Stricter alignment (64 KiB) must still be placed at a 64 KiB offset.
    blackwall::gpu::SlabAllocation b;
    CHECK_OK(alloc.Allocate(1, blackwall::gpu::kDefaultShadowAlignment, &b));
    CHECK_EQ(b.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(b.offset % blackwall::gpu::kDefaultShadowAlignment, 0ull);
    CHECK(!Overlaps(a, b));
}

// ---------------------------------------------------------------------------
// Finding 2: alignment overflow in AlignUp is rejected.
void TestAlignmentOverflowRejected() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc;

    // SIZE_MAX rounded up to any alignment > 1 overflows size_t.
    blackwall::gpu::SlabAllocation a;
    CHECK_FAIL(alloc.Allocate(SIZE_MAX, blackwall::gpu::kDefaultShadowAlignment, &a));
    CHECK_FAIL(alloc.Allocate(SIZE_MAX, 4096, &a));
}

// ---------------------------------------------------------------------------
// Finding 3: slab_id is stable across RetireUnusedSlabs; Free works after
// retirement by looking up slab_id, not table index.
void TestSlabIdStableAcrossRetire() {
    // Use 1 MiB slabs so 64 KiB allocations pack 16 per slab; the 17th lands
    // in a second slab, letting us retire the first while the second stays live.
    blackwall::gpu::PlacedShadowSlabAllocator alloc(
        blackwall::gpu::kSmallShadowThresholdBytes,
        blackwall::gpu::kDefaultShadowAlignment);

    // Fill slab 0 with sixteen 64 KiB allocations.
    std::vector<blackwall::gpu::SlabAllocation> slab0;
    for (int i = 0; i < 16; ++i) {
        blackwall::gpu::SlabAllocation a;
        CHECK_OK(alloc.Allocate(blackwall::gpu::kDefaultShadowAlignment, &a));
        slab0.push_back(a);
    }

    // Allocation 17 goes into slab 1.
    blackwall::gpu::SlabAllocation b;
    CHECK_OK(alloc.Allocate(256, &b));
    std::int64_t slab_b = b.slab_id;
    CHECK_NE(slab_b, slab0.front().slab_id);

    // Free everything in slab 0: slab 0 becomes completely empty and retirable.
    for (const auto& a : slab0) {
        CHECK_OK(alloc.Free(a));
    }

    // Retire: slab 0 goes away; slab 1 (holding live b) stays.
    const std::size_t retired = alloc.RetireUnusedSlabs();
    CHECK_EQ(retired, 1ull);
    CHECK_EQ(alloc.Stats().slab_count, 1ull);

    // Free b by its stable slab_id: must still work after compaction.
    CHECK_OK(alloc.Free(b));
    CHECK_EQ(b.slab_id, slab_b);
    // b's slab is now completely empty; retiring reclaims it.
    CHECK_EQ(alloc.RetireUnusedSlabs(), 1ull);
    CHECK_EQ(alloc.Stats().slab_count, 0ull);
}

// ---------------------------------------------------------------------------
// Finding 3: free + allocate after RetireUnusedSlabs reuses remaining slabs.
void TestFreeAllocateAfterRetire() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc(
        blackwall::gpu::kDefaultShadowSlabBytes,
        blackwall::gpu::kDefaultShadowAlignment);

    std::vector<blackwall::gpu::SlabAllocation> live;
    for (int i = 0; i < 3; ++i) {
        blackwall::gpu::SlabAllocation a;
        CHECK_OK(alloc.Allocate(256, &a));
        live.push_back(a);
    }

    // Free the middle one; retire empties (none yet since others are live).
    CHECK_OK(alloc.Free(live[1]));
    CHECK_EQ(alloc.RetireUnusedSlabs(), 0ull);

    // Reuse the freed block in the same slab.
    blackwall::gpu::SlabAllocation d;
    CHECK_OK(alloc.Allocate(256, &d));
    CHECK_EQ(d.slab_id, live[1].slab_id);
}

// ---------------------------------------------------------------------------
// Finding 4: aligned_size > slab_bytes_ cannot be slab-served and falls back
// to StandaloneCommit (no underflow from subtracting from block.size).
void TestAllocationLargerThanSlabFallsBack() {
    // Slab is exactly 1 MiB (the minimum); an aligned_size just over it can't
    // fit a slab block.
    blackwall::gpu::PlacedShadowSlabAllocator alloc(
        blackwall::gpu::kSmallShadowThresholdBytes,
        blackwall::gpu::kDefaultShadowAlignment);

    // 1 MiB + 1 byte, aligned to 64 KiB -> 1 MiB + 64 KiB > slab_bytes.
    blackwall::gpu::SlabAllocation big;
    CHECK_OK(alloc.Allocate(blackwall::gpu::kSmallShadowThresholdBytes + 1,
                            blackwall::gpu::kDefaultShadowAlignment, &big));
    CHECK_EQ(big.kind, blackwall::gpu::AllocationKind::StandaloneCommit);
    CHECK_EQ(big.slab_id, blackwall::gpu::kNullSlabId);
}

// ---------------------------------------------------------------------------
// Finding 4: slab_bytes enforced >= kSmallShadowThresholdBytes at construct.
void TestSlabSizeMinimumEnforced() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc(4096, 4096);
    CHECK_EQ(alloc.slab_bytes(), blackwall::gpu::kSmallShadowThresholdBytes);
}

// ---------------------------------------------------------------------------
// Finding 5: Free validates the exact live (slab_id, offset, size_bytes);
// forged ranges and double-frees are rejected cleanly.
void TestFreeValidatesLiveRange() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc;

    blackwall::gpu::SlabAllocation a;
    CHECK_OK(alloc.Allocate(256, &a));
    const std::size_t offset = a.offset;

    // Forged: wrong size for the same slab_id/offset.
    blackwall::gpu::SlabAllocation forged = a;
    forged.size_bytes = a.size_bytes + 1;
    CHECK_FAIL(alloc.Free(forged));

    // Forged: wrong offset for the same slab_id/size.
    blackwall::gpu::SlabAllocation forged_off = a;
    forged_off.offset = offset + 1;
    CHECK_FAIL(alloc.Free(forged_off));

    // Forged: unknown slab_id.
    blackwall::gpu::SlabAllocation bogus;
    bogus.kind = blackwall::gpu::AllocationKind::SlabAllocation;
    bogus.slab_id = 999999;
    bogus.offset = 0;
    bogus.size_bytes = 256;
    CHECK_FAIL(alloc.Free(bogus));

    // Real free succeeds.
    CHECK_OK(alloc.Free(a));

    // Double free of the same (slab_id, offset, size) is rejected.
    blackwall::gpu::SlabAllocation again = a;
    CHECK_FAIL(alloc.Free(again));
}

// ---------------------------------------------------------------------------
// Finding 5: standalone double free is rejected.
void TestStandaloneDoubleFreeRejected() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc;

    blackwall::gpu::SlabAllocation big;
    CHECK_OK(alloc.Allocate(2ull * 1024 * 1024, &big));
    CHECK_EQ(big.kind, blackwall::gpu::AllocationKind::StandaloneCommit);
    CHECK_OK(alloc.Free(big));
    CHECK_FAIL(alloc.Free(big));
}

// ---------------------------------------------------------------------------
// Issue #715 finding 1: a block split with both a head and a tail keeps the
// head prefix at its original offset and hands it out before the tail.
void TestHeadPrefixReusedAtOriginalOffset() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc(
        blackwall::gpu::kDefaultShadowSlabBytes, 4096);

    blackwall::gpu::SlabAllocation x;
    CHECK_OK(alloc.Allocate(4096, 4096, &x));
    CHECK_EQ(x.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(x.offset, 0ull);
    CHECK_EQ(x.size_bytes, 4096ull);

    // 64 KiB aligned request leaves a head prefix [4096, 65536) and a tail
    // [131072, slab end).
    blackwall::gpu::SlabAllocation y;
    CHECK_OK(alloc.Allocate(1, blackwall::gpu::kDefaultShadowAlignment, &y));
    CHECK_EQ(y.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(y.slab_id, x.slab_id);
    CHECK_EQ(y.offset, blackwall::gpu::kDefaultShadowAlignment);
    CHECK_EQ(y.size_bytes, blackwall::gpu::kDefaultShadowAlignment);
    CHECK(!Overlaps(x, y));

    // The head prefix must be reused at its original offset, not at the tail.
    blackwall::gpu::SlabAllocation z;
    CHECK_OK(alloc.Allocate(4096, 4096, &z));
    CHECK_EQ(z.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(z.slab_id, x.slab_id);
    CHECK_EQ(z.offset, 4096ull);
    CHECK_EQ(z.size_bytes, 4096ull);
    CHECK(!Overlaps(z, x));
    CHECK(!Overlaps(z, y));

    // A 64 KiB allocation after the aligned block comes from the tail and
    // overlaps none of the live ranges.
    blackwall::gpu::SlabAllocation w;
    CHECK_OK(alloc.Allocate(blackwall::gpu::kDefaultShadowAlignment,
                            blackwall::gpu::kDefaultShadowAlignment, &w));
    CHECK_EQ(w.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(w.slab_id, x.slab_id);
    CHECK_EQ(w.offset, 2 * blackwall::gpu::kDefaultShadowAlignment);
    CHECK(!Overlaps(w, x));
    CHECK(!Overlaps(w, y));
    CHECK(!Overlaps(w, z));
    CHECK_EQ(alloc.Stats().live_slab_bytes,
             x.size_bytes + y.size_bytes + z.size_bytes + w.size_bytes);
}

// ---------------------------------------------------------------------------
// Issue #715 finding 2: RetireUnusedSlabs keeps a slab that still holds a live
// allocation and leaves its free list usable for later allocate and free.
void TestRetireKeepsWorkingSlab() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc(
        blackwall::gpu::kSmallShadowThresholdBytes,
        blackwall::gpu::kDefaultShadowAlignment);

    // Slab 0: a at [0, 64 KiB), filler fills the rest of the 1 MiB slab.
    blackwall::gpu::SlabAllocation a;
    CHECK_OK(alloc.Allocate(256, &a));
    CHECK_EQ(a.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(a.offset, 0ull);
    blackwall::gpu::SlabAllocation filler;
    CHECK_OK(alloc.Allocate(960ull * 1024ull, &filler));
    CHECK_EQ(filler.slab_id, a.slab_id);

    // Slab 1: b, then free it so slab 1 is completely empty and retirable.
    blackwall::gpu::SlabAllocation b;
    CHECK_OK(alloc.Allocate(256, &b));
    CHECK_NE(b.slab_id, a.slab_id);
    CHECK_OK(alloc.Free(b));

    // Free filler: slab 0 now has one live block and one free block.
    CHECK_OK(alloc.Free(filler));
    CHECK_EQ(alloc.RetireUnusedSlabs(), 1ull);
    CHECK_EQ(alloc.Stats().slab_count, 1ull);

    // Slab 0 must still serve and free allocations after compaction.
    blackwall::gpu::SlabAllocation c;
    CHECK_OK(alloc.Allocate(256, &c));
    CHECK_EQ(c.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(c.slab_id, a.slab_id);
    CHECK_EQ(c.offset, blackwall::gpu::kDefaultShadowAlignment);
    CHECK(!Overlaps(a, c));
    CHECK_OK(alloc.Free(c));
    CHECK_OK(alloc.Free(a));
    CHECK_EQ(alloc.Stats().live_slab_bytes, 0ull);
    CHECK_EQ(alloc.RetireUnusedSlabs(), 1ull);
    CHECK_EQ(alloc.Stats().slab_count, 0ull);
}

// ---------------------------------------------------------------------------
// Issue #715 finding 3: two live standalones validate exact identity, so a
// double free of the first cannot consume the second, and a forged size is
// rejected without moving the accounting.
void TestStandaloneValidationWithTwoLive() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc;
    const std::size_t two_mib = 2ull * 1024 * 1024;

    blackwall::gpu::SlabAllocation a;
    CHECK_OK(alloc.Allocate(two_mib, &a));
    blackwall::gpu::SlabAllocation b;
    CHECK_OK(alloc.Allocate(two_mib, &b));
    CHECK_EQ(a.kind, blackwall::gpu::AllocationKind::StandaloneCommit);
    CHECK_EQ(b.kind, blackwall::gpu::AllocationKind::StandaloneCommit);
    CHECK_EQ(alloc.Stats().standalone_count, 2ull);
    CHECK_EQ(alloc.Stats().live_standalone_bytes, 2 * two_mib);

    CHECK_OK(alloc.Free(a));
    CHECK_EQ(alloc.Stats().standalone_count, 1ull);
    CHECK_EQ(alloc.Stats().live_standalone_bytes, two_mib);

    // Double free of a while b is still live is rejected and leaves b's record.
    CHECK_FAIL(alloc.Free(a));
    CHECK_EQ(alloc.Stats().standalone_count, 1ull);
    CHECK_EQ(alloc.Stats().live_standalone_bytes, two_mib);
    CHECK_OK(alloc.Free(b));
    CHECK_EQ(alloc.Stats().standalone_count, 0ull);
    CHECK_EQ(alloc.Stats().live_standalone_bytes, 0ull);
    CHECK_FAIL(alloc.Free(b));

    // A forged standalone size is rejected without touching the accounting.
    blackwall::gpu::SlabAllocation c;
    CHECK_OK(alloc.Allocate(two_mib, &c));
    CHECK_EQ(alloc.Stats().standalone_count, 1ull);
    blackwall::gpu::SlabAllocation forged = c;
    forged.size_bytes = 4096;
    CHECK_FAIL(alloc.Free(forged));
    CHECK_EQ(alloc.Stats().standalone_count, 1ull);
    CHECK_EQ(alloc.Stats().live_standalone_bytes, two_mib);
    CHECK_OK(alloc.Free(c));
    CHECK_EQ(alloc.Stats().standalone_count, 0ull);
    CHECK_EQ(alloc.Stats().live_standalone_bytes, 0ull);
}

// ---------------------------------------------------------------------------
// Issue #715 finding 5: a forged smaller sub-range of a live slab allocation
// is rejected and does not create overlapping live allocations.
void TestForgedSmallerSubRangeRejected() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc;
    blackwall::gpu::SlabAllocation a;
    CHECK_OK(alloc.Allocate(65536, 4096, &a));
    CHECK_EQ(a.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(a.size_bytes, 65536ull);
    const std::size_t live_before = alloc.Stats().live_slab_bytes;

    blackwall::gpu::SlabAllocation forged = a;
    forged.size_bytes = 32768;
    CHECK_FAIL(alloc.Free(forged));
    CHECK_EQ(alloc.Stats().live_slab_bytes, live_before);

    // a is still live: a new allocation must come after it, not overlap it.
    blackwall::gpu::SlabAllocation b;
    CHECK_OK(alloc.Allocate(32768, 4096, &b));
    CHECK_EQ(b.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK(!Overlaps(a, b));
    CHECK_OK(alloc.Free(a));
    CHECK_OK(alloc.Free(b));
}

// ---------------------------------------------------------------------------
// Issue #715 finding 4: a 64 KiB slab is normalized to the 1 MiB threshold
// and a 128 KiB request is served inside one slab, never past its end.
void TestSmallSlabNormalizedToThreshold() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc(
        64ull * 1024ull, blackwall::gpu::kDefaultShadowAlignment);
    CHECK_EQ(alloc.slab_bytes(), blackwall::gpu::kSmallShadowThresholdBytes);

    blackwall::gpu::SlabAllocation big;
    CHECK_OK(alloc.Allocate(128ull * 1024ull, &big));
    CHECK_EQ(big.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(big.offset, 0ull);
    CHECK_EQ(big.size_bytes, 128ull * 1024ull);
    CHECK(big.offset + big.size_bytes <= alloc.slab_bytes());

    blackwall::gpu::SlabAllocation next;
    CHECK_OK(alloc.Allocate(64ull * 1024ull, &next));
    CHECK_EQ(next.kind, blackwall::gpu::AllocationKind::SlabAllocation);
    CHECK_EQ(next.slab_id, big.slab_id);
    CHECK_EQ(next.offset, 128ull * 1024ull);
    CHECK(!Overlaps(big, next));
    CHECK(next.offset + next.size_bytes <= alloc.slab_bytes());
}

// ---------------------------------------------------------------------------
// null out, zero alignment, invalid arguments fail closed.
void TestInvalidArguments() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc;

    // null out.
    CHECK_FAIL(alloc.Allocate(256, static_cast<blackwall::gpu::SlabAllocation*>(nullptr)));

    // zero alignment.
    blackwall::gpu::SlabAllocation a;
    CHECK_FAIL(alloc.Allocate(256, 0, &a));

    // size == 0 fails.
    CHECK_FAIL(alloc.Allocate(0, &a));

    // Non-power-of-two alignment fails.
    CHECK_FAIL(alloc.Allocate(256, 3, &a));
    CHECK_FAIL(alloc.Allocate(256, 6, &a));

    // Freeing a range outside the slab fails.
    blackwall::gpu::SlabAllocation small;
    CHECK_OK(alloc.Allocate(256, &small));
    blackwall::gpu::SlabAllocation out_of_range = small;
    out_of_range.offset = small.size_bytes; // past the end
    out_of_range.size_bytes = 1;
    CHECK_FAIL(alloc.Free(out_of_range));
}

// ---------------------------------------------------------------------------
// RetireUnusedSlabs retires only completely empty slabs, keeping slabs that
// still hold live allocations.
void TestRetireKeepsLiveSlabs() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc(
        blackwall::gpu::kDefaultShadowSlabBytes,
        blackwall::gpu::kDefaultShadowAlignment);

    blackwall::gpu::SlabAllocation a;
    CHECK_OK(alloc.Allocate(256, &a));
    blackwall::gpu::SlabAllocation b;
    CHECK_OK(alloc.Allocate(256, &b));

    // Free a only; b's slab still holds a live allocation and must not retire.
    CHECK_OK(alloc.Free(a));
    const std::size_t retired = alloc.RetireUnusedSlabs();
    // Only fully-empty slabs retire; at most a's single slab can retire here,
    // and b's slab is live so it stays.
    CHECK(retired <= 1);
    CHECK_EQ(alloc.Stats().slab_count >= 1, true);
    // b must still be freeable by its stable id.
    CHECK_OK(alloc.Free(b));
}

// ---------------------------------------------------------------------------
// 1 MiB / 1 MiB+1 boundary: exactly 1 MiB is slab-served; above falls back.
void TestOneMibBoundary() {
    blackwall::gpu::PlacedShadowSlabAllocator alloc(
        blackwall::gpu::kDefaultShadowSlabBytes,
        blackwall::gpu::kDefaultShadowAlignment);

    // Exactly 1 MiB (aligned size == threshold) is NOT > threshold -> slab.
    blackwall::gpu::SlabAllocation exactly;
    CHECK_OK(alloc.Allocate(blackwall::gpu::kSmallShadowThresholdBytes, &exactly));
    CHECK_EQ(exactly.kind, blackwall::gpu::AllocationKind::SlabAllocation);

    // 1 MiB + 1 byte -> standalone.
    blackwall::gpu::SlabAllocation over;
    CHECK_OK(alloc.Allocate(blackwall::gpu::kSmallShadowThresholdBytes + 1, &over));
    CHECK_EQ(over.kind, blackwall::gpu::AllocationKind::StandaloneCommit);
}

}  // namespace

int main() {
    TestAlignmentAndNonOverlap();
    TestAlignmentCarvingSplitsHeadAndTail();
    TestLaterStricterAlignment();
    TestAlignmentOverflowRejected();
    TestSlabIdStableAcrossRetire();
    TestFreeAllocateAfterRetire();
    TestAllocationLargerThanSlabFallsBack();
    TestSlabSizeMinimumEnforced();
    TestFreeValidatesLiveRange();
    TestStandaloneDoubleFreeRejected();
    TestHeadPrefixReusedAtOriginalOffset();
    TestRetireKeepsWorkingSlab();
    TestStandaloneValidationWithTwoLive();
    TestForgedSmallerSubRangeRejected();
    TestSmallSlabNormalizedToThreshold();
    TestInvalidArguments();
    TestRetireKeepsLiveSlabs();
    TestOneMibBoundary();

    if (g_failures != 0) {
        std::fprintf(stderr, "[shadow-slab] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[shadow-slab] all checks passed\n");
    return 0;
}
