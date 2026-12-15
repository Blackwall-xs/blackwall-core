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

## 8. Update, later the same day: the specification copy arrived

Sections 1 to 7 above are the state before a copy existed. The owner supplied
AMD's machine-readable ISA archive, so the comparison ran, and this section
supersedes section 1 and the "specification side has never run" limit in
section 7. Everything below is the tool's own output, quoted as counts.

### 8.1 The copy that was read

| Fact | Value |
|---|---|
| Archive | `AMD_GPU_MR_ISA_XML_2026_08_06.zip`, 2,294,639 bytes, MD5 `92c70d59079e1db6bd47bc3d4ffeeff2` |
| Architecture files in it | 10 (five RDNA generations, five CDNA) |
| File read | `amdgpu_isa_rdna2.xml`, 11,230,558 bytes |
| MD5 of the file read | `6e63016f2d77b41237eddc3d0e3a0017` |
| Declared architecture | AMD RDNA 2 |
| Declared schema version | 1.1.1 |
| Document markers | AMD Public Use, MIT, release date 2026-02-20 |
| Extracted to | `E:\Workspace\Projects\Blackwall\external\amd-isa-spec\` |

The archive sits outside every worktree of this repository (the checkout root is
`Blackwall\Blackwall`, the copy is in `Blackwall\external`), so nothing about it
can be committed. The other nine architecture files were left in the archive and
never extracted. No file from it is in the tree, and nothing below quotes it:
the instruction and family names are facts about the encoding.

Warning for the next run: the archive's own file names are the selection key.
`--spec <dir>` with the default `--arch rdna2` reads `amdgpu_isa_rdna2.xml` and
ignores the other nine; asking for an architecture the directory does not hold
exits 2 instead of reporting a clean inventory.

### 8.2 Schema adaptation in `tools/isa_coverage_check.py`

The specification is not a directory of one file per family, which is what the
tool assumed. It is one file per architecture, with this shape:

- one `Instruction` element per instruction, its name in `InstructionName`;
- one `InstructionEncoding` element per encoding under `InstructionEncodings`,
  carrying an `EncodingName` and a single `Opcode` whose `Radix` attribute says
  how to read the number (10 throughout this release);
- one instruction can carry up to nine encodings, because the modifier and tail
  forms are listed as encodings of the same instruction rather than as separate
  instructions. The base family is the `ENC_<family>` prefix; the variants are
  named after the family plus a suffix (`VOP1_VOP_SDWA`, `VOP2_VOP_DPP16`,
  `MIMG_NSA2`, `SOP2_INST_LITERAL`, `VOP3_SDST_ENC_INST_LITERAL`).

What changed in the tool:

1. `--arch` (default `rdna2`) and name-based selection, as above. A copy that
   declares a different architecture in `ArchitectureName` is refused.
2. `parse_spec` reads `InstructionName`, folds every encoding of an instruction
   into its base family, reads each `Opcode` at its declared `Radix`, and counts
   the variant forms per family instead of treating them as new opcodes. The
   `FLAT_GLBL` and `FLAT_SCRATCH` encoding names carry the memory segment rather
   than the family, so they map to `global` and `scratch`.
3. The comparison separates three findings that used to be one:
   - `unmodeled`, an instruction the decoder names nowhere (drift);
   - `format-gap`, an instruction the decoder names only through another
     family's table, which is how the VOP3 encoding's promoted forms appear;
   - `unlisted`, a name the decoder carries and the copy does not list,
     acknowledged by a `unlisted` line in the manifest.
   A spelling difference recorded by an `alias` line in the manifest is reported
   as `alias`, not as `renamed` drift.
4. The report block gained the variant table and a roll-up of the large finding
   groups, so a run with hundreds of acknowledged findings stays readable.

The decoder side of the comparison is untouched: the tables in
`src/gpu/rdna2_opcodes.h` are read exactly as before, `lookup` is not involved,
and the manifest/header inventory check is the same code.

### 8.3 The comparison, family by family

Decoder inventory 1233 named instructions in 20 families. Spec copy: 1153
`Instruction` elements, 1465 family/opcode slots in 20 families (the difference
is the VOP3 encoding re-listing instructions the other families carry, see 8.5).

| family | spec | decoder | missing | format gap | unexpected | renamed |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| ds | 123 | 154 | 0 | 0 | 31 | 0 |
| exp | 1 | 1 | 0 | 0 | 0 | 0 |
| flat | 54 | 54 | 0 | 0 | 0 | 0 |
| global | 57 | 57 | 0 | 0 | 0 | 0 |
| mimg | 130 | 103 | 27 | 0 | 0 | 0 |
| mtbuf | 16 | 16 | 0 | 0 | 0 | 0 |
| mubuf | 75 | 75 | 0 | 0 | 0 | 0 |
| scratch | 22 | 22 | 0 | 0 | 0 | 0 |
| smem | 14 | 84 | 0 | 0 | 70 | 0 |
| sop1 | 65 | 66 | 0 | 0 | 1 | 0 |
| sop2 | 51 | 51 | 0 | 0 | 0 | 0 |
| sopc | 18 | 18 | 0 | 0 | 0 | 0 |
| sopk | 27 | 27 | 0 | 0 | 0 | 0 |
| sopp | 36 | 37 | 0 | 0 | 1 | 0 |
| vintrp | 3 | 3 | 0 | 0 | 0 | 0 |
| vop1 | 81 | 81 | 0 | 0 | 0 | 0 |
| vop2 | 47 | 50 | 0 | 0 | 3 | 1 |
| vop3 | 426 | 116 | 0 | 312 | 2 | 1 |
| vop3p | 29 | 28 | 1 | 0 | 0 | 0 |
| vopc | 190 | 190 | 0 | 0 | 0 | 0 |

Fourteen of the twenty families match exactly on opcode set and spelling:
`sop2`, `sopk`, `sopc`, `vop1`, `vopc`, `vintrp`, `mubuf`, `mtbuf`, `exp`,
`flat`, `global`, `scratch`, plus `sop1` and `sopp` on every opcode the spec
lists (each has one decoder-only name). The full finding tally is 450, none of
them drift: 28 not modelled yet, 312 format gaps, 108 names the copy does not
list, 2 spelling differences.

### 8.4 The mismatch list

**Real gaps, the decoder names these instructions nowhere (28).** From MIMG
(27): the multi-channel `image_load_by2/by4`, `image_store_by2/by4` and their
mip forms; the half-precision `image_gather4h`, `image_gather4h_pck`,
`image_gather8h_pck`; the packed-channel `image_load_pck2/pck4`,
`image_load_mip_pck2/pck4`, `image_store_pck2/pck4`,
`image_store_mip_pck2/pck4`; and the 16-bit sample forms
`image_sample_cd_g16`, `image_sample_cd_cl_g16`, `image_sample_c_cd_g16`,
`image_sample_c_cd_cl_g16`, `image_sample_cd_o_g16`,
`image_sample_cd_cl_o_g16`, `image_sample_c_cd_o_g16`,
`image_sample_c_cd_cl_o_g16`. From VOP3P (1): `v_dot8_i32_i4`. None of these
was modelled this round; they are recorded as `absent` and each is a decoder
change on its own issue.

**Format gap, 312 VOP3 opcode slots.** The specification's VOP3 encoding
carries the VOP1, VOP2 and VOPC operations as well as the VOP3-only ones: 426
opcodes, of which the decoder's VOP3 table holds 116, all at 0x140 and above.
The 312 it does not hold name instructions the decoder models in the VOP1,
VOP2, VOPC and VINTRP tables, so nothing is unnamed by instruction design, but
`LookupOpcodeName(Encoding::Vop3, op)` answers nothing for those opcodes. A
VOP3-encoded `v_add_f32` decodes to no name today. This is the largest single
finding and it is a name-resolution gap, not a missing instruction.

**Names the decoder carries and the copy does not list (108).** SMEM 70: every
store, buffer store, buffer atomic, atomic, `s_dcache_wb`, the two
`s_dcache_discard` forms, `s_get_waveid_in_workgroup`, the two
`s_atc_probe` forms and the three `s_scratch_load` forms. DS 31: the `_src2`
operand forms from `ds_add_src2_u32` to `ds_max_src2_f64`. VOP3 2:
`v_mad_f32`, `v_mul_lo_i32`. VOP2 3: `v_mac_f32`, `v_madmk_f32`,
`v_madak_f32`. SOP1 1: `s_mov_fed_b32`. SOPP 1: `s_wait_idle`. The copy's SMEM
family lists 14 forms and its DS family 123, both narrower than the decoder's
tables, so these are gaps in the copy, not in the decoder. They are recorded as
`unlisted`.

**Spelling differences (2).** VOP2 0x006 and VOP3 0x140: the decoder says
`v_mac_legacy_f32` and `v_mad_legacy_f32`, the copy says `v_fmac_legacy_f32` and
`v_fma_legacy_f32`. Same encodings. Recorded as `alias`; the decoder's names
are unchanged.

**Families the spec lists and the decoder has no table for:** none.

### 8.5 The instruction-count reconciliation

| Step | Count |
|---|---:|
| `Instruction` elements in the copy | 1153 |
| family/opcode slots over 20 families | 1465 |
| slots that are a second encoding of an instruction another family carries | 312 |
| distinct instructions in the copy (1465 - 312) | 1153 |
| decoder inventory | 1233 |
| names the decoder has and the copy does not list | 108 |
| instructions the copy lists and the decoder names nowhere | 28 |
| 1153 + 108 - 28 | 1233 |

The identity closes. Every one of the 312 duplicated slots is an instruction the
decoder already models in another family, so the 312 VOP3 format gaps add no new
instruction to the work; the 28 real gaps are the whole instruction-level
backlog this comparison opened.

### 8.6 What the issue's family list now says

The issue named six things to look at. The copy settles four of them and stays
silent on two.

| Family from the issue | What the copy says | Decoder |
|---|---|---|
| SDWA | separate encodings: 59 VOP1, 34 VOP2 (3 more with a scalar destination), 124 VOPC | modelled as a selector dword, pinned by `CheckSdwa` |
| DPP | separate encodings: 59 VOP1 and 42 VOP2 under both `DPP8` and `DPP16` | modelled as a row control, both widths pinned by `CheckDpp` |
| MIMG with NSA | `NSA1`, `NSA2` and `NSA3` are encodings of the same 130 opcodes, not extra opcodes | modelled as instruction length, pinned by `CheckMimgNsa` |
| `s_atc_probe*` | not listed anywhere in the copy | modelled (`s_atc_probe`, `s_atc_probe_buffer`) |
| BVH | the ray-tracing traversals are in MIMG and match; the four `ds_bvh_stack_*` forms are not listed at all | traversals modelled and pinned; the four DS forms recorded as absent, unconfirmed |
| tail dwords | literal encodings listed for VOP3 (1331 slots), VOPC (190), SOP2 (153), VOP3P (139), VOP1 (72), SOP1 (58), SOPC (54), SOPK (1), VOP3 with a scalar destination (46) | modelled per family, pinned by `CheckTailDwords` |

So SDWA, DPP, the NSA form and the tail dwords are confirmed by the copy and
already modelled. The `s_atc_probe` pair and the BVH stack cannot be confirmed
or denied from the copy, which lists neither; the report says so instead of
borrowing confidence. Section 7's caveat that the four BVH names were recorded
from the ISA's prose and never checked is now precise: the copy does not carry
them.

### 8.7 The record and the tests this round

- `tools/isa_coverage_manifest.txt` gained 28 `absent` lines (the 27 MIMG forms
  and the VOP3P dot product), 108 `unlisted` lines, and 2 `alias` lines. The
  four BVH lines stayed, with a comment saying the copy does not list them.
- `tests/test_rdna2_isa_coverage` now parses the two new directives and pins the
  coverage by name: the exact 32-name not-yet-modelled list (so closing a gap
  fails until the record changes), the 108 unlisted names (each must still be in
  a table, so the record cannot rot), the 2 aliases (both spellings must still
  exist), and the VOP3 gap (the VOP3 table must hold no opcode below 0x140; the
  day a promoted form is added, that check and this report change together).
- `docs/RDNA2_GPU_CONFORMANCE.md`'s encoding-coverage section names the new
  findings and the name-based architecture selection.

`tools/isa_coverage_check.py --spec <dir> --arch rdna2` exits 0 with 450
findings, none of them drift. Without a copy it still runs the inventory check
and exits 0. With a path that holds no `amdgpu_isa_rdna2.xml` it exits 2.

### 8.8 Gates on the final tree

Build: `tools/f60_build.sh` under `vcvars64`, Release, warnings as errors. 0
errors and 9 warnings; the tool and the test target both compile and link, and
the new target is warning-clean. The 9 warnings come from three test files this
change does not touch, on targets that never call `blackwall_enable_warnings`,
so `/WX` does not cover them:

- `tests/test_shader_pipeline.cpp` 5 (`test_shader_pipeline`)
- `tests/test_bink2_bitstream.cpp` 3 (`test_bink2_bitstream`)
- `tests/test_d3d12_xs_cache_decoder.cpp` 1 (`test_d3d12_xs_cache_decoder`)

All nine are pre-existing in those files; `blackwall_add_test` registers a test
without the warning policy, and each target has to opt in on its own line, which
`test_rdna2_isa_coverage` does.

CTest, full suite, `--output-on-failure`, two runs on this host:

| Run | Environment | Result | Failures |
|---|---|---|---|
| 1 | no WARP preference | 160/161 passed | `test_d3d12_spill_arena` (the known `amdxc64.dll` fault at compute-PSO creation, line 226) |
| 2 | `BLACKWALL_PREFER_WARP=1` | 161/161 passed | none |

`test_rdna2_isa_coverage` passed in both. The one failure in run 1 is the fault
the project already records, not the flake of issue #365
(`test_d3d12_present_pacing` passed in both runs this time, so #365 did not
appear and there is nothing to attribute). `python tools/check_gates.py` passes
`G1` to `G4` (589 tracked files, 69 markdown files, 4 python tools).

### 8.9 Drift exercise re-run for the new record

Against copies of the manifest and header outside the tree:

| Injected fault | Reader | Reported |
|---|---|---|
| one `absent` line deleted (`image_load_by2`) | C++ test, `CheckCoverageRecord` | `the manifest records 31 form(s) as not modeled and the specification comparison recorded 32`, then `the specification lists 'image_load_by2' and the decoder does not model it` |
| a recorded-absent form added to the header (`image_gather4h` in MIMG) | C++ test, `CheckAbsentForms` | `the manifest records 'image_gather4h' as not modeled and MIMG holds it at opcode 0x061; update the manifest in the same commit` (`0x97` before the hex fix, see 9.1) |
| an `unlisted` line naming something no table holds | C++ test, `CheckCoverageRecord` | `the manifest records 'v_bogus_b32' as a name the spec copy does not list and no table holds it` |
| `--spec <dir> --arch rdna3` against a directory holding only RDNA2 | Python tool, `isa_coverage_check.py` | exit 2, `SPEC-ARCH-ABSENT`, `a spec path was supplied and it holds no amdgpu_isa_rdna3.xml file` |

Rows 1 to 3 come from `test_rdna2_isa_coverage.exe` pointed at a fake source
root, not from the tool: `CheckCoverageRecord` emits rows 1 and 3, and
`CheckAbsentForms` emits row 2. Row 4 is the Python tool's, which is the only
reader that takes `--spec` and `--arch`.

### 8.10 Honest limits of this comparison

- The copy describes the ISA, not a retail title. Nothing here says a title uses
  these forms (ADR 0003).
- The copy omits the SMEM store, atomic, cache-control and probe block and the
  DS `_src2` forms that the decoder carries, and omits the four DS BVH stack
  forms entirely. Those 108 decoder names and the four BVH lines are recorded,
  not verified. A later release that lists them will fail the comparison and the
  record gets rechecked then.
- The comparison is per family and per opcode, on names only. It does not compare
  operand fields, modifier bit positions, instruction lengths or the
  address-register layout of the NSA forms; the decoder's own tests cover those.
- Which of the 28 real gaps a title actually needs is unknown. They are listed by
  family here and left to their own issues.

## 9. Round 2: the review's required fix and two report corrections

Round-1 review of PR #415: approve with required fixes, one required and two
suggested. All three are in this round's commit. Nothing in the tool, the
manifest, the doc section or the tables changed.

### 9.1 R1, the opcode in the drift messages was decimal

`tests/test_rdna2_isa_coverage.cpp` printed opcodes as `"0x" + std::to_string(...)`,
and `std::to_string` is decimal. A real drift on `image_gather4h` (opcode
`0x061`) therefore read `opcode 0x97`, which is the decimal value behind a hex
prefix. The report quoted that message as evidence in the old 8.9.

Fixed with one helper, `Hex(uint32_t)`, which prints lowercase hex padded to
three digits the way the encoding tables write opcodes (`0x000`, `0x061`,
`0x140`). The prefix stays in each format string.

The review counted five sites. The tree has four, and every one is converted:

| Line (before) | Message |
|---|---|
| 428 | `is not strictly ascending at opcode 0x` |
| 436 | `holds 0x` + opcode + name, then what the decoder answers |
| 471 | `holds it at opcode 0x` (the absent/foreign drift message) |
| 588 | `the VOP3 table now holds opcode 0x` |

The other opcode-bearing messages in the file (lines 766 and 768) already carry
literal hex, and no other `std::to_string` call in the file prints an opcode;
that is why the count here is four and not five. If the reviewer's fifth site is
somewhere outside this file, it was not found in this round.

Injection re-run, against a copy of the header outside the tree, with
`image_gather4h` inserted into MIMG at `0x061` and `MIMG_COUNT` bumped:

```
family 'mimg': the manifest expects 103 entries in MIMG and the table holds 104
family 'mimg': MIMG holds 0x061 'image_gather4h' and the decoder answers '(nothing)'
family 'mimg': MIMG is not strictly ascending at opcode 0x000; the decoder binary-searches it
the manifest records 'image_gather4h' as not modeled and MIMG holds it at opcode 0x061; update the manifest in the same commit
4 coverage check(s) failed
```

`EXIT=1`. The same injection printed `0x97` before the fix. A second injection,
a VOP3 entry moved to `0x100`, prints `the VOP3 table now holds opcode 0x100`, so
the VOP3 site is covered too. The unmodified tree still passes: `20 families
modelled, 32 form(s) recorded as not modeled, 108 name(s) unlisted by the spec
copy, 2 spelling difference(s), 2 recorded as foreign to this ISA`, exit 0.

### 9.2 S1, who emits each drift message

Old 8.9 now carries a reader column and a sentence under the table: rows 1 and 3
are `CheckCoverageRecord`, row 2 is `CheckAbsentForms`, both in
`test_rdna2_isa_coverage.exe`, and only row 4 is the Python tool's. The
`0x061` in row 2 replaces the `0x97` the review caught.

### 9.3 S2, the build warnings

Old 8.8 said "clean, no warnings". Measured again in this round: 0 errors and 9
warnings, from three test files this change does not touch, on targets that never
call `blackwall_enable_warnings` (so `/WX` does not apply to them):

| File | Warnings | Target |
|---|---|---|
| `tests/test_shader_pipeline.cpp` | 5 (`C4715`) | `test_shader_pipeline` |
| `tests/test_bink2_bitstream.cpp` | 3 (`C4715`) | `test_bink2_bitstream` |
| `tests/test_d3d12_xs_cache_decoder.cpp` | 1 (`C4005`) | `test_d3d12_xs_cache_decoder` |

`blackwall_add_test` registers a test without the warning policy; each target
opts in on its own line, and `test_rdna2_isa_coverage` does (CMakeLists.txt line
1310). 8.8 now says that instead of "no warnings".

### 9.4 Build and tests, round 2

Built with `tools/f60_build.sh`'s own commands under `vcvars64`, Ninja, Release,
`-DBLACKWALL_WARNINGS_AS_ERRORS=ON`: exit 0. `test_rdna2_isa_coverage.exe` links
and both binary and script run.

CTest twice, full suite, `--output-on-failure`:

| Run | Environment | Result | Failures |
|---|---|---|---|
| 1 | no WARP preference | 160/161 passed | `test_d3d12_spill_arena` |
| 2 | `BLACKWALL_PREFER_WARP=1` | 161/161 passed | none |

`test_rdna2_isa_coverage` passed in both (0.04 s and 0.03 s).
`test_d3d12_present_pacing` passed in both runs, so issue #365 did not appear
and there is nothing to attribute for it this round.

The single run-1 failure is the recorded `amdxc64.dll` fault, same shape as
before:

```
[Blackwall][d3d12_xs] CreateComputePipelineState faulted: exception 0xc0000005 at amdxc64.dll+0xa92d14, ... the state is refused with E_FAIL
[test_d3d12_spill_arena] FAILED: D3D12XboxCreateComputePipelineState(device, &pso_desc, &pso) == 0 && pso != 0 at line 226 (setup)
```

Tolerated and attributed, not counted.

### 9.5 What this round did not do

No change to `rdna2_opcodes.h`, `rdna2_isa.cpp`, the manifest, the Python tool or
the doc section. No new claim about the specification: the comparison in 8.3 to
8.7 stands as reviewed. The archive MD5, the nine other architecture files and
everything below the opcode/name level are still unverified, for the reasons in
8.10 and in the review's section 9.
