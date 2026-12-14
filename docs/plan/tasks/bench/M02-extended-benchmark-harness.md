---
id: M2
title: Extended benchmark harness (rendered vs presented fps, RAM and commit, resolution ladder) #42
track: bench
stage: 4
status: done
issue: 42
blocked_by: []
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/bench/M02-extended-benchmark-harness.md]
profile: [Bench, GPU, measurement]
adrs: [0004-xmem-range-policy]
---

# M2 - Extended benchmark harness

## What to build

Extend the M1 harness so a run can be compared with a third-party performance
claim. After this task the harness reports rendered fps and presented fps as
two numbers instead of frame time alone, tracks peak RSS and peak commit for
the run rather than only bytes copied per frame, and sweeps a resolution
ladder instead of measuring one internal resolution. The same task runs the
three ADR 0004 arms M1 named and left unrun, so the rung table stops being a
hypothesis with a test attached to every row.

The three metrics are the ones the reference analysis found missing against
what a working compatibility build reports (30+ fps on 18-24 GB of RAM); that
analysis plan and its finding stayed in the archived plan repository, because
the rule in [`CONTRIBUTING.md`](../../../../CONTRIBUTING.md) section 4 keeps
reference material named outside this tree.
[`M01-benchmark-harness.md`](M01-benchmark-harness.md) is the harness this task
extends, and
[`ADR 0004`](../../adr/0004-xmem-range-policy.md) holds the rung table whose
evidence column the arms move.

## Scope

**In scope:**
- Rendered fps (frames the runner produced) and presented fps (frames the
  swap chain presented), reported separately, plus 1% low for each.
- Peak RSS and peak commit for a whole run, sampled alongside the existing
  per-frame counters, and the difference between them reported (the pagefile
  backing a flat footprint is the interesting number, not RSS alone).
- A resolution ladder: the same workload at several internal render
  resolutions with one output resolution, so a reduced-resolution path and an
  upscale stage can be described with numbers.
- Cold and warm runs recorded as separate results of the same workload, since
  a shader or page cache that is warm changes both fps and commit.
- An extension of the per-title reporting format
  (`blackwall.bench.title/1` and its text twin in `docs/BENCHMARKS.md`) for
  the fields above, versioned if the change is not additive.
- The three ADR 0004 arms M1 declared unrun, each 60 s on the same discrete
  host: `r1-rung2-vs-rung3` (the same 64 MiB R1 range on rungs 2 and 3),
  `r2-rung3-faults` (a frame that writes on the GPU and reads on the CPU) and
  `r3-rowmajor-sample` (a frame sampling one 64 MiB `ROW_MAJOR` texture).
- Recording each arm's result in the ADR 0004 rung table's evidence column, or
  stating in the task Outcome why an arm could not change it.

**Out of scope:**
- Any title run. The harness measures our own frame loop; nothing here needs
  a game and no game data is committed.
- Frame generation and upscaling as features. The ladder describes what a
  reduced internal resolution costs; it does not implement FSR or a
  generated-frame path.
- Per-vendor presets chosen from RAM and VRAM heuristics, which the reference
  analysis screened out as low value.
- Performance regression tracking across commits, still left open by M1.
- Raising the ADR 0004 section ceiling (P8) above 4 GiB, which needs the
  probe's `--large` rows and a new ADR.

## Acceptance criteria

- [x] A run reports rendered fps and presented fps as separate numbers, with
      1% low for each, and the two disagree in a run whose present is
      deliberately throttled (so the split is proved to be two counters and
      not one counter read twice).
- [x] Peak RSS and peak commit are recorded per run and per resolution rung,
      and a run that copies N MiB per frame shows the copy in the commit
      figure as well as in `bytes_copied_frame`.
- [x] The resolution ladder runs at least three internal render resolutions
      against one output resolution, and the results are reported per rung in
      the same format as the rest of the run.
- [x] Cold and warm runs of one workload are recorded as separate results, and
      the report says which one a comparison should use.
- [x] The reporting format covers the new fields; `docs/BENCHMARKS.md` and the
      schema agree, and the existing M1 fields keep their meaning.
- [x] The three ADR 0004 arms (`r1-rung2-vs-rung3`, `r2-rung3-faults`,
      `r3-rowmajor-sample`) have run, each with its 60 s result on one discrete
      host, and either the ADR 0004 rung table's evidence column is updated in
      a class A PR or the Outcome states why the arm left it unchanged.
- [x] The new tests pass on Windows, Release, MSVC x64 with
      `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`, and gates G1 to G3 pass on the head
      commit of the PR.

## Outcome

Delivered in `blackwall-core` `main` via
[PR #62](https://github.com/Blackwall-xs/blackwall-core/pull/62)
("feat(bench): rendered/presented fps, process memory, resolution ladder and
ADR 0004 arms (M2)", head `e99d40d`, merge commit `b691b6b`, merged
2026-12-06T23:24:13Z). Class B: a new bench module, new tests and new flags on
`blackwall_bench`; nothing changes for a caller that does not run the tool.

The measurements below were taken on 2026-12-07 on `blackwall-core`
`origin/main` at `6b84546` (the merge of PR #74), from a detached worktree of
that commit, built Release MSVC 19.44 x64 with Ninja and
`-DBLACKWALL_WARNINGS_AS_ERRORS=ON` (219/219 targets, 0 warnings, CTest 55/55
in 13.70 s). The host was idle: one benchmark process at a time, no compiler,
test or build running between the runs, and a pause between them. Hardware is
one discrete adapter (AMD Radeon RX 6750 XT, 16 logical CPUs, 32 GiB RAM) plus
the Microsoft Basic Render Driver (WARP) as the software adapter. Nothing in
this Outcome is a frame time of a game: no title ran, and the ladder, the page
store and the D3D12 command lists are the harness's own synthetic workload.

The six 60 s runs, in the order they were taken, each rung timed for 60 s:

```
build/blackwall_bench.exe --arm frame-loop --duration-s 60 --json m2-ladder-60s.json --title blackwall-synthetic
build/blackwall_bench.exe --arm r1-rung2-vs-rung3 --duration-s 60 --json adr0004-r1-60s.json
build/blackwall_bench.exe --arm r2-rung3-faults  --duration-s 60 --json adr0004-r2-60s.json
build/blackwall_bench.exe --arm r3-rowmajor-sample --duration-s 60 --json adr0004-r3-60s.json
build/blackwall_bench.exe --arm frame-loop --duration-s 60 --cache-mode cold --json m2-ladder-60s-cold.json --title blackwall-synthetic
build/blackwall_bench.exe --arm frame-loop --duration-s 60 --present-swapchain --json m2-ladder-60s-swapchain.json --title blackwall-synthetic
```

### The resolution ladder, warm, 60 s per rung (`m2-ladder-60s.json`)

| Adapter | Internal -> output | Pages | Rendered fps | Presented fps | 1% low (rendered / presented) | Mean ms | p99 ms | Observed peak RSS MiB | Observed peak commit MiB |
|---|---|---|---|---|---|---|---|---|---|
| RX 6750 XT | 1280x720 -> 1920x1080 | 57 | 469.7 | 469.5 | 363.3 / 363.0 | 2.129 | 2.752 | 60.1 | 56.0 |
| RX 6750 XT | 1920x1080 -> 1920x1080 | 127 | 306.7 | 306.6 | 229.9 / 229.8 | 3.260 | 4.350 | 63.8 | 67.3 |
| RX 6750 XT | 2560x1440 -> 1920x1080 | 225 | 214.0 | 213.9 | 157.4 / 157.4 | 4.673 | 6.353 | 70.4 | 84.1 |
| WARP | 1280x720 -> 1920x1080 | 57 | 205.7 | 205.7 | 164.9 / 164.7 | 4.861 | 6.066 | 50.6 | 59.5 |
| WARP | 1920x1080 -> 1920x1080 | 127 | 148.9 | 148.9 | 125.4 / 125.3 | 6.715 | 7.976 | 59.3 | 43.2 |
| WARP | 2560x1440 -> 1920x1080 | 225 | 107.6 | 107.6 | 89.0 / 89.0 | 9.292 | 11.233 | 72.2 | 55.7 |

Each rung carried a non-zero checksum over its readback block, `verified_frames`
equals `rendered_frames` on all six rungs, and `fallback` and `verification` are
empty on all six: every frame of every rung was executed on its adapter and then
checked against what the CPU wrote. The two memory columns are the rung's own
`observed_peak_rss_bytes` and `observed_peak_commit_bytes`, the maxima this run
sampled while that rung was timed. They are not the process lifetime counters,
which sit in the same block as `peak_rss_bytes` and `peak_commit_bytes` (read
from `PeakWorkingSetSize` and `PeakPagefileUsage`): a lifetime peak never falls
from one rung to the next, so inside one multi-rung process it reads higher
than the rung it is quoted beside. Here that gap is up to 20.7 MiB on RSS
(WARP rung 1: 50.6 MiB observed against 71.3 MiB lifetime) and up to 41.0 MiB
on commit (WARP rung 2: 43.2 MiB observed against 84.2 MiB lifetime). The three
discrete rungs run first and stay within 0.9 MiB on RSS and 0.04 MiB on commit
of their own lifetime peaks; the WARP rungs that follow inherit the discrete
high-water marks instead. Copies are 0.00 MiB per frame on all six rungs,
because the page store serves the ladder range in place rather than through a
staging copy.

### Cold against warm, same workload (`m2-ladder-60s-cold.json`)

The cold run clears the translation cache after the warm-up and before the
recorded frames, so the first recorded frame of each rung translates again.

| Internal -> output | Warm rendered fps | Cold rendered fps | Warm 1% low | Cold 1% low | Warm cache | Cold cache |
|---|---|---|---|---|---|---|
| 1280x720 -> 1920x1080 | 469.7 | 471.9 | 363.3 | 362.8 | 28171 hits, 0 misses | 28303 hits, 1 miss |
| 1920x1080 -> 1920x1080 | 306.7 | 308.0 | 229.9 | 233.5 | 18397 hits, 0 misses | 18473 hits, 1 miss |
| 2560x1440 -> 1920x1080 | 214.0 | 214.5 | 157.4 | 161.6 | 12837 hits, 0 misses | 12865 hits, 1 miss |

(RX 6750 XT; WARP moved by the same amount, 205.7 / 209.4, 148.9 / 147.7 and
107.6 / 107.3 rendered fps.) The two modes are separate results of one
workload, and a comparison between two builds should use the warm run, which is
the steady state: `docs/BENCHMARKS.md` section 1.4 says so, and one translated
entry per rung is the whole difference here.

The split between the two counters is proved by a throttled run, not by the
60 s runs above, where presented fps follows rendered fps to within 0.2 fps.
`--frames 400 --present-divisor 4` on the same host and tree
(`m2-throttled-present.json`) renders 400 frames and presents 100 of them:
507.5 rendered fps against 127.9 presented fps at 1280x720 (1% low 432.3 /
114.2), 333.4 against 84.0 at 1920x1080, 218.4 against 55.0 at 2560x1440, with
300 dropped and 99 coalesced presents per rung. Two counters, not one read
twice.

### The three ADR 0004 arms, 60 s per side (`adr0004-r1-60s.json`, `-r2-`, `-r3-`)

Each arm runs the same 64 MiB range on rung 2 (staged copy) and on rung 3 (a
heap opened over the harness's own pages), each side its own D3D12 path. The
two rung names differ on every arm, so every arm measured two paths and not one
path twice; `fallback` and `verification` are empty on all six sides, and both
sides of each arm hashed the same bytes (checksums equal per arm), which is
ADR 0004's C2 read back and proved rather than assumed.

| Arm | Side | Range class | Rendered fps | 1% low | Mean ms | p99 ms | Copies MiB/frame | Page faults | Peak commit MiB | `dirty_pages` |
|---|---|---|---|---|---|---|---|---|---|---|
| `r1-rung2-vs-rung3` | rung 2, `rung2-staged-upload-copy` | R1 | 12.0 | 9.3 | 83.351 | 107.067 | 128.0 | 23560261 | 222.8 | 0 |
| `r1-rung2-vs-rung3` | rung 3, `rung3-opened-heap-read` | R1 | 45.7 | 36.7 | 21.888 | 27.215 | 0.0 | 32 | 287.8 | 0 |
| `r2-rung3-faults` | rung 2, `rung2-gpu-write-readback` | R2 | 11.6 | 10.0 | 86.415 | 99.739 | 128.0 | 22741064 | 222.5 | 0 |
| `r2-rung3-faults` | rung 3, `rung3-gpu-write-in-place` | R2 | 51.0 | 41.9 | 19.623 | 23.873 | 0.0 | 29 | 286.7 | 0 |
| `r3-rowmajor-sample` | rung 2, `rung2-staged-tiled-texture` | R3 | 11.8 | 10.4 | 84.444 | 96.268 | 128.0 | 23265370 | 222.9 | 0 |
| `r3-rowmajor-sample` | rung 3, `rung3-opened-heap-row-major-texture` | R3 | 69.4 | 52.8 | 14.410 | 18.931 | 0.0 | 38 | 287.3 | 0 |

Read across one row pair, on this host and this driver, rung 3 removed the
128.0 MiB per frame staging copy on all three range classes and raised rendered
fps by 3.8x on R1, 4.4x on R2 and 5.9x on R3, while dropping page faults from
22.7 to 23.5 million per side to 29 to 38 per side. It did not lower peak
commit: the opened heap commits the 64 MiB range itself, so its side peaks about
64 MiB higher (the `Peak commit MiB` column above is `peak_commit_bytes`, the
process lifetime peak commit: 286.7 to 287.8 MiB on the rung 3 sides against
222.5 to 222.9 MiB on the rung 2 sides), and commit is therefore not the figure
a rung is chosen on.
`watched_pages` is 16384 (the 64 MiB range) with `watch_verified` true and
`dirty_pages` 0 on every rung 3 side: `GetWriteWatch` saw no CPU write during
the run, so a rung 3 range that the CPU writes still needs the fence the rung
policy prescribes (ADR 0004) and nothing in this harness can replace it.

The evidence column of the ADR 0004 rung table for R1, R2 and R3 moves to
level A in the same change that carries this file; the numbers above are its
source. None of the three arms changes R4, R5 or R6, and the per-frame cost of
a forwarded protection change is still unmeasured.

### What these runs do not prove

- **`--present-swapchain` did not work on this host.** The run asked for a
  DXGI swap chain on a hidden window and `Present` returned `-2005270523`
  (`0x887A0005`, `DXGI_ERROR_DEVICE_REMOVED`) within the run's first frames; an
  8-frame reproduction of the same run fails the same way, so it is not the
  run's length that removes the device. The harness
  recorded the reason once (`gpu.fallback`), dropped the chain and kept
  submitting the frame's own queue submit and fence wait, which is the
  documented degradation. Its own readback then failed with the same
  `hr` (`gpu.verification` = `Readback Map failed`), `verified_frames` is 0 and
  the adapter's rendered fps rises to 1246.6 / 571.3 / 325.6 with WARP within
  3 percent of the same figures, which is what a dead device looks like and not
  a faster frame. **The swapchain run's numbers are invalid and no swap-chain
  fps is claimed from it.** Process lifetime peak RSS and commit from that run
  (100.8 to 153.2 MiB and 100.9 to 137.4 MiB) are recorded here only because
  the run wrote them. A follow-up in `blackwall-core` has to find why `Present`
  removes the device in this session before `--present-swapchain` can be used
  for evidence; nothing in ADR 0004 or in this task depends on it, because every
  accepted number above is a queue-submit present.
- No title ran and no game frame was submitted, so nothing here is a claim
  about a title's frame rate. The ladder is a synthetic internal render at three
  resolutions, not a game's render pass.
- The host has no integrated adapter, so ADR 0004's rung 1 and its
  integrated-against-discrete comparison are not measured at all.
- One discrete adapter, one driver and one Windows build. The rung 3 advantage
  above is PCIe read bandwidth on this card; a second host can only confirm or
  contradict it.
- WARP is measured as a comparison and is not a second discrete part.

### Next step

Open the `--present-swapchain` device-removal failure as its own core issue
with the two-minute reproduction above, then re-run only that measurement once
it is fixed; the ladder and the three ADR 0004 arms are complete as they stand.
