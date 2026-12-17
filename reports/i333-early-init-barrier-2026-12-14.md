# i333: early-init barrier — the stall at <barrier_rva> on semaphore <semaphore_handle>

**Issue:** #333  
**Date:** 2026-12-14  
**Scope:** Boot blocker; generic instrumentation + report only. Zero retail game names, keys, or captures. No guest binary is present or needed.

## What blocks

The boot's main thread never gets past the early-init barrier:

```
<call_chain_head> -> <call_chain_next> -> <barrier_rva>
```

At `<barrier_rva>` the main thread polls semaphore `<semaphore_handle>` (`ctx+0x30`) forever.
Every worker-loop spawn site sits downstream of that barrier, so none ever run.
The early-init thread `<early_init_thread>` pumps 186 tasks and parks in
`<stripe_wait> -> <stripe_api> -> <wait_object> -> WaitForSingleObject(INFINITE)` on a stripe
semaphore.

The i328 instrumentation (BLACKWALL_THREAD_SAMPLE_MS, BLACKWALL_SYNC_TRACE,
BLACKWALL_GUEST_BP) established:
- no spawn site executes (entry <spawn_entry> = 0, all 27 call sites = 0,
  publisher <publisher_rva> = 0);
- the main thread never returns from `<barrier_rva>` (sampled at the `<poll_site_rva>`
  poll site in every sample);
- the job producer works; the stall is the barrier;
- no shim-owned object and no shim-answered API is in the stalled chain.

## What releases `<semaphore_handle>` by design — unknown

Two candidate explanations remain, and neither is confirmed:

1. **The early-init thread's task queue drains and then releases it.** Task 186
   is the last task queued; what feeds tasks after 186 (if anything) is not
   known. If the queue is supposed to drain fully and only then release
   `<semaphore_handle>`, the stall means the producer stopped at 186 and never released
   the barrier semaphore. The task-graph producer at `<producer_rva>` is the natural
   suspect: its callers decide when enqueuing ends and who calls
   `ReleaseSemaphore` on `<semaphore_handle>` (or signals whoever should).

2. **A second broadcaster exists** that releases `<semaphore_handle>` independently of
   the task queue. No candidate broadcaster has been located, and no
   `ReleaseSemaphore` on `<semaphore_handle>` was observed anywhere in a whole boot
   (6 objects signalled total, none the barrier semaphore).

So by design the barrier is either released by the early-init thread once its
queue drains (and what feeds the queue after task 186 is the open question), or
a second broadcaster that has not been found. Both are unconfirmed.

## Candidate next probes / instrumentation

- **Guest breakpoint on `<barrier_poll_rva>` filtered to the S2 handle.** `<barrier_poll_rva>` is
  the barrier's poll site; the filter is on `rcx` = the handle being waited on,
  `<semaphore_handle>` (the S2 handle). The i328 `BLACKWALL_GUEST_BP` watcher now
  supports the `rva:handle` form:

  ```
  BLACKWALL_GUEST_BP=<barrier_poll_rva>:<semaphore_handle>
  ```

  Only hits whose `rcx == <semaphore_handle>` count, so a hit at this site names exactly
  the main thread parked on the barrier and nothing else. Landed in
  `src/runtime/guest_breakpoints.cpp` (+`SiteHandleMatch` seam, unit-tested in
  `tests/test_guest_breakpoints.cpp`; the existing unfiltered `rva` form is
  unchanged).

- **Walk the task-graph producer (`<producer_rva>`)'s callers** to find what stops
  after 186 tasks: enumerate every caller of `<producer_rva>`, confirm which one
  enqueues task 186, and find the site that decides enqueuing is done and who
  it expects to release `<semaphore_handle>`. Pair with BLACKWALL_SYNC_TRACE
  (`CreateSemaphore*` / `ReleaseSemaphore` / `WaitForSingleObject`) to see
  whether any `ReleaseSemaphore` on `<semaphore_handle>` ever fires.

## Instrumentation/fix in the runner/loader — warranted?

None required beyond the handle-filtered probe above. All bring-up forensics
hooks are opt-in by environment and passive unless the run asks for them, so a
run without `BLACKWALL_*` behaves exactly as before. No shim-owned object and
no shim-answered API is in the stalled chain, so there is no runner/loader fix
to make: the stall is entirely guest-internal on guest-created objects.

## Tests

- `tests/test_guest_breakpoints.cpp`: `SiteHandleMatch` seam — filter on
  `<semaphore_handle>` matches `rcx==<semaphore_handle>`, rejects `rcx==0xDEADBEEF`; unfiltered
  sites match any `rcx` (including `0`). Existing end-to-end watcher test
  unchanged and still passes.

## Verification

- warnings-as-errors build clean.
- `ctest` green on the tests touched by this change.

## Decision requested

Whether to instrument `<barrier_poll_rva>` (`:<semaphore_handle>` filter) on the next instrumented
boot, and whether to walk `<producer_rva>`'s callers in the same run to close the
"who releases `<semaphore_handle>`" question.
