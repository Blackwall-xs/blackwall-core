// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage B4: the cross-lane lane model (data parallel primitives and the
// permlane pair) and the wave64-on-wave32 emulation.
//
// The lane model is checked against hand-computed lanes for every control the
// RDNA2 ISA defines, over the whole wave, and against negative controls: a
// control the ISA does not have must have no lane map, the identity control must
// be recognised as one, and a permutation must not answer with the lane's own
// value.  The lowering is then checked for what it actually emitted - the
// shuffle is there when the control permutes, absent when it is the identity,
// the wave ballot is there where an inactive source lane decides the result,
// and a form an emulated wave cannot serve is refused with a stated reason
// rather than lowered wrongly.  The modifier's reach is checked as well: it
// rewrites the instruction's first source and leaves a second source that names
// the same register reading the thread's own lane.  Every program that lifts
// goes through the real `dxil.dll` validator.

#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_dxil_opt.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_wave64_dpp] FAILED: " #cond               \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#include <cstdint>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace {

using blackwall::rdna2::DecodedFields;
using blackwall::rdna2::DecodeFields;
using blackwall::rdna2::DecodeProgram;
using blackwall::rdna2::Dpp16Lane;
using blackwall::rdna2::Dpp16LaneMap;
using blackwall::rdna2::Dpp8Lane;
using blackwall::rdna2::Dpp8LaneMap;
using blackwall::rdna2::DppLane;
using blackwall::rdna2::DppLaneMap;
using blackwall::rdna2::DppLanes;
using blackwall::rdna2::DppPermutesOperand;
using blackwall::rdna2::DppRow;
using blackwall::rdna2::Instruction;
using blackwall::rdna2::Operand;
using blackwall::rdna2::ValuFields;

// The wave size a container's PSV0 chunk declares, which is the one the module
// was lifted for: a container without the chunk, or without a wave size in it,
// answers nothing.
struct Psv0Wave {
    uint32_t min = 0;
    uint32_t max = 0;
};

std::vector<uint8_t> FindChunk(const std::vector<uint8_t>& dxbc, const char* tag) {
    if (dxbc.size() < 32u) return {};
    uint32_t count = 0;
    std::memcpy(&count, dxbc.data() + 28, sizeof(count));
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t off = 0;
        std::memcpy(&off, dxbc.data() + 32 + 4 * i, sizeof(off));
        if (off + 8u > dxbc.size()) return {};
        if (std::memcmp(dxbc.data() + off, tag, 4) != 0) continue;
        uint32_t size = 0;
        std::memcpy(&size, dxbc.data() + off + 4, sizeof(size));
        if (off + 8u + size > dxbc.size()) return {};
        return std::vector<uint8_t>(dxbc.begin() + off + 8, dxbc.begin() + off + 8 + size);
    }
    return {};
}

std::optional<Psv0Wave> Psv0WaveSize(const std::vector<uint8_t>& dxbc) {
    const std::vector<uint8_t> psv = FindChunk(dxbc, "PSV0");
    if (psv.size() < 44u) return std::nullopt;
    Psv0Wave wave{};
    // The chunk opens with the size of the runtime info that follows it, whose
    // wave size range is the two dwords at offsets 16 and 20.
    std::memcpy(&wave.min, psv.data() + 4 + 16, sizeof(uint32_t));
    std::memcpy(&wave.max, psv.data() + 4 + 20, sizeof(uint32_t));
    return wave;
}

uint32_t Psv0ThreadX(const std::vector<uint8_t>& dxbc) {
    const std::vector<uint8_t> psv = FindChunk(dxbc, "PSV0");
    if (psv.size() < 4u + 36u + 4u) return 0u;
    uint32_t x = 0;
    std::memcpy(&x, psv.data() + 4u + 36u, sizeof(uint32_t));
    return x;
}

void PushWord(std::vector<uint8_t>& buf, uint32_t v) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

// `s_endpgm`, the end of a program's own code.
void PushEndpgm(std::vector<uint8_t>& code) {
    PushWord(code, (0x17Fu << 23) | (1u << 16));
}

// A compute program that runs `code` with one whole 64-lane wave per group.
void MakeWave64Compute(const std::vector<uint8_t>& code, blackwall::rdna2::NativeProgram& prog) {
    prog = blackwall::rdna2::NativeProgram{};
    prog.stage = blackwall::rdna2::HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = true;
    prog.vgprs = 8;
    prog.sgprs = 8;
    prog.code = code;
    PushEndpgm(prog.code);
}

// Issue #1008: scalar and LDS encodings for the wave-plan analysis cases.
void PushScalarMov(std::vector<uint8_t>& code, uint8_t sdst, uint32_t literal) {
    PushWord(code, (0x17Du << 23) | (static_cast<uint32_t>(sdst) << 16) |
                       (0x003u << 8) | (literal & 0xFFu));
}

void PushDsWrite(std::vector<uint8_t>& code, uint8_t addr, uint8_t data0) {
    PushWord(code, (0x36u << 26) | (0x0Du << 18));
    PushWord(code, (static_cast<uint32_t>(data0) << 8) | addr);
}

void PushReadLane(std::vector<uint8_t>& code, uint8_t sdst, uint8_t vsrc, uint8_t ssrc) {
    PushWord(code, (0x35u << 26) | (0x360u << 16) | sdst);
    PushWord(code, (static_cast<uint32_t>(ssrc) << 9) | (0x100u | vsrc));
}

// `v_mov_b32 vdst, vsrc` as VOP1.
void PushMov(std::vector<uint8_t>& code, uint8_t vdst, uint8_t vsrc) {
    PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) | (1u << 9) | vsrc);
}

// `v_mov_b32_dpp vdst, vsrc` with a DPP16 control and the row/bank masks.
void PushMovDpp(std::vector<uint8_t>& code, uint8_t vdst, uint8_t vsrc, uint16_t ctrl,
                uint8_t row_mask, uint8_t bank_mask, bool bound_ctrl, bool fi) {
    PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) | (1u << 9) | 0xFAu);
    const uint32_t ext = (static_cast<uint32_t>(row_mask) << 28) |
                         (static_cast<uint32_t>(bank_mask) << 24) |
                         (bound_ctrl ? (1u << 19) : 0u) | (fi ? (1u << 18) : 0u) |
                         (static_cast<uint32_t>(ctrl) << 8) | vsrc;
    PushWord(code, ext);
}

// A two-source VOP2 form with a DPP16 control, `v_<op>_dpp vdst, vsrc0, vsrc1`:
// the second source keeps its own lane whatever the control says.
void PushVop2Dpp(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vdst, uint8_t vsrc0,
                 uint8_t vsrc1, uint16_t ctrl, uint8_t row_mask, uint8_t bank_mask,
                 bool bound_ctrl, bool fi) {
    PushWord(code, (opcode << 25) | (static_cast<uint32_t>(vdst) << 17) |
                       (static_cast<uint32_t>(vsrc1) << 9) | 0xFAu);
    const uint32_t ext = (static_cast<uint32_t>(row_mask) << 28) |
                         (static_cast<uint32_t>(bank_mask) << 24) |
                         (bound_ctrl ? (1u << 19) : 0u) | (fi ? (1u << 18) : 0u) |
                         (static_cast<uint32_t>(ctrl) << 8) | vsrc0;
    PushWord(code, ext);
}

// `v_mov_b32_dpp8 vdst, vsrc` with the eight 3-bit lane selectors of `sel`.
void PushMovDpp8(std::vector<uint8_t>& code, uint8_t vdst, uint8_t vsrc, uint32_t sel, bool fi) {
    PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) | (1u << 9) |
                       (fi ? 0xEAu : 0xE9u));
    PushWord(code, (sel << 8) | vsrc);
}

// `v_permlane16_b32` (`cross` false) or `v_permlanex16_b32` (`cross` true).
void PushPermLane(std::vector<uint8_t>& code, bool cross, uint8_t vdst, uint8_t vsrc,
                  uint8_t sel_lo, uint8_t sel_hi, bool fi, bool bound_ctrl) {
    const uint32_t opcode = cross ? 0x378u : 0x377u;
    const uint32_t opsel = (fi ? 1u : 0u) | (bound_ctrl ? 2u : 0u);
    PushWord(code, (0x35u << 26) | (opcode << 16) | (opsel << 11) | vdst);
    PushWord(code, (static_cast<uint32_t>(sel_hi) << 18) |
                       (static_cast<uint32_t>(sel_lo) << 9) | vsrc);
}

// The DPP16 control of `quad_perm:[a,b,c,d]`: the source lane of each of the
// four positions in the quad.
uint16_t QuadPerm(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return static_cast<uint16_t>(a | (b << 2) | (c << 4) | (d << 6));
}

// The eight 3-bit DPP8 selectors as one control word, one field per lane of the
// eight-lane group.
uint32_t Dpp8Selectors(const uint8_t (&fields)[8]) {
    uint32_t sel = 0;
    for (uint32_t k = 0; k < 8; ++k) {
        sel |= static_cast<uint32_t>(fields[k] & 7u) << (3u * k);
    }
    return sel;
}

// The 64-bit permlane selector pair: one nibble per lane of a 16-lane row, the
// low dword naming the first eight lanes.
uint64_t NibbleSelectors(const uint8_t (&nibbles)[16]) {
    uint64_t sel = 0;
    for (uint32_t k = 0; k < 16; ++k) {
        sel |= static_cast<uint64_t>(nibbles[k] & 0xFu) << (4u * k);
    }
    return sel;
}

// The validator has to be the real one: a run that could not find `dxil.dll`
// would pass every program without checking anything.
bool RequireValidator() {
    const std::string path = blackwall::dxil::FindDxilDllPath();
    if (path.empty()) {
        std::cerr << "[test_rdna2_wave64_dpp] no dxil.dll: set BLACKWALL_DXIL\n";
        return false;
    }
    return true;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_rdna2_wave64_dpp] validator unavailable for " << what << ": " << vr.error
                  << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_rdna2_wave64_dpp] " << what << " rejected: " << vr.error << "\n";
        return false;
    }
    return true;
}

// The options a lift of the translator's own instruction stream asks for.  Every
// check below compares module shapes and sizes, and the optimization fixpoint the
// lifter runs by default (stage N10) folds over the registers these programs
// leave undefined, so both sides of a comparison are taken with it off.
blackwall::rdna2::LiftOptions UnoptimizedStream() {
    blackwall::rdna2::LiftOptions options{};
    options.optimize = false;
    return options;
}

void SetSwitch(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

}  // namespace

int main() {
    using namespace blackwall::rdna2;

    SX_CHECK(RequireValidator());

    // 1. The wave's lane select width: a 64-lane wave names lanes 0-63.
    {
        SX_CHECK(WaveLaneMask(64) == 63u);
        SX_CHECK(WaveLaneMask(32) == 31u);
        SX_CHECK(GuestLaneIndex(5u, 0u) == 5u);
        SX_CHECK(GuestLaneIndex(5u, 1u) == 37u);
        SX_CHECK(HostLaneOf(37u) == 5u);
        SX_CHECK(HostLaneOf(31u) == 31u);
        SX_CHECK(HostLaneOf(37u) != 37u);
    }

    // 2. A quad permute: every lane reads the lane its position selects, inside
    //    its own four-lane quad, and the identity control is recognised as one.
    {
        const DppRow identity{QuadPerm(0, 1, 2, 3), 0xF, 0xF, false, false};
        SX_CHECK(Dpp16IsIdentity(identity, 64));
        SX_CHECK(Dpp16IsIdentity(identity, 32));
        const std::optional<DppLaneMap> id_map = Dpp16LaneMap(identity.ctrl);
        SX_CHECK(id_map.has_value() && id_map->group == 4u);
        for (uint32_t lane = 0; lane < 64; ++lane) {
            const DppLane sel = Dpp16Lane(identity, *id_map, lane, 64);
            SX_CHECK(sel.written && sel.in_bounds && sel.source == lane);
        }

        // quad_perm:[1,0,3,2] swaps the pairs of every quad.
        const DppRow swap{QuadPerm(1, 0, 3, 2), 0xF, 0xF, false, false};
        SX_CHECK(!Dpp16IsIdentity(swap, 64));
        const std::optional<DppLaneMap> swap_map = Dpp16LaneMap(swap.ctrl);
        SX_CHECK(swap_map.has_value());
        SX_CHECK(Dpp16Lane(swap, *swap_map, 0u, 64).source == 1u);
        SX_CHECK(Dpp16Lane(swap, *swap_map, 1u, 64).source == 0u);
        SX_CHECK(Dpp16Lane(swap, *swap_map, 5u, 64).source == 4u);
        SX_CHECK(Dpp16Lane(swap, *swap_map, 34u, 64).source == 35u);
        // The negative control: the swap must not answer with the lane itself.
        SX_CHECK(Dpp16Lane(swap, *swap_map, 0u, 64).source != 0u);
    }

    // 3. Row shifts and rotates over a whole wave, including the lanes a shift
    //    leaves without a source.
    {
        const std::optional<DppLaneMap> shl = Dpp16LaneMap(0x103u);  // row_shl:3
        SX_CHECK(shl.has_value() && shl->group == 16u);
        const DppRow row_shl{0x103u, 0xF, 0xF, false, false};
        SX_CHECK(Dpp16Lane(row_shl, *shl, 0u, 64).source == 3u);
        SX_CHECK(Dpp16Lane(row_shl, *shl, 12u, 64).source == 15u);
        SX_CHECK(Dpp16Lane(row_shl, *shl, 12u, 64).in_bounds);
        SX_CHECK(!Dpp16Lane(row_shl, *shl, 13u, 64).in_bounds);
        SX_CHECK(!Dpp16Lane(row_shl, *shl, 31u, 64).in_bounds);
        SX_CHECK(Dpp16Lane(row_shl, *shl, 33u, 64).source == 36u);

        const DppRow row_shr{0x112u, 0xF, 0xF, false, false};  // row_shr:2
        const std::optional<DppLaneMap> shr = Dpp16LaneMap(row_shr.ctrl);
        SX_CHECK(shr.has_value());
        SX_CHECK(Dpp16Lane(row_shr, *shr, 2u, 64).source == 0u);
        SX_CHECK(Dpp16Lane(row_shr, *shr, 2u, 64).in_bounds);
        SX_CHECK(!Dpp16Lane(row_shr, *shr, 1u, 64).in_bounds);
        SX_CHECK(Dpp16Lane(row_shr, *shr, 34u, 64).source == 32u);

        const DppRow row_ror{0x122u, 0xF, 0xF, false, false};  // row_ror:2
        const std::optional<DppLaneMap> ror = Dpp16LaneMap(row_ror.ctrl);
        SX_CHECK(ror.has_value());
        // A rotate wraps inside its row, so it never runs out of a source.
        SX_CHECK(Dpp16Lane(row_ror, *ror, 1u, 64).source == 15u);
        SX_CHECK(Dpp16Lane(row_ror, *ror, 1u, 64).in_bounds);
        SX_CHECK(Dpp16Lane(row_ror, *ror, 33u, 64).source == 47u);
    }

    // 4. The mirrors, which are the last controls the RDNA2 `dpp_ctrl` set has
    //    beyond the shifts, the rotates and the quad permutes.
    {
        const DppRow mirror{0x140u, 0xF, 0xF, false, false};
        const std::optional<DppLaneMap> m = Dpp16LaneMap(mirror.ctrl);
        SX_CHECK(m.has_value());
        SX_CHECK(Dpp16Lane(mirror, *m, 0u, 64).source == 15u);
        SX_CHECK(Dpp16Lane(mirror, *m, 63u, 64).source == 48u);

        const DppRow half{0x141u, 0xF, 0xF, false, false};
        const std::optional<DppLaneMap> h = Dpp16LaneMap(half.ctrl);
        SX_CHECK(h.has_value());
        SX_CHECK(Dpp16Lane(half, *h, 0u, 64).source == 7u);
        SX_CHECK(Dpp16Lane(half, *h, 7u, 64).source == 0u);
        SX_CHECK(Dpp16Lane(half, *h, 8u, 64).source == 15u);
        SX_CHECK(Dpp16Lane(half, *h, 15u, 64).source == 8u);
    }

    // 5. The controls RDNA2 does not have.  A wave shift, a row broadcast, the
    //    two row controls of the gfx11 `dpp16_ctrl` set (`row_share` at `0x150`
    //    and `row_xmask` at `0x160`) and the unused codes have no lane map at
    //    all, which is what a lowering refuses on instead of reading the wrong
    //    lane.
    {
        SX_CHECK(!Dpp16LaneMap(0x130u).has_value());  // wave_shl:1
        SX_CHECK(!Dpp16LaneMap(0x134u).has_value());  // wave_rol:1
        SX_CHECK(!Dpp16LaneMap(0x138u).has_value());  // wave_shr:1
        SX_CHECK(!Dpp16LaneMap(0x13Cu).has_value());  // wave_ror:1
        SX_CHECK(!Dpp16LaneMap(0x142u).has_value());  // row_bcast:15
        SX_CHECK(!Dpp16LaneMap(0x143u).has_value());  // row_bcast:31
        SX_CHECK(!Dpp16LaneMap(0x100u).has_value());  // row_shl:0 is not a control
        SX_CHECK(!Dpp16LaneMap(0x144u).has_value());  // unused
        // gfx11 only: RDNA2 has neither, so neither gets a table.
        SX_CHECK(!Dpp16LaneMap(0x150u).has_value());  // row_share:0
        SX_CHECK(!Dpp16LaneMap(0x155u).has_value());  // row_share:5
        SX_CHECK(!Dpp16LaneMap(0x160u).has_value());  // row_xmask:0
        SX_CHECK(!Dpp16LaneMap(0x161u).has_value());  // row_xmask:1
    }

    // 6. The row and bank masks decide which destination lanes are written, and
    //    a lane that is not written keeps its own value.
    {
        const DppRow quad{QuadPerm(1, 2, 3, 0), 0x5u, 0x3u, false, false};
        const std::optional<DppLaneMap> map = Dpp16LaneMap(quad.ctrl);
        SX_CHECK(map.has_value());
        SX_CHECK(Dpp16Lane(quad, *map, 0u, 64).written);   // row 0, bank 0
        SX_CHECK(!Dpp16Lane(quad, *map, 8u, 64).written);  // row 0, bank 2
        SX_CHECK(!Dpp16Lane(quad, *map, 16u, 64).written); // row 1 is off in the mask
        SX_CHECK(Dpp16Lane(quad, *map, 32u, 64).written);  // row 2
        SX_CHECK(!Dpp16Lane(quad, *map, 48u, 64).written); // row 3 is off
        SX_CHECK(!Dpp16IsIdentity(quad, 64));
    }

    // 7. A DPP8 control: three bits per lane of the eight-lane group, and no
    //    row or bank mask to leave a destination lane alone.
    {
        uint8_t identity[8] = {0, 1, 2, 3, 4, 5, 6, 7};
        DppLanes id{};
        id.sel = Dpp8Selectors(identity);
        SX_CHECK(Dpp8IsIdentity(id, 64));
        SX_CHECK(Dpp8IsIdentity(id, 32));

        uint8_t rev[8] = {7, 6, 5, 4, 3, 2, 1, 0};
        DppLanes reversed{};
        reversed.sel = Dpp8Selectors(rev);
        SX_CHECK(!Dpp8IsIdentity(reversed, 64));
        for (uint32_t lane = 0; lane < 64; ++lane) {
            const DppLane sel = Dpp8Lane(reversed, lane, 64);
            SX_CHECK(sel.written && sel.in_bounds);
            SX_CHECK(sel.source == ((lane & ~7u) | (7u - (lane & 7u))));
        }
        SX_CHECK(Dpp8Lane(reversed, 9u, 64).source == 14u);
        SX_CHECK(Dpp8Lane(reversed, 9u, 64).source != 9u);
    }

    // 8. The permlane pair: one 4-bit selector per lane of the row, from
    //    {src2, src1}, and the x16 form reading the other row of the same
    //    32-lane half.
    {
        uint8_t nibbles[16];
        for (uint32_t k = 0; k < 16; ++k) nibbles[k] = static_cast<uint8_t>(15u - k);
        const uint64_t selectors = NibbleSelectors(nibbles);
        SX_CHECK(PermLaneSource(selectors, 0u, false) == 15u);
        SX_CHECK(PermLaneSource(selectors, 15u, false) == 0u);
        SX_CHECK(PermLaneSource(selectors, 16u, false) == 31u);
        SX_CHECK(PermLaneSource(selectors, 31u, false) == 16u);
        SX_CHECK(PermLaneSource(selectors, 32u, false) == 47u);
        SX_CHECK(PermLaneSource(selectors, 63u, false) == 48u);
        // The x16 form never leaves the destination lane's own 32-lane half.
        SX_CHECK(PermLaneSource(selectors, 0u, true) == 31u);
        SX_CHECK(PermLaneSource(selectors, 16u, true) == 15u);
        SX_CHECK(PermLaneSource(selectors, 32u, true) == 63u);
        SX_CHECK(PermLaneSource(selectors, 48u, true) == 47u);
        SX_CHECK((PermLaneSource(selectors, 0u, true) & 0x20u) ==
                 (PermLaneSource(selectors, 0u, false) & 0x20u));
        // The negative control: the x16 form reads a different row than the
        // plain form for every lane of a row.
        for (uint32_t lane = 0; lane < 64; ++lane) {
            SX_CHECK(PermLaneSource(selectors, lane, true) !=
                     PermLaneSource(selectors, lane, false));
        }
        // A selector of zero names lane 0 of the row, not the lane's own value.
        SX_CHECK(PermLaneSource(0u, 6u, false) == 0u);
        SX_CHECK(PermLaneSource(0u, 22u, false) == 16u);
    }

    // 9. A DPP move lowers to a lane read of the source, and the module it
    //    produces passes the real validator.  The identity control folds to the
    //    plain move instead of a shuffle - the negative control for the whole
    //    path: without the folding, or with the modifier ignored, one of these
    //    two modules is wrong.
    {
        std::vector<uint8_t> dpp_code;
        PushMovDpp(dpp_code, 1u, 0u, QuadPerm(1, 2, 3, 0), 0xF, 0xF, false, false);
        NativeProgram dpp{};
        MakeWave64Compute(dpp_code, dpp);
        std::vector<uint8_t> dpp_dxbc;
        SX_CHECK(LiftRdna2ToDxil(dpp, dpp_dxbc, UnoptimizedStream()).ok());
        SX_CHECK(Validates(dpp_dxbc, "a DPP source with a quad permute"));

        std::vector<uint8_t> identity_code;
        PushMovDpp(identity_code, 1u, 0u, QuadPerm(0, 1, 2, 3), 0xF, 0xF, false, false);
        NativeProgram identity{};
        MakeWave64Compute(identity_code, identity);
        std::vector<uint8_t> identity_dxbc;
        SX_CHECK(LiftRdna2ToDxil(identity, identity_dxbc, UnoptimizedStream()).ok());
        SX_CHECK(Validates(identity_dxbc, "an identity DPP source"));

        std::vector<uint8_t> plain_code;
        PushMov(plain_code, 1u, 0u);
        NativeProgram plain{};
        MakeWave64Compute(plain_code, plain);
        std::vector<uint8_t> plain_dxbc;
        SX_CHECK(LiftRdna2ToDxil(plain, plain_dxbc, UnoptimizedStream()).ok());
        SX_CHECK(Validates(plain_dxbc, "a plain move"));
        // The identity control asks the source lane for its own value, so the
        // module is the plain move: no lane read, no ballot, no selection.
        SX_CHECK(identity_dxbc.size() <= plain_dxbc.size() + 32u);
        // The negative control: a permuting control is not the plain move, and
        // the lane read it needs is a much bigger module than either.
        SX_CHECK(dpp_dxbc.size() > identity_dxbc.size() + 128u);
    }

    // 10. The inactive-lane controls are what the modifier is for: without `fi`
    //     the lowering asks the wave which of its lanes are active, and with it
    //     the source lane is read whatever its state.
    {
        std::vector<uint8_t> guarded_code;
        PushMovDpp(guarded_code, 1u, 0u, 0x101u, 0xF, 0xF, true, false);  // row_shl:1, fi off
        NativeProgram guarded{};
        MakeWave64Compute(guarded_code, guarded);
        std::vector<uint8_t> guarded_dxbc;
        SX_CHECK(LiftRdna2ToDxil(guarded, guarded_dxbc, UnoptimizedStream()).ok());
        SX_CHECK(Validates(guarded_dxbc, "a DPP shift with bound control"));

        std::vector<uint8_t> fi_code;
        PushMovDpp(fi_code, 1u, 0u, 0x101u, 0xF, 0xF, true, true);  // row_shl:1, fi on
        NativeProgram fi{};
        MakeWave64Compute(fi_code, fi);
        std::vector<uint8_t> fi_dxbc;
        SX_CHECK(LiftRdna2ToDxil(fi, fi_dxbc, UnoptimizedStream()).ok());
        SX_CHECK(Validates(fi_dxbc, "a DPP shift that fetches inactive lanes"));
        // Fetching an inactive source lane skips the ballot and the activity
        // test, so the two modules cannot be the same size.
        SX_CHECK(guarded_dxbc.size() > fi_dxbc.size());
    }

    // 11. A DPP8 control lowers the same way, and a control RDNA2 does not have
    //     is refused with a stated reason instead of reading a wrong lane.
    {
        uint8_t rev[8] = {7, 6, 5, 4, 3, 2, 1, 0};
        std::vector<uint8_t> dpp8_code;
        PushMovDpp8(dpp8_code, 1u, 0u, Dpp8Selectors(rev), false);
        NativeProgram dpp8{};
        MakeWave64Compute(dpp8_code, dpp8);
        std::vector<uint8_t> dpp8_dxbc;
        SX_CHECK(LiftRdna2ToDxil(dpp8, dpp8_dxbc, UnoptimizedStream()).ok());
        SX_CHECK(Validates(dpp8_dxbc, "a DPP8 source"));
        SX_CHECK(dpp8_dxbc.size() > 0u);

        std::vector<uint8_t> bcast_code;
        PushMovDpp(bcast_code, 1u, 0u, 0x142u, 0xF, 0xF, false, false);  // row_bcast:15
        NativeProgram bcast{};
        MakeWave64Compute(bcast_code, bcast);
        std::vector<uint8_t> bcast_dxbc;
        const blackwall::Status st = LiftRdna2ToDxil(bcast, bcast_dxbc, UnoptimizedStream());
        SX_CHECK(!st.ok());
        SX_CHECK(st.message.find("DPP control") != std::string::npos);
    }

    // 12. The permlane pair lowers to a lane read selected by the nibbles of its
    //     two selector sources, with the inactive-lane rules of its `op_sel`.
    {
        std::vector<uint8_t> permlane_code;
        PushPermLane(permlane_code, false, 2u, 0u, 1u, 2u, false, true);
        NativeProgram permlane{};
        MakeWave64Compute(permlane_code, permlane);
        std::vector<uint8_t> permlane_dxbc;
        SX_CHECK(LiftRdna2ToDxil(permlane, permlane_dxbc, UnoptimizedStream()).ok());
        SX_CHECK(Validates(permlane_dxbc, "v_permlane16_b32"));

        std::vector<uint8_t> cross_code;
        PushPermLane(cross_code, true, 2u, 0u, 1u, 2u, false, false);
        NativeProgram cross{};
        MakeWave64Compute(cross_code, cross);
        std::vector<uint8_t> cross_dxbc;
        SX_CHECK(LiftRdna2ToDxil(cross, cross_dxbc, UnoptimizedStream()).ok());
        SX_CHECK(Validates(cross_dxbc, "v_permlanex16_b32"));
        // The x16 form reads the other row of the half and does not fetch
        // inactive lanes, so it is not the same module as the plain form.
        SX_CHECK(cross_dxbc.size() != permlane_dxbc.size());
    }

    // 13. Wave64 on 32-lane host waves: the module declares the host's wave
    //     size, keeps the guest lane numbering, and is still a module the
    //     validator accepts.
    {
        std::vector<uint8_t> code;
        PushMovDpp(code, 1u, 0u, QuadPerm(1, 2, 3, 0), 0xF, 0xF, false, false);
        PushPermLane(code, true, 2u, 0u, 1u, 2u, true, false);
        NativeProgram native{};
        MakeWave64Compute(code, native);
        std::vector<uint8_t> native_dxbc;
        SX_CHECK(LiftRdna2ToDxil(native, native_dxbc, UnoptimizedStream()).ok());
        SX_CHECK(Validates(native_dxbc, "a 64-lane wave"));
        const std::optional<Psv0Wave> native_wave = Psv0WaveSize(native_dxbc);
        SX_CHECK(native_wave.has_value());
        SX_CHECK(native_wave->min == 64u && native_wave->max == 64u);

        std::vector<uint8_t> emulated_dxbc;
        LiftOptions options = UnoptimizedStream();
        options.host_wave_size = 32;
        SX_CHECK(LiftRdna2ToDxil(native, emulated_dxbc, options).ok());
        SX_CHECK(Validates(emulated_dxbc, "a 64-lane wave emulated on 32-lane host waves"));
        const std::optional<Psv0Wave> emulated_wave = Psv0WaveSize(emulated_dxbc);
        SX_CHECK(emulated_wave.has_value());
        SX_CHECK(emulated_wave->min == 32u && emulated_wave->max == 32u);
        SX_CHECK(emulated_dxbc.size() > native_dxbc.size());
    }

    // 14. The emulation refuses what two 32-lane host waves cannot serve: a read
    //     of a lane of the other half, and a stage or a group that cannot place
    //     both halves at all.
    {
        std::vector<uint8_t> readlane_code;
        // v_readlane_b32 s2, v0, s4: the lane the scalar is taken from is the
        // second source, which may name a lane of the upper half.
        PushWord(readlane_code, (0x35u << 26) | (0x360u << 16) | 2u);
        PushWord(readlane_code, (4u << 9) | 0u);
        NativeProgram native{};
        MakeWave64Compute(readlane_code, native);
        std::vector<uint8_t> native_dxbc;
        SX_CHECK(LiftRdna2ToDxil(native, native_dxbc, UnoptimizedStream()).ok());
        SX_CHECK(Validates(native_dxbc, "a lane read of a whole 64-lane wave"));

        std::vector<uint8_t> emulated_dxbc;
        LiftOptions options = UnoptimizedStream();
        options.host_wave_size = 32;
        const blackwall::Status st = LiftRdna2ToDxil(native, emulated_dxbc, options);
        SX_CHECK(!st.ok());
        SX_CHECK(st.message.find("32-lane half") != std::string::npos);

        // A pixel program has no group-wide thread index to take its half from.
        NativeProgram pixel = native;
        pixel.stage = HwStage::Ps;
        pixel.threads = {1u, 1u, 1u};
        SX_CHECK(!LiftRdna2ToDxil(pixel, emulated_dxbc, options).ok());

        // A group of 32 threads holds half a guest wave.
        NativeProgram narrow = native;
        narrow.threads = {32u, 1u, 1u};
        SX_CHECK(!LiftRdna2ToDxil(narrow, emulated_dxbc, options).ok());

        // Asking for a wave size the program already has changes nothing.
        NativeProgram wave32 = native;
        wave32.wave64 = false;
        wave32.threads = {64u, 1u, 1u};
        std::vector<uint8_t> same_dxbc;
        SX_CHECK(LiftRdna2ToDxil(wave32, same_dxbc, options).ok());
        SX_CHECK(Validates(same_dxbc, "a wave32 program asked for 32-lane host waves"));
        std::vector<uint8_t> plain_dxbc;
        SX_CHECK(LiftRdna2ToDxil(wave32, plain_dxbc, UnoptimizedStream()).ok());
        SX_CHECK(Validates(plain_dxbc, "a wave32 program on its own wave size"));
        SX_CHECK(same_dxbc.size() == plain_dxbc.size());
    }

    // 15. A DPP modifier rewrites the instruction's first source and nothing
    //     else.  `v_sub_f32 v2, v0, v0` names one register twice, and the read
    //     of `src1` has to stay the thread's own lane: answering it with the
    //     permuted value would compute `perm(v0) - perm(v0)`, which folds the
    //     whole instruction to zero, and the same mistake turns
    //     `v_mul_f32 v2, v0, v0` into `perm(v0) * perm(v0)`.
    {
        std::vector<uint8_t> sub_code;
        PushVop2Dpp(sub_code, 0x004u, 2u, 0u, 0u, QuadPerm(1, 2, 3, 0), 0xF, 0xF, false, false);
        PushEndpgm(sub_code);
        std::vector<Instruction> decoded;
        SX_CHECK(DecodeProgram(sub_code.data(), sub_code.size(), decoded).ok());
        SX_CHECK(!decoded.empty());
        const DecodedFields fields = DecodeFields(decoded[0], 64);
        const auto* valu = std::get_if<ValuFields>(&fields);
        SX_CHECK(valu != nullptr && valu->src.size() >= 2u);
        // The instruction really is the alias the check is about: both sources
        // name VGPR 0, so the two reads cannot be told apart by register.
        SX_CHECK(valu->src[0].kind == Operand::Kind::Vector && valu->src[0].code == 0u);
        SX_CHECK(valu->src[1].kind == Operand::Kind::Vector && valu->src[1].code == 0u);
        SX_CHECK(DppPermutesOperand(fields, valu->src[0]));
        // The negative control: `src1` is not the modifier's operand even though
        // it names the same register as `src0`.
        SX_CHECK(!DppPermutesOperand(fields, valu->src[1]));
        // A destination that is also the first source is the same read, so it
        // must not take the permuted value either.
        SX_CHECK(valu->dst.has_value() && valu->dst->code == 2u);
        SX_CHECK(!DppPermutesOperand(fields, *valu->dst));

        // Both forms lift and validate.  Under the mistake the subtract would
        // read `perm(v0) - perm(v0)` and fold to zero and the multiply would
        // read `perm(v0) * perm(v0)`; neither shows up as a different module
        // shape, so the lane model check above is what separates them from the
        // ISA's `perm(v0) - v0`.
        const uint16_t two_source[] = {0x004u, 0x008u};  // v_sub_f32, v_mul_f32
        for (const uint16_t opcode : two_source) {
            std::vector<uint8_t> code;
            PushVop2Dpp(code, opcode, 2u, 0u, 0u, QuadPerm(1, 2, 3, 0), 0xF, 0xF, false, false);
            NativeProgram program{};
            MakeWave64Compute(code, program);
            std::vector<uint8_t> dxbc;
            SX_CHECK(LiftRdna2ToDxil(program, dxbc, UnoptimizedStream()).ok());
            SX_CHECK(Validates(dxbc, opcode == 0x004u ? "a two-source DPP subtract"
                                                      : "a two-source DPP multiply"));
        }
    }

    // 16. `bound_ctrl` and `fi` are two rules, not one.  `bound_ctrl` says what a
    //     source lane outside the control's reach becomes (a zero, where clear it
    //     stays the destination's own value); `fi` says whether an inactive
    //     source lane is fetched at all.  Each one adds the work it asks for: the
    //     ballot of the activity test where `fi` is clear, and the zero select
    //     where `bound_ctrl` is set, so an inactive in-range lane cannot pick the
    //     zero up.
    {
        auto lift_shift = [](bool bound_ctrl, bool fi, std::vector<uint8_t>& dxbc) -> bool {
            std::vector<uint8_t> code;
            PushMovDpp(code, 1u, 0u, 0x101u, 0xF, 0xF, bound_ctrl, fi);  // row_shl:1
            NativeProgram program{};
            MakeWave64Compute(code, program);
            return LiftRdna2ToDxil(program, dxbc, UnoptimizedStream()).ok();
        };
        std::vector<uint8_t> bounded;    // bound_ctrl, no fi
        std::vector<uint8_t> unbounded;  // neither
        std::vector<uint8_t> fetch;      // fi, no bound_ctrl
        std::vector<uint8_t> both;       // both
        SX_CHECK(lift_shift(true, false, bounded));
        SX_CHECK(lift_shift(false, false, unbounded));
        SX_CHECK(lift_shift(false, true, fetch));
        SX_CHECK(lift_shift(true, true, both));
        SX_CHECK(Validates(bounded, "a DPP shift with bound control alone"));
        SX_CHECK(Validates(unbounded, "a DPP shift with neither control"));
        SX_CHECK(Validates(fetch, "a DPP shift that fetches inactive lanes"));
        SX_CHECK(Validates(both, "a DPP shift with both controls"));
        // `fi` clear asks the wave which of its lanes are active.
        SX_CHECK(unbounded.size() > fetch.size());
        SX_CHECK(bounded.size() > both.size());
        // `bound_ctrl` set asks for the separate zero of an out-of-range source.
        SX_CHECK(bounded.size() > unbounded.size());
        SX_CHECK(both.size() > fetch.size());

        // The gfx11 row controls are refused the same way a wave shift is.
        const uint16_t gfx11_only[] = {0x150u, 0x155u, 0x160u, 0x161u};
        for (const uint16_t ctrl : gfx11_only) {
            std::vector<uint8_t> code;
            PushMovDpp(code, 1u, 0u, ctrl, 0xF, 0xF, false, false);
            NativeProgram program{};
            MakeWave64Compute(code, program);
            std::vector<uint8_t> dxbc;
            const blackwall::Status st = LiftRdna2ToDxil(program, dxbc, UnoptimizedStream());
            SX_CHECK(!st.ok());
            SX_CHECK(st.message.find("DPP control") != std::string::npos);
        }
    }

    // 17. Issue #1008: compute wave-plan uniform split.  A pure 64-lane compute
    //     shader qualifies for the uniform split into two native 32-lane waves;
    //     a cross-half operation, LDS usage or scalar write disqualifies it and
    //     leaves the requested paired Wave64 mapping in place.
    {
        SX_CHECK(!blackwall::gpu::ComputeWavePlanSplitEnabled(nullptr));
        SX_CHECK(!blackwall::gpu::ComputeWavePlanSplitEnabled(""));
        SX_CHECK(!blackwall::gpu::ComputeWavePlanSplitEnabled("0"));
        SX_CHECK(!blackwall::gpu::ComputeWavePlanSplitEnabled("true"));
        SX_CHECK(blackwall::gpu::ComputeWavePlanSplitEnabled("1"));

        std::vector<uint8_t> pure_code;
        PushMov(pure_code, 1u, 0u);
        PushMov(pure_code, 2u, 1u);
        NativeProgram pure{};
        MakeWave64Compute(pure_code, pure);
        const blackwall::gpu::ComputeWavePlan pure_plan =
            blackwall::gpu::AnalyzeComputeWavePlan(pure);
        SX_CHECK(pure_plan.decode_ok);
        SX_CHECK(pure_plan.UniformSplit());
        SX_CHECK(pure_plan.cross_half_ops == 0u);
        SX_CHECK(pure_plan.lds_ops == 0u);
        SX_CHECK(pure_plan.scalar_writes == 0u);

        std::vector<uint8_t> cross_code;
        PushReadLane(cross_code, 2u, 0u, 4u);
        NativeProgram cross{};
        MakeWave64Compute(cross_code, cross);
        const blackwall::gpu::ComputeWavePlan cross_plan =
            blackwall::gpu::AnalyzeComputeWavePlan(cross);
        SX_CHECK(!cross_plan.UniformSplit());
        SX_CHECK(cross_plan.cross_half_ops > 0u);

        std::vector<uint8_t> lds_code;
        PushMov(lds_code, 1u, 0u);
        PushDsWrite(lds_code, 1u, 0u);
        NativeProgram lds{};
        MakeWave64Compute(lds_code, lds);
        const blackwall::gpu::ComputeWavePlan lds_plan =
            blackwall::gpu::AnalyzeComputeWavePlan(lds);
        SX_CHECK(!lds_plan.UniformSplit());
        SX_CHECK(lds_plan.lds_ops > 0u);

        std::vector<uint8_t> scalar_code;
        PushScalarMov(scalar_code, 0u, 7u);
        PushMov(scalar_code, 1u, 0u);
        NativeProgram scalar{};
        MakeWave64Compute(scalar_code, scalar);
        const blackwall::gpu::ComputeWavePlan scalar_plan =
            blackwall::gpu::AnalyzeComputeWavePlan(scalar);
        SX_CHECK(!scalar_plan.UniformSplit());
        SX_CHECK(scalar_plan.scalar_writes > 0u);

        LiftOptions paired = UnoptimizedStream();
        paired.host_wave_size = 32;
        paired.wave64_pairing = Wave64Pairing::kPaired;

        SetSwitch(blackwall::gpu::kComputeWavePlanSplitEnv, nullptr);
        std::vector<uint8_t> off_dxbc;
        SX_CHECK(LiftRdna2ToDxil(pure, off_dxbc, paired).ok());
        SX_CHECK(Validates(off_dxbc, "a pure wave64 compute shader paired off"));
        SX_CHECK(Psv0ThreadX(off_dxbc) == 32u);

        SetSwitch(blackwall::gpu::kComputeWavePlanSplitEnv, "1");
        std::vector<uint8_t> split_dxbc;
        LiftReport split_report{};
        SX_CHECK(LiftRdna2ToDxil(pure, split_dxbc, paired, &split_report).ok());
        SX_CHECK(Validates(split_dxbc, "a pure wave64 compute shader uniform split"));
        SX_CHECK(split_report.compute_wave_plan_uniform_split);
        SX_CHECK(Psv0ThreadX(split_dxbc) == 64u);
        SX_CHECK(split_dxbc != off_dxbc);

        // Cross-half and LDS programs stay on the paired mapping when the
        // switch is armed, so the paired-lane exchange path is preserved.
        std::vector<uint8_t> cross_dxbc;
        LiftReport cross_report{};
        SX_CHECK(LiftRdna2ToDxil(cross, cross_dxbc, paired, &cross_report).ok());
        SX_CHECK(Validates(cross_dxbc, "a cross-half wave64 compute shader paired"));
        SX_CHECK(!cross_report.compute_wave_plan_uniform_split);
        SX_CHECK(cross_report.compute_wave_plan_cross_half_ops > 0u);
        SX_CHECK(Psv0ThreadX(cross_dxbc) == 32u);

        std::vector<uint8_t> lds_dxbc;
        LiftReport lds_report{};
        SX_CHECK(LiftRdna2ToDxil(lds, lds_dxbc, paired, &lds_report).ok());
        SX_CHECK(Validates(lds_dxbc, "an LDS wave64 compute shader paired"));
        SX_CHECK(!lds_report.compute_wave_plan_uniform_split);
        SX_CHECK(lds_report.compute_wave_plan_lds_ops > 0u);
        SX_CHECK(Psv0ThreadX(lds_dxbc) == 32u);

        SetSwitch(blackwall::gpu::kComputeWavePlanSplitEnv, nullptr);
    }

    std::cout << "[test_rdna2_wave64_dpp] all checks passed\n";
    return 0;
}
