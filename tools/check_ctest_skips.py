#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""check_ctest_skips.py - the Windows CTest skip budget and duration evidence (issue #858).

Parses one or more Windows CTest logs (the build tree's
`Testing/Temporary/LastTest.log` format) and compares the whole-test skips the
`[blackwall-skip] test=<name> reason=<reason>` lines report against
EXPECTED_SKIPS, the documented list of tests that skip on the shared Windows
runner and why. Each expected reason is matched as a normalised substring of
the reported reason. Partial skips recorded with
`[blackwall-skip-summary] test=<name> ran=N skipped=M` are parsed beside the
whole-test skips and carried in the report. An unexpected skip, a missing
known skip, a changed skip reason, or a malformed, empty or unreadable log is
a failure, never a silent pass.

With --partial (one label set only, for example the repeat sweep) a missing
known skip is still reported but does not fail; an unexpected skip always
fails. Exit status is 0 when the log matches the expected map and 1 otherwise.

The same pass collects each test's duration from the log's
`Test time = <seconds> sec` line, prints the slowest tests, and with
--duration-baseline flags any test that grew past DURATION_FACTOR times its
baseline and at least DURATION_MIN_SECONDS; a flagged duration is printed and
recorded in the summary and does not fail the skip budget.

Standard library only. It reads the logs named on the command line and writes
only the --report and --durations paths it is given.

    python tools/check_ctest_skips.py --log ctest-cpu.log --log ctest-gpu.log \
        --report ctest-skip-report.json --durations ctest-durations.json
"""

import argparse
import json
import os
import re
import sys

sys.dont_write_bytecode = True

# The shared Windows runner runs the default BLACKWALL_PREFER_WARP=1 suite:
# these whole-test skips are expected there, and no other target may skip. The
# value is the reason fragment the skip line must carry. Issue #565: WARP now
# compiles the wave-free lifted containers, so test_rdna2_gpu_conformance runs
# its live half on the shared runner (three passes, the trig_preop_f64 finding
# and the wave-range skips, recorded as a partial-skip summary) instead of
# whole-test skipping with "no adapter ran a live dispatch"; that whole-test
# skip is still what a host with no adapter that runs a dispatch reports.
# Issue #1023: test_d3d12_pipeline_library now inspects the lifted module's
# declared wave range, so its wave-free COM compute module runs on WARP and it
# no longer whole-test skips there. Issue #1071: the informal return-0 skips
# now return the CTest skip code 77 through tests/skip_report.h, so the shared
# runner's no-device and no-WCT-cycle skips are expected entries here.
# docs/TESTING.md states the same list and the rule for changing it.
EXPECTED_SKIPS = {
    "test_bcpack_gpu": "software adapter (WARP)",
    "test_vulkan_backend": "vkCreateInstance failed",
    "test_f73_watchdog": "this host's WCT answers no cycles",
    "test_rdna2_ref_oracle": "no adapter ran a dispatch on this host",
}

SKIP_REPORT_SCHEMA = "blackwall.ctest-skip-report/1"
DURATION_SUMMARY_SCHEMA = "blackwall.ctest-duration-summary/1"

DURATION_FACTOR = 3.0
DURATION_MIN_SECONDS = 5.0
SLOWEST_COUNT = 10
DEFAULT_LOG = os.path.join("build", "Testing", "Temporary", "LastTest.log")

TEST_BLOCK_HEADING = re.compile(r"^\d+/\d+ Testing: (\S+)\s*$", re.MULTILINE)
TEST_TIME = re.compile(r"^Test time =\s+([0-9]+(?:\.[0-9]+)?)\s+sec\s*$", re.MULTILINE)
SKIP_LINE = re.compile(r"^\[blackwall-skip\]\s+test=(\S+)\s+reason=(.+)$")
SUMMARY_LINE = re.compile(
    r"^\[blackwall-skip-summary\]\s+test=(\S+)\s+ran=(\d+)\s+skipped=(\d+)\s*$"
)
SKIP_PREFIX = "[blackwall-skip] "
SUMMARY_PREFIX = "[blackwall-skip-summary] "
PART_PREFIX = "[blackwall-skip-part] "


def normalize_reason(text):
    return " ".join(text.split())


def parse_log(text, log_name="log"):
    """Parse one CTest log into blocks, skips, summaries and durations."""
    result = {"blocks": [], "skips": [], "summaries": [], "skip_parts": 0,
              "durations": {}, "failures": []}
    if text is None:
        result["failures"].append("log file missing or unreadable: %s" % log_name)
        return result
    if not text.strip():
        result["failures"].append("log is empty: %s" % log_name)
        return result
    headings = list(TEST_BLOCK_HEADING.finditer(text))
    if not headings:
        result["failures"].append("malformed CTest log (no test blocks): %s" % log_name)
        return result
    for index, heading in enumerate(headings):
        name = heading.group(1)
        end = headings[index + 1].start() if index + 1 < len(headings) else len(text)
        block = text[heading.end():end]
        result["blocks"].append(name)
        for raw in block.splitlines():
            line = raw.rstrip()
            if line.startswith(SKIP_PREFIX):
                match = SKIP_LINE.match(line)
                if match is None or not match.group(2).strip():
                    result["failures"].append(
                        "malformed skip marker in %s for block %s: %s"
                        % (log_name, name, line))
                    continue
                test, reason = match.group(1), match.group(2).strip()
                if test != name:
                    result["failures"].append(
                        "skip marker names %s inside the block of %s in %s"
                        % (test, name, log_name))
                result["skips"].append({"test": test, "reason": reason, "log": log_name})
            elif line.startswith(SUMMARY_PREFIX):
                match = SUMMARY_LINE.match(line)
                if match is None:
                    result["failures"].append(
                        "malformed skip summary in %s for block %s: %s"
                        % (log_name, name, line))
                    continue
                result["summaries"].append(
                    {"test": match.group(1), "ran": int(match.group(2)),
                     "skipped": int(match.group(3)), "log": log_name})
            elif line.startswith(PART_PREFIX):
                result["skip_parts"] += 1
        times = TEST_TIME.findall(block)
        if times:
            result["durations"][name] = float(times[-1])
    return result


def build_duration_summary(durations, baseline=None, baseline_name=None,
                           factor=DURATION_FACTOR, floor=DURATION_MIN_SECONDS):
    """Slowest tests and the baseline factor flags of the collected durations."""
    ordered = sorted(durations.items(), key=lambda item: (-item[1], item[0]))
    regressions = []
    if baseline is not None:
        for test in sorted(durations):
            if test not in baseline:
                continue
            seconds, base = durations[test], baseline[test]
            if seconds > base * factor and seconds - base >= floor:
                regressions.append({
                    "test": test, "seconds": round(seconds, 3),
                    "baseline_seconds": round(base, 3),
                    "ratio": round(seconds / base, 2) if base > 0 else None,
                })
    return {
        "schema": DURATION_SUMMARY_SCHEMA,
        "factor": factor, "floor_seconds": floor, "count": len(durations),
        "tests": {name: round(durations[name], 3) for name in sorted(durations)},
        "slowest": [{"test": name, "seconds": round(seconds, 3)}
                    for name, seconds in ordered[:SLOWEST_COUNT]],
        "baseline": baseline_name, "regressions": regressions,
    }


def check(logs, expected=None, partial=False, baseline=None, baseline_name=None,
          factor=DURATION_FACTOR, floor=DURATION_MIN_SECONDS):
    """Check (log_name, text) pairs; return (skip report, duration summary)."""
    expected = EXPECTED_SKIPS if expected is None else expected
    failures, skips, summaries, durations = [], [], [], {}
    blocks = skip_parts = 0
    for log_name, text in logs:
        parsed = parse_log(text, log_name)
        failures.extend(parsed["failures"])
        blocks += len(parsed["blocks"])
        skip_parts += parsed["skip_parts"]
        skips.extend(parsed["skips"])
        summaries.extend(parsed["summaries"])
        durations.update(parsed["durations"])

    found = {}
    for entry in skips:
        test = entry["test"]
        if test in found:
            if normalize_reason(found[test]["reason"]) != normalize_reason(entry["reason"]):
                failures.append("conflicting skip reasons for %s: '%s' and '%s'"
                                % (test, found[test]["reason"], entry["reason"]))
            continue
        found[test] = entry

    unexpected, missing, mismatches = [], [], []
    for test in sorted(found):
        entry = found[test]
        if test not in expected:
            unexpected.append({"test": test, "reason": entry["reason"]})
            failures.append("unexpected skip: %s skipped: %s" % (test, entry["reason"]))
            continue
        if normalize_reason(expected[test]) not in normalize_reason(entry["reason"]):
            mismatches.append({"test": test, "expected_reason": expected[test],
                               "reason": entry["reason"]})
            failures.append(
                "skip reason changed for %s: expected reason containing '%s', got '%s'"
                % (test, expected[test], entry["reason"]))
    for test in sorted(expected):
        if test not in found:
            missing.append({"test": test, "expected_reason": expected[test]})
            if not partial:
                failures.append("missing known skip: %s (expected reason containing '%s')"
                                % (test, expected[test]))

    report = {
        "schema": SKIP_REPORT_SCHEMA,
        "logs": [name for name, _ in logs],
        "expected": dict(expected), "blocks": blocks, "skip_parts": skip_parts,
        "skips": [found[test] for test in sorted(found)], "summaries": summaries,
        "unexpected": unexpected, "missing": missing,
        "reason_mismatches": mismatches, "failures": failures,
        "verdict": "pass" if not failures else "fail",
    }
    summary = build_duration_summary(durations, baseline, baseline_name, factor, floor)
    return report, summary


def load_duration_baseline(path):
    with open(path, "r", encoding="utf-8") as handle:
        document = json.load(handle)
    tests = document.get("tests") if isinstance(document, dict) else None
    if not isinstance(tests, dict):
        raise ValueError("baseline carries no tests map: %s" % path)
    return {str(name): float(seconds) for name, seconds in tests.items()}


def write_json(path, document):
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(document, handle, indent=2, sort_keys=True)
        handle.write("\n")


def format_report(report, summary):
    lines = []
    if report["verdict"] == "pass":
        names = ", ".join(sorted(report["expected"])) or "none"
        lines.append("ctest skips: PASS (%d expected: %s; %d skip summary line(s))"
                     % (len(report["expected"]), names, len(report["summaries"])))
    else:
        lines.append("ctest skips: FAIL (%d issue(s))" % len(report["failures"]))
        lines.extend("  %s" % failure for failure in report["failures"])
    lines.extend("  skip: %s reason=%s" % (entry["test"], entry["reason"])
                 for entry in report["skips"])
    lines.extend("  skip summary: %s ran=%d skipped=%d"
                 % (entry["test"], entry["ran"], entry["skipped"])
                 for entry in report["summaries"])
    if summary["count"]:
        lines.append("durations: %d test(s); %d slowest:"
                     % (summary["count"], len(summary["slowest"])))
        lines.extend("  %8.2fs %s" % (entry["seconds"], entry["test"])
                     for entry in summary["slowest"])
    if summary["baseline"]:
        lines.append("duration baseline: %s (factor %.1f, floor %.1fs, %d flagged)"
                     % (summary["baseline"], summary["factor"],
                        summary["floor_seconds"], len(summary["regressions"])))
    for entry in summary["regressions"]:
        ratio = entry["ratio"] if entry["ratio"] is not None else 0.0
        lines.append(
            "  duration flag: %s %.2fs vs baseline %.2fs (%.2fx, factor %.1f, floor %.1fs)"
            % (entry["test"], entry["seconds"], entry["baseline_seconds"], ratio,
               summary["factor"], summary["floor_seconds"]))
    return "\n".join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Check the Windows CTest skip budget and write duration evidence.")
    parser.add_argument(
        "--log", action="append", dest="logs", metavar="PATH",
        help="CTest log to parse; repeat for the cpu and gpu logs (default: %s)"
        % DEFAULT_LOG)
    parser.add_argument("--report", metavar="PATH", help="write the skip report JSON")
    parser.add_argument("--durations", metavar="PATH",
                        help="write the per-test duration summary JSON")
    parser.add_argument("--duration-baseline", metavar="PATH",
                        help="earlier duration summary JSON to compare against")
    parser.add_argument("--duration-factor", type=float, default=DURATION_FACTOR,
                        help="ratio a duration may reach over baseline (default %.1f)"
                        % DURATION_FACTOR)
    parser.add_argument("--duration-floor-seconds", type=float, default=DURATION_MIN_SECONDS,
                        help="minimum seconds over baseline before a flag (default %.1f)"
                        % DURATION_MIN_SECONDS)
    parser.add_argument("--partial", action="store_true",
                        help="one label set or a host where a live-GPU target "
                        "ran instead of skipping; report missing known skips "
                        "without failing on them")
    args = parser.parse_args(argv)

    logs = []
    for path in args.logs or [DEFAULT_LOG]:
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                logs.append((path, handle.read()))
        except OSError:
            logs.append((path, None))

    baseline = baseline_failure = None
    if args.duration_baseline:
        try:
            baseline = load_duration_baseline(args.duration_baseline)
        except (OSError, ValueError) as error:
            baseline_failure = "duration baseline unreadable: %s" % error

    report, summary = check(
        logs, partial=args.partial, baseline=baseline,
        baseline_name=args.duration_baseline, factor=args.duration_factor,
        floor=args.duration_floor_seconds)
    if baseline_failure:
        report["failures"].append(baseline_failure)
        report["verdict"] = "fail"

    if args.report:
        write_json(args.report, report)
    if args.durations:
        write_json(args.durations, summary)
    print(format_report(report, summary))
    return 0 if report["verdict"] == "pass" else 1


if __name__ == "__main__":
    sys.exit(main())
