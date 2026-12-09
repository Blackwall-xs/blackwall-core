// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #170: the 64-bit group-shared read-modify-writes.  A 64-bit `ds_*` form
// names a register pair and eight bytes of the block, and DXIL has no atomic on
// more than a dword of group-shared memory (and none at all on a float), so the
// lowering states each change as a compare-exchange loop over the whole pair.
//
// The reference rules live in `src/gpu/rdna2_isa.cpp` (`DsCountSatU64`,
// `DsMskor64`, `DsFloatPickF64`) and the lowering repeats them over DXIL values,
// so the first half of this test checks those rules against hand-computed
// answers and the second half lifts a program for each of the 35 forms and puts
// every one of them through the real `dxil.dll` validator.
//
// The checks that would pass for a wrong lowering are paired with the ones that
// would not:
//   - `ds_add_u64`, `ds_sub_u64` and `ds_rsub_u64` are three different
//     arrangements of the same two operands;
//   - `ds_min_f64` and `ds_max_f64` pick opposite ends of the same order;
//   - `ds_inc_u64` and `ds_dec_u64` are the two directions of the same count;
//   - the `_rtn` twin of a form writes the previous pair where the plain form
//     writes nothing, so their modules differ;
//   - the two-address exchange writes the pair each data operand names into its
//     own slot, so a program that swapped the two data operands differs;
//   - a 64-bit change is not the dword change of the same name.

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_lds64] FAILED: " #cond                    \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

using blackwall::rdna2::DecodeProgram;
using blackwall::rdna2::DsCountSatU64;
using blackwall::rdna2::DsFloatPickF64;
using blackwall::rdna2::DsMskor64;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::Instruction;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::NativeProgram;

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

// DS `ds_<op> vdst, vaddr, data0[, data1], offset`.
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

// Carries every vector result the program computes out through the spill arena,
// so a form that silently kept its destination at the fallback's constant
// produces a module a reader can still tell apart.
void PushVectorSinks(std::vector<uint8_t>& code, uint8_t first, uint8_t last) {
    for (uint8_t v = first; v <= last; ++v) {
        PushScratchSink(code, v, static_cast<uint32_t>(4u * v));
    }
}

// The name the decoder gives the first instruction of `code`.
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
        std::cerr << "[test_rdna2_lds64] no dxil.dll: set BLACKWALL_DXIL\n";
        return false;
    }
    return true;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_rdna2_lds64] validator unavailable for " << what << ": " << vr.error
                  << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_rdna2_lds64] " << what << " rejected: " << vr.error << "\n";
        return false;
    }
    return true;
}

/// Lifts `code` with the optimization fixpoint off - the negative controls
/// compare modules, and folding would make two different lowerings look alike
/// for a reason that has nothing to do with the lowering - and requires the
/// result to pass the real validator with nothing left in the unsupported list.
bool LiftAndValidate(const std::vector<uint8_t>& code, const char* what,
                     std::vector<uint8_t>& out_dxbc) {
    LiftOptions options{};
    options.optimize = false;
    const NativeProgram prog = MakeCompute(code);
    LiftReport report{};
    if (!blackwall::rdna2::LiftRdna2ToDxil(prog, out_dxbc, options, &report).ok()) {
        std::cerr << "[test_rdna2_lds64] " << what << " did not lift\n";
        return false;
    }
    if (!report.unsupported_opcodes.empty()) {
        std::cerr << "[test_rdna2_lds64] " << what << " left '" << report.unsupported_opcodes[0]
                  << "' unlowered\n";
        return false;
    }
    return Validates(out_dxbc, what);
}

uint64_t DoubleBits(double x) {
    uint64_t bits = 0;
    std::memcpy(&bits, &x, sizeof(bits));
    return bits;
}

// One of the 35 forms: its name, its DS opcode and the dwords it returns (zero
// for a form that returns nothing).
struct Form {
    const char* name;
    uint32_t opcode;
    uint8_t result_dwords;
};

// The 35 forms this stage lowers: the 64-bit read-modify-writes with their
// `_rtn` twins, the single-slot exchange, and the two-address exchange.
constexpr Form kForms[] = {
    {"ds_add_u64", 0x040u, 0u},
    {"ds_sub_u64", 0x041u, 0u},
    {"ds_rsub_u64", 0x042u, 0u},
    {"ds_inc_u64", 0x043u, 0u},
    {"ds_dec_u64", 0x044u, 0u},
    {"ds_min_i64", 0x045u, 0u},
    {"ds_max_i64", 0x046u, 0u},
    {"ds_min_u64", 0x047u, 0u},
    {"ds_max_u64", 0x048u, 0u},
    {"ds_and_b64", 0x049u, 0u},
    {"ds_or_b64", 0x04Au, 0u},
    {"ds_xor_b64", 0x04Bu, 0u},
    {"ds_mskor_b64", 0x04Cu, 0u},
    {"ds_cmpst_b64", 0x050u, 0u},
    {"ds_min_f64", 0x052u, 0u},
    {"ds_max_f64", 0x053u, 0u},
    {"ds_add_rtn_u64", 0x060u, 2u},
    {"ds_sub_rtn_u64", 0x061u, 2u},
    {"ds_rsub_rtn_u64", 0x062u, 2u},
    {"ds_inc_rtn_u64", 0x063u, 2u},
    {"ds_dec_rtn_u64", 0x064u, 2u},
    {"ds_min_rtn_i64", 0x065u, 2u},
    {"ds_max_rtn_i64", 0x066u, 2u},
    {"ds_min_rtn_u64", 0x067u, 2u},
    {"ds_max_rtn_u64", 0x068u, 2u},
    {"ds_and_rtn_b64", 0x069u, 2u},
    {"ds_or_rtn_b64", 0x06Au, 2u},
    {"ds_xor_rtn_b64", 0x06Bu, 2u},
    {"ds_mskor_rtn_b64", 0x06Cu, 2u},
    {"ds_wrxchg_rtn_b64", 0x06Du, 2u},
    {"ds_wrxchg2_rtn_b64", 0x06Eu, 4u},
    {"ds_wrxchg2st64_rtn_b64", 0x06Fu, 4u},
    {"ds_cmpst_rtn_b64", 0x070u, 2u},
    {"ds_min_rtn_f64", 0x072u, 2u},
    {"ds_max_rtn_f64", 0x073u, 2u},
};

}  // namespace

int main() {
    SX_CHECK(RequireValidator());

    // 1. `ds_inc_u64`/`ds_dec_u64`: the count stops at the top or the bottom of
    //    the register instead of wrapping it.
    {
        SX_CHECK(DsCountSatU64(0u, true) == 1u);
        SX_CHECK(DsCountSatU64(5u, true) == 6u);
        SX_CHECK(DsCountSatU64(UINT64_MAX, true) == UINT64_MAX);
        SX_CHECK(DsCountSatU64(0u, false) == 0u);
        SX_CHECK(DsCountSatU64(5u, false) == 4u);
        SX_CHECK(DsCountSatU64(UINT64_MAX, false) == UINT64_MAX - 1u);
        // The negative control: the two directions are not the same count, and
        // neither of them wraps the end of the range.
        SX_CHECK(DsCountSatU64(7u, true) != DsCountSatU64(7u, false));
        SX_CHECK(DsCountSatU64(UINT64_MAX, true) != 0u);
    }

    // 2. `ds_mskor_b64`: `(old & ~mask) | (value & mask)` over both dwords, so
    //    a mask that covers one dword leaves the other one as it stood.
    {
        const uint64_t old_bits = 0x1122334455667788ull;
        SX_CHECK(DsMskor64(old_bits, ~0ull, 0xAABBCCDDEEFF0011ull) == 0xAABBCCDDEEFF0011ull);
        SX_CHECK(DsMskor64(old_bits, 0u, 0xAABBCCDDEEFF0011ull) == old_bits);
        SX_CHECK(DsMskor64(old_bits, 0x00000000FFFFFFFFull, 0xAABBCCDDEEFF0011ull) ==
                 0x11223344EEFF0011ull);
        SX_CHECK(DsMskor64(old_bits, 0xFFFFFFFF00000000ull, 0xAABBCCDDEEFF0011ull) ==
                 0xAABBCCDD55667788ull);
        // The mask is the first data operand, so swapping the two is a different
        // answer rather than the same one written twice.
        SX_CHECK(DsMskor64(old_bits, 0x00000000FFFFFFFFull, 0xAABBCCDDEEFF0011ull) !=
                 DsMskor64(old_bits, 0xAABBCCDDEEFF0011ull, 0x00000000FFFFFFFFull));
    }

    // 3. `ds_min_f64`/`ds_max_f64`: the doubles' own order, with the NaN and
    //    signed-zero rules the single-precision pick states.
    {
        const uint64_t one = DoubleBits(1.0);
        const uint64_t two = DoubleBits(2.0);
        const uint64_t neg_one = DoubleBits(-1.0);
        SX_CHECK(DsFloatPickF64(one, two, false) == one);
        SX_CHECK(DsFloatPickF64(one, two, true) == two);
        SX_CHECK(DsFloatPickF64(one, neg_one, false) == neg_one);
        SX_CHECK(DsFloatPickF64(one, neg_one, true) == one);
        // -0 orders below +0, which a plain float comparison would not say.
        const uint64_t pos_zero = 0x0000000000000000ull;
        const uint64_t neg_zero = 0x8000000000000000ull;
        SX_CHECK(DsFloatPickF64(pos_zero, neg_zero, false) == neg_zero);
        SX_CHECK(DsFloatPickF64(pos_zero, neg_zero, true) == pos_zero);
        // A quiet NaN loses to a number in either direction.
        const uint64_t qnan = 0x7FF8000000000000ull;
        SX_CHECK(DsFloatPickF64(one, qnan, false) == one);
        SX_CHECK(DsFloatPickF64(one, qnan, true) == one);
        // Two quiet NaNs answer the data operand.
        const uint64_t qnan2 = 0x7FF8000000000123ull;
        SX_CHECK(DsFloatPickF64(qnan, qnan2, false) == qnan2);
        // A signalling NaN wins, quieted, and the data's is taken first.
        const uint64_t snan = 0x7FF0000000000001ull;
        const uint64_t quieted = snan | 0x0008000000000000ull;
        SX_CHECK(DsFloatPickF64(one, snan, false) == quieted);
        SX_CHECK(DsFloatPickF64(snan, one, true) == quieted);
        // The negative control: the two ends of the order are not one answer.
        SX_CHECK(DsFloatPickF64(one, two, false) != DsFloatPickF64(one, two, true));
    }

    // 4. Every form decodes under the name the table gives it, and the two
    //    forms with two data operands take them both.
    {
        for (const Form& form : kForms) {
            std::vector<uint8_t> code;
            PushDs(code, form.opcode, 2u, 0u, 1u, 3u, 8u);
            const std::string decoded = DecodedName(code);
            if (decoded != form.name) {
                std::cerr << "[test_rdna2_lds64] opcode 0x" << std::hex << form.opcode << std::dec
                          << " decoded as '" << decoded << "'\n";
            }
            SX_CHECK(decoded == form.name);
        }
    }

    // 5. Every form lifts over the group-shared block and passes `dxil.dll`,
    //    with nothing left in the report's unsupported list.
    {
        std::string failures;
        for (const Form& form : kForms) {
            std::vector<uint8_t> code;
            // The destination pair sits clear of the two data pairs, and the
            // two-address exchange returns both previous pairs.
            PushDs(code, form.opcode, 2u, 0u, 4u, 6u, 8u);
            PushVectorSinks(code, 2u, static_cast<uint8_t>(2u + form.result_dwords));
            std::vector<uint8_t> dxbc;
            if (!LiftAndValidate(code, form.name, dxbc)) {
                failures += std::string(" ") + form.name;
            }
        }
        if (!failures.empty()) {
            std::cerr << "[test_rdna2_lds64] not lowered:" << failures << "\n";
        }
        SX_CHECK(failures.empty());
    }

    // 5b. The same forms with the optimization fixpoint on, which is the lift a
    //     runner asks for: the loop around the exchange has to survive the
    //     CFG cleanup and still validate.
    {
        for (const Form& form : kForms) {
            std::vector<uint8_t> code;
            PushDs(code, form.opcode, 2u, 0u, 4u, 6u, 8u);
            PushVectorSinks(code, 2u, static_cast<uint8_t>(2u + form.result_dwords));
            const NativeProgram prog = MakeCompute(code);
            std::vector<uint8_t> dxbc;
            LiftReport report{};
            if (!blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, LiftOptions{}, &report).ok() ||
                !report.unsupported_opcodes.empty() || !Validates(dxbc, form.name)) {
                std::cerr << "[test_rdna2_lds64] " << form.name
                          << " did not lift and validate with the optimizer on\n";
                SX_CHECK(false);
            }
        }
    }

    // 6. The operations that read the same two operands in different orders are
    //    different programs, which is what tells a wrong arrangement apart.
    {
        auto lift = [&](uint32_t opcode) {
            std::vector<uint8_t> code;
            PushDs(code, opcode, 2u, 0u, 4u, 6u, 0u);
            PushVectorSinks(code, 2u, 3u);
            std::vector<uint8_t> dxbc;
            const bool ok = LiftAndValidate(code, "arrangement", dxbc);
            return std::pair<bool, std::vector<uint8_t>>{ok, dxbc};
        };
        const auto add = lift(0x060u);   // ds_add_rtn_u64
        const auto sub = lift(0x061u);   // ds_sub_rtn_u64
        const auto rsub = lift(0x062u);  // ds_rsub_rtn_u64
        const auto min64 = lift(0x065u); // ds_min_rtn_i64
        const auto max64 = lift(0x066u); // ds_max_rtn_i64
        const auto fmin = lift(0x072u);  // ds_min_rtn_f64
        const auto fmax = lift(0x073u);  // ds_max_rtn_f64
        const auto inc = lift(0x063u);   // ds_inc_rtn_u64
        const auto dec = lift(0x064u);   // ds_dec_rtn_u64
        SX_CHECK(add.first && sub.first && rsub.first && min64.first && max64.first &&
                 fmin.first && fmax.first && inc.first && dec.first);
        SX_CHECK(add.second != sub.second);
        SX_CHECK(sub.second != rsub.second);
        SX_CHECK(add.second != rsub.second);
        SX_CHECK(min64.second != max64.second);
        SX_CHECK(fmin.second != fmax.second);
        SX_CHECK(inc.second != dec.second);
        // The float and the integer minimum are not one lowering either: the
        // float one orders -0 below +0 and answers a NaN, the integer one does
        // not.
        SX_CHECK(min64.second != fmin.second);
    }

    // 7. A form with the `_rtn` suffix writes the previous pair where its plain
    //    twin writes nothing, so the two modules differ.
    {
        auto lift = [&](uint32_t opcode) {
            std::vector<uint8_t> code;
            PushDs(code, opcode, 2u, 0u, 4u, 6u, 0u);
            PushVectorSinks(code, 2u, 3u);
            std::vector<uint8_t> dxbc;
            const bool ok = LiftAndValidate(code, "plain against rtn", dxbc);
            return std::pair<bool, std::vector<uint8_t>>{ok, dxbc};
        };
        const auto plain = lift(0x040u);  // ds_add_u64
        const auto rtn = lift(0x060u);    // ds_add_rtn_u64
        SX_CHECK(plain.first && rtn.first);
        SX_CHECK(plain.second != rtn.second);
        const auto and_plain = lift(0x049u);  // ds_and_b64
        const auto and_rtn = lift(0x069u);    // ds_and_rtn_b64
        SX_CHECK(and_plain.first && and_rtn.first);
        SX_CHECK(and_plain.second != and_rtn.second);
    }

    // 8. The two-address exchange writes each data operand's pair into the slot
    //    its own offset names, so two offsets swapped are two slot pairs and the
    //    scaled form addresses slots the unscaled one does not.
    {
        auto lift = [&](uint32_t opcode, uint32_t offsets) {
            std::vector<uint8_t> code;
            PushDs(code, opcode, 2u, 0u, 4u, 6u, offsets);
            PushVectorSinks(code, 2u, 5u);
            std::vector<uint8_t> dxbc;
            const bool ok = LiftAndValidate(code, "two-address exchange", dxbc);
            return std::pair<bool, std::vector<uint8_t>>{ok, dxbc};
        };
        const auto straight = lift(0x06eu, 0x0201u);  // ds_wrxchg2_rtn_b64
        const auto mirrored = lift(0x06eu, 0x0102u);  // the same form, offsets swapped
        const auto scaled = lift(0x06fu, 0x0201u);    // ds_wrxchg2st64_rtn_b64
        SX_CHECK(straight.first && mirrored.first && scaled.first);
        SX_CHECK(straight.second != mirrored.second);
        SX_CHECK(straight.second != scaled.second);
    }

    // 9. A 64-bit change is not the dword change of the same name: the wider
    //    form moves a pair and the dword form a single register.
    {
        std::vector<uint8_t> wide;
        PushDs(wide, 0x040u, 2u, 0u, 4u, 6u, 0u);  // ds_add_u64
        PushVectorSinks(wide, 2u, 3u);
        std::vector<uint8_t> narrow;
        PushDs(narrow, 0x000u, 2u, 0u, 4u, 6u, 0u);  // ds_add_u32
        PushVectorSinks(narrow, 2u, 3u);
        std::vector<uint8_t> wide_dxbc;
        std::vector<uint8_t> narrow_dxbc;
        SX_CHECK(LiftAndValidate(wide, "ds_add_u64", wide_dxbc));
        SX_CHECK(LiftAndValidate(narrow, "ds_add_u32", narrow_dxbc));
        SX_CHECK(wide_dxbc != narrow_dxbc);
    }

    // 10. The forms this stage leaves open are still named rather than silently
    //     zeroed: the float compare-store compares against a NaN payload whose
    //     rule is not established in this tree, and the conditional exchange
    //     names the bit that makes it conditional no better.
    {
        for (const uint32_t opcode : {0x051u, 0x071u, 0x07Eu}) {
            std::vector<uint8_t> code;
            PushDs(code, opcode, 2u, 0u, 4u, 6u, 0u);
            PushVectorSinks(code, 2u, 3u);
            const NativeProgram prog = MakeCompute(code);
            std::vector<uint8_t> dxbc;
            LiftOptions options{};
            options.optimize = false;
            LiftReport report{};
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options, &report).ok());
            SX_CHECK(!report.unsupported_opcodes.empty());
        }
    }

    std::cout << "[test_rdna2_lds64] " << (sizeof(kForms) / sizeof(kForms[0]))
              << " 64-bit LDS forms lowered and validated\n";
    return 0;
}
