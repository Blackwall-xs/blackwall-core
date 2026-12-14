---
id: M1
title: Benchmark harness (frame time, page-op cost, bytes copied per frame)
track: bench
stage: 4
status: done
issue: 34
blocked_by: []
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/bench/M01-benchmark-harness.md]
profile: [Bench, GPU]
adrs: []
---

# M1 - Benchmark harness

## What to build

Build the benchmark harness for stage 4 fidelity and reach. Measures frame time, page-op cost, and bytes copied per frame across integrated and discrete adapters. Provides the measurement set that would confirm the Stage 2 PoC decisions and stage 3 core design.

## Scope

**In scope:**
- Frame time measurement harness
- Page-op cost measurement (from V2/XMem)
- Bytes copied per frame measurement
- Integrated vs discrete adapter comparison
- Per-title measurement reporting

**Out of scope:**
- Title-specific optimization (per title, stage 4 ongoing)
- Performance regression tracking (can be added later)

## Acceptance criteria

- [x] Frame time measurement works
- [x] Page-op cost measurement works
- [x] Bytes copied per frame measurement works
- [x] Integrated vs discrete adapter comparison reported
- [x] Per-title measurement reporting format defined

## Outcome

Delivered and merged into `blackwall-core` `main` via
[PR #56](https://github.com/Blackwall-xs/blackwall-core/pull/56)
("feat(bench): M1 benchmark harness (frame time, page ops, copies, adapters)",
merge commit `c69bbf6`, merged 2026-12-06T19:16:31Z). Class B: a new library
module, a new test suite and a new tool (`blackwall_bench`); no existing
behaviour changes and the harness runs only when `blackwall_bench` is invoked.

The harness measures frame time, page-op cost and bytes copied per frame per
adapter in a synthetic frame loop, and defines the per-title reporting format:
the JSON schema `blackwall.bench.title/1` plus its text twin in
`docs/BENCHMARKS.md`. That format, not a stored report, is the deliverable - no
report file is committed.

What PR #56 evidences: 40/40 CTest targets passing on Windows, Release, MSVC x64
with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` (the CI configuration), new tests
`test_bench_frame_time`, `test_bench_memory_cost`, `test_bench_report` and
`test_bench_workload`; gates G1, G2 and G3 pass; all four CI checks green on the
head.

What it does not prove:

- No title ran and no GPU frame was submitted. The frame loop measures N4's
  allocator, page store and rung policy, not a game's frame, and the staging
  copy is a memcpy through the page store, not a GPU upload.
- The three arms ADR 0004 names (`r1-rung2-vs-rung3`, `r2-rung3-faults`,
  `r3-rowmajor-sample`) are named by the harness and **unrun**; no range-class
  evidence level moves because of this task.
- This host has no integrated adapter: DXGI reports one discrete adapter (AMD
  Radeon RX 6750 XT) and one software adapter (Microsoft Basic Render Driver),
  so the integrated-vs-discrete comparison is a synthetic path proved by
  `test_bench_report`, and the report says so in its own `note`.
- Page map and scatter costs are covered by `test_xmem_mapping`, not by this
  workload.

Left open by design: performance regression tracking, and per-title
optimisation. Each of the five acceptance criteria below is evidenced by PR #56.
