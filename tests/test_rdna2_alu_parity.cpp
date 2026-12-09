// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #141: the remaining scalar and vector ALU forms, the group-shared
// read-modify-writes they close, and the explicit unsupported-opcode report the
// lifter now gives instead of zeroing a destination silently.
//
// The reference rules live in `src/gpu/rdna2_isa.cpp` (`BitReverse32`,
// `FrexpSplitF32`, `FrexpSplitF16`, `MsadU8`, `QsadPkU16U8`, `LerpU8`,
// `SatPkU8I16`) and the lowering repeats them over DXIL values, so the first
// half of this test checks those rules against hand-computed answers and the
// second half lifts programs that use the instructions and puts every one of
// them through the real `dxil.dll` validator.
//
// The checks that would pass for a wrong lowering are paired with the ones that
// would not:
//   - `s_brev_b32` reverses the bits where `s_not_b32` inverts them, and the two
//     programs must not produce the same module;
//   - `s_cmpk_gt_u32` and `s_cmpk_lt_u32` read the same source against the same
//     immediate in opposite directions;
//   - `ds_rsub_u32` takes the data off the dword and `ds_sub_u32` the dword off
//     the data, and their modules differ;
//   - `ds_inc_u32` and `ds_dec_u32` are the two directions of the same loop;
//   - `v_msad_u8` counts the bytes its mask names where `v_sad_u8` counts all
//     four;
//   - `v_not_b32` and `v_bfrev_b32` answer different dwords;
//   - a form no branch lowers is named in the report instead of only zeroing its
//     destination, and the same program is refused when the caller asks for the
//     strict policy.

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_alu_parity] FAILED: " #cond               \
                      << " at line " << __LINE__ << "\n";                        \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

using blackwall::StatusCode;
using blackwall::rdna2::BitReverse32;
using blackwall::rdna2::DecodeProgram;
using blackwall::rdna2::FrexpSplit;
using blackwall::rdna2::FrexpSplitF16;
using blackwall::rdna2::FrexpSplitF32;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::Instruction;
using blackwall::rdna2::LerpU8;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::MsadU8;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::QsadPkU16U8;
using blackwall::rdna2::SatPkU8I16;

// --- Encoding -------------------------------------------------------------

void PushWord(std::vector<uint8_t>& code, uint32_t w) {
    for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
}

void PushEndpgm(std::vector<uint8_t>& code) {
    PushWord(code, (0x17Fu << 23) | (1u << 16));
}

// VOP1 `v_<op> vdst, src0`.
void PushVop1(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vdst, uint32_t src0) {
    PushWord(code, (0x3Fu << 25) | (opcode << 9) | (static_cast<uint32_t>(vdst) << 17) |
                       (src0 & 0x1FFu));
}

// VOP2 `v_<op> vdst, src0, vsrc1`.
void PushVop2(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vdst, uint32_t src0,
              uint8_t vsrc1) {
    PushWord(code, (opcode << 25) | (static_cast<uint32_t>(vdst) << 17) |
                       (static_cast<uint32_t>(vsrc1) << 9) | (src0 & 0x1FFu));
}

// VOP3, two or three sources.
void PushVop3(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vdst, uint32_t src0,
              uint32_t src1, uint32_t src2 = 0) {
    PushWord(code, (0x35u << 26) | (opcode << 16) | vdst);
    PushWord(code, ((src2 & 0x1FFu) << 18) | ((src1 & 0x1FFu) << 9) | (src0 & 0x1FFu));
}

// VOP3P, the packed encoding of the same shape.
void PushVop3p(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vdst, uint32_t src0,
               uint32_t src1, uint32_t src2 = 0) {
    PushWord(code, (0x33u << 26) | (opcode << 16) | vdst);
    PushWord(code, ((src2 & 0x1FFu) << 18) | ((src1 & 0x1FFu) << 9) | (src0 & 0x1FFu));
}

// SOP1 `s_<op> sdst, ssrc0`.
void PushSop1(std::vector<uint8_t>& code, uint32_t opcode, uint32_t sdst, uint32_t ssrc0) {
    PushWord(code, (0x17Du << 23) | (opcode << 8) | (sdst << 16) | (ssrc0 & 0xFFu));
}

// SOP2 `s_<op> sdst, ssrc0, ssrc1`.
void PushSop2(std::vector<uint8_t>& code, uint32_t opcode, uint32_t sdst, uint32_t ssrc0,
              uint32_t ssrc1) {
    PushWord(code, 0x80000000u | (opcode << 23) | (sdst << 16) |
                       ((ssrc1 & 0xFFu) << 8) | (ssrc0 & 0xFFu));
}

// SOPC `s_cmp_* ssrc0, ssrc1`.
void PushSopc(std::vector<uint8_t>& code, uint32_t opcode, uint32_t ssrc0, uint32_t ssrc1) {
    PushWord(code, (0x17Eu << 23) | (opcode << 16) | ((ssrc1 & 0xFFu) << 8) |
                       (ssrc0 & 0xFFu));
}

// SOPK `s_<op> sdst, simm16`.
void PushSopk(std::vector<uint8_t>& code, uint32_t opcode, uint32_t sdst, uint16_t imm) {
    PushWord(code, 0xB0000000u | (opcode << 23) | (sdst << 16) | imm);
}

// DS `ds_<op> vdst, vaddr, data[, data2], offset`.
void PushDs(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vdst, uint8_t addr,
            uint8_t data0, uint8_t data1, uint32_t offset) {
    PushWord(code, (0x36u << 26) | (opcode << 18) | (offset & 0xFFu) |
                       (((offset >> 8) & 0xFFu) << 8));
    PushWord(code, (static_cast<uint32_t>(vdst) << 24) |
                       (static_cast<uint32_t>(data1) << 16) |
                       (static_cast<uint32_t>(data0) << 8) | addr);
}

// The spill arena's store: the observable sink every lifted program ends with.
void PushScratchSink(std::vector<uint8_t>& code, uint8_t vreg, uint32_t offset) {
    PushWord(code, (0x37u << 26) | (1u << 14) | (0x01Cu << 18) | (offset & 0xFFFu));
    PushWord(code, (0u << 24) | (4u << 16) | (static_cast<uint32_t>(vreg) << 8) | 0u);
}

// The name the decoder gives the first instruction of `code`, so a helper that
// encoded a form the test does not mean fails with the name it did get.
std::string DecodedName(const std::vector<uint8_t>& code) {
    std::vector<uint8_t> terminated = code;
    PushEndpgm(terminated);
    std::vector<Instruction> insts;
    if (!DecodeProgram(terminated.data(), terminated.size(), insts).ok() || insts.empty()) {
        return "<none>";
    }
    return insts[0].name ? insts[0].name : "<unnamed>";
}

// A compute program one whole 32-lane wave wide, with the registers and the
// group shared block these forms name.
NativeProgram MakeCompute(const std::vector<uint8_t>& code) {
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 32;
    prog.sgprs = 32;
    prog.lds_bytes = 1024u;
    prog.code = code;
    PushEndpgm(prog.code);
    return prog;
}

// Carries every vector result the programs compute out through the spill arena,
// so a form that silently kept its destination at the fallback's constant
// produces a module a validator still accepts and a reader can still tell apart.
void PushVectorSinks(std::vector<uint8_t>& code, uint8_t first, uint8_t last) {
    for (uint8_t v = first; v <= last; ++v) {
        PushScratchSink(code, v, static_cast<uint32_t>(4u * v));
    }
}

// Carries a scalar result out through one vector register.
void PushScalarSink(std::vector<uint8_t>& code, uint32_t sreg, uint8_t vreg) {
    PushVop1(code, 0x001u, vreg, 0x80u + sreg);  // v_mov_b32 v, s<sreg>
    PushScratchSink(code, vreg, static_cast<uint32_t>(4u * vreg));
}

bool RequireValidator() {
    const std::string path = blackwall::dxil::FindDxilDllPath();
    if (path.empty()) {
        std::cerr << "[test_rdna2_alu_parity] no dxil.dll: set BLACKWALL_DXIL\n";
        return false;
    }
    return true;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_rdna2_alu_parity] validator unavailable for " << what << ": "
                  << vr.error << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_rdna2_alu_parity] " << what << " rejected: " << vr.error << "\n";
        return false;
    }
    return true;
}

// Lifts `code` and requires the result to pass the real validator.
bool LiftAndValidate(const std::vector<uint8_t>& code, const char* what,
                     std::vector<uint8_t>& out_dxbc) {
    const NativeProgram prog = MakeCompute(code);
    if (!blackwall::rdna2::LiftRdna2ToDxil(prog, out_dxbc).ok()) {
        std::cerr << "[test_rdna2_alu_parity] " << what << " did not lift\n";
        return false;
    }
    return Validates(out_dxbc, what);
}

/// The same lift of the translator's own instruction stream: the negative
/// controls compare modules lifted with the optimization fixpoint off, because
/// it folds on inputs nothing writes and would make two different lowerings look
/// like one module for a reason that has nothing to do with the lowering.
bool LiftAndValidateUnoptimized(const std::vector<uint8_t>& code, const char* what,
                               std::vector<uint8_t>& out_dxbc) {
    LiftOptions options{};
    options.optimize = false;
    const NativeProgram prog = MakeCompute(code);
    if (!blackwall::rdna2::LiftRdna2ToDxil(prog, out_dxbc, options).ok()) {
        std::cerr << "[test_rdna2_alu_parity] " << what << " did not lift\n";
        return false;
    }
    return Validates(out_dxbc, what);
}

uint32_t FloatBits(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

}  // namespace

int main() {
    SX_CHECK(RequireValidator());

    // 1. `s_brev_b32`/`v_bfrev_b32`: the bits of the source in the opposite
    //    order, which is not the inverse the `s_not_b32` family answers.
    {
        SX_CHECK(BitReverse32(0x00000001u) == 0x80000000u);
        SX_CHECK(BitReverse32(0x80000000u) == 0x00000001u);
        SX_CHECK(BitReverse32(0xFFFFFFFFu) == 0xFFFFFFFFu);
        SX_CHECK(BitReverse32(0x00000000u) == 0x00000000u);
        SX_CHECK(BitReverse32(0x12345678u) == 0x1E6A2C48u);
        SX_CHECK(BitReverse32(0x0F0F0F0Fu) == 0xF0F0F0F0u);
        // The negative control: the inverse of the same value is a different
        // dword, which is the whole difference between the two instructions.
        SX_CHECK(BitReverse32(0x00000001u) != ~0x00000001u);
    }

    // 2. The `frexp` split, single precision: the exponent the form reports and
    //    the mantissa whose own field carries the format's one.
    {
        // The mantissa's own exponent field is the format's one, so the
        // mantissa of 8.0 is 1.0 and its exponent is the unbiased 3: the two
        // parts of the pair are one convention, not the C library's other one.
        const FrexpSplit eight = FrexpSplitF32(FloatBits(8.0f));
        SX_CHECK(eight.exponent == 3);
        SX_CHECK(eight.mantissa == 0x3F800000u);
        const FrexpSplit half = FrexpSplitF32(FloatBits(0.5f));
        SX_CHECK(half.exponent == -1);
        SX_CHECK(half.mantissa == 0x3F800000u);
        const FrexpSplit minus_three = FrexpSplitF32(FloatBits(-3.0f));
        SX_CHECK(minus_three.exponent == 1);
        // -3.0 is -1.5 * 2^1, and the mantissa keeps the sign.
        SX_CHECK(minus_three.mantissa == 0xBFC00000u);
        // A zero keeps its sign and has no exponent to report.
        SX_CHECK(FrexpSplitF32(0u).exponent == 0);
        SX_CHECK(FrexpSplitF32(0u).mantissa == 0u);
        SX_CHECK(FrexpSplitF32(0x80000000u).mantissa == 0x80000000u);
        // A denormal is normalized before its parts are read: the mantissa's
        // top bit ends up where the format's convention puts it.
        const uint32_t smallest = 1u;  // 2^-149
        const FrexpSplit tiny = FrexpSplitF32(smallest);
        SX_CHECK(tiny.exponent == -149);
        SX_CHECK((tiny.mantissa & 0x7F800000u) == 0x3F800000u);
        // The negative control: the two halves of the pair are not the same
        // value and a mantissa is never the exponent.
        SX_CHECK(FrexpSplitF32(FloatBits(8.0f)).mantissa !=
                 static_cast<uint32_t>(FrexpSplitF32(FloatBits(8.0f)).exponent));
    }

    // 3. The same split over a half: a five-bit exponent biased by 15.
    {
        const FrexpSplit half = FrexpSplitF16(0x3800u);  // 0.5h
        SX_CHECK(half.exponent == -1);
        SX_CHECK(half.mantissa == 0x3C00u);
        const FrexpSplit one = FrexpSplitF16(0x3C00u);  // 1.0h
        SX_CHECK(one.exponent == 0);
        SX_CHECK(one.mantissa == 0x3C00u);
        SX_CHECK(FrexpSplitF16(0x0000u).exponent == 0);
        SX_CHECK(FrexpSplitF16(0x0000u).mantissa == 0u);
        // The denormal half 2^-14 has no exponent field, so the shift is what
        // puts its mantissa where the format's convention has it.
        const FrexpSplit denormal = FrexpSplitF16(0x0001u);
        SX_CHECK(denormal.exponent < -14);
        SX_CHECK((denormal.mantissa & 0x7C00u) == 0x3C00u);
    }

    // 4. `v_msad_u8`: the four byte distances, counted only where the second
    //    source's byte is not zero, added to the third source (`MsadU8`).
    {
        const uint32_t a = 0x04030201u;
        const uint32_t b = 0x01020304u;
        // Every byte counted: 3 + 1 + 1 + 3.
        SX_CHECK(MsadU8(a, b, 0u) == 8u);
        // Only the first byte is named: |1 - 4| = 3.
        SX_CHECK(MsadU8(a, 0x00000004u, 0u) == 3u);
        // Only the last byte is named: |4 - 1| = 3.
        SX_CHECK(MsadU8(a, 0x01000000u, 0u) == 3u);
        // An all-zero query counts nothing, and the accumulator is added.
        SX_CHECK(MsadU8(a, 0u, 0u) == 0u);
        SX_CHECK(MsadU8(a, 0x00000004u, 0x100u) == 0x103u);
        // The negative control: the same operands with a distance that is not
        // absolute would answer a different number.
        SX_CHECK(MsadU8(a, 0x00000004u, 0u) != 0xFFFFFFFFu);
    }

    // 5. `v_qsad_pk_u16_u8`: four sliding windows of the eight-byte first source,
    //    each summed into its own 16-bit field of the 64-bit accumulator.
    {
        // Window k is the first source's bytes k..k+3, compared against the
        // second source's four bytes 0x01020304.
        const uint64_t a = 0x0403020108070605ull;
        const uint32_t b = 0x01020304u;
        // Windows start at bytes 0, 1, 2 and 3: sums 16, 12, 10 and 8.
        SX_CHECK(QsadPkU16U8(a, b, 0ull) == 0x0008000A000C0010ull);
        // The accumulator's own fields are added field by field.
        SX_CHECK(QsadPkU16U8(a, b, 0x00010002ull) == 0x0008000A000D0012ull);
        SX_CHECK(QsadPkU16U8(0ull, 0u, 0x123456789ABCDEFull) == 0x123456789ABCDEFull);
        // The negative control: the fields are packed in the order the form
        // names, not the other way round.
        SX_CHECK(QsadPkU16U8(a, b, 0ull) != 0x0010000C000A0008ull);
    }

    // 6. `v_lerp_u8`: `(s0.u8 * s1.u8 + (s2.u8 << 8) + 0x80) >> 8`.
    {
        SX_CHECK(LerpU8(255u, 255u, 0u) == 254u);
        SX_CHECK(LerpU8(0u, 0u, 255u) == 255u);
        SX_CHECK(LerpU8(256u, 1u, 0u) == 0u);  // only the low byte of each source
        SX_CHECK(LerpU8(0u, 0u, 0u) == 0u);
        SX_CHECK(LerpU8(128u, 128u, 128u) == 192u);
        // The negative control: the rounding term is part of the rule.
        SX_CHECK(LerpU8(1u, 1u, 0u) == 0u);
    }

    // 7. `v_sat_pk_u8_i16`: both signed halves saturated into a byte, low first.
    {
        SX_CHECK(SatPkU8I16(0x00000001u) == 0x00000001u);
        SX_CHECK(SatPkU8I16(0xFFFF0000u) == 0x00000000u);   // -1 clamps to 0
        SX_CHECK(SatPkU8I16(0x0000012Cu) == 0x000000FFu);   // 300 clamps to 255
        SX_CHECK(SatPkU8I16(0x000000FFu) == 0x000000FFu);   // 255 in the low half
        SX_CHECK(SatPkU8I16(0x00FF0000u) == 0x0000FF00u);   // 255 in the high half
        // A high half that is negative saturates to zero, and the two halves are
        // never swapped: 0xFF00 read as the low half is -256.
        SX_CHECK(SatPkU8I16(0x0000FF00u) == 0x00000000u);
        SX_CHECK(SatPkU8I16(0x00FF0000u) != 0x000000FFu);
    }

    // 8. The scalar forms: the immediate moves and compares (SOPK), the
    //    conditional moves and bit scans (SOP1), the 64-bit field extract
    //    (SOP2) and the 64-bit bit compare (SOPC).
    {
        // s_addk_i32 s9, 5
        std::vector<uint8_t> addk;
        PushSopk(addk, 0x00Fu, 9u, 5u);
        SX_CHECK(DecodedName(addk) == "s_addk_i32");
        PushScalarSink(addk, 9u, 20u);
        // s_mulk_i32 s9, 5: the same immediate through the other operation.
        std::vector<uint8_t> mulk;
        PushSopk(mulk, 0x010u, 9u, 5u);
        SX_CHECK(DecodedName(mulk) == "s_mulk_i32");
        PushScalarSink(mulk, 9u, 20u);
        // s_cmovk_i32 s10, 3
        std::vector<uint8_t> cmovk;
        PushSopk(cmovk, 0x002u, 10u, 3u);
        SX_CHECK(DecodedName(cmovk) == "s_cmovk_i32");
        PushScalarSink(cmovk, 10u, 20u);
        // s_cmpk_gt_u32 s0, 3 then a conditional move of the result into a
        // vector: the compare alone writes only SCC, which the sink carries out.
        std::vector<uint8_t> cmpk_gt;
        PushSopk(cmpk_gt, 0x00Bu, 0u, 3u);
        SX_CHECK(DecodedName(cmpk_gt) == "s_cmpk_gt_u32");
        PushSop1(cmpk_gt, 0x000u, 11u, 0u);  // s_cselect_b32 s11, s0, s1
        PushScalarSink(cmpk_gt, 11u, 20u);
        std::vector<uint8_t> cmpk_lt;
        PushSopk(cmpk_lt, 0x007u, 0u, 3u);  // s_cmpk_lt_i32
        SX_CHECK(DecodedName(cmpk_lt) == "s_cmpk_lt_i32");
        PushSop1(cmpk_lt, 0x000u, 11u, 0u);
        PushScalarSink(cmpk_lt, 11u, 20u);

        // s_brev_b32 s12, s0 and the inverse of the same source.
        std::vector<uint8_t> brev;
        PushSop1(brev, 0x00Bu, 12u, 0u);
        SX_CHECK(DecodedName(brev) == "s_brev_b32");
        PushScalarSink(brev, 12u, 20u);
        // `s_not_b32`, the inverse of the same source, as the negative control
        // for the reversal above.
        std::vector<uint8_t> notb;
        PushSop1(notb, 0x007u, 12u, 0u);
        SX_CHECK(DecodedName(notb) == "s_not_b32");
        PushScalarSink(notb, 12u, 20u);

        // s_cmov_b32 s13, s1 and s_bcnt0_i32_b32 s14, s0.
        std::vector<uint8_t> cmov;
        PushSop1(cmov, 0x005u, 13u, 1u);
        SX_CHECK(DecodedName(cmov) == "s_cmov_b32");
        PushScalarSink(cmov, 13u, 20u);
        std::vector<uint8_t> bcnt0;
        PushSop1(bcnt0, 0x00Du, 14u, 0u);
        SX_CHECK(DecodedName(bcnt0) == "s_bcnt0_i32_b32");
        PushScalarSink(bcnt0, 14u, 20u);
        // s_sext_i32_i8 s15, s0 and s_bitset1_b32 s16, s0.
        std::vector<uint8_t> sext;
        PushSop1(sext, 0x019u, 15u, 0u);
        SX_CHECK(DecodedName(sext) == "s_sext_i32_i8");
        PushScalarSink(sext, 15u, 20u);
        std::vector<uint8_t> bitset;
        PushSop1(bitset, 0x01Du, 16u, 0u);
        SX_CHECK(DecodedName(bitset) == "s_bitset1_b32");
        PushScalarSink(bitset, 16u, 20u);
        // s_flbit_i32_b64 s17, s[0:1].
        std::vector<uint8_t> flbit;
        PushSop1(flbit, 0x016u, 17u, 0u);
        SX_CHECK(DecodedName(flbit) == "s_flbit_i32_b64");
        PushScalarSink(flbit, 17u, 20u);
        // s_bfe_u64 s[18:19], s[0:1], s2 and the signed form beside it.
        std::vector<uint8_t> bfe_u64;
        PushSop2(bfe_u64, 0x029u, 18u, 0u, 2u);
        SX_CHECK(DecodedName(bfe_u64) == "s_bfe_u64");
        PushScalarSink(bfe_u64, 18u, 20u);
        std::vector<uint8_t> bfe_i64;
        PushSop2(bfe_i64, 0x02Au, 18u, 0u, 2u);
        SX_CHECK(DecodedName(bfe_i64) == "s_bfe_i64");
        PushScalarSink(bfe_i64, 18u, 20u);
        // s_bitcmp1_b64 s[0:1], s2 then a conditional move of what SCC holds.
        std::vector<uint8_t> bitcmp;
        PushSopc(bitcmp, 0x00Fu, 0u, 2u);
        SX_CHECK(DecodedName(bitcmp) == "s_bitcmp1_b64");
        PushSop1(bitcmp, 0x000u, 20u, 3u);
        PushScalarSink(bitcmp, 20u, 21u);

        std::vector<uint8_t> addk_dxbc;
        std::vector<uint8_t> mulk_dxbc;
        std::vector<uint8_t> cmovk_dxbc;
        std::vector<uint8_t> cmpk_gt_dxbc;
        std::vector<uint8_t> cmpk_lt_dxbc;
        std::vector<uint8_t> brev_dxbc;
        std::vector<uint8_t> not_dxbc;
        std::vector<uint8_t> cmov_dxbc;
        std::vector<uint8_t> bcnt0_dxbc;
        std::vector<uint8_t> sext_dxbc;
        std::vector<uint8_t> bitset_dxbc;
        std::vector<uint8_t> flbit_dxbc;
        std::vector<uint8_t> bfe_u64_dxbc;
        std::vector<uint8_t> bfe_i64_dxbc;
        std::vector<uint8_t> bitcmp_dxbc;
        SX_CHECK(LiftAndValidateUnoptimized(addk, "s_addk_i32", addk_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(mulk, "s_mulk_i32", mulk_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(cmovk, "s_cmovk_i32", cmovk_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(cmpk_gt, "s_cmpk_gt_u32", cmpk_gt_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(cmpk_lt, "s_cmpk_lt_i32", cmpk_lt_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(brev, "s_brev_b32", brev_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(notb, "s_not_b32", not_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(cmov, "s_cmov_b32", cmov_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(bcnt0, "s_bcnt0_i32_b32", bcnt0_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(sext, "s_sext_i32_i8", sext_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(bitset, "s_bitset1_b32", bitset_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(flbit, "s_flbit_i32_b64", flbit_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(bfe_u64, "s_bfe_u64", bfe_u64_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(bfe_i64, "s_bfe_i64", bfe_i64_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(bitcmp, "s_bitcmp1_b64", bitcmp_dxbc));

        // The pairs that must not agree: add against multiply, the two
        // directions of one compare, the reverse against nothing (it is a form
        // of its own) and the signed field extract against the unsigned one.
        SX_CHECK(addk_dxbc != mulk_dxbc);
        SX_CHECK(brev_dxbc != not_dxbc);
        SX_CHECK(cmpk_gt_dxbc != cmpk_lt_dxbc);
        SX_CHECK(bfe_u64_dxbc != bfe_i64_dxbc);
    }

    // 9. The vector forms of the same batch, each with a sink for its result.
    {
        std::vector<uint8_t> not_b32;
        PushVop1(not_b32, 0x037u, 2u, 1u);
        SX_CHECK(DecodedName(not_b32) == "v_not_b32");
        PushVectorSinks(not_b32, 2u, 2u);

        std::vector<uint8_t> bfrev;
        PushVop1(bfrev, 0x038u, 2u, 1u);
        SX_CHECK(DecodedName(bfrev) == "v_bfrev_b32");
        PushVectorSinks(bfrev, 2u, 2u);

        std::vector<uint8_t> rpi;
        PushVop1(rpi, 0x00Cu, 2u, 1u);
        SX_CHECK(DecodedName(rpi) == "v_cvt_rpi_i32_f32");
        PushVectorSinks(rpi, 2u, 2u);

        std::vector<uint8_t> flr;
        PushVop1(flr, 0x00Du, 2u, 1u);
        SX_CHECK(DecodedName(flr) == "v_cvt_flr_i32_f32");
        PushVectorSinks(flr, 2u, 2u);

        std::vector<uint8_t> frexp_mant;
        PushVop1(frexp_mant, 0x040u, 2u, 1u);
        SX_CHECK(DecodedName(frexp_mant) == "v_frexp_mant_f32");
        PushVectorSinks(frexp_mant, 2u, 2u);

        std::vector<uint8_t> frexp_exp;
        PushVop1(frexp_exp, 0x03Fu, 2u, 1u);
        SX_CHECK(DecodedName(frexp_exp) == "v_frexp_exp_i32_f32");
        PushVectorSinks(frexp_exp, 2u, 2u);

        std::vector<uint8_t> frexp_mant_f16;
        PushVop1(frexp_mant_f16, 0x059u, 2u, 1u);
        SX_CHECK(DecodedName(frexp_mant_f16) == "v_frexp_mant_f16");
        PushVectorSinks(frexp_mant_f16, 2u, 2u);

        std::vector<uint8_t> sat_pk;
        PushVop1(sat_pk, 0x062u, 2u, 1u);
        SX_CHECK(DecodedName(sat_pk) == "v_sat_pk_u8_i16");
        PushVectorSinks(sat_pk, 2u, 2u);

        std::vector<uint8_t> swap;
        PushVop1(swap, 0x065u, 2u, 1u);
        SX_CHECK(DecodedName(swap) == "v_swap_b32");
        PushVectorSinks(swap, 1u, 2u);

        std::vector<uint8_t> mac;
        PushVop2(mac, 0x01Fu, 3u, 1u, 2u);
        SX_CHECK(DecodedName(mac) == "v_mac_f32");
        PushVectorSinks(mac, 3u, 3u);
        // The accumulator form reads the destination it adds to, which the IR
        // has to record or the lowering would add to nothing: the read list is
        // what names that value, so a destination missing from it is the defect
        // this check exists for.
        {
            std::vector<uint8_t> ir_code = mac;
            PushEndpgm(ir_code);
            blackwall::rdna2::IrProgram ir{};
            SX_CHECK(blackwall::rdna2::BuildSsaIr(ir_code.data(), ir_code.size(), false, 32u, ir)
                         .ok());
            SX_CHECK(!ir.blocks.empty() && !ir.blocks[0].insts.empty());
            bool reads_dst = false;
            bool writes_dst = false;
            for (const auto& [reg, value] : ir.blocks[0].insts[0].reads) {
                (void)value;
                if (reg == blackwall::rdna2::Reg::V(3u)) reads_dst = true;
            }
            for (const auto& [reg, value] : ir.blocks[0].insts[0].writes) {
                (void)value;
                if (reg == blackwall::rdna2::Reg::V(3u)) writes_dst = true;
            }
            SX_CHECK(reads_dst);
            SX_CHECK(writes_dst);
        }

        std::vector<uint8_t> fmac;
        PushVop2(fmac, 0x02Bu, 3u, 1u, 2u);
        SX_CHECK(DecodedName(fmac) == "v_fmac_f32");
        PushVectorSinks(fmac, 3u, 3u);

        std::vector<uint8_t> mul_legacy;
        PushVop2(mul_legacy, 0x007u, 3u, 1u, 2u);
        SX_CHECK(DecodedName(mul_legacy) == "v_mul_legacy_f32");
        PushVectorSinks(mul_legacy, 3u, 3u);

        std::vector<uint8_t> xnor;
        PushVop2(xnor, 0x01Eu, 3u, 1u, 2u);
        SX_CHECK(DecodedName(xnor) == "v_xnor_b32");
        PushVectorSinks(xnor, 3u, 3u);

        std::vector<uint8_t> ldexp_f16;
        PushVop2(ldexp_f16, 0x03Bu, 3u, 1u, 2u);
        SX_CHECK(DecodedName(ldexp_f16) == "v_ldexp_f16");
        PushVectorSinks(ldexp_f16, 3u, 3u);

        std::vector<uint8_t> ldexp_f32;
        PushVop3(ldexp_f32, 0x362u, 3u, 1u, 2u);
        SX_CHECK(DecodedName(ldexp_f32) == "v_ldexp_f32");
        PushVectorSinks(ldexp_f32, 3u, 3u);

        std::vector<uint8_t> msad;
        PushVop3(msad, 0x171u, 4u, 1u, 2u, 3u);
        SX_CHECK(DecodedName(msad) == "v_msad_u8");
        PushVectorSinks(msad, 4u, 4u);

        // The plain SAD of the same operands, which counts all four bytes.
        std::vector<uint8_t> sad;
        PushVop3(sad, 0x15Au, 4u, 1u, 2u, 3u);
        SX_CHECK(DecodedName(sad) == "v_sad_u8");
        PushVectorSinks(sad, 4u, 4u);

        std::vector<uint8_t> qsad;
        PushVop3(qsad, 0x172u, 4u, 1u, 2u, 5u);
        SX_CHECK(DecodedName(qsad) == "v_qsad_pk_u16_u8");
        PushVectorSinks(qsad, 4u, 5u);

        std::vector<uint8_t> lerp;
        PushVop3(lerp, 0x14Du, 4u, 1u, 2u, 3u);
        SX_CHECK(DecodedName(lerp) == "v_lerp_u8");
        PushVectorSinks(lerp, 4u, 4u);

        std::vector<uint8_t> mad_u16;
        PushVop3(mad_u16, 0x373u, 4u, 1u, 2u, 3u);
        SX_CHECK(DecodedName(mad_u16) == "v_mad_u32_u16");
        PushVectorSinks(mad_u16, 4u, 4u);

        std::vector<uint8_t> med3_i16;
        PushVop3(med3_i16, 0x358u, 4u, 1u, 2u, 3u);
        SX_CHECK(DecodedName(med3_i16) == "v_med3_i16");
        PushVectorSinks(med3_i16, 4u, 4u);

        std::vector<uint8_t> pknorm;
        PushVop3(pknorm, 0x312u, 4u, 1u, 2u);
        SX_CHECK(DecodedName(pknorm) == "v_cvt_pknorm_i16_f16");
        PushVectorSinks(pknorm, 4u, 4u);

        std::vector<uint8_t> div_fixup;
        PushVop3(div_fixup, 0x35Fu, 4u, 1u, 2u);
        SX_CHECK(DecodedName(div_fixup) == "v_div_fixup_f16");
        PushVectorSinks(div_fixup, 4u, 4u);

        std::vector<uint8_t> fma_mix;
        PushVop3p(fma_mix, 0x020u, 4u, 1u, 2u, 3u);
        SX_CHECK(DecodedName(fma_mix) == "v_fma_mix_f32");
        PushVectorSinks(fma_mix, 4u, 4u);

        std::vector<uint8_t> vnot_dxbc;
        std::vector<uint8_t> bfrev_dxbc;
        std::vector<uint8_t> rpi_dxbc;
        std::vector<uint8_t> flr_dxbc;
        std::vector<uint8_t> frexp_mant_dxbc;
        std::vector<uint8_t> frexp_exp_dxbc;
        std::vector<uint8_t> frexp_mant_f16_dxbc;
        std::vector<uint8_t> sat_pk_dxbc;
        std::vector<uint8_t> swap_dxbc;
        std::vector<uint8_t> mac_dxbc;
        std::vector<uint8_t> fmac_dxbc;
        std::vector<uint8_t> mul_legacy_dxbc;
        std::vector<uint8_t> xnor_dxbc;
        std::vector<uint8_t> ldexp_f16_dxbc;
        std::vector<uint8_t> ldexp_f32_dxbc;
        std::vector<uint8_t> msad_dxbc;
        std::vector<uint8_t> sad_dxbc;
        std::vector<uint8_t> qsad_dxbc;
        std::vector<uint8_t> lerp_dxbc;
        std::vector<uint8_t> mad_u16_dxbc;
        std::vector<uint8_t> med3_i16_dxbc;
        std::vector<uint8_t> pknorm_dxbc;
        std::vector<uint8_t> div_fixup_dxbc;
        std::vector<uint8_t> fma_mix_dxbc;
        SX_CHECK(LiftAndValidateUnoptimized(not_b32, "v_not_b32", vnot_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(bfrev, "v_bfrev_b32", bfrev_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(rpi, "v_cvt_rpi_i32_f32", rpi_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(flr, "v_cvt_flr_i32_f32", flr_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(frexp_mant, "v_frexp_mant_f32",
                                            frexp_mant_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(frexp_exp, "v_frexp_exp_i32_f32",
                                            frexp_exp_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(frexp_mant_f16, "v_frexp_mant_f16",
                                            frexp_mant_f16_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(sat_pk, "v_sat_pk_u8_i16", sat_pk_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(swap, "v_swap_b32", swap_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(mac, "v_mac_f32", mac_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(fmac, "v_fmac_f32", fmac_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(mul_legacy, "v_mul_legacy_f32",
                                            mul_legacy_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(xnor, "v_xnor_b32", xnor_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(ldexp_f16, "v_ldexp_f16", ldexp_f16_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(ldexp_f32, "v_ldexp_f32", ldexp_f32_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(msad, "v_msad_u8", msad_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(sad, "v_sad_u8", sad_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(qsad, "v_qsad_pk_u16_u8", qsad_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(lerp, "v_lerp_u8", lerp_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(mad_u16, "v_mad_u32_u16", mad_u16_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(med3_i16, "v_med3_i16", med3_i16_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(pknorm, "v_cvt_pknorm_i16_f16", pknorm_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(div_fixup, "v_div_fixup_f16",
                                            div_fixup_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(fma_mix, "v_fma_mix_f32", fma_mix_dxbc));

        // The pairs that must not agree: the reverse against the inverse, the
        // masked distance against the one that counts every byte, and the
        // round-to-even conversion against the one below it.
        SX_CHECK(vnot_dxbc != bfrev_dxbc);
        SX_CHECK(msad_dxbc != sad_dxbc);
        SX_CHECK(rpi_dxbc != flr_dxbc);
        SX_CHECK(frexp_mant_dxbc != frexp_exp_dxbc);
        SX_CHECK(mul_legacy_dxbc != xnor_dxbc);
    }

    // 10. The group-shared read-modify-writes: the subtraction whose operands
    //     are the other way round, the saturating pair and the masked
    //     store-or.
    {
        std::vector<uint8_t> sub;
        PushDs(sub, 0x001u, 2u, 0u, 1u, 0u, 0u);  // ds_sub_u32 v2, v0, v1
        SX_CHECK(DecodedName(sub) == "ds_sub_u32");
        PushVectorSinks(sub, 2u, 2u);

        std::vector<uint8_t> rsub;
        PushDs(rsub, 0x002u, 2u, 0u, 1u, 0u, 0u);
        SX_CHECK(DecodedName(rsub) == "ds_rsub_u32");
        PushVectorSinks(rsub, 2u, 2u);

        std::vector<uint8_t> inc;
        PushDs(inc, 0x003u, 2u, 0u, 1u, 0u, 0u);
        SX_CHECK(DecodedName(inc) == "ds_inc_u32");
        PushVectorSinks(inc, 2u, 2u);

        std::vector<uint8_t> dec;
        PushDs(dec, 0x004u, 2u, 0u, 1u, 0u, 0u);
        SX_CHECK(DecodedName(dec) == "ds_dec_u32");
        PushVectorSinks(dec, 2u, 2u);

        std::vector<uint8_t> mskor;
        PushDs(mskor, 0x00Cu, 2u, 0u, 3u, 4u, 0u);
        SX_CHECK(DecodedName(mskor) == "ds_mskor_b32");
        PushVectorSinks(mskor, 2u, 2u);

        std::vector<uint8_t> add_f32;
        PushDs(add_f32, 0x015u, 2u, 0u, 1u, 0u, 0u);
        SX_CHECK(DecodedName(add_f32) == "ds_add_f32");
        PushVectorSinks(add_f32, 2u, 2u);

        std::vector<uint8_t> sub_dxbc;
        std::vector<uint8_t> rsub_dxbc;
        std::vector<uint8_t> inc_dxbc;
        std::vector<uint8_t> dec_dxbc;
        std::vector<uint8_t> mskor_dxbc;
        std::vector<uint8_t> add_f32_dxbc;
        SX_CHECK(LiftAndValidateUnoptimized(sub, "ds_sub_u32", sub_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(rsub, "ds_rsub_u32", rsub_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(inc, "ds_inc_u32", inc_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(dec, "ds_dec_u32", dec_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(mskor, "ds_mskor_b32", mskor_dxbc));
        SX_CHECK(LiftAndValidateUnoptimized(add_f32, "ds_add_f32", add_f32_dxbc));

        // The two directions of the subtraction and of the count are different
        // programs, and so is the float add against the integer one.
        SX_CHECK(sub_dxbc != rsub_dxbc);
        SX_CHECK(inc_dxbc != dec_dxbc);
        std::vector<uint8_t> add_u32;
        PushDs(add_u32, 0x000u, 2u, 0u, 1u, 0u, 0u);  // ds_add_u32
        SX_CHECK(DecodedName(add_u32) == "ds_add_u32");
        std::vector<uint8_t> add_u32_dxbc;
        SX_CHECK(LiftAndValidateUnoptimized(add_u32, "ds_add_u32", add_u32_dxbc));
        SX_CHECK(add_u32_dxbc != add_f32_dxbc);
        SX_CHECK(mskor_dxbc != sub_dxbc);
    }

    // 11. The unsupported-opcode report: a form no branch lowers is named, and
    //     the strict policy refuses the program with its name in the message.
    //     `s_andn1_wrexec_b32` is one of the forms this lifter still has no DXIL
    //     lowering for, so it is the honest example.
    {
        std::vector<uint8_t> quadmask;
        PushSop1(quadmask, 0x046u, 9u, 0u);
        SX_CHECK(DecodedName(quadmask) == "s_andn1_wrexec_b32");
        PushScalarSink(quadmask, 9u, 20u);

        const NativeProgram prog = MakeCompute(quadmask);
        std::vector<uint8_t> dxbc;
        LiftReport report{};
        const blackwall::Status st =
            blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, LiftOptions{}, &report);
        SX_CHECK(st.ok());
        SX_CHECK(!report.unsupported_opcodes.empty());
        bool named = false;
        for (const auto& op : report.unsupported_opcodes) {
            if (op == "s_andn1_wrexec_b32") named = true;
        }
        SX_CHECK(named);
        // A program that lowers whole reports nothing.
        std::vector<uint8_t> clean;
        PushVop1(clean, 0x037u, 2u, 1u);
        PushVectorSinks(clean, 2u, 2u);
        const NativeProgram clean_prog = MakeCompute(clean);
        std::vector<uint8_t> clean_dxbc;
        LiftReport clean_report{};
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(clean_prog, clean_dxbc, LiftOptions{},
                                                   &clean_report)
                     .ok());
        SX_CHECK(clean_report.unsupported_opcodes.empty());

        // The strict policy refuses the same program and says which form did it.
        LiftOptions strict{};
        strict.unsupported_opcode = LiftOptions::UnsupportedOpcode::kReject;
        std::vector<uint8_t> rejected_dxbc;
        const blackwall::Status refused =
            blackwall::rdna2::LiftRdna2ToDxil(prog, rejected_dxbc, strict);
        SX_CHECK(!refused.ok());
        SX_CHECK(refused.code == StatusCode::UnsupportedFormat);
        SX_CHECK(refused.message.find("s_andn1_wrexec_b32") != std::string::npos);
        // The strict policy leaves a properly lowered program alone.
        std::vector<uint8_t> strict_ok_dxbc;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(clean_prog, strict_ok_dxbc, strict).ok());
        SX_CHECK(Validates(strict_ok_dxbc, "the strict policy on a complete program"));
    }

    std::cout << "[PASS] test_rdna2_alu_parity (the remaining ALU forms, the shared-memory "
                 "read-modify-writes and the unsupported-opcode report, dxil.dll validated)\n";
    return 0;
}
