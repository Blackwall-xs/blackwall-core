# Issue #1204: memory: a low-RAM host class that shortens idle release windows and caps held pipeline state

## What landed

- Branch: `n/memory-low-ram-host-class`, PR #1212 (open, not merged).
- `include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`: `HostMemoryClass`, `HostMemoryClassMode`, `HostMemoryClassLimits`, the `BLACKWALL_HOST_MEMORY_CLASS` switch (auto, on, off; default auto), the pure derivation, the host RAM query, the process resolver and the one `[Blackwall][host-memory]` log line.
- Thresholds and limits: below 24 GiB physical RAM is the low-RAM class. Low-RAM limits: 2 second idle release window instead of 5, spare-heap trimmer armed without `BLACKWALL_TRIM_SPARE_HEAP`, 512 MiB ceiling on the pipeline book's held shader-bytes proxy instead of no class ceiling. Standard class, unreadable RAM (zero) and explicit off keep today's constants.
- `src/gpu/pipeline_pool.cpp`: `WarmStartPreloadCeiling` gains `held_state_ceiling_bytes` and the `held_state_refused` / `held_state_refused_bytes` counters; a state above the ceiling is refused and counted without latching the stop.
- `src/gpu/pipeline_warmup.cpp`: the in-run preload and offline warm-up resolve the process host memory class and pass the ceiling into the preload ceiling.
- `src/runtime/spare_heap_trim.cpp`, `include/blackwall/runtime/spare_heap_trim.h`: the pump applies the class idle age and trim arming each tick and exposes the resolved limits and idle age; `SpareHeapTrimEnabled()` honours the class.
- `src/runtime/settings_catalog.cpp`, `docs/ENV_SWITCHES.md`, `tests/test_settings_catalog.cpp`, `src/gpu/warm_manifest.cpp`: the switch row, catalog row, expected type row and runtime-only warm classification.
- `tests/test_low_ram_class.cpp`, `CMakeLists.txt`: new device-free CTest target `test_low_ram_class` (`win32;cpu`).
- `tests/test_i752_spare_heap_trim.cpp`, `tests/test_spare_heap_trim.cpp`: pin `BLACKWALL_HOST_MEMORY_CLASS=off` in the existing trimmer tests so a low-RAM CI runner keeps the old off default there.
- Docs: `docs/notes/issue-1204.md` rendered into `docs/AAA_READINESS.md`, `docs/TIER3_PROGRESS.md`, `docs/HANDOFF.md`; `python tools/generate_status.py` rerun. Three stale figure lines in past reports refreshed for the new profile (261 Windows targets, 276 managed targets).

## Verification

- `git diff --check`: clean; U+2014 in added lines: 0.
- `python tools/check_test_labels.py`: PASS (276 managed targets: 261 win32, 15 linux-safe, 96 cpu, 180 gpu, 18 vulkan).
- `python tools/generate_status.py --check`: up to date (261/261 targets).
- `python tools/check_gates.py G1 G2 G3 G4 G5 G6 G7`: all PASS.
- `PYTHONDONTWRITEBYTECODE=1 python -m pytest tests/test_tools_gates.py -q -p no:cacheprovider`: 148 passed, 23 subtests passed.
- Local Release MSVC 19.44.35207 x64 Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`: `test_low_ram_class`, `test_settings_catalog`, `test_i752_spare_heap_trim`, `test_spare_heap_trim`, `test_d3d12_pipeline_worker_pool`, `test_i532_warm_manifest`, `test_pipeline_pool` built and passed. Full CTest not run locally.

## PR checks (run 51951303721, head 62ad36c1)

- Gates G1-G4: pass
- build-and-test: pass
- Stage 4 bench report: pass
- cpu-shader-linux: pass
- xmem-mapping-linux: pass
- Vulkan portable (Linux): pass
- Linux ASan and UBSan (portable host targets): pass
- Live GPU lane (Windows D3D12, manual): skipping
- Live Vulkan lane (Linux, manual): skipping

First run (51949903626) failed `test_spare_heap_trim` on the low-RAM CI runner because the auto class now arms the trimmer; the second commit pins the class off in the existing trimmer tests and the rerun passed.

## Honest gaps

- No retail title was run; all evidence is device-free tests.
- The 24 GiB boundary, 2 second idle window and 512 MiB ceiling are uncalibrated defaults.
- The class ceiling applies at the pipeline book hold accounting only.
- The spare-heap trimmer arms only where its probes exist.
- The full CTest suite was left to CI (it passed there, 179/179 tests at the runner label set, 100%).
