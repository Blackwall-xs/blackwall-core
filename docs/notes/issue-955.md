# Doc notes for issue 955

[[entry]]
title = CI: per-job timeout-minutes on every CI job
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 955
text <<BLACKWALL_TEXT
- [x] **CI: per-job `timeout-minutes` on every CI job ([Issue #955](https://github.com/Blackwall-xs/blackwall-core/issues/955), `n/ci-per-job-timeouts`):** `.github/workflows/ci.yml` ran every job against GitHub's default ceiling with no per-job bound, so a hung job consumed a full runner slot instead of aborting. **The bound.** Every job under `jobs:` now sets `timeout-minutes` sized from observed healthy runtimes with generous headroom: `gates` 10, `build-and-test` 30, `stage4-bench` 20, `cpu-shader-linux` 20, `xmem-mapping-linux` 15, `vulkan-portable-linux` 15, `sanitizers-linux` 30 (unchanged), `live-gpu-windows` 30 and `live-vulkan-linux` 30. `docs/TESTING.md` documents the table and the rule that a timeout is raised only when observed healthy runtime approaches the ceiling, and `tests/test_tools_gates.py` (`TestWorkflowTimeouts`) asserts every job defines a positive integer `timeout-minutes` and that a synthetic job missing it is rejected.
BLACKWALL_TEXT

