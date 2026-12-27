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

Issue #1217: a pull request synchronize event whose new head differs from its
previous head only by allowlisted documentation (a generated status block, a
PR report or a merge-train docs conflict commit) is also docs-only, but only
when the previous head already has a completed successful ci.yml run. Without
that evidence the classifier keeps the full job, so a code change never goes
untested.

The script writes `docs_only=true|false` to `$GITHUB_OUTPUT` when that
environment variable is set, and prints the same line otherwise.

Standard library only. It reads git history; it mutates no file.
"""

import json
import os
import re
import subprocess
import sys
import urllib.parse
import urllib.request

sys.dont_write_bytecode = True

ZERO_SHA = "0" * 40

# Paths whose changes never require the C++ build. Every entry is either a
# documentation file or a pure-Python gate test run by the Gates G1-G4 job.
DOCS_ONLY_ALLOWLIST = (
    r"docs/.*",
    r"reports/.*\.md",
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


def changed_files(event_name, base_sha, push_before, head_sha, git=_git):
    """Return the changed paths of one CI event, or None on an unusable diff."""
    if event_name == "workflow_dispatch":
        return None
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
        return None
    code, stdout = git(["diff", "--name-only", "--no-renames", revision_range])
    if code != 0:
        return None
    return [path for path in stdout.splitlines() if path]


def classify_change_set(event_name, base_sha, push_before, head_sha, git=_git):
    """Classify the change set of one CI event; True means docs-only."""
    paths = changed_files(event_name, base_sha, push_before, head_sha, git)
    return bool(paths) and classify_paths(paths)


def _head_delta_paths(head_sha, git=_git):
    """Return (previous head, files changed by the head commit itself)."""
    code, stdout = git(["rev-list", "--parents", "-n", "1", head_sha or ""])
    if code != 0 or not stdout.strip():
        return None, []
    parts = stdout.split()
    if len(parts) < 2:
        return None, []
    parents = parts[1:]
    previous = parents[0]
    if len(parents) == 1:
        code, output = git(
            ["diff", "--name-only", "--no-renames", previous + ".." + head_sha]
        )
        if code != 0:
            return previous, []
        return previous, [path for path in output.splitlines() if path]
    code, output = git(["show", "--name-only", "--no-renames", "--format=", head_sha])
    if code != 0:
        return previous, []
    return previous, [path.strip() for path in output.splitlines() if path.strip()]


def _github_get(path, token):
    if not token:
        return None
    request = urllib.request.Request(
        "https://api.github.com" + path,
        headers={
            "Authorization": "Bearer " + token,
            "Accept": "application/vnd.github+json",
            "X-GitHub-Api-Version": "2022-11-28",
            "User-Agent": "blackwall-ci",
        },
    )
    try:
        with urllib.request.urlopen(request, timeout=15) as response:
            return json.loads(response.read().decode("utf-8"))
    except Exception:
        return None


def has_successful_run(sha, branch, repo, token):
    """True when ci.yml already completed successfully for this PR head on branch."""
    if not (sha and branch and repo and token):
        return False
    query = urllib.parse.urlencode({"branch": branch, "per_page": 30})
    document = _github_get(
        "/repos/%s/actions/workflows/ci.yml/runs?%s" % (repo, query), token
    )
    if not isinstance(document, dict):
        return False
    for run in document.get("workflow_runs", []):
        if (run.get("head_sha") == sha and run.get("event") == "pull_request"
                and run.get("status") == "completed"
                and run.get("conclusion") == "success"):
            return True
    return False


def classify_incremental_docs_only(pr_action, head_sha, branch, repo, token,
                                   git=_git, successful_run=has_successful_run):
    """True when a synchronize head only adds docs over a green previous head."""
    if pr_action != "synchronize":
        return False
    previous, paths = _head_delta_paths(head_sha, git)
    if not previous or not paths:
        return False
    if not classify_paths(paths):
        return False
    return bool(successful_run(previous, branch, repo, token))


def main(env=None):
    values = os.environ if env is None else env
    event_name = values.get("EVENT_NAME", "")
    docs_only = classify_change_set(
        event_name,
        values.get("BASE_SHA", ""),
        values.get("PUSH_BEFORE", ""),
        values.get("GITHUB_SHA", ""),
    )
    if not docs_only and event_name == "pull_request":
        docs_only = classify_incremental_docs_only(
            values.get("PR_ACTION", ""),
            values.get("PR_HEAD_SHA", "") or values.get("GITHUB_SHA", ""),
            values.get("PR_BRANCH", ""),
            values.get("REPOSITORY", ""),
            values.get("GH_TOKEN", ""),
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
