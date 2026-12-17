#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for the G6 CTest label-contract gate (Issue #570).

Standard library only: unittest and contextlib. No tracked file is mutated.
"""

import contextlib
import io
import os
import sys
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(REPO_ROOT, "tools")
sys.path.insert(0, TOOLS_DIR)

import check_gates  # noqa: E402
import check_test_labels  # noqa: E402


def managed_cmake(body):
    """Wrap a CMake test body with the default-label helper the repo uses."""
    return (
        "function(blackwall_add_test name src)\n"
        "    add_test(NAME ${name} COMMAND ${name})\n"
        '    set_tests_properties(${name} PROPERTIES LABELS "win32;gpu")\n'
        "endfunction()\n" + body
    )


class TestLabelContract(unittest.TestCase):
    def assert_only(self, failures, fragment):
        self.assertTrue(
            any(fragment in failure for failure in failures),
            "expected %r in %r" % (fragment, failures),
        )

    def test_real_tree_passes(self):
        path = os.path.join(REPO_ROOT, "CMakeLists.txt")
        with open(path, "r", encoding="utf-8") as handle:
            text = handle.read()
        facts = check_gates.generate_status.read_tracker()
        failures, counts = check_test_labels.audit(
            text, expected_windows=facts.tests_total
        )
        self.assertEqual(failures, [])
        self.assertEqual(counts["win32"], facts.tests_total)
        self.assertEqual(counts["targets"], counts["win32"] + counts["linux-safe"])
        self.assertEqual(counts["targets"], counts["cpu"] + counts["gpu"])
        self.assertGreaterEqual(counts["linux-safe"], 8)
        self.assertGreaterEqual(counts["vulkan"], 9)

    def test_literal_add_test_without_labels_fails(self):
        text = managed_cmake('add_test(NAME test_bare COMMAND test_bare)\n')
        failures, _ = check_test_labels.audit(text)
        self.assert_only(failures, "managed target 'test_bare' has no contract label")

    def test_literal_add_test_labeled_passes(self):
        text = managed_cmake(
            "add_test(NAME test_boot COMMAND runner)\n"
            'set_tests_properties(test_boot PROPERTIES LABELS "win32;gpu")\n'
        )
        failures, counts = check_test_labels.audit(text)
        self.assertEqual(failures, [])
        self.assertEqual(counts["win32"], 1)

    def test_unknown_label_fails(self):
        text = managed_cmake(
            "blackwall_add_test(test_x tests/test_x.cpp)\n"
            'set_tests_properties(test_x PROPERTIES LABELS "win32;fast")\n'
        )
        failures, _ = check_test_labels.audit(text)
        self.assert_only(failures, "label(s) outside the contract: fast")

    def test_both_lanes_fail(self):
        text = managed_cmake(
            "blackwall_add_test(test_x tests/test_x.cpp)\n"
            'set_tests_properties(test_x PROPERTIES LABELS "win32;cpu;gpu")\n'
        )
        failures, _ = check_test_labels.audit(text)
        self.assert_only(failures, "carries both lane labels")

    def test_missing_lane_fails(self):
        text = managed_cmake(
            "add_test(NAME test_host COMMAND test_host)\n"
            'set_tests_properties(test_host PROPERTIES LABELS "linux-safe")\n'
        )
        failures, _ = check_test_labels.audit(text)
        self.assert_only(failures, "has no lane label")

    def test_both_platforms_fail(self):
        text = managed_cmake(
            "add_test(NAME test_host COMMAND test_host)\n"
            'set_tests_properties(test_host PROPERTIES LABELS "win32;linux-safe;cpu")\n'
        )
        failures, _ = check_test_labels.audit(text)
        self.assert_only(failures, "carries both platform labels")

    def test_labels_on_unknown_target_fail(self):
        text = managed_cmake(
            'set_tests_properties(test_ghost PROPERTIES LABELS "win32;cpu")\n'
        )
        failures, _ = check_test_labels.audit(text)
        self.assert_only(failures, "labels are assigned to unknown target 'test_ghost'")

    def test_baseline_count_mismatch_fails(self):
        text = managed_cmake("blackwall_add_test(test_x tests/test_x.cpp)\n")
        failures, counts = check_test_labels.audit(text, expected_windows=42)
        self.assertEqual(counts["win32"], 1)
        self.assert_only(failures, "the CTest baseline in docs/TIER3_PROGRESS.md is 42")

    def test_multiline_labels_are_parsed(self):
        text = managed_cmake(
            "blackwall_add_test(test_a tests/test_a.cpp)\n"
            "blackwall_add_test(test_b tests/test_b.cpp)\n"
            "set_tests_properties(\n"
            "    test_a\n"
            "    test_b\n"
            '    PROPERTIES LABELS "win32;cpu"\n'
            ")\n"
        )
        failures, counts = check_test_labels.audit(text)
        self.assertEqual(failures, [])
        self.assertEqual(counts["cpu"], 2)
        self.assertEqual(counts["gpu"], 0)

    def test_comments_are_ignored(self):
        text = managed_cmake(
            "# blackwall_add_test(test_commented tests/test_c.cpp)\n"
            "blackwall_add_test(test_real tests/test_real.cpp)\n"
        )
        failures, counts = check_test_labels.audit(text)
        self.assertEqual(failures, [])
        self.assertEqual(counts["targets"], 1)


class TestGateG6(unittest.TestCase):
    def test_gate_registered_and_selectable(self):
        self.assertIn("G6", check_gates.GATE_IDS)
        output = io.StringIO()
        previous = os.getcwd()
        os.chdir(REPO_ROOT)
        try:
            with contextlib.redirect_stdout(output):
                code = check_gates.main(["G6"])
        finally:
            os.chdir(previous)
        self.assertEqual(code, 0, output.getvalue())
        self.assertIn("G6 (test labels): PASS", output.getvalue())
        self.assertNotIn("G1", output.getvalue())


if __name__ == "__main__":
    unittest.main()
