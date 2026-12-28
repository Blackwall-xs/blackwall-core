#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/check_gates.py, tools/generate_status.py and tools/preflight_doctor.py (Issue #463).

Standard library only: unittest + tempfile. No tracked files are mutated.
"""

import fnmatch
import json
import os
import pathlib
import platform
import posixpath
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
import yaml

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(REPO_ROOT, "tools")
sys.path.insert(0, TOOLS_DIR)

import check_ctest_skips  # noqa: E402
import check_gates  # noqa: E402
import classify_docs_only  # noqa: E402
import generate_status  # noqa: E402
import preflight_doctor  # noqa: E402
import select_ctest_targets  # noqa: E402
import stage4_ci_report_diff  # noqa: E402


def make_file(directory, name, content):
    path = os.path.join(directory, name)
    parent = os.path.dirname(path)
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(content)
    return path


class TestGateG1(unittest.TestCase):
    def test_personal_path_detected(self):
        # Built from parts so this test file carries no flagged path itself.
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(
                directory,
                "notes.txt",
                "build at C:" + "\\Users\\joe\\repo\\src\\main.cpp\n",
            )
            failures = check_gates.gate_g1_hits([path])
            self.assertEqual(len(failures), 1)
            self.assertIn("G1: personal path", failures[0])

    def test_clean_file_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(directory, "readme.txt", "hello world\n")
            self.assertEqual(check_gates.gate_g1_hits([path]), [])

    def test_escaped_backslash_home_path_on_allowed_drive_detected(self):
        # A C++ string literal escapes each backslash, so the raw text carries
        # two. Built from parts so this test file carries no flagged path.
        doubles = "\\" * 2
        with tempfile.TemporaryDirectory() as directory:
            for drive in check_gates.ALLOWED_DRIVES:
                name = "notes_%s.cpp" % drive
                path = make_file(
                    directory,
                    name,
                    'auto home = "'
                    + drive
                    + ":"
                    + doubles
                    + "Users"
                    + doubles
                    + "joe"
                    + doubles
                    + 'repo";\n',
                )
                failures = check_gates.gate_g1_hits([path])
                self.assertEqual(len(failures), 1, name)
                self.assertIn("G1: personal path", failures[0])

    def test_escaped_backslash_home_path_on_disallowed_drive_detected(self):
        doubles = "\\" * 2
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(
                directory,
                "notes.cpp",
                'auto home = "D:'
                + doubles
                + "Users"
                + doubles
                + "joe"
                + doubles
                + 'repo";\n',
            )
            failures = check_gates.gate_g1_hits([path])
            self.assertEqual(len(failures), 1)
            self.assertIn("G1: personal path", failures[0])

    def test_home_path_single_backslash_and_forward_slash_detected(self):
        # Built from parts so this test file carries no flagged path itself.
        with tempfile.TemporaryDirectory() as directory:
            single = make_file(
                directory,
                "single.txt",
                "home at G:" + "\\Users\\joe\\repo\\main.cpp\n",
            )
            forward = make_file(
                directory,
                "forward.txt",
                "home at C:" + "/Users" + "/joe/repo/main.cpp\n",
            )
            for path in (single, forward):
                failures = check_gates.gate_g1_hits([path])
                self.assertEqual(len(failures), 1, path)
                self.assertIn("G1: personal path", failures[0])

    def test_ordinary_text_without_path_not_flagged(self):
        # Standalone words, a drive letter without a separator, a URL scheme
        # and a clock time must not trip the home-path rule.
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(
                directory,
                "notes.txt",
                "note: 3 users listed on the C: drive at 12:30, see "
                "https://example.com/x\n",
            )
            self.assertEqual(check_gates.gate_g1_hits([path]), [])

    def test_drive_absolute_personal_path_detected(self):
        # Assembled from parts so this test file carries no drive-absolute path
        # of its own for G1 to find.
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(
                directory,
                "notes.txt",
                "toolchain at D:" + "\\Tools\\cmake.exe\n",
            )
            failures = check_gates.gate_g1_hits([path])
            self.assertEqual(len(failures), 1)
            self.assertIn("G1: personal path", failures[0])

    def test_virtual_drive_fixture_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(directory, "fixture.txt", "mount at G:\\data\\block.rpf\n")
            self.assertEqual(check_gates.gate_g1_hits([path]), [])

    def test_current_tree_passes(self):
        previous = os.getcwd()
        os.chdir(REPO_ROOT)
        try:
            files = check_gates.tracked_files()
            failures = check_gates.gate_g1_hits(files)
        finally:
            os.chdir(previous)
        self.assertGreater(len(files), 0)
        self.assertEqual(failures, [])

    def test_forbidden_extension_detected(self):
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(directory, "blob.exe", "MZ\n")
            failures = check_gates.gate_g1_hits([path])
            self.assertEqual(len(failures), 1)
            self.assertIn("forbidden binary/game-asset file", failures[0])


class TestGateG2(unittest.TestCase):
    def test_broken_link_detected(self):
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(directory, "doc.md", "see [missing](missing.md)\n")
            failures, count = check_gates.gate_g2_hits([path])
            self.assertEqual(len(failures), 1)
            self.assertIn("G2: broken link", failures[0])
            self.assertEqual(count, 1)

    def test_valid_link_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            make_file(directory, "target.md", "# target\n")
            path = make_file(directory, "doc.md", "see [target](target.md)\n")
            failures, count = check_gates.gate_g2_hits([path])
            self.assertEqual(failures, [])
            self.assertEqual(count, 1)


class TestGateG3(unittest.TestCase):
    def _run_g3(self, directory, name, content):
        """Run gate_g3_hits on a temp file placed under a `tools/` prefix.

        gate_g3_hits only considers paths starting with "tools/" and resolves
        them relative to the current working directory, so we run inside a temp
        cwd with a `tools/` subdirectory.
        """
        tools_dir = os.path.join(directory, "tools")
        os.makedirs(tools_dir, exist_ok=True)
        path = make_file(tools_dir, name, content)
        previous = os.getcwd()
        os.chdir(directory)
        try:
            return check_gates.gate_g3_hits(["tools/" + name])
        finally:
            os.chdir(previous)

    def test_clean_script_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            failures, count = self._run_g3(directory, "good.py", "x = 1\n")
            self.assertEqual(failures, [])
            self.assertEqual(count, 1)

    def test_syntax_error_detected(self):
        with tempfile.TemporaryDirectory() as directory:
            failures, count = self._run_g3(directory, "bad.py", "def foo(:\n")
            self.assertEqual(len(failures), 1)
            self.assertIn("G3: syntax error", failures[0])
            self.assertEqual(count, 1)


class TestDocsOnlyClassifier(unittest.TestCase):
    """The docs-only fast-path allowlist and classifier (issue #1080)."""

    PURE_PYTHON_GATE_TESTS = (
        "tests/test_compatibility_matrix.py",
        "tests/test_doc_notes.py",
        "tests/test_frame_diff.py",
        "tests/test_gates_asset_policy.py",
        "tests/test_isa_coverage_check.py",
        "tests/test_redaction_check.py",
        "tests/test_schema_docs.py",
        "tests/test_stage4_bench_retry.py",
        "tests/test_stage4_perf_gate.py",
        "tests/test_test_labels.py",
        "tests/test_tools_gates.py",
    )

    def test_every_pure_python_gate_test_is_allowlisted(self):
        for path in self.PURE_PYTHON_GATE_TESTS:
            with self.subTest(path=path):
                self.assertTrue(classify_docs_only.is_docs_only_path(path))

    def test_docs_and_readme_are_allowlisted(self):
        self.assertTrue(classify_docs_only.is_docs_only_path("docs/TESTING.md"))
        self.assertTrue(classify_docs_only.is_docs_only_path("docs/notes/issue-1080.md"))
        self.assertTrue(classify_docs_only.is_docs_only_path("README.md"))
        self.assertTrue(classify_docs_only.is_docs_only_path("reports/issue-1216-fix.md"))
        self.assertFalse(classify_docs_only.is_docs_only_path("reports/evidence.json"))

    def test_build_inputs_are_not_allowlisted(self):
        for path in (
            "CMakeLists.txt",
            "src/main.cpp",
            ".github/workflows/ci.yml",
            "tests/test_version.cpp",
            "tests/test_tools_gates.cpp",
            "tools/check_gates.py",
        ):
            with self.subTest(path=path):
                self.assertFalse(classify_docs_only.is_docs_only_path(path))

    def test_classify_paths_requires_a_non_empty_change_set(self):
        self.assertFalse(classify_docs_only.classify_paths([]))
        self.assertTrue(classify_docs_only.classify_paths(["docs/TESTING.md"]))
        self.assertFalse(
            classify_docs_only.classify_paths(["docs/TESTING.md", "CMakeLists.txt"])
        )

    def test_workflow_dispatch_never_skips_the_build(self):
        def fail_git(args):
            self.fail("workflow_dispatch must not query git: %r" % (args,))

        self.assertFalse(
            classify_docs_only.classify_change_set(
                "workflow_dispatch", "base", "before", "head", git=fail_git
            )
        )

    def test_pull_request_uses_a_three_dot_diff(self):
        calls = []

        def fake_git(args):
            calls.append(args)
            if args[:2] == ["cat-file", "-e"]:
                return 0, ""
            if args[:1] == ["diff"]:
                return 0, "docs/TESTING.md\ntests/test_test_labels.py\n"
            return 1, ""

        self.assertTrue(
            classify_docs_only.classify_change_set(
                "pull_request", "base-sha", "", "head-sha", git=fake_git
            )
        )
        self.assertEqual(calls[0], ["cat-file", "-e", "base-sha^{commit}"])
        self.assertEqual(
            calls[1],
            ["diff", "--name-only", "--no-renames", "base-sha...head-sha"],
        )

    def test_push_without_previous_tip_falls_back_to_first_parent(self):
        calls = []

        def fake_git(args):
            calls.append(args)
            if args[:3] == ["rev-parse", "--verify", "HEAD^1"]:
                return 0, "parent-sha\n"
            if args[:2] == ["cat-file", "-e"]:
                return 0, ""
            if args[:1] == ["diff"]:
                return 0, "README.md\n"
            return 1, ""

        self.assertTrue(
            classify_docs_only.classify_change_set(
                "push", "", "0" * 40, "head-sha", git=fake_git
            )
        )
        self.assertIn(["rev-parse", "--verify", "HEAD^1"], calls)
        self.assertIn(
            ["diff", "--name-only", "--no-renames", "parent-sha..head-sha"],
            calls,
        )

    def test_non_allowlisted_or_empty_change_set_runs_the_full_job(self):
        def fake_git(output, code=0):
            def run(args):
                if args[:2] == ["cat-file", "-e"]:
                    return 0, ""
                if args[:1] == ["diff"]:
                    return code, output
                return 1, ""

            return run

        self.assertFalse(
            classify_docs_only.classify_change_set(
                "pull_request", "base", "", "head", git=fake_git("")
            )
        )
        self.assertFalse(
            classify_docs_only.classify_change_set(
                "pull_request", "base", "", "head", git=fake_git("docs/a.md\nsrc/a.cpp\n")
            )
        )
        self.assertFalse(
            classify_docs_only.classify_change_set(
                "pull_request", "base", "", "head", git=fake_git("docs/a.md\n", code=1)
            )
        )

    def test_missing_base_commit_runs_the_full_job(self):
        def fake_git(args):
            if args[:2] == ["cat-file", "-e"]:
                return 1, ""
            return 0, "docs/a.md\n"

        self.assertFalse(
            classify_docs_only.classify_change_set(
                "pull_request", "missing-base", "", "head", git=fake_git
            )
        )

    def test_incremental_synchronize_docs_only_needs_a_green_previous_head(self):
        def fake_git(args):
            if args[:3] == ["rev-list", "--parents", "-n"]:
                return 0, "new-sha previous-sha\n"
            if args[:1] == ["diff"]:
                return 0, "docs/TIER3_PROGRESS.md\nreports/pr1216-fix.md\n"
            return 1, ""

        seen = []

        def green(sha, branch, repo, token):
            seen.append((sha, branch, repo, token))
            return True

        self.assertTrue(
            classify_docs_only.classify_incremental_docs_only(
                "synchronize", "new-sha", "n/branch", "o/r", "token",
                git=fake_git, successful_run=green,
            )
        )
        self.assertEqual(
            seen, [("previous-sha", "n/branch", "o/r", "token")]
        )

        self.assertFalse(
            classify_docs_only.classify_incremental_docs_only(
                "synchronize", "new-sha", "n/branch", "o/r", "token",
                git=fake_git, successful_run=lambda *args: False,
            )
        )

    def test_incremental_docs_only_refuses_code_and_non_synchronize_events(self):
        def fail_git(args):
            self.fail("a non-synchronize action must not query git: %r" % (args,))

        self.assertFalse(
            classify_docs_only.classify_incremental_docs_only(
                "opened", "new-sha", "n/branch", "o/r", "token",
                git=fail_git, successful_run=lambda *args: True,
            )
        )

        def code_git(args):
            if args[:3] == ["rev-list", "--parents", "-n"]:
                return 0, "new-sha previous-sha\n"
            if args[:1] == ["diff"]:
                return 0, "src/main.cpp\n"
            return 1, ""

        self.assertFalse(
            classify_docs_only.classify_incremental_docs_only(
                "synchronize", "new-sha", "n/branch", "o/r", "token",
                git=code_git, successful_run=lambda *args: True,
            )
        )

    def test_merge_commit_docs_conflict_uses_the_combined_diff(self):
        calls = []

        def fake_git(args):
            calls.append(args)
            if args[:3] == ["rev-list", "--parents", "-n"]:
                return 0, "merge-sha previous-sha main-sha\n"
            if args[:1] == ["show"]:
                return 0, "docs/AAA_READINESS.md\n"
            return 1, ""

        self.assertTrue(
            classify_docs_only.classify_incremental_docs_only(
                "synchronize", "merge-sha", "n/branch", "o/r", "token",
                git=fake_git, successful_run=lambda *args: True,
            )
        )
        self.assertIn(
            ["show", "--name-only", "--no-renames", "--format=", "merge-sha"],
            calls,
        )

        def clean_merge_git(args):
            if args[:3] == ["rev-list", "--parents", "-n"]:
                return 0, "merge-sha previous-sha main-sha\n"
            if args[:1] == ["show"]:
                return 0, ""
            return 1, ""

        self.assertFalse(
            classify_docs_only.classify_incremental_docs_only(
                "synchronize", "merge-sha", "n/branch", "o/r", "token",
                git=clean_merge_git, successful_run=lambda *args: True,
            )
        )


class TestCtestTargetSelector(unittest.TestCase):
    """The changed-files to CTest target selector (issue #1217)."""

    def test_narrow_gpu_change_selects_only_its_dependent_targets(self):
        result = select_ctest_targets.select_targets(
            ["src/gpu/coherence.cpp", "include/blackwall/gpu/coherence.h"],
            REPO_ROOT,
        )
        self.assertEqual(result["selection"], "subset")
        self.assertIn("test_coherence", result["tests"])
        self.assertNotIn("test_version", result["tests"])
        self.assertLess(result["count"], result["total"])
        self.assertTrue(result["cpu_regex"])
        self.assertTrue(result["gpu_regex"])
        self.assertNotIn("(?:", result["cpu_regex"])

    def test_changed_test_source_selects_its_own_target(self):
        result = select_ctest_targets.select_targets(
            ["tests/test_version.cpp"], REPO_ROOT
        )
        self.assertEqual(result["selection"], "subset")
        self.assertEqual(result["tests"], ["test_version"])

    def test_non_pull_request_events_force_the_full_suite(self):
        for event in ("push", "workflow_dispatch", "schedule"):
            with self.subTest(event=event):
                result = select_ctest_targets.select_targets(
                    ["tests/test_version.cpp"], REPO_ROOT, event_name=event
                )
                self.assertEqual(result["selection"], "full")
                self.assertEqual(result["cpu_regex"], "")
                self.assertEqual(result["gpu_regex"], "")
                self.assertEqual(result["count"], result["total"])
        narrowed = select_ctest_targets.select_targets(
            ["tests/test_version.cpp"], REPO_ROOT, event_name="pull_request"
        )
        self.assertEqual(narrowed["selection"], "subset")

    def test_docs_and_reports_are_ignored_beside_a_code_change(self):
        result = select_ctest_targets.select_targets(
            ["docs/TESTING.md", "reports/pr1216-fix.md", "src/gpu/coherence.cpp"],
            REPO_ROOT,
        )
        self.assertEqual(result["selection"], "subset")
        self.assertIn("test_coherence", result["tests"])

    def test_broad_shared_runtime_shim_and_build_changes_fall_back_to_full(self):
        for path in (
            "CMakeLists.txt",
            ".github/workflows/ci.yml",
            "tools/check_gates.py",
            "src/runtime/emulator.cpp",
            "src/shims/d3d12_xs_shim.cpp",
            "include/blackwall/core/config.h",
            "tests/sx_check.h",
        ):
            with self.subTest(path=path):
                result = select_ctest_targets.select_targets([path], REPO_ROOT)
                self.assertEqual(result["selection"], "full")
                self.assertEqual(result["cpu_regex"], "")

    def test_unmapped_or_empty_changes_fall_back_to_full(self):
        self.assertEqual(
            select_ctest_targets.select_targets([], REPO_ROOT)["selection"],
            "full",
        )
        self.assertEqual(
            select_ctest_targets.select_targets(
                ["src/gpu/not_a_real_source.cpp"], REPO_ROOT
            )["selection"],
            "full",
        )
        self.assertEqual(
            select_ctest_targets.select_targets(
                ["src/gpu/coherence.cpp", ".github/workflows/ci.yml"], REPO_ROOT
            )["selection"],
            "full",
        )

    def test_cli_writes_github_output_and_json(self):
        with tempfile.TemporaryDirectory() as directory:
            files = os.path.join(directory, "files.txt")
            with open(files, "w", encoding="utf-8") as handle:
                handle.write("tests/test_version.cpp\n")
            output = os.path.join(directory, "github-output.txt")
            document = os.path.join(directory, "selection.json")
            previous = os.environ.get("GITHUB_OUTPUT")
            os.environ["GITHUB_OUTPUT"] = output
            try:
                code = select_ctest_targets.main(
                    ["--files-from", files, "--json", document, "--root", REPO_ROOT]
                )
            finally:
                if previous is None:
                    os.environ.pop("GITHUB_OUTPUT", None)
                else:
                    os.environ["GITHUB_OUTPUT"] = previous
            self.assertEqual(code, 0)
            with open(output, encoding="utf-8") as handle:
                text = handle.read()
            self.assertIn("selection=subset\n", text)
            self.assertIn("gpu_regex=^(test_version)$\n", text)
            with open(document, encoding="utf-8") as handle:
                written = json.load(handle)
            self.assertEqual(written["tests"], ["test_version"])

    def test_push_event_cli_writes_full_selection(self):
        with tempfile.TemporaryDirectory() as directory:
            output = os.path.join(directory, "github-output.txt")
            document = os.path.join(directory, "selection.json")
            previous = {name: os.environ.get(name)
                        for name in ("GITHUB_OUTPUT", "EVENT_NAME")}
            os.environ["GITHUB_OUTPUT"] = output
            os.environ["EVENT_NAME"] = "push"
            try:
                code = select_ctest_targets.main(
                    ["--json", document, "--root", REPO_ROOT]
                )
            finally:
                for name, value in previous.items():
                    if value is None:
                        os.environ.pop(name, None)
                    else:
                        os.environ[name] = value
            self.assertEqual(code, 0)
            with open(output, encoding="utf-8") as handle:
                text = handle.read()
            self.assertIn("selection=full\n", text)
            with open(document, encoding="utf-8") as handle:
                written = json.load(handle)
            self.assertEqual(written["selection"], "full")
            self.assertEqual(written["count"], written["total"])

    def test_workflow_uses_the_selector_and_partial_skip_check(self):
        with open(os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml"),
                  encoding="utf-8") as handle:
            workflow = handle.read()
        self.assertIn("tools/select_ctest_targets.py", workflow)
        self.assertIn("ctest-selection.json", workflow)
        self.assertIn("partial_args+=(--partial)", workflow)

    def test_main_writes_the_github_output_line(self):
        with tempfile.TemporaryDirectory() as directory:
            output = os.path.join(directory, "github-output.txt")
            classify_docs_only.main(
                {
                    "EVENT_NAME": "workflow_dispatch",
                    "GITHUB_OUTPUT": output,
                }
            )
            with open(output, encoding="utf-8") as handle:
                self.assertEqual(handle.read(), "docs_only=false\n")

    def test_workflow_uses_the_shared_classifier_action(self):
        with open(os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml"), encoding="utf-8") as handle:
            workflow = handle.read()
        self.assertEqual(workflow.count("uses: ./.github/actions/classify-docs-only"), 7)
        self.assertNotIn("echo \"docs_only=$docs_only\" >> \"$GITHUB_OUTPUT\"", workflow)
        self.assertNotIn("tests/test_tools_gates\\.py|tests/test_doc_notes\\.py", workflow)


class TestGenerateStatus(unittest.TestCase):
    def test_help_exits_zero(self):
        result = subprocess.run(
            [sys.executable, os.path.join(TOOLS_DIR, "generate_status.py"), "--help"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0)
        self.assertIn("dashboard", result.stdout.lower())

    def test_check_exits_zero_without_mutating(self):
        result = subprocess.run(
            [sys.executable, os.path.join(TOOLS_DIR, "generate_status.py"), "--check"],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0)

    def test_read_tracker_shape(self):
        facts = generate_status.read_tracker()
        self.assertIsInstance(facts.opcodes_tracked, int)
        self.assertIsInstance(facts.opcodes_total, int)
        self.assertGreaterEqual(facts.opcodes_total, facts.opcodes_tracked)
        self.assertIsInstance(facts.tests_passed, int)
        self.assertIsInstance(facts.tests_total, int)
        self.assertGreaterEqual(facts.tests_total, facts.tests_passed)
        self.assertIsInstance(facts.tests_skipped, int)
        self.assertGreaterEqual(facts.tests_skipped, 0)
        self.assertIsInstance(facts.stages, dict)

    def test_read_tracker_parses_skip_figure(self):
        with tempfile.TemporaryDirectory() as directory:
            tracker = make_file(
                directory,
                "TIER3_PROGRESS.md",
                tracker_document(5, skipped=2),
            )
            facts = generate_status.read_tracker(pathlib.Path(tracker))
        self.assertEqual(facts.tests_skipped, 2)
        self.assertIn("3 passed, 2 skipped on WARP", facts.tests_figure)
        self.assertIn("`3` passed, `2` skipped on WARP", facts.tests_markdown)

    def test_read_tracker_without_skip_line_reads_zero(self):
        with tempfile.TemporaryDirectory() as directory:
            tracker = make_file(directory, "TIER3_PROGRESS.md", tracker_document(5))
            facts = generate_status.read_tracker(pathlib.Path(tracker))
        self.assertEqual(facts.tests_skipped, 0)
        self.assertEqual(facts.tests_figure, "5/5 passing")

    def test_read_ctest_results_counts_skips(self):
        log = (
            "Start testing: today\n"
            "----------------------------------------------------------\n"
            "1/3 Testing: test_pass\n"
            "1/3 Test: test_pass\n"
            "Output:\n"
            "----------------------------------------------------------\n"
            "ok\n"
            "<end of output>\n"
            "Test Passed.\n"
            "----------------------------------------------------------\n"
            "2/3 Testing: test_skip\n"
            "2/3 Test: test_skip\n"
            "Output:\n"
            "----------------------------------------------------------\n"
            "[blackwall-skip] test=test_skip reason=no device\n"
            "<end of output>\n"
            "Test Passed.\n"
            "----------------------------------------------------------\n"
            "3/3 Testing: test_fail\n"
            "3/3 Test: test_fail\n"
            "Output:\n"
            "----------------------------------------------------------\n"
            "boom\n"
            "<end of output>\n"
            "Test Failed.\n"
            "----------------------------------------------------------\n"
        )
        with tempfile.TemporaryDirectory() as directory:
            make_file(directory, os.path.join("Testing", "Temporary", "LastTest.log"), log)
            results = generate_status.read_ctest_results(pathlib.Path(directory))
        self.assertEqual(results, (1, ["test_fail"], ["test_skip"]))
        self.assertEqual(generate_status.tests_label(3, results), "1 passed, 1 skipped of 3")
        self.assertEqual(
            generate_status.tests_markdown(3, results),
            "`1` passed, `1` skipped of `3` (failing: `test_fail`)",
        )

    def test_read_ctest_results_none_when_log_missing(self):
        with tempfile.TemporaryDirectory() as directory:
            self.assertIsNone(
                generate_status.read_ctest_results(pathlib.Path(directory))
            )


class TestGenerateStatusIssue1024(unittest.TestCase):
    """Issue #1024: def exports, xcrdapi exports, xaudio parity and Opus probe."""

    def test_def_export_names_parses_forwards_and_ordinals(self):
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(
                directory,
                "sample.def",
                "LIBRARY sample\nEXPORTS\n    Alpha=InternalAlpha @1\n    Beta @2\n; comment\n",
            )
            self.assertEqual(generate_status.def_export_names(pathlib.Path(path)), {"Alpha", "Beta"})
            self.assertEqual(generate_status.count_def_exports(pathlib.Path(path)), 2)

    def test_source_export_names_counts_unique_dllexports(self):
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(
                directory,
                "guest.cpp",
                'extern "C" __declspec(dllexport) int Foo(void);\n'
                'extern "C" __declspec(dllexport) int Foo(void) { return 0; }\n'
                'extern "C" __declspec(dllexport) const char* Bar(void);\n',
            )
            self.assertEqual(generate_status.source_export_names(pathlib.Path(path)), {"Foo", "Bar"})
            self.assertEqual(generate_status.count_source_exports(pathlib.Path(path)), 2)

    def test_current_tree_counts_xmem_xcrdapi_and_xaudio_blackwall_exports(self):
        self.assertEqual(
            generate_status.count_def_exports(
                pathlib.Path(REPO_ROOT, "src/shims/xmem.def")
            ),
            14,
        )
        guest = generate_status.source_export_names(
            pathlib.Path(REPO_ROOT, "src/shims/dstorage_guest.cpp")
        )
        self.assertIn("DStorageGetFactory", guest)
        self.assertIn("BlackwallDStorageGuestSlotName", guest)
        self.assertEqual(len(guest), 5)
        subsystems, total_exports, _ = generate_status.collect_metrics()
        by_name = {subsystem.short_name: subsystem for subsystem in subsystems}
        self.assertIn("42 exports (28 xgameruntime + 14 xmem.dll forwarded)", by_name["XMem"].notes)
        self.assertIn("32 exports (27 DStorage + 5 xcrdapi COM)", by_name["DStor"].notes)
        self.assertIn("62 exports", by_name["Audio"].notes)
        # Issue #1194 adds the resource-creation latch seam and its two count
        # getters (D3D12XboxNoteResourceCreateFailure,
        # D3D12XboxGetResourceCreateFailureCount,
        # D3D12XboxGetResourceCreateRemovalCount).
        self.assertEqual(total_exports, 604)

    def test_xaudio2_def_parity_passes_and_reports_mismatches(self):
        self.assertEqual(generate_status.check_def_parity(), [])
        with tempfile.TemporaryDirectory() as directory:
            header = make_file(
                directory,
                "abi.h",
                "BLACKWALL_XAUDIO2_API int XAudio2Create(void);\n"
                "BLACKWALL_XAUDIO2_API int Xma2DecodePacket(void);\n",
            )
            def_file = make_file(
                directory,
                "sample.def",
                "LIBRARY sample\nEXPORTS\n    XAudio2Create @1\n    MissingOne @2\n",
            )
            problems = generate_status.def_parity_problems(
                "xaudio2_9",
                pathlib.Path(def_file),
                pathlib.Path(header),
                "BLACKWALL_XAUDIO2_API",
                ("XAudio2", "Xma2", "BlackwallXAudio2"),
            )
        self.assertEqual(len(problems), 2, problems)
        self.assertTrue(any("Xma2DecodePacket" in problem for problem in problems))
        self.assertTrue(any("MissingOne" in problem for problem in problems))

    def test_audio_opus_probe_matches_celt_decoder_frame_path(self):
        source = pathlib.Path(REPO_ROOT, "src/shims/xapu_shim.cpp").read_text(
            encoding="utf-8"
        )
        self.assertRegex(source, generate_status.AUDIO_OPUS_DECODE_PATTERN)
        checks = (
            generate_status.CapabilityCheck(
                "xapu Opus", "src/shims/xapu_shim.cpp",
                generate_status.AUDIO_OPUS_DECODE_PATTERN,
            ),
        )
        implemented, total, _, missing = generate_status.evaluate_capabilities(checks)
        self.assertEqual((implemented, total), (1, 1), missing)
        subsystems, _, _ = generate_status.collect_metrics()
        audio = next(subsystem for subsystem in subsystems if subsystem.short_name == "Audio")
        self.assertEqual(audio.implemented, audio.target)
        self.assertEqual(audio.target, 6)


class TestF60BuildScript(unittest.TestCase):
    """Issue #1024: tools/f60_build.sh detects its toolchain instead of placeholders."""

    SCRIPT = os.path.join(REPO_ROOT, "tools", "f60_build.sh")

    def test_no_placeholder_and_uses_path_or_vswhere(self):
        with open(self.SCRIPT, "r", encoding="utf-8") as handle:
            text = handle.read()
        self.assertNotIn("<tools folder>", text)
        for needle in (
            "command -v",
            "vswhere",
            "vcvars64.bat",
            "cmake.exe",
            "ctest.exe",
            "-DBLACKWALL_WARNINGS_AS_ERRORS=ON",
        ):
            self.assertIn(needle, text)

    @unittest.skipUnless(shutil.which("bash"), "bash is needed for the syntax check")
    def test_bash_syntax_is_valid(self):
        result = subprocess.run(
            [shutil.which("bash"), "-n", self.SCRIPT],
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


class TestIssue1024DocsSync(unittest.TestCase):
    """Issue #1024: stale documentation statements stay fixed."""

    @staticmethod
    def _doc(rel):
        with open(os.path.join(REPO_ROOT, rel), "r", encoding="utf-8") as handle:
            return handle.read()

    def test_architecture_opcode_figure_matches_tracker(self):
        text = self._doc("docs/ARCHITECTURE.md")
        self.assertNotIn("Currently lowers 34 opcodes", text)
        self.assertNotIn("~436 additional GFX10/RDNA2 opcodes remain", text)
        self.assertIn("468 of the 468 GFX10 opcodes", text)
        self.assertIn("TIER3_PROGRESS.md", text)

    def test_frame_capture_mesh_dispatch_is_no_longer_stale(self):
        text = self._doc("docs/FRAME_CAPTURE_REPLAY.md")
        self.assertNotIn("It does **not** record\n  `vkCmdDrawMeshTasksEXT`", text)
        self.assertIn("vkCmdDrawMeshTasksEXT", text)
        self.assertIn("RecordTranslatedFrame", text)
        self.assertIn("command.image", text)

    def test_testing_skip_text_matches_expected_skips(self):
        text = self._doc("docs/TESTING.md")
        self.assertNotIn("three\nshared-runner skips", text)
        self.assertNotIn("three shared-runner skips", text)
        self.assertIn("shared-runner skip entries in `EXPECTED_SKIPS`", text)

    def test_title_bringup_drops_resolved_issue_354(self):
        text = self._doc("docs/TITLE_BRINGUP.md")
        self.assertNotIn("#354", text)
        self.assertIn("live work stays under #274, #275", text)


class TestRegisteredTargetCount(unittest.TestCase):
    FIXTURE = (
        "function(blackwall_add_test name src)\n"
        "    add_test(NAME ${name} COMMAND ${name})\n"
        '    set_tests_properties(${name} PROPERTIES LABELS "win32;gpu")\n'
        "endfunction()\n"
        "blackwall_add_test(test_alpha tests/test_alpha.cpp)\n"
        "blackwall_add_test(test_beta tests/test_beta.cpp)\n"
        "    add_test(NAME test_literal COMMAND test_literal)\n"
    )

    def test_two_helper_tests_and_one_indented_literal_count_three(self):
        self.assertEqual(
            generate_status.count_registered_test_targets(self.FIXTURE), 3
        )

    def test_linux_safe_literal_is_excluded(self):
        text = self.FIXTURE + (
            "add_test(NAME test_host COMMAND test_host)\n"
            'set_tests_properties(test_host PROPERTIES LABELS "linux-safe;cpu")\n'
        )
        self.assertEqual(generate_status.count_registered_test_targets(text), 3)

    def test_current_tree_count_matches_tracker(self):
        path = os.path.join(REPO_ROOT, "CMakeLists.txt")
        with open(path, "r", encoding="utf-8") as handle:
            text = handle.read()
        facts = generate_status.read_tracker()
        self.assertEqual(
            generate_status.count_registered_test_targets(text), facts.tests_total
        )


def tracker_document(total, skipped=None):
    text = (
        "468 of the 468 GFX10 opcodes the tracker counts\n"
        "CTest baseline: **%d/%d**\n" % (total, total)
    )
    if skipped is not None:
        text += (
            "CTest skips on the default run (WARP preferred): **%d**\n" % skipped
        )
    return text


class TestSkipContract(unittest.TestCase):
    """Issue #634: the CTest skip contract registration in CMakeLists.txt."""

    SKIP_TESTS = (
        "test_bcpack_gpu",
        "test_f70_validation_matrix",
        "test_f70_torture_harness",
        "test_rdna2_gpu_conformance",
        "test_d3d12_pipeline_library",
        "test_d3d12_xs_linkage",
        "test_vulkan_backend",
        "test_f73_watchdog",
        "test_dxr_gpu_sanitize",
        "test_dstorage_guest",
        "test_rdna2_ref_oracle",
    )

    def test_skip_return_code_registered_for_every_test_that_can_skip(self):
        with open(os.path.join(REPO_ROOT, "CMakeLists.txt"), "r", encoding="utf-8") as handle:
            text = handle.read()
        matches = re.findall(
            r"set_tests_properties\(([^)]*?)PROPERTIES\s+SKIP_RETURN_CODE\s+77\s*\)",
            text,
            re.DOTALL,
        )
        self.assertTrue(matches)
        registered = {name for group in matches for name in group.split()}
        for name in self.SKIP_TESTS:
            self.assertIn(name, registered)

    def test_every_skipping_test_uses_the_shared_helper(self):
        for name in self.SKIP_TESTS:
            source = os.path.join(REPO_ROOT, "tests", name + ".cpp")
            with open(source, "r", encoding="utf-8") as handle:
                text = handle.read()
            self.assertIn("skip_report.h", text, name)
        for relative in ("tests/skip_report.h", "tests/test_skip_contract.cpp"):
            self.assertTrue(os.path.isfile(os.path.join(REPO_ROOT, relative)), relative)

    def test_skip_contract_test_is_registered_as_a_cpu_target(self):
        with open(os.path.join(REPO_ROOT, "CMakeLists.txt"), "r", encoding="utf-8") as handle:
            text = handle.read()
        self.assertIn("blackwall_add_test(test_skip_contract", text)
        self.assertIn(
            'set_tests_properties(test_skip_contract PROPERTIES LABELS "win32;cpu")', text
        )


class TestCtestSkipBudget(unittest.TestCase):
    """Issue #858: the Windows CTest skip budget and duration evidence."""

    MATCHING = (
        (
            "test_bcpack_gpu",
            "[blackwall-skip] test=test_bcpack_gpu reason=software adapter (WARP): "
            "BC decode and untile parity need a real hardware adapter",
            4.0,
        ),
        (
            "test_vulkan_backend",
            "[blackwall-skip] test=test_vulkan_backend reason=vkCreateInstance failed",
            1.0,
        ),
        (
            "test_f73_watchdog",
            "[blackwall-skip] test=test_f73_watchdog reason=WCT reported no cycle for the "
            "critical-section pair in 10 scans, and the mutex probe found none either; this "
            "host's WCT answers no cycles",
            0.5,
        ),
        (
            "test_rdna2_ref_oracle",
            "[blackwall-skip] test=test_rdna2_ref_oracle reason=no adapter ran a dispatch on "
            "this host; the software oracle self-check and the lift half above are the coverage",
            0.5,
        ),
        (
            "test_d3d12_pipeline_library",
            "[test_d3d12_pipeline_library] PASSED",
            8.0,
        ),
        (
            "test_rdna2_gpu_conformance",
            "[blackwall-skip-summary] test=test_rdna2_gpu_conformance ran=6 skipped=14",
            5.0,
        ),
        ("test_pass", "[test_pass] ok", 0.5),
    )

    @staticmethod
    def _log(blocks):
        lines = ["Start testing: today", "-" * 58]
        total = len(blocks)
        for index, (name, output, seconds) in enumerate(blocks, start=1):
            lines += [
                "%d/%d Testing: %s" % (index, total, name),
                "%d/%d Test: %s" % (index, total, name),
                "Output:",
                "-" * 58,
                output,
                "<end of output>",
                "Test time = %6.2f sec" % seconds,
                "-" * 58,
                "Test Passed.",
                '"%s" time elapsed: 00:00:%02d' % (name, int(seconds)),
                "-" * 58,
            ]
        return "\n".join(lines) + "\n"

    @staticmethod
    def _workflow_block(job_name):
        with open(os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml"),
                  "r", encoding="utf-8") as handle:
            lines = handle.read().splitlines()
        start = lines.index("  " + job_name + ":")
        end = next(
            (index for index in range(start + 1, len(lines))
             if re.match(r"^  [a-z0-9-]+:$", lines[index])),
            len(lines),
        )
        return "\n".join(lines[start:end])

    def test_matching_skip_set_passes_and_writes_report(self):
        report, summary = check_ctest_skips.check(
            [("ctest.log", self._log(self.MATCHING))]
        )
        self.assertEqual(report["verdict"], "pass")
        self.assertEqual(report["failures"], [])
        self.assertEqual(
            [entry["test"] for entry in report["skips"]],
            ["test_bcpack_gpu", "test_f73_watchdog", "test_rdna2_ref_oracle",
             "test_vulkan_backend"],
        )
        self.assertEqual(len(report["summaries"]), 1)
        self.assertEqual(summary["count"], 7)
        self.assertEqual(summary["slowest"][0]["test"], "test_d3d12_pipeline_library")
        with tempfile.TemporaryDirectory() as directory:
            log = make_file(directory, "ctest.log", self._log(self.MATCHING))
            report_path = os.path.join(directory, "skip-report.json")
            result = subprocess.run(
                [sys.executable, os.path.join(TOOLS_DIR, "check_ctest_skips.py"),
                 "--log", log, "--report", report_path],
                capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("ctest skips: PASS", result.stdout)
            with open(report_path, "r", encoding="utf-8") as handle:
                written = json.load(handle)
        self.assertEqual(written["verdict"], "pass")
        self.assertEqual(len(written["skips"]), 4)

    def test_unexpected_skip_fails_with_test_name_and_reason(self):
        blocks = self.MATCHING + (
            ("test_new_skip",
             "[blackwall-skip] test=test_new_skip reason=no adapter arrived", 1.0),
        )
        report, _ = check_ctest_skips.check([("ctest.log", self._log(blocks))])
        self.assertEqual(report["verdict"], "fail")
        self.assertEqual(
            report["unexpected"],
            [{"test": "test_new_skip", "reason": "no adapter arrived"}],
        )
        failure = [f for f in report["failures"] if "unexpected skip" in f][0]
        self.assertIn("test_new_skip", failure)
        self.assertIn("no adapter arrived", failure)

    def test_removed_known_skip_fails(self):
        blocks = tuple(
            block for block in self.MATCHING
            if block[0] != "test_bcpack_gpu"
        )
        report, _ = check_ctest_skips.check([("ctest.log", self._log(blocks))])
        self.assertEqual(report["verdict"], "fail")
        self.assertEqual(
            [entry["test"] for entry in report["missing"]],
            ["test_bcpack_gpu"],
        )
        self.assertTrue(
            any("missing known skip: test_bcpack_gpu" in f
                for f in report["failures"])
        )

    def test_malformed_or_empty_log_fails_rather_than_passing(self):
        for name, text, fragment in (
            ("empty.log", "", "log is empty"),
            ("blank.log", " \n\t\n", "log is empty"),
            ("garbage.log", "not a ctest log\n", "malformed CTest log"),
            ("missing.log", None, "log file missing or unreadable"),
            ("bad_marker.log",
             self._log((("test_pass", "[blackwall-skip] test=test_pass", 1.0),)),
             "malformed skip marker"),
            ("bad_summary.log",
             self._log((("test_pass",
                         "[blackwall-skip-summary] test=test_pass ran=x skipped=1",
                         1.0),)),
             "malformed skip summary"),
        ):
            with self.subTest(name=name):
                report, _ = check_ctest_skips.check([(name, text)])
                self.assertEqual(report["verdict"], "fail")
                self.assertTrue(
                    any(fragment in f for f in report["failures"]),
                    report["failures"],
                )

    def test_changed_skip_reason_fails_and_partial_allows_missing_expected(self):
        blocks = (
            ("test_bcpack_gpu",
             "[blackwall-skip] test=test_bcpack_gpu reason=no D3D12 device for the "
             "compute decoders", 4.0),
            self.MATCHING[1],
        )
        report, _ = check_ctest_skips.check([("ctest.log", self._log(blocks))])
        self.assertEqual(report["verdict"], "fail")
        self.assertEqual(
            [entry["test"] for entry in report["reason_mismatches"]],
            ["test_bcpack_gpu"],
        )
        cpu_only = (("test_pass", "[test_pass] ok", 0.5),)
        partial, _ = check_ctest_skips.check(
            [("cpu.log", self._log(cpu_only))], partial=True
        )
        self.assertEqual(partial["verdict"], "pass")
        self.assertEqual(len(partial["missing"]), len(check_ctest_skips.EXPECTED_SKIPS))
        unexpected = cpu_only + (
            ("test_extra",
             "[blackwall-skip] test=test_extra reason=unexpected on cpu", 1.0),
        )
        failed, _ = check_ctest_skips.check(
            [("cpu.log", self._log(unexpected))], partial=True
        )
        self.assertEqual(failed["verdict"], "fail")

    def test_duration_summary_prints_slowest_and_flags_factor(self):
        baseline = {"test_pass": 0.5, "test_d3d12_pipeline_library": 1.0}
        report, summary = check_ctest_skips.check(
            [("ctest.log", self._log(self.MATCHING))],
            baseline=baseline, baseline_name="baseline.json",
            factor=3.0, floor=5.0,
        )
        self.assertEqual(report["verdict"], "pass")
        self.assertEqual(summary["slowest"][0]["test"], "test_d3d12_pipeline_library")
        self.assertEqual(
            [(entry["test"], entry["ratio"]) for entry in summary["regressions"]],
            [("test_d3d12_pipeline_library", 8.0)],
        )
        text = check_ctest_skips.format_report(report, summary)
        self.assertIn("duration flag: test_d3d12_pipeline_library", text)
        self.assertIn("slowest", text)

    @staticmethod
    def _logical_commands(script):
        commands = []
        current = []
        for raw in script.splitlines():
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            if line.endswith("\\"):
                current.append(line[:-1].strip())
            else:
                current.append(line)
                commands.append(" ".join(current))
                current = []
        if current:
            commands.append(" ".join(current))
        return commands

    @classmethod
    def _upload_paths(cls, block):
        lines = block.splitlines()
        name_index = next(
            (index for index, line in enumerate(lines)
             if line.strip() == "name: windows-ctest-evidence"),
            None,
        )
        if name_index is None:
            return []
        path_indent = None
        paths = []
        for line in lines[name_index + 1:]:
            stripped = line.strip()
            indent = len(line) - len(line.lstrip(" "))
            if path_indent is None:
                if stripped == "path: |":
                    path_indent = indent
                continue
            if not stripped:
                continue
            if indent <= path_indent:
                break
            paths.append(stripped)
        return paths

    @classmethod
    def _produced_evidence_paths(cls, block):
        commands = cls._logical_commands(block)
        copies = {}
        for command in commands:
            match = re.search(
                r"(?:^|\s)cp\s+(\"[^\"]+\"|'[^']+'|\S+)\s+"
                r"(\"[^\"]+\"|'[^']+'|\S+)",
                command,
            )
            if match:
                copies[match.group(1).strip("\"'")] = match.group(2).strip("\"'")
        produced = []
        for command in commands:
            if not re.search(r"(?:^|[\s;&|])ctest\s", command):
                continue
            target_match = re.search(
                r"--output-junit\s+(\"[^\"]+\"|'[^']+'|\S+)", command
            )
            if not target_match:
                continue
            target = target_match.group(1).strip("\"'")
            testdir_match = re.search(
                r"--test-dir\s+(\"[^\"]+\"|'[^']+'|\S+)", command
            )
            testdir = testdir_match.group(1).strip("\"'") if testdir_match else "."
            if (target.startswith("/") or re.match(r"^[A-Za-z]:", target)
                    or target.startswith("$")):
                resolved = target
            else:
                resolved = posixpath.normpath(posixpath.join(testdir, target))
            produced.append(copies.get(resolved, resolved))
        return produced

    def test_workflow_junit_evidence_resolves_to_uploaded_paths(self):
        block = self._workflow_block("build-and-test")
        uploads = self._upload_paths(block)
        produced = [path for path in self._produced_evidence_paths(block)
                    if path.endswith(".xml")]
        self.assertIn("ctest-cpu.xml", produced)
        self.assertIn("ctest-gpu.xml", produced)
        self.assertIn("ctest-cpu-repeat-${run}.xml", produced)
        for path in produced:
            self.assertTrue(
                any(fnmatch.fnmatchcase(path, glob) for glob in uploads),
                "produced JUnit XML %r is not matched by the upload paths %r"
                % (path, uploads),
            )

    def test_workflow_check_flags_junit_left_under_build(self):
        # The pre-fix layout: a relative --output-junit resolves into build/
        # and the uploader only looks at the workspace root. The resolver must
        # report the mismatch instead of letting a substring check pass.
        broken = (
            "      - name: Run CTest\n"
            "        run: |\n"
            "          ctest --test-dir build -L cpu --output-on-failure "
            "--output-junit ctest-cpu.xml\n"
            "      - name: Keep the CTest evidence\n"
            "        with:\n"
            "          name: windows-ctest-evidence\n"
            "          path: |\n"
            "            ctest-cpu.xml\n"
        )
        uploads = self._upload_paths(broken)
        produced = self._produced_evidence_paths(broken)
        self.assertEqual(produced, ["build/ctest-cpu.xml"])
        self.assertFalse(
            any(fnmatch.fnmatchcase(path, glob)
                for path in produced for glob in uploads)
        )

    def test_live_tree_registers_the_expected_skips_and_ci_keeps_evidence(self):
        with open(os.path.join(REPO_ROOT, "CMakeLists.txt"), "r",
                  encoding="utf-8") as handle:
            cmake = handle.read()
        matches = re.findall(
            r"set_tests_properties\(([^)]*?)PROPERTIES\s+SKIP_RETURN_CODE\s+77\s*\)",
            cmake, re.DOTALL,
        )
        self.assertTrue(matches)
        registered = {name for group in matches for name in group.split()}
        for name in check_ctest_skips.EXPECTED_SKIPS:
            self.assertIn(name, registered)
        block = self._workflow_block("build-and-test")
        for needle in (
            "--output-junit ctest-cpu.xml",
            "--output-junit ctest-gpu.xml",
            "--report ctest-skip-report.json",
            "--durations ctest-durations.json",
            "name: windows-ctest-evidence",
            "if: always()",
            "ctest-cpu.xml",
            "ctest-gpu.xml",
            "ctest-skip-report.json",
            "ctest-durations.json",
            "inputs.ctest_repeat_sweep",
            "--partial",
            "ctest-durations.json",
        ):
            self.assertIn(needle, block)
        with open(os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml"),
                  "r", encoding="utf-8") as handle:
            workflow = handle.read()
        self.assertIn("ctest_repeat_sweep:", workflow)
        self.assertIn("default: false", workflow)
        with open(os.path.join(REPO_ROOT, "docs", "TESTING.md"), "r",
                  encoding="utf-8") as handle:
            testing = handle.read()
        for needle in (
            "tools/check_ctest_skips.py",
            "test_bcpack_gpu",
            "test_d3d12_pipeline_library",
            "windows-ctest-evidence",
            "ctest_repeat_sweep",
            "software adapter (WARP)",
            "no adapter ran a live dispatch",
        ):
            self.assertIn(needle, testing)


class TestGateG4RegisteredTargets(unittest.TestCase):
    def test_stale_tracker_total_fails_with_both_numbers(self):
        with tempfile.TemporaryDirectory() as directory:
            tracker = make_file(
                directory, "TIER3_PROGRESS.md", tracker_document(4)
            )
            facts = generate_status.read_tracker(pathlib.Path(tracker))
            failures = check_gates.gate_g4_registered_targets(
                TestRegisteredTargetCount.FIXTURE, facts.tests_total
            )
        self.assertEqual(len(failures), 1)
        self.assertEqual(
            failures[0],
            "G4: CMakeLists.txt registers 3 Windows CTest targets, the tracker quotes 4; "
            "update 'CTest baseline: **3/3**' in docs/TIER3_PROGRESS.md "
            "(and the win32 target labels) in the same change",
        )
        self.assertIn("registers 3 Windows CTest targets", failures[0])
        self.assertIn("the tracker quotes 4", failures[0])
        self.assertIn("CTest baseline: **3/3**", failures[0])
        self.assertNotIn("CTest baseline: **4/4**", failures[0])
        self.assertIn("docs/TIER3_PROGRESS.md", failures[0])

    def test_matching_totals_pass(self):
        with tempfile.TemporaryDirectory() as directory:
            tracker = make_file(
                directory, "TIER3_PROGRESS.md", tracker_document(3)
            )
            facts = generate_status.read_tracker(pathlib.Path(tracker))
            failures = check_gates.gate_g4_registered_targets(
                TestRegisteredTargetCount.FIXTURE, facts.tests_total
            )
        self.assertEqual(failures, [])


class TestGateG7Wording(unittest.TestCase):
    # The forbidden label is assembled from parts so this file's own string
    # literals stay clean for G7.
    OLD_BANNER = (
        '      const char* banner = "Blackwall - Xbox Series X|S (Scarlett) '
        + "HLE "
        + 'Emulator\\n";\n'
    )

    def test_old_usage_banner_string_fails(self):
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(directory, "main.cpp", self.OLD_BANNER)
            failures = check_gates.gate_g7_hits([path])
        self.assertGreaterEqual(len(failures), 1)
        self.assertIn("G7: product-identity wording", failures[0])
        self.assertIn("main.cpp:1", failures[0])

    def test_mechanism_phrase_and_module_path_pass(self):
        content = (
            '#include "blackwall/runtime/emulator.h"\n'
            "// the VEH emulator inside this console CPU instruction emulator\n"
            "blackwall::EmulatorConfig cfg;\n"
            'const char* a = "an instruction decoder";\n'
            'const char* b = "a VEH handler";\n'
            'const char* c = "an API layer";\n'
            'const char* d = "Zen 2 console CPU instruction emulator";\n'
        )
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(directory, "mechanisms.cpp", content)
            self.assertEqual(check_gates.gate_g7_hits([path]), [])

    def test_char_literal_quote_does_not_hide_a_later_banner(self):
        content = (
            "if (c == '\"') return;\n"
            'const char* banner = "a plain title runner banner\\\\n";\n'
        )
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(directory, "quote.cpp", content)
            self.assertEqual(check_gates.gate_g7_hits([path]), [])
            stale = content + self.OLD_BANNER
            path = make_file(directory, "stale.cpp", stale)
            failures = check_gates.gate_g7_hits([path])
        self.assertGreaterEqual(len(failures), 1)
        self.assertIn("stale.cpp:3", failures[0])

    def test_raw_string_literal_is_scanned(self):
        with tempfile.TemporaryDirectory() as directory:
            good = make_file(
                directory,
                "shader.cpp",
                'const char* source = R"hlsl(// a raw shader, no labels here)hlsl";\n',
            )
            self.assertEqual(check_gates.gate_g7_hits([good]), [])
            bad = make_file(
                directory,
                "message.cpp",
                'const char* note = R"(' + self.OLD_BANNER + ')";\n',
            )
            failures = check_gates.gate_g7_hits([bad])
        self.assertGreaterEqual(len(failures), 1)
        self.assertIn("message.cpp:1", failures[0])

    def test_allowlisted_file_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(directory, "main.cpp", self.OLD_BANNER)
            failures = check_gates.gate_g7_hits(
                [path], allowlist={path: "states the wording rule"}
            )
        self.assertEqual(failures, [])

    def test_markdown_prose_hit_fails_and_inline_code_path_passes(self):
        label = "HLE " + "emulator"
        with tempfile.TemporaryDirectory() as directory:
            bad = make_file(
                directory,
                "doc.md",
                "Blackwall is an " + label + " today.\n",
            )
            failures = check_gates.gate_g7_hits([bad])
            self.assertGreaterEqual(len(failures), 1)
            for failure in failures:
                self.assertIn("G7: product-identity wording", failure)
            good = make_file(
                directory,
                "clean.md",
                "Blackwall reads `src/runtime/emulator.cpp` and runs the title.\n",
            )
            self.assertEqual(check_gates.gate_g7_hits([good]), [])

    def test_current_tree_passes(self):
        previous = os.getcwd()
        os.chdir(REPO_ROOT)
        try:
            files = check_gates.tracked_files()
            failures = check_gates.gate_g7_hits(files)
            reader_failures, reader_sites = check_gates.gate_g7_reader_sites()
        finally:
            os.chdir(previous)
        self.assertGreater(len(files), 0)
        self.assertEqual(failures, [])
        self.assertEqual(reader_failures, [])
        self.assertGreater(reader_sites, 100)

    def _switch_doc(self, reader_cell):
        return (
            "# Switches\n\n"
            "## Runner switches\n\n"
            "| Name | Default | Effect | Where read |\n"
            "| :--- | :--- | :--- | :--- |\n"
            "| `BLACKWALL_DEMO` | off | Demo switch. | " + reader_cell + " |\n\n"
            "## Test and synthetic-title switches\n\n"
            "| Name | Default | Effect | Where read |\n"
        )

    def test_missing_reader_site_path_fails(self):
        with tempfile.TemporaryDirectory() as directory:
            missing = "src/runtime/" + "missing_reader.cpp"
            doc = make_file(directory, "ENV_SWITCHES.md", self._switch_doc("`" + missing + "`"))
            failures, sites = check_gates.gate_g7_reader_sites(doc_path=doc)
        self.assertEqual(sites, 1)
        self.assertEqual(len(failures), 1)
        self.assertIn("BLACKWALL_DEMO", failures[0])
        self.assertIn("does not exist", failures[0])

    def test_existing_reader_site_path_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            make_file(directory, "reader.cpp", "// reader\n")
            doc = make_file(directory, "ENV_SWITCHES.md", self._switch_doc("`reader.cpp`"))
            previous = os.getcwd()
            os.chdir(directory)
            try:
                failures, sites = check_gates.gate_g7_reader_sites(doc_path=doc)
            finally:
                os.chdir(previous)
        self.assertEqual(failures, [])
        self.assertEqual(sites, 1)

    def test_switch_doc_without_headings_fails(self):
        with tempfile.TemporaryDirectory() as directory:
            doc = make_file(directory, "ENV_SWITCHES.md", "# Switches only\n")
            failures, sites = check_gates.gate_g7_reader_sites(doc_path=doc)
        self.assertEqual(len(failures), 1)
        self.assertEqual(sites, 0)
        self.assertIn("headings", failures[0])


class TestGateG7ReverseSwitchDrift(unittest.TestCase):
    DEMO_SOURCE = (
        "#include <cstdlib>\n"
        'const char* kDemoSwitch = "BLACKWALL_DEMO";\n'
    )

    def _doc(self, runner_rows, test_rows=()):
        lines = [
            "# Switches",
            "",
            "## Runner switches",
            "",
            "| Name | Default | Effect | Where read |",
            "| :--- | :--- | :--- | :--- |",
        ]
        for name in runner_rows:
            lines.append("| `%s` | off | Demo switch. | `reader.cpp` |" % name)
        lines.extend(
            [
                "",
                "## Test and synthetic-title switches",
                "",
                "| Name | Default | Effect | Where read |",
                "| :--- | :--- | :--- | :--- |",
            ]
        )
        for name in test_rows:
            lines.append("| `%s` | off | Demo test switch. | `reader.cpp` |" % name)
        return "\n".join(lines) + "\n"

    def _catalog(self, names):
        rows = "".join(
            '    { "%s", "bool", "off", "demo", "none", "read at use", '
            '"reader.cpp" },\n' % name
            for name in names
        )
        return "const SettingsCatalogRow kCatalogRows[] = {\n" + rows + "};\n"

    def _warm(self, names):
        rows = "".join(
            '        {"%s", WarmEnvCacheClass::kRuntimeOnly},\n' % name
            for name in names
        )
        return (
            "const std::vector<WarmEnvSwitchClass>& WarmEnvSwitchClassifications() {\n"
            "    static const std::vector<WarmEnvSwitchClass> kClasses = {\n"
            + rows
            + "    };\n    return kClasses;\n}\n"
        )

    def _tree(
        self,
        directory,
        sources,
        runner_rows,
        catalog_rows,
        warm_rows,
        test_rows=(),
    ):
        doc = make_file(directory, "ENV_SWITCHES.md", self._doc(runner_rows, test_rows))
        catalog = make_file(directory, "settings_catalog.cpp", self._catalog(catalog_rows))
        warm = make_file(directory, "warm_manifest.cpp", self._warm(warm_rows))
        paths = [
            make_file(directory, rel, text) for rel, text in sources.items()
        ]
        return paths, doc, catalog, warm

    def _run(self, tree, **kwargs):
        sources, doc, catalog, warm = tree
        return check_gates.gate_g7_reverse_switch_drift(
            sources,
            doc_path=doc,
            catalog_path=catalog,
            warm_path=warm,
            **kwargs
        )

    def test_clean_tree_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            tree = self._tree(
                directory,
                {"src/demo.cpp": self.DEMO_SOURCE},
                ["BLACKWALL_DEMO"],
                ["BLACKWALL_DEMO"],
                ["BLACKWALL_DEMO"],
            )
            failures, checked = self._run(tree)
        self.assertEqual(failures, [])
        self.assertEqual(checked, 1)

    def test_include_header_is_scanned(self):
        with tempfile.TemporaryDirectory() as directory:
            header = (
                "inline constexpr const char* kHeaderSwitch = "
                '"BLACKWALL_HEADER_SWITCH";\n'
            )
            tree = self._tree(
                directory,
                {"include/demo.h": header},
                ["BLACKWALL_HEADER_SWITCH"],
                ["BLACKWALL_HEADER_SWITCH"],
                ["BLACKWALL_HEADER_SWITCH"],
            )
            failures, checked = self._run(tree)
        self.assertEqual(failures, [])
        self.assertEqual(checked, 1)

    def test_missing_doc_row_fails_with_source_location(self):
        with tempfile.TemporaryDirectory() as directory:
            tree = self._tree(
                directory,
                {"src/demo.cpp": self.DEMO_SOURCE},
                ["BLACKWALL_DEMO"],
                ["BLACKWALL_DEMO"],
                ["BLACKWALL_DEMO"],
            )
            self.assertEqual(self._run(tree)[0], [])
            make_file(directory, "ENV_SWITCHES.md", self._doc([]))
            failures, checked = self._run(tree)
        self.assertEqual(checked, 1)
        self.assertEqual(len(failures), 1)
        self.assertIn("BLACKWALL_DEMO", failures[0])
        self.assertIn("src/demo.cpp:2", failures[0])
        self.assertIn("has no row in", failures[0])
        self.assertIn("ENV_SWITCHES.md", failures[0])

    def test_missing_catalog_row_fails_with_source_location(self):
        with tempfile.TemporaryDirectory() as directory:
            tree = self._tree(
                directory,
                {"src/demo.cpp": self.DEMO_SOURCE},
                ["BLACKWALL_DEMO"],
                ["BLACKWALL_DEMO"],
                ["BLACKWALL_DEMO"],
            )
            self.assertEqual(self._run(tree)[0], [])
            make_file(directory, "settings_catalog.cpp", self._catalog([]))
            failures, checked = self._run(tree)
        self.assertEqual(checked, 1)
        self.assertEqual(len(failures), 1)
        self.assertIn("BLACKWALL_DEMO", failures[0])
        self.assertIn("src/demo.cpp:2", failures[0])
        self.assertIn("no settings catalog row", failures[0])
        self.assertIn("settings_catalog.cpp", failures[0])

    def test_missing_warm_classification_fails_with_source_location(self):
        with tempfile.TemporaryDirectory() as directory:
            tree = self._tree(
                directory,
                {"src/demo.cpp": self.DEMO_SOURCE},
                ["BLACKWALL_DEMO"],
                ["BLACKWALL_DEMO"],
                ["BLACKWALL_DEMO"],
            )
            self.assertEqual(self._run(tree)[0], [])
            make_file(directory, "warm_manifest.cpp", self._warm([]))
            failures, checked = self._run(tree)
        self.assertEqual(checked, 1)
        self.assertEqual(len(failures), 1)
        self.assertIn("BLACKWALL_DEMO", failures[0])
        self.assertIn("src/demo.cpp:2", failures[0])
        self.assertIn("no warm cache classification", failures[0])
        self.assertIn("warm_manifest.cpp", failures[0])

    def test_allowlisted_test_only_name_passes(self):
        hook_source = 'const char* kHook = "BLACKWALL_TEST_HOOK";\n'
        with tempfile.TemporaryDirectory() as directory:
            tree = self._tree(
                directory,
                {"src/hook.cpp": hook_source},
                [],
                [],
                [],
                test_rows=["BLACKWALL_TEST_HOOK"],
            )
            failures, checked = self._run(
                tree, allowlist={"BLACKWALL_TEST_HOOK": "test hook read only in tests"}
            )
        self.assertEqual(failures, [])
        self.assertEqual(checked, 0)

    def test_test_switch_table_name_is_excluded(self):
        test_source = 'const char* kTestSwitch = "BLACKWALL_TEST_ONLY";\n'
        with tempfile.TemporaryDirectory() as directory:
            tree = self._tree(
                directory,
                {"src/test_hook.cpp": test_source},
                [],
                [],
                [],
                test_rows=["BLACKWALL_TEST_ONLY"],
            )
            failures, checked = self._run(tree, allowlist={})
        self.assertEqual(failures, [])
        self.assertEqual(checked, 0)

    def test_literal_that_is_not_a_switch_passes(self):
        content = (
            '// const char* commented = "BLACKWALL_COMMENTED";\n'
            'const char* prefix = "BLACKWALL_";\n'
            'const char* sentence = "set BLACKWALL_DEMO to 1";\n'
            'const char* suffix = "BLACKWALL_DEMO=1";\n'
            'const char* lower = "blackwall_demo";\n'
            '#include "blackwall/demo.h"\n'
            'const char* path = "src/BLACKWALL_DEMO.cpp";\n'
            "const char* empty = \"\";\n"
        )
        with tempfile.TemporaryDirectory() as directory:
            tree = self._tree(
                directory,
                {"src/not_switches.cpp": content},
                [],
                [],
                [],
            )
            failures, checked = self._run(tree, allowlist={})
        self.assertEqual(failures, [])
        self.assertEqual(checked, 0)

    def test_current_tree_passes(self):
        previous = os.getcwd()
        os.chdir(REPO_ROOT)
        try:
            files = check_gates.tracked_files()
            failures, checked = check_gates.gate_g7_reverse_switch_drift(files)
            doc_text = check_gates.read_text("docs/ENV_SWITCHES.md")
            runner_names, test_names = check_gates.switch_table_names(doc_text)
            catalog_names = check_gates.settings_catalog_names(
                check_gates.read_text("src/runtime/settings_catalog.cpp")
            )
            warm_names = check_gates.warm_classified_names(
                check_gates.read_text("src/gpu/warm_manifest.cpp")
            )
        finally:
            os.chdir(previous)
        self.assertEqual(failures, [])
        self.assertGreater(checked, 100)
        self.assertEqual(len(runner_names), len(set(runner_names)))
        self.assertEqual(set(runner_names), set(catalog_names))
        self.assertEqual(set(runner_names), set(warm_names))
        self.assertLessEqual(
            set(check_gates.REVERSE_SWITCH_ALLOWLIST), set(test_names)
        )


BASELINE_CMAKE_FIXTURE = (
    "function(blackwall_add_test name src)\n"
    "    add_test(NAME ${name} COMMAND ${name})\n"
    '    set_tests_properties(${name} PROPERTIES LABELS "win32;gpu")\n'
    "endfunction()\n"
    "blackwall_add_test(test_alpha tests/test_alpha.cpp)\n"
    "blackwall_add_test(test_beta tests/test_beta.cpp)\n"
    "    add_test(NAME test_literal COMMAND test_literal)\n"
    'set_tests_properties(test_literal PROPERTIES LABELS "win32;gpu")\n'
    "add_test(NAME test_host COMMAND test_host)\n"
    'set_tests_properties(test_host PROPERTIES LABELS "linux-safe;cpu")\n'
)


def baseline_doc(body=""):
    return (
        "# Tracker\n\n"
        + generate_status.BASELINE_START
        + "\n"
        + generate_status.BASELINE_END
        + "\n\n"
        + body
    )


class TestGeneratedBaselineHeader(unittest.TestCase):
    def test_counts_recomputed_from_cmake_fixture(self):
        counts = generate_status.read_cmake_baseline(BASELINE_CMAKE_FIXTURE)
        self.assertEqual(counts["registered"], 3)
        self.assertEqual(counts["helper_names"], 2)
        self.assertEqual(counts["literal_blocks"], 1)
        self.assertEqual(counts["targets"], 4)
        self.assertEqual(counts["win32"], 3)
        self.assertEqual(counts["linux-safe"], 1)
        self.assertEqual(counts["cpu"], 1)
        self.assertEqual(counts["gpu"], 3)
        self.assertEqual(counts["vulkan"], 0)

    def test_block_states_counted_figures_and_no_branch_sha(self):
        block = generate_status.render_baseline_block(
            generate_status.read_cmake_baseline(BASELINE_CMAKE_FIXTURE)
        )
        lines = block.splitlines()
        self.assertEqual(lines[0], generate_status.BASELINE_START)
        self.assertEqual(lines[-1], generate_status.BASELINE_END)
        line = lines[1]
        self.assertIn("CTest baseline: **3/3**", line)
        self.assertIn("2 `blackwall_add_test` names plus 1 literal `add_test` blocks", line)
        self.assertIn("4 managed targets", line)
        self.assertIn("3 `win32`, 1 `linux-safe`, 1 `cpu`, 3 `gpu`, 0 `vulkan`", line)
        # The shared header no longer carries a branch commit or a date.
        self.assertIsNone(re.search(r"`[0-9a-f]{7,40}`", block))
        self.assertIsNone(re.search(r"\d{4}-\d{2}-\d{2}", block))

    def test_label_contract_failure_refuses_to_render(self):
        broken = BASELINE_CMAKE_FIXTURE + (
            "add_test(NAME test_bare COMMAND test_bare)\n"
        )
        with self.assertRaises(SystemExit) as raised:
            generate_status.read_cmake_baseline(broken)
        self.assertIn("label contract", str(raised.exception))

    def test_counter_disagreement_refuses_to_render(self):
        # A helper target relabelled linux-safe: the registered counter still
        # counts it as a Windows target, the label contract does not.
        broken = (
            "function(blackwall_add_test name src)\n"
            "    add_test(NAME ${name} COMMAND ${name})\n"
            "endfunction()\n"
            "blackwall_add_test(test_alpha tests/test_alpha.cpp)\n"
            'set_tests_properties(test_alpha PROPERTIES LABELS "linux-safe;cpu")\n'
        )
        with self.assertRaises(SystemExit) as raised:
            generate_status.read_cmake_baseline(broken)
        self.assertIn("the two must agree", str(raised.exception))

    def test_empty_cmake_lists_zero(self):
        counts = generate_status.read_cmake_baseline("")
        self.assertEqual(counts["registered"], 0)
        block = generate_status.render_baseline_block(counts)
        self.assertIn("CTest baseline: **0/0**", block)

    def test_insert_after_heading_and_replace_idempotent(self):
        block = generate_status.render_baseline_block(
            generate_status.read_cmake_baseline(BASELINE_CMAKE_FIXTURE)
        )
        plain_doc = "# Doc\n\nBody text.\n"
        once = generate_status.apply_baseline_block(plain_doc, block)
        self.assertTrue(once.startswith("# Doc\n\n" + generate_status.BASELINE_START))
        self.assertIn("Body text.\n", once)
        twice = generate_status.apply_baseline_block(once, block)
        self.assertEqual(once, twice)

    def test_insert_without_heading_prepends(self):
        block = generate_status.render_baseline_block(
            generate_status.read_cmake_baseline(BASELINE_CMAKE_FIXTURE)
        )
        doc = "plain text\n"
        updated = generate_status.apply_baseline_block(doc, block)
        self.assertTrue(updated.startswith(generate_status.BASELINE_START))
        self.assertTrue(updated.endswith("plain text\n"))

    def test_unbalanced_markers_rejected(self):
        block = generate_status.render_baseline_block(
            generate_status.read_cmake_baseline(BASELINE_CMAKE_FIXTURE)
        )
        with self.assertRaises(ValueError):
            generate_status.apply_baseline_block(
                "# Doc\n\n" + generate_status.BASELINE_START + "\n", block
            )

    def test_clean_docs_pass_and_hand_edit_fails(self):
        block = generate_status.render_baseline_block(
            generate_status.read_cmake_baseline(BASELINE_CMAKE_FIXTURE)
        )
        clean_doc = generate_status.apply_baseline_block(baseline_doc("checklist\n"), block)
        with tempfile.TemporaryDirectory() as directory:
            clean = [
                make_file(directory, name, clean_doc) for name in ("a.md", "b.md")
            ]
            self.assertEqual(generate_status.check_baseline_docs(clean, block=block), [])
            hand_edited = make_file(
                directory, "c.md", clean_doc.replace("**3/3**", "**4/4**")
            )
            problems = generate_status.check_baseline_docs([hand_edited], block=block)
            self.assertEqual(len(problems), 1)
            self.assertIn("c.md", problems[0])
            self.assertIn("differs from a fresh render", problems[0])

    def test_missing_duplicate_and_branch_line_reported(self):
        block = generate_status.render_baseline_block(
            generate_status.read_cmake_baseline(BASELINE_CMAKE_FIXTURE)
        )
        one_block = generate_status.apply_baseline_block("# Doc\n\nbody\n", block)
        with tempfile.TemporaryDirectory() as directory:
            no_block = make_file(directory, "none.md", "# Doc\n\nno block\n")
            problems = generate_status.check_baseline_docs([no_block], block=block)
            self.assertTrue(any("expected one generated baseline block" in p for p in problems))

            twice = make_file(directory, "twice.md", one_block + "\n" + one_block)
            problems = generate_status.check_baseline_docs([twice], block=block)
            self.assertTrue(any("found 2" in p for p in problems))

            missing = os.path.join(directory, "absent.md")
            problems = generate_status.check_baseline_docs([missing], block=block)
            self.assertTrue(any("missing generated baseline block" in p for p in problems))

            branch_line = make_file(
                directory,
                "branch.md",
                one_block
                + "\n**Base Branch:** `main` at `19eb0098` as this branch's merged base\n",
            )
            problems = generate_status.check_baseline_docs([branch_line], block=block)
            self.assertTrue(any("hand-maintained baseline line" in p for p in problems))

    def test_current_tree_docs_carry_fresh_block(self):
        counts = generate_status.read_cmake_baseline()
        block = generate_status.render_baseline_block(counts)
        self.assertEqual(counts["registered"], counts["win32"])
        self.assertIn(
            "CTest baseline: **%d/%d**" % (counts["registered"], counts["registered"]),
            block,
        )
        self.assertEqual(generate_status.check_baseline_docs(), [])
        for path in generate_status.baseline_doc_paths():
            text = path.read_text(encoding="utf-8")
            self.assertEqual(
                generate_status.BASELINE_BLOCK_PATTERN.findall(text), [block], str(path)
            )

    def test_read_tracker_without_baseline_sentence_uses_cmake_count(self):
        with tempfile.TemporaryDirectory() as directory:
            tracker = make_file(
                directory,
                "TIER3_PROGRESS.md",
                "468 of the 468 GFX10 opcodes the tracker counts\n",
            )
            facts = generate_status.read_tracker(pathlib.Path(tracker))
        counted = generate_status.read_cmake_baseline()["registered"]
        self.assertEqual(facts.tests_total, counted)
        self.assertEqual(facts.tests_passed, counted)

    @unittest.skipUnless(shutil.which("git"), "git is needed for the merge check")
    def test_two_branches_adding_entries_merge_without_baseline_conflict(self):
        block = generate_status.render_baseline_block(
            generate_status.read_cmake_baseline(BASELINE_CMAKE_FIXTURE)
        )
        base_doc = generate_status.apply_baseline_block(
            "# TIER3\n\n## Checklist\n- [x] base entry\n\n"
            "## Session Log\n- [x] base session\n",
            block,
        )
        branch_a = base_doc.replace(
            "- [x] base entry\n", "- [x] base entry\n- [x] entry A\n"
        )
        branch_b = base_doc + "- [x] entry B\n"
        branch_a = generate_status.apply_baseline_block(branch_a, block)
        branch_b = generate_status.apply_baseline_block(branch_b, block)
        self.assertEqual(
            generate_status.BASELINE_BLOCK_PATTERN.findall(branch_a),
            generate_status.BASELINE_BLOCK_PATTERN.findall(branch_b),
        )
        with tempfile.TemporaryDirectory() as directory:
            base_path = make_file(directory, "base.md", base_doc)
            a_path = make_file(directory, "a.md", branch_a)
            b_path = make_file(directory, "b.md", branch_b)
            result = subprocess.run(
                ["git", "merge-file", "-p", b_path, base_path, a_path],
                capture_output=True,
                text=True,
            )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("<<<<<<<", result.stdout)
        self.assertIn("entry A", result.stdout)
        self.assertIn("entry B", result.stdout)
        self.assertEqual(result.stdout.count(generate_status.BASELINE_START), 1)

    def test_gate_g4_surfaces_generator_check_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            make_file(
                directory,
                "tools/generate_status.py",
                "import sys\nprint('[generate_status] stale: docs/TIER3_PROGRESS.md')\nsys.exit(1)\n",
            )
            with open(os.path.join(REPO_ROOT, "CMakeLists.txt"), "r", encoding="utf-8") as handle:
                make_file(directory, "CMakeLists.txt", handle.read())
            make_file(
                directory,
                "docs/AAA_READINESS.md",
                "**Current Overall Progress:** **100.0%**\n",
            )
            previous = os.getcwd()
            os.chdir(directory)
            try:
                failures, _ = check_gates.gate_g4_hits([])
            finally:
                os.chdir(previous)
        self.assertTrue(failures)
        self.assertTrue(all(f.startswith("G4:") for f in failures))


class TestGateG4CurrentStateFigures(unittest.TestCase):
    FACTS = generate_status.TrackerFacts(
        opcodes_tracked=468,
        opcodes_total=468,
        tests_passed=215,
        tests_total=215,
        tests_skipped=0,
        stages={},
    )
    PROFILE = {
        "windows": 215,
        "helper": 211,
        "literal": 4,
        "managed": 223,
        "win32": 215,
        "linux-safe": 8,
        "cpu": 52,
        "gpu": 171,
        "vulkan": 9,
    }
    PROFILE_TAIL = (
        "(215 Windows CTest targets: 211 `blackwall_add_test` names plus "
        "4 literal `add_test(NAME ...)` blocks; 223 managed targets: 215 `win32`, "
        "8 `linux-safe`, 52 `cpu`, 171 `gpu`, 9 `vulkan`)"
    )

    def _failures(self, rel, line):
        return check_gates.gate_g4_current_state_failures(
            rel, 4, line, self.FACTS, self.PROFILE
        )

    def test_current_state_baseline_and_profile_pass(self):
        line = (
            "**Test Baseline:** **215/215** CTest targets (215 passed; the "
            "merged tree baseline is 215/215 "
            + self.PROFILE_TAIL
            + ");"
        )
        self.assertEqual(self._failures("docs/AAA_READINESS.md", line), [])
        passing = (
            "**Test Baseline:** **215/215** CTest tests passing (`100%` with "
            "`BLACKWALL_PREFER_WARP=1`)"
        )
        self.assertEqual(self._failures("docs/AAA_READINESS.md", passing), [])

    def test_stale_test_baseline_line_fails(self):
        line = (
            "**Test Baseline:** **214/214** CTest tests passing (`100%` with "
            "`BLACKWALL_PREFER_WARP=1`)"
        )
        failures = self._failures("docs/AAA_READINESS.md", line)
        self.assertEqual(len(failures), 1)
        self.assertIn("docs/AAA_READINESS.md:4", failures[0])
        self.assertIn("214/214", failures[0])
        self.assertIn("215/215", failures[0])

    def test_stale_tier3_merged_tree_baseline_fails(self):
        line = "Branch: `main` at `56d289fd`; so the merged tree baseline is 214/214;"
        failures = self._failures("docs/TIER3_PROGRESS.md", line)
        self.assertEqual(len(failures), 1)
        self.assertIn("docs/TIER3_PROGRESS.md:4", failures[0])
        self.assertIn("214/214", failures[0])
        self.assertIn("215/215", failures[0])

    def test_stale_tier3_merged_tree_profile_fails(self):
        stale = self.PROFILE_TAIL.replace(
            "223 managed targets: 215", "222 managed targets: 214"
        )
        line = (
            "Branch: `main` at `56d289fd`; so the merged tree baseline is "
            "215/215 " + stale + ";"
        )
        failures = self._failures("docs/TIER3_PROGRESS.md", line)
        self.assertEqual(len(failures), 1)
        self.assertIn("current-state target profile", failures[0])
        self.assertIn("222/214", failures[0])
        self.assertIn("223/215", failures[0])

    def test_stale_target_count_in_current_state_doc_fails(self):
        line = "the suite registers 214 Windows CTest targets and 222 managed targets today"
        failures = self._failures("docs/TESTING.md", line)
        self.assertEqual(len(failures), 2)
        self.assertIn("docs/TESTING.md:4", failures[0])
        self.assertIn("214 Windows CTest targets", failures[0])
        self.assertIn("215", failures[0])
        self.assertIn("222 managed targets", failures[1])
        self.assertIn("223", failures[1])

    def test_frozen_baseline_history_is_not_checked_as_current(self):
        frozen = (
            "**Base Branch:** `main` at `19eb0098` as this branch's merged base "
            "(214 Windows CTest targets and 222 managed targets); the merged tree "
            "baseline is 215/215 (215 Windows CTest targets: 211 `blackwall_add_test` "
            "names plus 4 literal `add_test(NAME ...)` blocks; 223 managed targets: "
            "215 `win32`, 8 `linux-safe`, 52 `cpu`, 171 `gpu`, 9 `vulkan`);"
        )
        line = "some historical sentence with Test Baseline: 214/214 CTest targets"
        self.assertEqual(
            self._failures(check_gates.FROZEN_BASELINE_HISTORY, frozen), []
        )
        self.assertEqual(
            self._failures(check_gates.FROZEN_BASELINE_HISTORY, line), []
        )

    def test_gate_g4_hits_surfaces_stale_figure_in_a_doc(self):
        with tempfile.TemporaryDirectory() as directory:
            make_file(
                directory,
                "tools/generate_status.py",
                "import sys\nprint('[generate_status] up to date')\nsys.exit(0)\n",
            )
            with open(os.path.join(REPO_ROOT, "CMakeLists.txt"), "r", encoding="utf-8") as handle:
                make_file(directory, "CMakeLists.txt", handle.read())
            make_file(
                directory,
                "docs/AAA_READINESS.md",
                "**Current Overall Progress:** **100.0%**\n",
            )
            make_file(
                directory,
                "docs/TESTING.md",
                "the suite registers 1 Windows CTest targets and 2 managed targets today\n",
            )
            previous = os.getcwd()
            os.chdir(directory)
            try:
                failures, _ = check_gates.gate_g4_hits(["docs/TESTING.md"])
            finally:
                os.chdir(previous)
        stale = [f for f in failures if "docs/TESTING.md:1" in f]
        self.assertEqual(len(stale), 2, failures)
        self.assertTrue(all(f.startswith("G4:") for f in stale))

    def test_current_docs_current_state_figures_pass(self):
        with open(os.path.join(REPO_ROOT, "CMakeLists.txt"), "r", encoding="utf-8") as handle:
            cmake_text = handle.read()
        profile = check_gates.expected_target_profile(cmake_text)
        facts = generate_status.read_tracker()
        self.assertEqual(profile["windows"], profile["helper"] + profile["literal"])
        self.assertEqual(profile["windows"], facts.tests_total)
        self.assertEqual(profile["win32"], profile["windows"])
        self.assertEqual(profile["managed"], profile["win32"] + profile["linux-safe"])
        for rel in (
            "README.md",
            "CONTRIBUTING.md",
            "docs/README.md",
            "docs/ARCHITECTURE.md",
            "docs/TESTING.md",
            "docs/AAA_READINESS.md",
            "docs/TIER3_PROGRESS.md",
            "docs/HANDOFF.md",
        ):
            with open(os.path.join(REPO_ROOT, rel), "r", encoding="utf-8") as handle:
                lines = handle.read().splitlines()
            for number, line in enumerate(lines, start=1):
                self.assertEqual(
                    check_gates.gate_g4_current_state_failures(
                        rel, number, line, facts, profile
                    ),
                    [],
                    "%s:%d" % (rel, number),
                )


class TestFrameLogCiBaseline(unittest.TestCase):
    """Issue #652: the checked-in frame-log baseline and the CI step that gates it."""

    BASELINE = "tests/fixtures/frame-log-baseline.log"
    WORKFLOW = ".github/workflows/ci.yml"
    RECORD_KEYS = ("frame", "cpu_us", "gpu_wait_us", "present_mode", "pacing_target_us", "flags")
    SESSION_KEYS = (
        "frames",
        "period_mean_us",
        "period_p95_us",
        "period_p99_us",
        "period_low1_us",
        "period_max_us",
        "hitches",
        "hitch_threshold_us",
    )
    PRESENT_MODES = ("unpaced", "software", "vblank")
    FLAGS = ("none", "dropped", "timeout", "dropped+timeout")

    @staticmethod
    def _nearest_rank(values, numerator):
        rank = (numerator * len(values) + 99) // 100
        return values[max(rank, 1) - 1]

    @classmethod
    def _baseline_text(cls):
        # git may check the fixture out with CRLF on Windows; the reader
        # accepts both line endings, so the check normalizes them.
        with open(os.path.join(REPO_ROOT, cls.BASELINE), "rb") as handle:
            raw = handle.read()
        normalized = raw.replace(b"\r\n", b"")
        assert b"\r" not in normalized, "stray carriage return in baseline log"
        return raw.decode("ascii").replace("\r\n", "\n")

    def _parse_baseline(self, text):
        """Parse a baseline log with the reader rules of docs/FRAME_LOG.md."""
        lines = [line for line in text.split("\n") if line]
        self.assertTrue(lines, "baseline log is empty")
        self.assertEqual(lines[0], "blackwall-frame-log v2")
        self.assertFalse(any(line.startswith("#") for line in lines[1:]),
                         "baseline log carries a comment line")
        samples = []
        session = None
        for line in lines[1:]:
            if line.startswith("session "):
                self.assertIsNone(session, "baseline log has two session summaries")
                tokens = line.split(" ")
                self.assertEqual(tokens[0], "session")
                session = {}
                for token in tokens[1:]:
                    self.assertIn("=", token)
                    key, value = token.split("=", 1)
                    self.assertIn(key, self.SESSION_KEYS)
                    self.assertNotIn(key, session)
                    self.assertTrue(value.isdigit(), token)
                    session[key] = int(value)
                self.assertEqual(set(session), set(self.SESSION_KEYS))
                continue
            self.assertIsNone(session, "frame record follows the session summary")
            fields = {}
            for token in line.split(" "):
                self.assertIn("=", token)
                key, value = token.split("=", 1)
                self.assertIn(key, self.RECORD_KEYS)
                self.assertNotIn(key, fields)
                fields[key] = value
            self.assertEqual(set(fields), set(self.RECORD_KEYS))
            for key in ("frame", "cpu_us", "gpu_wait_us", "pacing_target_us"):
                self.assertTrue(fields[key].isdigit(), line)
            self.assertIn(fields["present_mode"], self.PRESENT_MODES)
            self.assertIn(fields["flags"], self.FLAGS)
            frame = int(fields["frame"])
            if samples:
                self.assertGreater(frame, samples[-1]["frame"])
            samples.append({
                "frame": frame,
                "cpu_us": int(fields["cpu_us"]),
                "gpu_wait_us": int(fields["gpu_wait_us"]),
                "pacing_target_us": int(fields["pacing_target_us"]),
                "flags": fields["flags"],
            })
        self.assertIsNotNone(session, "baseline log has no session summary")
        self.assertEqual(session["frames"], len(samples))
        self.assertEqual(session["hitch_threshold_us"], 50000)
        periods = sorted(s["cpu_us"] + s["gpu_wait_us"] for s in samples)
        tail = max(1, (len(periods) + 99) // 100)
        self.assertEqual(session["period_mean_us"], sum(periods) // len(periods))
        self.assertEqual(session["period_p95_us"], self._nearest_rank(periods, 95))
        self.assertEqual(session["period_p99_us"], self._nearest_rank(periods, 99))
        self.assertEqual(session["period_low1_us"], sum(periods[-tail:]) // tail)
        self.assertEqual(session["period_max_us"], periods[-1])
        self.assertEqual(
            session["hitches"],
            sum(1 for p in periods if p > session["hitch_threshold_us"]),
        )
        return samples, session

    @staticmethod
    def _workflow_block(job_name):
        with open(os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml"),
                  "r", encoding="utf-8") as handle:
            lines = handle.read().splitlines()
        start = lines.index("  " + job_name + ":")
        end = next(
            (index for index in range(start + 1, len(lines))
             if re.match(r"^  [a-z0-9-]+:$", lines[index])),
            len(lines),
        )
        return "\n".join(lines[start:end])

    def test_baseline_is_parseable_and_plain_text(self):
        text = self._baseline_text()
        samples, session = self._parse_baseline(text)
        self.assertGreaterEqual(session["frames"], 100)
        for forbidden in (
            "Blackwall.Synthetic",
            "default_boot_probe",
            "TitleId",
            "MicrosoftGame",
            "5CA80006",
            "blackwall-frame-log session",
        ):
            self.assertNotIn(forbidden, text)
        self.assertEqual(check_gates.gate_g1_hits([self.BASELINE]), [])
        self.assertEqual(check_gates.gate_g5_hits([self.BASELINE]), [])
        self.assertTrue(samples)

    def test_workflow_gates_the_baseline_after_ctest(self):
        block = self._workflow_block("build-and-test")
        for needle in (
            "blackwall_frame_log_compare",
            "--baseline " + self.BASELINE,
            "--candidate frame-log-probe.log",
            "--max-period-p95-delta-us",
            "--max-hitch-delta",
            "--max-gpu-p95-delta-us 20000",
            "--json frame-log-report.json",
            "--quiet",
            "BLACKWALL_FRAME_LOG: \"1\"",
            "BLACKWALL_FRAME_LOG_PATH",
            "BLACKWALL_FRAME_LOG_GPU_US: \"1\"",
            "upload-artifact",
            "name: frame-log-report",
            "windows-latest",
        ):
            self.assertIn(needle, block)
        ctest_at = block.index("Run CTest")
        probe_at = block.index("blackwall_frame_log_compare")
        self.assertLess(ctest_at, probe_at)
        self.assertIn("runs-on: windows-latest", block)
        match = re.search(r"--frames (\d+)", block)
        self.assertIsNotNone(match, "workflow step names no fixed frame count")
        frames = int(match.group(1))
        _, session = self._parse_baseline(self._baseline_text())
        self.assertEqual(session["frames"], frames)
        # Issue #855: the GPU p95 budget sits on the same gate step and the boot
        # step arms the GPU timestamp switch, so the candidate is a v3 log with
        # the GPU path on. The baseline records no gpu_us, so the gate reports
        # the GPU row as not compared with a named reason until one does.
        self.assertIn("--max-gpu-p95-delta-us 20000", block)
        probe_step = block.index("Boot the probe with the frame log armed")
        gate_step = block.index("Gate the frame log against the baseline")
        self.assertLess(probe_step, gate_step)
        self.assertIn("BLACKWALL_FRAME_LOG_GPU_US: \"1\"",
                      block[probe_step:gate_step])

    def test_workflow_gates_the_stage4_frame_log_report_after_the_comparison_gate(self):
        """Issue #951: the frame-log bridge report is gated and uploaded."""
        block = self._workflow_block("build-and-test")
        for needle in (
            "blackwall_bench.exe",
            "--from-frame-log frame-log-probe.log",
            "--budget-tier 60fps",
            "--json stage4-frame-log.json",
            "python tools/stage4_perf_gate.py",
            "--report stage4-frame-log.json",
            "--baseline tools/stage4_baseline.json",
            "--expect-budget-tier 60fps",
            "upload-artifact",
            "name: stage4-frame-log-report",
            "stage4-frame-log.json",
        ):
            self.assertIn(needle, block)
        compare_at = block.index("Gate the frame log against the baseline")
        bridge_at = block.index("Gate the Stage 4 report built from the frame log")
        upload_at = block.index("Keep the frame-log Stage 4 report")
        self.assertLess(compare_at, bridge_at)
        self.assertLess(bridge_at, upload_at)
        bridge_step = block[bridge_at:upload_at]
        self.assertIn("|| status=$?", bridge_step)
        self.assertIn('if [ "$status" -ne 0 ] && [ "$status" -ne 2 ]', bridge_step)
        upload_step = block[upload_at:block.index("Triage RDNA2 GPU conformance")]
        self.assertIn("if: always()", upload_step)
        self.assertIn("stage4-frame-log.json", upload_step.split("if-no-files-found")[0])
        self.assertIn("--expect-budget-tier 60fps", bridge_step)
        # The existing frame-log comparison gate stays unchanged beside the new step.
        self.assertIn("--max-gpu-p95-delta-us 20000", block[compare_at:bridge_at])


class TestSanitizerCiLane(unittest.TestCase):
    """Issue #775: the optional ASan and UBSan lane for the portable Linux host targets."""

    HOST_TARGETS = (
        "test_xmem_mapping_host",
        "test_rdna2_cpu_host",
        "test_rdna2_cfg_host",
        "test_rdna2_isa_coverage_host",
        "test_vulkan_quirks_host",
        "test_vulkan_descriptor_heap_host",
        "test_udmabuf_host",
        "test_vulkan_bridge_host",
        "test_vulkan_sync2_host",
        "test_vulkan_memory_host",
        "test_vulkan_descriptor_buffer_host",
        "test_vulkan_present_ext_host",
        "test_placed_shadow_slab_allocator_host",
    )
    CONFIGURE_FLAGS = (
        "-B build-sanitize",
        "-DCMAKE_BUILD_TYPE=RelWithDebInfo",
        "-DBLACKWALL_WARNINGS_AS_ERRORS=ON",
        "-DCMAKE_C_FLAGS=\"-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all\"",
        "-DCMAKE_CXX_FLAGS=\"-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all\"",
        "-DCMAKE_EXE_LINKER_FLAGS=\"-fsanitize=address,undefined\"",
    )
    RUNTIME_OPTIONS = (
        "ASAN_OPTIONS: \"detect_leaks=1:abort_on_error=1\"",
        "UBSAN_OPTIONS: \"print_stacktrace=1:halt_on_error=1\"",
    )

    @classmethod
    def _workflow_block(cls, job_name):
        with open(os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml"),
                  "r", encoding="utf-8") as handle:
            lines = handle.read().splitlines()
        start = lines.index("  " + job_name + ":")
        end = next(
            (index for index in range(start + 1, len(lines))
             if re.match(r"^  [a-z0-9-]+:$", lines[index])),
            len(lines),
        )
        return "\n".join(lines[start:end])

    @staticmethod
    def _doc(rel):
        with open(os.path.join(REPO_ROOT, rel), "r", encoding="utf-8") as handle:
            return handle.read()

    def test_job_configures_builds_and_runs_the_portable_hosts_under_sanitizers(self):
        block = self._workflow_block("sanitizers-linux")
        self.assertIn("name: Linux ASan and UBSan (portable host targets)", block)
        self.assertIn("runs-on: ubuntu-latest", block)
        for needle in self.CONFIGURE_FLAGS:
            self.assertIn(needle, block)
        for target in self.HOST_TARGETS:
            self.assertIn(target, block)
        for needle in self.RUNTIME_OPTIONS:
            self.assertIn(needle, block)
        self.assertIn("DISPLAY: \"\"", block)
        self.assertIn("WAYLAND_DISPLAY: \"\"", block)
        self.assertIn("set -o pipefail", block)
        self.assertIn("ctest --test-dir build-sanitize -L linux-safe -R '_host$'", block)
        self.assertIn("--output-on-failure --verbose", block)
        self.assertIn("./build-sanitize/test_placed_shadow_slab_allocator_host", block)
        self.assertIn("if: always()", block)
        self.assertIn("name: linux-sanitizers-log", block)
        self.assertIn("path: linux-sanitizers-ctest.log", block)
        # The sanitizer lane keeps its own build directory, so the three
        # non-sanitizer Linux jobs keep their configure flags and timing.
        for unchanged in ("cpu-shader-linux", "xmem-mapping-linux", "vulkan-portable-linux"):
            self.assertNotIn("build-sanitize", self._workflow_block(unchanged))
            self.assertNotIn("-fsanitize=address,undefined", self._workflow_block(unchanged))

    def test_existing_linux_jobs_keep_their_behaviour(self):
        cpu = self._workflow_block("cpu-shader-linux")
        for needle in (
            "-DCMAKE_BUILD_TYPE=Release -DBLACKWALL_WARNINGS_AS_ERRORS=ON",
            "test_rdna2_cpu_host test_rdna2_cfg_host test_rdna2_isa_coverage_host test_placed_shadow_slab_allocator_host",
            "ctest --test-dir build -R '^test_rdna2_(cpu|cfg|isa_coverage)_host$' --output-on-failure",
            "./build/test_placed_shadow_slab_allocator_host",
        ):
            self.assertIn(needle, cpu)
        xmem = self._workflow_block("xmem-mapping-linux")
        for needle in (
            "cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBLACKWALL_WARNINGS_AS_ERRORS=ON\n",
            "cmake --build build --target test_xmem_mapping_host",
            "ctest --test-dir build -R test_xmem_mapping_host --output-on-failure",
        ):
            self.assertIn(needle, xmem)
        vulkan = self._workflow_block("vulkan-portable-linux")
        for needle in (
            "test_vulkan_quirks_host test_vulkan_descriptor_heap_host test_udmabuf_host test_vulkan_bridge_host test_vulkan_sync2_host test_vulkan_memory_host test_vulkan_descriptor_buffer_host test_vulkan_present_ext_host",
            "ctest --test-dir build -L vulkan -R '_host$' --output-on-failure --verbose",
            "name: vulkan-portable-linux-log",
        ):
            self.assertIn(needle, vulkan)

    def test_docs_describe_the_lane_and_the_exact_options(self):
        testing = self._doc("docs/TESTING.md")
        for needle in (
            "sanitizers-linux",
            "Linux ASan and UBSan (portable host targets)",
            "-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all",
            "-DCMAKE_BUILD_TYPE=RelWithDebInfo",
            "ASAN_OPTIONS",
            "detect_leaks=1:abort_on_error=1",
            "UBSAN_OPTIONS",
            "print_stacktrace=1:halt_on_error=1",
            "linux-sanitizers-log",
            "#806",
        ):
            self.assertIn(needle, testing)
        handoff = self._doc("docs/HANDOFF.md")
        for needle in (
            "sanitizers-linux",
            "Linux ASan and UBSan (portable host targets)",
            "detect_leaks=1:abort_on_error=1",
            "print_stacktrace=1:halt_on_error=1",
            "#806",
        ):
            self.assertIn(needle, handoff)
        self.assertIn("Issue #775", self._doc("docs/AAA_READINESS.md"))


class TestWindowsSanitizerCiLane(unittest.TestCase):
    """Issue #1231: the optional ASan lane for the device-free Windows targets."""

    TARGETS = (
        "test_boot_status",
        "test_frame_log",
        "test_pe_loader",
        "test_loader_import_router",
        "test_pe_mapper_contracts",
        "test_d3d12_xs_abi",
        "test_xgameruntime_abi",
    )
    CONFIGURE_FLAGS = (
        "-B build-sanitize-win",
        "-DCMAKE_BUILD_TYPE=RelWithDebInfo",
        "-DBLACKWALL_WARNINGS_AS_ERRORS=ON",
        "-DCMAKE_C_FLAGS=\"/fsanitize=address\"",
        "-DCMAKE_CXX_FLAGS=\"/fsanitize=address\"",
        "-DCMAKE_EXE_LINKER_FLAGS=\"/fsanitize=address\"",
    )
    ASAN_OPTIONS = "ASAN_OPTIONS: \"abort_on_error=1:detect_leaks=0:halt_on_error=1\""

    @classmethod
    def _workflow_block(cls, job_name):
        with open(os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml"),
                  "r", encoding="utf-8") as handle:
            lines = handle.read().splitlines()
        start = lines.index("  " + job_name + ":")
        end = next(
            (index for index in range(start + 1, len(lines))
             if re.match(r"^  [a-z0-9-]+:$", lines[index])),
            len(lines),
        )
        return "\n".join(lines[start:end])

    @staticmethod
    def _doc(rel):
        with open(os.path.join(REPO_ROOT, rel), "r", encoding="utf-8") as handle:
            return handle.read()

    def test_job_configures_builds_and_runs_the_device_free_targets_under_asan(self):
        block = self._workflow_block("sanitizers-windows")
        self.assertIn("name: Windows ASan (device-free runtime, loader and shim targets)", block)
        self.assertIn("runs-on: windows-latest", block)
        self.assertIn("timeout-minutes: 30", block)
        self.assertIn("continue-on-error: true", block)
        self.assertIn("ilammy/msvc-dev-cmd@v1", block)
        for needle in self.CONFIGURE_FLAGS:
            self.assertIn(needle, block)
        for target in self.TARGETS:
            self.assertIn(target, block)
        self.assertIn(self.ASAN_OPTIONS, block)
        self.assertIn("MSYS_NO_PATHCONV: \"1\"", block)
        self.assertIn("command -v cl.exe", block)
        self.assertIn("set -o pipefail", block)
        # Shell bash keeps the backslash line continuations valid on the
        # Windows runner instead of PowerShell treating them as literal text.
        self.assertEqual(block.count("shell: bash"), 3)
        self.assertIn("ctest --test-dir build-sanitize-win", block)
        self.assertIn("--output-on-failure --verbose", block)
        self.assertIn("if: always()", block)
        self.assertIn("name: windows-sanitizers-log", block)
        self.assertIn("path: windows-sanitizers-ctest.log", block)
        # The Windows sanitizer lane keeps its own build directory, so the
        # non-sanitizer Windows jobs keep their configure flags and timing.
        for unchanged in ("build-and-test", "stage4-bench"):
            self.assertNotIn("build-sanitize-win", self._workflow_block(unchanged))
            self.assertNotIn("/fsanitize=address", self._workflow_block(unchanged))

    def test_docs_describe_the_lane_and_the_exact_options(self):
        testing = self._doc("docs/TESTING.md")
        for needle in (
            "sanitizers-windows",
            "Windows ASan (device-free runtime, loader and shim targets)",
            "-B build-sanitize-win",
            "/fsanitize=address",
            "-DCMAKE_BUILD_TYPE=RelWithDebInfo",
            "ASAN_OPTIONS",
            "abort_on_error=1:detect_leaks=0:halt_on_error=1",
            "windows-sanitizers-log",
            "windows-sanitizers-ctest.log",
            "Issue #1231",
        ):
            self.assertIn(needle, testing)
        for target in self.TARGETS:
            self.assertIn(target, testing)
        self.assertIn("| `sanitizers-windows` | `30` |", testing)


class TestConformanceCiLane(unittest.TestCase):
    """Issue #950: the RDNA2 GPU conformance triage step in CI."""

    WORKFLOW = ".github/workflows/ci.yml"
    BASELINE = "${{ github.workspace }}/tests/fixtures/conformance/baseline.json"
    TRIAGE_CAPTURE = (
        "sed -n 's/^.*\\[blackwall-conformance-findings\\] //p' conformance-triage.log"
    )

    @staticmethod
    def _workflow_block(job_name):
        with open(os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml"),
                  "r", encoding="utf-8") as handle:
            lines = handle.read().splitlines()
        start = lines.index("  " + job_name + ":")
        end = next(
            (index for index in range(start + 1, len(lines))
             if re.match(r"^  [a-z0-9-]+:$", lines[index])),
            len(lines),
        )
        return "\n".join(lines[start:end])

    @staticmethod
    def _step_block(block, name):
        marker = "      - name: " + name
        start = block.index(marker)
        end = block.find("\n      - ", start + 1)
        if end == -1:
            end = len(block)
        return block[start:end]

    def test_shared_runner_triage_step_armed_with_baseline(self):
        block = self._workflow_block("build-and-test")
        step = self._step_block(block, "Triage RDNA2 GPU conformance against the checked-in baseline")
        self.assertIn("BLACKWALL_CONFORMANCE_TRIAGE: \"1\"", step)
        self.assertIn("BLACKWALL_CONFORMANCE_BASELINE: " + self.BASELINE, step)
        self.assertIn("ctest --test-dir build -R test_rdna2_gpu_conformance -V --output-on-failure", step)
        self.assertIn(self.TRIAGE_CAPTURE, step)
        self.assertNotIn("grep '^\\[blackwall-conformance-findings\\]", step)
        self.assertIn("conformance-triage.log", step)
        self.assertIn("conformance-findings.json", step)
        upload = self._step_block(block, "Keep the conformance triage findings")
        self.assertIn("name: conformance-findings", upload)
        self.assertIn("conformance-findings.json", upload)
        self.assertIn("conformance-triage.log", upload)
        self.assertIn("if: always()", upload)
        self.assertNotIn("--allow-new", block)

    def test_discrete_adapter_triage_stays_manual(self):
        block = self._workflow_block("live-gpu-windows")
        step = self._step_block(block, "Triage RDNA2 GPU conformance on the discrete adapter")
        self.assertIn("BLACKWALL_CONFORMANCE_TRIAGE: \"1\"", step)
        self.assertIn("BLACKWALL_CONFORMANCE_BASELINE: " + self.BASELINE, step)
        self.assertIn("ctest --test-dir build -R test_rdna2_gpu_conformance -V --output-on-failure", step)
        self.assertIn(self.TRIAGE_CAPTURE, step)
        self.assertNotIn("grep '^\\[blackwall-conformance-findings\\]", step)
        self.assertIn("conformance-findings.json", step)
        self.assertIn("conformance-triage.log", step)
        upload = self._step_block(block, "Keep the Windows GPU evidence")
        self.assertIn("conformance-findings.json", upload)
        self.assertIn("conformance-triage.log", upload)

    def test_docs_describe_shared_runner_triage_and_manual_discrete(self):
        testing = self._doc("docs/TESTING.md")
        conformance = self._doc("docs/RDNA2_GPU_CONFORMANCE.md")
        for needle in (
            "build-and-test",
            "conformance triage",
            "checked-in baseline",
            "tests/fixtures/conformance/baseline.json",
            "discrete-adapter triage",
            "manual",
        ):
            self.assertIn(needle, testing)
        for needle in (
            "build-and-test",
            "conformance triage",
            "checked-in baseline",
            "discrete-adapter triage",
            "manual",
        ):
            self.assertIn(needle, conformance)
        self.assertIn("Issue #950", self._doc("docs/AAA_READINESS.md"))

    @staticmethod
    def _doc(rel):
        with open(os.path.join(REPO_ROOT, rel), "r", encoding="utf-8") as handle:
            return handle.read()


class TestHardwareGpuStage4Lane(unittest.TestCase):
    """Issue #743: the Stage 4 benchmark on the manual hardware GPU lane."""

    WORKFLOW = ".github/workflows/ci.yml"
    REPORT = "stage4-hw-30fps.json"
    FRAME_LOG = "stage4-hw-frame-log.log"
    DOCTOR = "live-gpu-adapter.json"

    @staticmethod
    def _workflow_block(job_name):
        with open(os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml"),
                  "r", encoding="utf-8") as handle:
            lines = handle.read().splitlines()
        start = lines.index("  " + job_name + ":")
        end = next(
            (index for index in range(start + 1, len(lines))
             if re.match(r"^  [a-z0-9-]+:$", lines[index])),
            len(lines),
        )
        return "\n".join(lines[start:end])

    @staticmethod
    def _doc(rel):
        with open(os.path.join(REPO_ROOT, rel), "r", encoding="utf-8") as handle:
            return handle.read()

    @staticmethod
    def _step_block(block, name):
        marker = "      - name: " + name
        start = block.index(marker)
        end = block.find("\n      - ", start + 1)
        if end == -1:
            end = len(block)
        return block[start:end]

    def test_lane_builds_and_runs_the_stage4_benchmark_with_the_required_flags(self):
        block = self._workflow_block("live-gpu-windows")
        self.assertIn("runs-on: [self-hosted, windows, x64, gpu]", block)
        for needle in (
            "cmake --build build --config Release --parallel",
            "./build/blackwall.exe --doctor --json > " + self.DOCTOR,
            "--present-swapchain",
            "--budget-tier 30fps",
            "--require-targets",
            "--json " + self.REPORT,
            "set -o pipefail",
        ):
            self.assertIn(needle, block)
        bench_at = block.index("--present-swapchain")
        build_at = block.index("cmake --build build --config Release --parallel")
        self.assertLess(build_at, bench_at)

    def test_lane_arms_the_frame_log_and_writes_the_log_file(self):
        block = self._workflow_block("live-gpu-windows")
        for needle in (
            'BLACKWALL_FRAME_LOG: "1"',
            "BLACKWALL_FRAME_LOG_PATH: " + self.FRAME_LOG,
            'BLACKWALL_FRAME_LOG_GPU_US: "1"',
            "boot ./build/packages/default_boot_probe --gpu --frames 120",
            "test -s " + self.FRAME_LOG,
        ):
            self.assertIn(needle, block)

    def test_lane_runs_the_perf_gate_report_only_and_uploads_the_three_artifacts(self):
        block = self._workflow_block("live-gpu-windows")
        for needle in (
            "python tools/stage4_perf_gate.py",
            "--report " + self.REPORT,
            "--baseline tools/stage4_baseline.json",
            "--expect-budget-tier 30fps",
            "--report-only",
            "--json-summary stage4-hw-gate-summary.json",
        ):
            self.assertIn(needle, block)
        upload = block[block.index("Keep the Windows GPU evidence"):]
        self.assertIn("if: always()", upload)
        self.assertIn("name: live-gpu-windows-evidence", upload)
        for artifact in (self.REPORT, self.FRAME_LOG, self.DOCTOR):
            self.assertIn(artifact, upload.split("if-no-files-found")[0])

    def test_evidence_steps_run_always_after_a_failed_gpu_or_bench_step(self):
        """Round 1 review of PR #886: a failed gpu CTest or bench must not skip
        the report and frame log. The evidence steps carry if: always() while
        their own failure still fails the job (no continue-on-error)."""
        block = self._workflow_block("live-gpu-windows")
        steps = (
            "Run the Stage 4 benchmark with the swapchain at the 30 fps tier",
            "Boot the probe on the hardware adapter with the frame log armed",
            "Report the Stage 4 performance gate for the hardware report",
            "Keep the Windows GPU evidence",
        )
        positions = []
        for name in steps:
            step = self._step_block(block, name)
            self.assertIn("        if: always()", step)
            positions.append(block.index("      - name: " + name))
        self.assertEqual(positions, sorted(positions))
        self.assertNotIn("continue-on-error", block)
        upload = self._step_block(block, "Keep the Windows GPU evidence")
        self.assertIn("name: live-gpu-windows-evidence", upload)
        for artifact in (self.REPORT, self.FRAME_LOG, self.DOCTOR):
            self.assertIn(artifact, upload.split("if-no-files-found")[0])

    def test_lane_baseline_keeps_the_warp_row_unchanged(self):
        with open(os.path.join(REPO_ROOT, "tools", "stage4_baseline.json"),
                  "r", encoding="utf-8") as handle:
            shipped = json.load(handle)
        self.assertEqual(len(shipped["host_classes"]), 1)
        row = shipped["host_classes"][0]
        self.assertEqual(row["name"], "windows-latest / Microsoft Basic Render Driver")
        self.assertEqual(row["adapter_pattern"], "Microsoft Basic Render Driver*")
        self.assertEqual(row["metrics"]["frame_time_mean_ms"]["target"], 27.0)
        self.assertEqual(row["metrics"]["frame_time_p99_ms"]["target"], 45.0)

    def test_docs_describe_the_lane_the_labels_and_the_report_only_state(self):
        bench = self._doc("docs/BENCHMARKS.md")
        for needle in (
            "live-gpu-windows",
            "[self-hosted, windows, x64, gpu]",
            "--present-swapchain",
            "--budget-tier 30fps",
            "--require-targets",
            "--report-only",
            "REPORT-ONLY",
            self.REPORT,
            self.FRAME_LOG,
            "#743",
        ):
            self.assertIn(needle, bench)
        testing = self._doc("docs/TESTING.md")
        for needle in (
            "live-gpu-windows",
            "self-hosted",
            "windows",
            "x64",
            "gpu",
            "--present-swapchain",
            "--budget-tier 30fps",
            "--require-targets",
            "--report-only",
            "report-only",
            self.REPORT,
            self.FRAME_LOG,
            "#743",
        ):
            self.assertIn(needle, testing)
        self.assertIn("Issue #743", self._doc("docs/AAA_READINESS.md"))


SCHEMAS_DOC = os.path.join(REPO_ROOT, "docs", "SCHEMAS.md")


def doctor_schema_members():
    """Reads the blackwall.doctor/1 Windows member table from docs/SCHEMAS.md."""
    with open(SCHEMAS_DOC, encoding="utf-8") as handle:
        text = handle.read()
    section = text.split("## 1. `blackwall.doctor/1`", 1)[1]
    section = section.split("### Non-Windows output", 1)[0]
    rows = {}
    for line in section.splitlines():
        if not line.startswith("| `"):
            continue
        cells = [cell.strip() for cell in line.strip().strip("|").split("|")]
        if len(cells) != 3 or cells[1] != "object":
            continue
        rows[cells[0].strip("`")] = tuple(re.findall(r"`([^`]+)`", cells[2]))
    return rows


def minimal_doctor_document():
    document = {"schema": preflight_doctor.DOCTOR_SCHEMA}
    for section, members in preflight_doctor.DOCTOR_SECTION_MEMBERS.items():
        document[section] = {
            member: ([] if member in ("warnings", "errors") else False)
            for member in members
        }
    document["summary"] = {"overall_pass": True, "has_warnings": False, "has_errors": False}
    return document


class TestPreflightDoctor(unittest.TestCase):
    def test_instantiation(self):
        doctor = preflight_doctor.PreflightDoctor()
        self.assertEqual(
            set(doctor.report),
            {"gpu", "agility_sdk", "os_memory", "tdr", "summary"},
        )

    def test_json_output_shape(self):
        result = subprocess.run(
            [sys.executable, os.path.join(TOOLS_DIR, "preflight_doctor.py"), "--json"],
            capture_output=True,
            text=True,
        )
        report = json.loads(result.stdout)
        self.assertEqual(next(iter(report)), "schema")
        self.assertEqual(report["schema"], preflight_doctor.DOCTOR_SCHEMA)
        if platform.system() == "Windows":
            self.assertEqual(
                list(report),
                ["schema", "gpu", "agility_sdk", "os_memory", "tdr", "summary"],
            )
            self.assertIsInstance(report["summary"], dict)
            self.assertIsInstance(report["summary"]["has_warnings"], bool)
            self.assertIsInstance(report["summary"]["has_errors"], bool)
        else:
            self.assertEqual(list(report), ["schema", "error"])
            self.assertEqual(report["error"], preflight_doctor.DOCTOR_NON_WINDOWS_ERROR)

    def test_schema_members_match_native_doctor_schema(self):
        expected = doctor_schema_members()
        self.assertEqual(
            list(expected),
            ["gpu", "agility_sdk", "os_memory", "tdr", "summary"],
        )
        doctor = preflight_doctor.PreflightDoctor()
        doctor.collect_sections()
        document = doctor.build_report_document()
        self.assertEqual(
            list(document),
            ["schema", "gpu", "agility_sdk", "os_memory", "tdr", "summary"],
        )
        for section, members in expected.items():
            self.assertEqual(tuple(document[section]), members, section)
        self.assertIsInstance(document["summary"]["overall_pass"], bool)
        self.assertIsInstance(document["summary"]["has_warnings"], bool)
        self.assertIsInstance(document["summary"]["has_errors"], bool)
        self.assertIs(preflight_doctor.validate_doctor_report(document), document)

    def test_unknown_schema_tag_is_refused_with_named_error(self):
        with self.assertRaises(preflight_doctor.DoctorReportError) as ctx:
            preflight_doctor.parse_doctor_report_json(json.dumps({"schema": "blackwall.doctor/99"}))
        message = str(ctx.exception)
        self.assertIn("doctor report refused", message)
        self.assertIn("unknown schema tag", message)
        self.assertIn("blackwall.doctor/99", message)

    def test_missing_schema_tag_is_refused(self):
        with self.assertRaises(preflight_doctor.DoctorReportError) as ctx:
            preflight_doctor.parse_doctor_report_json(json.dumps({"gpu": {}}))
        self.assertIn("unknown schema tag missing", str(ctx.exception))

    def test_missing_section_member_is_refused(self):
        document = minimal_doctor_document()
        del document["gpu"]["adapter_description"]
        with self.assertRaises(preflight_doctor.DoctorReportError) as ctx:
            preflight_doctor.validate_doctor_report(document)
        self.assertIn("section gpu is missing members adapter_description", str(ctx.exception))

    def test_failed_feature_probe_records_named_error(self):
        errors = []
        self.assertFalse(
            preflight_doctor.interpret_probe_result(0x80004005, "D3D12_FEATURE_SHADER_MODEL", errors)
        )
        self.assertEqual(
            errors,
            ["CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL) failed: HRESULT 0x80004005"],
        )
        self.assertTrue(
            preflight_doctor.interpret_probe_result(0, "D3D12_FEATURE_SHADER_MODEL", errors)
        )
        self.assertEqual(len(errors), 1)

    def test_native_json_cli_refuses_unknown_schema_tag(self):
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(directory, "report.json", json.dumps({"schema": "blackwall.doctor/99"}))
            result = subprocess.run(
                [sys.executable, os.path.join(TOOLS_DIR, "preflight_doctor.py"),
                 "--native-json", path, "--json"],
                capture_output=True,
                text=True,
            )
        self.assertEqual(result.returncode, preflight_doctor.DOCTOR_REFUSED_EXIT)
        self.assertEqual(result.stdout, "")
        self.assertIn("unknown schema tag", result.stderr)

    def test_native_json_cli_accepts_valid_report(self):
        document = minimal_doctor_document()
        with tempfile.TemporaryDirectory() as directory:
            path = make_file(directory, "report.json", json.dumps(document))
            result = subprocess.run(
                [sys.executable, os.path.join(TOOLS_DIR, "preflight_doctor.py"),
                 "--native-json", path, "--json"],
                capture_output=True,
                text=True,
            )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout), document)

    def test_format_bytes(self):
        self.assertEqual(preflight_doctor.format_bytes(0), "0.00 B")
        self.assertEqual(preflight_doctor.format_bytes(1024), "1.00 KiB")
        self.assertEqual(preflight_doctor.format_bytes(1024 * 1024 * 1024), "1.00 GiB")

    def test_shader_model_name(self):
        self.assertEqual(preflight_doctor.shader_model_name(0), "unknown")
        self.assertEqual(preflight_doctor.shader_model_name(0x67), "6.7")

    def test_resource_binding_tier_name(self):
        self.assertEqual(preflight_doctor.resource_binding_tier_name(1), "tier 1")
        self.assertEqual(preflight_doctor.resource_binding_tier_name(3), "tier 3")
        self.assertEqual(preflight_doctor.resource_binding_tier_name(9), "unknown (9)")

    def test_raytracing_tier_name(self):
        self.assertEqual(preflight_doctor.raytracing_tier_name(10), "1.0")
        self.assertEqual(preflight_doctor.raytracing_tier_name(11), "1.1")
        self.assertEqual(preflight_doctor.raytracing_tier_name(99), "unknown (99)")

    def test_mesh_shader_tier_name(self):
        self.assertEqual(preflight_doctor.mesh_shader_tier_name(1), "tier 1")
        self.assertEqual(preflight_doctor.mesh_shader_tier_name(2), "tier 2")
        self.assertEqual(preflight_doctor.mesh_shader_tier_name(5), "unknown (5)")


class TestConformanceFindingsBaseline(unittest.TestCase):
    """Issue #857: the checked-in conformance findings fixture contract."""

    FIXTURES = (
        "baseline.json",
        "run-known.json",
        "run-new-finding.json",
        "run-fixed.json",
        "run-other-adapter.json",
    )
    OUTCOMES = ("pass", "skip", "finding", "fail")

    def load(self, name):
        path = os.path.join(REPO_ROOT, "tests", "fixtures", "conformance", name)
        with open(path, "r", encoding="utf-8") as handle:
            return json.load(handle)

    def test_every_fixture_is_generic_and_follows_the_schema(self):
        for name in self.FIXTURES:
            doc = self.load(name)
            self.assertEqual(list(doc.keys()), ["schema", "adapters"], name)
            self.assertEqual(doc["schema"], "blackwall.conformance-findings/1", name)
            self.assertIsInstance(doc["adapters"], list, name)
            self.assertGreaterEqual(len(doc["adapters"]), 1, name)
            for adapter in doc["adapters"]:
                self.assertEqual(
                    list(adapter.keys()),
                    ["vendor", "device_family_class", "driver_version_class", "cases"],
                    name,
                )
                self.assertRegex(adapter["vendor"], r"^0x[0-9a-f]{4}$", name)
                self.assertTrue(adapter["device_family_class"], name)
                self.assertRegex(
                    adapter["driver_version_class"], r"^(n/a|[0-9]+\.[0-9]+)$", name
                )
                self.assertIsInstance(adapter["cases"], list, name)
                for case in adapter["cases"]:
                    self.assertEqual(list(case.keys()), ["case", "outcome"], name)
                    self.assertIn(case["outcome"], self.OUTCOMES, name)
            text = json.dumps(doc)
            self.assertNotIn("title", text.lower(), name)
            self.assertNotIn("rva", text.lower(), name)

    def test_baseline_records_the_development_host_class_and_findings(self):
        doc = self.load("baseline.json")
        self.assertEqual(len(doc["adapters"]), 3)
        adapter = doc["adapters"][0]
        self.assertEqual(
            (
                adapter["vendor"],
                adapter["device_family_class"],
                adapter["driver_version_class"],
            ),
            ("0x1002", "RDNA 2", "32.0"),
        )
        outcomes = {case["case"]: case["outcome"] for case in adapter["cases"]}
        # Issue #572 fixed lds_atomics and global_atomic, and issue #573 fixed
        # cfg_divergence and wave_reduce_u32 on the discrete adapter, so the
        # baseline records them as passes. Issue #592 added the six
        # driver-miscompile shapes, with driver_signed_zero and
        # driver_nan_compare as findings on this host; trig_preop_f64 is the
        # one lifted finding still open.
        self.assertEqual(
            sorted(name for name, outcome in outcomes.items() if outcome == "finding"),
            [
                "driver_nan_compare",
                "driver_signed_zero",
                "trig_preop_f64",
            ],
        )
        self.assertEqual(outcomes["cfg_divergence"], "pass")
        self.assertEqual(outcomes["wave_reduce_u32"], "pass")
        self.assertEqual(outcomes["descriptor_table"], "skip")
        self.assertEqual(outcomes["driver_fma_contraction"], "pass")
        self.assertEqual(outcomes["driver_i32_signed_div"], "pass")
        self.assertEqual(outcomes["driver_i64_unsigned_div"], "pass")
        self.assertEqual(outcomes["driver_i64_loop_carry"], "pass")
        self.assertEqual(len(adapter["cases"]), 17)
        self.assertNotIn("fail", outcomes.values())
        self.assertEqual(len(doc["adapters"]), 3)
        warp = doc["adapters"][1]
        other = doc["adapters"][2]
        self.assertEqual(
            (other["vendor"], other["device_family_class"], other["driver_version_class"]),
            ("0x1414", "other", "10.0"),
        )
        other_outcomes = {case["case"]: case["outcome"] for case in other["cases"]}
        self.assertEqual(
            other_outcomes,
            {
                "alu_i32": "pass",
                "alu_f32_exact": "pass",
                "i64_alu": "pass",
                "trig_preop_f64": "finding",
                "lds_atomics": "skip",
                "global_atomic": "skip",
                "quad_swizzle": "skip",
                "crosslane_bpermute": "skip",
                "wave_reduce_u32": "skip",
                "cfg_divergence": "skip",
                "descriptor_table": "skip",
                "driver_fma_contraction": "skip",
                "driver_signed_zero": "skip",
                "driver_nan_compare": "skip",
                "driver_i32_signed_div": "skip",
                "driver_i64_unsigned_div": "skip",
                "driver_i64_loop_carry": "skip",
            },
        )
        warp = doc["adapters"][1]
        self.assertEqual(
            (warp["vendor"], warp["device_family_class"], warp["driver_version_class"]),
            ("0x1414", "warp", "10.0"),
        )
        # Issue #565: the wave-free lifted modules pass on WARP, the f64 case
        # reports the same finding the discrete adapter does and the wave-using
        # cases plus the six driver-miscompile shapes from #592 skip on the
        # host wave range.
        warp_outcomes = {case["case"]: case["outcome"] for case in warp["cases"]}
        self.assertEqual(
            warp_outcomes,
            {
                "alu_i32": "pass",
                "alu_f32_exact": "pass",
                "i64_alu": "pass",
                "trig_preop_f64": "finding",
                "lds_atomics": "skip",
                "global_atomic": "skip",
                "quad_swizzle": "skip",
                "crosslane_bpermute": "skip",
                "wave_reduce_u32": "skip",
                "cfg_divergence": "skip",
                "descriptor_table": "skip",
                "driver_fma_contraction": "skip",
                "driver_signed_zero": "skip",
                "driver_nan_compare": "skip",
                "driver_i32_signed_div": "skip",
                "driver_i64_unsigned_div": "skip",
                "driver_i64_loop_carry": "skip",
            },
        )


class TestWerLocalDumpsRunbook(unittest.TestCase):
    """Issue #862: docs/CRASH_EVIDENCE.md documents tools/wer_localdumps.ps1 and its three modes."""

    DOC = os.path.join(REPO_ROOT, "docs", "CRASH_EVIDENCE.md")
    SCRIPT = os.path.join(REPO_ROOT, "tools", "wer_localdumps.ps1")

    @staticmethod
    def _read(path):
        with open(path, "r", encoding="utf-8") as handle:
            return handle.read()

    def _header_usage(self):
        usage = []
        for line in self._read(self.SCRIPT).splitlines():
            stripped = line.strip()
            if stripped.startswith("#") and "tools/wer_localdumps.ps1" in stripped:
                usage.append(re.sub(r"\s+", " ", stripped.lstrip("#").strip()))
        return usage

    def test_runbook_names_the_script_path(self):
        text = self._read(self.DOC)
        self.assertIn("tools/wer_localdumps.ps1", text)

    def test_runbook_carries_the_enable_disable_and_check_modes(self):
        text = self._read(self.DOC)
        doc = re.sub(r"\s+", " ", text)
        usage = self._header_usage()
        self.assertEqual(len(usage), 3, usage)
        self.assertIn("tools/wer_localdumps.ps1 # enable", usage)
        for line in usage:
            self.assertIn(line, doc)
        self.assertIn("-Disable", text)
        self.assertIn("-Check", text)


class TestWorkflowTimeouts(unittest.TestCase):
    """Issue #955: every CI job defines a positive integer timeout-minutes."""

    WORKFLOW = os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml")

    def _load_workflow(self):
        with open(self.WORKFLOW, "r", encoding="utf-8") as handle:
            return yaml.safe_load(handle)

    def test_every_job_defines_positive_integer_timeout_minutes(self):
        workflow = self._load_workflow()
        jobs = workflow["jobs"]
        self.assertIsInstance(jobs, dict)
        for name, job in jobs.items():
            self.assertIsInstance(job, dict, f"job {name!r} is not a mapping")
            self.assertIn("timeout-minutes", job, f"job {name!r} lacks timeout-minutes")
            timeout = job["timeout-minutes"]
            self.assertIsInstance(timeout, int, f"job {name!r} timeout-minutes is not an int")
            self.assertGreater(timeout, 0, f"job {name!r} timeout-minutes is not positive")

    def test_synthetic_job_missing_timeout_minutes_is_rejected(self):
        workflow = self._load_workflow()
        jobs = workflow["jobs"]
        synthetic = dict(jobs)
        synthetic.pop("gates", None)
        synthetic["synthetic-missing-timeout"] = {"runs-on": "ubuntu-latest"}
        for name, job in synthetic.items():
            if name == "synthetic-missing-timeout":
                self.assertNotIn("timeout-minutes", job)
                continue
            self.assertIn("timeout-minutes", job)
            self.assertIsInstance(job["timeout-minutes"], int)
            self.assertGreater(job["timeout-minutes"], 0)


class TestStage4ReportDiffTool(unittest.TestCase):
    """Issue #1116: the cross-build Stage 4 report diff tool and its docs."""

    FIXTURES = os.path.join(REPO_ROOT, "tests", "fixtures", "stage4-report-diff")
    TOOL = os.path.join(TOOLS_DIR, "stage4_report_diff.py")
    DOC = os.path.join(REPO_ROOT, "docs", "BENCHMARKS.md")

    def test_cli_writes_deterministic_json_and_markdown_on_a_fixture_pair(self):
        before = os.path.join(self.FIXTURES, "before.json")
        after = os.path.join(self.FIXTURES, "after-slower-p95.json")
        with tempfile.TemporaryDirectory() as directory:
            json_path = os.path.join(directory, "diff.json")
            markdown_path = os.path.join(directory, "diff.md")
            result = subprocess.run(
                [sys.executable, self.TOOL, "--before", before, "--after", after,
                 "--json", json_path, "--markdown", markdown_path],
                cwd=REPO_ROOT,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                universal_newlines=True,
            )
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            with open(json_path, "r", encoding="utf-8") as handle:
                document = json.load(handle)
            self.assertEqual(document["schema"], "blackwall.stage4-report-diff/1")
            regressed = [row for row in document["rows"] if row["verdict"] == "regressed"]
            self.assertEqual([row["metric"] for row in regressed], ["frame_time_p95_ms"])
            self.assertEqual(regressed[0]["before"], 28)
            self.assertEqual(regressed[0]["after"], 34)
            with open(markdown_path, "r", encoding="utf-8") as handle:
                markdown = handle.read()
            self.assertIn("frame_time_p95_ms", markdown)
            self.assertIn("regressed", markdown)

    def test_docs_benchmarks_documents_the_diff_tool_and_tolerance_table(self):
        with open(self.DOC, "r", encoding="utf-8") as handle:
            text = handle.read()
        self.assertIn("tools/stage4_report_diff.py", text)
        self.assertIn("### 6.9", text)
        self.assertIn("report_diff", text)


class TestStage4ReportDiffCi(unittest.TestCase):
    """Issue #1159: the stage4-bench CI job diffs its report against a retained reference."""

    WORKFLOW = os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml")
    WRAPPER = os.path.join(TOOLS_DIR, "stage4_ci_report_diff.py")
    DOC = os.path.join(REPO_ROOT, "docs", "BENCHMARKS.md")
    FIXTURES = os.path.join(REPO_ROOT, "tests", "fixtures", "stage4")
    REFERENCE = os.path.join(FIXTURES, "reference.json")
    REGRESSED = os.path.join(FIXTURES, "regressed.json")

    def _load_workflow(self):
        with open(self.WORKFLOW, "r", encoding="utf-8") as handle:
            return yaml.safe_load(handle)

    def _steps(self):
        workflow = self._load_workflow()
        return workflow["jobs"]["stage4-bench"]["steps"]

    def _step_by_name(self, name):
        for step in self._steps():
            if step.get("name") == name:
                return step
        self.fail("stage4-bench job has no step named %r" % name)

    def test_workflow_yaml_parses_and_orders_fetch_diff_and_upload(self):
        names = [step.get("name") for step in self._steps()]
        fetch = "Fetch the last successful main bench report reference"
        diff = "Diff the Stage 4 bench report against the retained reference"
        upload = "Keep the bench report diff"
        self.assertIn(fetch, names)
        self.assertIn(diff, names)
        self.assertIn(upload, names)
        retry = "Run the Stage 4 frame loop at the 30 fps tier and gate (up to 3 attempts)"
        self.assertLess(names.index(retry), names.index(fetch))
        self.assertLess(names.index(fetch), names.index(diff))
        self.assertLess(names.index(diff), names.index(upload))

    def test_fetch_step_downloads_the_last_successful_main_bench_report(self):
        step = self._step_by_name("Fetch the last successful main bench report reference")
        run = step["run"]
        self.assertEqual(step["shell"], "bash")
        self.assertTrue(step.get("continue-on-error"))
        self.assertIn("gh run list", run)
        self.assertIn("--workflow ci.yml", run)
        self.assertIn("--branch main", run)
        self.assertIn("--status success", run)
        self.assertIn("gh run download", run)
        self.assertIn("--name stage4-bench-report", run)
        self.assertIn("--dir stage4-reference", run)
        self.assertIn("GH_TOKEN", step["env"])

    def test_diff_step_runs_the_wrapper_with_json_and_markdown(self):
        step = self._step_by_name("Diff the Stage 4 bench report against the retained reference")
        run = step["run"]
        self.assertIn("tools/stage4_ci_report_diff.py", run)
        self.assertIn("--after stage4-bench.json", run)
        self.assertIn("--reference stage4-reference/stage4-bench.json", run)
        self.assertIn("--fallback tests/fixtures/stage4/reference.json", run)
        self.assertIn("--min-tolerance-pct 90", run)
        self.assertIn("--json stage4-bench-diff.json", run)
        self.assertIn("--markdown stage4-bench-diff.md", run)
        condition = step["if"]
        self.assertIn("!cancelled()", condition)
        self.assertIn("hashFiles('stage4-bench.json') != ''", condition)

    def test_upload_step_keeps_both_diff_files(self):
        step = self._step_by_name("Keep the bench report diff")
        self.assertEqual(step["with"]["name"], "stage4-bench-diff")
        self.assertIn("stage4-bench-diff.json", step["with"]["path"])
        self.assertIn("stage4-bench-diff.md", step["with"]["path"])
        self.assertIn("always()", step["if"])

    def _run_wrapper(self, args):
        return subprocess.run(
            [sys.executable, self.WRAPPER] + args,
            cwd=REPO_ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            universal_newlines=True,
        )

    def test_identical_pair_exits_zero_and_writes_the_diff_pair(self):
        with tempfile.TemporaryDirectory() as directory:
            json_path = os.path.join(directory, "diff.json")
            markdown_path = os.path.join(directory, "diff.md")
            result = self._run_wrapper([
                "--after", self.REFERENCE,
                "--reference", self.REFERENCE,
                "--json", json_path,
                "--markdown", markdown_path,
            ])
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            with open(json_path, "r", encoding="utf-8") as handle:
                document = json.load(handle)
            self.assertEqual(document["counts"]["regressed"], 0)
            with open(markdown_path, "r", encoding="utf-8") as handle:
                self.assertIn("regressed=0", handle.read())

    def test_regressed_pair_fails_the_step(self):
        with tempfile.TemporaryDirectory() as directory:
            json_path = os.path.join(directory, "diff.json")
            markdown_path = os.path.join(directory, "diff.md")
            result = self._run_wrapper([
                "--after", self.REGRESSED,
                "--reference", self.REFERENCE,
                "--min-tolerance-pct", "90",
                "--json", json_path,
                "--markdown", markdown_path,
            ])
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("FAIL", result.stdout)
            with open(json_path, "r", encoding="utf-8") as handle:
                document = json.load(handle)
            self.assertGreater(document["counts"]["regressed"], 0)
            with open(markdown_path, "r", encoding="utf-8") as handle:
                self.assertIn("regressed", handle.read())

    def test_ci_tolerance_floor_absorbs_the_shared_runner_noise_band(self):
        fixtures = os.path.join(REPO_ROOT, "tests", "fixtures", "stage4-report-diff")
        before = os.path.join(fixtures, "before.json")
        after = os.path.join(fixtures, "after-slower-p95.json")
        with tempfile.TemporaryDirectory() as directory:
            json_path = os.path.join(directory, "diff.json")
            strict = self._run_wrapper([
                "--after", after,
                "--reference", before,
                "--json", json_path,
            ])
            self.assertEqual(strict.returncode, 1, strict.stdout + strict.stderr)
            relaxed = self._run_wrapper([
                "--after", after,
                "--reference", before,
                "--min-tolerance-pct", "90",
                "--json", json_path,
            ])
            self.assertEqual(relaxed.returncode, 0, relaxed.stdout + relaxed.stderr)
            with open(json_path, "r", encoding="utf-8") as handle:
                document = json.load(handle)
            self.assertEqual(document["counts"]["regressed"], 0)
            self.assertEqual(document["rows"][0]["tolerance_pct"], 90.0)

    def test_fallback_fixture_is_used_when_the_fetched_reference_is_absent(self):
        with tempfile.TemporaryDirectory() as directory:
            json_path = os.path.join(directory, "diff.json")
            missing = os.path.join(directory, "missing-artifact.json")
            result = self._run_wrapper([
                "--after", self.REFERENCE,
                "--reference", missing,
                "--fallback", self.REFERENCE,
                "--json", json_path,
            ])
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("fallback report", result.stdout)
            self.assertTrue(os.path.isfile(json_path))

    def test_no_retained_reference_prints_one_named_skip_line(self):
        with tempfile.TemporaryDirectory() as directory:
            json_path = os.path.join(directory, "diff.json")
            markdown_path = os.path.join(directory, "diff.md")
            missing = os.path.join(directory, "missing.json")
            result = self._run_wrapper([
                "--after", self.REFERENCE,
                "--reference", missing,
                "--fallback", os.path.join(directory, "no-fallback.json"),
                "--json", json_path,
                "--markdown", markdown_path,
            ])
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            lines = [line for line in result.stdout.splitlines() if line.strip()]
            self.assertEqual(lines, [stage4_ci_report_diff.SKIP_LINE])
            self.assertIn("SKIP - no retained reference report", result.stdout)
            self.assertFalse(os.path.exists(json_path))
            self.assertFalse(os.path.exists(markdown_path))

    def test_docs_benchmarks_documents_the_ci_diff_and_reference_retention(self):
        with open(self.DOC, "r", encoding="utf-8") as handle:
            text = handle.read()
        self.assertIn("tools/stage4_ci_report_diff.py", text)
        self.assertIn("stage4-bench-diff", text)
        self.assertIn("--min-tolerance-pct", text)
        self.assertIn("retention", text.lower())


if __name__ == "__main__":
    unittest.main()
