#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""check_test_labels.py - the CTest label contract for CMakeLists.txt (issue #570).

Every managed CTest target in CMakeLists.txt must carry contract labels from
one fixed vocabulary:

  win32        defined on Windows only
  linux-safe   defined on a non-Windows host and passes there with no display
  cpu          audited to run and pass with no graphics adapter, no WARP device
               requirement and no dxil.dll dependency
  gpu          the GPU-capable lane: may create a D3D12 or Vulkan device, need
               a graphics adapter or WARP, or drive the Windows runner
  vulkan       exercises the Vulkan backend, bridge, quirk, descriptor-heap or
               udmabuf path

A managed target is one registered by `blackwall_add_test(<name> ...)`, which
defaults to the labels `win32;gpu`, or by a literal `add_test(NAME <name> ...)`
block, which carries the labels its `set_tests_properties(... PROPERTIES
LABELS ...)` call states. Every target must carry exactly one platform label
(`win32` or `linux-safe`) and exactly one lane label (`cpu` or `gpu`); `cpu`
and `gpu` are never both on one target, and no label outside the vocabulary is
accepted.

The number of `win32` targets must equal the CTest baseline that
docs/TIER3_PROGRESS.md states, because that baseline is the Windows target
count. Adding a target without updating the labels or the baseline fails here.

Standard library only. It reads CMakeLists.txt; it mutates no file.

    python tools/check_test_labels.py
"""

import os
import re
import sys

sys.dont_write_bytecode = True

LABEL_VOCABULARY = ("cpu", "gpu", "win32", "linux-safe", "vulkan")
PLATFORM_LABELS = ("win32", "linux-safe")
LANE_LABELS = ("cpu", "gpu")
DEFAULT_HELPER_LABELS = ("win32", "gpu")

IDENTIFIER = re.compile(r"^[A-Za-z0-9_]+$")


def strip_comments(text):
    """Drop CMake comments while keeping '#' inside quoted strings."""
    out = []
    index = 0
    length = len(text)
    in_quote = False
    while index < length:
        char = text[index]
        if in_quote:
            out.append(char)
            if char == "\\" and index + 1 < length:
                out.append(text[index + 1])
                index += 2
                continue
            if char == '"':
                in_quote = False
            index += 1
            continue
        if char == '"':
            in_quote = True
            out.append(char)
            index += 1
            continue
        if char == "#":
            while index < length and text[index] != "\n":
                index += 1
            continue
        out.append(char)
        index += 1
    return "".join(out)


def _balanced_calls(text, command):
    """Yield the argument text of every `command(...)` call, parens balanced."""
    pattern = re.compile(r"(?<![A-Za-z0-9_])" + re.escape(command) + r"\s*\(")
    position = 0
    while True:
        match = pattern.search(text, position)
        if match is None:
            return
        index = match.end()
        depth = 1
        in_quote = False
        while index < len(text) and depth:
            char = text[index]
            if in_quote:
                if char == "\\" and index + 1 < len(text):
                    index += 2
                    continue
                if char == '"':
                    in_quote = False
            elif char == '"':
                in_quote = True
            elif char == "(":
                depth += 1
            elif char == ")":
                depth -= 1
            index += 1
        yield text[match.end():index - 1]
        position = index


def tokenize(arguments):
    """Split CMake arguments into tokens; quoted strings become one token."""
    tokens = []
    current = []
    index = 0
    length = len(arguments)
    have_token = False
    while index < length:
        char = arguments[index]
        if char == '"':
            index += 1
            while index < length:
                char = arguments[index]
                if char == "\\" and index + 1 < length:
                    current.append(arguments[index + 1])
                    index += 2
                    continue
                if char == '"':
                    index += 1
                    break
                current.append(char)
                index += 1
            have_token = True
            continue
        if char.isspace():
            if have_token or current:
                tokens.append("".join(current))
                current = []
                have_token = False
            index += 1
            continue
        current.append(char)
        have_token = True
        index += 1
    if have_token or current:
        tokens.append("".join(current))
    return tokens


def parse_managed_targets(text):
    """Return (managed target names in order, label map, failures)."""
    text = strip_comments(text)
    managed = []
    labels = {}
    failures = []

    for arguments in _balanced_calls(text, "blackwall_add_test"):
        tokens = tokenize(arguments)
        if not tokens or not IDENTIFIER.match(tokens[0]):
            continue
        name = tokens[0]
        if name in labels:
            failures.append("managed target '%s' is declared twice" % name)
            continue
        managed.append(name)
        labels[name] = set(DEFAULT_HELPER_LABELS)

    for arguments in _balanced_calls(text, "add_test"):
        tokens = tokenize(arguments)
        name = None
        for position, token in enumerate(tokens):
            if token == "NAME" and position + 1 < len(tokens):
                candidate = tokens[position + 1]
                if IDENTIFIER.match(candidate):
                    name = candidate
                break
        if name is None:
            continue
        if name in labels:
            continue
        managed.append(name)
        labels[name] = set()

    for arguments in _balanced_calls(text, "set_tests_properties"):
        tokens = tokenize(arguments)
        if "PROPERTIES" not in tokens:
            continue
        split = tokens.index("PROPERTIES")
        targets = [token for token in tokens[:split] if IDENTIFIER.match(token)]
        properties = tokens[split + 1:]
        position = 0
        while position + 1 < len(properties):
            key = properties[position]
            value = properties[position + 1]
            position += 2
            if key != "LABELS":
                continue
            value_labels = {item for item in value.split(";") if item}
            for target in targets:
                if target not in labels:
                    failures.append(
                        "labels are assigned to unknown target '%s'" % target
                    )
                    continue
                labels[target] = set(value_labels)

    return managed, labels, failures


def audit_cmake_text(text):
    """Audit CMakeLists.txt text; return (plain failure messages, counts)."""
    managed, labels, failures = parse_managed_targets(text)
    counts = {"targets": len(managed)}
    for label in LABEL_VOCABULARY:
        counts[label] = 0

    for name in managed:
        target_labels = labels[name]
        if not target_labels:
            failures.append(
                "managed target '%s' has no contract label; add a "
                "set_tests_properties(%s PROPERTIES LABELS ...) call" % (name, name)
            )
            continue
        unknown = sorted(target_labels - set(LABEL_VOCABULARY))
        if unknown:
            failures.append(
                "managed target '%s' carries label(s) outside the contract: %s"
                % (name, ", ".join(unknown))
            )
        platform = sorted(target_labels & set(PLATFORM_LABELS))
        if not platform:
            failures.append(
                "managed target '%s' has no platform label (win32 or linux-safe)"
                % name
            )
        elif len(platform) > 1:
            failures.append(
                "managed target '%s' carries both platform labels" % name
            )
        lane = sorted(target_labels & set(LANE_LABELS))
        if not lane:
            failures.append(
                "managed target '%s' has no lane label (cpu or gpu)" % name
            )
        elif len(lane) > 1:
            failures.append(
                "managed target '%s' carries both lane labels (cpu and gpu)" % name
            )
        for label in LABEL_VOCABULARY:
            if label in target_labels:
                counts[label] += 1

    return failures, counts


def audit(cmake_text, expected_windows=None):
    """Audit the text and check the win32 count against the CTest baseline."""
    failures, counts = audit_cmake_text(cmake_text)
    if expected_windows is not None and counts["win32"] != expected_windows:
        failures.append(
            "CMakeLists.txt carries %d win32 CTest targets, the CTest baseline "
            "in docs/TIER3_PROGRESS.md is %d; update the baseline and the labels "
            "together" % (counts["win32"], expected_windows)
        )
    return failures, counts


def format_counts(counts):
    return (
        "%d managed targets: %d win32, %d linux-safe, %d cpu, %d gpu, %d vulkan"
        % (
            counts["targets"],
            counts["win32"],
            counts["linux-safe"],
            counts["cpu"],
            counts["gpu"],
            counts["vulkan"],
        )
    )


def main():
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import generate_status

    path = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "CMakeLists.txt")
    with open(path, "r", encoding="utf-8") as handle:
        text = handle.read()
    facts = generate_status.read_tracker()
    failures, counts = audit(text, expected_windows=facts.tests_total)
    if failures:
        print("test labels: FAIL (%d issue(s))" % len(failures))
        for failure in failures:
            print("  %s" % failure)
        return 1
    print("test labels: PASS (%s)" % format_counts(counts))
    return 0


if __name__ == "__main__":
    sys.exit(main())
