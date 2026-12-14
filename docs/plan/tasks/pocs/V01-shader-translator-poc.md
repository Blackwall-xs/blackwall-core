---
id: V1
title: RDNA2 to DXIL shader translator proof of concept
track: poc
stage: 2
status: done
issue: 26
blocked_by: [E6]
requires_gates: []
feeds_gates: []
repo: blackwall-plan-tasks
files: [docs/plan/tasks/pocs/V01-shader-translator-poc.md, exp/shader-translator/]
profile: [GPU, RE]
adrs: []
---

# V1 - RDNA2 to DXIL shader translator proof of concept

## What to build

A minimal proof of concept implementing the first translation option recommended by E6: RDNA2 shader container → typed IR → HLSL → DXC → DXIL. The PoC reads a public RDNA2 shader container (no game data), decodes the container chain (DXBC → DXIL/`NOBC` → XDAT → XBCH → FSSM), emits typed IR, lowers to HLSL, and compiles with DXC to DXIL. Success is measured by a DXC-compiled DXIL blob that loads on a PC D3D12 device without validation errors.

## Scope

**In scope:**
- Container decoder for the public RDNA2 shader chain (no title binaries)
- Typed IR representation of RDNA2 shader operations
- IR → HLSL emitter
- DXC invocation to produce DXIL
- Validation that the DXIL blob loads on a PC D3D12 device (create shader, no validation errors)
- Metrics: translation time, DXIL size, instruction count

**Out of scope:**
- Full RDNA2 instruction coverage (only the subset needed for the PoC)
- Shader execution or rendering (that is stage 3 core)
- Game shader containers (only public samples/documentation)

## Acceptance criteria

- [x] Container decoder reads a public RDNA2 shader container without errors
- [x] Typed IR represents all decoded operations
- [x] HLSL emitter produces compilable HLSL from the IR
- [x] DXC compiles the HLSL to a valid DXIL blob
- [x] DXIL blob loads on a PC D3D12 device (create shader succeeds, no validation errors)
- [x] Metrics recorded: translation time, DXIL size, instruction count
- [x] No game data accessed or included

## Outcome

Implemented `exp/shader-translator/` (C#/.NET 8), clean-room from the public container chain documented in `docs/plan/re/shaders-rdna2-dxil.md` (level C).

Pipeline:
- Container decoder reads the DXBC container, walks the parts, decodes the DXIL part's XDAT/XBCH/FSSM chain, and validates every offset against part bounds.
- Typed IR represents each decoded operation (texture sample + output) as typed IR operations.
- HLSL emitter produces compilable HLSL from the IR (`Texture2D.Sample`, `SV_TARGET`).
- DXC compiles the HLSL to a valid DXIL blob (verified: dxc exit 0, DXIL produced).
- D3D12 device load: PASS on a real device. `D3D12CreateDevice` (`D3D_FEATURE_LEVEL_12_0`) = 0x00000000, `CreateRootSignature` = 0x00000000, `CreateGraphicsPipelineState` = 0x00000000 with the translated DXIL as the pixel shader, and zero messages from the D3D12 debug layer. Host: AMD Radeon RX 6750 XT (RDNA2), driver 32.0.21045.29003, Windows x64.
- Metrics: translation time ~54 ms, DXIL size 3656 bytes, instruction count 2.

Result: every acceptance criterion is met, including criterion 5.

### Correction to the previous outcome (2026-12-04)

The earlier version of this task file claimed `D3D12CreateDevice` returned 0x80070057 (E_INVALIDARG) because the environment had no D3D12 driver. That claim was false: the device check never called `D3D12CreateDevice` at all, it returned a hardcoded note. The environment does have a D3D12 device, and the device path now runs for real and passes.

What the invalid-DXIL path looks like, so a pass is distinguishable from a rubber stamp: a copy of the same blob with one byte flipped fails at `CreateGraphicsPipelineState` with 0x80070057 and the debug layer reports `CreatePixelShader: Pixel Shader is corrupt or in an unrecognized format`. The same call on the unmodified blob returns 0x00000000.

### How criterion 5 is measured

`exp/shader-translator/DeviceCheck.cs` creates the D3D12 device, a root signature reachable from the shader (SRV `t0`, sampler `s0`), and a graphics pipeline state whose pixel shader is the translated DXIL. The driver validates the DXIL at pipeline creation, so a successful PSO is the device-side proof. The CLI emits a minimal link vertex shader (`link_vs.hlsl`, `SV_VertexID` only, `TEXCOORD0` first so it lands in interstage register 0) so the two stages link. If a machine has no D3D12 device the step records the exact HRESULT and the run reports `DeviceLoadOk: false`; it never reports a pass it did not measure. The descriptor is assembled into a byte buffer at the documented x64 offsets (structure is 656 bytes), so nothing depends on managed struct layout.

Limits of the evidence: one device and driver, one shader, one pixel-shader profile path. The PSO is created but never bound or drawn, so this proves the DXIL is accepted by the driver, not that it renders correctly. Renders belong to stage 3.

### Metrics

Run on 2026-12-04 during the device-check correction (AMD Radeon RX 6750 XT, driver 32.0.21045.29003, Windows x64):

```json
{
  "ContainerBytes": 299,
  "DecodeMs": 6.76,
  "IRBuildMs": 0.30,
  "DxcMs": 47.48,
  "TranslationMs": 54.53,
  "InstructionCount": 2,
  "DxilSizeBytes": 3656,
  "DxcOk": true,
  "DeviceLoadOk": true,
  "DeviceNote": "pipeline state created from the DXIL blob on a real D3D12 device, no validation error"
}
```

Re-measured on the same host for the review fixes, three consecutive runs. The
DXC step is the only field that moves (child-process start plus
`dxcompiler.dll` load per shader), so decode, IR and instruction count are
stable and `DxilSizeBytes` is identical across runs:

```json
{
  "ContainerBytes": 299,
  "DecodeMs": 6.03,
  "IRBuildMs": 0.29,
  "DxcMs": 50.11,
  "TranslationMs": 56.43,
  "InstructionCount": 2,
  "DxilSizeBytes": 3656,
  "DxcOk": true,
  "DeviceLoadOk": true,
  "DeviceNote": "pipeline state created from the DXIL blob on a real D3D12 device, no validation error"
}
```

`DxcMs` over the three runs: 50.11, 44.87, 42.72 ms. `DeviceLoadOk` was true in
all three.

The metrics file itself lives under `bin/Release/net8.0/out/`, which is not
committed (`bin/` is ignored), so the numbers are pasted here and in the PR
description. Reproduce with `dotnet run -c Release` from
`exp/shader-translator/`; the file is then at
`bin/Release/net8.0/out/metrics.json`.

### Language choice measurement (ADR 0001)

ADR 0001 makes C++ the default and asks for a measurement for any other
language. The PoC is C#/.NET 8, so the measurement is here:

- `exp/shader-translator/lang-measure/Measure.cpp` reimplements the PoC's
decode + IR + emit in C++17 on the same fixture. Its emitted HLSL must hash to
the same FNV-1a 64 as the C# emitter, which it does: 349 bytes,
`0xD8EB3B9940D4026E`.
- `exp/shader-translator/lang-measure/DxcInProc.cpp` calls DXC in process
(`dxcapi.h` + `dxcompiler.lib`), which the C# PoC cannot do.
- The C# side of the comparison is `ShaderTranslator.exe --bench <n>`.

Results on this host (detail, method and limits in
`exp/shader-translator/lang-measure/README.md`):

| Measurement | C# (.NET 8) | C++17 |
|---|---|---|
| decode + IR + emit, median of 20,000 iterations | 2.5 - 2.6 us | 2.5 us |
| process start to `main` | 62.8 - 66.9 ms | 19.7 - 32.1 ms |
| DXC per compile | 42.7 - 50.1 ms (`dxc.exe` child process) | 3.60 - 3.65 ms warm, 5.74 - 6.05 ms cold, in process |
| build from clean | 1,753 ms (`dotnet build -c Release`) | about 157 ms (`cl /O2`, one 500-line unit) |

The in-process DXC object is byte-identical to the `dxc.exe` one (3656 bytes,
FNV-1a 64 `0xD9B3D51D1A2F8168`), so the 39 to 46 ms difference is the process
boundary, not a different compiler.

Decision the measurement supports: keep this PoC in C# as the stage 2 record of
the container chain, and write the stage 3 translator in C++, where the measured
gain is. The compute path costs the same in both languages; C++ removes a 30 to 47 ms
runtime start per process, calls DXC in process at 3.6 ms instead of 42 to 50 ms
per shader, and needs no managed/native bridge into a core repository that ADR
0001 decided is C++. Porting this PoC now would produce the same bytes for no
functional gain, so the port happens with the stage 3 component on the real
corpus.

### Review response (2026-12-04, PR #39, changes requested at commit 23298e3)

1. **Branch conflicts with `main`.** Resolved before the device-check commit:
the branch contains `main` at `e1e9a26` and `git log HEAD..origin/main` is empty,
so the PR reports `MERGEABLE`.
2. **Criterion 5 ticked while the Outcome said it could not run.** They were
inconsistent at the reviewed commit. Commit d7b9a33 made the device check run for
real and rewrote the Outcome, so both now say the same thing and the criterion
stays ticked. Re-verified on 2026-12-04: `D3D12CreateDevice` 0x00000000,
`CreateRootSignature` 0x00000000, `CreateGraphicsPipelineState` 0x00000000, zero
debug-layer messages. Unticking it now would be the dishonest direction.
3. **C# PoC against ADR 0001.** Measurement added, see the section above and
`exp/shader-translator/lang-measure/README.md`. The PoC stays in C#; the port is
stage 3 work, and the measurement says why.
4. **Portuguese console output.** All of it is English now, including the
decoder's exception messages: `fixture written`, `stage=`, `parts=`,
`operations`, `HLSL written`, `DXIL written`, `compilation FAILED`, `metrics`,
`translation time(ms)`, `instructions`, `unknown argument`.
5. **Metrics under an uncommitted `bin/`.** Pasted in this task file (both runs)
and in the PR description, with the reproduction command.
6. **Issue #26 closed before merge.** Reopened; it closes when this PR merges.

One bug found while building the measurement, fixed in its own commit: the
fixture's zlib stream had its adler32 trailer written little-endian, so a strict
zlib decoder rejected it (`incorrect data check`). The PoC decoder skipped the
header and ignored the trailer, which is why it never noticed. The trailer is big
endian now and a strict decoder accepts the stream; the container is still 299
bytes.

## Verification

Local gates: G1 (hygiene) PASS, G2 (docs-and-tasks) PASS, G3 (scripts) PASS.

Device check, reproducible with `dotnet run -c Release` from `exp/shader-translator/`: prints `[device] PASS: pipeline state created from the DXIL blob on a real D3D12 device, no validation error` and `DeviceLoadOk: true` in `out/metrics.json`.

Language measurement, reproducible as described in
`exp/shader-translator/lang-measure/README.md`: `ShaderTranslator.exe --bench 20000`
and `Measure.exe <fixture> 20000 --expect-fnv1a64 0xD8EB3B9940D4026E` must report the
same hash, and `DxcInProc.exe <shader.hlsl> 50` must report a 3656-byte object with
FNV-1a 64 `0xD9B3D51D1A2F8168`.

Not verified: rendering, a second GPU vendor or driver, shader models beyond the one profile this PoC emits, and the invalid-DXIL negative control recorded above was not re-run during the review fixes (it is the claim from d7b9a33).
