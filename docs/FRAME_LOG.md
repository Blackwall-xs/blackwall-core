# Frame Log and Comparison Tool

Issue #529. The runner can write a small versioned text log with one line per
presented frame, and `blackwall_frame_log_compare` compares two logs offline:
frame-time percentiles, timeout and pacing-miss counts, and the synthetic timing
windows where one run differs from the other by more than a threshold.

Nothing here names a title, a package or a capture. A record is the runner's own
frame schedule, and the comparison runs on any host with no device, no clock and
no title.

## Switches

Both switches live in the runner switch table in
[`ENV_SWITCHES.md`](ENV_SWITCHES.md), and read in
`src/runtime/frame_log.cpp` and `src/gpu/present_pacing.cpp`.

| Name | Default | Effect |
| :--- | :--- | :--- |
| `BLACKWALL_FRAME_LOG` | off | Exact `1` arms the per-frame log. Absent, empty or any other value leaves it off and no file is opened. Read once per process. |
| `BLACKWALL_FRAME_LOG_PATH` | unset (off) | File the log is written to when `BLACKWALL_FRAME_LOG=1`. An empty or unset path leaves the log off even with the switch on. |

The switch is a class B change: with it off, `PresentPacer::EndFrame` writes
nothing and the pacer reads no extra clock.

## Where a record comes from

`PresentPacer::EndFrame` (`src/gpu/present_pacing.cpp`) appends one record per
closed frame when the switch is armed. The pacer's own clock and slot grid give
every value:

| Field | Meaning |
| :--- | :--- |
| `frame` | 0-based index of the closed frame: the presents and refusals the pacer has closed before it. |
| `cpu_us` | Microseconds from the frame's pacing slot to the end of its present. For a title that waits for the frame origin first, this is the frame's own CPU time. |
| `gpu_wait_us` | Microseconds the frame waited behind the schedule: its slot minus the end of the previous present, never negative and 0 for the first frame. `cpu_us + gpu_wait_us` is the frame period. |
| `present_mode` | `unpaced`, `software` or `vblank`: the pacing path the frame took (the pacer's own `PacingPath`). |
| `pacing_target_us` | The pacing interval in microseconds, 0 when the frame was unpaced. |
| `flags` | `none`, or `dropped`, `timeout` or `dropped+timeout` joined with `+`. `dropped` is a present the host refused. `timeout` is a frame whose slot had already elapsed when it began, so the pacer counted at least one missed slot. |

## Schema, version 1

One header line, then one line per frame. Fields are `key=value` tokens separated
by single spaces and always written in this order, though a reader accepts any
order:

```
blackwall-frame-log v1
frame=0 cpu_us=500 gpu_wait_us=0 present_mode=software pacing_target_us=16667 flags=none
frame=1 cpu_us=10499 gpu_wait_us=49501 present_mode=software pacing_target_us=16667 flags=timeout
frame=2 cpu_us=0 gpu_wait_us=6168 present_mode=software pacing_target_us=16667 flags=dropped
```

Values are unsigned decimal microseconds; `present_mode` is one of the three
words above. A reader refuses any header other than `blackwall-frame-log v1`, and
refuses a record with a missing key, an unknown key, a non-decimal number or an
unknown mode or flag. Blank lines and lines starting with `#` are skipped, so a
tool may prepend a comment without breaking the reader.

The values above are made up to show the shape; they are not a measurement.

## Comparison tool

`blackwall_frame_log_compare` is built with the rest of the tree (it lives beside
the other offline tools, `src/bench/frame_log_compare_main.cpp`):

```sh
blackwall_frame_log_compare --baseline base.log --candidate cand.log [options]
```

| Option | Effect |
| :--- | :--- |
| `--window-threshold-us N` | Frame-time delta, in either direction, above which a frame joins a timing window. Default 2000. |
| `--max-median-delta-us N` | Exit 1 when the candidate median exceeds the baseline median by more than N microseconds. |
| `--max-p95-delta-us N` | Exit 1 when the candidate p95 exceeds the baseline p95 by more than N microseconds. |
| `--max-windows N` | Exit 1 when more than N timing windows are found. |
| `--json PATH` | Also write the report as JSON (`-` writes it to stdout). |
| `--quiet` | Print only the threshold verdict lines. |

Exit status: `0` no requested threshold was exceeded, `1` a requested threshold
was exceeded, `2` usage or read error. A request with no threshold option exits 0.

### What it prints

- For each log: frame count, median, p95 and p99 frame time (`cpu_us`), the
  timed-out frame count (frames flagged `timeout`), the pacing-miss count (frames
  whose `cpu_us` is over a non-zero `pacing_target_us`) and the dropped count.
- The delta of median, p95 and p99 between the two logs.
- The synthetic timing windows: maximal runs of consecutive frames present in
  both logs whose frame-time delta (candidate minus baseline) is over the
  threshold in either direction, with the first and last frame index, the frame
  count, the first and last frame's sample values in each log, and the signed
  peak delta of the window. A gap or a frame under the threshold closes the
  window.
- One `threshold exceeded:` line per violated threshold, or `thresholds: ok`.

Percentiles use nearest rank, the rule the harness's frame-time report uses:
the sample at `ceil(p * n)` in the ascending set (`src/bench/statistics.h`).

The JSON form carries the same numbers under `baseline`, `candidate`,
`delta_us`, `windows`, `thresholds_exceeded` and `violations`, with
`"schema": "blackwall-frame-log-compare"` and `"version": 1`.

Both forms are deterministic: identical inputs give identical output, since the
tool reads no clock, no environment and no host state.

## Tests

`tests/test_frame_log.cpp` (CTest target `test_frame_log`) covers the header and
version refusal, the record round trip and malformed records, the nearest-rank
percentiles and the three counters, timing windows on both sides of the threshold
and their split at a gap, the text and JSON reports, the threshold violations,
the pacer's emission with timeout and dropped flags, and the built tool's exit
codes over synthetic log files.
