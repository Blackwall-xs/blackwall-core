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
)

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
    A declared `cache_mode` must be one of CACHE_MODES. A cache block is held to
    non-negative whole `hits` and `misses`, with `entries` validated when present.
    """
    what = "report.adapters[%d]" % index
    declared = adapter.get("cache_mode")
    if "cache_mode" in adapter:
        if not isinstance(declared, str) or declared not in CACHE_MODES:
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
        read_cache(adapter, index)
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
    targets["cache"] = load_cache_floors(baseline)
    targets["memory_bands"] = load_memory_bands(baseline)
    targets["warm_cache"] = load_warm_cache_floors(baseline)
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


def evaluate_budget_tier(report, expected_tier):
    """Return (passed, lines) asserting the stage4 verdict names the tier and reports every metric.

    The tier thresholds stay reported and not enforced on the shared runner
    (docs/BENCHMARKS.md 6.5); this check only proves the verdict selected the
    tier and that every Stage 4 metric has a reading in the document.
    """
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
        passed = False
    lines.append(
        "stage4 measured_per_title: %r status=%s"
        % (measured_per_title, "ok" if measured_per_title is True else "FAILED")
    )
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
    metrics_ok = not missing and not unmeasured
    if not metrics_ok:
        passed = False
    lines.append(
        "stage4 metrics: reported=%d expected=%d missing=%d unmeasured=%d status=%s"
        % (len(rows), len(STAGE4_METRICS), len(missing), len(unmeasured), "ok" if metrics_ok else "FAILED")
    )
    if missing:
        lines.append("  missing metrics: %s" % ", ".join(missing))
    if unmeasured:
        lines.append("  unmeasured metrics: %s" % ", ".join(unmeasured))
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


def evaluate(report, targets, expected_budget_tier=None):
    """Return (passed, lines) comparing every adapter against the baseline."""
    adapters = validate_report(report)
    floors = cache_floors(targets)
    lines = []
    passed = True
    title = report.get("title_id", "<unknown>")
    lines.append("Stage 4 performance gate for title %r" % title)
    lines.append("baseline targets: mean_ms=%g p99_ms=%g (tolerance %g%%)"
                 % (targets["frame_time_mean_ms"]["target"],
                    targets["frame_time_p99_ms"]["target"],
                    targets["frame_time_mean_ms"]["tolerance_pct"]))
    lines.append("cache floors: warm_hits_floor=%d cold_misses_floor=%d"
                 % (floors["warm_hits_floor"], floors["cold_misses_floor"]))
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
        cache_passed, cache_lines = evaluate_cache(adapter, index, floors)
        if not cache_passed:
            passed = False
        lines.extend(cache_lines)
    memory_passed, memory_lines = evaluate_memory_band(
        report, targets.get("memory_bands", {})
    )
    if not memory_passed:
        passed = False
    lines.extend(memory_lines)
    if expected_budget_tier is not None:
        tier_passed, tier_lines = evaluate_budget_tier(report, expected_budget_tier)
        if not tier_passed:
            passed = False
        lines.extend(tier_lines)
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
    args = parser.parse_args(argv)
    if (args.report is None) == (args.coverage_json is None):
        print("stage4-perf-gate: ERROR: pass exactly one of --report or --coverage-json")
        return 1

    try:
        targets = load_baseline(args.baseline)
        if args.coverage_json is not None:
            document = load_json(args.coverage_json, "coverage report")
            passed, lines = evaluate_warm_cache_coverage(
                document, targets["warm_cache"]["hotset_floor_pct"]
            )
        else:
            report = load_json(args.report, "report")
            passed, lines = evaluate(report, targets, args.expect_budget_tier)
    except GateError as error:
        print("stage4-perf-gate: ERROR: %s" % error)
        return 1

    for line in lines:
        print(line)
    if passed:
        if args.coverage_json is not None:
            print("stage4-perf-gate: PASS - warm-cache coverage reached the hotset floor")
        else:
            print("stage4-perf-gate: PASS - no regression beyond documented tolerances and every reported cache count agreed")
        return 0
    if args.coverage_json is not None:
        print("stage4-perf-gate: FAIL - warm-cache coverage did not reach the hotset floor")
    else:
        print("stage4-perf-gate: FAIL - a gate rule failed (regression, cache counts or budget tier)")
    return 1


if __name__ == "__main__":
    sys.exit(main())
