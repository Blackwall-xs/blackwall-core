#include "blackwall/gpu/rdna2_isa.h"
#include "rdna2_opcodes.h"

#include <algorithm>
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
        case Encoding::Vop3:
            if (opcode < 0x100u) return BinarySearchOpcode(VOPC, VOPC_COUNT, opcode);
            if (opcode < 0x140u) return BinarySearchOpcode(VOP2, VOP2_COUNT, static_cast<uint16_t>(opcode - 0x100u));
            if (opcode >= 0x180u && opcode < 0x200u)
                return BinarySearchOpcode(VOP1, VOP1_COUNT, static_cast<uint16_t>(opcode - 0x180u));
            return BinarySearchOpcode(VOP3, VOP3_COUNT, opcode);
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
            } else if (inst.encoding == Encoding::Sop1 && nm == "s_setpc_b64") {
                if (ResolveFarJump(found, inst, size, branch_target)) {
                    fk = FlowKind::Jump;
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

}  // namespace blackwall::rdna2
