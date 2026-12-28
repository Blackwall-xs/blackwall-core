# Doc notes for issue 1223

[[entry]]
title = d3d12_xs: carry the COM cache-record counters into the removal snapshot, boot report and diagnose
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-c
order = 1223
text <<BLACKWALL_TEXT
- [x] **d3d12_xs: carry the COM cache-record counters into the removal snapshot, boot report and diagnose ([Issue #1223](https://github.com/Blackwall-xs/blackwall-core/issues/1223), `n/removal-record-com-cache-counters`):** the first-removal snapshot recorded memory and frame figures but not the COM cache-record residency counters, so a removal could not state what the cache-record path had created, reused, held, swept or refused at that moment. `DeviceRemovalSnapshot` and `BootDeviceRemovalSnapshot` gain five additive zero-default fields (`com_created`, `com_reused`, `com_resident`, `com_swept`, `com_ceiling_refused`), captured by `CaptureDeviceRemovalSnapshot` from the shim's process-wide COM counters under the same publish lock. `FormatDeviceRemovalSnapshot` names the five keys on the removal detail line, the boot report writes them inside `device_removal` and reads them back, an older report without the keys parses unchanged with every counter at zero, and the diagnose finding text and JSON carry the same five values. `docs/SCHEMAS.md` names the keys. Verified in `tests/test_boot_report.cpp` (a synthetic removal with the five counters set round-trips through the boot report and appears in the diagnose Markdown and JSON, and a report without the keys parses with zeros) and `tests/test_d3d12_xs_abi.cpp` (the resource-creation removal latch snapshot carries zero-default counters and its detail line names them, and a live WARP creation armed by `BLACKWALL_PIPELINE_CREATED_CEILING` carries the non-zero counters into the published snapshot). Phase C stays 100% (15.0% weighted) and Total AAA Title Readiness stays 100.0%. *(Phase C)*
BLACKWALL_TEXT
