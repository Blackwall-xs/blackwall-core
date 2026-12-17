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


def baseline(target_mean=16.667, target_p99=33.333, tolerance=25.0):
    return {
        "schema": "blackwall.bench.title/1",
        "title_id": "blackwall-synthetic",
        "profile": "blackwall-synthetic",
        "source": "test baseline",
        "metrics": {
            "frame_time_mean_ms": {"target": target_mean, "tolerance_pct": tolerance},
            "frame_time_p99_ms": {"target": target_p99, "tolerance_pct": tolerance},
        },
    }


def report(adapters):
    return {
        "schema": "blackwall.bench.title/1",
        "title_id": "blackwall-synthetic",
        "adapters": adapters,
    }


def adapter(description, mean_ms, p99_ms):
    return {
        "description": description,
        "frame_time": {"mean_ms": mean_ms, "p99_ms": p99_ms},
    }


class TestStage4PerfGate(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def run_cli(self, report_path, baseline_path=None):
        args = [sys.executable, os.path.join(TOOLS_DIR, "stage4_perf_gate.py"),
                "--report", report_path]
        if baseline_path is not None:
            args += ["--baseline", baseline_path]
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

if __name__ == "__main__":
    unittest.main()
