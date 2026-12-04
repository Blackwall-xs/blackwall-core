# AGENT.md — Blackwall AI Checkpoint & Continuation Guide

**Updated:** 2026-12-06  
**Repository:** `Blackwall-6/Blackwall` (`c:\Users\JoaoAcabou\Desktop\Blackwall`, GPL-3.0-or-later)  
**Current Branch:** `feat/tier3-port` (branched from `main` `120bf17`; `feat/xgameruntime-gaps` deleted)  
**Reference Translator:** `C:\Users\JoaoAcabou\Desktop\mandy-main` (Rust Xbox Series X|S translator, GPL-3.0)  
**Planning Repo:** `Blackwall-6/Blackwall-private` (`c:\Users\JoaoAcabou\Desktop\Blackwall-private`)

---

## 1. Where Things Stand Right Now

- **Tier 1 & Tier 2:** Complete and verified (`29/29` CTest targets passing, `370` tracked exports).
  - **18 DLL Shims:** `xgameruntime`, `xmem`, `d3d12_xs`, `xg_xs`, `XboxBvhBuilder` (8 C + 12 MSVC-mangled C++ ABI exports), `dstorage`, `dstorage_xs`, `xcrdapi`, `AcpHal`, `xapu`, `chad`, `xaudio2_9`, `GameInput`, `Bink2Scarlett`, `amd_fidelityfx_loader_xbox`, `amd_fidelityfx_upscaler_xbox`, `libHttpClient.GDK`, `XCurl`.
  - **GDK Runtime:** `InitializeApiImpl`/`Ex`/`Ex2`, app lifecycle notifications, **14** `QueryApiImpl` COM tables, persistent `XGameSave`, offline `XUser`/`Xbl*` XSAPI/`XWinRT*`.
  - **Console Memory & CPU:** `XMemAllocatePhysicalPages`/`Free`/`Map`/`Scatter` (`CreateFileMappingW` + `MEM_RESERVE_PLACEHOLDER`/`MapViewOfFile3`), `XMemVirtualQuery`, `XMemGetWorkingSetStatistics`, `XMemTransferMemory`, `UnifiedMemoryManager` (64 KB/4 MB aliasing), and Zen 2 CPU VEH + `cmpxchg16b` self-patching (`src/loader/console_insn.cpp`).
- **Tier 3 (In Progress on `feat/tier3-port`, `29/29` CTest passing — see honest `mandy-main` parity audit in `docs/TIER3_PROGRESS.md`):**
  - **RDNA2 `XS2` → DXIL Lifter (Track 1 Batches 1A–1F):** **240 of 468** `mandy-main` opcodes lowered (`src/gpu/rdna2_lifter.cpp`, `dxil::BitcodeModule::Optimize()`), validated with `dxil.dll` in `test_shader_pipeline`. **Still needed for real titles:** `s_load_dword*` (SMEM), `v_interp_*`, `v_cmpx_*`, `scratch_*` spill, `createHandleFromBinding` sampler tables, full CFG/Wave64/Opt, and ~255 remaining opcodes.
  - **GPU Memory Coherence & Descriptors (Tracks 2 & 3):** Core `WriteWatch` / `ShadowBuffers` / `DecodeConsoleDescriptor` / `DecodeConsoleSampler` / CPU `ExecuteIndirect` clamping verified in `test_tier3_runtime`. **Still needed:** full per-draw/tiled coherence, GPU compute-shader indirect clamping for `DEFAULT`-heap buffers, and wiring `DecodeConsoleDescriptor`/`DecodeConsoleSampler` into `d3d12_xs_shim.cpp`.
  - **`XboxBvhBuilder` Hardware DXR (Track 4):** `ID3D12Device5` build/copy/rehydrate scaffolding verified (`test_tier12_parity`); GPU-side `clamp_ib`/`copy_vb` and live BLAS/TLAS execution test remain.
  - **`BCPack` Full rANS Decoder (Track 5):** Full multi-lane rANS + BC1–BC7 block reconstruction verified (`test_tier3_runtime`, BC1 4-byte overflow fixed).
  - **Win32 / CRT / Net / Registry HLE (Track 6):** 75 hooks across VFS, offline Winsock/WinHTTP, OEM Registry (`ConsoleMode`), and RPC UUID verified (`test_tier3_runtime`).
  - **Zen 2 Self-Patching (Track 7):** Done (`CLWB`, `MONITORX`/`MWAITX`, 12-byte `CLZERO` loop RWX stub).
  - **`VulkanBackend` (Track 8):** Core Vulkan ABI/extension bugs fixed and live buffer/descriptor/barrier submission verified (`test_tier3_runtime`, `test_vulkan_backend`); live SPIR-V PSO + Win32 swapchain test remains.

---

## 2. Exact Build, Test & Status Commands (Windows)

Always initialize Visual Studio 18 x64 (`vcvars64.bat`) and use single-config **Ninja**:

```bat
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul && "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" --build build && "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\ctest.exe" --test-dir build --output-on-failure'
```

After adding exports, tests, or Tier 3 milestones, regenerate `docs/status.svg`, `docs/status_concept_destruction.svg`, `docs/status.html`, and `README.md`:

```bat
python tools/generate_status.py --build-dir build
```

---

## 3. How to Continue Work (Step-by-Step)

1. **Read the living Tier 3 tracker first:** [docs/TIER3_PROGRESS.md](docs/TIER3_PROGRESS.md) (lists all 8 Tier 3 tracks, exact checkboxes, opcode gaps, and `mandy-main` reference files).
2. **Create a new branch from `main`** (e.g., `git checkout -b feat/tier3-rdna2-lds-wave` or `feat/tier3-bcpack-rans`) before making edits.
3. **Recommended Next Tier 3 Priorities (Batch 1G & GPU Wiring):**
   - **Track 1 (Batch 1G):** Lower `s_load_dword*` (SMEM), `v_interp_*`, `v_cmpx_*`, `scratch_*` spill, and switch sampler tables to `dx.op.createHandleFromBinding` (`src/gpu/rdna2_lifter.cpp`, ref: `mandy-main/d3d12/crates/leonida-shader/src/`).
   - **Track 3 (Live GPU Wiring):** Wire `DecodeConsoleDescriptor` / `DecodeConsoleSampler` into `d3d12_xs_shim.cpp` descriptor heap translation, and add a GPU compute-shader indirect clamping pass for `DEFAULT`-heap indirect buffers (ref: `leonida-gpu/src/{descriptor/host.rs,indirect.rs}`).
   - **Track 2 (Full Coherence):** Expand `ShadowBuffers` / `WriteWatch` from helpers into full per-draw/copy dirty sync and tiled texture coherence (ref: `leonida-gpu/src/{watch.rs,shadow.rs,texture.rs}`).
4. **Verify & Update Checkpoints:**
   - Add unit tests in `tests/` and verify **100% CTest pass** (`dxil.dll` validation for shader changes).
   - Update [docs/TIER3_PROGRESS.md](docs/TIER3_PROGRESS.md), [docs/HANDOFF.md](docs/HANDOFF.md), and this `AGENT.md` if major milestones change.
   - Run `python tools/generate_status.py --build-dir build`, commit, push your branch, and open a PR against `main`.

---

## 4. Non-Negotiable Rules

- **Never** add proprietary Microsoft/Xbox binaries, retail keys, or commercial game strings/tables/addresses into the repo.
- **Never** mark tests or CI as passing without running CTest after your final edit.
- **Keep docs honest:** Clearly distinguish real-title verified behavior from offline/synthetic HLE shims.
