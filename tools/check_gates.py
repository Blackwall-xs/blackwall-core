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
  G7 (wording)  : no user-facing string or document labels Blackwall as an
                  emulator (ADR 0003, CONTRIBUTING.md), with a documented
                  allowlist for the files that state the rule themselves,
                  every runner switch in docs/ENV_SWITCHES.md names a reader
                  site path that exists in the tree (issue #629), and every
                  BLACKWALL_* switch name read by a string literal in src/ or
                  include/ carries a runner switch row, a settings catalog
                  row and a warm cache classification (issue #859), with a
                  documented allowlist for test-only names and the test
                  switch table of docs/ENV_SWITCHES.md as the exclusion for
                  switches listed there.

G2 here drops the plan repository's task-front-matter check: this repository
holds runner code, not task files.

Run from anywhere inside the repository, optionally naming the gates to run:

    python tools/check_gates.py
    python tools/check_gates.py G1 G2 G3 G4 G7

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
# Per-issue note files hold the same per-PR changelog entries the three living
# docs carry, rendered into their marked regions by tools/generate_doc_notes.py.
# They quote the figures of the branch or merge they landed on, so they get the
# same current-state wording exemption as the changelog docs themselves.
CHANGELOG_NOTE_PREFIX = "docs/notes/"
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
    # docs/notes/issue-<n>.md files are fragments rendered into their target
    # document, so their relative links resolve from that document, not from
    # docs/notes/. The rendered document is in this list and is link-checked.
    markdown = [
        f
        for f in files
        if f.lower().endswith(".md")
        and os.path.isfile(f)
        and not f.replace("\\", "/").startswith(CHANGELOG_NOTE_PREFIX)
    ]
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
    if (
        rel in CHANGELOG_DOCS
        or rel.startswith(CHANGELOG_NOTE_PREFIX)
        or rel == FROZEN_BASELINE_HISTORY
    ):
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


# G7 (wording). ADR 0003 and CONTRIBUTING.md decide that Blackwall is a title
# runner, not an emulator. The patterns match that label applied to the product
# itself, never a mechanism name (an instruction decoder, a VEH handler, an API
# layer) and never the historical module path `blackwall/runtime/emulator.h`.
WORDING_FORBIDDEN = (
    re.compile(r"(?i)\bHLE\s+emulator\b"),
    re.compile(r"(?i)\bBlackwall\b[^\n]{0,60}?\bemulator\b"),
    re.compile(r"(?i)\bemulator\b[^\n]{0,60}?\bBlackwall\b"),
    re.compile(r"(?i)\bxbox\b[^\n]{0,60}?\bemulator\b"),
)

# Files that state or define the wording rule and therefore quote the forbidden
# label. Each entry carries its one-line reason; add a path here only for that.
WORDING_ALLOWLIST = {
    "CONTRIBUTING.md": "states the contribution rule that forbids the emulator label",
    "README.md": "public statement of the title-runner identity rule",
    "docs/plan/adr/0003-native-runner-no-published-build.md": "the ADR that decides the title-runner wording",
    "docs/plan/GLOSSARY.md": "defines why the emulator term does not describe Blackwall",
    "docs/plan/PLAN.md": "answers the identity question in the plan rule table",
    "tools/check_gates.py": "this gate, its docstring and its pattern table",
}

# C++ sources are scanned on their string literals only: comments and
# identifiers carry mechanism names and the historical emulator module path.
CODE_STRING_EXTENSIONS = {".cpp", ".cc", ".cxx", ".h", ".hpp", ".hxx", ".inl"}
MARKDOWN_INLINE_CODE = re.compile(r"`[^`]*`")
WORDING_MARKDOWN_LINK = re.compile(r"\[([^\]]*)\]\([^)]*\)")
PATH_TOKEN = re.compile(r"[A-Za-z0-9_.-]+(?:/[A-Za-z0-9_.-]+)+")

# G7 reader-site check: the runner switch table in docs/ENV_SWITCHES.md and the
# heading of the table that follows it.
ENV_SWITCHES_DOC = "docs/ENV_SWITCHES.md"
RUNNER_SWITCH_HEADING = "## Runner switches"
TEST_SWITCH_HEADING = "## Test and synthetic-title switches"

# G7 reverse switch drift check (issue #859). Every BLACKWALL_* name a string
# literal in src/ or include/ names is a switch the code reads; it must carry a
# row in the runner switch table of docs/ENV_SWITCHES.md, a row in the settings
# catalog and a warm cache classification. The tables are read from the source
# files that define them, so the gate needs no build.
SETTINGS_CATALOG_SOURCE = "src/runtime/settings_catalog.cpp"
WARM_MANIFEST_SOURCE = "src/gpu/warm_manifest.cpp"
SWITCH_SOURCE_ROOTS = ("src/", "include/")
SWITCH_NAME_LITERAL = re.compile(r"^BLACKWALL_[A-Z0-9_]+$")
CATALOG_ROW_NAME = re.compile(r'^\s*\{\s*"(BLACKWALL_[A-Z0-9_]+)"\s*,')
WARM_ROW_NAME = re.compile(
    r'^\s*\{\s*"(BLACKWALL_[A-Z0-9_]+)"\s*,\s*WarmEnvCacheClass::'
)
# Switches read in src/ or include/ that are test hooks only: each is listed in
# the test switch table of docs/ENV_SWITCHES.md and carries no runner switch
# row, no settings catalog row and no warm classification. Each entry carries
# its one-line reason; docs/ENV_SWITCHES.md documents the allowlist and states
# that a name is added here only for a test-only hook read from src/ or include/.
REVERSE_SWITCH_ALLOWLIST = {
    "BLACKWALL_XAUDIO2_TEST_FORCE_FALLBACK": (
        "test hook read in src/shims/xaudio2_guest.cpp and listed in the test switch table"
    ),
    "BLACKWALL_XMA_TEST_COMPLETION_HOLD_MS": (
        "test hook read in src/shims/xaudio2_guest.cpp and listed in the test switch table"
    ),
    "BLACKWALL_XMA_TEST_STALL_MS": (
        "test hook read in src/shims/xaudio2_guest.cpp and listed in the test switch table"
    ),
}


def path_allowlisted(rel, allowlist):
    """True when the file's exact path is an explicit allowlist entry."""
    return rel in allowlist or rel.replace("\\", "/") in allowlist


def asset_allowlisted(rel, allowlist):
    """True when the file's exact path is an explicit G5 allowlist entry."""
    return path_allowlisted(rel, allowlist)


def code_string_literals(text):
    """(line number, literal text) for every string literal in C++ text.

    Comments, character literals (a quoted double quote is not a string
    opener) are skipped, raw string literals are read as one literal, and so
    is any literal on a preprocessor line (the quoted include path of
    `#include "..."`).
    """
    literals = []
    index = 0
    length = len(text)
    line = 1
    while index < length:
        char = text[index]
        if char == "\n":
            line += 1
            index += 1
            continue
        if char == "/" and index + 1 < length and text[index + 1] == "/":
            newline = text.find("\n", index)
            index = length if newline < 0 else newline
            continue
        if char == "/" and index + 1 < length and text[index + 1] == "*":
            end = text.find("*/", index + 2)
            segment = text[index : end + 2] if end >= 0 else text[index:]
            line += segment.count("\n")
            index = length if end < 0 else end + 2
            continue
        if char == "'":
            cursor = index + 1
            while cursor < length:
                if text[cursor] == "\\" and cursor + 1 < length:
                    cursor += 2
                    continue
                if text[cursor] == "'" or text[cursor] == "\n":
                    break
                cursor += 1
            index = cursor + 1
            continue
        if char == "R" and index + 1 < length and text[index + 1] == '"':
            previous = text[index - 1] if index > 0 else " "
            open_paren = text.find("(", index + 2)
            newline = text.find("\n", index + 2)
            if (
                not (previous.isalnum() or previous == "_")
                and open_paren > 0
                and (newline < 0 or open_paren < newline)
            ):
                delimiter = text[index + 2 : open_paren]
                terminator = ")" + delimiter + '"'
                end = text.find(terminator, open_paren + 1)
                literal_line = line
                segment = text[index:] if end < 0 else text[index : end + len(terminator)]
                line += segment.count("\n")
                prefix = text[text.rfind("\n", 0, index) + 1 : index]
                if end >= 0 and not prefix.lstrip().startswith("#"):
                    literals.append((literal_line, text[open_paren + 1 : end]))
                index = length if end < 0 else end + len(terminator)
                continue
        if char == '"':
            literal_line = line
            prefix = text[text.rfind("\n", 0, index) + 1 : index]
            cursor = index + 1
            content = []
            while cursor < length:
                if text[cursor] == "\\" and cursor + 1 < length:
                    content.append(text[cursor : cursor + 2])
                    cursor += 2
                    continue
                if text[cursor] == '"':
                    break
                if text[cursor] == "\n":
                    line += 1
                content.append(text[cursor])
                cursor += 1
            if not prefix.lstrip().startswith("#"):
                literals.append((literal_line, "".join(content)))
            index = cursor + 1
            continue
        index += 1
    return literals


def markdown_prose_lines(text):
    """(line number, line) for markdown with inline code, links and paths removed."""
    for number, line in enumerate(text.splitlines(), start=1):
        clean = WORDING_MARKDOWN_LINK.sub(r"\1", line)
        clean = MARKDOWN_INLINE_CODE.sub("", clean)
        yield number, PATH_TOKEN.sub("", clean)


def plain_text_lines(text):
    """(line number, line) for other text files with path tokens removed."""
    for number, line in enumerate(text.splitlines(), start=1):
        yield number, PATH_TOKEN.sub("", line)


def wording_snippets(rel, text):
    """The user-facing snippets of one file the G7 wording patterns read."""
    extension = os.path.splitext(rel)[1].lower()
    if extension in CODE_STRING_EXTENSIONS:
        # A literal that names a module path (for example the switch reader
        # sites in the settings catalog) is a path, not a product label.
        return [
            (number, PATH_TOKEN.sub("", literal))
            for number, literal in code_string_literals(text)
        ]
    if extension in (".md", ".markdown"):
        return list(markdown_prose_lines(text))
    return list(plain_text_lines(text))


def gate_g7_hits(files, allowlist=None):
    """Wording findings: the forbidden product label applied to Blackwall."""
    if allowlist is None:
        allowlist = WORDING_ALLOWLIST
    failures = []
    for rel in files:
        if path_allowlisted(rel, allowlist):
            continue
        if not os.path.isfile(rel):
            continue
        text = read_text(rel)
        if text is None:
            continue
        for number, snippet in wording_snippets(rel, text):
            for pattern in WORDING_FORBIDDEN:
                match = pattern.search(snippet)
                if match is None:
                    continue
                failures.append(
                    "G7: product-identity wording '%s' in '%s:%d'"
                    % (match.group(0), rel, number)
                )
    return failures


def runner_switch_reader_sites(doc_text):
    """(switch name, reader path) pairs from the runner switch table, or None."""
    start = doc_text.find(RUNNER_SWITCH_HEADING)
    end = doc_text.find(TEST_SWITCH_HEADING)
    if start < 0 or end < 0 or end <= start:
        return None
    pairs = []
    for line in doc_text[start:end].splitlines():
        if not line.startswith("| `BLACKWALL_"):
            continue
        cells = [cell.strip() for cell in line.strip().strip("|").split("|")]
        if len(cells) < 4:
            continue
        name = cells[0].strip("`")
        for path in re.findall(r"`([^`]+)`", cells[-1]):
            pairs.append((name, path))
    return pairs


def gate_g7_reader_sites(doc_path=ENV_SWITCHES_DOC):
    """Every runner switch reader site named in docs/ENV_SWITCHES.md exists."""
    if not os.path.isfile(doc_path):
        return ["G7: '%s' is missing" % doc_path], 0
    text = read_text(doc_path)
    if text is None:
        return ["G7: cannot read '%s'" % doc_path], 0
    pairs = runner_switch_reader_sites(text)
    if pairs is None:
        return (
            ["G7: '%s' no longer carries the runner switch table headings" % doc_path],
            0,
        )
    failures = []
    for name, path in pairs:
        if not os.path.exists(path):
            failures.append(
                "G7: runner switch %s names reader site '%s' that does not exist"
                % (name, path)
            )
    return failures, len(pairs)


def switch_table_names(doc_text):
    """(runner names, test names) from the two tables of docs/ENV_SWITCHES.md.

    Returns None when the document no longer carries both table headings in
    order, the same failure shape the reader-site check reports.
    """
    start = doc_text.find(RUNNER_SWITCH_HEADING)
    middle = doc_text.find(TEST_SWITCH_HEADING)
    if start < 0 or middle < 0 or middle <= start:
        return None
    tables = ([], [])
    for index, segment in enumerate((doc_text[start:middle], doc_text[middle:])):
        for line in segment.splitlines():
            if not line.startswith("| `BLACKWALL_"):
                continue
            cells = [cell.strip() for cell in line.strip().strip("|").split("|")]
            if len(cells) < 4:
                continue
            tables[index].append(cells[0].strip("`"))
    return tables[0], tables[1]


def settings_catalog_names(text):
    """Switch names of the kCatalogRows rows in settings_catalog.cpp.

    Returns None when the kCatalogRows block is absent, and an empty list when
    the block is present with no rows.
    """
    names = None
    for line in text.splitlines():
        if names is None:
            if "kCatalogRows[]" in line:
                names = []
            continue
        if line.strip().startswith("};"):
            break
        match = CATALOG_ROW_NAME.match(line)
        if match is not None:
            names.append(match.group(1))
    return names


def warm_classified_names(text):
    """Switch names of the WarmEnvSwitchClassifications entries.

    Returns None when the classification list is absent, and an empty list when
    the list is present with no entries.
    """
    names = None
    for line in text.splitlines():
        if names is None:
            if "WarmEnvSwitchClassifications()" in line:
                names = []
            continue
        if line.strip().startswith("};"):
            break
        match = WARM_ROW_NAME.match(line)
        if match is not None:
            names.append(match.group(1))
    return names


def is_switch_source_path(rel):
    """True when a path lives under src/ or include/, relative or absolute."""
    normalised = rel.replace("\\", "/")
    if normalised.startswith("./"):
        normalised = normalised[2:]
    for root in SWITCH_SOURCE_ROOTS:
        if normalised.startswith(root) or ("/" + root) in normalised:
            return True
    return False


def switch_names_read_in_source(files):
    """{name: [(path, line)]} for BLACKWALL_* literals in src/ and include/.

    Uses the same code_string_literals scanner as the wording check, so
    comments, character literals and quoted include paths are not read. Only a
    literal that is a whole BLACKWALL_* switch name counts as a switch; a
    prefix, a sentence or a path that merely carries the letters is not one.
    """
    found = {}
    for rel in files:
        if not is_switch_source_path(rel):
            continue
        if os.path.splitext(rel)[1].lower() not in CODE_STRING_EXTENSIONS:
            continue
        if not os.path.isfile(rel):
            continue
        text = read_text(rel)
        if text is None:
            continue
        normalised = rel.replace("\\", "/")
        for number, literal in code_string_literals(text):
            if SWITCH_NAME_LITERAL.match(literal):
                found.setdefault(literal, []).append((normalised, number))
    return found


def gate_g7_reverse_switch_drift(
    files,
    doc_path=ENV_SWITCHES_DOC,
    catalog_path=SETTINGS_CATALOG_SOURCE,
    warm_path=WARM_MANIFEST_SOURCE,
    allowlist=None,
):
    """Every BLACKWALL_* switch read in src/ or include/ has all three records.

    Returns (failures, checked_names). A name that appears only in the test
    switch table of docs/ENV_SWITCHES.md, or that is in the allowlist, is a
    test-only hook and is skipped. Each miss names the switch, the first file
    and line that reads it, and the record that is missing.
    """
    if allowlist is None:
        allowlist = REVERSE_SWITCH_ALLOWLIST
    names_read = switch_names_read_in_source(files)
    if not names_read:
        return [], 0
    if not os.path.isfile(doc_path):
        return ["G7: '%s' is missing" % doc_path], 0
    doc_text = read_text(doc_path)
    if doc_text is None:
        return ["G7: cannot read '%s'" % doc_path], 0
    tables = switch_table_names(doc_text)
    if tables is None:
        return (
            ["G7: '%s' no longer carries the runner switch table headings" % doc_path],
            0,
        )
    runner_names, test_names = tables
    runner_set = set(runner_names)
    test_only = set(test_names) - runner_set

    def table_from_source(path, parse, kind):
        if not os.path.isfile(path):
            return None, "G7: '%s' is missing" % path
        text = read_text(path)
        if text is None:
            return None, "G7: cannot read '%s'" % path
        names = parse(text)
        if names is None:
            return None, "G7: '%s' carries no %s rows" % (path, kind)
        return set(names), None

    catalog_set, catalog_error = table_from_source(
        catalog_path, settings_catalog_names, "settings catalog"
    )
    if catalog_error is not None:
        return [catalog_error], 0
    warm_set, warm_error = table_from_source(
        warm_path, warm_classified_names, "warm classification"
    )
    if warm_error is not None:
        return [warm_error], 0

    failures = []
    checked = 0
    for name in sorted(names_read):
        if name in test_only or path_allowlisted(name, allowlist):
            continue
        checked += 1
        sites = sorted(names_read[name])
        where = "%s:%d" % sites[0]
        if name not in runner_set:
            failures.append(
                "G7: switch %s read at %s has no row in '%s'"
                % (name, where, doc_path)
            )
        if name not in catalog_set:
            failures.append(
                "G7: switch %s read at %s has no settings catalog row in '%s'"
                % (name, where, catalog_path)
            )
        if name not in warm_set:
            failures.append(
                "G7: switch %s read at %s has no warm cache classification in '%s'"
                % (name, where, warm_path)
            )
    return failures, checked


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


GATE_IDS = ("G1", "G2", "G3", "G4", "G5", "G6", "G7")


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
    if "G7" in selected:
        g7 = gate_g7_hits(files)
        reader_failures, reader_sites = gate_g7_reader_sites()
        drift_failures, switch_names = gate_g7_reverse_switch_drift(files)
        g7.extend(reader_failures)
        g7.extend(drift_failures)
        ok = report(
            "G7 (wording)",
            g7,
            "%d tracked file(s), %d runner switch reader site(s), "
            "%d switch name(s) read in source"
            % (len(files), reader_sites, switch_names),
        ) and ok
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
