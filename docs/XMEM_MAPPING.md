# XMem memory mapping (N4)

The runner-side implementation of the memory design studied in `E5` and
proved in `V2`: the console has one page table for CPU and GPU memory, and a
title's game virtual address must not be translated by the host.

This page documents the mapping engine, the per-adapter D3D12 heap plan and
the runner-side selftest.

The code lives in `include/blackwall/kernel/xmem_mapping.h` and
`src/kernel/xmem_mapping.cpp`. Tests live in `tests/test_xmem_mapping.cpp`.
No title binary, asset, offset or capture is used by either.

## What it does

- **Virtual allocator.** Reserve, commit, decommit and release with 64 KiB and
  2 MiB page sizes. A reservation made at a hint is placed exactly at that
  address or refused. A reservation without a hint comes from a high identity
  arena.
- **Physical page frames.** PFNs are 64 KiB frame indices grouped in 2 MiB
  clusters (32 frames). A full-cluster request is contiguous and aligned.
  Backing is a pagefile section created on first use, so a 13.5 GiB logical
  pool costs only the clusters a title touches.
- **Identity mapping.** The address returned to the title is the host address.
  On Windows the page store is mapped at that exact address with
  `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)`. Where that API set is missing the
  allocator still reserves at the same address but copies page contents
  between the store and private committed pages, and counts the copies.
- **Map, scatter and unmap.** PFNs are mapped one per 64 KiB page. Scatter
  accepts a different PFN per address. Unmap preserves the reservation so the
  range can be mapped again.
- **Metrics.** Per-operation count, total and maximum nanoseconds for reserve,
  commit, decommit, release, map, unmap and scatter. Copied bytes are recorded
  in total and per frame; `BeginFrame`/`EndFrame` roll the per-frame counter.
- **Per-adapter-class D3D12 heap plan.** The adapter is classified integrated,
  discrete, software or unknown, and the plan selects a real heap type:

  | Adapter class | How it is decided | Heap kind | Staging copy | GPU reads identity pages |
  | :--- | :--- | :--- | :--- | :--- |
  | Integrated | D3D12 `UMA` capability is true | `D3D12_HEAP_TYPE_CUSTOM`, `WRITE_BACK`, `L0` | no | yes |
  | Discrete | not UMA, dedicated video memory above zero | `D3D12_HEAP_TYPE_DEFAULT` | yes | no |
  | Software | DXGI software adapter (WARP) | `D3D12_HEAP_TYPE_DEFAULT` | yes | no |
  | Unknown | class never observed | `D3D12_HEAP_TYPE_DEFAULT` | yes | no |

  The `UMA` capability from `D3D12_FEATURE_DATA_ARCHITECTURE` is the only
  authoritative source for UMA, and `D3D12Backend::Initialize` exposes it as
  `D3D12AdapterInfo::is_uma`. The DXGI-only `QueryXMemAdapterMemoryInfo` cannot
  observe it, so it reports `uma` false instead of guessing. Shared system
  memory is not a signal: a discrete card on a host with far more RAM than
  VRAM stays discrete. An adapter whose class cannot be determined is
  `Unknown` and takes the conservative staged path, never an optimistic UMA
  one.

  `D3D12Backend::ValidateXMemHeapPlan` creates the selected heap on the live
  device and releases it, so the selection is checked against D3D12 rather
  than only against a table. `D3D12AdapterInfo` now carries the DXGI memory
  sizes and the D3D12 `UMA` capability that the classification reads.

## Runner integration

The engine is a switch that is off. `Emulator` builds an `XMemRuntime` only
when `EmulatorConfig::enable_xmem_mapping` is set (`blackwall boot ...
--xmem-mapping`); with the switch off the runtime object is never created, no
adapter is queried and no log line is printed, so `blackwall boot` behaves
exactly as before. When it is on, `BootPackage` classifies the host adapter,
selects the heap plan and logs it:

```
[Blackwall][xmem] mode=exact-host-va adapter=... class=discrete heap=discrete-staged staging=yes
```

`Emulator::XMem()` returns `nullptr` while the switch is off.

`blackwall xmem-selftest` runs the acceptance checks in the runner binary and
is the only other entry point: adapter classification, a real D3D12 heap
created with the selected plan, a 2 MiB identity range with read-back, and a
two-page scatter round-trip. It prints the mapping mode, heap plan,
page-operation counts, average page-op cost and copied bytes.

## Limits

- The selftest is not a title run. It proves the mapping engine and the heap
  selection, not AAA title memory behaviour.
- Not a title run. Nothing here proves AAA title memory behaviour.
- 2 MiB pages are allocated and tracked as clusters, but the platform view is
  still mapped in 64 KiB placeholders. There is no single 2 MiB view yet.
- The copy fallback has snapshot semantics per view: two virtual aliases of one
  PFN sync on unmap and remap, not live. The exact Windows path is shared
  memory and has no copy.
- The existing `xgameruntime` / `xmem.dll` shim page table remains in place.
  Routing guest XMem calls through this engine is a later stage and would
  change current title behaviour.
- Per-frame copied bytes are rolled by the caller. There is no frame boundary
  hook in the current guest loop.
