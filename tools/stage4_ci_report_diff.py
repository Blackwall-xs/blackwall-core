#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/stage4_ci_report_diff.py - CI wiring for the Stage 4 report diff (issue #1159).

Picks the retained reference report for the `stage4-bench` CI job and runs
`tools/stage4_report_diff.py` between that reference and the report the job
just wrote. The sources are tried in a fixed order:

  1. `--reference PATH`, the report downloaded from the last successful main
     `stage4-bench` artifact when one is available.
  2. `--fallback PATH`, the checked-in reference fixture
     (`tests/fixtures/stage4/reference.json`).
  3. Nothing: the step prints one named skip line and exits 0. A run with no
     retained reference is never a silent pass.

A missing or empty file counts as no reference, so an empty download directory
does not invent a comparison. The diff tool keeps its own exit status: 0 when
no row regressed, 1 on a regressed row or a refused pair, 3 on a host class
refusal. Standard library only, device-free, no network.

Usage:

    python tools/stage4_ci_report_diff.py --after NEW.json \
        [--reference LAST_MAIN.json] \
        [--fallback tests/fixtures/stage4/reference.json] \
        [--baseline tools/stage4_baseline.json] \
        [--min-tolerance-pct FLOOR] \
        [--json diff.json] [--markdown diff.md]
"""

import argparse
import os
import subprocess
import sys

sys.dont_write_bytecode = True

# The one named skip line printed when no retained reference exists.
SKIP_LINE = "stage4-ci-report-diff: SKIP - no retained reference report"
DIFF_PREFIX = "stage4-ci-report-diff:"


def _usable(path):
    """Return the path when it names a readable non-empty file, else None."""
    if not path or not os.path.isfile(path):
        return None
    if os.path.getsize(path) <= 0:
        return None
    return path


def choose_reference(reference_path, fallback_path):
    """Return (source, path) for the retained reference, or (None, None)."""
    path = _usable(reference_path)
    if path is not None:
        return "reference", path
    path = _usable(fallback_path)
    if path is not None:
        return "fallback", path
    return None, None


def build_diff_command(
    diff_tool, before, after, baseline, json_path, markdown_path, min_tolerance_pct=None
):
    """Build the stage4_report_diff.py argument vector for one comparison."""
    command = [
        sys.executable,
        diff_tool,
        "--before",
        before,
        "--after",
        after,
    ]
    if baseline:
        command.extend(["--baseline", baseline])
    if min_tolerance_pct is not None:
        command.extend(["--min-tolerance-pct", repr(min_tolerance_pct)])
    if json_path:
        command.extend(["--json", json_path])
    if markdown_path:
        command.extend(["--markdown", markdown_path])
    return command


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Diff a Stage 4 bench report against the retained reference report."
    )
    parser.add_argument("--after", required=True, help="Path to the Stage 4 report just written.")
    parser.add_argument(
        "--reference",
        default=None,
        help="Path to the reference report fetched from the last successful main bench run.",
    )
    parser.add_argument(
        "--fallback",
        default=None,
        help="Path to the checked-in reference fixture used when no fetched artifact exists.",
    )
    parser.add_argument(
        "--baseline",
        default=None,
        help="Optional baseline JSON passed through to tools/stage4_report_diff.py.",
    )
    parser.add_argument(
        "--min-tolerance-pct",
        dest="min_tolerance_pct",
        type=float,
        default=None,
        help="Shared-runner noise floor passed to tools/stage4_report_diff.py.",
    )
    parser.add_argument("--json", dest="json_path", default=None, help="Write the JSON diff here.")
    parser.add_argument(
        "--markdown", dest="markdown_path", default=None, help="Write the Markdown diff here."
    )
    parser.add_argument(
        "--diff-tool",
        default=None,
        help="Path to tools/stage4_report_diff.py (default: beside this script).",
    )
    args = parser.parse_args(argv)

    source, reference = choose_reference(args.reference, args.fallback)
    if reference is None:
        sys.stdout.write(SKIP_LINE + "\n")
        return 0

    diff_tool = args.diff_tool or os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "stage4_report_diff.py"
    )
    print("%s comparing %s report %s against %s" % (DIFF_PREFIX, source, reference, args.after))
    sys.stdout.flush()
    command = build_diff_command(
        diff_tool,
        reference,
        args.after,
        args.baseline,
        args.json_path,
        args.markdown_path,
        args.min_tolerance_pct,
    )
    return subprocess.call(command)


if __name__ == "__main__":
    sys.exit(main())
