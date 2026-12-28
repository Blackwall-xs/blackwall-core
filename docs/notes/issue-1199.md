# Doc notes for issue 1199

[[entry]]
title = d3d12_xs: route the signature coverage serializer call through the PSO SEH guard
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 1199
text <<BLACKWALL_TEXT
- [x] **Signature coverage serializer call under the PSO SEH guard ([Issue #1199](https://github.com/Blackwall-xs/blackwall-core/issues/1199), `n/d3d12-coverage-serializer-seh-guard`):** the coverage repair was the last direct host root-signature serializer call not under the guard, so a driver fault there ended the process instead of answering a failed repair. `src/gpu/pso_signature_coverage.cpp` now runs the versioned serializer call in `BuildRootSignatureCoverage` under `BwPsoGuardedCompile` when the existing `BLACKWALL_PSO_COMPILER_GUARD` policy is on, and makes the bare `D3D12SerializeVersionedRootSignature` call when it is off. On a caught fault the serializer's published out blob and error blob are released and cleared, `out_blob` is cleared and the repair returns false, the same refusal a failed serialize gives; the caught fault is counted by the existing `BwPsoGuardFaultCount` and recorded by the existing guard record with the label `CoverageRootSignatureSerialize`. `include/blackwall/gpu/pso_signature_coverage.h` adds the one-shot test arm `BwPsoSignatureCoverageArmSerializeFault` (NOT retail ABI), and `tests/test_pso_signature_coverage.cpp` adds `TestCoverageSerializerGuard`: a clean guarded repair returns the same bytes as the unguarded call, no fault is counted, and an armed fault returns false with an empty output blob and one more caught fault, while an unspent arm never leaks into a later call. Local Release MSVC x64 Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`: `test_pso_signature_coverage` passed. No CTest target is added: **260/260** Windows CTest targets and 275 managed targets. Phase E stays 100% and Total AAA Title Readiness stays 100.0%. *Honest gaps:* the fault is injected through the test probe rather than a live driver serializer fault, and no retail title was run. *(Phase E)*
BLACKWALL_TEXT

[[entry]]
title = 2026-12-26 (Session, n/d3d12-coverage-serializer-seh-guard - signature coverage serializer under the guard, issue #1199)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1199
text <<BLACKWALL_TEXT
- **2026-12-26 (Session, `n/d3d12-coverage-serializer-seh-guard` - signature coverage serializer under the guard, issue `#1199`):** the signature coverage repair still called the host root-signature serializer directly, the last unguarded serializer call after the shim helpers landed in issue #1189. `src/gpu/pso_signature_coverage.cpp` now wraps the versioned `D3D12SerializeVersionedRootSignature` call in `BuildRootSignatureCoverage` with `BwPsoGuardedCompile` when the existing `BLACKWALL_PSO_COMPILER_GUARD` policy is on (resolved from the same published value), and makes the bare call when it is off. A scalar-only `CoverageSerializeVersionedRootSigBody` carries the driver call. On a caught access-violation fault the serializer's published out blob and error blob are released and cleared, `out_blob` is cleared, and the repair returns false; the fault is counted by the existing `BwPsoGuardFaultCount` and recorded by the existing guard record with the call label `CoverageRootSignatureSerialize`. `include/blackwall/gpu/pso_signature_coverage.h` adds the one-shot test arm `BwPsoSignatureCoverageArmSerializeFault` (NOT retail ABI). `tests/test_pso_signature_coverage.cpp` adds `TestCoverageSerializerGuard` (device free): a clean guarded repair returns the same bytes as the guard-off call, the caught-fault count is unmoved, an armed fault returns false with an empty output blob and increments the count, and an unspent arm does not leak into a later call. Local Release MSVC x64 Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`: `test_pso_signature_coverage` passed. No CTest target is added: **260/260** Windows CTest targets and 275 managed targets. *Honest gaps:* the fault is injected through the test probe rather than a live driver fault, and no retail title was run.
BLACKWALL_TEXT

[[entry]]
title = Issue #1199: signature coverage serializer call under the PSO SEH guard
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1199
text <<BLACKWALL_TEXT
* **Issue #1199 (`n/d3d12-coverage-serializer-seh-guard`):** the signature coverage repair's direct host root-signature serializer call now runs under the existing `BwPsoGuardedCompile` policy, behind the existing `BLACKWALL_PSO_COMPILER_GUARD` switch and unchanged when the guard is off. `src/gpu/pso_signature_coverage.cpp` adds the scalar-only `CoverageSerializeVersionedRootSigBody` body, releases and clears the serializer's out blobs on a caught fault, clears the repair's output blob and returns false, and counts the fault on the existing `BwPsoGuardFaultCount`. `include/blackwall/gpu/pso_signature_coverage.h` adds the `BwPsoSignatureCoverageArmSerializeFault` test arm (NOT retail ABI), and `tests/test_pso_signature_coverage.cpp` adds `TestCoverageSerializerGuard` (device free, clean bytes equal to the unguarded call, armed fault refused and counted). Verified by `test_pso_signature_coverage` in a local Release MSVC x64 Ninja build with warnings as errors; no CTest target added (260/260 Windows CTest targets, 275 managed targets). *Honest gaps:* the fault is injected through the test arm rather than a live driver fault, and no retail title was run.
BLACKWALL_TEXT
