# 0005 - Two shadow slab allocators, both unwired

Date: 2026-12-19
Status: accepted

## Context

Two components in this tree sub-allocate small GPU shadow buffers out of large
slabs with the same constants (16 MiB slabs, at most 1 MiB per block, 64 KiB
placement alignment, a 64 MiB slack floor, the `2 * live + 64 MiB` cap,
first-fit with coalescing):

- `ShadowSlabPool` (`include/blackwall/gpu/coherence.h:1792-1860`,
  `src/gpu/coherence.cpp:2893-3091`), exercised by
  `tests/test_f80_hierarchical_writewatch.cpp`.
- `PlacedShadowSlabAllocator` (`include/blackwall/gpu/placed_shadow_slab_allocator.h`,
  `src/gpu/placed_shadow_slab_allocator.cpp`), exercised by
  `tests/test_placed_shadow_slab_allocator.cpp`.

`git grep ShadowSlabPool` finds it only in the two coherence files and the F80
test; no runtime source under `src/` calls it. `git grep PlacedShadowSlabAllocator`
finds it only in `CMakeLists.txt`, its header, source and test. Neither class
mentions the other. The F80 entry in `docs/AAA_READINESS.md` states that the
slab pool is a decision layer the D3D12.X shim does not call yet. Both
allocators are therefore unwired: no runtime D3D12 path uses either one.

The Issue #700 decision comment in the header and the PR #710 description said
that `ShadowSlabPool` was the runtime D3D12 shadow slab pool used by the
coherence layer and that removing it would break that layer. The tree
contradicts that claim, and the line references in that comment were also off.
PR #710 was merged by its author with no other maintainer's review recorded
(CONTRIBUTING section 1.2); that is a process follow-up separate from the
technical decision.

## Decision

Both allocators remain in the tree for now, with neither presented as a runtime
component. `ShadowSlabPool` is the thread-safe pool owned by the coherence
layer (mutex, stable uint32_t slots that Trim never reuses, live-placement
table, Release/Trim/Reset/GetStats). `PlacedShadowSlabAllocator` is the
thread-hostile, device-free lane allocator from issue #682 (Status returns,
stable int64_t slab ids across compaction,
Allocate/Free/RetireUnusedSlabs/Stats). This decision binds the follow-up:
whichever allocator gets the first runtime call site becomes the single slab
pool, and the other is removed in the same or the next change. No new call
site may target both.

## Consequences

- Both components are maintained and tested separately until the wiring
  follow-up, with their defects fixed independently (issue #715 fixed the
  `PlacedShadowSlabAllocator` head split, retire self-move, standalone Free
  validation and decision record).
- The duplicate design stays visible and is not used to justify a runtime
  claim: no document describes either allocator as wired.
- A future runtime call site must pick one allocator and delete the other
  rather than adding a third or wiring both.
- Process follow-up: PR #710 was merged without another maintainer's review
  record, contrary to CONTRIBUTING section 1.2; maintainers should keep to the
  cross-review rule for later changes.
