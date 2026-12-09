// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_ir.h"

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>
#include <vector>

namespace blackwall::rdna2 {

namespace {

constexpr size_t kNumRegs = 513;  // 256 SGPRs + 1 SCC + 256 VGPRs
constexpr size_t kRegWords = (kNumRegs + 63u) / 64u;
using RegSet = std::array<uint64_t, kRegWords>;

size_t RegIndex(Reg r) {
    switch (r.kind) {
        case Reg::Kind::S: return r.index;
        case Reg::Kind::Scc: return 256u;
        case Reg::Kind::V: return 257u + r.index;
    }
    return 0;
}

Reg RegAt(size_t idx) {
    if (idx < 256u) return Reg::S(static_cast<uint8_t>(idx));
    if (idx == 256u) return Reg::Scc();
    return Reg::V(static_cast<uint8_t>(idx - 257u));
}

void RegSetInsert(RegSet& set, Reg r) {
    const size_t idx = RegIndex(r);
    set[idx / 64u] |= (1ULL << (idx % 64u));
}

bool RegSetContains(const RegSet& set, Reg r) {
    const size_t idx = RegIndex(r);
    return (set[idx / 64u] & (1ULL << (idx % 64u))) != 0ULL;
}

template <typename Fn>
void RegSetForEach(const RegSet& set, Fn&& fn) {
    for (size_t w = 0; w < kRegWords; ++w) {
        uint64_t bits = set[w];
        while (bits != 0ULL) {
            unsigned long bit = 0;
#if defined(_MSC_VER)
            _BitScanForward64(&bit, bits);
#else
            bit = static_cast<unsigned long>(__builtin_ctzll(bits));
#endif
            fn(RegAt(w * 64u + bit));
            bits &= (bits - 1ULL);
        }
    }
}

bool StartsWith(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool Contains(std::string_view hay, std::string_view needle) {
    return hay.find(needle) != std::string_view::npos;
}

bool IsDroppedInst(std::string_view name) {
    static constexpr const char* kDropped[] = {
        "s_nop", "s_waitcnt", "s_waitcnt_vscnt", "s_waitcnt_vmcnt",
        "s_waitcnt_expcnt", "s_waitcnt_lgkmcnt", "s_waitcnt_depctr",
        "s_wait_idle", "s_inst_prefetch", "s_clause", "s_setprio",
        "s_sleep", "s_ttracedata", "s_ttracedata_imm",
        "s_incperflevel", "s_decperflevel",
        "v_nop", "v_pipeflush", "v_clrexcp",
    };
    for (const char* d : kDropped) {
        if (name == d) return true;
    }
    return false;
}

/// Whether `name` writes one 16-bit half of its destination VGPR and keeps
/// the other half (Batch 1F).  The IR records the destination as a read then,
/// so the lowering can put the result beside the half that stays.
bool WritesHalf(std::string_view name) {
    static constexpr const char* kHalf[] = {
        "v_add_f16", "v_sub_f16", "v_subrev_f16", "v_mul_f16", "v_max_f16",
        "v_min_f16", "v_fma_f16", "v_fmac_f16", "v_mad_f16", "v_max3_f16",
        "v_min3_f16", "v_med3_f16", "v_rcp_f16", "v_sqrt_f16", "v_rsq_f16",
        "v_log_f16", "v_exp_f16", "v_fract_f16", "v_trunc_f16", "v_floor_f16",
        "v_ceil_f16", "v_rndne_f16", "v_sin_f16", "v_cos_f16",
        "v_cvt_f16_u16", "v_cvt_f16_i16", "v_cvt_u16_f16", "v_cvt_i16_f16",
        "v_cvt_norm_i16_f16", "v_cvt_norm_u16_f16",
        "v_add_nc_u16", "v_sub_nc_u16", "v_mul_lo_u16", "v_lshlrev_b16",
        "v_lshrrev_b16", "v_ashrrev_i16", "v_max_u16", "v_max_i16", "v_min_u16",
        "v_min_i16", "v_add_nc_i16", "v_sub_nc_i16", "v_mad_u16", "v_mad_i16",
        "v_fma_mixlo_f16", "v_fma_mixhi_f16",
    };
    for (const char* n : kHalf) {
        if (name == n) return true;
    }
    return false;
}

/// Whether `name` adds to the value its destination already holds, so the
/// destination is one of the form's inputs (the VOP2 accumulator products and
/// the packed one of the same shape).  The IR records the destination as a read
/// then, which is what lets the lowering name the value it accumulates into.
bool ReadsDestination(std::string_view name) {
    static constexpr const char* kAccumulator[] = {
        "v_mac_f32", "v_fmac_f32", "v_mac_legacy_f32", "v_pk_fmac_f16",
    };
    for (const char* n : kAccumulator) {
        if (name == n) return true;
    }
    return false;
}

bool WritesScc(Encoding enc, std::string_view name) {
    if (enc == Encoding::Sopc) return true;
    if (enc == Encoding::Sopk) {
        return StartsWith(name, "s_cmpk_") || name == "s_addk_i32";
    }
    if (Contains(name, "saveexec") || Contains(name, "wrexec")) return true;
    const size_t first = name.find('_');
    if (first == std::string_view::npos) return false;
    const size_t second = name.find('_', first + 1);
    const std::string_view stem = (second == std::string_view::npos)
                                      ? name.substr(first + 1)
                                      : name.substr(first + 1, second - first - 1);
    static constexpr const char* kSccStems[] = {
        "add", "sub", "addc", "subb", "min", "max", "and", "or", "xor",
        "andn2", "orn2", "nand", "nor", "xnor", "lshl", "lshr", "ashr",
        "bfe", "absdiff", "lshl1", "lshl2", "lshl3", "lshl4", "not",
        "wqm", "bcnt0", "bcnt1", "quadmask", "abs",
    };
    for (const char* s : kSccStems) {
        if (stem == s) return true;
    }
    return false;
}

bool AddOperandRegs(const Operand& op, uint8_t lanes, std::vector<Reg>& out) {
    switch (op.kind) {
        case Operand::Kind::Scalar: {
            if (op.code == kOperandNull) return true;
            const uint16_t end = static_cast<uint16_t>(op.code) + static_cast<uint16_t>(op.dwords);
            const uint16_t limit = (op.code < kRegParked) ? 128u : 256u;
            if (end > limit) return false;
            for (uint16_t c = op.code; c < end; ++c) {
                out.push_back(Reg::S(static_cast<uint8_t>(c)));
            }
            return true;
        }
        case Operand::Kind::Vector: {
            const uint16_t end = static_cast<uint16_t>(op.code) + static_cast<uint16_t>(op.dwords);
            if (end > 256u) return false;
            for (uint16_t r = op.code; r < end; ++r) {
                out.push_back(Reg::V(static_cast<uint8_t>(r)));
            }
            return true;
        }
        case Operand::Kind::Const: {
            if (op.code == 251u) {
                for (uint8_t i = 0; i < lanes; ++i) out.push_back(Reg::S(kOperandVcc + i));
            } else if (op.code == 252u) {
                for (uint8_t i = 0; i < lanes; ++i) out.push_back(Reg::S(kOperandExec + i));
            } else if (op.code == 253u) {
                out.push_back(Reg::Scc());
            } else if (op.code == 254u) {
                out.push_back(Reg::S(kRegM0));
            }
            return true;
        }
        case Operand::Kind::Literal:
        case Operand::Kind::Attr:
            return true;
    }
    return true;
}

Operand AtomicResultOperand(const Operand& data, std::string_view name) {
    if (data.kind == Operand::Kind::Vector && Contains(name, "cmpswap")) {
        return Operand::Vector(data.code, static_cast<uint8_t>(data.dwords / 2u));
    }
    return data;
}

Status ComputeEffects(
    const Instruction& inst,
    const DecodedFields& fields,
    std::string_view name,
    uint8_t lanes,
    uint16_t vgprs,
    bool& out_dropped,
    std::vector<Reg>& out_reads,
    std::vector<Reg>& out_writes) {
    out_reads.clear();
    out_writes.clear();
    if (IsDroppedInst(name)) {
        out_dropped = true;
        return Status::Ok();
    }
    out_dropped = false;

    auto add_regs = [&](const Operand& op, std::vector<Reg>& dst) -> Status {
        if (!AddOperandRegs(op, lanes, dst)) {
            return Status::Error(StatusCode::ShaderError, "Register range out of bounds");
        }
        return Status::Ok();
    };

    const bool is_vector =
        !std::holds_alternative<SopFields>(fields) &&
        !std::holds_alternative<SoppFields>(fields) &&
        !std::holds_alternative<SmemFields>(fields);

    if (const auto* sop = std::get_if<SopFields>(&fields)) {
        if (StartsWith(name, "s_movrel") || StartsWith(name, "s_subvector_loop") ||
            name == "s_call_b64" || name == "s_rfe_b64") {
            return Status::Error(StatusCode::UnsupportedFormat, "Unsupported scalar control/relative instruction");
        }
        for (const auto& s : sop->src) {
            Status st = add_regs(s, out_reads);
            if (!st.ok()) return st;
        }
        if (sop->dst.has_value()) {
            Status st = add_regs(*sop->dst, out_writes);
            if (!st.ok()) return st;
            if (StartsWith(name, "s_bitset") || StartsWith(name, "s_cmov") ||
                name == "s_addk_i32" || name == "s_mulk_i32") {
                st = add_regs(*sop->dst, out_reads);
                if (!st.ok()) return st;
            }
        }
        if (name == "s_addc_u32" || name == "s_subb_u32" || name == "s_cmovk_i32" ||
            StartsWith(name, "s_cselect_") || StartsWith(name, "s_cmov_")) {
            out_reads.push_back(Reg::Scc());
        }
        if (Contains(name, "saveexec") || Contains(name, "wrexec")) {
            for (uint8_t i = 0; i < lanes; ++i) {
                out_reads.push_back(Reg::S(kOperandExec + i));
                out_writes.push_back(Reg::S(kOperandExec + i));
            }
        }
        if (WritesScc(inst.encoding, name)) {
            out_writes.push_back(Reg::Scc());
        }
    } else if (std::holds_alternative<SoppFields>(fields)) {
        if (name == "s_cbranch_scc0" || name == "s_cbranch_scc1") {
            out_reads.push_back(Reg::Scc());
        } else if (name == "s_cbranch_vccz" || name == "s_cbranch_vccnz") {
            for (uint8_t i = 0; i < lanes; ++i) out_reads.push_back(Reg::S(kOperandVcc + i));
        } else if (name == "s_cbranch_execz" || name == "s_cbranch_execnz") {
            for (uint8_t i = 0; i < lanes; ++i) out_reads.push_back(Reg::S(kOperandExec + i));
        } else if (name == "s_sendmsg" || name == "s_sendmsghalt") {
            out_reads.push_back(Reg::S(kRegM0));
        }
    } else if (const auto* smem = std::get_if<SmemFields>(&fields)) {
        if (name == "s_memtime" || name == "s_memrealtime" || name == "s_get_waveid_in_workgroup") {
            if (smem->data.has_value()) {
                Status st = add_regs(*smem->data, out_writes);
                if (!st.ok()) return st;
            }
        } else if (Contains(name, "_load_") || Contains(name, "_store_")) {
            Status st = add_regs(smem->base, out_reads);
            if (!st.ok()) return st;
            st = add_regs(smem->soffset, out_reads);
            if (!st.ok()) return st;
            if (smem->data.has_value()) {
                st = add_regs(*smem->data, Contains(name, "_load_") ? out_writes : out_reads);
                if (!st.ok()) return st;
            }
        }
    } else if (const auto* valu = std::get_if<ValuFields>(&fields)) {
        const bool src_indexed = (name == "v_movrels_b32" || name == "v_movrelsd_b32" ||
                                  name == "v_movrelsd_2_b32" || name == "v_swaprel_b32");
        const bool dst_indexed = (name == "v_movreld_b32" || name == "v_movrelsd_b32" ||
                                  name == "v_movrelsd_2_b32" || name == "v_swaprel_b32");
        auto add_indexed = [&](const Operand& op, std::vector<Reg>& dst) -> Status {
            if (op.kind != Operand::Kind::Vector || op.code >= vgprs) {
                return Status::Error(StatusCode::ShaderError, "Relative VGPR base out of bounds");
            }
            for (uint16_t r = op.code; r < vgprs; ++r) {
                dst.push_back(Reg::V(static_cast<uint8_t>(r)));
            }
            return Status::Ok();
        };

        for (size_t i = 0; i < valu->src.size(); ++i) {
            Status st = (i == 0 && src_indexed) ? add_indexed(valu->src[i], out_reads)
                                                : add_regs(valu->src[i], out_reads);
            if (!st.ok()) return st;
        }
        if (StartsWith(name, "v_cmpx")) {
            for (uint8_t i = 0; i < lanes; ++i) out_writes.push_back(Reg::S(kOperandExec + i));
        } else if (valu->dst.has_value()) {
            Status st = dst_indexed ? add_indexed(*valu->dst, out_writes)
                                    : add_regs(*valu->dst, out_writes);
            if (!st.ok()) return st;
        }
        if (valu->carry.has_value()) {
            Status st = add_regs(*valu->carry, out_writes);
            if (!st.ok()) return st;
        }
        // A 16-bit result keeps the half it does not write, and the
        // accumulate-into-the-destination products read the value they add to,
        // so the destination is an operand of both.
        if ((WritesHalf(name) || ReadsDestination(name)) && valu->dst.has_value() &&
            valu->dst->kind == Operand::Kind::Vector) {
            Status st = add_regs(*valu->dst, out_reads);
            if (!st.ok()) return st;
        }
        // A lane modifier reads the destination: a lane a row or bank mask
        // leaves alone, and a lane whose source the control does not reach,
        // keeps the value the register already had.  A control that leaves every
        // lane reading its own value reads nothing.
        bool lane_modifier = name == "v_permlane16_b32" || name == "v_permlanex16_b32";
        if (valu->dpp.has_value()) {
            const uint8_t wave = static_cast<uint8_t>(lanes == 1u ? 32u : 64u);
            if (const auto* row = std::get_if<DppRow>(&*valu->dpp)) {
                lane_modifier = !Dpp16IsIdentity(*row, wave);
            } else {
                lane_modifier = !Dpp8IsIdentity(std::get<DppLanes>(*valu->dpp), wave);
            }
        }
        if (lane_modifier && valu->dst.has_value() &&
            valu->dst->kind == Operand::Kind::Vector) {
            Status st = add_regs(*valu->dst, out_reads);
            if (!st.ok()) return st;
        }
        if (name == "v_swap_b32") {
            if (!valu->src.empty()) {
                Status st = add_regs(valu->src[0], out_writes);
                if (!st.ok()) return st;
            }
            if (valu->dst.has_value()) {
                Status st = add_regs(*valu->dst, out_reads);
                if (!st.ok()) return st;
            }
        } else if (name == "v_swaprel_b32") {
            if (!valu->src.empty()) {
                Status st = add_indexed(valu->src[0], out_writes);
                if (!st.ok()) return st;
            }
            if (valu->dst.has_value()) {
                Status st = add_indexed(*valu->dst, out_reads);
                if (!st.ok()) return st;
            }
        } else if (name == "v_div_fmas_f32" || name == "v_div_fmas_f64") {
            for (uint8_t i = 0; i < lanes; ++i) out_reads.push_back(Reg::S(kOperandVcc + i));
        }
        if (StartsWith(name, "v_interp_") || src_indexed || dst_indexed) {
            out_reads.push_back(Reg::S(kRegM0));
        }
    } else if (const auto* vintrp = std::get_if<VintrpFields>(&fields)) {
        Status st = add_regs(vintrp->src, out_reads);
        if (!st.ok()) return st;
        out_reads.push_back(Reg::S(kRegM0));
        st = add_regs(vintrp->dst, out_writes);
        if (!st.ok()) return st;
    } else if (const auto* ds = std::get_if<DsFields>(&fields)) {
        if (ds->addr.has_value()) {
            Status st = add_regs(*ds->addr, out_reads);
            if (!st.ok()) return st;
        }
        for (const auto& d : ds->data) {
            Status st = add_regs(d, out_reads);
            if (!st.ok()) return st;
        }
        if (ds->dst.has_value()) {
            Status st = add_regs(*ds->dst, out_writes);
            if (!st.ok()) return st;
        }
        if (ds->gds || StartsWith(name, "ds_gws") || Contains(name, "addtid") ||
            name == "ds_ordered_count" || name == "ds_append" || name == "ds_consume") {
            out_reads.push_back(Reg::S(kRegM0));
        }
    } else if (const auto* buf = std::get_if<BufferFields>(&fields)) {
        if (buf->offen || buf->idxen) {
            Status st = add_regs(buf->addr, out_reads);
            if (!st.ok()) return st;
        }
        Status st = add_regs(buf->rsrc, out_reads);
        if (!st.ok()) return st;
        st = add_regs(buf->soffset, out_reads);
        if (!st.ok()) return st;
        if (buf->lds) out_reads.push_back(Reg::S(kRegM0));
        if (buf->data.has_value()) {
            if (Contains(name, "_load_")) {
                if (!buf->lds) {
                    st = add_regs(*buf->data, out_writes);
                    if (!st.ok()) return st;
                }
            } else if (Contains(name, "_store_")) {
                st = add_regs(*buf->data, out_reads);
                if (!st.ok()) return st;
            } else if (Contains(name, "_atomic_")) {
                st = add_regs(*buf->data, out_reads);
                if (!st.ok()) return st;
                if (buf->cache.glc) {
                    st = add_regs(AtomicResultOperand(*buf->data, name), out_writes);
                    if (!st.ok()) return st;
                }
            }
        }
    } else if (const auto* img = std::get_if<ImageFields>(&fields)) {
        for (const auto& a : img->addr) {
            Status st = add_regs(a, out_reads);
            if (!st.ok()) return st;
        }
        Status st = add_regs(img->rsrc, out_reads);
        if (!st.ok()) return st;
        if (img->sampler.has_value()) {
            st = add_regs(*img->sampler, out_reads);
            if (!st.ok()) return st;
        }
        if (Contains(name, "_store")) {
            st = add_regs(img->data, out_reads);
            if (!st.ok()) return st;
        } else if (Contains(name, "_atomic_")) {
            st = add_regs(img->data, out_reads);
            if (!st.ok()) return st;
            if (img->cache.glc) {
                st = add_regs(AtomicResultOperand(img->data, name), out_writes);
                if (!st.ok()) return st;
            }
        } else {
            st = add_regs(img->data, out_writes);
            if (!st.ok()) return st;
        }
    } else if (const auto* flat = std::get_if<FlatFields>(&fields)) {
        if (flat->addr.has_value()) {
            Status st = add_regs(*flat->addr, out_reads);
            if (!st.ok()) return st;
        }
        if (flat->data.has_value()) {
            Status st = add_regs(*flat->data, out_reads);
            if (!st.ok()) return st;
        }
        if (flat->saddr.has_value()) {
            Status st = add_regs(*flat->saddr, out_reads);
            if (!st.ok()) return st;
        }
        if (flat->dst.has_value()) {
            Status st = add_regs(*flat->dst, out_writes);
            if (!st.ok()) return st;
        }
    } else if (const auto* exp = std::get_if<ExpFields>(&fields)) {
        for (const auto& s : exp->src) {
            if (s.has_value()) {
                Status st = add_regs(*s, out_reads);
                if (!st.ok()) return st;
            }
        }
    }

    if (is_vector) {
        for (uint8_t i = 0; i < lanes; ++i) {
            out_reads.push_back(Reg::S(kOperandExec + i));
        }
        // Lanes disabled in EXEC keep the old VGPR value.
        for (const Reg& w : out_writes) {
            if (w.kind == Reg::Kind::V) {
                out_reads.push_back(w);
            }
        }
    }

    // Deduplicate reads while preserving order.
    std::vector<Reg> unique_reads;
    unique_reads.reserve(out_reads.size());
    for (const Reg& r : out_reads) {
        if (std::find(unique_reads.begin(), unique_reads.end(), r) == unique_reads.end()) {
            unique_reads.push_back(r);
        }
    }
    out_reads = std::move(unique_reads);
    return Status::Ok();
}

enum class FlowKind : uint8_t { Next, Jump, Branch, Stop };

struct FlowInfo {
    FlowKind kind = FlowKind::Next;
    size_t target = 0;
};

FlowInfo ComputeFlow(const Instruction& inst, size_t code_size) {
    const std::string_view nm = inst.name ? std::string_view(inst.name) : std::string_view{};
    const size_t next = inst.offset + 4u * inst.words.size();
    auto branch_target = [&]() -> size_t {
        const int64_t delta = 4 * static_cast<int64_t>(static_cast<int16_t>(inst.words[0] & 0xFFFFu));
        return static_cast<size_t>(static_cast<int64_t>(next) + delta);
    };
    if (inst.encoding == Encoding::Sopp &&
        (nm == "s_endpgm" || nm == "s_endpgm_saved" || nm == "s_endpgm_ordered_ps_done" ||
         nm == "s_code_end")) {
        return {FlowKind::Stop, 0};
    }
    if (inst.encoding == Encoding::Sopp && nm == "s_branch") {
        return {FlowKind::Jump, branch_target()};
    }
    if (inst.encoding == Encoding::Sopp && StartsWith(nm, "s_cbranch_")) {
        return {FlowKind::Branch, branch_target()};
    }
    if (inst.encoding == Encoding::Sop1 && nm == "s_setpc_b64") {
        return {FlowKind::Stop, 0};
    }
    (void)code_size;
    return {FlowKind::Next, 0};
}

void LinkPredecessors(std::vector<IrBlock>& blocks) {
    for (auto& b : blocks) b.preds.clear();
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i].exit.kind == Exit::Kind::Jump) {
            blocks[blocks[i].exit.taken].preds.push_back(i);
        } else if (blocks[i].exit.kind == Exit::Kind::Branch) {
            blocks[blocks[i].exit.taken].preds.push_back(i);
            blocks[blocks[i].exit.not_taken].preds.push_back(i);
        }
    }
}

std::vector<size_t> ReversePostorder(const std::vector<IrBlock>& blocks) {
    std::vector<bool> visited(blocks.size(), false);
    std::vector<size_t> postorder;
    postorder.reserve(blocks.size());

    struct Frame {
        size_t b;
        uint8_t step;
    };
    std::vector<Frame> stack;
    if (!blocks.empty()) {
        visited[0] = true;
        stack.push_back({0, 0});
    }
    while (!stack.empty()) {
        auto& f = stack.back();
        const auto& ex = blocks[f.b].exit;
        size_t succ = SIZE_MAX;
        if (f.step == 0) {
            f.step = 1;
            if (ex.kind == Exit::Kind::Jump || ex.kind == Exit::Kind::Branch) succ = ex.taken;
        } else if (f.step == 1) {
            f.step = 2;
            if (ex.kind == Exit::Kind::Branch) succ = ex.not_taken;
        } else {
            postorder.push_back(f.b);
            stack.pop_back();
            continue;
        }
        if (succ != SIZE_MAX && !visited[succ]) {
            visited[succ] = true;
            stack.push_back({succ, 0});
        }
    }
    std::reverse(postorder.begin(), postorder.end());
    return postorder;
}

void RemoveTrivialPhis(std::vector<IrBlock>& blocks, uint32_t num_values) {
    std::vector<Value> replaced(num_values);
    for (uint32_t i = 0; i < num_values; ++i) replaced[i] = i;

    auto find_root = [&](Value v) -> Value {
        Value root = v;
        while (replaced[root] != root) root = replaced[root];
        Value cur = v;
        while (replaced[cur] != root) {
            Value next = replaced[cur];
            replaced[cur] = root;
            cur = next;
        }
        return root;
    };

    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& block : blocks) {
            std::vector<Phi> kept;
            kept.reserve(block.phis.size());
            for (auto& phi : block.phis) {
                Value only = kNoValue;
                bool non_trivial = false;
                for (Value a : phi.args) {
                    Value r = find_root(a);
                    if (r == phi.value || r == only) continue;
                    if (only != kNoValue) {
                        non_trivial = true;
                        break;
                    }
                    only = r;
                }
                if (non_trivial || only == kNoValue) {
                    kept.push_back(std::move(phi));
                } else {
                    replaced[phi.value] = only;
                    changed = true;
                }
            }
            block.phis = std::move(kept);
        }
    }

    for (auto& block : blocks) {
        for (auto& phi : block.phis) {
            for (Value& a : phi.args) a = find_root(a);
        }
        for (auto& inst : block.insts) {
            for (auto& [r, v] : inst.reads) v = find_root(v);
        }
    }
}

}  // namespace

Status BuildSsaIr(
    const uint8_t* code,
    size_t size,
    bool wave64,
    uint16_t vgprs,
    IrProgram& out_program) {
    out_program = IrProgram{};
    out_program.wave64 = wave64;
    out_program.vgprs = vgprs;

    std::vector<Instruction> list;
    Status st = DecodeProgram(code, size, list);
    if (!st.ok()) return st;
    if (list.empty()) {
        return Status::Error(StatusCode::ShaderError, "Empty GFX10 program");
    }

    const uint8_t lanes = wave64 ? 2 : 1;
    std::vector<FlowInfo> flows;
    flows.reserve(list.size());
    std::vector<size_t> leaders = {0};

    for (size_t i = 0; i < list.size(); ++i) {
        FlowInfo f = ComputeFlow(list[i], size);
        if (f.kind == FlowKind::Jump || f.kind == FlowKind::Branch) {
            leaders.push_back(f.target);
        }
        if (f.kind != FlowKind::Next && i + 1 < list.size()) {
            leaders.push_back(list[i + 1].offset);
        }
        flows.push_back(f);
    }
    std::sort(leaders.begin(), leaders.end());
    leaders.erase(std::unique(leaders.begin(), leaders.end()), leaders.end());

    auto block_at = [&](size_t offset) -> size_t {
        auto it = std::lower_bound(leaders.begin(), leaders.end(), offset);
        if (it == leaders.end() || *it != offset) return SIZE_MAX;
        return static_cast<size_t>(it - leaders.begin());
    };

    std::vector<IrBlock> blocks(leaders.size());
    for (size_t i = 0; i < leaders.size(); ++i) {
        blocks[i].offset = leaders[i];
    }

    for (size_t i = 0; i < list.size(); ++i) {
        const auto& machine = list[i];
        const FlowInfo flow = flows[i];
        auto it = std::upper_bound(leaders.begin(), leaders.end(), machine.offset);
        const size_t b = static_cast<size_t>(it - leaders.begin()) - 1u;
        const bool has_next = (i + 1 < list.size());
        const size_t next_off = has_next ? list[i + 1].offset : 0;

        if (machine.encoding == Encoding::Sopp && flow.kind == FlowKind::Branch &&
            has_next && flow.target == next_off) {
            const size_t ft = block_at(next_off);
            if (ft == SIZE_MAX) return Status::Error(StatusCode::ShaderError, "Invalid fallthrough block");
            blocks[b].exit = Exit{Exit::Kind::Jump, ft, 0};
            continue;
        }

        const bool ends = (flow.kind != FlowKind::Next) ||
                          (!has_next || std::binary_search(leaders.begin(), leaders.end(), next_off));
        if (ends) {
            if (flow.kind == FlowKind::Next) {
                if (!has_next) return Status::Error(StatusCode::ShaderError, "Program falls off end");
                const size_t ft = block_at(next_off);
                blocks[b].exit = Exit{Exit::Kind::Jump, ft, 0};
            } else if (flow.kind == FlowKind::Jump) {
                const size_t t = block_at(flow.target);
                if (t == SIZE_MAX) return Status::Error(StatusCode::ShaderError, "Jump into instruction");
                blocks[b].exit = Exit{Exit::Kind::Jump, t, 0};
            } else if (flow.kind == FlowKind::Branch) {
                if (!has_next) return Status::Error(StatusCode::ShaderError, "Branch falls off end");
                const size_t t = block_at(flow.target);
                const size_t nt = block_at(next_off);
                if (t == SIZE_MAX || nt == SIZE_MAX) {
                    return Status::Error(StatusCode::ShaderError, "Branch into instruction");
                }
                blocks[b].exit = Exit{Exit::Kind::Branch, t, nt};
            } else {
                const std::string_view nm = machine.name ? std::string_view(machine.name) : std::string_view{};
                blocks[b].exit = Exit{(nm == "s_setpc_b64") ? Exit::Kind::Indirect : Exit::Kind::End, 0, 0};
            }
        }

        const std::string_view name = machine.name ? std::string_view(machine.name) : std::string_view{};
        DecodedFields fields = DecodeFields(machine, wave64 ? 64 : 32);
        bool dropped = false;
        std::vector<Reg> reads, writes;
        st = ComputeEffects(machine, fields, name, lanes, vgprs, dropped, reads, writes);
        if (!st.ok()) return st;
        if (!dropped) {
            IrInst ir_inst{};
            ir_inst.machine = machine;
            ir_inst.fields = std::move(fields);
            ir_inst.reads.reserve(reads.size());
            for (Reg r : reads) ir_inst.reads.emplace_back(r, kNoValue);
            ir_inst.writes.reserve(writes.size());
            for (Reg r : writes) ir_inst.writes.emplace_back(r, kNoValue);
            blocks[b].insts.push_back(std::move(ir_inst));
        }
    }

    LinkPredecessors(blocks);

    // Liveness + SSA renaming
    const std::vector<size_t> order = ReversePostorder(blocks);
    std::vector<RegSet> uses(blocks.size(), RegSet{});
    std::vector<RegSet> defs(blocks.size(), RegSet{});
    for (size_t b = 0; b < blocks.size(); ++b) {
        for (const auto& inst : blocks[b].insts) {
            for (const auto& [r, _] : inst.reads) {
                if (!RegSetContains(defs[b], r)) RegSetInsert(uses[b], r);
            }
            for (const auto& [r, _] : inst.writes) {
                RegSetInsert(defs[b], r);
            }
        }
    }

    std::vector<RegSet> live_in(blocks.size(), RegSet{});
    std::vector<RegSet> live_out(blocks.size(), RegSet{});
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            const size_t b = *it;
            RegSet out{};
            const auto& ex = blocks[b].exit;
            if (ex.kind == Exit::Kind::Jump || ex.kind == Exit::Kind::Branch) {
                for (size_t w = 0; w < kRegWords; ++w) out[w] |= live_in[ex.taken][w];
            }
            if (ex.kind == Exit::Kind::Branch) {
                for (size_t w = 0; w < kRegWords; ++w) out[w] |= live_in[ex.not_taken][w];
            }
            RegSet in{};
            for (size_t w = 0; w < kRegWords; ++w) {
                in[w] = uses[b][w] | (out[w] & ~defs[b][w]);
            }
            if (in != live_in[b] || out != live_out[b]) {
                live_in[b] = in;
                live_out[b] = out;
                changed = true;
            }
        }
    }

    Value next_val = 0;
    auto new_value = [&]() -> Value { return next_val++; };
    std::vector<std::vector<std::pair<Reg, Value>>> outs(blocks.size());
    std::array<Value, kNumRegs> current{};

    auto lookup_out = [&](size_t pred, Reg r) -> Value {
        for (const auto& [reg, val] : outs[pred]) {
            if (reg == r) return val;
        }
        return kNoValue;
    };

    for (size_t b : order) {
        current.fill(kNoValue);
        auto& block = blocks[b];
        RegSetForEach(live_in[b], [&](Reg r) {
            if (block.preds.empty()) {
                const Value v = new_value();
                out_program.inputs.emplace_back(r, v);
                current[RegIndex(r)] = v;
            } else if (block.preds.size() == 1u) {
                current[RegIndex(r)] = lookup_out(block.preds[0], r);
            } else {
                const Value v = new_value();
                block.phis.push_back(Phi{r, v, {}});
                current[RegIndex(r)] = v;
            }
        });

        for (auto& inst : block.insts) {
            for (auto& [r, v] : inst.reads) {
                v = current[RegIndex(r)];
            }
            for (auto& [r, v] : inst.writes) {
                v = new_value();
                current[RegIndex(r)] = v;
            }
        }

        RegSetForEach(live_out[b], [&](Reg r) {
            outs[b].emplace_back(r, current[RegIndex(r)]);
        });
    }

    for (auto& block : blocks) {
        for (auto& phi : block.phis) {
            phi.args.reserve(block.preds.size());
            for (size_t p : block.preds) {
                phi.args.push_back(lookup_out(p, phi.reg));
            }
        }
    }

    RemoveTrivialPhis(blocks, next_val);
    out_program.blocks = std::move(blocks);
    return Status::Ok();
}

}  // namespace blackwall::rdna2
