# Blackwall — Living Progress & Agent Handoff

Updated: 2026-12-03

This document tracks exact repository state, build/test commands, completed milestones, and the next queued tasks so any new context window or agent can resume immediately without re-discovering the workspace.

## 1. Repositories & Governance

* **Plan repo (`Blackwall-6/Blackwall-private`)**: `c:\Users\JoaoAcabou\Desktop\Blackwall-private`
  * Active branch: `docs/stage0-ci` (PR `#3` open for `7lokii` review: `.github/workflows/ci.yml`, `tools/check-gates.ps1` `G1`–`G3`).
  * `ADR 0001` (`C++` core language, PR `#5`) merged by `7lokii`; Issue `#4` closed. PR `#2` remains open.
* **Core repo (`Blackwall-6/Blackwall`)**: `c:\Users\JoaoAcabou\Desktop\Blackwall`
  * `main` is at `0be0dcd` (`Initial C++ core base from Blackwall (GPL-3.0-or-later)`).
  * Active development branch: `feat/xgameruntime-gaps` (PR `#1` open against `main` for `7lokii` review).
  * Git identity (local): `xydrogen-z <364339527+xydrogen-z@users.noreply.github.com>`.
* **Rust Reference Translator (GPL-3.0)**: `C:\Users\JoaoAcabou\Desktop\mandy-main`
  * Key crates: `d3d12/crates/leonida-shader/` (RDNA2/GFX10 → DXIL), `d3d12/crates/leonida-hle/src/modules/` (`kernel.rs`, `d3d12x.rs`, `xg.rs`, `dstorage.rs`, `media.rs`, `xboxbvh.rs`).

## 2. Build & Test Commands

Must run with Visual Studio 18 x64 environment (`vcvars64.bat`) and single-config **Ninja** (multi-config VS generator puts sample packages under `Release/` and breaks package-path tests):

```bat
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
cmake -S "c:\Users\JoaoAcabou\Desktop\Blackwall" -B "c:\Users\JoaoAcabou\Desktop\Blackwall\build" -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build "c:\Users\JoaoAcabou\Desktop\Blackwall\build" --parallel
ctest --test-dir "c:\Users\JoaoAcabou\Desktop\Blackwall\build" --output-on-failure
```

Regenerate status dashboards after adding exports/tests:

```bat
python "c:\Users\JoaoAcabou\Desktop\Blackwall\tools\generate_status.py" --build-dir "c:\Users\JoaoAcabou\Desktop\Blackwall\build"
```

## 3. Completed Work (`feat/xgameruntime-gaps`)

* `0be0dcd` (`main`): Initial C++20/CMake base from Blackwall + GPL-3.0-or-later `LICENSE` (`26/26` CTest passing).
* `c660c5a`: Implemented remaining `XUser` C exports + `QueryApiImpl{01ACD177}` slots (`FindUserByLocalId`, `FindUserById`, `Compare`, `GetGamerPicture*`, `GetTokenAndSignature*` UTF-8/UTF-16, `ResolvePrivilegeWithUi*`, `ResolveIssueWithUi*` UTF-8/UTF-16, `RegisterForChangeEvent`/`Unregister`, `GetSignOutDeferral`/`Close`).
* `fc070a2`: Exercised all new `XUser` vtable slots (`10`, `12`, `16`–`18`, `21`–`32`, `35`–`36`) in `tests/test_query_api_impl.cpp`.
* `7992a13`: Implemented `XGameSaveGetRemainingQuotaAsync`/`Result` and `XGameSaveDeleteContainerAsync`/`Result` (C exports + `QueryApiImpl{704C3F58}` slots `8`–`9`, `11`–`12`).
* `794d987`: Added rigid concurrency (4 threads × 25 iterations), `XAsyncCancel`, exact-header insufficient-buffer, and hostile/null-input tests in `tests/test_xgameruntime_abi.cpp`.
* `fe8ca0f`: Rebranded `README.md` & `tools/generate_status.py` to Blackwall and regenerated `docs/status.{svg,html}` (`295` exports, `26/26` tests passing).
* `06cf0a2`: Implemented `d3d12_xs` `CmdList::FlushPipelineX` (slot `67` on v1, `69` on `0x20004`, issuing global `D3D12_RESOURCE_BARRIER_TYPE_UAV`) and `XPackageUnregisterPackageInstalled` (slots `22`/`30`/`37` in `{AF406016}`).
* `327ee05`: Added `docs/ARCHITECTURE.md` and linked it from `README.md`.
* `6d9bb59`: Added `MemoryPageSize::Page4MB`, Win32 `CreateFileMappingW`/`MapViewOfFile` physical-virtual aliasing (`AllocatePhysical`, `FreePhysical`, `MapVirtual`, `UnmapVirtual`), and `MEM_GRAPHICS` (`0x10000000`) flag stripping in `XMemVirtualAlloc` (`26/26` CTest passing).
* `fdcc96c`: Implemented real `GDeflate` (`0x04 0xFB` `TileStream`, 32-lane interleaved RFC 1951 DEFLATE) decompression in `dstorage_shim.cpp`, verified via `DStorageDecompressBuffer` and `DStorageQueue` in `test_dstorage_xvd` (`26/26` CTest passing).
* `250539f`: Ported production 2048-byte `XMA2` packet / WMA Pro 512-sample MDCT frame decoder (`xma2_tables.h`, `xma2_decoder.h`, `xma2_decoder.cpp`) from `mandy-main` into `xaudio2_shim.cpp` (`26/26` CTest passing).
* `56b2610`: Added native Hardware DXR Tier 1.0/1.1 `ID3D12Device5` + `ID3D12GraphicsCommandList4::BuildRaytracingAccelerationStructure` BLAS/TLAS builder with software BVH fallback (`26/26` CTest passing).
* `aa84654` / `c213551`: Updated documentation & status dashboards, and rebranded all identifiers, `include/blackwall/`, macros (`BLACKWALL_*`), targets (`blackwall_core`, `blackwall.exe`), and logs from `ScarlettX` to `Blackwall` (`26/26` CTest passing).
* `afb3f1b`: Docs & Tier 3 Stage 1: Added `docs/README.md` + `docs/ROADMAP.md`, and ported the GFX10/RDNA2 control-flow-following ISA decoder & opcode tables (`rdna2_opcodes.h`, `rdna2_isa.h`, `rdna2_isa.cpp`) from `mandy-main/d3d12/crates/leonida-shader/src/gfx10/`, verified in `test_shader_pipeline` (`26/26` CTest passing).
* `c435575`: Tier 3 Stage 2: Implemented GFX10/RDNA2 operand & field decoding (`DecodeFields` for `SOP*`, `SMEM`, `VALU`/`SDWA`/`DPP`, `VINTRP`, `DS`, `MUBUF`/`MTBUF`, `MIMG`, `FLAT`/`GLOBAL`/`SCRATCH`, `EXP`) in `rdna2_isa.{h,cpp}` and `XDAT`/`FSPX` container metadata inspection in `shader_ir.{h,cpp}`, verified in `test_shader_pipeline` (`26/26` CTest passing).
* `fcc9acd`: Tier 3 Stage 3A/3B: Implemented single-stream RFC 1950 `InflateZlib` + `XDAT`/`XBCH`/`FSSM`/`FSPX` native program extraction (`rdna2_native.{h,cpp}`) and GFX10-to-SSA IR construction (`BuildSsaIr` in `rdna2_ir.{h,cpp}` with CFG splitting, register effects, liveness, Phi insertion, and trivial-Phi elimination), verified in `test_shader_pipeline` (`26/26` CTest passing).
* `1066a9a`: Tier 3 Stage 4A: Implemented LLVM 3.7 DXIL bitcode serializer (`BitcodeModule` + `WrapDxilProgram` in `dxil_bitcode.{h,cpp}` with unabbreviated records, VBR6/signed-VBR encoding, dead-phi pruning, RPO block layout, and empty-latch folding), verified in `test_shader_pipeline` (`26/26` CTest passing).
* `be8511b`: Tier 3 Stage 4B: Implemented `BuildDxbcContainer` (with D3D12 MD5 digest) in `dxil_bitcode.{h,cpp}`, end-to-end `LiftRdna2ToDxil` in `rdna2_lifter.{h,cpp}`, and wired `TranslateXboxShaderToPc` in `shader_ir.cpp` for `XS2`/`FSPX` shaders (`26/26` CTest passing).
* Tier 3 Stage 5A/5B: Implemented `BuildSignaturePart` (`ISG1`/`OSG1`), `BuildPsv0Part` (`PSV0` runtime info v2/v3), `dx.resources` / `dx.viewIdState` metadata, `EXEC`-mask tracking, `SMEM`/`MUBUF`/`MIMG` resource lowering, and `dxil.dll` container validation (`dxil_validator.{h,cpp}`) with `test_shader_pipeline` passing (`26/26` CTest passing).
* `63cf1b2`: Tier 3 Hardware DXR `DispatchRays` & Shader Tables: Implemented native `ID3D12StateObject` RTPSO creation in `D3D12XboxCreateRaytracingPipelineState`, `D3D12XboxGetShaderIdentifier` (`ID3D12StateObjectProperties::GetShaderIdentifier` + deterministic synthetic fallback), and `D3D12XboxDispatchRays` (SBT alignment validation + `ID3D12GraphicsCommandList4::DispatchRays` / `SetPipelineState1` + software BVH fallback) in `d3d12_xs_shim.cpp`, verified in `test_rt_pipeline` (`26/26` CTest passing).
* `d48621b`: Tier 3 Inline Ray-Query Lowering: Lowered RDNA2 `image_bvh_intersect_ray` / `image_bvh64_intersect_ray` to DXIL SM 6.5 `dx.op.rayQuery_*` (`Allocate`, `TraceRayInline`, `Proceed`, `CommittedStatus`, `CommittedRayT`) with `struct.RaytracingAccelerationStructure` in `rdna2_lifter.cpp`, and added `D3D12XboxTraceRayInline` in `d3d12_xs_shim.cpp` (`26/26` CTest passing).
* `c28d0eb`: Tier 3 `KernelX` & `d3d12_xs` Slots: Exposed `XMemAllocatePhysical`, `XMemFreePhysical`, `XMemMapVirtual`, `XMemUnmapVirtual`, and `XMemGetPhysicalMemoryStats` in `xgameruntime_shim.cpp` (backed by `UnifiedMemoryManager` 64 KB / 4 MB physical-virtual aliasing) and wired `MakeResident` (slot 34) / `Evict` (slot 35) in `d3d12_xs_shim.cpp` (`26/26` CTest passing).
* `ae7d528`: Tier 3 `Bink2` & `FSR`: Added `BIK`/`KB2` frame offset table + BT.601 YCbCr 4:2:0 → RGBA8 decoder (`bink2_scarlett_shim.cpp`) and FSR EASU 4x4 Lanczos2 + RCAS sharpening with jitter compensation (`ffx_upscaler_shim.cpp`), verified in `test_middleware_net` (`26/26` CTest passing).
* `6acf30c`: Tier 3 `VulkanBackend`: Implemented dynamic `VulkanBackend` (`include/blackwall/gpu/vulkan_backend.h`, `src/gpu/vulkan_backend.cpp`) with zero compile-time SDK dependency (`vulkan-1.dll`/`libvulkan.so.1`, `vkd3d-proton` probing, `VK_KHR_ray_tracing_pipeline`/`ray_query`/`dynamic_rendering` detection, `VkDevice` + command/fence submission), verified on Intel Vulkan 1.4.325 in `test_vulkan_backend` (`27/27` CTest passing).
* `2eb1d5e`: Tier 3 `BCPack`: Implemented `DSTORAGE_COMPRESSION_FORMAT_BCPACK` (BCn 8/16-byte block-aware lane transposition + lossless compression/decompression) in `dstorage_abi.h` and `dstorage_shim.cpp`, verified in `test_dstorage_xvd` (`27/27` CTest passing).
* `ecbd589`: Tier 3 GPU Compute FSR & `d3d12_xs` Slots: Added `FFX_UPSCALE_ENABLE_GPU_COMPUTE` D3D12 HLSL `cs_5_0` compute-shader FSR EASU+RCAS path in `ffx_upscaler_shim.cpp` and wired `GetAdapterLuid` (slot 43) + `CreatePipelineLibrary` (slot 44) in `d3d12_xs_shim.cpp` (`27/27` CTest passing).
* `d3e9bbd`: Tier 3 Completion Pass: Added `VulkanBackend::VerifyBufferRoundTrip` (`VkBuffer` + `VkDeviceMemory` + `vkCmdCopyBuffer`), `XMemGetTitleMemoryInfo` + `XThreadGetCurrentThreadId`, `d3d12_xs` `CreateReservedResource`/`SetStablePowerState`/`SetResidencyPriority`, and `Bink2` `Y42A`/`YRLE` plane decoding (`27/27` CTest passing).
* **(Current)** XVC/XVD Crypto & Offline XSAPI/WinRT: Added AES-128-CBC 4 KB page decryption (`SetContentKey`) + SHA-256 verification in `XvdContainer`, plus offline HLE `Xbl*` (Initialize, Context, Profile, Achievements, Multiplayer) and `XWinRT*` (strings, activation) in `xgameruntime_shim.cpp` (`27/27` CTest passing).

## 4. Tier 2 & Tier 3 Queue

| Status | Subsystem | Target in Blackwall | Reference in `mandy-main` |
|---|---|---|---|
| **Done** | `MEM_GRAPHICS` & 64 KB / 4 MB aliasing | `src/kernel/xmemory.cpp`, `src/shims/xgameruntime_shim.cpp` | `d3d12/crates/leonida-hle/src/modules/kernel.rs` |
| **Done** | `GDeflate` decompression | `src/shims/dstorage_shim.cpp` | Microsoft DirectStorage `GDeflate` `TileStream` spec |
| **Done** | Production `XMA2` decoder | `src/shims/xma2_decoder.cpp`, `src/shims/xaudio2_shim.cpp` | `d3d12/crates/leonida-formats/src/xma.rs` |
| **Done** | Hardware DXR Tier 1.1 | `src/shims/d3d12_xs_shim.cpp`, `src/gpu/rt_bvh.cpp` | `d3d12/crates/leonida-hle/src/modules/xboxbvh.rs`, `leonida-gpu` |
| **Done (Tier 3.5B)** | RDNA2 `XS2` → DXIL shader lifter (ISA, operands, `XDAT`/`XBCH`/`FSSM`/`FSPX`, SSA IR, LLVM 3.7 bitcode, `PSV0`/`ISG1`/`OSG1`, `EXEC` tracking, `SMEM`/`MUBUF`/`MIMG` lowering, `dx.resources`, and `dxil.dll` validator pass) | `src/gpu/rdna2_lifter.cpp`, `src/gpu/dxil_bitcode.cpp`, `src/gpu/dxil_validator.cpp` | `d3d12/crates/leonida-shader/` |
| **Done (Tier 3)** | Hardware DXR `DispatchRays` & Shader Tables (`ID3D12StateObject` RTPSO, `D3D12XboxGetShaderIdentifier`, SBT alignment checks, `D3D12XboxDispatchRays` + software BVH fallback) | `src/shims/d3d12_xs_shim.cpp`, `tests/test_rt_pipeline.cpp` | `d3d12/crates/leonida-gpu/` |
| **Next (Tier 3)** | Full `KernelX` & per-title `d3d12_xs` slots / production `Bink2` & GPU `FSR` | `src/shims/xgameruntime_shim.cpp`, `src/shims/d3d12_xs_shim.cpp` | `d3d12/crates/leonida-hle/` |
