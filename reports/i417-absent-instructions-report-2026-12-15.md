# Issue #417: the 28 RDNA2 instructions the decoder named nowhere

Branch `n/i417-absent-instructions` off `main` at `9b7808b`. All 28 are
modelled: 27 MIMG forms and the VOP3P `v_dot8_i32_i4`. The coverage
comparison against the specification copy now reports **422 findings, none of
them drift**, down from 450, and its unmodeled list is empty - the 28 lines
left `tools/isa_coverage_manifest.txt` with the tables that carry them.

## 1. What the copy fixes and what it does not

The copy gives, for every one of the 28, an `Instruction` element with a base
`ENC_MIMG` (or `ENC_VOP3P`) encoding and three non-sequential-address variants
of the same opcode. Read for facts only; nothing from the file is in the tree.

| Family | Instructions | Opcodes |
|---|---|---|
| MIMG, multi-element load/store | `image_load_by2` 0x042, `image_load_by4` 0x043, `image_load_mip_by2` 0x04a, `image_load_mip_by4` 0x04b, `image_store_by2` 0x052, `image_store_by4` 0x053, `image_store_mip_by2` 0x05a, `image_store_mip_by4` 0x05b | 8 |
| MIMG, half-precision gather | `image_gather4h` 0x061, `image_gather4h_pck` 0x062, `image_gather8h_pck` 0x063 | 3 |
| MIMG, packed-channel load/store | `image_load_pck2` 0x070, `image_load_pck4` 0x071, `image_load_mip_pck2` 0x073, `image_load_mip_pck4` 0x074, `image_store_pck2` 0x076, `image_store_pck4` 0x077, `image_store_mip_pck2` 0x079, `image_store_mip_pck4` 0x07a | 8 |
| MIMG, 16-bit derivative sample | `image_sample_cd_g16` 0x0e8, `image_sample_cd_cl_g16` 0x0e9, `image_sample_c_cd_g16` 0x0ea, `image_sample_c_cd_cl_g16` 0x0eb, `image_sample_cd_o_g16` 0x0ec, `image_sample_cd_cl_o_g16` 0x0ed, `image_sample_c_cd_o_g16` 0x0ee, `image_sample_c_cd_cl_o_g16` 0x0ef | 8 |
| VOP3P | `v_dot8_i32_i4` 0x018 | 1 |

The copy does **not** state, for any MIMG form, how many dwords VDATA spans,
how many dwords VADDR spans for a given dimension, or how a 16-bit data path is
packed into a register. The table is a name per opcode; the widths are the
decoder's own model, so each one below is stated with the fact it rests on.

## 2. Per family, what changed

### 2.1 Multi-element loads and stores (8 forms)

Opcode slot, name, and a data width of `N` elements times the components the
DMASK selects:

| Form | `N` | Data dwords | Legal element size the copy declares |
|---|---|---|---|
| `_by2`, `_pck2` | 2 | `2 x popcount(DMASK)` | `_by2`: at most 2 components; `_pck2`: at most 64 bits |
| `_by4`, `_pck4` | 4 | `4 x popcount(DMASK)` | `_by4`: at most 1 component; `_pck4`: at most 32 bits |

The three "illegal above" declarations are exactly the ones that keep
`N x popcount(DMASK)` inside VDATA's four dwords, which is the reason they read
that way: two components for `_by2` gives four dwords, one component for `_by4`
gives four. The address width needs no change - these forms take the packed
coordinates their prefix already names, plus the mip dword where the name says
`_mip`.

### 2.2 Half-precision gathers (3 forms)

The opcode, the name, the sampler operand (the decoder's `sampled` test now
covers `image_gather8h`, which the `image_gather4` prefix does not reach) and the
16-bit data path:

| Form | Texels | Data dwords |
|---|---|---|
| `image_gather4h` | 4 | 2 |
| `image_gather4h_pck` | 4 | `2 x popcount(DMASK)` |
| `image_gather8h_pck` | 8 | `4 x popcount(DMASK)` |

The width is the decoder's existing 16-bit rule (`if (d16) data = DivCeil2(data)`)
applied to a texel count of 4 or 8: two components per dword. `image_gather4h`
is the fixed half-precision form of what a `d16` gather already decodes to, so
the two agree at 2 dwords. The packed forms take their channel count from the
DMASK, which is what the copy's own description says the field selects. This is
the one width in this change that rests on the decoder's reading of the 16-bit
data path rather than on a number in the copy; section 6 says so again.

### 2.3 Packed-channel loads and stores (8 forms)

Same opcode slots and same `N x popcount(DMASK)` rule as 2.1, and the same
"illegal above" declarations that bound it. The copy's description of every
`_pck` form says 8- and 16-bit components are zero-extended into dwords, which
is what makes one dword per component the right unit for both the `_pck` and
the `_by` families rather than two halves per dword.

### 2.4 16-bit derivative sample forms (8 forms)

Opcode slot and name, and the address width follows from their token structure
through the existing `image_sample` rule: the coordinates, the `c` comparison
value, the `o` offset, the `l`/`cl` level or clamp, and a derivative block that
is 16-bit instead of three dwords per axis.

While pinning that block, the arithmetic against the copy's own address operand
size showed the decoder's **existing** treatment of the eight `_d_g16` forms to
be one dword per axis too wide. The copy declares the maximum VADDR size of
every `_g16` sample form, and the eight new forms and their eight existing
`d`-gradient siblings all agree with one rule - `whole + 2 x ceil(gradients / 2)
+ packed` - at the three-coordinate maximum:

| Form (three coordinates) | Copy, bits | Dwords | Decoder before | Decoder now |
|---|---:|---:|---:|---:|
| `image_sample_d`, `image_sample_cd` | 288 | 9 | 9 | 9 |
| `image_sample_c_d_cl_o` | 384 | 12 | 12 | 12 |
| `image_sample_d_g16`, `image_sample_cd_g16` | 224 | 7 | 9 | **7** |
| `image_sample_d_cl_g16`, `image_sample_cd_cl_g16`, `image_sample_c_cd_g16`, `image_sample_cd_o_g16` | 256 | 8 | 10 | **8** |
| `image_sample_c_d_cl_g16`, `image_sample_cd_cl_o_g16`, `image_sample_c_cd_o_g16` | 288 | 9 | 11 | **9** |
| `image_sample_c_d_cl_o_g16`, `image_sample_c_cd_cl_o_g16` | 320 | 10 | 12 | **10** |

All sixteen `_g16` forms now match the copy's declared width at the maximum
dimension, and the sixteen dword-gradient forms are unchanged. That is a
correction to eight forms this issue did not add; it is in the same commit
because the eight new forms would otherwise have decoded against a rule the copy
contradicts, and `tests/test_rdna2_isa_coverage` pins both halves of the table
so the rule cannot drift back.

### 2.5 VOP3P `v_dot8_i32_i4`

One table row at 0x018, between `v_dot4_u32_u8` and `v_dot8_u32_u4`. The VOP3P
operand path needed nothing: the signed 4x8 dot takes the same three sources and
the same one-dword destination as its unsigned sibling, and the tail-dword rule
already reads a literal in SRC2.

## 3. What the lift does with them

Naming 19 of these forms in the decoder without touching the lift would have
turned a loud decode failure into a silent wrong lowering: the image path in
`src/gpu/rdna2_lifter.cpp` classifies by prefix and models **one texel per image
instruction**, so `image_load_by2` would have lowered as `image_load`.

- The 16 multi-element forms and the 3 half gathers are refused by name
  (`record_unsupported`) and leave their destinations zeroed under `kDiagnose`,
  and a `kReject` caller gets the name in the refusal. A program that uses one is
  not lowered into something else.
- The 8 `_g16` sample forms lower through the same path as their `_d_g16`
  siblings. The lift still reads gradients as whole dwords, which is a
  pre-existing limit of that path and is unchanged by this issue.

## 4. The coverage delta

`python tools/isa_coverage_check.py --spec <copy> --arch rdna2`:

| | Before | After |
|---|---:|---:|
| Findings, all kinds | 450 | 422 |
| Drift | 0 | 0 |
| Instructions the copy lists and the decoder names nowhere | 28 | **0** |
| MIMG, spec / decoder / missing | 130 / 103 / 27 | 130 / 130 / 0 |
| VOP3P, spec / decoder / missing | 29 / 28 / 1 | 29 / 29 / 0 |
| Decoder inventory | 1233 | 1261 |
| Manifest `absent` lines | 32 | 4 |

The 422 that remain are the ones the #344 round recorded: 312 VOP3 format gaps
(promoted forms, resolved by name since #416), 108 names the decoder carries
that the copy does not list, and 2 spelling differences. The four `absent` lines
are the DS BVH stack forms, which this copy does not list at all.

## 5. Gates

Build: `tools/f60_build.sh` under `vcvars64`, Release, warnings as errors, 0
errors. The warnings are the pre-existing ones in `test_shader_pipeline.cpp`,
`test_bink2_bitstream.cpp` and `test_d3d12_xs_cache_decoder.cpp`, on targets
that never call `blackwall_enable_warnings`; `test_rdna2_isa_coverage` opts in
and is clean.

CTest, full suite, two runs on this host:

| Run | Environment | Result | Failures |
|---|---|---|---|
| 1 | no WARP preference | 161/162 passed | `test_d3d12_spill_arena` - the known `amdxc64.dll` compute-PSO creation fault (exception 0xc0000005 at `amdxc64.dll+0xa92d14`, line 226) |
| 2 | `BLACKWALL_PREFER_WARP=1` | 162/162 passed | none |

`test_rdna2_isa_coverage` passed in both. The issue #365 present-pacing flake
did not appear in either run, so there is nothing to attribute to it.
`python tools/check_gates.py` passes G1 to G4.

The new checks in `tests/test_rdna2_isa_coverage`:

- the 27 MIMG names at their literal opcodes, through `LookupOpcodeName` and
  through a decoded instruction, two words with no NSA dword;
- data and address dwords for 17 multi-element cases and 5 half-gather cases;
- address dwords for 13 sample cases at the three-coordinate maximum, which is
  the pin on the `_g16` rule and on the dword forms either side of it;
- `v_dot8_i32_i4` at 0x018: name, three sources, one-dword destination, and the
  literal tail as the third source;
- the lift refusing `image_load_by2` by name while `image_load` still lowers.
  Removing the refusal makes that check fail with "an image_load_by2 program
  lifted without naming the form as a gap", which is how the check was verified.

## 6. What was not done, and the limits

- **The half-gather data widths rest on the decoder's 16-bit data-path reading,
  not on a number in the copy.** The copy states no register span for any MIMG
  form, so `image_gather4h` at 2 dwords, `image_gather4h_pck` at
  `2 x popcount(DMASK)` and `image_gather8h_pck` at `4 x popcount(DMASK)` are
  the reading the `d16` forms already take. If a title is ever found using one,
  the width is the first thing to confirm against the console.
- **No DXIL lowering for multi-element image addressing.** The 16 multi-element
  forms and the 3 half gathers are named as gaps, not lifted.
- **The `_g16` derivative packing is not carried into the lift.** The address
  operands are now the right width, but the gradient reads on that path still
  take whole dwords; that is where it already was for the eight `_d_g16` forms.
- **`v_dot8_i32_i4` lowers as a named gap.** The signed 4x8 dot has no branch in
  `dot_convert_op`; adding one is a one-line change against `dot_parts` and was
  left out of a decoder change.
- **No operand-field comparison was made beyond what section 2 states.** The
  comparison tool compares families, opcodes and names, not fields.
- **Nothing here says a retail title uses these forms** (ADR 0003). They are
  modelled because the specification lists them.
- The four `ds_bvh_stack_*` forms stay recorded as absent; this copy does not
  list them, so nothing about them could be settled here.

## 7. Files changed

| File | Change |
|---|---|
| `src/gpu/rdna2_opcodes.h` | 27 MIMG rows (`MIMG_COUNT` 103 -> 130), `v_dot8_i32_i4` (`VOP3P_COUNT` 28 -> 29) |
| `src/gpu/rdna2_isa.cpp` | `MimgDataDwords`, the `_g16` derivative block in `ImageAddrDwords`, `image_gather8h` in the sampled set |
| `src/gpu/rdna2_lifter.cpp` | the multi-element and half-gather refusal, `image_gather8h` in the sampled resource class |
| `tests/test_rdna2_isa_coverage.cpp` | the `absent` count and list, five new checks, the lift refusal check |
| `tools/isa_coverage_manifest.txt` | two `modeled` counts, 28 `absent` lines removed |
| `docs/RDNA2_GPU_CONFORMANCE.md` | the encoding-coverage section records the closure |
