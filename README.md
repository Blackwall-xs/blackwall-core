# Blackwall

**Blackwall** is an experimental, open-source native x64 title runner for **Xbox Series X|S (Scarlett / Gen9 Game Core)** software (C++20 / CMake, GPL-3.0-or-later). It is not an emulator: it emulates no console CPU and no console hardware. Gen9 Xbox executables are native x86-64 PE32+ binaries targeting Microsoft's Game Development Kit (GDK), so the runner maps a title's own x64 code into an x64 host process and translates the console OS, Game Core runtime, unified memory model, `d3d12_xs` graphics stack and ray-tracing APIs onto a host PC: `d3d12_xs` calls become PC D3D12 and RDNA2 shader containers become DXIL.

**No title runs end to end today.** The loader, the memory layer, the `d3d12_xs` → PC D3D12 layer, the RDNA2 → DXIL lifter and the shim DLLs exist and are exercised by the test suite, but the path from booting a real package to a playable, presentable title is not finished, and this repository holds no capture of a commercial title running.

> **Legal notice:** Blackwall does not include, decrypt, or distribute any proprietary Microsoft/Xbox binaries, keys, firmware, or commercial game assets. All automated CI and unit tests run against synthetic x86-64 PE titles built from source in this repository. Blackwall's core is the maintainers' own C++ work, licensed under GPL-3.0-or-later. See [`docs/PROVENANCE.md`](docs/PROVENANCE.md).

<!-- BLACKWALL_STATUS_START -->
## Status

![Blackwall Status](docs/status.svg)

Blackwall is a runner under construction. The table below counts shims, exports and API items that exist and are covered by tests, not titles that run: **no title runs end to end today**, and the synthetic x86-64 packages built from source in this repository are the only thing CI or a unit test executes.

**Coverage:** `100.0%` (698 of 698 tracked in-scope shim and API items across Tier 1–3 milestones) · **Exports:** `599` · **Tests:** `252/252` targets, `251` passed, `1` skipped on WARP · **Target:** `Xbox Series X|S (Gen9)`

| Subsystem | Category | Progress | Coverage | Details |
| :--- | :--- | :---: | :---: | :--- |
| **RDNA2 XS2 → DXIL Shader Lifter** | `Graphics` | `477 of 477` | `100%` | Stages 1-5B + Batches 1A-1G + stages B3-B6 (11 of 12 tracker stages landed): 468 of the 468 GFX10 opcodes the tracker counts + DXBC+XDAT (#139) & FSSM (#140) landed; stages F25 (#142: irreducible CFG, bounded s_setpc_b64, s_wqm/discard, Wave64->32 retry, pixel heap-index scalarization), F26 (#143: the inline RayQuery traversal loop, the lib_6_6 DXR library stage with its export kinds and its RDAT export record) and F41 (#171: the quad SAD family, the 2/pi reduction, the wave-mode and register-file scalars, the cube-map helpers and the 64-bit and _src2 group-shared forms) landed; missing: the payload/attribute signature of a hit or miss export and its per-export RDAT resource record |
| **XUser & Identity** | `xgameruntime` | `35 of 35` | `100%` | 35 exports; offline Xbox Live profile, XUID, gamertag components, gamer picture, offline XBL3.0 tokens/signatures, privileges, UI/deferrals |
| **XGameSave (persistent)** | `xgameruntime` | `30 of 30` | `100%` | 30 exports; disk-backed containers, sync/async blob R/W, async quota & delete |
| **Input (GameInput)** | `Input` | `27 of 27` | `100%` | 27 exports; virtual Xbox Series controller, keyboard and mouse, raw HID DualShock 4/DualSense reports (USB & Bluetooth), a configurable keyboard + mouse to gamepad map, reading history (Current/Next/Previous), state injection, XInput controller & rumble forwarding, and the pads' own haptics output reports: the console's four motors reach a DualSense over HID (two on a DualShock 4, two on XInput) through the same GameInput call |
| **XTaskQueue & XAsync** | `xgameruntime` | `24 of 24` | `100%` | 16 XTaskQueue + 8 XAsync exports (manual/threadpool/delayed/monitors/cancel) |
| **Vulkan / Cross-Platform Backend** | `Graphics` | `20 of 20` | `100%` | Dynamic vulkan-1/libvulkan loader, vkd3d-proton probe, device/queue/buffer round-trip, descriptor sets and barriers, live SPIR-V graphics & compute pipelines drawn into an offscreen target and read back, and a Win32 swapchain acquired and presented (`test_vulkan_backend`); the runner itself still presents through D3D12 on Windows |
| **d3d12_xs → PC D3D12 & xg_xs** | `Graphics` | `16 of 16` | `100%` | 125 exports; DXIL/DXBC parser, COM PSO -> TranslateXboxShaderToPc (#139), the COM descriptor heap mirror with byte-offset buffer SRVs (#144), and 64KB_S/D/R_X/Z_X swizzles, 1D/3D/buffer computers and detile in the texture's own swizzle mode (#148) landed; the device, command-list, queue V4 and resource COM vtable parity of #145 (stream PSO, DispatchMesh, CreateStateObject, ExecuteBundle, enhanced Barrier, DXR and render-pass slots) landed; the real host heap and CreatePlacedResource heapOffset aliasing (#147) and per-PSO blob cache/SEH (#146) landed |
| **PE64 Loader, TLS & Zen 2 VEH** | `Core` | `13 of 13` | `100%` | PE32+ mapping, tls_slot0.cpp, api_set.cpp, load_config.cpp, FindExportInImage/GetProcAddress, side-by-side MappedPeImage, console_alloc.cpp (#150), Zen 2 VEH (CLWB/CLZERO/RDPRU/MONITORX/MWAITX/RDPID/EXTRQ/INSERTQ) |
| **Middleware (Bink2 / FSR)** | `Middleware` | `11 of 11` | `100%` | 36 Bink2Scarlett + 22 FidelityFX exports; FSR 2/3 temporal history, Bink 2 bitstream frames whose skip packets keep the previous picture instead of failing the stream, intra/inter/skip macroblocks with half-pel motion compensation and dequantized DCT residuals written as planar YUV/alpha straight into the title's frame buffers (#172), slice-coded frames with the in-loop deblocking filter and the KB2 header revisions with declared track formats, the MDCT, block DCT-IV and lapped RDFT audio tracks decoded to PCM with track selection and audio/video timestamp sync (#215), and an ffx_upscaler_shim dispatch with the DX12 ID3D12Resource*/ID3D12GraphicsCommandList* shape beside the CPU RGBA path (#152) |
| **XMem, Physical Pages & Coherence** | `xgameruntime` | `8 of 8` | `100%` | 42 exports (28 xgameruntime + 14 xmem.dll forwarded); 64 KB/4 MB aliasing landed; the XMemRuntime and the shared physical-page registry are wired into xgameruntime and d3d12_xs, non-UAV DEFAULT buffers are shadowed on Map, real host heaps back CreateHeap/CreatePlacedResource placements with heapOffset aliasing, the shadow pool is chunk-staged under the DXGI budget (#147), the pooled VRAM slabs and the 40-bit GPU address to copy page directory answer small transient buffers and raw accesses (#168), and the GPU fault-logging UAV (u253) with per-frame directory backfill and pre-dispatch speculative page preparation resolve raw 64-bit pointer accesses (#222) |
| **Audio (XAudio2 / AcpHal / xapu / chad)** | `Media` | `6 of 6` | `100%` | 61 exports (XAudio2_9 #1, AcpHal, xapu.dll, chad.dll); host XAudio2 2.9 passthrough, xaudio2_guest XMA2 voices decoded through xma2_decoder into the host voice's PCM with the title's effect chain kept on the voice and executed by the silent output engine on the quiet path (#626), a per-engine FIFO XMA2 decode worker with in-order pass completion, the 256-block ceiling, queued/peak stats and the sync bisect switch (#627), IAcpHal::SubmitCommand dispatching XMA2 decode/PCM copy into APU device memory, and an xapu Opus path that reconstructs frames from the range-coded band envelope through an MDCT overlap-add (#152) |
| **XSystem, XPackage & WinRT** | `xgameruntime` | `6 of 6` | `100%` | 24 exports; InitializeApiImplEx2 & 14 QueryApiImpl tables landed; XPackage mount/chunk/install-monitor/write-stats slots, the install-chunk and uninstall slots answered from the offline package model (#636), every XNetworking slot (#151) and the typed XWinRT projections for the 20 built-in offline classes |
| **XVC/XVD Content Decryption** | `Storage` | `6 of 6` | `100%` | 6 of 6 in-scope items: AES-128-CBC 4 KB page decryption, SetContentKey/ClearContentKey for caller-supplied CIKs, SHA-256 user-data verification, XVD header parsing, per-block hash-tree verification against the header's root hash and the mutable block table the reads resolve through; retail key/licence acquisition is out of scope per ADR 0003 and is not part of the denominator |
| **DirectStorage & XVD** | `Storage` | `5 of 5` | `100%` | 32 exports (27 DStorage + 5 xcrdapi COM) + XVD container; COM dstorage_guest wired to dstorage_codec + EnqueueSignal/CancelRequestsWithTag/RetrieveErrorRecord (#149) landed; SHA-256 hash tree over the stored XVD blocks checked block by block against the header's root hash (tampered pages refused), and the mutable logical-to-physical block table ReadUserData/ReadUserDataStreamed resolve through (#167) |
| **Host Bring-up (Threads, Input Parity, HUD)** | `Platform` | `5 of 5` | `100%` | P-core/CCD thread placement with the plan it reports (render/RHI on primary P-core threads, workers on SMT siblings, one CCD when it fits, the spill stated when it does not) and the Windows affinity behind it; HID haptics parity, so the console's four rumble motors reach a DualShock 4 (two) and a DualSense (four) through the same GameInput call as XInput, over USB or Bluetooth; and a CPU-only diagnostic HUD that lays the frame, shader, thread and input counters out on a 5x7 bitmap font as an R8 coverage image (`test_thread_placement`, `test_gameinput_haptics`, `test_diagnostic_hud`) |
| **PresentX / Display** | `Graphics` | `4 of 4` | `100%` | Single-plane PresentX -> DXGI FlipDiscard swapchain, multi-plane HUD composition with per-plane scaling drawn on the present list, and an HDR10 (PQ over Rec.2020) colour space on a 10-bit chain (#152) |
| **DXR / XboxBvhBuilder** | `Graphics` | `3 of 3` | `100%` | 8 C + 16 MSVC-mangled exports; ID3D12Device5 BLAS/TLAS & GPU clamp_ib/copy_vb; a build carrying the title's own command list records onto it and submits nothing, so no frame waits on a private-queue fence (#152) |
| **Networking (HTTP / XCurl)** | `Networking` | `2 of 2` | `100%` | 44 libHttpClient.GDK + 22 XCurl exports; deterministic offline mock registry, WinHTTP live transport, async callbacks, headers |

> **Out of scope (ADR 0003, not counted in coverage):** retail XVC/XVD key and licence acquisition, and live Xbox Live sign-in, matchmaking and WinRT activation factories. The runner decrypts content for keys the caller already holds and answers XSAPI offline; nothing here acquires a retail key or opens a live service session.

> - **Live Xbox Services (XSAPI / WinRT)** — live Xbox Live sign-in and matchmaking (whole subsystem, not counted)
> - **XVC/XVD Content Decryption** — retail XVC/XVD key and licence acquisition

> **Tier 3 In Progress:** Full RDNA2 opcode coverage (468 of the 468 GFX10 opcodes the tracker counts), byte-exact BCPack and Bink 2.2 vectors, broader AAA d3d12_xs slots, and the first verified Gen9 title boot-to-frame. Offline shims and synthetic tests do not imply that a commercial retail title runs; nothing runs end to end yet.

_Regenerate with `python tools/generate_status.py` after adding new HLE APIs or subsystems; `python tools/generate_status.py --check` (gate G4) fails when the committed artifacts are not what a fresh render produces. The opcode figure and the CTest baseline are read from [`docs/TIER3_PROGRESS.md`](docs/TIER3_PROGRESS.md); pass `--build-dir <build tree>` to take the test numbers from that tree's last `ctest` run instead._
<!-- BLACKWALL_STATUS_END -->

## Access and distribution

- **This repository is public.** Anyone can read the tree, open an issue and
  send a pull request; there is no invitation and no private gate. Start with
  [`CONTRIBUTING.md`](CONTRIBUTING.md): claim a `ready` issue, branch from
  `origin/main`, and keep one focused change per pull request.
- **The Blackwall Discord is for coordination, not access.** Join it
  (<https://discord.gg/eeuYhcP3av>) to ask questions, agree scope before you
  write a large patch, and find out what a maintainer is already working on.
  Nothing in the repository is gated behind it.
- **No build is published.** There is no release, no installer, no download
  and no CI artifact to install, because nothing runs end to end yet. What you
  run is what you build from your own checkout.
- **Blackwall is a title runner, not an emulator.** The project-level decision
  is recorded as [ADR 0003](docs/plan/adr/0003-native-runner-no-published-build.md).

## Requirements

Blackwall builds and runs on **Windows x64 only**. Everything below is what this
repository actually asks for; where a number appears, it comes from the tree
rather than from a guess.

* **Windows 10 x64 or newer.** The build needs the Windows 10 SDK (below), and the
  unified-memory path loads `MapViewOfFile3` and `VirtualAlloc2` from
  `kernelbase.dll` (`src/shims/xgameruntime_shim.cpp`), which Windows has shipped
  since Windows 10 version 1803 (build 17134). x64 is not a preference: the runner
  maps x86-64 guest PE32+ images into its own process.
* **CMake 3.20 or newer** — `cmake_minimum_required(VERSION 3.20)`, the first line
  of `CMakeLists.txt`.
* **A C++20 compiler.** `CMAKE_CXX_STANDARD 20` with
  `CMAKE_CXX_STANDARD_REQUIRED ON` (`CMakeLists.txt`). CI uses **MSVC**: the
  `build-and-test` job on `windows-latest` sets up the x64 environment with
  `ilammy/msvc-dev-cmd` (`.github/workflows/ci.yml`), so the toolset this project
  is known to build with is the Visual Studio 2022 x64 MSVC toolset.
  `CMakeLists.txt` also has a MinGW-w64 branch, but CI does not build it.
* **Ninja** — every configure line in the tree (`ci.yml`, `.gitlab-ci.yml`) passes
  `-G Ninja`.
* **The Windows SDK** installed by the same Visual Studio workload. The build
  links `d3d12`, `dxgi`, `d3dcompiler`, `ole32` and `uuid` (`CMakeLists.txt`) and
  includes `d3d12.h` and `dxgi1_6.h`; no SDK version is pinned anywhere in the
  tree, so any recent SDK that ships those headers and import libraries works.
* **A D3D12 driver at feature level 12_0 or 11_0.** `D3D12Backend::Initialize`
  asks for `D3D_FEATURE_LEVEL_12_0` and falls back to `D3D_FEATURE_LEVEL_11_0`
  (`src/gpu/d3d12_backend.cpp`); if no adapter gives either one, startup fails with
  `Failed to create any D3D12 device (HW or WARP)`. Nothing in the tree queries or
  requires a WDDM version — there is no reference to WDDM in the sources or the
  build files — so the only driver requirement stated here is the one the code
  enforces. In practice a D3D12 device at that feature level means a WDDM 2.0 or
  newer driver.

**No discrete GPU is required.** The runner and the entire test suite work on
**WARP**, Windows' software rasterizer, which is why the graphics tests can run on
CI hardware with no GPU. WARP is slow and is not representative of in-game
performance: passing tests on WARP say nothing about frame rate.

## Fresh clone

These steps assume a fresh Windows machine with `git` and a GitHub account; the
repository is public, so no invitation is needed.

1. **Install the build tools.** In the Visual Studio Installer, install
   **Visual Studio 2022 Build Tools** (or any Visual Studio 2022 edition) with the
   **Desktop development with C++** workload. That workload provides the x64 MSVC
   compiler and the Windows SDK, and its **C++ CMake tools for Windows** component
   provides the `cmake` and `ninja` that the developer shell uses.
2. **Clone the repository.** `gh repo clone Blackwall-xs/blackwall-core` if the
   GitHub CLI is authenticated, otherwise
   `git clone https://github.com/Blackwall-xs/blackwall-core.git`.
3. **Open a shell that already has the compiler.** Either start **x64 Native Tools
   Command Prompt for VS 2022** from the Start menu, or locate `vcvars64.bat` with
   `vswhere` and call it from `cmd` — never hardcode an installation path:
   ```bat
   for /f "usebackq tokens=*" %i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%i"
   call "%VSPATH%\VC\Auxiliary\Build\vcvars64.bat"
   ```
   `where cl` printing a path means the shell is ready. A plain `cmd` or PowerShell
   window is not: without this step configure fails looking for the compiler.
4. **Configure, build and test** from the repository root:
   ```bat
   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
   cmake --build build
   ctest --test-dir build --output-on-failure
   ```
   `ctest` must pass in full (`100% tests passed, 0 tests failed`) before you open
   a pull request.
5. **Enable the repository hooks.** This is expected of every clone, not an
   optional extra: the `protect-main` ruleset stops direct pushes to `main` on
   the server, and the hook is a fast local guard:
   ```bat
   git config core.hooksPath .githooks
   ```
   `git config --get core.hooksPath` must print `.githooks`.
6. **Know where the local gates are.** `python tools/check_gates.py` is the local
   gate script, and it is the same one CI runs: `G1` hygiene (no personal absolute
   paths, no forbidden binaries or game assets in the tracked tree), `G2` docs (every
   relative markdown link resolves), `G3` scripts (every `tools/*.py` parses) and `G4`
   status (the committed status artifacts and the generated shared baseline header
   blocks are exactly what `python
   tools/generate_status.py` produces, every document quotes the opcode figure,
   CTest baseline and AAA readiness total the Tier 3 tracker carries, the
   registered Windows CTest target count in `CMakeLists.txt` equals that baseline,
   the other current-state baseline and target-profile wordings outside the
   generated block match the tracker and `CMakeLists.txt` (issue #709), and a
   hand-edited shared baseline header line fails the gate),
   `G5` asset
   policy (no tracked file above 2 MiB, none with binary magic or a NUL byte, and no
   long encoded run in text; see [CONTRIBUTING.md](CONTRIBUTING.md) section 10),
   `G6` test labels (every managed CTest target carries contract labels from `cpu`,
   `gpu`, `win32`, `linux-safe` and `vulkan`, and the Windows target count matches
   the baseline; see [docs/TESTING.md](docs/TESTING.md)) and `G7` wording (no
   user-facing string or document labels Blackwall as an emulator, and every runner
   switch row in `docs/ENV_SWITCHES.md` names a reader site that exists; see
   [CONTRIBUTING.md](CONTRIBUTING.md) section 10). After
   you open the pull request, `.github/workflows/ci.yml` runs `gates` (display name
   `Gates G1-G4`, the required check context; G1-G7 checks on `ubuntu-latest`),
   `build-and-test` (the Release configure, build and full `ctest` run above on
   `windows-latest`, `ctest -L cpu` then `ctest -L gpu`, then the 120-frame
   frame-log probe and baseline comparison of issue #652), `stage4-bench` (display
   name `Stage 4 bench report`, the warm, cold cache and 30 fps tier bench runs
   with their performance gate), `cpu-shader-linux` (the RDNA2 CPU host tests),
   `xmem-mapping-linux` (the mapping engine target on `ubuntu-latest`),
   `vulkan-portable-linux` (the portable Vulkan host tests with no display) and
   `sanitizers-linux` (issue #775: the portable Linux host targets in a
   separate build tree with the address and undefined sanitizers, non-required
   until one clean run is recorded). Two
   optional hardware GPU lanes, `live-gpu-windows` and `live-vulkan-linux`, run
   only on manual `workflow_dispatch` on self-hosted runners; their runner
   requirements and evidence artifacts are in [docs/TESTING.md](docs/TESTING.md).
   The `protect-main` ruleset requires four checks, by their display names: `Gates
   G1-G4`, `build-and-test`, `Stage 4 bench report` and `xmem-mapping-linux`.

## Architecture Overview

| Subsystem | Shims & Core Modules | Maturity |
| :--- | :--- | :--- |
| **Package, PE64 Loader & Zen 2 CPU VEH** | `MicrosoftGame.Config` parser (`XboxGen9`/`Scarlett`), `PackageVfs`, PE32+ in-process mapper (`DIR64`/`HIGHLOW` relocs, guest TLS carrier, named/ordinal IAT, API-set redirection, dynamic `LoadLibrary` shim routing, x64 auto-stubs), and Windows VEH handling for the Zen 2 / SSE4a instructions missing on Intel CPUs (`CLWB`, `CLZERO` + 12-byte loop, `RDPRU`, `MONITORX`, `MWAITX`, `RDPID`, `EXTRQ`, `INSERTQ`) | **Synthetic tests** |
| **GDK Runtime (`xgameruntime.dll`)** | C ABI for `XGameRuntime*`, `XTaskQueue*`, `XAsync*`, `XUser*` (offline profile, XUID, gamertag components, gamer picture, offline `XBL3.0` tokens/signatures, privileges, deferrals), disk-backed `XGameSave*`, `XSystem*`, `XThread*`, `InitializeApiImpl`/`Ex`/`Ex2`, app lifecycle notifications (`RegisterApp*ChangeNotification`), **14** `QueryApiImpl` COM tables (`XAsync`/`XTaskQueue`, `XNetworking`, `XGame`, `XSystem`, `XUser`, `XGameSave`, `XFeature`, `XGameEvent`, `XPackage`, `XStore`, `XGameUI`, `XPersistentLocalStorage`, `XDisplay`, `XSpeechSynthesizer`), plus offline `Xbl*` XSAPI & `XWinRT*` helpers | **Synthetic tests (core GDK); offline shims (XSAPI/Store/UI)** |
| **Console Memory (`xmem.dll` / `xgameruntime.dll`)** | `XMemAlloc`/`Free` hooks, `XMemVirtualAlloc`/`Free` (`MEM_GRAPHICS`, 64 KB/2 MB/4 MB pages, Win32 `MEM_RESERVE_PLACEHOLDER`), 64 KiB physical page table (`XMemAllocatePhysicalPages`, `FreePhysicalPages`, `MapPhysicalPages` via `MapViewOfFile3`, `MapPhysicalPagesScatter`), `XMemVirtualQuery`, `XMemGetWorkingSetStatistics`, `XMemTransferMemory`, `XMemIsToolsMemAvailable`, and `UnifiedMemoryManager` physical-virtual aliasing | **Tier 2 complete + tests** |
| **Graphics (`d3d12_xs.dll` / `xg_xs.dll`)** | `d3d12_xs.dll` Xbox COM proxy wrappers over PC D3D12 (`--gpu` or `--warp`: device, queues `0x2`/`0x10`, fences, descriptor heaps, allocators, root signatures, PSOs, `CreateHeap`/`CreatePlacedResource`, residency/tiling slots, `FlushPipelineX`, `PresentX` frame pacing, guest texture upload) + `xg_xs.dll` (`XGComputeOptimalSwizzleMode`, `XGSuggestSwizzleMode`, `XGCreateTexture2DComputer`, `XGCreateTextureComputer`, console `4KB_S` swizzle layout) | **Synthetic tests only; AAA slots in progress** |
| **Ray Tracing (`XboxBvhBuilder.dll` / DXR)** | 8 C exports + all **16** MSVC-mangled `XboxBvhBuilder` C++ ABI exports, `ID3D12Device5` Hardware DXR BLAS/TLAS & `ID3D12StateObject` RTPSO, `D3D12XboxGetShaderIdentifier`, SBT validation, `D3D12XboxDispatchRays`, `D3D12XboxTraceRayInline`, and deterministic software BVH fallback (`rt_bvh.cpp`) | **Tier 2/3 shims + tests** |
| **Shader Pipeline & Vulkan Bridge** | DXIL/DXBC/`XDAT`/`FSPX`/`XS2` container parser & Xbox-chunk stripper; GFX10/RDNA2 → DXIL lifter (ISA/operand decoder, SSA IR, LLVM 3.7 bitcode, control-flow structuring, `PSV0`/`ISG1`/`OSG1`/`PSG1`, `dx.resources`, `dxil.dll` validation — **468 of the 468 GFX10 opcodes the tracker counts**); dynamic `VulkanBackend` (`vulkan-1`/`libvulkan`, `vkd3d-proton` probe, device/queue/buffer copy, live SPIR-V pipelines and Win32 swapchain present, `d3d12_xs` dispatch bridge) | **Tier 3 in progress** |
| **DirectStorage & XVD (`dstorage_xs.dll` / `dstorage.dll` / `xcrdapi.dll`)** | Async worker queues, file/memory/XVD reads, fence callbacks, status arrays, cancellation, `GDeflate` (`0x04 0xFB` 32-lane DEFLATE), multi-lane rANS `BCPack` (BC1–BC7, pinned by byte-exact synthetic vectors) & `'SXCR'` codecs, unencrypted `.xvd` parser + `PackageVfs::MountXvd`, caller-keyed AES-128-CBC / SHA-256 XVD decryption (`SetContentKey`), demand-paged streaming of XVD-backed reads with a resident page budget, read-ahead and page-fault counters (`DStorageSetStreamingConfiguration` / `DStorageGetPageFaultStats` / `DStorageGetStats` / `DStorageGetConfiguration`), and the container's own SHA-256 hash tree over its stored blocks (per-block verification against the header's root hash, tampered pages refused) with a mutable logical-to-physical block table the reads remap through (`VerifyHashTree` / `MapMutableBlock`, `test_xvd_container`) | **Tier 2 complete + tests** |
| **Audio (`xaudio2_9.dll` / `AcpHal.dll` / `xapu.dll` / `chad.dll`)** | Guest-facing `IXAudio2` & voices over host XAudio2 2.9 (or silent headless output), 2048-byte `XMA2` / WMA Pro 512-sample MDCT decoder, `AcpHal.dll` APU/SHAPE memory & context shims, `xapu.dll` command/result queue, and `chad.dll` hardware DSP stream shim | **Synthetic tests (XAudio2); shims (AcpHal/xapu/chad)** |
| **Input (`GameInput.dll`)** | Ordinal `#1` (`GameInputCreate`), virtual Xbox Series controller, keyboard and mouse, raw HID DualShock 4/DualSense reports (USB and Bluetooth), a configurable keyboard + mouse to gamepad map, reading history (`Current`/`Next`/`Previous`), deterministic input injection, XInput host controller polling and rumble forwarding, and the pads' own haptics output reports: the console's four motors reach a DualSense over HID (two on a DualShock 4, two on XInput) through the same GameInput call | **Synthetic tests** |
| **Middleware & Networking (`Bink2Scarlett`, `amd_fidelityfx_*`, `libHttpClient.GDK`, `XCurl`)** | `Bink2Scarlett.dll` (36 exports): `KB2` bitstream frames whose skip packets keep the previous picture instead of failing the stream, intra/inter/skip macroblocks with half-pel motion compensation and dequantized DCT residuals written as planar YUV/alpha into the title's frame buffers, slice-coded frames with the in-loop deblocking filter, the `KB2` header revisions with declared track formats, and the MDCT, block DCT-IV and lapped RDFT audio tracks decoded to PCM with track selection and audio/video timestamp sync; `amd_fidelityfx_loader/upscaler_xbox.dll` (22 exports): FSR 2/3 temporal history, and a CPU RGBA path beside an `ffx_upscaler_shim` dispatch with the DX12 `ID3D12Resource*`/`ID3D12GraphicsCommandList*` shape (FSR EASU/RCAS); and deterministic offline `libHttpClient.GDK.dll` / `XCurl.dll` registries | **Offline/partial shims + tests** |

## What runs today

* **Nothing commercial, and nothing end to end.** The runner is not at the point where a retail package boots, draws and stays playable, so this repository carries no frame-rate figure, no capture and no compatibility list for any commercial title. Any such claim elsewhere is ahead of the code.
* **What the test suite does run:** the synthetic x86-64 PE packages built from source here (`hello_scarlett`, `rt_showcase`, `scarlett_arena`, and the `gen9_bringup` title the full-stack harness judges), through the same PE loader, XMem layer, `d3d12_xs` translation and present path, headless on WARP in CI and on a hardware adapter locally. The commands are in [Running the Synthetic Test Titles](#running-the-synthetic-test-titles).
* **What that proves:** that each layer loads, links and returns the values the tests expect, and that the end-to-end synthetic demo completes. It does not prove that an arbitrary commercial title boots, renders or reaches a playable frame rate.

## Current Limitations

* **RDNA2 shader opcode coverage:** The `XS2` → DXIL lifter validates through `dxil.dll` for the 468 of the 468 GFX10 opcodes the tracker counts. The forms outside that count (the relative-index family, the wave-mask writes, `s_swappc_b64`, `s_rfe_b64` and the three VOP3-encoded f16 interpolation forms), as listed in `docs/TIER3_PROGRESS.md`, are named in `LiftReport::unsupported_opcodes` instead of being silently zeroed, which the strict policy turns into a refusal; that is Tier 3 work.
* **D3D12.X & Vulkan coverage:** `d3d12_xs` COM proxies cover the vtable slots exercised by the synthetic packages; a commercial title will hit unimplemented Xbox-specific slots. `VulkanBackend` runs live graphics and compute SPIR-V pipelines and a Win32 swapchain (`test_vulkan_backend`), but the runner itself still presents through D3D12 on Windows, so that path is the cross-platform bridge rather than the path a title takes here.
* **Presentation & guest uploads:** Alt+Enter toggles borderless fullscreen (no exclusive fullscreen). A present is paced to `SetFrameIntervalX`'s interval by the display's own vblank (`IDXGIOutput::WaitForVBlank`) when the swap chain's output answers one, and by the runner's high-resolution timer when it does not (`BLACKWALL_PRESENT_VSYNC=0` forces the timer; `--fcap N` states a rate ahead of the title's own). `D3D12XboxGetPresentPacingStats` reports the frames presented, the missed and late frames, the waits each clock was handed and the present latency. Guest CPU writes to texture addresses are uploaded once per presented frame before the first submit.
* **Audio, codecs & online services:** `XAudio2` effect chains are forwarded to the host voice, and the silent output path executes the title's own effect objects once per 10 ms pass over a silence block of the pass's width (format locked, parameters delivered, bounded at 8 slots, passthrough on any failure, issue `#626`), so an effect's audio output is not observable on the quiet path and a host engine that refuses a chain still keeps its slot state guest-side without calling the objects. `BCPack` entropy decoding is checked for shape rather than against a byte-exact real stream, and `Bink2` decodes `B2BS` bit-packed frames rather than every shipped variant. `libHttpClient`, `XCurl`, `Xbl*` XSAPI, `XStore`, and `XWinRT*` are offline shim implementations: there is no live Xbox Live connectivity, and retail XVD decryption needs keys the caller already holds (acquiring them is out of scope per ADR 0003).
* **Child-process boot:** The default boot is in-process; with `--mode child` Blackwall sets the shim directory ahead of `System32` and fixes all four boot-mode switches to their child defaults. `--child-process` and `--no-in-process` turn off only in-process mapping, so import routing, the TLS slot-0 redirect and the window keep the interactive defaults. Any DLL placed directly beside the guest executable still takes loader precedence.

See [docs/README.md](docs/README.md) for the full documentation index ([Architecture](docs/ARCHITECTURE.md), [Roadmap](docs/ROADMAP.md), [Handoff](docs/HANDOFF.md)). The plan, the glossary, the ADRs, the reverse-engineering studies and the closed task files live in [docs/plan/](docs/plan/README.md), together with the gates that used to run in their own repository.

**Language and licence.** The core is C++20/CMake under GPL-3.0-or-later, per
[ADR 0001](docs/plan/adr/0001-cplusplus-core-language.md):
C++, Blackwall's own core, with any per-component exception carrying a measurement. [`LICENSE`](LICENSE) holds the GPL-3.0 text. Most source files
in the tree (`src/`, `include/`, `tests/`, `tools/`) carry an
`SPDX-License-Identifier: GPL-3.0-or-later` line, the remaining ones are being
brought into line, and new files carry it from their first commit.

## Building & Running Tests

The host requirements are listed under [Requirements](#requirements) and the
step-by-step for a fresh machine under [Fresh clone](#fresh-clone). From a
developer shell in the repository root:

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

To run one CTest label set instead of the whole suite (`ctest --test-dir build
-L cpu`, `-L gpu`, `-L vulkan`, `-L win32`, or the Linux host sets), see
[docs/TESTING.md](docs/TESTING.md). A live-GPU target that cannot run on the
host (a WARP software adapter, no adapter, or no D3D12 debug layer) exits 77
and prints one `[blackwall-skip]` line, so CTest lists it as Skipped, not
Passed, and the suite still exits 0; `python tools/generate_status.py
--build-dir build` counts the skipped targets.

`./build/blackwall --version` prints the project version and licence. The
version lives in one place, `project(Blackwall VERSION x.y.z ...)` in
[`CMakeLists.txt`](CMakeLists.txt); the build passes it to
[`include/blackwall/version.hpp`](include/blackwall/version.hpp), and
`test_version` checks the two agree. Add `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` to
treat warnings as errors, which is what CI does; the scaffolding targets
compile clean at `/W4` (MSVC) and `-Wall -Wextra` (GCC/Clang).

`./build/blackwall_bench` is the M1 measurement harness: it runs the synthetic
frame loop once per adapter the host offers and prints the per-title report of
frame time, page-op cost, bytes copied per frame and the integrated-against-
discrete comparison (`--json PATH` stores the same numbers). The
`--cache-mode cold|warm` option selects a cleared or warmed translation cache
and `--budget-tier 30fps|60fps` judges the run against a generic performance
budget tier; the
`stage4-bench` CI job runs the default warm, cold cache and 30 fps invocations
and gates all three reports (docs/BENCHMARKS.md sections 6.5 and 6.6). It takes
no title and no game data; the measured quantities, the arms and the honest
limits are in [docs/BENCHMARKS.md](docs/BENCHMARKS.md).

## Repository gates

```bash
python tools/check_gates.py
```

`G1 (hygiene)` rejects personal absolute paths and forbidden binary/game-asset
files in the tracked tree, `G2 (docs)` rejects broken relative markdown links,
`G3 (scripts)` checks that `tools/*.py` parses, `G4 (status)` checks that
`docs/status.svg`, `docs/status.html` and the status block below are exactly what
`python tools/generate_status.py` renders, that the generated shared baseline
header blocks in `docs/AAA_READINESS.md`, `docs/HANDOFF.md` and
`docs/TIER3_PROGRESS.md` match a fresh render (a hand-edited block or a
branch-specific baseline line fails the gate, issue #670), that the other
current-state baseline and target-profile wordings outside the generated block
match the tracker and `CMakeLists.txt` (issue #709), that every document
quotes the same
opcode figure, CTest baseline and AAA readiness total as `docs/TIER3_PROGRESS.md`
and `docs/AAA_READINESS.md`, and that the registered Windows CTest target count in
`CMakeLists.txt` equals that CTest baseline, `G5 (asset policy)` rejects tracked files above
the 2 MiB size cap, files with binary magic or a NUL byte, and long encoded runs
in text, with an explicit allowlist in `tools/check_gates.py` for documented
fixtures and generated assets ([CONTRIBUTING.md](CONTRIBUTING.md) section 10), and
`G6 (test labels)` checks the CTest label contract in `CMakeLists.txt`
([docs/TESTING.md](docs/TESTING.md)), and `G7 (wording)` rejects a user-facing
string or document that labels Blackwall as an emulator, with an explicit
allowlist for the files that state the rule, and fails when a runner switch row
in `docs/ENV_SWITCHES.md` names a reader-site path that does not exist
([CONTRIBUTING.md](CONTRIBUTING.md) section 10). CI runs the same script on every push and
pull request.

## Running the Synthetic Test Titles

```bash
# Inspect a Game Core package manifest and PE imports
./build/blackwall inspect build/packages/hello_scarlett

# Boot the synthetic hello_scarlett title headlessly
./build/blackwall boot build/packages/hello_scarlett --headless --frames 3

# Boot the synthetic ray-tracing showcase and dump a rendered RT frame
./build/blackwall boot build/packages/rt_showcase --headless --frames 2 --rt-dump rt_frame.ppm

# Run the full-stack end-to-end synthetic game demo
./build/test_scarlett_arena_e2e

# Run the full-stack Gen9 bring-up harness: it builds the package, validates the
# shipped RDNA2 stage, boots the title in-process and twice as a child process,
# boots it on the Vulkan backend where the host has one, and round-trips a
# console-layout texture
./build/test_gen9_bringup_e2e
```

## Running a Package

This is the intended path for a package the user already owns. It is wired up and documented here so the shape of the work is visible, but it is **not** verified end to end on a commercial title today.

```bash
# From the directory containing blackwall.exe and the shim DLLs
blackwall boot "<extracted package>\Mount" --in-process --gpu --stats
```

* **Flags:** a boot with no flag uses the interactive default mode: in-process mapping (`--in-process` is the default; `--mode child`, `--child-process` or `--no-in-process` select the child process), import routing on (`--no-import-routing` turns it off), TLS slot-0 redirect on (`--no-tls-slot0-redirect` turns it off) and a visible present window (`--headless` hides it, `--window` shows it); `--mode interactive|child` fixes all four switches at once and an individual flag still overrides the mode; `--gpu` (default) uses the hardware adapter while `--warp` selects the software rasterizer; `--stats` prints FPS and D3D12 counts every second; `--fcap N` sets the frame cap (`--fcap 0` uncapped); `--trace` logs shim calls.
* **Controls:** Keyboard when focused (Arrows = D-pad, WASD = left stick, IJKL = right stick, Enter/Space = A, Esc/Backspace = B, X = X, Y = Y, Q/E = shoulders, 1/3 = triggers, Tab = View, P = Menu) or the first connected XInput controller (with rumble).
* **Exit & saves:** Stop the runner with `Ctrl+C` in the console. Save files are stored per user under `%LOCALAPPDATA%\Blackwall\saves\<user-id>\<configuration-id>`, and persistent local storage under `%LOCALAPPDATA%\Blackwall\pls\<user-id>`; the first default-layout open copies the legacy `%TEMP%\blackwall_saves\<configuration-id>` (or `%TEMP%\blackwall_pls`) tree into place once, leaving the old tree untouched. Setting `BLACKWALL_SAVE_ROOT` overrides both roots, keeps the old layout (`<root>\<configuration-id>` and `<root>\pls`) and skips that migration.
