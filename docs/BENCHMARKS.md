# Benchmarks (M1 and M2)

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
| Resolution ladder | One synthetic run per internal render resolution, each presented onto the one output resolution | `rungs[]` |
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

### 1.3 Internal render resolutions

A run steps through a ladder of internal render resolutions and presents every
one of them onto one output resolution. Each rung's range is one 64-bit RGBA
target of that rung's resolution, rounded up to whole 64 KiB pages and clamped
to `kMaxBenchPages` (512 pages, 32 MiB); the output resolution never changes.
The default ladder is `1280x720`, `1920x1080` and `2560x1440`; `--internal-resolutions`
replaces it and `--output-resolution` moves the single output. Every rung
reports the same fields as the rest of the run, so a reduced-resolution path and
an upscale stage are described with numbers rather than asserted.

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

## 2. The synthetic workload

`RunSyntheticBenchmark` drives one frame loop per adapter:

1. reserve, commit, write and release one range per frame through N4's
   allocator, which is where the page-op cost comes from;
2. ask ADR 0004's `XMemRangePolicy` which rung the sample range takes (an R2
   buffer the GPU writes and the CPU reads back);
3. pay the staging copy only where that rung names one, moving exactly the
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
single-entry ladder.

## 3. Arms

An arm is a named run whose result would move a decision. `TitleMeasurement::arms`
carries the names a report covers, and the name is stable across releases
because a stored measurement is compared with the next one by that name.

| Arm | What it is | State |
| :--- | :--- | :--- |
| `frame-loop` | The resolution ladder over the synthetic frame loop above, on every adapter the host offers | runs today (`blackwall_bench`) |
| `r1-rung2-vs-rung3` | The same 64 MiB R1 range on rungs 2 and 3, 60 s each, on one discrete host (ADR 0004, R1) | runs today (`--arm r1-rung2-vs-rung3 --duration-s 60`); no unloaded 60 s result recorded yet |
| `r2-rung3-faults` | 60 s of a frame that writes on the GPU and reads on the CPU (ADR 0004, R2) | runs today (`--arm r2-rung3-faults --duration-s 60`); no unloaded 60 s result recorded yet |
| `r3-rowmajor-sample` | 60 s of a frame sampling one 64 MiB `ROW_MAJOR` texture (ADR 0004, R3) | runs today (`--arm r3-rowmajor-sample --duration-s 60`); no unloaded 60 s result recorded yet |

The three ADR arms are named here and in `bench::Arm` so their results have
a home. `--arm` runs one of them end to end: each arm puts the same range on
rung 2 (the predicate's cross-adapter clause is false) and on rung 3 (the clause
holds, and for `r3-rowmajor-sample` the ROW_MAJOR promotion the ADR gates behind
this arm is granted), and reports both rungs side by side. The arm's
`hypothesis` field is the ADR sentence it moves and its `note` says what two
matching rung names mean.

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
not know still reads the M1 fields exactly as before.

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `schema` | string | `blackwall.bench.title/1`; a reader refuses any other value |
| `title_id` | string | The title or synthetic package the measurement belongs to (required) |
| `build` | string | Runner version and build type, e.g. `blackwall 0.1.0 (release)` |
| `host` | string | Host description without a user path in it |
| `arms` | array of string | The arm names this measurement covers |
| `adapters` | array of object | One entry per measured adapter; at least one is required |
| `arm_results` | array of object | The ADR 0004 arms this run executed, each with its rungs. Empty when the run was the frame loop alone |
| `comparison` | object | Integrated against discrete, computed from `adapters` |
| `notes` | array of string | What the run could not measure, in the report itself |

Each `adapters[]` entry:

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `description` | string | The adapter's own name |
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
| `cache` | object | `hits`, `misses`, `entries` |
| `memory` | object | `measured`, `samples`, `rss_bytes`, `peak_rss_bytes`, `commit_bytes`, `peak_commit_bytes`, `observed_peak_rss_bytes`, `observed_peak_commit_bytes`, `page_faults` |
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
| `memory` | object | The same `memory` shape as the adapter row, for this rung |
| `cache` | object | `hits`, `misses`, `entries` for this rung |

Each `arm_results[]` entry:

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `arm` | string | The arm's stable name, one of the three in section 3 |
| `hypothesis` | string | The ADR 0004 row the arm moves, in one sentence |
| `duration_seconds` | number | The requested run length |
| `note` | string | What two matching rung names mean |
| `rungs` | array of object | One entry per rung the arm compared |

Each `arm_results[].rungs[]` entry carries `rung`, `range_class`, `shape`,
`texture_row_major`, `range_bytes`, `duration_seconds`, `draw_count`, and the
same `frame_time`, `page_ops`, `copies`, `rendered_*`, `presented_*`, `memory`
and `cache` fields as an adapter row.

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

A non-finite number is written as `null` rather than `NaN`: a JSON document
with `NaN` in it is not JSON, and it is not a reading either.

### 4.2 The readable form

```
blackwall bench: <title_id>
build: <build>
host: <host>
arms: <arm> <arm> ...

adapters
adapter  class  heap_plan  staging  dedicated_mib  shared_mib
--------
frame time (ms)
adapter  frames  mean_ms  min_ms  max_ms  p50_ms  p95_ms  p99_ms  fps
--------
rendered vs presented fps
adapter  rendered_fps  rendered_mean_ms  rendered_p99_ms  rendered_1pct_low  presented_fps  presented_mean_ms  presented_p99_ms  presented_1pct_low  dropped  paced
--------
process memory
adapter  rss_mib  peak_rss_mib  commit_mib  peak_commit_mib  commit_minus_rss_mib  page_faults  measured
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
ADR 0004 arms                  (omitted when no arm ran)
arm: <arm name>
duration_s: <seconds>
hypothesis: <sentence>
rung  range_class  shape  range_mib  seconds  draws  mean_ms  p99_ms  rendered_fps  presented_fps  copies_mib  page_faults  peak_commit_mib
note: <note>
--------
integrated vs discrete
integrated: <description>      (each line only when it has a value)
discrete:   <description>
metric  integrated  discrete  delta  ratio
note: <note>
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
| `--arm NAME` | `frame-loop` | The arm to run; `frame-loop` runs the ladder, the other three run an ADR 0004 arm |
| `--duration-s SEC` | 0 | Run each rung for this many seconds instead of `--frames` |
| `--present-divisor N` | 1 | One present per N rendered frames, so dropped presents can be measured |
| `--present-delay-ms MS` | 0 | Delay added before each present, so paced presents can be measured |

Adapters are enumerated through DXGI. The class comes from
`ClassifyXMemAdapter`, with the UMA capability and `ID3D12Device13` from a
D3D12 device created for that adapter; a device that cannot be created leaves
both conservative (not UMA, no device 13), which is the reading N4 uses.
Adapters that describe themselves identically are measured once. An arm runs on
one adapter: the first discrete one the host offers, else the first observed,
because an ADR 0004 arm compares two rungs on one host.

## 6. What this does not prove

- **No title ran.** The frame loop is synthetic: it measures the allocator, the
  page store and the rung policy, not a game's frame. It takes reserve, commit,
  unmap and release; page map and scatter costs are exercised by
  `test_xmem_mapping`, not by this workload.
- **No GPU frame was submitted.** The staging copy is the real memcpy a staging
  copy costs, moved through the page store; it is not a GPU upload, and copied
  bytes are not GPU bandwidth. No swap chain was created either: the presented
  counter times the present calls the harness issues, not a real present to a
  display.
- **The three ADR 0004 arms have no 60 s result yet** (section 3), so R1, R2,
  R3 and R5 keep the evidence level ADR 0004 gives them. The arms run, but a
  smoke run is not the measurement.
- **The translation cache is the harness's own.** It holds ADR 0004 rung
  decisions, not shader or PSO blobs; a cold and a warm run differ in how many
  rung decisions are reused, which is what the counts report.
- **A rung's range is clamped.** A resolution ladder rung above 32 MiB of
  target bytes is clamped to `kMaxBenchPages`, so the largest rungs of a ladder
  can share a range size at the ceiling. The ladder stops describing a larger
  target once it hits the clamp.
- **No regression tracking.** A report is stored, not compared: watching a
  series of reports for a change is a later task.
- **One number per percentile.** Nearest-rank is not interpolated, so p99 of
  twenty frames is the largest of twenty and says less than it looks like it
  says. A run worth quoting uses hundreds of frames.
