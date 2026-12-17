#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for the G5 asset-policy gate in tools/check_gates.py (Issue #591).

Standard library only: unittest + tempfile. No tracked file is mutated and no
encoded run or binary blob is spelled out here; every sample is assembled from
parts so this test file itself stays a clean tracked file for G5.
"""

import contextlib
import io
import os
import sys
import tempfile
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(REPO_ROOT, "tools")
sys.path.insert(0, TOOLS_DIR)

import check_gates  # noqa: E402


def make_bytes(directory, name, content):
    path = os.path.join(directory, name)
    with open(path, "wb") as handle:
        handle.write(content)
    return path


def make_text(directory, name, lines):
    return make_bytes(directory, name, ("\n".join(lines) + "\n").encode("utf-8"))


class TestGateG5(unittest.TestCase):
    def test_plain_text_files_pass(self):
        with tempfile.TemporaryDirectory() as directory:
            source = make_text(
                directory,
                "main.cpp",
                [
                    "#include <cstdint>",
                    "int main() { return 0; }",
                ],
            )
            doc = make_text(
                directory,
                "readme.md",
                ["# Note", "The tree holds source, docs and tools only."],
            )
            self.assertEqual(check_gates.gate_g5_hits([source, doc]), [])

    def test_forbidden_binary_magic_detected(self):
        with tempfile.TemporaryDirectory() as directory:
            pe = make_bytes(directory, "renamed.txt", b"MZ" + b"\x90" * 64)
            png = make_bytes(
                directory, "image.md", b"\x89PNG\r\n\x1a\n" + b"\x00" * 32
            )
            for path, expected in ((pe, "PE/COFF"), (png, "PNG image")):
                failures = check_gates.gate_g5_hits([path])
                self.assertEqual(len(failures), 1, path)
                self.assertIn("G5: forbidden binary magic", failures[0])
                self.assertIn(expected, failures[0])
                self.assertIn(os.path.basename(path), failures[0])

    def test_nul_byte_binary_without_magic_detected(self):
        with tempfile.TemporaryDirectory() as directory:
            path = make_bytes(directory, "blob.dat", b"plain head\x00tail")
            failures = check_gates.gate_g5_hits([path])
            self.assertEqual(len(failures), 1)
            self.assertIn("G5: binary content", failures[0])

    def test_file_above_documented_size_cap_detected(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "huge.txt")
            with open(path, "wb") as handle:
                handle.truncate(check_gates.ASSET_SIZE_CAP_BYTES + 1)
            failures = check_gates.gate_g5_hits([path])
            self.assertEqual(len(failures), 1)
            self.assertIn("G5: file", failures[0])
            self.assertIn("above the", failures[0])
            self.assertIn("size cap", failures[0])

    def test_file_at_custom_size_cap_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            path = make_bytes(directory, "small.txt", b"a" * 64)
            self.assertEqual(check_gates.gate_g5_hits([path], size_cap=64), [])

    def test_encoded_base64_like_run_detected_without_content(self):
        with tempfile.TemporaryDirectory() as directory:
            run = "QUJD" * (check_gates.ENCODED_RUN_MIN_CHARS // 4 + 10)
            path = make_text(
                directory,
                "notes.md",
                ["line one", "line two", "payload: " + run, "line four"],
            )
            failures = check_gates.gate_g5_hits([path])
            self.assertEqual(len(failures), 1)
            self.assertIn("base64-like encoded run", failures[0])
            self.assertIn("notes.md:3", failures[0])
            self.assertIn("of %d chars" % len(run), failures[0])
            self.assertNotIn(run, failures[0])

    def test_long_hex_run_detected_without_content(self):
        with tempfile.TemporaryDirectory() as directory:
            run = "0123456789abcdef" * (check_gates.HEX_RUN_MIN_CHARS // 16 + 2)
            path = make_text(directory, "table.txt", ["head", "data " + run])
            failures = check_gates.gate_g5_hits([path])
            self.assertEqual(len(failures), 1)
            self.assertIn("hex encoded run", failures[0])
            self.assertIn("table.txt:2", failures[0])
            self.assertNotIn(run, failures[0])

    def test_runs_below_threshold_pass(self):
        with tempfile.TemporaryDirectory() as directory:
            encoded = "QUJD" * (check_gates.ENCODED_RUN_MIN_CHARS // 4 - 10)
            hex_run = "0123456789abcdef" * (check_gates.HEX_RUN_MIN_CHARS // 16 - 2)
            path = make_text(directory, "ordinary.txt", [encoded, hex_run])
            self.assertEqual(check_gates.gate_g5_hits([path]), [])

    def test_allowlisted_exception_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = make_bytes(directory, "fixture.dat", b"MZ" + b"\x00" * 32)
            oversized = os.path.join(directory, "generated.bin")
            with open(oversized, "wb") as handle:
                handle.truncate(check_gates.ASSET_SIZE_CAP_BYTES + 1)
            allowlist = {
                binary: "documented test fixture",
                oversized.replace("\\", "/"): "documented generated asset",
            }
            self.assertEqual(
                check_gates.gate_g5_hits([binary, oversized], allowlist=allowlist), []
            )
            # The exemption is explicit: a different path is still reported.
            other = make_bytes(directory, "other.dat", b"MZ" + b"\x00" * 32)
            failures = check_gates.gate_g5_hits([other], allowlist=allowlist)
            self.assertEqual(len(failures), 1)
            self.assertIn("other.dat", failures[0])

    def test_current_tree_passes(self):
        previous = os.getcwd()
        os.chdir(REPO_ROOT)
        try:
            files = check_gates.tracked_files()
            failures = check_gates.gate_g5_hits(files)
        finally:
            os.chdir(previous)
        self.assertGreater(len(files), 0)
        self.assertEqual(failures, [])


class TestGateSelection(unittest.TestCase):
    def _run_main(self, argv):
        output = io.StringIO()
        previous = os.getcwd()
        os.chdir(REPO_ROOT)
        try:
            with contextlib.redirect_stdout(output):
                code = check_gates.main(argv)
        finally:
            os.chdir(previous)
        return code, output.getvalue()

    def test_named_gates_run_only_those(self):
        code, output = self._run_main(["G1", "G2", "G3", "G4"])
        self.assertEqual(code, 0, output)
        self.assertNotIn("G5", output)

    def test_asset_policy_gate_selectable(self):
        code, output = self._run_main(["G5"])
        self.assertEqual(code, 0, output)
        self.assertIn("G5 (asset policy): PASS", output)
        self.assertNotIn("G1", output)

    def test_unknown_gate_rejected(self):
        code, output = self._run_main(["G9"])
        self.assertEqual(code, 1)
        self.assertIn("unknown gate", output)


if __name__ == "__main__":
    unittest.main()
