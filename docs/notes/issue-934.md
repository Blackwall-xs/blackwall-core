# Doc notes for issue 934

[[entry]]
title = Frame log: record the late swap-chain render size and selected adapter in a session update line
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 934
text <<BLACKWALL_TEXT
- [x] **Frame log: record the late swap-chain render size and selected adapter in a session update line ([Issue #934](https://github.com/Blackwall-xs/blackwall-core/issues/934), `n/frame-log-render-resolution-adapter`):** the session metadata comment line is built at boot, before the guest creates its swap chain, so `resolution` was always `unknown` and `adapter` was the boot device probe description rather than the adapter the title selected. **The hook** (`include/blackwall/runtime/frame_log_session.h`, `src/runtime/frame_log_session.cpp`): `UpdateFrameLogSessionSwapchain(width, height, adapter)` is the one process-wide late session-metadata update hook. It records the first known non-zero swap-chain extent and the selected device description once, sanitizing the adapter through `SanitizeSessionValue` (falling back to `unknown` when it trims to nothing) and building the resolution as `WxH`; later calls are ignored, and a boot whose swap chain never exists records nothing so the session line keeps `unknown`. `TakePendingFrameLogSessionUpdate` hands the pending update to the writer once, and `ResetPendingSessionMetadataForTests` clears it with the other test state. **The record** (`include/blackwall/runtime/frame_log.h`, `src/runtime/frame_log.cpp`): `FrameLogSessionUpdateLine` and `ParseFrameLogSessionUpdate` format and parse the additive `#session_update schema=1 resolution=WxH adapter=Name` comment line, which uses the documented no-space charset and refuses a future schema, a missing, repeated or unknown key, or an invalid value. `FrameLogWriter` emits one update line beside the session metadata line, right after it when the update is already known at open or before the next frame record or the close records when it arrives later; a log without a session metadata line discards the update, so a gate-off boot stays byte-identical. **The parser and comparison**: the reader accepts the update line beside the session line, refuses a malformed or repeated update line, stores it on `FrameLogSessionMetadata::late_update`, and applies its adapter and resolution over the boot values; `CompareFrameLogSessionMetadata` prefers the late values, so the compare tool reports a late resolution or adapter mismatch with exit 3 while an older log without the line parses and compares as before. **The wiring** (`src/shims/d3d12_xs_shim.cpp`): the shim remembers the selected DXGI adapter description when the device is created (both the Xbox device and `D3D12XsCreateDevice` paths) and calls the hook inside `EnsurePresentSwapChain` when the title's swap chain exists and its back-buffer extent is known, passing `swap_w`, `swap_h` and the remembered description. **Tests** (`tests/test_frame_log.cpp`, `TestSessionSwapchainUpdate`): the update line round trip and malformed refusals, a synthetic swap-chain update writing one line carrying the sanitized adapter and render size with the first call winning, a later update arriving between frame records, parser and compare tool agreement on a late resolution and adapter mismatch with matching updates passing, a boot without a swap chain keeping `unknown` and no update line, and a v1 log and a session-line v3 log without the update still parsing. Verified locally (Release MSVC x64 + Ninja with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`): `d3d12_xs` compiles and links with the swap-chain hook, `ctest --test-dir build -R test_frame_log --output-on-failure` passes 3/3 (`test_frame_log`, `test_frame_log_compare`, `test_frame_log_report`), and `python tools/check_gates.py G1 G2 G3 G4` and `python tools/generate_status.py --check` pass. No new CTest target; Phase E stays 100% (10.0% weighted) and Total AAA Title Readiness stays 100.0%. *Honest gaps:* no retail title was run; the shim's swap-chain hook was compiled and linked into `d3d12_xs.dll` but no live probe boot or retail swap chain exercised it on this branch, so the evidence is the device-free unit tests; the recorded extent is the size the shim asked DXGI to create rather than a query of the back-buffer resource.
BLACKWALL_TEXT

[[entry]]
title = Frame log late session update: swap-chain render size and selected adapter (issue #934)
doc = docs/FRAME_LOG.md
section = frame-log/entries
order = 934
text <<BLACKWALL_TEXT
## Late session update: render size and selected adapter (issue #934)

The session metadata comment line is built at boot, before the guest creates its
swap chain, so its `resolution` was always `unknown` and its `adapter` was the
boot device probe description rather than the adapter the title selected. The
frame log now carries one additive late session update comment line once the
title's swap chain exists:

```
blackwall-frame-log v3
# blackwall-frame-log session schema=1 build_id=cl-1234 adapter=Gen9 resolution=unknown target_fps=60 switches=BLACKWALL_FRAME_LOG=1 session_start_utc=2026-12-17T12:00:00Z
#session_update schema=1 resolution=1920x1080 adapter=Gen9
frame=0 cpu_us=500 gpu_wait_us=0 present_mode=software pacing_target_us=16667 flags=none
```

The line is a `#` comment, so an older reader skips it as it skips any other
comment, and an older log without it parses and compares exactly as before. Its
tokens are `key=value` pairs split on single spaces with the same no-space
charset as the session line: `schema` (currently `1`), `resolution` (`WxH`) and
`adapter` (the selected device adapter description). `schema=2`, a missing,
repeated or unknown key, or a value that breaks the encoding is a read error
rather than a skipped comment.

`UpdateFrameLogSessionSwapchain(width, height, adapter)`
(`include/blackwall/runtime/frame_log_session.h`,
`src/runtime/frame_log_session.cpp`) is the one process-wide hook. It records
the first known non-zero extent and the sanitized adapter description once;
later calls are ignored. `src/shims/d3d12_xs_shim.cpp` remembers the selected
DXGI adapter description at device creation and calls the hook inside
`EnsurePresentSwapChain` when the swap chain exists and its back-buffer extent
is known. A boot whose swap chain never exists never calls the hook: the session
line keeps `unknown` and no update line is written.

`FrameLogWriter` emits the update line once, beside the session metadata line:
right after the session line when the update is already known when the writer
opens, or before the next frame record or the close records when the update
arrives later. A log that carries no session metadata line discards the pending
update, so a gate-off boot stays byte-identical. `FrameLogSessionMetadata`
carries the parsed update on `late_update`, and the parser applies its
`resolution` and `adapter` over the boot values. `CompareFrameLogSessionMetadata`
prefers the late values, so `blackwall_frame_log_compare` reports a late
resolution or adapter mismatch with exit 3 while two logs with matching late
values pass; an older log without the line keeps its session values, including
`unknown`.
BLACKWALL_TEXT
