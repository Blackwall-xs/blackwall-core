# Doc notes for issue 140

[[entry]]
title = F23 - FSSM Root Layout & Resource Bindings (Issue #140, n/f23-rdna2-fssm-resource-bindings
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-b
order = 16
text <<BLACKWALL_TEXT
- [x] **F23 - FSSM Root Layout & Resource Bindings ([Issue #140](https://github.com/Blackwall-xs/blackwall-core/issues/140), `n/f23-rdna2-fssm-resource-bindings`):** the FSSM stage record's own `layout` and `used` tables now drive the DXIL bindings a program's descriptor operands name, instead of the register/4 guess in space 0 with a one-register range, a 64 KiB constant buffer and four f32 components. `rdna2::LiftResourceBindings` resolves a descriptor through SSA copies, phis and spill reloads back to the user-data dword it came from, distinguishes an `s_load_dwordx4`/`x8` descriptor-table fetch from a constant-buffer load and a root SRV/UAV read, and carries the table's register space, lower bound and span, the view's `ResourceKind`, element type and component count, a structured buffer's stride and a constant buffer's own size through `dx.resources`, `dx.op.annotateHandle` and `PSV0` (whose binding records and `dx.op.createHandleFromBinding` ranges state the same space and bounds). A descriptor a compute program reloads from its spilled user-SGPR table resolves back to the root parameter it was spilled from, a fetch at a run-time table offset becomes a range with a computed index, and a structured view's raw accesses become its element index and in-element offset. `test_shader_pipeline` test 29 checks the resolved bindings and validates the metadata-driven modules with `dxil.dll`. *Honest gaps:* the metadata interpretation is this tree's contract (no retail FSSM was compared against), a descriptor that resolves inside a 32-bit-constant root is left on the fallback, and structured atomics are not converted. *(stage F23)*
BLACKWALL_TEXT
