# Issue #772: bind the table-indirection metadata buffer at the root parameter the plan names

**Issue:** #772
**Branch:** `n/descriptors-bind-the-table-indirection` off `origin/main`
**Date:** 2026-12-19
**PR class:** B (named switch defaulting off)

## Result in one line

When a bindless table is bound and `BLACKWALL_TABLE_INDIRECTION_METADATA=1` is
set, the runner asks `PlanTableIndirection` for the table's alignment shift and
stride, writes the plan's words into a small upload buffer and publishes that
buffer at the host root parameter the plan names; with the switch off or no
bindless table nothing changes.

## 1. The plan names the root parameter

`PlanTableIndirection` (`include/blackwall/gpu/d3d12x_translate.h`,
`src/gpu/d3d12x_translate.cpp`) takes a new optional `console_parameters` count
and sets `TableIndirectionPlan::root_parameter` to that count: the host slot one
past the console signature's own parameters, so no console parameter index
moves. `EncodeTableIndirectionMetadata` writes the plan's words in slot order,
three words per slot: alignment shift, stride and acceleration-structure marker
(1 when set, 0 when clear). A refused plan encodes to no words. The existing
two-argument call sites and their tests are unchanged.

The metadata buffer is declared at `t253` register space 0
(`kTableIndirectionMetadataRegister` and
`kTableIndirectionMetadataRegisterSpace`), the register the alignment shift is
named for.

## 2. The switch and the bind site

New class B switch `BLACKWALL_TABLE_INDIRECTION_METADATA` (exact `1`, off by
default, read at use). It has a row in `docs/ENV_SWITCHES.md`,
`src/runtime/settings_catalog.cpp`, `WarmEnvSwitchClassifications`
(runtime-only) and `tests/test_settings_catalog.cpp`.

`src/shims/d3d12_xs_shim.cpp`:

- `D3D12XboxCreateBindlessRootSignature`: with the switch armed, a signature
  that names at least one table and whose host 64-DWORD cost leaves room for two
  more DWORDs appends an SRV root descriptor at `t253` space 0 after the
  console's own parameters. The parameter index is kept on the root signature
  entry (`table_indirection_param_idx`, `-1` otherwise). Signatures built with
  the switch off and signatures with no table get no extra parameter.
- `D3D12XboxSetRootTable`: with the switch armed, the bind asks
  `PlanTableIndirection(num_descriptors, heap.increment, remap.size())` for the
  table's metadata (the stride is the heap's own host descriptor increment),
  checks that the plan's named root parameter is the signature's reserved one,
  writes `EncodeTableIndirectionMetadata` words into an upload buffer (width
  rounded to 256 bytes), stores the buffer and GPU address on the binding, and
  counts `D3D12XBOX_ROOT_BINDING_STATS::TableMetadataBound`. A plan, slot,
  device or allocation refusal counts `TableMetadataRefused`. A rebind and a
  root signature destruction release the previous buffer. With the switch off
  no plan is asked, no buffer is made or bound and both counters stay zero.
- `ApplyRootBindings`: when a bound table is applied, the binding's metadata
  buffer is published at the metadata root parameter with
  `SetComputeRootShaderResourceView` or `SetGraphicsRootShaderResourceView`
  before the draw or dispatch. A signature built with the switch off has no
  metadata parameter and publishes nothing.

The slice is kept to signature creation, the table bind and the root binding
publish. It does not reorder or reshape the root parameter remap, so it is
written to coordinate with the open vtable-holes change on the root parameter
map.

## 3. Files changed

- `include/blackwall/gpu/d3d12x_translate.h`, `src/gpu/d3d12x_translate.cpp`
- `include/blackwall/gpu/d3d12_xs_abi.h` (`TableMetadataBound`,
  `TableMetadataRefused` appended to `D3D12XBOX_ROOT_BINDING_STATS`)
- `src/shims/d3d12_xs_shim.cpp`
- `src/runtime/settings_catalog.cpp`, `src/gpu/warm_manifest.cpp`
- `docs/ENV_SWITCHES.md`, `docs/AAA_READINESS.md`, `docs/TIER3_PROGRESS.md`,
  `docs/HANDOFF.md`
- `tests/test_d3d12x_translate.cpp`, `tests/test_d3d12_bindless_root_sig.cpp`,
  `tests/test_settings_catalog.cpp`
- `reports/issue-772-descriptors-bind-the-table-indirection-report-2026-12-19.md`

## 4. Tests and figures

No CTest target added: the tree stays at 223/223 Windows CTest targets and 231
managed targets (223 `win32`, 8 `linux-safe`, 60 `cpu`, 171 `gpu`, 9 `vulkan`).

- `test_d3d12x_translate` (device-free): the existing plan tests stay green and
  now also check that the plan names the root parameter after the console's
  parameters, the three-word encoding per slot, the acceleration-structure marker
  word, and that a refused plan encodes to no words.
- `test_d3d12_bindless_root_sig` (live on WARP):
  - switch off: a bindless table binds as before, `TablesBound=1`,
    `TableMetadataBound=0`, `TableMetadataRefused=0`;
  - switch armed: the signature carries the metadata parameter, the table bind
    writes the plan's words (`TableMetadataBound=1`), and a compute shader
    reading the metadata through `t253` returns the plan's alignment shift and
    stride for every slot;
  - a second table bind replaces the buffer (`TableMetadataBound=2`) and the
    dispatch reads the plan's values again;
  - the same shader compiled at cs_5_1 (DXBC) and at cs_6_6 through DXC; the
    DXIL module is judged by `dxil.dll` when available (it was available and
    passed on this host) and its cs_6_6 compute state dispatches and returns the
    same words;
  - a signature with no table gets no metadata parameter and dispatches
    unchanged while the switch is armed (counters stay at
    `TableMetadataBound=2`, `TableMetadataRefused=0`);
  - a table bound to a signature built with the switch off after the switch is
    later armed is refused the metadata bind and counted
    (`TableMetadataRefused=1`), with no metadata slot bound.

Local verification on this host (Release MSVC x64 + Ninja with
`-DBLACKWALL_WARNINGS_AS_ERRORS=ON`, `BLACKWALL_PREFER_WARP=1`):

- full build clean;
- `ctest --test-dir build --output-on-failure`: 223/223 passed, 0 failed, the
  two known skips `test_bcpack_gpu` and `test_d3d12_pipeline_library`;
- `python tools/check_test_labels.py`: PASS (231 managed targets);
- `python tools/generate_status.py --check`: up to date;
- `python tools/check_gates.py G1 G2 G3 G4 G5 G6 G7`: all PASS;
- `python -m pytest tests/test_tools_gates.py -q`: 70 passed;
- `git diff --check` clean, zero U+2014 in added lines.

## 5. Honest gaps

- The metadata buffer is 12 bytes per table slot, so a very large bindless table
  costs a matching upload buffer while the switch is armed.
- The host signature's metadata parameter sits at `t253` space 0, so a console
  table window that itself reaches `t253` would overlap it.
- When a signature binds more than one table, the single metadata root parameter
  carries the most recently applied table's words.
- No retail title was run; the evidence is the device-free plan test and the
  live WARP test above.
