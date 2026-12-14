---
id: N2
title: PE loader and import routing
track: core
stage: 3
status: done
issue: 31
blocked_by: [E1, N1]
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/core/N02-pe-loader-import-routing.md, include/blackwall/loader/import_router.h, include/blackwall/loader/pe_loader.h, include/blackwall/loader/pe_mapper.h, src/loader/import_router.cpp, src/loader/pe_loader.cpp, src/loader/pe_mapper.cpp, include/blackwall/core/config.h, src/runtime/emulator.cpp, tests/test_import_router.cpp, tests/test_inproc_loader.cpp]
profile: [Core, RE]
adrs: []
---

# N2 - PE loader and import routing

## What to build

Implement the PE loader and import routing for the runner. The loader maps a title's EXE and DLLs into the runner's process (relocations, imports, delay-loads, TLS callbacks, exception tables). Import routing decides where each import goes: our replacement library, the title's own DLL, the Windows DLL of the same name, or a logged stub. Based on E1's classification rule (native Windows vs console library).

## Scope

**In scope:**
- PE EXE/DLL mapping into runner process
- Relocations, delay-loads, TLS callbacks, exception tables
- Import routing table (replacement / title DLL / Windows DLL / logged stub)
- Classification rule: native Windows function vs console library function
- Stub implementation for not-implemented functions (logs the call)

**Out of scope:**
- Console library implementations (stage 3 core, separate tasks)
- Title executable import table reproduction (game data, out of scope)

## Acceptance criteria

- [x] PE loader maps EXE and DLLs into runner process
- [x] Relocations, delay-loads, TLS callbacks, exception tables handled
- [x] Import routing table classifies each import correctly
- [x] Logged stubs record calls to report.json after a run
- [x] No import table, size, or library list from game binary included

## Outcome

Landed in `blackwall-core` as four class-B pull requests, all merged on 2026-12-05: #30 the import routing table behind an off-by-default switch (merged 19:55Z); #35 the run report that records each routing decision and each stub hit; #36 the delay-load pass; #37 loading of title-shipped DLLs from the package directory (merged 20:21Z, the merge that closed plan issue #31). Each PR passed the repository gates (local build and ctest, 30/30) and CI before its merge; `main` was green at 5267eed afterwards. Behaviour with the switch off is unchanged. A pre-existing latent `0xC0000409` crash observed during the work is filed as `blackwall-core#38` and is not caused by this work. Tracks plan issue #31 (N2).
