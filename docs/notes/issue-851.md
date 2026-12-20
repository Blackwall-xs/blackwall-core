# Doc notes for issue 851

[[entry]]
title = Frame pacing: bound the hardware vblank wait and deliver scheduled frame events from a pacer-owned timer
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 851
text <<BLACKWALL_TEXT
- [x] **Frame pacing: bound the hardware vblank wait and deliver scheduled frame events from a pacer-owned timer ([Issue #851](https://github.com/Blackwall-xs/blackwall-core/issues/851), `n/frame-pacing-vblank-timeout`):** the hardware vblank wait had no timeout, so a display that stopped answering held the title thread with no bound, and a scheduled frame event was signalled only when the title thread next entered a frame-event wait, so a worker or audio thread waiting on it was signalled late or not at all while the presenter was busy. **The pacer** (`include/blackwall/gpu/present_pacing.h`, `src/gpu/present_pacing.cpp`): `PacingConfig::vblank_timeout_us` gives the vblank wait a deadline (zero derives two frame intervals, capped at one second; a positive value is the bound) and `PacingTelemetry::vblank_timeouts` counts the waits that hit it, also counted in `vblank_failures`; a pacer-owned `VblankWaiter` runs the injected vblank hook on one helper thread and joins it with a bounded wait, a ready handshake keeps a slow thread start out of the deadline, and a timeout marks the output unavailable for the schedule and falls through to the software timer path; `ArmScheduledFrameEvent` arms one pacer-owned timer thread at origin plus offset with a one-slot pending queue (a later origin replaces the deadline and handle, never a timer per call), the thread sleeps on the injected clock and signals the injected hook off the caller's thread, and `PresentPacer` stops its timer and waiter on destruction and moves cleanly (copy deleted). **The shim** (`src/shims/d3d12_xs_shim.cpp`): comments updated; `PresentPacingVblankWait` now runs on the bounded waiter and the scheduled frame event's `SetEvent` is called from the pacer's timer thread; no environment switch, settings catalog row or ABI layout change, because `D3D12XBOX_PRESENT_PACING_STATS::VblankFailures` reports timeouts through the failure count. Verified in `test_present_pacing` (a never-answering injected vblank hook is abandoned within the bound, the present opens on `SoftwareTimer`, `vblank_timeouts` and `vblank_failures` count one and the output is not asked again; one pacer-owned timer signals the scheduled event at origin plus offset on a different thread with the frame-event wait call returned at the origin and a second origin reusing the same thread; the offset event is delivered asynchronously and the 5 ms and zero timeouts still leave the schedule, telemetry and event untouched), with `test_d3d12_frame_pacing`, `test_d3d12_present_pacing`, `test_d3d12_xs_abi`, `test_frame_log` and `test_audio_video_sync` green; full local ctest `ctest --test-dir build --output-on-failure` with `BLACKWALL_PREFER_WARP=1` in a local Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` passed 100% (230/230 tests, 0 failures, the two known skips `test_bcpack_gpu` and `test_d3d12_pipeline_library`); gates `python tools/check_gates.py G1 G2 G3 G4 G5 G6 G7`, `python tools/check_test_labels.py`, `python tools/generate_status.py --check` and `PYTHONDONTWRITEBYTECODE=1 python -m pytest tests/test_tools_gates.py tests/test_schema_docs.py -q -p no:cacheprovider` pass. No CTest target is added: 230/230 Windows CTest targets and 238 managed targets (230 `win32`, 8 `linux-safe`, 66 `cpu`, 172 `gpu`, 9 `vulkan`). Phase E stays at 100% (10.0% weighted) and Total AAA Title Readiness recalculates to 100.0% (35.0 + 25.0 + 15.0 + 15.0 + 10.0 = 100.0%). *Honest gaps:* no retail title was run, so the display behaviour is exercised through the injected hooks; the timer thread's waits are real-time condition-variable waits against the injected clock, so offset delivery is bounded by host timer resolution; a vblank hook that never returns leaves its waiter thread parked (detached, never joined) until the pacer dies; and no shader stage was touched, so `dxil.dll` validation is unchanged. *(no new CTest target)*
BLACKWALL_TEXT

[[entry]]
title = Frame-event calls driven from the present pacer grid
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 851
text <<BLACKWALL_TEXT
- **2026-12-19 (Session, `n/frame-pacing-vblank-timeout` - frame pacing: bounded hardware vblank wait and a pacer-owned frame-event timer, issue `#851`):** the hardware vblank wait had no timeout and the scheduled frame event was signalled inline only when the title thread next entered a frame-event wait. `PacingConfig::vblank_timeout_us` (default 0, derived as two frame intervals, capped at one second) and `PacingTelemetry::vblank_timeouts` (also counted in `vblank_failures`) bound the vblank wait: `VblankWaiter` runs the injected vblank hook on one helper thread with a bounded join, its ready handshake keeps a slow thread start out of the deadline, and a timeout marks the output unavailable and falls to the software timer path. `FrameEventTimerState` is the pacer's one timer thread, armed at origin plus offset with a one-slot pending queue, sleeping on the injected clock and signalling the injected hook off the caller's thread; `PresentPacer` stops both threads in its destructor and moves cleanly. The shim comments were updated; no environment switch, settings catalog row or ABI layout change (`VblankFailures` reports timeouts). Verified in `test_present_pacing` (bounded vblank timeout to the timer path with the timeout counted, pacer-owned timer delivery at the offset with the wait call returned at the origin and the same thread reused, existing pacer and frame-event tests with the offset delivery made asynchronous), with the existing COM pacing, ABI, frame-log and audio-video-sync tests green; full local ctest `ctest --test-dir build --output-on-failure` with `BLACKWALL_PREFER_WARP=1` in a local Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` passed 100% (230/230 tests, 0 failures, the two known skips `test_bcpack_gpu` and `test_d3d12_pipeline_library`); gates `python tools/check_gates.py G1 G2 G3 G4 G5 G6 G7`, `python tools/check_test_labels.py`, `python tools/generate_status.py --check` and `PYTHONDONTWRITEBYTECODE=1 python -m pytest tests/test_tools_gates.py tests/test_schema_docs.py -q -p no:cacheprovider` pass. No CTest target added: 230/230 Windows CTest targets and 238 managed targets. *Honest gaps:* no retail title run; the timer thread's waits are real-time condition-variable waits, so offset delivery is bounded by host timer resolution; a hook that never returns leaves its waiter thread parked and detached until the pacer dies; no shader stage was touched, so `dxil.dll` validation is unchanged.
BLACKWALL_TEXT

[[entry]]
title = Issue #851: bound the hardware vblank wait and deliver scheduled frame events from a pacer-owned timer
doc = docs/HANDOFF.md
section = handoff/milestones
order = 851
text <<BLACKWALL_TEXT
* **Issue #851 (`n/frame-pacing-vblank-timeout`):** the present pacer now gives the hardware vblank wait a deadline and delivers a scheduled frame event from one pacer-owned timer. `PacingConfig::vblank_timeout_us` (default 0, two frame intervals, capped at one second) and `PacingTelemetry::vblank_timeouts` bound the wait through a pacer-owned `VblankWaiter` with a bounded join; a timeout marks the output unavailable and opens the frame on the software timer path. `ArmScheduledFrameEvent` arms one pacer-owned timer thread at origin plus offset with a one-slot pending queue, so the event reaches a waiting worker while the title thread is elsewhere; the injected clock, timer and vblank hooks stay and `PresentPacer` stops its threads on destruction. No new switch, settings catalog row or ABI layout field (`VblankFailures` includes timeouts). Covered by `test_present_pacing` with the existing COM pacing, ABI, frame-log and audio-video-sync tests green; full local ctest `ctest --test-dir build --output-on-failure` with `BLACKWALL_PREFER_WARP=1` in a local Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` passed 100% (230/230 tests, 0 failures, the two known skips `test_bcpack_gpu` and `test_d3d12_pipeline_library`); gates `python tools/check_gates.py G1 G2 G3 G4 G5 G6 G7`, `python tools/check_test_labels.py`, `python tools/generate_status.py --check` and `PYTHONDONTWRITEBYTECODE=1 python -m pytest tests/test_tools_gates.py tests/test_schema_docs.py -q -p no:cacheprovider` pass. No CTest target added. No retail title was run and no shader stage was touched.
BLACKWALL_TEXT

[[entry]]
title = Frame log: pacer vblank deadline and the scheduled frame-event timer
doc = docs/FRAME_LOG.md
section = frame-log/entries
order = 851
text <<BLACKWALL_TEXT

## Pacer waits and the scheduled frame-event timer (issue #851)

The present pacer gives the hardware vblank wait a deadline and delivers a
scheduled frame event from one pacer-owned timer. `PacingConfig::vblank_timeout_us`
is the deadline in microseconds (zero, the default, derives two frame intervals;
a positive value is capped at one second). The pacer runs the injected vblank
hook on its own waiter thread and joins it with a bounded wait, so a display that
stops answering no longer holds the title thread with no bound. A wait that hits
the deadline is counted in `PacingTelemetry::vblank_timeouts` (and in
`vblank_failures`, which the shim's `D3D12XBOX_PRESENT_PACING_STATS::VblankFailures`
reports without an ABI layout change), the output is marked unavailable for the
schedule, and the frame opens on the runner's timer. A frame that timed out this
way is logged with `present_mode=software`; its record's `timeout` flag still
comes only from the `timed_out` argument `EndFrame` receives (a present or fence
wait the caller bounded), so the vblank timeout is a pacer telemetry counter and
a path change, not a rewrite of the record's period fields. `cpu_us`,
`gpu_wait_us` and `gpu_us` keep their meanings.

A scheduled frame event (`ScheduleFrameEventX`) is armed at the frame origin and
signalled by one pacer-owned timer thread at origin plus offset. The pending
queue holds one slot: a later origin replaces the previous deadline and handle
rather than queueing or creating a timer per call. The frame-event wait call
returns at the origin without sleeping to the offset or signalling the event
inside itself, so a worker or audio thread waiting on the handle is released
while the title thread is elsewhere. The timer sleeps on the pacer's own clock
(the injected clock in a device-free test) and wakes on a re-arm or stop.
`PresentPacer` stops its timer thread and bounded waiter on destruction.

The section documents the pacer's own behaviour; the frame log schema is
unchanged, so a log written with or without these paths parses and compares as
before. *Honest notes:* no retail title was measured; the timer thread's waits
are real-time condition-variable waits against the injected clock, so offset
delivery is bounded by host timer resolution; a vblank hook that never returns
leaves its waiter thread parked and detached until the pacer dies; and no shader
stage is touched, so `dxil.dll` validation is unchanged.
BLACKWALL_TEXT
