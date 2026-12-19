#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/stage4_bench_retry.py - bounded retry wrapper for the Stage 4 bench gate (issue #887).

The `stage4-bench` CI job runs `blackwall_bench --json` and then
`tools/stage4_perf_gate.py --report` on the shared `windows-latest` runner,
which can produce a single anomalous frame-time sample (PR #881 measured
`frame_time_p99_ms` 103.448 ms against the 45 ms ceiling while the mean, cache,
budget tier and measured-per-title checks all passed; a rerun on the same head
measured 14.9-15.6 ms and passed). This wrapper runs one bench command plus its
gate command as one attempt, up to `--attempts` attempts in total (bounded to 3),
and accepts the first attempt whose gate exits 0.

Thresholds, tolerances and the baseline are untouched: the wrapper only decides
whether another fresh bench run is attempted, and a deterministic regression
fails every attempt. Each attempt writes its report through the bench command to
the same path, so the report left behind is the accepted attempt, or the last
attempt when all fail, exactly as the artifact upload expects. Every attempt is
recorded in the job log with its report path, its verdict and the failing gate
lines.

Usage:

    python tools/stage4_bench_retry.py --attempts 3 --report stage4-bench.json \
        --bench "./build/blackwall_bench.exe --title blackwall-synthetic --frames 60 --json stage4-bench.json" \
        --gate "python tools/stage4_perf_gate.py --report stage4-bench.json"

Exit status:
  0 - an attempt passed (bench and gate both exited 0)
  1 - every attempt failed, or the bench command could not run
  2 - usage error (unparseable command, attempts outside 1..3)
  any other non-zero - the last gate's own exit status when every gate failed

Standard library only. Commands are split POSIX-style with shlex, so use
forward slashes for paths (the workflow does).
"""

import argparse
import re
import shlex
import subprocess
import sys

# Upper bound the issue sets: up to 3 attempts total per gate.
DEFAULT_ATTEMPTS = 3
MAX_ATTEMPTS = 3
MIN_ATTEMPTS = 1

EXIT_OK = 0
EXIT_FAIL = 1
EXIT_USAGE = 2

# Lines the gate prints for a failing rule: a regressed metric row, a failed
# cache, tier, memory or coverage status, or the final verdict line.
_FAILING_LINE = re.compile(
    r"(status=REGRESSED\b|status=FAILED\b|stage4-perf-gate: (FAIL|ERROR|NO-HOST-CLASS))"
)


class RetryUsageError(Exception):
    """A command line the wrapper cannot run."""


def tokenize(text, what):
    """Split one command string into an argument vector."""
    try:
        tokens = shlex.split(text, posix=True)
    except ValueError as error:
        raise RetryUsageError("cannot parse %s command %r: %s" % (what, text, error))
    if not tokens:
        raise RetryUsageError("%s command is empty" % what)
    return tokens


def validate_attempts(attempts):
    """Refuse an attempt count outside the bounded range 1..3."""
    if not isinstance(attempts, int) or attempts < MIN_ATTEMPTS or attempts > MAX_ATTEMPTS:
        raise RetryUsageError(
            "attempts must be between %d and %d, got %r" % (MIN_ATTEMPTS, MAX_ATTEMPTS, attempts)
        )
    return attempts


def extract_failing_lines(output):
    """Return the stripped gate output lines that name a failing rule."""
    failing = []
    for raw in (output or "").splitlines():
        line = raw.strip()
        if line and _FAILING_LINE.search(line):
            failing.append(line)
    return failing


def _run(runner, argv):
    """Run one command capturing its combined output."""
    return runner(
        argv,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def _echo_output(output, echo):
    for line in (output or "").splitlines():
        echo("    " + line)


def run_attempt(attempt, attempts, bench_argv, gate_argv, report, runner, echo):
    """Run one bench plus gate attempt and return its record."""
    label = "stage4-bench-retry: attempt %d/%d report=%s" % (
        attempt,
        attempts,
        report or "<none>",
    )
    record = {
        "attempt": attempt,
        "report": report,
        "bench_exit": None,
        "gate_exit": None,
        "verdict": "",
        "failing": [],
        "exit_code": EXIT_FAIL,
    }
    echo("%s: running bench: %s" % (label, " ".join(bench_argv)))
    try:
        bench = _run(runner, bench_argv)
    except OSError as error:
        echo("%s: bench could not start: %s" % (label, error))
        record["verdict"] = "bench-failed"
        record["error"] = str(error)
        return record
    record["bench_exit"] = bench.returncode
    _echo_output(bench.stdout, echo)
    if bench.returncode != 0:
        echo("%s: bench exit %d: verdict=bench-failed" % (label, bench.returncode))
        record["verdict"] = "bench-failed"
        record["exit_code"] = EXIT_FAIL
        return record

    echo("%s: bench exit 0; running gate: %s" % (label, " ".join(gate_argv)))
    try:
        gate = _run(runner, gate_argv)
    except OSError as error:
        echo("%s: gate could not start: %s" % (label, error))
        record["verdict"] = "gate-failed"
        record["error"] = str(error)
        return record
    record["gate_exit"] = gate.returncode
    _echo_output(gate.stdout, echo)
    if gate.returncode == 0:
        record["verdict"] = "accepted"
        record["exit_code"] = EXIT_OK
        echo("%s: gate exit 0: verdict=accepted" % label)
        return record

    record["failing"] = extract_failing_lines(gate.stdout)
    record["verdict"] = "gate-failed"
    record["exit_code"] = gate.returncode
    echo(
        "%s: gate exit %d: verdict=gate-failed failing=%s"
        % (label, gate.returncode, "; ".join(record["failing"]) or "<none quoted>")
    )
    return record


def run_with_retries(
    bench_argv,
    gate_argv,
    attempts=DEFAULT_ATTEMPTS,
    report="",
    runner=subprocess.run,
    echo=print,
):
    """Run bench plus gate until one passes or the attempts are spent.

    Returns (passed, exit_code, records). The records hold one dict per attempt.
    """
    validate_attempts(attempts)
    records = []
    for attempt in range(1, attempts + 1):
        record = run_attempt(
            attempt, attempts, bench_argv, gate_argv, report, runner, echo
        )
        records.append(record)
        if record["verdict"] == "accepted":
            echo(
                "stage4-bench-retry: PASS on attempt %d/%d (report=%s)"
                % (attempt, attempts, report or "<none>")
            )
            return True, EXIT_OK, records
    last = records[-1]
    echo(
        "stage4-bench-retry: FAIL after %d attempt(s) (report=%s, last verdict=%s, exit %d)"
        % (attempts, report or "<none>", last["verdict"], last["exit_code"])
    )
    return False, last["exit_code"], records


def main(argv=None):
    parser = argparse.ArgumentParser(
        description=(
            "Run a Stage 4 bench command plus its performance gate up to a bounded "
            "number of attempts, accepting the first passing attempt."
        )
    )
    parser.add_argument(
        "--attempts",
        type=int,
        default=DEFAULT_ATTEMPTS,
        help="Total attempts, 1 to 3 (default: %d)." % DEFAULT_ATTEMPTS,
    )
    parser.add_argument(
        "--report",
        default="",
        help="Path of the report the bench writes and the gate reads (recorded in the log).",
    )
    parser.add_argument(
        "--bench",
        required=True,
        help="Bench command that writes the report (one shell-style string).",
    )
    parser.add_argument(
        "--gate",
        required=True,
        help="Gate command that judges the report (one shell-style string).",
    )
    args = parser.parse_args(argv)
    try:
        validate_attempts(args.attempts)
        bench_argv = tokenize(args.bench, "bench")
        gate_argv = tokenize(args.gate, "gate")
    except RetryUsageError as error:
        print("stage4-bench-retry: ERROR: %s" % error)
        return EXIT_USAGE
    passed, exit_code, _records = run_with_retries(
        bench_argv,
        gate_argv,
        attempts=args.attempts,
        report=args.report,
    )
    return EXIT_OK if passed else exit_code


if __name__ == "__main__":
    sys.exit(main())
