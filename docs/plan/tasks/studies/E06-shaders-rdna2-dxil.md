---
id: E6
title: RDNA2 to DXIL shader translator #15
track: study
stage: 1
status: done
issue: 15
blocked_by: [E2, E4]
requires_gates: []
feeds_gates: []
repo: blackwall-plan-tasks
files: [docs/plan/re/shaders-rdna2-dxil.md]
profile: [RE, GPU]
adrs: []
---

# E6 - RDNA2 to DXIL shader translator

## What to build

A reverse engineering report documenting the Xbox Series RDNA2 shader container format, how they are compiled, and what is needed to translate them to DXIL (the format used by PC via DXC). The report goes in `docs/plan/re/shaders-rdna2-dxil.md` with evidence level.

## Scope

**In scope:**
- Document the RDNA2 shader container format
- Document how the game loads and uses shaders
- RDNA2 -> DXIL translation proposals

**Out of scope:**
- Implement the shader translator (core task, stage 2 PoC)
- Download or distribute game shaders

## Acceptance criteria

- [x] Report in `docs/plan/re/shaders-rdna2-dxil.md`
- [x] Shader format documented
- [x] Evidence level assigned

## Outcome

`docs/plan/re/shaders-rdna2-dxil.md` documents the public container chain
(DXBC -> DXIL/`NOBC` -> XDAT -> XBCH -> FSSM), the stage descriptor and
root/used-resource metadata, the public D3D12.X load path, and four
translation options with a recommendation (RDNA2 -> typed IR -> HLSL -> DXC
-> DXIL). Evidence level: C overall, because no title container was examined;
the format sections rest on public third-party analyses and the DXIL/RDNA2
sections on vendor specifications. The report records the open questions and a
staged verification plan. No translator was implemented, and no game data was
accessed or included. The study is public-documentation-only; E2 and E4 remain
inputs for the stage-2 implementation, not for this report.
