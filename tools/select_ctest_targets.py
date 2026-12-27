#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""select_ctest_targets.py - deterministic PR CTest target selection (issue #1217).

Pull requests with a narrow change set run only the CTest targets that depend
on the changed sources; every other case keeps the full suite. The selector is
deliberately conservative:

  * a changed `tests/test_<name>.cpp` selects its own `test_<name>` target;
  * a changed header or source file under `src/gpu`, `src/bench`,
    `include/blackwall/gpu` or `include/blackwall/bench` selects the targets
    whose test source includes that header directly or transitively;
  * a documentation path, a PR report or a Python test file is ignored when it
    accompanies a code change (the gates job runs the Python gate tests);
  * everything else is a broad change and falls back to the full suite:
    `CMakeLists.txt`, CI and tool files, shared core/runtime/shim/loader/kernel
    sources, test helpers and fixtures, unknown paths, a source whose header
    cannot be resolved, a header no target includes, or a selection larger
    than FULL_SUITE_THRESHOLD targets.

`push`, `workflow_dispatch` and a missing or unreadable change set always run
the full suite. The script reads the tree and git history; it mutates no file.
It writes the selection to `$GITHUB_OUTPUT` when that variable is set, and
prints the same key=value lines otherwise.

    python tools/select_ctest_targets.py --json ctest-selection.json
"""

import argparse
import json
import os
import re
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import check_test_labels  # noqa: E402
import classify_docs_only  # noqa: E402

HEADER_SUFFIXES = (".h", ".hpp", ".inl")
INCLUDE_LINE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)
TEST_CALL = re.compile(r"blackwall_add_test\((\w+)\s+([^\s)]+)\)")
DOC_PATHS = re.compile(r"^(?:docs/.*|reports/.*\.md|README\.md)$")
PYTHON_TEST = re.compile(r"^tests/[^/]+\.py$")

# Changes in these areas are shared by so many targets, or are not built by
# CTest, that the selector always keeps the full suite.
BROAD_FILES = {"CMakeLists.txt", "src/main.cpp", "src/seh_call.cpp"}
BROAD_PREFIXES = (
    "cmake/",
    ".github/",
    "tools/",
    "include/blackwall/core/",
    "include/blackwall/runtime/",
    "include/blackwall/gdk/",
    "include/blackwall/middleware/",
    "include/blackwall/input/",
    "include/blackwall/net/",
    "include/blackwall/audio/",
    "include/blackwall/kernel/",
    "include/blackwall/io/",
    "include/blackwall/loader/",
    "src/core/",
    "src/runtime/",
    "src/shims/",
    "src/loader/",
    "src/kernel/",
    "src/io/",
    "tests/fixtures/",
    "tests/sx_check.h",
    "tests/skip_report.h",
)
FULL_SUITE_THRESHOLD = 80


def discover_headers(root):
    headers = set()
    for base in ("include", "src", "tests"):
        base_path = os.path.join(root, base)
        for dirpath, _, filenames in os.walk(base_path):
            for filename in filenames:
                if filename.endswith(HEADER_SUFFIXES):
                    relative = os.path.relpath(
                        os.path.join(dirpath, filename), root
                    ).replace(os.sep, "/")
                    headers.add(relative)
    return headers


def resolve_include(include, current, headers):
    include = include.replace("\\", "/")
    candidates = []
    if include.startswith("blackwall/"):
        candidates.append("include/" + include)
    relative = os.path.normpath(
        os.path.join(os.path.dirname(current), include)
    ).replace(os.sep, "/")
    candidates.append(relative)
    for candidate in candidates:
        if candidate in headers:
            return candidate
    return None


def header_closure(path, headers, cache=None):
    """Return the project headers one test source or header includes."""
    if cache is None:
        cache = {}
    seen = set()
    stack = [path]
    while stack:
        current = stack.pop()
        if current in seen:
            continue
        seen.add(current)
        if current not in cache:
            try:
                with open(current, "r", encoding="utf-8", errors="replace") as handle:
                    text = handle.read()
            except OSError:
                text = ""
            cache[current] = INCLUDE_LINE.findall(text)
        for include in cache[current]:
            resolved = resolve_include(include, current, headers)
            if resolved and resolved not in seen:
                stack.append(resolved)
    return seen


def build_dependencies(root, cmake_text, headers):
    """Map each project header to the blackwall_add_test targets including it."""
    dependencies = {}
    cache = {}
    for target, source in TEST_CALL.findall(cmake_text):
        source_path = os.path.join(root, source)
        if not os.path.exists(source_path):
            continue
        for header in header_closure(source_path, headers, cache):
            if header.startswith(("include/", "src/")):
                dependencies.setdefault(header, set()).add(target)
    return dependencies


def headers_for_source(path, headers):
    """Return the project header(s) associated with a changed source path."""
    if path.endswith(HEADER_SUFFIXES):
        return [path] if path in headers else []
    if not path.startswith("src/") or not path.endswith(".cpp"):
        return []
    stem = path[len("src/"):-len(".cpp")]
    for suffix in HEADER_SUFFIXES:
        for prefix in ("include/blackwall/", "include/", ""):
            candidate = prefix + stem + suffix
            if candidate in headers:
                return [candidate]
    stem_name = os.path.basename(path)[:-4]
    matches = []
    for header in sorted(headers):
        if (header.startswith("include/")
                and os.path.basename(header).rsplit(".", 1)[0] == stem_name):
            matches.append(header)
    return matches


def is_broad(path):
    if path in BROAD_FILES:
        return True
    return any(path.startswith(prefix) for prefix in BROAD_PREFIXES)


def _full(reason, total):
    return {
        "selection": "full",
        "reason": reason,
        "count": total,
        "total": total,
        "cpu_regex": "",
        "gpu_regex": "",
        "tests": [],
    }


def _regex(names):
    if not names:
        return ""
    return "^(" + "|".join(re.escape(name) for name in names) + ")$"


def _subset(names, labels, total):
    cpu = [name for name in names if "cpu" in labels.get(name, set())]
    gpu = [name for name in names if "gpu" in labels.get(name, set())]
    return {
        "selection": "subset",
        "reason": "selected %d of %d Windows CTest targets" % (len(names), total),
        "count": len(names),
        "total": total,
        "cpu_regex": _regex(cpu),
        "gpu_regex": _regex(gpu),
        "tests": names,
    }


def event_requires_full_suite(event_name):
    """True when the CI event must run the full suite (anything but a PR)."""
    return bool(event_name) and event_name != "pull_request"


def select_targets(paths, root=".", event_name=None):
    """Return the selection document for one list of changed paths."""
    cmake_path = os.path.join(root, "CMakeLists.txt")
    with open(cmake_path, "r", encoding="utf-8") as handle:
        cmake_text = handle.read()
    managed, labels, failures = check_test_labels.parse_managed_targets(cmake_text)
    windows = {name for name in managed if "win32" in labels.get(name, set())}
    total = len(windows)
    if failures:
        return _full("CMakeLists label parse failure", total)
    if event_requires_full_suite(event_name):
        return _full("non-pull-request event: %s" % event_name, total)
    if not paths:
        return _full("empty change set", total)
    headers = discover_headers(root)
    dependencies = build_dependencies(root, cmake_text, headers)
    selected = set()
    for raw in paths:
        path = raw.replace("\\", "/").strip()
        if path.startswith("./"):
            path = path[2:]
        if not path:
            continue
        if DOC_PATHS.match(path) or PYTHON_TEST.match(path):
            continue
        if is_broad(path):
            return _full("broad change: %s" % path, total)
        if path.startswith("tests/"):
            if path.endswith(".cpp"):
                name = os.path.basename(path)[:-4]
                if name in windows:
                    selected.add(name)
                    continue
            return _full("unmapped test change: %s" % path, total)
        if path.startswith(("include/", "src/")):
            associated = headers_for_source(path, headers)
            if not associated:
                return _full("no header associated with %s" % path, total)
            hits = set()
            for header in associated:
                hits |= dependencies.get(header, set())
            hits &= windows
            if not hits:
                return _full("no CTest target includes %s" % path, total)
            selected |= hits
            continue
        return _full("unclassified change: %s" % path, total)
    if not selected:
        return _full("no CTest target selected", total)
    if len(selected) > FULL_SUITE_THRESHOLD:
        return _full(
            "selected %d targets exceeds the %d target threshold"
            % (len(selected), FULL_SUITE_THRESHOLD),
            total,
        )
    return _subset(sorted(selected), labels, total)


def write_outputs(result, output_path=None):
    lines = [
        "selection=" + result["selection"],
        "reason=" + result["reason"],
        "count=" + str(result["count"]),
        "total=" + str(result["total"]),
        "cpu_regex=" + result["cpu_regex"],
        "gpu_regex=" + result["gpu_regex"],
    ]
    if output_path:
        with open(output_path, "a", encoding="utf-8") as handle:
            handle.write("\n".join(lines) + "\n")
    else:
        print("\n".join(lines))


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Select PR CTest targets from the changed files.")
    parser.add_argument("--files-from", metavar="PATH",
                        help="read changed repository-relative paths, one per line")
    parser.add_argument("--json", metavar="PATH",
                        help="write the selection document as JSON")
    parser.add_argument("--root", default=os.path.dirname(
        os.path.dirname(os.path.abspath(__file__))),
        help="repository root (default: the parent of tools/)")
    args = parser.parse_args(argv)

    if args.files_from:
        with open(args.files_from, "r", encoding="utf-8") as handle:
            paths = [line.strip() for line in handle if line.strip()]
        event_name = None
    else:
        event_name = os.environ.get("EVENT_NAME", "")
        paths = classify_docs_only.changed_files(
            event_name,
            os.environ.get("BASE_SHA", ""),
            os.environ.get("PUSH_BEFORE", ""),
            os.environ.get("GITHUB_SHA", ""),
        )
    if event_requires_full_suite(event_name):
        result = select_targets([], args.root, event_name=event_name)
    elif paths is None:
        result = _full("unusable change set", 0)
    else:
        result = select_targets(paths, args.root, event_name=event_name)
    if args.json:
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(result, handle, indent=2, sort_keys=True)
            handle.write("\n")
    write_outputs(result, os.environ.get("GITHUB_OUTPUT"))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
