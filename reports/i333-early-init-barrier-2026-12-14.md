# i333: early-init barrier — the stall at 0x23CEED0 on semaphore 0xA210CE8

**Issue:** #333  
**Date:** 2026-12-14  
**Scope:** Boot blocker; generic instrumentation + report only. Zero retail game names, keys, or captures. No guest binary is present or needed.

## What blocks

The boot's main thread never gets past the early-init barrier:

```
0x81B200 -> 0x2240DA0 -> 0x23CEED0
```

At `0x23CEED0` the main thread polls semaphore `0xA210CE8` (`ctx+0x30`) forever.
Every worker-loop spawn site sits downstream of that barrier, so none ever run.
The early-init thread `0x22406F0` pumps 186 tasks and parks in
`0x6180 -> 0x4E7F340 -> 0x569F0 -> WaitForSingleObject(INFINITE)` on a stripe
semaphore.

The i328 instrumentation (BLACKWALL_THREAD_SAMPLE_MS, BLACKWALL_SYNC_TRACE,
BLACKWALL_GUEST_BP) established:
- no spawn site executes (entry 0x1C82B20 = 0, all 27 call sites = 0,
  publisher 0x22159F0 = 0);
- the main thread never returns from `0x23CEED0` (sampled at the `0x23cef51`
  poll site in every sample);
- the job producer works; the stall is the barrier;
- no shim-owned object and no shim-answered API is in the stalled chain.

## What releases `0xA210CE8` by design — unknown

Two candidate explanations remain, and neither is confirmed:

1. **The early-init thread's task queue drains and then releases it.** Task 186
   is the last task queued; what feeds tasks after 186 (if anything) is not
   known. If the queue is supposed to drain fully and only then release
   `0xA210CE8`, the stall means the producer stopped at 186 and never released
   the barrier semaphore. The task-graph producer at `0x1D65750` is the natural
   suspect: its callers decide when enqueuing ends and who calls
   `ReleaseSemaphore` on `0xA210CE8` (or signals whoever should).

2. **A second broadcaster exists** that releases `0xA210CE8` independently of
   the task queue. No candidate broadcaster has been located, and no
   `ReleaseSemaphore` on `0xA210CE8` was observed anywhere in a whole boot
   (6 objects signalled total, none the barrier semaphore).

So by design the barrier is either released by the early-init thread once its
queue drains (and what feeds the queue after task 186 is the open question), or
a second broadcaster that has not been found. Both are unconfirmed.

## Candidate next probes / instrumentation

- **Guest breakpoint on `0x4DAA220` filtered to the S2 handle.** `0x4DAA220` is
  the barrier's poll site; the filter is on `rcx` = the handle being waited on,
  `0xA210CE8` (the S2 handle). The i328 `BLACKWALL_GUEST_BP` watcher now
  supports the `rva:handle` form:

  ```
  BLACKWALL_GUEST_BP=4DAA220:A210CE8
  ```

  Only hits whose `rcx == 0xA210CE8` count, so a hit at this site names exactly
  the main thread parked on the barrier and nothing else. Landed in
  `src/runtime/guest_breakpoints.cpp` (+`SiteHandleMatch` seam, unit-tested in
  `tests/test_guest_breakpoints.cpp`; the existing unfiltered `rva` form is
  unchanged).

- **Walk the task-graph producer (`0x1D65750`)'s callers** to find what stops
  after 186 tasks: enumerate every caller of `0x1D65750`, confirm which one
  enqueues task 186, and find the site that decides enqueuing is done and who
  it expects to release `0xA210CE8`. Pair with BLACKWALL_SYNC_TRACE
  (`CreateSemaphore*` / `ReleaseSemaphore` / `WaitForSingleObject`) to see
  whether any `ReleaseSemaphore` on `0xA210CE8` ever fires.

## Instrumentation/fix in the runner/loader — warranted?

None required beyond the handle-filtered probe above. All bring-up forensics
hooks are opt-in by environment and passive unless the run asks for them, so a
run without `BLACKWALL_*` behaves exactly as before. No shim-owned object and
no shim-answered API is in the stalled chain, so there is no runner/loader fix
to make: the stall is entirely guest-internal on guest-created objects.

## Tests

- `tests/test_guest_breakpoints.cpp`: `SiteHandleMatch` seam — filter on
  `0xA210CE8` matches `rcx==0xA210CE8`, rejects `rcx==0xDEADBEEF`; unfiltered
  sites match any `rcx` (including `0`). Existing end-to-end watcher test
  unchanged and still passes.

## Verification

- warnings-as-errors build clean.
- `ctest` green on the tests touched by this change.

## Decision requested

Whether to instrument `0x4DAA220` (`:A210CE8` filter) on the next instrumented
boot, and whether to walk `0x1D65750`'s callers in the same run to close the
"who releases `0xA210CE8`" question.
