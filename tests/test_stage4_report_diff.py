#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/stage4_report_diff.py (Issue #1116).

Covers identical reports, a slower p95 fixture, a regressed memory row, an
improved row, within-noise rows, a metric with no tolerance entry, a zero
reference value, one-sided rows, title id and host class refusals, malformed
reports and byte-deterministic Markdown and JSON output. Standard library only;
no tracked file is mutated.
"""

import copy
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
import stage4_report_diff  # noqa: E402

FIXTURES_DIR = os.path.join(REPO_ROOT, "tests", "fixtures", "stage4-report-diff")
TOOL = os.path.join(TOOLS_DIR, "stage4_report_diff.py")
SHIPPED_BASELINE = stage4_perf_gate.baseline_path()


def read_fixture(name):
    with open(os.path.join(FIXTURES_DIR, name), "r", encoding="utf-8") as handle:
        return json.load(handle)


def write_json(directory, name, content):
    path = os.path.join(directory, name)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        json.dump(content, handle)
    return path


def write_baseline(directory, name, classes, report_diff=None):
    metrics = {
        "frame_time_mean_ms": {"target": 27.0, "tolerance_pct": 50.0},
        "frame_time_p99_ms": {"target": 45.0, "tolerance_pct": 75.0},
    }
    content = {
        "schema": "blackwall.bench.title/1",
        "title_id": "blackwall-synthetic",
        "host_classes": [],
    }
    for class_name, pattern in classes:
        content["host_classes"].append({
            "name": class_name,
            "adapter_pattern": pattern,
            "cpu_count": 2,
            "ram_class": "8 GiB",
            "metrics": metrics,
        })
    if report_diff is not None:
        content["report_diff"] = report_diff
    return write_json(directory, name, content)


def run_tool(args):
    return subprocess.run(
        [sys.executable, TOOL] + args,
        cwd=REPO_ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        universal_newlines=True,
    )


def shipped_targets():
    return stage4_perf_gate.load_baseline(SHIPPED_BASELINE)


def before_report():
    return copy.deepcopy(read_fixture("before.json"))


def rows_by_metric(document):
    return {(row["scope"], row["adapter"], row["metric"]): row for row in document["rows"]}


class TestStage4ReportDiff(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="bw-stage4-diff-")

    def tearDown(self):
        import shutil

        shutil.rmtree(self.tmp, ignore_errors=True)

    # --- Core comparisons (issue #1116 acceptance criteria) ---

    def test_identical_reports_have_zero_regressed_rows(self):
        before = before_report()
        document = stage4_report_diff.build_diff(before, copy.deepcopy(before),
                                                 shipped_targets())
        self.assertEqual(document["schema"], "blackwall.stage4-report-diff/1")
        self.assertEqual(document["counts"]["regressed"], 0)
        self.assertEqual(document["counts"]["improved"], 0)
        self.assertGreater(document["counts"]["within_noise"], 0)
        for row in document["rows"]:
            self.assertNotEqual(row["verdict"], "regressed")
        before_path = write_json(self.tmp, "before.json", before)
        result = run_tool(["--before", before_path, "--after", before_path])
        self.assertEqual(result.returncode, 0)
        self.assertIn("PASS", result.stdout)

    def test_additive_host_identity_members_are_ignored(self):
        # Issue #1158: the adapter version fields and root build identity
        # object do not change the compared rows or the diff output.
        before = before_report()
        after = copy.deepcopy(before)
        after["build_identity"] = {
            "commit": "ec46cd86",
            "dirty": False,
            "build_type": "Release",
            "compiler": "MSVC 19.44.35230",
            "date": "2026-12-24T00:00:00Z",
        }
        for adapter in after["adapters"]:
            adapter["driver_version"] = "32.0.31013.0"
            adapter["d3d12_core_version"] = "10.0.22621.1"
            adapter["agility_sdk_version"] = "620"
        plain = stage4_report_diff.build_diff(before, copy.deepcopy(before), shipped_targets())
        stamped = stage4_report_diff.build_diff(before, after, shipped_targets())
        self.assertEqual(plain["rows"], stamped["rows"])
        self.assertEqual(plain["counts"], stamped["counts"])
        self.assertEqual(plain["build_after"], stamped["build_after"])

    def test_slower_p95_fixture_names_the_row_values_and_delta(self):
        before = read_fixture("before.json")
        after = read_fixture("after-slower-p95.json")
        document = stage4_report_diff.build_diff(before, after, shipped_targets())
        rows = rows_by_metric(document)
        description = "Microsoft Basic Render Driver 10.0"
        row = rows[("adapter", description, "frame_time_p95_ms")]
        self.assertEqual(row["before"], 28)
        self.assertEqual(row["after"], 34)
        self.assertEqual(row["delta"], 6.0)
        self.assertAlmostEqual(row["delta_pct"], 21.4286, places=3)
        self.assertEqual(row["tolerance_pct"], 5.0)
        self.assertEqual(row["verdict"], "regressed")
        self.assertEqual(document["counts"]["regressed"], 1)
        self.assertEqual(
            [r["metric"] for r in document["rows"] if r["verdict"] == "regressed"],
            ["frame_time_p95_ms"],
        )
        before_path = write_json(self.tmp, "before.json", before)
        after_path = write_json(self.tmp, "after.json", after)
        result = run_tool(["--before", before_path, "--after", after_path])
        self.assertEqual(result.returncode, 1)
        self.assertIn("frame_time_p95_ms", result.stdout)
        self.assertIn("28", result.stdout)
        self.assertIn("34", result.stdout)
        self.assertIn("+6", result.stdout)
        self.assertIn("FAIL", result.stdout)

    def test_improved_cost_and_rate_rows(self):
        before = before_report()
        after = copy.deepcopy(before)
        after["adapters"][0]["frame_time"]["mean_ms"] = 15.0
        after["adapters"][0]["rendered_fps"] = 60.0
        document = stage4_report_diff.build_diff(before, after, shipped_targets())
        rows = rows_by_metric(document)
        description = before["adapters"][0]["description"]
        mean_row = rows[("adapter", description, "frame_time_mean_ms")]
        fps_row = rows[("adapter", description, "rendered_fps")]
        self.assertEqual(mean_row["verdict"], "improved")
        self.assertEqual(fps_row["verdict"], "improved")
        self.assertEqual(document["counts"]["regressed"], 0)
        self.assertEqual(document["counts"]["improved"], 2)

    def test_rate_regression_is_a_fall_beyond_tolerance(self):
        before = before_report()
        after = copy.deepcopy(before)
        after["adapters"][0]["presented_fps"] = 40.0
        document = stage4_report_diff.build_diff(before, after, shipped_targets())
        rows = rows_by_metric(document)
        description = before["adapters"][0]["description"]
        row = rows[("adapter", description, "presented_fps")]
        self.assertEqual(row["delta_pct"], -20.0)
        self.assertEqual(row["verdict"], "regressed")
        self.assertEqual(document["counts"]["regressed"], 1)

    def test_delta_inside_tolerance_is_within_noise(self):
        before = before_report()
        after = copy.deepcopy(before)
        after["adapters"][0]["frame_time"]["mean_ms"] = 20.5
        document = stage4_report_diff.build_diff(before, after, shipped_targets())
        rows = rows_by_metric(document)
        description = before["adapters"][0]["description"]
        row = rows[("adapter", description, "frame_time_mean_ms")]
        self.assertEqual(row["delta_pct"], 2.5)
        self.assertEqual(row["verdict"], "within_noise")

    def test_stage4_memory_rows_are_compared_from_the_stage4_block(self):
        before = before_report()
        after = copy.deepcopy(before)
        for metric_row in after["stage4"]["metrics"]:
            if metric_row["metric"] == "peak_rss_bytes":
                metric_row["value"] = 125829120
        document = stage4_report_diff.build_diff(before, after, shipped_targets())
        rows = rows_by_metric(document)
        row = rows[("report", None, "peak_rss_bytes")]
        self.assertEqual(row["before"], 104857600)
        self.assertEqual(row["after"], 125829120)
        self.assertEqual(row["verdict"], "regressed")
        self.assertEqual(document["counts"]["regressed"], 1)

    # --- Tolerance table rules ---

    def test_row_with_no_tolerance_entry_is_informational_never_regressed(self):
        before = before_report()
        after = copy.deepcopy(before)
        after["adapters"][0]["cache"]["entries"] = 10
        document = stage4_report_diff.build_diff(before, after, shipped_targets())
        rows = rows_by_metric(document)
        description = before["adapters"][0]["description"]
        row = rows[("adapter", description, "cache_entries")]
        self.assertEqual(row["verdict"], "informational")
        self.assertIsNone(row["tolerance_pct"])
        self.assertIsNone(row["delta_pct"])
        self.assertEqual(row["note"], "no tolerance entry")
        self.assertEqual(document["counts"]["regressed"], 0)

    def test_baseline_without_report_diff_block_marks_every_row_informational(self):
        baseline_path = write_baseline(
            self.tmp,
            "baseline-no-diff.json",
            [("runner", "Microsoft Basic Render Driver*")],
        )
        targets = stage4_perf_gate.load_baseline(baseline_path)
        before = before_report()
        after = copy.deepcopy(before)
        after["adapters"][0]["frame_time"]["p95_ms"] = 99.0
        document = stage4_report_diff.build_diff(before, after, targets)
        self.assertEqual(document["counts"]["regressed"], 0)
        self.assertEqual(document["counts"]["improved"], 0)
        self.assertEqual(document["counts"]["within_noise"], 0)
        self.assertGreater(document["counts"]["informational"], 0)

    def test_zero_reference_value_is_informational_not_regressed(self):
        before = before_report()
        after = copy.deepcopy(before)
        after["adapters"][0]["cache"]["misses"] = 5
        document = stage4_report_diff.build_diff(before, after, shipped_targets())
        rows = rows_by_metric(document)
        description = before["adapters"][0]["description"]
        row = rows[("adapter", description, "cache_misses")]
        self.assertEqual(row["before"], 0)
        self.assertEqual(row["after"], 5)
        self.assertEqual(row["verdict"], "informational")
        self.assertEqual(row["note"], "reference value is zero")
        self.assertEqual(document["counts"]["regressed"], 0)

    def test_one_sided_row_is_informational(self):
        before = before_report()
        after = copy.deepcopy(before)
        del after["adapters"][0]["frame_time"]["p95_ms"]
        document = stage4_report_diff.build_diff(before, after, shipped_targets())
        rows = rows_by_metric(document)
        description = before["adapters"][0]["description"]
        row = rows[("adapter", description, "frame_time_p95_ms")]
        self.assertEqual(row["before"], 28)
        self.assertIsNone(row["after"])
        self.assertEqual(row["verdict"], "informational")
        self.assertEqual(row["note"], "row is present in only one report")
        self.assertEqual(document["counts"]["regressed"], 0)

    def test_gate_report_diff_table_loads_shipped_entries(self):
        targets = shipped_targets()
        table = targets["report_diff"]
        self.assertIn("frame_time_p95_ms", table)
        self.assertEqual(table["frame_time_p95_ms"]["direction"], "at_most")
        self.assertEqual(table["rendered_fps"]["direction"], "at_least")
        self.assertNotIn("cache_entries", table)

    # --- Refusals ---

    def test_different_title_ids_are_refused_with_exit_one(self):
        before = before_report()
        after = read_fixture("after-other-title.json")
        targets = shipped_targets()
        with self.assertRaises(stage4_report_diff.DiffRefusal) as caught:
            stage4_report_diff.build_diff(before, after, targets)
        self.assertEqual(caught.exception.exit_code, 1)
        self.assertIn("title_id mismatch", str(caught.exception))
        before_path = write_json(self.tmp, "before.json", before)
        after_path = write_json(self.tmp, "after.json", after)
        result = run_tool(["--before", before_path, "--after", after_path])
        self.assertEqual(result.returncode, 1)
        self.assertIn("REFUSED", result.stdout)
        self.assertIn("title_id mismatch", result.stdout)

    def test_foreign_adapter_matches_no_class_and_exits_three(self):
        before = before_report()
        after = read_fixture("after-foreign-adapter.json")
        before_path = write_json(self.tmp, "before.json", before)
        after_path = write_json(self.tmp, "after.json", after)
        result = run_tool(["--before", before_path, "--after", after_path])
        self.assertEqual(result.returncode, 3)
        self.assertIn("NO-HOST-CLASS", result.stdout)

    def test_two_matching_classes_with_different_selection_exit_three(self):
        baseline_path = write_baseline(
            self.tmp,
            "baseline-two.json",
            [
                ("runner", "Microsoft Basic Render Driver*"),
                ("workstation", "NVIDIA GeForce*"),
            ],
            report_diff={
                "metrics": {
                    "frame_time_mean_ms": {"tolerance_pct": 5.0, "direction": "at_most"},
                }
            },
        )
        targets = stage4_perf_gate.load_baseline(baseline_path)
        before = before_report()
        after = copy.deepcopy(before)
        after["adapters"][0]["description"] = "NVIDIA GeForce RTX 4090"
        with self.assertRaises(stage4_report_diff.DiffRefusal) as caught:
            stage4_report_diff.build_diff(before, after, targets)
        self.assertEqual(caught.exception.exit_code, 3)
        self.assertIn("host class mismatch", str(caught.exception))

    def test_adapter_list_mismatch_is_refused_with_exit_one(self):
        before = before_report()
        after = copy.deepcopy(before)
        after["adapters"][0]["description"] = "Microsoft Basic Render Driver 11.0"
        with self.assertRaises(stage4_report_diff.DiffRefusal) as caught:
            stage4_report_diff.build_diff(before, after, shipped_targets())
        self.assertEqual(caught.exception.exit_code, 1)
        self.assertIn("adapter list mismatch", str(caught.exception))

    def test_malformed_report_is_refused_with_exit_one(self):
        before = before_report()
        after = copy.deepcopy(before)
        del after["adapters"][0]["frame_time"]["p99_ms"]
        with self.assertRaises(stage4_perf_gate.GateError):
            stage4_report_diff.build_diff(before, after, shipped_targets())
        before_path = write_json(self.tmp, "before.json", before)
        after_path = write_json(self.tmp, "after-bad.json", after)
        result = run_tool(["--before", before_path, "--after", after_path])
        self.assertEqual(result.returncode, 1)
        self.assertIn("ERROR", result.stdout)

    # --- Deterministic output ---

    def test_json_and_markdown_are_byte_deterministic_across_runs(self):
        before_path = os.path.join(FIXTURES_DIR, "before.json")
        after_path = os.path.join(FIXTURES_DIR, "after-slower-p95.json")
        outputs = []
        for run in ("one", "two"):
            json_path = os.path.join(self.tmp, "diff-%s.json" % run)
            markdown_path = os.path.join(self.tmp, "diff-%s.md" % run)
            result = run_tool([
                "--before", before_path,
                "--after", after_path,
                "--json", json_path,
                "--markdown", markdown_path,
            ])
            self.assertEqual(result.returncode, 1)
            with open(json_path, "rb") as handle:
                json_bytes = handle.read()
            with open(markdown_path, "rb") as handle:
                markdown_bytes = handle.read()
            outputs.append((json_bytes, markdown_bytes))
        self.assertEqual(outputs[0][0], outputs[1][0])
        self.assertEqual(outputs[0][1], outputs[1][1])
        document = json.loads(outputs[0][0].decode("utf-8"))
        self.assertEqual(document["schema"], "blackwall.stage4-report-diff/1")
        self.assertEqual(document["title_id"], "blackwall-synthetic")
        self.assertEqual(document["host_class"], "windows-latest / Microsoft Basic Render Driver")
        self.assertEqual(document["build_before"], "build-before")
        self.assertEqual(document["build_after"], "build-after")
        text = outputs[0][1].decode("utf-8")
        self.assertIn("| adapter | Microsoft Basic Render Driver 10.0 | frame_time_p95_ms | 28 | 34 | +6 | +21.43% | 5% | regressed |", text)
        for line in text.splitlines():
            self.assertNotIn(str(self.tmp), line)

    def test_json_contains_no_input_path(self):
        before_path = os.path.join(FIXTURES_DIR, "before.json")
        after_path = os.path.join(FIXTURES_DIR, "after-slower-p95.json")
        json_path = os.path.join(self.tmp, "diff.json")
        result = run_tool(["--before", before_path, "--after", after_path,
                           "--json", json_path])
        self.assertEqual(result.returncode, 1)
        with open(json_path, "r", encoding="utf-8") as handle:
            text = handle.read()
        self.assertNotIn(FIXTURES_DIR, text)
        self.assertNotIn(self.tmp, text)


if __name__ == "__main__":
    unittest.main()
