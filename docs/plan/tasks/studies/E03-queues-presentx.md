---
id: E3
title: Command queues and PresentX #12
track: study
stage: 1
status: done
issue: 12
blocked_by: [E1, E2]
requires_gates: []
feeds_gates: []
repo: blackwall-plan-tasks
files: [docs/plan/re/queues-presentx.md]
profile: [RE, GPU]
adrs: []
---

# E3 - Command queues and PresentX

## What to build

A reverse engineering report documenting the console command queues: which queue calls the game makes (Signal, Wait, GetDesc, ExecuteCommandListsX, PresentX), what each one does, and how the console queue differs from the PC queue. The report goes in `docs/plan/re/queues-presentx.md` with evidence level. Slot numbers and offsets seen in the title binary are game data under `AGENTS.md` section 4, so neither this file nor the report records the values (decision taken in review of PR #2).

## Scope

**In scope:**
- Document the method and tooling used to map the console command queue vtable
- Document PresentX behaviour (render target copy from plane 0 to DXGI swap chain)
- Document ExecuteCommandListsX and Signal/Wait behaviour

**Out of scope:**
- Implement queues (core task)
- Record slot numbers or offsets taken from the binary: game data under `AGENTS.md` section 4

## Acceptance criteria

- [x] Report in `docs/plan/re/queues-presentx.md` with the method used to map the queue
- [x] PresentX behaviour documented
- [x] Evidence level assigned
- [x] No slot number or offset from the binary in the report

## Outcome

The report is [`docs/plan/re/queues-presentx.md`](../../re/queues-presentx.md), at
overall evidence level B. It records the mapping method (a logging proxy table,
argument-shape classification, then substitution proofs), the console queue
against the PC queue row by row, the submission and fence calls, and the
`PresentX` path including the plane parameter block, the display-resource
contract, and the copy of plane 0 into a flip model swap chain.

Level B rests on Microsoft's public documentation and public GDK sample code
that agree with each other. Every title-specific question stays C: how many
planes the title presents, whether it submits through the documented call or
the console variant, and whether the extras on the console variants are ever
non-zero. The report records no slot number, offset, size or enum value, by
design.

Next step: one instrumented run that logs plane count, presenting queue and
frame token per present. That moves the C rows and answers the first three
open questions without touching game data.
