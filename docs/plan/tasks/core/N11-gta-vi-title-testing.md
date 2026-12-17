---
id: N11
title: GTA VI title bring-up and testing
track: core
stage: 4
status: open
issue: 274
blocked_by: [N10]
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/core/N11-gta-vi-title-testing.md]
profile: [GPU, measurement, runtime]
adrs: []
---

# N11 - GTA VI title bring-up and testing

## What to build

Run the first title (GTA VI) end-to-end through the Blackwall runner and measure fidelity and reach per title. This is the Stage 4 gate: "Measured per title." The title lives at `<game folder>` and must not be read, copied, or included in any repository.

## Status

Open as of 2026-12-17. The live state is tracked by
[#274](https://github.com/Blackwall-xs/blackwall-core/issues/274) (reach a first frame),
[#275](https://github.com/Blackwall-xs/blackwall-core/issues/275) (30 fps on a discrete AMD GPU),
[#354](https://github.com/Blackwall-xs/blackwall-core/issues/354) (bounded loop counters in the RDNA2
DXIL emitter) and [#421](https://github.com/Blackwall-xs/blackwall-core/issues/421) (guest-internal
workstream on the first-frame path). The pre-fold `issue: 91` belonged to an unrelated change merged
in the core repository and was not this task. The latest page record is
[`docs/TITLE_BRINGUP.md`](../../../TITLE_BRINGUP.md) (2026-12-08): no frame was reached. Later
attempts are recorded in [#272](https://github.com/Blackwall-xs/blackwall-core/issues/272) and
[#273](https://github.com/Blackwall-xs/blackwall-core/issues/273), and in
[`reports/i333-early-init-barrier-2026-12-14.md`](../../../../reports/i333-early-init-barrier-2026-12-14.md);
still no frame. The acceptance criteria below stay unchecked.

## Scope

**In scope:**
- Build and run the runner against the GTA VI title (locally, not in CI)
- Measure frame time, rendered vs presented fps, and fidelity per title
- Report blockers, crashes, and missing API surface as blackwall-core issues
- No game data, assets, executables or captures in any repository

**Out of scope:**
- Title-specific optimizations (follow-up tasks)
- Publishing any build (ADR 0003: no release until a title runs end to end)

## Acceptance criteria

- [ ] GTA VI boots to a frame (or a documented blocker if it does not)
- [ ] Frame time and fps measured and recorded
- [ ] Fidelity gaps documented as blackwall-core issues
- [ ] ctest passes 100% on `blackwall-core` main with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`
- [ ] Gates G1-G3 pass on the PR head
- [ ] No personal paths, binaries, or game assets in the diff

## Outcome

(filled by the PR that closes the task: what was proven, with numbers, and the next step)
