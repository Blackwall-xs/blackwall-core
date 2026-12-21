# Doc notes for issue 950

[[entry]]
title = CI: RDNA2 GPU conformance triage on the shared Windows runner
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 950
text <<BLACKWALL_TEXT
- [x] **CI: RDNA2 GPU conformance triage on the shared Windows runner ([Issue #950](https://github.com/Blackwall-xs/blackwall-core/issues/950), `n/ci-conformance-triage`):** the `build-and-test` job now runs `ctest --test-dir build -R test_rdna2_gpu_conformance --output-on-failure` with `BLACKWALL_CONFORMANCE_TRIAGE=1` and `BLACKWALL_CONFORMANCE_BASELINE=tests/fixtures/conformance/baseline.json`, captures the `[blackwall-conformance-findings]` line to `conformance-findings.json` and uploads it as the `conformance-findings` artifact. Triage exits non-zero on a new finding; `BLACKWALL_CONFORMANCE_ALLOW_NEW` is not set in CI. The live half's whole-test and partial skip lines stay intact, so the CTest skip budget still matches `EXPECTED_SKIPS`. Discrete-adapter conformance triage stays a manual hardware step: `live-gpu-windows` runs the same triage on the real discrete adapter only when a maintainer dispatches it (`workflow_dispatch` with `live_gpu_windows=true`) and uploads its findings with the `live-gpu-windows-evidence` artifact. `docs/TESTING.md` and `docs/RDNA2_GPU_CONFORMANCE.md` document both lanes, and `tests/test_tools_gates.py` pins the workflow step and its baseline path.
BLACKWALL_TEXT

[[entry]]
title = 2026-12-21 (Session, n/ci-conformance-triage - CI conformance triage step, issue #950)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 950
text <<BLACKWALL_TEXT
- **2026-12-21 (Session, `n/ci-conformance-triage` - CI conformance triage step, issue `#950`):** the shared Windows runner (`build-and-test`) now runs `ctest --test-dir build -R test_rdna2_gpu_conformance --output-on-failure` with `BLACKWALL_CONFORMANCE_TRIAGE=1` and `BLACKWALL_CONFORMANCE_BASELINE=tests/fixtures/conformance/baseline.json`, captures the `[blackwall-conformance-findings]` line to `conformance-findings.json` and uploads it as the `conformance-findings` artifact. Triage exits non-zero on a new finding. Discrete-adapter triage stays manual on `live-gpu-windows`.
BLACKWALL_TEXT

[[entry]]
title = Issue #950: CI RDNA2 GPU conformance triage on the shared Windows runner
doc = docs/HANDOFF.md
section = handoff/milestones
order = 950
text <<BLACKWALL_TEXT
* **Issue #950 (`n/ci-conformance-triage`):** the `build-and-test` CI job now runs the RDNA2 GPU conformance runner against the checked-in findings baseline (`BLACKWALL_CONFORMANCE_TRIAGE=1` with `BLACKWALL_CONFORMANCE_BASELINE=tests/fixtures/conformance/baseline.json`), captures the `[blackwall-conformance-findings]` line to `conformance-findings.json` and uploads it as the `conformance-findings` artifact. Discrete-adapter conformance triage stays a manual hardware step on `live-gpu-windows`.
BLACKWALL_TEXT
