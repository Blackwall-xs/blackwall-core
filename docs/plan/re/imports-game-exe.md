# E1 — Imports of the Title Executable

**Task:** `E1` (`docs/plan/tasks/studies/E01-imports-game-exe.md`, Issue `#10`)  
**Scope:** Extraction method, Windows-vs-console classification rule, required runner API families, and evidence levels.  
**Hygiene note:** Per `AGENTS.md` section 4, this report reproduces no raw import table, no symbol count or file size, no binary-extracted DLL list, no address, and no string taken from any retail title binary.

---

## 1. Evidence Level Scale

Each conclusion below carries an explicit evidence level:

| Level | Meaning |
| :--- | :--- |
| **A** | Directly verified by repeatable tooling or host OS execution on an x64 Windows environment (e.g., PE COFF specification + `dumpbin` output structure, host loader probe). |
| **B** | Derived from public Microsoft GDK / Windows SDK / PE-COFF documentation and corroborated against clean-room runner architecture (`Blackwall-xs/blackwall-core`). |
| **C** | Working hypothesis requiring runtime confirmation during Stage 2 proofs of concept or Stage 3 title bring-up. |

---

## 2. Import Extraction Method

An Xbox Series X|S GDK title executable is a standard 64-bit Windows PE/COFF (`PE32+`, `IMAGE_FILE_MACHINE_AMD64`) binary. Its static and delay-load import directories are inspected without executing the binary using the MSVC COFF/PE Dumper from a Visual Studio x64 Developer Command Prompt:

* **Tool:** `dumpbin.exe` — `Microsoft (R) COFF/PE Dumper Version 14.51.36248.0` (Visual Studio x64 toolchain)
* **Primary static imports command:**
  ```bat
  dumpbin /imports <title-executable>
  ```
* **Delay-load imports command** (captures libraries loaded lazily on first call, which static `/imports` omits):
  ```bat
  dumpbin /dependents /imports <title-executable>
  ```
* **Procedure:**
  1. Run `dumpbin /imports` and `dumpbin /dependents` locally against the unpacked executable and any side-by-side title-shipped DLLs in the package root.
  2. Record both the **static import table** (PE Data Directory index 1, `IMAGE_DIRECTORY_ENTRY_IMPORT`) and the **delay-load import table** (PE Data Directory index 13, `IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT`), noting whether each symbol is imported **by name** or **by ordinal**.
  3. Keep all raw dumps strictly local and outside version control (`AGENTS.md` section 4). Only the classification rule and resulting API-family conclusions enter this repository.

**Evidence level:** **A** — `dumpbin /imports` and PE32+ import directory parsing are verified directly with `Microsoft (R) COFF/PE Dumper Version 14.51.36248.0` on Windows x64.

---

## 3. Classification Rule: Native Windows vs. Console Library

Every imported module is routed into exactly one of four buckets using a deterministic, ordered decision rule (matching `GLOSSARY.md` *Import routing*):

1. **Title-shipped side-by-side module (Load from package):**
   * *Rule:* A DLL with the same file name exists in the title's unpacked package directory **and** is not a console-only system/middleware library requiring host translation.
   * *Action:* Map and relocate the module inside the runner's PE loader and recursively apply this classification rule to its own imports.
2. **Native Windows host library (Forward to host OS, with targeted HLE overrides):**
   * *Rule:* The module resolves on a clean Windows x64 host via standard system directories (`System32`) or the Windows API-set contract loader (Win32 kernel/base/threading/synchronization, C runtime / UCRT, COM/OLE base, standard cryptography/bcrypt, Winsock/WinHTTP).
   * *Action:* Forward directly to host Windows by default, **except** for the narrow set of host calls whose console semantics diverge from PC Windows — specifically virtual-drive path translation (filesystem/CRT hooks), offline network isolation (Winsock/WinHTTP loopback policy), console hardware identity (registry OEM key), and MAC-free UUID generation.
3. **Console-only library or console-variant middleware (Shim / HLE replacement):**
   * *Rule:* Any module that does **not** exist on stock Windows x64, or whose console ABI/vtable/calling semantics differ from its PC counterpart (e.g., console Direct3D 12 extension layer, console physical/aliased memory allocator, console GDK runtime service broker, console DirectStorage/decompression, console audio/DSP/XMA2, console input, or console-specific upscaler/video/BVH middleware).
   * *Action:* Resolve through Blackwall's clean-room HLE shim DLLs (handling both named and ordinal imports, including C++ MSVC-mangled exports where applicable).
4. **Unclassified / Missing symbol (Logged stub):**
   * *Rule:* Any symbol not matched by rules 1–3, or an optional telemetry/overlay library absent on the host.
   * *Action:* Bind to a generated diagnostic stub thunk that logs the first call (`module!symbol` or ordinal) so missing coverage is surfaced deterministically rather than crashing at load time.

**Evidence level:** **A** for rules 1, 2, and 4 (verified in `Blackwall`'s PE loader and import router); **B** for the exact boundary of targeted HLE overrides inside rule 2 (corroborated against public GDK docs and clean-room HLE tests, with full title coverage to be refined in Stage 2/3).

---

## 4. API Families Required by the Runner

Applying the classification rule in section 3 yields nine distinct API families that the runner must provide beyond stock Windows x64:

| # | API Family | Role for the Runner | Evidence |
| :--- | :--- | :--- | :---: |
| 1 | **GDK Runtime & Service Broker** | Runtime initialization, app lifecycle notifications (suspend/resume/constrained), async task queues, COM-style runtime interface discovery, offline user/identity, persistent local save storage, package/store queries, and display/speech stubs. | **B** |
| 2 | **Console Graphics (`D3D12.X`) & Texture Layout** | Console-layout D3D12 device/queue/command-list vtable translation onto PC D3D12, `PresentX` frame pacing, raw console descriptor/sampler decoding, indirect argument clamping, GPU memory write-watch/shadow coherence, and console surface tiling/swizzle calculations. | **B** |
| 3 | **Console Raytracing Acceleration Structures** | Hardware DXR acceleration-structure prebuild, build, batched build, copy, and rehydration bridged to host `ID3D12Device5`, including geometry sanitization and TLAS virtual-address remapping. | **B** |
| 4 | **Shader Recompilation (`RDNA2` -> `DXIL`)** | Extracting console shader containers, decoding GFX10/RDNA2 ISA, lifting to valid Shader Model 6.x DXIL validated by `dxil.dll`, and feeding host D3D12 PSO creation. | **B** |
| 5 | **Console Physical & Unified Memory** | Console virtual/physical page allocation, 64 KB / 4 MB physical-to-virtual aliasing over Win32 placeholders/file mappings, working-set queries, and CPU/GPU coherent memory tracking. | **B** |
| 6 | **DirectStorage & Console Compression** | Asynchronous file/memory I/O queues, container reading, and hardware-equivalent CPU decompression (GDeflate, BCPack rANS/BC1–BC7). | **B** |
| 7 | **Console Audio & Hardware DSP** | Host-backed spatial/voice audio mixing, hardware-equivalent XMA2/WMA Pro decoding, and audio coprocessor/DSP shim surfaces. | **B** |
| 8 | **Console Input** | Unified gamepad/keyboard/mouse polling and device enumeration mapped onto host PC input APIs. | **B** |
| 9 | **Host Win32/CRT/Net HLE & Console Middleware** | Virtual-drive filesystem redirection, offline loopback networking, console registry/UUID identity, console-specific video/upscaler middleware shims, and Zen 2 console-only CPU instruction handling (VEH / inline patching). | **B** (core HLE) / **C** (per-title middleware breadth) |

---

## 5. Conclusions & Next Steps

* Static + delay-load PE import inspection via `dumpbin /imports` and `dumpbin /dependents` is sufficient to classify a title's entire static dependency surface before execution (**Level A**).
* Dynamic imports (`LoadLibrary*` / `GetProcAddress`) and COM vtable calls inside `D3D12.X` and GDK runtime brokers are **not** visible in the static import table alone and require the follow-up Stage 1 studies (`E2`–`E6`) plus runtime import-router logging (**Level B**).
* Studies `E2` (D3D12.X device vtable), `E3` (queues and `PresentX`), `E4` (descriptors and heaps), `E5` (XMem physical memory), and `E6` (RDNA2 -> DXIL shader translator) are now unblocked to document each console-specific family in depth.
