# Blackwall — Living Progress & Agent Handoff

Updated: 2026-12-17

> **Snapshot, not live state.** The commit, PR numbers and percentages below
> are what the tree looked like at this update. Check `origin/main`, its CI run
> and [`../README.md`](../README.md) for the current state before relying on
> any of them. CTest baseline: **195/195** on branch `n/unsupported-opcode-runtime-policy` merged with `main` at `df1b69f` (`main` at `df1b69f` registers 194 CTest targets: the merged PR #599 (issue #566) adds `test_xgamesave_persistence`, the merged PR #598 (issue #584) adds `test_warm_cache_coverage`, the merged PR #604 (issue #579) adds `test_guest_cpu_topology`, the merged PR #603 (issue #562) adds `test_playability_verifier`, the merged PR #610 adds `test_settings_catalog`, the merged PR #596 (issue #567) extends `test_bench_targets` without adding a target, and the merged PRs #594, #597 (issue #589), #600 (issue #591) and #608 (issue #606) add no CTest target; this branch adds `test_i564_unsupported_opcode_policy`, for 195 targets registered; the whole set passes with `BLACKWALL_PREFER_WARP=1`, and without WARP the known `test_d3d12_spill_arena` driver fault is the one failure on this host, 194/195).
> `test_d3d12_spill_arena`, which fails on `origin/main` too; **91/91** on `origin/main`'s branch `n/f37-xvd-hashtree-and-mutable-blocks`,
> **90/90** on the merge of `origin/main` `7e5c4dc`, and **89/89** on the merge of `origin/main`
> `67c1082` plus the N12 `test_boot_trace` (Release MSVC 14.44 + Ninja,
> `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`, measured 2026-12-09 — the M3 Stage 4
> targets from PR #129, the N11 `test_crash_report` from PR #133 and the N12
> start-up trace all included); `origin/main` alone reported **88/88** on
> `67c1082`, **86/86** on `4c0e9b6` and **64/64** on `1045832` before those
> landed.
>
> **Nothing here is a claim that a title runs.** No commercial title boots,
> draws and stays playable on this runner today and no build is published —
> [ADR 0003](plan/adr/0003-native-runner-no-published-build.md). The shims below are exercised
> by the synthetic packages built from source in this tree.
>
> **Out of scope, per ADR 0003.** Retail XVC/XVD key and licence acquisition,
> and live Xbox Live sign-in, matchmaking and WinRT activation factories, are
> labelled out of scope in the status dashboard and are not counted in its
> coverage denominator. Every percentage here counts in-scope work only.

Current repository state, build/test commands, completed milestones, and the active AAA readiness work queue (`100.0%` weighted scaffolding readiness across Phases A–E, per [AAA_READINESS.md](AAA_READINESS.md) — which is scaffolding and synthetic-test coverage, not a title run) so any contributor or AI agent can resume immediately via PRs.

## 1. Repositories & CI

* **Core repo (`Blackwall-xs/blackwall-core`)**:
  * `main`: `df1b69f` (head after PR `#610` added the runtime settings-catalog subcommand, the doctor schema and the switch drift test with `test_settings_catalog`, PR `#609` fixed frame-log session metadata robustness for issue `#607`, PR `#608` keyed the Stage 4 perf-gate baseline to the host with strict title_id/schema validation for issue `#606`, PR `#603` added the Stage 4 playability acceptance criteria and run evidence verifier with `test_playability_verifier` for issue `#562`, PR `#604` added the guest console CPU topology and reserved host cores stage with `test_guest_cpu_topology` for issue `#579`, PR `#598` added the warm cache coverage report with `test_warm_cache_coverage`, PR `#599` added crash-safe XGameSave updates, quota enforcement and restart persistence with `test_xgamesave_persistence`, PR `#605` lifted the remaining unlowered GFX10 scalar forms, PR `#597` added session metadata in frame logs compared on mismatch, PR `#596` added the generic 30 fps and 60 fps Stage 4 budget tiers, PR `#600` added the G5 asset-policy gate, PR `#594` added the Stage 4 performance regression gate and PR `#557` removed the transitional legacy gates job; `main` registers 194 CTest targets on a Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`, with PR `#599`, PR `#598`, PR `#604`, PR `#603` and PR `#610` adding one target each and the others adding none). `#79`, `#81`, `#82`, `#105`–`#107` are merged; the stage PRs `#59`–`#73` behind Phases B–E are merged as well.
  * AAA Roadmap & Operating Protocol: [AAA_READINESS.md](AAA_READINESS.md) (`100.0%` weighted readiness across Phases A–E) + [CONTRIBUTING.md](../CONTRIBUTING.md) (`n/`, `v/`, `fix/`, `docs/` PR-only workflow).
  * CI workflow: `.github/workflows/ci.yml` holds five jobs: `gates` (display name `Gates G1-G4`; G1-G5 checks on `ubuntu-latest`), `build-and-test` (`windows-latest` MSVC/Ninja full CTest), `stage4-bench` (display name `Stage 4 bench report`), `cpu-shader-linux` (the RDNA2 CPU host tests on `ubuntu-latest`) and `xmem-mapping-linux` (the mapping engine target on `ubuntu-latest`).
  * Local gates: `python tools/check_gates.py` (`G1` hygiene, `G2` docs links, `G3` script syntax, `G4` status artifacts and quoted figures, `G5` asset policy: size cap, binary magic and encoded-run scan with an explicit allowlist). There is no PowerShell gate script in this tree.
* **Planning record (`docs/plan/`)**: this repository now owns what the planning repository held, which is archived.
  * [ADR 0001](plan/adr/0001-cplusplus-core-language.md) (`C++` core language), [ADR 0002](plan/adr/0002-third-party-reference-material.md) (cite, never copy), [ADR 0003](plan/adr/0003-native-runner-no-published-build.md) (native runner, no published build, access by invitation), [ADR 0004](plan/adr/0004-xmem-range-policy.md) (XMem range policy), and the closed study tasks `E1`–`E6` under [`plan/tasks/studies/`](plan/tasks/studies/). Core tasks `N1`–`N10` and `M1`–`M3` are done; `N11` (title bring-up) is still open.
  * The index of the whole record is [`plan/README.md`](plan/README.md). Its old Stage 0 `G1`–`G3` script was superseded by `tools/check_gates.py` here and was not carried over.

## 2. Build & Test Commands (Windows MSVC + Ninja)

Run from a Visual Studio x64 Developer Prompt (or invoke `vcvars64.bat`) with single-config **Ninja** (multi-config generators place synthetic packages under `Release/`):

```bat
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Regenerate the status SVGs, HTML dashboard, and `README.md` status block after changing exports or tests — the script reads its opcode figure and CTest baseline from [`TIER3_PROGRESS.md`](TIER3_PROGRESS.md), so update that file first when either moves:

```bat
python tools/generate_status.py
python tools/generate_status.py --check   :: gate G4: artifacts must match a fresh render
```

## 3. Recent Completed Milestones (`feat/xgameruntime-gaps`)

* **Tier 1 GDK & Audio/Texture Parity**:
  * `XUser` (`35` exports + 37-slot `{01ACD177}`), `XGameSave` (`27` exports + 33-slot `{704C3F58}`), `XPackage` (`UnregisterPackageInstalled`), `d3d12_xs` `CmdList::FlushPipelineX` (slot `67`/`69`).
  * `InitializeApiImplEx2` + app lifecycle notifications (`RegisterAppStateChangeNotification`, `RegisterAppConstrainedChangeNotification`).
  * 5 additional `QueryApiImpl` runtime areas (`XStore`, `XGameUI`, `XPersistentLocalStorage`, `XDisplay` HDR/Shell/Capture, `XSpeechSynthesizer` — **14 total GUID areas**).
  * New shims `xapu.dll` (`XApu*`), `chad.dll` (`XDsp*`), and `xg_xs.dll` (`XGSuggestSwizzleMode`, `XGCreateTextureComputer`).
* **Tier 2 Console Memory, BVH ABI, Zen 2 CPU & Codecs**:
  * Standalone `xmem.dll` + 8 console `xmem` exports (`XMemAllocatePhysicalPages`, `FreePhysicalPages`, `MapPhysicalPages` over Win32 `MEM_RESERVE_PLACEHOLDER`/`MapViewOfFile3`, `MapPhysicalPagesScatter`, `VirtualQuery`, `GetWorkingSetStatistics`, `TransferMemory`, `IsToolsMemAvailable`) + `UnifiedMemoryManager` 64 KB/4 MB aliasing.
  * All **16** MSVC-mangled `XboxBvhBuilder.dll` C++ ABI exports (`src/shims/xbox_bvh_builder.def`) + Hardware DXR Tier 1.0/1.1 (`ID3D12Device5`, RTPSO, SBT, `DispatchRays`, `TraceRayInline`).
  * Zen 2 console CPU instruction decoder & Windows VEH emulator (`include/blackwall/loader/console_insn.h`, `src/loader/console_insn.cpp`) for `CLWB`, `CLZERO` (+ 12-byte loop), `RDPRU`, `MONITORX`, `MWAITX`, `RDPID`, `EXTRQ`, and `INSERTQ`, wired into `pe_mapper.cpp`.
  * Production `GDeflate` (`0x04 0xFB`), 2048-byte `XMA2` / WMA Pro MDCT decoder, `Bink2` `B2BS` frame decoding, CPU + D3D12 compute FSR EASU+RCAS, multi-lane rANS `BCPack` (BC1–BC7), caller-keyed AES-128-CBC / SHA-256 `XvdContainer`, offline `Xbl*` XSAPI & `XWinRT*`.
* **Tier 3 Progress Landed on `main` (PRs `#3`–`#12`, stages `B3`–`B6`, `C1`–`C3`, `D1`–`D4`, `CORE-E1`–`CORE-E3`, `F1`, `F3`, `F4`)**:
  * **RDNA2 `XS2` → DXIL Lifter:** **468 of the 468** GFX10 opcodes the tracker counts, adding SMEM `s_load_dword*`, PS `v_interp_*`, full `dxil.dll`-validated sampled PS, compute `dx.op.createHandleFromBinding`, `dxil.dll`-valid RayQuery, `v_cmpx_*`, `v_dot*`/SAD/permute, `_f64` forms, `scratch_*` spill, mesh `ms_6_5`, the `_i64`/`_u64` tail and division sequence, the immediate/bit-scan/broadcast scalar forms, the ALU remainder of issue `#141` (75 forms, `test_rdna2_alu_parity`), the closing families of issue `#171` (the quad SAD forms, the hardware's 2/pi reduction, the wave-mode and register-file scalars, the cube-map helpers and the 64-bit and `_src2` group-shared forms, `test_rdna2_f41_final`), the explicit `LiftReport::unsupported_opcodes` report that replaced the silent zero fallback, `dxil::BitcodeModule::Optimize()`, control-flow structuring, DPP/Wave64 lanes and SM 6.6 waterfall heaps.
  * **GPU Coherence & Descriptors (`src/gpu/coherence.cpp`, `src/shims/d3d12_xs_shim.cpp`):** `MEM_WRITE_WATCH` dirty-page tracking (`kMemWriteWatch = 0x00200000`), `ShadowBuffers` with per-draw and tiled sync, CPU `CmdListExecuteIndirect` clamping (slot 60), the GPU compute clamp, and 32/64-byte console descriptor/sampler heap translation.
  * **`XboxBvhBuilder` Hardware DXR (`src/shims/xbox_bvh_builder_shim.cpp`):** Wired `Build*`, `Copy*`, `Rehydrate*`, CPU index clamping, NaN sanitization, TLAS VA remapping to `ID3D12Device5`, GPU-side `clamp_ib`/`copy_vb` for geometry the CPU cannot read, batched builds sharing one submission, and a serialized structure rehydrated from its own bytes.
  * **`BCPack` Full rANS Decoder (`src/io/bcpack.cpp`, `src/io/bcpack_rans.cpp`, `src/io/streaming_pagefault.cpp`, `src/shims/dstorage_shim.cpp`):** Cycle-accurate multi-lane rANS + BC1–BC7 block reconstruction, pinned by byte-exact BC1–BC7 vectors generated in `test_bcpack_rans_vectors` and checked through `DStorageDecompressBcPack` / `DStorageDecompressBuffer`; demand-paged XVD streaming with a resident page budget, read-ahead and deterministic page-fault counters (`test_dstorage_streaming_pagefault`), plus the four remaining DirectStorage exports (`DStorageGetConfiguration`, `DStorageGetStats`, `DStorageSetStreamingConfiguration`, `DStorageGetPageFaultStats`).
  * **Host HLE (`src/runtime/hle_api.cpp`):** 75 Win32/CRT VFS, offline Winsock/WinHTTP, OEM Registry (`ConsoleMode`), and RPC UUID hooks.
  * **`VulkanBackend` (`src/gpu/vulkan_backend.cpp`, `src/gpu/vulkan_translate.cpp`):** Fixed ABI structs/extensions/dynamic rendering, live buffer/descriptor/barrier submission, live SPIR-V graphics and compute pipelines read back, and a Win32 swapchain acquired and presented.
  * CTest baseline **64/64** (`test_tier12_parity`, `test_tier3_runtime`, `test_vulkan_backend`, `test_shader_pipeline`, `test_rdna2_*`, `test_d3d12_*`, `test_bench_*`, etc.).

## 4. Active AAA Readiness Queue (100.0% → 100%)

See [AAA_READINESS.md](AAA_READINESS.md) for the weighted 0% → 100% tracker, stage-by-stage PR checklist, and operating rules (also [TIER3_PROGRESS.md](TIER3_PROGRESS.md) for historical opcode details). Every phase is scored at 100%, which is a statement about the scaffolding and the synthetic tests, not about a title: what is left is evidence, not stages.

| Priority | Phase / Stage | Next Concrete PR |
| :--- | :--- | :--- |
| **P0** | Phase B (the report's remaining names) | the relative-index family (`s_movrel*`, `v_movrel*`, `v_swaprel_b32`), `s_andn1_wrexec_*`/`s_andn2_wrexec_*`, `s_swappc_b64`, the six `ds_gws_*` barriers, `ds_append`/`ds_consume`/`ds_ordered_count`, `ds_wrap_rtn_b32` and the three VOP3-encoded f16 interpolation forms — the forms outside the tracker's 468 that `LiftReport::unsupported_opcodes` names (468 of 468 counted) |
| **P1** | Evidence hardening | A byte-exact vector of a real `BCPack` stream (the entropy layer is checked for shape today) and the `Bink 2.2` variants beyond `B2BS` |
| **P2** | Title bring-up | The only stage that can ever justify a compatibility claim: a verified Gen9 title boot-to-frame on this runner |
