# Blackwall — Living Progress & Agent Handoff

Updated: 2026-12-06

Current repository state, build/test commands, completed milestones, and the active Tier 3 work queue so any contributor or agent can resume immediately.

## 1. Repositories & CI

* **Core repo (`Blackwall-6/Blackwall`)**:
  * `main`: `120bf17` (Tier 1 & Tier 2 complete, PR `#1` merged).
  * Active branch: `feat/tier3-port` (Tier 3 foundations + `test_tier3_runtime` verified, **29/29** CTest passing; remaining title-blocking `mandy-main` gaps tracked in `docs/TIER3_PROGRESS.md`).
  * CI workflow: `.github/workflows/ci.yml` (`windows-latest` MSVC + Ninja + full CTest, `ubuntu-latest` core/status check).
* **Planning repo (`Blackwall-6/Blackwall-private`)**:
  * `ADR 0001` (`C++` core language, PR `#5`) and Stage 0 CI (`PR #3`) merged.
  * Active real-title epic: Issue `#10` (*E1: Imports of the title executable*).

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
* **Tier 3 Completed & Verified (`feat/tier3-port`)**:
  * **RDNA2 `XS2` → DXIL Lifter (Batches 1A–1F + opcode tail):** Scalar/Vector ALU (64-bit scalar forms and `s_addc`/`s_subb` included), Wave/Cross-Lane `WAVE_OPS`, `addrspace(3)` LDS `ds_*` (the compare-exchange `ds_sub_u32`/`ds_max_f32`/`ds_min_f32` loops included), buffer/image/global (`buffer_*`, `tbuffer_*`, `image_*`, `global_*`), the 16-bit and paired (`v_*_f16`/`u16`/`i16`, `v_pk_*`) forms, `omod`/`clamp` modifiers, sine and cosine in turns, mesh shaders (`setMeshOutputCounts`/`emitIndices`/`storeVertexOutput`), and the `dxil::BitcodeModule::Optimize()` pass; validated via `dxil.dll`.
  * **GPU Coherence & Descriptors (`src/gpu/coherence.cpp`, `src/shims/d3d12_xs_shim.cpp`):** `MEM_WRITE_WATCH` dirty-page tracking (`kMemWriteWatch = 0x00200000`), shadow host buffers, indirect argument clamping (`D3D12XboxClampIndirectArguments`, run from the command list's `ExecuteIndirect` slot), and 32/64-byte console descriptor/sampler decoders.
  * **`XboxBvhBuilder` Hardware DXR (`src/shims/xbox_bvh_builder_shim.cpp`):** Wired `Build*`, `Copy*`, `Rehydrate*`, index clamping, NaN sanitization, and TLAS VA remapping to `ID3D12Device5`.
  * **`BCPack` Full rANS Decoder (`src/io/bcpack.cpp`, `src/io/bcpack_rans.cpp`, `src/shims/dstorage_shim.cpp`):** Cycle-accurate multi-lane rANS + BC1–BC7 block reconstruction.
  * **Host HLE (`src/runtime/hle_api.cpp`):** 71 Win32/CRT VFS, offline Winsock/WinHTTP, Registry, and RPC UUID hooks.
  * **`VulkanBackend` (`src/gpu/vulkan_backend.cpp`, `src/gpu/vulkan_translate.cpp`):** Full D3D12.X → Vulkan raster, compute, descriptor-heap, barrier, and swapchain presentation pipeline.
  * Full **28/28** CTest suite passing (`test_tier12_parity`, `test_vulkan_backend`, `test_d3d12_guest_texture`, `test_guest_loader`, `test_dstorage_guest`, `test_middleware_net`, etc.).

## 4. Active Tier 3 Queue

See [TIER3_PROGRESS.md](TIER3_PROGRESS.md) for the granular, file-by-file Tier 3 checklist and live opcode/module counts.

| Priority | Subsystem | Next Concrete Task |
| :--- | :--- | :--- |
| **P0** | RDNA2 `XS2` → DXIL Lifter | **Batch 1G:** Lower `s_load_dword*` (SMEM), `v_interp_*`, `v_cmpx_*`, `scratch_*` spill, and move sampler handles to `dx.op.createHandleFromBinding` |
| **P0** | `d3d12_xs` Descriptors & Indirect | Wire `DecodeConsoleDescriptor`/`DecodeConsoleSampler` into live descriptor-heap translation and add GPU compute-shader indirect clamping for `DEFAULT`-heap buffers |
| **P1** | GPU Coherence & DXR | Expand `ShadowBuffers`/`WriteWatch` to full per-draw/tiled sync (`watch.rs`/`shadow.rs`) and add GPU `clamp_ib`/`copy_vb` + live BLAS/TLAS tests |
| **P1** | RDNA2 Opcode Tail & CFG | Remaining ~255 opcodes (`v_dot*`, `v_permlane`/DPP, `v_div_*`, 64-bit vector ops), full CFG structuring (`structure.rs`), Wave64-on-Wave32 (`wave.rs`), and DXIL opt pass (`opt.rs`) |
| **P2** | Multi-Title Bring-Up | Drive `Blackwall-private#10` (E1) static import & runtime bring-up on additional Gen9 titles |
