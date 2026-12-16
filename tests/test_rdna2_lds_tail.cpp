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
//     the report;
//   - an LDS BVH stack slot at or past the declared block answers zero on a
//     read and drops a write, so a bad stack address never reaches dword 0.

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
using blackwall::rdna2::DsBvhStackForm;
using blackwall::rdna2::DsBvhStackResult;
using blackwall::rdna2::DsBvhStackStep;
using blackwall::rdna2::DsWrapRtnB32;
using blackwall::rdna2::kDsBvhInvalidNode;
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

// `v_mov_b32 vdst, literal`: a VOP1 with the literal source (255) and the
// 32-bit literal in the word that follows.
void PushMovLiteral(std::vector<uint8_t>& code, uint8_t vdst, uint32_t value) {
    PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) | (0x001u << 9) | 255u);
    PushWord(code, value);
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

    // 2b. The four LDS BVH stack forms (issue #461): the reference rule the
    //     lowering repeats.  The RDNA4 layout packs the base dword at bits
    //     28:15 and the rolling slot at bits 14:10; the RDNA3 layout packs the
    //     base at bits 31:18 and the byte index at bits 15:0.  The status bits,
    //     the DATA_VALID rules and the two-pop form are each checked.
    {
        const uint32_t data0 = 0x100u;
        const uint32_t addr4 = (8u << 15) | (1u << 29);  // base 8, slot 0, flag 29
        // Push three, return DATA1[3] when it is valid: no pop, slot 3.
        std::vector<uint32_t> lds(64, 0u);
        const uint32_t d_push[8] = {0x200u, 0x300u, 0x400u, 0x500u, 0u, 0u, 0u, 0u};
        const DsBvhStackResult pushed = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr4, data0, d_push, 4u, lds.data(),
            static_cast<uint32_t>(lds.size()));
        SX_CHECK(pushed.returned0 == 0x500u);
        SX_CHECK(pushed.returned1 == kDsBvhInvalidNode);
        SX_CHECK(lds[8] == 0x200u && lds[9] == 0x300u && lds[10] == 0x400u);
        SX_CHECK(((pushed.new_addr >> 10) & 0x1Fu) == 3u);
        SX_CHECK((pushed.new_addr & 0x1Fu) == 0u);           // status preserved
        SX_CHECK((pushed.new_addr & (1u << 29)) != 0u);      // flag preserved
        SX_CHECK((pushed.new_addr & (0x3FFFu << 15)) == (8u << 15));

        // DATA1[3] invalid => pop the last pushed slot (0x400), leave
        // INVALID_NODE there and retreat the rolling slot to 2.
        std::vector<uint32_t> lds_pop(64, 0u);
        const uint32_t d_pop[8] = {0x200u, 0x300u, 0x400u, kDsBvhInvalidNode,
                                   0u, 0u, 0u, 0u};
        const DsBvhStackResult popped = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr4, data0, d_pop, 4u, lds_pop.data(),
            static_cast<uint32_t>(lds_pop.size()));
        SX_CHECK(popped.returned0 == 0x400u);
        SX_CHECK(lds_pop[10] == kDsBvhInvalidNode);
        SX_CHECK(((popped.new_addr >> 10) & 0x1Fu) == 2u);
        SX_CHECK(popped.new_addr != pushed.new_addr);

        // An entry equal to DATA0 is not pushed and ends the push run; the
        // entry after it is not reached, and a valid DATA1[3] still returns.
        std::vector<uint32_t> lds_last(64, 0u);
        const uint32_t d_last[8] = {0x200u, data0, 0x400u, 0x500u, 0u, 0u, 0u, 0u};
        const DsBvhStackResult matched = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr4, data0, d_last, 4u, lds_last.data(),
            static_cast<uint32_t>(lds_last.size()));
        SX_CHECK(lds_last[8] == 0x200u);
        SX_CHECK(lds_last[9] == 0u);  // 0x400 was not pushed after the break
        SX_CHECK(matched.returned0 == 0x500u);
        SX_CHECK(((matched.new_addr >> 10) & 0x1Fu) == 1u);

        // Push eight's seven entries, then pop one and the tri-pop second: the
        // two returned dwords are the top two entries, 7 then 6, and both
        // slots become INVALID_NODE.
        std::vector<uint32_t> lds_two(64, 0u);
        const uint32_t d_two[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, kDsBvhInvalidNode};
        const DsBvhStackResult twice = DsBvhStackStep(
            DsBvhStackForm::kPush8Pop2B64, addr4, data0, d_two, 8u, lds_two.data(),
            static_cast<uint32_t>(lds_two.size()));
        SX_CHECK(twice.returned0 == 7u);
        SX_CHECK(twice.returned1 == 6u);
        SX_CHECK(lds_two[14] == kDsBvhInvalidNode && lds_two[13] == kDsBvhInvalidNode);
        SX_CHECK(((twice.new_addr >> 10) & 0x1Fu) == 5u);

        // The second pop happens only when the next slot holds a valid entry;
        // an all-INVALID stack leaves the upper dword INVALID_NODE.
        std::vector<uint32_t> lds_none(64, kDsBvhInvalidNode);
        const uint32_t d_none[8] = {kDsBvhInvalidNode, kDsBvhInvalidNode, kDsBvhInvalidNode,
                                    kDsBvhInvalidNode, kDsBvhInvalidNode, kDsBvhInvalidNode,
                                    kDsBvhInvalidNode, 0x900u};
        const DsBvhStackResult none = DsBvhStackStep(
            DsBvhStackForm::kPush8Pop2B64, addr4, data0, d_none, 8u, lds_none.data(),
            static_cast<uint32_t>(lds_none.size()));
        SX_CHECK(none.returned0 == 0x900u);
        SX_CHECK(none.returned1 == kDsBvhInvalidNode);
        SX_CHECK(((none.new_addr >> 10) & 0x1Fu) == 0u);

        // The push-8/pop-1 form on its own: seven entries pushed, DATA1[7]
        // returned when it is valid, slot 7.
        std::vector<uint32_t> lds_eight(64, 0u);
        const uint32_t d_eight[8] = {0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u, 0x80u};
        const DsBvhStackResult push8 = DsBvhStackStep(
            DsBvhStackForm::kPush8Pop1B32, addr4, data0, d_eight, 8u, lds_eight.data(),
            static_cast<uint32_t>(lds_eight.size()));
        SX_CHECK(lds_eight[8] == 0x10u && lds_eight[14] == 0x70u);
        SX_CHECK(lds_eight[15] == 0u);
        SX_CHECK(push8.returned0 == 0x80u);
        SX_CHECK(((push8.new_addr >> 10) & 0x1Fu) == 7u);
        // With DATA1[7] invalid it pops the seventh entry and retreats to 6.
        std::vector<uint32_t> lds_eight_pop(64, 0u);
        const uint32_t d_eight_pop[8] = {0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u,
                                         kDsBvhInvalidNode};
        const DsBvhStackResult pop8 = DsBvhStackStep(
            DsBvhStackForm::kPush8Pop1B32, addr4, data0, d_eight_pop, 8u,
            lds_eight_pop.data(), static_cast<uint32_t>(lds_eight_pop.size()));
        SX_CHECK(pop8.returned0 == 0x70u);
        SX_CHECK(lds_eight_pop[14] == kDsBvhInvalidNode);
        SX_CHECK(((pop8.new_addr >> 10) & 0x1Fu) == 6u);

        // A DATA0 of INVALID_NODE: an INVALID_NODE entry then fails the
        // validity test and also ends the push run, so the entry after it is
        // not reached; the pop then takes back the one entry that was pushed.
        std::vector<uint32_t> lds_corner(64, 0u);
        const uint32_t d_corner[8] = {0x11u, kDsBvhInvalidNode, 0x22u, kDsBvhInvalidNode,
                                      0u, 0u, 0u, 0u};
        const DsBvhStackResult corner = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr4, kDsBvhInvalidNode, d_corner, 4u,
            lds_corner.data(), static_cast<uint32_t>(lds_corner.size()));
        SX_CHECK(corner.returned0 == 0x11u);
        SX_CHECK(lds_corner[8] == kDsBvhInvalidNode);  // the pop cleared it
        SX_CHECK(lds_corner[9] == 0u);   // 0x22 was not pushed after the run ended
        SX_CHECK(((corner.new_addr >> 10) & 0x1Fu) == 0u);

        // The RDNA3 layout: base 4 at bits 31:18, byte index at bits 15:0.
        std::vector<uint32_t> lds3(64, 0u);
        const uint32_t addr3 = (4u << 18);
        const uint32_t d_rtn[8] = {0xau, 0xbu, 0xcu, 0xdu, 0u, 0u, 0u, 0u};
        const DsBvhStackResult rtn = DsBvhStackStep(
            DsBvhStackForm::kRtnB32, addr3, data0, d_rtn, 4u, lds3.data(),
            static_cast<uint32_t>(lds3.size()));
        SX_CHECK(lds3[4] == 0xau && lds3[5] == 0xbu && lds3[6] == 0xcu);
        SX_CHECK(rtn.returned0 == 0xdu);
        SX_CHECK((rtn.new_addr >> 18) == 4u);
        SX_CHECK((rtn.new_addr & 0xFFFFu) == 12u);
        // All four DATA1 entries are invalid: this call pushes nothing and
        // pops the previous call's top entry (0xc) off the stack it built.
        const uint32_t d_back[8] = {kDsBvhInvalidNode, kDsBvhInvalidNode,
                                     kDsBvhInvalidNode, kDsBvhInvalidNode, 0u, 0u, 0u, 0u};
        const DsBvhStackResult back = DsBvhStackStep(
            DsBvhStackForm::kRtnB32, rtn.new_addr, data0, d_back, 4u, lds3.data(),
            static_cast<uint32_t>(lds3.size()));
        SX_CHECK(back.returned0 == 0xcu);
        SX_CHECK((back.new_addr & 0xFFFFu) == 8u);
        SX_CHECK(lds3[6] == kDsBvhInvalidNode);

        // An empty RDNA3 stack answers INVALID_NODE and does not underflow the
        // byte index below zero.
        const uint32_t d_empty[8] = {kDsBvhInvalidNode, kDsBvhInvalidNode, kDsBvhInvalidNode,
                                     kDsBvhInvalidNode, 0u, 0u, 0u, 0u};
        const DsBvhStackResult empty = DsBvhStackStep(
            DsBvhStackForm::kRtnB32, addr3, data0, d_empty, 4u, lds3.data(),
            static_cast<uint32_t>(lds3.size()));
        SX_CHECK(empty.returned0 == kDsBvhInvalidNode);
        SX_CHECK(empty.new_addr == addr3);
    }

    // 2c. An address at and past the declared LDS block (issue #461 round-1
    //     fix): a slot at or past `lds_dwords` answers zero on a read and is
    //     dropped on a write, so neither a push nor a pop's INVALID_NODE clear
    //     lands in dword 0 of the block.  Dword 0 holds a marker that a
    //     clamped access would answer or overwrite, so each check below fails
    //     for the clamp-to-0 rule and passes for the documented one.
    {
        const uint32_t data0 = 0x100u;
        const uint32_t lds_dwords = 16u;   // a 64-byte block
        const uint32_t addr_at = 16u << 15;     // RDNA4, base 16: the first dword past it
        const uint32_t addr_past = 40u << 15;   // RDNA4, base 40: well past it
        const uint32_t marker = 0xABC00000u;

        for (const uint32_t addr : {addr_at, addr_past}) {
            // A push of valid entries is dropped: dword 0 keeps the marker and
            // every other dword of the block stays zero.  DATA1[3] is valid,
            // so the answer is returned without a pop.
            std::vector<uint32_t> lds(lds_dwords, 0u);
            lds[0] = marker;
            const uint32_t d_push[8] = {0x200u, 0x300u, 0x400u, 0x500u, 0u, 0u, 0u, 0u};
            const DsBvhStackResult pushed = DsBvhStackStep(
                DsBvhStackForm::kPush4Pop1B32, addr, data0, d_push, 4u, lds.data(),
                lds_dwords);
            SX_CHECK(pushed.returned0 == 0x500u);
            SX_CHECK(lds[0] == marker);
            for (uint32_t i = 1u; i < lds_dwords; ++i) SX_CHECK(lds[i] == 0u);
            SX_CHECK(((pushed.new_addr >> 10) & 0x1Fu) == 3u);
            SX_CHECK((pushed.new_addr & (0x3FFFu << 15)) == (addr & (0x3FFFu << 15)));

            // DATA1[3] invalid: the pop reads past the block and answers 0,
            // not dword 0's marker, and its INVALID_NODE clear is dropped.
            std::vector<uint32_t> lds_pop(lds_dwords, 0u);
            lds_pop[0] = marker;
            const uint32_t d_pop[8] = {0x200u, 0x300u, 0x400u, kDsBvhInvalidNode,
                                       0u, 0u, 0u, 0u};
            const DsBvhStackResult popped = DsBvhStackStep(
                DsBvhStackForm::kPush4Pop1B32, addr, data0, d_pop, 4u, lds_pop.data(),
                lds_dwords);
            SX_CHECK(popped.returned0 == 0u);
            SX_CHECK(popped.returned0 != marker);
            SX_CHECK(lds_pop[0] == marker);
            SX_CHECK(((popped.new_addr >> 10) & 0x1Fu) == 2u);
        }

        // The two-pop form past the block: both pops read zero and drop their
        // clears.  Zero is not INVALID_NODE and not DATA0, so the second pop
        // counts as valid and returns zero too.
        {
            std::vector<uint32_t> lds(lds_dwords, 0u);
            lds[0] = marker;
            const uint32_t d_two[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, kDsBvhInvalidNode};
            const DsBvhStackResult twice = DsBvhStackStep(
                DsBvhStackForm::kPush8Pop2B64, addr_at, data0, d_two, 8u, lds.data(),
                lds_dwords);
            SX_CHECK(twice.returned0 == 0u);
            SX_CHECK(twice.returned1 == 0u);
            SX_CHECK(((twice.new_addr >> 10) & 0x1Fu) == 5u);
            SX_CHECK(lds[0] == marker);
            for (uint32_t i = 1u; i < lds_dwords; ++i) SX_CHECK(lds[i] == 0u);
        }

        // The last slot inside the block still works: the zero and the drops
        // above are the block's boundary and not the stack being ignored.
        {
            std::vector<uint32_t> lds(lds_dwords, 0u);
            lds[0] = marker;
            const uint32_t addr_in = 15u << 15;   // RDNA4 base 15: the last dword
            const uint32_t d_in[8] = {0x600u, kDsBvhInvalidNode, kDsBvhInvalidNode,
                                      kDsBvhInvalidNode, 0u, 0u, 0u, 0u};
            const DsBvhStackResult in = DsBvhStackStep(
                DsBvhStackForm::kPush4Pop1B32, addr_in, data0, d_in, 4u, lds.data(),
                lds_dwords);
            SX_CHECK(in.returned0 == 0x600u);       // pushed there, then popped back
            SX_CHECK(lds[15] == kDsBvhInvalidNode); // the clear landed inside the block
            SX_CHECK(lds[0] == marker);
        }

        // The RDNA3 layout: base 16 at bits 31:18, byte index at bits 15:0.
        // Three pushes move the byte index to 12; the pop retreats it to 8 and
        // reads dword 18, past a 16-dword block, so the answer is 0 and dword
        // 0 keeps the marker.
        {
            std::vector<uint32_t> lds(lds_dwords, 0u);
            lds[0] = marker;
            const uint32_t addr3_at = 16u << 18;
            const uint32_t d3[8] = {0xa0u, 0xb0u, 0xc0u, kDsBvhInvalidNode, 0u, 0u, 0u, 0u};
            const DsBvhStackResult r3 = DsBvhStackStep(
                DsBvhStackForm::kRtnB32, addr3_at, data0, d3, 4u, lds.data(), lds_dwords);
            SX_CHECK(r3.returned0 == 0u);
            SX_CHECK(r3.returned0 != marker);
            SX_CHECK(lds[0] == marker);
            SX_CHECK((r3.new_addr & 0xFFFFu) == 8u);
            SX_CHECK((r3.new_addr >> 18u) == 16u);
        }

        // A null block and a zero-length block answer zero and drop every
        // write as well, so the boundary check holds for both guards.
        {
            const uint32_t d_null[8] = {0x200u, 0x300u, 0x400u, kDsBvhInvalidNode,
                                        0u, 0u, 0u, 0u};
            const DsBvhStackResult none = DsBvhStackStep(
                DsBvhStackForm::kPush4Pop1B32, addr_at, data0, d_null, 4u, nullptr, 0u);
            SX_CHECK(none.returned0 == 0u);
            std::vector<uint32_t> lds(lds_dwords, 0u);
            lds[0] = marker;
            const DsBvhStackResult zero_block = DsBvhStackStep(
                DsBvhStackForm::kPush4Pop1B32, 0u, data0, d_null, 4u, lds.data(), 0u);
            SX_CHECK(zero_block.returned0 == 0u);
            SX_CHECK(lds[0] == marker);
        }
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

    // 8. The four LDS BVH stack forms (issue #461): each decodes under its
    //    table name, lifts over the group-shared block with nothing left in the
    //    report and passes `dxil.dll`, with the optimizer off and on.  The four
    //    forms must be four different modules: the RDNA3 and RDNA4 address
    //    layouts differ, the push-4 and push-8 forms read different DATA1
    //    widths, and the two-pop form writes a second result dword.
    {
        const Form bvh[] = {
            {"ds_bvh_stack_rtn_b32", 0x0adu, 2u, 1u},
            {"ds_bvh_stack_push4_pop1_rtn_b32", 0x0e0u, 2u, 1u},
            {"ds_bvh_stack_push8_pop1_rtn_b32", 0x0e1u, 2u, 1u},
            {"ds_bvh_stack_push8_pop2_rtn_b64", 0x0e2u, 2u, 2u},
        };
        std::vector<std::vector<uint8_t>> modules;
        for (const Form& form : bvh) {
            if (DecodedName(ProgramOf(form)) != form.name) {
                std::cerr << "[test_rdna2_lds_tail] BVH stack opcode 0x" << std::hex
                          << form.opcode << std::dec << " decoded as '"
                          << DecodedName(ProgramOf(form)) << "'\n";
                SX_CHECK(false);
            }
            std::vector<uint8_t> dxbc;
            SX_CHECK(LiftAndValidate(ProgramOf(form), form.name, &dxbc));
            modules.push_back(dxbc);
            const NativeProgram prog = MakeCompute(ProgramOf(form));
            std::vector<uint8_t> optimized;
            LiftReport report{};
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, optimized, LiftOptions{}, &report).ok());
            SX_CHECK(report.unsupported_opcodes.empty());
            SX_CHECK(Validates(optimized, form.name));
        }
        for (size_t i = 0; i < modules.size(); ++i) {
            for (size_t j = i + 1u; j < modules.size(); ++j) {
                SX_CHECK(modules[i] != modules[j]);
            }
        }
    }

    // 9. The lowered LDS stack address guard (issue #461 round-1 fix): the same
    //    push/pop program with a 64-byte block (16 dwords) and a base on the
    //    block's last dword, at its first dword past the end and well past it.
    //    The lowering bounds every slot access, so all three lift whole and
    //    pass `dxil.dll` with the optimizer off and on.  The answers the
    //    bounded lowering computes (zero for a read past the block, a dropped
    //    write, dword 0 untouched) are the reference rule block 2c pins; the
    //    emitted DXIL is not executed in this test.
    {
        const uint32_t addrs[] = {15u << 15, 16u << 15, 40u << 15};
        for (const uint32_t addr : addrs) {
            std::vector<uint8_t> code;
            PushMovLiteral(code, 0u, addr);              // v0 = stack address
            PushMovLiteral(code, 4u, 0x100u);            // v4 = DATA0
            PushMovLiteral(code, 6u, 0x200u);            // v6..v9 = DATA1
            PushMovLiteral(code, 7u, 0x300u);
            PushMovLiteral(code, 8u, 0x400u);
            PushMovLiteral(code, 9u, kDsBvhInvalidNode);  // DATA1[3] invalid: pop
            PushDs(code, 0x0e0u, 2u, 0u, 4u, 6u, 0u);    // ds_bvh_stack_push4_pop1_rtn_b32
            PushScratchSink(code, 2u, 8u);               // sink the returned dword
            PushScratchSink(code, 0u, 12u);              // sink the updated address
            NativeProgram prog = MakeCompute(code);
            prog.lds_bytes = 64u;                        // 16 dwords
            std::vector<uint8_t> dxbc;
            LiftReport report{};
            LiftOptions options{};
            options.optimize = false;
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options, &report).ok());
            SX_CHECK(report.unsupported_opcodes.empty());
            SX_CHECK(Validates(dxbc, "bvh stack at or past the LDS block"));
            std::vector<uint8_t> optimized;
            LiftReport opt_report{};
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, optimized, LiftOptions{},
                                                       &opt_report).ok());
            SX_CHECK(opt_report.unsupported_opcodes.empty());
            SX_CHECK(Validates(optimized, "bvh stack at or past the LDS block, optimizer on"));
        }
    }

    std::cout << "[test_rdna2_lds_tail] " << (sizeof(kForms) / sizeof(kForms[0]))
              << " group-shared tail forms lowered and validated, 4 BVH stack forms"
              << " lowered and validated\n";
    return 0;
}
