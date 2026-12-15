# Issue #416: VOP3 opcodes that resolved to no name

Branch `n/i416-vop3-name-resolution` off `main` at `16834aa`. Name resolution
only: no instruction was added, no operand decoding changed, and the VOP3
opcode table still holds the 116 forms that only VOP3 has.

The short version: the VOP3 name table was **not** the reason 312 opcodes
looked unresolved. `LookupOpcodeName(Encoding::Vop3, op)` already read three of
the four mirrored blocks. What it did not read was the VINTRP block, and that
block holds three of the specification's 426 VOP3 opcodes. They were the only
three that came back empty.

## 1. What the measurement found

The issue's figure came from `reports/i344-isa-coverage-report-2026-12-15.md`
section 8.4, which counts **table** coverage: 312 of the copy's 426 VOP3
opcodes have no VOP3 table row. That count is right, and it was checked again
here: 312, unchanged.

The count of opcodes that decoded to **no name** was not 312. Measured against
the copy, before any change:

| Before the change | Slots |
|---|---:|
| named by the decoder's own VOP3 table (of which 1, `0x140`, is a recorded alias) | 114 |
| named through the VOPC block | 190 |
| named through the VOP2 block (of which 1, `0x106`, is a recorded alias) | 40 |
| named through the VOP1 block | 79 |
| **empty** | **3** |
| specification slots | 426 |

The count rows are a partition: 190 + 40 + 79 + 114 + 3 = 426. The 2 recorded
aliases are not a row of their own. `0x106` is one of the 40 VOP2 slots and
`0x140` is one of the 114 VOP3 slots, so each is counted where it already was.

The three empty slots were `0x200`, `0x201` and `0x202`: the VINTRP block. The
VOP3 lookup fell through to the VOP3 table for that range, and the VOP3 table
starts at `0x140` and holds nothing there.

`v_add_f32`, the example the issue names, resolved before the change too: it is
VOP2 `0x003`, so the VOP3 form at `0x103` came back from the VOP2 table.

This is not a correction of the #344 report, which says the 312 are a table
gap; it is a correction of the inference that a table gap means an unnamed
instruction.

## 2. The layout facts

From the specification copy at `E:\Workspace\Projects\Blackwall\external\amd-isa-spec\`
(`amdgpu_isa_rdna2.xml`, the file §8.1 identifies). Facts only: no spec text is
in this repository, and nothing below quotes it.

The VOP3 encoding is one 10-bit opcode field with a fixed block layout. Four
blocks carry other families' operations, each at that family's own opcode plus
a fixed offset, and the VOP3-only forms sit in the ranges left over:

| VOP3 opcode range | What it holds | Offset | Copy's slots | Decoder entries |
| :--- | :--- | :--- | ---: | ---: |
| `0x000-0x0FF` | VOPC | `+0x000` | 190 | 190 |
| `0x100-0x13F` | VOP2 | `-0x100` | 40 | 50 |
| `0x140-0x17F` | VOP3 only | - | 52 | 116 over both VOP3 ranges |
| `0x180-0x1FF` | VOP1 | `-0x180` | 79 | 81 |
| `0x200-0x2FF` | VINTRP | `-0x200` | 4 | 3 |
| `0x300-0x3FF` | VOP3 only | - | 61 | |

Two things in that table matter more than the rest.

1. The offsets are exact for every entry of every mirrored table. The new test
   asserts all 324 for all 324, not a sample.
2. `0x200-0x2FF` holds 4 slots in the copy and only 3 of them are VINTRP forms.
   The fourth is `v_lshlrev_b64` at `0x2FF`, a VOP3-only form that the decoder
   records in the VOP3 table. A lookup that maps the whole range to VINTRP by
   offset loses it.

## 3. The arithmetic

| Step | Count |
|---|---:|
| copy's VOP3 opcode slots | 426 |
| slots in the four mirrored blocks (190 + 40 + 79 + 3) | 312 |
| slots at an opcode the decoder's VOP3 table holds | 114 |
| 312 + 114 | 426 |
| decoder's VOP3 table rows | 116 |
| of those, names the copy does not list (`v_mad_f32` `0x141`, `v_mul_lo_i32` `0x16b`) | 2 |
| 114 + 2 | 116 |

The #344 report's 312 is confirmed to the slot. The dispatch brief for this
issue said "426 = 116 VOP3-only + 310 mirrored", which does not close: 116
counts the two decoder rows the copy does not list, and those two rows are not
part of the copy's 426. Subtracting them from the mirrored side (312 - 2 = 310)
moves the error rather than removing it. The split that closes is 312 mirrored
+ 114 at VOP3 table opcodes, with the 2 extra decoder rows outside the copy
altogether.

## 4. The fallback

`LookupOpcodeName(Encoding::Vop3, op)` in `src/gpu/rdna2_isa.cpp`, one branch:

1. Ask the VOP3 table. A name recorded there wins.
2. Otherwise read the block the opcode sits in: VOPC under `0x100`, VOP2 at
   `-0x100` under `0x140`, VOP1 at `-0x180` from `0x180`, VINTRP at `-0x200`
   from `0x200` to `0x2FF`.
3. Otherwise answer nothing.

Why the VOP3 table is asked first rather than last: `v_lshlrev_b64` at `0x2FF`
is inside the VINTRP block and is not a VINTRP form. Recording it in the VOP3
table is how the decoder already says which form that opcode is, and a table
row is a narrower statement than a block, so it takes precedence. Nothing in
the tree relied on the old order: the VOP3 table holds no row below `0x140` and
no row in `0x180-0x1FF`, and `0x2FF` was the only row inside a mirrored block.

Step 3 is deliberate. An opcode no block holds stays empty. The fallback
resolves through the tables that exist and never invents a name for a slot the
decoder does not model: 584 of the 1024 VOP3 opcodes answer nothing, and the new
test pins seven of them.

**One behaviour change, stated plainly.** `DecodeValuFields` reads the same
opcode ranges to decide a VOP3 form's source count. The VINTRP block is not
among its special cases, so a promoted `v_interp_*` form at `0x200-0x202` gets
the generic three-source VOP3 shape, and the lifter has no lowering for
`v_interp_*` at all. Before this change those three opcodes had no name, so the
lifter's `unsupported_opcodes` record skipped them (it drops empty names) and
they vanished from the lowering silently. Now they are named, so a program that
uses one is refused or reported **by name**. The name is right; the field shape
and the lowering are not modelled and are not claimed to be. Both are a
separate issue, and this report says so rather than leaving a reader to find it.

## 5. The tests

New check in `tests/test_rdna2_isa_coverage.cpp`,
`CheckVop3NameResolution`, run from `Run` after `CheckCoverageRecord`. It pins:

- the report's own example: a VOP3-encoded `v_add_f32` at `0x103` names
  `v_add_f32`, both through `LookupOpcodeName` and through `DecodeProgram` on a
  real two-dword VOP3 program (the name a decoded instruction carries);
- sampled opcodes per block with literal expected names: VOPC `0x000` and
  `0x003`, VOP2 `0x103` and `0x108`, VOP1 `0x180` and `0x181`, VINTRP `0x200`,
  `0x201` and `0x202`, the VOP3-only forms `0x140`, `0x14b`, `0x2ff` and
  `0x37f`, and VINTRP `0x000` through the VINTRP encoding itself;
- every entry of the four mirrored tables, resolved through the VOP3 encoding at
  its block's offset: 324 assertions. A row added to the VOP3 table inside a
  mirrored block shadows a mirrored entry and fails here by name;
- seven opcodes no block holds (`0x040`, `0x0af`, `0x13f`, `0x17f`, `0x1fe`,
  `0x2fe`, `0x3ff`) still answering nothing;
- the count: 440 VOP3 opcodes name something (324 mirrored + 116 VOP3 rows), so
  a change to any table or offset moves a number this test states.

The manifest counts still hold, and the #344 drift tripwire keeps passing
unchanged: `CheckInventory`, `CheckAbsentForms` and `CheckCoverageRecord` are
untouched and still pass, and the VOP3 table's lowest opcode is still `>= 0x140`
(no promoted form was added as a row).

Proof the test is a regression guard and not a restatement: with the decoder
change reverted and the test left in place, it fails with exactly the defect and
nothing else. Verbatim, from `test_rdna2_isa_coverage.exe .`:

```
[test_rdna2_isa_coverage] opcode 0x200 through the VOP3 encoding resolved to '(nothing)' instead of 'v_interp_p1_f32'
[test_rdna2_isa_coverage] opcode 0x201 through the VOP3 encoding resolved to '(nothing)' instead of 'v_interp_p2_f32'
[test_rdna2_isa_coverage] opcode 0x202 through the VOP3 encoding resolved to '(nothing)' instead of 'v_interp_mov_f32'
[test_rdna2_isa_coverage] the VINTRP mirror at 0x200 resolved to '(nothing)' and the table names 'v_interp_p1_f32'; the VOP3 table holds a row that shadows the mirror, or the block offset moved
[test_rdna2_isa_coverage] the VINTRP mirror at 0x201 resolved to '(nothing)' and the table names 'v_interp_p2_f32'; the VOP3 table holds a row that shadows the mirror, or the block offset moved
[test_rdna2_isa_coverage] the VINTRP mirror at 0x202 resolved to '(nothing)' and the table names 'v_interp_mov_f32'; the VOP3 table holds a row that shadows the mirror, or the block offset moved
[test_rdna2_isa_coverage] the VOP3 encoding names 437 opcodes and the five tables hold 324 mirrored + 116 VOP3 entries
[test_rdna2_isa_coverage] 7 coverage check(s) failed
```

437 + 3 = 440, which is the same three slots from a second direction. With the
change restored the binary prints the unchanged summary line and exits 0:

```
[test_rdna2_isa_coverage] 20 families modelled, 32 form(s) recorded as not modeled, 108 name(s) unlisted by the spec copy, 2 spelling difference(s), 2 recorded as foreign to this ISA
```

Independent of the test, the same lookup was reproduced outside the tree over
the copy's 426 slots: 426 named, 424 exactly as the copy spells them, 2 under
the decoder's own spelling (`0x106` and `0x140`, both recorded as aliases), 0
empty.

## 6. Build and tests

`tools/f60_build.sh` under `vcvars64`, Ninja, Release, warnings as errors: 0
errors. The log holds 10 lines matching `warning`: 9 C++ warnings that are
pre-existing in three test files this change does not touch (`test_shader_pipeline`
5 x C4715, `test_bink2_bitstream` 3 x C4715, `test_d3d12_xs_cache_decoder`
1 x C4005), and 1 `MASM : warning A4018` from the assembler step. No warning
comes from `src/gpu/rdna2_isa.cpp` or `tests/test_rdna2_isa_coverage.cpp`.

CTest, full suite, `--output-on-failure`. The suite is 162 tests this round; the
#344 report recorded 161, so a test landed since.

| Run | Environment | Result | Failures |
|---|---|---|---|
| 1 | no WARP preference | 161/162 passed | `test_d3d12_spill_arena` |
| 2 | `BLACKWALL_PREFER_WARP=1` | 162/162 passed | none |

`test_rdna2_isa_coverage` passed in both (0.04 s and 0.04 s).

The one run-1 failure is the recorded `amdxc64.dll` fault, same shape as in the
#344 round:

```
[Blackwall][d3d12_xs] CreateComputePipelineState faulted: exception 0xc0000005 at amdxc64.dll+0xa92d14 (address 0x7ffed6fb2d14), state 834b67a85e41b66c, shader c5c3b03e622c8730; the state is refused with E_FAIL
[test_d3d12_spill_arena] FAILED: D3D12XboxCreateComputePipelineState(device, &pso_desc, &pso) == 0 && pso != 0 at line 226 (setup)
```

Tolerated and attributed, not counted. `test_d3d12_present_pacing` (issue #365)
passed in both runs, so the flake did not appear and there is nothing to
attribute for it.

**One flake seen and attributed.** An intermediate no-WARP run of the same tree
also segfaulted `test_d3d12x_extended_slots`, after the test had printed
`test_d3d12x_extended_slots: all checks passed`, on a WARP device, in teardown.
Three isolated runs of that binary passed, and the same test passed in the run
before it and in run 1 and run 2 above. That test touches nothing this change
can reach: it contains 0 references to `rdna2`, `DecodeProgram` or
`LookupOpcodeName`, and it drives live D3D12 device slots. Attributed to the
host's device teardown, not counted.

`python tools/check_gates.py` passes `G1` to `G4` (593 tracked files, 70
markdown files, 4 python tools).

## 7. The coverage tool, and what changed in its output

Nothing. `tools/isa_coverage_check.py --spec <copy of the spec directory>` exits
0 with the same 450 findings as before the change, and its output is
**byte-identical**. Proven by running it on this branch and again with the
`HEAD` manifest and header supplied with `--manifest` and `--header`: `diff`
reports no difference. The row is unchanged:

```
| vop3 | 426 | 116 | 0 | 312 | 2 | 1 |
```

That is correct and not a miss, for a reason §8.2 of the #344 report already
states: the tool compares table inventories and never calls `lookup`. A
`format-gap` means "the decoder names this instruction through another family's
table and has no entry for this encoding of it". That is still exactly true of
those 312 opcodes. The fix changed what a program decodes to, not what the
tables hold, so a table-to-table tool must not move.

The brief for this issue asked for the 312-slot line to disappear or to become
an explicit mirrored-count statement. It stays, and the mirrored-count statement
now sits where the record's readers are:

- `tools/isa_coverage_manifest.txt` carries the block layout, the four offsets,
  the VOP3-table-wins rule and the reason the count stays at 116, next to the
  `modeled vop3` line it describes;
- `tests/test_rdna2_isa_coverage.cpp` states the same arithmetic as assertions:
  312 = 190 + 40 + 79 + 3, and 440 = 324 mirrored + 116;
- `docs/RDNA2_GPU_CONFORMANCE.md` says a `format-gap` is a statement about the
  tables and not about what a program decodes to.

Teaching the tool to report resolution would mean giving it the fallback, which
is a decoder-shaped change in a tool whose value is that it reads the tables
only. Not done here; it is a plausible follow-up and this report names it rather
than doing it silently.

## 8. Limits

- The copy describes the ISA, not a retail title. Nothing here says a title uses
  a VOP3-encoded `v_interp_*` form (ADR 0003).
- The `v_interp_*` promoted forms resolve by name and nothing more. Their
  operand shape is still the generic VOP3 one and no lowering exists, so a
  program using one is refused by name. Section 4 says this.
- Resolution is checked against table names and against the copy's names. It is
  not a check that a program using a promoted form computes the right answer,
  which no test in this change attempts.
- No guest RVA offsets appear in this change; the only file with numbers is this
  report.

**Round-1 fix (PR #419 review, section 8):** section 1's before-change table is now a partition of 426, 190 + 40 + 79 + 114 + 3, with the 2 recorded aliases stated as "of which" inside the VOP2 row (`0x106`) and the VOP3 row (`0x140`); no other number moved and no code, test, manifest or doc paragraph changed.
