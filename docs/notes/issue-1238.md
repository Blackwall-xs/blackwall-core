# Doc notes for issue 1238

[[entry]]
title = d3d12_xs: make the early COM cache-desc reuse key stable so repeated requests reuse instead of creating
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-c
order = 1238
text <<BLACKWALL_TEXT
- [x] **d3d12_xs: make the early COM cache-desc reuse key stable so repeated requests reuse instead of creating ([Issue #1238](https://github.com/Blackwall-xs/blackwall-core/issues/1238), `n/com-reuse-key-stable`):** round 55H on main 3fedfd5a showed `com_reused=0` while `com_created` climbed to 5531 and `com_swept=1475`, where round 55G before #1235 had 7914 reuses. The early pipeline-cache description record key folded in the record's copied metadata digest and size, which the console cache walker moves between requests, so repeated draws produced different early keys and #1235's no-allocation reuse path never hit. **The stable key.** `blackwall::gpu::ComCacheDescKeyInputs` and `ComCacheDescRecordKey` (`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`) now fold only the root signature digest, record size, block count and each block's raw code digest and size; the copied metadata is excluded from the reuse identity, matching the #1221 raw-stage reuse semantics. `CreatePipelineStateCacheDescBody` still copies metadata for decoding, and its early admission still runs before any block is translated, description built or proxy allocated; on `kReuse` it returns the held `XboxD3D12SimpleObjectProxy` without moving `g_pso_cache_created` or `g_com_record_created`. Created and miss behavior and both-switch-off behavior are unchanged. **Tests and docs.** `tests/test_com_cache_record_residency.cpp` checks the key over the code and shape fields and that a repeated key admits once and reuses with the created count unchanged; `tests/test_d3d12_xs_cache_decoder.cpp` repeats the record with different copied metadata bytes and still expects `ComCreated` at 1, `ComReused` at 1 and `Created` at 1. No CTest target is added. `docs/ENV_SWITCHES.md` and `src/runtime/settings_catalog.cpp` describe the stable key. *(Phase C)*
BLACKWALL_TEXT

[[entry]]
title = 2026-12-28 (Session, n/com-reuse-key-stable - stable early COM cache-desc reuse key, issue #1238)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1238
text <<BLACKWALL_TEXT
- **2026-12-28 (Session, `n/com-reuse-key-stable` - stable early COM cache-desc reuse key, issue `#1238`):** round 55H showed `com_reused=0` with `com_created=5531` and `com_swept=1475`, against 7914 reuses in round 55G, because the #1235 early record key included the copied metadata digest and size, which vary per request as the console cache walker moves that memory. `blackwall::gpu::ComCacheDescKeyInputs` and `blackwall::gpu::ComCacheDescRecordKey` (`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`) now fold only the root signature digest, record size, block count and each block's raw code digest and size; `CreatePipelineStateCacheDescBody` stops hashing the copied metadata for the key while keeping the copy for decoding, so repeated records reach the early `kReuse` return and allocate no proxy or kept description. Created and miss behavior and both-switch-off behavior are unchanged. `tests/test_com_cache_record_residency.cpp` covers the stable key and the repeated-key reuse count, and `tests/test_d3d12_xs_cache_decoder.cpp` repeats a record with moved metadata bytes and still expects `ComCreated=1`, `ComReused=1` and `Created=1`; no new CTest target is added. *Honest gaps:* no title was run on this branch, and the live effect on the 8600 to 8900 removal window is left to the next title round.
BLACKWALL_TEXT

[[entry]]
title = Issue #1238: stable early COM cache-desc reuse key
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1238
text <<BLACKWALL_TEXT
* **Issue #1238 (`n/com-reuse-key-stable`):** `blackwall::gpu::ComCacheDescRecordKey` (`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`) folds only the root signature digest, record size, block count and each block's raw code digest and size, excluding the volatile copied metadata that made round 55H miss every early reuse. `CreatePipelineStateCacheDescBody` keeps the metadata copy for decoding but no longer hashes it into the key; the early reuse return still hands back the held proxy without translating or allocating and without moving the created counters, and created, miss and both-switch-off behavior are unchanged. `tests/test_com_cache_record_residency.cpp` and `tests/test_d3d12_xs_cache_decoder.cpp` cover the stable key and a repeated record whose copied metadata differs; no CTest target is added. *Honest gaps:* device-free and WARP evidence only, and no title was run.
BLACKWALL_TEXT
