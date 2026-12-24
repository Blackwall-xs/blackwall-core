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

Translation cache counts (issue #656): when an adapter carries a `cache` block
the gate validates the counts and, when `cache_mode` is declared, that the
counts agree with it. A warm run must report more hits than misses and at
least `warm_hits_floor` hits; a cold run must report at least
`cold_misses_floor` misses. A missing `cache` block is tolerated so older
reports keep passing. The floors live in the baseline's optional additive
`cache` block keyed by host class; a baseline without one uses floor 1 for
each.

Issue #841 adds the same floor check to the additive `shader_cache` and
`pso_cache` sub-objects of a `cache` block when they are present, under the
same `warm_hits_floor` and `cold_misses_floor`; a report without them keeps
passing. With `--coverage-json PATH` the gate instead validates a
`blackwall.warm-cache-coverage/1` document from `prepare-shaders
--coverage-json`: the recorded states must have hits, the `hotset_coverage`
member must be present and its `coverage_pct` must reach the baseline's
`warm_cache.hotset_floor_pct`.

With `--expect-budget-tier ID` the gate also asserts that the report's
`stage4` verdict names that tier and that every Stage 4 metric has a reading.

Memory band ceilings (issue #755): when the stage4 verdict names a memory band
in `stage4.memory_band`, the three memory and copy metric rows
(`bytes_copied_per_frame`, `peak_rss_bytes`, `peak_commit_bytes`) must carry
that band's memory policy ceilings, read from the baseline's `memory_bands`
table. The `stage4.memory_budget` block's own band and limits are checked
against the same table, and a memory band status of `fail` must leave
`stage4.targets_met` false, because the band status is a gate input. A report
with no `memory_band` (a tier with no band) or no `memory_budget` block is
tolerated so older reports keep passing.

Host classes (issue #842): the baseline may carry a `host_classes` list of
class rows, each keyed by an adapter description glob pattern plus its cpu and
ram class, with its own metric ceilings, tolerances and cache floors. The gate
selects the class whose pattern matches every adapter row in the report (a
matching cpu/ram class breaks a tie when several patterns match), compares
against that class's ceilings and cache floors, and prints the selected class
in the delta output. A report whose adapter rows match no class is refused
with exit status 3 and a NO-HOST-CLASS message listing the known classes,
never compared against a foreign ceiling. A legacy single-object baseline
(no `host_classes` list) is still accepted and keeps its existing behaviour.
`--json-summary PATH` writes the selected class and verdict as a JSON summary.

Frame-log reports (issue #951): a report whose every adapter row carries
`source = frame_log` beside a report-level source marker (`arms` names
`frame-log`, or a top-level `source` field carrying `frame_log`) is a report
built from a run frame log rather than from the harness. The gate recognises it
by that marker and judges its two frame-time rows and both rate rows
(`rendered_fps`, `presented_fps`) against the baseline's `frame_log` profile:
the frame-time rows keep their ceiling rule (`value > target * (1 + tolerance
/ 100)`) and the rate rows use the floor rule (`value < target * (1 - tolerance
/ 100)`), the same ceilings and tolerances a harness row is compared with. The
frame log carries no copy traffic, no process memory and no resolution ladder,
so the five rows `bytes_copied_per_frame`, `peak_rss_bytes`,
`peak_commit_bytes`, `ladder_rungs` and `ladder_scaled_rungs` are treated as not
applicable in the tier assertion with a printed reason instead of a failure,
and a `measured_per_title` of false is accepted for the same reason. A harness
report keeps its strictness: an unmeasured row still fails the tier assertion
and `measured_per_title` must still be true.

Cross-build report diff tolerance table (issue #1116): the baseline's optional
`report_diff` block holds the per-metric noise tolerance and direction the
`tools/stage4_report_diff.py` tool uses to classify a run-to-run delta as
regressed, improved or within noise. The gate itself does not read that table;
`load_report_diff_table` validates and returns it so the diff tool and this
gate share one baseline loader. A metric with no entry in the table is
informational in the diff output and never regressed.

Report-only mode (issue #743): the manual hardware GPU lane runs this gate
against a hardware report before a hardware host-class baseline is recorded.
With `--report-only` the gate prints the same delta lines and a REPORT-ONLY
banner, and exits 0 even when a threshold verdict fails or the report's
adapter rows match no baseline host class; the summary records
`report_only: true`. A malformed report or baseline still exits 1, because a
report the gate cannot read is a broken artifact and not a threshold verdict.
Without the flag the exit statuses are unchanged.
"""

import argparse
import fnmatch
import json
import math
import os
import re
import sys

SCHEMA = "blackwall.bench.title/1"
SUMMARY_SCHEMA = "blackwall.stage4-gate-summary/1"

# Exit statuses. 1 is a malformed report, a baseline problem, a regression or a
# failed cache/tier/memory check; 3 is the distinct cross-class refusal of a
# report whose adapters match no baseline host class (issue #842).
EXIT_OK = 0
EXIT_FAIL = 1
EXIT_NO_HOST_CLASS = 3

# Printed by --report-only on every run (issue #743): the hardware GPU lane's
# threshold step is report-only until a hardware host-class baseline row is
# recorded, and the log has to say so.
REPORT_ONLY_BANNER = (
    "stage4-perf-gate: REPORT-ONLY - thresholds are reported and not enforced "
    "until a hardware host-class baseline is recorded (docs/BENCHMARKS.md "
    "section 6.6)"
)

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
# Frame-time block keys for the cost rows the gate compares.
FRAME_TIME_KEYS = {
    "frame_time_mean_ms": "mean_ms",
    "frame_time_p95_ms": "p95_ms",
    "frame_time_p99_ms": "p99_ms",
}
# gpu_time object keys for the two GPU time rows.
GPU_TIME_KEYS = {
    "gpu_time_mean_ms": "mean_ms",
    "gpu_time_p95_ms": "p95_ms",
}

# Stage 4 metrics the gate compares, in the order docs/BENCHMARKS.md 6.1 lists
# them. All are costs: a larger value is worse, so the target is a ceiling.
# Issue #1072 extends the frame-time pair with the p95 frame time, the mean
# bytes copied per frame and the two per-frame GPU time rows.
METRICS = (
    "frame_time_mean_ms",
    "frame_time_p95_ms",
    "frame_time_p99_ms",
    "bytes_copied_per_frame",
    "gpu_time_mean_ms",
    "gpu_time_p95_ms",
)
# The frame-time and copy rows are read from the adapter row; the GPU time rows
# come from a `gpu_time` object (top-level on the report, or on the adapter
# row when a report carries one).
FRAME_TIME_METRICS = ("frame_time_mean_ms", "frame_time_p95_ms", "frame_time_p99_ms")
COPY_METRICS = ("bytes_copied_per_frame",)
GPU_TIME_METRICS = ("gpu_time_mean_ms", "gpu_time_p95_ms")
# The rows an older baseline must carry; the issue #1072 rows are additive so
# an older baseline keeps loading and only the rows it names are gated.
REQUIRED_COST_METRICS = ("frame_time_mean_ms", "frame_time_p99_ms")
# Issue #951: the two rate rows a frame-log report carries beside its frame
# times. A rate is a floor: it regresses when it falls below target * (1 -
# tolerance / 100).
RATE_METRICS = ("rendered_fps", "presented_fps")

# Issue #951: how a frame-log report is recognised. Every adapter row carries
# source = frame_log and the report carries a source marker: `arms` names
# `frame-log`, or a top-level `source` field carries it.
FRAME_LOG_SOURCE = "frame_log"
FRAME_LOG_ARM = "frame-log"
# The five Stage 4 rows a frame log cannot measure: the log carries no copy
# traffic, no process memory and no resolution ladder. They are not applicable
# to a frame-log report in the tier assertion, with this printed reason.
FRAME_LOG_UNMEASURED_ROWS = (
    "bytes_copied_per_frame",
    "peak_rss_bytes",
    "peak_commit_bytes",
    "ladder_rungs",
    "ladder_scaled_rungs",
)
FRAME_LOG_NA_REASON = (
    "the frame log carries no copy traffic, no process memory and no resolution ladder"
)

# Cache modes the harness reports (docs/BENCHMARKS.md 1.4), and the floors used
# when the baseline has no `cache` block for the host class.
CACHE_MODES = ("warm", "cold")
DEFAULT_CACHE_FLOORS = {"warm_hits_floor": 1, "cold_misses_floor": 1}
CACHE_FLOOR_KEYS = ("warm_hits_floor", "cold_misses_floor")
# Issue #841: additive cache sub-objects, each carrying hits, misses, entries.
CACHE_SUBOBJECTS = ("shader_cache", "pso_cache")
CACHE_SUBOBJECT_FIELDS = ("hits", "misses", "entries")

# Issue #841: warm-cache coverage documents and the synthetic hot set floor.
WARM_CACHE_COVERAGE_SCHEMA = "blackwall.warm-cache-coverage/1"
HOTSET_COVERAGE_SCHEMA = "blackwall.warm-cache-hotset-coverage/1"
DEFAULT_HOTSET_FLOOR_PCT = 75.0

# The five generic VRAM memory bands (issue #755), lowest first, and the three
# ceiling keys the memory policy of one band carries in bytes.
MEMORY_BAND_NAMES = ("under-4gib", "4to6gib", "6to10gib", "10to16gib", "16gib-plus")
MEMORY_BAND_CEILING_KEYS = ("rss_limit_bytes", "commit_limit_bytes", "gpu_limit_bytes")
# The Stage 4 memory and copy rows and the band ceiling each one is
# thresholded from: the copy row takes the tracked GPU ceiling, the two
# process-memory rows their own ceilings.
MEMORY_BAND_ROWS = (
    ("bytes_copied_per_frame", "gpu_limit_bytes"),
    ("peak_rss_bytes", "rss_limit_bytes"),
    ("peak_commit_bytes", "commit_limit_bytes"),
)

# The Stage 4 metrics a budget-tier verdict must report, in the order
# src/bench/targets.cpp lists them (docs/BENCHMARKS.md 6.1).
STAGE4_METRICS = (
    "frame_time_mean_ms",
    "frame_time_p95_ms",
    "frame_time_p99_ms",
    "rendered_fps",
    "presented_fps",
    "bytes_copied_per_frame",
    "peak_rss_bytes",
    "peak_commit_bytes",
    "ladder_rungs",
    "ladder_scaled_rungs",
    "gpu_time_mean_ms",
    "gpu_time_p95_ms",
)

DEFAULT_TOLERANCE_PCT = 25.0


class GateError(Exception):
    """A malformed report or a baseline problem the gate cannot compare against."""


class HostClassError(GateError):
    """The report's adapter rows match no baseline host class (issue #842)."""

    def __init__(self, message, known_classes=()):
        super().__init__(message)
        self.known_classes = list(known_classes)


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


def require_count(value, what):
    """Validate a non-negative whole number (a count the report actually emitted)."""
    if isinstance(value, bool) or not isinstance(value, int):
        raise GateError("%s is not a whole number: %s" % (what, value))
    if value < 0:
        raise GateError("%s must not be negative: %s" % (what, value))
    return value


def read_cache(adapter, index):
    """Validate and return (declared_mode, stats) for one adapter.

    stats is None when the adapter carries no `cache` block, which is tolerated.
    A declared `cache_mode` must be one of CACHE_MODES, except that a frame-log
    adapter row carries an empty `cache_mode` because no translation cache was
    exercised: that reads as undeclared (issue #951). A cache block is held to
    non-negative whole `hits` and `misses`, with `entries` validated when present.
    """
    what = "report.adapters[%d]" % index
    declared = adapter.get("cache_mode")
    if "cache_mode" in adapter:
        if declared == "" and adapter.get("source") == FRAME_LOG_SOURCE:
            declared = None
        elif not isinstance(declared, str) or declared not in CACHE_MODES:
            raise GateError(
                "%s.cache_mode is not one of %s: %r"
                % (what, ", ".join(CACHE_MODES), declared)
            )
    else:
        declared = None
    cache = adapter.get("cache")
    if cache is None:
        return declared, None
    require_mapping(cache, what + ".cache")
    missing = [key for key in ("hits", "misses") if key not in cache]
    if missing:
        raise GateError("%s.cache is missing field(s): %s" % (what, ", ".join(missing)))
    stats = {
        "hits": require_count(cache.get("hits"), what + ".cache.hits"),
        "misses": require_count(cache.get("misses"), what + ".cache.misses"),
        "entries": None,
        "subobjects": {},
    }
    if "entries" in cache:
        stats["entries"] = require_count(cache.get("entries"), what + ".cache.entries")
    for name in CACHE_SUBOBJECTS:
        if name not in cache:
            continue
        sub_what = what + ".cache." + name
        sub = require_mapping(cache.get(name), sub_what)
        sub_missing = [key for key in CACHE_SUBOBJECT_FIELDS if key not in sub]
        if sub_missing:
            raise GateError("%s is missing field(s): %s" % (sub_what, ", ".join(sub_missing)))
        stats["subobjects"][name] = {
            key: require_count(sub.get(key), "%s.%s" % (sub_what, key))
            for key in CACHE_SUBOBJECT_FIELDS
        }
    return declared, stats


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
        if "p95_ms" in frame_time:
            value = require_number(
                frame_time.get("p95_ms"), "report.adapters[%d].frame_time.p95_ms" % index
            )
            if value <= 0:
                raise GateError(
                    "report.adapters[%d].frame_time.p95_ms must be positive: %s"
                    % (index, value)
                )
        read_cache(adapter, index)
    return adapters


def load_metric_rows(metrics, what, metric_names=METRICS, required=REQUIRED_COST_METRICS):
    """Validate one metrics object and return its target/tolerance table.

    The required rows must be present; the issue #1072 rows (p95, bytes copied
    and the two GPU time rows) are additive, so a baseline that names only the
    original pair keeps loading and only the rows it names are gated.
    """
    if not isinstance(metrics, dict):
        raise GateError("%s is missing or not an object" % what)
    targets = {}
    for metric in metric_names:
        row = metrics.get(metric)
        if row is None:
            if metric in required:
                raise GateError("%s.%s is missing or not an object" % (what, metric))
            continue
        if not isinstance(row, dict):
            raise GateError("%s.%s is not an object" % (what, metric))
        target = require_number(row.get("target"), "%s.%s.target" % (what, metric))
        if target <= 0:
            raise GateError("%s.%s.target must be positive: %s" % (what, metric, target))
        tolerance = row.get("tolerance_pct", DEFAULT_TOLERANCE_PCT)
        tolerance = require_number(tolerance, "%s.%s.tolerance_pct" % (what, metric))
        if tolerance < 0 or not math.isfinite(tolerance):
            raise GateError(
                "%s.%s.tolerance_pct must be finite and non-negative" % (what, metric)
            )
        targets[metric] = {"target": target, "tolerance_pct": float(tolerance)}
    return targets


def resolve_cache_floors(raw, what):
    """Validate one direct cache floors object, or return the defaults."""
    floors = dict(DEFAULT_CACHE_FLOORS)
    if raw is None:
        return floors
    require_mapping(raw, what)
    for key in CACHE_FLOOR_KEYS:
        if key not in raw:
            raise GateError("%s is missing field: %s" % (what, key))
        floors[key] = require_count(raw.get(key), "%s.%s" % (what, key))
    return floors


def load_host_class_row(raw, index, baseline):
    """Validate one host-class row of the baseline's host_classes list."""
    what = "baseline.host_classes[%d]" % index
    require_mapping(raw, what)
    for key in ("name", "adapter_pattern", "cpu_count", "ram_class", "metrics"):
        if key not in raw:
            raise GateError("%s is missing field: %s" % (what, key))
    name = raw.get("name")
    if not isinstance(name, str) or not name:
        raise GateError("%s.name is missing or not a non-empty string" % what)
    pattern = raw.get("adapter_pattern")
    if not isinstance(pattern, str) or not pattern:
        raise GateError("%s.adapter_pattern is missing or not a non-empty string" % what)
    cpu_count = require_count(raw.get("cpu_count"), what + ".cpu_count")
    if cpu_count <= 0:
        raise GateError("%s.cpu_count must be positive: %s" % (what, cpu_count))
    ram_class = raw.get("ram_class")
    if not isinstance(ram_class, str) or not ram_class:
        raise GateError("%s.ram_class is missing or not a non-empty string" % what)
    metrics = load_metric_rows(raw.get("metrics"), what + ".metrics")
    if "cache" in raw and raw.get("cache") is not None:
        floors = resolve_cache_floors(raw.get("cache"), what + ".cache")
    elif baseline.get("cache") is not None:
        # An older cache block keyed by host-class name still resolves for a
        # matching class row, so the two shapes can sit beside each other.
        cache = require_mapping(baseline.get("cache"), "baseline.cache")
        row = cache.get(name)
        if not isinstance(row, dict):
            raise GateError("baseline.cache has no entry for host class %r" % name)
        floors = resolve_cache_floors(row, "baseline.cache[%r]" % name)
    else:
        floors = dict(DEFAULT_CACHE_FLOORS)
    return {
        "name": name,
        "adapter_pattern": pattern,
        "cpu_count": cpu_count,
        "ram_class": ram_class,
        "metrics": metrics,
        "cache": floors,
    }


def load_baseline(path):
    baseline = load_json(path, "baseline")
    require_mapping(baseline, "baseline")
    schema = baseline.get("schema")
    if not isinstance(schema, str) or schema != SCHEMA:
        raise GateError(
            "baseline schema %r is not %r" % (schema, SCHEMA)
        )
    require_title_id(baseline.get("title_id"), "baseline.title_id")
    if "host_classes" in baseline:
        classes = baseline.get("host_classes")
        if not isinstance(classes, list) or not classes:
            raise GateError("baseline.host_classes is missing, empty or not an array")
        resolved = []
        names = set()
        for index, raw in enumerate(classes):
            row = load_host_class_row(raw, index, baseline)
            if row["name"] in names:
                raise GateError(
                    "baseline.host_classes has duplicate name %r" % row["name"]
                )
            names.add(row["name"])
            resolved.append(row)
        return {
            "host_classes": resolved,
            "memory_bands": load_memory_bands(baseline),
            "warm_cache": load_warm_cache_floors(baseline),
            "frame_log": load_frame_log_profile(baseline),
            "report_diff": load_report_diff_table(baseline),
        }
    targets = load_metric_rows(baseline.get("metrics"), "baseline.metrics")
    targets["cache"] = load_cache_floors(baseline)
    targets["memory_bands"] = load_memory_bands(baseline)
    targets["warm_cache"] = load_warm_cache_floors(baseline)
    targets["frame_log"] = load_frame_log_profile(baseline)
    targets["report_diff"] = load_report_diff_table(baseline)
    host_class = baseline.get("host_class")
    if isinstance(host_class, str) and host_class:
        targets["host_class"] = host_class
    return targets


def load_cache_floors(baseline):
    """Resolve the cache floors for the baseline's host class.

    The `cache` block is optional and keyed by the baseline's own `host_class`.
    A baseline without one uses DEFAULT_CACHE_FLOORS. When the block is present
    it must carry an entry with both floors for that host class.
    """
    floors = dict(DEFAULT_CACHE_FLOORS)
    cache = baseline.get("cache")
    if cache is None:
        return floors
    require_mapping(cache, "baseline.cache")
    host_class = baseline.get("host_class")
    if not isinstance(host_class, str) or not host_class:
        raise GateError(
            "baseline.cache is present but baseline.host_class is missing or not a non-empty string"
        )
    row = cache.get(host_class)
    if not isinstance(row, dict):
        raise GateError("baseline.cache has no entry for host class %r" % host_class)
    for key in CACHE_FLOOR_KEYS:
        if key not in row:
            raise GateError(
                "baseline.cache[%r] is missing field: %s" % (host_class, key)
            )
        floors[key] = require_count(
            row.get(key), "baseline.cache[%r].%s" % (host_class, key)
        )
    return floors


def load_frame_log_profile(baseline):
    """Resolve the baseline's frame-log profile (issue #951), or None.

    The `frame_log` block is optional for a harness report. When present it
    holds a `metrics` object with the two frame-time rows and both rate rows,
    using the same target/tolerance shape as every other metric row.
    """
    block = baseline.get("frame_log")
    if block is None:
        return None
    require_mapping(block, "baseline.frame_log")
    return {
        "metrics": load_metric_rows(
            block.get("metrics"),
            "baseline.frame_log.metrics",
            METRICS + RATE_METRICS,
            REQUIRED_COST_METRICS + RATE_METRICS,
        )
    }


def load_report_diff_table(baseline):
    """Resolve the cross-build report diff tolerance table (issue #1116).

    The `report_diff` block is optional so a baseline without one keeps
    loading; the diff tool then reports every row as informational. When
    present it must be an object holding a `metrics` object, one row per
    metric with a finite non-negative `tolerance_pct` and a `direction` of
    `at_most` (a cost: a rise beyond tolerance is a regression) or `at_least`
    (a rate or floor: a fall beyond tolerance is a regression).
    """
    block = baseline.get("report_diff")
    if block is None:
        return {}
    require_mapping(block, "baseline.report_diff")
    if "metrics" not in block:
        raise GateError("baseline.report_diff is missing field: metrics")
    rows = require_mapping(block.get("metrics"), "baseline.report_diff.metrics")
    table = {}
    for metric in sorted(rows):
        what = "baseline.report_diff.metrics.%s" % metric
        row = require_mapping(rows.get(metric), what)
        direction = row.get("direction")
        if direction not in ("at_most", "at_least"):
            raise GateError(
                "%s.direction is not one of at_most, at_least: %r" % (what, direction)
            )
        if "tolerance_pct" not in row:
            raise GateError("%s is missing field: tolerance_pct" % what)
        tolerance = require_number(row.get("tolerance_pct"), what + ".tolerance_pct")
        if tolerance < 0:
            raise GateError("%s.tolerance_pct must be non-negative" % what)
        table[metric] = {"tolerance_pct": float(tolerance), "direction": direction}
    return table


def load_warm_cache_floors(baseline):
    """Resolve the warm-cache coverage hot set floor (issue #841).

    The `warm_cache` block is optional; a baseline without one uses the
    documented 75% synthetic hot set floor.
    """
    block = baseline.get("warm_cache")
    if block is None:
        return {"hotset_floor_pct": DEFAULT_HOTSET_FLOOR_PCT}
    require_mapping(block, "baseline.warm_cache")
    if "hotset_floor_pct" not in block:
        raise GateError("baseline.warm_cache is missing field: hotset_floor_pct")
    floor = require_number(block.get("hotset_floor_pct"), "baseline.warm_cache.hotset_floor_pct")
    if floor < 0.0 or floor > 100.0:
        raise GateError(
            "baseline.warm_cache.hotset_floor_pct must be between 0 and 100: %s" % floor
        )
    return {"hotset_floor_pct": floor}


def load_memory_bands(baseline):
    """Resolve the documented VRAM memory band ceilings (issue #755).

    The `memory_bands` block is optional so a baseline without one keeps
    working. When present it must be an object holding all five band ids, each
    an object with the three positive whole byte ceilings the band's memory
    policy sets.
    """
    bands = baseline.get("memory_bands")
    if bands is None:
        return {}
    require_mapping(bands, "baseline.memory_bands")
    missing = [name for name in MEMORY_BAND_NAMES if name not in bands]
    if missing:
        raise GateError("baseline.memory_bands is missing band(s): %s" % ", ".join(missing))
    unknown = [name for name in bands if name not in MEMORY_BAND_NAMES]
    if unknown:
        raise GateError("baseline.memory_bands names unknown band(s): %s" % ", ".join(unknown))
    resolved = {}
    for name in MEMORY_BAND_NAMES:
        row = require_mapping(bands.get(name), "baseline.memory_bands.%s" % name)
        ceilings = {}
        for key in MEMORY_BAND_CEILING_KEYS:
            if key not in row:
                raise GateError("baseline.memory_bands.%s is missing field: %s" % (name, key))
            value = require_count(row.get(key), "baseline.memory_bands.%s.%s" % (name, key))
            if value <= 0:
                raise GateError(
                    "baseline.memory_bands.%s.%s must be positive: %s" % (name, key, value)
                )
            ceilings[key] = value
        resolved[name] = ceilings
    return resolved


def parse_ram_bytes(text):
    """Parse a ram class string such as '8 GiB' or '8192 MiB' into bytes."""
    if not isinstance(text, str):
        return None
    match = re.match(r"^\s*([0-9]+(?:\.[0-9]+)?)\s*([A-Za-z]+)\s*$", text)
    if match is None:
        return None
    factors = {
        "b": 1, "byte": 1, "bytes": 1,
        "kib": 1024, "mib": 1024 ** 2, "gib": 1024 ** 3,
        "kb": 1000, "mb": 1000 ** 2, "gb": 1000 ** 3,
    }
    factor = factors.get(match.group(2).lower())
    if factor is None:
        return None
    return int(round(float(match.group(1)) * factor))


def parse_report_host(report):
    """Return (cpu_count, ram_bytes) parsed from the report's host string, or Nones."""
    host = report.get("host") if isinstance(report, dict) else None
    if isinstance(host, dict):
        cpu = host.get("cpu_count")
        cpu = cpu if isinstance(cpu, int) and not isinstance(cpu, bool) and cpu > 0 else None
        ram_class = host.get("ram_class")
        ram = parse_ram_bytes(ram_class) if isinstance(ram_class, str) else None
        return cpu, ram
    if not isinstance(host, str):
        return None, None
    cpu = None
    ram = None
    match = re.search(r"(\d+)\s+logical\s+cpus?", host, re.IGNORECASE)
    if match is not None:
        cpu = int(match.group(1))
    match = re.search(r"(\d+)\s+(MiB|GiB|MB|GB)\s+ram", host, re.IGNORECASE)
    if match is not None:
        ram = parse_ram_bytes(match.group(1) + " " + match.group(2))
    return cpu, ram


def adapter_pattern_matches(pattern, description):
    """Case-insensitive whole-string shell glob match against an adapter description."""
    if not isinstance(description, str):
        return False
    return fnmatch.fnmatchcase(description.casefold(), pattern.casefold())


def has_frame_log_source_marker(report):
    """Whether the report carries a report-level frame-log source marker."""
    if not isinstance(report, dict):
        return False
    if report.get("source") == FRAME_LOG_SOURCE:
        return True
    arms = report.get("arms")
    return isinstance(arms, list) and FRAME_LOG_ARM in arms


def is_frame_log_report(report):
    """Whether a report was built from a frame log (issue #951).

    Every adapter row must carry `source = frame_log` and the report must carry
    a report-level source marker. A harness report (source `workload`) or a
    report without the marker is not recognised and keeps the strict path.
    """
    if not has_frame_log_source_marker(report):
        return False
    adapters = report.get("adapters")
    if not isinstance(adapters, list) or not adapters:
        return False
    return all(
        isinstance(adapter, dict) and adapter.get("source") == FRAME_LOG_SOURCE
        for adapter in adapters
    )


def read_frame_log_rates(adapter, index):
    """Validate and return the two rate readings of one frame-log adapter row.

    `WriteAdapter` writes the rendered and presented counters as flat prefixed
    keys (docs/BENCHMARKS.md section 2); there is no `rendered` or `presented`
    object on the adapter row, and a report built from a frame log omits those
    objects as well as `memory` and `rungs`.
    """
    what = "report.adapters[%d]" % index
    values = {}
    for metric in RATE_METRICS:
        if metric not in adapter:
            raise GateError("%s is missing field(s): %s" % (what, metric))
        value = require_number(adapter.get(metric), "%s.%s" % (what, metric))
        if value < 0:
            raise GateError("%s.%s must not be negative: %s" % (what, metric, value))
        values[metric] = value
    return values


def select_host_class(report, targets):
    """Choose the baseline host class matching every adapter row (issue #842).

    Returns None for a legacy single-object baseline. Raises HostClassError
    with the known class names when no listed class matches. When several
    patterns match, a row whose cpu_count and ram_class agree with the report's
    host description wins; remaining ties go to the first declared row.
    """
    classes = targets.get("host_classes")
    if not classes:
        return None
    descriptions = [
        adapter.get("description")
        for adapter in report.get("adapters", [])
        if isinstance(adapter, dict)
    ]
    known = [cls["name"] for cls in classes]
    candidates = [
        cls for cls in classes
        if descriptions
        and all(adapter_pattern_matches(cls["adapter_pattern"], desc) for desc in descriptions)
    ]
    if not candidates:
        raise HostClassError(
            "report adapter(s) %s match no baseline host class; known classes: %s"
            % (", ".join(repr(desc) for desc in descriptions), ", ".join(known)),
            known_classes=known,
        )
    if len(candidates) > 1:
        cpu, ram_bytes = parse_report_host(report)
        narrowed = []
        for cls in candidates:
            if cpu is not None and cls["cpu_count"] != cpu:
                continue
            if ram_bytes is not None:
                cls_ram = parse_ram_bytes(cls["ram_class"])
                if cls_ram is not None and cls_ram != ram_bytes:
                    continue
            narrowed.append(cls)
        if narrowed:
            candidates = narrowed
    return candidates[0]


def is_regression(metric, value, target, tolerance_pct):
    """Whether a cost regressed beyond its documented tolerance.

    A cost regresses when it rises above target * (1 + tolerance / 100).
    """
    ceiling = target * (1.0 + tolerance_pct / 100.0)
    return value > ceiling


def is_rate_regression(value, target, tolerance_pct):
    """Whether a rate fell below its documented floor (issue #951).

    A rate is a floor: it regresses when it falls below target * (1 -
    tolerance / 100), the mirror of the cost ceiling rule.
    """
    floor = target * (1.0 - tolerance_pct / 100.0)
    return value < floor


def fmt_rate_delta(value, target):
    delta = value - target
    pct = (delta / target * 100.0) if target else 0.0
    sign = "+" if delta >= 0 else "-"
    return "%s%g fps (%s%g%%)" % (sign, abs(delta), sign, abs(pct))


def fmt_delta(value, target):
    delta = value - target
    pct = (delta / target * 100.0) if target else 0.0
    sign = "+" if delta >= 0 else "-"
    return "%s%g ms (%s%g%%)" % (sign, abs(delta), sign, abs(pct))


def fmt_bytes_delta(value, target):
    delta = value - target
    pct = (delta / target * 100.0) if target else 0.0
    sign = "+" if delta >= 0 else "-"
    return "%s%g bytes (%s%g%%)" % (sign, abs(delta), sign, abs(pct))


def metric_frame_time_key(metric):
    """Map a Stage 4 metric name to its frame_time block key."""
    key = FRAME_TIME_KEYS.get(metric)
    if key is None:
        raise GateError("unknown metric %r" % metric)
    return key


def read_gpu_time_metric(gpu, metric, what):
    """Return (value, None) for one GPU time metric, or (None, reason) when absent."""
    require_mapping(gpu, what)
    key = GPU_TIME_KEYS[metric]
    if key not in gpu:
        return None, "%s.%s is missing" % (what, key)
    value = require_number(gpu.get(key), "%s.%s" % (what, key))
    if value < 0:
        raise GateError("%s.%s must not be negative: %s" % (what, key, value))
    return value, None


def read_adapter_metric_value(report, adapter, index, metric):
    """Return (value, None) for one adapter-row cost metric, or (None, reason)."""
    what = "report.adapters[%d]" % index
    if metric in FRAME_TIME_KEYS:
        key = FRAME_TIME_KEYS[metric]
        frame_time = adapter.get("frame_time", {})
        if key not in frame_time:
            return None, "frame_time.%s is not reported" % key
        value = require_number(frame_time.get(key), "%s.frame_time.%s" % (what, key))
        if value <= 0:
            raise GateError(
                "%s.frame_time.%s must be positive: %s" % (what, key, value)
            )
        return value, None
    if metric in COPY_METRICS:
        copies = adapter.get("copies")
        if copies is None:
            return None, "copies is not reported"
        require_mapping(copies, what + ".copies")
        if "bytes_per_frame_mean" not in copies:
            return None, "copies.bytes_per_frame_mean is not reported"
        value = require_number(
            copies.get("bytes_per_frame_mean"), what + ".copies.bytes_per_frame_mean"
        )
        if value < 0:
            raise GateError(
                "%s.copies.bytes_per_frame_mean must not be negative: %s" % (what, value)
            )
        return value, None
    if metric in GPU_TIME_KEYS:
        gpu = adapter.get("gpu_time")
        if gpu is None:
            return None, "gpu_time is not reported"
        return read_gpu_time_metric(gpu, metric, what + ".gpu_time")
    raise GateError("unknown metric %r" % metric)


def compare_cost_metric(lines, metric, value, target_row):
    """Append one comparison line and return whether the metric regressed."""
    target = target_row["target"]
    tolerance = target_row["tolerance_pct"]
    regressed = is_regression(metric, value, target, tolerance)
    delta = (fmt_bytes_delta(value, target)
             if metric in COPY_METRICS else fmt_delta(value, target))
    lines.append(
        "  %s: value=%g target=%g tolerance=%g%% status=%s delta=%s"
        % (metric, value, target, tolerance, "REGRESSED" if regressed else "ok", delta)
    )
    return regressed


def cache_floors(targets):
    """The warm hits floor and cold misses floor a baseline carries."""
    floors = dict(DEFAULT_CACHE_FLOORS)
    block = targets.get("cache")
    if isinstance(block, dict):
        for key in CACHE_FLOOR_KEYS:
            floors[key] = block.get(key, floors[key])
    return floors


def cache_reasons(mode, counts, floors):
    """The rule reasons for one hit/miss/entry count under `mode`."""
    reasons = []
    if mode == "warm":
        if counts["hits"] <= counts["misses"]:
            reasons.append("hits %d must exceed misses %d" % (counts["hits"], counts["misses"]))
        if counts["hits"] < floors["warm_hits_floor"]:
            reasons.append(
                "hits %d below warm_hits_floor %d" % (counts["hits"], floors["warm_hits_floor"])
            )
    else:
        if counts["misses"] < floors["cold_misses_floor"]:
            reasons.append(
                "misses %d below cold_misses_floor %d"
                % (counts["misses"], floors["cold_misses_floor"])
            )
    return reasons


def evaluate_cache(adapter, index, floors):
    """Return (passed, lines) for one adapter's cache counts.

    A missing cache block is tolerated. A warm run (declared, or inferred when
    the mode is not declared and there are no misses) must report more hits
    than misses and at least `warm_hits_floor` hits; a cold run must report at
    least `cold_misses_floor` misses. A declared mode whose counts break its
    rule fails. Issue #841: the same checks apply to the additive
    `shader_cache` and `pso_cache` sub-objects when they are present.
    """
    if adapter.get("source") == FRAME_LOG_SOURCE:
        # A frame log opens no adapter and runs no translation workload, so its
        # cache block stays at its zero values and is not a measurement (issue
        # #951, docs/BENCHMARKS.md section 6.8).
        return True, ["  cache: not applicable to a frame-log report (skipped)"]
    declared, stats = read_cache(adapter, index)
    if stats is None:
        return True, ["  cache: not reported (skipped)"]
    mode = declared if declared is not None else ("warm" if stats["misses"] == 0 else "cold")
    reasons = cache_reasons(mode, stats, floors)
    ok = not reasons
    entries = "?" if stats["entries"] is None else str(stats["entries"])
    line = "  cache: mode=%s declared=%s hits=%d misses=%d entries=%s status=%s" % (
        mode,
        declared if declared is not None else "none",
        stats["hits"],
        stats["misses"],
        entries,
        "ok" if ok else "FAILED",
    )
    if reasons:
        line += " reason=%s" % "; ".join(reasons)
    lines = [line]
    passed = ok
    for name in CACHE_SUBOBJECTS:
        counts = stats["subobjects"].get(name)
        if counts is None:
            continue
        sub_reasons = cache_reasons(mode, counts, floors)
        sub_ok = not sub_reasons
        if not sub_ok:
            passed = False
        sub_line = "  cache.%s: mode=%s declared=%s hits=%d misses=%d entries=%d status=%s" % (
            name,
            mode,
            declared if declared is not None else "none",
            counts["hits"],
            counts["misses"],
            counts["entries"],
            "ok" if sub_ok else "FAILED",
        )
        if sub_reasons:
            sub_line += " reason=%s" % "; ".join(sub_reasons)
        lines.append(sub_line)
    return passed, lines


def evaluate_budget_tier(report, expected_tier, frame_log=None):
    """Return (passed, lines) asserting the stage4 verdict names the tier and reports every metric.

    The tier thresholds stay reported and not enforced on the shared runner
    (docs/BENCHMARKS.md 6.5); this check only proves the verdict selected the
    tier and that every Stage 4 metric has a reading in the document. For a
    frame-log report (issue #951) the five rows the log cannot measure are not
    applicable with a printed reason instead of a failure, and a
    measured_per_title of false is accepted for the same reason.
    """
    if frame_log is None:
        frame_log = is_frame_log_report(report)
    stage4 = report.get("stage4")
    if not isinstance(stage4, dict):
        raise GateError("report has no stage4 verdict to check the budget tier against")
    lines = []
    passed = True
    declared = stage4.get("budget_tier")
    tier_ok = isinstance(declared, str) and declared == expected_tier
    if not tier_ok:
        passed = False
    lines.append(
        "stage4 budget tier: expected=%s declared=%r status=%s"
        % (expected_tier, declared, "ok" if tier_ok else "MISMATCH")
    )
    measured_per_title = stage4.get("measured_per_title")
    if measured_per_title is not True:
        if frame_log:
            lines.append(
                "stage4 measured_per_title: %r status=NOT-APPLICABLE reason=%s"
                % (measured_per_title, FRAME_LOG_NA_REASON)
            )
        else:
            passed = False
            lines.append(
                "stage4 measured_per_title: %r status=FAILED"
                % (measured_per_title,)
            )
    else:
        lines.append("stage4 measured_per_title: True status=ok")
    metrics = stage4.get("metrics")
    if not isinstance(metrics, list):
        raise GateError("report.stage4.metrics is missing or not an array")
    rows = {}
    for index, row in enumerate(metrics):
        what = "report.stage4.metrics[%d]" % index
        require_mapping(row, what)
        name = row.get("metric")
        if not isinstance(name, str) or not name:
            raise GateError("%s.metric is missing or not a non-empty string" % what)
        measured = row.get("measured")
        if not isinstance(measured, bool):
            raise GateError("%s.measured is not a boolean: %r" % (what, measured))
        value = None
        if measured:
            value = require_number(row.get("value"), what + ".value")
        rows[name] = {"measured": measured, "value": value}
    missing = [name for name in STAGE4_METRICS if name not in rows]
    unmeasured = [name for name in STAGE4_METRICS if name in rows and not rows[name]["measured"]]
    exempt = []
    if frame_log:
        exempt = [name for name in unmeasured if name in FRAME_LOG_UNMEASURED_ROWS]
    failing_unmeasured = [name for name in unmeasured if name not in exempt]
    metrics_ok = not missing and not failing_unmeasured
    if not metrics_ok:
        passed = False
    line = (
        "stage4 metrics: reported=%d expected=%d missing=%d unmeasured=%d"
        % (len(rows), len(STAGE4_METRICS), len(missing), len(failing_unmeasured))
    )
    if exempt:
        line += " not_applicable=%d" % len(exempt)
    line += " status=%s" % ("ok" if metrics_ok else "FAILED")
    lines.append(line)
    if missing:
        lines.append("  missing metrics: %s" % ", ".join(missing))
    if failing_unmeasured:
        lines.append("  unmeasured metrics: %s" % ", ".join(failing_unmeasured))
    if exempt:
        lines.append("  not applicable (%s): %s" % (FRAME_LOG_NA_REASON, ", ".join(exempt)))
    return passed, lines


def evaluate_memory_band(report, band_table):
    """Return (passed, lines) checking the stage4 memory band input (issue #755).

    The three memory and copy rows carry the ceilings of the memory policy
    selected for the adapter band (or the documented band option when the host
    publishes no VRAM), the memory_budget block's band and limits agree with the
    baseline's memory_bands table, and a band status of fail leaves targets_met
    false. A report without a stage4 block or a memory_budget block is tolerated
    so an older report keeps passing.
    """
    stage4 = report.get("stage4")
    if not isinstance(stage4, dict):
        return True, ["stage4 memory band: not reported (skipped)"]
    budget = stage4.get("memory_budget")
    if budget is None:
        return True, ["stage4 memory band: no memory_budget block (skipped)"]
    require_mapping(budget, "report.stage4.memory_budget")
    reasons = []
    band = budget.get("band")
    if not isinstance(band, str) or not band:
        raise GateError("report.stage4.memory_budget.band is missing or not a non-empty string")
    if band not in MEMORY_BAND_NAMES:
        reasons.append("memory_budget.band %r is not one of %s" % (band, ", ".join(MEMORY_BAND_NAMES)))
    ceilings = band_table.get(band)
    if band_table and ceilings is None:
        reasons.append("memory_budget.band %r is not in the baseline memory_bands table" % band)
    if ceilings is not None:
        for key in MEMORY_BAND_CEILING_KEYS:
            value = require_count(budget.get(key), "report.stage4.memory_budget.%s" % key)
            if value != ceilings[key]:
                reasons.append(
                    "memory_budget.%s %d is not the %s ceiling %d" % (key, value, band, ceilings[key])
                )
    memory_band = stage4.get("memory_band")
    if memory_band is not None and not isinstance(memory_band, str):
        raise GateError("report.stage4.memory_band is not a string: %r" % (memory_band,))
    rows = {}
    metrics = stage4.get("metrics") if memory_band else None
    if metrics is not None:
        if not isinstance(metrics, list):
            raise GateError("report.stage4.metrics is missing or not an array")
        for index, row in enumerate(metrics):
            what = "report.stage4.metrics[%d]" % index
            require_mapping(row, what)
            name = row.get("metric")
            if not isinstance(name, str) or not name:
                raise GateError("%s.metric is missing or not a non-empty string" % what)
            measured = row.get("measured")
            if not isinstance(measured, bool):
                raise GateError("%s.measured is not a boolean: %r" % (what, measured))
            has_target = row.get("has_target", False)
            if not isinstance(has_target, bool):
                raise GateError("%s.has_target is not a boolean: %r" % (what, has_target))
            target = None
            if has_target:
                target = require_number(row.get("target"), what + ".target")
            rows[name] = {"measured": measured, "has_target": has_target, "target": target}
    if memory_band:
        if memory_band not in MEMORY_BAND_NAMES:
            reasons.append("memory_band %r is not one of %s" % (memory_band, ", ".join(MEMORY_BAND_NAMES)))
        band_ceilings = band_table.get(memory_band)
        if band_table and band_ceilings is None:
            reasons.append("memory_band %r is not in the baseline memory_bands table" % memory_band)
        for name, key in MEMORY_BAND_ROWS:
            row = rows.get(name)
            if row is None:
                reasons.append("memory_band %s: metric row %s is missing" % (memory_band, name))
                continue
            if not row["measured"]:
                reasons.append("memory_band %s: %s is unmeasured" % (memory_band, name))
                continue
            if not row["has_target"]:
                reasons.append("memory_band %s: %s carries no ceiling" % (memory_band, name))
                continue
            if band_ceilings is not None and row["target"] != band_ceilings[key]:
                reasons.append(
                    "memory_band %s: %s target %g is not the %s ceiling %d"
                    % (memory_band, name, row["target"], key, band_ceilings[key])
                )
    status = budget.get("status")
    if status == "fail" and stage4.get("targets_met") is not False:
        reasons.append("memory_budget.status is fail and targets_met is not false")
    passed = not reasons
    line = "stage4 memory band: band=%s memory_band=%s status=%s" % (
        band,
        memory_band if memory_band else "none",
        "ok" if passed else "FAILED",
    )
    if reasons:
        line += " reason=%s" % "; ".join(reasons)
    return passed, [line]


def evaluate_with_context(report, targets, expected_budget_tier=None):
    """Return (passed, lines, context) comparing every adapter against the baseline."""
    adapters = validate_report(report)
    frame_log = is_frame_log_report(report)
    selected = None
    if frame_log:
        profile = targets.get("frame_log")
        if profile is None:
            raise GateError(
                "baseline has no frame_log profile for a frame-log report"
            )
        active = profile["metrics"]
        floors = dict(DEFAULT_CACHE_FLOORS)
        context = {
            "host_class": "frame log",
            "adapter_pattern": None,
            "cpu_count": None,
            "ram_class": None,
            "legacy_baseline": False,
            "frame_log": True,
        }
    else:
        selected = select_host_class(report, targets)
        if selected is not None:
            active = selected["metrics"]
            floors = selected["cache"]
            context = {
                "host_class": selected["name"],
                "adapter_pattern": selected["adapter_pattern"],
                "cpu_count": selected["cpu_count"],
                "ram_class": selected["ram_class"],
                "legacy_baseline": False,
            }
        else:
            active = targets
            floors = cache_floors(targets)
            context = {
                "host_class": targets.get("host_class", "legacy"),
                "adapter_pattern": None,
                "cpu_count": None,
                "ram_class": None,
                "legacy_baseline": True,
            }
    lines = []
    passed = True
    title = report.get("title_id", "<unknown>")
    lines.append("Stage 4 performance gate for title %r" % title)
    if frame_log:
        lines.append(
            "selected host class: frame log (frame-log report profile, source marker detected)"
        )
    elif selected is not None:
        lines.append(
            "selected host class: %s (adapter_pattern=%r cpu_count=%d ram_class=%s)"
            % (selected["name"], selected["adapter_pattern"],
               selected["cpu_count"], selected["ram_class"])
        )
    else:
        lines.append(
            "selected host class: %s (legacy single-object baseline)"
            % context["host_class"]
        )
    lines.append("baseline targets: mean_ms=%g p99_ms=%g (tolerance %g%%)"
                 % (active["frame_time_mean_ms"]["target"],
                    active["frame_time_p99_ms"]["target"],
                    active["frame_time_mean_ms"]["tolerance_pct"]))
    if frame_log:
        lines.append(
            "frame-log rate targets: rendered_fps=%g presented_fps=%g (floor tolerance %g%%)"
            % (active["rendered_fps"]["target"],
               active["presented_fps"]["target"],
               active["rendered_fps"]["tolerance_pct"])
        )
    lines.append("cache floors: warm_hits_floor=%d cold_misses_floor=%d"
                 % (floors["warm_hits_floor"], floors["cold_misses_floor"]))
    for index, adapter in enumerate(adapters):
        description = adapter.get("description", "adapter %d" % index)
        frame_time = adapter["frame_time"]
        rate_values = read_frame_log_rates(adapter, index) if frame_log else {}
        lines.append("adapter %d: %s" % (index, description))
        for metric in FRAME_TIME_METRICS + COPY_METRICS:
            target_row = active.get(metric)
            if target_row is None:
                continue
            value, skip_reason = read_adapter_metric_value(report, adapter, index, metric)
            if value is None:
                lines.append("  %s: status=skipped reason=%s" % (metric, skip_reason))
                continue
            if compare_cost_metric(lines, metric, value, target_row):
                passed = False
        if frame_log:
            for metric in RATE_METRICS:
                target_row = active[metric]
                target = target_row["target"]
                tolerance = target_row["tolerance_pct"]
                value = rate_values[metric]
                regressed = is_rate_regression(value, target, tolerance)
                if regressed:
                    passed = False
                lines.append(
                    "  %s: value=%g target=%g tolerance=%g%% status=%s delta=%s"
                    % (metric, value, target, tolerance,
                       "REGRESSED" if regressed else "ok",
                       fmt_rate_delta(value, target))
                )
        cache_passed, cache_lines = evaluate_cache(adapter, index, floors)
        if not cache_passed:
            passed = False
        lines.extend(cache_lines)
    adapter_gpu_seen = any(
        isinstance(adapter, dict) and adapter.get("gpu_time") is not None
        for adapter in adapters
    )
    if adapter_gpu_seen:
        for index, adapter in enumerate(adapters):
            if adapter.get("gpu_time") is None:
                continue
            for metric in GPU_TIME_METRICS:
                target_row = active.get(metric)
                if target_row is None:
                    continue
                value, skip_reason = read_gpu_time_metric(
                    adapter.get("gpu_time"), metric,
                    "report.adapters[%d].gpu_time" % index,
                )
                if value is None:
                    lines.append("  %s: status=skipped reason=%s" % (metric, skip_reason))
                    continue
                if compare_cost_metric(lines, metric, value, target_row):
                    passed = False
    else:
        report_gpu = report.get("gpu_time")
        for metric in GPU_TIME_METRICS:
            target_row = active.get(metric)
            if target_row is None:
                continue
            if report_gpu is None:
                lines.append("  %s: status=skipped reason=gpu_time is not reported" % metric)
                continue
            value, skip_reason = read_gpu_time_metric(report_gpu, metric, "report.gpu_time")
            if value is None:
                lines.append("  %s: status=skipped reason=%s" % (metric, skip_reason))
                continue
            if compare_cost_metric(lines, metric, value, target_row):
                passed = False
    memory_passed, memory_lines = evaluate_memory_band(
        report, targets.get("memory_bands", {})
    )
    if not memory_passed:
        passed = False
    lines.extend(memory_lines)
    if expected_budget_tier is not None:
        tier_passed, tier_lines = evaluate_budget_tier(
            report, expected_budget_tier, frame_log=frame_log
        )
        if not tier_passed:
            passed = False
        lines.extend(tier_lines)
    return passed, lines, context


def evaluate(report, targets, expected_budget_tier=None):
    """Return (passed, lines) comparing every adapter against the baseline."""
    passed, lines, _ = evaluate_with_context(report, targets, expected_budget_tier)
    return passed, lines


def evaluate_warm_cache_coverage(document, hotset_floor_pct):
    """Return (passed, lines) for one warm-cache coverage document (issue #841).

    The document is `blackwall.warm-cache-coverage/1` with a `hotset_coverage`
    member (`blackwall.warm-cache-hotset-coverage/1`). The recorded states must
    have at least one hit, the hit/miss/corrupt counts must add up, and the
    hot set coverage percentage must reach `hotset_floor_pct`.
    """
    require_mapping(document, "coverage report")
    schema = document.get("schema")
    if schema != WARM_CACHE_COVERAGE_SCHEMA:
        raise GateError(
            "coverage schema %r is not %r" % (schema, WARM_CACHE_COVERAGE_SCHEMA)
        )
    required = ("recorded_states", "hit_count", "miss_count", "corrupt_count", "coverage_pct")
    missing = [key for key in required if key not in document]
    if missing:
        raise GateError("coverage report is missing field(s): %s" % ", ".join(missing))
    recorded = require_count(document.get("recorded_states"), "coverage.recorded_states")
    hits = require_count(document.get("hit_count"), "coverage.hit_count")
    misses = require_count(document.get("miss_count"), "coverage.miss_count")
    corrupt = require_count(document.get("corrupt_count"), "coverage.corrupt_count")
    coverage_pct = require_number(document.get("coverage_pct"), "coverage.coverage_pct")
    reasons = []
    if recorded == 0:
        reasons.append("recorded_states is zero")
    if hits == 0:
        reasons.append("hit_count is zero")
    if hits + misses + corrupt != recorded:
        reasons.append(
            "hit_count %d + miss_count %d + corrupt_count %d != recorded_states %d"
            % (hits, misses, corrupt, recorded)
        )
    hotset = document.get("hotset_coverage")
    covered = drawn = 0
    hot_pct = 0.0
    if hotset is None:
        reasons.append("hotset_coverage is missing")
    else:
        require_mapping(hotset, "coverage.hotset_coverage")
        hotset_schema = hotset.get("schema")
        if hotset_schema != HOTSET_COVERAGE_SCHEMA:
            raise GateError(
                "hotset_coverage schema %r is not %r" % (hotset_schema, HOTSET_COVERAGE_SCHEMA)
            )
        hot_required = ("drawn_states", "covered_drawn_states", "uncovered_drawn_states",
                        "coverage_pct")
        missing = [key for key in hot_required if key not in hotset]
        if missing:
            raise GateError(
                "hotset_coverage is missing field(s): %s" % ", ".join(missing)
            )
        drawn = require_count(hotset.get("drawn_states"), "hotset_coverage.drawn_states")
        covered = require_count(hotset.get("covered_drawn_states"),
                                "hotset_coverage.covered_drawn_states")
        uncovered = require_count(hotset.get("uncovered_drawn_states"),
                                  "hotset_coverage.uncovered_drawn_states")
        hot_pct = require_number(hotset.get("coverage_pct"), "hotset_coverage.coverage_pct")
        if drawn == 0:
            reasons.append("hotset_coverage.drawn_states is zero")
        if covered + uncovered != drawn:
            reasons.append(
                "covered_drawn_states %d + uncovered_drawn_states %d != drawn_states %d"
                % (covered, uncovered, drawn)
            )
        expected_pct = (100.0 * covered / drawn) if drawn else 0.0
        if abs(hot_pct - expected_pct) > 0.01:
            reasons.append(
                "hotset_coverage.coverage_pct %g does not match %d/%d (%g)"
                % (hot_pct, covered, drawn, expected_pct)
            )
        if hot_pct < hotset_floor_pct:
            reasons.append(
                "hotset_coverage.coverage_pct %g below hotset_floor_pct %g"
                % (hot_pct, hotset_floor_pct)
            )
    passed = not reasons
    line = (
        "warm-cache coverage: recorded=%d hits=%d misses=%d corrupt=%d "
        "state_coverage=%g%% hotset=%d/%d (%g%%) floor=%g%% status=%s"
        % (recorded, hits, misses, corrupt, coverage_pct, covered, drawn, hot_pct,
           hotset_floor_pct, "ok" if passed else "FAILED")
    )
    if reasons:
        line += " reason=%s" % "; ".join(reasons)
    return passed, [line]


def build_summary(report, context, passed, exit_code, lines, error=None,
                  known_classes=None, report_only=False):
    """Build the blackwall.stage4-gate-summary/1 JSON summary for --json-summary."""
    title_id = ""
    if isinstance(report, dict) and isinstance(report.get("title_id"), str):
        title_id = report.get("title_id")
    summary = {
        "schema": SUMMARY_SCHEMA,
        "title_id": title_id,
        "host_class": context.get("host_class") if context else None,
        "legacy_baseline": bool(context.get("legacy_baseline")) if context else False,
        "passed": bool(passed),
        "exit_code": exit_code,
        "lines": list(lines),
    }
    if context and context.get("adapter_pattern") is not None:
        summary["adapter_pattern"] = context["adapter_pattern"]
        summary["cpu_count"] = context["cpu_count"]
        summary["ram_class"] = context["ram_class"]
    if known_classes:
        summary["known_classes"] = list(known_classes)
    if error is not None:
        summary["error"] = error
    if report_only:
        summary["report_only"] = True
    return summary


def write_summary(path, summary):
    try:
        with open(path, "w", encoding="utf-8") as handle:
            json.dump(summary, handle, indent=2)
            handle.write("\n")
    except OSError as error:
        raise GateError("cannot write JSON summary '%s': %s" % (path, error))


def baseline_path():
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "stage4_baseline.json")


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Compare a Stage 4 bench JSON report against the stored baseline."
    )
    parser.add_argument(
        "--report", default=None, help="Path to the Stage 4 JSON report."
    )
    parser.add_argument(
        "--coverage-json",
        default=None,
        help="Validate this warm-cache coverage JSON document instead of a bench report.",
    )
    parser.add_argument(
        "--baseline",
        default=baseline_path(),
        help="Path to the baseline JSON (default: tools/stage4_baseline.json).",
    )
    parser.add_argument(
        "--expect-budget-tier",
        default=None,
        help="Also assert the stage4 verdict names this budget tier and reports every metric.",
    )
    parser.add_argument(
        "--json-summary",
        default=None,
        help="Write the selected host class and the gate verdict as a JSON summary document.",
    )
    parser.add_argument(
        "--report-only",
        action="store_true",
        help="Print the threshold verdict and a REPORT-ONLY banner and exit 0 even "
             "when it fails or the report matches no baseline host class; a malformed "
             "report or baseline still exits 1 (issue #743).",
    )
    args = parser.parse_args(argv)
    report_only = bool(args.report_only)
    if (args.report is None) == (args.coverage_json is None):
        print("stage4-perf-gate: ERROR: pass exactly one of --report or --coverage-json")
        return 1

    report = None
    context = None
    try:
        targets = load_baseline(args.baseline)
        if args.coverage_json is not None:
            document = load_json(args.coverage_json, "coverage report")
            passed, lines = evaluate_warm_cache_coverage(
                document, targets["warm_cache"]["hotset_floor_pct"]
            )
        else:
            report = load_json(args.report, "report")
            passed, lines, context = evaluate_with_context(
                report, targets, args.expect_budget_tier
            )
    except HostClassError as error:
        message = "stage4-perf-gate: NO-HOST-CLASS: %s" % error
        print(message)
        exit_code = EXIT_OK if report_only else EXIT_NO_HOST_CLASS
        if args.json_summary:
            summary = build_summary(
                report, None, False, exit_code, [message],
                error=str(error), known_classes=error.known_classes,
                report_only=report_only,
            )
            try:
                write_summary(args.json_summary, summary)
            except GateError as write_error:
                print("stage4-perf-gate: ERROR: %s" % write_error)
                return EXIT_FAIL
        if report_only:
            print(REPORT_ONLY_BANNER)
        return exit_code
    except GateError as error:
        print("stage4-perf-gate: ERROR: %s" % error)
        return EXIT_FAIL

    exit_code = EXIT_OK if passed else EXIT_FAIL
    reported_exit_code = EXIT_OK if report_only else exit_code
    if args.json_summary:
        try:
            write_summary(
                args.json_summary,
                build_summary(report, context, passed, reported_exit_code, lines,
                              report_only=report_only),
            )
        except GateError as error:
            print("stage4-perf-gate: ERROR: %s" % error)
            return EXIT_FAIL

    for line in lines:
        print(line)
    if report_only:
        print(REPORT_ONLY_BANNER)
        print(
            "stage4-perf-gate: REPORT-ONLY - the %s verdict was logged and not enforced"
            % ("passing" if passed else "failing")
        )
        return EXIT_OK
    if passed:
        if args.coverage_json is not None:
            print("stage4-perf-gate: PASS - warm-cache coverage reached the hotset floor")
        else:
            print("stage4-perf-gate: PASS - no regression beyond documented tolerances and every reported cache count agreed")
        return EXIT_OK
    if args.coverage_json is not None:
        print("stage4-perf-gate: FAIL - warm-cache coverage did not reach the hotset floor")
    else:
        print("stage4-perf-gate: FAIL - a gate rule failed (regression, cache counts or budget tier)")
    return EXIT_FAIL


if __name__ == "__main__":
    sys.exit(main())
