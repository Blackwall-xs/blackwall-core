#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/frame_diff.py and the committed golden frame manifest (#854).

Standard library only: unittest + tempfile. No tracked file is mutated.
"""

import contextlib
import io
import os
import shutil
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(REPO_ROOT, "tools")
FIXTURE_DIR = os.path.join(REPO_ROOT, "tests", "fixtures", "golden")
MANIFEST_PATH = os.path.join(FIXTURE_DIR, "manifest.txt")
sys.path.insert(0, TOOLS_DIR)

import frame_diff  # noqa: E402


def run_cli(argv):
    stream = io.StringIO()
    with contextlib.redirect_stdout(stream):
        code = frame_diff.main(argv)
    return code, stream.getvalue()


class TestPpmAndHash(unittest.TestCase):
    def test_p3_roundtrip(self):
        rgb = bytes([0, 1, 2, 253, 254, 255, 10, 20, 30, 40, 50, 60])
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "tiny.ppm")
            frame_diff.write_ppm3(path, 2, 2, rgb)
            width, height, read, maxval = frame_diff.read_ppm(path)
        self.assertEqual((width, height, maxval), (2, 2, 255))
        self.assertEqual(read, rgb)

    def test_p6_read(self):
        rgb = bytes([9, 8, 7, 6, 5, 4])
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "tiny6.ppm")
            with open(path, "wb") as handle:
                handle.write(b"P6\n2 1\n255\n" + rgb)
            width, height, read, maxval = frame_diff.read_ppm(path)
        self.assertEqual((width, height, maxval), (2, 1, 255))
        self.assertEqual(read, rgb)

    def test_p3_16bit_roundtrip(self):
        values = [0, 1, 65534, 65535, 1000, 2000]
        samples = b"".join(value.to_bytes(2, "big") for value in values)
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "tiny16.ppm")
            frame_diff.write_ppm3(path, 2, 1, samples, maxval=65535)
            width, height, read, maxval = frame_diff.read_ppm(path)
        self.assertEqual((width, height, maxval), (2, 1, 65535))
        self.assertEqual(read, samples)

    def test_p6_16bit_read(self):
        values = [0, 1000, 32768, 65534, 65535, 1]
        samples = b"".join(value.to_bytes(2, "big") for value in values)
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "tiny16b.ppm")
            with open(path, "wb") as handle:
                handle.write(b"P6\n2 1\n65535\n" + samples)
            width, height, read, maxval = frame_diff.read_ppm(path)
        self.assertEqual((width, height, maxval), (2, 1, 65535))
        self.assertEqual(read, samples)

    def test_p6_16bit_short_is_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "short16.ppm")
            with open(path, "wb") as handle:
                handle.write(b"P6\n2 1\n65535\n" + bytes(3))
            with self.assertRaises(ValueError):
                frame_diff.read_ppm(path)

    def test_16bit_exact_and_tolerance_rules(self):
        golden_values = [0, 1000, 2000, 30000, 40000, 65535]
        golden_samples = b"".join(value.to_bytes(2, "big") for value in golden_values)
        golden = (2, 1, golden_samples, 65535)
        exact = frame_diff.compare_images(golden, golden, exact=True, label="hdr.ppm")
        self.assertTrue(exact["ok"], exact["message"])
        changed = [0, 1000, 2000, 30000, 40000, 65534]
        changed_samples = b"".join(value.to_bytes(2, "big") for value in changed)
        actual = (2, 1, changed_samples, 65535)
        failed = frame_diff.compare_images(actual, golden, exact=True, label="hdr.ppm")
        self.assertFalse(failed["ok"])
        self.assertIn("hdr.ppm", failed["message"])
        self.assertIn("differing_pixels=1", failed["message"])
        self.assertIn("max_channel_delta=1", failed["message"])
        inside = frame_diff.compare_images(actual, golden, max_channel_delta=1,
                                           max_differing_fraction=0.5, label="hdr.ppm")
        self.assertTrue(inside["ok"], inside["message"])
        beyond = frame_diff.compare_images(actual, golden, max_channel_delta=0,
                                           max_differing_fraction=0.5, label="hdr.ppm")
        self.assertFalse(beyond["ok"])
        self.assertIn("max_channel_delta=1", beyond["message"])

    def test_fnv1a64_known_values(self):
        self.assertEqual(frame_diff.fnv1a64(b""), 14695981039346656037)
        self.assertEqual(frame_diff.format_hash(frame_diff.fnv1a64(b"a")), "0xaf63dc4c8601ec8c")


class TestGoldenManifest(unittest.TestCase):
    def setUp(self):
        self.entries = frame_diff.parse_manifest(MANIFEST_PATH)
        self.by_id = {entry["id"]: entry for entry in self.entries}

    def test_manifest_entries_and_reasons(self):
        self.assertEqual(set(self.by_id), {
            "clear-textured-raster",
            "compute-readback",
            "srgb-linear-clear",
            "msaa4-resolve",
            "hdr10-pq-readback",
        })
        raster = self.by_id["clear-textured-raster"]
        compute = self.by_id["compute-readback"]
        self.assertEqual((raster["width"], raster["height"]), (64, 64))
        self.assertEqual(raster["rule"], "tolerance")
        self.assertGreater(raster["max_channel_delta"], 0)
        self.assertGreater(raster["max_differing_fraction"], 0.0)
        self.assertEqual((compute["width"], compute["height"]), (16, 16))
        self.assertEqual(compute["rule"], "exact")
        self.assertEqual(self.by_id["srgb-linear-clear"]["adapter"], "any")
        self.assertEqual(self.by_id["msaa4-resolve"]["adapter"], "discrete")
        hdr = self.by_id["hdr10-pq-readback"]
        self.assertEqual(hdr["maxval"], 65535)
        self.assertEqual(hdr["adapter"], "any")
        for entry in self.entries:
            self.assertTrue(entry["reason"].strip(), entry["id"])
            self.assertTrue(os.path.isfile(os.path.join(FIXTURE_DIR, entry["file"])))

    def test_committed_manifest_and_fixtures_verify(self):
        code, output = run_cli(["verify", "--manifest", MANIFEST_PATH])
        self.assertEqual(code, 0, output)
        self.assertIn("PASS clear-textured-raster.ppm", output)
        self.assertIn("PASS compute-readback.ppm", output)
        self.assertIn("PASS srgb-linear-clear.ppm", output)
        self.assertIn("PASS msaa4-resolve.ppm", output)
        self.assertIn("PASS hdr10-pq-readback.ppm", output)

    def test_hash_command_matches_manifest(self):
        entry = self.by_id["compute-readback"]
        code, output = run_cli(["hash", os.path.join(FIXTURE_DIR, entry["file"])])
        self.assertEqual(code, 0)
        self.assertEqual(output.strip(), frame_diff.format_hash(entry["hash"]))

    def test_perturbation_inside_tolerance_passes(self):
        entry = self.by_id["clear-textured-raster"]
        golden = frame_diff.read_ppm(os.path.join(FIXTURE_DIR, entry["file"]))
        rgb = bytearray(golden[2])
        rgb[0] = (rgb[0] + 2) & 0xFF
        result = frame_diff.compare_entry((golden[0], golden[1], bytes(rgb)), golden, entry)
        self.assertTrue(result["ok"], result["message"])
        self.assertEqual(result["differing_pixels"], 1)
        self.assertEqual(result["max_channel_delta"], 2)

    def test_perturbation_beyond_channel_delta_fails(self):
        entry = self.by_id["clear-textured-raster"]
        golden = frame_diff.read_ppm(os.path.join(FIXTURE_DIR, entry["file"]))
        rgb = bytearray(golden[2])
        rgb[3] = (rgb[3] + 9) & 0xFF
        with tempfile.TemporaryDirectory() as directory:
            actual = os.path.join(directory, entry["file"])
            frame_diff.write_ppm3(actual, golden[0], golden[1], bytes(rgb))
            code, output = run_cli([
                "compare", actual, os.path.join(FIXTURE_DIR, entry["file"]),
                "--max-channel-delta", str(entry["max_channel_delta"]),
                "--max-differing-fraction", str(entry["max_differing_fraction"]),
            ])
        self.assertEqual(code, 1)
        self.assertIn(entry["file"], output)
        self.assertIn("differing_pixels=1", output)
        self.assertIn("max_channel_delta=9", output)

    def test_perturbation_beyond_fraction_fails(self):
        entry = self.by_id["clear-textured-raster"]
        golden = frame_diff.read_ppm(os.path.join(FIXTURE_DIR, entry["file"]))
        rgb = bytearray(golden[2])
        total = golden[0] * golden[1]
        for pixel in range(0, int(total * 0.03)):
            rgb[pixel * 3] = (rgb[pixel * 3] + 1) & 0xFF
        result = frame_diff.compare_entry((golden[0], golden[1], bytes(rgb)), golden, entry)
        self.assertFalse(result["ok"])
        self.assertEqual(result["max_channel_delta"], 1)
        self.assertIn(entry["file"], result["message"])
        self.assertGreater(result["differing_fraction"], entry["max_differing_fraction"])

    def test_exact_entry_fails_on_one_pixel(self):
        entry = self.by_id["compute-readback"]
        golden = frame_diff.read_ppm(os.path.join(FIXTURE_DIR, entry["file"]))
        rgb = bytearray(golden[2])
        rgb[5] = (rgb[5] + 1) & 0xFF
        result = frame_diff.compare_entry((golden[0], golden[1], bytes(rgb)), golden, entry)
        self.assertFalse(result["ok"])
        self.assertIn(entry["file"], result["message"])
        self.assertIn("differing_pixels=1", result["message"])
        self.assertIn("max_channel_delta=1", result["message"])

    def test_16bit_entry_perturbation_rules(self):
        entry = self.by_id["hdr10-pq-readback"]
        golden = frame_diff.read_ppm(os.path.join(FIXTURE_DIR, entry["file"]))
        samples = bytearray(golden[2])
        low = int.from_bytes(samples[0:2], "big")
        samples[0:2] = ((low + 1) & 0xFFFF).to_bytes(2, "big")
        inside = frame_diff.compare_entry((golden[0], golden[1], bytes(samples), 65535),
                                         golden, entry)
        self.assertTrue(inside["ok"], inside["message"])
        self.assertEqual(inside["differing_pixels"], 1)
        samples[0:2] = ((low + entry["max_channel_delta"] + 1) & 0xFFFF).to_bytes(2, "big")
        outside = frame_diff.compare_entry((golden[0], golden[1], bytes(samples), 65535),
                                          golden, entry)
        self.assertFalse(outside["ok"])
        self.assertIn(entry["file"], outside["message"])
        self.assertIn("differing_pixels=1", outside["message"])

    def test_verify_actual_dir_reports_a_perturbed_frame(self):
        with tempfile.TemporaryDirectory() as directory:
            for entry in self.entries:
                shutil.copyfile(os.path.join(FIXTURE_DIR, entry["file"]),
                                os.path.join(directory, entry["file"]))
            code, _ = run_cli(["verify", "--manifest", MANIFEST_PATH, "--actual-dir", directory])
            self.assertEqual(code, 0)
            entry = self.by_id["compute-readback"]
            path = os.path.join(directory, entry["file"])
            width, height, rgb, maxval = frame_diff.read_ppm(path)
            rgb = bytearray(rgb)
            rgb[0] = (rgb[0] + 1) & 0xFF
            frame_diff.write_ppm3(path, width, height, bytes(rgb), maxval=maxval)
            code, output = run_cli(["verify", "--manifest", MANIFEST_PATH, "--actual-dir", directory])
        self.assertEqual(code, 1)
        self.assertIn("FAIL compute-readback.ppm", output)
        self.assertIn("differing_pixels=1", output)


if __name__ == "__main__":
    unittest.main()
