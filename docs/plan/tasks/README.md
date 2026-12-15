# Tasks

Historical task records, carried over from `Blackwall-xs/blackwall-plan-tasks`
when that repository was folded into the core repo (issue `#357`). Every task
the plan owned has one file here, with a closed scope: what to build, what is
out of scope, the acceptance criteria and what happened. All of them are
closed; this folder is the delivery record, not a work queue. Live work is
claimed from the core repository's issues.

`tools/task.ps1` and `tools/check-gates.ps1`, the plan repository's task
script and gate script, were not carried over: they are superseded by the core
repository's `gh issue` claim flow (`CONTRIBUTING.md` section 1) and by
`tools/check_gates.py`. Where a file below still names one of them, read it as
the tool the task was delivered under at the time.

## Two halves

| | Where | Changes by |
|---|---|---|
| **Scope** (this folder) | `docs/plan/tasks/<track>/<ID>-<slug>.md` | a PR (class A) |
| **Live state** | the GitHub issue `<ID> - <name>`: assignee, labels `ready`/`blocked`/`in-progress`/`needs-maintainer`, claimed branch and files, progress | `gh`, never a PR (the retired `task.ps1` did this) |

## Folders and names

| Folder | Track | Prefix |
|---|---|---|
| [`bench/`](bench/) | bench and measurement | `M` |
| [`studies/`](studies/) | studies and reverse engineering | `E` |
| [`pocs/`](pocs/) | proofs of concept behind a switch | `V` |
| [`core/`](core/) | core runner work, in `blackwall-core` | `N` |

File names pad the number to two digits so they sort (`E01-...`, `E17-...`);
everywhere else the ID is written without padding (`E1`). A sub-task adds a
letter (`V03a-...` for `V3a`).

## Tasks owned by the core repo

`Blackwall-xs/blackwall-core` owns its own Phase B to E task list: the phase
checklist in its `docs/AAA_READINESS.md` and the issues `#13` to `#26` there.
Those tasks have no file here, were never claimed through the plan's task
script, and take their scope, live state and
pull requests in the core repo under that repo's gates.

[`PLAN.md`](../PLAN.md) section 8.1 is the only index of them in this repo.
Their IDs avoid the prefixes above: `B3` to `B6`, `C1` to `C3` and `D1` to
`D4` keep their core stage names, and the three Phase E stages are written
`CORE-E1` to `CORE-E3` so they cannot be read as the plan's own `E1`, `E2`
and `E3`.

A core phase task that reaches a gate is imported the normal way: a task file
here, its row in `PLAN.md` section 8 and its own issue in this repo. From then
on the prefixes above apply to it and the core issue points at the new one.

## Front matter

| Field | Meaning |
|---|---|
| `id`, `title` | the task's ID and name, as in the issue title. A title may end in its issue number (`... console vtable #11`); see [the title's issue number](#the-titles-issue-number) below |
| `kind` | only `parent`, for a task split into sub-tasks; it is never claimed itself |
| `track`, `stage` | as in [`PLAN.md`](../PLAN.md) sections 4 and 8 |
| `status` | `open`, `done` or `dropped`. **Only the closing PR changes it.** `ready` and `blocked` are live state and live on the issue |
| `issue` | the GitHub issue number. `0` is the template's "not declared yet" placeholder and skips the title-number check below |
| `blocked_by` | task IDs that must be `done` first |
| `requires_gates` | gates that must be green first (none defined yet) |
| `feeds_gates` | gates this task produces evidence for |
| `repo` | where the work happened: `blackwall-plan-tasks` (the planning repository, now archived), `blackwall-core` or `blackwall-site`. Older task files may say `blackwall-private` or `blackwall`; those are the pre-rename names of the plan repo and the core repo. The value is the record of where the task ran; it is not rewritten |
| `files` | the files the task writes |
| `profile` | who can do it: RE, Rust, GPU, measurement, infra, CI |
| `adrs` | the ADRs that bind the task |

### The title's issue number

A title may carry its issue number as a trailing `#<number>`
(`Device D3D12.X console vtable #11`), or carry none at all
(`PE loader and import routing`); both shapes are in use and both are fine.
When it carries one it has to equal `issue:`, because a reader follows that
number to the wrong issue otherwise, and `G2` of the plan repository's
`check-gates.ps1` failed when the two disagreed. Quoting the title changes
nothing about the check. Only a trailing number counts: a `#` anywhere else in
a title is prose (`C#`). The front-matter check was retired with that script;
these records are history and are no longer validated.

## Life of a task

1. **Defined:** a PR adds the file (from [`template.md`](template.md)) and
   its row in [`PLAN.md`](../PLAN.md) section 8; a maintainer creates the
   issue titled `<ID> - <name>` with the `task` label and the native
   blocking edges.
2. **Ready:** every `blocked_by` task is `done`; the issue gets `ready`.
3. **Claimed:** someone claimed it, which assigned them, added `in-progress`,
   removed `ready` and posted the claim block on the issue. One task, one
   owner. The claim script is retired; the current equivalent is `gh issue
   edit` in `CONTRIBUTING.md` section 1.
4. **Delivered:** the PR that meets the acceptance criteria sets
   `status: done` and fills the "Outcome" section.
5. **Closed:** after the merge, the merger closes the issue with the PR
   link, the numbers and the next step, removes the flow labels and moves the
   board item to `Done`.

## Board states

The [board](https://github.com/orgs/Blackwall-xs/projects/1) has five states,
and the issue label decides which one. This table is the only copy of the
mapping; the other docs link here.

| Board state | When it holds | Issue label |
|---|---|---|
| `Ready` | free to claim: no assignee, no open blocker | `ready` |
| `In Progress` | someone is assigned and working | `in-progress` |
| `Blocked` | waits on a dependency or an unanswered question | `blocked` |
| `Needs maintainer` | a maintainer decision is required first | `needs-maintainer` |
| `Done` | closed with the merging PR linked | none, the issue is closed |

The issue is the live state, so the board follows the label. The retired task
script wrote both: its `claim` and `release` moved the item, and its
`sync-board` reconciled the whole project, adding any issue that was off it and
setting each item's `Status` from the issue state and labels. When an open
issue holds more than one
flow label, the strongest wins in the order `needs-maintainer`, `blocked`,
`in-progress`, `ready`. A closed issue is `Done` whatever its labels said, so
the flow labels (`ready`, `in-progress`, `blocked`, `needs-maintainer`,
`needs-info`) come off when it closes. The project is org-level and holds items
from the plan repository and from `Blackwall-xs/blackwall-core`; the Repository
column says which.

## Changing a task's scope

A scope change is a PR to the task file, reviewed like code. If it changes
a dependency between tasks or a decision, it also changes
[`PLAN.md`](../PLAN.md) or an ADR in the same PR. Splitting a task adds
files and sub-issues, one issue per sub-task so that each has its own lock;
the parent file gets `kind: parent` and lists its children.
