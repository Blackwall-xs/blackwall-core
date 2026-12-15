# 0004 - XMem per-range memory policy

Date: 2026-12-06
Status: accepted

## Context

N4 shipped the mechanics of three ways to put a title's memory where the GPU
can read it, plus a copy path, and chose between them with one value: the
adapter class. `SelectXMemHeapPlan` (`include/blackwall/kernel/xmem_mapping.h`,
`XMemHeapPlan`) returns one plan per adapter, so a discrete card sends every
range down the staging copy and an integrated one sends every range down the
custom UMA heap. That is the wrong dimension. On a single discrete card, a
command buffer the GPU reads once and a render target the GPU writes every
frame want different rungs, and the adapter cannot tell them apart. Without a
rule per range the runner has one heap plan per adapter class and no way to
say which range may take the copy-free route.

Three inputs fix the bounds this decision cannot cross:

- The identity conditions C1, C2 and C3 in
  [`xmem-identity-conditions.md`](../xmem-identity-conditions.md). C1 is the
  address honoured or the call failed, C2 is the bytes the title writes being
  the bytes the GPU reads, C3 is one region with one protection and one commit
  state. Every rung below keeps C1; C2 and C3 are what separate them.
- The existing-heaps probe published as PR #42 on `n/xmem-existing-heaps-probe`
  in `blackwall-core`, run on an RX 6750 XT and on WARP on Windows 11 24H2.
  It is the only source of numbers for the opened-heap rung.
- ADR 0002. Nothing here comes from a reference build; the numbers are ours
  and the limits are Microsoft's documented ones.

Evidence levels are the ones in [`re/README.md`](../re/README.md): **A**
measured here, **B** consistent evidence, **C** one observation.

The four rungs:

1. **Custom UMA heap, no copy.** `D3D12_HEAP_TYPE_CUSTOM` with `WRITE_BACK`
   and `MEMORY_POOL_L0`, the GPU reading the pages the CPU wrote. Only an
   integrated adapter can serve it.
2. **Default VRAM heap, staging copy.** The page store is copied into a
   default heap, and back where the title reads what the GPU wrote. C1 holds,
   C2 is broken on purpose and the copied bytes are counted.
3. **Existing heap opened over the title's pages.**
   `OpenExistingHeapFromAddress`, or `OpenExistingHeapFromAddress1` for a
   subrange on Windows 11 24H2 and later, with a placed resource over the
   region. No copy. The memory stays in system memory, so on a discrete card
   the GPU reads it over PCIe.
4. **Zeros with a loud log.** No rung serves the range, the range is left
   unserved and therefore reads back as zeros, and the runner writes one log
   line naming the clause that failed. The alternative, a silent copy or a
   silent zero, hides a wrong answer from the person debugging it.

## Decision

**The rung is chosen per range.** The adapter class becomes a first filter and
nothing more: on an integrated adapter rung 1 is available to every class that
passes its conditions, and on a discrete adapter it is not available at all.
After that filter the range class and a predicate decide. The decision is
expressed as one function, and the rest of this ADR is the content of its
table and of its predicate:

```cpp
XMemRung SelectXMemRung(const XMemRangeDescriptor& range,
                        const XMemAdapterMemoryInfo& adapter,
                        std::string& out_reason) noexcept;
```

### The mapping

| Range class | What it covers | Rung | Evidence | The measurement that would change it |
|---|---|---|---|---|
| **R1, GPU read once** | command buffers, constant data, index and vertex data written once and read by the GPU | 3 when `CanOpenExistingHeap` holds, else 2 | **A** for the choice and for the open cost, from the 60 s arm below; one discrete host | the arm `r1-rung2-vs-rung3` has run: 45.7 against 12.0 rendered fps, 0 against 128.0 MiB copied per frame, 32 against 23,560,261 page faults. A second discrete host, or the same arm on an integrated adapter, is what could contradict it |
| **R2, CPU and GPU both touch** | frame data, world stream, dynamic buffers, anything the title reads after the GPU writes | 3 when `CanOpenExistingHeap` holds, else 2 | **A** for the choice and for the copy rung 2 takes, from the 60 s arm below; one discrete host | the arm `r2-rung3-faults` has run: 51.0 against 11.6 rendered fps, 0 against 128.0 MiB copied per frame, 29 against 22,741,064 page faults and no readback stall. Trim and eviction of the opened heap are still unmeasured |
| **R3, texture** | sampled textures, including any tiled or swizzled layout | 2. 3 only for a `ROW_MAJOR` sampled texture, and only after the arm below | **A** for the layout refusal, **A** for the choice on a `ROW_MAJOR` texture from the 60 s arm below; one discrete host | the arm `r3-rowmajor-sample` has run: 69.4 against 11.8 rendered fps and 14.410 against 84.444 ms mean, so sampling cost fell rather than rose. A tiled texture is still refused by P5, and no run changes that |
| **R4, render target and depth** | any range with an RTV, a DSV or a UAV the GPU writes | 2 | **B**, from the documented system-memory-only limit of the opened heap | none planned: the rung cannot hold VRAM, so no measurement can promote it |
| **R5, protection or commit changes** | ranges the title protects, decommits or frees while the runner holds them | 2 when the change is per frame; 3 when the changes per run stay under `kProtectionChangeBudget` | **A** for the teardown cost, **C** for the budget | the per-frame cost of a forwarded protection change, which no run has taken. No arm covers it: M1 names `r1-rung2-vs-rung3`, `r2-rung3-faults` and `r3-rowmajor-sample`, and none of the three forwards a protection change. Promote a per-frame class to 3 only after a protection-change run exists and its per-change cost falls under one frame's budget |
| **R6, everything else** | a range that is not R1 to R5: no class above claims it, whether or not it passes `CanOpenExistingHeap` | 4 | **A**, from the probe rows that were refused | a probe row that opens the failing case, which is how each refusal stops being a refusal |

**One class per range, and the order that makes it so.** A range belongs to
one class and no more: the first row above that claims it, with R6 as what is
left over after R1 to R5. The order carries weight for exactly two rows,
because R4 and R5 are recognised by facts that also fail the predicate — an R4
range carries an RTV, a DSV or a UAV, so it fails P7, and an R5 range that
changes protection per frame fails P4. Both are claimed before R6 is tried, so
both take rung 2, and neither is refused at rung 4 for failing a clause of a
rung its own row never asked it to reach. That is why the R6 row reads "not R1
to R5" and never "fails the predicate": read the other way, two rows would
describe the same render target and disagree about its rung.

Two consequences an implementer needs:

- **The class arrives on the descriptor.** `XMemRangeDescriptor::range_class`
  is the caller's answer and defaults to `R6Other`, and `SelectXMemRung`
  switches on it with one case per class and R6 as the last case. The overlap
  above is a defect in this text and not in the shipped code, and the code is
  safe only because a classifier that decides the class from the predicates
  does not exist yet; one written from the R6 row as it read before this
  correction would send every R4 range to rung 4 instead of to its rung 2
  copy.
- **A refused range is not a misclassified one.** A range takes rung 4 either
  because no class claims it, in which case no clause failed and `out_reason`
  says so, or because its own class could not reach rung 3, in which case the
  log names the clause in `out_failed_clause`. The two lines say different
  things and the log keeps them apart.

Two rules hold the table together:

- **A copy is taken only where the table names it, and both directions are
  counted.** R2 is served by rung 2 when the predicate fails because the title
  reads what the GPU wrote, and rung 2 copies up and back; `bytes_copied_frame`
  counts both directions per class, so the copy is visible in the metrics
  rather than hidden behind the class. R2 reaches rung 3 wherever the
  predicate holds, and on an integrated adapter the shared heap serves it and
  nothing is copied.
- **No promotion without a run.** Every row that is level C stays level C
  until the arm in its last column has been measured. A reviewer may accept a
  row at C; nobody may quietly upgrade it.

`kProtectionChangeBudget` is fixed at 1 change per range per second of
runtime, so a range that changes protection per frame never reaches rung 3. The
number is a starting point, not a measurement, and the row says so.

### The arms, measured on a discrete host (2026-12-07)

The three arms the table names were run to completion on 2026-12-07 against
`blackwall-core` `6b84546`, each side 60 s, one process at a time on an idle
host: one discrete adapter (AMD Radeon RX 6750 XT), 16 logical CPUs, 32 GiB RAM,
one Windows build, Release MSVC x64. Each arm runs one 64 MiB range through
both rungs, each rung as its own D3D12 path, so the two rung names differ on
every arm and a comparison happened rather than one path being measured twice.
Both sides of every arm hashed the same bytes, which is C2 read back and
checked rather than assumed.

| Range class | Side | Path | Rendered fps | 1% low | Mean ms | p99 ms | Copies MiB/frame | Page faults | `dirty_pages` |
|---|---|---|---|---|---|---|---|---|---|
| R1 | rung 2 | `rung2-staged-upload-copy` | 12.0 | 9.3 | 83.351 | 107.067 | 128.0 | 23560261 | 0 |
| R1 | rung 3 | `rung3-opened-heap-read` | 45.7 | 36.7 | 21.888 | 27.215 | 0.0 | 32 | 0 |
| R2 | rung 2 | `rung2-gpu-write-readback` | 11.6 | 10.0 | 86.415 | 99.739 | 128.0 | 22741064 | 0 |
| R2 | rung 3 | `rung3-gpu-write-in-place` | 51.0 | 41.9 | 19.623 | 23.873 | 0.0 | 29 | 0 |
| R3 | rung 2 | `rung2-staged-tiled-texture` | 11.8 | 10.4 | 84.444 | 96.268 | 128.0 | 23265370 | 0 |
| R3 | rung 3 | `rung3-opened-heap-row-major-texture` | 69.4 | 52.8 | 14.410 | 18.931 | 0.0 | 38 | 0 |

What these runs prove, and what they do not:

- **Rung 3 removes the copy and the faults the copy pays.** On the same host,
  the same range and the same 60 s, rung 3 was 3.8x faster on R1, 4.4x on R2
  and 5.9x on R3, and it copied nothing where rung 2 copied 128.0 MiB per frame
  (both directions counted). The copy also pays about 32,768 page faults per
  frame for its 128 MiB (32,723, 32,721 and 32,722 per frame across the three
  arms), and the opened-heap side pays 29 to 38 faults for the whole 60 s.
  The cost model's zero beside rung 2 in the fault row is corrected below.
- **The opened heap is not write-watch coherent, and these runs prove it.**
  Each rung 3 side reports `watched_pages` 16384 (the 64 MiB range) with
  `watch_verified` true and `dirty_pages` 0. `GetWriteWatch` saw no page
  written, which is right: the CPU wrote none of these ranges while the GPU
  read them. A `GetWriteWatch` result is therefore not a way to find out what
  the GPU wrote, and the fence D1 puts between a GPU write and the CPU read is
  still what R2 coherence rests on when a range takes rung 3. A range the
  title itself writes stays a range whose CPU-visible bytes are only valid
  after that fence, and no rung removes the fence.
- **R3 moves only for `ROW_MAJOR`.** The arm sampled a `ROW_MAJOR` texture,
  which is the shape P5 admits, and the sampling cost fell instead of rising.
  A tiled or swizzled texture is still refused at rung 3 by P5; nothing here
  measured one.
- **What is still open.** One discrete adapter, one driver, one Windows build:
  the rung 3 gain above is system memory read over PCIe on this card, and a
  second host can only confirm or contradict it. No integrated adapter was
  present, so rung 1 is unmeasured. The ranges are the harness's own 64 MiB
  buffer or texture, not a title's ranges. R4, R5 and R6 are untouched. Peak
  commit does not fall with rung 3: the opened heap commits the range itself,
  so its side peaks about 64 MiB higher: `peak_commit_bytes`, the process
  lifetime peak commit the table's `Peak commit MiB` column quotes, is 286.7 to
  287.8 MiB on the rung 3 sides against 222.5 to 222.9 MiB on the rung 2 sides
  across the three arms, and commit is not the figure a rung is chosen on.

### The predicate for rung 3

The predicate is what a reader can check in code, so it is written as clauses
that each read one field of the range or the adapter. All eight must hold:

```cpp
bool CanOpenExistingHeap(const XMemRangeDescriptor& range,
                         const XMemAdapterMemoryInfo& adapter,
                         std::string& out_failed_clause) noexcept;
```

| Clause | The check | Where the value comes from | Evidence |
|---|---|---|---|
| **P1, interface** | `adapter.has_device13`, or the range is exactly one whole region so `OpenExistingHeapFromAddress` can be used | `ID3D12Device13` is present on Windows 11 24H2; the probe confirms it | **A** |
| **P2, own allocation** | `range.base == range.allocation_base && range.size == range.allocation_size`, or P1 holds and `[base, base + size)` lies inside one `VirtualAlloc` region with a 64 KiB aligned offset | the allocator's region map (`XMemVirtualAllocator::Region`) | **A** for the whole region, **A** for a 4 MiB subrange at a 2 MiB offset; a 64 KiB aligned offset is not itself proven, so it stays **C**, and no run takes it: the probe's subrange rows open at a 2 MiB offset and no arm calls the open at all |
| **P3, committed** | `VirtualQuery` reports `MEM_COMMIT` for the whole range, and the backing section was created with `SEC_COMMIT` | `XMemPhysicalPageStore::ClusterSection` and the probe's section rows | **A**; `SEC_RESERVE` is refused |
| **P4, one protection** | one `PAGE_*` value for every page of the range, and `range.protection_changes_last_frame == 0` | the allocator's per-region protection, and the count N4 keeps for C3 | **A** for the refusal of `VirtualProtect` while the heap stands, **B** for the count |
| **P5, shape** | `range.shape == XMemRangeShape::Buffer`, or `range.shape == XMemRangeShape::Texture && range.texture_row_major` | `range.shape` and `range.texture_row_major`, which the caller fills from the resource description it is about to create | **A** |
| **P6, cross-adapter flag** | a buffer carries `D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER`; a texture carries it as well | `range.cross_adapter_flag`, which the caller fills from the resource description it is about to create | **A**; without it the placed resource is refused with `E_INVALIDARG` |
| **P7, no write binding** | no RTV, no DSV and no UAV bound to the range | `range.gpu_write_target`, set when an RTV, a DSV or a UAV is bound to the range; P7 reads this field and not `range.gpu_writes` | **B** |
| **P8, ceiling** | `range.size <= kExistingHeapCeiling`, which is 4 GiB today | the probe, which refuses to try above 4 GiB unless asked | **A** under 4 GiB, **C** above: nobody has run the `--large` rows |

#### P7 as amended

P7 read "no RTV, DSV or UAV binding, and `range.gpu_writes` is false" when
this ADR was accepted, and its second half refuses the class it was written
for: `range.gpu_writes` is true for every R2 range, because a range the title
reads after the GPU writes is by definition a range the GPU writes.
Implemented literally, P7 sent every R2 range to rung 4 on both adapter
classes, so the R2 row of the table could never be served and the class
existed only in the table. The two halves of the clause were doing different
jobs: the binding decides whether the opened heap can hold the range, and the
flag classifies the range as R2, which is `XMemRangePolicy`'s job and not the
predicate's. A field that classifies a range cannot also refuse it.

P7 now reads the binding and only the binding. An RTV, a DSV or a UAV is what
makes a range a resource the opened heap cannot hold — the opened heap cannot
hold VRAM — and it is also what makes the range R4. A range the GPU writes
through the rung that serves it is not refused: rung 2 copies one way and
reads back the other, and rungs 1 and 3 let the GPU write the pages the CPU
reads without a copy. `range.gpu_writes` stays in the descriptor, because a
caller still describes its range with it; R2 is recognised by
`range.range_class`, not by this flag.

The effect on the table is one row: R2 is served, at rung 3 when the
predicate holds and at rung 2 when it does not. P7 refuses R4 alone, which is
the class whose definition is the binding.

The clause keeps its number and its place in the list; only its name changes,
from `not a GPU write target` to `no write binding`, and the log line carries
`"P7-write-binding"`.

Alignment is part of P2, not a separate clause: the range base and size are
multiples of the allocation granularity the runner queries (64 KiB on x64),
never of a constant it assumes.

`out_failed_clause` is the name of the clause (`"P6-cross-adapter-flag"`), and
it reaches the log line rung 4 writes. That is why the predicate returns a
string: the person reading the log needs the clause, not a verdict.

### The cost model

| Cost | Rung 1 | Rung 2 | Rung 3 | Rung 4 |
|---|---|---|---|---|
| Open cost | 0, the plan already exists | 0, one heap created once per adapter | 10.2 to 10.9 ms per 64 MiB on the GPU, 4.1 to 5.7 ms on WARP, 8.2 ms for a 64 MiB `SEC_COMMIT` section, 1.1 ms for a 4 MiB subrange | 0 |
| Teardown after a protection change | 0 | 0 | 1.06 ms per 64 MiB on the GPU, 42 us on WARP | 0 |
| Copy bytes per frame | 0 | 2x the bytes touched, up and down, counted in `bytes_copied_frame` | 0 | 0 |
| Faults per frame | 0 | about 32,768 for 128 MiB of copy, **A** from the three arms below | 29 to 38 faults for a whole 60 s run, **A** from the three arms below; residency and trim of an opened heap are still unprobed, **C** | 0 |
| Effective bandwidth | local VRAM | VRAM bandwidth | system memory over PCIe; Microsoft calls `MEMORY_POOL_L0` "not efficient for discrete and NUMA adapter architectures", and the arm `r1-rung2-vs-rung3` measured 45.7 against 12.0 rendered fps for the same 64 MiB range on one discrete host, so on that host rung 3 is the faster side | 0 |
| Console bandwidth | no | no | no | no |

The last row is a reminder rather than a cost: none of these rungs gives the
console's one-pool bandwidth on a discrete host. Rung 3 removes the copy and
keeps the transport. No log line, metric name or document may call an opened
heap console memory.

#### The level-C claims that no run takes yet

This ADR is only as honest as the runs behind its numbers, so the claims below
are named as unmeasured, each with the run it waits for:

- **Residency and trim of an opened heap**, and the faults a trim would cost.
  The arm `r2-rung3-faults` has now run and it counts the faults of 60 s of a
  frame that writes on the GPU and reads on the CPU: 29 on the rung 3 side
  against 22,741,064 on the rung 2 side, so nothing in that run lost residency.
  It does not trim or evict the heap and it counts no residency, and the frame
  loop measures frame time, page ops, faults and copied bytes only. Promoting
  this claim needs a run that trims or evicts the opened heap under load and
  records what the frame does, and no arm does that.
- **P2 at a 64 KiB aligned offset.** This one is not an M1 arm at all: it is a
  probe row. The existing-heaps probe opens a 4 MiB subrange at a 2 MiB offset
  and records 1.1 ms, and it never asks `OpenExistingHeapFromAddress1` for a
  64 KiB offset. A probe row that opens one is the run that promotes the
  clause, and that row does not exist yet.
- **R5's budget.** No run forwards a protection change at all, so the budget
  of one change per range per second has nothing behind it but the teardown
  cost of 1.06 ms per 64 MiB. M1's three arms do not cover it and the frame
  loop forwards no protection call. Promoting the row needs a run that forwards
  one change per frame over a rung-3 range and reports the cost against one
  frame's budget, which M1 would have to gain as an arm before it can be run.

A fourth level-C claim names its run and is not in this list: P8 above 4 GiB is
the probe's `--large` rows.

### The failure mode of each rung

| Rung | How it fails | What the title observes | What the log says |
|---|---|---|---|
| 1 | the adapter is not UMA, so `CreateHeap` refuses the custom heap | nothing yet, because the plan is rejected before a range is served | one line naming the adapter class and the rung 2 plan that replaces it |
| 2 | the copy is stale: the title reads before the GPU finished writing | the previous frame's bytes, which no fault reports | `bytes_copied_frame` for the class, and one line the first time a readback happens without a fence |
| 3 | any of P1 to P8 fails, or the open call refuses | the range is served by the fallback the table gives it: 2 for R1, R2, R3 and R5, and 4 for R6 | one line per distinct range: base, size, class, failed clause |
| 3 | the opened heap loses residency: the OS trims or evicts pages of the region the heap wraps, so a page the title wrote is not resident when the GPU reads it | a stall in place of a copy, and possibly a wrong frame if the bytes are gone; nothing has measured which, so this row claims neither, **C** | nothing yet: there is no per-class fault or residency counter, which is the run the cost table asks for |
| 4 | the range is refused by policy | zeros: the range is left unserved, so reads return nothing the title wrote | one line per distinct range, naming the clause and the reason from `out_reason` |

A refused range is logged once per distinct range and once per class, not once
per use. A title that touches ten thousand refused ranges gets a summary line
and a counter, because a log that hides its own length is not a log anyone
reads.

### What N4 keeps and what it loses

These parts of N4 stop being per adapter and become per range:

| N4 says | After this decision |
|---|---|
| "Per-adapter-class D3D12 heap selection (integrated vs discrete)" | the adapter class says whether rung 1 is on the table; `SelectXMemRung` decides per range |
| `XMemHeapPlan::gpu_can_read_identity_pages`, one value per adapter | one value per range: true on rungs 1 and 3, false on 2 and 4 |
| "Metrics: page-op cost, bytes copied per frame" | the same counters, plus per class: rungs served, bytes copied, ranges refused and the clauses they failed. `XMemMetricsSnapshot` grows `ranges_by_rung[rung][class]` and `refused_ranges` |
| the heap plan is chosen at `Initialize` | the plan is still chosen there; the rung is chosen when a range is committed and can change when a committed range is reclassified (a range that gains an RTV moves from 3 to 2 on the next commit) |

## Consequences

- A discrete host stops copying ranges that never needed a copy. The command
  buffer, the constant data and the `ROW_MAJOR` sampled texture can be read
  where they were written.
- The runner gains a refusal path it did not have: a range can be visible and
  unserved at once. Rung 4 is the only correct answer for a range no rung can
  hold, and it will appear in the log before it appears in a frame.
- Rung 3 is diagnostic-grade by Microsoft's own description and this decision
  treats it that way: it is per range, logged per range, and never the default
  for a range class without a named measurement.
- R1, R2 and R3 are measured on one discrete host now (the section above) and
  their rows read level A for that reason; the copy R2 takes on a discrete
  adapter is measured, and the arm says it can stop where the predicate holds.
  Two numbers are still missing: the per-frame cost of a forwarded protection
  change, which no run takes and which keeps R5 at level C, and residency and
  trim of an opened heap under a trim, which keeps that one cost-model cell at
  level C. A second discrete host and an integrated host would turn the three
  level-A rows into a general result, and one host cannot do it.
- P7 as amended corrects a clause that contradicted the table it belongs to;
  it opens no rung and adds no class. R4 still takes rung 2, R2 still takes
  rung 3 where the predicate holds, and the difference is that an R2 range now
  reaches a rung instead of being refused with a clause name in the log.
- The section ceiling is 4 GiB in the predicate because that is the limit the
  probe did not cross, not because it is the platform's limit. Raising it needs
  the `--large` rows to run and a new ADR, because P8 is a recorded decision.
- Nothing in this ADR came from a reference project. The probe source
  (`src/kernel/xmem_existing_heaps.cpp`, PR #42) is ours, and the limits that
  are not ours are quoted from Microsoft's documentation in
  [`xmem-identity-conditions.md`](../xmem-identity-conditions.md).
