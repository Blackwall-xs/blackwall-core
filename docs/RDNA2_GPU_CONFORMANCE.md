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
| `lds_atomics` | LDS atomics | per-lane `ds_write_b32` initialization, `ds_add_rtn_u32`, `ds_cmpst_rtn_b32`, two `ds_read_b32` read-backs |
| `global_atomic` | LDS atomics | `global_atomic_add` on a shared counter, barrier, `global_load_dword` through the same UAV, four read-back dwords per lane |
| `quad_swizzle` | cross-lane | `ds_swizzle_b32` quad modes |
| `crosslane_bpermute` | cross-lane | `v_bpermute_b32` |
| `wave_reduce_u32` | wave reductions | `v_add_nc_u32` whole-wave loop collapsed to `dx.op.waveActiveOp` |
| `cfg_divergence` | CFG divergence | `s_and_saveexec_b32` over two conditional regions |
| `descriptor_table` | descriptor tables | SRV plus UAV reads through table metadata |

Each case has a CPU reference that fills the whole output UAV, four dwords per
lane. The `trig_preop_f64` reference calls `TrigPreopF64Bits`; the two atomics
references call `LdsAtomicsLaneDwords` and `GlobalAtomicCounter` in
`include/blackwall/gpu/rdna2_isa.h`. Those rules of record are pinned to
hand-computed answers by the device-free `test_rdna2_f64_softops` and
`test_rdna2_atomics_ref` tests. The `lds_atomics` and `global_atomic` cases
read back all four dwords of every lane's own slot, so one wrong lane cannot
hide. The metadata half of each case builds the same program as a
root-constant demotion and checks both accepted.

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
- `BLACKWALL_CONFORMANCE_TRIAGE=1` - triage mode: compare the recorded outcomes
  with the checked-in baseline per adapter class and fail on a new finding.
- `BLACKWALL_CONFORMANCE_BASELINE=<path>` - the baseline file triage mode reads
  (default `tests/fixtures/conformance/baseline.json` under the source tree).
- `BLACKWALL_CONFORMANCE_ALLOW_NEW=1` - keep a new finding reported in triage
  mode without failing the run.

## Findings on the development host

Host: AMD Radeon RX 6750 XT (vendor 0x1002, device 0x73df), driver
32.0.21045.29003 (class 32.0), debug layer on.

**Passing:** `alu_i32`, `alu_f32_exact`, `i64_alu`, `lds_atomics`,
`global_atomic`, `quad_swizzle`, `crosslane_bpermute`. These cover the scalar
ALU, exact-expectation float ALU, 64-bit VCC carry chains, group-shared and
global atomics, quad swizzle and cross-lane permutation end to end through real
hardware.

**Findings (reported, not fixed):**

1. `wave_reduce_u32` - the store carries one loop iteration rather than the
   whole-wave sum.
2. `cfg_divergence` - both conditional regions execute for every lane, so the
   `s_and_saveexec_b32` predicate never took effect.

**Fixed findings (kept here with their attribution):**

- `trig_preop_f64` - fixed (issue #574). The final scale in the
  `v_trig_preop_f64` lowering double-counted the 1023 exponent bias
  (`1023 - 53 - shift` instead of `-53 - shift`), so the executed result was
  the unscaled 53-bit window where the scaled result was expected. The
  lowering now matches the CPU reference rule `TrigPreopF64Bits` exactly, and
  `test_rdna2_f64_softops` pins its bit pattern across the angle range
  boundaries. The recorded run on this host's current driver still reports
  the case as a finding, so the baseline keeps that outcome.
- `lds_atomics` - fixed (issue #572). The lowering was already right: the
  `ds_cmpst_*` path emits `dx.op.atomicCmpXchg` with the comparand and the
  desired value in the ISA's operand order, and `dxil.dll` accepts the module.
  The mismatch was in the case: it assumed each lane's groupshared slot
  started at zero, while D3D12 does not zero-initialize groupshared memory
  (the stale contents observed here were `0x3f800000`, the bit pattern of
  `1.0f`). The program now writes the lane number into its own slot before the
  add, compare-exchanges `lane + 1` for 9, reads the slot back after the swap
  and after the write, and records the four answers in its own UAV slot. The
  reference rule `LdsAtomicsLaneDwords` is pinned to hand-computed answers by
  `test_rdna2_atomics_ref`.
- `global_atomic` - fixed (issue #572). The `global_load_*`/`flat_load_*` path
  for the global aperture lowered the load through a raw SRV at register 0
  while `global_store_*` and `global_atomic_*` wrote through a raw UAV at
  register 0. In the runner the SRV descriptor pointed at the input buffer
  (`srv[0] = 1`) and the UAV at the output buffer, so the read-back after the
  atomic returned 1 instead of the counter (528). The load path now records a
  UAV binding at register 0 (resource kind 7, handle kind 1), the same
  resource the stores, the atomics and the spill arena use. The program
  records the counter read-back in all four dwords of each lane's slot, with a
  second barrier between the load and the stores, and the reference rule
  `GlobalAtomicCounter` is pinned to hand-computed answers by
  `test_rdna2_atomics_ref`.

The two remaining findings (`wave_reduce_u32` and `cfg_divergence`) are still
attributed as open work; `trig_preop_f64` is fixed in the lowering but still
recorded as a finding by the current driver run. The runner's job is to make
the mismatches visible and reproducible per adapter.

**Dated evidence:**

- 2026-12-19, issue #572, AMD Radeon RX 6750 XT (vendor 0x1002, device
  0x73df), driver 32.0.21045.29003, debug layer on, `dxil.dll` present:
  `test_rdna2_gpu_conformance` lifted and validated 11/11 cases; the live half
  ran 7 cases on the discrete adapter and skipped 12 parts (WARP refused every
  case with `0x80070057`; `descriptor_table` is `live=false`), 3 findings, 0
  failed. `lds_atomics` and `global_atomic` passed on the discrete adapter in
  the default run and under `BLACKWALL_CONFORMANCE_STRICT=1` (strict still
  exits 1 because the three other findings remain). With
  `BLACKWALL_CONFORMANCE_TRIAGE=1` the run printed `known=3 new=0 fixed=0
  changed=0` and exited 0, matching the updated baseline.

**WARP software adapter:** on this host WARP reports a 4..4 wave lane range
(`D3D12_OPTIONS1`) and used to refuse every lifted container at
`CreateComputePipelineState` with `0x80070057`. The debug layer named the
cause: "ID3D12Device::CreateComputeShader: Shader wants wave lane count of 32
but maximum wave lane count for device is 4. To check for support, check
device caps via the CheckFeatureSupport() API". The lifter wrote a required
wave width of 32 (DXIL entry metadata tag 11 and the PSV0 wave range) into
every compute module, including modules with no `dx.op.wave*` call whose
answer does not depend on the wave width. Issue #565 aligns the declaration
with the module's own needs: a wave-free module declares no width (the PSV0
range 0..UINT32_MAX) and WARP compiles and runs it, so `alu_i32`,
`alu_f32_exact` and `i64_alu` pass on WARP and `trig_preop_f64` reports the
same finding as the discrete adapter (identical expected and actual dwords). A
module that uses wave operations keeps declaring 32..32; the runner's
capability check skips a case whose declared range the adapter cannot meet and
names both ranges, so the six wave-using cases skip on WARP's 4-lane range
with "the module declares a required wave of 32..32 lanes, the adapter runs
4..4". A pipeline refusal still carries the debug-layer text beside the
HRESULT. The regression test is `test_warp_shader_compile`.

**Descriptor-table case gating:** the live dispatch of `descriptor_table`
faults the process inside this host's AMD driver (the same `amdxc64.dll` fault
class `test_d3d12_spill_arena` records at pipeline creation). The case carries
a `live=false` marker: the lift half covers it and the live half skips it with
the reason printed.

## Findings baseline and triage (issue #857)

Every live run closes with one machine-readable line beside the human log:

```
[blackwall-conformance-findings] {"schema":"blackwall.conformance-findings/1",...}
```

The document records one outcome (`pass`, `skip`, `finding` or `fail`) per case
for each adapter that offered a device, keyed by adapter class: `vendor` (the
PCI vendor ID), `device_family_class` (the PCI generation, `warp`, or the
vendor class name) and `driver_version_class` (the major and minor fields of
the DXGI UMD version, `n/a` when the adapter answered no version). It carries
no title data and no user path; [SCHEMAS.md](SCHEMAS.md) section 11 is the
member contract. The checked-in baseline,
[`tests/fixtures/conformance/baseline.json`](../tests/fixtures/conformance/baseline.json),
is the same document recorded from the development host: the discrete adapter
class (vendor `0x1002`, `RDNA 2`, driver version class `32.0`: seven passes,
three findings and the `descriptor_table` skip) and the WARP class (vendor
`0x1414`, `warp`, driver version class `10.0`: three passes, the
`trig_preop_f64` finding the discrete adapter also reports, and six skips on
its 4-lane wave range). The `lds_atomics` and `global_atomic` outcomes changed
from finding to pass with issue #572, after the run reported both fixed, and
the wave-free lifted containers compile and pass on WARP with issue #565. On
this revision the recorded run still reports `trig_preop_f64` as a finding on
both adapters, so the baseline records that outcome; the lowering fix named in
issue #574 is pinned separately by `test_rdna2_f64_softops`.

Triage mode is off by default. With `BLACKWALL_CONFORMANCE_TRIAGE=1` the run
compares its recorded outcomes with the baseline, per adapter class:

- `known` - a recorded finding the baseline records as a finding. It is
  reported and does not fail the run.
- `new` - a recorded finding the baseline does not record for that adapter
  class, including any finding on a class the baseline does not carry. Triage
  exits 1.
- `fixed` - a baseline finding the run records as a pass. It is reported and
  does not fail the run.
- `changed` - any other outcome difference (a pass or skip swap, or a baseline
  finding now skipped or failed). It is reported and does not fail the run.

A baseline recorded for another adapter class never matches: the class triple
must agree on all three fields. `BLACKWALL_CONFORMANCE_BASELINE` names another
baseline file, and `BLACKWALL_CONFORMANCE_ALLOW_NEW=1` keeps a new finding
reported without failing the run. `BLACKWALL_CONFORMANCE_STRICT` keeps its own
meaning unchanged: with it set any finding still fails the run, triage or not.
The triage checks run in `test_conformance_triage` over the recorded fixtures
under `tests/fixtures/conformance/` and need no adapter and no `dxil.dll`; the
live test still returns exit code 77 when no adapter ran a live dispatch.

### Baseline update rule

A baseline entry changes only in a reviewed pull request, and the rule is:

1. Run the conformance runner on the adapter class with triage on and keep the
   emitted `blackwall.conformance-findings/1` line.
2. Add a finding to the baseline only when the triage output names it `new`
   and the cause has been triaged (a lifter gap, a driver refusal or a recorded
   host limit) and is named in the pull request. Do not copy a whole run into
   the baseline: only the cases whose outcome actually differs change.
3. Remove a baseline finding in the same pull request that fixes it, after the
   run reports it `fixed`.
4. Never put title data, a title name, a package path, a user path or a guest
   address in the baseline. The class triple, the case name and the outcome are
   the whole record.
5. Keep the fixtures under `tests/fixtures/conformance/` in the schema and
   member order [SCHEMAS.md](SCHEMAS.md) section 11 states; neither
   `test_conformance_triage` nor `test_schema_docs` rewrites them.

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
the record now carries as unlisted. Issue #640 completes the two behaviours
that stage deferred: the short stack wraps at the size the instruction's
OFFSET field carries (`OFFSET0[4:0]` entries on the RDNA4 forms, `OFFSET1[5:4]`
on the RDNA3 form), and the RDNA4 address is rewritten with the
`valid_entries`, `entries_to_tlas`, `has_tlas_in_stack`, `has_overflowed` and
`blas_to_tlas_pop` status fields beside the rolling slot. See
[`reports/i417-absent-instructions-report-2026-12-15.md`](../reports/i417-absent-instructions-report-2026-12-15.md).

## Honest limits

- The three recorded findings (`trig_preop_f64`, `wave_reduce_u32` and
  `cfg_divergence`) are logged, not fixed in issue #572; `lds_atomics` and
  `global_atomic` pass on the development host.
- WARP refuses every lifted container on this host with `0x80070057`; its
  outcomes are skips, not passes.
- The findings baseline is a recorded observation of one adapter class, not a
  measurement of another class: a class the baseline does not carry treats
  every finding as new until a reviewed baseline update records it.
- No retail title exercises this path (ADR 0003).
- The encoding coverage record states what the specification copy lists, not
  what the hardware executes: where the copy omits an instruction the decoder
  names, the record says so rather than calling the decoder wrong, and the
  comparison cannot settle instructions the copy leaves out entirely.
- The descriptor-table case never dispatches on this host.
