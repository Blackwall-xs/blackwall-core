---
id: X0                 # the track prefix (M, E, V, N) + number; sub-tasks add a letter (V3a)
title: Short name in sentence case
track: study           # bench | study | poc | core
# kind: parent         # only for a task split into sub-tasks; it is never claimed itself
stage: 1               # 0 foundation, 1 studies, 2 proofs of concept, 3 core, 4 fidelity
status: open           # open | done | dropped; changes only in the PR that closes the task
issue: 0               # the GitHub issue that tracks the live state
blocked_by: []         # task IDs that must be done before this one starts
requires_gates: []     # gates that must be green before this one starts
feeds_gates: []        # gates this task produces evidence for
repo: blackwall-plan-tasks # where the work happens: blackwall-plan-tasks | blackwall-core | blackwall-site
files: []              # files this task writes
profile: []            # RE | Rust | GPU | measurement | infra | CI
adrs: []               # ADRs this task must respect
---

# X0 - Short name

## What to build

The end-to-end result, in two to four sentences: what exists when the task
is done that did not exist before, and why the plan needs it.

## Scope

**In scope:**
- ...

**Out of scope:**
- ...

## Acceptance criteria

- [ ] ...

## Outcome

(filled by the PR that closes the task: what was proven, with numbers, and
the next step)
