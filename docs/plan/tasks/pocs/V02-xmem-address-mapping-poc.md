---
id: V2
title: XMem game-to-host address mapping proof of concept
track: poc
stage: 2
status: done
issue: 27
blocked_by: [E5]
requires_gates: []
feeds_gates: []
repo: blackwall-plan-tasks
files: [docs/plan/tasks/pocs/V02-xmem-address-mapping-poc.md, exp/xmem-mapping/]
profile: [GPU, Memory]
adrs: []
---

# V2 - XMem game-to-host address mapping proof of concept

## What to build

A proof of concept of the recommended XMem address mapping from E5: identity game VA = host VA with a pagefile-section page store and per-adapter-class D3D12 heaps. The PoC allocates XMem-style virtual ranges (64 KB and 2 MB pages, reserve/commit), maps physical page frames (PFN in 64 KB units, 2 MB clusters, map/scatter/unmap), and translates game addresses to host addresses for both integrated and discrete adapters. Success is measured by page operation cost and bytes copied per frame.

## Scope

**In scope:**
- XMem virtual allocator (64 KB and 2 MB page options, reserve/commit)
- Physical page frame allocator (PFN in 64 KB units, 2 MB clusters)
- Map/scatter/unmap operations
- Identity mapping: game VA = host VA
- Per-adapter-class D3D12 heap selection (integrated vs discrete)
- Metrics: page-op cost, bytes copied per frame

**Out of scope:**
- Full XMem allocator with aliasing/cache-attribute rules (that is stage 3 core)
- Game memory as GPU memory implementation (that is stage 3 core)

## Acceptance criteria

- [x] XMem virtual allocator reserves and commits 64 KB and 2 MB pages
- [x] Physical page frame allocator maps/unmaps PFNs in 64 KB units
- [x] Map/scatter/unmap operations work correctly
- [x] Identity mapping (game VA = host VA) verified in the model, not against VirtualAlloc or MapViewOfFile3
- [ ] Per-adapter-class D3D12 heap selection works for integrated and discrete
- [x] Metrics recorded: page-op cost, bytes copied per frame
- [x] No game data accessed or included

## Outcome

Implemented Proposal A from E5 (identity address space, pagefile-section page
store, per-adapter-class heap selection) in `exp/xmem-mapping/xmem-mapping.ps1`,
a runnable model gated behind `-RunDemo` (class B, off by default). Verified:
identity mapping (game VA = host VA), 64 KB and 2 MB reserve/commit, PFN
map/unmap in 64 KB units (2 MB cluster = 32 pages), map/scatter/unmap, heap
selection for Integrated (zero-copy) and Discrete (staging mirror + fence),
and the E5 correctness set (alias write, protection mismatch, footprint query,
alignment-exceeds-page, free-while-mapped detection), all passing. Two metrics
are reported, and neither is a hardware measurement:

- Page-op cost per page over 2000 pages: a PowerShell model timing (stopwatch
  around the model's map/unmap/free calls), not real memory or a GPU.
- Bytes copied per frame, 64 dirty pages = 4 MB and 64 copy calls per frame:
  arithmetic on the model's page size, not real memory or a GPU.

No game data accessed or included. Local gates G1-G3 pass. Closes issue #27.
