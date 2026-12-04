---
name: Defect / Regression Report
about: Report a build, CTest, shader validation, or runtime defect
title: "fix: <short bug summary>"
labels: bug, ready
---

## Summary

(Clear description of the failure, crash code, or CTest regression.)

## Reproduction

* **Command / Test:** `<ctest / executable / commit SHA>`
* **Expected:**
* **Actual:**

## Acceptance Criteria

- [ ] Claim this issue before coding (`in-progress` label + assignee)
- [ ] Root cause fixed cleanly on a `fix/<slug>` branch
- [ ] Regression test added and `ctest --test-dir build --output-on-failure` passes **100%**
- [ ] Opened PR against `main` filling `.github/pull_request_template.md` and closing this issue (`Closes #<number>`)
