# D3D12.X → Vulkan Command Bridge and COM-Boundary Frame Capture/Replay

Issue `#90` (F12) asks for two things that only make sense together: the whole
command list of a recorded console frame translated onto Vulkan, and a way to
record such a frame at the D3D12.X COM boundary and replay it offline.

| Piece | Where | What it is |
| :--- | :--- | :--- |
| The command bridge | `include/blackwall/gpu/vulkan_bridge.h`, `src/gpu/vulkan_bridge.cpp` | A recorded frame becomes the list of Vulkan commands it is. Pure, no device. |
| The recorder | `include/blackwall/gpu/frame_capture.h`, `src/gpu/frame_capture.cpp` | One record per boundary call, plus the resource and pipeline snapshots the frame names, written as text. |
| The replayer | `include/blackwall/gpu/frame_replay.h`, `src/gpu/frame_replay.cpp` | A reference interpreter that runs a capture on the CPU: framebuffer, hashes, per-command cost, one texel's history, a shader hot-swap A/B. |
| The tool | `src/bench/frame_replay_main.cpp` → `blackwall_frame_capture` | Record, write, read, replay and report, from a command line. |
| The device path | `VulkanBackend::RecordTranslatedFrame` in `src/gpu/vulkan_backend.cpp` | The same translated list, recorded on a real `VkCommandBuffer`. |

`vulkan_translate.h` translates one piece of console state (a barrier, a
descriptor kind, a swap chain) at a time. This layer is its whole-list
counterpart, and it keeps the same rule: nothing below needs a device, so a
translation can be checked without a GPU and a capture can be replayed on a CI
runner that has none.

## 1. What a translated frame contains

`bridge::TranslateFrame(frame, features)` walks the capture's calls in order and
emits one `bridge::Command` per Vulkan call the frame becomes.

| Console call | Vulkan command | Notes |
| :--- | :--- | :--- |
| `SetPipelineState` | `BindPipeline` | By the capture's pipeline id. A pipeline the capture does not carry is a finding, not a silent bind of whatever was selected before. |
| `SetGraphicsRootDescriptorTable` | `BindDescriptorSet` | Set 0, binding = the root parameter, `descriptor_count` slots from `descriptor_base`. The console's bindless heap is one array binding per root parameter. |
| `SetGraphicsRoot32BitConstants` | `PushConstants` | Root constants become a push constant range visible to the vertex and fragment stages, because Vulkan has no per-stage constant bank. |
| `ResourceBarrier` (enhanced) | `PipelineBarrier` | The console names a scope on each side instead of one state; §2 maps it. |
| `DrawIndexedInstanced` | `DrawIndexed` | |
| `Dispatch` | `Dispatch` | |
| `ExecuteIndirect` | `DispatchIndirect`, `DrawIndexedIndirect`, `DrawIndirect` | The argument buffer and the stride are the capture's. |
| `DispatchMesh` | `DrawMeshTasks` | Needs `VK_EXT_mesh_shader`; without it the call is refused, never dropped silently. |
| `CopyBufferRegion` | `CopyBuffer` | |
| `SetMarker` | — (a label) | Kept beside the commands and used to name a timing window. |

Bundles need no entry of their own: a bundle's calls are recorded at the COM
boundary in the order they ran, so the bridge sees a flat list. That is what
`ExecuteBundle` means once the recording happens at the call boundary rather
than at the object boundary, and it is why a capture has no bundle record.

### Feature gating

`bridge::Features` says what the target device has (`bindless_descriptor_indexing`,
`enhanced_barriers`, `indirect_draw`, `mesh_shader`). A call that needs a
missing feature is left out of the list **and** named in
`Translation::unsupported` with the feature it needs, and
`Translation::complete` goes false. That is the whole point of the gate: a
caller can refuse the frame instead of recording half of one.
`VulkanBackend::RecordTranslatedFrame` does exactly that — an incomplete
translation is a `Status` error that names the first call it could not take.

## 2. The pieces, and one defect the bridge found

* **Bindless descriptor set 0.** `TranslateDescriptorTable(call)` answers the
  array binding a root table becomes: the binding, the descriptor count, the
  `VkDescriptorType` the console's descriptor kind maps to, and the three
  stages a console table is readable from. The runs are written whole with
  `VulkanBackend::WriteDescriptorBufferRange`, which is the array form of a
  descriptor write.
* **Push constants.** `Command::constant_offset` and `constant_bytes`, with the
  stage mask the range is declared for.
* **Enhanced barriers.** A console barrier names `sync_before`/`sync_after` and
  `access_before`/`access_after`, not the single state the plain
  `TranslateTransition` is built from. `TranslateBarrierSync` and
  `TranslateBarrierAccess` map each; an image barrier also carries the layouts
  its resource states name.
* **Indirect commands.** The console's `ExecuteIndirect` carries a maximum
  command count and an argument stride, which are exactly `drawCount` and
  `stride`. `VulkanBackend` gained `CmdDispatchIndirect`,
  `CmdDrawIndirect` and `CmdDrawIndexedIndirect` for them.
* **Mesh shading.** `VK_EXT_mesh_shader` adds `VK_SHADER_STAGE_TASK_BIT_EXT` and
  `VK_SHADER_STAGE_MESH_BIT_EXT` (`0x40` and `0x80`) and the two pipeline
  stages of the same names; a `DispatchMesh` becomes `vkCmdDrawMeshTasksEXT`.
  An *indirect* mesh dispatch is reported as unsupported rather than mapped
  onto something else — the backend does not emit it yet.

The defect: `vulkan_translate.h`'s `VkPipelineStageFlagBits` set was written one
bit low from the vertex stage down, because the draw-indirect and vertex-input
bits were left out of the sequence. A vertex-shader scope was `0x4` (the
specification's vertex *input*) and a fragment scope was `0x40` (the
specification's geometry stage), so every barrier the runner recorded for
`test_vulkan_backend` ordered the wrong stages. The values are now the
published ones, the two stages the list was missing are there, and
`kPipelineStageColorAttachmentOutputBit` has its own name instead of sharing a
value with the draw-indirect bit. The same pass left the two mesh stages of
`VK_EXT_mesh_shader` holding the *shader*-stage values of the same names
(`0x40` and `0x80`), so a mesh scope ordered the geometry and fragment stages;
they are `0x00080000` and `0x00100000` now, and `test_vulkan_bridge` checks
them against those numbers instead of reading the constants back.

## 3. The capture format

A capture is text, one record per line, no binary and no game data. Every name
outside `[A-Za-z0-9._-:/]` is percent-encoded, so a marker with spaces or quotes
still writes one line and reads back exactly. Digests are printed with their
`0x` prefix so a sixteen-digit value that starts with a zero cannot read back as
octal.

```
blackwall-capture 1
frame name=synthetic-title-frame width=16 height=16 clear=0.0500000007,0.100000001,0.200000003,1
pipeline id=1 vs=0x0000000000000000 ps=0x0000000000000000 cs=0x61a3c5e7092b4d8f mesh=0 topo=0 blend=0 stride=0 pc=4
resource id=1 kind=VertexBuffer size=84 name=vs-triangle
resource-data id=1 hex=000080bf000080bf0000803e0000803f...
call seq=0 kind=SetMarker marker=frame-start
call seq=1 kind=SetPipelineState pipeline=1
call seq=4 kind=ResourceBarrier res=5 sb=Copy sa=Compute ab=CopyDest aa=UnorderedAccess before=CopyDest after=UnorderedAccess image=0
call seq=5 kind=ExecuteIndirect indirect=Dispatch arg=3 offset=0 max=1 stride=12
call seq=15 kind=ExecuteIndirect indirect=DrawIndexed arg=4 offset=0 max=1 stride=20
call seq=18 kind=DispatchMesh gx=1 gy=1 gz=1
```

`ReadCapture` refuses rather than guesses: a wrong version, an unknown line, a
call out of sequence, a second frame line, resource data for a resource that was
not declared, and a resource whose data lines do not add up to its declared size
are all errors. A truncated file is not replayed with the missing half zeroed.

`SyntheticTitleFrame()` is the reference frame the tests use: a bindless table,
an enhanced barrier, an indirect dispatch, an indirect indexed draw, a copy and
a mesh dispatch, over seven resource snapshots and three pipelines. It carries
no game data.

### The live capture at the D3D12.X shim boundary (issue #628)

The shim records a live title's frame into the same text format behind the class B
switch `BLACKWALL_CAPTURE_FRAMES=N` and `BLACKWALL_CAPTURE_PATH` (off by default,
see [`ENV_SWITCHES.md`](ENV_SWITCHES.md)). `LiveFrameCapture`
(`include/blackwall/gpu/live_frame_capture.h`, `src/gpu/live_frame_capture.cpp`)
mirrors the command-list boundary calls of the shim into a `capture::Recorder` for
the first N command-list submissions: a frame opens on the first recorded call
after the viewport states its size and the clear states its colour, and closes at
the queue's `ExecuteCommandLists`. Frame 1 writes to the path and frame N to the
same path with `.N` appended; each written frame prints one summary line
`[Blackwall][capture] live frame capture: frames=N records=N bytes=N capped=N path=...`.
`DrawIndexedInstanced` snapshots the first bound vertex and index buffers up to
8192 bytes each, and only the buffers a recorded call reads are copied, so a
capture stays text and carries no binary game data. `SetPipelineState` names a
pipeline snapshot whose shader digests are FNV-1a over the bytecode the title
supplied, pinned when the state is created while the switch is armed. A frame is
bounded by a 1 MiB text cap: when it is reached the rest of that frame is dropped
and the file ends with the named comment line
`# capture-capped reason=byte-cap cap=N dropped=N`, which `ReadCapture` accepts and
skips. With the switch off every hook is one disabled check and the shim path is
unchanged.

## 4. The replay model

`replay::Replay(frame, features)` translates the frame and then runs the
translated list through a reference interpreter on the CPU. The interpreter is
deliberately small and is documented in `src/gpu/frame_replay.cpp`:

* a vertex is seven `float32` — clip-space `x, y, z, w` then the colour the
  fragment stage starts from — and an index is a `uint32`;
* triangles are rasterised with the top-left rule over the capture's target,
  depth tested less-or-equal against a depth buffer that starts at 1.0;
* the stage variants are selected by the shader digest the capture recorded,
  modulo the number of variants the model has: the vertex stage can leave the
  positions alone, mirror them or shrink them; the fragment stage can pass the
  interpolated colour through, invert it or take its luminance; the compute
  kernel's multiplier is `3 + digest % 3` with a constant `+ 7` addend;
* a dispatch runs the kernel over each storage buffer the frame carries;
* a mesh dispatch covers the whole target at depth 0.5, so a graphics draw that
  already wrote a nearer depth keeps its texels.

This is a divergence detector for the command stream, not a rasteriser that
pretends to be the console. A pixel it writes means "the stream reached this
draw with this state", which is what a pixel-history comparison and a shader
hot-swap A/B need. What the interpreter produces:

* `framebuffer` (RGBA8, packed `0xAABBGGRR`), `framebuffer_hash`, `storage_hash`
  over every buffer the frame carries, in the frame's order;
* `timings`: one entry per command, with the wall time around its
  interpretation on this host and the texels it wrote. The wall time compares a
  frame's commands with each other; it is not a figure for the console;
* `unsupported` and `complete`, straight from the translation;
* `PixelHistory(frame, x, y)`: the texels a call covered, whether it passed the
  depth test, and the colour before and after it;
* `CompareShaderSwap(frame, stage, digest)`: the frame replayed with one stage's
  digest replaced on every pipeline that has one, and the number of texels that
  changed. A swap into the same variant class replays identically and the diff
  says `identical` instead of inventing a difference.

## 5. The tool

```
blackwall_frame_capture --synthetic --write frame.capture
blackwall_frame_capture --capture frame.capture --timings --pixel 2,8 \
    --swap-stage pixel --swap-digest 0x11 --json report.json
```

```
framebuffer eb586f3b12ec50bb storage 5282bf1629c3ce47 draws 2 dispatches 1 complete yes
replay: 15 commands in 9.0 us
  seq 15  DrawIndexedIndirect       4.5 us      64 texels
  seq 18  DrawMeshTasks             3.6 us     192 texels
pixel (2,8): 2 events
  seq 15  graphics-begin  pipeline 2  covered 1 depth 1 ff331a0d -> ff87afc7
  seq 18  graphics-done   pipeline 3  covered 1 depth 0 ff87afc7 -> ff87afc7
swap pixel -> 0000000000000011: differs (64 texels differ, first 16)
```

`--no-mesh`, `--no-indirect` and `--no-bindless` replay against a device that
lacks each feature, which is how the unsupported report is inspected without a
Linux host.

## 6. What is checked, and where

| Test | What it proves |
| :--- | :--- |
| `tests/test_vulkan_bridge.cpp` | The translation value by value: every barrier scope and access, the descriptor table shape, the op inventory of the reference frame, the feature gates and the missing-object findings. Then the **same translated list on the host's own device**: a four-slot bindless array table created and written through the range write, an enhanced barrier recorded with the bridge's own stage and access masks, an indirect dispatch (`vkCmdDispatchIndirect`) whose 256 results are read back and checked element by element, and a dynamic-rendering graphic pass whose 128 covered texels are checked. Skips when the host has no Vulkan device. |
| `tests/test_frame_capture.cpp` | A recorded frame writes, reads back and writes again byte for byte; the reader refuses a broken file of each kind; a replay is deterministic (same hash twice, and again after a write/read round trip); the frame is not its clear colour; a dispatch and a copy each change the buffer hash; a shader swap differs across variant classes and is identical within one; a texel's history names the draws that reached it. |
| `tests/test_live_frame_capture.cpp` | The live capture: the byte cap, the per-resource cap, the frame limit and the switch off on the capture itself, then a synthetic title on WARP drawing two indexed triangles through the guest COM path with DXBC shaders. With the switch unset the submission writes no file; armed it writes one that `ReadCapture` accepts and `Replay` matches a reference frame built from the same calls on framebuffer and storage hash. |

Both run in `ctest`, and both are warning-clean at `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`.

## 7. Honest limits

* The replay is a reference interpreter, **not** a Vulkan replay: it does not
  submit a capture to a device. What it reproduces is the command stream's
  effect under a documented model. Comparing a capture against real hardware
  output is not something this tool does.
* `VulkanBackend` records buffer barriers, indirect dispatches and draws,
  bindless descriptor ranges and push constants. `RecordTranslatedFrame`
  records `kDrawMeshTasks` as `vkCmdDrawMeshTasksEXT` when the device enables
  `VK_EXT_mesh_shader` (`src/gpu/vulkan_backend.cpp`), and refuses that command
  by name when the extension or entry point is unavailable. A `kPipelineBarrier`
  with `command.image` set records the image barrier when the frame carries the
  texture and orders the two sides with a global memory barrier when it does
  not (issue #1019).
* The reference model draws from the frame's first vertex buffer and first index
  buffer, because a capture record does not carry the bind calls: the binding is
  part of the frame's resource set, not a record of its own.
* A dispatch's kernel runs over each storage buffer the frame carries; the
  capture does not carry the shader's own view of which buffer it writes, so the
  model states one rule instead of pretending to know.
* The render-pipeline variant of a swapped shader is the digest's variant class,
  so a swap that lands in the same class is invisible. That is stated in the
  diff's own result (`identical`) rather than being a surprise.
* A live capture frame is one command-list submission, not one present: a title
  that submits several lists between two presents gets one capture frame per
  submission.
* A live pipeline snapshot is pinned when the state is created while the switch
  is armed, so a state created before arming records zero digests and the replay
  selects variant 0 for it. A descriptor table record carries the root parameter
  and the base with count 0 and kind None, because the table's range and kind
  live in the root signature, which is not read. Resource snapshots cover the
  first bound vertex and index buffers, read as 32-bit indices; a buffer the shim
  holds no shadow for and cannot map records no bytes.

## 8. The synthetic golden frame corpus (issue #854)

A render regression can keep a command-stream hash valid and still corrupt
pixels through a wrong swizzle, a broken clear, a missing resolve or a format
parity change. The golden corpus turns one look at the frame into a repeatable
check with no title data. Everything in it is generated from the repository's
own synthetic shaders.

| Piece | Where | What it is |
| :--- | :--- | :--- |
| The manifest | `tests/fixtures/golden/manifest.txt` | One `image` line per fixture with its dimensions, FNV-1a 64 hash, tolerance or exact rule, optional `maxval`, optional `adapter` and recorded reason. |
| The fixtures | `tests/fixtures/golden/clear-textured-raster.ppm`, `compute-readback.ppm`, `srgb-linear-clear.ppm`, `msaa4-resolve.ppm`, `hdr10-pq-readback.ppm` | Text PPM (P3) frames, four RGB8 and one RGB16 (maxval 65535); no binary data and no title frame. |
| The comparator | `tools/frame_diff.py` | Standard-library pixel comparator: 8-bit and 16-bit PPM read, FNV-1a hash, tolerance and exact rules, manifest verification. |
| The CTest target | `test_golden_frame_corpus` (`tests/test_golden_frame_corpus.cpp`) | Renders the scenes on the default software-raster (WARP) adapter through the `d3d12_xs` synthetic device, compares each against the manifest and fixtures, reports `adapter=discrete` entries through `ReportSkippedPart` on WARP, and returns the skip line with exit code 77 on a host with no D3D12 adapter. |

### The scenes

| Id | Size | Rule | Adapter | Scene |
| :--- | :--- | :--- | :--- | :--- |
| `clear-textured-raster` | 64x64 | tolerance (`max_channel_delta=4`, `max_differing_fraction=0.02`) | any | The synthetic device clears the target to its fixed clear colour and rasterises a triangle whose pixel shader draws a procedural checker and gradient (no texture resource, no title data). |
| `compute-readback` | 16x16 | exact hash | any | A compute dispatch writes a deterministic RGBA8 gradient through a UAV; the synthetic device copies it to a readback heap and the CPU reads the bytes back. The image is the RGB lanes of those bytes. |
| `srgb-linear-clear` | 32x32 | tolerance (`max_channel_delta=2`, `max_differing_fraction=0.05`) | any | A linear clear and a linear pixel shader gradient written to an `R8G8B8A8_UNORM_SRGB` render target: the hardware encodes both the clear and the shader output so an sRGB/linear mix shows up as a delta. |
| `msaa4-resolve` | 32x32 | tolerance (`max_channel_delta=4`, `max_differing_fraction=0.02`) | discrete | A 4x MSAA render target holding a diagonal gradient, resolved to a single sample by `ResolveSubresource` before the readback copy. Marked `adapter=discrete` because sample resolution is validated on a discrete adapter; on WARP the target reports `[blackwall-skip-part] part=msaa4-resolve.ppm reason=needs a discrete adapter` and continues. |
| `hdr10-pq-readback` | 8x8 | tolerance (`max_channel_delta=4`, `max_differing_fraction=0.60`) | any | A compute dispatch applying the ST 2084 PQ OETF to a deterministic linear gradient and writing three 16-bit samples per pixel, read back into a maxval 65535 PPM fixture. |

The manifest's `reason` field records why each image is in the corpus. The hash
is the 64-bit FNV-1a of the pixel sample bytes in row-major order with no header:
one byte per channel at maxval 255, and two big-endian bytes per channel at
maxval 65535 (the PPM network byte order), the same offset basis and prime the
capture and replay hashes use. `maxval` defaults to 255 and `adapter` to `any`;
an entry with `adapter=discrete` is skipped on the software adapter through the
existing skip contract (`ReportSkippedPart` and `ReportSkipSummary`), and its
fixture is compared only on a discrete adapter. An `exact` entry passes only
when the hash equals the manifest hash. A `tolerance` entry passes when the
largest channel delta of any pixel is at most `max_channel_delta` and the
fraction of pixels that differ in any channel is at most
`max_differing_fraction`. A failure names the golden file, the changed pixel
count and the maximum channel delta.

### Comparator commands

```sh
python tools/frame_diff.py verify --manifest tests/fixtures/golden/manifest.txt
python tools/frame_diff.py hash tests/fixtures/golden/compute-readback.ppm
python tools/frame_diff.py compare actual.ppm tests/fixtures/golden/clear-textured-raster.ppm \
    --max-channel-delta 4 --max-differing-fraction 0.02
python tools/frame_diff.py compare actual.ppm tests/fixtures/golden/compute-readback.ppm --exact
```

`verify` checks that every fixture's dimensions, maxval and hash match the
manifest; with `--actual-dir DIR` it also compares the manifest `file` in `DIR`
against each golden fixture using that entry's rule. The comparator unit test
`tests/test_frame_diff.py` runs in the CI `gates` job and covers a perturbation
inside tolerance (passes), one beyond the channel delta (fails naming the file,
changed count and max delta), one beyond the differing-pixel fraction (fails),
one pixel changed on the exact entry (fails), and 16-bit PPM parsing with the
same exact and tolerance rules through both the P3 and P6 forms.

### Regeneration

Rebuild the target and regenerate the fixtures and manifest hashes from a fresh
software-raster render:

```sh
cmake --build build --target test_golden_frame_corpus
build/test_golden_frame_corpus --regenerate
python tools/frame_diff.py verify --manifest tests/fixtures/golden/manifest.txt
```

`--regenerate` overwrites the software-adapter PPM fixtures and the `hash=`
value of each manifest entry it runs, keeping the dimensions, rules and
human-written reasons. It skips `adapter=discrete` entries on WARP. To
regenerate an adapter-only entry, request the discrete adapter explicitly:

```sh
build/test_golden_frame_corpus --hardware --regenerate
build/test_golden_frame_corpus --regenerate
```

The second command restores the software-adapter fixtures, so the committed
corpus stays the WARP render with the discrete entry recorded from hardware.
`--regenerate` is a deliberate manual command, never part of the CTest run. The
normal CTest run takes no flag: it compares the fresh render with the committed
fixtures and fails with the same file name, changed pixel count and max delta a
regression would show.
