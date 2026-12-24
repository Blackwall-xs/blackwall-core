#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/stage4_perf_gate.py (Issue #590).

Covers improvement, within-tolerance, mean/p99 regression, and malformed or
missing-field reports. The gate itself lives in tools/stage4_perf_gate.py and
is exercised through its public functions and through its CLI exit status.
"""

import json
import os
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(REPO_ROOT, "tools")
sys.path.insert(0, TOOLS_DIR)

import stage4_perf_gate  # noqa: E402


def write_json(directory, name, content):
    path = os.path.join(directory, name)
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(content, handle)
    return path


def read_json(path):
    with open(path, "r", encoding="utf-8") as handle:
        return json.load(handle)


def baseline(target_mean=16.667, target_p99=33.333, tolerance=25.0,
             target_p95=25.0, target_bytes=67108864.0,
             target_gpu_mean=16.667, target_gpu_p95=25.0):
    return {
        "schema": "blackwall.bench.title/1",
        "title_id": "blackwall-synthetic",
        "profile": "blackwall-synthetic",
        "source": "test baseline",
        "metrics": {
            "frame_time_mean_ms": {"target": target_mean, "tolerance_pct": tolerance},
            "frame_time_p95_ms": {"target": target_p95, "tolerance_pct": tolerance},
            "frame_time_p99_ms": {"target": target_p99, "tolerance_pct": tolerance},
            "bytes_copied_per_frame": {"target": target_bytes, "tolerance_pct": tolerance},
            "gpu_time_mean_ms": {"target": target_gpu_mean, "tolerance_pct": tolerance},
            "gpu_time_p95_ms": {"target": target_gpu_p95, "tolerance_pct": tolerance},
        },
    }


def report(adapters):
    return {
        "schema": "blackwall.bench.title/1",
        "title_id": "blackwall-synthetic",
        "adapters": adapters,
    }


def adapter(description, mean_ms, p99_ms, p95_ms=None, bytes_per_frame_mean=None):
    frame_time = {"mean_ms": mean_ms, "p99_ms": p99_ms}
    if p95_ms is not None:
        frame_time["p95_ms"] = p95_ms
    row = {
        "description": description,
        "frame_time": frame_time,
    }
    if bytes_per_frame_mean is not None:
        row["copies"] = {"bytes_per_frame_mean": bytes_per_frame_mean}
    return row


def gpu_time_report(adapters, mean_ms=0.0, p95_ms=0.0):
    content = report(adapters)
    content["gpu_time"] = {
        "frames": 60,
        "mean_ms": mean_ms,
        "p95_ms": p95_ms,
        "max_ms": p95_ms,
    }
    return content


def cache_kind(hits, misses, entries):
    return {"hits": hits, "misses": misses, "entries": entries}


def cache_adapter(description, mode, hits, misses, entries=1, mean_ms=10.0, p99_ms=10.0,
                  shader=None, pso=None):
    row = adapter(description, mean_ms, p99_ms)
    if mode is not None:
        row["cache_mode"] = mode
    cache = {"hits": hits, "misses": misses}
    if entries is not None:
        cache["entries"] = entries
    if shader is not None:
        cache["shader_cache"] = shader
    if pso is not None:
        cache["pso_cache"] = pso
    row["cache"] = cache
    return row


def coverage_document(recorded=4, hits=4, misses=0, corrupt=0,
                      drawn=4, covered=3, uncovered=1, hot_pct=75.0):
    return {
        "schema": "blackwall.warm-cache-coverage/1",
        "recorded_states": recorded,
        "hit_count": hits,
        "miss_count": misses,
        "corrupt_count": corrupt,
        "blob_bytes": 96,
        "coverage_pct": (100.0 * hits / recorded) if recorded else 0.0,
        "missing_or_corrupt": [],
        "hotset_coverage": {
            "schema": "blackwall.warm-cache-hotset-coverage/1",
            "drawn_states": drawn,
            "covered_drawn_states": covered,
            "uncovered_drawn_states": uncovered,
            "absent_drawn_states": uncovered,
            "corrupt_drawn_states": 0,
            "missing_drawn_states": 0,
            "coverage_pct": hot_pct,
            "uncovered_hashes": [],
        },
    }


def cache_baseline(warm_hits_floor=1, cold_misses_floor=1,
                   host_class="windows-latest / Microsoft Basic Render Driver"):
    content = baseline()
    content["host_class"] = host_class
    content["cache"] = {
        host_class: {
            "warm_hits_floor": warm_hits_floor,
            "cold_misses_floor": cold_misses_floor,
        }
    }
    return content


def stage4_rows(overrides=None):
    rows = []
    for name in stage4_perf_gate.STAGE4_METRICS:
        row = {"metric": name, "measured": True, "value": 1.0}
        if overrides and name in overrides:
            row.update(overrides[name])
        rows.append(row)
    return rows


def tier_report(adapters, tier="30fps", measured_per_title=True, metrics=None):
    content = report(adapters)
    content["stage4"] = {
        "budget_tier": tier,
        "measured_per_title": measured_per_title,
        "metrics": stage4_rows() if metrics is None else metrics,
    }
    return content

def frame_log_adapter(mean_ms=10.0, p99_ms=12.0, rendered_fps=60.0, presented_fps=60.0,
                      source="frame_log"):
    """The exact adapter row shape WriteAdapter emits for a frame-log report.

    The rendered and presented counters are flat prefixed keys, not nested
    objects; there is no rendered or presented object on the row, and the
    frame-log adapter leaves cache_mode empty and the cache, memory and rungs
    values at their zero or empty values.
    """
    zero_kind = {"hits": 0, "misses": 0, "entries": 0}
    return {
        "description": "frame log",
        "class": "unknown",
        "heap_plan": "",
        "needs_staging_copy": False,
        "dedicated_video_memory": 0,
        "shared_system_memory": 0,
        "r2_rung": "",
        "output_resolution": {"width": 0, "height": 0},
        "cache_mode": "",
        "source": source,
        "cache": {"hits": 0, "misses": 0, "entries": 0,
                  "shader_cache": dict(zero_kind), "pso_cache": dict(zero_kind)},
        "frame_time": {
            "frames": 120,
            "mean_ms": mean_ms,
            "min_ms": mean_ms,
            "max_ms": p99_ms,
            "p50_ms": mean_ms,
            "p95_ms": p99_ms,
            "p99_ms": p99_ms,
            "stddev_ms": 0.0,
            "fps": rendered_fps,
        },
        "rendered_frames": 120,
        "rendered_fps": rendered_fps,
        "rendered_frame_ms_mean": mean_ms,
        "rendered_frame_ms_p99": p99_ms,
        "rendered_one_percent_low_fps": 1000.0 / p99_ms if p99_ms else 0.0,
        "rendered_dropped_presents": 0,
        "rendered_coalesced_presents": 0,
        "rendered_paced_presents": 0,
        "presented_frames": 120,
        "presented_fps": presented_fps,
        "presented_frame_ms_mean": mean_ms,
        "presented_frame_ms_p99": p99_ms,
        "presented_one_percent_low_fps": 1000.0 / p99_ms if p99_ms else 0.0,
        "presented_dropped_presents": 0,
        "presented_coalesced_presents": 0,
        "presented_paced_presents": 0,
        "page_ops": {},
        "copies": {},
        "memory": {"measured": False, "samples": 0, "rss_bytes": 0, "peak_rss_bytes": 0,
                   "commit_bytes": 0, "peak_commit_bytes": 0,
                   "observed_peak_rss_bytes": 0, "observed_peak_commit_bytes": 0,
                   "page_faults": 0, "tracked_gpu_bytes": 0, "peak_tracked_gpu_bytes": 0},
        "rungs": [],
    }


def frame_log_baseline(target_mean=16.667, target_p99=33.333, target_rate=60.0,
                       tolerance=25.0):
    content = baseline()
    content["frame_log"] = {
        "metrics": {
            "frame_time_mean_ms": {"target": target_mean, "tolerance_pct": tolerance},
            "frame_time_p99_ms": {"target": target_p99, "tolerance_pct": tolerance},
            "rendered_fps": {"target": target_rate, "tolerance_pct": tolerance},
            "presented_fps": {"target": target_rate, "tolerance_pct": tolerance},
        }
    }
    return content


def frame_log_rows(overrides=None):
    exempt = set(stage4_perf_gate.FRAME_LOG_UNMEASURED_ROWS)
    rows = stage4_rows(overrides)
    for row in rows:
        if row["metric"] in exempt and (overrides is None or row["metric"] not in overrides):
            row["measured"] = False
            row.pop("value", None)
    return rows


def frame_log_report(adapters=None, tier="60fps", measured_per_title=False,
                     metrics=None, arms=("frame-log",)):
    content = report(adapters if adapters is not None else [frame_log_adapter()])
    content["title_id"] = "frame-log"
    content["host"] = "frame log (offline)"
    if arms is not None:
        content["arms"] = list(arms)
    content["stage4"] = {
        "budget_tier": tier,
        "measured_per_title": measured_per_title,
        "metrics": frame_log_rows() if metrics is None else metrics,
    }
    return content


def band_table():
    """The shipped memory_bands fixture of tools/stage4_baseline.json."""
    return read_json(stage4_perf_gate.baseline_path())["memory_bands"]


def band_baseline():
    content = baseline()
    content["memory_bands"] = band_table()
    return content


def band_rows(band):
    ceilings = band_table()[band]
    overrides = {}
    for name, key in stage4_perf_gate.MEMORY_BAND_ROWS:
        overrides[name] = {"has_target": True, "target": float(ceilings[key])}
    return stage4_rows(overrides)


def band_report(band="6to10gib", memory_band="6to10gib", status="pass", targets_met=True,
                rows=None):
    content = report([adapter("WARP", 10.0, 10.0)])
    memory_budget = {"band": band, "rss_bytes": 1, "commit_bytes": 1, "tracked_gpu_bytes": 1}
    if band in band_table():
        memory_budget.update(band_table()[band])
    memory_budget.update({
        "rss_status": "pass",
        "commit_status": "pass",
        "gpu_status": "fail" if status == "fail" else "pass",
        "status": status,
    })
    content["stage4"] = {
        "budget_tier": "60fps",
        "memory_band": memory_band,
        "measured_per_title": True,
        "targets_met": targets_met,
        "metrics": band_rows(band) if rows is None else rows,
        "memory_budget": memory_budget,
    }
    return content


def host_class_row(name, pattern, target_mean=16.667, target_p99=33.333, tolerance=25.0,
                   cpu_count=2, ram_class="8 GiB", cache=None):
    row = {
        "name": name,
        "adapter_pattern": pattern,
        "cpu_count": cpu_count,
        "ram_class": ram_class,
        "metrics": {
            "frame_time_mean_ms": {"target": target_mean, "tolerance_pct": tolerance},
            "frame_time_p99_ms": {"target": target_p99, "tolerance_pct": tolerance},
        },
    }
    if cache is not None:
        row["cache"] = cache
    return row


def host_classes_baseline(classes):
    content = baseline()
    del content["metrics"]
    content["host_classes"] = classes
    return content


class TestStage4PerfGate(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def run_cli(self, report_path, baseline_path=None, extra=None):
        args = [sys.executable, os.path.join(TOOLS_DIR, "stage4_perf_gate.py")]
        if report_path is not None:
            args += ["--report", report_path]
        if baseline_path is not None:
            args += ["--baseline", baseline_path]
        if extra:
            args += list(extra)
        return subprocess.run(args, capture_output=True, text=True, cwd=REPO_ROOT)

    def test_improvement_passes(self):
        """A report faster than the baseline passes (value below target)."""
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 8.0, 12.0),
        ]))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        self.assertTrue(any("REGRESSED" not in line and "ok" in line for line in lines))

    def test_within_tolerance_passes(self):
        """A value within the documented tolerance passes."""
        base = write_json(self.tmp, "baseline.json", baseline())
        # 25% ceiling on mean 16.667 -> 20.83375; 20.0 is within tolerance.
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 20.0, 40.0),
        ]))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)

    def test_mean_regression_fails(self):
        """A mean above the ceiling fails."""
        base = write_json(self.tmp, "baseline.json", baseline())
        # ceiling = 16.667 * 1.25 = 20.83375; 21.0 regresses.
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 21.0, 20.0),
        ]))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        self.assertTrue(any("REGRESSED" in line and "frame_time_mean_ms" in line for line in lines))

    def test_p99_regression_fails(self):
        """A p99 above the ceiling fails."""
        base = write_json(self.tmp, "baseline.json", baseline())
        # ceiling = 33.333 * 1.25 = 41.66625; 42.0 regresses.
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 42.0),
        ]))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        self.assertTrue(any("REGRESSED" in line and "frame_time_p99_ms" in line for line in lines))

    def test_both_mean_and_p99_regression(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 25.0, 50.0),
        ]))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        mean_lines = [l for l in lines if "frame_time_mean_ms" in l]
        p99_lines = [l for l in lines if "frame_time_p99_ms" in l]
        self.assertTrue(any("REGRESSED" in l for l in mean_lines))
        self.assertTrue(any("REGRESSED" in l for l in p99_lines))

    # --- Issue #1072: p95, bytes copied and GPU time ceilings ---

    def test_frame_time_p95_within_tolerance_passes(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        # p95 ceiling = 25.0 * 1.25 = 31.25; 31.0 is within tolerance.
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 30.0, p95_ms=31.0),
        ]))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        self.assertTrue(any("frame_time_p95_ms:" in line and "status=ok" in line for line in lines))

    def test_frame_time_p95_regression_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        # p95 ceiling = 25.0 * 1.25 = 31.25; 32.0 regresses.
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 40.0, p95_ms=32.0),
        ]))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        self.assertTrue(any(
            "REGRESSED" in line and "frame_time_p95_ms" in line for line in lines
        ))

    def test_bytes_copied_per_frame_regression_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        # bytes ceiling = 67108864 * 1.25 = 83886080; 88000000 regresses.
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 12.0, p95_ms=11.0, bytes_per_frame_mean=88000000),
        ]))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        self.assertTrue(any(
            "REGRESSED" in line and "bytes_copied_per_frame" in line for line in lines
        ))

    def test_bytes_copied_per_frame_within_tolerance_passes(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 12.0, p95_ms=11.0, bytes_per_frame_mean=80000000),
        ]))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        self.assertTrue(any(
            "bytes_copied_per_frame:" in line and "status=ok" in line for line in lines
        ))

    def test_gpu_time_mean_regression_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        # gpu mean ceiling = 16.667 * 1.25 = 20.83375; 21.0 regresses.
        rep = write_json(self.tmp, "report.json", gpu_time_report([
            adapter("WARP", 10.0, 12.0, p95_ms=11.0, bytes_per_frame_mean=0.0),
        ], mean_ms=21.0, p95_ms=20.0))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        self.assertTrue(any(
            "REGRESSED" in line and "gpu_time_mean_ms" in line for line in lines
        ))

    def test_gpu_time_p95_regression_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        # gpu p95 ceiling = 25.0 * 1.25 = 31.25; 32.0 regresses.
        rep = write_json(self.tmp, "report.json", gpu_time_report([
            adapter("WARP", 10.0, 12.0, p95_ms=11.0, bytes_per_frame_mean=0.0),
        ], mean_ms=10.0, p95_ms=32.0))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        self.assertTrue(any(
            "REGRESSED" in line and "gpu_time_p95_ms" in line for line in lines
        ))

    def test_gpu_time_within_tolerance_passes(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", gpu_time_report([
            adapter("WARP", 10.0, 12.0, p95_ms=11.0, bytes_per_frame_mean=0.0),
        ], mean_ms=20.0, p95_ms=30.0))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        self.assertTrue(any("gpu_time_mean_ms:" in line and "status=ok" in line for line in lines))
        self.assertTrue(any("gpu_time_p95_ms:" in line and "status=ok" in line for line in lines))

    def test_cli_fails_on_p95_regression_and_gpu_time_regression(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", gpu_time_report([
            adapter("WARP", 10.0, 40.0, p95_ms=32.0, bytes_per_frame_mean=88000000),
        ], mean_ms=21.0, p95_ms=32.0))
        result = self.run_cli(rep, base)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("FAIL", result.stdout)
        for metric in ("frame_time_p95_ms", "bytes_copied_per_frame",
                       "gpu_time_mean_ms", "gpu_time_p95_ms"):
            self.assertIn(metric, result.stdout)

    def test_shipped_baseline_carries_the_extended_ceilings(self):
        path = stage4_perf_gate.baseline_path()
        content = read_json(path)
        rows = content["host_classes"][0]["metrics"]
        for metric in ("frame_time_p95_ms", "bytes_copied_per_frame",
                       "gpu_time_mean_ms", "gpu_time_p95_ms"):
            self.assertIn(metric, rows)
            self.assertGreater(rows[metric]["target"], 0.0)
        profile = content["frame_log"]["metrics"]
        for metric in ("frame_time_p95_ms", "gpu_time_mean_ms", "gpu_time_p95_ms"):
            self.assertIn(metric, profile)

    def assertGateError(self, report_content, baseline_path):
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.evaluate(report_content, stage4_perf_gate.load_baseline(baseline_path))

    def test_missing_schema_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", {
            "title_id": "blackwall-synthetic",
            "adapters": [adapter("WARP", 10.0, 10.0)],
        })
        self.assertGateError(read_json(rep), base)

    def test_empty_adapters_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "adapters": [],
        })
        self.assertGateError(read_json(rep), base)

    def test_missing_mean_ms_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", report([
            {"description": "WARP", "frame_time": {"p99_ms": 10.0}},
        ]))
        self.assertGateError(read_json(rep), base)

    def test_missing_p99_ms_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", report([
            {"description": "WARP", "frame_time": {"mean_ms": 10.0}},
        ]))
        self.assertGateError(read_json(rep), base)

    def test_malformed_json_fails_cli(self):
        path = os.path.join(self.tmp, "bad.json")
        with open(path, "w", encoding="utf-8") as handle:
            handle.write("{ not valid json")
        base = write_json(self.tmp, "baseline.json", baseline())
        result = self.run_cli(path, base)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ERROR", result.stdout)

    def test_missing_baseline_fails_cli(self):
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        result = self.run_cli(rep, os.path.join(self.tmp, "does-not-exist.json"))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ERROR", result.stdout)

    def test_passing_cli_exits_zero(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 8.0, 12.0),
        ]))
        result = self.run_cli(rep, base)
        self.assertEqual(result.returncode, 0)
        self.assertIn("PASS", result.stdout)

    def test_host_identity_and_build_identity_fields_are_tolerated(self):
        # Issue #1158: the additive adapter version fields and the root build
        # identity object validate and pass the gate, and an older report
        # without them still passes.
        base = write_json(self.tmp, "baseline.json", baseline())
        row = adapter("WARP", 8.0, 12.0)
        row["driver_version"] = "32.0.31013.0"
        row["d3d12_core_version"] = "10.0.22621.1"
        row["agility_sdk_version"] = "620"
        content = report([row])
        content["build_identity"] = {
            "commit": "ec46cd86",
            "dirty": False,
            "build_type": "Release",
            "compiler": "MSVC 19.44.35230",
            "date": "2026-12-24T00:00:00Z",
        }
        rep = write_json(self.tmp, "report.json", content)
        validated = stage4_perf_gate.validate_report(content)
        self.assertEqual(len(validated), 1)
        result = self.run_cli(rep, base)
        self.assertEqual(result.returncode, 0)
        self.assertIn("PASS", result.stdout)

        older = write_json(self.tmp, "older.json", report([adapter("WARP", 8.0, 12.0)]))
        older_result = self.run_cli(older, base)
        self.assertEqual(older_result.returncode, 0)
        self.assertIn("PASS", older_result.stdout)

    def test_failing_cli_exits_nonzero(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        # ceiling = 16.667 * 1.25 = 20.83375; 21.0 regresses.
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 21.0, 20.0),
        ]))
        result = self.run_cli(rep, base)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("FAIL", result.stdout)

    def test_wrong_schema_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep_path = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        content = read_json(rep_path)
        content["schema"] = "other.schema/1"
        with open(rep_path, "w", encoding="utf-8") as handle:
            json.dump(content, handle)
        self.assertGateError(read_json(rep_path), base)

    def test_is_regression_direction(self):
        self.assertTrue(stage4_perf_gate.is_regression("frame_time_mean_ms", 21.0, 16.667, 25.0))
        self.assertFalse(stage4_perf_gate.is_regression("frame_time_mean_ms", 10.0, 16.667, 25.0))
        # exactly at ceiling is not a regression (value > ceiling required)
        ceiling = 16.667 * 1.25
        self.assertFalse(stage4_perf_gate.is_regression("frame_time_mean_ms", ceiling, 16.667, 25.0))

    def test_baseline_default_tolerance(self):
        base = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": 16.667},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        targets = stage4_perf_gate.load_baseline(base)
        self.assertEqual(targets["frame_time_mean_ms"]["tolerance_pct"], 25.0)

    def test_delta_sign_no_double_minus(self):
        """A negative delta prints -8.421 ms, never --8.421 ms."""
        base = write_json(self.tmp, "baseline.json", baseline())
        # value below target -> negative delta.
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 8.0, 12.0),
        ]))
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        for line in lines:
            self.assertNotIn("--", line)

    def _report_with_frame_time(self, mean_ms, p99_ms):
        return write_json(self.tmp, "report.json", report([
            adapter("WARP", mean_ms, p99_ms),
        ]))

    def test_report_mean_zero_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(0.0, 10.0)), base)

    def test_report_mean_negative_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(-1.0, 10.0)), base)

    def test_report_p99_zero_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(10.0, 0.0)), base)

    def test_report_p99_negative_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(10.0, -5.0)), base)

    def test_report_mean_nan_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(float("nan"), 10.0)), base)

    def test_report_mean_positive_infinity_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(float("inf"), 10.0)), base)

    def test_report_mean_negative_infinity_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(float("-inf"), 10.0)), base)

    def test_report_p99_nan_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(10.0, float("nan"))), base)

    def test_report_p99_positive_infinity_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(10.0, float("inf"))), base)

    def test_baseline_target_zero_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": 0.0},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_baseline_target_negative_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": -5.0},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_baseline_target_nan_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": float("nan")},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_baseline_target_positive_infinity_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": float("inf")},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_baseline_tolerance_negative_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": 16.667, "tolerance_pct": -1.0},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_baseline_tolerance_nan_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": 16.667, "tolerance_pct": float("nan")},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_baseline_tolerance_positive_infinity_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": 16.667, "tolerance_pct": float("inf")},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_report_title_id_missing_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", {
            "schema": "blackwall.bench.title/1",
            "adapters": [adapter("WARP", 10.0, 10.0)],
        })
        self.assertGateError(read_json(rep), base)

    def test_report_title_id_null_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep_path = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        content = read_json(rep_path)
        content["title_id"] = None
        with open(rep_path, "w", encoding="utf-8") as handle:
            json.dump(content, handle)
        self.assertGateError(read_json(rep_path), base)

    def test_report_title_id_bool_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep_path = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        content = read_json(rep_path)
        content["title_id"] = True
        with open(rep_path, "w", encoding="utf-8") as handle:
            json.dump(content, handle)
        self.assertGateError(read_json(rep_path), base)

    def test_report_title_id_number_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep_path = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        content = read_json(rep_path)
        content["title_id"] = 123
        with open(rep_path, "w", encoding="utf-8") as handle:
            json.dump(content, handle)
        self.assertGateError(read_json(rep_path), base)

    def test_report_schema_null_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep_path = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        content = read_json(rep_path)
        content["schema"] = None
        with open(rep_path, "w", encoding="utf-8") as handle:
            json.dump(content, handle)
        self.assertGateError(read_json(rep_path), base)

    def test_report_schema_number_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep_path = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        content = read_json(rep_path)
        content["schema"] = 1.5
        with open(rep_path, "w", encoding="utf-8") as handle:
            json.dump(content, handle)
        self.assertGateError(read_json(rep_path), base)

    def test_report_p99_negative_infinity_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(10.0, float("-inf"))), base)

    def test_baseline_target_negative_infinity_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": float("-inf")},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_baseline_target_huge_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": 1.0e13},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_baseline_tolerance_negative_infinity_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": 16.667, "tolerance_pct": float("-inf")},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_baseline_title_id_missing_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "blackwall.bench.title/1",
            "metrics": {
                "frame_time_mean_ms": {"target": 16.667},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_baseline_schema_wrong_fails(self):
        base_path = write_json(self.tmp, "baseline.json", {
            "schema": "other.schema/1",
            "title_id": "blackwall-synthetic",
            "metrics": {
                "frame_time_mean_ms": {"target": 16.667},
                "frame_time_p99_ms": {"target": 33.333},
            },
        })
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base_path)

    def test_report_mean_huge_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(1.0e13, 10.0)), base)

    def test_report_p99_huge_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        self.assertGateError(read_json(self._report_with_frame_time(10.0, 1.0e13)), base)

    def test_report_frame_time_mean_null_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep_path = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        content = read_json(rep_path)
        content["adapters"][0]["frame_time"]["mean_ms"] = None
        with open(rep_path, "w", encoding="utf-8") as handle:
            json.dump(content, handle)
        self.assertGateError(read_json(rep_path), base)

    def test_report_frame_time_mean_string_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep_path = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        content = read_json(rep_path)
        content["adapters"][0]["frame_time"]["mean_ms"] = "fast"
        with open(rep_path, "w", encoding="utf-8") as handle:
            json.dump(content, handle)
        self.assertGateError(read_json(rep_path), base)

    def test_report_frame_time_mean_bool_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep_path = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        content = read_json(rep_path)
        content["adapters"][0]["frame_time"]["mean_ms"] = True
        with open(rep_path, "w", encoding="utf-8") as handle:
            json.dump(content, handle)
        self.assertGateError(read_json(rep_path), base)

    # --- Translation cache verdicts (issue #656) ---

    def _evaluate_rows(self, rows, baseline_path=None):
        base = baseline_path or write_json(self.tmp, "baseline.json", baseline())
        return stage4_perf_gate.evaluate(read_json(rows), stage4_perf_gate.load_baseline(base))

    def _report_rows(self, rows):
        return write_json(self.tmp, "report.json", report(rows))

    def test_warm_cache_with_more_hits_than_misses_passes(self):
        passed, lines = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "warm", 60, 0),
        ]))
        self.assertTrue(passed)
        self.assertTrue(any("cache: mode=warm" in line and "status=ok" in line for line in lines))

    def test_cold_cache_with_at_least_one_miss_passes(self):
        passed, lines = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "cold", 59, 1),
        ]))
        self.assertTrue(passed)
        self.assertTrue(any("cache: mode=cold" in line and "status=ok" in line for line in lines))

    def test_warm_report_with_zero_cache_hits_fails(self):
        for misses in (0, 60):
            with self.subTest(misses=misses):
                passed, lines = self._evaluate_rows(self._report_rows([
                    cache_adapter("WARP", "warm", 0, misses),
                ]))
                self.assertFalse(passed)
                cache_lines = [line for line in lines if "cache:" in line]
                self.assertTrue(any("status=FAILED" in line for line in cache_lines))
                self.assertTrue(any("warm_hits_floor" in line for line in cache_lines))

    def test_warm_report_with_hits_not_exceeding_misses_fails(self):
        passed, lines = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "warm", 2, 5),
        ]))
        self.assertFalse(passed)
        self.assertTrue(any("hits 2 must exceed misses 5" in line for line in lines))

    def test_cold_report_with_zero_misses_fails(self):
        passed, lines = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "cold", 60, 0),
        ]))
        self.assertFalse(passed)
        self.assertTrue(any("cold_misses_floor" in line for line in lines))

    def test_declared_cache_mode_disagreeing_with_counts_fails(self):
        # A report that says warm while its counts hold no reuse, and one that
        # says cold while its counts hold no translation at all.
        warm_disagrees = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "warm", 1, 9),
        ]))
        self.assertFalse(warm_disagrees[0])
        cold_disagrees = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "cold", 60, 0),
        ]))
        self.assertFalse(cold_disagrees[0])

    def test_missing_cache_block_is_tolerated(self):
        passed, lines = self._evaluate_rows(self._report_rows([
            adapter("WARP", 10.0, 10.0),
        ]))
        self.assertTrue(passed)
        self.assertTrue(any("cache: not reported (skipped)" in line for line in lines))

    def test_cache_mode_without_counts_is_tolerated(self):
        row = adapter("WARP", 10.0, 10.0)
        row["cache_mode"] = "warm"
        passed, lines = self._evaluate_rows(self._report_rows([row]))
        self.assertTrue(passed)
        self.assertTrue(any("cache: not reported (skipped)" in line for line in lines))

    def test_cache_counts_without_declared_mode_are_inferred(self):
        warm, _ = self._evaluate_rows(self._report_rows([cache_adapter("WARP", None, 60, 0)]))
        self.assertTrue(warm)
        cold, _ = self._evaluate_rows(self._report_rows([cache_adapter("WARP", None, 59, 1)]))
        self.assertTrue(cold)
        idle, lines = self._evaluate_rows(self._report_rows([cache_adapter("WARP", None, 0, 0)]))
        self.assertFalse(idle)
        self.assertTrue(any("mode=warm" in line and "FAILED" in line for line in lines))

    def test_missing_entries_is_tolerated_in_cache_line(self):
        passed, lines = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "warm", 60, 0, entries=None),
        ]))
        self.assertTrue(passed)
        self.assertTrue(any("entries=?" in line for line in lines))

    def test_malformed_cache_blocks_fail(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        cases = {
            "cache_not_object": lambda row: row.__setitem__("cache", [1, 2]),
            "missing_hits": lambda row: row["cache"].pop("hits"),
            "missing_misses": lambda row: row["cache"].pop("misses"),
            "negative_hits": lambda row: row["cache"].__setitem__("hits", -1),
            "string_misses": lambda row: row["cache"].__setitem__("misses", "1"),
            "bool_hits": lambda row: row["cache"].__setitem__("hits", True),
            "float_hits": lambda row: row["cache"].__setitem__("hits", 1.5),
            "negative_entries": lambda row: row["cache"].__setitem__("entries", -1),
            "string_entries": lambda row: row["cache"].__setitem__("entries", "1"),
            "unknown_mode": lambda row: row.__setitem__("cache_mode", "lukewarm"),
            "empty_mode": lambda row: row.__setitem__("cache_mode", ""),
            "number_mode": lambda row: row.__setitem__("cache_mode", 3),
        }
        for name, mutate in cases.items():
            with self.subTest(case=name):
                row = cache_adapter("WARP", "warm", 60, 0)
                mutate(row)
                rep = write_json(self.tmp, "report-%s.json" % name, report([row]))
                with self.assertRaises(stage4_perf_gate.GateError):
                    stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))

    def test_cli_fails_on_warm_report_with_zero_cache_hits(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = self._report_rows([cache_adapter("WARP", "warm", 0, 0)])
        result = self.run_cli(rep, base)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("FAIL", result.stdout)
        self.assertIn("warm_hits_floor", result.stdout)

    def test_cli_passes_on_warm_and_cold_cache_reports(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        for name, row in (("warm", cache_adapter("WARP", "warm", 60, 0)),
                          ("cold", cache_adapter("WARP", "cold", 59, 1))):
            with self.subTest(mode=name):
                rep = write_json(self.tmp, "report-%s.json" % name, report([row]))
                result = self.run_cli(rep, base)
                self.assertEqual(result.returncode, 0)
                self.assertIn("PASS", result.stdout)

    # --- Shader and PSO cache sub-objects (issue #841) ---

    def test_warm_report_with_shader_and_pso_cache_subobjects_passes(self):
        passed, lines = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "warm", 60, 0,
                          shader=cache_kind(240, 0, 4), pso=cache_kind(240, 0, 4)),
        ]))
        self.assertTrue(passed)
        self.assertTrue(any("cache.shader_cache:" in line and "status=ok" in line
                            for line in lines))
        self.assertTrue(any("cache.pso_cache:" in line and "status=ok" in line
                            for line in lines))

    def test_cold_report_with_zero_shader_misses_fails(self):
        passed, lines = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "cold", 59, 1,
                          shader=cache_kind(240, 0, 4), pso=cache_kind(236, 4, 4)),
        ]))
        self.assertFalse(passed)
        shader_lines = [line for line in lines if "cache.shader_cache:" in line]
        self.assertTrue(any("status=FAILED" in line and "cold_misses_floor" in line
                            for line in shader_lines))

    def test_declared_mode_and_subobject_count_mismatch_fails(self):
        both = {
            "shader": cache_kind(1, 9, 4),
            "pso": cache_kind(236, 4, 4),
        }
        passed, lines = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "warm", 60, 0, **both),
        ]))
        self.assertFalse(passed)
        self.assertTrue(any("cache.shader_cache:" in line and "hits 1 must exceed misses 9" in line
                            for line in lines))
        passed, lines = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "cold", 59, 1,
                          shader=cache_kind(240, 0, 4), pso=cache_kind(240, 0, 4)),
        ]))
        self.assertFalse(passed)
        self.assertTrue(any("cache.pso_cache:" in line and "cold_misses_floor" in line
                            for line in lines))

    def test_older_report_without_cache_subobjects_passes(self):
        passed, lines = self._evaluate_rows(self._report_rows([
            cache_adapter("WARP", "warm", 60, 0),
        ]))
        self.assertTrue(passed)
        self.assertFalse(any("cache.shader_cache:" in line for line in lines))
        self.assertFalse(any("cache.pso_cache:" in line for line in lines))

    def test_shipped_baseline_rejects_cold_report_with_zero_shader_misses(self):
        targets = stage4_perf_gate.load_baseline(stage4_perf_gate.baseline_path())
        rep = self._report_rows([
            cache_adapter("Microsoft Basic Render Driver", "cold", 59, 1,
                          shader=cache_kind(240, 0, 4), pso=cache_kind(236, 4, 4)),
        ])
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), targets)
        self.assertFalse(passed)
        self.assertTrue(any("cache.shader_cache:" in line and "FAILED" in line
                            for line in lines))

    def test_malformed_cache_subobjects_fail(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        valid = cache_kind(240, 0, 4)
        cases = {
            "subobject_not_object": lambda row: row["cache"].__setitem__(
                "shader_cache", [1, 2]),
            "missing_entries": lambda row: row["cache"]["shader_cache"].pop("entries"),
            "missing_hits": lambda row: row["cache"]["pso_cache"].pop("hits"),
            "negative_misses": lambda row: row["cache"]["shader_cache"].__setitem__(
                "misses", -1),
            "string_entries": lambda row: row["cache"]["pso_cache"].__setitem__(
                "entries", "4"),
            "bool_hits": lambda row: row["cache"]["shader_cache"].__setitem__("hits", True),
            "float_misses": lambda row: row["cache"]["pso_cache"].__setitem__("misses", 1.5),
        }
        for name, mutate in cases.items():
            with self.subTest(case=name):
                row = cache_adapter("WARP", "warm", 60, 0,
                                    shader=dict(valid), pso=dict(valid))
                mutate(row)
                rep = write_json(self.tmp, "report-%s.json" % name, report([row]))
                with self.assertRaises(stage4_perf_gate.GateError):
                    stage4_perf_gate.evaluate(read_json(rep),
                                              stage4_perf_gate.load_baseline(base))

    # --- Warm-cache coverage floor (issue #841) ---

    def test_warm_cache_coverage_meeting_the_hotset_floor_passes(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        targets = stage4_perf_gate.load_baseline(base)
        passed, lines = stage4_perf_gate.evaluate_warm_cache_coverage(
            coverage_document(),
            targets["warm_cache"]["hotset_floor_pct"],
        )
        self.assertTrue(passed)
        self.assertTrue(any("hotset=3/4 (75%)" in line and "status=ok" in line
                            for line in lines))

    def test_warm_cache_coverage_below_the_hotset_floor_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        targets = stage4_perf_gate.load_baseline(base)
        passed, lines = stage4_perf_gate.evaluate_warm_cache_coverage(
            coverage_document(covered=2, uncovered=2, hot_pct=50.0),
            targets["warm_cache"]["hotset_floor_pct"],
        )
        self.assertFalse(passed)
        self.assertTrue(any("below hotset_floor_pct 75" in line for line in lines))

    def test_warm_cache_coverage_missing_hotset_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        targets = stage4_perf_gate.load_baseline(base)
        document = coverage_document()
        del document["hotset_coverage"]
        passed, lines = stage4_perf_gate.evaluate_warm_cache_coverage(
            document, targets["warm_cache"]["hotset_floor_pct"])
        self.assertFalse(passed)
        self.assertTrue(any("hotset_coverage is missing" in line for line in lines))

    def test_warm_cache_coverage_zero_hits_and_bad_schema_fail(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        targets = stage4_perf_gate.load_baseline(base)
        passed, _ = stage4_perf_gate.evaluate_warm_cache_coverage(
            coverage_document(hits=0, misses=4),
            targets["warm_cache"]["hotset_floor_pct"])
        self.assertFalse(passed)
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.evaluate_warm_cache_coverage(
                {"schema": "other/1"}, targets["warm_cache"]["hotset_floor_pct"])

    def test_baseline_warm_cache_hotset_floor_defaults_and_shipped_value(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        targets = stage4_perf_gate.load_baseline(base)
        self.assertEqual(targets["warm_cache"], {"hotset_floor_pct": 75.0})
        shipped = stage4_perf_gate.load_baseline(stage4_perf_gate.baseline_path())
        self.assertEqual(shipped["warm_cache"], {"hotset_floor_pct": 75.0})

    def test_warm_cache_coverage_cli_passes_and_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        good = write_json(self.tmp, "coverage-good.json", coverage_document())
        result = self.run_cli(None, base, ["--coverage-json", good])
        self.assertEqual(result.returncode, 0)
        self.assertIn("PASS", result.stdout)
        failed_path = write_json(self.tmp, "coverage-bad.json",
                                 coverage_document(covered=2, uncovered=2, hot_pct=50.0))
        result = self.run_cli(None, base, ["--coverage-json", failed_path])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("FAIL", result.stdout)

    # --- Baseline cache floors (issue #656) ---

    def test_baseline_cache_block_keyed_by_host_class_loads_floors(self):
        base = write_json(self.tmp, "baseline.json",
                          cache_baseline(warm_hits_floor=3, cold_misses_floor=2))
        targets = stage4_perf_gate.load_baseline(base)
        self.assertEqual(targets["cache"], {"warm_hits_floor": 3, "cold_misses_floor": 2})

    def test_baseline_without_cache_block_uses_default_floors(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        targets = stage4_perf_gate.load_baseline(base)
        self.assertEqual(targets["cache"],
                         {"warm_hits_floor": 1, "cold_misses_floor": 1})

    def test_baseline_cache_floors_bite(self):
        base = write_json(self.tmp, "baseline.json",
                          cache_baseline(warm_hits_floor=3, cold_misses_floor=2))
        targets = stage4_perf_gate.load_baseline(base)
        below_warm = self._evaluate_rows(
            self._report_rows([cache_adapter("WARP", "warm", 1, 0)]), base)
        self.assertFalse(below_warm[0])
        self.assertTrue(any("below warm_hits_floor 3" in line for line in below_warm[1]))
        below_cold = self._evaluate_rows(
            self._report_rows([cache_adapter("WARP", "cold", 59, 1)]), base)
        self.assertFalse(below_cold[0])
        self.assertTrue(any("below cold_misses_floor 2" in line for line in below_cold[1]))
        at_floors = self._evaluate_rows(
            self._report_rows([cache_adapter("WARP", "warm", 3, 0)]), base)
        self.assertTrue(at_floors[0])
        self.assertIsNotNone(targets)

    def test_baseline_cache_block_missing_host_class_entry_fails(self):
        content = baseline()
        content["host_class"] = "windows-latest / Microsoft Basic Render Driver"
        content["cache"] = {"some other host": {"warm_hits_floor": 1, "cold_misses_floor": 1}}
        base = write_json(self.tmp, "baseline.json", content)
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base)

    def test_baseline_cache_block_without_host_class_fails(self):
        content = baseline()
        content["cache"] = {"any host": {"warm_hits_floor": 1, "cold_misses_floor": 1}}
        base = write_json(self.tmp, "baseline.json", content)
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base)

    def test_baseline_cache_block_malformed_fails(self):
        cases = {
            "not_object": [1, 2],
            "missing_warm_floor": {"windows-latest / Microsoft Basic Render Driver":
                                    {"cold_misses_floor": 1}},
            "missing_cold_floor": {"windows-latest / Microsoft Basic Render Driver":
                                    {"warm_hits_floor": 1}},
            "negative_floor": {"windows-latest / Microsoft Basic Render Driver":
                                {"warm_hits_floor": -1, "cold_misses_floor": 1}},
            "string_floor": {"windows-latest / Microsoft Basic Render Driver":
                              {"warm_hits_floor": "1", "cold_misses_floor": 1}},
            "bool_floor": {"windows-latest / Microsoft Basic Render Driver":
                            {"warm_hits_floor": True, "cold_misses_floor": 1}},
        }
        for name, cache in cases.items():
            with self.subTest(case=name):
                content = baseline()
                content["host_class"] = "windows-latest / Microsoft Basic Render Driver"
                content["cache"] = cache
                base = write_json(self.tmp, "baseline-%s.json" % name, content)
                with self.assertRaises(stage4_perf_gate.GateError):
                    stage4_perf_gate.load_baseline(base)

    def test_shipped_baseline_has_cache_floors_for_its_host_class(self):
        path = stage4_perf_gate.baseline_path()
        baseline_content = read_json(path)
        self.assertIn("host_classes", baseline_content)
        classes = baseline_content["host_classes"]
        self.assertEqual(len(classes), 1)
        row = classes[0]
        self.assertEqual(row["cache"], {"warm_hits_floor": 1, "cold_misses_floor": 1})
        self.assertIn("adapter_pattern", row)
        self.assertIn("cpu_count", row)
        self.assertIn("ram_class", row)
        targets = stage4_perf_gate.load_baseline(path)
        self.assertEqual(targets["host_classes"][0]["cache"],
                         {"warm_hits_floor": 1, "cold_misses_floor": 1})

    def test_shipped_baseline_rejects_warm_report_with_zero_hits(self):
        targets = stage4_perf_gate.load_baseline(stage4_perf_gate.baseline_path())
        rep = self._report_rows([cache_adapter("Microsoft Basic Render Driver", "warm", 0, 0)])
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), targets)
        self.assertFalse(passed)
        self.assertTrue(any("status=FAILED" in line for line in lines))

    def test_shipped_baseline_matches_the_ci_runner_adapter(self):
        targets = stage4_perf_gate.load_baseline(stage4_perf_gate.baseline_path())
        rep = self._report_rows([cache_adapter("Microsoft Basic Render Driver", "warm", 60, 0)])
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), targets)
        self.assertTrue(passed)
        self.assertTrue(any(
            "selected host class: windows-latest / Microsoft Basic Render Driver" in line
            for line in lines
        ))

    # --- 30 fps budget tier assertion (issue #656) ---

    def test_budget_tier_matching_and_every_metric_reported_passes(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", tier_report([
            cache_adapter("WARP", "warm", 60, 0),
        ]))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base), "30fps")
        self.assertTrue(passed)
        self.assertTrue(any("expected=30fps declared='30fps' status=ok" in line for line in lines))
        self.assertTrue(any("stage4 metrics:" in line and "status=ok" in line for line in lines))

    def test_budget_tier_check_is_optional(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        passed, _ = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)

    def test_budget_tier_missing_stage4_fails_with_gate_error(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", report([
            adapter("WARP", 10.0, 10.0),
        ]))
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.evaluate(
                read_json(rep), stage4_perf_gate.load_baseline(base), "30fps")

    def test_budget_tier_mismatch_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", tier_report([
            adapter("WARP", 10.0, 10.0),
        ], tier="60fps"))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base), "30fps")
        self.assertFalse(passed)
        self.assertTrue(any("status=MISMATCH" in line for line in lines))

    def test_budget_tier_missing_metric_row_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        metrics = [row for row in stage4_rows() if row["metric"] != "rendered_fps"]
        rep = write_json(self.tmp, "report.json", tier_report([
            adapter("WARP", 10.0, 10.0),
        ], metrics=metrics))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base), "30fps")
        self.assertFalse(passed)
        self.assertTrue(any("missing metrics: rendered_fps" in line for line in lines))

    def test_budget_tier_unmeasured_metric_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rows = stage4_rows({"peak_rss_bytes": {"measured": False}})
        del rows[6]["value"]
        rep = write_json(self.tmp, "report.json", tier_report([
            adapter("WARP", 10.0, 10.0),
        ], metrics=rows))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base), "30fps")
        self.assertFalse(passed)
        self.assertTrue(any("unmeasured metrics: peak_rss_bytes" in line for line in lines))

    def test_budget_tier_measured_metric_without_value_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rows = stage4_rows()
        del rows[0]["value"]
        rep = write_json(self.tmp, "report.json", tier_report([
            adapter("WARP", 10.0, 10.0),
        ], metrics=rows))
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.evaluate(
                read_json(rep), stage4_perf_gate.load_baseline(base), "30fps")

    def test_budget_tier_measured_per_title_false_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", tier_report([
            adapter("WARP", 10.0, 10.0),
        ], measured_per_title=False))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base), "30fps")
        self.assertFalse(passed)
        self.assertTrue(any("measured_per_title: False status=FAILED" in line for line in lines))

    def test_budget_tier_malformed_metrics_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        cases = {
            "metrics_not_array": "none",
            "row_not_object": [1],
            "metric_name_missing": [{"measured": True, "value": 1.0}],
            "metric_name_number": [{"metric": 5, "measured": True, "value": 1.0}],
            "measured_not_bool": [{"metric": "frame_time_mean_ms", "measured": "yes"}],
            "value_string": [{"metric": "frame_time_mean_ms", "measured": True,
                             "value": "fast"}],
        }
        for name, metrics in cases.items():
            with self.subTest(case=name):
                content = tier_report([adapter("WARP", 10.0, 10.0)])
                content["stage4"]["metrics"] = metrics
                rep = write_json(self.tmp, "report-%s.json" % name, content)
                with self.assertRaises(stage4_perf_gate.GateError):
                    stage4_perf_gate.evaluate(
                        read_json(rep), stage4_perf_gate.load_baseline(base), "30fps")

    def test_budget_tier_cli_asserts_matching_tier(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", tier_report([
            cache_adapter("WARP", "warm", 60, 0),
        ]))
        result = self.run_cli(rep, base, ["--expect-budget-tier", "30fps"])
        self.assertEqual(result.returncode, 0)
        self.assertIn("PASS", result.stdout)
        self.assertIn("expected=30fps", result.stdout)

    def test_budget_tier_cli_fails_for_mismatched_tier(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", tier_report([
            adapter("WARP", 10.0, 10.0),
        ], tier="60fps"))
        result = self.run_cli(rep, base, ["--expect-budget-tier", "30fps"])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("FAIL", result.stdout)
        self.assertIn("MISMATCH", result.stdout)

    # --- frame-log report rule (issue #951) ---

    def test_frame_log_report_passes_with_five_unmeasured_rows_not_applicable(self):
        base = write_json(self.tmp, "baseline.json", frame_log_baseline())
        rep = write_json(self.tmp, "report.json", frame_log_report([
            frame_log_adapter(mean_ms=12.0, p99_ms=15.0),
        ]))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base), "60fps")
        self.assertTrue(passed)
        self.assertTrue(any(
            "selected host class: frame log (frame-log report profile" in line
            for line in lines
        ))
        self.assertTrue(any(
            "rendered_fps:" in line and "status=ok" in line for line in lines
        ))
        self.assertTrue(any(
            "presented_fps:" in line and "status=ok" in line for line in lines
        ))
        self.assertTrue(any(
            "not_applicable=5" in line and "status=ok" in line for line in lines
        ))
        self.assertTrue(any(
            "not applicable (the frame log carries no copy traffic" in line
            and "bytes_copied_per_frame" in line
            and "ladder_scaled_rungs" in line
            for line in lines
        ))
        self.assertTrue(any(
            "measured_per_title: False status=NOT-APPLICABLE" in line
            for line in lines
        ))

    def test_frame_log_report_cli_passes_with_tier_assertion(self):
        base = write_json(self.tmp, "baseline.json", frame_log_baseline())
        rep = write_json(self.tmp, "report.json", frame_log_report([
            frame_log_adapter(mean_ms=12.0, p99_ms=15.0),
        ]))
        result = self.run_cli(rep, base, ["--expect-budget-tier", "60fps"])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS", result.stdout)
        self.assertIn("not applicable", result.stdout)

    def test_frame_log_frame_time_regression_fails(self):
        base = write_json(self.tmp, "baseline.json", frame_log_baseline())
        # ceiling = 16.667 * 1.25 = 20.83375; 24.0 regresses.
        rep = write_json(self.tmp, "report.json", frame_log_report([
            frame_log_adapter(mean_ms=24.0, p99_ms=15.0),
        ]))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base), "60fps")
        self.assertFalse(passed)
        self.assertTrue(any(
            "REGRESSED" in line and "frame_time_mean_ms" in line for line in lines
        ))

    def test_frame_log_rate_row_below_its_floor_fails(self):
        base = write_json(self.tmp, "baseline.json", frame_log_baseline())
        # floor = 60 * (1 - 0.25) = 45 fps; 30 fps regresses.
        for field in ("rendered_fps", "presented_fps"):
            with self.subTest(field=field):
                kwargs = {"mean_ms": 12.0, "p99_ms": 15.0, field: 30.0}
                rep = write_json(self.tmp, "report-%s.json" % field,
                                 frame_log_report([frame_log_adapter(**kwargs)]))
                passed, lines = stage4_perf_gate.evaluate(
                    read_json(rep), stage4_perf_gate.load_baseline(base), "60fps")
                self.assertFalse(passed)
                self.assertTrue(any(
                    "REGRESSED" in line and field in line for line in lines
                ))

    def test_frame_log_report_accepts_empty_cache_mode_and_zero_cache(self):
        base = write_json(self.tmp, "baseline.json", frame_log_baseline())
        row = frame_log_adapter(mean_ms=12.0, p99_ms=15.0)
        row["cache_mode"] = ""
        zero = {"hits": 0, "misses": 0, "entries": 0}
        row["cache"] = dict(zero, shader_cache=dict(zero), pso_cache=dict(zero))
        rep = write_json(self.tmp, "report.json", frame_log_report([row]))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base), "60fps")
        self.assertTrue(passed)
        self.assertTrue(any(
            "cache: not applicable to a frame-log report (skipped)" in line
            for line in lines
        ))
        self.assertFalse(any("status=FAILED" in line for line in lines))

    def test_harness_report_with_empty_cache_mode_is_still_refused(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        row = adapter("WARP", 10.0, 10.0)
        row["source"] = "workload"
        row["cache_mode"] = ""
        rep = write_json(self.tmp, "report.json", report([row]))
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.evaluate(
                read_json(rep), stage4_perf_gate.load_baseline(base))

    def test_frame_log_report_reads_flat_rate_keys_without_rendered_objects(self):
        base = write_json(self.tmp, "baseline.json", frame_log_baseline())
        row = frame_log_adapter(mean_ms=12.0, p99_ms=15.0,
                                rendered_fps=59.0, presented_fps=58.0)
        self.assertNotIn("rendered", row)
        self.assertNotIn("presented", row)
        rep = write_json(self.tmp, "report.json", frame_log_report([row]))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base), "60fps")
        self.assertTrue(passed)
        self.assertTrue(any(
            "rendered_fps: value=59" in line and "status=ok" in line for line in lines
        ))
        self.assertTrue(any(
            "presented_fps: value=58" in line and "status=ok" in line for line in lines
        ))

    def test_frame_log_report_tolerates_null_or_absent_transport_objects(self):
        base = write_json(self.tmp, "baseline.json", frame_log_baseline())
        null_keys = ("rendered", "presented", "memory", "rungs", "cache")
        omitted_keys = ("cache", "memory", "rungs", "rendered", "presented")
        variants = (("nulls", null_keys, False), ("omitted", omitted_keys, True))
        for name, keys, remove in variants:
            with self.subTest(variant=name):
                row = frame_log_adapter(mean_ms=12.0, p99_ms=15.0)
                for key in keys:
                    if remove:
                        row.pop(key, None)
                    else:
                        row[key] = None
                rep = write_json(self.tmp, "report-%s.json" % name,
                                 frame_log_report([row]))
                passed, lines = stage4_perf_gate.evaluate(
                    read_json(rep), stage4_perf_gate.load_baseline(base), "60fps")
                self.assertTrue(passed)

    def test_frame_log_report_without_a_rate_key_is_refused(self):
        base = write_json(self.tmp, "baseline.json", frame_log_baseline())
        for key in ("rendered_fps", "presented_fps"):
            with self.subTest(key=key):
                row = frame_log_adapter()
                del row[key]
                rep = write_json(self.tmp, "report-%s.json" % key,
                                 frame_log_report([row]))
                with self.assertRaises(stage4_perf_gate.GateError):
                    stage4_perf_gate.evaluate(
                        read_json(rep), stage4_perf_gate.load_baseline(base), "60fps")

    def test_frame_log_report_needs_the_source_marker(self):
        base = write_json(self.tmp, "baseline.json", frame_log_baseline())
        content = frame_log_report([frame_log_adapter(mean_ms=12.0, p99_ms=15.0)],
                                   arms=None)
        self.assertNotIn("arms", content)
        rep = write_json(self.tmp, "report.json", content)
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base), "60fps")
        self.assertFalse(passed)
        self.assertFalse(any("frame-log report profile" in line for line in lines))
        self.assertFalse(any("rendered_fps:" in line for line in lines))

    def test_harness_report_with_unmeasured_row_still_fails(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rows = stage4_rows({"peak_rss_bytes": {"measured": False}})
        for row in rows:
            if row["metric"] == "peak_rss_bytes":
                row.pop("value", None)
        harness = adapter("Microsoft Basic Render Driver", 10.0, 10.0)
        harness["source"] = "workload"
        content = tier_report([harness], tier="60fps", metrics=rows)
        content["arms"] = ["frame-loop"]
        rep = write_json(self.tmp, "report.json", content)
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base), "60fps")
        self.assertFalse(passed)
        self.assertTrue(any("unmeasured metrics: peak_rss_bytes" in line for line in lines))
        self.assertFalse(any("not applicable" in line for line in lines))

    def test_malformed_frame_log_frame_time_row_is_refused(self):
        base = write_json(self.tmp, "baseline.json", frame_log_baseline())
        cases = {
            "missing_p99": {"mean_ms": 10.0},
            "mean_string": {"mean_ms": "fast", "p99_ms": 12.0},
            "negative_mean": {"mean_ms": -1.0, "p99_ms": 12.0},
            "zero_p99": {"mean_ms": 10.0, "p99_ms": 0.0},
        }
        for name, frame_time in cases.items():
            with self.subTest(case=name):
                row = frame_log_adapter()
                row["frame_time"] = frame_time
                rep = write_json(self.tmp, "report-%s.json" % name,
                                 frame_log_report([row]))
                with self.assertRaises(stage4_perf_gate.GateError):
                    stage4_perf_gate.evaluate(
                        read_json(rep), stage4_perf_gate.load_baseline(base), "60fps")
        row = frame_log_adapter()
        row["frame_time"] = {"mean_ms": 10.0}
        rep = write_json(self.tmp, "report-cli.json", frame_log_report([row]))
        result = self.run_cli(rep, base, ["--expect-budget-tier", "60fps"])
        self.assertEqual(result.returncode, 1)
        self.assertIn("ERROR", result.stdout)

    def test_shipped_baseline_carries_the_frame_log_profile(self):
        targets = stage4_perf_gate.load_baseline(stage4_perf_gate.baseline_path())
        profile = targets["frame_log"]
        self.assertIsNotNone(profile)
        self.assertEqual(sorted(profile["metrics"]),
                         sorted(stage4_perf_gate.METRICS + stage4_perf_gate.RATE_METRICS))

    # --- Memory band ceilings and band-status gate input (issue #755) ---

    def test_memory_band_ceilings_matching_the_table_pass(self):
        base = write_json(self.tmp, "baseline.json", band_baseline())
        rep = write_json(self.tmp, "report.json", band_report())
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        self.assertTrue(any("stage4 memory band: band=6to10gib memory_band=6to10gib" in line
                            and "status=ok" in line for line in lines))

    def test_memory_band_row_target_mismatch_fails(self):
        base = write_json(self.tmp, "baseline.json", band_baseline())
        rows = band_rows("6to10gib")
        rows[6]["target"] = 4294967296.0 + 1.0  # peak_rss_bytes above the band ceiling
        rep = write_json(self.tmp, "report.json", band_report(rows=rows))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        self.assertTrue(any("status=FAILED" in line and "peak_rss_bytes target" in line
                            for line in lines))

    def test_memory_band_row_without_a_ceiling_fails(self):
        base = write_json(self.tmp, "baseline.json", band_baseline())
        rows = stage4_rows()  # measured rows with no target on any memory row
        rep = write_json(self.tmp, "report.json", band_report(rows=rows))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        self.assertTrue(any("bytes_copied_per_frame carries no ceiling" in line for line in lines))

    def test_memory_band_status_fail_with_targets_met_true_fails(self):
        base = write_json(self.tmp, "baseline.json", band_baseline())
        rep = write_json(self.tmp, "report.json", band_report(status="fail", targets_met=True))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        self.assertTrue(any("memory_budget.status is fail and targets_met is not false" in line
                            for line in lines))

    def test_memory_band_status_fail_with_targets_met_false_passes(self):
        base = write_json(self.tmp, "baseline.json", band_baseline())
        rep = write_json(self.tmp, "report.json", band_report(status="fail", targets_met=False))
        passed, _ = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)

    def test_memory_budget_limits_off_the_band_table_fail(self):
        base = write_json(self.tmp, "baseline.json", band_baseline())
        content = band_report()
        content["stage4"]["memory_budget"]["rss_limit_bytes"] = 123456
        rep = write_json(self.tmp, "report.json", content)
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        self.assertTrue(any("memory_budget.rss_limit_bytes 123456 is not the 6to10gib ceiling" in line
                            for line in lines))

    def test_tier_with_no_band_is_tolerated(self):
        base = write_json(self.tmp, "baseline.json", band_baseline())
        rep = write_json(self.tmp, "report.json", band_report(memory_band="", rows=stage4_rows()))
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        self.assertTrue(any("memory_band=none status=ok" in line for line in lines))

    def test_missing_memory_budget_block_is_tolerated(self):
        base = write_json(self.tmp, "baseline.json", band_baseline())
        content = band_report()
        del content["stage4"]["memory_budget"]
        del content["stage4"]["memory_band"]
        rep = write_json(self.tmp, "report.json", content)
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        self.assertTrue(any("no memory_budget block (skipped)" in line for line in lines))

    def test_unknown_memory_band_name_fails(self):
        base = write_json(self.tmp, "baseline.json", band_baseline())
        content = band_report()
        content["stage4"]["memory_band"] = "32gib-plus"
        rep = write_json(self.tmp, "report.json", content)
        passed, lines = stage4_perf_gate.evaluate(
            read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertFalse(passed)
        self.assertTrue(any("is not one of" in line for line in lines))

    def test_shipped_baseline_carries_the_memory_bands(self):
        path = stage4_perf_gate.baseline_path()
        targets = stage4_perf_gate.load_baseline(path)
        bands = targets["memory_bands"]
        self.assertEqual(sorted(bands), sorted(stage4_perf_gate.MEMORY_BAND_NAMES))
        self.assertEqual(bands["under-4gib"], {
            "rss_limit_bytes": 2 * 1024 ** 3,
            "commit_limit_bytes": 3 * 1024 ** 3,
            "gpu_limit_bytes": 1 * 1024 ** 3,
        })
        self.assertEqual(bands["16gib-plus"], {
            "rss_limit_bytes": 8 * 1024 ** 3,
            "commit_limit_bytes": 12 * 1024 ** 3,
            "gpu_limit_bytes": 12 * 1024 ** 3,
        })

    def test_malformed_memory_bands_are_refused(self):
        good = band_baseline()["memory_bands"]
        cases = {
            "not_an_object": "none",
            "missing_band": {name: good[name] for name in good if name != "6to10gib"},
            "unknown_band": dict(good, extra=good["under-4gib"]),
            "band_not_object": dict(good, **{"4to6gib": 12}),
            "missing_ceiling": {**good, "10to16gib": {"rss_limit_bytes": 1, "commit_limit_bytes": 1}},
            "zero_ceiling": {**good, "under-4gib": dict(good["under-4gib"], rss_limit_bytes=0)},
            "bool_ceiling": {**good, "under-4gib": dict(good["under-4gib"], gpu_limit_bytes=True)},
        }
        for name, bands in cases.items():
            with self.subTest(case=name):
                content = baseline()
                content["memory_bands"] = bands
                base = write_json(self.tmp, "baseline-%s.json" % name, content)
                with self.assertRaises(stage4_perf_gate.GateError):
                    stage4_perf_gate.load_baseline(base)

    # --- Host class selection and ceilings (issue #842) ---

    def _host_baseline(self, classes):
        return write_json(self.tmp, "baseline-host-classes.json",
                          host_classes_baseline(classes))

    def test_host_class_matching_adapter_passes(self):
        base = self._host_baseline([
            host_class_row("warp-class", "*Microsoft Basic Render Driver*", 30.0, 50.0, 50.0),
            host_class_row("radeon-class", "*Radeon*", 5.0, 8.0, 10.0),
        ])
        rep = self._report_rows([adapter("Microsoft Basic Render Driver", 20.0, 30.0)])
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        self.assertTrue(any(
            "selected host class: warp-class" in line for line in lines
        ))

    def test_host_class_second_row_ceiling_selected_for_its_adapter(self):
        base = self._host_baseline([
            host_class_row("warp-class", "Microsoft Basic Render Driver*", 5.0, 5.0, 10.0),
            host_class_row("radeon-class", "Radeon RX*", 50.0, 60.0, 20.0),
        ])
        # A Radeon reading that would be a large regression under the warp
        # ceiling passes against the Radeon row's own ceiling.
        rep = self._report_rows([adapter("Radeon RX 6750 XT", 40.0, 55.0)])
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        self.assertTrue(any("selected host class: radeon-class" in line for line in lines))
        self.assertTrue(any("target=50" in line for line in lines))
        # And the same row fails once it exceeds the Radeon ceiling itself.
        rep_slow = self._report_rows([adapter("Radeon RX 6750 XT", 80.0, 55.0)])
        failed, fail_lines = stage4_perf_gate.evaluate(
            read_json(rep_slow), stage4_perf_gate.load_baseline(base))
        self.assertFalse(failed)
        self.assertTrue(any("REGRESSED" in line for line in fail_lines))

    def test_host_class_no_match_refused_with_known_classes(self):
        base = self._host_baseline([
            host_class_row("warp-class", "Microsoft Basic Render Driver*"),
            host_class_row("radeon-class", "Radeon RX*"),
        ])
        rep = self._report_rows([adapter("Some Other Adapter", 10.0, 10.0)])
        with self.assertRaises(stage4_perf_gate.HostClassError) as caught:
            stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertIn("warp-class", str(caught.exception))
        self.assertIn("radeon-class", str(caught.exception))
        result = self.run_cli(rep, base)
        self.assertEqual(result.returncode, stage4_perf_gate.EXIT_NO_HOST_CLASS)
        self.assertNotEqual(result.returncode, stage4_perf_gate.EXIT_FAIL)
        self.assertIn("NO-HOST-CLASS", result.stdout)
        self.assertIn("warp-class", result.stdout)
        self.assertIn("radeon-class", result.stdout)
        self.assertNotIn("REGRESSED", result.stdout)

    def test_host_class_legacy_single_object_baseline_still_accepted(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = self._report_rows([adapter("Some Arbitrary Adapter", 10.0, 10.0)])
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        self.assertTrue(any("legacy single-object baseline" in line for line in lines))

    def test_host_class_cache_floors_selected_by_same_class(self):
        base = self._host_baseline([
            host_class_row("strict-class", "Microsoft Basic Render Driver*",
                           cache={"warm_hits_floor": 9, "cold_misses_floor": 4}),
            host_class_row("relaxed-class", "Radeon RX*",
                           cache={"warm_hits_floor": 2, "cold_misses_floor": 1}),
        ])
        targets = stage4_perf_gate.load_baseline(base)
        # Three warm hits pass the selected Radeon floor of 2, though they
        # would fail the strict class floor of 9.
        rep = self._report_rows([cache_adapter("Radeon RX 6750 XT", "warm", 3, 0)])
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), targets)
        self.assertTrue(passed)
        self.assertTrue(any("selected host class: relaxed-class" in line for line in lines))
        self.assertTrue(any("cache floors: warm_hits_floor=2 cold_misses_floor=1" in line
                            for line in lines))
        # One warm hit fails the selected class's own floor of 2.
        rep_low = self._report_rows([cache_adapter("Radeon RX 6750 XT", "warm", 1, 0)])
        failed, fail_lines = stage4_perf_gate.evaluate(read_json(rep_low), targets)
        self.assertFalse(failed)
        self.assertTrue(any("below warm_hits_floor 2" in line for line in fail_lines))
        # The strict class still enforces its own floor on its own adapter.
        rep_strict = self._report_rows([
            cache_adapter("Microsoft Basic Render Driver", "warm", 3, 0)
        ])
        strict_failed, strict_lines = stage4_perf_gate.evaluate(read_json(rep_strict), targets)
        self.assertFalse(strict_failed)
        self.assertTrue(any("below warm_hits_floor 9" in line for line in strict_lines))

    def test_host_class_cpu_and_ram_class_break_pattern_tie(self):
        base = self._host_baseline([
            host_class_row("small-host", "WARP*", 5.0, 5.0, 10.0, cpu_count=2,
                           ram_class="8 GiB"),
            host_class_row("large-host", "WARP*", 50.0, 50.0, 10.0, cpu_count=8,
                           ram_class="32 GiB"),
        ])
        content = report([adapter("WARP", 30.0, 30.0)])
        content["host"] = "windows / 8 logical cpus / 32768 MiB ram"
        rep = write_json(self.tmp, "report-large.json", content)
        passed, lines = stage4_perf_gate.evaluate(read_json(rep), stage4_perf_gate.load_baseline(base))
        self.assertTrue(passed)
        self.assertTrue(any("selected host class: large-host" in line for line in lines))

    def test_host_class_cli_json_summary_names_selected_class(self):
        base = self._host_baseline([
            host_class_row("warp-class", "Microsoft Basic Render Driver*"),
            host_class_row("radeon-class", "Radeon RX*"),
        ])
        rep = self._report_rows([adapter("Radeon RX 6750 XT", 10.0, 10.0)])
        summary_path = os.path.join(self.tmp, "summary.json")
        result = self.run_cli(rep, base, ["--json-summary", summary_path])
        self.assertEqual(result.returncode, 0)
        summary = read_json(summary_path)
        self.assertEqual(list(summary.keys())[0], "schema")
        self.assertEqual(summary["schema"], stage4_perf_gate.SUMMARY_SCHEMA)
        self.assertEqual(summary["host_class"], "radeon-class")
        self.assertEqual(summary["adapter_pattern"], "Radeon RX*")
        self.assertEqual(summary["cpu_count"], 2)
        self.assertEqual(summary["ram_class"], "8 GiB")
        self.assertFalse(summary["legacy_baseline"])
        self.assertTrue(summary["passed"])
        self.assertEqual(summary["exit_code"], 0)
        self.assertTrue(any("selected host class: radeon-class" in line
                            for line in summary["lines"]))

    def test_host_class_no_match_json_summary_lists_known_classes(self):
        base = self._host_baseline([
            host_class_row("warp-class", "Microsoft Basic Render Driver*"),
            host_class_row("radeon-class", "Radeon RX*"),
        ])
        rep = self._report_rows([adapter("Other Adapter", 10.0, 10.0)])
        summary_path = os.path.join(self.tmp, "summary-no-match.json")
        result = self.run_cli(rep, base, ["--json-summary", summary_path])
        self.assertEqual(result.returncode, stage4_perf_gate.EXIT_NO_HOST_CLASS)
        summary = read_json(summary_path)
        self.assertIsNone(summary["host_class"])
        self.assertEqual(summary["exit_code"], stage4_perf_gate.EXIT_NO_HOST_CLASS)
        self.assertEqual(summary["known_classes"], ["warp-class", "radeon-class"])
        self.assertFalse(summary["passed"])

    def test_host_class_malformed_baselines_are_refused(self):
        good = host_class_row("warp-class", "Microsoft Basic Render Driver*")
        cases = {
            "empty_list": [],
            "not_list": {"warp-class": good},
            "missing_name": [{k: v for k, v in good.items() if k != "name"}],
            "missing_pattern": [{k: v for k, v in good.items() if k != "adapter_pattern"}],
            "missing_cpu": [{k: v for k, v in good.items() if k != "cpu_count"}],
            "zero_cpu": [dict(good, cpu_count=0)],
            "bool_cpu": [dict(good, cpu_count=True)],
            "missing_ram": [{k: v for k, v in good.items() if k != "ram_class"}],
            "empty_pattern": [dict(good, adapter_pattern="")],
            "missing_metrics": [{k: v for k, v in good.items() if k != "metrics"}],
            "bad_metric_target": [dict(good, metrics={
                "frame_time_mean_ms": {"target": 0, "tolerance_pct": 25.0},
                "frame_time_p99_ms": {"target": 33.333, "tolerance_pct": 25.0},
            })],
            "bad_cache_floor": [dict(good, cache={"warm_hits_floor": -1, "cold_misses_floor": 1})],
        }
        for name, classes in cases.items():
            with self.subTest(case=name):
                content = host_classes_baseline(classes if isinstance(classes, list) else [classes])
                if name == "not_list":
                    content["host_classes"] = classes
                base = write_json(self.tmp, "baseline-%s.json" % name, content)
                with self.assertRaises(stage4_perf_gate.GateError):
                    stage4_perf_gate.load_baseline(base)
        duplicate = host_classes_baseline([good, dict(good)])
        base = write_json(self.tmp, "baseline-duplicate.json", duplicate)
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_perf_gate.load_baseline(base)

    def test_report_only_logs_a_failing_verdict_and_exits_zero(self):
        """Issue #743: --report-only reports a regression and does not enforce it."""
        base = write_json(self.tmp, "baseline.json", baseline(16.667, 33.333, 25.0))
        rep = write_json(self.tmp, "report.json", report([
            adapter("Microsoft Basic Render Driver", 60.0, 90.0),
        ]))
        enforced = self.run_cli(rep, base)
        self.assertEqual(enforced.returncode, stage4_perf_gate.EXIT_FAIL)
        summary_path = os.path.join(self.tmp, "summary.json")
        result = self.run_cli(rep, base, ["--report-only", "--json-summary", summary_path])
        self.assertEqual(result.returncode, 0)
        self.assertIn("REPORT-ONLY", result.stdout)
        self.assertIn("not enforced", result.stdout)
        self.assertIn("REGRESSED", result.stdout)
        summary = read_json(summary_path)
        self.assertTrue(summary["report_only"])
        self.assertFalse(summary["passed"])
        self.assertEqual(summary["exit_code"], 0)

    def test_report_only_passing_verdict_still_exits_zero(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "report.json", report([
            adapter("Microsoft Basic Render Driver", 8.0, 12.0),
        ]))
        result = self.run_cli(rep, base, ["--report-only"])
        self.assertEqual(result.returncode, 0)
        self.assertIn("REPORT-ONLY", result.stdout)
        self.assertIn("passing verdict", result.stdout)
        self.assertNotIn("report_only", stage4_perf_gate.build_summary(
            read_json(rep), None, True, 0, []))

    def test_report_only_no_host_class_logs_and_exits_zero(self):
        """A hardware adapter matching no baseline class is expected until recorded."""
        base = write_json(self.tmp, "baseline.json", host_classes_baseline([
            host_class_row("warp-class", "Microsoft Basic Render Driver*"),
        ]))
        rep = write_json(self.tmp, "report.json", report([
            adapter("Radeon RX 6750 XT", 10.0, 10.0),
        ]))
        enforced = self.run_cli(rep, base)
        self.assertEqual(enforced.returncode, stage4_perf_gate.EXIT_NO_HOST_CLASS)
        summary_path = os.path.join(self.tmp, "summary-nc.json")
        result = self.run_cli(rep, base, ["--report-only", "--json-summary", summary_path])
        self.assertEqual(result.returncode, 0)
        self.assertIn("NO-HOST-CLASS", result.stdout)
        self.assertIn("REPORT-ONLY", result.stdout)
        summary = read_json(summary_path)
        self.assertTrue(summary["report_only"])
        self.assertEqual(summary["exit_code"], 0)
        self.assertEqual(summary["known_classes"], ["warp-class"])

    def test_report_only_still_fails_a_malformed_report(self):
        base = write_json(self.tmp, "baseline.json", baseline())
        rep = write_json(self.tmp, "broken.json", {"schema": "blackwall.bench.title/1"})
        result = self.run_cli(rep, base, ["--report-only"])
        self.assertEqual(result.returncode, stage4_perf_gate.EXIT_FAIL)
        self.assertIn("ERROR", result.stdout)


class TestReportDiffToleranceTable(unittest.TestCase):
    """Issue #1116: the baseline report_diff table shared with the diff tool."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="bw-stage4-diff-table-")

    def tearDown(self):
        import shutil

        shutil.rmtree(self.tmp, ignore_errors=True)

    def _baseline_with_diff(self, report_diff):
        content = baseline()
        content["report_diff"] = report_diff
        return write_json(self.tmp, "baseline-diff.json", content)

    def test_table_loads_tolerance_and_direction(self):
        path = self._baseline_with_diff({
            "metrics": {
                "frame_time_p95_ms": {"tolerance_pct": 5.0, "direction": "at_most"},
                "rendered_fps": {"tolerance_pct": 2.5, "direction": "at_least"},
            }
        })
        targets = stage4_perf_gate.load_baseline(path)
        self.assertEqual(targets["report_diff"], {
            "frame_time_p95_ms": {"tolerance_pct": 5.0, "direction": "at_most"},
            "rendered_fps": {"tolerance_pct": 2.5, "direction": "at_least"},
        })

    def test_baseline_without_report_diff_block_returns_empty_table(self):
        path = write_json(self.tmp, "baseline-no-diff.json", baseline())
        targets = stage4_perf_gate.load_baseline(path)
        self.assertEqual(targets["report_diff"], {})

    def test_bad_direction_and_negative_tolerance_are_refused(self):
        cases = {
            "bad_direction": {"metrics": {"frame_time_mean_ms": {
                "tolerance_pct": 5.0, "direction": "sideways"}}},
            "missing_direction": {"metrics": {"frame_time_mean_ms": {
                "tolerance_pct": 5.0}}},
            "negative_tolerance": {"metrics": {"frame_time_mean_ms": {
                "tolerance_pct": -1.0, "direction": "at_most"}}},
            "missing_metrics": {},
        }
        for name, block in cases.items():
            with self.subTest(case=name):
                path = self._baseline_with_diff(block)
                with self.assertRaises(stage4_perf_gate.GateError):
                    stage4_perf_gate.load_baseline(path)

    def test_shipped_baseline_carries_the_documented_tolerance_rows(self):
        targets = stage4_perf_gate.load_baseline(stage4_perf_gate.baseline_path())
        table = targets["report_diff"]
        for metric in ("frame_time_mean_ms", "frame_time_p95_ms", "frame_time_p99_ms",
                       "rendered_fps", "presented_fps", "gpu_time_mean_ms",
                       "gpu_time_p95_ms", "bytes_copied_per_frame", "peak_rss_bytes",
                       "peak_commit_bytes", "ladder_rungs", "ladder_scaled_rungs",
                       "cache_hits", "cache_misses", "shader_cache_hits",
                       "shader_cache_misses", "pso_cache_hits", "pso_cache_misses"):
            self.assertIn(metric, table)
        self.assertEqual(table["frame_time_p99_ms"]["direction"], "at_most")
        self.assertEqual(table["presented_fps"]["direction"], "at_least")
        self.assertNotIn("cache_entries", table)


if __name__ == "__main__":
    unittest.main()
