#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/check_gates.py, tools/generate_status.py and tools/preflight_doctor.py (Issue #463).

Standard library only: unittest + tempfile. No tracked files are mutated.
"""

import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(REPO_ROOT, "tools")
sys.path.insert(0, TOOLS_DIR)

import check_gates  # noqa: E402
import generate_status  # noqa: E402
import preflight_doctor  # noqa: E402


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
    )

    def test_skip_return_code_registered_for_every_test_that_can_skip(self):
        with open(os.path.join(REPO_ROOT, "CMakeLists.txt"), "r", encoding="utf-8") as handle:
            text = handle.read()
        match = re.search(
            r"set_tests_properties\(([^)]*?)PROPERTIES\s+SKIP_RETURN_CODE\s+77\s*\)",
            text,
            re.DOTALL,
        )
        self.assertIsNotNone(match)
        for name in self.SKIP_TESTS:
            self.assertIn(name, match.group(1).split())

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
        line = "**Test Baseline:** **214/214** CTest tests passing (`100%` with `BLACKWALL_PREFER_WARP=1`)"
        failures = self._failures("docs/AAA_READINESS.md", line)
        self.assertEqual(len(failures), 1)
        self.assertIn("docs/AAA_READINESS.md:4", failures[0])
        self.assertIn("214/214", failures[0])
        self.assertIn("215/215", failures[0])

    def test_stale_tier3_merged_tree_baseline_fails(self):
        line = (
            "Branch: `main` at `56d289fd`; so the merged tree baseline is "
            "214/214;"
        )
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
            "215/215 "
            + stale
            + ";"
        )
        failures = self._failures("docs/TIER3_PROGRESS.md", line)
        self.assertEqual(len(failures), 1)
        self.assertIn("current-state target profile", failures[0])
        self.assertIn("222/214", failures[0])
        self.assertIn("223/215", failures[0])

    def test_stale_base_branch_profile_fails(self):
        line = (
            "**Base Branch:** `main` at `56d289fd` (214 Windows CTest targets and "
            "222 managed targets);"
        )
        failures = self._failures("docs/AAA_READINESS.md", line)
        self.assertEqual(len(failures), 1)
        self.assertIn("214 Windows CTest targets and 222 managed targets", failures[0])
        self.assertIn("215 and 223", failures[0])

    def test_current_docs_current_state_figures_pass(self):
        with open(os.path.join(REPO_ROOT, "CMakeLists.txt"), "r", encoding="utf-8") as handle:
            cmake_text = handle.read()
        profile = check_gates.expected_target_profile(cmake_text)
        facts = generate_status.read_tracker()
        self.assertEqual(profile["windows"], profile["helper"] + profile["literal"])
        self.assertEqual(profile["windows"], facts.tests_total)
        for rel in (
            "docs/AAA_READINESS.md",
            "docs/TIER3_PROGRESS.md",
            "docs/HANDOFF.md",
            "docs/TESTING.md",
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
        self.assertIn("gpu", report)
        self.assertIn("agility_sdk", report)
        self.assertIn("os_memory", report)
        self.assertIn("tdr", report)
        self.assertIn("summary", report)
        self.assertIsInstance(report["summary"], dict)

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


if __name__ == "__main__":
    unittest.main()
