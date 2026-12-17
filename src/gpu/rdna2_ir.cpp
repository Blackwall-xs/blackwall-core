// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_ir.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "blackwall/gpu/rdna2_cfg.h"

namespace blackwall::rdna2 {

// ---------------------------------------------------------------------------
// 0. The entry-edge phi wiring switch (stage i354)
// ---------------------------------------------------------------------------

bool EntryPhiWiringSwitchIsOn(const char* value) noexcept {
    // Opt-in: the one exact value "1" arms the wiring.  Everything else,
    // including a value that only starts with a 1 or carries spaces, leaves the
    // SSA renaming exactly as it was.
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool EntryPhiWiringEnabled() noexcept {
    // Read on every call rather than cached: a test that flips the variable in
    // its own process must see the flip, and one environment read per lift is
    // not the switched-off path's cost to hide.
#if defined(_MSC_VER)
    char* value = nullptr;
    size_t value_bytes = 0;
    if (_dupenv_s(&value, &value_bytes, kEntryPhiWiringEnvVar) != 0) {
        value = nullptr;
    }
    const bool enabled = EntryPhiWiringSwitchIsOn(value);
    std::free(value);
    return enabled;
#else
    return EntryPhiWiringSwitchIsOn(std::getenv(kEntryPhiWiringEnvVar));
#endif
}

namespace {

/// "No block" for the passes in this file that run before the public
/// `kNoBlock` of the CFG header applies (a block index no block has).
constexpr size_t kNoBlockIndirect = static_cast<size_t>(-1);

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
    uint16_t sgprs,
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
        if (name == "s_rfe_b64") {
            return Status::Error(StatusCode::UnsupportedFormat, "Unsupported scalar control/relative instruction");
        }
        // A relative move reaches whichever register M0 names, which the IR
        // cannot fold: the whole range from the operand's own register to the
        // end of the file is a read (a relative source) or a read and a write
        // (a relative destination, which has to keep the registers it does not
        // reach).  A base the program's own allocation does not hold is refused
        // rather than widened over a file the program does not own.
        const bool rel_src = name == "s_movrels_b32" || name == "s_movrels_b64" ||
                             name == "s_movrelsd_2_b32";
        const bool rel_dst = name == "s_movreld_b32" || name == "s_movreld_b64" ||
                             name == "s_movrelsd_2_b32";
        auto add_scalar_range = [&](const Operand& op, std::vector<Reg>& dst) -> Status {
            if (op.kind != Operand::Kind::Scalar) {
                return Status::Error(StatusCode::ShaderError, "Relative scalar base is not a scalar");
            }
            if (op.code >= sgprs) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "A relative move names a register the program does not "
                                     "declare in its SGPR allocation");
            }
            for (uint16_t r = op.code; r < sgprs; ++r) {
                dst.push_back(Reg::S(static_cast<uint8_t>(r)));
            }
            return Status::Ok();
        };
        const bool relative = rel_src || rel_dst;
        if (rel_src && !sop->src.empty()) {
            Status st = add_scalar_range(sop->src[0], out_reads);
            if (!st.ok()) return st;
        }
        if (!rel_src) {
            for (const auto& s : sop->src) {
                Status st = add_regs(s, out_reads);
                if (!st.ok()) return st;
            }
        }
        if (sop->dst.has_value()) {
            if (rel_dst) {
                // A relative destination keeps every register it does not
                // reach, so the whole range is a read as well as a write.
                Status st = add_scalar_range(*sop->dst, out_writes);
                if (!st.ok()) return st;
                st = add_scalar_range(*sop->dst, out_reads);
                if (!st.ok()) return st;
            } else {
                Status st = add_regs(*sop->dst, out_writes);
                if (!st.ok()) return st;
                if (StartsWith(name, "s_bitset") || StartsWith(name, "s_cmov") ||
                    name == "s_addk_i32" || name == "s_mulk_i32") {
                    st = add_regs(*sop->dst, out_reads);
                    if (!st.ok()) return st;
                }
            }
        }
        if (relative) out_reads.push_back(Reg::S(kRegM0));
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
        // A relative move's base is a VGPR number whatever the decoder read the
        // field as: the VOP source field holds 0-255 for the vector registers,
        // and the low half of that range is the same number the scalar file
        // carries, so an operand of either kind names the VGPR of its own code
        // (stage F39).
        auto add_indexed = [&](const Operand& op, std::vector<Reg>& dst) -> Status {
            const bool vector_field = op.kind == Operand::Kind::Vector ||
                                      op.kind == Operand::Kind::Scalar;
            if (!vector_field || op.code >= vgprs) {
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
            // A relative destination keeps every register the index does not
            // reach, so the range it can write is a read of this instruction
            // as well (stage F39).
            if (dst_indexed) {
                st = add_indexed(*valu->dst, out_reads);
                if (!st.ok()) return st;
            }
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
            // The two ranges trade their values, so each one is read and
            // written: what a swap writes back is the other range's old value.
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
        // The LDS BVH stack forms write their updated stack address back into
        // the ADDR VGPR they read, so the address is an in-out operand and not
        // only a source.  The write is recorded after the destination, which
        // is the order the lowering hands the two results in.
        if (ds->addr.has_value() &&
            (name == "ds_bvh_stack_rtn_b32" ||
             name == "ds_bvh_stack_push4_pop1_rtn_b32" ||
             name == "ds_bvh_stack_push8_pop1_rtn_b32" ||
             name == "ds_bvh_stack_push8_pop2_rtn_b64")) {
            out_writes.push_back(Reg::V(ds->addr->code));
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

enum class FlowKind : uint8_t { Next, Jump, Branch, Stop, Indirect };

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
    if (inst.encoding == Encoding::Sopk && nm == "s_call_b64") {
        // A direct call is both edges: the callee it jumps to and the
        // instruction after it, which the callee's `s_setpc_b64` returns to
        // (stage F25).
        return {FlowKind::Branch, branch_target()};
    }
    if (inst.encoding == Encoding::Sop1 && nm == "s_setpc_b64") {
        // An `s_setpc_b64` whose address the decoder folded into a `getpc` +
        // offset pair is a plain jump and never reaches this.  What is left is
        // an indirect jump, which the block graph follows only once its target
        // set is known to be bounded (see ResolveBoundedIndirectExits).
        return {FlowKind::Indirect, 0};
    }
    (void)code_size;
    return {FlowKind::Next, 0};
}

/// The blocks `block`'s exit reaches, in the order the exit names them.  An
/// indirect exit reaches the bounded target set it carries; an exit with an
/// empty one reaches nothing.
void CollectSuccessors(const IrBlock& block, std::vector<size_t>& out_successors) {
    switch (block.exit.kind) {
        case Exit::Kind::Jump:
            out_successors.push_back(block.exit.taken);
            break;
        case Exit::Kind::Branch:
            out_successors.push_back(block.exit.taken);
            out_successors.push_back(block.exit.not_taken);
            break;
        case Exit::Kind::Indirect:
            out_successors.insert(out_successors.end(), block.exit.targets.begin(),
                                  block.exit.targets.end());
            break;
        case Exit::Kind::End:
            break;
    }
}

void LinkPredecessors(std::vector<IrBlock>& blocks) {
    for (auto& b : blocks) b.preds.clear();
    std::vector<size_t> successors;
    for (size_t i = 0; i < blocks.size(); ++i) {
        successors.clear();
        CollectSuccessors(blocks[i], successors);
        for (size_t s : successors) blocks[s].preds.push_back(i);
    }
}

std::vector<size_t> ReversePostorder(const std::vector<IrBlock>& blocks) {
    std::vector<bool> visited(blocks.size(), false);
    std::vector<size_t> postorder;
    postorder.reserve(blocks.size());

    std::vector<size_t> successors;
    struct Frame {
        size_t b;
        size_t next_successor;
    };
    std::vector<Frame> stack;
    if (!blocks.empty()) {
        visited[0] = true;
        stack.push_back({0, 0});
    }
    while (!stack.empty()) {
        auto& f = stack.back();
        successors.clear();
        CollectSuccessors(blocks[f.b], successors);
        if (f.next_successor < successors.size()) {
            const size_t succ = successors[f.next_successor++];
            if (!visited[succ]) {
                visited[succ] = true;
                stack.push_back({succ, 0});
            }
            continue;
        }
        postorder.push_back(f.b);
        stack.pop_back();
    }
    std::reverse(postorder.begin(), postorder.end());
    return postorder;
}

// ---------------------------------------------------------------------------
// Bounded `s_setpc_b64` targets (stage F25)
// ---------------------------------------------------------------------------
//
// A compiler emits three shapes for an indirect branch: a `getpc` + offset
// pair, which the decoder folds into a plain jump; a select between a handful of
// such addresses, which is a dispatch; and a return through the address a call
// saved, which is a subroutine return.  The last two are bounded, and the
// block graph follows them by naming the few program offsets the branch can
// reach.  An indirect branch with no such bound stays unfollowed, and the
// structuring refuses it with a stated reason rather than guessing.

/// The most targets a bounded indirect branch may name.
constexpr size_t kMaxIndirectTargets = 8u;
/// How far back one register's definition is followed.
constexpr size_t kMaxAddressSteps = 64u;

/// The scalar register a SOP instruction writes first, or -1.
int32_t ScalarDestination(const Instruction& inst, const DecodedFields& fields) {
    (void)inst;
    const auto* sop = std::get_if<SopFields>(&fields);
    if (sop == nullptr || !sop->dst.has_value()) return -1;
    if (sop->dst->kind != Operand::Kind::Scalar) return -1;
    return sop->dst->code;
}

/// A source operand's value, when the instruction states it as a constant.
std::optional<uint32_t> ConstantOperand(const Instruction& inst, const Operand& op) {
    if (op.kind == Operand::Kind::Literal) return op.literal;
    if (op.kind == Operand::Kind::Const) {
        // The inline constants: 128..192 are the integers 0..64, 193..208 the
        // negative ones, and the rest are not whole numbers this can use.
        if (op.code >= 128u && op.code <= 192u) return op.code - 128u;
        if (op.code >= 193u && op.code <= 208u) return static_cast<uint32_t>(-static_cast<int32_t>(op.code - 192u));
        return std::nullopt;
    }
    (void)inst;
    return std::nullopt;
}

/// How a program's own `s_call_b64`/`s_swappc_b64` sites bound a return: the
/// byte offsets every one of them comes back to.
std::vector<size_t> CallReturnOffsets(const std::vector<Instruction>& list) {
    std::vector<size_t> offsets;
    for (const auto& inst : list) {
        const std::string_view nm = inst.name ? std::string_view(inst.name) : std::string_view{};
        if (nm == "s_call_b64" || nm == "s_swappc_b64") {
            offsets.push_back(inst.offset + 4u * inst.words.size());
        }
    }
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    return offsets;
}

/// Resolves the low dword of the scalar register `reg` into the program offsets
/// it can hold, following the instruction stream backwards from `before`.  Only
/// the address-forming forms are followed; anything else ends the search with an
/// empty set, which is an unbounded target.
struct BoundedAddressWalk {
    const std::vector<Instruction>& list;
    const std::vector<size_t>& call_returns;
    mutable size_t steps = 0;

    std::vector<size_t> Resolve(uint32_t reg, size_t before) const {
        std::vector<size_t> values;
        if (steps >= kMaxAddressSteps) return values;
        ++steps;
        for (size_t i = before; i-- > 0;) {
            const Instruction& inst = list[i];
            const DecodedFields fields = DecodeFields(inst, 32);
            const std::string_view name =
                inst.name ? std::string_view(inst.name) : std::string_view{};
            const auto* sop = std::get_if<SopFields>(&fields);
            if (sop == nullptr) continue;
            if (ScalarDestination(inst, fields) != static_cast<int32_t>(reg)) continue;
            // The instruction writes the register: interpret it.
            if (name == "s_getpc_b64") {
                values.push_back(inst.offset + 4u);
                return values;
            }
            if (name == "s_call_b64" || name == "s_swappc_b64") {
                values = call_returns;
                return values;
            }
            if (name == "s_mov_b32" && !sop->src.empty()) {
                if (const auto constant = ConstantOperand(inst, sop->src[0])) {
                    values.push_back(*constant);
                    return values;
                }
            }
            if ((name == "s_add_u32" || name == "s_sub_u32") && sop->src.size() >= 2) {
                const std::optional<uint32_t> constant = ConstantOperand(inst, sop->src[1]);
                if (constant.has_value() && sop->src[0].kind == Operand::Kind::Scalar) {
                    BoundedAddressWalk inner = *this;
                    for (size_t base : inner.Resolve(sop->src[0].code, i)) {
                        values.push_back(name == "s_add_u32" ? base + *constant
                                                             : base - *constant);
                    }
                }
                return values;
            }
            if (name == "s_cselect_b32" && sop->src.size() >= 2) {
                for (size_t k = 0; k < 2u; ++k) {
                    if (sop->src[k].kind == Operand::Kind::Scalar) {
                        BoundedAddressWalk inner = *this;
                        const std::vector<size_t> picked = inner.Resolve(sop->src[k].code, i);
                        values.insert(values.end(), picked.begin(), picked.end());
                    } else if (const auto constant = ConstantOperand(inst, sop->src[k])) {
                        values.push_back(*constant);
                    }
                }
                return values;
            }
            return values;
        }
        return values;
    }
};

/// Fills in the bounded target set of every indirect exit.  A target has to be
/// the first instruction of a block, and the set is sorted and deduplicated.
void ResolveBoundedIndirectExits(const std::vector<Instruction>& list,
                                 const std::vector<size_t>& leaders,
                                 std::vector<IrBlock>& blocks) {
    const std::vector<size_t> call_returns = CallReturnOffsets(list);
    auto block_of = [&](size_t offset) -> size_t {
        const auto it = std::lower_bound(leaders.begin(), leaders.end(), offset);
        if (it == leaders.end() || *it != offset) return kNoBlockIndirect;
        return static_cast<size_t>(it - leaders.begin());
    };
    for (auto& block : blocks) {
        if (block.exit.kind != Exit::Kind::Indirect) continue;
        block.exit.targets.clear();
        if (block.insts.empty()) continue;
        const IrInst& last = block.insts.back();
        const std::string_view name =
            last.machine.name ? std::string_view(last.machine.name) : std::string_view{};
        if (name != "s_setpc_b64") continue;
        const auto* sop = std::get_if<SopFields>(&last.fields);
        if (sop == nullptr || sop->src.empty() || sop->src[0].kind != Operand::Kind::Scalar) {
            continue;
        }
        // The instruction's place in the program's instruction stream is where
        // the backwards walk starts.
        size_t before = list.size();
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i].offset == last.machine.offset) {
                before = i;
                break;
            }
        }
        if (before == list.size()) continue;
        BoundedAddressWalk walk{list, call_returns, 0};
        std::vector<size_t> values = walk.Resolve(sop->src[0].code, before);
        std::vector<size_t> targets;
        for (size_t value : values) {
            const size_t target = block_of(value);
            if (target == kNoBlockIndirect) continue;
            if (targets.size() >= kMaxIndirectTargets) {
                targets.clear();
                break;
            }
            targets.push_back(target);
        }
        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
        if (targets.size() <= kMaxIndirectTargets) block.exit.targets = std::move(targets);
    }
}

// ---------------------------------------------------------------------------
// Irreducible flow, made reducible by duplicating a loop's second entry (F25)
// ---------------------------------------------------------------------------
//
// A dominance-based structuring can only describe a loop that one block is
// reached through first.  A flow graph whose cycle has two entries has no such
// block, and the usual answer - which this lifter now gives - is to duplicate
// the cycle once per extra entry, so that each entry reaches its own copy and
// every copy has one entry again.  The duplication happens here, on blocks
// whose instructions carry no SSA values yet, so the renaming that follows
// builds correct phis for the duplicated blocks on its own.

constexpr size_t kMaxFlowSplits = 8u;

/// The strongly connected components of a block graph, as a component index per
/// block and the components themselves.
struct Components {
    std::vector<size_t> of_block;
    std::vector<std::vector<size_t>> members;
};

Components StronglyConnectedComponents(const std::vector<IrBlock>& blocks) {
    Components result;
    result.of_block.assign(blocks.size(), kNoBlockIndirect);
    std::vector<size_t> number(blocks.size(), kNoBlockIndirect);
    std::vector<size_t> low(blocks.size(), 0);
    std::vector<uint8_t> on_stack(blocks.size(), 0);
    std::vector<size_t> component_stack;
    struct Frame {
        size_t block;
        size_t next_successor;
    };
    std::vector<Frame> frames;
    std::vector<size_t> succ;
    size_t next_number = 0;
    for (size_t root = 0; root < blocks.size(); ++root) {
        if (number[root] != kNoBlockIndirect) continue;
        number[root] = low[root] = next_number++;
        component_stack.push_back(root);
        on_stack[root] = 1;
        frames.push_back({root, 0});
        while (!frames.empty()) {
            const size_t block = frames.back().block;
            succ.clear();
            CollectSuccessors(blocks[block], succ);
            if (frames.back().next_successor < succ.size()) {
                const size_t next = succ[frames.back().next_successor++];
                if (number[next] == kNoBlockIndirect) {
                    number[next] = low[next] = next_number++;
                    component_stack.push_back(next);
                    on_stack[next] = 1;
                    frames.push_back({next, 0});
                } else if (on_stack[next] != 0) {
                    low[block] = std::min(low[block], number[next]);
                }
                continue;
            }
            if (low[block] == number[block]) {
                std::vector<size_t> members;
                for (;;) {
                    const size_t member = component_stack.back();
                    component_stack.pop_back();
                    on_stack[member] = 0;
                    result.of_block[member] = result.members.size();
                    members.push_back(member);
                    if (member == block) break;
                }
                result.members.push_back(std::move(members));
            }
            frames.pop_back();
            if (!frames.empty()) {
                low[frames.back().block] = std::min(low[frames.back().block], low[block]);
            }
        }
    }
    return result;
}

/// The component of `blocks` with more than one entry, and the block one of its
/// extra entries comes from, or `kNoBlockIndirect` when the graph is reducible.
size_t FindIrreducibleEntry(const std::vector<IrBlock>& blocks, size_t& out_entry_block,
                            size_t& out_from_block) {
    const Components components = StronglyConnectedComponents(blocks);
    std::vector<size_t> predecessors;
    for (size_t c = 0; c < components.members.size(); ++c) {
        const std::vector<size_t>& members = components.members[c];
        if (members.size() < 2u) continue;
        // The component's entries: the blocks the program starts at or that a
        // block outside the component jumps into.
        std::vector<size_t> entries;
        for (size_t b : members) {
            bool entry = (b == 0u);
            for (size_t p = 0; p < blocks.size() && !entry; ++p) {
                if (components.of_block[p] == c) continue;
                std::vector<size_t> succ;
                CollectSuccessors(blocks[p], succ);
                if (std::find(succ.begin(), succ.end(), b) != succ.end()) entry = true;
            }
            if (entry) entries.push_back(b);
        }
        if (entries.size() < 2u) continue;
        // Every entry but the program's first is duplicated: the first one the
        // program reaches keeps the original blocks.
        std::sort(entries.begin(), entries.end());
        std::vector<size_t> extra;
        for (size_t e : entries) {
            if (e != 0u) extra.push_back(e);
        }
        if (extra.empty()) extra.push_back(entries[1]);
        out_entry_block = extra[0];
        out_from_block = kNoBlockIndirect;
        for (size_t p = 0; p < blocks.size(); ++p) {
            if (components.of_block[p] == c) continue;
            std::vector<size_t> succ;
            CollectSuccessors(blocks[p], succ);
            if (std::find(succ.begin(), succ.end(), out_entry_block) != succ.end()) {
                out_from_block = p;
                break;
            }
        }
        if (out_from_block == kNoBlockIndirect) {
            // The extra entry is the program's own entry; there is nothing to
            // duplicate it away from.
            continue;
        }
        return c;
    }
    return kNoBlockIndirect;
}

/// Duplicates the cycle `entry` closes over, so that the edge `from` -> `entry`
/// reaches the copy and every other entry keeps the original.  Returns how many
/// blocks were added.
void SplitIrreducibleRegion(std::vector<IrBlock>& blocks, size_t entry, size_t from,
                            size_t component) {
    const Components components = StronglyConnectedComponents(blocks);
    // The region duplicated is the entry's own cycle: the blocks of the
    // component that the entry reaches before leaving it.
    std::vector<size_t> region;
    std::vector<uint8_t> in_region(blocks.size(), 0);
    std::vector<size_t> work = {entry};
    in_region[entry] = 1;
    region.push_back(entry);
    while (!work.empty()) {
        const size_t block = work.back();
        work.pop_back();
        std::vector<size_t> succ;
        CollectSuccessors(blocks[block], succ);
        for (size_t s : succ) {
            if (components.of_block[s] != component || in_region[s] != 0) continue;
            in_region[s] = 1;
            region.push_back(s);
            work.push_back(s);
        }
    }
    std::sort(region.begin(), region.end());
    // One copy per duplicated block.  A successor inside the region lands in
    // the copy; one outside it keeps the block it named.
    std::vector<size_t> copy_of(blocks.size(), kNoBlockIndirect);
    const size_t original_count = blocks.size();
    for (size_t b : region) {
        copy_of[b] = blocks.size();
        blocks.push_back(blocks[b]);
        blocks.back().preds.clear();
    }
    auto retarget = [&](size_t successor) -> size_t {
        return successor < original_count && copy_of[successor] != kNoBlockIndirect
                   ? copy_of[successor]
                   : successor;
    };
    for (size_t b : region) {
        IrBlock& copy = blocks[copy_of[b]];
        switch (copy.exit.kind) {
            case Exit::Kind::Jump:
                copy.exit.taken = retarget(copy.exit.taken);
                break;
            case Exit::Kind::Branch:
                copy.exit.taken = retarget(copy.exit.taken);
                copy.exit.not_taken = retarget(copy.exit.not_taken);
                break;
            case Exit::Kind::Indirect:
                for (size_t& target : copy.exit.targets) target = retarget(target);
                break;
            case Exit::Kind::End:
                break;
        }
    }
    // The edge that made the cycle a second entry now reaches the copy.
    IrBlock& source = blocks[from];
    switch (source.exit.kind) {
        case Exit::Kind::Jump:
            if (source.exit.taken == entry) source.exit.taken = copy_of[entry];
            break;
        case Exit::Kind::Branch:
            if (source.exit.taken == entry) source.exit.taken = copy_of[entry];
            if (source.exit.not_taken == entry) source.exit.not_taken = copy_of[entry];
            break;
        case Exit::Kind::Indirect:
            for (size_t& target : source.exit.targets) {
                if (target == entry) target = copy_of[entry];
            }
            break;
        case Exit::Kind::End:
            break;
    }
    // A duplicated block keeps its offset: the address it was reached by is the
    // one the copy answers to as well, so an indirect branch that named the
    // original keeps reaching it.
}

/// Makes a program's flow graph reducible by duplicating loop bodies, a bounded
/// number of times.  Returns how many splits were made.
uint32_t MakeFlowReducible(std::vector<IrBlock>& blocks) {
    uint32_t splits = 0;
    while (splits < kMaxFlowSplits) {
        size_t entry = kNoBlockIndirect;
        size_t from = kNoBlockIndirect;
        const size_t component = FindIrreducibleEntry(blocks, entry, from);
        if (component == kNoBlockIndirect) break;
        SplitIrreducibleRegion(blocks, entry, from, component);
        ++splits;
    }
    return splits;
}

void RemoveTrivialPhis(std::vector<IrBlock>& blocks, uint32_t num_values) {
    std::vector<Value> replaced(num_values);
    for (uint32_t i = 0; i < num_values; ++i) replaced[i] = i;

    auto find_root = [&](Value v) -> Value {
        // A phi argument can be "no value": a block with two predecessors holds
        // a register that is live in from one of them and not live at all along
        // the other, which is an incoming value nobody reads.  It has no root
        // to follow, and following it would index past the rename table.
        if (v == kNoValue) return kNoValue;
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
                // One incoming value: an argument of the phi, or the entry edge's
                // value when the phi carries one.
                auto consider = [&](Value a) {
                    const Value r = find_root(a);
                    // An argument nobody supplies keeps the phi where it is: the
                    // incoming value is unread on that edge, and the lowering
                    // answers it with a constant of the phi's own type.
                    if (r == kNoValue) {
                        non_trivial = true;
                        return;
                    }
                    if (r == phi.value || r == only) return;
                    if (only != kNoValue) {
                        non_trivial = true;
                        return;
                    }
                    only = r;
                };
                for (Value a : phi.args) {
                    consider(a);
                    if (non_trivial) break;
                }
                if (!non_trivial && phi.entry_arg != kNoValue) consider(phi.entry_arg);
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
            if (phi.entry_arg != kNoValue) phi.entry_arg = find_root(phi.entry_arg);
        }
        for (auto& inst : block.insts) {
            for (auto& [r, v] : inst.reads) v = find_root(v);
        }
    }
}

}  // namespace

// Issue #527: the literal-counted exemption.  A loop whose own latch advances
// a scalar counter by a constant and whose branch leaves the loop on a scalar
// compare of that counter against a loop-invariant constant has a finite
// iteration count the program states itself, so the stage-scaled cap does not
// bound it; the lift leaves such a loop unguarded.  The test is deliberately
// narrow - one latch, a header phi, an add by a constant and a compare with a
// constant that controls an exit edge - and every shape it cannot prove stays
// capped.
bool LoopIsLiteralCounted(const IrProgram& program, const LoopRegion& loop) {
    if (loop.latches.size() != 1u) return false;
    if (loop.header >= program.blocks.size()) return false;
    const size_t latch = loop.latches[0];
    if (latch >= program.blocks.size()) return false;
    const IrBlock& header = program.blocks[loop.header];
    if (loop.blocks.empty()) return false;
    auto in_loop = [&](size_t b) {
        return std::binary_search(loop.blocks.begin(), loop.blocks.end(), b);
    };

    // Where each SSA value is defined, so a compare operand or an increment can
    // be followed to the instruction that made it.
    struct Def {
        size_t block = 0;
        const IrInst* inst = nullptr;
    };
    std::unordered_map<Value, Def> defs;
    for (size_t b = 0; b < program.blocks.size(); ++b) {
        for (const IrInst& inst : program.blocks[b].insts) {
            for (const auto& [reg, value] : inst.writes) {
                (void)reg;
                if (value != kNoValue && defs.find(value) == defs.end()) {
                    defs.emplace(value, Def{b, &inst});
                }
            }
        }
    }
    auto read_value = [](const IrInst& inst, Reg reg) -> Value {
        for (const auto& [r, v] : inst.reads) {
            if (r == reg) return v;
        }
        return kNoValue;
    };
    auto machine_name = [](const IrInst& inst) -> std::string_view {
        return inst.machine.name ? std::string_view(inst.machine.name) : std::string_view{};
    };
    // The constant an operand states, either inline in the instruction or
    // through a scalar move that sits outside the loop and never changes.
    auto constant_operand = [&](const IrInst& inst, const Operand& op)
        -> std::optional<uint32_t> {
        if (const auto c = ConstantOperand(inst.machine, op)) return c;
        if (op.kind != Operand::Kind::Scalar) return std::nullopt;
        const Value v = read_value(inst, Reg::S(op.code));
        if (v == kNoValue) return std::nullopt;
        const auto it = defs.find(v);
        if (it == defs.end() || it->second.inst == nullptr) return std::nullopt;
        if (in_loop(it->second.block)) return std::nullopt;
        const IrInst& def = *it->second.inst;
        if (machine_name(def) != "s_mov_b32") return std::nullopt;
        const auto* sop = std::get_if<SopFields>(&def.fields);
        if (sop == nullptr || sop->src.empty()) return std::nullopt;
        return ConstantOperand(def.machine, sop->src[0]);
    };

    for (const Phi& phi : header.phis) {
        if (phi.reg.kind != Reg::Kind::S) continue;
        // The incoming value the back edge hands the counter phi.
        Value latch_in = kNoValue;
        for (size_t k = 0; k < header.preds.size() && k < phi.args.size(); ++k) {
            if (header.preds[k] == latch) latch_in = phi.args[k];
        }
        if (latch_in == kNoValue) continue;
        // That value must be the counter plus (or minus) a constant, emitted
        // in the latch block.
        const auto inc_def = defs.find(latch_in);
        if (inc_def == defs.end() || inc_def->second.inst == nullptr) continue;
        if (inc_def->second.block != latch) continue;
        const IrInst& inc = *inc_def->second.inst;
        const std::string_view inc_name = machine_name(inc);
        if (inc_name != "s_add_u32" && inc_name != "s_add_i32") continue;
        const auto* inc_sop = std::get_if<SopFields>(&inc.fields);
        if (inc_sop == nullptr || inc_sop->src.size() < 2u) continue;
        bool inc_counter = false;
        bool inc_constant = false;
        for (const Operand& op : inc_sop->src) {
            const auto constant = constant_operand(inc, op);
            if (constant.has_value()) {
                // A zero step never changes the counter, so the loop would not
                // terminate by it.
                inc_constant = *constant != 0u;
            } else if (op.kind == Operand::Kind::Scalar && op.code == phi.reg.index &&
                       read_value(inc, phi.reg) == phi.value) {
                inc_counter = true;
            }
        }
        if (!inc_counter || !inc_constant) continue;

        // A scalar compare of that counter against a constant, anywhere in the
        // loop, whose SCC result drives a branch that leaves the loop.
        for (size_t b : loop.blocks) {
            if (b >= program.blocks.size()) continue;
            const IrBlock& blk = program.blocks[b];
            for (const IrInst& inst : blk.insts) {
                const std::string_view name = machine_name(inst);
                // Only an ordering compare against the constant proves the
                // counter reaches the exit (an equality compare can be missed
                // by a step that is not 1).
                const bool ordering =
                    name == "s_cmp_gt_i32" || name == "s_cmp_ge_i32" ||
                    name == "s_cmp_lt_i32" || name == "s_cmp_le_i32" ||
                    name == "s_cmp_gt_u32" || name == "s_cmp_ge_u32" ||
                    name == "s_cmp_lt_u32" || name == "s_cmp_le_u32";
                if (!ordering) continue;
                const auto* sop = std::get_if<SopFields>(&inst.fields);
                if (sop == nullptr || sop->src.size() < 2u) continue;
                Value scc_value = kNoValue;
                for (const auto& [reg, value] : inst.writes) {
                    if (reg.kind == Reg::Kind::Scc) scc_value = value;
                }
                if (scc_value == kNoValue) continue;
                bool cmp_counter = false;
                bool cmp_constant = false;
                for (const Operand& op : sop->src) {
                    if (op.kind == Operand::Kind::Scalar && op.code == phi.reg.index) {
                        const Value v = read_value(inst, phi.reg);
                        if (v == phi.value || v == latch_in) cmp_counter = true;
                    } else if (constant_operand(inst, op).has_value()) {
                        cmp_constant = true;
                    }
                }
                if (!cmp_counter || !cmp_constant) continue;
                for (size_t branch_block : loop.blocks) {
                    if (branch_block >= program.blocks.size()) continue;
                    const IrBlock& branching = program.blocks[branch_block];
                    if (branching.exit.kind != Exit::Kind::Branch) continue;
                    if (branching.insts.empty()) continue;
                    Value tested = kNoValue;
                    for (const auto& [reg, value] : branching.insts.back().reads) {
                        if (reg.kind == Reg::Kind::Scc) tested = value;
                    }
                    if (tested != scc_value) continue;
                    const bool taken_inside = in_loop(branching.exit.taken);
                    const bool not_taken_inside = in_loop(branching.exit.not_taken);
                    if (taken_inside != not_taken_inside) return true;
                }
            }
        }
    }
    return false;
}

Status BuildSsaIr(
    const uint8_t* code,
    size_t size,
    bool wave64,
    uint16_t vgprs,
    IrProgram& out_program,
    uint16_t sgprs) {
    out_program = IrProgram{};
    out_program.wave64 = wave64;
    out_program.vgprs = vgprs;
    out_program.sgprs = sgprs;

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
            blocks[b].exit = Exit{Exit::Kind::Jump, ft, 0, {}};
            continue;
        }

        const bool ends = (flow.kind != FlowKind::Next) ||
                          (!has_next || std::binary_search(leaders.begin(), leaders.end(), next_off));
        if (ends) {
            if (flow.kind == FlowKind::Next) {
                if (!has_next) return Status::Error(StatusCode::ShaderError, "Program falls off end");
                const size_t ft = block_at(next_off);
                blocks[b].exit = Exit{Exit::Kind::Jump, ft, 0, {}};
            } else if (flow.kind == FlowKind::Jump) {
                const size_t t = block_at(flow.target);
                if (t == SIZE_MAX) return Status::Error(StatusCode::ShaderError, "Jump into instruction");
                blocks[b].exit = Exit{Exit::Kind::Jump, t, 0, {}};
            } else if (flow.kind == FlowKind::Branch) {
                if (!has_next) return Status::Error(StatusCode::ShaderError, "Branch falls off end");
                const size_t t = block_at(flow.target);
                const size_t nt = block_at(next_off);
                if (t == SIZE_MAX || nt == SIZE_MAX) {
                    return Status::Error(StatusCode::ShaderError, "Branch into instruction");
                }
                blocks[b].exit = Exit{Exit::Kind::Branch, t, nt, {}};
            } else if (flow.kind == FlowKind::Indirect) {
                blocks[b].exit = Exit{Exit::Kind::Indirect, 0, 0, {}};
            } else {
                blocks[b].exit = Exit{Exit::Kind::End, 0, 0, {}};
            }
        }

        const std::string_view name = machine.name ? std::string_view(machine.name) : std::string_view{};
        DecodedFields fields = DecodeFields(machine, wave64 ? 64 : 32);
        bool dropped = false;
        std::vector<Reg> reads, writes;
        st = ComputeEffects(machine, fields, name, lanes, vgprs, sgprs, dropped, reads, writes);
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

    // The bounded targets of every indirect branch, then the flow graph itself:
    // an irreducible cycle is duplicated per entry so that the dominance-based
    // structuring that follows has one entry per loop to describe.
    ResolveBoundedIndirectExits(list, leaders, blocks);
    out_program.irreducible_splits = MakeFlowReducible(blocks);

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
            std::vector<size_t> successors;
            CollectSuccessors(blocks[b], successors);
            for (size_t s : successors) {
                for (size_t w = 0; w < kRegWords; ++w) out[w] |= live_in[s][w];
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

    // Stage i354: whether the program's first block keeps the state the program
    // entered it with when that block is also reached by an edge (a loop whose
    // back edge lands on the program's own first block).  Read once per build.
    const bool entry_edge_wiring = EntryPhiWiringEnabled();
    for (size_t b : order) {
        current.fill(kNoValue);
        auto& block = blocks[b];
        RegSetForEach(live_in[b], [&](Reg r) {
            if (block.preds.empty()) {
                const Value v = new_value();
                out_program.inputs.emplace_back(r, v);
                current[RegIndex(r)] = v;
            } else if (entry_edge_wiring && b == 0u) {
                // The program starts in block 0, so a register live in here is
                // read from the state the program started with and from every
                // predecessor edge alike.  The block holds a phi whose entry
                // incoming is the program input; the per-predecessor incoming
                // values are filled in by the second pass below, once every
                // block has been renamed.
                const Value in = new_value();
                out_program.inputs.emplace_back(r, in);
                const Value v = new_value();
                Phi phi{};
                phi.reg = r;
                phi.value = v;
                phi.entry_arg = in;
                block.phis.push_back(std::move(phi));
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
