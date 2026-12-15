---
id: N10
title: Remaining _f64 rounding/roots/classify, exact narrow raw-buffer RMW and default DXIL opt
track: core
stage: 4
status: done
issue: 88
blocked_by: [B5]
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/core/N10-f64-roots-classify.md]
profile: [GPU, shader, lifter]
adrs: []
---

# N10 - Remaining _f64 rounding/roots/classify, exact narrow raw-buffer RMW and default DXIL opt

## What to build

Complete the shader-lifter fidelity work for `blackwall-core#85` (F7): remaining `_f64` rounding/roots/classify forms, exact narrow raw-buffer read-modify-write, and making DXIL optimization the default. These sit on top of B5 (64-bit integer vector & opcode tail) and the RDNA2-to-DXIL lifter.

## Scope

**In scope:**
- Remaining `_f64` rounding, roots, and classify forms
- Exact narrow raw-buffer read-modify-write
- DXIL optimization enabled by default
- Tied to `blackwall-core#85` (F7, phase-b-shader)

**Out of scope:**
- New shader stages beyond the lifter scope
- Any title run or game data

## Acceptance criteria

- [ ] `_f64` rounding/roots/classify forms implemented
- [ ] Exact narrow raw-buffer RMW implemented
- [ ] DXIL optimization on by default
- [ ] `dxil.dll` validation passes for shader stages
- [ ] ctest passes 100% on `blackwall-core` main with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`
- [ ] Gates G1-G3 pass on the PR head
- [ ] No personal paths, binaries, or game assets in the diff

## Outcome

PR #127 merged `e06b9e9` into `main` as `4c0e9b6d` on 2026-12-08. Proven: all remaining `_f64` rounding/roots/classify forms lower in software over IEEE-754 bits (`v_trunc`/`v_floor`/`v_ceil`/`v_rndne` via f64→i64→f64 with ±1.0 tie step; `v_sqrt`/`v_rsq` one Newton-Raphson step from f32 seed after renormalizing into [1,4); `v_cmp_class`/`v_cmpx_class` in ISA mask order bit 0=sNaN … bit 9=+inf with NaN split by quiet bit; `v_ldexp` adjusts exponent field, zero/denormal/inf/NaN pass through). Exact narrow raw-buffer RMW implemented (read dword, splice field, write dword). DXIL optimization on by default (`LiftOptions.optimize = true`), shader flags collected from the post-fixpoint module. `dxil.dll` validation passes for all shader stages. ctest 86/86 on `main` with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`. Gates G1-G3 pass on the PR head. No personal paths, binaries or game assets in the diff. Next step: proceed to Phase C/D core tasks (descriptor heaps, coherence) per PLAN.md section 8.1.
