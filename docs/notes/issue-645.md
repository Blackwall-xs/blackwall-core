# Doc notes for issue 645

[[entry]]
title = Bottleneck verdict record in the frame log and comparison tool (Issue #645, n/add-a-bottleneck-verdict-record-to-the-frame-log-and-verify
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 64
text <<BLACKWALL_TEXT
- [x] **Bottleneck verdict record in the frame log and comparison tool ([Issue #645](https://github.com/Blackwall-xs/blackwall-core/issues/645), `n/add-a-bottleneck-verdict-record-to-the-frame-log-and-verify`):** the frame log carried per-frame samples, session metadata and frame-period statistics, and nothing stated which limiter owned the run. **The pure verdict.** `include/blackwall/runtime/frame_log.h` and `src/runtime/frame_log.cpp` add `BottleneckRunSummary` (frame-period series, optional per-frame CPU split and compile counts, dropped/timeout flag counts, optional I1 wait-time evidence and draw counts), `EvaluateBottleneckVerdict` with fixed documented thresholds and nine ordered rules (`compile-burst`, `present-timeout`, `present-dropped`, `runner-wait`, `title-wait`, `period-bound`, `title-cpu-bound`, `draw-bound`, `slow-frame`), each fired rule carrying compact evidence; the verdict names the primary thread and whether it is a title thread or a runner thread, attributes the slowest frame, and reports background compiles on their own line. Below the 60-frame minimum the verdict is `insufficient_evidence` with no rule and no guessed thread. **The record and tool.** `FrameLogWriter::Finish()` writes the optional `verdict` line before the session summary; `ParseFrameLogVerdict` and the new combined `ParseFrameLogText`/`ReadFrameLogFile` overloads read it, and a log without the line parses as before with `present == false`. `blackwall_frame_log_compare` prints each log's recorded verdict (or the verdict recomputed from the records for an older log): primary rule, thread and role, every fired rule with its evidence, the attributed slow frame and a `background compiles:` line. `docs/FRAME_LOG.md` carries the thresholds, the nine-rule table and the record format; no sampling was added and the playability evidence record is not changed. Verified in `test_frame_log` (`win32;cpu`) and the new `test_frame_log_compare` (`win32;cpu`): period-bound series, compile burst ahead of period-bound in the same slow window (one compile does not fire), the 60-frame boundary and short/empty series as insufficient evidence, every rule on its own input and eight rules firing in documented order, format/parse round trips, writer emission before the summary, old-log parsing, malformed or misplaced verdict records refused, and the comparison tool's verdict, compile and insufficient-evidence output plus the malformed-record exit 2. **221/221** Windows CTest targets on the merged base `origin/main` at `2abec005` (220 Windows targets: 216 `blackwall_add_test` names plus 4 literal `add_test` blocks) plus this slice's `test_frame_log_compare` (217 `blackwall_add_test` names plus 4 literal blocks) and `test_frame_log` relabelled from `win32;gpu` to `win32;cpu`; 229 managed targets (221 `win32`, 8 `linux-safe`, 58 `cpu`, 171 `gpu`, 9 `vulkan`). Phase E stays 100% (10.0% weighted); weighted total recalculated: 35.0 + 25.0 + 15.0 + 15.0 + 10.0 = 100.0% Total AAA Title Readiness. *Honest gaps:* the verdict is not carried into the playability evidence record (`src/bench/playability.cpp` is unchanged); wait-time and draw-count inputs are accepted by the pure function but no live producer feeds them into the frame log writer yet, so the writer's recorded verdict uses periods and flags only; and no retail title was run - the evidence is the synthetic series and the built offline tools.

BLACKWALL_TEXT

[[entry]]
title = Bottleneck verdict record (issue #645)
doc = docs/FRAME_LOG.md
section = frame-log/bottleneck-verdict
order = 1
text <<BLACKWALL_TEXT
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
BLACKWALL_TEXT

[[entry]]
title = Issue #645 (n/add-a-bottleneck-verdict-record-to-the-frame-log-and-verify
doc = docs/HANDOFF.md
section = handoff/milestones
order = 2
text <<BLACKWALL_TEXT
* **Issue #645 (`n/add-a-bottleneck-verdict-record-to-the-frame-log-and-verify`):** the frame log now carries an optional `verdict` record and `blackwall_frame_log_compare` prints the bottleneck verdict. `EvaluateBottleneckVerdict` (`include/blackwall/runtime/frame_log.h`, `src/runtime/frame_log.cpp`) is a pure function over a summarized run with fixed thresholds and nine ordered rules (`compile-burst`, `present-timeout`, `present-dropped`, `runner-wait`, `title-wait`, `period-bound`, `title-cpu-bound`, `draw-bound`, `slow-frame`), each carrying evidence; it names the thread and role (title or runner), attributes the slowest frame and reports background compiles on their own line, and answers insufficient evidence below 60 frames without guessing. `FrameLogWriter::Finish()` writes the verdict line before the session summary; an old log without the line parses as before with `present == false`. The comparison tool prints each log's recorded verdict, or recomputes it from the records for an older log. `docs/FRAME_LOG.md` has the rule table and record format. Covered by `test_frame_log` (`win32;cpu`) and the new `test_frame_log_compare` (`win32;cpu`): period-bound, compile burst ahead of period-bound, short-series insufficient evidence, all nine rules and order, format/parse round trips, old-log parsing, malformed record refusals and tool output/exit 2. One new CTest target over the merged base `origin/main` at `2abec005` (220 Windows targets, 228 managed: 220 `win32`, 8 `linux-safe`, 56 `cpu`, 172 `gpu`, 9 `vulkan`): **221/221** Windows targets (217 `blackwall_add_test` names plus 4 literal blocks) and 229 managed targets (221 `win32`, 8 `linux-safe`, 58 `cpu`, 171 `gpu`, 9 `vulkan`, `test_frame_log` moved to `win32;cpu`). Class B: the verdict record is written only while the off-by-default `BLACKWALL_FRAME_LOG=1` switch is armed, and the comparison tool's output is additive and offline; the playability evidence record is unchanged. *Honest gaps:* the verdict is not carried into the playability evidence record; wait-time and draw-count evidence has no live producer into the writer yet; no retail title was run.
BLACKWALL_TEXT
