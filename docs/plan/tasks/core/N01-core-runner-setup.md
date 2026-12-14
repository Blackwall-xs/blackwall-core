---
id: N1
title: Core runner setup (C++20/CMake, GPL-3.0-or-later)
track: core
stage: 3
status: done
issue: 30
blocked_by: [V1, V2, V3, V4]
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/core/N01-core-runner-setup.md, CMakeLists.txt, LICENSE, .github/workflows/ci.yml, tools/check_gates.py, include/blackwall/version.hpp, src/main.cpp, tests/test_version.cpp]
profile: [Core, C++]
adrs: [0001-cplusplus-core-language]
---

# N1 - Core runner setup (C++20/CMake, GPL-3.0-or-later)

## What to build

Initialize the Blackwall core repository (`Blackwall-xs/blackwall-core`) as the runner codebase: C++20/CMake build, GPL-3.0-or-later license, project structure, build configuration, CI workflow, and basic scaffolding. The core is adapted from ScarlettX per ADR 0001. This is the foundation for all stage 3 runner work.

## Scope

**In scope:**
- `Blackwall-xs/blackwall-core` repository initialization (C++20/CMake)
- GPL-3.0-or-later license
- Project directory structure (src, include, tests, exp, docs, tools)
- CMake build configuration
- CI workflow (gates G1-G3)
- Basic scaffolding (CMakeLists.txt, main entry, version header)

**Out of scope:**
- PE loader, import routing (N2)
- D3D12.X translation layer (N3)
- XMem memory mapping (N4)
- Shader translator (V1, stage 2)

## Acceptance criteria

- [x] `Blackwall-xs/blackwall-core` repository created (C++20/CMake, GPL-3.0-or-later)
- [x] CMake builds cleanly with no warnings — for the N1 scaffolding targets
      (`blackwall`, `test_version`) at `/W4 /WX`; `blackwall_core` (loader, GPU
      and shim sources) is still outside `blackwall_enable_warnings()` and
      reports C4189 and C4324 there. See the Outcome.
- [x] CI workflow runs gates G1-G3 on push/PR — the core repository's own G1-G3,
      in `tools/check_gates.py`, run by the `Gates G1-G3` job of
      `.github/workflows/ci.yml`. There is no `tools/check-gates.ps1` in the
      core and none is needed; that script is this repository's.
- [x] Basic scaffolding compiles and runs (hello-world level)
- [x] ADR 0001 (C++ core language) referenced

## Note (2026-12-05)

Two details of the scope above do not match the repository that now exists, and
are kept as written rather than rewritten:

- The repository is named `Blackwall-xs/blackwall-core` (the short name
  `Blackwall-xs/Blackwall` redirects to it).
- The core repository has **no** `tools/check-gates.ps1` and no G1-G3 gates.
  Its CI runs `pr-hygiene` (template sections, `## Task`, no personal absolute
  paths in added lines) and `build-and-test` (Release configure, build, full
  `ctest`). Its local gates are the same build and test run plus the
  `.githooks/pre-push` hook, as its `README.md` and `CONTRIBUTING.md` state.

**Update (2026-12-06).** The second bullet above is now out of date in one
part. The core repository does have G1-G3 gates: `tools/check_gates.py`
(Python, not PowerShell) implements them, and `.github/workflows/ci.yml` runs
them in a `Gates G1-G3` job on push to `main` and on every pull request. The
note is kept as it was written on 2026-12-05; what it says about
`tools/check-gates.ps1` still holds, because that script belongs to this
repository and the core has its own.

## Outcome

The repository `Blackwall-xs/blackwall-core` exists as the runner codebase:
C++20/CMake (`cmake_minimum_required(VERSION 3.20)`, `CMAKE_CXX_STANDARD 20`,
`CMAKE_CXX_EXTENSIONS OFF`), GPL-3.0-or-later in `LICENSE` and as an
`SPDX-License-Identifier` line in every source file, and the layout this plan
indexes (`include/`, `src/`, `tests/`, `docs/`, `tools/`, `.githooks/`;
the scope above also names `exp/`, which the core root does not carry today).
Delivered by [PR #39](https://github.com/Blackwall-xs/blackwall-core/pull/39)
("N1: core runner setup - version single source, scaffolding warnings,
repository gates"), squash-merged on 2026-12-06T02:55:46Z at merge commit
`dc2b113`; plan issue #30 was closed on 2026-12-06T04:47:04Z.

What it delivered, and where it is:

- **One place for the version.** `project(Blackwall VERSION 0.1.0 ...)` in
  `CMakeLists.txt` is the single source of truth; the build passes
  `BLACKWALL_VERSION_*` down into `include/blackwall/version.hpp`, and
  `tests/test_version.cpp` fails when the header and the CMake values
  disagree. `blackwall --version` prints `Blackwall 0.1.0
  (GPL-3.0-or-later)`.
- **The repository gates.** `tools/check_gates.py` implements G1 (hygiene: no
  personal absolute paths, no forbidden binary or game-asset files in the
  tracked tree), G2 (every relative markdown link resolves) and G3 (every
  `tools/*.py` parses). `.github/workflows/ci.yml` runs them in a `Gates
  G1-G3` job on push to `main` and on every pull request, and `.gitlab-ci.yml`
  runs the same script in its `gates` stage. `README.md` section "Repository
  gates" and `CONTRIBUTING.md` point at that one script.
- **The warnings policy.** `blackwall_enable_warnings()` applies `/W4
  /permissive-` (`-Wall -Wextra` elsewhere) and adds `/WX` (`-Werror`) when
  `BLACKWALL_WARNINGS_AS_ERRORS` is on, which is what CI configures.
- **ADR 0001 is referenced** from `include/blackwall/version.hpp`,
  `README.md` and `docs/README.md`.

How it was verified: the CI run for `main` at `c69bbf6`
(2026-12-06T19:16:34Z) is green on all four checks - `Gates G1-G3`,
`build-and-test`, `pr-hygiene` (pull requests only) and `xmem-mapping-linux` -
and every earlier `main` run is green on the same set. The local gate recorded
on the PR head was MSVC 19.44 (VS 2022 Build Tools) with Ninja, Release:
`0 warnings`, `ctest` 30/30, and `python tools/check_gates.py` printing G1 PASS
(179 tracked files), G2 PASS (10 markdown files), G3 PASS (2 python tools).

Two parts of the scope do not land as the text above reads, and they stay
recorded rather than smoothed over:

- **"CMake builds cleanly with no warnings" holds for the scaffolding targets,
  not for the whole tree.** `blackwall` and `test_version` are warning-clean at
  `/W4 /WX` and CI keeps them there. `blackwall_core` is deliberately left out
  of `blackwall_enable_warnings()` because it still reports C4189 (unused
  local) and C4324 (structure padding); `CMakeLists.txt` says so where the
  function is defined, and a source that is clean opts in on its own through
  `blackwall_enable_warnings_for_source()`. Bringing the library up to `/W4` is
  a change of its own and is not part of this task.
- **The gates are the core's own, and they are Python.** The criterion asks for
  G1-G3 in CI on push and pull request, and that is what exists. It is not the
  plan repository's `tools/check-gates.ps1`: the core carries no such script
  and its G2 does not check task front matter, because the core holds runner
  code and no task files.

Next step: bring `blackwall_core` up to `/W4` and into
`blackwall_enable_warnings()`, so the strict-warnings build covers the whole
repository instead of the scaffolding alone.
