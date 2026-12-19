# Doc notes for issue 652

[[entry]]
title = CI runs a synthetic title with the frame log armed and gates on the comparison
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 71
text <<BLACKWALL_TEXT
- [x] **CI runs a synthetic title with the frame log armed and gates on the comparison ([Issue #652](https://github.com/Blackwall-xs/blackwall-core/issues/652), `n/run-a-synthetic-title-with-the-frame-log-armed-and-gate-on`):** CI ran the frame log only through unit tests with injected clocks, so a regression in record emission, the flag mapping or the session summary, and the comparison tool's exit codes, passed unexercised. **The probe.** `tests/synthetic_games/default_boot_probe/main.cpp` bounds its present loop by `BLACKWALL_MAX_FRAMES` (published by `blackwall boot --frames N`, default one frame so the earlier one-frame tests are unchanged) and requests the 60 Hz interval in microseconds, giving 120 records and the session summary in about two seconds. **The CI step.** In `.github/workflows/ci.yml` `build-and-test`, after the two CTest runs, `blackwall boot ./build/packages/default_boot_probe --warp --frames 120` runs with `BLACKWALL_FRAME_LOG=1` and `BLACKWALL_FRAME_LOG_PATH=frame-log-probe.log`, then `blackwall_frame_log_compare --baseline tests/fixtures/frame-log-baseline.log --candidate frame-log-probe.log --max-period-p95-delta-us 20000 --max-hitch-delta 3 --json frame-log-report.json --quiet`; an exit 1 fails the job and the `frame-log-report` artifact keeps the JSON version 2 report and the candidate log even on failure. **The baseline.** `tests/fixtures/frame-log-baseline.log` is a plain-text v2 log of 120 records from a WARP probe run with no session metadata line (comparable once issue #649 lands without `--allow-mismatch`), no title identifier and no user path. **Tests and docs.** `tests/test_tools_gates.py` checks the baseline against the reader rules and the workflow step against the compare tool, the baseline path, the fixed frame count and the artifact name; `docs/FRAME_LOG.md` and `docs/HANDOFF.md` section 1 document the job. No new CTest target: 222/222 Windows CTest targets and 230 managed targets (222 `win32`, 8 `linux-safe`, 59 `cpu`, 171 `gpu`, 9 `vulkan`), unchanged by this PR from the merged `origin/main` at `375549a5` (PR #737, issue #645, adds `test_frame_log_compare`; PR #781, issue #760, adds no CTest target; PR #729, issue #650, adds `test_frame_log_report` as target 222; and PR #782, issue #741, adds no CTest target). Local verification in a Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`: three 120-frame WARP probe runs exited 0 with 120 records, period p95 16669 us and 0 hitches; the compare tool exited 0 against the baseline and wrote a valid JSON version 2 report. *Honest gaps:* the baseline and the threshold budgets were recorded on a local WARP run, not on `windows-latest`, so the workflow step is verified by the pull request run rather than locally; and no retail title was run.
BLACKWALL_TEXT

[[entry]]
title = Continuous integration (issue #652)
doc = docs/FRAME_LOG.md
section = frame-log/continuous-integration
order = 1
text <<BLACKWALL_TEXT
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
BLACKWALL_TEXT

[[entry]]
title = Issue #652 (n/run-a-synthetic-title-with-the-frame-log-armed-and-gate-on)
doc = docs/HANDOFF.md
section = handoff/milestones
order = 16
text <<BLACKWALL_TEXT
* **Issue #652 (`n/run-a-synthetic-title-with-the-frame-log-armed-and-gate-on`):** CI now arms the frame log on a booted synthetic title and gates the comparison tool. In `build-and-test`, after the two CTest runs, `blackwall boot ./build/packages/default_boot_probe --warp --frames 120` runs under WARP with `BLACKWALL_FRAME_LOG=1` and `BLACKWALL_FRAME_LOG_PATH=frame-log-probe.log`; the probe presents a bounded frame loop read from `BLACKWALL_MAX_FRAMES` (default one frame, so the existing one-frame tests are unchanged) at a 60 Hz interval, giving 120 records and the session summary. `blackwall_frame_log_compare` then runs against `tests/fixtures/frame-log-baseline.log` with `--max-period-p95-delta-us 20000 --max-hitch-delta 3 --json frame-log-report.json --quiet`, so a threshold violation exits 1 and fails the job; the `frame-log-report` artifact keeps the JSON version 2 report and the candidate log even on failure. The baseline is a plain-text v2 log of 120 records from a WARP probe run, with no session metadata line (it stays comparable once issue #649 lands without `--allow-mismatch`), no title identifier and no user path. `tests/test_tools_gates.py` checks the baseline against the reader rules and the workflow step against the tool, baseline and fixed frame count. `docs/FRAME_LOG.md` documents the job. No new CTest target: 222/222 Windows CTest targets, 230 managed targets (222 `win32`, 8 `linux-safe`, 59 `cpu`, 171 `gpu`, 9 `vulkan`), unchanged by this PR from the merged `origin/main` at `375549a5` (PR #737, issue #645, adds `test_frame_log_compare`; PR #781, issue #760, adds no CTest target; PR #729, issue #650, adds `test_frame_log_report` as target 222; and PR #782, issue #741, adds no CTest target).
BLACKWALL_TEXT

