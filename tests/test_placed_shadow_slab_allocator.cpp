// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #700 and Issue #715 - regression tests for the placed shadow slab
// sub-allocator. Covers Findings 1-5: stable slab_id lookup across
// RetireUnusedSlabs, alignment carving (head/tail split), slab sizing guards,
// live-allocation validation in Free, and overflow/noexcept hygiene, plus the
// Issue #715 follow-ups: head-prefix reuse at the original offset, the retire
// compaction self-move, standalone allocation validation with two live records,
// a forged smaller slab sub-range, and the 64 KiB slab normalized to 1 MiB.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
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

// ---------------------------------------------------------------------------
// Issue #999: 1536-byte aligned small-buffer GPU_UPLOAD sub-allocator
// ---------------------------------------------------------------------------
void TestGpuUploadSuballocAlignment() {
    using namespace blackwall::gpu;

    // The sub-allocation boundary is the LCM of the small buffer alignments.
    CHECK_EQ(kGpuUploadSuballocAlignment, 1536ull);
    CHECK_EQ(kGpuUploadSuballocAlignment % 512, 0ull);
    CHECK_EQ(kGpuUploadSuballocAlignment % 256, 0ull);
    CHECK_EQ(kGpuUploadSuballocAlignment % 16, 0ull);
    CHECK_EQ(kGpuUploadSuballocAlignment % 12, 0ull);
    CHECK_EQ(kGpuUploadSuballocAlignment % 8, 0ull);
    CHECK_EQ(kGpuUploadSuballocAlignment % 4, 0ull);
    CHECK_EQ(kGpuUploadSuballocAlignment % 2, 0ull);
    CHECK_EQ(kGpuUploadSuballocSlabBytes, 4ull * 1024ull * 1024ull);
    CHECK_EQ(kGpuUploadSmallBufferMaxBytes, 48ull * 1024ull);

    GpuUploadSuballocator alloc;
    CHECK_EQ(alloc.slab_bytes(), kGpuUploadSuballocSlabBytes);
    CHECK_EQ(alloc.alignment(), kGpuUploadSuballocAlignment);

    // Every small buffer lands on the 1536-byte boundary in one 4 MiB slab.
    GpuUploadSuballocation first;
    CHECK_OK(alloc.Allocate(256, first));
    CHECK_EQ(first.kind, GpuUploadSuballocKind::SlabSuballocation);
    CHECK_EQ(first.offset % kGpuUploadSuballocAlignment, 0ull);
    CHECK_EQ(first.size_bytes, 1536ull);
    CHECK_EQ(first.slab_id == kNullGpuUploadSlabId, false);

    GpuUploadSuballocation second;
    CHECK_OK(alloc.Allocate(1537, second));
    CHECK_EQ(second.kind, GpuUploadSuballocKind::SlabSuballocation);
    CHECK_EQ(second.offset, 1536ull);
    CHECK_EQ(second.offset % kGpuUploadSuballocAlignment, 0ull);
    CHECK_EQ(second.size_bytes, 3072ull);  // 1537 rounded up to the next 1536
    CHECK_EQ(second.slab_id, first.slab_id);

    GpuUploadSuballocation third;
    CHECK_OK(alloc.Allocate(48ull * 1024ull, third));
    CHECK_EQ(third.kind, GpuUploadSuballocKind::SlabSuballocation);
    CHECK_EQ(third.offset, 1536ull + 3072ull);
    CHECK_EQ(third.offset % kGpuUploadSuballocAlignment, 0ull);
    CHECK_EQ(third.size_bytes, 48ull * 1024ull);  // 48 KiB is exactly 32 * 1536
    CHECK_EQ(third.slab_id, first.slab_id);

    const GpuUploadSuballocStats stats = alloc.GetStats();
    CHECK_EQ(stats.slabs, 1ull);
    CHECK_EQ(stats.committed_bytes, kGpuUploadSuballocSlabBytes);
    CHECK_EQ(stats.allocations, 3ull);
    CHECK_EQ(stats.live_bytes, 1536ull + 3072ull + 48ull * 1024ull);
    CHECK_EQ(stats.fallbacks, 0ull);

    // Frees validate exactly and return the bytes to the free list.
    CHECK_OK(alloc.Free(first));
    CHECK_FAIL(alloc.Free(first));  // double free rejected
    CHECK_EQ(alloc.GetStats().live_bytes, 3072ull + 48ull * 1024ull);
    CHECK_OK(alloc.Free(second));
    CHECK_OK(alloc.Free(third));
    CHECK_EQ(alloc.GetStats().live_bytes, 0ull);
    CHECK_EQ(alloc.GetStats().frees, 3ull);
    // Wholly free slab trims back to nothing.
    CHECK_EQ(alloc.Trim(), kGpuUploadSuballocSlabBytes);
    CHECK_EQ(alloc.SlabCount(), 0ull);
    CHECK_EQ(alloc.GetStats().committed_bytes, 0ull);
}

// Wrap-around: after freeing an early block, the next allocation first-fits
// back into the freed hole instead of the fresh tail, and adjacent free blocks
// coalesce.
void TestGpuUploadSuballocWrapAround() {
    using namespace blackwall::gpu;
    GpuUploadSuballocator alloc;

    GpuUploadSuballocation a;
    GpuUploadSuballocation b;
    GpuUploadSuballocation c;
    CHECK_OK(alloc.Allocate(1536, a));   // offset 0
    CHECK_OK(alloc.Allocate(1536, b));   // offset 1536
    CHECK_OK(alloc.Allocate(1536, c));   // offset 3072
    CHECK_EQ(a.offset, 0ull);
    CHECK_EQ(b.offset, 1536ull);
    CHECK_EQ(c.offset, 3072ull);

    // Free the early block and the one beside it; they coalesce into one hole.
    CHECK_OK(alloc.Free(a));
    CHECK_OK(alloc.Free(b));
    CHECK_EQ(alloc.GetStats().coalesces, 1ull);

    // The next allocation wraps back to offset 0, below the last offset handed
    // out (3072), and is counted as a reuse and a wrap-around.
    GpuUploadSuballocation d;
    CHECK_OK(alloc.Allocate(3072, d));
    CHECK_EQ(d.offset, 0ull);
    CHECK_EQ(d.size_bytes, 3072ull);
    CHECK_EQ(d.slab_id, a.slab_id);
    CHECK_EQ(alloc.GetStats().reuses, 1ull);
    CHECK_EQ(alloc.GetStats().wrap_arounds, 1ull);

    // A fresh allocation past the high-water mark is not a reuse.
    GpuUploadSuballocation e;
    CHECK_OK(alloc.Allocate(1536, e));
    CHECK_EQ(e.offset, 3072ull + 1536ull);
    CHECK_EQ(alloc.GetStats().reuses, 1ull);
    CHECK_EQ(alloc.GetStats().wrap_arounds, 1ull);
}

// The 48 KiB threshold: exactly 48 KiB is slab-served, 48 KiB + 1 falls back to
// a standalone commit, and a zero request is refused.
void TestGpuUploadSuballocThreshold() {
    using namespace blackwall::gpu;
    GpuUploadSuballocator alloc;

    GpuUploadSuballocation zero;
    CHECK_FAIL(alloc.Allocate(0, zero));
    CHECK_EQ(alloc.GetStats().refusals, 1ull);

    GpuUploadSuballocation at_limit;
    CHECK_OK(alloc.Allocate(kGpuUploadSmallBufferMaxBytes, at_limit));
    CHECK_EQ(at_limit.kind, GpuUploadSuballocKind::SlabSuballocation);

    GpuUploadSuballocation over;
    CHECK_OK(alloc.Allocate(kGpuUploadSmallBufferMaxBytes + 1, over));
    CHECK_EQ(over.kind, GpuUploadSuballocKind::StandaloneCommit);
    CHECK_EQ(over.slab_id, kNullGpuUploadSlabId);
    CHECK_EQ(over.offset, 0ull);
    CHECK_EQ(over.standalone_token == 0, false);
    CHECK_EQ(alloc.GetStats().fallbacks, 1ull);

    // The standalone token validates its own free and refuses a double free.
    CHECK_OK(alloc.Free(over));
    CHECK_FAIL(alloc.Free(over));

    // A forged slab range is refused and leaves the accounting alone.
    GpuUploadSuballocation forged = at_limit;
    forged.offset = at_limit.offset + kGpuUploadSuballocAlignment;
    CHECK_FAIL(alloc.Free(forged));
    CHECK_EQ(alloc.GetStats().live_bytes, at_limit.size_bytes);
    CHECK_OK(alloc.Free(at_limit));
}

// A host without GPU_UPLOAD falls back cleanly: every request answers a
// standalone commit with its own token, and nothing is sub-allocated.
void TestGpuUploadSuballocUnavailableFallback() {
    using namespace blackwall::gpu;
    GpuUploadSuballocator alloc;
    alloc.SetGpuUploadAvailable(false);
    CHECK_EQ(alloc.gpu_upload_available(), false);

    GpuUploadSuballocation a;
    GpuUploadSuballocation b;
    CHECK_OK(alloc.Allocate(4096, a));
    CHECK_OK(alloc.Allocate(4096, b));
    CHECK_EQ(a.kind, GpuUploadSuballocKind::StandaloneCommit);
    CHECK_EQ(b.kind, GpuUploadSuballocKind::StandaloneCommit);
    CHECK_EQ(a.slab_id, kNullGpuUploadSlabId);
    CHECK(a.standalone_token != b.standalone_token);
    CHECK_EQ(a.size_bytes, 4608ull);  // 4096 rounded up to 1536-alignment
    CHECK_EQ(alloc.SlabCount(), 0ull);
    CHECK_EQ(alloc.GetStats().fallbacks, 2ull);

    CHECK_OK(alloc.Free(a));
    CHECK_OK(alloc.Free(b));
    CHECK_FAIL(alloc.Free(a));

    // Turning GPU_UPLOAD back on resumes slab sub-allocation.
    alloc.SetGpuUploadAvailable(true);
    GpuUploadSuballocation c;
    CHECK_OK(alloc.Allocate(4096, c));
    CHECK_EQ(c.kind, GpuUploadSuballocKind::SlabSuballocation);
    CHECK_EQ(alloc.SlabCount(), 1ull);
    CHECK_OK(alloc.Free(c));
}

// A slab that cannot hold another 48 KiB buffer makes room by committing a
// second 4 MiB slab, with its own stable slab id.
void TestGpuUploadSuballocNewSlab() {
    using namespace blackwall::gpu;
    GpuUploadSuballocator alloc;

    const uint64_t block = kGpuUploadSmallBufferMaxBytes;
    std::vector<GpuUploadSuballocation> held;
    // 4 MiB holds 85 whole 48 KiB blocks; the 86th needs a second slab.
    for (int i = 0; i < 86; ++i) {
        GpuUploadSuballocation block_alloc;
        CHECK_OK(alloc.Allocate(block, block_alloc));
        CHECK_EQ(block_alloc.kind, GpuUploadSuballocKind::SlabSuballocation);
        CHECK_EQ(block_alloc.offset % kGpuUploadSuballocAlignment, 0ull);
        held.push_back(block_alloc);
    }
    CHECK_EQ(alloc.SlabCount(), 2ull);
    CHECK(alloc.HasSlab(held.front().slab_id));
    CHECK(alloc.HasSlab(held.back().slab_id));
    CHECK(held.front().slab_id != held.back().slab_id);
    CHECK_EQ(alloc.GetStats().committed_bytes, 2ull * kGpuUploadSuballocSlabBytes);
    CHECK_EQ(alloc.GetStats().allocations, 86ull);

    for (const GpuUploadSuballocation& block_alloc : held) {
        CHECK_OK(alloc.Free(block_alloc));
    }
    CHECK_EQ(alloc.Trim(), 2ull * kGpuUploadSuballocSlabBytes);
    CHECK_EQ(alloc.SlabCount(), 0ull);
    CHECK_EQ(alloc.GetStats().live_bytes, 0ull);
}

// ---------------------------------------------------------------------------
// Issue #999: background standing copy slabs
// ---------------------------------------------------------------------------

template <typename Predicate>
bool WaitFor(Predicate predicate, int max_milliseconds = 5000) {
    for (int waited = 0; waited < max_milliseconds; ++waited) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

void TestStandingCopySlabAcquireReleaseAndRezero() {
    using namespace blackwall::gpu;
    BackgroundStandingCopySlabs pool(kStandingCopySlabBytes, 1);
    CHECK_EQ(pool.standing_count(), 1u);

    // Requests are refused when empty or not strictly under 1 MiB.
    StandingCopySlab refused;
    CHECK_FAIL(pool.Acquire(0, refused));
    CHECK_FAIL(pool.Acquire(kStandingCopyRequestLimitBytes, refused));
    CHECK_FAIL(pool.Acquire(kStandingCopyRequestLimitBytes + 1024, refused));
    CHECK_EQ(pool.GetStats().refusals, 3ull);
    CHECK_EQ(refused.valid(), false);

    // With no standing slab ready the caller prepares one through the single
    // maker and receives it zeroed.
    StandingCopySlab slab;
    CHECK_OK(pool.Acquire(kStandingCopyRequestLimitBytes - 1, slab));
    CHECK(slab.valid());
    CHECK_EQ(slab.bytes, kStandingCopySlabBytes);
    CHECK_EQ(pool.NonZeroBytes(slab.slab_id), 0ull);
    CHECK_EQ(pool.GetStats().slabs_made, 1ull);
    CHECK_EQ(pool.GetStats().foreground_makes, 1ull);
    CHECK_EQ(pool.GetStats().acquires, 1ull);

    // Only a checked-out slab exposes its mirrored bytes.
    uint8_t* bytes = pool.SlabData(slab.slab_id);
    CHECK(bytes != nullptr);
    if (bytes != nullptr) {
        bytes[0] = 0xAB;
        bytes[17] = 0xCD;
    }
    CHECK_EQ(pool.NonZeroBytes(slab.slab_id), 2ull);

    // A second acquire with nothing ready prepares another slab (single maker).
    StandingCopySlab second;
    CHECK_OK(pool.Acquire(1024, second));
    CHECK(second.slab_id != slab.slab_id);

    // Releasing the first slab hands it to the re-zero path; checking it out
    // again gives the same id, zeroed.
    CHECK_OK(pool.Release(slab));
    CHECK_EQ(pool.GetStats().releases, 1ull);
    CHECK_FAIL(pool.Release(slab));  // double release rejected
    CHECK(pool.SlabData(slab.slab_id) == nullptr);
    CHECK_EQ(pool.NonZeroBytes(slab.slab_id), 2ull);  // still dirty until re-zeroed

    // Releasing the second slab as well leaves both dirty and Ready empty; a
    // top-up re-zeroes both rather than allocating new slabs.
    CHECK_OK(pool.Release(second));
    const uint64_t made_before = pool.GetStats().slabs_made;
    pool.EnsureStanding();
    CHECK_EQ(pool.GetStats().slabs_made, made_before);
    CHECK_EQ(pool.NonZeroBytes(slab.slab_id), 0ull);

    StandingCopySlab again;
    CHECK_OK(pool.Acquire(2048, again));
    CHECK_EQ(pool.NonZeroBytes(again.slab_id), 0ull);
    CHECK(again.slab_id == slab.slab_id || again.slab_id == second.slab_id);
    CHECK_OK(pool.Release(again));

    // Unknown slabs are refused cleanly.
    StandingCopySlab unknown;
    unknown.slab_id = 9999;
    unknown.bytes = kStandingCopySlabBytes;
    CHECK_FAIL(pool.Release(unknown));
    CHECK(pool.SlabData(9999) == nullptr);
}

// Single-maker deduplication: concurrent callers that need the standing set
// filled while one make is in flight join that make rather than each starting
// their own.
void TestStandingCopySlabSingleMakerDedup() {
    using namespace blackwall::gpu;
    BackgroundStandingCopySlabs pool(kStandingCopySlabBytes, 1);

    std::atomic<bool> hook_entered{false};
    std::atomic<bool> release_hook{false};
    pool.SetMakeHook([&]() {
        hook_entered.store(true);
        while (!release_hook.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    std::thread maker([&]() { pool.EnsureStanding(); });
    CHECK(WaitFor([&]() { return hook_entered.load(); }));

    constexpr int kJoiners = 7;
    std::vector<std::thread> joiners;
    joiners.reserve(kJoiners);
    for (int i = 0; i < kJoiners; ++i) {
        joiners.emplace_back([&]() { pool.EnsureStanding(); });
    }

    // Every joiner finds the make in flight and joins it instead of starting a
    // make of its own.
    CHECK(WaitFor([&]() { return pool.GetStats().dedup_waiters == kJoiners; }));
    release_hook.store(true);
    maker.join();
    for (std::thread& joiner : joiners) {
        joiner.join();
    }
    pool.SetMakeHook(nullptr);

    const StandingCopySlabStats stats = pool.GetStats();
    CHECK_EQ(stats.slabs_made, 1ull);
    CHECK_EQ(stats.slabs_zeroed, 1ull);
    CHECK_EQ(stats.background_makes, 0ull);
    CHECK_EQ(stats.foreground_makes, 1ull);
    CHECK_EQ(stats.dedup_waiters, static_cast<uint64_t>(kJoiners));
    CHECK_EQ(stats.ready, 1ull);
}

// The background worker pre-allocates and zeroes the standing set, tops it back
// up after an acquire and re-zeroes a released slab before it is handed out.
void TestStandingCopySlabBackgroundWorker() {
    using namespace blackwall::gpu;
    BackgroundStandingCopySlabs pool(kStandingCopySlabBytes, 3);
    CHECK_EQ(pool.running(), false);
    CHECK_OK(pool.Start());
    CHECK_EQ(pool.running(), true);
    CHECK_OK(pool.Start());  // idempotent

    // The worker fills the standing set with zeroed slabs.
    CHECK(WaitFor([&]() { return pool.GetStats().ready == 3u; }));
    StandingCopySlabStats stats = pool.GetStats();
    CHECK_EQ(stats.slabs_made, 3ull);
    CHECK_EQ(stats.background_makes, 3ull);
    CHECK_EQ(stats.foreground_makes, 0ull);
    CHECK_EQ(stats.zeroed_bytes, 3ull * kStandingCopySlabBytes);

    // Acquiring a slab takes a ready one (the worker made it) and the worker
    // tops the standing set back up with a new zeroed slab.
    StandingCopySlab slab;
    CHECK_OK(pool.Acquire(64ull * 1024ull, slab));
    CHECK(slab.valid());
    CHECK_EQ(pool.NonZeroBytes(slab.slab_id), 0ull);
    CHECK(WaitFor([&]() { return pool.GetStats().ready == 3u; }));
    stats = pool.GetStats();
    CHECK_EQ(stats.slabs_made, 4ull);
    CHECK_EQ(stats.background_makes >= 4ull, true);

    // Writing into the slab and releasing it makes the worker re-zero it; the
    // slab count does not grow while a released slab can be re-zeroed.
    uint8_t* bytes = pool.SlabData(slab.slab_id);
    CHECK(bytes != nullptr);
    if (bytes != nullptr) {
        bytes[0] = 0x5A;
        bytes[64ull * 1024ull - 1] = 0x5A;
    }
    CHECK_EQ(pool.NonZeroBytes(slab.slab_id), 2ull);
    CHECK_OK(pool.Release(slab));
    // The worker re-zeroes the released slab back into the standing set; the
    // released slab comes back clean and no new slab is allocated for it.
    CHECK(WaitFor([&]() {
        return pool.GetStats().ready >= 3u && pool.NonZeroBytes(slab.slab_id) == 0ull;
    }));
    CHECK_EQ(pool.NonZeroBytes(slab.slab_id), 0ull);
    CHECK_EQ(pool.GetStats().slabs_made, 4ull);

    // Stopping joins the worker and leaves the ready slabs acquireable.
    pool.Stop();
    CHECK_EQ(pool.running(), false);
    StandingCopySlab after_stop;
    CHECK_OK(pool.Acquire(4096, after_stop));
    CHECK_EQ(pool.NonZeroBytes(after_stop.slab_id), 0ull);
    CHECK_OK(pool.Release(after_stop));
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
    TestGpuUploadSuballocAlignment();
    TestGpuUploadSuballocWrapAround();
    TestGpuUploadSuballocThreshold();
    TestGpuUploadSuballocUnavailableFallback();
    TestGpuUploadSuballocNewSlab();
    TestStandingCopySlabAcquireReleaseAndRezero();
    TestStandingCopySlabSingleMakerDedup();
    TestStandingCopySlabBackgroundWorker();

    if (g_failures != 0) {
        std::fprintf(stderr, "[shadow-slab] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[shadow-slab] all checks passed\n");
    return 0;
}
