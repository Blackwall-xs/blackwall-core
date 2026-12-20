# Doc notes for issue 571

[[entry]]
title = The remaining unlowered GFX10 scalar forms (Issue #571, test_rdna2_f41_final and test_rdna2_cfg, dxil.dll-validated
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-b
order = 7
text <<BLACKWALL_TEXT
- [x] **The remaining unlowered GFX10 scalar forms ([Issue #571](https://github.com/Blackwall-xs/blackwall-core/issues/571), `test_rdna2_f41_final` and `test_rdna2_cfg`, `dxil.dll`-validated):** the six scalar forms outside the tracker's 468. **The wave-mask writes:** `s_andn1_wrexec_b32`/`_b64` and `s_andn2_wrexec_b32`/`_b64` share the `saveexec` predicate (`n1` complements the source, `n2` complements the mask the instruction found in EXEC), write the computed mask into EXEC and into their destination, and set SCC to whether any lane is left active; the four lift in their own wave width, report nothing unsupported, validate, and differ from the zero fallback and from each other. **The swap-call:** `s_swappc_b64` writes the `{pc, 0}` return address pair like `s_call_b64`, and a constant source pair (a literal `s_mov_b32`, or `s_getpc_b64` plus a literal delta) bounds the callee and its return point as block leaders; an unbounded pair stops the decoded path. **The exception return:** `s_rfe_b64` follows the same bounded indirect exit path as `s_setpc_b64` from its constant source pair (the privilege bit is not modelled), and the IR no longer refuses it in `ComputeEffects`. **The report:** `LiftReport::unsupported_opcodes` names none of the six, `LiftOptions::UnsupportedOpcode::kReject` accepts them, and the old unsupported-form examples moved to `image_load_by2` (issue #630 has since lifted the multi-element image forms, so those examples now use the SMEM cache probe `s_atc_probe`). The tracker stays at 468 of 468 because these forms were already outside its count.
BLACKWALL_TEXT
