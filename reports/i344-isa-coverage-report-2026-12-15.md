# i344: RDNA2 ISA encoding coverage against AMD's machine-readable spec

**Issue:** #344
**Branch:** `n/i344-isa-coverage-check` off `main` at `b4574b4`
**Date:** 2026-12-15
**Scope:** a clean-room comparison between the decoder's opcode tables and AMD's
public machine-readable RDNA2 ISA specification, plus the unit tests that pin
the decoder's coverage record. No title, capture or guest address is involved.

## Result in one line

The comparison harness exists and is checked, and it cannot complete the
specification side of the comparison on this machine: **no copy of AMD's
machine-readable ISA specification (XML) is present on the development
machine**, the search is recorded below, and nothing was downloaded. The
decoder inventory itself is verified and pinned: 20 encoding families and 1233
named instructions, with one recorded family of forms the decoder does not
model (the four DS BVH stack forms) and two encodings recorded as foreign to
this ISA.

## 1. Where the specification was looked for

Searched the development machine's workspace volume, the project's reference
and external areas, and the whole volume for the specification's own file names
and content markers. None of the searches matched:

| Search | Scope | Hits |
|---|---|---|
| `<family>.xml` for the 20 encoding families (for example the SOP1, SOP2, VOP3 and MIMG files) | whole volume, 8 levels | 0 |
| `*isa*.xml`, directories named `isa` | whole volume, 6 levels | 0 |
| XML file names containing `rdna`, `gcn`, `amdgpu` or `amd` | whole volume, 10 levels | 1 (a Unity managed assembly description, not the specification) |
| Content marker `S_ATC_PROBE` in `.xml`, `.h`, `.json`, `.txt` | whole volume | 0 |
| Content marker `Opcode_Name` in any file | whole volume | 0 |

The project's reference-repositories area holds 40 third-party reference
projects; none of them carries the specification's XML. `docs/` has no external
specification folder. Nothing was downloaded, per the issue's instruction.

Consequence: the family-by-family comparison could not be run, so this report
carries **no mismatch list**. That is an absence of evidence, not evidence that
the tables are complete. Section 4 states what the tool reports the moment a
copy is supplied.

## 2. What was built

### `tools/isa_coverage_manifest.txt` (new)

One source of truth for the coverage record, in a plain-text form both readers
below can parse:

- `modeled <spec-family> <table> <count> <Encoding>`: the twenty families the
  decoder resolves, the exact number of entries each table must hold, and the
  decoder's own enumerator for it.
- `absent <instruction> <reason>`: forms the ISA describes that the decoder does
  not model, each with the reason, so closing one is a deliberate edit of that
  line. Today: the four DS BVH stack forms.
- `foreign <field> <reason>`: encodings that belong to a generation other than
  RDNA2 (the dual-issue and paired-VOP3P encodings), so the comparison can tell
  "not ours to model" apart from "we missed it".

### `tools/isa_coverage_check.py` (new)

Reads the manifest and the decoder's tables out of `src/gpu/rdna2_opcodes.h`,
then compares both with a specification copy the operator supplies:

- per family: opcodes the specification lists and the decoder lacks, opcodes the
  decoder has and the specification does not list, and opcodes the two spell
  differently;
- families the specification lists with no manifest line (an unmodelled
  family), and manifest families with no file in the copy;
- findings already accepted by the manifest are reported as
  `acknowledged-gap`, not as drift.

Exit status: `0` clean or acknowledged gaps only, `3` drift, `2` when a
specification copy was required (`--require-spec`) and none was found, `1` on a
usage or parse error. With no copy supplied it runs the inventory check alone,
prints `SPEC-ABSENT` and the paths it was given, and exits `0` unless the
inventory itself is inconsistent. It writes a markdown block and JSON on demand.
It parses the specification tolerantly (Instruction elements, with the opcode
name taken from `Opcode_Name`, `Op`, `Name` or an attribute) and, when a copy
parses to zero instructions, it names the element names it did find instead of
reporting a clean comparison.

Clean-room: no specification text, table or fragment is in the tree, and the
tool ships no specification file. It reads a copy the operator already holds.

### `tests/test_rdna2_isa_coverage` (new, registered in `CMakeLists.txt`)

- Reads the manifest and the opcode header, and for every modelled family
  checks the entry count against both the manifest and the `*_COUNT` constant,
  that the table is strictly ascending (the decoder binary-searches it), that no
  name repeats, and that `LookupOpcodeName` answers the header's own name for
  every opcode. A table in the header with no manifest line fails, and so does a
  manifest family with no encoding.
- Checks the twenty modelled families against the decoder's twenty encodings, so
  a family added without a coverage decision fails.
- Asserts that every form the manifest records as absent or foreign is still
  absent, so closing a gap without updating the record fails.
- Pins the encodings the issue names: the SDWA selector (four selects, the
  scalar/vector bit, one extra dword, and no SDWA on VOP3), the DPP row control
  and both DPP8 forms (`fi` differing by one bit), the MIMG non-sequential
  address form (address registers read from the following dwords, instruction
  length growing by the NSA count), `s_atc_probe` and `s_atc_probe_buffer`
  (mask carried as a literal, resource read as two and four dwords, no cache
  policy), the two BVH traversals (11/8 and 12/9 address dwords with a16), and
  the tail dwords: the literal dword of VOP1, VOP2, SOP2 and VOP3, both VOP2
  multiply-accumulate forms with their literal in the operand the form names,
  the SOPK immediate form, and the forms that carry none.

### `docs/RDNA2_GPU_CONFORMANCE.md`

A short "Encoding coverage" section pointing at the record, the tool and the
test, and stating that no specification copy is vendored.

## 3. The verified inventory

| Family | Table | Instructions |
|---|---|---:|
| SOP2 | `SOP2` | 51 |
| SOPK | `SOPK` | 27 |
| SOP1 | `SOP1` | 66 |
| SOPC | `SOPC` | 18 |
| SOPP | `SOPP` | 37 |
| SMEM | `SMEM` | 84 |
| VOP2 | `VOP2` | 50 |
| VOP1 | `VOP1` | 81 |
| VOPC | `VOPC` | 190 |
| VOP3 | `VOP3` | 116 |
| VOP3P | `VOP3P` | 28 |
| VINTRP | `VINTRP` | 3 |
| DS | `DS` | 154 |
| MUBUF | `MUBUF` | 75 |
| MTBUF | `MTBUF` | 16 |
| MIMG | `MIMG` | 103 |
| EXP | (single hardcoded form) | 1 |
| FLAT | `FLAT` | 54 |
| GLOBAL | `GLOBAL` | 57 |
| SCRATCH | `SCRATCH` | 22 |

Total: 20 families, 1233 named instructions. Every table is strictly ascending,
has no repeated opcode or name, and agrees with its `*_COUNT` constant.

Recorded as not modelled: `ds_bvh_stack_rtn_b32`,
`ds_bvh_stack_push4_pop1_rtn_b32`, `ds_bvh_stack_push8_pop1_rtn_b32`,
`ds_bvh_stack_push8_pop2_rtn_b32` (the BVH stack the ray-tracing traversal keeps
in LDS). Recorded as foreign to this ISA: the dual-issue and paired-VOP3P
encodings of the generation after RDNA2.

## 4. What a specification copy will produce

With `--spec <dir>` the tool prints and writes the same per-family table this
report carries in section 3, with four added columns: opcodes in the
specification, opcodes in the decoder, missing, unexpected, renamed. Anything
the manifest already records as absent is reported as an acknowledged gap; a
spelling difference is reported by opcode rather than as a missing entry.

The absent-form names above are recorded from the ISA's own description of
ray-tracing support, since no copy was available to derive them from. The first
run with a copy will confirm or correct them, and any correction is a manifest
edit, not a code change.

## 5. Gates

Build: `tools/f60_build.sh` under `vcvars64`, Release, warnings as errors. The
new test target compiles clean and links.

CTest, four runs of the full suite on this host, `--output-on-failure`:

| Run | Environment | Result | Failures |
|---|---|---|---|
| 1 | no WARP preference | 159/161 passed | `test_d3d12_present_pacing` (the known flake, issue #365: 4 software waits over 8 frames), `test_d3d12_spill_arena` (the known `amdxc64.dll` fault at compute-PSO creation) |
| 2 | no WARP preference | 160/161 passed | `test_d3d12_spill_arena` (same known fault) |
| 3 | `BLACKWALL_PREFER_WARP=1` | 159/161 passed | `test_d3d12_present_pacing` (same flake), `test_d3d12_xs_abi` (SEGFAULT, not reproduced: 3 direct reruns and run 4 clean) |
| 4 | `BLACKWALL_PREFER_WARP=1` | 161/161 passed | none |

`test_rdna2_isa_coverage` passed in all four runs. `python tools/check_gates.py`
passes `G1` to `G4` (585 tracked files, 68 markdown files, 3 python tools).

The `test_d3d12_xs_abi` SEGFAULT is unattributed: it fired once, inside the
device-proxy path after two device proxies were created, and did not return in
three direct reruns or in the second full run. It touches no code this branch
changes (this branch adds one test target, one tool, one manifest and one doc
section).

## 6. Drift detection was exercised

The record is only worth having if it fails. Against a temporary copy of the
header and manifest outside the tree:

| Injected fault | Reported |
|---|---|
| one manifest count changed (154 to 153) | `the manifest expects 153 entries in DS and the table holds 154` |
| one opcode renamed in the header | `VOP1 holds 0x1 'v_mov_b32x' and the decoder answers 'v_mov_b32'` |
| a recorded-absent form added to the header | `the manifest records 'ds_bvh_stack_rtn_b32' as not modeled and DS now holds it` |
| an entry inserted without the count constant | `DS_COUNT says 154 and the table holds 155 entries` |

`tools/isa_coverage_check.py` was exercised the same way with a stand-in
specification copy in a temporary directory: it reported one missing opcode, one
unexpected opcode, one renamed opcode, the families with no file, and exited `3`;
with `--require-spec` and no copy it exits `2`; a malformed copy exits `1` and
names the element names it found.

## 7. Honest limits

- The specification side of the comparison has never run: no copy exists on this
  machine. Everything in section 3 is the decoder's own record, checked against
  itself, not against AMD's list.
- The four absent DS forms are recorded from the ISA's description of
  ray-tracing support. Their exact spelling is unconfirmed until a copy is
  supplied; the tool reports any difference as a rename.
- The comparison is per encoding family and per opcode. It does not compare
  operand fields, modifier bit positions or instruction lengths against the
  specification; those are pinned by the decoder's own tests, not by the
  specification.
- The `test_d3d12_xs_abi` SEGFAULT in run 3 is unattributed.
- No retail title exercises any of this (ADR 0003).
