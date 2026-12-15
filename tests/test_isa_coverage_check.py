#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/isa_coverage_check.py (Issue #420)."""

import io
import json
import os
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ElementTree
from contextlib import redirect_stdout

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO_ROOT, "tools"))

import isa_coverage_check as icc  # noqa: E402

MANIFEST_PATH = os.path.join(REPO_ROOT, "tools", "isa_coverage_manifest.txt")
HEADER_PATH = os.path.join(REPO_ROOT, "src", "gpu", "rdna2_opcodes.h")


def _write_synthetic_spec(directory, families_dict):
    """Write a minimal synthetic amdgpu_isa_rdna2.xml in `directory`."""
    root = ElementTree.Element("ISA")
    arch = ElementTree.SubElement(root, "Architecture")
    arch_name = ElementTree.SubElement(arch, "ArchitectureName")
    arch_name.text = "AMD RDNA 2"
    instructions = ElementTree.SubElement(root, "Instructions")

    for enc_name, entries in families_dict.items():
        for opcode, name in entries:
            inst = ElementTree.SubElement(instructions, "Instruction")
            iname = ElementTree.SubElement(inst, "InstructionName")
            iname.text = name
            encs = ElementTree.SubElement(inst, "InstructionEncodings")
            enc = ElementTree.SubElement(encs, "InstructionEncoding")
            ename = ElementTree.SubElement(enc, "EncodingName")
            ename.text = "ENC_" + enc_name.upper()
            op = ElementTree.SubElement(enc, "Opcode", Radix="10")
            op.text = str(opcode)

    xml_path = os.path.join(directory, "amdgpu_isa_rdna2.xml")
    ElementTree.ElementTree(root).write(xml_path, encoding="utf-8", xml_declaration=True)
    return xml_path


class TestIsaCoverageCheck(unittest.TestCase):
    def setUp(self):
        self.modeled, self.absent, self.foreign, self.unlisted, self.aliases, self.mirrors = (
            icc.parse_manifest(MANIFEST_PATH)
        )
        self.tables = icc.parse_tables(HEADER_PATH)
        self.modeled_by_spec = {f["spec"]: f for f in self.modeled}

    def _base_spec_families(self):
        """Build synthetic spec entries matching the decoder's 20 families."""
        unlisted_names = {r["name"].strip().lower() for r in self.unlisted}
        alias_map = {r["decoder"].strip().lower(): r["spec"].strip().lower() for r in self.aliases}
        spec_families = {}
        for fam in self.modeled:
            if fam["table"] == "-":
                spec_families[fam["spec"]] = [(0, fam["spec"])]
            else:
                entries = []
                for op, name in self.tables[fam["table"]]["entries"]:
                    low = name.strip().lower()
                    if low in unlisted_names:
                        continue
                    entries.append((op, alias_map.get(low, low)))
                spec_families[fam["spec"]] = entries
        return spec_families

    def test_inventory_mode_passes(self):
        findings = icc.check_manifest(self.modeled, self.tables, self.mirrors)
        drift = [f for f in findings if f.kind in icc.DRIFT_KINDS]
        self.assertEqual(drift, [])
        table_ours, mirrored_ours, resolved_ours = icc.resolve_family_maps(
            self.modeled_by_spec["vop3"], self.tables, self.modeled_by_spec, self.mirrors
        )
        self.assertEqual(len(table_ours), 116)
        self.assertEqual(len(mirrored_ours), 324)
        self.assertEqual(len(resolved_ours), 440)
        # Shadowing rule: 0x2FF v_lshlrev_b64 sits inside VINTRP block (0x200-0x2FF)
        # and must come from VOP3's own table, not mirrored_ours.
        self.assertIn(0x2FF, table_ours)
        self.assertNotIn(0x2FF, mirrored_ours)
        self.assertEqual(resolved_ours[0x2FF], "v_lshlrev_b64")

    def test_vop3_426_slots_116_plus_310_mirrored_zero_unnamed(self):
        spec_families = self._base_spec_families()
        # Construct 426 VOP3 slots = all 116 VOP3-only rows + 310 mirrored slots
        # (190 VOPC + 40 VOP2 + 77 VOP1 + 3 VINTRP = 310).
        vop3_only = [(op, name.lower()) for op, name in self.tables["VOP3"]["entries"]]
        mirrored_vopc = [(0x000 + op, name.lower()) for op, name in self.tables["VOPC"]["entries"][:190]]
        mirrored_vop2 = [(0x100 + op, name.lower()) for op, name in self.tables["VOP2"]["entries"][:40]]
        mirrored_vop1 = [(0x180 + op, name.lower()) for op, name in self.tables["VOP1"]["entries"][:77]]
        mirrored_vintrp = [(0x200 + op, name.lower()) for op, name in self.tables["VINTRP"]["entries"][:3]]
        spec_families["vop3"] = (
            vop3_only + mirrored_vopc + mirrored_vop2 + mirrored_vop1 + mirrored_vintrp
        )
        self.assertEqual(len(spec_families["vop3"]), 426)

        with tempfile.TemporaryDirectory() as tmpdir:
            _write_synthetic_spec(tmpdir, spec_families)
            json_path = os.path.join(tmpdir, "out.json")
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = icc.main(["--spec", tmpdir, "--json", json_path])
            self.assertEqual(rc, 0, buf.getvalue())
            with open(json_path, "r", encoding="utf-8") as handle:
                payload = json.load(handle)

        vop3 = payload["name_resolution"]["vop3"]
        self.assertEqual(vop3["spec"], 426)
        self.assertEqual(vop3["table"], 116)
        self.assertEqual(vop3["mirrored"], 310)
        self.assertEqual(vop3["resolved"], 426)
        self.assertEqual(vop3["unnamed"], 0)
        format_gaps = [
            f for f in payload["findings"]
            if f["kind"] == "format-gap" and f["family"] == "vop3"
        ]
        self.assertEqual(format_gaps, [])

    def test_vop3_with_unlisted_and_alias_mirrors_zero_unnamed(self):
        spec_families = self._base_spec_families()
        alias_map = {r["decoder"].strip().lower(): r["spec"].strip().lower() for r in self.aliases}
        # 114 VOP3-only (2 unlisted excluded) + 312 mirrored (190+40+79+3) = 426
        vop3_only = spec_families["vop3"]
        self.assertEqual(len(vop3_only), 114)
        mirrored = (
            [(0x000 + op, alias_map.get(name.lower(), name.lower()))
             for op, name in self.tables["VOPC"]["entries"][:190]]
            + [(0x100 + op, alias_map.get(name.lower(), name.lower()))
               for op, name in self.tables["VOP2"]["entries"][:40]]
            + [(0x180 + op, alias_map.get(name.lower(), name.lower()))
               for op, name in self.tables["VOP1"]["entries"][:79]]
            + [(0x200 + op, alias_map.get(name.lower(), name.lower()))
               for op, name in self.tables["VINTRP"]["entries"][:3]]
        )
        spec_families["vop3"] = vop3_only + mirrored
        self.assertEqual(len(spec_families["vop3"]), 426)

        with tempfile.TemporaryDirectory() as tmpdir:
            _write_synthetic_spec(tmpdir, spec_families)
            json_path = os.path.join(tmpdir, "out.json")
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = icc.main(["--spec", tmpdir, "--json", json_path])
            self.assertEqual(rc, 0, buf.getvalue())
            with open(json_path, "r", encoding="utf-8") as handle:
                payload = json.load(handle)

        vop3 = payload["name_resolution"]["vop3"]
        self.assertEqual(vop3["spec"], 426)
        self.assertEqual(vop3["table"], 116)
        self.assertEqual(vop3["mirrored"], 312)
        self.assertEqual(vop3["resolved"], 426)
        self.assertEqual(vop3["unnamed"], 0)
        self.assertEqual(vop3["unexpected"], 2)
        self.assertEqual(vop3["renamed"], 2)

    def test_drift_injection_unmodeled_and_renamed_mirror(self):
        spec_families = self._base_spec_families()
        # Inject an unmodeled VOP3 slot and a renamed mirrored VOP2 slot (0x103).
        spec_families["vop3"].append((0x3FE, "v_fake_unmodeled_op"))
        spec_families["vop3"].append((0x103, "v_wrong_mirrored_name"))

        with tempfile.TemporaryDirectory() as tmpdir:
            _write_synthetic_spec(tmpdir, spec_families)
            json_path = os.path.join(tmpdir, "out.json")
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = icc.main(["--spec", tmpdir, "--json", json_path])
            self.assertEqual(rc, 3)
            with open(json_path, "r", encoding="utf-8") as handle:
                payload = json.load(handle)

        vop3 = payload["name_resolution"]["vop3"]
        self.assertEqual(vop3["unnamed"], 1)
        kinds = {(f["kind"], f["family"]) for f in payload["findings"]}
        self.assertIn(("unmodeled", "vop3"), kinds)
        self.assertIn(("renamed", "vop3"), kinds)

    def test_drift_injection_overlapping_mirror(self):
        bad_mirrors = list(self.mirrors) + [
            {"target": "vop3", "source": "vop2", "base": 0x080, "span": 0x100}
        ]
        findings = icc.check_manifest(self.modeled, self.tables, bad_mirrors)
        drift = [f for f in findings if f.kind == "manifest"]
        self.assertTrue(any("overlaps" in f.detail for f in drift))


if __name__ == "__main__":
    unittest.main()
