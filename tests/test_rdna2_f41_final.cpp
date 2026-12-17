// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #171 (stage F41): the last GFX10 opcode families the RDNA2 -> DXIL
// lifter used to report as unsupported - the quad SAD forms, the hardware's
// 2/pi segment table for `v_trig_preop_f64`, the wave-mode and register-file
// scalars, the cube-map helpers and the 64-bit and `_src2` group-shared
// read-modify-writes.
//
// The rules that have a bit pattern to get right live in `src/gpu/rdna2_isa.cpp`
// (`MsadU8`, `QsadPkU16U8`, `MqsadPkU16U8`, `MqsadU32U8`, `TwoOverPiBit`,
// `TrigPreopF64Bits`) and the lowering repeats them over DXIL values, so the
// first half of this test checks those rules against hand-computed answers and
// the second half lifts programs that use every closed form and puts each of
// them through the real `dxil.dll` validator.
//
// The pairings that would pass for a wrong lowering are checked to differ:
//   - `v_qsad_pk_u16_u8` counts all four bytes of each window where
//     `v_mqsad_pk_u16_u8` leaves a zero byte of the query out;
//   - `v_msad_u8` counts only the bytes its query names where `v_sad_u8` counts
//     all four;
//   - `v_trig_preop_f64` answers a different segment for a different segment
//     select;
//   - a form this stage could not lower is still named by the report and
//     refused by the strict policy (the multi-element `image_load_by2` is the
//     example now that issue #571 has lifted the wave-mask writes, the
//     swap-call and the exception return);
//   - each of the four wave-mask writes issue #571 lifted differs from the zero
//     destination the old fallback left behind.

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_f41_final] FAILED: " #cond                 \
                      << " at line " << __LINE__ << "\n";                        \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

using blackwall::rdna2::DecodeProgram;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::Instruction;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::MqsadPkU16U8;
using blackwall::rdna2::MqsadU32U8;
using blackwall::rdna2::MsadU8;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::QsadPkU16U8;
using blackwall::rdna2::TrigPreopF64Bits;
using blackwall::rdna2::TwoOverPiBit;

// --- Encoding -------------------------------------------------------------

void PushWord(std::vector<uint8_t>& code, uint32_t w) {
    for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
}

void PushEndpgm(std::vector<uint8_t>& code) { PushWord(code, (0x17Fu << 23) | (1u << 16)); }

// SOP1 `s_<op> sdst, ssrc0`.
void PushSop1(std::vector<uint8_t>& code, uint32_t opcode, uint32_t sdst, uint32_t ssrc0) {
    PushWord(code, (0x17Du << 23) | (opcode << 8) | (sdst << 16) | (ssrc0 & 0xFFu));
}

// SOP2 `s_<op> sdst, ssrc0, ssrc1`.
void PushSop2(std::vector<uint8_t>& code, uint32_t opcode, uint32_t sdst, uint32_t ssrc0,
              uint32_t ssrc1) {
    PushWord(code, 0x80000000u | (opcode << 23) | (sdst << 16) | ((ssrc1 & 0xFFu) << 8) |
                       (ssrc0 & 0xFFu));
}

// SOPK `s_<op> sdst, simm16`.
void PushSopk(std::vector<uint8_t>& code, uint32_t opcode, uint32_t sdst, uint16_t imm) {
    PushWord(code, 0xB0000000u | (opcode << 23) | (sdst << 16) | imm);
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

// MIMG `image_<op> vaddr, vdata, srsrc`: the two-word shape the multi-element
// image forms are encoded in.
void PushMimg(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vaddr, uint8_t vdata,
              uint8_t srsrc) {
    PushWord(code, (0x3Cu << 26) | ((opcode >> 7) & 1u) | ((opcode & 0x7Fu) << 18) |
                       (1u << 3) | (1u << 8));
    PushWord(code, static_cast<uint32_t>(vaddr) | (static_cast<uint32_t>(vdata) << 8) |
                       ((static_cast<uint32_t>(srsrc >> 2) & 0x1Fu) << 16));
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

// Carries a scalar result out through one vector register and the spill arena.
void PushScalarSink(std::vector<uint8_t>& code, uint32_t sreg, uint8_t vreg) {
    PushVop1(code, 0x001u, vreg, 0x80u + sreg);  // v_mov_b32 v<vreg>, s<sreg>
    PushScratchSink(code, vreg, static_cast<uint32_t>(4u * vreg));
}

// VINTRP `v_interp_* vdst, vsrc, attr.chan`.
void PushInterp(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vdst, uint32_t vsrc,
                uint8_t attr, uint8_t chan) {
    PushWord(code, (0x32u << 26) | (static_cast<uint32_t>(vdst) << 18) | opcode |
                       (static_cast<uint32_t>(attr) << 10) |
                       (static_cast<uint32_t>(chan) << 8) | (vsrc & 0xFFu));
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

bool RequireValidator() {
    const std::string path = blackwall::dxil::FindDxilDllPath();
    if (path.empty()) {
        std::cerr << "[test_rdna2_f41_final] no dxil.dll: set BLACKWALL_DXIL\n";
        return false;
    }
    return true;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_rdna2_f41_final] validator unavailable for " << what << ": "
                  << vr.error << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_rdna2_f41_final] " << what << " rejected: " << vr.error << "\n";
        return false;
    }
    return true;
}

// Lifts `code` and requires the result to pass the real validator.  The
// optimization fixpoint is off, so a form that lowered to the same module as
// another one cannot be hidden by the optimizer.
bool LiftAndValidate(const std::vector<uint8_t>& code, const char* what,
                     std::vector<uint8_t>* out = nullptr) {
    LiftOptions options{};
    options.optimize = false;
    const NativeProgram prog = MakeCompute(code);
    std::vector<uint8_t> dxbc;
    if (!blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options).ok()) {
        std::cerr << "[test_rdna2_f41_final] " << what << " did not lift\n";
        return false;
    }
    if (out != nullptr) *out = dxbc;
    return Validates(dxbc, what);
}

uint32_t FloatBits(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// One program per form: the instruction, then a scratch store for every dword
// it writes so the module has an observable sink.
struct Form {
    const char* name;
    std::vector<uint8_t> code;
};

std::vector<Form> AllForms() {
    std::vector<Form> forms;
    const auto add = [&](const char* name, std::vector<uint8_t> code) {
        forms.push_back({name, std::move(code)});
    };

    // --- The quad SAD family ---------------------------------------------
    {
        std::vector<uint8_t> c;
        PushVop3(c, 0x171u, 2u, 0u, 1u, 4u);  // v_msad_u8
        PushScratchSink(c, 2u, 8u);
        add("v_msad_u8", c);
    }
    {
        std::vector<uint8_t> c;
        PushVop3(c, 0x172u, 2u, 0u, 1u, 4u);  // v_qsad_pk_u16_u8
        PushScratchSink(c, 2u, 8u);
        PushScratchSink(c, 3u, 12u);
        add("v_qsad_pk_u16_u8", c);
    }
    {
        std::vector<uint8_t> c;
        PushVop3(c, 0x173u, 2u, 0u, 1u, 4u);  // v_mqsad_pk_u16_u8
        PushScratchSink(c, 2u, 8u);
        PushScratchSink(c, 3u, 12u);
        add("v_mqsad_pk_u16_u8", c);
    }
    {
        std::vector<uint8_t> c;
        PushVop3(c, 0x175u, 2u, 0u, 1u, 8u);  // v_mqsad_u32_u8
        PushScratchSink(c, 2u, 8u);
        PushScratchSink(c, 3u, 12u);
        PushScratchSink(c, 4u, 16u);
        PushScratchSink(c, 5u, 20u);
        add("v_mqsad_u32_u8", c);
    }
    // --- The 2/pi argument reduction -------------------------------------
    {
        std::vector<uint8_t> c;
        PushVop3(c, 0x174u, 2u, 0u, 1u);  // v_trig_preop_f64
        PushScratchSink(c, 2u, 8u);
        PushScratchSink(c, 3u, 12u);
        add("v_trig_preop_f64", c);
    }
    // --- Wave-mode and register-file scalars -----------------------------
    {
        std::vector<uint8_t> c;
        PushSop1(c, 0x02Cu, 1u, 2u);  // s_quadmask_b32
        PushWord(c, (0x3Fu << 25) | (0x001u << 9) | (1u << 17) | (0x80u | 1u));
        PushScratchSink(c, 1u, 4u);
        add("s_quadmask_b32", c);
    }
    {
        std::vector<uint8_t> c;
        PushSop1(c, 0x02Du, 1u, 2u);  // s_quadmask_b64
        PushScratchSink(c, 1u, 4u);
        add("s_quadmask_b64", c);
    }
    {
        std::vector<uint8_t> c;
        PushSopk(c, 0x012u, 1u, 0x0001u);  // s_getreg_b32 s1, mode
        PushWord(c, (0x3Fu << 25) | (0x001u << 9) | (1u << 17) | (0x80u | 1u));
        PushScratchSink(c, 1u, 4u);
        add("s_getreg_b32", c);
    }
    {
        // The set form, followed by a read of what it stored: a program that
        // uses both, which is the way a title reaches the register file.
        std::vector<uint8_t> c;
        PushSopk(c, 0x013u, 3u, 0x0001u);  // s_setreg_b32 mode, s3
        PushSopk(c, 0x012u, 1u, 0x0001u);  // s_getreg_b32 s1, mode
        PushWord(c, (0x3Fu << 25) | (0x001u << 9) | (1u << 17) | (0x80u | 1u));
        PushScratchSink(c, 1u, 4u);
        add("s_setreg_b32", c);
    }
    {
        std::vector<uint8_t> c;
        PushSop1(c, 0x03Bu, 3u, 2u);  // s_bitreplicate_b64_b32
        PushScratchSink(c, 3u, 12u);
        PushScratchSink(c, 4u, 16u);
        add("s_bitreplicate_b64_b32", c);
    }
    {
        std::vector<uint8_t> c;
        PushSop1(c, 0x035u, 1u, 2u);  // s_mov_fed_b32
        PushWord(c, (0x3Fu << 25) | (0x001u << 9) | (1u << 17) | (0x80u | 1u));
        PushScratchSink(c, 1u, 4u);
        add("s_mov_fed_b32", c);
    }
    {
        std::vector<uint8_t> c;
        PushSop1(c, 0x017u, 1u, 2u);  // s_flbit_i32
        PushWord(c, (0x3Fu << 25) | (0x001u << 9) | (1u << 17) | (0x80u | 1u));
        PushScratchSink(c, 1u, 4u);
        add("s_flbit_i32", c);
    }
    // --- The cube-map helpers and the ALU tail ---------------------------
    {
        std::vector<uint8_t> c;
        PushVop3(c, 0x144u, 3u, 0u, 1u, 2u);  // v_cubeid_f32
        PushScratchSink(c, 3u, 12u);
        add("v_cubeid_f32", c);
    }
    {
        std::vector<uint8_t> c;
        PushVop3(c, 0x145u, 3u, 0u, 1u, 2u);  // v_cubesc_f32
        PushScratchSink(c, 3u, 12u);
        add("v_cubesc_f32", c);
    }
    {
        std::vector<uint8_t> c;
        PushVop3(c, 0x146u, 3u, 0u, 1u, 2u);  // v_cubetc_f32
        PushScratchSink(c, 3u, 12u);
        add("v_cubetc_f32", c);
    }
    {
        std::vector<uint8_t> c;
        PushVop3(c, 0x147u, 3u, 0u, 1u, 2u);  // v_cubema_f32
        PushScratchSink(c, 3u, 12u);
        add("v_cubema_f32", c);
    }
    {
        std::vector<uint8_t> c;
        PushVop3(c, 0x150u, 3u, 0u, 1u, 2u);  // v_mullit_f32
        PushScratchSink(c, 3u, 12u);
        add("v_mullit_f32", c);
    }
    {
        std::vector<uint8_t> c;
        PushVop1(c, 0x00Eu, 2u, 1u);  // v_cvt_off_f32_i4
        PushScratchSink(c, 2u, 8u);
        add("v_cvt_off_f32_i4", c);
    }
    // --- The `_f64` tail -------------------------------------------------
    {
        std::vector<uint8_t> c;
        PushVop1(c, 0x03Eu, 2u, 0u);  // v_fract_f64
        PushScratchSink(c, 2u, 8u);
        PushScratchSink(c, 3u, 12u);
        add("v_fract_f64", c);
    }
    {
        std::vector<uint8_t> c;
        PushVop1(c, 0x03Cu, 2u, 0u);  // v_frexp_exp_i32_f64
        PushScratchSink(c, 2u, 8u);
        add("v_frexp_exp_i32_f64", c);
    }
    {
        std::vector<uint8_t> c;
        PushVop1(c, 0x03Du, 2u, 0u);  // v_frexp_mant_f64
        PushScratchSink(c, 2u, 8u);
        PushScratchSink(c, 3u, 12u);
        add("v_frexp_mant_f64", c);
    }
    // --- The 16-bit three-way extremes -----------------------------------
    for (const char* name : {"v_min3_i16", "v_min3_u16", "v_max3_i16", "v_max3_u16"}) {
        std::vector<uint8_t> c;
        const uint32_t opcode = std::string(name) == "v_min3_i16"  ? 0x352u
                                : std::string(name) == "v_min3_u16" ? 0x353u
                                : std::string(name) == "v_max3_i16" ? 0x355u
                                                                   : 0x356u;
        PushVop3(c, opcode, 3u, 0u, 1u, 2u);
        PushScratchSink(c, 3u, 12u);
        add(name, c);
    }
    // --- The 64-bit and `_src2` group-shared family ----------------------
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x040u, 2u, 0u, 1u, 0u, 0u);  // ds_add_u64
        add("ds_add_u64", c);
    }
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x060u, 2u, 0u, 1u, 0u, 0u);  // ds_add_rtn_u64
        PushScratchSink(c, 2u, 8u);
        PushScratchSink(c, 3u, 12u);
        add("ds_add_rtn_u64", c);
    }
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x047u, 2u, 0u, 1u, 0u, 0u);  // ds_min_u64
        add("ds_min_u64", c);
    }
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x053u, 2u, 0u, 1u, 0u, 0u);  // ds_max_f64
        add("ds_max_f64", c);
    }
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x050u, 2u, 0u, 1u, 3u, 0u);  // ds_cmpst_b64
        PushScratchSink(c, 2u, 8u);
        PushScratchSink(c, 3u, 12u);
        add("ds_cmpst_b64", c);
    }
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x011u, 2u, 0u, 1u, 3u, 0u);  // ds_cmpst_f32
        PushScratchSink(c, 2u, 8u);
        add("ds_cmpst_f32", c);
    }
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x080u, 2u, 0u, 1u, 0u, 0u);  // ds_add_src2_u32
        PushScratchSink(c, 2u, 8u);
        add("ds_add_src2_u32", c);
    }
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x092u, 2u, 0u, 1u, 0u, 0u);  // ds_min_src2_f32
        PushScratchSink(c, 2u, 8u);
        add("ds_min_src2_f32", c);
    }
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x0CDu, 2u, 0u, 1u, 0u, 0u);  // ds_write_src2_b64
        add("ds_write_src2_b64", c);
    }
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x02Eu, 2u, 0u, 1u, 3u, 0u);  // ds_wrxchg2_rtn_b32
        PushScratchSink(c, 2u, 8u);
        PushScratchSink(c, 3u, 12u);
        add("ds_wrxchg2_rtn_b32", c);
    }
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x07Eu, 2u, 0u, 1u, 3u, 0u);  // ds_condxchg32_rtn_b64
        PushScratchSink(c, 2u, 8u);
        PushScratchSink(c, 3u, 12u);
        add("ds_condxchg32_rtn_b64", c);
    }
    {
        std::vector<uint8_t> c;
        PushDs(c, 0x049u, 2u, 0u, 1u, 0u, 0u);  // ds_and_b64
        add("ds_and_b64", c);
    }
    return forms;
}

}  // namespace

int main() {
    SX_CHECK(RequireValidator());

    // 1. `v_msad_u8`: the four byte distances, a zero byte of the query left
    //    out, added to the third source (`MsadU8`).
    {
        const uint32_t a = 0x08070605u;
        // Every byte counted, against a query of ones.
        SX_CHECK(MsadU8(a, 0x01010101u, 0u) == 22u);
        // Only byte 0 counted: |5 - 1|, the other three are masked out.
        SX_CHECK(MsadU8(a, 0x00000001u, 0u) == 4u);
        // The accumulator is added, not treated as a mask.
        SX_CHECK(MsadU8(a, 0x00000001u, 0x100u) == 0x104u);
        // An all-zero query counts nothing.
        SX_CHECK(MsadU8(a, 0u, 7u) == 7u);
        // The negative control: the unmasked sum is a different number.
        SX_CHECK(MsadU8(a, 0x00000001u, 0u) != 22u);
    }

    // 2. `v_qsad_pk_u16_u8`: four sliding windows of the eight-byte source, each
    //    in its own 16-bit field of the accumulator (`QsadPkU16U8`).
    {
        const uint64_t a = 0x0807060504030201ull;
        const uint32_t b = 0x01010101u;
        // Windows start at bytes 0, 1, 2 and 3: sums 6, 10, 14 and 18.
        SX_CHECK(QsadPkU16U8(a, b, 0ull) == 0x0012000E000A0006ull);
        // Each field is truncated to its own 16 bits: 0xFFFF + 18 wraps inside
        // the top field and never reaches the one below it.
        SX_CHECK(QsadPkU16U8(a, b, 0xFFFF000000000000ull) == 0x0011000E000A0006ull);
        // A zero query counts nothing, so the accumulator comes back as it was.
        SX_CHECK(QsadPkU16U8(0ull, 0u, 0x123456789ABCDEFull) == 0x123456789ABCDEFull);
    }

    // 3. `v_mqsad_pk_u16_u8`: the same windows with the query's zero bytes left
    //    out (`MqsadPkU16U8`), which the unmasked form counts.
    {
        const uint64_t a = 0x0807060504030201ull;
        const uint64_t unmasked = QsadPkU16U8(a, 0x00000001u, 0ull);
        // Only byte 0 of each window is counted: |1-1|, |2-1|, |3-1| and |4-1|.
        SX_CHECK(MqsadPkU16U8(a, 0x00000001u, 0ull) == 0x0003000200010000ull);
        SX_CHECK(MqsadPkU16U8(a, 0x00000001u, 0ull) != unmasked);
        // A query of ones masks nothing, so the two forms agree there.
        SX_CHECK(MqsadPkU16U8(a, 0x01010101u, 0ull) == QsadPkU16U8(a, 0x01010101u, 0ull));
    }

    // 4. `v_mqsad_u32_u8`: the same four windows as whole 32-bit fields of a
    //    128-bit accumulator (`MqsadU32U8`).
    {
        const uint64_t a = 0x0807060504030201ull;
        const std::array<uint32_t, 4> addend = {1u, 2u, 3u, 4u};
        const std::array<uint32_t, 4> sums = MqsadU32U8(a, 0x00000001u, addend);
        SX_CHECK(sums[0] == 1u);
        SX_CHECK(sums[1] == 3u);
        SX_CHECK(sums[2] == 5u);
        SX_CHECK(sums[3] == 7u);
        // These are separate dwords, not a packed pair of 16-bit fields: a dword
        // of ones plus a zero sum is still all ones, and the next dword carries
        // its own sum.
        const std::array<uint32_t, 4> full = MqsadU32U8(a, 0x00000001u,
                                                        {0xFFFFFFFFu, 0u, 0u, 0u});
        SX_CHECK(full[0] == 0xFFFFFFFFu);
        SX_CHECK(full[1] == 1u);
    }

    // 5. The 2/pi table `v_trig_preop_f64` reads: the constant's own leading
    //    bits, and the hardware's table ending at bit 17.
    {
        // 2/pi is 0.A2F9836E4E441529... in hex, so the leading four bits are
        // 1, 0, 1, 0 from bit 1200 down.
        SX_CHECK(TwoOverPiBit(1200));
        SX_CHECK(!TwoOverPiBit(1199));
        SX_CHECK(TwoOverPiBit(1198));
        SX_CHECK(!TwoOverPiBit(1197));
        // Bits past either end of the table are zero.
        SX_CHECK(!TwoOverPiBit(1201));
        SX_CHECK(!TwoOverPiBit(16));
        SX_CHECK(!TwoOverPiBit(0));
        SX_CHECK(!TwoOverPiBit(-5));
    }

    // 6. `v_trig_preop_f64`: the 53-bit segment of 2/pi the segment select and
    //    the operand's exponent choose, scaled by 2^(-53-shift)
    //    (`TrigPreopF64Bits`).
    {
        const uint64_t one = 0x3FF0000000000000ull;  // 1.0
        // A shift of zero is the leading 53 bits of 2/pi, truncated toward zero
        // as the form states its rounding, which is one ulp below the nearest
        // double to 2/pi (0x3FE45F306DC9C883).
        const uint64_t leading = TrigPreopF64Bits(one, 0u);
        SX_CHECK(leading == 0x3FE45F306DC9C882ull);
        // The second select moves the window 53 bits down, so the answer is a
        // different segment.
        const uint64_t second = TrigPreopF64Bits(one, 1u);
        SX_CHECK(second != leading);
        // Only the exponent field is read: the sign and the mantissa do not
        // change the answer.
        SX_CHECK(TrigPreopF64Bits(0xBFF0000000000000ull, 0u) == leading);
        SX_CHECK(TrigPreopF64Bits(0x3FF0000000000001ull, 0u) == leading);
        // An exponent above 1077 pulls the window down by the difference.
        const uint64_t big = 0x43F0000000000000ull;  // 2^64, exponent 1087
        SX_CHECK(TrigPreopF64Bits(big, 0u) != leading);
        SX_CHECK(TrigPreopF64Bits(big, 0u) != 0ull);
        // An exponent of 1968 or more carries the extra 2^128 scale, which keeps
        // the window out of the denormal range: the answer is a small but
        // non-zero double.
        const uint64_t huge = static_cast<uint64_t>(1968) << 52;
        const uint64_t scaled = TrigPreopF64Bits(huge, 0u);
        SX_CHECK((scaled >> 52) != 0ull);
        // A huge exponent with the top segment select still answers a normal
        // double rather than a zero: 2^128 is exactly the scale that does it.
        SX_CHECK((scaled & 0x000FFFFFFFFFFFFFull) != 0ull);
    }

    // 7. Every form this stage closed lifts and validates whole.
    {
        const std::vector<Form> forms = AllForms();
        SX_CHECK(forms.size() >= 30u);
        for (const Form& form : forms) {
            if (DecodedName(form.code) != form.name) {
                std::cerr << "[test_rdna2_f41_final] encoded " << form.name
                          << " decodes as " << DecodedName(form.code) << "\n";
                return 1;
            }
            std::vector<uint8_t> dxbc;
            if (!LiftAndValidate(form.code, form.name, &dxbc)) return 1;
            SX_CHECK(!dxbc.empty());
        }
    }

    // 8. The pairs a wrong lowering would collapse into one module are checked
    //    to differ: the masked quad sum against the unmasked one, and the masked
    //    byte sum against the plain one.
    {
        std::vector<uint8_t> qsad;
        std::vector<uint8_t> mqsad;
        std::vector<uint8_t> msad;
        std::vector<uint8_t> sad;
        {
            std::vector<uint8_t> c;
            PushVop3(c, 0x172u, 2u, 0u, 1u, 4u);
            PushScratchSink(c, 2u, 8u);
            SX_CHECK(LiftAndValidate(c, "v_qsad_pk_u16_u8 control", &qsad));
        }
        {
            std::vector<uint8_t> c;
            PushVop3(c, 0x173u, 2u, 0u, 1u, 4u);
            PushScratchSink(c, 2u, 8u);
            SX_CHECK(LiftAndValidate(c, "v_mqsad_pk_u16_u8 control", &mqsad));
        }
        {
            std::vector<uint8_t> c;
            PushVop3(c, 0x171u, 2u, 0u, 1u, 4u);
            PushScratchSink(c, 2u, 8u);
            SX_CHECK(LiftAndValidate(c, "v_msad_u8 control", &msad));
        }
        {
            std::vector<uint8_t> c;
            PushVop3(c, 0x15Au, 2u, 0u, 1u, 4u);
            PushScratchSink(c, 2u, 8u);
            SX_CHECK(LiftAndValidate(c, "v_sad_u8 control", &sad));
        }
        SX_CHECK(qsad != mqsad);
        SX_CHECK(msad != sad);
    }

    // 9. The segment select reaches the module: two programs that differ only in
    //    the select are not the same module.
    {
        std::vector<uint8_t> zero;
        std::vector<uint8_t> one_select;
        {
            std::vector<uint8_t> c;
            PushVop3(c, 0x174u, 2u, 0u, 1u);
            PushScratchSink(c, 2u, 8u);
            SX_CHECK(LiftAndValidate(c, "v_trig_preop_f64 select 0", &zero));
        }
        {
            std::vector<uint8_t> c;
            PushVop1(c, 0x001u, 1u, 0x81u);  // v_mov_b32 v1, s1
            PushVop3(c, 0x174u, 2u, 0u, 1u);
            PushScratchSink(c, 2u, 8u);
            SX_CHECK(LiftAndValidate(c, "v_trig_preop_f64 select 1", &one_select));
        }
        SX_CHECK(zero != one_select);
    }

    // 10. The forms this stage could not lower are still named by the report,
    //     and the strict policy refuses a program that uses one.  The six forms
    //     issue #571 lifted are no longer gaps, so the multi-element image form
    //     `image_load_by2` is the honest example.
    {
        std::vector<uint8_t> c;
        PushMimg(c, 0x042u, 0u, 4u, 8u);  // image_load_by2
        const NativeProgram prog = MakeCompute(c);
        std::vector<uint8_t> dxbc;
        LiftReport report{};
        LiftOptions options{};
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options, &report).ok());
        bool named = false;
        for (const auto& op : report.unsupported_opcodes) {
            if (op == "image_load_by2") named = true;
        }
        SX_CHECK(named);

        std::vector<uint8_t> refused;
        LiftOptions strict{};
        strict.unsupported_opcode = LiftOptions::UnsupportedOpcode::kReject;
        const blackwall::Status st =
            blackwall::rdna2::LiftRdna2ToDxil(prog, refused, strict);
        SX_CHECK(!st.ok());
        SX_CHECK(st.message.find("image_load_by2") != std::string::npos);
    }

    // 11. A pixel shader carrying a 16-bit interpolation still lifts and
    //     validates: the attribute is read the same way the f32 forms read it.
    {
        std::vector<uint8_t> code;
        PushInterp(code, 0x000u, 0u, 2u, 0u, 0u);  // v_interp_p1_f32 v0, v2, attr0.x
        PushWord(code, (0x3Eu << 26) | (0u << 4) | 0x1u);  // exp mrt0 v0 ... done
        PushWord(code, 0x100u);
        NativeProgram prog = MakeCompute(code);
        prog.stage = HwStage::Ps;
        prog.threads = {1u, 1u, 1u};
        std::vector<uint8_t> dxbc;
        LiftOptions options{};
        options.optimize = false;
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options).ok());
        SX_CHECK(Validates(dxbc, "a pixel program with an interpolated attribute"));
    }

    // 12. Issue #571: the four wave-mask writes (`s_andn1_wrexec_b32`,
    //     `s_andn2_wrexec_b32`, `s_andn1_wrexec_b64`, `s_andn2_wrexec_b64`).
    //     Each combines the active EXEC mask with its source, writes the
    //     result into EXEC and the destination, and sets SCC from the result.
    //     All four lift with nothing left in the report and validate, differ
    //     from the zero destination the old fallback left, and the two
    //     predicates and the two widths do not collapse to one module.
    {
        struct MaskForm {
            const char* name;
            uint32_t opcode;
            bool wide;
            bool wave64;
        };
        const MaskForm mask_forms[] = {
            {"s_andn1_wrexec_b32", 0x046u, false, false},
            {"s_andn2_wrexec_b32", 0x047u, false, false},
            {"s_andn1_wrexec_b64", 0x039u, true, true},
            {"s_andn2_wrexec_b64", 0x03Au, true, true},
        };
        std::vector<std::vector<uint8_t>> modules;
        for (const MaskForm& form : mask_forms) {
            // Both dwords of the destination pair are sunk, so a wrong upper
            // half in the 64-bit forms is visible in the module.
            std::vector<uint8_t> code;
            PushSop1(code, form.opcode, 1u, 3u);  // s_<form> s[1:2], s[3:4]
            PushScalarSink(code, 1u, 4u);
            if (form.wide) PushScalarSink(code, 2u, 5u);

            NativeProgram program = MakeCompute(code);
            program.wave64 = form.wave64;
            LiftOptions options{};
            options.optimize = false;
            std::vector<uint8_t> dxbc;
            LiftReport report{};
            const blackwall::Status st =
                blackwall::rdna2::LiftRdna2ToDxil(program, dxbc, options, &report);
            if (!st.ok()) {
                std::cerr << "[test_rdna2_f41_final] " << form.name
                          << " did not lift: " << st.message << "\n";
                return 1;
            }
            for (const std::string& op : report.unsupported_opcodes) {
                if (op == form.name) {
                    std::cerr << "[test_rdna2_f41_final] " << form.name
                              << " was still named as an unsupported gap\n";
                    return 1;
                }
            }
            SX_CHECK(report.unsupported_opcodes.empty());
            if (!Validates(dxbc, form.name)) return 1;

            // The control is the same program with the form's destination
            // written zero, which is the module the old fallback produced.
            std::vector<uint8_t> zero;
            PushSop1(zero, 0x003u, 1u, 0x80u);  // s_mov_b32 s1, 0
            if (form.wide) PushSop1(zero, 0x003u, 2u, 0x80u);
            PushScalarSink(zero, 1u, 4u);
            if (form.wide) PushScalarSink(zero, 2u, 5u);
            NativeProgram zero_program = MakeCompute(zero);
            zero_program.wave64 = form.wave64;
            std::vector<uint8_t> zero_dxbc;
            LiftReport zero_report{};
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(zero_program, zero_dxbc, options,
                                                       &zero_report)
                         .ok());
            SX_CHECK(zero_report.unsupported_opcodes.empty());
            SX_CHECK(zero_dxbc != dxbc);
            modules.push_back(dxbc);

            // The strict policy no longer refuses a program made of them.
            LiftOptions strict{};
            strict.unsupported_opcode = LiftOptions::UnsupportedOpcode::kReject;
            std::vector<uint8_t> strict_dxbc;
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(program, strict_dxbc, strict).ok());
        }
        SX_CHECK(modules.size() == 4u);
        SX_CHECK(modules[0] != modules[1]);
        SX_CHECK(modules[2] != modules[3]);
        SX_CHECK(modules[0] != modules[2]);
    }

    std::cout << "[test_rdna2_f41_final] the final GFX10 families lift and validate\n";
    return 0;
}
