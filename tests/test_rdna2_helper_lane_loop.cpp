// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1157: a bounded loop whose exit test is a wave reduction, in a pixel
// program that carries quad helper lanes outside the active mask.
//
// The pattern: the loop body reads another lane's value with a cross-lane read
// (`v_readlane_b32`) and combines it, then a `v_cmp_*` feeds VCC and the loop
// leaves on `s_cbranch_vccz`.  That branch is a reduction over the wave.  A
// pixel program widens EXEC with `s_wqm_b64` so its whole quads stay live, so
// the lanes outside the active mask (the helper lanes) must test their own
// value instead of being folded into the active lanes' reduction.  The lift
// emits a helper-lane-private reduction for the exit test and counts it in
// `LiftReport::helper_lane_exit_tests`, and names it in the loop report line.
//
// The control program has the shape without the wave-reduction exit test: it
// keeps the ordinary scalar exit branch, reports a zero counter and its module
// is untouched by the new lowering.

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/dxil_lifted_dump.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_helper_lane_loop] FAILED: " #cond         \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

using blackwall::rdna2::HwStage;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::NativeProgram;

// SOP1.
constexpr uint32_t kSop1MovB32 = 0x003;
constexpr uint32_t kSop1WqmB64 = 0x00A;
// SOP2.
constexpr uint32_t kSop2AddI32 = 0x002;
// SOPC.
constexpr uint32_t kSopcCmpLtU32 = 0x00A;
// SOPP.
constexpr uint32_t kSoppEndpgm = 0x001;
constexpr uint32_t kSoppCbranchScc0 = 0x004;
constexpr uint32_t kSoppCbranchScc1 = 0x005;
constexpr uint32_t kSoppCbranchVccz = 0x006;
constexpr uint32_t kSoppCbranchVccnz = 0x007;
// VOP1.
constexpr uint32_t kVop1MovB32 = 0x001;
// VOP2.
constexpr uint32_t kVop2AddF32 = 0x003;
// VOPC.
constexpr uint32_t kVopcLtF32 = 0x001;

constexpr uint32_t Inline(uint32_t n) { return 128u + n; }
constexpr uint32_t Sgpr(uint32_t r) { return r; }
constexpr uint32_t Vgpr(uint32_t r) { return 256u + r; }

struct Asm {
    std::vector<uint8_t> code;

    size_t pc() const { return code.size(); }

    void word(uint32_t w) {
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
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
    void vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst << 17) | (op << 9) | (src0 & 0x1FFu));
    }
    void vop2(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t vsrc1) {
        word((op << 25) | (vdst << 17) | ((vsrc1 & 0xFFu) << 9) | (src0 & 0x1FFu));
    }
    void vopc(uint32_t op, uint32_t src0, uint32_t src1) {
        word((0x3Eu << 25) | (op << 17) | ((src1 & 0xFFu) << 9) | (src0 & 0x1FFu));
    }
    /// VOP3 `v_readlane_b32 sD, vS, sN`.
    void readlane(uint32_t sdst, uint32_t vsrc0, uint32_t ssrc1) {
        word((0x35u << 26) | (0x360u << 16) | (sdst & 0xFFu));
        word(((ssrc1 & 0xFFu) << 9) | (vsrc0 & 0x1FFu));
    }
    /// `exp mrt0, src0, src1, off, off done vm`: the export every program ends
    /// its work with so the value it computed is not dead.
    void export_mrt0(uint32_t src0, uint32_t src1) {
        word((0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x3u);
        word((src1 << 8) | src0);
    }
    void stop() { word((0x17Fu << 23) | (kSoppEndpgm << 16)); }
    struct Branch {
        size_t at = 0;
        uint32_t op = 0;
    };
    Branch sopp(uint32_t op) {
        Branch branch{pc(), op};
        word(0);
        return branch;
    }
    void bind(const Branch& branch, size_t target) {
        const int64_t delta =
            (static_cast<int64_t>(target) - static_cast<int64_t>(branch.at) - 4) / 4;
        const uint32_t w = (0x17Fu << 23) | (branch.op << 16) |
                           (static_cast<uint32_t>(delta) & 0xFFFFu);
        for (int i = 0; i < 4; ++i) {
            code[branch.at + static_cast<size_t>(i)] =
                static_cast<uint8_t>((w >> (i * 8)) & 0xFFu);
        }
    }
};

NativeProgram PixelProgram(const std::vector<uint8_t>& code) {
    NativeProgram program{};
    program.stage = HwStage::Ps;
    program.threads = {1u, 1u, 1u};
    program.wave64 = false;
    program.vgprs = 16;
    program.sgprs = 32;
    program.code = code;
    return program;
}

/// The patterned program: a pixel shader that widens EXEC to whole quads (so
/// the lanes outside the active mask are its helper lanes), then counts a
/// bounded loop whose exit test is a wave reduction.
///
///   s_wqm_b64 exec, exec          ; whole quads: helper lanes are live
///   s0 = 0; s1 = 8
/// header:
///   v_readlane_b32 s5, v0, s0     ; cross-lane read of the accumulator
///   v_mov_b32 v1, s5
///   v_add_f32 v0, v0, v1          ; the loop-carried combine
///   v_cmp_lt_f32 vcc, v0, v1      ; each lane's own comparison
///   s_cbranch_vccz exit           ; exit when no lane compares true
///   s0 += 1
///   scc = s0 < s1
///   s_cbranch_scc1 header
/// exit:
///   exp mrt0, v0
///   endpgm
std::vector<uint8_t> HelperLaneLoopCode(uint32_t exit_op = kSoppCbranchVccz) {
    Asm a;
    a.sop1(kSop1WqmB64, 126u, 126u);       // s_wqm_b64 exec, exec
    a.sop1(kSop1MovB32, 0u, Inline(0u));   // s0 = 0
    a.sop1(kSop1MovB32, 1u, Inline(8u));   // s1 = 8
    const size_t header = a.pc();
    a.readlane(5u, Vgpr(0u), Sgpr(0u));    // v_readlane_b32 s5, v0, s0
    a.vop1(kVop1MovB32, 1u, Sgpr(5u));     // v_mov_b32 v1, s5
    a.vop2(kVop2AddF32, 0u, Vgpr(0u), 1u); // v_add_f32 v0, v0, v1
    a.vopc(kVopcLtF32, Vgpr(0u), 1u);      // v_cmp_lt_f32 vcc, v0, v1
    const Asm::Branch leave = a.sopp(exit_op);
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1u));
    a.sopc(kSopcCmpLtU32, 0u, 1u);
    const Asm::Branch repeat = a.sopp(kSoppCbranchScc1);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 1u);
    a.stop();
    a.bind(leave, exit);
    a.bind(repeat, header);
    return a.code;
}

/// The control program: the same whole-quad pixel shader and bounded loop, but
/// its exit test is the ordinary scalar counter compare, not a wave reduction.
///
///   s_wqm_b64 exec, exec
///   s0 = 0; s1 = 8
/// header:
///   v_add_f32 v0, v0, v1
///   s0 += 1
///   scc = s0 < s1
///   s_cbranch_scc1 header
/// exit:
///   exp mrt0, v0
///   endpgm
std::vector<uint8_t> ScalarExitLoopCode() {
    Asm a;
    a.sop1(kSop1WqmB64, 126u, 126u);
    a.sop1(kSop1MovB32, 0u, Inline(0u));
    a.sop1(kSop1MovB32, 1u, Inline(8u));
    const size_t header = a.pc();
    a.vop2(kVop2AddF32, 0u, Vgpr(0u), 1u);
    a.sop2(kSop2AddI32, 0u, 0u, Inline(1u));
    a.sopc(kSopcCmpLtU32, 0u, 1u);
    const Asm::Branch repeat = a.sopp(kSoppCbranchScc1);
    const Asm::Branch leave = a.sopp(kSoppCbranchScc0);
    const size_t exit = a.pc();
    a.export_mrt0(0u, 1u);
    a.stop();
    a.bind(repeat, header);
    a.bind(leave, exit);
    return a.code;
}

bool RequireValidator() {
    const std::string path = blackwall::dxil::FindDxilDllPath();
    if (path.empty()) {
        std::cerr << "[test_rdna2_helper_lane_loop] no dxil.dll: set BLACKWALL_DXIL\n";
        return false;
    }
    return true;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_rdna2_helper_lane_loop] validator unavailable for " << what
                  << ": " << vr.error << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_rdna2_helper_lane_loop] " << what << " rejected: " << vr.error
                  << "\n";
        return false;
    }
    return true;
}

LiftOptions Unoptimized() {
    LiftOptions options{};
    options.optimize = false;
    return options;
}

}  // namespace

int main() {
    SX_CHECK(RequireValidator());

    // 1. The patterned program: the loop exits on a wave reduction and the
    //    program carries helper lanes outside the active mask.  The lift emits
    //    the helper-lane-private reduction, counts it once, and the module
    //    passes the real validator.
    std::vector<uint8_t> pattern_dxbc;
    LiftReport pattern_report{};
    {
        const blackwall::Status st = blackwall::rdna2::LiftRdna2ToDxil(
            PixelProgram(HelperLaneLoopCode()), pattern_dxbc, Unoptimized(), &pattern_report);
        if (!st.ok()) {
            std::cerr << "[test_rdna2_helper_lane_loop] patterned program did not lift: "
                      << st.message << "\n";
            return 1;
        }
        SX_CHECK(Validates(pattern_dxbc, "the helper-lane loop exit"));
        SX_CHECK(pattern_report.helper_lane_exit_tests == 1u);
        // The reduction loop is not the full-wave collapse (the quad widening
        // makes the mask symbolic), so the loop the program wrote is kept.
        SX_CHECK(pattern_report.wave_reductions == 0u);
    }

    // 2. The control program: no wave-reduction exit test, so no helper-lane
    //    exit test is emitted, the counter is zero and the module validates.
    std::vector<uint8_t> control_dxbc;
    LiftReport control_report{};
    {
        const blackwall::Status st = blackwall::rdna2::LiftRdna2ToDxil(
            PixelProgram(ScalarExitLoopCode()), control_dxbc, Unoptimized(), &control_report);
        if (!st.ok()) {
            std::cerr << "[test_rdna2_helper_lane_loop] control program did not lift: "
                      << st.message << "\n";
            return 1;
        }
        SX_CHECK(Validates(control_dxbc, "the scalar-exit control loop"));
        SX_CHECK(control_report.helper_lane_exit_tests == 0u);
        // Determinism and the byte-identity of the control path: lifting it a
        // second time answers the exact same module, and the patterned lift
        // differs from it because of the emitted reduction.
        std::vector<uint8_t> again_dxbc;
        LiftReport again_report{};
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(PixelProgram(ScalarExitLoopCode()),
                                                  again_dxbc, Unoptimized(), &again_report)
                     .ok());
        SX_CHECK(again_dxbc == control_dxbc);
        SX_CHECK(again_report.helper_lane_exit_tests == 0u);
        SX_CHECK(pattern_dxbc != control_dxbc);
    }

    // 2b. Both polarities and the paired wave64 mask dwords lower the same
    //     helper-lane-private exit test and validate.  The vccnz form carries
    //     the inverted branch condition through the same active-lane select,
    //     and a live wave64 program reads both EXEC dwords of its block.
    for (const uint32_t exit_op : {kSoppCbranchVccz, kSoppCbranchVccnz}) {
        std::vector<uint8_t> polarity_dxbc;
        LiftReport polarity_report{};
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(
                     PixelProgram(HelperLaneLoopCode(exit_op)), polarity_dxbc,
                     Unoptimized(), &polarity_report)
                     .ok());
        SX_CHECK(Validates(polarity_dxbc, "the helper-lane loop exit polarity"));
        SX_CHECK(polarity_report.helper_lane_exit_tests == 1u);
    }
    {
        NativeProgram wave64 = PixelProgram(HelperLaneLoopCode());
        wave64.wave64 = true;
        std::vector<uint8_t> wave64_dxbc;
        LiftReport wave64_report{};
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(wave64, wave64_dxbc, Unoptimized(),
                                                  &wave64_report)
                     .ok());
        SX_CHECK(Validates(wave64_dxbc, "the wave64 helper-lane loop exit"));
        SX_CHECK(wave64_report.helper_lane_exit_tests == 1u);
    }

    // 3. The counter appears in the existing loop report line, and the report
    //    sink keeps it per program beside the exempt count.
    {
        const std::string line = blackwall::FormatLoopCapReportLine(
            0x1122334455667788ull, {0u}, 0u, 1u);
        SX_CHECK(line.find("1122334455667788") != std::string::npos);
        SX_CHECK(line.find("loops 0") != std::string::npos);
        SX_CHECK(line.find("exempt 0") != std::string::npos);
        SX_CHECK(line.find("helper_exit 1") != std::string::npos);
        const std::string zero_line = blackwall::FormatLoopCapReportLine(
            0x1122334455667788ull, {0u}, 0u);
        SX_CHECK(zero_line.find("helper_exit 0") != std::string::npos);

        blackwall::LoopCapReportSink sink;
        SX_CHECK(sink.Record(0x0102030405060708ull, {0u}, 0u, 1u));
        SX_CHECK(sink.HelperLaneExitsOf(0x0102030405060708ull) == 1u);
        SX_CHECK(sink.helper_lane_exit_entries() == 1u);
        SX_CHECK(sink.HelperLaneExitsOf(0x1111111111111111ull) == 0u);
        SX_CHECK(!sink.Record(0x0102030405060708ull, {0u}, 0u, 1u));
        SX_CHECK(sink.helper_lane_exit_entries() == 1u);
    }

    std::cout << "[test_rdna2_helper_lane_loop] ok: "
              << "helper_lane_exit_tests=1 patterned, 0 control, "
              << "2 modules validated, loop report carries helper_exit" << std::endl;
    return 0;
}
