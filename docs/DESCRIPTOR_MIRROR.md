# Descriptor Heap Mirroring and the Pipeline Pool (F9, F27)

Two hitches of a title's first frames are addressed here: a console
shader-visible descriptor heap that is larger than the host adapter allows, and
a synchronous pipeline compile on the title's own thread. Both are Class B
changes: off unless a run asks for them, and off by default. Stage F27 (issue
`#144`) put the mirror behind the COM descriptor-heap proxy as well, and added
the byte-offset buffer SRV the host needs for a view whose range runs past
4 GiB (section 1.1).

Code: `include/blackwall/gpu/descriptor_mirror.h`,
`include/blackwall/gpu/pipeline_pool.h` and
`include/blackwall/gpu/pipeline_warmup.h`, with `src/gpu/descriptor_mirror.cpp`,
`src/gpu/pipeline_pool.cpp` and `src/gpu/pipeline_warmup.cpp`. The console call
sites are in `src/gpu/d3d12_xs_shim` and `src/gpu/rdna2_lifter.cpp`.

## 1. The descriptor heap mirror

A console heap may name more than 1,000,000 descriptors; a host adapter at
D3D12 resource-binding Tier 3 stops at 1,000,000 shader-visible descriptors of a
type. Handing the console heap's size straight to the host therefore fails on
those adapters. The mirror sits in between:

- every console slot has a virtual identity of its own and a host slot only when
  it is needed, and
- a host slot taken back from one console slot is handed to another.

`BLACKWALL_DESCRIPTOR_MIRROR=1` arms it and `BLACKWALL_DESCRIPTOR_HOST_LIMIT`
publishes the host ceiling (default 1,000,000, floor 64). A shader-visible
CBV/SRV/UAV or sampler heap larger than that ceiling is created at the ceiling
and given a `DescriptorMirror` over the console's own slot count. A heap at or
below the ceiling keeps its exact size and gets no mirror, so nothing about an
ordinary run changes.

The write path takes no lock for a slot that is already resident: the console to
host mapping is one atomic compare-and-swap, and a write of a resident slot is a
single atomic load. A slot without a host slot takes its shard's mutex once, and
that mutex is one of 64: two threads writing different shards never wait for
each other. A shard with no free slot recycles its least recently used unpinned
slot. Every recycled slot is reported through `TakeSlotClears` with the kind it
held, and the shim writes the typed null view of that kind over it before it is
used again (section 1.3), so a recycled descriptor never keeps a view of a
resource that may already be gone and never keeps a view of the wrong type.

The dirty-slot bitset is one atomic word per 64 slots: a mark is one `fetch_or`
and a drain is one `exchange` per word, so a consumer never blocks a writer. A
slot another thread evicts between its begin and its commit is no longer
resident, and the commit does not mark it; the mark is the record of a write
into a resident slot.

A root descriptor table names a run of descriptors, and the host has no notion
of a discontiguous run. `EnsureWindow` places the console window as one host run
and pins it; a pinned run is never evicted or moved, and a window that cannot be
placed (no free run, or a slot pinned by another table) is refused as a table
rather than drawn wrong. The binding releases its run when the parameter is
bound again. A window larger than a shard's own capacity cannot be placed, which
is reported; the pool's shard count is what decides that capacity.

### 1.1 The COM heap proxy (stage F27)

A title that makes its heaps through its own `ID3D12Device` proxy reaches
`ProxyCreateDescriptorHeap`, and F9's mirror only served the handle-based
`D3D12XboxCreateDescriptorHeap` path. The COM path now applies the same rule
(`MirrorComDescriptorHeap`), makes the host heap at the pool's size and gives
the proxy a `DescriptorMirror` over the console's own slot count. What a title
holds is a heap whose:

- `GetDesc` answers the console's own description (the slot count it asked for),
  never the pool's smaller one;
- `GetDevice` answers the console device proxy the heap was made through, so a
  device slot called on the answer is one that understands console handles;
- `GetCPUDescriptorHandleForHeapStart` answers a base of the heap's own (an
  address range no adapter's descriptors occupy, one run of slots per heap), so
  the title's slot arithmetic names console slots; and
- descriptor writes through `CreateConstantBufferView`,
  `CreateShaderResourceView`, `CreateUnorderedAccessView` and `CreateSampler`
  are translated: the console slot the handle names is placed in the pool and the
  write lands at the host slot the mirror gave it, with the heap's recycled slots
  cleared to null views first. A write the pool cannot place is refused rather
  than written over a window a binding still names.

`D3D12XboxGetGuestDescriptorHeapMirrorStats` reports what a mirrored COM heap
did (writes, evictions, pool exhaustions, clears, pinned and refused windows,
peak host slots), so a run can tell a pooled heap from one the host made whole.

### 1.2 Byte-offset buffer SRVs (stage F27)

A host buffer SRV states its range in elements, and `FirstElement`/`NumElements`
are 32-bit, so a console view that starts past 4 GiB into a buffer has no element
form at all. Handing the host the nearest element view is not a failed call: the
driver removes the device. The Agility SDK's
`D3D12_OPTIONS22::CreateByteOffsetViewsSupported` says whether the driver takes
`D3D12_SRV_DIMENSION_BUFFER_BYTE_OFFSET`, and `ID3D12Device15::
TryCreateShaderResourceView` writes such a view and answers an `HRESULT` instead
of removing the device. `PlanConsoleBufferSrv` (`coherence.cpp`) is the decision:

- an adapter that answers `D3D12_OPTIONS22` gets the byte-offset dimension, which
  states the range exactly whatever the stride is;
- an adapter that does not gets the element form it always got, if the range fits
  in one (a view of at most 4 GiB starting under the 4 GiB mark);
- a range with no element form is written as a **null buffer SRV**, which a shader
  reads as zeros, instead of a view that removes the device.

The capability is asked once per device and remembered. The COM
`CreateShaderResourceView` slot applies the same >4 GiB guard to a buffer view
the title described itself. `blackwall::D3D12CoreCapabilities` gained
`create_byte_offset_views_supported` and `byte_offset_views_probed`, and
`ProbeD3D12Device` fills them (the probe offers the sizes a runtime's
`D3D12_FEATURE_DATA_D3D12_OPTIONS22` can declare and keeps the first answer, so a
runtime whose `D3D12_FEATURE` stops before the value is reported as unsupported
rather than guessed).

### 1.3 The slot-kind side table and the typed null bank (issue #583)

The mirror serves pooled host slots and the emitter clamps computed view
indices, but without per-slot kind metadata a null or out-of-range read could
use the wrong view type: a driver that validates a null view against the shader's
declared type may reject or misread it. Two pieces close that:

- **The side table.** `DescriptorMirror` keeps one `DescriptorSlotKind` per host
  slot, beside the mapping and the F56 resource token. `NoteSlotKind` records
the kind on every write, `NoteSlotKindCopied` carries the source slot's kind to
the destination on a copy (and records `Unknown` when the source has no
  resident slot, so a copy clears a stale kind), and the recycle path clears the
  entry to `Unknown` and reports the kind it held in `DescriptorSlotClear`. The
  kinds are `ConstantBuffer`, `ShaderResource`, `UnorderedAccessFloat`,
  `UnorderedAccessUint`, `UnorderedAccessRaw`, `Sampler` and the `Unknown`
  fallback; `DescriptorUavKindOfSlotKind` maps them to the F56 typed UAV clear
  form (every non-UAV kind clears as `None`). The `DescriptorMirrorStats` counters
  `kind_updates` and `kind_clears` measure the side table, and
  `D3D12XBOX_DESCRIPTOR_MIRROR_STATS` exports them as `KindUpdates` and
  `KindClears`. The cost is one relaxed byte store per write, one more relaxed
  load and store on recycle, and one byte per host slot; the side table takes
  no lock and adds no shared cache line to a resident write.
- **The typed null bank.** The top `kDescriptorNullBankSlots` (five) slots of a
  mirrored host heap are reserved and written once when the heap is made, and the
  mirror pools only the slots before the bank (`limit - 5`). The generic null
  slot, `limit - 1`, holds the null CBV (a point sampler on a sampler heap) and
  is the `Unknown` fallback; `limit - 2` holds a null buffer SRV, `limit - 3` a
  typed float UAV null, `limit - 4` a uint UAV null and `limit - 5` a raw UAV
  null. `DescriptorNullSlotForKind` maps a kind to its slot and
  `DescriptorFirstNullSlot` names the pool boundary. The lifter's computed heap
  index clamp (`dx.op.createHandleFromHeap`) selects the slot of the kind the
  access declares through `DescriptorSlotKindForAccess`: the class settles SRV,
  CBV and sampler, and a UAV's float, uint or raw form comes from the program's
  resource metadata. A UAV whose metadata is absent answers `Unknown`, which is
  issue #531's generic null slot. The computed table-index clamp
  (`dx.op.createHandleFromBinding`) is unchanged.

The shim writes the bank through `WriteNullDescriptorBank` on both heap paths
and records the kind on the console descriptor writes, the COM view and sampler
slots, and the staged bulk copies.

## 2. The pipeline worker pool

The pool is **armed by default** (i378): a graphics pipeline compile is submitted
to the pool and waited for **once**, for at most the configured time. The width
is sized from the machine: three quarters of the logical processors, clamped to
2..24, then capped by physical RAM (each worker holds roughly 400-600 MB of
`CreateGraphicsPipelineState` driver working set, so the cap keeps a background
compile burst from thrashing the pagefile): below 16 GiB four workers, below 24
six, below 32 eight, below 64 sixteen, otherwise twenty-four. The decision is
logged once at the pool's first use (`pipeline pool: workers=... logical=...
steady=... ram_gib=... band=... cap=... wait_ms=... armed=...`), and the pool is
drained at device teardown, before the host device goes away, with one line of
its own counters.

- `BLACKWALL_PIPELINE_WAIT_MS` - the wait in milliseconds (default 5000).
  Setting it to `0` disarms the pool whole: every compile is the caller's own,
  exactly as before the pool was armed by default.
- `BLACKWALL_PIPELINE_WORKERS` - an explicit width, which wins over the
  machine's sizing (clamped to 1..24; unreadable text falls to 2).

With it armed:

- the compile finished inside the wait: the state it built is handed over;
- the compile did not finish: the calling thread builds the state itself rather
  than waiting a second time, and the background result, if it lands, is dropped;
- the state is remembered as bad: no wait at all, and the caller is told.

A state that fails is remembered as bad in `pipeline-journal.txt` beside the
pipeline cache directory, and a compile that took longer than the slow threshold
is remembered as slow. The journal is loaded when the pool first sees a cache
directory and written back when the device goes away, so a bad state stays bad
across runs instead of stalling each one.

The pool is not combined with the N7 shader-heap ceiling: a compile that may be
refused has to be the caller's own, so a run that arms the ceiling keeps the
synchronous path.

## 3. The pipeline book and the offline warm-up

With `BLACKWALL_PIPELINE_BOOK=<dir>` a run appends one line per pipeline state it
built to `pipeline-book.jsonl` in that directory, and writes the console shader
blobs it built the state from beside it as `shader-<digest>.bin`. The lifted
shader cache records its own lifts in the same book (`kind: "shader"`), so a
warm-up knows both the pipelines and the lifts a later boot would pay for.

`blackwall warm-pipeline-cache <book_dir>` reads the book, keeps the shard this
process covers (`--shard I/N`), and translates the shaders its entries name
through the same worker pool (`--workers`, `--wait-ms`). `--processes N` starts N
child processes, one per shard, so the book is covered once and no state is
translated twice; `--dry-run` plans the shard without translating anything. A
state the journal marks bad is skipped before any translation is attempted, and
what the warm-up learns is written back to the journal.

The book is a runtime artifact: it holds a title's own shader bytes and belongs
in the title's cache directory, never in this repository.

**Honest gap:** an `ID3D12PipelineLibrary` is the live device's object. This
program has no device and no package, so the warm-up translates shaders and does
not serialize a library; the library half of the cache is still filled by the run
that owns the device (stage C3).

## 4. Evidence

- `tests/test_d3d12_descriptor_mirror.cpp` — the switch and limit parsing, the
  dirty bitset (including concurrent marks), resident writes taking no pool
  work, a filled shard recycling its least recently used slot and reporting it
  for clearing, a window placed as one run and surviving a full pool, an
  oversized window refused, and the acceptance stress: **1,048,577 virtual
  console slots** over a **4,096-slot** host pool written by **8 threads**,
  with every handed-out slot inside the pool, no exhaustion, and every window
  still resolvable.
- `tests/test_d3d12_console_descriptor.cpp` (issue #583): the typed null bank
  and the COM heap side table live on WARP: a 200-slot mirrored heap at the
  64-slot limit reports 59 pool slots, 80 writes record 80 kinds and recycle
  slots with their stale kinds cleared, and a null SRV of the declared type is
  read by a compute shader through a one-entry root table with the debug layer
  on and no error or corruption stored.
- `tests/test_i531_view_heap_clamp.cpp` (issue #583): the pure bank and clamp
  arithmetic, the access-shape mapping to every kind with its UAV fallback, and
  the lifted waterfall module under the bank, validated by `dxil.dll`.
- `tests/test_d3d12_descriptor_mirror.cpp` (issue #583): the mirror side table:
  every kind recorded, a kind change overwriting the record, a copy carrying the
  source kind and clearing a stale one, a recycle clearing the entry and
  reporting the kind the clear owes.
- `tests/test_d3d12_pipeline_worker_pool.cpp` — a worker compile answered
  without the caller compiling, the bounded wait-once (a 60 ms compile timed out
  after 5 ms, and the second wait did not wait), a bad state never submitted or
  compiled again, a slow state remembered, the journal surviving a new pool, the
  book round-trip and three-process shard coverage, the warm-up skipping a bad
  state on its second run, and the warm-up reading a book from disk.
- `test_warm_pipeline_cache` — the `blackwall warm-pipeline-cache` subcommand on
  a recorded book, two shards in two child processes, as a dry run.
- The full CTest suite passes with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`, and
  `python tools/check_gates.py` passes `G1`–`G3`.

## 5. Limits

- The host ceiling is a number the run publishes, not one measured from the
  adapter: D3D12 does not expose a per-heap descriptor limit to a caller.
- The mirror serves the console heap entry points
  (`D3D12XboxCreateDescriptorHeap`, `D3D12XboxWriteConsoleDescriptor` and the
  console sampler write) and, since stage F27, the COM heap proxy's own creation
  slots. The COM path translates CPU descriptor handles; it does not translate
  the descriptors `CopyDescriptors`/`CopyDescriptorsSimple` move in bulk, and a
  mirrored heap's GPU handle still spans only the pool, so a root table a title
  binds itself at a console slot above the pool has no host GPU handle yet. Those
  two shapes are stated here rather than passed to the host wrong.
- A byte-offset buffer SRV is written through `ID3D12Device15` when the runtime
  has it. On a runtime that answers `D3D12_OPTIONS22` but refuses the method (or
  does not expose the interface), the element form is used, and a range with no
  element form becomes a null SRV: the shader reads zeros where the range is.
- A window larger than one shard's capacity cannot be placed.
- A descriptor written on one thread while another thread's allocation evicts
  it loses its mapping; the shim serializes descriptor writes under its own
  device lock, so this is a caller constraint the header states.
- The pipeline pool's benefit depends on a title creating states in batches;
  a single compile gains nothing from a wait it does not cover.
