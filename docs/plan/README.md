# The planning record

What the planning repository `Blackwall-xs/blackwall-plan-tasks` held, now
inside the core repository. That repository was folded into this tree under
issue [#357](https://github.com/Blackwall-xs/blackwall-core/issues/357) and is
archived upstream. Its closed issues move here, its git history stays where it
is, and nothing in this folder is a work queue any more: work is claimed from
this repository's issues like every other change.

The material is kept as the delivery record. It is not rewritten to match the
tree as it stands today, so a figure in a dated entry is the figure of its date,
not the current one.

| Path | What it is |
|---|---|
| [PLAN.md](PLAN.md) | The master plan: goal, non-goals, method, stages, gates, task index |
| [GLOSSARY.md](GLOSSARY.md) | Every term the plan uses, one line each |
| [STATUS.md](STATUS.md) | The measured state as it stood on 2026-12-07, dated entries newest first |
| [language-choice-rust-vs-cpp.md](language-choice-rust-vs-cpp.md) | The original language decision, with its evidence. Superseded by ADR 0001 |
| [xmem-identity-conditions.md](xmem-identity-conditions.md) | The three conditions XMem identity depends on, and the system-memory limit of the existing-heap rung (N4) |
| [tools.md](tools.md) | The tooling a contributor installs for reverse-engineering work: Ghidra, the MCP servers, the local skills |
| [adr/](adr/README.md) | Architecture decision records 0001 to 0004 |
| [re/](re/README.md) | The reverse-engineering findings, each with an A/B/C evidence level |
| [tasks/](tasks/README.md) | The closed task files, one per task, and the board states they ran on |

## Where each document came from

Every file below kept its name. Only the path changed, from
`Blackwall-xs/blackwall-plan-tasks` to this folder.

| In the planning repository | Here |
|---|---|
| `PLAN.md`, `GLOSSARY.md` | [PLAN.md](PLAN.md), [GLOSSARY.md](GLOSSARY.md) |
| `docs/STATUS.md`, `docs/language-choice-rust-vs-cpp.md`, `docs/xmem-identity-conditions.md`, `docs/tools.md` | same names, this folder |
| `docs/adr/0001`-`0004` and `docs/adr/README.md` | [adr/](adr/) |
| `docs/re/` findings and index | [re/](re/), without the three reference readings (below) |
| `docs/tasks/` (`bench/`, `core/`, `pocs/`, `studies/`, `README.md`, `template.md`) | [tasks/](tasks/) |

## What was not carried over, and why

- **`tools/task.ps1` and `tools/check-gates.ps1`**, the claim script and the
  PowerShell gate script. Superseded here: claiming is the `gh issue` flow in
  [`CONTRIBUTING.md`](../../CONTRIBUTING.md) section 1, and the gates are
  [`tools/check_gates.py`](../../tools/check_gates.py), which runs `G1` to `G4`.
  [PLAN.md](PLAN.md) section 5 keeps the definition of each gate.
- **The reference readings of third-party public code**: two findings and the
  repository catalogue they index. The rule in
  [`CONTRIBUTING.md`](../../CONTRIBUTING.md) section 4 is that reference
  material is named in notes kept outside this tree, so they stay in the
  archived repository and in its history. What they taught is already in our
  own documents and code, in our own words.
- **`exp/`**, the closed experiments of stage 2. Dead scratch: three
  proof-of-concept trees, with checked-in build output (`.exe`, `.pdb`) that
  gate `G1` refuses, and a shader translator whose descendants are
  `src/shader/` and the `test_shader_*` targets here. It was never merged and is
  not part of the delivery record.
- **`AGENTS.md` and `CONTRIBUTING.md`**, the planning repository's own rule
  files. Their rules that this repository lacked were ported into
  [`CONTRIBUTING.md`](../../CONTRIBUTING.md) instead of being kept as a second
  copy; see its "Labels, the board", "If you are stuck", "After the merge" and
  "Records" sections.
- **Its CI workflow and pull request template**, which duplicated this
  repository's own, and its `README.md`, which this page replaces.

## Rules that apply to this folder

- The files are history. A wrong number in a dated entry is corrected in a new
  entry or in the tracker that owns the figure, never by rewriting the entry.
- A new decision is a new ADR under [adr/](adr/README.md). A new measured
  result goes into [`docs/TIER3_PROGRESS.md`](../TIER3_PROGRESS.md), not here.
- A new finding goes into [re/](re/README.md) with an evidence level. A finding
  without a level is a rumour.
- A closed task records its outcome in the issue and, where the file exists, in
  the file under [tasks/](tasks/README.md). Nothing under `tasks/` is reopened.
- The statements these documents repeat about the project are decided in
  [ADR 0003](adr/0003-native-runner-no-published-build.md): Blackwall is a
  title runner and not an emulator, no build is published, and access is by
  invitation.
