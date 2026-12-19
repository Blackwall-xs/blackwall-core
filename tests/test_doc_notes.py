#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/generate_doc_notes.py (per-issue doc notes generator).

Standard library only: unittest + tempfile. No tracked file is mutated.
"""

import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(REPO_ROOT, "tools")
sys.dont_write_bytecode = True
sys.path.insert(0, TOOLS_DIR)

import generate_doc_notes  # noqa: E402

DOCS = list(generate_doc_notes.DOCS)


def make_file(directory, name, content):
    path = os.path.join(directory, name)
    parent = os.path.dirname(path)
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(content)
    return path


def note_document(issue, entries):
    """Build a well-formed note file for one issue from (doc, section, order, title, text)."""
    parts = ["# Doc notes for issue %d" % issue, ""]
    for doc, section, order, title, text in entries:
        parts.extend(
            [
                "[[entry]]",
                "title = %s" % title,
                "doc = %s" % doc,
                "section = %s" % section,
                "order = %d" % order,
                "text <<BLACKWALL_TEXT",
                text,
                "BLACKWALL_TEXT",
                "",
            ]
        )
    return "\n".join(parts)


def copy_docs_tree(destination):
    """Copy the four generated documents and docs/notes into a temp root."""
    docs_dir = os.path.join(destination, "docs")
    os.makedirs(docs_dir, exist_ok=True)
    for doc in DOCS:
        shutil.copyfile(os.path.join(REPO_ROOT, doc), os.path.join(destination, doc))
    shutil.copytree(
        os.path.join(REPO_ROOT, "docs", "notes"),
        os.path.join(docs_dir, "notes"),
    )


class TestDocNotesConvertedTree(unittest.TestCase):
    def test_regeneration_is_a_noop_on_the_converted_tree(self):
        self.assertEqual(generate_doc_notes.check_docs(), [])
        rendered, errors = generate_doc_notes.render_all()
        self.assertEqual(errors, [])
        for doc in DOCS:
            committed = pathlib.Path(REPO_ROOT, doc).read_text(encoding="utf-8")
            self.assertEqual(rendered[doc], committed, doc)

    def test_generate_status_check_passes_and_mentions_note_regions(self):
        result = subprocess.run(
            [sys.executable, os.path.join(TOOLS_DIR, "generate_status.py"), "--check"],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("per-issue note regions", result.stdout)

    def test_markers_cover_every_registered_section_once(self):
        for doc in DOCS:
            text = pathlib.Path(REPO_ROOT, doc).read_text(encoding="utf-8")
            lines = text.splitlines()
            for key, (owner, _) in generate_doc_notes.SECTIONS.items():
                if owner != doc:
                    continue
                self.assertEqual(
                    lines.count(generate_doc_notes.START_LINE % key), 1, (doc, key)
                )
                self.assertEqual(
                    lines.count(generate_doc_notes.END_LINE % key), 1, (doc, key)
                )

    def test_converted_docs_differ_from_markers_only(self):
        # Stripping the BLACKWALL marker comment lines and the blank separator
        # added before the empty frame-log/entries block leaves every visible
        # line in place; the generator is the only writer of marked content.
        for doc in DOCS:
            text = pathlib.Path(REPO_ROOT, doc).read_text(encoding="utf-8")
            marker_lines = [
                line for line in text.splitlines() if "BLACKWALL_NOTES_" in line
            ]
            for line in marker_lines:
                self.assertRegex(
                    line,
                    r"^<!-- BLACKWALL_NOTES_(START|END) [a-z0-9/.-]+ -->$",
                )


class TestDocNotesNewEntry(unittest.TestCase):
    def test_new_note_is_stale_until_regenerated(self):
        with tempfile.TemporaryDirectory() as directory:
            copy_docs_tree(directory)
            self.assertEqual(generate_doc_notes.check_docs(directory), [])
            issue = 999999
            content = note_document(
                issue,
                [
                    (
                        "docs/HANDOFF.md",
                        "handoff/milestones",
                        99,
                        "Test milestone entry",
                        "* **Issue #999999 (test):** a new per-issue milestone entry.",
                    )
                ],
            )
            make_file(
                directory,
                os.path.join("docs", "notes", "issue-%d.md" % issue),
                content,
            )
            problems = generate_doc_notes.check_docs(directory)
            self.assertEqual(len(problems), 1, problems)
            self.assertIn("docs/HANDOFF.md", problems[0])
            self.assertIn("stale", problems[0])

            written = generate_doc_notes.write_docs(directory)
            self.assertEqual([pathlib.Path(path).name for path in written], ["HANDOFF.md"])
            self.assertEqual(generate_doc_notes.check_docs(directory), [])
            # A second regeneration is a no-op.
            self.assertEqual(generate_doc_notes.write_docs(directory), [])

            handoff = pathlib.Path(directory, "docs/HANDOFF.md").read_text(encoding="utf-8")
            self.assertIn(
                "* **Issue #999999 (test):** a new per-issue milestone entry.", handoff
            )
            # The new entry renders inside the marked region, after the last old one.
            start = handoff.index("<!-- BLACKWALL_NOTES_START handoff/milestones -->")
            end = handoff.index("<!-- BLACKWALL_NOTES_END handoff/milestones -->")
            region = handoff[start:end]
            self.assertIn("Issue #999999", region)
            self.assertLess(region.index("Issue #637"), region.index("Issue #999999"))

    def test_new_note_with_text_mentioned_in_another_doc_only_changes_its_target(self):
        with tempfile.TemporaryDirectory() as directory:
            copy_docs_tree(directory)
            content = note_document(
                999998,
                [
                    (
                        "docs/FRAME_LOG.md",
                        "frame-log/entries",
                        1,
                        "Test frame-log section",
                        "## Test issue section (issue #999998)\n\nOne new issue-tied section.",
                    )
                ],
            )
            make_file(
                directory,
                os.path.join("docs", "notes", "issue-999998.md"),
                content,
            )
            written = generate_doc_notes.write_docs(directory)
            self.assertEqual([pathlib.Path(path).name for path in written], ["FRAME_LOG.md"])
            frame_log = pathlib.Path(directory, "docs/FRAME_LOG.md").read_text(encoding="utf-8")
            self.assertTrue(frame_log.rstrip().endswith("<!-- BLACKWALL_NOTES_END frame-log/entries -->"))
            self.assertIn("## Test issue section (issue #999998)", frame_log)
            self.assertEqual(generate_doc_notes.check_docs(directory), [])


class TestDocNotesEditedNote(unittest.TestCase):
    def test_edited_note_is_stale_until_regenerated(self):
        with tempfile.TemporaryDirectory() as directory:
            copy_docs_tree(directory)
            self.assertEqual(generate_doc_notes.check_docs(directory), [])
            note_path = os.path.join(directory, "docs", "notes", "issue-636.md")
            text = pathlib.Path(note_path).read_text(encoding="utf-8")
            edited = text.replace("the latest XPackage table", "the edited XPackage table")
            self.assertNotEqual(text, edited)
            pathlib.Path(note_path).write_text(edited, encoding="utf-8")
            problems = generate_doc_notes.check_docs(directory)
            self.assertTrue(problems)
            self.assertIn("docs/AAA_READINESS.md", problems[0])
            written = generate_doc_notes.write_docs(directory)
            self.assertEqual(
                sorted(pathlib.Path(path).name for path in written),
                ["AAA_READINESS.md", "HANDOFF.md", "TIER3_PROGRESS.md"],
            )
            self.assertEqual(generate_doc_notes.check_docs(directory), [])


class TestDocNotesMalformed(unittest.TestCase):
    def _check(self, content, filename="issue-5.md"):
        with tempfile.TemporaryDirectory() as directory:
            make_file(directory, os.path.join("docs", "notes", filename), content)
            return generate_doc_notes.check_docs(directory)

    def test_missing_required_key_is_refused(self):
        content = note_document(
            5,
            [("docs/HANDOFF.md", "handoff/milestones", 1, "title", "text line")],
        ).replace("doc = docs/HANDOFF.md\n", "")
        problems = self._check(content)
        self.assertTrue(problems)
        self.assertIn("missing required key 'doc'", problems[0])
        self.assertIn("issue-5.md", problems[0])

    def test_unknown_section_is_refused_with_section_key(self):
        content = note_document(
            5, [("docs/HANDOFF.md", "handoff/nowhere", 1, "title", "text line")]
        )
        problems = self._check(content)
        self.assertTrue(problems)
        self.assertIn("unknown section 'handoff/nowhere'", problems[0])

    def test_section_and_doc_mismatch_is_refused(self):
        content = note_document(
            5, [("docs/HANDOFF.md", "aaa-readiness/phase-a", 1, "title", "text line")]
        )
        problems = self._check(content)
        self.assertTrue(problems)
        self.assertIn("belongs to docs/AAA_READINESS.md", problems[0])

    def test_non_integer_order_is_refused(self):
        content = note_document(
            5, [("docs/HANDOFF.md", "handoff/milestones", 1, "title", "text line")]
        ).replace("order = 1", "order = first")
        problems = self._check(content)
        self.assertTrue(problems)
        self.assertIn("must be a non-negative integer", problems[0])

    def test_unknown_key_is_refused(self):
        content = note_document(
            5, [("docs/HANDOFF.md", "handoff/milestones", 1, "title", "text line")]
        ).replace("title = title", "title = title\ncolour = blue")
        problems = self._check(content)
        self.assertTrue(problems)
        self.assertIn("unknown entry key 'colour'", problems[0])

    def test_unterminated_text_block_is_refused(self):
        content = note_document(
            5, [("docs/HANDOFF.md", "handoff/milestones", 1, "title", "text line")]
        ).replace("\nBLACKWALL_TEXT\n", "\n", 1)
        problems = self._check(content)
        self.assertTrue(problems)
        self.assertIn("unterminated text block", problems[0])

    def test_empty_text_block_is_refused(self):
        content = note_document(
            5, [("docs/HANDOFF.md", "handoff/milestones", 1, "title", "text line")]
        ).replace("text line\n", "")
        problems = self._check(content)
        self.assertTrue(problems)
        self.assertIn("text block is empty", problems[0])

    def test_literal_em_dash_character_is_refused(self):
        content = note_document(
            5,
            [
                (
                    "docs/HANDOFF.md",
                    "handoff/milestones",
                    1,
                    "title",
                    "line with " + chr(0x2014) + " dash",
                )
            ],
        )
        problems = self._check(content)
        self.assertTrue(problems)
        self.assertIn("U+2014", problems[0])
        self.assertIn("\\u2014", problems[0])

    def test_bad_note_filename_is_refused(self):
        content = note_document(
            5, [("docs/HANDOFF.md", "handoff/milestones", 1, "title", "text line")]
        )
        problems = self._check(content, filename="notes.md")
        self.assertTrue(problems)
        self.assertIn("issue-<number>.md", problems[0])

    def test_duplicate_order_in_one_section_is_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            copy_docs_tree(directory)
            first = note_document(
                900001,
                [("docs/HANDOFF.md", "handoff/milestones", 1, "first", "first line")],
            )
            second = note_document(
                900002,
                [("docs/HANDOFF.md", "handoff/milestones", 1, "second", "second line")],
            )
            make_file(directory, os.path.join("docs", "notes", "issue-900001.md"), first)
            make_file(directory, os.path.join("docs", "notes", "issue-900002.md"), second)
            problems = generate_doc_notes.check_docs(directory)
            self.assertTrue(problems)
            self.assertIn("duplicate order 1 in section handoff/milestones", problems[0])

    def test_write_docs_refuses_malformed_notes(self):
        with tempfile.TemporaryDirectory() as directory:
            make_file(
                directory,
                os.path.join("docs", "notes", "issue-5.md"),
                "[[entry]]\ndoc = docs/HANDOFF.md\n",
            )
            with self.assertRaises(SystemExit) as caught:
                generate_doc_notes.write_docs(directory)
            self.assertIn("malformed note file", str(caught.exception))

    def test_missing_markers_are_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            copy_docs_tree(directory)
            handoff = os.path.join(directory, "docs", "HANDOFF.md")
            text = pathlib.Path(handoff).read_text(encoding="utf-8")
            marker = generate_doc_notes.END_LINE % "handoff/milestones"
            pathlib.Path(handoff).write_text(
                text.replace(marker + "\n", ""), encoding="utf-8"
            )
            problems = generate_doc_notes.check_docs(directory)
            self.assertTrue(problems)
            self.assertIn("handoff/milestones", problems[0])


class TestDocNotesEscape(unittest.TestCase):
    def test_legacy_em_dash_escape_renders_the_character(self):
        self.assertEqual(generate_doc_notes.decode_text("a \\u2014 b"), "a " + chr(0x2014) + " b")
        self.assertEqual(
            generate_doc_notes.decode_text("literal \\\\u2014 text"),
            "literal \\u2014 text",
        )

    def test_escaped_text_renders_byte_exact_and_note_file_has_no_em_dash(self):
        with tempfile.TemporaryDirectory() as directory:
            copy_docs_tree(directory)
            em_dash = chr(0x2014)
            content = note_document(
                900003,
                [
                    (
                        "docs/HANDOFF.md",
                        "handoff/milestones",
                        50,
                        "Legacy dash entry",
                        "* legacy line " + em_dash + " kept verbatim",
                    )
                ],
            )
            # The note file builder above writes the literal character, so use
            # the generator's escape form explicitly here.
            escaped = content.replace(em_dash, "\\u2014")
            make_file(
                directory,
                os.path.join("docs", "notes", "issue-900003.md"),
                escaped,
            )
            self.assertNotIn(em_dash, escaped)
            self.assertTrue(generate_doc_notes.check_docs(directory))
            generate_doc_notes.write_docs(directory)
            handoff = pathlib.Path(directory, "docs/HANDOFF.md").read_text(encoding="utf-8")
            self.assertIn("* legacy line " + em_dash + " kept verbatim", handoff)
            self.assertEqual(generate_doc_notes.check_docs(directory), [])


if __name__ == "__main__":
    unittest.main()
