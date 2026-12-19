#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate the per-issue note regions of the living docs from docs/notes/.

Each issue keeps its entries in its own file, docs/notes/issue-<n>.md, so two
pull requests never edit the same note file. A note file holds one or more
[[entry]] blocks. Every block names the target document, the section key, the
order inside that section, a title and the rendered text:

    [[entry]]
    title = XPackage install-chunk and uninstall slots answered from the offline package model
    doc = docs/AAA_READINESS.md
    section = aaa-readiness/phase-a
    order = 2
    text <<BLACKWALL_TEXT
    - [x] **XPackage install-chunk ...**
    BLACKWALL_TEXT

The generator reads every note file, sorts the entries of each section by their
order value (ascending) and rewrites the region between the section's markers:

    <!-- BLACKWALL_NOTES_START <section key> -->
    ...
    <!-- BLACKWALL_NOTES_END <section key> -->

The output is deterministic and idempotent: rendering an already rendered
document changes nothing. Text between the markers is generated; text outside
them is hand-written and is never touched. The legacy em-dash character (U+2014)
is refused in note files; a migrated entry carries the escape `\\u2014`, which
the generator expands, and `\\\\u2014` for the literal escape text.

`python tools/generate_status.py --check` calls check_docs() so gate G4 fails
when a note file is new or edited and the shared documents are stale.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

sys.dont_write_bytecode = True

ROOT = pathlib.Path(__file__).resolve().parent.parent
NOTES_REL = "docs/notes"

START_LINE = "<!-- BLACKWALL_NOTES_START %s -->"
END_LINE = "<!-- BLACKWALL_NOTES_END %s -->"
ANY_MARKER = re.compile(r"^<!-- BLACKWALL_NOTES_(?:START|END) (.+) -->$")

NOTE_FILE = re.compile(r"^issue-([0-9]+)\.md$")
ENTRY_START = "[[entry]]"
TEXT_PREFIX = "text <<"
REQUIRED_KEYS = ("title", "doc", "section", "order")
ENTRY_KEYS = ("title", "doc", "section", "order")
HEADER_LINE = re.compile(r"^([a-z_]+)\s*=\s*(.*)$")
ORDER_VALUE = re.compile(r"^[0-9]+$")
DELIMITER_TOKEN = re.compile(r"^[A-Za-z0-9_]+$")

# Section key -> (repository-relative document path, short description). A
# section key is fixed here so a note file cannot invent a target, and a new
# entry only needs a note file, never a change to this table. The last block of
# each document is the append region for new issue entries of that document or
# track; the earlier keys keep the historical entries in their current place
# around the hand-written entries that sit between them.
SECTIONS = {
    "handoff/milestones": (
        "docs/HANDOFF.md",
        "section 3 recent completed milestones",
    ),
    "aaa-readiness/phase-a": (
        "docs/AAA_READINESS.md",
        "phase A checklist",
    ),
    "aaa-readiness/phase-b-early": (
        "docs/AAA_READINESS.md",
        "phase B checklist entries before the hand-written N10 entry",
    ),
    "aaa-readiness/phase-b": (
        "docs/AAA_READINESS.md",
        "phase B checklist and append region",
    ),
    "aaa-readiness/phase-c": (
        "docs/AAA_READINESS.md",
        "phase C checklist",
    ),
    "aaa-readiness/phase-d": (
        "docs/AAA_READINESS.md",
        "phase D checklist",
    ),
    "aaa-readiness/phase-e": (
        "docs/AAA_READINESS.md",
        "phase E checklist",
    ),
    "tier3-progress/track-1": (
        "docs/TIER3_PROGRESS.md",
        "track 1 top-level checklist entry tied to an issue",
    ),
    "tier3-progress/track-2": (
        "docs/TIER3_PROGRESS.md",
        "track 2 checklist",
    ),
    "tier3-progress/track-3": (
        "docs/TIER3_PROGRESS.md",
        "track 3 checklist",
    ),
    "tier3-progress/track-4": (
        "docs/TIER3_PROGRESS.md",
        "track 4 checklist",
    ),
    "tier3-progress/track-6": (
        "docs/TIER3_PROGRESS.md",
        "track 6 checklist entry",
    ),
    "tier3-progress/track-7": (
        "docs/TIER3_PROGRESS.md",
        "track 7 checklist",
    ),
    "tier3-progress/track-8": (
        "docs/TIER3_PROGRESS.md",
        "track 8 checklist",
    ),
    "tier3-progress/track-9-early": (
        "docs/TIER3_PROGRESS.md",
        "track 9 entry before the hand-written HUD entries",
    ),
    "tier3-progress/track-9-mid": (
        "docs/TIER3_PROGRESS.md",
        "track 9 entry after the hand-written HUD entries",
    ),
    "tier3-progress/track-9": (
        "docs/TIER3_PROGRESS.md",
        "track 9 checklist and append region",
    ),
    "frame-log/frame-stall-watchdog": (
        "docs/FRAME_LOG.md",
        "frame-stall watchdog section (issue #617)",
    ),
    "frame-log/bottleneck-verdict": (
        "docs/FRAME_LOG.md",
        "bottleneck verdict record section (issue #645)",
    ),
    "frame-log/stage4-report": (
        "docs/FRAME_LOG.md",
        "judging a log as a Stage 4 report section (issue #650)",
    ),
    "frame-log/continuous-integration": (
        "docs/FRAME_LOG.md",
        "continuous integration section (issue #652)",
    ),
    "frame-log/entries": (
        "docs/FRAME_LOG.md",
        "append region for new issue-tied frame-log sections",
    ),
}

DOCS = tuple(sorted({doc for doc, _ in SECTIONS.values()}))

EMDASH = "\u2014"
EMDASH_ESCAPE = "\\u2014"
ESCAPED_ESCAPE = "\\\\u2014"


class NotesError(Exception):
    """One or more note files or note markers are malformed."""

    def __init__(self, errors):
        self.errors = list(errors)
        super().__init__("\n".join(self.errors))


class Entry:
    """One rendered entry parsed from a note file."""

    __slots__ = ("issue", "title", "doc", "section", "order", "text", "path", "index")

    def __init__(self, issue, title, doc, section, order, text, path, index):
        self.issue = issue
        self.title = title
        self.doc = doc
        self.section = section
        self.order = order
        self.text = text
        self.path = path
        self.index = index


def display_path(path, root=None):
    """Path relative to the repository root when possible, else as written."""
    base = pathlib.Path(root) if root is not None else ROOT
    try:
        return pathlib.Path(path).resolve().relative_to(base.resolve()).as_posix()
    except ValueError:
        return pathlib.Path(path).as_posix()


def decode_text(text):
    """Expand the `\\u2014` escape used for legacy em-dash characters."""
    marker = "\x00"
    text = text.replace(ESCAPED_ESCAPE, marker)
    text = text.replace(EMDASH_ESCAPE, EMDASH)
    return text.replace(marker, EMDASH_ESCAPE)


def parse_note_text(text, label):
    """Parse one note file's text into Entry records or raise NotesError."""
    errors = []
    lines = text.splitlines()
    entries = []

    def note(line_number, message):
        errors.append("%s:%d: %s" % (label, line_number, message))

    for number, raw in enumerate(lines, start=1):
        if EMDASH in raw:
            note(
                number,
                "U+2014 is not allowed in a note file; use the escape \\u2014 for legacy text",
            )

    index = 0
    count = len(lines)
    while index < count:
        raw = lines[index]
        line_number = index + 1
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            index += 1
            continue
        if stripped != ENTRY_START:
            note(line_number, "unexpected line outside an entry block; expected [[entry]]")
            index += 1
            continue
        block_line = line_number
        errors_before = len(errors)
        index += 1
        header = {}
        delimiter = None
        while index < count:
            raw = lines[index]
            line_number = index + 1
            stripped = raw.strip()
            if not stripped or stripped.startswith("#"):
                index += 1
                continue
            if stripped.startswith(TEXT_PREFIX):
                candidate = stripped[len(TEXT_PREFIX):].strip()
                if not candidate or not DELIMITER_TOKEN.match(candidate):
                    note(
                        line_number,
                        "text delimiter must be one token with letters, digits or underscore",
                    )
                else:
                    delimiter = candidate
                index += 1
                break
            match = HEADER_LINE.match(stripped)
            if match is None:
                note(
                    line_number,
                    "unexpected line in entry header; expected key = value or text <<DELIMITER",
                )
                index += 1
                continue
            key, value = match.group(1), match.group(2).strip()
            if key not in ENTRY_KEYS:
                note(
                    line_number,
                    "unknown entry key '%s' (expected one of: %s, text)"
                    % (key, ", ".join(ENTRY_KEYS)),
                )
                index += 1
                continue
            if key in header:
                note(line_number, "duplicate entry key '%s'" % key)
                index += 1
                continue
            header[key] = value
            index += 1
        if delimiter is None:
            if len(errors) == errors_before:
                note(block_line, "entry block has no text block (expected text <<DELIMITER)")
            continue
        text_lines = []
        terminated = False
        while index < count:
            raw = lines[index]
            if raw == delimiter:
                terminated = True
                index += 1
                break
            text_lines.append(raw)
            index += 1
        if not terminated:
            note(
                count or 1,
                "unterminated text block; expected a line containing only %s" % delimiter,
            )
            continue
        if not text_lines or not any(line.strip() for line in text_lines):
            note(block_line, "entry text block is empty")
            continue
        missing = [key for key in REQUIRED_KEYS if not header.get(key)]
        if missing:
            for key in missing:
                note(block_line, "entry is missing required key '%s'" % key)
            continue
        doc = header["doc"]
        section = header["section"]
        order = header["order"]
        if doc not in DOCS:
            note(block_line, "unknown doc '%s' (expected one of: %s)" % (doc, ", ".join(DOCS)))
            continue
        if section not in SECTIONS:
            note(block_line, "unknown section '%s'" % section)
            continue
        if SECTIONS[section][0] != doc:
            note(
                block_line,
                "section '%s' belongs to %s, not %s" % (section, SECTIONS[section][0], doc),
            )
            continue
        if not ORDER_VALUE.match(order):
            note(block_line, "order '%s' must be a non-negative integer" % order)
            continue
        entries.append(
            Entry(
                issue=None,
                title=decode_text(header["title"]),
                doc=doc,
                section=section,
                order=int(order),
                text=decode_text("\n".join(text_lines)),
                path=label,
                index=len(entries),
            )
        )

    if not entries and not errors:
        errors.append("%s: no [[entry]] block found" % label)
    if errors:
        raise NotesError(errors)
    return entries


def load_notes(root=None):
    """Parse every docs/notes/issue-<n>.md file under root, sorted by file name."""
    base = pathlib.Path(root) if root is not None else ROOT
    notes_dir = base / NOTES_REL
    errors = []
    entries = []
    if not notes_dir.is_dir():
        raise NotesError(
            ["%s: directory is missing; expected the per-issue note files" % NOTES_REL]
        )
    for path in sorted(notes_dir.iterdir(), key=lambda item: item.name):
        if not path.is_file():
            continue
        if path.suffix.lower() != ".md":
            continue
        match = NOTE_FILE.match(path.name)
        if match is None:
            errors.append(
                "%s: note file name must be issue-<number>.md" % display_path(path, base)
            )
            continue
        digits = match.group(1)
        if digits != str(int(digits)):
            errors.append(
                "%s: note file name must not carry leading zeros in the issue number"
                % display_path(path, base)
            )
            continue
        issue = int(digits)
        try:
            raw = path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError) as error:
            errors.append("%s: cannot read note file: %s" % (display_path(path, base), error))
            continue
        label = display_path(path, base)
        try:
            parsed = parse_note_text(raw, label)
        except NotesError as error:
            errors.extend(error.errors)
            continue
        for entry in parsed:
            entry.issue = issue
            entries.append(entry)
    if errors:
        raise NotesError(errors)
    return entries


def group_entries(entries):
    """Group entries by section, sorted by order, and reject duplicate orders."""
    grouped = {}
    errors = []
    seen = {}
    for entry in entries:
        key = (entry.section, entry.order)
        if key in seen:
            errors.append(
                "%s: duplicate order %d in section %s (also used by issue %d in %s)"
                % (entry.path, entry.order, entry.section, seen[key].issue, seen[key].path)
            )
            continue
        seen[key] = entry
        grouped.setdefault(entry.section, []).append(entry)
    if errors:
        raise NotesError(errors)
    for section in grouped:
        grouped[section].sort(key=lambda item: (item.order, item.issue, item.index))
    return grouped


def render_body(entries):
    """The exact text placed between a section's markers."""
    if not entries:
        return ""
    return "".join(entry.text + "\n" for entry in entries)


def apply_section(text, key, entries, doc_label):
    """Replace one marked section body; raise NotesError with a useful message."""
    lines = text.split("\n")
    start_line = START_LINE % key
    end_line = END_LINE % key
    starts = [index for index, line in enumerate(lines) if line == start_line]
    ends = [index for index, line in enumerate(lines) if line == end_line]
    if len(starts) != 1 or len(ends) != 1:
        raise NotesError(
            [
                "%s: expected one '%s' and one '%s' line, found %d and %d; "
                "run the migration or repair the markers"
                % (doc_label, start_line, end_line, len(starts), len(ends))
            ]
        )
    start = starts[0]
    end = ends[0]
    if start >= end:
        raise NotesError(
            ["%s: notes markers for section %s are out of order" % (doc_label, key)]
        )
    body = render_body(entries)
    new_body = body.split("\n")[:-1] if body else []
    new_lines = lines[: start + 1] + new_body + lines[end:]
    return "\n".join(new_lines)


def check_marker_names(text, doc_label):
    """Reject note markers whose section key is not registered."""
    errors = []
    for number, line in enumerate(text.splitlines(), start=1):
        match = ANY_MARKER.match(line)
        if match is None:
            continue
        if match.group(1) not in SECTIONS:
            errors.append(
                "%s:%d: unknown notes marker section key '%s'"
                % (doc_label, number, match.group(1))
            )
    return errors


def render_all(root=None):
    """Render every registered document; return ({doc_rel: text}, errors)."""
    base = pathlib.Path(root) if root is not None else ROOT
    entries = load_notes(base)
    grouped = group_entries(entries)
    rendered = {}
    errors = []
    for doc_rel in DOCS:
        path = base / doc_rel
        if not path.is_file():
            errors.append("%s: document is missing" % doc_rel)
            continue
        text = path.read_text(encoding="utf-8")
        errors.extend(check_marker_names(text, doc_rel))
        for key, (doc, _) in SECTIONS.items():
            if doc != doc_rel:
                continue
            try:
                text = apply_section(text, key, grouped.get(key, []), doc_rel)
            except NotesError as error:
                errors.extend(error.errors)
        rendered[doc_rel] = text
    return rendered, errors


def check_docs(root=None):
    """Gate check: every generated note region matches a fresh render."""
    base = pathlib.Path(root) if root is not None else ROOT
    try:
        rendered, errors = render_all(base)
    except NotesError as error:
        return error.errors
    if errors:
        return errors
    problems = []
    for doc_rel, expected in rendered.items():
        path = base / doc_rel
        committed = path.read_text(encoding="utf-8") if path.is_file() else ""
        if committed != expected:
            problems.append(
                "%s: generated per-issue note region is stale; run `python tools/generate_status.py` "
                "and commit the result (note files live in docs/notes/)" % doc_rel
            )
    return problems


def write_docs(root=None):
    """Rewrite every document whose generated note region differs; return paths."""
    base = pathlib.Path(root) if root is not None else ROOT
    try:
        rendered, errors = render_all(base)
    except NotesError as error:
        raise SystemExit(
            "[generate_doc_notes] malformed note file(s):\n  " + "\n  ".join(error.errors)
        )
    if errors:
        raise SystemExit(
            "[generate_doc_notes] cannot render the docs:\n  " + "\n  ".join(errors)
        )
    written = []
    for doc_rel, expected in rendered.items():
        path = base / doc_rel
        current = path.read_text(encoding="utf-8") if path.is_file() else ""
        if current != expected:
            path.write_text(expected, encoding="utf-8")
            written.append(path)
    return written


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Generate the per-issue note regions of the living docs from docs/notes/."
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="verify the marked regions match a fresh render instead of writing them",
    )
    parser.add_argument(
        "--root",
        type=pathlib.Path,
        default=None,
        help="repository root to read and write (default: the parent of this tools directory)",
    )
    args = parser.parse_args(argv)
    if args.check:
        problems = check_docs(args.root)
        if problems:
            print("[generate_doc_notes] stale:\n  " + "\n  ".join(problems))
            raise SystemExit(1)
        print(
            "[generate_doc_notes] up to date: %d note file(s) render the marked regions of %d doc(s)"
            % (len(list(((args.root or ROOT) / NOTES_REL).glob("issue-*.md"))), len(DOCS))
        )
        return 0
    written = write_docs(args.root)
    base = args.root or ROOT
    names = ", ".join(display_path(path, base) for path in written) or "no change"
    print("[generate_doc_notes] wrote: %s" % names)
    return 0


if __name__ == "__main__":
    sys.exit(main())
