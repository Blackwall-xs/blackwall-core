---
id: N6
title: Pipeline readiness gate before input
track: core
stage: 3
status: done
issue: 54
blocked_by: [N1]
requires_gates: []
feeds_gates: []
repo: blackwall-core
files: [docs/plan/tasks/core/N06-pipeline-readiness-gate.md, include/blackwall/runtime/, src/runtime/, include/blackwall/core/config.h]
profile: [Core, GPU, measurement]
adrs: [0002]
---

# N6 - Pipeline readiness gate before input

## What to build

A named readiness state in the runner, and a rule that a title's input is not
accepted until that state is reached. Today there is nothing between "booted"
and "running": a title can be handed input while its pipeline is still being
built, so the first frames are whatever the driver happened to finish, and the
runner cannot say whether a slow start was the title or us.

The gate makes the wait explicit and observable, so V4 has a signal to
instrument instead of owning one, and a title cannot act on input for a frame
that was never prepared.

States: `cold`, `compiling`, `ready`, `faulted`.

- Input offered in `cold` or `compiling` is held in a bounded queue, and the
  held count is reported.
- Input offered in `faulted` is refused with a log line that names the
  subsystem that failed.
- Nothing is dropped silently, in either direction.

One observation of a shipped compatibility layer (level C) is that it does not
accept input until its pipeline is ready. Per ADR 0002 that is a data point,
not a requirement: the state names, the bounded queue and the counters below
are our own design.

## Scope

**In scope:**
- The four states, one transition function, one test per edge.
- The bounded input queue and its held count.
- A readiness counter: frames and milliseconds from boot to `ready`, and the
  peak number of held events.
- A log line per transition with the state, the elapsed time and the held
  count.
- The `faulted` refusal path, named after the subsystem that failed.
- A synthetic pipeline the test drives, so the gate is proven without a title.
- A switch, off by default, until the state machine is stable.

**Out of scope:**
- Shader translation and its cache. That is N3 and V1.
- PresentX instrumentation of the queue. That is V4; it reads this state, it
  does not own it.
- Input routing and HLE. This task holds input, it does not translate it.
- Any title-specific readiness rule.

## Acceptance criteria

- [x] Four states exist with a single transition function and a test per edge.
- [x] Input offered before `ready` is held, not dropped, and the held count is
  reported per frame.
- [x] Input offered in `faulted` is refused with a log line naming the
  subsystem.
- [x] Boot to ready is measured in frames and milliseconds on the synthetic
  pipeline, and the sampled values are recorded in the Outcome.
- [x] V4 can read the state and the counters without a copy of the state
  machine or a second truth.
- [x] The switch is off by default and a test asserts the default.
- [x] No title data, asset, offset or capture is read or included.

## Outcome

Implemented and merged in `blackwall-core` (`n/n6-readiness-gate` -> `main`,
PR #52, merge commit `c1211e7`; class B: code behind a switch that is off),
tracked by plan issue #54.

State machine: `include/blackwall/runtime/readiness_gate.h` and
`src/runtime/readiness_gate.cpp`. Four states (`cold`, `compiling`, `ready`,
`faulted`), one transition function (`ReadinessGate::Transition`) over one edge
table (`ReadinessTransitionAllowed`): `cold -> compiling`, `compiling -> ready`,
and `cold`/`compiling`/`ready -> faulted`. Every other edge is refused with a
message naming both states, and a self-transition is refused with its own
message; `faulted` is terminal,
and a transition into `faulted` is refused unless it names the subsystem that
failed. Each accepted transition writes one log line with the state, the elapsed
milliseconds, the frame count and the held count.

Input: `ReadinessGate::Offer` holds an opaque event in a bounded queue (256 by
default) while the gate is `cold` or `compiling`, accepts it in `ready`, and
refuses it in `faulted` with a log line naming the subsystem. The held count is
reported on every frame that still has held input, and the peak held count is
kept. A full queue is refused and counted, and discarded held input is counted;
both are logged, so nothing is dropped silently in either direction.
`ReleaseHeld` hands the held events back in offer order, once, and only in
`ready`.

Counter: frames and milliseconds from boot to `ready` are sampled once on the
edge (`ReadinessCounters::frames_to_ready`, `ms_to_ready`) and kept afterwards;
`ReadinessSnapshot` is the single read V4 uses, alongside `peak_held` and the
held/accepted/refused/dropped/released totals.

Sampled on the synthetic pipeline (`tests/test_readiness_gate.cpp`, synthetic
clock of 16.667 ms per frame, 3 cold frames then 5 build frames):
**frames_to_ready = 8**, **ms_to_ready = 133.336**, **peak_held = 5**. No title
data, asset, offset or capture was read or included.

Switch: `EmulatorConfig::enable_readiness_gate`, off by default
(`--readiness-gate` turns it on), and `tests/test_readiness_gate.cpp` asserts the
default. With the switch off no gate is built (`Emulator::Readiness()` is null),
input is never held or refused and no readiness line is printed; a
`hello_scarlett` run prints zero readiness lines. With it on the runner arms the
gate `cold` and reports the counter on the way out. Nothing in the runner drives
`compiling`/`ready` yet, because that edge belongs to the pipeline build, so a
run of a package still reports `ready_reached=no`.

Local gates: `ctest --test-dir build --output-on-failure` -> 35/35 passed on a
fresh build of the branch head, and `test_readiness_gate` passed 30 consecutive
runs. The developer checkout also carried an in-progress test from another task
that no target in this commit references, plus its `add_test` line, both
uncommitted - `ctest` counts registered tests, so the stray file alone could not
have moved the count. The 35 is the number that belongs to this head.

Review: the first clean-context review blocked on two defects, both fixed before
the merge. The default clock's origin was a function-local static first
initialised inside the first `Transition`, so `ms_to_ready` measured from
`cold -> compiling` rather than from boot, and a second gate inherited the first
gate's origin (`ce80fbc` captures the origin at gate construction, per gate, and
`TestDefaultClockCountsFromConstruction` fails on the old code). The commit also
swept in a line that is not N6's: `rungs=per-range-adr0004` on the
`--xmem-mapping` boot line, which belongs to the N5 implementation on
`n/xmem-range-policy` and was uncommitted in the shared checkout when the commit
was made. It was removed so the N6 commit changes nothing it does not own. ADR
0004 is accepted, and the line goes back with N5's own change, which has no open
PR yet - and on `main` nothing implements `SelectXMemRung`, so the field would
have told a user a per-range rung was in effect when it was not. The second
review approved with no blocking defect.

Next step: N3/V1 call `ReadinessGate::Transition` from the shader pipeline build
(`compiling`, then `ready`, or `faulted` with the subsystem) so the counter
measures a real title's start, and V4 reads `ReadinessGate::Snapshot()` for the
queue instrumentation it owns.
