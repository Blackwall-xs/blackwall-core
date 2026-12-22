# Doc notes for issue 1000

[[entry]]
title = Diagnostics: zero-overhead lock-free CPU frame-gap and 4-frame burst GPU flight recorders
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 1038
text <<BLACKWALL_TEXT
- [x] **Diagnostics: add zero-overhead lock-free CPU frame-gap and 4-frame burst GPU flight recorders ([Issue #1000](https://github.com/Blackwall-xs/blackwall-core/issues/1000), `n/i1000-flight-recorders`):** continuous verbose logging alters timing and masks hitches, while always-off logging leaves a rare 30+ ms frame spike undiagnosable. **The CPU flight recorder** (`include/blackwall/runtime/frame_log.h`, `src/runtime/frame_log.cpp`): behind the class B switch `BLACKWALL_CPU_FLIGHT_RECORDER` (exact `1`, off by default, read once per process), `CpuFlightRecorder` keeps a fixed 64-frame atomic ring of per-frame timestamps, frame gaps and pre-submit gaps that the frame hot path writes with relaxed stores and no allocation. When a frame gap exceeds 33500 us (33.5 ms) or a pre-submit gap exceeds 20000 us (20 ms), and the 1000 ms cooldown has elapsed, the ring is copied oldest-first into a two-slot lock-free mailbox (`EmitIntoMailbox`, empty/writing/full slot states, a full mailbox overwrites the older slot and counts the drop) and a background formatter thread turns it into one bounded `[Blackwall][cpu-flight]` text block (`FormatCpuFlightSnapshot`) sent to stderr or an injected sink. With the switch off `CpuFlightNoteFrame` is one relaxed atomic load and a return. `PresentPacer::EndFrame` (`src/gpu/present_pacing.cpp`) feeds the process recorder with the frame gap since the previous closed frame and the frame's own post-slot work as the pre-submit gap. **The GPU flight recorder** (`include/blackwall/gpu/live_frame_capture.h`, `src/gpu/live_frame_capture.cpp`): behind the class B switch `BLACKWALL_GPU_FLIGHT_RECORDER` (exact `1`, off by default, read once per process), `GpuBurstFlightRecorder` keeps a fixed four-frame seqlock ring of command, barrier and pass nodes (`GpuFlightOpKind`, bounded at 128 nodes per frame with an overflow counter) and a `Snapshot()` reader that copies oldest frame first without a lock. While idle (switch off and no anomaly burst window open) every hot-path note call is a single relaxed atomic load (`GpuFlightRecorderArmed`) and a return, with no allocation, lock or clock read. An anomaly trigger (`GpuBurstNoteAnomaly`) arms the following four frames whether or not the switch is on, tags the burst, formats it once through `FormatGpuBurstSnapshot` when the fourth frame closes and returns the hot path to idle; the shim's `QueueProxyExecuteCommandLists` notes each submission as a command and frame boundary and raises `kGpuFlightAnomalyDeviceRemoved` on a device-removed drop, `CmdListResourceBarrier` notes each barrier transition and the marker path notes a decoded marker as a pass (`src/shims/d3d12_xs_shim.cpp`). Both switches carry `docs/ENV_SWITCHES.md` rows, `src/runtime/settings_catalog.cpp` rows, `tests/test_settings_catalog.cpp` expected types and `WarmEnvSwitchClassifications` runtime-only entries, and the class B profile drift audit lists both in `kClassBProfileExemptions` (`tests/test_title_profile.cpp`) as diagnostic recorders armed through their environment switches. **Verified** device-free: `test_frame_log` covers the switch spellings and snapshot formatting, zero heap allocations over 256 steady frames plus one gap trigger (thread-local allocation counter), the 33.5 ms frame-gap and 20 ms pre-submit triggers with exact-threshold negatives, the 64-frame ring wrap and oldest-first snapshot content, the cooldown suppression and post-cooldown second trigger, the explicit armed snapshot, and the bounded two-slot mailbox dropping the oldest snapshot; `test_live_frame_capture` covers the switch spellings, the idle hot path taking zero allocations and recording nothing, the switch-armed continuous four-frame ring with commands, barriers and passes in order and its rotation, the 128-node bound and overflow count, and the anomaly-triggered four-frame burst with its formatted block and return to idle. Local Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` clean and targeted `ctest` runs passed; no CTest target is added, so the tree stays at **250/250** Windows CTest targets and 259 managed targets (250 `win32`, 9 `linux-safe`, 81 `cpu`, 178 `gpu`, 9 `vulkan`), 599 exports and 468 of 468 opcodes. Phase E stays at 100% (10.0% weighted); weighted total recalculated: 35.0 + 25.0 + 15.0 + 15.0 + 10.0 = 100.0% Total AAA Title Readiness. *Honest gaps:* the recorders are diagnostic capture layers, their formats are synthetic and no hardware frame-time measurement or retail title run backs the threshold tuning; the CPU recorder's ring write is single-writer (the frame thread) and a concurrent explicit trigger copy reads the atomic slots without a global snapshot point; the GPU burst graph keeps pass indices rather than resource edges and the anomaly trigger wired in the shim is the device-removed submission path only; and the background formatter thread formats on its own thread, so its bounded text block still allocates outside the hot path.
BLACKWALL_TEXT

[[entry]]
title = Issue #1000: lock-free 64-frame CPU frame-gap and 4-frame burst GPU flight recorders
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1039
text <<BLACKWALL_TEXT
* **Issue #1000 (`n/i1000-flight-recorders`):** two class B burst flight recorders behind off-by-default switches. `BLACKWALL_CPU_FLIGHT_RECORDER=1` arms `CpuFlightRecorder` (`include/blackwall/runtime/frame_log.h`, `src/runtime/frame_log.cpp`): a fixed 64-frame atomic ring of per-frame timestamps, frame gaps and pre-submit gaps written without allocation, snapped oldest-first into a two-slot lock-free mailbox when a frame gap exceeds 33.5 ms or a pre-submit gap exceeds 20 ms after a 1000 ms cooldown, and formatted into one bounded `[Blackwall][cpu-flight]` block by a background formatter thread; `PresentPacer::EndFrame` feeds it with one relaxed atomic check when off. `BLACKWALL_GPU_FLIGHT_RECORDER=1` arms `GpuBurstFlightRecorder` (`include/blackwall/gpu/live_frame_capture.h`, `src/gpu/live_frame_capture.cpp`): a fixed four-frame seqlock ring of command, barrier and pass nodes (128 nodes per frame, overflow counted), a single relaxed atomic load on every hot-path note call when idle, and an anomaly trigger (`GpuBurstNoteAnomaly`) that arms the following four frames whether or not the switch is on, closes the burst after the fourth frame, formats it once and returns to idle; the shim submission, barrier and marker paths feed it (`src/shims/d3d12_xs_shim.cpp`) and a device-removed drop raises the anomaly. Both switches have `docs/ENV_SWITCHES.md` rows, settings catalog rows, expected-type test entries and runtime-only warm-manifest classifications. Verified device-free in `test_frame_log` (switch spellings, zero allocations over steady recording plus one trigger, frame-gap and pre-submit triggers with exact-threshold negatives, ring wrap and snapshot content, cooldown suppression and post-cooldown capture, explicit armed snapshot, bounded mailbox drop) and `test_live_frame_capture` (idle hot path allocation-free and silent, armed continuous four-frame ring with commands, barriers and passes in order, rotation, node bound, anomaly-triggered four-frame burst and return to idle). Local Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` clean; targeted `ctest` for `test_frame_log`, `test_live_frame_capture` and `test_settings_catalog` passed; no CTest target is added, so the baseline stays 250/250 Windows CTest targets and 259 managed targets. Phase E stays 100% and Total AAA Title Readiness stays 100.0%. *Honest gaps:* the recorders are synthetic diagnostics with no hardware tuning or retail run; the CPU ring is single-writer; the GPU burst graph records pass indices and node lists rather than resource edges; and only the device-removed submission drop raises the GPU anomaly today.
BLACKWALL_TEXT

[[entry]]
title = 2026-12-23 (Session, n/i1000-flight-recorders - lock-free 64-frame CPU frame-gap and 4-frame burst GPU flight recorders, issue #1000)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1040
text <<BLACKWALL_TEXT
- **2026-12-23 (Session, `n/i1000-flight-recorders` - zero-overhead lock-free CPU frame-gap and 4-frame burst GPU flight recorders, issue `#1000`):** two class B burst flight recorders behind off-by-default switches. `BLACKWALL_CPU_FLIGHT_RECORDER=1` arms `CpuFlightRecorder` (`include/blackwall/runtime/frame_log.h`, `src/runtime/frame_log.cpp`): a fixed 64-frame atomic ring records per-frame timestamps, frame gaps and pre-submit gaps without allocating; when a frame gap exceeds 33.5 ms or a pre-submit gap exceeds 20 ms, after a 1000 ms cooldown, the ring is copied oldest-first into a two-slot lock-free mailbox and a background formatter thread writes one bounded `[Blackwall][cpu-flight]` text block to stderr (or an injected sink), and a full mailbox overwrites the older slot and counts the drop. With the switch off `CpuFlightNoteFrame` is one relaxed atomic load and a return; `PresentPacer::EndFrame` feeds the process recorder with the frame gap since the previous closed frame and the frame's post-slot work as the pre-submit gap. `BLACKWALL_GPU_FLIGHT_RECORDER=1` arms `GpuBurstFlightRecorder` (`include/blackwall/gpu/live_frame_capture.h`, `src/gpu/live_frame_capture.cpp`): a fixed four-frame seqlock ring holds command, barrier and pass nodes (128 nodes per frame, overflow counted), a `Snapshot()` reader copies oldest frame first without a lock, and while idle every hot-path note call is a single relaxed atomic load with no allocation, lock or clock read. An anomaly trigger arms the following four frames whether or not the switch is on, tags the burst, formats it once when the fourth frame closes and returns the hot path to idle; the shim's submission, barrier and marker paths feed it and a device-removed submission drop raises the anomaly. Both switches carry `docs/ENV_SWITCHES.md` rows, `src/runtime/settings_catalog.cpp` rows, `tests/test_settings_catalog.cpp` expected types and `WarmEnvSwitchClassifications` runtime-only entries, the class B profile drift audit lists both in `kClassBProfileExemptions` (`tests/test_title_profile.cpp`) as diagnostic recorders armed through their environment switches, and `docs/FRAME_LOG.md` documents both recorders. Verified device-free in `test_frame_log` (switch spellings, zero heap allocations over 256 steady frames plus one gap trigger measured by a thread-local allocation counter, the 33.5 ms and 20 ms triggers with exact-threshold negatives, 64-frame ring wrap, cooldown suppression and post-cooldown second snapshot, explicit armed snapshot, bounded mailbox drop) and `test_live_frame_capture` (switch spellings, idle hot path allocation-free and silent, armed continuous four-frame ring with commands, barriers and passes in order and rotation, 128-node bound and overflow count, anomaly-triggered four-frame burst, formatted block and return to idle). Local Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` clean; targeted `ctest` for `test_frame_log`, `test_live_frame_capture` and `test_settings_catalog` passed; `python tools/generate_status.py --check` and `python tools/check_gates.py` pass. No CTest target added: 250/250 Windows CTest targets, 259 managed targets, 599 exports and 468/468 opcodes unchanged. *Honest gaps:* the recorders are synthetic diagnostics with no hardware frame-time measurement or retail title run; the CPU ring write is single-writer and an explicit trigger copies the atomic slots without a global snapshot point; the GPU burst graph records pass indices and node lists rather than resource edges; only the device-removed submission drop raises the GPU anomaly today; and the background formatter thread's bounded text allocation happens off the hot path.
BLACKWALL_TEXT

[[entry]]
title = Burst flight recorders: CPU frame-gap ring and 4-frame GPU burst graph (issue #1000)
doc = docs/FRAME_LOG.md
section = frame-log/entries
order = 1041
text <<BLACKWALL_TEXT
## Burst flight recorders: CPU frame-gap ring and GPU 4-frame burst (issue #1000)

Two class B switches arm zero-overhead-when-idle burst recorders beside the
frame log. Both are off by default; with a switch unset its hot-path helper is
one relaxed atomic load and a return, and no file, thread or allocation is made.

`BLACKWALL_CPU_FLIGHT_RECORDER=1` (exact `1`, read once per process) arms
`CpuFlightRecorder` (`include/blackwall/runtime/frame_log.h`,
`src/runtime/frame_log.cpp`). The frame hot path writes one slot of a fixed
64-frame atomic ring per frame: the frame index, a monotonic timestamp, the gap
since the previous frame and the pre-submit gap. The write is lock-free and
allocates nothing. `PresentPacer::EndFrame` feeds the process recorder with the
frame gap since the previous closed frame and the frame's own post-slot work as
the pre-submit gap.

A frame gap strictly over 33500 us (33.5 ms) or a pre-submit gap strictly over
20000 us (20 ms) is an anomaly. While the 1000 ms cooldown has not elapsed the
anomaly is counted as suppressed and dropped. Otherwise the ring is copied
oldest-first into a two-slot lock-free mailbox: an empty slot is claimed with a
compare-exchange, and when both slots are full the older one is overwritten and
the drop counted. A background formatter thread drains the mailbox into one
bounded `[Blackwall][cpu-flight]` block (a header line carrying the snapshot
sequence, triggering frame and gaps, then one line per recorded frame) and sends
it to stderr, or to the sink an owner installed. `TriggerSnapshot` takes an
explicit armed snapshot that bypasses the gap thresholds.

`BLACKWALL_GPU_FLIGHT_RECORDER=1` (exact `1`, read once per process) arms
`GpuBurstFlightRecorder` (`include/blackwall/gpu/live_frame_capture.h`,
`src/gpu/live_frame_capture.cpp`). It keeps a fixed four-frame seqlock ring of
the command, barrier and pass nodes a submission records, each frame bounded at
128 nodes with the overflow counted instead of dropped silently. The shim's
submission path notes each `ExecuteCommandLists` as a command and closes the
frame, its barrier path notes each transition barrier and its marker path notes
a decoded marker as a pass (`src/shims/d3d12_xs_shim.cpp`). Each note call is a
single relaxed atomic load when the recorder is idle: no allocation, no lock, no
clock read. A device-removed drop at submission raises the anomaly, which arms
the following four frames whether or not the switch is on; the fourth frame
closes the burst, formats it once through `FormatGpuBurstSnapshot` (one
`[Blackwall][gpu-flight]` header, one line per captured frame and one per node)
and returns the hot path to idle. `Snapshot()` copies the ring oldest-first
without a lock.

The bounded formats are deliberately generic: frames, timestamps, gaps, node
kinds and resource keys, no title, package or capture name. The `BLACKWALL_CPU_FLIGHT_RECORDER`
and `BLACKWALL_GPU_FLIGHT_RECORDER` rows in `docs/ENV_SWITCHES.md` and
`src/runtime/settings_catalog.cpp` carry the switches, and both are classified
runtime-only in `WarmEnvSwitchClassifications`.
BLACKWALL_TEXT
