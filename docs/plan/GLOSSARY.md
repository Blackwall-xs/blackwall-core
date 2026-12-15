# Glossary

A new or sharpened term goes here, in the same PR that starts using it.

| Term | Meaning |
|---|---|
| **Title** | A game built with the Xbox Series X|S GDK; what the runner runs. |
| **Title runner** | A program that loads and runs a title on Windows without emulating console hardware. |
| **XCL** | The translation layer the XSEmu ecosystem builds on: console library replacements, D3D12.X translation, shader recompilation. |
| **D3D12.X** | The console's Direct3D 12 variant; its device slots, descriptor heaps, command lists and `PresentX` map onto PC D3D12. |
| **RDNA2** | The AMD GPU instruction set the console's shaders are compiled to; the runner recompiles it to HLSL and then DXIL. |
| **DXIL** | DirectX Intermediate Language, what PC D3D12 drivers consume. |
| **HLE** | High-level emulation: reimplementing a console library's API on top of host services instead of emulating hardware. The name is historical: an HLE shim is a replacement library, not hardware emulation, and using the term does not make Blackwall an emulator (ADR 0003). |
| **Emulator** | A program that emulates console CPU or console hardware. Blackwall is not one: it is a **title runner** (ADR 0003). |
| **Published build** | A release, installer or download offered to someone outside the working checkout. There is none today, and publishing one needs a new ADR (ADR 0003). |
| **Invitation** | The only route into the private repositories: ask on the Blackwall Discord, and a maintainer sends it (ADR 0003). |
| **PE loader** | The piece that maps a title's EXE and DLLs into the runner's process: relocations, imports, delay-loads, TLS callbacks, exception tables. |
| **Import routing** | Where each import of a title goes: our replacement, the title's own DLL, the Windows DLL of the same name, or a logged stub. |
| **Stub** | A not-implemented function that logs the call; `report.json` lists them after a run. |
| **Warm-up** | Pre-building shader pipelines before play so the first run does not stall. |
| **Task file** | The closed-scope file under `docs/plan/tasks/` that defines one task: what to build, what is out of scope, acceptance criteria. |
| **Claim** | Reserving a task through `tools/task.ps1`, recorded on the task's issue. |
| **PR class** | A (document, study, spec), B (code behind an off switch), C (behaviour on by default). Decides the evidence needed to merge. |
| **Role map** | An ordered list of an object's vtable members described by what each one does and its signature, with no slot number, offset or size from a binary. |
| **Anchor method** | A vtable mapping step: pin a few members whose arguments cannot be confused, then confirm the order of the rest against the public header declaration order. |
| **Raw descriptor** | A descriptor on the console, held as a plain virtual address in unified memory rather than as a handle into a provider-owned heap. |
| **XMem** | The GDK memory manager: virtual allocation, physical page frames, mappings and the title heap. |
| **Page frame number (PFN)** | The address of a 64 KB physical page, returned by the console allocator as an index; not usable until mapped into a virtual range. |
| **UMA** | Unified memory architecture: the CPU and the GPU share one physical memory pool. The console is UMA; an integrated PC GPU is UMA; a discrete GPU is not. |
| **Game address** | The address the title holds and uses as both a CPU and a GPU address on console. The runner keeps it as the host address and translates only where the GPU needs one. |
