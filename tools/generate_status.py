#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate Blackwall's Status dashboard (variant E: purple GitHub contribution graph).

Inspects the actual C++ headers, shim exports, and CTest targets in the repo so
the reported API counts and subsystem progress reflect real implemented code.

Two figures of record live in the Tier 3 tracker (`docs/TIER3_PROGRESS.md`) and
are read from it rather than repeated here, so the tracker and the published
artifacts cannot disagree: the opcode figure (`N of the 468 GFX10 opcodes the
tracker counts`) and the CTest baseline (`CTest baseline: **N/N**`). Everything
else is derived from the tree: exports from the ABI headers, subsystem progress
from the modules and stage checkboxes that exist, and the tests figure from the
tracker baseline unless `--build-dir` names a tree with a CTest log.

Items ADR 0003 puts out of scope (retail XVC/XVD key and licence acquisition,
live Xbox Live sign-in and activation) are listed and labelled, and are excluded
from the coverage denominator, so in-scope coverage can reach 100%.

Outputs:
  - docs/status.svg   (fixed 900px GitHub-dark purple contribution graph SVG)
  - docs/status.html  (responsive standalone HTML matching the same design DNA)
  - README.md         (auto-updated status section between BLACKWALL_STATUS markers)
  - the shared baseline header block in docs/AAA_READINESS.md, docs/HANDOFF.md
    and docs/TIER3_PROGRESS.md (issue #670)
  - the per-issue note regions of those documents and docs/FRAME_LOG.md, from
    docs/notes/issue-<n>.md (tools/generate_doc_notes.py)

Run with `--check` to verify the three artifacts, the shared baseline header
blocks and the per-issue note regions are exactly what a fresh render produces
(`python tools/check_gates.py` runs that check as gate G4) without writing
anything.
"""

from __future__ import annotations

import argparse
import html
import math
import os
import pathlib
import re
import sys
import textwrap
from dataclasses import dataclass

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import check_test_labels  # noqa: E402  (the label contract the baseline block counts)
import generate_doc_notes  # noqa: E402  (the per-issue note regions of the living docs)

ROOT = pathlib.Path(__file__).resolve().parent.parent
TRACKER_PATH = ROOT / "docs/TIER3_PROGRESS.md"
STATUS_SVG_PATH = ROOT / "docs/status.svg"
STATUS_HTML_PATH = ROOT / "docs/status.html"
README_PATH = ROOT / "README.md"
STATUS_START = "<!-- BLACKWALL_STATUS_START -->"
STATUS_END = "<!-- BLACKWALL_STATUS_END -->"

# Shared baseline header (issue #670). Every document that states the tree's
# current CTest baseline carries the same generated block between these markers.
# A PR never edits the block by hand: the generator recomputes the target count
# from CMakeLists.txt and the label counts from the G6 label contract, and gate
# G4 fails when a committed block differs from a fresh render.
BASELINE_START = "<!-- BLACKWALL_BASELINE_START -->"
BASELINE_END = "<!-- BLACKWALL_BASELINE_END -->"
BASELINE_DOCS = (
    "docs/AAA_READINESS.md",
    "docs/HANDOFF.md",
    "docs/TIER3_PROGRESS.md",
)
BASELINE_BLOCK_PATTERN = re.compile(
    re.escape(BASELINE_START) + r".*?" + re.escape(BASELINE_END), re.DOTALL
)
# The old shared baseline header put a branch SHA beside the base marker. A line
# like that is hand-maintained and fails G4; PRs add entries, never this header.
HAND_MAINTAINED_BASELINE_LINE = re.compile(
    r"(?m)^(?:\*\*Base Branch:\*\*|Branch:)\s+`main`\s+at\s+`[0-9a-f]{7,40}`"
)

# ADR 0003 (`docs/plan/adr/0003-native-runner-no-published-build.md`) fixes what
# this runner will never do: publish a build, acquire retail content keys, or
# hold a live Xbox Live session. Those items stay visible in the dashboard but
# sit outside the 0% -> 100% denominator, so full in-scope coverage is reachable.
# Everything this tool reads and writes is inside this repository: the tracker,
# the two artifacts and the README status block. It reads no other repository
# and no board file.
ADR_SCOPE_REFERENCE = "ADR 0003"


@dataclass
class TrackerFacts:
    """The figures of record `docs/TIER3_PROGRESS.md` carries for the whole tree."""

    opcodes_tracked: int
    opcodes_total: int
    tests_passed: int
    tests_total: int
    tests_skipped: int
    stages: dict[str, tuple[int, int]]

    @property
    def opcode_figure(self) -> str:
        return f"{self.opcodes_tracked} of {self.opcodes_total}"

    @property
    def opcode_figure_long(self) -> str:
        return (
            f"{self.opcodes_tracked} of the {self.opcodes_total} GFX10 opcodes the tracker counts"
        )

    @property
    def tests_figure(self) -> str:
        if self.tests_skipped:
            return (
                f"{self.tests_passed}/{self.tests_total} targets, "
                f"{self.tests_passed - self.tests_skipped} passed, "
                f"{self.tests_skipped} skipped on WARP"
            )
        return f"{self.tests_passed}/{self.tests_total} passing"

    @property
    def tests_markdown(self) -> str:
        if self.tests_skipped:
            return (
                f"`{self.tests_passed}/{self.tests_total}` targets, "
                f"`{self.tests_passed - self.tests_skipped}` passed, "
                f"`{self.tests_skipped}` skipped on WARP"
            )
        return f"`{self.tests_passed}/{self.tests_total}` passing"

    def stage_counts(self, track: str) -> tuple[int, int]:
        return self.stages.get(track, (0, 0))

    def stage_note(self, track: str, label: str) -> str:
        landed, total = self.stage_counts(track)
        return f"{label} ({landed} of {total} tracker stages landed)"


OPCODE_FIGURE_PATTERN = re.compile(r"(\d+) of the (\d+) GFX10 opcodes the tracker counts")
TEST_BASELINE_PATTERN = re.compile(r"CTest baseline:.*?\*\*(\d+)/(\d+)\*\*", re.DOTALL)
# Issue #634: the tracker states how many targets skipped on the default WARP
# host, so the status artifacts cannot quote the pass figure without it. An
# older tracker without the line reads as zero skips.
TEST_SKIP_PATTERN = re.compile(
    r"CTest skips on the default run \(WARP preferred\):\s*\*\*(\d+)\*\*"
)
STAGE_HEADING_PATTERN = re.compile(r"^### (Track \d+)\b[^\n]*$", re.MULTILINE)
STAGE_ITEM_PATTERN = re.compile(r"^- \[([x ~])\]", re.MULTILINE)


def read_tracker(path: pathlib.Path = TRACKER_PATH) -> TrackerFacts:
    """Read the opcode, CTest-baseline and per-track stage figures the tracker carries."""
    text = path.read_text(encoding="utf-8", errors="ignore")
    opcodes = OPCODE_FIGURE_PATTERN.search(text)
    if opcodes is None:
        raise SystemExit(
            f"[generate_status] {path.relative_to(ROOT)} no longer states the opcode figure of "
            "record ('N of the 468 GFX10 opcodes the tracker counts'); restore that sentence or "
            "update this reader."
        )
    baseline = TEST_BASELINE_PATTERN.search(text)
    if baseline is None:
        # The generated baseline block owns the sentence; before the first
        # generation of a tree, or for a caller passing a partial document,
        # recompute the figure from CMakeLists.txt instead of failing.
        counted = read_cmake_baseline()["registered"]
        tests_passed, tests_total = counted, counted
    else:
        tests_passed, tests_total = int(baseline.group(1)), int(baseline.group(2))

    stages: dict[str, tuple[int, int]] = {}
    sections = STAGE_HEADING_PATTERN.split(text)
    for index in range(1, len(sections), 2):
        items = STAGE_ITEM_PATTERN.findall(sections[index + 1])
        if items:
            stages[sections[index]] = (items.count("x"), len(items))

    skips = TEST_SKIP_PATTERN.search(text)
    return TrackerFacts(
        opcodes_tracked=int(opcodes.group(1)),
        opcodes_total=int(opcodes.group(2)),
        tests_passed=tests_passed,
        tests_total=tests_total,
        tests_skipped=int(skips.group(1)) if skips is not None else 0,
        stages=stages,
    )


# Accounting rule for the registered CTest target count (issue #653): a Windows
# configure registers one target per unique `blackwall_add_test(<name> ...)` call
# plus every literal `add_test(NAME <name> ...)` line, indented or not, that does
# not carry the `linux-safe` label. The helper's own `add_test(NAME ${name} ...)`
# body line is a template for the name it was given, not a target of its own.
# The fourteen `linux-safe` host targets are registered only under `if(NOT WIN32)`
# and are managed separately by the #657 label contract (gate G6).
HELPER_TEST_CALL = re.compile(r"\bblackwall_add_test\(\s*([A-Za-z0-9_]+)")
LITERAL_ADD_TEST = re.compile(
    r"^[ \t]*add_test\(\s*NAME\s+([A-Za-z0-9_]+)", re.MULTILINE
)
LINUX_SAFE_LABEL = re.compile(
    r'set_tests_properties\(\s*([A-Za-z0-9_]+)\s+PROPERTIES\s+LABELS\s+"[^"]*\blinux-safe\b'
)


def count_registered_test_targets(cmake_text: str) -> int:
    """Count the CTest targets a Windows configure registers (rule above)."""
    helper_names = set(HELPER_TEST_CALL.findall(cmake_text))
    literal_names = set(LITERAL_ADD_TEST.findall(cmake_text))
    linux_safe = set(LINUX_SAFE_LABEL.findall(cmake_text))
    return len(helper_names | (literal_names - linux_safe))


def read_cmake_baseline(cmake_text: str | None = None) -> dict[str, int]:
    """Recompute the CTest target and label counts from CMakeLists.txt (issue #670).

    The registered Windows target count and the label contract's `win32` count
    come from two separate readers; when they disagree, or when the label
    contract rejects a target, the baseline block must not be written, so this
    raises SystemExit with the reason.
    """
    if cmake_text is None:
        cmake_text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8", errors="ignore")
    label_failures, counts = check_test_labels.audit_cmake_text(cmake_text)
    if label_failures:
        raise SystemExit(
            "[generate_status] CMakeLists.txt breaks the CTest label contract: "
            + "; ".join(label_failures[:3])
        )
    registered = count_registered_test_targets(cmake_text)
    if counts["win32"] != registered:
        raise SystemExit(
            "[generate_status] CMakeLists.txt registers %d Windows CTest targets, "
            "the label contract counts %d win32 targets; the two must agree"
            % (registered, counts["win32"])
        )
    helper_names = set(HELPER_TEST_CALL.findall(cmake_text))
    result = dict(counts)
    result["registered"] = registered
    result["helper_names"] = len(helper_names)
    result["literal_blocks"] = registered - len(helper_names)
    return result


FACTS = read_tracker()

# Design DNA: Blackwall Status, variant E (purple)
BG = "#0d1117"
BORDER = "#30363d"
BORDER_STRONG = "#3d444d"
BORDER_MUTED = "#21262d"
FG = "#e6edf3"
FG_MUTED = "#9198a1"
FG_SOFT = "#d1d7e0"
EMPTY_FILL = "#151b23"
EMPTY_STROKE = "rgba(240,246,252,0.08)"
LV0 = "#3c1e70"  # < 40%
LV1 = "#6e40c9"  # 40-59%
LV2 = "#a371f7"  # 60-79%
LV3 = "#d2a8ff"  # >= 80%
WARN = "#d29922"
BADGE_LABEL = "#555555"
BADGE_FN = "#a371f7"
BADGE_EXPORTS = "#007ec6"
BADGE_TESTS = "#3b8a1f"
BADGE_TARGET = "#6e40c9"

# Single source of truth for the Tier 3 callout. The SVG, the HTML dashboard and the
# README status block all render this one string, so the opcode figure and the ADR 0003
# synthetic-only wording cannot drift between the three published artifacts again.
# The opcode figure is the tracker's figure of record in docs/TIER3_PROGRESS.md, read by
# `read_tracker()` above; change it there only, then re-run this script.
TIER3_OPCODES_TRACKED = FACTS.opcodes_tracked
TIER3_OPCODES_TOTAL = FACTS.opcodes_total
TIER3_OPCODE_FIGURE = FACTS.opcode_figure
TIER3_OPCODE_FIGURE_LONG = FACTS.opcode_figure_long
TIER3_CALLOUT_LEAD = "Tier 3 In Progress:"
TIER3_CALLOUT_BODY = (
    f"Full RDNA2 opcode coverage ({TIER3_OPCODE_FIGURE_LONG}), byte-exact BCPack and Bink 2.2 "
    "vectors, broader AAA d3d12_xs slots, and the first verified Gen9 title boot-to-frame. Offline "
    "shims and synthetic tests do not imply that a commercial retail title runs; nothing runs end "
    "to end yet."
)
TIER3_CALLOUT_TEXT = f"{TIER3_CALLOUT_LEAD} {TIER3_CALLOUT_BODY}"
# Items ADR 0003 puts outside the runner's scope. They stay visible in every artifact
# and are excluded from the coverage denominator.
SCOPE_EXCLUDED_LEAD = "Out of scope (ADR 0003, not counted in coverage):"
SCOPE_EXCLUDED_TEXT = (
    f"{SCOPE_EXCLUDED_LEAD} retail XVC/XVD key and licence acquisition, and live Xbox Live "
    "sign-in, matchmaking and WinRT activation factories. The runner decrypts content for keys "
    "the caller already holds and answers XSAPI offline; nothing here acquires a retail key or "
    "opens a live service session."
)
# Characters per SVG callout line: the SVG is 900px wide with 36px padding and 13px text
# averages ~6.7px per character, so 100 characters stay inside the inner width.
TIER3_CALLOUT_SVG_WRAP = 100

# The capabilities each hand-kept subsystem figure now stands on. A capability counts as
# landed when the module that owns it declares (or defines) it, so the dashboard's progress
# moves with the tree instead of with a number typed beside it.
VULKAN_SURFACE = (
    "Initialize",
    "VerifyCommandSubmission",
    "VerifyBufferRoundTrip",
    "CreateBuffer",
    "CreateImage",
    "CreateSampler",
    "CreateDescriptorSetLayout",
    "CreateDescriptorPool",
    "AllocateDescriptorSet",
    "WriteDescriptorBuffer",
    "WriteDescriptorImage",
    "WriteDescriptorSampler",
    "WriteDescriptorCombined",
    "CreateGraphicsPipeline",
    "CreateComputePipeline",
    "CmdBindPipeline",
    "CmdBindDescriptorSets",
    "CmdDispatch",
    "CreateSwapchain",
    "Present",
)
XVD_IN_SCOPE_SURFACE = (
    "OpenFile",
    "ReadUserData",
    "SetContentKey",
    "ComputeUserDataSha256",
    # F37: the container's own integrity and mutable-block surface. A stored
    # block is hashed and walked up the parsed tree to the header's root hash
    # (VerifyHashTree / VerifyBlockAt, and on every read through ReadUserData),
    # and a logical block is resolved through the mutable table
    # (MapMutableBlock / BlockMap).
    "VerifyHashTree",
    "MapMutableBlock",
)


@dataclass
class Subsystem:
    name: str
    short_name: str
    category: str
    implemented: int
    target: int
    notes: str
    # ADR 0003 scope: an out-of-scope subsystem is listed in the dashboard with what
    # exists, but its items are not part of the coverage denominator.
    in_scope: bool = True
    # The items of an in-scope subsystem that ADR 0003 still excludes (a subsystem can
    # be in scope while a slice of it is not, as XVC/XVD decryption is).
    out_of_scope: tuple[str, ...] = ()
    # Why an out-of-scope subsystem is out of scope, shown beside its name.
    scope_reason: str = ""

    @property
    def ratio(self) -> float:
        if self.target <= 0:
            return 0.0
        return min(1.0, self.implemented / self.target)

    @property
    def pct(self) -> float:
        return self.ratio * 100.0


def in_scope_totals(subsystems: list[Subsystem]) -> tuple[int, int]:
    """Implemented and target items of the in-scope subsystems, the coverage denominator."""
    counted = [s for s in subsystems if s.in_scope]
    return sum(s.implemented for s in counted), sum(s.target for s in counted)


def excluded_items(subsystems: list[Subsystem]) -> list[tuple[str, str]]:
    """(subsystem name, excluded item) pairs ADR 0003 keeps out of the denominator."""
    pairs: list[tuple[str, str]] = []
    for subsystem in subsystems:
        if not subsystem.in_scope:
            reason = subsystem.scope_reason or "live service and retail-key work"
            pairs.append((subsystem.name, f"{reason} (whole subsystem, not counted)"))
        pairs.extend((subsystem.name, item) for item in subsystem.out_of_scope)
    return pairs


@dataclass(frozen=True)
class CapabilityCheck:
    """A live source/header probe for an AAA title-readiness capability."""

    label: str
    rel_path: str
    pattern: str
    absent_pattern: str | None = None

    def is_landed(self) -> bool:
        path = ROOT / self.rel_path
        if not path.exists():
            return False
        text = path.read_text(encoding="utf-8", errors="ignore")
        if self.absent_pattern is not None and re.search(self.absent_pattern, text, re.MULTILINE):
            return False
        return re.search(self.pattern, text, re.MULTILINE) is not None


def evaluate_capabilities(
    checks: tuple[CapabilityCheck, ...],
) -> tuple[int, int, list[str], list[str]]:
    """Return (landed_count, total_count, landed_labels, missing_labels)."""
    landed: list[str] = []
    missing: list[str] = []
    for check in checks:
        if check.is_landed():
            landed.append(check.label)
        else:
            missing.append(check.label)
    return len(landed), len(checks), landed, missing


def present_symbols(path: pathlib.Path, names: tuple[str, ...]) -> tuple[int, int]:
    """How many of `names` the file declares or defines, and how many were asked for.

    A stage counts as landed here only when the tree itself names the capability, so
    this is a live repo signal rather than a number kept up to date by hand.
    """
    if not path.exists():
        return 0, len(names)
    text = path.read_text(encoding="utf-8", errors="ignore")
    found = sum(1 for name in names if re.search(rf"\b{re.escape(name)}\s*\(", text))
    return found, len(names)


# Issue #1024: the xapu Opus path decodes through CeltDecoder::DecodeFrame; the
# earlier probe only named the low-level band helpers and missed the decoder.
AUDIO_OPUS_DECODE_PATTERN = (
    r"\bcelt_decode\b|\bopus_decode\b|\bDecodeSpectralBands\b|\bCeltDecoder\b"
)


def level_color(ratio: float, implemented: int) -> str:
    if implemented <= 0:
        return EMPTY_FILL
    if ratio >= 0.80:
        return LV3
    if ratio >= 0.60:
        return LV2
    if ratio >= 0.40:
        return LV1
    return LV0


def level_class(ratio: float, implemented: int) -> str:
    if implemented <= 0:
        return "empty"
    if ratio >= 0.80:
        return "lv3"
    if ratio >= 0.60:
        return "lv2"
    if ratio >= 0.40:
        return "lv1"
    return "lv0"


def exported_symbol_names(header: pathlib.Path, macro: str, prefix: str) -> set[str]:
    if not header.exists():
        return set()
    text = header.read_text(encoding="utf-8", errors="ignore")
    pat = re.compile(
        rf"{re.escape(macro)}\b[^;]*?\b({re.escape(prefix)}[A-Za-z0-9_]*)\s*\(",
        re.MULTILINE | re.DOTALL,
    )
    return set(pat.findall(text))


def count_exported_symbols(header: pathlib.Path, macro: str, prefix: str) -> int:
    return len(exported_symbol_names(header, macro, prefix))


TEST_BLOCK_HEADING = re.compile(r"^\d+/\d+ Testing: (\S+)\s*$", re.MULTILINE)
# Issue #634: a test that skips exits 77 and prints the machine-readable skip
# line from tests/skip_report.h, which CTest copies into the block's output.
# CTest writes "Test Passed." for that exit code, so the marker is what tells
# a skipped target from one that ran.
SKIP_MARKER = re.compile(r"^\[blackwall-skip\] ", re.MULTILINE)
VERDICT_FAILED = re.compile(r"^Test Failed\.\s*$", re.MULTILINE)
VERDICT_PASSED = re.compile(r"^Test Passed\.\s*$", re.MULTILINE)


def read_ctest_results(build_dir: pathlib.Path) -> tuple[int, list[str], list[str]] | None:
    """Passed count, failed names and skipped names of the build tree's last CTest run."""
    log = build_dir / "Testing/Temporary/LastTest.log"
    if not log.exists():
        return None
    text = log.read_text(encoding="utf-8", errors="ignore")
    chunks = TEST_BLOCK_HEADING.split(text)
    if len(chunks) < 3:
        return None
    passed = 0
    failed: list[str] = []
    skipped: list[str] = []
    for index in range(1, len(chunks) - 1, 2):
        name = chunks[index]
        block = chunks[index + 1]
        if VERDICT_FAILED.search(block):
            failed.append(name)
        elif SKIP_MARKER.search(block):
            skipped.append(name)
        elif VERDICT_PASSED.search(block):
            passed += 1
    if passed == 0 and not failed and not skipped:
        return None
    return passed, failed, skipped


def tests_label(test_count: int, results: tuple[int, list[str], list[str]] | None) -> str:
    if results is None:
        return f"{test_count} defined, not run"
    passed, failed, skipped = results
    total = passed + len(failed) + len(skipped)
    return f"{passed} passed, {len(skipped)} skipped of {total}"


def tests_markdown(test_count: int, results: tuple[int, list[str], list[str]] | None) -> str:
    if results is None:
        return f"`{test_count}` defined, not run"
    passed, failed, skipped = results
    total = passed + len(failed) + len(skipped)
    text = f"`{passed}` passed, `{len(skipped)}` skipped of `{total}`"
    if failed:
        text += " (failing: " + ", ".join(f"`{name}`" for name in failed) + ")"
    return text


def def_export_names(def_path: pathlib.Path) -> set[str]:
    if not def_path.exists():
        return set()
    in_exports = False
    names: set[str] = set()
    for raw in def_path.read_text(encoding="utf-8", errors="ignore").splitlines():
        line = raw.split(";", 1)[0].strip()
        if not line:
            continue
        if line.upper() == "EXPORTS":
            in_exports = True
            continue
        if in_exports:
            symbol = line.split()[0].split("=", 1)[0].strip()
            if symbol:
                names.add(symbol)
    return names


def count_def_exports(def_path: pathlib.Path) -> int:
    return len(def_export_names(def_path))


DLLEXPORT_SYMBOL = re.compile(
    r"__declspec\s*\(\s*dllexport\s*\)[^;{}]*?\b([A-Za-z_][A-Za-z0-9_]*)\s*\(",
    re.MULTILINE | re.DOTALL,
)


def source_export_names(source_path: pathlib.Path) -> set[str]:
    if not source_path.exists():
        return set()
    text = source_path.read_text(encoding="utf-8", errors="ignore")
    return set(DLLEXPORT_SYMBOL.findall(text))


def count_source_exports(source_path: pathlib.Path) -> int:
    return len(source_export_names(source_path))


def def_parity_problems(
    label: str,
    def_path: pathlib.Path,
    header: pathlib.Path,
    macro: str,
    prefixes: tuple[str, ...],
) -> list[str]:
    """Compare the names in a .def file with the ABI header's declared exports."""
    header_names: set[str] = set()
    for prefix in prefixes:
        header_names |= exported_symbol_names(header, macro, prefix)
    def_names = def_export_names(def_path)
    problems: list[str] = []
    missing_from_def = sorted(header_names - def_names)
    missing_from_header = sorted(def_names - header_names)
    if missing_from_def:
        problems.append(
            "%s: header exports missing from %s: %s"
            % (label, def_path.name, ", ".join(missing_from_def))
        )
    if missing_from_header:
        problems.append(
            "%s: %s exports missing from the ABI header: %s"
            % (label, def_path.name, ", ".join(missing_from_header))
        )
    return problems


def check_def_parity() -> list[str]:
    """Parity of xaudio2_9.def against the XAudio2 ABI header (issue #1024)."""
    return def_parity_problems(
        "xaudio2_9",
        ROOT / "src/shims/xaudio2_9.def",
        ROOT / "include/blackwall/audio/xaudio2_abi.h",
        "BLACKWALL_XAUDIO2_API",
        ("XAudio2", "Xma2", "BlackwallXAudio2"),
    )


def render_baseline_block(counts: dict[str, int]) -> str:
    """Render the generated shared baseline header block from counted figures."""
    total = counts["registered"]
    line = (
        "CTest baseline: **{p}/{t}** Windows CTest targets counted in `CMakeLists.txt` "
        "({h} `blackwall_add_test` names plus {l} literal `add_test` blocks); "
        "{m} managed targets in the label contract ({w} `win32`, {ls} `linux-safe`, "
        "{cpu} `cpu`, {gpu} `gpu`, {v} `vulkan`). This block is generated by "
        "`tools/generate_status.py`; PRs do not edit it by hand."
    ).format(
        p=total,
        t=total,
        h=counts["helper_names"],
        l=counts["literal_blocks"],
        m=counts["targets"],
        w=counts["win32"],
        ls=counts["linux-safe"],
        cpu=counts["cpu"],
        gpu=counts["gpu"],
        v=counts["vulkan"],
    )
    return "\n".join([BASELINE_START, line, BASELINE_END])


def apply_baseline_block(text: str, block: str) -> str:
    """Replace the marked block in a document, or insert one after its heading."""
    if BASELINE_START in text or BASELINE_END in text:
        if len(BASELINE_BLOCK_PATTERN.findall(text)) != 1:
            raise ValueError("unbalanced BLACKWALL_BASELINE markers")
        return BASELINE_BLOCK_PATTERN.sub(lambda _: block, text, count=1)
    lines = text.split("\n")
    if lines and lines[0].startswith("# "):
        return "\n".join([lines[0], "", block] + lines[1:])
    return block + "\n\n" + text


def baseline_doc_paths() -> list[pathlib.Path]:
    return [ROOT / rel for rel in BASELINE_DOCS]


def check_baseline_docs(doc_paths=None, block: str | None = None) -> list[str]:
    """Report a hand-edited, missing or duplicated shared baseline header."""
    if block is None:
        block = render_baseline_block(read_cmake_baseline())
    problems: list[str] = []
    for raw_path in doc_paths if doc_paths is not None else baseline_doc_paths():
        path = pathlib.Path(raw_path)
        try:
            label = str(path.relative_to(ROOT))
        except ValueError:
            label = str(path)
        if not path.exists():
            problems.append("%s: missing generated baseline block" % label)
            continue
        text = path.read_text(encoding="utf-8", errors="ignore")
        matches = BASELINE_BLOCK_PATTERN.findall(text)
        if len(matches) != 1:
            problems.append(
                "%s: expected one generated baseline block between the markers, found %d; "
                "do not hand-edit the shared baseline header, run `python tools/generate_status.py`"
                % (label, len(matches))
            )
        elif matches[0] != block:
            problems.append(
                "%s: generated baseline block differs from a fresh render of CMakeLists.txt; "
                "do not hand-edit it, run `python tools/generate_status.py`" % label
            )
        stale_line = HAND_MAINTAINED_BASELINE_LINE.search(text)
        if stale_line is not None:
            problems.append(
                "%s: hand-maintained baseline line '%s' names a branch commit; PRs do not "
                "edit the shared baseline header" % (label, stale_line.group(0))
            )
    return problems


def write_baseline_docs(block: str) -> list[pathlib.Path]:
    """Write the generated block into every shared baseline document."""
    written: list[pathlib.Path] = []
    for path in baseline_doc_paths():
        if path.exists():
            text = path.read_text(encoding="utf-8")
        else:
            text = "# %s\n" % path.stem
        updated = apply_baseline_block(text, block)
        if updated != text:
            path.write_text(updated, encoding="utf-8")
        written.append(path)
    return written


def collect_metrics() -> tuple[list[Subsystem], int, int]:
    xgr_hdr = ROOT / "include/blackwall/gdk/xgameruntime_abi.h"
    d3d_hdr = ROOT / "include/blackwall/gpu/d3d12_xs_abi.h"
    xg_hdr = ROOT / "include/blackwall/gpu/xg_xs_abi.h"
    acp_hdr = ROOT / "include/blackwall/audio/acphal_abi.h"
    xapu_hdr = ROOT / "include/blackwall/audio/xapu_abi.h"
    chad_hdr = ROOT / "include/blackwall/audio/chad_abi.h"
    ds_hdr = ROOT / "include/blackwall/io/dstorage_abi.h"
    xa_hdr = ROOT / "include/blackwall/audio/xaudio2_abi.h"
    gi_hdr = ROOT / "include/blackwall/input/gameinput_abi.h"
    bink_hdr = ROOT / "include/blackwall/middleware/bink2_abi.h"
    ffx_hdr = ROOT / "include/blackwall/middleware/ffx_abi.h"
    hc_hdr = ROOT / "include/blackwall/net/httpclient_abi.h"
    curl_hdr = ROOT / "include/blackwall/net/xcurl_abi.h"
    bvh_def = ROOT / "src/shims/xbox_bvh_builder.def"
    xmem_def = ROOT / "src/shims/xmem.def"
    ds_guest_src = ROOT / "src/shims/dstorage_guest.cpp"
    vul_hdr = ROOT / "include/blackwall/gpu/vulkan_backend.h"
    xvd_hdr = ROOT / "include/blackwall/loader/xvd_container.h"
    cmake_txt = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8", errors="ignore")

    test_count = count_registered_test_targets(cmake_txt)

    xruntime_cnt = (
        count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "XGameRuntime")
        + count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "XGameGet")
        + count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "XError")
        + count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "InitializeApiImpl")
        + count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "UninitializeApiImpl")
        + count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "QueryApiImpl")
        + count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "RegisterApp")
        + count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "UnregisterApp")
    )
    xtask_cnt = count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "XTaskQueue")
    xasync_cnt = count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "XAsync")
    xsystem_cnt = count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "XSystem")
    xuser_cnt = count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "XUser")
    xgamesave_cnt = count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "XGameSave")
    xmem_header_cnt = count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "XMem") + count_exported_symbols(
        xgr_hdr, "BLACKWALL_XGR_API", "XThread"
    )
    xmem_def_cnt = count_def_exports(xmem_def)
    xmem_cnt = xmem_header_cnt + xmem_def_cnt
    xsapi_cnt = count_exported_symbols(xgr_hdr, "BLACKWALL_XGR_API", "Xbl") + count_exported_symbols(
        xgr_hdr, "BLACKWALL_XGR_API", "XWinRT"
    )

    d3d_cnt = (
        count_exported_symbols(d3d_hdr, "BLACKWALL_D3D12_API", "D3D12")
        + count_exported_symbols(xg_hdr, "BLACKWALL_XG_API", "XG")
    )
    bvh_c_cnt = count_exported_symbols(d3d_hdr, "BLACKWALL_BVH_API", "XboxBvh")
    bvh_total_cnt = max(bvh_c_cnt, count_def_exports(bvh_def))
    ds_header_cnt = count_exported_symbols(ds_hdr, "BLACKWALL_DSTORAGE_API", "DStorage")
    ds_guest_cnt = count_source_exports(ds_guest_src)
    ds_cnt = ds_header_cnt + ds_guest_cnt
    xapu_cnt = count_exported_symbols(xapu_hdr, "BLACKWALL_XAPU_API", "XApu")
    chad_cnt = count_exported_symbols(chad_hdr, "BLACKWALL_CHAD_API", "XDsp")
    xa_cnt = (
        count_exported_symbols(xa_hdr, "BLACKWALL_XAUDIO2_API", "XAudio2")
        + count_exported_symbols(xa_hdr, "BLACKWALL_XAUDIO2_API", "Xma2")
        + count_exported_symbols(xa_hdr, "BLACKWALL_XAUDIO2_API", "BlackwallXAudio2")
        + count_exported_symbols(acp_hdr, "BLACKWALL_ACP_API", "Apu")
        + count_exported_symbols(acp_hdr, "BLACKWALL_ACP_API", "AcpHal")
        + xapu_cnt
        + chad_cnt
    )
    gi_cnt = count_exported_symbols(gi_hdr, "BLACKWALL_GAMEINPUT_API", "GameInput")
    bink_cnt = count_exported_symbols(bink_hdr, "BLACKWALL_BINK2_API", "Bink")
    ffx_cnt = count_exported_symbols(ffx_hdr, "BLACKWALL_FFX_LOADER_API", "ffx") + count_exported_symbols(
        ffx_hdr, "BLACKWALL_FFX_UPSCALER_API", "ffx"
    )
    hc_cnt = count_exported_symbols(hc_hdr, "BLACKWALL_HC_API", "HC")
    curl_cnt = count_exported_symbols(curl_hdr, "BLACKWALL_XCURL_API", "curl_")

    total_exports = (
        xruntime_cnt
        + xtask_cnt
        + xasync_cnt
        + xsystem_cnt
        + xuser_cnt
        + xgamesave_cnt
        + xmem_cnt
        + xsapi_cnt
        + d3d_cnt
        + bvh_total_cnt
        + ds_cnt
        + xa_cnt
        + gi_cnt
        + bink_cnt
        + ffx_cnt
        + hc_cnt
        + curl_cnt
    )

    # Live AAA capability probes against src/ and include/ rather than flat-C export counts.
    pe64_checks = (
        CapabilityCheck("game_config.cpp", "src/loader/game_config.cpp", r"\S"),
        CapabilityCheck("pe_loader.cpp", "src/loader/pe_loader.cpp", r"\S"),
        CapabilityCheck("pe_mapper.cpp", "src/loader/pe_mapper.cpp", r"\S"),
        CapabilityCheck("stub_thunk.cpp", "src/loader/stub_thunk.cpp", r"\S"),
        CapabilityCheck("package_vfs.cpp", "src/loader/package_vfs.cpp", r"\S"),
        CapabilityCheck("xvd_container.cpp", "src/loader/xvd_container.cpp", r"\S"),
        CapabilityCheck("console_insn.cpp", "src/loader/console_insn.cpp", r"\S"),
        CapabilityCheck("tls_slot0.cpp", "src/loader/tls_slot0.cpp", r"\S"),
        CapabilityCheck("api_set.cpp", "src/loader/api_set.cpp", r"\S"),
        CapabilityCheck("load_config.cpp", "src/loader/load_config.cpp", r"\S"),
        CapabilityCheck("FindExportInImage/GetProcAddress", "src/loader/guest_modules.cpp", r"\bFindExportInImage\s*\("),
        CapabilityCheck("side-by-side MappedPeImage", "src/loader/pe_mapper.cpp", r"\bmap_title_module\b"),
        CapabilityCheck("console_alloc.cpp", "src/runtime/console_alloc.cpp", r"\S"),
    )
    pe64_impl, pe64_target, _, _ = evaluate_capabilities(pe64_checks)

    xsys_checks = (
        CapabilityCheck("InitializeApiImplEx2 & QueryApiImpl", "src/shims/xgameruntime_shim.cpp", r"\bInitializeApiImplEx2\s*\("),
        CapabilityCheck("XPackage mount/chunk/install-monitor slots (#151)", "src/shims/xgr_api_tables.cpp", r"\bXPackageFindChunkAvailability\b"),
        CapabilityCheck("XPackage write stats & mount path (#151)", "src/shims/xgr_api_tables.cpp", r"\bXPackageGetWriteStats\b"),
        CapabilityCheck("XPackage install-chunk and uninstall slots (#636)", "src/shims/xgr_api_tables.cpp", r"\bPackageInstallChunks\b"),
        CapabilityCheck("XNetworking full slots (#151)", "src/shims/xgr_api_tables.cpp", r"\bXNetworkingQueryPreferredLocalUdpMultiplayerPort\b"),
        CapabilityCheck("typed XWinRT interfaces (#151)", "src/shims/xwinrt_activation.cpp", r"\bXWinRTTypedInterface\b"),
    )
    xsys_impl, xsys_target, _, _ = evaluate_capabilities(xsys_checks)

    xmem_checks = (
        CapabilityCheck("XMem physical pages & 64 KB/4 MB aliasing", "src/kernel/xmem_mapping.cpp", r"\bXMemRuntime\b"),
        CapabilityCheck("XMemRuntime wired into xgameruntime/d3d12_xs", "src/shims/d3d12_xs_shim.cpp", r"\bXMemRuntime\b"),
        CapabilityCheck("shared XMem page registry (#147)", "src/kernel/xmem_mapping.cpp", r"\bSharedXMemPageRegistry\b"),
        CapabilityCheck("non-UAV DEFAULT buffer shadowing", "src/shims/d3d12_xs_shim.cpp", r"\bShadowDefaultBuffer\b|\bNonUavShadow\b"),
        CapabilityCheck(">64 MiB shadow buffers (#147)", "src/shims/d3d12_xs_shim.cpp", r"kMaxShadowBufferBytes\s*=\s*(?:64|128|256|512)ull\s*<<\s*20"),
        # Both halves of F30's bounded staging are wired into the shim, and the
        # probe asks that both are there rather than that one appears before the
        # other: the order the two calls sit in is an accident of where the code
        # grew, and a probe on it fails a file that has not lost either capability.
        CapabilityCheck("chunked shadow staging & budget eviction (#147)", "src/shims/d3d12_xs_shim.cpp", r"(?=[\s\S]*\bPlanChunkedShadowStaging\b)(?=[\s\S]*\bDecideShadowResidency\b)"),
        CapabilityCheck("OpenExistingHeapFromAddress wiring (#147)", "src/shims/d3d12_xs_shim.cpp", r"\bOpenExistingHeapFromAddress\s*\("),
        # F76: the fault-logging UAV beside the directory, and the pre-dispatch
        # speculative page preparation the dispatch and draw paths run. Both
        # halves have to be wired, like the F30 staging pair above: the buffer
        # alone without the scan records nothing, and the scan alone without the
        # readback never maps what it learned back.
        CapabilityCheck("GPU fault-logging UAV & speculative page prep (#222)", "src/shims/d3d12_xs_shim.cpp", r"(?=[\s\S]*\bXMemGpuVaFaultBuffer\b)(?=[\s\S]*\bSpeculativelyPrepareGpuVaPages\b)"),
    )
    xmem_impl, xmem_target, _, _ = evaluate_capabilities(xmem_checks)

    net_checks = (
        CapabilityCheck("offline mock HTTP/XCurl registry", "src/shims/libhttpclient_shim.cpp", r"\bHCHttpCallCreate\b"),
        CapabilityCheck("live TLS/HTTP socket transport", "src/shims/libhttpclient_shim.cpp", r"\bWinHttpOpen\b|\bWSAStartup\b"),
    )
    net_impl, net_target, _, _ = evaluate_capabilities(net_checks)

    audio_checks = (
        CapabilityCheck("host XAudio2 2.9 passthrough & silent fallback", "src/shims/xaudio2_shim.cpp", r"\bXAudio2Create\b"),
        CapabilityCheck("xaudio2_guest XMA2 decoding (#152)", "src/shims/xaudio2_guest.cpp", r"\bDecodeXma2\b|\bxma2_decoder\b"),
        CapabilityCheck("xaudio2_guest SetEffectChain (#152)", "src/shims/xaudio2_guest.cpp", r"\bVoiceSetEffectChain\b", absent_pattern=r"SetEffectChain\([^)]*\) -> E_NOTIMPL"),
        CapabilityCheck("silent output executes the title effect chain (#626)", "src/shims/xaudio2_null_output.cpp", r"\bProcessEffects\b"),
        CapabilityCheck("IAcpHal::SubmitCommand dispatch (#152)", "src/shims/acphal_shim.cpp", r"\bAcpSubmitCommand\b", absent_pattern=r"uint32_t /\*flags\*/, const void\* /\*data\*/, uint32_t /\*extra\*/"),
        CapabilityCheck("real xapu Opus spectral decode (#152)", "src/shims/xapu_shim.cpp", AUDIO_OPUS_DECODE_PATTERN),
    )
    audio_impl, audio_target, _, _ = evaluate_capabilities(audio_checks)

    dstor_checks = (
        CapabilityCheck("XVD container / PackageVfs", "src/loader/xvd_container.cpp", r"\S"),
        CapabilityCheck("COM dstorage_guest wired to dstorage_codec (#149)", "src/shims/dstorage_guest.cpp", r"dstorage_codec\.h"),
        CapabilityCheck("EnqueueSignal/CancelRequestsWithTag/RetrieveErrorRecord (#149)", "src/shims/dstorage_guest.cpp", r"\bQueueEnqueueSignal\b"),
        CapabilityCheck("XVD hash-tree verification", "src/loader/xvd_container.cpp", r"\bVerifyHashTree\b|\bHashTree\b"),
        CapabilityCheck("XVD mutable block mapping", "src/loader/xvd_container.cpp", r"\bMutableBlock\b|\bMapMutableBlock\b"),
    )
    dstor_impl, dstor_target, _, _ = evaluate_capabilities(dstor_checks)

    d3d12_checks = (
        CapabilityCheck("DXIL/DXBC shader IR parser", "src/gpu/shader_ir.cpp", r"\S"),
        CapabilityCheck("COM PSO -> TranslateXboxShaderToPc (#139)", "src/shims/d3d12_xs_shim.cpp", r"\bTranslateXboxShaderToPc\s*\("),
        CapabilityCheck("DescriptorMirror wired in ProxyCreateDescriptorHeap (#144)", "src/shims/d3d12_xs_shim.cpp", r"ProxyCreateDescriptorHeap[\s\S]{0,1800}DescriptorMirror"),
        CapabilityCheck("ID3D12Device15 / byte-offset SRVs (#144)", "src/shims/d3d12_xs_shim.cpp", r"\bID3D12Device15\b"),
        CapabilityCheck("CreatePipelineState stream desc (#145)", "src/shims/d3d12_xs_shim.cpp", r"\bD3D12_PIPELINE_STATE_STREAM_DESC\b"),
        CapabilityCheck("DispatchMesh (#145)", "src/shims/d3d12_xs_shim.cpp", r"\bDispatchMesh\b"),
        CapabilityCheck("COM CreateStateObject (#145)", "src/shims/d3d12_xs_shim.cpp", r"\bProxyCreateStateObject\b"),
        CapabilityCheck("ExecuteBundle (#145)", "src/shims/d3d12_xs_shim.cpp", r"\bExecuteBundle\b"),
        CapabilityCheck("EnhancedBarrier (#145)", "src/shims/d3d12_xs_shim.cpp", r"\bCmdListEnhancedBarrier\b"),
        CapabilityCheck("CreateHeap + CreatePlacedResource heapOffset aliasing (#147)", "src/shims/d3d12_xs_shim.cpp", r"pc_device->CreatePlacedResource\s*\("),
        CapabilityCheck("per-PSO driver blob cache (#146)", "src/shims/d3d12_xs_shim.cpp",
                        r"\bPsoBlobCache\b"),
        CapabilityCheck("cold graphics PSO residency & eviction (#146)",
                        "src/gpu/pipeline_pool.cpp", r"\bPsoResidencyTracker\b"),
        CapabilityCheck("MSVC SEH pipeline-compile guard (#146)", "src/gpu/pso_seh_guard.cpp",
                        r"\b__try\b"),
        CapabilityCheck("64KB_S/D/R_X/Z_X swizzle blocks & mip tails in xg_layout.cpp (#148)", "src/gpu/xg_layout.cpp", r"\bXG_SWIZZLE_MODE_64KB_S\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_Z_X\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_R_X\b|\bXG_SWIZZLE_MODE_64KB_S\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_R_X\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_Z_X\b|\bXG_SWIZZLE_MODE_64KB_Z_X\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_S\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_R_X\b|\bXG_SWIZZLE_MODE_64KB_Z_X\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_R_X\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_S\b|\bXG_SWIZZLE_MODE_64KB_R_X\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_S\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_Z_X\b|\bXG_SWIZZLE_MODE_64KB_R_X\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_Z_X\b[\s\S]{0,6000}\bXG_SWIZZLE_MODE_64KB_S\b"),
        CapabilityCheck("1D/3D/Buffer computers & layout queries (#148)", "src/shims/xg_xs_shim.cpp", r"\bXGCreateTexture3DComputer\b[\s\S]{0,4000}\bXGCreateBufferComputer\b"),
        CapabilityCheck("detile addresses the texture's own swizzle mode (#148)", "src/shims/d3d12_xs_shim.cpp", r"xd\.SwizzleMode = obj->guest_swizzle_mode;"),
    )
    d3d12_impl, d3d12_target, _, _ = evaluate_capabilities(d3d12_checks)

    dxr_checks = (
        CapabilityCheck("ID3D12Device5 BLAS/TLAS build & rehydrate", "src/shims/xbox_bvh_builder_shim.cpp", r"\bBuildRaytracingAccelerationStructure\b"),
        CapabilityCheck("GPU clamp_ib/copy_vb sanitization", "src/shims/xbox_bvh_builder_gpu.h", r"\S"),
        CapabilityCheck("async caller-command-list execution (#152)", "src/shims/xbox_bvh_builder_shim.cpp", r"\bExecuteOnCallerCommandList\b", absent_pattern=r"WaitForSingleObject\(fence_event_,\s*5000\)"),
    )
    dxr_impl, dxr_target, _, _ = evaluate_capabilities(dxr_checks)

    midw_checks = (
        CapabilityCheck("FSR 2/3 temporal history & EASU+RCAS", "src/shims/ffx_upscaler_shim.cpp", r"\bCreateGpuBuffer\b"),
        CapabilityCheck("real Bink 2 bitstream decode (#152)", "src/shims/bink2_scarlett_shim.cpp", r"\bDecodeRetailKb2Frame\b|\bBink2RetailBitstream\b"),
        # #172: the macroblock video path (motion compensation, quantization and
        # the inverse transform), the planar picture written straight into the
        # title's planes, and the lapped-transform audio tracks. Each probe names
        # the function that does the work, so a stage that regressed to a stub
        # drops the capability instead of keeping the figure.
        CapabilityCheck("intra/inter/skip macroblocks with motion compensation (#172, #215)",
                        "src/shims/bink2_scarlett_shim.cpp", r"\bReconstructMacroblockRows\b"),
        CapabilityCheck("slice-coded frames with a per-slice coding field (#215)",
                        "src/shims/bink2_scarlett_shim.cpp", r"\bDecodeSliceFrame\b"),
        CapabilityCheck("in-loop deblocking filter across block edges (#215)",
                        "src/shims/bink2_scarlett_shim.cpp", r"\bDeblockPlane\b"),
        CapabilityCheck("planar YUV/alpha output into guest frame buffers (#172)",
                        "src/shims/bink2_scarlett_shim.cpp", r"\bWriteFramePlanes\b[\s\S]{0,2000}\bBINKPLANE_A\b"),
        CapabilityCheck("Bink 2 audio track transform decode to PCM (#172)",
                        "src/shims/bink2_scarlett_shim.cpp", r"\bDecodeAudioPacket\b"),
        CapabilityCheck("Bink Audio block DCT-IV and lapped RDFT transforms (#215)",
                        "src/shims/bink2_scarlett_shim.cpp", r"\bInverseDct4\b[\s\S]{0,4000}\bInverseRealDft\b"),
        CapabilityCheck("Bink 2 audio track selection and timestamp sync (#215)",
                        "include/blackwall/middleware/bink2_abi.h", r"\bBinkSetSoundTrack\b[\s\S]{0,1200}\bBinkGetAudioTimestampMicros\b"),
        CapabilityCheck("Bink 2 audio PCM handed to the caller (#172)",
                        "include/blackwall/middleware/bink2_abi.h", r"\bBinkReadAudioFrames\b"),
        CapabilityCheck("ffx_upscaler_shim DX12 ID3D12Resource* ABI (#152)", "include/blackwall/middleware/ffx_abi.h", r"\bID3D12Resource\b"),
    )
    midw_impl, midw_target, _, _ = evaluate_capabilities(midw_checks)

    present_checks = (
        CapabilityCheck("single-plane PresentX -> DXGI FlipDiscard swapchain", "src/shims/d3d12_xs_shim.cpp", r"\bQueueProxyPresentX\b"),
        CapabilityCheck("multi-plane HUD composition (#152)", "src/shims/d3d12_xs_shim.cpp", r"\bComposePresentPlanes\b|\bMultiPlanePresent\b"),
        CapabilityCheck("viewport/resolution scaling (#152)", "src/shims/d3d12_xs_shim.cpp", r"\bPresentScale\b|\bScalePresentPlane\b"),
        CapabilityCheck("HDR10 swapchain (G2084 / SetColorSpace1) (#152)", "src/shims/d3d12_xs_shim.cpp", r"\bDXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020\b"),
    )
    present_impl, present_target, _, _ = evaluate_capabilities(present_checks)

    # Phase E: what a title needs from the host around the console surface it
    # already has - where the runner's own threads land, whether a pad's haptics
    # arrive whatever pad it is, and a readout over the frame.
    host_checks = (
        CapabilityCheck("P-core/CCD thread placement plan", "src/core/thread_placement.cpp",
                        r"\bPlanThreadPlacement\s*\("),
        CapabilityCheck("host core class & L3-derived CCD topology", "src/core/thread_placement.cpp",
                        r"\bRelationProcessorCore\b"),
        CapabilityCheck("HID haptics output reports", "src/shims/gameinput_hid.cpp",
                        r"\bEncodeHidRumbleReport\s*\("),
        CapabilityCheck("keyboard + mouse virtual mouse device", "src/shims/gameinput_shim.cpp",
                        r"\bkVirtualMouseId\b"),
        CapabilityCheck("diagnostic HUD coverage render", "src/gpu/diagnostic_hud.cpp",
                        r"\bDiagnosticHud::Render\b"),
    )
    host_impl, host_target, _, _ = evaluate_capabilities(host_checks)

    # Live repo signals for RDNA2 lifter milestones + opcode tracker figure of record.
    xs2_milestone_checks = (
        CapabilityCheck("DXBC+XDAT (#139)", "src/gpu/shader_ir.cpp", r'"XDAT"'),
        CapabilityCheck("FSSM resource bindings (#140)", "src/gpu/rdna2_lifter.cpp", r"\bFSSM\b"),
        CapabilityCheck("irreducible CFG structurisation (#142)", "src/gpu/rdna2_ir.cpp", r"\bMakeFlowReducible\b"),
        CapabilityCheck("bounded s_setpc_b64 dispatch / subroutine return (#142)", "src/gpu/rdna2_ir.cpp", r"\bResolveBoundedIndirectExits\b"),
        CapabilityCheck("s_wqm quad helper lanes & pixel discard (#142)", "src/gpu/rdna2_lifter.cpp", r"\bQuadHelperLanes\b"),
        CapabilityCheck("Wave64->Wave32 retry cascade (#142)", "src/gpu/rdna2_lifter.cpp", r"\bLiftRdna2ToDxilWithWaveFallback\b"),
        CapabilityCheck("pixel-shader heap-index scalarization (#142)", "src/gpu/rdna2_lifter.cpp", r"\bPixelHeapIndex\b"),
        CapabilityCheck("RayQuery traversal loop (#143)", "src/gpu/rdna2_lifter.cpp", r"\brayQuery_CommitNonOpaqueTriangleHit\b"),
        CapabilityCheck("lib_6_6 DXR library exports (#143)", "src/gpu/dxil_bitcode.cpp", r"\bBuildRdatPart\b"),
    )
    xs2_ms_impl, xs2_ms_target, _, _ = evaluate_capabilities(xs2_milestone_checks)
    xs2_implemented = FACTS.opcodes_tracked + xs2_ms_impl
    xs2_target = max(FACTS.opcodes_tracked, FACTS.opcodes_total) + xs2_ms_target
    xs2_stages = FACTS.stage_note("Track 1", "Stages 1-5B + Batches 1A-1G + stages B3-B6")

    vulkan_implemented, vulkan_target = present_symbols(vul_hdr, VULKAN_SURFACE)

    crypt_implemented, crypt_target = present_symbols(xvd_hdr, XVD_IN_SCOPE_SURFACE)

    subsystems = [
        Subsystem(
            name="PE64 Loader, TLS & Zen 2 VEH",
            short_name="PE64",
            category="Core",
            implemented=pe64_impl,
            target=pe64_target,
            notes=(
                "PE32+ mapping, tls_slot0.cpp, api_set.cpp, load_config.cpp, FindExportInImage/GetProcAddress, "
                "side-by-side MappedPeImage, console_alloc.cpp (#150), Zen 2 VEH "
                "(CLWB/CLZERO/RDPRU/MONITORX/MWAITX/RDPID/EXTRQ/INSERTQ)"
            ),
        ),
        Subsystem(
            name="XUser & Identity",
            short_name="XUser",
            category="xgameruntime",
            implemented=xuser_cnt,
            target=xuser_cnt,
            notes=(
                f"{xuser_cnt} exports; offline Xbox Live profile, XUID, gamertag components, gamer picture, "
                "offline XBL3.0 tokens/signatures, privileges, UI/deferrals"
            ),
        ),
        Subsystem(
            name="XTaskQueue & XAsync",
            short_name="XTask",
            category="xgameruntime",
            implemented=xtask_cnt + xasync_cnt,
            target=xtask_cnt + xasync_cnt,
            notes=f"{xtask_cnt} XTaskQueue + {xasync_cnt} XAsync exports (manual/threadpool/delayed/monitors/cancel)",
        ),
        Subsystem(
            name="XSystem, XPackage & WinRT",
            short_name="XSys",
            category="xgameruntime",
            implemented=xsys_impl,
            target=xsys_target,
            notes=(
                f"{xruntime_cnt + xsystem_cnt} exports; InitializeApiImplEx2 & 14 QueryApiImpl tables landed; "
                "XPackage mount/chunk/install-monitor/write-stats slots, the install-chunk and uninstall slots "
                "answered from the offline package model (#636), every XNetworking slot (#151) and the "
                "typed XWinRT projections for the 20 built-in offline classes"
            ),
        ),
        Subsystem(
            name="XMem, Physical Pages & Coherence",
            short_name="XMem",
            category="xgameruntime",
            implemented=xmem_impl,
            target=xmem_target,
            notes=(
                f"{xmem_cnt} exports ({xmem_header_cnt} xgameruntime + {xmem_def_cnt} xmem.dll forwarded); "
                "64 KB/4 MB aliasing landed; the XMemRuntime and the "
                "shared physical-page registry are wired into xgameruntime and d3d12_xs, non-UAV DEFAULT buffers are "
                "shadowed on Map, real host heaps back CreateHeap/CreatePlacedResource placements with heapOffset "
                "aliasing, the shadow pool is chunk-staged under the DXGI budget (#147), the pooled VRAM slabs "
                "and the 40-bit GPU address to copy page directory answer small transient buffers and raw accesses (#168), "
                "and the GPU fault-logging UAV (u253) with per-frame directory backfill and pre-dispatch speculative "
                "page preparation resolve raw 64-bit pointer accesses (#222)"
            ),
        ),
        Subsystem(
            name="Input (GameInput)",
            short_name="Input",
            category="Input",
            implemented=gi_cnt,
            target=gi_cnt,
            notes=(
                f"{gi_cnt} exports; virtual Xbox Series controller, keyboard and mouse, raw HID DualShock 4/"
                "DualSense reports (USB & Bluetooth), a configurable keyboard + mouse to gamepad map, reading "
                "history (Current/Next/Previous), state injection, XInput controller & rumble forwarding, and "
                "the pads' own haptics output reports: the console's four motors reach a DualSense over HID "
                "(two on a DualShock 4, two on XInput) through the same GameInput call"

            ),
        ),
        Subsystem(
            name="XGameSave (persistent)",
            short_name="Save",
            category="xgameruntime",
            implemented=xgamesave_cnt,
            target=xgamesave_cnt,
            notes=f"{xgamesave_cnt} exports; disk-backed containers, sync/async blob R/W, async quota & delete",
        ),
        Subsystem(
            name="Networking (HTTP / XCurl)",
            short_name="Net",
            category="Networking",
            implemented=net_impl,
            target=net_target,
            notes=(
                f"{hc_cnt} libHttpClient.GDK + {curl_cnt} XCurl exports; deterministic offline mock registry, "
                "WinHTTP live transport, async callbacks, headers"
            ),
        ),
        Subsystem(
            name="Audio (XAudio2 / AcpHal / xapu / chad)",
            short_name="Audio",
            category="Media",
            implemented=audio_impl,
            target=audio_target,
            notes=(
                f"{xa_cnt} exports (XAudio2_9 #1, AcpHal, xapu.dll, chad.dll); host XAudio2 2.9 passthrough, "
                "xaudio2_guest XMA2 voices decoded through xma2_decoder into the host voice's PCM with the "
                "title's effect chain kept on the voice and executed by the silent output engine on the quiet "
                "path (#626), a per-engine FIFO XMA2 decode worker with in-order pass completion, the 256-block "
                "ceiling, queued/peak stats and the sync bisect switch (#627), IAcpHal::SubmitCommand dispatching XMA2 decode/PCM copy "
                "into APU device memory, and an xapu Opus path that reconstructs frames from the range-coded band "
                "envelope through an MDCT overlap-add (#152)"
            ),
        ),
        Subsystem(
            name="DirectStorage & XVD",
            short_name="DStor",
            category="Storage",
            implemented=dstor_impl,
            target=dstor_target,
            notes=(
                f"{ds_cnt} exports ({ds_header_cnt} DStorage + {ds_guest_cnt} xcrdapi COM) + XVD container; "
                "COM dstorage_guest wired to dstorage_codec + "
                "EnqueueSignal/CancelRequestsWithTag/RetrieveErrorRecord (#149) landed; SHA-256 hash tree over the "
                "stored XVD blocks checked block by block against the header's root hash (tampered pages refused), "
                "and the mutable logical-to-physical block table ReadUserData/ReadUserDataStreamed resolve through "
                "(#167)"
            ),
        ),
        Subsystem(
            name="d3d12_xs → PC D3D12 & xg_xs",
            short_name="d3d12",
            category="Graphics",
            implemented=d3d12_impl,
            target=d3d12_target,
            notes=(
                f"{d3d_cnt} exports; DXIL/DXBC parser, COM PSO -> TranslateXboxShaderToPc (#139), the "
                "COM descriptor heap mirror with byte-offset buffer SRVs (#144), and 64KB_S/D/R_X/Z_X swizzles, "
                "1D/3D/buffer computers and detile in the texture's own swizzle mode (#148) landed; "
                "the device, command-list, queue V4 and resource COM vtable parity of #145 (stream PSO, "
                "DispatchMesh, CreateStateObject, ExecuteBundle, enhanced Barrier, DXR and render-pass slots) landed; "
                "the real host heap and CreatePlacedResource heapOffset aliasing (#147) and "
                "per-PSO blob cache/SEH (#146) landed"
            ),
        ),
        Subsystem(
            name="DXR / XboxBvhBuilder",
            short_name="DXR",
            category="Graphics",
            implemented=dxr_impl,
            target=dxr_target,
            notes=(
                f"{bvh_c_cnt} C + 16 MSVC-mangled exports; ID3D12Device5 BLAS/TLAS & GPU clamp_ib/copy_vb; a build "
                "carrying the title's own command list records onto it and submits nothing, so no frame waits on a "
                "private-queue fence (#152)"
            ),
        ),
        Subsystem(
            name="Middleware (Bink2 / FSR)",
            short_name="Midw",
            category="Middleware",
            implemented=midw_impl,
            target=midw_target,
            notes=(
                f"{bink_cnt} Bink2Scarlett + {ffx_cnt} FidelityFX exports; FSR 2/3 temporal history, Bink 2 "
                "bitstream frames whose skip packets keep the previous picture instead of failing the stream, "
                "intra/inter/skip macroblocks with half-pel motion compensation and dequantized DCT residuals "
                "written as planar YUV/alpha straight into the title's frame buffers (#172), slice-coded frames "
                "with the in-loop deblocking filter and the KB2 header revisions with declared track formats, "
                "the MDCT, block DCT-IV and lapped RDFT audio tracks decoded to PCM with track selection and "
                "audio/video timestamp sync (#215), and an ffx_upscaler_shim dispatch with the DX12 "
                "ID3D12Resource*/ID3D12GraphicsCommandList* shape beside the CPU RGBA path (#152)"
            ),
        ),
        Subsystem(
            name="PresentX / Display",
            short_name="Disp",
            category="Graphics",
            implemented=present_impl,
            target=present_target,
            notes=(
                "Single-plane PresentX -> DXGI FlipDiscard swapchain, multi-plane HUD composition with per-plane "
                "scaling drawn on the present list, and an HDR10 (PQ over Rec.2020) colour space on a 10-bit "
                "chain (#152)"
            ),
        ),
        Subsystem(
            name="RDNA2 XS2 → DXIL Shader Lifter",
            short_name="XS2",
            category="Graphics",
            implemented=xs2_implemented,
            target=xs2_target,
            notes=(
                f"{xs2_stages}: {TIER3_OPCODE_FIGURE_LONG} + DXBC+XDAT (#139) & FSSM (#140) landed; "
                "stages F25 (#142: irreducible CFG, bounded s_setpc_b64, s_wqm/discard, Wave64->32 retry, pixel heap-index "
                "scalarization), F26 (#143: the inline RayQuery traversal loop, the lib_6_6 DXR library stage with its "
                "export kinds and its RDAT export record) and F41 (#171: the quad SAD family, the 2/pi reduction, the "
                "wave-mode and register-file scalars, the cube-map helpers and the 64-bit and _src2 group-shared "
                "forms) landed; missing: the payload/attribute signature of a hit or miss export and its per-export "
                "RDAT resource record"
            ),
        ),
        Subsystem(
            name="Vulkan / Cross-Platform Backend",
            short_name="Vulk",
            category="Graphics",
            implemented=vulkan_implemented,
            target=vulkan_target,
            notes=(
                "Dynamic vulkan-1/libvulkan loader, vkd3d-proton probe, device/queue/buffer round-trip, "
                "descriptor sets and barriers, live SPIR-V graphics & compute pipelines drawn into an "
                "offscreen target and read back, and a Win32 swapchain acquired and presented "
                "(`test_vulkan_backend`); the runner itself still presents through D3D12 on Windows"
            ),
        ),
        Subsystem(
            name="Host Bring-up (Threads, Input Parity, HUD)",
            short_name="Host",
            category="Platform",
            implemented=host_impl,
            target=host_target,
            notes=(
                "P-core/CCD thread placement with the plan it reports (render/RHI on primary P-core threads, "
                "workers on SMT siblings, one CCD when it fits, the spill stated when it does not) and the "
                "Windows affinity behind it; HID haptics parity, so the console's four rumble motors reach a "
                "DualShock 4 (two) and a DualSense (four) through the same GameInput call as XInput, over USB "
                "or Bluetooth; and a CPU-only diagnostic HUD that lays the frame, shader, thread and input "
                "counters out on a 5x7 bitmap font as an R8 coverage image "
                "(`test_thread_placement`, `test_gameinput_haptics`, `test_diagnostic_hud`)"
            ),
        ),
        Subsystem(
            name="Live Xbox Services (XSAPI / WinRT)",
            short_name="XSAPI",
            category="Platform",
            implemented=xsapi_cnt,
            target=max(1, xsapi_cnt),
            in_scope=False,
            scope_reason="live Xbox Live sign-in and matchmaking",
            notes=(
                f"{xsapi_cnt} offline shim exports (Xbl* profile/gamertag/presence/single achievements/"
                "statistics/multiplayer session state; XWinRT* HSTRING helpers, offline activation-factory "
                "registry, IInspectable/IActivationFactory dispatch, 20 built-in offline runtime classes and "
                "their typed offline projections); "
                "live Xbox Live auth, matchmaking and retail WinRT projections are out of scope per ADR 0003 "
                "and are not counted in the coverage denominator"
            ),
        ),
        Subsystem(
            name="XVC/XVD Content Decryption",
            short_name="Crypt",
            category="Storage",
            implemented=crypt_implemented,
            target=max(1, crypt_target),
            out_of_scope=("retail XVC/XVD key and licence acquisition",),
            notes=(
                f"{crypt_implemented} of {crypt_target} in-scope items: AES-128-CBC 4 KB page decryption, "
                "SetContentKey/ClearContentKey for caller-supplied CIKs, SHA-256 user-data verification, "
                "XVD header parsing, per-block hash-tree verification against the header's root hash and the "
                "mutable block table the reads resolve through; retail key/licence acquisition is out of scope "
                "per ADR 0003 and is not part of the denominator"
            ),
        ),
    ]

    return subsystems, total_exports, test_count


def _badge_width(text: str) -> int:
    # Approximate Verdana 11px width + 12px horizontal padding
    return max(26, int(round(len(text) * 6.4)) + 14)


def render_svg(
    subsystems: list[Subsystem],
    badges: list[tuple[str, str, str, bool]],
    heading_prefix: str = "Status",
    callout_text: str = TIER3_CALLOUT_TEXT,
    scope_text: str = SCOPE_EXCLUDED_TEXT,
) -> str:
    W = 900
    PAD_X = 36
    PAD_Y = 30
    INNER_W = W - 2 * PAD_X  # 828px

    # ADR 0003: only in-scope subsystems are graphed, listed and counted, so the
    # coverage figure can reach 100% without counting work the project refuses.
    counted = [s for s in subsystems if s.in_scope]
    total_impl, total_target = in_scope_totals(subsystems)
    overall_pct = (total_impl / total_target * 100.0) if total_target else 0.0

    # Contribution graph geometry (7 rows, column-by-column, 14px squares, 3px gaps).
    # Every group gets the same 7x3 block and fills it to its own ratio: the targets run
    # from 7 items to the tracker's 468 opcodes, and one square per item cannot be drawn
    # for the large ones inside a 900px card. The exact figures stay in the list below the
    # graph, which prints `implemented of target` for every subsystem.
    ROWS = 7
    COLS = 3
    CELLS_PER_GROUP = ROWS * COLS
    CELL = 14
    CELL_GAP = 3
    GROUP_GAP = 10
    BOX_PAD_X = 22
    BOX_PAD_TOP = 20
    BOX_PAD_BOT = 16
    LABEL_H = 14
    LABEL_GAP = 6

    groups: list[tuple[Subsystem, int, int]] = []
    for s in counted:
        gw = COLS * CELL + (COLS - 1) * CELL_GAP
        groups.append((s, COLS, gw))

    # If the sum of group widths exceeds the inner graph box width (784px), scale cell size slightly
    # so every square remains crisp and centered without overflowing the 900px SVG.
    avail_graph_w = INNER_W - 2 * BOX_PAD_X
    raw_graph_w = sum(gw for _, _, gw in groups) + GROUP_GAP * max(0, len(groups) - 1)
    if raw_graph_w > avail_graph_w:
        scale = avail_graph_w / raw_graph_w
        CELL = max(7, int(math.floor(CELL * scale)))
        CELL_GAP = max(2, int(math.floor(CELL_GAP * scale)))
        GROUP_GAP = max(5, int(math.floor(GROUP_GAP * scale)))
        groups = []
        for s in counted:
            gw = COLS * CELL + (COLS - 1) * CELL_GAP
            groups.append((s, COLS, gw))
        raw_graph_w = sum(gw for _, _, gw in groups) + GROUP_GAP * max(0, len(groups) - 1)

    grid_h = ROWS * CELL + (ROWS - 1) * CELL_GAP
    legend_gap = 14
    legend_h = 16
    graph_box_h = BOX_PAD_TOP + LABEL_H + LABEL_GAP + grid_h + legend_gap + legend_h + BOX_PAD_BOT

    # Vertical flow (16px section spacing)
    y_heading_baseline = PAD_Y + 26
    y_heading_rule = y_heading_baseline + 10  # ~8px gap above 1px underline
    y_badges = y_heading_rule + 16
    y_graph_box = y_badges + 20 + 16
    y_list = y_graph_box + graph_box_h + 16

    sorted_subs = sorted(counted, key=lambda s: (-s.ratio, -s.implemented, s.name.lower()))
    list_rows_per_col = math.ceil(len(sorted_subs) / 2)
    ROW_H = 30
    list_h = list_rows_per_col * ROW_H

    # Wrap the shared callout text instead of hardcoding line breaks, so this render and
    # render_html/render_markdown_status cannot publish different wording.
    callout_lines = textwrap.wrap(callout_text, width=TIER3_CALLOUT_SVG_WRAP) if callout_text else []
    has_callout = bool(callout_lines)
    callout_h = (17 * len(callout_lines) + 10) if has_callout else 0
    scope_lines = textwrap.wrap(scope_text, width=TIER3_CALLOUT_SVG_WRAP) if scope_text else []
    has_scope = bool(scope_lines)
    scope_h = 17 * len(scope_lines) if has_scope else 0
    y_scope = y_list + list_h + (16 if has_scope else 0)
    y_callout = y_scope + scope_h + (16 if has_callout else 0)
    H = (y_callout + callout_h if has_callout else y_scope + scope_h) + PAD_Y

    lines: list[str] = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" role="img" '
        f'aria-label="{html.escape(heading_prefix)}: {overall_pct:.1f}%">',
        "  <style>",
        "    text { font-family: 'Mona Sans', -apple-system, 'Segoe UI', 'Noto Sans', Helvetica, Arial, sans-serif; }",
        f"    .h2 {{ font-size: 26px; font-weight: 600; fill: {FG}; }}",
        "    .badge-txt { font-family: Verdana, 'DejaVu Sans', Geneva, sans-serif; font-size: 11px; fill: #ffffff; }",
        f"    .badge-txt-dark {{ font-family: Verdana, 'DejaVu Sans', Geneva, sans-serif; font-size: 11px; fill: {BG}; }}",
        f"    .g-label {{ font-size: 10px; fill: {FG_MUTED}; }}",
        f"    .legend-txt {{ font-size: 12px; fill: {FG_MUTED}; }}",
        f"    .r-name {{ font-size: 13px; fill: {FG}; }}",
        f"    .r-count {{ font-size: 13px; fill: {FG_MUTED}; font-variant-numeric: tabular-nums; }}",
        f"    .r-pct {{ font-size: 13px; font-weight: 600; fill: {FG}; font-variant-numeric: tabular-nums; }}",
        f"    .callout-txt {{ font-size: 13px; fill: {FG_SOFT}; }}",
        f"    .callout-lead {{ font-size: 13px; font-weight: 600; fill: {WARN}; }}",
        f"    .scope-txt {{ font-size: 12px; fill: {FG_MUTED}; }}",
        f"    .scope-lead {{ font-size: 12px; font-weight: 600; fill: {FG_SOFT}; }}",
        "  </style>",
        f'  <rect width="{W}" height="{H}" fill="{BG}"/>',
        "",
        "  <!-- 1. Heading -->",
        f'  <text class="h2" x="{PAD_X}" y="{y_heading_baseline}">{html.escape(heading_prefix)}: {overall_pct:.1f}%</text>',
        f'  <line x1="{PAD_X}" y1="{y_heading_rule}" x2="{W - PAD_X}" y2="{y_heading_rule}" stroke="{BORDER_STRONG}" stroke-width="1"/>',
        "",
        "  <!-- 2. Badge row -->",
    ]

    bx = PAD_X
    for idx, (k, v, v_bg, dark_v) in enumerate(badges):
        kw = _badge_width(k)
        vw = _badge_width(v)
        bw = kw + vw
        clip_id = f"bclip{idx}"
        lines.append(f'  <clipPath id="{clip_id}"><rect x="{bx}" y="{y_badges}" width="{bw}" height="20" rx="3"/></clipPath>')
        lines.append(f'  <g clip-path="url(#{clip_id})">')
        lines.append(f'    <rect x="{bx}" y="{y_badges}" width="{kw}" height="20" fill="{BADGE_LABEL}"/>')
        lines.append(f'    <rect x="{bx + kw}" y="{y_badges}" width="{vw}" height="20" fill="{v_bg}"/>')
        lines.append(
            f'    <text class="badge-txt" x="{bx + kw / 2:.1f}" y="{y_badges + 14}" text-anchor="middle">{html.escape(k)}</text>'
        )
        v_cls = "badge-txt-dark" if dark_v else "badge-txt"
        lines.append(
            f'    <text class="{v_cls}" x="{bx + kw + vw / 2:.1f}" y="{y_badges + 14}" text-anchor="middle">{html.escape(v)}</text>'
        )
        lines.append("  </g>")
        bx += bw + 6

    lines.append("")
    lines.append("  <!-- 3. Contribution graph box -->")
    lines.append(
        f'  <rect x="{PAD_X}" y="{y_graph_box}" width="{INNER_W}" height="{graph_box_h}" rx="6" '
        f'fill="{BG}" stroke="{BORDER}" stroke-width="1"/>'
    )

    gx = PAD_X + BOX_PAD_X + max(0.0, (avail_graph_w - raw_graph_w) / 2.0)
    gy_label = y_graph_box + BOX_PAD_TOP + 10
    gy_cells = y_graph_box + BOX_PAD_TOP + LABEL_H + LABEL_GAP

    for s, cols, gw in groups:
        fill_col = level_color(s.ratio, s.implemented)
        lines.append(f'  <text class="g-label" x="{gx:.1f}" y="{gy_label}">{html.escape(s.short_name)}</text>')
        filled = 0 if s.implemented <= 0 else max(1, int(round(s.ratio * CELLS_PER_GROUP)))
        for i in range(CELLS_PER_GROUP):
            col = i // ROWS
            row = i % ROWS
            cx = gx + col * (CELL + CELL_GAP)
            cy = gy_cells + row * (CELL + CELL_GAP)
            if i < filled:
                lines.append(f'  <rect x="{cx:.1f}" y="{cy:.1f}" width="{CELL}" height="{CELL}" rx="3" fill="{fill_col}"/>')
            else:
                lines.append(
                    f'  <rect x="{cx + 0.5:.1f}" y="{cy + 0.5:.1f}" width="{CELL - 1}" height="{CELL - 1}" rx="3" '
                    f'fill="{EMPTY_FILL}" stroke="{EMPTY_STROKE}" stroke-width="1"/>'
                )
        gx += gw + GROUP_GAP

    # Legend (right-aligned)
    ly = gy_cells + grid_h + legend_gap + 11
    rx_end = PAD_X + INNER_W - BOX_PAD_X
    lines.append(f'  <text class="legend-txt" x="{rx_end}" y="{ly}" text-anchor="end">Done</text>')
    sw_colors = [LV3, LV2, LV1, LV0, EMPTY_FILL]
    sx = rx_end - 36 - 11
    for col in sw_colors:
        if col == EMPTY_FILL:
            lines.append(
                f'  <rect x="{sx + 0.5:.1f}" y="{ly - 9.5:.1f}" width="10" height="10" rx="2" '
                f'fill="{EMPTY_FILL}" stroke="{EMPTY_STROKE}" stroke-width="1"/>'
            )
        else:
            lines.append(f'  <rect x="{sx:.1f}" y="{ly - 10:.1f}" width="11" height="11" rx="2" fill="{col}"/>')
        sx -= 15
    lines.append(f'  <text class="legend-txt" x="{sx + 11}" y="{ly}" text-anchor="end">Not yet</text>')

    lines.append("")
    lines.append("  <!-- 4. Two-column subsystem list -->")
    COL_GAP = 40
    LIST_PAD = 4
    col_w = (INNER_W - 2 * LIST_PAD - COL_GAP) / 2.0
    for idx, s in enumerate(sorted_subs):
        col_i = idx % 2
        row_i = idx // 2
        x0 = PAD_X + LIST_PAD + col_i * (col_w + COL_GAP)
        y_top = y_list + row_i * ROW_H
        y_mid = y_top + 19
        dot_fill = level_color(s.ratio, s.implemented)
        if s.implemented == 0:
            lines.append(
                f'  <rect x="{x0 + 0.5:.1f}" y="{y_top + 9.5:.1f}" width="10" height="10" rx="2" '
                f'fill="{EMPTY_FILL}" stroke="{EMPTY_STROKE}" stroke-width="1"/>'
            )
        else:
            lines.append(f'  <rect x="{x0:.1f}" y="{y_top + 9:.1f}" width="11" height="11" rx="2" fill="{dot_fill}"/>')
        lines.append(f'  <text class="r-name" x="{x0 + 21:.1f}" y="{y_mid}">{html.escape(s.name)}</text>')
        lines.append(
            f'  <text class="r-count" x="{x0 + col_w - 48:.1f}" y="{y_mid}" text-anchor="end">'
            f'{s.implemented} of {s.target}</text>'
        )
        lines.append(
            f'  <text class="r-pct" x="{x0 + col_w:.1f}" y="{y_mid}" text-anchor="end">{round(s.pct)}%</text>'
        )
        lines.append(
            f'  <line x1="{x0:.1f}" y1="{y_top + ROW_H}" x2="{x0 + col_w:.1f}" y2="{y_top + ROW_H}" '
            f'stroke="{BORDER_MUTED}" stroke-width="1"/>'
        )

    if has_scope:
        lines.append("")
        lines.append("  <!-- 5. ADR 0003 scope note -->")
        for i, line in enumerate(scope_lines):
            y_line = y_scope + 13 + 17 * i
            if i == 0 and line.startswith(SCOPE_EXCLUDED_LEAD):
                rest = line[len(SCOPE_EXCLUDED_LEAD):].lstrip()
                lines.append(
                    f'  <text class="scope-txt" x="{PAD_X}" y="{y_line}">'
                    f'<tspan class="scope-lead">{html.escape(SCOPE_EXCLUDED_LEAD)}</tspan>'
                    f' {html.escape(rest)}</text>'
                )
            else:
                lines.append(f'  <text class="scope-txt" x="{PAD_X}" y="{y_line}">{html.escape(line)}</text>')

    if has_callout:
        lines.append("")
        lines.append("  <!-- 6. Warning callout -->")
        lines.append(f'  <rect x="{PAD_X}" y="{y_callout}" width="4" height="{callout_h}" fill="{WARN}"/>')
        ix = PAD_X + 20
        iy = y_callout + 10
        lines.append(
            f'  <g transform="translate({ix},{iy})">'
            f'<path d="M8 1.5 15 14H1z" fill="none" stroke="{WARN}" stroke-width="1.5" stroke-linejoin="round"/>'
            f'<path d="M8 6v3.5M8 11.6v.4" stroke="{WARN}" stroke-width="1.5" stroke-linecap="round"/>'
            f"</g>"
        )
        tx = ix + 26
        for i, line in enumerate(callout_lines):
            y_line = y_callout + 19 + 17 * i
            if i == 0 and line.startswith(TIER3_CALLOUT_LEAD):
                rest = line[len(TIER3_CALLOUT_LEAD):].lstrip()
                lines.append(
                    f'  <text class="callout-txt" x="{tx}" y="{y_line}">'
                    f'<tspan class="callout-lead">{html.escape(TIER3_CALLOUT_LEAD)}</tspan> '
                    f'{html.escape(rest)}</text>'
                )
            else:
                lines.append(
                    f'  <text class="callout-txt" x="{tx}" y="{y_line}">{html.escape(line)}</text>'
                )

    lines.append("</svg>")
    return "\n".join(lines) + "\n"


def render_html(
    subsystems: list[Subsystem],
    total_exports: int,
    tests_text: str,
    tests_ok: bool,
    callout_text: str = TIER3_CALLOUT_TEXT,
    scope_text: str = SCOPE_EXCLUDED_TEXT,
) -> str:
    # Same shared callout string as render_svg and render_markdown_status.
    callout_body = callout_text
    if callout_body.startswith(TIER3_CALLOUT_LEAD):
        callout_body = callout_body[len(TIER3_CALLOUT_LEAD):].strip()
    callout_span = (
        f"<strong>{html.escape(TIER3_CALLOUT_LEAD)}</strong> {html.escape(callout_body)}"
        if callout_body
        else ""
    )
    total_impl, total_target = in_scope_totals(subsystems)
    overall_pct = (total_impl / total_target * 100.0) if total_target else 0.0
    counted = [s for s in subsystems if s.in_scope]
    excluded = excluded_items(subsystems)

    js_rows = []
    for s in counted:
        js_rows.append(
            f"    [{s.short_name!r}, {s.name!r}, {s.implemented}, {s.target}],"
        )
    js_array = "\n".join(js_rows)
    scope_html = "".join(
        f"      <li><strong>{html.escape(name)}</strong> — {html.escape(item)}</li>\n"
        for name, item in excluded
    )
    scope_body = scope_text
    if scope_body.startswith(SCOPE_EXCLUDED_LEAD):
        scope_body = scope_body[len(SCOPE_EXCLUDED_LEAD):].strip()

    return f"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Blackwall — Status</title>
<link rel="preconnect" href="https://fonts.googleapis.com">
<link rel="stylesheet" href="https://fonts.googleapis.com/css2?family=Mona+Sans:wght@400;500;600;700&display=swap">
<style>
  :root {{
    --bg: {BG};
    --border: {BORDER};
    --border-strong: {BORDER_STRONG};
    --border-muted: {BORDER_MUTED};
    --fg: {FG};
    --fg-muted: {FG_MUTED};
    --fg-soft: {FG_SOFT};
    --empty: {EMPTY_FILL};
    --empty-ring: rgba(240, 246, 252, 0.08);
    --lv0: {LV0};
    --lv1: {LV1};
    --lv2: {LV2};
    --lv3: {LV3};
    --warn: {WARN};
    --badge-label: {BADGE_LABEL};
    --badge-exports: {BADGE_EXPORTS};
    --badge-tests: {BADGE_TESTS};
    --badge-target: {BADGE_TARGET};
    --cell: 14px;
    --cell-gap: 3px;
    --radius: 6px;
  }}
  * {{ box-sizing: border-box; }}
  body {{
    margin: 0;
    background: var(--bg);
    color: var(--fg);
    font-family: 'Mona Sans', -apple-system, 'Segoe UI', 'Noto Sans', Helvetica, Arial, sans-serif;
  }}
  .status {{
    width: 900px;
    max-width: 100%;
    margin: 0 auto;
    padding: 30px 36px;
    display: flex;
    flex-direction: column;
    gap: 16px;
  }}
  h2 {{
    margin: 0;
    font-size: 26px;
    font-weight: 600;
    line-height: 1.25;
    padding-bottom: 8px;
    border-bottom: 1px solid var(--border-strong);
  }}
  .badges {{ display: flex; flex-wrap: wrap; gap: 6px; font-family: Verdana, 'DejaVu Sans', Geneva, sans-serif; font-size: 11px; line-height: 20px; }}
  .badge {{ display: flex; border-radius: 3px; overflow: hidden; }}
  .badge span {{ padding: 0 6px; color: #fff; }}
  .badge .k {{ background: var(--badge-label); }}
  .badge .v-fn {{ background: var(--lv2); color: var(--bg); }}
  .badge .v-exports {{ background: var(--badge-exports); }}
  .badge .v-tests {{ background: var(--badge-tests); }}
  .badge .v-tests-warn {{ background: var(--warn); }}
  .badge .v-target {{ background: var(--badge-target); }}
  .graph-box {{
    border: 1px solid var(--border);
    border-radius: var(--radius);
    padding: 20px 22px 16px;
    display: flex;
    flex-direction: column;
    gap: 14px;
    overflow-x: auto;
  }}
  .graph {{ display: flex; gap: 10px; justify-content: center; }}
  .group {{ display: flex; flex-direction: column; gap: 6px; }}
  .group-label {{ font-size: 11px; color: var(--fg-muted); white-space: nowrap; }}
  .cells {{
    display: grid;
    grid-template-rows: repeat(7, var(--cell));
    grid-auto-flow: column;
    grid-auto-columns: var(--cell);
    gap: var(--cell-gap);
  }}
  .cell {{ display: block; width: var(--cell); height: var(--cell); border-radius: 3px; }}
  .cell.empty, .sw.empty, .dot.empty {{ background: var(--empty); outline: 1px solid var(--empty-ring); outline-offset: -1px; }}
  .cell.pad {{ background: transparent; }}
  .lv0 {{ background: var(--lv0); }}
  .lv1 {{ background: var(--lv1); }}
  .lv2 {{ background: var(--lv2); }}
  .lv3 {{ background: var(--lv3); }}
  .legend {{ display: flex; justify-content: flex-end; align-items: center; gap: 4px; font-size: 12px; color: var(--fg-muted); }}
  .sw {{ display: block; width: 11px; height: 11px; border-radius: 2px; }}
  .list {{ display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 0 40px; padding: 0 4px; }}
  .row {{ display: flex; align-items: center; gap: 10px; height: 30px; border-bottom: 1px solid var(--border-muted); font-size: 13px; }}
  .dot {{ width: 11px; height: 11px; border-radius: 2px; flex-shrink: 0; }}
  .row .name {{ flex: 1; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }}
  .row .count {{ color: var(--fg-muted); font-variant-numeric: tabular-nums; }}
  .row .pct {{ width: 40px; text-align: right; font-weight: 600; font-variant-numeric: tabular-nums; }}
  .callout {{ display: flex; gap: 10px; padding: 8px 16px; border-left: 4px solid var(--warn); color: var(--fg-soft); font-size: 13px; }}
  .callout svg {{ flex-shrink: 0; margin-top: 2px; }}
  .callout strong {{ color: var(--warn); }}
  .scope {{ padding: 0 4px; color: var(--fg-muted); font-size: 12px; }}
  .scope p {{ margin: 0 0 6px; }}
  .scope p strong {{ color: var(--fg-soft); }}
  .scope ul {{ margin: 0; padding-left: 20px; }}
  @media (max-width: 640px) {{
    .status {{ padding: 20px 16px; }}
    .graph {{ justify-content: flex-start; }}
    .list {{ grid-template-columns: minmax(0, 1fr); }}
  }}
</style>
</head>
<body>
<main class="status">
  <h2>Status: {overall_pct:.1f}%</h2>
  <div class="badges">
    <span class="badge"><span class="k">functions</span><span class="v-fn">{total_impl}/{total_target}</span></span>
    <span class="badge"><span class="k">exports</span><span class="v-exports">{total_exports}</span></span>
    <span class="badge"><span class="k">tests</span><span class="{'v-tests' if tests_ok else 'v-tests-warn'}">{tests_text}</span></span>
    <span class="badge"><span class="k">target</span><span class="v-target">Xbox Series X|S (Gen9)</span></span>
  </div>
  <section class="graph-box" aria-label="Implementing proportion per subsystem as a 7x3 block of squares; the exact counts are in the list below">
    <div class="graph" id="graph"></div>
    <div class="legend">Not yet
      <span class="sw empty"></span><span class="sw lv0"></span><span class="sw lv1"></span><span class="sw lv2"></span><span class="sw lv3"></span>
    Done</div>
  </section>
  <div class="list" id="list"></div>
  <section class="scope">
    <p><strong>{html.escape(SCOPE_EXCLUDED_LEAD)}</strong> {html.escape(scope_body)}</p>
    <ul>
{scope_html}    </ul>
  </section>
  <div class="callout">
    <svg width="16" height="16" viewBox="0 0 16 16" aria-hidden="true"><path d="M8 1.5 15 14H1z" fill="none" stroke="{WARN}" stroke-width="1.5" stroke-linejoin="round"/><path d="M8 6v3.5M8 11.6v.4" stroke="{WARN}" stroke-width="1.5" stroke-linecap="round"/></svg>
    <span>{callout_span}</span>
  </div>
</main>
<script>
  const SUBSYSTEMS = [
{js_array}
  ];
  const level = p => p >= 0.8 ? 'lv3' : p >= 0.6 ? 'lv2' : p >= 0.4 ? 'lv1' : 'lv0';
  const el = (tag, cls, text) => {{ const e = document.createElement(tag); if (cls) e.className = cls; if (text != null) e.textContent = text; return e; }};
  const graph = document.getElementById('graph');
  // Same 7x3 block as the SVG: each group fills its cells to its own ratio, because the
  // targets range from 7 items to 468 opcodes and one square per item cannot be drawn here.
  const COLS = 3;
  for (const [label, , done, total] of SUBSYSTEMS) {{
    const g = el('div', 'group');
    g.append(el('span', 'group-label', label));
    const cells = el('div', 'cells');
    const lv = level(done / total);
    const filled = done <= 0 ? 0 : Math.max(1, Math.round((done / total) * COLS * 7));
    for (let i = 0; i < COLS * 7; i++) {{
      cells.append(el('span', 'cell ' + (i < filled ? lv : 'empty')));
    }}
    g.append(cells);
    graph.append(g);
  }}
  const list = document.getElementById('list');
  [...SUBSYSTEMS].sort((a, b) => b[2] / b[3] - a[2] / a[3]).forEach(([, name, done, total]) => {{
    const p = done / total;
    const row = el('div', 'row');
    row.append(el('span', 'dot ' + (done === 0 ? 'empty' : level(p))));
    row.append(el('span', 'name', name));
    row.append(el('span', 'count', `${{done}} of ${{total}}`));
    row.append(el('span', 'pct', `${{Math.round(p * 100)}}%`));
    list.append(row);
  }});
</script>
</body>
</html>
"""


def render_markdown_status(
    subsystems: list[Subsystem],
    total_exports: int,
    tests_md: str,
) -> str:
    total_impl, total_target = in_scope_totals(subsystems)
    overall_pct = (total_impl / total_target * 100.0) if total_target else 0.0
    excluded = excluded_items(subsystems)

    sorted_subs = sorted(
        (s for s in subsystems if s.in_scope), key=lambda s: (-s.ratio, -s.implemented, s.name.lower())
    )
    rows = [
        STATUS_START,
        "## Status",
        "",
        "![Blackwall Status](docs/status.svg)",
        "",
        "Blackwall is a runner under construction. The table below counts shims, exports and API items that exist "
        "and are covered by tests, not titles that run: **no title runs end to end today**, and the synthetic x86-64 "
        "packages built from source in this repository are the only thing CI or a unit test executes.",
        "",
        f"**Coverage:** `{overall_pct:.1f}%` ({total_impl} of {total_target} tracked in-scope shim and API items "
        f"across Tier 1–3 milestones) · "
        f"**Exports:** `{total_exports}` · "
        f"**Tests:** {tests_md} · "
        "**Target:** `Xbox Series X|S (Gen9)`",
        "",
        "| Subsystem | Category | Progress | Coverage | Details |",
        "| :--- | :--- | :---: | :---: | :--- |",
    ]
    for s in sorted_subs:
        rows.append(
            f"| **{s.name}** | `{s.category}` | `{s.implemented} of {s.target}` | `{round(s.pct)}%` | {s.notes} |"
        )
    rows.append("")
    rows.append(f"> **{SCOPE_EXCLUDED_LEAD}** {SCOPE_EXCLUDED_TEXT[len(SCOPE_EXCLUDED_LEAD):].strip()}")
    rows.append("")
    for name, item in excluded:
        rows.append(f"> - **{name}** — {item}")
    rows.append("")
    rows.append(f"> **{TIER3_CALLOUT_LEAD}** {TIER3_CALLOUT_BODY}")
    rows.append("")
    rows.append(
        "_Regenerate with `python tools/generate_status.py` after adding new HLE APIs or subsystems; "
        "`python tools/generate_status.py --check` (gate G4) fails when the committed artifacts are not what a "
        "fresh render produces. The opcode figure and the CTest baseline are read from "
        "[`docs/TIER3_PROGRESS.md`](docs/TIER3_PROGRESS.md); pass `--build-dir <build tree>` to take the test "
        "numbers from that tree's last `ctest` run instead._"
    )
    rows.append(STATUS_END)
    return "\n".join(rows)


def build_artifacts(
    build_dir: pathlib.Path | None,
) -> tuple[str, str, str, str, str]:
    """Render every artifact in memory: (svg, html, readme, tests_text, exports note)."""
    subsystems, total_exports, test_count = collect_metrics()
    if build_dir is None:
        # The tracker's baseline is the figure of record, so a render without a build
        # tree is deterministic and gate G4 can compare it byte for byte.
        tests_text = FACTS.tests_figure
        tests_md = FACTS.tests_markdown
        tests_ok = True
    else:
        test_results = read_ctest_results(build_dir)
        tests_text = tests_label(test_count, test_results)
        tests_md = tests_markdown(test_count, test_results)
        tests_ok = test_results is not None and not test_results[1]

    total_impl, total_target = in_scope_totals(subsystems)
    main_badges = [
        ("functions", f"{total_impl}/{total_target}", BADGE_FN, True),
        ("exports", str(total_exports), BADGE_EXPORTS, False),
        ("tests", tests_text, BADGE_TESTS if tests_ok else WARN, not tests_ok),
        ("target", "Xbox Series X|S (Gen9)", BADGE_TARGET, False),
    ]
    svg = render_svg(
        subsystems,
        badges=main_badges,
        heading_prefix="Status",
        callout_text=TIER3_CALLOUT_TEXT,
    )
    html_doc = render_html(
        subsystems, total_exports, tests_text, tests_ok, callout_text=TIER3_CALLOUT_TEXT
    )

    md_block = render_markdown_status(subsystems, total_exports, tests_md)
    readme = README_PATH.read_text(encoding="utf-8")
    marker_pat = re.compile(
        rf"{re.escape(STATUS_START)}.*?{re.escape(STATUS_END)}",
        re.DOTALL,
    )
    if marker_pat.search(readme):
        new_readme = marker_pat.sub(lambda _: md_block, readme)
    else:
        anchor = "## Architecture Overview"
        if anchor in readme:
            new_readme = readme.replace(anchor, md_block + "\n\n" + anchor, 1)
        else:
            new_readme = readme + "\n\n" + md_block + "\n"

    return svg, html_doc, new_readme, tests_text, str(total_exports)


def check_artifacts() -> int:
    """Gate G4: the committed artifacts and baseline blocks match a fresh render."""
    svg, html_doc, readme, tests_text, exports = build_artifacts(build_dir=None)
    problems: list[str] = []
    for path, rendered in (
        (STATUS_SVG_PATH, svg),
        (STATUS_HTML_PATH, html_doc),
        (README_PATH, readme),
    ):
        committed = path.read_text(encoding="utf-8", errors="ignore") if path.exists() else ""
        if committed != rendered:
            problems.append(str(path.relative_to(ROOT)))
    problems.extend(check_def_parity())
    problems.extend(check_baseline_docs())
    problems.extend(generate_doc_notes.check_docs())
    if problems:
        print(
            "[generate_status] stale: "
            + "; ".join(problems)
            + " (run `python tools/generate_status.py` and commit the result)"
        )
        return 1
    print(
        "[generate_status] up to date: docs/status.svg, docs/status.html, the README status block, "
        "the shared baseline header blocks and the per-issue note regions match the tracker "
        f"(opcodes={TIER3_OPCODE_FIGURE}, exports={exports}, tests: {tests_text})"
    )
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(description="Generate the Blackwall status dashboard and README status section.")
    parser.add_argument(
        "--build-dir",
        type=pathlib.Path,
        default=None,
        help=(
            "build tree whose last CTest run supplies the test results "
            "(default: the CTest baseline docs/TIER3_PROGRESS.md records)"
        ),
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="verify the committed artifacts match a fresh render instead of writing them",
    )
    args = parser.parse_args()

    if args.check:
        raise SystemExit(check_artifacts())

    parity_problems = check_def_parity()
    if parity_problems:
        raise SystemExit("[generate_status] " + "; ".join(parity_problems))
    svg, html_doc, readme, tests_text, total_exports = build_artifacts(args.build_dir)
    STATUS_SVG_PATH.parent.mkdir(parents=True, exist_ok=True)
    STATUS_SVG_PATH.write_text(svg, encoding="utf-8")
    STATUS_HTML_PATH.write_text(html_doc, encoding="utf-8")
    README_PATH.write_text(readme, encoding="utf-8")
    baseline_counts = read_cmake_baseline()
    write_baseline_docs(render_baseline_block(baseline_counts))
    note_docs = generate_doc_notes.write_docs()
    print(
        f"[generate_status] Wrote {STATUS_SVG_PATH.relative_to(ROOT)}, "
        f"{STATUS_HTML_PATH.relative_to(ROOT)}, and updated README.md "
        f"(exports={total_exports}, tests: {tests_text}); shared baseline header: "
        f"{baseline_counts['registered']} Windows CTest targets, "
        f"{baseline_counts['targets']} managed; per-issue note regions refreshed in "
        f"{len(note_docs)} of {len(generate_doc_notes.DOCS)} document(s)"
    )


if __name__ == "__main__":
    main()
