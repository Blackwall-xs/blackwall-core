# Contributing to Blackwall

This repository follows the **Blackwall-xs** organization workflow so all
maintainers and contributors can work in parallel without breaking `main` or
creating avoidable merge conflicts.

## 0. Access and what this project is

- **This repository is public.** Anyone can read the tree, open an issue and
  send a pull request; there is no invitation and no private gate. The
  Blackwall Discord (<https://discord.gg/eeuYhcP3av>) is for coordination, not
  access.
- **No build is published.** No release, no installer, no download and no CI
  artifact to install, because nothing runs end to end yet. What you run is
  what you build from your own checkout.
- **Blackwall is a title runner, not an emulator.** It maps a title's own x64
  code and replaces console libraries; it emulates no console CPU and no
  console hardware. Write about it that way in code, docs, issues and pull
  requests.
- **The base is licensed under GPL-3.0-or-later** (see [`LICENSE`](LICENSE)).
  Every file in the tree was written for Blackwall as a clean-room original C++
  implementation; no third-party source was imported or imported under any
  permission. See [`docs/PROVENANCE.md`](docs/PROVENANCE.md) before you reason
  about where a file came from.

## 1. Core Rules

1. **Work strictly through Issues and Pull Requests.** Every code or task change
   starts from a claimed GitHub issue (`ready` label, unassigned) — claim it
   first by assigning yourself and switching `ready` -> `in-progress`:
   ```sh
   gh issue edit <number> --repo Blackwall-xs/blackwall-core --add-assignee <you> --remove-label ready --add-label in-progress
   ```
   Every PR must link its issue in `## Task` (`Closes #<number>`, or `no task`
   only for trivial Class A doc fixes).
2. **Nobody pushes directly to `main`.** Every change enters `main` through a
   pull request, and **a maintainer merges their own pull request only after
   another maintainer has reviewed it**. A self-review, a green CI run, or an
   approving comment from the author is not a review by another maintainer.
3. **One focused change per PR.** Target ~400 changed lines of code per PR as a
   reference. Large subsystems (such as Tier 3 shader/GPU tracks) must land in
   small, independently testable stages — each stage its own issue, branch, and
   PR. Do not mix refactoring with behaviour changes.
4. **Never push to another contributor's branch.** Leave review feedback on
   their PR instead.
5. **Keep `main` fresh locally.** Before starting a new branch, run
   `git fetch origin` and branch from `origin/main`.
6. **Enable the local pre-push guard.** This is expected of every clone, not an
   optional extra. `main` is protected by the repository ruleset
   `protect-main` (required pull request and four required checks);
   `.githooks/pre-push` is a fast local guard, not the only protection. Set it
   once per clone:
   ```sh
   git config core.hooksPath .githooks
   ```
   Check it took effect with `git config --get core.hooksPath`, which must print
   `.githooks`. A direct push to `main` is rejected by the ruleset, and the
   change will have to be reverted.

7. **WIP cap per contributor.** Keep at most **2–3 active `in-progress` assigned
   issues** at a time (excluding long-running milestone trackers). Unassign idle
   claims and restore `ready` if work is paused. Do not hoard claims.

8. **Non-blocking follow-ups stay unassigned.** When you discover a non-blocking
   bug, CI/tooling gap, or follow-up improvement while working on a PR, file it
   as a new issue with the `ready` label and **leave it unassigned** so another
   contributor can pick it up.

9. **When to claim a newly filed blocker.** Only claim a newly filed follow-up
   yourself if it directly **blocks** your current PR (for example, a pre-existing
   `main` regression breaking your local `ctest` or a CI gate) and it stays within
   your active WIP cap (rule 7). Otherwise file it `ready` and leave it unassigned
   per rule 8.

## 2. Repositories & Claiming Work

There are two active code repositories plus the org `.github` repository (the
organisation profile and brand assets), and each name is written in full
wherever it is referenced:

| Repository | Purpose |
| :--- | :--- |
| `Blackwall-xs/blackwall-core` | This repository: the runner core, HLE shims, tests and CI. It also owns the plan, the architecture decision records and the reverse-engineering studies, under [`docs/plan/`](docs/plan/README.md). |
| `Blackwall-xs/Blackwall-xs.github.io` | The public project site. |

The planning repository `Blackwall-xs/blackwall-plan-tasks` was folded into this
tree and is archived. Its material lives in [`docs/plan/`](docs/plan/README.md),
and every issue, study, ADR and planning decision now belongs in
`Blackwall-xs/blackwall-core` like any other change.

The repository is public. The maintainers are `hexcess` (owner) and
`xydrogen-z` (CI and documentation), with `MarcosJava24` as a collaborator.

Work is claimed, never assigned silently: pick an issue in this repository that
is labelled `ready` and unassigned, assign yourself and move the label to
`in-progress` with the command in [§1.1](#1-core-rules) before you write code.
If you want to work on something that is not filed yet, open an issue first and
wait for a maintainer to label it `ready`. Merging follows the single rule in
[§1.2](#1-core-rules): another maintainer's review first, no direct pushes to
`main`.

### Labels, the board, and keeping a claim alive

The label on the issue is the state, and the organisation board
([`Blackwall-xs` project 1](https://github.com/orgs/Blackwall-xs/projects/1))
follows it. `ready`, `in-progress`, `blocked` and `needs-maintainer` are the
flow labels; `needs-info` marks an issue that waits on the reporter. When an
issue carries more than one flow label the strongest wins, in the order
`needs-maintainer`, `blocked`, `in-progress`, `ready`. A closed issue is done
whatever its labels said, so the flow labels come off when it closes.

- **A claim lapses after 7 days without a comment on the issue.** Say what moved
  at least once a week, or give the issue back.
- **If you stop, release it:** remove your assignment and put `ready` back, with
  one line on the issue saying why.
- **Nothing updates the board on its own.** Move the board item by hand after a
  label change, and expect a hand-synced board to lag until someone does.

### If you are stuck

Do not guess. Ask on the issue (`gh issue comment <number> --body "..."`) and
add `needs-info` when information is missing. When the answer needs a decision,
add `needs-maintainer` and list the options instead of picking one.

### After the merge

1. The merger closes the issue, or comments the PR link, the numbers and the
   next step on it, and takes the flow labels off.
2. The merger sets the board item to done.
3. If the PR changed a measured result or a stage's status, the figures of
   record in [`docs/TIER3_PROGRESS.md`](docs/TIER3_PROGRESS.md) and
   [`docs/AAA_READINESS.md`](docs/AAA_READINESS.md) are updated in the same PR
   or immediately after. The issue's entries go in `docs/notes/issue-<n>.md`
   (one file per issue), and `python tools/generate_status.py` refreshes the
   marked regions of the four living documents. Do not edit text between the
   `BLACKWALL_NOTES` markers by hand; see
   [Per-issue doc notes](#per-issue-doc-notes-docsnotes) below.

## 3. Licensing

### Inbound licence

Contributions are accepted under **GPL-3.0-or-later**, the same licence this
project ships under (see [`LICENSE`](LICENSE)), and by opening a pull request you
agree to license your contribution that way. There is no separate contributor
licence agreement to sign and no copyright assignment: you keep your copyright
and you grant the project and everyone downstream the terms of that licence.

### Licence headers

New source files carry the SPDX identifier as their first line:

```cpp
// SPDX-License-Identifier: GPL-3.0-or-later
```

Every `.cpp`, `.h` and `.hpp` you touch keeps that line if it already has one, so
a file that gains a header never loses it in a later edit. Most source files
carry an `SPDX-License-Identifier: GPL-3.0-or-later` line: 533 of 555 C/C++
files under `src/`, `include` and `tests/` already do, the remaining 22 are
being brought into line, and new files carry it from their first commit.
**Do not retrofit headers across the tree in this pull request or in any other
ordinary change**. Adding a header is a mechanical change and belongs in a
dedicated commit that touches nothing else.

## 4. Cite, Never Copy

Everything in this tree is written here. Reading third-party code to learn how a
mechanism works is expected and encouraged; taking its text is not.

The rule:

- Third-party code is read to learn a mechanism. The implementation committed
  here is our own, written against the behaviour that was learned, not against
  the source that showed it.
- Reference material is named in notes kept outside this repository — privately,
  not in a file that ships here. It is never transcribed into this tree.
- It is never pasted into a comment as a source fragment, not even a few lines
  "for reference", and not as a line-for-line translation with the identifiers
  swapped.
- It is never vendored: no third-party source file, header or archive is added to
  this repository to be compiled or linked.

If you cannot explain a change without pasting what you read, that is a sign the
mechanism is not understood yet. Ask a maintainer instead.

**Clean-room original implementation.** Everything in this tree was written
for Blackwall as an original C++ implementation; no third-party source file,
header or archive was imported into this tree, and none is compiled or
linked. The licence is GPL-3.0-or-later (see [`LICENSE`](LICENSE)). The
full statement is in [`docs/PROVENANCE.md`](docs/PROVENANCE.md).

## 5. Branch Naming Convention

Follow the Blackwall-xs prefix table:

| Prefix | Purpose | Example |
| :--- | :--- | :--- |
| `n/` | Core C++ implementation (this repo) | `n/rdna2-smem-interp` |
| `v/` | Proof of concept behind a switch | `v/gpu-indirect-clamp` |
| `fix/` | Bug or defect fix | `fix/bc1-pack-overflow` |
| `m/` | Benchmark and measurement | `m/shader-lift-perf` |
| `docs/` | Documentation and templates only | `docs/pr-workflow-setup` |
| `e/` | Study / reverse-engineering notes | `e/e2-vtable-notes` |
| `wip/` | Paused / uncompiled / untested work | `wip/wave64-draft` |
| `exp/` | Closed reference experiment (never merged) | `exp/alt-scheduler` |

## 6. PR Classes & Required Evidence

Fill in every section of [`.github/pull_request_template.md`](.github/pull_request_template.md).
An empty template is sent back.

| Class | Scope | Merge Requirement |
| :--- | :--- | :--- |
| **A** | Docs, templates, specs, ADRs | Review by another maintainer + completed template |
| **B** | Code behind an off-by-default switch | Review + CI (`build-and-test`) + PoC metric + honest gaps |
| **C** | Behaviour on by default / behaviour change | Review + CI (`build-and-test`) + CTest pass (`--output-on-failure`) + an A/B measurement against a control from `main` on the same machine |

## 7. Commits & AI Agents

- Commit under your own GitHub identity (noreply email recommended).
- Write commit messages in English: concise summary on line 1, rationale in the
  body.
- AI-authored commits carry a `Co-Authored-By:` trailer.
- Answer review with new commits on the same branch. Do not open a second PR for
  the same change.
- Every source file carries an `SPDX-License-Identifier: GPL-3.0-or-later`
  line. C/C++ files use `// SPDX-License-Identifier: GPL-3.0-or-later`, Python
  and module-definition files use `#`/`;`, and XML manifests use an XML
  comment. New files must carry it from their first commit.
- Keep all changes scoped strictly to the files needed for the PR to minimize
  conflicts with teammates.

## 8. Never Do

- **Never** commit proprietary Microsoft/Xbox binaries, retail keys, or
  commercial game data (assets, executables, decompiled code, strings, tables,
  addresses, or captures).
- **Never** put personal absolute paths (`C:\Users\...`, `E:\Workspace\...`,
  `/Users/...`, `/home/...`) in commits, docs, PRs, or issues.
- **Never** force-push to `main` or rewrite `main` history.
- **Never** start implementation before claiming an issue, and never open a non-doc PR without `Closes #<number>` in `## Task`.
- **Never** merge your own PR without another maintainer's review.
- **Never** mark tests or CI as passing without running CTest after your final
  edit.
- **Never** describe Blackwall as an emulator, and never offer, link to or
  promise a build, in a document, issue, PR or commit message. Both statements
  are decided in [ADR 0003](docs/plan/adr/0003-native-runner-no-published-build.md).
- **Never** treat third-party material as covered by this repository's licence.
  The licence is GPL-3.0-or-later and covers only what was written for
  Blackwall in this tree; every third-party project is read as reference only
  under section 4 and is not licensed under this repository's licence. See
[§4](#4-cite-never-copy) and [`docs/PROVENANCE.md`](docs/PROVENANCE.md).

## 9. Records: where a decision, a number and a finding go

- **A decision that binds future work** goes into an architecture decision
  record under [`docs/plan/adr/`](docs/plan/adr/README.md), not into a PR
  description and not into a comment.
- **A measured result** goes into [`docs/TIER3_PROGRESS.md`](docs/TIER3_PROGRESS.md)
  or [`docs/AAA_READINESS.md`](docs/AAA_READINESS.md), then the status artifacts
  are regenerated with `python tools/generate_status.py`.
- **The shared baseline header lines are generated, never hand-edited.** The
  CTest baseline block in [`docs/AAA_READINESS.md`](docs/AAA_READINESS.md),
  [`docs/HANDOFF.md`](docs/HANDOFF.md) and
  [`docs/TIER3_PROGRESS.md`](docs/TIER3_PROGRESS.md) is written by
  `python tools/generate_status.py` from `CMakeLists.txt` and the G6 label
  contract. A pull request adds only its own `docs/notes/issue-<n>.md` file
  (see [Per-issue doc notes](#per-issue-doc-notes-docsnotes)) and runs the
  generator; it does not rewrite the header lines, a branch SHA or a per-branch
  target count. Gate G4 fails locally and in CI when a committed block differs
  from a fresh render or a document carries a branch-specific `Base Branch:` or
  `Branch:` line. Earlier per-branch figures are frozen in
  [`docs/BASELINE_HISTORY.md`](docs/BASELINE_HISTORY.md).
- **A reverse-engineering finding** goes into [`docs/plan/re/`](docs/plan/re/README.md)
  and carries an evidence level: **A** proven and reproduced, **B** several
  independent observations agree, **C** a single observation. A finding without
  a level is a rumour.
- **A new or sharpened term** goes into [`docs/plan/GLOSSARY.md`](docs/plan/GLOSSARY.md).
- **A closed task with an outcome worth keeping** is recorded in the issue. The
  historical task files under [`docs/plan/tasks/`](docs/plan/tasks/README.md)
  are frozen delivery records and are not reopened.
- **The gates run before every PR**, and their summary is pasted into the PR's
  "Local gates" section:
  ```sh
  python tools/check_gates.py
  ```

### Per-issue doc notes (`docs/notes/`)

A pull request that records a per-issue entry writes it in its own file,
`docs/notes/issue-<n>.md` (one file per issue, so two PRs never edit the same
note file), then runs `python tools/generate_status.py` and commits the
refreshed documents. The four documents carry generated regions:

| Document | Section keys |
| :--- | :--- |
| [`docs/HANDOFF.md`](docs/HANDOFF.md) | `handoff/milestones` |
| [`docs/AAA_READINESS.md`](docs/AAA_READINESS.md) | `aaa-readiness/phase-a`, `aaa-readiness/phase-b-early`, `aaa-readiness/phase-b`, `aaa-readiness/phase-c`, `aaa-readiness/phase-d`, `aaa-readiness/phase-e` |
| [`docs/TIER3_PROGRESS.md`](docs/TIER3_PROGRESS.md) | `tier3-progress/track-1` through `tier3-progress/track-9`, plus `tier3-progress/track-9-early` and `tier3-progress/track-9-mid` |
| [`docs/FRAME_LOG.md`](docs/FRAME_LOG.md) | `frame-log/frame-stall-watchdog`, `frame-log/bottleneck-verdict`, `frame-log/stage4-report`, `frame-log/continuous-integration`, and `frame-log/entries` for a new issue-tied section |

Each region sits between `<!-- BLACKWALL_NOTES_START <section key> -->` and
`<!-- BLACKWALL_NOTES_END <section key> -->`. Text between the markers is
generated by `tools/generate_doc_notes.py` (called by `generate_status.py`);
never edit it by hand. Text outside the markers, including the free-form prose
and the historical entries that are not tied to one issue, stays hand-written in
place. A merge conflict inside a marked region is resolved by regenerating with
`python tools/generate_status.py`, never by hand-merging the rendered lines.
`python tools/generate_doc_notes.py --check` checks the note regions alone;
`generate_status.py --check` (gate G4) does the same and also verifies the
status artifacts and baseline blocks.

A note file holds one or more `[[entry]]` blocks. Every block has four header
lines and a verbatim text block:

```text
# Doc notes for issue 636

[[entry]]
title = XPackage install-chunk and uninstall slots answered from the offline package model
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-a
order = 2
text <<BLACKWALL_TEXT
- [x] **XPackage install-chunk ...**
BLACKWALL_TEXT
```

- `title` is a short label for the entry (metadata only, never rendered).
- `doc` is one of `docs/AAA_READINESS.md`, `docs/HANDOFF.md`,
  `docs/TIER3_PROGRESS.md` or `docs/FRAME_LOG.md`.
- `section` is a key from the table above and must belong to `doc`.
- `order` is a non-negative integer; entries of one section render in ascending
  order. It must be unique within the section. Migrated entries use `1`, `2`,
  `3`, ...; a new entry uses a number above the current maximum for that
  section (its issue number normally works).
- `text <<<DELIMITER>` starts the rendered text and a line holding only
  `<DELIMITER>` ends it (`<DELIMITER>` is one token of letters, digits or
  underscore, `BLACKWALL_TEXT` by convention). The text is rendered verbatim,
  including any trailing blank lines it carries.
- Files with a name other than `issue-<number>.md` under `docs/notes/`, an
  unknown key, doc or section, a missing key, a duplicate order and an
  unterminated text block are refused with the file and line number.
- Do not put the em-dash character in a note file. A migrated entry that needs
  one stores the escape `\u2014`, which the generator expands to the character;
  `\\u2014` is the literal escape text. A literal em-dash character in a note
  file is refused.

A new issue-tied section in `docs/FRAME_LOG.md` uses `section = frame-log/entries`
and `order` above the current maximum there; the section text includes its own
heading. Two sections have an append region separate from their first entries:
`aaa-readiness/phase-b` continues after the hand-written N10 entry, and
`tier3-progress/track-9` is the end of Track 9.

## 10. Contributing Without a GPU

Every check in this section runs with no graphics adapter and no title package.
The static gates and the Python unit tests need only Python 3. The CTest and host
target commands need CMake and a compiler.

### Static gates and Python unit tests (no build)

These are the commands of the `gates` job in `.github/workflows/ci.yml`, and
they are plain Python, so they run the same way on Windows, Linux and macOS:

```sh
python tools/check_gates.py
python -m unittest tests/test_tools_gates.py
python -m unittest tests/test_doc_notes.py
python -m unittest tests/test_gates_asset_policy.py
python -m unittest tests/test_test_labels.py
python -m unittest tests/test_frame_diff.py
```

`tools/check_gates.py` prints one line per gate, G1 hygiene, G2 docs links, G3
script syntax, G4 status artifacts, the generated shared baseline header blocks,
the per-issue note regions generated from `docs/notes/issue-<n>.md`, and quoted
current-state figures (including the CMake-registered CTest target
count against the tracker baseline, a hand-edit failure on the header from
issue #670, and the other current-state baseline and target-profile wordings
outside the generated block from issue #709), G5 asset
policy, G6 CTest labels and G7 product-identity wording and switch reader
sites, and exits 0 only when all of them pass. It also accepts gate IDs as arguments to run a selection, for
example `python tools/check_gates.py G1 G2 G3 G4`. The unit tests cover the gate
scripts themselves, use only the standard library and mutate no tracked file.
On a Linux host where the interpreter is named `python3`, use `python3` in the
commands, as CI does.

### Asset policy (G5) and allowlisted assets

`G5 (asset policy)` checks every tracked file against three rules:

- **Size cap:** no tracked file may exceed 2,097,152 bytes (2 MiB).
- **Binary magic:** a file may not start with a known binary signature (PE/COFF,
  ELF, ZIP, gzip, PNG, JPEG, GIF, PDF, 7z, RAR, XZ, zstd, WebAssembly, DXBC or
  LLVM bitcode), and its first 8192 bytes may not contain a NUL byte.
- **Encoded runs:** no text line may carry a contiguous hex run of 128 or more
  characters or a base64-alphabet run of 200 or more characters. A finding
  names the file, the line, and the kind and length of the run; the matched
  text is never printed.

A legitimate test fixture or generated asset that the rules would reject goes
into `ASSET_ALLOWLIST` in `tools/check_gates.py`, as an exact
repository-relative path mapped to a short reason:

```python
ASSET_ALLOWLIST = {
    "tests/fixtures/synthetic_texture.png": "small synthetic PNG built by the tests",
}
```

Add the entry in the same pull request as the asset and state the reason in the
PR body. The allowlist covers fixtures this repository builds and generated
assets only: never game data, retail keys, executables, captures or shader
blobs. Remove the entry when the asset leaves the tree.

### The CTest label contract and label sets (G6)

Every managed CTest target in `CMakeLists.txt` carries contract labels from the
vocabulary `cpu`, `gpu`, `win32`, `linux-safe` and `vulkan`. G6 fails when a
managed target carries no valid label, when a target carries both lanes (`cpu`
and `gpu`) or both platforms (`win32` and `linux-safe`), or when the `win32`
target count drifts from the CTest baseline in
[`docs/TIER3_PROGRESS.md`](docs/TIER3_PROGRESS.md). `blackwall_add_test`
defaults a target to `win32;gpu`; it joins the `cpu` lane only after an audit
to the no-GPU, no-WARP, no-`dxil.dll` rule, and the default labels are then
replaced explicitly with `set_tests_properties`. The full contract, the meaning
of each label and the CI lanes are in [`docs/TESTING.md`](docs/TESTING.md).

Run each set from a configured Windows build tree (the Release configure and
build from [Building & Running Tests](README.md#building--running-tests), which
CI configures with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`). List a set before
running it instead of assuming a count:

```sh
ctest --test-dir build -N -L cpu
ctest --test-dir build -L cpu --output-on-failure
ctest --test-dir build -L gpu --output-on-failure
ctest --test-dir build -L vulkan --output-on-failure
ctest --test-dir build -L win32 --output-on-failure
```

`cpu` is the audited no-GPU set and must pass on a machine with no graphics
adapter. `gpu` is the complement: every Windows target outside the `cpu` lane,
which is what the `build-and-test` job runs after `ctest -L cpu`. `vulkan` is
the Vulkan-focused Windows targets and `win32` is the whole Windows suite.

Run the audit alone with `python tools/check_gates.py G6` or
`python tools/check_test_labels.py`. Gate G4 separately recomputes the
registered Windows CTest target count in `CMakeLists.txt` against the same
baseline (issue #653), with the accounting rule stated in
[`docs/TESTING.md`](docs/TESTING.md).

### Product-identity wording and switch reader sites (G7)

G7 fails when a user-facing string or a document labels Blackwall as an
emulator ([ADR 0003](docs/plan/adr/0003-native-runner-no-published-build.md)).
It reads the string literals of the tracked C++ sources (comments, identifiers
and quoted include paths are not read), the prose of the tracked markdown files
(inline code, link targets and path tokens are removed first) and the other
tracked text files. Files that state the rule themselves are listed in
`WORDING_ALLOWLIST` in `tools/check_gates.py`, each with a one-line reason;
add a path there only for that. Mechanism names (an instruction decoder, a VEH
handler, an API layer) and the historical `blackwall/runtime/emulator.h`
module path are not product labels. The same gate checks that every runner
switch row in [`docs/ENV_SWITCHES.md`](docs/ENV_SWITCHES.md) names reader-site
paths that exist in the tree, so a renamed file leaves no stale reader row.
It also checks the reverse direction (issue #859): every `BLACKWALL_*` switch
name read by a string literal in `src/` or `include/` must carry a row in the
runner switch table of [`docs/ENV_SWITCHES.md`](docs/ENV_SWITCHES.md), a row in
the settings catalog (`src/runtime/settings_catalog.cpp`) and a classification
in `WarmEnvSwitchClassifications` (`src/gpu/warm_manifest.cpp`), and a miss
names the switch, the file and line that reads it and the missing record. A
name that appears only in the test switch table of `docs/ENV_SWITCHES.md` is
excluded, and `REVERSE_SWITCH_ALLOWLIST` in `tools/check_gates.py` names the
test-only hooks read from `src/` with a one-line reason each; add a name there
only for a test-only hook that is not a runner switch. The unit tests are in
`tests/test_tools_gates.py`.

### Linux host targets

Eight test targets are defined only when CMake configures on a non-Windows host:
`test_xmem_mapping_host` (the mapping engine), `test_rdna2_cpu_host`,
`test_rdna2_cfg_host` and `test_rdna2_isa_coverage_host`, and the four portable
Vulkan targets `test_vulkan_quirks_host`, `test_vulkan_descriptor_heap_host`,
`test_udmabuf_host` and `test_vulkan_bridge_host`. All eight are excluded from
the default build and carry `linux-safe`; the four CPU tests also carry `cpu`
and the four Vulkan tests also carry `vulkan`. Build them by name before
selecting them:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBLACKWALL_WARNINGS_AS_ERRORS=ON
cmake --build build --target test_xmem_mapping_host test_rdna2_cpu_host test_rdna2_cfg_host test_rdna2_isa_coverage_host
ctest --test-dir build -L linux-safe -R '_host$' --output-on-failure
cmake --build build --target test_vulkan_quirks_host test_vulkan_descriptor_heap_host test_udmabuf_host test_vulkan_bridge_host
ctest --test-dir build -L vulkan -R '_host$' --output-on-failure --verbose
```

The `cpu-shader-linux`, `xmem-mapping-linux` and `vulkan-portable-linux` jobs in
`.github/workflows/ci.yml` run these build and test steps; `xmem-mapping-linux`
configures with `-DCMAKE_BUILD_TYPE=Release` alone. The `sanitizers-linux` job
(issue #775) builds the same host targets, plus
`test_placed_shadow_slab_allocator_host`, in a separate `build-sanitize` tree
with the address and undefined sanitizers; its configure flags and runtime
options are listed in [docs/TESTING.md](docs/TESTING.md). The portable Vulkan tests
pass with no display and no Vulkan device; `test_vulkan_bridge_host` records a
named `[blackwall-skip-part]` reason and skip summary in the log for its live
half when no device is present.
None of these targets exists on a Windows checkout, so on Windows they run only
in CI. The gates in [§9](#9-records-where-a-decision-a-number-and-a-finding-go)
run before every pull request whatever hardware you have.
