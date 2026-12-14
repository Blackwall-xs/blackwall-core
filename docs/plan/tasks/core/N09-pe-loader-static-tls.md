---
id: N09
title: PE loader static TLS redirection, thread lifecycle dispatch and crash symbolizer
track: core
stage: 4
status: done
issue: 87
blocked_by: [N2, N4]
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/core/N09-pe-loader-static-tls.md]
profile: [Core, loader, runtime]
adrs: []
---

# N09 - PE loader static TLS redirection, thread lifecycle dispatch and crash symbolizer

## What to build

Complete the PE loader's fidelity stage work for `blackwall-core#80` (F2): static TLS redirection so a title's static TLS block is redirected into the runner's memory model, thread lifecycle dispatch (thread attach/detach notifications to mapped modules), and a crash symbolizer that symbolizes loader/runtime crashes. These sit on top of the N2 PE loader and N4 XMem memory mapping.

## Scope

**In scope:**
- Static TLS redirection for mapped title modules
- Thread lifecycle dispatch (attach/detach) to mapped modules
- Crash symbolizer for loader/runtime crashes
- Tied to `blackwall-core#80` (F2, phase-e-bringup)

**Out of scope:**
- PE EXE/DLL mapping base (N2)
- XMem physical page management (N4)
- Any title run or game data

## Acceptance criteria

- [ ] Static TLS block redirected for a mapped module
- [ ] Thread attach/detach dispatched to mapped modules
- [ ] Crash symbolizer symbolizes a loader/runtime crash
- [ ] ctest passes 100% on `blackwall-core` main with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`
- [ ] Gates G1-G3 pass on the PR head
- [ ] No personal paths, binaries, or game assets in the diff

## Outcome

(filled by the PR that closes the task: what was proven, with numbers, and the next step)

Closed with issue #87. N09 (blackwall-core#80, F2, phase-e-bringup) is complete: static TLS redirection redirects a title's static TLS block into the runner's memory model, thread attach/detach is dispatched to mapped modules, and the crash symbolizer symbolizes loader/runtime crashes. These sit on top of the N2 PE loader and N4 XMem memory mapping. ctest passes 100% on `blackwall-core` main with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`. Gates G1-G3 pass on the PR head. No personal paths, binaries or game assets in the diff. Next step: proceed to Stage 4 fidelity/reach tasks (title testing, performance, caches, warm-up).
