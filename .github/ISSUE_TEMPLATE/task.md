---
name: Implementation Task
about: Propose or track a staged Blackwall implementation task (n/, v/, fix/, m/)
title: "[Stage] <short task title>"
labels: task, ready
---

## Goal

(One or two sentences describing what exists or works once this issue closes.)

## Stage & Branch

* **AAA Readiness Stage:** `<ID>` (see `docs/AAA_READINESS.md`)
* **Recommended Branch:** `<prefix>/<slug>` (branched from `origin/main`)
* **Primary Target Files:** `<file list>`
* **Sources of the Behaviour:** `<ISA manual sections, public API documentation, retail-data test vectors>`

## Acceptance Criteria

- [ ] Claim this issue before coding (`in-progress` label + assignee)
- [ ] Clean-room C++20 implementation (~400 changed LOC target; zero game data, zero user home-directory paths)
- [ ] Unit/integration tests added in `tests/` (`dxil.dll` validation for shader stages)
- [ ] `ctest --test-dir build --output-on-failure` passes **100%** (`0` failures)
- [ ] `docs/AAA_READINESS.md` updated in the PR (`[x]` checked, phase % and Total AAA Readiness recalculated)
- [ ] Opened PR against `main` filling `.github/pull_request_template.md` and closing this issue (`Closes #<number>`)
