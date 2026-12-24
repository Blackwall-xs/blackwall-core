#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/package_release.py and .github/workflows/release.yml (L6, PKG-1, PKG-3)."""

import json
import os
import sys
import tarfile
import tempfile
import unittest
import yaml
import zipfile

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(REPO_ROOT, "tools")
sys.path.insert(0, TOOLS_DIR)

import package_release  # noqa: E402


class TestPackageRelease(unittest.TestCase):
    def test_version_and_tag_match(self):
        ver = package_release.read_repo_version()
        package_release.verify_tag_matches_version(f"v{ver}", ver)
        with self.assertRaises(ValueError):
            package_release.verify_tag_matches_version("v99.99.99", ver)

    def test_manifest_and_checksum_verification(self):
        with tempfile.TemporaryDirectory() as tmp:
            bin_path = os.path.join(tmp, "lilith.exe")
            with open(bin_path, "wb") as handle:
                handle.write(b"MZ_STUB_BINARY")
            package_release.write_package_manifest(tmp, "0.1.0", "windows-x64")
            self.assertEqual(package_release.verify_package_manifest(tmp), [])

            # Tamper with file and verify detection.
            with open(bin_path, "wb") as handle:
                handle.write(b"TAMPERED")
            errs = package_release.verify_package_manifest(tmp)
            self.assertEqual(len(errs), 1)
            self.assertIn("Size mismatch", errs[0])

    def test_archives_and_sha256sums(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = os.path.join(tmp, "stage")
            out_dir = os.path.join(tmp, "out")
            os.makedirs(stage, exist_ok=True)
            with open(os.path.join(stage, "VERSION"), "w", encoding="utf-8") as handle:
                handle.write("0.1.0\n")

            zip_path = os.path.join(out_dir, "blackwall-v0.1.0-windows-x64.zip")
            tgz_path = os.path.join(out_dir, "blackwall-v0.1.0-linux-x86_64.tar.gz")
            package_release.create_archive(stage, zip_path)
            package_release.create_archive(stage, tgz_path)

            with zipfile.ZipFile(zip_path, "r") as zf:
                self.assertIn("VERSION", zf.namelist())
            with tarfile.open(tgz_path, "r:gz") as tf:
                self.assertIn("VERSION", tf.getnames())

            sums_path = os.path.join(out_dir, "SHA256SUMS.txt")
            package_release.write_checksums_file(out_dir, sums_path)
            with open(sums_path, "r", encoding="utf-8") as handle:
                lines = handle.read().splitlines()
            self.assertEqual(len(lines), 2)
            self.assertTrue(any("blackwall-v0.1.0-windows-x64.zip" in ln for ln in lines))
            self.assertTrue(any("blackwall-v0.1.0-linux-x86_64.tar.gz" in ln for ln in lines))

    def test_release_workflow_contract(self):
        wf_path = os.path.join(REPO_ROOT, ".github", "workflows", "release.yml")
        self.assertTrue(os.path.isfile(wf_path))
        with open(wf_path, "r", encoding="utf-8") as handle:
            data = yaml.safe_load(handle)
        on_cfg = data.get("on", data.get(True, {}))
        self.assertIn("v*", on_cfg["push"]["tags"])
        self.assertIn("dry_run", on_cfg["workflow_dispatch"]["inputs"])
        jobs = data["jobs"]
        self.assertIn("verify-version", jobs)
        self.assertIn("build-windows-x64", jobs)
        self.assertIn("build-linux-x86_64", jobs)
        self.assertIn("publish-release", jobs)


if __name__ == "__main__":
    unittest.main()
