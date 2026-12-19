# Doc notes for issue 201

[[entry]]
title = F55 - Wire F47 COPY-Queue Feeding, Async Relay AVX2 UAV Diffing, GPU-Owned Alias Pools, and 8 MiB Write-Watch Coalescing (Issue #201, n/f55-wire-f4...
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-d
order = 8
text <<BLACKWALL_TEXT
- [x] **F55 - Wire F47 COPY-Queue Feeding, Async Relay AVX2 UAV Diffing, GPU-Owned Alias Pools, and 8 MiB Write-Watch Coalescing ([Issue #201](https://github.com/Blackwall-xs/blackwall-core/issues/201), `n/f55-wire-f47-coherence-live`):** connects the F47 device-free planning layer (`CopyQueueFeeder`, `DiffUavReadback`, `PlanAliasPoolPacking`) into live command submission in `src/shims/d3d12_xs_shim.cpp` and `src/gpu/coherence.cpp`. Routes staged uploads through `CopyQueueFeeder` onto a dedicated `D3D12_COMMAND_LIST_TYPE_COPY` queue with fence handoff before graphics/compute consumption. Offloads GPU-to-CPU UAV readbacks onto an async relay thread outside the submission lock; snapshots pre-readback bytes and writes back only changed byte runs via `DiffUavReadback` (AVX2 byte-run merge) so concurrent CPU writes are never clobbered. Creates host heaps from `PlanAliasPoolPacking` plans and marks pass-lifetime alias pools GPU-owned (skipping CPU shadow copy-back/refresh ping-pong). Adds 8 MiB gap coalescing (`ask_ahead`) for `GetWriteWatch` dirty-page queries. Comprehensive unit & integration tests in `tests/` cover overlapping CPU/GPU writes (no clobber), alias-pool zero-copy-back, and write-watch coalescing.
BLACKWALL_TEXT
