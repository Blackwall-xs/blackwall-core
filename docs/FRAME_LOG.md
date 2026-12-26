# Frame Log and Comparison Tool

Issue #529. The runner can write a small versioned text log with one line per
presented frame, and `blackwall_frame_log_compare` compares two logs offline:
frame-time percentiles, frame-period statistics with hitch counts, timeout and
pacing-miss counts, and the synthetic timing windows where one run differs from
the other by more than a threshold. Issue #568 adds the frame-period statistics,
the hitch counts and the period thresholds; issue #589 adds an optional session
metadata comment line, compared on mismatch (exit 3); issue #645 adds the
optional bottleneck verdict record and prints the verdict in the comparison;
issue #757 adds schema v3 with the optional per-frame `gpu_us` field, fed from a
bounded per-frame timestamp query pair behind `BLACKWALL_FRAME_LOG_GPU_US`.

Nothing here names a title, a package or a capture. A record is the runner's own
frame schedule, and the comparison runs on any host with no device, no clock and
no title.

## Switches

These switches live in the runner switch table in
[`ENV_SWITCHES.md`](ENV_SWITCHES.md). The log switches and the internal session
transport variable are read in `src/runtime/frame_log.cpp` (the transport
variable is published by `src/runtime/frame_log_session.cpp`);
`src/gpu/present_pacing.cpp` asks that module for the cached writer
(`FrameLogWriter::FromEnvironment()`).

| Name | Default | Effect |
| :--- | :--- | :--- |
| `BLACKWALL_FRAME_LOG` | off | Exact `1` arms the per-frame log. Absent, empty or any other value leaves it off and no file is opened. Read once per process. |
| `BLACKWALL_FRAME_LOG_PATH` | unset (off) | File the log is written to when `BLACKWALL_FRAME_LOG=1`. An empty or unset path leaves the log off even with the switch on. |
| `BLACKWALL_FRAME_LOG_GPU_US` | off | Exact `1` arms the bounded per-frame GPU timestamp query pair that feeds the optional `gpu_us` field (schema v3, issue #757). Absent, empty or any other value leaves the present path reading no GPU tick and writing no `gpu_us`. Read once per process. A record still needs `BLACKWALL_FRAME_LOG=1` to be written. Classified runtime-only: it changes no warm-cache identity or cached bytes. |
| `BLACKWALL_FRAME_LOG_SESSION` | unset (off) | Internal runner channel for the session metadata line (issue #649), never set by a user: when `--frame-log-session` is on, the runner publishes the sanitized session line it built at boot here before the guest runs and before a child process is spawned; `FrameLogWriter::FromEnvironment` reads and consumes it once, opens no log on a malformed value, and falls back to the in-module one-time store when it is absent or empty. Read once per process. |

Both log switches (and the GPU capture switch) are class B changes: with them
off, `PresentPacer::EndFrame` writes nothing, no timestamp tick is read and the
pacer reads no extra clock.

<!-- BLACKWALL_NOTES_START frame-log/frame-stall-watchdog -->
## Frame-stall watchdog (issue #617)

`BLACKWALL_FRAME_STALL_MS` (default 0 off, positive enables) arms the
frame-stall watchdog on the in-process play path: when no frame has been
presented for that window, `blackwall::runtime::FrameStallWatchdog`
(`src/runtime/frame_stall_watchdog.cpp`) writes one named
`[Blackwall][frame-stall]` report block to stderr and, when
`BLACKWALL_FRAME_STALL_REPORT` names a file, to that file, then exits the process
with code 86 so `diagnose` and `blackwall.boot-report/1` classify the run as exit
class `stall`. The report carries the elapsed time since the last present (and
the last present timestamp), the frames presented, the named wait slots parked
threads recorded (fence wait, compile pool wait, compile gate wait, present
wait, command queue wait, guest call), the last shim-result ring entries, the
all-thread dump and whether pipeline compiles are in flight; it carries no
personal path and no guest RVA. The trigger rate is one report per run, and
`BLACKWALL_FRAME_STALL_GRACE_MS` (default 0) opens a grace window after the first
report in which a presented frame recovers the title once; a second stall window
exits with no second report. With `BLACKWALL_FRAME_STALL_MS` unset the watchdog
thread never starts, no shared page is mapped and the present path changes
nothing.
<!-- BLACKWALL_NOTES_END frame-log/frame-stall-watchdog -->

## Where a record comes from

`PresentPacer::EndFrame` (`src/gpu/present_pacing.cpp`) appends one record per
closed frame when the switch is armed. The pacer's own clock, slot schedule
(even pacing on the effective interval, or the smooth or percentile limiter's
chosen interval) and `EndFrame` flags give every value:

| Field | Meaning |
| :--- | :--- |
| `frame` | 0-based index of the closed frame in this pacer, monotonic across a reconfiguration (`Configure`) and a stats reset, so one log stays ascending. |
| `cpu_us` | Microseconds from the frame's pacing slot to the end of its present. For a title that waits for the frame origin first, this is the frame's own CPU time. |
| `gpu_wait_us` | Microseconds the frame waited behind the schedule: its slot minus the end of the previous present, never negative and 0 for the first frame. `cpu_us + gpu_wait_us` is the frame period. |
| `gpu_us` | Optional (schema v3, issue #757): the GPU execution time of the frame in microseconds, from the bounded per-frame timestamp pair. Written only when the pair resolved a duration; reported beside `cpu_us` and `gpu_wait_us` and never part of the frame period. |
| `present_mode` | `unpaced`, `software` or `vblank`: the pacing path the frame took (the pacer's own `PacingPath`). |
| `pacing_target_us` | The effective pacing interval in microseconds for that frame: the fixed interval when `fixed_interval_us` is set, otherwise the interval the limiter mode chose (the pacer's `LastIntervalUs()`), 0 when the frame was unpaced. |
| `flags` | `none`, or `dropped`, `timeout` or `dropped+timeout` joined with `+`. `dropped` is a present the host refused. `timeout` is the `timed_out` flag the caller passed to `EndFrame`: a present or fence wait that hit its bound. The shim passes `timed_out || !presented`, so a refused present carries `dropped+timeout`, matching the pacer's `timed_out_frames` telemetry. |

## Frame-period statistics and hitches

The frame period of a record is `cpu_us + gpu_wait_us`, the number that decides
whether a run is playable. The per-session statistics over the periods are
`FramePeriodStatistics` (`include/blackwall/runtime/frame_log.h`,
`SummarizeFramePeriods`):

| Field | Meaning |
| :--- | :--- |
| `frames` | Number of frames in the session. |
| `mean_us` | Integer mean of every period, rounded down to the microsecond. |
| `p95_us` | Nearest-rank 95th percentile over the ascending periods (the sample at `ceil(0.95 * n)`). |
| `p99_us` | Nearest-rank 99th percentile over the ascending periods (the sample at `ceil(0.99 * n)`). |
| `low1_us` | The 1 percent low: the mean of the slowest `ceil(frames / 100)` periods (at least one), rounded down. |
| `max_us` | Largest period. |
| `hitches` | Frames whose period is strictly greater than `hitch_threshold_us`. |
| `hitch_threshold_us` | The period threshold in force when the statistics were taken. |

An empty series answers zeros. `p95_us` and `p99_us` use the same nearest-rank
rule as the frame-time report (`blackwall::bench::NearestRank` in
`include/blackwall/bench/statistics.h`), so the two reports cannot disagree
about what a percentile is. The 1 percent low is a mean of the slowest tail, not
a rank, so it names the tail a plain percentile hides.

The default hitch threshold is `kFrameLogHitchThresholdUs`, **50000 us** (50 ms,
the 20 frames-per-second line). The writer records the session summary with that
default; the comparison tool takes the threshold as an option
(`--hitch-threshold-us`). A period equal to the threshold is not a hitch.

## Per-frame GPU execution time (issue #757)

Schema v3 adds one optional record key, `gpu_us`: the microseconds the GPU spent
on the frame. It is fed from a bounded per-frame timestamp query pair and it is
reported separately from the CPU and wait fields. It never redefines the frame
period: the period of a record stays `cpu_us + gpu_wait_us` and every period
statistic and period threshold keeps reading that sum only.

**The bounded pair.** `FrameGpuTimestampPair` (`include/blackwall/gpu/pass_profiler.h`,
`src/gpu/pass_profiler.cpp`) owns the one pair of timestamp query slots the
frame path takes from a two-slot ring (`kFrameGpuQueryCapacity` = 2, one frame
in flight). `Begin` takes the pair and stores the frame's begin tick; a second
`Begin` before `End` is refused. `End` always returns the slots to the ring and
answers the GPU microseconds or `nullopt` as untimed. `ResolveFrameGpuUs` turns
the tick pair into integer microseconds rounded down and refuses, as untimed and
never as a negative or fabricated duration: a zero frequency, an end tick that
does not advance past its begin (a disjoint GPU answer), a frequency that
changed between the two ticks, and a span at or over `kFrameGpuMaxUs`
(10 seconds). The conversion and the pair are device-free and unit-tested with
injected ticks.

**The present path.** `PresentPacer` takes an injected GPU tick source
(`SetGpuTicks`, a callback answering one tick reading and its queue frequency).
`BeginFrame` opens the pair on the frame's begin tick and `EndFrame` resolves it
on the frame's end tick, so the record carries `gpu_us` when the pair answers a
duration. Both samples happen only when `BLACKWALL_FRAME_LOG_GPU_US=1`; with the
switch off, or with no tick source installed, the pacer reads no GPU tick and
writes no `gpu_us`.

**The live tick source (issue #922).** With the switch armed the shim installs
a live GPU tick source on the present pacer. On the first armed frame it makes
one bounded pair: a two-slot `D3D12_QUERY_HEAP_TYPE_TIMESTAMP` query heap, its
16-byte readback buffer, a fence and two short direct command lists on the
queue the frame presents on (the handle-based present path, which names no
queue, has the shim make one on the device). The begin list records slot 0 at
the frame origin, the end list records slot 1 after the frame's submissions,
resolves both slots into the readback buffer and signals the fence. The next
frame polls that fence once, never waits, and maps the readback only after it
has passed, so the pair answered on frame N is the pair frame N-1 recorded:
`gpu_us` carries one frame of lag and the present path never stalls on the GPU.
`FrameGpuTickAdapter` (`include/blackwall/gpu/pass_profiler.h`,
`src/gpu/pass_profiler.cpp`) is the device-free half: the queue sits behind
`FrameGpuQueryPort`, a refused or unavailable pair answers false, writes no
`gpu_us` and is counted, and `FrameGpuTimestampPair` answers the frequency,
disjoint and span-over-ceiling refusals. An adapter with no timestamp support,
or a heap, resource, list or fence that did not come up, releases what it made,
creates no pair and leaks no query heap. The shim `[STATS]` line carries
`framegpu_ok=` and `framegpu_refused=` through `FormatFrameGpuTickStatsFields`
(`include/blackwall/gpu/d3d12_xs_abi.h`); both are zero with the switch off,
because no pair is made.

**Hardware limits.** A GPU timestamp is a reading of the queue's timestamp
clock, so the duration is only as good as the queue the ticks come from and a
frame that overlaps the next one in the GPU pipeline is measured to the
resolution the pair resolves. The live bracket on the queue present path starts
when the frame origin takes its slot and closes after the present copy, so it
measures the GPU span between those two submissions, not a title's whole render
work; a title that submits after the present starts is outside the bracket. The
pair is one frame in flight and one frame behind, so a pair whose fence has not
passed by the next frame is refused rather than waited on. A device without
timestamp support answers no reading and counts a refusal per frame. No retail
title was measured with the field, and the figures below are made up.

**The session summary block.** When at least one record carried `gpu_us`, the
v3 session summary line carries the GPU series on its own keys after
`hitch_threshold_us`: `gpu_frames` (records with `gpu_us`), `gpu_mean_us`
(integer mean rounded down), `gpu_p95_us` (nearest rank over the ascending GPU
times) and `gpu_max_us`. The block is written only when `gpu_frames > 0` and is
computed over the records that carried `gpu_us` only; a log without GPU time
keeps the v2 session line shape. A v1 or v2 session summary that carries a GPU
key, a partial GPU group, a `gpu_frames` of zero, or a `gpu_frames` that
disagrees with the records is refused. The frame period keys of the summary are
unchanged.

## Schema, version 3

One header line, then one line per frame, then (in schema v2 and later) an
optional `verdict` record, then one session summary line. Fields are
`key=value` tokens separated by single spaces and always written in this order,
though a reader accepts any order. `gpu_us` is optional and a schema v3 field
(issue #757); the other keys are the v2 record:

```
blackwall-frame-log v3
frame=0 cpu_us=500 gpu_wait_us=0 gpu_us=1200 present_mode=software pacing_target_us=16667 flags=none
frame=1 cpu_us=0 gpu_wait_us=60000 present_mode=software pacing_target_us=16667 flags=timeout
frame=2 cpu_us=0 gpu_wait_us=16667 present_mode=software pacing_target_us=16667 flags=dropped+timeout
session frames=3 period_mean_us=25722 period_p95_us=60000 period_p99_us=60000 period_low1_us=60000 period_max_us=60000 hitches=1 hitch_threshold_us=50000 gpu_frames=1 gpu_mean_us=1200 gpu_p95_us=1200 gpu_max_us=1200
```

Values are unsigned decimal microseconds; `present_mode` is one of the three
words above. A reader refuses a record with a missing key, a repeated key, an
unknown key, a non-decimal number or an unknown mode or flag, and refuses
`gpu_us` in a v1 or v2 log. It also refuses a frame id that does not strictly
ascend, because the window merge walks both logs by id. Blank lines and lines
starting with `#` are skipped, so a tool may prepend a comment without breaking
the reader.

The values above are made up to show the shape; they are not a measurement.

Two different things in this format carry the word "session": the optional
metadata comment line above (`# blackwall-frame-log session ...`, issue #589)
and the `session frames=N ...` summary record a closed v2 log ends with (issue
#568). The first is a comment line of its own schema (`schema=1`); the second is
a schema v2 record. The optional `verdict` record of issue #645 sits between the
last frame record and the session summary, so the session summary stays the
log's last line.

### Session metadata comment line, optional

Logs written by a runner that records session metadata carry one comment line
immediately after the version header and before the first record:

```
blackwall-frame-log v3
# blackwall-frame-log session schema=1 build_id=cl-1234 adapter=Gen9 resolution=1920x1080 target_fps=60 switches=BLACKWALL_FRAME_LOG=1 session_start_utc=2026-12-17T12:00:00Z
frame=0 cpu_us=500 gpu_wait_us=0 present_mode=software pacing_target_us=16667 flags=none
```

| Field | Meaning |
| :--- | :--- |
| `schema` | Session metadata schema version, currently `1`. |
| `build_id` | The build the log came from (changelist, content hash, or the like). |
| `adapter` | The adapter the device probe named (the adapter description), or `unknown` when the probe named none. |
| `resolution` | The render resolution, e.g. `1920x1080`, when the runner knows it. The guest creates its swap chain after boot and the runner holds no render target size at boot, so a line written at boot records `unknown`. When the title's swap chain exists, the additive `#session_update` comment line of issue #934 carries the back-buffer extent and the selected adapter, and the comparison prefers those values. |
| `target_fps` | The fixed frame rate the run was paced to, from the effective `BLACKWALL_FCAP` value the present pacer reads: a positive rate in frames per second, or `0` when the run has no fixed target (`-1`, `0` or unset). |
| `switches` | `BLACKWALL_FRAME_LOG` with its effective value (`1` when the run is armed, directly or through `--run-dir`, otherwise `0`), followed by the cache-affecting warm-manifest switches in effect, joined with `,` (a no-space separator), e.g. `BLACKWALL_FRAME_LOG=1,BLACKWALL_PIXEL_LANE=64`. |
| `session_start_utc` | ISO-8601 UTC when the session started, e.g. `2026-12-17T12:00:00Z`. |

The line is a comment, so older readers that do not understand it skip it and
keep reading the versioned records; it stays backward compatible with older
frame logs that lack metadata. `ReadFrameLogFile(path, &samples, &metadata, &error)` captures
the line when present and leaves `metadata` unchanged otherwise. None of the
fields name a title, a package, a capture or a user path.

The runner writes the line at boot when the class B switch `--frame-log-session`
is on (off by default, also reported as `switches.frame_log_session` in the boot
report and the boot plan). The metadata is built once, after the title profile,
safe mode and boot mode have published their switches and before the guest can
close frame 0: `build_id` is the sanitized build commit (with a `-dirty` suffix
when the worktree was dirty at configure time, issue #1105), `adapter` comes from
the device probe, `target_fps` and `switches` are read from the published
environment (`BLACKWALL_FCAP`, `BLACKWALL_FRAME_LOG` and the cache-affecting
warm-manifest entries), and `session_start_utc` is the system clock.

**Transport to the writer.** The write itself runs inside the present pacer of
the `d3d12_xs` shim module (a second copy of the library, with its own copy of
the one-time store) and, in a child-process boot, in the child process. The
built metadata therefore travels over the environment both already share: the
runner encodes it as the exact session line in the internal variable
`BLACKWALL_FRAME_LOG_SESSION` (as well as keeping it in the in-module store),
set before an in-process guest reaches its first present and before the child
`CreateProcessA` spawn, which inherits the runner environment. The
`BootModeEnvironmentGuard` snapshots and restores the variable like the other
runner switches, so a later boot in the same process never inherits an earlier
session line. `FrameLogWriter::FromEnvironment` reads the variable when it opens
the log, consumes it, and writes the header, then the session line, then frame
0. A malformed value fails closed: the writer prints one named line to stderr
and opens no log, so no header, no partial line and no made-up values are
written. With the variable absent or empty the writer falls back to the
in-module one-time store (tests and same-module callers). With the switch off
no probe runs, nothing is published and the log is byte-identical to one
written without it.

The session line is one comment line whose tokens are `key=value` pairs split
on single spaces. Values use a no-space charset: a value may not contain a
space, a tab, or any control character, and may not contain a non-ASCII byte
(>= 0x80). Spaces and tabs at both ends are trimmed; an invalid byte inside the
value is replaced with `_` and a run of invalid bytes collapses to one `_`, so a
value keeps its identity while staying encodable. `FrameLogSessionHeaderLine` refuses to
format a line whose values break that encoding, or whose `schema` is not `1`,
so the writer never emits an ambiguous session line; `FrameLogWriter` fails
when it is asked to write metadata it cannot encode. A malformed session line,
an unknown key, or a future schema is a read error (the line is not treated as
an old log without metadata), and `ParseFrameLogSessionMetadata` leaves its
output unchanged on failure.

`FrameLogWriter` takes an optional `FrameLogSessionMetadata` and writes the
line, newline-terminated, right after the header; without it the file is
exactly as before.

### Session summary record

`FrameLogWriter` appends one `session` line (no `#` prefix) when it closes
(`Finish()`, which the destructor calls), so a process that exits normally ends
its log with the session totals. The keys are `frames`, `period_mean_us`,
`period_p95_us`, `period_p99_us`, `period_low1_us`, `period_max_us`, `hitches`
and `hitch_threshold_us`, all required, each once. The statistics are the ones
defined above over the periods of the records in that log.

The reader refuses a session summary record when:

- the header is v1 (the summary record is a v2 addition);
- a key is missing, repeated, unknown or not a decimal number;
- there is more than one session line;
- a frame record follows the session line (the summary is the log's last line);
- the summary's `frames` does not equal the number of frame records.

<!-- BLACKWALL_NOTES_START frame-log/bottleneck-verdict -->
## Bottleneck verdict record (issue #645)

The frame log states which limiter owned the run through one optional `verdict`
record, written by `FrameLogWriter::Finish()` after the frame records and before
the session summary. The pure function `EvaluateBottleneckVerdict` takes a
`BottleneckRunSummary` (the frame-period series, the optional per-frame CPU split
and compile counts, the dropped and timeout flag counts, optional wait-time
evidence from I1 and optional draw counts) and returns one verdict with the rules
that fired and their evidence. It adds no sampling: `SummarizeBottleneckRun`
builds the summary from the frame records alone, and the writer records the
verdict from those records.

Fixed thresholds (`include/blackwall/runtime/frame_log.h`): minimum window
`kFrameLogBottleneckMinFrames` = 60 frames; slow period
`kFrameLogBottleneckSlowPeriodUs` = 20000 us (the 50 fps line); title CPU line
`kFrameLogBottleneckTitleCpuUs` = 16667 us (one 60 Hz interval); compile burst
`kFrameLogBottleneckCompileBurstCount` = 2 compiles on slow-period frames; draw
line `kFrameLogBottleneckDrawsPerFrame` = 500 draw calls per frame; flag line
`kFrameLogBottleneckFlagPercent` = 1 percent of the run (at least one frame);
wait line = 25 percent of the summed period.

Below the 60-frame minimum the verdict is `insufficient_evidence`: no rule fires,
no thread is named and no slow frame is attributed. Nine rules are evaluated in
this order, every rule whose condition holds is recorded in order with its compact
`key=value` evidence, and the first is the primary verdict. The primary rule
names the thread and whether it is a title thread or a runner thread.

| Order | Rule | Fires when | Evidence | Thread (role) |
| :---: | :--- | :--- | :--- | :--- |
| 1 | `compile-burst` | At least 2 background compiles fall on slow-period frames | `compiles_in_slow_frames`, `compiles_total`, `slow_frames` | `runner-compile` (runner) |
| 2 | `present-timeout` | Timed-out frames reach the 1 percent flag line (at least one) | `timeout_frames`, `frames` | `runner-present` (runner) |
| 3 | `present-dropped` | Dropped frames reach the 1 percent flag line (at least one) | `dropped_frames`, `frames` | `runner-present` (runner) |
| 4 | `runner-wait` | Wait evidence is present and runner wait is at least 25 percent of the summed period | `runner_wait_us`, `total_period_us` | `runner-wait` (runner) |
| 5 | `title-wait` | Wait evidence is present and title wait is at least 25 percent of the summed period | `title_wait_us`, `total_period_us` | `title-main` (title) |
| 6 | `period-bound` | p95 period is over 20000 us, and either the title CPU share is at or under 16667 us (or the CPU split is absent) or the wait share is at least half the period | `p95_period_us`, `wait_us`, `total_period_us` | `runner-pacing` (runner) |
| 7 | `title-cpu-bound` | The CPU split is present and p95 CPU time is over 16667 us | `p95_cpu_us`, `threshold_us` | `title-main` (title) |
| 8 | `draw-bound` | Draw counts are present and reach 500 draw calls per frame | `draw_calls`, `frames`, `threshold_per_frame` | `title-render` (title) |
| 9 | `slow-frame` | The max period is over 20000 us while p95 is at or under it (one isolated spike) | `frame`, `period_us`, `cpu_us`, `wait_us` | `title-main` (title) or `runner-pacing` (runner) by the slower half of that frame |

Regardless of the primary rule, the verdict attributes the slowest frame once the
window is wide enough (`attr_frame`, `attr_period_us`, `attr_role`), and the
background compile count is reported on its own line with `compile_burst` true
when a burst fired. A run where no rule holds is within budget (`rule=none`, no
thread named). Any run whose p95 period is over 20000 us fires at least one of
`period-bound`, `title-cpu-bound` or `slow-frame`, so a below-50 fps run is never
reported as within budget: `title-cpu-bound` when the title CPU share is over its
line and the wait share is under half the period, and `period-bound` otherwise.
When the CPU split is absent the `period-bound` evidence reads `wait_us=unknown`.
All rules are pure integer arithmetic over the summary.

The record line is one `verdict` token followed by the same keys the writer
always writes in this order (a reader accepts any order), with the fired rules
as `name[evidence]` entries separated by `;`:

```
verdict insufficient=0 rule=period-bound thread=runner-pacing role=runner frames=120 min_frames=60 p95_period_us=34667 max_period_us=34667 slow_frames=120 compiles=0 compile_burst=0 attr_frame=0 attr_period_us=34667 attr_role=runner rules=period-bound[p95_period_us=34667,wait_us=3200040,total_period_us=4160040]
```

A reader refuses a verdict record in a v1 log, a repeated verdict, a verdict
after the session summary, a frame record after a verdict, a missing, repeated or
unknown key, a bad number, an unknown rule or role, or a rule list whose first
entry disagrees with `rule`. An old log without the line parses as before with
`BottleneckVerdict::present == false`. The line is a v2 record, so a pre-#645
reader that predates it refuses a new log carrying it as a malformed record;
backward compatibility (an old log in the current reader) holds.
<!-- BLACKWALL_NOTES_END frame-log/bottleneck-verdict -->

### Reading an older log

Schema v1 (`blackwall-frame-log v1`) is the same record format without the
session summary. Schema v2 (`blackwall-frame-log v2`) has the session summary
and the optional verdict record but no `gpu_us`. A reader accepts
`blackwall-frame-log v1`, `blackwall-frame-log v2` and `blackwall-frame-log v3`
and refuses any other header. A v2 log is read with every record's `gpu_us`
absent and its period and summary statistics unchanged; a `gpu_us` key or a GPU
summary block in a v1 or v2 log is refused. A v1 log, and a v2 or v3 log
that was cut off before the writer closed (no session line), both parse with the
frame records intact and `FrameLogSessionSummary::present == false`; the
comparison tool recomputes every statistic from the records, so a v1 log and a
v2 log with a summary compare the same way. A log without the optional verdict
record (every log written before issue #645) parses with
`BottleneckVerdict::present == false` and the comparison tool judges it from the
records. One reader fills the metadata comment line, the session summary record
and the verdict record; the shorter `ParseFrameLogText` overloads expose one
output at a time.

## Comparison tool

`blackwall_frame_log_compare` is built with the rest of the tree (it lives beside
the other offline tools, `src/bench/frame_log_compare_main.cpp`):

```sh
blackwall_frame_log_compare --baseline base.log --candidate cand.log [options]
```

| Option | Effect |
| :--- | :--- |
| `--window-threshold-us N` | Frame-time delta, in either direction, above which a frame joins a timing window. Default 2000. |
| `--max-median-delta-us N` | Exit 1 when the candidate median `cpu_us` exceeds the baseline median by more than N microseconds. |
| `--max-p95-delta-us N` | Exit 1 when the candidate p95 `cpu_us` exceeds the baseline p95 by more than N microseconds. |
| `--max-windows N` | Exit 1 when more than N timing windows are found. |
| `--hitch-threshold-us N` | Frame period above which a frame counts as a hitch. Default 50000 (50 ms). Plain decimal, 0 or more. |
| `--max-period-p95-delta-us N` | Exit 1 when the candidate frame-period p95 exceeds the baseline frame-period p95 by more than N microseconds. |
| `--max-period-low1-delta-us N` | Exit 1 when the candidate frame-period 1 percent low exceeds the baseline by more than N microseconds. |
| `--max-hitch-delta N` | Exit 1 when the candidate hitch count exceeds the baseline hitch count by more than N. Plain decimal, 0 or more. |
| `--max-gpu-p95-delta-us N` | Exit 1 when the candidate GPU p95 (`gpu_us`, schema v3) exceeds the baseline GPU p95 by more than N microseconds. Evaluated only when both logs carry `gpu_us` records; when either log carries none the GPU p95 row is reported as not compared with a named reason and no violation is raised (issue #855). |
| `--gpu-hitch-threshold-us N` | Optional GPU hitch threshold: a record whose `gpu_us` is strictly above N microseconds counts as a GPU hitch. The per-log GPU line carries `, hitches X (threshold N us)` and the JSON report carries `gpu_hitches`. Plain decimal, 0 or more. |
| `--allow-mismatch` | Proceed with the comparison even when baseline and candidate session metadata differ. Without it, any mismatch on `build_id`, `adapter`, `resolution` or `switches` (when both logs record them) exits 3 before any threshold is checked. |
| `--json PATH` | Also write the report as JSON. `-` writes only the JSON report to stdout; the text report (and the `--quiet` verdict lines) is suppressed so stdout stays valid JSON. The exit status still reports the threshold verdict. |
| `--quiet` | Print only the threshold verdict lines. |

Exit status: `0` no requested threshold was exceeded, `1` a requested threshold
was exceeded, `2` usage or read error (a missing or unreadable file, an
unparseable number, or a negative value where the option takes a count or a
threshold: `--max-windows`, `--hitch-threshold-us`, `--max-hitch-delta`,
`--gpu-hitch-threshold-us`), `3`
incompatible session metadata (mismatched build, adapter, resolution or switches)
unless `--allow-mismatch` is passed. A request with no threshold option exits 0.

The delta budgets (`--max-median-delta-us`, `--max-p95-delta-us`,
`--max-period-p95-delta-us`, `--max-period-low1-delta-us`,
`--max-gpu-p95-delta-us`) take any signed number with no sign guard: a negative
budget is accepted as written and fails on any candidate delta above it.
`--window-threshold-us` takes the magnitude of the number it is given.

Older logs that carry no session metadata never mismatch: absent fields on either
side are not reported, so an old log compares against any other log.

### What it prints

- For each log: frame count, median, p95 and p99 `cpu_us`, the timed-out frame
  count (frames flagged `timeout`), the pacing-miss count (frames whose `cpu_us`
  is over a non-zero `pacing_target_us`) and the dropped count.
- For each log, its frame-period statistics: frame count, period mean, p95, p99,
  1 percent low, max, and the hitch count with the threshold it was taken at.
- For each log, its GPU duration as its own line: `baseline gpu: N frames, mean
  X us, p95 Y us, max Z us`, or `not measured (no gpu_us records)` when the log
  carries no `gpu_us`. With `--gpu-hitch-threshold-us N` the line ends with
  `, hitches X (threshold N us)`. When both logs measured it, a `gpu delta: mean
  ... us, p95 ... us` line follows the period delta; the period statistics and
  the period delta stay over `cpu_us + gpu_wait_us` and never move with `gpu_us`.
- With `--max-gpu-p95-delta-us N`, one GPU p95 row: `gpu p95: delta D us,
  budget N us` when both logs carry `gpu_us`, or `gpu p95: not compared
  (reason)` naming which log carries no `gpu_us` records when either does. A
  budget violation is also printed on a `threshold exceeded: gpu p95 delta D us
  exceeds N us` line. A GPU hitch threshold with a log lacking `gpu_us` prints
  `gpu hitches: not compared (reason)`. Without a GPU option no GPU row is
  printed and the report keeps its earlier lines.
- For each log, its bottleneck verdict: the recorded verdict when the log carries
  one, otherwise the verdict recomputed from the records. It prints the primary
  rule with the thread and role (or `insufficient evidence` or `within budget`),
  one `rule fired:` line per fired rule with its evidence, the attributed slow
  frame, and a `background compiles:` line of its own.
- The delta of median, p95 and p99 `cpu_us` between the two logs.
- The delta of the frame-period p95, the frame-period 1 percent low and the
  hitch count between the two logs.
- The synthetic timing windows: maximal runs of consecutive frames present in
  both logs whose frame-time delta (candidate minus baseline) is over the
  threshold in either direction, with the first and last frame index, the frame
  count, the first and last frame's sample values in each log, and the signed
  peak delta of the window. A gap or a frame under the threshold closes the
  window.
- One `threshold exceeded:` line per violated threshold, or `thresholds: ok`.
- On a session metadata mismatch, one line per mismatching field on stderr, then
exit 3, unless `--allow-mismatch` is passed.

Frame time in the frame-time summary and in the timing windows is `cpu_us` only, the
post-slot work. A difference that lands in `gpu_wait_us` (a pacing-bound change)
does not move those numbers, so the frame-period block is the place to see it:
the period of a record is `cpu_us + gpu_wait_us`, and the period thresholds are
one-sided regression budgets on that period.

Percentiles use nearest rank, the rule the harness's frame-time report uses:
the sample at `ceil(p * n)` in the ascending set. Both reports call the one
shared helper in `include/blackwall/bench/statistics.h` (`blackwall::bench::NearestRank`).

`--window-threshold-us` is two-sided because a timing window reports both a
regression and an improvement between the two logs. `--max-median-delta-us`,
`--max-p95-delta-us`, `--max-period-p95-delta-us`, `--max-period-low1-delta-us`
and `--max-hitch-delta` are one-sided on purpose: they are regression budgets,
so only a candidate that is slower than the baseline fails them. The asymmetry
is intended.

The JSON form carries the same numbers under `baseline`, `candidate`,
`baseline_period`, `candidate_period`, `delta_us`, `period_delta_us`,
`hitch_delta`, `hitch_threshold_us`, `windows`, `thresholds_exceeded` and
`violations`, with `"schema": "blackwall-frame-log-compare"` and
`"version": 2` (version 1 was the report before the frame-period block). A
period object whose log carried `gpu_us` adds the optional members `gpu_frames`,
`gpu_mean_us`, `gpu_p95_us` and `gpu_max_us` inside that object, so a log
without GPU time keeps the exact JSON shape it had before issue #757.
With a GPU option (issue #855) the report adds the GPU members: `gpu_compared`
(`true` only when both logs carry `gpu_us` records), and either `gpu_delta_us`
(`{"mean": ..., "p95": ...}`) when compared or `gpu_not_compared_reason` (the
named reason: the baseline, the candidate or both logs carry no `gpu_us`
records) when not, so a GPU gate can never pass a log that measured no GPU time
silently. `gpu_p95_budget_us` is the requested GPU p95 budget, and
`gpu_hitches` (`{"baseline": ..., "candidate": ..., "threshold_us": ...}`) is
written when `--gpu-hitch-threshold-us` is given and both logs were compared.
Without a GPU option the JSON shape is unchanged from before issue #855.
The session metadata mismatch check runs before the report and exits 3, so it
changes neither the text nor the JSON shape.

Both forms are deterministic: identical inputs give identical output, since the
tool reads no clock, no environment and no host state.


<!-- BLACKWALL_NOTES_START frame-log/continuous-integration -->
## Continuous integration (issue #652)

CI exercises the frame log end to end in the `build-and-test` job on
`windows-latest` (WARP, no hardware requirement), after the two CTest runs:

- The synthetic `default_boot_probe` guest presents a bounded number of frames
  through the default interactive boot path. Its frame loop reads
  `BLACKWALL_MAX_FRAMES`, which `blackwall boot --frames N` publishes, and
  defaults to one frame, so the earlier one-frame tests are unchanged. The step
  boots the package with `BLACKWALL_FRAME_LOG=1`,
  `BLACKWALL_FRAME_LOG_PATH=frame-log-probe.log` and `--frames 120`; each present
  closes one pacer frame, so the log carries 120 records and the session summary.
- The gate step runs
  `blackwall_frame_log_compare --baseline tests/fixtures/frame-log-baseline.log
  --candidate frame-log-probe.log --max-period-p95-delta-us 20000
  --max-hitch-delta 3 --json frame-log-report.json --quiet`. A threshold
  violation exits 1 and fails the job.
- The `frame-log-report` artifact carries `frame-log-report.json` (JSON version
  2) and the candidate log, and is uploaded even when the gate fails.

The checked-in baseline `tests/fixtures/frame-log-baseline.log` is a plain-text
v2 log of 120 records recorded from a WARP run of the probe, with no session
metadata comment line, no title identifier and no user path. Because it omits
session metadata, it stays comparable with candidate logs that carry the
metadata line (issue #649) without `--allow-mismatch`. The budgets were chosen
with a CI VM jitter allowance over the recorded baseline: up to 20 ms on the
frame-period p95 and up to 3 extra hitches (periods over 50 ms per run). They
are regression budgets, not a measurement-host claim. A unit test in
`tests/test_tools_gates.py` checks that the baseline parses under the reader
rules above (header, record keys, ascending frame ids, session summary matching
the records) and that the workflow step names the compare tool, the baseline
file and the same fixed frame count.

## GPU-time budget in the CI frame-log gate (issue #855)

The same `build-and-test` job arms the optional GPU timestamp switch on the
probe boot (`BLACKWALL_FRAME_LOG_GPU_US: "1"`, class B, off by default), so the
candidate log is a schema v3 log with the GPU path on, and the gate step adds
`--max-gpu-p95-delta-us 20000`. The GPU p95 budget takes the same 20000 us CI
VM jitter allowance as the frame-period p95 budget over the recorded baseline
spread (period p95 16669 us, max 16670 us, spread 1 us). The checked-in
baseline is a v2 log and records no `gpu_us`, so the gate reports the GPU row
as not compared (today `not compared (baseline and candidate logs carry no
gpu_us records)`) in the text and as `"gpu_compared": false` with the named
reason in `frame-log-report.json`; when no log carries GPU time the row can
never pass silently, and it starts gating the GPU p95 delta as soon as a live
run records `gpu_us`. No live GPU tick
source is wired into the present path yet, so the probe log carries the v3
header and no `gpu_us` records. `tests/test_tools_gates.py` pins the boot
switch and the GPU budget on the workflow step.

## Live GPU tick source in the probe boot (issue #922)

With the switch armed, the shim now installs a live D3D12 timestamp tick
source on the present pacer, so the same probe boot records GPU time: a local
WARP run of 120 frames wrote 119 `gpu_us` records (frame 0 has no previous
pair) and the session summary carried `gpu_frames=119 gpu_mean_us=45
gpu_p95_us=63 gpu_max_us=514`. The checked-in baseline
`tests/fixtures/frame-log-baseline.log` is still a v2 log without `gpu_us`, so
on CI the GPU p95 row still reports not compared against that baseline; the
compare tool reports the GPU rows as compared as soon as both logs carry
`gpu_us` (`gpu_compared: true`), and fails an over-budget delta. Refreshing the
baseline to a v3 log remains a separate change; the workflow step and its
budgets are unchanged by this issue.
<!-- BLACKWALL_NOTES_END frame-log/continuous-integration -->

## Tests

`tests/test_frame_log.cpp` (CTest target `test_frame_log`, `win32;cpu`) covers the header and
version rules (v1 and v2 accepted, any other refused), the record round trip,
malformed records, duplicate keys and non-ascending frame ids, the nearest-rank
percentiles and the three counters, the frame-period statistics against
hand-computed values for a steady, a hitched and a variable series (mean, p95,
p99, 1 percent low, max, hitch count, the strict threshold and its
configurability), the v2 session summary written on close with its refusals (v1
log, duplicate, misplaced, mismatched and malformed summaries), the v1 and v2
reads, timing windows on both sides of the threshold and their split at a gap,
the text and JSON reports (including the frame-period block and JSON version
2), the frame-time and frame-period threshold violations, the pacer's emission
on its even schedule with rebase, timeout and dropped flags, the effective
interval under a fixed interval and the smooth limiter, frame ids across a
reconfigure, the switch-off path through a child process, and the built tool's
exit codes, help exit, JSON-only stdout, the negative period delta budget and
mixed v1/v2 inputs over synthetic log files. It also covers session metadata:
identical sessions pass, each mismatch class exits 3, `--allow-mismatch`
proceeds, and older logs without metadata match anything. Issue #645 adds the
bottleneck verdict: a period-bound series returns `period-bound` with its
evidence and attributed slow frame, a compile spike in the same slow window
returns `compile-burst` ahead of `period-bound` (and one compile does not), a
series below the 60-frame minimum and an empty series return insufficient
evidence with no rule and no thread, the 60-frame boundary evaluates, every one
of the nine rules fires on its own input and all eight non-spike rules fire in
documented order, a 120-frame 25000 us period series with title CPU as the
larger share at or under 16667 us still returns `period-bound` (pure verdict and
writer-produced log), format/parse round trips, the writer emits the verdict before
the session summary, a log without the line parses as before with
`present == false`, and malformed, duplicated, misplaced or contradictory
verdict records are refused. `tests/test_frame_log_compare.cpp` (CTest target
`test_frame_log_compare`, `win32;cpu`) covers the comparison tool's verdict
output: period-bound for both logs, a recorded compile-burst verdict printed
ahead of period-bound with the compile line marked as a burst, a short series
printing insufficient evidence with no fired rule, a 25000 us period series with
title CPU as the larger half at or under 16667 us printed as `period-bound` and
never `within budget`, an older log judged from its records, and a malformed
verdict record making the tool exit 2. Issue #757 adds the schema v3
`gpu_us` round trip through format and parse, a v2 log accepted with the field
absent and `gpu_us` refused in a v1 or v2 record, malformed values refused, the
GPU statistics against hand-computed values (mean, p95, max) with the frame
period unchanged, the writer's optional GPU summary block and its refusals, the
bounded timestamp pair and `ResolveFrameGpuUs` with injected ticks, the pacer
recording the resolved `gpu_us` from the injected ticks, the GPU switch-off path
in a child process writing no `gpu_us`, the compare tool's GPU lines and delta
with the period block unmoved, and the Stage 4 bridge's optional `gpu_time`
field in both writers. Issue #855 adds the GPU p95 delta budget and the optional
GPU hitch threshold to `test_frame_log_compare`: a within-budget GPU delta
passing, an over-budget delta exiting 1 with the metric and delta named, a
faster GPU passing a zero budget, the GPU hitch counts in the text and JSON,
a negative GPU hitch threshold exiting 2, the v2-log-on-either-side cases
reported not compared with the named reason and the previous exit, the JSON
members on both sides of the budget, and the unchanged output with no GPU
option.

`tests/test_tools_gates.py` covers the checked-in frame-log baseline and the CI
gate step.

<!-- BLACKWALL_NOTES_START frame-log/stage4-report -->
## Judging a log as a Stage 4 report

`blackwall_bench --from-frame-log PATH` reads the same records and judges them
as a Stage 4 report (issue #650): the frame periods give the frame times, the
period sum gives the rendered and presented rates, and the rows a log cannot
carry are reported unmeasured. The report, the tier selection and the exit
codes are documented in [BENCHMARKS.md](BENCHMARKS.md) section 6.8. Issue #757
adds an optional measured field beside those rows: when the log's records carry
`gpu_us`, `TitleMeasurement::gpu_time` (`Stage4GpuTime`: frames, mean, p95 and
max in milliseconds) is filled and both writers print it (JSON `gpu_time`, text
`frame-log gpu time (ms)`); a log without `gpu_us` leaves the field unmeasured
and the report unchanged. It is not a Stage 4 metric row and does not enter any
gate.
<!-- BLACKWALL_NOTES_END frame-log/stage4-report -->
<!-- BLACKWALL_NOTES_START frame-log/entries -->

## Redaction before sharing a log (issue #780)

A frame log names no title, yet a log a contributor pastes or attaches can
still carry a user folder path, a token or an account id from the surrounding
run. [`CRASH_EVIDENCE.md`](CRASH_EVIDENCE.md#log-redaction-rules-and-the-local-support-bundle-issue-780)
defines the redaction classes, the local support bundle layout and its caps,
and the optional offline checker
[`tools/redaction_check.py`](../tools/redaction_check.py) applies those rules to
one local file and names every rule it used, with a fixture under
`tests/fixtures/redaction/`. The session metadata comment line above is written
to need no redaction, and redaction still runs over a bundle before it leaves
the machine. Nothing uploads a log automatically.

## Pacer waits and the scheduled frame-event timer (issue #851)

The present pacer gives the hardware vblank wait a deadline and delivers a
scheduled frame event from one pacer-owned timer. `PacingConfig::vblank_timeout_us`
is the deadline in microseconds (zero, the default, derives two frame intervals;
a positive value is capped at one second). The pacer runs the injected vblank
hook on its own waiter thread and joins it with a bounded wait, so a display that
stops answering no longer holds the title thread with no bound. A wait that hits
the deadline is counted in `PacingTelemetry::vblank_timeouts` (and in
`vblank_failures`, which the shim's `D3D12XBOX_PRESENT_PACING_STATS::VblankFailures`
reports without an ABI layout change), the output is marked unavailable for the
schedule, and the frame opens on the runner's timer. A frame that timed out this
way is logged with `present_mode=software`; its record's `timeout` flag still
comes only from the `timed_out` argument `EndFrame` receives (a present or fence
wait the caller bounded), so the vblank timeout is a pacer telemetry counter and
a path change, not a rewrite of the record's period fields. `cpu_us`,
`gpu_wait_us` and `gpu_us` keep their meanings.

A scheduled frame event (`ScheduleFrameEventX`) is armed at the frame origin and
signalled by one pacer-owned timer thread at origin plus offset. The pending
queue holds one slot: a later origin replaces the previous deadline and handle
rather than queueing or creating a timer per call. The frame-event wait call
returns at the origin without sleeping to the offset or signalling the event
inside itself, so a worker or audio thread waiting on the handle is released
while the title thread is elsewhere. The timer sleeps on the pacer's own clock
(the injected clock in a device-free test) and wakes on a re-arm or stop.
`PresentPacer` stops its timer thread and bounded waiter on destruction.

The section documents the pacer's own behaviour; the frame log schema is
unchanged, so a log written with or without these paths parses and compares as
before. *Honest notes:* no retail title was measured; the timer thread's waits
are real-time condition-variable waits against the injected clock, so offset
delivery is bounded by host timer resolution; a vblank hook that never returns
leaves its waiter thread parked and detached until the pacer dies; and no shader
stage is touched, so `dxil.dll` validation is unchanged.

## Hardware GPU lane: Stage 4 benchmark and the armed probe frame log (issue #743)

The manual `live-gpu-windows` lane (runner labels `self-hosted`, `windows`,
`x64`, `gpu`) runs the Stage 4 benchmark on the hardware adapter with
`blackwall_bench.exe --present-swapchain --budget-tier 30fps --require-targets
--json stage4-hw-30fps.json`. The frame log writer lives in the runner's
present path rather than in `blackwall_bench`, so the lane arms the frame log
on the synthetic probe boot on the hardware adapter instead:
`blackwall.exe boot ./build/packages/default_boot_probe --gpu --frames 120`
with `BLACKWALL_FRAME_LOG=1` and `BLACKWALL_FRAME_LOG_PATH=stage4-hw-frame-log.log`,
then checks the file is non-empty. The frame log, the Stage 4 report and the
doctor JSON are uploaded as the `live-gpu-windows-evidence` artifact with
`if: always()`. The armed probe boot step carries `if: always()` as well, so
the frame log is produced even when the gpu CTest or the benchmark failed.
The performance gate runs with `--report-only` until a hardware
host-class baseline is recorded, and its log states so
(`stage4-perf-gate: REPORT-ONLY`).

## Live GPU timestamp tick source (issue #922)

The present pacer's GPU tick source is no longer injected only: with
`BLACKWALL_FRAME_LOG_GPU_US=1` the shim installs a live D3D12 source on the
shared pacer. `FrameGpuTickAdapter` (`include/blackwall/gpu/pass_profiler.h`,
`src/gpu/pass_profiler.cpp`) is the device-free half over the `FrameGpuQueryPort`
interface: it polls the previous frame's pair, records the new frame's begin
timestamp, answers the previous pair's begin and end ticks and counts a refused
or unavailable frame, reusing `FrameGpuTimestampPair` for the frequency,
disjoint and span-over-ceiling refusals. `LiveFrameGpuSource` in
`src/shims/d3d12_xs_shim.cpp` backs the port with one bounded two-slot
timestamp query heap, a 16-byte readback buffer, a fence and two short direct
command lists on the presenting queue (the handle present path creates its own
direct queue), records slot 0 at the frame origin and slot 1 after the frame's
submissions, resolves both into the readback and signals the fence; the next
frame polls that fence without waiting and maps only after it passed, so frame
N carries the pair frame N-1 recorded. A missing timestamp frequency or a failed
heap, resource, allocator, list or fence releases what it made and leaves no
query heap or readback behind. The `[STATS]` line carries `framegpu_ok=` and
`framegpu_refused=` through `FormatFrameGpuTickStatsFields`
(`include/blackwall/gpu/d3d12_xs_abi.h`); both stay zero with the switch off.

`tests/test_frame_log.cpp` covers the adapter device-free over injected query
results: a normal pair, a disjoint answer, a frequency change, a span at and
below the 10 second ceiling, an unsupported adapter and a null port; the
adapter through the real pacer with the frame log armed in a child process
(`gpu_us` 2500 us and 2000 us on two records, the session
`gpu_frames=2 gpu_mean_us=2250 gpu_p95_us=2500 gpu_max_us=2500`); and an
unsupported adapter writing no `gpu_us` record and no GPU session block.
`tests/test_d3d12_present_pacing.cpp` checks the `[STATS]` field text and a
fresh WARP child where 11 of 12 records carry `gpu_us` and the session block
matches. A 120-frame WARP probe boot with the switch armed wrote 119 `gpu_us`
records and that session block; the same boot with the switch off wrote none.
## Late session update: render size and selected adapter (issue #934)

The session metadata comment line is built at boot, before the guest creates its
swap chain, so its `resolution` was always `unknown` and its `adapter` was the
boot device probe description rather than the adapter the title selected. The
frame log now carries one additive late session update comment line once the
title's swap chain exists:

```
blackwall-frame-log v3
# blackwall-frame-log session schema=1 build_id=cl-1234 adapter=Gen9 resolution=unknown target_fps=60 switches=BLACKWALL_FRAME_LOG=1 session_start_utc=2026-12-17T12:00:00Z
#session_update schema=1 resolution=1920x1080 adapter=Gen9
frame=0 cpu_us=500 gpu_wait_us=0 present_mode=software pacing_target_us=16667 flags=none
```

The line is a `#` comment, so an older reader skips it as it skips any other
comment, and an older log without it parses and compares exactly as before. Its
tokens are `key=value` pairs split on single spaces with the same no-space
charset as the session line: `schema` (currently `1`), `resolution` (`WxH`) and
`adapter` (the selected device adapter description). `schema=2`, a missing,
repeated or unknown key, or a value that breaks the encoding is a read error
rather than a skipped comment.

`UpdateFrameLogSessionSwapchain(width, height, adapter)`
(`include/blackwall/runtime/frame_log_session.h`,
`src/runtime/frame_log_session.cpp`) is the one process-wide hook. It records
the first known non-zero extent and the sanitized adapter description once;
later calls are ignored. `src/shims/d3d12_xs_shim.cpp` remembers the selected
DXGI adapter description at device creation and calls the hook inside
`EnsurePresentSwapChain` when the swap chain exists and its back-buffer extent
is known. A boot whose swap chain never exists never calls the hook: the session
line keeps `unknown` and no update line is written.

`FrameLogWriter` emits the update line once, beside the session metadata line:
right after the session line when the update is already known when the writer
opens, or before the next frame record or the close records when the update
arrives later. A log that carries no session metadata line discards the pending
update, so a gate-off boot stays byte-identical. `FrameLogSessionMetadata`
carries the parsed update on `late_update`, and the parser applies its
`resolution` and `adapter` over the boot values. `CompareFrameLogSessionMetadata`
prefers the late values, so `blackwall_frame_log_compare` reports a late
resolution or adapter mismatch with exit 3 while two logs with matching late
values pass; an older log without the line keeps its session values, including
`unknown`.
## Burst flight recorders: CPU frame-gap ring and GPU 4-frame burst (issue #1000)

Two class B switches arm zero-overhead-when-idle burst recorders beside the
frame log. Both are off by default; with a switch unset its hot-path helper is
one relaxed atomic load and a return, and no file, thread or allocation is made.

`BLACKWALL_CPU_FLIGHT_RECORDER=1` (exact `1`, read once per process) arms
`CpuFlightRecorder` (`include/blackwall/runtime/frame_log.h`,
`src/runtime/frame_log.cpp`). The frame hot path writes one slot of a fixed
64-frame atomic ring per frame: the frame index, a monotonic timestamp, the gap
since the previous frame and the pre-submit gap. The write is lock-free and
allocates nothing. `PresentPacer::EndFrame` feeds the process recorder with the
frame gap since the previous closed frame and the frame's own post-slot work as
the pre-submit gap.

A frame gap strictly over 33500 us (33.5 ms) or a pre-submit gap strictly over
20000 us (20 ms) is an anomaly. While the 1000 ms cooldown has not elapsed the
anomaly is counted as suppressed and dropped. Otherwise the ring is copied
oldest-first into a two-slot lock-free mailbox: an empty slot is claimed with a
compare-exchange, and when both slots are full the older one is overwritten and
the drop counted. A background formatter thread drains the mailbox into one
bounded `[Blackwall][cpu-flight]` block (a header line carrying the snapshot
sequence, triggering frame and gaps, then one line per recorded frame) and sends
it to stderr, or to the sink an owner installed. `TriggerSnapshot` takes an
explicit armed snapshot that bypasses the gap thresholds.

`BLACKWALL_GPU_FLIGHT_RECORDER=1` (exact `1`, read once per process) arms
`GpuBurstFlightRecorder` (`include/blackwall/gpu/live_frame_capture.h`,
`src/gpu/live_frame_capture.cpp`). It keeps a fixed four-frame seqlock ring of
the command, barrier and pass nodes a submission records, each frame bounded at
128 nodes with the overflow counted instead of dropped silently. The shim's
submission path notes each `ExecuteCommandLists` as a command and closes the
frame, its barrier path notes each transition barrier and its marker path notes
a decoded marker as a pass (`src/shims/d3d12_xs_shim.cpp`). Each note call is a
single relaxed atomic load when the recorder is idle: no allocation, no lock, no
clock read. A device-removed drop at submission raises the anomaly, which arms
the following four frames whether or not the switch is on; the fourth frame
closes the burst, formats it once through `FormatGpuBurstSnapshot` (one
`[Blackwall][gpu-flight]` header, one line per captured frame and one per node)
and returns the hot path to idle. `Snapshot()` copies the ring oldest-first
without a lock.

The bounded formats are deliberately generic: frames, timestamps, gaps, node
kinds and resource keys, no title, package or capture name. The `BLACKWALL_CPU_FLIGHT_RECORDER`
and `BLACKWALL_GPU_FLIGHT_RECORDER` rows in `docs/ENV_SWITCHES.md` and
`src/runtime/settings_catalog.cpp` carry the switches, and both are classified
runtime-only in `WarmEnvSwitchClassifications`.
## Counted upload byte give-back on a mid-read texture release (issue #1206)

The memory telemetry fragment the `[STATS]` line carries (`FormatMemoryTelemetry`)
gains two fields: `upload_bytes_returned` and `upload_release_returns`. They are
printed only once a texture release returned counted upload bytes to the upload
queue, so a run with no give-back prints the line it printed before.

The figures come from the counted upload byte ledger of the coherence module
(`blackwall::gpu::UploadByteGiveBack`, `include/blackwall/gpu/coherence.h`,
`src/gpu/coherence.cpp`). Each texture's counted upload bytes live in one
`CountedUploadRecord` in an injected `CountedUploadStore`: the bytes the queue
counts for the texture, the reads of it still in flight, and whether its release
already ran. `Charge` adds a texture's upload bytes to the queue, `BeginRead`
and `CompleteRead` follow its reads (the last read to complete lets the
texture's bytes leave the queue as a drain, not a give-back), `RollFrame` starts
the next frame's count at zero while the records stay for reads still in
flight, and `Release` returns the remaining counted bytes to the queue when a
read of the texture is still in flight. The give-back is clamped to the bytes
the queue holds, so the queue never goes negative; a double release, a release
with no read in flight and an unknown id return nothing and count no give-back.

`TexturePoolAllocator::SetUploadByteLedger` binds the ledger to the texture
release path, so every placement `Free` or `Evict` releases is handed to the
ledger after the pool lock drops. With no ledger bound the release path is
unchanged. There is no switch, no settings catalog row and no warm cache row:
the give-back is the correct accounting and adds nothing to the line until a
release returns bytes. `upload_bytes_returned` is the process-wide total of
bytes returned and `upload_release_returns` the number of mid-read releases that
ran the give-back.
<!-- BLACKWALL_NOTES_END frame-log/entries -->
