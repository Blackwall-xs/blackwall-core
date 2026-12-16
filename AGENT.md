# AGENT.md — Blackwall AI Checkpoint & Continuation Guide

**Updated:** 2026-12-05  
**Repository:** `Blackwall-xs/blackwall-core` (GPL-3.0-or-later)  
**Default Branch:** `main` (branch from `origin/main`; this guide pins no commit)  
**Reference Material:** none in this tree — behaviour is established from the ISA and API documentation, our own runs and retail-data test vectors (see `CONTRIBUTING.md` §4). Blackwall's core authorisation covers this repository only, never another project (see `docs/PROVENANCE.md`).  
**Planning Record:** in this tree, under `docs/plan/` (plan, glossary, studies `E1`–`E6`, ADRs `0001`–`0004`). The planning repository `Blackwall-xs/blackwall-plan-tasks` was folded in and is archived; see `docs/plan/README.md`

---

## 1. Where Things Stand Right Now

- **Tier 1 & Tier 2:** Complete and verified on `main` (`64/64` CTest targets passing on 2026-12-07, `426` tracked exports).
  - **18 DLL Shims:** `xgameruntime`, `xmem`, `d3d12_xs`, `xg_xs`, `XboxBvhBuilder` (8 C + 12 MSVC-mangled C++ ABI exports), `dstorage`, `dstorage_xs`, `xcrdapi`, `AcpHal`, `xapu`, `chad`, `xaudio2_9`, `GameInput`, `Bink2Scarlett`, `amd_fidelityfx_loader_xbox`, `amd_fidelityfx_upscaler_xbox`, `libHttpClient.GDK`, `XCurl`.
  - **GDK Runtime:** `InitializeApiImpl`/`Ex`/`Ex2`, app lifecycle notifications, **14** `QueryApiImpl` COM tables, persistent `XGameSave`, offline `XUser`/`Xbl*` XSAPI (profile, presence, achievements, statistics, multiplayer session state) and `XWinRT*` HSTRING plus offline activation factories (20 built-in classes, each projecting onto a typed offline interface), and the XPackage mount/chunk/install-monitor/write-stats and XNetworking slots (#151).
  - **Console Memory & CPU:** `XMemAllocatePhysicalPages`/`Free`/`Map`/`Scatter` (`CreateFileMappingW` + `MEM_RESERVE_PLACEHOLDER`/`MapViewOfFile3`), `XMemVirtualQuery`, `XMemGetWorkingSetStatistics`, `XMemTransferMemory`, `UnifiedMemoryManager` (64 KB/4 MB aliasing), and Zen 2 CPU VEH + `cmpxchg16b` self-patching (`src/loader/console_insn.cpp`).
- **Overall AAA Title Readiness: 100.0% (see [docs/AAA_READINESS.md](docs/AAA_READINESS.md))** — scaffolding and synthetic-test coverage, not a title run:
  - **RDNA2 `XS2` → DXIL Lifter (Phase B — 100% of its stages):** **468 of the 468 GFX10 opcodes the tracker counts**, including SMEM `s_load_dword*`, PS `v_interp_*`, full `dxil.dll`-validated sampled PS, compute `dx.op.createHandleFromBinding`, `dxil.dll`-valid RayQuery, `v_cmpx_*`, `v_dot*`/SAD/permute, mesh `ms_6_5`, `dxil::BitcodeModule::Optimize()`, 64-bit float `_f64` forms, the `scratch_*` spill opcodes, the `_i64`/`_u64` tail with the division sequence, control-flow structuring, DPP/Wave64 lanes and SM 6.6 waterfall heaps, and issue `#141`'s 75-form ALU remainder (the immediate, bit-scan and broadcast scalars, the `frexp` split, the SAD family, the medians and the mixed FMA) with the explicit `LiftReport::unsupported_opcodes` report that replaced the silent zero fallback. Stage F25 (`#142`) added irreducible CFG structurisation, bounded `s_setpc_b64` dispatch and subroutine returns, pixel discard with `s_wqm` quad helper lanes, the Wave64->Wave32 retry cascade and pixel-shader heap-index scalarization, and stage F41 (`#171`) closed the families the tracker still counted: the quad SAD forms, the hardware's 2/pi reduction for `v_trig_preop_f64`, the wave-mode and register-file scalars, the cube-map helpers and the 64-bit and `_src2` group-shared forms. **Next open:** the forms outside that count (the relative-index family, the wave-mask writes, the device-wide wave sync, the group-shared queue counters and the VOP3-encoded f16 interpolation forms), which `LiftReport::unsupported_opcodes` names; the tracker is `docs/TIER3_PROGRESS.md`.
  - **GPU Memory Coherence & Descriptors (`coherence.cpp`, `d3d12_xs_shim.cpp`):** `WriteWatch`/`ShadowBuffers` with per-draw and tiled sync, console descriptor/sampler heap translation, the bindless root-signature path, CPU and GPU `ExecuteIndirect` clamping, the lifted DXIL and pipeline-library disk caches (`test_d3d12_*`).
  - **`XboxBvhBuilder` Hardware DXR (`xbox_bvh_builder_shim.cpp`):** `ID3D12Device5` build/copy/rehydrate, GPU `clamp_ib`/`copy_vb` and a live BLAS/TLAS walk (`test_dxr_gpu_sanitize`).
  - **`BCPack`, Win32/CRT/Net/Reg HLE, Zen 2:** Verified on `main` (`test_tier3_runtime`, `test_tier12_parity`, `test_dstorage_guest`).
  - **`VulkanBackend` (`vulkan_backend.cpp`):** Live buffer/descriptor/barrier submission, SPIR-V graphics and compute pipelines drawn and read back, and a Win32 swapchain acquired and presented (`test_vulkan_backend`); the runner itself still presents through D3D12 on Windows.
  - **Out of scope (ADR 0003):** retail XVC/XVD key and licence acquisition, and live Xbox Live sign-in/matchmaking/WinRT activation. They are labelled in the status dashboard and excluded from its coverage denominator.

---

## 2. Exact Build, Test & Status Commands (Windows)

Always initialize Visual Studio 18 x64 (`vcvars64.bat`) and use single-config **Ninja**:

```bat
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul && "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" --build build && "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\ctest.exe" --test-dir build --output-on-failure'
```

After adding exports, tests, or Tier 3 milestones, update the figures of record in `docs/TIER3_PROGRESS.md` and then regenerate `docs/status.svg`, `docs/status.html`, and `README.md`:

```bat
python tools/generate_status.py
python tools/check_gates.py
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
   - **Next Shader Stage (`Batch 1G` remainder):** the `_f64` rounding and root forms, `v_cmp_class_*_f64`, `v_ldexp_*`/`v_trig_preop_f64`, the matrix/`qsad` families and the `flat_*` address space. Every other stage `A1`–`A3`, `B1`–`B6`, `C1`–`C3`, `D1`–`D4`, `CORE-E1`–`CORE-E3`, `F1`, `F3` and `F4` is landed.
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
