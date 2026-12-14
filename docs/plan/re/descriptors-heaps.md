# E4 - Descriptors and Resource Heaps

**Task:** `E4` (`docs/plan/tasks/studies/E04-descriptors-heaps.md`, Issue `#13`)
**Scope:** Descriptor layout by kind, descriptor heap creation and translation, and the CBV problem where a title address is not a PC buffer address.
**Hygiene note:** Per `AGENTS.md` section 4, this report records no descriptor size, no offset, no address and no field value taken from any title binary. Every structural statement below is from public Microsoft GDK, D3D12.X and PC D3D12 documentation, or from the runner's own design. Where a number matters, the report says who computes it at runtime instead of printing it.

---

## 1. Evidence Level Scale

Same scale as `docs/plan/re/imports-game-exe.md`:

| Level | Meaning |
| :--- | :--- |
| **A** | Reproduced with repeatable tooling or host execution, with the exact inputs and outputs recorded. |
| **B** | Derived from public Microsoft documentation and corroborated by an independent second source or by the runner's own architecture. |
| **C** | Working hypothesis that a Stage 2 proof of concept must confirm. |

Nothing here is **A**. No D3D12 device was created while writing this report and no title was run. The two public documentation sets (GDK D3D12.X reference and PC D3D12 on Microsoft Learn) are independent sources for the console and PC halves of every comparison, and they agree on the points that matter.

---

## 2. The Central Difference: Descriptor or Address

The console and the PC expose the same D3D12 object model but not the same handle semantics, and every translation decision in this report follows from that single difference.

| | Console D3D12.X (`d3d12_xs.h` / `d3d12_x.lib`) | PC D3D12 (`d3d12.h`) |
| :--- | :--- | :--- |
| `D3D12_CPU_DESCRIPTOR_HANDLE::ptr` | Documented as **the address of the descriptor**. | Opaque implementation-defined value, meaningful only to the device. |
| `D3D12_GPU_DESCRIPTOR_HANDLE::ptr` | Documented as **the address of the descriptor**. | Opaque token; a handle is not a pointer and cannot be dereferenced or manufactured. |
| Descriptor memory ownership | Ordinary memory the title can compute an address into. | Owned by the descriptor heap object; the app receives handles, never addresses. |
| Handle increment | Fixed by the console ABI per heap type. | Driver-defined, queried with `GetDescriptorHandleIncrementSize`. |
| Validity of a handle | Any address the title can name. | Must belong to a heap created on that device and, for tables, to a currently bound shader-visible heap. |

The two documentation pages for `D3D12_CPU_DESCRIPTOR_HANDLE` and `D3D12_GPU_DESCRIPTOR_HANDLE` are IDENTICAL text apart from the field type (`SIZE_T` versus `UINT64`): both describe the member as "the address of the descriptor". On PC D3D12 those same pages say no such thing, and the PC documentation states that descriptor handles are hardware-specific and opaque. That is the documented split this task asks about.

**Evidence level: B.** Public GDK reference pages for both handle structs on the console, against the PC D3D12 descriptors overview, which calls handles opaque and hardware-specific.

Consequence for the runner: a title computes descriptor addresses itself. It may add an increment, index into a table, keep a descriptor in a structure, or pass a handle it never obtained from `ID3D12DescriptorHeap`. The runner cannot treat a console GPU handle as a token to look up in a table of heaps it created, because the title may never have called `CreateDescriptorHeap` for that memory.

---

## 3. Descriptor Layout by Kind

Descriptors are opaque at the API level on both platforms. What is knowable without game data is the **grouping** (which kinds share a heap and an increment), the **semantic payload** each kind must carry, and the **arithmetic** used to move between slots. The bit layout inside a slot is vendor and hardware specific and stays out of this report on purpose.

### 3.1 View heaps: CBV, SRV, UAV

One heap type holds constant buffer views, shader resource views and unordered access views intermixed. Any slot in that heap may hold any of the three, which is why the increment is shared and the runtime cannot validate a slot's kind from the handle alone: the type is whatever the app wrote there.

Payload carried per kind, in API terms (not in bit terms):

| Kind | Descriptor payload (semantic) | Source |
| :--- | :--- | :--- |
| CBV | 64-bit GPU virtual address of the buffer, plus a size. | `D3D12_CONSTANT_BUFFER_VIEW_DESC` |
| Buffer SRV | GPU VA, first element, element count, structure stride or format. | `D3D12_SHADER_RESOURCE_VIEW_DESC` (BUFFER) |
| Texture SRV | GPU VA, resource format, view dimension, mip and array ranges. | `D3D12_SHADER_RESOURCE_VIEW_DESC` (TEXTURE*) |
| Buffer UAV | GPU VA, element count, stride or format, optional counter VA. | `D3D12_UNORDERED_ACCESS_VIEW_DESC` (BUFFER) |
| Texture UAV | GPU VA, format, dimension, mip slice, plane, array range, optional counter VA. | `D3D12_UNORDERED_ACCESS_VIEW_DESC` (TEXTURE*) |

Two invariants survive translation unchanged and are worth stating because they are the whole reason the CBV problem in section 6 exists:

1. **Every view descriptor stores a GPU virtual address of the resource.** It is not a resource pointer, not a handle, not an index. On the console that VA is a title address; on the PC it must be a VA in the D3D12 device's address space.
2. **The handle is not a type tag.** Nothing in a GPU handle says whether the slot holds a CBV, an SRV or a UAV. The root signature says what the consumer expects. A runner that rewrites descriptors cannot infer intent from the handle and must take it from the command stream context.

**Evidence level: B.** Public D3D12 view description structures and the GDK heap page stating that one heap type holds SRVs, UAVs and CBVs together.

### 3.2 Sampler heaps

Samplers are a separate heap type on both platforms, and the separation is real, not bookkeeping: PC hardware manages sampler state apart from resource descriptors, which is why PC's `SetDescriptorHeaps` accepts at most one sampler heap and one view heap. A sampler descriptor carries filter mode, address modes per axis, mip LOD bias, LOD clamp, max anisotropy, comparison function and border colour selection.

Consequences for the runner:

- A console handle carries no heap type, so a runner resolving a table handle by address must know from the root signature's `D3D12_DESCRIPTOR_RANGE_TYPE` whether it is resolving a view slot or a sampler slot. Resolving with the wrong type reads a slot of the wrong size and yields garbage, not an error.
- Border colour is the awkward part of sampler translation. PC D3D12 requires the border colour to come from a fixed static set on some hardware, while console titles sometimes select arbitrary colours. Translation may therefore need to substitute a border-colour descriptor rather than copy the title's value. **Level C**, to be confirmed in the PoC on the host GPU.
- Samplers cannot be described into a view heap and vice versa. A runner that lazily mirrors a heap must key the mirror on (heap object, type), never on address alone.

**Evidence level: B** for the separation and the heap binding limits (public PC and GDK pages agree). **C** for the border-colour substitution workaround.

### 3.3 RTV and DSV heaps

Render target and depth stencil views live in their own heap types, are never shader visible, and are consumed by CPU handle on the command list: `OMSetRenderTargets`, `ClearRenderTargetView`, `ClearDepthStencilView`, and the render-pass descriptions. They never appear in a root descriptor table.

For the runner this makes them the cheap case: no shader-visible mirror, no GPU handle arithmetic, no table resolution. The address only has to stay valid between the moment the title creates the view and the moment the command list that uses it executes. The expensive case is the view heap, and the RTV/DSV path must not inherit its machinery.

**Evidence level: B.** Public PC and GDK pages state that the shader-visible flag applies only to CBV/SRV/UAV and sampler heaps.

### 3.4 Slot arithmetic

Slot arithmetic is the only place where a size appears at all, and it must never be a constant in the runner:

- Console: the title's own code does the arithmetic against the increment it compiled against. The runner does not need the console increment to *read* a table, but it does need it to resolve "handle inside heap" to "index in heap" without the title's help.
- PC: the increment is queried once per heap type with `GetDescriptorHandleIncrementSize` and cached. Hardcoding a value is both a portability bug across host GPUs and a correctness bug the moment the host driver pads differently.

**Evidence level: B** for the query requirement (public PC documentation: descriptor sizes vary by hardware and are queried). **C** for the claim that the console increment is stable across the console family, which is not needed by the design and is therefore not relied on.

---

## 4. Descriptor Heap Creation

### 4.1 Console

`ID3D12Device::CreateDescriptorHeap` takes a heap type, a descriptor count, a flags word and a node mask, and returns an `ID3D12DescriptorHeap`. On the console the heap is backed by title memory, and because the handles are addresses, the title can also derive descriptors outside the object it created: descriptor memory is not fenced off from ordinary writes. `CopyDescriptors` and `CopyDescriptorsSimple` exist and take CPU handles, so the documented copy model is "address to address", not "handle into an opaque object".

The GDK documentation adds a detail that matters for translation: shader-visible heaps may live in write-combine memory or GPU-local memory, which is why the source range of a copy must be a non-shader-visible heap. In other words the console distinguishes storage heaps from GPU-bound heaps for performance, exactly as PC guidance does, but the distinction is advisory in the memory model rather than enforced by handle validity.

**Evidence level: B.** Public GDK pages for `CreateDescriptorHeap`, `ID3D12DescriptorHeap`, `CopyDescriptors`, `CopyDescriptorsSimple` and `SetDescriptorHeaps`.

### 4.2 PC

On the PC the heap is a real allocated object:

- It is created on the device that will use it, with a count and a type fixed at creation.
- Shader-visible heaps contain driver-managed memory; the app never learns its address.
- It is `ID3D12Pageable`, so residency is tracked like any other resource.
- Freeing or evicting a heap while the GPU still references a descriptor in it is a driver-visible violation, not a silent no-op.

None of that is negotiable, and it is why the console model cannot be reproduced by "just allocating a buffer and pretending".

**Evidence level: B.** Public PC D3D12 heap and residency documentation.

### 4.3 Translation strategies

Three strategies are available. They are not mutually exclusive, and the pragmatic design uses (1) as the base with (3) as a fallback.

| Strategy | How it works | Strength | Cost and risk |
| :--- | :--- | :--- | :--- |
| **1. Real heap plus mirror** | Create a PC heap of the same type and count. When the title writes descriptors, mirror them into the PC heap as PC descriptors built from translated resources, and map console handles to mirror handles. | Uses the PC API as intended; handles the title's arithmetic as long as the console increment is known. | Requires a way to observe title writes (the title writes memory directly, so writes are not intercepted). Mirror must be refreshed before use, and the mapping is fragile if the title keeps handles across frames. |
| **2. Shadow descriptor memory** | Track the console heap's shadow copy in memory the runner owns, and translate at bind time: resolve handle to (heap, index), build the PC descriptor on demand into a scratch shader-visible heap, then pass that handle. | No need to observe writes in order; one translation point; naturally handles titles that rebuild tables per frame. | Every table bind becomes a translation and a copy; needs a scratch ring with GPU lifetime management; handle resolution must cope with handles that fall outside any tracked heap. |
| **3. VA identity** | Map the title's address space into the PC device's VA space (opened heaps or reserved resources) so a console VA is a valid PC VA, and let the title's own descriptor bytes through unchanged where the hardware layout matches. | Cheapest at draw time; no descriptor rewriting for resources that land at identity addresses. | Ties the runner to host VA behaviour, cannot work for tiled or swizzled layouts the PC driver does not understand, and any non-identity window breaks the model. Depends on `E5`. |

The reason strategy 2 is the recommended base is the failure mode in section 6: the CBV path shows that a single un-translated console VA reaching the PC driver is fatal, so the design needs one place where every descriptor is rewritten and can be validated, rather than a hope that mirroring covered every write.

**Evidence level: B** for the strategies being sufficient to cover the documented semantics. **C** for the choice of strategy 2 as the base and for the cost claims, both of which need the Stage 2 PoC.

### 4.4 Handle resolution

Because a console GPU handle is an address, the runner's resolution step has to accept three cases:

1. **Inside a heap the runner knows about:** compute the index from the offset and the heap's console increment, then translate a single slot.
2. **Inside title memory that is not a heap object:** the title built a table by hand. Treat the memory as a raw descriptor array and translate the range named by the root signature.
3. **Unmapped or stale:** the handle points at memory the runner cannot account for. This must be a diagnostic, not a crash, and it is the case that produces the failure in section 6 if it is allowed through.

Case 2 is the one the PC API has no equivalent for, and it is a direct consequence of the documented handle semantics rather than an implementation choice by the title. **Level B** for case 1 and 3 mechanics, **C** for how often real titles use case 2.

---

## 5. Descriptor Heaps in the Command Stream

A descriptor table in a root signature is recorded into the command list as a GPU handle. On the console that is an address, so the recorded command stream contains a title address. On the PC the same field is an opaque handle, and if the runner forwards the console value or a mismatched handle, the PC runtime rejects it at execution: the debug layer reports that the handle's heap is not the currently set heap, and the device is removed.

Two mitigations exist, and they belong to `E3` (command lists) rather than here, but the boundary must be recorded:

- Rewrite the recorded handle when the command list is executed, which requires knowing where in the console command stream each table handle sits.
- Re-record the table bind from the runner's own command list, which requires running the title's commands through the runner's recorder instead of through the console stream.

Until one of them exists, a translated descriptor heap is still not usable, because the binding path between the table and the shader is broken. This is the dependency edge E4 -> E3 in practice, in addition to the declared E2 blocker.

**Evidence level: B** for the PC rule that a table handle must belong to the bound heap. **C** for both mitigation paths.

---

## 6. The CBV Outside PC Buffers Problem (INVALID_CALL)

This is the failure the task calls `INVALID_CALL`, and it is the most reliable way to kill a translated title early.

### 6.1 What the title does

A console CBV stores a 64-bit GPU VA that is also a CPU address in the title's unified memory. The title computes it from its own allocation, writes it into a descriptor slot (or into a root CBV parameter), and draws. Nothing about that is unusual or wrong on the console: the descriptor points at memory the title owns, and the GPU reads it through the same address the CPU used.

### 6.2 What the PC does with that value

PC D3D12 requires `D3D12_CONSTANT_BUFFER_VIEW_DESC::BufferLocation` to be a GPU virtual address inside a resource the device knows about, aligned to the constant buffer placement alignment, with a size that is a multiple of the same alignment and that does not run past the end of that resource. The runtime and debug layer enforce all of it:

- A buffer location that does not belong to any resource produces `STATE_CREATION ERROR #649: CREATE_CONSTANT_BUFFER_VIEW_INVALID_RESOURCE` at creation time. This message is public and appears in Microsoft sample discussions when the size overruns the resource, which is the same check firing on a different input.
- A buffer location outside the device's VA space is not a case the API can satisfy. Depending on path and driver it either fails creation, fails command list close, removes the device, or faults on the GPU.
- A size that runs past the resource end fails the same check even when the VA itself is valid, which matters because console sizes are sometimes generous.

A title VA has none of the properties the PC check wants: not allocated by this device, not necessarily aligned to PC rules, and not necessarily the resource the descriptor semantically means after translation.

### 6.3 The three paths, and why two of them fail silently

| Path | Where the bad VA is caught | Symptom |
| :--- | :--- | :--- |
| Runner calls `CreateConstantBufferView` with a translated-but-not-remapped VA | Device creation call | Debug layer error `CREATE_CONSTANT_BUFFER_VIEW_INVALID_RESOURCE`; without the debug layer, a failure the runner must check, since the call returns `void`. |
| Runner copies the title's descriptor bytes straight into a shader-visible PC heap | Nowhere. The GPU dereferences the descriptor's VA directly. | GPU page fault, device removal, or a hang, with no API-level error and no debug message pointing at the descriptor. |
| Root CBV: `SetGraphicsRootConstantBufferView` with the title's VA | Nowhere at bind time. The VA goes into the command stream. | Device removal or a fault at execution; the debug layer may only complain about alignment if it complains at all. |

The first row is the `INVALID_CALL` that the task names: the runtime rejects the call, but because `CreateConstantBufferView` returns `void`, a runner that does not have the debug layer on will not notice, will keep running, and will fail later at a draw. The second and third rows are worse, because there is no API call to reject: the descriptor is only data until the GPU reads it, and a fault in the GPU is not an `HRESULT`.

**Evidence level: B** for the documented CBV rules and the public #649 message. **C** for the exact symptom split per path, which depends on host driver and must be recorded in the PoC.

### 6.4 Detection rules for the runner

1. **Never pass a title address to a PC descriptor.** Every CBV, SRV and UAV is rebuilt from a resolved resource plus an offset, using the runner's own VA translation.
2. **Check the return of the creation path even though it is `void`.** With the debug layer enabled, the device reports the error and the runner should also keep a device-removed check after the frame. Without it, run with validation on in CI.
3. **Clamp size to the backing resource.** If the title's size runs past the translated resource, cut it to the resource end and log once, rather than letting the #649 check fire on every frame.
4. **Reject unaligned addresses at translation time.** The PC alignment requirement is public (constant buffer placement alignment) and a title VA that does not satisfy it is a clear sign the address was never translated.
5. **Treat a root CBV as the same problem with a different plumbing.** It carries no descriptor, so it must be translated at command recording or execution, not at view creation.
6. **Make the failure loud once, not once per draw.** A per-frame diagnostic flood hides the first occurrence; the runner's report should count occurrences and name the first one.

**Evidence level: B** for rules 1, 2 and 4 (public API rules). **C** for 3, 5 and 6, which are runner policy to be validated.

### 6.5 What this implies for strategy choice

This section is the argument against "copy console descriptors and hope". Strategy 3 (VA identity) works only while the title's memory really is mapped identity into the PC device, and the moment a title allocates a constant buffer from a window the runner placed differently, the CBV points at nothing. Strategy 2 costs a copy per bind but makes every descriptor pass through code that can apply rules 1 to 5. The PoC in Stage 2 should measure the copy cost before the argument is settled.

---

## 7. Console vs PC Summary

| Topic | Console D3D12.X | PC D3D12 | Translation consequence |
| :--- | :--- | :--- | :--- |
| CPU handle | Address of the descriptor | Opaque value | A runner can read a console heap as memory; it cannot read a PC heap at all. |
| GPU handle | Address of the descriptor | Opaque handle tied to a heap | Handles must be re-resolved, not forwarded. |
| Heap memory | Title memory, writable directly | Driver-owned, pageable | Mirror or shadow needed; residency must be tracked. |
| Increment | Console ABI constant per type | Queried per type | Never hardcode; query once and cache. |
| Heap type in handle | No | No | Type comes from the root signature, not the handle. |
| Table binding | Any address | Must belong to the bound shader-visible heap | Command stream table handles need rewriting (E3). |
| CBV address | Title VA, CPU-equal | Must be inside a known resource, aligned, bounded | Rebuild every CBV; never pass a title VA. |
| Failure mode | Not applicable | `INVALID_CALL`, debug error #649, device removal, GPU fault | Validate at translation; run with the debug layer. |
| Vendor specificity | RDNA2 class hardware | Any host GPU | No AMD/NVIDIA-specific path in core code; API only. |

---

## 8. Constraints This Places on Core Code

- **GPU-agnostic.** The report contains no vendor path and core code must not add one. Descriptor bit layouts are opaque; anything vendor-specific belongs to a measurement, not to the core.
- **No hardcoded increments, sizes or offsets.** They are queried from the host device at startup. The console increment may be used only for resolving console handles to indices, and only after it is measured for the console build in scope.
- **No game data.** No descriptor layout in this report came from a title binary, and none may be copied into core code as a constant.
- **One translation point.** Descriptors are rebuilt in one place, so the CBV rules in section 6.4 are applied uniformly instead of per call site.

---

## 9. Open Questions for the Stage 2 Proof of Concept

1. Do retail titles use descriptor memory that is not inside a heap object (section 4.4 case 2), and how often?
2. What does the host driver do on each of the three CBV paths in section 6.3: clean `HRESULT`, debug error only, device removal, or hang? Record per host GPU class.
3. Does the debug layer catch a raw console descriptor copied into a shader-visible heap at `SetDescriptorHeaps` or at draw time, or not at all?
4. What is the measured per-bind cost of translating into a scratch heap, and does it fit the frame budget?
5. How does the runner observe title writes well enough for strategy 1, given that a write to descriptor memory is an ordinary store?

---

## 10. Conclusions

- The console descriptor model is **address based**: both CPU and GPU handles are documented as the address of the descriptor, so a title can compute, store and pass descriptor addresses that no heap object accounts for. The PC model is **object based**: handles are opaque and only valid inside heaps the device created. This difference, not the bit layout, is what descriptor translation is about. (**B**)
- Descriptor layout by kind is knowable in grouping and payload but not in bits: view heaps hold CBV, SRV and UAV mixed with one increment; sampler heaps are separate; RTV and DSV heaps are CPU-only. Every view descriptor stores a GPU VA of a resource, which is the hook translation must grab. (**B**)
- Heap creation on the console allocates title memory; on the PC it allocates a pageable driver object. Three translation strategies exist (real heap plus mirror, shadow memory plus bind-time translation, VA identity); the shadow approach is recommended as the base because it gives one place to validate every descriptor. (**B** for the strategies, **C** for the recommendation)
- A CBV whose buffer location is a title address is the `INVALID_CALL` case: PC D3D12 requires the VA to be inside a known resource, aligned and bounded, and a violation either fails a `void` creation call that a runner without validation will miss, or faults on the GPU when raw descriptor bytes reach the heap. The rules in section 6.4 are the mitigation. (**B** for the API rules and the public #649 error, **C** for per-driver symptoms)
- Binding a translated table also needs the command stream handle rewritten, which belongs to `E3`; until that exists a translated heap is not usable. (**B** for the PC binding rule, **C** for the mitigation path)

**Overall evidence level for this report: B.** Public GDK D3D12.X documentation and public PC D3D12 documentation independently support every console-versus-PC statement, and they agree on the handle semantics that drive the findings. No claim is at level A because nothing was run; the per-driver failure symptoms and the strategy recommendation stay at C until the Stage 2 proof of concept measures them.

---

## 11. References

All public, accessed 2026-12-04:

- GDK `D3D12_GPU_DESCRIPTOR_HANDLE`: <https://docs.xbox.com/reference/graphics/d3d12/structs/d3d12_gpu_descriptor_handle_public>
- GDK `D3D12_CPU_DESCRIPTOR_HANDLE`: <https://docs.xbox.com/reference/graphics/d3d12/structs/d3d12_cpu_descriptor_handle_public>
- GDK `ID3D12DescriptorHeap`: <https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12descriptorheap/id3d12descriptorheap_public>
- GDK `CreateDescriptorHeap`: <https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12device/methods/id3d12device_createdescriptorheap_public>
- GDK `GetDescriptorHandleIncrementSize`: <https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12device/methods/id3d12device_getdescriptorhandleincrementsize_public>
- GDK `CopyDescriptors`: <https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12device/methods/id3d12device_copydescriptors_public>
- GDK `SetDescriptorHeaps`: <https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12graphicscommandlist/methods/id3d12graphicscommandlist_setdescriptorheaps_public>
- PC D3D12 descriptors overview: <https://github.com/MicrosoftDocs/win32/blob/docs/desktop-src/direct3d12/descriptors-overview.md>
- PC D3D12 creating descriptor heaps: <https://github.com/MicrosoftDocs/win32/blob/docs/desktop-src/direct3d12/creating-descriptor-heaps.md>
- PC D3D12 shader visible descriptor heaps: <https://learn.microsoft.com/en-us/windows/win32/direct3d12/shader-visible-descriptor-heaps>
- PC `D3D12_CONSTANT_BUFFER_VIEW_DESC`: <https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_constant_buffer_view_desc>
- PC `SetGraphicsRootConstantBufferView`: <https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-setgraphicsrootconstantbufferview>
- Public reproduction of `CREATE_CONSTANT_BUFFER_VIEW_INVALID_RESOURCE` (#649) when a CBV size overruns the resource: <https://stackoverflow.com/questions/72556894/directx-12-ultimate-graphics-sample-generates-a-d3d12-cbv-invalid-resource-err>
