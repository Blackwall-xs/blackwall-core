# Blackwall — AAA Title Readiness Tracker (0% → 100%)

**Updated:** 2026-12-07  
**Base Branch:** `main` (`63d0f38`, merge of PR `#69` (B6) on top of PR `#68` (D1), PR `#67` (B5), PR `#65` (C2), PR `#66` (CORE-E1), PR `#64` (D4), PR `#63` (B4), PR `#61` (CORE-E2) and the earlier merges)  
**Current Overall Progress:** **92.1%** (weighted across non-GPU foundation + GPU/shader rendering stack)  
**Test Baseline:** **52/52** CTest targets passing (`100%`, measured 2026-12-07 on `63d0f38` with `n/d3d12-tiled-texture-sync` applied: MSVC x64 + Ninja Release build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`, then `ctest --test-dir build --output-on-failure`)  
**Reference Material:** none in this tree — behaviour is established from the ISA and API documentation, our own runs and retail-data test vectors (see `CONTRIBUTING.md` §4)

> **What the percentages cover, and what they do not.** Every phase below scores
> the scaffolding that exists in this tree and is exercised by the synthetic test
> suite, in three parts: the inherited ScarlettX base, the shim and translation
> modules written on top of it, and the unit/integration tests that exercise
> both. It is not a score for a commercial title running. **No title boots,
> draws and stays playable on this runner today**, no frame-rate figure for one
> exists in this repository, and no build is published (ADR 0003 in
> `Blackwall-6/blackwall-plan-tasks/docs/adr/0003-native-runner-no-published-build.md`).
> A phase at 100% means its listed stages have landed and are covered by tests,
> not that a Gen9 title runs end to end.
>
> **Landed since this tracker was written:** core tasks **N1**–**N7** (runner
> setup, PE loader and import routing, the `d3d12_xs` translation layer, XMem
> mapping, the XMem range policy in ADR 0004, the pipeline readiness gate, the
> shader-heap ceiling) and **M1** (the measurement harness, see
> [`BENCHMARKS.md`](BENCHMARKS.md)). They moved the test baseline from `31/31` to
> `40/40` without changing any of the phase percentages below, because they are
> correctness, policy and measurement work rather than new shader, descriptor or
> coherence coverage. **C1** (console descriptor heap wiring on
> `n/d3d12-descriptor-heap-wire`, issue `#17`) added the
> `test_d3d12_console_descriptor` target, lifting the baseline from `40/40` to
> `41/41` and Phase C from `15%` to `45%`. **B3** (control-flow structuring on
> `n/rdna2-cfg-structure`, issue `#13`) added the `test_rdna2_cfg` target,
> taking the baseline from `41/41` to `42/42` and Phase B from `73%` to `83%`.
> **C2** (live bindless tables and root signature remapping on
> `n/d3d12-bindless-root-sig`, issue `#18`) added the
> `test_d3d12_bindless_root_sig` target, taking the baseline from `42/42` to
> `43/43` and Phase C from `45%` to `85%`. **B4** (wave64 emulation, the DPP
> controls and the permlane pair on `n/rdna2-wave64-permlane`, issue `#14`)
> added the `test_rdna2_wave64_dpp` target, taking the baseline from `43/43` to
> `44/44` and Phase B from `83%` to `90%`. **CORE-E2** (`Bink 2.2` bitstream and
> `XAudio2` effects on `n/bink2-bitstream`, issue `#25`) added the
> `test_bink2_bitstream` and `test_xaudio2_effects` targets, taking the baseline
> from `44/44` to `46/46` and Phase E from `30%` to `50%`. **D4** (GPU-side DXR
> geometry sanitization on `n/dxr-gpu-sanitize`, issue `#23`) added the
> `test_dxr_gpu_sanitize` target, taking the baseline from `46/46` to `47/47`
> and Phase D from `20%` to `35%`. **CORE-E1** (live Vulkan pipelines and the
> Win32 swap chain on `n/vulkan-pso-swapchain-test`, issue `#24`) extended
> `test_vulkan_backend` with a live compute dispatch whose results are read back
> and checked, a Win32 surface and swap chain that is acquired, cleared and
> presented, and a graphics pipeline drawn into an offscreen target whose texels
> are read back and checked. It added no new CTest target of its own, so `main`
> registers `47/47` targets and all of them pass, and Phase E moves from `50%`
> to `65%`. All three stages run and pass on the host ICD with no skip. Merging
> `main` into `n/d3d12-bindless-root-sig` keeps the bindless target alongside
> those, so the merged tree registers `48/48` targets and all of them pass.
> Merging that `main` into `n/rdna2-i64-and-tail` keeps the tail target alongside
> those, so the tree this document described registered `49/49` targets and all of
> them passed. **B5** (the 64-bit integer vector family, the division sequence, the
> 16-bit-packed `_d16` accesses and the opcode tail on `n/rdna2-i64-and-tail`,
> issue `#15`) added the `test_rdna2_i64_tail` target, taking the baseline from
> `48/48` to `49/49` and Phase B from `90%` to `95%`. **D1** (per-draw shadow
> buffers and `WriteWatch` sync on `n/d3d12-shadow-draw-sync`, issue `#20`) added
> the `test_d3d12_shadow_draw_sync` target, so `main` registers `50/50` targets
> and Phase D moves from `35%` to `65%`. **B6** (the full DXIL optimizer and mesh
> primitive-output/PSV0 parity on `n/rdna2-dxil-opt-full`, issue `#16`) added the
> `test_rdna2_dxil_opt_mesh` target, taking the baseline from `50/50` to `51/51`
> and Phase B from `95%` to `100%`. **D2** (placed and tiled texture coherence on
> `n/d3d12-tiled-texture-sync`, issue `#21`) added the
> `test_d3d12_tiled_texture_sync` target, so the tree this document describes
> registers `52/52` targets and all of them pass, and Phase D moves from `65%` to
> `85%`.
> The opcode counts quoted per stage
> are the figure recorded at that stage; the batch-by-batch list in
> [`TIER3_PROGRESS.md`](TIER3_PROGRESS.md) is the live tracker.

This file is the **single source of truth** for driving Blackwall from its current foundation (`92.1%`) to **100% AAA Gen9 title readiness**. Every AI agent and contributor must work strictly through **GitHub Issues + Pull Requests** (`#13`-`#26`) following the protocol below.

---

## 1. Weighted Progress Summary

| Phase | Weight | Current Completion | Weighted Contribution | Primary Scope |
| :--- | :---: | :---: | :---: | :--- |
| **Phase A - Non-GPU Runtime & Tier 1/2 Foundation** | **35%** | **100%** | **35.0%** | PE loader, 18 DLL shims, GDK (`XUser`/`XGameSave`/`XAsync`), `XMem`, `DirectStorage`/`GDeflate`/`BCPack`, `XAudio2`/`XMA2`, `GameInput`, 75 HLE hooks, Zen 2 self-patching |
| **Phase B - RDNA2 to DXIL Shader Lifter Parity** | **25%** | **100%** | **25.0%** | 294 of the 468 GFX10 opcodes the tracker counts (Batches 1A-1G, PRs `#5`-`#10`, `#12`: SMEM, `v_interp_*`, `createHandleFromBinding`, RayQuery, `v_cmpx_*`, `v_dot*`, mesh, `_f64`, `scratch_*` spill), the control-flow structuring of stage B3 (dominators, natural loops and their nesting, execution-mask data flow), the cross-lane work of stage B4 (the DPP16/DPP8 controls, `v_permlane16_b32`/`v_permlanex16_b32`, wave64-on-wave32 emulation) and the 64-bit integer vector family, division sequence, `_d16` accesses and opcode tail of stage B5 |
| **Phase C - Live `D3D12.X` Descriptor Heaps & Bindless** | **15%** | **85%** | **12.8%** | Raw 32/64B descriptor & sampler decoders (`coherence.cpp`), live descriptor-heap translation, bindless descriptor tables and root signature remapping, PSO cache |
| **Phase D - Full Unified-Memory Coherence & GPU Safety** | **15%** | **85%** | **12.8%** | `WriteWatch`/`ShadowBuffers` helpers, the per-submission copy of a buffer's dirty pages and the readback that follows it, tiled textures, GPU indirect clamping, DXR GPU geometry sanitization |
| **Phase E - Cross-Platform Vulkan & AAA Title Bring-Up** | **10%** | **65%** | **6.5%** | `VulkanBackend` ABI/resources/descriptors/barriers, live PSO/swapchain test, `Bink 2.2` bitstream, TDR hardening & real-title bring-up |
| **Total AAA Title Readiness** | **100%** | - | **92.1%** | `sum(Weight * Phase Completion)` |

> **Rounding:** each contribution is the phase weight times the phase completion,
> rounded half up to one decimal, and the total is the sum of that column, so it
> adds up exactly: `35.0 + 25.0 + 12.8 + 12.8 + 6.5 = 92.1` (the unrounded weighted
> sum is `35.0 + 25.0 + 12.75 + 12.75 + 6.5 = 92.0`).

> **Formula:** When you finish a PR stage, mark its checkbox `[x]`, update its phase's completion percentage and weighted contribution above, recalculate **Total AAA Title Readiness**, and commit those doc updates in the same PR.

---

## 2. Detailed Stage Checklist (Ordered PR Queue)

### Phase A — Non-GPU Runtime & Tier 1/2 Foundation (35% weight — 100% complete)
- [x] **A1 — PE Loader, Import Router & GDK Runtime:** 18 DLL shims, `InitializeApiImplEx2`, 14 `QueryApiImpl` COM tables, `XUser`, `XGameSave`, `XAsync`/`XTaskQueue` (`40/40` CTest).
- [x] **A2 — Console Memory, Storage, Audio & Input:** `XMemAllocatePhysicalPages`/aliasing, `GDeflate`, `BCPack` multi-lane rANS (BC1–BC7), `XMA2` MDCT decoder, `XAudio2`, `GameInput`.
- [x] **A3 — Host HLE & Zen 2 Self-Patching:** 75 Win32/CRT/Net/Registry/RPC hooks (`src/runtime/hle_api.cpp`), `cmpxchg16b` inline patching (`CLWB`, `MONITORX`/`MWAITX`, 12-byte `CLZERO`).

### Phase B — RDNA2 → DXIL Shader Lifter Parity (25% weight — 100% complete)
- [x] **B0 — Batches 1A–1F + PRs #5–#9 (`main` `aa16ad1`):** **284 lowered instruction forms (243 of the 468 GFX10 opcodes)**, SMEM `s_load_dword*`, PS `v_interp_*`, full `dxil.dll`-validated sampled PS, compute `dx.op.createHandleFromBinding`, `dxil.dll`-valid RayQuery (`allocateRayQuery`/`Proceed`/`StateScalar`), `v_cmpx_*` exec mask, `v_dot*`/SAD/permute, mesh `ms_6_5`, `dxil::BitcodeModule::Optimize()`.
- [x] **B1 — 64-bit Float Forms (`n/rdna2-f64-forms`, PR #10 merged):** `_f64` arithmetic, conversions, and comparisons + `dxil.dll` validation (`test_shader_pipeline` test 26). *(10% of Phase B)*
- [x] **B2 — Register Spill & Reload (`n/rdna2-scratch-spill`, PR #12 merged):** Lowered 20 `scratch_*` / `s_scratch_*` opcodes to UAV spill arena register 1 (`test_shader_pipeline` test 27) + SM 6.2 bump + rawBufferStore fixes. *(8% of Phase B)*
- [x] **B3 — Full CFG Structuring ([Issue #13](https://github.com/Blackwall-6/blackwall-core/issues/13), `n/rdna2-cfg-structure`, PR #59):** `src/gpu/rdna2_cfg.cpp` structures the graph before anything is lowered — dominators, natural loops with every latch that returns to the header, the body, the blocks a loop leaves from, the preheader and the nesting — and refuses a graph the lowering cannot follow (a loop entered from more than one block, an indirect `s_setpc_b64` branch) with a stated reason. The lifter emits in that order, and the execution mask is carried as data flow through nested `saveexec`/restore regions, `v_cmpx_*` narrowing and the `vcc` branches instead of one mask per program (`test_rdna2_cfg`, `dxil.dll`-validated). *(~10% of Phase B)*
- [x] **B4 — Wave64 Emulation & Cross-Lane ([Issue #14](https://github.com/Blackwall-6/blackwall-core/issues/14), `n/rdna2-wave64-permlane`):** the lane model lives in `src/gpu/rdna2_isa.cpp` - one table per DPP16 control of the RDNA2 `dpp_ctrl` set (`quad_perm`, `row_shl`/`row_shr`/`row_ror`, `row_mirror`, `row_half_mirror`), the three-bit selectors of DPP8, and `v_permlane16_b32`/`v_permlanex16_b32` - and the lifter turns it into `dx.op.waveReadLaneAt` with the ISA's row and bank masks, its `bound_ctrl` zero for a source lane outside the control's reach, its `fi` fetch of an inactive lane and the destination's own value everywhere else. A DPP modifier rewrites the instruction's first source and nothing else, so a second source that names the same VGPR still reads the thread's own lane. A wave64 program runs on 32-lane host waves by taking its guest lane from the thread's half of its group, keeping the 64-lane masks as data, and refusing with a stated reason the lane-addressed forms two host waves cannot serve, as it refuses the DPP controls RDNA2 does not have, including the gfx11-only `row_share` (`0x150`) and `row_xmask` (`0x160`) (`test_rdna2_wave64_dpp`, `dxil.dll`-validated). *(~7% of Phase B)*
- [x] **B5 — 64-bit Integer Vector & Opcode Tail ([Issue #15](https://github.com/Blackwall-6/blackwall-core/issues/15), `n/rdna2-i64-and-tail`):** 51 instruction forms the fallback used to zero (243 -> 294) and 38 the lowering got wrong (32 64-bit compares that read only the low dword, 6 carry forms that dropped the carry). The 64-bit integer vector family is `v_lshlrev_b64`/`v_lshrrev_b64`/`v_ashrrev_i64` over the register pair, the whole 32-form `v_cmp_*_i64`/`_u64` and `v_cmpx_*_i64`/`_u64` set ordered signed or unsigned over both dwords, `v_add_co_u32`/`v_add_co_ci_u32`/`v_sub_co_u32`/`v_sub_co_ci_u32`/`v_subrev_co_u32`/`v_subrev_co_ci_u32` writing the carry they leave into VCC or the form's own scalar destination, and `v_mad_u64_u32`/`v_mad_i64_i32`. The division sequence is `v_div_scale_f32`/`_f64` (the quotient pulled into the format's normal range, the carry reporting that it was), `v_div_fmas_f32`/`_f64` (multiply and add, the clamp bit taking the 2^64 scale back off) and `v_div_fixup_f32`/`_f64` (the operands' exponents and sign restored, the IEEE division where an operand is zero, subnormal, infinite or not a number). The 24 `_d16` forms of the scratch, global and buffer spaces write one half of a dword and keep the other, and a `_d16_hi` store takes the source's high half. The tail adds `s_not_b32`, `s_ff0_i32_b32`, `s_flbit_i32_b32`, `s_absdiff_i32`, `s_pack_ll/lh/hh_b32_b16`, `s_bitset0_b64`/`s_bitset1_b64`, `s_bfm_b64`, `s_cmp_eq_u64`/`s_cmp_lg_u64`, `v_pack_b32_f16`, `v_mul_lo_i32`, `v_add_nc_i32` and `v_sub_nc_i32`. The rules live as reference statements over plain integers and floats in `src/gpu/rdna2_isa.cpp` (`CompareI64`, `ShiftI64`, `MadI64`, `AbsDiffI32`, `FlbitI32B32`, `Ff0I32B32`, `BitScanLoweringOf`, `DivScale*`, `DivFmas*`, `DivFixup*`, `D16MergeHalf`, `D16StoreBits`) and the lowering is the same arithmetic over DXIL values, which `test_rdna2_i64_tail` checks on both sides, `dxil.dll`-validated. *(~5% of Phase B)*
- [x] **B6 — Full DXIL Optimizer & Mesh PSV0 Parity ([Issue #16](https://github.com/Blackwall-6/blackwall-core/issues/16), `n/rdna2-dxil-opt-full`):** `dxil::BitcodeModule::Optimize()` is a fixpoint over four families of rewrite: CFG cleanup (blocks no path from the entry reaches are dropped and the phi incoming edges that named them go with them), folding (constant folding, the integer identities, the compares whose operands are equal, the selects whose arms or condition decide them and the conditional branches on a constant condition), phi cleanup (a phi with one predecessor or one distinct incoming value becomes that value) and dead-code elimination (pure instructions with no use are erased while stores, atomics, compare-exchanges, loads, every call - barriers, wave operations, resource reads, stage outputs - and terminators stay). `LiftOptions::optimize` runs it before a module is written and `InstructionCount()`/`BlockCount()` report what it removed. A mesh program's per-primitive outputs are now a signature of their own: `dx.op.storePrimitiveOutput.f32` for the parameter exports in targets 48..63, the container's `PSG1` part, the third slot of the entry's signature metadata, the third count of `dx.viewIdState`, and the PSV0 runtime info the validator compares (the declared maxima at bytes 12..16, the per-primitive vector count at byte 26, the output topology at byte 27 and the per-primitive element count at byte 30) - so a mesh container with per-vertex and per-primitive outputs validates with `dxil.dll` whole, which it did not before. The `buffer_store_dwordx2`/`x3`/`x4` store mask is one component per dword, which removes an out-of-range byte count and the dword overlap the old per-count mask wrote (`test_rdna2_dxil_opt_mesh`, `dxil.dll`-validated). *(~5% of Phase B)*

### Phase C — Live `D3D12.X` Descriptor Heaps & Bindless Translation (15% weight — 85% complete)
- [x] **C0 — Console Descriptor & Sampler Decoders (`coherence.cpp`):** `DecodeConsoleDescriptor` (32/64B) and `DecodeConsoleSampler` verified in `test_tier3_runtime`. *(15% of Phase C)*
- [x] **C1 — Wire Console Descriptor Heap Translation ([Issue #17](https://github.com/Blackwall-6/blackwall-core/issues/17), `n/d3d12-descriptor-heap-wire`):** `DecodeConsoleDescriptor` and `DecodeConsoleSampler` are called by `D3D12XboxWriteConsoleDescriptor` / `D3D12XboxWriteConsoleSampler` in `d3d12_xs_shim.cpp` and write the host view or sampler into a live heap; the element arithmetic and constant-buffer limits are `TranslateConsoleBufferView` / `TranslateConsoleConstantBufferView` in `coherence.cpp`, verified in `test_d3d12_console_descriptor`. *(30% of Phase C)*
- [x] **C2 — Live Bindless Tables & Root Signature Remapping ([Issue #18](https://github.com/Blackwall-6/blackwall-core/issues/18), `n/d3d12-bindless-root-sig`):** `D3D12XboxPlanBindlessRootSignature` remaps a console root signature onto the host's, keeping the console's slot order and holding every parameter to the host's 64-DWORD budget, root-constant ceiling and register windows; `D3D12XboxCreateBindlessRootSignature` builds the host signature with a descriptor table per bindless parameter. `D3D12XboxStageConsoleDescriptorTable` decodes a table of 32/64-byte console descriptors into a live heap (resolving each address against `D3D12XboxRegisterResourceRange`, so a table entry is a real view), and `D3D12XboxSetRootTable` / `SetRootConstants` / `SetRootDescriptor` bind the console parameters. The bindings are published immediately before `DrawInstanced`, `DrawIndexedInstanced`, `Dispatch` and `ExecuteIndirect` together with the heaps they resolve from, and a table whose heap was written since it was bound is re-resolved at that point. The same publication runs on a guest COM command list: `D3D12XboxGetBindlessRootSignatureObject` hands out the signature object a title sets, and the list's own draw, dispatch and indirect paths publish it before submitting, while a raw table handle the guest recorded is dropped when the list's descriptor heaps are replaced. An untrusted `NumParameters` is refused before any array is sized from it. Verified live on WARP in `test_d3d12_bindless_root_sig`: a compute shader indexes a 4-entry bindless SRV table through a root constant and the dispatch's UAV readback matches the table entries, across a second heap window and a re-staged table. *(~40% of Phase C)*
- [ ] **C3 — PSO & Shader Disk Cache / Warm-Up ([Issue #19](https://github.com/Blackwall-6/blackwall-core/issues/19), `n/d3d12-pipeline-library`):** Implement pipeline library serialization and shader translation disk cache. *(~15% of Phase C)*

### Phase D — Full Unified-Memory Coherence & GPU Safety (15% weight — 85% complete)
- [x] **D0 — Coherence Building Blocks & CPU Indirect Clamp (`coherence.cpp`, `d3d12_xs_shim.cpp`):** `WriteWatch` (`MEM_WRITE_WATCH = 0x00200000`), `ShadowBuffers`, and CPU `CmdListExecuteIndirect` clamping verified in `test_tier3_runtime` & `test_d3d12_xs_abi`. *(20% of Phase D)*
- [x] **D1 — Per-Draw Shadow Sync ([Issue #20](https://github.com/Blackwall-6/blackwall-core/issues/20), `n/d3d12-shadow-draw-sync`):** a buffer on a heap the CPU cannot map that a shader may write gets the CPU's copy of its bytes when the title creates it, in `ProxyCreateCommittedResource`/`ProxyCreatePlacedResource`, and `Map` hands that copy out, so the bytes the title writes are the bytes a shader reads. Before a submission runs, `QueueProxyExecuteCommandLists` copies only the pages the watch reports into the resource through a staging buffer, with the state transitions around them and one fence wait before the staging buffer is reused, then submits the title's own lists, so the copy is ordered before everything that reads it. A buffer the title did not write records no copy at all. The other direction is explicit, because a GPU write is not reported by the host's page watch: `D3D12XboxReadBackShadow` copies the resource's bytes into a readback buffer on a private queue, waits on that queue's fence, and only then answers. The plan of what to copy lives in `PlanShadowUpload`/`PlanShadowReadBack` (`coherence.cpp`): a range that names no byte of the resource is dropped, one that runs past the end is clamped, ranges close enough together are joined, and a plan with too many copies grows its gap instead of dropping a write. A buffer past the runner's own per-resource `8 MiB` or total `64 MiB` ceiling is refused and counted rather than shadowed, and `BLACKWALL_SHADOW_BUFFERS=0` turns the copy off. Verified live on WARP in `test_d3d12_shadow_draw_sync`: a compute dispatch reads an 8 KiB `DEFAULT`-heap buffer the CPU filled through its shadow at offset 4096 and writes a second buffer it never touched; the submission copies exactly the two 4096-byte pages the CPU wrote (not the whole buffer), the CPU reads the shader's `3x + 7` back only through the readback, including a read of a nonzero range on a fresh readback buffer, and a second submission of the same untouched buffers records no copy. What the D3D12 debug layer stored for the run is drained from `ID3D12InfoQueue` and asserted empty, so a barrier or a copy it refuses fails the test. *(30% of Phase D)*
- [x] **D2 — Placed & Tiled Texture Coherence ([Issue #21](https://github.com/Blackwall-6/blackwall-core/issues/21), `n/d3d12-tiled-texture-sync`):** a dirty byte range of a texture's console memory is resolved to the subresources it touches and, inside each, to a box of rows and 4 KB blocks (`xg::DirtySubresources`), so a submission detiles only what the title wrote: a write to the end of a slice is copied as those rows and not as the whole slice, and a mip or array slice nothing was written to is not uploaded at all. The detile and the retile are row-limited (`xg::CopyRowsFromSubresource` / `xg::CopyRowsIntoSubresource`), the copy into the host texture is bounded by that row box, and the two ranges of one texture that name the same subresource are joined into the wider box rather than copied twice. The other direction is `D3D12XboxReadBackTexture`: the host texture's bytes are copied into a readback buffer on a queue of the runner's own, waited for, and retiled into the console's layout in the copy the title writes into, so a CPU read through that address sees what the GPU wrote. `D3D12XboxGetTiledTextureStats` reports the subresources, rows, tiles and bytes each upload carried, the partial subresources, the readbacks, and the tile bookkeeping. A reserved resource is created with the 64 KB-undefined layout the host takes and its tile mapping tracked per tile (`GuestTiledResource`): `UpdateTileMappings` resolves every region against the resource's own tiling (`xg::ResolveTileRegion`) and every range against the tiles the pool holds, refuses a region or a range the two cannot serve without passing it on, and applies what is left to the mapping in the resource's tile order, with `D3D12_TILE_RANGE_FLAG_NULL`, `SKIP` and `REUSE_SINGLE_TILE` handled as the null, keep and single-tile backings they are; the tile pool's host heap is made on the first mapping, and `CopyTiles` checks the region and the source buffer's size before the copy is recorded. `BLACKWALL_TEXTURE_DETILE=0` turns the detile off, which is how a run shows the copy is what puts the console's bytes in front of a shader. Verified live on WARP in `test_d3d12_tiled_texture_sync`: a 4 KB-swizzled 32x64 texture is filled in the console's layout, a compute dispatch samples it and every sampled texel matches the console's memory, a write to the second 4 KB block is uploaded as exactly 32 rows and one tile (not the whole subresource), the host texture is read back into the console's layout and matches, a dispatch that writes the texture as a UAV is carried back by the same readback, a run with the detile off samples the previous bytes and one with it on samples the new ones, a reserved resource's four tiles are mapped from a four-tile pool while an oversized region, an out-of-pool range and a tile copy from a buffer one tile short are all refused, and what the debug layer stored is drained from `ID3D12InfoQueue` and asserted empty. The software adapter this harness runs on faults on a second mapping of one resource, on a second reserved resource and on releasing a pool that has served a mapping, so the live half drives one mapping and one recorded tile copy per pool and leaves the pool to the process's exit; a reserved texture's tile copy is not submitted for the same reason. The dispatched programs are DXBC compiled by the test, and the DXIL half of the criterion is the lifter's compute module, validated with `dxil.dll`. *(~20% of Phase D)*
- [ ] **D3 — GPU Compute Indirect Clamping ([Issue #22](https://github.com/Blackwall-6/blackwall-core/issues/22), `n/d3d12-gpu-indirect-clamp`):** Dispatch a GPU compute clamping pass for `DEFAULT`-heap (GPU-written) indirect argument buffers in `CmdListExecuteIndirect`. *(~15% of Phase D)*
- [x] **D4 — GPU-Side DXR Sanitization & Live BLAS/TLAS ([Issue #23](https://github.com/Blackwall-6/blackwall-core/issues/23), `n/dxr-gpu-sanitize`):** `clamp_ib` and `copy_vb` run as compute dispatches for a geometry the CPU cannot read (`src/shims/xbox_bvh_builder_gpu.h`): the two programs are assembled as DXIL, accepted by `dxil.dll`, and dispatched into `DEFAULT`-heap buffers behind a clean root signature, pipeline states cached per `ID3D12Device5`, the source/destination transitions and a UAV barrier. A two-byte index buffer is widened to four-byte indices and the build is handed that width, a work item count past one dispatch's 65535-group limit is split across several dispatches, and both sanitizers scrub the same magnitude threshold. `XboxBvhBuilder` picks the GPU form for a geometry it cannot read and refuses one whose vertex count is unknown (`src/shims/xbox_bvh_builder_shim.cpp`). `test_dxr_gpu_sanitize` reads the results back, drives `BwXboxBvhBuildSingle` with a `DEFAULT`-heap `R16_UINT` geometry, and walks a live BLAS build, clone, compaction, serialize/deserialize and TLAS build over them on hardware and WARP DXR, with the D3D12 debug layer on. *(~15% of Phase D)*

### Phase E - Cross-Platform Vulkan & AAA Title Bring-Up (10% weight - 65% complete)

> The stage IDs below carry a `CORE-` prefix because issues `#13`–`#26` share
> this taxonomy while the plan repo's own `E1`–`E6` are separate study tasks
> (see `Blackwall-6/blackwall-plan-tasks` issue #47). `[CORE-E1]` is issue `#24`,
> `[CORE-E2]` is `#25`, `[CORE-E3]` is `#26`.

- [x] **E0 — `VulkanBackend` Core Bring-Up (`vulkan_backend.cpp`):** Fixed ABI structs, extensions (`surface`/`swapchain`/`dynamic_rendering`), and `VkPipelineRenderingCreateInfo`; verified buffer/descriptor/barrier submission in `test_vulkan_backend` & `test_tier3_runtime`. *(30% of Phase E)*
- [x] **CORE-E1 - Live Vulkan PSOs & Win32 Swapchain Test ([Issue #24](https://github.com/Blackwall-6/blackwall-core/issues/24), `n/vulkan-pso-swapchain-test`):** `test_vulkan_backend` runs the console's own paths on the host device and all three stages pass there. A compute pipeline is built from SPIR-V, dispatched over two storage buffers, and its 256 results are copied back and checked value by value (`3 * input + 7`); a graphics pipeline is built from SPIR-V and drawn into an offscreen `R8G8B8A8_UNORM` target with a `D32_SFLOAT` depth attachment, and the 256 texels are read back and checked (128 written by the fragment stage, 128 left at the clear colour); and a Win32 surface plus swap chain on a hidden, non-activating `HWND` is created, acquired, transitioned, cleared with a dynamic rendering pass and presented. `VulkanBackend` gained the render pass (`CmdBeginRendering`/`CmdEndRendering`), the image to buffer readback and swap chain image transition commands, the acquire/render/present semaphores the present path needs, and surface capability, format and present support negotiation. Three specification defects found while making the graphics stage render were fixed and are now guarded at compile time: `VkGraphicsPipelineCreateInfo` was missing `pTessellationState`, which moved every member from `pViewportState` on by 8 bytes so the ICD read `layout` as `pDynamicState` and faulted inside `vkCreateGraphicsPipelines`; `VkImageViewCreateInfo` was missing `components`, which moved the view's subresource range by 16 bytes; and the colour-attachment and depth-stencil-attachment usage bits were swapped in `vulkan_translate.h`, so a colour target was created as a depth target. The draw itself produced no fragments because the vertex module's two masking steps were emitted as `OpBitwiseOr` instead of `OpBitwiseAnd`, which put all three vertices outside the clip volume. `VkPipelineDepthStencilStateCreateInfo`, the colour blend state and the compute pipeline create info were completed to the specification as well. Offsets of every structure the ICD reads are asserted with `static_assert`, so a missing or misplaced member breaks the build instead of faulting in the driver. Issue `#24` names `dxil.dll` validation for its shader stages; the shaders this stage submits are SPIR-V modules handed to the Vulkan driver, which validates and compiles them itself, so `dxil.dll` has nothing to check here. The lifter's DXIL output is still validated by `dxil.dll` in `test_shader_pipeline`. *(~15% of Phase E)*
- [x] **CORE-E2 - `Bink 2.2` Bitstream & `XAudio2` Effects ([Issue #25](https://github.com/Blackwall-6/blackwall-core/issues/25), `n/bink2-bitstream`):** `src/shims/bink2_scarlett_shim.cpp` reads the `KB2` / `BIK` container (signature, frame count, dimensions, frame rate and divisor, video flags, audio tracks, the `Frames + 1` keyframe-bit offset table) and decodes a `B2BS` bit-packed video frame: a bounds-checked LSB-first bit reader, a data-driven canonical Huffman magnitude code with an escape, zigzag DC plus run-length and Huffman coded AC coefficients, dequantization, the orthonormal 8x8 inverse DCT, and one or two levels of inverse Haar wavelet with transmitted `HL`/`LH`/`HH` detail bands reconstructing `Y`/`Cr`/`Cb` (and an optional alpha plane) into the RGBA frame buffer. Seeking decodes the file's own frame, `BINKLOOP` wraps playback, presentation timing is exposed per frame, and a truncated, mis-versioned or non-monotonic stream is reported through `BinkGetError` and `ReadError` instead of inventing a picture. `src/shims/xaudio2_shim.cpp` gains a real submix graph (`SetOutputVoices` send lists with cycle and source-voice-destination refusal, topological submix ordering), effect chain descriptors with `EnableEffect` / `DisableEffect` / `SetEffectParameters` / `GetEffectParameters` over built-in volume meter, damped feedback-comb reverb and low/mid/high equalizer DSP, voice filter parameters, and frequency-ratio clamping, all rendered deterministically by the headless mixer (`test_bink2_bitstream`, `test_xaudio2_effects`). *(20% of Phase E)*
- [ ] **CORE-E3 — Real-Title Bring-Up & TDR Hardening ([Issue #26](https://github.com/Blackwall-6/blackwall-core/issues/26), `n/title-bringup-tdr`):** Missing `D3D12.X` vtable slot telemetry, TDR/device-removal recovery, shader/descriptor edge-case fixes, and a verified Gen9 title boot-to-rendered-frame. **No title boots end to end today**, so this stage is unstarted: its completion is the first honest claim that a commercial title runs, and it is the one place a frame-rate figure could ever be recorded. *(~35% of Phase E)*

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
