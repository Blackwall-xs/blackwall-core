# Doc notes for issue 1247

[[entry]]
title = Runtime: robust fullscreen boot status overlay for the visible guest window
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-c
order = 1247
text <<BLACKWALL_TEXT
- [x] **Runtime: robust fullscreen boot status overlay for the visible guest window ([Issue #1247](https://github.com/Blackwall-xs/blackwall-core/issues/1247), `n/port-window-status-prs`):** after #1246 a local run still showed a plain white guest window, because the subclass could be replaced or never painted. `AttachBootStatusToWindow` (`src/runtime/boot_status.cpp`) now starts a runtime-owned topmost overlay window (`BlackwallBootStatusOverlay`) on the primary screen: a solid black surface with the centered animated Blackwall iceberg mark and the live status line (boot stage, pipeline created/refused, COM cache-record reuse/sweep, first removal reason), kept current by a 40 ms timer and destroyed as soon as a frame presents or the target window goes away. The host present window keeps a black background (`GetStockObject(BLACK_BRUSH)` in `PresentWindowThread`, `src/shims/d3d12_xs_shim.cpp`). Issue #1274 headless behavior is preserved: the overlay is never created and `BootStatusSurfaceActive` stays false when `BLACKWALL_HEADLESS` is truthy, and exact `BLACKWALL_BOOT_STATUS=0` disables both the overlay and the direct present-window paint. **Tests.** `tests/test_boot_status.cpp` replaces the subclass attach case with a window test that waits for the topmost overlay, checks its status title and screen-sized rect, and checks it destroys itself when the target closes, plus headless and switch-off suppression cases. *(Phase C)*
BLACKWALL_TEXT

[[entry]]
title = 2026-12-29 (Session, n/port-window-status-prs - fullscreen boot status overlay for the visible guest window, issue #1247)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1247
text <<BLACKWALL_TEXT
- **2026-12-29 (Session, `n/port-window-status-prs` - fullscreen boot status overlay for the visible guest window, issue `#1247`):** the visible white surface was the guest window itself, so the subclass path could not paint it reliably. `AttachBootStatusToWindow` (`src/runtime/boot_status.cpp`) now creates a separate topmost overlay window on its own thread covering the primary screen with the black surface, animated logo and live progress title, refreshed every 40 ms and destroyed on the first presented frame or when the target window disappears. `PresentWindowThread` (`src/shims/d3d12_xs_shim.cpp`) keeps the black background brush. Headless runs (`BLACKWALL_HEADLESS` truthy) suppress the overlay and make `BootStatusSurfaceActive` false, and exact `BLACKWALL_BOOT_STATUS=0` turns it off. `tests/test_boot_status.cpp` verifies the overlay window, its topmost style, its status title, auto-dismiss on target close and both suppression paths. *Honest gaps:* no retail title was launched on this branch; the overlay and paint path are verified by the Windows test and a local build.
BLACKWALL_TEXT

[[entry]]
title = Issue #1247: fullscreen boot status overlay for the visible guest window
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1247
text <<BLACKWALL_TEXT
* **Issue #1247 (`n/port-window-status-prs`):** `AttachBootStatusToWindow` (`src/runtime/boot_status.cpp`) starts a runtime-owned topmost overlay window (`BlackwallBootStatusOverlay`) that covers the primary screen with the black boot-status surface, animated logo and live status title until the first frame presents or the target window goes away, replacing the unreliable guest-window subclass. `PresentWindowThread` keeps a black background brush. Headless runs and `BLACKWALL_BOOT_STATUS=0` suppress the overlay; `tests/test_boot_status.cpp` covers the overlay window, its auto-dismiss and both suppression paths. *Honest gaps:* no retail title was run on this branch.
BLACKWALL_TEXT
