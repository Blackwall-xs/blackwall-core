# AGENT.md — Blackwall AI Checkpoint & Continuation Guide

**Updated:** 2026-12-05  
**Repository:** `Blackwall-xs/blackwall-core` (GPL-3.0-or-later)  
**Default Branch:** `main` (branch from `origin/main`; this guide pins no commit)  
**Reference Material:** none in this tree — behaviour is established from the ISA and API documentation, our own runs and retail-data test vectors (see `CONTRIBUTING.md` §4). The ScarlettX base authorisation covers that base only, never another project (see `docs/PROVENANCE.md`).  
**Planning Repo:** `Blackwall-xs/blackwall-plan-tasks` (plan, studies `E1`–`E6`, ADRs, `tools/check-gates.ps1`)

---

## 1. Where Things Stand Right Now

- **Tier 1 & Tier 2:** Complete and verified on `main` (`40/40` CTest targets passing on 2026-12-08, `370` tracked exports).
  - **18 DLL Shims:** `xgameruntime`, `xmem`, `d3d12_xs`, `xg_xs`, `XboxBvhBuilder` (8 C + 12 MSVC-mangled C++ ABI exports), `dstorage`, `dstorage_xs`, `xcrdapi`, `AcpHal`, `xapu`, `chad`, `xaudio2_9`, `GameInput`, `Bink2Scarlett`, `amd_fidelityfx_loader_xbox`, `amd_fidelityfx_upscaler_xbox`, `libHttpClient.GDK`, `XCurl`.
  - **GDK Runtime:** `InitializeApiImpl`/`Ex`/`Ex2`, app lifecycle notifications, **14** `QueryApiImpl` COM tables, persistent `XGameSave`, offline `XUser`/`Xbl*` XSAPI (profile, presence, achievements, statistics, multiplayer session state) and `XWinRT*` HSTRING plus offline activation factories (20 built-in classes).
  - **Console Memory & CPU:** `XMemAllocatePhysicalPages`/`Free`/`Map`/`Scatter` (`CreateFileMappingW` + `MEM_RESERVE_PLACEHOLDER`/`MapViewOfFile3`), `XMemVirtualQuery`, `XMemGetWorkingSetStatistics`, `XMemTransferMemory`, `UnifiedMemoryManager` (64 KB/4 MB aliasing), and Zen 2 CPU VEH + `cmpxchg16b` self-patching (`src/loader/console_insn.cpp`).
- **Overall AAA Title Readiness: 61.6% (see [docs/AAA_READINESS.md](docs/AAA_READINESS.md)):**
  - **RDNA2 `XS2` → DXIL Lifter (Phase B — 73%):** **300+** lowered opcodes including SMEM `s_load_dword*`, PS `v_interp_*`, full `dxil.dll`-validated sampled PS, compute `dx.op.createHandleFromBinding`, `dxil.dll`-valid RayQuery, `v_cmpx_*`, `v_dot*`/SAD/permute, mesh `ms_6_5`, `dxil::BitcodeModule::Optimize()`, 64-bit float `_f64` forms (PR `#10`), and 20 `scratch_*` / `s_scratch_*` spill opcodes (PR `#12`). **Next open issues:** `#13` (`B3` CFG structuring), `#14` (`B4` Wave64 / `v_permlane`), `#15` (`B5` `_i64`/`_u64` & opcode tail), `#16` (`B6` DXIL opt & mesh PSV0).
  - **GPU Memory Coherence & Descriptors (`coherence.cpp`, `d3d12_xs_shim.cpp`):** Core `WriteWatch` / `ShadowBuffers` / `DecodeConsoleDescriptor` / `DecodeConsoleSampler` / CPU `ExecuteIndirect` clamping verified in `test_tier3_runtime`. **Major gaps left:** live console descriptor-heap / bindless root-signature translation, GPU compute-shader indirect clamping for `DEFAULT`-heap buffers, and full per-draw/tiled texture coherence.
  - **`XboxBvhBuilder` Hardware DXR (`xbox_bvh_builder_shim.cpp`):** `ID3D12Device5` scaffolding verified (`test_tier12_parity`); GPU `clamp_ib`/`copy_vb` and live BLAS/TLAS execution test remain.
  - **`BCPack`, Win32/CRT/Net/Reg HLE, Zen 2:** Verified on `main` (`test_tier3_runtime`, `test_tier12_parity`).
  - **`VulkanBackend` (`vulkan_backend.cpp`):** Core ABI/extension bugs fixed and live buffer/descriptor/barrier submission verified (`test_tier3_runtime`, `test_vulkan_backend`); live SPIR-V PSO + Win32 swapchain test remains.

---

## 2. Exact Build, Test & Status Commands (Windows)

Always initialize Visual Studio 18 x64 (`vcvars64.bat`) and use single-config **Ninja**:

```bat
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul && "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" --build build && "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\ctest.exe" --test-dir build --output-on-failure'
```

After adding exports, tests, or Tier 3 milestones, regenerate `docs/status.svg`, `docs/status.html`, and `README.md`:

```bat
python tools/generate_status.py --build-dir build
```

---

## 3. How to Continue Work (Issues + PRs Only)

1. **Read the AAA tracker & rules first:** [docs/AAA_READINESS.md](docs/AAA_READINESS.md) (weighted 0% → 100% roadmap + issue links `#13`–`#26`), [CONTRIBUTING.md](CONTRIBUTING.md), and [docs/TIER3_PROGRESS.md](docs/TIER3_PROGRESS.md).
2. **Claim an unassigned `ready` GitHub issue before coding:**
   ```bat
   gh issue list -R Blackwall-xs/blackwall-core --label ready --state open
   gh pr list -R Blackwall-xs/blackwall-core --state open
   gh issue edit <number> -R Blackwall-xs/blackwall-core --add-assignee <you> --remove-label ready --add-label in-progress
   ```
   Never push to `main` and never push to someone else's branch.
3. **Pick the next ready stage in `docs/AAA_READINESS.md`:**
   - **Next Shader Stages (Phase B):** `#13` (`B3` `n/rdna2-cfg-structure`), `#14` (`B4` `n/rdna2-wave64-permlane`), `#15` (`B5` `n/rdna2-i64-and-tail`), `#16` (`B6` `n/rdna2-dxil-opt-full`).
   - **Next GPU Runtime Stages (Phases C & D):** `#17` (`C1` `n/d3d12-descriptor-heap-wire`), `#18` (`C2` `n/d3d12-bindless-root-sig`), `#20` (`D1` `n/d3d12-shadow-draw-sync`), `#22` (`D3` `n/d3d12-gpu-indirect-clamp`).
4. **Branch, Verify & Open a Small PR (~400 LOC):**
   - Branch from `origin/main` with the stage's `n/` name, add unit tests in `tests/`, and verify **100% CTest pass** (`dxil.dll` validation for shader changes).
   - Update checkboxes and percentages in [docs/AAA_READINESS.md](docs/AAA_READINESS.md) (plus [docs/TIER3_PROGRESS.md](docs/TIER3_PROGRESS.md) if applicable) in the same PR.
   - Check zero user home-directory absolute paths, fill every section of `.github/pull_request_template.md` with `Closes #<number>` in `## Task`, include `Co-Authored-By:` on AI commits, and request review from `@7lokii` and `@MarcosJava24`.

---

## 4. Non-Negotiable Rules

- **Never** add proprietary Microsoft/Xbox binaries, retail keys, or commercial game strings/tables/addresses into the repo.
- **Never** include user home-directory absolute paths in any committed file, doc, commit message, or PR description.
- **Never** push directly to `main` or mark tests/CI as passing without running CTest after your final edit.
- **Keep docs honest:** Clearly distinguish real-title verified behavior from offline/synthetic HLE shims.
