---
id: E5
title: XMem and console physical memory #14
track: study
stage: 1
status: done
issue: 14
blocked_by: [E1]
requires_gates: []
feeds_gates: []
repo: blackwall-plan-tasks
files: [docs/plan/re/xmem-memoria-fisica.md]
profile: [RE]
adrs: []
---

# E5 - XMem and console physical memory

## What to build

A reverse engineering report documenting how the console XMem allocates physical pages, how the game treats game memory as GPU memory, and how to map game memory addresses to PC resources. The report goes in `docs/plan/re/xmem-memoria-fisica.md` with evidence level.

## Scope

**In scope:**
- Document physical page allocation by XMem
- Document the "game memory = GPU memory" problem
- Address mapping proposals

**Out of scope:**
- Implement XMem (core task)

## Acceptance criteria

- [x] Report in `docs/plan/re/xmem-memoria-fisica.md`
- [x] Physical page allocation documented
- [x] Evidence level assigned

## Outcome

The report documents the XMem page allocator (64 KB page frames, 2 MB
clusters, map and scatter maps, partial free, aliasing and cache-attribute
rules), the console property that game memory is GPU memory, and three
address mapping proposals with a comparison. Evidence level C: 461 lines
from 7 public sources, no title run. The proposal keeps game and host
addresses identical and translates only for the GPU.

Next step: a class B PoC that runs the correctness set in section 4.7 of the
report on an integrated and a discrete adapter, and records page operation
cost and bytes copied per frame.
