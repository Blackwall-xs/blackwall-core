# Doc notes for issue 670

[[entry]]
title = Generated shared baseline header lines and a G4 hand-edit gate (Issue #670, n/generate-shared-baseline-header-lines
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 56
text <<BLACKWALL_TEXT
- [x] **Generated shared baseline header lines and a G4 hand-edit gate ([Issue #670](https://github.com/Blackwall-xs/blackwall-core/issues/670), `n/generate-shared-baseline-header-lines`):** the CTest baseline lines in `docs/AAA_READINESS.md`, `docs/HANDOFF.md` and `docs/TIER3_PROGRESS.md` are now one generated block per document between `BLACKWALL_BASELINE` markers, written by `tools/generate_status.py` from the Windows target count recomputed from `CMakeLists.txt` and the managed-target counts of the G6 label contract; PRs add only their own entries, `CONTRIBUTING.md` section 9 states the rule, gate G4 fails when a block or baseline line is hand-edited, earlier per-branch figures are frozen in `docs/BASELINE_HISTORY.md`, and `tests/test_tools_gates.py` covers the render, the hand-edit failure and a two-branch merge. No CTest target added.

BLACKWALL_TEXT

[[entry]]
title = Issue #670 (n/generate-shared-baseline-header-lines
doc = docs/HANDOFF.md
section = handoff/milestones
order = 4
text <<BLACKWALL_TEXT
* **Issue #670 (`n/generate-shared-baseline-header-lines`):** the shared baseline header lines in `docs/AAA_READINESS.md`, `docs/HANDOFF.md` and `docs/TIER3_PROGRESS.md` are generated blocks written by `tools/generate_status.py` from `CMakeLists.txt` and the G6 label contract, so PRs stop rewriting them and merge without conflicts on those lines. Gate G4 fails on a hand-edited block or a branch-specific baseline line, the rule is in `CONTRIBUTING.md` section 9, earlier figures are frozen in `docs/BASELINE_HISTORY.md`, and `tests/test_tools_gates.py` covers it. No CTest target added.
BLACKWALL_TEXT

[[entry]]
title = Generated shared baseline header lines and a G4 hand-edit gate (issue #670, n/generate-shared-baseline-header-lines
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 5
text <<BLACKWALL_TEXT
- [x] **Generated shared baseline header lines and a G4 hand-edit gate (issue `#670`, `n/generate-shared-baseline-header-lines`):** the CTest baseline lines in `docs/AAA_READINESS.md`, `docs/HANDOFF.md` and `docs/TIER3_PROGRESS.md` are one generated block per document between `BLACKWALL_BASELINE` markers, written by `tools/generate_status.py` from the Windows target count recomputed from `CMakeLists.txt` and the managed-target counts of the G6 label contract; PRs add only their own entries, gate G4 fails on a hand-edited block or a branch-specific baseline line, earlier per-branch figures are frozen in `docs/BASELINE_HISTORY.md`, and `tests/test_tools_gates.py` covers the render, the boundary and error cases, the hand-edit failure and a two-branch merge. No CTest target added.
BLACKWALL_TEXT
