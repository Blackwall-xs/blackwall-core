#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/compatibility_matrix.py - merge playability records into a compatibility matrix.

Reads one folder of paired playability records and writes the
`blackwall.compatibility-matrix/1` document and its Markdown rendering. The
tool is offline, reads no title, package or host API, and uses the standard
library only. It is not the subsystem isolation matrix (`blackwall.matrix/1`);
that tag is never produced or accepted here.

An input folder holds pairs of JSON files sharing one stem:

  <stem>.evidence.json   a `blackwall.playability.evidence/1` record
  <stem>.verdict.json    the `blackwall.playability.verdict/1` verdict for it

The `.evidence` and `.verdict` suffixes are optional, so `<stem>.json` beside
`<stem>.verdict.json` also pairs. The evidence record carries the key members
`title_id`, `tier`, `host_class`, `adapter` and `date`, the optional band in
`memory.band` (`unknown` when absent) and the runner version in
`boot_report.runner_version` or top-level `runner_version` (`unknown` when
absent). The verdict supplies one row per criterion plus `status`/`passed`.

The matrix is keyed by title_id, then host class, adapter identifier, tier and
memory band. Its criteria columns start with the eight Stage 4 playability
criteria in verdict order and gain a sorted column for any additional criterion
a verdict carries. A criterion column is `pass` or `fail` from that verdict
row; the overall verdict is `pass` only when every criterion the verdict
carries passed and the verdict's own status agrees, otherwise the record is
refused. Two records for one cell resolve to the newest `date` (a greater
evidence stem breaks a same-date tie), and the losing row is kept in
`conflicts`.

Usage:

    python tools/compatibility_matrix.py <folder> [--json PATH] [--markdown PATH]

Exit status:
  0 - the matrix was built (Markdown on stdout unless --markdown is given)
  1 - an input or schema refusal; the reason is printed on stderr
  2 - usage error
"""

from __future__ import annotations

import argparse
import dataclasses
import datetime
import json
import os
import re
import sys

sys.dont_write_bytecode = True

SCHEMA = "blackwall.compatibility-matrix/1"
EVIDENCE_SCHEMA = "blackwall.playability.evidence/1"
VERDICT_SCHEMA = "blackwall.playability.verdict/1"
# The subsystem isolation matrix tag of `blackwall matrix`. Never reused.
ISOLATION_MATRIX_SCHEMA = "blackwall.matrix/1"

# The current Stage 4 playability criteria, in verdict order
# (`PlayabilityCriterionName`, include/blackwall/bench/playability.h). Extra
# criteria a verdict carries become additional columns after these eight.
REQUIRED_CRITERIA = (
    "boot",
    "first_frame",
    "sustained_frame_rate",
    "no_fatal_fault",
    "input_present",
    "audio_present",
    "memory_headroom",
    "evidence_completeness",
)

TIERS = ("30fps", "60fps")
VERDICT_VALUES = ("pass", "fail")
UNKNOWN_VALUE = "unknown"

DATE_PATTERN = re.compile(r"^\d{4}-\d{2}-\d{2}$")
DRIVE_PREFIX = re.compile(r"^[A-Za-z]:")


class MatrixError(ValueError):
    """A record, schema tag or matrix document the generator refuses."""


@dataclasses.dataclass(frozen=True)
class Record:
    """One validated evidence and verdict pair."""

    stem: str
    title_id: str
    host_class: str
    adapter: str
    tier: str
    memory_band: str
    date: str
    runner_version: str
    criteria: tuple  # ordered (criterion name, "pass" | "fail") pairs
    verdict: str  # "pass" | "fail"
    evidence_file: str
    verdict_file: str

    def key(self):
        return (
            self.title_id,
            self.host_class,
            self.adapter,
            self.tier,
            self.memory_band,
        )

    def row(self, column_order):
        criteria = {name: value for name, value in self.criteria}
        return {
            "verdict": self.verdict,
            "criteria": {
                name: criteria[name] for name in column_order if name in criteria
            },
            "evidence": self.stem,
            "runner_version": self.runner_version,
            "date": self.date,
        }


def _basename(path):
    return os.path.basename(path.replace("\\", "/").rstrip("/"))


def _identifier(value, field, where):
    if not isinstance(value, str) or not value.strip():
        raise MatrixError("%s: '%s' must be a non-empty string" % (where, field))
    for marker in ("/", "\\", "|"):
        if marker in value:
            raise MatrixError(
                "%s: '%s' must not carry a path or a table separator" % (where, field)
            )
    if DRIVE_PREFIX.match(value):
        raise MatrixError("%s: '%s' must not carry a drive path" % (where, field))
    return value


def _date(value, where):
    if not isinstance(value, str) or not DATE_PATTERN.match(value):
        raise MatrixError("%s: 'date' must be a YYYY-MM-DD string" % where)
    try:
        datetime.date.fromisoformat(value)
    except ValueError:
        raise MatrixError("%s: 'date' is not a calendar date: %s" % (where, value))
    return value


def _load_json(path):
    name = _basename(path)
    try:
        with open(path, "r", encoding="utf-8") as handle:
            return json.load(handle)
    except OSError as error:
        raise MatrixError("cannot read '%s': %s" % (name, error.strerror or error))
    except json.JSONDecodeError as error:
        raise MatrixError(
            "malformed JSON in '%s': line %d column %d"
            % (name, error.lineno, error.colno)
        )
    except UnicodeDecodeError:
        raise MatrixError("'%s' is not UTF-8 text" % name)


def _check_schema(doc, expected, where):
    if not isinstance(doc, dict):
        raise MatrixError("%s: document must be a JSON object" % where)
    tag = doc.get("schema")
    if tag == ISOLATION_MATRIX_SCHEMA:
        raise MatrixError(
            "%s: schema tag '%s' is the subsystem isolation matrix, expected '%s'"
            % (where, ISOLATION_MATRIX_SCHEMA, expected)
        )
    if tag != expected:
        raise MatrixError(
            "%s: schema tag '%s' is not '%s'" % (where, tag, expected)
        )


def _criteria_rows(verdict_doc, where):
    rows = verdict_doc.get("criteria")
    if not isinstance(rows, list) or not rows:
        raise MatrixError("%s: 'criteria' must be a non-empty list" % where)
    criteria = []
    seen = set()
    for index, item in enumerate(rows):
        if not isinstance(item, dict):
            raise MatrixError("%s: criteria[%d] must be an object" % (where, index))
        name = _identifier(item.get("name"), "criteria[%d].name" % index, where)
        if name in seen:
            raise MatrixError("%s: criterion '%s' appears twice" % (where, name))
        seen.add(name)
        passed = item.get("passed")
        if not isinstance(passed, bool):
            raise MatrixError(
                "%s: criterion '%s' 'passed' must be a boolean" % (where, name)
            )
        criteria.append((name, "pass" if passed else "fail"))
    for required in REQUIRED_CRITERIA:
        if required not in seen:
            raise MatrixError(
                "%s: verdict is missing the required criterion '%s'"
                % (where, required)
            )
    return tuple(criteria)


def _overall_from_criteria(criteria):
    return "pass" if all(value == "pass" for _, value in criteria) else "fail"


def _runner_version(evidence_doc, where):
    boot_report = evidence_doc.get("boot_report")
    if isinstance(boot_report, dict):
        version = boot_report.get("runner_version")
        if isinstance(version, str) and version.strip():
            return _identifier(
                version, "boot_report.runner_version", where
            )
    version = evidence_doc.get("runner_version")
    if isinstance(version, str) and version.strip():
        return _identifier(version, "runner_version", where)
    return UNKNOWN_VALUE


def _memory_band(evidence_doc, where):
    memory = evidence_doc.get("memory")
    if memory is None:
        return UNKNOWN_VALUE
    if not isinstance(memory, dict):
        raise MatrixError("%s: 'memory' must be an object" % where)
    band = memory.get("band")
    if band is None:
        return UNKNOWN_VALUE
    return _identifier(band, "memory.band", where)


def load_record(evidence_path, verdict_path, stem):
    """Validates one evidence and verdict pair and returns a Record."""
    where = "record '%s'" % stem
    evidence = _load_json(evidence_path)
    _check_schema(evidence, EVIDENCE_SCHEMA, where + " evidence")

    title_id = _identifier(evidence.get("title_id"), "title_id", where + " evidence")
    tier = _identifier(evidence.get("tier"), "tier", where + " evidence")
    if tier not in TIERS:
        raise MatrixError(
            "%s evidence: unknown tier '%s', expected one of %s"
            % (where, tier, ", ".join(TIERS))
        )
    host_class = _identifier(evidence.get("host_class"), "host_class", where + " evidence")
    adapter = _identifier(evidence.get("adapter"), "adapter", where + " evidence")
    date = _date(evidence.get("date"), where + " evidence")
    memory_band = _memory_band(evidence, where + " evidence")
    runner_version = _runner_version(evidence, where + " evidence")

    verdict_doc = _load_json(verdict_path)
    _check_schema(verdict_doc, VERDICT_SCHEMA, where + " verdict")
    status = verdict_doc.get("status")
    if status not in VERDICT_VALUES:
        detail = verdict_doc.get("error")
        suffix = " (%s)" % detail if isinstance(detail, str) and detail else ""
        raise MatrixError(
            "%s verdict: status '%s' is not pass or fail%s" % (where, status, suffix)
        )
    passed = verdict_doc.get("passed")
    if not isinstance(passed, bool):
        raise MatrixError("%s verdict: 'passed' must be a boolean" % where)
    if passed != (status == "pass"):
        raise MatrixError(
            "%s verdict: 'passed' (%s) disagrees with status '%s'"
            % (where, passed, status)
        )
    if verdict_doc.get("title_id") != title_id:
        raise MatrixError(
            "%s verdict: title_id '%s' disagrees with evidence '%s'"
            % (where, verdict_doc.get("title_id"), title_id)
        )
    if verdict_doc.get("tier") != tier:
        raise MatrixError(
            "%s verdict: tier '%s' disagrees with evidence '%s'"
            % (where, verdict_doc.get("tier"), tier)
        )
    criteria = _criteria_rows(verdict_doc, where + " verdict")
    overall = _overall_from_criteria(criteria)
    if overall != status:
        raise MatrixError(
            "%s verdict: status '%s' disagrees with its criteria (%s)"
            % (where, status, overall)
        )

    return Record(
        stem=stem,
        title_id=title_id,
        host_class=host_class,
        adapter=adapter,
        tier=tier,
        memory_band=memory_band,
        date=date,
        runner_version=runner_version,
        criteria=criteria,
        verdict=overall,
        evidence_file=_basename(evidence_path),
        verdict_file=_basename(verdict_path),
    )


def _stem_of(name, suffix):
    stem = name[: -len(".json")]
    if stem.endswith(suffix):
        stem = stem[: -len(suffix)]
    if not stem:
        raise MatrixError("'%s' has an empty record stem" % name)
    return stem


def load_folder(folder):
    """Loads every paired evidence and verdict record in `folder`."""
    if not os.path.isdir(folder):
        raise MatrixError("'%s' is not a folder" % _basename(folder))
    evidence_files = {}
    verdict_files = {}
    names = sorted(
        name for name in os.listdir(folder) if name.lower().endswith(".json")
    )
    for name in names:
        path = os.path.join(folder, name)
        if not os.path.isfile(path):
            continue
        doc = _load_json(path)
        if not isinstance(doc, dict):
            raise MatrixError("'%s': document must be a JSON object" % name)
        tag = doc.get("schema")
        if tag == EVIDENCE_SCHEMA:
            stem = _stem_of(name, ".evidence")
            if stem in evidence_files:
                raise MatrixError(
                    "two evidence records share the stem '%s': '%s' and '%s'"
                    % (stem, _basename(evidence_files[stem]), name)
                )
            evidence_files[stem] = path
        elif tag == VERDICT_SCHEMA:
            stem = _stem_of(name, ".verdict")
            if stem in verdict_files:
                raise MatrixError(
                    "two verdict records share the stem '%s': '%s' and '%s'"
                    % (stem, _basename(verdict_files[stem]), name)
                )
            verdict_files[stem] = path
        elif tag == ISOLATION_MATRIX_SCHEMA:
            raise MatrixError(
                "'%s': schema tag '%s' is the subsystem isolation matrix, not a "
                "compatibility matrix input" % (name, ISOLATION_MATRIX_SCHEMA)
            )
        else:
            raise MatrixError(
                "'%s': schema tag '%s' is not '%s' or '%s'"
                % (name, tag, EVIDENCE_SCHEMA, VERDICT_SCHEMA)
            )

    stems = sorted(set(evidence_files) | set(verdict_files))
    records = []
    for stem in stems:
        if stem not in verdict_files:
            raise MatrixError(
                "missing required verdict for evidence '%s' ('%s')"
                % (stem, _basename(evidence_files[stem]))
            )
        if stem not in evidence_files:
            raise MatrixError(
                "verdict '%s' ('%s') has no evidence record beside it"
                % (stem, _basename(verdict_files[stem]))
            )
        records.append(
            load_record(evidence_files[stem], verdict_files[stem], stem)
        )
    return records


def merge_records(records):
    """Merges validated records into a `blackwall.compatibility-matrix/1` document."""
    column_order = list(REQUIRED_CRITERIA)
    extras = sorted(
        {
            name
            for record in records
            for name, _ in record.criteria
            if name not in REQUIRED_CRITERIA
        }
    )
    column_order.extend(extras)

    grouped = {}
    for record in records:
        grouped.setdefault(record.key(), []).append(record)

    winners = {}
    conflicts = []
    for key in sorted(grouped):
        rows = grouped[key]
        winner = max(rows, key=lambda row: (row.date, row.stem))
        winners[key] = winner
        for loser in sorted(rows, key=lambda row: row.stem):
            if loser is winner:
                continue
            if loser.date < winner.date:
                reason = "superseded by newer date"
            else:
                reason = "same date, greater evidence stem kept"
            conflicts.append(
                {
                    "key": {
                        "title_id": key[0],
                        "host_class": key[1],
                        "adapter": key[2],
                        "tier": key[3],
                        "memory_band": key[4],
                    },
                    "kept": winner.stem,
                    "replaced": loser.stem,
                    "reason": reason,
                    "row": loser.row(column_order),
                }
            )
    conflicts.sort(
        key=lambda item: (
            item["key"]["title_id"],
            item["key"]["host_class"],
            item["key"]["adapter"],
            item["key"]["tier"],
            item["key"]["memory_band"],
            item["replaced"],
        )
    )

    matrix = {}
    for key in sorted(winners):
        title_id, host_class, adapter, tier, band = key
        branch = matrix.setdefault(title_id, {})
        branch = branch.setdefault(host_class, {})
        branch = branch.setdefault(adapter, {})
        branch = branch.setdefault(tier, {})
        branch[band] = winners[key].row(column_order)

    return {
        "schema": SCHEMA,
        "criteria": column_order,
        "matrix": matrix,
        "conflicts": conflicts,
    }


def build_matrix(folder):
    """Loads a folder and returns the merged compatibility matrix document."""
    return merge_records(load_folder(folder))


def _iter_cells(matrix):
    if not isinstance(matrix, dict):
        raise MatrixError("'matrix' must be an object")
    for title_id in sorted(matrix):
        by_host = matrix[title_id]
        if not isinstance(by_host, dict):
            raise MatrixError("matrix['%s'] must be an object" % title_id)
        for host_class in sorted(by_host):
            by_adapter = by_host[host_class]
            if not isinstance(by_adapter, dict):
                raise MatrixError(
                    "matrix['%s']['%s'] must be an object" % (title_id, host_class)
                )
            for adapter in sorted(by_adapter):
                by_tier = by_adapter[adapter]
                if not isinstance(by_tier, dict):
                    raise MatrixError(
                        "matrix['%s']['%s']['%s'] must be an object"
                        % (title_id, host_class, adapter)
                    )
                for tier in sorted(by_tier):
                    by_band = by_tier[tier]
                    if not isinstance(by_band, dict):
                        raise MatrixError(
                            "matrix['%s']['%s']['%s']['%s'] must be an object"
                            % (title_id, host_class, adapter, tier)
                        )
                    for band in sorted(by_band):
                        yield (
                            (title_id, host_class, adapter, tier, band),
                            by_band[band],
                        )


def _check_row(row, column_order, where):
    if not isinstance(row, dict):
        raise MatrixError("%s: cell must be an object" % where)
    if row.get("verdict") not in VERDICT_VALUES:
        raise MatrixError("%s: 'verdict' must be pass or fail" % where)
    _identifier(row.get("evidence"), "evidence", where)
    if not isinstance(row.get("runner_version"), str) or not row["runner_version"]:
        raise MatrixError("%s: 'runner_version' must be a non-empty string" % where)
    _date(row.get("date"), where)
    criteria = row.get("criteria")
    if not isinstance(criteria, dict):
        raise MatrixError("%s: 'criteria' must be an object" % where)
    values = []
    for name in REQUIRED_CRITERIA:
        value = criteria.get(name)
        if value not in VERDICT_VALUES:
            raise MatrixError(
                "%s: required criterion '%s' is missing or not pass/fail"
                % (where, name)
            )
        values.append(value)
    for name, value in criteria.items():
        if name not in column_order:
            raise MatrixError("%s: criterion '%s' is not a matrix column" % (where, name))
        if value not in VERDICT_VALUES:
            raise MatrixError(
                "%s: criterion '%s' must be pass or fail" % (where, name)
            )
        values.append(value)
    overall = "pass" if all(value == "pass" for value in values) else "fail"
    if overall != row["verdict"]:
        raise MatrixError(
            "%s: verdict '%s' disagrees with its criteria (%s)"
            % (where, row["verdict"], overall)
        )


def validate_matrix(doc):
    """Validates a `blackwall.compatibility-matrix/1` document, raising MatrixError."""
    if not isinstance(doc, dict):
        raise MatrixError("matrix document must be a JSON object")
    tag = doc.get("schema")
    if tag == ISOLATION_MATRIX_SCHEMA:
        raise MatrixError(
            "schema tag '%s' is the subsystem isolation matrix, expected '%s'"
            % (ISOLATION_MATRIX_SCHEMA, SCHEMA)
        )
    if tag != SCHEMA:
        raise MatrixError("schema tag '%s' is not '%s'" % (tag, SCHEMA))
    columns = doc.get("criteria")
    if not isinstance(columns, list) or any(
        not isinstance(name, str) for name in columns
    ):
        raise MatrixError("'criteria' must be a list of strings")
    if tuple(columns[: len(REQUIRED_CRITERIA)]) != REQUIRED_CRITERIA:
        raise MatrixError(
            "'criteria' must start with the required criteria in order: %s"
            % ", ".join(REQUIRED_CRITERIA)
        )
    if len(columns) != len(set(columns)):
        raise MatrixError("'criteria' must not repeat a column")
    if list(columns[len(REQUIRED_CRITERIA):]) != sorted(
        columns[len(REQUIRED_CRITERIA):]
    ):
        raise MatrixError("extra criteria columns must be sorted")
    for key, row in _iter_cells(doc.get("matrix")):
        _check_row(row, columns, "cell '%s'" % "/".join(key))
    conflicts = doc.get("conflicts")
    if not isinstance(conflicts, list):
        raise MatrixError("'conflicts' must be a list")
    for index, item in enumerate(conflicts):
        where = "conflicts[%d]" % index
        if not isinstance(item, dict):
            raise MatrixError("%s: entry must be an object" % where)
        key = item.get("key")
        if not isinstance(key, dict):
            raise MatrixError("%s: 'key' must be an object" % where)
        for name in ("title_id", "host_class", "adapter", "tier", "memory_band"):
            _identifier(key.get(name), "key." + name, where)
        _identifier(item.get("kept"), "kept", where)
        _identifier(item.get("replaced"), "replaced", where)
        if not isinstance(item.get("reason"), str) or not item["reason"]:
            raise MatrixError("%s: 'reason' must be a non-empty string" % where)
        _check_row(item.get("row"), columns, where + " row")
    return None


def _markdown_row(cells):
    return "| " + " | ".join(cells) + " |"


def render_markdown(doc):
    """Renders a validated matrix document as deterministic Markdown."""
    validate_matrix(doc)
    columns = doc["criteria"]
    rows = sorted(_iter_cells(doc["matrix"]), key=lambda pair: pair[0])
    header = [
        "title_id",
        "host_class",
        "adapter",
        "tier",
        "memory_band",
    ] + columns + ["verdict", "evidence", "runner_version", "date"]
    lines = [
        "# Compatibility Matrix",
        "",
        "Schema: `%s`. Rows: %d. Conflicts: %d."
        % (doc["schema"], len(rows), len(doc["conflicts"])),
        "",
        _markdown_row(header),
        _markdown_row([":---"] * len(header)),
    ]
    for key, row in rows:
        values = list(key)
        for name in columns:
            values.append(row["criteria"].get(name, "n/a"))
        values.extend(
            [row["verdict"], row["evidence"], row["runner_version"], row["date"]]
        )
        lines.append(_markdown_row(values))
    lines.extend(["", "## Conflicts", ""])
    if doc["conflicts"]:
        conflict_header = [
            "title_id",
            "host_class",
            "adapter",
            "tier",
            "memory_band",
            "kept",
            "replaced",
            "reason",
            "verdict",
            "date",
        ]
        lines.append(_markdown_row(conflict_header))
        lines.append(_markdown_row([":---"] * len(conflict_header)))
        for item in doc["conflicts"]:
            key = item["key"]
            lines.append(
                _markdown_row(
                    [
                        key["title_id"],
                        key["host_class"],
                        key["adapter"],
                        key["tier"],
                        key["memory_band"],
                        item["kept"],
                        item["replaced"],
                        item["reason"],
                        item["row"]["verdict"],
                        item["row"]["date"],
                    ]
                )
            )
    else:
        lines.append("No conflicts.")
    return "\n".join(lines) + "\n"


def _write_text(path, text, what):
    try:
        with open(path, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(text)
    except OSError as error:
        raise MatrixError(
            "cannot write %s '%s': %s"
            % (what, _basename(path), error.strerror or error)
        )


def main(argv=None):
    parser = argparse.ArgumentParser(
        prog="compatibility_matrix.py",
        description="Merge a folder of playability evidence and verdict JSON "
        "into the blackwall.compatibility-matrix/1 document and Markdown.",
    )
    parser.add_argument("folder", help="folder of paired evidence and verdict JSON files")
    parser.add_argument(
        "--json",
        dest="json_path",
        metavar="PATH",
        help="write the blackwall.compatibility-matrix/1 document to PATH",
    )
    parser.add_argument(
        "--markdown",
        dest="markdown_path",
        metavar="PATH",
        help="write the Markdown rendering to PATH instead of stdout",
    )
    args = parser.parse_args(argv)

    try:
        doc = build_matrix(args.folder)
        markdown = render_markdown(doc)
        if args.json_path:
            _write_text(
                args.json_path, json.dumps(doc, indent=2) + "\n", "matrix document"
            )
        if args.markdown_path:
            _write_text(args.markdown_path, markdown, "Markdown rendering")
        else:
            sys.stdout.write(markdown)
    except MatrixError as error:
        sys.stderr.write("compatibility_matrix: refused: %s\n" % error)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
