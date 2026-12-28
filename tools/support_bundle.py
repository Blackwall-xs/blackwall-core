#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/support_bundle.py - build a bounded local support bundle (issue #853).

Local assembler over the redaction contract of docs/CRASH_EVIDENCE.md and the
rules of tools/redaction_check.py. Standard library only: it opens no network
connection, never uploads anything and never calls a host API.

    python tools/support_bundle.py RUNS_DIR --out BUNDLE_DIR [--include-dump]

RUNS_DIR holds one folder per run (or the artifacts directly); the newest three
run folders by artifact modification time become run-1 (newest) to run-3. Each
run folder and its dumps subfolder is searched for these sources, written under
the bundle name at the left (a missing source is left out of bundle and
manifest):

  frame-log.txt       frame-log.txt
  boot-report.json    boot-report.json
  diagnose.txt        diagnose.txt, diagnose.md, diagnose.json
  crash-evidence.json crash-evidence.json or newest blackwall-crash-evidence-*.json
  crash-report.log    crash-report.log or blackwall-crash-report.log
  minidump.dmp        minidump.dmp or newest blackwall-minidump-*.dmp or
                      blackwall.exe.*.dmp (WER LocalDumps name), opt-in

Text files are redacted, capped at the per-file cap (head kept, marked
truncated) and residual-scanned; any residual match refuses the whole bundle
and writes nothing (exit 1). Files are added newest run first in layout order
and one that would exceed the bundle total cap is left out and absent from the
manifest. The opt-in dump is copied byte for byte under its cap with zero class
counts, and the total cap is 67108864 bytes when the dump is requested and
4194304 otherwise. The bundle root manifest is the deterministic
blackwall.support-bundle-manifest/1 document with schema first. Exit status: 0
written and residual clean, 1 residual refusal, 2 usage or input/output error.
"""

from __future__ import annotations

import argparse
import fnmatch
import os
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import redaction_check as rc  # noqa: E402

SCHEMA = rc.SCHEMA
RULES_VERSION = rc.RULES_VERSION
CLASSES = rc.CLASSES
MAX_RUNS = rc.MAX_RUNS
FILE_CAPS = rc.FILE_CAPS
BUNDLE_CAP_BYTES = rc.BUNDLE_CAP_BYTES
OPT_IN_DUMP_CAP_BYTES = rc.OPT_IN_DUMP_CAP_BYTES
OPT_IN_DUMP_NAME = "minidump.dmp"

# Bundle member -> (literal source names in preference order, stamp globs).
LAYOUT = (
    ("frame-log.txt", ("frame-log.txt",), ()),
    ("boot-report.json", ("boot-report.json",), ()),
    ("diagnose.txt", ("diagnose.txt", "diagnose.md", "diagnose.json"), ()),
    ("crash-evidence.json", ("crash-evidence.json",), ("blackwall-crash-evidence-*.json",)),
    ("crash-report.log", ("crash-report.log", "blackwall-crash-report.log"), ()),
)
DUMP_SOURCES = ("minidump.dmp",)
DUMP_GLOBS = ("blackwall-minidump-*.dmp", "blackwall.exe.*.dmp")

# Module-level seams so a test can inject a leaky redaction without touching
# the checker module itself.
redact_text = rc.redact_text
residual_counts = rc.residual_counts


class BundleError(Exception):
    """A usage, input or output problem; exit status 2."""


class ResidualError(Exception):
    """The residual scan over redacted output still matched; exit status 1."""


def _run_dirs(run_dir):
    dirs = [run_dir]
    dumps = os.path.join(run_dir, "dumps")
    if os.path.isdir(dumps):
        dirs.append(dumps)
    return dirs


def _find_source(dirs, literals, globs):
    """First literal match in preference order, else newest glob match."""
    for literal in literals:
        for directory in dirs:
            path = os.path.join(directory, literal)
            if os.path.isfile(path):
                return path
    matches = []
    for directory in dirs:
        try:
            names = sorted(os.listdir(directory))
        except OSError:
            continue
        for name in names:
            if any(fnmatch.fnmatch(name, pattern) for pattern in globs):
                path = os.path.join(directory, name)
                if os.path.isfile(path):
                    matches.append(path)
    if not matches:
        return None
    return max(matches, key=lambda path: (os.stat(path).st_mtime_ns, os.path.basename(path)))


def _run_sources(run_dir, include_dump):
    members = list(LAYOUT)
    if include_dump:
        members.append((OPT_IN_DUMP_NAME, DUMP_SOURCES, DUMP_GLOBS))
    dirs = _run_dirs(run_dir)
    return [
        (bundle_name, _find_source(dirs, literals, globs))
        for bundle_name, literals, globs in members
    ]


def _run_timestamp(run_dir):
    stamps = [os.stat(source).st_mtime_ns for _, source in _run_sources(run_dir, True) if source]
    return max(stamps) if stamps else 0


def discover_runs(runs_dir):
    """The newest MAX_RUNS run folders, newest first."""
    candidates = [
        os.path.join(runs_dir, name)
        for name in sorted(os.listdir(runs_dir))
        if os.path.isdir(os.path.join(runs_dir, name)) and _run_timestamp(os.path.join(runs_dir, name))
    ]
    if not candidates and _run_timestamp(runs_dir):
        candidates = [runs_dir]
    candidates.sort(key=lambda path: (_run_timestamp(path), os.path.basename(path)), reverse=True)
    return candidates[:MAX_RUNS]


def _cap_text(text, cap):
    """Cut text to at most cap UTF-8 bytes, returning (text, was_cut)."""
    data = text.encode("utf-8")
    if len(data) <= cap:
        return text, False
    return data[:cap].decode("utf-8", errors="ignore"), True


def _collect(runs, include_dump):
    """Read, cap and redact every collectable file of the selected runs."""
    candidates = []
    for index, run_dir in enumerate(runs, start=1):
        for bundle_name, source in _run_sources(run_dir, include_dump):
            if source is None:
                continue
            if bundle_name == OPT_IN_DUMP_NAME:
                with open(source, "rb") as handle:
                    payload = handle.read(OPT_IN_DUMP_CAP_BYTES)
                    truncated = bool(handle.read(1))
                residual = {}
                classes = {name: 0 for name in CLASSES}
            else:
                cap = FILE_CAPS[bundle_name]
                text, truncated = rc.read_source(source, cap)
                redacted, counts = redact_text(text)
                redacted, cut = _cap_text(redacted, cap)
                truncated = truncated or cut
                payload = redacted.encode("utf-8")
                residual = residual_counts(redacted)
                classes = rc.class_counts(counts)
            candidates.append({
                "name": "run-%d/%s" % (index, bundle_name),
                "bytes": len(payload),
                "truncated": truncated,
                "classes_redacted": classes,
                "payload": payload,
                "residual": residual,
            })
    return candidates


def residual_leaks(candidates):
    """Names and residual totals of collected files that still match a class."""
    leaks = [
        "%s residual=%d" % (entry["name"], rc.total(entry["residual"]))
        for entry in candidates
        if rc.total(entry["residual"])
    ]
    return leaks


def build_manifest(entries, dump_included):
    """The bundle root manifest of schema blackwall.support-bundle-manifest/1."""
    return {
        "schema": SCHEMA,
        "rules_version": RULES_VERSION,
        "dump_included": bool(dump_included),
        "files": [
            {
                "name": entry["name"],
                "bytes": entry["bytes"],
                "truncated": entry["truncated"],
                "classes_redacted": dict(entry["classes_redacted"]),
            }
            for entry in entries
        ],
    }


def _dump_in(entries):
    return any(entry["name"].endswith("/" + OPT_IN_DUMP_NAME) for entry in entries)


def _manifest_bytes(entries, dump_included):
    return rc.manifest_json(build_manifest(entries, dump_included)).encode("utf-8")


def select_entries(candidates, include_dump):
    """Keep files in order while the manifest and the bundle total cap fit."""
    cap = OPT_IN_DUMP_CAP_BYTES if include_dump else BUNDLE_CAP_BYTES
    selected = []
    for entry in candidates:
        trial = selected + [entry]
        manifest = _manifest_bytes(trial, _dump_in(trial))
        if len(manifest) > FILE_CAPS["manifest.json"]:
            continue
        if len(manifest) + sum(item["bytes"] for item in trial) > cap:
            continue
        selected = trial
    return selected


def _write_bundle(out_dir, selected):
    manifest = _manifest_bytes(selected, _dump_in(selected))
    os.makedirs(out_dir, exist_ok=True)
    for entry in selected:
        path = os.path.join(out_dir, *entry["name"].split("/"))
        if os.path.dirname(path):
            os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as handle:
            handle.write(entry["payload"])
    with open(os.path.join(out_dir, "manifest.json"), "wb") as handle:
        handle.write(manifest)
    return manifest


def validate_paths(runs_dir, out_dir):
    if not os.path.isdir(runs_dir):
        raise BundleError("cannot read runs directory: %s" % runs_dir)
    if os.path.exists(out_dir):
        if not os.path.isdir(out_dir):
            raise BundleError("output path is not a directory: %s" % out_dir)
        if os.listdir(out_dir):
            raise BundleError("output directory is not empty: %s" % out_dir)


def assemble(runs_dir, out_dir, include_dump=False):
    """Build the bundle and return its one summary line."""
    validate_paths(runs_dir, out_dir)
    runs = discover_runs(runs_dir)
    if not runs:
        raise BundleError("no run folder with a known artifact under %s" % runs_dir)
    candidates = _collect(runs, include_dump)
    if not candidates:
        raise BundleError("no collectable file in the selected runs")
    leaks = residual_leaks(candidates)
    if leaks:
        raise ResidualError("; ".join(leaks))
    selected = select_entries(candidates, include_dump)
    manifest = _write_bundle(out_dir, selected)
    kept_runs = len({entry["name"].split("/", 1)[0] for entry in selected})
    total_bytes = len(manifest) + sum(entry["bytes"] for entry in selected)
    return "support-bundle: rules_version=%d runs=%d files=%d bytes=%d residual=0 dump=%s out=%s" % (
        RULES_VERSION,
        kept_runs,
        len(selected),
        total_bytes,
        "included" if _dump_in(selected) else "excluded",
        out_dir,
    )


def main(argv=None):
    parser = argparse.ArgumentParser(
        prog="support_bundle.py",
        description="Build a bounded local support bundle from a runs directory.",
    )
    parser.add_argument("runs_dir", nargs="?", help="directory whose run folders hold the run artifacts")
    parser.add_argument("--out", metavar="DIR", help="bundle folder to create (absent or empty)")
    parser.add_argument("--include-dump", action="store_true", help="opt in to the newest minidump of each kept run")
    args = parser.parse_args(argv)
    if not args.runs_dir or not args.out:
        parser.error("RUNS_DIR and --out DIR are required")
    try:
        summary = assemble(args.runs_dir, args.out, args.include_dump)
    except ResidualError as error:
        sys.stderr.write("support-bundle: residual class remained after redaction (%s); bundle refused\n" % error)
        return 1
    except (BundleError, OSError) as error:
        sys.stderr.write("support-bundle: %s\n" % error)
        return 2
    sys.stdout.write(summary + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
