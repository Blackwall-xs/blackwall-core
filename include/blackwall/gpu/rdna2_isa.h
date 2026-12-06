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

}  // namespace blackwall::rdna2
