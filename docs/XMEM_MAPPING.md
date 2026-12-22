# XMem memory mapping (N4)

The runner-side implementation of the memory design studied in `E5` and
proved in `V2`: the console has one page table for CPU and GPU memory, and a
title's game virtual address must not be translated by the host.

This page documents the mapping engine, the per-adapter D3D12 heap plan, the
per-range rung policy accepted as ADR 0004, and the runner-side selftest.

The code lives in `include/blackwall/kernel/xmem_mapping.h` and
`src/kernel/xmem_mapping.cpp`. Tests live in `tests/test_xmem_mapping.cpp`.
No title binary, asset, offset or capture is used by either.

## What it does

- **Virtual allocator.** Reserve, commit, decommit and release with 64 KiB and
  2 MiB page sizes. A reservation made at a hint is placed exactly at that
  address or refused: the hint must already be aligned to the page size, an
  unaligned hint is rejected, and the address is never rounded up or shifted.
  A reservation without a hint comes from a high identity arena and is aligned
  to its own page size, so a `Page2MB` reservation can always be committed at
  `Page2MB`. `Commit` does not cross reservation boundaries and neither does
  `Unmap` or `Decommit`: a range that leaves the reservation it started in is
  refused and changes nothing.
- **Physical page frames.** PFNs are 64 KiB frame indices grouped in 2 MiB
  clusters (32 frames). A request for a full cluster (32 pages) is placed in one
  contiguous, cluster-aligned 2 MiB cluster when a whole one is free, and falls
  back to individual frames taken from partially used clusters when none is: in
  that fallback the frames are neither contiguous nor cluster aligned.
  Backing is a pagefile section created on first use, so a 13 GiB logical pool
  costs only the clusters a title touches. PFN 0 is the invalid frame; every
  other frame, including the rest of cluster 0, is allocatable, so the free
  count the store reports is exactly what `AllocatePages` can hand out.
- **Identity mapping.** The address returned to the title is the host address.
  On Windows the page store is mapped at that exact address with
  `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)`. On Linux, where that API set is
  missing, the allocator still reserves at the same address, with
  `MAP_FIXED_NOREPLACE` so the reservation cannot be relocated, and copies page
  contents between the store and private committed pages on map and unmap,
  counting the copies. `MAP_FIXED_NOREPLACE` is a Linux-only flag: where a POSIX
  host does not define it the reservation request is advisory only, so the
  engine refuses to return a relocated address and reports the reservation as
  failed instead. Windows and Linux are the supported hosts.
- **Map, scatter and unmap.** PFNs are mapped one per 64 KiB page. Scatter
  accepts a different PFN per address. The binding table keys on frame and
  view with an alias count: one frame may be bound at several addresses, each
  bind adding a view and one alias, and a write through one view is visible
  through every other on the exact path and on the copy fallback alike.
  Unbinding one view leaves the frame bound at the addresses that remain, and
  a frame the allocator owns returns to the store only when its last view is
  dropped. Unmap preserves the reservation so the range can be mapped again.
  On the copy fallback path the allocator keeps one shared backing page per
  frame keyed by PFN (`shared_backings_`): the first bind creates it and seeds
  it from the store, a later alias maps the same page with no copy, and the
  store copy-back runs once when the last alias unbinds. A whole 2 MiB cluster
  on an exact host that supports the single 2 MiB view is reserved as one
  2 MiB placeholder and mapped with one 2 MiB `MapViewOfFile3` view instead of
  32 64 KiB views; a host without that path keeps the 64 KiB placeholder or
  fallback path. Dropping part of a 2 MiB cluster view splits the placeholder
  back into 64 KiB views for the remaining pages.
- **Metrics.** Per-operation count, total and maximum nanoseconds for reserve,
  commit, decommit, release, map, unmap and scatter. Copied bytes are recorded
  in total and per frame; `BeginFrame`/`EndFrame` roll the per-frame counter.
  Frame aliases are carried too: `aliased_frames` (frames bound at two or more
  addresses right now), `max_frame_aliases` (the most views one frame reached
  since reset) and `alias_bindings_total` (binds that added a second or later
  view of a frame already bound). Issue #937 adds `shared_backing_pages` and
  `shared_backing_pages_total` for the per-frame fallback backing pages, and
  `views_2mb` and `views_2mb_total` for single 2 MiB cluster views, live and
  since reset. ADR 0004 adds per range class:
  `ranges_by_rung[rung][class]`, `bytes_copied_by_class[class]`,
  `refused_ranges` for every refusal and `refused_distinct_ranges` for the ones
  that got a log line.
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

## Console address space reservation (#646)

The default boot path maps the title in-process, so the console layout ranges
share one address space with the runner's window class, CRT heaps, pipe and
driver allocations. The reservation table in
`include/blackwall/runtime/console_reservation.h` and
`src/runtime/console_reservation.cpp`, beside the low-4 GiB cushion module,
reserves the layout at process entry, before any window, device or pipe exists,
and gives each range back when the guest allocation it was held for commits.

| Range | Request | Released when |
| :--- | :--- | :--- |
| `title-image` | the guest title image window `[kGuestBase, kGuestLimit)`, fixed base, `MEM_RESERVE` and `PAGE_NOACCESS` only | the loader commits the guest image in `src/loader/pe_mapper.cpp`, right before the preferred-base allocation |
| `low4g-cushion` | the 512 MiB low-4 GiB cushion of `#526`, allocator-chosen below 4 GiB | the host no-room path in `src/runtime/hle_api.cpp` releases the cushion |

Each row records its range, purpose and outcome (pending, reserved, refused,
released) and the reason of a refusal. One `[Blackwall][console]` line is
written per range with its base, size and result, and one summary line names
every range and its result. A range that cannot be reserved logs its reason and
never aborts the boot, and an answer at the wrong base or outside the low-4-GiB
bound is handed back and refused. The release paths are idempotent: a second
release answers false and calls no allocator. The table reads the public console
address space ceiling (1 TiB) as its bound, and the range sizes are this
project's own rather than a clone's constants.

Behind `BLACKWALL_CONSOLE_RESERVATION` (exact `1`, off by default): with the
switch off no range is reserved and every path is unchanged. On an in-process
`boot` run the entry step resolves in-process from the CLI flags and
`BLACKWALL_IN_PROCESS` before the boot parser and the title profile run; a
child-process run reserves nothing in the parent, and when a profile key turns
in-process off the boot resolver releases the entry reservation before the child
process is created. A safe-mode run leaves the reservation off: the entry step
resolves `--safe-mode`/`--no-safe-mode` and `BLACKWALL_SAFE_MODE` before
reserving, and a profile-only `safe_mode` releases the entry reservation when the
boot resolves safe mode on. The low-4-GiB row delegates to the process cushion
of `#526`, so the device-time ensure finds the entry reservation already held and
no second cushion is taken.

Verified in `test_console_reservation_order` (`cpu` label): over an injectable
allocator the rows are reserved in table order before the first window or device
request, a refused range logs its outcome and does not stop the rows after it, a
wrong-base or above-4-GiB answer is handed back and refused, the release path is
idempotent, and a child-process or switch-off run reserves nothing. A manual
smoke run of `blackwall boot` on the synthetic `default_boot_probe` package with
the switch armed logged the two range lines and the summary before the vfs and
loader lines, mapped the probe at its preferred base with no relocation and
exited cleanly; the same run with the switch unset wrote no
`[Blackwall][console]` line, and `--mode child` with the switch armed wrote none
in the parent. *Honest gaps:* the effect on a real in-process title run (the address layout after the
window, pipe and driver allocations) is not measured; the entry step does not
read a title profile, so a profile-only `in_process: false` reserves at entry
and releases at boot resolution; and the title image range is the whole guest
window rather than a per-title image size.

## Section backing and the dirty-page watch

Two host facts decide how a title's physical memory is served, and both are run
time options (`include/blackwall/kernel/xmem_sections.h`). Neither changes a
default: a run that asks for nothing gets the pagefile section and no watch.

- **Section backing.** Each 2 MiB cluster is a section created on first use. By
  default it is pagefile-backed (`CreateFileMappingW(INVALID_HANDLE_VALUE, ...)`),
  which costs no file and disappears with the process. With
  `BLACKWALL_XMEM_SECTION_DIR` set, or `BLACKWALL_XMEM_FILEBACKED=1`, each
  cluster is a file of exactly 2 MiB in that directory instead, so a title's
  physical memory is isolated from the system pagefile and its space is
  returned the moment the last frame of a cluster is freed: the section is
  closed and the file is deleted, which is the only trimming the store does.
  The directory is made when it does not exist. A directory that cannot be used
  fails the allocation rather than quietly falling back to the pagefile, and a
  process that is killed leaves its section files behind (they are named
  `blackwall-xmem-<pid>-<n>.sec`), because they are deleted on close and not on
  process exit.
- **The read-only dirty-page watch.** `MEM_WRITE_WATCH` is a `VirtualAlloc`
  flag, so it cannot be asked for on a view of a section: without a watch, a
  write the title makes through a physical page is invisible to
  `GetWriteWatch` and a submission cannot know what to copy.
  `BLACKWALL_XMEM_VEH_WATCH=1` (or `XMemSectionOptions::dirty_page_tracking`)
  maps those views read-only and installs one vectored exception handler for
  the process. A write faults on the host's 4 KiB protection page, the handler
  makes the page writable for the faulting thread, records the caller's own
  index for that page - the PFN for the page store, the frame's offset in the
  region for the unified manager - and lets the instruction run again. The
  protection the page gets is the one it had before the watch with write
  access, so an execute or write-copy page keeps its class instead of being
  flattened to read-write, and a page the host refuses to make writable is not
  recorded at all: the fault passes on and the page stays clean. Asking
  for the pages re-arms exactly the pages it reports, so each write is reported
  once and no write is lost. The watch is keyed by address and carries the
  caller's token, so two views of the same physical frame (`MapViewOfFile` over
  one section) are two watched pages with the same token and index: a write
  through either one names that frame once. Overlapping watches on the same
  address share one entry and count their holders: the entry keeps the first
  watch's token and index, and the page stays watched read-only until the last
  holder unwatches it. The granularity reported is the
  console's 64 KiB frame, whatever number of host pages inside it was written.
  A handled write fault moves the process-wide permission epoch once for the
  whole burst of faults rather than once per 4 KiB page; `Watch`, `Unwatch`,
  `Forget` and `TakeDirty` still move it on every call that protects or
  re-arms pages.

The memory layer then tells the GPU side about it. `UnifiedMemoryManager` reports
every allocation, free, mapping, unmapping and dirty answer to a
`XMemChangeSink` (`include/blackwall/kernel/xmemory.h`), with the sink called
with the manager's lock dropped so it may call back in. `gpu::XMemShadowSync`
(`include/blackwall/gpu/coherence.h`) is that subscriber: it keeps one
`ShadowBuffers` entry per mapped range, marks it dirty with exactly the ranges
the memory layer reported - in each view's own coordinates when a physical
region has several views - and drops the shadow when the range is unmapped or
freed. `ShadowBuffers::TakeDirtyRanges` joins those ranges with what the host's
own write watch saw for a private allocation, so one submission copies one list
of ranges whatever kind of memory the title wrote.

Tests are `tests/test_xmem_filebacked_veh.cpp` (the backing and the watch) and
`tests/test_xmem_gpu_sync.cpp` (the notifications and the shadows); neither
needs a GPU and neither uses a title.

## Linux dirty-page watch backend (issue #1009)

The Windows branch takes watched pages read-only and answers the write fault in
a vectored exception handler. Linux is no longer a stub: the watch probes two
mechanisms once per process (`XMemDirtyPageWatch::Probe`, `Backend` and
`BackendName`) and serves the same contract - watch, unwatch, take and forget,
with the caller's token and index, the 64 MiB address shards and the radix
dirty bitmaps - through whichever one the host offers.

- **userfaultfd asynchronous write-protect with `PAGEMAP_SCAN`.** The probe
  opens `/dev/userfaultfd` (falling back to `SYS_userfaultfd`) and issues
  `UFFDIO_API` requesting `UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED`,
  and scans one owned page through `/proc/self/pagemap` with the Linux 6.7
  `PAGEMAP_SCAN` ioctl. Both must be answered or this backend is not selected.
  When selected, a watched range is registered with `UFFDIO_REGISTER` in
  `UFFDIO_REGISTER_MODE_WP` mode and write-protected with `UFFDIO_WRITEPROTECT`;
  a write is resolved by the kernel without a signal, a reader thread drains
  the queued `UFFD_EVENT_PAGEFAULT` write-protect events into the shard bitmap,
  and `TakeDirty` calls `PAGEMAP_SCAN` with `PM_SCAN_WP_MATCHING |
  PM_SCAN_CHECK_WPASYNC` and `category_mask`/`return_mask` `PAGE_IS_WRITTEN`
  to report the written pages and re-arm them in one ioctl. `Unwatch` and
  `Forget` write-enable and unregister the ranges they drop.
- **Fallback: `mprotect` plus a `SA_SIGINFO` `SIGSEGV` handler.** When
  userfaultfd is unprivileged-disabled (`vm.unprivileged_userfaultfd=0`), the
  node or syscall is missing or refused, or the kernel predates the feature,
  the backend is `SignalMprotect`. `Watch` reads `/proc/self/maps` for the
  original protection of every page and drops `PROT_WRITE` with `mprotect`;
  the first write faults, the handler looks the page up in its shard, records
  its dirty bit only after `mprotect` grants `PROT_WRITE` back, and returns so
  the instruction retries. A fault that is not a watched page is chained to the
  previous `SIGSEGV` disposition, and a refused `mprotect` counts a rejected
  fault and changes nothing. A failed `Watch` rolls every page back and erases
  only the entries it inserted, and overlapping watches share one entry with a
  holder count, as on Windows. `ForceXMemDirtyWatchSignalBackendForTest` forces
  the fallback so its path is exercised on hosts whose kernel offers
  userfaultfd.
- **Read-execute code page promotion.** `PromoteCodePages` collapses a mapped
  code range to 2 MiB huge pages with `madvise(MADV_COLLAPSE)` (probed once and
  reported as `Probe().huge_page_collapse`). It is opt-in behind
  `BLACKWALL_XMEM_HUGE_CODE_PAGES=1` (exact `1`, off by default) and refuses a
  range that is not 2 MiB aligned, not a multiple of 2 MiB, or not mapped
  read-execute. `CollapsedRangeCount` and `CollapsedByteCount` count the
  accepted ranges; Windows refuses with `NotImplemented`.

The Linux tests live in `tests/test_xmem_mapping.cpp` and run in the
`test_xmem_mapping_host` target (`linux-safe;cpu`): the Linux arm of
`dirty-watch-protection-counters` (watch, write fault, take, reset, refused
protection, counters, unwatch, range registration) and
`linux-dirty-watch-backend` (probe consistency, the forced fallback, the
opt-in huge page switch and its refusals).

## Per-range rung policy (ADR 0004)

The heap plan above is one per adapter, and on its own it is the wrong
question: a command buffer the GPU reads once and a render target the GPU
writes every frame want different rungs on the same discrete card. ADR 0004
([`docs/plan/adr/0004-xmem-range-policy.md`](plan/adr/0004-xmem-range-policy.md))
therefore chooses the rung per range, and the adapter class becomes a filter
that only decides whether rung 1 exists at all.

The four rungs: 1 custom UMA heap with no copy, 2 default heap with a staging
copy, 3 heap opened over the range with no copy, 4 refused with a log line and
a range that reads back as zeros. `SelectXMemRung` is the decision and
`XMemRangePolicy::Apply` is where a run gets it.

| Range class | Rung on this host | Why |
| :--- | :--- | :--- |
| R1, GPU read once | 3 when `CanOpenExistingHeap` holds, else 2 | the copy is only paid when the open is unavailable |
| R2, CPU and GPU both touch | 3 when the predicate holds, otherwise 2 | a range served a frame late is a bug the title reports; a range left unserved at rung 4 is one it cannot, and the copy is counted either way |
| R3, texture | 2, including a `ROW_MAJOR` one, until M1's `r3-rowmajor-sample` arm runs | the promotion is level C and `XMemRungPolicyOptions::promote_row_major_texture_to_opened_heap` is that arm's result |
| R4, render target and depth | 2 | an opened heap is system memory and cannot hold VRAM; no measurement promotes it |
| R5, protection or commit changes | 2 when the change is per frame or over budget; otherwise 3, then 2 | the budget is `kXMemProtectionChangeBudgetPerSecond`, one change per range per second of runtime |
| R6, everything else | 4 | nothing serves it, and a refusal that shows up in the log is better than a silent zero |

**The adapter filter.** Rung 1 is available on an integrated adapter and not
at all on any other. On an integrated adapter a range whose table rung is 3
takes rung 1 instead: the identity pages are already GPU-visible there, the
conditions are the same ones, and the custom heap costs nothing to open, so
the substitution changes the cost and not the contract. Rows whose table rung
is 2 stay on rung 2, and because the plan reports `needs_staging_copy=false`
on a UMA adapter they copy zero bytes there.

**The predicate** is `CanOpenExistingHeap`, clauses P1 to P8 in ADR order, and
it returns the failed clause by name (`P6-cross-adapter-flag`), which is what
the rung 4 line carries. P1 needs `XMemAdapterMemoryInfo::has_device13` or a
whole allocation; `D3D12Backend::Initialize` now queries `ID3D12Device13` for
`D3D12AdapterInfo::supports_device13`, and the runner copies it into the
adapter info. P8's ceiling is `kXMemExistingHeapCeilingBytes` (4 GiB), the
value the probe did not cross.

**A refusal is visible.** `XMemRangePolicy` writes one line per distinct
`(base, size, class)` and once per class, never once per use, and the log is
capped at `kMaxRefusalLogLines` with one summary line past it; the counters
keep counting. A runner that never sets a log sink records the decision and
writes nowhere, so a library user gets no output they did not ask for.

**A refusal can be served by rung 3 for real.** `XMemOpenedHeap` opens a heap
over a committed, 64 KiB aligned range with
`ID3D12Device3::OpenExistingHeapFromAddress`. `blackwall xmem-selftest` runs
it over the engine's own identity range, not over a probe region, and prints
`ok` with the heap description or `refused` with the HRESULT. On the RX 6750
XT and on WARP it opened a `type=4 cpu=3 pool=1` heap over the identity range,
which is the rung 3 mechanism working in the runner rather than only in the
probe.

**Amendment to P7 (R2 is servable).** P7 as accepted refused a range with
`gpu_writes` set, and R2 is by definition a range the GPU writes, so no R2
range could reach the R2 row and the row could not be served at all. P7 as
amended reads the binding and nothing else: an RTV, a DSV or a UAV refuses,
`gpu_writes` does not. An R2 range therefore takes rung 3 when
`CanOpenExistingHeap` holds (rung 1 on an integrated adapter, where the
identity pages are already GPU-visible) and the staging copy when it does not,
and the bytes of that copy are counted per class. R2 never takes rung 4 for
want of the opened heap. The C2 cost of the copy is real: the title reads the
previous frame's bytes, and M1's `r2-rung3-faults` arm is the measurement that
would move this row again.

## Runner integration

The engine is a switch that is off. `Emulator` builds an `XMemRuntime` only
when `EmulatorConfig::enable_xmem_mapping` is set (`blackwall boot ...
--xmem-mapping`); with the switch off the runtime object is never created, no
adapter is queried and no log line is printed, so `blackwall boot` behaves
exactly as before. When it is on, `BootPackage` classifies the host adapter,
selects the heap plan and logs it:

```
[Blackwall][xmem] mode=exact-host-va adapter=... class=discrete heap=discrete-staged staging=yes rungs=per-range-adr0004
```

`Emulator::XMem()` returns `nullptr` while the switch is off.

`blackwall xmem-selftest` runs the acceptance checks in the runner binary and
is the only other entry point: adapter classification, a real D3D12 heap
created with the selected plan, a 2 MiB identity range with read-back, and a
two-page scatter round-trip. It prints the mapping mode, heap plan,
page-operation counts, average page-op cost and copied bytes. It then walks
one synthetic range per class through `SelectXMemRung` on this adapter, prints
the rung, whether the GPU reads the identity pages and the copied bytes for
each, prints a `range-policy` summary with the rung counts and the refusal
counters, and attempts the rung 3 open over its own identity range. Refusal
lines are written to the same output, so a run shows the refused ranges rather
than only their absence.

## The physical-page alias pool

The console lets two placements in one heap share bytes, and the only rule that
makes that legal is the page table's: the two virtual pages may overlap when they
resolve to the same physical frame. `XMemPageRegistry` therefore records more
than a range's address when the registrant knows its frames:
`RegisterPages(base, size, frames, frame_bytes, kind, gpu_visible)` stores one
frame per page, refuses a list that does not describe exactly the range's pages,
and `PageFrame(va)` answers the frame behind the page that holds an address (or
`kXMemInvalidPfn`). A range registered by address alone, which is what a host
heap is, has no frames and aliases nothing.

`PlanAliasPoolPacking(registry, resources, options, out)` is the decision layer
over that table. It first-fits the resources, in the order given, into heaps of
`options.heap_bytes`:

- a page may be shared only when the frame the resource names and the frame the
  heap already holds are the same nonzero frame;
- a heap offset is a multiple of the resource's alignment, and a resource that
  runs past the heap's end is tried in the next heap;
- a resource the registry does not fully back shares nothing, so it takes a heap
  of its own rather than being placed over pages it cannot prove;
- past `options.max_heaps` the remaining resources are refused instead of
  placed where their pages do not alias.

The plan names the heap and offset of every placement, the bytes each one shares
and the bytes the occupied heaps cover. It makes no host call: creating the
heaps and placing the resources is the caller's work, and the shim does not do
it yet.

## Existing-heaps probe

`blackwall xmem-selftest --existing-heaps` opens a D3D12 heap over a committed
`VirtualAlloc` region and over a pagefile section, and records what Win32
refuses while the heap stands. `--large` adds the two section rows above 4 GiB.

The boundary between the two rows is host commit charge, not a limit inside the
API. Two clean runs on WARP (Microsoft Basic Render Driver) on Windows 11 24H2
reproduce the same pair:

| Row | Size | Result, two clean runs |
| :--- | :--- | :--- |
| `section-sec-commit-4095mib` | 4293918720 bytes | opens, `open_us` 188.6 to 223.2 |
| `section-sec-commit-4096mib` | 4294967296 bytes | `CreateFileMapping` refused, `0x5AA` (`ERROR_NO_SYSTEM_RESOURCES`) |

A run taken while another process on the same host was also committing a 4 GiB
section gave the opposite pair: 4095 MiB failed at `CreateFileMapping` with
`0x5AA`, and 4096 MiB created the section and was refused by the heap open with
`0x80070057` in 36.6 us. Two outcomes with two causes: at 4095 MiB the section
needs about 4 GiB of commit and fails when the host cannot supply it, and at
4096 MiB a section can exist while the open still refuses it. Which one appears
depends on what else is committing at that moment.

On the software adapter the section is pagefile-backed, so this is a host commit
limit, not a device limit. The same rows have not been run on a GPU adapter: each
needs 4 GiB of pagefile and is left to whoever asks for it. A row here samples a
boundary, it does not fix a constant.

A `CreateFileMapping` failure caused by commit pressure is counted as `failed` in
`probe-summary`, which reads like a defect in the probe. It is the host refusing
a commit, not the code being wrong.

## Frame ownership

`Commit` allocates frames from the page store and the allocator owns them: they
return to the store when the binding goes away through `Unmap`, `Decommit` or
`Release`. `Map` and `MapScatter` bind caller-supplied frames, and those stay
the caller's to free. `Decommit` and `Unmap` reject a range that leaves the
reservation it started in, exactly like `Commit`. `Release` always drops the
whole reservation that contains the address, whatever its `size` argument says;
the address is looked up by containment, so any address inside the reservation
selects it, not only its base.

**Invariant.** A physical frame is in one of three states: bound at one or more
addresses (the frame table holds its alias count, the number of live views),
free in the store, or retained after a platform unbind failed, which means
allocated, owned by nobody and never reissued. Two properties hold everywhere:

1. a frame is never bound to an address and free in the store at the same time;
2. a frame is never free in the store while a platform view of it is still
   mapped at a live address.

The third state is reachable, deliberately, on the rollback path of a failed
multi-page bind and in a teardown: the frame is already allocated and no address
can be told to drop its view, so handing the frame back would let a later bind
take the same 64 KiB frame while a platform view of it is still mapped. A
bounded leak is taken over that. A frame with several live views is not in that
state: its alias count keeps it allocated until the last view drops, and a
failed unbind retains the frame for every remaining view as well.

The invariant holds on the failing paths too. When a multi-page `Map`,
`MapScatter` or `Commit` fails part way, the pages it already bound are rolled
back and the frames that returned to the store are freed once, in a single batch:

- a page whose unbind succeeds gives its frame back to the store for `Commit`,
  and leaves it with its owner for `Map` and `MapScatter`;
- a frame that was never bound goes back to the store;
- a page whose unbind **fails** loses its binding, so a failed call never leaves
  an address reporting a mapped page, and its frame is deliberately **not**
  returned to the store: it stays allocated and is never reissued, because the
  store must not give an address's page contents to a second address.

`Release` makes the same decision while dropping the whole reservation: a page
whose unbind fails loses its binding and keeps its frame allocated. The frame is
retained, never handed back to the store, on every platform. What the address
space does depends on the path. On an exact-host Windows reservation the release
of that address fails as well, so the placeholder and its reservation are not
released and the address range leaks with the frame. On a non-exact Windows
region the region release succeeds, and on Linux the `munmap` succeeds: both
reclaim the address space and leave only the frame allocated. Either way it is a
bounded leak, taken over a frame that two addresses would alias.

The decision is a pure function, `blackwall::detail::FramesToFree`. It takes a
list of per-frame outcomes - whether the allocator owns the frame, whether it was
bound, whether its unbind succeeded, and whether the frame must stay allocated
because another live view still binds it or because its frame table entry is
retained - and returns the frames to free. It calls no platform function, so
every combination is covered by a unit test even though the platform failures
themselves cannot be forced from a test. Every path that drops a binding builds
that list and uses the same function: the rollback of a failed `Commit`, `Unmap`,
`Decommit`, `Release` and the destructor. Each batch marks the frames that still
have a live view or a retained entry after the whole batch ran, never per view,
so one `Unmap` that drops two views of one owned frame frees the frame once and
one `Unmap` that drops one of two views keeps it. The function also decides that
a PFN appears in the batch at most once, and decides it conservatively: an
occurrence that says "keep allocated" keeps the PFN out of the batch for every
occurrence of it. That is required, not cosmetic, because the store rejects a
whole batch that repeats a frame and the never-bound frames would be lost with
it.

A 2 MiB page needs one whole free 2 MiB cluster. Unlike the store's 64 KiB
`AllocatePages`, there is no fallback to fragmented frames for `Commit` with
`Page2MB`: if the free frames exist but no whole cluster is free, the commit
fails with `OutOfMemory`. On an exact host that supports it, a `Page2MB`
reservation takes one 2 MiB placeholder per cluster and `Commit` maps one
whole-cluster 2 MiB view (`MapClusterAtIdentity`); the metrics count it as one
`views_2mb`. On every other host the same cluster keeps the 64 KiB path and the
view counter stays zero. Unmapping part of a 2 MiB view splits the cluster back
into 64 KiB placeholder views for the remaining pages, so partial `Unmap` and
`Decommit` keep their 64 KiB contract.

## Guest allocation failure reporting (issue #843)

A failed guest `XMemVirtualAlloc` on the `xgameruntime` shim is counted once
and reported on stderr only. The shim increments one failure counter and keeps
the last host error code the failed `VirtualAlloc` reported, exposed through
`BlackwallXMemVirtualAllocStats` (`XMEM_VIRTUAL_ALLOC_STATS`: `Failures` and
`LastHostError` in `include/blackwall/gdk/xgameruntime_abi.h`). Both failure
branches, the general path and the aligned retry path, take this route: they
print their `XMemVirtualAlloc FAIL` line to stderr and add no artifact to the
process working directory. The shim writes no relative debug log for a failed
guest allocation; a run reads the count and the last error from the statistics
path instead. Verified device-free in `tests/test_xgameruntime_abi.cpp`: two
forced host failures (an unaligned commit address and a reservation past any
host range) each move the counter by exactly one, leave the last host error
set, print their stderr line, and leave the test working directory empty.

## Limits

- The selftest is not a title run. It proves the mapping engine and the heap
  selection, not AAA title memory behaviour.
- 2 MiB pages are allocated and tracked as clusters. On an exact host that
  supports the mapping API set, a whole 2 MiB cluster is one 2 MiB placeholder
  and one 2 MiB view (counted in `views_2mb`); on a host that does not support
  it, the same cluster keeps the 64 KiB placeholder or fallback path. A partial
  `Unmap` or `Decommit` of a 2 MiB view demotes the cluster to 64 KiB views,
  which is counted as the 2 MiB view being released. `DescribeSpan` expands a
  2 MiB cluster view the span touches into its 32 individual 64 KiB views
  before describing the span, because the F71 section promotion swaps each
  64 KiB page's view with its own placeholder, so a `Page2MB` commit is
  promotable instead of refused. A split the store refuses part-way is rolled
  back to the whole cluster view, and an allocator torn down with a demoted
  cluster releases all 32 split 64 KiB placeholders.
- One frame can be bound at several addresses through the alias count, but
  `Commit` still allocates fresh frames: a second view of a committed frame is
  added by `Map` or `MapScatter` naming its PFN, and there is no separate
  commit-alias form. On the exact path the views share the frame's section
  pages, so a write through one view is visible through every other.
- The copy fallback still copies through the store on first bind and on the
  last unbind, but every alias of a frame shares one backing page keyed by
  PFN, so a write through one alias is visible through every other and the
  store copy-back runs once when the last alias unbinds. The shared backing
  page belongs to one allocator: two allocators over the same store do not
  share a fallback backing page. A host without the 2 MiB view path still uses
  the 64 KiB fallback pages for `Page2MB`.
- **The allocator destructor copies bound fallback pages back to the store.**
  On a host without exact-host-VA the page contents live in the frame's shared
  backing page at the identity address. Before the `XMemVirtualAllocator`
  destructor drops the last still-bound fallback view of a frame through
  `DropPageView`, it copies that shared page back to the store through the same
  `CopyPageToStore` path `UnbindPage` uses and records the copied bytes in
  `XMemMetrics`. Earlier aliases of the same frame drop their views without a
  copy, and a page already unbound is no longer in the binding table, so it is
  not copied a second time. An exact-host-VA
  view maps the store's own section, so the store already holds its bytes and
  teardown makes no copy on that path. If the store refuses a teardown copy the
  failure is recorded in `XMemMetrics` (`failed_copies_total`) and the view is
  still dropped; the destructor cannot report or retry, so those bytes are lost.
  The engine is class B, opt-in behind `--xmem-mapping` and off by default, so
  no current title path reaches this engine.
- The dirty-page watch is a run-time option and costs a fault per host page
  per ask: the first write to a page after it was watched, or after its pages
  were reported, traps into the handler (on the Linux userfaultfd backend the
  write is resolved by the kernel and the take costs one `PAGEMAP_SCAN` walk
  per watched run instead of a signal). It is off by default for that reason,
  and a title that writes a large range every frame pays one fault per 4 KiB of
  it. The handler is installed once for the whole process and is not removed,
  and a watch only sees writes from threads of this process: a debugger or a
  second process writing the memory is not reported. A page that cannot be
  protected, or a reported page that cannot be re-armed, is counted
  (`PageFailureCount`) rather than throwing, so an unwatchable view degrades to
  the unwatched behaviour. A write fault the host refuses to make writable is
  counted as a rejected fault (`RejectedFaultCount`), passes on unchanged and
  records nothing, so the dirty journal never names a page the guest could not
  write. The permission epoch a handled fault moves is batched to one bump per
  burst, so a cached region answer that still says read-only can outlive the
  first fault of the burst until the next explicit protection change or take;
  the stale answer is the conservative one. On Linux the userfaultfd backend
  also depends on the running kernel accepting `PAGEMAP_SCAN` and the two
  write-protect features: a host that answers only one of them falls back to
  the `mprotect` plus `SIGSEGV` path, which is the path the Linux CI lane
  exercises on a runner where unprivileged userfaultfd is disabled. The
  Linux signal handler takes the page's shard mutex, the same way the Windows
  vectored handler does, so a fault taken while the faulting thread already
  holds that shard's mutex would not be answered. Code page promotion
  (`BLACKWALL_XMEM_HUGE_CODE_PAGES`) is Linux only and its effect is reported
  as counters, not as a measured frame-time delta.
- `BLACKWALL_XMEM_VEH_WATCH`/`BLACKWALL_XMEM_FILEBACKED` are read by the store
  and the unified manager when they are constructed, and by the guest XMem
  allocator per guest allocation (issues #847 and #942). The switches are
  stamped on each routed guest allocation's range descriptor only when set, the
  armed state is logged once, and armed allocations are counted in the router
  stats: the watched range is registered with the dirty watch and reported as
  `watched_ranges` and `watched_range_bytes`, and the file-backed flag as
  `armed_file_backed`. A routed guest allocation with the watch armed now
  protects each mapped section view's 64 KiB frames page by page under the
  dirty watch, counts `protected_ranges`, `watched_bytes` and
  `protection_failures` in the router stats, and unwatches and unregisters on
  unmap and free; a refused protection leaves the view writable and counted
  rather than failing the mapping. With the file-backed switch armed the guest
  physical-page section is created in the unified manager's configured
  directory and a refused file-backed section falls back to the pagefile and
  counts `file_backed_fallbacks`. Still not covered: a retail title run, a
  directory refusal caused by a full disk rather than an unusable path, and
  hardware measurements of the watch's fault cost on the guest path; the guest
  frame address remains synthetic, so the live probe still refuses it and the
  shim page table serves the allocation.
- The existing `xgameruntime` / `xmem.dll` shim page table remains in place and
  still answers every guest XMem call. Issue #638 wires a guest allocation's
  range descriptor into the per-range policy behind `BLACKWALL_XMEM_OPEN_HEAP`
  (off by default), issue #847 routes every guest allocation through the policy
  on rungs 1 and 2 whenever the mapping engine is on (`BLACKWALL_XMEM_MAPPING`,
  published by `--xmem-mapping`), and issue #767 installs the live
  existing-heaps probe on that path: the d3d12_xs shim registers the process
  D3D12 device, the first rung 3 decision probes `D3D12_FEATURE_EXISTING_HEAPS`
  and `ID3D12Device3` once per device, and the support answer is cached per
  device. A range must be a committed, 64 KiB aligned host range; a null
  device, unsupported feature, missing interface or refused open leaves the
  range on the current shim path and is counted. The guest allocation's
  synthetic frame address is not a host address, so the live probe refuses it
  and the shim path serves the allocation, as before.
- Per-frame copied bytes are rolled by the caller. There is no frame boundary
  hook in the current guest loop.
- The per-range policy decides and counts, and the guest router is the one path
  that feeds it a guest allocation. The live probe's support answer is cached per
  device, so a device that does not report existing heaps answers `Unsupported`
  on every later range without another platform call.
- Part B adds one placed-resource path over an opened XMem heap in the d3d12_xs
  shim behind the same `BLACKWALL_XMEM_OPEN_HEAP` switch. It opens the heap only
  when the cached probe reports existing heaps, creates the placed resource with
  `D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER` for P6 and only for a buffer or a
  `ROW_MAJOR` texture for P5, and falls back to the existing copy path (ordinary
  host heap or committed resource) on any refusal. The placement stats expose
  `OpenedHeapPlacedResources`, `OpenedHeapPlacementRefusals` and
  `OpenedHeapPlacementFallbacks`; the positive path needs an adapter that reports
  existing heaps (verified on WARP and on the RX 6750 XT hardware adapter on this
  host), while a host that does not report the feature exercises the counted
  fallback.
- R2 takes rung 2 where `CanOpenExistingHeap` fails, per the amended P7 above;
  that copy breaks C2, so a title that reads a range the GPU wrote in the same
  frame reads the previous frame's bytes until something fences it. R3 stays
  level C on rung 2 until M1's `r3-rowmajor-sample` arm runs.

## Guest allocation routing (issue #638 and #847)

The policy decided and counted but served no guest call. `XMemGuestAllocationRouter`
(`include/blackwall/kernel/xmem_mapping.h`, `src/kernel/xmem_mapping.cpp`), owned
by `XMemRuntime` as `GuestAllocations()`, is the guest-facing wiring. It makes
no platform call: the existing-heaps probe is injected as an
`XMemGuestHeapOpenFn`, and `XMemProbeOutcome` is the probe's vocabulary.

- **The switches.** `XMemSwitchIsOn` is the shared parser (on when the value is
  non-empty and not exactly `0`); `XMemOpenHeapSwitchIsOn` keeps that rule under
  its old name for `BLACKWALL_XMEM_OPEN_HEAP` (off by default). The runner
  publishes `BLACKWALL_XMEM_MAPPING` from `--xmem-mapping` (`1` on, `0` off)
  and the `xgameruntime` shim enables the router when that switch or
  `BLACKWALL_XMEM_OPEN_HEAP` is on. With the router disabled `Route` returns an
  unobserved `Unchanged` route and calls neither the policy, the metrics nor the
  probe, so a run with the engine off behaves exactly as before. With the
  engine on and `BLACKWALL_XMEM_OPEN_HEAP` off, rungs 1 and 2 are still decided
  and counted and a rung 3 decision is recorded and falls through with no
  opener installed (`probe=missing`), because the heap rung stays behind the
  open-heap switch.
- **The route.** With the switch on the guest allocation's descriptor is
  completed as one whole allocation when the caller left both allocation fields
  zero, then fed to `XMemRangePolicy::Apply`. The policy counters record the
  rung and, for rung 2, its copied bytes in the range class.
- **Rung 3.** The range is offered to the injected probe. `Ok` fills
  `XMemGuestHeapPlacement` (base, size and the probe's opaque heap handle) and
  the route action is `OpenedHeap`; `Refused`, `Unsupported`, `Skipped`, `Failed`
  or a missing probe leave the range on the current shim path (`FellThrough`)
  and count the outcome in the router stats. `XMemAllocatePhysicalPages` installs
  `MakeXMemLiveHeapOpener()` when the switch is on and no opener is set; the live
  opener reads the registered process device, opens a heap over a committed host
  range when the cached support answer is `Ok`, and otherwise returns the cached
  non-Ok outcome. `XMemLiveProbeStatsSnapshot()` exposes fresh device probes,
  cache hits, open attempts and open outcomes.
- **Other rungs.** Rung 1, 2 and 4 are recorded (`CustomUmaHeap`, `StagingCopy`,
  `Refused`) and fall through to the current shim path unchanged. A range that
  cannot open a heap stays on rung 2 and is counted in both the policy metrics
  and the router stats. Every observed call records the rung, the placement and
  the action: the placement is the probe's opened heap (`base`, `size` and `heap`)
  on an accepted rung 3, and the range's own base and size wherever the page
  table serves it, including a refused probe and a refused rung 4 range. The
  shim's `guest-route` trace line carries the placement (`placement=base+size`,
  `heap=yes|no`), the rung and the action beside the armed watch and backing.
- **The section options (issues #847 and #942).** `MakeXMemGuestAllocationDescriptor`
  takes an `XMemSectionOptions` and stamps `dirty_page_watch` and
  `file_backed_sections` on the descriptor only when the options set them. The
  shim reads those options per guest allocation from
  `XMemSectionOptionsFromEnvironment()` (the unified manager keeps its own
  once-built options), logs the armed state once
  (`guest-allocation options watch=... backing=...`) when either is set, and the
  router counts an armed allocation in `armed_dirty_page_watch` and
  `armed_file_backed`. An allocation with the watch option registers its range
  with `XMemDirtyPageWatch` and reports it on the existing `Stats` as
  `watched_ranges` and `watched_range_bytes`; the router answers
  `WatchedRangeCount()` and `IsRangeWatched(base, size)`.
- **Guest section protection and backing (issue #942).** A routed guest
  allocation whose descriptor carried the watch arms its `XMemSection`. After
  `XMemMapPhysicalPages` creates a section view, it registers the mapped view
  range with `XMemDirtyPageWatch` and protects each 64 KiB guest frame page by
  page under the allocation's frame base token and the frame's section index;
  the router counts each protected range and its bytes as `protected_ranges`
  and `watched_bytes`, and a refused `Watch` leaves the view writable, counts
  `protection_failures` and still returns the mapped view (the no-throw
  degradation). Unmap, `XMemUnmapPhysicalPages` and `XMemFreePhysicalPages`
  unwatch the view and unregister both the view range and the allocation range,
  and a free with the view still mapped drops the view's watch registration as
  well. With the file-backed switch armed, `XMemAllocatePhysicalPages` creates
  the guest physical-page section through the same `CreateSectionBacking`
  options and directory the unified manager uses; a refused file-backed section
  falls back to pagefile backing and counts `file_backed_fallbacks`, while a
  successful file-backed section counts `file_backed_sections`. With both
  switches off the section is the pagefile-backed, unwatched section it was and
  no new counter moves. `BlackwallXMemGuestSectionStats` and
  `BlackwallXMemGuestTakeDirty` in `src/shims/xgameruntime_shim.cpp` expose the
  counters and the dirty frame indices.
- **The guest call.** `XMemAllocatePhysicalPages` in
  `src/shims/xgameruntime_shim.cpp` calls the router when the switch is on, with
  a descriptor built from the allocation's page range and section commitment;
  with the switch off the block is not entered.

`tests/test_xmem_mapping.cpp` covers the switch parser and spelling, the
switch-off no-op, an openable synthetic allocation taking rung 3 with the probe
reporting `Ok` and the placement recorded, the integrated rung 1 path leaving
the probe uncalled, rung 2 for the ceiling (4 GiB inclusive, one 64 KiB page over
it rung 2), alignment, empty, uncommitted, GPU-write-target and R4 ranges with
the copy bytes counted, every non-accepting probe outcome and the missing-probe
fall-through, the R6 refusal and log, the live opener with no process device,
the live support probe cached per device on a WARP device, opening over a real
committed 2 MiB range when the feature is reported, and a refused range leaving
the route on `FellThrough`, plus `XMemRuntime` owning the router. Issue #847
adds `guest-route-placement-every-rung` (rungs 1, 2, 3, a refused probe and a
refused rung 4 range each record rung, placement and action, and the refused
range falls through with a count), `guest-route-descriptor-options` (the
`XMemSwitchIsOn` spelling and the descriptor flags on, off and both) and
`guest-route-armed-watch` (an armed allocation registers its range with the
dirty watch and reports it in the router stats, while an unarmed descriptor
arms and counts nothing), `guest-route-protection-counters` (the router's
protected range, watched byte, protection failure and file-backed counters)
and `dirty-watch-protection-counters` (a protected range counts, a write
faults and is reported and re-armed, a refused protection counts a page
failure, and a range registers and unregisters). `test_xmem_filebacked_veh`
covers the shim route itself: a watch-armed routed allocation protects its
mapped section view, a write faults and is reported and re-armed, an unmap and
a free unregister and unwatch the ranges with the counters moving; a
file-backed section lands in the configured directory, a refused directory
falls back to the pagefile and counts the fallback, and switches off leave
every counter unchanged. The Linux
`test_xmem_mapping_host` build compiles `src/kernel/xmem_existing_heaps.cpp`
too because the router reads the probe outcome names. `tests/test_xmem_existing_heaps.cpp`
covers the placed-resource path over the opened heap and the counted fallback
on a host that does not report the feature. Not verified: a placed resource over
an opened heap on a hardware adapter that reports existing heaps, or a
frame-time or residency effect of the wiring. Those need a hardware adapter and
are left to the hardware measurement gate.

## F71: dynamic section promotion (a fourth rung over a backing the runner named)

Rung 3 opens the heap over the identity views whole, and what it opens is
`SHARED_CROSS_ADAPTER` and closed to a second open. F71 adds the rung under it:
a span the heap plan selected is promoted into a dedicated section of the
runner's own - `CreateFileMapping2`, `SEC_COMMIT`, one 64 KiB page per span
page - and the heap is opened over that section with
`ID3D12Device3::OpenExistingHeapFromFileMapping`. From the promotion on the
identity views and the heap are the same pages, so there is no sync between
them to get wrong, and the section is a named backing a second open can share.

The protocol, in `src/kernel/xmem_section_promotion.cpp`:

1. Every page of the span, primary views and aliases alike, is protected
   `PAGE_READONLY`; the promotion's session is on the stall handler's list
   before the first page is, so no write fault can arrive unrecognized.
2. The handler stalls a writing thread until its page's copy into the section
   and its placeholder swap are done, so no write is lost and no read of the
   copy sees a torn page.
3. Each page's bytes are copied into the section and its views are swapped
   atomically: `UnmapViewOfFile2` hands the placeholder back and
   `MapViewOfFile3` with `MEM_REPLACE_PLACEHOLDER` maps the section's own view
   into it, so the address keeps meaning the same bytes.
4. A page is released to its writers only after its own swap, so a write that
   landed during the copy landed in the section itself.

Every failure rolls the span back: each touched page's current bytes are
copied out of the section into the store page (a remap the store refuses falls
back to the section's own view, so the address always shows coherent bytes),
the span goes back to writable, the writers are woken, and the ordinary
`OpenExistingHeapFromAddress` open runs exactly as before. `Unpromote` runs the
same protocol in reverse when a heap open refused a promoted section.

Switches: the path only engages where `BLACKWALL_XMEM_OPEN_HEAP` (off by
default) already asked for a heap over the page store, and
`BLACKWALL_XMEM_PROMOTION=0` refuses the promotion rung on top, leaving the
rung 3 open alone. Verified in `test_xmem_section_promotion`: the plan's
refusals (including an address the request names twice), a promoted span read
and written through its identity addresses and its section, a concurrent
writer whose pages are never torn, an alias promoted with its primary and
unpromoted back with its bytes, and the promoted section opened as a real heap
where the host supports existing heaps. Not verified: console silicon, and a
title driving the path (ADR 0003).
