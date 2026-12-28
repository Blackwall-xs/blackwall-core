# Warm pipeline manifest and offline shader preparation

Issue #532. This document describes the warm pipeline manifest, its verify
mode, the ownership rule, the offline `prepare-shaders` subcommand and the
cache classification of the runner switches.

## What the manifest is

A run with `BLACKWALL_PIPELINE_BOOK` set leaves a pipeline book
(`pipeline-book.jsonl`) and console shader blobs (`shader-<hex>.bin`) in its
cache directory. Since issue #1155 a boot resolves that directory by default:
the caller's `BLACKWALL_PIPELINE_BOOK` value wins, then the title profile
`cache_dir` key, then the boot run directory (`--run-dir`). The boot publishes
the resolved directory to `BLACKWALL_PIPELINE_BOOK` only when the caller set
no value and records it as `switches.warm_cache_dir` in the boot plan and the
boot report; with no caller value, profile key or run directory the switch
stays unset and the warm-start surfaces behave as before. The per-state driver blob cache writes `psoblob-<hex>.bin`
there, and the lifted DXIL cache writes `<hex>.dxilcache`.

The warm manifest is one versioned text file, `warm-manifest.txt`, in that
same directory. It lists:

- one `b` line per cache artifact, by kind (`shader`, `psoblob` or
  `dxilcache`), the 64-bit identity parsed from its Blackwall-written name,
  a content digest, its size and its file name;
- one `p` line per pipeline the book records, by its pipeline key and a
  content digest over the record's fields and the artifacts it names.

The digest is a 64-bit FNV-1a content digest. It detects truncation, edits
and stale cache files. It is not a signature and makes no security claim.

```
# Blackwall warm pipeline manifest v1
b shader 0000000000001111 9a2c... 8 shader-0000000000001111.bin
p 0000000000001111 3f10... graphics ... 0000000000001111 - ...
# end 5c7e...
```

The first line is the format header, the last line is the body digest over
every line between them. A manifest whose header, trailer or body digest does
not hold is reported as damaged and no entry in it is trusted.

## Ownership rule

The manifest is created only from what Blackwall itself wrote. A file in the
cache directory is covered only when its name is one of the runner's own
cache names: `shader-<16 hex>.bin`, `psoblob-<16 hex>.bin` or
`<16 hex>.dxilcache`. The book, journal, faulted-pipeline list (`pipeline-faulted.txt`)
and manifest names are Blackwall's too, but they are bookkeeping and are not
listed as artifacts.

Any other file in the directory is ignored, never listed, never hashed into
an entry and never removed. A book record that names a blob outside the
runner's shader blob names, or a blob that is absent, is skipped instead of
being covered.

## Compute pipeline states (issue #746)

A compute state created through either compute entry of the `d3d12_xs` shim
(`ID3D12Device::CreateComputePipelineState` and
`D3D12XboxCreateComputePipelineState`) is recorded in the same pipeline book
once its build succeeds. A compute state has no vertex or pixel stage: it
carries one translated shader blob, written in the compute slot of the book
line, the additive `cs` and `cs_blob` members:

```
{"v":1,...,"kind":"compute",...,"cs":"<hex>","cs_blob":"shader-<hex>.bin"}
```

A graphics line has no `cs` or `cs_blob` member, so it is the line earlier
builds wrote and an older reader keeps reading every graphics entry. One
`kind: compute` entry is written per distinct compute state digest per book
directory; a state built again or on a second device is not appended a second
time. The warm loop translates every shader slot a record carries, so
`warm-pipeline-cache <dir>` counts the compute entry in `entries` and `unique`
and translates its shader in a non-dry run. The compute blob is an ordinary
`shader-<hex>.bin` artifact in the manifest, its `p` record carries the two
additive `cs` fields, and warm-cache coverage counts it like a graphics state.

With `BLACKWALL_PSO_HOTSET_DIR` set, a compute dispatch bind records the
compute state's digest in the drawn hot set the same way a draw bind records
a graphics state, in the same `drawn-pipelines.txt` format, so hot-set
coverage counts the compute states a run dispatched with. The line carries
the state's digest as its hash and, since issue #852, the manifest pipeline
key beside it; for a compute state the digest the book records is that
manifest pipeline key, so the two columns hold the same value. The handle
compute path names the state by the library digest that folds the translated
module and the root signature blob digest, which is the same key the COM
compute proxy carries as its manifest pipeline key.

## Full state shape and host identity in the pipeline book (issue #1107)

The pipeline book keeps the lines earlier builds wrote and gains two additive
parts. A header line names the host that recorded the book, written once per
book as the last header line wins:

```
{"v":1,"kind":"header","adapter_desc":"<16 hex>","vendor":<u32>,"device":<u32>,"driver":"<16 hex>","lift_abi":<u32>}
```

`adapter_desc` is the 64-bit FNV-1a digest of the adapter description string,
`driver` is the driver build identity the per-state blob cache already folds
into its scope, and `lift_abi` is the lifting ABI version this build lifts
under (the core lowering version of the translator identity). The header line
has no `key` member, so an older reader that reads entries by key skips it and
keeps parsing every line it knew.

An entry line gains additive members, written only when the record carries them
so an older line stays byte for byte what earlier builds wrote:

- the state shape that decides a graphics PSO: `topology`, `blend`,
  `rasterizer`, `depth_stencil`, `input_layout` (the blend, rasterizer and
  depth-stencil description digests and the input-layout digest, sixteen hex
  digits each), `sample_mask` and `dsv` (the depth-stencil format); the
  existing `rtv` is the render-target format and `samples` the sample count;
- the translation certificate of the state's shader lift: `cert_lift`
  (`LiftOptionsDigest`) and `cert_ir` (the program IR digest);
- `rs_blob`, the name of the serialized root signature the state was built
  under, written beside the book as `rs-<16 hex>.bin` and hashed by the book's
  `root_signature_digest`.

`ReadPipelineBook` still reads every older line with the additive members at
their defaults. The warm manifest lists the root-signature blob as an `rsblob`
artifact, and an entry carrying any of the additive fields writes the extended
twenty-four-field `p` record whose layout the manifest verifies; a record with
none of them keeps the twelve-field or fourteen-field line and digest it always
had. A recorded compute state created through either compute entry writes the
root signature blob beside its compute shader blob and records its translation
certificate. Since issue #1149 the handle graphics recorder also writes the
state shape, the root signature blob and the translation certificate for every
graphics state it records.

## Verify mode

Verify reads the manifest, checks its header and body digest, and then:

- every `b` entry is checked against its file: presence, owned name, kind,
  identity, size and content digest;
- every `p` entry is checked against its record fields and the `b` entries
  of the blobs it names.

Verify reports `expected`, `loaded`, `mismatched` and `skipped` counts. A
file that is present with a different size or digest counts as mismatched;
an entry naming a file Blackwall does not own counts as mismatched; an entry
whose file is gone counts as skipped. Verify never deletes or rewrites any
file, owned or foreign, and never opens a file whose name is not a Blackwall
cache artifact name.

Each warm start logs one summary line before any translation:

```
[Blackwall][warmup] warm-start manifest: expected=N loaded=N mismatched=N skipped=N present=yes|no damaged=yes|no
```

## Offline shader preparation

```
blackwall prepare-shaders <book_dir> [--verify] [--workers N] [--wait-ms N] [--dry-run]
                          [--coverage-json PATH] [--hotset PATH]
```

The subcommand is the pre-run stage a future launcher can call without
launching the title. In its default mode it warms the shader cache from the
book (the same work `warm-pipeline-cache` does for one shard) and then writes
(or refreshes) the warm manifest over what the cache holds. With `--verify`
it translates nothing and only verifies the manifest and the cache.
`--dry-run` plans the warm-up and compiles nothing; it writes no manifest and
the exit reflects the manifest already on disk.

Exit codes:

| Code | Meaning |
| :--- | :--- |
| `0` | Success: the manifest and the cache verified. |
| `1` | Usage error: missing directory or unknown option. |
| `2` | Warm-up or translation failed, or the manifest could not be written. |
| `3` | The manifest is absent or damaged. |
| `4` | At least one entry mismatched: different content, or an unowned name. |
| `5` | At least one entry is missing from the cache. |

One strict summary line is printed on every outcome:

```
[prepare-shaders] result=<word> exit=<code> expected=N loaded=N mismatched=N skipped=N warmed=N failed=N
```

## In-run preload at device creation

Issue #576. `BLACKWALL_PIPELINE_WARMUP` (exact `1`, off by default) wires the
recorded pipeline book into device creation. With the switch armed and
`BLACKWALL_PIPELINE_BOOK` naming a directory, device creation reads the book,
plans the recorded states (`PlanPipelinePreload`) against the frame pipeline
worker pool's bad set (read only), admits them through the same warm-start
preload ceiling the offline warm-up uses (`BLACKWALL_PRELOAD_CARD_TENTHS`,
`BLACKWALL_PRELOAD_RAM_FLOOR_MB`) and submits each admitted state to a preload
worker pool the run owns (`PipelinePreloadRun::Start`). That pool is separate
from every frame pool and has the persistent faulted store disabled, so a
preload that succeeds or fails can neither answer a frame's pooled compile for
the same key, push that compile onto the title thread, mark the key bad in the
frame pool nor write it to `pipeline-faulted.txt`. Each worker reads the
recorded shader blobs from the book directory, refuses a blob whose digest does
not match the digest the book recorded for it, holds one compile-job gate slot
and lifts the blob into the device's lifted-DXIL cache under the book's root
signature digest as the lift contract. Device creation returns while the
workers run, so the lift is off the frame critical path.

The lift contract digest is one value across all three surfaces: the handle
root signature entry records `lift_contract_digest` = `HashShaderBytes` over the
serialized signature bytes, the pipeline book records that value as
`root_signature_digest`, the preload lifts under it, the handle graphics and
compute PSO paths look up under it, and the COM device proxy paths key their
lifts with `HashShaderBytes` over the root signature blob the title passed to
`CreateRootSignature`. A state the preload lifted is therefore answered from
the cache on the handle paths and on a real-title COM device proxy, with no
second lift.

Each device (synthetic, guest proxy or real-title proxy) keeps its own preload
run and its own lift cache, so a second device or a guest device fills its own
cache instead of treating another device's completed lifts as its own. Device
teardown waits on its run before releasing the cache.

Issue #1107: before admitting any entry the preload checks the book header
against the host identity the device reports (its adapter description digest,
vendor and device id, driver build identity and the lifting ABI version of this
build). A book with no header line is an older book and its entries are lifted
exactly as before, with no host PSO built. A header that names this host admits
its entries and, for an admitted `kind: compute` entry that carries its full
description (`cs`, `cs_blob`, `rs_blob`, `root_signature_digest`,
`shader_bytes` and both certificate members), the preload sink builds the host
compute PSO at device creation once the recorded translation certificate matches
the translation this build produces. The built PSO is kept under the entry key
and the frame's own compute creation adopts it instead of compiling the state
again. A header that names another adapter, driver or lifting ABI refuses every
entry before the bad set, the memory gate or the ceiling is asked, counts each
unique entry in `identity_refused` (inside `refused`), and builds no host PSO.
Issue #1149 extends the same host build to graphics entries as described below.

One line is logged at device creation:

```
[Blackwall][d3d12_xs] pipeline preload: entries=N unique=N admitted=N submitted=N preloaded=N deferred=N refused=N cancelled=N admitted_mb=N stop=<none|card-budget|ram-headroom|commit-headroom|memory-reserve> host_built=N host_refused=N identity_refused=N host_partial_refused=N
```

`D3D12XboxGetPipelineCacheStats` reports this device's own run in the
`PsoPreloadEntries`, `PsoPreloadUnique`, `PsoPreloadAdmitted`,
`PsoPreloadSubmitted`, `PsoPreloaded`, `PsoPreloadDeferred`,
`PsoPreloadRefused`, `PsoPreloadCancelled`, `PsoPreloadAdmittedBytes`,
`PsoPreloadStopReason`, `PsoPreloadHostBuilt`, `PsoPreloadHostRefused`,
`PsoPreloadHostAdopted` and `PsoPreloadIdentityRefused` fields, plus the device
lift cache's `LiftCacheHits` and `LiftCacheMisses`. A state refused by the
ceiling or by a bad record is left to on-demand loading and never fails the
device creation. The synthetic harness API `BlackwallGetProxyLiftCacheStats`
exposes a COM device proxy's lift cache hit and miss counts to the tests.

Limits: the preload lifts recorded shader modules and builds host PSOs only for
entries whose full description and certificate are present (compute entries
since issue #1107, graphics entries with their recorded state shape since issue
#1149). A host whose widest wave is narrower than the lifted module's wave
refuses the driver compile of that state, and the WARP software adapter on this
host reports a widest wave of 4 lanes, so the driver compile half of
`test_pipeline_preload_warp` and of the real-device host PSO build is refused
while the lift cache reuse and the identity gate are proved. The driver
identity in the header is the runtime module's file identity (the same value
the blob cache stores as `driver_version`), not a version string reported by a
driver call. A book with no header line is trusted for lifting only and builds
no host PSO.

## Graphics host PSOs at device creation (issue #1149)

The handle graphics creation path (`D3D12XboxCreateGraphicsPipelineState`)
already records every state it builds in the book. Since issue #1149 the
recorded entry also carries the full graphics state shape, the serialized root
signature blob and the translation certificate, so a later preload on the same
host rebuilds the host graphics PSO at device creation instead of paying the
driver compile on the title thread.

**What the writer records.** `RecordGraphicsPipelineInBook` writes the additive
state-shape fields (`topology`, `blend`, `rasterizer`, `depth_stencil`,
`input_layout`, `sample_mask`, `dsv`) from the built description, the
translation certificate (`cert_lift`, `cert_ir`) folded over the vertex and
pixel stages, and `rs_blob` naming the serialized root signature written beside
the book as `rs-<16 hex>.bin`. The blend, rasterizer, depth-stencil and
input-layout digests are the 64-bit FNV-1a digest
(`PipelineBookStateShapeDigest`) of the block fields flattened to 32-bit words.
Since issue #1197 the entry also carries the flattened block words themselves
as additive `blend_words`, `rasterizer_words`, `depth_stencil_words` and
`input_layout_words` strings (eight lower-case hex digits per 32-bit word), and
the warm manifest folds them into the extended `p` record only when present.

**What the preload does.** With a matching book header and a graphics entry
whose `HasGraphicsHostPsoDescription()` holds (vertex shader blob, pixel shader
blob when the entry names one, root signature blob, state shape, render-target
format, shader bytes and both certificate members), the sink reads and
verifies the recorded blobs, rebuilds every state-shape block (blend,
rasterizer, depth-stencil and input layout from the recorded block words, or
the canonical handle-path block for an older entry without them, beside
topology, sample mask, depth-stencil format, render-target format and sample
count), checks each block digest against the recorded shape, checks the
translation certificate against the translation this build produced, and calls
the same guarded graphics compile the live frame path uses
(`GuardedCreateGraphicsPipeline`) under one compile-job gate slot. The built
PSO is kept under the book key. A tampered block digest is refused before the
driver call and counted in `host_pso_refused`; an entry under a matching header
whose recorded host description is partial is counted in the new
`host_pso_partial_refused` (`host_partial_refused=` on the preload line) while
it stays lift-only; a header naming another host or a certificate this build
cannot reproduce leaves the state lift-only.

**How the frame adopts it.** The handle graphics creation path computes the
same book key (`GraphicsManifestPipelineKey`) and adopts the preloaded PSO
under its state key instead of compiling the state again. The COM graphics
creation path looks up the manifest key and adopts only when the title's
description matches the recorded state shape (topology, sample mask, formats,
sample count and the four block digests). The adopted state counts in
`PsoPreloadHostAdopted`.

**Counters and the teardown line.** `host_pso_built` (ABI `PsoPreloadHostBuilt`)
counts every host PSO the sink built, compute and graphics, and
`host_pso_refused` (ABI `PsoPreloadHostRefused`, also `host_refused=` on the
preload line) counts build attempts the sink refused. When the device or COM
proxy is released, one line names all three host-PSO counts:

```
[Blackwall][d3d12_xs] pipeline preload host PSOs: built=N adopted=N refused=N identity_refused=N
```

Limits: an older entry whose book line carries only the block digests and no
block words falls back to the canonical handle-path description, so a state
with another blend, rasterizer, depth-stencil or input layout is still refused
by the shape check until it is recorded by a build that writes the block words
(issue #1197). The graphics host build does not run the VS-PS linkage repair or
the runtime-coverage twin retry of the live path, so a state that needs either
is refused by the build and compiled by the frame path as before. The host
build and its adoption were proved on the WARP software adapter with a
synthetic book and a trivial host shader pair; no hardware adapter or retail
title was run.

## Compile gate on the warm-up and the preload

Issue #932. The offline warm-up and the in-run preload read the same three
class B switches as the frame path, all off by default:
`BLACKWALL_PIPELINE_FRAME_BUDGET_MS`, `BLACKWALL_PIPELINE_MEMORY_RESERVE_MB` and
`BLACKWALL_PIPELINE_LARGE_COMPILE_KB`. With the reserve switch unset the gate is
inert and both paths are the calls they were. With it armed, `WarmPipelineBook`
and `StartPipelineBookPreload` build a `PipelineFrameGate` whose free-memory
query is the host's free physical memory, and every candidate state is put
through the gate's free-memory admission (`AdmitCompile`, the same decision
`SubmitInFrame` makes) with its recorded `shader_bytes` before the warm-start
preload ceiling charges it or anything is submitted. A state at or above the
large-compile class while free memory is below the reserve is refused: it is
counted in `WarmupReport::refused_by_memory_gate` or in
`PipelinePreloadStats::refused_by_memory_gate` (inside the refused total), it is
left for on-demand loading rather than counted as a failure, and the preload's
named stop becomes `memory-reserve` (`PreloadStopReason::kMemoryReserve`,
printed as `stop=memory-reserve` on the preload line and as
`preload_stop=memory-reserve` on the `[warmup]` line) unless the ceiling had
already stopped the preload with its own reason. A state the gate refuses never
spends the ceiling's room, so the states behind it still fit. The `[warmup]`
summary line adds `memory_refused=N`, and `WarmPipelineBook` logs one
`[Blackwall][warmup] compile gate: ...` line when the memory gate is armed.

## Shader-family pre-request on first submission

Issue #642. `BLACKWALL_PIPELINE_FAMILY_PREFETCH` (exact `1`, off by default,
class B) arms a family index on the frame pipeline worker pool. A pipeline key
seen in the recorded pipeline book (from `BLACKWALL_PIPELINE_BOOK`) or in the
live pipeline record is filed under its shader identity, the vertex shader's
console digest for a graphics state (the book's `vs_digest`), capped at 64 keys
per family. The first accepted submission of a family queues the recorded
siblings through the same pool with the compile the caller's family factory
answers; the shim's factory lifts a sibling's recorded shader blobs from the
book directory into that device's lift cache, so the state's own creation later
answers its stage lifts from the cache instead of lifting on the title thread.
A 65th family key is counted (`family_cap_spilled`) and dropped from the lookup;
a sibling already queued, finished, remembered bad or excluded by device loss
is refused and counted (`family_queue_refused`), never queued; `family_hits`
and `family_queued` count first submissions that found siblings and siblings
queued. Each queued sibling lift job is tracked under a salted job key of its
own, so the sibling's later submission under its manifest key is accepted and
compiled by a worker. A failed sibling lift is logged and answered Ok, so the
frame pool's bad set and the faulted store are never touched by a pre-request.
No wait is added or changed, and a run with no book has no recorded siblings to
pre-request. The book snapshot is read once per run, so a sibling recorded live
after that snapshot is selected, refused for having no recorded blobs and
counted in `family_queue_refused` rather than queued. The switch is
runtime-only: it leaves the warm cache identity and cached bytes unchanged.

## Asynchronous PSO blob writer and read-ahead prefetch

Issue #577. The per-state driver blob cache (`blackwall::gpu::PsoBlobCache`,
`src/gpu/pipeline_pool.cpp`) writes a blob inline on the calling thread and reads
each blob from disk when a state is created. Two optional paths sit behind
switches, both off by default (class B), so with them unset the cache behaves as
it did before.

`BLACKWALL_PSO_BLOB_ASYNC=1` (exact `1`) arms the asynchronous writer. Each
store is copied into a bounded queue and written by one writer thread through
the same temporary file and atomic replace the inline path uses. The queue is
FIFO and capped by pending bytes (64 MiB by default, header and payload of every
queued or writing store). A store the cap cannot hold is dropped, counted and
answers false immediately; the caller never waits for the writer to make room.
`PsoBlobCache::FlushPending(bound_ms)` waits at most the bound (2000 ms by
default) for the queue to drain and reports the pending count, pending bytes,
cumulative dropped count and whether the queue was empty. Device teardown calls
it, and the cache destructor waits the same bound before dropping what is left
and joining the writer. Pointing the cache at another directory drops its queued
stores; a write already running for the old directory is ignored when it
finishes.

`BLACKWALL_PSO_BLOB_PREFETCH=1` (exact `1`) arms the read-ahead prefetch. When
the device's blob cache is first pointed at its directory, the per-state blob
entries of that directory's `warm-manifest.txt` (`b psoblob` lines) are selected
in manifest order up to a budget of recorded file bytes (16 MiB by default) and
read into a buffer. Each entry must pass the manifest's recorded size and
content digest and the blob's own header version, header checksum, key and
current scope; an entry that fails any check is refused, counted and left out of
the buffer, and its file is left for the normal load refusal path to delete. A
load the buffer holds is answered without touching the disk; a load it does not
hold falls through to the file. A new store of the same state drops its buffered
copy.

The counters are on `PsoBlobCacheStats` and on `D3D12XBOX_PIPELINE_CACHE_STATS`
(`D3D12XboxGetPipelineCacheStats`): `PsoBlobPending`, `PsoBlobPendingBytes`,
`PsoBlobDropped`, `PsoPrefetchHits`, `PsoPrefetchMisses`, `PsoPrefetchedBytes`
(payload bytes read ahead and validated) and `PsoPrefetchRefused`. All are zero
while the two switches are off. The warm manifest read-ahead plan is a plain
device-free function, `PlanWarmPsoBlobPrefetch` (`include/blackwall/gpu/warm_manifest.h`),
which selects the entries in manifest order within the byte budget and optional
entry count and reports a missing or damaged manifest without failing.

Limits: the prefetch reads only what the manifest records, so it needs a manifest
built for the current directory; the byte budget is counted on recorded file
sizes and the buffer holds whole payloads; the writer's drop path favours never
stalling the caller over keeping every store, so a store can be lost under
sustained pressure and is reported as `PsoBlobDropped`; and no retail title was
run, so the evidence is the unit tests (`test_i532_warm_manifest`).

## Lifted-module in-memory byte cap

Issue #930. Every lifted shader a run produces stays in the lift cache's
in-memory table, and a warm start reads every disk entry into it at boot, so a
warm cache with tens of thousands of programs holds every lifted container in
RAM beside the host pipelines and blobs. The class B runtime-only switch
`BLACKWALL_LIFT_CACHE_MAX_BYTES` (off by default) caps the bytes that table
holds. A plain positive decimal is the cap in bytes; absent, empty, zero,
signed, padded, non-decimal or out-of-range text leaves the table unbounded as
before. The switch is read once when a cache is constructed, and
`LiftCache::SetMemoryCapBytes` / `MemoryCapBytes` expose the same cap to a
caller or a test.

The table tracks each resident entry's payload bytes and its least-recently-used
position, and `LiftCacheStats` adds `memory_bytes` (the payload bytes resident
now), `evictions` (entries the cap evicted) and `disk_reloads` (lookups answered
from a disk entry after a memory miss). When a store pushes the table over the
cap, the least-recently-used entry is evicted first, and only an entry the cache
can re-read from disk (its entry file exists in the configured cache directory)
is evicted at all. With no cache directory configured the cache refuses to evict
and keeps every entry; an entry whose write has not landed yet is not evicted
either. An evicted entry answers from its disk file on the next lookup with the
same bytes, counts one disk reload, and is stored back into the table under the
same cap. A memory or disk hit refreshes the entry's position, so a hot entry is
not evicted ahead of a colder one. Lowering the cap enforces it at once, while
clearing or retiring the cache resets `memory_bytes` to zero.

The disk entry format, the lift key and the translation metadata lookup are
unchanged: the cap only drops resident copies that the validated disk entry can
serve again. The switch is classified runtime-only in
`WarmEnvSwitchClassifications` because it changes no cached bytes and no cache
identity, and `tests/test_i585_translator_cache_retirement` verifies eviction
order, the disk reload bytes and count, the refusal to evict without a
directory, the inactive default, the bounded table over distinct lifts and the
`dxil.dll` validation of the lifted stages.

## Cache classification of the runner switches

Every runner switch in `docs/ENV_SWITCHES.md` is classified once in
`include/blackwall/gpu/warm_manifest.h` (`WarmEnvSwitchClassifications`)
as runtime-only or cache-affecting. A cache-affecting switch changes the
identity or the cached bytes of a pipeline or shader: it selects the backend,
the device-class facts, a translator option folded into the lift key, or an
override or fallback source. Every other runner switch is runtime-only and
leaves the cache identity unchanged. The table in `docs/ENV_SWITCHES.md`
lists the cache-affecting names, and `tests/test_i532_warm_manifest` fails
when the classification and the switch table drift apart.

Issue #1234 pins the runtime-only classification to the identity digest.
`tests/test_i532_warm_manifest` walks every runtime-only entry in
`WarmEnvSwitchClassifications`, sets it to a representative value and asserts
`WarmCacheIdentity()` still equals the unset digest, so a switch that starts
leaking into the identity fails the test. The same test asserts that a
cache-affecting look-alike key moves the digest, that a near-miss spelling
leaves it unchanged, and that a classification name misspelled or missing
from the settings catalogue fails naming the offending key.

## Resident graphics state sweep (issue #1196)

An interactive boot (the runner publishes `BLACKWALL_HEADLESS=0`) arms the
resident graphics state sweep by default. `BLACKWALL_PSO_EVICT` keeps an
explicit off spelling (`0`, `off`, `false`, `no`) that restores the previous
off behaviour, and an unset value on a headless or unspecified boot stays off.
The documented ceiling is `BLACKWALL_PSO_RESIDENT_MAX`, whose unset value
resolves to 4096 graphics states on an interactive boot.

Once the live resident graphics state count passes the ceiling, a sweep walks
the residency tracker oldest undrawn first, writes each cold state's driver
blob, and releases the state only after that write succeeded. A state whose
blob write is refused stays resident. Each sweep logs one line naming
`resident_before` and `resident_after`, and `D3D12XBOX_PIPELINE_CACHE_STATS`
reports `PsoColdEvictions` and `PsoEvictionRefused` beside the resident count.

## Limits

- The content digest is integrity evidence against truncation, edits and
  stale entries, not an authentication mechanism.
- Verify reports and never repairs. Rebuilding the manifest with
  `prepare-shaders` is the repair.
- The manifest covers the book, the recorded shader blobs, the per-state
  driver blobs and the lifted DXIL entries in the cache directory. It does
  not cover a title's own package data or a host driver cache.
- No retail title was run; the evidence is the synthetic tests.

## Warm cache coverage report

Issue #584. `ComputeWarmCacheCoverage` (declared in
`include/blackwall/gpu/warm_manifest.h`) walks one warm cache directory's
manifest and reports how many of the pipeline states it records are backed by
cache blobs that are present and valid, how many are missing, how many are
corrupt, and the total bytes of the valid blobs. It tolerates missing and
corrupt blobs without aborting: each is counted and named, never fatal.

The report carries the schema `blackwall.warm-cache-coverage/1`:

- `recorded_states` - pipeline records the manifest lists.
- `hit_count` - states whose named blobs are all present and digest-clean.
- `miss_count` - states with at least one named blob missing from the cache.
- `corrupt_count` - states with at least one named blob present but failing
  its kind, identity, size or digest check (and no missing blob).
- `blob_bytes` - total bytes of the artifacts that passed their digest check.
- `coverage_pct` - `hit_count / recorded_states` as a percentage, zero when
  nothing was recorded.
- `missing_or_corrupt` - the deduplicated artifact names that are missing or
  corrupt.

`FormatWarmCacheCoverageJson` renders one report as the pretty-printed JSON
document `blackwall.warm-cache-coverage/1` names:

```json
{
  "schema": "blackwall.warm-cache-coverage/1",
  "recorded_states": 3,
  "hit_count": 2,
  "miss_count": 1,
  "corrupt_count": 0,
  "blob_bytes": 12288,
  "coverage_pct": 66.666667,
  "missing_or_corrupt": [
    "shader-0000000000002222.bin"
  ]
}
```

`prepare-shaders --coverage-json <path>` (declared in `src/main.cpp`) writes
`FormatWarmCacheCoverageJson` of the verified manifest coverage to `<path>`
beside the manifest, and prints one coverage summary line
(`coverage=NN% (hit/recorded states, missing, corrupt, blob bytes)`).

### Drawn hot set coverage

Issue #654. Manifest coverage alone can report a high hit rate while the states
the last run actually drew with are missing or corrupt. `ComputeHotsetCoverage`
(declared in `include/blackwall/gpu/warm_manifest.h`) is pure: it takes the
`WarmCacheCoverageReport` and the `HotsetEntry` list read from
`drawn-pipelines.txt` (`LoadDrawnHotsetFile` in
`include/blackwall/gpu/drawn_pso_hotset.h`) and answers which drawn states are
backed by a hit. The report carries its own per-state validity
(`WarmCacheCoverageReport::states`, one key and `WarmCacheStateStatus` per
manifest pipeline record) so the coverage counts and the hot set intersection
are made from the same judgement.

#### Hot set line format and key reconciliation

Issue #852. A `drawn-pipelines.txt` line is
`<16 hex hash>[ dropped][ manifest <16 hex>]`. The hash is the draw-time state
digest the shim records when a state is bound; the `dropped` mark is the F57
release mark; and the `manifest` column, an additive column written when the
runner knows the state's warm-manifest pipeline key, is the 64-bit key the
manifest's `p` records are keyed by (the pipeline book's key: both translated
module hashes, the colour format, the sample count and the root signature
digest the book records). The optional fields parse in either order. A
single-hash line written before this column parses unchanged and reads with
`manifest_key == 0`; a zero manifest key is refused like a zero hash.

`ComputeHotsetCoverage` matches each drawn state on either identity: a state
is covered when its draw-time digest or its manifest pipeline key names a hit
record, and its uncovered reason is taken from the best status across the
records either identity matches (hit over corrupt over miss). A line whose two
keys are both present and differ raises `key_mismatch_drawn_states` by one, so
a draw path that records a different key than the manifest no longer reports
every drawn state absent with the divergence silent: the state is covered
through its manifest key and the mismatch is counted.

`HotsetCoverageReport` carries the schema
`blackwall.warm-cache-hotset-coverage/1`:

- `drawn_states` - distinct non-zero hashes in the hot set. A repeated line is
  one state and a zero hash is not a state.
- `covered_drawn_states` - drawn states matched on either identity (the
  draw-time digest or the manifest pipeline key) to a recorded state that is a
  hit.
- `uncovered_drawn_states` - `drawn_states - covered_drawn_states`.
- `absent_drawn_states`, `corrupt_drawn_states`, `missing_drawn_states` - the
  uncovered drawn states split by why: neither identity names a manifest
  record, the recorded state is corrupt, or the recorded state is missing a
  blob. A hash with several manifest records is judged by its best record (hit
  over corrupt over miss).
- `key_mismatch_drawn_states` - drawn states whose line carried both a
  draw-time digest and a manifest pipeline key and the two differ. Equal keys
  and single-hash lines raise no mismatch.
- `coverage_pct` - `covered_drawn_states / drawn_states` as a percentage, zero
  when nothing was drawn.
- `uncovered_hashes` - up to 64 uncovered hashes, ascending, as sixteen
  lower-case hex digits. The list is bounded so a large hot set cannot grow the
  report without limit; the counts still cover every drawn state.

`FormatHotsetCoverageJson` renders the standalone document. The coverage
document carries the same fields as an additive `hotset_coverage` member when
`FormatWarmCacheCoverageJson` is given a hot set report, and omits the member
when no hot set was measured.

`prepare-shaders` measures the hot set coverage over
`<book_dir>/drawn-pipelines.txt` when that file is present, and `--hotset
<path>` names a hot set path explicitly (a named path that cannot be read is
an error, exit 1). When a hot set is measured the command prints one extra line:

```
[prepare-shaders] hotset-coverage=NN% (covered/drawn drawn states, uncovered, key mismatches, unparsed lines)
```

A fixture cache, manifest, blob table and hot set live under
`tests/fixtures/warm-cache/`. `tests/test_warm_cache_coverage.cpp`
materialises the fixture (the blob table becomes the `.bin` files the manifest
names, so no binary file is tracked) and asserts the hand-computed floor: 4
recorded states, 4 hits, 4 drawn states, 3 covered, 75%, with the one absent
hash uncovered. One corrupt blob lowers the drawn coverage to 50% and names
the corrupt hash, and a missing blob does the same through the missing count.
`drawn-pipelines-mismatch.txt` is the issue #852 fixture: three drawn states,
two of them matched only through the `manifest` column and one single-hash
line, for 3 covered of 3 drawn (100%) and 2 key mismatches reported instead of
two states silently absent. The same unit test runs in CI, so a regression in
manifest parsing fails the build.

Issue #841 gates the fixture in the CI `stage4-bench` job as well: the job
materialises `tests/fixtures/warm-cache/` into `stage4-warm-cache/`, runs
`blackwall prepare-shaders stage4-warm-cache --verify --coverage-json
warm-cache-coverage.json`, validates that document with `python
tools/stage4_perf_gate.py --coverage-json warm-cache-coverage.json` against
the `warm_cache.hotset_floor_pct` floor of 75 in
`tools/stage4_baseline.json`, and uploads the JSON as the
`stage4-warm-cache-coverage` artifact. The Stage 4 bench report itself carries
the additive `shader_cache` and `pso_cache` sub-objects in its `cache` block,
measured over the same four generic synthetic shader blob identities (exposed
as `SyntheticShaderBlobSet` in `include/blackwall/gpu/warm_manifest.h` so the
bench does not read the test tree) and driven by the existing `--cache-mode`.

## Translator identity, cache retirement and ownership

Issue #585. A lifted entry is only safe to serve while the translator that
produced it is the one this build carries and the device that asked for it
still owns the cache.

### Translator identity

`TranslatorIdentity` (`include/blackwall/gpu/lift_cache.h`, `src/gpu/lift_cache.cpp`)
is a value: the fixed translator name (`blackwall.rdna2.dxil.lifter`) and the
core lowering version, folded into one digest. The per-pass versions stay
scoped inside the options digest as before (issue #204), so a pass bump still
retires only the programs that invoke it. The identity digest is part of every
lift key (`LiftKey::translator_digest`) and of every entry header
(`LiftCacheEntryHeader::translator_digest`), and the on-disk format is now
format 4. A module lifted by another identity has another key and is never
served for this one.

### Format 4 report section

Issue #651 appends a compact report section to every format 4 entry, right
after the module payload. The entry header carries `report_bytes` and
`report_checksum`, and a separate FNV checksum covers the section. The
section layout, all little-endian:

- `u32` magic `0x42574C52` (`"BWLR"`), `u8` version `1`;
- scalar `LiftReport` fields: `uses_spill_arena`, `irreducible_splits`,
  `wave_size_fallback`, `ray_query_traversals`, `ray_query_console_loops`,
  `mask_branches_proven`, `mask_writes_elided`, `barriers_elided`,
  `lds_fences_emitted`, `early_depth_stencil`, `coalesced_buffer_loads`,
  `coalesced_buffer_load_ops`, `wave_reductions`, `loop_guards`,
  `loop_counter_cap`, `loop_literal_exempt`, `view_index_clamps`;
- a length-prefixed, sorted and deduplicated unsupported-form name list
  (`LiftReport::unsupported_opcodes`), bounded to 64 names of at most 64 bytes
  each;
- `u64` checksum over everything above with the checksum field taken as zero.

`LiftCache::Lift` fills the report from the stored summary on a hit and from
the translator on a miss (`ReportFromLiftedModule` stays the fallback for
containers without an entry), and `LiftCache::Lookup` fills it from the
section via `out_report` with `out_hit` set so a caller cannot tell a hit from
a miss by what the module says about itself. Format 3 entries and truncated or
tampered report sections are refused and healed; the diagnose log line,
`GetShaderUnsupportedOpcodeCounters` and warm-up summary count unsupported
forms on warm hits through the restored report without double counting. No
format change affects the key: the report is stored beside the module but is
not part of what the key signs.

### Retirement and its counters

`LiftCache::Stats()` exposes what was retired beside the existing counters:

- `retired_entries`: in-memory entries dropped by a retirement (translator
  identity change, device teardown or an explicit `Clear`), plus stale entry
  files deleted by an identity sweep.
- `retired_disk_entries`: entry files deleted from the cache directory because
  they carry another translator identity.
- `identity_retirements`: retirement events caused by a translator identity
  change.
- `device_teardowns`: retirement events caused by a device teardown.

`LiftCache::ReloadTranslator(identity)` is the translator reload path. A new
identity retires every in-memory entry, replaces the identity, and sweeps the
cache directory of entries whose header carries another identity (each deleted
and counted; foreign files and entries of the current identity are untouched).
A warm-up sweep (`WarmUpFromDisk`) retires an entry of another identity the
same way instead of loading it. `ReloadTranslator` returns how many entries
and files it retired.

### Ownership rules

1. One cache, one owner: the object that constructed the cache (`D3D12Backend`
   owns its own cache, and the D3D12.X device proxy owns the cache it creates
   on first use). The cache holds no pointer, reference or handle to the
   device; its binding is an opaque counter token (`LiftDeviceBinding`).
   `D3D12Backend::LiftCache()` creates its cache lazily on first call and that
   creation is single-threaded: create the cache before any worker thread
   reaches it (or call it from one thread). The cache itself is thread safe.
2. Device teardown: the owner calls `RetireForDeviceTeardown()` before the
   device is released. Every in-memory entry is dropped and counted, the
   binding is released and the cache becomes detached: it answers no lookup
   and accepts no lift until it is bound to a device again. A lift that was
   already running when the teardown landed stores nothing, and a lift that
   was already running when a translator reload landed stores nothing either
   (neither in memory nor on disk), so no uncounted stale entry is left
   behind. `D3D12Backend`
   runs this in `Shutdown()` (also from the destructor) and reports the count
   through `RetiredLiftEntriesOnTeardown()`. The shim device proxy owns its
   cache through a `std::unique_ptr`, so destroying the device destroys the
   cache and every entry with it.
3. Translator reload: `ReloadTranslator` retires entries and sweeps stale disk
   entries as described above. No translator state is held by pointer.
4. Destruction order: the owner destroys the cache last, after teardown has
   retired its entries. Because no device pointer is stored, device
   destruction leaves no dangling reference.

Verified in `tests/test_i585_translator_cache_retirement.cpp` (translator
identity change, a core version change moving the key, the stale disk sweep,
device binding and teardown, the backend owner path, and concurrent lookups
and lifts beside a teardown). There is no environment switch for this stage.

## Warm cache identity and the faulted-pipeline list

Issue #753. `WarmCacheIdentity` (`include/blackwall/gpu/warm_manifest.h`,
`src/gpu/warm_manifest.cpp`) is one 64-bit FNV-1a digest over the fixed format
string `blackwall.warm.identity/1` and the name and current environment value
of every cache-affecting switch in `WarmEnvSwitchClassifications`, in table
order. Runtime-only switches leave it unchanged, and unset reads the same as
an empty value. `WarmCacheFaultedListPath` names `pipeline-faulted.txt` beside
the manifest and the pipeline book.

The faulted-pipeline store is a fixed-size list of pipeline keys, at most 256
by default, in insertion order (oldest first), stamped with the warm cache
identity digest. Its file is a versioned text document:

```
# Blackwall faulted pipeline list v1
identity 0000000000000000
entries 2 34
0000000000000001
0000000000000002
checksum 0000000000000000
```

The header names the format, `identity` repeats the warm cache identity digest,
`entries` states the key count and the total key-line bytes, each key is
sixteen lower-case hex digits, and `checksum` is the FNV-1a digest over the
lines between the header and the checksum line. A load validates the header,
the checksum, the key count, the key byte length, the cap and the identity; a
torn, truncated, checksum-failed, over-cap or other-identity file is refused,
counted as `skipped`, and nothing in it is loaded. A changed warm identity
therefore drops the list. `FaultedPipelineStore::Add` appends a new key,
evicts the oldest when the list is at the cap, and replaces the file atomically
(a temporary beside the target, moved over it with the shared retry policy),
counting `written`; the file never holds more than the cap.

`PipelineWorkerPool` (`include/blackwall/gpu/pipeline_pool.h`,
`src/gpu/pipeline_pool.cpp`) loads the list at construction into its bad set
when the class B switch `BLACKWALL_PIPELINE_FAULTED_LIST` is exact `1` and a
warm cache directory is known: the book directory a warm-up passes, otherwise
the `BLACKWALL_PIPELINE_BOOK` directory. A loaded key is answered bad at
`Await` without a compile, refused by `Submit`, and refused by `CompileNow`.
Every key that becomes bad afterwards (a failed compile contained by the pool,
or an explicit `MarkBad`) is appended and written; a clean compile is never
added. The pool exposes the `loaded`, `skipped` and `written` counters through
`FaultedListStats` and the same three on `PipelinePoolStats`. With the switch
unset the pool reads no list and writes none.

The store is verified in `tests/test_i753_pipeline_faulted_list.cpp`: the
switch parsing and classification, the warm identity moving with a
cache-affecting switch and not with a runtime-only one, the file round trip,
the cap and oldest eviction, torn, truncated, bad-checksum and over-cap files
refused and counted, a changed identity dropping the list, the pool answering
a faulted key bad at `Await` with zero compile calls on the next run instance,
a clean pipeline never added, and the loaded, skipped and written counters
across the scripted sequence.

## Refusal journal for states that failed to lift or translate

Issue #1229. A state whose warm preload lift or translation fails is remembered
beside the pipeline book and the manifest in `pipeline-refusals.txt`, so the
next warm preload skips it instead of spending first-frame budget on a cost
that cannot succeed until the translator changes. The file is additive and
bookkeeping: a build with no refusal records, and a book with no refusal
journal beside it, read exactly as they did before, and the manifest builder
treats the journal as one of Blackwall's own bookkeeping files rather than a
foreign file. `WarmCacheRefusalJournalPath` names it inside the book
directory.

Each record is keyed on the translator identity digest and the state digest,
and carries the failure class (`lift_failed`, `missing_blob`, `other`), a
bounded reason string of at most 96 characters, and the number of times the
state was refused. The reason carries only names, counts and codes: the
sanitizer keeps letters, digits and the separators `_`, `-`, `.`, `:` and `=`
and replaces anything else, and a reason built from a failing status is only
the failure class name and the status code name (`lift_failed:ShaderError`),
never the status message text. The journal is a versioned text document with
the same shape as the faulted list:

```
# Blackwall pipeline refusal journal v1
entries 1 59
0000000000001229 1229aaaa00000001 1 2 23 lift_failed:ShaderError
checksum 0000000000000000
```

The header names the format, `entries` states the record count and the total
record-line bytes, each record line is six space-separated fields (state
digest in sixteen lower-case hex digits, translator identity digest in sixteen
lower-case hex digits, failure class, refusal count, reason length and the
reason), and `checksum` is the FNV-1a digest over the lines between the header
and the checksum line. A load validates the header, the checksum, the count,
the record bytes and the cap; a torn, truncated, checksum-failed or over-cap
file is refused, counted as `skipped`, and nothing in it is loaded. At most
`kMaxPipelineRefusalRecords` (256) records are held, in insertion order, with
the oldest evicted at the cap, and every write replaces the file atomically
through the shared retry policy.

The warm preload loop (`PlanPipelinePreload`, `PipelinePreloadRun::Start` in
`include/blackwall/gpu/pipeline_pool.h`, `src/gpu/pipeline_pool.cpp`) is handed
the journal loaded under the current translator identity
(`CurrentTranslatorIdentity().digest`). An entry matching a record for the same
translator identity and state digest is skipped before the ceiling, memory gate
or compile sink is asked, counted in `refused_previously` and included in
`refused`, so the preload entry counts still add up to `unique`. A preload
whose lift fails writes one record with the failure class and bounded reason;
recording the same state again increments its count. A changed translator
identity makes the old records stale: load ignores them and counts them in
`stale`, so the state is retried. A record for another state digest never
matches this state. The offline warm-up (`WarmPipelineBook`,
`src/gpu/pipeline_warmup.cpp`) reads the same journal and reports
`refused_previously` and `refusal_records` on its summary.

The explicit reset is `WarmupOptions::reset_refusal_journal`, which clears the
journal beside the book before the warm-up reads it, and
`ResetPipelineRefusalJournal(directory)` / `PipelineRefusalJournal::Reset()`,
which remove the file so every state is retried. The journal is checked in
`tests/test_i532_warm_manifest.cpp` (round trip, reason bounds, stale identity,
mismatched digest, reset, and the manifest accepting a book with and without
refusal records) and `tests/test_d3d12_pipeline_worker_pool.cpp` (a synthetic
book entry that fails to lift writes one record, a second preload with the
same identity skips it and increments `refused_previously`, a changed identity
retries, and the reset clears the records).

### Device-lost compile failure attribution

Issue #838 makes the failure accounting device-lost aware. A pooled compile
carries a device-lost query, which the `d3d12_xs` shim fills with
`GetDeviceRemovedReason() != S_OK` for the device the compile runs on. The pool
asks it once, only after the compile fails
(`ClassifyPipelineCompileFailure`): an answered removal is a device-lost
failure and any other failure is a pipeline fault. A device-lost failure
records no strike, keeps the key out of the bad set and writes nothing to
`pipeline-faulted.txt`; the key is marked excluded for the rest of that run by
device loss only, so `Submit` and `CompileNow` refuse it until the run ends.
Because nothing was written under the current warm identity, the next run
retries the key once, and a genuine fault on that retry excludes it as today.
A pipeline fault marks only the key being compiled, so another compile in
flight stays clean. The pool names the paths in `PipelinePoolStats`:
`pipeline_faults` for failures charged to the pipeline, `device_lost_failures`
for failures attributed to a lost device, `device_lost_excluded` for the keys
marked excluded by device loss only, and `device_lost_skips` for the
submissions and caller compiles refused by that mark. The clean path never
asks the query and keeps its existing answer, and a run whose compiles are all
clean or all genuine faults reads and writes the faulted store as it did.

### Device-removed wait wake

Issue #839 makes the wait answer a device removal while the compile is still in
flight. `PipelineWorkerPool::Await` takes an optional device-removed predicate
(`PipelineDeviceRemovedPredicate`) and a poll interval (25 ms by default,
`kDefaultPipelineDevicePollMs`); while the call waits on an unfinished compile
it asks the predicate outside the pool's lock at most once per interval, never
past the wait bound and never when no thread is waiting. An answered removal
wakes every waiter parked on the pool at that moment with
`PipelineWait::kDeviceLost`, so a waiting key no longer sits out the compile
timeout while the device is gone. The shim's pooled graphics compile passes
`GetDeviceRemovedReason() != S_OK` for its device and answers the removal
reason on that status instead of compiling the state on a removed device. The
removal is not latched for later waits: an await that starts afterwards waits
on its own predicate. A clean compile that finishes first answers `kReady`
exactly as it did, a wait with no predicate is the single bounded wait it was,
and a key with no compile in flight polls nothing. `PipelinePoolStats` names
`removal_wakes` for awaits answered with the device-removed status and
`poll_iterations` for the predicate polls the wait path ran.
