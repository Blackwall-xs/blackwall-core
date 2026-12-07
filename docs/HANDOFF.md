# Blackwall — Living Progress & Agent Handoff

Updated: 2026-12-09

> **Snapshot, not live state.** The commit, PR numbers and percentages below
> are what the tree looked like at this update. Check `origin/main`, its CI run
> and [`../README.md`](../README.md) for the current state before relying on
> any of them; a full CTest run on `origin/main` `c69bbf6` was 40/40.
>
> **Nothing here is a claim that a title runs.** No commercial title boots,
> draws and stays playable on this runner today and no build is published —
> ADR 0003 in `Blackwall-xs/blackwall-plan-tasks`. The shims below are exercised
> by the synthetic packages built from source in this tree.

Current repository state, build/test commands, completed milestones, and the active AAA readiness work queue (`61.6%` overall) so any contributor or AI agent can resume immediately via PRs.

## 1. Repositories & CI

* **Core repo (`Blackwall-xs/blackwall-core`)**:
  * `main`: `c69bbf6` (PRs to `#56` merged; **40/40** CTest targets passing on a Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`). `#10` (`n/rdna2-f64-forms`) and `#12` (`n/rdna2-scratch-spill`) are merged.
  * AAA Roadmap & Operating Protocol: [AAA_READINESS.md](AAA_READINESS.md) (`61.6%` weighted readiness across Phases A–E) + [CONTRIBUTING.md](../CONTRIBUTING.md) (`n/`, `v/`, `fix/`, `docs/` PR-only workflow).
  * CI workflow: `.github/workflows/ci.yml` (`pr-hygiene` PR template & personal-path check + `windows-latest` MSVC/Ninja full CTest).
  * Local gates: `python tools/check_gates.py` (`G1` hygiene, `G2` docs links, `G3` script syntax). There is no PowerShell gate script in this tree.
* **Planning repo (`Blackwall-xs/blackwall-plan-tasks`)**:
  * `ADR 0001` (`C++` core language), `ADR 0003` (native runner, no published build, access by invitation), `ADR 0004` (XMem range policy), Stage 0 `G1`–`G3` gates, and study tasks `E1`–`E6` (`#10`–`#15`). Core tasks `N1`–`N7` and `M1` are done.

## 2. Build & Test Commands (Windows MSVC + Ninja)

Run from a Visual Studio x64 Developer Prompt (or invoke `vcvars64.bat`) with single-config **Ninja** (multi-config generators place synthetic packages under `Release/`):

```bat
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Regenerate the status SVGs, HTML dashboard, and `README.md` status block after changing exports or tests:

```bat
python tools/generate_status.py --build-dir build
```

## 3. Recent Completed Milestones (`feat/xgameruntime-gaps`)

* **Tier 1 GDK & Audio/Texture Parity**:
  * `XUser` (`35` exports + 37-slot `{01ACD177}`), `XGameSave` (`27` exports + 33-slot `{704C3F58}`), `XPackage` (`UnregisterPackageInstalled`), `d3d12_xs` `CmdList::FlushPipelineX` (slot `67`/`69`).
  * `InitializeApiImplEx2` + app lifecycle notifications (`RegisterAppStateChangeNotification`, `RegisterAppConstrainedChangeNotification`).
  * 5 additional `QueryApiImpl` runtime areas (`XStore`, `XGameUI`, `XPersistentLocalStorage`, `XDisplay` HDR/Shell/Capture, `XSpeechSynthesizer` — **14 total GUID areas**).
  * New shims `xapu.dll` (`XApu*`), `chad.dll` (`XDsp*`), and `xg_xs.dll` (`XGSuggestSwizzleMode`, `XGCreateTextureComputer`).
* **Tier 2 Console Memory, BVH ABI, Zen 2 CPU & Codecs**:
  * Standalone `xmem.dll` + 8 console `xmem` exports (`XMemAllocatePhysicalPages`, `FreePhysicalPages`, `MapPhysicalPages` over Win32 `MEM_RESERVE_PLACEHOLDER`/`MapViewOfFile3`, `MapPhysicalPagesScatter`, `VirtualQuery`, `GetWorkingSetStatistics`, `TransferMemory`, `IsToolsMemAvailable`) + `UnifiedMemoryManager` 64 KB/4 MB aliasing.
  * All **12** MSVC-mangled `XboxBvhBuilder.dll` C++ ABI exports (`src/shims/xbox_bvh_builder.def`) + Hardware DXR Tier 1.0/1.1 (`ID3D12Device5`, RTPSO, SBT, `DispatchRays`, `TraceRayInline`).
  * Zen 2 console CPU instruction decoder & Windows VEH emulator (`include/blackwall/loader/console_insn.h`, `src/loader/console_insn.cpp`) for `CLWB`, `CLZERO` (+ 12-byte loop), `RDPRU`, `MONITORX`, `MWAITX`, `RDPID`, `EXTRQ`, and `INSERTQ`, wired into `pe_mapper.cpp`.
  * Production `GDeflate` (`0x04 0xFB`), 2048-byte `XMA2` / WMA Pro MDCT decoder, `Bink2` `Y420`/`Y42A`/`YRLE` → `RGBA8`, CPU + D3D12 compute FSR EASU+RCAS, basic `BCPack`, caller-keyed AES-128-CBC / SHA-256 `XvdContainer`, offline `Xbl*` XSAPI & `XWinRT*`.
* **Tier 3 Progress Landed on `main` (PRs `#3`–`#12`)**:
  * **RDNA2 `XS2` → DXIL Lifter:** **243** of the **468** GFX10 opcodes the tracker counts, adding SMEM `s_load_dword*`, PS `v_interp_*`, full `dxil.dll`-validated sampled PS, compute `dx.op.createHandleFromBinding`, `dxil.dll`-valid RayQuery, `v_cmpx_*`, `v_dot*`/SAD/permute, `_f64` forms, `scratch_*` spill, mesh `ms_6_5`, and `dxil::BitcodeModule::Optimize()`.
  * **GPU Coherence & Descriptors (`src/gpu/coherence.cpp`, `src/shims/d3d12_xs_shim.cpp`):** `MEM_WRITE_WATCH` dirty-page tracking (`kMemWriteWatch = 0x00200000`), `ShadowBuffers`, CPU `CmdListExecuteIndirect` clamping (slot 60), and 32/64-byte console descriptor/sampler decoders.
  * **`XboxBvhBuilder` Hardware DXR (`src/shims/xbox_bvh_builder_shim.cpp`):** Wired `Build*`, `Copy*`, `Rehydrate*`, CPU index clamping, NaN sanitization, and TLAS VA remapping to `ID3D12Device5`.
  * **`BCPack` Full rANS Decoder (`src/io/bcpack.cpp`, `src/io/bcpack_rans.cpp`, `src/shims/dstorage_shim.cpp`):** Cycle-accurate multi-lane rANS + BC1–BC7 block reconstruction.
  * **Host HLE (`src/runtime/hle_api.cpp`):** 75 Win32/CRT VFS, offline Winsock/WinHTTP, OEM Registry (`ConsoleMode`), and RPC UUID hooks.
  * **`VulkanBackend` (`src/gpu/vulkan_backend.cpp`, `src/gpu/vulkan_translate.cpp`):** Fixed ABI structs/extensions/dynamic rendering and verified live buffer/descriptor/barrier submission.
  * Full **40/40** CTest suite passing (`test_tier12_parity`, `test_tier3_runtime`, `test_vulkan_backend`, `test_shader_pipeline`, `test_bench_*`, etc.).

## 4. Active AAA Readiness Queue (61.6% → 100%)

See [AAA_READINESS.md](AAA_READINESS.md) for the weighted 0% → 100% tracker, stage-by-stage PR checklist, and operating rules (also [TIER3_PROGRESS.md](TIER3_PROGRESS.md) for historical opcode details).

| Priority | Phase / Stage | Next Concrete PR |
| :--- | :--- | :--- |
| **P0** | Phase B (`B1`–`B4`) | Full CFG structuring, Wave64 / `v_permlane`, then the `_i64`/`_u64` tail and the remaining ISA opcodes |
| **P0** | Phase C (`C1`–`C2`) | Wire `DecodeConsoleDescriptor`/`DecodeConsoleSampler` into `d3d12_xs_shim.cpp` descriptor heaps + bindless root-signature translation |
| **P1** | Phase D (`D1`–`D4`) | Per-draw `ShadowBuffers` dirty sync, tiled texture sync, GPU compute indirect clamp, GPU DXR sanitization |
| **P1** | Phase B (`B5`–`B6`) | 64-bit integer vector ops, full DXIL optimizer, mesh PSV0 parity |
| **P2** | Phase E (`CORE-E1`–`CORE-E3`) | Live Vulkan SPIR-V PSO + swapchain test, `Bink 2.2` bitstream decoding, TDR hardening and — the only stage that can ever justify one — a verified Gen9 title boot-to-frame bring-up |
