# Doc notes for issue 640

[[entry]]
title = RDNA BVH stack forms: short-stack wrap and RDNA4 status fields (Issue #640)
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-b
order = 640
text <<BLACKWALL_TEXT
- [x] **RDNA BVH stack forms: short-stack wrap and RDNA4 status fields ([Issue #640](https://github.com/Blackwall-xs/blackwall-core/issues/640), `n/rdna-bvh-stack-forms-short-stack-wrap-and-deferred-rdna4`):** the four DS BVH stack forms had two documented behaviours deferred: the wrap of the short stack at the configured stack size, and the RDNA4 status fields other than the rolling slot. `DsBvhStackStep` (`src/gpu/rdna2_isa.cpp`, `include/blackwall/gpu/rdna2_isa.h`) and the DXIL lowering (`src/gpu/rdna2_lifter.cpp`) now take the stack size from the instruction's OFFSET fields, `OFFSET0[4:0]` entries on the three RDNA4 forms (zero selects the full 32-slot ring) and `OFFSET1[5:4]` on the RDNA3 `ds_bvh_stack_rtn_b32` (0 to 3 for 8, 16, 32 and 64 dwords), normalise the decoded slot modulo the capacity, and wrap both the advance and the retreat at that capacity; a push on a full ring overwrites the oldest entry. The RDNA4 address is rewritten with `valid_entries`, `entries_to_tlas`, `has_tlas_in_stack`, the sticky `has_overflowed` and `blas_to_tlas_pop` from the updated state, under the countdown, clamp and last-pop rules the header documents. `test_rdna2_lds_tail` checks the reference rule at the wrap boundary and one past it on both layouts, the pop wrap, the status fields read back from the new address, and the pairs a wrong model would collapse (stack size ignored, overflow lost, the first pop's flag kept over the second pop's), and lifts one program per form with a configured stack size of 16 through `dxil.dll` with the optimizer off and on plus a size-8-versus-size-16 module difference. Phase B remains 100% (25.0% weighted) and Total AAA Title Readiness stays 100.0% (35.0 + 25.0 + 15.0 + 15.0 + 10.0). *Honest gaps:* the model carries no node-type tags, so the RDNA4 TLAS fields follow the documented countdown rule rather than classifying node pointers; the OFFSET1 triangle-pair and primitive-range flags and the sorted return order stay deferred; the emitted DXIL is validated but not executed on silicon; and no retail title was run. (no new CTest target; `test_rdna2_lds_tail` extended)
BLACKWALL_TEXT

[[entry]]
title = Issue 640 RDNA BVH stack short-stack wrap and RDNA4 status fields
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-1
order = 640
text <<BLACKWALL_TEXT
- [x] **RDNA BVH stack short-stack wrap and RDNA4 status fields (issue `#640`, `n/rdna-bvh-stack-forms-short-stack-wrap-and-deferred-rdna4`):** the four DS BVH stack forms now wrap the short stack at the size the instruction's OFFSET field carries (`OFFSET0[4:0]` entries on the three RDNA4 forms, `OFFSET1[5:4]` on the RDNA3 `ds_bvh_stack_rtn_b32`, 0 to 3 for 8, 16, 32 and 64 dwords) in both the reference rule `DsBvhStackStep` (`src/gpu/rdna2_isa.cpp`, `include/blackwall/gpu/rdna2_isa.h`) and the DXIL lowering (`src/gpu/rdna2_lifter.cpp`): the slot is normalised modulo the capacity and both the push advance and the pop retreat wrap at it. The RDNA4 address is rewritten with `valid_entries`, `entries_to_tlas`, `has_tlas_in_stack`, the sticky `has_overflowed` and `blas_to_tlas_pop` from the updated state. Verified in `test_rdna2_lds_tail`: the wrap boundary and one past it on both layouts, the pop wrap, the status fields read back from the new address, the paired cases a wrong model would collapse, and one `dxil.dll`-validated program per form with a configured stack size of 16.
BLACKWALL_TEXT

[[entry]]
title = Issue 640 RDNA BVH stack short-stack wrap and RDNA4 status fields
doc = docs/HANDOFF.md
section = handoff/milestones
order = 640
text <<BLACKWALL_TEXT
* **Issue #640 (`n/rdna-bvh-stack-forms-short-stack-wrap-and-deferred-rdna4`):** the four DS BVH stack forms (`ds_bvh_stack_rtn_b32` and the three RDNA4 push/pop forms) complete their deferred behaviour. The short-stack size arrives from the instruction's OFFSET field (`OFFSET0[4:0]` entries on RDNA4, zero selecting the full 32-slot ring; `OFFSET1[5:4]` on RDNA3, 0 to 3 for 8, 16, 32 and 64 dwords), and the stack slot wraps modulo that size on push advance, on pop retreat and on decode; a push on a full ring overwrites the oldest entry. The RDNA4 address rewrite now sets `valid_entries`, `entries_to_tlas`, `has_tlas_in_stack`, the sticky `has_overflowed` and `blas_to_tlas_pop` beside the rolling slot. `DsBvhStackStep` in `src/gpu/rdna2_isa.cpp` and the lowering in `src/gpu/rdna2_lifter.cpp` repeat the same arithmetic, and `test_rdna2_lds_tail` checks the reference rule at the wrap boundary and one past it on both layouts, the status fields, the paired cases a wrong model would collapse, and one `dxil.dll`-validated program per form at a configured stack size of 16 (no new CTest target).
BLACKWALL_TEXT
