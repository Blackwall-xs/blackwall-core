# Doc notes for issue 203

[[entry]]
title = F57 - Dynamic D3D12 Agility SDK Version Probing (Issue #203, n/f57-dynamic-agility-sdk-probe
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 16
text <<BLACKWALL_TEXT
- [x] **F57 \u2014 Dynamic D3D12 Agility SDK Version Probing ([Issue #203](https://github.com/Blackwall-xs/blackwall-core/issues/203), `n/f57-dynamic-agility-sdk-probe`):** The runner now probes the colocated `D3D12\D3D12Core.dll` (Agility SDK runtime) at startup by reading its `VS_FIXEDFILEINFO` version resource directly from disk, before any D3D12 initialization. This determines the exact supported `D3D12SDKVersion` (e.g., 614/620+) and logs the selected runtime path, version, and Agility SDK feature tier (`ID3D12Device15`, Enhanced Barriers, `D3D12_OPTIONS22`) in boot diagnostics. If the colocated DLL is missing or unreadable, the runner falls back cleanly to the OS System32 runtime. Unit tests verify version extraction, fallback behavior, and capability reporting.
BLACKWALL_TEXT
