# Doc notes for issue 523

[[entry]]
title = F21 follow-up - Even frame-start pacing, timeout exclusion and smooth limiter modes (Issue #523, n/i523-frame-pacing
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 8
text <<BLACKWALL_TEXT
- [x] **F21 follow-up - Even frame-start pacing, timeout exclusion and smooth limiter modes ([Issue #523](https://github.com/Blackwall-xs/blackwall-core/issues/523), `n/i523-frame-pacing`):** the present schedule now computes each target from the previous target plus the chosen interval, so wake-up error under the 2 ms stall threshold stays bounded and only a real stall rebases the grid; the rebased next frame waits a whole interval instead of catching up. `PresentPacer` gains a rolling pacing window with smooth mode (default when a cap is active, holding only frames faster than 92 percent of the recent median), a percentile limiter with proportional rise and 5 percent hysteresis with slow fall, a fixed-fps interval, and an `EndFrame` timeout flag that excludes a frame whose Present or wait timed out from the window; `BLACKWALL_PRESENT_PACE` selects the mode (off-by-default percentile and fixed-fps modes; default smooth), the effective mode and interval are logged once at startup and on change, and the default uncapped path is unchanged. Verified in `tests/test_present_pacing.cpp` (accumulated wake error bounded, stall rebase without catch-up, timeout exclusion from the window, percentile rise and hysteresis, fixed interval override) plus the existing COM pacing tests. *Honest gaps:* the percentile and fixed-fps modes are unit-tested but not measured on a retail title, and WaitFrameEventX's own timeout argument is still not modelled; the timeout exclusion applies to the Present fence/event waits and Present failures. *(not yet counted in the Phase E percentage)*
BLACKWALL_TEXT
