# Issue #1237: pre-first-frame boot progress window status

Date: 2026-12-28
Branch: `n/boot-progress-window-status`
PR: #1239 Runtime: show boot/first-frame progress in the window title or a loading overlay before the first frame
Head: `574a6888`

## What changed

The guest window was a white surface until the first frame, so a slow bring-up and a stall looked the same. The boot now paints a solid black surface with the animated Blackwall iceberg mark, the current boot stage and the live pipeline and COM cache-record counters, then removes the indicator on the first presented frame.

- `include/blackwall/runtime/boot_status.h` and `src/runtime/boot_status.cpp` add `BootStatusSnapshot`, `BootStatusPhase`, `FormatBootStatusLine`, `FormatBootStatusTitle`, `SetBootStatusPhase`, `BootStatusEnabled` and `AttachBootStatusToWindow`.
- `AttachBootStatusToWindow` subclasses each guest-created window from the user32 overrides in `src/loader/guest_modules.cpp`. While no frame has presented it handles `WM_ERASEBKGND` and `WM_PAINT`, painting a pure black background (`RGB(0, 0, 0)`), the animated brand iceberg mark centred and the status line below it. The mark uses the same per-facet translate, rotate, scale and fade reassemble loop as the website animated SVG, carried as polygon data in `src/runtime/boot_status_logo_data.h`.
- A one-second status timer updates the window title with the stage name and counters. A 40 ms animation timer invalidates the client for the mark loop. On the first frame presented the subclass and both timers are removed, the original window procedure is restored and the base title is set, so steady-state rendering pays nothing.
- Counters come from the existing shim exports: `BlackwallGetPipelineCacheDescStats` (`Created`/`Refused` and `ComReused`/`ComSwept`) and the new `BlackwallPresentedFrameCount`, plus the process-wide device-removal latch (`ReadDeviceRemovalStateFixed`).
- The runner's `StageTimer` in `src/runtime/emulator.cpp` publishes the current boot stage process-wide.
- `BLACKWALL_BOOT_STATUS` is a class B switch, on by default; exact `0` turns the status and the paint path off and leaves every window unchanged.
- Docs and catalog: `docs/ENV_SWITCHES.md`, `src/runtime/settings_catalog.cpp`, `tests/test_settings_catalog.cpp`, `src/gpu/warm_manifest.cpp`, and `docs/notes/issue-1237.md` (generated into `docs/AAA_READINESS.md`, `docs/TIER3_PROGRESS.md` and `docs/HANDOFF.md`).
- Historical report baseline quotes were updated from 262/262 and 277 managed to 263/263 and 278 managed so gate G4 stays green.

## Owner addendum

Applied the 2026-12-28 addendum: no white window, solid black background, animated Blackwall brand mark centred, status deck in the same dark and light-gray palette, hidden on the first presented frame.

## Files

- `include/blackwall/runtime/boot_status.h`
- `src/runtime/boot_status.cpp`
- `src/runtime/boot_status_logo_data.h`
- `src/loader/guest_modules.cpp`
- `src/runtime/emulator.cpp`
- `src/shims/d3d12_xs_shim.cpp`
- `include/blackwall/gpu/d3d12_xs_abi.h`
- `tests/test_boot_status.cpp`
- `CMakeLists.txt`
- `docs/ENV_SWITCHES.md`, `src/runtime/settings_catalog.cpp`, `tests/test_settings_catalog.cpp`, `src/gpu/warm_manifest.cpp`
- `docs/notes/issue-1237.md` plus generated `README.md`, `docs/AAA_READINESS.md`, `docs/HANDOFF.md`, `docs/TIER3_PROGRESS.md`, `docs/status.html`, `docs/status.svg`
- historical report baseline updates under `reports/`

## Tests and verification

Local Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`: `test_boot_status`, `test_guest_loader`, `test_settings_catalog`, `d3d12_xs` and `blackwall` built clean.

- `build/test_boot_status.exe`: passed (0)
- `build/test_guest_loader.exe`: passed (0)
- `build/test_settings_catalog.exe`: passed (0)
- `python tools/check_test_labels.py`: PASS (279 managed targets)
- `python tools/generate_status.py --check`: up to date
- `python tools/check_gates.py G1 G2 G3 G4 G5 G6 G7`: PASS
- `PYTHONDONTWRITEBYTECODE=1 python -m pytest tests/test_tools_gates.py -q -p no:cacheprovider`: 160 passed, 33 subtests passed
- `git diff --check`: clean; no U+2014 in added lines

First CI run on `60633049` failed only `test_guest_loader` because the title was overwritten to the status text at attach time before the window loop ran. The fix leaves the base title at attach and lets the one-second status timer own the update; the second run passed all required checks.

## Figures

- New CTest target: `test_boot_status`, labels `win32;cpu`, one target added.
- Tree baseline after regeneration: 263/264 Windows CTest targets, 279 managed targets.

## CI checks on PR #1239

- Gates G1-G4: pass
- Vulkan portable (Linux): pass
- cpu-shader-linux: pass
- xmem-mapping-linux: pass
- Linux ASan and UBSan (portable host targets): pass
- Stage 4 bench report: pass
- build-and-test: pass
- Live GPU lane (Windows D3D12, manual): skipping
- Live Vulkan lane (Linux, manual): skipping

## Honest gaps

- The status paint and animation timer are Windows-only and were not exercised by a live title; the formatter and the switch are covered device-free by `test_boot_status`.
- No retail title was run on this branch.
- The animated mark is the same geometry and timing as the website SVG, drawn with GDI polygons rather than an SVG engine, so the red glow filter is approximated rather than blurred.
