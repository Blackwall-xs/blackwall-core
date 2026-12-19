# Doc notes for issue 567

[[entry]]
title = Generic 30 fps and 60 fps performance budget tiers for Stage 4 (Issue #567, n/bench-30-60-fps-budget-tiers
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 36
text <<BLACKWALL_TEXT
- [x] **Generic 30 fps and 60 fps performance budget tiers for Stage 4 ([Issue #567](https://github.com/Blackwall-xs/blackwall-core/issues/567), `n/bench-30-60-fps-budget-tiers`):** Stage 4 had one built-in profile, `blackwall-synthetic`, whose 60 fps floor required the synthetic three-rung ladder, so a title run had no shared acceptance bar. `Stage4BudgetTier` (`30fps`, `60fps`), `Stage4TierBudgetFor`, `ParseStage4BudgetTier` and `Stage4BudgetTierTargets` in `include/blackwall/bench/targets.h` and `src/bench/targets.cpp` now expose frame-time ceilings in ms (mean = the 1000/fps frame budget, p95 = 1.5x, p99 = 2x), rendered and presented fps floors, and ladder rung floors of one rung and zero scaled rungs, so a package selects a tier without the synthetic ladder. A malformed or unknown tier id is refused with `StatusCode::InvalidArgument` and a message naming the refused id and the known tiers; `blackwall_bench --budget-tier 30fps|60fps` selects a tier for any title id and an explicit tier wins over the title-id profile. The `stage4` report carries `budget_tier` in JSON and readable form; the measured-per-title gate still applies and the targets gate still counts only with `--require-targets`; and `test_bench_targets` covers both tiers, selection, threshold pass and fail and the refusals. Phase E `100%` x 10% weight = `10.0%`; Total AAA Title Readiness recalculated: `35.0 + 25.0 + 15.0 + 15.0 + 10.0 = 100.0%`, unchanged. *Honest gap:* the tiers are thresholds, not a measurement: no title ran, so a tier verdict says the harness's frame loop met the bar on this host. *(claims in #562 can reference the tier ids and the thresholds the report carries)*
BLACKWALL_TEXT
