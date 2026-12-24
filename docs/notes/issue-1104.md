# Doc notes for issue 1104

[[entry]]
title = d3d12_xs: latch device removal from pipeline-compile paths into removal record and boot report
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 1104
text <<BLACKWALL_TEXT
- [x] **d3d12_xs: latch device removal from pipeline-compile paths into removal record and boot report ([Issue #1104](https://github.com/Blackwall-xs/blackwall-core/issues/1104), `n/d3d12x-compile-removal-latch`):** guarded graphics and compute pipeline compile paths now query `GetDeviceRemovedReason()` once after a failed call result or caught driver fault, and when non-zero latch it through the existing `TdrTracker` removal latch (`MarkRemovedWithDevice`) so the one-time DRED capture and process-wide removal page run before the boot report reads them. A clean compile never queries the removal reason and counts nothing; no new switch is added (PR class B). Each latched compile failure logs one stderr line naming the compile, call result and removal code, increments `g_pso_compile_failures` and `g_pso_compile_removals` (exposed on `D3D12XBOX_PIPELINE_CACHE_STATS` as `PsoCompileFailures` and `PsoCompileRemovals` and on the shim `[STATS]` line via `FormatPipelineCompileRemovalStatsFields` as `pso_compile_failures=` and `pso_compile_removals=`), and keeps the single DRED capture invariant on subsequent failed compiles. The pool worker compile passes `tdr=nullptr` so it never holds a raw tracker pointer across deferral or locks `g_mutex`; the caller thread completes `MarkRemovedWithDevice` on `kFailBad` without double-counting and handles `kFailDeviceLost` with a single query. Both handle-API and guest COM proxy creation bodies resolve the owner device's `TdrTracker` so `D3D12XboxGetTdrDiagnostics` observes the latched capture. `tests/test_title_bringup_tdr.cpp` adds `TestPipelineCompileRemovalLatch` (clean compiles count nothing; removed isolated WARP handle graphics compile latches once with one DRED capture; second failed compute compile skips re-capture; guest COM proxy graphics compile latches on the owner handle device) and `tests/test_boot_report.cpp` extends `TestDeviceRemovalBootReportFields` over the published removal-latch page. No new CTest target is added.
BLACKWALL_TEXT

[[entry]]
title = Issue #1104: latch device removal from pipeline-compile paths into removal record and boot report
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1104
text <<BLACKWALL_TEXT
* **Issue #1104 (`n/d3d12x-compile-removal-latch`):** `src/shims/d3d12_xs_shim.cpp` adds `NotePipelineCompileFailure` / `NotePipelineCompileFailureWithReason` on every failed or faulted guarded graphics and compute compile path (`GuardedCreateGraphicsPipeline`, `GuardedCreateComputePipeline`, `BoundedCreateGraphicsPipeline`, `BoundedCreateComputePipeline`, `CompileGraphicsPipelineWithPool`), querying `GetDeviceRemovedReason()` once, latching through `MarkRemovedWithDevice` (one-time DRED capture + process-wide removal page), logging one line naming the compile, call result and removal code, and counting `pso_compile_failures=` / `pso_compile_removals=` on `[STATS]` and `PsoCompileFailures` / `PsoCompileRemovals` on `D3D12XBOX_PIPELINE_CACHE_STATS` (`include/blackwall/gpu/d3d12_xs_abi.h`). Clean compiles make no extra device calls and no new switch is added. Extended `tests/test_title_bringup_tdr.cpp` (`TestPipelineCompileRemovalLatch`) and `tests/test_boot_report.cpp` (`TestDeviceRemovalBootReportFields`). No new CTest target is added.
BLACKWALL_TEXT

[[entry]]
title = 2026-12-24 (Session, n/d3d12x-compile-removal-latch - latch device removal from pipeline-compile paths, issue #1104)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1104
text <<BLACKWALL_TEXT
- **2026-12-24 (Session, `n/d3d12x-compile-removal-latch` - latch device removal from pipeline-compile paths, issue `#1104`):** `src/shims/d3d12_xs_shim.cpp` queries `GetDeviceRemovedReason()` once after a failed or faulted guarded graphics or compute pipeline compile and latches any non-zero reason through `MarkRemovedWithDevice` (one-time DRED capture plus the process-wide removal page read by the boot report). Adds `g_pso_compile_failures` and `g_pso_compile_removals`, `D3D12XBOX_PIPELINE_CACHE_STATS::PsoCompileFailures`/`PsoCompileRemovals`, and `FormatPipelineCompileRemovalStatsFields` (`pso_compile_failures=` / `pso_compile_removals=` on the `[STATS]` line), plus one stderr line per latched failure naming the compile, call result and removal code. Clean compiles do no extra device work and no new switch is added. The pool worker passes `tdr=nullptr` to avoid dangling tracker pointers across deferral and `g_mutex` deadlocks, while the caller completes the tracker latch on `kFailBad`/`kFailDeviceLost`. Both handle-API and guest COM proxy creation paths resolve the owner device's `TdrTracker`. Extended `tests/test_title_bringup_tdr.cpp` (`TestPipelineCompileRemovalLatch`) and `tests/test_boot_report.cpp` (`TestDeviceRemovalBootReportFields`). No new CTest target is added.
BLACKWALL_TEXT
