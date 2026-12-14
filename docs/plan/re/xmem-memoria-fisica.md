# XMem and console physical memory: pages, unified memory, and the address map

Task: [E5](../tasks/studies/E05-xmem-memoria-fisica.md), issue #14.
Track: study. Depends on E1 (import families). Feeds E4 (descriptors and
heaps), E6 (shaders that read raw addresses) and the stage 3 core.

This finding documents how the GDK memory manager, XMem, hands out physical
pages, why a console title can use the address of its own memory as a GPU
address, and the address mapping the runner needs so that a title keeps
working on Windows. It works from public Microsoft documentation and public
hardware specifications only: no title binary was opened, no capture is
reproduced, and no flagged value from a gated reference appears here.

## Evidence level

**Overall: C.** Nothing in this report was reproduced against a title. The
console and PC models are documented, the mapping is a design proposal, and
the numeric evidence that would confirm it is listed in section 4.7.

| Part | Level | Why |
|---|---|---|
| Console is one physical pool shared by CPU and GPU (2.1) | B | Public hardware specification, the public GDK memory page and the E2 baseline agree |
| Physical page granularity and 2 MB clusters (2.2) | B | Two independent rules on the public page only agree at 64 KB per page and 32 pages per 2 MB |
| Reserve and commit model, page-size options (2.3) | B | Public GDK page states it and states the Windows memory model it follows |
| Mapping, aliasing and cache-attribute rules (2.4) | B | Stated explicitly on the public GDK memory page |
| Title heap and tag diagnostics (2.5) | C | The function names are public; the behaviour details sit behind the GDK agreement |
| Game memory doubles as GPU memory on console (3.1) | B | Public hardware model plus the E2 finding on raw addresses |
| PC has two address spaces and one or two memory pools (3.2) | B | Public D3D12 documentation, consistent across several pages |
| The break list in 3.3 | C | Derived from public API semantics; not observed on a title |
| Mapping proposals (4) | C | Design, not measured |

## 1. What XMem is, and what it is not

XMem is the GDK memory manager. The public page
[Working with the Microsoft GDK Game OS memory manager](https://docs.xbox.com/build/console-features/memory/system-memory-working)
places it in three layers, and the layering is what a runner has to follow:

| Layer | Public behaviour | Runner work |
|---|---|---|
| Win32 memory (`VirtualAlloc`, `HeapAlloc`, CRT `malloc`) | Identical to Windows PC | None. The page states this plainly, which removes a whole class of shims |
| XMem page layer (`XMemVirtualAlloc`, physical pages, mappings) | Console-specific: page-size options, physical page ownership, mapping control | The whole of this task |
| XMem title heap (`XMemAlloc`, `XMemFree`, tags) | A general allocator over the page layer, with tracking | A thin layer, unless the title uses it directly |

Two consequences follow immediately.

- On the GDK, console memory types left `VirtualAlloc` and moved to
  `XMemVirtualAlloc`. A runner therefore does not need to intercept
  `VirtualAlloc` at all, and any implementation that does is solving a
  problem the platform already solved.
- XMem is not hardware and it is not the GPU memory manager. It is the
  allocator that decides which physical pages back which virtual range. The
  GPU sees the same pages because the console has one page table, not
  because XMem talks to the GPU.

## 2. Physical page allocation by XMem

### 2.1 One pool, one page table

Both console models put the CPU and the GPU behind a single GDDR6 pool. The
public specifications give the sizes and the split:

| Model | Pool | Fast region | Slow region |
|---|---|---|---|
| Series X | 16 GB GDDR6 | 10 GB at 560 GB/s | 6 GB at 336 GB/s |
| Series S | 10 GB GDDR6 | 8 GB at 224 GB/s | 2 GB at 56 GB/s |

The split is a bandwidth property of the memory controller, not a partition.
Any page can be allocated from either region by the allocator, and the GPU
reads whatever the CPU wrote. That is the premise the rest of this report
depends on, and it is the one thing a PC cannot assume.

### 2.2 The unit: a page frame number

The public page is explicit: each physical page number returned by the
allocator represents 64 KB of RAM. A 2 MB cluster is 32 of them, and the
public mapping rules confirm it from the other side, because a 2 MB mapping
requires 32 consecutive pages starting on a 2 MB boundary.

That has three practical effects:

- 64 KB is the unit of accounting, not 4 KB. A title that asks for 20 KB
  consumes a whole page.
- The allocation is returned as an **index array, not an address**. The
  title cannot touch the RAM until it maps the array somewhere. This is why
  the physical allocator exists separately from the virtual one.
- 2 MB clusters exist so that large mappings can use 2 MB pages end to end.
  A title that mixes cluster allocations and single pages has to respect that
  rule; a mapping that does not respect it is a caller error, not something
  the runner should repair silently.

### 2.3 The two allocators

The public page names two families and they are not interchangeable.

**Virtual allocation**, the ordinary path:

```
XMemVirtualAlloc(address, size, allocation_type, page_size_option,
                 protection_and_flags)
```

- `address` is a hint or a required address inside an existing reservation,
  following Windows `VirtualAlloc` semantics.
- The page-size option selects 64 KB pages or 2 MB pages for the range.
- Protection and cache attributes are chosen here, not at mapping time.
- Committed memory is what the title sees; reserved memory is address space
  only.

**Physical allocation**, the controlling path:

```
XMemAllocatePhysicalPages(page_count, page_array)   -> fills page_array
XMemMapPhysicalPages(address, page_count, page_array)
XMemFreePhysicalPages(page_count, page_array)
```

- The allocate call returns page frame numbers, not an address. The public
  page states the intent: this gives the title complete ownership of RAM.
- The map call attaches those pages to a reservation created with the
  matching page-size option. Passing no array unmaps the range.
- A scatter variant maps an array of addresses to an array of pages, one
  page per entry, and unmaps by passing no array or a null entry.
- Free can release fewer pages than requested and reports how many went
  back, so a runner cannot treat it as all or nothing.

### 2.4 The lifecycle, and the rules that hold it together

```
XMemAllocatePhysicalPages           XMemVirtualAlloc(MEM_RESERVE)
        |                                    |
        |  page frame numbers (64 KB each)   |  address space only
        v                                    v
XMemMapPhysicalPages(va1, n, pages)  ->  va1: readable/writable RAM
XMemMapPhysicalPages(va2, n, pages)  ->  va2: same RAM, other protection
        |                                    |
        +-------------- unmap ---------------+
                       |
              XMemFreePhysicalPages
```

The rules below are all on the public page. They are the acceptance tests
for any implementation.

1. **One physical page can be mapped more than once.** Two virtual ranges can
   alias the same 64 KB page. That is a supported feature, not an accident.
2. **Protection may differ per mapping.** One view can be writable, another
   read-only, at the same time.
3. **Cache attributes may not differ.** Write-back, write-combine and
   uncached are exclusive for a given page. A second mapping with a
   different attribute fails. On the previous generation the same attempt
   failed silently, so a title may contain code that never saw the error.
4. **Adjacent reservations are different allocations.** Two reservations that
   happen to touch in the virtual address space cannot be mapped or unmapped
   with one call. The behaviour is undefined.
5. **Unmap before free.** Freeing pages that are still mapped is a bug in the
   caller; the runner should detect it rather than let the host decide.

### 2.5 The title heap on top

`XMemAlloc` is the general allocator a title uses for ordinary objects. It
sits on the page layer, and the public reference names the hook structure
that lets a title replace it. Around it sit the diagnostics:

- `XMemVirtualQuery` reports page size and ownership (system or game) for a
  range, which plain `VirtualQuery` does not.
- Working set statistics report the current in-use footprint.
- A four-character tag can be attached to a range and read back through the
  query, and is carried in the allocation flags.

The details of the tag encoding and the hook structures are behind the GDK
agreement. The runner needs the shape (an allocation has an owner, a size,
a tag and a page size) and not the encoding, so this report stops at the
shape.

## 3. The "game memory = GPU memory" problem

### 3.1 On the console

One pool, one virtual address space. A title allocates with XMem, receives a
pointer, and then uses that same value as a GPU address:

- as the base of a placed resource,
- as the contents of a descriptor or a root descriptor,
- as the address in an indirect argument buffer,
- as the vertex or index buffer address handed to a draw.

There is no upload, no staging copy and no separate heap class. The CPU
write is visible to the GPU, and the GPU write is visible to the CPU, because
there is one set of physical pages and one page table. E2 records the same
property from the graphics side: descriptors on console are raw addresses,
and address arithmetic is handle arithmetic.

The performance expectation is part of the contract. A title streams texture
data into memory it owns and expects the GPU to sample it at full bandwidth
without a copy appearing in the frame.

### 3.2 On the PC

Two things are different, and they are independent.

**Memory pools.** A discrete adapter has local video memory plus system
memory. A UMA adapter has a single segment, which public D3D12
documentation states directly. The console is UMA.

**Address spaces.** The process has a virtual address space; the GPU has a
separate one. A GPU virtual address is assigned by the driver, returned by
`GetGPUVirtualAddress`, and is not a CPU pointer. It is not stable across
resource destruction and recreation. A CPU pointer written into a descriptor
is meaningless to the driver.

D3D12 offers three placements, none of which is console memory:

| Heap type | CPU access | GPU access | Console analogue |
|---|---|---|---|
| Default | None | Fast, local | Close, but the CPU cannot write it |
| Upload | Write | Read, slower | A staging buffer |
| Readback | Read | Write | A readback buffer |
| GPU upload, where supported | Write | Read at local speed | Closest to unified on discrete |

The nearest documented PC mechanism for "memory the title already owns, made
visible to the GPU" is
[`OpenExistingHeapFromAddress`](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device3-openexistingheapfromaddress),
which wraps an existing `VirtualAlloc` region as a system-memory heap with
CPU access. It is documented as a special-purpose diagnostic heap, and heaps
cannot be made partially resident. It is a tool for one job, not a general
answer for a title's allocator.

### 3.3 What breaks, one by one

| Console behaviour | PC consequence | Runner obligation |
|---|---|---|
| Descriptor contains a game address | Driver sees an address it does not own; the classic `INVALID_CALL` covered by E4 | Translate at descriptor write or bind time, never store a game address |
| Placed resource created at a game address | PC placement needs a heap and an offset | Map the address to a heap slot, or move the placement and translate |
| CPU writes, GPU reads immediately | With a default heap the data never reaches the resource | Copy dirty ranges, or place in a CPU-visible heap |
| GPU writes, CPU reads immediately | The CPU pointer is a different memory | Readback copy behind a fence |
| Same pages mapped at two addresses | One resource cannot be in two places | Alias table, plus aliasing barriers when resources overlap |
| Protection changed on a live range | Resource state is not page protection | Barrier and state tracking; page-level protection is only partially reproducible |
| Write-combine or uncached mapping | No per-mapping cache control on a GPU resource | Approximate with heap type, record the attribute, do not promise the timing |
| Title queries its footprint | The numbers come from the console OS | Return numbers derived from the runner's own accounting |
| Address-range request, for example below 4 GiB | The host may satisfy it, but only if asked | Honour the request at reservation time |
| 64 KB page holds a texture | Placed textures can need much larger alignment | Relocate the placement and translate, or fail the create with a clear diagnostic |
| Title frees memory the GPU still reads | Use after free on the GPU | Deferred destruction tied to a fence value |

The alignment row is the one that surprises people. The console page is
64 KB; a placed texture can require 4 MB alignment. Building a resource at a
page that satisfies the title's allocator will therefore fail on the PC for
reasons that have nothing to do with the title's logic. The runner has to
separate "the page the title owns" from "the placement the driver accepts".

### 3.4 Two shortcuts that do not work

- **Pass the CPU pointer to D3D12.** Illegal, and the failure mode is the
  device removal the descriptor study E4 covers, not a clean error at the
  call site.
- **Put every allocation in an upload heap.** It is nearly correct and it is
  slow: upload heaps are not the fast path for GPU reads, textures lose their
  optimal layout, and a discrete adapter pays the bandwidth every frame. It
  is a fallback, not a design.

### 3.5 Minimum fidelity contract

A title can observe the following. Everything else is free to differ.

1. A pointer round-trips: what XMem returns is usable as a CPU address.
2. A CPU write is readable by the CPU afterwards, at any mapping.
3. A GPU read of that range sees the write once the title's own barrier or
   command ordering allows it.
4. Two mappings of the same page see each other's writes.
5. A protection mismatch faults or fails the mapping call, as documented.
6. The allocation, query and footprint numbers are plausible to the title.
7. Freeing memory does not corrupt the process, even if the title is late.

## 4. Address mapping proposals

### 4.1 Three address spaces

```
game VA (title)          host VA (runner process)         GPU VA (driver)
   |                            |                                |
   |  identity, by choice       |  placed resource offset        |
   +----------------------------+--------------------------------+
        XMem allocation              D3D12 heap + resource
```

The design question is which of these three are allowed to differ. The
proposal below keeps the first two identical and only translates the third.
That removes the entire CPU-side translation layer, which is where most of
the correctness risk lives.

### 4.2 Proposal A, recommended: identity address space, page store, GPU placement table

**Keep the title's addresses.** Reserve the console-shaped arena at process
start with `VirtualAlloc2` placeholders and honour the addresses the title
asks for. When the title asks for any address, allocate inside the reserved
arena. When it asks for a specific range, satisfy it or fail loudly at the
XMem call, never silently elsewhere. Result: game VA equals host VA, so the
title's own pointer arithmetic keeps working and the runner has nothing to
translate on the CPU side.

**One 64 KB page is one block in a page file section.** A pagefile-backed
section plus `MapViewOfFile3` with `MEM_REPLACE_PLACEHOLDER` is the exact
analogue of the console's map call:

- allocate pages: reserve a range in the section,
- map pages: replace a placeholder in the reservation with a view of that
  section range, at the requested protection,
- alias: take a second view of the same section range at another address,
- unmap: unmap the view and restore the placeholder,
- free: release the section range after the last view is gone.

Windows allocation granularity is 64 KB on x64, which is the console page
size, so the two line up without rounding. The runner must still query the
granularity rather than assume it.

**One heap per memory class, per adapter class.** The console decides
placement from the allocation flags. The PC needs a heap per class:

- On a coherent UMA adapter, open a heap over the arena itself, where the
  range is contiguous, and place resources directly over the title's pages.
  This is the zero-copy path and the only one that reproduces the console
  contract exactly. The open call wraps one `VirtualAlloc` region, so the
  arena is opened as one heap per contiguous region, not as a single heap
  over scattered pages.
- On a discrete adapter, allocate a GPU-local heap per graphics class, place
  resources at translated offsets, and keep CPU access through a staging
  mirror with fences. The CPU address is still the title's address; what
  differs is that a write has to be copied before the GPU reads it.

**One table, keyed by page, never by address.** Each entry holds the section
offset, a reference count, the list of mappings (address, protection, cache
attribute) and the GPU placement, if any. Keying by page is what makes
aliasing, partial free and the two-mappings rule fall out correctly.

**Translate only at the last boundary.** The set is short and knowable:
placed resource creation, descriptor writes, root descriptors, indirect
argument buffers, and any call that takes a GPU virtual address. Everywhere
else the address is the title's own.

**Costs and risks.** The arena is reserved up front, so the runner must
reserve it before the C runtime and system DLLs fragment the range, and must
disable ASLR for its own process. A title that assumes a console address
layout it cannot get will fail at the XMem call, which is the correct place
to find out.

### 4.3 Proposal B, fallback: one committed resource per allocation

Every XMem allocation becomes one committed resource, and the host memory is
canonical. Dirty ranges are copied into the resource before submission and
read back after.

- Simple to reason about, and it works on every adapter.
- Poor on small allocations: a title with thousands of 64 KB pages becomes
  thousands of resources.
- Aliasing has no natural expression. Partial free is awkward.
- 4 MB texture alignment cannot be honoured inside a 64 KB allocation, so the
  alignment row of section 3.3 still needs the translate-and-move path.

Use it only where proposal A's heap classes are unavailable, and only behind
a switch.

### 4.4 Proposal C, discrete variant: GPU-local canonical

A variant of A for discrete adapters. The canonical copy of "game memory"
lives in the GPU-local heap, because that is what console memory is in
performance terms. The CPU sees a mirror; a dirty map decides what is copied
and when.

- Closest to console performance, and the least surprising to a title that
  treats its allocations as render targets.
- Two copies of the truth. Every read and write has to be routed and the
  bookkeeping is the defect surface.
- Needs a per-frame copy budget and a measurement, or it quietly becomes
  proposal B with worse behaviour.

### 4.5 Comparison

| Criterion | A, identity arena | B, resource per allocation | C, GPU-local canonical |
|---|---|---|---|
| Pointer fidelity | Exact | Exact | Exact |
| Aliasing | Native, page views | Not representable | In the mirror only |
| CPU to GPU write | Zero copy on UMA, copy on discrete | Always a copy | Copy from mirror |
| Small page cost | One section range | One resource | One range plus mirror |
| 4 MB placement | Translate and move | Translate and move | Translate and move |
| Complexity | Medium, one table | Low, many objects | High, two truths |
| Main risk | Arena reservation and ASLR | Resource explosion | Silent desynchronisation |

### 4.6 Decisions this report proposes for an ADR

1. Game virtual address equals host virtual address. No shadow address space.
2. The 64 KB page is the unit of record. Driver placement is derived and may
   be coarser; a mismatch is translated, never rounded silently.
3. The translation table is keyed by physical page, not by address.
4. A game address is never written into a PC descriptor. Translation happens
   at the boundary that needs a GPU address.
5. Adapter class is a runtime property, read from the device's architecture
   query and heap support. No vendor check, in line with the GPU-agnostic
   rule.

### 4.7 What to measure before committing

This is the class B proof of concept that would follow:

- Cost of allocate, map, unmap and free per page for a few thousand pages.
- Bytes copied per frame, and copy calls per frame, for proposals B and C
  against a fixed scene.
- Lookup cost and hit rate of the page table.
- Correctness set: alias write, protection mismatch, footprint query,
  texture whose alignment exceeds its page, free while the GPU is still
  reading.
- GPU virtual address budget per process from the device's virtual address
  support query, which bounds the arena.

## 5. What promotes the level

- **To B for the whole report:** run the correctness set in 4.7 on one
  machine with an integrated and a discrete adapter, and record the inputs
  and outputs. One work session.
- **To A:** a second maintainer reproduces the same results from the written
  procedure.
- The console side cannot be promoted here: E5 works from documentation and
  the task forbids touching a title binary. A title observation belongs to
  the stage 3 work.

## 6. What this report does not establish

- It does not observe any title. No claim is made about how a specific title
  calls XMem or how much it allocates.
- It does not state the page zeroing or dirty-state guarantees, because the
  public page does not. Section 2.4 treats this as an open question.
- It does not reproduce flag values, structure fields or offsets from the
  gated reference. Only the function names, which appear in public related
  topics, are used.
- It does not choose between A and C for discrete adapters. That is a
  measurement, and 4.7 defines it.
- It contains no vendor-specific path. The adapter class is a capability
  query, not a device name.

## 7. Sources

Public, and reachable without an Xbox developer account:

- [Working with the Microsoft GDK Game OS memory manager](https://docs.xbox.com/build/console-features/memory/system-memory-working):
  layers, 64 KB page frames, clusters, mapping, aliasing, cache attributes,
  query and working set APIs.
- [ID3D12Device3::OpenExistingHeapFromAddress](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device3-openexistingheapfromaddress):
  opening a heap over an existing allocation, system memory, CPU access.
- [Residency](https://learn.microsoft.com/en-us/windows/win32/direct3d12/residency):
  one pool on UMA, two on discrete, heaps are not partially resident.
- [UMA optimizations](https://learn.microsoft.com/en-us/windows/win32/direct3d12/default-texture-mapping):
  the UMA flag, cache coherent UMA, CPU-accessible resources.
- [Memory management strategies](https://learn.microsoft.com/en-us/windows/win32/direct3d12/memory-management-strategies):
  UMA adapters have a single memory segment.
- Public hardware specifications for the Series X and Series S memory sizes
  and bandwidth split, as published by Microsoft in 2020.
- E2 (task #11, report in review) section 7: descriptors are raw addresses,
  and the console memory model is unified.

---

**Evidence level: C.** Documentation and design, with no run against a
title. Section 4.7 and section 5 define what raises it, and the console half
of the model can only be confirmed in stage 3.
