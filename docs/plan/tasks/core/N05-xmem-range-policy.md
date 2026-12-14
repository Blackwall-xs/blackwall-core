---
id: N5
title: XMem per-range memory policy
track: core
stage: 3
status: done
issue: 51
blocked_by: []
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/adr/0004-xmem-range-policy.md, docs/plan/tasks/core/N04-xmem-memory-mapping.md]
profile: [Core, Memory, GPU, measurement]
adrs: [0002]
---

# N5 - XMem per-range memory policy

## What to build

A recorded decision, ADR 0004, that assigns every class of title memory range to
exactly one rung of the memory ladder, with the evidence level behind the choice
and the measurement that would change it. N4 ships the mechanics of three rungs
and a copy path; without this decision the runner has one heap plan per adapter
class and no rule for which range takes the copy-free route.

The four rungs the decision chooses between:

1. **Custom UMA heap, no copy.** `D3D12_HEAP_TYPE_CUSTOM` with `WRITE_BACK` and
   `MEMORY_POOL_L0`, the GPU reading the same pages the CPU wrote. Today's
   integrated-adapter path.
2. **Default VRAM heap, staging copy.** The page store is copied into a default
   heap and back where the title reads what the GPU wrote. Today's discrete path.
3. **Existing heap opened over the title's pages.** `OpenExistingHeapFromAddress`
   or `OpenExistingHeapFromAddress1`, with a placed buffer over a 64 KiB-aligned
   run. No copy; the memory stays in system memory and, on a discrete card, the
   GPU reads it over PCIe.
4. **Zeros with a loud log.** The range cannot be placed and cannot be expressed
   as an offset into a buffer, so the runner refuses it visibly instead of
   silently copying or silently zeroing.

Done means ADR 0004 is merged, not written. The owner of this task writes the
ADR; another maintainer accepts it, because nobody merges their own pull
request. A written ADR that no one else has accepted is not a decision the
runner can be built on.

## Scope

**In scope:**

- Every rung keeps C1 and C2 from `docs/plan/xmem-identity-conditions.md`; a range
  that fails a condition is rung 4 and is refused with a log line.
- The range classes the policy has to separate, at least: buffers the GPU reads
  once (command buffers, constant data), buffers the title and GPU both touch
  (frame data, world stream), textures, and ranges that change protection or are
  decommitted while the runner holds them.
- The predicate for rung 3, in terms the code can check: a whole allocation of
  its own, one protection for the range, `COMMIT` rather than `RESERVE`, a
  buffer or a `ROW_MAJOR` texture, and a size under the section ceiling.
- The cost model per rung, with the numbers we have and the ones we still need:
  open cost per MiB, teardown time, copy bytes per frame, faults per frame,
  effective bandwidth on a discrete card.
- The failure mode of each rung, including what the title observes when rung 3 is
  refused and rung 4 is taken.
- Updating N4's scope and acceptance criteria to the policy, and naming which of
  N4's current criteria stop being per-adapter and become per-range.

**Out of scope:**

- Writing the code for the rungs. That is N4, after this decision.
- The A/B measurement of a copy path against rung 3 on the same host. That is
  M1, and this task only names the arm and the length it needs.
- Title-specific tuning and any per-title range table.
- Any code or requirement taken from a reference project. ADR 0002 governs the
  reading; the probe results are ours.

## Inputs already measured

From `blackwall xmem-selftest --existing-heaps` on an RX 6750 XT and on WARP,
in the core repository, published as PR #42 on branch
`n/xmem-existing-heaps-probe`:

- The feature is advertised on both adapters, and `ID3D12Device13` is present on
  Windows 11 24H2.
- A committed 64 MiB region opens as a heap in 10.2 to 10.9 ms on the GPU and
  4.1 to 5.7 ms on WARP, across runs; a `SEC_COMMIT` section of 64 MiB opens in
  8.2 ms.
- A placed buffer is refused with `E_INVALIDARG` unless it carries
  `D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER`.
- A placed texture with the default layout is refused and with `ROW_MAJOR` it is
  accepted.
- `VirtualProtect` and `VirtualFree` on the region fail with 87 while the heap
  stands; after the release the region accepts protection again in 1.06 ms on the
  GPU (42 us on WARP).
- A `SEC_RESERVE` section is refused; `SEC_COMMIT` is required.
- Microsoft documents the opened heap as a system-memory, cross-adapter,
  diagnostic-grade heap, which fixes the answer to the bandwidth question: on a
  discrete card this rung removes the copy, not the PCIe read.

Still unmeasured: the section ceiling above 4 GiB, residency and trim behaviour
of an opened heap, effective bandwidth of rung 3 against rung 2 on the same
host, and the per-frame cost of a protection change that N4 must forward.

## Acceptance criteria

- [x] ADR 0004 accepted, with a table that maps each range class to one rung,
      the evidence level (A/B/C, per `docs/plan/re/README.md`) and the measurement
      that would change the mapping.
- [x] The predicate for rung 3 is written in terms the code checks, not in
      prose a reviewer has to interpret.
- [x] Every cost and failure mode that is still level C is named as such, with
      the run that would promote it; nothing is promoted without a measurement.
- [x] N4's task file carries the policy and the criteria that become per-range.
- [x] No code, comment text, flag or table from a reference project appears in
      the ADR; ADR 0002 is respected.
- [x] No game data, offset, capture or log is read or included.

## Outcome

ADR 0004 (`docs/plan/adr/0004-xmem-range-policy.md`) is the accepted decision, and
it is the deliverable: the rung is chosen per range, not per adapter. Delivered
by this pull request, class A, reviewed by a second maintainer because the ADR
is the decision and nobody merges their own unreviewed decision into force.

The table as accepted, with P7 as amended, six classes and four rungs:

| Class | Rung | Evidence |
|---|---|---|
| R1, GPU read once (command and constant data) | 3 when the eight clauses hold, else 2 | C |
| R2, CPU and GPU both touch (frame data, world stream) | 3 when the clauses hold, else 2 | C |
| R3, texture | 2; 3 only for a `ROW_MAJOR` sampled texture after its M1 arm | A for the refusal, C for the choice |
| R4, render target and depth | 2 | B |
| R5, protection or commit changes | 2 per frame, 3 under one change per range per second | A for the cost, C for the budget |
| R6, everything else | 4, zeros with a loud log | A |

The numbers the decision rests on, all from our own probe on an RX 6750 XT and
WARP on Windows 11 24H2: a 64 MiB opened heap costs 10.2 to 10.9 ms to open on
the GPU and 4.1 to 5.7 ms on WARP, 8.2 ms through a `SEC_COMMIT` section and
1.1 ms for a 4 MiB subrange; the region takes 1.06 ms on the GPU and 42 us on
WARP to become ordinary memory again after the heap is released.

The predicate is P1 to P8 in the ADR, each clause reading one field of the
range or the adapter and reporting its own name when it fails. N4's scope and
acceptance criteria now carry the policy, and the three criteria that were per
adapter are marked as per range instead.

Next step: M1 runs the `r1-rung2-vs-rung3` arm, 60 s on each rung on the same
discrete host, and one protection-change run; those two sets of numbers are
what promote R1, R2, R3 and R5 from level C. Until then the table is a
hypothesis with a test attached to every row, which is what the task asked for.
