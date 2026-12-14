---
id: N3
title: D3D12.X to PC D3D12 translation layer
track: core
stage: 3
status: done
issue: 32
blocked_by: [E2, E3, E4, V1, V3]
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/core/N03-d3d12x-translation-layer.md, include/blackwall/gpu/d3d12x_translate.h, src/gpu/d3d12x_translate.cpp, src/shims/d3d12_xs_shim.cpp, tests/test_d3d12x_translate.cpp, docs/D3D12X_TRANSLATION.md]
profile: [Core, GPU]
adrs: []
---

# N3 - D3D12.X to PC D3D12 translation layer

## What to build

Implement the D3D12.X to PC D3D12 translation layer for the runner. Based on E2 (device vtable, role map, anchor methods), E3 (command queues, PresentX, ExecuteCommandListsX, Signal/Wait), E4 (descriptors, heaps, translation strategies), V1 (shader translator PoC), and V3 (descriptor translation PoC). Translates console D3D12.X calls to PC D3D12 without emulating console hardware.

## Scope

**In scope:**
- Device creation and vtable mapping (role-based, no slot numbers from binary)
- Command queue translation (ExecuteCommandListsX, Signal/Wait, GetDesc)
- PresentX translation (plane parameter blocks, flip-model DXGI swap chain)
- Descriptor heap translation (three strategies from V3)
- Shader translation integration (V1 output: DXIL)
- Console vs PC differences documented and handled

**Out of scope:**
- Console hardware emulation (non-goal per PLAN.md)
- Game-specific offsets, sizes, slot numbers (game data, out of scope)

## Acceptance criteria

- [x] Device creation translated from console D3D12.X to PC D3D12
- [x] Command queue calls translated (ExecuteCommandListsX, Signal/Wait)
- [x] PresentX translated (plane 0 into flip-model DXGI swap chain)
- [x] Descriptor heap translation uses V3 strategies
- [x] Shader translation integrates V1 DXIL output
- [x] No slot numbers, offsets, or sizes from game binary included

## Outcome

All five stacked stages are merged into `main` (squash, 2026-12-05): #28 role maps, anchors and resolver (791 lines); #34 device and command queue (402); #31 present path (341); #32 descriptors (505); #33 shader contract (372). Every stage is class B behind `BLACKWALL_D3D12X_TRANSLATE`, off by default, so none changes runtime behaviour on its own. Each PR passed the repository gates (local build and ctest, 30/30) and CI (build-and-test plus pr-hygiene) before its merge; `main` was green at 5267eed afterwards. Covers device creation and command queue translation, PresentX into a flip-model DXGI swap chain, descriptor heaps on the V3 strategies, V1 DXIL shader output integration, and no slot number, offset or size taken from the game binary. Design notes: `docs/D3D12X_TRANSLATION.md` in the core repository. Tracks plan issue #32 (N3).
