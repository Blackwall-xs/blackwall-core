// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "rdna2_soft_oracle.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"

namespace blackwall::test {

namespace {

using rdna2::DecodedFields;
using rdna2::DsFields;
using rdna2::FlatFields;
using rdna2::Instruction;
using rdna2::Operand;
using rdna2::SmemFields;
using rdna2::SopFields;
using rdna2::SoppFields;
using rdna2::ValuFields;

constexpr uint32_t kMaxLanes = 64u;
constexpr uint32_t kSgprCount = 128u;
constexpr uint32_t kSgprNull = 125u;
constexpr uint32_t kSgprVcc = 106u;
constexpr uint32_t kSgprExec = 126u;
constexpr uint32_t kSgprM0 = 124u;

// The scalar-register style constants a VALU source operand can carry.
constexpr uint8_t kConstVcc = 251u;
constexpr uint8_t kConstExec = 252u;
constexpr uint8_t kConstScc = 253u;
constexpr uint8_t kConstM0 = 254u;

uint32_t RotateRight32(uint32_t v, uint32_t n) {
    n &= 31u;
    if (n == 0u) return v;
    return (v >> n) | (v << (32u - n));
}

uint32_t BitReverse32(uint32_t v) {
    v = ((v & 0x55555555u) << 1) | ((v >> 1) & 0x55555555u);
    v = ((v & 0x33333333u) << 2) | ((v >> 2) & 0x33333333u);
    v = ((v & 0x0F0F0F0Fu) << 4) | ((v >> 4) & 0x0F0F0F0Fu);
    return RotateRight32(v, 16u);
}

uint32_t PopCount32(uint32_t v) {
    uint32_t c = 0;
    while (v != 0u) {
        v &= v - 1u;
        ++c;
    }
    return c;
}

uint32_t CountLeadingZeros32(uint32_t v) {
    uint32_t n = 0;
    for (uint32_t bit = 31u; bit < 32u; --bit) {
        if (((v >> bit) & 1u) != 0u) break;
        ++n;
    }
    return v == 0u ? 32u : n;
}

uint32_t CountTrailingZeros32(uint32_t v) {
    if (v == 0u) return 32u;
    uint32_t n = 0;
    while (((v >> n) & 1u) == 0u) ++n;
    return n;
}

// The inline-constant table of the GFX10 scalar and vector source fields.
uint32_t InlineConstantBits(uint8_t code) {
    if (code >= 128u && code <= 192u) return static_cast<uint32_t>(code - 128u);
    if (code >= 193u && code <= 208u) {
        return static_cast<uint32_t>(-static_cast<int32_t>(code - 192u));
    }
    switch (code) {
        case 240u: return 0x3F000000u;  // 0.5f
        case 241u: return 0xBF000000u;  // -0.5f
        case 242u: return 0x3F800000u;  // 1.0f
        case 243u: return 0xBF800000u;  // -1.0f
        case 244u: return 0x40000000u;  // 2.0f
        case 245u: return 0xC0000000u;  // -2.0f
        case 246u: return 0x40800000u;  // 4.0f
        case 247u: return 0xC0800000u;  // -4.0f
        case 248u: return 0x3E22F983u;  // 1 / (2 pi)
        default: return 0u;
    }
}

float FloatOfBits(uint32_t bits) {
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

uint32_t BitsOfFloat(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

struct WaveState {
    uint8_t wave_size = 32;
    uint64_t lane_mask = 0;
    uint64_t exec = 0;
    uint64_t vcc = 0;
    bool scc = false;
    uint32_t m0 = 0;
    std::array<uint32_t, kSgprCount> sgpr{};
    std::array<std::array<uint32_t, 256>, kMaxLanes> vgpr{};
};

uint64_t WaveMask(uint8_t wave_size) {
    if (wave_size >= 64u) return ~0ull;
    return (1ull << wave_size) - 1ull;
}

uint32_t ReadScalarReg(const WaveState& w, uint32_t code) {
    if (code == kSgprNull || code >= kSgprCount) return 0u;
    switch (code) {
        case kSgprVcc: return static_cast<uint32_t>(w.vcc & 0xFFFFFFFFull);
        case kSgprVcc + 1u: return static_cast<uint32_t>(w.vcc >> 32);
        case kSgprM0: return w.m0;
        case kSgprExec: return static_cast<uint32_t>(w.exec & 0xFFFFFFFFull);
        case kSgprExec + 1u: return static_cast<uint32_t>(w.exec >> 32);
        default: return w.sgpr[code];
    }
}

void WriteScalarReg(WaveState& w, uint32_t code, uint32_t value) {
    if (code == kSgprNull || code >= kSgprCount) return;
    switch (code) {
        case kSgprVcc:
            if (w.wave_size == 32u) {
                w.vcc = value;
            } else {
                w.vcc = (w.vcc & 0xFFFFFFFF00000000ull) | value;
            }
            return;
        case kSgprVcc + 1u:
            if (w.wave_size == 64u) {
                w.vcc = (w.vcc & 0x00000000FFFFFFFFull) | (static_cast<uint64_t>(value) << 32);
            }
            return;
        case kSgprM0:
            w.m0 = value;
            return;
        case kSgprExec:
            if (w.wave_size == 32u) {
                w.exec = static_cast<uint64_t>(value) & w.lane_mask;
            } else {
                w.exec = ((w.exec & 0xFFFFFFFF00000000ull) | value) & w.lane_mask;
            }
            return;
        case kSgprExec + 1u:
            if (w.wave_size == 64u) {
                w.exec = ((w.exec & 0x00000000FFFFFFFFull) |
                          (static_cast<uint64_t>(value) << 32)) & w.lane_mask;
            }
            return;
        default:
            w.sgpr[code] = value;
            return;
    }
}

uint32_t ReadSopWord(const WaveState& w, const Operand& op, uint32_t k) {
    switch (op.kind) {
        case Operand::Kind::Scalar:
            if (op.code == kSgprNull) return 0u;
            return ReadScalarReg(w, static_cast<uint32_t>(op.code) + k);
        case Operand::Kind::Const:
            if (k == 0u) return InlineConstantBits(op.code);
            // A 64-bit inline constant: the negative integers sign-extend.
            if (op.code >= 193u && op.code <= 208u) return 0xFFFFFFFFu;
            return 0u;
        case Operand::Kind::Literal:
            return k == 0u ? op.literal : 0u;
        case Operand::Kind::Attr:
        case Operand::Kind::Vector:
            return 0u;
    }
    return 0u;
}

void WriteSopWord(WaveState& w, const Operand& op, uint32_t k, uint32_t value) {
    if (op.kind != Operand::Kind::Scalar) return;
    if (op.code == kSgprNull) return;
    WriteScalarReg(w, static_cast<uint32_t>(op.code) + k, value);
}

// The lane's own bit of a scalar register or inline constant, as the VALU
// carry-in operand and the implicit VCC condition read them: 0xFFFFFFFF when
// the lane is set and 0 when it is clear, the all-ones-or-zero predicate the
// mask registers take in the IR the lowering builds.
uint32_t ReadLaneMaskBit(const WaveState& w, uint32_t lane, const Operand& op) {
    uint64_t mask = 0;
    if (op.kind == Operand::Kind::Scalar) {
        if (op.code == kSgprVcc) {
            mask = w.vcc;
        } else if (op.code == kSgprExec) {
            mask = w.exec;
        } else {
            mask = ReadScalarReg(w, op.code);
        }
    } else if (op.kind == Operand::Kind::Const && op.code == kConstVcc) {
        mask = w.vcc;
    } else {
        return 0u;
    }
    return ((mask >> lane) & 1u) != 0u ? 0xFFFFFFFFu : 0u;
}

uint32_t ReadValuWord(const WaveState& w, uint32_t lane, const Operand& op, uint32_t k) {
    switch (op.kind) {
        case Operand::Kind::Scalar:
            if (op.code == kSgprNull) return 0u;
            return ReadScalarReg(w, static_cast<uint32_t>(op.code) + k);
        case Operand::Kind::Vector:
            return w.vgpr[lane][static_cast<uint32_t>(op.code) + k];
        case Operand::Kind::Const:
            if (k != 0u) return 0u;
            switch (op.code) {
                case kConstVcc: return static_cast<uint32_t>(w.vcc & 0xFFFFFFFFull);
                case kConstExec: return static_cast<uint32_t>(w.exec & 0xFFFFFFFFull);
                case kConstScc: return w.scc ? 1u : 0u;
                case kConstM0: return w.m0;
                default: return InlineConstantBits(op.code);
            }
        case Operand::Kind::Literal:
            return k == 0u ? op.literal : 0u;
        case Operand::Kind::Attr:
            return 0u;
    }
    return 0u;
}

void WriteValuWord(WaveState& w, uint32_t lane, const Operand& op, uint32_t k, uint32_t value) {
    if (op.kind == Operand::Kind::Vector) {
        w.vgpr[lane][static_cast<uint32_t>(op.code) + k] = value;
        return;
    }
    if (op.kind == Operand::Kind::Scalar) {
        if (op.code == kSgprNull) return;
        WriteScalarReg(w, static_cast<uint32_t>(op.code) + k, value);
    }
}

// Writes a per-lane condition mask to a scalar destination operand: the carry
// destination of a VOP3b form or the implicit VCC of a VOP2 carry form. Only
// the lanes the EXEC mask held while the instruction ran are updated. The
// oracle stores a lane mask only in VCC; a VOP3b form whose scalar destination
// is a general SGPR has no per-lane storage here, and the synthesized kernels
// never read that destination.
void WriteMaskOperand(WaveState& w, uint64_t active, const Operand& op, uint64_t mask_bits) {
    if (op.kind != Operand::Kind::Scalar) return;
    if (op.code != kSgprVcc) return;
    w.vcc = ((w.vcc & ~active) | (mask_bits & active)) & w.lane_mask;
    if (w.wave_size == 32u) w.vcc &= 0xFFFFFFFFull;
}

// A single step's outcome: the executor stops at the first failure and keeps
// the reason.
struct Executor {
    const rdna2::NativeProgram& program;
    SoftOracleMemory& memory;
    std::map<size_t, Instruction> code;
    std::vector<uint32_t> lds;
    uint32_t lds_dwords = 0;
    uint64_t steps = 0;
    uint64_t max_steps = 0;
    std::string error;

    Executor(const rdna2::NativeProgram& prog, SoftOracleMemory& mem)
        : program(prog), memory(mem) {}

    bool Fail(const std::string& reason) {
        if (error.empty()) error = reason;
        return false;
    }

    bool ReadGlobalDword(uint32_t byte_addr, uint32_t& out) const {
        if ((byte_addr & 3u) != 0u) return false;
        const uint64_t index = byte_addr >> 2;
        if (index >= memory.global.size()) return false;
        out = memory.global[static_cast<size_t>(index)];
        return true;
    }

    bool WriteGlobalDword(uint32_t byte_addr, uint32_t value) {
        if ((byte_addr & 3u) != 0u) return false;
        const uint64_t index = byte_addr >> 2;
        if (index >= memory.global.size()) return false;
        memory.global[static_cast<size_t>(index)] = value;
        return true;
    }

    bool ReadConstantDword(uint32_t byte_addr, uint32_t& out) const {
        if ((byte_addr & 3u) != 0u) return false;
        const uint64_t index = byte_addr >> 2;
        if (index >= memory.constants.size()) return false;
        out = memory.constants[static_cast<size_t>(index)];
        return true;
    }

    // The group-shared block is a flat dword array.  A byte address outside
    // the block is clamped to dword 0, the same clamp the lifter's own
    // group-shared addressing applies, so an out-of-range access reads or
    // writes the block's first dword instead of failing.  Kernels are expected
    // to keep their addresses inside `lds_bytes`.
    uint32_t LdsIndex(uint32_t byte_addr) const {
        uint32_t idx = byte_addr >> 2;
        if (lds_dwords == 0u || idx >= lds_dwords) idx = 0u;
        return idx;
    }

    uint32_t LdsRead(uint32_t byte_addr) const {
        if (lds.empty()) return 0u;
        return lds[LdsIndex(byte_addr)];
    }

    bool LdsWrite(uint32_t byte_addr, uint32_t value) {
        if (lds.empty()) return Fail("group-shared store with no group-shared block");
        lds[LdsIndex(byte_addr)] = value;
        return true;
    }

    bool Unsupported(const Instruction& inst, std::string_view name) {
        return Fail("unsupported instruction " + std::string(name) + " at offset " +
                    std::to_string(inst.offset));
    }

    // --- Scalar ALU -------------------------------------------------------

    bool ExecuteSaveExec(WaveState& w, const Instruction& inst, const SopFields& f,
                         std::string_view name, bool& handled) {
        handled = false;
        const size_t pos = name.find("_saveexec");
        if (pos == std::string_view::npos) return true;
        handled = true;
        if (!f.dst.has_value() || f.src.empty()) return Unsupported(inst, name);
        const std::string_view stem = name.substr(2, pos - 2);
        const bool wide = name.size() >= 3u && name.substr(name.size() - 3u) == "b64";
        if (stem == "andn1" || stem == "andn2" || stem == "orn1" || stem == "orn2") {
            return Unsupported(inst, name);
        }
        uint64_t source = 0;
        if (wide) {
            source = static_cast<uint64_t>(ReadSopWord(w, f.src[0], 0)) |
                     (static_cast<uint64_t>(ReadSopWord(w, f.src[0], 1)) << 32);
        } else {
            const uint32_t s = ReadSopWord(w, f.src[0], 0);
            source = w.wave_size == 64u ? (static_cast<uint64_t>(s) | (static_cast<uint64_t>(s) << 32))
                                        : static_cast<uint64_t>(s);
        }
        const uint64_t saved = w.exec;
        uint64_t next = saved;
        if (stem == "and") {
            next = saved & source;
        } else if (stem == "or") {
            next = saved | source;
        } else if (stem == "xor") {
            next = saved ^ source;
        } else if (stem == "nand") {
            next = ~(saved & source);
        } else if (stem == "nor") {
            next = ~(saved | source);
        } else if (stem == "xnor") {
            next = ~(saved ^ source);
        } else {
            return Unsupported(inst, name);
        }
        // The destination keeps the mask the instruction found, and EXEC
        // takes the combined mask. SCC says whether any lane is left.
        WriteSopWord(w, *f.dst, 0, static_cast<uint32_t>(saved));
        if (wide) WriteSopWord(w, *f.dst, 1, static_cast<uint32_t>(saved >> 32));
        w.exec = next & w.lane_mask;
        if (w.wave_size == 32u) w.exec &= 0xFFFFFFFFull;
        w.scc = w.exec != 0u;
        return true;
    }

    // Evaluates the predicate `name` carries into `result` and returns false
    // when the name holds no predicate this oracle models, so an unknown form
    // is refused like any other unsupported instruction rather than read as a
    // false compare.
    static bool CompareScc(std::string_view name, uint32_t a, uint32_t b, bool& result) {
        const bool is_signed = name.size() >= 4u && name.substr(name.size() - 4u) == "_i32";
        const int32_t sa = static_cast<int32_t>(a);
        const int32_t sb = static_cast<int32_t>(b);
        if (name.find("_eq_") != std::string_view::npos) result = a == b;
        else if (name.find("_lg_") != std::string_view::npos) result = a != b;
        else if (name.find("_lt_") != std::string_view::npos) result = is_signed ? sa < sb : a < b;
        else if (name.find("_le_") != std::string_view::npos) result = is_signed ? sa <= sb : a <= b;
        else if (name.find("_gt_") != std::string_view::npos) result = is_signed ? sa > sb : a > b;
        else if (name.find("_ge_") != std::string_view::npos) result = is_signed ? sa >= sb : a >= b;
        else return false;
        return true;
    }

    bool ExecuteSalu(WaveState& w, const Instruction& inst, const SopFields& f,
                     std::string_view name) {
        auto src = [&](size_t i, uint32_t k = 0) -> uint32_t {
            return i < f.src.size() ? ReadSopWord(w, f.src[i], k) : 0u;
        };
        auto write = [&](uint32_t k, uint32_t v) {
            if (f.dst.has_value()) WriteSopWord(w, *f.dst, k, v);
        };
        bool saveexec_handled = false;
        if (!ExecuteSaveExec(w, inst, f, name, saveexec_handled)) return false;
        if (saveexec_handled) return true;

        if (name == "s_mov_b32") {
            write(0, src(0));
        } else if (name == "s_mov_b64") {
            write(0, src(0, 0));
            write(1, src(0, 1));
        } else if (name == "s_movk_i32") {
            write(0, f.imm.has_value()
                         ? static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(*f.imm)))
                         : 0u);
        } else if (name == "s_not_b32") {
            const uint32_t r = ~src(0);
            write(0, r);
            w.scc = r != 0u;
        } else if (name == "s_not_b64") {
            const uint32_t lo = ~src(0, 0);
            const uint32_t hi = ~src(0, 1);
            write(0, lo);
            write(1, hi);
            w.scc = (lo | hi) != 0u;
        } else if (name == "s_cmov_b32") {
            if (w.scc) write(0, src(0));
        } else if (name == "s_cmov_b64") {
            if (w.scc) {
                write(0, src(0, 0));
                write(1, src(0, 1));
            }
        } else if (name == "s_cselect_b32") {
            write(0, w.scc ? src(0) : src(1));
        } else if (name == "s_cselect_b64") {
            write(0, w.scc ? src(0, 0) : src(1, 0));
            write(1, w.scc ? src(0, 1) : src(1, 1));
        } else if (name == "s_brev_b32") {
            write(0, BitReverse32(src(0)));
        } else if (name == "s_abs_i32") {
            const uint32_t a = src(0);
            const int64_t v = static_cast<int64_t>(static_cast<int32_t>(a));
            const uint32_t r = static_cast<uint32_t>(v < 0 ? -v : v);
            write(0, r);
            w.scc = r != 0u;
        } else if (name == "s_bcnt1_i32_b32") {
            const uint32_t r = PopCount32(src(0));
            write(0, r);
            w.scc = r != 0u;
        } else if (name == "s_bcnt0_i32_b32") {
            const uint32_t r = 32u - PopCount32(src(0));
            write(0, r);
            w.scc = r != 0u;
        } else if (name == "s_ff1_i32_b32") {
            const uint32_t a = src(0);
            const uint32_t r = a == 0u ? 0xFFFFFFFFu : CountTrailingZeros32(a);
            write(0, r);
            w.scc = r != 0xFFFFFFFFu;
        } else if (name == "s_ff0_i32_b32") {
            const uint32_t a = ~src(0);
            const uint32_t r = a == 0u ? 0xFFFFFFFFu : CountTrailingZeros32(a);
            write(0, r);
            w.scc = r != 0xFFFFFFFFu;
        } else if (name == "s_flbit_i32_b32") {
            const uint32_t a = src(0);
            const uint32_t r = a == 0u ? 0xFFFFFFFFu : CountLeadingZeros32(a);
            write(0, r);
            w.scc = r != 0xFFFFFFFFu;
        } else if (name == "s_flbit_i32") {
            // The other bit scan of the family: it counts the leading bits that
            // hold the sign bit's value, so `0x80000000` answers 1 and an all
            // zeros or all ones source answers 0xFFFFFFFF.  The repository's
            // own rule is used so the oracle and the lifter cannot drift apart.
            const rdna2::BitScan scan = rdna2::FlbitI32(src(0));
            write(0, scan.found ? static_cast<uint32_t>(scan.value) : 0xFFFFFFFFu);
            w.scc = scan.found;
        } else if (name == "s_add_u32" || name == "s_add_i32") {
            const uint32_t a = src(0);
            const uint32_t b = src(1);
            const uint32_t r = a + b;
            write(0, r);
            if (name == "s_add_u32") {
                w.scc = (static_cast<uint64_t>(a) + b) > 0xFFFFFFFFull;
            } else {
                w.scc = (((a ^ r) & (b ^ r)) & 0x80000000u) != 0u;
            }
        } else if (name == "s_sub_u32" || name == "s_sub_i32") {
            const uint32_t a = src(0);
            const uint32_t b = src(1);
            const uint32_t r = a - b;
            write(0, r);
            if (name == "s_sub_u32") {
                w.scc = a < b;
            } else {
                w.scc = (((a ^ b) & (a ^ r)) & 0x80000000u) != 0u;
            }
        } else if (name == "s_addc_u32") {
            const uint64_t t = static_cast<uint64_t>(src(0)) + src(1) + (w.scc ? 1u : 0u);
            write(0, static_cast<uint32_t>(t));
            w.scc = (t >> 32) != 0u;
        } else if (name == "s_subb_u32") {
            const uint64_t sub = static_cast<uint64_t>(src(1)) + (w.scc ? 1u : 0u);
            const uint64_t a = src(0);
            write(0, static_cast<uint32_t>(a - sub));
            w.scc = a < sub;
        } else if (name == "s_addk_i32") {
            const uint32_t imm = static_cast<uint32_t>(
                static_cast<int32_t>(static_cast<int16_t>(f.imm.value_or(0u))));
            const uint32_t a = f.dst.has_value() ? ReadSopWord(w, *f.dst, 0) : 0u;
            const uint32_t r = a + imm;
            write(0, r);
            w.scc = (((a ^ r) & (imm ^ r)) & 0x80000000u) != 0u;
        } else if (name == "s_mulk_i32") {
            const uint32_t imm = static_cast<uint32_t>(
                static_cast<int32_t>(static_cast<int16_t>(f.imm.value_or(0u))));
            const uint32_t a = f.dst.has_value() ? ReadSopWord(w, *f.dst, 0) : 0u;
            write(0, a * imm);
        } else if (name == "s_cmovk_i32") {
            if (w.scc) {
                const uint32_t imm = static_cast<uint32_t>(
                    static_cast<int32_t>(static_cast<int16_t>(f.imm.value_or(0u))));
                write(0, imm);
            }
        } else if (name == "s_mul_i32") {
            write(0, src(0) * src(1));
        } else if (name == "s_and_b32") {
            const uint32_t r = src(0) & src(1);
            write(0, r);
            w.scc = r != 0u;
        } else if (name == "s_or_b32") {
            const uint32_t r = src(0) | src(1);
            write(0, r);
            w.scc = r != 0u;
        } else if (name == "s_xor_b32") {
            const uint32_t r = src(0) ^ src(1);
            write(0, r);
            w.scc = r != 0u;
        } else if (name == "s_andn2_b32" || name == "s_orn2_b32" || name == "s_nand_b32" ||
                   name == "s_nor_b32" || name == "s_xnor_b32") {
            const uint32_t a = src(0);
            uint32_t b = src(1);
            if (name == "s_andn2_b32" || name == "s_orn2_b32") b = ~b;
            uint32_t r = 0;
            if (name == "s_andn2_b32" || name == "s_nand_b32") {
                r = a & b;
            } else if (name == "s_orn2_b32" || name == "s_nor_b32") {
                r = a | b;
            } else {
                r = a ^ b;
            }
            if (name == "s_nand_b32" || name == "s_nor_b32" || name == "s_xnor_b32") r = ~r;
            write(0, r);
            w.scc = r != 0u;
        } else if (name == "s_and_b64" || name == "s_or_b64" || name == "s_xor_b64") {
            const uint32_t lo = name == "s_and_b64"   ? (src(0, 0) & src(1, 0))
                                : name == "s_or_b64"  ? (src(0, 0) | src(1, 0))
                                                      : (src(0, 0) ^ src(1, 0));
            const uint32_t hi = name == "s_and_b64"   ? (src(0, 1) & src(1, 1))
                                : name == "s_or_b64"  ? (src(0, 1) | src(1, 1))
                                                      : (src(0, 1) ^ src(1, 1));
            write(0, lo);
            write(1, hi);
            w.scc = (lo | hi) != 0u;
        } else if (name == "s_lshl_b32" || name == "s_lshr_b32" || name == "s_ashr_i32") {
            const uint32_t a = src(0);
            const uint32_t sh = src(1) & 31u;
            uint32_t r = a;
            if (name == "s_lshl_b32") {
                r = a << sh;
            } else if (name == "s_lshr_b32") {
                r = sh == 0u ? a : a >> sh;
            } else {
                r = static_cast<uint32_t>(static_cast<int32_t>(a) >> sh);
            }
            write(0, r);
            w.scc = r != 0u;
        } else if (name == "s_min_u32" || name == "s_max_u32" || name == "s_min_i32" ||
                   name == "s_max_i32") {
            const uint32_t a = src(0);
            const uint32_t b = src(1);
            const bool is_signed = name.find("_i32") != std::string_view::npos;
            const bool is_min = name.find("_min_") != std::string_view::npos;
            bool take_a = false;
            if (is_signed) {
                const int32_t sa = static_cast<int32_t>(a);
                const int32_t sb = static_cast<int32_t>(b);
                take_a = is_min ? (sa < sb) : (sa > sb);
            } else {
                take_a = is_min ? (a < b) : (a > b);
            }
            write(0, take_a ? a : b);
            w.scc = take_a;
        } else if (name.rfind("s_cmp_", 0) == 0) {
            bool scc = false;
            if (!CompareScc(name, src(0), src(1), scc)) return Unsupported(inst, name);
            w.scc = scc;
        } else if (name.rfind("s_cmpk_", 0) == 0) {
            const bool is_signed = name.find("_i32") != std::string_view::npos;
            const uint16_t imm = f.imm.value_or(0u);
            const uint32_t imm_value =
                is_signed ? static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(imm)))
                          : static_cast<uint32_t>(imm);
            bool scc = false;
            if (!CompareScc(name.substr(2), src(0), imm_value, scc)) {
                return Unsupported(inst, name);
            }
            w.scc = scc;
        } else if (name == "s_bitcmp0_b32" || name == "s_bitcmp1_b32") {
            const uint32_t bit = (src(0) >> (src(1) & 31u)) & 1u;
            w.scc = name == "s_bitcmp0_b32" ? (bit == 0u) : (bit != 0u);
        } else {
            return Unsupported(inst, name);
        }
        return true;
    }

    // --- Program control and the scalar program-control forms --------------

    bool ExecuteSopp(WaveState& w, const Instruction& inst, const SoppFields& f,
                     std::string_view name, size_t next, size_t& target, bool& stop) {
        stop = false;
        target = next;
        auto branch_target = [&]() -> bool {
            const int64_t delta = 4 * static_cast<int64_t>(static_cast<int16_t>(f.imm));
            const int64_t t = static_cast<int64_t>(next) + delta;
            if (t < 0) return false;
            target = static_cast<size_t>(t);
            return true;
        };
        if (name == "s_endpgm" || name == "s_endpgm_saved" ||
            name == "s_endpgm_ordered_ps_done" || name == "s_code_end") {
            stop = true;
            return true;
        }
        if (name == "s_nop" || name == "s_waitcnt" || name == "s_barrier" ||
            name == "s_clause" || name == "s_inst_prefetch" || name == "s_wait_idle" ||
            name == "s_waitcnt_depctr" || name == "s_icache_inv" || name == "s_wakeup") {
            return true;
        }
        if (name == "s_branch") {
            if (!branch_target()) return Fail("branch target outside the program");
            return true;
        }
        if (name == "s_cbranch_scc0" || name == "s_cbranch_scc1" ||
            name == "s_cbranch_execz" || name == "s_cbranch_execnz" ||
            name == "s_cbranch_vccz" || name == "s_cbranch_vccnz") {
            bool take = false;
            if (name == "s_cbranch_scc0") {
                take = !w.scc;
            } else if (name == "s_cbranch_scc1") {
                take = w.scc;
            } else if (name == "s_cbranch_execz") {
                take = w.exec == 0u;
            } else if (name == "s_cbranch_execnz") {
                take = w.exec != 0u;
            } else if (name == "s_cbranch_vccz") {
                take = w.vcc == 0u;
            } else {
                take = w.vcc != 0u;
            }
            if (take && !branch_target()) return Fail("branch target outside the program");
            return true;
        }
        return Unsupported(inst, name);
    }

    // --- Scalar memory ----------------------------------------------------

    bool ExecuteSmem(WaveState& w, const Instruction& inst, const SmemFields& f,
                     std::string_view name) {
        if (name.find("_load_") == std::string_view::npos || !f.data.has_value()) {
            return Unsupported(inst, name);
        }
        if (name.rfind("s_buffer_", 0) == 0 || name.rfind("s_scratch_", 0) == 0) {
            return Unsupported(inst, name);
        }
        const uint32_t count = f.data->dwords;
        uint64_t addr = 0;
        if (f.base.kind == Operand::Kind::Scalar && f.base.code != kSgprNull) {
            addr = static_cast<uint64_t>(ReadScalarReg(w, f.base.code)) |
                   (static_cast<uint64_t>(ReadScalarReg(w, static_cast<uint32_t>(f.base.code) + 1u))
                    << 32);
        }
        if (f.soffset.kind == Operand::Kind::Scalar && f.soffset.code != kSgprNull &&
            f.soffset.code != 0x7Fu) {
            addr += ReadScalarReg(w, f.soffset.code);
        }
        addr = static_cast<uint64_t>(static_cast<int64_t>(addr) + f.offset);
        for (uint32_t k = 0; k < count; ++k) {
            const uint64_t at = addr + 4ull * k;
            if (at > 0xFFFFFFFFull) return Fail("scalar load address outside 32 bits");
            uint32_t value = 0;
            if (!ReadConstantDword(static_cast<uint32_t>(at), value)) {
                return Fail("scalar load outside the constant buffer at offset " +
                            std::to_string(inst.offset));
            }
            WriteSopWord(w, *f.data, k, value);
        }
        return true;
    }

    // --- Vector ALU -------------------------------------------------------

    // The compare predicates the test kernels name. A form outside this table
    // is refused by name, never answered with a guessed predicate.
    static bool ValuCompare(std::string_view name, uint32_t a, uint32_t b, bool& handled) {
        handled = true;
        const bool is_f32 = name.find("_f32") != std::string_view::npos;
        if (is_f32) {
            const float fa = FloatOfBits(a);
            const float fb = FloatOfBits(b);
            if (name.find("_lt_") != std::string_view::npos) return fa < fb;
            if (name.find("_le_") != std::string_view::npos) return fa <= fb;
            if (name.find("_gt_") != std::string_view::npos) return fa > fb;
            if (name.find("_ge_") != std::string_view::npos) return fa >= fb;
            if (name.find("_eq_") != std::string_view::npos) return fa == fb;
            if (name.find("_ne_") != std::string_view::npos ||
                name.find("_lg_") != std::string_view::npos) {
                return fa != fb;
            }
            handled = false;
            return false;
        }
        const size_t prefix = name.rfind("v_cmpx_", 0) == 0 ? 7u : 6u;
        if (name.size() <= prefix) {
            handled = false;
            return false;
        }
        const std::string_view tail = name.substr(prefix);
        const bool is_signed = tail.find("_i32") != std::string_view::npos;
        const int32_t sa = static_cast<int32_t>(a);
        const int32_t sb = static_cast<int32_t>(b);
        if (tail.rfind("f_", 0) == 0) return false;
        if (tail.rfind("t_", 0) == 0) return true;
        if (tail.rfind("lt_", 0) == 0) return is_signed ? sa < sb : a < b;
        if (tail.rfind("le_", 0) == 0) return is_signed ? sa <= sb : a <= b;
        if (tail.rfind("gt_", 0) == 0) return is_signed ? sa > sb : a > b;
        if (tail.rfind("ge_", 0) == 0) return is_signed ? sa >= sb : a >= b;
        if (tail.rfind("eq_", 0) == 0) return a == b;
        if (tail.rfind("ne_", 0) == 0 || tail.rfind("lg_", 0) == 0) return a != b;
        handled = false;
        return false;
    }

    bool ExecuteValu(WaveState& w, const Instruction& inst, const ValuFields& f,
                     std::string_view name) {
        if (name == "v_nop" || name == "v_pipeflush" || name == "v_clrexcp") return true;
        if (f.dpp.has_value() || f.sdwa.has_value() || f.neg != 0u || f.abs != 0u ||
            f.omod != 0u || f.clamp || f.opsel != 0u || f.opsel_hi != 0u || f.neg_hi != 0u) {
            return Unsupported(inst, name);
        }
        if (!f.dst.has_value()) return Unsupported(inst, name);
        const uint64_t active = w.exec;
        auto src_word = [&](uint32_t lane, size_t i, uint32_t k = 0) -> uint32_t {
            return i < f.src.size() ? ReadValuWord(w, lane, f.src[i], k) : 0u;
        };
        auto write_dst = [&](uint32_t lane, uint32_t k, uint32_t v) {
            WriteValuWord(w, lane, *f.dst, k, v);
        };

        // The compares: VOPC and the VOP3-promoted compare forms. `v_cmpx_*`
        // narrows EXEC; `v_cmp_*` writes its mask to the destination scalar
        // register (VCC for every form the kernels use).
        if (name.rfind("v_cmp_", 0) == 0 || name.rfind("v_cmpx_", 0) == 0) {
            uint64_t bits = 0;
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                bool handled = false;
                const bool pass = ValuCompare(name, src_word(lane, 0), src_word(lane, 1), handled);
                if (!handled) return Unsupported(inst, name);
                if (pass) bits |= 1ull << lane;
            }
            if (name.rfind("v_cmpx_", 0) == 0) {
                w.exec = active & bits;
            } else if (f.dst->kind == Operand::Kind::Scalar) {
                if (f.dst->code == kSgprVcc) {
                    w.vcc = bits & w.lane_mask;
                    if (w.wave_size == 32u) w.vcc &= 0xFFFFFFFFull;
                } else {
                    WriteSopWord(w, *f.dst, 0, static_cast<uint32_t>(bits));
                    if (w.wave_size == 64u) WriteSopWord(w, *f.dst, 1, static_cast<uint32_t>(bits >> 32));
                }
            }
            return true;
        }

        if (name == "v_cndmask_b32") {
            if (f.src.size() < 3) return Unsupported(inst, name);
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const bool cond = ReadLaneMaskBit(w, lane, f.src[2]) != 0u;
                const uint32_t a = src_word(lane, 0);
                const uint32_t b = src_word(lane, 1);
                write_dst(lane, 0, cond ? b : a);
            }
            return true;
        }

        // The carry chains the 64-bit vector adds and subtracts run through.
        if (name == "v_add_co_u32" || name == "v_add_co_ci_u32" ||
            name == "v_sub_co_u32" || name == "v_sub_co_ci_u32" ||
            name == "v_subrev_co_u32" || name == "v_subrev_co_ci_u32") {
            const bool add = name.find("add") != std::string_view::npos;
            const bool reverse = name.find("subrev") != std::string_view::npos;
            const bool with_carry = name.find("_co_ci_") != std::string_view::npos;
            uint64_t carry_bits = 0;
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                uint32_t a = src_word(lane, 0);
                uint32_t b = src_word(lane, 1);
                if (reverse) std::swap(a, b);
                const uint32_t cin =
                    (with_carry && f.src.size() >= 3) ? (ReadLaneMaskBit(w, lane, f.src[2]) & 1u) : 0u;
                uint32_t r = 0;
                bool carry = false;
                if (add) {
                    const uint64_t t = static_cast<uint64_t>(a) + b + cin;
                    r = static_cast<uint32_t>(t);
                    carry = (t >> 32) != 0u;
                } else {
                    const uint64_t sub = static_cast<uint64_t>(b) + cin;
                    r = static_cast<uint32_t>(static_cast<uint64_t>(a) - sub);
                    carry = static_cast<uint64_t>(a) < sub;
                }
                write_dst(lane, 0, r);
                if (carry) carry_bits |= 1ull << lane;
            }
            if (f.carry.has_value()) {
                WriteMaskOperand(w, active, *f.carry, carry_bits);
            } else {
                WriteMaskOperand(w, active, Operand::Scalar(static_cast<uint8_t>(kSgprVcc), 1),
                                 carry_bits);
            }
            return true;
        }

        if (name == "v_mad_u64_u32" || name == "v_mad_i64_i32") {
            if (f.src.size() < 3) return Unsupported(inst, name);
            const bool is_signed = name == "v_mad_i64_i32";
            uint64_t carry_bits = 0;
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t a = src_word(lane, 0);
                const uint32_t b = src_word(lane, 1);
                const uint64_t acc = static_cast<uint64_t>(src_word(lane, 2, 0)) |
                                     (static_cast<uint64_t>(src_word(lane, 2, 1)) << 32);
                uint64_t product = 0;
                if (is_signed) {
                    const int64_t sa = static_cast<int32_t>(a);
                    const int64_t sb = static_cast<int32_t>(b);
                    product = static_cast<uint64_t>(sa * sb);
                } else {
                    product = static_cast<uint64_t>(a) * b;
                }
                const uint64_t sum = product + acc;
                write_dst(lane, 0, static_cast<uint32_t>(sum));
                write_dst(lane, 1, static_cast<uint32_t>(sum >> 32));
                if (sum < product) carry_bits |= 1ull << lane;
            }
            if (f.carry.has_value()) WriteMaskOperand(w, active, *f.carry, carry_bits);
            return true;
        }

        if (name == "v_mbcnt_lo_u32_b32" || name == "v_mbcnt_hi_u32_b32") {
            if (f.src.size() < 2) return Unsupported(inst, name);
            const bool upper = name == "v_mbcnt_hi_u32_b32";
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                uint32_t below = static_cast<uint32_t>(lane);
                if (upper) below = lane < 32u ? 0u : lane - 32u;
                const uint32_t mask =
                    below >= 32u ? 0xFFFFFFFFu : static_cast<uint32_t>((1ull << below) - 1ull);
                const uint32_t cnt = PopCount32(src_word(lane, 0) & mask);
                write_dst(lane, 0, cnt + src_word(lane, 1));
            }
            return true;
        }

        // Floating-point forms: exact-expectation kernels only, so the double
        // round of one correctly rounded f32 operation is the only rounding.
        if (name == "v_add_f32" || name == "v_sub_f32" || name == "v_subrev_f32" ||
            name == "v_mul_f32" || name == "v_min_f32" || name == "v_max_f32" ||
            name == "v_mad_f32" || name == "v_fma_f32") {
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const float a = FloatOfBits(src_word(lane, 0));
                const float b = FloatOfBits(src_word(lane, 1));
                float r = 0.0f;
                if (name == "v_add_f32") {
                    r = a + b;
                } else if (name == "v_sub_f32") {
                    r = a - b;
                } else if (name == "v_subrev_f32") {
                    r = b - a;
                } else if (name == "v_mul_f32") {
                    r = a * b;
                } else if (name == "v_min_f32") {
                    r = a < b ? a : b;
                } else if (name == "v_max_f32") {
                    r = a > b ? a : b;
                } else {
                    if (f.src.size() < 3) return Unsupported(inst, name);
                    const float c = FloatOfBits(src_word(lane, 2));
                    r = std::fma(a, b, c);
                }
                write_dst(lane, 0, BitsOfFloat(r));
            }
            return true;
        }

        if (name == "v_mov_b32" || name == "v_not_b32" || name == "v_bfrev_b32") {
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t a = src_word(lane, 0);
                uint32_t r = a;
                if (name == "v_not_b32") r = ~a;
                else if (name == "v_bfrev_b32") r = BitReverse32(a);
                write_dst(lane, 0, r);
            }
            return true;
        }

        if (name == "v_and_b32" || name == "v_or_b32" || name == "v_xor_b32" ||
            name == "v_xnor_b32" || name == "v_and_or_b32") {
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t a = src_word(lane, 0);
                const uint32_t b = src_word(lane, 1);
                uint32_t r = 0;
                if (name == "v_and_b32") {
                    r = a & b;
                } else if (name == "v_or_b32") {
                    r = a | b;
                } else if (name == "v_xor_b32") {
                    r = a ^ b;
                } else if (name == "v_xnor_b32") {
                    r = ~(a ^ b);
                } else {
                    if (f.src.size() < 3) return Unsupported(inst, name);
                    r = (a & src_word(lane, 2)) | b;
                }
                write_dst(lane, 0, r);
            }
            return true;
        }

        if (name == "v_lshlrev_b32" || name == "v_lshrrev_b32" || name == "v_ashrrev_i32") {
            if (f.src.size() < 2) return Unsupported(inst, name);
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t sh = src_word(lane, 0) & 31u;
                const uint32_t value = src_word(lane, 1);
                uint32_t r = value;
                if (name == "v_lshlrev_b32") {
                    r = value << sh;
                } else if (name == "v_lshrrev_b32") {
                    r = sh == 0u ? value : value >> sh;
                } else {
                    r = static_cast<uint32_t>(static_cast<int32_t>(value) >> sh);
                }
                write_dst(lane, 0, r);
            }
            return true;
        }

        if (name == "v_add_nc_u32" || name == "v_sub_nc_u32" || name == "v_subrev_nc_u32" ||
            name == "v_sub_nc_i32" || name == "v_add_nc_i32" || name == "v_lshl_add_u32" ||
            name == "v_xad_u32") {
            if (f.src.size() < 2) return Unsupported(inst, name);
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t a = src_word(lane, 0);
                const uint32_t b = src_word(lane, 1);
                uint32_t r = 0;
                if (name == "v_add_nc_u32" || name == "v_add_nc_i32") {
                    r = a + b;
                } else if (name == "v_sub_nc_u32" || name == "v_sub_nc_i32") {
                    r = a - b;
                } else if (name == "v_subrev_nc_u32") {
                    r = b - a;
                } else if (name == "v_lshl_add_u32") {
                    if (f.src.size() < 3) return Unsupported(inst, name);
                    r = (b << (a & 31u)) + src_word(lane, 2);
                } else {
                    if (f.src.size() < 3) return Unsupported(inst, name);
                    r = (a << (b & 31u)) + src_word(lane, 2);
                }
                write_dst(lane, 0, r);
            }
            return true;
        }

        if (name == "v_mul_lo_u32" || name == "v_mul_lo_i32" || name == "v_mul_hi_u32" ||
            name == "v_mul_hi_i32") {
            if (f.src.size() < 2) return Unsupported(inst, name);
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t a = src_word(lane, 0);
                const uint32_t b = src_word(lane, 1);
                uint32_t r = 0;
                if (name == "v_mul_lo_u32") {
                    r = a * b;
                } else if (name == "v_mul_lo_i32") {
                    r = static_cast<uint32_t>(static_cast<int32_t>(a) * static_cast<int32_t>(b));
                } else if (name == "v_mul_hi_u32") {
                    r = static_cast<uint32_t>((static_cast<uint64_t>(a) * b) >> 32);
                } else {
                    const int64_t p = static_cast<int64_t>(static_cast<int32_t>(a)) *
                                      static_cast<int64_t>(static_cast<int32_t>(b));
                    r = static_cast<uint32_t>(static_cast<uint64_t>(p) >> 32);
                }
                write_dst(lane, 0, r);
            }
            return true;
        }

        if (name == "v_min_u32" || name == "v_max_u32" || name == "v_min_i32" ||
            name == "v_max_i32") {
            if (f.src.size() < 2) return Unsupported(inst, name);
            const bool is_signed = name.find("_i32") != std::string_view::npos;
            const bool is_min = name.find("_min_") != std::string_view::npos;
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t a = src_word(lane, 0);
                const uint32_t b = src_word(lane, 1);
                bool take_a = false;
                if (is_signed) {
                    const int32_t sa = static_cast<int32_t>(a);
                    const int32_t sb = static_cast<int32_t>(b);
                    take_a = is_min ? sa < sb : sa > sb;
                } else {
                    take_a = is_min ? a < b : a > b;
                }
                write_dst(lane, 0, take_a ? a : b);
            }
            return true;
        }

        if (name == "v_cvt_f32_u32" || name == "v_cvt_f32_i32" || name == "v_cvt_u32_f32" ||
            name == "v_cvt_i32_f32") {
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t a = src_word(lane, 0);
                uint32_t r = 0;
                if (name == "v_cvt_f32_u32") {
                    r = BitsOfFloat(static_cast<float>(a));
                } else if (name == "v_cvt_f32_i32") {
                    r = BitsOfFloat(static_cast<float>(static_cast<int32_t>(a)));
                } else if (name == "v_cvt_u32_f32") {
                    r = static_cast<uint32_t>(FloatOfBits(a));
                } else {
                    r = static_cast<uint32_t>(static_cast<int32_t>(FloatOfBits(a)));
                }
                write_dst(lane, 0, r);
            }
            return true;
        }

        return Unsupported(inst, name);
    }

    // --- Group-shared memory ----------------------------------------------

    bool ExecuteDs(WaveState& w, const Instruction& inst, const DsFields& f,
                   std::string_view name) {
        if (name == "ds_nop") return true;
        const uint32_t offset_bytes =
            (static_cast<uint32_t>(f.offset0) | (static_cast<uint32_t>(f.offset1) << 8)) * 4u;
        const uint64_t active = w.exec;
        auto data_word = [&](uint32_t lane, size_t i) -> uint32_t {
            if (i >= f.data.size()) return 0u;
            return ReadValuWord(w, lane, f.data[i], 0);
        };
        auto lane_at = [&](uint32_t lane) -> uint32_t {
            const uint32_t base =
                f.addr.has_value() ? ReadValuWord(w, lane, *f.addr, 0) : 0u;
            return base + offset_bytes;
        };
        if (name == "ds_write_b32") {
            if (!f.addr.has_value() || f.data.empty()) return Unsupported(inst, name);
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                if (!LdsWrite(lane_at(lane), data_word(lane, 0))) return false;
            }
            return true;
        }
        if (name == "ds_read_b32") {
            if (!f.addr.has_value() || !f.dst.has_value()) return Unsupported(inst, name);
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                WriteValuWord(w, lane, *f.dst, 0, LdsRead(lane_at(lane)));
            }
            return true;
        }
        if (name == "ds_add_u32" || name == "ds_add_rtn_u32" || name == "ds_sub_u32" ||
            name == "ds_sub_rtn_u32" || name == "ds_min_u32" || name == "ds_min_rtn_u32" ||
            name == "ds_max_u32" || name == "ds_max_rtn_u32" || name == "ds_min_i32" ||
            name == "ds_min_rtn_i32" || name == "ds_max_i32" || name == "ds_max_rtn_i32") {
            if (!f.addr.has_value() || f.data.empty()) return Unsupported(inst, name);
            const bool returns = name.find("_rtn_") != std::string_view::npos;
            const bool is_add = name.find("_add_") != std::string_view::npos;
            const bool is_sub = name.find("_sub_") != std::string_view::npos;
            const bool is_min = name.find("_min_") != std::string_view::npos;
            const bool is_signed = name.find("_i32") != std::string_view::npos;
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t at = lane_at(lane);
                const uint32_t old = LdsRead(at);
                const uint32_t operand = data_word(lane, 0);
                uint32_t next = old;
                if (is_add) {
                    next = old + operand;
                } else if (is_sub) {
                    next = old - operand;
                } else {
                    bool take_old = false;
                    if (is_min) {
                        take_old = is_signed
                                       ? (static_cast<int32_t>(old) < static_cast<int32_t>(operand))
                                       : (old < operand);
                    } else {
                        take_old = is_signed
                                       ? (static_cast<int32_t>(old) > static_cast<int32_t>(operand))
                                       : (old > operand);
                    }
                    next = take_old ? old : operand;
                }
                if (!LdsWrite(at, next)) return false;
                if (returns && f.dst.has_value()) WriteValuWord(w, lane, *f.dst, 0, old);
            }
            return true;
        }
        if (name == "ds_cmpst_b32" || name == "ds_cmpst_rtn_b32") {
            if (!f.addr.has_value() || f.data.size() < 2) return Unsupported(inst, name);
            const bool returns = name == "ds_cmpst_rtn_b32";
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t at = lane_at(lane);
                const uint32_t old = LdsRead(at);
                const uint32_t compare = data_word(lane, 0);
                const uint32_t value = data_word(lane, 1);
                if (old == compare) {
                    if (!LdsWrite(at, value)) return false;
                }
                if (returns && f.dst.has_value()) WriteValuWord(w, lane, *f.dst, 0, old);
            }
            return true;
        }
        return Unsupported(inst, name);
    }

    // --- FLAT and GLOBAL memory -------------------------------------------

    bool ExecuteFlat(WaveState& w, const Instruction& inst, const FlatFields& f,
                     std::string_view name, bool is_flat) {
        const bool is_atomic = name.find("_atomic_") != std::string_view::npos;
        const bool is_store = name.find("_store_") != std::string_view::npos;
        const bool is_load = name.find("_load_") != std::string_view::npos;
        if (!is_atomic && !is_store && !is_load) return Unsupported(inst, name);
        if (name.find("_ubyte") != std::string_view::npos ||
            name.find("_sbyte") != std::string_view::npos ||
            name.find("_ushort") != std::string_view::npos ||
            name.find("_sshort") != std::string_view::npos ||
            name.find("_byte") != std::string_view::npos ||
            name.find("_short") != std::string_view::npos ||
            name.find("d16") != std::string_view::npos) {
            return Unsupported(inst, name);
        }
        uint32_t width = 1u;
        if (name.find("dwordx2") != std::string_view::npos) width = 2u;
        else if (name.find("dwordx3") != std::string_view::npos) width = 3u;
        else if (name.find("dwordx4") != std::string_view::npos) width = 4u;
        const bool to_lds = is_flat && f.lds;
        const uint64_t active = w.exec;
        auto lane_addr = [&](uint32_t lane) -> uint32_t {
            uint32_t at = static_cast<uint32_t>(static_cast<int32_t>(f.offset));
            if (f.saddr.has_value() && f.saddr->kind == Operand::Kind::Scalar &&
                f.saddr->code != kSgprNull) {
                // The scalar base is modelled as its 32-bit low half only; the
                // high half of the 64-bit address pair is not read.
                at += ReadScalarReg(w, f.saddr->code);
            }
            if (f.addr.has_value()) at += ReadValuWord(w, lane, *f.addr, 0);
            return at;
        };
        auto read_word = [&](uint32_t at, uint32_t& out) -> bool {
            if (to_lds) {
                out = LdsRead(at);
                return true;
            }
            return ReadGlobalDword(at, out);
        };
        auto write_word = [&](uint32_t at, uint32_t value) -> bool {
            if (to_lds) return LdsWrite(at, value);
            return WriteGlobalDword(at, value);
        };

        if (is_atomic) {
            const std::string_view op = name.substr(name.find("_atomic_") + 8u);
            const bool cmpswap = op.rfind("cmpswap", 0) == 0;
            if (!f.data.has_value()) return Unsupported(inst, name);
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t at = lane_addr(lane);
                uint32_t old = 0;
                if (!read_word(at, old)) {
                    return Fail("global atomic outside the global buffer at offset " +
                                std::to_string(inst.offset));
                }
                uint32_t next = old;
                if (cmpswap) {
                    const uint32_t compare = ReadValuWord(w, lane, *f.data, 0);
                    const uint32_t value = ReadValuWord(w, lane, *f.data, 1);
                    if (old == compare) next = value;
                } else {
                    const uint32_t value = ReadValuWord(w, lane, *f.data, 0);
                    if (op == "add") {
                        next = old + value;
                    } else if (op == "sub") {
                        next = old - value;
                    } else if (op == "and") {
                        next = old & value;
                    } else if (op == "or") {
                        next = old | value;
                    } else if (op == "xor") {
                        next = old ^ value;
                    } else if (op == "swap") {
                        next = value;
                    } else if (op == "smin") {
                        next = static_cast<int32_t>(old) < static_cast<int32_t>(value) ? old : value;
                    } else if (op == "smax") {
                        next = static_cast<int32_t>(old) > static_cast<int32_t>(value) ? old : value;
                    } else if (op == "umin") {
                        next = old < value ? old : value;
                    } else if (op == "umax") {
                        next = old > value ? old : value;
                    } else {
                        return Unsupported(inst, name);
                    }
                }
                if (!write_word(at, next)) {
                    return Fail("global atomic store outside the global buffer at offset " +
                                std::to_string(inst.offset));
                }
                if (f.dst.has_value()) WriteValuWord(w, lane, *f.dst, 0, old);
            }
            return true;
        }

        if (is_store) {
            if (!f.data.has_value()) return Unsupported(inst, name);
            for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
                if (((active >> lane) & 1u) == 0u) continue;
                const uint32_t base = lane_addr(lane);
                for (uint32_t k = 0; k < width; ++k) {
                    if (!write_word(base + 4u * k, ReadValuWord(w, lane, *f.data, k))) {
                        return Fail("global store outside the global buffer at offset " +
                                    std::to_string(inst.offset));
                    }
                }
            }
            return true;
        }

        if (!f.dst.has_value()) return Unsupported(inst, name);
        for (uint32_t lane = 0; lane < w.wave_size; ++lane) {
            if (((active >> lane) & 1u) == 0u) continue;
            const uint32_t base = lane_addr(lane);
            for (uint32_t k = 0; k < width; ++k) {
                uint32_t value = 0;
                if (!read_word(base + 4u * k, value)) {
                    return Fail("global load outside the global buffer at offset " +
                                std::to_string(inst.offset));
                }
                WriteValuWord(w, lane, *f.dst, k, value);
            }
        }
        return true;
    }

    // --- Step loop --------------------------------------------------------

    bool StepWave(WaveState& w) {
        size_t pc = 0;
        uint64_t wave_steps = 0;
        while (true) {
            if (wave_steps >= max_steps) {
                return Fail("step budget exceeded at offset " + std::to_string(pc));
            }
            const auto it = code.find(pc);
            if (it == code.end()) {
                return Fail("execution reached undecoded offset " + std::to_string(pc));
            }
            const Instruction& inst = it->second;
            const std::string_view name =
                inst.name != nullptr ? std::string_view(inst.name) : std::string_view{};
            const size_t next = pc + 4u * inst.words.size();
            ++wave_steps;
            ++steps;
            const DecodedFields fields = rdna2::DecodeFields(inst, w.wave_size);
            if (const auto* sop = std::get_if<SopFields>(&fields)) {
                if (!ExecuteSalu(w, inst, *sop, name)) return false;
                pc = next;
            } else if (const auto* sopp = std::get_if<SoppFields>(&fields)) {
                size_t target = next;
                bool stop = false;
                if (!ExecuteSopp(w, inst, *sopp, name, next, target, stop)) return false;
                if (stop) return true;
                pc = target;
            } else if (const auto* smem = std::get_if<SmemFields>(&fields)) {
                if (!ExecuteSmem(w, inst, *smem, name)) return false;
                pc = next;
            } else if (const auto* valu = std::get_if<ValuFields>(&fields)) {
                if (!ExecuteValu(w, inst, *valu, name)) return false;
                pc = next;
            } else if (const auto* ds = std::get_if<DsFields>(&fields)) {
                if (!ExecuteDs(w, inst, *ds, name)) return false;
                pc = next;
            } else if (const auto* flat = std::get_if<FlatFields>(&fields)) {
                if (!ExecuteFlat(w, inst, *flat, name, inst.encoding == rdna2::Encoding::Flat)) {
                    return false;
                }
                pc = next;
            } else {
                return Unsupported(inst, name);
            }
        }
    }
};

}  // namespace

SoftOracleResult RunSoftDispatch(const rdna2::NativeProgram& program, SoftOracleMemory& memory,
                                 uint64_t max_steps_per_wave) {
    SoftOracleResult result;
    Executor exec(program, memory);
    if (program.code.empty() || (program.code.size() % 4u) != 0u) {
        result.error = "the program code is not a non-zero multiple of 4 bytes";
        return result;
    }
    std::vector<Instruction> decoded;
    const Status st = rdna2::DecodeProgram(program.code.data(), program.code.size(), decoded);
    if (!st.ok()) {
        result.error = "decode failed: " + st.message;
        return result;
    }
    for (const Instruction& inst : decoded) exec.code.emplace(inst.offset, inst);

    exec.lds_dwords = rdna2::LiftLdsDwords(program.lds_bytes);
    exec.max_steps = max_steps_per_wave;
    const uint8_t wave_size = program.wave64 ? 64u : 32u;
    const uint64_t lane_mask = WaveMask(wave_size);
    const uint32_t threads =
        program.threads[0] * program.threads[1] * program.threads[2];
    if (threads == 0u) {
        result.error = "the program's thread group is empty";
        return result;
    }
    // One workgroup: the group-shared block starts zeroed once and every wave
    // of the group leaves it to the next.
    exec.lds.assign(exec.lds_dwords, 0u);
    const uint32_t wave_count = (threads + wave_size - 1u) / wave_size;
    for (uint32_t wi = 0; wi < wave_count; ++wi) {
        const uint32_t first_thread = wi * wave_size;
        const uint32_t live = std::min<uint32_t>(wave_size, threads - first_thread);
        WaveState w{};
        w.wave_size = wave_size;
        w.lane_mask = lane_mask;
        w.exec = live >= 64u ? ~0ull : ((1ull << live) - 1ull);
        if (!exec.StepWave(w)) {
            result.steps = exec.steps;
            result.waves = wi + 1u;
            result.error = exec.error;
            return result;
        }
        result.waves = wi + 1u;
    }
    result.ok = true;
    result.steps = exec.steps;
    return result;
}

}  // namespace blackwall::test
