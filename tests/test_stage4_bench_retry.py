#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/stage4_bench_retry.py (Issue #887).

Standard library only: unittest, tempfile and a fake command runner. No tracked
file is mutated. One CLI test runs the real subprocess path through a short
Python child process.
"""

import os
import sys
import tempfile
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(REPO_ROOT, "tools")
sys.path.insert(0, TOOLS_DIR)

import stage4_bench_retry  # noqa: E402


class FakeResult(object):
    def __init__(self, returncode, stdout=""):
        self.returncode = returncode
        self.stdout = stdout


class FakeRunner(object):
    """Return scripted results in call order and record every command."""

    def __init__(self, results):
        self.results = list(results)
        self.commands = []

    def __call__(self, argv, **kwargs):
        self.commands.append(list(argv))
        if not self.results:
            raise AssertionError("runner called more times than scripted")
        result = self.results.pop(0)
        if isinstance(result, Exception):
            raise result
        return result


GATE_FAIL_OUTPUT = (
    "Stage 4 performance gate for title 'blackwall-synthetic'\n"
    "  frame_time_mean_ms: value=20 target=27 tolerance=50% status=ok delta=-7 ms (-26%)\n"
    "  frame_time_p99_ms: value=103.448 target=45 tolerance=75% status=REGRESSED delta=+58.448 ms (+130%)\n"
    "stage4-perf-gate: FAIL - a gate rule failed (regression, cache counts or budget tier)\n"
)

GATE_FAIL_SECOND_OUTPUT = (
    "Stage 4 performance gate for title 'blackwall-synthetic'\n"
    "  frame_time_mean_ms: value=19 target=27 tolerance=50% status=ok delta=-8 ms (-30%)\n"
    "  frame_time_p99_ms: value=15.1 target=45 tolerance=75% status=ok delta=-29.9 ms (-66%)\n"
    "stage4-perf-gate: PASS - no regression beyond documented tolerances\n"
)


def quiet_echo(_line):
    pass


class TestCommandParsing(unittest.TestCase):
    def test_tokenize_splits_plain_command(self):
        self.assertEqual(
            stage4_bench_retry.tokenize("python tools/gate.py --report a.json", "gate"),
            ["python", "tools/gate.py", "--report", "a.json"],
        )

    def test_tokenize_keeps_quoted_token(self):
        self.assertEqual(
            stage4_bench_retry.tokenize('tool --name "two words"', "bench"),
            ["tool", "--name", "two words"],
        )

    def test_tokenize_refuses_empty_command(self):
        with self.assertRaises(stage4_bench_retry.RetryUsageError):
            stage4_bench_retry.tokenize("   ", "bench")

    def test_tokenize_refuses_unbalanced_quote(self):
        with self.assertRaises(stage4_bench_retry.RetryUsageError):
            stage4_bench_retry.tokenize('tool "unterminated', "bench")

    def test_attempts_bounds(self):
        self.assertEqual(stage4_bench_retry.validate_attempts(1), 1)
        self.assertEqual(stage4_bench_retry.validate_attempts(3), 3)
        for bad in (0, 4, -1):
            with self.assertRaises(stage4_bench_retry.RetryUsageError):
                stage4_bench_retry.validate_attempts(bad)


class TestFailingLineExtraction(unittest.TestCase):
    def test_extracts_regressed_metric_and_final_verdict(self):
        failing = stage4_bench_retry.extract_failing_lines(GATE_FAIL_OUTPUT)
        self.assertEqual(len(failing), 2)
        self.assertIn("frame_time_p99_ms", failing[0])
        self.assertIn("status=REGRESSED", failing[0])
        self.assertIn("stage4-perf-gate: FAIL", failing[1])

    def test_extracts_failed_cache_and_error_lines(self):
        output = (
            "  cache: mode=warm declared=warm hits=0 misses=60 entries=1 status=FAILED\n"
            "stage4-perf-gate: NO-HOST-CLASS: no row matched\n"
            "stage4-perf-gate: ERROR: malformed report\n"
        )
        failing = stage4_bench_retry.extract_failing_lines(output)
        self.assertEqual(len(failing), 3)

    def test_passing_output_has_no_failing_lines(self):
        self.assertEqual(
            stage4_bench_retry.extract_failing_lines(GATE_FAIL_SECOND_OUTPUT), []
        )


class TestRetryLoop(unittest.TestCase):
    def test_first_attempt_pass_runs_bench_and_gate_once(self):
        runner = FakeRunner([FakeResult(0, "bench ok"), FakeResult(0, GATE_FAIL_SECOND_OUTPUT)])
        passed, code, records = stage4_bench_retry.run_with_retries(
            ["bench.exe"], ["gate.py"], attempts=3,
            report="stage4-bench.json", runner=runner, echo=quiet_echo,
        )
        self.assertTrue(passed)
        self.assertEqual(code, 0)
        self.assertEqual(len(records), 1)
        self.assertEqual(records[0]["verdict"], "accepted")
        self.assertEqual(len(runner.commands), 2)

    def test_jitter_then_pass_accepts_second_attempt(self):
        runner = FakeRunner([
            FakeResult(0, "bench ok"),
            FakeResult(1, GATE_FAIL_OUTPUT),
            FakeResult(0, "bench ok"),
            FakeResult(0, GATE_FAIL_SECOND_OUTPUT),
        ])
        lines = []
        passed, code, records = stage4_bench_retry.run_with_retries(
            ["bench.exe"], ["gate.py"], attempts=3,
            report="stage4-bench.json", runner=runner, echo=lines.append,
        )
        self.assertTrue(passed)
        self.assertEqual(code, 0)
        self.assertEqual(len(records), 2)
        self.assertEqual(records[0]["verdict"], "gate-failed")
        self.assertEqual(records[0]["gate_exit"], 1)
        self.assertTrue(any("status=REGRESSED" in line for line in records[0]["failing"]))
        self.assertEqual(records[1]["verdict"], "accepted")
        # The bench is rerun for the second attempt, so four commands run.
        self.assertEqual(len(runner.commands), 4)
        self.assertEqual(runner.commands[2], ["bench.exe"])
        self.assertTrue(any("PASS on attempt 2/3" in line for line in lines))
        self.assertTrue(any("attempt 1/3 report=stage4-bench.json" in line for line in lines))

    def test_all_attempts_fail_reports_last_exit_code(self):
        runner = FakeRunner([
            FakeResult(0, "bench ok"),
            FakeResult(1, GATE_FAIL_OUTPUT),
            FakeResult(0, "bench ok"),
            FakeResult(1, GATE_FAIL_OUTPUT),
            FakeResult(0, "bench ok"),
            FakeResult(1, GATE_FAIL_OUTPUT),
        ])
        passed, code, records = stage4_bench_retry.run_with_retries(
            ["bench.exe"], ["gate.py"], attempts=3,
            report="stage4-bench-cold.json", runner=runner, echo=quiet_echo,
        )
        self.assertFalse(passed)
        self.assertEqual(code, 1)
        self.assertEqual(len(records), 3)
        self.assertEqual(runner.results, [])
        self.assertEqual([r["attempt"] for r in records], [1, 2, 3])

    def test_no_host_class_exit_is_quoted_and_propagated(self):
        output = "stage4-perf-gate: NO-HOST-CLASS: no class matched\n"
        runner = FakeRunner([FakeResult(0, "bench ok"), FakeResult(3, output)])
        passed, code, records = stage4_bench_retry.run_with_retries(
            ["bench.exe"], ["gate.py"], attempts=1,
            report="stage4-bench.json", runner=runner, echo=quiet_echo,
        )
        self.assertFalse(passed)
        self.assertEqual(code, 3)
        self.assertEqual(records[0]["gate_exit"], 3)

    def test_bench_failure_counts_as_a_failed_attempt_and_retries(self):
        runner = FakeRunner([
            FakeResult(2, "bench failed"),
            FakeResult(0, "bench ok"),
            FakeResult(0, GATE_FAIL_SECOND_OUTPUT),
        ])
        passed, code, records = stage4_bench_retry.run_with_retries(
            ["bench.exe"], ["gate.py"], attempts=3,
            report="stage4-bench-30fps.json", runner=runner, echo=quiet_echo,
        )
        self.assertTrue(passed)
        self.assertEqual(code, 0)
        self.assertEqual(len(records), 2)
        self.assertEqual(records[0]["verdict"], "bench-failed")
        self.assertEqual(records[0]["bench_exit"], 2)
        self.assertEqual(records[1]["verdict"], "accepted")

    def test_missing_bench_executable_is_a_failed_attempt(self):
        runner = FakeRunner([
            OSError("not found"),
            FakeResult(0, "bench ok"),
            FakeResult(0, GATE_FAIL_SECOND_OUTPUT),
        ])
        passed, code, records = stage4_bench_retry.run_with_retries(
            ["missing.exe"], ["gate.py"], attempts=3,
            report="stage4-bench.json", runner=runner, echo=quiet_echo,
        )
        self.assertTrue(passed)
        self.assertEqual(code, 0)
        self.assertEqual(records[0]["verdict"], "bench-failed")
        self.assertIn("error", records[0])

    def test_all_bench_failures_exit_one(self):
        runner = FakeRunner([FakeResult(5, "boom")])
        passed, code, records = stage4_bench_retry.run_with_retries(
            ["bench.exe"], ["gate.py"], attempts=1,
            report="stage4-bench.json", runner=runner, echo=quiet_echo,
        )
        self.assertFalse(passed)
        self.assertEqual(code, 1)
        self.assertEqual(records[0]["verdict"], "bench-failed")

    def test_attempts_above_three_are_refused(self):
        runner = FakeRunner([])
        with self.assertRaises(stage4_bench_retry.RetryUsageError):
            stage4_bench_retry.run_with_retries(
                ["bench.exe"], ["gate.py"], attempts=4, runner=runner, echo=quiet_echo,
            )
        self.assertEqual(runner.commands, [])


class TestCommandLine(unittest.TestCase):
    def test_main_refuses_out_of_range_attempts(self):
        code = stage4_bench_retry.main([
            "--attempts", "4", "--bench", "bench.exe", "--gate", "gate.py",
        ])
        self.assertEqual(code, 2)

    def test_main_refuses_empty_command(self):
        code = stage4_bench_retry.main([
            "--attempts", "2", "--bench", "", "--gate", "gate.py",
        ])
        self.assertEqual(code, 2)

    def test_main_real_subprocess_retries_until_pass(self):
        # A bench child writes the report and bumps a counter file; a gate child
        # fails on the first attempt and passes on the second. The report left on
        # disk must be the accepted (second) attempt's.
        with tempfile.TemporaryDirectory() as directory:
            report = os.path.join(directory, "stage4-bench.json")
            counter = os.path.join(directory, "attempts.txt")
            bench_code = (
                "import sys\n"
                "report, counter = sys.argv[1], sys.argv[2]\n"
                "try:\n"
                "    n = int(open(counter).read())\n"
                "except OSError:\n"
                "    n = 0\n"
                "n += 1\n"
                "open(counter, 'w').write(str(n))\n"
                "open(report, 'w').write('{\"attempt\": %d}' % n)\n"
                "print('bench attempt', n)\n"
            )
            gate_code = (
                "import json, sys\n"
                "data = json.load(open(sys.argv[1]))\n"
                "if data['attempt'] < 2:\n"
                "    print('frame_time_p99_ms: value=103.448 target=45 status=REGRESSED')\n"
                "    print('stage4-perf-gate: FAIL - a gate rule failed')\n"
                "    sys.exit(1)\n"
                "print('stage4-perf-gate: PASS')\n"
            )
            bench_script = os.path.join(directory, "bench_child.py")
            gate_script = os.path.join(directory, "gate_child.py")
            with open(bench_script, "w", encoding="utf-8") as handle:
                handle.write(bench_code)
            with open(gate_script, "w", encoding="utf-8") as handle:
                handle.write(gate_code)
            bench = "%s %s %s %s" % (
                sys.executable.replace("\\", "/"),
                bench_script.replace("\\", "/"),
                report.replace("\\", "/"),
                counter.replace("\\", "/"),
            )
            gate = "%s %s %s" % (
                sys.executable.replace("\\", "/"),
                gate_script.replace("\\", "/"),
                report.replace("\\", "/"),
            )
            code = stage4_bench_retry.main([
                "--attempts", "3", "--report", report.replace("\\", "/"),
                "--bench", bench, "--gate", gate,
            ])
            self.assertEqual(code, 0)
            with open(counter, "r", encoding="utf-8") as handle:
                self.assertEqual(handle.read().strip(), "2")
            with open(report, "r", encoding="utf-8") as handle:
                self.assertEqual(handle.read(), '{"attempt": 2}')


if __name__ == "__main__":
    unittest.main()
