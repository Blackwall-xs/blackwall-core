# Doc notes for issue 1245

[[entry]]
title = Runtime: paint the boot status reliably from the present window procedure
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-c
order = 1245
text <<BLACKWALL_TEXT
- [x] **Runtime: paint the boot status directly in the present window procedure ([Issue #1245](https://github.com/Blackwall-xs/blackwall-core/issues/1245), `n/present-window-paint-fix`):** after #1243 attached the boot status subclass to the `PresentWindowThread` window, a visible local run still showed plain white with the attach logged and no subclass paint. The black background, centered animated Blackwall logo and status line now paint directly from `BlackwallPresentWndProc` (`src/shims/d3d12_xs_shim.cpp`): `WM_ERASEBKGND` returns 1 and `WM_PAINT` calls the new `blackwall::runtime::PaintBootStatusSurface` (`include/blackwall/runtime/boot_status.h`, `src/runtime/boot_status.cpp`), with a one-second status timer and a 40 ms animation timer armed in `PresentWindowThread` and a synchronous `RedrawWindow` paint before the window is first shown. Once `BlackwallPresentedFrameCount` is non-zero the timers stop, the status title clears and the normal window paint returns. The switch stays `BLACKWALL_BOOT_STATUS`, on by default with exact 0 off. **Tests.** `tests/test_boot_status.cpp` adds a Windows-only case that paints the exact surface into a white bitmap and checks black background, non-black logo/status pixels and the switch off. No CTest target is added. *(Phase C)*
BLACKWALL_TEXT

[[entry]]
title = 2026-12-28 (Session, n/present-window-paint-fix - paint the boot status directly in the present window procedure, issue #1245)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1245
text <<BLACKWALL_TEXT
- **2026-12-28 (Session, `n/present-window-paint-fix` - paint the boot status directly in the present window procedure, issue `#1245`):** the local run after `#1243` still showed a plain white present window: the attach ran but no subclass `WM_PAINT` painted it. `BlackwallPresentWndProc` in `src/shims/d3d12_xs_shim.cpp` now handles `WM_ERASEBKGND` and `WM_PAINT` itself and calls `PaintBootStatusSurface` (`include/blackwall/runtime/boot_status.h`, `src/runtime/boot_status.cpp`), and `PresentWindowThread` arms the status and animation timers, sets the status title and forces a synchronous first paint with `RedrawWindow` before the first frame. When a frame presents the timers stop, the title returns to the base title and normal painting resumes. `tests/test_boot_status.cpp` adds a Windows-only pixel check of the direct surface on a white bitmap. `BLACKWALL_BOOT_STATUS` remains the switch, on by default. *Honest gaps:* no retail title was run on this branch; the paint path is verified by the Windows test and a local build.
BLACKWALL_TEXT

[[entry]]
title = Issue #1245: paint the boot status directly in the present window procedure
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1245
text <<BLACKWALL_TEXT
* **Issue #1245 (`n/present-window-paint-fix`):** `BlackwallPresentWndProc` in `src/shims/d3d12_xs_shim.cpp` paints the black boot-status surface, animated logo and status line directly on `WM_PAINT`/`WM_ERASEBKGND` via `PaintBootStatusSurface` (`src/runtime/boot_status.cpp`) instead of relying on the `#1243` subclass, and `PresentWindowThread` arms the timers and forces the first paint before the first frame. `tests/test_boot_status.cpp` adds a Windows-only pixel check of the surface. The switch stays `BLACKWALL_BOOT_STATUS`. *Honest gaps:* no retail title was run on this branch.
BLACKWALL_TEXT
