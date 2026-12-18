# RDNA2 GPU conformance runner

`tests/test_rdna2_gpu_conformance` closes the loop `dxil.dll` validation cannot
close on its own: a container can be well-formed and still compute the wrong
answer on real hardware. The runner lifts ISA cases through the real
`rdna2_lifter`, validates every container with `dxil.dll`, then dispatches each
one on every adapter the host offers and compares the output against a CPU
reference dword by dword.

## What the runner does

1. **Lift half.** Each case's RDNA2 program is assembled through
   `rdna2_lifter` into a DXIL container, which `dxil.dll` validates. The lift
   half runs on every host, with or without an adapter.
2. **Live half.** For every adapter in the host (the discrete adapter first,
   then WARP) the runner re-lifts each case, probes the adapter's
   capabilities, and dispatches the case on a `cs_6_0` pipeline. The output
   UAV is cleared to a sentinel, the dispatch waits on a fence, and the
   readback is mapped with a `MemoryBarrier` re-read before comparison.
3. **Logging.** Every skip names its reason and HRESULT. Every mismatch names
   the adapter (vendor, device, driver version), the case, the ISA pattern and
   every differing dword with its lane and word.

The debug layer is enabled for the run and its messages are checked to be
clean around every dispatch.

## The cases

| Case | Family | What it exercises |
|---|---|---|
| `alu_i32` | scalar ALU | `s_add_u32`, `s_mul_lo_i32`, `s_lshl_b32` chains |
| `alu_f32_exact` | vector ALU | `v_add_f32`, `v_mul_f32`, `v_mad_f32` with literal constants |
| `i64_alu` | 64-bit VCC | `v_mad_u64_u32`, `v_add_co_ci_u32` carry in and out |
| `trig_preop_f64` | 64-bit | `v_trig_preop_f64` and the 2/pi algorithm's scaled window |
| `lds_atomics` | LDS atomics | `ds_add_rtn_u32`, `ds_cmpst_rtn_b32`, `ds_write_b32`, `ds_read_b32` |
| `global_atomic` | LDS atomics | `global_atomic_add` on a counter and a scratch slot |
| `quad_swizzle` | cross-lane | `ds_swizzle_b32` quad modes |
| `crosslane_bpermute` | cross-lane | `v_bpermute_b32` |
| `wave_reduce_u32` | wave reductions | `v_add_nc_u32` whole-wave loop collapsed to `dx.op.waveActiveOp` |
| `cfg_divergence` | CFG divergence | `s_and_saveexec_b32` over two conditional regions |
| `descriptor_table` | descriptor tables | SRV plus UAV reads through table metadata |

Each case has a hand-written CPU reference. The metadata half of each case
builds the same program as a root-constant demotion and checks both accepted.

## Running it

```
cmake --build build --config Release -DBLACKWALL_WARNINGS_AS_ERRORS=ON
ctest --test-dir build -C Release -R test_rdna2_gpu_conformance -V
```

or directly: `build\test_rdna2_gpu_conformance.exe`. Environment variables:

- `BLACKWALL_CONFORMANCE_STRICT=1` - a live mismatch fails the run. The default
  reports findings and exits 0 so every family keeps being measured on every
  host.
- `BLACKWALL_CONFORMANCE_DUMP=1` - a container a driver refuses is left beside
  the build as `<case>.refused.dxbc` for inspection.

## Findings on the development host

Host: AMD Radeon RX 6750 XT (vendor 0x1002, device 0x73df), driver 32.0.31013.0,
debug layer on.

**Passing:** `alu_i32`, `alu_f32_exact`, `i64_alu`, `quad_swizzle`,
`crosslane_bpermute`. These cover the scalar ALU, exact-expectation float ALU,
64-bit VCC carry chains, quad swizzle and cross-lane permutation end to end
through real hardware.

**Findings (reported, not fixed):**

1. `trig_preop_f64` - fixed (issue #574). The final scale in the
   `v_trig_preop_f64` lowering double-counted the 1023 exponent bias
   (`1023 - 53 - shift` instead of `-53 - shift`), so the executed result was
   the unscaled 53-bit window where the scaled result was expected. The
   lowering now matches the CPU reference rule `TrigPreopF64Bits` exactly, and
   `test_rdna2_f64_softops` pins its bit pattern across the angle range
   boundaries.
2. `lds_atomics` - wrong values and `1.0f` bit patterns from the
   compare-exchange paths.
3. `global_atomic` - the counter stays 1 after sixteen lanes add to it.
4. `wave_reduce_u32` - the store carries one loop iteration rather than the
   whole-wave sum.
5. `cfg_divergence` - both conditional regions execute for every lane, so the
   `s_and_saveexec_b32` predicate never took effect.

The mismatch shapes suggest lifter-side lowering gaps for several of them
rather than driver miscompiles. The attribution is open work; the runner's job
is to make the mismatches visible and reproducible per adapter.

**WARP refusal:** on this host WARP refuses every lifted container at
`CreateComputePipelineState` with `0x80070057` while the same containers pass
`dxil.dll` and execute on the discrete adapter. Each refusal is logged as a
clean skip with the HRESULT. The cause is open; the refused containers are the
starting point.

**Descriptor-table case gating:** the live dispatch of `descriptor_table`
faults the process inside this host's AMD driver (the same `amdxc64.dll` fault
class `test_d3d12_spill_arena` records at pipeline creation). The case carries
a `live=false` marker: the lift half covers it and the live half skips it with
the reason printed.

## Encoding coverage

The conformance runner checks that a program computes the right answer. It
does not check that the decoder models the right set of instructions, so
[`tools/isa_coverage_manifest.txt`](../tools/isa_coverage_manifest.txt)
records that set: every encoding family the decoder resolves, the exact number
of opcodes each one carries, the forms the decoder deliberately does not model
and why, and the encodings that belong to a generation other than this one.

Three readers keep the record honest:

- `tests/test_rdna2_isa_coverage` reads the manifest back out of
  `src/gpu/rdna2_opcodes.h` and asks `LookupOpcodeName` for every entry, so a
  table edit that skips the manifest, a renumbered entry, a count that no
  longer matches or a closed gap fails the build. It also pins the SDWA and
  DPP modifiers, the MIMG non-sequential address form, the `s_atc_probe` pair,
  the two BVH traversals and the tail-dword rules. The coverage the comparison
  produced is pinned by name too: the forms the decoder does not model yet, the
  names it carries that the specification copy does not list, the two spellings
  of the legacy FMA forms, and the VOP3 format gap.
- `tools/isa_coverage_check.py` compares the manifest with AMD's public
  machine-readable ISA specification when an operator supplies a copy of it,
  and reports opcodes the decoder lacks, opcodes the specification does not
  list and opcodes the two spell differently. No copy of the specification is
  vendored here and the tool downloads nothing, which is what
  [CONTRIBUTING.md section 4](../CONTRIBUTING.md#4-cite-never-copy) requires.
- The same tool's inventory check runs without a specification: it verifies the
  manifest against the header, so the record is checked even where the
  specification is not available.

The specification is published as one XML file per architecture, so the tool
selects by name (`--arch rdna2` reads `amdgpu_isa_rdna2.xml` and refuses a copy
that declares another generation) and never guesses from the content. Its
findings separate three things that read alike: an instruction the decoder does
not name at all (drift), an instruction it names through another encoding
family's table but not through this family's (`format-gap`, which is how the
VOP3 encoding's promoted forms are reported), and a name the decoder carries
that the copy does not list (`unlisted`). A `format-gap` describes the tables,
not what a program decodes to: the 312 promoted opcodes of the VOP3 encoding
resolve to their instruction through the block layout the decoder reads, and
the VOP3 table stays at the 116 forms only VOP3 has. The comparison and its
results are in
[`reports/i344-isa-coverage-report-2026-12-15.md`](../reports/i344-isa-coverage-report-2026-12-15.md).

The 28 instructions that comparison found and the decoder named nowhere are
modelled now (issue #417): 27 MIMG forms - the multi-element `_by2`/`_by4` and
`_pck2`/`_pck4` loads and stores, the three half-precision gathers and the eight
16-bit derivative sample forms - and the VOP3P `v_dot8_i32_i4`. The MIMG table
holds all 130 opcodes the copy's family lists and the VOP3P table all 29. Issue
#459 lifts the three half-precision gathers and the eight packed-channel load
and store forms: the horizontal gathers read a 4x1 or 8x1 row of texels with
`dx.op.sampleLevel.f32` at level 0 and pack the selected channels into f16
pairs, the packed-channel loads and stores issue one access per horizontal
element over the DMASK-selected channels, and the mip load forms pass their
level to `dx.op.textureLoad.f32`. A mip store's level dword is read and
dropped, since `dx.op.textureStore` takes a UAV handle with no level operand.
Issue #630 lifts the eight un-packed `_by2`/`_by4` multi-element load and store
forms as well: each reads or writes `N` horizontal elements (2 or 4) at
consecutive coordinates, one texel access per element, with every element's
DMASK-selected components in its own dwords, element-major in VDATA (the
`MimgElementCount` and `MimgElementSlot` rule in `src/gpu/rdna2_isa.cpp`), and
the mip forms pass their level the way their `_pck` siblings do. The 16-bit
derivative sample forms lower through the same path as their dword-gradient
siblings. The record's absent list is now empty: issue #461
modelled the four DS BVH stack forms, which this copy does not list at all and
the record now carries as unlisted. See
[`reports/i417-absent-instructions-report-2026-12-15.md`](../reports/i417-absent-instructions-report-2026-12-15.md).

## Honest limits

- The five findings are logged, not fixed.
- No retail title exercises this path (ADR 0003).
- The encoding coverage record states what the specification copy lists, not
  what the hardware executes: where the copy omits an instruction the decoder
  names, the record says so rather than calling the decoder wrong, and the
  comparison cannot settle instructions the copy leaves out entirely.
- The descriptor-table case never dispatches on this host.
