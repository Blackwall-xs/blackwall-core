# Blackwall Roadmap

Implementation tiers and honest remaining gaps for the C++20/CMake Xbox Series X|S (Gen9) title runner.

> **What "Done" means in this file.** A tier is done when the shims and modules
> it lists exist in the tree and the synthetic test suite exercises them. It is
> not a statement that a commercial title runs: no title boots, draws and stays
> playable on this runner today, and no build is published ([ADR 0003](plan/adr/0003-native-runner-no-published-build.md),
> and `README.md` § *What runs today*).
> Distinguish the two: inherited base and stub scaffolding, which is what Tier 1
> and Tier 2 carry, versus verified Blackwall end-to-end title execution, which
> is zero so far.

## Tier 1 — Core GDK, Runtime Shims & Bring-Up Scaffolding (Done)

* **No verified title execution**: no commercial title boots in-process, draws and stays playable on this runner, and no build is published (ADR 0003). What exists from Blackwall's own core is the bring-up scaffolding the rest of this file describes — the PE loader, the GDK shim DLLs, the `d3d12_xs` proxies and the XAudio2/GameInput layers — exercised by the synthetic packages built from source in `tests/synthetic_games`, headless on WARP in CI and on a hardware adapter locally. That is inherited-base and stub coverage, not a Blackwall end-to-end run, and this repository holds no capture of a commercial title.
* **`xgameruntime.dll` Coverage**:
  * Full `XUser` (`35` exports + 37-slot `{01ACD177}`), `XGameSave` (`30` exports + 33-slot `{704C3F58}`), `XTaskQueue` & `XAsync` (`24` exports), `XPackage` (`UnregisterPackageInstalled`, plus the earlier forty-slot `{0B9D556E}` interface table with its reachable slots answered from the same offline package model, issue `#631`), `InitializeApiImplEx2`, and app lifecycle notifications (`RegisterAppStateChangeNotification`, `RegisterAppConstrainedChangeNotification`).
  * All **14** `QueryApiImpl` runtime areas including `XStore` (`{0DD112AC}`), `XGameUI` (`{DFCD4649}`), `XPersistentLocalStorage` (`{F4FAF4D4}`), `XDisplay` (HDR/Shell/Capture), and `XSpeechSynthesizer` (`{3E241977}`).
* **Audio Co-Processor & Texture Shims**: `xapu.dll` (5 exports), `chad.dll` (5 exports), `AcpHal.dll`, and `xg_xs.dll` (`XGComputeOptimalSwizzleMode`, `XGSuggestSwizzleMode`, `XGCreateTexture2DComputer`, `XGCreateTextureComputer`).
* **`d3d12_xs`**: `CmdList::FlushPipelineX` (slot `67` on v1, slot `69` on `0x20004`, global UAV barrier) and core real-title COM proxies.

## Tier 2 — Console Memory, Mangled BVH ABI, Zen 2 CPU & Production Codecs (Done)

* **Console `xmem.dll` & Physical Pages**: Standalone `xmem.dll` shim + `xgameruntime` implementation of `XMemAllocatePhysicalPages`, `XMemFreePhysicalPages`, `XMemMapPhysicalPages` (backed by Win32 `CreateFileMappingW` + `MEM_RESERVE_PLACEHOLDER` / `MapViewOfFile3`), `XMemMapPhysicalPagesScatter`, `XMemVirtualQuery`, `XMemGetWorkingSetStatistics`, `XMemTransferMemory`, `XMemIsToolsMemAvailable`, plus `MEM_GRAPHICS` & 64 KB / 4 MB physical-virtual aliasing.
* **Mangled `XboxBvhBuilder.dll` C++ ABI**: All **16** MSVC-mangled `XboxBvhBuilder` exports (`xbox_bvh_builder.def`), including the batched build, the serialized round trip and the discard of a structure, plus Hardware DXR Tier 1.0/1.1 (`ID3D12Device5`, `ID3D12StateObject` RTPSO, `D3D12XboxGetShaderIdentifier`, `D3D12XboxDispatchRays`, `D3D12XboxTraceRayInline`) and software BVH fallback.
* **Zen 2 Console CPU VEH Instruction Handler**: `console_insn.{h,cpp}` decoding and handling `CLWB`, `CLZERO` (including 12-byte `CLZERO` loops), `RDPRU`, `MONITORX`, `MWAITX`, `RDPID`, and SSE4a `EXTRQ`/`INSERTQ` via Windows `AddVectoredExceptionHandler`.
* **Production Codecs & CI**: Real `GDeflate` (`0x04 0xFB` 32-lane DEFLATE), 2048-byte `XMA2` / WMA Pro 512-sample MDCT decoder, `Bink2` `Y420`/`Y42A`/`YRLE` → `RGBA8`, CPU+GPU D3D12 compute FSR EASU+RCAS with FSR 2/3 temporal history, caller-keyed AES-128-CBC/SHA-256 XVD crypto, and GitHub Actions CI (`windows-latest` + `ubuntu-latest`).

## Tier 3 - AAA Shader Lifter, Full Vulkan Renderer & Extended Title Compatibility (In Progress; 9 of 9 tracked Tier 3 tracks landed, 468 of the 468 GFX10 opcodes the tracker counts)

| Area | Completed Foundation | Remaining Work for Broad AAA Titles |
| :--- | :--- | :--- |
| **RDNA2 `XS2` → DXIL Shader Lifter** | Stages 1–5B (`XDAT`/`XBCH`/`FSSM`/`FSPX` extraction, GFX10 ISA/operand decoder, SSA IR, LLVM 3.7 bitcode, control-flow structuring, `PSV0`/`ISG1`/`OSG1`/`PSG1`, `dx.resources`, `dxil.dll` validation, `image_bvh_intersect_ray` → SM 6.5 ray-query, and the hull, domain and geometry stages with issue `#96`) plus Batches 1A–1G, stages B3–B7 and the closing families of issue `#171`, **468 of the 468 GFX10 opcodes the tracker counts** | The forms outside that count (the relative-index family, the wave-mask writes, the device-wide wave sync, the group-shared queue counters and the VOP3-encoded f16 interpolation forms), each of which `LiftReport::unsupported_opcodes` names instead of silently zeroing — the batch-by-batch list is [TIER3_PROGRESS.md](TIER3_PROGRESS.md), not a figure guessed here |
| **Vulkan / Cross-Platform Backend** | Dynamic `VulkanBackend` (`vulkan-1`/`libvulkan`, `vkd3d-proton` probe, `VkDevice`, queue/fence/buffer copy, descriptor sets and barriers, live SPIR-V graphics & compute pipelines drawn and read back, a Win32 swapchain acquired and presented) | Wiring the `d3d12_xs` translation onto that backend as the runner's own present path outside Windows |
| **`d3d12_xs` & GPU Memory** | Real-title device/queue/list/resource/PSO proxies, residency/tiling slots, `PresentX` pacing (hardware VSync through `IDXGIOutput::WaitForVBlank`, with missed-frame and present-latency telemetry), `MEM_WRITE_WATCH` dirty-page tracking with per-draw and tiled sync, GPU-side DXR sanitization, a full-stack Gen9 bring-up harness in `tests/test_gen9_bringup_e2e.cpp` | Broad AAA Xbox-only device/command-list vtable slots |
| **Media & Storage Codecs** | `GDeflate`, 2048-byte `XMA2`, multi-lane rANS `BCPack` (BC1–BC7) with byte-exact synthetic vectors for BC1, BC3, BC4, BC5, BC6H and BC7 (`test_bcpack_rans_vectors`), `Bink 2.2` `B2BS` bitstream, FSR 2/3 temporal history over EASU+RCAS, and the title's `XAudio2` effect chain executed on the silent output path and guest-side when the host engine refuses the chain (each 10 ms pass's block handed to the title's own IXAPO objects, bounded at the console ceiling of 8 slots, with passthrough on any failure, issues `#626` and `#1114`) | A byte-exact vector of a real `BCPack` stream (the current vectors are clean-room synthetic), the `Bink 2.2` variants beyond `B2BS`, and `XAudio2` effect chains driven by a host engine that accepts a real title's effect objects |
| **Networking & Live Services** | Offline `libHttpClient.GDK`, `XCurl`, `Xbl*` XSAPI, `XWinRT*`, `XStore` | Optional host HTTP/TLS sockets for `libHttpClient`/`XCurl`; live Xbox Live authentication & retail XVD key acquisition remain out of scope |
