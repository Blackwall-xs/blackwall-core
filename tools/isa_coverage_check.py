#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""isa_coverage_check.py - compare the decoder's tables with AMD's ISA spec.

Issue #344.  The decoder lists the instructions it can name in
`src/gpu/rdna2_opcodes.h`.  AMD publishes a machine-readable RDNA2 ISA
specification - a directory of XML files, one per encoding family - that lists
the instructions the hardware has.  This tool reads both and reports the
difference: families the spec lists and the decoder has no table for, opcodes
the spec lists and the decoder does not, opcodes the decoder has and the spec
does not list, and opcodes the two spell differently.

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
# silently comparing nothing.
NAME_KEYS = ("Opcode_Name", "Op", "Name", "name", "opcode_name")
OPCODE_KEYS = ("Opcode", "opcode", "Encoding")
FAMILY_KEYS = ("Encoding", "Family", "family")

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
    """Read the manifest into its three directive lists."""
    modeled, absent, foreign = [], [], []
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
            elif kind in ("absent", "foreign"):
                if len(parts) < 3:
                    raise SystemExit("{}:{}: {} needs a name and a reason".format(
                        path, line_no, kind))
                record = {"name": parts[1], "reason": " ".join(parts[2:])}
                (absent if kind == "absent" else foreign).append(record)
            else:
                raise SystemExit("{}:{}: unknown directive {!r}".format(
                    path, line_no, kind))
    return modeled, absent, foreign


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


def check_manifest(modeled, tables):
    """Whether every modeled family matches the table it names."""
    issues = []
    claimed = {}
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
    return issues


def find_spec_files(paths):
    """Expand the supplied paths into the specification's XML files."""
    found = []
    for path in paths or []:
        if os.path.isdir(path):
            for name in sorted(os.listdir(path)):
                if name.lower().endswith(".xml"):
                    found.append(os.path.join(path, name))
        elif os.path.isfile(path) and path.lower().endswith(".xml"):
            found.append(path)
        else:
            print("spec path not usable: {}".format(path), file=sys.stderr)
    return found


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


def parse_spec(files):
    """Read the spec into {family: {opcode: name}}, plus the element names seen."""
    families = {}
    other_elements = set()
    for path in files:
        try:
            root = ElementTree.parse(path).getroot()
        except ElementTree.ParseError as error:
            print("cannot parse {}: {}".format(path, error), file=sys.stderr)
            continue
        stem = os.path.splitext(os.path.basename(path))[0].lower()
        for element in root.iter():
            if not isinstance(element.tag, str):
                continue
            local = element.tag.split("}")[-1]
            if local.lower() != "instruction":
                other_elements.add(local)
                continue
            name = _text(element, NAME_KEYS)
            if name is None:
                continue
            family = (_text(element, FAMILY_KEYS) or stem).lower()
            family = os.path.splitext(os.path.basename(family))[0]
            opcode = _text(element, OPCODE_KEYS)
            entry = families.setdefault(family, {})
            try:
                key = int(opcode, 0) if opcode else len(entry)
            except ValueError:
                key = len(entry)
            entry[key] = name.lower()
    return families, sorted(other_elements)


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


def compare(modeled, absent, foreign, tables, families):
    """Build the family table and the findings.  Returns (lines, issues)."""
    lines = ["| family | spec | decoder | missing | unexpected | renamed |",
             "| :--- | ---: | ---: | ---: | ---: | ---: |"]
    issues = []
    absent_names = {record["name"].strip().lower(): record["reason"]
                    for record in absent}
    foreign_names = {record["name"].strip().lower() for record in foreign}

    for family in sorted(modeled, key=lambda item: item["spec"]):
        spec = families.get(family["spec"])
        if spec is None:
            lines.append("| {} | (no file) | {} | - | - | - |".format(
                family["spec"], family["count"]))
            issues.append(Issue(
                "unlisted-family", family["spec"],
                "the manifest models this family and the spec copy has no file for it"))
            continue
        ours, theirs = family_maps(family, spec, tables)
        missing = sorted(set(theirs) - set(ours))
        unexpected = sorted(set(ours) - set(theirs))
        renamed = sorted(opcode for opcode in set(ours) & set(theirs)
                         if ours[opcode] != theirs[opcode])
        lines.append("| {} | {} | {} | {} | {} | {} |".format(
            family["spec"], len(theirs), len(ours),
            len(missing), len(unexpected), len(renamed)))
        for opcode in missing:
            name = theirs[opcode]
            if name in absent_names:
                issues.append(Issue(
                    "acknowledged-gap", family["spec"],
                    "0x{:03x} {} - recorded as absent: {}".format(
                        opcode, name, absent_names[name])))
            elif name in foreign_names:
                issues.append(Issue(
                    "foreign-form", family["spec"],
                    "0x{:03x} {} - recorded as foreign to this ISA".format(
                        opcode, name)))
            else:
                issues.append(Issue(
                    "unmodeled", family["spec"],
                    "0x{:03x} {} is in the spec and not in the decoder".format(
                        opcode, name)))
        for opcode in unexpected:
            issues.append(Issue(
                "unexpected", family["spec"],
                "0x{:03x} {} is in the decoder and the spec copy does not list it".format(
                    opcode, ours[opcode])))
        for opcode in renamed:
            issues.append(Issue(
                "renamed", family["spec"],
                "0x{:03x} is {} in the spec and {} in the decoder".format(
                    opcode, theirs[opcode], ours[opcode])))

    known = {family["spec"] for family in modeled}
    for spec_family in sorted(families):
        if spec_family not in known:
            issues.append(Issue(
                "unmodeled-family", spec_family,
                "the spec lists this family and the decoder has no table for it "
                "({} instructions)".format(len(families[spec_family]))))
    return lines, issues


def build_markdown(lines, issues, file_count, family_count, instruction_count):
    """The comparison as a markdown block a report can quote."""
    out = ["<!-- generated by tools/isa_coverage_check.py -->", ""]
    out.append("Spec copy read: {} XML files, {} families, {} instructions.".format(
        file_count, family_count, instruction_count))
    out.append("")
    out.extend(lines)
    out.append("")
    if issues:
        out.append("Findings:")
        out.append("")
        for issue in issues:
            out.append("- " + str(issue))
    else:
        out.append("No finding: every family the manifest models matches the spec "
                   "copy on opcodes and spelling, and every family the spec lists "
                   "has a manifest line.")
    return out


def write_json(path, modeled, families, issues):
    payload = {
        "families": [{"spec": family["spec"], "table": family["table"],
                      "count": family["count"], "encoding": family["encoding"]}
                     for family in modeled],
        "spec_families": {name: len(entries)
                          for name, entries in (families or {}).items()},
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
                        help="a spec XML file or a directory of them; repeatable")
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

    modeled, absent, foreign = parse_manifest(args.manifest)
    tables = parse_tables(args.header)
    findings = check_manifest(modeled, tables)
    covered = sum(family["count"] for family in modeled)
    print("decoder inventory: {} families, {} named instructions".format(
        len(modeled), covered))

    spec_files = find_spec_files(args.spec)
    if not spec_files:
        print("SPEC-ABSENT: no ISA specification XML was supplied for this run")
        print("  paths given: {}".format(", ".join(args.spec) if args.spec else "(none)"))
        print("  the manifest/header check below is the whole verdict this run")
        for issue in findings:
            print("  " + str(issue))
        if args.json:
            write_json(args.json, modeled, None, findings)
        if args.require_spec:
            print("FAILED: a spec copy was required and none was found")
            return 2
        drift = [issue for issue in findings if issue.kind in DRIFT_KINDS]
        print("OK: inventory consistent with the manifest" if not drift
              else "FAILED: {} findings".format(len(drift)))
        return 0 if not drift else 3

    families, other_elements = parse_spec(spec_files)
    if not families:
        print("FAILED: {} spec files parsed and no instruction found; the element "
              "names tried were {}".format(len(spec_files), ", ".join(NAME_KEYS)),
              file=sys.stderr)
        print("  element names present: {}".format(
            ", ".join(other_elements[:20]) or "(none)"), file=sys.stderr)
        return 1

    spec_total = sum(len(entry) for entry in families.values())
    print("spec inventory: {} families, {} instructions from {} XML files".format(
        len(families), spec_total, len(spec_files)))

    lines, compare_findings = compare(modeled, absent, foreign, tables, families)
    findings.extend(compare_findings)
    print("")
    for line in lines:
        print(line)
    print("")
    for issue in findings:
        print("  " + str(issue))

    if args.write_report:
        markdown = build_markdown(lines, findings, len(spec_files),
                                  len(families), spec_total)
        with open(args.write_report, "w", encoding="utf-8") as handle:
            handle.write("\n".join(markdown) + "\n")
        print("\nreport written to {}".format(args.write_report))
    if args.json:
        write_json(args.json, modeled, families, findings)

    drift = [issue for issue in findings if issue.kind in DRIFT_KINDS]
    print("")
    if drift:
        print("FAILED: {} findings, {} of them drift".format(
            len(findings), len(drift)))
        return 3
    print("OK: {} findings, all of them acknowledged gaps".format(len(findings)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
