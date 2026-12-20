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
    //     28:15, the rolling slot at bits 14:10 and the status fields at bits
    //     9:0 and 31:29; the RDNA3 layout packs the base at bits 31:18 and the
    //     byte index at bits 15:0.  The status fields, the DATA_VALID rules
    //     and the two-pop form are each checked.  Every call passes stack
    //     size 8 (RDNA4 offset0[4:0] = 8, RDNA3 offset1[5:4] = 0) unless it
    //     names another size.
    {
        const uint32_t data0 = 0x100u;
        const uint32_t addr4 = (8u << 15) | (1u << 29);  // base 8, slot 0, stale bit 29
        // Push three, return DATA1[3] when it is valid: no pop, slot 3, three
        // valid entries, no TLAS entries and no overflow.  The stale bit 29
        // is rewritten from entries_to_tlas being zero.
        std::vector<uint32_t> lds(64, 0u);
        const uint32_t d_push[8] = {0x200u, 0x300u, 0x400u, 0x500u, 0u, 0u, 0u, 0u};
        const DsBvhStackResult pushed = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr4, data0, d_push, 4u, 8u, 0u, lds.data(),
            static_cast<uint32_t>(lds.size()));
        SX_CHECK(pushed.returned0 == 0x500u);
        SX_CHECK(pushed.returned1 == kDsBvhInvalidNode);
        SX_CHECK(lds[8] == 0x200u && lds[9] == 0x300u && lds[10] == 0x400u);
        SX_CHECK(((pushed.new_addr >> 10) & 0x1Fu) == 3u);
        SX_CHECK((pushed.new_addr & 0x1Fu) == 3u);            // valid_entries
        SX_CHECK(((pushed.new_addr >> 5) & 0x1Fu) == 0u);     // entries_to_tlas
        SX_CHECK((pushed.new_addr & (1u << 29)) == 0u);       // has_tlas_in_stack
        SX_CHECK((pushed.new_addr & (1u << 30)) == 0u);       // has_overflowed
        SX_CHECK((pushed.new_addr & (1u << 31)) == 0u);       // blas_to_tlas_pop
        SX_CHECK((pushed.new_addr & (0x3FFFu << 15)) == (8u << 15));

        // DATA1[3] invalid => pop the last pushed slot (0x400), leave
        // INVALID_NODE there and retreat the rolling slot to 2 with two valid
        // entries left.
        std::vector<uint32_t> lds_pop(64, 0u);
        const uint32_t d_pop[8] = {0x200u, 0x300u, 0x400u, kDsBvhInvalidNode,
                                   0u, 0u, 0u, 0u};
        const DsBvhStackResult popped = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr4, data0, d_pop, 4u, 8u, 0u, lds_pop.data(),
            static_cast<uint32_t>(lds_pop.size()));
        SX_CHECK(popped.returned0 == 0x400u);
        SX_CHECK(lds_pop[10] == kDsBvhInvalidNode);
        SX_CHECK(((popped.new_addr >> 10) & 0x1Fu) == 2u);
        SX_CHECK((popped.new_addr & 0x1Fu) == 2u);
        SX_CHECK(popped.new_addr != pushed.new_addr);

        // An entry equal to DATA0 is not pushed and ends the push run; the
        // entry after it is not reached, and a valid DATA1[3] still returns.
        std::vector<uint32_t> lds_last(64, 0u);
        const uint32_t d_last[8] = {0x200u, data0, 0x400u, 0x500u, 0u, 0u, 0u, 0u};
        const DsBvhStackResult matched = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr4, data0, d_last, 4u, 8u, 0u, lds_last.data(),
            static_cast<uint32_t>(lds_last.size()));
        SX_CHECK(lds_last[8] == 0x200u);
        SX_CHECK(lds_last[9] == 0u);  // 0x400 was not pushed after the break
        SX_CHECK(matched.returned0 == 0x500u);
        SX_CHECK(((matched.new_addr >> 10) & 0x1Fu) == 1u);
        SX_CHECK((matched.new_addr & 0x1Fu) == 1u);

        // Push eight's seven entries, then pop one and the tri-pop second: the
        // two returned dwords are the top two entries, 7 then 6, both slots
        // become INVALID_NODE and five validate entries remain.
        std::vector<uint32_t> lds_two(64, 0u);
        const uint32_t d_two[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, kDsBvhInvalidNode};
        const DsBvhStackResult twice = DsBvhStackStep(
            DsBvhStackForm::kPush8Pop2B64, addr4, data0, d_two, 8u, 8u, 0u, lds_two.data(),
            static_cast<uint32_t>(lds_two.size()));
        SX_CHECK(twice.returned0 == 7u);
        SX_CHECK(twice.returned1 == 6u);
        SX_CHECK(lds_two[14] == kDsBvhInvalidNode && lds_two[13] == kDsBvhInvalidNode);
        SX_CHECK(((twice.new_addr >> 10) & 0x1Fu) == 5u);
        SX_CHECK((twice.new_addr & 0x1Fu) == 5u);

        // The second pop happens only when the next slot holds a valid entry;
        // an all-INVALID stack leaves the upper dword INVALID_NODE.
        std::vector<uint32_t> lds_none(64, kDsBvhInvalidNode);
        const uint32_t d_none[8] = {kDsBvhInvalidNode, kDsBvhInvalidNode, kDsBvhInvalidNode,
                                    kDsBvhInvalidNode, kDsBvhInvalidNode, kDsBvhInvalidNode,
                                    kDsBvhInvalidNode, 0x900u};
        const DsBvhStackResult none = DsBvhStackStep(
            DsBvhStackForm::kPush8Pop2B64, addr4, data0, d_none, 8u, 8u, 0u, lds_none.data(),
            static_cast<uint32_t>(lds_none.size()));
        SX_CHECK(none.returned0 == 0x900u);
        SX_CHECK(none.returned1 == kDsBvhInvalidNode);
        SX_CHECK(((none.new_addr >> 10) & 0x1Fu) == 0u);

        // The push-8/pop-1 form on its own: seven entries pushed, DATA1[7]
        // returned when it is valid, slot 7.
        std::vector<uint32_t> lds_eight(64, 0u);
        const uint32_t d_eight[8] = {0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u, 0x80u};
        const DsBvhStackResult push8 = DsBvhStackStep(
            DsBvhStackForm::kPush8Pop1B32, addr4, data0, d_eight, 8u, 8u, 0u, lds_eight.data(),
            static_cast<uint32_t>(lds_eight.size()));
        SX_CHECK(lds_eight[8] == 0x10u && lds_eight[14] == 0x70u);
        SX_CHECK(lds_eight[15] == 0u);
        SX_CHECK(push8.returned0 == 0x80u);
        SX_CHECK(((push8.new_addr >> 10) & 0x1Fu) == 7u);
        SX_CHECK((push8.new_addr & 0x1Fu) == 7u);
        // With DATA1[7] invalid it pops the seventh entry and retreats to 6.
        std::vector<uint32_t> lds_eight_pop(64, 0u);
        const uint32_t d_eight_pop[8] = {0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u,
                                         kDsBvhInvalidNode};
        const DsBvhStackResult pop8 = DsBvhStackStep(
            DsBvhStackForm::kPush8Pop1B32, addr4, data0, d_eight_pop, 8u, 8u, 0u,
            lds_eight_pop.data(), static_cast<uint32_t>(lds_eight_pop.size()));
        SX_CHECK(pop8.returned0 == 0x70u);
        SX_CHECK(lds_eight_pop[14] == kDsBvhInvalidNode);
        SX_CHECK(((pop8.new_addr >> 10) & 0x1Fu) == 6u);
        SX_CHECK((pop8.new_addr & 0x1Fu) == 6u);

        // A DATA0 of INVALID_NODE: an INVALID_NODE entry then fails the
        // validity test and also ends the push run, so the entry after it is
        // not reached; the pop then takes back the one entry that was pushed.
        std::vector<uint32_t> lds_corner(64, 0u);
        const uint32_t d_corner[8] = {0x11u, kDsBvhInvalidNode, 0x22u, kDsBvhInvalidNode,
                                      0u, 0u, 0u, 0u};
        const DsBvhStackResult corner = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr4, kDsBvhInvalidNode, d_corner, 4u, 8u, 0u,
            lds_corner.data(), static_cast<uint32_t>(lds_corner.size()));
        SX_CHECK(corner.returned0 == 0x11u);
        SX_CHECK(lds_corner[8] == kDsBvhInvalidNode);  // the pop cleared it
        SX_CHECK(lds_corner[9] == 0u);   // 0x22 was not pushed after the run ended
        SX_CHECK(((corner.new_addr >> 10) & 0x1Fu) == 0u);
        SX_CHECK((corner.new_addr & 0x1Fu) == 0u);

        // The RDNA3 layout: base 4 at bits 31:18, byte index at bits 15:0.
        std::vector<uint32_t> lds3(64, 0u);
        const uint32_t addr3 = (4u << 18);
        const uint32_t d_rtn[8] = {0xau, 0xbu, 0xcu, 0xdu, 0u, 0u, 0u, 0u};
        const DsBvhStackResult rtn = DsBvhStackStep(
            DsBvhStackForm::kRtnB32, addr3, data0, d_rtn, 4u, 0u, 0u, lds3.data(),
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
            DsBvhStackForm::kRtnB32, rtn.new_addr, data0, d_back, 4u, 0u, 0u, lds3.data(),
            static_cast<uint32_t>(lds3.size()));
        SX_CHECK(back.returned0 == 0xcu);
        SX_CHECK((back.new_addr & 0xFFFFu) == 8u);
        SX_CHECK(lds3[6] == kDsBvhInvalidNode);

        // A pop on an RDNA3 index of zero wraps to the last slot of the
        // 8-dword short stack (slot 7 at base 4 is dword 11) and reads what
        // the slot holds; the wrap replaces the old underflow model.
        lds3[11] = 0x77u;
        const uint32_t d_empty[8] = {kDsBvhInvalidNode, kDsBvhInvalidNode, kDsBvhInvalidNode,
                                     kDsBvhInvalidNode, 0u, 0u, 0u, 0u};
        const DsBvhStackResult empty = DsBvhStackStep(
            DsBvhStackForm::kRtnB32, addr3, data0, d_empty, 4u, 0u, 0u, lds3.data(),
            static_cast<uint32_t>(lds3.size()));
        SX_CHECK(empty.returned0 == 0x77u);
        SX_CHECK(lds3[11] == kDsBvhInvalidNode);
        SX_CHECK((empty.new_addr & 0xFFFFu) == 28u);
        SX_CHECK((empty.new_addr >> 18) == 4u);
    }

    // 2c. An address at and past the declared LDS block (issue #461 round-1
    //     fix): a slot at or past `lds_dwords` answers zero on a read and is
    //     dropped on a write, so neither a push nor a pop's INVALID_NODE clear
    //     lands in dword 0 of the block.  Dword 0 holds a marker that a
    //     clamped access would answer or overwrite, so each check below fails
    //     for the clamp-to-0 rule and passes for the documented one.  All
    //     calls use short-stack size 8.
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
                DsBvhStackForm::kPush4Pop1B32, addr, data0, d_push, 4u, 8u, 0u, lds.data(),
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
                DsBvhStackForm::kPush4Pop1B32, addr, data0, d_pop, 4u, 8u, 0u, lds_pop.data(),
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
                DsBvhStackForm::kPush8Pop2B64, addr_at, data0, d_two, 8u, 8u, 0u, lds.data(),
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
                DsBvhStackForm::kPush4Pop1B32, addr_in, data0, d_in, 4u, 8u, 0u, lds.data(),
                lds_dwords);
            SX_CHECK(in.returned0 == 0x600u);       // pushed there, then popped back
            SX_CHECK(lds[15] == kDsBvhInvalidNode); // the clear landed inside the block
            SX_CHECK(lds[0] == marker);
        }

        // The RDNA3 layout: base 16 at bits 31:18, byte index at bits 15:0.
        // Three pushes move the byte index from 0 to 12; the pop retreats it
        // to 8 and reads dword 18, past a 16-dword block, so the answer is 0
        // and dword 0 keeps the marker.
        {
            std::vector<uint32_t> lds(lds_dwords, 0u);
            lds[0] = marker;
            const uint32_t addr3_at = 16u << 18;
            const uint32_t d3[8] = {0xa0u, 0xb0u, 0xc0u, kDsBvhInvalidNode, 0u, 0u, 0u, 0u};
            const DsBvhStackResult r3 = DsBvhStackStep(
                DsBvhStackForm::kRtnB32, addr3_at, data0, d3, 4u, 0u, 0u, lds.data(),
                lds_dwords);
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
                DsBvhStackForm::kPush4Pop1B32, addr_at, data0, d_null, 4u, 8u, 0u, nullptr,
                0u);
            SX_CHECK(none.returned0 == 0u);
            std::vector<uint32_t> lds(lds_dwords, 0u);
            lds[0] = marker;
            const DsBvhStackResult zero_block = DsBvhStackStep(
                DsBvhStackForm::kPush4Pop1B32, 0u, data0, d_null, 4u, 8u, 0u, lds.data(), 0u);
            SX_CHECK(zero_block.returned0 == 0u);
            SX_CHECK(lds[0] == marker);
        }
    }

    // 2d. The short-stack wrap at the configured size and the RDNA4 status
    //     fields (issue #640).  Each case is hand-computed at the wrap
    //     boundary and one past it on both layouts, and the pairs a wrong
    //     model would collapse (stack size ignored, overflow ignored, the
    //     first pop's TLAS flag kept instead of the last pop's) are required
    //     to differ.
    {
        const uint32_t data0 = 0x100u;
        const uint32_t all_invalid4[8] = {kDsBvhInvalidNode, kDsBvhInvalidNode,
                                          kDsBvhInvalidNode, kDsBvhInvalidNode,
                                          0u, 0u, 0u, 0u};
        const uint32_t all_invalid8[8] = {kDsBvhInvalidNode, kDsBvhInvalidNode,
                                          kDsBvhInvalidNode, kDsBvhInvalidNode,
                                          kDsBvhInvalidNode, kDsBvhInvalidNode,
                                          kDsBvhInvalidNode, kDsBvhInvalidNode};
        const uint32_t d_push3[8] = {0x200u, 0x300u, 0x400u, 0x500u, 0u, 0u, 0u, 0u};
        const auto rdna4_addr = [](uint32_t base, uint32_t ring, uint32_t valid,
                                   uint32_t to_tlas, uint32_t has_tlas, uint32_t overflow,
                                   uint32_t blas_pop) {
            return (base << 15) | ((ring & 0x1Fu) << 10) | ((to_tlas & 0x1Fu) << 5) |
                   (valid & 0x1Fu) | ((has_tlas & 1u) << 29) | ((overflow & 1u) << 30) |
                   ((blas_pop & 1u) << 31);
        };
        const auto ring_of = [](uint32_t a) { return (a >> 10) & 0x1Fu; };
        const auto valid_of = [](uint32_t a) { return a & 0x1Fu; };
        const auto tlas_of = [](uint32_t a) { return (a >> 5) & 0x1Fu; };
        const auto bit_of = [](uint32_t a, uint32_t shift) { return (a >> shift) & 1u; };

        // (a) RDNA4, capacity 8, ring at 5 with 5 valid: three pushes land at
        //     slots 5, 6 and 7 and the third advances the ring to 0 (the wrap
        //     boundary).  No entry is lost, so the overflow bit stays 0,
        //     valid_entries reaches 8 and DATA1[3] is returned with no pop.
        std::vector<uint32_t> lds_boundary(32, 0u);
        const uint32_t addr_ring5 = rdna4_addr(8u, 5u, 5u, 0u, 0u, 0u, 0u);
        const DsBvhStackResult boundary = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr_ring5, data0, d_push3, 4u, 8u, 0u,
            lds_boundary.data(), static_cast<uint32_t>(lds_boundary.size()));
        SX_CHECK(boundary.returned0 == 0x500u);
        SX_CHECK(lds_boundary[13] == 0x200u);
        SX_CHECK(lds_boundary[14] == 0x300u);
        SX_CHECK(lds_boundary[15] == 0x400u);
        SX_CHECK(ring_of(boundary.new_addr) == 0u);
        SX_CHECK(valid_of(boundary.new_addr) == 8u);
        SX_CHECK(tlas_of(boundary.new_addr) == 0u);
        SX_CHECK(bit_of(boundary.new_addr, 29u) == 0u);
        SX_CHECK(bit_of(boundary.new_addr, 30u) == 0u);
        SX_CHECK(bit_of(boundary.new_addr, 31u) == 0u);
        SX_CHECK((boundary.new_addr & (0x3FFFu << 15)) == (8u << 15));

        // (b) One past the boundary: ring at 6 with 6 valid, three pushes
        //     land at 6, 7 and 0; the third lands on a full stack and
        //     overwrites slot 0, so the ring ends at 1, valid_entries stays 8
        //     and has_overflowed is set.  The address differs from the
        //     unwrapped ring slot 6 + 3 = 9.
        std::vector<uint32_t> lds_past(32, 0u);
        const uint32_t addr_ring6 = rdna4_addr(8u, 6u, 6u, 0u, 0u, 0u, 0u);
        const DsBvhStackResult past = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr_ring6, data0, d_push3, 4u, 8u, 0u,
            lds_past.data(), static_cast<uint32_t>(lds_past.size()));
        SX_CHECK(past.returned0 == 0x500u);
        SX_CHECK(lds_past[14] == 0x200u);
        SX_CHECK(lds_past[15] == 0x300u);
        SX_CHECK(lds_past[8] == 0x400u);
        SX_CHECK(ring_of(past.new_addr) == 1u);
        SX_CHECK(ring_of(past.new_addr) != ((6u + 3u) & 0x1Fu));
        SX_CHECK(valid_of(past.new_addr) == 8u);
        SX_CHECK(bit_of(past.new_addr, 30u) == 1u);
        SX_CHECK(past.new_addr != boundary.new_addr);

        // (c) The same state with stack size 16 (OFFSET0[4:0] = 16): the
        //     three pushes from ring 5 end at ring 8, not at ring 0, so the
        //     address and the overflow bit differ from the size-8 case.  A
        //     model that ignores the OFFSET stack size would collapse them.
        std::vector<uint32_t> lds_wide(48, 0u);
        const DsBvhStackResult wide = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr_ring5, data0, d_push3, 4u, 16u, 0u,
            lds_wide.data(), static_cast<uint32_t>(lds_wide.size()));
        SX_CHECK(wide.returned0 == 0x500u);
        SX_CHECK(ring_of(wide.new_addr) == 8u);
        SX_CHECK(valid_of(wide.new_addr) == 8u);
        SX_CHECK(bit_of(wide.new_addr, 30u) == 0u);
        SX_CHECK(ring_of(wide.new_addr) != ring_of(boundary.new_addr));
        SX_CHECK(wide.new_addr != boundary.new_addr);

        // (d) The push that wraps sets the sticky overflow bit; a later pop
        //     keeps it.  Starting from the one-past state the address is
        //     ring 1, valid 8, overflow 1; all-invalid DATA1 pops slot 0, so
        //     the ring retreats to 0 and valid_entries falls to 7.
        std::vector<uint32_t> lds_sticky(32, 0u);
        lds_sticky[8] = 0x400u;  // slot 0 holds the surviving wrapped entry
        const DsBvhStackResult sticky = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, past.new_addr, data0, all_invalid4, 4u, 8u, 0u,
            lds_sticky.data(), static_cast<uint32_t>(lds_sticky.size()));
        SX_CHECK(sticky.returned0 == 0x400u);
        SX_CHECK(ring_of(sticky.new_addr) == 0u);
        SX_CHECK(valid_of(sticky.new_addr) == 7u);
        SX_CHECK(bit_of(sticky.new_addr, 30u) == 1u);
        SX_CHECK(bit_of(sticky.new_addr, 31u) == 0u);

        // (e) The pop wrap: ring at 0 with 8 valid entries pops slot 7 (base
        //     8 + 7 = dword 15), reads it and clears it.
        std::vector<uint32_t> lds_popwrap(32, 0u);
        lds_popwrap[15] = 0x777u;
        const uint32_t addr_full0 = rdna4_addr(8u, 0u, 8u, 0u, 0u, 0u, 0u);
        const DsBvhStackResult popwrap = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr_full0, data0, all_invalid4, 4u, 8u, 0u,
            lds_popwrap.data(), static_cast<uint32_t>(lds_popwrap.size()));
        SX_CHECK(popwrap.returned0 == 0x777u);
        SX_CHECK(lds_popwrap[15] == kDsBvhInvalidNode);
        SX_CHECK(ring_of(popwrap.new_addr) == 7u);
        SX_CHECK(valid_of(popwrap.new_addr) == 7u);

        // (f) entries_to_tlas counts down one per pop, has_tlas_in_stack is
        //     written from it and blas_to_tlas_pop marks only the pop that
        //     takes it from 1 to 0.  Seed ring 2, valid 2, entries_to_tlas 2,
        //     stale has_tlas 0 and stale blas_to_tlas_pop 1.
        std::vector<uint32_t> lds_tlas(32, 0u);
        lds_tlas[9] = 0x111u;   // slot 1 (base 8 + 1), read by the first pop
        lds_tlas[8] = 0x333u;   // slot 0 (base 8 + 0), read by the second pop
        const uint32_t addr_tlas = rdna4_addr(8u, 2u, 2u, 2u, 0u, 0u, 1u);
        const DsBvhStackResult tlas1 = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr_tlas, data0, all_invalid4, 4u, 8u, 0u,
            lds_tlas.data(), static_cast<uint32_t>(lds_tlas.size()));
        SX_CHECK(tlas1.returned0 == 0x111u);
        SX_CHECK(ring_of(tlas1.new_addr) == 1u);
        SX_CHECK(valid_of(tlas1.new_addr) == 1u);
        SX_CHECK(tlas_of(tlas1.new_addr) == 1u);
        SX_CHECK(bit_of(tlas1.new_addr, 29u) == 1u);
        SX_CHECK(bit_of(tlas1.new_addr, 31u) == 0u);
        const DsBvhStackResult tlas2 = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, tlas1.new_addr, data0, all_invalid4, 4u, 8u, 0u,
            lds_tlas.data(), static_cast<uint32_t>(lds_tlas.size()));
        SX_CHECK(tlas2.returned0 == 0x333u);
        SX_CHECK(ring_of(tlas2.new_addr) == 0u);
        SX_CHECK(valid_of(tlas2.new_addr) == 0u);
        SX_CHECK(tlas_of(tlas2.new_addr) == 0u);
        SX_CHECK(bit_of(tlas2.new_addr, 29u) == 0u);
        SX_CHECK(bit_of(tlas2.new_addr, 31u) == 1u);
        SX_CHECK(tlas1.new_addr != tlas2.new_addr);

        // (g) The two-pop form: the first pop (ring 3, valid 3, to_tlas 1)
        //     crosses the boundary and sets blas_to_tlas_pop; the second pop
        //     runs at to_tlas 0 and clears it, so the last pop's flag is what
        //     the writeback carries.  A model that kept the first pop's flag
        //     would answer 1.
        std::vector<uint32_t> lds_pop2(32, 0u);
        lds_pop2[10] = 0x42u;   // slot 2, first pop (ring 3 -> 2)
        lds_pop2[9] = 0x43u;    // slot 1, second pop (ring 2 -> 1)
        const uint32_t addr_pop2 = rdna4_addr(8u, 3u, 3u, 1u, 0u, 0u, 0u);
        const DsBvhStackResult pop2 = DsBvhStackStep(
            DsBvhStackForm::kPush8Pop2B64, addr_pop2, data0, all_invalid8, 8u, 8u, 0u,
            lds_pop2.data(), static_cast<uint32_t>(lds_pop2.size()));
        SX_CHECK(pop2.returned0 == 0x42u);
        SX_CHECK(pop2.returned1 == 0x43u);
        SX_CHECK(lds_pop2[10] == kDsBvhInvalidNode && lds_pop2[9] == kDsBvhInvalidNode);
        SX_CHECK(ring_of(pop2.new_addr) == 1u);
        SX_CHECK(valid_of(pop2.new_addr) == 1u);
        SX_CHECK(tlas_of(pop2.new_addr) == 0u);
        SX_CHECK(bit_of(pop2.new_addr, 29u) == 0u);
        SX_CHECK(bit_of(pop2.new_addr, 31u) == 0u);
        // Same inputs with entries_to_tlas 2: the first pop takes it from 2
        // to 1 (flag 0) and the second from 1 to 0 (flag 1), so the two states
        // end with the same ring, valid count and to_tlas count and differ
        // only in blas_to_tlas_pop.  A model that reported the first pop's
        // flag, or ignored the second pop, would collapse the pair.
        std::vector<uint32_t> lds_pop2b(32, 0u);
        lds_pop2b[10] = 0x42u;
        lds_pop2b[9] = 0x43u;
        const DsBvhStackResult pop2b = DsBvhStackStep(
            DsBvhStackForm::kPush8Pop2B64, rdna4_addr(8u, 3u, 3u, 2u, 0u, 0u, 0u), data0,
            all_invalid8, 8u, 8u, 0u, lds_pop2b.data(),
            static_cast<uint32_t>(lds_pop2b.size()));
        SX_CHECK(pop2b.returned0 == 0x42u && pop2b.returned1 == 0x43u);
        SX_CHECK(ring_of(pop2b.new_addr) == 1u);
        SX_CHECK(valid_of(pop2b.new_addr) == 1u);
        SX_CHECK(tlas_of(pop2b.new_addr) == 0u);
        SX_CHECK(bit_of(pop2b.new_addr, 31u) == 1u);
        SX_CHECK((pop2.new_addr ^ pop2b.new_addr) == (1u << 31));

        // (h) No pop means blas_to_tlas_pop keeps its incoming bit: the last
        //     DATA1 dword is valid, so the instruction returns it and pushes
        //     three entries without touching the pop status.
        std::vector<uint32_t> lds_nopop(48, 0u);
        const DsBvhStackResult nopop = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, rdna4_addr(8u, 1u, 1u, 0u, 0u, 0u, 1u), data0,
            d_push3, 4u, 16u, 0u, lds_nopop.data(),
            static_cast<uint32_t>(lds_nopop.size()));
        SX_CHECK(nopop.returned0 == 0x500u);
        SX_CHECK(ring_of(nopop.new_addr) == 4u);
        SX_CHECK(valid_of(nopop.new_addr) == 4u);
        SX_CHECK(bit_of(nopop.new_addr, 31u) == 1u);

        // (i) RDNA3 wrap at the configured size.  Base 4, size 8 (OFFSET1[5:4]
        //     = 0): three pushes from slot 5 (byte index 20) land at slots 5,
        //     6 and 7 and end at slot 0 (byte index 0, the boundary).  Three
        //     pushes from slot 6 (byte index 24) end at slot 1 (byte index 4,
        //     one past the boundary), not at the unwrapped byte index 36.
        std::vector<uint32_t> lds3_boundary(32, 0u);
        const uint32_t addr3_5 = (4u << 18) | (5u << 2);
        const uint32_t d_rtn3[8] = {0xau, 0xbu, 0xcu, 0xdu, 0u, 0u, 0u, 0u};
        const DsBvhStackResult r3_boundary = DsBvhStackStep(
            DsBvhStackForm::kRtnB32, addr3_5, data0, d_rtn3, 4u, 0u, 0u,
            lds3_boundary.data(), static_cast<uint32_t>(lds3_boundary.size()));
        SX_CHECK(r3_boundary.returned0 == 0xdu);
        SX_CHECK(lds3_boundary[9] == 0xau);
        SX_CHECK(lds3_boundary[10] == 0xbu);
        SX_CHECK(lds3_boundary[11] == 0xcu);
        SX_CHECK((r3_boundary.new_addr & 0xFFFFu) == 0u);
        SX_CHECK((r3_boundary.new_addr >> 18) == 4u);

        std::vector<uint32_t> lds3_past(32, 0u);
        const uint32_t addr3_6 = (4u << 18) | (6u << 2);
        const DsBvhStackResult r3_past = DsBvhStackStep(
            DsBvhStackForm::kRtnB32, addr3_6, data0, d_rtn3, 4u, 0u, 0u, lds3_past.data(),
            static_cast<uint32_t>(lds3_past.size()));
        SX_CHECK(r3_past.returned0 == 0xdu);
        SX_CHECK((r3_past.new_addr & 0xFFFFu) == 4u);
        SX_CHECK((r3_past.new_addr & 0xFFFFu) != ((6u + 3u) << 2));
        SX_CHECK(r3_past.new_addr != r3_boundary.new_addr);

        // Same start state with size 16 (OFFSET1[5:4] = 1, ADDR bits 17:16
        // carrying the matching size code): the three pushes end at slot 8
        // (byte index 32) and the size bits stay as they came in.
        std::vector<uint32_t> lds3_wide(48, 0u);
        const uint32_t addr3_5_wide = (4u << 18) | (1u << 16) | (5u << 2);
        const DsBvhStackResult r3_wide = DsBvhStackStep(
            DsBvhStackForm::kRtnB32, addr3_5_wide, data0, d_rtn3, 4u, 0u, 0x10u,
            lds3_wide.data(), static_cast<uint32_t>(lds3_wide.size()));
        SX_CHECK(r3_wide.returned0 == 0xdu);
        SX_CHECK((r3_wide.new_addr & 0xFFFFu) == 32u);
        SX_CHECK((r3_wide.new_addr & (3u << 16)) == (1u << 16));
        SX_CHECK((r3_wide.new_addr & 0xFFFFu) != (r3_boundary.new_addr & 0xFFFFu));
        SX_CHECK(r3_wide.new_addr != r3_boundary.new_addr);

        // RDNA3 pop wrap: an index of 0 with size 8 retreats to slot 7, reads
        // the marker there and clears it, and writes byte index 28 back.
        std::vector<uint32_t> lds3_popwrap(32, 0u);
        lds3_popwrap[4 + 7] = 0x55u;
        const uint32_t addr3_0 = 4u << 18;
        const DsBvhStackResult r3_popwrap = DsBvhStackStep(
            DsBvhStackForm::kRtnB32, addr3_0, data0, all_invalid4, 4u, 0u, 0u,
            lds3_popwrap.data(), static_cast<uint32_t>(lds3_popwrap.size()));
        SX_CHECK(r3_popwrap.returned0 == 0x55u);
        SX_CHECK(lds3_popwrap[4 + 7] == kDsBvhInvalidNode);
        SX_CHECK((r3_popwrap.new_addr & 0xFFFFu) == 28u);

        // The default RDNA4 stack size of zero (OFFSET0[4:0] = 0) selects the
        // full 32-slot ring: three pushes from ring 5 end at ring 8.
        std::vector<uint32_t> lds_zero(48, 0u);
        const DsBvhStackResult zero_size = DsBvhStackStep(
            DsBvhStackForm::kPush4Pop1B32, addr_ring5, data0, d_push3, 4u, 0u, 0u,
            lds_zero.data(), static_cast<uint32_t>(lds_zero.size()));
        SX_CHECK(ring_of(zero_size.new_addr) == 8u);
        SX_CHECK(zero_size.new_addr != boundary.new_addr);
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

    // 10. The configured short-stack size reaches the emitted DXIL (issue
    //     #640): one program per BVH stack form names a stack size of 16 in
    //     the instruction's OFFSET field (RDNA4 OFFSET0[4:0] = 16, RDNA3
    //     OFFSET1[5:4] = 1) with a ring slot and a pop operand, and the
    //     lowering lifts and passes `dxil.dll` with the optimizer off and on.
    //     The same push-4 program with stack size 8 and stack size 16 must
    //     produce different modules: a lowering that ignored the OFFSET stack
    //     size would emit one module for both.
    {
        const Form bvh[] = {
            {"ds_bvh_stack_rtn_b32", 0x0adu, 2u, 1u},
            {"ds_bvh_stack_push4_pop1_rtn_b32", 0x0e0u, 2u, 1u},
            {"ds_bvh_stack_push8_pop1_rtn_b32", 0x0e1u, 2u, 1u},
            {"ds_bvh_stack_push8_pop2_rtn_b64", 0x0e2u, 2u, 2u},
        };
        const auto build = [](uint32_t opcode, uint32_t offset_word) {
            std::vector<uint8_t> code;
            PushMovLiteral(code, 0u, (8u << 15) | (1u << 10));  // v0 stack address
            PushMovLiteral(code, 4u, 0x100u);                    // v4 = DATA0
            PushMovLiteral(code, 6u, 0x200u);                    // v6..v9 = DATA1
            PushMovLiteral(code, 7u, 0x300u);
            PushMovLiteral(code, 8u, 0x400u);
            PushMovLiteral(code, 9u, kDsBvhInvalidNode);         // forces a pop
            if (opcode == 0x0e1u || opcode == 0x0e2u) {
                PushMovLiteral(code, 10u, 0x500u);
                PushMovLiteral(code, 11u, 0x600u);
                PushMovLiteral(code, 12u, 0x700u);
                PushMovLiteral(code, 13u, kDsBvhInvalidNode);
            }
            PushDs(code, opcode, 2u, 0u, 4u, 6u, offset_word);
            PushScratchSink(code, 2u, 8u);
            PushScratchSink(code, 3u, 12u);
            PushScratchSink(code, 0u, 16u);
            return code;
        };
        for (const Form& form : bvh) {
            const uint32_t offset_word = (form.opcode == 0x0adu) ? 0x1000u : 0x0010u;
            const std::vector<uint8_t> code = build(form.opcode, offset_word);
            std::vector<uint8_t> dxbc;
            SX_CHECK(LiftAndValidate(code, form.name, &dxbc));
            const NativeProgram prog = MakeCompute(code);
            std::vector<uint8_t> optimized;
            LiftReport report{};
            SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, optimized, LiftOptions{}, &report).ok());
            SX_CHECK(report.unsupported_opcodes.empty());
            SX_CHECK(Validates(optimized, form.name));
        }
        std::vector<uint8_t> size8;
        std::vector<uint8_t> size16;
        SX_CHECK(LiftAndValidate(build(0x0e0u, 0x0008u), "bvh stack size 8", &size8));
        SX_CHECK(LiftAndValidate(build(0x0e0u, 0x0010u), "bvh stack size 16", &size16));
        SX_CHECK(size8 != size16);
    }

    std::cout << "[test_rdna2_lds_tail] " << (sizeof(kForms) / sizeof(kForms[0]))
              << " group-shared tail forms lowered and validated, 4 BVH stack forms"
              << " lowered and validated\n";
    return 0;
}
