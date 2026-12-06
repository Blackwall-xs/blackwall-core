// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::rdna2 {

enum class Encoding : uint8_t {
    Sop2,
    Sopk,
    Sop1,
    Sopc,
    Sopp,
    Smem,
    Vop2,
    Vop1,
    Vopc,
    Vop3,
    Vop3p,
    Vintrp,
    Ds,
    Mubuf,
    Mtbuf,
    Mimg,
    Exp,
    Flat,
    Global,
    Scratch,
};

struct Instruction {
    size_t offset = 0;
    Encoding encoding = Encoding::Sop1;
    uint16_t opcode = 0;
    std::vector<uint32_t> words;
    const char* name = nullptr;
};

const char* LookupOpcodeName(Encoding encoding, uint16_t opcode);

// Decodes all GFX10/RDNA2 instructions reachable via control flow from offset 0.
Status DecodeProgram(const uint8_t* code, size_t size, std::vector<Instruction>& out_insts);

// Operand code of `null` (no register; reads as 0).
inline constexpr uint8_t kOperandNull = 125;
inline constexpr uint8_t kOperandVcc = 106;
inline constexpr uint8_t kOperandExec = 126;

struct Operand {
    enum class Kind : uint8_t {
        Scalar,
        Vector,
        Const,
        Literal,
        Attr,
    };
    Kind kind = Kind::Const;
    uint8_t code = 0;     // Scalar code (0-127), Vector reg (0-255), Const code, or Attr index
    uint8_t dwords = 1;   // Register width in dwords (Scalar/Vector)
    uint8_t chan = 0;     // Attr channel (0-3 = x-w)
    bool high = false;    // Attr upper f16 half
    uint32_t literal = 0; // Literal 32-bit value

    static Operand Scalar(uint8_t c, uint8_t dw = 1) {
        Operand op{};
        op.kind = Kind::Scalar;
        op.code = c;
        op.dwords = dw;
        return op;
    }
    static Operand Vector(uint8_t r, uint8_t dw = 1) {
        Operand op{};
        op.kind = Kind::Vector;
        op.code = r;
        op.dwords = dw;
        return op;
    }
    static Operand Const(uint8_t c) {
        Operand op{};
        op.kind = Kind::Const;
        op.code = c;
        return op;
    }
    static Operand Literal(uint32_t lit) {
        Operand op{};
        op.kind = Kind::Literal;
        op.literal = lit;
        return op;
    }
    static Operand Attr(uint8_t index, uint8_t chan, bool high = false) {
        Operand op{};
        op.kind = Kind::Attr;
        op.code = index;
        op.chan = chan;
        op.high = high;
        return op;
    }
};

struct Cache {
    bool glc = false;
    bool slc = false;
    bool dlc = false;
};

struct Sdwa {
    uint8_t dst_sel = 6;
    uint8_t dst_unused = 0;
    std::array<uint8_t, 2> src_sel = {6, 6};
    uint8_t sext = 0;
};

struct DppRow {
    uint16_t ctrl = 0;
    uint8_t row_mask = 0xF;
    uint8_t bank_mask = 0xF;
    bool bound_ctrl = false;
    bool fi = false;
};

struct DppLanes {
    uint32_t sel = 0;
    bool fi = false;
};

using Dpp = std::variant<DppRow, DppLanes>;

// The lanes of a wave, as the cross-lane instructions name them.  A wave64 wave
// has lanes 0-63 and a wave32 wave lanes 0-31; a lane select the ISA stores in
// a register is masked to that width (`v_readlane_b32`, `v_writelane_b32`,
// `ds_bpermute_b32`).
inline constexpr uint32_t kWave64Lanes = 64;
inline constexpr uint32_t kWave32Lanes = 32;

uint32_t WaveLaneMask(uint8_t wave_size);

// What a data parallel primitive (DPP) control selects, as a table over the
// lanes of the group the control permutes within: a quad permute works within 4
// lanes, a DPP8 control within 8 and a row control within the 16 lanes of a row.
// A control the RDNA2 ISA does not define - the wave-wide shifts and the row
// broadcasts an earlier family had - has no table, and a lowering that meets
// one refuses instead of guessing.
struct DppLaneMap {
    uint8_t group = 0;        // lanes per group: 4, 8 or 16
    uint8_t offset[16] = {};  // source lane within the group, per position
    bool in_bounds[16] = {};  // false where the control reads past the group
};

std::optional<DppLaneMap> Dpp16LaneMap(uint16_t ctrl);
DppLaneMap Dpp8LaneMap(uint32_t sel);

// What a DPP control does to one destination lane: the lane it reads, whether
// the row and bank masks leave this destination lane alone, and whether the
// source lane is inside the group at all.
struct DppLane {
    uint32_t source = 0;
    bool written = false;
    bool in_bounds = false;
};

DppLane Dpp16Lane(const DppRow& dpp, const DppLaneMap& map, uint32_t lane, uint8_t wave_size);
DppLane Dpp8Lane(const DppLanes& dpp, uint32_t lane, uint8_t wave_size);

// Whether the control leaves every lane of the wave reading its own value, so
// the lowering can keep the source operand instead of permuting it.
bool Dpp16IsIdentity(const DppRow& dpp, uint8_t wave_size);
bool Dpp8IsIdentity(const DppLanes& dpp, uint8_t wave_size);

// The lane `v_permlane16_b32` (`cross` false) or `v_permlanex16_b32` (`cross`
// true) reads for `lane`.  The selector is one nibble per lane of the 16-lane
// row: nibbles 0-7 come from the low dword of `selectors` and nibbles 8-15 from
// its high dword, so the pair the instruction names as {src2, src1} is the
// 64-bit value this takes.  The x16 form reads the other row of the same
// 32-lane half, never the other half.
//
// This is the reference statement of the ISA rule, computed over lane numbers
// the tests already know.  The lowering emits the same rule over the lane
// numbers it only knows at run time (the `v_permlane16_b32` branch in
// `src/gpu/rdna2_lifter.cpp`), so the two are the same arithmetic written twice
// and have to be changed together.
uint32_t PermLaneSource(uint64_t selectors, uint32_t lane, bool cross);

// A wave64 program run on 32-lane host waves is two host waves per guest wave:
// the low half of the guest wave (lanes 0-31) and its high half (lanes 32-63).
// The guest lane is the host's lane index plus 32 for the high half, and a
// thread's half is its position in its group, so the emulation derives it from
// the group's flat thread index.
inline constexpr uint32_t kWave64HalfLanes = 32;

uint32_t GuestLaneIndex(uint32_t host_lane, uint32_t half);
// The host wave's own view of a guest lane: the low five bits, which is the
// lane the host wave holding that guest lane can address.
uint32_t HostLaneOf(uint32_t guest_lane);

struct SopFields {
    std::optional<Operand> dst;
    std::vector<Operand> src;
    std::optional<uint16_t> imm;
};

struct SoppFields {
    uint16_t imm = 0;
};

struct SmemFields {
    std::optional<Operand> data;
    Operand base{};
    int32_t offset = 0;
    Operand soffset{};
    Cache cache{};
};

struct ValuFields {
    std::optional<Operand> dst;
    std::vector<Operand> src;
    std::optional<Operand> carry;
    uint8_t abs = 0;
    uint8_t neg = 0;
    uint8_t neg_hi = 0;
    uint8_t opsel = 0;
    uint8_t opsel_hi = 0;
    uint8_t omod = 0;
    bool clamp = false;
    std::optional<Sdwa> sdwa;
    std::optional<Dpp> dpp;
};

struct VintrpFields {
    Operand dst{};
    Operand src{};
    Operand attr{};
};

struct DsFields {
    std::optional<Operand> dst;
    std::optional<Operand> addr;
    std::vector<Operand> data;
    uint8_t offset0 = 0;
    uint8_t offset1 = 0;
    bool gds = false;
};

struct BufferFields {
    std::optional<Operand> data;
    Operand addr{};
    Operand rsrc{};
    Operand soffset{};
    uint16_t offset = 0;
    bool offen = false;
    bool idxen = false;
    std::optional<uint8_t> format;
    bool lds = false;
    bool tfe = false;
    Cache cache{};
};

struct ImageFields {
    Operand data{};
    std::vector<Operand> addr;
    Operand rsrc{};
    std::optional<Operand> sampler;
    uint8_t dmask = 0;
    uint8_t dim = 0;
    bool unorm = false;
    bool r128 = false;
    bool a16 = false;
    bool d16 = false;
    bool tfe = false;
    bool lwe = false;
    Cache cache{};
};

struct FlatFields {
    std::optional<Operand> dst;
    std::optional<Operand> addr;
    std::optional<Operand> data;
    std::optional<Operand> saddr;
    int16_t offset = 0;
    bool lds = false;
    Cache cache{};
};

struct ExpFields {
    uint8_t target = 0;
    std::array<std::optional<Operand>, 4> src;
    bool compr = false;
    bool done = false;
    bool vm = false;
};

using DecodedFields = std::variant<
    SopFields,
    SoppFields,
    SmemFields,
    ValuFields,
    VintrpFields,
    DsFields,
    BufferFields,
    ImageFields,
    FlatFields,
    ExpFields>;

// Decodes operand fields for a decoded GFX10/RDNA2 instruction.
DecodedFields DecodeFields(const Instruction& inst, uint8_t wave_size = 64);

// Whether `op`, a source operand of the instruction whose fields are `fields`,
// is the one a DPP modifier rewrites.  The modifier permutes the instruction's
// first source and nothing else, so a second source that names the same VGPR -
// `v_mul_f32 v2, v0, v0` or `v_sub_f32 v2, v0, v0` under a DPP control, or a
// form whose destination is also its first source - still reads the thread's
// own lane.  The answer is decided by the operand's position, not by its
// register number: matching on the operands' fields instead would answer yes
// for every one of those reads and compute `perm(v0) * perm(v0)` where the ISA
// asks for `perm(v0) * v0`.
bool DppPermutesOperand(const DecodedFields& fields, const Operand& op);

}  // namespace blackwall::rdna2
