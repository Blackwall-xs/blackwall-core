# Blackwall — AAA Title Readiness Tracker (0% → 100%)

**Updated:** 2026-12-04  
**Base Branch:** `main` (`3b8deee`)  
**Current Overall Progress:** **66.1%** (weighted across non-GPU foundation + GPU/shader rendering stack)  
**Test Baseline:** **31/31** CTest targets passing (`100%`, measured 2026-12-05)  
**Reference Material:** none in this tree — behaviour is established from the ISA and API documentation, our own runs and retail-data test vectors (see `CONTRIBUTING.md` §4)

This file is the **single source of truth** for driving Blackwall from its current foundation (`66.1%`) to **100% AAA Gen9 title readiness**. Every AI agent and contributor must work strictly through **GitHub Issues + Pull Requests** (`#13`–`#26`) following the protocol below.

---

## 1. Weighted Progress Summary

| Phase | Weight | Current Completion | Weighted Contribution | Primary Scope |
| :--- | :---: | :---: | :---: | :--- |
| **Phase A — Non-GPU Runtime & Tier 1/2 Foundation** | **35%** | **100%** | **35.0%** | PE loader, 18 DLL shims, GDK (`XUser`/`XGameSave`/`XAsync`), `XMem`, `DirectStorage`/`GDeflate`/`BCPack`, `XAudio2`/`XMA2`, `GameInput`, 75 HLE hooks, Zen 2 self-patching |
| **Phase B — RDNA2 → DXIL Shader Lifter Parity** | **25%** | **73%** | **18.3%** | ~300+ lowered opcodes (Batches 1A–1F, PRs `#5`–`#10`, `#12`: SMEM, `v_interp_*`, `createHandleFromBinding`, RayQuery, `v_cmpx_*`, `v_dot*`, mesh, `_f64`, `scratch_*` spill) |
| **Phase C — Live `D3D12.X` Descriptor Heaps & Bindless** | **15%** | **45%** | **6.75%** | Raw 32/64B descriptor & sampler decoders (`coherence.cpp`), live descriptor-heap translation, bindless root signatures, PSO cache |
| **Phase D — Full Unified-Memory Coherence & GPU Safety** | **15%** | **20%** | **3.0%** | `WriteWatch`/`ShadowBuffers` helpers, per-draw dirty sync, tiled textures, GPU indirect clamping, DXR GPU geometry sanitization |
| **Phase E — Cross-Platform Vulkan & AAA Title Bring-Up** | **10%** | **30%** | **3.0%** | `VulkanBackend` ABI/resources/descriptors/barriers, live PSO/swapchain test, `Bink 2.2` bitstream, TDR hardening & real-title bring-up |
| **Total AAA Title Readiness** | **100%** | — | **66.1%** | `sum(Weight * Phase Completion)` |

> **Formula:** When you finish a PR stage, mark its checkbox `[x]`, update its phase's completion percentage and weighted contribution above, recalculate **Total AAA Title Readiness**, and commit those doc updates in the same PR.

---

## 2. Detailed Stage Checklist (Ordered PR Queue)

### Phase A — Non-GPU Runtime & Tier 1/2 Foundation (35% weight — 100% complete)
- [x] **A1 — PE Loader, Import Router & GDK Runtime:** 18 DLL shims, `InitializeApiImplEx2`, 14 `QueryApiImpl` COM tables, `XUser`, `XGameSave`, `XAsync`/`XTaskQueue` (`31/31` CTest).
- [x] **A2 — Console Memory, Storage, Audio & Input:** `XMemAllocatePhysicalPages`/aliasing, `GDeflate`, `BCPack` multi-lane rANS (BC1–BC7), `XMA2` MDCT decoder, `XAudio2`, `GameInput`.
- [x] **A3 — Host HLE & Zen 2 Self-Patching:** 75 Win32/CRT/Net/Registry/RPC hooks (`src/runtime/hle_api.cpp`), `cmpxchg16b` inline patching (`CLWB`, `MONITORX`/`MWAITX`, 12-byte `CLZERO`).

### Phase B — RDNA2 → DXIL Shader Lifter Parity (25% weight — 73% complete)
- [x] **B0 — Batches 1A–1F + PRs #5–#9 (`main` `aa16ad1`):** **284** lowered opcodes (**243** of the **468** ISA opcodes), SMEM `s_load_dword*`, PS `v_interp_*`, full `dxil.dll`-validated sampled PS, compute `dx.op.createHandleFromBinding`, `dxil.dll`-valid RayQuery (`allocateRayQuery`/`Proceed`/`StateScalar`), `v_cmpx_*` exec mask, `v_dot*`/SAD/permute, mesh `ms_6_5`, `dxil::BitcodeModule::Optimize()`.
- [x] **B1 — 64-bit Float Forms (`n/rdna2-f64-forms`, PR #10 merged):** `_f64` arithmetic, conversions, and comparisons + `dxil.dll` validation (`test_shader_pipeline` test 26). *(10% of Phase B)*
- [x] **B2 — Register Spill & Reload (`n/rdna2-scratch-spill`, PR #12 merged):** Lowered 20 `scratch_*` / `s_scratch_*` opcodes to UAV spill arena register 1 (`test_shader_pipeline` test 27) + SM 6.2 bump + rawBufferStore fixes. *(8% of Phase B)*
- [ ] **B3 — Full CFG Structuring ([Issue #13](https://github.com/Blackwall-6/blackwall-core/issues/13), `n/rdna2-cfg-structure`):** Arbitrary control-flow structuring for nested loops, early breaks/continues, and divergent `exec` branches. *(~10% of Phase B)*
- [ ] **B4 — Wave64 Emulation & Cross-Lane ([Issue #14](https://github.com/Blackwall-6/blackwall-core/issues/14), `n/rdna2-wave64-permlane`):** Wave64-on-Wave32 emulation, `v_permlane16_b32` / `v_permlanex16_b32`, and DPP modifiers. *(~7% of Phase B)*
- [ ] **B5 — 64-bit Integer Vector & Opcode Tail ([Issue #15](https://github.com/Blackwall-6/blackwall-core/issues/15), `n/rdna2-i64-and-tail`):** `_i64`/`_u64` vector arithmetic/compares, remaining ISA opcodes (~190 gaps, `v_div_*`, `_d16` scratch). *(~6% of Phase B)*
- [ ] **B6 — Full DXIL Optimizer & Mesh PSV0 Parity ([Issue #16](https://github.com/Blackwall-6/blackwall-core/issues/16), `n/rdna2-dxil-opt-full`):** Expand `dxil::BitcodeModule::Optimize()` and complete mesh primitive-output / PSV0 parity. *(~4% of Phase B)*

### Phase C — Live `D3D12.X` Descriptor Heaps & Bindless Translation (15% weight — 45% complete)
- [x] **C0 — Console Descriptor & Sampler Decoders (`coherence.cpp`):** `DecodeConsoleDescriptor` (32/64B) and `DecodeConsoleSampler` verified in `test_tier3_runtime`. *(15% of Phase C)*
- [x] **C1 — Wire Console Descriptor Heap Translation ([Issue #17](https://github.com/Blackwall-6/blackwall-core/issues/17), `n/d3d12-descriptor-heap-wire`):** `DecodeConsoleDescriptor` and `DecodeConsoleSampler` are called by `D3D12XboxWriteConsoleDescriptor` / `D3D12XboxWriteConsoleSampler` in `d3d12_xs_shim.cpp` and write the host view or sampler into a live heap; the element arithmetic and constant-buffer limits are `TranslateConsoleBufferView` / `TranslateConsoleConstantBufferView` in `coherence.cpp`, verified in `test_d3d12_console_descriptor`. *(30% of Phase C)*
- [ ] **C2 — Live Bindless Tables & Root Signature Remapping ([Issue #18](https://github.com/Blackwall-6/blackwall-core/issues/18), `n/d3d12-bindless-root-sig`):** Translate GPU-written descriptor tables, bindless SRV/UAV/CBV/Sampler heaps, and root parameters before draws/dispatches. *(~40% of Phase C)*
- [ ] **C3 — PSO & Shader Disk Cache / Warm-Up ([Issue #19](https://github.com/Blackwall-6/blackwall-core/issues/19), `n/d3d12-pipeline-library`):** Implement pipeline library serialization and shader translation disk cache. *(~15% of Phase C)*

### Phase D — Full Unified-Memory Coherence & GPU Safety (15% weight — 20% complete)
- [x] **D0 — Coherence Building Blocks & CPU Indirect Clamp (`coherence.cpp`, `d3d12_xs_shim.cpp`):** `WriteWatch` (`MEM_WRITE_WATCH = 0x00200000`), `ShadowBuffers`, and CPU `CmdListExecuteIndirect` clamping verified in `test_tier3_runtime` & `test_d3d12_xs_abi`. *(20% of Phase D)*
- [ ] **D1 — Per-Draw Shadow Sync ([Issue #20](https://github.com/Blackwall-6/blackwall-core/issues/20), `n/d3d12-shadow-draw-sync`):** Hook `ShadowBuffers` + `WriteWatch` into placed/committed resources, `ExecuteCommandLists` dirty upload, and post-signal GPU readback. *(~30% of Phase D)*
- [ ] **D2 — Placed & Tiled Texture Coherence ([Issue #21](https://github.com/Blackwall-6/blackwall-core/issues/21), `n/d3d12-tiled-texture-sync`):** Subresource dirty-page sync, console-to-PC texture detiling updates, and tiled/reserved resource coherence. *(~20% of Phase D)*
- [ ] **D3 — GPU Compute Indirect Clamping ([Issue #22](https://github.com/Blackwall-6/blackwall-core/issues/22), `n/d3d12-gpu-indirect-clamp`):** Dispatch a GPU compute clamping pass for `DEFAULT`-heap (GPU-written) indirect argument buffers in `CmdListExecuteIndirect`. *(~15% of Phase D)*
- [ ] **D4 — GPU-Side DXR Sanitization & Live BLAS/TLAS ([Issue #23](https://github.com/Blackwall-6/blackwall-core/issues/23), `n/dxr-gpu-sanitize`):** Handle `DEFAULT`-heap geometry buffers (`clamp_ib` / `copy_vb`) in `XboxBvhBuilder` and add a live BLAS/TLAS build/copy/rehydrate test. *(~15% of Phase D)*

### Phase E — Cross-Platform Vulkan & AAA Title Bring-Up (10% weight — 30% complete)
- [x] **E0 — `VulkanBackend` Core Bring-Up (`vulkan_backend.cpp`):** Fixed ABI structs, extensions (`surface`/`swapchain`/`dynamic_rendering`), and `VkPipelineRenderingCreateInfo`; verified buffer/descriptor/barrier submission in `test_vulkan_backend` & `test_tier3_runtime`. *(30% of Phase E)*
- [ ] **E1 — Live Vulkan PSO & Swapchain Test ([Issue #24](https://github.com/Blackwall-6/blackwall-core/issues/24), `n/vulkan-pso-swapchain-test`):** Execute a real SPIR-V compute/graphics pipeline and Win32 swapchain lifecycle test in `test_vulkan_backend`. *(~15% of Phase E)*
- [ ] **E2 — `Bink 2.2` Bitstream & `XAudio2` Effects ([Issue #25](https://github.com/Blackwall-6/blackwall-core/issues/25), `n/bink2-bitstream`):** Full `Bink 2.2` DCT/wavelet video decoding and `XAudio2` submix/effect forwarding. *(~20% of Phase E)*
- [ ] **E3 — Real-Title Bring-Up & TDR Hardening ([Issue #26](https://github.com/Blackwall-6/blackwall-core/issues/26), `n/title-bringup-tdr`):** Missing `D3D12.X` vtable slot telemetry, TDR/device-removal recovery, shader/descriptor edge-case fixes, and verified Gen9 title boot-to-rendered-frame. *(~35% of Phase E)*

---

## 3. AI Operating Protocol (Mandatory Blackwall-6 Issues + PRs Only)

1. **Always inspect open Issues & PRs first, and claim before coding:**
   ```bat
   gh issue list -R Blackwall-6/blackwall-core --label ready --state open
   gh pr list -R Blackwall-6/blackwall-core --state open
   git fetch origin
   ```
   - Never start work on an issue that is already assigned or labeled `in-progress`, and never push directly to `main` or another contributor's branch.
   - Claim your chosen issue before making edits:
     ```bat
     gh issue edit <number> -R Blackwall-6/blackwall-core --add-assignee <you> --remove-label ready --add-label in-progress
     ```
2. **Branch cleanly from `origin/main`:**
   - Use the exact branch name listed for that stage (`n/<slug>`, `v/<slug>`, `fix/<slug>`, `docs/<slug>`).
   - Keep each PR small and focused (**~400 changed LOC target**). Do not mix unrelated refactoring with new behaviour.
3. **Strict hygiene (enforced by CI `pr-hygiene`):**
   - **Never** include proprietary Microsoft/Xbox binaries, retail keys, or commercial game strings/tables/addresses/assets.
   - **Never** include user home-directory absolute paths anywhere in diffs, docs, commit messages, or PR descriptions.
   - Include a `Co-Authored-By:` trailer in AI commits.
4. **Verify before opening a PR:**
   - Build under Visual Studio x64 (`vcvars64.bat`) + Ninja and run `ctest --test-dir build --output-on-failure` (**100% pass required**).
   - Add targeted unit tests in `tests/` (`dxil.dll` validation for shader stages).
   - Update `docs/AAA_READINESS.md` (check `[x]`, update phase % and total %) in the same PR.
5. **Open the PR with the full template & issue link:**
   - Fill every section of `.github/pull_request_template.md` (`## PR class`, `## What this change proves`, `## What it does not prove`, `## Local gates`, `## Ran in the game`, `## Verdict`, `## Task`).
   - Put `Closes #<number>` in `## Task` (enforced by `pr-hygiene` CI; only trivial Class A docs may use `no task`).
   - Request review from the other maintainers (`--reviewer 7lokii,MarcosJava24`).
