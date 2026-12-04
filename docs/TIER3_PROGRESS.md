# Blackwall — Tier 3 Implementation Progress Tracker

Last Updated: 2026-12-04  
Branch: `feat/xgameruntime-gaps`  
Reference Translator: `C:\Users\JoaoAcabou\Desktop\mandy-main`

This file is the **single source of truth** for Tier 3 implementation progress. Every AI or contributor continuing Tier 3 work should:
1. Read this file first to see what is done, in-progress, and remaining.
2. Pick the next unchecked (`[ ]`) item, implement it with unit tests, and verify with `ctest --test-dir build --output-on-failure`.
3. Update the checkboxes, counts, and handoff notes here before committing.

---

## Quick Status Summary

| Tier 3 Track | Baseline (Start) | Current | Target | Primary Blackwall Files | `mandy-main` Reference |
| :--- | :---: | :---: | :---: | :--- | :--- |
| **1. RDNA2 `XS2` → DXIL Opcodes** | 34 opcodes | **153 opcodes** (+ Batch 1E) | ~469 opcodes | `src/gpu/rdna2_lifter.cpp`, `rdna2_ir.cpp`, `dxil_bitcode.cpp` | `leonida-shader/src/emit/lower.rs` |
| **2. GPU Memory Coherence (`watch` + `shadow`)** | 0% | **Ported** (pending build/test) | Write-watch + shadow sync | `src/shims/d3d12_xs_shim.cpp`, `src/kernel/xmemory.cpp` | `leonida-gpu/src/watch.rs`, `shadow.rs` |
| **3. Indirect Arg Clamping & Console Descriptors** | 0% | **Ported** (pending build/test) | Compute clamp + 32/64B descriptors | `src/shims/d3d12_xs_shim.cpp` | `leonida-gpu/src/indirect.rs`, `descriptor.rs` |
| **4. `XboxBvhBuilder` Hardware DXR Execution** | Mangled ABI stubs | **Ported** (pending build/test) | `ID3D12Device5` build/copy/rehydrate | `src/shims/xbox_bvh_builder_shim.cpp` | `leonida-gpu/src/hwrt.rs`, `xboxbvh.rs` |
| **5. `BCPack` Full rANS Entropy Decoder** | Basic transpose | **Full rANS + BC1–BC7 ported** (pending build/test) | Full rANS + BC1–BC7 tables | `src/io/bcpack.cpp`, `src/shims/dstorage_shim.cpp` | `third_party/bcpack-rs/`, `leonida-formats/src/bcpack.rs` |
| **6. Win32 / CRT / Net / Registry HLE** | 0 / 71 missing | **71 ported** (pending build/test) | VFS file, Winsock/WinHTTP, Reg/RPC | `src/runtime/hle_api.cpp`, `src/loader/pe_mapper.cpp` | `leonida-hle/src/modules/{files,net,rpcrt4,xsystem}.rs` |
| **7. Zen 2 Self-Patching Hot-Loops** | VEH emulation only | **Done (`cmpxchg16b` + RWX stub)** | `cmpxchg16b` `clzero`/`monitorx` patch | `src/loader/console_insn.cpp` | `leonida-loader/src/console_insn.rs` |
| **8. Cross-Platform `VulkanBackend`** | Probe + buffer round-trip | Probe + buffer round-trip | Full D3D12.X → Vulkan raster/compute | `src/gpu/vulkan_backend.cpp` | N/A (Blackwall cross-platform) |

---

## Detailed Checklists

### Track 1 — RDNA2 `XS2` → DXIL Shader Lifter (`src/gpu/rdna2_lifter.cpp`)
- [x] Stages 1–5B infrastructure (`XDAT`/`FSPX` extract, GFX10 ISA decoder, SSA IR, LLVM 3.7 bitcode, `PSV0`/`ISG1`/`OSG1`, `dxil.dll` validation, `image_bvh_intersect_ray` → `RayQuery`)
- [x] **Batch 1A — Core Scalar ALU (`s_*`)**: `s_add_i32`/`u32`, `s_sub_i32`/`u32`, `s_mul_i32`, `s_and_b32`, `s_or_b32`, `s_xor_b32`, `s_andn2_b32`, `s_orn2_b32`, `s_nand_b32`, `s_nor_b32`, `s_xnor_b32`, `s_lshl_b32`, `s_lshr_b32`, `s_ashr_i32`, `s_lshl1..4_add_u32`, `s_bfe_u32`/`i32`, `s_bfm_b32`, `s_cselect_b32`, `s_cmp_*` (`eq`/`lg`/`lt`/`le`/`gt`/`ge`), `s_bitcmp0`/`1_b32`, `s_abs_i32`, `s_min_*`/`s_max_*`, `s_bcnt1_i32_b32`, `s_ff1_i32_b32`, `s_barrier` *(64-bit scalar ops `*_b64`/`i64` & `s_addc`/`subb` remain)*
- [x] **Batch 1B — Core Vector ALU (`v_*`)**: `v_add_f32`/`nc_u32`/`co_u32`/`co_ci_u32`, `v_sub_*`/`v_subrev_*`, `v_mul_f32`/`i32_i24`/`u32_u24`/`lo_u32`, `v_fma_f32`, `v_mad_f32`/`madak`/`madmk`/`u32_u24`/`i32_i24`, `v_min_*`/`v_max_*`, `v_and_b32`, `v_or_b32`, `v_xor_b32`, `v_lshlrev_b32`, `v_lshrrev_b32`, `v_ashrrev_i32`, `v_bfe_u32`/`i32`, `v_bfi_b32`, `v_alignbit_b32`, `v_cndmask_b32`, `v_cmp_*` (32-bit float/int predicates), `v_cvt_*` (`f32_i32`, `f32_u32`, `i32_f32`, `u32_f32`, `f32_f16`, `f16_f32`, `f32_ubyte0..3`), `v_rcp_f32`, `v_rsq_f32`, `v_sqrt_f32`, `v_exp_f32`, `v_log_f32`, `v_sin_f32`, `v_cos_f32`, `v_floor_f32`, `v_ceil_f32`, `v_trunc_f32`, `v_rndne_f32`, `v_fract_f32` *(transcendental domain scaling, NaN/sat modifiers, and `v_alignbyte_b32` remain)*
- [x] **Batch 1C — Wave & Cross-Lane (`v_readlane_b32`, `v_writelane_b32`, `v_readfirstlane_b32`, `v_mbcnt_lo/hi_u32_b32`, `v_ffbl_b32`, `v_ffbh_u32/i32`, `v_bcnt_u32_b32`, `ds_swizzle_b32`, `ds_permute_b32`, `ds_bpermute_b32`)** *(emits `ShaderFlags` `WAVE_OPS` + `SFI0` `0x4000`)*
- [x] **Batch 1D — LDS (`ds_*`)**: `ds_read_b32`/`b64`/`b96`/`b128`, `ds_read2_b32`/`b64`/`st64`, `ds_read_u8/i8/u16/i16`, `ds_write_b32`/`b64`/`b96`/`b128`, `ds_write2_b32`/`b64`/`st64`, `ds_add_*`, `ds_min_*`, `ds_max_*`, `ds_and_*`, `ds_or_*`, `ds_xor_*`, `ds_wrxchg_*`, `ds_cmpst_*`, `ds_nop` *(via `addrspace(3)` groupshared array; `ds_sub_u32` cmpxchg loop & `ds_max_f32`/`min_f32` remain)*
- [~] **Batch 1E — Buffer, Image & Global (`buffer_*`, `tbuffer_*`, `image_*`, `global_*`)**: ported, pending build/test. `buffer_load_format_*` / `buffer_store_format_*` (the GFX10 format tables and the unorm/snorm/uscaled/sscaled/uint/sint/float conversions, with the console's exact normalized quotient), `buffer_load/store_dword[x2/x3/x4]`, `buffer_load/store_byte/short/ubyte/sbyte/ushort/sshort`, `buffer_atomic_*` (`dx.op.atomicBinOp.i32` / `dx.op.atomicCompareExchange.i32`), `tbuffer_load_format_*`, `image_sample*` (`dx.op.textureSample[.Level/.Bias/.Grad/.Cmp/.CmpLevelZero].f32`), `image_gather4*` (`dx.op.textureGather.f32`), `image_get_lod` (`dx.op.calculateLOD.f32`), `image_get_resinfo` (`dx.op.getDimensions`), `image_load`/`image_load_mip` (`dx.op.textureLoad.f32`), `image_store` (`dx.op.textureStore.f32`), `image_atomic_*`, `global_load_*`/`global_store_*`/`global_atomic_*` (the console's global address space as a raw buffer).
- [ ] **Batch 1F — Paired FP16 (`v_*_f16`/`u16`/`i16`), Mesh Shaders (`mesh_counts`), & DXIL Opt Pass**

### Track 2 — GPU Memory Coherence & Shadow Buffers (`src/shims/d3d12_xs_shim.cpp`)
- [~] `MEM_WRITE_WATCH` dirty-page tracking (`GetWriteWatch` / `ResetWriteWatch`) for `XMemVirtualAlloc` regions: ported, pending build/test. `blackwall::gpu::WriteWatch` (`src/gpu/coherence.cpp`) watches a region and reports the pages that were written since the last time they were asked for; the guest's unified memory (`src/kernel/xmemory.cpp`) is allocated watched, and `UnifiedMemoryManager::TakeDirtyRanges` reports the ranges.
- [~] Shadow host `ID3D12Resource` buffer manager keyed by guest GPU VA: ported, pending build/test. `blackwall::gpu::ShadowBuffers` keeps the host's copy of the guest's memory under the guest's address; the D3D12 shim reaches it through `D3D12XboxAcquireShadow`, `D3D12XboxTakeShadowDirtyRanges` and `D3D12XboxReadBackShadow`.
- [~] Selective dirty-range upload before `ExecuteCommandLists` and GPU-write readback after signal: ported, pending build/test. The guest's texture memory is watched and only the subresources whose pages were written are uploaded, in one batch and one fence wait per frame.

### Track 3 — Indirect Clamping & Console Descriptors (`src/shims/d3d12_xs_shim.cpp`)
- [~] Compute-shader `ExecuteIndirect` argument clamping pass into scratch buffer: ported, pending build/test. The clamping itself is in `blackwall::gpu::ClampIndirectArguments` (the vertex and instance counts of a draw and the three groups of a dispatch, bounded by the buffers they name and by the host's 65535), reached through `D3D12XboxClampIndirectArguments`. *Pending:* the `ExecuteIndirect` slot of the console's command list is still unmapped, so the pass is not yet run from the command list itself.
- [~] Raw 32-byte/64-byte console SRV/UAV/CBV/Sampler descriptor decoder: ported, pending build/test. `blackwall::gpu::DecodeConsoleDescriptor` reads a console descriptor of 32 or 64 bytes and names its kind, its address, its size, its format and its flags; `DecodeConsoleSampler` turns the console's 27-word sampler description into the host's (the filter, the three address modes, the anisotropy, the comparison function, the border colour and the LOD bounds).

### Track 4 — `XboxBvhBuilder` Hardware DXR Execution (`src/shims/xbox_bvh_builder_shim.cpp`)
- [~] Wire `BuildRaytracingAccelerationStructure`, `BuildRaytracingAccelerationStructureBatched2X`, `CopyRaytracingAccelerationStructure`, and `Rehydrate*` to `ID3D12Device5` / `ID3D12GraphicsCommandList4`: ported, pending build/test. The builder takes the host's device from the D3D12 shim (`BlackwallGetNativeDevice5`), keeps a host resource per guest address, asks the host for the prebuild sizes and builds through an `ID3D12GraphicsCommandList4`; the copy uses `CopyRaytracingAccelerationStructure` (clone and compact only), the rehydration rebuilds from the host's own geometry descs, and `ValidateRehydrateAccelerationStructureBuildDesc` refuses the descs that cannot be rebuilt (a bottom level without geometry, a top level of instances by pointer).
- [~] GPU index clamping (`clamp_ib`) & NaN vertex sanitization (`copy_vb`) + TLAS instance VA remapping: ported, pending build/test. The geometry is copied into upload buffers of the builder's own: every index is clamped to the vertex count (the largest index of the buffer plus one, with the base vertex added) and every position that is not finite is set to zero; the instance descs of a top level are copied with the addresses of the bottom levels remapped from the title's to the host's.

### Track 5 — `BCPack` Full rANS Entropy Decoder (`src/io/bcpack.cpp`, `src/shims/dstorage_shim.cpp`)
- [~] Multi-lane rANS entropy decoder & BC1–BC7 block reconstruction: ported, pending build/test. `src/io/bcpack.cpp` holds the format's entropy layer (12 or 16 interleaved lanes, each a run of fragments — header byte, length, payload — coded with one of the 128 static models, the schedule letting the lanes take at most eight bytes between them in a round) and the reconstruction of the blocks: the plain formats (BC1, BC3, BC4, BC5) sum the endpoints and the indices against their reference (the last 256 blocks, or the per-format dictionary that stands in for the blocks -1 to -255) and pack the block; BC6H and BC7 rebuild their endpoints and indices the same way and write the bits of their public layouts. `include/blackwall/io/bcpack_rans.h` holds the MDU's cycle-accurate rANS decoder (the `silicon-rans` reference Verilog's `mdu_minirans.v`: the header state machine, the renormalisation, the 2-bit alphabet narrowing, the 8/16-bit fragment lengths and the legal end states) with the exact model tables of `bcpack-rs/src/tables.rs`.
- [~] BCPack in the DirectStorage shim: ported, pending build/test. `DStorageDecompressBuffer` unpacks a BCPack stream when the shim's own container says so (byte 6 of the `BCPK` header: 0 is the shim's transposed stream, 1 a BCPack stream of the format in byte 7), and the new `DStorageDecompressBcPack` export unpacks a raw stream when the caller knows the BC number (1, 3, 4, 5, 6 or 7).
- [x] Validated against the reference translator: the records and the blocks of BC1, BC3, BC4, BC5, BC6 and BC7 (one, three and forty blocks each) match the reference implementation's output byte for byte; the vectors were produced by the reference crate's own decoder and encoder.

### Track 6 — Host Win32 / CRT / Net / Registry HLE
- [~] Virtual filesystem Win32/CRT hooks (`files.rs` — 24 exports): ported, pending build/test. `src/runtime/hle_api.cpp` rewrites a title path on a mounted drive to the host folder behind it (`X:\..`, `X:/..`, `X:`, `\\?\X:\..`), takes the `\\?\` form for the long ones and resolves `.`/`..` itself; `CreateFileW/A`, `CreateFile2`, `DeleteFileA/W`, `RemoveDirectoryW`, `SetFileAttributesW`, `GetFileAttributesA/W`, `GetFileAttributesExW`, `GetDiskFreeSpaceExW/W`, `FindFirstFileW/ExW`, `MoveFileExW`, `SetCurrentDirectoryA`, `ReadFile`, `_wfopen`, `_wfopen_s`, `_wfsopen`, `fopen`, `fopen_s`, `_open`, `_wopen`, `_wstat64`, `_stat64i32`, `remove`, `_wchmod`, `_wutime64`, `fread` and `_Fiopen` (both spellings).
- [~] Offline Winsock / WinHTTP hooks (`net.rs` — 29 exports): ported, pending build/test. The connects (by address, by name, by list, `ConnectEx` from `WSAIoctl`), the datagram sends and the binds reach loopback only; the name lookups beyond `localhost` and the IP literals fail with `WSAHOST_NOT_FOUND`, the reverse lookups come back numeric; the WinHTTP connect to a host that is not loopback fails with `ERROR_WINHTTP_CANNOT_CONNECT`, the proxies are off and the auto-detection fails with `ERROR_WINHTTP_AUTODETECTION_FAILED`; a bind to all interfaces is narrowed to loopback.
- [~] Registry (`advapi32`), RPC UUID (`rpcrt4`): ported, pending build/test. `RegOpenKeyW`, `RegOpenKeyExW`, `RegQueryValueExW` and `RegCloseKey` answer for the console's OEM key (`ConsoleMode`: 0x64 for the Series X, 0x60 for the Series S); `UuidCreate`, `UuidCreateSequential`, `UuidFromStringA/W`, `UuidToStringA/W` and `RpcStringFreeA/W` give version-four identifiers that carry no MAC address of this machine.

### Track 7 — Zen 2 Self-Patching Hot-Loops (`src/loader/console_insn.cpp`)
- [x] `InterlockedCompareExchange128` (`cmpxchg16b`) inline patching for `CLWB` → `NOP`, `MONITORX`/`MWAITX` → `NOP`/`PAUSE`, and 12-byte `CLZERO` loops → near RWX stub (`test_tier12_parity` verified)

### Track 8 — Cross-Platform `VulkanBackend` (`src/gpu/vulkan_backend.cpp`)
- [ ] Full D3D12.X → Vulkan / `vkd3d-proton` raster, compute, descriptor-heap, barrier, and swapchain presentation pipeline

---

## Session Log
- **2026-12-04 (Session 2, `feat/tier3-wave-lds`):** Completed **Track 1 Batch 1C + 1D** in `src/gpu/rdna2_lifter.cpp` (lowered opcodes **112 → 153**, added `addrspace(3)` LDS arrays, `dx.op.waveGetLaneIndex`/`waveReadLaneFirst`/`waveReadLaneAt`, `ShaderFlags` `WAVE_OPS` + `SFI0` `0x4000` mapping, validated via `dxil.dll` in `test_shader_pipeline` Test 15). **Next AI:** Start **Track 1 Batch 1E** (`buffer_load_format`/`store_format`/`atomic`, `image_sample_*`, `image_gather4*`, `global_*`) or **Track 5** (`bcpack-rs` rANS decoder in `dstorage_shim.cpp`).
