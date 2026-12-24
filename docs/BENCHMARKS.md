# Benchmarks (M1, M2 and M3)

The measurement harness for stage 4 fidelity and reach: frame time, page-op
cost, the bytes copied per frame, rendered against presented frame rate, this
process's peak RSS and peak commit, a ladder of internal render resolutions,
cold against warm starts, the integrated-against-discrete comparison, and the
per-title report the numbers are filed under.

M2 extends the M1 harness with the measurements a third-party performance claim
is compared against: rendered fps and presented fps as two separate numbers
with a 1% low each, peak RSS and peak commit for a run and for each rung, at
least three internal render resolutions presented onto one output resolution,
and the same workload recorded cold and warm. It also runs the three ADR 0004
experiment arms M1 named and left unrun.

M3 adds the Stage 4 measurement targets: which quantities a per-title report has
to carry, the "measured per title" gate that says whether it carries them, the
thresholds a title's numbers are compared with, the generic 30 fps and 60 fps
performance budget tiers any package can select, and the CI job that runs the
harness once per build and keeps its report (section 6).

Everything here measures the runner's own frame loop and memory machinery. No
title, package, offset or capture takes part, and no report carries one. A
number in a report says what a path cost on the host that ran it; it says
nothing about a title's content.

- Header: [`../include/blackwall/bench/benchmark.h`](../include/blackwall/bench/benchmark.h)
- Sources: `src/bench/`
- Runner: `blackwall_bench` (built with the tree; no arguments needed)

## 1. What is measured

| Measurement | Source of the numbers | Report field |
| :--- | :--- | :--- |
| Frame time | The frame loop's own start and end timestamps, taken with `bench::NowNs` (monotonic, nanoseconds) | `frame_time` |
| Page-op cost | N4's `XMemMetrics`, the same block the runner logs | `page_ops` |
| Bytes copied per frame | `XMemMetricsSnapshot::bytes_copied_frame`, sampled once per frame boundary | `copies` |
| Adapter class and heap plan | N4's `XMemAdapterMemoryInfo` and `XMemHeapPlan` | `adapters[]` |
| Integrated vs discrete | The two measured adapters, metric by metric | `comparison` |
| Rendered throughput | The frame loop's own start and end timestamps, one pair per rendered frame | `rendered_*`, `frame_time` |
| Presented throughput | The timestamps of the presents the frame loop issued; a run that skips a present records a dropped one | `presented_*` |
| 1% low | The nearest-rank p99 interval of each side, as a frame rate | `rendered_frame_ms_p99`, `presented_frame_ms_p99`, `*_one_percent_low_fps` |
| Process memory | `GetProcessMemoryInfo` and its `PROCESS_MEMORY_COUNTERS_EX` block: working set, private commit, the OS lifetime peaks, and the page-fault delta | `memory` |
| Resolution ladder | One synthetic run per internal render resolution, each rendered into its own `ID3D12Resource` and upscaled onto the one output resolution | `rungs[]`, `rungs[].gpu` |
| D3D12 work | The command lists the frame recorded, the fence value it retired on, the pixels it wrote and the readback the CPU checked | `rungs[].gpu`, `arm_results[].rungs[].gpu` |
| Cold and warm runs | The same workload with the harness's translation cache cleared before the recorded frames or kept from the warm-up | `cache_mode`, `cache` |

No counter is invented beside N4's: the harness reads the metrics block, so a
page operation the runner took is one the report shows, and the reverse.

**Percentiles are nearest-rank.** p95 of 100 frames is the 95th smallest
interval and p95 of 20 frames the 19th. The rule is written once
(`src/bench/statistics.h`) because a report is compared with an older one, and
two definitions of the same percentile would make a delta that is not a change.
The standard deviation is the population one.

**A sample of zero is a sample.** A frame that copied nothing is recorded as
zero bytes, because "the copy stopped" is the result an arm was run for. An
operation that never ran gets no row at all, because a zero row would read as a
measurement of no cost rather than as an absent one.

### 1.1 Rendered against presented

Two recorders time two different things. The rendered side records the interval
between the frame loop's own start and end timestamps; the presented side records
the interval between one present and the next, from the timestamps the presents
themselves carry. `rendered.fps` is 1000 divided by the rendered mean interval
and `presented.fps` is 1000 divided by the presented mean interval, so a run
whose present is throttled reports a smaller presented fps while the rendered
one stays where it was. The 1% low of each side is `1000 / p99` over that side's
own intervals, using the same nearest-rank rule as every other percentile here.

Three counters say what a present did not do:

- `dropped_presents` is a rendered frame whose present was skipped;
- `coalesced_presents` is a present that stood in for at least one skipped
  rendered frame;
- `paced_presents` is a present the harness deliberately delayed.

`--present-divisor N` skips presents (one present per N rendered frames) and
`--present-delay-ms` delays them. Both exist so a test, and a reader of a report,
can see the two counters disagree; a run where they are equal and the divisor is
one is the ordinary case, not the proof that they are one counter read twice.

### 1.2 Process memory

`memory` is this process's own use, not the guest's. On Windows it comes from
`GetProcessMemoryInfo` with a `PROCESS_MEMORY_COUNTERS_EX` block:
`WorkingSetSize` is `rss_bytes`, `PrivateUsage` is `commit_bytes`,
`PeakWorkingSetSize` is `peak_rss_bytes`, `PeakPagefileUsage` is
`peak_commit_bytes`, and the `PageFaultCount` delta across the run is
`page_faults`.

The two peaks are the operating system's process-lifetime counters, so they
never fall: a rung reports the peak reached by the end of that rung, not a peak
that began and ended inside it. `observed_peak_rss_bytes` and
`observed_peak_commit_bytes` are the maxima the sampler itself saw, which is what
isolates one rung from the one before it. `commit_minus_rss` in the readable
report is the pagefile backing a footprint the working set does not hold, which
is the interesting number when a copy shows up in commit but not in RSS. On a
platform without `GetProcessMemoryInfo` the reader falls back to
`/proc/self/status` and reports `measured: false` when even that is absent, so a
zero is never read as a reading.

`tracked_gpu_bytes` is the GPU allocation bytes the runner's shared XMem page
registry holds for GPU-visible ranges at the sample
(`SharedXMemPageRegistry().Snapshot().gpu_bytes`), and `peak_tracked_gpu_bytes`
is the maximum the sampler saw. It is the runner's own tracked accounting, not a
DXGI query, so a resource allocated behind the registry is not in it.

Every `memory` object also carries the generic VRAM-band budget of section 1.5:
`band`, the three ceilings (`rss_limit_bytes`, `commit_limit_bytes`,
`gpu_limit_bytes`), and, when `measured` is true, `rss_status`, `commit_status`,
`gpu_status` and the worst-case `budget_status`. A report that was not measured
omits the statuses rather than claiming a pass; a measured report whose
`memory` object lacks one of the metric readings omits that metric's status
and computes `budget_status` from the metrics it does carry.

### 1.3 Internal render resolutions

A run steps through a ladder of internal render resolutions and presents every
one of them onto one output resolution. Each rung's range is one 64-bit RGBA
target of that rung's resolution, rounded up to whole 64 KiB pages and clamped
to `kMaxBenchPages` (512 pages, 32 MiB); the output resolution never changes.
The default ladder is `1280x720`, `1920x1080` and `2560x1440`; `--internal-resolutions`
replaces it and `--output-resolution` moves the single output.

Each rung is a real render, not a page count:

1. an `ID3D12Resource` of the rung's own internal resolution is created with
   `D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET`, and a graphics pass draws into it
   at that viewport;
2. one fixed output `ID3D12Resource` of `--output-resolution` is the only target
   every rung is upscaled onto, with one bilinear sample of the internal target
   per output pixel;
3. the output target is copied to a readback heap, and the CPU checksums what
   the pass wrote, so two rungs of different sizes cannot report the same
   `checksum`;
4. the frame is submitted and its fence value waited on, so `fence_high_water`
   above zero is what proves the queue reached the end of the frame.

`rungs[].gpu` carries that work: `pixels_rendered` is the rung's own resolution
times its frames and `pixels_upscaled` the one output resolution times the same
frames, which is what makes a reduced-resolution path and its upscale stage two
measurements instead of an assertion.

The frame's present is a DXGI swap chain on a hidden window when the run asks
for one with `--present-swapchain`; a session with no display refuses one, and
`present_path` then says `queue-submit` and `fallback` says why. The default is
off, because a host that cannot present must not have the rest of its GPU
numbers broken by the attempt.

The adapter row is the rung whose internal resolution matches the output
resolution, or the last rung when none does. The ladder itself is `rungs[]`, in
the order it ran.

### 1.4 Cold and warm runs

The harness keeps a translation cache: one ADR 0004 rung decision per distinct
range shape. A **warm** run keeps the entries its warm-up frames produced, so
every recorded frame is a cache hit. A **cold** run clears the cache after the
warm-up and before the recorded frames, so the first recorded frame translates
and the rest hit. `cache.hits`, `cache.misses` and `cache.entries` carry the
counts and the report's `cache_mode` says which run it was. A cold and a warm
run of one workload are separate results, because a warmed translation changes
both the frame time and the commit; a comparison against a third party should
use the warm run, which is the steady state.

Issue #841 adds two additive sub-objects to the same `cache` block:
`shader_cache` and `pso_cache`, each with `hits`, `misses` and `entries`. They
are the harness's own in-memory caches over the in-tree synthetic shader blob
set (`SyntheticShaderBlobSet` in `include/blackwall/gpu/warm_manifest.h`, the
same four generic blob identities and short contents as
`tests/fixtures/warm-cache/blobs.txt`; no binary file and no title data) and its
four synthetic PSO states. Every recorded frame looks up all four shader blobs
and all four PSO states, so with `--frames 60 --warmup 4` a warm run reports
`hits` 240, `misses` 0, `entries` 4 in each sub-object, and a cold run clears
both caches after the warm-up and reports `hits` 236, `misses` 4, `entries` 4
in each. The two sub-objects follow the existing `--cache-mode`; there is no new
switch. An older report without the sub-objects still passes the gate.

### 1.5 Generic VRAM-band memory budgets and long-run growth

Added 2026-12-19 (issue #582). The policy lives in
`include/blackwall/gpu/coherence.h` (`VramBand`, `MemoryBudgetPolicy`,
`MemoryBudgetStatus`, `ClassifyMemoryBudget`, `EvaluateMemoryBudget`), and it is
generic: it classifies the adapter's dedicated VRAM into five bands and applies
one fixed ceiling per band. A device that reports zero dedicated VRAM (unknown,
integrated or software) falls to the lowest band, so an absent figure never
selects the largest budget.

| Band | Dedicated VRAM | RSS ceiling | Commit ceiling | Tracked GPU ceiling |
| :--- | :--- | ---: | ---: | ---: |
| `under-4gib` | below 4 GiB, including 0 or unknown | 2 GiB | 3 GiB | 1 GiB |
| `4to6gib` | 4 GiB to below 6 GiB | 3 GiB | 4 GiB | 2 GiB |
| `6to10gib` | 6 GiB to below 10 GiB | 4 GiB | 6 GiB | 4 GiB |
| `10to16gib` | 10 GiB to below 16 GiB | 6 GiB | 8 GiB | 8 GiB |
| `16gib-plus` | 16 GiB and above | 8 GiB | 12 GiB | 12 GiB |

Each metric has three outcomes. `pass` is usage at or below 80 percent of the
ceiling (`warn_permille` 800). `warn` is usage above 80 percent and at or below
the ceiling. `fail` is usage above the ceiling. A zero ceiling is an unset
budget: zero usage passes and any usage fails. A `warn_permille` above 1000 is
clamped to 1000. A measurement is evaluated at the larger of its current and
peak reading, so a peak that has already come down still counts for the run, and
the overall status is the worst of the three metrics.

The same table backs four surfaces:

- the adapter and rung `memory` objects in `blackwall.bench.title/1`
  (`band`, `rss_limit_bytes`, `commit_limit_bytes`, `gpu_limit_bytes`, and when
  measured the four statuses);
- the `stage4.memory_budget` object in that report, which carries the
  current-or-peak readings (`rss_bytes`, `commit_bytes`, `tracked_gpu_bytes`),
  the three ceilings, the three per-metric statuses and the overall `status`;
- the readable report's `process memory` table (`tracked_gpu_mib`,
  `peak_gpu_mib`, `band`, `budget_status`) and the
  `memory_budget: band=... status=... rss=... commit=... gpu=...` line under
  the Stage 4 targets;
- the `memory` object of a `blackwall.playability.evidence/1` record
  ([TITLE_BRINGUP.md](TITLE_BRINGUP.md) section 10), which adds the current and
  peak RSS, commit and tracked GPU bytes, the band, the three ceilings and the
  statuses beside the existing `peak_commit_bytes` and `budget_bytes`; the
  `memory_headroom` criterion reads `budget_status`, fails on `fail`, and reads
  `growth.samples` and `growth.growth_detected` (requiring `growth` on runs
  longer than 300 s, at least 3 samples for a growth verdict).

**Long-run growth.** The check is `DetectMonotonicGrowth` and
`MemoryGrowthTracker` in `include/blackwall/runtime/memory_telemetry.h`. It
tracks three series (RSS, commit, tracked GPU) in constant memory: first, last
and peak bytes, whether the series has only risen, and whether it rose at all.
A series shows monotonic growth when it has at least 3 samples
(`kMemoryGrowthMinSamples`), never fell between consecutive samples, rose at
least once, and its last reading exceeds its first by more than the tolerance
(`kMemoryGrowthToleranceBytes`, 16 MiB by default). A fall clears the monotonic
flag for that metric for the rest of the tracker's run, so freeing allocations
clears the growth verdict. A session record with at least two memory samples
carries the result as its `memory.growth` object:

```json
"growth": {
  "samples": 120,
  "growth_detected": true,
  "rss_drift_bytes": 0,
  "commit_drift_bytes": 0,
  "gpu_drift_bytes": 0
}
```

`growth_detected` is true when any of the three series is flagged. Drift is the
last minus first byte count, and the flags are per series inside the tracker
report. `SampleMemoryTelemetry` and `SampleTrackedGpuAllocationBytes` supply the
samples; the frame-level process memory report records the readings and the
budget status but does not run the long-run tracker.

## 2. The synthetic workload

`RunSyntheticBenchmark` drives one frame loop per adapter:

1. reserve, commit and release one range per frame through N4's allocator, which
   is where the page-op cost comes from;
2. ask ADR 0004's `XMemRangePolicy` which rung the sample range takes (an R2
   buffer the GPU writes and the CPU reads back);
3. run the frame's D3D12 work on the range: the resolution ladder renders into
   its internal target and upscales onto the output target, and each side of an
   ADR 0004 arm runs the GPU path that rung names (`src/bench/gpu_workload.cpp`);
4. pay the staging copy only where that rung names one, moving exactly the
   `bytes_copied` the rung owes through the page store, and record those bytes
   under the range class the policy named.

So the same workload costs different bytes on two adapters: an integrated host
that reads the identity pages in place copies nothing, and a host on the
staging rung copies twice the range every frame. That is what makes the
comparison a measurement instead of an assumption. The warm-up frames are
discarded and the metrics block is reset before the recorded ones, so
first-touch faults and the first commit are not reported as a frame cost.

The ladder runs the same loop once per internal render resolution, with the
range sized from that rung's resolution (section 1.3). `RunResolutionLadder`
drives the ladder and `RunArm` drives one ADR 0004 arm; `RunSyntheticBenchmark`
remains the one-run entry point a test uses, and it reports its run as a
single-entry ladder. `RunSyntheticBenchmark` itself records no GPU work: it is
the M1 frame loop, and the GPU paths belong to the ladder and the arms.

### 2.1 The D3D12 work under a frame

`src/bench/gpu_workload.h` is the machine: one device, one DIRECT queue, one
command list per frame, one fence value waited on per frame, and a CPU check of
what the frame produced. The hardware adapter is tried first and WARP second,
except on a run that is measuring the software adapter's own row, which asks for
WARP first.

| Frame kind | What the frame records |
| :--- | :--- |
| `rung2-staged-upload-copy` | The CPU fills an upload heap and the GPU copies it into a default heap; a compute pass reads the default heap back and writes one word per sampled position |
| `rung3-opened-heap-read` | The CPU writes the watched pages it owns and a compute pass reads them through a heap opened over them; no copy |
| `rung2-gpu-write-readback` | The GPU writes a default heap through a UAV and the frame copies the whole range to a readback heap |
| `rung3-gpu-write-in-place` | The GPU writes the watched pages through a UAV on the opened heap and the CPU reads them in place |
| `rung2-staged-tiled-texture` | The CPU fills an upload heap and the GPU copies it into a tiled texture, which a compute pass samples |
| `rung3-opened-heap-row-major-texture` | A `ROW_MAJOR` texture is placed on the opened heap over pages the CPU wrote, and the CPU writes no staging copy |
| `resolution-ladder-internal-upscale` | The internal pass renders at the rung's resolution, the upscale pass blits onto the one output target, and the output is copied back for the checksum |

Both sides of an arm move the same bytes and read back the same positions, so
their `checksum` is the same number: two equal checksums are what says the two
paths preserved the range, and two different checksums are a finding, not a
formatting difference. A path the adapter refuses (an opened heap, a
cross-adapter flag, a placed buffer) is recorded in `fallback` and the run
continues on the nearest path that works, so a WARP host still produces GPU
numbers and the report says which path they came from.

## 3. Arms

An arm is a named run whose result would move a decision. `TitleMeasurement::arms`
carries the names a report covers, and the name is stable across releases
because a stored measurement is compared with the next one by that name.

| Arm | What it is | State |
| :--- | :--- | :--- |
| `frame-loop` | The resolution ladder over the synthetic frame loop above, on every adapter the host offers | runs today (`blackwall_bench`) |
| `r1-rung2-vs-rung3` | The same 64 MiB R1 range on rungs 2 and 3, 60 s each, on one discrete host (ADR 0004, R1): a staged upload and copy against a GPU read of the pages the CPU owns | runs today (`--arm r1-rung2-vs-rung3 --duration-s 60`); no unloaded 60 s result recorded yet |
| `r2-rung3-faults` | 60 s of a frame that writes on the GPU and reads on the CPU (ADR 0004, R2): a UAV write into a default heap with a copy back against a UAV write into the CPU's own pages | runs today (`--arm r2-rung3-faults --duration-s 60`); no unloaded 60 s result recorded yet |
| `r3-rowmajor-sample` | 60 s of a frame sampling one 64 MiB `ROW_MAJOR` texture (ADR 0004, R3): an upload heap copied into a tiled texture against a `ROW_MAJOR` texture placed on the opened heap | runs today (`--arm r3-rowmajor-sample --duration-s 60`); no unloaded 60 s result recorded yet |

The three ADR arms are named here and in `bench::Arm` so their results have
a home. `--arm` runs one of them end to end: each arm puts the same range on
rung 2 (the predicate's cross-adapter clause is false) and on rung 3 (the clause
holds, and for `r3-rowmajor-sample` the ROW_MAJOR promotion the ADR gates behind
this arm is granted), and reports both rungs side by side. Each side runs its
own D3D12 path from section 2.1, so an arm compares two GPU paths and not one
path twice: `rungs[0].gpu.path` and `rungs[1].gpu.path` always differ, and
`bytes_copied` differs with them because only the rung 2 side moves the range.
The `dirty_pages` and `watched_pages` fields are what the host's write watch
reported for the frame, and a `dirty_pages` of zero against a non-zero
`watched_pages` says the host did not report the GPU's writes through the watch
on that adapter. The arm's `hypothesis` field is the ADR sentence it moves and
its `note` says what two matching rung names mean and which side fell back.
Issue #1024: an `--arm` run is arm-scoped by default. It reports the arm's two
rungs and skips the full Stage 4 evaluation, so the documented
`--arm r1-rung2-vs-rung3 --duration-s 60 --json r1.json` invocation exits `0`.
Passing `--require-targets` opts into the full Stage 4 gate (the arm does not
populate the ladder and GPU-time rows, so the measured-per-title gate reports
them unmeasured and exits `2`), and `--no-stage4` keeps the default skipped
verdict explicit.

**No 60 s result has been recorded yet.** Nothing in this repository has run the
arms for their full length on an unloaded discrete host, so `docs/TIER3_PROGRESS.md`
and ADR 0004 keep their range-class rows at the evidence level they have until
that measurement pass runs. A short `--duration-s` run is a smoke test and never
a result.

## 4. The per-title reporting format

One measurement belongs to one title on one host. It is written twice from the
same struct (`bench::TitleMeasurement`): JSON for storage and comparison, and
the aligned text below for a terminal or a pull request. The text writer adds
nothing the JSON does not carry.

### 4.1 JSON: `blackwall.bench.title/1`

M2 adds members to this schema and changes the meaning of none, so the schema
string stays `blackwall.bench.title/1`: a reader that ignores a member it does
not know still reads the M1 fields exactly as before. M3 adds `stage4` under the
same rule, so a report from either side of M3 is read by the same reader.

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `schema` | string | `blackwall.bench.title/1`; a reader refuses any other value |
| `title_id` | string | The title or synthetic package the measurement belongs to (required) |
| `build` | string | Runner version and build type, e.g. `blackwall 0.1.0 (release)` |
| `build_identity` | object | Optional, additive (issue #1158): the configure-time build identity (`commit`, `dirty`, `build_type`, `compiler`, `date`) from the shared build identity header, written when present. Carries no user path or title data |
| `host` | string | Host description without a user path in it |
| `arms` | array of string | The arm names this measurement covers |
| `adapters` | array of object | One entry per measured adapter; at least one is required |
| `arm_results` | array of object | The ADR 0004 arms this run executed, each with its rungs. Empty when the run was the frame loop alone |
| `comparison` | object | Integrated against discrete, computed from `adapters` |
| `stage4` | object | The Stage 4 verdict, section 6.4. Absent when the run passed `--no-stage4` or when an `--arm` run did not opt in with `--require-targets` |
| `notes` | array of string | What the run could not measure, in the report itself |

Each `adapters[]` entry:

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `description` | string | The adapter's own name |
| `driver_version` | string | Optional, additive (issue #1158): the adapter's DXGI UMD driver version (`major.minor.build.revision`), empty when the probe could not answer |
| `d3d12_core_version` | string | Optional, additive (issue #1158): the loaded or colocated `D3D12Core.dll` file version, empty when no module was loaded or readable |
| `agility_sdk_version` | string | Optional, additive (issue #1158): the announced Agility SDK version (the minor component of `D3D12Core.dll`), empty when the inbox runtime is used |
| `class` | string | `integrated`, `discrete`, `software` or `unknown` |
| `heap_plan` | string | The N4 heap plan's name: `uma-identity`, `discrete-staged`, ... |
| `needs_staging_copy` | bool | Whether the plan copies into a staged heap |
| `dedicated_video_memory` | uint64 | Bytes of dedicated video memory |
| `shared_system_memory` | uint64 | Bytes of shared system memory |
| `r2_rung` | string | The rung ADR 0004's table gave the sample range, e.g. `rung3-opened-heap` |
| `frame_time` | object | `frames`, `mean_ms`, `min_ms`, `max_ms`, `p50_ms`, `p95_ms`, `p99_ms`, `stddev_ms`, `fps` |
| `page_ops` | object | `page_ops`, `total_ms`, `average_us`, `max_us`, and `rows[]` of `op`, `count`, `total_ms`, `average_us`, `max_us` |
| `copies` | object | `frames`, `bytes_total`, `bytes_per_frame_mean`, `bytes_per_frame_p95`, `bytes_per_frame_peak`, `mebibytes_per_frame` |
| `output_resolution` | object | `width`, `height`: the one output resolution every rung presents onto |
| `cache_mode` | string | `cold` or `warm` |
| `source` | string | Where the row's numbers came from: `workload` for a harness run, `frame_log` for a report built from a frame log (issue #650) |
| `cache` | object | `hits`, `misses`, `entries`, and the additive `shader_cache` and `pso_cache` sub-objects, each with `hits`, `misses`, `entries` (issue #841) |
| `memory` | object | `measured`, `samples`, `rss_bytes`, `peak_rss_bytes`, `commit_bytes`, `peak_commit_bytes`, `observed_peak_rss_bytes`, `observed_peak_commit_bytes`, `page_faults`, `tracked_gpu_bytes`, `peak_tracked_gpu_bytes`, `band`, `rss_limit_bytes`, `commit_limit_bytes`, `gpu_limit_bytes`, and when `measured` is true `rss_status`, `commit_status`, `gpu_status`, `budget_status` (section 1.5) |
| `rendered_*` | numbers | `rendered_frames`, `rendered_fps`, `rendered_frame_ms_mean`, `rendered_frame_ms_p99`, `rendered_one_percent_low_fps`, `rendered_dropped_presents`, `rendered_coalesced_presents`, `rendered_paced_presents` |
| `presented_*` | numbers | The same eight fields, measured from the presents instead of the rendered frames |
| `rungs` | array of object | One entry per internal render resolution, in ladder order |

Each `rungs[]` entry:

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `internal` | object | `width`, `height` of the internal render resolution |
| `output` | object | `width`, `height` of the one output resolution |
| `pages_per_frame` | uint64 | 64 KiB pages the rung's sample range covers |
| `cache_mode` | string | `cold` or `warm` |
| `frame_time` | object | The same `frame_time` shape as the adapter row |
| `page_ops` | object | The same `page_ops` shape as the adapter row |
| `copies` | object | The same `copies` shape as the adapter row |
| `rendered_*`, `presented_*` | numbers | The same throughput fields as the adapter row |
| `memory` | object | The same `memory` shape as the adapter row, for this rung, including its band and budget status |
| `cache` | object | `hits`, `misses`, `entries` for this rung, with the same additive `shader_cache` and `pso_cache` sub-objects |
| `gpu` | object | The D3D12 work the rung executed, below |

Each `gpu` object:

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `path` | string | The D3D12 path the rung ran, one of the seven in section 2.1 |
| `adapter` | string | The adapter the device was created on |
| `warp` | bool | Whether that adapter is a software rasterizer |
| `executed` | bool | Whether any frame's command list retired on its fence |
| `frames` | uint64 | Recorded frames whose command list retired on a fence value; the warm-up frames are measured nowhere, and the same rule applies here |
| `verified_frames` | uint64 | Frames whose readback matched what the CPU expected from the same frame |
| `draws` | uint64 | Draw and dispatch calls the run's command lists recorded |
| `pixels_rendered` | uint64 | Pixels the internal render passes wrote, summed over the run |
| `pixels_upscaled` | uint64 | Pixels the upscale passes wrote onto the one output target |
| `bytes_copied` | uint64 | Bytes the GPU's own copy commands moved |
| `readback_bytes` | uint64 | Bytes the CPU read back and checked |
| `fence_high_water` | uint64 | The highest fence value a frame completed at |
| `checksum` | uint64 | FNV-1a of the first frame's readback, the fingerprint of what the path produced |
| `dirty_pages` | uint64 | The most pages the write watch saw dirty in one frame |
| `watched_pages` | uint64 | Pages of the watched region the range covers |
| `watch_verified` | bool | Whether the host's write watch reported a CPU write to the same region, which is what makes a zero `dirty_pages` a measurement |
| `gpu_ms` | number | The run's frames' total queue time, submission to fence retirement |
| `present_path` | string | `swapchain` when the presents went through `IDXGISwapChain::Present`, `queue-submit` when the frame's own submit and fence wait stood in for it |
| `fallback` | string | Why the preferred path was not taken, from the device's own refusal. Empty when it was |
| `verification` | string | Why the CPU's check of a frame's readback disagreed with what the path should have written, from the first such frame. Empty when every frame verified: a mismatch is not a refusal, so it is reported apart from `fallback` and `verified_frames` counts it |

An `executed` of `false` means the frame loop ran without a D3D12 device: the
rest of the block is then a zero and no number in it is a GPU reading. A
`verified_frames` below `frames` with a `verification` string is the other case:
the paths ran, and one of them wrote bytes the CPU did not expect.

Each `arm_results[]` entry:

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `arm` | string | The arm's stable name, one of the three in section 3 |
| `hypothesis` | string | The ADR 0004 row the arm moves, in one sentence |
| `duration_seconds` | number | The requested run length |
| `note` | string | What two matching rung names mean |
| `rungs` | array of object | One entry per rung the arm compared |

Each `arm_results[].rungs[]` entry carries `rung`, `range_class`, `shape`,
`texture_row_major`, `range_bytes`, `duration_seconds`, `draw_count`, the same
`frame_time`, `page_ops`, `copies`, `rendered_*`, `presented_*`, `memory` and
`cache` fields as an adapter row, and a `gpu` object as described above. An
arm runs on the run's single device, so its rungs' `memory` band and ceilings
use the first adapter row's `dedicated_video_memory`; a report with several
adapters therefore states the first adapter's band for every arm.

The `comparison` object:

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `integrated` | string | Description of the integrated adapter, empty when none was measured |
| `discrete` | string | Description of the discrete adapter, empty when none was measured |
| `values` | array of object | One row per metric: `metric`, `integrated`, `discrete`, `delta`, `ratio` |
| `note` | string | Why the comparison is short or empty, or how the two rungs differed |

`values[].metric` is one of `frame_mean_ms`, `frame_p95_ms`, `fps`,
`page_op_average_us`, `bytes_copied_mean`, `bytes_copied_peak`. `delta` is the
discrete value minus the integrated one, in the metric's own unit; `ratio` is
the discrete value divided by the integrated one and is `0` when the integrated
value is `0`, because a ratio against zero is not a quantity.

A comparison with one adapter measured has **no** value rows and a `note` that
says which class was missing. An empty comparison must never be read as a tie.

Issue #1158 stamps the host identity on the report without reading any title
data or user path: the adapter row carries `driver_version` from the DXGI UMD
version probe and `d3d12_core_version` and `agility_sdk_version` from the
`D3D12Core.dll` module probe, and the root carries the additive
`build_identity` object from the shared configure-time header. A frame-log
report opens no adapter, so its adapter row leaves the three version fields
empty. Older reports without the additive members still validate and pass the
gate, and `tools/stage4_report_diff.py` ignores them when comparing rows.

A non-finite number is written as `null` rather than `NaN`: a JSON document
with `NaN` in it is not JSON, and it is not a reading either.

### 4.2 The readable form

```
blackwall bench: <title_id>
build: <build>
host: <host>
build_identity: commit=<commit> dirty=<yes|no> build_type=<type> compiler=<compiler> date=<date>   (only when present)
arms: <arm> <arm> ...

adapters
adapter  class  heap_plan  staging  dedicated_mib  shared_mib  source
--------
host runtime identity
adapter  driver_version  d3d12_core_version  agility_sdk_version
--------
frame time (ms)
adapter  frames  mean_ms  min_ms  max_ms  p50_ms  p95_ms  p99_ms  fps
--------
rendered vs presented fps
adapter  rendered_fps  rendered_mean_ms  rendered_p99_ms  rendered_1pct_low  presented_fps  presented_mean_ms  presented_p99_ms  presented_1pct_low  dropped  paced
--------
process memory
adapter  rss_mib  peak_rss_mib  commit_mib  peak_commit_mib  tracked_gpu_mib  peak_gpu_mib  commit_minus_rss_mib  page_faults  band  budget_status  measured
--------
page ops (us)
adapter  page_ops  total_ms  average_us  max_us
--------
page ops by kind (us)          (omitted when no page operation ran)
adapter  op  count  total_ms  average_us  max_us
--------
bytes copied per frame
adapter  frames  total_bytes  mean_bytes  p95_bytes  peak_bytes  mib_per_frame
--------
resolution ladder (internal -> output)   (omitted when no ladder ran)
adapter  internal  output  pages  rendered_fps  presented_fps  mean_ms  p99_ms  peak_rss_mib  peak_commit_mib  cache_mode  hits  misses
--------
resolution ladder D3D12 work             (omitted when no ladder ran)
internal  gpu_path  gpu_frames  draws  px_rendered  px_upscaled  fence  checksum  present  adapter
--------
ADR 0004 arms                  (omitted when no arm ran)
arm: <arm name>
duration_s: <seconds>
hypothesis: <sentence>
rung  range_class  shape  range_mib  seconds  draws  mean_ms  p99_ms  rendered_fps  presented_fps  copies_mib  page_faults  peak_commit_mib  gpu_path  checksum  dirty_pages
note: <note>
--------
integrated vs discrete
integrated: <description>      (each line only when it has a value)
discrete:   <description>
metric  integrated  discrete  delta  ratio
note: <note>
--------
stage 4 measurement targets      (omitted when the run was not evaluated)
profile: <profile>               (each line only when it has a value)
budget_tier: <30fps|60fps>       (only when a generic budget tier was selected)
source: <where the thresholds come from>
metric  measured  value  target  status
- <metric>: <why it has no reading>   (one line per unmeasured metric)
verdict: <PASS|FAIL> - <summary>
--------
notes
- <note>
```

### 4.3 Refusals

A measurement with no `title_id` has no report to be about, and one with no
adapter measured nothing. Both writers refuse either case with
`StatusCode::InvalidArgument` and an empty output string, rather than writing a
document that reads like a clean run.

## 5. Running it

```
build/blackwall_bench                       # the three-rung ladder, 120 frames each
build/blackwall_bench --frames 600 --json out.json
build/blackwall_bench --pages 32 --title concept-destruction
build/blackwall_bench --internal-resolutions 1280x720,1920x1080,2560x1440
build/blackwall_bench --output-resolution 1920x1080 --cache-mode cold
build/blackwall_bench --arm r1-rung2-vs-rung3 --duration-s 60 --json r1.json
build/blackwall_bench --title my-title --budget-tier 30fps --require-targets
build/blackwall_bench --title my-title --budget-tier 60fps --memory-band 10to16gib
```

| Flag | Default | Meaning |
| :--- | :--- | :--- |
| `--frames N` | 120 | Recorded frames per rung |
| `--warmup N` | 4 | Frames run and discarded first |
| `--pages N` | 32 | 64 KiB pages the single-run sample range covers (1 to 512) |
| `--title ID` | `blackwall-synthetic` | The title id the report is filed under |
| `--json PATH` | none | Also write the machine-readable report |
| `--output-resolution WxH` | `1920x1080` | The one output resolution every rung presents onto |
| `--internal-resolutions LIST` | `1280x720,1920x1080,2560x1440` | Comma-separated internal render resolutions |
| `--cache-mode cold\|warm` | `warm` | Clear the translation cache before the recorded frames, or keep the warm-up's |
| `--arm NAME` | `frame-loop` | The arm to run; `frame-loop` runs the ladder, the other three run an ADR 0004 arm. An arm run skips Stage 4 by default unless `--require-targets` is passed |
| `--duration-s SEC` | 0 | Run each rung for this many seconds instead of `--frames` |
| `--present-divisor N` | 1 | One present per N rendered frames, so dropped presents can be measured |
| `--present-delay-ms MS` | 0 | Delay added before each present, so paced presents can be measured |
| `--present-swapchain` | off | Present through a DXGI swap chain on a hidden window; a host that cannot present keeps the frame's own submit and fence wait, and `present_path` says `queue-submit` |
| `--no-stage4` | off | Skip the Stage 4 verdict: the report carries no `stage4` block and no gate runs (an `--arm` run does this by default without `--require-targets`) |
| `--require-targets` | off | Count the title's thresholds as a gate: the run fails when a measured metric is outside its target. On an `--arm` run it also opts into the full Stage 4 evaluation |
| `--budget-tier ID` | none | Judge the run against the generic `30fps` or `60fps` performance budget tier instead of the title-id profile; an unknown or malformed id is refused with a named error |
| `--memory-band BAND` | none | The VRAM band (`under-4gib`, `4to6gib`, `6to10gib`, `10to16gib`, `16gib-plus`) a budget tier's three memory and copy ceilings come from when no adapter publishes dedicated VRAM; an unknown id is refused with a named error. With no band the three rows stay measured and carry no ceiling (section 6.3.2) |
| `--from-frame-log PATH` | none | Judge a run's frame log instead of running the synthetic workload (section 6.8): no adapter is opened, the log's frame periods give the frame times and both rates, and the copy, memory and ladder rows are reported unmeasured |

The exit status is `0` when the run and the gates it counted passed, `1` when the
run failed and `2` when the Stage 4 gate failed (section 6.4).

Adapters are enumerated through DXGI. The class comes from
`ClassifyXMemAdapter`, with the UMA capability and `ID3D12Device13` from a
D3D12 device created for that adapter; a device that cannot be created leaves
both conservative (not UMA, no device 13), which is the reading N4 uses.
Adapters that describe themselves identically are measured once. An arm runs on
one adapter: the first discrete one the host offers, else the first observed,
because an ADR 0004 arm compares two rungs on one host.

## 6. Stage 4 measurement targets and the measured-per-title gate

Stage 4's exit gate is **measured per title**: a number counts once every Stage 4
quantity was measured for one title on one host and filed under that title. M3
adds the targets that gate is read against, the verdict it produces, and the CI
job that runs the harness so every title run leaves a comparable report.

Nothing in this section adds a measurement. The quantities are the ones
sections 1 to 3 already produce, read from the same struct; what is new is the
statement of which of them a Stage 4 report has to carry and what a title's
numbers are compared with.

- Header: [`../include/blackwall/bench/targets.h`](../include/blackwall/bench/targets.h)
- Source: `src/bench/targets.cpp`

### 6.1 The quantities

| Metric | Unit | Direction | Read from |
| :--- | :--- | :--- | :--- |
| `frame_time_mean_ms` | `ms` | at most | `frame_time.mean_ms` |
| `frame_time_p95_ms` | `ms` | at most | `frame_time.p95_ms` |
| `frame_time_p99_ms` | `ms` | at most | `frame_time.p99_ms` |
| `rendered_fps` | `fps` | at least | `rendered.fps` |
| `presented_fps` | `fps` | at least | `presented.fps` |
| `bytes_copied_per_frame` | `bytes` | at most | `copies.bytes_per_frame_mean` |
| `peak_rss_bytes` | `bytes` | at most | `memory.peak_rss_bytes` |
| `peak_commit_bytes` | `bytes` | at most | `memory.peak_commit_bytes` |
| `ladder_rungs` | `count` | at least | the rungs the ladder ran |
| `ladder_scaled_rungs` | `count` | at least | the rungs whose internal resolution is not the output resolution |
| `gpu_time_mean_ms` | `ms` | at most | `gpu_time.mean_ms`: the mean per-frame GPU execution time |
| `gpu_time_p95_ms` | `ms` | at most | `gpu_time.p95_ms`: the nearest-rank p95 per-frame GPU execution time |

A rate is a floor and a cost is a ceiling. The direction is part of the metric
rather than of the profile, because a threshold read backwards is a gate that
passes when the run got worse.

Issue #952 adds the two GPU time rows. They are filled from a run's
`Stage4GpuTime` reading: `Stage4ReportFromFrameLog` fills it from the frame
log's `gpu_us` records (schema v3, [FRAME_LOG.md](FRAME_LOG.md)) and the
synthetic workload fills it from each recorded frame's observed GPU interval.
A frame log without `gpu_us` (v1, v2 or a v3 log written with
`BLACKWALL_FRAME_LOG_GPU_US` off) leaves both rows unmeasured with a note naming
the missing `gpu_us` records, and a workload frame that never retired on its
fence leaves them unmeasured naming the missing per-frame GPU reading; the
measured-per-title gate fails on an unmeasured row as it does for any other
missing reading. The reading never changes the frame period.

### 6.2 The two gates

**The measured-per-title gate** asks whether the report carries a reading of
every metric above. It is a fact about the run, so it always counts, and it
fails when:

- the report covers no adapter at all;
- an adapter the report covers has no reading of a metric — the note names the
  adapter, because "not measured" on its own does not say which host is missing
  the number;
- the run was a single M2 frame loop and not a ladder, in which case the two
  ladder rows have no reading.

A metric counts as measured only when **every** adapter the report covers
carries a reading, so one host's missing number is never hidden behind another
host's number.

**The targets gate** asks whether each metric is inside the title's threshold.
It is computed on every run and counts only when the caller asks for it with
`--require-targets`, because a shared CI runner is not a measurement host: what
a four-core runner proves is that the quantities were measured and reported, not
that they were fast.

Three rules keep the verdict from reading better than it is:

- the value compared with a threshold is the **worst** adapter's: the largest
  cost or the smallest rate, because a gate a fast adapter passes and a slow one
  misses has not been passed;
- a copy of zero bytes is a reading of zero, and a ladder with zero scaled rungs
  is a reading of zero; both are compared like any other sample. A run that took
  no sample at all is the unmeasured case;
- a title with no thresholds is not a pass for the targets gate. It is reported
  as measured, and `--require-targets` on it fails, because a run cannot meet
  targets that were never written;
- the memory band status is a gate input (issue #755): when the report's
  generic VRAM-band budget (section 1.5) has an overall status of `fail`, the
  run is outside its memory budget whatever the metric rows say, and
  `targets_met` is false. The band is reported and not enforced on a shared
  runner, the same as any other threshold, so `--require-targets` is what turns
  a failed band into a failed run.

### 6.3 Profiles

`DefaultStage4Targets(title_id)` returns the profile a report is judged against.
One profile is built in:

| Metric | Target for `blackwall-synthetic` |
| :--- | :--- |
| `frame_time_mean_ms` | 16.667 |
| `frame_time_p95_ms` | 25 |
| `frame_time_p99_ms` | 33.333 |
| `rendered_fps` | 60 |
| `presented_fps` | 60 |
| `bytes_copied_per_frame` | 64 MiB |
| `peak_rss_bytes` | 1024 MiB |
| `peak_commit_bytes` | 1024 MiB |
| `ladder_rungs` | 3 |
| `ladder_scaled_rungs` | 2 |
| `gpu_time_mean_ms` | 16.667 |
| `gpu_time_p95_ms` | 25 |

The numbers are the M2 recorded ladder with headroom, not the recorded peaks:
the slowest recorded rung is 107.6 rendered fps and 9.292 ms mean / 11.233 ms
p99 at 2560x1440 on WARP with 84.1 MiB observed peak commit, so a run that
halves the frame rate fails and a runner that is merely slower than the M2 host
does not. The profile's `source` string carries that reasoning into the report,
so a stored measurement says what it was judged against.

Any other title id gets the generic profile: every metric must still be
measured, no threshold is set, and the verdict says so. That is the state a new
title starts in — its numbers are collected before its targets are chosen,
because a target picked before the first measurement is a guess. Adding a title's
targets means adding one profile to `DefaultStage4Targets`, and that is a code
change with a test, not a data file.

### 6.3.1 Generic 30 fps and 60 fps performance budget tiers

Any title or package can select a shared acceptance bar instead of a per-title
profile: `--budget-tier 30fps` or `--budget-tier 60fps`. A tier is a budget
object derived from one frame-rate target, and selecting it needs neither the
`blackwall-synthetic` title id nor the synthetic three-rung ladder: an explicit
tier wins over the title-id profile, including for the synthetic id. A
malformed id (not a whole frame rate followed by `fps`) or an unknown one (for
example `45fps`) is refused with `StatusCode::InvalidArgument` and a message
naming the refused id and the two known tiers; `blackwall_bench` prints that
message and exits `1`.

| Metric | Unit | Direction | 30fps tier | 60fps tier | Rule |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `frame_time_mean_ms` | `ms` | at most | 33.333 | 16.667 | the frame budget, `1000 / tier fps` |
| `frame_time_p95_ms` | `ms` | at most | 50.000 | 25.000 | 1.5x the frame budget |
| `frame_time_p99_ms` | `ms` | at most | 66.667 | 33.333 | 2x the frame budget |
| `gpu_time_mean_ms` | `ms` | at most | 33.333 | 16.667 | the frame budget, so GPU work alone fits one frame |
| `gpu_time_p95_ms` | `ms` | at most | 50.000 | 25.000 | 1.5x the frame budget |
| `rendered_fps` | `fps` | at least | 30 | 60 | the tier fps |
| `presented_fps` | `fps` | at least | 30 | 60 | the tier fps |
| `ladder_rungs` | `count` | at least | 1 | 1 | at least one rung ran |
| `ladder_scaled_rungs` | `count` | at least | 0 | 0 | no scaled rung required |

The thresholds are `Stage4TierBudgetFor(tier)` in `targets.h`, and they reach
the report in the same `metrics[]` rows as the synthetic profile: `target` in
the metric's own unit, `at_least` for the direction and `target_met` for the
comparison. Issue #952 adds `Stage4TierBudget::gpu_time_mean_ms` and
`gpu_time_p95_ms`, the profile fields the two GPU time rows are thresholded
from. The 60fps tier shares its frame-time, GPU-time and rate ceilings with the
synthetic profile's 60 fps floor; it differs in the ladder (one rung, no scaled
rung required) and in the three memory and copy rows
(`bytes_copied_per_frame`, `peak_rss_bytes`, `peak_commit_bytes`), which carry
a ceiling only when a memory band was selected (section 6.3.2).

The verdict names the tier in `budget_tier` and in its summary
(`(profile: <title_id>, budget tier: 30fps)`), so a playability criterion can
reference the tier id and the thresholds the report already carries instead of
copying the numbers. `Stage4BudgetTierTargets(title_id, tier)` is the
programmatic entry point for a package that judges its own measurement without
the CLI.

### 6.3.2 Memory band ceilings for a tier (issue #755)

The three cost rows a tier leaves open take their ceilings from the memory
policy of a VRAM band (section 1.5), so the memory budget that the report
already computes can fail a run instead of only printing beside it.

**Selecting the band.** The band is the adapter's own band, classified from the
dedicated VRAM the report's adapters publish: the narrowest band among the
adapters that publish dedicated VRAM, because a gate the smallest card passes
and a larger one misses has not been passed. When the host publishes no
dedicated VRAM at all (zero, an integrated or software adapter), the
`--memory-band BAND` option supplies the band instead; with neither the tier
selects no band and no ceiling is invented. The five band ids are the stable
names `under-4gib`, `4to6gib`, `6to10gib`, `10to16gib` and `16gib-plus`, the
same names `gpu::VramBandName` gives; an unknown id is refused with
`StatusCode::InvalidArgument` naming the refused text and the five names, and
`blackwall_bench` exits `1`. `--memory-band` applies to a budget tier only and
is ignored without one, because the synthetic profile keeps its own ceilings.

| Metric | Unit | Direction | 6to10gib ceiling (one band) | Where it comes from |
| :--- | :--- | :--- | :--- | :--- |
| `bytes_copied_per_frame` | `bytes` | at most | 4 GiB | the band's tracked GPU ceiling |
| `peak_rss_bytes` | `bytes` | at most | 4 GiB | the band's RSS ceiling |
| `peak_commit_bytes` | `bytes` | at most | 6 GiB | the band's commit ceiling |

The ceilings per band are the three limits `MemoryBudgetPolicyForBand` sets
(`rss_limit_bytes`, `commit_limit_bytes`, `gpu_limit_bytes`): the copy row takes
the tracked GPU ceiling, the two process-memory rows their own ceilings. They
reach the report in the same `metrics[]` rows as every other threshold
(`has_target`, `target`, `at_least`, `target_met`), and the verdict carries the
band id in `memory_band` and in its summary
(`(profile: <title_id>, budget tier: 60fps, memory band: 6to10gib)`).
`Stage4TierBudgetFor(tier, band)` and `Stage4BudgetTierTargets(title_id, tier,
band)` are the programmatic forms; the one-argument and two-argument forms
select no band, so the three rows stay measured and unthresholded.

**The no-band case.** A tier with no band still measures
`bytes_copied_per_frame`, `peak_rss_bytes` and `peak_commit_bytes` and carries
no ceiling for them: the rows report `has_target` false and the verdict reports
`memory_band` empty. That is the old tier behaviour, unchanged, and it is what
a host that publishes no VRAM gets when no `--memory-band` is given.

**The band status as a gate input.** The generic VRAM-band budget of section
1.5 is evaluated against the same band: an adapter that publishes dedicated
VRAM keeps its own band, and an adapter that publishes none is judged at the
selected band (or at the lowest band when no band was selected, as before).
When the overall band status is `fail` the targets gate cannot be met:
`targets_met` is false even if all twelve metric rows are inside their ceilings,
which is how a tracked GPU allocation over the band ceiling fails a run that
its memory rows do not catch. The summary and the failure text name the band
and the failing readings (`memory band 6to10gib status is fail (gpu)`).

### 6.4 The verdict in the report

The verdict travels in the same document as the numbers it was taken from: a
`stage4` object in the JSON report and a `stage 4 measurement targets` section in
the readable one. A run that passed `--no-stage4` carries neither, rather than a
block that reads like a pass.

The `stage4` object:

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `profile` | string | The profile's title id |
| `budget_tier` | string | The generic budget tier the thresholds came from, `30fps` or `60fps`, or empty when the profile was selected by title id alone |
| `memory_band` | string | Issue #755: the VRAM memory band a tier's three memory and copy ceilings came from, `under-4gib` to `16gib-plus`, or empty when no band was selected |
| `source` | string | Where the thresholds come from, in one sentence |
| `measured_per_title` | bool | The first gate |
| `targets_met` | bool | The second gate as computed; false when a measured metric is outside its target, when no threshold is set, or when the memory band status is fail |
| `targets_enforced` | bool | Whether the second gate counted on this run |
| `summary` | string | What the two gates concluded, in one sentence |
| `metrics` | array of object | One entry per metric, in the order of section 6.1 |
| `memory_budget` | object | The generic VRAM-band budget of section 1.5: `band`, evaluated current-or-peak `rss_bytes`, `commit_bytes`, `tracked_gpu_bytes`, the three ceilings (`rss_limit_bytes`, `commit_limit_bytes`, `gpu_limit_bytes`), `rss_status`, `commit_status`, `gpu_status` and overall `status`. Present when any adapter's memory was measured |

Each `metrics[]` entry carries `metric`, `unit`, `measured`, `value` (only when
measured, because a zero would read as a reading of zero), `has_target`,
`target`, `at_least`, `target_met` (the last three only when a target exists) and
`note`, which says why a metric has no reading.

A real run whose ladder had two rungs instead of three (`--internal-resolutions
1280x720,1920x1080`), with the middle rows elided:

```
stage 4 measurement targets
profile: blackwall-synthetic
source: The harness's own frame loop against the M2 recorded ladder ...
metric                  measured  value      target     status
----------------------------------------------------------------
frame_time_mean_ms      yes        8.484 ms  16.667 ms  met
...
ladder_rungs            yes               2          3  missed
ladder_scaled_rungs     yes               1          2  missed
verdict: PASS - measured per title: PASS; targets: FAIL - 2 metric(s) outside target
         (ladder_rungs, ladder_scaled_rungs), not enforced on this run
         (profile: blackwall-synthetic)
```

`blackwall_bench`'s exit status follows the gates: `0` the run and the gates it
counted passed, `1` the run itself failed, `2` the Stage 4 gate failed. The
report is written before the status is returned, so a failed gate still leaves
the numbers it failed on.

### 6.5 CI

`.github/workflows/ci.yml` runs the harness three times per build on a Windows
runner and keeps each report as the job's artifact (issue #656):

```
cmake --build build --target blackwall_bench
./build/blackwall_bench.exe --title blackwall-synthetic --frames 60 --json stage4-bench.json
./build/blackwall_bench.exe --title blackwall-synthetic --frames 60 --cache-mode cold --json stage4-bench-cold.json
./build/blackwall_bench.exe --title blackwall-synthetic --frames 60 --budget-tier 30fps --json stage4-bench-30fps.json
```

The default warm run writes `stage4-bench.json`, the cold translation cache run
writes `stage4-bench-cold.json` and the generic 30 fps tier run writes
`stage4-bench-30fps.json`. Each report is uploaded as its own artifact
(`stage4-bench-report`, `stage4-bench-cold-report`,
`stage4-bench-30fps-report`) even when a gate step fails, so the report that
explains a failure is never lost. The cold run exercises the first-run path
every new user sees: the translation cache and the synthetic shader and PSO
caches are cleared before the recorded frames, so the first recorded frame
misses and the rest hit. Issue #841 adds a warm-cache coverage step to the same
job: it materialises the synthetic warm cache book from
`tests/fixtures/warm-cache/` into `stage4-warm-cache/`, runs
`blackwall prepare-shaders stage4-warm-cache --verify --coverage-json
warm-cache-coverage.json`, gates the coverage JSON with
`python tools/stage4_perf_gate.py --coverage-json warm-cache-coverage.json`
(recorded states all hit, and the `hotset_coverage` member reaches the
baseline's 75% floor: 3 of 4 drawn states covered), and uploads the document as
the `stage4-warm-cache-coverage` artifact. The 30 fps run
selects the tier with `--budget-tier 30fps`; its thresholds are reported and not
enforced on the shared runner, matching the split described below, and the gate
asserts only that the verdict names the tier and reports all twelve Stage 4
metrics. Passing `--require-targets` on that run stays a quiet-host exercise.

Issue #887 wraps each of the three bench runs and its gate in
`tools/stage4_bench_retry.py`: one attempt runs the bench plus
`tools/stage4_perf_gate.py` on its report, a failing attempt is followed by a
fresh bench run, up to 3 attempts total, and the first attempt whose gate exits
0 is accepted. Thresholds, tolerances and the baseline are unchanged, so a
deterministic regression still fails all three attempts. Each attempt writes
the same report file, so the uploaded artifact is the accepted attempt or the
last attempt when all fail, and every attempt's report path, verdict and
failing gate lines are in the job log.

**Cross-build report diff (issue #1159).** After the three bench runs, the job
fetches the `stage4-bench-report` artifact of the newest successful `ci.yml`
run on `main` that still carries one (at most the last 30 successful main runs
are tried) into `stage4-reference/`. It then runs
`python tools/stage4_ci_report_diff.py --after stage4-bench.json --reference
stage4-reference/stage4-bench.json --fallback tests/fixtures/stage4/reference.json
--min-tolerance-pct 90 --json stage4-bench-diff.json --markdown
stage4-bench-diff.md`. The wrapper passes the pair to
`tools/stage4_report_diff.py` (section 6.9); a regressed row fails the step, and
the `stage4-bench-diff` artifact keeps the JSON and Markdown diffs even when the
step failed. The `--min-tolerance-pct 90` floor is the shared-runner noise band
recorded in section 6.9: the first run of this step on `windows-latest`
measured the main reference at 11.291 ms mean and 88.566 rendered fps against
16.862 ms and 59.304 fps on the branch, a 49 percent spread that the table's 5
percent default would fail on every noisy run. When the fetched report and the
checked-in fixture are both absent, the step prints one named skip line
(`stage4-ci-report-diff: SKIP - no retained reference report`) and exits 0
instead of passing silently.

**Frame-log Stage 4 gate (issue #951).** After the frame-log comparison gate,
the same job judges the probe log through the Stage 4 bridge:
`./build/blackwall_bench.exe --from-frame-log frame-log-probe.log --budget-tier
60fps --json stage4-frame-log.json`. A frame-log report leaves the five rows it
cannot measure unmeasured (section 6.8), so `blackwall_bench` exits `2` on its
measured-per-title gate while still writing the report; the step accepts exit
`0` or `2` and stops on any other status. It then runs `python
tools/stage4_perf_gate.py --report stage4-frame-log.json --baseline
tools/stage4_baseline.json --expect-budget-tier 60fps` and uploads
`stage4-frame-log.json` beside the probe log as the `stage4-frame-log-report`
artifact even when the gate fails. The frame-log comparison gate above is
unchanged beside this step.

The job gates the measured-per-title gate and reports the thresholds without
enforcing them, which is the division section 6.2 describes, and then runs the
runner-class regression gate (`tools/stage4_perf_gate.py` against
`tools/stage4_baseline.json`) on each of the three reports, which enforces the
runner-class baseline of section 6.6 on the shared `windows-latest` runner. The
gate also validates the translation cache counts each report carries (a warm
run reports more hits than misses and the warm hits floor, a cold run reports at
least the cold misses floor) and, for the 30 fps report, asserts that the
verdict names the tier and reports every metric. The first run of the job is
the case that split exists for: on a two-vCPU `windows-latest` runner with the
Microsoft Basic Render Driver and 8 GiB of RAM, all twelve metrics had a reading
and the thresholds did not - 28.2 rendered fps against the 60 fps floor, 35.4 ms
mean and 68.8 ms p99 frame time. The gate the job enforces passed, because the
runner measured what Stage 4 asks for; the gate it reports did not, because a
shared two-core software rasterizer is not the host the profile was written for.
Neither number is a claim about a title. The uploaded
`stage4-bench.json` is the comparable report: the same schema, the same metric
names and the same profile string as every other run, so two of them differ by
their numbers and not by their shape. The verdict also names what the runner
could not measure — an adapter it did not see, a memory counter the host does not
publish — in the same document as the numbers.

### 6.6 The CI regression gate and baseline

`tools/stage4_perf_gate.py` compares a Stage 4 JSON report against the stored
baseline in `tools/stage4_baseline.json`. It is the last step of the
`stage4-bench` CI job: after `blackwall_bench.exe --json stage4-bench.json`
writes the report, the gate reads it, validates the required fields
(`schema`, `title_id`, `adapters[]` with `frame_time.mean_ms` and
`frame_time.p99_ms` on every adapter), and compares the mean and p99 frame
times against the baseline targets using the documented tolerances.

The baseline carries a list of host classes (`host_classes`, issue #842), each
row keyed by an adapter description pattern plus its cpu and ram class, with
its own metric ceilings, tolerances and cache floors. A baseline without that
list is the legacy single-object shape and is still accepted: it uses the
top-level `metrics` object and its optional `cache` block keyed by the top-level
`host_class`. The shipped baseline file (`tools/stage4_baseline.json`) carries
one `host_classes` row for the shared CI runner class beside the measured host
details in its `source` field, so a ceiling is never read without the host it
was measured on:

- class row fields: `name` (the row's identifier, printed by the gate),
  `adapter_pattern` (case-insensitive whole-string shell glob over each
  `adapters[].description`), `cpu_count`, `ram_class`, `metrics` and optional
  `cache`
- the shipped class row: `name` `windows-latest / Microsoft Basic Render
  Driver`, `adapter_pattern` `Microsoft Basic Render Driver*`, `cpu_count` `2`,
  `ram_class` `8 GiB`
- `frame_time_mean_ms`: target `27.0` ms (ceiling), tolerance `50%`
- `frame_time_p99_ms`: target `45.0` ms (ceiling), tolerance `75%`
- per-class `cache` block: `warm_hits_floor` `1` (warm hits floor) and
  `cold_misses_floor` `1` (cold misses floor)

**Host class selection (issue #842).** The gate reads the report's adapter
rows and selects the baseline host class whose `adapter_pattern` glob matches
every `adapters[].description` in the report (case-insensitive whole-string
match). Each class row carries its own metric targets, tolerances and cache
floors, and only the selected row's ceilings and floors are compared. When
several patterns match, a row whose `cpu_count` and `ram_class` agree with the
report's `host` description breaks the tie (the report's `host` line of the
form `windows / <n> logical cpus / <m> MiB ram` is parsed when present); any
remaining tie goes to the first matching row in baseline order. When no class
matches, the gate compares the report against no ceiling at all: it exits with
the distinct non-zero status `3` and a `NO-HOST-CLASS` message listing the
known class names. The selected class is printed on the `selected host class:`
line of the delta output, and `--json-summary PATH` writes the
`blackwall.stage4-gate-summary/1` document carrying `host_class`, the pattern,
the cpu/ram class, the verdict and the lines. A legacy single-object baseline
performs no selection and prints its legacy label instead. The three CI reports
of section 6.5 name the `Microsoft Basic Render Driver` adapter, which matches
the shipped runner class row.

**Translation cache counts (issue #656).** When an adapter carries a `cache`
block the gate reads `hits`, `misses` and `entries`. A warm run (`cache_mode`
`warm`) must report more hits than misses and at least `warm_hits_floor` hits;
a cold run (`cache_mode` `cold`) must report at least `cold_misses_floor`
misses; a declared `cache_mode` whose counts break that mode's rule fails, and a
report with no declared `cache_mode` is judged as warm when it has no misses
and as cold otherwise. Issue #841 applies the same rules, under the same
`warm_hits_floor` and `cold_misses_floor`, to the additive `shader_cache` and
`pso_cache` sub-objects when they are present: a warm report must have more
hits than misses and reach the warm hits floor in each sub-object, and a cold
report must reach the cold misses floor in each, so a cold report whose
`shader_cache` reports zero misses fails. A missing `cache` block, or an older
`cache` block without the two sub-objects, is tolerated so older reports keep
passing. In the `host_classes` shape the cache floors live in the selected
class row's `cache` object (an older top-level `cache` keyed by the class
`name` still resolves); in the legacy shape the top-level `cache` block is
keyed by `host_class`; a baseline without one uses floor 1 for each.

**Warm-cache coverage floor (issue #841).** With `--coverage-json PATH` the
gate reads a `blackwall.warm-cache-coverage/1` document instead of a bench
report. It requires `recorded_states` above zero, `hit_count` above zero and
`hit_count + miss_count + corrupt_count == recorded_states`, requires the
`hotset_coverage` member (`blackwall.warm-cache-hotset-coverage/1`, with
`covered_drawn_states + uncovered_drawn_states == drawn_states` and a matching
percentage), and requires its `coverage_pct` to reach the baseline's additive
`warm_cache.hotset_floor_pct` (75 in the shipped baseline). A baseline without
the `warm_cache` block uses the same 75% default. The counts are
deterministic for the harness frame loop: on the recorded `--frames 60 --warmup
4` run the warm path reports hits 60, misses 0, entries 1 and the cold path
hits 59, misses 1, entries 1, and that spread is recorded in the baseline
`source` beside the frame-time spread. The floors are 1 so they reject a warm
report with zero cache hits and a cold report with no translation without
pinning the recorded frame count.

**Frame-log reports (issue #951).** The gate recognises a report built from a
run frame log by two markers: every `adapters[]` row carries `source =
frame_log`, and the report carries a report-level source marker (`arms` names
`frame-log`, or a top-level `source` field carries `frame_log`). A harness
report carries `source = workload` and no such marker, so it never takes this
path. A frame-log adapter row carries an empty `cache_mode` and a zero `cache`
block because no translation cache was exercised; the gate accepts the empty
`cache_mode` as undeclared, skips the cache counts for a frame-log row as not
applicable, and still refuses an empty `cache_mode` on a harness row. A
frame-log report is judged by the baseline's `frame_log` profile instead
of by adapter pattern host-class selection, because its one adapter row is
described as `frame log` and names no host adapter. The shipped profile carries
the two frame-time rows with the same ceilings and tolerances as the runner
class row (`frame_time_mean_ms` target `27.0` ms at `50%`, `frame_time_p99_ms`
target `45.0` ms at `75%`) and both rate rows as floors (`rendered_fps` and
`presented_fps` target `60.0` fps at `50%`, a 30 fps floor). A cost regresses
above `target * (1 + tolerance / 100)` and a rate regresses below `target * (1
- tolerance / 100)`, the mirror rule of section 6.1; the gate prints both
frame-time rows and both rate rows with the same value, target, tolerance,
status and delta form it prints for a harness row.

A frame log carries no copy traffic, no process memory and no resolution ladder,
so the five rows `bytes_copied_per_frame`, `peak_rss_bytes`,
`peak_commit_bytes`, `ladder_rungs` and `ladder_scaled_rungs` are reported
unmeasured in the report. In the tier assertion the gate treats those five rows
as not applicable to a frame-log report and prints one line naming them with
the reason `the frame log carries no copy traffic, no process memory and no
resolution ladder`; it also accepts a `measured_per_title` of false with the
same printed reason, because those five unmeasured rows are what fail that
gate. Every other row (the two frame-time rows, both rate rows and the two GPU
time rows when the report carries them) must still be measured and carry a
value, and a missing metric row still fails. A harness report keeps its full
strictness: an unmeasured row fails the tier assertion with the `unmeasured
metrics:` line and `measured_per_title` must be true.

**Budget tier assertion.** With `--expect-budget-tier 30fps` the gate also
reads the report's `stage4` verdict and asserts that `budget_tier` names the
tier, that `measured_per_title` is true and that every Stage 4 metric (the
twelve names in section 6.1) has a `measured` reading with a value. It does not turn
the tier thresholds into a gate; that stays `--require-targets` on a quiet
host. The 30 fps CI invocation runs the gate with this assertion.

**Memory band input (issue #755).** The gate always reads the report's stage4
memory band fields when they are present (a report without a `stage4` block or
without a `memory_budget` block is tolerated so older reports keep passing).
The baseline `memory_bands` table is the fixture the checks read: the five band
ids, each with the three ceiling keys of the band's memory policy
(`rss_limit_bytes`, `commit_limit_bytes`, `gpu_limit_bytes`), the same numbers
section 1.5 documents. The gate checks three things: the
`stage4.memory_budget` block's `band` is one of the five and its three limits
equal that band's table entry; when `stage4.memory_band` names a band, the
three rows `bytes_copied_per_frame` (`gpu_limit_bytes`), `peak_rss_bytes`
(`rss_limit_bytes`) and `peak_commit_bytes` (`commit_limit_bytes`) are measured
and carry targets equal to that band's ceilings, while a report whose
`memory_band` is empty (a tier with no band) is left with the three rows
measured and unthresholded; and a `memory_budget.status` of `fail` requires
`stage4.targets_met` to be false. A mismatch fails the gate with a line naming
the band, the row or the limit that disagreed.

A cost regresses when it rises above `target * (1 + tolerance / 100)`. The
check runs on every adapter the report covers: a gate a fast adapter passes
and a slow one misses has not been passed (section 6.2). It prints plain-text
deltas (`value target tolerance status delta`) and exits non-zero on a
regression or a malformed report, so a broken or silently-empty report fails
the job instead of passing as "no numbers to compare".

The tolerance is a **hidden-regression margin**, stated plainly: it covers the
measured spread on the host named in `host_class` (2 vCPU / 8 GiB RAM,
Microsoft Basic Render Driver WARP: `frame_time_mean_ms` 18.923-35.4 ms,
`frame_time_p99_ms` 24.912-68.8 ms) plus normal CI VM jitter. It is not a
claim that every real regression still fails — a real regression smaller than
the measured spread can hide inside the tolerance on this shared runner. The
gate enforces the ceiling on the runner-class host; a real regression only
fails once it rises above `target * (1 + tolerance / 100)`.

**Hardware host-class baseline (issue #743).** The manual `live-gpu-windows`
lane (runner labels `[self-hosted, windows, x64, gpu]`) is the first job that
runs the Stage 4 benchmark on a hardware adapter. It
builds `blackwall`, `blackwall_bench` and `default_boot_probe` with
`cmake --build build --target blackwall blackwall_bench default_boot_probe`,
records the doctor JSON (`live-gpu-adapter.json`), runs the gpu label set, then
runs `blackwall_bench.exe --present-swapchain --budget-tier 30fps
--require-targets --json stage4-hw-30fps.json` on the hardware adapter. The
frame log writer lives in the runner's present path, so the lane arms it on a
probe boot on the hardware adapter (`blackwall.exe boot
./build/packages/default_boot_probe --gpu --frames 120` with
`BLACKWALL_FRAME_LOG=1` and `BLACKWALL_FRAME_LOG_PATH=stage4-hw-frame-log.log`),
the same switches the `build-and-test` probe uses under WARP. The report, the
frame log, the doctor JSON, the benchmark and gate logs, the gate summary and
the gpu CTest XML and log are uploaded as the `live-gpu-windows-evidence`
artifact with `if: always()`. The lane then runs the gate against the shipped
`tools/stage4_baseline.json` with `--expect-budget-tier 30fps --report-only`.
The shipped WARP `host_classes` row is never lowered or widened for the
hardware lane: a hardware host class is a new additive row (or a separate
baseline file passed with `--baseline`) whose ceilings, tolerances, cache
floors and `source` spread come from a recorded hardware run. Until such a run
is recorded the gate runs `--report-only`: it prints the verdict lines and the
`stage4-perf-gate: REPORT-ONLY` banner, says the thresholds are reported and
not enforced, exits 0 on a failing verdict or a `NO-HOST-CLASS` report, and
still exits 1 on a malformed report or baseline. Recording the class is one
PR: add the row with its measured spread in `source`, confirm a fresh hardware
report selects and passes it, and drop `--report-only` from the lane step in
the same PR.

**Updating the baseline.** The baseline is checked in with the tree. To raise
a ceiling because the host the profile was written for genuinely changed, edit
the matching `host_classes` row of `tools/stage4_baseline.json` (target and
tolerance together, keeping `adapter_pattern`, `cpu_count` and `ram_class`
matching the host the new number was measured on; give a genuinely new host
class its own row rather than widening an existing pattern until it swallows a
foreign adapter), re-run
`python tools/stage4_perf_gate.py --report stage4-bench.json --baseline
tools/stage4_baseline.json` against a fresh report to confirm that report
selects the row and passes, and commit both files in the same PR as the change
that justifies the new number. Never lower a target to make an existing report
pass: that hides a regression behind a moved goalpost. Never add or widen a
pattern to make a foreign report pass: add its own class row with ceilings
measured on that class. Record the measured spread (min-max of each metric
across repeated runs) and the host in the baseline's `source` field so the next
reviewer can see the evidence the ceiling stands on. The per-class `cache`
floors follow the same rule: edit them with the class row and record the
measured cache counts in `source`, and never lower a floor to let a zero-hit
warm report or a zero-miss cold report pass. The additive `memory_bands` table
follows the memory policy of section 1.5: change it in the same PR as the
policy change it mirrors and name both in the commit, never move a band
ceiling to make a report pass.

### 6.7 The playability acceptance bar

Stage 4's playability acceptance criteria ([TITLE_BRINGUP.md](TITLE_BRINGUP.md)
section 9, issue #562) judge a title run at one of the two generic performance
budget tiers, `30fps` or `60fps`, defined in section 6.3.1 (issue #567, merged as
PR #596). The criteria reference the tier ids and their nominal rates and do not
restate the tier thresholds. The run evidence verifier `blackwall_playability_verify`
and the `blackwall.playability.evidence/1` record it reads are documented in
[TITLE_BRINGUP.md](TITLE_BRINGUP.md) section 10. The record's `memory` object can
carry the generic VRAM-band budget fields of section 1.5, the current and peak
RSS, commit and tracked GPU bytes, and the long-run growth object; the
`memory_headroom` criterion keeps reading `peak_commit_bytes` against the run's
explicit `budget_bytes`. The optional `pacing` object may also carry
`gpu_p95_us`: when present, `frame_pacing` compares it against the selected
tier's `gpu_time_p95_ms` ceiling in microseconds, and a record without it keeps
its earlier verdict.

### 6.8 Judging a run frame log

A real run's only frame telemetry is its frame log (docs/FRAME_LOG.md), so
`blackwall_bench --from-frame-log PATH` skips the synthetic workload and
adapter enumeration and builds the same report from the log's records
(issue #650). `Stage4ReportFromFrameLog(samples, title_id, targets,
enforce_targets)` in `targets.h` is the programmatic entry point:

- The frame periods (`cpu_us + gpu_wait_us`) give `frame_time_mean_ms`,
  `frame_time_p95_ms` and `frame_time_p99_ms` through `SummarizeFramePeriods`,
  the same rule the log's own session summary uses, so the two agree. The
  frame-time row also carries the smallest period (`min_ms`), the
  nearest-rank median (`p50_ms`) and the population deviation about the mean
  (`stddev_ms`), the same rules a harness row uses, so no frame-time field is
  left at zero for a log that has records.
- A record carries durations and no wall-clock timestamp, so the log's time
  span is the sum of those periods: `rendered_fps` is the record count over
  that span and `presented_fps` the records without the `dropped` flag over
  it. A gap in the frame ids and a dropped flag both still count their record.
- The log carries no copy traffic, no process memory and no resolution ladder,
  so `bytes_copied_per_frame`, `peak_rss_bytes`, `peak_commit_bytes`,
  `ladder_rungs` and `ladder_scaled_rungs` are reported unmeasured with a
  reason naming the frame log, and the measured-per-title gate fails on them.
- Issue #952: when the log's records carry `gpu_us`, `gpu_time_mean_ms` and
  `gpu_time_p95_ms` are filled from those records (the same mean and p95 the
  `gpu_time` field carries); a log without `gpu_us` leaves both rows unmeasured
  with a reason naming the missing `gpu_us` records.
- The adapter row is marked `source = frame_log` (JSON, beside `cache_mode`)
  and a harness run is marked `workload`, so a stored report says where its
  numbers came from. That adapter `source` beside the report-level source
  marker (`arms` names `frame-log`, or a top-level `source` field) is what
  `tools/stage4_perf_gate.py` recognises as a frame-log report (issue #951,
  section 6.6): the gate then judges the frame-time rows and both rate rows
  against the baseline's `frame_log` profile and treats the five rows the log
  cannot measure as not applicable with a printed reason instead of a failure.
  A frame log opens no adapter and stages nothing, so the
  adapter row's transport fields stay at their zero values and are not
  measurements: the `output_resolution` pair, `rendered_coalesced_presents`,
  `rendered_paced_presents`, `presented_coalesced_presents`,
  `presented_paced_presents`, the `cache`, `copies`, `page_ops` and `memory`
  objects and the empty `rungs` array.

The verdict is the same `stage4` block: `--title ID` files the report under a
title id (else the generic `frame-log` id), `--budget-tier 30fps|60fps`
judges against that tier (section 6.3.1) and `--require-targets` enforces its
thresholds (section 6.2). Because the unmeasured rows always fail the
measured-per-title gate, a frame-log run without `--no-stage4` exits `2`, a
missing or malformed log or a usage error exits `1`, and `--no-stage4` writes
the report without a verdict and exits `0`. The JSON and readable forms are
the ones of sections 2 and 4. `test_frame_log_report` covers the derived
numbers, the unmeasured reasons, both tiers and the CLI.

### 6.9 Cross-build report diff

A stored report is judged against fixed ceilings (section 6.6), so a 5 percent
slowdown against the previous accepted build can pass the gate silently.
`tools/stage4_report_diff.py` (issue #1116) compares two stored Stage 4 JSON
reports and gives every metric row an absolute delta, a percent delta and a
verdict. It is a standard-library, device-free tool and changes no production
code:

    python tools/stage4_report_diff.py --before OLD.json --after NEW.json \
        [--baseline tools/stage4_baseline.json] \
        [--json diff.json] [--markdown diff.md]

Both reports pass the performance gate's own `validate_report` rules (`schema`,
`title_id`, `adapters[]` with `frame_time.mean_ms` and `frame_time.p99_ms`).
A pair whose `title_id` differs is refused with exit status 1, and so is a pair
whose adapter lists differ. A pair whose adapters select different host classes
(or match no baseline host class) is refused with exit status 3, the gate's
documented cross-class refusal. The tool exits 1 when any row regresses and 0
when no row does.

The compared rows are the frame-time rows (`frame_time_mean_ms`,
`frame_time_p95_ms`, `frame_time_p99_ms`), both rate rows (`rendered_fps`,
`presented_fps`), the two GPU-time rows (`gpu_time_mean_ms`,
`gpu_time_p95_ms`), the adapter cache rows (`cache_hits`, `cache_misses`,
`cache_entries` and the additive `shader_cache` and `pso_cache` hit, miss and
entry rows when the reports carry them), and the report-level Stage 4 memory
and copy rows (`bytes_copied_per_frame`, `peak_rss_bytes`, `peak_commit_bytes`,
`ladder_rungs`, `ladder_scaled_rungs`) from the `stage4.metrics` values. The
frame-time, rate, GPU-time and cache rows are compared once per adapter; the
memory and copy rows are report-level and compared once per report.

The verdict comes from the tolerance table under the baseline's `report_diff`
block (issue #1116, validated by `stage4_perf_gate.load_report_diff_table`),
not from the gate ceilings: the table is a run-to-run noise band. Each row
names a `tolerance_pct` and a `direction`. An `at_most` cost row (frame times,
GPU time, copy traffic, memory, ladder) is regressed when the percent delta
rises above the tolerance and improved when it falls below negative tolerance.
An `at_least` row (the rates and the cache hit rows) is regressed when the
percent delta falls below negative tolerance and improved when it rises above
the tolerance. A delta inside the band is within noise. A metric with no
tolerance entry (the cache entry counts) is informational and is never
reported as regressed, and so is a row present in only one report or a row
whose reference value is zero, because a percent delta has no basis there. The
shipped table uses a 5 percent band for every listed metric and is the one
place to change it; a change records the runs it was measured on in the
baseline's `report_diff.source` field.

The JSON document (`blackwall.stage4-report-diff/1`) and the Markdown table are
byte-deterministic for the same reports and baseline: rows come in the fixed
order above and no input path, run time or host detail is written.
`tests/test_stage4_report_diff.py` covers identical reports (zero regressed
rows), the slower p95 fixture, a regressed memory row, an improved row,
within-noise rows, a row with no tolerance entry, a zero reference value, a
one-sided row, title id and host class refusals, malformed reports and
byte-deterministic output.

**CI wiring and reference retention (issue #1159).** The `stage4-bench` job
runs the diff against a retained reference report (section 6.5) through
`tools/stage4_ci_report_diff.py`. The reference is the `stage4-bench-report`
artifact of the newest successful `ci.yml` run on `main` whose artifact has not
expired, fetched with the workflow token into `stage4-reference/`. Artifacts
stay available for the repository's Actions artifact retention (90 days by
default), so the job selects the newest successful main run that still carries
one rather than assuming a single retained file, and the main bench report is
re-uploaded on every successful main run to keep that window full. When no such
artifact exists (an expired artifact, a branch with no successful main run, or
a restricted token) the checked-in reference fixture
`tests/fixtures/stage4/reference.json` is the fallback, and when neither is
readable the wrapper prints the named skip line `stage4-ci-report-diff: SKIP -
no retained reference report` and exits 0. The tolerance table and the host
class selection apply to the pair unchanged, so a reference from another host
class is refused instead of compared. The diff tool gains the additive opt-in
`--min-tolerance-pct FLOOR` option (default off, the table unchanged), which
raises every entry's tolerance to at least the floor. The CI step passes
`--min-tolerance-pct 90` because the first wired run measured a 49 percent
spread on the same `windows-latest` runner class (frame_time_mean_ms 11.291 to
16.862, rendered_fps 88.566 to 59.304): the 5 percent default is a hardware
measurement band, not a shared-runner band, and the ceiling gate of section 6.6
still enforces the absolute limits while the diff catches a row that roughly
doubles against the last accepted main build. A synthetic regressed pair fails
the step (exit 1) and an identical pair exits 0; `tests/test_tools_gates.py`
pins the workflow steps, the tolerance floor, the skip line and both outcomes,
and `tests/fixtures/stage4/` holds the reference and regressed fixtures.

## 7. What this does not prove

- **No title ran.** The frame loop is synthetic: it measures the allocator, the
  page store and the rung policy, not a game's frame. It takes reserve, commit,
  unmap and release; page map and scatter costs are exercised by
  `test_xmem_mapping`, not by this workload.
- **No present reached a display in a default run.** Every arm frame and every
  ladder rung records a command list, submits it and waits on its fence, and a
  ladder rung's internal render, upscale and output readback are real D3D12 work
  (section 1.3). What the presented counter cannot prove by itself is a present
  to a display: it times the presents the harness issues, and those go through a
  real `IDXGISwapChain::Present` on a hidden window only when the run asks for
  `--present-swapchain` on a host that can present. Without it `present_path`
  reads `queue-submit` and a present is the frame's own submit and fence wait,
  which is the default because a session with no display would otherwise lose its
  GPU numbers to a refused present.
- **The copied bytes are the harness's own, not a title's.** `copies` counts the
  page store's memcpy of the range and `gpu.bytes_copied` counts the D3D12 copy
  commands a path issued; neither is a game's upload or sampling traffic.
- **The three ADR 0004 arms have no 60 s result yet** (section 3), so R1, R2,
  R3 and R5 keep the evidence level ADR 0004 gives them. The arms run, but a
  smoke run is not the measurement.
- **The translation cache is the harness's own.** It holds ADR 0004 rung
  decisions, not shader or PSO blobs; a cold and a warm run differ in how many
  rung decisions are reused, which is what the counts report. The additive
  `shader_cache` and `pso_cache` sub-objects are also the harness's own: they
  count lookups over the synthetic four-blob shader set and its four PSO
  states, not a title's translated shader or driver PSO blobs. The CI coverage
  step checks the synthetic warm cache book fixture, not a retail cache.
- **A rung's range is clamped.** A resolution ladder rung above 32 MiB of
  target bytes is clamped to `kMaxBenchPages`, so the largest rungs of a ladder
  can share a range size at the ceiling. The ladder stops describing a larger
  target once it hits the clamp.
- **Cross-build tracking is a reference diff, not a proof.** The CI job of
  section 6.5 now runs `tools/stage4_report_diff.py` (section 6.9) between the
  report it just wrote and the newest successful main `stage4-bench-report`
  artifact, falling back to `tests/fixtures/stage4/reference.json` and printing
  a named skip line when neither is readable. The comparison is only as good as
  that reference: the artifact expires after the Actions retention window, a
  shared runner's own run-to-run spread (measured at 49 percent on the first
  wired run) is far wider than the table's 5 percent default, which is why the
  CI step applies a 90 percent floor and only catches a near doubling, and the
  diff compares one report pair for one title, so a pass is not a hardware
  measurement or a claim about a title.
- **The thresholds are a locator, not a claim.** The one built-in profile is
  written with headroom over the M2 recorded ladder, so it catches a run that
  halved, not a run that regressed by a few percent; and it is not enforced on a
  shared runner at all (section 6.2).
- **A real title has no measured profile yet.** Any title id other than
  `blackwall-synthetic` gets either the generic no-threshold profile or, with
  `--budget-tier 30fps` or `--budget-tier 60fps`, a generic budget tier. A tier
  is a shared acceptance bar derived from its frame rate, not a measurement of
  that title: no title ran, so a tier verdict says the harness's frame loop met
  the tier on this host, not that a title does.
- **The verdict judges the harness, not a game.** A `stage4` block that passes
  says the Stage 4 quantities were measured and inside this title's targets on
  this host. It says nothing about a title's frame, because no title ran.
- **One number per percentile.** Nearest-rank is not interpolated, so p99 of
  twenty frames is the largest of twenty and says less than it looks like it
  says. A run worth quoting uses hundreds of frames.

- **The baseline is host-keyed, not title-truth.** `tools/stage4_baseline.json`
  carries a `host_classes` list keyed by adapter description pattern plus cpu
  and ram class beside the ceilings (a legacy single-object baseline is still
  accepted), and the gate rejects a report or baseline whose `schema` or
  `title_id` is wrong, missing or null. A report whose adapter rows match no
  baseline host class is refused with exit status 3 instead of being judged
  against a foreign class ceiling. It also rejects `null`, string and
  boolean readings, `-Infinity` readings, and huge finite readings, so a
  malformed report fails the job instead of being compared against a ceiling it
  was never measured on.

## 8. The frame capture tool

`blackwall_frame_capture` (issue `#90`) lives beside `blackwall_bench` and is not
part of the M1/M2 measurement: it records a frame's D3D12.X calls at the COM
boundary and replays the capture offline, which is the other half of a
rendering regression — where `blackwall_bench` measures the runner's own frame
loop, the capture tool says what one frame's command stream did. Its own
document is [FRAME_CAPTURE_REPLAY.md](FRAME_CAPTURE_REPLAY.md); the per-command
cost it prints is the wall time of the reference interpreter on this host and
compares a frame's commands with each other, never with the console.
