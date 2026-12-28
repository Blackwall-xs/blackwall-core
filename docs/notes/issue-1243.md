# Doc notes for issue 1243

[[entry]]
title = Runtime: attach the boot status paint and logo to the host present window
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-c
order = 1243
text <<BLACKWALL_TEXT
- [x] **Runtime: attach the boot status to the host present window ([Issue #1243](https://github.com/Blackwall-xs/blackwall-core/issues/1243), `n/present-window-boot-status`):** the white window seen at runtime was created in `src/shims/d3d12_xs_shim.cpp` `PresentWindowThread` as `BlackwallPresentWindowClass`, not by the guest. `PresentWindowThread` now calls `blackwall::runtime::AttachBootStatusToWindow(hwnd)` right after it creates the window and before the first show, so the same black surface, centered animated Blackwall logo and status line cover the pre-first-frame period there too; the subclass still removes itself and restores the base title once `BlackwallPresentedFrameCount` is non-zero, so the first present and steady-state rendering are unchanged. The `BlackwallPresentedFrameCount` shim export that a local merge dropped is restored so the first presented frame is observed and the subclass leaves. **Tests and docs.** `tests/test_boot_status.cpp` adds a Windows-only case that subclasses a plain host window and checks the status title after the first timer tick; `tests/test_d3d12_present_window.cpp` checks the real present window stays on the base title after the first frame. One CTest target is added. *(Phase C)*
BLACKWALL_TEXT

[[entry]]
title = 2026-12-28 (Session, n/present-window-boot-status - attach boot status to the host present window, issue #1243)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1243
text <<BLACKWALL_TEXT
- **2026-12-28 (Session, `n/present-window-boot-status` - attach boot status to the host present window, issue `#1243`):** the window the owner saw as a white rectangle is the one `PresentWindowThread` creates as `BlackwallPresentWindowClass`, while `#1237` only attached the boot status from the guest user32 overrides. `PresentWindowThread` (`src/shims/d3d12_xs_shim.cpp`) now calls `AttachBootStatusToWindow` before the window is first shown, so the pre-first-frame period shows the black surface, animated logo and status line, and the subclass is removed on the first presented frame as before. `tests/test_boot_status.cpp` adds a Windows-only host window attach case and `tests/test_d3d12_present_window.cpp` checks the title returns to the base title once a frame is presented. `BLACKWALL_BOOT_STATUS` is the existing switch, on by default. *Honest gaps:* the attach is Windows-only and no title was run on this branch.
BLACKWALL_TEXT

[[entry]]
title = Issue #1243: attach boot status to the host present window
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1243
text <<BLACKWALL_TEXT
* **Issue #1243 (`n/present-window-boot-status`):** `PresentWindowThread` in `src/shims/d3d12_xs_shim.cpp` calls `blackwall::runtime::AttachBootStatusToWindow(hwnd)` right after creating `BlackwallPresentWindowClass`, before the window is first shown, so the host present window shows the black boot-status surface, animated logo and status line until the first presented frame and then returns to the base title. `tests/test_boot_status.cpp` adds a Windows-only host window attach case and `tests/test_d3d12_present_window.cpp` checks the base title comes back after the first frame. The switch stays `BLACKWALL_BOOT_STATUS`. *Honest gaps:* Windows-only timer and no title was run.
BLACKWALL_TEXT
