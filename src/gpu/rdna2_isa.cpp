// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_isa.h"
#include "rdna2_opcodes.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <string_view>

namespace blackwall::rdna2 {

namespace {

const char* BinarySearchOpcode(const OpcodeEntry* table, size_t count, uint16_t op) {
    size_t lo = 0;
    size_t hi = count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (table[mid].opcode < op) {
            lo = mid + 1;
        } else if (table[mid].opcode > op) {
            hi = mid;
        } else {
            return table[mid].name;
        }
    }
    return nullptr;
}

bool IsVop2MkAk(const char* n) {
    if (!n) return false;
    const std::string_view sv(n);
    return sv == "v_madmk_f32" || sv == "v_madak_f32" || sv == "v_fmamk_f32" || sv == "v_fmaak_f32" ||
           sv == "v_madmk_f16" || sv == "v_madak_f16" || sv == "v_fmamk_f16" || sv == "v_fmaak_f16";
}

bool HasLiteralSrc(uint32_t s) { return s == 0xFFu; }
bool HasVopExtra(uint32_t src0) {
    return src0 == 0xFFu || src0 == 0xF9u || src0 == 0xFAu || src0 == 0xE9u || src0 == 0xEAu;
}

Status DecodeOne(const uint8_t* code, size_t size, size_t offset, Instruction& out) {
    auto read_word = [&](size_t idx, uint32_t& val) -> bool {
        const size_t pos = offset + 4u * idx;
        if (pos + 4u > size) return false;
        std::memcpy(&val, code + pos, 4u);
        return true;
    };

    uint32_t w = 0;
    if (!read_word(0, w)) {
        return Status::Error(StatusCode::ShaderError, "GFX10 instruction runs past end of code");
    }

    Encoding enc = Encoding::Sop1;
    uint16_t op = 0;
    size_t len = 1;

    if ((w >> 31) == 0u) {
        const uint32_t src0 = w & 0x1FFu;
        const size_t extra = HasVopExtra(src0) ? 1u : 0u;
        const uint32_t top7 = w >> 25;
        if (top7 == 0x3Fu) {
            enc = Encoding::Vop1;
            op = static_cast<uint16_t>((w >> 9) & 0xFFu);
            len = 1u + extra;
        } else if (top7 == 0x3Eu) {
            enc = Encoding::Vopc;
            op = static_cast<uint16_t>((w >> 17) & 0xFFu);
            len = 1u + extra;
        } else {
            enc = Encoding::Vop2;
            op = static_cast<uint16_t>(top7);
            const size_t mk_ak = IsVop2MkAk(LookupOpcodeName(Encoding::Vop2, op)) ? 1u : 0u;
            len = 1u + std::max(extra, mk_ak);
        }
    } else if ((w >> 30) == 0b10u) {
        const uint32_t top9 = w >> 23;
        if (top9 == 0x17Du) {
            enc = Encoding::Sop1;
            op = static_cast<uint16_t>((w >> 8) & 0xFFu);
            len = 1u + (HasLiteralSrc(w & 0xFFu) ? 1u : 0u);
        } else if (top9 == 0x17Eu) {
            enc = Encoding::Sopc;
            op = static_cast<uint16_t>((w >> 16) & 0x7Fu);
            len = 1u + ((HasLiteralSrc(w & 0xFFu) || HasLiteralSrc((w >> 8) & 0xFFu)) ? 1u : 0u);
        } else if (top9 == 0x17Fu) {
            enc = Encoding::Sopp;
            op = static_cast<uint16_t>((w >> 16) & 0x7Fu);
            len = 1u;
        } else if ((w >> 28) == 0b1011u) {
            enc = Encoding::Sopk;
            op = static_cast<uint16_t>((w >> 23) & 0x1Fu);
            const char* n = LookupOpcodeName(Encoding::Sopk, op);
            len = 1u + ((n && std::string_view(n) == "s_setreg_imm32_b32") ? 1u : 0u);
        } else {
            enc = Encoding::Sop2;
            op = static_cast<uint16_t>((w >> 23) & 0x7Fu);
            len = 1u + ((HasLiteralSrc(w & 0xFFu) || HasLiteralSrc((w >> 8) & 0xFFu)) ? 1u : 0u);
        }
    } else {
        auto vop3_len = [](uint32_t w1) -> size_t {
            const bool lit = ((w1 & 0x1FFu) == 0xFFu) || (((w1 >> 9) & 0x1FFu) == 0xFFu) ||
                             (((w1 >> 18) & 0x1FFu) == 0xFFu);
            return 2u + (lit ? 1u : 0u);
        };
        uint32_t w1 = 0;
        switch (w >> 26) {
            case 0x32u:
                enc = Encoding::Vintrp;
                op = static_cast<uint16_t>((w >> 16) & 0x3u);
                len = 1u;
                break;
            case 0x33u:
                if (!read_word(1, w1)) return Status::Error(StatusCode::ShaderError, "Truncated VOP3P instruction");
                enc = Encoding::Vop3p;
                op = static_cast<uint16_t>((w >> 16) & 0x7Fu);
                len = vop3_len(w1);
                break;
            case 0x35u:
                if (!read_word(1, w1)) return Status::Error(StatusCode::ShaderError, "Truncated VOP3 instruction");
                enc = Encoding::Vop3;
                op = static_cast<uint16_t>((w >> 16) & 0x3FFu);
                len = vop3_len(w1);
                break;
            case 0x36u:
                enc = Encoding::Ds;
                op = static_cast<uint16_t>((w >> 18) & 0xFFu);
                len = 2u;
                break;
            case 0x37u: {
                const uint32_t seg = (w >> 14) & 3u;
                if (seg == 0) enc = Encoding::Flat;
                else if (seg == 1) enc = Encoding::Scratch;
                else if (seg == 2) enc = Encoding::Global;
                else return Status::Error(StatusCode::ShaderError, "Reserved FLAT segment");
                op = static_cast<uint16_t>((w >> 18) & 0x7Fu);
                len = 2u;
                break;
            }
            case 0x38u:
                enc = Encoding::Mubuf;
                op = static_cast<uint16_t>(((w >> 18) & 0x7Fu) | (((w >> 25) & 1u) << 7));
                len = 2u;
                break;
            case 0x3Au:
                if (!read_word(1, w1)) return Status::Error(StatusCode::ShaderError, "Truncated MTBUF instruction");
                enc = Encoding::Mtbuf;
                op = static_cast<uint16_t>(((w >> 16) & 0x7u) | (((w1 >> 21) & 1u) << 3));
                len = 2u;
                break;
            case 0x3Cu:
                enc = Encoding::Mimg;
                op = static_cast<uint16_t>(((w >> 18) & 0x7Fu) | ((w & 1u) << 7));
                len = 2u + ((w >> 1) & 3u);
                break;
            case 0x3Du:
                enc = Encoding::Smem;
                op = static_cast<uint16_t>((w >> 18) & 0xFFu);
                len = 2u;
                break;
            case 0x3Eu:
                enc = Encoding::Exp;
                op = 0;
                len = 2u;
                break;
            default:
                return Status::Error(StatusCode::ShaderError, "Unknown GFX10 instruction encoding");
        }
    }

    out.offset = offset;
    out.encoding = enc;
    out.opcode = op;
    out.name = LookupOpcodeName(enc, op);
    out.words.resize(len);
    for (size_t i = 0; i < len; ++i) {
        if (!read_word(i, out.words[i])) {
            return Status::Error(StatusCode::ShaderError, "GFX10 instruction runs past end of code");
        }
    }
    return Status::Ok();
}

enum class FlowKind { Next, Stop, Jump, Branch };

// Folds the address-forming instructions just ahead of a control transfer into
// the byte address its source pair names.  The pair is named by the transfer's
// own SSRC0 field: a `s_getpc_b64` pair plus a literal delta, or a constant
// `s_mov_b32` literal, which is the address itself.  The transfer can be a
// `s_setpc_b64`, an `s_rfe_b64` or the source pair of an `s_swappc_b64`; all
// three shape their source field the same way.
bool ResolveFarJump(const std::map<size_t, Instruction>& found, const Instruction& setpc, size_t len, size_t& out_target) {
    const uint32_t n = setpc.words[0] & 0xFFu;
    bool has_delta = false;
    int64_t delta = 0;
    size_t at = setpc.offset;
    for (int step = 0; step < 4; ++step) {
        auto it = found.lower_bound(at);
        if (it == found.begin()) break;
        --it;
        const Instruction& prev = it->second;
        if (prev.offset + 4u * prev.words.size() != at) break;
        const uint32_t w = prev.words[0];
        const uint32_t sdst = (w >> 16) & 0x7Fu;
        const uint32_t ssrc0 = w & 0xFFu;
        const uint32_t ssrc1 = (w >> 8) & 0xFFu;
        const std::string_view pnorm = prev.name ? std::string_view(prev.name) : std::string_view{};
        if (prev.encoding == Encoding::Sop1 && pnorm == "s_mov_b32" && sdst == n) {
            if (!has_delta && ssrc0 == 0xFFu && prev.words.size() > 1) {
                const size_t target = static_cast<size_t>(prev.words[1]);
                if (target >= len) return false;
                out_target = target;
                return true;
            }
            // A move of another value into the pair ends the search: an older
            // instruction no longer states the address the transfer uses.
            break;
        }
        if (prev.encoding == Encoding::Sop2 && (pnorm == "s_add_u32" || pnorm == "s_sub_u32") &&
            sdst == n && ssrc0 == n && ssrc1 == 0xFFu && !has_delta && prev.words.size() > 1) {
            const int64_t lit = static_cast<int32_t>(prev.words[1]);
            delta = (pnorm == "s_add_u32") ? lit : -lit;
            has_delta = true;
        } else if (prev.encoding == Encoding::Sop1 && pnorm == "s_getpc_b64" && sdst == n) {
            if (!has_delta) break;
            const int64_t target = static_cast<int64_t>(prev.offset) + 4 + delta;
            if (target < 0 || static_cast<size_t>(target) >= len) return false;
            out_target = static_cast<size_t>(target);
            return true;
        }
        at = prev.offset;
    }
    return false;
}

}  // namespace

const char* LookupOpcodeName(Encoding encoding, uint16_t opcode) {
    switch (encoding) {
        case Encoding::Sop2: return BinarySearchOpcode(SOP2, SOP2_COUNT, opcode);
        case Encoding::Sopk: return BinarySearchOpcode(SOPK, SOPK_COUNT, opcode);
        case Encoding::Sop1: return BinarySearchOpcode(SOP1, SOP1_COUNT, opcode);
        case Encoding::Sopc: return BinarySearchOpcode(SOPC, SOPC_COUNT, opcode);
        case Encoding::Sopp: return BinarySearchOpcode(SOPP, SOPP_COUNT, opcode);
        case Encoding::Smem: return BinarySearchOpcode(SMEM, SMEM_COUNT, opcode);
        case Encoding::Vop2: return BinarySearchOpcode(VOP2, VOP2_COUNT, opcode);
        case Encoding::Vop1: return BinarySearchOpcode(VOP1, VOP1_COUNT, opcode);
        case Encoding::Vopc: return BinarySearchOpcode(VOPC, VOPC_COUNT, opcode);
        case Encoding::Vop3: {
            // The VOP3 encoding carries the VOP1, VOP2, VOPC and VINTRP
            // operations as well as the forms only VOP3 has, all in one opcode
            // field with a fixed block layout: VOPC at 0x000-0x0FF, VOP2 at
            // 0x100-0x13F, VOP1 at 0x180-0x1FF and VINTRP at 0x200-0x2FF, each
            // holding the other family's own opcode at a fixed offset, and the
            // VOP3-only forms in the ranges left over.  Resolving a promoted
            // form means reading the block it sits in, never a second table.
            //
            // The VOP3 table is asked first so a form recorded there is never
            // shadowed by a mirror: `v_lshlrev_b64` at 0x2FF sits inside the
            // VINTRP block and is still a VOP3-only form.  An opcode no block
            // holds answers nothing rather than borrowing a neighbour's name.
            if (const char* name = BinarySearchOpcode(VOP3, VOP3_COUNT, opcode)) return name;
            if (opcode < 0x100u) return BinarySearchOpcode(VOPC, VOPC_COUNT, opcode);
            if (opcode < 0x140u)
                return BinarySearchOpcode(VOP2, VOP2_COUNT, static_cast<uint16_t>(opcode - 0x100u));
            if (opcode >= 0x180u && opcode < 0x200u)
                return BinarySearchOpcode(VOP1, VOP1_COUNT, static_cast<uint16_t>(opcode - 0x180u));
            if (opcode >= 0x200u && opcode < 0x300u)
                return BinarySearchOpcode(VINTRP, VINTRP_COUNT, static_cast<uint16_t>(opcode - 0x200u));
            return nullptr;
        }
        case Encoding::Vop3p: return BinarySearchOpcode(VOP3P, VOP3P_COUNT, opcode);
        case Encoding::Vintrp: return BinarySearchOpcode(VINTRP, VINTRP_COUNT, opcode);
        case Encoding::Ds: return BinarySearchOpcode(DS, DS_COUNT, opcode);
        case Encoding::Mubuf: return BinarySearchOpcode(MUBUF, MUBUF_COUNT, opcode);
        case Encoding::Mtbuf: return BinarySearchOpcode(MTBUF, MTBUF_COUNT, opcode);
        case Encoding::Mimg: return BinarySearchOpcode(MIMG, MIMG_COUNT, opcode);
        case Encoding::Exp: return "exp";
        case Encoding::Flat: return BinarySearchOpcode(FLAT, FLAT_COUNT, opcode);
        case Encoding::Global: return BinarySearchOpcode(GLOBAL, GLOBAL_COUNT, opcode);
        case Encoding::Scratch: return BinarySearchOpcode(SCRATCH, SCRATCH_COUNT, opcode);
    }
    return nullptr;
}

Status DecodeProgram(const uint8_t* code, size_t size, std::vector<Instruction>& out_insts) {
    out_insts.clear();
    if (!code || size == 0 || (size % 4u) != 0) {
        return Status::Error(StatusCode::ShaderError, "GFX10 code size must be a non-zero multiple of 4");
    }

    std::map<size_t, Instruction> found;
    std::vector<size_t> pending = {0};

    while (!pending.empty()) {
        size_t offset = pending.back();
        pending.pop_back();
        while (found.find(offset) == found.end()) {
            Instruction inst;
            Status st = DecodeOne(code, size, offset, inst);
            if (!st.ok()) return st;
            const size_t next = offset + 4u * inst.words.size();
            const std::string_view nm = inst.name ? std::string_view(inst.name) : std::string_view{};

            FlowKind fk = FlowKind::Next;
            size_t branch_target = 0;
            auto compute_branch = [&]() -> bool {
                const int64_t delta = 4 * static_cast<int64_t>(static_cast<int16_t>(inst.words[0] & 0xFFFFu));
                const int64_t t = static_cast<int64_t>(next) + delta;
                if (t < 0 || static_cast<size_t>(t) >= size) return false;
                branch_target = static_cast<size_t>(t);
                return true;
            };

            if (inst.encoding == Encoding::Sopp &&
                (nm == "s_endpgm" || nm == "s_endpgm_saved" || nm == "s_endpgm_ordered_ps_done" ||
                 nm == "s_code_end")) {
                fk = FlowKind::Stop;
            } else if (inst.encoding == Encoding::Sopp && nm == "s_branch") {
                if (!compute_branch()) return Status::Error(StatusCode::ShaderError, "Branch target outside code");
                fk = FlowKind::Jump;
            } else if (inst.encoding == Encoding::Sopp && nm.rfind("s_cbranch_", 0) == 0) {
                if (!compute_branch()) return Status::Error(StatusCode::ShaderError, "Branch target outside code");
                fk = FlowKind::Branch;
            } else if (inst.encoding == Encoding::Sopk && nm == "s_call_b64") {
                if (!compute_branch()) return Status::Error(StatusCode::ShaderError, "Call target outside code");
                fk = FlowKind::Branch;
            } else if (inst.encoding == Encoding::Sop1 &&
                       (nm == "s_setpc_b64" || nm == "s_rfe_b64")) {
                // Both load the program counter from their source pair; an
                // exception return is the same transfer with the privilege
                // clear the lifted module has no state for.  A folded pair is
                // a plain jump, anything else ends the decoded path and leaves
                // the branch to the IR's bounded-target walk.
                if (ResolveFarJump(found, inst, size, branch_target)) {
                    fk = FlowKind::Jump;
                } else {
                    fk = FlowKind::Stop;
                }
            } else if (inst.encoding == Encoding::Sop1 && nm == "s_swappc_b64") {
                // An indirect call: the instruction after it is the return
                // address it writes into its destination pair and the target is
                // the address the source pair names.  When that pair folds to a
                // constant the decoder follows the callee as a call edge and
                // carries on at the return point; an unbounded target stops the
                // decoded path here like an unresolved `s_setpc_b64`.
                if (ResolveFarJump(found, inst, size, branch_target)) {
                    fk = FlowKind::Branch;
                } else {
                    fk = FlowKind::Stop;
                }
            }

            found.emplace(offset, std::move(inst));
            if (fk == FlowKind::Next) {
                offset = next;
            } else if (fk == FlowKind::Stop) {
                break;
            } else if (fk == FlowKind::Jump) {
                offset = branch_target;
            } else {
                pending.push_back(branch_target);
                offset = next;
            }
        }
    }

    out_insts.reserve(found.size());
    for (auto& [off, inst] : found) {
        if (!out_insts.empty()) {
            const auto& prev = out_insts.back();
            if (prev.offset + 4u * prev.words.size() > inst.offset) {
                return Status::Error(StatusCode::ShaderError, "Branch lands inside an instruction");
            }
        }
        out_insts.push_back(std::move(inst));
    }
    return Status::Ok();
}

namespace {

uint8_t DivCeil2(uint8_t v) {
    return static_cast<uint8_t>((v + 1u) / 2u);
}

uint8_t Popcount4(uint8_t v) {
    uint8_t c = 0;
    for (int i = 0; i < 4; ++i) {
        if ((v >> i) & 1u) ++c;
    }
    return c;
}

bool Contains(std::string_view hay, std::string_view needle) {
    return hay.find(needle) != std::string_view::npos;
}

bool StartsWith(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool EndsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

std::vector<std::string_view> SplitUnderscore(std::string_view s) {
    std::vector<std::string_view> parts;
    size_t start = 0;
    while (start <= s.size()) {
        size_t pos = s.find('_', start);
        if (pos == std::string_view::npos) {
            parts.push_back(s.substr(start));
            break;
        }
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

Operand SourceOperand(uint32_t code, uint8_t dwords, uint32_t literal) {
    if (code <= 127u) return Operand::Scalar(static_cast<uint8_t>(code), dwords);
    if (code == 255u) return Operand::Literal(literal);
    if (code >= 256u) return Operand::Vector(static_cast<uint8_t>(code - 256u), dwords);
    return Operand::Const(static_cast<uint8_t>(code));
}

Operand ValuDst(std::string_view name, uint32_t field, uint8_t dwords) {
    if (name == "v_readlane_b32" || name == "v_readfirstlane_b32") {
        return Operand::Scalar(static_cast<uint8_t>(field), 1);
    }
    return Operand::Vector(static_cast<uint8_t>(field), dwords);
}

bool IsDsPair(std::string_view name) {
    for (auto tok : SplitUnderscore(name)) {
        if (StartsWith(tok, "read2") || StartsWith(tok, "write2") || StartsWith(tok, "wrxchg2")) {
            return true;
        }
    }
    return false;
}

// The four LDS BVH stack forms (issue #461).  Their shared DS shape is VDST,
// ADDR (in-out), DATA0 and DATA1; the push-4 forms take four DATA1 dwords and
// the push-8 forms eight, and the two-pop form writes a 64-bit VDST pair.  The
// encoding is the same DS word every other row of the table uses; the opcode
// slots and names are the ones the later ISA documents assign these forms (see
// `rdna2_opcodes.h` and `DsBvhStackStep` in `rdna2_isa.h`).
bool IsDsBvhStack(std::string_view name) {
    return name == "ds_bvh_stack_rtn_b32" ||
           name == "ds_bvh_stack_push4_pop1_rtn_b32" ||
           name == "ds_bvh_stack_push8_pop1_rtn_b32" ||
           name == "ds_bvh_stack_push8_pop2_rtn_b64";
}

uint8_t TypeDwords(std::string_view token) {
    if (token == "b64" || token == "u64" || token == "i64" || token == "f64") return 2;
    return 1;
}

std::array<uint8_t, 3> SaluDwords(std::string_view name) {
    if (name == "s_lshl_b64" || name == "s_lshr_b64" || name == "s_ashr_i64" ||
        name == "s_bfe_u64" || name == "s_bfe_i64" || name == "s_bitcmp0_b64" ||
        name == "s_bitcmp1_b64") {
        return {2, 2, 1};
    }
    if (name == "s_bfm_b64" || name == "s_bitset0_b64" || name == "s_bitset1_b64" ||
        name == "s_bitreplicate_b64_b32") {
        return {2, 1, 1};
    }
    if (name == "s_bcnt0_i32_b64" || name == "s_bcnt1_i32_b64" || name == "s_ff0_i32_b64" ||
        name == "s_ff1_i32_b64" || name == "s_flbit_i32_b64" || name == "s_flbit_i32_i64") {
        return {1, 2, 2};
    }
    auto parts = SplitUnderscore(name);
    uint8_t n = parts.empty() ? 1 : TypeDwords(parts.back());
    return {n, n, n};
}

void ValuDwords(std::string_view name, uint8_t& out_dst, std::array<uint8_t, 3>& out_src) {
    auto parts = SplitUnderscore(name);
    if (name == "v_lshlrev_b64" || name == "v_lshrrev_b64" || name == "v_ashrrev_i64") {
        out_dst = 2;
        out_src = {1, 2, 2};
        return;
    }
    if (name == "v_ldexp_f64" || name == "v_trig_preop_f64" ||
        name == "v_cmp_class_f64" || name == "v_cmpx_class_f64") {
        out_dst = 2;
        out_src = {2, 1, 2};
        return;
    }
    if (name == "v_mad_u64_u32" || name == "v_mad_i64_i32") {
        out_dst = 2;
        out_src = {1, 1, 2};
        return;
    }
    if (name == "v_qsad_pk_u16_u8" || name == "v_mqsad_pk_u16_u8") {
        out_dst = 2;
        out_src = {2, 1, 2};
        return;
    }
    if (name == "v_mqsad_u32_u8") {
        out_dst = 4;
        out_src = {2, 1, 4};
        return;
    }
    if (name == "v_frexp_exp_i32_f64") {
        out_dst = 1;
        out_src = {2, 2, 2};
        return;
    }
    if (parts.size() == 4 && parts[1] == "cvt") {
        out_dst = TypeDwords(parts[2]);
        uint8_t s = TypeDwords(parts[3]);
        out_src = {s, s, s};
        return;
    }
    uint8_t n = parts.empty() ? 1 : TypeDwords(parts.back());
    out_dst = n;
    out_src = {n, n, n};
}

uint8_t DataDwords(std::string_view name) {
    uint8_t n = 1;
    for (auto tok : SplitUnderscore(name)) {
        if (tok == "dwordx2" || tok == "x2" || tok == "xy" ||
            tok == "b64" || tok == "u64" || tok == "i64" || tok == "f64") {
            n = 2;
        } else if (tok == "dwordx3" || tok == "xyz" || tok == "b96") {
            n = 3;
        } else if (tok == "dwordx4" || tok == "xyzw" || tok == "b128") {
            n = 4;
        } else if (tok == "dwordx8") {
            n = 8;
        } else if (tok == "dwordx16") {
            n = 16;
        }
    }
    if (Contains(name, "cmpswap")) n = static_cast<uint8_t>(n * 2);
    if (Contains(name, "format_d16")) n = DivCeil2(n);
    return n;
}

uint8_t ImageAddrDwords(std::string_view name, uint8_t dim, bool a16) {
    static constexpr std::array<std::pair<uint8_t, uint8_t>, 8> kDims = {{
        {1, 1}, {2, 2}, {3, 3}, {3, 2}, {2, 1}, {3, 2}, {3, 2}, {4, 2},
    }};
    const auto [coords, grads] = kDims[dim & 7u];
    if (name == "image_bvh_intersect_ray") return a16 ? 8 : 11;
    if (name == "image_bvh64_intersect_ray") return a16 ? 9 : 12;
    if (name == "image_get_resinfo") return 1;

    uint8_t whole = 0;
    uint8_t derivs = 0;
    uint8_t packed = coords;
    std::string_view rest;
    bool has_prefix = false;
    if (StartsWith(name, "image_sample")) {
        rest = name.substr(std::string_view("image_sample").size());
        has_prefix = true;
    } else if (StartsWith(name, "image_gather4")) {
        rest = name.substr(std::string_view("image_gather4").size());
        has_prefix = true;
    }
    if (has_prefix) {
        for (auto tok : SplitUnderscore(rest)) {
            if (tok == "o" || tok == "b" || tok == "c") {
                whole += 1;
            } else if (tok == "d" || tok == "cd") {
                derivs = grads;
            } else if (tok == "l" || tok == "cl") {
                packed += 1;
            }
        }
    } else if (Contains(name, "_mip")) {
        packed += 1;
    }

    // The `_g16` forms carry 16-bit derivatives instead of dwords, one dword
    // pair per axis, which is the width the specification's address operand
    // declares for every one of them: at three coordinates `_cd_g16` reads 224
    // bits (7 dwords) against `_cd`'s 288 (9), so each axis' three gradients
    // take two dwords instead of three.  A16 packs the coordinates the same
    // way, and the two rules compose: the gradients are packed when either
    // applies, and the coordinates only under A16.
    const bool packed_grads = (Contains(name, "_g16") && derivs != 0) || a16;
    if (packed_grads) {
        const uint8_t coord_dwords = a16 ? DivCeil2(packed) : packed;
        return static_cast<uint8_t>(whole + 2u * DivCeil2(derivs) + coord_dwords);
    }
    return static_cast<uint8_t>(whole + 2u * derivs + packed);
}

// The dwords a MIMG form reads or writes through VDATA.  The rule the interface
// table's own limits state: a component lands in one dword, an element is the
// components the DMASK selects, and the `N`-element forms read `N` of them
// (`_by2`/`_pck2` two, `_by4`/`_pck4` four).  The declarations that those forms
// are illegal above two components, one component or a 64-bit element are
// exactly what keeps the total inside VDATA's four dwords.  A gather reads one
// dword per texel, or one per selected component in its packed form, and a
// 16-bit data path - the D16 bit, or the `_h` gather forms - packs two of them
// into a dword.  The sum is not clamped to VDATA's declared four dwords: a
// DMASK the specification calls illegal for the form (three components on a
// `_by2`/`_pck2`, more than one on a `_by4`/`_pck4`, several on a packed
// gather) yields a span wider than the field, and the decoder reports the
// encoding as written rather than rewriting an illegal instruction.
uint8_t MimgDataDwords(std::string_view name, uint8_t dmask, bool d16) {
    const uint8_t comps = std::max<uint8_t>(Popcount4(dmask), 1);
    uint8_t texels = 0;
    if (StartsWith(name, "image_gather8h")) {
        texels = 8;
    } else if (StartsWith(name, "image_gather4")) {
        texels = 4;
    }

    uint8_t data = 0;
    if (texels != 0) {
        data = Contains(name, "_pck") ? static_cast<uint8_t>(texels * comps) : texels;
    } else {
        data = static_cast<uint8_t>(MimgElementCount(name) * comps);
    }

    const bool half_gather = Contains(name, "gather4h") || Contains(name, "gather8h");
    if (d16 || half_gather) data = DivCeil2(data);
    return data;
}

bool IsVop3TwoSources(std::string_view name) {
    static constexpr const char* kTwoSources[] = {
        "v_add_f64", "v_mul_f64", "v_min_f64", "v_max_f64", "v_ldexp_f64",
        "v_mul_lo_u32", "v_mul_hi_u32", "v_mul_lo_i32", "v_mul_hi_i32", "v_trig_preop_f64",
        "v_lshlrev_b64", "v_lshrrev_b64", "v_ashrrev_i64", "v_add_nc_u16", "v_sub_nc_u16",
        "v_mul_lo_u16", "v_lshrrev_b16", "v_ashrrev_i16", "v_max_u16", "v_max_i16",
        "v_min_u16", "v_min_i16", "v_add_nc_i16", "v_sub_nc_i16", "v_add_co_u32",
        "v_sub_co_u32", "v_subrev_co_u32", "v_pack_b32_f16", "v_cvt_pknorm_i16_f16",
        "v_cvt_pknorm_u16_f16", "v_lshlrev_b16", "v_interp_p1ll_f16", "v_readlane_b32",
        "v_writelane_b32", "v_ldexp_f32", "v_bfm_b32", "v_bcnt_u32_b32",
        "v_mbcnt_lo_u32_b32", "v_mbcnt_hi_u32_b32", "v_cvt_pknorm_i16_f32",
        "v_cvt_pknorm_u16_f32", "v_cvt_pk_u16_u32", "v_cvt_pk_i16_i32",
        "v_sub_nc_i32", "v_add_nc_i32",
    };
    for (const char* s : kTwoSources) {
        if (name == s) return true;
    }
    return false;
}

bool IsVop3b(std::string_view name) {
    static constexpr const char* kVop3b[] = {
        "v_add_co_u32", "v_sub_co_u32", "v_subrev_co_u32",
        "v_add_co_ci_u32", "v_sub_co_ci_u32", "v_subrev_co_ci_u32",
        "v_div_scale_f32", "v_div_scale_f64",
        "v_mad_u64_u32", "v_mad_i64_i32",
    };
    for (const char* s : kVop3b) {
        if (name == s) return true;
    }
    return false;
}

ValuFields DecodeValuFields(const Instruction& inst, std::string_view name, uint8_t lanes) {
    ValuFields v{};
    if (name == "v_nop" || name == "v_pipeflush" || name == "v_clrexcp") {
        return v;
    }
    auto w = [&](size_t i) -> uint32_t { return i < inst.words.size() ? inst.words[i] : 0u; };
    const uint32_t w0 = w(0);
    uint8_t dst_n = 1;
    std::array<uint8_t, 3> src_n = {1, 1, 1};
    ValuDwords(name, dst_n, src_n);

    const bool compare =
        (inst.encoding == Encoding::Vopc) ||
        (inst.encoding == Encoding::Vop3 && inst.opcode < 0x100u);
    const bool vop3b = IsVop3b(name);
    const bool carry_in = EndsWith(name, "_co_ci_u32") || name == "v_cndmask_b32";

    if (inst.encoding == Encoding::Vop1 || inst.encoding == Encoding::Vop2 ||
        inst.encoding == Encoding::Vopc) {
        const uint32_t ext = w(1);
        uint32_t src0 = w0 & 0x1FFu;
        const uint32_t vsrc1 = 256u + ((w0 >> 9) & 0xFFu);
        uint32_t src1 = vsrc1;

        if (src0 == 0xF9u) {
            Sdwa sdwa{};
            sdwa.dst_sel = static_cast<uint8_t>((ext >> 8) & 7u);
            sdwa.dst_unused = static_cast<uint8_t>((ext >> 11) & 3u);
            sdwa.src_sel = {
                static_cast<uint8_t>((ext >> 16) & 7u),
                static_cast<uint8_t>((ext >> 24) & 7u),
            };
            sdwa.sext = static_cast<uint8_t>(((ext >> 19) & 1u) | ((ext >> 26) & 2u));

            src0 = (ext & 0xFFu) | (((ext >> 23) & 1u) == 0u ? 256u : 0u);
            if ((ext >> 31) == 1u) {
                src1 = vsrc1 - 256u;
            }
            v.neg = static_cast<uint8_t>(((ext >> 20) & 1u) | ((ext >> 27) & 2u));
            v.abs = static_cast<uint8_t>(((ext >> 21) & 1u) | ((ext >> 28) & 2u));
            if (compare) {
                if (((ext >> 15) & 1u) == 1u) {
                    v.dst = Operand::Scalar(static_cast<uint8_t>((ext >> 8) & 0x7Fu), lanes);
                }
                sdwa.dst_sel = 6;
                sdwa.dst_unused = 0;
                v.sdwa = sdwa;
            } else {
                v.clamp = ((ext >> 13) & 1u) == 1u;
                v.omod = static_cast<uint8_t>((ext >> 14) & 3u);
                v.sdwa = sdwa;
            }
        } else if (src0 == 0xFAu) {
            src0 = 256u + (ext & 0xFFu);
            v.neg = static_cast<uint8_t>(((ext >> 20) & 1u) | ((ext >> 21) & 2u));
            v.abs = static_cast<uint8_t>(((ext >> 21) & 1u) | ((ext >> 22) & 2u));
            DppRow row{};
            row.ctrl = static_cast<uint16_t>((ext >> 8) & 0x1FFu);
            row.row_mask = static_cast<uint8_t>(ext >> 28);
            row.bank_mask = static_cast<uint8_t>((ext >> 24) & 0xFu);
            row.bound_ctrl = ((ext >> 19) & 1u) == 1u;
            row.fi = ((ext >> 18) & 1u) == 1u;
            v.dpp = row;
        } else if (src0 == 0xE9u || src0 == 0xEAu) {
            DppLanes dpp_lanes{};
            dpp_lanes.sel = ext >> 8;
            dpp_lanes.fi = (src0 == 0xEAu);
            v.dpp = dpp_lanes;
            src0 = 256u + (ext & 0xFFu);
        }

        const Operand op0 = SourceOperand(src0, src_n[0], ext);
        const Operand op1 = SourceOperand(src1, src_n[1], ext);
        if (inst.encoding == Encoding::Vopc) {
            const uint8_t mask = StartsWith(name, "v_cmpx") ? kOperandExec : kOperandVcc;
            if (!v.dst.has_value()) {
                v.dst = Operand::Scalar(mask, lanes);
            }
            v.src = {op0, op1};
        } else if (inst.encoding == Encoding::Vop1) {
            v.dst = ValuDst(name, (w0 >> 17) & 0xFFu, dst_n);
            v.src = {op0};
        } else {
            v.dst = Operand::Vector(static_cast<uint8_t>((w0 >> 17) & 0xFFu), dst_n);
            if (EndsWith(name, "mk_f32") || EndsWith(name, "mk_f16")) {
                v.src = {op0, Operand::Literal(ext), op1};
            } else if (EndsWith(name, "ak_f32") || EndsWith(name, "ak_f16")) {
                v.src = {op0, op1, Operand::Literal(ext)};
            } else {
                v.src = {op0, op1};
            }
            if (carry_in) {
                v.src.push_back(Operand::Scalar(kOperandVcc, lanes));
            }
            if (EndsWith(name, "_co_ci_u32")) {
                v.carry = Operand::Scalar(kOperandVcc, lanes);
            }
        }
        return v;
    }

    // Encoding::Vop3 | Encoding::Vop3p
    const uint32_t w1 = w(1);
    size_t count = 3;
    if (inst.encoding == Encoding::Vop3p) {
        if (StartsWith(name, "v_pk_") && !Contains(name, "_fma_") && !Contains(name, "_mad_")) {
            count = 2;
        } else if (StartsWith(name, "v_dot2")) {
            // The two-source dot products: the `c` forms accumulate into the
            // destination, so no third source is encoded.
            count = 2;
        } else {
            count = 3;
        }
    } else if (inst.opcode < 0x100u) {
        count = 2;
    } else if (inst.opcode < 0x140u) {
        count = 2u + (carry_in ? 1u : 0u);
    } else if (inst.opcode >= 0x180u && inst.opcode < 0x200u) {
        count = 1;
    } else if (IsVop3TwoSources(name)) {
        count = 2;
    } else {
        count = 3;
    }

    v.src.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const uint32_t code = (w1 >> (9u * i)) & 0x1FFu;
        if (i == 0 && StartsWith(name, "v_interp_")) {
            v.src.push_back(Operand::Attr(
                static_cast<uint8_t>(code & 0x3Fu),
                static_cast<uint8_t>((code >> 6) & 3u),
                ((code >> 8) & 1u) == 1u));
        } else if (i == 2 && carry_in) {
            v.src.push_back(SourceOperand(code, lanes, w(2)));
        } else {
            v.src.push_back(SourceOperand(code, src_n[i], w(2)));
        }
    }

    v.clamp = ((w0 >> 15) & 1u) == 1u;
    v.neg = static_cast<uint8_t>(w1 >> 29);
    if (inst.encoding == Encoding::Vop3p) {
        v.neg_hi = static_cast<uint8_t>((w0 >> 8) & 7u);
        v.opsel = static_cast<uint8_t>((w0 >> 11) & 7u);
        v.opsel_hi = static_cast<uint8_t>(((w1 >> 27) & 3u) | ((w0 >> 12) & 4u));
    } else {
        v.omod = static_cast<uint8_t>((w1 >> 27) & 3u);
        if (vop3b) {
            v.carry = Operand::Scalar(static_cast<uint8_t>((w0 >> 8) & 0x7Fu), lanes);
        } else {
            v.abs = static_cast<uint8_t>((w0 >> 8) & 7u);
            v.opsel = static_cast<uint8_t>((w0 >> 11) & 0xFu);
        }
    }

    const uint32_t vdst = w0 & 0xFFu;
    if (compare) {
        v.dst = Operand::Scalar(static_cast<uint8_t>(vdst), lanes);
    } else {
        v.dst = ValuDst(name, vdst, dst_n);
    }
    return v;
}

}  // namespace

// Issue #630: the element count and the element-to-register mapping the
// un-packed multi-element image forms share with their packed siblings.  Both
// are stated in `include/blackwall/gpu/rdna2_isa.h`; `MimgDataDwords` above
// sums the span with `MimgElementCount` and the lowering in
// `src/gpu/rdna2_lifter.cpp` places every element of a load or store through
// `MimgElementSlot`.  They live outside the anonymous namespace because the
// lifter and the tests call them.
uint8_t MimgElementCount(std::string_view name) {
    if (Contains(name, "_by2") || Contains(name, "_pck2")) return 2;
    if (Contains(name, "_by4") || Contains(name, "_pck4")) return 4;
    return 1;
}

uint32_t MimgElementSlot(uint8_t dmask, uint32_t element, uint32_t selected) {
    // Element-major: one whole element's selected components first, then the
    // next element's.  The floor of one component keeps an empty DMASK on the
    // single dword `MimgDataDwords` declares for it.
    const uint32_t comps = std::max<uint8_t>(Popcount4(dmask), 1);
    return element * comps + selected;
}

// --- Cross-lane lane model ------------------------------------------------
//
// What a lane-selecting form reads, kept apart from anything that emits code so
// the tests can check the same description the lowering reads.  The controls
// and the lane arithmetic are the ones the RDNA2 ISA reference guide describes
// for the VALU lane modifiers; the wave64 emulation split is the lifter's own
// model of running a 64-lane program on 32-lane host waves.

uint32_t WaveLaneMask(uint8_t wave_size) {
    return (wave_size == kWave32Lanes) ? (kWave32Lanes - 1u) : (kWave64Lanes - 1u);
}

std::optional<DppLaneMap> Dpp16LaneMap(uint16_t ctrl) {
    DppLaneMap map{};
    // A quad permute packs four 2-bit lane selectors, one per position in the
    // four-lane quad it permutes.
    if (ctrl <= 0x0FFu) {
        map.group = 4;
        for (uint8_t pos = 0; pos < 4; ++pos) {
            map.offset[pos] = static_cast<uint8_t>((ctrl >> (2u * pos)) & 3u);
            map.in_bounds[pos] = true;
        }
        return map;
    }
    // Row shifts and rotates, then the mirrors.
    const uint16_t kind = static_cast<uint16_t>(ctrl & 0xFFF0u);
    const uint16_t arg = static_cast<uint16_t>(ctrl & 0x000Fu);
    switch (kind) {
        case 0x100u:  // row_shl
        case 0x110u:  // row_shr
        case 0x120u: {  // row_ror
            if (arg == 0x0u) return std::nullopt;
            map.group = 16;
            for (uint8_t pos = 0; pos < 16; ++pos) {
                if (kind == 0x100u) {
                    map.offset[pos] = static_cast<uint8_t>(pos + arg);
                    map.in_bounds[pos] = static_cast<uint16_t>(pos) + arg < 16u;
                } else if (kind == 0x110u) {
                    map.offset[pos] = static_cast<uint8_t>((static_cast<uint16_t>(pos) + 16u - arg) & 0x0Fu);
                    map.in_bounds[pos] = pos >= arg;
                } else {
                    map.offset[pos] = static_cast<uint8_t>((static_cast<uint16_t>(pos) + 16u - arg) & 0x0Fu);
                    map.in_bounds[pos] = true;
                }
            }
            return map;
        }
        case 0x140u: {  // row_mirror, row_half_mirror
            if (arg > 1u) return std::nullopt;
            map.group = 16;
            for (uint8_t pos = 0; pos < 16; ++pos) {
                if (arg == 0u) {
                    map.offset[pos] = static_cast<uint8_t>(15u - pos);
                } else {
                    map.offset[pos] = static_cast<uint8_t>((pos & 0x8u) | (7u - (pos & 0x7u)));
                }
                map.in_bounds[pos] = true;
            }
            return map;
        }
        case 0x150u:  // row_share
        case 0x160u: {  // row_xmask
            // Both belong to the gfx11 (RDNA3) `dpp16_ctrl` set: LLVM lists them
            // only for gfx11 and later, and Mesa guards its use of them behind
            // `gfx_level >= GFX11`.  The gfx10 (RDNA2) set that this lifter
            // covers does not define them, so they are refused like the wave
            // shifts and the row broadcasts rather than lowered as if they were
            // controls the console has.
            return std::nullopt;
        }
        default:
            // The wave-wide shifts, the row broadcasts, the gfx11 row controls
            // and the unused codes are not controls RDNA2 has.
            return std::nullopt;
    }
}

DppLaneMap Dpp8LaneMap(uint32_t sel) {
    DppLaneMap map{};
    map.group = 8;
    for (uint8_t pos = 0; pos < 8; ++pos) {
        map.offset[pos] = static_cast<uint8_t>((sel >> (3u * pos)) & 0x7u);
        map.in_bounds[pos] = true;
    }
    return map;
}

DppLane Dpp16Lane(const DppRow& dpp, const DppLaneMap& map, uint32_t lane, uint8_t wave_size) {
    DppLane out{};
    if (map.group == 0) return out;
    const uint32_t wave = (wave_size == kWave32Lanes) ? kWave32Lanes : kWave64Lanes;
    if (lane >= wave) return out;
    const uint32_t row = lane >> 4;
    const uint32_t bank = (lane >> 2) & 3u;
    out.written = ((dpp.row_mask >> row) & 1u) != 0u && ((dpp.bank_mask >> bank) & 1u) != 0u;
    const uint32_t pos = lane & (map.group - 1u);
    const uint32_t base = lane & ~static_cast<uint32_t>(map.group - 1u);
    out.source = base | map.offset[pos];
    out.in_bounds = map.in_bounds[pos];
    return out;
}

DppLane Dpp8Lane(const DppLanes& dpp, uint32_t lane, uint8_t wave_size) {
    const DppLaneMap map = Dpp8LaneMap(dpp.sel);
    DppLane out{};
    const uint32_t wave = (wave_size == kWave32Lanes) ? kWave32Lanes : kWave64Lanes;
    if (lane >= wave) return out;
    // A DPP8 control has no row or bank mask: it permutes within the eight-lane
    // group the lane is in, so every destination lane of the wave is written.
    out.written = true;
    const uint32_t pos = lane & 7u;
    out.source = (lane & ~7u) | map.offset[pos];
    out.in_bounds = true;
    return out;
}

bool Dpp16IsIdentity(const DppRow& dpp, uint8_t wave_size) {
    const std::optional<DppLaneMap> map = Dpp16LaneMap(dpp.ctrl);
    if (!map.has_value()) return false;
    const uint32_t wave = (wave_size == kWave32Lanes) ? kWave32Lanes : kWave64Lanes;
    for (uint32_t lane = 0; lane < wave; ++lane) {
        const DppLane sel = Dpp16Lane(dpp, *map, lane, wave_size);
        if (!sel.written || !sel.in_bounds || sel.source != lane) return false;
    }
    return true;
}

bool Dpp8IsIdentity(const DppLanes& dpp, uint8_t wave_size) {
    const uint32_t wave = (wave_size == kWave32Lanes) ? kWave32Lanes : kWave64Lanes;
    for (uint32_t lane = 0; lane < wave; ++lane) {
        const DppLane sel = Dpp8Lane(dpp, lane, wave_size);
        if (!sel.written || !sel.in_bounds || sel.source != lane) return false;
    }
    return true;
}

bool DppPermutesOperand(const DecodedFields& fields, const Operand& op) {
    const auto* valu = std::get_if<ValuFields>(&fields);
    if (valu == nullptr || valu->src.empty()) return false;
    // The operand's place in the instruction is what decides this, so the
    // comparison is against the first source itself.  Comparing the two
    // operands' fields instead would also match a second source that names the
    // same register, which the ISA reads as the thread's own lane.
    return &valu->src[0] == &op;
}

uint32_t PermLaneSource(uint64_t selectors, uint32_t lane, bool cross) {
    const uint32_t pos = lane & 0x0Fu;
    const uint32_t packed = (pos < 8u) ? static_cast<uint32_t>(selectors)
                                      : static_cast<uint32_t>(selectors >> 32u);
    const uint32_t nibble = (packed >> (4u * (pos & 7u))) & 0x0Fu;
    uint32_t row = lane & ~0x0Fu;
    if (cross) row ^= 0x10u;
    return row | nibble;
}

uint32_t GuestLaneIndex(uint32_t host_lane, uint32_t half) {
    return host_lane + kWave64HalfLanes * (half & 1u);
}

uint32_t HostLaneOf(uint32_t guest_lane) {
    return guest_lane & (kWave64HalfLanes - 1u);
}

// --- Stage F5: the paired mapping -----------------------------------------

namespace {

// The number of guest lanes a host wave covers in the paired mapping: one whole
// 64-lane guest wave.
constexpr uint32_t kPairedGuestLanesPerWave = kWave64HalfLanes * kPairedHalves;

}  // namespace

uint32_t PairedGuestLane(uint32_t host_lane, uint32_t half) {
    return host_lane + kWave64HalfLanes * (half & 1u);
}

uint32_t PairedGuestFlatThread(uint32_t host_flat, uint32_t half) {
    // A host wave holds one guest wave: the host wave's place in the group
    // doubles into the guest's flat numbering, and the guest lane is the host
    // lane it would have been inside that wave.
    const uint32_t wave = host_flat / kWave32Lanes;
    const uint32_t lane = host_flat % kWave32Lanes;
    return wave * kPairedGuestLanesPerWave + lane + kWave64HalfLanes * (half & 1u);
}

uint32_t PairedHostThread(uint32_t guest_flat) {
    const uint32_t wave = guest_flat / kPairedGuestLanesPerWave;
    const uint32_t lane = guest_flat % kPairedGuestLanesPerWave;
    return wave * kWave32Lanes + (lane & (kWave64HalfLanes - 1u));
}

uint32_t PairedHalfOfGuestFlat(uint32_t guest_flat) {
    return (guest_flat / kWave64HalfLanes) & 1u;
}

uint32_t PairedSourceHalf(uint32_t guest_lane) {
    return (guest_lane / kWave64HalfLanes) & 1u;
}

uint32_t PairedSourceLane(uint32_t guest_lane) {
    return guest_lane & (kWave64HalfLanes - 1u);
}

uint32_t PairedFirstActiveLane(uint64_t exec_mask) {
    for (uint32_t lane = 0; lane < kWave64Lanes; ++lane) {
        if ((exec_mask & (1ull << lane)) != 0ull) return lane;
    }
    return kWave64Lanes;
}

uint32_t PairedFirstActiveHalf(uint64_t exec_mask) {
    const uint32_t lane = PairedFirstActiveLane(exec_mask);
    return (lane == kWave64Lanes) ? 0u : PairedSourceHalf(lane);
}

// --- Stage B5: 64-bit integer, division and `_d16` reference rules --------

uint64_t JoinU64(uint32_t lo, uint32_t hi) {
    return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32u);
}

void SplitU64(uint64_t value, uint32_t& lo, uint32_t& hi) {
    lo = static_cast<uint32_t>(value & 0xFFFFFFFFull);
    hi = static_cast<uint32_t>(value >> 32u);
}

std::optional<I64Compare> I64CompareOf(std::string_view name) {
    // Only the 64-bit integer predicates answer: the 32-bit ones, the float
    // ones and every other instruction have no 64-bit predicate to name.
    const bool signed_form = name.ends_with("_i64");
    const bool unsigned_form = name.ends_with("_u64");
    if (!signed_form && !unsigned_form) return std::nullopt;
    if (name.find("v_cmp_") != 0 && name.find("v_cmpx_") != 0) return std::nullopt;
    if (name.find("_lt_") != std::string_view::npos) return I64Compare::kLt;
    if (name.find("_eq_") != std::string_view::npos) return I64Compare::kEq;
    if (name.find("_le_") != std::string_view::npos) return I64Compare::kLe;
    if (name.find("_gt_") != std::string_view::npos) return I64Compare::kGt;
    if (name.find("_ne_") != std::string_view::npos) return I64Compare::kNe;
    if (name.find("_ge_") != std::string_view::npos) return I64Compare::kGe;
    if (name.find("_f_") != std::string_view::npos) return I64Compare::kFalse;
    if (name.find("_t_") != std::string_view::npos) return I64Compare::kTrue;
    return std::nullopt;
}

bool I64CompareIsSigned(std::string_view name) {
    return name.ends_with("_i64");
}

bool CompareI64(uint64_t a, uint64_t b, I64Compare pred, bool is_signed) {
    if (pred == I64Compare::kFalse) return false;
    if (pred == I64Compare::kTrue) return true;
    if (is_signed) {
        const int64_t sa = static_cast<int64_t>(a);
        const int64_t sb = static_cast<int64_t>(b);
        switch (pred) {
            case I64Compare::kLt: return sa < sb;
            case I64Compare::kEq: return sa == sb;
            case I64Compare::kLe: return sa <= sb;
            case I64Compare::kGt: return sa > sb;
            case I64Compare::kNe: return sa != sb;
            case I64Compare::kGe: return sa >= sb;
            default: break;
        }
        return false;
    }
    switch (pred) {
        case I64Compare::kLt: return a < b;
        case I64Compare::kEq: return a == b;
        case I64Compare::kLe: return a <= b;
        case I64Compare::kGt: return a > b;
        case I64Compare::kNe: return a != b;
        case I64Compare::kGe: return a >= b;
        default: break;
    }
    return false;
}

uint64_t ShiftI64(uint64_t value, uint32_t amount, I64Shift kind) {
    // The console reads the shift count modulo the width, so 64 names bit 0.
    const uint32_t n = amount & 63u;
    switch (kind) {
        case I64Shift::kShl: return value << n;
        case I64Shift::kLshr: return value >> n;
        case I64Shift::kAshr:
            return static_cast<uint64_t>(static_cast<int64_t>(value) >> n);
    }
    return value;
}

uint64_t MadI64(uint32_t a, uint32_t b, uint64_t addend, bool is_signed, bool& carry_out) {
    uint64_t product = 0;
    if (is_signed) {
        product = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a)) *
                                        static_cast<int64_t>(static_cast<int32_t>(b)));
    } else {
        product = static_cast<uint64_t>(a) * static_cast<uint64_t>(b);
    }
    const uint64_t sum = product + addend;
    carry_out = sum < product;
    return sum;
}

int32_t AbsDiffI32(uint32_t a, uint32_t b) {
    // `SDST = ABS(SSRC0 - SSRC1)` over the two sources read as signed
    // integers, with the wrapping 32-bit difference the ALU forms.  Reading
    // the same bits as unsigned answers a different number as soon as the two
    // signs differ: (1, -1) is 2 here and 0xFFFFFFFE there, and (-1, 2) is 3
    // here and 0xFFFFFFFD there.
    const int32_t sa = static_cast<int32_t>(a);
    const int32_t sb = static_cast<int32_t>(b);
    const uint32_t difference = static_cast<uint32_t>(sa - sb);
    const int32_t signed_difference = static_cast<int32_t>(difference);
    return signed_difference < 0 ? static_cast<int32_t>(0u - difference) : signed_difference;
}

BitScan FlbitI32B32(uint32_t value) {
    // `S_FLBIT_I32_B32`: the first 1 bit from the MSB, so the number of leading
    // zero bits, and -1 when the source is zero.  That is the same operation
    // `V_FFBH_U32` performs, which is why the two lower to the same DXIL bit
    // count.  `S_FLBIT_I32` (without the `_b32`) is the other form: it counts
    // the leading bits identical to the sign bit, `value ^ (value >> 31)`.
    BitScan out{};
    if (value == 0u) {
        out.value = -1;
        out.found = false;
        return out;
    }
    uint32_t skipped = 0;
    while (((value >> (31u - skipped)) & 1u) == 0u) ++skipped;
    out.value = static_cast<int32_t>(skipped);
    out.found = true;
    return out;
}

BitScan Ff0I32B32(uint32_t value) {
    // `S_FF0_I32_B32`: the first 0 bit from the LSB, so the number of trailing
    // one bits, and -1 when every bit is set.
    BitScan out{};
    if (value == 0xFFFFFFFFu) {
        out.value = -1;
        out.found = false;
        return out;
    }
    uint32_t skipped = 0;
    while (((value >> skipped) & 1u) != 0u) ++skipped;
    out.value = static_cast<int32_t>(skipped);
    out.found = true;
    return out;
}

std::optional<BitScanLowering> BitScanLoweringOf(std::string_view name) {
    // The scans of both families, in one table so a form cannot be lowered as
    // one operation here and another a few lines down: the trailing and
    // leading scans of the scalar and vector families are the same operations
    // over the same sources, and only `S_FF0_I32_B32` reads an inverted one.
    if (name == "s_ff1_i32_b32" || name == "v_ffbl_b32") return BitScanLowering{32u, false};
    if (name == "s_flbit_i32_b32" || name == "v_ffbh_u32") return BitScanLowering{33u, false};
    if (name == "v_ffbh_i32") return BitScanLowering{34u, false};
    if (name == "s_bcnt1_i32_b32" || name == "v_bcnt_u32_b32") {
        return BitScanLowering{31u, false};
    }
    if (name == "s_ff0_i32_b32") return BitScanLowering{32u, true};
    return std::nullopt;
}

uint32_t BitReverse32(uint32_t value) {
    // The five halving swaps `S_BREV_B32` describes: each round trades every
    // run of `w` bits with the run `w` bits above it, from single bits up to
    // the two halves.
    uint32_t x = value;
    for (uint32_t w = 1u; w < 32u; w <<= 1u) {
        const uint32_t lo = [&]() -> uint32_t {
            uint32_t mask = 0;
            for (uint32_t bit = 0; bit < 32u; ++bit) {
                if (((bit / w) % 2u) == 0u) mask |= (1u << bit);
            }
            return mask;
        }();
        x = ((x & lo) << w) | ((x >> w) & lo);
    }
    return x;
}

FrexpSplit FrexpSplitF32(uint32_t bits) {
    // The exponent field is read as it stands and the mantissa's own field is
    // set to the format's one.  A denormal's field is zero, so the mantissa is
    // shifted up until its top bit is where the format's convention puts it and
    // the exponent is counted down from the smallest normal's; a zero has no
    // mantissa to normalize and keeps its sign.
    FrexpSplit out{};
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t man = bits & 0x007FFFFFu;
    const uint32_t field = (bits >> 23u) & 0xFFu;
    if (field == 0u) {
        if (man == 0u) {
            out.exponent = 0;
            out.mantissa = bits;
            return out;
        }
        uint32_t shift = 0;
        while (((man << shift) & 0x00800000u) == 0u) ++shift;
        out.exponent = -126 - static_cast<int32_t>(shift);
        out.mantissa = sign | ((man << shift) & 0x007FFFFFu) | 0x3F800000u;
        return out;
    }
    out.exponent = static_cast<int32_t>(field) - 127;
    out.mantissa = sign | man | 0x3F800000u;
    return out;
}

FrexpSplit FrexpSplitF16(uint32_t half) {
    FrexpSplit out{};
    const uint32_t sign = half & 0x8000u;
    const uint32_t man = half & 0x03FFu;
    const uint32_t field = (half >> 10u) & 0x1Fu;
    if (field == 0u) {
        if (man == 0u) {
            out.exponent = 0;
            out.mantissa = half;
            return out;
        }
        uint32_t shift = 0;
        while (((man << shift) & 0x0400u) == 0u) ++shift;
        out.exponent = -14 - static_cast<int32_t>(shift);
        out.mantissa = sign | ((man << shift) & 0x03FFu) | 0x3C00u;
        return out;
    }
    out.exponent = static_cast<int32_t>(field) - 15;
    out.mantissa = sign | man | 0x3C00u;
    return out;
}

uint32_t MsadU8(uint32_t a, uint32_t b, uint32_t addend) {
    // Each of the four bytes is its own distance, a byte of the second source
    // that is zero leaves that distance out of the sum, and the sum is added to
    // the third source.
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 4u; ++i) {
        const uint32_t x = (a >> (8u * i)) & 0xFFu;
        const uint32_t y = (b >> (8u * i)) & 0xFFu;
        if (y != 0u) sum += (x > y) ? (x - y) : (y - x);
    }
    return addend + sum;
}

namespace {

// The sum of the four byte distances of one four-byte window of `a`, with the
// masking `v_msad_u8` states: a byte where `b`'s byte is zero is left out.
uint32_t WindowDistance(uint32_t window, uint32_t b, bool masked) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 4u; ++i) {
        const uint32_t x = (window >> (8u * i)) & 0xFFu;
        const uint32_t y = (b >> (8u * i)) & 0xFFu;
        if (masked && y == 0u) continue;
        sum += (x > y) ? (x - y) : (y - x);
    }
    return sum;
}

}  // namespace

uint64_t QsadPkU16U8(uint64_t a, uint32_t b, uint64_t addend) {
    // The four windows of the eight-byte first source slide one byte at a time,
    // so window k is bits 8k+31 down to 8k.  Each window's sum is its own 16-bit
    // field and is added to that field of the accumulator.
    uint64_t result = 0;
    for (uint32_t k = 0; k < 4u; ++k) {
        const uint32_t window = static_cast<uint32_t>((a >> (8u * k)) & 0xFFFFFFFFull);
        const uint64_t sum = WindowDistance(window, b, false);
        const uint64_t field = ((addend >> (16u * k)) + sum) & 0xFFFFull;
        result |= field << (16u * k);
    }
    return result;
}

uint64_t MqsadPkU16U8(uint64_t a, uint32_t b, uint64_t addend) {
    uint64_t result = 0;
    for (uint32_t k = 0; k < 4u; ++k) {
        const uint32_t window = static_cast<uint32_t>((a >> (8u * k)) & 0xFFFFFFFFull);
        const uint64_t sum = WindowDistance(window, b, true);
        const uint64_t field = ((addend >> (16u * k)) + sum) & 0xFFFFull;
        result |= field << (16u * k);
    }
    return result;
}

std::array<uint32_t, 4> MqsadU32U8(uint64_t a, uint32_t b,
                                   const std::array<uint32_t, 4>& addend) {
    std::array<uint32_t, 4> result{};
    for (uint32_t k = 0; k < 4u; ++k) {
        const uint32_t window = static_cast<uint32_t>((a >> (8u * k)) & 0xFFFFFFFFull);
        result[k] = addend[k] + WindowDistance(window, b, true);
    }
    return result;
}

namespace {

// The binary fraction of 2/pi, leading bit first: bit 1200 of the constant is
// the first one after the point and bit 17 is the last the hardware's table
// carries.  The 1184 bits are held as 19 words, the first word's top bit being
// bit 1200.  Taken from the constant itself, not from any implementation of the
// instruction: 2/pi is 0.A2F9836E4E441529FC2757D1F534DDC0... in hex.
constexpr std::array<uint64_t, 19> kTwoOverPi = {
    0xA2F9836E4E441529ull, 0xFC2757D1F534DDC0ull, 0xDB6295993C439041ull,
    0xFE5163ABDEBBC561ull, 0xB7246E3A424DD2E0ull, 0x06492EEA09D1921Cull,
    0xFE1DEB1CB129A73Eull, 0xE88235F52EBB4484ull, 0xE99C7026B45F7E41ull,
    0x3991D639835339F4ull, 0x9C845F8BBDF9283Bull, 0x1FF897FFDE05980Full,
    0xEF2F118B5A0A6D1Full, 0x6D367ECF27CB09B7ull, 0x4F463F669E5FEA2Dull,
    0x7527BAC7EBE5F17Bull, 0x3D0739F78A5292EAull, 0x6BFB5FB11F8D5D08ull,
    0x5603304600000000ull,
};

}  // namespace

bool TwoOverPiBit(int index) {
    // Bits above 1200 and below 17 are zero: the table the hardware reads ends
    // at bit 17, so a window that reaches past it reads zeros.
    if (index > 1200 || index < 17) return false;
    const int i = 1200 - index;
    return ((kTwoOverPi[static_cast<size_t>(i / 64)] >> (63 - (i % 64))) & 1ull) != 0ull;
}

uint64_t TrigPreopF64Bits(uint64_t s0_bits, uint32_t s1) {
    const uint32_t exponent = static_cast<uint32_t>((s0_bits >> 52u) & 0x7FFu);
    int shift = static_cast<int>(s1 & 0x1Fu) * 53;
    if (exponent > 1077u) shift += static_cast<int>(exponent) - 1077;
    // The 53-bit window the shift names, most significant bit first.
    uint64_t window = 0;
    for (int i = 0; i < 53; ++i) {
        if (TwoOverPiBit(1200 - shift - i)) window |= (1ull << (52 - i));
    }
    // The window is a whole 53-bit integer and 2^(-53-shift) is a power of two,
    // so the product is exact whenever it is representable at all.
    double value = std::ldexp(static_cast<double>(window), -53 - shift);
    if (exponent >= 1968u) value = std::ldexp(value, 128);
    uint64_t out = 0;
    std::memcpy(&out, &value, sizeof(out));
    return out;
}

std::array<uint32_t, 4> LdsAtomicsLaneDwords(uint32_t lane) {
    // The lane initializes its slot to its own number, so every returning
    // operation and every read-back has an answer distinct from its neighbours.
    return {lane, lane + 1u, 9u, lane};
}

uint32_t GlobalAtomicCounter(uint32_t lanes) {
    // Sum of lane + 1 over the lanes, in 32-bit wrapping arithmetic.
    uint32_t sum = 0;
    for (uint32_t lane = 0; lane < lanes; ++lane) sum += lane + 1u;
    return sum;
}

uint32_t LerpU8(uint32_t a, uint32_t b, uint32_t c) {
    // The eight-bit lerp: the first two sources multiplied and the third
    // brought in at bit 8, with the half-way rounding the form's 0x80 carries.
    const uint32_t x = a & 0xFFu;
    const uint32_t y = b & 0xFFu;
    const uint32_t z = c & 0xFFu;
    return (x * y + (z << 8u) + 0x80u) >> 8u;
}

uint32_t SatPkU8I16(uint32_t value) {
    // Both signed halves of the source saturated into the range a byte holds
    // and packed low half first.
    const auto sat = [](int32_t x) -> uint32_t {
        if (x < 0) return 0u;
        if (x > 255) return 255u;
        return static_cast<uint32_t>(x);
    };
    const int32_t lo = static_cast<int16_t>(value & 0xFFFFu);
    const int32_t hi = static_cast<int16_t>((value >> 16u) & 0xFFFFu);
    return sat(lo) | (sat(hi) << 8u);
}

uint32_t QuadMask32(uint32_t value) {
    // One bit per quad: the four bits a quad holds are ORed together, which is
    // the whole of the rule.  A source of 0xF answers the low bit alone and a
    // source of 0x11111111 answers all eight.
    uint32_t out = 0;
    for (uint32_t quad = 0; quad < 8u; ++quad) {
        if ((value & (0xFu << (4u * quad))) != 0u) out |= (1u << quad);
    }
    return out;
}

uint64_t BitReplicateB64B32(uint32_t value) {
    // Each bit of the source becomes a pair in the destination, so bit i is
    // written at 2i and 2i+1 and the 32 bits fill the 64-bit result.
    uint64_t out = 0;
    for (uint32_t bit = 0; bit < 32u; ++bit) {
        if (((value >> bit) & 1u) != 0u) out |= (static_cast<uint64_t>(3u) << (2u * bit));
    }
    return out;
}

BitScan FlbitI32(uint32_t value) {
    // The leading bits that hold the sign bit's value: for a positive source
    // they are the zeros above the highest set bit, and for a negative one the
    // ones above the highest clear bit.  A source of all zeros or all ones has
    // no bit that differs, which is the -1 the family reports.
    const uint32_t flip = (value & 0x80000000u) != 0u ? ~value : value;
    BitScan out{};
    if (flip == 0u) return out;
    uint32_t leading = 0;
    while (((flip >> (31u - leading)) & 1u) == 0u) ++leading;
    out.value = static_cast<int32_t>(leading);
    out.found = true;
    return out;
}

HwRegField DecodeHwRegField(uint16_t simm) {
    // The encoding's own packing: the id in the low four bits, the field's
    // offset in the next six, the width less one in the five above those, and
    // the sign-extension bit on top.
    HwRegField field{};
    field.id = simm & 0xFu;
    field.offset = (simm >> 4u) & 0x3Fu;
    field.size = (((simm >> 10u) & 0x1Fu) + 1u);
    field.sign_extend = ((simm >> 15u) & 1u) != 0u;
    return field;
}

uint32_t ReadHwRegField(uint32_t reg, const HwRegField& field) {
    // A field that runs off the register is read as the bits the register has:
    // the shift is still the offset the encoding names, and the mask covers
    // only what is left.
    if (field.offset >= 32u) return 0u;
    const uint32_t width = std::min<uint32_t>(field.size, 32u - field.offset);
    const uint32_t mask = (width == 32u) ? 0xFFFFFFFFu : ((1u << width) - 1u);
    uint32_t value = (reg >> field.offset) & mask;
    if (field.sign_extend && width < 32u && ((value >> (width - 1u)) & 1u) != 0u) {
        value |= ~mask;
    }
    return value;
}

uint32_t WriteHwRegField(uint32_t reg, const HwRegField& field, uint32_t value) {
    // The bits outside the named field keep the value the register had, which
    // is what makes the pair of a `s_getreg_b32` and a `s_setreg_b32` of the
    // same field a round trip.
    if (field.offset >= 32u) return reg;
    const uint32_t width = std::min<uint32_t>(field.size, 32u - field.offset);
    const uint32_t mask = ((width == 32u) ? 0xFFFFFFFFu : ((1u << width) - 1u)) << field.offset;
    return (reg & ~mask) | ((value << field.offset) & mask);
}

uint32_t InitialHwReg(HwReg reg, uint32_t sgprs, uint32_t vgprs, uint32_t lds_bytes) {
    // What the model starts each register at: the allocation the program was
    // launched with is what its own `s_getreg_b32` of the allocation reads, and
    // the mode register starts at its reset state - round to nearest even, no
    // denormal flushing, IEEE and DX10 clamp both on, which is the state a
    // shader compiled for D3D expects to find.  The rest are zero: the console
    // does not state them to the lifter, and a program that acts on one is
    // reading a value this lowering declares rather than one it found.
    switch (reg) {
        case HwReg::kMode:
            return (0x2u << 0u) |   // FP_ROUND: round to nearest even
                   (0x0u << 4u) |   // FP_DENORM: no flushing
                   (0x1u << 8u) |   // DX10_CLAMP
                   (0x1u << 9u);    // IEEE
        case HwReg::kGprAlloc:
            // The dword layout the ISA states: the group's SGPR count in the
            // low six bits and its VGPR count in the six above them.
            return ((sgprs / 8u) & 0x3Fu) | (((vgprs / 4u) & 0x3Fu) << 6u);
        case HwReg::kLdsAlloc:
            // The LDS size in a granularity of 128 dwords, and the allocation
            // that follows the one this program claims marked as unallocated.
            return ((lds_bytes / 512u) & 0x1FFu) | (1u << 31u);
        default:
            return 0u;
    }
}

uint32_t RelativeRegIndex(uint32_t base, uint32_t m0, uint32_t stride, uint32_t regs) {
    // The base register the operand names plus the index M0 carries, scaled by
    // the form's stride.  The answer is the register number itself, not one
    // folded back into the file: an answer at or past `regs` names a register
    // the program does not own, which the lowering answers with a zero.
    (void)regs;
    return base + m0 * stride;
}

namespace {

// The bits of the exponent field of a float as the wide integer the reference
// rules read, and the field the two ends of a format's range sit at.  The
// emitted code reads the same field with a shift and a mask.
int ExponentFieldF64(double x) {
    uint64_t bits = 0;
    std::memcpy(&bits, &x, sizeof(bits));
    return static_cast<int>((bits >> 52u) & 0x7FFu);
}

int ExponentFieldF32(float x) {
    uint32_t bits = 0;
    std::memcpy(&bits, &x, sizeof(bits));
    return static_cast<int>((bits >> 23u) & 0xFFu);
}

}  // namespace

ScaledQuotient DivScaleF64(double numerator, double denominator, double special) {
    ScaledQuotient out{};
    const double q = numerator / denominator;
    // The sequence's purpose is to keep the quotient's exponent inside the
    // format's normal range so the refinement steps keep their precision, so
    // the test is the exponent field itself: 0 and 1 are below the normal
    // range and the format's top two values are the quotient that overflowed
    // or the quotient that is not a number.  Only those are pulled; a third
    // source that is not zero enters the special path, which the carry alone
    // reports while an in-range quotient stays as it stands.
    const int field = ExponentFieldF64(q);
    const bool tiny = field < 2;
    const bool huge = field > 0x7FD;
    const bool want_scale = special != 0.0 || tiny || huge;
    if (!want_scale) {
        out.value = q;
        out.scaled = false;
        return out;
    }
    // A quotient that underflowed is pulled up and one that overflowed is
    // pulled down; the step that finishes the sequence reads the exponent back
    // off, so either way the value it produced is what the pair names.
    out.value = huge ? q * std::ldexp(1.0, -64)
                     : (tiny ? q * std::ldexp(1.0, 64) : q);
    out.scaled = true;
    return out;
}

ScaledQuotient DivScaleF32(float numerator, float denominator, float special) {
    ScaledQuotient out{};
    // The same rule over the single-precision range, and over single-precision
    // arithmetic: the division, the exponent test and the scaling are the ones
    // the lifted module emits in `float`, so a quotient that the division
    // itself overflows to infinity is reported here the way the module
    // reports it and not as a value computed at wider precision.
    const float q = numerator / denominator;
    const int field = ExponentFieldF32(q);
    const bool tiny = field < 2;
    const bool huge = field > 0xFD;
    const bool want_scale = special != 0.0f || tiny || huge;
    if (!want_scale) {
        out.value = static_cast<double>(q);
        out.scaled = false;
        return out;
    }
    const float pulled = huge ? q * std::ldexp(1.0f, -64)
                              : (tiny ? q * std::ldexp(1.0f, 64) : q);
    out.value = static_cast<double>(pulled);
    out.scaled = true;
    return out;
}

double DivFmasF64(double a, double b, double c, bool undo_scale) {
    const double product = a * b + c;
    return undo_scale ? product * std::ldexp(1.0, -64) : product;
}

float DivFmasF32(float a, float b, float c, bool undo_scale) {
    return static_cast<float>(DivFmasF64(a, b, c, undo_scale));
}

double DivFixupF64(double quotient, double denominator, double numerator) {
    // Where either operand is zero, subnormal, infinite or not a number the IEEE
    // division is the answer, exactly as the hardware's own special-case path
    // gives it.
    const int den_field = ExponentFieldF64(denominator);
    const int num_field = ExponentFieldF64(numerator);
    if (den_field == 0 || den_field == 0x7FF || num_field == 0 || num_field == 0x7FF) {
        return numerator / denominator;
    }
    // Otherwise the result keeps the mantissa the previous steps refined and
    // takes the exponent the numerator's less the denominator's less the
    // quotient's own, which is the scale the first step applied: over doubles
    // the bias cancels out of the three fields.
    int quotient_exp = 0;
    std::frexp(quotient, &quotient_exp);
    int num_exp = 0;
    int den_exp = 0;
    std::frexp(numerator, &num_exp);
    std::frexp(denominator, &den_exp);
    const int shift = num_exp - den_exp - quotient_exp + 1;
    const double scaled = std::ldexp(std::fabs(quotient), shift);
    const bool negative = std::signbit(numerator) != std::signbit(denominator);
    return negative ? -scaled : scaled;
}

float DivFixupF32(float quotient, float denominator, float numerator) {
    // The single-precision form reads the same exponents off its own fields, so
    // a quotient the scale step pulled into range comes back out of it.
    const int den_field = ExponentFieldF32(denominator);
    const int num_field = ExponentFieldF32(numerator);
    if (den_field == 0 || den_field == 0xFF || num_field == 0 || num_field == 0xFF) {
        return numerator / denominator;
    }
    int quotient_exp = 0;
    int num_exp = 0;
    int den_exp = 0;
    std::frexp(quotient, &quotient_exp);
    std::frexp(numerator, &num_exp);
    std::frexp(denominator, &den_exp);
    const int shift = num_exp - den_exp - quotient_exp + 1;
    const double scaled = std::ldexp(static_cast<double>(std::fabs(quotient)), shift);
    const bool negative = std::signbit(numerator) != std::signbit(denominator);
    return static_cast<float>(negative ? -scaled : scaled);
}

namespace {

// The bit pattern of a double and the double a bit pattern names: the f64 forms
// are lowered over their bits, so their reference rules are too.
double DoubleOfBits(uint64_t bits) {
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint64_t BitsOfDouble(double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

// The operand of a root form split into a significand in [1, 2) and the even
// power of two that was stripped from it, which is the shape the lowering's
// renormalization puts the operand in: the exponent field is replaced by the
// bias, and an odd exponent is made even by doubling the significand, so the
// scale on the way back is a whole power of two.  A denormal is lifted into the
// normal range by 2^600 first so one strip serves both cases; the signed zero,
// the infinities and the NaNs are handled by the caller.
struct SeedOperand {
    double significand = 1.0;
    int32_t exponent = 0;
};

SeedOperand SeedOperandOfF64(uint64_t bits) {
    SeedOperand out{};
    // A denormal is lifted into the normal range by 2^600 first (the smallest
    // denormal times 2^600 is still a normal double), so one exponent strip
    // serves both cases; the lift comes back off the exponent below.
    int32_t lift = 0;
    uint64_t operand = bits;
    if (((bits >> 52u) & 0x7FFu) == 0) {
        operand = BitsOfDouble(DoubleOfBits(bits) * std::ldexp(1.0, 600));
        lift = 600;
    }
    out.significand = DoubleOfBits((operand & 0x800FFFFFFFFFFFFFull) | (1023ull << 52u));
    out.exponent = static_cast<int32_t>((operand >> 52u) & 0x7FFu) - 1023 - lift;
    if ((out.exponent & 1) != 0) {
        out.significand *= 2.0;
        out.exponent -= 1;
    }
    return out;
}

// `bits` with `delta` added to its exponent field, which is how the lowering
// puts the scale back: the significand it steps is in [1, 4), so the result is
// in [1, 2) (or (0.5, 1]) and the adjusted field stays inside the normal range.
uint64_t AddToExponentField(uint64_t bits, int32_t delta) {
    const uint64_t sign = bits & 0x8000000000000000ull;
    const int32_t field = static_cast<int32_t>((bits >> 52u) & 0x7FFu) + delta;
    return sign | (static_cast<uint64_t>(field) << 52u) | (bits & 0x000FFFFFFFFFFFFFull);
}

}  // namespace

uint32_t FpClassBit(FpClass cls) {
    return 1u << static_cast<uint32_t>(cls);
}

FpClass FpClassOfF64(uint64_t bits) {
    const bool negative = (bits >> 63u) != 0;
    const uint64_t exponent_field = (bits >> 52u) & 0x7FFu;
    const uint64_t mantissa = bits & 0x000FFFFFFFFFFFFFull;
    if (exponent_field == 0x7FFu) {
        if (mantissa == 0) return negative ? FpClass::kNegInf : FpClass::kPosInf;
        // Bit 51 of the mantissa is the quiet bit, which is what separates the
        // two NaN classes; the sign does not.
        return (mantissa & (1ull << 51u)) != 0 ? FpClass::kQnan : FpClass::kSnan;
    }
    if (exponent_field == 0) {
        if (mantissa == 0) return negative ? FpClass::kNegZero : FpClass::kPosZero;
        return negative ? FpClass::kNegDenormal : FpClass::kPosDenormal;
    }
    return negative ? FpClass::kNegNormal : FpClass::kPosNormal;
}

bool ClassMaskMatchesF64(uint64_t bits, uint32_t mask) {
    return (mask & FpClassBit(FpClassOfF64(bits))) != 0;
}

uint64_t LdexpF64(uint64_t bits, int32_t exponent) {
    const uint64_t sign = bits & 0x8000000000000000ull;
    const uint64_t exponent_field = (bits >> 52u) & 0x7FFu;
    const uint64_t mantissa = bits & 0x000FFFFFFFFFFFFFull;
    // A zero or a denormal has no exponent to add the scale to, and an infinity
    // or a NaN is the value it is however it is scaled: each comes back as it
    // stands.
    if (exponent_field == 0 || exponent_field == 0x7FFu) return bits;
    const int64_t scaled = static_cast<int64_t>(exponent_field) + static_cast<int64_t>(exponent);
    if (scaled >= 0x7FF) return sign | 0x7FF0000000000000ull;
    // A result below the normal range is flushed to zero rather than made a
    // denormal: the gradual underflow is the one gap this rule keeps.
    if (scaled <= 0) return sign;
    return sign | (static_cast<uint64_t>(scaled) << 52u) | mantissa;
}

uint64_t SqrtF64Bits(uint64_t bits) {
    // The square root of either zero is that zero.
    if ((bits & 0x7FFFFFFFFFFFFFFFull) == 0) return bits;
    if (((bits >> 52u) & 0x7FFu) == 0x7FFu) {
        // An infinity's root is itself except for the negative one, which has
        // none and answers the quiet NaN; a NaN answers itself, quieted.
        return (bits >> 63u) != 0 ? 0x7FF8000000000000ull : bits;
    }
    // The root of a negative value is the NaN that says so; the sign of a zero
    // was answered above, and -inf above that.
    if ((bits >> 63u) != 0) return 0x7FF8000000000000ull;
    const SeedOperand operand = SeedOperandOfF64(bits);
    // The f32 seed, then one Newton-Raphson step in double.
    const double y0 = static_cast<double>(std::sqrt(static_cast<float>(operand.significand)));
    const double y1 = 0.5 * (y0 + operand.significand / y0);
    return AddToExponentField(BitsOfDouble(y1), operand.exponent / 2);
}

uint64_t RsqF64Bits(uint64_t bits) {
    if ((bits & 0x7FFFFFFFFFFFFFFFull) == 0) {
        // 1 / sqrt(±0) is ±inf; the sign of the answer is the operand's.
        return (bits & 0x8000000000000000ull) | 0x7FF0000000000000ull;
    }
    if (((bits >> 52u) & 0x7FFu) == 0x7FFu) {
        // 1 / sqrt(+inf) is +0; -inf and a NaN of either sign answer the quiet
        // NaN, since only an infinity has a zero reciprocal root.
        const bool nan = (bits & 0x000FFFFFFFFFFFFFull) != 0;
        return ((bits >> 63u) != 0 || nan) ? 0x7FF8000000000000ull : 0ull;
    }
    if ((bits >> 63u) != 0) return 0x7FF8000000000000ull;
    const SeedOperand operand = SeedOperandOfF64(bits);
    // The f32 reciprocal-square-root seed, then the reciprocal step:
    // y1 = y0 * (1.5 - 0.5 * x * y0 * y0).
    const float seed = 1.0f / std::sqrt(static_cast<float>(operand.significand));
    const double y0 = static_cast<double>(seed);
    const double y1 = y0 * (1.5 - 0.5 * operand.significand * y0 * y0);
    return AddToExponentField(BitsOfDouble(y1), -operand.exponent / 2);
}

uint32_t D16MergeHalf(uint32_t old_dword, uint32_t value, bool high) {
    const uint32_t bits = value & 0xFFFFu;
    const uint32_t placed = high ? (bits << 16u) : bits;
    const uint32_t keep = high ? 0x0000FFFFu : 0xFFFF0000u;
    return (old_dword & keep) | placed;
}

uint32_t D16StoreBits(uint32_t source, uint32_t bytes, bool high) {
    const uint32_t shifted = high ? (source >> 16u) : source;
    const uint32_t width = (1u << (8u * bytes)) - 1u;
    return shifted & width;
}

uint32_t DsWrapRtnB32(uint32_t old_bits, uint32_t down, uint32_t up) {
    // The wrap rule the ISA states: at or above the subtract operand the count
    // comes down by it, below it the add operand takes it up.  `ds_wrap_rtn_b32`
    // is an atomic read-modify-write, so the destination is `old_bits` and this
    // states only what the block is left holding.
    return (old_bits >= down) ? (old_bits - down) : (old_bits + up);
}

uint32_t DsAppendCount(uint32_t old_bits, uint32_t active, bool append) {
    // The counter the wave's active lanes move.  The two ends of the dword stop
    // it rather than wrapping it, which is the same saturation the 32-bit
    // `ds_inc_u32`/`ds_dec_u32` forms have.
    if (append) {
        return (active > (UINT32_MAX - old_bits)) ? UINT32_MAX : (old_bits + active);
    }
    return (active > old_bits) ? 0u : (old_bits - active);
}

DsBvhStackResult DsBvhStackStep(DsBvhStackForm form, uint32_t addr, uint32_t data0,
                                const uint32_t* data1, uint8_t data1_count,
                                uint8_t offset0, uint8_t offset1,
                                uint32_t* lds, uint32_t lds_dwords) {
    // The model `rdna2_isa.h` states: the two address layouts the later ISAs
    // give these forms, the short-stack wrap at the size the instruction's
    // OFFSET fields carry, the DATA_VALID push run, the return-or-pop step and
    // the two-pop form's second pop, and the RDNA4 status fields written back
    // with the updated address.  Every slot access is bounded by the declared
    // LDS block: a slot at or past `lds_dwords` answers zero on a read and is
    // dropped on a write, never folded onto dword 0.  The lowering applies the
    // same rule over DXIL values.
    const bool rdna4 = form != DsBvhStackForm::kRtnB32;
    const uint8_t pushes = (form == DsBvhStackForm::kRtnB32 ||
                            form == DsBvhStackForm::kPush4Pop1B32)
                               ? 3u
                               : 7u;
    const bool second_pop = (form == DsBvhStackForm::kPush8Pop2B64);
    if (data1 == nullptr || data1_count == 0u) {
        DsBvhStackResult out{};
        out.new_addr = addr;
        return out;
    }

    uint32_t base = 0;
    uint32_t index = 0;  // dword slot within the lane's ring
    uint32_t capacity = 0;
    if (rdna4) {
        base = (addr >> 15u) & 0x3FFFu;
        index = (addr >> 10u) & 0x1Fu;
        const uint32_t size = static_cast<uint32_t>(offset0) & 0x1Fu;
        capacity = (size == 0u) ? 32u : size;
    } else {
        // RDNA3 layout: the base is the dword index at ADDR[31:18], the index
        // is the 16-bit byte offset at ADDR[15:0], so its dword slot is
        // (ADDR & 0xFFFF) >> 2.  Bits 17:16 are carried through untouched.
        // OFFSET1[5:4] selects the short-stack size: 0 is 8 dwords, 1 is 16,
        // 2 is 32 and 3 is 64.
        base = addr >> 18u;
        index = (addr & 0xFFFFu) >> 2u;
        capacity = 8u << ((static_cast<uint32_t>(offset1) >> 4u) & 0x3u);
    }
    // The ring keeps its index inside [0, capacity): an incoming index past
    // the bound wraps onto the ring before the first access.
    index %= capacity;

    uint32_t valid_entries = 0;
    uint32_t entries_to_tlas = 0;
    uint32_t has_overflowed = 0;
    uint32_t blas_to_tlas_pop = 0;
    if (rdna4) {
        valid_entries = addr & 0x1Fu;
        entries_to_tlas = (addr >> 5u) & 0x1Fu;
        has_overflowed = (addr >> 30u) & 1u;
        blas_to_tlas_pop = (addr >> 31u) & 1u;
    }
    const uint32_t valid_limit = (capacity > 31u) ? 31u : capacity;

    const auto load = [&](uint32_t slot) -> uint32_t {
        const uint32_t at = base + slot;
        return (lds != nullptr && at < lds_dwords) ? lds[at] : 0u;
    };
    const auto store = [&](uint32_t slot, uint32_t value) {
        const uint32_t at = base + slot;
        if (lds != nullptr && at < lds_dwords) lds[at] = value;
    };
    const auto advance = [&](uint32_t& slot) {
        slot = (slot + 1u == capacity) ? 0u : (slot + 1u);
    };
    const auto retreat = [&](uint32_t& slot) {
        slot = (slot == 0u) ? (capacity - 1u) : (slot - 1u);
    };
    const auto note_push = [&]() {
        if (!rdna4) return;
        if (valid_entries >= valid_limit) {
            has_overflowed = 1u;
        } else {
            valid_entries += 1u;
        }
    };
    const auto note_pop = [&]() {
        if (!rdna4) return;
        if (valid_entries > 0u) valid_entries -= 1u;
        const bool crossed = (entries_to_tlas == 1u);
        if (entries_to_tlas > 0u) entries_to_tlas -= 1u;
        blas_to_tlas_pop = crossed ? 1u : 0u;
    };
    const auto valid = [&](uint32_t value) -> bool {
        if (value == kDsBvhInvalidNode) return false;
        return !(data0 != kDsBvhInvalidNode && value == data0);
    };
    // Note: the end-of-run test below is `value == data0` on its own, so when
    // DATA0 is INVALID_NODE an INVALID_NODE entry both fails `valid` and ends
    // the push run.  The lowering repeats that pair of tests exactly.

    bool keep = true;
    for (uint8_t i = 0; i < pushes && i < data1_count; ++i) {
        const uint32_t value = data1[i];
        if (!keep) continue;
        if (valid(value)) {
            note_push();
            store(index, value);
            advance(index);
        } else if (value == data0) {
            // An entry that matches the last visited node ends the push run:
            // nothing after it is pushed.
            keep = false;
        }
    }

    DsBvhStackResult out{};
    const uint32_t last = data1[data1_count - 1u];
    if (valid(last)) {
        out.returned0 = last;
    } else {
        // The pop retreats the ring, then reads the slot and overwrites it
        // with INVALID_NODE.  On both layouts the retreat wraps at the
        // capacity, so a full stack whose index sits at zero pops its last
        // slot; a pop on an empty stack wraps the same way and answers what
        // the last slot holds.
        retreat(index);
        note_pop();
        out.returned0 = load(index);
        store(index, kDsBvhInvalidNode);
    }

    if (second_pop) {
        // The second pop: the next slot is popped only when the value it
        // holds is itself valid.  The RDNA4 ISA leaves the upper dword
        // unspecified when the attempt fails; the model answers INVALID_NODE.
        uint32_t candidate = index;
        retreat(candidate);
        const uint32_t value = load(candidate);
        if (valid(value)) {
            note_pop();
            out.returned1 = value;
            store(candidate, kDsBvhInvalidNode);
            index = candidate;
        } else {
            out.returned1 = kDsBvhInvalidNode;
        }
    }

    if (rdna4) {
        if (entries_to_tlas > valid_entries) entries_to_tlas = valid_entries;
        const uint32_t has_tlas_in_stack = (entries_to_tlas != 0u) ? 1u : 0u;
        const uint32_t base_kept = addr & (0x3FFFu << 15u);
        out.new_addr = base_kept |
                       ((index & 0x1Fu) << 10u) |
                       ((entries_to_tlas & 0x1Fu) << 5u) |
                       (valid_entries & 0x1Fu) |
                       (has_tlas_in_stack << 29u) |
                       ((has_overflowed & 1u) << 30u) |
                       ((blas_to_tlas_pop & 1u) << 31u);
    } else {
        // Writeback of the RDNA3 index into ADDR[15:0]; bits 31:16, including
        // the stack-size bits 17:16, are carried through from the incoming
        // address.
        const uint32_t cleared = addr & 0xFFFF0000u;
        out.new_addr = cleared | ((index & 0x3FFFu) << 2u);
    }
    return out;
}

DecodedFields DecodeFields(const Instruction& inst, uint8_t wave_size) {
    const uint8_t lanes = (wave_size == 32) ? 1 : 2;
    const std::string_view name = inst.name ? std::string_view(inst.name) : std::string_view{};
    auto w = [&](size_t i) -> uint32_t { return i < inst.words.size() ? inst.words[i] : 0u; };
    const uint32_t w0 = w(0);
    const uint32_t w1 = w(1);
    auto bit = [](uint32_t word, uint32_t n) -> bool { return ((word >> n) & 1u) != 0u; };
    auto make_cache = [](bool glc, bool slc, bool dlc) -> Cache { return Cache{glc, slc, dlc}; };

    switch (inst.encoding) {
        case Encoding::Sop2:
        case Encoding::Sop1:
        case Encoding::Sopc: {
            const auto [dst_dw, src0_dw, src1_dw] = SaluDwords(name);
            const Operand sdst = Operand::Scalar(static_cast<uint8_t>((w0 >> 16) & 0x7Fu), dst_dw);
            auto ssrc = [&](uint32_t shift, uint8_t dw) -> Operand {
                return SourceOperand((w0 >> shift) & 0xFFu, dw, w1);
            };
            SopFields sop{};
            if (inst.encoding == Encoding::Sop2) {
                sop.dst = sdst;
                sop.src = {ssrc(0, src0_dw), ssrc(8, src1_dw)};
            } else if (inst.encoding == Encoding::Sopc) {
                sop.src = {ssrc(0, src0_dw), ssrc(8, src1_dw)};
            } else {
                if (name == "s_getpc_b64") {
                    sop.dst = sdst;
                } else if (name == "s_setpc_b64" || name == "s_rfe_b64") {
                    sop.src = {ssrc(0, src0_dw)};
                } else {
                    sop.dst = sdst;
                    sop.src = {ssrc(0, src0_dw)};
                }
            }
            return sop;
        }
        case Encoding::Sopk: {
            const uint8_t dw = static_cast<uint8_t>(1u + (name == "s_call_b64" ? 1u : 0u));
            const Operand sdst = Operand::Scalar(static_cast<uint8_t>((w0 >> 16) & 0x7Fu), dw);
            SopFields sop{};
            sop.imm = static_cast<uint16_t>(w0 & 0xFFFFu);
            if (name == "s_setreg_imm32_b32") {
                sop.src = {Operand::Literal(w1)};
            } else if (name == "s_version") {
                // no dst or src
            } else if (StartsWith(name, "s_cmpk_") || StartsWith(name, "s_waitcnt_") ||
                       name == "s_setreg_b32") {
                sop.src = {sdst};
            } else {
                sop.dst = sdst;
            }
            return sop;
        }
        case Encoding::Sopp: {
            return SoppFields{static_cast<uint16_t>(w0 & 0xFFFFu)};
        }
        case Encoding::Smem: {
            const uint8_t sdata = static_cast<uint8_t>((w0 >> 6) & 0x7Fu);
            const bool probe = (name == "s_atc_probe" || name == "s_atc_probe_buffer");
            SmemFields smem{};
            if (probe) {
                smem.data = Operand::Literal(sdata);
            } else if (name == "s_gl1_inv" || name == "s_dcache_inv" || name == "s_dcache_wb" ||
                       StartsWith(name, "s_dcache_discard")) {
                // no data operand
            } else if (name == "s_memtime" || name == "s_memrealtime") {
                smem.data = Operand::Scalar(sdata, 2);
            } else {
                smem.data = Operand::Scalar(sdata, DataDwords(name));
            }
            const uint8_t base_dw = static_cast<uint8_t>(
                2u + 2u * ((StartsWith(name, "s_buffer_") || name == "s_atc_probe_buffer") ? 1u : 0u));
            smem.base = Operand::Scalar(static_cast<uint8_t>((w0 & 0x3Fu) << 1), base_dw);
            smem.offset = static_cast<int32_t>(w1 << 11) >> 11;
            smem.soffset = Operand::Scalar(static_cast<uint8_t>(w1 >> 25), 1);
            smem.cache = probe ? Cache{} : make_cache(bit(w0, 16), false, bit(w0, 14));
            return smem;
        }
        case Encoding::Vop1:
        case Encoding::Vop2:
        case Encoding::Vopc:
        case Encoding::Vop3:
        case Encoding::Vop3p:
            return DecodeValuFields(inst, name, lanes);
        case Encoding::Vintrp: {
            const uint8_t vsrc = static_cast<uint8_t>(w0 & 0xFFu);
            VintrpFields vintrp{};
            vintrp.dst = Operand::Vector(static_cast<uint8_t>((w0 >> 18) & 0xFFu), 1);
            vintrp.src = (name == "v_interp_mov_f32") ? Operand::Const(vsrc) : Operand::Vector(vsrc, 1);
            vintrp.attr = Operand::Attr(
                static_cast<uint8_t>((w0 >> 10) & 0x3Fu),
                static_cast<uint8_t>((w0 >> 8) & 3u),
                false);
            return vintrp;
        }
        case Encoding::Ds: {
            const uint8_t ty = DataDwords(name);
            const bool pair = IsDsPair(name);
            const bool bvh_stack = IsDsBvhStack(name);
            const bool returns = Contains(name, "read") || Contains(name, "_rtn") ||
                                 name == "ds_swizzle_b32" || name == "ds_permute_b32" ||
                                 name == "ds_bpermute_b32" || name == "ds_append" ||
                                 name == "ds_consume" || name == "ds_ordered_count";
            const bool no_addr = StartsWith(name, "ds_gws") || Contains(name, "addtid") ||
                                 name == "ds_nop" || name == "ds_append" || name == "ds_consume";
            uint8_t data_count = 1;
            if (Contains(name, "read") || Contains(name, "src2") ||
                name == "ds_swizzle_b32" || name == "ds_nop" || name == "ds_append" ||
                name == "ds_consume" || name == "ds_ordered_count" || name == "ds_gws_sema_v" ||
                name == "ds_gws_sema_p" || name == "ds_gws_sema_release_all") {
                data_count = 0;
            } else if (pair || Contains(name, "cmpst") || Contains(name, "mskor") ||
                       name == "ds_wrap_rtn_b32") {
                data_count = 2;
            }
            DsFields ds{};
            if (returns) {
                // The BVH stack forms are their own shape: the push-4 forms
                // return one dword and the two-pop form returns a pair, while
                // the generic rule below would read `ty` from the name token.
                uint8_t dst_dwords = static_cast<uint8_t>(ty * (1u + (pair ? 1u : 0u)));
                if (bvh_stack) {
                    dst_dwords = (name == "ds_bvh_stack_push8_pop2_rtn_b64") ? 2u : 1u;
                }
                ds.dst = Operand::Vector(static_cast<uint8_t>(w1 >> 24), dst_dwords);
            }
            if (!no_addr) {
                ds.addr = Operand::Vector(static_cast<uint8_t>(w1 & 0xFFu), 1);
            }
            if (bvh_stack) {
                // DATA0 is the last visited node pointer (one dword); DATA1 is
                // the four or eight dwords the form pushes and returns from.
                const uint8_t data1_dwords =
                    (name == "ds_bvh_stack_push8_pop1_rtn_b32" ||
                     name == "ds_bvh_stack_push8_pop2_rtn_b64")
                        ? 8u
                        : 4u;
                ds.data.push_back(
                    Operand::Vector(static_cast<uint8_t>((w1 >> 8) & 0xFFu), 1u));
                ds.data.push_back(
                    Operand::Vector(static_cast<uint8_t>((w1 >> 16) & 0xFFu), data1_dwords));
            } else {
                for (uint8_t i = 0; i < data_count; ++i) {
                    ds.data.push_back(Operand::Vector(
                        static_cast<uint8_t>((w1 >> (8u + 8u * i)) & 0xFFu), ty));
                }
            }
            ds.offset0 = static_cast<uint8_t>(w0 & 0xFFu);
            ds.offset1 = static_cast<uint8_t>((w0 >> 8) & 0xFFu);
            ds.gds = bit(w0, 17);
            return ds;
        }
        case Encoding::Mubuf:
        case Encoding::Mtbuf: {
            const bool offen = bit(w0, 12);
            const bool idxen = bit(w0, 13);
            const bool tfe = bit(w1, 23);
            const bool mtbuf = (inst.encoding == Encoding::Mtbuf);
            BufferFields buf{};
            if (!EndsWith(name, "_inv")) {
                buf.data = Operand::Vector(
                    static_cast<uint8_t>((w1 >> 8) & 0xFFu),
                    static_cast<uint8_t>(DataDwords(name) + (tfe ? 1u : 0u)));
            }
            buf.addr = Operand::Vector(
                static_cast<uint8_t>(w1 & 0xFFu),
                static_cast<uint8_t>(1u + ((offen && idxen) ? 1u : 0u)));
            buf.rsrc = Operand::Scalar(static_cast<uint8_t>(((w1 >> 16) & 0x1Fu) << 2), 4);
            buf.soffset = SourceOperand(w1 >> 24, 1, 0);
            buf.offset = static_cast<uint16_t>(w0 & 0xFFFu);
            buf.offen = offen;
            buf.idxen = idxen;
            if (mtbuf) {
                buf.format = static_cast<uint8_t>((w0 >> 19) & 0x7Fu);
            }
            buf.lds = !mtbuf && bit(w0, 16);
            buf.tfe = tfe;
            buf.cache = make_cache(bit(w0, 14), bit(w1, 22), bit(w0, 15));
            return buf;
        }
        case Encoding::Mimg: {
            const uint8_t dim = static_cast<uint8_t>((w0 >> 3) & 7u);
            const uint8_t dmask = static_cast<uint8_t>((w0 >> 8) & 0xFu);
            const bool a16 = bit(w1, 30);
            const bool d16 = bit(w1, 31);
            const bool r128 = bit(w0, 15);
            const bool tfe = bit(w0, 16);
            const bool lwe = bit(w0, 17);
            const uint8_t data = MimgDataDwords(name, dmask, d16);

            const uint8_t count = ImageAddrDwords(name, dim, a16);
            ImageFields img{};
            img.data = Operand::Vector(
                static_cast<uint8_t>((w1 >> 8) & 0xFFu),
                static_cast<uint8_t>(data + ((tfe || lwe) ? 1u : 0u)));
            if (((w0 >> 1) & 3u) == 0u) {
                img.addr.push_back(Operand::Vector(static_cast<uint8_t>(w1 & 0xFFu), count));
            } else {
                for (uint8_t i = 0; i < count; ++i) {
                    if (i == 0) {
                        img.addr.push_back(Operand::Vector(static_cast<uint8_t>(w1 & 0xFFu), 1));
                    } else {
                        const uint32_t extra = w(2u + (i - 1u) / 4u);
                        const uint8_t reg = static_cast<uint8_t>((extra >> (8u * ((i - 1u) % 4u))) & 0xFFu);
                        img.addr.push_back(Operand::Vector(reg, 1));
                    }
                }
            }
            const bool sampled = StartsWith(name, "image_sample") ||
                                 StartsWith(name, "image_gather4") ||
                                 StartsWith(name, "image_gather8h") ||
                                 StartsWith(name, "image_get_lod");
            img.rsrc = Operand::Scalar(static_cast<uint8_t>(((w1 >> 16) & 0x1Fu) << 2), r128 ? 4 : 8);
            if (sampled) {
                img.sampler = Operand::Scalar(static_cast<uint8_t>(((w1 >> 21) & 0x1Fu) << 2), 4);
            }
            img.dmask = dmask;
            img.dim = dim;
            img.unorm = bit(w0, 12);
            img.r128 = r128;
            img.a16 = a16;
            img.d16 = d16;
            img.tfe = tfe;
            img.lwe = lwe;
            img.cache = make_cache(bit(w0, 13), bit(w0, 25), bit(w0, 7));
            return img;
        }
        case Encoding::Flat:
        case Encoding::Global:
        case Encoding::Scratch: {
            const uint8_t saddr = static_cast<uint8_t>((w1 >> 16) & 0x7Fu);
            const bool glc = bit(w0, 16);
            const uint8_t n = DataDwords(name);
            const bool load = Contains(name, "_load_");
            const bool atomic = Contains(name, "_atomic_");
            const uint8_t ret = (atomic && Contains(name, "cmpswap")) ? static_cast<uint8_t>(n / 2u) : n;

            FlatFields flat{};
            if (load || (atomic && glc)) {
                flat.dst = Operand::Vector(static_cast<uint8_t>(w1 >> 24), ret);
            }
            if (inst.encoding == Encoding::Flat) {
                flat.addr = Operand::Vector(static_cast<uint8_t>(w1 & 0xFFu), 2);
            } else if (inst.encoding == Encoding::Global) {
                flat.addr = Operand::Vector(
                    static_cast<uint8_t>(w1 & 0xFFu),
                    static_cast<uint8_t>(1u + (saddr == kOperandNull ? 1u : 0u)));
            } else if (saddr == kOperandNull) {
                flat.addr = Operand::Vector(static_cast<uint8_t>(w1 & 0xFFu), 1);
            }
            if (!load) {
                flat.data = Operand::Vector(static_cast<uint8_t>((w1 >> 8) & 0xFFu), n);
            }
            if (inst.encoding != Encoding::Flat) {
                flat.saddr = Operand::Scalar(
                    saddr,
                    static_cast<uint8_t>(1u + (inst.encoding == Encoding::Global ? 1u : 0u)));
            }
            flat.offset = (inst.encoding == Encoding::Flat)
                              ? static_cast<int16_t>(w0 & 0x7FFu)
                              : static_cast<int16_t>(static_cast<int16_t>(w0 << 4) >> 4);
            flat.lds = bit(w0, 13);
            flat.cache = make_cache(glc, bit(w0, 17), bit(w0, 12));
            return flat;
        }
        case Encoding::Exp: {
            const bool compr = bit(w0, 10);
            ExpFields exp{};
            exp.target = static_cast<uint8_t>((w0 >> 4) & 0x3Fu);
            for (uint32_t i = 0; i < 4; ++i) {
                if (bit(w0, i)) {
                    const uint32_t slot = compr ? (i / 2u) : i;
                    exp.src[i] = Operand::Vector(static_cast<uint8_t>((w1 >> (8u * slot)) & 0xFFu), 1);
                }
            }
            exp.compr = compr;
            exp.done = bit(w0, 11);
            exp.vm = bit(w0, 12);
            return exp;
        }
    }
    return SoppFields{};
}

}  // namespace blackwall::rdna2
