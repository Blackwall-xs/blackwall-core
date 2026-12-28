# Issue #1235: avoid allocating a fresh cache-desc record and proxy on early COM reuse hits

Branch: `n/com-reuse-skip-cachedesc` off main `396a1bc0`.

PR: https://github.com/Blackwall-xs/blackwall-core/pull/1236

## What was done

- Added `blackwall::gpu::ComCacheDescRecordKey` / `ComCacheDescKeyInputs`
  (`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`), the
  device-free pre-translation key of a pipeline-cache description record, folded
  from the root signature digest, the record size, the block count and each
  block's raw code and copied metadata digest and size.
- Added `blackwall::gpu::ClassifyCacheDescRecordAnswer` /
  `CacheDescRecordCounts` (`include/blackwall/gpu/pipeline_pool.h`,
  `src/gpu/pipeline_pool.cpp`): a reuse hit counts as a reuse only and never
  moves `g_pso_cache_created` or the created depth-only counter, a built state
  keeps counting as created and depth-only when it is, and a refusal counts as
  failed only.
- `src/shims/d3d12_xs_shim.cpp`:
  - `AdmitComCacheRecord` is the shared COM cache-record admission (ceiling
    log, ceiling refusal, reuse lookup and counters).
  - `CreatePipelineStateCacheDescBody` admits the raw record key right after
    the block scan and metadata copy when `ComPsoCacheRecordArmed()`. A reuse
    hit hands back the held `XboxD3D12SimpleObjectProxy` with one reference and
    returns before the fixed-function decode, the input-signature decode, any
    block translation, the description build and the creation call, so it
    allocates no proxy, kept description or translated module and does not move
    `g_pso_cache_created`. A created record is admitted under the same raw
    record key and handed to the creation body as a pre-admission.
  - `CreateGraphicsPipelineStateBody` takes an optional `ComRecordPreAdmission`
    and skips its own admission when the caller admitted the request, keeping
    the caller's key as the store and draw-mark key. A record that leaves the
    record path before the creation call rolls its admission back through a
    local RAII guard; a failed build is rolled back by the existing admission
    RAII in the creation body.
  - With both class B switches (`BLACKWALL_PSO_EVICT`,
    `BLACKWALL_PIPELINE_CREATED_CEILING`) off, nothing in the early path runs
    and the record path is unchanged.
- Tests: `tests/test_com_cache_record_residency.cpp` extended device-free with
  the record key checks and the answer classifier checks; the new WARP probe in
  `tests/test_d3d12_xs_cache_decoder.cpp` creates two identical records with the
  cache-record path armed and checks `Created` stays 1, `ComReused` is 1 and
  `Refused` is 0. No CTest target is added.
- Docs: `docs/ENV_SWITCHES.md` and `src/runtime/settings_catalog.cpp` rows for
  the two class B switches describe the record key and the counting rule;
  `docs/notes/issue-1235.md` renders into `docs/AAA_READINESS.md`,
  `docs/TIER3_PROGRESS.md` and `docs/HANDOFF.md` through the generators.

## Figures

- No new CTest target, no new export and no new switch: 263/263 Windows CTest
  targets, 278 managed targets, 468/468 opcodes, 604 exports unchanged.

## Verification

- Configure and build (Release MSVC 19.44 x64 Ninja, project sccache wrapper,
  `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`): configure clean; targets
  `test_com_cache_record_residency` and `test_d3d12_xs_cache_decoder` built
  clean (191/191 steps), `test_settings_catalog` built clean.
- `test_com_cache_record_residency.exe`: exit 0.
- `test_d3d12_xs_cache_decoder.exe`: exit 0, all checks passed, including the
  new WARP reuse probe.
- `test_settings_catalog.exe`: exit 0.
- `test_d3d12_xs_abi` was not built locally: at HEAD the test source fails
  under warnings-as-errors with the pre-existing C4127 at
  `tests/test_d3d12_xs_abi.cpp:1007`, a file this change does not touch (the
  same failure is recorded in the issue #1103 note).
- `git diff --check`: clean; U+2014 in added lines: 0; no `tools/__pycache__`.
- `python tools/check_test_labels.py`: PASS (278 managed targets).
- `python tools/generate_status.py --check`: up to date (opcodes=468 of 468,
  exports=604, tests 263/263 targets, 258 passed, 4 skipped on WARP).
- `python tools/check_gates.py G1 G2 G3 G4 G5 G6 G7`: all PASS.
- `PYTHONDONTWRITEBYTECODE=1 python -m pytest tests/test_tools_gates.py -q -p
  no:cacheprovider`: 160 passed, 33 subtests passed.

## Honest gaps

- No title was run on this branch; the effect on the 8600 to 8900 removal window
  from round 55G is left to the next title round.
- The early admission names the plain graphics chain role because the
  depth-only shape is only known after the stages are translated; the
  description-level admission keeps its depth-only role.
- Live evidence is WARP only, plus the device-free classifier checks, and the
  full CTest suite was left to CI.

## PR CI checks (PR #1236, run 52074333395)

- `build-and-test`: pass, 5m26s. The first attempt failed in the post-CTest
  `Boot the probe with the frame log armed` step on a WARP teardown access
  violation in `d3d10warp.dll` after 120 frames were presented; both CTest
  batches had passed 100% (83 and 179). The job was rerun once and passed, so
  the failure was a WARP teardown flake on a path this change does not arm.
- `Gates G1-G4`: pass, 30s.
- `Linux ASan and UBSan (portable host targets)`: pass, 5m48s.
- `Stage 4 bench report`: pass, 3m8s.
- `Vulkan portable (Linux)`: pass, 22s.
- `cpu-shader-linux`: pass, 1m25s.
- `xmem-mapping-linux`: pass, 20s.
- `Live GPU lane (Windows D3D12, manual)`: skipping.
- `Live Vulkan lane (Linux, manual)`: skipping.
