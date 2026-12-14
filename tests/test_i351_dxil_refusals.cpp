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
//
// i360 extends the sweep over the two defects the #353 review left open: the
// `lg` family has to be ordered-not-equal (the `fcmp` code 6, not the 14 the
// `_neq_` spelling takes - the two differ on a NaN operand alone), and the
// `_f16` families have to answer a float compare over halves widened to f32
// rather than the integer branch their operands' width used to send them down.
// The `_i16` family beside them takes the signed integer predicates, which is
// the same mistake one type over.  Every form here also names the predicate
// code its module has to carry, read out of the lifter's own table, so a form
// that drifts to a neighbour fails a check even where dxil.dll would accept
// the result.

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
#include <optional>
#include <string>
#include <vector>

namespace {

using blackwall::rdna2::LiftReport;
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
NativeProgram MakeCompareProgram(uint32_t vopc_opcode) {
    std::vector<uint8_t> code;
    PushSmemX4(code, 4u, 0u, 0u);      // s[4:7]  <- cbuffer words 0..3
    PushSmemX4(code, 8u, 0u, 16u);     // s[8:11] <- cbuffer words 4..7
    PushMov(code, 0u, 4u);             // v0 = a live value
    PushMov(code, 1u, 8u);             // v1 = another live value
    PushVopc(code, vopc_opcode, Vgpr(0u), 1u);  // vcc = v0 ? v1
    PushCndmask(code, 2u, 4u, 1u);              // v2 = vcc ? s4 : v1
    PushScratchSink(code, 2u, 0u);              // the answer goes out
    return MakeCompute(std::move(code));
}

// The same program, lifted and kept: the form checks below compare modules
// byte for byte, so they need the module and not just the validator's verdict.
// A caller that passes `report` also gets the lift's own account of what it
// could not lower, which is the only signal that separates a named form from
// one that fell into the unnamed bucket.
bool module_of(uint32_t vopc_opcode, std::vector<uint8_t>& out, LiftReport* report = nullptr) {
    blackwall::rdna2::LiftOptions unopt{};
    unopt.optimize = false;
    return blackwall::rdna2::LiftRdna2ToDxil(MakeCompareProgram(vopc_opcode), out, unopt, report)
        .ok();
}

bool LiftAndValidate(uint32_t vopc_opcode, const char* what) {
    const NativeProgram prog = MakeCompareProgram(vopc_opcode);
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

    // Every form this suite names, with the predicate code the table has to
    // answer.  The negated six, the ordered/unordered pair, the float
    // always-true spelling and the always-false form beside them are the forms
    // the first defect (#353) covered; `v_cmp_lg_f32` and the two half families
    // are the i360 sweep: `lg` has to be ordered-not-equal (6, not the 14 the
    // `_neq_` spelling takes), a `_f16` compare has to answer a float predicate
    // (an integer code 32 or above on a float compare is the module dxil.dll
    // refuses), and the `_i16` family has to order signed (40, not the 36 the
    // `_u16` spelling takes).
    //
    // The predicate column is the same decision the emitted module carries
    // (`blackwall::rdna2::CompareFormPredicate` reads it out of the lifter's
    // table), so a form that drifts to a neighbour fails here even though
    // dxil.dll would accept it.
    //  VOPC: 0x000 f_f32, 0x005 lg_f32, 0x007 o_f32, 0x008 u_f32, 0x009 nge_f32,
    //        0x00a nlg_f32, 0x00b ngt, 0x00c nle, 0x00d neq, 0x00e nlt, 0x00f tru.
    struct Form {
        uint32_t opcode;
        const char* name;
        // The `fcmp`/`icmp` code the module must carry, 0 for a form that
        // emits no compare at all.
        uint8_t predicate;
    };
    static constexpr Form kForms[] = {
        // f32, the float predicate set: oeq 1, ogt 2, oge 3, olt 4, ole 5,
        // one 6, ord 7, uno 8, ueq 9, ule 10, uge 11, ult 12, ugt 13, une 14.
        {0x000u, "v_cmp_f_f32", 0u},
        {0x001u, "v_cmp_lt_f32", 4u},
        {0x002u, "v_cmp_eq_f32", 1u},
        {0x003u, "v_cmp_le_f32", 5u},
        {0x004u, "v_cmp_gt_f32", 2u},
        {0x005u, "v_cmp_lg_f32", 6u},   // ordered-not-equal, not une
        {0x006u, "v_cmp_ge_f32", 3u},
        {0x007u, "v_cmp_o_f32", 7u},
        {0x008u, "v_cmp_u_f32", 8u},
        {0x009u, "v_cmp_nge_f32", 12u},  // not greater-or-equal is ult
        {0x00Au, "v_cmp_nlg_f32", 9u},   // not less-or-greater is ueq
        {0x00Bu, "v_cmp_ngt_f32", 13u},  // not greater is ule
        {0x00Cu, "v_cmp_nle_f32", 10u},  // not less-or-equal is ugt
        {0x00Du, "v_cmp_neq_f32", 14u},
        {0x00Eu, "v_cmp_nlt_f32", 11u},  // not less is uge
        {0x00Fu, "v_cmp_tru_f32", 0u},
        // f64, the same table: the double compare takes the float predicates.
        {0x021u, "v_cmp_lt_f64", 4u},
        {0x025u, "v_cmp_lg_f64", 6u},
        {0x027u, "v_cmp_o_f64", 7u},
        {0x028u, "v_cmp_u_f64", 8u},
        {0x029u, "v_cmp_nge_f64", 12u},
        {0x02Fu, "v_cmp_tru_f64", 0u},
        // i32/u32, the signed and unsigned integer sets beside each other:
        // eq 32, ne 33, ugt 34, uge 35, ult 36, ule 37, sgt 38, sge 39, slt 40,
        // sle 41.
        {0x081u, "v_cmp_lt_i32", 40u},
        {0x084u, "v_cmp_gt_i32", 38u},
        {0x0C1u, "v_cmp_lt_u32", 36u},
        // i16: one half of each source, extended signed, ordered signed.
        {0x089u, "v_cmp_lt_i16", 40u},
        {0x08Au, "v_cmp_eq_i16", 32u},
        {0x08Bu, "v_cmp_le_i16", 41u},
        {0x08Cu, "v_cmp_gt_i16", 38u},
        {0x08Du, "v_cmp_ne_i16", 33u},
        {0x08Eu, "v_cmp_ge_i16", 39u},
        // u16: the same halves, extended zero, ordered unsigned.
        {0x0A9u, "v_cmp_lt_u16", 36u},
        {0x0ACu, "v_cmp_gt_u16", 34u},
        {0x0AEu, "v_cmp_ge_u16", 35u},
        // f16, the family that used to take the integer branch: every one of
        // these is a float compare over two halves widened to f32.
        {0x0C8u, "v_cmp_f_f16", 0u},
        {0x0C9u, "v_cmp_lt_f16", 4u},
        {0x0CAu, "v_cmp_eq_f16", 1u},
        {0x0CBu, "v_cmp_le_f16", 5u},
        {0x0CCu, "v_cmp_gt_f16", 2u},
        {0x0CDu, "v_cmp_lg_f16", 6u},
        {0x0CEu, "v_cmp_ge_f16", 3u},
        {0x0CFu, "v_cmp_o_f16", 7u},
        {0x0E8u, "v_cmp_u_f16", 8u},
        {0x0E9u, "v_cmp_nge_f16", 12u},
        {0x0EAu, "v_cmp_nlg_f16", 9u},
        {0x0EBu, "v_cmp_ngt_f16", 13u},
        {0x0ECu, "v_cmp_nle_f16", 10u},
        {0x0EDu, "v_cmp_neq_f16", 14u},
        {0x0EEu, "v_cmp_nlt_f16", 11u},
        {0x0EFu, "v_cmp_tru_f16", 0u},
    };
    for (const Form& form : kForms) {
        I351_CHECK(LiftAndValidate(form.opcode, form.name));
        const std::optional<uint8_t> pred = blackwall::rdna2::CompareFormPredicate(form.name);
        if (form.predicate == 0u) {
            // The always-false and always-true forms emit no compare: their
            // mask is a constant select, so there is no predicate to answer.
            I351_CHECK(!pred.has_value());
        } else {
            if (!pred.has_value() || *pred != form.predicate) {
                std::cerr << "[test_i351_dxil_refusals] " << form.name << " lowered to predicate "
                          << (pred.has_value() ? std::to_string(*pred) : std::string("none"))
                          << ", expected " << static_cast<int>(form.predicate) << "\n";
                return 1;
            }
        }
    }

    // The NaN-sensitive pair the `lg` fix turns on: `one` and `une` differ on
    // exactly one input, a NaN operand.  `v_cmp_lg_f32` answers false there
    // (ordered), `v_cmp_neq_f32` answers true (unordered), so the two forms
    // must not lower to the same predicate - which is what they did while `lg`
    // took the `_ne_` branch.  `nlg`/`lg` are complementary in the same way:
    // ueq is the negation of one, so `lg` true and `nlg` false hold together.
    const std::optional<uint8_t> lg = blackwall::rdna2::CompareFormPredicate("v_cmp_lg_f32");
    const std::optional<uint8_t> neq = blackwall::rdna2::CompareFormPredicate("v_cmp_neq_f32");
    const std::optional<uint8_t> nlg = blackwall::rdna2::CompareFormPredicate("v_cmp_nlg_f32");
    I351_CHECK(lg.has_value() && *lg == 6u);
    I351_CHECK(neq.has_value() && *neq == 14u);
    I351_CHECK(nlg.has_value() && *nlg == 9u);
    I351_CHECK(*lg != *neq);
    std::vector<uint8_t> lg_module;
    std::vector<uint8_t> neq_module;
    I351_CHECK(module_of(0x005u, lg_module));   // v_cmp_lg_f32
    I351_CHECK(module_of(0x00Du, neq_module));  // v_cmp_neq_f32
    I351_CHECK(lg_module != neq_module);

    // The half families read one half of each source, and the three modules the
    // same form lowers to from the same program have to be three different
    // modules.  The half compare is the widest of them: it is the only one that
    // calls `dx.op.legacyF16ToF32` for each operand (two calls and their
    // declaration the other two do not carry), which is what makes its
    // container the largest.  The size ordering is the coarse part of the
    // check - the predicate column above is the exact one - but it is the only
    // thing in the bytes that separates "compared the halves as floats" from
    // "compared the register the half came out of".
    std::vector<uint8_t> lt_f16_module;
    std::vector<uint8_t> lt_i16_module;
    std::vector<uint8_t> lt_u16_module;
    I351_CHECK(module_of(0x0C9u, lt_f16_module));  // v_cmp_lt_f16
    I351_CHECK(module_of(0x089u, lt_i16_module));  // v_cmp_lt_i16
    I351_CHECK(module_of(0x0A9u, lt_u16_module));  // v_cmp_lt_u16
    I351_CHECK(lt_f16_module != lt_i16_module);
    I351_CHECK(lt_f16_module.size() > lt_i16_module.size());
    // The signed half family extends the half it reads, so it must not lower
    // to the module the unsigned one does: `v_cmp_lt_i16` and `v_cmp_lt_u16`
    // over the same halves disagree whenever a sign bit is set.
    I351_CHECK(lt_i16_module != lt_u16_module);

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

    // The always-false form, `v_cmp_f_f32`, is the all-clear mask by
    // definition: an operand-free compare that answers false on every lane.
    // So a named form that lowered correctly has to produce a module that
    // differs from it.  Without these three the suite only proved that
    // dxil.dll accepts whatever the table produced: dropping the `_o_` line
    // leaves every program lifting and validating, because a compare that
    // always answers false is a valid module, and the suite stayed green.
    std::vector<uint8_t> all_clear;
    I351_CHECK(module_of(0x000u, all_clear));  // v_cmp_f_f32, the all-clear mask
    std::vector<uint8_t> o_module;
    std::vector<uint8_t> u_module;
    std::vector<uint8_t> nlg_module;
    LiftReport o_report;
    LiftReport u_report;
    LiftReport nlg_report;
    I351_CHECK(module_of(0x007u, o_module, &o_report));      // o
    I351_CHECK(module_of(0x008u, u_module, &u_report));      // u
    I351_CHECK(module_of(0x00Au, nlg_module, &nlg_report));  // nlg
    I351_CHECK(o_module != all_clear);
    I351_CHECK(u_module != all_clear);
    I351_CHECK(nlg_module != all_clear);
    // The byte comparison above is necessary but not sufficient: a form that
    // falls into the unnamed bucket holds a bare I32(0) mask, while the named
    // always-false form builds a select on a false condition, so the two
    // modules differ in bytes even though both answer false.  Dropping the
    // `_o_`/`_u_`/`_nlg_` line from the lifter's table therefore still passes
    // the three checks above.  The lift's own report is the direct signal: an
    // unnamed form is named in `unsupported_opcodes`, a named one is not, so a
    // dropped line fails here.
    I351_CHECK(o_report.unsupported_opcodes.empty());
    I351_CHECK(u_report.unsupported_opcodes.empty());
    I351_CHECK(nlg_report.unsupported_opcodes.empty());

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
              << " compare forms lifted, validated against the real dxil.dll and checked "
                 "against their predicates; the inverted compare lowers to a different "
                 "module\n";
    return 0;
}
