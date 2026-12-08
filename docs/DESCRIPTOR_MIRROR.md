# Descriptor Heap Mirroring and the Pipeline Pool (F9)

Two hitches of a title's first frames are addressed here: a console
shader-visible descriptor heap that is larger than the host adapter allows, and
a synchronous pipeline compile on the title's own thread. Both are Class B
changes: off unless a run asks for them, and off by default.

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
slot. Every recycled slot is reported through `TakeClears`, and the shim writes
a null constant-buffer view (or a null sampler, for a sampler heap) over it
before it is used again, so a recycled descriptor never keeps a view of a
resource that may already be gone.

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

## 2. The pipeline worker pool

`BLACKWALL_PIPELINE_WAIT_MS` arms the pool (default 0: every compile is the
caller's own, exactly as before) and `BLACKWALL_PIPELINE_WORKERS` sets its width
(default 2, at most 16). With it armed, a graphics pipeline compile is submitted
to the pool and waited for **once**, for at most the configured time:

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
  console sampler write). A title that takes a heap's host CPU handle from the
  COM proxy and writes descriptors itself bypasses the mapping, so a heap written
  that way must stay at or below the ceiling.
- A window larger than one shard's capacity cannot be placed.
- A descriptor written on one thread while another thread's allocation evicts
  it loses its mapping; the shim serializes descriptor writes under its own
  device lock, so this is a caller constraint the header states.
- The pipeline pool's benefit depends on a title creating states in batches;
  a single compile gains nothing from a wait it does not cover.
