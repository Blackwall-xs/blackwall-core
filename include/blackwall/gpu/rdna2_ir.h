// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/rdna2_isa.h"

namespace blackwall::rdna2 {

inline constexpr uint8_t kRegM0 = 124;
inline constexpr uint8_t kRegParked = 128;

// The switch that arms the entry-edge phi wiring (stage i354): a program whose
// first block is also reached by an edge keeps the value the program entered
// the block with.  Off by default; only the exact value "1" turns it on, and
// the variable is read on every call so a test can flip it in-process.
inline constexpr const char* kEntryPhiWiringEnvVar = "BLACKWALL_LOOP_PHI_WIRING";

/// Whether an environment value arms the entry-edge phi wiring: the exact
/// string "1" and nothing else.
bool EntryPhiWiringSwitchIsOn(const char* value) noexcept;

/// The switch as the process environment holds it, read fresh on every call.
bool EntryPhiWiringEnabled() noexcept;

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
    // For `Kind::Indirect`: the blocks the indirect branch can reach, in
    // ascending order.  An `s_setpc_b64` whose target the decoder cannot fold
    // into one address is only lowerable while this set is bounded and
    // statically known - a subroutine return to the program's own call sites,
    // or a select over a handful of address constants.  An empty list is an
    // indirect branch the structuring does not follow, which is refused with a
    // stated reason instead of being guessed at.
    std::vector<size_t> targets;
};

struct Phi {
    Reg reg{};
    Value value = kNoValue;
    std::vector<Value> args;  // One per predecessor in IrBlock::preds order
    // The value the program enters the block with, for the program's first block
    // when that block also has predecessors (a loop whose back edge lands on the
    // program's own first block).  The entry edge is not a predecessor edge and
    // has no block to name, so it is carried here beside `args`; kNoValue for
    // every other phi.  Off by default behind BLACKWALL_LOOP_PHI_WIRING=1, and
    // kNoValue everywhere while the switch is off (stage i354).
    Value entry_arg = kNoValue;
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
    // The scalar registers the program declares, which is how far a relative
    // scalar move can reach (stage F39).  Zero for a program that does not
    // state its allocation, and then a relative move has no range to name.
    uint16_t sgprs = 0;
    std::vector<IrBlock> blocks;
    std::vector<std::pair<Reg, Value>> inputs;
    // How many times an irreducible flow graph was split into reducible copies
    // while this program's blocks were built (stage F25).  Zero for a program
    // whose control flow was already reducible; a non-zero count is a program
    // that a dominance-based structuring could not describe as written, and
    // that the lifter now lowers from its duplicated blocks instead of
    // refusing.
    uint32_t irreducible_splits = 0;
};

/// A source operand's value when the instruction states it as a literal or an
/// inline integer constant; nothing otherwise.  Shared with the literal-counted
/// loop test (issue #527).
std::optional<uint32_t> ConstantOperandValue(const Instruction& inst, const Operand& op);

// Decodes GFX10/RDNA2 machine code and builds one-to-one SSA IR.  `sgprs` is
// the scalar allocation the program declares, which bounds the registers a
// relative move can reach; a caller that does not know it leaves it zero.
Status BuildSsaIr(
    const uint8_t* code,
    size_t size,
    bool wave64,
    uint16_t vgprs,
    IrProgram& out_program,
    uint16_t sgprs = 0);

}  // namespace blackwall::rdna2
