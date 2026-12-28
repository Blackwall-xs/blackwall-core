#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Negative-path tests for tools/package_release.py (issue #1209, PKG-1, PKG-3).

Standard library only: unittest, tempfile and hashlib. Every fixture lives in a
temporary directory, nothing touches the network, and no tracked file is
mutated. The cases cover the tag-versus-version refusal, a manifest whose hash
was altered, a missing manifest, a missing packaged file, the checksum file
round trip and the command-line exit codes the release lane relies on.
"""

import hashlib
import json
import os
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile

sys.dont_write_bytecode = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(REPO_ROOT, "tools")
TOOL_PATH = os.path.join(TOOLS_DIR, "package_release.py")
CI_WORKFLOW = os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml")
sys.path.insert(0, TOOLS_DIR)

import package_release  # noqa: E402


def _write(path, data):
    """Write bytes or text to path, creating parent directories as needed."""
    parent = os.path.dirname(path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    mode = "wb" if isinstance(data, bytes) else "w"
    kwargs = {} if isinstance(data, bytes) else {"encoding": "utf-8", "newline": "\n"}
    with open(path, mode, **kwargs) as handle:
        handle.write(data)


def _read(path):
    """Read a file's bytes through a closed handle."""
    with open(path, "rb") as handle:
        return handle.read()


def _read_text(path):
    with open(path, "r", encoding="utf-8") as handle:
        return handle.read()


def _run_cli(args):
    """Run tools/package_release.py in a subprocess with a clean bytecode setting."""
    env = dict(os.environ)
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    return subprocess.run(
        [sys.executable, TOOL_PATH] + list(args),
        capture_output=True,
        text=True,
        cwd=REPO_ROOT,
        env=env,
        timeout=60,
        check=False,
    )


def _gates_job_text():
    """Return the text of the `gates:` job block from the CI workflow."""
    with open(CI_WORKFLOW, "r", encoding="utf-8") as handle:
        lines = handle.read().splitlines()
    collected = []
    inside = False
    for line in lines:
        if line.startswith("  gates:"):
            inside = True
            collected.append(line)
            continue
        if inside:
            if line.strip() and not line.startswith("    ") and not line.startswith("  #"):
                break
            collected.append(line)
    return "\n".join(collected)


class TestTagMatchesVersion(unittest.TestCase):
    """PKG-1: the tag has to name exactly the VERSION the tree carries."""

    def test_matching_tag_is_accepted(self):
        version = package_release.read_repo_version()
        # The call returns None when the tag matches and raises otherwise.
        self.assertIsNone(package_release.verify_tag_matches_version(f"v{version}", version))

    def test_matching_tag_from_a_made_up_version_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            version_file = os.path.join(tmp, "VERSION")
            _write(version_file, "1.4.2\n")
            version = package_release.read_repo_version(version_file)
            self.assertEqual(version, "1.4.2")
            package_release.verify_tag_matches_version("v1.4.2", version)

    def test_mismatched_tag_is_refused(self):
        version = "0.2.0"
        refused = [
            "v99.99.99",
            "0.2.0",
            "v0.2",
            "v0.2.0-rc1",
            "0.2.0-v",
            "v0.2.1",
        ]
        for tag in refused:
            with self.subTest(tag=tag):
                with self.assertRaises(ValueError) as ctx:
                    package_release.verify_tag_matches_version(tag, version)
                self.assertIn("does not match VERSION", str(ctx.exception))
                self.assertIn("PKG-1", str(ctx.exception))

    def test_non_semver_version_file_is_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            version_file = os.path.join(tmp, "VERSION")
            for bad in ["0.2", "v0.2.0", "0.2.0-rc1", "", "0.2.x"]:
                with self.subTest(value=bad):
                    _write(version_file, bad + "\n")
                    with self.assertRaises(ValueError):
                        package_release.read_repo_version(version_file)


class TestManifestVerification(unittest.TestCase):
    """PKG-3: the manifest verifier catches tampering and missing files."""

    def _stage(self, tmp):
        stage = os.path.join(tmp, "stage-windows-x64")
        _write(os.path.join(stage, "lilith.exe"), b"MZ_LILITH_STUB")
        _write(os.path.join(stage, "nested", "data.txt"), b"payload-bytes")
        return stage

    def _manifest_path(self, stage):
        return os.path.join(stage, "package-manifest.json")

    def _read_manifest(self, stage):
        with open(self._manifest_path(stage), "r", encoding="utf-8") as handle:
            return json.load(handle)

    def test_clean_stage_verifies_with_no_errors(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = self._stage(tmp)
            package_release.write_package_manifest(stage, "0.2.0", "windows-x64")
            self.assertEqual(package_release.verify_package_manifest(stage), [])

    def test_manifest_lists_every_file_with_its_sha256(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = self._stage(tmp)
            package_release.write_package_manifest(stage, "0.2.0", "windows-x64")
            manifest = self._read_manifest(stage)
            self.assertEqual(manifest["schema"], package_release.MANIFEST_SCHEMA)
            self.assertEqual(manifest["version"], "0.2.0")
            self.assertEqual(manifest["platform"], "windows-x64")
            paths = [entry["path"] for entry in manifest["files"]]
            self.assertEqual(paths, ["lilith.exe", "nested/data.txt"])
            for entry in manifest["files"]:
                payload = _read(os.path.join(stage, entry["path"]))
                self.assertEqual(entry["bytes"], len(payload))
                self.assertEqual(entry["sha256"], hashlib.sha256(payload).hexdigest())

    def test_altered_manifest_hash_is_detected(self):
        """One hex digit in the recorded manifest hash flips and verification fails."""
        with tempfile.TemporaryDirectory() as tmp:
            stage = self._stage(tmp)
            package_release.write_package_manifest(stage, "0.2.0", "windows-x64")

            manifest = self._read_manifest(stage)
            target = manifest["files"][0]
            original = target["sha256"]
            flipped = ("0" if original[0] != "0" else "1") + original[1:]
            self.assertNotEqual(flipped, original)
            target["sha256"] = flipped
            _write(self._manifest_path(stage), json.dumps(manifest, indent=2) + "\n")

            payload = _read(os.path.join(stage, target["path"]))
            # The size still matches, so only the hash check can catch this.
            self.assertEqual(len(payload), target["bytes"])

            errors = package_release.verify_package_manifest(stage)
            self.assertEqual(len(errors), 1)
            self.assertIn("SHA-256 mismatch", errors[0])
            self.assertIn(target["path"], errors[0])
            self.assertIn(flipped, errors[0])

    def test_tampered_file_with_the_same_size_is_detected(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = self._stage(tmp)
            package_release.write_package_manifest(stage, "0.2.0", "windows-x64")

            target = os.path.join(stage, "nested", "data.txt")
            with open(target, "rb") as handle:
                payload = handle.read()
            replacement = payload[:-1] + (b"X" if payload[-1:] != b"X" else b"Y")
            _write(target, replacement)

            errors = package_release.verify_package_manifest(stage)
            self.assertEqual(len(errors), 1)
            self.assertIn("SHA-256 mismatch", errors[0])
            self.assertIn("nested/data.txt", errors[0])

    def test_tampered_file_with_a_new_size_is_detected(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = self._stage(tmp)
            package_release.write_package_manifest(stage, "0.2.0", "windows-x64")

            _write(os.path.join(stage, "lilith.exe"), b"SHORT")
            errors = package_release.verify_package_manifest(stage)
            self.assertEqual(len(errors), 1)
            self.assertIn("Size mismatch", errors[0])
            self.assertIn("lilith.exe", errors[0])

    def test_missing_manifest_is_reported(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = self._stage(tmp)
            self.assertFalse(os.path.isfile(self._manifest_path(stage)))
            errors = package_release.verify_package_manifest(stage)
            self.assertEqual(len(errors), 1)
            self.assertIn("Missing package-manifest.json", errors[0])
            self.assertIn(stage, errors[0])

    def test_missing_packaged_file_is_reported(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = self._stage(tmp)
            package_release.write_package_manifest(stage, "0.2.0", "windows-x64")
            os.remove(os.path.join(stage, "nested", "data.txt"))

            errors = package_release.verify_package_manifest(stage)
            self.assertEqual(len(errors), 1)
            self.assertIn("Missing packaged file", errors[0])
            self.assertIn("nested/data.txt", errors[0])

    def test_wrong_manifest_schema_is_reported(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = self._stage(tmp)
            package_release.write_package_manifest(stage, "0.2.0", "windows-x64")
            manifest = self._read_manifest(stage)
            manifest["schema"] = "lilith.package-manifest/0"
            _write(self._manifest_path(stage), json.dumps(manifest, indent=2) + "\n")

            errors = package_release.verify_package_manifest(stage)
            self.assertEqual(len(errors), 1)
            self.assertIn("Invalid manifest schema", errors[0])


class TestChecksumRoundTrip(unittest.TestCase):
    """PKG-3: SHA256SUMS.txt written by the tool parses back to the archives."""

    def _archives(self, tmp):
        stage = os.path.join(tmp, "stage")
        out_dir = os.path.join(tmp, "out")
        _write(os.path.join(stage, "VERSION"), "0.2.0\n")
        zip_path = os.path.join(out_dir, "blackwall-v0.2.0-windows-x64.zip")
        tgz_path = os.path.join(out_dir, "blackwall-v0.2.0-linux-x86_64.tar.gz")
        package_release.create_archive(stage, zip_path)
        package_release.create_archive(stage, tgz_path)
        return out_dir, zip_path, tgz_path

    def test_checksum_file_round_trips(self):
        with tempfile.TemporaryDirectory() as tmp:
            out_dir, zip_path, tgz_path = self._archives(tmp)
            sums_path = os.path.join(out_dir, "SHA256SUMS.txt")
            package_release.write_checksums_file(out_dir, sums_path)

            with open(sums_path, "r", encoding="utf-8") as handle:
                lines = handle.read().splitlines()
            self.assertEqual(len(lines), 2)

            parsed = {}
            for line in lines:
                digest, name = line.split("  ", 1)
                self.assertEqual(len(digest), 64)
                int(digest, 16)
                parsed[name] = digest
            self.assertEqual(
                sorted(parsed),
                ["blackwall-v0.2.0-linux-x86_64.tar.gz", "blackwall-v0.2.0-windows-x64.zip"],
            )

            for name, digest in parsed.items():
                with open(os.path.join(out_dir, name), "rb") as handle:
                    actual = hashlib.sha256(handle.read()).hexdigest()
                self.assertEqual(digest, actual)
            self.assertEqual(parsed["blackwall-v0.2.0-windows-x64.zip"],
                             package_release.sha256_file(zip_path))
            self.assertEqual(parsed["blackwall-v0.2.0-linux-x86_64.tar.gz"],
                             package_release.sha256_file(tgz_path))

    def test_checksum_file_does_not_hash_itself_and_survives_a_rewrite(self):
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = os.path.join(tmp, "out")
            _write(os.path.join(out_dir, "blackwall-v0.2.0-windows-x64.zip"), b"")
            os.remove(os.path.join(out_dir, "blackwall-v0.2.0-windows-x64.zip"))
            stage = os.path.join(tmp, "stage")
            _write(os.path.join(stage, "VERSION"), "0.2.0\n")
            package_release.create_archive(
                stage, os.path.join(out_dir, "blackwall-v0.2.0-windows-x64.zip"))

            sums_path = os.path.join(out_dir, "SHA256SUMS.txt")
            package_release.write_checksums_file(out_dir, sums_path)
            first = _read_text(sums_path)
            # A second write over the existing file is identical.
            package_release.write_checksums_file(out_dir, sums_path)
            second = _read_text(sums_path)
            self.assertEqual(first, second)
            self.assertNotIn("SHA256SUMS.txt", first)

    def test_checksum_writer_refuses_a_directory_without_archives(self):
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = os.path.join(tmp, "empty")
            os.makedirs(out_dir, exist_ok=True)
            _write(os.path.join(out_dir, "README.txt"), "no archives here\n")
            sums_path = os.path.join(out_dir, "SHA256SUMS.txt")
            with self.assertRaises(ValueError) as ctx:
                package_release.write_checksums_file(out_dir, sums_path)
            self.assertIn("No release archives found", str(ctx.exception))

    def test_archives_hold_the_staged_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            _, zip_path, tgz_path = self._archives(tmp)
            with zipfile.ZipFile(zip_path, "r") as zf:
                self.assertIn("VERSION", zf.namelist())
            with tarfile.open(tgz_path, "r:gz") as tf:
                self.assertIn("VERSION", tf.getnames())

    def test_unsupported_archive_suffix_is_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = os.path.join(tmp, "stage")
            _write(os.path.join(stage, "VERSION"), "0.2.0\n")
            with self.assertRaises(ValueError):
                package_release.create_archive(stage, os.path.join(tmp, "out", "release.rar"))


class TestCommandLineNegativePaths(unittest.TestCase):
    """The CLI exit codes the release lane branches on."""

    def test_verify_manifest_cli_accepts_a_clean_stage(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = os.path.join(tmp, "stage")
            _write(os.path.join(stage, "lilith.exe"), b"MZ_STUB")
            package_release.write_package_manifest(stage, "0.2.0", "windows-x64")

            proc = _run_cli(["--verify-manifest", stage])
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("Manifest verified", proc.stdout)

    def test_verify_manifest_cli_refuses_an_altered_hash(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = os.path.join(tmp, "stage")
            _write(os.path.join(stage, "lilith.exe"), b"MZ_STUB")
            package_release.write_package_manifest(stage, "0.2.0", "windows-x64")
            manifest_path = os.path.join(stage, "package-manifest.json")
            with open(manifest_path, "r", encoding="utf-8") as handle:
                manifest = json.load(handle)
            original = manifest["files"][0]["sha256"]
            manifest["files"][0]["sha256"] = ("0" if original[0] != "0" else "1") + original[1:]
            _write(manifest_path, json.dumps(manifest, indent=2) + "\n")

            proc = _run_cli(["--verify-manifest", stage])
            self.assertEqual(proc.returncode, 1)
            self.assertIn("ERROR:", proc.stderr)
            self.assertIn("SHA-256 mismatch", proc.stderr)

    def test_verify_manifest_cli_refuses_a_missing_manifest(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = os.path.join(tmp, "stale-stage")
            os.makedirs(stage, exist_ok=True)
            proc = _run_cli(["--verify-manifest", stage])
            self.assertEqual(proc.returncode, 1)
            self.assertIn("Missing package-manifest.json", proc.stderr)

    def test_mismatched_tag_cli_fails_before_any_work(self):
        version = package_release.read_repo_version()
        wrong_tag = f"v{version}-wrong"
        with tempfile.TemporaryDirectory() as tmp:
            stage = os.path.join(tmp, "stage")
            _write(os.path.join(stage, "lilith.exe"), b"MZ_STUB")
            package_release.write_package_manifest(stage, "0.2.0", "windows-x64")

            proc = _run_cli(["--tag", wrong_tag, "--verify-manifest", stage])
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("does not match VERSION", proc.stderr)
            self.assertIn("PKG-1", proc.stderr)
            self.assertNotIn("Manifest verified", proc.stdout)

    def test_matching_tag_cli_accepts_the_tree_version(self):
        version = package_release.read_repo_version()
        with tempfile.TemporaryDirectory() as tmp:
            stage = os.path.join(tmp, "stage")
            _write(os.path.join(stage, "lilith.exe"), b"MZ_STUB")
            package_release.write_package_manifest(stage, "0.2.0", "windows-x64")

            proc = _run_cli(["--tag", f"v{version}", "--verify-manifest", stage])
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("Manifest verified", proc.stdout)

    def test_write_checksums_cli_reports_a_directory_without_archives(self):
        with tempfile.TemporaryDirectory() as tmp:
            proc = _run_cli(["--write-checksums", tmp])
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("No release archives found", proc.stderr)


class TestGatesJobWiring(unittest.TestCase):
    """The new test runs in the gates job on the normal pull-request lane."""

    def test_gates_job_runs_the_package_release_test(self):
        body = _gates_job_text()
        self.assertIn("gates:", body)
        self.assertIn("python3 -m unittest tests/test_package_release.py", body)

    def test_gates_job_stays_on_the_pull_request_lane(self):
        with open(CI_WORKFLOW, "r", encoding="utf-8") as handle:
            text = handle.read()
        self.assertIn("pull_request:", text)
        body = _gates_job_text()
        self.assertIn("runs-on: ubuntu-latest", body)


if __name__ == "__main__":
    unittest.main()
