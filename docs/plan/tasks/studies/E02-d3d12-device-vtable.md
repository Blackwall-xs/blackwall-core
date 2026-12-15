---
id: E2
title: Device D3D12.X console vtable #11
track: study
stage: 1
status: done
issue: 11
blocked_by: [E1]
requires_gates: []
feeds_gates: []
repo: blackwall-plan-tasks
files: [docs/plan/re/d3d12-device-vtable.md]
profile: [RE, GPU]
adrs: []
---

# E2 - Device D3D12.X and console vtable

## What to build

A reverse engineering report documenting the console D3D12.X device vtable: which slots the game calls and for what, how the device object is laid out in memory by role, and how console D3D12.X objects differ from PC's opaque COM objects. The report goes in `docs/plan/re/d3d12-device-vtable.md` with evidence level. Slot numbers, offsets and sizes seen in the title binary are game data under `AGENTS.md` section 4, so neither this file nor the report records the values (decision taken in review of PR #2).

## Scope

**In scope:**
- Document the method and tooling used to map the console D3D12.X device vtable
- Document which device memory fields the game reads directly, by role
- Document that descriptors are raw addresses on the console and what that means for the runner
- Compare with the PC implementation (ID3D12Device1+) for the same calls

**Out of scope:**
- Implement the D3D12.X device (core task)
- Translate shaders (E6)
- Record slot numbers, offsets or sizes taken from the binary: game data under `AGENTS.md` section 4

## Acceptance criteria

- [x] Report in `docs/plan/re/d3d12-device-vtable.md` with the method used to map the vtable
- [x] Each slot documented by role and signature, with no value taken from the binary
- [x] Console vs PC differences recorded
- [x] Evidence level assigned
- [x] No slot number, offset or size from the binary in the report

## Outcome

The report is [`docs/plan/re/d3d12-device-vtable.md`](../../re/d3d12-device-vtable.md),
346 lines, at overall evidence level C. It answers plan issue #11, closed on
2026-12-06T04:46:59Z.

What it records:

- **The method** (section 3): the baseline taken from the public GDK graphics
  reference, then the mapping of the table segment by segment with each anchor
  confirmed rather than assumed, and the inputs and outputs recorded so a second
  person can repeat it.
- **The device members by role and signature** (section 4): an ordered list of
  roles, never an index, with the role order taken from the public header
  declaration order and the confirmed anchors.
- **The fields a title reads without calling a method** (section 6), each with
  the procedure that would confirm it.
- **The raw-descriptor rule** (section 7): descriptors are raw addresses on the
  console, and what that forces on the runner and on V3's heap translation.
- **The console against the PC device, call by call** (section 8).
- **What the report does not establish** (section 9) and what promotes it
  (section 10).

Level C is the honest ceiling for a single-source reading of public
documentation with no run behind it: the method has not been executed once, so
no claim here has a second independent observation. Section 10 names the
promotion step for each part - one instrumented run that reads the live table
and the call site census gives two observations per segment, which is level B,
and a second maintainer re-running the written procedure gives level A.

No slot number, offset or size from a binary appears anywhere in the report, by
design and as the review of PR #2 decided: the map is ordered by role, so there
is no index to transcribe, and the promotion procedure is a measurement rather
than a copied value. The two neighbours E3 (queues and `PresentX`) and E4
(descriptors and heaps) start from what this map pins - the queue creator and
the heap and view creators - and both are done.

Next step: the instrumented run in section 10, which is what moves this map
from documentation to measurement for one title and carries E3, E4 and V3 with
it.
