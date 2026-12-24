# PLAN - Blackwall

The living spec. Every stage, gate and task of the project is either here or
linked from here. If a decision changes a goal, a gate or the order, this
file changes in the same PR.

## 1. Goal

An experimental title runner for Xbox Series X|S (GDK) games on Windows x64,
built clean-room by the Blackwall-xs team. The runner maps a title's own x64
code onto the host CPU, replaces the console libraries Windows does not
have, and translates the title's graphics calls (D3D12.X to PC D3D12) and
shaders (RDNA2 to DXIL) without emulating console hardware.

## 2. Non-goals

- No emulation of console CPU or hardware. Blackwall is a title runner, not an
  emulator (ADR 0003).
- No support for obtaining games: the runner takes unpacked titles the user
  already owns.
- No game data in any repository of this org.
- No published build until a title runs end to end: no release, no installer,
  no download (ADR 0003).
- No anonymous access: both code repositories are private and entered by
  invitation (ADR 0003).

### Position, distribution and access

These statements bind every document of the org. They are recorded as ADR
0003 and this table is the summary.

| Question | Answer |
|---|---|
| Is Blackwall an emulator? | No. It is a native x64 title runner: it maps the title's own x64 code and replaces console libraries. No console CPU and no console hardware is emulated. |
| Is there a build to download? | No. No release, no installer, no download; nothing runs end to end yet. |
| How does someone get in? | By invitation, arranged through the Blackwall Discord (<https://discord.gg/eeuYhcP3av>). Both code repositories are private. |
| What is the core based on? | Blackwall's own C++ core, GPL-3.0-or-later, written for this repository. |

## 3. Method

The method is measured, spec-driven, one change per PR, task files with
closed scope, issues as live state, PR classes A/B/C. Details in the core
repository: [`AGENT.md`](../../AGENT.md),
[`CONTRIBUTING.md`](../../CONTRIBUTING.md) and
[`tasks/README.md`](tasks/README.md).

## 4. Stages

| Stage | What it is | Gate to leave it |
|---|---|---|
| 0 - Foundation | This repo, the task system, CI, the language decision | CI green on a trivial PR |
| 1 - Studies | Reverse engineering and reading: XCL behaviour, D3D12.X surface, RDNA2 shader containers | Each study card closed with an evidence level |
| 2 - Proofs of concept | Small pieces behind switches, each with its own metric | PoC proves its claim or is parked in `exp/` |
| 3 - Core | The runner itself, in its own repo, only after stage 2 evidence | First title boots to a frame |
| 4 - Fidelity and reach | More titles, performance, caches, warm-up | Measured per title and playable per the criteria in section 4.1 |

### 4.1 Playability acceptance criteria (Stage 4)

A run is **playable** when its run evidence record satisfies every criterion
below, judged at one of the two generic performance budget tiers (`30fps` or
`60fps`):

| Criterion | What must hold |
|---|---|
| `boot` | The run wrote a boot report under the `blackwall.boot-report/1` schema with an exit class |
| `first_frame` | At least one frame was presented |
| `sustained_frame_rate` | The presented frame rate held the selected tier's floor over a window of at least 60 s |
| `frame_pacing` | The pacing sample's p95 and p99 frame periods stayed inside the selected tier's ceilings and its hitch count stayed inside the 1 percent hitch budget |
| `no_fatal_fault` | Clean exit class, no device loss, no fault recorded |
| `input_present` | Input evidence is present |
| `audio_present` | Audio evidence is present |
| `save_present` | Save evidence is present and both the read-back and restart round-trip checks passed |
| `memory_headroom` | Measured peak commit stayed inside the run's memory budget, the VRAM band `budget_status` is not `fail`, a growth report at or above 3 samples does not flag growth, and a run longer than 300 s carries `memory.growth` |
| `evidence_completeness` | Every required evidence field is present and valid |

The tier thresholds are defined by issue #567 (the Stage 4 budget tiers of
[BENCHMARKS.md](../BENCHMARKS.md) section 6.3.1, merged on `main` as PR #596); the
verifier reads the tier by id and the sustained criterion uses the tier's nominal
rate without restating the thresholds; the frame-pacing criterion reads the
tier's p95 and p99 frame-time ceilings and its own documented hitch budget from
[TITLE_BRINGUP.md](../TITLE_BRINGUP.md) section 9. The boot report schema is the
`blackwall.boot-report/1` contract of
[LAUNCHER_REQUIREMENTS.md](../LAUNCHER_REQUIREMENTS.md) section 4 (issue #569)
and is written by `blackwall boot --report <path>`. The tier ids `30fps` and `60fps` and the
boot report member names this stage reads are this stage's contract. The full
statement and the `blackwall_playability_verify` tool that checks a record
against the criteria are in [TITLE_BRINGUP.md](../TITLE_BRINGUP.md) sections 9
and 10.

## 5. Gates

Run all gates locally with `python tools/check_gates.py` from the repository root; CI runs the same script via [`.github/workflows/ci.yml`](../../.github/workflows/ci.yml). The plan repository had its own script, `tools/check-gates.ps1`, and it was not carried over. The table below is that script's definition of `G1` to `G3`, kept as the record of what each gate means; the core repository implements them, and `G4`, from Python.

| ID | Name | What it checks |
|---|---|---|
| `G1` | `hygiene` | No personal paths or forbidden binary/game-asset extensions in tracked files |
| `G2` | `docs-and-tasks` | Valid task front matter under `docs/plan/tasks/` (keys, values, `id` and `track`, and any issue number a title carries against the `issue:` field) and resolving relative markdown links. The core script keeps the link half; the front matter of these closed records is frozen, not checked |
| `G3` | `scripts` | PowerShell AST syntax check on `tools/*.ps1` (the core script parses `tools/*.py` instead) |

## 6. Repos

| Repo | What lives there | Visibility |
|---|---|---|
| `Blackwall-xs/blackwall-plan-tasks` | plan, tasks, specs, ADRs, tooling. **Archived:** folded into the core repo under issue `#357`, and this folder is the record it left | public, archived read-only |
| `Blackwall-xs/blackwall-core` | the runner code, C++ by default, Blackwall's own core; now also the plan, the ADRs, the studies and the issues | public |
| `Blackwall-xs/Blackwall-xs.github.io` (site repo) | the public site and its status snapshot | public |

## 7. Team

| Who | Role |
|---|---|
| 7lokii | maintainer, owner |
| @xydrogen-z | maintainer, CI and documentation |
| MarcosJava24 | maintainer |

A maintainer merges their own pull request only after another maintainer has
reviewed it; nobody pushes to `main` directly.

## 8. Task index

Tasks are added by PR: a task file under `docs/plan/tasks/<track>/` plus its row
here plus its issue. The issue holds the live state; this table holds the
scope links only.

| ID | Task | Track | Status | Task file |
|---|---|---|---|---|
| E1 | Imports of the title executable #10 | study | done | docs/plan/tasks/studies/E01-imports-game-exe.md |
| E2 | Device D3D12.X console vtable #11 | study | done | docs/plan/tasks/studies/E02-d3d12-device-vtable.md |
| E3 | Command queues and PresentX #12 | study | done | docs/plan/tasks/studies/E03-queues-presentx.md |
| E4 | Descriptors and resource heaps #13 | study | done | docs/plan/tasks/studies/E04-descriptors-heaps.md |
| E5 | XMem and console physical memory #14 | study | done | docs/plan/tasks/studies/E05-xmem-memoria-fisica.md |
| E6 | RDNA2 to DXIL shader translator #15 | study | done | docs/plan/tasks/studies/E06-shaders-rdna2-dxil.md |
| E7 | Third-party reference analysis of a working compatibility build #41 | study | done | not carried over: see [README.md](README.md) |
| V1 | RDNA2 to DXIL shader translator proof of concept #26 | poc | done | docs/plan/tasks/pocs/V01-shader-translator-poc.md |
| V2 | XMem game-to-host address mapping proof of concept #27 | poc | done | docs/plan/tasks/pocs/V02-xmem-address-mapping-poc.md |
| V3 | Descriptor translation proof of concept #28 | poc | done | docs/plan/tasks/pocs/V03-descriptor-translation-poc.md |
| V4 | Command queue and PresentX instrumentation proof of concept #29 | poc | done | docs/plan/tasks/pocs/V04-command-queue-instrumentation-poc.md |
| N1 | Core runner setup (C++20/CMake, GPL-3.0-or-later) #30 | core | done | docs/plan/tasks/core/N01-core-runner-setup.md |
| N2 | PE loader and import routing #31 | core | done | docs/plan/tasks/core/N02-pe-loader-import-routing.md |
| N3 | D3D12.X to PC D3D12 translation layer #32 | core | done | docs/plan/tasks/core/N03-d3d12x-translation-layer.md |
| N4 | XMem memory mapping integration #33 | core | done | docs/plan/tasks/core/N04-xmem-memory-mapping.md |
| N5 | XMem per-range memory policy #51 | core | done | docs/plan/tasks/core/N05-xmem-range-policy.md |
| N6 | Pipeline readiness gate before input #54 | core | done | docs/plan/tasks/core/N06-pipeline-readiness-gate.md |
| N7 | Shader-heap ceiling as a named failure #55 | core | done | docs/plan/tasks/core/N07-shader-heap-ceiling.md |
| N8 | Loader in-process mapping crash 0xC0000409 after successful map #86 | core | done | docs/plan/tasks/core/N08-loader-ucrt-crash.md |
| N9 | PE loader static TLS redirection, thread lifecycle dispatch and crash symbolizer #87 | core | done | docs/plan/tasks/core/N09-pe-loader-static-tls.md |
| N10 | Remaining _f64 rounding/roots/classify, exact narrow raw-buffer RMW and default DXIL opt #88 | core | done | docs/plan/tasks/core/N10-f64-roots-classify.md |
| M1 | Benchmark harness (frame time, page-op cost, bytes copied per frame) #34 | bench | done | docs/plan/tasks/bench/M01-benchmark-harness.md |
| M2 | Extended benchmark harness (rendered vs presented fps, RAM and commit, resolution ladder) #42 | bench | done | docs/plan/tasks/bench/M02-extended-benchmark-harness.md |
| M3 | Stage 4 performance measurement framework #90 | bench | done | docs/plan/tasks/bench/M03-stage4-performance-measurement.md |
| N11 | GTA VI title bring-up and testing (#274, #275, #354, #421) | core | open | docs/plan/tasks/core/N11-gta-vi-title-testing.md |

Task ID prefixes: `E` study, `V` proof of concept, `N` core, `M` bench.
Numbers pad to two digits in file names (`E01-...`), not in prose (`E1`).

### 8.1 Core phase index (`blackwall-core`)

`Blackwall-xs/blackwall-core` owns its Phase B to E task list: the phase
checklist in its
[`docs/AAA_READINESS.md`](https://github.com/Blackwall-xs/blackwall-core/blob/main/docs/AAA_READINESS.md)
defines the stages and their completion percentages, and the
[`#13`](https://github.com/Blackwall-xs/blackwall-core/issues/13) to
[`#26`](https://github.com/Blackwall-xs/blackwall-core/issues/26) issues hold
those tasks. This repo does not own that list and does not restate it. It
indexes it, so that the plan of record names every active task and a reader
of this repo can find it.

The cross-repo rule:

- **Scope** of a core phase task is `docs/AAA_READINESS.md` plus its issue in
  the core repo, and its work lands by PR in the core repo under that repo's
  own gates. No task file is added under `docs/plan/tasks/` here while the task
  list stays there.
- **Live state** (assignee, `ready` and `in-progress` labels, claimed branch,
  progress notes) stays on the core issue, never in this file. The table
  below indexes scope only and carries no status for that reason.
- **A core phase task that reaches a gate is imported the normal way:** a task
  file under `docs/plan/tasks/<track>/`, a row in section 8 and its own issue in
  this repo, from which point the prefixes above apply to it and the core
  issue points at the new one. Until that happens this table is an index, not
  a scope.
- **A decision** that binds a core phase task goes into `docs/plan/adr/` here, as
  any other decision does.

The IDs below are this repo's, and the core stage names are kept where they
cannot be misread. `B3` to `B6`, `C1` to `C3` and `D1` to `D4` have no
counterpart in section 8. The three Phase E stages are written `CORE-E1` to
`CORE-E3`, because the plan's own `E1`, `E2` and `E3` already mean imports,
the device vtable, and queues and PresentX. The core issue titles carry the
same three prefixed IDs, so the two vocabularies cannot be confused.

| ID | Task | Phase | Core stage | Core issue |
|---|---|---|---|---|
| B3 | Full RDNA2 CFG structuring: nested loops, early breaks and continues, divergent exec-mask branches | B - shader lifter parity | `B3` | [#13](https://github.com/Blackwall-xs/blackwall-core/issues/13) |
| B4 | Wave64-on-Wave32 emulation, `v_permlane16_b32` and `v_permlanex16_b32`, DPP lane modifiers | B - shader lifter parity | `B4` | [#14](https://github.com/Blackwall-xs/blackwall-core/issues/14) |
| B5 | 64-bit integer vector arithmetic and predicates, and the remaining RDNA2 opcode tail | B - shader lifter parity | `B5` | [#15](https://github.com/Blackwall-xs/blackwall-core/issues/15) |
| B6 | Full DXIL optimizer and mesh PSV0 parity | B - shader lifter parity | `B6` | [#16](https://github.com/Blackwall-xs/blackwall-core/issues/16) |
| C1 | Wire the console descriptor and sampler decoders into the D3D12.X shim's descriptor heaps and views | C - descriptor heaps and bindless | `C1` | [#17](https://github.com/Blackwall-xs/blackwall-core/issues/17) |
| C2 | Live bindless descriptor tables and root signature remapping before draws and dispatches | C - descriptor heaps and bindless | `C2` | [#18](https://github.com/Blackwall-xs/blackwall-core/issues/18) |
| C3 | PSO and shader disk cache with warm-up | C - descriptor heaps and bindless | `C3` | [#19](https://github.com/Blackwall-xs/blackwall-core/issues/19) |
| D1 | Per-draw ShadowBuffers and WriteWatch sync, dirty-range upload, post-signal GPU readback | D - coherence and GPU safety | `D1` | [#20](https://github.com/Blackwall-xs/blackwall-core/issues/20) |
| D2 | Placed and tiled texture coherence with console-to-PC detiling and readback | D - coherence and GPU safety | `D2` | [#21](https://github.com/Blackwall-xs/blackwall-core/issues/21) |
| D3 | GPU compute-shader indirect argument clamping | D - coherence and GPU safety | `D3` | [#22](https://github.com/Blackwall-xs/blackwall-core/issues/22) |
| D4 | GPU-side DXR geometry sanitisation with a live BLAS and TLAS test | D - coherence and GPU safety | `D4` | [#23](https://github.com/Blackwall-xs/blackwall-core/issues/23) |
| CORE-E1 | Live Vulkan SPIR-V PSO and Win32 swapchain test | E - Vulkan and title bring-up | `E1` | [#24](https://github.com/Blackwall-xs/blackwall-core/issues/24) |
| CORE-E2 | Bink 2.2 bitstream decoding and XAudio2 effect chains | E - Vulkan and title bring-up | `E2` | [#25](https://github.com/Blackwall-xs/blackwall-core/issues/25) |
| CORE-E3 | Gen9 title bring-up and TDR hardening | E - Vulkan and title bring-up | `E3` | [#26](https://github.com/Blackwall-xs/blackwall-core/issues/26) |

The current completion percentage of each phase is a measurement and lives in
`docs/AAA_READINESS.md` in the core repo, which changes without a PR here.

### 8.2 Launcher Planning (Lilith)

The cross-platform Dear ImGui launcher plan is recorded in
[`docs/LILITH_PLAN.md`](../LILITH_PLAN.md) and accepted in
[ADR 0006](adr/0006-lilith-imgui-launcher-and-releases.md) (Refs #1045, living
under `apps/lilith/` in `Blackwall-xs/blackwall-core` and shipping as the
release of `blackwall-core`, superseding ADR 0003's distribution restriction).
