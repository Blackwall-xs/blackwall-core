# Doc notes for issue 686

[[entry]]
title = In-place mip-residency guard keeping the previous mip chain on VRAM OOM (Issue #686, n/mip-residency-oom-guard
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-d
order = 25
text <<BLACKWALL_TEXT
- [x] **In-place mip-residency guard keeping the previous mip chain on VRAM OOM ([Issue #686](https://github.com/Blackwall-xs/blackwall-core/issues/686), `n/mip-residency-oom-guard`):** `MipResidencyGuard` (`include/blackwall/gpu/mip_residency_guard.h`, `src/gpu/mip_residency_guard.cpp`) tracks the resident `min_mip` / `mip_count`, each resident mip's allocation handles and bytes and the chain generation per tracked streamed texture. `Promote` is two-phase: it allocates every mip of the target range through an injected allocator hook into a staging chain, swaps the staged chain in and releases the previous chain only once every allocation succeeded, and on any allocation failure releases the staged allocations and leaves the previous range, handles, bytes and generation untouched; `Demote` narrows the range in place, releasing only the mips that leave it and keeping the retained handles. Zero-count or out-of-bounds ranges, unknown textures and missing hooks are refused with no state change. Covered by the new device-free `test_mip_residency_guard` (`win32;cpu`), which adds one CTest target on the merged base `origin/main` at `a854588b` (213 Windows CTest targets: 209 `blackwall_add_test` names plus 4 literal blocks; 221 managed targets: 213 `win32`, 8 `linux-safe`, 50 `cpu`, 171 `gpu`, 9 `vulkan`): **214/214** Windows CTest targets (210 `blackwall_add_test` names plus 4 literal blocks) and 222 managed targets (214 `win32`, 8 `linux-safe`, 51 `cpu`, 171 `gpu`, 9 `vulkan`). Class B rationale: unwired decision-layer library with no runtime consumer and no switch, so no default path changes and no A/B measurement applies. *Honest gaps:* the guard is not called by the texture shim yet and OOM is simulated through the injected hook, not a host allocation failure.
BLACKWALL_TEXT

[[entry]]
title = Issue #686 (n/mip-residency-oom-guard
doc = docs/HANDOFF.md
section = handoff/milestones
order = 15
text <<BLACKWALL_TEXT
* **Issue #686 (`n/mip-residency-oom-guard`):** `MipResidencyGuard` (`include/blackwall/gpu/mip_residency_guard.h`, `src/gpu/mip_residency_guard.cpp`) tracks a streamed texture's resident `min_mip` / `mip_count`, each resident mip's handles and bytes and the chain generation; `Promote` allocates the whole target chain through an injected allocator hook into staging, swaps it in and releases the previous chain only when every allocation succeeded, and on OOM releases the staged allocations and leaves the previous chain untouched, while `Demote` narrows the range in place. Covered by the new device-free `test_mip_residency_guard` (`win32;cpu`), one new CTest target over the merged base `origin/main` at `a854588b` (213 Windows CTest targets and 221 managed targets: 213 `win32`, 8 `linux-safe`, 50 `cpu`, 171 `gpu`, 9 `vulkan`): **214/214** Windows CTest targets (210 `blackwall_add_test` names plus 4 literal blocks) and 222 managed targets (214 `win32`, 8 `linux-safe`, 51 `cpu`, 171 `gpu`, 9 `vulkan`). Unwired decision-layer library; no default-path change and no A/B applies.
BLACKWALL_TEXT
