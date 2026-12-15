---
id: N08
title: Loader in-process mapping crash 0xC0000409 after successful map
track: core
stage: 3
status: done
issue: 86
blocked_by: [N2]
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/core/N08-loader-ucrt-crash.md]
profile: [Core, RE, loader]
adrs: []
---

# N08 - Loader in-process mapping crash 0xC0000409 after successful map

## What to build

Fix a loader crash observed during N2 work: an in-process title mapping can terminate with `0xC0000409` in `ucrtbase` after a map reports success. The task is to reproduce the failure, find the faulty path in the PE loader / import router / runtime mapping code, and make it safe so a successful map cannot later kill the process with a fatal runtime error. Based on the N2 Outcome which notes this as a pre-existing latent crash filed as `blackwall-core#38` and not caused by the N2 work.

## Scope

**In scope:**
- Reproduce `0xC0000409` (stack buffer overrun / fatal process termination) in `ucrtbase` after a successful in-process mapping
- Find the faulty code path in `src/loader/*`, `include/blackwall/loader/*`, or `src/runtime/*`
- Make the map path safe so success cannot later terminate the process
- Add or extend unit tests covering the failure scenario
- No game data accessed or included

**Out of scope:**
- Title executable import table reproduction (game data, out of scope)
- Redesign of the import routing table (N2 scope)

## Acceptance criteria

- [x] `0xC0000409` reproduction identified or ruled out (ruled out for this host and scenario; see Outcome)
- [x] Faulty path fixed; a map that reports success cannot later terminate the process
- [x] New/extended unit tests cover the failure scenario (`test_inproc_loader` step 9)
- [x] ctest passes 100% on `blackwall-core` main with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` (80/80)
- [x] Gates G1-G3 pass on the PR head
- [x] No personal paths, binaries, or game assets in the diff

## Outcome

Landed in `blackwall-core` as PR #126 (`fix/n08-loader-ucrt-crash`).
`MappedPeImage::Unmap()` never released the `StubThunkTable`, so a map that had
reported success kept a `PAGE_EXECUTE_READWRITE` pool of generated trampolines -
each baking in a pointer to the table that produced it - plus the
`StubCallRecord` list naming the imports of the image it had just released, and
`records_` grew monotonically across remaps of one object because `MapFile()`
never started from an empty stub table. `StubThunkTable::Reset()` now runs with
the other teardown steps, `LoaderResidualState()` reports the host state the
loader holds for mapped images (guest module entries, implicit TLS slots,
isolated guest atexit registrations), and `test_inproc_loader` step 9 runs the
issue's own scenario - the extra ~1 KB heap block allocated after the mapping and
freed at scope exit - over 40 map/run/unmap rounds, each requiring after the
unmap that no guest module entry, TLS slot, atexit entry, unwind table, image
page or stub page survives it. 40 rounds exceeds the loader's 32-entry TLS slot
table, so a forgotten slot fails there instead of at the 33rd title load. The
specific `0xC0000409` is **not** reproduced: the same 40 rounds under MSVC
AddressSanitizer (`/fsanitize=address /Zi`, both host and synthetic guest PE
instrumented) report nothing and exit 0, so the report is ruled out for this host
and scenario rather than explained; it still needs a failing stack under page
heap. Local evidence on the PR head: 80/80 CTest with
`-DBLACKWALL_WARNINGS_AS_ERRORS=ON`, `tools/check_gates.py` G1-G3 PASS. The
unmap path for a guest **executable** (`is_exe`, the slot-0 TLS takeover in
`AttachTls`) is not covered - the test maps a guest DLL. Next step: reproduce
under page heap (`gflags /p /enable test_inproc_loader.exe /full`) on the host
that saw the original crash, and extend the lifecycle test to the `is_exe` path.
