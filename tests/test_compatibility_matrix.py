#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/compatibility_matrix.py (Issue #760).

Standard library only: unittest, tempfile and subprocess. No tracked file is
mutated. Covers the two-record matrix, failed criterion cells, the newest-date
update rule with conflict retention, the refused inputs (missing verdict,
missing required criterion, bad schema tag, inconsistent status, path-like
values), the growing criteria columns, the checked-in fixtures and the CLI.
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

import compatibility_matrix  # noqa: E402

CRITERIA = [
    "boot",
    "first_frame",
    "sustained_frame_rate",
    "no_fatal_fault",
    "input_present",
    "audio_present",
    "memory_headroom",
    "evidence_completeness",
]
FIXTURE_DIR = os.path.join(REPO_ROOT, "tests", "fixtures", "compatibility-matrix")
EXPECTED_MARKDOWN = os.path.join(
    REPO_ROOT, "tests", "fixtures", "compatibility-matrix-expected.md"
)


def evidence(**overrides):
    doc = {
        "schema": "blackwall.playability.evidence/1",
        "title_id": "synthetic-title",
        "tier": "60fps",
        "host_class": "windows-warp",
        "adapter": "warp-basic-render-driver",
        "date": "2026-12-18",
        "boot_report": {
            "schema": "blackwall.boot-report/1",
            "runner_version": "0.1.0",
            "exit_class": "clean",
            "frames_presented": 3600,
            "device_lost": False,
            "fault": None,
        },
        "sustained": {"presented_fps": 60.2, "seconds": 60.0},
        "input": {"present": True},
        "audio": {"present": True},
        "memory": {
            "measured": True,
            "peak_commit_bytes": 3435973836,
            "budget_bytes": 8589934592,
            "band": "under-4gib",
        },
    }
    doc.update(overrides)
    return doc


def verdict(failing=(), extra=None, **overrides):
    rows = []
    for name in CRITERIA:
        passed = name not in failing
        rows.append(
            {
                "name": name,
                "passed": passed,
                "detail": "fixture",
                "missing_fields": [],
            }
        )
    for name, passed in (extra or {}).items():
        rows.append(
            {"name": name, "passed": passed, "detail": "fixture", "missing_fields": []}
        )
    any_failed = any(not row["passed"] for row in rows)
    doc = {
        "schema": "blackwall.playability.verdict/1",
        "passed": not any_failed,
        "status": "fail" if any_failed else "pass",
        "title_id": "synthetic-title",
        "tier": "60fps",
        "tier_floor_fps": 60.0,
        "criteria": rows,
        "missing_fields": [],
        "summary": "fixture",
    }
    doc.update(overrides)
    return doc


def write_json(directory, name, content):
    path = os.path.join(directory, name)
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(content, handle)
    return path


def write_pair(directory, stem, evidence_doc, verdict_doc):
    write_json(directory, stem + ".evidence.json", evidence_doc)
    if verdict_doc is not None:
        write_json(directory, stem + ".verdict.json", verdict_doc)


def cells(doc):
    return [cell for _, cell in compatibility_matrix._iter_cells(doc["matrix"])]


class TestCompatibilityMatrix(unittest.TestCase):
    def test_two_valid_records_produce_two_row_matrix(self):
        with tempfile.TemporaryDirectory() as directory:
            write_pair(directory, "run-one", evidence(), verdict())
            write_pair(
                directory,
                "run-two",
                evidence(title_id="synthetic-other"),
                verdict(title_id="synthetic-other"),
            )
            doc = compatibility_matrix.build_matrix(directory)
            self.assertEqual(doc["schema"], "blackwall.compatibility-matrix/1")
            self.assertNotEqual(doc["schema"], "blackwall.matrix/1")
            self.assertEqual(sorted(doc["matrix"]), ["synthetic-other", "synthetic-title"])
            self.assertEqual(len(cells(doc)), 2)
            self.assertEqual(doc["conflicts"], [])
            markdown = compatibility_matrix.render_markdown(doc)
            data_rows = [
                line for line in markdown.splitlines() if line.startswith("| synthetic-")
            ]
            self.assertEqual(len(data_rows), 2)

    def test_two_records_under_two_hosts_render_both_cells(self):
        with tempfile.TemporaryDirectory() as directory:
            write_pair(directory, "warp", evidence(), verdict())
            write_pair(
                directory,
                "radeon",
                evidence(host_class="windows-radeon"),
                verdict(),
            )
            doc = compatibility_matrix.build_matrix(directory)
            hosts = doc["matrix"]["synthetic-title"]
            self.assertEqual(sorted(hosts), ["windows-radeon", "windows-warp"])
            self.assertEqual(len(cells(doc)), 2)

    def test_failed_criterion_marks_cell_failed(self):
        with tempfile.TemporaryDirectory() as directory:
            write_pair(
                directory, "run", evidence(), verdict(failing=["audio_present"])
            )
            doc = compatibility_matrix.build_matrix(directory)
            cell = cells(doc)[0]
            self.assertEqual(cell["criteria"]["audio_present"], "fail")
            self.assertEqual(cell["criteria"]["boot"], "pass")
            self.assertEqual(cell["verdict"], "fail")
            self.assertIn("| fail |", compatibility_matrix.render_markdown(doc))

    def test_newer_record_replaces_older_cell_and_keeps_conflict(self):
        for names in (("aaa-old", "zzz-new"), ("zzz-new", "aaa-old")):
            with tempfile.TemporaryDirectory() as directory:
                old_stem = "aaa-old"
                new_stem = "zzz-new"
                write_pair(
                    directory,
                    old_stem,
                    evidence(date="2026-12-17"),
                    verdict(failing=["input_present"]),
                )
                write_pair(
                    directory,
                    new_stem,
                    evidence(date="2026-12-18"),
                    verdict(),
                )
                doc = compatibility_matrix.build_matrix(directory)
                cell = cells(doc)[0]
                self.assertEqual(cell["evidence"], new_stem)
                self.assertEqual(cell["verdict"], "pass")
                self.assertEqual(cell["date"], "2026-12-18")
                self.assertEqual(len(doc["conflicts"]), 1)
                conflict = doc["conflicts"][0]
                self.assertEqual(conflict["kept"], new_stem)
                self.assertEqual(conflict["replaced"], old_stem)
                self.assertEqual(conflict["reason"], "superseded by newer date")
                self.assertEqual(conflict["row"]["evidence"], old_stem)
                self.assertEqual(conflict["row"]["verdict"], "fail")
                self.assertEqual(conflict["row"]["criteria"]["input_present"], "fail")
                self.assertEqual(conflict["row"]["date"], "2026-12-17")

    def test_same_date_tie_keeps_greater_stem_and_records_conflict(self):
        with tempfile.TemporaryDirectory() as directory:
            write_pair(directory, "run-a", evidence(), verdict())
            write_pair(directory, "run-b", evidence(), verdict())
            doc = compatibility_matrix.build_matrix(directory)
            self.assertEqual(cells(doc)[0]["evidence"], "run-b")
            self.assertEqual(len(doc["conflicts"]), 1)
            self.assertEqual(doc["conflicts"][0]["kept"], "run-b")
            self.assertEqual(doc["conflicts"][0]["replaced"], "run-a")
            self.assertIn("greater evidence stem", doc["conflicts"][0]["reason"])

    def test_three_records_keep_every_loser_against_the_winner(self):
        with tempfile.TemporaryDirectory() as directory:
            write_pair(directory, "run-a", evidence(date="2026-12-16"), verdict())
            write_pair(directory, "run-b", evidence(date="2026-12-18"), verdict())
            write_pair(directory, "run-c", evidence(date="2026-12-17"), verdict())
            doc = compatibility_matrix.build_matrix(directory)
            self.assertEqual(cells(doc)[0]["evidence"], "run-b")
            self.assertEqual(
                sorted(item["replaced"] for item in doc["conflicts"]),
                ["run-a", "run-c"],
            )
            for item in doc["conflicts"]:
                self.assertEqual(item["kept"], "run-b")

    def test_missing_required_verdict_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            write_pair(directory, "run-a", evidence(), None)
            with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                compatibility_matrix.build_matrix(directory)
            self.assertIn("missing required verdict", str(caught.exception))
            self.assertIn("run-a", str(caught.exception))

    def test_verdict_without_evidence_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            write_json(directory, "run-a.verdict.json", verdict())
            with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                compatibility_matrix.build_matrix(directory)
            self.assertIn("no evidence record", str(caught.exception))

    def test_missing_required_criterion_refused(self):
        for missing in CRITERIA:
            with tempfile.TemporaryDirectory() as directory:
                bad = verdict()
                bad["criteria"] = [
                    row for row in bad["criteria"] if row["name"] != missing
                ]
                write_pair(directory, "run-a", evidence(), bad)
                with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                    compatibility_matrix.build_matrix(directory)
                self.assertIn(missing, str(caught.exception))

    def test_schema_tags_are_validated(self):
        with tempfile.TemporaryDirectory() as directory:
            write_json(
                directory,
                "run-a.evidence.json",
                evidence(schema="blackwall.matrix/1"),
            )
            write_json(directory, "run-a.verdict.json", verdict())
            with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                compatibility_matrix.build_matrix(directory)
            self.assertIn("subsystem isolation matrix", str(caught.exception))
        with tempfile.TemporaryDirectory() as directory:
            write_pair(directory, "run-a", evidence(), verdict(schema="blackwall.matrix/1"))
            with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                compatibility_matrix.build_matrix(directory)
            self.assertIn("blackwall.matrix/1", str(caught.exception))
        with tempfile.TemporaryDirectory() as directory:
            write_json(directory, "run-a.evidence.json", evidence(schema="blackwall.other/1"))
            with self.assertRaises(compatibility_matrix.MatrixError):
                compatibility_matrix.build_matrix(directory)

    def test_validate_matrix_refuses_other_tags(self):
        doc = compatibility_matrix.merge_records([])
        compatibility_matrix.validate_matrix(doc)
        for tag in ("blackwall.matrix/1", "blackwall.compatibility-matrix/2", None):
            bad = dict(doc, schema=tag)
            with self.assertRaises(compatibility_matrix.MatrixError):
                compatibility_matrix.validate_matrix(bad)

    def test_refused_verdict_status_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            bad = verdict(
                status="refused", passed=False, error="unknown tier id", criteria=[]
            )
            write_pair(directory, "run-a", evidence(), bad)
            with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                compatibility_matrix.build_matrix(directory)
            self.assertIn("refused", str(caught.exception))

    def test_inconsistent_verdict_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            bad = verdict()
            bad["criteria"][0]["passed"] = False
            write_pair(directory, "run-a", evidence(), bad)
            with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                compatibility_matrix.build_matrix(directory)
            self.assertIn("disagrees", str(caught.exception))
        with tempfile.TemporaryDirectory() as directory:
            bad = verdict()
            bad["passed"] = False
            write_pair(directory, "run-a", evidence(), bad)
            with self.assertRaises(compatibility_matrix.MatrixError):
                compatibility_matrix.build_matrix(directory)

    def test_title_tier_and_tier_vocabulary_checked(self):
        with tempfile.TemporaryDirectory() as directory:
            write_pair(directory, "run-a", evidence(), verdict(title_id="synthetic-other"))
            with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                compatibility_matrix.build_matrix(directory)
            self.assertIn("title_id", str(caught.exception))
        with tempfile.TemporaryDirectory() as directory:
            write_pair(directory, "run-a", evidence(), verdict(tier="30fps"))
            with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                compatibility_matrix.build_matrix(directory)
            self.assertIn("tier", str(caught.exception))
        with tempfile.TemporaryDirectory() as directory:
            write_pair(
                directory,
                "run-a",
                evidence(tier="120fps"),
                verdict(tier="120fps"),
            )
            with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                compatibility_matrix.build_matrix(directory)
            self.assertIn("unknown tier", str(caught.exception))

    def test_missing_key_members_and_bad_dates_refused(self):
        cases = [
            ("host_class", evidence(host_class="")),
            ("adapter", evidence(adapter=None)),
            ("date", evidence(date="18-12-2026")),
            ("date", evidence(date="2026-02-30")),
            ("title_id", evidence(title_id="   ")),
        ]
        for field, bad in cases:
            with tempfile.TemporaryDirectory() as directory:
                write_pair(directory, "run-a", bad, verdict())
                with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                    compatibility_matrix.build_matrix(directory)
                self.assertIn(field, str(caught.exception))

    def test_path_like_values_refused(self):
        for field, bad in (
            ("title_id", evidence(title_id="C:\\titles\\one")),
            ("host_class", evidence(host_class="windows/home/user")),
            ("adapter", evidence(adapter="D:gpu")),
            ("adapter", evidence(adapter="gpu|one")),
        ):
            with tempfile.TemporaryDirectory() as directory:
                write_pair(directory, "run-a", bad, verdict())
                with self.assertRaises(compatibility_matrix.MatrixError) as caught:
                    compatibility_matrix.build_matrix(directory)
                self.assertIn(field, str(caught.exception))

    def test_band_and_runner_version_defaults(self):
        with tempfile.TemporaryDirectory() as directory:
            record = evidence()
            del record["memory"]["band"]
            record["boot_report"].pop("runner_version")
            write_pair(directory, "run-a", record, verdict())
            doc = compatibility_matrix.build_matrix(directory)
            cell = cells(doc)[0]
            self.assertEqual(cell["runner_version"], "unknown")
            self.assertIn("unknown", doc["matrix"]["synthetic-title"]["windows-warp"]
                          ["warp-basic-render-driver"]["60fps"])

    def test_extra_criteria_add_columns_after_the_eight(self):
        with tempfile.TemporaryDirectory() as directory:
            write_pair(
                directory,
                "run-new",
                evidence(),
                verdict(extra={"z_criterion": True, "a_criterion": False}),
            )
            write_pair(directory, "run-old", evidence(date="2026-12-17", title_id="synthetic-old"), verdict(title_id="synthetic-old"))
            doc = compatibility_matrix.build_matrix(directory)
            self.assertEqual(
                doc["criteria"], CRITERIA + ["a_criterion", "z_criterion"]
            )
            markdown = compatibility_matrix.render_markdown(doc)
            self.assertIn("evidence_completeness | a_criterion | z_criterion | verdict", markdown)
            old_row = [
                line for line in markdown.splitlines() if line.startswith("| synthetic-old")
            ][0]
            self.assertIn("| n/a | n/a |", old_row)
            new_row = [
                line for line in markdown.splitlines() if line.startswith("| synthetic-title")
            ][0]
            self.assertIn("fail", new_row)

    def test_fixture_folder_renders_expected_markdown(self):
        doc = compatibility_matrix.build_matrix(FIXTURE_DIR)
        rendered = compatibility_matrix.render_markdown(doc)
        with open(EXPECTED_MARKDOWN, "r", encoding="utf-8") as handle:
            expected = handle.read()
        self.assertEqual(rendered, expected)
        self.assertEqual(compatibility_matrix.render_markdown(doc), rendered)
        self.assertEqual(len(cells(doc)), 2)
        self.assertEqual(len(doc["conflicts"]), 1)

    def test_cli_writes_json_and_markdown(self):
        with tempfile.TemporaryDirectory() as directory:
            json_path = os.path.join(directory, "matrix.json")
            markdown_path = os.path.join(directory, "matrix.md")
            result = subprocess.run(
                [
                    sys.executable,
                    os.path.join(TOOLS_DIR, "compatibility_matrix.py"),
                    FIXTURE_DIR,
                    "--json",
                    json_path,
                    "--markdown",
                    markdown_path,
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, "")
            with open(json_path, "r", encoding="utf-8") as handle:
                doc = json.load(handle)
            compatibility_matrix.validate_matrix(doc)
            with open(markdown_path, "r", encoding="utf-8") as handle:
                written = handle.read()
            with open(EXPECTED_MARKDOWN, "r", encoding="utf-8") as handle:
                self.assertEqual(written, handle.read())

    def test_cli_stdout_and_refusal_exit_codes(self):
        result = subprocess.run(
            [
                sys.executable,
                os.path.join(TOOLS_DIR, "compatibility_matrix.py"),
                FIXTURE_DIR,
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        with open(EXPECTED_MARKDOWN, "r", encoding="utf-8") as handle:
            self.assertEqual(result.stdout, handle.read())
        with tempfile.TemporaryDirectory() as directory:
            write_pair(directory, "run-a", evidence(), None)
            refused = subprocess.run(
                [
                    sys.executable,
                    os.path.join(TOOLS_DIR, "compatibility_matrix.py"),
                    directory,
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(refused.returncode, 1)
            self.assertIn("missing required verdict", refused.stderr)
        usage = subprocess.run(
            [sys.executable, os.path.join(TOOLS_DIR, "compatibility_matrix.py")],
            capture_output=True,
            text=True,
        )
        self.assertEqual(usage.returncode, 2)


if __name__ == "__main__":
    unittest.main()
