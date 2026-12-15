# XMem identity: three conditions and the existing-heap limit

Date: 2026-12-05
Status: draft, written for N4. N5 (`docs/plan/tasks/core/N05-xmem-range-policy.md`,
issue #51) turns it into the per-range table.

Evidence levels follow [`re/README.md`](re/README.md): A measured here, B
consistent evidence, C one observation.

## Why this note

N4 sells one promise: a title's game virtual address is a host address, so the
CPU side has no translation layer. That promise holds only under three
conditions, and the newest rung, a D3D12 heap opened over the title's own pages,
satisfies them only in system memory. Both facts are easy to lose inside a table
row, so they are written down with the run behind each one.

The rule that binds the reasoning is ADR 0002: everything below is our own
measurement or public Microsoft documentation, and nothing is taken from a
reference build.

## The three conditions

Identity holds for a range when all three hold. Failing one does not corrupt the
address; it changes what the title is allowed to assume about the memory behind
it.

### C1, the address is honoured or the call fails

The runner attempts the reservation at the exact address the title asked for. If
that address is not free, the XMem call fails and says so. The runner never
relocates silently, because a relocated pointer is a wrong pointer the title
cannot detect.

- What keeps it true: the arena is reserved at start with placeholders, and a
  hinted reservation goes through the placeholder path.
- What breaks without it: pointer arithmetic inside the title, and every
  descriptor that was already written with the old address.
- Checked by: `tests/test_xmem_mapping.cpp` reserves at a fixed hint and asserts
  the same address comes back, and that a second reservation does not overlap.
- Evidence: **A** for the honoured half, **B** for the refusal half. No test yet
  asserts that a hint inside an already-reserved range is refused, and that is
  the half a title depends on, because it is what stops a silent relocation.
  Until one exists, "or the call fails" is a reading of the allocator, not a
  measurement.

### C2, the bytes the title writes are the bytes the GPU reads

Without this, the address is identical but the memory is not: the CPU writes one
copy and the GPU samples another. Two configurations keep C2:

- the adapter reads host memory directly, which is the custom UMA heap on an
  integrated adapter;
- an existing heap is opened over the pages the title already owns, which works
  on any adapter because the memory stays in system memory.

A default heap on a discrete adapter keeps C1 and breaks C2: the same address is
kept on the CPU side, a staging copy moves the bytes, and the runner counts them
so the cost is visible instead of implied.

- What breaks without it: anything where CPU and GPU touch the same range in the
  same frame, and any read-back the title does without a fence.
- Checked by: the heap plan reports `gpu_can_read_identity_pages` per adapter
  class, and the byte counters roll per frame. Those counters belong to the
  mapping engine; the existing-heaps rung is not wired to them yet, so a copy
  on that rung would not appear in the count.
- Evidence: **A** for the plan and the counters, **B** for a title tolerating
  the staged mode.

### C3, the range is one region with one protection and one commit state

Protection and commit are properties of the range, not of individual pages. Once
a heap stands over a region, D3D12 owns the lifecycle of that memory: Win32
refuses `VirtualProtect` and `VirtualFree` with error 87 until the heap is
released, and accepts them again afterwards.

- What keeps it true: every protect, decommit, free and release is forwarded to
  N4, which closes the heap before the Win32 call and reopens it after, and the
  cost is measured rather than assumed.
- What breaks without it: a title that changes protection per frame pays a
  teardown per change, and a range that is freed while the GPU still reads it
  faults.
- Also part of C3: the section must be `SEC_COMMIT` (a `SEC_RESERVE` region is
  refused), and the grant is 64 KiB on x64, matching the console page, but the
  runner queries it instead of assuming it.
- Checked by: the probe rows `protect-while-open`, `protect-after-release`,
  `free-while-open`, `section-sec-reserve` and `open-address1-subrange-4mib`.
- Evidence: **A**.

Measured cost of the teardown that C3 imposes: 1.06 ms on an RX 6750 XT and 42
us on WARP for a 64 MiB region. That is the price of every protection change
while a heap is open, so it belongs in the per-range decision.

## The system-memory limit of existing heaps

Microsoft is explicit about what this rung is: `OpenExistingHeapFromAddress`
"creates a special-purpose diagnostic heap in system memory", the feature data
says heaps opened this way "only support system-memory heaps with cross-adapter
properties", and applications "should not make use of this feature except for
diagnostic purposes". The shared-heap documentation adds the reason: cross
adapter heaps live in `D3D12_MEMORY_POOL_L0`, "which is not efficient for
discrete and NUMA adapter architectures".

Our own probe agrees with the description. The heap that comes back describes
itself as:

| Field | Value |
|---|---|
| Heap type | `D3D12_HEAP_TYPE_CUSTOM` (4) |
| CPU page property | `WRITE_BACK` (3) |
| Memory pool | `L0` (1) |
| Flags | `0x421`, which is `SHARED` + `SHARED_CROSS_ADAPTER` + `ALLOW_SHADER_ATOMICS` |
| Open cost, 64 MiB | 10.2 to 10.9 ms on the GPU, 4.1 to 5.7 ms on WARP |
| Open cost, 4 MiB subrange | 1.1 ms |

What that limit rules out:

| Limit | Consequence for N4 |
|---|---|
| System memory only, never VRAM | A range that needs GPU-local bandwidth, a render target, a depth buffer or a swizzled layout cannot take this rung. On a discrete card every GPU read of it crosses PCIe. |
| Cross-adapter heap | A placed buffer is refused unless it carries `D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER`; a placed texture is refused with the default layout and accepted with `ROW_MAJOR`, which is the only layout family the interchange path supports. |
| The call wraps a `VirtualAlloc` region | A range that shares its region with other ranges cannot be opened alone, unless it uses `OpenExistingHeapFromAddress1` on Windows 11 24H2 or later, which accepts a size and an offset. |
| Win32 cannot change the region while the heap stands | A title that protects, decommits or frees per frame pays one teardown per operation, at 1.06 ms per 64 MiB region on the GPU. |
| Diagnostic-grade by design | This rung must not become the default for every range. It needs a switch, a log line per range it serves, and a measured reason to be preferred over the copy. |

The limit also settles a temptation: this rung removes the copy, it does not
remove the transport. The console has one pool at console bandwidth; a discrete
PC has an identity address whose bytes travel over PCIe. Calling that "console
memory" would be a false claim, and the runner must not log it as one.

## What this means for N4

- Identity is the shared promise of the three rungs; zero-copy is not. C1, C2
  and C3 are the same three conditions in every rung, and a rung that fails one
  of them must say which.
- Every range records the rung that served it and the condition it failed, if
  any. A range that satisfies none of the rungs is refused with a log line, not
  silently copied and not silently zeroed.
- The metrics must carry both the copied bytes and the rung per range class,
  because the cost difference between rungs is exactly what N5 has to decide on.
- N5 owns the table from range class to rung. This note fixes the bounds the
  table cannot cross, and the measurements a row has to cite.

## Not proven

- The section ceiling above 4 GiB: the probe skips 4095 and 4096 MiB unless it
  is asked for them, and nobody has asked yet.
- Residency and trim of an opened heap: no row covers `MakeResident` or eviction.
- Bandwidth of an opened heap against the staging copy on the same discrete
  host: the arm belongs to M1, and without it no row can claim the copy is the
  slower option for a given class.
- The per-frame cost of forwarding a protection change through N4.
- No title has run on this path. Every statement above is a runner measurement
  or a documented platform limit, not title behaviour.

## Where the numbers come from

```
blackwall xmem-selftest --existing-heaps --gpu
```

The run is published as PR #42, branch `n/xmem-existing-heaps-probe`, in the
core repository, with `src/kernel/xmem_existing_heaps.cpp` behind it and
`tests/test_xmem_mapping.cpp` for C1 and the heap plan. The adapters are an
RX 6750 XT and WARP on Windows 11 24H2.

The open cost of a 64 MiB region moved between runs on the same host, so the
note gives the range it was observed over, 10.2 to 10.9 ms on the GPU and 4.1
to 5.7 ms on WARP, not one run each. The teardown, section and subrange numbers
are single observations from the same probe, so treat them as one run, not a
range.

The Microsoft pages are `ID3D12Device3::OpenExistingHeapFromAddress`,
`D3D12_FEATURE_DATA_EXISTING_HEAPS` and the Direct3D 12 shared-heaps page.
