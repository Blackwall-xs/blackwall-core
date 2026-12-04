# AGENT.md — Blackwall AI Checkpoint & Continuation Guide

**Updated:** 2026-12-04  
**Repository:** `Blackwall-6/Blackwall` (`c:\Users\JoaoAcabou\Desktop\Blackwall`, GPL-3.0-or-later)  
**Default / Current Branch:** `main` (HEAD `120bf17`, PR #1 merged; `feat/xgameruntime-gaps` deleted)  
**Reference Translator:** `C:\Users\JoaoAcabou\Desktop\mandy-main` (Rust Xbox Series X|S translator, GPL-3.0)  
**Planning Repo:** `Blackwall-6/Blackwall-private` (`c:\Users\JoaoAcabou\Desktop\Blackwall-private`)

---

## 1. Where Things Stand Right Now

- **Tier 1 & Tier 2:** Complete and verified (`28/28` CTest targets passing, `365` tracked exports).
  - **18 DLL Shims:** `xgameruntime`, `xmem`, `d3d12_xs`, `xg_xs`, `XboxBvhBuilder` (8 C + 12 MSVC-mangled C++ ABI exports), `dstorage`, `dstorage_xs`, `xcrdapi`, `AcpHal`, `xapu`, `chad`, `xaudio2_9`, `GameInput`, `Bink2Scarlett`, `amd_fidelityfx_loader_xbox`, `amd_fidelityfx_upscaler_xbox`, `libHttpClient.GDK`, `XCurl`.
  - **GDK Runtime:** `InitializeApiImpl`/`Ex`/`Ex2`, app lifecycle notifications, **14** `QueryApiImpl` COM tables, persistent `XGameSave`, offline `XUser`/`Xbl*` XSAPI/`XWinRT*`.
  - **Console Memory & CPU:** `XMemAllocatePhysicalPages`/`Free`/`Map`/`Scatter` (`CreateFileMappingW` + `MEM_RESERVE_PLACEHOLDER`/`MapViewOfFile3`), `XMemVirtualQuery`, `XMemGetWorkingSetStatistics`, `XMemTransferMemory`, `UnifiedMemoryManager` (64 KB/4 MB aliasing), and Zen 2 CPU VEH + `cmpxchg16b` self-patching (`src/loader/console_insn.cpp`).
- **Tier 3 (In Progress):**
  - **RDNA2 `XS2` → DXIL Lifter:** **153 of ~469** opcodes lowered (`src/gpu/rdna2_lifter.cpp`: Scalar/Vector ALU, Wave/Cross-Lane `WAVE_OPS`, and `addrspace(3)` LDS `ds_*`), Compute Shaders emit SM 6.6 / `dx.version` 1.6, validated with `dxil.dll` in `test_shader_pipeline`.
  - **Zen 2 Self-Patching:** Done (`CLWB`, `MONITORX`/`MWAITX`, 12-byte `CLZERO` loop RWX stub).
  - **Vulkan Bridge:** Dynamic `vulkan-1`/`libvulkan` loader + `VkDevice`/buffer round-trip + `d3d12_xs` synthetic dispatch bridge (`src/gpu/vulkan_backend.cpp`).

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
   - **Track 1 (Batch 1E/1F):** Buffer/image/global (`buffer_load_format`/`store_format`/`atomic`, `image_sample_*`, `image_gather4*`, `global_*`) and paired FP16 ops in `src/gpu/rdna2_lifter.cpp` (ref: `mandy-main/d3d12/crates/leonida-shader/src/emit/lower.rs`).
   - **Track 5:** Port full multi-stream `BCPack` rANS entropy decoder from `mandy-main/third_party/bcpack-rs/src/{rans.rs,tables.rs}` and `leonida-formats/src/bcpack.rs` into `src/shims/dstorage_shim.cpp`.
   - **Track 2 & Track 4:** Add `MEM_WRITE_WATCH` dirty-page tracking + shadow-buffer sync in `src/shims/d3d12_xs_shim.cpp` (ref: `leonida-gpu/src/{watch.rs,shadow.rs}`), and wire `XboxBvhBuilder` `BuildRaytracingAccelerationStructure*` / `Rehydrate*` to `ID3D12Device5` (ref: `leonida-gpu/src/hwrt.rs`).
4. **Verify & Update Checkpoints:**
   - Add unit tests in `tests/` and verify **100% CTest pass** (`dxil.dll` validation for shader changes).
   - Update [docs/TIER3_PROGRESS.md](docs/TIER3_PROGRESS.md), [docs/HANDOFF.md](docs/HANDOFF.md), and this `AGENT.md` if major milestones change.
   - Run `python tools/generate_status.py --build-dir build`, commit, push your branch, and open a PR against `main`.

---

## 4. Non-Negotiable Rules

- **Never** add proprietary Microsoft/Xbox binaries, retail keys, or commercial game strings/tables/addresses into the repo.
- **Never** mark tests or CI as passing without running CTest after your final edit.
- **Keep docs honest:** Clearly distinguish real-title verified behavior from offline/synthetic HLE shims.
