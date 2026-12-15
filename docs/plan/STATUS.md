# STATUS

> **Historical, frozen 2026-12-07.** This is the planning repository's measured
> state as it stood on that date, kept as the delivery record. It is not the
> current state of this tree and it is not updated. The figures of record are
> [`docs/TIER3_PROGRESS.md`](../TIER3_PROGRESS.md),
> [`docs/AAA_READINESS.md`](../AAA_READINESS.md) and the generated
> [`docs/status.html`](../status.html). See [README.md](README.md).

The measured state. A number that changed this state went here in the same PR
that produced it. Dated entries, newest first.

## 2026-12-07 - core reaches 100.0%, and the M2 60 s baseline measured

- **Core baseline.** `blackwall-core` `origin/main` at `6b84546` (the merge of
  PR #74, `CORE-E3` `#26`) built from a detached worktree of that commit:
  Release MSVC 19.44 x64 with Ninja and
  `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`, 219/219 targets, 0 warnings, CTest
  55/55 in 13.70 s. The core's own `docs/AAA_READINESS.md` at that commit
  reports **100.0%** overall, with Phases A to E each at 100% and a 55/55 test
  baseline. Every core phase issue `#14` to `#26` (`B4` to `B6`, `C1` to `C3`,
  `D1` to `D4`, `CORE-E1` to `CORE-E3`) is closed, and so is PR #71 (the PE
  mapper bounds fix aimed at `#38`). `#38` itself stays open as an unverified
  warning, exactly as the 2026-12-06 entry left it: the `0xC0000409` fail-fast
  did not reproduce and nothing on this host can catch it where it fires.
- **M2 harness merged.** `blackwall-core` PR #62 (`b691b6b`) adds rendered and
  presented fps with 1% low for each, peak RSS and peak commit per run and per
  rung, a resolution ladder, cold and warm runs as separate results, and the
  three ADR 0004 arms the M1 harness declared unrun. Reporting schema stays
  `blackwall.bench.title/1` and `docs/BENCHMARKS.md` documents every new field.
- **Ladder, 60 s per rung, warm, idle host** (one discrete AMD Radeon RX 6750
  XT plus WARP; 16 logical CPUs, 32 GiB RAM; one benchmark process at a time,
  no build running). RX 6750 XT, internal -> 1920x1080 output: 1280x720
  **469.7 rendered / 469.5 presented fps**, 1% low 363.3 / 363.0, mean 2.129 ms,
  p99 2.752 ms, rung-observed peak RSS 60.1 MiB, rung-observed peak commit
  56.0 MiB; 1920x1080 **306.7 / 306.6 fps**, 1% low 229.9 / 229.8, mean
  3.260 ms, p99 4.350 ms, RSS 63.8 MiB, commit 67.3 MiB; 2560x1440 **214.0 /
  213.9 fps**, 1% low 157.4 / 157.4, mean 4.673 ms, p99 6.353 ms, RSS 70.4 MiB,
  commit 84.1 MiB (all three pairs are `observed_peak_rss_bytes` /
  `observed_peak_commit_bytes`, the maxima sampled while the rung was timed, not
  the process lifetime peaks). WARP on the same rungs: 205.7 / 148.9 / 107.6
  rendered fps. Every rung's readback checksum is
  non-zero and `verified_frames` equals `rendered_frames`, so each frame was
  executed on its adapter and then checked. The synthetic workload copies 0
  bytes per frame on all six rungs.
- **Cold against warm** (same workload, translation cache cleared before the
  recorded frames): RX 6750 XT rendered fps 471.9 / 308.0 / 214.5 against warm
  469.7 / 306.7 / 214.0, with 1 cache miss against 0 per rung. A comparison
  between two builds should use the warm run; `docs/BENCHMARKS.md` section 1.4
  says so.
- **The two counters are proved separate** by `--frames 400 --present-divisor
  4`: 507.5 rendered against 127.9 presented fps at 1280x720 (1% low 432.3 /
  114.2), with 400 rendered frames, 100 presents, 300 dropped and 99
  coalesced. The 60 s runs alone would not show it, because there presented fps
  follows rendered fps to within 0.2 fps.
- **ADR 0004 arms, 60 s per side**, same host, each side its own D3D12 path and
  both sides hashing the same bytes (C2 read back): `r1-rung2-vs-rung3` **45.7
  against 12.0 rendered fps**, 0 against 128.0 MiB copied per frame, 32 against
  23,560,261 page faults; `r2-rung3-faults` **51.0 against 11.6 fps**, 0 against
  128.0 MiB copied, 29 against 22,741,064 faults and no readback stall;
  `r3-rowmajor-sample` **69.4 against 11.8 fps**, 14.410 against 84.444 ms mean,
  0 against 128.0 MiB copied, 38 against 23,265,370 faults. Each rung 3 side
  reports `watched_pages` 16384 with `watch_verified` true and `dirty_pages` 0,
  so `GetWriteWatch` never reports a GPU write and the fence between a GPU
  write and a CPU read stays required. R1, R2 and R3 in the ADR 0004 rung table
  move to evidence level A on this host; R4, R5 and R6 do not move, and
  residency and trim of an opened heap and the cost of a forwarded protection
  change are still unmeasured.
- **`--present-swapchain` failed on this host and its run is not evidence.**
  `Present` on the DXGI swap chain returned `-2005270523` (`0x887A0005`,
  `DXGI_ERROR_DEVICE_REMOVED`) within the run's first frames, so the harness
  recorded the reason, dropped the chain and kept its queue-submit presents;
  the readback then failed with the same `hr`, `verified_frames` is 0, and the
  adapter's fps rises to 1246.6 / 571.3 / 325.6 with WARP within 3 percent of
  the same figures, which is what a dead device looks like. No swap-chain fps
  is claimed from that run. The failure is a `blackwall-core` follow-up: every
  number recorded above is a queue-submit present.
- **Plan.** This PR closes M2 (`#42`), ticks its acceptance criteria, records
  the measurements above in its Outcome, adds the ADR 0004 evidence, and moves
  the `PLAN.md` row to `done`. `tools/task.ps1 sync-board` has not been run for
  the label change: it moves the board after the merge, as `AGENTS.md` section
  7 describes.

## 2026-12-06 - M1 baseline re-measured, C1/B3 landed, plan and board synced

- **Core baseline.** `blackwall-core` `origin/main` at `35eaaf5` (the merge of
  PR #59, `[B3]` `#13`), built from a detached worktree of that commit: Release
  MSVC 19.44 x64 with Ninja and `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`,
  188/188 targets built, 0 warnings, CTest 42/42 in 10.79 s.
- **Benchmark, re-measured clean on `35eaaf5`.** `blackwall_bench --frames 600`
  (`warmup=4`, `pages=32`, Release MSVC x64) run three times back to back on an
  idle Windows 11 host: 16 logical CPUs, 32 GiB RAM, no concurrent builds and
  no compiler or test process running, with the AMD Radeon RX 6750 XT as the
  discrete adapter and the Microsoft Basic Render Driver (WARP) as the software
  one. This is the synthetic allocator/page-store workload only: no title ran
  and no GPU frame was submitted, so nothing below is a frame time of a game.
  RX 6750 XT, runs 1 to 3: mean 1.289 / 1.097 / 1.616 ms, p95 1.687 / 1.452 /
  2.130 ms, p99 1.950 / 1.655 / 2.380 ms, 775.7 / 911.2 / 619.0 fps. WARP, runs
  1 to 3: mean 1.263 / 1.113 / 1.342 ms, p95 1.653 / 1.473 / 1.796 ms, p99
  1.811 / 1.656 / 2.140 ms, 791.9 / 898.6 / 745.0 fps. The clean range on this
  host is therefore 1.10-1.62 ms mean and 1.66-2.38 ms p99 on the discrete
  adapter, and 1.11-1.34 ms mean and 1.66-2.14 ms p99 on WARP. Each run
  recorded 2400 page_ops per adapter (600 frames x 4 ops: 219.6-423.4 ms total
  on the discrete adapter, 224.9-337.0 ms on WARP) and 0 bytes copied, because
  R2 resolves to `rung3-opened-heap`. The numbers this entry carried before
  (mean 4.131 ms, p95 4.586 ms, p99 16.655 ms and 242.1 fps on the discrete
  adapter, mean 5.660 ms, p99 58.537 ms and 176.7 fps on WARP, plus a second
  discrete run at mean 2.615 ms and p99 6.695 ms) were sampled on a loaded host
  while other builds ran alongside the bench, and they do not reproduce: three
  runs of the same binary at `35eaaf5` on an idle host stayed far below them.
  The three ADR 0004 arms `r1-rung2-vs-rung3`, `r2-rung3-faults` and
  `r3-rowmajor-sample` are still unimplemented placeholders in
  `src/bench/main.cpp`: the harness runs `Arm::FrameLoop` and nothing else, and
  the core's benchmark table records all three as not run.
- **Core work merged.** `blackwall-core#57` (`5011b06`) aligned the core's
  readiness, roadmap, tier 3 and handoff documents with ADR 0003.
  `blackwall-core#58` (`[C1]` `#17`, merged `e6f7c47`) wired the console
  descriptor and sampler decoders into the live heaps: 41/41 CTest, including
  `test_d3d12_console_descriptor` on WARP. `blackwall-core#59` (`[B3]` `#13`,
  merged `35eaaf5`) structures the RDNA2 control flow before lowering and fixes
  the `saveexec` pre-instruction `EXEC` mask: 42/42 CTest, with 7 modules in
  `test_rdna2_cfg` validated by `dxil.dll`.
- **Plan.** PR #77 guards the `exp/` D3D12 host sources with `_WIN32` and put
  the Linux CI job back to green. PR #78 (`#48`) added
  `tools/task.ps1 sync-board` and the board writes in `claim` and `release`.
  PR #76 (`#47`) indexed the 14 `blackwall-core` phase tasks in `PLAN.md`
  section 8.1, renamed the three Phase E stages to `CORE-E1` to `CORE-E3` so
  they cannot be read as this repo's `E1` to `E3`, and removed the internal
  `mandy-main` file names from the core issue titles `#13` to `#26`. PR #75
  unblocked `M2` (`#42`) as a standalone bench task. PRs #79, #80 and #81
  closed the four gaps ADR 0004's review found, reconciled six task files with
  the issues they track, and added the G2 check that fails when a task title's
  issue number disagrees with its `issue:` field.
- **The 2026-12-05 title drift is resolved.** That entry left open the claim
  that core issue titles `#13`, `#14` and `#16` still carried internal
  `mandy-main` file names. They do not: `#13` is `[B3] Full RDNA2 CFG
  Structuring`, `#14` is `[B4] Wave64 Emulation & v_permlane / DPP` and `#16`
  is `[B6] Full DXIL Optimizer & Mesh PSV0 Parity`. The 2026-12-05 entry stays
  as written; this line is the resolution.
- **Board synced.** `tools/task.ps1 sync-board` reads 44 issues from the two
  repositories and found 44 items whose `Status` already matched the labels:
  0 added, 0 moved, 0 disagreements, and a second `-WhatIf` run reported the
  same. `blackwall-core` `#13` (B3) and `#17` (C1) sit in `Done`, `#47` and
  `#48` sit in `Done` after their stale `needs-maintainer` labels came off,
  and `#42` (M2) sits in `Ready`. The board still follows the label by hand
  with `sync-board` rather than by itself; section 7 of `AGENTS.md` says what
  each command writes.
- **`#38` stays open, and stays unverified.** 20/20 `test_inproc_loader` runs
  passed at `c69bbf6` and the `0xC0000409` fast fail inside `ucrtbase` that
  `#38` reports did not reproduce. The host has neither `gflags` nor a debugger
  installed, so the failure could not be caught where it fires and the heap
  problem it points at is not ruled out; the issue stays open as an unverified
  warning rather than being closed as fixed.

## 2026-12-06 - task files reconciled with the issues they track

- N1 (`#30`) and E2 (`#11`) were closed on 2026-12-06 but their task files still
  said `status: open` with the placeholder Outcome. Both are `done` now, with a
  written Outcome, with the criteria these two issues genuinely meet ticked and
  the parts that did not land as the scope reads named in the criterion itself
  (the core's `blackwall_core` target is still outside `/W4`). The `PLAN.md`
  row of N1 follows.
- E7 (`#41`) was already `done` and its issue already closed, but its Outcome
  was empty and its `PLAN.md` row said `in progress`. The row and the Outcome
  now match the merged finding (PR #44) and the second reference (PR #49).
- Six task titles carried a stale issue number in the `title:` field
  (`#24`, `#16`, `#17`, `#18`, `#19`, `#1`). The number is gone from those six;
  the `issue:` field and the `PLAN.md` row are the only places it is written.
  Five of the six had pointed at issues that do not exist, and E1's `#1`
  pointed at an unrelated issue, which is why the duplicate is removed rather
  than corrected.
- Checked and unchanged: the 19 task files point at 19 closed issues, every
  `blocked_by` entry names a task that is `done`, and every `PLAN.md` row names
  the issue of its task file and the number carried by that issue.

## 2026-12-06 - XMem range policy

- N5 - XMem per-range memory policy (#51) records ADR 0004: the rung is chosen
  per range, and the adapter class only decides whether the custom UMA heap
  (rung 1) is available. Six range classes map to the four rungs (custom UMA
  no copy, default heap with a staging copy, existing heap opened over the
  title's pages, zeros with a loud log), the predicate for the opened heap is
  the eight clauses P1 to P8, and every row that is still level C names the M1
  arm that would promote it. N4's task file moves three criteria from per
  adapter to per range.
- Numbers behind the decision, ours, from PR #42 in `blackwall-core` on an
  RX 6750 XT and WARP: 10.2 to 10.9 ms to open a 64 MiB heap on the GPU (4.1 to
  5.7 ms on WARP), 8.2 ms through a `SEC_COMMIT` section, 1.1 ms for a 4 MiB
  subrange, and 1.06 ms (42 us on WARP) to take the region back after the
  release. Still unmeasured: bandwidth of the opened heap against the staging
  copy on the same discrete host, and the per-frame cost of a forwarded
  protection change.

## 2026-12-06 - N4 merged

- N4 - XMem memory mapping integration (#33) is done: Blackwall-xs/blackwall-core#29 merged by the owner at merge commit `01bd66f5` (head `6f543f5`, base `main` `dc2b113`) on 2026-12-06. CI green (4 jobs), ctest 33/33 on `6f543f5`, 30 consecutive `test_xmem_mapping` runs with 0 failures, gates G1-G3 PASS. Task file `docs/plan/tasks/core/N04-xmem-memory-mapping.md` status open -> done; PLAN.md row N4 open -> done. Next in the N4 stack: #40 -> #48 -> #42, each retargeted to `main` after the previous merge.

## 2026-12-05 - documentation and ADR audit

- Position: ADR 0003 records that Blackwall is a native x64 title runner and
  not an emulator, that no build is published (no release, installer or
  download), and that both code repositories are entered by invitation
  arranged through the project Discord. `README.md`, `PLAN.md`,
  `CONTRIBUTING.md`, `AGENTS.md`, `GLOSSARY.md` and the core repo's package
  now say the same three things.
- Base authorisation: the ADR 0001 addendum states what the ScarlettX grant
  covers (the import at `0be0dcd` and its derivative work) and what it does
  not: `mandy-main` and every other third-party project are read under ADR
  0002 only. ADR 0002 carries the same limit as an addendum.
- Names: the plan repo is `blackwall-plan-tasks` (not `Blackwall-private`) and
  the core repo is `blackwall-core` (not `Blackwall`). Task front matter now
  carries `blackwall-plan-tasks` / `blackwall-core` instead of the old names.
- Task folders: the task index pointed at `docs/plan/tasks/poc/`, an empty folder;
  the task files live in `docs/plan/tasks/pocs/`. The empty folder was removed and
  the index points at the real one.
- Drift left open, not fixed here: the core issue titles #13, #14 and #16
  still carry internal file names of the `mandy-main` reference
  (`structure.rs`, `wave.rs`, `opt.rs`), which ADR 0002 says org content
  must not record. Renaming issues is live state, not a PR, so it needs an
  maintainer.

## 2026-12-05 - board states and task index

- Board: the project field has five states (Ready, In Progress, Blocked,
  Needs maintainer, Done) and every issue of this org is an item on it. 20
  issues were off the board before today, five of them because nothing adds
  an issue to the project automatically.
- Drift: five items disagreed with their issue labels (three tasks labelled
  `in-progress` sat in `Todo`, one in `Todo` while `ready`). The issue label
  is the source of truth and the mapping is written once, in
  [`docs/plan/tasks/README.md`](tasks/README.md#board-states).
- Board scope: the project now carries the tasks of `blackwall-core` as well.
  Those 14 tasks live only in that repo, outside `PLAN.md` section 8 and
  without task files here.
- Task index: the E1 row of `PLAN.md` pointed at issue #1 instead of #10.

## 2026-12-04 - CI, gates, and tasks live

- CI: Stage 0 CI workflow and G1-G3 gate checks merged via PR #3
  (`.github/workflows/ci.yml` + `tools/check-gates.ps1`).
- Gates: G1 (hygiene), G2 (docs-and-tasks), G3 (scripts) defined in
  `PLAN.md` section 5 and running on every PR and push to `main`.
- Tasks: E1-E6 study tasks defined with GitHub issues #10-#15, all task
  files linked via PR #16. E1 in-progress; E2-E6 ready.
- Team: MarcosJava24 added as third maintainer (PR #8).
- Core repo: `Blackwall-xs/blackwall-core` created (C++20/CMake, GPL-3.0-or-later).

## 2026-12-03 - governance and language

- Governance: both maintainers may merge their own PR after review (previously
  nobody merged their own PR). Push to `main` remains disallowed; everything
  goes through a PR.
- Language: core is C++ by default (ScarlettX base), reversing the 2026-12-02
  "Rust by default" decision (ADR 0001).

## 2026-12-02 - foundation

- Org `Blackwall-xs` created; this repo is its first.
- Language decision made: C++ is the default core language, adapted from the
  existing C++ codebase ScarlettX (ADR 0001, 2026-12-03), reversing the
  2026-12-02 "Rust by default" decision recorded in
  [`docs/plan/language-choice-rust-vs-cpp.md`](language-choice-rust-vs-cpp.md)
  (now superseded). Any per-component language exception requires a
  measurement.
- Task system in place: `docs/plan/tasks/`, `tools/task.ps1`
  (`list`, `claim`, `update`, `release`).
- Licence: GPL-3.0-or-later, org-wide, so any future derivation from the
  XCL ecosystem is compliant from day one.
- Task board: [github.com/orgs/Blackwall-xs/projects/1](https://github.com/orgs/Blackwall-xs/projects/1).
- Branch protection on `main` is not enforceable on GitHub (private repo,
  org free plan); the rule is review-only until the org upgrades to GitHub
  Pro.
