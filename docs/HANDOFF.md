# Blackwall — Living Progress & Agent Handoff

Updated: 2026-12-04

Current repository state, build/test commands, completed milestones, and the active Tier 3 work queue so any contributor or agent can resume immediately.

## 1. Repositories & CI

* **Core repo (`Blackwall-6/Blackwall`)**:
  * `main`: `0be0dcd` (initial C++20/CMake base, GPL-3.0-or-later).
  * Active branch: `feat/xgameruntime-gaps` (PR `#1` open against `main`).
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
* **Tier 3 Foundations**:
  * RDNA2 `XS2` → DXIL shader lifter Stages 1–5B (`rdna2_isa`, `rdna2_native`, `rdna2_ir`, `dxil_bitcode`, `rdna2_lifter`, `dxil_validator` — 34 lowered opcodes, validated via `dxil.dll`).
  * Dynamic `VulkanBackend` + `d3d12_xs` synthetic dispatch bridge (`test_vulkan_backend`).
  * GitHub Actions CI (`.github/workflows/ci.yml`) and **28/28** CTest targets passing (`test_tier12_parity` added).

## 4. Active Tier 3 Queue

See [TIER3_PROGRESS.md](TIER3_PROGRESS.md) for the granular, file-by-file Tier 3 checklist and live opcode/module counts.

| Priority | Subsystem | Next Concrete Task |
| :--- | :--- | :--- |
| **P0** | RDNA2 `XS2` → DXIL Lifter | Expand lowered GFX10/RDNA2 opcode coverage from 34 toward full `VOP1`/`VOP2`/`VOP3`/`SOP*`/`DS_*`/`MIMG` parity (~436 opcodes remaining) |
| **P1** | `VulkanBackend` | Wire full D3D12.X → Vulkan / `vkd3d-proton` raster, compute, descriptor-heap, and swapchain presentation paths |
| **P1** | `d3d12_xs` & `xmem` | Add `MEM_WRITE_WATCH` dirty-page tracking for title memory and wire GPU-backed `XboxBvhBuilder` batched/rehydrate execution |
| **P2** | Media Codecs | Port full `BCPack` rANS entropy decoder and `Bink 2.2` DCT/wavelet bitstream decoding; forward `XAudio2` effect chains |
| **P2** | Multi-Title Bring-Up | Drive `Blackwall-private#10` (E1) static import & runtime bring-up on additional Gen9 titles |
