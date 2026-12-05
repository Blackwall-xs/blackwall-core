# XMem memory mapping (N4)

The runner-side implementation of the memory design studied in `E5` and
proved in `V2`: the console has one page table for CPU and GPU memory, and a
title's game virtual address must not be translated by the host.

This page documents the mapping engine. The per-adapter D3D12 heap plan
arrives in the next stage, and the `blackwall xmem-selftest` command that
exercises the engine end to end arrives after that.

The code lives in `include/blackwall/kernel/xmem_mapping.h` and
`src/kernel/xmem_mapping.cpp`. Tests live in `tests/test_xmem_mapping.cpp`.
No title binary, asset, offset or capture is used by either.

## What it does

- **Virtual allocator.** Reserve, commit, decommit and release with 64 KiB and
  2 MiB page sizes. A reservation made at a hint is placed exactly at that
  address or refused. A reservation without a hint comes from a high identity
  arena.
- **Physical page frames.** PFNs are 64 KiB frame indices grouped in 2 MiB
  clusters (32 frames). A full-cluster request is contiguous and aligned.
  Backing is a pagefile section created on first use, so a 13.5 GiB logical
  pool costs only the clusters a title touches.
- **Identity mapping.** The address returned to the title is the host address.
  On Windows the page store is mapped at that exact address with
  `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)`. Where that API set is missing the
  allocator still reserves at the same address but copies page contents
  between the store and private committed pages, and counts the copies.
- **Map, scatter and unmap.** PFNs are mapped one per 64 KiB page. Scatter
  accepts a different PFN per address. Unmap preserves the reservation so the
  range can be mapped again.
- **Metrics.** Per-operation count, total and maximum nanoseconds for reserve,
  commit, decommit, release, map, unmap and scatter. Copied bytes are recorded
  in total and per frame; `BeginFrame`/`EndFrame` roll the per-frame counter.

## Runner integration

None in this stage: no runner code constructs the engine yet, so nothing in it
runs during `blackwall boot`. The tests construct their own store, allocator
and metrics block.

## Limits

- Not a title run. Nothing here proves AAA title memory behaviour.
- 2 MiB pages are allocated and tracked as clusters, but the platform view is
  still mapped in 64 KiB placeholders. There is no single 2 MiB view yet.
- The copy fallback has snapshot semantics per view: two virtual aliases of one
  PFN sync on unmap and remap, not live. The exact Windows path is shared
  memory and has no copy.
- The existing `xgameruntime` / `xmem.dll` shim page table remains in place.
  Routing guest XMem calls through this engine is a later stage and would
  change current title behaviour.
- Per-frame copied bytes are rolled by the caller. There is no frame boundary
  hook in the current guest loop.
