---
id: N7
title: Shader-heap ceiling as a named failure
track: core
stage: 3
status: done
issue: 55
blocked_by: [N1]
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/core/N07-shader-heap-ceiling.md, include/blackwall/gpu/, src/gpu/, include/blackwall/core/config.h]
profile: [Core, GPU, measurement]
adrs: [0002]
---

# N7 - Shader-heap ceiling as a named failure

## What to build

A configured ceiling on the driver shader heap, checked before every compile,
so that running out of shader memory is a refusal with a name, a limit and a
count, not a driver failure the runner cannot explain. N3 translates shaders
and has no budget at all; the first title with enough pipelines would fail
inside the driver, and the runner would only see the device leave.

The ceiling is bytes, set in one place, with a default and a headroom fraction
over the largest shader built so far. A compile that would cross it is refused
as `shader-heap-exhausted`, with the configured limit, the built bytes, the
free bytes and the peak. Shaders already built stay valid, and the title sees a
named refusal instead of a lost device.

One observation of a shipped compatibility layer (level C) is that it treats
the driver's shader-heap ceiling as a named failure rather than a crash. Per
ADR 0002 that is a data point, not a requirement: the setting, the counters
and the refusal name are our own design.

## Scope

**In scope:**
- One ceiling setting, with a default, a floor and a headroom fraction.
- The check at the compile entry point, before any driver call.
- The named refusal `shader-heap-exhausted` with limit, built, free and peak.
- Counters for shaders built, bytes freed and peak bytes, rolled per frame
  where a frame exists.
- A log line per refusal, with the numbers above.
- A test with a synthetic allocator, which proves the refusal and that no
  compile starts after it.

**Out of scope:**
- The shader translator itself. That is E6 and V1.
- The translation cache key. That is V1.
- Measuring the driver's real heap size: the ceiling is ours, not the
  driver's, and the two are deliberately not conflated.
- Any title-specific budget or a per-title shader limit.

## Acceptance criteria

- [x] One place defines the ceiling, with a default and a headroom fraction,
      and a test asserts the default.
- [x] The check runs before the driver call and refuses with
      `shader-heap-exhausted` and the four numbers.
- [x] A refused compile starts nothing: the test asserts that the driver entry
      point was not reached.
- [x] Counters for built, freed and peak bytes are reported, and a log line
      records each refusal.
- [x] A run on the synthetic allocator is recorded in the Outcome, with the
      sampled numbers and the headroom it leaves.
- [x] No title data, asset, offset or capture is read or included.

## Outcome

Implemented and merged in `blackwall-core` (`n/n7-shader-heap-ceiling` -> `main`,
PR #53, merge commit `be2e887`; class B: code behind a switch that is off),
tracked by plan issue #55.

The ceiling: `include/blackwall/gpu/shader_heap.h` defines the numbers once -
`kDefaultShaderHeapLimitBytes` (64 MiB), `kDefaultShaderHeapFloorBytes`
(8 MiB) and `kDefaultShaderHeapHeadroomFraction` (0.125 over the largest shader
built so far) - and `ShaderHeapCeiling::EffectiveLimit` is the only place they
turn into a number. `EmulatorConfig::shader_heap` carries that struct, so a
caller changes the setting instead of writing a second copy of it. The ceiling
is ours, not the driver's: nothing in this stage measures the driver's real
shader heap and the two are not conflated.

The check and the refusal: `ShaderHeap::Admit` runs before the driver is asked
for anything. On a refusal it reserves nothing and moves only the refusal
counter; the refusal line starts with `shader-heap-exhausted` and carries
`limit_bytes`, `built_bytes`, `free_bytes`, `peak_bytes` and `requested_bytes`.
`CompileShader` does not call the driver at all for a refused compile, and a
driver call that fails hands its reservation back, so the budget counts shaders
that exist rather than compiles that were attempted. Counters are all-time and
per frame, and `ShaderHeap::EndFrame` rolls the window.

Wiring: both graphics pipeline paths in `src/shims/d3d12_xs_shim.cpp` go through
`CompileShader`. `CreateGraphicsPipelineState` on the device proxy admits the
stage bytes (`VS/PS/DS/HS/GS`, summed of the stages the description names),
reports a refusal to the title as `E_OUTOFMEMORY` with the ceiling's line, and
gives the bytes back when the pipeline's last reference does.
`D3D12XboxCreateGraphicsPipelineState` admits the translated VS+PS bytes on a
PSO-cache miss, and the pipeline it builds lives in the device's cache, so those
bytes are held for the device's life rather than handed back.

Switch: `EmulatorConfig::enable_shader_heap_ceiling`, whose default is
`kShaderHeapCeilingEnabledByDefault` (`false`), and `--shader-heap-ceiling`
turns it on. The shim is a DLL with its own copy of the core library, so the
switch and the configured limit cross the module boundary in the process
environment - `BLACKWALL_SHADER_HEAP_CEILING` (`"1"`) and
`BLACKWALL_SHADER_HEAP_LIMIT_BYTES` - published by the runner before the package
is opened. The floor and the headroom fraction do not cross; the shim applies
the header's values for both. A value that is absent, empty, zero or not plain
digits leaves the default in place. `tests/test_shader_heap.cpp` asserts the
default in the header and in the configuration, and checks the published pair
against the read pair at a limit that is not the default (48 MiB), so an ignored
limit fails instead of passing by coincidence.

Sampled on the synthetic allocator (`tests/test_shader_heap.cpp`, configured
limit 32 MiB, six programs of 2/3/5/8/6/9 MiB, then one of 1 MiB):

```
[test_shader_heap] refused: shader-heap-exhausted limit_bytes=34734080 built_bytes=34603008 free_bytes=131072 peak_bytes=34603008 requested_bytes=1048576
[test_shader_heap] counters: shaders=7 built=34734080 freed=0 peak=34734080 refusals=2
[test_shader_heap] driver: calls=7 used=34734080 peak=34734080
[test_shader_heap] headroom left at refusal=131072 bytes
```

The limit is 32 MiB + 1.125 MiB, the headroom over the 9 MiB program that was
the largest built. At the refusal itself: **built = 34,603,008 bytes**,
**free = 131,072 bytes**, **peak before it = 34,603,008 bytes**, and
**headroom left = 131,072 bytes (128 KiB)**. The driver calls are the assertion
that the refused compile started nothing, and the test reads them at each step:
**6** after the six programs that were admitted, still **6** across the refusal,
**7** after one more program of 128 KiB is admitted to show the refusal is not
sticky, and still **7** across the second refusal. That is the `calls=7` in the
output above, which is the end of the run - `shaders=7`, `refusals=2`, and after
the last admitted compile `built = peak = 34,734,080 bytes`. The refused request
is never handed to the driver at either refusal.

No title data, asset, offset or capture was read or included.

Local gates: `ctest --test-dir build --output-on-failure` -> 36/36 passed at the
merged head `c53eff1`, built with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`, and the
four CI checks (`build-and-test`, `Gates G1-G3`, `pr-hygiene`,
`xmem-mapping-linux`) were green on that exact head before the squash merge.
`python tools/check_gates.py` passed G1, G2 and G3.

Review: three clean-context review rounds. Round 1 blocked on three false claims
rather than on behaviour - the header said every shader compile went through
`CompileShader` while the exported `D3D12XboxCreateGraphicsPipelineState`
bypassed it, and the configuration said its ceiling values were the ones the run
applied and that the runner read the floor and the headroom, while only the
switch crossed to the shim. All three were closed by wiring that path and
publishing the configured limit, not by softening the wording. CI also failed
once, on the `getenv` deprecation under `/WX` in the new test, fixed by reading
the variable with `_dupenv_s` on Windows. The `main` merge (`c1211e7`, the N6
readiness gate) conflicted in the boot option parsing and was resolved by
keeping both switches. The final round found no blocking issue and merged.

Known gaps, stated rather than implied: compute pipeline creation is not armed;
the XSFunctions graphics path holds its bytes for the device's life; a
configured limit of zero is mapped to the default by the published-value parser
while the shim's floor would have applied 8 MiB; and no title was run, so the
shim path is compiled and its arithmetic tested but not driven by a live device.

Next step: arm `ProxyCreateComputePipelineState` and
`D3D12XboxCreateComputePipelineState` through the same `CompileShader`, then let
V1's translation cache report the bytes of a translated pipeline so the limit can
be sized from a real pipeline set instead of from a default.
