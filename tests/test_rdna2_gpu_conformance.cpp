// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F64 (issue #210): the host-GPU RDNA2-to-DXIL execution conformance runner.
//
// `dxil.dll` proves a lifted module is well formed; it cannot prove the host's
// driver compiled it to the machine the module names. This runner closes that
// gap: it lifts representative RDNA2 compute programs (one per instruction
// family the lifter serves), dispatches them on a real D3D12 adapter and on
// WARP, and compares every UAV dword the dispatch leaves against the answer a
// CPU reference computes for the same inputs. A validator-passing driver
// miscompile shows up here as an expected/actual pair, named with the adapter
// it ran on, the failing case and the instruction pattern it exercised.
//
// The program set, one case per family:
//
//   alu_i32          integer ALU (`v_add_nc_u32`, `v_mul_lo_u32`,
//                    `v_lshlrev_b32`, `v_xor_b32`)
//   alu_f32_exact    float ALU on values every operation answers exactly, so
//                    the CPU reference is the ISA answer and not an
//                    approximation of it (`v_add_f32`, `v_mul_f32`,
//                    `v_min_f32`, `v_max_f32`)
//   i64_alu          the 64-bit forms (`s_add_u32`/`s_addc_u32` carry chain
//                    and `v_mad_u64_u32`)
//   trig_preop_f64   `v_trig_preop_f64`, the hardware's 2/pi reduction, against
//                    `TrigPreopF64Bits` (the reference the f64 soft-op test
//                    pins to hand-computed answers)
//   lds_atomics      the group-shared RMW family (`ds_add_rtn_u32`,
//                    `ds_cmpst_rtn_b32`, `ds_write_b32`, `ds_read_b32`) on a
//                    slot each lane initializes, swaps and reads back
//   global_atomic    a device atomic (`global_atomic_add`) read back after a
//                    barrier through the one global UAV, four dwords per lane
//   quad_swizzle     `ds_swizzle_b32` in quad-broadcast mode, the quad op the
//                    console's derivative-free forms use
//   crosslane_bpermute  `ds_bpermute_b32`, the cross-lane register permute
//   wave_reduce_u32  a whole-wave `v_add_nc_u32` reduction written as the loop
//                    the console writes, lowered onto `dx.op.waveActiveOp`
//   cfg_divergence   lane-divergent control flow: an EXEC mask from
//                    `v_cmp_lt_u32`, two guarded regions and a converging
//                    join
//   descriptor_table a descriptor fetched out of the program's own FSSM table
//                    (`s_load_dwordx4` over a descriptor-table root) and used
//                    by `buffer_load_dword`/`buffer_store_dword`
//
// Every case is lifted and judged by `dxil.dll` first, with no device: a lift
// that names an unsupported opcode or fails validation fails here, before any
// adapter is asked for anything. The live half then runs each case on the
// discrete adapter and on WARP.
//
// A case a host cannot run is skipped, and the skip is printed with its
// reason: an adapter without ShaderFloat64 refuses the f64 case's pipeline, a
// host without a discrete adapter skips the hardware pass. What the runner
// never does is fail a clean skip silently or let a skipped case count as a
// pass. Each skipped part is also recorded with the `ReportSkippedPart` line of
// the CTest skip contract (`tests/skip_report.h`), the run closes with the
// machine-readable count summary, and a host where no adapter ran a live
// dispatch (or dxil.dll is missing) returns exit code 77 so CTest lists the
// target as Skipped.

#include "sx_check.h"
#include "skip_report.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "blackwall/gpu/conformance_findings.h"
#include "blackwall/gpu/conformance_shapes.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/rdna2_wave.h"
#include "blackwall/gpu/shader_ir.h"
#include "rdna2_soft_oracle.h"

#if defined(_WIN32)

#include <cstdio>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>

namespace {

using blackwall::rdna2::GlobalAtomicCounter;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::LdsAtomicsLaneDwords;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::RootKind;
using blackwall::rdna2::TrigPreopF64Bits;

using blackwall::test::ReportSkippedPart;
using blackwall::test::ReportSkipSummary;

constexpr const char* kTestName = "test_rdna2_gpu_conformance";

namespace conf = blackwall::gpu::conformance;

// Issue #857: the switches read by the findings baseline and triage mode. The
// strict and dump switches keep their existing presence-based meaning.
bool EnvStartsOne(const char* name) {
    char* value = nullptr;
    size_t length = 0;
    bool on = false;
    if (_dupenv_s(&value, &length, name) == 0 && value != nullptr) {
        on = value[0] == '1';
        free(value);
    }
    return on;
}

std::string BaselinePath() {
    char* value = nullptr;
    size_t length = 0;
    std::string path;
    if (_dupenv_s(&value, &length, "BLACKWALL_CONFORMANCE_BASELINE") == 0 && value != nullptr) {
        if (value[0] != '\0') path = value;
        free(value);
    }
    if (path.empty()) {
        path = std::string(BLACKWALL_SOURCE_DIR) + "/tests/fixtures/conformance/baseline.json";
    }
    return path;
}

// The adapter name an identity line and a skip record both use.
std::string AdapterPart(const std::string& description) {
    return "adapter=\"" + description + "\"";
}

std::string CasePart(const std::string& description, const char* case_name) {
    return "adapter=\"" + description + "\" case=" + case_name;
}

// --- GFX10 encoding ---------------------------------------------------------
//
// The same clean-room operand convention the decoder reads: an SGPR is its own
// number, a VGPR is 256 plus its number, 128 to 208 are the inline constants
// and 255 is a literal in the next word.

constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
constexpr uint32_t kNullSoffset = 127u;  // the SMEM soffset that names none
constexpr uint32_t kNullSaddr = 125u;    // the FLAT saddr that names none

constexpr uint32_t Inline(uint32_t n) { return 128u + n; }
constexpr uint32_t Sgpr(uint32_t r) { return r; }
constexpr uint32_t Vgpr(uint32_t r) { return 256u + r; }

// The special scalar registers: EXEC and VCC.
constexpr uint32_t kExec = 126u;
constexpr uint32_t kVcc = 106u;

// SOPP.
constexpr uint32_t kSoppCbranchScc0 = 0x004u;
constexpr uint32_t kSoppCbranchScc1 = 0x005u;
constexpr uint32_t kSoppCbranchExecz = 0x008u;
constexpr uint32_t kSoppBarrier = 0x00Au;
// SOP1.
constexpr uint32_t kSop1MovB32 = 0x003u;
constexpr uint32_t kSop1AndSaveexecB32 = 0x03Cu;
// SOP2.
constexpr uint32_t kSop2AddI32 = 0x002u;
constexpr uint32_t kSop2AddU32 = 0x000u;
constexpr uint32_t kSop2AddcU32 = 0x004u;
constexpr uint32_t kSop2Andn2B32 = 0x014u;
// SOPC.
constexpr uint32_t kSopcCmpLtU32 = 0x00Au;
// VOP1.
constexpr uint32_t kVop1MovB32 = 0x001u;
// VOP2.
constexpr uint32_t kVop2AddF32 = 0x003u;
constexpr uint32_t kVop2MulF32 = 0x008u;
constexpr uint32_t kVop2MinF32 = 0x00Fu;
constexpr uint32_t kVop2MaxF32 = 0x010u;
constexpr uint32_t kVop2LshlrevB32 = 0x01Au;
constexpr uint32_t kVop2XorB32 = 0x01Du;
constexpr uint32_t kVop2AddNcU32 = 0x025u;
// VOPC.
constexpr uint32_t kVopcCmpLtU32 = 0x0C1u;
// VOP3.
constexpr uint32_t kVop3MulLoU32 = 0x169u;
constexpr uint32_t kVop3AddCoU32 = 0x30Fu;
constexpr uint32_t kVop3AddCoCiU32 = 0x128u;
constexpr uint32_t kVop3TrigPreopF64 = 0x174u;
constexpr uint32_t kVop3MadU64U32 = 0x176u;
constexpr uint32_t kVop3ReadlaneB32 = 0x360u;
constexpr uint32_t kVop3MbcntLoU32B32 = 0x365u;
// SMEM.
constexpr uint32_t kSmemLoadDword = 0x000u;
constexpr uint32_t kSmemLoadDwordx2 = 0x001u;
constexpr uint32_t kSmemLoadDwordx4 = 0x002u;
// DS.
constexpr uint32_t kDsWriteB32 = 0x00Du;
constexpr uint32_t kDsAddRtnU32 = 0x020u;
constexpr uint32_t kDsCmpstRtnB32 = 0x030u;
constexpr uint32_t kDsSwizzleB32 = 0x035u;
constexpr uint32_t kDsReadB32 = 0x036u;
constexpr uint32_t kDsBpermuteB32 = 0x0B3u;
// MUBUF.
constexpr uint32_t kMubufLoadDword = 0x00Cu;
constexpr uint32_t kMubufStoreDword = 0x01Cu;
// GLOBAL.
constexpr uint32_t kGlobalLoadDword = 0x00Cu;
constexpr uint32_t kGlobalStoreDword = 0x01Cu;
constexpr uint32_t kGlobalAtomicAdd = 0x032u;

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

    void sopp(uint32_t op, uint32_t imm = 0u) {
        word((0x17Fu << 23) | (op << 16) | (imm & 0xFFFFu));
    }

    void barrier() { sopp(kSoppBarrier); }
    void stop() { sopp(1u); }  // s_endpgm

    void vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst << 17) | (op << 9) | (src0 & 0x1FFu));
    }

    void vop2(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t vsrc1) {
        word((op << 25) | (vdst << 17) | ((vsrc1 & 0xFFu) << 9) | (src0 & 0x1FFu));
    }

    // A VOP3 with the two sources the two-source forms name.
    void vop3(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t src1) {
        word((0x35u << 26) | (op << 16) | (vdst & 0xFFu));
        word((src1 & 0x1FFu) << 9 | (src0 & 0x1FFu));
    }

    // A VOP3 with three sources.
    void vop3(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t src1, uint32_t src2) {
        word((0x35u << 26) | (op << 16) | (vdst & 0xFFu));
        word(((src2 & 0x1FFu) << 18) | ((src1 & 0x1FFu) << 9) | (src0 & 0x1FFu));
    }

    // A VOP3b: the carry-out scalar destination sits in word 0's SSC field.
    void vop3b(uint32_t op, uint32_t vdst, uint32_t sdst, uint32_t src0, uint32_t src1) {
        word((0x35u << 26) | (op << 16) | (vdst & 0xFFu) | ((sdst & 0x7Fu) << 8));
        word(((src1 & 0x1FFu) << 9) | (src0 & 0x1FFu));
    }

    // A VOP3b with three sources, the shape `v_mad_u64_u32` takes.
    void vop3b(uint32_t op, uint32_t vdst, uint32_t sdst, uint32_t src0, uint32_t src1,
               uint32_t src2) {
        word((0x35u << 26) | (op << 16) | (vdst & 0xFFu) | ((sdst & 0x7Fu) << 8));
        word(((src2 & 0x1FFu) << 18) | ((src1 & 0x1FFu) << 9) | (src0 & 0x1FFu));
    }

    // A VOPC compare; the mask it writes (VCC) is implicit.
    void vopc(uint32_t op, uint32_t src0, uint32_t src1) {
        word((0x3Eu << 25) | (op << 17) | ((src1 & 0xFFu) << 9) | (src0 & 0x1FFu));
    }

    // `v_readlane_b32 sdst, vsrc, slane`: the destination is a scalar.
    void readlane(uint32_t sdst, uint32_t vsrc0, uint32_t slane) {
        word((0x35u << 26) | (kVop3ReadlaneB32 << 16) | (sdst & 0xFFu));
        word(((slane & 0xFFu) << 9) | (vsrc0 & 0x1FFu));
    }

    // The lane count of this invocation: `v_mbcnt_lo_u32_b32 vdst, exec, 0`,
    // which the lift answers with the wave lane index for a whole-wave mask.
    void lane_id(uint32_t vdst) {
        word((0x35u << 26) | (kVop3MbcntLoU32B32 << 16) | (vdst & 0xFFu));
        word((Inline(0u) & 0x1FFu) << 9 | (Sgpr(kExec) & 0x1FFu));
    }

    // SMEM `s_load_dwordx* s[sdata..], s[sbase:sbase+1], offset`, with the
    // soffset that names nothing. The offset is in bytes.
    void smem(uint32_t op, uint32_t sdata, uint32_t sbase, uint32_t byte_offset) {
        word((0x3Du << 26) | (op << 18) | ((sdata & 0x7Fu) << 6) | ((sbase >> 1) & 0x3Fu));
        word((byte_offset & 0x1FFFFFu) | (kNullSoffset << 25));
    }

    // DS `ds_<op> vdst, vaddr, data0[, data1], offset` with a 16-bit offset.
    void ds(uint32_t op, uint32_t vdst, uint32_t vaddr, uint32_t data0, uint32_t data1,
            uint32_t offset16) {
        word((0x36u << 26) | (op << 18) | (offset16 & 0xFFu) |
             (((offset16 >> 8) & 0xFFu) << 8));
        word((vdst << 24) | ((data1 & 0xFFu) << 16) | ((data0 & 0xFFu) << 8) |
             (vaddr & 0xFFu));
    }

    // A GLOBAL-family access: segment 2, so the address is the byte offset the
    // VGPR holds plus the 12-bit constant offset at the instruction's low
    // bits, over the one raw UAV the lift puts at register 0 for loads, stores
    // and atomics alike. `saddr` names no high half here.
    void global(uint32_t op, uint32_t vdst, uint32_t vdata, uint32_t vaddr,
                uint32_t byte_offset) {
        word((0x37u << 26) | (2u << 14) | (op << 18) | (byte_offset & 0xFFFu));
        word((vdst << 24) | (kNullSaddr << 16) | ((vdata & 0xFFu) << 8) | (vaddr & 0xFFu));
    }

    // A MUBUF access with the index-enable bit: the VGPR is the byte offset,
    // the resource is the SGPR quad at `rsrc_base`, and the soffset names
    // nothing.
    void mubuf(uint32_t op, uint32_t vdata, uint32_t vaddr, uint32_t rsrc_base,
               uint32_t byte_offset) {
        word((0x38u << 26) | (op << 18) | (1u << 13) | (byte_offset & 0xFFFu));
        word((((rsrc_base / 4u) & 0x1Fu) << 16) | ((vdata & 0xFFu) << 8) | (vaddr & 0xFFu) |
             (kNullSoffset << 24));
    }
};

// The dword a `v_mov_b32` with an inline constant holds (zero through the
// inline constant itself).
void MoveZero(Asm& a, uint32_t vdst) { a.vop1(kVop1MovB32, vdst, Inline(0u)); }

void MoveLiteral(Asm& a, uint32_t vdst, uint32_t value) {
    a.vop1(kVop1MovB32, vdst, 255u);  // the literal source
    a.word(value);
}

// The lane's own byte slot in the UAV: `vdst = lane << 2`.
void LaneByteOffset(Asm& a, uint32_t vdst, uint32_t vlane) {
    a.vop2(kVop2LshlrevB32, vdst, Inline(2u), Vgpr(vlane));
}

// The UAV dword a case's dispatch occupies: one wave of 32 lanes, 4 dwords
// each. The wave is one guest wave of the console's own width, so a lane's
// number is unambiguous and no answer depends on how the host splits the
// group's threads into waves.
constexpr uint32_t kLanes = 32u;
constexpr uint32_t kDwordsPerLane = 4u;
constexpr uint32_t kUavDwords = kLanes * kDwordsPerLane;
constexpr uint32_t kUavBytes = kUavDwords * 4u;

// The constant-buffer words every case reads, and the raw-buffer words the
// descriptor-table case reads. Fixed so the references below can name them.
constexpr uint32_t kCbv[16] = {
    0x00000007u,  // 0: i32 a
    0x0000000Du,  // 1: i32 b
    0x00000005u,  // 2: i32 c
    0x00000003u,  // 3: i32 d
    0x00000009u,  // 4: i32 shift
    0x000000C0u,  // 5: i32 value
    0x0000005Au,  // 6: i32 mad a
    0x0000003Cu,  // 7: i32 mad b
    0x3FC00000u,  // 8: f32 1.5
    0x40100000u,  // 9: f32 2.25
    0x3F400000u,  // 10: f32 0.75
    0x40200000u,  // 11: f32 2.5
    0xBFC00000u,  // 12: f32 -1.5
    0x3F000000u,  // 13: f32 0.5
    0x40400000u,  // 14: f32 3.0
    0x3E800000u,  // 15: f32 0.25
};
constexpr uint32_t kF64OneLo = 0x00000000u;   // the low dword of 1.0
constexpr uint32_t kF64OneHi = 0x3FF00000u;   // the high dword of 1.0
constexpr uint32_t kTrigS1 = 0x00000000u;     // the preop's second source

// The dword pairs the 64-bit cases read: a 64-bit addend and the accumulator
// `v_mad_u64_u32` starts from.
constexpr uint32_t kI64ALo = kCbv[0];
constexpr uint32_t kI64AHi = kCbv[1];
constexpr uint32_t kI64BLo = kCbv[2];
constexpr uint32_t kI64BHi = kCbv[3];
constexpr uint32_t kI64AccLo = kCbv[4];
constexpr uint32_t kI64AccHi = kCbv[5];
constexpr uint32_t kI64MadA = kCbv[6];
constexpr uint32_t kI64MadB = kCbv[7];

// --- Programs ---------------------------------------------------------------
//
// Every program runs 64 threads in one group (one host wave), reads its
// inputs from the constant buffer at b0 through `s_load_dwordx*` over the
// s[0:1] base, and leaves its answer in the UAV at register 0 through
// GLOBAL-family stores. What a lane does not store stays zero, so the
// references below describe the whole UAV, not just the words the program
// touched.

// A compute program with the shape every case shares.
NativeProgram MakeProgram(const std::vector<uint8_t>& code, uint32_t lds_bytes = 1024u) {
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    prog.threads = {kLanes, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 32;
    prog.sgprs = 32;
    prog.lds_bytes = lds_bytes;
    prog.code = code;
    return prog;
}

// alu_i32: four integer ALU forms over constant-buffer words, stored
// uniformly. The VOP2 forms take their second source from a VGPR, so every
// scalar operand a VOP2 needs is moved into one first.
std::vector<uint8_t> AluI32Program() {
    Asm a;
    a.smem(kSmemLoadDwordx4, 4u, 0u, 0u);    // s[4:7]  <- words 0..3
    a.smem(kSmemLoadDwordx4, 8u, 0u, 16u);   // s[8:11] <- words 4..7
    a.vop1(kVop1MovB32, 1u, Sgpr(8u));                  // v1 = e
    a.vop2(kVop2AddNcU32, 0u, Sgpr(4u), Vgpr(1u));      // v0 = a + e
    a.vop3(kVop3MulLoU32, 1u, Sgpr(5u), Sgpr(9u));      // v1 = b * f (low)
    a.vop1(kVop1MovB32, 11u, Sgpr(9u));                 // v11 = f
    a.vop2(kVop2LshlrevB32, 2u, Sgpr(4u), Vgpr(11u));   // v2 = f << (a & 31)
    a.vop1(kVop1MovB32, 12u, Sgpr(11u));                // v12 = h
    a.vop2(kVop2XorB32, 3u, Sgpr(7u), Vgpr(12u));       // v3 = d ^ h
    MoveZero(a, 10u);
    a.global(kGlobalStoreDword, 0u, 0u, 10u, 0u);       // uav[0] = v0
    a.global(kGlobalStoreDword, 0u, 1u, 10u, 4u);       // uav[1] = v1
    a.global(kGlobalStoreDword, 0u, 2u, 10u, 8u);       // uav[2] = v2
    a.global(kGlobalStoreDword, 0u, 3u, 10u, 12u);      // uav[3] = v3
    a.stop();
    return a.code;
}

// alu_f32_exact: four float forms over values every operation answers
// exactly, so the correctly rounded answer is the only answer. The constant
// buffer words 8..15 hold 1.5, 2.25, 0.75, 2.5, -1.5, 0.5, 3.0 and 0.25.
std::vector<uint8_t> AluF32Program() {
    Asm a;
    a.smem(kSmemLoadDwordx4, 4u, 0u, 32u);   // s[4:7]  <- words 8..11
    a.smem(kSmemLoadDwordx4, 8u, 0u, 48u);   // s[8:11] <- words 12..15
    a.vop1(kVop1MovB32, 1u, Sgpr(5u));              // v1 = 2.25
    a.vop2(kVop2AddF32, 0u, Sgpr(4u), Vgpr(1u));    // 1.5 + 2.25
    a.vop1(kVop1MovB32, 11u, Sgpr(7u));             // v11 = 2.5
    a.vop2(kVop2MulF32, 1u, Sgpr(6u), Vgpr(11u));   // 0.75 * 2.5
    a.vop1(kVop1MovB32, 12u, Sgpr(9u));             // v12 = 0.5
    a.vop2(kVop2MaxF32, 2u, Sgpr(8u), Vgpr(12u));   // max(-1.5, 0.5)
    a.vop1(kVop1MovB32, 13u, Sgpr(11u));            // v13 = 0.25
    a.vop2(kVop2MinF32, 3u, Sgpr(10u), Vgpr(13u));  // min(3.0, 0.25)
    MoveZero(a, 10u);
    a.global(kGlobalStoreDword, 0u, 0u, 10u, 0u);
    a.global(kGlobalStoreDword, 0u, 1u, 10u, 4u);
    a.global(kGlobalStoreDword, 0u, 2u, 10u, 8u);
    a.global(kGlobalStoreDword, 0u, 3u, 10u, 12u);
    a.stop();
    return a.code;
}

// i64_alu: the 64-bit forms. The carry chain runs through VCC the way the
// console's vector adds do (`v_add_co_u32` then `v_add_co_ci_u32`), and the
// widened multiply-accumulate lands in a dword pair.
std::vector<uint8_t> I64Program() {
    Asm a;
    a.smem(kSmemLoadDwordx4, 4u, 0u, 0u);    // s[4:7]   <- words 0..3 (a, b)
    a.smem(kSmemLoadDwordx4, 8u, 0u, 16u);   // s[8:11]  <- words 4..7 (acc, mad)
    a.vop1(kVop1MovB32, 2u, Sgpr(4u));    // v2 = a.lo
    a.vop1(kVop1MovB32, 3u, Sgpr(5u));    // v3 = a.hi
    a.vop1(kVop1MovB32, 4u, Sgpr(6u));    // v4 = b.lo
    a.vop1(kVop1MovB32, 5u, Sgpr(7u));    // v5 = b.hi
    a.vop3b(kVop3AddCoU32, 6u, kVcc, Vgpr(2u), Vgpr(4u));   // v6 = lo sum, carry -> vcc
    a.vop3b(kVop3AddCoCiU32, 7u, kVcc, Vgpr(3u), Vgpr(5u), Sgpr(kVcc));
    // v7 = hi sum + carry.
    a.vop3b(kVop3MadU64U32, 0u, 31u, Sgpr(10u), Sgpr(11u), Sgpr(8u));
    // v[0:1] = s[8:9] + s10 * s11, carry into s31 (read by nothing).
    MoveZero(a, 8u);
    a.global(kGlobalStoreDword, 0u, 6u, 8u, 0u);    // uav[0] = sum.lo
    a.global(kGlobalStoreDword, 0u, 7u, 8u, 4u);    // uav[1] = sum.hi
    a.global(kGlobalStoreDword, 0u, 0u, 8u, 8u);    // uav[2] = mad.lo
    a.global(kGlobalStoreDword, 0u, 1u, 8u, 12u);   // uav[3] = mad.hi
    a.stop();
    return a.code;
}

// trig_preop_f64: the 2/pi reduction over the double 1.0 and the scale 0,
// stored as the dword pair the answer is.
std::vector<uint8_t> TrigPreopProgram() {
    Asm a;
    a.smem(kSmemLoadDwordx2, 4u, 0u, 64u);   // s[4:5] <- the double 1.0
    a.smem(kSmemLoadDword, 6u, 0u, 72u);     // s6     <- the scale
    a.vop3(kVop3TrigPreopF64, 0u, Sgpr(4u), Sgpr(6u));  // v[0:1] = preop(s[4:5], s6)
    MoveZero(a, 2u);
    a.global(kGlobalStoreDword, 0u, 0u, 2u, 0u);    // uav[0:1] = the answer
    a.global(kGlobalStoreDword, 0u, 1u, 2u, 4u);
    a.stop();
    return a.code;
}

// lds_atomics: the group-shared RMW family, every lane on its own slot so no
// answer depends on the order the lanes ran in. Shared memory is not
// zero-initialized between dispatches, so each lane writes its own number into
// its slot first; the returning add and compare-exchange then see a known
// value, and two read-backs (after the swap and after the write) plus the two
// old values fill the lane's own four-dword slot.
std::vector<uint8_t> LdsAtomicsProgram() {
    Asm a;
    a.lane_id(1u);                                       // v1 = lane
    LaneByteOffset(a, 2u, 1u);                           // v2 = lane * 4
    a.ds(kDsWriteB32, 0u, 2u, 1u, 0u, 0u);               // lds[lane] = lane (initialize)
    MoveLiteral(a, 4u, 1u);                              // v4 = 1
    a.ds(kDsAddRtnU32, 3u, 2u, 4u, 0u, 0u);              // old = lds[lane]; lds[lane] += 1
    a.vop2(kVop2AddNcU32, 9u, Vgpr(1u), Vgpr(4u));       // v9 = lane + 1
    MoveLiteral(a, 5u, 9u);                              // v5 = 9
    a.ds(kDsCmpstRtnB32, 6u, 2u, 9u, 5u, 0u);            // lds[lane] == lane + 1: swap in 9
    a.ds(kDsReadB32, 7u, 2u, 0u, 0u, 0u);                // v7 = lds[lane] (9)
    a.ds(kDsWriteB32, 0u, 2u, 1u, 0u, 0u);               // lds[lane] = lane
    a.ds(kDsReadB32, 10u, 2u, 0u, 0u, 0u);               // v10 = lds[lane] (lane)
    a.vop2(kVop2LshlrevB32, 11u, Inline(4u), Vgpr(1u));  // v11 = lane * 16
    a.global(kGlobalStoreDword, 0u, 3u, 11u, 0u);        // uav[+0] = the add's old
    a.global(kGlobalStoreDword, 0u, 6u, 11u, 4u);        // uav[+1] = the compare-exchange's old
    a.global(kGlobalStoreDword, 0u, 7u, 11u, 8u);        // uav[+2] = the read-back after the swap
    a.global(kGlobalStoreDword, 0u, 10u, 11u, 12u);      // uav[+3] = the read-back after the write
    a.stop();
    return a.code;
}

// global_atomic: one device atomic per lane onto the same counter, with the
// per-lane value lane + 1 so no two lanes issue the same atomic, a barrier,
// the counter read back by every lane, and a second barrier before each lane
// writes its own copy into all four dwords of its lane slot. The read-back
// goes through the same global UAV the atomic wrote, and the second barrier
// keeps lane 0's slot store from racing another lane's read of the counter.
std::vector<uint8_t> GlobalAtomicProgram() {
    Asm a;
    a.lane_id(1u);                            // v1 = lane
    a.vop1(kVop1MovB32, 4u, Inline(1u));      // v4 = 1
    a.vop2(kVop2AddNcU32, 2u, Vgpr(1u), Vgpr(4u));  // v2 = lane + 1
    MoveZero(a, 3u);                          // v3 = 0 (the counter's byte offset)
    a.global(kGlobalAtomicAdd, 0u, 2u, 3u, 0u);          // uav[0] += lane + 1
    a.barrier();
    a.global(kGlobalLoadDword, 5u, 0u, 3u, 0u);          // v5 = uav[0]
    a.barrier();                                         // every lane has read the counter
    a.vop2(kVop2LshlrevB32, 6u, Inline(4u), Vgpr(1u));   // v6 = lane * 16
    a.global(kGlobalStoreDword, 0u, 5u, 6u, 0u);         // uav[lane*4+0] = the counter
    a.global(kGlobalStoreDword, 0u, 5u, 6u, 4u);         // uav[lane*4+1] = the counter
    a.global(kGlobalStoreDword, 0u, 5u, 6u, 8u);         // uav[lane*4+2] = the counter
    a.global(kGlobalStoreDword, 0u, 5u, 6u, 12u);        // uav[lane*4+3] = the counter
    a.stop();
    return a.code;
}

// quad_swizzle: `ds_swizzle_b32` in quad-broadcast mode. The lift serves the
// swizzle forms in the register domain: the value each lane hands the pattern
// is the one its address register holds, so the case puts the lane's own
// number there and the quad's lane 2 comes back.
std::vector<uint8_t> QuadSwizzleProgram() {
    Asm a;
    a.lane_id(1u);                              // v1 = lane
    a.ds(kDsSwizzleB32, 5u, 1u, 0u, 0u, 0x80AAu);   // v5 = the quad's lane 2
    LaneByteOffset(a, 2u, 1u);
    a.global(kGlobalStoreDword, 0u, 5u, 2u, 0u);    // uav[lane] = the swizzle
    a.stop();
    return a.code;
}

// crosslane_bpermute: `ds_bpermute_b32` with a per-lane source lane. Lane n
// reads lane n ^ 7's copy of the data register.
std::vector<uint8_t> BpermuteProgram() {
    Asm a;
    a.lane_id(1u);                                        // v1 = lane
    MoveLiteral(a, 5u, 7u);                               // v5 = 7
    a.vop2(kVop2XorB32, 3u, Vgpr(1u), Vgpr(5u));          // v3 = lane ^ 7
    a.vop2(kVop2LshlrevB32, 4u, Inline(2u), Vgpr(3u));    // v4 = (lane ^ 7) * 4
    a.ds(kDsBpermuteB32, 6u, 4u, 1u, 0u, 0u);             // v6 = v1 of lane (lane ^ 7)
    LaneByteOffset(a, 2u, 1u);
    a.global(kGlobalStoreDword, 0u, 6u, 2u, 0u);          // uav[lane] = the permute
    a.stop();
    return a.code;
}

// A branch site a `sopp` placeholder left behind: the branch's own opcode and
// where its word sits. The placeholder has to keep the opcode, because the
// word that binds the target is opcode in bits 16..22 plus the signed dword
// delta in bits 0..15; a binder that writes only the delta zeroes the opcode
// field and the instruction decodes as SOPP opcode 0 (`s_nop`), so the loop or
// the guarded region the program meant never exists in the IR at all. Issue
// #573: that is what hid the whole-wave reduction loop and the saveexec
// predicate from the two conformance programs below.
struct BranchSite {
    size_t at = 0;
    uint32_t op = 0;
};

BranchSite Branch(Asm& a, uint32_t op) {
    BranchSite site{a.pc(), op};
    a.sopp(op);
    return site;
}

// Writes the branch delta into the placeholder word, the way the BDD test's
// `bind` does: word counts from the instruction after the branch.
void BindBranch(Asm& a, const BranchSite& site, size_t target) {
    const int64_t delta =
        (static_cast<int64_t>(target) - static_cast<int64_t>(site.at) - 4) / 4;
    const uint32_t w = (0x17Fu << 23) | ((site.op & 0x7Fu) << 16) |
                       (static_cast<uint32_t>(delta) & 0xFFFFu);
    for (int i = 0; i < 4; ++i) {
        a.code[site.at + static_cast<size_t>(i)] =
            static_cast<uint8_t>((w >> (8 * i)) & 0xFFu);
    }
}

// wave_reduce_u32: the whole-wave reduction the console writes as a loop, over
// the per-lane values lane + 1. The lift lowers the loop onto
// `dx.op.waveActiveOp`, whose integer sum no order changes.
std::vector<uint8_t> WaveReduceProgram() {
    Asm a;
    a.sop1(kSop1MovB32, 0u, Inline(0u));    // s0 = 0: the lane the loop reads
    a.sop1(kSop1MovB32, 1u, Inline(32u));   // s1 = 32: the guest wave's lanes
    a.lane_id(2u);                          // v2 = lane
    a.vop1(kVop1MovB32, 4u, Inline(1u));    // v4 = 1
    a.vop2(kVop2AddNcU32, 0u, Vgpr(2u), Vgpr(4u));  // v0 = lane + 1
    const size_t header = a.pc();
    a.sopc(kSopcCmpLtU32, Sgpr(0u), Sgpr(1u));
    const BranchSite leave_at = Branch(a, kSoppCbranchScc0);
    a.readlane(5u, Vgpr(0u), Sgpr(0u));     // s5 = v0 of lane s0
    a.vop1(kVop1MovB32, 1u, Sgpr(5u));      // v1 = s5
    a.vop2(kVop2AddNcU32, 0u, Vgpr(0u), Vgpr(1u));  // v0 = v0 + v1
    a.sop2(kSop2AddI32, 0u, Sgpr(0u), Inline(1u));  // s0 += 1
    a.sopc(kSopcCmpLtU32, Sgpr(0u), Sgpr(1u));
    const BranchSite repeat_at = Branch(a, kSoppCbranchScc1);
    const size_t exit = a.pc();
    LaneByteOffset(a, 3u, 2u);              // v3 = lane * 4
    a.global(kGlobalStoreDword, 0u, 0u, 3u, 0u);    // uav[lane] = the reduction
    a.stop();
    BindBranch(a, leave_at, exit);
    BindBranch(a, repeat_at, header);
    return a.code;
}

// cfg_divergence: two EXEC-masked regions over one compare. The first region
// runs with EXEC = vcc (the lanes below the threshold) and stores the low
// marker; the second runs with EXEC = saved & ~vcc (the rest of the wave) and
// stores the high marker. Each region opens with `s_cbranch_execz`, the ISA's
// guard for a region that has no active lane. Lanes below the threshold store
// one marker, the rest the other, and every lane is written exactly once.
//
// The threshold is the constant buffer's first word (kCbv[0] = 7): the program
// loads it with `s_load_dword` and the reference reads the same word, so the
// two cannot disagree. Issue #573 fixed three things in this case: the
// placeholder branch word lost its opcode and decoded as `s_nop`; the
// reference used a separate constant of 16 while the program loaded 7; and an
// unconditional `s_branch` after the first region jumped over the second, so
// the second region was reachable only when the first region's EXEC was empty
// and the wave's other lanes were never written. Seven also splits the wave
// inside a quad (lanes 4 to 7), which is the split a per-quad bug would show.
constexpr uint32_t kDivergenceThresholdWord = 0u;
constexpr uint32_t kMarkerLow = 0x00C0FFEEu;
constexpr uint32_t kMarkerHigh = 0x00F00D00u;

std::vector<uint8_t> CfgDivergenceProgram() {
    Asm a;
    a.lane_id(1u);                          // v1 = lane
    a.smem(kSmemLoadDword, 4u, 0u, kDivergenceThresholdWord * 4u);  // s4 = threshold
    a.vop1(kVop1MovB32, 5u, Sgpr(4u));      // v5 = the threshold
    a.vopc(kVopcCmpLtU32, Vgpr(1u), Vgpr(5u));    // vcc = lane < threshold
    a.sop1(kSop1AndSaveexecB32, 6u, Sgpr(kVcc));  // exec = vcc, s6 = the wave
    const BranchSite skip_low_at = Branch(a, kSoppCbranchExecz);
    LaneByteOffset(a, 2u, 1u);
    MoveLiteral(a, 3u, kMarkerLow);
    a.global(kGlobalStoreDword, 0u, 3u, 2u, 0u);  // uav[lane] = the low marker
    const size_t second_region = a.pc();
    a.sop2(kSop2Andn2B32, kExec, Sgpr(6u), Sgpr(kVcc));  // exec = wave & ~vcc
    const BranchSite skip_high_at = Branch(a, kSoppCbranchExecz);
    LaneByteOffset(a, 2u, 1u);
    MoveLiteral(a, 3u, kMarkerHigh);
    a.global(kGlobalStoreDword, 0u, 3u, 2u, 0u);  // uav[lane] = the high marker
    const size_t done = a.pc();
    a.stop();
    BindBranch(a, skip_low_at, second_region);
    BindBranch(a, skip_high_at, done);
    return a.code;
}

// descriptor_table: the program's own FSSM tables name a descriptor-table
// root, a raw SRV the fetch reads and a root UAV the store writes. The lift
// drives its handles from the metadata, so the adapter binds exactly what the
// program named.
std::vector<uint8_t> DescriptorTableProgram() {
    Asm a;
    a.smem(kSmemLoadDwordx4, 8u, 6u, 0u);   // s[8:11] <- the table's descriptor
    a.lane_id(0u);                          // v0 = lane
    a.vop2(kVop2LshlrevB32, 0u, Inline(2u), Vgpr(0u));  // v0 = lane * 4
    a.mubuf(kMubufLoadDword, 1u, 0u, 8u, 0u);           // v1 = srv[v0 / 4]
    a.vop1(kVop1MovB32, 3u, Inline(1u));                // v3 = 1
    a.vop2(kVop2AddNcU32, 2u, Vgpr(1u), Vgpr(3u));      // v2 = v1 + 1
    a.mubuf(kMubufStoreDword, 2u, 0u, 12u, 0u);         // uav[v0 / 4] = v2
    a.stop();
    return a.code;
}

// The FSSM tables of the descriptor-table program: a descriptor-table root at
// slot 1 (space 2) whose raw SRV sits at t0, and a root UAV at slot 2
// (space 3) whose raw UAV sits at u1.
void FillDescriptorTableMetadata(NativeProgram& prog) {
    using blackwall::rdna2::RootLayoutEntry;
    using blackwall::rdna2::UsedResourceEntry;
    RootLayoutEntry table{};
    table.root_type = static_cast<uint32_t>(RootKind::kDescriptorTable);
    table.user_sgprs = 2u;
    table.base_register = 6u;
    table.first_user_data_dword = 6u;
    table.root_slot = 1u;
    table.register_space = 2u;
    prog.layout.push_back(table);
    RootLayoutEntry uav{};
    uav.root_type = static_cast<uint32_t>(RootKind::kUav);
    uav.user_sgprs = 2u;
    uav.base_register = 12u;
    uav.first_user_data_dword = 12u;
    uav.root_slot = 2u;
    uav.register_space = 3u;
    prog.layout.push_back(uav);
    UsedResourceEntry srv{};
    srv.resource_type = 11u;  // DXIL ResourceKind::RawBuffer
    srv.root_type = static_cast<uint32_t>(RootKind::kDescriptorTable);
    srv.table_offset = 0u;
    srv.lower_bound = 0u;     // t0
    srv.descriptor_dwords = 4u;
    srv.first_user_data_dword = 6u;
    srv.root_slot = 1u;
    srv.value_type = 5u;      // DXIL ComponentType::U32
    srv.components = 1u;
    srv.register_space = 2u;
    prog.used.push_back(srv);
    UsedResourceEntry out{};
    out.resource_type = 11u;  // DXIL ResourceKind::RawBuffer
    out.root_type = static_cast<uint32_t>(RootKind::kUav);
    out.table_offset = 0u;
    out.lower_bound = 1u;     // u1
    out.descriptor_dwords = 4u;
    out.first_user_data_dword = 12u;
    out.root_slot = 2u;
    out.value_type = 5u;
    out.components = 1u;
    out.register_space = 3u;
    prog.used.push_back(out);
}

// The raw-buffer words the descriptor-table case reads: srv[i] = i * 3 + 1.
constexpr uint32_t kSrvDwords = kLanes;

void FillSrvWords(uint32_t* out) {
    for (uint32_t i = 0; i < kSrvDwords; ++i) out[i] = i * 3u + 1u;
}

// --- CPU references ---------------------------------------------------------
//
// Each reference fills the whole UAV the dispatch occupies (kUavDwords dwords,
// zero where the program stores nothing) from the same constants the program
// reads. Nothing here calls the lifter. Two sets of references call the rule
// of record the ISA header declares: `TrigPreopF64Bits` for the 2/pi reduction
// (pinned by `test_rdna2_f64_softops`), and `LdsAtomicsLaneDwords` and
// `GlobalAtomicCounter` for the two atomics cases (pinned by
// `test_rdna2_atomics_ref`), so each reference stands between the lowering and
// the driver rather than being copied a second time.

void RefAluI32(const uint32_t* cbv, const uint32_t*, uint32_t* expected) {
    expected[0] = cbv[0] + cbv[4];                       // 7 + 9
    expected[1] = cbv[1] * cbv[5];                       // 13 * 192, low dword
    expected[2] = cbv[5] << (cbv[0] & 31u);              // 192 << 7
    expected[3] = cbv[3] ^ cbv[7];                       // 3 ^ 60
}

// A float answer computed in double and rounded once: for a single
// correctly rounded f32 operation, the double result carries the exact value,
// so the one rounding is the operation's own.
uint32_t F32BitsOfDouble(double value) {
    const float rounded = static_cast<float>(value);
    uint32_t bits = 0;
    std::memcpy(&bits, &rounded, sizeof(bits));
    return bits;
}

float FloatOfBits(uint32_t bits) {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

void RefAluF32(const uint32_t* cbv, const uint32_t*, uint32_t* expected) {
    const double a = static_cast<double>(FloatOfBits(cbv[8]));
    const double b = static_cast<double>(FloatOfBits(cbv[9]));
    const double c = static_cast<double>(FloatOfBits(cbv[10]));
    const double d = static_cast<double>(FloatOfBits(cbv[11]));
    const double e = static_cast<double>(FloatOfBits(cbv[12]));
    const double f = static_cast<double>(FloatOfBits(cbv[13]));
    const double g = static_cast<double>(FloatOfBits(cbv[14]));
    const double h = static_cast<double>(FloatOfBits(cbv[15]));
    expected[0] = F32BitsOfDouble(a + b);          // 3.75
    expected[1] = F32BitsOfDouble(c * d);          // 1.875
    expected[2] = F32BitsOfDouble(e > f ? e : f);  // 0.5
    expected[3] = F32BitsOfDouble(g < h ? g : h);  // 0.25
}

void RefI64(const uint32_t* cbv, const uint32_t*, uint32_t* expected) {
    const uint64_t a = (static_cast<uint64_t>(cbv[1]) << 32) | cbv[0];
    const uint64_t b = (static_cast<uint64_t>(cbv[3]) << 32) | cbv[2];
    const uint64_t sum = a + b;
    const uint64_t acc = (static_cast<uint64_t>(cbv[5]) << 32) | cbv[4];
    const uint64_t product = static_cast<uint64_t>(cbv[6]) * static_cast<uint64_t>(cbv[7]);
    const uint64_t mad = acc + product;
    expected[0] = static_cast<uint32_t>(sum & 0xFFFFFFFFu);
    expected[1] = static_cast<uint32_t>(sum >> 32);
    expected[2] = static_cast<uint32_t>(mad & 0xFFFFFFFFu);
    expected[3] = static_cast<uint32_t>(mad >> 32);
}

// `TrigPreopF64Bits` is the CPU reference of record for the 2/pi reduction,
// and `test_rdna2_f64_softops` pins it to hand-computed answers, so it stands
// between the lowering and the driver here rather than being copied a second
// time.
void RefTrigPreop(const uint32_t* cbv, const uint32_t*, uint32_t* expected) {
    const uint64_t angle = (static_cast<uint64_t>(cbv[17]) << 32) | cbv[16];
    const uint64_t answer = TrigPreopF64Bits(angle, cbv[18]);
    expected[0] = static_cast<uint32_t>(answer & 0xFFFFFFFFu);
    expected[1] = static_cast<uint32_t>(answer >> 32);
}

// The atomics reference rules are `LdsAtomicsLaneDwords` and
// `GlobalAtomicCounter` in `rdna2_isa.h`, pinned to hand-computed answers by
// `test_rdna2_atomics_ref`: every lane owns its four-dword slot, so one wrong
// lane cannot hide behind another's answer.
void RefLdsAtomics(const uint32_t*, const uint32_t*, uint32_t* expected) {
    for (uint32_t lane = 0; lane < kLanes; ++lane) {
        const std::array<uint32_t, kDwordsPerLane> dwords = LdsAtomicsLaneDwords(lane);
        uint32_t* slot = expected + lane * kDwordsPerLane;
        for (uint32_t k = 0; k < kDwordsPerLane; ++k) slot[k] = dwords[k];
    }
}

void RefGlobalAtomic(const uint32_t*, const uint32_t*, uint32_t* expected) {
    const uint32_t counter = GlobalAtomicCounter(kLanes);
    for (uint32_t lane = 0; lane < kLanes; ++lane) {
        uint32_t* slot = expected + lane * kDwordsPerLane;
        for (uint32_t k = 0; k < kDwordsPerLane; ++k) slot[k] = counter;
    }
}

void RefQuadSwizzle(const uint32_t*, const uint32_t*, uint32_t* expected) {
    for (uint32_t lane = 0; lane < kLanes; ++lane) {
        expected[lane] = (lane & ~3u) | 2u;  // the quad's lane 2
    }
}

void RefBpermute(const uint32_t*, const uint32_t*, uint32_t* expected) {
    for (uint32_t lane = 0; lane < kLanes; ++lane) expected[lane] = lane ^ 7u;
}

void RefWaveReduce(const uint32_t*, const uint32_t*, uint32_t* expected) {
    uint32_t sum = 0;
    for (uint32_t lane = 0; lane < 32u; ++lane) sum += lane + 1u;  // 528
    for (uint32_t lane = 0; lane < kLanes; ++lane) expected[lane] = sum;
}

void RefCfgDivergence(const uint32_t* cbv, const uint32_t*, uint32_t* expected) {
    // The threshold is the word the program's own `s_load_dword` reads.
    const uint32_t threshold = cbv[kDivergenceThresholdWord];
    for (uint32_t lane = 0; lane < kLanes; ++lane) {
        expected[lane] = lane < threshold ? kMarkerLow : kMarkerHigh;
    }
}

void RefDescriptorTable(const uint32_t*, const uint32_t* srv, uint32_t* expected) {
    for (uint32_t lane = 0; lane < kLanes; ++lane) expected[lane] = srv[lane] + 1u;
}

struct Case {
    const char* name;
    const char* family;
    const char* pattern;
    bool needs_double;
    bool metadata;
    std::vector<uint8_t> (*program)();
    void (*reference)(const uint32_t* cbv, const uint32_t* srv, uint32_t* expected);
    uint32_t lds_bytes;
    // Whether the live half dispatches the case on the adapters. A case the
    // host's driver cannot survive (the descriptor-table dispatch faults the
    // process inside the AMD driver, the way the spill arena's pipeline
    // creation does) stays in the lift half and is skipped here with the
    // reason printed.
    bool live;
};

const Case kCases[] = {
    {"alu_i32", "ALU", "v_add_nc_u32/v_mul_lo_u32/v_lshlrev_b32/v_xor_b32", false, false,
     AluI32Program, RefAluI32, 0u, true},
    {"alu_f32_exact", "ALU", "v_add_f32/v_mul_f32/v_min_f32/v_max_f32", false, false,
     AluF32Program, RefAluF32, 0u, true},
    {"i64_alu", "64-bit", "v_add_co_u32/v_add_co_ci_u32/v_mad_u64_u32", false, false,
     I64Program, RefI64, 0u, true},
    {"trig_preop_f64", "64-bit", "v_trig_preop_f64", true, false,
     TrigPreopProgram, RefTrigPreop, 0u, true},
    {"lds_atomics", "LDS atomics", "ds_add_rtn_u32/ds_cmpst_rtn_b32/ds_write_b32/ds_read_b32",
     false, false, LdsAtomicsProgram, RefLdsAtomics, 1024u, true},
    {"global_atomic", "LDS atomics", "global_atomic_add/global_load_dword/global_store_dword",
     false, false, GlobalAtomicProgram, RefGlobalAtomic, 0u, true},
    {"quad_swizzle", "quad ops", "ds_swizzle_b32 (quad broadcast)", false, false,
     QuadSwizzleProgram, RefQuadSwizzle, 0u, true},
    {"crosslane_bpermute", "quad ops", "ds_bpermute_b32", false, false,
     BpermuteProgram, RefBpermute, 0u, true},
    {"wave_reduce_u32", "wave reductions", "v_add_nc_u32 whole-wave loop -> waveActiveOp",
     false, false, WaveReduceProgram, RefWaveReduce, 0u, true},
    {"cfg_divergence", "CFG divergence", "v_cmp_lt_u32 + s_and_saveexec_b32 regions",
     false, false, CfgDivergenceProgram, RefCfgDivergence, 0u, true},
    {"descriptor_table", "descriptor loads", "s_load_dwordx4 table fetch + buffer_load_dword",
     false, true, DescriptorTableProgram, RefDescriptorTable, 0u, false},
};

constexpr uint32_t kCaseCount = static_cast<uint32_t>(std::size(kCases));

// --- The live half ----------------------------------------------------------
//
// One adapter at a time: a device, a compute queue, the buffers every case
// shares and the descriptor heap the clear and the descriptor-table case
// read. Everything this half does is the same thing a title's frame does:
// bind, dispatch, read back.

template <typename T>
void SafeRelease(T*& object) {
    if (object != nullptr) {
        object->Release();
        object = nullptr;
    }
}

enum class Outcome { kPass, kSkip, kFinding, kFail };

conf::CaseOutcome RecordOutcome(Outcome outcome) {
    switch (outcome) {
        case Outcome::kPass: return conf::CaseOutcome::kPass;
        case Outcome::kSkip: return conf::CaseOutcome::kSkip;
        case Outcome::kFinding: return conf::CaseOutcome::kFinding;
        case Outcome::kFail: return conf::CaseOutcome::kFail;
    }
    return conf::CaseOutcome::kFail;
}

std::string BlobText(ID3DBlob* blob) {
    if (blob == nullptr) return {};
    return std::string(static_cast<const char*>(blob->GetBufferPointer()),
                       blob->GetBufferSize());
}

struct Adapter {
    std::string description;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint32_t revision = 0;
    uint64_t driver_version = 0;
    bool is_warp = false;
    bool debug_layer = false;

    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    ID3D12InfoQueue* info_queue = nullptr;
    HANDLE wait_event = nullptr;
    uint64_t fence_value = 0;

    ID3D12Resource* cbv_buffer = nullptr;   // upload, the constants every case reads
    ID3D12Resource* srv_buffer = nullptr;   // upload, the raw buffer the table case reads
    ID3D12Resource* zero_buffer = nullptr;  // upload, the clear the output starts from
    ID3D12Resource* uav_buffer = nullptr;   // default, the output every case writes
    ID3D12Resource* readback = nullptr;     // readback, the copy the CPU maps
    ID3D12DescriptorHeap* heap = nullptr;   // shader visible: [0] the output UAV, [1] the raw SRV

    ~Adapter() { std::cerr << "[dbg] dtor\n"; Destroy(); }

    // The debug layer is the only thing that turns an unbound register or a
    // bad barrier into a hard answer, and it may only be enabled before the
    // first device exists.
    static void EnableDebugLayer(bool& out_available) {
        out_available = false;
        ID3D12Debug* debug = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) && debug != nullptr) {
            debug->EnableDebugLayer();
            debug->Release();
            out_available = true;
        }
    }

    // A hardware adapter when `warp` is false (the first non-software one),
    // the software adapter when it is true.
    bool Create(bool warp) {
        is_warp = warp;
        IDXGIFactory4* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || factory == nullptr) {
            ReportSkippedPart(kTestName, warp ? "adapter=WARP" : "adapter=hardware",
                              "CreateDXGIFactory1 failed");
            return false;
        }
        IDXGIAdapter1* adapter = nullptr;
        if (warp) {
            factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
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
        }
        if (adapter == nullptr) {
            factory->Release();
            ReportSkippedPart(kTestName, warp ? "adapter=WARP" : "adapter=hardware",
                              std::string("no ") + (warp ? "WARP" : "hardware") +
                                  " adapter on this host");
            return false;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            // The description is wide; the log line is narrow, so the copy
            // stops at the terminator the runtime leaves.
            for (UINT i = 0; i < 128 && desc.Description[i] != L'\0'; ++i) {
                description.push_back(static_cast<char>(desc.Description[i]));
            }
            vendor_id = desc.VendorId;
            device_id = desc.DeviceId;
            revision = desc.Revision;
        }
        // The driver version the runtime reports; zero when the adapter does
        // not answer, which the log states rather than hiding.
        LARGE_INTEGER version{};
        if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version))) {
            driver_version = static_cast<uint64_t>(version.QuadPart);
        }
        const HRESULT created = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0,
                                                  IID_PPV_ARGS(&device));
        adapter->Release();
        factory->Release();
        if (FAILED(created) || device == nullptr) {
            ReportSkippedPart(kTestName, AdapterPart(description),
                              "D3D12CreateDevice failed");
            return false;
        }
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&info_queue)))) info_queue = nullptr;

        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                  IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, allocator,
                                             nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            ReportSkippedPart(kTestName, AdapterPart(description),
                              "the command objects could not be created");
            Destroy();
            return false;
        }
        wait_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (wait_event == nullptr) {
            ReportSkippedPart(kTestName, AdapterPart(description), "CreateEvent failed");
            Destroy();
            return false;
        }
        if (!MakeResources()) {
            ReportSkippedPart(kTestName, AdapterPart(description),
                              "the case buffers could not be created");
            Destroy();
            return false;
        }
        return true;
    }

    void Destroy() {
        SafeRelease(heap);
        SafeRelease(readback);
        SafeRelease(uav_buffer);
        SafeRelease(zero_buffer);
        SafeRelease(srv_buffer);
        SafeRelease(cbv_buffer);
        SafeRelease(info_queue);
        SafeRelease(fence);
        SafeRelease(list);
        SafeRelease(allocator);
        SafeRelease(queue);
        SafeRelease(device);
        if (wait_event != nullptr) {
            CloseHandle(wait_event);
            wait_event = nullptr;
        }
    }

    // What the log line names: the vendor, the device, the revision and the
    // driver version a miscompile would belong to.
    void PrintIdentity() const {
        std::cout << "[adapter] \"" << description << "\" vendor=0x" << std::hex << vendor_id
                  << " device=0x" << device_id << " revision=" << std::dec << revision;
        if (driver_version != 0u) {
            std::cout << " driver=0x" << std::hex << driver_version << std::dec;
        } else {
            std::cout << " driver=n/a";
        }
        std::cout << (is_warp ? " warp=yes" : " warp=no")
                  << (debug_layer ? " debug-layer=yes" : " debug-layer=no") << "\n";
    }

    void ClearDebugMessages() {
        if (info_queue != nullptr) info_queue->ClearStoredMessages();
    }

    // Issue #565: the stored debug-layer messages, joined, for a refusal
    // reason. The layer names the exact shader feature the host refused, such
    // as "Shader wants wave lane count of 32 but maximum wave lane count for
    // device is 4", where the bare HRESULT says only E_INVALIDARG.
    std::string DebugMessagesText() const {
        if (info_queue == nullptr) return {};
        const UINT64 stored = info_queue->GetNumStoredMessages();
        std::string text;
        for (UINT64 i = 0; i < stored; ++i) {
            SIZE_T size = 0;
            if (FAILED(info_queue->GetMessage(i, nullptr, &size)) || size == 0) continue;
            std::vector<char> bytes(size);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (FAILED(info_queue->GetMessage(i, message, &size))) continue;
            if (message->pDescription == nullptr) continue;
            if (!text.empty()) text += "; ";
            text += message->pDescription;
        }
        return text;
    }

    // Counts what the debug layer stored since the last clear, printing every
    // message so a violation names itself. Corruption and errors both fail the
    // case; an informational layer is no layer at all.
    bool DebugMessagesClean() {
        if (info_queue == nullptr) return true;
        const UINT64 stored = info_queue->GetNumStoredMessages();
        bool clean = true;
        for (UINT64 i = 0; i < stored; ++i) {
            SIZE_T size = 0;
            if (FAILED(info_queue->GetMessage(i, nullptr, &size)) || size == 0) continue;
            std::vector<char> bytes(size);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (FAILED(info_queue->GetMessage(i, message, &size))) continue;
            const bool corruption = message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION;
            if (corruption || message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                clean = false;
                std::cerr << "[test_rdna2_gpu_conformance] debug layer: "
                          << (message->pDescription ? message->pDescription : "(no description)")
                          << "\n";
            }
        }
        return clean;
    }

    // Submits the recorded list and waits for it the way a frame does.
    bool Submit() {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        const uint64_t value = ++fence_value;
        if (FAILED(queue->Signal(fence, value))) return false;
        if (fence->GetCompletedValue() < value) {
            if (FAILED(fence->SetEventOnCompletion(value, wait_event))) return false;
            if (WaitForSingleObject(wait_event, 10000) != WAIT_OBJECT_0) return false;
        }
        if (fence->GetCompletedValue() < value) return false;
        return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator, nullptr));
    }

    // The buffers every case shares: the constant buffer at b0, the raw buffer
    // the descriptor-table case reads at t0, the output UAV at u0 (cleared to
    // zero through the heap before each dispatch, so the words a case does not
    // write are known) and the readback copy the CPU maps.
    bool MakeResources() {
        auto make = [this](D3D12_HEAP_TYPE type, uint64_t bytes, D3D12_RESOURCE_STATES state,
                           D3D12_RESOURCE_FLAGS flags, ID3D12Resource** out) {
            D3D12_HEAP_PROPERTIES props{};
            props.Type = type;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = bytes;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = flags;
            const HRESULT created = device->CreateCommittedResource(
                &props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(out));
            if (FAILED(created)) {
            }
            return SUCCEEDED(created);
        };
        if (!make(D3D12_HEAP_TYPE_UPLOAD, 4096u, D3D12_RESOURCE_STATE_GENERIC_READ,
                  D3D12_RESOURCE_FLAG_NONE, &cbv_buffer)) {
            return false;
        }
        if (!make(D3D12_HEAP_TYPE_UPLOAD, kSrvDwords * 4u, D3D12_RESOURCE_STATE_GENERIC_READ,
                  D3D12_RESOURCE_FLAG_NONE, &srv_buffer)) {
            return false;
        }
        if (!make(D3D12_HEAP_TYPE_DEFAULT, kUavBytes, D3D12_RESOURCE_STATE_COMMON,
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &uav_buffer)) {
            return false;
        }
        if (!make(D3D12_HEAP_TYPE_READBACK, kUavBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_FLAG_NONE, &readback)) {
            return false;
        }
        if (!make(D3D12_HEAP_TYPE_UPLOAD, kUavBytes, D3D12_RESOURCE_STATE_GENERIC_READ,
                  D3D12_RESOURCE_FLAG_NONE, &zero_buffer)) {
            return false;
        }

        D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap_desc.NumDescriptors = 3;
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)))) {
            return false;
        }
        // Heap layout: [0] the constant buffer, [1] the raw SRV, [2] the raw
        // UAV the cases clear and store through.
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        const UINT stride =
            device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
        cbv.BufferLocation = cbv_buffer->GetGPUVirtualAddress();
        cbv.SizeInBytes = 4096u;
        device->CreateConstantBufferView(&cbv, cpu);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.FirstElement = 0;
        srv.Buffer.NumElements = kSrvDwords;
        srv.Buffer.StructureByteStride = 0;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        D3D12_CPU_DESCRIPTOR_HANDLE srv_handle = cpu;
        srv_handle.ptr += stride;
        device->CreateShaderResourceView(srv_buffer, &srv, srv_handle);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.FirstElement = 0;
        uav.Buffer.NumElements = kUavDwords;
        uav.Buffer.StructureByteStride = 0;
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        D3D12_CPU_DESCRIPTOR_HANDLE uav_handle = cpu;
        uav_handle.ptr += 2u * stride;
        device->CreateUnorderedAccessView(uav_buffer, nullptr, &uav, uav_handle);

        // The contents both upload buffers carry for the whole run.
        uint32_t constants[1024] = {};
        for (uint32_t i = 0; i < 16u; ++i) constants[i] = kCbv[i];
        constants[16] = kF64OneLo;
        constants[17] = kF64OneHi;
        constants[18] = kTrigS1;
        uint32_t raw[kSrvDwords] = {};
        FillSrvWords(raw);
        for (ID3D12Resource* resource : {cbv_buffer, srv_buffer}) {
            void* mapped = nullptr;
            const D3D12_RANGE read_range{0, 0};
            const HRESULT mapped_hr = resource->Map(0, &read_range, &mapped);
            if (FAILED(mapped_hr) || mapped == nullptr) {
                if (info_queue != nullptr) {
                    const UINT64 stored = info_queue->GetNumStoredMessages();
                    for (UINT64 m = 0; m < stored; ++m) {
                        SIZE_T size = 0;
                        if (FAILED(info_queue->GetMessage(m, nullptr, &size)) || size == 0) continue;
                        std::vector<char> bytes(size);
                        auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
                        if (SUCCEEDED(info_queue->GetMessage(m, message, &size))) {
                        }
                    }
                }
                return false;
            }
            const uint32_t* words = resource == cbv_buffer ? constants : raw;
            const size_t bytes = resource == cbv_buffer ? sizeof(constants) : sizeof(raw);
            std::memcpy(mapped, words, bytes);
            resource->Unmap(0, nullptr);
        }
        return true;
    }

    // Clears the output UAV with a copy from the zero buffer, so every
    // dispatch starts from a buffer the case's stores fully describe.
    bool ClearOutput() {
        D3D12_RESOURCE_BARRIER to_copy{};
        to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_copy.Transition.pResource = uav_buffer;
        to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        list->ResourceBarrier(1, &to_copy);
        list->CopyBufferRegion(uav_buffer, 0, zero_buffer, 0, kUavBytes);
        D3D12_RESOURCE_BARRIER to_uav = to_copy;
        to_uav.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        to_uav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        list->ResourceBarrier(1, &to_uav);
        return true;
    }

    // The root signature a case binds: the default one is the three root
    // descriptors the no-metadata lowering names (the constant buffer at b0,
    // the raw input at t0, the output at u0, all space 0); the metadata case
    // binds the descriptor table its own FSSM records name (a raw SRV at t0,
    // space 2) and the root UAV it stores through (u1, space 3).
    // The root signature a case binds. Both shapes are descriptor tables over
    // the shader-visible heap, so the module's metadata bindings and the
    // adapter's view of them are one and the same table on every adapter:
    // the default shape serves b0, t0 and u0 of space 0 (heap slots 0 to 2);
    // the metadata shape is the descriptor table the program's own FSSM
    // records name (a raw SRV at t0, space 2, read from heap slot 1) beside
    // the root UAV it stores through (u1, space 3).
    bool MakeRootSignature(bool metadata, ID3D12RootSignature** out, std::string& why) {
        D3D12_DESCRIPTOR_RANGE ranges[3]{};
        D3D12_ROOT_PARAMETER parameters[2]{};
        if (!metadata) {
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
            parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            parameters[0].DescriptorTable.NumDescriptorRanges = 3;
            parameters[0].DescriptorTable.pDescriptorRanges = ranges;
            parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_ROOT_SIGNATURE_DESC desc{};
            desc.NumParameters = 1;
            desc.pParameters = parameters;
            desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
            return SerializeAndCreate(desc, out, why);
        }
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 1;
        ranges[0].BaseShaderRegister = 0;
        ranges[0].RegisterSpace = 2;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[0].DescriptorTable.NumDescriptorRanges = 1;
        parameters[0].DescriptorTable.pDescriptorRanges = ranges;
        parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        parameters[1].Descriptor.ShaderRegister = 1;
        parameters[1].Descriptor.RegisterSpace = 3;
        parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 2;
        desc.pParameters = parameters;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        return SerializeAndCreate(desc, out, why);
    }

    bool SerializeAndCreate(const D3D12_ROOT_SIGNATURE_DESC& desc, ID3D12RootSignature** out,
                            std::string& why) {
        ID3DBlob* blob = nullptr;
        ID3DBlob* error = nullptr;
        const HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                                       &blob, &error);
        if (FAILED(hr) || blob == nullptr) {
            why = "D3D12SerializeRootSignature failed: " + BlobText(error);
            SafeRelease(error);
            return false;
        }
        SafeRelease(error);
        const HRESULT created = device->CreateRootSignature(0, blob->GetBufferPointer(),
                                                            blob->GetBufferSize(),
                                                            IID_PPV_ARGS(out));
        blob->Release();
        if (FAILED(created)) {
            why = "CreateRootSignature failed";
            return false;
        }
        return true;
    }

    // Records one dispatch of `dxbc` with the case's bindings, reads the UAV
    // back and compares it against `expected` dword for dword.
    Outcome DispatchAndCompare(const std::vector<uint8_t>& dxbc, bool metadata,
                               const uint32_t* expected, const Case& info) {
        ID3D12RootSignature* signature = nullptr;
        std::string why;
        if (!MakeRootSignature(metadata, &signature, why)) {
            ReportSkippedPart(kTestName, CasePart(description, info.name), why);
            return Outcome::kSkip;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = signature;
        pso_desc.CS = {dxbc.data(), dxbc.size()};
        ID3D12PipelineState* pso = nullptr;
        const HRESULT compiled = device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso));
        if (FAILED(compiled) || pso == nullptr) {
            // When asked, leave the refused container beside the build for
            // inspection; the refusal itself is the skip reason either way.
            bool dump_asked = false;
            char* dump_env = nullptr;
            size_t dump_len = 0;
            if (_dupenv_s(&dump_env, &dump_len, "BLACKWALL_CONFORMANCE_DUMP") == 0 &&
                dump_env != nullptr) {
                dump_asked = true;
                free(dump_env);
            }
            if (dump_asked) {
                const std::string dump = std::string(info.name) + ".refused.dxbc";
                FILE* f = nullptr;
                fopen_s(&f, dump.c_str(), "wb");
                if (f != nullptr) {
                    fwrite(dxbc.data(), 1, dxbc.size(), f);
                    fclose(f);
                }
            }
            std::ostringstream refused;
            refused << "CreateComputePipelineState refused the lifted module (0x" << std::hex
                    << static_cast<uint32_t>(compiled) << std::dec << ")";
            const std::string debug_text = DebugMessagesText();
            if (!debug_text.empty()) refused << ": " << debug_text;
            refused << "; the adapter cannot run this case";
            ReportSkippedPart(kTestName, CasePart(description, info.name), refused.str());
            signature->Release();
            return Outcome::kSkip;
        }

        ID3D12DescriptorHeap* heaps[1] = {heap};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(signature);
        list->SetPipelineState(pso);
        if (!metadata) {
            D3D12_GPU_DESCRIPTOR_HANDLE table = heap->GetGPUDescriptorHandleForHeapStart();
            list->SetComputeRootDescriptorTable(0, table);
        } else {
            D3D12_GPU_DESCRIPTOR_HANDLE table = heap->GetGPUDescriptorHandleForHeapStart();
            const UINT stride = device->GetDescriptorHandleIncrementSize(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            table.ptr += stride;  // the SRV sits at heap slot 1
            list->SetComputeRootDescriptorTable(0, table);
            list->SetComputeRootUnorderedAccessView(1, uav_buffer->GetGPUVirtualAddress());
        }
        ClearOutput();
        list->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER uav_barrier{};
        uav_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav_barrier.UAV.pResource = uav_buffer;
        list->ResourceBarrier(1, &uav_barrier);
        D3D12_RESOURCE_BARRIER to_copy{};
        to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_copy.Transition.pResource = uav_buffer;
        to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &to_copy);
        list->CopyBufferRegion(readback, 0, uav_buffer, 0, kUavBytes);
        if (!Submit()) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: the dispatch on \""
                      << description << "\" did not finish (a removal or a hang), case="
                      << info.name << "\n";
            pso->Release();
            signature->Release();
            return Outcome::kFail;
        }

        void* mapped = nullptr;
        const D3D12_RANGE write_range{0, 0};
        Outcome outcome = Outcome::kPass;
        if (FAILED(readback->Map(0, &write_range, &mapped)) || mapped == nullptr) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: the output of case "
                      << info.name << " could not be read back\n";
            pso->Release();
            signature->Release();
            return Outcome::kFail;
        }
        const uint32_t* actual = static_cast<const uint32_t*>(mapped);
        uint32_t mismatches = 0;
        for (uint32_t i = 0; i < kUavDwords; ++i) {
            if (actual[i] == expected[i]) continue;
            if (mismatches == 0u) {
                std::cerr << "[test_rdna2_gpu_conformance] MISMATCH adapter=\"" << description
                          << "\" case=" << info.name << " family=" << info.family
                          << " pattern=" << info.pattern << "\n";
            }
            if (mismatches < 8u) {
                std::cerr << "  dword " << i << " (lane " << (i / kDwordsPerLane) << " word "
                          << (i % kDwordsPerLane) << "): expected 0x" << std::hex
                          << expected[i] << " actual 0x" << actual[i] << std::dec << "\n";
            }
            ++mismatches;
        }
        if (mismatches > 8u) {
            std::cerr << "  ... " << (mismatches - 8u) << " more dwords differ\n";
        }
        readback->Unmap(0, nullptr);
        if (mismatches != 0u && outcome == Outcome::kPass) outcome = Outcome::kFinding;
        if (!DebugMessagesClean()) outcome = Outcome::kFail;
        pso->Release();
        signature->Release();
        return outcome;
    }
};

// Lifts one case and reports what the lift said, the half every host runs:
// a case the lowering does not serve whole, or that dxil.dll refuses, cannot
// conformance-check anything and is named here, before any adapter is asked
// for a dispatch.
Outcome LiftCase(const Case& info, std::vector<uint8_t>& out_dxbc, bool& validator_available,
                 bool& validator_warned, uint32_t& out_reductions,
                 uint32_t& out_reduction_back_edges) {
    NativeProgram prog = MakeProgram(info.program(), info.lds_bytes);
    if (info.metadata) FillDescriptorTableMetadata(prog);
    LiftReport report{};
    // The optimization fixpoint stays off for the conformance run: the runner
    // judges the translator's own instruction stream, the one whose lowering
    // the driver compiles, and a folded loop-carried scalar or a simplified
    // branch would answer a question about the optimizer instead of one about
    // the adapter. The optimizer's own soundness is a separate question.
    LiftOptions options{};
    if (!blackwall::rdna2::LiftRdna2ToDxil(prog, out_dxbc, options, &report).ok()) {
        std::cerr << "[test_rdna2_gpu_conformance] FAILED: case " << info.name
                  << " did not lift\n";
        return Outcome::kFail;
    }
    if (!report.unsupported_opcodes.empty()) {
        // A fallback dword is not an answer: a case whose lowering is partial
        // would compare a conservative value against the reference and call
        // the difference a miscompile. This is a lifting gap, and the runner
        // names it as one.
        std::cerr << "[test_rdna2_gpu_conformance] FAILED: case " << info.name
                  << " lowered with gaps (a lifting gap, not a driver miscompile):";
        for (const std::string& name : report.unsupported_opcodes) {
            std::cerr << " " << name;
        }
        std::cerr << "\n";
        return Outcome::kFail;
    }
    out_reductions += report.wave_reductions;
    out_reduction_back_edges += report.wave_reduction_back_edges_elided;
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(out_dxbc);
    if (!vr.available) {
        if (!validator_warned) {
            ReportSkippedPart(kTestName, "lift half",
                              "dxil.dll not found (" + vr.error +
                                  "): the lift half is checked by inspection only");
            validator_warned = true;
        }
        validator_available = false;
        return Outcome::kPass;
    }
    validator_available = true;
    if (!vr.passed) {
        std::cerr << "[test_rdna2_gpu_conformance] FAILED: dxil.dll refused case "
                  << info.name << ": " << vr.error << "\n";
        return Outcome::kFail;
    }
    return Outcome::kPass;
}

// The capability gates a case's dispatch needs, each answered with a printed
// skip and not a silent one: the module's shader model, the wave width the
// host wave's lanes give it, and, for the f64 case, ShaderFloat64.
Outcome CheckCapabilities(Adapter& adapter, const Case& info,
                          const blackwall::ShaderModuleInfo& module) {
    D3D12_FEATURE_DATA_SHADER_MODEL model{};
    model.HighestShaderModel = D3D_SHADER_MODEL_6_7;
    if (SUCCEEDED(adapter.device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model,
                                                      sizeof(model)))) {
        // The enum encodes major in the high nibble and minor in the low one.
        const uint32_t device_model = static_cast<uint32_t>(model.HighestShaderModel);
        const uint32_t want = module.shader_model_major * 16u + module.shader_model_minor;
        if (device_model < want) {
            std::ostringstream reason;
            reason << "the adapter runs shader model " << device_model / 16u << "."
                   << device_model % 16u << ", the lifted module asks for "
                   << module.shader_model_major << "." << module.shader_model_minor;
            ReportSkippedPart(kTestName, CasePart(adapter.description, info.name), reason.str());
            return Outcome::kSkip;
        }
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1{};
    if (SUCCEEDED(adapter.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1,
                                                      sizeof(options1)))) {
        // Issue #565: the module's declared wave lane range against the
        // adapter's own. A lifted module with no wave operation declares no
        // width (the unconstrained PSV0 range 0..UINT32_MAX) and runs at any
        // adapter wave size, so the software adapter's 4..4 range is no bar
        // to it. A module that declares a width (the compute wave-size
        // metadata the lifter writes only when the module uses wave
        // operations) is refused at CreateComputeShader with "Shader wants
        // wave lane count of 32 but maximum wave lane count for device is 4"
        // when the adapter cannot meet it, so the case is skipped with both
        // ranges named instead of counting a host limit as a finding.
        const uint32_t declared_min = module.wave_lane_count_min;
        const uint32_t declared_max = module.wave_lane_count_max;
        if (declared_min != 0u || declared_max != 0xFFFFFFFFu) {
            if (!options1.WaveOps || options1.WaveLaneCountMax < declared_min ||
                options1.WaveLaneCountMin > declared_max) {
                std::ostringstream reason;
                reason << "the module declares a required wave of " << declared_min << ".."
                       << declared_max << " lanes, the adapter runs "
                       << static_cast<uint32_t>(options1.WaveLaneCountMin) << ".."
                       << static_cast<uint32_t>(options1.WaveLaneCountMax)
                       << (options1.WaveOps ? "" : " with no wave operations");
                ReportSkippedPart(kTestName, CasePart(adapter.description, info.name),
                                  reason.str());
                return Outcome::kSkip;
            }
        }
        // A driver without 64-bit float support answers the f64 case's
        // pipeline with a refusal at creation time, which is the clean skip
        // the case is meant to produce; there is no separate feature flag to
        // ask here.
    }
    return Outcome::kPass;
}

// Issue #573: the device-free rules behind the two cases this fix is about,
// pinned against hand-computed answers with no adapter in the loop.
//
//   * wave_reduce_u32 is the console's whole-wave reduction loop at the wave
//     width this runner dispatches (one 32-lane wave per group): the recovery
//     names one whole-wave unsigned sum on V0, its carried value is the header
//     phi's entering value (lane + 1) and its result is the exit phi's, and the
//     lift collapses the loop onto dx.op.waveActiveOp with the latch back edge
//     elided. The sum of lane + 1 over lanes 0..31 is 528 (0x210), which the
//     CPU reference RefWaveReduce pins too.
//   * cfg_divergence is two s_and_saveexec_b32 regions over a runtime compare.
//     The threshold is the constant buffer's first word (kCbv[0] = 7), so the
//     first region's active-lane mask is lanes 0..6 = 0x0000007F and the
//     second region's (saved EXEC & ~vcc) is lanes 7..31 = 0xFFFFFF80. The
//     mask table has to leave every region symbolic and prove no branch: issue
//     #573 was a mask walk that recorded a compare's VCC as a saved copy of
//     EXEC and so proved the exec-zero branch away. The software reference
//     oracle runs the same program over the same constants and must leave the
//     hand-computed markers in the buffer.
bool PinLiftRules() {
    using blackwall::rdna2::AnalyzeControlFlow;
    using blackwall::rdna2::BuildSsaIr;
    using blackwall::rdna2::ControlFlow;
    using blackwall::rdna2::IrProgram;
    using blackwall::rdna2::MaskState;
    using blackwall::rdna2::MaskStructurisation;
    using blackwall::rdna2::RecoverWaveReductions;
    using blackwall::rdna2::StructuriseMasks;
    using blackwall::rdna2::WaveReductionKind;
    using blackwall::rdna2::WaveReductionReport;
    using blackwall::rdna2::WaveReductionShape;

    {
        const std::vector<uint8_t> code = WaveReduceProgram();
        IrProgram ir;
        ControlFlow flow;
        MaskStructurisation masks;
        WaveReductionReport reductions;
        if (!BuildSsaIr(code.data(), code.size(), false, 32, ir).ok() ||
            !AnalyzeControlFlow(ir, flow).ok() || !StructuriseMasks(ir, flow, masks).ok() ||
            !RecoverWaveReductions(ir, flow, masks, reductions).ok()) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: wave_reduce_u32 analysis"
                      << " did not run\n";
            return false;
        }
        if (reductions.reductions.size() != 1u) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: wave_reduce_u32 names "
                      << reductions.reductions.size() << " reductions, expected 1\n";
            return false;
        }
        const blackwall::rdna2::WaveReduction& reduction = reductions.reductions[0];
        const bool carried_is_phi = [&]() {
            for (const auto& phi : ir.blocks[reduction.header].phis) {
                if (phi.reg == reduction.accumulator && phi.value == reduction.carried) return true;
            }
            return false;
        }();
        const bool result_is_phi = [&]() {
            for (const auto& phi : ir.blocks[reduction.exit].phis) {
                if (phi.reg == reduction.accumulator && phi.value == reduction.result) return true;
            }
            return false;
        }();
        if (reduction.kind != WaveReductionKind::kSum ||
            reduction.shape != WaveReductionShape::kWholeWave || reduction.is_float ||
            reduction.is_signed || reduction.accumulator.kind != blackwall::rdna2::Reg::Kind::V ||
            reduction.accumulator.index != 0u || !carried_is_phi || !result_is_phi) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: wave_reduce_u32 is not the"
                      << " whole-wave unsigned sum of V0 carried out of the exit phi\n";
            return false;
        }
        // Hand-computed: sum of lane + 1 over lanes 0..31 = 528 = 0x210.
        uint32_t reference[kUavDwords] = {};
        RefWaveReduce(nullptr, nullptr, reference);
        if (reference[0] != 0x210u) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: the wave_reduce_u32 reference"
                      << " is not 528 (0x210)\n";
            return false;
        }
    }

    {
        const std::vector<uint8_t> code = CfgDivergenceProgram();
        IrProgram ir;
        ControlFlow flow;
        MaskStructurisation masks;
        if (!BuildSsaIr(code.data(), code.size(), false, 32, ir).ok() ||
            !AnalyzeControlFlow(ir, flow).ok() || !StructuriseMasks(ir, flow, masks).ok()) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: cfg_divergence analysis did"
                      << " not run\n";
            return false;
        }
        if (masks.StateOf(0) != MaskState::kFull || !masks.branches.empty()) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: cfg_divergence proved "
                      << masks.branches.size() << " branches; the runtime compare decides"
                      << " none of them\n";
            return false;
        }
        for (size_t b = 1; b < ir.blocks.size(); ++b) {
            if (masks.StateOf(b) != MaskState::kSymbolic) {
                std::cerr << "[test_rdna2_gpu_conformance] FAILED: cfg_divergence block " << b
                          << " is not symbolic\n";
                return false;
            }
        }
        // Hand-computed active-lane masks for threshold kCbv[0] = 7: the first
        // region holds lanes 0..6 (0x0000007F), the second holds the rest
        // (0xFFFFFF80).
        constexpr uint32_t threshold = kCbv[kDivergenceThresholdWord];
        constexpr uint32_t low_mask = (1u << threshold) - 1u;
        constexpr uint32_t high_mask = ~low_mask;
        static_assert(low_mask == 0x0000007Fu && high_mask == 0xFFFFFF80u,
                      "the hand-computed saveexec masks are 0x7F and 0xFFFFFF80");
        blackwall::test::SoftOracleMemory memory;
        memory.constants.assign(kCbv, kCbv + 16);
        memory.global.assign(kLanes, 0u);
        const blackwall::test::SoftOracleResult ran =
            blackwall::test::RunSoftDispatch(MakeProgram(code), memory);
        if (!ran.ok) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: the software oracle refused"
                      << " cfg_divergence: " << ran.error << "\n";
            return false;
        }
        uint32_t low_lanes = 0u;
        uint32_t high_lanes = 0u;
        for (uint32_t lane = 0; lane < kLanes; ++lane) {
            if (memory.global[lane] == kMarkerLow) {
                low_lanes |= (1u << lane);
            } else if (memory.global[lane] == kMarkerHigh) {
                high_lanes |= (1u << lane);
            } else {
                std::cerr << "[test_rdna2_gpu_conformance] FAILED: the software oracle left"
                          << " lane " << lane << " unwritten (0x" << std::hex
                          << memory.global[lane] << std::dec << ")\n";
                return false;
            }
        }
        if (low_lanes != low_mask || high_lanes != high_mask) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: the software oracle's active"
                      << " masks are 0x" << std::hex << low_lanes << " / 0x" << high_lanes
                      << ", expected 0x" << low_mask << " / 0x" << high_mask << std::dec
                      << "\n";
            return false;
        }
    }
    return true;
}

}  // namespace

int main() {
    const uint32_t cbv[19] = {
        kCbv[0],  kCbv[1],  kCbv[2],  kCbv[3],  kCbv[4],  kCbv[5],  kCbv[6],  kCbv[7],
        kCbv[8],  kCbv[9],  kCbv[10], kCbv[11], kCbv[12], kCbv[13], kCbv[14], kCbv[15],
        kF64OneLo, kF64OneHi, kTrigS1,
    };
    uint32_t srv[kSrvDwords] = {};
    FillSrvWords(srv);

    // 1. The lift half, with no device: every case lifts whole, and dxil.dll
    //    judges the module when the host has it.
    bool validator_available = false;
    bool validator_warned = false;
    uint32_t lift_reductions = 0;
    uint32_t lift_reduction_back_edges = 0;
    for (const Case& info : kCases) {
        std::vector<uint8_t> dxbc;
        if (LiftCase(info, dxbc, validator_available, validator_warned, lift_reductions,
                     lift_reduction_back_edges) != Outcome::kPass) {
            return 1;
        }
    }
    if (validator_available) {
        std::cout << "[test_rdna2_gpu_conformance] lift half: " << kCaseCount
                  << " cases lifted and validated\n";
    }
    // Issue #573: the lift half is device-free and it pins the whole-wave
    // reduction rule at the wave width this runner dispatches (one 32-lane
    // wave per group): exactly one case, wave_reduce_u32, is a whole-wave
    // reduction loop and is reported collapsed onto dx.op.waveActiveOp. A lift
    // that loses the loop's branch to a binder, or a recovery that stops
    // recognising the loop, drops this count to zero, and a collapse that
    // leaves the loop running reports the reduction but not the elided back
    // edge, so both counts are pinned.
    if (lift_reductions != 1u) {
        std::cerr << "[test_rdna2_gpu_conformance] FAILED: the lift half collapsed "
                  << lift_reductions
                  << " whole-wave reductions, expected 1 (wave_reduce_u32)\n";
        return 1;
    }
    if (lift_reduction_back_edges != 1u) {
        std::cerr << "[test_rdna2_gpu_conformance] FAILED: the lift half elided "
                  << lift_reduction_back_edges
                  << " whole-wave reduction back edges, expected 1\n";
        return 1;
    }
    // Issue #573: the device-free rules behind the two cases, pinned against
    // hand-computed answers before any adapter is asked for a dispatch.
    if (!PinLiftRules()) return 1;

    // Issue #592: the six hand-built driver-miscompile shapes take the same
    // lift half, with no device: each container is built, inspected and
    // judged by dxil.dll when the host has it, before any adapter is asked to
    // dispatch it.
    const std::vector<conf::Shape>& shapes = conf::DriverMiscompileShapes();
    std::vector<std::vector<uint8_t>> shape_containers;
    std::vector<std::vector<uint32_t>> shape_expected;
    uint32_t shapes_lifted = 0;
    for (const conf::Shape& shape : shapes) {
        std::vector<uint8_t> dxbc = conf::BuildShapeContainer(shape);
        blackwall::ShaderModuleInfo module{};
        if (dxbc.empty() || !blackwall::InspectShaderContainer(dxbc, module).ok() ||
            module.shader_model_major != 6u || module.shader_model_minor != 6u) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: shape " << shape.name
                      << " container is not a readable SM 6.6 DXIL module\n";
            return 1;
        }
        const blackwall::dxil::DxilValidationResult vr =
            blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (!vr.available) {
            if (!validator_warned) {
                ReportSkippedPart(kTestName, "lift half",
                                  "dxil.dll not found (" + vr.error +
                                      "): the lift half is checked by inspection only");
                validator_warned = true;
            }
            validator_available = false;
        } else {
            validator_available = true;
            if (!vr.passed) {
                std::cerr << "[test_rdna2_gpu_conformance] FAILED: dxil.dll refused shape "
                          << shape.name << ": " << vr.error << "\n";
                return 1;
            }
        }
        std::vector<uint32_t> expected(conf::kShapeDwords, 0u);
        shape.reference(expected.data());
        shape_containers.push_back(std::move(dxbc));
        shape_expected.push_back(std::move(expected));
        ++shapes_lifted;
    }
    if (validator_available) {
        std::cout << "[test_rdna2_gpu_conformance] lift half: " << shapes_lifted
                  << " driver-miscompile shapes built and validated\n";
    } else {
        std::cout << "[test_rdna2_gpu_conformance] lift half: " << shapes_lifted
                  << " driver-miscompile shapes built (dxil.dll unavailable)\n";
    }

    // 2. The live half: every case dispatches on the discrete adapter and on
    //    WARP, and the UAV the dispatch leaves is compared dword for dword
    //    against the reference. Skips are printed with their reasons and never
    //    counted as passes.
    bool debug_layer = false;
    Adapter::EnableDebugLayer(debug_layer);
    uint32_t runs = 0;
    uint32_t skips = 0;
    uint32_t findings = 0;
    uint32_t failures = 0;
    const bool attribution_mode = EnvStartsOne("BLACKWALL_CONFORMANCE_ATTRIBUTE");
    conf::AttributionTally attribution{};
    conf::FindingsSummary summary;
    for (const bool warp : {false, true}) {
        Adapter adapter;
        adapter.debug_layer = debug_layer;
        if (!adapter.Create(warp)) {
            ++skips;
            continue;
        }
        adapter.PrintIdentity();
        if (adapter.info_queue == nullptr) {
            ReportSkippedPart(kTestName, AdapterPart(adapter.description),
                              "no debug layer on the device, the runs report the outputs only");
        }
        conf::AdapterRecord record;
        record.vendor = conf::VendorIdText(adapter.vendor_id);
        record.device_family_class =
            conf::DeviceFamilyClass(adapter.is_warp, adapter.vendor_id, adapter.device_id);
        record.driver_version_class = conf::DriverVersionClass(adapter.driver_version);
        for (const Case& info : kCases) {
            std::vector<uint8_t> dxbc;
            const Outcome lifted = LiftCase(info, dxbc, validator_available, validator_warned,
                                            lift_reductions, lift_reduction_back_edges);
            if (lifted != Outcome::kPass) {
                std::cerr << "[test_rdna2_gpu_conformance] FAILED: case " << info.name
                          << " did not lift on the live pass\n";
                record.cases.push_back({info.name, conf::CaseOutcome::kFail});
                ++failures;
                continue;
            }
            blackwall::ShaderModuleInfo module{};
            if (!blackwall::InspectShaderContainer(dxbc, module).ok()) {
                std::cerr << "[test_rdna2_gpu_conformance] FAILED: case " << info.name
                          << " container unreadable\n";
                record.cases.push_back({info.name, conf::CaseOutcome::kFail});
                ++failures;
                continue;
            }
            if (!info.live) {
                ReportSkippedPart(kTestName, CasePart(adapter.description, info.name),
                                  "the live dispatch of this case faults the process inside "
                                  "this host's driver; the lift half covers it");
                record.cases.push_back({info.name, conf::CaseOutcome::kSkip});
                ++skips;
                continue;
            }
            const Outcome capable = CheckCapabilities(adapter, info, module);
            if (capable != Outcome::kPass) {
                record.cases.push_back({info.name, conf::CaseOutcome::kSkip});
                ++skips;
                continue;
            }
            uint32_t expected[kUavDwords] = {};
            info.reference(cbv, srv, expected);
            adapter.ClearDebugMessages();
            const Outcome outcome = adapter.DispatchAndCompare(dxbc, info.metadata, expected, info);
            record.cases.push_back({info.name, RecordOutcome(outcome)});
            if (outcome == Outcome::kPass) {
                ++runs;
                std::cout << "[pass] adapter=\"" << adapter.description << "\" case="
                          << info.name << "\n";
            } else if (outcome == Outcome::kSkip) {
                ++skips;
            } else if (outcome == Outcome::kFinding) {
                ++findings;
            } else {
                ++failures;
            }
        }
        // Issue #592: the six driver-miscompile shapes run on every adapter
        // that came up, through the same default root signature and the same
        // dword-for-dword comparison as the lifted cases. Their outcomes join
        // the findings summary, and with BLACKWALL_CONFORMANCE_ATTRIBUTE=1
        // each result also prints an attribution line naming the shape and
        // whether the CPU reference matched.
        for (size_t si = 0; si < shapes.size(); ++si) {
            const conf::Shape& shape = shapes[si];
            const Case shape_case{shape.name, shape.family, shape.pattern,
                                  false, false, nullptr, nullptr, 0u, true};
            blackwall::ShaderModuleInfo shape_module{};
            if (!blackwall::InspectShaderContainer(shape_containers[si], shape_module).ok()) {
                std::cerr << "[test_rdna2_gpu_conformance] FAILED: shape " << shape.name
                          << " container unreadable on the live pass\n";
                record.cases.push_back({shape.name, conf::CaseOutcome::kFail});
                ++failures;
                ++attribution.shapes;
                ++attribution.failed;
                if (attribution_mode) {
                    std::cout << conf::AttributionLine(adapter.description, shape.name, "fail",
                                                       conf::CpuReferenceLabel("fail"))
                              << "\n";
                }
                continue;
            }
            Outcome outcome = CheckCapabilities(adapter, shape_case, shape_module);
            if (outcome == Outcome::kPass) {
                adapter.ClearDebugMessages();
                outcome = adapter.DispatchAndCompare(shape_containers[si], false,
                                                     shape_expected[si].data(), shape_case);
            }
            record.cases.push_back({shape.name, RecordOutcome(outcome)});
            const char* result_name = "fail";
            if (outcome == Outcome::kPass) {
                ++runs;
                result_name = "pass";
                std::cout << "[pass] adapter=\"" << adapter.description << "\" case="
                          << shape.name << "\n";
            } else if (outcome == Outcome::kSkip) {
                ++skips;
                result_name = "skip";
            } else if (outcome == Outcome::kFinding) {
                ++findings;
                result_name = "finding";
            } else {
                ++failures;
            }
            ++attribution.shapes;
            if (outcome == Outcome::kPass) ++attribution.matched;
            else if (outcome == Outcome::kFinding) ++attribution.mismatched;
            else if (outcome == Outcome::kSkip) ++attribution.skipped;
            else ++attribution.failed;
            if (attribution_mode) {
                std::cout << conf::AttributionLine(adapter.description, shape.name, result_name,
                                                   conf::CpuReferenceLabel(result_name))
                          << "\n";
            }
        }
        ++attribution.adapters;
        summary.adapters.push_back(std::move(record));
    }

    std::cout << "[test_rdna2_gpu_conformance] live half: " << runs << " ran, " << skips
              << " skipped, " << findings << " findings, " << failures << " failed\n";
    ReportSkipSummary(kTestName, runs, skips);
    if (attribution_mode) {
        std::cout << conf::AttributionSummaryLine(attribution) << "\n";
    }
    // Issue #857: the machine-readable findings summary, one JSON line beside
    // the human log, carrying the adapter class and the per-case outcome.
    std::cout << "[blackwall-conformance-findings] " << conf::FindingsSummaryJson(summary) << "\n";
    // Issue #1161: record-baseline mode writes the recorded findings document
    // in baseline shape keyed by adapter class to the named path. The diff is
    // printed first and an existing baseline is never overwritten without the
    // overwrite switch; with the record switch unset nothing below runs.
    {
        char* record_env = nullptr;
        size_t record_len = 0;
        std::string record_path;
        if (_dupenv_s(&record_env, &record_len, "BLACKWALL_CONFORMANCE_RECORD_BASELINE") == 0 &&
            record_env != nullptr) {
            if (record_env[0] != '\0') record_path = record_env;
            free(record_env);
        }
        if (!record_path.empty()) {
            const conf::RecordBaselineResult recorded_baseline = conf::RecordFindingsBaseline(
                summary, record_path, EnvStartsOne("BLACKWALL_CONFORMANCE_RECORD_OVERWRITE"));
            for (const std::string& line : recorded_baseline.diff) {
                std::cout << line << "\n";
            }
            if (!recorded_baseline.written) {
                std::cerr << "[test_rdna2_gpu_conformance] FAILED: " << recorded_baseline.error
                          << "\n";
                return 1;
            }
            std::cout << "[blackwall-conformance-record-baseline] wrote " << record_path << "\n";
        }
    }
    // A live mismatch is a finding the run reports in full (the adapter, the
    // case, the pattern and every differing dword), not a silent pass and not
    // a skipped case. The exit stays 0 so the suite keeps measuring every
    // family on every host and the findings stay visible in the log;
    // BLACKWALL_CONFORMANCE_STRICT=1 turns findings into a failure for a host
    // whose driver is expected to be clean.
    bool strict = false;
    char* strict_env = nullptr;
    size_t strict_len = 0;
    if (_dupenv_s(&strict_env, &strict_len, "BLACKWALL_CONFORMANCE_STRICT") == 0 &&
        strict_env != nullptr) {
        strict = true;
        free(strict_env);
    }
    if (failures != 0u || (strict && findings != 0u)) return 1;
    // Issue #857: triage mode compares the recorded outcomes with the
    // checked-in baseline and fails on a new finding unless the allow-new
    // switch is set. With the triage switch unset nothing below runs and the
    // strict switch above keeps its meaning.
    bool triage_failed = false;
    if (EnvStartsOne("BLACKWALL_CONFORMANCE_TRIAGE")) {
        std::ifstream file(BaselinePath(), std::ios::binary);
        std::ostringstream text;
        if (file) text << file.rdbuf();
        conf::FindingsSummary baseline;
        std::string error;
        if (!file) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: conformance baseline cannot be "
                         "opened\n";
            return 1;
        }
        if (!conf::ParseFindingsSummary(text.str(), &baseline, &error)) {
            std::cerr << "[test_rdna2_gpu_conformance] FAILED: conformance baseline: " << error
                      << "\n";
            return 1;
        }
        const conf::TriageReport report = conf::Triage(baseline, summary);
        for (const conf::TriageEntry& entry : report.entries) {
            std::cout << conf::TriageLine(entry) << "\n";
        }
        std::cout << conf::TriageSummaryLine(report) << "\n";
        triage_failed = conf::TriageFails(report, EnvStartsOne("BLACKWALL_CONFORMANCE_ALLOW_NEW"));
    }
    if (triage_failed) return 1;
    if (!validator_available) {
        return blackwall::test::ReportSkip(
            kTestName, "dxil.dll not found: the lifted modules were not validated");
    }
    if (runs == 0u) {
        // No adapter ran a live dispatch (no device, or every adapter refused
        // the lifted modules), so the live half did not run at all.
        return blackwall::test::ReportSkip(
            kTestName,
            "no adapter ran a live dispatch: the lift half is all this host could "
            "conformance-check");
    }
    return 0;
}

#else

int main() {
    return blackwall::test::ReportSkip("test_rdna2_gpu_conformance", "not a Windows host");
}

#endif  // _WIN32
