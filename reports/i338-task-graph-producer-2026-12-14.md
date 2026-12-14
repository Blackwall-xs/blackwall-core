# i338: task-graph producer — the terminal fence wait and the refused PSO cache records

**Issue:** #338
**Date:** 2026-12-14
**Scope:** Bring-up forensics tooling and findings report; zero retail game names, keys, or captures.

## What blocks (i333 recap)

The barrier semaphore `0xA210CE8` is released by the early-init thread itself:
wrapper `0x23CEFE0` returns from the init body `0x22406F0` and then signals
`0x23CF0D0`. The init body parks in the task-graph engine: pump `0x2476E20`
waits on the fence manager `0x75DDB90` through `0x24771A0` on a dependency
tag, registers a waiter node and parks on a stripe semaphore. Completion
callbacks arrive from the four job workers, then stop while the workers keep
executing tasks. The final dependency never completes, the init body never
returns, the barrier is never released, and the boot ends in the watchdog
fail-fast at guest RVA `0x2215C35`.

## Answer 1 — the final fence wait's tag and expected value

The wait is not a flat scalar poll: the pump calls
`0x24771A0(fence_manager, task_dependency_tag, handle)`. The fence manager is
the first argument (`rcx`), the 64-bit dependency tag is the second (`rdx`),
and the third (`r8`) is the wait handle. The terminal wait therefore parks on
the task's own dependency tag; the value it waits for is the completion of
that registered dependency.

### Probe

`BLACKWALL_GUEST_REGPROBE=<rva-hex>[:<from-hit>[:<dump>]]` patches one guest
site and, from the chosen hit on, captures `rcx`/`rdx`/`r8`/`rdi`/`rsi`/`r12`/
`r14` with guarded dereferences (`[rdx]`, `[r8]`, `[r12+0x18]`,
`[r12+0x20]`) and walks the fence manager's raw fields and tag table. The
pump's wait site is `0x24771A0`, so `BLACKWALL_GUEST_REGPROBE=24771A0:118`
captures the terminal waits without flooding the trace with every earlier
one.

### Fence-manager layout pinned by the dump

- Lookup map at `mgr+0x50`: table pointer at `map+0x128` (`mgr+0x178`), bucket
  mask at `map+0x140` (`mgr+0x190`), chain sentinel at `map+0x118`
  (`mgr+0x168`).
- Bucket entries are 16 bytes `{head, alt}`; chain nodes carry
  `{next@+0x00, ?@+0x08, key@+0x10, ?@+0x18}` with the key compared against
  the tag the waiter parked on.
- Park sync word at `mgr+0x538`; park counter at `mgr+0x540`.
- The pump's task objects are `0x100`-byte entries, all one kind: vtable
  `0x1461ECDE0` at `+0x00`, dependency tag at `+0x18`, per-task id at `+0x20`.

### Measured findings (i338 instrumented boots; evidence in #339)

- The pump entered 190-194 times per boot; waits `0x24771A0` numbered 117-120,
  each on a distinct 64-bit tag; job dispatches through `0xFA09F0`: 162;
  completions through the waiter completer `0x24774C0`: 41-43; barrier release
  `0x23CF0D0`: 0 hits.
- The terminal wait parks INFINITE on the stripe semaphore. Its tag varies per
  boot (`0x4689C5FCB184DD1E`, `0x7A35E9680AC8AC94`, `0x7B06E38DE9D75E44`
  across three boots) because the final task depends on how many earlier waits
  were satisfied inline; the task kind does not vary (vtable `0x1461ECDE0`,
  id `0x1000003xx`).
- The tag map at the terminal park holds about 71 outstanding keys. The wait
  path inserts its own tag between the capture point and the lookup, which is
  why the park branch of `0x24772F0` is the one taken.

## Answer 2 — correlation with the refused PSO cache records

The correlation holds, and the mechanism is pinned end to end:

- Fulfilment runs only through the waiter completer `0x24774C0` on the job
  workers. Its per-record work call is device slot `+0x1C8` — the shim's
  `ProxyCreatePipelineStateCacheDesc` (`src/shims/d3d12_xs_shim.cpp`, near
  line 17622) — and the record it hands in is a PSO cache record; the completer
  passes `IID_ID3D12Fence`.
- A negative HRESULT sends the completer to the drop path `0x2477A07`, which
  advances to the next record without fulfilling the dropped record's
  dependency tag. Register capture at the drop site shows `r14` carries
  `E_INVALIDARG` (`0x80070057`) in 171,530 of 228,650 recorded drops; the hits
  come from exactly the four job-worker threads the refusal trace names and
  interleave with `PSO desc refused ... hr=0x80070057` lines.
- Timeline: the last drop lands at log line 53,299 of 53,533, interleaved with
  the last refusal, while fulfilments stopped at 43. After the last fulfilment
  the workers kept executing tasks and kept dropping completion records; the
  pump's terminal dependency is one of those dropped records, so no living
  producer will ever fulfil it.

The cache-desc stage reconstruction currently refuses those records:

- **Unused lifted externals.** A lifted module can declare an external such as
  `dx.op.unary.f32` and then have its only use folded away by the optimizer;
  dxil.dll refuses the whole module (`External function ... is unused`) and
  the stage is lost.
- **Resource return types.** `sample_*` instructions require the resource to
  be declared to return `UNORM`, `SNORM` or `FLOAT`; the lift's declaration
  path can emit a return shape the validator rejects, losing the stage.
- **Validator call failure.** When dxil.dll's own `Validate` call fails
  (`0x80AA001D`), the shim treats it as a module refusal; a validator call
  failure is not evidence that the module is bad.
- **Fixed-function block mapping (#301).** Records whose second stage never
  decodes refuse with `no usable vertex or pixel stage` and records that build
  later fail with `state creation failed 0x80070057` while the record's own
  blend/raster/depth words are carried as safe defaults.

### Why no shim fix lands in this pull request

The producer defect is in the graphics-state chain's cache-record stage
reconstruction and is tracked in #339 with the refusal taxonomy above. Forcing
the barrier or the fence would leave the init thread parked mid-graph; the
boot unblocks only when the records build pass-through style and the
completer's work call returns `S_OK` so the completion records fulfil.

## Answer 3 — the producer tree

- The pump `0x2476E20` dispatches each task's job through `0xFA09F0` (162 of
  194 entries) and waits on the task's dependency tag through
  `0x24771A0 -> 0x24772F0`. A lookup miss returns immediately (`0x24774AE`
  epilogue); a lookup hit parks through `0x6180 -> 0x4E7F340 -> 0x569F0` on
  the stripe semaphore.
- Fulfilment is exclusive to the waiter completer `0x24774C0` on the job
  workers: its success path walks the tag map and wakes the waiters, its drop
  path (negative HRESULT) skips the walk.
- Producers of dependency-hash registrations (`0x1D65750` call sites): 11 in
  the early-init registration `0x19F4DF0` (one per dependency, results kept
  in globals), 2 in the pump region (`0x247B2A8`, `0x247C828`) and 2 at
  `0x5B3EA45`/`0x5B3EBC2`.
- The task the pump waits on at its final iteration is of the single waited
  kind (vtable `0x1461ECDE0`) whose job's PSO cache-record build is refused
  with `E_INVALIDARG`: the task-graph terminal dependency is a graphics PSO
  compile that never completes.

## Instrumentation landed

- `src/runtime/guest_reg_probe.cpp` + `include/blackwall/runtime/guest_reg_probe.h`:
  opt-in register-capture probe with guarded memory reads, raw fence-manager
  field/tag-map dump, task-object dump, thread-safe pending table for the
  trap-and-step protocol, and minidump quiesce/re-arm hooks.
- Installed in `src/runtime/emulator.cpp` beside the hit-count watcher; the
  crash reporter also quiesces and re-arms the probe byte around a minidump.
- The probe is passive unless `BLACKWALL_GUEST_REGPROBE` is set, and its
  vectored handler answers `EXCEPTION_CONTINUE_SEARCH` on every exception it
  does not own.

## Tests

- `tests/test_guest_reg_probe.cpp`: exercises the environment-spec parser
  (`rva`, `from-hit`, `dump` threshold and malformed values); proves the probe
  stays passive without the env var; runs five trap-and-step cycles through a
  real RWX `mov/mov/ret` site on a fake guest base; checks the report names
  `guest+0x12345678`, `hits=5` and `captured=3` (from-hit threshold 3); checks
  the dump quiesce restores the shipped byte and the re-arm puts the probe
  byte back; checks all three shipped bytes are restored on remove and the
  site keeps running.

## Verification

- warnings-as-errors build clean (`BLACKWALL_WARNINGS_AS_ERRORS=ON`).
- `ctest --test-dir build --output-on-failure` green (see PR summary for the
  exact count for the head commit).

## Not it

- Not the shim's sync semantics (verified per-primitive in #333).
- Not the watchdog budget: the escape hatches never engage because the
  worker-loop spawn sites sit behind the barrier.
- Not the barrier itself: forcing it would leave the init thread parked
  mid-graph.
