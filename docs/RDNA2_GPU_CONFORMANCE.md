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

## Driver-miscompile shapes (issue #592)

Six small SM 6.6 compute modules exercise known driver compiler miscompile
patterns directly, without going through the RDNA2 lifter. Each one writes a
32-lane tile of 128 dwords to a raw UAV at `u0` space 0, with dword index
`lane * 4 + word`, and has an independent CPU reference over the same tile.
The containers are hand-built from `blackwall::dxil::BitcodeModule` and
`BuildDxbcContainer` in `include/blackwall/gpu/conformance_shapes.h` and
`src/gpu/conformance_shapes.cpp`, and are validated by `dxil.dll` when the host
has it. The device-free check is the `test_conformance_shapes` CTest target
(`win32;cpu`):

```
build\test_conformance_shapes.exe
[test_conformance_shapes] dxil.dll validated 6 of 6 shapes
[test_conformance_shapes] 6 shapes and their CPU references pass
```

When `dxil.dll` is absent the check inspects the containers and prints that the
validator was not found; it never counts an unvalidated shape as validated.

| Shape | Family | What it computes | Miscompile it detects |
|---|---|---|---|
| `driver_fma_contraction` | f32 contraction | `a * a + c` with `a = 1 + m * 2^-23` (`0x3F800000 + m`) and `c = -(round(a * a))` (`0xBF800000 + 2m`); separately rounded multiply and add give `+0.0` on every lane, while a fused multiply-add gives `m^2 * 2^-46` (lane 0 is `0x28800000`) | a compiler that contracts the multiply and add into an FMA |
| `driver_signed_zero` | signed zero | `0.0 - x` and `x + 0.0` over `+0.0`, `-0.0` and ordinary normals (`0x3F800000 + lane` for lanes 2 to 31); the reference keeps IEEE signed zero: both zero lanes give `+0.0` and a normal lane gives `-x` and `x` bit for bit | a fold that rewrites `0.0 - x` to `-x` or `x + 0.0` to `x` and loses the sign of zero |
| `driver_nan_compare` | NaN compare | compares a lane-selected value (`qNaN 0x7FC00000`, `+inf 0x7F800000`, `-1.0 0xBF800000` or `-0.0 0x80000000`) against `+0.0` with ordered-less, unordered, ordered-equal and ordered-not-equal predicates packed into mask bits 0 to 3; the expected masks are `{2, 8, 9, 4}` | a compare lowering that drops the ordered check (for example computing ordered-not-equal as `!oeq`, which sets bit 3 on NaN and turns the mask into `0xA`) |
| `driver_i32_signed_div` | i32 signed divide | `x = lane * 0x9E3779B1 + 0x80000001`, `d = +/-(lane & 7) + 2`, quotient `x / d` and remainder `x - q * d` (lane 0: `q = 0xC0000001`, `r = 0xFFFFFFFF`) | signed division and remainder sign or truncation errors |
| `driver_i64_unsigned_div` | i64 unsigned divide | `x = ((0x80000000 + lane) << 32) | (0xF0000001 + 7 * lane)` and `d = ((lane + 1) << 33) | (0x12345 + lane)`, storing the low dwords of the 64-bit quotient and remainder (lane 0: `0x3FFFDB97` and `0xD96D2B4E`) | 64-bit unsigned division or remainder code generation errors |
| `driver_i64_loop_carry` | i64 loop carry | starts `acc = (lane + 1) + K` with `K = 0x9E3779B97F4A7C15`, runs eight counted iterations of `acc = acc * K + lane` with 64-bit loop-carried phis and an unsigned 64-bit compare, then stores the low and high dwords (lane 0: `0xB7D3F456` and `0x15E57FCB`) | loop-carried 64-bit phi, carry or loop-counter bugs |

The shapes run in both halves of the runner. The lift half builds, inspects and
validates all six before any adapter is used. The live half dispatches each
shape on every adapter that came up, through the same default root signature
and dword-for-dword comparison as the lifted cases, and records its outcome in
the findings summary beside the eleven lifted cases. The shapes add no new
flag to the default run: the strict and triage switches keep their meaning,
and the checked-in baseline records the six shape outcomes.

### Attribution mode

Set `BLACKWALL_CONFORMANCE_ATTRIBUTE=1` to turn on attribution reporting. It
is additive: every shape still runs and its outcome still reaches the findings
summary, and the runner also prints one line per shape run and one summary
line:

```
[blackwall-conformance-attribution] adapter="<adapter name>" shape=<shape> result=pass|finding|skip|fail cpu_ref=matched|mismatched|n/a
[blackwall-conformance-attribution-summary] adapters=<n> shapes=<n> matched=<n> mismatched=<n> skipped=<n> failed=<n>
```

Read the per-shape fields as follows:

- `adapter` is the adapter description the `[adapter]` line names (the
  discrete adapter's name or the WARP description).
- `shape` is one of the six names in the table above.
- `result=pass` means the adapter's 128-dword tile equalled the CPU reference.
- `result=finding` means the tile differed from the CPU reference; the
  `MISMATCH` line on stderr carries the family, the pattern and the first
  differing dwords with their lane and word indexes. This is the shape that
  attributed a driver miscompile on that adapter.
- `result=skip` means the adapter could not run the shape (capability gate or
  pipeline refusal); the skip line names the reason and HRESULT.
- `result=fail` means the container, dispatch, readback or debug layer failed.
- `cpu_ref` is `matched` for a pass, `mismatched` for a finding and `n/a` for
  a skip or a failure.

The summary counts every shape run over every adapter that created a device:
`shapes = adapters * 6`, and `matched + mismatched + skipped + failed = shapes`.
With the switch unset the attribution lines are not printed and the default
output and exit rules are unchanged.

On the development host (`AMD Radeon RX 6750 XT` and WARP) the attribution run
reports `adapters=2 shapes=12 matched=4 mismatched=2 skipped=6 failed=0`:
`driver_fma_contraction`, `driver_i32_signed_div`, `driver_i64_unsigned_div`
and `driver_i64_loop_carry` match the CPU reference on the discrete adapter;
`driver_signed_zero` (the driver returns `-0.0` for `0.0 - +0.0` and for
`-0.0 + 0.0`) and `driver_nan_compare` (the driver sets the ordered-not-equal
bit on a NaN comparison, giving mask `0xA` where `0x2` is expected) are
findings; WARP skips all six shapes on its 4-lane wave range, the same
capability skip the wave-using lifted cases take on this host.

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
- `BLACKWALL_CONFORMANCE_RECORD_BASELINE=<path>` - record-baseline mode:
  write the recorded findings document in baseline shape keyed by adapter
  class to the path, printing the diff against an existing baseline first.
- `BLACKWALL_CONFORMANCE_RECORD_OVERWRITE=1` - let record-baseline mode
  replace an existing baseline; without it an existing target is refused with
  a named error.
- `BLACKWALL_CONFORMANCE_ATTRIBUTE=1` - attribution mode: print one
  `[blackwall-conformance-attribution]` line per shape run and the
  `[blackwall-conformance-attribution-summary]` totals; the shapes still run
  and still record their outcomes when this switch is unset.

## CI triage

CI runs conformance triage of the conformance runner against the checked-in
baseline on every push and pull request. The shared Windows runner
(`build-and-test` in `.github/workflows/ci.yml`) runs `ctest --test-dir build -R test_rdna2_gpu_conformance -V --output-on-failure`
with `BLACKWALL_CONFORMANCE_TRIAGE=1` and
`BLACKWALL_CONFORMANCE_BASELINE=${{ github.workspace }}/tests/fixtures/conformance/baseline.json`,
captures the `[blackwall-conformance-findings]` line to `conformance-findings.json`
and uploads it as the `conformance-findings` artifact. The `-V` flag makes CTest
print the test's stdout even when it passes, so the findings line reaches the log;
CTest prefixes every verbose output line with the test number (`213: `), so the
step captures it with `sed -n 's/^.*\[blackwall-conformance-findings\] //p'`,
which strips that prefix before the marker. Triage exits non-zero on
a new finding; `BLACKWALL_CONFORMANCE_ALLOW_NEW` is not set in CI. The live
half's whole-test and partial skip lines are left intact, so the CTest skip
budget still matches `EXPECTED_SKIPS`.

The shared runner's conformance triage keeps `EXPECTED_SKIPS` intact; CI runs
conformance triage on the shared runner and keeps discrete-adapter triage
manual: `live-gpu-windows` runs the same triage on the real discrete adapter
only when a maintainer dispatches it (`workflow_dispatch` with
`live_gpu_windows=true`), and uploads its findings with the
`live-gpu-windows-evidence` artifact.

## Findings on the development host

Host: AMD Radeon RX 6750 XT (vendor 0x1002, device 0x73df), driver
32.0.21045.29003 (class 32.0), debug layer on.

**Passing:** `alu_i32`, `alu_f32_exact`, `i64_alu`, `lds_atomics`,
`global_atomic`, `quad_swizzle`, `crosslane_bpermute`, `wave_reduce_u32` and
`cfg_divergence`. These cover the scalar ALU, exact-expectation float ALU,
64-bit VCC carry chains, group-shared and global atomics, quad swizzle,
cross-lane permutation, the whole-wave reduction loop and the exec-guarded
regions end to end through real hardware.

**Findings (reported, not fixed):** in addition to the five lifted findings
below, attribution mode records two shape findings on this host:
`driver_signed_zero` and `driver_nan_compare` (see the shape section above).
The remaining four shapes match their CPU references.


1. `trig_preop_f64` - lowering fixed (issue #574). The final scale in the
   `v_trig_preop_f64` lowering double-counted the 1023 exponent bias
   (`1023 - 53 - shift` instead of `-53 - shift`), so the executed result was
   the unscaled 53-bit window where the scaled result was expected. The
   lowering now matches the CPU reference rule `TrigPreopF64Bits` exactly, and
   `test_rdna2_f64_softops` pins its bit pattern across the angle range
   boundaries. The recorded run on this host still reports the case as a
   finding, so the attribution stays open until the executed value matches the
   reference; the baseline keeps it as a finding.

**Fixed findings (kept here with their attribution):**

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

**Fixed for `wave_reduce_u32` and `cfg_divergence` (issue #573, 2026-12-19).**
The attribution is the runner's own programs and the mask walk, not a driver
miscompile. `wave_reduce_u32` stored one loop iteration instead of the
whole-wave sum and `cfg_divergence` ran both regions for every lane for three
separate reasons:

1. **The branch binder dropped the opcode.** `BindBranch` in
   `tests/test_rdna2_gpu_conformance.cpp` rewrote the whole SOPP placeholder
   word with the branch delta alone, which zeroed the opcode field (bits
   16..22). Every branch in the two programs decoded as `s_nop` (SOPP opcode
   0), so the reduction loop and the two `s_cbranch_execz` guards did not exist
   in the IR at all: the program ran straight through, which is the shape the
   first recorded run reported. The binder now carries the opcode
   (`BranchSite`), the way the BDD test's own `bind` always did.
2. **The mask walk saved a compare's VCC as a copy of EXEC.**
   `StructuriseMasks` (`src/gpu/rdna2_wave.cpp`) records a scalar destination
   written by an instruction that reads EXEC as a saved copy of the mask. Every
   `v_cmp_*` reads EXEC and writes VCC, so the compare's own result was stored
   as the whole-wave mask; `s_and_saveexec_b32 s6, vcc` then read that saved
   entry back, the mask after it was proved to be the full wave, and the
   `s_cbranch_execz` that guards a region was proved away (two branches proved,
   the second region derived empty). Only a general scalar register is a mask
   copy destination now, and a VCC operand names the compare's own term in both
   its scalar and its special-operand spelling.
3. **The collapsed reduction never gave up its back edge.** The lifter looked
   the recovered reduction up with `ReductionOfHeader(b)`, which is null in the
   latch block, so the header emitted `dx.op.waveActiveOp` while the latch kept
   its conditional back edge. The loop still ran all 32 iterations and the exit
   phi carried the intrinsic of the last iteration's accumulator (the observed
   value was `0xfffffdf0`, the negated sum, not the sum). The lookup now names
   the reduction by the block (`ReductionOfBlock`), the latch's back edge is
   the constant false, and `LiftReport::wave_reduction_back_edges_elided`
   reports the elided edges.

Two more defects in the `cfg_divergence` case were found while pinning it:
the reference computed its threshold from a constant of 16 while the program
loaded the constant buffer's first word (7), and an unconditional `s_branch`
after the first region jumped over the second, so under the console's uniform
EXEC branch the second region was reachable only when the first region's mask
was empty and the wave's other lanes were never written. The reference now
reads the same word the program reads, and the program is the standard pair of
EXEC-guarded regions: `s_and_saveexec_b32 s6, vcc`, the low-marker region for
lanes 0..6, then `s_andn2_b32 exec, s6, vcc` and the high-marker region for
lanes 7..31. Seven splits the wave inside a quad (lanes 4 to 7).

**Merged state.** On the merged tree over `main` at 01ec4096 the issue #572
and issue #592 changes are in, so the discrete adapter records thirteen passes,
three findings (`trig_preop_f64`, `driver_signed_zero` and `driver_nan_compare`)
and the `descriptor_table` skip over the 17 cases, with the WARP class all
skips; the checked-in baseline pins those outcomes and the three recorded-run
fixtures carry the eleven lifted cases with `wave_reduce_u32` and
`cfg_divergence` as passes. Triage over the eleven lifted cases reports
`known=1 new=0 fixed=0 changed=0` and the baseline against itself reports three
known findings. The runner's job is to make the mismatches visible and
reproducible per adapter.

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
- 2026-12-19, issue #573, Radeon RX 6750 XT (vendor 0x1002, device 0x73df),
  driver 32.0.21045.29003, debug layer on, local Release build with
  `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` (branch before issue #572 merged):
  - `BLACKWALL_CONFORMANCE_STRICT=1`: `wave_reduce_u32` and `cfg_divergence`
    report `[pass]` on the discrete adapter; the run exits 1 on the then
    remaining findings (`trig_preop_f64`, `lds_atomics`, `global_atomic`), none
    of them a regression of this fix.
  - `BLACKWALL_CONFORMANCE_TRIAGE=1` against the updated baseline (branch
    before issue #572 merged): `known=3 new=0 fixed=0 changed=0`, exit 0.
  - The lift half is device-free and pins one collapsed whole-wave reduction
    and one elided back edge across the 11 cases (`lift_reductions == 1`,
    `lift_reduction_back_edges == 1`).
  - `PinLiftRules` (device-free, before any adapter opens) pins the wave
    reduction rule at the 32-lane wave width (`RecoverWaveReductions` names one
    `kWholeWave` unsigned sum on V0 whose carried value is the header phi's
    entry value and whose result is the exit phi's; the reference sum is 528,
    0x210) and the saveexec active-lane masks against the software RDNA2
    oracle: threshold 7 leaves the first region mask `0x0000007F` (lanes 0..6)
    and the second `0xFFFFFF80` (lanes 7..31), while `StructuriseMasks` leaves
    every region symbolic and proves no branch.
  - `tests/test_rdna2_bdd_wave.cpp` pins the elided back edge for a whole-wave
    reduction (`wave_reduction_back_edges_elided == 1`) and zero for the
    published-accumulator scan control; `tests/test_rdna2_alu_parity.cpp`
    passes.
  - `dxil.dll` accepts every lifted case (lift half: 11 cases lifted and
    validated).

**WARP software adapter:** on this host WARP reports a 4..4 wave lane range
(`D3D12_OPTIONS1`) and used to refuse every lifted container at
`CreateComputePipelineState` with `0x80070057`. The debug layer named the
cause: "ID3D12Device::CreateComputeShader: Shader wants wave lane count of 32
but maximum wave lane count for device is 4. To check for support, check
device caps via the CheckFeatureSupport() API". The lifter previously wrote a
required wave width of 32 (DXIL entry metadata tag 11 and the PSV0 wave range)
into every compute module, including modules with no `dx.op.wave*` call whose
answer does not depend on the wave width. Issue #565 aligns the declaration
with the module's own needs: a wave-free module declares no width (the PSV0
range 0..UINT32_MAX) and WARP compiles and runs it, so `alu_i32`,
`alu_f32_exact` and `i64_alu` pass on WARP and `trig_preop_f64` reports the
same finding as the discrete adapter (identical expected and actual dwords). A
module that uses wave operations keeps declaring 32..32; the runner's
capability check skips a case whose declared range the adapter cannot meet and
names both ranges, so the six wave-using cases and the six driver-miscompile
shapes skip on WARP's 4-lane range with "the module declares a required wave
of 32..32 lanes, the adapter runs 4..4", and `descriptor_table` skips on its
`live=false` marker. A pipeline refusal still carries the debug-layer text
beside the HRESULT. The regression test is `test_warp_shader_compile`.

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
class (vendor `0x1002`, `RDNA 2`, driver version class `32.0`: thirteen passes,
three findings and the `descriptor_table` skip over the eleven lifted cases and
the six driver-miscompile shapes) and the WARP class (vendor `0x1414`, `warp`,
driver version class `10.0`: three passes, the `trig_preop_f64` finding the
discrete adapter also reports, and thirteen skips, the six wave-using cases,
`descriptor_table` and the six driver-miscompile shapes). The `lds_atomics` and
`global_atomic` outcomes changed from finding to pass with issue #572, and
`wave_reduce_u32` and `cfg_divergence` changed from finding to pass with issue
#573, leaving `trig_preop_f64` as the one remaining lifted finding on the
discrete adapter, and the wave-free lifted containers compile and pass on WARP
with issue #565. On this revision the recorded run still reports
`trig_preop_f64` as a finding on both adapters, so the baseline records that
outcome; the lowering fix named in issue #574 is pinned separately by
`test_rdna2_f64_softops`. The six shape outcomes record `driver_signed_zero`
and `driver_nan_compare` as findings on the discrete adapter and the other
four shapes as passes, so the baseline records three findings on the discrete
class and one on WARP in total (`trig_preop_f64` on both, `driver_signed_zero`
and `driver_nan_compare` on the discrete class); a shape outcome changes
through the same baseline update rule below. The three recorded-run fixtures
under `tests/fixtures/conformance/` carry the eleven lifted cases with
`wave_reduce_u32` and `cfg_divergence` as passes, and the counts in
`tests/test_conformance_triage.cpp` match (`known=1` for the recorded lifted
run and `known=4` for the baseline against itself).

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

### Record-baseline mode

`BLACKWALL_CONFORMANCE_RECORD_BASELINE=<path>` writes the run's recorded
findings document in the checked-in baseline shape, keyed by adapter class, to
the named path. The mode prints one `[blackwall-conformance-baseline-diff]`
line per outcome that differs from an existing baseline at that path, and
`[blackwall-conformance-record-baseline] wrote <path>` once the file is
written; the live exit rules are unchanged. An existing target is refused with
a named error unless `BLACKWALL_CONFORMANCE_RECORD_OVERWRITE=1` is set, and a
target that exists but cannot be read or parsed is refused with a named error
and left untouched. The mode writes the whole recorded document; whether a
changed outcome belongs in the reviewed baseline is still the rule above, so
review the printed diff before committing the file. `test_conformance_triage`
covers the writer and its refusals device-free over the recorded fixtures.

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

- `trig_preop_f64` is the one remaining recorded lifted finding on the
  development host: the issue #574 lowering fix is on this tree and pinned by
  `test_rdna2_f64_softops`, but the recorded run still reports the case as a
  finding, so the attribution stays open. `lds_atomics` and `global_atomic`
  pass after issue #572, and `wave_reduce_u32` and `cfg_divergence` pass after
  issue #573; the six driver-miscompile shapes added with issue #592 record
  `driver_signed_zero` and `driver_nan_compare` as findings and the other four
  as passes; the discrete adapter records thirteen passes, three findings and
  the `descriptor_table` skip.
- WARP's 4-lane wave range still skips the six wave-using cases and the six
  driver-miscompile shapes (thirteen of seventeen cases including
  `descriptor_table`); its three wave-free lifted cases pass and
  `trig_preop_f64` stays a recorded finding, not a pass.
- The findings baseline is a recorded observation of one adapter class, not a
  measurement of another class: a class the baseline does not carry treats
  every finding as new until a reviewed baseline update records it.
- No retail title exercises this path (ADR 0003).
- The encoding coverage record states what the specification copy lists, not
  what the hardware executes: where the copy omits an instruction the decoder
  names, the record says so rather than calling the decoder wrong, and the
  comparison cannot settle instructions the copy leaves out entirely.
- The descriptor-table case never dispatches on this host.
