# Doc notes for issue 1237

[[entry]]
title = Runtime: pre-first-frame boot progress in the guest window title
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-c
order = 1237
text <<BLACKWALL_TEXT
- [x] **Runtime: show boot/first-frame progress in the window title before the first frame ([Issue #1237](https://github.com/Blackwall-xs/blackwall-core/issues/1237), `n/boot-progress-window-status`):** a title that creates its engine window before its first present left a white window with no way to tell a slow bring-up from a stall. **The status formatter.** `blackwall::runtime::BootStatusSnapshot`, `BootStatusPhase`, `FormatBootStatusTitle` and `FormatBootStatusLine` (`include/blackwall/runtime/boot_status.h`, `src/runtime/boot_status.cpp`) build one line from the current boot stage and the live counters: `pipeline created/refused` from `BlackwallGetPipelineCacheDescStats` (`Created`/`Refused`) and `com reuse/sweep` from its COM cache-record fields (`ComReused`/`ComSwept`), with the first device-removal reason appended as `removed 0x%08X` when the removal latch holds one. The base title is restored and the line is empty once a first frame has been presented. **The window attach and paint.** `AttachBootStatusToWindow` subclasses each window the guest creates through the user32 overrides in `src/loader/guest_modules.cpp`, arms a one-second status timer and a 40 ms animation timer, and paints a solid black background with the animated Blackwall iceberg mark centred and the status line below it (`src/runtime/boot_status_logo_data.h`). On the first frame presented the subclass and both timers are removed, the base title is restored and the window pays nothing. The presented frame count is exported from the shim as `BlackwallPresentedFrameCount`, and the runner sets the process-wide boot stage as each stage timer starts in `src/runtime/emulator.cpp`. **The switch.** `BLACKWALL_BOOT_STATUS` is a class B switch on by default; exact `0` turns the status off and leaves every window title at the base title. **Tests and docs.** `tests/test_boot_status.cpp` (new target `test_boot_status`, `win32;cpu`) checks the base title after the first frame, the exact title and line before it, the removal-reason suffix, the stage names and the switch; `docs/ENV_SWITCHES.md`, `src/runtime/settings_catalog.cpp`, `tests/test_settings_catalog.cpp` and `src/gpu/warm_manifest.cpp` carry the switch. One CTest target is added. *(Phase C)*
BLACKWALL_TEXT

[[entry]]
title = 2026-12-28 (Session, n/boot-progress-window-status - pre-first-frame window title status, issue #1237)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1237
text <<BLACKWALL_TEXT
- **2026-12-28 (Session, `n/boot-progress-window-status` - pre-first-frame window title status, issue `#1237`):** the guest window was a white surface until the first frame, so a slow bring-up and a stall looked the same. `blackwall::runtime::BootStatusSnapshot`, `BootStatusPhase`, `FormatBootStatusTitle` and `FormatBootStatusLine` (`include/blackwall/runtime/boot_status.h`, `src/runtime/boot_status.cpp`) format the current boot stage and the live pipeline created/refused and COM cache-record reuse/sweep counters, with the first removal reason when one latched. `AttachBootStatusToWindow` subclasses each guest window created through the user32 overrides, arms a one-second status timer and a 40 ms animation timer, paints a solid black background with the animated Blackwall iceberg mark centred and the status line below it, and removes the subclass and both timers and restores the base title once `BlackwallPresentedFrameCount` is non-zero. `BLACKWALL_BOOT_STATUS` is on by default and exact `0` turns it off. `tests/test_boot_status.cpp` adds the `win32;cpu` target `test_boot_status`; the switch is in `docs/ENV_SWITCHES.md`, the settings catalog and the warm manifest. *Honest gaps:* the timer is Windows-only and no title was run on this branch; the formatting and switch are covered device-free.
BLACKWALL_TEXT

[[entry]]
title = Issue #1237: pre-first-frame boot progress in the guest window title
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1237
text <<BLACKWALL_TEXT
* **Issue #1237 (`n/boot-progress-window-status`):** `blackwall::runtime::BootStatusSnapshot`, `BootStatusPhase`, `FormatBootStatusTitle` and `FormatBootStatusLine` (`include/blackwall/runtime/boot_status.h`, `src/runtime/boot_status.cpp`) format the current boot stage and the live pipeline created/refused and COM cache-record reuse/sweep counters, plus the first removal reason when one latched. `AttachBootStatusToWindow` subclasses each guest window created through the user32 overrides in `src/loader/guest_modules.cpp`, arms a one-second status timer and a 40 ms animation timer, paints a solid black background with the animated Blackwall iceberg mark centred and the status line below it, and removes the subclass and both timers, restoring the base title, once `BlackwallPresentedFrameCount` is non-zero. The switch `BLACKWALL_BOOT_STATUS` is on by default and exact `0` turns it off. `tests/test_boot_status.cpp` is the new `win32;cpu` target `test_boot_status`; `docs/ENV_SWITCHES.md`, `src/runtime/settings_catalog.cpp`, `tests/test_settings_catalog.cpp` and `src/gpu/warm_manifest.cpp` carry the switch. *Honest gaps:* Windows-only timer, device-free test coverage, and no title was run.
BLACKWALL_TEXT
