# Blackwall — Living Progress & Agent Handoff

Updated: 2026-12-17

> **Snapshot, not live state.** The commit, PR numbers and percentages below
> are what the tree looked like at this update. Check `origin/main`, its CI run
> and [`../README.md`](../README.md) for the current state before relying on
> any of them. CTest baseline: **189/189** on `main` at `a4b1529` (`#600`, `#596` and `#594` are merged on top of the `n/view-heap-limit-clamp`, `n/warm-pipeline-manifest` and pure-CPU-label stages; `#600` changes tooling and docs only, `#596` extends `test_bench_targets` and `#594` adds the Stage 4 performance gate, so `main` still registers 189 CTest targets; the whole set passes with `BLACKWALL_PREFER_WARP=1`, and without WARP the known `test_d3d12_spill_arena` driver fault is the one failure on this host, 188/189). Historical figures: **141/141** on branch `n/f72-loader-win32-hardening` rebased onto `origin/main` at `807188f` (main carries the 135 targets the merged F81 stage brought; this stage adds the six `test_f72_*` targets as targets 136-141, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **136/136** on branch `n/f75-zen2-clzero-virtualquery` rebased onto `origin/main` at `807188f` (main carries the 135 targets the merged F81 submission-splitting stage brought, at targets 133, 134 and 135; this stage adds `test_f75_clzero_batch` as target 136, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **135/135** on branch `n/f81-command-list-submission-split` rebased onto `origin/main` at `6efe0d9` (main carries the 132 targets the merged F79 PresentX clock, the merged F76 page-directory fault buffer and the merged F78 PIX3 decoder brought, at targets 129, 130, 131 and 132; this stage adds `test_f81_submission_split`, `test_f81_fence_wait` and `test_f81_driver_cache_trim` as targets 133, 134 and 135, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **132/132** on branch `n/f78-pix3-wire-format-decoder` rebased onto `origin/main` at `d28fe3be` (this stage adds `test_f78_pix3_decode` and `test_f78_pass_profiler` as targets 131 and 132, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **130/130** on branch `n/f76-page-directory-fault-buffer` rebased onto `origin/main` at F79 (F79 adds `test_frame_gen_hooks` as target 129 and this stage adds `test_xmem_gpu_fault_buffer` as target 130, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **129/129** on branch `n/f79-presentx-frame-clock` rebased onto `origin/main` at F77 (F79 adds `test_frame_gen_hooks` as target 129, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **128/128** on branch `n/f77-xmem-buddy-arena-allocator` merged with `origin/main` (origin/main carries 126 targets after the merged F74 Preflight Doctor brings `test_preflight_doctor` as target 125 and the merged F80 brings `test_f80_hierarchical_writewatch` as target 126; this stage adds `test_xmem_buddy_arena` and `test_f77_mip_dedup` as targets 127 and 128, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **126/126** on branch `n/f80-hierarchical-write-watch-r2` merged with `origin/main` (the merged F74 Preflight Doctor brings `test_preflight_doctor` as target 125, that stage adds `test_f80_hierarchical_writewatch` as target 126, and the whole set passes with `BLACKWALL_PREFER_WARP=1`), and the same **126/126** on `n/f77-xmem-buddy-arena-allocator` alone before this merge (this stage adds `test_xmem_buddy_arena` and `test_f77_mip_dedup` as two new targets on top of the 124 targets main carried, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **125/125** on branch `n/f74-preflight-doctor` merged with `origin/main` (F60 adds `test_vulkan_quirks`, `test_vulkan_descriptor_heap` and `test_udmabuf`; F56 adds no new CTest target and extends `test_d3d12_descriptor_mirror`; F74 adds `test_preflight_doctor` as target 125, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **124/124** on branch `n/f60-vulkan-parity` merged with `origin/main` (that stage adds the three Vulkan-parity targets on top of the targets main had added for F70 and F71, and the whole set passes with `BLACKWALL_PREFER_WARP=1`), and the same **124/124** holds on `n/f56-descriptor-heap-hardening` merged with `origin/main` (stage F56 adds no new CTest target; its four checks extend `test_d3d12_descriptor_mirror`). Historical figures: **121/121** on branch `n/f71-xmem-promotion-detile-srv` rebased onto `origin/main` (F70's `n/f70-torture-fuzz` stage at `119/119` with its three F70 targets; F71 adds `test_xmem_section_promotion` and `test_d3d12x_pso_store`, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **119/119** on branch `n/f70-torture-fuzz` merged with `origin/main` (stage F70 adds the three F70 targets as targets 117-119, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **116/116** on branch `n/f73-bringup-forensics` rebased onto `origin/main` at F61 (F73 adds the five `test_f73_*` forensics targets as targets 112-116, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **110/111** on `n/f61-audio-abi-diag` rebased onto `origin/main` at `70bdb62` (that stage adds `test_rate_stretcher`, `test_abi_contracts` and `test_diag_mcp` as targets 109-111, all three passing; the one failure the same `test_d3d12_spill_arena` AMD driver fault, passing with `BLACKWALL_PREFER_WARP=1`). Historical figures: **108/108** on branch `n/f68-dgpu-adapter-vram-oom-guards` merged with `origin/main` (stage F68 adds `test_adapter_selection` as the 108th target, and the whole set passes with `BLACKWALL_PREFER_WARP=1`). Historical figures: **102/102** on `n/f67-blas-dedup-scratch-pool` merged with `origin/main` at `cf0b751` (that stage adds `test_dxr_rt_cache` as the 102nd target, and the whole set passes with `BLACKWALL_PREFER_WARP=1`; without it the one failure is the host-side `test_d3d12_spill_arena` AMD driver fault described below, also present on `origin/main` and in a prebuilt `main` tree). Historical figures: **100/101** on `n/f64-gpu-conformance` (F64's stage adds `test_rdna2_gpu_conformance`, passing; the one failure the same `test_d3d12_spill_arena` fault, passing with `BLACKWALL_PREFER_WARP=1`), **98/99** on `n/f44-descriptor-table-staging-bulk-copy` (the one failure the same `test_d3d12_spill_arena` fault), **93/93** on `n/f48-vram-multi-pool-allocator`, merged with `origin/main` where **92/92** on `n/f47-async-copy-alias-pool` and **92/93** on stage F40 over `origin/main` at `776d652`, where the one failure is the host iGPU's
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
  * `main`: `a4b1529` (merge of PR `#594`, the Stage 4 performance regression gate, on top of PR `#596` (the Stage 4 30 fps and 60 fps budget tiers), PR `#600` (the G5 asset-policy gate) and PR `#557` (removal of the transitional legacy gates job); CTest baseline **189/189** on a Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`; none of `#594`, `#596` and `#600` adds a CTest target). `#79`, `#81`, `#82`, `#105`–`#107` are merged; the stage PRs `#59`–`#73` behind Phases B–E are merged as well.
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
