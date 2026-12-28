# Doc notes for issue 1241

[[entry]]
title = d3d12_xs: repair early COM cache-desc reuse key (com_reused still 0 after #1238)
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-c
order = 1241
text <<BLACKWALL_TEXT
- [x] **d3d12_xs: repair early COM cache-desc reuse key (com_reused still 0 after #1238) ([Issue #1241](https://github.com/Blackwall-xs/blackwall-core/issues/1241), `n/com-reuse-key-repair`):** round 55I ran the #1238 metadata exclusion (locally merged in side main as `025b8247`) and still reported `com_reused=0` with `com_created` around 5530, while round 55G before #1235 had 7914 reuses. The record dumps showed why: the record's two leading structure blocks change between repeated requests for one record (the fixed-function and input-signature blobs carry different words), and the #1235 key folded every block of the record, so every early admission missed even with the metadata removed. **The stable key.** `blackwall::gpu::ComCacheDescKeyInputs` and `ComCacheDescRecordKey` (`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`) now fold only the root signature digest, the stage-slot block count and each stage-slot block's raw code digest and size, and the fixed-function shape (render target count and formats, depth-stencil format, sample count), matching the stable fields of the #1221 key. The two leading structure blocks, the copied metadata and the record size word are not part of the key. `CreatePipelineStateCacheDescBody` decodes the leading fixed-function block before the key (no translation and no allocation), tags the lead blocks and folds only the stage-slot blocks, and still returns the held `XboxD3D12SimpleObjectProxy` on `kReuse` before any block translation, description build or proxy allocation, without moving the created counters. Created, miss and both-switch-off behavior are unchanged. **Tests and docs.** `tests/test_com_cache_record_residency.cpp` checks the stable key fields and a repeated record that increments reuse and not the created count; `tests/test_d3d12_xs_cache_decoder.cpp` sends a second WARP record with changed leading structure blocks and the same stages and expects `Created=1`, `ComCreated=1`, `ComReused=1` and `Refused=0`. No CTest target is added. `docs/ENV_SWITCHES.md` and `src/runtime/settings_catalog.cpp` describe the stable early key. *(Phase C)*
BLACKWALL_TEXT

[[entry]]
title = 2026-12-28 (Session, n/com-reuse-key-repair - repair early COM cache-desc reuse key, issue #1241)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1241
text <<BLACKWALL_TEXT
- **2026-12-28 (Session, `n/com-reuse-key-repair` - repair early COM cache-desc reuse key, issue `#1241`):** round 55I ran with the #1238 metadata exclusion (locally merged in side main as `025b8247`) and still showed `com_reused=0` and about 5530 created states, against 7914 reuses in round 55G. The record dumps showed the leading fixed-function and input-signature structure blocks differ between repeated requests, and the #1235 key folded every block, so the early admission always missed. `blackwall::gpu::ComCacheDescKeyInputs` and `ComCacheDescRecordKey` (`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`) now fold only the root signature digest, the stage-slot code digests and sizes, and the fixed-function shape; the leading structure blocks, the copied metadata and the record size word are excluded. `CreatePipelineStateCacheDescBody` decodes the fixed-function block before the key and folds only the stage-slot blocks, and a `kReuse` still returns the held proxy with no translation or proxy allocation and no created count movement. `tests/test_com_cache_record_residency.cpp` gains the stable key and repeated-record checks, and `tests/test_d3d12_xs_cache_decoder.cpp` repeats a WARP record with different structure block bytes and expects `ComCreated=1`, `ComReused=1`, `Created=1`; no CTest target is added. *Honest gaps:* no title was run on this branch, and the effect on the next first-frame created-wall round is for the side chat to measure.
BLACKWALL_TEXT

[[entry]]
title = Issue #1241: repair early COM cache-desc reuse key
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1241
text <<BLACKWALL_TEXT
* **Issue #1241 (`n/com-reuse-key-repair`):** `blackwall::gpu::ComCacheDescRecordKey` (`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`) now folds only the root signature digest, the stage-slot code digests and sizes, and the fixed-function shape; the leading fixed-function and input-signature structure blocks, the copied metadata and the record size word are excluded because they vary between repeated requests and made round 55H and 55I report `com_reused=0` (the #1238 metadata exclusion is locally merged in side main as `025b8247`). `CreatePipelineStateCacheDescBody` decodes the fixed-function block before the key and folds only the stage-slot blocks; a `kReuse` still returns the held proxy with no translation or proxy allocation and the created counters stay put. `tests/test_com_cache_record_residency.cpp` and `tests/test_d3d12_xs_cache_decoder.cpp` cover the stable key and a WARP repeat with changed structure blocks; no CTest target is added. *Honest gaps:* device-free and WARP evidence only, and no title was run on this branch.
BLACKWALL_TEXT
