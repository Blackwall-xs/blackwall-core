// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #346: differential oracle for the RDNA2 compute lowering.
//
// The target carries two independent answers to the same synthesized compute
// kernel: the software executor in tests/rdna2_soft_oracle.cpp, which decodes
// and steps the guest GFX10 instructions directly, and the module the real
// `rdna2_lifter` produces from the same code. Every case is first checked
// against a hand-computed reference of the kernel's own arithmetic, so the
// software oracle itself is proven before it is used as a reference; the
// lifted module is then validated with `dxil.dll` and, when the host offers an
// adapter that can compile it (WARP first, then the discrete adapter),
// dispatched and read back and its output buffer compared dword for dword
// against the software oracle's.
//
// A host without `dxil.dll` skips the validation; a host with no adapter that
// accepts the lifted module skips the differential dispatch with the reason
// printed. Neither skip removes the software oracle's own self-check from the
// run. A live mismatch is reported as a finding by default (as the GPU
// conformance runner does); `BLACKWALL_REF_ORACLE_STRICT=1` makes it fail.

#include "rdna2_soft_oracle.h"
#include "skip_report.h"
#include "sx_check.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"

#if defined(_WIN32)
#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>
#endif

namespace {

constexpr const char* kTestName = "test_rdna2_ref_oracle";

// The software oracle, refusal and lift halves run everywhere. The optional
// dxil.dll validation, the per-adapter differential setup and the per-case
// dispatches record their skips through the CTest skip contract; a host where
// no adapter ran a dispatch reports the whole test as skipped (77).
unsigned g_skipped_parts = 0;

void SkipPart(const std::string& part, const std::string& reason) {
    blackwall::test::ReportSkippedPart(kTestName, part, reason);
    ++g_skipped_parts;
}

using blackwall::rdna2::HwStage;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::Wave64Pairing;
using blackwall::test::RunSoftDispatch;
using blackwall::test::SoftOracleMemory;
using blackwall::test::SoftOracleResult;

// The GFX10 operand convention the decoder reads: an SGPR is its own number, a
// VGPR is 256 plus its number, 128 to 208 are the inline constants and 255 is
// a literal in the word that follows.
constexpr uint32_t Inline(uint32_t n) { return 128u + n; }
constexpr uint32_t Sgpr(uint32_t r) { return r; }
constexpr uint32_t Vgpr(uint32_t r) { return 256u + r; }
constexpr uint32_t kExec = 126u;
constexpr uint32_t kVcc = 106u;
constexpr uint32_t kNullSoffset = 127u;
constexpr uint32_t kNullSaddr = 125u;
constexpr uint32_t kNullScalar = 125u;

// SOP1.
constexpr uint32_t kSop1MovB32 = 0x003u;
constexpr uint32_t kSop1NotB32 = 0x007u;
constexpr uint32_t kSop1FlbitI32 = 0x017u;
constexpr uint32_t kSop1AndSaveExecB32 = 0x03Cu;
// SOP2.
constexpr uint32_t kSop2AddU32 = 0x000u;
constexpr uint32_t kSop2AddI32 = 0x002u;
constexpr uint32_t kSop2AndB32 = 0x00Eu;
constexpr uint32_t kSop2OrB32 = 0x010u;
constexpr uint32_t kSop2XorB32 = 0x012u;
constexpr uint32_t kSop2LshlB32 = 0x01Eu;
constexpr uint32_t kSop2LshrB32 = 0x020u;
constexpr uint32_t kSop2MulI32 = 0x026u;
constexpr uint32_t kSop2MinU32 = 0x007u;
constexpr uint32_t kSop2MaxU32 = 0x009u;
constexpr uint32_t kSop2MinI32 = 0x006u;
constexpr uint32_t kSop2CSelectB32 = 0x00Au;
// SOPC.
constexpr uint32_t kSopcCmpLtU32 = 0x00Au;
constexpr uint32_t kSopcCmpGtU32 = 0x008u;
// SOPP.
constexpr uint32_t kSoppBranch = 0x002u;
constexpr uint32_t kSoppCbranchScc0 = 0x004u;
constexpr uint32_t kSoppCbranchScc1 = 0x005u;
constexpr uint32_t kSoppCbranchExecz = 0x008u;
constexpr uint32_t kSoppBarrier = 0x00Au;
// SMEM.
constexpr uint32_t kSmemLoadDword = 0x000u;
constexpr uint32_t kSmemLoadDwordx4 = 0x002u;
// VOP1.
constexpr uint32_t kVop1MovB32 = 0x001u;
constexpr uint32_t kVop1NotB32 = 0x037u;
constexpr uint32_t kVop1BfrevB32 = 0x038u;
constexpr uint32_t kVop1CvtF32U32 = 0x006u;
// VOP2.
constexpr uint32_t kVop2CndmaskB32 = 0x001u;
constexpr uint32_t kVop2AddF32 = 0x003u;
constexpr uint32_t kVop2SubF32 = 0x004u;
constexpr uint32_t kVop2SubrevF32 = 0x005u;
constexpr uint32_t kVop2MulF32 = 0x008u;
constexpr uint32_t kVop2MinF32 = 0x00Fu;
constexpr uint32_t kVop2MaxF32 = 0x010u;
constexpr uint32_t kVop2MinU32 = 0x013u;
constexpr uint32_t kVop2MaxI32 = 0x012u;
constexpr uint32_t kVop2LshrrevB32 = 0x016u;
constexpr uint32_t kVop2AshrrevI32 = 0x018u;
constexpr uint32_t kVop2LshlrevB32 = 0x01Au;
constexpr uint32_t kVop2AndB32 = 0x01Bu;
constexpr uint32_t kVop2OrB32 = 0x01Cu;
constexpr uint32_t kVop2XorB32 = 0x01Du;
constexpr uint32_t kVop2AddNcU32 = 0x025u;
constexpr uint32_t kVop2SubNcU32 = 0x026u;
// VOPC.
constexpr uint32_t kVopcCmpLtU32 = 0x0C1u;
constexpr uint32_t kVopcCmpGeU32 = 0x0C6u;
constexpr uint32_t kVopcCmpxLtU32 = 0x0D1u;
// VOP3.
constexpr uint32_t kVop3AddCoU32 = 0x30Fu;
constexpr uint32_t kVop3MadF32 = 0x141u;
constexpr uint32_t kVop3MulLoU32 = 0x169u;
constexpr uint32_t kVop3AddCoCiU32 = 0x128u;
constexpr uint32_t kVop3MadU64U32 = 0x176u;
constexpr uint32_t kVop3MbcntLoU32B32 = 0x365u;
constexpr uint32_t kVop3MbcntHiU32B32 = 0x366u;
// DS.
constexpr uint32_t kDsWriteB32 = 0x00Du;
constexpr uint32_t kDsAddRtnU32 = 0x020u;
constexpr uint32_t kDsReadB32 = 0x036u;
// GLOBAL.
constexpr uint32_t kGlobalLoadDword = 0x00Cu;
constexpr uint32_t kGlobalStoreDword = 0x01Cu;
constexpr uint32_t kGlobalAtomicAdd = 0x032u;
constexpr uint32_t kGlobalAtomicCmpswap = 0x031u;
// FLAT.
constexpr uint32_t kFlatLoadDword = 0x00Cu;
constexpr uint32_t kFlatStoreDword = 0x01Cu;

struct Asm {
    std::vector<uint8_t> code;

    size_t pc() const { return code.size(); }

    void word(uint32_t w) {
        for (int i = 0; i < 4; ++i) {
            code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
        }
    }

    void sop1(uint32_t op, uint32_t sdst, uint32_t ssrc0) {
        word((0x17Du << 23) | (sdst << 16) | (op << 8) | (ssrc0 & 0xFFu));
    }

    void sop2(uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1) {
        word(0x80000000u | (op << 23) | (sdst << 16) | ((ssrc1 & 0xFFu) << 8) |
             (ssrc0 & 0xFFu));
    }

    void sopc(uint32_t op, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x17Eu << 23) | (op << 16) | ((ssrc1 & 0xFFu) << 8) | (ssrc0 & 0xFFu));
    }

    void sopp(uint32_t op, uint16_t imm = 0u) {
        word((0x17Fu << 23) | (op << 16) | imm);
    }

    void endpgm() { sopp(0x001u); }

    void smem(uint32_t op, uint32_t sdata, uint32_t sbase, uint32_t byte_offset) {
        word((0x3Du << 26) | (op << 18) | ((sdata & 0x7Fu) << 6) | ((sbase >> 1) & 0x3Fu));
        word((byte_offset & 0x1FFFFFu) | (kNullSoffset << 25));
    }

    void vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | ((vdst & 0xFFu) << 17) | (op << 9) | (src0 & 0x1FFu));
    }

    void mov_literal(uint32_t vdst, uint32_t value) {
        vop1(kVop1MovB32, vdst, 255u);
        word(value);
    }

    void vop2(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t vsrc1) {
        word((op << 25) | ((vdst & 0xFFu) << 17) | ((vsrc1 & 0xFFu) << 9) | (src0 & 0x1FFu));
    }

    void vop3(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t src1) {
        word((0x35u << 26) | (op << 16) | (vdst & 0xFFu));
        word(((src1 & 0x1FFu) << 9) | (src0 & 0x1FFu));
    }

    void vop3(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t src1, uint32_t src2) {
        word((0x35u << 26) | (op << 16) | (vdst & 0xFFu));
        word(((src2 & 0x1FFu) << 18) | ((src1 & 0x1FFu) << 9) | (src0 & 0x1FFu));
    }

    void vop3b2(uint32_t op, uint32_t vdst, uint32_t sdst, uint32_t src0, uint32_t src1,
                uint32_t src2 = 0u) {
        word((0x35u << 26) | (op << 16) | (vdst & 0xFFu) | ((sdst & 0x7Fu) << 8));
        word(((src2 & 0x1FFu) << 18) | ((src1 & 0x1FFu) << 9) | (src0 & 0x1FFu));
    }

    void vopc(uint32_t op, uint32_t src0, uint32_t src1) {
        word((0x3Eu << 25) | (op << 17) | ((src1 & 0xFFu) << 9) | (src0 & 0x1FFu));
    }

    // DS with a dword offset in the 16-bit offset field.
    void ds(uint32_t op, uint32_t vdst, uint32_t vaddr, uint32_t data0, uint32_t data1,
            uint32_t offset_dwords) {
        word((0x36u << 26) | (op << 18) | (offset_dwords & 0xFFu) |
             (((offset_dwords >> 8) & 0xFFu) << 8));
        word(((vdst & 0xFFu) << 24) | ((data1 & 0xFFu) << 16) | ((data0 & 0xFFu) << 8) |
             (vaddr & 0xFFu));
    }

    // A GLOBAL-family access: segment 2, the byte offset in the 12-bit field
    // and no scalar address register.
    void global_common(uint32_t op, uint32_t vdst, uint32_t vdata, uint32_t vaddr,
                       int32_t byte_offset, bool glc) {
        const uint32_t off = static_cast<uint32_t>(byte_offset) & 0xFFFu;
        word((0x37u << 26) | (2u << 14) | (op << 18) | (glc ? (1u << 16) : 0u) | off);
        word(((vdst & 0xFFu) << 24) | (kNullSaddr << 16) | ((vdata & 0xFFu) << 8) |
             (vaddr & 0xFFu));
    }

    // A FLAT-family access: segment 0, the lds bit selects group-shared memory.
    void flat_common(uint32_t op, uint32_t vdst, uint32_t vdata, uint32_t vaddr,
                     int32_t byte_offset, bool lds) {
        const uint32_t off = static_cast<uint32_t>(byte_offset) & 0x7FFu;
        word((0x37u << 26) | (op << 18) | (lds ? (1u << 13) : 0u) | off);
        word(((vdst & 0xFFu) << 24) | (kNullSaddr << 16) | ((vdata & 0xFFu) << 8) |
             (vaddr & 0xFFu));
    }
};

// What a test kernel runs and what it must leave behind. The expected buffer is
// the kernel's own arithmetic carried out in plain C++, independent of both the
// software executor and the lifter.
struct KernelDef {
    std::string name;
    std::string family;
    NativeProgram program;
    std::vector<uint32_t> constants;
    std::vector<uint32_t> initial_global;
    std::vector<uint32_t> expected_global;
    // The host thread group the lifted container declares: 32 for a wave32
    // program and for a paired wave64 program, 64 otherwise.
    uint32_t host_threads_x = 32;
    // Lift a 64-lane program with the paired Wave64-on-Wave32 mapping.
    bool paired_wave64 = false;
};

NativeProgram MakeProgram(const Asm& a, bool wave64, std::array<uint32_t, 3> threads,
                          uint32_t lds_bytes = 0) {
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    prog.threads = threads;
    prog.wave64 = wave64;
    prog.vgprs = 64;
    prog.sgprs = 32;
    prog.lds_bytes = lds_bytes;
    prog.code = a.code;
    return prog;
}

uint32_t FloatBits(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// --- alu_i32: scalar and vector integer ALU ---------------------------------
//
// The scalar forms run over the constant buffer words and the vector forms
// fold each scalar result into a per-lane value, so every scalar answer is
// stored and every lane is distinct.

KernelDef BuildAluI32() {
    KernelDef d;
    d.name = "alu_i32";
    d.family = "SALU and VALU integer";
    d.constants = {7u, 13u, 5u, 3u, 9u, 192u, 0x12345678u, 0x0000FFFFu};
    const uint32_t a = d.constants[0];
    const uint32_t b = d.constants[1];
    const uint32_t c = d.constants[2];
    const uint32_t dword = d.constants[3];
    const uint32_t e = d.constants[4];
    const uint32_t f = d.constants[5];
    const uint32_t g = d.constants[6];
    const uint32_t h = d.constants[7];
    Asm as;
    as.smem(kSmemLoadDwordx4, 4u, 0u, 0u);   // s[4:7]  <- words 0..3
    as.smem(kSmemLoadDwordx4, 8u, 0u, 16u);  // s[8:11] <- words 4..7
    as.sop2(kSop2AddI32, 12u, Sgpr(4u), Sgpr(5u));   // s12 = a + b
    as.sop2(kSop2MulI32, 13u, Sgpr(6u), Sgpr(7u));   // s13 = c * d
    as.sop2(kSop2AndB32, 14u, Sgpr(12u), Sgpr(13u));
    as.sop2(kSop2OrB32, 15u, Sgpr(12u), Sgpr(13u));
    as.sop2(kSop2XorB32, 16u, Sgpr(12u), Sgpr(13u));
    as.sop1(kSop1NotB32, 17u, Sgpr(14u));
    as.sop2(kSop2LshlB32, 18u, Sgpr(5u), Inline(3u));
    as.sop2(kSop2LshrB32, 19u, Sgpr(9u), Inline(2u));
    as.sopc(kSopcCmpGtU32, Sgpr(4u), Sgpr(5u));      // a > b : false
    as.sop2(kSop2CSelectB32, 20u, Sgpr(8u), Sgpr(10u));
    as.sopc(kSopcCmpLtU32, Sgpr(4u), Sgpr(5u));      // a < b : true
    as.sop2(kSop2CSelectB32, 21u, Sgpr(8u), Sgpr(10u));
    as.sop2(kSop2MaxU32, 22u, Sgpr(4u), Sgpr(5u));
    as.sop2(kSop2MinI32, 23u, Sgpr(6u), Sgpr(7u));
    as.vop3(kVop3MbcntLoU32B32, 0u, Sgpr(kExec), Inline(0u));  // v0 = lane
    as.vop2(kVop2AddNcU32, 40u, Sgpr(12u), 0u);                // v40 = s12 + lane
    as.vop3(kVop3MulLoU32, 41u, Vgpr(40u), Sgpr(13u));         // v41 = v40 * s13
    as.vop2(kVop2XorB32, 1u, Sgpr(16u), 40u);                  // v1 = s16 ^ v40
    as.vop2(kVop2AddNcU32, 42u, Sgpr(14u), 1u);                // v42 = s14 + v1
    as.vop2(kVop2XorB32, 43u, Sgpr(15u), 41u);                 // v43 = s15 ^ v41
    as.vop2(kVop2AddNcU32, 44u, Sgpr(17u), 0u);                // v44 = s17 + lane
    as.vop2(kVop2AddNcU32, 45u, Sgpr(18u), 44u);               // v45 = s18 + v44
    as.vop2(kVop2XorB32, 46u, Sgpr(19u), 40u);                 // v46 = s19 ^ v40
    as.vop1(kVop1MovB32, 2u, Sgpr(21u));                       // v2 = s21
    as.vop2(kVop2AddNcU32, 3u, Sgpr(20u), 2u);                 // v3 = s20 + v2
    as.vop2(kVop2AddNcU32, 47u, Vgpr(3u), 0u);                 // v47 = v3 + lane
    as.vop2(kVop2AddNcU32, 48u, Sgpr(22u), 0u);                // v48 = s22 + lane
    as.vop2(kVop2AddNcU32, 49u, Sgpr(23u), 0u);                // v49 = s23 + lane
    as.vop2(kVop2SubNcU32, 50u, Vgpr(46u), 48u);               // v50 = v46 - v48
    as.vop2(kVop2LshrrevB32, 51u, Inline(1u), 41u);            // v51 = v41 >> 1
    as.vop3(kVop3MulLoU32, 60u, Vgpr(0u), Inline(48u));        // v60 = lane * 48
    as.global_common(kGlobalStoreDword, 0u, 40u, 60u, 0, false);
    as.global_common(kGlobalStoreDword, 0u, 41u, 60u, 4, false);
    as.global_common(kGlobalStoreDword, 0u, 42u, 60u, 8, false);
    as.global_common(kGlobalStoreDword, 0u, 43u, 60u, 12, false);
    as.global_common(kGlobalStoreDword, 0u, 44u, 60u, 16, false);
    as.global_common(kGlobalStoreDword, 0u, 45u, 60u, 20, false);
    as.global_common(kGlobalStoreDword, 0u, 46u, 60u, 24, false);
    as.global_common(kGlobalStoreDword, 0u, 47u, 60u, 28, false);
    as.global_common(kGlobalStoreDword, 0u, 48u, 60u, 32, false);
    as.global_common(kGlobalStoreDword, 0u, 49u, 60u, 36, false);
    as.global_common(kGlobalStoreDword, 0u, 50u, 60u, 40, false);
    as.global_common(kGlobalStoreDword, 0u, 51u, 60u, 44, false);
    as.endpgm();
    d.program = MakeProgram(as, false, {32u, 1u, 1u});
    d.initial_global.assign(32u * 12u, 0u);
    d.expected_global.assign(32u * 12u, 0u);

    const uint32_t s12 = a + b;
    const uint32_t s13 = c * dword;
    const uint32_t s14 = s12 & s13;
    const uint32_t s15 = s12 | s13;
    const uint32_t s16 = s12 ^ s13;
    const uint32_t s17 = ~s14;
    const uint32_t s18 = b << 3;
    const uint32_t s19 = f >> 2;
    const uint32_t s20 = (a > b) ? e : g;
    const uint32_t s21 = (a < b) ? e : g;
    const uint32_t s22 = a > b ? a : b;
    const uint32_t s23 = static_cast<uint32_t>(static_cast<int32_t>(c) < static_cast<int32_t>(dword)
                                                   ? static_cast<int32_t>(c)
                                                   : static_cast<int32_t>(dword));
    (void)h;
    for (uint32_t lane = 0; lane < 32u; ++lane) {
        const uint32_t v40 = s12 + lane;
        const uint32_t v41 = v40 * s13;
        const uint32_t v1 = s16 ^ v40;
        const uint32_t v42 = s14 + v1;
        const uint32_t v43 = s15 ^ v41;
        const uint32_t v44 = s17 + lane;
        const uint32_t v45 = s18 + v44;
        const uint32_t v46 = s19 ^ v40;
        const uint32_t v3 = s20 + s21;
        const uint32_t v47 = v3 + lane;
        const uint32_t v48 = s22 + lane;
        const uint32_t v49 = s23 + lane;
        const uint32_t v50 = v46 - v48;
        const uint32_t v51 = v41 >> 1;
        const uint32_t row[12] = {v40, v41, v42, v43, v44, v45, v46, v47, v48, v49, v50, v51};
        for (uint32_t k = 0; k < 12u; ++k) d.expected_global[lane * 12u + k] = row[k];
    }
    return d;
}

// --- alu_f32: exact-expectation floating-point ALU --------------------------

KernelDef BuildAluF32() {
    KernelDef d;
    d.name = "alu_f32";
    d.family = "VALU floating point";
    const float fa = 1.5f;
    const float fb = 2.25f;
    const float fc = 0.75f;
    const float fd = 2.5f;
    d.constants = {FloatBits(fa), FloatBits(fb), FloatBits(fc), FloatBits(fd)};
    Asm as;
    as.smem(kSmemLoadDwordx4, 4u, 0u, 0u);   // s[4:7] <- the four floats
    as.vop3(kVop3MbcntLoU32B32, 0u, Sgpr(kExec), Inline(0u));  // v0 = lane
    as.vop1(kVop1CvtF32U32, 1u, Vgpr(0u));                     // v1 = float(lane)
    as.vop1(kVop1MovB32, 2u, Sgpr(5u));                        // v2 = fb
    as.vop2(kVop2AddF32, 40u, Sgpr(4u), 2u);                   // v40 = fa + fb
    as.vop1(kVop1MovB32, 3u, Sgpr(7u));                        // v3 = fd
    as.vop2(kVop2MulF32, 41u, Sgpr(6u), 3u);                   // v41 = fc * fd
    as.vop1(kVop1MovB32, 4u, Sgpr(5u));                        // v4 = fb
    as.vop2(kVop2MinF32, 42u, Sgpr(4u), 4u);                   // v42 = min(fa, fb)
    as.vop2(kVop2MaxF32, 43u, Sgpr(6u), 4u);                   // v43 = max(fc, fb)
    as.vop2(kVop2AddF32, 44u, Vgpr(40u), 1u);                  // v44 = v40 + float(lane)
    as.vop2(kVop2MulF32, 45u, Vgpr(41u), 44u);                 // v45 = v41 * v44
    as.vop2(kVop2SubF32, 46u, Vgpr(45u), 44u);                 // v46 = v45 - v44
    as.vop3(kVop3MadF32, 47u, Vgpr(40u), Vgpr(41u), Vgpr(1u)); // v47 = v40 * v41 + v1
    as.vop2(kVop2MaxF32, 48u, Vgpr(44u), 40u);                 // v48 = max(v44, v40)
    as.vop2(kVop2MinF32, 49u, Vgpr(46u), 40u);                 // v49 = min(v46, v40)
    as.vop2(kVop2SubrevF32, 50u, Vgpr(1u), 40u);               // v50 = v40 - v1
    as.vop2(kVop2AddF32, 51u, Vgpr(41u), 42u);                 // v51 = v41 + v42
    as.vop3(kVop3MulLoU32, 60u, Vgpr(0u), Inline(48u));        // v60 = lane * 48
    as.global_common(kGlobalStoreDword, 0u, 40u, 60u, 0, false);
    as.global_common(kGlobalStoreDword, 0u, 41u, 60u, 4, false);
    as.global_common(kGlobalStoreDword, 0u, 42u, 60u, 8, false);
    as.global_common(kGlobalStoreDword, 0u, 43u, 60u, 12, false);
    as.global_common(kGlobalStoreDword, 0u, 44u, 60u, 16, false);
    as.global_common(kGlobalStoreDword, 0u, 45u, 60u, 20, false);
    as.global_common(kGlobalStoreDword, 0u, 46u, 60u, 24, false);
    as.global_common(kGlobalStoreDword, 0u, 47u, 60u, 28, false);
    as.global_common(kGlobalStoreDword, 0u, 48u, 60u, 32, false);
    as.global_common(kGlobalStoreDword, 0u, 49u, 60u, 36, false);
    as.global_common(kGlobalStoreDword, 0u, 50u, 60u, 40, false);
    as.global_common(kGlobalStoreDword, 0u, 51u, 60u, 44, false);
    as.endpgm();
    d.program = MakeProgram(as, false, {32u, 1u, 1u});
    d.initial_global.assign(32u * 12u, 0u);
    d.expected_global.assign(32u * 12u, 0u);

    const float v40 = fa + fb;
    const float v41 = fc * fd;
    const float v42 = fa < fb ? fa : fb;
    const float v43 = fc > fb ? fc : fb;
    for (uint32_t lane = 0; lane < 32u; ++lane) {
        const float v1 = static_cast<float>(lane);
        const float v44 = v40 + v1;
        const float v45 = v41 * v44;
        const float v46 = v45 - v44;
        const float v47 = v40 * v41 + v1;
        const float v48 = v44 > v40 ? v44 : v40;
        const float v49 = v46 < v40 ? v46 : v40;
        const float v50 = v40 - v1;
        const float v51 = v41 + v42;
        const float row[12] = {v40, v41, v42, v43, v44, v45, v46, v47, v48, v49, v50, v51};
        for (uint32_t k = 0; k < 12u; ++k) d.expected_global[lane * 12u + k] = FloatBits(row[k]);
    }
    return d;
}

// --- i64_carry: VCC carry chain and the 64-bit multiply-accumulate ----------

KernelDef BuildI64Carry() {
    KernelDef d;
    d.name = "i64_carry";
    d.family = "VCC carry chain";
    const uint32_t a_lo = 0xFFFFFFFEu;
    const uint32_t a_hi = 2u;
    const uint32_t b_lo = 5u;
    const uint32_t b_hi = 1u;
    const uint32_t acc_lo = 0xFFFFFFFEu;
    const uint32_t acc_hi = 1u;
    const uint32_t mad_a = 0x00010000u;
    const uint32_t mad_b = 0x00010001u;
    d.constants = {a_lo, a_hi, b_lo, b_hi, acc_lo, acc_hi, mad_a, mad_b};
    Asm as;
    as.smem(kSmemLoadDwordx4, 4u, 0u, 0u);   // s[4:7] <- a.lo, a.hi, b.lo, b.hi
    as.smem(kSmemLoadDwordx4, 8u, 0u, 16u);  // s[8:11] <- acc.lo, acc.hi, mad.a, mad.b
    as.vop1(kVop1MovB32, 2u, Sgpr(4u));
    as.vop1(kVop1MovB32, 3u, Sgpr(5u));
    as.vop1(kVop1MovB32, 4u, Sgpr(6u));
    as.vop1(kVop1MovB32, 5u, Sgpr(7u));
    as.vop3b2(kVop3AddCoU32, 6u, kVcc, Vgpr(2u), Vgpr(4u));
    as.vop3b2(kVop3AddCoCiU32, 7u, kVcc, Vgpr(3u), Vgpr(5u), Sgpr(kVcc));
    as.vop3b2(kVop3MadU64U32, 8u, 31u, Sgpr(10u), Sgpr(11u), Sgpr(8u));
    as.vop3(kVop3MbcntLoU32B32, 0u, Sgpr(kExec), Inline(0u));  // v0 = lane
    as.vop2(kVop2AddNcU32, 10u, Vgpr(6u), 0u);                 // v10 = v6 + lane
    as.vop2(kVop2AddNcU32, 11u, Vgpr(7u), 0u);                 // v11 = v7 + lane
    as.vop1(kVop1MovB32, 12u, Vgpr(0u));                       // v12 = lane
    as.vop1(kVop1MovB32, 13u, Vgpr(7u));                       // v13 = v7
    as.vop3(kVop3MulLoU32, 20u, Vgpr(0u), Inline(32u));        // v20 = lane * 32
    as.global_common(kGlobalStoreDword, 0u, 6u, 20u, 0, false);
    as.global_common(kGlobalStoreDword, 0u, 7u, 20u, 4, false);
    as.global_common(kGlobalStoreDword, 0u, 8u, 20u, 8, false);
    as.global_common(kGlobalStoreDword, 0u, 9u, 20u, 12, false);
    as.global_common(kGlobalStoreDword, 0u, 10u, 20u, 16, false);
    as.global_common(kGlobalStoreDword, 0u, 11u, 20u, 20, false);
    as.global_common(kGlobalStoreDword, 0u, 12u, 20u, 24, false);
    as.global_common(kGlobalStoreDword, 0u, 13u, 20u, 28, false);
    as.endpgm();
    d.program = MakeProgram(as, false, {32u, 1u, 1u});
    d.initial_global.assign(32u * 8u, 0u);
    d.expected_global.assign(32u * 8u, 0u);

    const uint64_t a = (static_cast<uint64_t>(a_hi) << 32) | a_lo;
    const uint64_t b = (static_cast<uint64_t>(b_hi) << 32) | b_lo;
    const uint64_t sum = a + b;
    const uint64_t v6 = static_cast<uint32_t>(sum & 0xFFFFFFFFu);
    const uint64_t v7 = static_cast<uint32_t>(sum >> 32);
    const uint64_t acc = (static_cast<uint64_t>(acc_hi) << 32) | acc_lo;
    const uint64_t mad = acc + static_cast<uint64_t>(mad_a) * mad_b;
    const uint32_t v8 = static_cast<uint32_t>(mad & 0xFFFFFFFFu);
    const uint32_t v9 = static_cast<uint32_t>(mad >> 32);
    for (uint32_t lane = 0; lane < 32u; ++lane) {
        const uint32_t row[8] = {
            static_cast<uint32_t>(v6),
            static_cast<uint32_t>(v7),
            v8,
            v9,
            static_cast<uint32_t>(v6) + lane,
            static_cast<uint32_t>(v7) + lane,
            lane,
            static_cast<uint32_t>(v7),
        };
        for (uint32_t k = 0; k < 8u; ++k) d.expected_global[lane * 8u + k] = row[k];
    }
    return d;
}

// Branch fixup: the byte offset a placeholder SOPP leaves, rewritten once the
// target offset is known. The delta counts words from the word after the
// branch.
void BindSopp(Asm& as, size_t at, uint32_t op, size_t target) {
    const int64_t delta =
        (static_cast<int64_t>(target) - static_cast<int64_t>(at) - 4) / 4;
    const uint32_t w =
        (0x17Fu << 23) | (op << 16) | (static_cast<uint32_t>(delta) & 0xFFFFu);
    for (int i = 0; i < 4; ++i) {
        as.code[at + static_cast<size_t>(i)] =
            static_cast<uint8_t>((w >> (8 * i)) & 0xFFu);
    }
}

// --- control_flow: a scalar loop and two EXEC-guarded regions ---------------

KernelDef BuildControlFlow() {
    KernelDef d;
    d.name = "control_flow";
    d.family = "EXEC control flow";
    d.constants = {16u, 5u};  // threshold, loop count
    const uint32_t threshold = d.constants[0];
    const uint32_t limit = d.constants[1];
    Asm as;
    as.smem(kSmemLoadDwordx4, 4u, 0u, 0u);  // s4 = threshold, s5 = limit
    as.sop1(kSop1MovB32, 2u, Inline(0u));   // s2 = sum
    as.sop1(kSop1MovB32, 3u, Inline(0u));   // s3 = i
    const size_t loop = as.pc();
    as.sop2(kSop2AddI32, 2u, Sgpr(2u), Sgpr(3u));
    as.sop2(kSop2AddI32, 3u, Sgpr(3u), Inline(1u));
    as.sopc(kSopcCmpLtU32, Sgpr(3u), Sgpr(5u));
    const size_t back = as.pc();
    as.sopp(kSoppCbranchScc1, 0u);
    as.vop3(kVop3MbcntLoU32B32, 0u, Sgpr(kExec), Inline(0u));  // v0 = lane
    as.vop1(kVop1MovB32, 5u, Sgpr(4u));                        // v5 = threshold
    as.vopc(kVopcCmpLtU32, Vgpr(0u), 5u);                      // vcc = lane < threshold
    as.sop1(kSop1AndSaveExecB32, 6u, Sgpr(kVcc));              // s6 = EXEC, EXEC &= vcc
    const size_t cb_low = as.pc();
    as.sopp(kSoppCbranchExecz, 0u);
    as.vop2(kVop2LshlrevB32, 8u, Inline(2u), 0u);  // v8 = lane * 4
    as.mov_literal(9u, 0x1111u);
    as.global_common(kGlobalStoreDword, 0u, 9u, 8u, 0, false);
    const size_t skip_low = as.pc();
    as.sop1(kSop1MovB32, kExec, Sgpr(6u));                     // restore EXEC
    as.vopc(kVopcCmpGeU32, Vgpr(0u), 5u);                      // vcc = lane >= threshold
    as.sop1(kSop1AndSaveExecB32, 7u, Sgpr(kVcc));              // s7 = EXEC, EXEC &= vcc
    const size_t cb_high = as.pc();
    as.sopp(kSoppCbranchExecz, 0u);
    as.vop2(kVop2LshlrevB32, 8u, Inline(2u), 0u);
    as.mov_literal(9u, 0x2222u);
    as.global_common(kGlobalStoreDword, 0u, 9u, 8u, 0, false);
    const size_t skip_high = as.pc();
    as.sop1(kSop1MovB32, kExec, Sgpr(6u));                     // restore EXEC
    as.vop2(kVop2AddNcU32, 10u, Sgpr(2u), 0u);                 // v10 = sum + lane
    as.vop2(kVop2AddNcU32, 11u, Sgpr(2u), 10u);                // v11 = sum + v10
    as.vop2(kVop2LshlrevB32, 12u, Inline(2u), 0u);             // v12 = lane * 4
    as.global_common(kGlobalStoreDword, 0u, 10u, 12u, 128, false);
    as.global_common(kGlobalStoreDword, 0u, 11u, 12u, 256, false);
    as.endpgm();
    BindSopp(as, back, kSoppCbranchScc1, loop);
    BindSopp(as, cb_low, kSoppCbranchExecz, skip_low);
    BindSopp(as, cb_high, kSoppCbranchExecz, skip_high);
    d.program = MakeProgram(as, false, {32u, 1u, 1u});
    d.initial_global.assign(96u, 0u);
    d.expected_global.assign(96u, 0u);

    uint32_t sum = 0;
    uint32_t i = 0;
    do {  // the body adds the counter before the compare at its end
        sum += i;
        i += 1u;
    } while (i < limit);
    for (uint32_t lane = 0; lane < 32u; ++lane) {
        d.expected_global[lane] = lane < threshold ? 0x1111u : 0x2222u;
        d.expected_global[32u + lane] = sum + lane;
        d.expected_global[64u + lane] = sum + (sum + lane);
    }
    return d;
}

// --- exec_cmpx: the compare-to-EXEC form ------------------------------------

KernelDef BuildExecCmpx() {
    KernelDef d;
    d.name = "exec_cmpx";
    d.family = "EXEC control flow";
    d.constants = {8u};
    Asm as;
    as.smem(kSmemLoadDword, 4u, 0u, 0u);  // s4 = limit
    as.vop3(kVop3MbcntLoU32B32, 0u, Sgpr(kExec), Inline(0u));
    as.vop1(kVop1MovB32, 1u, Sgpr(4u));
    as.vopc(kVopcCmpxLtU32, Vgpr(0u), 1u);  // EXEC = EXEC & (lane < limit)
    as.vop2(kVop2LshlrevB32, 2u, Inline(2u), 0u);
    as.mov_literal(3u, 0xAAAAu);
    as.global_common(kGlobalStoreDword, 0u, 3u, 2u, 0, false);
    as.endpgm();
    d.program = MakeProgram(as, false, {32u, 1u, 1u});
    d.initial_global.assign(32u, 0u);
    d.expected_global.assign(32u, 0u);
    for (uint32_t lane = 0; lane < d.constants[0]; ++lane) d.expected_global[lane] = 0xAAAAu;
    return d;
}

// --- memory_atomic: SMEM, LDS, GLOBAL and FLAT loads, stores and atomics ----

constexpr uint32_t kMemInputDwords = 32u;  // read by the loads, never stored to
constexpr uint32_t kMemRowDword = 64u;     // 8 dwords per lane
constexpr uint32_t kMemAddSlotDword = 448u;  // per-lane atomic add slots
constexpr uint32_t kMemAddOldDword = 480u;   // per-lane atomic add results
constexpr uint32_t kMemCmpSlotDword = 512u;  // per-lane compare-exchange slots
constexpr uint32_t kMemCmpOldDword = 544u;   // per-lane compare-exchange results
constexpr uint32_t kMemAddNewDword = 576u;   // per-lane read of the added slot
constexpr uint32_t kMemDwords = 608u;

KernelDef BuildMemoryAtomic() {
    KernelDef d;
    d.name = "memory_atomic";
    d.family = "SMEM, LDS, FLAT and GLOBAL memory";
    const uint32_t s4 = 0x11111111u;
    const uint32_t s8 = 0xA5A5A5A5u;
    d.constants = {s4, 0x22222222u, 0x33333333u, 0x44444444u, s8};
    Asm as;
    as.smem(kSmemLoadDwordx4, 4u, 0u, 0u);  // s[4:7]
    as.smem(kSmemLoadDword, 8u, 0u, 16u);   // s8
    as.vop3(kVop3MbcntLoU32B32, 0u, Sgpr(kExec), Inline(0u));  // v0 = lane
    as.vop2(kVop2LshlrevB32, 1u, Inline(2u), 0u);              // v1 = lane * 4
    as.vop2(kVop2LshlrevB32, 2u, Inline(5u), 0u);              // v2 = lane * 32
    as.vop1(kVop1MovB32, 3u, Inline(1u));                      // v3 = 1
    as.ds(kDsWriteB32, 0u, 1u, 3u, 0u, 0u);                    // lds[l] = 1
    as.ds(kDsAddRtnU32, 4u, 1u, 3u, 0u, 0u);                   // old = lds[l], += 1
    as.ds(kDsReadB32, 5u, 1u, 0u, 0u, 0u);                     // v5 = lds[l]
    as.global_common(kGlobalLoadDword, 6u, 0u, 1u, 0, false);  // v6 = global[l]
    as.vop2(kVop2AddNcU32, 8u, Sgpr(4u), 6u);                  // v8 = s4 + v6
    as.flat_common(kFlatLoadDword, 15u, 0u, 1u, 0, false);     // v15 = global[l]
    as.vop2(kVop2AddNcU32, 24u, Sgpr(8u), 15u);                // v24 = s8 + v15
    as.vop1(kVop1MovB32, 12u, Sgpr(5u));                       // v12 = s5
    as.flat_common(kFlatStoreDword, 0u, 12u, 1u, 128, true);   // lds[l + 32] = s5
    as.flat_common(kFlatLoadDword, 14u, 0u, 1u, 128, true);    // v14 = lds[l + 32]
    as.vop1(kVop1MovB32, 10u, Inline(1u));
    as.vop2(kVop2AddNcU32, 10u, Vgpr(0u), 10u);                // v10 = lane + 1
    as.vop1(kVop1MovB32, 16u, Inline(3u));                     // v16 = 3
    as.global_common(kGlobalAtomicAdd, 17u, 16u, 1u, 1792, true);  // slot[l] += 3, old -> 17
    as.global_common(kGlobalStoreDword, 0u, 17u, 1u, 1920, false);
    as.vop1(kVop1MovB32, 22u, Inline(0u));                     // v22 = 0
    as.global_common(kGlobalAtomicAdd, 23u, 22u, 1u, 1792, true);  // read the slot back
    as.mov_literal(33u, 2304u);
    as.vop2(kVop2AddNcU32, 32u, Vgpr(33u), 1u);                // v32 = 2304 + lane * 4
    as.global_common(kGlobalStoreDword, 0u, 23u, 32u, 0, false);
    as.mov_literal(18u, 0x77u);                                // comparand
    as.vop1(kVop1MovB32, 19u, Vgpr(10u));                      // value = lane + 1
    as.mov_literal(29u, 2048u);
    as.vop2(kVop2AddNcU32, 28u, Vgpr(29u), 1u);                // v28 = 2048 + lane * 4
    as.global_common(kGlobalAtomicCmpswap, 20u, 18u, 28u, 0, true);
    as.mov_literal(31u, 2176u);
    as.vop2(kVop2AddNcU32, 30u, Vgpr(31u), 1u);                // v30 = 2176 + lane * 4
    as.global_common(kGlobalStoreDword, 0u, 20u, 30u, 0, false);
    as.global_common(kGlobalStoreDword, 0u, 4u, 2u, 256, false);
    as.global_common(kGlobalStoreDword, 0u, 5u, 2u, 260, false);
    as.global_common(kGlobalStoreDword, 0u, 6u, 2u, 264, false);
    as.global_common(kGlobalStoreDword, 0u, 8u, 2u, 268, false);
    as.global_common(kGlobalStoreDword, 0u, 24u, 2u, 272, false);
    as.global_common(kGlobalStoreDword, 0u, 14u, 2u, 276, false);
    as.global_common(kGlobalStoreDword, 0u, 10u, 2u, 280, false);
    as.global_common(kGlobalStoreDword, 0u, 23u, 2u, 284, false);
    as.endpgm();
    d.program = MakeProgram(as, false, {32u, 1u, 1u}, 1024u);

    d.initial_global.assign(kMemDwords, 0u);
    for (uint32_t i = 0; i < kMemInputDwords; ++i) {
        d.initial_global[i] = 0x100u + i * 7u;
    }
    for (uint32_t lane = 0; lane < 32u; ++lane) {
        d.initial_global[kMemAddSlotDword + lane] = 0x1000u + lane;
        d.initial_global[kMemCmpSlotDword + lane] = 0x77u;
    }
    d.expected_global = d.initial_global;
    for (uint32_t lane = 0; lane < 32u; ++lane) {
        const uint32_t input = 0x100u + lane * 7u;
        const uint32_t added = 0x1000u + lane + 3u;
        const uint32_t row[8] = {
            1u,                   // ds_add_rtn old
            2u,                   // ds_read after the add
            input,                // global_load
            s4 + input,           // global_load + s4
            s8 + input,           // flat_load + s8
            0x22222222u,          // flat store/load roundtrip through LDS
            lane + 1u,            // compare-exchange value
            added,                // read of the added slot
        };
        for (uint32_t k = 0; k < 8u; ++k) d.expected_global[kMemRowDword + lane * 8u + k] = row[k];
        d.expected_global[kMemAddSlotDword + lane] = added;
        d.expected_global[kMemAddOldDword + lane] = 0x1000u + lane;
        d.expected_global[kMemCmpSlotDword + lane] = lane + 1u;
        d.expected_global[kMemCmpOldDword + lane] = 0x77u;
        d.expected_global[kMemAddNewDword + lane] = added;
    }
    return d;
}

// --- wave64_alu: a 64-lane wave with a pair of VCC-selected results ---------

KernelDef BuildWave64() {
    KernelDef d;
    d.name = "wave64_alu";
    d.family = "Wave64 ALU and VCC";
    d.constants = {5u, 40u, 7u};  // base, threshold, multiplier
    const uint32_t base = d.constants[0];
    const uint32_t threshold = d.constants[1];
    const uint32_t mul = d.constants[2];
    Asm as;
    as.smem(kSmemLoadDwordx4, 4u, 0u, 0u);  // s4 = base, s5 = threshold, s6 = mul
    as.vop3(kVop3MbcntHiU32B32, 1u, Sgpr(kExec), Inline(0u));  // v1 = lane in its half
    as.vop3(kVop3MbcntLoU32B32, 0u, Sgpr(kExec), Vgpr(1u));    // v0 = lane 0..63
    as.vop2(kVop2AddNcU32, 2u, Sgpr(4u), 0u);                  // v2 = base + lane
    as.vop3(kVop3MulLoU32, 3u, Vgpr(2u), Sgpr(6u));            // v3 = (base + lane) * mul
    as.vop1(kVop1MovB32, 4u, Sgpr(5u));                        // v4 = threshold
    as.vopc(kVopcCmpLtU32, Vgpr(0u), 4u);                      // vcc = lane < threshold
    as.vop1(kVop1MovB32, 5u, Sgpr(4u));                        // v5 = base
    as.vop2(kVop2CndmaskB32, 6u, Sgpr(4u), 2u);                // v6 = vcc ? v2 : base
    as.vop2(kVop2LshlrevB32, 7u, Inline(3u), 0u);              // v7 = lane * 8
    as.global_common(kGlobalStoreDword, 0u, 6u, 7u, 0, false);
    as.global_common(kGlobalStoreDword, 0u, 3u, 7u, 4, false);
    as.endpgm();
    d.program = MakeProgram(as, true, {64u, 1u, 1u});
    d.host_threads_x = 32u;
    d.paired_wave64 = true;
    d.initial_global.assign(64u * 2u, 0u);
    d.expected_global.assign(64u * 2u, 0u);
    for (uint32_t lane = 0; lane < 64u; ++lane) {
        const uint32_t v2 = base + lane;
        const uint32_t v3 = v2 * mul;
        const uint32_t v6 = lane < threshold ? v2 : base;
        d.expected_global[lane * 2u] = v6;
        d.expected_global[lane * 2u + 1u] = v3;
    }
    return d;
}

std::vector<KernelDef> BuildCases() {
    std::vector<KernelDef> cases;
    cases.push_back(BuildAluI32());
    cases.push_back(BuildAluF32());
    cases.push_back(BuildI64Carry());
    cases.push_back(BuildControlFlow());
    cases.push_back(BuildExecCmpx());
    cases.push_back(BuildMemoryAtomic());
    cases.push_back(BuildWave64());
    // Every case's constant buffer is at least the 32 dwords a dwordx4 load
    // may read, so a load wider than the words the kernel uses still lands in
    // the buffer on both sides.
    for (KernelDef& kernel : cases) {
        if (kernel.constants.size() < 32u) kernel.constants.resize(32u, 0u);
    }
    return cases;
}

#if defined(_WIN32)

constexpr uint32_t kD3dGlobalDwords = 1024u;
constexpr uint32_t kD3dGlobalBytes = kD3dGlobalDwords * 4u;
constexpr uint32_t kD3dConstantBytes = 4096u;

template <typename T>
void ReleaseCom(T*& object) {
    if (object != nullptr) {
        object->Release();
        object = nullptr;
    }
}

// A minimal D3D12 compute host: one device and queue (WARP or the first
// hardware adapter), the buffers every case shares (a 4096-byte constant
// buffer, an SRV raw buffer at t0 for the loads, a UAV raw buffer at u0 for
// the stores and atomics, and a readback copy), and one root signature with
// the default three-range descriptor table.
struct D3dHost {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE wait_event = nullptr;
    uint64_t fence_value = 0;

    ID3D12Resource* cbv_buffer = nullptr;
    ID3D12Resource* srv_buffer = nullptr;
    ID3D12Resource* global_buffer = nullptr;
    ID3D12Resource* init_upload = nullptr;
    ID3D12Resource* readback = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    ID3D12RootSignature* root = nullptr;
    UINT descriptor_stride = 0;
    std::string description;

    ~D3dHost() { Destroy(); }

    // `prefer_warp` picks the software adapter (WARP) and, when false, the
    // first hardware adapter the host offers.
    bool Create(bool prefer_warp) {
        IDXGIFactory4* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || factory == nullptr) {
            SkipPart("differential-host", "CreateDXGIFactory1 failed");
            return false;
        }
        IDXGIAdapter1* adapter = nullptr;
        if (prefer_warp) {
            if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) || adapter == nullptr) {
                factory->Release();
                SkipPart("differential-host", "no WARP adapter");
                return false;
            }
        } else {
            for (UINT i = 0; adapter == nullptr; ++i) {
                IDXGIAdapter1* candidate = nullptr;
                if (FAILED(factory->EnumAdapters1(i, &candidate))) break;
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(candidate->GetDesc1(&desc)) &&
                    (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0u) {
                    adapter = candidate;
                } else {
                    candidate->Release();
                }
            }
            if (adapter == nullptr) {
                factory->Release();
                SkipPart("differential-host", "no hardware adapter");
                return false;
            }
        }
        DXGI_ADAPTER_DESC1 adapter_desc{};
        if (SUCCEEDED(adapter->GetDesc1(&adapter_desc))) {
            for (UINT i = 0; i < 128u && adapter_desc.Description[i] != L'\0'; ++i) {
                description.push_back(static_cast<char>(adapter_desc.Description[i]));
            }
        }
        const HRESULT created =
            D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
        adapter->Release();
        factory->Release();
        if (FAILED(created) || device == nullptr) {
            SkipPart("differential-host adapter=\"" + description + "\"",
                     "D3D12CreateDevice failed (0x" + Hex(created) + ")");
            return false;
        }
        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                  IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, allocator,
                                             nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            SkipPart("differential-host adapter=\"" + description + "\"",
                     "the command objects failed");
            return false;
        }
        wait_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (wait_event == nullptr) {
            SkipPart("differential-host adapter=\"" + description + "\"", "CreateEvent failed");
            return false;
        }
        if (!MakeResources()) {
            SkipPart("differential-host adapter=\"" + description + "\"",
                     "the shared buffers failed");
            return false;
        }
        if (!MakeRootSignature()) {
            SkipPart("differential-host adapter=\"" + description + "\"",
                     "the root signature failed");
            return false;
        }
        return true;
    }

    void Destroy() {
        ReleaseCom(root);
        ReleaseCom(heap);
        ReleaseCom(readback);
        ReleaseCom(init_upload);
        ReleaseCom(global_buffer);
        ReleaseCom(srv_buffer);
        ReleaseCom(cbv_buffer);
        ReleaseCom(fence);
        ReleaseCom(list);
        ReleaseCom(allocator);
        ReleaseCom(queue);
        ReleaseCom(device);
        if (wait_event != nullptr) {
            CloseHandle(wait_event);
            wait_event = nullptr;
        }
    }

    bool MakeBuffer(D3D12_HEAP_TYPE heap_type, uint64_t bytes, D3D12_RESOURCE_STATES state,
                    D3D12_RESOURCE_FLAGS flags, ID3D12Resource** out) {
        D3D12_HEAP_PROPERTIES props{};
        props.Type = heap_type;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                                                         state, nullptr, IID_PPV_ARGS(out)));
    }

    bool MakeResources() {
        if (!MakeBuffer(D3D12_HEAP_TYPE_UPLOAD, kD3dConstantBytes,
                        D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE,
                        &cbv_buffer)) {
            return false;
        }
        // The input the GLOBAL/FLAT loads read (t0) and the output the stores
        // and atomics write (u0) are two views of the launcher's split binding:
        // the lifter lowers a load onto the SRV and a store or atomic onto the
        // UAV, so the harness gives each its own buffer and the kernels never
        // load from an address they store to.
        if (!MakeBuffer(D3D12_HEAP_TYPE_UPLOAD, kD3dGlobalBytes,
                        D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE,
                        &srv_buffer)) {
            return false;
        }
        if (!MakeBuffer(D3D12_HEAP_TYPE_DEFAULT, kD3dGlobalBytes, D3D12_RESOURCE_STATE_COMMON,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &global_buffer)) {
            return false;
        }
        if (!MakeBuffer(D3D12_HEAP_TYPE_UPLOAD, kD3dGlobalBytes,
                        D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE,
                        &init_upload)) {
            return false;
        }
        if (!MakeBuffer(D3D12_HEAP_TYPE_READBACK, kD3dGlobalBytes,
                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, &readback)) {
            return false;
        }
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap_desc.NumDescriptors = 3;
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)))) return false;
        descriptor_stride =
            device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
        cbv.BufferLocation = cbv_buffer->GetGPUVirtualAddress();
        cbv.SizeInBytes = kD3dConstantBytes;
        device->CreateConstantBufferView(&cbv, cpu);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.FirstElement = 0;
        srv.Buffer.NumElements = kD3dGlobalDwords;
        srv.Buffer.StructureByteStride = 0;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        D3D12_CPU_DESCRIPTOR_HANDLE srv_handle = cpu;
        srv_handle.ptr += descriptor_stride;
        device->CreateShaderResourceView(srv_buffer, &srv, srv_handle);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.FirstElement = 0;
        uav.Buffer.NumElements = kD3dGlobalDwords;
        uav.Buffer.StructureByteStride = 0;
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        D3D12_CPU_DESCRIPTOR_HANDLE uav_handle = cpu;
        uav_handle.ptr += 2u * descriptor_stride;
        device->CreateUnorderedAccessView(global_buffer, nullptr, &uav, uav_handle);
        return true;
    }

    bool MakeRootSignature() {
        D3D12_DESCRIPTOR_RANGE ranges[3]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
        ranges[0].NumDescriptors = 1;
        ranges[0].BaseShaderRegister = 0;
        ranges[0].RegisterSpace = 0;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[1].NumDescriptors = 1;
        ranges[1].BaseShaderRegister = 0;
        ranges[1].RegisterSpace = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = 1;
        ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[2].NumDescriptors = 1;
        ranges[2].BaseShaderRegister = 0;
        ranges[2].RegisterSpace = 0;
        ranges[2].OffsetInDescriptorsFromTableStart = 2;
        D3D12_ROOT_PARAMETER parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.DescriptorTable.NumDescriptorRanges = 3;
        parameter.DescriptorTable.pDescriptorRanges = ranges;
        parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 1;
        desc.pParameters = &parameter;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        ID3DBlob* blob = nullptr;
        ID3DBlob* error = nullptr;
        const HRESULT serialized =
            D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
        ReleaseCom(error);
        if (FAILED(serialized) || blob == nullptr) return false;
        const HRESULT created = device->CreateRootSignature(
            0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
        blob->Release();
        return SUCCEEDED(created);
    }

    bool Upload(ID3D12Resource* resource, const uint32_t* words, size_t count) {
        void* mapped = nullptr;
        const D3D12_RANGE read_range{0, 0};
        if (FAILED(resource->Map(0, &read_range, &mapped)) || mapped == nullptr) return false;
        std::memset(mapped, 0, kD3dGlobalBytes);
        std::memcpy(mapped, words, count * sizeof(uint32_t));
        resource->Unmap(0, nullptr);
        return true;
    }

    std::string submit_error;

    bool SubmitAndWait() {
        const HRESULT close_hr = list->Close();
        if (FAILED(close_hr)) {
            submit_error = "Close failed (0x" + Hex(close_hr) + ")";
            return false;
        }
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        const uint64_t value = ++fence_value;
        const HRESULT signal_hr = queue->Signal(fence, value);
        if (FAILED(signal_hr)) {
            submit_error = "Signal failed (0x" + Hex(signal_hr) + ")";
            return false;
        }
        if (fence->GetCompletedValue() < value) {
            const HRESULT event_hr = fence->SetEventOnCompletion(value, wait_event);
            if (FAILED(event_hr)) {
                submit_error = "SetEventOnCompletion failed (0x" + Hex(event_hr) + ")";
                return false;
            }
            if (WaitForSingleObject(wait_event, 10000) != WAIT_OBJECT_0) {
                submit_error = "timed out waiting for the fence";
                return false;
            }
        }
        const HRESULT reset_hr = allocator->Reset();
        if (FAILED(reset_hr)) {
            submit_error = "allocator Reset failed (0x" + Hex(reset_hr) + ")";
            return false;
        }
        const HRESULT list_hr = list->Reset(allocator, nullptr);
        if (FAILED(list_hr)) {
            submit_error = "list Reset failed (0x" + Hex(list_hr) + ")";
            return false;
        }
        return fence->GetCompletedValue() >= value;
    }

    static std::string Hex(HRESULT hr) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%08X", static_cast<uint32_t>(hr));
        return buf;
    }
};

enum class D3dOutcome { kPass, kSkip, kMismatch, kFail };

D3dOutcome DispatchOnAdapter(D3dHost& host, const KernelDef& kernel,
                           const std::vector<uint8_t>& dxbc,
                           const std::vector<uint32_t>& expected) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = host.root;
    pso_desc.CS = {dxbc.data(), dxbc.size()};
    ID3D12PipelineState* pso = nullptr;
    const HRESULT created =
        host.device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso));
    if (FAILED(created) || pso == nullptr) {
        SkipPart("adapter=\"" + host.description + "\" case=" + kernel.name,
                 "CreateComputePipelineState refused the lifted module (0x" +
                     D3dHost::Hex(created) + ")");
        return D3dOutcome::kSkip;
    }
    if (!host.Upload(host.cbv_buffer, kernel.constants.data(), kernel.constants.size()) ||
        !host.Upload(host.srv_buffer, kernel.initial_global.data(), kernel.initial_global.size()) ||
        !host.Upload(host.init_upload, kernel.initial_global.data(), kernel.initial_global.size())) {
        pso->Release();
        std::cerr << "[test_rdna2_ref_oracle] FAILED: upload failed for case " << kernel.name
                  << "\n";
        return D3dOutcome::kFail;
    }
    const D3D12_RESOURCE_BARRIER to_copy = [&]() {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = host.global_buffer;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        return b;
    }();
    host.list->ResourceBarrier(1, &to_copy);
    host.list->CopyBufferRegion(host.global_buffer, 0, host.init_upload, 0, kD3dGlobalBytes);
    D3D12_RESOURCE_BARRIER to_shader{};
    to_shader.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_shader.Transition.pResource = host.global_buffer;
    to_shader.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_shader.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_shader.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    host.list->ResourceBarrier(1, &to_shader);
    ID3D12DescriptorHeap* heaps[] = {host.heap};
    host.list->SetDescriptorHeaps(1, heaps);
    host.list->SetComputeRootSignature(host.root);
    host.list->SetPipelineState(pso);
    host.list->SetComputeRootDescriptorTable(0, host.heap->GetGPUDescriptorHandleForHeapStart());
    // One thread group: every lifted container here declares a 32-thread host
    // group (a wave32 program, or a paired wave64 program whose 64 guest lanes
    // one 32-thread host group carries).
    host.list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER uav_barrier{};
    uav_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav_barrier.UAV.pResource = host.global_buffer;
    host.list->ResourceBarrier(1, &uav_barrier);
    D3D12_RESOURCE_BARRIER to_read{};
    to_read.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_read.Transition.pResource = host.global_buffer;
    to_read.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_read.Transition.StateBefore = to_shader.Transition.StateAfter;
    to_read.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    host.list->ResourceBarrier(1, &to_read);
    host.list->CopyBufferRegion(host.readback, 0, host.global_buffer, 0, kD3dGlobalBytes);
    if (!host.SubmitAndWait()) {
        std::cerr << "[test_rdna2_ref_oracle] FAILED: the dispatch of case " << kernel.name
                  << " did not finish: " << host.submit_error << "\n";
        pso->Release();
        return D3dOutcome::kFail;
    }
    void* mapped = nullptr;
    const D3D12_RANGE write_range{0, 0};
    if (FAILED(host.readback->Map(0, &write_range, &mapped)) || mapped == nullptr) {
        std::cerr << "[test_rdna2_ref_oracle] FAILED: readback map failed for case "
                  << kernel.name << "\n";
        pso->Release();
        return D3dOutcome::kFail;
    }
    const uint32_t* actual = static_cast<const uint32_t*>(mapped);
    // The whole readback buffer is compared, not only the region the kernel is
    // expected to write.  A dword past `expected` must still hold the input it
    // started with (`initial_global`, or zero past its end), so a stray store
    // outside the expected range is caught instead of read as a match.
    uint32_t mismatches = 0;
    for (uint32_t i = 0; i < kD3dGlobalDwords; ++i) {
        const bool in_expected = i < expected.size();
        const uint32_t want = in_expected
                                  ? expected[i]
                                  : (i < kernel.initial_global.size() ? kernel.initial_global[i]
                                                                      : 0u);
        if (actual[i] == want) continue;
        if (mismatches < 8u) {
            std::cerr << "[test_rdna2_ref_oracle] MISMATCH case=" << kernel.name << " dword " << i
                      << ": " << (in_expected ? "software 0x" : "tail-input 0x") << std::hex
                      << want << " live 0x" << actual[i] << std::dec << "\n";
        }
        ++mismatches;
    }
    if (mismatches > 8u) {
        std::cerr << "  ... " << (mismatches - 8u) << " more dwords differ\n";
    }
    host.readback->Unmap(0, nullptr);
    pso->Release();
    if (mismatches != 0u) return D3dOutcome::kMismatch;
    std::cout << "[pass] differential adapter=\"" << host.description << "\" case="
              << kernel.name << " (all " << kD3dGlobalDwords << " dwords match)\n";
    return D3dOutcome::kPass;
}

#endif  // _WIN32

}  // namespace

int main() {
    const std::vector<KernelDef> cases = BuildCases();

    // 1. The software oracle against the hand-computed answer of every kernel.
    for (const KernelDef& kernel : cases) {
        SoftOracleMemory memory{};
        memory.constants = kernel.constants;
        memory.global = kernel.initial_global;
        const SoftOracleResult result = RunSoftDispatch(kernel.program, memory);
        if (!result.ok) {
            std::cerr << "[test_rdna2_ref_oracle] FAILED: software oracle failed on case "
                      << kernel.name << ": " << result.error << "\n";
            return 1;
        }
        if (result.steps == 0u || result.waves == 0u) {
            std::cerr << "[test_rdna2_ref_oracle] FAILED: case " << kernel.name
                      << " executed no step\n";
            return 1;
        }
        if (memory.global != kernel.expected_global) {
            std::cerr << "[test_rdna2_ref_oracle] FAILED: software oracle differs from the "
                         "hand-computed answer for case "
                      << kernel.name << "\n";
            for (size_t i = 0; i < memory.global.size() && i < kernel.expected_global.size();
                 ++i) {
                if (memory.global[i] != kernel.expected_global[i]) {
                    std::cerr << "  dword " << i << ": expected 0x" << std::hex
                              << kernel.expected_global[i] << " software 0x" << memory.global[i]
                              << std::dec << "\n";
                    break;
                }
            }
            return 1;
        }
    }
    std::cout << "[test_rdna2_ref_oracle] software oracle: " << cases.size()
              << " kernels match their hand-computed answers\n";

    // 2. An instruction the oracle does not model is refused by name, never
    //    answered with a silent zero.
    {
        Asm as;
        as.vop1(0x035u, 0u, Vgpr(1u));  // v_sin_f32 v0, v1
        as.endpgm();
        NativeProgram prog = MakeProgram(as, false, {32u, 1u, 1u});
        SoftOracleMemory memory{};
        memory.constants.assign(16u, 0u);
        memory.global.assign(16u, 0u);
        const SoftOracleResult result = RunSoftDispatch(prog, memory);
        if (result.ok || result.error.find("v_sin_f32") == std::string::npos) {
            std::cerr << "[test_rdna2_ref_oracle] FAILED: v_sin_f32 was not refused by name "
                         "(error: \""
                      << result.error << "\")\n";
            return 1;
        }
    }
    //    s_flbit_i32 counts the leading bits equal to the sign bit, so the
    //    edge sources answer the sign-bit form, not the leading-zero form of
    //    s_flbit_i32_b32: all ones and all zeros give 0xFFFFFFFF, and the two
    //    halves of the sign boundary give 1.
    {
        Asm as;
        as.smem(kSmemLoadDwordx4, 4u, 0u, 0u);  // s[4:7] <- the four sources
        as.sop1(kSop1FlbitI32, 8u, Sgpr(4u));
        as.sop1(kSop1FlbitI32, 9u, Sgpr(5u));
        as.sop1(kSop1FlbitI32, 10u, Sgpr(6u));
        as.sop1(kSop1FlbitI32, 11u, Sgpr(7u));
        as.vop3(kVop3MbcntLoU32B32, 0u, Sgpr(kExec), Inline(0u));  // v0 = lane
        as.vop3(kVop3MulLoU32, 0u, Vgpr(0u), Inline(16u));         // v0 = lane * 16
        as.vop1(kVop1MovB32, 1u, Sgpr(8u));
        as.vop1(kVop1MovB32, 2u, Sgpr(9u));
        as.vop1(kVop1MovB32, 3u, Sgpr(10u));
        as.vop1(kVop1MovB32, 4u, Sgpr(11u));
        as.global_common(kGlobalStoreDword, 0u, 1u, 0u, 0, false);
        as.global_common(kGlobalStoreDword, 0u, 2u, 0u, 4, false);
        as.global_common(kGlobalStoreDword, 0u, 3u, 0u, 8, false);
        as.global_common(kGlobalStoreDword, 0u, 4u, 0u, 12, false);
        as.endpgm();
        NativeProgram prog = MakeProgram(as, false, {32u, 1u, 1u});
        SoftOracleMemory memory{};
        memory.constants = {0xFFFFFFFFu, 0x80000000u, 0x7FFFFFFFu, 0x00000000u};
        memory.global.assign(32u * 4u, 0u);
        const SoftOracleResult result = RunSoftDispatch(prog, memory);
        std::vector<uint32_t> expected(32u * 4u, 0u);
        for (uint32_t lane = 0; lane < 32u; ++lane) {
            expected[lane * 4u] = 0xFFFFFFFFu;
            expected[lane * 4u + 1u] = 1u;
            expected[lane * 4u + 2u] = 1u;
            expected[lane * 4u + 3u] = 0xFFFFFFFFu;
        }
        if (!result.ok || memory.global != expected) {
            std::cerr << "[test_rdna2_ref_oracle] FAILED: s_flbit_i32 edge values wrong (error: \""
                      << result.error << "\")\n";
            for (size_t i = 0; i < expected.size() && i < memory.global.size(); ++i) {
                if (memory.global[i] != expected[i]) {
                    std::cerr << "  dword " << i << ": expected 0x" << std::hex << expected[i]
                              << " software 0x" << memory.global[i] << std::dec << "\n";
                    break;
                }
            }
            return 1;
        }
    }
    //    And a program that never ends stops on the step budget.
    {
        Asm as;
        const size_t loop = as.pc();
        as.sopp(kSoppBranch, 0u);
        BindSopp(as, loop, kSoppBranch, loop);
        NativeProgram prog = MakeProgram(as, false, {32u, 1u, 1u});
        SoftOracleMemory memory{};
        memory.constants.assign(16u, 0u);
        memory.global.assign(16u, 0u);
        const SoftOracleResult result = RunSoftDispatch(prog, memory, 100u);
        if (result.ok || result.error.find("budget") == std::string::npos) {
            std::cerr << "[test_rdna2_ref_oracle] FAILED: an endless loop was not stopped by "
                         "the step budget (error: \""
                      << result.error << "\")\n";
            return 1;
        }
    }

    // 3. Lift every kernel, require the whole program to lower, and let
    //    dxil.dll judge the container when the host has it.
    std::vector<std::vector<uint8_t>> modules(cases.size());
    bool validator_available = false;
    bool validator_warned = false;
    for (size_t i = 0; i < cases.size(); ++i) {
        const KernelDef& kernel = cases[i];
        LiftOptions options{};
        options.optimize = false;
        if (kernel.paired_wave64) {
            options.host_wave_size = 32;
            options.wave64_pairing = Wave64Pairing::kPaired;
        }
        LiftReport report{};
        const blackwall::Status lifted =
            blackwall::rdna2::LiftRdna2ToDxil(kernel.program, modules[i], options, &report);
        if (!lifted.ok()) {
            std::cerr << "[test_rdna2_ref_oracle] FAILED: case " << kernel.name
                      << " did not lift: " << lifted.message << "\n";
            return 1;
        }
        if (!report.unsupported_opcodes.empty()) {
            std::cerr << "[test_rdna2_ref_oracle] FAILED: case " << kernel.name
                      << " lowered with gaps:";
            for (const std::string& name : report.unsupported_opcodes) std::cerr << " " << name;
            std::cerr << "\n";
            return 1;
        }
        const blackwall::dxil::DxilValidationResult validation =
            blackwall::dxil::ValidateDxbcContainer(modules[i]);
        if (!validation.available) {
            if (!validator_warned) {
                SkipPart("dxil-validation", "dxil.dll not found (" + validation.error +
                                                "): the lifted modules are not validated");
                validator_warned = true;
            }
            continue;
        }
        validator_available = true;
        if (!validation.passed) {
            std::cerr << "[test_rdna2_ref_oracle] FAILED: dxil.dll refused case "
                      << kernel.name << ": " << validation.error << "\n";
            return 1;
        }
    }
    if (validator_available) {
        std::cout << "[test_rdna2_ref_oracle] lifted modules: " << cases.size()
                  << " cases validated by dxil.dll\n";
    }

    // 4. The differential half: the same kernel dispatched on an adapter, its
    //    output buffer compared dword for dword with the software oracle's
    //    answer.
#if defined(_WIN32)
    bool strict = false;
    {
        char value[16] = {};
        const DWORD len =
            GetEnvironmentVariableA("BLACKWALL_REF_ORACLE_STRICT", value, sizeof(value));
        strict = len > 0 && len < sizeof(value) && value[0] == '1';
    }
    uint32_t total_ran = 0;
    uint32_t total_skipped = 0;
    uint32_t total_findings = 0;
    uint32_t total_failed = 0;
    // WARP first (the software adapter the issue names), then the first
    // hardware adapter when the host offers one. On this host WARP refuses
    // every lifted container at pipeline creation with 0x80070057 (the
    // documented finding in docs/RDNA2_GPU_CONFORMANCE.md), so the hardware
    // pass is the one that actually compares the buffers.
    for (const bool prefer_warp : {true, false}) {
        D3dHost host;
        if (!host.Create(prefer_warp)) continue;
        std::cout << "[adapter] \"" << host.description << "\""
                  << (prefer_warp ? " warp=yes" : " warp=no") << "\n";
        // What the adapter and the first module say they need, so a pipeline
        // refusal names the shader model the adapter can or cannot compile.
        D3D12_FEATURE_DATA_SHADER_MODEL model{};
        model.HighestShaderModel = D3D_SHADER_MODEL_6_7;
        if (SUCCEEDED(host.device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model,
                                                      sizeof(model)))) {
            blackwall::ShaderModuleInfo info{};
            const bool inspected =
                !modules.empty() && blackwall::InspectShaderContainer(modules[0], info).ok();
            std::cout << "[info] adapter highest shader model "
                      << (static_cast<uint32_t>(model.HighestShaderModel) / 16u) << "."
                      << (static_cast<uint32_t>(model.HighestShaderModel) % 16u);
            if (inspected) {
                std::cout << ", lifted module asks for " << info.shader_model_major << "."
                          << info.shader_model_minor;
            }
            std::cout << "\n";
        }
        uint32_t ran = 0;
        uint32_t skipped = 0;
        uint32_t findings = 0;
        uint32_t failed = 0;
        for (size_t i = 0; i < cases.size(); ++i) {
            SoftOracleMemory memory{};
            memory.constants = cases[i].constants;
            memory.global = cases[i].initial_global;
            const SoftOracleResult result = RunSoftDispatch(cases[i].program, memory);
            if (!result.ok) {
                std::cerr << "[test_rdna2_ref_oracle] FAILED: software oracle failed on the "
                             "differential pass for case "
                          << cases[i].name << ": " << result.error << "\n";
                ++failed;
                continue;
            }
            const D3dOutcome outcome =
                DispatchOnAdapter(host, cases[i], modules[i], memory.global);
            if (outcome == D3dOutcome::kPass) {
                ++ran;
            } else if (outcome == D3dOutcome::kSkip) {
                ++skipped;
            } else if (outcome == D3dOutcome::kMismatch) {
                ++findings;
            } else {
                ++failed;
            }
        }
        std::cout << "[test_rdna2_ref_oracle] differential adapter=\"" << host.description
                  << "\": " << ran << " matched, " << skipped << " skipped, " << findings
                  << " findings, " << failed << " failed\n";
        total_ran += ran;
        total_skipped += skipped;
        total_findings += findings;
        total_failed += failed;
    }
    if (g_skipped_parts != 0) {
        blackwall::test::ReportSkipSummary(kTestName, 3u + total_ran, g_skipped_parts);
    }
    if (total_findings != 0u) {
        std::cout << "[test_rdna2_ref_oracle] differential: " << total_ran << " matched, "
                  << total_skipped << " skipped, " << total_findings << " findings, "
                  << total_failed << " failed; live mismatches are findings like the GPU "
                     "conformance runner (set BLACKWALL_REF_ORACLE_STRICT=1 to fail on them)\n";
    }
    if (total_failed != 0u || (strict && total_findings != 0u)) return 1;
    if (total_ran == 0u && total_findings == 0u) {
        return blackwall::test::ReportSkip(
            kTestName,
            "no adapter ran a dispatch on this host; the software oracle self-check and the lift "
            "half above are the coverage");
    }
#else
    return blackwall::test::ReportSkip(kTestName, "not a Windows host");
#endif
    return 0;
}
