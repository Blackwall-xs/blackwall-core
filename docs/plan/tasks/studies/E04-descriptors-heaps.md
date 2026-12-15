---
id: E4
title: Descriptors and resource heaps #13
track: study
stage: 1
status: done
issue: 13
blocked_by: [E2]
requires_gates: []
feeds_gates: []
repo: blackwall-plan-tasks
files: [docs/plan/re/descriptors-heaps.md]
profile: [RE, GPU]
adrs: []
---

# E4 - Descriptors and resource heaps

## What to build

A reverse engineering report documenting how descriptors are raw addresses on the console (GPU address equal to CPU address), how descriptor heaps are placed and translated, and how a CBV pointing outside PC buffers crashes the device (INVALID_CALL). The report goes in `docs/plan/re/descriptors-heaps.md` with evidence level. Descriptor sizes and offsets seen in the title binary are game data under `AGENTS.md` section 4, so neither this file nor the report records the values (decision taken in review of PR #2).

## Scope

**In scope:**
- Document the console descriptor layout by kind (views, samplers)
- Document descriptor heap creation and translation
- Document the CBV problem with game memory addresses vs PC

**Out of scope:**
- Implement descriptors (core task)
- Record descriptor sizes or offsets taken from the binary: game data under `AGENTS.md` section 4

## Acceptance criteria

- [x] Report in `docs/plan/re/descriptors-heaps.md`
- [x] Descriptor layout documented, with no size or offset taken from the binary
- [x] Console vs PC problems recorded
- [x] Evidence level assigned

## Outcome

Completed in `docs/plan/re/descriptors-heaps.md` (overall evidence level B):
- Documented the handle model split: console CPU and GPU descriptor handles are documented as the address of the descriptor, PC handles are opaque and valid only inside a device-owned heap.
- Documented descriptor layout by kind without any binary size or offset: mixed CBV/SRV/UAV view heaps with a single increment, separate sampler heaps, and CPU-only RTV/DSV heaps; every view descriptor stores a GPU VA of a resource.
- Documented heap creation on both platforms and three translation strategies (real heap plus mirror, shadow memory with bind-time translation, VA identity), with handle resolution for heaps, hand-built tables and unmapped addresses.
- Recorded the CBV failure the task calls `INVALID_CALL` on its three paths: `CreateConstantBufferView` with a title address (public `CREATE_CONSTANT_BUFFER_VIEW_INVALID_RESOURCE`, error #649, on a `void` call), raw console descriptor bytes in a shader-visible heap (GPU fault, no API error), and a root CBV (no descriptor, deferred fault).
- Recorded the dependency on `E3` for rewriting table handles in the command stream.
- Next step: the Stage 2 proof of concept answers the five questions in section 9, starting with the per-path CBV failure symptom per host GPU and the per-bind cost of bind-time translation.
