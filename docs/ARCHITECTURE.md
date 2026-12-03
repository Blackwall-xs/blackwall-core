# Blackwall Architecture

Technical overview of the Blackwall C++20/CMake Xbox Series X|S (Scarlett / Gen9 Game Core) high-level emulation (HLE) runner, adapted from the Blackwall base under GPL-3.0-or-later.

## 1. Repository Layout

| Directory | Purpose |
|---|---|
| `include/blackwall/` | Public C ABI headers (`gdk/`, `gpu/`, `audio/`, `input/`, `io/`, `middleware/`, `net/`) and internal C++ headers (`core/`, `kernel/`, `loader/`, `runtime/`) |
| `src/core/` | Config, status codes (`Status`), and shared types |
| `src/loader/` | `MicrosoftGame.Config` parser, `PackageVfs`, unencrypted `.xvd` parser, PE32+ parser (`pe_loader`), in-process PE mapper (`pe_mapper`), `guest_modules`, and x64 auto-stub thunks (`stub_thunk`) |
| `src/kernel/` | `xmemory` (aligned virtual allocations), `xruntime`, `xstorage` |
| `src/runtime/` | `emulator` orchestration and `virtual_drive` mapping |
| `src/gpu/` | `d3d12_backend`, `xg_layout` (console swizzle/tiling), `shader_ir` (DXIL/DXBC/`XDAT`/`FSPX` parser & stripper), `rdna2_isa` / `rdna2_native` / `rdna2_ir` / `dxil_bitcode` / `rdna2_lifter` (RDNA2 `XS2` → DXIL lifter), `rt_bvh` (acceleration structures + software BVH) |
| `src/shims/` | Guest-facing DLL shims (`xgameruntime`, `d3d12_xs`, `xg_xs`, `XboxBvhBuilder`, `dstorage`, `xcrdapi`, `AcpHal`, `xaudio2_9`, `GameInput`, `Bink2Scarlett`, `amd_fidelityfx_*_xbox`, `libHttpClient.GDK`, `XCurl`) |
| `tests/` | 26 CTest unit/integration targets and synthetic Gen9 test titles (`hello_scarlett`, `rt_showcase`, `scarlett_arena`, `iat_probe`) |

## 2. Execution Flow

1. **Package Inspection & Mounting** (`game_config.cpp`, `package_vfs.cpp`, `xvd_container.cpp`): Parses `MicrosoftGame.Config` (`XboxGen9`/`Scarlett`), mounts package roots or unencrypted `.xvd` containers, and resolves the executable entry point.
2. **PE32+ Loading & Import Resolution** (`pe_loader.cpp`, `pe_mapper.cpp`, `guest_modules.cpp`): Maps the guest x86-64 PE32+ image in-process (`--in-process`) or spawns a child process with the shim directory prioritized ahead of `System32`. Resolves `DIR64`/`HIGHLOW` relocations, guest TLS, API-set redirections, named/ordinal IAT entries, and generates x64 auto-stub thunks (`stub_thunk.cpp`) for unresolved imports.
3. **Runtime & Hardware Proxying** (`src/shims/`): Intercepts GDK, D3D12.X, DirectStorage, Audio, Input, and Networking calls through Blackwall's DLL shims.

## 3. GDK Runtime & `QueryApiImpl` (`xgameruntime`)

`xgameruntime.dll` implements both direct C ABI exports (`include/blackwall/gdk/xgameruntime_abi.h`) and guest-facing COM vtable objects returned by `QueryApiImpl` (`src/shims/xgr_api_tables.cpp`):

* **Async & Task Queues (`xgr_task_queue.cpp`)**: `XTaskQueue` supports `Manual`, `ThreadPool`, and `SerializedThreadPool` dispatch modes across `Work` and `Completion` ports, delayed callbacks, and termination callbacks. HLE async operations (`BeginHleAsync` / `CompleteHleAsync` / `HleAsyncState`) attach payloads (`result_payload`) or handles (`result_handle`) to `XAsyncBlock` until consumed by `*Result()`.
* **User & Identity (`{01ACD177}`, `{CEF4FAC0}`)**: Full 37-slot `XUser` table and C exports — handle refcounting (`XUserAdd*`, `DuplicateHandle`, `CloseHandle`, `Compare`), `FindUserById`/`LocalId`, gamertag components, synthetic 1×1 PNG gamer picture (`XUserGetGamerPicture*`), deterministic offline `XBL3.0` tokens/signatures (`XUserGetTokenAndSignature*` UTF-8 & UTF-16), privilege/issue UI resolution, change-event tokens, and sign-out deferrals.
* **Persistent Save Storage (`{704C3F58}`)**: 33-slot `XGameSave` + `XGameSaveFiles` table backed by host directories (`%TEMP%\blackwall_saves` or `BLACKWALL_SAVE_ROOT`), supporting sync/async provider init, container create/delete/enumerate, blob read/write/delete, and quota tracking.
* **Memory & Threading**: `XMemAlloc`/`XMemFree` hooks, `XMemVirtualAlloc`/`Free` (supporting 4 KB, 64 KB `0x20400000`, 2 MB `0x20000000`, and `MEM_GRAPHICS` `0x10000000`), `UnifiedMemoryManager` physical-virtual aliasing (`AllocatePhysical`, `FreePhysical`, `MapVirtual`, `UnmapVirtual` via Win32 `CreateFileMappingW`/`MapViewOfFile` for 64 KB / 4 MB pages), and `XThread` time-sensitive state.

## 4. Graphics, Shaders & Audio

* **D3D12.X (`d3d12_xs_shim.cpp`, `d3d12_backend.cpp`)**: Wraps `ID3D12Device`, command queues (`0x2`/`0x10`), fences, descriptor heaps, root signatures, PSOs, resources, command lists (including `FlushPipelineX` UAV barrier at slot `67`/`69`), and `PresentX` frame pacing over PC D3D12 (hardware adapter `--gpu` or `--warp`), plus native `ID3D12Device5` Hardware DXR BLAS/TLAS acceleration-structure building with software BVH fallback (`rt_bvh.cpp`).
* **Texture Layout (`xg_xs_shim.cpp`, `xg_layout.cpp`)**: Translates console swizzled layouts (including `4KB_S`) into host-compatible textures.
* **Shaders (`shader_ir.cpp`, `rdna2_*.cpp`, `dxil_bitcode.cpp`)**: Parses DXIL/DXBC/`XDAT`/`FSPX`/`XS2` containers, strips Xbox-private chunks (`XBOX`/`XS2M`), extracts `XBCH`/`FSSM` native programs, decodes GFX10/RDNA2 ISA & operands into SSA IR, and lifts `XS2`/`FSPX` shaders to LLVM 3.7 DXIL bitcode wrapped in `SFI0`/`ISG1`/`OSG1`/`PSV0`/`DXIL` DXBC containers.
* **DirectStorage (`dstorage_shim.cpp`, `dstorage_guest.cpp`)**: Async worker queues, unencrypted `.xvd` reads, and `GDeflate` (`0x04 0xFB` `TileStream` 32-lane interleaved RFC 1951 DEFLATE) + `'SXCR'` decompression.
* **Audio (`xaudio2_shim.cpp`, `xma2_decoder.cpp`, `xaudio2_guest.cpp`, `acphal_shim.cpp`)**: Provides guest-facing `IXAudio2` and voice objects over host XAudio2 2.9 (or `xaudio2_null_output` headless PCM mixer), production 2048-byte `XMA2` / WMA Pro 512-sample MDCT decoding, and `AcpHal` APU/SHAPE shims.

## 5. Verification & Status Dashboard

* **Build & Tests**: `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build && ctest --test-dir build --output-on-failure` (26/26 CTest targets).
* **Status Generation**: `python tools/generate_status.py --build-dir build` inspects the ABI headers, `CMakeLists.txt`, and `LastTest.log` to regenerate `docs/status.svg`, `docs/status.html`, and the `README.md` status table.
* **Planning & Governance**: Task specs, ADRs, RE studies, and CI gates live in `Blackwall-6/Blackwall-private`.
