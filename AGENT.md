# AGENT.md — Blackwall AI Checkpoint & Continuation Guide

**Updated:** 2026-12-06  
**Repository:** `Blackwall-6/Blackwall` (`c:\Users\JoaoAcabou\Desktop\Blackwall`, GPL-3.0-or-later)  
**Current Branch:** `feat/tier3-port` (branched from `main` `120bf17`; `feat/xgameruntime-gaps` deleted)  
**Reference Translator:** `C:\Users\JoaoAcabou\Desktop\mandy-main` (Rust Xbox Series X|S translator, GPL-3.0)  
**Planning Repo:** `Blackwall-6/Blackwall-private` (`c:\Users\JoaoAcabou\Desktop\Blackwall-private`)

---

## 1. Where Things Stand Right Now

- **Tier 1 & Tier 2:** Complete and verified (`28/28` CTest targets passing, `365` tracked exports).
  - **18 DLL Shims:** `xgameruntime`, `xmem`, `d3d12_xs`, `xg_xs`, `XboxBvhBuilder` (8 C + 12 MSVC-mangled C++ ABI exports), `dstorage`, `dstorage_xs`, `xcrdapi`, `AcpHal`, `xapu`, `chad`, `xaudio2_9`, `GameInput`, `Bink2Scarlett`, `amd_fidelityfx_loader_xbox`, `amd_fidelityfx_upscaler_xbox`, `libHttpClient.GDK`, `XCurl`.
  - **GDK Runtime:** `InitializeApiImpl`/`Ex`/`Ex2`, app lifecycle notifications, **14** `QueryApiImpl` COM tables, persistent `XGameSave`, offline `XUser`/`Xbl*` XSAPI/`XWinRT*`.
  - **Console Memory & CPU:** `XMemAllocatePhysicalPages`/`Free`/`Map`/`Scatter` (`CreateFileMappingW` + `MEM_RESERVE_PLACEHOLDER`/`MapViewOfFile3`), `XMemVirtualQuery`, `XMemGetWorkingSetStatistics`, `XMemTransferMemory`, `UnifiedMemoryManager` (64 KB/4 MB aliasing), and Zen 2 CPU VEH + `cmpxchg16b` self-patching (`src/loader/console_insn.cpp`).
- **Tier 3 (Verified on `feat/tier3-port`, `28/28` CTest passing):**
  - **RDNA2 `XS2` → DXIL Lifter (Track 1 Batches 1A–1F + opcode tail):** **241 opcodes** + buffer/image/global lowering (`src/gpu/rdna2_lifter.cpp`: Scalar/Vector ALU with the 64-bit scalar forms and `s_addc`/`s_subb`, Wave/Cross-Lane `WAVE_OPS`, `addrspace(3)` LDS `ds_*` with the compare-exchange `ds_sub_u32`/`ds_max_f32`/`ds_min_f32` loops, `buffer_*`, `tbuffer_*`, `image_*`, `global_*`, the 16-bit and paired `v_*_f16`/`u16`/`i16` and `v_pk_*` forms, `omod`/`clamp`, sine and cosine in turns, mesh shaders, and the `dxil::BitcodeModule::Optimize()` pass), validated with `dxil.dll` in `test_shader_pipeline`.
  - **GPU Memory Coherence & Descriptors (Tracks 2 & 3):** `MEM_WRITE_WATCH` dirty-page tracking (`src/gpu/coherence.cpp`, `src/kernel/xmemory.cpp`), shadow host buffers (`src/shims/d3d12_xs_shim.cpp`), indirect argument clamping (`D3D12XboxClampIndirectArguments`, run from the command list's `ExecuteIndirect` slot before the host reads the records), and 32/64B console descriptor/sampler decoders.
  - **`XboxBvhBuilder` Hardware DXR (Track 4):** Wired `Build*`, `Copy*`, `Rehydrate*`, index clamping, NaN sanitization, and TLAS VA remapping to `ID3D12Device5` (`src/shims/xbox_bvh_builder_shim.cpp`).
  - **`BCPack` Full rANS Decoder (Track 5):** Multi-lane cycle-accurate rANS + BC1–BC7 block reconstruction (`src/io/bcpack.cpp`, `src/io/bcpack_rans.cpp`, `src/shims/dstorage_shim.cpp`).
  - **Win32 / CRT / Net / Registry HLE (Track 6):** 71 hooks across VFS file APIs, offline Winsock/WinHTTP, Registry, and RPC UUID (`src/runtime/hle_api.cpp`).
  - **Zen 2 Self-Patching (Track 7):** Done (`CLWB`, `MONITORX`/`MWAITX`, 12-byte `CLZERO` loop RWX stub).
  - **`VulkanBackend` (Track 8):** Full D3D12.X → Vulkan raster, compute, descriptor-heap, barrier, and swapchain pipeline (`src/gpu/vulkan_backend.cpp`, `src/gpu/vulkan_translate.cpp`).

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
3. **Recommended Next Tier 3 Priorities:**
   - **Track 1 remainder:** the ~228 opcodes of `lower.rs` still outside the lifter (dot products, DPP/`v_permlane`, `v_interp`, the 64-bit vector forms, the mesh primitive-output path).
   - **Sampler table:** move sampler handles to `dx.op.createHandleFromBinding` so `dxil.dll` takes a sampled pixel shader end to end (`test_shader_pipeline` test 21 skips the two sampler reports).
   - **PR & Merge:** Open/merge `feat/tier3-port` into `main` once ready.
4. **Verify & Update Checkpoints:**
   - Add unit tests in `tests/` and verify **100% CTest pass** (`dxil.dll` validation for shader changes).
   - Update [docs/TIER3_PROGRESS.md](docs/TIER3_PROGRESS.md), [docs/HANDOFF.md](docs/HANDOFF.md), and this `AGENT.md` if major milestones change.
   - Run `python tools/generate_status.py --build-dir build`, commit, push your branch, and open a PR against `main`.

---

## 4. Non-Negotiable Rules

- **Never** add proprietary Microsoft/Xbox binaries, retail keys, or commercial game strings/tables/addresses into the repo.
- **Never** mark tests or CI as passing without running CTest after your final edit.
- **Keep docs honest:** Clearly distinguish real-title verified behavior from offline/synthetic HLE shims.
