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

Issue #1103: a console heap can be both backed by title memory and served
through the mirror. Its `GetCPUDescriptorHandleForHeapStart` answers the base
the title registered, and the mirror lookup reads the heap's guest descriptor
range (`GuestDescriptorRange`) rather than its virtual base, so a handle
computed from the title's storage names its console slot and is placed in the
pool. `MirroredDescriptorSpans` uses the same guest range, so a bulk copy whose
end is such a heap is planned as a staged run and each descriptor is translated
before its host copy. Before a host descriptor write, the translated handle is
checked against the registered host heaps' CPU slot ranges
(`HostDescriptorHandleInRange`); a handle that names no registered host heap
slot, or that was left untranslated outside them, is refused and counted as
`deschandle_refused=` on the shim `[STATS]` line (also
`D3D12XboxGetDescriptorHandleRefusalCount`) instead of being forwarded to the
driver. A title-memory heap the host made whole keeps the direct translation it
had.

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
  `KindClears`. The side table takes no lock and adds no shared cache line to a
  resident write; its analytic bound is one relaxed byte store and one relaxed
  counter increment per write, one more load and store on recycle, and one byte
  per host slot. The measured cost is in the subsection below.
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
slots, and the staged bulk copies. A console constant buffer view also resolves
its console address to the resource registered through
`D3D12XboxRegisterResourceRange` (the host resource's own GPU address, clamped
to the bytes the resource has left there), and an address no host resource
backs is written as the canonical null CBV: a CBV naming an unmapped GPU
address makes the host debug layer terminate the process, and a console address
is not a host GPU address.

**Measured cost and A/B (issue #583).** The measurement is a device-free,
single-thread C++ microbenchmark of the mirror's own calls, compiled twice from
the same source: once against the control (`origin/main` at `1c47507`, without
the side table) and once against the branch head. Both binaries ran on the same
host (AMD Ryzen 7 5700X, MSVC 14.44, Release `/O2`), interleaved, 5 invocations
of 7 timed runs per variant (35 timed runs each), 2,000,000 iterations per run
(500,000 for the recycle path), over a 4,096-slot host pool with 64 shards and
2,000,000 console slots. Each write is the same call sequence the shim runs
(`BeginWrite`, the kind record, `NoteBinding`, `CommitWrite`); the control
compiles the same sequence without the issue #583 calls, which is what the
control shim did.

| Path | Control (`main` 1c47507) | Branch (#583) | Delta |
| :--- | :--- | :--- | :--- |
| Resident write | median 12.08 ns/op, stdev 1.46, min 10.80, max 18.16 | median 15.30 ns/op, stdev 2.08, min 13.15, max 22.10 | +3.22 ns/op (+26.7%) |
| Recycle write (stream past the pool, clears drained each op) | median 290.76 ns/op, stdev 37.42 | median 288.15 ns/op, stdev 76.09 | -2.61 ns/op, within noise |
| Staged copy (destination placed, source kind carried) | median 8.68 ns/op, stdev 1.70 | median 11.11 ns/op, stdev 1.35 | +2.43 ns/op (+28.0%) |
| Side-table mutation alone (`NoteSlotKind`, kind alternating on a resident slot) | not present | median 2.44 ns/op, stdev 0.48, min 1.63, max 3.22 | the measured mutation cost |
| UAV write pair (`NoteSlotKind` then `NoteBinding` with the same kind) | not present | median 14.60 ns/op, stdev 1.81 | one kind update per write, asserted in the harness |

The recycle path is dominated by the per-call clear list allocation, which the
control pays too, so the side table does not move it outside the run-to-run
noise. The resident write and the copy add about 2.4 to 3.2 ns per operation on
this host; the bare side-table mutation is 2.44 ns per write. The figures are
CPU-side only. Not measured: any GPU-side time (frame, driver, WARP dispatch),
multi-thread contention, or a retail title workload. The run distributions are
right-skewed (mean above median, occasional outliers on a shared desktop), so
the median over the 35 runs is quoted. The harness adds no CTest target and is
not in the tree.

### 1.4 Read/write twin slots and the execute-time re-sync (issue #647)

A console shader-visible heap is title memory, and a title may write a
descriptor into a slot that a submitted command list still reads: a descriptor
table it rebuilds, or a view it rewrites between submissions. The mirror
published every write straight into the slot a list names. With the mirror
switch armed, `DescriptorMirror` now splits its host pool into a read half and
a write half at one fixed offset (`twin_slots` in its constructor, twin offset
`host_slots / 2`), so read slot `i` and write twin `i + offset` are two host
slots of the same pool:

- **Read view and write twin.** `BeginWrite` answers the write twin
  (`WriteTarget::host_slot`) and the pair's read slot
  (`WriteTarget::read_slot`), while `HostSlot` and `EnsureWindow` keep naming
  the read slot, which is what a submitted list and a root table see. A write
  never changes the read slot, so a list that holds it reads the descriptor it
  was submitted with. With twins the host pool's upper half is write twins, so
  a title GPU handle computed in that half names a write twin: issue #938 adds
  the translation that maps it back to the lower-half read slot (section 1.4.1).
- **Generation bump on write.** Each pair keeps a write generation, bumped by
  every `CommitWrite` and reset when the pair is recycled, and a life epoch
  bumped on every recycle. A slot is stale while its generation is ahead of the
  generation last copied into its read view (`SlotStale`, `SlotGeneration`,
  `LastSyncedGeneration`).
- **One sync before an execute, producing the minimal set.** The shim's
  execute call site (`QueueProxyExecuteCommandLists`) calls
  `SyncMirroredHeapsBeforeExecute` once per submission, before any list of it
  is submitted. For each twinned mirrored heap `SyncBeforeExecute` drains the
  dirty bitset once and keeps only the slots whose write generation differs
  from the generation last synced, answering `DescriptorMirrorSync` entries
  (console slot, read slot, twin slot, generation, life epoch). The generation
  compare, the entry and the synced mark are taken under the owning shard's
  mutex, the mutex a recycle runs under, so a pair recycled by a concurrent
  `BeginWrite` cannot receive a synced mark from its previous life. The shim
  copies each entry's twin into its read slot with one `CopyDescriptorsSimple`
  through `CopySyncedSlot`, which holds the shard's mutex across the copy and
  refuses an entry whose pair no longer belongs to its console slot, has a new
  life epoch, or no longer holds the entry's generation, leaving that slot
  stale for the next sync. A slot nobody wrote since the last sync is not
  copied, and a mirror nobody wrote emits no sync at all.
- **One at a time.** `TryBeginSync`/`EndSync` gate the sync. A call that
  arrives while another sync is running is refused whole and counted in
  `refused_double_sync`, and `SyncBeforeExecute` answers `refused` with an
  empty set.
- **Stale on resource destroy.** A view that names a resource records its
  opaque token with `NoteBinding`, and `MarkResourceStale(token)` marks every
  resident slot holding that token stale by bumping its generation and marking
  it dirty, so the next sync copies it again. A write that names no resource (a
  CBV, a sampler, a null SRV or UAV) still records the null token, clearing the
  token the slot held before. The shim calls `MarkResourceStale` from the
  resource proxy's release path only when a twinned mirror exists (one atomic
  count checked before the registry mutex); with no token held anywhere the
  call answers 0 without scanning the pool. A stale mark re-copies the twin's
  bytes; when the title did not rewrite the twin, the read view still names
  the released resource.
- **Counters.** `DescriptorMirrorStats::synced_slots`, `refused_double_sync`
  and `stale_marks` are exported as `SyncedSlots`, `RefusedDoubleSync` and
  `StaleMarks` in `D3D12XBOX_DESCRIPTOR_MIRROR_STATS`; issue #938 adds
  `gpu_handles_translated`, `gpu_handles_untranslated` and `released_drained`,
  exported as `GpuHandlesTranslated`, `GpuHandlesUntranslated` and
  `ReleasedDrained` (section 1.4.1).

The switch is the existing mirror switch, so twins are a class B change. With
`BLACKWALL_DESCRIPTOR_MIRROR` unset the shim builds its mirror untwinned, and
an untwinned mirror is the shared baseline plus four no-ops: the pair arrays
(generation, synced mark, life epoch) are not allocated at all, the generation,
stale and sync accessors answer the untwinned value, `MarkResourceStale`
answers 0 at once, and `SyncBeforeExecute` returns an empty pass without
draining, counting or taking the gate. The shim gates the resource-token
`NoteBinding` call on `twin_slots()`, leaves the resource release path on one
atomic load when no twinned mirror exists, and the execute call site answers
the same atomic load when no twinned mirror exists, so an unarmed run does no
lock, token or release work beyond `origin/main`. A pool of fewer than two host
slots cannot form a pair and stays untwinned too. The typed-UAV probe and
handoff to the translator is a separate follow-up and is not part of this
slice.

### 1.4.1 Upper-half handle translation, moved-window twin state and the bounded released drain (issue #938)

Three follow-ups named in issue #647's limits are closed here:

- **GPU handle translation.** `DescriptorMirror::TranslateGpuHandleSlot` returns
  a `DescriptorGpuHandleTranslation` (the host slot, `translated` and
  `untranslatable`). With twins off it answers the slot unchanged and moves no
  counter, so untwinned tables behave as before. With twins on, a lower-half
  slot is already a read slot and is answered unchanged; an upper-half slot in
  `[twin_offset, 2 * twin_offset)` whose read pair is resident (its read slot
  holds an owner) is mapped to that read slot and counted in
  `gpu_handles_translated`; any other upper-half slot (no resident pair, an odd
  leftover slot, or a slot past the pool) is reported `untranslatable`, left as
  it came and counted in `gpu_handles_untranslated`. The shim's
  `TranslateMirroredGpuDescriptorHandle` resolves a COM GPU descriptor handle
  against the heap's host GPU start and stride, calls the mirror for a slot
  inside the pool, and rewrites the handle to the read slot; handles outside
  the pool (including the reserved null bank), unaligned handles, and every
  handle of an untwinned mirror pass through unchanged. The COM
  `SetComputeRootDescriptorTable` and `SetGraphicsRootDescriptorTable` proxies
  translate before recording and forwarding the handle, so a root table naming
  an upper-half handle names the read slot and not the write twin.
- **Generation and synced mark on window moves.** `EnsureWindow` already
  carried the slot kind when a console slot moved to another host slot. On a
  twinned mirror it now also copies the pair's write generation and its synced
  mark from the previous read slot to the new read slot before the stray old
  slot is released, so a moved pair keeps whether its read view is level with,
  ahead of or behind its write twin and the next execute-time sync reads the
  new read slot at the generation the pair had already reached.
- **Bounded released-resource drain on execute.** `DrainReleasedResources(budget)`
  removes at most `budget` tokens from the released-resource list, oldest
  first, counts them in `released_drained` and answers them; a budget of zero
  drains none and tokens past the budget wait for the next call. The COM mirror
  execute path (`SyncMirroredHeapsBeforeExecute`, called from
  `QueueProxyExecuteCommandLists`) drains one batch of
  `kComMirrorReleasedDrainBudget` (64) tokens per twinned mirrored heap per
  submission before the sync. The untwinned path still returns before the lock,
  so an unarmed run does no drain work.

### 1.5 The console sampler description at the device sampler-create slot (issue #833)

Device vtable slot 61 (`CreateSamplerX`) is the console's sampler creation:
title start-up calls it with a 27-dword console sampler description and the
descriptor slot the sampler belongs to. The slot used to answer every call with
a linear-wrap stand-in. With `BLACKWALL_CONSOLE_SAMPLER_DECODE=1` (exact `1`,
off by default, read at use) the slot decodes the description into the host
sampler instead:

- **Readable-length guard.** The block is 108 bytes (27 dwords). The shim asks
  `IsReadableHostSpan` for all 108 bytes before reading a single word, so a
  short or stale pointer cannot fault the shim.
- **Domain guard and fallback.** `PlanConsoleSamplerSlot`
  (`include/blackwall/gpu/coherence.h`, `src/gpu/coherence.cpp`) decodes only a
  block whose enumerated fields are inside the console's domains:
  `words[1]`, `words[2]` and `words[3]` (magnification, minification and mip
  filter) at most 3, `words[5]` (reduction mode) at most 2, `words[6]` to
  `words[8]` (address U, V, W) at most 5, and `words[16]` (comparison
  function) at most 8. Any block that is short, unreadable or out of domain
  stages the linear-wrap stand-in (`ConsoleLinearWrapSampler`) unchanged and
  moves the named `fallback` counter; a valid block moves `decoded`. The
  process-wide counters are `ConsoleSamplerSlotCounters`
  (`GetConsoleSamplerSlotCounters`), exported as
  `D3D12XboxGetConsoleSamplerSlotStats` (`D3D12XBOX_CONSOLE_SAMPLER_SLOT_STATS`,
  `Decoded` and `Fallback`), and while the switch is armed the shim `[STATS]`
  line carries `sampler_decoded=` and `sampler_fallback=`.
- **The mapping.** `DecodeConsoleSampler` maps the console fields to the host
  sampler description:

  | Console words | Field | Host field | Mapping |
  | :--- | :--- | :--- | :--- |
  | `words[1]`, `words[2]` | magnification, minification filter | `Filter` bits 2 and 4 | 1 or 3 is linear, 0 or 2 is point; 2 or 3 on either axis makes the sampler anisotropic |
  | `words[3]` | mip filter | `Filter` bit 0 (or the anisotropic mip bit) | 2 is linear mip, any other value is point mip |
  | `words[5]` | reduction mode | `Filter` bits 7-8 (mask `0x180`), `ComparisonFunc` | 1 is minimum (`0x100`), 2 is maximum (`0x180`), any other value compares (`0x80`) when `words[16]` is 2 to 7 and is plain otherwise |
  | `words[6]`, `words[7]`, `words[8]` | address U, V, W | `AddressU`, `AddressV`, `AddressW` | 1 to 5 kept as the host mode, 0 or any other value becomes 3 (clamp) |
  | `words[9]` | min LOD | `MinLOD` | float; a NaN becomes 0, an infinity is clamped to the finite float range |
  | `words[10]` | max LOD | `MaxLOD` | float; a NaN becomes the min LOD, clamped up to at least the min LOD, and without a mip filter the max LOD is the min LOD |
  | `words[11]` | mip LOD bias | `MipLODBias` | float; a NaN becomes 0, clamped to plus or minus 15.99609375 |
  | `words[13]` | max anisotropy | `MaxAnisotropy` | anisotropic: clamped to 1 to 16; otherwise 1 |
  | `words[16]` | comparison function | `ComparisonFunc` | when the sampler compares, the console value; otherwise 8 (the host ignores `ComparisonFunc` without the comparison bit) |
  | `words[17]` to `words[20]` | border colour RGBA | `BorderColor[0..3]` | float bits taken as written |

  The reduction type occupies `Filter` bits 7-8 (mask `0x180`: comparison
  `0x80`, minimum `0x100`, maximum `0x180`), so the host filter word is
  `(reduction << 7)` over the four filter bits; this slot takes the anisotropic
  filter with linear mips (0x55), since its fourth argument is not interpreted.
- **Runtime-coverage static samplers.** An extended root signature's appended
  runtime-coverage static samplers keep their linear-wrap stand-in unless the
  switch is armed and a console sampler description has been decoded (by this
  slot or by `D3D12XboxWriteConsoleSampler`); then each coverage sampler is
  built from the most recently decoded description, with the static border
  enum nearest its border colour (`StaticBorderColorOfHostSampler`: opaque
  white when all three colour channels are at least 0.5, transparent black
  when the alpha is below 0.5, opaque black otherwise).
  `tests/test_d3d12_xs_abi.cpp` checks the appended samplers through the
  serialized twin: with the switch armed after a decoded description the
  sampler carries the remembered filter, address modes, anisotropy, comparison
  function, border colour enum, LOD bias and LOD clamps, and with the switch
  off or nothing decoded it is the stand-in.
- **The switch-off path.** With the switch unset or any value other than `1`,
  the slot stages the linear-wrap stand-in, moves no counter, adds no `[STATS]`
  field and the coverage samplers keep their stand-in. A record no registered
  heap owns is refused before the decode in both states, as before.
- **Limits.** The block layout is the reading `DecodeConsoleSampler` already
  carries, not a measurement of a title binary; the slot's fourth argument is
  not interpreted; the coverage samplers share one most recently decoded
  description because the console's sampler block is not carried in a
  serialized root signature; a negative min LOD word is passed through
  unclamped (the decoder only maps NaN to zero and clamps the magnitude to the
  finite float range); and no retail title was run. The mapping and the guard
  are covered device free and through the live COM device proxy in
  `tests/test_d3d12_xs_abi.cpp`.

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

**Shader-family pre-request (issue #642).** `BLACKWALL_PIPELINE_FAMILY_PREFETCH`
(exact `1`, off by default, class B) adds a family index to the pool,
`PipelineFamilyIndex` (`include/blackwall/gpu/pipeline_pool.h`), keyed by a
shader identity: the vertex shader's console digest for a graphics state, the
same value the pipeline book records as `vs_digest`. The index files every
pipeline key seen in the recorded pipeline book (`ReadPipelineBook`) and in the
live pipeline record (the shim's graphics creation paths record their manifest
pipeline key under that identity). A family holds at most 64 keys: a 65th key
is counted as `family_cap_spilled` and dropped from the index and the lookup.
`PipelineWorkerPool::SubmitWithFamily` behaves as `Submit` and, on the first
accepted submission of a shader family, looks up the recorded siblings other
than the submitted key and queues each one still needed on the same worker
pool through the caller's family compile factory. The shim's factory lifts a
sibling's recorded shader blobs from the book directory into that device's
lift cache, so the state's own later creation answers its stage lifts from the
cache instead of lifting them on the title thread; a lift that is refused is
logged and answered Ok, so a prefetch never marks the state bad in the frame
pool. A sibling already queued, finished, remembered bad or excluded by device
loss is not queued and is counted as `family_queue_refused`; `family_hits` and
`family_queued` count first submissions that found siblings and siblings
queued. The family is marked looked at on its first accepted submission, so the
same siblings are never queued twice. Each queued sibling lift job is tracked
under a salted job key of its own, so the sibling's own later pool submission
under its manifest key is accepted and compiled by a worker. No wait is added
or changed: a sibling is an ordinary job on the same workers and the title's
own bounded wait is the one it was. `PipelinePoolStats` exposes `family_hits`, `family_queued`,
`family_queue_refused` and `family_cap_spilled`. With the switch off the pool
never reads the index, queues no sibling and moves no family counter. A run
with no book still records its live states, but the sibling compiler has no
recorded blobs to lift, so nothing is queued from a family that has only live
states. The book snapshot is read once per run, so a sibling recorded live
after that snapshot is selected, refused by the factory for having no recorded
blobs, and counted in `family_queue_refused` instead of queued. The switch is
classified runtime-only: it changes no cached bytes and no cache identity.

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
  read by a compute shader through a one-entry root table with the host debug
  layer on. The test requests the debug layer through the device path
  (`D3D12GetDebugInterface` then `EnableDebugLayer`, and
  `ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG` on the synthetic
  device): the device exposes `ID3D12InfoQueue` and the typed null read leaves
  0 error or corruption messages stored (one warning, a buffer
  `CreateCommittedResource` InitialState notice, is drained). A host whose
  `D3D12GetDebugInterface` fails prints the HRESULT and skips only the error
  assertion. The test runs last because the debug layer stays on for the whole
  process, and the bulk-copy test before it now releases its device: a live
  device when the debug layer is enabled makes the next WARP creation fail with
  `DXGI_ERROR_DEVICE_REMOVED`.
- The issue #583 A/B measurement (section 1.3): a device-free mirror
  microbenchmark over the control `origin/main` at `1c47507` and the branch head
  on the same host, 35 timed runs of 2,000,000 iterations per variant, gives
  resident write 12.08 to 15.30 ns/op, copy 8.68 to 11.11 ns/op, recycle within
  noise, and a bare side-table mutation cost of 2.44 ns/op.
- `tests/test_i531_view_heap_clamp.cpp` (issue #583): the pure bank and clamp
  arithmetic, the access-shape mapping to every kind with its UAV fallback, and
  the lifted waterfall module under the bank, validated by `dxil.dll`.
- `tests/test_d3d12_descriptor_mirror.cpp` (issue #583): the mirror side table:
  every kind recorded, a kind change overwriting the record, a copy carrying the
  source kind and clearing a stale one, a recycle clearing the entry and
  reporting the kind the clear owes.
- `tests/test_d3d12_descriptor_mirror.cpp` (issue #647): the read/write twin and
  the execute-time re-sync: twins off by default, a write while a list holds its
  read view answering the same write twin and leaving the read slot and its
  synced generation untouched, the next sync carrying only the slot written
  since the last one, a resource destroy marking the slot stale and the next
  sync remaking it on the same pair, a sync while another is in progress
  refused and counted without draining the bitset, the pristine path emitting
  no sync, and two threads writing different shards with a concurrent sync
  completing with every resident slot inside its own shard's read and twin
  range. Fix2 adds the switch-off case (no pair arrays allocated, no generation,
  no stale scan, no sync drain and no copy), the recycled-pair case (a hook
  recycles the pair between the drain and the shard-locked re-read and the new
  owner's first commit is returned by the next sync), and the copy protection
  (an entry whose pair was rewritten or recycled is refused without calling the
  copy, and a null callback is refused).
- `tests/test_d3d12_descriptor_mirror.cpp` (issue #938): a GPU handle slot in
  the upper write-twin half resolves to its pair's read slot and is counted in
  `gpu_handles_translated`, an upper-half handle with no resident pair and a
  past-pool handle are reported untranslatable and counted in
  `gpu_handles_untranslated`, and an untwinned mirror answers every handle
  unchanged with no counter moved; a twinned window ensured and moved twice
  keeps its generation and synced mark and the next sync copies from the new
  read slot at the carried generation; and the bounded released drain returns
  the oldest 64 tokens, then the remainder, counts the total in
  `released_drained`, ignores a zero budget and stops at the list end.
- `tests/test_d3d12_console_descriptor.cpp` (issue #938): a live WARP COM heap
  with twins armed and 120 queued COM view writes over the 29-pair pool; each
  pair recycle reports its kept resource token in `ResourcesReleased`, the
  first guest queue execute drains exactly one `kComMirrorReleasedDrainBudget`
  batch into `ReleasedDrained`, and a second execute drains the remainder to
  `ReleasedDrained == ResourcesReleased`.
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
- The measured cost of the slot-kind side table (section 1.3) is a device-free
  single-thread microbenchmark of the mirror calls. No GPU-side frame time,
  driver cost, multi-thread contention or retail title workload was measured
  with the side table.
- A twin pool is half the size of the untwinned one (`host_slots / 2` read/write
  pairs), because the twins live inside the same pool. Only the COM descriptor
  heap proxy mirror is built with twins and drained by the execute call site,
  and only while `BLACKWALL_DESCRIPTOR_MIRROR=1` arms the mirror; the
  handle-based heap mirror stays untwinned. The stale mark on resource destroy
  matches the resource proxy pointer recorded on the shim's COM view writes,
  and the execute-time descriptor copy needs a live device, so the suite
  exercises most mirror calls device-free and drives the released-token drain
  and sync through a live WARP COM queue, while the descriptor copy itself is
  still read rather than asserted by a submitted-list test. Issue #938 translates
  upper-half GPU handles only at the COM command list's root descriptor table
  calls and only for a handle inside the heap's host pool; an upper-half handle
  with no resident read pair is left unchanged and counted in
  `gpu_handles_untranslated` rather than guessed, and the handle-based heap API
  and other GPU handle call sites are not translated yet. A moved twinned window
  carries its generation and synced mark, but a caller that moves an unpinned
  window between submissions still relies on the existing dirty mark for the
  next sync rather than a new mark from `EnsureWindow`. The released-resource
  drain is one batch of `kComMirrorReleasedDrainBudget` (64) tokens per twinned
  mirrored heap per submission: a longer list waits for later submissions, and
  the drain acknowledges the tokens without releasing a COM reference the shim
  did not add here.
