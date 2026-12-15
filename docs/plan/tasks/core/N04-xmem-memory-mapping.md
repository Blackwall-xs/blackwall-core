---
id: N4
title: XMem memory mapping integration
track: core
stage: 3
status: done
issue: 33
blocked_by: []
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/core/N04-xmem-memory-mapping.md, include/blackwall/kernel/xmem_mapping.h, src/kernel/xmem_mapping.cpp, include/blackwall/gpu/d3d12_backend.h, src/gpu/d3d12_backend.cpp, src/main.cpp, src/runtime/emulator.cpp, tests/test_xmem_mapping.cpp, docs/XMEM_MAPPING.md]
profile: [Core, Memory, GPU]
adrs: [0004]
---

# N4 - XMem memory mapping integration

## What to build

Integrate XMem memory mapping into the runner core. Based on E5 (XMem allocators, game memory = GPU memory problem, three address mapping proposals) and V2 (identity mapping PoC). Implements the recommended design: identity game VA = host VA with pagefile-section page store and per-adapter-class D3D12 heaps. The three conditions that identity depends on, and the system-memory limit of the existing-heap rung, are recorded in [`xmem-identity-conditions.md`](../../xmem-identity-conditions.md).

## Scope

**In scope:**
- XMem virtual allocator integration (64 KB and 2 MB pages)
- Physical page frame management (PFN, 2 MB clusters)
- Identity mapping: game VA = host VA
- Adapter classification as the first filter of the rung choice: whether
  rung 1 (custom UMA heap, no copy) is available at all
- The per-range rung that ADR 0004 assigns
  ([`0004-xmem-range-policy.md`](../../adr/0004-xmem-range-policy.md)): the heap
  plan is a choice per range class, not one per adapter, and `SelectXMemRung`
  is the decision
- Rung 4, the refusal path: a range no rung can hold is left unserved, reads
  back as zeros, and is logged once per distinct range with the clause it
  failed
- Game memory = GPU memory contract (one pool, one page table on console)
- Metrics: page-op cost, bytes copied per frame, rungs served per class, and
  refused ranges with their failed clause

**Out of scope:**
- Multi-title fidelity tuning (stage 4)
- Performance optimization beyond PoC metrics

## What turned per-range (ADR 0004)

The policy that N5 recorded reverses the dimension of three of this task's
criteria. They were written per adapter class and are now per range, so a
discrete host is no longer sentenced to a copy for every range:

| Was, per adapter | Is now, per range |
|---|---|
| Per-adapter-class D3D12 heap selection (integrated vs discrete) | the adapter class only decides whether rung 1 is available; `SelectXMemRung` picks the rung per range class, and a discrete host can still use rung 3 |
| `XMemHeapPlan::gpu_can_read_identity_pages`, one value per adapter | one value per range: true on rungs 1 and 3, false on rungs 2 and 4 |
| "Bytes copied per frame", one figure for the run | the same counter broken down per range class, plus the rungs served and the refused ranges |

The identity conditions C1, C2 and C3 do not move: they are per range in
[`xmem-identity-conditions.md`](../../xmem-identity-conditions.md) already, and
ADR 0004 treats a range that fails one as a refusal rather than a copy.

## Where the policy lives

| ADR 0004 piece | Code |
|---|---|
| the four rungs and the per-range classes | `XMemRung`, `XMemRangeClass`, `XMemRangeDescriptor` in `include/blackwall/kernel/xmem_mapping.h` |
| the decision | `SelectXMemRung`, with the adapter class as its first filter only: on an integrated adapter rung 3 is served by rung 1, which keeps the same conditions |
| the predicate P1 to P8 | `CanOpenExistingHeap`, returning the failed clause by name (`"P6-cross-adapter-flag"`), never a bare verdict |
| the table, the counters and the refusal log | `XMemRangePolicy::Apply`, `XMemMetrics::RecordRungServed`, `RecordCopiedBytesForClass`, `RecordDistinctRefusedRange`; `XMemMetricsSnapshot` carries `ranges_by_rung[rung][class]`, `bytes_copied_by_class[class]`, `refused_ranges` and `refused_distinct_ranges` |
| the promotion the ADR leaves open | `XMemRungPolicyOptions::promote_row_major_texture_to_opened_heap`, off until M1's `r3-rowmajor-sample` arm runs; `kXMemExistingHeapCeilingBytes` (P8) and `kXMemProtectionChangeBudgetPerSecond` (R5) are the accepted numbers |
| rung 3's mechanism | `XMemOpenedHeap` over `ID3D12Device3::OpenExistingHeapFromAddress`, exercised by `blackwall xmem-selftest` on the engine's own identity range |
| P1's interface | `D3D12AdapterInfo::supports_device13` from an `ID3D12Device13` query, carried into `XMemAdapterMemoryInfo::has_device13` |

| Range class | Table rung today | What would change it |
|---|---|---|
| R1, GPU read once | 3 when the predicate holds, else 2 | M1 arm `r1-rung2-vs-rung3` |
| R2, CPU and GPU both touch | 3 when the predicate holds, otherwise 2 | M1 arm `r2-rung3-faults`: a discrete adapter keeps the copy until the arm shows no readback fault and no stall |
| R3, texture | 2, including `ROW_MAJOR` | M1 arm `r3-rowmajor-sample` |
| R4, render target and depth | 2 | none planned: the opened heap cannot hold VRAM |
| R5, protection or commit changes | 2 per frame or over budget, otherwise 3 | the per-frame cost of a forwarded protection change |
| R6, everything else | 4 | a probe row that opens the failing case |

A refused range is written to the log once per distinct `(base, size, class)` and
once per class, the log is capped at `XMemRangePolicy::kMaxRefusalLogLines` with
one summary line past it, and the counters keep counting. Nothing is copied
behind a class rung 2 is not assigned, and nothing is zeroed without a line.

## Acceptance criteria

The first three and the last were met by Blackwall-xs/blackwall-core#29 and are
recorded in the Outcome below. The per-range criteria are implemented in the branch
dispatched for this fix and covered by `tests/test_xmem_mapping.cpp`
(`rung-table-discrete`, `rung-table-integrated`, `predicate-clauses`,
`refusal-is-visible`, `copy-bytes-by-class`, `runtime-range-policy`); their
boxes stay unticked until that branch merges.

- [ ] XMem virtual allocator integrated into runner
- [ ] Physical page frame management works
- [ ] Identity mapping (game VA = host VA) verified in runner context
- [ ] Adapter classification filters the rung choice: rung 1 on an integrated
      adapter, no rung 1 on a discrete one, and the filter is the only thing
      the adapter class decides
- [ ] `SelectXMemRung` applies the ADR 0004 table: each range class takes the
      rung the ADR assigns it, and a class the table does not send to rung 2
      never falls to it
- [ ] `CanOpenExistingHeap` implements the eight clauses P1 to P8 and returns
      the failed clause by name, so the rung 4 log line says which one it was
- [ ] A refused range is visible: one log line per distinct range and a
      counter, never a silent copy and never a silent zero
- [ ] Metrics recorded: page-op cost, bytes copied per frame, rungs served per
      class, and refused ranges with their failed clause
- [ ] No game data accessed or included

## Outcome

Closed by Blackwall-xs/blackwall-core#29 ("feat(xmem): add the identity mapping engine for XMem"), merged by the owner at merge commit `01bd66f5` (head `6f543f5`, base `main` `dc2b113`) on 2026-12-06.

- CI green on the head: 4 jobs pass (Gates G1-G3, build-and-test, pr-hygiene, xmem-mapping-linux).
- ctest 33/33 on `6f543f5`; 30 consecutive `test_xmem_mapping` runs with 0 failures.
- Gates G1-G3 PASS. Full ancestry chain verified (`merge-base --is-ancestor` exit 0 on every link of the N4 stack).
- Frame-ownership rollback fixed via `FramesToFree` (`src/kernel/xmem_mapping.cpp:502-523`); flaky `TestConcurrentCopyAndClusterRelease` made deterministic with a `reader_ready`/`consumed` handshake; new `TestFramesToFree` covers all 64 combinations.

#29 is the base of the N4 stack; `#40` (n/xmem-d3d12-heap-plan), `#48` (n/xmem-selftest) and `#42` (n/xmem-existing-heaps-probe) remain open and must be retargeted to `main` in that order after `#29`'s merge.

### Per-range policy pass, 2026-12-06

The three stack PRs named above are merged on `main` (`89ff1fb`). On top of
them, ADR 0004's per-range policy is implemented: the rung is chosen per range,
the adapter class is only the filter that makes rung 1 reachable, a refused
range is logged with the clause it failed instead of copied, and the metrics
carry the rungs served per class and the bytes copied per class. `ctest` is
36/36 on the change and `blackwall xmem-selftest` walks one range per class on
the host adapter: on WARP and on an RX 6750 XT it takes R1 to rung 3, refuses
R2 and R6 with the clause in the line, sends R3, R4 and R5 to rung 2, and opens
rung 3's heap over the engine's own identity range. The R2 row was refused under
ADR 0004 as first accepted, because P7 refused a range the GPU writes; P7 has
since been amended to read the write binding alone, so R2 now takes rung 3 when
the predicate holds and rung 2 when it does not, and what is left is the code
change the amended clause describes plus M1's `r2-rung3-faults` arm.
