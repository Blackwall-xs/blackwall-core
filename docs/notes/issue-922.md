# Doc notes for issue 922

[[entry]]
title = Telemetry: install a live GPU timestamp tick source on the present path so frame-log gpu_us is measured
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 1008
text <<BLACKWALL_TEXT
- [x] **Telemetry: install a live GPU timestamp tick source on the present path so frame-log gpu_us is measured ([Issue #922](https://github.com/Blackwall-xs/blackwall-core/issues/922), `n/live-gpu-timestamp-tick-source`):** the frame log carried `gpu_us`, the bounded pair and the compare budget, but the only tick source was the test-injected callback, so a real run wrote no GPU time. **The device-free adapter.** `FrameGpuTickAdapter` and the `FrameGpuQueryPort` interface (`include/blackwall/gpu/pass_profiler.h`, `src/gpu/pass_profiler.cpp`) sit between the present pacer's two-sample tick callback and the queue: the adapter polls the previous frame's pair once per frame, records the new frame's begin timestamp, and answers the previous pair's begin and end ticks, while `FrameGpuTimestampPair` keeps the zero-frequency, disjoint, frequency-change and 10 second span refusals. A refused or unavailable pair answers false, leaves the frame with no `gpu_us` and is counted. **The live shim source.** `LiveFrameGpuSource` in `src/shims/d3d12_xs_shim.cpp` makes one bounded pair on the first armed frame: a two-slot `D3D12_QUERY_HEAP_TYPE_TIMESTAMP` heap, a 16-byte readback buffer, a fence and two short direct command lists on the presenting queue (the handle present path, which names no queue, has the shim make one on the device). The begin list records slot 0 at the frame origin, the end list records slot 1 after the frame's submissions, resolves both slots into the readback and signals the fence; the next frame polls that fence without waiting and maps the readback only after it passed, so frame N carries the pair frame N-1 recorded, one frame of lag, and the present path never stalls on the GPU. No timestamp frequency, or a heap, resource, list or fence that did not come up, releases what it made and answers no reading. `ArmLiveFrameGpuTicks` installs the tick callback on the shared `PresentPacer` from the queue present and the wait-origin paths only when `BLACKWALL_FRAME_LOG_GPU_US=1`; `FrameGpuUsCaptureArmed` (`include/blackwall/gpu/present_pacing.h`, `src/gpu/present_pacing.cpp`) is the one shared answer. The shim `[STATS]` line gains `framegpu_ok=` and `framegpu_refused=` through `FormatFrameGpuTickStatsFields` (`include/blackwall/gpu/d3d12_xs_abi.h`); both are zero with the switch off because no pair is made. The `BLACKWALL_FRAME_LOG_GPU_US` row in `docs/ENV_SWITCHES.md` and `src/runtime/settings_catalog.cpp` states the live source; `WarmEnvSwitchClassifications` keeps the switch runtime-only and `docs/FRAME_LOG.md` documents the live pair, the one-frame lag and the limits. **Verified.** Device-free in `test_frame_log`: a normal pair, a disjoint answer, a frequency change, a span at and below the ceiling, an unsupported adapter and a null port over injected query results, the adapter through the real pacer with the frame log armed (two resolved records carrying 2500 us and 2000 us, one refused result each for disjoint, changed frequency and the ceiling, session `gpu_frames=2 gpu_mean_us=2250 gpu_p95_us=2500 gpu_max_us=2500`), and an unsupported adapter writing no `gpu_us` and no GPU session block; `test_d3d12_present_pacing` checks the `[STATS]` field text and a fresh WARP child where 11 of 12 records carry `gpu_us` and the session block matches. Live WARP probe boot (`--warp --frames 120`, switch armed): 119 of 120 records carry `gpu_us` (frame 0 no previous pair), session `gpu_frames=119 gpu_mean_us=45 gpu_p95_us=63 gpu_max_us=514`; the same boot with the switch off writes no `gpu_us` record and no GPU session block; `blackwall_frame_log_compare --max-gpu-p95-delta-us 20000` on two copies of the armed probe log reports `gpu_compared: true` with a 0 us delta, and a candidate with each `gpu_us` raised by 50000 us exits 1 with `threshold exceeded: gpu p95 delta 50000 us exceeds 20000 us`. Local `ctest --test-dir build --output-on-failure` with `BLACKWALL_PREFER_WARP=1` on the head passed 100% (239/239, 0 failures, with `test_bcpack_gpu` and `test_d3d12_pipeline_library` skipped as on `main`); `python tools/check_gates.py G1 G2 G3 G4 G5 G6 G7`, `python tools/check_test_labels.py`, `python tools/generate_status.py --check` and `python -m pytest tests/test_tools_gates.py -q` pass. No CTest target is added, so the tree stays at **239/239** Windows CTest targets and 247 managed targets (239 `win32`, 8 `linux-safe`, 71 `cpu`, 176 `gpu`, 9 `vulkan`), 575 exports and 468 of 468 opcodes. Phase E stays at 100% (10.0% weighted); weighted total recalculated: 35.0 + 25.0 + 15.0 + 15.0 + 10.0 = 100.0% Total AAA Title Readiness. *Honest gaps:* the bracket runs from the frame-origin present slot to the end of the present copy on the queue, so it measures the GPU span between those submissions and not a title's whole render work, and a title that submits after the present starts is outside it; one frame in flight and one frame of lag mean a pair whose fence has not passed by the next frame is refused rather than waited on; with the switch armed on a real device the pair adds two short timestamp submissions per frame; the checked-in baseline is a v2 log, so the CI gate still reports the GPU row as not compared until a baseline carrying `gpu_us` exists; no hardware adapter timing was measured and no retail title was run, so the evidence is the WARP probe and the synthetic tests. *(Phase E stays at 100%; no new CTest target)*
BLACKWALL_TEXT

[[entry]]
title = Telemetry: install a live GPU timestamp tick source on the present path so frame-log gpu_us is measured
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1008
text <<BLACKWALL_TEXT
- **2026-12-20 (Session, `n/live-gpu-timestamp-tick-source` - telemetry: live GPU timestamp tick source for the frame log's `gpu_us`, issue `#922`):** the frame log schema v3, the bounded timestamp pair and the GPU compare budget existed, but the pacer's tick source had no production caller, so a real run wrote no `gpu_us` and the CI GPU budget reported not compared. `FrameGpuTickAdapter` and `FrameGpuQueryPort` (`include/blackwall/gpu/pass_profiler.h`, `src/gpu/pass_profiler.cpp`) are the device-free tick adapter: at the frame origin it polls the previous submission's fence without waiting, records the new frame's begin timestamp and answers the previous pair's begin tick; at frame close it records the end timestamp and answers the pending end tick, reusing `FrameGpuTimestampPair` for the zero-frequency, disjoint, frequency-change and 10 second refusals and counting every refused or unavailable frame. The live half in `src/shims/d3d12_xs_shim.cpp` (`LiveFrameGpuSource`) creates one bounded two-slot `D3D12_QUERY_HEAP_TYPE_TIMESTAMP` heap, a 16-byte readback buffer, a fence and two direct command lists on the presenting queue (or a direct queue it makes on the device for the handle present path) on the first armed frame; the begin list records slot 0, the end list records slot 1 and resolves both slots into the readback before signalling the fence, so frame N answers the pair frame N-1 recorded and the present path never waits on the GPU. The tick callback is installed on the shared `PresentPacer` by `ArmLiveFrameGpuTicks` from the queue present and the wait-origin paths only when `BLACKWALL_FRAME_LOG_GPU_US=1`; `FrameGpuUsCaptureArmed` (`include/blackwall/gpu/present_pacing.h`, `src/gpu/present_pacing.cpp`) is shared by the pacer and the shim. A missing timestamp frequency or a failed heap, resource, allocator, list or fence releases what it made and answers no reading. The shim `[STATS]` line carries `framegpu_ok=` and `framegpu_refused=` through `FormatFrameGpuTickStatsFields` (`include/blackwall/gpu/d3d12_xs_abi.h`), both zero with the switch off. The `BLACKWALL_FRAME_LOG_GPU_US` rows in `docs/ENV_SWITCHES.md` and `src/runtime/settings_catalog.cpp` describe the live source, the warm-cache classification stays runtime-only and `docs/FRAME_LOG.md` documents the live pair, the one-frame lag and the limits. Verified in `tests/test_frame_log.cpp` (a normal pair, a disjoint answer, a frequency change, a span at and below the ceiling, an unsupported adapter and a null port over injected results, the adapter through the pacer with a child-process frame log asserting `gpu_us` 2500 us and 2000 us, the session `gpu_frames=2 gpu_mean_us=2250 gpu_p95_us=2500 gpu_max_us=2500`, and an unsupported adapter writing no `gpu_us` and no GPU block) and `tests/test_d3d12_present_pacing.cpp` (the `[STATS]` field text and a fresh WARP child where 11 of 12 records carry `gpu_us` with a matching session block). Live WARP probe boot with the switch armed wrote 119 of 120 `gpu_us` records and session `gpu_frames=119 gpu_mean_us=45 gpu_p95_us=63 gpu_max_us=514`; the same boot with the switch off wrote no `gpu_us` record or GPU block; `blackwall_frame_log_compare --max-gpu-p95-delta-us 20000` on two copies of the armed log reported `gpu_compared: true` with 0 us delta and exited 1 on a candidate 50000 us slower. Local `ctest --test-dir build --output-on-failure` with `BLACKWALL_PREFER_WARP=1` on the head passed 100% (239/239, 0 failures, two known skips), and the static gates and Python tests pass. No CTest target added: 239/239 Windows CTest targets and 247 managed targets (239 `win32`, 8 `linux-safe`, 71 `cpu`, 176 `gpu`, 9 `vulkan`), 575 exports, 468 of 468 opcodes. Phase E stays at 100% (10.0% weighted); weighted total recalculated to 100.0% (35.0 + 25.0 + 15.0 + 15.0 + 10.0 = 100.0%). *Honest gaps:* the bracket spans the frame origin to the end of the present copy on the queue, not a title's whole render work; one frame in flight and one frame of lag mean an unfinished fence refuses the next frame rather than waiting; the checked-in baseline is v2 so the CI gate still reports the GPU row as not compared; no hardware adapter timing was measured and no retail title was run.
BLACKWALL_TEXT

[[entry]]
title = Telemetry: install a live GPU timestamp tick source on the present path so frame-log gpu_us is measured
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1008
text <<BLACKWALL_TEXT
* **Live GPU timestamp tick source for the frame log `gpu_us` (issue `#922`, `n/live-gpu-timestamp-tick-source`):** `FrameGpuTickAdapter` and `FrameGpuQueryPort` (`include/blackwall/gpu/pass_profiler.h`, `src/gpu/pass_profiler.cpp`) convert the previous frame's recorded query pair into the pacer's two tick samples, reusing `FrameGpuTimestampPair` for the frequency, frequency-change, disjoint and 10 second refusals and counting each refused or unavailable frame. `LiveFrameGpuSource` in `src/shims/d3d12_xs_shim.cpp` allocates one bounded two-slot timestamp query heap, a 16-byte readback buffer, a fence and two short direct command lists on the presenting queue (or a direct queue on the device for the handle present path) on the first armed frame, records slot 0 at the frame origin and slot 1 after the frame's submissions, resolves both into the readback and signals the fence; the next frame polls the fence without waiting and maps only after it passed, so frame N answers the pair frame N-1 recorded. A missing timestamp frequency or a failed heap, resource, list or fence releases what it made and answers no reading. `ArmLiveFrameGpuTicks` installs the pacer callback only when `BLACKWALL_FRAME_LOG_GPU_US=1`; `FrameGpuUsCaptureArmed` (`include/blackwall/gpu/present_pacing.h`, `src/gpu/present_pacing.cpp`) is shared by both, the shim `[STATS]` line carries `framegpu_ok=` and `framegpu_refused=` via `FormatFrameGpuTickStatsFields` (`include/blackwall/gpu/d3d12_xs_abi.h`), and the `BLACKWALL_FRAME_LOG_GPU_US` rows in `docs/ENV_SWITCHES.md` and `src/runtime/settings_catalog.cpp` plus `docs/FRAME_LOG.md` describe the live source, the one-frame lag and the limits. Verified device-free in `test_frame_log`, live on WARP in `test_d3d12_present_pacing` (11 of 12 records carry `gpu_us`), and by a 120-frame WARP probe boot with the switch armed (119 of 120 records carry `gpu_us`, session `gpu_frames=119 gpu_mean_us=45 gpu_p95_us=63 gpu_max_us=514`; switch off writes no `gpu_us` or GPU block); `blackwall_frame_log_compare --max-gpu-p95-delta-us 20000` reports compared on two armed logs and fails an over-budget delta. No new CTest target, switch, settings catalog row or warm-cache row (239/239 Windows targets, 247 managed targets, 575 exports); Phase E stays 100% and Total AAA Title Readiness stays 100.0%. *Honest gaps:* the bracket is the frame origin to the end of the present copy on the queue, not all of a title's render work; the pair is one frame in flight and one frame behind; the checked-in baseline is v2 so the CI GPU row still reports not compared; no hardware adapter timing was measured and no retail title was run.
BLACKWALL_TEXT

[[entry]]
title = Live GPU timestamp tick source for the frame-log gpu_us field (issue #922)
doc = docs/FRAME_LOG.md
section = frame-log/continuous-integration
order = 922
text <<BLACKWALL_TEXT

## Live GPU tick source in the probe boot (issue #922)

With the switch armed, the shim now installs a live D3D12 timestamp tick
source on the present pacer, so the same probe boot records GPU time: a local
WARP run of 120 frames wrote 119 `gpu_us` records (frame 0 has no previous
pair) and the session summary carried `gpu_frames=119 gpu_mean_us=45
gpu_p95_us=63 gpu_max_us=514`. The checked-in baseline
`tests/fixtures/frame-log-baseline.log` is still a v2 log without `gpu_us`, so
on CI the GPU p95 row still reports not compared against that baseline; the
compare tool reports the GPU rows as compared as soon as both logs carry
`gpu_us` (`gpu_compared: true`), and fails an over-budget delta. Refreshing the
baseline to a v3 log remains a separate change; the workflow step and its
budgets are unchanged by this issue.
BLACKWALL_TEXT

[[entry]]
title = Live GPU timestamp tick source for the frame-log gpu_us field (issue #922)
doc = docs/FRAME_LOG.md
section = frame-log/entries
order = 922
text <<BLACKWALL_TEXT

## Live GPU timestamp tick source (issue #922)

The present pacer's GPU tick source is no longer injected only: with
`BLACKWALL_FRAME_LOG_GPU_US=1` the shim installs a live D3D12 source on the
shared pacer. `FrameGpuTickAdapter` (`include/blackwall/gpu/pass_profiler.h`,
`src/gpu/pass_profiler.cpp`) is the device-free half over the `FrameGpuQueryPort`
interface: it polls the previous frame's pair, records the new frame's begin
timestamp, answers the previous pair's begin and end ticks and counts a refused
or unavailable frame, reusing `FrameGpuTimestampPair` for the frequency,
disjoint and span-over-ceiling refusals. `LiveFrameGpuSource` in
`src/shims/d3d12_xs_shim.cpp` backs the port with one bounded two-slot
timestamp query heap, a 16-byte readback buffer, a fence and two short direct
command lists on the presenting queue (the handle present path creates its own
direct queue), records slot 0 at the frame origin and slot 1 after the frame's
submissions, resolves both into the readback and signals the fence; the next
frame polls that fence without waiting and maps only after it passed, so frame
N carries the pair frame N-1 recorded. A missing timestamp frequency or a failed
heap, resource, allocator, list or fence releases what it made and leaves no
query heap or readback behind. The `[STATS]` line carries `framegpu_ok=` and
`framegpu_refused=` through `FormatFrameGpuTickStatsFields`
(`include/blackwall/gpu/d3d12_xs_abi.h`); both stay zero with the switch off.

`tests/test_frame_log.cpp` covers the adapter device-free over injected query
results: a normal pair, a disjoint answer, a frequency change, a span at and
below the 10 second ceiling, an unsupported adapter and a null port; the
adapter through the real pacer with the frame log armed in a child process
(`gpu_us` 2500 us and 2000 us on two records, the session
`gpu_frames=2 gpu_mean_us=2250 gpu_p95_us=2500 gpu_max_us=2500`); and an
unsupported adapter writing no `gpu_us` record and no GPU session block.
`tests/test_d3d12_present_pacing.cpp` checks the `[STATS]` field text and a
fresh WARP child where 11 of 12 records carry `gpu_us` and the session block
matches. A 120-frame WARP probe boot with the switch armed wrote 119 `gpu_us`
records and that session block; the same boot with the switch off wrote none.
BLACKWALL_TEXT
