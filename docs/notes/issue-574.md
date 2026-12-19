# Doc notes for issue 574

[[entry]]
title = Issue #574 - v_trig_preop_f64 final scale fix
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-b
order = 1
text <<BLACKWALL_TEXT
- [x] **Issue #574 \u2014 `v_trig_preop_f64` final scale fix:** the lowering’s final scale double-counted the 1023 exponent bias (`1023 - 53 - shift` instead of `-53 - shift`), so it answered the unscaled 53-bit 2/pi window where `TrigPreopF64Bits` answers the scaled value. `src/gpu/rdna2_lifter.cpp` now matches the CPU reference rule exactly, and `test_rdna2_f64_softops` pins its bit pattern across the angle range boundaries (`test_rdna2_f64_softops`, device-free). (*~1% of Phase B*)
BLACKWALL_TEXT
