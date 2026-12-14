# Language choice: Rust or C++ for Blackwall

Status: **superseded by ADR 0001** (2026-12-03). This document records the
original 2026-12-02 decision (Rust by default). ADR 0001 reverses it:
**C++ is now the default core language**, adapted from the existing C++
codebase ScarlettX.
Audience: the Blackwall team (owner + Shard) and future contributors.
This document settles the "Rust causes stutter" claim with evidence before
the first line of core code is written.

## The claim under review

From the team discussion, the argument against Rust was:

> Rust does not communicate directly, it compacts and sends the package.
> Using Rust for in-memory hooks will cause future stutter in the game.

This claim is factually wrong about how Rust works, and it is contradicted
by both reference projects this team already uses. This document explains
why, and then lists the real trade-offs, which are about ecosystem and
contributors, not runtime performance.

## What Rust actually does at the hook layer

Rust compiles to native machine code. There is no runtime, no garbage
collector, no interpreter, and no packaging step. A function written in
Rust is machine code, the same shape as one written in C++.

For this kind of project specifically:

- **In-memory hooks**: an inline hook (trampoline) or a vtable hook patches
  bytes at a target address and redirects execution. The patching code can
  be written in any native language. In Rust this is what crates like
  `retour` do; in C++ it is MinHook or Microsoft Detours. The hook itself
  is the same bytes at the same addresses either way.
- **FFI**: Rust calls C ABI functions with zero cost. `extern "system"`
  functions map directly onto Windows and D3D12 entry points. A Rust
  `impl` behind a COM-like vtable is indistinguishable from a C++ one at
  the call site.
- **No "compacting and sending"**: nothing is serialised, marshalled or
  sent anywhere. That description matches an IPC boundary or a managed
  runtime. Rust has neither here.

If Rust caused stutter at hooks, every hook-based project in Rust would
stutter, and the two projects below would not run games at all.

## Local evidence: VictoryNative

Measured on this workstation, 2026-12-02, excluding build output:

- The team's earlier translation-layer codebase (VictoryNative, private):
  **257,507 lines of Rust**, zero C++ sources.

VictoryNative is exactly the kind of system the claim says Rust cannot do:
it injects into a running Xbox Series title, hooks the engine's own
functions, and translates D3D12.X draws to PC D3D12 without emulating
console hardware. It works. Its measured problems are translation-coverage
problems, not language problems.

## Upstream evidence: XSEmu Core is Rust

The project linked in the team discussion as the model for Blackwall:

- Repository: https://github.com/zortos293/XSEmu (GPL-3.0-or-later,
  created 2026-11-23, v0.2.5, 1.5k+ stars in its first week)
- Site and internals: https://xsemu.org/how-it-works/

From its README and docs:

> Launcher: Qt 6. Core: Rust.

The XSEmu Core, the component that maps the title's EXE and DLLs, resolves
every import, and reimplements the console libraries, is written in Rust.
The HLE replacements for `kernelx`, XGameRuntime, GameInput, XAudio2 and
Bink live under `crates/xcl/src/hle` in Rust. Its D3D12.X to D3D12 layer
and its RDNA2 to HLSL to DXIL shader recompiler are part of the same Rust
codebase.

So the reference project for Blackwall does, in Rust and at scale, the
exact thing the claim says Rust cannot do. The XCL ecosystem this team
already works with (VictoryNative, the VIctory community runners listed in
the XSEmu launcher) is Rust across the board.

## Where C++ genuinely wins

These are real advantages. They are about people and plumbing, not speed:

1. **Ecosystem depth for RE and game hacking.** MinHook, Detours, the GDK
   headers, DirectXMath, and decades of public RE tooling are C++-first.
   In Rust the same capability arrives through `windows-rs`, `retour` and
   bindgen, which works but adds a binding step.
2. **Consuming C++ headers directly.** A C++ project includes the vendor
   header and compiles. A Rust project generates bindings and maintains
   them.
3. **Contributor pool.** Far more game-industry programmers know C++ than
   know advanced Rust. For a project that wants outside contributors, this
   matters more than any technical point.
4. **Existing team skills.** If the people writing the core think in C++,
   their C++ will beat their Rust.

## Where Rust genuinely wins

1. **Memory safety in a hostile position.** This code injects into a live
   game process. A use-after-free or buffer overrun in C++ there corrupts
   the game's state in ways that are brutal to debug. Rust's safe subset
   removes that class of bug from most of the codebase, and the unavoidable
   `unsafe` blocks are small, greppable and auditable.
2. **Modern toolchain.** Cargo, one command builds, real dependency
   versioning, clippy, rustfmt. C++ build systems for a project of this
   shape (CMake plus vcpkg plus per-driver quirks) cost real time.
3. **The ecosystem this team plugs into is Rust.** XCL, VictoryNative and
   the community runners share patterns, crates and review vocabulary with
   Rust. A Rust Blackwall can diff against and learn from all of them.

## Performance: what actually differs

For native hooks and FFI: nothing measurable. Both languages produce the
same kind of machine code, with no runtime boundary in either.

Where performance actually lives in this kind of project, in any language:

- the shader recompiler's quality of output (RDNA2 to DXIL),
- descriptor heap and command list translation overhead per draw,
- cache hit rates in the DXIL and pipeline caches,
- how much work is hoisted out of the per-frame path into warm-up.

None of these change with the language. They change with design and
measurement. The team's plan already encodes this: every idea is measured
before the core code starts.

## Decision

- **Do not rewrite existing Rust code to C++.** VictoryNative is 257k lines
  of working Rust. A rewrite buys no performance and costs months.
- **For Blackwall's new core, Rust is the default**, because the reference
  implementations (XSEmu Core, XCL) are Rust, the local reference
  (VictoryNative) is Rust, and the safety argument applies to injected
  code. C++ is not forbidden: if a component is mostly glue around C++
  headers (for example a future GDK-header-heavy module), writing that one
  component in C++ and talking to the Rust core over a C ABI is a valid,
  measured decision.
- **Any component-level language choice must carry a measurement**, the
  same gate this plan applies to everything else.

## Projects to study (input for the initial documentation)

| Project | Language | Why study it |
|---|---|---|
| [zortos293/XSEmu](https://github.com/zortos293/XSEmu) | Rust core, Qt 6 launcher | The direct model: PE loader, import routing, HLE in `crates/xcl/src/hle`, D3D12.X layer, RDNA2 to DXIL recompiler. GPL-3.0. |
| [xsemu.org docs](https://xsemu.org/docs/) | - | Runner CLI (`inspect`, `disasm`, `shaders`, `warm-up`), `xcl.toml`, stub reporting via `logs/report.json`. |
| VictoryNative (the team's earlier translation layer, private repository) | Rust | Per-draw translation layer measured by this team: 257,507 lines of working Rust doing exactly this kind of work. |
| [DexNom/VIctory](https://github.com/DexNom/VIctory) and [avatarmanz/VIctory-7900XTX](https://github.com/avatarmanz/VIctory-7900XTX) | Rust | Community runner forks shipped in the XSEmu launcher; examples of GPU-specific code paths on top of XCL. |
| [xemu-project/xemu](https://github.com/xemu-project/xemu) | C++ | Xbox 360 full emulation. The contrast case: why full emulation is heavier than a translation layer. |
| [xenia-project/xenia](https://github.com/xenia-project/xenia) | C++ | Xbox 360, strong shader emulation design notes. |
| [RPCS3/rpcs3](https://github.com/RPCS3/rpcs3) | C++ | The largest shader and CPU recompiler project in emulation; its recompiler architecture notes transfer. |
| [retour-rs/retour](https://github.com/Hpmason/retour-rs) | Rust | Inline hooking for Rust (Detours-style trampolines). |
| [MinHook](https://github.com/TsudaKageyu/minhook) | C | The C hooking library most Rust and C++ projects wrap or copy. |
| [microsoft/windows-rs](https://github.com/microsoft/windows-rs) | Rust | Generated Win32 and D3D12 bindings for Rust. |
| [microsoft/DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler) | C++ | DXC, the HLSL to DXIL compiler; XSEmu's pipeline ends in it. |

## Licence note

XSEmu and XCL are GPL-3.0-or-later, and the VIctory forks are GPL-3.0. If
Blackwall copies or derives from any of that code, Blackwall inherits
GPL-3.0 and must release its source. Clean-room work (reading behaviour,
writing our own code) stays under whatever licence Blackwall chooses.
Decide this before the first commit that touches upstream code.
