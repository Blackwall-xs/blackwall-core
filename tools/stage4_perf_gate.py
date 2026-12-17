#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/stage4_perf_gate.py - Stage 4 performance regression gate.

Compares a Stage 4 bench JSON report (docs/BENCHMARKS.md section 4.1,
`blackwall_bench --json`) against the stored baseline in
`tools/stage4_baseline.json`. Validates the required fields of the report and
compares the mean and p99 frame times of every adapter against the baseline
targets using the documented tolerances, then prints plain-text deltas and
exits non-zero on a regression or a malformed report.

Usage:

    python tools/stage4_perf_gate.py --report stage4-bench.json \
        --baseline tools/stage4_baseline.json

Exit status:
  0 - every required field is present and no metric regressed beyond tolerance
  1 - malformed report or a regression was found

The baseline keeps, per metric, a target value (the ceiling from
docs/BENCHMARKS.md section 6.3 for `blackwall-synthetic`) and a tolerance
percentage. A cost (frame time) regresses when it rises above
`target * (1 + tolerance / 100)`. The same rule is applied to mean and p99
frame time on every adapter the report covers, because a gate a fast adapter
passes and a slow one misses has not been passed (docs/BENCHMARKS.md 6.2).
"""

import argparse
import json
import math
import os
import sys

SCHEMA = "blackwall.bench.title/1"

# Largest finite value the gate accepts as a measurement or a baseline target.
# A frame time in the trillions of milliseconds cannot be a real reading, so
# huge finite values are rejected the same way NaN and infinity are.
_MAX_REASONABLE_VALUE = 1.0e12

# Required top-level members of a Stage 4 JSON report.
REQUIRED_TOP = ("schema", "title_id", "adapters")
# Required members of every adapter row the gate reads frame times from.
REQUIRED_ADAPTER = ("description", "frame_time")
# Required members of the frame_time block.
REQUIRED_FRAME_TIME = ("mean_ms", "p99_ms")

# Stage 4 metrics the gate compares, in the order docs/BENCHMARKS.md 6.1 lists them.
# Both are costs: a larger value is worse, so the target is a ceiling.
METRICS = ("frame_time_mean_ms", "frame_time_p99_ms")

DEFAULT_TOLERANCE_PCT = 25.0


class GateError(Exception):
    """A malformed report or a baseline problem the gate cannot compare against."""


def load_json(path, what):
    try:
        with open(path, "r", encoding="utf-8") as handle:
            return json.load(handle)
    except (OSError, json.JSONDecodeError) as error:
        raise GateError("cannot read %s '%s': %s" % (what, path, error))


def require_mapping(value, what):
    if not isinstance(value, dict):
        raise GateError("%s is not an object: %s" % (what, value))
    return value


def require_list(value, what):
    if not isinstance(value, list):
        raise GateError("%s is not an array: %s" % (what, value))
    return value


def require_number(value, what):
    if not isinstance(value, (int, float)) or isinstance(value, bool):
        raise GateError("%s is not a number: %s" % (what, value))
    result = float(value)
    if not math.isfinite(result):
        raise GateError("%s is not finite: %s" % (what, value))
    if abs(result) > _MAX_REASONABLE_VALUE:
        raise GateError("%s is unreasonably large: %s" % (what, value))
    return result


def require_title_id(value, what):
    if not isinstance(value, str) or not value:
        raise GateError("%s is missing or not a non-empty string: %s" % (what, value))
    return value


def validate_report(report):
    """Return the list of adapters after validating required report fields."""
    require_mapping(report, "report")
    missing = [key for key in REQUIRED_TOP if key not in report]
    if missing:
        raise GateError("report is missing required field(s): %s" % ", ".join(missing))
    schema = report.get("schema")
    if not isinstance(schema, str) or schema != SCHEMA:
        raise GateError(
            "report schema %r is not %r" % (schema, SCHEMA)
        )
    require_title_id(report.get("title_id"), "report.title_id")
    adapters = require_list(report.get("adapters"), "report.adapters")
    if not adapters:
        raise GateError("report.adapters is empty: the report covers no adapter")
    for index, adapter in enumerate(adapters):
        require_mapping(adapter, "report.adapters[%d]" % index)
        missing = [key for key in REQUIRED_ADAPTER if key not in adapter]
        if missing:
            raise GateError(
                "report.adapters[%d] is missing field(s): %s"
                % (index, ", ".join(missing))
            )
        frame_time = require_mapping(adapter.get("frame_time"), "report.adapters[%d].frame_time" % index)
        missing = [key for key in REQUIRED_FRAME_TIME if key not in frame_time]
        if missing:
            raise GateError(
                "report.adapters[%d].frame_time is missing field(s): %s"
                % (index, ", ".join(missing))
            )
        for key in REQUIRED_FRAME_TIME:
            value = require_number(frame_time.get(key), "report.adapters[%d].frame_time.%s" % (index, key))
            if value <= 0:
                raise GateError(
                    "report.adapters[%d].frame_time.%s must be positive: %s"
                    % (index, key, value)
                )
    return adapters


def load_baseline(path):
    baseline = load_json(path, "baseline")
    require_mapping(baseline, "baseline")
    schema = baseline.get("schema")
    if not isinstance(schema, str) or schema != SCHEMA:
        raise GateError(
            "baseline schema %r is not %r" % (schema, SCHEMA)
        )
    require_title_id(baseline.get("title_id"), "baseline.title_id")
    metrics = baseline.get("metrics")
    if not isinstance(metrics, dict):
        raise GateError("baseline.metrics is missing or not an object")
    targets = {}
    for metric in METRICS:
        row = metrics.get(metric)
        if not isinstance(row, dict):
            raise GateError("baseline.metrics.%s is missing or not an object" % metric)
        target = require_number(row.get("target"), "baseline.metrics.%s.target" % metric)
        if target <= 0:
            raise GateError("baseline.metrics.%s.target must be positive: %s" % (metric, target))
        tolerance = row.get("tolerance_pct", DEFAULT_TOLERANCE_PCT)
        tolerance = require_number(tolerance, "baseline.metrics.%s.tolerance_pct" % metric)
        if tolerance < 0 or not math.isfinite(tolerance):
            raise GateError("baseline.metrics.%s.tolerance_pct must be finite and non-negative" % metric)
        targets[metric] = {"target": target, "tolerance_pct": float(tolerance)}
    return targets


def is_regression(metric, value, target, tolerance_pct):
    """Whether a cost regressed beyond its documented tolerance.

    A cost regresses when it rises above target * (1 + tolerance / 100).
    """
    ceiling = target * (1.0 + tolerance_pct / 100.0)
    return value > ceiling


def fmt_delta(value, target):
    delta = value - target
    pct = (delta / target * 100.0) if target else 0.0
    sign = "+" if delta >= 0 else "-"
    return "%s%g ms (%s%g%%)" % (sign, abs(delta), sign, abs(pct))


def metric_frame_time_key(metric):
    """Map a Stage 4 metric name to its frame_time block key."""
    if metric == "frame_time_mean_ms":
        return "mean_ms"
    if metric == "frame_time_p99_ms":
        return "p99_ms"
    raise GateError("unknown metric %r" % metric)


def evaluate(report, targets):
    """Return (passed, lines) comparing every adapter against the baseline."""
    adapters = validate_report(report)
    lines = []
    passed = True
    title = report.get("title_id", "<unknown>")
    lines.append("Stage 4 performance gate for title %r" % title)
    lines.append("baseline targets: mean_ms=%g p99_ms=%g (tolerance %g%%)"
                 % (targets["frame_time_mean_ms"]["target"],
                    targets["frame_time_p99_ms"]["target"],
                    targets["frame_time_mean_ms"]["tolerance_pct"]))
    for index, adapter in enumerate(adapters):
        description = adapter.get("description", "adapter %d" % index)
        frame_time = adapter["frame_time"]
        lines.append("adapter %d: %s" % (index, description))
        for metric in METRICS:
            key = metric_frame_time_key(metric)
            target_row = targets[metric]
            target = target_row["target"]
            tolerance = target_row["tolerance_pct"]
            value = frame_time[key]
            regressed = is_regression(metric, value, target, tolerance)
            if regressed:
                passed = False
            lines.append(
                "  %s: value=%g target=%g tolerance=%g%% status=%s delta=%s"
                % (metric, value, target, tolerance, "REGRESSED" if regressed else "ok", fmt_delta(value, target))
            )
    return passed, lines


def baseline_path():
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "stage4_baseline.json")


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Compare a Stage 4 bench JSON report against the stored baseline."
    )
    parser.add_argument("--report", required=True, help="Path to the Stage 4 JSON report.")
    parser.add_argument(
        "--baseline",
        default=baseline_path(),
        help="Path to the baseline JSON (default: tools/stage4_baseline.json).",
    )
    args = parser.parse_args(argv)

    try:
        report = load_json(args.report, "report")
        targets = load_baseline(args.baseline)
        passed, lines = evaluate(report, targets)
    except GateError as error:
        print("stage4-perf-gate: ERROR: %s" % error)
        return 1

    for line in lines:
        print(line)
    if passed:
        print("stage4-perf-gate: PASS - no regression beyond documented tolerances")
        return 0
    print("stage4-perf-gate: FAIL - regression beyond documented tolerances")
    return 1


if __name__ == "__main__":
    sys.exit(main())
