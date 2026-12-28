# The D3D12.X to PC D3D12 translation layer

Scope: plan task N3 (`docs/tasks/core/N03-d3d12x-translation-layer.md` in the
plan repo, issue #32). Code: `include/blackwall/gpu/d3d12x_translate.h` and
`src/gpu/d3d12x_translate.cpp`. Evidence: `tests/test_d3d12x_translate.cpp`.

The console's graphics API is the PC one with four differences: how a device is
created, how a frame is presented, what a descriptor is, and how memory works.
This layer holds the translation for the first three. Memory belongs to the
XMem mapping (N4) and is out of scope here.

## 1. Two rules the layer is built on

**Roles, never positions.** A console method is named by what it does
(`CreateCommandQueue`, `Signal`, `PresentX`). The position it occupies in a
published table is derived at run time from the public declaration order of the
shared interfaces plus the anchor calls whose argument shapes cannot be
mistaken for a neighbour's (E2 section 3, steps M1 and M5). No slot number, byte
offset or structure size taken from a title binary appears in this layer, in its
test or in this page.

**Conclusions, not devices.** Every function here is a decision over plain
values. Nothing allocates a device, calls a driver or reads a title. That is
why the whole layer is testable on a machine with no GPU, and why the shim
stays the only place that issues D3D12 calls.

## 2. Role maps

`DeviceRole`, `QueueRole` and `DescriptorHeapRole` are ordered lists that follow
the interfaces' declaration order: `IUnknown`, then `ID3D12Object`, then each
numbered interface appending its members. The console's own methods are an
extension layer at the end of the list. The list order is the baseline
hypothesis of E2, not a measurement.

`ResolveDeviceRoles` and `ResolveQueueRoles` take the anchors a live probe
confirmed and place every role:

| Situation | What the map does |
|---|---|
| All anchors agree with the baseline distance between them | Every role gets a position; roles past the last anchor are marked unconfirmed |
| Two anchors disagree with the baseline distance | The findings name the two roles and both counts; the roles between them stay unresolved, because a console table that inserts a method inside a shared layer can only be settled by an anchor inside that layer |
| An anchor is reported for a role whose call shape is ambiguous | The anchor is refused, with a finding |
| The same anchor is reported twice | The second report is refused, with a finding |
| No anchor at all | Nothing is placed; every role is unresolved |
| The first anchor answers before the baseline leaves room for it | That anchor is placed; the roles in front of it are unresolved and nothing is derived from a negative offset |

Findings name roles and counts and never print a position, so a log line or an
issue comment can be pasted without carrying a value measured from a title.

The trailing segment is the honest weak spot: the roles after the last anchor
rest on the last confirmed offset. The map says so
(`trailing_segment_unconfirmed`), and each role is confirmed the first time it
is called, because the proxy knows which role it was reached as.

## 3. Device creation

| Console request (role) | Host decision |
|---|---|
| Debug flag in the process debug flags | The debug layer is enabled; the instrumented flag has no host equivalent and produces a note |
| The title asked for the software adapter | The software adapter is preferred for the device |
| The title did not | A hardware adapter is chosen first, and the software adapter stays as the last resort: a host without a usable adapter still has to boot |
| Feature level | `12_0`, then `11_0`. `12_1` is not requested: asking for it on a host without it fails the whole creation instead of the feature |
| Queue ring size, graphics and compute scratch sizes | Recorded and never applied. The host owns its ring and its scratch memory, and inventing an equivalent would put a console number into a host allocation |
| SDK version | Names which role baseline applies; zero means the unversioned baseline, and that is a note |

### The host runtime is named, not assumed

`src/gpu/d3d12_core_probe.cpp` fills `D3D12CoreCapabilities` when the backend
creates its device: the full path of the loaded `D3D12Core.dll`, the four parts
of its file version, whether the runner's own image announces an Agility SDK
runtime (`D3D12SDKVersion`/`D3D12SDKPath`, read back from the executable's
exports) and the device's answers to the four queries a Gen9 feature set needs -
`D3D12_FEATURE_SHADER_MODEL` (walked from 6.9 down, because the query answers
`E_INVALIDARG` for a level the device does not have), `RESOURCE_BINDING_TIER`,
`RAYTRACING_TIER` and `D3D12_FEATURE_D3D12_OPTIONS1`'s wave lanes.
`FormatD3D12CoreReport` prints it as one block at startup, and
`MissingD3D12Capabilities` names every miss with the required value and the one
found (SM 6.6, binding tier 3, DXR 1.1, a 32-lane wave) instead of the run
discovering them at the first call that needs one. `D3D12AdapterInfo` carries the
same shader model, binding tier and wave lanes, and
`LastProbedD3D12Capabilities()` hands the block to a shim or a test without
creating a second device.

An Agility SDK runtime is announced with `-DBLACKWALL_AGILITY_SDK_DIR=<dir>`
(pointing at a directory holding `D3D12Core.dll`), which compiles the two exports
into the runner (`src/gpu/d3d12_agility_exports.cpp`, version from
`-DBLACKWALL_AGILITY_SDK_VERSION`) and copies the runtime to `D3D12/` beside the
executable, the directory the exported path names. Without a directory nothing is
exported, the inbox runtime is used, and the report states "not announced" rather
than leaving the fallback implicit. `test_d3d12_core_probe` drives the naming,
every missing-capability reason, the formatted block and a live WARP probe.

## 4. Command queue

| Console call | Translation |
|---|---|
| `ExecuteCommandLists(count, lists)` | Forwarded unchanged |
| The console submission variant with words after the count and the array | Count and array are forwarded; the extra words are logged and not acted on, until a log shows the title depending on them (E3 section 4.2) |
| `Signal(fence, value)` | Forwarded; the fence identity and the value are the title's and are never renumbered |
| `SignalX(fence, value, flush)` | The documented signal, with the flush word carried, logged and not acted on: the host runtime does its own visibility work at submission |
| `Wait(fence, value)` | Forwarded, same identity and value |
| A signal or wait naming a fence the runner never handed out | Forwarded, and reported: dropping it would turn a shim defect into a stall |
| A submission with no lists | Dropped, with a diagnostic |

## 5. PresentX

The plane parameter block is read by role: the frame token, the resource count,
the resource array and, when the title sets one, the source rectangle. The
runner's swap chain is its own, flip model, and the presented resource is an
ordinary committed resource whose "present" state is bookkeeping (E3 section
6.2).

| Situation | Plan |
|---|---|
| No planes | `Release`: nothing is queued, and that is the teardown call, not an error |
| A plane with no resources | `Release` |
| Planes named without plane parameters | `Deferred`, with a diagnostic |
| The runner has no swap chain yet | `Deferred`: the frame is dropped and the loop keeps running |
| The presented resource is not in the present state | A transition is inserted around the copy, with a diagnostic |
| Same format, same size, no source rectangle | `Blit`: one copy, no shader |
| Different size or format, or a source rectangle | `BlitRegion`: the copy takes the source rectangle |
| An empty source rectangle | Treated as no rectangle, with a diagnostic |
| A swap chain that is not the flip model | A diagnostic; the copy is still valid |

The copy rides on the queue that presented, so it is ordered after that queue's
submissions. The present interval is one, which is the runner's approximation of
scanout.

## 6. Descriptors

The three strategies of the V3 proof of concept are selectable by name.
Selection follows V3's finding:

- Bind-time translation (strategy 2) is the base whenever the requested strategy
  cannot hold: address-space identity is not mapped yet, or the title writes
  descriptor memory directly and a mirror would never see it.
- VA identity (strategy 3) is used only when the title's address really is a
  host address. A handle still has to be resolved to its heap before a table
  bind.
- A host heap with a mirror (strategy 1) is used when the title does not write
  descriptor memory itself; the mirror is refreshed before every bind.

Heap plans follow E4 section 3: CBV, SRV and UAV share one view heap and one
increment, samplers live in a separate heap, and render target and depth views
are consumed by CPU handle, so they are never shader visible. The increment is
always queried from the device per heap type; this layer carries no descriptor
size.

Handle resolution covers the three documented cases: a known heap object (the
index is arithmetic on the measured console increment), a table the title built
by hand in its own memory, and an address the runner cannot account for, which
is a diagnostic and not a crash. An address inside a heap but off a descriptor
boundary is also a diagnostic: the translation does not round it to a guess.

Constant buffer views are rebuilt under the rules of E4 section 6.4: the title's
address never reaches the host, the size is clamped to the resource and rounded
down to the placement alignment, and a misaligned address is refused instead of
being left to the driver. A `LoudOnce` latch keeps a per-draw flood from hiding
the first sign of a translation gap.

## 7. Shaders

V1's output contract is a DXBC container whose `DXIL` part holds the program,
which is exactly what a `D3D12_SHADER_BYTECODE` carries. The integration
validates and forwards:

| Check | Reason |
|---|---|
| The blob is a DXBC container | The host accepts a container, not a program header |
| The container has a `DXIL` part | A container without one is not a translated program, and the diagnostic names the parts it did find |
| Raw LLVM bitcode is refused | A translator that skips the wrapper produces a blob the host cannot load, and that failure is easier to read here |
| The entry point is a plain name | Empty, whitespace-bearing or over-long entry names fail at pipeline creation |
| The DXIL version is present | A version of zero is a translator defect |
| Bindings split into a view group and a sampler group | The PC API takes at most one of each (E4 section 3.2) |

The container is then forwarded byte for byte. The layer does not rewrite the
program, and the host's own validation stays the authority.

### 7.1 Validation is offline (issue #356)

The runner used to load the system `dxil.dll` on its own path and let it refuse
our emitted modules at pipeline creation. Every emitter defect then became a
boot blocker, and each refusal class cost a boot to study. Validation is a batch
job now:

- `blackwall_dxil_batch --dir <dump-dir>` walks a boot dump's `*-lifted.bin`
  containers, validates them all in one pass and groups the refusals by the
  class the validator's message names - compare form (i351), flag mismatch,
  loop (#354) and mixed-use (#355), with invalid record, truncated, call failed
  and unavailable kept apart beside them - and writes the summary plus a capped
  set of examples per class (`<class>/<n>-<name>.bin` beside the validator's
  words). A boot under `BLACKWALL_DXIL_DUMP_DIR` writes those containers, so a
  run with no validator on its path still arms the batch.
- `truncated` is the class for a file that is not a whole container: the header
  claims more bytes, parts or part table than the file carries, which is what a
  dump write cut short leaves behind. `DxilContainerShapeError` refuses those
  before `dxil.dll` sees them, because its parser trusts the header's offsets
  and faults on a short buffer (measured: 32- and 40-byte prefixes of a
  1752-byte container took the whole tool down, exit 139). One such file no
  longer costs the batch's report.
- The runtime path - the cache-desc shader-binding path, the indirect clamp and
  BVH sanitize programs, and the VS-PS module repair - asks
  `blackwall::dxil::RuntimeDxilValidationEnabled()` first, which is **off**
  unless `BLACKWALL_DXIL_VALIDATE` names one of `on`/`1`/`true`/`yes`. A boot
  trace states which side it took, and `dxil_unvalidated` counts the modules the
  batch, not the runtime, has to judge.
- The runtime contract is the container hash `BuildDxbcContainer` already writes
  into the header. Measured on this host with
  `blackwall_dxil_batch --hash-contract`: the same compute container is accepted
  as written (`S_OK`) and refused with a wrong 16-byte header hash
  (`0x80070057`), so the runtime does check that hash and anything that edits a
  container must re-hash it (`ComputeDxbcHash`) before the host sees it - which
  the emitters and the repair already do by building through the container
  builder.

The offline path carries the judgement the runtime path used to:
`test_i356_offline_validation` proves the grouping, the capped examples and the
switch's default, and validates a module the lifter produced through the batch
while a corrupted one is accounted as unjudged rather than validated.

## 8. What is wired, what is only tested, and the switch

Everything below the shim is a decision over plain values, so none of it runs
unless `src/shims/d3d12_xs_shim.cpp` calls it. Only three call sites do, and
each is guarded by `BLACKWALL_D3D12X_TRANSLATE`, which is **off** unless a run
sets it to `1`. With the switch off the shim computes exactly what it computed
before this layer existed, which is what makes the change class B.

Behind the switch in `src/shims/d3d12_xs_shim.cpp`:

- device creation (`D3D12XboxCreateDevice`): the debug layer and the adapter
  preference come from the translation, and the console sizes are recorded;
- submission (`ExecuteCommandLists`): the console extra word is read by role
  and the translated submission is logged; the count and array forwarded are
  the same ones the unswitched path forwards;
- present (`PresentX`): the plane block is read by role instead of by raw word
  offsets, and the plan's diagnostics are logged when tracing is on. The copy
  itself is still the code that already ran, so the plan is consumed for its
diagnostics only.

Tested but not wired at all, because each needs a call site this layer does not
own:

- the fence registry (needs one lock-free identity table on the device's fence
  creation path, which is a hot path and its own review);
- the bindless tables (they are the root-signature remapping work, C2 in the
  readiness tracker). The console descriptor decoders this bullet used to name
  are now wired: `D3D12XboxWriteConsoleDescriptor` and
  `D3D12XboxWriteConsoleSampler` read the console's raw descriptor and write the
  host's view or sampler into a live heap (C1);
- the shader integration (needs the shim's pipeline creation to take the
  translator's container; V1 landed in plan PR 39, so what is missing is the
  wiring, not the translator).

## 9. What this change does not prove

- No host run, with or without the switch: no D3D12 device was created here, so
  the copy strategy, the present interval and the per-driver symptoms of a bad
  descriptor are unmeasured. The switch has never been turned on against a
  title, so its on-path is unproven as well as unreviewed by a driver.
- No A/B measurement. This layer is deliberately class B instead: the switch is
  off, so a run of `main` and a run of this branch with the switch off take the
  same path. The measurement against a control from `main` is owed by the
  change that first turns the switch on.
- V1 landed on 2026-12-05 (plan PR 39, issue #26), so a translator now fills
  the container this layer expects. What is added here is the integration side:
  what a pipeline accepts, and the failures a translator defect produces before
  the host sees the blob.
- The checks have not been run against the output of plan PR 39. Every container
  they saw was built by this repository's own helper in
  `tests/test_d3d12x_translate.cpp`, so what is proven is that a well-formed
  container of the expected shape is accepted and that malformed blobs are
  refused. Whether a real translation from V1 passes the same checks is
  unmeasured. Nothing yet feeds the shim's pipeline creation from the
  translator's output, which is the follow-up wiring tracked on plan issue #32.
- The mirror strategy assumes a refresh before every bind. Observing the title's
  own writes to descriptor memory is E4 open question 5 and is not solved here.
- No real console table was mapped. The resolution rules are exercised against
  synthetic anchor sets, including one that disagrees with the baseline.

## 10. Running the evidence

```
ctest --test-dir build -R test_d3d12x_translate --output-on-failure
```

The test needs no GPU and no host adapter: every case is a call into the
decisions described above.
## 11. The extended console slots

The console's device and command list carry methods the PC API has none for.
Each one is a decision in `src/gpu/d3d12x_translate.cpp` (section 7 of that
module) and a D3D12 call in `src/shims/d3d12_xs_shim.cpp`. All of them sit
behind the same kind of switch as the rest of this layer: with
`BLACKWALL_D3D12X_EXTENDED_SLOTS` unset, each slot is the `E_NOTIMPL` stub it
was before and no pipeline state keeps the description a derived state would be
rebuilt from.

| Console call | Translation |
|---|---|
| `CreateDerivedPipelineState` with no base | Refused: there is nothing to derive from |
| `CreateDerivedPipelineState` with no enabled override | The base object is handed back with a reference; no second state is made |
| `CreateDerivedPipelineState` with an enabled override | The base's description - kept when the base was built, with its own copy of each stage's bytecode - is rebuilt with the override applied |
| An override kind this build does not know | Reported and not applied: a made-up field would change the state the title asked for |
| The console's depth-acceleration hint | Carried, logged and not acted on: no PC pipeline state has a field for it |
| `CreatePipelineStateX` | The shared graphics description at the head of the console's block is built; the console state after it is reported and not applied |
| `AllocateUploadMemory` | A slice of a committed upload heap the runner maps once per 8 MiB slab: the plan decides alignment and rounding, a slab with no room is left behind, and the answer is the CPU pointer and the GPU address of the same bytes |
| `OMSetSampleMaskX` | The host keeps the output-merger mask in the pipeline state, so the mask is bound with a variant of the state the title selects, made on first use and kept per mask. A mask with every bit the target has set binds nothing; a state with no pixel shader, or a sample count outside one to thirty-two, drops the override and says so once |
| A rectangle or quad primitive list | Four vertices per primitive assemble the same coverage as a triangle strip, so the draw is issued with that topology: same vertices, no shader added, no vertex renumbered. A count that is not four vertices per rectangle, or a state that brings its own geometry shader, is refused and counted instead of drawn |
| `WriteValueImmediate` (`write32`/`write64`) | Recorded on the list and applied on the queue that submits it, after the title's own lists, as a copy from a staging buffer: that is the ordering the console's bottom-of-pipe write has. A 32-bit write of a wider value keeps its low word; an address the runner did not hand out is refused rather than guessed at |
| `WaitOnAddress` (`wait32`/`wait64`) | Ordered on the submitting queue as a queue wait on the fence the writing submission armed, so the GPU honours it before the first command of the lists and the CPU never stalls. A wait for a value no queued write armed can never complete and is dropped with a note |
| A GPU timestamp write | A timestamp is the GPU clock at that point of the pipe, which the host cannot write from a copy. It is counted and refused rather than filled in with a value that is not a clock |

The evidence is in two places. `tests/test_d3d12x_translate.cpp` checks every
rule above without a device, including the fences a wait is honoured against.
`tests/test_d3d12x_extended_slots.cpp` drives the guest COM path with the switch
on: a derived state that is the base object, a derived state that clears the
output-merger mask and covers nothing, the same mask set through
`OMSetSampleMaskX`, a four-vertex rectangle list that covers the quad it names,
`CreatePipelineStateX`, two slices of upload memory, and a `write64` on one
queue that a `wait64` on another queue orders behind, after which the second
queue's copy reads the value the first wrote.

What this does not prove: the console's own rectangle-list vertex order was not
measured on hardware, so the strip substitution is right for a four-vertex
closed quad and unmeasured for any other order; a timestamp write is refused
rather than emulated; and a bottom-of-pipe write lands at the end of the
submission that carried it, which is where the console's own bottom-of-pipe
command runs but not where a mid-list write would.

## F71: cross-dimension SRVs, console formats, the derived state and the upload debounce

Four rules decide before the host is asked, because a guess at its answer is
what a device removal is made of. All of them run only under
`BLACKWALL_D3D12X_FORMAT_PARITY` (off by default); the derived state runs under
the existing `BLACKWALL_D3D12X_EXTENDED_SLOTS`.

- **Cross-dimension SRVs** (`PlanSrvTranslation`, `src/gpu/d3d12x_translate.cpp`):
  a 3D resource viewed as 2D or 2DArray becomes the 3D view whose W span is the
  slices the 2D form named (clamped to the resource's depth, refused when the
  first slice is past it), a 2D resource viewed as 1D keeps its mip range in
  the 2D form, a buffer is only ever a buffer view, and a view whose shape the
  host cannot serve at all is refused rather than created. The one gap is said
  where it happens: the desktop 3D SRV names a mip range only, so the W span
  the plan computes has no descriptor field and the shader reads the whole W
  extent of the mip it named.
- **Console formats**: B5G6R5's fourth shader component is pinned to 1 (the
  desktop format has no alpha channel), a stencil plane slice is viewed as its
  X-typeless stencil format, and an R9G9B9E5 render target is created as the
  R11G11B10 stand-in on the committed and placed paths, with every SRV and RTV
  of it rewritten to name the stand-in - the two formats share no typeless
  family, so the cast the console wrote is one the host refuses.
- **The derived state** (`GraphicsPsoStore`, `CreateDerivedGraphicsPipelineStateX`,
  device slot 86): every graphics state the device builds retains a clone of
  its description bytes and its shader blobs (blobs deduplicated by content,
  descriptors by digest and byte comparison), so a derived state rebuilds from
  a description the title may already have freed. A call that overrides nothing
  but the console's depth-acceleration hint hands the base object back, and a
  base whose description was never retained is refused with the reason rather
  than guessed at.
- **The upload debounce** (`PlanTextureUploadTiming`):
  `BLACKWALL_TEXTURE_UPLOAD_DEBOUNCE_MS` (default 0, which uploads every flush
  as before) makes streamed piecewise writes wait before their texture uploads,
  while one interval of writes covering most of a texture's rows uploads at
  once as a CPU-written video frame. The dirty state is peeked, never consumed
  by a flush that decides to wait, and the detile itself runs as one parallel
  walk over disjoint staging ranges outside the placement mutex.

Verified in `test_d3d12x_translate` (the SRV rules including the buffer
refusal, the stencil planes, the stand-in, the debounce decision),
`test_d3d12x_pso_store` (retention, dedup, refusals, the derived plan) and
`test_d3d12x_extended_slots` (the X entry point through the guest COM path).
Not verified: a retail title's actual view and state mix (ADR 0003), and the
3D slice selection beyond the documented gap.

## Streamed buffer range pool (issue #685)

`StreamedBufferRangePool` (`include/blackwall/gpu/streamed_buffer_range_pool.h`,
`src/gpu/streamed_buffer_range_pool.cpp`) is a device-free core for the small
streamed buffers that would otherwise be backed one host resource each. The
pool owns no device and calls no host allocation API: slabs arrive and go back
through the `create_slab` and `destroy_slab` callbacks of
`StreamedBufferPoolConfig`, and the pool keeps each returned handle as given
(its resource must be non-null and its size at least `slab_size_bytes`).

Ranges are carved first-fit: `Allocate(size, alignment, out)` rounds the size
up to the alignment, splits the head and tail free extents when a hole is
larger, and fails closed on a zero size, a non-power-of-two alignment, an
alignment overflow, a request larger than a slab or slab exhaustion. A
`StreamedBufferRange` names its slab id, resource, `gpu_va = slab.gpu_va +
offset`, offset and rounded size. `Free` checks the slab id, the size and an
overflow-safe offset plus size against the slab handle size, refuses a double
free or a never-allocated range, and returns the bytes to the free list at once
when the completed fence has already reached `fence_value`; above it the range
is queued as retired. `RetireCompleted(completed_fence)` advances the fence and
returns every queued range to its slab, coalescing adjacent extents, and
`Stats()` reports slab, live, free, retired, allocation, reuse and failure
counts. All public methods are thread-safe under one lock, and the two slab
callbacks must not re-enter the pool.

The pool is class B and unwired: `src/shims/d3d12_xs_shim.cpp` has no call site
for it, no switch arms it and no default path changes, so no A/B measurement
applies. `tests/test_streamed_buffer_range_pool.cpp` (`cpu` label) covers
alignment, reuse, fence-deferred retirement, the overflow and exhaustion
refusals and teardown through the callbacks.

## Pipeline-cache fixed-function block (issue #831)

The console pipeline-cache record (device slot 57) carries the state the host
graphics pipeline description needs beyond the stage programs. Before issue
#831 the shim built every state with the same stand-ins: one render target in
`R8G8B8A8_UNORM`, a solid no-cull rasterizer with depth clipping, colour writes
on the first target, depth and stencil off, the default blend and a sample count
of one. Depth order, back faces, blending and multiple render targets therefore
rendered wrongly even when the state built.

The record's own fixed-function state rides one of the two lead blocks. A lead
block whose first word is the fixed-function tag decodes with
`DecodePipelineCacheFixedFunction` (`include/blackwall/gpu/shader_ir.h`,
`src/gpu/shader_ir.cpp`) and is applied over the documented defaults by
`ApplyCacheFixedFunctionState` (`src/shims/d3d12_xs_shim.cpp`). The structural
shape is checked first by `ValidatePipelineCacheFixedFunctionStructure`
(`src/gpu/structural_validators.cpp`) under the existing
`BLACKWALL_STRUCTURAL_POLICY` switch, with the container kind `cache-fx`, so a
`reject` policy refuses a malformed block before the decoder reads a field.
The layout is this tree's reading of the block, not a measurement of a title
binary.

### Word table

All words are little-endian 32-bit values. The block is 416 bytes (`0x1A0`),
bounded at 1024 bytes, and a block that carries a group must end at or past
that group's fixed end offset.

| Offset | Field | Meaning |
|---|---|---|
| `0x00` | tag | `0x46465742` (`BWFF`); a block without it is not a fixed-function block |
| `0x04` | size | the block's own byte length, equal to the length the record names |
| `0x08` | version | 1 |
| `0x0C` | group mask | bits 0..5 name the rasterizer, depth-stencil, blend, render-target, sample and topology groups; bits 6..31 are reserved and refused |
| `0x10` | `fill_mode` | `2` wireframe, `3` solid; default solid (`3`) |
| `0x14` | `cull_mode` | `1` none, `2` front, `3` back; default none (`1`) |
| `0x18` | `front_counter_clockwise` | boolean |
| `0x1C` | `depth_clip_enable` | boolean; default on |
| `0x20` | `multisample_enable` | boolean |
| `0x24` | `antialiased_line_enable` | boolean |
| `0x28` | `forced_sample_count` | `1`, `2`, `4`, `8` or `16` |
| `0x2C` | `conservative_raster` | boolean; on maps to `D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON` |
| `0x30` | `depth_enable` | boolean; default off |
| `0x34` | `depth_write_mask` | `1` all (zero is the absent word and keeps the default ZERO) |
| `0x38` | `depth_func` | comparison function `1..8`; fallback `ALWAYS` (`8`) when depth is enabled |
| `0x3C` | `stencil_enable` | boolean; default off |
| `0x40` | `stencil_read_mask` | `1..255`; default 0 |
| `0x44` | `stencil_write_mask` | `1..255`; default 0 |
| `0x48` | front stencil fail op | stencil op `1..8`; fallback `KEEP` (`1`) when stencil is enabled |
| `0x4C` | front stencil depth-fail op | stencil op |
| `0x50` | front stencil pass op | stencil op |
| `0x54` | front stencil func | comparison function `1..8`; fallback `ALWAYS` when stencil is enabled |
| `0x58` | back stencil fail op | stencil op |
| `0x5C` | back stencil depth-fail op | stencil op |
| `0x60` | back stencil pass op | stencil op |
| `0x64` | back stencil func | comparison function |
| `0x68` | `independent_blend_enable` | boolean; default off |
| `0x6C + i * 0x20` | blend target `i` (`0..7`) | `+0x00` blend enable, `+0x04` src blend, `+0x08` dest blend, `+0x0C` blend op, `+0x10` src blend alpha, `+0x14` dest blend alpha, `+0x18` blend op alpha, `+0x1C` render-target write mask |
| `0x16C` | `num_render_targets` | `1..8`; default 1 |
| `0x170 + i * 4` | render-target format `i` (`0..7`) | DXGI format `1..190`; default `R8G8B8A8_UNORM` (`28`) for target 0 |
| `0x190` | depth-stencil format | `20`, `40`, `45` or `55` (the four depth formats); default `DXGI_FORMAT_UNKNOWN` (no depth format) |
| `0x194` | `sample_count` | `1`, `2`, `4`, `8`, `16` or `32`; default 1 |
| `0x198` | `sample_quality` | must be zero; any stated word is refused and the default 0 stays |
| `0x19C` | `primitive_topology_type` | `1..4`; default triangle (`3`) |

### Validation, defaults and fallbacks

A word of zero is "not stated": the field keeps the default the shim already
set for it. A stated word is checked against the host's enum table. A valid word
replaces the default and counts as one decoded field. A refused word keeps the
default and counts as one defaulted field; it does not fail the block. When a
record states an enable and leaves a dependent word unstated or refused, the
decoder supplies the host-valid fallback so the state the host receives is one
it accepts: blend factors `ONE` and blend ops `ADD` for an enabled blend target,
depth function `ALWAYS` for an enabled depth test, stencil ops `KEEP` and
stencil functions `ALWAYS` for an enabled stencil test. A stated render-target
count above one whose target formats leave a slot unstated fills that slot with
`R8G8B8A8_UNORM` and counts it. All other blend factors, ops and functions stay
zero when their enable is not stated, which is the state before this issue.

A block that fails the header shape, tag, size word, version, reserved group
bits or group bounds returns `ShaderError` with a named reason and leaves the
decoded state cleared, so the record keeps every default. The shim logs one
capped trace line naming the record and the reason, dumps the refused block to
`BLACKWALL_CACHE_DUMP_DIR` with the role `refused-fixedfn` when that directory
is set, and still builds the state. A render-target format word is accepted
when it is a non-zero DXGI format in `1..190`; a word outside that range is
refused and the slot keeps its default. The depth-stencil slot accepts only the
four depth formats.

### Counters and harness probe

Per record the shim counts the fields the block decoded and the fields it
defaulted. The pipeline-cache record trace line carries the record totals as
`desc_decoded=` and `desc_defaulted=`, and the shim `[STATS]` line carries the
same cumulative totals as `cachedesc_decoded=` and `cachedesc_defaulted=`
(`src/shims/d3d12_xs_shim.cpp`). One capped trace line per decoded or refused
record names the record identity and the field counts. The synthetic harness
probe `BlackwallGetLastCacheDescFixedFunction`
(`include/blackwall/gpu/d3d12_xs_abi.h`) returns the fixed-function fields of
the last description the callback built plus the same record and field counts,
so a test can assert what reached the host description.

`tests/test_d3d12_xs_cache_decoder.cpp` covers the decoder device-free (all six
groups, depth test, stencil, cull, fill, blend factors, two render-target
formats, sample count and topology; refused enum words and the host-valid
fallbacks; zeroed and garbage blocks; each validator rule) and live on WARP (a
record whose fixed-function block states those fields builds a state whose
captured description carries them; a zeroed block and a tag block with a bad
size word still build with the defaults and increment the defaulted counter; the
existing record shapes still build and the lifted stage programs still pass
`dxil.dll`).

Not verified: the block layout is this tree's reading, not measured from a
title binary; no retail title was run; the decoder does not know a host's
per-format multisample quality levels, so a non-zero quality word is always
refused to the standard zero; and a render-target format the host refuses at
state creation still fails that record's state creation rather than retrying
with defaults.

## Depth-only graphics pipeline state (issue #832)

A graphics pipeline state with no pixel shader is the standard depth-only
shape, and both title-facing creation paths now accept it.

- **Pipeline-cache description path** (`CreatePipelineStateCacheDescBody`, slot
  57): only a null vertex stage is refused, with the named reason `no usable
  vertex stage (vs=0 ps=1)` (or `ps=0` when both are absent), `E_INVALIDARG`,
  the refused-record dump and the existing refused counter. A record with a
  vertex stage and no pixel stage translates the vertex stage alone, leaves
  the pixel stage empty, names no render target (`NumRenderTargets` 0) and lets
  the host build the depth-only state. A successful vertex-only record moves
  the depth-only counter instead of the refused counter, and the periodic
  `pipeline-cache records:` stats line carries `depth_only=<n>` beside `seen`,
  `created` and `refused`. `BlackwallGetPipelineCacheDescStats` and
  `BlackwallResetPipelineCacheDescStats` (`include/blackwall/gpu/d3d12_xs_abi.h`)
  expose the counters for the tests.
- **Handle path** (`D3D12XboxCreateGraphicsPipelineState`): a missing pixel
  module skips the pixel-stage lift and the vertex-to-pixel linkage repair,
  keeps the pixel stage empty and builds the state with zero render targets;
  a missing vertex stage still answers `-1`. A state that carries both stages
  runs the pixel lift, the linkage repair, the cache keys and the library entry
  exactly as before. **Pipeline book:** `RecordGraphicsPipelineInBook` records
  an absent stage with digest `0` and an empty blob name and writes no file, so
  a depth-only state carries `"ps":"0000000000000000"` and an empty `ps_blob`
  instead of a phantom hash or a zero-byte blob; the in-run preload and the
  offline warm-up translate the vertex stage alone and mark no key bad.
  Two-stage records keep both digests and both blob files unchanged.

No environment switch is added. The cache-desc path's vertex stage is lifted
and its emitted DXIL is validated by `dxil.dll` in
`tests/test_d3d12_xs_cache_decoder.cpp`; the handle path is exercised in
`tests/test_d3d12_xs_abi.cpp` and the counter export in both. No retail title
was run, so the evidence is the synthetic records and the WARP device.

## Copy shape compatibility (issue #944)

Both console copy entry points (`CmdListCopyResource` and
`CmdListCopyTextureRegion`) used to forward whatever two resources they were
handed to the host, and the host answers an unlike copy by refusing it or
removing the device. `PlanCopyCompatibility` in
`include/blackwall/gpu/d3d12x_translate.h` and `src/gpu/d3d12x_translate.cpp`
is the device-free decision both entry points now consult before they record a
copy:

- **Same dimension.** A whole-resource copy and both texture sides of a region
  copy must name the same resource dimension. A placed footprint states texture
  data over a buffer, so it takes the other side's dimension. A raw buffer
  against a texture is refused with a named reason (`buffer-to-texture-copy`
  when the source is the buffer, `texture-to-buffer-copy` when the destination
  is).
- **Equal extents, or a region clipped inside both.** A whole-resource copy
  refuses unequal extents (`extent-mismatch`). A region copy whose source box,
  destination origin or remaining destination extent is larger than either side
  is clipped to the intersection of both resources and counted as clipped; a
  region with no intersection is refused (`empty-region`).
- **Compatible format families.** The typeless, typed, sRGB and depth forms of
  one layout are one family, and each block-compressed family (BC1 to BC7) is
  its own. A block-compressed format against an uncompressed one is refused with
  `bc-vs-uncompressed`; two different uncompressed or block-compressed families
  are refused with `format-family-mismatch`.
- **Equal sample count.** A sample-count difference is refused with
  `sample-count-mismatch`.
- **Mip and array bounds.** A texture subresource index must name a mip and an
  array slice the resource has; an out-of-range index is refused with
  `subresource-out-of-range`.

A compatible copy records exactly as before, a clipped region copy records the
clipped box and origin, and a refused copy records nothing: it never reaches the
host `CopyResource` or `CopyTextureRegion` call, is logged once per reason with
`[Blackwall][d3d12_xs] copy refused: entry=<entry> reason=<name>`, and moves the
refused counter. The check is the class B switch `BLACKWALL_D3D12X_COPY_COMPAT`,
on by default: exact `0` restores the unchecked forwarding, and any other value
or unset keeps the check on. `D3D12XboxGetCopyCompatStats` reports `Accepted`,
`Clipped`, `Refused` and `LastRefusalReason`, and `D3D12XboxResetCopyCompatStats`
clears the counts.

`tests/test_d3d12x_translate.cpp` covers the plan device-free (matching copies,
clipped and empty region copies, unequal sample count, out-of-range mip and
array indices, block-compressed against uncompressed, buffer against texture,
unequal extents, typeless and typed family compatibility).
`tests/test_d3d12_xs_abi.cpp` drives the guest COM list on WARP: a matching copy
is read back, a clipped region copy is counted, an unequal-sample-count copy, an
out-of-range subresource copy, a block-compressed against uncompressed copy and
a buffer-to-texture copy are each refused with their named reason and counted
without reaching the host, and the device reports `S_OK` and still completes a
following valid copy and readback afterwards.

Not verified: no retail title was run; the format-family table is this tree's
reading of the desktop DXGI formats; and the host call the refused copy never
made is the one that removes a device, so the WARP run's survival is the
synthetic evidence for that refusal.

## Resolve validation (issue #928)

Both console resolve entry points (`CmdListResolveSubresource` and
`CmdListResolveSubresourceRegion`) used to forward whatever pair of textures and
subresources they were handed to the host. `PlanResolveValidation` in
`include/blackwall/gpu/d3d12x_translate.h` and `src/gpu/d3d12x_translate.cpp`
is the device-free decision both entry points now consult before they record a
resolve:

- **Both textures are 2D.** A 1D, 3D or buffer resource is refused with
  `not-2d-texture`.
- **Multisampled source, single-sampled destination.** A source with a sample
  count of one or less is refused with `single-sample-source`, and a destination
  whose sample count is not one is refused with `dest-sample-count`.
- **Subresource bounds.** Each side's subresource index must name a mip and an
  array slice the texture has; an out-of-range index is refused with
  `subresource-out-of-range`.
- **Rectangle inside the selected mip.** The source rectangle, or the whole
  selected source mip when no rectangle is named, must lie inside the selected
  source mip's extent and be non-empty; a rectangle reaching outside it is
  refused with `mip-extent-outside-rect`.
- **Matching pair records whole.** When both sides share their base extents,
  array size and selected mip, the resolve records whole, and the region
  entry point keeps the rectangle it named.
- **Unlike pair records a bounded region.** An unlike base extent, array size or
  mip selection records the region bounded by both selected mips: the
  intersection of the requested rectangle (or the full source mip) with the
  smaller selected mip extent.

A matching or bounded region resolve records as before, an unlike pair through
`CmdListResolveSubresource` is recorded through
`ID3D12GraphicsCommandList1::ResolveSubresourceRegion` with the bounded rectangle
and average mode, and a refused resolve returns before the host resolve and
before the shadow bookkeeping: it is logged once per reason with
`[Blackwall][d3d12_xs] resolve refused: entry=<entry> reason=<name>` and moves
the `resolve_refused=` counter on the shim `[STATS]` line beside
`resolve_region=`. The check is the class B switch
`BLACKWALL_D3D12X_RESOLVE_VALIDATION`, on by default: exact `0` restores the
unchecked forwarding, and any other value or unset keeps the check on.

`tests/test_d3d12x_translate.cpp` covers the plan device-free (a matching pair
whole and with a rectangle, unlike base extent, array size and mip selection
falling back to the bounded region, a rectangle clipped to it, and each refusal:
3D texture, single-sample source, non-single-sampled destination, out-of-range
subresource on both sides and a rectangle outside the mip).
`tests/test_d3d12_xs_abi.cpp` drives the guest COM list on WARP: a matching
multisampled resolve is read back pixel for pixel, an unlike base extent is
recorded as the bounded region, each refused case is skipped before the host
call, and the same WARP device still reports `S_OK` and resolves a following
valid pair afterwards.

Not verified: no retail title was run; the switch-off path is the old forwarding
and is not driven by a live test; and the WARP device staying alive is the
synthetic evidence that a refused resolve no longer reaches the host.

## Cache-desc record call ceiling (issue #1225)

The COM cache-record path already had a created-state ceiling
(`BLACKWALL_PIPELINE_CREATED_CEILING`), which bounds unique admitted states. The
removal window tracked record calls instead (about 8755 against about 512
unique states), so a second, separate switch bounds the calls themselves:
`BLACKWALL_PIPELINE_RECORD_CALL_CEILING` (`kPsoRecordCallCeilingEnvVar` in
`include/blackwall/gpu/pipeline_pool.h`) is a plain positive decimal, capped at
10000000, read per call. Unset, empty, zero, non-decimal or padded text leaves
the ceiling off and the record path unchanged.

`ComPsoCacheRecord::Admit` (`src/gpu/pipeline_pool.cpp`) counts every cache-desc
record call it answers, reuse hits and creations alike, in `record_calls`. A
reuse hit is still answered from the held proxy at the ceiling. A new record is
refused before any shader block is translated when the non-zero record call
ceiling is reached, the refusal is counted in `record_ceiling_refused`, and
`CreatePipelineStateCacheDescBody` (`src/shims/d3d12_xs_shim.cpp`) returns the
named result code `E_OUTOFMEMORY` before translation and before any proxy or
kept description is allocated. The shim logs one
`[Blackwall][pipeline] record_ceiling armed ceiling=N` line and one bounded
`[Blackwall][pipeline] record_ceiling_exhausted ceiling=N records=M refused=K
result=0x<hex>` line naming the first refusal.

`D3D12XBOX_PIPELINE_CACHE_DESC_STATS` (`include/blackwall/gpu/d3d12_xs_abi.h`)
exposes the record call count and the record ceiling refusals as
`ComRecordCalls` and `ComRecordCeilingRefused`, beside the existing
`ComCreated`, `ComReused`, `ComSwept`, `ComCeilingRefused` and `ComResident`
fields. `tests/test_com_cache_record_residency.cpp` and
`tests/test_d3d12_pipeline_worker_pool.cpp` drive the device-free record
sequence past the ceiling and check that a reuse hit is still answered, and
`tests/test_d3d12_xs_abi.cpp` checks the statistics fields reset to zero.

## Handle-path graphics PSO key over the fixed-function state (issue #1198)

The handle creation path (`D3D12XboxCreateGraphicsPipelineState`) named its
in-memory cache entry and its disk blob by the two translated shader hashes,
the root signature handle, the colour format and the sample count alone, so two
states with the same shaders and target layout but a different blend,
rasterizer or depth-stencil state collided and the second creation was handed
the first state's host PSO.

`D3D12XBOX_GRAPHICS_PSO_DESC` (`include/blackwall/gpu/d3d12_xs_abi.h`) gains an
appended `D3D12XBOX_GRAPHICS_FIXED_FUNCTION_DESC FixedFunction` member holding
the complete fixed-function state: sample mask, depth-stencil format, blend
enable and factors, write mask, fill and cull mode, the rasterizer flags, depth
enable, write mask and function, stencil enable and operations, and the
independent-blend flag. A zero-initialised member keeps the safe defaults the
handle path used before the structure existed (solid fill, no culling, depth
clip on, depth test and stencil off, blending off, full write mask, all-ones
sample mask, no depth format), so an existing zero-initialised description
builds the same state it did before. `PrimitiveTopology` now selects the
`D3D12_PRIMITIVE_TOPOLOGY_TYPE` the state is built with; zero and the triangle
word keep the triangle default.

`blackwall::gpu::HandleGraphicsFixedFunctionKey` and
`HandleGraphicsFixedFunctionDigest` (`include/blackwall/gpu/pipeline_pool.h`,
`src/gpu/pipeline_pool.cpp`) fold that shape in a fixed order, using the same
blend, rasterizer and depth-stencil block digests the pipeline book records.
`HandleGraphicsPsoKey` mixes the fixed-function digest with both translated
shader hashes, the colour format, the sample count and the root signature blob
digest. The handle path and the COM path call the same key function, so both
surfaces name the same state by the same manifest key. Both `dev.pso_cache` and
the per-state blob store in the handle path are keyed by that digest, and the
pipeline book and library entry follow it.

`BlackwallGetPipelineStateKeys` (`include/blackwall/gpu/d3d12_xs_abi.h`, a
synthetic test probe, not retail Xbox ABI) returns a state's `StateKey`, the
`FixedFunctionKey` alone and the pre-#1198 `LegacyKey`, which is kept as a
diagnostic field on the state entry so a run can still name the state an older
report named.

`tests/test_d3d12_pso_key.cpp` checks the digest and the combined key device
free (every fixed-function field changes the digest, an unused render-target
slot does not, and every shader, root signature and fixed-function input changes
the key) and live on WARP: two states with the same shaders and a different
blend or cull answer distinct keys and distinct host states, a truly identical
state still hits the cache once, the blob store leaves one file per new key and
a second device answers the state from its blob.
