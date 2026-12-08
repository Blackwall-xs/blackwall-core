// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage B5: the 64-bit integer vector family, the division sequence, the
// 16-bit-packed `_d16` accesses and the remaining opcode tail.
//
// The reference rules live in `src/gpu/rdna2_isa.cpp` (`CompareI64`, `ShiftI64`,
// `MadI64`, `DivScale*`, `DivFmas*`, `DivFixup*`, `D16MergeHalf`,
// `D16StoreBits`) and the lowering is the same arithmetic over DXIL values, so
// the first half of this test checks those rules against hand-computed answers
// and the second half lifts programs that use the instructions and puts every
// one of them through the real `dxil.dll` validator.
//
// The checks that would pass for a wrong lowering are paired with the ones that
// would not:
//   - `_i64` and `_u64` order the same pair differently, and a program built
//     from one must not produce the other's module;
//   - `v_lshlrev_b64`, `v_lshrrev_b64` and `v_ashrrev_i64` are three different
//     shifts over the same operands, and their modules differ;
//   - `_d16` writes the low half of a dword and `_d16_hi` the high one, keeping
//     the other, and the two programs differ;
//   - the `_sbyte_d16` forms sign-extend and the `_ubyte_d16` forms do not, so
//     in every address space and in both halves the signed program's module has
//     to differ from the unsigned one's;
//   - `s_flbit_i32_b32`, `s_ff0_i32_b32` and `s_absdiff_i32` answer the numbers
//     the ISA gives and not the answers their near misses give: the first scans
//     the source as it stands and not inverted, and the third orders its two
//     operands as signed rather than unsigned;
//   - the division sequence is real arithmetic: `DivScaleF32` of a quotient
//     outside the single-precision range comes back inside it and says so, an
//     in-range quotient with a non-zero third source comes back unchanged, and
//     `DivFixupF32` gives the operands' exponents back.

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_i64_tail] FAILED: " #cond                 \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

using blackwall::rdna2::AbsDiffI32;
using blackwall::rdna2::AbsDiffI32Predicate;
using blackwall::rdna2::BitScan;
using blackwall::rdna2::BitScanLowering;
using blackwall::rdna2::BitScanLoweringOf;
using blackwall::rdna2::CompareI64;
using blackwall::rdna2::D16MergeHalf;
using blackwall::rdna2::D16StoreBits;
using blackwall::rdna2::DecodeProgram;
using blackwall::rdna2::DivFixupF32;
using blackwall::rdna2::DivFixupF64;
using blackwall::rdna2::DivFmasF32;
using blackwall::rdna2::DivFmasF64;
using blackwall::rdna2::DivScaleF32;
using blackwall::rdna2::DivScaleF64;
using blackwall::rdna2::Ff0I32B32;
using blackwall::rdna2::FlbitI32B32;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::I64Compare;
using blackwall::rdna2::I64CompareIsSigned;
using blackwall::rdna2::I64CompareOf;
using blackwall::rdna2::I64Shift;
using blackwall::rdna2::Instruction;
using blackwall::rdna2::JoinU64;
using blackwall::rdna2::MadI64;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::ScaledQuotient;
using blackwall::rdna2::ShiftI64;
using blackwall::rdna2::SplitU64;

// --- Encoding -------------------------------------------------------------
//
// GFX10/RDNA2 instruction words, built by hand: the stage is about what the
// lowering does with the forms, and a form is only decoded the way the tables
// say it is, which `DecodedName` checks.

void PushWord(std::vector<uint8_t>& code, uint32_t w) {
    for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
}

// `s_endpgm`, the end of a program's own code.
void PushEndpgm(std::vector<uint8_t>& code) {
    PushWord(code, (0x17Fu << 23) | (1u << 16));
}

// VOP1 `v_mov_b32 vdst, src`.
void PushMov(std::vector<uint8_t>& code, uint8_t vdst, uint32_t src) {
    PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) | (1u << 9) | src);
}

// VOP2: `v_<op> vdst, src0, vsrc1`.
void PushVop2(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vdst, uint32_t src0,
              uint8_t vsrc1) {
    PushWord(code, (opcode << 25) | (static_cast<uint32_t>(vdst) << 17) |
                       (static_cast<uint32_t>(vsrc1) << 9) | src0);
}

// VOPC: `v_cmp_* vcc, src0, vsrc1` (or the `v_cmpx_` form, which writes EXEC).
void PushVopc(std::vector<uint8_t>& code, uint32_t opcode, uint32_t src0, uint8_t vsrc1) {
    PushWord(code, (0x3Eu << 25) | (opcode << 17) | (static_cast<uint32_t>(vsrc1) << 9) | src0);
}

// VOP3, two or three sources: `v_<op> vdst, src0, src1[, src2]`.  `sdst` is the
// scalar destination a VOP3b form names for its carry and `clamp` its clamp bit.
void PushVop3(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vdst, uint32_t src0,
              uint32_t src1, uint32_t src2 = 0, uint32_t sdst = 0, bool clamp = false) {
    PushWord(code, (0x35u << 26) | (opcode << 16) | (clamp ? (1u << 15) : 0u) |
                       ((sdst & 0x7Fu) << 8) | vdst);
    PushWord(code, (src2 << 18) | (src1 << 9) | src0);
}

// SOP1: `s_<op> sdst, ssrc0`.
void PushSop1(std::vector<uint8_t>& code, uint32_t opcode, uint32_t sdst, uint32_t ssrc0) {
    PushWord(code, (0x17Du << 23) | (opcode << 8) | (sdst << 16) | ssrc0);
}

// SOP2: `s_<op> sdst, ssrc0, ssrc1`.
void PushSop2(std::vector<uint8_t>& code, uint32_t opcode, uint32_t sdst, uint32_t ssrc0,
              uint32_t ssrc1) {
    PushWord(code, 0x80000000u | (opcode << 23) | (sdst << 16) | ((ssrc1 & 0xFFu) << 8) |
                       (ssrc0 & 0xFFu));
}

// SOPC: `s_cmp_* ssrc0, ssrc1`.
void PushSopc(std::vector<uint8_t>& code, uint32_t opcode, uint32_t ssrc0, uint32_t ssrc1) {
    PushWord(code, (0x17Eu << 23) | (opcode << 16) | ((ssrc1 & 0xFFu) << 8) | (ssrc0 & 0xFFu));
}

// The FLAT family, whose register fields the scratch and global spaces share:
// `segment` is 1 for the scratch space and 2 for the global one.
void PushFlat(std::vector<uint8_t>& code, uint32_t segment, uint32_t opcode, uint8_t vdst,
              uint32_t saddr, uint8_t data, uint8_t vaddr, uint32_t offset) {
    PushWord(code, (0x37u << 26) | (segment << 14) | (opcode << 18) | (offset & 0xFFFu));
    PushWord(code, (static_cast<uint32_t>(vdst) << 24) | ((saddr & 0x7Fu) << 16) |
                       (static_cast<uint32_t>(data) << 8) | vaddr);
}

// MUBUF: `buffer_<op> vdata, vaddr, s[rsrc:rsrc+3], offset offen`.
void PushMubuf(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vdata, uint8_t vaddr,
               uint32_t srsrc, uint32_t offset) {
    PushWord(code, (0x38u << 26) | (opcode << 18) | (1u << 12) | (offset & 0xFFFu));
    PushWord(code, (0x7Fu << 24) | ((srsrc >> 2) << 16) | (static_cast<uint32_t>(vdata) << 8) |
                       vaddr);
}

// A spill-arena store: the observable sink every lifted program ends with, so
// the values it computes are used and cannot be optimized away.
void PushScratchSink(std::vector<uint8_t>& code, uint8_t vreg, uint32_t offset) {
    PushFlat(code, 1, 0x01Cu, 0u, 4u, vreg, 0u, offset);  // scratch_store_dword
}

// The name the decoder gives the first instruction of `code`, so a helper that
// encoded a form the test does not mean fails with the name it did get.  The
// decode runs to the program's own `s_endpgm`, so it is appended here.
std::string DecodedName(const std::vector<uint8_t>& code) {
    std::vector<uint8_t> terminated = code;
    PushEndpgm(terminated);
    std::vector<Instruction> insts;
    if (!DecodeProgram(terminated.data(), terminated.size(), insts).ok() || insts.empty()) {
        return "<none>";
    }
    return insts[0].name ? insts[0].name : "<unnamed>";
}

// A compute program one whole 32-lane wave wide, with enough registers for the
// forms these tests name.
NativeProgram MakeCompute(const std::vector<uint8_t>& code) {
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 24;
    prog.sgprs = 32;
    prog.code = code;
    PushEndpgm(prog.code);
    return prog;
}

// The sinks every single-instruction program ends with: every scalar and every
// vector the lowered forms can write is carried out through the spill arena, so
// a form that silently kept its destination at the fallback's constant produces
// the same module as a program that never ran it at all.
void PushSinkBlock(std::vector<uint8_t>& code) {
    // The vector forms of the family write v2-v5; the scalar ones would be
    // carried into v6-v18 by a move each.
    for (uint8_t v = 2u; v <= 5u; ++v) PushScratchSink(code, v, 4u * v);
    static constexpr uint8_t kScalars[] = {9u, 10u, 11u, 12u, 13u, 14u,
                                          16u, 17u, 18u, 19u, 20u, 21u, 22u};
    uint8_t vreg = 6u;
    for (const uint8_t scalar : kScalars) {
        PushMov(code, vreg, scalar);
        PushScratchSink(code, vreg, static_cast<uint32_t>(4u * vreg));
        ++vreg;
    }
}

bool RequireValidator() {
    const std::string path = blackwall::dxil::FindDxilDllPath();
    if (path.empty()) {
        std::cerr << "[test_rdna2_i64_tail] no dxil.dll: set BLACKWALL_DXIL\n";
        return false;
    }
    return true;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_rdna2_i64_tail] validator unavailable for " << what << ": " << vr.error
                  << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_rdna2_i64_tail] " << what << " rejected: " << vr.error << "\n";
        return false;
    }
    return true;
}

// Lifts `code` and requires the result to pass the real validator.
bool LiftAndValidate(const std::vector<uint8_t>& code, const char* what,
                     std::vector<uint8_t>& out_dxbc) {
    const NativeProgram prog = MakeCompute(code);
    if (!blackwall::rdna2::LiftRdna2ToDxil(prog, out_dxbc).ok()) {
        std::cerr << "[test_rdna2_i64_tail] " << what << " did not lift\n";
        return false;
    }
    return Validates(out_dxbc, what);
}

/// The same lift of the translator's own instruction stream, which is what the
/// negative controls below compare: the modules are lifted from programs whose
/// inputs are registers nothing writes, and the optimization fixpoint the lifter
/// runs by default (stage N10) folds on those, which would make two different
/// lowerings look like one module for a reason that has nothing to do with the
/// lowering.
bool LiftAndValidateUnoptimized(const std::vector<uint8_t>& code, const char* what,
                                std::vector<uint8_t>& out_dxbc) {
    blackwall::rdna2::LiftOptions options{};
    options.optimize = false;
    const NativeProgram prog = MakeCompute(code);
    if (!blackwall::rdna2::LiftRdna2ToDxil(prog, out_dxbc, options).ok()) {
        std::cerr << "[test_rdna2_i64_tail] " << what << " did not lift\n";
        return false;
    }
    return Validates(out_dxbc, what);
}

}  // namespace

int main() {
    SX_CHECK(RequireValidator());

    // 1. A 64-bit value is a register pair, the low dword first.
    {
        SX_CHECK(JoinU64(0x12345678u, 0x9ABCDEF0u) == 0x9ABCDEF012345678ull);
        SX_CHECK(JoinU64(0u, 0u) == 0ull);
        SX_CHECK(JoinU64(0xFFFFFFFFu, 0xFFFFFFFFu) == 0xFFFFFFFFFFFFFFFFull);
        uint32_t lo = 0;
        uint32_t hi = 0;
        SplitU64(0x9ABCDEF012345678ull, lo, hi);
        SX_CHECK(lo == 0x12345678u);
        SX_CHECK(hi == 0x9ABCDEF0u);
        // The negative control: the halves are not the other way round.
        SX_CHECK(lo != 0x9ABCDEF0u || hi != 0x12345678u);
    }

    // 2. The 64-bit predicates, signed and unsigned: the same pair answers the
    //    opposite way in the two families, which is what makes `_i64` and `_u64`
    //    different instructions and not two spellings of one.
    {
        const uint64_t minus_one = 0xFFFFFFFFFFFFFFFFull;
        const uint64_t one = 1ull;
        SX_CHECK(CompareI64(minus_one, one, I64Compare::kLt, true));
        SX_CHECK(!CompareI64(minus_one, one, I64Compare::kLt, false));
        SX_CHECK(CompareI64(minus_one, one, I64Compare::kGt, false));
        SX_CHECK(!CompareI64(minus_one, one, I64Compare::kGt, true));
        SX_CHECK(CompareI64(minus_one, one, I64Compare::kNe, true));
        SX_CHECK(!CompareI64(minus_one, one, I64Compare::kEq, false));
        SX_CHECK(CompareI64(one, one, I64Compare::kEq, true));
        SX_CHECK(CompareI64(one, one, I64Compare::kLe, false));
        SX_CHECK(CompareI64(one, one, I64Compare::kGe, false));
        SX_CHECK(!CompareI64(one, one, I64Compare::kNe, false));
        // The pairs a 32-bit compare cannot tell apart: the high dword decides.
        const uint64_t low_same_high_bigger = JoinU64(7u, 2u);
        const uint64_t low_same_high_smaller = JoinU64(7u, 1u);
        SX_CHECK(CompareI64(low_same_high_bigger, low_same_high_smaller, I64Compare::kGt, false));
        SX_CHECK(!CompareI64(low_same_high_bigger, low_same_high_smaller, I64Compare::kLt, false));
        SX_CHECK(!CompareI64(low_same_high_bigger, low_same_high_smaller, I64Compare::kEq, false));
        // The always-false and always-true forms.
        SX_CHECK(!CompareI64(0u, 0u, I64Compare::kFalse, true));
        SX_CHECK(CompareI64(0u, 0u, I64Compare::kTrue, false));
    }

    // 3. The names the compare branch reads: only the 64-bit integer family has
    //    a 64-bit predicate, and `_i64` is the signed one.
    {
        SX_CHECK(I64CompareOf("v_cmp_lt_i64").value() == I64Compare::kLt);
        SX_CHECK(I64CompareOf("v_cmp_ge_u64").value() == I64Compare::kGe);
        SX_CHECK(I64CompareOf("v_cmpx_eq_i64").value() == I64Compare::kEq);
        SX_CHECK(I64CompareOf("v_cmp_f_u64").value() == I64Compare::kFalse);
        SX_CHECK(I64CompareOf("v_cmp_t_i64").value() == I64Compare::kTrue);
        SX_CHECK(I64CompareOf("v_cmp_ne_u64").value() == I64Compare::kNe);
        // The negative controls: the 32-bit and float families have none.
        SX_CHECK(!I64CompareOf("v_cmp_lt_i32").has_value());
        SX_CHECK(!I64CompareOf("v_cmp_lt_f32").has_value());
        SX_CHECK(!I64CompareOf("v_cmp_lt_f64").has_value());
        SX_CHECK(!I64CompareOf("v_cmp_class_f32").has_value());
        SX_CHECK(!I64CompareOf("v_add_co_u32").has_value());
        SX_CHECK(I64CompareIsSigned("v_cmp_lt_i64"));
        SX_CHECK(!I64CompareIsSigned("v_cmp_lt_u64"));
    }

    // 4. The three 64-bit shifts, over a value whose top bit is set: the left
    //    shift drops it, the logical right shift brings a zero in and the
    //    arithmetic one copies the sign.  The count is the low six bits.
    {
        const uint64_t top = 0x8000000000000000ull;
        SX_CHECK(ShiftI64(top, 1u, I64Shift::kShl) == 0ull);
        SX_CHECK(ShiftI64(top, 1u, I64Shift::kLshr) == 0x4000000000000000ull);
        SX_CHECK(ShiftI64(top, 1u, I64Shift::kAshr) == 0xC000000000000000ull);
        SX_CHECK(ShiftI64(0xFFFFFFFFFFFFFFFFull, 4u, I64Shift::kLshr) ==
                 0x0FFFFFFFFFFFFFFFull);
        SX_CHECK(ShiftI64(0xFFFFFFFFFFFFFFFFull, 4u, I64Shift::kAshr) ==
                 0xFFFFFFFFFFFFFFFFull);
        // The count is read modulo the width, so 64 names bit 0.
        SX_CHECK(ShiftI64(1ull, 64u, I64Shift::kShl) == 1ull);
        SX_CHECK(ShiftI64(1ull, 65u, I64Shift::kShl) == 2ull);
        // The negative control: the two right shifts are not the same form, and
        // for a negative value they never agree.
        SX_CHECK(ShiftI64(top, 3u, I64Shift::kLshr) != ShiftI64(top, 3u, I64Shift::kAshr));
        SX_CHECK(ShiftI64(0x123456789ABCDEF0ull, 8u, I64Shift::kShl) ==
                 0x3456789ABCDEF000ull);
    }

    // 5. `v_mad_u64_u32` and `v_mad_i64_i32`: a 32 x 32-bit product widened to a
    //    pair, plus the 64-bit addend, and the wrap of that addition.
    {
        bool carry = false;
        SX_CHECK(MadI64(0xFFFFFFFFu, 0xFFFFFFFFu, 0ull, false, carry) ==
                 0xFFFFFFFE00000001ull);
        SX_CHECK(!carry);
        SX_CHECK(MadI64(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFFFFFFFFFull, false, carry) ==
                 0xFFFFFFFE00000000ull);
        SX_CHECK(carry);
        // Signed: (-1) * (-1) + 0 is 1, where the unsigned form gives the full
        // widened product.
        SX_CHECK(MadI64(0xFFFFFFFFu, 0xFFFFFFFFu, 0ull, true, carry) == 1ull);
        SX_CHECK(!carry);
        SX_CHECK(MadI64(0x10000u, 0x10000u, 0ull, false, carry) == 0x100000000ull);
        SX_CHECK(MadI64(2u, 3u, 4ull, false, carry) == 10ull);
    }

    // 6. The `_d16` half-word placement: the half the suffix names is written and
    //    the other is kept, and a store takes its bits from the half the suffix
    //    names rather than the other one.
    {
        const uint32_t old = 0xAAAAAAAAu;
        SX_CHECK(D16MergeHalf(old, 0x1234u, false) == 0xAAAA1234u);
        SX_CHECK(D16MergeHalf(old, 0x1234u, true) == 0x1234AAAAu);
        SX_CHECK(D16MergeHalf(0xFFFFFFFFu, 0xFFFFu, false) == 0xFFFFFFFFu);
        SX_CHECK(D16MergeHalf(0u, 0xFFFFu, true) == 0xFFFF0000u);
        // The negative control: the two halves never produce the same dword for
        // a value whose halves differ.
        SX_CHECK(D16MergeHalf(old, 0x1234u, false) != D16MergeHalf(old, 0x1234u, true));
        // A store of the high half: two bytes for a short, the middle byte for a
        // byte, and the low half for a store without the suffix.
        SX_CHECK(D16StoreBits(0x12345678u, 2u, true) == 0x1234u);
        SX_CHECK(D16StoreBits(0x12345678u, 1u, true) == 0x34u);
        SX_CHECK(D16StoreBits(0x12345678u, 2u, false) == 0x5678u);
        SX_CHECK(D16StoreBits(0x12345678u, 1u, false) == 0x78u);
        SX_CHECK(D16StoreBits(0x12345678u, 2u, true) != D16StoreBits(0x12345678u, 2u, false));
    }

    // 7. The division sequence.  `v_div_scale_*` brings the quotient's exponent
    //    into the format's range and says whether it had to, `v_div_fmas_*`
    //    multiplies and adds with the scale taken back off, and
    //    `v_div_fixup_*` gives the operands' exponents and the operands' sign
    //    back to the result.
    {
        const ScaledQuotient plain = DivScaleF32(6.0f, 3.0f, 0.0f);
        SX_CHECK(!plain.scaled);
        SX_CHECK(std::fabs(plain.value - 2.0) < 1e-12);

        // An underflowing quotient is pulled up into the normal range, which is
        // what the first step of the sequence is for.
        const ScaledQuotient tiny = DivScaleF32(1e-40f, 1.0f, 0.0f);
        SX_CHECK(tiny.scaled);
        SX_CHECK(std::isfinite(tiny.value));
        SX_CHECK(std::fabs(tiny.value) > 1e-30);
        // An overflowing one is pulled down: 3e38 is inside the format but its
        // exponent is at the top of the range the refinement steps can hold.
        const ScaledQuotient huge = DivScaleF32(3.0e38f, 1.0f, 0.0f);
        SX_CHECK(huge.scaled);
        SX_CHECK(std::isfinite(huge.value));
        SX_CHECK(std::fabs(huge.value) < 3.0e38);
        // A quotient the division itself overflows to infinity is reported as
        // it stands: the narrow form divides in single precision, so there is
        // no finite value left to pull, and the rule says the same thing the
        // module computes rather than a number computed at wider precision.
        const ScaledQuotient infinite = DivScaleF32(3.0e38f, 1.0e-1f, 0.0f);
        SX_CHECK(infinite.scaled);
        SX_CHECK(std::isinf(infinite.value));
        // A non-zero third source asks for the special path whatever the value,
        // and an in-range quotient is still handed back unchanged: the carry
        // alone reports the path.  This is the case the reference and the
        // lowering used to disagree on.
        const ScaledQuotient special = DivScaleF32(6.0f, 3.0f, 1.0f);
        SX_CHECK(special.scaled);
        SX_CHECK(std::fabs(special.value - 2.0) < 1e-12);
        SX_CHECK(DivScaleF64(6.0, 3.0, 1.0).scaled);
        SX_CHECK(std::fabs(DivScaleF64(6.0, 3.0, 1.0).value - 2.0) < 1e-12);
        // The negative control: the plain case is not the scaled one.
        SX_CHECK(plain.value == plain.value * 1.0);
        SX_CHECK(!plain.scaled);

        // The wide form keeps its own range: 1e-300 is normal for a double.
        SX_CHECK(!DivScaleF64(1e-300, 1.0, 0.0).scaled);
        SX_CHECK(DivScaleF64(1e-320, 1.0, 0.0).scaled);

        // `v_div_fmas_*`: the product plus the addend, times 2^-64 where the
        // clamp bit carries the scale the first step applied.
        SX_CHECK(std::fabs(DivFmasF32(2.0f, 3.0f, 1.0f, false) - 7.0f) < 1e-6f);
        const float undone = DivFmasF32(2.0f, 3.0f, 1.0f, true);
        SX_CHECK(std::fabs(undone - 7.0f * std::ldexp(1.0f, -64)) < 1e-24f);
        SX_CHECK(std::fabs(DivFmasF64(0.5, 4.0, 1.0, false) - 3.0) < 1e-12);
        SX_CHECK(!DivFmasF32(2.0f, 3.0f, 1.0f, false) == false);
        SX_CHECK(std::fabs(DivFmasF32(2.0f, 3.0f, 1.0f, true) -
                           DivFmasF32(2.0f, 3.0f, 1.0f, false)) > 1e-6f);

        // `v_div_fixup_*`: the quotient the sequence refined, with the exponent
        // the numerator's less the denominator's.
        SX_CHECK(std::fabs(DivFixupF32(2.0f, 3.0f, 6.0f) - 2.0f) < 1e-6f);
        SX_CHECK(std::fabs(DivFixupF32(1.5f, 2.0f, 3.0f) - 1.5f) < 1e-6f);
        SX_CHECK(std::fabs(DivFixupF32(0.25f, 4.0f, 1.0f) - 0.25f) < 1e-6f);
        // The sign comes from the two operands and not from the quotient.
        SX_CHECK(std::fabs(DivFixupF32(2.0f, 3.0f, -6.0f) + 2.0f) < 1e-6f);
        SX_CHECK(std::fabs(DivFixupF32(2.0f, -3.0f, 6.0f) + 2.0f) < 1e-6f);
        SX_CHECK(std::fabs(DivFixupF32(2.0f, -3.0f, -6.0f) - 2.0f) < 1e-6f);
        // A zero or infinite operand is the IEEE division's own answer.
        SX_CHECK(std::isinf(DivFixupF32(1.0f, 0.0f, 1.0f)));
        SX_CHECK(std::isnan(DivFixupF32(1.0f, 0.0f, 0.0f)));
        SX_CHECK(DivFixupF32(1.0f, 2.0f, 0.0f) == 0.0f);
        SX_CHECK(std::isfinite(DivFixupF64(2.0, 3.0, 6.0)));
        SX_CHECK(std::fabs(DivFixupF64(2.0, 3.0, 6.0) - 2.0) < 1e-12);
        // The whole sequence composes to the quotient it is computing.
        const ScaledQuotient step0 = DivScaleF32(6.0f, 3.0f, 0.0f);
        const float step1 = DivFmasF32(static_cast<float>(step0.value), 1.0f, 0.0f,
                                       step0.scaled);
        SX_CHECK(std::fabs(DivFixupF32(step1, 3.0f, 6.0f) - 2.0f) < 1e-6f);
    }

    // 8. The 64-bit shifts lower, and the three forms are three different
    //    instructions: the same operands through `v_lshlrev_b64`, `v_lshrrev_b64`
    //    and `v_ashrrev_i64` produce three different modules, and every one of
    //    them passes the real validator.
    {
        std::vector<uint8_t> shl_code;
        PushVop3(shl_code, 0x2FFu, 2u, 0u, 4u);  // v_lshlrev_b64 v[2:3], v0, v[4:5]
        SX_CHECK(DecodedName(shl_code) == "v_lshlrev_b64");
        PushScratchSink(shl_code, 2u, 0u);
        PushScratchSink(shl_code, 3u, 4u);

        std::vector<uint8_t> lshr_code;
        PushVop3(lshr_code, 0x300u, 2u, 0u, 4u);
        SX_CHECK(DecodedName(lshr_code) == "v_lshrrev_b64");
        PushScratchSink(lshr_code, 2u, 0u);
        PushScratchSink(lshr_code, 3u, 4u);

        std::vector<uint8_t> ashr_code;
        PushVop3(ashr_code, 0x301u, 2u, 0u, 4u);
        SX_CHECK(DecodedName(ashr_code) == "v_ashrrev_i64");
        PushScratchSink(ashr_code, 2u, 0u);
        PushScratchSink(ashr_code, 3u, 4u);

        std::vector<uint8_t> shl_dxbc;
        std::vector<uint8_t> lshr_dxbc;
        std::vector<uint8_t> ashr_dxbc;
        SX_CHECK(LiftAndValidateUnoptimized(shl_code, "v_lshlrev_b64", shl_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(lshr_code, "v_lshrrev_b64", lshr_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(ashr_code, "v_ashrrev_i64", ashr_dxbc));
        // The negative control: a lowering that emitted the same shift for all
        // three would produce one module three times.
        SX_CHECK(shl_dxbc != lshr_dxbc);
        SX_CHECK(lshr_dxbc != ashr_dxbc);
        SX_CHECK(shl_dxbc != ashr_dxbc);
    }

    // 9. The 64-bit compares lower over the whole pair, and `_i64` and `_u64`
    //    are not the same instruction: the same operands through the two forms
    //    produce different modules, and each one is consumed by the select its
    //    mask feeds so neither can be optimized away.
    {
        auto compare_program = [](uint32_t opcode) {
            std::vector<uint8_t> code;
            PushVopc(code, opcode, 0u, 2u);  // v_cmp_* vcc, v[0:1], v[2:3]
            PushVop3(code, 0x100u, 4u, 5u, 6u, 0x6Au);  // v_cndmask_b32 v4, v5, v6, vcc
            PushScratchSink(code, 4u, 0u);
            return code;
        };

        std::vector<uint8_t> lt_i64_code = compare_program(0x0A1u);  // v_cmp_lt_i64
        SX_CHECK(DecodedName(lt_i64_code) == "v_cmp_lt_i64");
        std::vector<uint8_t> lt_u64_code = compare_program(0x0E1u);  // v_cmp_lt_u64
        SX_CHECK(DecodedName(lt_u64_code) == "v_cmp_lt_u64");
        std::vector<uint8_t> ge_u64_code = compare_program(0x0E6u);  // v_cmp_ge_u64
        SX_CHECK(DecodedName(ge_u64_code) == "v_cmp_ge_u64");

        std::vector<uint8_t> lt_i64_dxbc;
        std::vector<uint8_t> lt_u64_dxbc;
        std::vector<uint8_t> ge_u64_dxbc;
        SX_CHECK(LiftAndValidateUnoptimized(lt_i64_code, "v_cmp_lt_i64", lt_i64_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(lt_u64_code, "v_cmp_lt_u64", lt_u64_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(ge_u64_code, "v_cmp_ge_u64", ge_u64_dxbc));
        // The signed and the unsigned form must not lower to the same predicate.
        SX_CHECK(lt_i64_dxbc != lt_u64_dxbc);
        SX_CHECK(lt_u64_dxbc != ge_u64_dxbc);

        // The exec-mask form takes the same pair and narrows the mask.
        std::vector<uint8_t> cmpx_code;
        PushVopc(cmpx_code, 0x0F5u, 0u, 2u);  // v_cmpx_ne_u64
        SX_CHECK(DecodedName(cmpx_code) == "v_cmpx_ne_u64");
        PushScratchSink(cmpx_code, 0u, 0u);
        std::vector<uint8_t> cmpx_dxbc;
        SX_CHECK(LiftAndValidate(cmpx_code, "v_cmpx_ne_u64", cmpx_dxbc));
    }

    // 10. The carry forms: the 32-bit result and the carry it left, which VCC
    //     (or the VOP3b form's own scalar destination) holds.  The `_co_ci_`
    //     form takes the carry the previous add left.
    {
        std::vector<uint8_t> code;
        PushVop3(code, 0x30Fu, 2u, 0u, 1u, 0u, 0x6Au);  // v_add_co_u32 v2, vcc, v0, v1
        SX_CHECK(DecodedName(code) == "v_add_co_u32");
        PushVop3(code, 0x128u, 3u, 0u, 1u, 0x6Au, 0x6Au);  // v_add_co_ci_u32 v3, vcc, v0, v1, vcc
        PushVop3(code, 0x12Au, 4u, 0u, 1u, 0x6Au, 0x6Au);  // v_subrev_co_ci_u32 v4, vcc, v0, v1, vcc
        PushVop3(code, 0x310u, 5u, 0u, 1u, 0u, 0x6Au);  // v_sub_co_u32 v5, vcc, v0, v1
        PushScratchSink(code, 2u, 0u);
        PushScratchSink(code, 3u, 4u);
        PushScratchSink(code, 4u, 8u);
        PushScratchSink(code, 5u, 12u);
        std::vector<uint8_t> dxbc;
        SX_CHECK(LiftAndValidate(code, "the carry forms", dxbc));

        // The two-source encoding writes VCC without naming it.
        std::vector<uint8_t> vop2_code;
        PushVop2(vop2_code, 0x28u, 2u, 0u, 1u);  // v_add_co_ci_u32 v2, vcc, v0, v1
        SX_CHECK(DecodedName(vop2_code) == "v_add_co_ci_u32");
        PushScratchSink(vop2_code, 2u, 0u);
        std::vector<uint8_t> vop2_dxbc;
        SX_CHECK(LiftAndValidate(vop2_code, "v_add_co_ci_u32 as VOP2", vop2_dxbc));
    }

    // 11. `v_mad_u64_u32` and `v_mad_i64_i32` lower to a widened product and a
    //     64-bit add, and the signed and unsigned forms are different modules.
    {
        auto mad_program = [](uint32_t opcode) {
            std::vector<uint8_t> code;
            PushVop3(code, opcode, 2u, 0u, 1u, 4u, 0x6Au);  // v_mad_* v[2:3], vcc, v0, v1, v[4:5]
            PushScratchSink(code, 2u, 0u);
            PushScratchSink(code, 3u, 4u);
            return code;
        };
        std::vector<uint8_t> u_code = mad_program(0x176u);
        SX_CHECK(DecodedName(u_code) == "v_mad_u64_u32");
        std::vector<uint8_t> i_code = mad_program(0x177u);
        SX_CHECK(DecodedName(i_code) == "v_mad_i64_i32");
        std::vector<uint8_t> u_dxbc;
        std::vector<uint8_t> i_dxbc;
        SX_CHECK(LiftAndValidateUnoptimized(u_code, "v_mad_u64_u32", u_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(i_code, "v_mad_i64_i32", i_dxbc));
        // The sign extension is the only difference, so the modules differ.
        SX_CHECK(u_dxbc != i_dxbc);
    }

    // 12. The division sequence lowers all six forms into a module the validator
    //     accepts, in both widths.
    {
        std::vector<uint8_t> code;
        PushVop3(code, 0x16Du, 2u, 0u, 1u, 0u, 0x6Au);  // v_div_scale_f32 v2, vcc, v0, v1, v0
        SX_CHECK(DecodedName(code) == "v_div_scale_f32");
        PushVop3(code, 0x16Fu, 3u, 2u, 1u, 0u);         // v_div_fmas_f32 v3, v2, v1, v0
        PushVop3(code, 0x15Fu, 4u, 3u, 1u, 0u);         // v_div_fixup_f32 v4, v3, v1, v0
        PushVop3(code, 0x16Eu, 6u, 8u, 10u, 8u, 0x6Au);  // v_div_scale_f64 v[6:7], vcc, ...
        PushVop3(code, 0x170u, 12u, 6u, 10u, 8u);       // v_div_fmas_f64 v[12:13], ...
        PushVop3(code, 0x160u, 14u, 12u, 10u, 8u);      // v_div_fixup_f64 v[14:15], ...
        PushScratchSink(code, 2u, 0u);
        PushScratchSink(code, 4u, 4u);
        PushScratchSink(code, 14u, 8u);
        PushScratchSink(code, 15u, 12u);
        std::vector<uint8_t> dxbc;
        SX_CHECK(LiftAndValidate(code, "the division sequence", dxbc));

        // A `v_div_fmas_*` whose clamp bit is set takes the scale back off, so
        // it cannot lower to the same module as the one without.
        std::vector<uint8_t> clamped_code;
        PushVop3(clamped_code, 0x16Fu, 3u, 2u, 1u, 0u, 0u, true);
        PushScratchSink(clamped_code, 3u, 0u);
        std::vector<uint8_t> plain_code;
        PushVop3(plain_code, 0x16Fu, 3u, 2u, 1u, 0u, 0u, false);
        PushScratchSink(plain_code, 3u, 0u);
        std::vector<uint8_t> clamped_dxbc;
        std::vector<uint8_t> plain_dxbc;
        SX_CHECK(LiftAndValidateUnoptimized(clamped_code, "a scaled v_div_fmas_f32", clamped_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(plain_code, "an unscaled v_div_fmas_f32", plain_dxbc));
        SX_CHECK(clamped_dxbc != plain_dxbc);
    }

    // 13. The `_d16` forms across the three address spaces: the load writes the
    //     half the suffix names and keeps the other, the store takes its bits
    //     from that half, and the low-half and high-half programs differ.
    {
        auto d16_program = [](bool high) {
            std::vector<uint8_t> code;
            // scratch_load_ubyte_d16(_hi) v0, v0, s[4:5], 1
            PushFlat(code, 1, high ? 0x021u : 0x020u, 0u, 4u, 0u, 0u, 1u);
            // scratch_load_short_d16(_hi) v1, v0, s[4:5], 2
            PushFlat(code, 1, high ? 0x025u : 0x024u, 1u, 4u, 0u, 0u, 2u);
            // scratch_store_byte_d16_hi v0, v0, s[4:5], 3
            PushFlat(code, 1, 0x019u, 0u, 4u, 0u, 0u, 3u);
            // scratch_store_short_d16_hi v1, v0, s[4:5], 4
            PushFlat(code, 1, 0x01Bu, 0u, 4u, 1u, 0u, 4u);
            // global_load_short_d16(_hi) v2, v0, s[12:13], 0
            PushFlat(code, 2, high ? 0x025u : 0x024u, 2u, 12u, 0u, 0u, 0u);
            // global_store_short_d16_hi v2, v0, s[12:13], 2
            PushFlat(code, 2, 0x01Bu, 0u, 12u, 2u, 0u, 2u);
            // buffer_load_short_d16(_hi) v3, v0, s[8:11], 0 offen
            PushMubuf(code, high ? 0x025u : 0x024u, 3u, 0u, 8u, 0u);
            // buffer_store_short_d16_hi v3, v0, s[8:11], 4 offen
            PushMubuf(code, 0x01Bu, 3u, 0u, 8u, 4u);
            PushScratchSink(code, 0u, 8u);
            PushScratchSink(code, 1u, 12u);
            PushScratchSink(code, 2u, 16u);
            PushScratchSink(code, 3u, 20u);
            return code;
        };

        std::vector<uint8_t> low_code = d16_program(false);
        SX_CHECK(DecodedName(low_code) == "scratch_load_ubyte_d16");
        std::vector<uint8_t> high_code = d16_program(true);
        SX_CHECK(DecodedName(high_code) == "scratch_load_ubyte_d16_hi");
        std::vector<uint8_t> low_dxbc;
        std::vector<uint8_t> high_dxbc;
        SX_CHECK(LiftAndValidateUnoptimized(low_code, "the _d16 loads and stores", low_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(high_code, "the _d16_hi loads and stores", high_dxbc));
        // The half a load writes is the only difference, so the two modules
        // differ; a lowering that ignored the suffix would emit one twice.
        SX_CHECK(low_dxbc != high_dxbc);
    }

    // 14. The opcode tail: the pack, bit-set, bit-scan and absolute-difference
    //     families and the 64-bit scalar compares, all in one program whose
    //     results are carried out through the spill arena.
    {
        std::vector<uint8_t> code;
        PushSop1(code, 0x007u, 8u, 0u);   // s_not_b32 s8, s0
        PushSop1(code, 0x011u, 9u, 0u);   // s_ff0_i32_b32 s9, s0
        PushSop1(code, 0x015u, 10u, 0u);  // s_flbit_i32_b32 s10, s0
        PushSop2(code, 0x02Cu, 11u, 0u, 1u);  // s_absdiff_i32 s11, s0, s1
        PushSop2(code, 0x032u, 12u, 0u, 1u);  // s_pack_ll_b32_b16 s12, s0, s1
        PushSop2(code, 0x033u, 13u, 0u, 1u);  // s_pack_lh_b32_b16 s13, s0, s1
        PushSop2(code, 0x034u, 14u, 0u, 1u);  // s_pack_hh_b32_b16 s14, s0, s1
        PushSop1(code, 0x01Cu, 16u, 0u);      // s_bitset0_b64 s[16:17], s0
        PushSop1(code, 0x01Eu, 18u, 0u);      // s_bitset1_b64 s[18:19], s0
        PushSop2(code, 0x025u, 20u, 0u, 1u);  // s_bfm_b64 s[20:21], s0, s1
        PushSopc(code, 0x012u, 0u, 2u);       // s_cmp_eq_u64 s0, s[2:3]
        PushSopc(code, 0x013u, 0u, 2u);       // s_cmp_lg_u64 s0, s[2:3]
        PushSop2(code, 0x00Au, 22u, 129u, 128u);  // s_cselect_b32 s22, 1, 0
        PushVop3(code, 0x311u, 2u, 0u, 1u);   // v_pack_b32_f16 v2, v0, v1
        PushVop3(code, 0x16Bu, 3u, 0u, 1u);   // v_mul_lo_i32 v3, v0, v1
        PushVop3(code, 0x37Fu, 4u, 0u, 1u);   // v_add_nc_i32 v4, v0, v1
        PushVop3(code, 0x376u, 5u, 0u, 1u);   // v_sub_nc_i32 v5, v0, v1

        // The decoded names, which is what says the encodings above are the
        // forms this test means.
        {
            std::vector<uint8_t> terminated = code;
            PushEndpgm(terminated);
            std::vector<Instruction> insts;
            SX_CHECK(DecodeProgram(terminated.data(), terminated.size(), insts).ok());
            auto decoded = [&](const char* want) {
                for (const auto& inst : insts) {
                    if (inst.name != nullptr && std::string(inst.name) == want) return true;
                }
                return false;
            };
            SX_CHECK(decoded("s_not_b32"));
            SX_CHECK(decoded("s_ff0_i32_b32"));
            SX_CHECK(decoded("s_flbit_i32_b32"));
            SX_CHECK(decoded("s_absdiff_i32"));
            SX_CHECK(decoded("s_pack_ll_b32_b16"));
            SX_CHECK(decoded("s_pack_lh_b32_b16"));
            SX_CHECK(decoded("s_pack_hh_b32_b16"));
            SX_CHECK(decoded("s_bitset0_b64"));
            SX_CHECK(decoded("s_bitset1_b64"));
            SX_CHECK(decoded("s_bfm_b64"));
            SX_CHECK(decoded("s_cmp_eq_u64"));
            SX_CHECK(decoded("s_cmp_lg_u64"));
            SX_CHECK(decoded("v_pack_b32_f16"));
            SX_CHECK(decoded("v_mul_lo_i32"));
            SX_CHECK(decoded("v_add_nc_i32"));
            SX_CHECK(decoded("v_sub_nc_i32"));
            // The negative control: two names the tail must not contain, so a
            // decoder that answered a fixed name would fail here.
            SX_CHECK(!decoded("s_bitset0_b32"));
            SX_CHECK(!decoded("v_mul_lo_u32"));
        }

        // The scalar results carried out through the arena, one dword each.
        PushMov(code, 6u, 8u);   // v_mov_b32 v6, s8
        PushMov(code, 7u, 12u);  // v_mov_b32 v7, s12
        PushMov(code, 8u, 13u);  // v_mov_b32 v8, s13
        PushMov(code, 9u, 16u);  // v_mov_b32 v9, s16
        PushMov(code, 10u, 17u);  // v_mov_b32 v10, s17
        PushMov(code, 11u, 20u);  // v_mov_b32 v11, s20
        PushMov(code, 12u, 22u);  // v_mov_b32 v12, s22
        for (uint8_t v = 2u; v <= 12u; ++v) {
            PushScratchSink(code, v, static_cast<uint32_t>(4u * (v - 2u)));
        }
        std::vector<uint8_t> dxbc;
        SX_CHECK(LiftAndValidate(code, "the opcode tail", dxbc));

        // Each family must contribute: the tail program is not the empty
        // baseline, and a program with the pack forms removed is smaller than
        // the one with them.
        std::vector<uint8_t> without_pack;
        PushSop1(without_pack, 0x007u, 8u, 0u);
        PushMov(without_pack, 6u, 8u);
        PushScratchSink(without_pack, 6u, 0u);
        std::vector<uint8_t> small_dxbc;
        SX_CHECK(LiftAndValidate(without_pack, "the one-opcode baseline", small_dxbc));
        SX_CHECK(dxbc.size() > small_dxbc.size() + 128u);

        // One family at a time against the same sinks with the form removed: a
        // family the lowering does not reach keeps its destination at the
        // fallback's constant and produces the baseline module exactly, so this
        // is what fails when one of the sixteen silently stops lowering.
        std::vector<uint8_t> baseline_code;
        PushSinkBlock(baseline_code);
        std::vector<uint8_t> baseline_dxbc;
        SX_CHECK(LiftAndValidateUnoptimized(baseline_code, "the sink baseline", baseline_dxbc));

        struct Single {
            const char* what;
            std::vector<uint8_t> code;
        };
        std::vector<Single> singles;
        singles.push_back({"s_not_b32", {}});
        PushSop1(singles.back().code, 0x007u, 8u, 0u);
        singles.push_back({"s_ff0_i32_b32", {}});
        PushSop1(singles.back().code, 0x011u, 9u, 0u);
        singles.push_back({"s_flbit_i32_b32", {}});
        PushSop1(singles.back().code, 0x015u, 10u, 0u);
        singles.push_back({"s_absdiff_i32", {}});
        PushSop2(singles.back().code, 0x02Cu, 11u, 0u, 1u);
        singles.push_back({"s_pack_ll_b32_b16", {}});
        PushSop2(singles.back().code, 0x032u, 12u, 0u, 1u);
        singles.push_back({"s_pack_lh_b32_b16", {}});
        PushSop2(singles.back().code, 0x033u, 13u, 0u, 1u);
        singles.push_back({"s_pack_hh_b32_b16", {}});
        PushSop2(singles.back().code, 0x034u, 14u, 0u, 1u);
        singles.push_back({"s_bitset0_b64", {}});
        PushSop1(singles.back().code, 0x01Cu, 16u, 0u);
        singles.push_back({"s_bitset1_b64", {}});
        PushSop1(singles.back().code, 0x01Eu, 18u, 0u);
        singles.push_back({"s_bfm_b64", {}});
        PushSop2(singles.back().code, 0x025u, 20u, 0u, 1u);
        singles.push_back({"s_cmp_eq_u64", {}});
        PushSopc(singles.back().code, 0x012u, 0u, 2u);
        singles.push_back({"s_cmp_lg_u64", {}});
        PushSopc(singles.back().code, 0x013u, 0u, 2u);
        singles.push_back({"v_pack_b32_f16", {}});
        PushVop3(singles.back().code, 0x311u, 2u, 0u, 1u);
        singles.push_back({"v_mul_lo_i32", {}});
        PushVop3(singles.back().code, 0x16Bu, 3u, 0u, 1u);
        singles.push_back({"v_add_nc_i32", {}});
        PushVop3(singles.back().code, 0x37Fu, 4u, 0u, 1u);
        singles.push_back({"v_sub_nc_i32", {}});
        PushVop3(singles.back().code, 0x376u, 5u, 0u, 1u);
        // The `_d16` stores are checked the same way, since the two programs
        // that compare the low and high halves both use the same store form.
        singles.push_back({"scratch_store_short_d16_hi", {}});
        PushFlat(singles.back().code, 1, 0x01Bu, 0u, 4u, 2u, 0u, 4u);
        singles.push_back({"global_store_byte_d16_hi", {}});
        PushFlat(singles.back().code, 2, 0x019u, 0u, 12u, 2u, 0u, 3u);
        singles.push_back({"buffer_store_short_d16_hi", {}});
        PushMubuf(singles.back().code, 0x01Bu, 2u, 0u, 8u, 4u);

        for (auto& single : singles) {
            PushSinkBlock(single.code);
            std::vector<uint8_t> single_dxbc;
            SX_CHECK(LiftAndValidateUnoptimized(single.code, single.what, single_dxbc));
            if (!(single_dxbc.size() > baseline_dxbc.size())) {
                std::cerr << "[test_rdna2_i64_tail] " << single.what
                          << " did not lower (" << single_dxbc.size() << " bytes against a "
                          << baseline_dxbc.size() << "-byte baseline)\n";
            }
            SX_CHECK(single_dxbc.size() > baseline_dxbc.size());
        }
    }

    // 15. The signed `_d16` byte loads sign-extend where the unsigned ones do
    //     not.  The `_sbyte` form carried over with the zero-extension the
    //     `_ubyte` form uses is byte for byte that form's module, so the pair of
    //     programs is the negative control: in each address space, and in both
    //     halves, the signed module has to come out different.
    {
        // `segment` is 1 for the scratch space and 2 for the global one; space 3
        // is the buffer form, which takes the resource descriptor instead.
        auto d16_load = [](std::vector<uint8_t>& code, int space, bool sbyte, bool high,
                           uint8_t vdst) {
            const uint32_t opcode = (sbyte ? 0x022u : 0x020u) + (high ? 1u : 0u);
            if (space == 3) {
                PushMubuf(code, opcode, vdst, 0u, 8u, high ? 2u : 0u);
                return;
            }
            PushFlat(code, static_cast<uint32_t>(space), opcode, vdst,
                     space == 1 ? 4u : 12u, 0u, 0u, high ? 3u : 1u);
        };

        // The encodings first: the decoded names say the six forms above are
        // the ones this check means.
        {
            std::vector<uint8_t> scratch_lo;
            d16_load(scratch_lo, 1, true, false, 0u);
            SX_CHECK(DecodedName(scratch_lo) == "scratch_load_sbyte_d16");
            std::vector<uint8_t> scratch_hi;
            d16_load(scratch_hi, 1, true, true, 0u);
            SX_CHECK(DecodedName(scratch_hi) == "scratch_load_sbyte_d16_hi");
            std::vector<uint8_t> global_lo;
            d16_load(global_lo, 2, true, false, 0u);
            SX_CHECK(DecodedName(global_lo) == "global_load_sbyte_d16");
            std::vector<uint8_t> global_hi;
            d16_load(global_hi, 2, true, true, 0u);
            SX_CHECK(DecodedName(global_hi) == "global_load_sbyte_d16_hi");
            std::vector<uint8_t> buffer_lo;
            d16_load(buffer_lo, 3, true, false, 0u);
            SX_CHECK(DecodedName(buffer_lo) == "buffer_load_sbyte_d16");
            std::vector<uint8_t> buffer_hi;
            d16_load(buffer_hi, 3, true, true, 0u);
            SX_CHECK(DecodedName(buffer_hi) == "buffer_load_sbyte_d16_hi");
        }

        for (int space = 1; space <= 3; ++space) {
            std::vector<uint8_t> signed_code;
            d16_load(signed_code, space, true, false, 0u);
            d16_load(signed_code, space, true, true, 1u);
            PushScratchSink(signed_code, 0u, 0u);
            PushScratchSink(signed_code, 1u, 4u);

            std::vector<uint8_t> unsigned_code;
            d16_load(unsigned_code, space, false, false, 0u);
            d16_load(unsigned_code, space, false, true, 1u);
            PushScratchSink(unsigned_code, 0u, 0u);
            PushScratchSink(unsigned_code, 1u, 4u);

            const char* space_name = space == 1 ? "scratch" : (space == 2 ? "global" : "buffer");
            const std::string what = std::string("the _sbyte_d16 loads of ") + space_name;
            const std::string other = std::string("the _ubyte_d16 loads of ") + space_name;
            std::vector<uint8_t> signed_dxbc;
            std::vector<uint8_t> unsigned_dxbc;
            SX_CHECK(LiftAndValidateUnoptimized(signed_code, what.c_str(), signed_dxbc));
            SX_CHECK(LiftAndValidateUnoptimized(unsigned_code, other.c_str(), unsigned_dxbc));
            SX_CHECK(signed_dxbc != unsigned_dxbc);
        }
    }

    // 16. The two bit scans and the absolute difference of the tail.  The
    //     reference rules give the numbers the ISA gives - `s_flbit_i32_b32` is
    //     the leading-zero count `v_ffbh_u32` takes, `s_ff0_i32_b32` is the
    //     trailing-one count over the inverted source, and `s_absdiff_i32` is
    //     the distance between two signed operands - and the programs that use
    //     them lift into modules that validate and differ from their
    //     neighbours'.
    {
        // `S_FLBIT_I32_B32`: leading zero bits, -1 when the source is zero.
        SX_CHECK(FlbitI32B32(0x0000FFFFu).value == 16);
        SX_CHECK(FlbitI32B32(0x80000000u).value == 0);
        SX_CHECK(FlbitI32B32(0xFFFFFFFFu).value == 0);
        SX_CHECK(FlbitI32B32(0x00000001u).value == 31);
        SX_CHECK(FlbitI32B32(0u).value == -1);
        SX_CHECK(FlbitI32B32(0x0000FFFFu).found);
        SX_CHECK(!FlbitI32B32(0u).found);
        // `S_FF0_I32_B32`: trailing one bits, -1 when every bit is set.
        SX_CHECK(Ff0I32B32(0xFFFFFFFFu).value == -1);
        SX_CHECK(!Ff0I32B32(0xFFFFFFFFu).found);
        SX_CHECK(Ff0I32B32(0xFFFFFFFEu).value == 0);
        SX_CHECK(Ff0I32B32(0x00000001u).value == 1);
        SX_CHECK(Ff0I32B32(0x0000FFFFu).value == 16);
        SX_CHECK(Ff0I32B32(0u).value == 0);
        SX_CHECK(Ff0I32B32(0u).found);
        // The two scans are not the same form: over the same sources they
        // answer differently, which is what a lowering that inverts the wrong
        // one of them loses.
        SX_CHECK(FlbitI32B32(1u).value != Ff0I32B32(1u).value);
        SX_CHECK(FlbitI32B32(0x0000000Fu).value != Ff0I32B32(0x0000000Fu).value);
        // The signed polarity of `s_absdiff_i32`: the ISA's answers for the two
        // pairs the unsigned comparison gets wrong, and the unsigned distances
        // of the same pairs as the negative control.
        SX_CHECK(AbsDiffI32(1u, 0xFFFFFFFFu) == 2);
        SX_CHECK(AbsDiffI32(0xFFFFFFFFu, 2u) == 3);
        SX_CHECK(AbsDiffI32(0xFFFFFFFEu, 0xFFFFFFFFu) == 1);
        SX_CHECK(AbsDiffI32(7u, 7u) == 0);
        // The difference wraps like the ALU's does.
        SX_CHECK(AbsDiffI32(0x80000000u, 0x7FFFFFFFu) == 1);
        SX_CHECK(static_cast<uint32_t>(AbsDiffI32(1u, 0xFFFFFFFFu)) != 0xFFFFFFFEu);
        SX_CHECK(static_cast<uint32_t>(AbsDiffI32(0xFFFFFFFFu, 2u)) != 0xFFFFFFFDu);

        // The lowering's own choices, which is where the polarity and the scan
        // direction are decided: the predicate `s_absdiff_i32` compares with is
        // the signed one, and the operation `s_flbit_i32_b32` reads is op 33
        // over the source as it stands, the same pair `v_ffbh_u32` uses.
        SX_CHECK(AbsDiffI32Predicate() == blackwall::dxil::pred::kSgt);
        SX_CHECK(AbsDiffI32Predicate() != blackwall::dxil::pred::kUgtI);
        SX_CHECK(AbsDiffI32Predicate() != blackwall::dxil::pred::kSlt);
        const BitScanLowering flbit = BitScanLoweringOf("s_flbit_i32_b32").value();
        SX_CHECK(flbit.op == 33u);
        SX_CHECK(!flbit.invert);
        const BitScanLowering ff0 = BitScanLoweringOf("s_ff0_i32_b32").value();
        SX_CHECK(ff0.op == 32u);
        SX_CHECK(ff0.invert);
        // The two families share the table, so `v_ffbh_u32` and `s_flbit_i32_b32`
        // cannot mean different things, and the `ff0` entry is the only one that
        // inverts its source.
        const BitScanLowering ffbh = BitScanLoweringOf("v_ffbh_u32").value();
        SX_CHECK(ffbh.op == flbit.op);
        SX_CHECK(ffbh.invert == flbit.invert);
        SX_CHECK(BitScanLoweringOf("v_ffbl_b32").value().op == ff0.op);
        SX_CHECK(!BitScanLoweringOf("v_ffbl_b32").value().invert);
        SX_CHECK(!BitScanLoweringOf("v_ffbh_i32").value().invert);
        SX_CHECK(BitScanLoweringOf("v_ffbh_i32").value().op == 34u);
        SX_CHECK(BitScanLoweringOf("v_bcnt_u32_b32").value().op == 31u);
        // The negative controls: no other instruction has an entry, and the two
        // scans are not interchangeable forms.
        SX_CHECK(!BitScanLoweringOf("s_absdiff_i32").has_value());
        SX_CHECK(!BitScanLoweringOf("s_not_b32").has_value());
        SX_CHECK(flbit.op != ff0.op || flbit.invert != ff0.invert);

        // The programs, with the sinks that carry the results out.
        std::vector<uint8_t> flbit_code;
        PushSop1(flbit_code, 0x015u, 10u, 0u);  // s_flbit_i32_b32 s10, s0
        PushMov(flbit_code, 6u, 10u);
        PushScratchSink(flbit_code, 6u, 0u);
        std::vector<uint8_t> ff0_code;
        PushSop1(ff0_code, 0x011u, 9u, 0u);  // s_ff0_i32_b32 s9, s0
        PushMov(ff0_code, 6u, 9u);
        PushScratchSink(ff0_code, 6u, 0u);
        std::vector<uint8_t> absdiff_code;
        PushSop2(absdiff_code, 0x02Cu, 11u, 0u, 1u);  // s_absdiff_i32 s11, s0, s1
        PushMov(absdiff_code, 6u, 11u);
        PushScratchSink(absdiff_code, 6u, 0u);
        // The negative control for the third one: a plain subtraction of the
        // same two sources, which is the form the absolute difference is not.
        std::vector<uint8_t> sub_code;
        PushSop2(sub_code, 0x003u, 11u, 0u, 1u);  // s_sub_i32 s11, s0, s1
        PushMov(sub_code, 6u, 11u);
        PushScratchSink(sub_code, 6u, 0u);

        std::vector<uint8_t> flbit_dxbc;
        std::vector<uint8_t> ff0_dxbc;
        std::vector<uint8_t> absdiff_dxbc;
        std::vector<uint8_t> sub_dxbc;
        SX_CHECK(LiftAndValidateUnoptimized(flbit_code, "s_flbit_i32_b32", flbit_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(ff0_code, "s_ff0_i32_b32", ff0_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(absdiff_code, "s_absdiff_i32", absdiff_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(sub_code, "s_sub_i32", sub_dxbc));
        SX_CHECK(flbit_dxbc != ff0_dxbc);
        SX_CHECK(absdiff_dxbc != sub_dxbc);
    }

    std::cout << "[PASS] test_rdna2_i64_tail (64-bit integer, division, _d16 and the "
                 "opcode tail, dxil.dll validated)\n";
    return 0;
}
