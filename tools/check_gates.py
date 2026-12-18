#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""check_gates.py - local and CI gates for the Blackwall core repository.

Gates (the same IDs the plan repository uses, tools/check-gates.ps1 there):

  G1 (hygiene)  : no personal absolute paths (a user home path, or any
                  drive-absolute path outside the drives the tree may name),
                  and no forbidden binary or game-asset files, in the tracked
                  tree.
  G2 (docs)     : every relative markdown link resolves to a real file.
  G3 (scripts)  : every tools/*.py parses.
  G4 (status)   : the status artifacts are exactly what a fresh render of
                  tools/generate_status.py produces, the shared baseline header
                  blocks in docs/AAA_READINESS.md, docs/HANDOFF.md and
                  docs/TIER3_PROGRESS.md match a fresh render (a hand-edited or
                  branch-specific header fails here, issue #670), every document
                  quotes the same opcode figure, CTest baseline and AAA
                  readiness total as the Tier 3 tracker they are derived from,
                  and the registered Windows CTest target count in
                  CMakeLists.txt equals the tracker's CTest baseline (issue #653);
                  the other current-state baseline and target-profile wordings
                  outside the generated block match the tracker and CMakeLists.txt
                  (issue #709).
  G5 (asset policy): no tracked file carries binary magic, a NUL byte or more
                  than the documented size cap, and no text file carries a
                  long encoded or compressed-looking run. The explicit
                  ASSET_ALLOWLIST exempts legitimate fixtures and generated
                  assets; CONTRIBUTING.md section 10 states how to add one.
  G6 (test labels): every managed CTest target in CMakeLists.txt carries
                  contract labels (cpu, gpu, win32, linux-safe, vulkan), and
                  the win32 target count matches the CTest baseline. The rules
                  and the local label-set commands are in docs/TESTING.md.

G2 here drops the plan repository's task-front-matter check: this repository
holds runner code, not task files.

Run from anywhere inside the repository, optionally naming the gates to run:

    python tools/check_gates.py
    python tools/check_gates.py G1 G2 G3 G4

Exit status is 0 when every selected gate passes and 1 otherwise.
"""

import ast
import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
# G4 imports the status tool to reuse its figures of record; keep that import from
# leaving a __pycache__ directory in the tree the gate is checking.
sys.dont_write_bytecode = True

import check_test_labels  # noqa: E402  (the label contract G6 checks)
import generate_status  # noqa: E402  (the status figures G4 checks live in that tool)

# G1 personal-path pattern. A drive-absolute path names a path on the machine
# that wrote the file, so it is personal unless its drive is one a tracked file
# may name: C, the system drive the OS and the toolchain live on, and G, Q, X
# and Z, the virtual drives the runner and its tests mount a title package on.
# The pattern reads raw file text, so a backslash in a C++ string literal
# arrives doubled. The drive-absolute alternative stops at the first separator,
# so the doubling does not affect it; the home-path alternative needs `Users`
# right after the separator, so it accepts one or two backslashes or forward
# slashes between the drive colon and `Users`. A user home path is matched on
# every drive.
ALLOWED_DRIVES = "CGQXZ"
PERSONAL_PATH = re.compile(
    r"(?i)(?:"
    r"(?<![A-Za-z0-9])(?![" + ALLOWED_DRIVES + r"]:)[A-Z]:[\\/]"
    r"|[A-Z]:[\\/]{1,2}Users[\\/]"
    r"|/Users/[A-Za-z0-9._-]+/"
    r"|/home/[A-Za-z0-9._-]+/"
    r")"
)

# Documented in this file and in CONTRIBUTING.md, which states the rule, so
# those two are allowed to contain the pattern.
PATH_EXCLUSIONS = {"tools/check_gates.py", "CONTRIBUTING.md"}

# Files that carry a personal path the audit (issue #282, item 4) already tracks
# for scrub, so G1 stays green until that item lands. Each entry leaves with the
# scrub that removes its path; do not add a file here to silence a new finding.
# Empty since issue #514 scrubbed the last five files (title addresses in
# docs/TITLE_BRINGUP.md and reports/i333-early-init-barrier-2026-12-14.md are an
# open owner call in #495 and are not listed here).
PERSONAL_PATH_PENDING = set()

FORBIDDEN_EXTENSIONS = {
    ".exe", ".dll", ".pdb", ".xex", ".xvd", ".wic", ".xvc", ".msi",
    ".bin", ".pak", ".iso",
}

MARKDOWN_LINK = re.compile(r"\[[^\]]+\]\(([^)\s]+)\)")

# G4 markers. A document that states the current state of the tree has to use one of
# these forms, so the figure it quotes is the one `docs/TIER3_PROGRESS.md` carries
# rather than a number that was true when the paragraph was written. The opcode and
# CTest markers are matched against the line with its markdown emphasis removed, so a
# bolded or backticked figure is checked as well as a plain one.
OPCODE_FIGURE = re.compile(r"(\d+) of the (\d+) GFX10 opcodes the tracker counts")
CTEST_BASELINE = re.compile(r"CTest baseline:\s*[^\n]*?(\d+)/(\d+)")
MARKDOWN_EMPHASIS = re.compile(r"[*`]")
# Current-state figures outside the generated baseline block (issue #709). The
# block itself is checked against a fresh render above; these patterns cover the
# other ways a document can state the current CTest baseline and target profile
# by hand, so a stale figure fails G4 instead of waiting for the next review.
# Lines whose figure follows the 'CTest baseline:' marker (the generated block
# included) are already checked by CTEST_BASELINE and are not repeated here. The
# frozen baseline history quotes the count that was true at its own commit and is
# never checked as current state, and the tracker, handoff and readiness docs
# keep per-PR changelog entries that quote their own base.
FROZEN_BASELINE_HISTORY = "docs/BASELINE_HISTORY.md"
CHANGELOG_DOCS = (
    "docs/AAA_READINESS.md",
    "docs/HANDOFF.md",
    "docs/TIER3_PROGRESS.md",
)
CURRENT_TEST_BASELINE = re.compile(
    r"Test Baseline:\s*(\d+)/(\d+)\s+CTest (?:tests passing|targets)"
)
MERGED_TREE_BASELINE = re.compile(r"the merged tree baseline (?:is|of) (\d+)/(\d+)")
MERGED_TREE_PROFILE = re.compile(
    r"the merged tree baseline is (\d+)/(\d+) \((\d+) Windows CTest targets: "
    r"(\d+) blackwall_add_test names plus (\d+) literal add_test\(NAME \.\.\.\) blocks; "
    r"(\d+) managed targets: (\d+) win32, (\d+) linux-safe, (\d+) cpu, (\d+) gpu, (\d+) vulkan\)"
)
CURRENT_STATE_WINDOWS = re.compile(r"(\d+)\s+Windows CTest targets?\b")
CURRENT_STATE_MANAGED = re.compile(r"(\d+)\s+managed targets?\b")
READINESS_TOTAL = re.compile(r"Current Overall Progress:\*\*\s*\*\*([\d.]+)%\*\*")
READINESS_STATEMENTS = (
    re.compile(r"Overall AAA Title Readiness:\s*\**([\d.]+)%"),
    re.compile(r"`([\d.]+)%`(?:\s*weighted)?\s*(?:overall|readiness)"),
    re.compile(r"AAA Readiness Queue \(([\d.]+)%"),
)
READINESS_SOURCE = "docs/AAA_READINESS.md"

# G5 asset policy. Every tracked file is checked against one documented size
# cap, a table of binary file magics and an encoded-run scanner for text. The
# rules are deliberately blunt: the tree holds source, docs and the repository's
# own tools, never game data, executables, shader blobs or encoded payloads.
ASSET_SIZE_CAP_BYTES = 2 * 1024 * 1024

# A match on the file head names a binary format, whatever its extension says.
BINARY_MAGICS = (
    (b"MZ", "PE/COFF executable"),
    (b"\x7fELF", "ELF executable"),
    (b"PK\x03\x04", "ZIP archive"),
    (b"PK\x05\x06", "ZIP archive"),
    (b"\x1f\x8b", "gzip stream"),
    (b"\x89PNG\r\n\x1a\n", "PNG image"),
    (b"\xff\xd8\xff", "JPEG image"),
    (b"GIF87a", "GIF image"),
    (b"GIF89a", "GIF image"),
    (b"%PDF-", "PDF document"),
    (b"7z\xbc\xaf\x27\x1c", "7z archive"),
    (b"Rar!\x1a\x07", "RAR archive"),
    (b"\xfd7zXZ\x00", "XZ stream"),
    (b"\x28\xb5\x2f\xfd", "zstd stream"),
    (b"\x00asm", "WebAssembly module"),
    (b"DXBC", "DXBC shader container"),
    (b"BC\xc0\xde", "LLVM bitcode"),
)

# Binary content without a known magic is still binary when a NUL byte shows up
# in the head of the file; the rest of the file is not scanned for NULs so a
# large text file is read once.
BINARY_PROBE_BYTES = 8192

# Encoded-run scanner thresholds. The widest base64-alphabet run in the tree is
# 99 characters and there is no long hex run, so these leave a wide margin
# over ordinary prose and source while catching a pasted encoded blob.
ENCODED_RUN_MIN_CHARS = 200
HEX_RUN_MIN_CHARS = 128
ENCODED_RUN = re.compile(r"[A-Za-z0-9+/]{%d,}={0,2}" % ENCODED_RUN_MIN_CHARS)
HEX_RUN = re.compile(r"[0-9a-fA-F]{%d,}" % HEX_RUN_MIN_CHARS)

# G5 asset allowlist: repository-relative path -> reason. Use an exact path and
# keep the reason specific. Only a legitimate test fixture or generated asset
# belongs here; game data, retail keys, executables, captures and shader blobs
# never do. Adding an entry is documented in CONTRIBUTING.md section 10.
ASSET_ALLOWLIST = {}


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
        if rel in PATH_EXCLUSIONS or rel in PERSONAL_PATH_PENDING:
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


def gate_g4_registered_targets(cmake_text, tracker_total, tracker_rel="docs/TIER3_PROGRESS.md"):
    """G4 sub-check (issue #653): registered Windows targets equal the tracker baseline."""
    counted = generate_status.count_registered_test_targets(cmake_text)
    if counted != tracker_total:
        return [
            "G4: CMakeLists.txt registers %d Windows CTest targets, the tracker quotes %d; "
            "update 'CTest baseline: **%d/%d**' in %s (and the win32 target labels) in the same change"
            % (counted, tracker_total, counted, counted, tracker_rel)
        ]
    return []


def expected_target_profile(cmake_text):
    """Return the Windows CTest and managed-target profile CMakeLists.txt registers."""
    helper_names = set(generate_status.HELPER_TEST_CALL.findall(cmake_text))
    literal_names = set(generate_status.LITERAL_ADD_TEST.findall(cmake_text))
    linux_safe = set(generate_status.LINUX_SAFE_LABEL.findall(cmake_text))
    literal_windows = literal_names - linux_safe
    _, counts = check_test_labels.audit_cmake_text(cmake_text)
    return {
        "windows": len(helper_names | literal_windows),
        "helper": len(helper_names),
        "literal": len(literal_windows),
        "managed": counts["targets"],
        "win32": counts["win32"],
        "linux-safe": counts["linux-safe"],
        "cpu": counts["cpu"],
        "gpu": counts["gpu"],
        "vulkan": counts["vulkan"],
    }


def gate_g4_current_state_failures(rel, number, line, facts, profile):
    """G4 sub-check (issue #709): current-state figures outside the generated block."""
    failures = []
    plain = MARKDOWN_EMPHASIS.sub("", line)
    if rel != FROZEN_BASELINE_HISTORY:
        for pattern in (CURRENT_TEST_BASELINE, MERGED_TREE_BASELINE):
            for passed, total in pattern.findall(plain):
                if (int(passed), int(total)) != (facts.tests_passed, facts.tests_total):
                    failures.append(
                        "G4: '%s:%d' quotes a current-state CTest baseline of %s/%s, "
                        "the tracker says %s/%s"
                        % (rel, number, passed, total, facts.tests_passed, facts.tests_total)
                    )
    if profile is None:
        return failures
    if rel != FROZEN_BASELINE_HISTORY:
        for match in MERGED_TREE_PROFILE.findall(plain):
            got = tuple(int(value) for value in match)
            expected = (
                facts.tests_passed, facts.tests_total,
                profile["windows"], profile["helper"], profile["literal"],
                profile["managed"], profile["win32"], profile["linux-safe"],
                profile["cpu"], profile["gpu"], profile["vulkan"],
            )
            if got != expected:
                failures.append(
                    "G4: '%s:%d' quotes a current-state target profile %s, "
                    "CMakeLists.txt and the tracker say %s"
                    % (rel, number, "/".join(str(v) for v in got), "/".join(str(v) for v in expected))
                )
    if rel in CHANGELOG_DOCS or rel == FROZEN_BASELINE_HISTORY:
        return failures
    for windows in CURRENT_STATE_WINDOWS.findall(plain):
        if int(windows) != profile["windows"]:
            failures.append(
                "G4: '%s:%d' quotes %s Windows CTest targets, CMakeLists.txt registers %d"
                % (rel, number, windows, profile["windows"])
            )
    for managed in CURRENT_STATE_MANAGED.findall(plain):
        if int(managed) != profile["managed"]:
            failures.append(
                "G4: '%s:%d' quotes %s managed targets, the label contract audits %d"
                % (rel, number, managed, profile["managed"])
            )
    return failures


def gate_g4_hits(files):
    """Generated artifacts and the current-state figures every document quotes."""
    failures = []

    render = subprocess.run(
        [sys.executable, os.path.join("tools", "generate_status.py"), "--check"],
        capture_output=True,
        text=True,
    )
    if render.returncode != 0:
        detail = (render.stdout + render.stderr).strip().splitlines()
        failures.extend("G4: %s" % line.strip() for line in detail if line.strip())

    facts = generate_status.read_tracker()
    profile = None
    if not os.path.isfile("CMakeLists.txt"):
        failures.append("G4: 'CMakeLists.txt' is missing")
    else:
        cmake_text = read_text("CMakeLists.txt")
        if cmake_text is None:
            failures.append("G4: cannot read 'CMakeLists.txt'")
        else:
            profile = expected_target_profile(cmake_text)
            failures.extend(gate_g4_registered_targets(cmake_text, facts.tests_total))

    markdown = [f for f in files if f.lower().endswith(".md") and os.path.isfile(f)]
    readiness_total = None
    if os.path.isfile(READINESS_SOURCE):
        match = READINESS_TOTAL.search(read_text(READINESS_SOURCE) or "")
        if match:
            readiness_total = match.group(1)
        else:
            failures.append(
                "G4: '%s' no longer states 'Current Overall Progress:** N%'" % READINESS_SOURCE
            )

    for rel in markdown:
        text = read_text(rel)
        if text is None:
            continue
        for number, line in enumerate(text.splitlines(), start=1):
            plain = MARKDOWN_EMPHASIS.sub("", line)
            for tracked, total in OPCODE_FIGURE.findall(plain):
                if (int(tracked), int(total)) != (facts.opcodes_tracked, facts.opcodes_total):
                    failures.append(
                        "G4: '%s:%d' quotes %s of %s lowered opcodes, the tracker says %s"
                        % (rel, number, tracked, total, facts.opcode_figure)
                    )
            for passed, total in CTEST_BASELINE.findall(plain):
                if (int(passed), int(total)) != (facts.tests_passed, facts.tests_total):
                    failures.append(
                        "G4: '%s:%d' quotes a CTest baseline of %s/%s, the tracker says %s/%s"
                        % (rel, number, passed, total, facts.tests_passed, facts.tests_total)
                    )
            failures.extend(
                gate_g4_current_state_failures(rel, number, line, facts, profile)
            )
            if readiness_total is not None and rel != READINESS_SOURCE:
                for pattern in READINESS_STATEMENTS:
                    for quoted in pattern.findall(line):
                        if quoted != readiness_total:
                            failures.append(
                                "G4: '%s:%d' quotes %s%% AAA readiness, '%s' says %s%%"
                                % (rel, number, quoted, READINESS_SOURCE, readiness_total)
                            )

    note = "%s opcodes, %s CTest, %s markdown file(s)" % (
        facts.opcode_figure,
        facts.tests_figure,
        len(markdown),
    )
    return failures, note


def gate_g6_hits(cmake_path="CMakeLists.txt"):
    """The CTest label contract of CMakeLists.txt (issue #570)."""
    empty = {"targets": 0, "cpu": 0, "gpu": 0, "win32": 0, "linux-safe": 0, "vulkan": 0}
    if not os.path.isfile(cmake_path):
        return ["G6: '%s' is missing" % cmake_path], empty
    text = read_text(cmake_path)
    if text is None:
        return ["G6: cannot read '%s'" % cmake_path], empty
    facts = generate_status.read_tracker()
    findings, counts = check_test_labels.audit(
        text, expected_windows=facts.tests_total
    )
    return ["G6: %s" % finding for finding in findings], counts


def asset_allowlisted(rel, allowlist):
    """True when the file's exact path is an explicit G5 allowlist entry."""
    return rel in allowlist or rel.replace("\\", "/") in allowlist


def gate_g5_hits(files, allowlist=None, size_cap=None):
    """Asset-policy findings: size cap, binary magic and encoded text runs."""
    if allowlist is None:
        allowlist = ASSET_ALLOWLIST
    if size_cap is None:
        size_cap = ASSET_SIZE_CAP_BYTES
    failures = []
    for rel in files:
        if not os.path.isfile(rel):
            continue
        if asset_allowlisted(rel, allowlist):
            continue
        try:
            size = os.path.getsize(rel)
        except OSError:
            failures.append("G5: cannot stat '%s'" % rel)
            continue
        if size > size_cap:
            failures.append(
                "G5: file '%s' is %d bytes, above the %d-byte size cap"
                % (rel, size, size_cap)
            )
            continue
        try:
            with open(rel, "rb") as handle:
                data = handle.read()
        except OSError:
            failures.append("G5: cannot read '%s'" % rel)
            continue
        magic = next(
            (name for signature, name in BINARY_MAGICS if data.startswith(signature)),
            None,
        )
        if magic is not None:
            failures.append("G5: forbidden binary magic (%s) in '%s'" % (magic, rel))
            continue
        if b"\x00" in data[:BINARY_PROBE_BYTES]:
            failures.append("G5: binary content (NUL byte) in '%s'" % rel)
            continue
        text = data.decode("utf-8", errors="ignore")
        for number, line in enumerate(text.splitlines(), start=1):
            match = HEX_RUN.search(line)
            kind = "hex"
            if match is None:
                match = ENCODED_RUN.search(line)
                kind = "base64-like"
            if match is None:
                continue
            # Never echo the matched run back: the report names only its kind
            # and length, the file and the line.
            failures.append(
                "G5: %s encoded run of %d chars in '%s:%d'"
                % (kind, len(match.group(0)), rel, number)
            )
    return failures


def report(name, failures, passed_note):
    if failures:
        print("%s: FAIL (%d issue(s))" % (name, len(failures)))
        for failure in failures:
            print("  %s" % failure)
        return False
    print("%s: PASS (%s)" % (name, passed_note))
    return True


GATE_IDS = ("G1", "G2", "G3", "G4", "G5", "G6")


def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    selected = [arg.upper() for arg in args] if args else list(GATE_IDS)
    unknown = [gate for gate in selected if gate not in GATE_IDS]
    if unknown:
        print(
            "unknown gate(s): %s; valid gates are %s"
            % (", ".join(unknown), " ".join(GATE_IDS))
        )
        return 1
    try:
        files = tracked_files()
    except (OSError, subprocess.CalledProcessError):
        print("not inside a git repository: run this from the repository root")
        return 1

    ok = True
    if "G1" in selected:
        g1 = gate_g1_hits(files)
        ok = report("G1 (hygiene)", g1, "%d tracked files" % len(files)) and ok
    if "G2" in selected:
        g2, markdown_count = gate_g2_hits(files)
        ok = report("G2 (docs)", g2, "%d markdown files" % markdown_count) and ok
    if "G3" in selected:
        g3, script_count = gate_g3_hits(files)
        ok = report("G3 (scripts)", g3, "%d python tool(s)" % script_count) and ok
    if "G4" in selected:
        g4, g4_note = gate_g4_hits(files)
        ok = report("G4 (status)", g4, g4_note) and ok
    if "G5" in selected:
        g5 = gate_g5_hits(files)
        ok = report("G5 (asset policy)", g5, "%d tracked files" % len(files)) and ok
    if "G6" in selected:
        g6, g6_counts = gate_g6_hits()
        ok = report(
            "G6 (test labels)", g6, check_test_labels.format_counts(g6_counts)
        ) and ok
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
