#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""isa_coverage_check.py - compare the decoder's tables with AMD's ISA spec.

Issue #344.  The decoder lists the instructions it can name in
`src/gpu/rdna2_opcodes.h`.  AMD publishes a machine-readable RDNA2 ISA
specification - a single XML file per architecture, one `Instruction` element
per instruction with one `InstructionEncoding` element per encoding it has -
that lists the instructions the hardware has.  This tool reads both and reports
the difference: families the spec lists and the decoder has no table for,
opcodes the spec lists and the decoder does not, opcodes the decoder has and
the spec does not list, and opcodes the two spell differently.

The specification copy is selected by name, never by sniffing its content: the
archive AMD publishes carries ten architecture files (two CDNA and five RDNA
generations at the 2026-08 release), so `--arch` names the architecture and the
tool takes the file whose own name is `amdgpu_isa_<arch>.xml` and whose
`ArchitectureName` declares that architecture.  Every other file in a supplied
directory is ignored on purpose, and a copy named anything else is refused
rather than compared against the wrong generation.

The spec-side schema this tool was written against (release 2026-08-06):
`Instruction/InstructionName` carries the instruction, each
`Instruction/InstructionEncodings/InstructionEncoding` carries an
`EncodingName` and one `Opcode` with a `Radix` attribute, and the base family
is the `ENC_<family>` prefix of that `EncodingName`.  The variant encodings -
the literal-tail, SDWA, DPP and non-sequential-address forms - are separate
`InstructionEncoding` elements under a suffix of the same name
(`VOP1_VOP_SDWA`, `MIMG_NSA2`, `SOP2_INST_LITERAL`), so they are folded back
into their family and counted apart; they describe a second format for an
opcode the family already lists, not a second opcode.

Clean-room (CONTRIBUTING.md section 4): the specification is read for facts
only.  Nothing from it is copied into this repository and no spec file is
vendored - the tool takes a path to a copy the operator already holds, and it
downloads nothing.  The family and instruction names it prints come from the
manifest and from the local copy of the spec, never into the tree.

The manifest `tools/isa_coverage_manifest.txt` is the shared record of what is
modeled and what is deliberately not;
`tests/test_rdna2_isa_coverage.cpp` pins the same file against the tables the
decoder actually compiles.

Usage:

    python tools/isa_coverage_check.py --spec <dir-or-file> [--spec ...]
    python tools/isa_coverage_check.py --spec <dir> --arch rdna2
    python tools/isa_coverage_check.py              # inventory check only

Exit status: 0 when the comparison found nothing or only acknowledged gaps,
3 when it found drift, 2 when a spec copy was required and none was supplied,
1 on a usage or parse error.
"""

import argparse
import json
import os
import re
import sys
import xml.etree.ElementTree as ElementTree

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_MANIFEST = os.path.join(REPO_ROOT, "tools", "isa_coverage_manifest.txt")
DEFAULT_HEADER = os.path.join(REPO_ROOT, "src", "gpu", "rdna2_opcodes.h")

# The element and attribute names the specification has used for an instruction
# and its opcode, in the order they are tried.  When a copy of the spec names
# them differently the tool says which element names it did find instead of
# silently comparing nothing.  `InstructionName` is the current schema; the rest
# are kept so an older or newer release degrades to a partial comparison the
# operator can see rather than to a clean one.
NAME_KEYS = ("InstructionName", "Opcode_Name", "Op", "Name", "name", "opcode_name")
OPCODE_KEYS = ("Opcode", "opcode", "Encoding")
FAMILY_KEYS = ("EncodingName", "Encoding", "Family", "family")

# The architecture this decoder implements, and the file name the specification
# archive uses for it.  Selection is by name: the archive holds one file per
# architecture and comparing this decoder against another generation's file
# would report every difference as drift.
DEFAULT_ARCH = "rdna2"
SPEC_FILE = "amdgpu_isa_{}.xml"
ARCH_NAME = {"rdna2": "rdna 2"}

ENCODING_PREFIX = "ENC_"

# Encoding names that carry the memory segment inside the name instead of the
# family, plus the family spellings the decoder uses on its own side.
ENCODING_FAMILY = {
    "FLAT_GLBL": "global",
    "FLAT_GLOBAL": "global",
    "FLAT_SCRATCH": "scratch",
    "FLAT": "flat",
}

TABLE_RE = re.compile(
    r"inline constexpr\s+OpcodeEntry\s+(\w+)\[\]\s*=\s*\{(.*?)\n\};", re.S)
ENTRY_RE = re.compile(r"\{\s*0x([0-9a-fA-F]+)\s*,\s*\"([^\"]*)\"\s*\}")
COUNT_RE = r"inline constexpr\s+size_t\s+{}_COUNT\s*=\s*(\d+)\s*;"

# The findings that mean the decoder is behind the specification and the ones
# that record a gap the manifest already accepts.
DRIFT_KINDS = ("unmodeled", "unmodeled-family", "unexpected", "renamed",
               "unlisted-family", "manifest")


class Issue:
    """One thing the inventory check or the comparison found."""

    def __init__(self, kind, family, detail):
        self.kind = kind
        self.family = family
        self.detail = detail

    def __str__(self):
        return "{} [{}]: {}".format(self.kind, self.family, self.detail)


def parse_manifest(path):
    """Read the manifest into its directive lists."""
    modeled, absent, foreign, unlisted, aliases, mirrors = [], [], [], [], [], []
    with open(path, "r", encoding="utf-8") as handle:
        for line_no, raw in enumerate(handle, 1):
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split()
            kind = parts[0]
            if kind == "modeled":
                if len(parts) != 5:
                    raise SystemExit("{}:{}: modeled needs 4 fields, got {}".format(
                        path, line_no, len(parts) - 1))
                modeled.append({
                    "spec": parts[1].lower(),
                    "table": parts[2],
                    "count": int(parts[3]),
                    "encoding": parts[4],
                })
            elif kind in ("absent", "foreign", "unlisted"):
                if len(parts) < 3:
                    raise SystemExit("{}:{}: {} needs a name and a reason".format(
                        path, line_no, kind))
                record = {"name": parts[1], "reason": " ".join(parts[2:])}
                {"absent": absent, "foreign": foreign,
                 "unlisted": unlisted}[kind].append(record)
            elif kind == "alias":
                if len(parts) < 4:
                    raise SystemExit(
                        "{}:{}: alias needs a decoder name, a spec name and a "
                        "reason".format(path, line_no))
                aliases.append({"decoder": parts[1].lower(), "spec": parts[2].lower(),
                                "reason": " ".join(parts[3:])})
            elif kind == "mirror":
                if len(parts) != 5:
                    raise SystemExit(
                        "{}:{}: mirror needs 4 fields, got {}".format(
                            path, line_no, len(parts) - 1))
                mirrors.append({
                    "target": parts[1].lower(),
                    "source": parts[2].lower(),
                    "base": int(parts[3], 0),
                    "span": int(parts[4], 0),
                })
            else:
                raise SystemExit("{}:{}: unknown directive {!r}".format(
                    path, line_no, kind))
    return modeled, absent, foreign, unlisted, aliases, mirrors


def parse_tables(path):
    """Read the decoder's opcode tables out of the header."""
    with open(path, "r", encoding="utf-8") as handle:
        source = handle.read()
    tables = {}
    for match in TABLE_RE.finditer(source):
        name = match.group(1)
        entries = [(int(op, 16), opname)
                   for op, opname in ENTRY_RE.findall(match.group(2))]
        declared = re.search(COUNT_RE.format(name), source)
        tables[name] = {
            "entries": entries,
            "declared_count": int(declared.group(1)) if declared else None,
        }
    return tables


def check_manifest(modeled, tables, mirrors=None):
    """Whether every modeled family matches the table it names."""
    issues = []
    claimed = {}
    by_spec = {family["spec"]: family for family in modeled}
    for family in modeled:
        table = family["table"]
        if table == "-":
            continue
        if table in claimed:
            issues.append(Issue("manifest", family["spec"],
                                "table {} is claimed by {} and {}".format(
                                    table, claimed[table], family["spec"])))
        claimed[table] = family["spec"]
        if table not in tables:
            issues.append(Issue("manifest", family["spec"],
                                "table {} is not in the header".format(table)))
            continue
        entries = tables[table]["entries"]
        declared = tables[table]["declared_count"]
        if declared != len(entries):
            issues.append(Issue(
                "manifest", family["spec"],
                "{}_COUNT says {} and the table holds {}".format(
                    table, declared, len(entries))))
        if family["count"] != len(entries):
            issues.append(Issue(
                "manifest", family["spec"],
                "the manifest expects {} entries in {} and the table holds {}".format(
                    family["count"], table, len(entries))))
        opcodes = [opcode for opcode, _ in entries]
        if opcodes != sorted(opcodes):
            issues.append(Issue(
                "manifest", family["spec"],
                "{} is not sorted; the decoder binary-searches it".format(table)))
        if len(set(opcodes)) != len(opcodes):
            issues.append(Issue("manifest", family["spec"],
                                "{} repeats an opcode".format(table)))
    for table in tables:
        if table not in claimed:
            issues.append(Issue("manifest", table,
                                "table in the header with no manifest line"))

    ranges_by_target = {}
    for mirror in mirrors or []:
        target = mirror["target"]
        source = mirror["source"]
        base = mirror["base"]
        span = mirror["span"]
        if target not in by_spec or by_spec[target]["table"] == "-":
            issues.append(Issue("manifest", target,
                                "mirror target {} is not a modeled table family".format(target)))
            continue
        if source not in by_spec or by_spec[source]["table"] == "-":
            issues.append(Issue("manifest", target,
                                "mirror source {} is not a modeled table family".format(source)))
            continue
        if base < 0 or span <= 0:
            issues.append(Issue("manifest", target,
                                "mirror {} -> {} has invalid range 0x{:03x}+0x{:x}".format(
                                    target, source, base, span)))
            continue
        for prev_base, prev_end, prev_src in ranges_by_target.get(target, []):
            if base < prev_end and (base + span) > prev_base:
                issues.append(Issue(
                    "manifest", target,
                    "mirror {} (0x{:03x}-0x{:03x}) overlaps {} (0x{:03x}-0x{:03x})".format(
                        source, base, base + span - 1, prev_src, prev_base, prev_end - 1)))
        ranges_by_target.setdefault(target, []).append((base, base + span, source))
        src_table = by_spec[source]["table"]
        if src_table in tables:
            for opcode, _ in tables[src_table]["entries"]:
                if opcode < 0 or opcode >= span:
                    issues.append(Issue(
                        "manifest", target,
                        "{} holds opcode 0x{:03x}, outside mirror span 0x{:x}".format(
                            src_table, opcode, span)))
    return issues


def spec_file_name(arch):
    """The file name the specification archive uses for one architecture."""
    return SPEC_FILE.format("".join(
        ch for ch in arch.strip().lower() if ch.isalnum() or ch == "_"))


def select_spec_files(paths, arch):
    """Pick the one specification file for `arch` out of the supplied paths.

    Selection is by name.  The published archive carries one file per
    architecture - CDNA and every RDNA generation - so a directory is searched
    for the architecture's own file name and nothing else is read.  A file the
    operator names explicitly has to carry that name too: comparing this
    decoder against another generation's file would report every difference as
    drift.
    """
    wanted = spec_file_name(arch)
    found = []
    rejected = []
    for path in paths or []:
        if os.path.isdir(path):
            for name in sorted(os.listdir(path)):
                if name.lower() == wanted:
                    found.append(os.path.join(path, name))
                elif name.lower().endswith(".xml"):
                    rejected.append(name)
        elif os.path.isfile(path) and os.path.basename(path).lower() == wanted:
            found.append(path)
        elif os.path.isfile(path):
            rejected.append(os.path.basename(path))
        else:
            print("spec path not usable: {}".format(path), file=sys.stderr)
    if not found:
        print("SPEC-ARCH-ABSENT: no copy of {} under the supplied paths".format(wanted),
              file=sys.stderr)
        if rejected:
            print("  files present that were not read: {}".format(
                ", ".join(sorted(set(rejected))[:12])), file=sys.stderr)
            print("  pass --arch with the architecture this decoder implements, "
                  "or supply the file itself", file=sys.stderr)
    return sorted(set(found))


def _text(element, keys):
    """The first child or attribute among `keys` that carries a value."""
    for key in keys:
        child = element.find(key)
        if child is not None and child.text and child.text.strip():
            return child.text.strip()
        value = element.get(key)
        if value and value.strip():
            return value.strip()
    return None


def _local(tag):
    """The element name without a namespace prefix."""
    return tag.split("}")[-1] if isinstance(tag, str) else ""


def encoding_family(encoding_name):
    """The base encoding family an EncodingName belongs to.

    `ENC_<family>` is the plain form.  The variant encodings - the literal
    tail, the SDWA selector, the DPP row control and the MIMG non-sequential
    address forms - are named after the family plus a suffix
    (`SOP2_INST_LITERAL`, `VOP1_VOP_SDWA`, `MIMG_NSA2`), and are folded back
    into the family they belong to.
    """
    name = (encoding_name or "").strip().upper()
    if not name:
        return None
    if name.startswith(ENCODING_PREFIX):
        base = name[len(ENCODING_PREFIX):]
        return ENCODING_FAMILY.get(base, base.lower())
    head = name.split("_", 1)[0]
    return ENCODING_FAMILY.get(head, head.lower())


def encoding_variant(encoding_name):
    """The variant label of an EncodingName: `base` for the plain form."""
    name = (encoding_name or "").strip().upper()
    if not name or name.startswith(ENCODING_PREFIX):
        return "base"
    tail = name.split("_", 1)
    return tail[1] if len(tail) == 2 and tail[1] else "variant"


def _number(element):
    """The value of a spec element, honouring its declared Radix."""
    text = (element.text or "").strip()
    if not text:
        return None
    radix = (element.get("Radix") or element.get("radix") or "").strip()
    try:
        if radix:
            return int(text, int(radix))
        return int(text, 10)
    except ValueError:
        try:
            return int(text, 0)
        except ValueError:
            return None


def _instruction_encodings(instruction):
    """Every InstructionEncoding element under one Instruction."""
    found = []
    for child in instruction:
        local = _local(child.tag)
        if local == "InstructionEncoding":
            found.append(child)
        elif local == "InstructionEncodings":
            found.extend(entry for entry in child
                         if _local(entry.tag) == "InstructionEncoding")
    return found


def parse_spec(files):
    """Read the spec into {family: {opcode: name}} and its own counts.

    Returns (families, variants, instruction_count, arch_name, other_elements):
    the per-family opcode maps the comparison uses, how many encoding slots
    each variant form contributes per family, how many Instruction elements the
    copy holds, the architecture the copy declares, and the element names seen
    so an unrecognised copy says what it found instead of comparing nothing.
    """
    families = {}
    variants = {}
    other_elements = set()
    instruction_count = 0
    arch_name = None
    for path in files:
        try:
            root = ElementTree.parse(path).getroot()
        except ElementTree.ParseError as error:
            print("cannot parse {}: {}".format(path, error), file=sys.stderr)
            continue
        stem = os.path.splitext(os.path.basename(path))[0].lower()
        for element in root.iter():
            local = _local(element.tag)
            if not local:
                continue
            if local == "ArchitectureName" and arch_name is None:
                arch_name = (element.text or "").strip() or None
                continue
            if local.lower() != "instruction":
                other_elements.add(local)
                continue
            instruction_count += 1
            name = _text(element, NAME_KEYS)
            if name is None:
                continue
            name = name.strip().lower()
            encodings = _instruction_encodings(element)
            if not encodings:
                # An older copy carries the family and the opcode on the
                # instruction itself instead of on an encoding child.
                encodings = [element]
            for encoding in encodings:
                encoding_name = _text(encoding, FAMILY_KEYS)
                family = encoding_family(encoding_name) or stem
                opcode_element = None
                for key in OPCODE_KEYS:
                    candidate = encoding.find(key)
                    if candidate is not None:
                        opcode_element = candidate
                        break
                opcode = _number(opcode_element) if opcode_element is not None else None
                entry = families.setdefault(family, {})
                entry[len(entry) if opcode is None else opcode] = name
                slot = variants.setdefault(family, {})
                label = encoding_variant(encoding_name)
                slot[label] = slot.get(label, 0) + 1
    return families, variants, instruction_count, arch_name, sorted(other_elements)


def family_maps(family, spec, tables):
    """The opcode -> name maps of one family, on both sides."""
    theirs = {opcode: name.strip().lower() for opcode, name in spec.items()}
    if family["table"] == "-":
        # A family with no table is a single hardcoded form the decoder names
        # after the family itself, at opcode zero.
        ours = {0: family["spec"]} if 0 in theirs else {}
    else:
        ours = {opcode: name.strip().lower()
                for opcode, name in tables[family["table"]]["entries"]}
    return ours, theirs


def resolve_family_maps(family, tables, modeled_by_spec, mirrors):
    """Return (table_ours, mirrored_ours, resolved_ours) for one family."""
    if family["table"] == "-":
        table_ours = {0: family["spec"]}
    else:
        table_ours = {opcode: name.strip().lower()
                      for opcode, name in tables[family["table"]]["entries"]}
    mirrored_ours = {}
    for mirror in mirrors or []:
        if mirror["target"] != family["spec"]:
            continue
        source_family = modeled_by_spec.get(mirror["source"])
        if not source_family or source_family["table"] == "-":
            continue
        src_table = tables.get(source_family["table"])
        if not src_table:
            continue
        for src_op, src_name in src_table["entries"]:
            if 0 <= src_op < mirror["span"]:
                slot = mirror["base"] + src_op
                if slot not in table_ours:
                    mirrored_ours[slot] = src_name.strip().lower()
    resolved_ours = dict(mirrored_ours)
    resolved_ours.update(table_ours)
    return table_ours, mirrored_ours, resolved_ours


def compare(modeled, absent, foreign, unlisted, aliases, tables, families,
            mirrors=None):
    """Build the family table and the findings.  Returns (lines, issues, resolution).

    Each family's name resolution combines its own table rows with any slots
    that resolve through another family's table via `mirror` directives in the
    manifest (for example, VOP3's VOPC/VOP2/VOP1/VINTRP blocks).  A slot is
    only reported as `unnamed` (and `unmodeled` / `format-gap` / acknowledged)
    when neither the family's own table nor a mirror resolves it.
    """
    lines = ["| family | spec | table | mirrored | resolved | unnamed | unexpected | renamed |",
             "| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"]
    issues = []
    resolution = {}
    modeled_by_spec = {family["spec"]: family for family in modeled}
    absent_names = {record["name"].strip().lower(): record["reason"]
                    for record in absent}
    foreign_names = {record["name"].strip().lower() for record in foreign}
    unlisted_names = {record["name"].strip().lower(): record["reason"]
                      for record in unlisted}
    alias_pairs = {(record["decoder"], record["spec"]): record["reason"]
                   for record in aliases}
    spec_to_decoder = {record["spec"]: record["decoder"] for record in aliases}
    decoded_names = set()
    for table in tables.values():
        decoded_names |= {name.strip().lower() for _, name in table["entries"]}
    decoded_names |= {family["spec"].strip().lower()
                      for family in modeled if family["table"] == "-"}

    def names_it(name):
        """Whether the decoder names this instruction, under any spelling."""
        return name in decoded_names or spec_to_decoder.get(name) in decoded_names

    for family in sorted(modeled, key=lambda item: item["spec"]):
        spec = families.get(family["spec"])
        if spec is None:
            lines.append("| {} | (no file) | {} | - | - | - | - | - |".format(
                family["spec"], family["count"]))
            issues.append(Issue(
                "unlisted-family", family["spec"],
                "the manifest models this family and the spec copy has no file for it"))
            continue
        theirs = {opcode: name.strip().lower() for opcode, name in spec.items()}
        table_ours, mirrored_ours, resolved_ours = resolve_family_maps(
            family, tables, modeled_by_spec, mirrors)
        if family["table"] == "-":
            table_ours = {0: family["spec"]} if 0 in theirs else {}
            resolved_ours = dict(table_ours)
        mirrored_hits = sum(1 for opcode in theirs if opcode in mirrored_ours)
        resolved_hits = sum(1 for opcode in theirs if opcode in resolved_ours)
        missing = sorted(set(theirs) - set(resolved_ours))
        unexpected = sorted(set(table_ours) - set(theirs))
        renamed = sorted(opcode for opcode in set(resolved_ours) & set(theirs)
                         if resolved_ours[opcode] != theirs[opcode])
        lines.append("| {} | {} | {} | {} | {} | {} | {} | {} |".format(
            family["spec"], len(theirs), len(table_ours), mirrored_hits,
            resolved_hits, len(missing), len(unexpected), len(renamed)))
        resolution[family["spec"]] = {
            "spec": len(theirs),
            "table": len(table_ours),
            "mirrored": mirrored_hits,
            "resolved": resolved_hits,
            "unnamed": len(missing),
            "unexpected": len(unexpected),
            "renamed": len(renamed),
        }
        for opcode in missing:
            name = theirs[opcode]
            if name in absent_names:
                issues.append(Issue(
                    "acknowledged-gap", family["spec"],
                    "0x{:03x} {} - recorded as not modeled yet: {}".format(
                        opcode, name, absent_names[name])))
            elif name in foreign_names:
                issues.append(Issue(
                    "foreign-form", family["spec"],
                    "0x{:03x} {} - recorded as foreign to this ISA".format(
                        opcode, name)))
            elif names_it(name):
                issues.append(Issue(
                    "format-gap", family["spec"],
                    "0x{:03x} {} - the decoder names this instruction in another "
                    "family's table and has no mirror or entry for this encoding "
                    "of it".format(opcode, name)))
            else:
                issues.append(Issue(
                    "unmodeled", family["spec"],
                    "0x{:03x} {} is in the spec and not in the decoder".format(
                        opcode, name)))
        for opcode in unexpected:
            name = table_ours[opcode]
            if name in unlisted_names:
                issues.append(Issue(
                    "acknowledged-unlisted", family["spec"],
                    "0x{:03x} {} - the decoder names it and this spec copy does "
                    "not list it: {}".format(opcode, name, unlisted_names[name])))
            else:
                issues.append(Issue(
                    "unexpected", family["spec"],
                    "0x{:03x} {} is in the decoder and the spec copy does not list "
                    "it".format(opcode, name)))
        for opcode in renamed:
            pair = (resolved_ours[opcode], theirs[opcode])
            if pair in alias_pairs:
                issues.append(Issue(
                    "alias", family["spec"],
                    "0x{:03x} is recorded as {} in the decoder and {} in the spec: "
                    "{}".format(opcode, pair[0], pair[1], alias_pairs[pair])))
            else:
                issues.append(Issue(
                    "renamed", family["spec"],
                    "0x{:03x} is {} in the spec and {} in the decoder".format(
                        opcode, theirs[opcode], resolved_ours[opcode])))

    known = {family["spec"] for family in modeled}
    for spec_family in sorted(families):
        if spec_family not in known:
            issues.append(Issue(
                "unmodeled-family", spec_family,
                "the spec lists this family and the decoder has no table for it "
                "({} instructions)".format(len(families[spec_family]))))
    return lines, issues, resolution


def variant_lines(variants):
    """How the spec spells the modifier and tail forms, family by family."""
    rows = ["", "| family | encoding forms the spec lists |", "| :--- | :--- |"]
    for family in sorted(variants):
        labels = variants[family]
        parts = ["{} {}".format(label, count) for label, count in sorted(labels.items())]
        rows.append("| {} | {} |".format(family, ", ".join(parts)))
    return rows


# The findings that are reported individually because each one is a decision,
# and the ones rolled up per family because there are hundreds of them.
VERBOSE_KINDS = ("unmodeled", "unmodeled-family", "unexpected", "renamed",
                 "unlisted-family", "manifest", "acknowledged-gap",
                 "foreign-form", "alias")


def roll_up(issues):
    """The findings that are many but alike, counted per kind and family."""
    counts = {}
    for issue in issues:
        if issue.kind in VERBOSE_KINDS:
            continue
        key = (issue.kind, issue.family)
        counts[key] = counts.get(key, 0) + 1
    return ["{} [{}]: {} finding(s)".format(kind, family, count)
            for (kind, family), count in sorted(counts.items())]


def build_markdown(lines, variants, issues, spec_desc, family_count,
                   instruction_count):
    """The comparison as a markdown block a report can quote."""
    out = ["<!-- generated by tools/isa_coverage_check.py -->", ""]
    out.append("Spec copy read: {}, {} families, {} Instruction elements.".format(
        spec_desc, family_count, instruction_count))
    out.append("")
    out.extend(lines)
    out.extend(variant_lines(variants))
    out.append("")
    if issues:
        out.append("Findings:")
        out.append("")
        for issue in issues:
            if issue.kind in VERBOSE_KINDS:
                out.append("- " + str(issue))
        for line in roll_up(issues):
            out.append("- " + line)
    else:
        out.append("No finding: every family the manifest models matches the spec "
                   "copy on opcodes and spelling, and every family the spec lists "
                   "has a manifest line.")
    return out


def write_json(path, modeled, families, variants, issues, mirrors=None,
               resolution=None):
    payload = {
        "families": [{"spec": family["spec"], "table": family["table"],
                      "count": family["count"], "encoding": family["encoding"]}
                     for family in modeled],
        "mirrors": mirrors or [],
        "name_resolution": resolution or {},
        "spec_families": {name: len(entries)
                          for name, entries in (families or {}).items()},
        "spec_variants": variants or {},
        "findings": [{"kind": issue.kind, "family": issue.family,
                      "detail": issue.detail} for issue in issues],
    }
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(payload, handle, indent=2, sort_keys=True)
        handle.write("\n")


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Compare the RDNA2 decoder's opcode tables with AMD's "
                    "machine-readable ISA specification (XML).")
    parser.add_argument("--spec", action="append", default=[], metavar="PATH",
                        help="the spec XML file, or a directory of them; repeatable")
    parser.add_argument("--arch", default=DEFAULT_ARCH, metavar="ARCH",
                        help="the architecture whose file is read from --spec "
                             "(default: {}; the file must be named {})".format(
                                 DEFAULT_ARCH, spec_file_name(DEFAULT_ARCH)))
    parser.add_argument("--manifest", default=DEFAULT_MANIFEST)
    parser.add_argument("--header", default=DEFAULT_HEADER)
    parser.add_argument("--require-spec", action="store_true",
                        help="fail when no spec copy is supplied")
    parser.add_argument("--json", metavar="PATH",
                        help="write the findings as JSON")
    parser.add_argument("--write-report", metavar="PATH",
                        help="write the comparison as a markdown block")
    args = parser.parse_args(argv)

    for path, what in ((args.manifest, "manifest"), (args.header, "opcode header")):
        if not os.path.isfile(path):
            print("{} not found: {}".format(what, path), file=sys.stderr)
            return 1

    modeled, absent, foreign, unlisted, aliases, mirrors = parse_manifest(args.manifest)
    tables = parse_tables(args.header)
    findings = check_manifest(modeled, tables, mirrors)
    covered = sum(family["count"] for family in modeled)
    modeled_by_spec = {family["spec"]: family for family in modeled}
    mirrored_total = sum(
        len(resolve_family_maps(family, tables, modeled_by_spec, mirrors)[1])
        for family in modeled if family["table"] == "-" or family["table"] in tables
    )
    print("decoder inventory: {} families, {} named instructions ({} table rows, {} mirrored slots)".format(
        len(modeled), covered + mirrored_total, covered, mirrored_total))

    spec_files = select_spec_files(args.spec, args.arch)
    if not spec_files:
        print("SPEC-ABSENT: no ISA specification XML was supplied for this run")
        print("  paths given: {}".format(", ".join(args.spec) if args.spec else "(none)"))
        print("  looking for {}".format(spec_file_name(args.arch)))
        if args.spec:
            # A path was supplied and the file for this architecture was not in
            # it.  Reporting a clean inventory here would read as if the
            # comparison had run against the wrong generation and passed.
            print("FAILED: a spec path was supplied and it holds no {} file".format(
                spec_file_name(args.arch)), file=sys.stderr)
            for issue in findings:
                print("  " + str(issue))
            if args.json:
                write_json(args.json, modeled, None, None, findings, mirrors)
            return 2
        print("  the manifest/header check below is the whole verdict this run")
        for issue in findings:
            print("  " + str(issue))
        if args.json:
            write_json(args.json, modeled, None, None, findings, mirrors)
        if args.require_spec:
            print("FAILED: a spec copy was required and none was found")
            return 2
        drift = [issue for issue in findings if issue.kind in DRIFT_KINDS]
        print("OK: inventory consistent with the manifest" if not drift
              else "FAILED: {} findings".format(len(drift)))
        return 0 if not drift else 3

    families, variants, instruction_count, arch_name, other_elements = parse_spec(spec_files)
    if not families:
        print("FAILED: {} spec files parsed and no instruction found; the element "
              "names tried were {}".format(len(spec_files), ", ".join(NAME_KEYS)),
              file=sys.stderr)
        print("  element names present: {}".format(
            ", ".join(other_elements[:20]) or "(none)"), file=sys.stderr)
        return 1

    expected_arch = ARCH_NAME.get(args.arch.strip().lower())
    if expected_arch and arch_name and expected_arch not in arch_name.lower():
        print("FAILED: {} declares {} and --arch says {}".format(
            os.path.basename(spec_files[0]), arch_name, args.arch), file=sys.stderr)
        return 1

    spec_total = sum(len(entry) for entry in families.values())
    print("spec copy: {} ({})".format(os.path.basename(spec_files[0]),
                                      arch_name or "no architecture declared"))
    print("spec inventory: {} Instruction elements, {} family/opcode slots across "
          "{} families".format(instruction_count, spec_total, len(families)))

    lines, compare_findings, resolution = compare(
        modeled, absent, foreign, unlisted, aliases, tables, families, mirrors)
    findings.extend(compare_findings)
    print("")
    for line in lines:
        print(line)
    print("")
    for line in variant_lines(variants)[1:]:
        print(line)
    print("")
    for issue in findings:
        if issue.kind in VERBOSE_KINDS:
            print("  " + str(issue))
    for line in roll_up(findings):
        print("  " + line)

    if args.write_report:
        markdown = build_markdown(lines, variants, findings,
                                  os.path.basename(spec_files[0]),
                                  len(families), instruction_count)
        with open(args.write_report, "w", encoding="utf-8") as handle:
            handle.write("\n".join(markdown) + "\n")
        print("\nreport written to {}".format(args.write_report))
    if args.json:
        write_json(args.json, modeled, families, variants, findings, mirrors,
                   resolution)

    drift = [issue for issue in findings if issue.kind in DRIFT_KINDS]
    print("")
    if drift:
        print("FAILED: {} findings, {} of them drift".format(
            len(findings), len(drift)))
        return 3
    print("OK: {} findings, none of them drift".format(len(findings)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
