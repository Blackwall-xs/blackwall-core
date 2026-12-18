// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::runtime {

// Returns true when every byte of `expected` matches `code` under `mask`
// (mask applied to both sides when non-null), fail-closed false on null
// pointers, an empty expected pattern, or a code buffer shorter than the
// pattern.
bool ValidatePrologueBytes(const uint8_t* code, size_t code_len,
                           const uint8_t* expected, const uint8_t* mask,
                           size_t expected_len) noexcept;

// Relocates a guest x86-64 prologue at `src_va` of `src_len` bytes into a
// trampoline at `trampoline_va`, stealing at least `min_patch_bytes` of the
// prologue, and appends an absolute jump-back to `src_va + stolen_bytes`.
//
// `out_trampoline` receives the relocated prologue plus the jump-back stub.
// `out_stolen_bytes` receives the total number of source bytes stolen. Both
// output parameters are written only on success and keep their pre-call value
// on every failure path.
// Returns InvalidArgument on bad input, a truncated instruction, an
// unsupported short branch, or a relocated RIP-relative displacement that
// cannot be expressed as int32, and NotImplemented on opcodes the decoder does
// not handle (including REX.W mov r64, imm64).
Status RelocateX64Prologue(const uint8_t* src_code, size_t src_len,
                           uint64_t src_va, uint64_t trampoline_va,
                           size_t min_patch_bytes, std::vector<uint8_t>* out_trampoline,
                           size_t* out_stolen_bytes) noexcept;

}  // namespace blackwall::runtime
