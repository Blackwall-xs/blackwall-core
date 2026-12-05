#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""check_gates.py - local and CI gates for the Blackwall core repository.

Gates (the same IDs the plan repository uses, tools/check-gates.ps1 there):

  G1 (hygiene)  : no personal absolute paths, and no forbidden binary or
                  game-asset files, in the tracked tree.
  G2 (docs)     : every relative markdown link resolves to a real file.
  G3 (scripts)  : every tools/*.py parses.

G2 here drops the plan repository's task-front-matter check: this repository
holds runner code, not task files.

Run from anywhere inside the repository:

    python tools/check_gates.py

Exit status is 0 when every gate passes and 1 otherwise.
"""

import ast
import os
import re
import subprocess
import sys

PERSONAL_PATH = re.compile(
    r"(?i)(?:[A-Z]:[\\/]Users[\\/]|/Users/[A-Za-z0-9._-]+/|/home/[A-Za-z0-9._-]+/)"
)

# Documented in this file and in CONTRIBUTING.md, which states the rule, so
# those two are allowed to contain the pattern.
PATH_EXCLUSIONS = {"tools/check_gates.py", "CONTRIBUTING.md"}

FORBIDDEN_EXTENSIONS = {
    ".exe", ".dll", ".pdb", ".xex", ".xvd", ".wic", ".xvc", ".msi",
    ".bin", ".pak", ".iso",
}

MARKDOWN_LINK = re.compile(r"\[[^\]]+\]\(([^)\s]+)\)")


def tracked_files():
    out = subprocess.check_output(["git", "ls-files"], text=True, errors="ignore")
    return [line for line in out.splitlines() if line]


def read_text(path):
    try:
        with open(path, "rb") as handle:
            return handle.read().decode("utf-8", errors="ignore")
    except OSError:
        return None


def gate_g1_hits(files):
    failures = []
    for rel in files:
        if not os.path.isfile(rel):
            continue
        if os.path.splitext(rel)[1].lower() in FORBIDDEN_EXTENSIONS:
            failures.append("G1: forbidden binary/game-asset file '%s'" % rel)
            continue
        if rel in PATH_EXCLUSIONS:
            continue
        text = read_text(rel)
        if text is None:
            continue
        for number, line in enumerate(text.splitlines(), start=1):
            if PERSONAL_PATH.search(line):
                failures.append("G1: personal path in '%s:%d'" % (rel, number))
    return failures


def gate_g2_hits(files):
    failures = []
    markdown = [f for f in files if f.lower().endswith(".md") and os.path.isfile(f)]
    for rel in markdown:
        text = read_text(rel)
        if text is None:
            continue
        base = os.path.dirname(rel)
        in_fence = False
        for number, line in enumerate(text.splitlines(), start=1):
            if line.lstrip().startswith("```"):
                in_fence = not in_fence
                continue
            if in_fence:
                continue
            for target in MARKDOWN_LINK.findall(line):
                if re.match(r"^(https?://|mailto:|#)", target):
                    continue
                path = target.split("#", 1)[0]
                if not path.strip():
                    continue
                resolved = os.path.normpath(os.path.join(base, path))
                if not os.path.exists(resolved):
                    failures.append(
                        "G2: broken link '%s' in '%s:%d'" % (target, rel, number)
                    )
    return failures, len(markdown)


def gate_g3_hits(files):
    failures = []
    scripts = [f for f in files if f.startswith("tools/") and f.endswith(".py")]
    for rel in scripts:
        if not os.path.isfile(rel):
            continue
        text = read_text(rel)
        if text is None:
            failures.append("G3: cannot read '%s'" % rel)
            continue
        try:
            ast.parse(text, filename=rel)
        except SyntaxError as error:
            failures.append(
                "G3: syntax error in '%s:%s': %s" % (rel, error.lineno, error.msg)
            )
    return failures, len(scripts)


def report(name, failures, passed_note):
    if failures:
        print("%s: FAIL (%d issue(s))" % (name, len(failures)))
        for failure in failures:
            print("  %s" % failure)
        return False
    print("%s: PASS (%s)" % (name, passed_note))
    return True


def main():
    try:
        files = tracked_files()
    except (OSError, subprocess.CalledProcessError):
        print("not inside a git repository: run this from the repository root")
        return 1

    g1 = gate_g1_hits(files)
    g2, markdown_count = gate_g2_hits(files)
    g3, script_count = gate_g3_hits(files)

    ok = report("G1 (hygiene)", g1, "%d tracked files" % len(files))
    ok = report("G2 (docs)", g2, "%d markdown files" % markdown_count) and ok
    ok = report("G3 (scripts)", g3, "%d python tool(s)" % script_count) and ok
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
