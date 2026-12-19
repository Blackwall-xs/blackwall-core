# Doc notes for issue 524

[[entry]]
title = F524 - VRAM Residency Heartbeat-Bounded Paging Waits and Shedding Outside the Lock (Issue #524, n/i524-residency-heartbeat-shed
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-d
order = 19
text <<BLACKWALL_TEXT
- [x] **F524 - VRAM Residency Heartbeat-Bounded Paging Waits and Shedding Outside the Lock ([Issue #524](https://github.com/Blackwall-xs/blackwall-core/issues/524), `n/i524-residency-heartbeat-shed`):** a paging stall at the VRAM ceiling waited in one long bound and trimmed under the same residency lock. **The heartbeat wait** (`WaitResidencyHeartbeat`, `WaitFenceSlicedWithInterval` in `src/gpu/fence_wait.cpp`) splits a residency wait into configurable heartbeats (default 50 ms, capped at 1000 ms), polls device removal between heartbeats, returns the named `HeartbeatTimeout` instead of blocking without bound, and logs one bounded summary line per timeout. **The time-to-shed signal** (`VramPressureLadder::TimeToShed`) gates shed decisions so the texture pressure wiring snapshots under the lock, decides and compacts kept mips outside it, then applies the arena trim in a short critical section; idle stream pages get a per-object byte cap and the PSO residency tracker has an idle graphics ceiling. The whole path is class B behind `BLACKWALL_RESIDENCY_HEARTBEAT=1` (off by default: the previous one-second fence slicing, locked trim and uncapped behaviour are unchanged) with `BLACKWALL_RESIDENCY_HEARTBEAT_MS` for the interval. Verified in `test_i524_residency_heartbeat` (heartbeat slicing and named timeout, device removal between heartbeats, time-to-shed signal, per-object idle caps, and a release callback reentering the wiring while compaction runs outside its lock). *Honest gaps:* the heartbeat has no retail title run behind it, the extra switch is not measured against a control, and the arena trim apply step still takes the wiring lock briefly after the outside-lock decision. *(not yet counted in the Phase D percentage)*

BLACKWALL_TEXT
