# Doc notes for issue 1196

[[entry]]
title = pipeline: arm the resident graphics state sweep by default with a named ceiling
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 1196
text <<BLACKWALL_TEXT
- [x] **pipeline: arm the resident graphics state sweep by default with a named ceiling ([Issue #1196](https://github.com/Blackwall-xs/blackwall-core/issues/1196), `n/pipeline-resident-state-sweep-default`):** the residency tracker and persist-then-evict sweep existed but stayed off by default. `PsoEvictionSwitchFromValue` (`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`) resolves an unset `BLACKWALL_PSO_EVICT` against the boot mode (armed on an interactive boot, off elsewhere), keeps explicit off spellings (`0`, `off`, `false`, `no`) off and arms any other value as before. The shim reads `BLACKWALL_HEADLESS=0` as the interactive boot and resolves the documented ceiling through `BLACKWALL_PSO_RESIDENT_MAX` (4096 by default). `SweepPsoResidency` writes each cold state blob before release, counts evictions and refused evictions, and logs `resident_before` and `resident_after`; `D3D12XBOX_PIPELINE_CACHE_STATS` gains `PsoEvictionRefused` beside `PsoColdEvictions`. Verified in `tests/test_d3d12_pipeline_worker_pool.cpp` (switch resolution and a synthetic sequence crossing the ceiling that releases only a persisted cold state and keeps one whose persist failed). No CTest target is added. Phase E stays 100% (10.0% weighted); Total AAA Title Readiness recalculates to 100.0% (35.0 + 25.0 + 15.0 + 15.0 + 10.0 = 100.0%). *(Phase E)*
BLACKWALL_TEXT
