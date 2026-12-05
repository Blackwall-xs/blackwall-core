# Contributing to Blackwall (PR-Only Workflow)

This repository follows the **Blackwall-6** organization workflow defined in
`Blackwall-6/blackwall-plan-tasks` (`AGENTS.md` and `CONTRIBUTING.md`) so all
maintainers and AI agents can work in parallel without breaking `main` or
creating avoidable merge conflicts.

## 1. Core Rules

1. **Nobody pushes directly to `main`.** Every change enters `main` via a Pull
   Request reviewed by another maintainer (`@7lokii`, `@xydrogen-z`,
   `@MarcosJava24`).
2. **One focused change per PR.** Target ~400 changed lines of code per PR as a
   reference. Large subsystems (such as Tier 3 shader/GPU tracks) must land in
   small, independently testable stages — each stage its own branch and PR.
   Do not mix refactoring with behaviour changes.
3. **Never push to another contributor's branch.** Leave review feedback on
   their PR instead.
4. **Keep `main` fresh locally.** Before starting a new branch, run
   `git fetch origin` and branch from `origin/main`.
5. **Enable the local pre-push guard** (recommended once per clone, since
   GitHub free-plan private repositories do not support server-side branch
   protection):
   ```sh
   git config core.hooksPath .githooks
   ```

## 2. Branch Naming Convention

Follow the Blackwall-6 prefix table:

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

## 3. PR Classes & Required Evidence

Fill in every section of [`.github/pull_request_template.md`](.github/pull_request_template.md).
An empty template is sent back.

| Class | Scope | Merge Requirement |
| :--- | :--- | :--- |
| **A** | Docs, templates, specs, ADRs | Review by another maintainer + completed template |
| **B** | Code behind an off-by-default switch | Review + CI (`build-and-test`) + PoC metric + honest gaps |
| **C** | Behaviour on by default / behaviour change | Review + CI (`build-and-test`) + CTest pass (`--output-on-failure`) + before/after evidence |

## 4. Commits & AI Agents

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

## 5. Never Do

- **Never** commit proprietary Microsoft/Xbox binaries, retail keys, or
  commercial game data (assets, executables, decompiled code, strings, tables,
  addresses, or captures).
- **Never** put personal absolute paths (`C:\Users\...`, `E:\Workspace\...`,
  `/Users/...`, `/home/...`) in commits, docs, PRs, or issues.
- **Never** force-push to `main` or rewrite `main` history.
- **Never** mark tests or CI as passing without running CTest after your final
  edit.
