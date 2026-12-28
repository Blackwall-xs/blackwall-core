# Doc notes for issue 1221

[[entry]]
title = d3d12_xs: move COM cache-record reuse check before shader translation and proxy allocation
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-c
order = 1221
text <<BLACKWALL_TEXT
- [x] **d3d12_xs: move COM cache-record reuse check before shader translation and proxy allocation ([Issue #1221](https://github.com/Blackwall-xs/blackwall-core/issues/1221), `n/com-reuse-before-translation`):** round 55F found the #1219 COM cache-record reuse check ran after shader stage translation and kept-description/proxy allocation, so a reused record still paid the translation path and allocated a fresh proxy. **The pre-translation key.** `blackwall::gpu::ComGraphicsCacheRecordKey` (`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`) is the device-free key folded from the raw console-stage digests, render target count and formats, depth-stencil format, sample count and root signature digest, so the record can be looked up before any stage is translated. **The shim.** `CreateGraphicsPipelineStateBody` computes that key before translation and kept-description allocation, admits it through `ComPsoCacheRecord`, and on `kReuse` returns the held `XboxD3D12SimpleObjectProxy` with one reference, without translating a stage, allocating a kept description or allocating a new proxy; on `kRefused` it answers E_OUTOFMEMORY before translation. The COM device map now holds the proxies keyed by the pre-translation key, each proxy carries `com_record_key` so a bind still marks the same record, and a sweep persists through the proxy's state digest before releasing it. On a cache miss and with both class B switches off the creation path is unchanged. **Tests and docs.** `tests/test_com_cache_record_residency.cpp` is extended with the pre-translation key checks (stable key, every folded field changes it, a render target slot past the count is ignored); no CTest target is added. `docs/ENV_SWITCHES.md` and `src/runtime/settings_catalog.cpp` describe the early lookup. *(Phase C)*
BLACKWALL_TEXT

[[entry]]
title = 2026-12-27 (Session, n/com-reuse-before-translation - COM cache-record reuse check before translation and proxy allocation, issue #1221)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1221
text <<BLACKWALL_TEXT
- **2026-12-27 (Session, `n/com-reuse-before-translation` - COM cache-record reuse check before translation and proxy allocation, issue `#1221`):** round 55F showed the #1219 COM reuse check ran after shader stage translation and proxy/kept-description allocation, so a reused cache-desc record still took the expensive path. `blackwall::gpu::ComGraphicsCacheRecordKey` (`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`) is the device-free pre-translation key over the raw console-stage digests, target formats, sample count and root signature digest. `CreateGraphicsPipelineStateBody` now admits that key before translation and kept-description allocation; `kReuse` returns the held `XboxD3D12SimpleObjectProxy` with one reference, `kRefused` answers E_OUTOFMEMORY before translation, and a created proxy is stored in the COM map under the same key with `com_record_key` carried for the draw mark and the sweep persisting through the proxy's state digest. Cache-miss behavior and both class B switches off are unchanged. `tests/test_com_cache_record_residency.cpp` gains the pre-translation key checks; no new CTest target is added. *Honest gaps:* device-free evidence only and no title run on this branch.
BLACKWALL_TEXT

[[entry]]
title = Issue #1221: COM cache-record reuse check before shader translation and proxy allocation
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1221
text <<BLACKWALL_TEXT
* **Issue #1221 (`n/com-reuse-before-translation`):** `blackwall::gpu::ComGraphicsCacheRecordKey` (`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`) is the pre-translation COM cache-record key folded from the raw console-stage digests, target formats, sample count and root signature digest. `CreateGraphicsPipelineStateBody` admits it before shader stage translation and kept-description allocation, returns the held `XboxD3D12SimpleObjectProxy` on a reuse with no translation or new allocation, answers the created-state ceiling before translation, and stores created proxies under the same key while a sweep persists through the proxy's state digest. `tests/test_com_cache_record_residency.cpp` is extended with the key checks and no CTest target is added. *Honest gaps:* device-free proof only and no title was run.
BLACKWALL_TEXT
