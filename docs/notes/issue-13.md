# Doc notes for issue 13

[[entry]]
title = B3 - Full CFG Structuring (Issue #13, n/rdna2-cfg-structure, PR #59
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-b-early
order = 1
text <<BLACKWALL_TEXT
- [x] **B3 \u2014 Full CFG Structuring ([Issue #13](https://github.com/Blackwall-xs/blackwall-core/issues/13), `n/rdna2-cfg-structure`, PR #59):** `src/gpu/rdna2_cfg.cpp` structures the graph before anything is lowered \u2014 dominators, natural loops with every latch that returns to the header, the body, the blocks a loop leaves from, the preheader and the nesting \u2014 and refuses a graph the lowering cannot follow (a loop entered from more than one block, an indirect `s_setpc_b64` branch) with a stated reason - the two refusals stage F25 below replaced with a structuring and a bounded-target resolution, and an indirect branch with no bound at all is what is still refused. The lifter emits in that order, and the execution mask is carried as data flow through nested `saveexec`/restore regions, `v_cmpx_*` narrowing and the `vcc` branches instead of one mask per program (`test_rdna2_cfg`, `dxil.dll`-validated). *(~10% of Phase B)*
BLACKWALL_TEXT
