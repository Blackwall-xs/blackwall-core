---
id: V4
title: Command queue and PresentX instrumentation proof of concept
track: poc
stage: 2
status: done
issue: 29
blocked_by: [E3]
requires_gates: []
feeds_gates: []
repo: blackwall-plan-tasks
files: [docs/plan/tasks/pocs/V04-command-queue-instrumentation-poc.md, exp/queue-instrumentation/]
profile: [GPU]
adrs: []
---

# V4 - Command queue and PresentX instrumentation proof of concept

## What to build

A proof of concept implementing an instrumented run that logs plane count, presenting queue, and frame token per present (from E3's next step). The PoC builds a logging proxy table with page-wide thunk table, classifies argument shapes, and performs substitution proofs (stub the present, stub the signal, correlate the frame token). Success is measured by logged plane count, presenting queue identity, and frame token correlation per present.

## Scope

**In scope:**
- Logging proxy table with page-wide thunk table
- Argument-shape classification
- Substitution proofs (stub present, stub signal, correlate frame token)
- PresentX call shape logging (planeCount, plane parameter blocks, optional present block)
- ExecuteCommandListsX and Signal/Wait logging
- Metrics: plane count per present, presenting queue, frame token correlation

**Out of scope:**
- Full command queue implementation (that is stage 3 core)
- Game command stream data (only synthetic test data)

## Acceptance criteria

- [x] Logging proxy table captures PresentX calls
- [x] Plane count logged per present
- [x] Presenting queue identity logged per present
- [x] Frame token correlated across present/signal/wait
- [x] Substitution proofs validate present/signal behavior
- [x] Metrics recorded: plane count, presenting queue, frame token correlation
- [x] No game data accessed or included

## Outcome

Implemented in PR #36 (branch pocs/v4-queue-instrumentation). This task
completes when that PR merges; until then the code lives on the branch, not on
main. The PoC delivers a logging proxy table with a page-wide thunk table
(exp/queue-instrumentation/proxy.*), argument-shape classification
(exp/queue-instrumentation/classifier.*), PresentX call capture with plane
count, presenting queue identity, and frame token per present, ExecuteCommandLists
and Signal/Wait logging, metrics (plane count per present, presenting queue,
frame token correlation), and substitution proofs (stub present, stub signal,
frame-token correlation). All seven acceptance criteria pass with synthetic
data; local gates G1-G3 pass. No game data is accessed or included.
