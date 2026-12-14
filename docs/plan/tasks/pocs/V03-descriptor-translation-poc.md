---
id: V3
title: Descriptor translation proof of concept
track: poc
stage: 2
status: done
issue: 28
blocked_by: [E4]
requires_gates: []
feeds_gates: []
repo: blackwall-plan-tasks
files: [docs/plan/tasks/pocs/V03-descriptor-translation-poc.md, exp/descriptor-translation/]
profile: [GPU]
adrs: []
---

# V3 - Descriptor translation proof of concept

## What to build

A proof of concept of the three descriptor translation strategies from E4: (1) real heap + mirror, (2) shadow memory + bind-time translation, (3) VA identity. The PoC implements each strategy and measures the per-bind cost of bind-time translation and the CBV failure symptom per host GPU (three paths: CreateConstantBufferView with a title address, raw console descriptor bytes in a shader-visible heap, root CBV).

## Scope

**In scope:**
- Three translation strategies implemented side by side
- Handle resolution for heaps, hand-built tables, and unmapped addresses
- CBV failure modelled on all three paths
- Metrics: per-bind cost of bind-time translation, CBV failure symptom per host GPU

**Out of scope:**
- Full descriptor heap implementation (that is stage 3 core)
- Game descriptor data (only synthetic test data)

## Acceptance criteria

- [x] All three translation strategies implemented
- [x] Handle resolution works for heaps, hand-built tables, unmapped addresses
- [x] CBV failure modelled on all three paths (title address, raw bytes, root CBV)
- [x] Metrics recorded: per-bind cost of bind-time translation, CBV failure symptom per host GPU
- [x] No game data accessed or included

## Outcome

V3 done. Implemented in `exp/descriptor-translation/` (synthetic data only,
no game data accessed or included):

- All three translation strategies implemented side by side: (1) real heap
  plus mirror, (2) shadow memory + bind-time translation, (3) VA identity
  (identity path depends on E5 and is flagged as such).
- Handle resolution works for heaps, hand-built title tables, and unmapped
  / stale handles (diagnostic, not a crash).
- CBV INVALID_CALL modelled on all three paths: CreateConstantBufferView
  with a title address (debug layer #649; call returns void), raw console
  descriptor bytes in a shader-visible heap (GPU fault / device removal / hang,
  no API error), root CBV (device removal or fault at execution). It is
  modelled, not reproduced: no D3D12 device is used, so the per-path symptom is
  the E4 expected-symptom model pending a host run.
- Metrics recorded: per-bind bind-time translation cost (nanoseconds per bind
  measured in the PoC harness; host-verified timing pending a D3D12 device)
  and CBV failure symptom per host GPU class (expected-symptom model,
  measured_on_host=false pending a host run).
- Local gates G1-G3 pass. Class B PR #37 (pocs/v3-descriptor-translation ->
  main), off by default. Merge requires cross-review by another maintainer.
  Closes issue #28.
