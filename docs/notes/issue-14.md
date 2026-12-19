# Doc notes for issue 14

[[entry]]
title = B4 - Wave64 Emulation & Cross-Lane (Issue #14, n/rdna2-wave64-permlane
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-b-early
order = 2
text <<BLACKWALL_TEXT
- [x] **B4 \u2014 Wave64 Emulation & Cross-Lane ([Issue #14](https://github.com/Blackwall-xs/blackwall-core/issues/14), `n/rdna2-wave64-permlane`):** the lane model lives in `src/gpu/rdna2_isa.cpp` - one table per DPP16 control of the RDNA2 `dpp_ctrl` set (`quad_perm`, `row_shl`/`row_shr`/`row_ror`, `row_mirror`, `row_half_mirror`), the three-bit selectors of DPP8, and `v_permlane16_b32`/`v_permlanex16_b32` - and the lifter turns it into `dx.op.waveReadLaneAt` with the ISA's row and bank masks, its `bound_ctrl` zero for a source lane outside the control's reach, its `fi` fetch of an inactive lane and the destination's own value everywhere else. A DPP modifier rewrites the instruction's first source and nothing else, so a second source that names the same VGPR still reads the thread's own lane. A wave64 program runs on 32-lane host waves by taking its guest lane from the thread's half of its group, keeping the 64-lane masks as data, and refusing with a stated reason the lane-addressed forms two host waves cannot serve, as it refuses the DPP controls RDNA2 does not have, including the gfx11-only `row_share` (`0x150`) and `row_xmask` (`0x160`) (`test_rdna2_wave64_dpp`, `dxil.dll`-validated). *(~7% of Phase B)*
BLACKWALL_TEXT
