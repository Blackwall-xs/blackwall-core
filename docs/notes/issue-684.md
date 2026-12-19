# Doc notes for issue 684

[[entry]]
title = x86-64 Prologue Relocator (Issue #684, n/x64-prologue-relocator
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 59
text <<BLACKWALL_TEXT
- [x] **x86-64 Prologue Relocator ([Issue #684](https://github.com/Blackwall-xs/blackwall-core/issues/684), `n/x64-prologue-relocator`):** `include/blackwall/runtime/x64_prologue_relocator.h` and `src/runtime/x64_prologue_relocator.cpp` add `blackwall::runtime::ValidatePrologueBytes` and `RelocateX64Prologue`, which decode legacy prefixes and optional REX, copy supported prologue instructions (push/pop, nop, ret, `rel32` call/jmp/jcc, `lea`/`mov` RIP-relative, ModRM/SIB/displacement forms) into a trampoline while rewriting RIP-relative displacements to the trampoline's address space, fail-closing on truncated, short-branch or unsupported instructions and on any relocated `disp32` outside `INT32_MIN..INT32_MAX`, and append an absolute jump-back to `src_va + stolen_bytes`. Issue #708 fixed the ModRM cursor, trampoline bounds and `0xFF` group handling, and Issue #716 followed with strict ModRM and SIB length guards so no byte is read past the source buffer, fail-closed handling of REX.W `B8..BF` mov imm64, SIB no-base `disp32` and 0x66-narrowed immediate lengths, and the failure contract that leaves `out_trampoline` and `out_stolen_bytes` untouched on every failure path (class B: compiled primitive, unwired: no runtime caller exists; verified only by `test_x64_prologue_relocator` in Release and under MSVC AddressSanitizer). Covered by `test_x64_prologue_relocator` (win32;cpu). Phase E stays at 100%; weighted total recalculates to `35.0 + 25.0 + 15.0 + 15.0 + 10.0 = 100.0% Total AAA Title Readiness`.

BLACKWALL_TEXT
