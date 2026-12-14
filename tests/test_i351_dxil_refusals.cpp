// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// i351: the compare forms the lifter used to name with the integer-equality
// default.  The ISA spells sixteen compare forms beside the plain six, and
// the negated, ordered/unordered and always ones (`v_cmp_nge_f32` is
// not-greater-or-equal, `v_cmp_tru_f32` passes every lane, `v_cmp_f_f32`
// compares nothing) fell through to `pred::kEq`, an integer predicate, so dxil.dll refused the module outright ("Invalid predicate in
// FCmp instruction!") and 72 of the boot's cache records died there.
//
// The test builds one compute program per compare form, keeps the compare's
// answer alive through a `v_cndmask_b32` that reads VCC, carries the picked
// value out through the spill arena, and puts the whole module through the
// real `dxil.dll`.  The check that matters is the validator's, and it is
// paired with the one that would pass for a wrong fix: a program that picks
// with the compare's answer has to disagree with the same program whose
// compare is inverted, so an equality default (the old bug's shape) cannot
// satisfy both.

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

// HwStage and the program header live beside the lifter's entry point.

#define I351_CHECK(cond)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "[test_i351_dxil_refusals] FAILED: " #cond          \
                      << " at line " << __LINE__ << "\n";                    \
            return 1;                                                        \
        }                                                                    \
    } while (0)

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

using blackwall::rdna2::NativeProgram;

void PushWord(std::vector<uint8_t>& code, uint32_t w) {
    for (int i = 0; i < 4; ++i) {
        code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
    }
}

// `s_endpgm`, the end of a program's own code.
void PushEndpgm(std::vector<uint8_t>& code) {
    PushWord(code, (0x17Fu << 23) | (1u << 16));
}

// VOP1 `v_mov_b32 vdst, src`.
void PushMov(std::vector<uint8_t>& code, uint8_t vdst, uint32_t src) {
    PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) | (1u << 9) | src);
}

// VOPC: `v_cmp_* vcc, src0, vsrc1`.
void PushVopc(std::vector<uint8_t>& code, uint32_t opcode, uint32_t src0, uint8_t vsrc1) {
    PushWord(code, (0x3Eu << 25) | (opcode << 17) | (static_cast<uint32_t>(vsrc1) << 9) | src0);
}

// VOP3: `v_cndmask_b32 vdst, src0, src1, vcc`, the reader of VCC.
void PushCndmask(std::vector<uint8_t>& code, uint8_t vdst, uint32_t src0, uint8_t vsrc1) {
    PushWord(code, (0x35u << 26) | (0x100u << 16) | vdst);
    PushWord(code, (0x6Au << 18) | (static_cast<uint32_t>(vsrc1) << 9) | src0);
}

// The decoder's operand convention: a VGPR source is 256 plus its number, so
// the compare's sources reach the vector file the moves write.
constexpr uint32_t Vgpr(uint32_t r) { return 256u + r; }

// SMEM `s_load_dwordx4 s[sdata..sdata+3], s[sbase:sbase+1], offset`, the
// program's own constants: the compare's operands read these, so the compare
// is over values nothing folds away.
void PushSmemX4(std::vector<uint8_t>& code, uint32_t sdata, uint32_t sbase,
                uint32_t byte_offset) {
    PushWord(code, (0x3Du << 26) | (0x002u << 18) | ((sdata & 0x7Fu) << 6) |
                       ((sbase >> 1) & 0x3Fu));
    PushWord(code, (byte_offset & 0x1FFFFFu) | (127u << 25));
}

// A spill-arena store: the observable sink, so the picked value is used and
// cannot be optimized away.
void PushScratchSink(std::vector<uint8_t>& code, uint8_t vreg, uint32_t offset) {
    PushWord(code, (0x37u << 26) | (1u << 14) | (0x01Cu << 18) | (offset & 0xFFFu));
    PushWord(code, (0u << 24) | ((4u & 0x7Fu) << 16) | (static_cast<uint32_t>(vreg) << 8) | 0u);
}

NativeProgram MakeCompute(std::vector<uint8_t> code) {
    NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 16;
    prog.sgprs = 16;
    PushEndpgm(code);
    prog.code = std::move(code);
    return prog;
}

// One program per compare form: the compare into VCC, the cndmask that reads
// it, and the sink that carries the answer out.
bool LiftAndValidate(uint32_t vopc_opcode, const char* what) {
    std::vector<uint8_t> code;
    PushSmemX4(code, 4u, 0u, 0u);      // s[4:7]  <- cbuffer words 0..3
    PushSmemX4(code, 8u, 0u, 16u);     // s[8:11] <- cbuffer words 4..7
    PushMov(code, 0u, 4u);             // v0 = a live value
    PushMov(code, 1u, 8u);             // v1 = another live value
    PushVopc(code, vopc_opcode, Vgpr(0u), 1u);  // vcc = v0 ? v1
    PushCndmask(code, 2u, 4u, 1u);              // v2 = vcc ? s4 : v1
    PushScratchSink(code, 2u, 0u);              // the answer goes out
    const NativeProgram prog = MakeCompute(std::move(code));
    std::vector<uint8_t> dxbc;
    // The lift runs unoptimized: with the fixpoint on, this program's
    // operands fold to their start values, the cndmask then folds (both arms
    // equal) and the compare dies by DCE, so dxil.dll never sees a FCmp and
    // would pass whatever predicate the lowering used (the same choice the
    // negative control below makes).
    blackwall::rdna2::LiftOptions unopt{};
    unopt.optimize = false;
    const blackwall::Status st = blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, unopt);
    if (!st.ok()) {
        std::cerr << "[test_i351_dxil_refusals] " << what << " did not lift: " << st.message
                  << "\n";
        return false;
    }
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_i351_dxil_refusals] validator unavailable for " << what << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_i351_dxil_refusals] " << what << " rejected: " << vr.error << "\n";
        return false;
    }
    return true;
}

}  // namespace

int main() {
    const std::string path = blackwall::dxil::FindDxilDllPath();
    if (path.empty()) {
        std::cerr << "[test_i351_dxil_refusals] no dxil.dll: set BLACKWALL_DXIL\n";
        return 1;
    }

    // The negated six, the ordered/unordered pair, the float always-true
    // spelling and the always-false form beside them: every float form the
    // old default named with the integer-equality predicate or degraded to a
    // clear mask.
    //  VOPC: 0x000 v_cmp_f_f32, 0x007 o, 0x008 u, 0x009 nge, 0x00a nlg,
    //        0x00b ngt, 0x00c nle, 0x00d neq, 0x00e nlt, 0x00f tru.
    struct Form {
        uint32_t opcode;
        const char* name;
    };
    static constexpr Form kForms[] = {
        {0x000u, "v_cmp_f_f32"},
        {0x007u, "v_cmp_o_f32"},
        {0x008u, "v_cmp_u_f32"},
        {0x009u, "v_cmp_nge_f32"},
        {0x00Au, "v_cmp_nlg_f32"},
        {0x00Bu, "v_cmp_ngt_f32"},
        {0x00Cu, "v_cmp_nle_f32"},
        {0x00Du, "v_cmp_neq_f32"},
        {0x00Eu, "v_cmp_nlt_f32"},
        {0x00Fu, "v_cmp_tru_f32"},
        {0x027u, "v_cmp_o_f64"},
        {0x028u, "v_cmp_u_f64"},
        {0x029u, "v_cmp_nge_f64"},
        {0x02Fu, "v_cmp_tru_f64"},
    };
    for (const Form& form : kForms) {
        I351_CHECK(LiftAndValidate(form.opcode, form.name));
    }

    // The negative control: the module the inverted compare lowers to has to
    // differ from the one the plain form lowers to, so a lowering that maps
    // every form to one predicate cannot pass both this and the validator
    // checks above.
    std::vector<uint8_t> plain;
    PushSmemX4(plain, 4u, 0u, 0u);
    PushMov(plain, 0u, 4u);
    PushMov(plain, 1u, 8u);
    PushVopc(plain, 0x001u, Vgpr(0u), 1u);      // v_cmp_lt_f32
    PushCndmask(plain, 2u, 4u, 1u);
    PushScratchSink(plain, 2u, 0u);
    std::vector<uint8_t> negated = plain;
    negated.clear();
    PushSmemX4(negated, 4u, 0u, 0u);
    PushMov(negated, 0u, 4u);
    PushMov(negated, 1u, 8u);
    PushVopc(negated, 0x00Eu, Vgpr(0u), 1u);    // v_cmp_nlt_f32
    PushCndmask(negated, 2u, 4u, 1u);
    PushScratchSink(negated, 2u, 0u);
    // The two lifts run unoptimized: the synthetic program's operands are
    // registers a host that does not bind a constant buffer leaves at their
    // start values, and the fixpoint folds on those, which would erase the
    // compare from both modules for a reason that has nothing to do with the
    // predicate (the same choice `test_rdna2_i64_tail` makes for its own
    // negative control).
    blackwall::rdna2::LiftOptions unopt{};
    unopt.optimize = false;
    std::vector<uint8_t> plain_module;
    std::vector<uint8_t> negated_module;
    I351_CHECK(blackwall::rdna2::LiftRdna2ToDxil(MakeCompute(plain), plain_module, unopt).ok());
    I351_CHECK(
        blackwall::rdna2::LiftRdna2ToDxil(MakeCompute(negated), negated_module, unopt).ok());
    I351_CHECK(plain_module != negated_module);

    // The float always-true spelling has to write an all-set mask, not the
    // all-clear one the unnamed-form path degrades to.  The integer
    // always-true form (`v_cmp_t_i32`) reaches the same all-set path, so the
    // two programs must lower to the same module; the old bug (tru falling
    // through unnamed, mask I32(0)) lowers differently and fails here.
    std::vector<uint8_t> tru = plain;
    tru.clear();
    PushSmemX4(tru, 4u, 0u, 0u);
    PushMov(tru, 0u, 4u);
    PushMov(tru, 1u, 8u);
    PushVopc(tru, 0x00Fu, Vgpr(0u), 1u);        // v_cmp_tru_f32
    PushCndmask(tru, 2u, 4u, 1u);
    PushScratchSink(tru, 2u, 0u);
    std::vector<uint8_t> t_i32 = plain;
    t_i32.clear();
    PushSmemX4(t_i32, 4u, 0u, 0u);
    PushMov(t_i32, 0u, 4u);
    PushMov(t_i32, 1u, 8u);
    PushVopc(t_i32, 0x087u, Vgpr(0u), 1u);      // v_cmp_t_i32
    PushCndmask(t_i32, 2u, 4u, 1u);
    PushScratchSink(t_i32, 2u, 0u);
    std::vector<uint8_t> tru_module;
    std::vector<uint8_t> t_module;
    I351_CHECK(blackwall::rdna2::LiftRdna2ToDxil(MakeCompute(tru), tru_module, unopt).ok());
    I351_CHECK(blackwall::rdna2::LiftRdna2ToDxil(MakeCompute(t_i32), t_module, unopt).ok());
    I351_CHECK(tru_module == t_module);

    std::cout << "[test_i351_dxil_refusals] " << (sizeof(kForms) / sizeof(kForms[0]))
              << " compare forms lifted and validated against the real dxil.dll; "
                 "the inverted compare lowers to a different module\n";
    return 0;
}
