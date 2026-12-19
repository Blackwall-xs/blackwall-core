# Doc notes for issue 606

[[entry]]
title = Stage 4 perf-gate baseline follow-up (Issue #606, n/perf-gate-baseline-followup
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 44
text <<BLACKWALL_TEXT
- [x] **Stage 4 perf-gate baseline follow-up ([Issue #606](https://github.com/Blackwall-xs/blackwall-core/issues/606), `n/perf-gate-baseline-followup`):** `tools/stage4_baseline.json` now carries structured host fields (`host.cpu_count`, `host.ram_class`, `host.adapter`) beside the ceilings and states the hidden-regression margin plainly; the `real regressions still fail` claim is removed. `tools/stage4_perf_gate.py` rejects a report or baseline whose `schema` or `title_id` is wrong, missing or null, and rejects `null`/string/bool readings, `-Infinity` readings and huge finite readings. Tests cover title_id/schema mismatches and missing edge cases in `tests/test_stage4_perf_gate.py`. `docs/BENCHMARKS.md` sections 6.2, 6.5, 6.6 and 7 and the baseline update procedure are reconciled (files, evidence, measured spread, host).

BLACKWALL_TEXT
