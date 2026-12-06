// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/rdna2_isa.h"

namespace blackwall::rdna2 {

inline constexpr uint8_t kRegM0 = 124;
inline constexpr uint8_t kRegParked = 128;

using Value = uint32_t;
inline constexpr Value kNoValue = std::numeric_limits<uint32_t>::max();

struct Reg {
    enum class Kind : uint8_t {
        S = 0,
        Scc = 1,
        V = 2,
    };
    Kind kind = Kind::S;
    uint8_t index = 0;

    static constexpr Reg S(uint8_t code) { return Reg{Kind::S, code}; }
    static constexpr Reg Scc() { return Reg{Kind::Scc, 0}; }
    static constexpr Reg V(uint8_t reg) { return Reg{Kind::V, reg}; }

    constexpr bool operator==(const Reg& o) const {
        return kind == o.kind && (kind == Kind::Scc || index == o.index);
    }
    constexpr bool operator!=(const Reg& o) const { return !(*this == o); }
    constexpr bool operator<(const Reg& o) const {
        if (kind != o.kind) return kind < o.kind;
        return kind != Kind::Scc && index < o.index;
    }
};

struct Exit {
    enum class Kind : uint8_t {
        Jump = 0,
        Branch = 1,
        End = 2,
        Indirect = 3,
    };
    Kind kind = Kind::End;
    size_t taken = 0;
    size_t not_taken = 0;
};

struct Phi {
    Reg reg{};
    Value value = kNoValue;
    std::vector<Value> args;  // One per predecessor in IrBlock::preds order
};

struct IrInst {
    Instruction machine;
    DecodedFields fields;
    std::vector<std::pair<Reg, Value>> reads;
    std::vector<std::pair<Reg, Value>> writes;
};

struct IrBlock {
    size_t offset = 0;
    std::vector<size_t> preds;
    std::vector<Phi> phis;
    std::vector<IrInst> insts;
    Exit exit{};
};

struct IrProgram {
    bool wave64 = true;
    uint16_t vgprs = 0;
    std::vector<IrBlock> blocks;
    std::vector<std::pair<Reg, Value>> inputs;
};

// Decodes GFX10/RDNA2 machine code and builds one-to-one SSA IR.
Status BuildSsaIr(
    const uint8_t* code,
    size_t size,
    bool wave64,
    uint16_t vgprs,
    IrProgram& out_program);

}  // namespace blackwall::rdna2
