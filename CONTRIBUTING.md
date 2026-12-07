# Contributing to Blackwall

This repository follows the **Blackwall-xs** organization workflow so all
maintainers and contributors can work in parallel without breaking `main` or
creating avoidable merge conflicts.

## 0. Access and what this project is

- **Access is by invitation.** This repository is private and entered by
  invitation. The way in is the Blackwall Discord
  (<https://discord.gg/eeuYhcP3av>): join it, say what you want to work on, and
  a maintainer sends the invitation. There is no public issue tracker and no
  anonymous contribution path.
- **No build is published.** No release, no installer, no download and no CI
  artifact to install, because nothing runs end to end yet. What you run is
  what you build from your own checkout.
- **Blackwall is a title runner, not an emulator.** It maps a title's own x64
  code and replaces console libraries; it emulates no console CPU and no
  console hardware. Write about it that way in code, docs, issues and pull
  requests.
- **The base is licensed by permission, not by a licence file.** See
  [`docs/PROVENANCE.md`](docs/PROVENANCE.md) before you reason about where a
  file came from.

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
   optional extra: GitHub private repositories on the free plan do not offer
   server-side branch protection, so `.githooks/pre-push` is what actually stops
   a direct push to `main` here. Enable it once per clone:
   ```sh
   git config core.hooksPath .githooks
   ```
   Check it took effect with `git config --get core.hooksPath`, which must print
   `.githooks`. If it is not set and you push to `main`, nothing on the server
   will stop you — and the change will have to be reverted.

## 2. Repositories & Claiming Work

There are three repositories, and each name is written in full wherever it is
referenced:

| Repository | Purpose |
| :--- | :--- |
| `Blackwall-xs/blackwall-core` | This repository: the runner core, HLE shims, tests and CI. |
| `Blackwall-xs/blackwall-plan-tasks` | Planning, ADRs, reverse-engineering studies and task breakdowns. |
| `Blackwall-xs/blackwall-site` | The public project site. |

`Blackwall-xs/blackwall-core` is **private and entered by invitation**: you are
reading it because a maintainer invited you, so there is no public issue tracker
and no anonymous contribution path. Anything that is not a code change in this
repository — a study, an ADR, a planning decision — belongs in
`Blackwall-xs/blackwall-plan-tasks`.

Work is claimed, never assigned silently: pick an issue in this repository that
is labelled `ready` and unassigned, assign yourself and move the label to
`in-progress` with the command in [§1.1](#1-core-rules) before you write code.
If you want to work on something that is not filed yet, open an issue first and
wait for a maintainer to label it `ready`. Merging follows the single rule in
[§1.2](#1-core-rules): another maintainer's review first, no direct pushes to
`main`.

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
a file that gains a header never loses it in a later edit. The existing tree does
not carry these headers yet (none of the files under `src/`, `include/` or
`tests/` does today), and it is being brought into line gradually — **do not
retrofit headers across the tree in this pull request or in any other ordinary
change**. Adding a header is a mechanical change and belongs in a dedicated
commit that touches nothing else.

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

**The one permission we hold is not a general one.** The authorisation for
the ScarlettX base covers that base and its derivative work here, and
nothing else. It does not cover the Rust translator earlier notes call
`mandy-main`, another compatibility layer, or any other project: those are
read under this rule only. The full statement is in
[`docs/PROVENANCE.md`](docs/PROVENANCE.md).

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
| **C** | Behaviour on by default / behaviour change | Review + CI (`build-and-test`) + CTest pass (`--output-on-failure`) + before/after evidence |

## 7. Commits & AI Agents

- Commit under your own GitHub identity (noreply email recommended).
- Write commit messages in English: concise summary on line 1, rationale in the
  body.
- AI-authored commits carry a `Co-Authored-By:` trailer.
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
