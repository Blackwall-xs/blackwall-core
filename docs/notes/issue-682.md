# Doc notes for issue 682

[[entry]]
title = Placed shadow slab sub-allocator (Issue #682, n/placed-shadow-slab-allocator
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-d
order = 23
text <<BLACKWALL_TEXT
- [x] **Placed shadow slab sub-allocator ([Issue #682](https://github.com/Blackwall-xs/blackwall-core/issues/682), `n/placed-shadow-slab-allocator`):** `PlacedShadowSlabAllocator` (`include/blackwall/gpu/placed_shadow_slab_allocator.h`, `src/gpu/placed_shadow_slab_allocator.cpp`) commits abstract 16 MiB slabs and sub-allocates small shadow buffers (at or under 1 MiB) from first-fit free blocks aligned to the requested alignment, splitting head-prefix and tail free blocks, with coalescing on `Free`, falling back to `StandaloneCommit` above the threshold and when the retained-slab cap (`kept <= 2 * live + 64 MiB`) bars a new slab, with `RetireUnusedSlabs()` reclaiming empty slabs. Issue #700 and Issue #715 fixed alignment carving, stable slab ids across retirement, slab sizing, exact live-range and live-standalone validation in `Free` (double frees and forged sizes rejected), the retire compaction self-move, and exception-safety ordering. Covered by `test_placed_shadow_slab_allocator` (device-free, `cpu` lane); the Linux CPU job also builds and runs the same test as a host executable without a CTest entry. Class B rationale: unwired decision-layer library with no runtime consumer and no switch, so no default path changes and no A/B measurement applies; the duplicate `ShadowSlabPool` is also unwired and the kept-both decision is recorded in [ADR 0005](plan/adr/0005-two-shadow-slab-allocators.md). *Honest gaps:* unwired, neither allocator is called by the D3D12.X shim yet, there is no device heap backend (`CreatePlacedResource`), it does not reclaim empty slabs before cap fallback, and no retail title was run.

BLACKWALL_TEXT
