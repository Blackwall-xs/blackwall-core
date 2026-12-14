---
id: M3
title: Stage 4 performance measurement framework
track: bench
stage: 4
status: open
issue: 90
blocked_by: []
requires_gates: []
feeds_gates: []
repo: blackwall-plan-tasks
files: [docs/plan/tasks/bench/M03-stage4-performance-measurement.md]
profile: [measurement, CI]
adrs: []
---

# M3 - Stage 4 performance measurement framework

## What to build

Set up the performance measurement scaffolding for Stage 4 (Fidelity and reach): a repeatable way to measure frame time, page-op cost, bytes copied per frame, rendered vs presented fps, RAM and commit, and a resolution ladder, all gated per title. The first title is GTA VI (`E:\Jogos\GTA6.Xbox.v1.0.2.1-CYBERLEEK`), which must not be read or included in any repository.

## Scope

**In scope:**
- Extend the M1/M2 benchmark harness (`blackwall-core`) with Stage 4 measurement targets
- Define per-title metrics and the "measured per title" gate
- Wire the benchmark harness into CI so each title run produces a comparable report
- No game data, assets, executables or captures in any repository

**Out of scope:**
- Any title run or game data in this repo
- Title-specific optimizations (those are separate core tasks)

## Acceptance criteria

- [ ] Performance measurement targets added to the benchmark harness
- [ ] Per-title metrics defined (frame time, fps, RAM, commit, resolution ladder)
- [ ] CI can run a benchmark and produce a report
- [ ] Gates G1-G3 pass on the PR head
- [ ] No personal paths, binaries, or game assets in the diff

## Outcome

(filled by the PR that closes the task: what was proven, with numbers, and the next step)
