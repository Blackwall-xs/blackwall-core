# The D3D12.X device object: vtable mapping method and role map

Task: [E2](../tasks/studies/E02-d3d12-device-vtable.md), issue #11.
Track: study. Feeds E3 (queues, `PresentX`) and E4 (descriptors, heaps),
whose findings are not written yet.

This finding documents **how** the console D3D12.X device vtable is mapped,
what each entry is for by role and signature, which device object fields a
title can read without a method call, and where the console device differs
from the PC one. It records no slot number, no offset and no size taken from
a title binary: those are game data under `AGENTS.md` section 4, and the
decision in the review of PR #2 keeps them out of every tracked file.

The role map is expressed as an **ordered list of roles**, never as an index.
Order comes from two public sources: the declaration order of the interfaces
in the public Direct3D 12 headers, and the anchors confirmed at mapping time.

## Evidence level

**Overall: C.** Every claim here is a single-source reading of public
documentation. The method has not been run end to end on a title yet, so no
claim has a second independent observation behind it. Section 8 says what
promotes each part.

| Part | Level | Why |
|---|---|---|
| Mapping method (section 3) | C | Sound by construction, not yet executed once |
| Base interface role order (section 4) | C | Follows the public header declaration order, which the mapping step confirms rather than assumes |
| Xbox extension layer placement (section 5) | C | The public reference names the extension methods; their position in the table is unconfirmed |
| Fields read directly (section 6) | C | Candidate list with a confirmation procedure, none confirmed |
| Descriptors are raw addresses (section 7) | C | Public GDK memory model, one documentation family |

## 1. What is being mapped

The device object is the root of the D3D12.X object graph. Everything else
the title renders with is created through it: queues, command allocators,
command lists, root signatures, pipeline state, heaps, placed and committed
resources, fences, query heaps, descriptor heaps and the views inside them.
The device is therefore the object the runner has to answer first, and the
one whose layout the rest of the shim is written against.

Two neighbours are out of scope here and get their own findings: the command
queue with `PresentX` (E3) and the descriptor heaps and views (E4). This
report stops at the device, plus the descriptor model as the device exposes
it.

## 2. Baseline from public documentation

The console surface is publicly documented, method by method, in the GDK
graphics reference. What matters for a vtable map:

- The console device is declared with the same interface name as the PC one,
  and its members are documented with the same parameters. The public
  requirements block names the console headers and libraries, for example
  [CreateGraphicsPipelineState](https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12device/methods/id3d12device_creategraphicspipelinestate_public)
  and
  [CreateCommandList](https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12device/methods/id3d12device_createcommandlist_public).
- The device is created with `D3D12XboxCreateDevice` and a
  `D3D12XBOX_CREATE_DEVICE_PARAMETERS` structure, not `D3D12CreateDevice`.
  The public GDK sample
  [Simple Device and SwapChain](https://learn.microsoft.com/en-us/samples/microsoft/xbox-gdk-samples/simpledeviceandswapchain/)
  states both differences plainly, and the GDK samples create the device
  with `IID_GRAPHICS_PPV_ARGS`.
- Presentation is not DXGI: the queue has `PresentX`.
- Console memory is unified: one pool, one virtual address the CPU and the
  GPU both use, allocated through the `XMem` family. See
  [Working with the Microsoft GDK Game OS memory manager](https://docs.xbox.com/build/console-features/memory/system-memory-working).

The full console headers are behind the GDK agreement, so the header text is
not a quotable source for a contributor without it. That is exactly why the
order below is established by anchors and by the public declaration order of
the shared interface names, and not by copying a header.

## 3. Mapping method

The method turns "an indirect call with a constant offset through the device
pointer" into "a named role", without ever publishing the offset.

**M1. Write the baseline ordering down first.** Take the public Direct3D 12
interface chain (`ID3D12Object`, `ID3D12Device`, `ID3D12Device1` upward) and
write the members in declaration order. COM fixes the vtable order: base
interface members first, each derived interface appends. This gives an
expected ordered role list before anything is measured. It is a hypothesis,
not a result.

**M2. Find the creation path.** Locate the title's import of
`D3D12XboxCreateDevice` in the import table and the call site that uses it.
The pointer written back to the title is the device object; that object begins
with a pointer to its vtable, as every COM object does. The creation
structure passed in also gives the set
of creation parameters the title asked for, which later explains behaviour
that looks like a device policy rather than a call.

**M3. Capture a live device.** Run the title under the debug MCP with the
loader in place, stop after the device is created, and read the vtable
pointer the object begins with. Dump the entry range it points to. Each entry is a code
address in a known module, which is the first real observation and already
rules out a table built at run time in title memory.

**M4. Attribute every entry.** For each entry, resolve module and function.
Two outcomes matter: entries that land in the console graphics module's
shim layer, and entries that land in a shared thunk that dispatches by an
internal index. The second kind is common and is the reason an index found
in a thunk is not evidence of a role. Record role candidates per entry, not
numbers.

**M5. Pin anchors, then fill by order.** Four device methods have
unambiguous, hard-to-mistake argument shapes and are safe anchors:

| Anchor | What makes it unambiguous |
|---|---|
| `GetNodeCount` | No arguments, returns a small count |
| `GetDescriptorHandleIncrementSize` | One heap-type argument, returns a size |
| `CheckFeatureSupport` | Feature enum plus a caller-owned out buffer |
| `CreateCommandQueue` | Queue description in, IID and out pointer out |

Anchors divide the table into segments. Within a segment the order is the
baseline ordering from M1, which makes the mapping a confirmation rather
than a search. A segment whose length does not match the baseline is a
signal that the console header differs from the PC header at that layer, and
it is investigated before anything else in the segment is named.

**M6. Census the call sites.** Scan the title's code for indirect calls
through the device pointer with a constant displacement, group them by
displacement, and count them. This yields which device methods the title
actually uses and how hot each one is, which is the input to the runner's
"implement this first" order. The census is also a cross-check on M5: a
displacement that the role map calls a rarely used residency method but is
called on every frame means the map is wrong somewhere.

**M7. Resolve divergence at the extension layer.** The console adds methods
that PC does not have, and the console device may answer `QueryInterface`
requests PC would fail. Ask for each extension interface in turn, compare
the returned vtable pointer against the base one, and use the difference to
size the inherited region. Interfaces that resolve to the same object are
contiguous; that is a structural fact, not a title-specific value, and it
places the extension layer without measuring a single offset by hand.

**M8. Record by role, out of band by value.** The role map goes into this
file. Anything numeric goes into private engineering notes that are never
committed. If a reviewer needs to re-derive a number, they re-run M3 to M7;
that is the point.

**Tooling.** Ghidra with the public `ghidra` MCP bridge for static work
(import table, call-site census, decompiled call sites); the debug MCP for
M3 and M7 (live object read, `QueryInterface` probes); the task tooling in
`tools/task.ps1` for the claim and progress notes. Nothing here needs a
title binary to be committed or shared.

## 4. Device members by role and signature

Signatures are given in the shape the public reference documents. Layers
follow the public interface chain and each layer appends after the previous
one. Nothing below is numbered on purpose.

**Layer 1, `IUnknown`.** `QueryInterface(const IID&, void**)`, `AddRef()`,
`Release()`. In a runner these are answered by the shim's own object header,
and `QueryInterface` is the map of which extension layers the title may
reach.

**Layer 2, `ID3D12Object`.** `GetPrivateData`, `SetPrivateData`,
`SetPrivateDataInterface`, `SetName`. Private data is how titles and tools
attach naming and debug metadata; on PC the debug layer reads it, and a
runner should keep the store even when nothing reads it, because titles
sometimes query their own data back.

**Layer 3, `ID3D12Device`.** Grouped by role:

| Role group | Members |
|---|---|
| Identity and capability | `GetNodeCount`, `GetAdapterLuid`, `CheckFeatureSupport`, `GetDeviceRemovedReason`, `GetDescriptorHandleIncrementSize`, `GetResourceAllocationInfo`, `GetCopyableFootprints`, `GetCustomHeapProperties`, `SetStablePowerState` |
| Execution objects | `CreateCommandQueue`, `CreateCommandAllocator`, `CreateCommandList`, `CreateCommandSignature`, `CreateFence` |
| Pipeline state | `CreateRootSignature`, `CreateGraphicsPipelineState`, `CreateComputePipelineState` |
| Memory objects | `CreateHeap`, `CreateCommittedResource`, `CreatePlacedResource`, `CreateReservedResource`, `CreateQueryHeap` |
| Descriptor heaps and views | `CreateDescriptorHeap`, `CreateConstantBufferView`, `CreateShaderResourceView`, `CreateUnorderedAccessView`, `CreateRenderTargetView`, `CreateDepthStencilView`, `CreateSampler`, `CopyDescriptors`, `CopyDescriptorsSimple` |
| Residency | `MakeResident`, `Evict` |
| Sharing | `CreateSharedHandle`, `OpenSharedHandle`, `OpenSharedHandleByName` |

**Layer 4, the numbered interfaces.** Appended after layer 3, in the order
of the public header the title was built against. Roles group as follows,
and the census in M6 decides which of them the title reaches:

| Layer role | Members (public names) |
|---|---|
| Named and cached pipeline creation | `CreatePipelineLibrary`, `SetEventOnMultipleFenceCompletion`, `SetResidencyPriority` |
| Stream pipeline state | `CreatePipelineState` (stream description) |
| Heaps from existing memory | `OpenExistingHeapFromAddress`, `OpenExistingHeapFromFileMapping`, `EnqueueMakeResident` |
| Variants and protected sessions | `CreateCommandList1`, `CreateCommittedResource1`, `CreateHeap1`, `CreateReservedResource1`, `CreateProtectedResourceSession` |
| Raytracing and lifetime | `CreateStateObject`, `AddToStateObject`, `GetRaytracingAccelerationStructurePrebuildInfo`, `EnumerateMetaCommands`, `EnumerateMetaCommandParameters`, `CreateMetaCommand`, `CreateLifetimeTracker`, `RemoveDevice`, `CheckDriverMatchingIdentifier` |
| Background processing and shader cache | `SetBackgroundProcessingMode`, `CreateShaderCacheSession`, `ShaderCacheControl`, `CreateCommandQueue1` |
| Footprint and sampler refinement | `GetResourceAllocationInfo2`, `CreateCommittedResource2`, `CreatePlacedResource1`, `GetCopyableFootprints1`, `CreateSamplerFeedbackUnorderedAccessView` |

The exact count of layers depends on the SDK generation the title links
against. M5 detects a segment-length mismatch instead of guessing.

**Layer 5, the console extension surface.** Public documentation confirms
that the console device is created through `D3D12XboxCreateDevice` with
Xbox-specific creation parameters, and that the queue carries `PresentX`.
Extension methods exist on the device and on the other objects; their
position and their meaning beyond what the public reference states are the
one part of the map that M7 has to establish on the title in front of it.
Until that runs, this layer is named as a layer, not as a list.

**What the title uses, by role.** The M6 census produces this list per
title and it goes into private notes with counts. What the runner can rely
on across titles, by role: queue and command list creation, root signature
and pipeline state creation, descriptor heap creation plus view creation,
fence creation and signal, committed and placed resources, the capability
queries, and, on titles that use them, raytracing state objects and the
shader cache calls.

## 5. Why the map is by role and not by number

A slot number in a shim is a promise about a binary the shim does not
control. Roles survive a header change; numbers do not. Three rules follow:

- The runner's own tables are generated from its own definitions, never
  transcribed from a measurement.
- A test that pins an ordering asserts roles, for example "the entry after
  the command queue creator takes the queue description and an IID and
  returns a queue", not an index.
- A number a maintainer needs for debugging is re-derived by re-running the
  method, and lives in private notes only.

## 6. Device fields a title reads without calling a method

The console object is not opaque in the way a PC COM object is. A title
compiled against the console headers can have the layout in view, and hot
paths read a cached value rather than spend a call on it. Candidate fields,
by role. None is confirmed for a specific title yet.

| Role of the field | Why a title would read it directly | Confirmation (no values recorded) |
|---|---|---|
| Descriptor increment per heap type | Descriptor arithmetic in the frame loop; the same number PC returns from `GetDescriptorHandleIncrementSize` | Data breakpoint on the field, then attribute readers in the decompiler |
| Descriptor heap base address | Turning a heap-relative index into an address without a call | Same, plus M6 call sites that feed the field into descriptor writes |
| Creation parameters echoed back | Title sized its own command ring and scratch memory from what it asked for | Compare the creation structure at the creation call site with the object's reads |
| Feature flags and allocation toggles | `DisableDXR`, geometry and tessellation allocation flags gate code paths | Breakpoint on the field, correlate with the creation structure |
| Device removed or error state | Fail fast in a frame without an HRESULT call | Breakpoint on the field, then find the branch that tests it |
| Timestamp and clock frequency | Converting GPU timestamps for profiling or pacing | Readers of the field feeding a timing computation |
| Adapter identity and feature level | Choosing quality settings; PC titles use DXGI for the same decision | Compare against `CheckFeatureSupport` results at startup |

The consequence for the runner is that the fit matters, not only the calls:
the shim object has to expose the same values in the same roles, or a title
that read a stale or zero field will take a different path than it did on
console and the difference will show up later as a rendering defect rather
than as an error. The procedure in the right column is what turns this
table from a hypothesis into a measured list; until it runs, the section
stays at level C.

## 7. Descriptors are raw addresses on the console

On console, memory is unified and one virtual address is valid for both the
CPU and the GPU (see the GDK memory manager page cited in section 2). A
descriptor is then not a handle into a provider-owned heap: it is memory the
title wrote, at an address the title already knows, and the shader is handed
that address. Handle arithmetic is address arithmetic.

On PC the same thing does not exist. A descriptor handle is a value derived
from a heap the driver owns, the step between descriptors comes from the
device, and the only legal way to produce a descriptor is the `Create...View`
family or a descriptor copy. Nothing outside a driver heap is addressable.

What follows for the runner:

- **No increment contract.** The runner cannot honour the console arithmetic
  with a PC increment it does not control. It must define its own increment,
  keep it stable for the life of the object graph, and make every place that
  advances a handle agree with it.
- **An address translation map is mandatory.** Any address a title computes
  from a heap base has to be resolvable to backing memory the GPU can read.
  Namespace: title CPU address to runner GPU virtual address, with the
  allocation lifetime attached.
- **Descriptor memory must be backed by something the driver accepts.**
  Practically a committed or placed resource with a stable virtual address,
  because the title will hand the address to the shader and the shader will
  read it. `OpenExistingHeapFromAddress` is the closest documented PC
  mechanism for memory the title already owns, and it is in layer 4 above.
- **Translation happens where descriptors are written or bound.** The
  console view encodings differ from what a PC driver expects, so either the
  view creation path rewrites the bytes into a runner-owned descriptor, or
  binding does. Doing both is a defect waiting to happen.
- **Residency and movement are the runner's problem.** A console title
  assumes the memory stays put and stays readable. Any relocation invalidates
  the addresses it stored.
- **A raw address outside a runner-owned buffer is the classic crash.** A
  constant buffer view whose address points into title memory that no PC
  resource backs is exactly the failure E4 documents as `INVALID_CALL`. The
  device role map is what makes that failure diagnosable: it identifies the
  view creation call that produced it.

## 8. Console against PC, call by call

| Aspect | Console D3D12.X | PC D3D12 |
|---|---|---|
| Device creation | `D3D12XboxCreateDevice(nullptr, const D3D12XBOX_CREATE_DEVICE_PARAMETERS*, riid, ppv)` | `D3D12CreateDevice(IDXGIAdapter*, D3D_FEATURE_LEVEL, riid, ppv)` |
| Creation parameters | Ring size and scratch sizes, shader allocation toggles, DXR toggle, process debug flags | None; behaviour is chosen at runtime through methods |
| Adapter selection | Implied by the console | DXGI enumeration, then `GetAdapterLuid` for identity |
| Interface acquisition | `IID_GRAPHICS_PPV_ARGS` in GDK samples | `IID_PPV_ARGS`, `QueryInterface` |
| Presentation | `PresentX` on the queue, no DXGI | DXGI swap chain, `IDXGISwapChain::Present` |
| Descriptors | Raw addresses in unified memory | Handles into a driver heap, increment from the device |
| Memory model | Unified, `XMem` family, GPU address equals CPU address | Separate heap types and virtual address spaces |
| Method surface | Shared interfaces, numbered layers, plus an extension surface | Shared interfaces and numbered layers |
| Debug and instrumentation | Process debug flags at creation, PIX capture | `D3D12GetDebugInterface`, debug layer enables |
| Device loss reporting | `GetDeviceRemovedReason` plus console DRED | `GetDeviceRemovedReason` plus DRED |
| Feature decisions | Console feature level set in the console headers | `D3D_FEATURE_LEVEL` negotiation at creation |

The shared members keep their names and their argument shapes, which is what
makes a role map transferable between the two. The differences that matter
for a runner are concentrated in creation, presentation, descriptors and
memory: those are the four places where a title reaches for a console
behaviour instead of a call.

## 9. What this report does not establish

- No title has been mapped with this method yet. The order in section 4 is a
  documented baseline, confirmed by anchors only when M3 to M7 run.
- The extension layer is named, not listed. It is the one place where the
  public reference is descriptive rather than exhaustive.
- The field table in section 6 is a candidate list. A title that reads no
  field directly is possible and would not contradict anything here.
- Nothing about specific GPU vendors. The role map is GPU-agnostic, and the
  runner's core stays that way: no AMD/NVIDIA specific path is implied by
  any part of this finding.
- No numeric value appears here, by design. Reproducing a value is a
  procedure (section 3), not a transcription.

## 10. What promotes the level, and what follows

- **To B:** run M3 to M7 once on one title and get two independent
  observations per segment, one from the live table and one from the call
  site census. That is one work session, and it converts the role map from
  documentation to measurement for that title.
- **To A:** a second maintainer re-runs the method from the written procedure
  and obtains the same role order, with inputs and outputs recorded.
- **Feeds E3:** the queue is created by `CreateCommandQueue`, so its role and
  signature are already pinned; E3 can start from the queue object the same
  run produces.
- **Feeds E4:** the heap and view creators give the descriptor model its
  entry points; the raw address rule in section 7 is the constraint the heap
  translation has to satisfy.

---

**Evidence level: C.** Single-source reading of public documentation plus a
written method, with no run recorded. The method in section 3 is what raises
this to B, and the promotion criteria are in section 10.
