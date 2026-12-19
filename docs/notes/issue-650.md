# Doc notes for issue 650

[[entry]]
title = blackwall_bench --from-frame-log: judging a run frame log by the Stage 4 metrics and a budget tier (Issue #650, n/add-blackwell-bench-from-frame-lo...
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 69
text <<BLACKWALL_TEXT
- [x] **`blackwall_bench --from-frame-log`: judging a run frame log by the Stage 4 metrics and a budget tier ([Issue #650](https://github.com/Blackwall-xs/blackwall-core/issues/650), `n/add-blackwell-bench-from-frame-log-to-judge-a-run-frame-log`):** a real run's only frame telemetry is its frame log, and the Stage 4 report, targets and budget tiers read only the synthetic bench workload, so a playable run's frame time had no path into the measured-per-title gate. **The bridge.** `Stage4ReportFromFrameLog` (`include/blackwall/bench/targets.h`, `src/bench/targets.cpp`) builds a `TitleMeasurement` from `std::vector<FrameLogSample>` alone: the frame periods (`cpu_us + gpu_wait_us`) give `frame_time_mean_ms`, `frame_time_p95_ms` and `frame_time_p99_ms` through the frame log's own `SummarizeFramePeriods` rule (the frame-time row also carries `min_ms`, the nearest-rank `p50_ms` and the population deviation about the mean as `stddev_ms`, shared with the harness report through `statistics.h`), the log's time span (the sum of those periods, since a record carries durations and no timestamp) gives `rendered_fps` from the record count and `presented_fps` from the records without the `dropped` flag, and a gap in the frame ids or a dropped flag still counts its record. The log carries no copy traffic, no process memory and no resolution ladder, so `bytes_copied_per_frame`, `peak_rss_bytes`, `peak_commit_bytes`, `ladder_rungs` and `ladder_scaled_rungs` are listed in section 6.1 order as unmeasured with a frame-log reason, and the unmeasured row still fails the measured-per-title gate in `targets.cpp`. The adapter row carries `source` (`workload` for a harness run, `frame_log` for this report), written in the JSON beside `cache_mode` and as a column in the readable adapters table. `blackwall_bench --from-frame-log PATH` (`src/bench/main.cpp`) skips the workload and adapter enumeration, reads the log with `ReadFrameLogFile`, takes the `--title` id or files under the generic `frame-log` id, judges against the title profile or `--budget-tier 30fps|60fps`, honours `--require-targets` and `--no-stage4`, writes the same JSON and readable report and keeps exit codes 0 (with `--no-stage4`, because the unmeasured rows fail the gate), 1 (read or usage failure, including an empty `--from-frame-log` path) and 2 (Stage 4 gate failed). Verified in new `test_frame_log_report` (`win32;cpu`): hand-built steady and variable period logs against hand-computed mean, p95, p99 and both rates; a gap and a dropped flag still counting records; a truncated v1 and v2 log recomputing the same report; the ten metrics in section 6.1 order with frame-log reasons and the failed gate; both tiers' documented thresholds; determinism over two runs and the source in JSON and text; and the built CLI writing JSON and the readable form with all three exit codes. On the branch over the merged `main` at `62d2cae3` the CTest count was **222/222** (221 at that base, whose newest target is `test_frame_log_compare` from issue #645, plus `test_frame_log_report` from this branch; 217 `blackwall_add_test` names plus 4 literal blocks at that base, 218 plus 4 at the head; 230 managed targets: 222 `win32`, 8 `linux-safe`, 59 `cpu`, 171 `gpu`, 9 `vulkan`). *Honest gaps:* the two rates share one period series, so a log cannot separate a coalesced present from a paced one; the frame-log report never passes the measured-per-title gate because the log carries no copies, memory or ladder; and no retail title was run - the evidence is the unit and CLI tests. (Phase E stays at 100%; weighted total recalculated: 35.0 + 25.0 + 15.0 + 15.0 + 10.0 = 100.0% Total AAA Title Readiness)
BLACKWALL_TEXT

[[entry]]
title = Judging a log as a Stage 4 report
doc = docs/FRAME_LOG.md
section = frame-log/stage4-report
order = 1
text <<BLACKWALL_TEXT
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
BLACKWALL_TEXT

[[entry]]
title = Frame-log Stage 4 report and blackwall_bench --from-frame-log (issue #650, n/add-blackwell-bench-from-frame-log-to-judge-a-run-frame-log
doc = docs/HANDOFF.md
section = handoff/milestones
order = 14
text <<BLACKWALL_TEXT
* **Frame-log Stage 4 report and `blackwall_bench --from-frame-log` (issue `#650`, `n/add-blackwell-bench-from-frame-log-to-judge-a-run-frame-log`):** `Stage4ReportFromFrameLog` (`include/blackwall/bench/targets.h`, `src/bench/targets.cpp`) derives the whole frame-time row (mean, p95 and p99 over `cpu_us + gpu_wait_us` through `SummarizeFramePeriods`, plus the smallest period, the nearest-rank median and the population deviation about the mean, the same rules a harness row uses) and the two rates (record count and non-dropped record count over the period span) from a frame log, leaves the copy, memory and ladder rows unmeasured with frame-log reasons (the measured-per-title gate fails on them), and marks the adapter row `source = frame_log` (JSON beside `cache_mode`, a column in the readable adapters table). `blackwall_bench --from-frame-log PATH` (`src/bench/main.cpp`) skips the workload, honours `--title`, `--budget-tier`, `--require-targets` and `--no-stage4`, writes the same JSON and readable report and keeps exit codes 0/1/2; an empty path is a usage error (exit 1). Verified in new `test_frame_log_report` (`win32;cpu`). The merged tree (base `62d2cae3`) carries 222/222 CTest targets (230 managed targets: 222 `win32`, 8 `linux-safe`, 59 `cpu`, 171 `gpu`, 9 `vulkan`).
BLACKWALL_TEXT

[[entry]]
title = blackwall_bench --from-frame-log: judging a run frame log by the Stage 4 metrics and a tier (issue #650, n/add-blackwell-bench-from-frame-log-to-ju...
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 6
text <<BLACKWALL_TEXT
- [x] **`blackwall_bench --from-frame-log`: judging a run frame log by the Stage 4 metrics and a tier (issue `#650`, `n/add-blackwell-bench-from-frame-log-to-judge-a-run-frame-log`):** `Stage4ReportFromFrameLog` (`include/blackwall/bench/targets.h`, `src/bench/targets.cpp`) builds a `TitleMeasurement` from `std::vector<FrameLogSample>`: frame periods (`cpu_us + gpu_wait_us`) give the mean, p95 and p99 frame times through `SummarizeFramePeriods`, the period sum gives `rendered_fps` (record count) and `presented_fps` (non-dropped records), a gap or dropped flag still counts its record, and `bytes_copied_per_frame`, `peak_rss_bytes`, `peak_commit_bytes`, `ladder_rungs` and `ladder_scaled_rungs` stay unmeasured with frame-log reasons that fail the measured-per-title gate. The adapter row carries `source` (`workload` or `frame_log`), written in the JSON beside `cache_mode` and in the readable adapters table. `blackwall_bench --from-frame-log PATH` skips the workload and adapter enumeration, takes `--title` or the generic `frame-log` id, honours `--budget-tier`, `--require-targets` and `--no-stage4`, and keeps exit codes 0, 1 and 2. Verified in new `test_frame_log_report` (`win32;cpu`). On the merged `origin/main` at `62d2cae3` (221 Windows CTest targets and 229 managed targets at that base) this branch adds `test_frame_log_report` as target 222 for 230 managed targets: 222 `win32`, 8 `linux-safe`, 59 `cpu`, 171 `gpu`, 9 `vulkan`. Phase E stays 100% (10.0% weighted); weighted total recalculated to 100.0%.

BLACKWALL_TEXT
