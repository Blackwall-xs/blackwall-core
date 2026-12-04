# Blackwall Roadmap

Tracking implementation tiers for the C++20/CMake Xbox Series X|S (Gen9) title runner.

## Tier 1 — GDK & Shim Coverage (Done)

* **`XUser` (`35/35`, `100%`)**: `FindUserById`, `FindUserByLocalId`, `Compare`, `GetGamerPicture*`, `GetTokenAndSignature*` (UTF-8 & UTF-16 offline `XBL3.0` tokens), `ResolvePrivilegeWithUi*`, `ResolveIssueWithUi*` (UTF-8 & UTF-16), `RegisterForChangeEvent`/`Unregister`, `GetSignOutDeferral`/`Close`.
* **`XGameSave` (`27/30`, `90%`)**: `GetRemainingQuotaAsync`/`Result`, `DeleteContainerAsync`/`Result`, disk-backed containers and blobs.
* **`XPackage`**: `XPackageUnregisterPackageInstalled`.
* **`d3d12_xs`**: `CmdList::FlushPipelineX` (slot `67` on v1, slot `69` on `0x20004`, global UAV barrier).

## Tier 2 — Memory, Codecs & Hardware DXR (Done)

* **`MEM_GRAPHICS` & Physical-Virtual Aliasing**: `Page4MB`, `AllocatePhysical`/`FreePhysical`, `MapVirtual`/`UnmapVirtual` via Win32 `CreateFileMappingW`/`MapViewOfFile`, plus `MEM_GRAPHICS` (`0x10000000`) flag handling in `XMemVirtualAlloc`.
* **`GDeflate` Decompression**: `0x04 0xFB` `TileStream` 32-lane interleaved RFC 1951 DEFLATE (stored, fixed Huffman, dynamic Huffman) in `dstorage_shim.cpp`.
* **Production `XMA2` / WMA Pro Decoder**: 2048-byte XMA2 packet walker, cross-packet frame assembly, VLC/Huffman decoding, and 128/256/512-sample IMDCT + overlap-add in `xma2_decoder.cpp`.
* **Hardware DXR Tier 1.0/1.1 Builder**: Native `ID3D12Device5` + `ID3D12GraphicsCommandList4::BuildRaytracingAccelerationStructure` BLAS/TLAS builder with deterministic software BVH fallback for WARP/CI.

## Tier 3 — Shader Lifting, Full Kernel & Extended Backends (In Progress)

| Milestone | Scope | Status |
|---|---|---|
| **RDNA2 `XS2` → DXIL Shader Lifter** | Stages 1–5B done: `XDAT`/`XBCH`/`FSSM`/`FSPX` extraction (`rdna2_native`), GFX10/RDNA2 ISA & operand decoder (`rdna2_isa`), SSA IR (`rdna2_ir`), LLVM 3.7 bitcode & `PSV0`/`ISG1`/`OSG1` container (`dxil_bitcode`), `EXEC` tracking & `SMEM`/`MUBUF`/`MIMG` lowering (`rdna2_lifter`), `dx.resources` / `dx.viewIdState` metadata, and `dxil.dll` validator pass (`dxil_validator`) | **Done (Stage 5B)** |
| **Hardware DXR `DispatchRays` & Shader Tables** | `ID3D12StateObject` RTPSO creation, `D3D12XboxGetShaderIdentifier` (`ID3D12StateObjectProperties`), SBT alignment validation, `D3D12XboxDispatchRays` (`ID3D12GraphicsCommandList4::DispatchRays` + `SetPipelineState1` with software BVH fallback), `D3D12XboxTraceRayInline`, and RDNA2 `image_bvh_intersect_ray` → DXIL SM 6.5 `dx.op.rayQuery_*` lowering | **Done** |
| **Full `KernelX` & Per-Title `d3d12_xs` Slots** | Guest-callable `XMemAllocatePhysical` / `XMemFreePhysical` / `XMemMapVirtual` / `XMemUnmapVirtual` / `XMemGetPhysicalMemoryStats` (`UnifiedMemoryManager` in `xgameruntime`), `d3d12_xs` residency (`MakeResident`/`Evict`), `GetAdapterLuid`, and `CreatePipelineLibrary` slots, plus additional slots discovered via `--trace` | **In Progress** |
| **Production `Bink2` & GPU `FSR`** | `Bink2` frame offset table + BT.601 YCbCr 4:2:0 → RGBA8 decoder (`bink2_scarlett_shim.cpp`), `BCPack` BCn codec (`dstorage_shim.cpp`), and FSR EASU Lanczos2 + RCAS sharpening with D3D12 compute-shader GPU path (`FFX_UPSCALE_ENABLE_GPU_COMPUTE`) | **Done (GPU FSR + KB2/BCPack)** |
| **Vulkan / `vkd3d-proton` Backend** | Dynamic `VulkanBackend` (`vulkan-1.dll`/`libvulkan.so.1`, `vkd3d-proton` probing, `VK_KHR_ray_tracing_pipeline`/`ray_query`/`dynamic_rendering` detection, `VkDevice` + command buffer/fence submission) verified in `test_vulkan_backend`; full D3D12→Vulkan translation layer pending | **In Progress** |
