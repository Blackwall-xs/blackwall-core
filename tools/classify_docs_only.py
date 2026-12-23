#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""classify_docs_only.py - the docs-only fast-path classifier for CI (issue #1080).

The compile, test and measurement CI jobs skip their build work when a pull
request or main push changes nothing outside the documentation and pure-Python
gate-test allowlist below. The Gates G1-G4 job still runs, so the allowlisted
Python gate tests keep executing on a docs-only change.

The allowlist lives here and nowhere else: the workflow jobs call this script
through the shared `.github/actions/classify-docs-only` composite action. A
pull request uses a three-dot diff against its base sha; a push diffs the
pushed range from the previous tip, falling back to the first parent when the
previous tip is absent. `workflow_dispatch`, an empty diff, or any path
outside the allowlist runs the full job.

The script writes `docs_only=true|false` to `$GITHUB_OUTPUT` when that
environment variable is set, and prints the same line otherwise.

Standard library only. It reads git history; it mutates no file.
"""

import os
import re
import subprocess
import sys

sys.dont_write_bytecode = True

ZERO_SHA = "0" * 40

# Paths whose changes never require the C++ build. Every entry is either a
# documentation file or a pure-Python gate test run by the Gates G1-G4 job.
DOCS_ONLY_ALLOWLIST = (
    r"docs/.*",
    r"README\.md",
    r"tests/test_compatibility_matrix\.py",
    r"tests/test_doc_notes\.py",
    r"tests/test_frame_diff\.py",
    r"tests/test_gates_asset_policy\.py",
    r"tests/test_isa_coverage_check\.py",
    r"tests/test_redaction_check\.py",
    r"tests/test_schema_docs\.py",
    r"tests/test_stage4_bench_retry\.py",
    r"tests/test_stage4_perf_gate\.py",
    r"tests/test_test_labels\.py",
    r"tests/test_tools_gates\.py",
)

DOCS_ONLY_PATTERN = re.compile(r"^(?:" + "|".join(DOCS_ONLY_ALLOWLIST) + r")$")


def is_docs_only_path(path):
    """True when the repository-relative path is in the docs-only allowlist."""
    normalized = path.replace("\\", "/")
    return DOCS_ONLY_PATTERN.match(normalized) is not None


def classify_paths(paths):
    """True when the change set is non-empty and every path is allowlisted."""
    changed = [path for path in paths if path]
    return bool(changed) and all(is_docs_only_path(path) for path in changed)


def _git(args):
    """Run git and return (returncode, stdout), never raising."""
    try:
        result = subprocess.run(
            ["git"] + list(args),
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
        )
    except OSError:
        return 1, ""
    return result.returncode, result.stdout


def _commit_exists(sha, git):
    if not sha:
        return False
    return git(["cat-file", "-e", sha + "^{commit}"])[0] == 0


def classify_change_set(event_name, base_sha, push_before, head_sha, git=_git):
    """Classify the change set of one CI event; True means docs-only."""
    if event_name == "workflow_dispatch":
        return False
    if event_name == "pull_request":
        base = base_sha or ""
        revision_range = base + "..." + (head_sha or "")
    else:
        base = push_before or ""
        if not base or base == ZERO_SHA:
            code, stdout = git(["rev-parse", "--verify", "HEAD^1"])
            base = stdout.strip().splitlines()[0] if code == 0 and stdout.strip() else ""
        revision_range = base + ".." + (head_sha or "")
    if not _commit_exists(base, git):
        return False
    code, stdout = git(["diff", "--name-only", "--no-renames", revision_range])
    if code != 0:
        return False
    return classify_paths(stdout.splitlines())


def main(env=None):
    values = os.environ if env is None else env
    docs_only = classify_change_set(
        values.get("EVENT_NAME", ""),
        values.get("BASE_SHA", ""),
        values.get("PUSH_BEFORE", ""),
        values.get("GITHUB_SHA", ""),
    )
    line = "docs_only=" + ("true" if docs_only else "false")
    output_path = values.get("GITHUB_OUTPUT")
    if output_path:
        with open(output_path, "a", encoding="utf-8") as handle:
            handle.write(line + "\n")
    else:
        print(line)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
