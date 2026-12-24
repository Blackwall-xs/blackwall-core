#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/stage4_report_diff.py - cross-build Stage 4 bench report diff (issue #1116).

Compares two stored Stage 4 bench JSON reports (docs/BENCHMARKS.md section 4.1,
the `blackwall.bench.title/1` document `blackwall_bench --json` writes) and
emits per-metric absolute and percent deltas with a verdict of regressed,
improved, within noise or informational. The standard library alone, no
device, no network.

Usage:

    python tools/stage4_report_diff.py --before OLD.json --after NEW.json \
        [--baseline tools/stage4_baseline.json] \
        [--min-tolerance-pct FLOOR] \
        [--json diff.json] [--markdown diff.md]

Both reports are validated the way the performance gate validates them
(`stage4_perf_gate.validate_report`). A pair whose `title_id` differs is
refused with exit status 1. A pair whose adapters select different host
classes (or match no baseline host class) is refused with exit status 3, the
gate's documented cross-class refusal (docs/BENCHMARKS.md section 6.6). A pair
whose adapter lists differ is refused with exit status 1.

Rows come from the same places the gate reads: the frame-time rows from every
adapter's `frame_time` block, both rate rows from the flat `rendered_fps` and
`presented_fps` keys, the GPU-time rows from the adapter's `gpu_time` object
when present and otherwise the report's `gpu_time` object, the cache rows from
the adapter's `cache` block (its hits, misses and entries and the additive
`shader_cache` and `pso_cache` sub-objects when present), and the memory and
copy rows from the `stage4.metrics` values of the report (`stage4` is
report-level evidence, so those rows are compared once per report).

Each row gets its verdict from the tolerance table under the baseline's
`report_diff` block (`stage4_perf_gate.load_report_diff_table`). An optional
`--min-tolerance-pct` raises every entry's tolerance to at least that value
(default 0, which leaves the table unchanged); the CI step uses it as the
shared-runner noise floor (issue #1159). The table
names a `tolerance_pct` and a direction per metric. An `at_most` metric (a
cost: frame time, GPU time, copy traffic, memory, ladder) is regressed when
the percent delta rises above the tolerance and improved when it falls below
negative tolerance. An `at_least` metric (a rate or cache hit row) is regressed
when the percent delta falls below negative tolerance and improved when it
rises above the tolerance. A delta inside the band is within noise. A metric
with no tolerance entry is informational and is never reported as regressed,
and so is a row only one report carries or a row whose reference value is zero
(a percent delta has no basis).

The JSON document (`blackwall.stage4-report-diff/1`) and the Markdown table
are byte-deterministic for the same reports and baseline: rows are sorted in
the fixed order this tool lists them and no input path, run time or host
detail is written. The CI wiring that diffs the stored reports of two builds
lives in tools/stage4_ci_report_diff.py (issue #1159).

Exit status:
  0 - the reports were compared and no row regressed
  1 - a malformed report or baseline, a title id or adapter list mismatch, or
      a regressed row
  3 - the reports select different host classes, or match no baseline class
"""

import argparse
import json
import math
import os
import sys

sys.dont_write_bytecode = True

import stage4_perf_gate as gate  # noqa: E402

SCHEMA = "blackwall.stage4-report-diff/1"

EXIT_OK = gate.EXIT_OK
EXIT_FAIL = gate.EXIT_FAIL
EXIT_NO_HOST_CLASS = gate.EXIT_NO_HOST_CLASS

# Frame-time rows read from an adapter's frame_time block, in section 6.1 order.
FRAME_TIME_ROWS = (
    ("frame_time_mean_ms", "mean_ms", "ms"),
    ("frame_time_p95_ms", "p95_ms", "ms"),
    ("frame_time_p99_ms", "p99_ms", "ms"),
)
# Rate rows read from the flat rendered_fps and presented_fps adapter keys.
RATE_ROWS = (
    ("rendered_fps", "fps"),
    ("presented_fps", "fps"),
)
# GPU-time rows read from the adapter or report gpu_time object.
GPU_TIME_ROWS = (
    ("gpu_time_mean_ms", "mean_ms", "ms"),
    ("gpu_time_p95_ms", "p95_ms", "ms"),
)
# Cache rows read from an adapter's cache block.
CACHE_ROWS = (
    ("cache_hits", "hits", "count"),
    ("cache_misses", "misses", "count"),
    ("cache_entries", "entries", "count"),
)
# Issue #841 cache sub-objects, compared under their own prefixed row names.
CACHE_SUBOBJECTS = ("shader_cache", "pso_cache")
CACHE_SUBOBJECT_FIELDS = ("hits", "misses", "entries")
# Report-level Stage 4 memory and copy rows read from stage4.metrics.
STAGE4_ROWS = (
    ("bytes_copied_per_frame", "bytes"),
    ("peak_rss_bytes", "bytes"),
    ("peak_commit_bytes", "bytes"),
    ("ladder_rungs", "count"),
    ("ladder_scaled_rungs", "count"),
)

VERDICTS = ("regressed", "improved", "within_noise", "informational")


class DiffRefusal(Exception):
    """A pair the diff tool refuses to compare, with the gate's exit status."""

    def __init__(self, message, exit_code):
        super().__init__(message)
        self.exit_code = exit_code


def _number(value):
    """Return value as a finite float, or None when it is not a number."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    result = float(value)
    if not math.isfinite(result):
        return None
    return result


def _display_number(value):
    if value is None:
        return None
    if isinstance(value, int) and not isinstance(value, bool):
        return value
    if float(value).is_integer():
        return int(value)
    return float(value)


def host_class_for(report, targets):
    """The gate's host class label for a report (or 'frame log')."""
    if gate.is_frame_log_report(report):
        return "frame log"
    selected = gate.select_host_class(report, targets)
    if selected is not None:
        return selected["name"]
    legacy = targets.get("host_class")
    return legacy if isinstance(legacy, str) and legacy else "legacy"


def adapter_metric_values(report, adapter):
    """Return {metric: value} for the per-adapter rows the report carries."""
    values = {}
    frame_time = adapter.get("frame_time")
    if isinstance(frame_time, dict):
        for metric, key, _unit in FRAME_TIME_ROWS:
            value = _number(frame_time.get(key))
            if value is not None:
                values[metric] = value
    for metric, _unit in RATE_ROWS:
        value = _number(adapter.get(metric))
        if value is not None:
            values[metric] = value
    gpu = adapter.get("gpu_time")
    if not isinstance(gpu, dict):
        gpu = report.get("gpu_time")
    if isinstance(gpu, dict):
        for metric, key, _unit in GPU_TIME_ROWS:
            value = _number(gpu.get(key))
            if value is not None:
                values[metric] = value
    cache = adapter.get("cache")
    if isinstance(cache, dict):
        for metric, key, _unit in CACHE_ROWS:
            value = _number(cache.get(key))
            if value is not None:
                values[metric] = value
        for name in CACHE_SUBOBJECTS:
            sub = cache.get(name)
            if not isinstance(sub, dict):
                continue
            for field in CACHE_SUBOBJECT_FIELDS:
                value = _number(sub.get(field))
                if value is not None:
                    values["%s_%s" % (name, field)] = value
    return values


def stage4_metric_values(report):
    """Return {metric: value} for the measured rows of the report's stage4 block."""
    values = {}
    stage4 = report.get("stage4")
    if not isinstance(stage4, dict):
        return values
    metrics = stage4.get("metrics")
    if not isinstance(metrics, list):
        return values
    for row in metrics:
        if not isinstance(row, dict):
            continue
        name = row.get("metric")
        if not isinstance(name, str) or not name:
            continue
        if row.get("measured") is not True:
            continue
        value = _number(row.get("value"))
        if value is not None:
            values[name] = value
    return values


def metric_unit(metric):
    for name, _key, unit in FRAME_TIME_ROWS:
        if name == metric:
            return unit
    for name, unit in RATE_ROWS:
        if name == metric:
            return unit
    for name, _key, unit in GPU_TIME_ROWS:
        if name == metric:
            return unit
    for name, _key, unit in CACHE_ROWS:
        if name == metric:
            return unit
    for name in CACHE_SUBOBJECTS:
        for field in CACHE_SUBOBJECT_FIELDS:
            if metric == "%s_%s" % (name, field):
                return "count"
    for name, unit in STAGE4_ROWS:
        if name == metric:
            return unit
    return "count"


def classify(metric, before_value, after_value, table):
    """Return (verdict, delta, delta_pct, tolerance_pct, note) for one row."""
    entry = table.get(metric)
    tolerance = entry["tolerance_pct"] if entry is not None else None
    if before_value is None or after_value is None:
        return "informational", None, None, tolerance, "row is present in only one report"
    delta = after_value - before_value
    if entry is None:
        return "informational", delta, None, None, "no tolerance entry"
    if before_value == 0:
        return "informational", delta, None, tolerance, "reference value is zero"
    delta_pct = delta / before_value * 100.0
    direction = entry["direction"]
    if direction == "at_most":
        if delta_pct > tolerance:
            verdict = "regressed"
        elif delta_pct < -tolerance:
            verdict = "improved"
        else:
            verdict = "within_noise"
    else:
        if delta_pct < -tolerance:
            verdict = "regressed"
        elif delta_pct > tolerance:
            verdict = "improved"
        else:
            verdict = "within_noise"
    return verdict, delta, delta_pct, tolerance, ""


def build_row(scope, adapter_name, metric, before_value, after_value, table):
    entry = table.get(metric)
    verdict, delta, delta_pct, tolerance, note = classify(
        metric, before_value, after_value, table
    )
    row = {
        "scope": scope,
        "adapter": adapter_name,
        "metric": metric,
        "unit": metric_unit(metric),
        "direction": entry["direction"] if entry is not None else None,
        "before": _display_number(before_value),
        "after": _display_number(after_value),
        "delta": None if delta is None else round(delta, 6),
        "delta_pct": None if delta_pct is None else round(delta_pct, 4),
        "tolerance_pct": tolerance,
        "verdict": verdict,
        "note": note,
    }
    return row


def apply_tolerance_floor(table, floor_pct):
    """Raise every metric tolerance in a report_diff table to at least floor_pct.

    Accepts the resolved flat metric table `load_baseline` returns and the raw
    baseline `report_diff` block with its `metrics` object.
    """
    if not isinstance(table, dict):
        return table
    metrics = table.get("metrics")
    if not isinstance(metrics, dict):
        metrics = table
    for entry in metrics.values():
        if isinstance(entry, dict) and entry.get("tolerance_pct", 0.0) < floor_pct:
            entry["tolerance_pct"] = floor_pct
    return table


def build_diff(before, after, targets):
    """Validate and diff two reports. Return the blackwall.stage4-report-diff/1 document."""
    before_adapters = gate.validate_report(before)
    after_adapters = gate.validate_report(after)
    if before.get("title_id") != after.get("title_id"):
        raise DiffRefusal(
            "REFUSED: title_id mismatch: before=%r after=%r"
            % (before.get("title_id"), after.get("title_id")),
            EXIT_FAIL,
        )
    before_host = host_class_for(before, targets)
    after_host = host_class_for(after, targets)
    if before_host != after_host:
        raise DiffRefusal(
            "REFUSED: host class mismatch: before=%r after=%r" % (before_host, after_host),
            EXIT_NO_HOST_CLASS,
        )
    before_desc = [adapter.get("description") for adapter in before_adapters]
    after_desc = [adapter.get("description") for adapter in after_adapters]
    if before_desc != after_desc:
        raise DiffRefusal(
            "REFUSED: adapter list mismatch: before=%r after=%r"
            % (before_desc, after_desc),
            EXIT_FAIL,
        )
    table = targets.get("report_diff") or {}
    rows = []
    for index, adapter in enumerate(before_adapters):
        description = adapter.get("description")
        before_values = adapter_metric_values(before, adapter)
        after_values = adapter_metric_values(after, after_adapters[index])
        ordered = (
            [metric for metric, _key, _unit in FRAME_TIME_ROWS]
            + [metric for metric, _unit in RATE_ROWS]
            + [metric for metric, _key, _unit in GPU_TIME_ROWS]
            + [metric for metric, _key, _unit in CACHE_ROWS]
            + [
                "%s_%s" % (name, field)
                for name in CACHE_SUBOBJECTS
                for field in CACHE_SUBOBJECT_FIELDS
            ]
        )
        for metric in ordered:
            if metric not in before_values and metric not in after_values:
                continue
            rows.append(
                build_row(
                    "adapter",
                    description,
                    metric,
                    before_values.get(metric),
                    after_values.get(metric),
                    table,
                )
            )
    before_stage4 = stage4_metric_values(before)
    after_stage4 = stage4_metric_values(after)
    for metric, _unit in STAGE4_ROWS:
        if metric not in before_stage4 and metric not in after_stage4:
            continue
        rows.append(
            build_row(
                "report",
                None,
                metric,
                before_stage4.get(metric),
                after_stage4.get(metric),
                table,
            )
        )
    counts = {verdict: 0 for verdict in VERDICTS}
    for row in rows:
        counts[row["verdict"]] += 1
    build_before = before.get("build")
    build_after = after.get("build")
    document = {
        "schema": SCHEMA,
        "title_id": before.get("title_id"),
        "host_class": before_host,
        "build_before": build_before if isinstance(build_before, str) else "",
        "build_after": build_after if isinstance(build_after, str) else "",
        "rows": rows,
        "counts": counts,
    }
    return document


def _fmt(value):
    if value is None:
        return "n/a"
    if isinstance(value, int) and not isinstance(value, bool):
        return str(value)
    number = float(value)
    if number.is_integer():
        return str(int(number))
    return ("%.6f" % number).rstrip("0").rstrip(".")


def _fmt_signed(value):
    if value is None:
        return "n/a"
    text = _fmt(abs(value))
    return ("+" if value >= 0 else "-") + text


def _fmt_pct(value):
    if value is None:
        return "n/a"
    return "%+.2f%%" % value


def _fmt_tolerance(value):
    if value is None:
        return "n/a"
    return _fmt(value) + "%"


def _md_cell(text):
    if text is None:
        return "n/a"
    return str(text).replace("|", "\\|")


def render_markdown(document):
    """Render the diff document as deterministic Markdown."""
    counts = document["counts"]
    lines = []
    lines.append("# Stage 4 report diff")
    lines.append("")
    lines.append("- title_id: `%s`" % document["title_id"])
    lines.append("- host_class: `%s`" % document["host_class"])
    lines.append("- build_before: `%s`" % (document["build_before"] or "unrecorded"))
    lines.append("- build_after: `%s`" % (document["build_after"] or "unrecorded"))
    lines.append(
        "- counts: regressed=%d improved=%d within_noise=%d informational=%d"
        % (
            counts["regressed"],
            counts["improved"],
            counts["within_noise"],
            counts["informational"],
        )
    )
    lines.append("")
    lines.append(
        "| scope | adapter | metric | before | after | delta | delta_pct | tolerance_pct | verdict |"
    )
    lines.append("| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | --- |")
    for row in document["rows"]:
        adapter_name = row["adapter"] if row["adapter"] is not None else "-"
        lines.append(
            "| %s | %s | %s | %s | %s | %s | %s | %s | %s |"
            % (
                _md_cell(row["scope"]),
                _md_cell(adapter_name),
                _md_cell(row["metric"]),
                _fmt(row["before"]),
                _fmt(row["after"]),
                _fmt_signed(row["delta"]),
                _fmt_pct(row["delta_pct"]),
                _fmt_tolerance(row["tolerance_pct"]),
                row["verdict"],
            )
        )
    return "\n".join(lines) + "\n"


def render_json(document):
    return json.dumps(document, indent=2) + "\n"


def _write_text(path, text):
    try:
        with open(path, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(text)
    except OSError as error:
        raise gate.GateError("cannot write '%s': %s" % (path, error))


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Diff two stored Stage 4 bench reports and classify each metric row."
    )
    parser.add_argument("--before", required=True, help="Path to the earlier Stage 4 JSON report.")
    parser.add_argument("--after", required=True, help="Path to the later Stage 4 JSON report.")
    parser.add_argument(
        "--baseline",
        default=gate.baseline_path(),
        help="Path to the baseline JSON with the report_diff tolerance table "
             "(default: tools/stage4_baseline.json).",
    )
    parser.add_argument(
        "--min-tolerance-pct",
        dest="min_tolerance_pct",
        type=float,
        default=None,
        help="Raise every report_diff tolerance to at least this percent "
             "(default: use the table as written).",
    )
    parser.add_argument("--json", dest="json_path", default=None, help="Write the JSON diff here.")
    parser.add_argument(
        "--markdown", dest="markdown_path", default=None, help="Write the Markdown diff here."
    )
    args = parser.parse_args(argv)

    try:
        targets = gate.load_baseline(args.baseline)
        if args.min_tolerance_pct is not None:
            floor = args.min_tolerance_pct
            if not math.isfinite(floor) or floor < 0.0:
                raise gate.GateError(
                    "--min-tolerance-pct must be finite and non-negative: %r" % floor
                )
            apply_tolerance_floor(targets.get("report_diff"), floor)
        before = gate.load_json(args.before, "before report")
        after = gate.load_json(args.after, "after report")
        document = build_diff(before, after, targets)
    except gate.HostClassError as error:
        print("stage4-report-diff: NO-HOST-CLASS: %s" % error)
        return EXIT_NO_HOST_CLASS
    except DiffRefusal as error:
        print("stage4-report-diff: %s" % error)
        return error.exit_code
    except gate.GateError as error:
        print("stage4-report-diff: ERROR: %s" % error)
        return EXIT_FAIL

    try:
        if args.json_path:
            _write_text(args.json_path, render_json(document))
        if args.markdown_path:
            _write_text(args.markdown_path, render_markdown(document))
    except gate.GateError as error:
        print("stage4-report-diff: ERROR: %s" % error)
        return EXIT_FAIL

    if not args.json_path and not args.markdown_path:
        sys.stdout.write(render_markdown(document))

    counts = document["counts"]
    if counts["regressed"]:
        print(
            "stage4-report-diff: FAIL - %d regressed row(s) beyond the report_diff tolerance table"
            % counts["regressed"]
        )
        return EXIT_FAIL
    print(
        "stage4-report-diff: PASS - no row regressed beyond the report_diff tolerance table"
    )
    return EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
