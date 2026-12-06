# Benchmarks (M1)

The measurement harness for stage 4 fidelity and reach: frame time, page-op
cost, the bytes copied per frame, the integrated-against-discrete comparison,
and the per-title report the numbers are filed under.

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

## 3. Arms

An arm is a named run whose result would move a decision. `TitleMeasurement::arms`
carries the names a report covers, and the name is stable across releases
because a stored measurement is compared with the next one by that name.

| Arm | What it is | State |
| :--- | :--- | :--- |
| `frame-loop` | The synthetic frame loop above, on every adapter the host offers | runs today (`blackwall_bench`) |
| `r1-rung2-vs-rung3` | The same 64 MiB R1 range on rungs 2 and 3, 60 s each, on one discrete host (ADR 0004, R1) | not run: needs a live rung 3 write path |
| `r2-rung3-faults` | 60 s of a frame that writes on the GPU and reads on the CPU (ADR 0004, R2) | not run: needs a live GPU write |
| `r3-rowmajor-sample` | 60 s of a frame sampling one 64 MiB `ROW_MAJOR` texture (ADR 0004, R3) | not run: needs a live sampled texture |

The three ADR arms are named here and in `bench::ArmName` so their results have
a home. Nothing in this repository has produced them, and no report may claim
them: `docs/TIER3_PROGRESS.md` and ADR 0004 keep their range-class rows at the
evidence level they have until an arm runs.

## 4. The per-title reporting format

One measurement belongs to one title on one host. It is written twice from the
same struct (`bench::TitleMeasurement`): JSON for storage and comparison, and
the aligned text below for a terminal or a pull request. The text writer adds
nothing the JSON does not carry.

### 4.1 JSON: `blackwall.bench.title/1`

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `schema` | string | `blackwall.bench.title/1`; a reader refuses any other value |
| `title_id` | string | The title or synthetic package the measurement belongs to (required) |
| `build` | string | Runner version and build type, e.g. `blackwall 0.1.0 (release)` |
| `host` | string | Host description without a user path in it |
| `arms` | array of string | The arm names this measurement covers |
| `adapters` | array of object | One entry per measured adapter; at least one is required |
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
page ops (us)
adapter  page_ops  total_ms  average_us  max_us
--------
page ops by kind (us)          (omitted when no page operation ran)
adapter  op  count  total_ms  average_us  max_us
--------
bytes copied per frame
adapter  frames  total_bytes  mean_bytes  p95_bytes  peak_bytes  mib_per_frame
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
build/blackwall_bench                       # every adapter, 120 frames each
build/blackwall_bench --frames 600 --json out.json
build/blackwall_bench --pages 32 --title concept-destruction
```

| Flag | Default | Meaning |
| :--- | :--- | :--- |
| `--frames N` | 120 | Recorded frames per adapter |
| `--warmup N` | 4 | Frames run and discarded first |
| `--pages N` | 32 | 64 KiB pages the frame's sample range covers (1 to 32) |
| `--title ID` | `blackwall-synthetic` | The title id the report is filed under |
| `--json PATH` | none | Also write the machine-readable report |

Adapters are enumerated through DXGI. The class comes from
`ClassifyXMemAdapter`, with the UMA capability and `ID3D12Device13` from a
D3D12 device created for that adapter; a device that cannot be created leaves
both conservative (not UMA, no device 13), which is the reading N4 uses.
Adapters that describe themselves identically are measured once.

## 6. What this does not prove

- **No title ran.** The frame loop is synthetic: it measures the allocator, the
  page store and the rung policy, not a game's frame. It takes reserve, commit,
  unmap and release; page map and scatter costs are exercised by
  `test_xmem_mapping`, not by this workload.
- **No GPU frame was submitted.** The staging copy is the real memcpy a staging
  copy costs, moved through the page store; it is not a GPU upload, and copied
  bytes are not GPU bandwidth.
- **The three ADR 0004 arms are unmeasured** (section 3), so R1, R2, R3 and R5
  keep the evidence level ADR 0004 gives them.
- **No regression tracking.** A report is stored, not compared: watching a
  series of reports for a change is a later task.
- **One number per percentile.** Nearest-rank is not interpolated, so p99 of
  twenty frames is the largest of twenty and says less than it looks like it
  says. A run worth quoting uses hundreds of frames.
