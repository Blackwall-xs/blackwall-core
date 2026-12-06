# Blackwall Architecture

Technical overview of the Blackwall C++20/CMake Xbox Series X|S (Scarlett / Gen9 Game Core) title runner (GPL-3.0-or-later). It is not an emulator: it maps a title's own x64 code and replaces console libraries, and it emulates no console CPU and no console hardware. "HLE" in this tree means reimplementing a console library's API on host services, not hardware emulation.

## 1. Repository Layout

| Directory | Purpose |
| :--- | :--- |
| `include/blackwall/` | Public C ABI headers (`gdk/`, `gpu/`, `audio/`, `input/`, `io/`, `middleware/`, `net/`) and internal C++ headers (`core/`, `kernel/`, `loader/`, `runtime/`) |
| `src/core/` | Config, status codes (`Status`), and shared types |
| `src/loader/` | `MicrosoftGame.Config` parser, `PackageVfs`, `.xvd` container parser & AES-128-CBC/SHA-256 crypto (`xvd_container`), PE32+ parser (`pe_loader`), in-process PE mapper (`pe_mapper`), E1 import routing table and run report (`import_router`), guest TLS/module helpers (`guest_modules`), x64 auto-stub thunks (`stub_thunk`), and the Zen 2 console CPU VEH instruction handler (`console_insn`; individual instructions, not CPU emulation) |
| `src/kernel/` | `xmemory` (`UnifiedMemoryManager` physical-virtual aliasing), `xruntime`, `xstorage` |
| `src/runtime/` | `emulator` orchestration and `virtual_drive` mapping (the module name is historical: it is the runner's top-level state machine, not hardware emulation) |
| `src/gpu/` | `d3d12_backend`, `vulkan_backend` (dynamic Vulkan/`vkd3d-proton` bridge), `xg_layout` (console `4KB_S` swizzle/tiling), `shader_ir` (DXIL/DXBC/`XDAT`/`FSPX` parser & stripper), `rdna2_isa` / `rdna2_native` / `rdna2_ir` / `dxil_bitcode` / `rdna2_lifter` / `dxil_validator` (RDNA2 `XS2` → DXIL lifter), `rt_bvh` (acceleration structures + software BVH) |
| `src/shims/` | 18 guest-facing DLL shims: `xgameruntime`, `xmem`, `d3d12_xs`, `xg_xs`, `XboxBvhBuilder`, `dstorage`, `dstorage_xs`, `xcrdapi`, `AcpHal`, `xapu`, `chad`, `xaudio2_9`, `GameInput`, `Bink2Scarlett`, `amd_fidelityfx_loader_xbox`, `amd_fidelityfx_upscaler_xbox`, `libHttpClient.GDK`, `XCurl` |
| `tests/` | 31 CTest unit/integration targets (including `test_tier12_parity`) and synthetic Gen9 test titles (`hello_scarlett`, `rt_showcase`, `scarlett_arena`, `iat_probe`) |
| `.github/workflows/` | GitHub Actions CI (`ci.yml`) building and running CTest on `windows-latest` and `ubuntu-latest` |

## 2. Execution Flow

1. **Package Inspection & Mounting** (`game_config.cpp`, `package_vfs.cpp`, `xvd_container.cpp`): Parses `MicrosoftGame.Config` (`XboxGen9`/`Scarlett`), mounts package directories or `.xvd` containers (unencrypted or caller-keyed AES-128-CBC with SHA-256 verification), and locates the guest entry point.
2. **PE32+ Loading, Import Routing & Zen 2 VEH** (`pe_loader.cpp`, `pe_mapper.cpp`, `import_router.cpp`, `guest_modules.cpp`, `console_insn.cpp`): Maps the x86-64 PE32+ image in-process (`--in-process`) or launches a child process with the shim directory prioritized ahead of `System32`. Applies `DIR64`/`HIGHLOW` relocations, provisions guest implicit TLS via a carrier DLL, redirects API-sets and dynamic `LoadLibrary` shim loads, emits x64 auto-stub thunks (`stub_thunk.cpp`) for unknown imports. With `--import-routing` (off by default) every static import is classified by the ordered `ImportRouter` rule into one of four buckets — `replacement` (shim or targeted HLE override), `title_dll` (module shipped inside the title package, loaded from the package directory), `windows_dll` (stock Windows x64) and `logged_stub` (unresolved); the delay-load IAT is resolved eagerly through the same rule, so a lazily bound import takes the same route as a static one. An in-process run with `--report <path>` writes `report.json`: per-bucket counts plus every logged stub with hit count, return value and last four arguments. The report is a local diagnostic, git-ignored, written only when both switches are given, and holds no import table, image size or module list. The loader also installs the Windows Vectored Exception Handler (`console_insn::InstallVectoredHandler`) to emulate Zen 2 / SSE4a instructions (`CLWB`, `CLZERO` & 12-byte `CLZERO` loop, `RDPRU`, `MONITORX`, `MWAITX`, `RDPID`, `EXTRQ`, `INSERTQ`) on host CPUs that lack them.
3. **Runtime & Hardware Proxying** (`src/shims/`): Intercepts GDK, memory, D3D12.X, DXR, DirectStorage, audio, input, middleware, and networking calls through Blackwall's 18 DLL shims.

## 3. GDK Runtime, Memory & `QueryApiImpl` (`xgameruntime` / `xmem`)

`xgameruntime.dll` implements flat C ABI exports (`include/blackwall/gdk/xgameruntime_abi.h`) and COM vtables returned by `QueryApiImpl` (`src/shims/xgr_api_tables.cpp`), while `xmem.dll` (`src/shims/xmem_shim.cpp` + `xmem.def`) exposes the standalone console memory DLL surface:

* **Initialization & App Lifecycle**: `InitializeApiImpl`, `InitializeApiImplEx`, `InitializeApiImplEx2`, `UninitializeApiImpl`, `XErrorReport`, `RegisterAppStateChangeNotification`, `UnregisterAppStateChangeNotification`, `RegisterAppConstrainedChangeNotification`, `UnregisterAppConstrainedChangeNotification`.
* **Async & Task Queues (`xgr_task_queue.cpp`)**: `XTaskQueue` (`Manual`, `ThreadPool`, `SerializedThreadPool` across `Work`/`Completion` ports, delayed callbacks, monitors, termination) and `XAsync` / `HleAsyncState` payload/handle delivery.
* **14 `QueryApiImpl` Runtime Areas**:
  * `{073B7DCB}` (`XAsync`/`XTaskQueue`/`XThread`), `{37E56907}` (`XNetworking`), `{973A344E}`/`{2549F142}` (`XGame`), `{E349BD1A}`/`{67CE4BFC}` (`XSystem`), `{01ACD177}`/`{079415E3}`/`{CEF4FAC0}` (`XUser`, 37 slots), `{704C3F58}` (`XGameSave`, 33 slots), `{8836FE87}` (`XFeature`), `{BBFBDCC7}` (`XGameEvent`), `{AF406016}`/`{F92D8712}` (`XPackage`, 39 slots), `{0DD112AC}`/`{B09D803C}`/`{2D42FEA5}` (`XStore`, 77 slots), `{DFCD4649}`/`{EAF669DF}` (`XGameUI`, 20 slots), `{F4FAF4D4}`/`{D29411DF}`/`{41A4E10C}` (`XPersistentLocalStorage`, 8 slots), `{03F0FE74}`/`{35F07670}` + `{1B339674}` + `{A4F1AEE2}`/`{22E672D7}` (`XDisplay` HDR/Shell/Capture), and `{3E241977}`/`{D722B373}` (`XSpeechSynthesizer`, 22 slots).
* **Console Memory & Physical Pages (`xgameruntime_shim.cpp`, `xmem_shim.cpp`, `xmemory.cpp`)**: `XMemAlloc`/`Free` hooks, `XMemVirtualAlloc`/`Free` (4 KB / 64 KB / 2 MB / `MEM_GRAPHICS` and Win32 `MEM_RESERVE_PLACEHOLDER` via `VirtualAlloc2`), 64 KiB physical page table (`XMemAllocatePhysicalPages` returning 4 KiB frame indices in multiples of 16, `XMemFreePhysicalPages`, `XMemMapPhysicalPages` via `MapViewOfFile3`, `XMemMapPhysicalPagesScatter`), `XMemVirtualQuery`, `XMemGetWorkingSetStatistics`, `XMemTransferMemory`, `XMemIsToolsMemAvailable`, and `UnifiedMemoryManager` 64 KB / 4 MB physical-virtual aliasing.
* **Offline XSAPI & WinRT**: Offline HLE `Xbl*` services (profile, achievements, multiplayer sessions) and `XWinRT*` string/activation helpers.

## 4. Graphics, Ray Tracing, Shaders & Vulkan Bridge

* **D3D12.X (`d3d12_xs_shim.cpp`, `d3d12_backend.cpp`)**: Wraps `ID3D12Device`, command queues (`0x2`/`0x10`), fences, descriptor heaps, root signatures, PSOs, resources, `CreateHeap`/`CreatePlacedResource`, residency/tiling slots (`MakeResident`, `Evict`, `CreateReservedResource`, `GetAdapterLuid`, `CreatePipelineLibrary`, `SetStablePowerState`, `SetResidencyPriority`), command lists (`FlushPipelineX` UAV barrier at slot `67`/`69`), and `PresentX` frame pacing over PC D3D12 (`--gpu` or `--warp`).
* **Texture Layout (`xg_xs_shim.cpp`, `xg_layout.cpp`)**: `XGComputeOptimalSwizzleMode`, `XGSuggestSwizzleMode`, `XGCreateTexture2DComputer`, `XGCreateTextureComputer`, and console `4KB_S` texel addressing/conversion.
* **Ray Tracing (`XboxBvhBuilder.dll`, `d3d12_xs_shim.cpp`, `rt_bvh.cpp`)**: Exposes both Blackwall's 8 C BVH exports and all **12** MSVC-mangled `XboxBvhBuilder` C++ ABI exports (`xbox_bvh_builder.def`), alongside `ID3D12Device5` BLAS/TLAS builds, `ID3D12StateObject` RTPSO, `D3D12XboxGetShaderIdentifier`, `D3D12XboxDispatchRays`, `D3D12XboxTraceRayInline`, and a deterministic software BVH fallback.
* **Shaders (`shader_ir.cpp`, `rdna2_*.cpp`, `dxil_bitcode.cpp`, `dxil_validator.cpp`)**: Parses DXIL/DXBC/`XDAT`/`FSPX`/`XS2` containers, strips Xbox-private chunks (`XBOX`/`XS2M`), extracts `XBCH`/`FSSM` native programs, decodes GFX10/RDNA2 ISA & operands into SSA IR, lowers `EXEC` masks, `SMEM`/`MUBUF`/`MIMG`, and `image_bvh_intersect_ray` (SM 6.5 `dx.op.rayQuery_*`), and emits `dxil.dll`-validated LLVM 3.7 DXIL bitcode (`SFI0`/`ISG1`/`OSG1`/`PSV0`/`DXIL`). Currently lowers 34 opcodes; ~436 additional GFX10/RDNA2 opcodes remain for broad AAA shader compatibility.
* **Vulkan Bridge (`vulkan_backend.cpp`)**: Dynamically loads `vulkan-1.dll` / `libvulkan.so.1` (zero compile-time SDK requirement), probes `vkd3d-proton` and `VK_KHR_ray_tracing_*` / `dynamic_rendering` extensions, verifies `VkDevice` + command/fence/buffer round-trips, and bridges `d3d12_xs` synthetic resource/command-list dispatch. Full D3D12.X → Vulkan raster/compute/swapchain translation is still in progress.

## 5. Storage, Audio, Input & Middleware

* **DirectStorage & XVD (`dstorage_shim.cpp`, `dstorage_guest.cpp`, `xvd_container.cpp`)**: Async worker queues, `.xvd` mounting & caller-keyed AES-128-CBC/SHA-256 verification, `GDeflate` (`0x04 0xFB` 32-lane DEFLATE), basic `BCPack`, and `'SXCR'`.
* **Audio (`xaudio2_shim.cpp`, `xma2_decoder.cpp`, `xaudio2_guest.cpp`, `acphal_shim.cpp`, `xapu_shim.cpp`, `chad_shim.cpp`)**: Guest-facing `IXAudio2` / voices over host XAudio2 2.9 (or `xaudio2_null_output`), 2048-byte `XMA2` / WMA Pro 512-sample MDCT decoding, `AcpHal` APU/SHAPE shims, `xapu.dll` command queue, and `chad.dll` DSP stream shims.
* **Input & Middleware (`gameinput_shim.cpp`, `bink2_scarlett_shim.cpp`, `ffx_upscaler_shim.cpp`, `libhttpclient_shim.cpp`, `xcurl_shim.cpp`)**: `GameInput` virtual controller/keyboard + XInput & rumble forwarding; `Bink2` `KB2` `Y420`/`Y42A`/`YRLE` → `RGBA8`; CPU + D3D12 compute FSR EASU+RCAS; offline `libHttpClient.GDK` & `XCurl`.

## 6. Verification & Status Generation

* **Build & Tests**: `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build && ctest --test-dir build --output-on-failure` (**31/31** CTest targets, measured 2026-12-05).
* **Status Dashboard**: `python tools/generate_status.py --build-dir build` inspects ABI headers, `.def` files, `CMakeLists.txt`, and `LastTest.log` to regenerate `docs/status.svg`, `docs/status_concept_destruction.svg`, `docs/status.html`, and the `README.md` status block.
