# Compatibility Matrix

Added 2026-12-19 (issue #760). `tools/compatibility_matrix.py` merges a folder
of Stage 4 playability evidence and verdict JSON into one
`blackwall.compatibility-matrix/1` document and renders it as Markdown. The
tool is offline, device-free and standard library only. It reads no title, no
package, no host API and no personal path.

This is not the subsystem isolation matrix of `blackwall matrix`
(`blackwall.matrix/1`, [`matrix_report.h`](../include/blackwall/runtime/matrix_report.h)).
The compatibility matrix has its own tag, `blackwall.compatibility-matrix/1`,
and the generator refuses the isolation matrix tag as an input and as a matrix
document.

- Tool: [`../tools/compatibility_matrix.py`](../tools/compatibility_matrix.py)
- Unit tests: [`../tests/test_compatibility_matrix.py`](../tests/test_compatibility_matrix.py)
- Fixture inputs: [`../tests/fixtures/compatibility-matrix/`](../tests/fixtures/compatibility-matrix/)
- Expected Markdown: [`../tests/fixtures/compatibility-matrix-expected.md`](../tests/fixtures/compatibility-matrix-expected.md)
- Evidence and verdict contracts: [`TITLE_BRINGUP.md`](TITLE_BRINGUP.md) section 10,
  [`SCHEMAS.md`](SCHEMAS.md) section 3

## Running it

```
python tools/compatibility_matrix.py <folder> [--json PATH] [--markdown PATH]
```

Without `--markdown` the Markdown rendering goes to stdout. `--json PATH` writes
the `blackwall.compatibility-matrix/1` document. Both outputs are deterministic:
the same folder gives byte-identical files on every run.

| Exit status | Meaning |
| :--- | :--- |
| `0` | The matrix was built. |
| `1` | A record or schema refusal; the reason is printed on stderr. |
| `2` | Usage error. |

## Input folder

One folder holds pairs of JSON files that share one stem:

| File | Schema tag | Supplies |
| :--- | :--- | :--- |
| `<stem>.evidence.json` (or `<stem>.json`) | `blackwall.playability.evidence/1` | `title_id`, `tier`, the additive key members `host_class`, `adapter` and `date`, the optional band in `memory.band`, the runner version in `boot_report.runner_version` or top-level `runner_version`, and the evidence stem `<stem>` |
| `<stem>.verdict.json` (or `<stem>.json`) | `blackwall.playability.verdict/1` | One row per criterion (`name`, `passed`) plus `status` and `passed`; the verdict `blackwall_playability_verify --json` writes |

The `.evidence` and `.verdict` suffixes are optional. Every record in the
folder must be a complete pair: an evidence file without its verdict is refused
(`missing required verdict`), and a verdict without its evidence is refused.
`host_class` and `adapter` are generic identifiers chosen by the evidence
writer (for example a host class such as `windows-warp` and an adapter
identifier such as `warp-basic-render-driver`). `memory.band` uses the five
generic bands of [`BENCHMARKS.md`](BENCHMARKS.md) section 1.5
(`under-4gib`, `4to6gib`, `6to10gib`, `10to16gib`, `16gib-plus`); a record
without a band is keyed as `unknown`. A record without a runner version reports
`unknown`.

## Matrix keys and columns

The matrix nests five levels in this order: `title_id`, then `host_class`, then
`adapter`, then `tier`, then `memory_band`. The `tier` is one of the two
generic Stage 4 budget tiers, `30fps` or `60fps`; any other tier id is refused.

Each cell carries one column per criterion, the overall verdict, the evidence
file stem, the runner version and the date:

| Column | Meaning |
| :--- | :--- |
| `boot` | The verdict row named `boot`. |
| `first_frame` | The verdict row named `first_frame`. |
| `sustained_frame_rate` | The verdict row named `sustained_frame_rate`. |
| `no_fatal_fault` | The verdict row named `no_fatal_fault`. |
| `input_present` | The verdict row named `input_present`. |
| `audio_present` | The verdict row named `audio_present`. |
| `memory_headroom` | The verdict row named `memory_headroom`. |
| `evidence_completeness` | The verdict row named `evidence_completeness`. |
| extra criteria | Any criterion beyond the eight that a verdict carries becomes an extra column after these eight, in sorted name order. |
| `verdict` | The overall verdict of the cell: `pass` or `fail`. |
| `evidence` | The evidence file stem. |
| `runner_version` | The runner version the evidence record states. |
| `date` | The record date (`YYYY-MM-DD`). |

The first eight columns are fixed and start every matrix. They are the Stage 4
playability criteria of
[`TITLE_BRINGUP.md`](TITLE_BRINGUP.md) section 10 in verdict order. A later
criterion is picked up automatically: a verdict that carries a ninth criterion
adds a ninth column to the whole matrix, rendered `n/a` in the cells of older
records whose verdicts predate it.

## Cell verdict rule

- A criterion column is `pass` or `fail`, copied from the verdict row of the
  same name. A failed criterion marks its cell `fail`.
- The overall `verdict` of a cell is `pass` only when every criterion the
  verdict carries passed; one failed criterion makes the cell `fail`.
- The verdict's own `status` and `passed` members must agree with its criteria
  rows. A verdict that claims `pass` while a criterion failed (or the reverse)
  is inconsistent and refused.
- A verdict with status `refused` carries no judged criteria and is refused.
- A verdict missing any of the eight required criteria is refused, naming the
  missing criterion.

## Update rule and conflicts

Two records that share one cell key (the same `title_id`, `host_class`,
`adapter`, `tier` and `memory_band`) resolve to one cell:

- The record with the newer `date` (compared as `YYYY-MM-DD`) wins the cell.
- On the same date the record with the greater evidence stem wins.
- Every losing record is kept whole in the document's `conflicts` list: the
  cell key, the `kept` stem, the `replaced` stem, the reason (`superseded by
  newer date` or `same date, greater evidence stem kept`) and the losing row
  (its verdict, criteria, evidence stem, runner version and date). With three
  or more records for one cell, every loser is kept against the winner.

Conflicts are listed in key order, then replaced stem, so the list is stable.
Rows and keys are sorted too, so no input folder order changes the output.

## Schema example

`blackwall.compatibility-matrix/1`:

```json
{
  "schema": "blackwall.compatibility-matrix/1",
  "criteria": [
    "boot",
    "first_frame",
    "sustained_frame_rate",
    "no_fatal_fault",
    "input_present",
    "audio_present",
    "memory_headroom",
    "evidence_completeness"
  ],
  "matrix": {
    "synthetic-alpha": {
      "windows-warp": {
        "warp-basic-render-driver": {
          "60fps": {
            "under-4gib": {
              "verdict": "pass",
              "criteria": {
                "boot": "pass",
                "first_frame": "pass",
                "sustained_frame_rate": "pass",
                "no_fatal_fault": "pass",
                "input_present": "pass",
                "audio_present": "pass",
                "memory_headroom": "pass",
                "evidence_completeness": "pass"
              },
              "evidence": "synthetic-60fps-2026-12-18",
              "runner_version": "0.1.0",
              "date": "2026-12-18"
            }
          }
        }
      }
    }
  },
  "conflicts": [
    {
      "key": {
        "title_id": "synthetic-alpha",
        "host_class": "windows-warp",
        "adapter": "warp-basic-render-driver",
        "tier": "60fps",
        "memory_band": "under-4gib"
      },
      "kept": "synthetic-60fps-2026-12-18",
      "replaced": "synthetic-60fps-2026-12-17",
      "reason": "superseded by newer date",
      "row": {
        "verdict": "fail",
        "criteria": {
          "boot": "pass",
          "first_frame": "pass",
          "sustained_frame_rate": "pass",
          "no_fatal_fault": "pass",
          "input_present": "fail",
          "audio_present": "pass",
          "memory_headroom": "pass",
          "evidence_completeness": "pass"
        },
        "evidence": "synthetic-60fps-2026-12-17",
        "runner_version": "0.1.0",
        "date": "2026-12-17"
      }
    }
  ]
}
```

The full document the fixture folder produces is checked in at
[`../tests/fixtures/compatibility-matrix-expected.md`](../tests/fixtures/compatibility-matrix-expected.md);
the unit tests also rebuild the fixture document and compare both.

## Validation and refusals

The generator refuses the whole folder on the first problem and writes nothing:
a malformed JSON file, an unknown schema tag (including `blackwall.matrix/1`),
a missing required verdict, a missing required criterion, an unknown tier, an
inconsistent verdict, a missing key member, a date that is not a valid
`YYYY-MM-DD` calendar date, or a key value, evidence stem or runner version
that carries a path separator, a drive prefix or a table pipe. The same rules
apply to a matrix document loaded back through `validate_matrix`: the schema
tag must be `blackwall.compatibility-matrix/1`, the criteria list must start
with the eight required criteria in order and any extra columns must be sorted,
and every cell must carry all eight required criteria and an overall verdict
that agrees with them.

No title name, personal path or guest offset is read or written by the tool,
the fixtures or this document: the fixture records use synthetic identifiers
only, and every identifier is checked before it enters the matrix.

## Loader import routing disagreement rows

The import routing run report (`blackwall.run-report.v1`, see
[`SCHEMAS.md`](SCHEMAS.md) section 12) records an optional additive
`import_disagreements` member. Each row names the imported module, the symbol
or ordinal, the offline predicted class and the class the loader bound, using
the fixed vocabulary `replacement`, `title_dll`, `windows_dll`, `stub`, `missing`
and `unverified`. The member is omitted when there are no disagreements, its
pair counts are sorted and its row list is capped and deterministic. These rows
are loader diagnostics only: they are not compatibility matrix criteria, do not
enter the matrix cell key and do not change a cell verdict.

## Wiring

`tests/test_compatibility_matrix.py` is standard-library `unittest` and runs in
CI beside the other tool unit tests. This change adds no CTest target, no
runner switch and no behaviour on the default path.
