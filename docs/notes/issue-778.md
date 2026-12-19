# Doc notes for issue 778

[[entry]]
title = Runtime: remove the dead BLACKWALL_PIPELINE_WARMUP switch row
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 78
text <<BLACKWALL_TEXT
- [x] **Runtime: remove the dead BLACKWALL_PIPELINE_WARMUP switch row ([Issue #778](https://github.com/Blackwall-xs/blackwall-core/issues/778), `n/runtime-give-blackwall-pipeline-warmup`):** the settings catalog and `docs/ENV_SWITCHES.md` published a runner switch whose own note said it had no reader in the runner tree, which is the drift the G7 reader-site gate exists to stop. Class A: the constant `kPipelineWarmupEnvVar` (`include/blackwall/gpu/pipeline_pool.h`), the catalog row (`src/runtime/settings_catalog.cpp`), the switch-table row (`docs/ENV_SWITCHES.md`), the expected-type entry (`tests/test_settings_catalog.cpp`) and the cache-classification entry (`src/gpu/warm_manifest.cpp`) are deleted, and the header comment above the remaining pipeline switches no longer says "the two switches". Class B was evaluated and rejected: the tree has no pool warm-up policy to bind the name to (the honest gap of issue #525 still records that no in-run PSO preloader exists), so giving it a reader would have invented new unmeasured behaviour outside the issue's goal, and the name was born without a reader in F9. No behaviour change: `blackwall settings-catalog` no longer lists a row that says it has no reader, and the settings catalog, ENV_SWITCHES and `WarmEnvSwitchClassifications` drift tests stay green. The branch sits on the merged `origin/main` at `24ab61fc` and adds no CTest target, so the merged tree carries **224/224** Windows CTest targets and 232 managed targets (224 `win32`, 8 `linux-safe`, 61 `cpu`, 171 `gpu`, 9 `vulkan`). Phase E stays 100% (10.0% weighted) and Total AAA Title Readiness recalculates to 100.0% (35.0 + 25.0 + 15.0 + 15.0 + 10.0 = 100.0%). *Honest gaps:* the removal is verified by the tool gates and the existing settings-catalog and warm-manifest drift tests; the full CTest suite is reported on the PR. *(Phase E stays at 100%; no new CTest target)*
BLACKWALL_TEXT

[[entry]]
title = Runtime: remove the dead BLACKWALL_PIPELINE_WARMUP switch row
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 10
text <<BLACKWALL_TEXT
- **2026-12-19 (Session, `n/runtime-give-blackwall-pipeline-warmup` - remove the dead BLACKWALL_PIPELINE_WARMUP switch row, issue `#778`):** the settings catalog and `docs/ENV_SWITCHES.md` published a runner switch whose own note said it had no reader in the runner tree, which is the drift the G7 reader-site gate exists to stop. Class A: removed the constant `kPipelineWarmupEnvVar` (`include/blackwall/gpu/pipeline_pool.h`), the catalog row (`src/runtime/settings_catalog.cpp`), the switch-table row (`docs/ENV_SWITCHES.md`), the expected-type entry (`tests/test_settings_catalog.cpp`) and the cache-classification entry (`src/gpu/warm_manifest.cpp`); the header comment above the remaining pipeline switches now reads "the switches" instead of "the two switches". Class B was evaluated and rejected because the tree has no pool warm-up policy to bind the name to (no in-run PSO preloader exists, the honest gap of issue #525), so a reader would have been invented behaviour outside the issue's goal. No behaviour change: `blackwall settings-catalog` lists no row that says it has no reader, and `test_settings_catalog` and `test_i532_warm_manifest` stay green. The branch sits on the merged `origin/main` at `24ab61fc` and adds no CTest target, so the merged tree stays at **224/224** Windows CTest targets and 232 managed targets (224 `win32`, 8 `linux-safe`, 61 `cpu`, 171 `gpu`, 9 `vulkan`); Phase E stays 100% and Total AAA Title Readiness stays 100.0% (35.0 + 25.0 + 15.0 + 15.0 + 10.0). *Honest gaps:* the removal is evidenced by the gates and the drift tests; the full CTest run is reported on the PR.
BLACKWALL_TEXT

[[entry]]
title = Runtime: remove the dead BLACKWALL_PIPELINE_WARMUP switch row
doc = docs/HANDOFF.md
section = handoff/milestones
order = 24
text <<BLACKWALL_TEXT
* **Issue #778 (`n/runtime-give-blackwall-pipeline-warmup`):** class A removal of the dead `BLACKWALL_PIPELINE_WARMUP` switch row. The constant `kPipelineWarmupEnvVar` (`include/blackwall/gpu/pipeline_pool.h`), the catalog row (`src/runtime/settings_catalog.cpp`), the switch-table row (`docs/ENV_SWITCHES.md`), the expected-type entry (`tests/test_settings_catalog.cpp`) and the cache-classification entry (`src/gpu/warm_manifest.cpp`) are deleted, so `blackwall settings-catalog` lists no row that says it has no reader. Class B (parse the switch in the warm-cache path) was rejected because no pool warm-up policy exists to bind it to; no behaviour change and no CTest target added, the merged tree stays at 224/224 Windows CTest targets and 232 managed targets.
BLACKWALL_TEXT
