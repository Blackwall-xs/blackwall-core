// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #170 (stage F40): the group-shared forms that stage F41 still reported
// as unsupported - the wrapping counter (`ds_wrap_rtn_b32`), the wave counters
// (`ds_append`, `ds_consume`, `ds_ordered_count`) and the six device-scope
// semaphores (`ds_gws_*`).
//
// The rules that have a bit pattern to get right live in `src/gpu/rdna2_isa.cpp`
// (`DsWrapRtnB32`, `DsAppendCount`) and the lowering repeats them over DXIL
// values, so the first half of this test checks those rules against
// hand-computed answers and the second half lifts a program per form and
// requires each one to pass the real `dxil.dll` validator with nothing left in
// the report's unsupported list.
//
// The checks that would pass for a wrong lowering are paired with the ones that
// would not:
//   - `ds_wrap_rtn_b32` is not `ds_add_rtn_u32`: it subtracts where the value
//     is at or above the first data operand and only adds below it;
//   - `ds_append` and `ds_consume` move the same counter in opposite
//     directions, so their modules differ, and both differ from
//     `ds_ordered_count`'s unary increment;
//   - each of the six GDS forms is its own program: the two clearing forms are
//     stores, the two signal forms are atomic adds, and the barrier is a
//     barrier;
//   - the 64-bit and `_src2` forms F40 closed still lower, with nothing left in
//     the report.

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_lds_tail] FAILED: " #cond                 \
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
using blackwall::rdna2::DsAppendCount;
using blackwall::rdna2::DsWrapRtnB32;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::Instruction;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::NativeProgram;

// --- Encoding -------------------------------------------------------------

void PushWord(std::vector<uint8_t>& code, uint32_t w) {
    for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
}

void PushEndpgm(std::vector<uint8_t>& code) { PushWord(code, (0x17Fu << 23) | (1u << 16)); }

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
        std::cerr << "[test_rdna2_lds_tail] no dxil.dll: set BLACKWALL_DXIL\n";
        return false;
    }
    return true;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_rdna2_lds_tail] validator unavailable for " << what << ": "
                  << vr.error << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_rdna2_lds_tail] " << what << " rejected: " << vr.error << "\n";
        return false;
    }
    return true;
}

/// Lifts `code` with the optimization fixpoint off - the negative controls
/// compare modules and folding would hide a wrong lowering - and requires the
/// result to pass the real validator with nothing left in the unsupported list.
bool LiftAndValidate(const std::vector<uint8_t>& code, const char* what,
                     std::vector<uint8_t>* out = nullptr) {
    LiftOptions options{};
    options.optimize = false;
    const NativeProgram prog = MakeCompute(code);
    std::vector<uint8_t> dxbc;
    LiftReport report{};
    if (!blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options, &report).ok()) {
        std::cerr << "[test_rdna2_lds_tail] " << what << " did not lift\n";
        return false;
    }
    if (!report.unsupported_opcodes.empty()) {
        std::cerr << "[test_rdna2_lds_tail] " << what << " left '"
                  << report.unsupported_opcodes[0] << "' unlowered\n";
        return false;
    }
    if (out != nullptr) *out = dxbc;
    return Validates(dxbc, what);
}

// One of the forms: its name, its DS opcode, the data register count it names
// and the dwords its destination takes.
struct Form {
    const char* name;
    uint32_t opcode;
    uint8_t data_operands;
    uint8_t result_dwords;
};

// The tail this stage closes.
constexpr Form kForms[] = {
    {"ds_wrap_rtn_b32", 0x034u, 2u, 1u},
    {"ds_append", 0x03Eu, 0u, 1u},
    {"ds_consume", 0x03Du, 0u, 1u},
    {"ds_ordered_count", 0x03Fu, 0u, 1u},
    {"ds_gws_sema_release_all", 0x018u, 0u, 0u},
    {"ds_gws_init", 0x019u, 1u, 0u},
    {"ds_gws_sema_v", 0x01Au, 0u, 0u},
    {"ds_gws_sema_br", 0x01Bu, 1u, 0u},
    {"ds_gws_sema_p", 0x01Cu, 0u, 0u},
    {"ds_gws_barrier", 0x01Du, 1u, 0u},
};

// The 64-bit and `_src2` forms F40 also names, so a regression in the F41
// lowering shows up here as well.
constexpr Form kF40Forms[] = {
    {"ds_add_u64", 0x040u, 1u, 0u},
    {"ds_min_i64", 0x045u, 1u, 0u},
    {"ds_max_f64", 0x053u, 1u, 0u},
    {"ds_add_rtn_u64", 0x060u, 1u, 2u},
    {"ds_add_src2_u32", 0x080u, 0u, 0u},
    {"ds_min_src2_f32", 0x092u, 0u, 0u},
    {"ds_add_src2_u64", 0x0C0u, 0u, 0u},
};

std::vector<uint8_t> ProgramOf(const Form& form, uint32_t offset = 8u) {
    std::vector<uint8_t> code;
    PushDs(code, form.opcode, 2u, 0u, 4u, 6u, offset);
    for (uint8_t k = 0; k < form.result_dwords; ++k) {
        PushScratchSink(code, static_cast<uint8_t>(2u + k), 4u * (2u + k));
    }
    return code;
}

}  // namespace

int main() {
    SX_CHECK(RequireValidator());

    // 1. `ds_wrap_rtn_b32`: at or above the subtract operand the count comes
    //    down by it, below it the add operand takes it up.  The negative
    //    controls are the answers a plain subtract, a plain add and a saturating
    //    count would give, none of which is this rule.
    {
        SX_CHECK(DsWrapRtnB32(10u, 4u, 100u) == 6u);
        SX_CHECK(DsWrapRtnB32(4u, 4u, 100u) == 0u);
        SX_CHECK(DsWrapRtnB32(3u, 4u, 100u) == 103u);
        SX_CHECK(DsWrapRtnB32(0u, 4u, 7u) == 7u);
        SX_CHECK(DsWrapRtnB32(0u, 1u, 0u) == 0u);
        // Not a subtract and not an add.
        SX_CHECK(DsWrapRtnB32(3u, 4u, 100u) != 0u);
        SX_CHECK(DsWrapRtnB32(3u, 4u, 100u) != 3u + 4u);
        // Within the window a wrap is a subtraction modulo `down + up`, so a
        // count already inside the window never leaves it.
        for (uint32_t v = 0; v < 7u; ++v) {
            SX_CHECK(DsWrapRtnB32(v, 4u, 3u) < 7u);
        }
    }

    // 2. `ds_append`/`ds_consume`: the counter moves by the wave's active lane
    //    count, up for one and down for the other, and stops at the ends of the
    //    dword instead of wrapping.
    {
        SX_CHECK(DsAppendCount(0u, 4u, true) == 4u);
        SX_CHECK(DsAppendCount(10u, 4u, false) == 6u);
        SX_CHECK(DsAppendCount(10u, 4u, true) == 14u);
        SX_CHECK(DsAppendCount(0u, 4u, false) == 0u);
        SX_CHECK(DsAppendCount(2u, 4u, false) == 0u);
        SX_CHECK(DsAppendCount(UINT32_MAX - 2u, 4u, true) == UINT32_MAX);
        // The two directions are not the same count, and neither wraps.
        SX_CHECK(DsAppendCount(10u, 4u, true) != DsAppendCount(10u, 4u, false));
        SX_CHECK(DsAppendCount(0u, 1u, false) != UINT32_MAX);
    }

    // 3. Every tail form decodes under the name the table gives it.
    {
        for (const Form& form : kForms) {
            const std::string decoded = DecodedName(ProgramOf(form));
            if (decoded != form.name) {
                std::cerr << "[test_rdna2_lds_tail] opcode 0x" << std::hex << form.opcode
                          << std::dec << " decoded as '" << decoded << "'\n";
            }
            SX_CHECK(decoded == form.name);
        }
    }

    // 4. Every tail form lifts over the group-shared block and passes `dxil.dll`
    //    with nothing left in the report.
    {
        std::string failures;
        for (const Form& form : kForms) {
            if (!LiftAndValidate(ProgramOf(form), form.name)) {
                failures += std::string(" ") + form.name;
            }
        }
        if (!failures.empty()) {
            std::cerr << "[test_rdna2_lds_tail] not lowered:" << failures << "\n";
        }
        SX_CHECK(failures.empty());
    }

    // 4b. The same forms with the optimization fixpoint on, which is the lift a
    //     runner asks for.
    {
        for (const Form& form : kForms) {
            const NativeProgram prog = MakeCompute(ProgramOf(form));
            std::vector<uint8_t> dxbc;
            LiftReport report{};
            if (!blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, LiftOptions{}, &report).ok() ||
                !report.unsupported_opcodes.empty() || !Validates(dxbc, form.name)) {
                std::cerr << "[test_rdna2_lds_tail] " << form.name
                          << " did not lift and validate with the optimizer on\n";
                SX_CHECK(false);
            }
        }
    }

    // 5. The 64-bit and `_src2` forms F40 names still lower, also with nothing
    //    left in the report.
    {
        std::string failures;
        for (const Form& form : kF40Forms) {
            if (!LiftAndValidate(ProgramOf(form), form.name)) {
                failures += std::string(" ") + form.name;
            }
        }
        if (!failures.empty()) {
            std::cerr << "[test_rdna2_lds_tail] 64-bit/_src2 not lowered:" << failures << "\n";
        }
        SX_CHECK(failures.empty());
    }

    // 6. The arrangements a wrong lowering would collapse to differ: a wrap is
    //    not a plain add or subtract, append is not consume, and the unary
    //    ordered count is neither.
    {
        const auto lift = [&](uint32_t opcode, std::vector<uint8_t>* out) {
            std::vector<uint8_t> code;
            PushDs(code, opcode, 2u, 0u, 4u, 6u, 0u);
            PushScratchSink(code, 2u, 8u);
            return LiftAndValidate(code, "arrangement", out);
        };
        std::vector<uint8_t> wrap;
        std::vector<uint8_t> add;
        std::vector<uint8_t> append;
        std::vector<uint8_t> consume;
        std::vector<uint8_t> ordered;
        SX_CHECK(lift(0x034u, &wrap));    // ds_wrap_rtn_b32
        SX_CHECK(lift(0x020u, &add));     // ds_add_rtn_u32
        SX_CHECK(lift(0x03Eu, &append));  // ds_append
        SX_CHECK(lift(0x03Du, &consume)); // ds_consume
        SX_CHECK(lift(0x03Fu, &ordered)); // ds_ordered_count
        SX_CHECK(wrap != add);
        SX_CHECK(append != consume);
        SX_CHECK(append != ordered);
        SX_CHECK(consume != ordered);
    }

    // 7. The GDS forms are each their own program: the clearing ones are stores,
    //    the signalling ones atomic adds and the barrier a barrier.
    {
        const auto lift = [&](uint32_t opcode, std::vector<uint8_t>* out) {
            std::vector<uint8_t> code;
            // Seed v4 from the block so the data operand is a real value and
            // not a constant the lifter can fold: `ds_gws_init` then stores a
            // value where `ds_gws_sema_release_all` stores a clear.
            PushDs(code, 0x036u, 4u, 0u, 0u, 0u, 0u);
            PushDs(code, opcode, 2u, 0u, 4u, 6u, 0u);
            return LiftAndValidate(code, "gds", out);
        };
        std::vector<uint8_t> release_all;
        std::vector<uint8_t> init;
        std::vector<uint8_t> sema_v;
        std::vector<uint8_t> sema_br;
        std::vector<uint8_t> sema_p;
        std::vector<uint8_t> barrier;
        SX_CHECK(lift(0x018u, &release_all));
        SX_CHECK(lift(0x019u, &init));
        SX_CHECK(lift(0x01Au, &sema_v));
        SX_CHECK(lift(0x01Bu, &sema_br));
        SX_CHECK(lift(0x01Cu, &sema_p));
        SX_CHECK(lift(0x01Du, &barrier));
        SX_CHECK(release_all != init);
        SX_CHECK(sema_v != sema_p);
        SX_CHECK(sema_v != sema_br);
        SX_CHECK(barrier != sema_v);
        SX_CHECK(barrier != release_all);
    }

    std::cout << "[test_rdna2_lds_tail] " << (sizeof(kForms) / sizeof(kForms[0]))
              << " group-shared tail forms lowered and validated\n";
    return 0;
}
