#include "blackwall/gpu/rdna2_lifter.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/rdna2_ir.h"

namespace blackwall::rdna2 {

namespace {

uint16_t DxbcProgramTypeForStage(HwStage stage) {
    switch (stage) {
        case HwStage::Ps: return 0;
        case HwStage::Vs: return 1;
        case HwStage::Gs: return 2;
        case HwStage::Hs: return 3;
        case HwStage::Cs: return 5;
        case HwStage::Ms: return 14;
        case HwStage::Ls: return 1;
    }
    return 5;
}

const char* ShaderModelTag(HwStage stage) {
    switch (stage) {
        case HwStage::Ps: return "ps";
        case HwStage::Vs: return "vs";
        case HwStage::Gs: return "gs";
        case HwStage::Hs: return "hs";
        case HwStage::Cs: return "cs";
        case HwStage::Ms: return "ms";
        case HwStage::Ls: return "vs";
    }
    return "cs";
}

uint32_t InlineConstBits(uint8_t code) {
    if (code >= 128u && code <= 192u) {
        return static_cast<uint32_t>(code - 128u);
    }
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
        case 248u: return 0x3E22F983u;  // 1 / (2*pi)
        default: return 0u;
    }
}

uint8_t PsvStageForHwStage(HwStage stage) {
    switch (stage) {
        case HwStage::Ps: return 0;
        case HwStage::Vs:
        case HwStage::Ls: return 1;
        case HwStage::Gs: return 2;
        case HwStage::Hs: return 3;
        case HwStage::Cs: return 5;
        case HwStage::Ms: return 13;
    }
    return 5;
}

}  // namespace

Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc) {
    out_dxbc.clear();
    IrProgram ir;
    Status st = BuildSsaIr(
        program.code.data(),
        program.code.size(),
        program.wave64,
        program.vgprs,
        ir);
    if (!st.ok()) return st;

    dxil::BitcodeModule mod;
    const dxil::Ty void_t = mod.Void();
    const dxil::Ty i1_t = mod.Int(1);
    const dxil::Ty i8_t = mod.Int(8);
    const dxil::Ty i32_t = mod.Int(32);
    const dxil::Ty f32_t = mod.Float();
    const dxil::Ty main_ty = mod.FuncTy(void_t, {});
    (void)mod.Ptr(main_ty);
    const dxil::V main_fn = mod.Function("main", main_ty, dxil::Attr::NoUnwind, true);

    const dxil::Ty store_out_f32_ty = mod.FuncTy(void_t, {i32_t, i32_t, i32_t, i8_t, f32_t});
    (void)mod.Ptr(store_out_f32_ty);

    // External function types (declared lazily only when actually used).
    const dxil::Ty handle_ty = mod.NamedStruct("dx.types.Handle", {mod.Ptr(i8_t)});
    const dxil::Ty res_ret_i32_ty = mod.NamedStruct("dx.types.ResRet.i32", {i32_t, i32_t, i32_t, i32_t, i32_t});
    const dxil::Ty res_ret_f32_ty = mod.NamedStruct("dx.types.ResRet.f32", {f32_t, f32_t, f32_t, f32_t, i32_t});
    const dxil::Ty create_handle_ty = mod.FuncTy(handle_ty, {i32_t, i8_t, i32_t, i32_t, i1_t});
    const dxil::Ty raw_buf_load_ty = mod.FuncTy(res_ret_i32_ty, {i32_t, handle_ty, i32_t, i32_t, i8_t, i32_t});
    const dxil::Ty raw_buf_store_ty = mod.FuncTy(
        void_t, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t, i32_t, i8_t, i32_t});
    const dxil::Ty tex_load_ty = mod.FuncTy(
        res_ret_f32_ty, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t, i32_t, i32_t});
    const dxil::Ty rq_alloc_ty = mod.FuncTy(i32_t, {i32_t, i32_t});
    const dxil::Ty rq_trace_ty = mod.FuncTy(
        void_t,
        {i32_t, i32_t, handle_ty, i32_t, i32_t, f32_t, f32_t, f32_t, f32_t, f32_t, f32_t, f32_t, f32_t});
    const dxil::Ty rq_proceed_ty = mod.FuncTy(i1_t, {i32_t, i32_t});
    const dxil::Ty rq_status_ty = mod.FuncTy(i32_t, {i32_t, i32_t});
    const dxil::Ty rq_rayt_ty = mod.FuncTy(f32_t, {i32_t, i32_t});
    const dxil::Ty unary_f32_ty = mod.FuncTy(f32_t, {i32_t, f32_t});
    const dxil::Ty binary_f32_ty = mod.FuncTy(f32_t, {i32_t, f32_t, f32_t});
    const dxil::Ty unary_bits_i32_ty = mod.FuncTy(i32_t, {i32_t, i32_t});
    const dxil::Ty legacy_f32_to_f16_ty = mod.FuncTy(i32_t, {i32_t, f32_t});
    const dxil::Ty legacy_f16_to_f32_ty = mod.FuncTy(f32_t, {i32_t, i32_t});
    const dxil::Ty barrier_ty = mod.FuncTy(void_t, {i32_t, i32_t});
    const dxil::Ty wave_lane_idx_ty = mod.FuncTy(i32_t, {i32_t});
    const dxil::Ty wave_read_first_ty = mod.FuncTy(i32_t, {i32_t, i32_t});
    const dxil::Ty wave_read_at_ty = mod.FuncTy(i32_t, {i32_t, i32_t, i32_t});

    // Track which external functions are actually used so we only declare
    // those referenced by the shader (the DXIL validator rejects unused externals).
    bool use_store_out_f32 = false;
    bool use_create_handle = false;
    bool use_raw_buf_load = false;
    bool use_raw_buf_store = false;
    bool use_tex_load = false;
    bool use_ray_query = false;
    bool use_unary_f32 = false;
    bool use_binary_f32 = false;
    bool use_unary_bits = false;
    bool use_legacy_f32_to_f16 = false;
    bool use_legacy_f16_to_f32 = false;
    bool use_barrier = false;
    bool use_wave_lane_idx = false;
    bool use_wave_read_first = false;
    bool use_wave_read_at = false;
    bool use_lds = false;
    dxil::V store_out_f32_fn{};
    dxil::V create_handle_fn{};
    dxil::V raw_buf_load_fn{};
    dxil::V raw_buf_store_fn{};
    dxil::V tex_load_fn{};
    dxil::V rq_alloc_fn{};
    dxil::V rq_trace_fn{};
    dxil::V rq_proceed_fn{};
    dxil::V rq_status_fn{};
    dxil::V rq_rayt_fn{};
    dxil::V unary_f32_fn{};
    dxil::V binary_f32_fn{};
    dxil::V unary_bits_fn{};
    dxil::V legacy_f32_to_f16_fn{};
    dxil::V legacy_f16_to_f32_fn{};
    dxil::V barrier_fn{};
    dxil::V wave_lane_idx_fn{};
    dxil::V wave_read_first_fn{};
    dxil::V wave_read_at_fn{};
    dxil::V lds_global{};

    auto ensure_store_out_f32 = [&]() -> dxil::V {
        if (!use_store_out_f32) {
            use_store_out_f32 = true;
            store_out_f32_fn = mod.Function(
                "dx.op.storeOutput.f32", store_out_f32_ty, dxil::Attr::NoUnwind, false);
        }
        return store_out_f32_fn;
    };
    auto ensure_create_handle = [&]() -> dxil::V {
        if (!use_create_handle) {
            use_create_handle = true;
            create_handle_fn = mod.Function(
                "dx.op.createHandle", create_handle_ty, dxil::Attr::ReadOnly, false);
        }
        return create_handle_fn;
    };
    auto ensure_raw_buf_load = [&]() -> dxil::V {
        if (!use_raw_buf_load) {
            use_raw_buf_load = true;
            raw_buf_load_fn = mod.Function(
                "dx.op.rawBufferLoad.i32", raw_buf_load_ty, dxil::Attr::ReadOnly, false);
        }
        return raw_buf_load_fn;
    };
    auto ensure_raw_buf_store = [&]() -> dxil::V {
        if (!use_raw_buf_store) {
            use_raw_buf_store = true;
            raw_buf_store_fn = mod.Function(
                "dx.op.rawBufferStore.i32", raw_buf_store_ty, dxil::Attr::NoUnwind, false);
        }
        return raw_buf_store_fn;
    };
    auto ensure_tex_load = [&]() -> dxil::V {
        if (!use_tex_load) {
            use_tex_load = true;
            tex_load_fn = mod.Function(
                "dx.op.textureLoad.f32", tex_load_ty, dxil::Attr::ReadOnly, false);
        }
        return tex_load_fn;
    };
    auto ensure_ray_query = [&]() {
        if (!use_ray_query) {
            use_ray_query = true;
            rq_alloc_fn = mod.Function("dx.op.rayQuery_Allocate", rq_alloc_ty, dxil::Attr::NoUnwind, false);
            rq_trace_fn = mod.Function("dx.op.rayQuery_TraceRayInline", rq_trace_ty, dxil::Attr::NoUnwind, false);
            rq_proceed_fn = mod.Function("dx.op.rayQuery_Proceed", rq_proceed_ty, dxil::Attr::NoUnwind, false);
            rq_status_fn = mod.Function("dx.op.rayQuery_CommittedStatus", rq_status_ty, dxil::Attr::ReadOnly, false);
            rq_rayt_fn = mod.Function("dx.op.rayQuery_CommittedRayT", rq_rayt_ty, dxil::Attr::ReadOnly, false);
        }
    };
    auto ensure_unary_f32 = [&]() -> dxil::V {
        if (!use_unary_f32) {
            use_unary_f32 = true;
            unary_f32_fn = mod.Function("dx.op.unary.f32", unary_f32_ty, dxil::Attr::ReadNone, false);
        }
        return unary_f32_fn;
    };
    auto ensure_binary_f32 = [&]() -> dxil::V {
        if (!use_binary_f32) {
            use_binary_f32 = true;
            binary_f32_fn = mod.Function("dx.op.binary.f32", binary_f32_ty, dxil::Attr::ReadNone, false);
        }
        return binary_f32_fn;
    };
    auto ensure_unary_bits = [&]() -> dxil::V {
        if (!use_unary_bits) {
            use_unary_bits = true;
            unary_bits_fn = mod.Function("dx.op.unaryBits.i32", unary_bits_i32_ty, dxil::Attr::ReadNone, false);
        }
        return unary_bits_fn;
    };
    auto ensure_legacy_f32_to_f16 = [&]() -> dxil::V {
        if (!use_legacy_f32_to_f16) {
            use_legacy_f32_to_f16 = true;
            legacy_f32_to_f16_fn = mod.Function("dx.op.legacyF32ToF16", legacy_f32_to_f16_ty, dxil::Attr::ReadNone, false);
        }
        return legacy_f32_to_f16_fn;
    };
    auto ensure_legacy_f16_to_f32 = [&]() -> dxil::V {
        if (!use_legacy_f16_to_f32) {
            use_legacy_f16_to_f32 = true;
            legacy_f16_to_f32_fn = mod.Function("dx.op.legacyF16ToF32", legacy_f16_to_f32_ty, dxil::Attr::ReadNone, false);
        }
        return legacy_f16_to_f32_fn;
    };
    auto ensure_barrier = [&]() -> dxil::V {
        if (!use_barrier) {
            use_barrier = true;
            barrier_fn = mod.Function("dx.op.barrier", barrier_ty, dxil::Attr::NoUnwind, false);
        }
        return barrier_fn;
    };
    auto ensure_wave_lane_idx = [&]() -> dxil::V {
        if (!use_wave_lane_idx) {
            use_wave_lane_idx = true;
            wave_lane_idx_fn = mod.Function("dx.op.waveGetLaneIndex", wave_lane_idx_ty, dxil::Attr::ReadNone, false);
        }
        return wave_lane_idx_fn;
    };
    auto ensure_wave_read_first = [&]() -> dxil::V {
        if (!use_wave_read_first) {
            use_wave_read_first = true;
            wave_read_first_fn = mod.Function("dx.op.waveReadLaneFirst.i32", wave_read_first_ty, dxil::Attr::ReadNone, false);
        }
        return wave_read_first_fn;
    };
    auto ensure_wave_read_at = [&]() -> dxil::V {
        if (!use_wave_read_at) {
            use_wave_read_at = true;
            wave_read_at_fn = mod.Function("dx.op.waveReadLaneAt.i32", wave_read_at_ty, dxil::Attr::ReadNone, false);
        }
        return wave_read_at_fn;
    };
    const uint32_t lds_dwords = std::max<uint32_t>(1024u, (program.lds_bytes + 3u) / 4u);
    auto ensure_lds = [&]() -> dxil::V {
        if (!use_lds) {
            use_lds = true;
            lds_global = mod.Global("lds", mod.Array(lds_dwords, i32_t), 3u);
        }
        return lds_global;
    };

    std::vector<dxil::SigElement> outputs;
    std::vector<dxil::PsvBinding> bindings;
    auto record_binding = [&](uint32_t psv_kind, uint32_t dxil_kind, uint32_t reg) {
        for (const auto& b : bindings) {
            if (b.kind == psv_kind && b.reg == reg) return;
        }
        bindings.push_back({psv_kind, 0u, reg, dxil_kind});
    };
    dxil::V exec_pred = mod.Bool(true);

    std::vector<size_t> dxil_blocks;
    dxil_blocks.reserve(ir.blocks.size());
    for (size_t i = 0; i < ir.blocks.size(); ++i) {
        dxil_blocks.push_back(mod.NewBlock());
    }

    std::unordered_map<Value, dxil::V> val_map;
    for (const auto& [reg, ssa_val] : ir.inputs) {
        if (reg.kind == Reg::Kind::Scc) {
            val_map[ssa_val] = mod.Bool(false);
        } else {
            val_map[ssa_val] = mod.I32(0);
        }
    }

    // Pre-create DXIL Phis for all IR Phis
    std::vector<std::vector<dxil::V>> block_phis(ir.blocks.size());
    for (size_t b = 0; b < ir.blocks.size(); ++b) {
        for (const auto& phi : ir.blocks[b].phis) {
            const dxil::Ty pty = (phi.reg.kind == Reg::Kind::Scc) ? i1_t : i32_t;
            const dxil::V dphi = mod.EmitPhi(dxil_blocks[b], pty);
            val_map[phi.value] = dphi;
            block_phis[b].push_back(dphi);
        }
    }

    auto get_val = [&](Value v, dxil::Ty expected_ty) -> dxil::V {
        auto it = val_map.find(v);
        if (it != val_map.end()) return it->second;
        return (expected_ty == i1_t) ? mod.Bool(false) : mod.I32(0);
    };

    auto read_op = [&](size_t b, const IrInst& inst, const Operand& op) -> dxil::V {
        if (op.kind == Operand::Kind::Literal) {
            return mod.I32(op.literal);
        }
        if (op.kind == Operand::Kind::Const) {
            if (op.code == 253u) {
                if (auto v = [&]() -> Value {
                        for (const auto& [r, sv] : inst.reads) {
                            if (r.kind == Reg::Kind::Scc) return sv;
                        }
                        return kNoValue;
                    }(); v != kNoValue) {
                    return mod.EmitCast(b, dxil::Cast::ZExt, get_val(v, i1_t), i32_t);
                }
            }
            return mod.I32(InlineConstBits(op.code));
        }
        if (op.kind == Operand::Kind::Scalar) {
            if (op.code == kOperandNull) return mod.I32(0);
            for (const auto& [r, sv] : inst.reads) {
                if (r == Reg::S(op.code)) return get_val(sv, i32_t);
            }
        }
        if (op.kind == Operand::Kind::Vector) {
            for (const auto& [r, sv] : inst.reads) {
                if (r == Reg::V(op.code)) return get_val(sv, i32_t);
            }
        }
        return mod.I32(0);
    };

    auto read_f32 = [&](size_t b, const IrInst& inst, const Operand& op) -> dxil::V {
        const dxil::V raw = read_op(b, inst, op);
        return mod.EmitCast(b, dxil::Cast::Bitcast, raw, f32_t);
    };

    auto assign_first_write = [&](const IrInst& inst, dxil::V v) {
        if (!inst.writes.empty()) {
            val_map[inst.writes[0].second] = v;
        }
    };

    auto assign_scc_write = [&](const IrInst& inst, dxil::V cond_i1) {
        for (const auto& [r, sv] : inst.writes) {
            if (r.kind == Reg::Kind::Scc) {
                val_map[sv] = cond_i1;
            }
        }
    };

    for (size_t b = 0; b < ir.blocks.size(); ++b) {
        const size_t db = dxil_blocks[b];
        const auto& block = ir.blocks[b];
        for (const auto& inst : block.insts) {
            const std::string_view name =
                inst.machine.name ? std::string_view(inst.machine.name) : std::string_view{};

            if (const auto* sop = std::get_if<SopFields>(&inst.fields)) {
                if ((name == "s_mov_b32" || name == "s_movk_i32") && sop->dst.has_value()) {
                    const dxil::V v = (name == "s_movk_i32" && sop->imm.has_value())
                                          ? mod.I32(static_cast<uint32_t>(static_cast<int32_t>(
                                                static_cast<int16_t>(*sop->imm))))
                                          : read_op(db, inst, sop->src[0]);
                    assign_first_write(inst, v);
                } else if ((name == "s_add_u32" || name == "s_add_i32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(db, inst, sop->src[0]);
                    const dxil::V c = read_op(db, inst, sop->src[1]);
                    const dxil::V res = mod.EmitBin(db, dxil::Bin::Add, a, c);
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(db, dxil::pred::kNe, res, mod.I32(0)));
                } else if ((name == "s_sub_u32" || name == "s_sub_i32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(db, inst, sop->src[0]);
                    const dxil::V c = read_op(db, inst, sop->src[1]);
                    const dxil::V res = mod.EmitBin(db, dxil::Bin::Sub, a, c);
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(db, dxil::pred::kNe, res, mod.I32(0)));
                } else if (name == "s_and_b32" && sop->src.size() >= 2) {
                    const dxil::V res = mod.EmitBin(
                        db, dxil::Bin::And, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1]));
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(db, dxil::pred::kNe, res, mod.I32(0)));
                } else if (name == "s_or_b32" && sop->src.size() >= 2) {
                    const dxil::V res = mod.EmitBin(
                        db, dxil::Bin::Or, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1]));
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(db, dxil::pred::kNe, res, mod.I32(0)));
                } else if (name == "s_xor_b32" && sop->src.size() >= 2) {
                    const dxil::V res = mod.EmitBin(
                        db, dxil::Bin::Xor, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1]));
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(db, dxil::pred::kNe, res, mod.I32(0)));
                } else if (name == "s_cmp_eq_u32" || name == "s_cmp_eq_i32") {
                    const dxil::V c = mod.EmitCmp(
                        db, dxil::pred::kEq, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1]));
                    assign_scc_write(inst, c);
                } else if (name == "s_cmp_lg_u32" || name == "s_cmp_lg_i32") {
                    const dxil::V c = mod.EmitCmp(
                        db, dxil::pred::kNe, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1]));
                    assign_scc_write(inst, c);
                } else if (name == "s_cmp_lt_u32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        db, dxil::pred::kUltI, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1])));
                } else if (name == "s_cmp_lt_i32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        db, dxil::pred::kSlt, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1])));
                } else if (name == "s_cmp_gt_u32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        db, dxil::pred::kUgtI, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1])));
                } else if (name == "s_cmp_gt_i32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        db, dxil::pred::kSgt, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1])));
                } else if (name == "s_cmp_le_u32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        db, dxil::pred::kUleI, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1])));
                } else if (name == "s_cmp_le_i32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        db, dxil::pred::kSle, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1])));
                } else if (name == "s_cmp_ge_u32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        db, dxil::pred::kUgeI, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1])));
                } else if (name == "s_cmp_ge_i32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        db, dxil::pred::kSge, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1])));
                } else if (name == "s_mul_i32" && sop->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        db, dxil::Bin::Mul, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1])));
                } else if ((name == "s_andn2_b32" || name == "s_orn2_b32" || name == "s_nand_b32" ||
                            name == "s_nor_b32" || name == "s_xnor_b32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(db, inst, sop->src[0]);
                    dxil::V bval = read_op(db, inst, sop->src[1]);
                    if (name == "s_andn2_b32" || name == "s_orn2_b32") {
                        bval = mod.EmitBin(db, dxil::Bin::Xor, bval, mod.I32(UINT32_MAX));
                    }
                    const dxil::Bin bop = (name == "s_andn2_b32" || name == "s_nand_b32")
                                              ? dxil::Bin::And
                                              : ((name == "s_orn2_b32" || name == "s_nor_b32") ? dxil::Bin::Or : dxil::Bin::Xor);
                    dxil::V res = mod.EmitBin(db, bop, a, bval);
                    if (name == "s_nand_b32" || name == "s_nor_b32" || name == "s_xnor_b32") {
                        res = mod.EmitBin(db, dxil::Bin::Xor, res, mod.I32(UINT32_MAX));
                    }
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(db, dxil::pred::kNe, res, mod.I32(0)));
                } else if ((name == "s_lshl_b32" || name == "s_lshr_b32" || name == "s_ashr_i32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(db, inst, sop->src[0]);
                    const dxil::V sh = mod.EmitBin(db, dxil::Bin::And, read_op(db, inst, sop->src[1]), mod.I32(31u));
                    const dxil::Bin bop = (name == "s_lshl_b32")
                                              ? dxil::Bin::Shl
                                              : (name == "s_lshr_b32" ? dxil::Bin::LShr : dxil::Bin::AShr);
                    const dxil::V res = mod.EmitBin(db, bop, a, sh);
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(db, dxil::pred::kNe, res, mod.I32(0)));
                } else if ((name == "s_lshl1_add_u32" || name == "s_lshl2_add_u32" ||
                            name == "s_lshl3_add_u32" || name == "s_lshl4_add_u32") && sop->src.size() >= 2) {
                    const uint32_t shift = static_cast<uint32_t>(name[6] - '0');
                    const dxil::V t = mod.EmitBin(db, dxil::Bin::Shl, read_op(db, inst, sop->src[0]), mod.I32(shift));
                    const dxil::V res = mod.EmitBin(db, dxil::Bin::Add, t, read_op(db, inst, sop->src[1]));
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(db, dxil::pred::kUltI, res, t));
                } else if ((name == "s_min_u32" || name == "s_max_u32" || name == "s_min_i32" || name == "s_max_i32") &&
                           sop->src.size() >= 2) {
                    const dxil::V a = read_op(db, inst, sop->src[0]);
                    const dxil::V c = read_op(db, inst, sop->src[1]);
                    const uint8_t p = (name == "s_min_u32") ? dxil::pred::kUltI
                                      : (name == "s_max_u32" ? dxil::pred::kUgtI
                                                             : (name == "s_min_i32" ? dxil::pred::kSlt : dxil::pred::kSgt));
                    const dxil::V cond = mod.EmitCmp(db, p, a, c);
                    assign_first_write(inst, mod.EmitSelect(db, cond, a, c));
                    assign_scc_write(inst, cond);
                } else if (name == "s_abs_i32" && !sop->src.empty()) {
                    const dxil::V a = read_op(db, inst, sop->src[0]);
                    const dxil::V neg = mod.EmitCmp(db, dxil::pred::kSlt, a, mod.I32(0));
                    const dxil::V na = mod.EmitBin(db, dxil::Bin::Sub, mod.I32(0), a);
                    assign_first_write(inst, mod.EmitSelect(db, neg, na, a));
                    assign_scc_write(inst, mod.EmitCmp(db, dxil::pred::kNe, a, mod.I32(0)));
                } else if (name == "s_cselect_b32" && sop->src.size() >= 2) {
                    dxil::V scc_val = mod.Bool(false);
                    for (const auto& [r, sv] : inst.reads) {
                        if (r.kind == Reg::Kind::Scc) { scc_val = get_val(sv, i1_t); break; }
                    }
                    assign_first_write(inst, mod.EmitSelect(db, scc_val, read_op(db, inst, sop->src[0]), read_op(db, inst, sop->src[1])));
                } else if ((name == "s_bitcmp0_b32" || name == "s_bitcmp1_b32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(db, inst, sop->src[0]);
                    const dxil::V sh = mod.EmitBin(db, dxil::Bin::And, read_op(db, inst, sop->src[1]), mod.I32(31u));
                    const dxil::V bit = mod.EmitBin(db, dxil::Bin::And, mod.EmitBin(db, dxil::Bin::LShr, a, sh), mod.I32(1u));
                    const uint8_t p = (name == "s_bitcmp0_b32") ? dxil::pred::kEq : dxil::pred::kNe;
                    assign_scc_write(inst, mod.EmitCmp(db, p, bit, mod.I32(0)));
                } else if ((name == "s_bfe_u32" || name == "s_bfe_i32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(db, inst, sop->src[0]);
                    const dxil::V ctrl = read_op(db, inst, sop->src[1]);
                    const dxil::V off = mod.EmitBin(db, dxil::Bin::And, ctrl, mod.I32(31u));
                    const dxil::V w = mod.EmitBin(db, dxil::Bin::And, mod.EmitBin(db, dxil::Bin::LShr, ctrl, mod.I32(16u)), mod.I32(0x7Fu));
                    const dxil::V w_clamped = mod.EmitSelect(db, mod.EmitCmp(db, dxil::pred::kUgtI, w, mod.I32(32u)), mod.I32(32u), w);
                    const dxil::V w_zero = mod.EmitCmp(db, dxil::pred::kEq, w_clamped, mod.I32(0));
                    const dxil::V sh_left = mod.EmitBin(db, dxil::Bin::Sub, mod.I32(32u), w_clamped);
                    const dxil::V shifted = mod.EmitBin(db, dxil::Bin::LShr, a, off);
                    const dxil::V up = mod.EmitBin(db, dxil::Bin::Shl, shifted, sh_left);
                    const dxil::V down = mod.EmitBin(db, (name == "s_bfe_i32") ? dxil::Bin::AShr : dxil::Bin::LShr, up, sh_left);
                    const dxil::V res = mod.EmitSelect(db, w_zero, mod.I32(0), down);
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(db, dxil::pred::kNe, res, mod.I32(0)));
                } else if (name == "s_bfm_b32" && sop->src.size() >= 2) {
                    const dxil::V w = mod.EmitBin(db, dxil::Bin::And, read_op(db, inst, sop->src[0]), mod.I32(31u));
                    const dxil::V off = mod.EmitBin(db, dxil::Bin::And, read_op(db, inst, sop->src[1]), mod.I32(31u));
                    const dxil::V mask = mod.EmitBin(db, dxil::Bin::Sub, mod.EmitBin(db, dxil::Bin::Shl, mod.I32(1u), w), mod.I32(1u));
                    assign_first_write(inst, mod.EmitBin(db, dxil::Bin::Shl, mask, off));
                } else if ((name == "s_ff1_i32_b32" || name == "s_bcnt1_i32_b32") && !sop->src.empty()) {
                    const uint32_t op_id = (name == "s_ff1_i32_b32") ? 32u : 31u;
                    const dxil::V res = mod.EmitCall(db, ensure_unary_bits(), {mod.I32(op_id), read_op(db, inst, sop->src[0])});
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(db, dxil::pred::kNe, res, mod.I32(op_id == 32u ? UINT32_MAX : 0u)));
                } else if (name == "s_barrier") {
                    mod.EmitCall(db, ensure_barrier(), {mod.I32(80u), mod.I32(0x0B00u)});
                } else if (name.find("saveexec") != std::string_view::npos && !sop->src.empty()) {
                    const dxil::V mask = read_op(db, inst, sop->src[0]);
                    const dxil::V nonzero = mod.EmitCmp(db, dxil::pred::kNe, mask, mod.I32(0));
                    exec_pred = mod.EmitBin(db, dxil::Bin::And, exec_pred, nonzero);
                    assign_first_write(inst, mask);
                    assign_scc_write(inst, exec_pred);
                } else {
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                    }
                }
            } else if (const auto* smem = std::get_if<SmemFields>(&inst.fields)) {
                if (smem->data.has_value() && name.find("_load_") != std::string_view::npos) {
                    const uint32_t slot = static_cast<uint32_t>(smem->base.code >> 2);
                    record_binding(2u, 13u, slot);  // CBV
                    const dxil::V h = mod.EmitCall(
                        db, ensure_create_handle(), {mod.I32(57), mod.I8(2), mod.I32(slot), mod.I32(slot), mod.Bool(false)});
                    const dxil::V off = mod.I32(static_cast<uint32_t>(smem->offset));
                    const dxil::V res = mod.EmitCall(
                        db, ensure_raw_buf_load(), {mod.I32(139), h, off, mod.I32(0), mod.I8(0xF), mod.I32(4)});
                    for (uint8_t d = 0; d < inst.writes.size() && d < 4u; ++d) {
                        val_map[inst.writes[d].second] = mod.EmitExtract(db, res, d);
                    }
                } else {
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                    }
                }
            } else if (const auto* buf = std::get_if<BufferFields>(&inst.fields)) {
                const uint32_t slot = static_cast<uint32_t>(buf->rsrc.code >> 2);
                const dxil::V idx = buf->idxen ? read_op(db, inst, buf->addr) : mod.I32(0);
                const dxil::V off = mod.I32(buf->offset);
                if (name.find("_store_") != std::string_view::npos && buf->data.has_value()) {
                    record_binding(7u, 11u, slot);  // UAV
                    const dxil::V h = mod.EmitCall(
                        db, ensure_create_handle(), {mod.I32(57), mod.I8(1), mod.I32(slot), mod.I32(slot), mod.Bool(false)});
                    const dxil::V d0 = read_op(db, inst, *buf->data);
                    mod.EmitCall(
                        db, ensure_raw_buf_store(),
                        {mod.I32(140), h, idx, off, d0, mod.Undef(i32_t), mod.Undef(i32_t), mod.Undef(i32_t), mod.I8(1), mod.I32(4)});
                } else if (buf->data.has_value()) {
                    record_binding(4u, 11u, slot);  // SRV
                    const dxil::V h = mod.EmitCall(
                        db, ensure_create_handle(), {mod.I32(57), mod.I8(0), mod.I32(slot), mod.I32(slot), mod.Bool(false)});
                    const dxil::V res = mod.EmitCall(
                        db, ensure_raw_buf_load(), {mod.I32(139), h, idx, off, mod.I8(0xF), mod.I32(4)});
                    for (uint8_t d = 0; d < inst.writes.size() && d < 4u; ++d) {
                        val_map[inst.writes[d].second] = mod.EmitExtract(db, res, d);
                    }
                }
            } else if (const auto* img = std::get_if<ImageFields>(&inst.fields)) {
                const uint32_t slot = static_cast<uint32_t>(img->rsrc.code >> 2);
                if (name == "image_bvh_intersect_ray" || name == "image_bvh64_intersect_ray") {
                    // Lower RDNA2 BVH intersection to DXIL SM 6.5 inline RayQuery intrinsics.
                    ensure_ray_query();
                    record_binding(4u, 16u, slot);  // RTAccelerationStructure SRV (ResourceKind=16)
                    const dxil::V tlas_h = mod.EmitCall(
                        db, ensure_create_handle(), {mod.I32(57), mod.I8(0), mod.I32(slot), mod.I32(slot), mod.Bool(false)});
                    const dxil::V rq = mod.EmitCall(db, rq_alloc_fn, {mod.I32(178), mod.I32(0)});
                    auto f32_const = [&](float f) -> dxil::V {
                        uint32_t bits = 0;
                        std::memcpy(&bits, &f, 4);
                        return mod.F32Bits(bits);
                    };
                    auto addr_f32 = [&](size_t idx, float fallback) -> dxil::V {
                        if (idx < img->addr.size()) {
                            return mod.EmitCast(db, dxil::Cast::Bitcast, read_op(db, inst, img->addr[idx]), f32_t);
                        }
                        return f32_const(fallback);
                    };
                    const dxil::V ox = addr_f32(1, 0.0f);
                    const dxil::V oy = addr_f32(2, 0.0f);
                    const dxil::V oz = addr_f32(3, 0.0f);
                    const dxil::V tmax = addr_f32(4, 1e6f);
                    const dxil::V dx = addr_f32(5, 0.0f);
                    const dxil::V dy = addr_f32(6, 0.0f);
                    const dxil::V dz = addr_f32(7, 1.0f);
                    mod.EmitCall(db, rq_trace_fn,
                                 {mod.I32(179), rq, tlas_h, mod.I32(0), mod.I32(0xFFu),
                                  ox, oy, oz, f32_const(0.001f), dx, dy, dz, tmax});
                    (void)mod.EmitCall(db, rq_proceed_fn, {mod.I32(180), rq});
                    const dxil::V status = mod.EmitCall(db, rq_status_fn, {mod.I32(185), rq});
                    const dxil::V hit_t = mod.EmitCall(db, rq_rayt_fn, {mod.I32(189), rq});
                    const dxil::V hit_t_bits = mod.EmitCast(db, dxil::Cast::Bitcast, hit_t, i32_t);
                    for (uint8_t d = 0; d < inst.writes.size() && d < 4u; ++d) {
                        if (d == 0) {
                            val_map[inst.writes[d].second] = status;
                        } else if (d == 1) {
                            val_map[inst.writes[d].second] = hit_t_bits;
                        } else {
                            val_map[inst.writes[d].second] = mod.I32(0);
                        }
                    }
                } else {
                    record_binding(4u, 2u, slot);  // Texture2D SRV
                    const dxil::V h = mod.EmitCall(
                        db, ensure_create_handle(), {mod.I32(57), mod.I8(0), mod.I32(slot), mod.I32(slot), mod.Bool(false)});
                    const dxil::V c0 = img->addr.empty() ? mod.I32(0) : read_op(db, inst, img->addr[0]);
                    const dxil::V res = mod.EmitCall(
                        db, ensure_tex_load(),
                        {mod.I32(66), h, mod.I32(0), c0, mod.I32(0), mod.I32(0), mod.I32(0), mod.I32(0), mod.I32(0)});
                    for (uint8_t d = 0; d < inst.writes.size() && d < 4u; ++d) {
                        const dxil::V f = mod.EmitExtract(db, res, d);
                        val_map[inst.writes[d].second] = mod.EmitCast(db, dxil::Cast::Bitcast, f, i32_t);
                    }
                }
            } else if (const auto* valu = std::get_if<ValuFields>(&inst.fields)) {
                if (name == "v_mov_b32" && !valu->src.empty()) {
                    assign_first_write(inst, read_op(db, inst, valu->src[0]));
                } else if (name == "v_add_nc_u32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        db, dxil::Bin::Add, read_op(db, inst, valu->src[0]), read_op(db, inst, valu->src[1])));
                } else if (name == "v_sub_nc_u32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        db, dxil::Bin::Sub, read_op(db, inst, valu->src[0]), read_op(db, inst, valu->src[1])));
                } else if (name == "v_mul_lo_u32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        db, dxil::Bin::Mul, read_op(db, inst, valu->src[0]), read_op(db, inst, valu->src[1])));
                } else if (name == "v_and_b32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        db, dxil::Bin::And, read_op(db, inst, valu->src[0]), read_op(db, inst, valu->src[1])));
                } else if (name == "v_or_b32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        db, dxil::Bin::Or, read_op(db, inst, valu->src[0]), read_op(db, inst, valu->src[1])));
                } else if (name == "v_xor_b32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        db, dxil::Bin::Xor, read_op(db, inst, valu->src[0]), read_op(db, inst, valu->src[1])));
                } else if (name == "v_add_f32" && valu->src.size() >= 2) {
                    const dxil::V sum = mod.EmitBin(
                        db, dxil::Bin::Add, read_f32(db, inst, valu->src[0]), read_f32(db, inst, valu->src[1]));
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, sum, i32_t));
                } else if (name == "v_sub_f32" && valu->src.size() >= 2) {
                    const dxil::V diff = mod.EmitBin(
                        db, dxil::Bin::Sub, read_f32(db, inst, valu->src[0]), read_f32(db, inst, valu->src[1]));
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, diff, i32_t));
                } else if (name == "v_mul_f32" && valu->src.size() >= 2) {
                    const dxil::V prod = mod.EmitBin(
                        db, dxil::Bin::Mul, read_f32(db, inst, valu->src[0]), read_f32(db, inst, valu->src[1]));
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, prod, i32_t));
                } else if ((name == "v_fma_f32" || name == "v_mad_f32" || name == "v_madak_f32" || name == "v_madmk_f32") &&
                           valu->src.size() >= 3) {
                    const dxil::V prod = mod.EmitBin(
                        db, dxil::Bin::Mul, read_f32(db, inst, valu->src[0]), read_f32(db, inst, valu->src[1]));
                    const dxil::V fma = mod.EmitBin(
                        db, dxil::Bin::Add, prod, read_f32(db, inst, valu->src[2]));
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, fma, i32_t));
                } else if ((name == "v_add_co_u32" || name == "v_add_co_ci_u32") && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        db, dxil::Bin::Add, read_op(db, inst, valu->src[0]), read_op(db, inst, valu->src[1])));
                } else if (name == "v_sub_co_u32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        db, dxil::Bin::Sub, read_op(db, inst, valu->src[0]), read_op(db, inst, valu->src[1])));
                } else if ((name == "v_subrev_nc_u32" || name == "v_subrev_co_u32") && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        db, dxil::Bin::Sub, read_op(db, inst, valu->src[1]), read_op(db, inst, valu->src[0])));
                } else if (name == "v_subrev_f32" && valu->src.size() >= 2) {
                    const dxil::V diff = mod.EmitBin(
                        db, dxil::Bin::Sub, read_f32(db, inst, valu->src[1]), read_f32(db, inst, valu->src[0]));
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, diff, i32_t));
                } else if ((name == "v_mul_i32_i24" || name == "v_mul_u32_u24") && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        db, dxil::Bin::Mul, read_op(db, inst, valu->src[0]), read_op(db, inst, valu->src[1])));
                } else if ((name == "v_mad_u32_u24" || name == "v_mad_i32_i24") && valu->src.size() >= 3) {
                    const dxil::V prod = mod.EmitBin(
                        db, dxil::Bin::Mul, read_op(db, inst, valu->src[0]), read_op(db, inst, valu->src[1]));
                    assign_first_write(inst, mod.EmitBin(db, dxil::Bin::Add, prod, read_op(db, inst, valu->src[2])));
                } else if ((name == "v_lshlrev_b32" || name == "v_lshrrev_b32" || name == "v_ashrrev_i32") && valu->src.size() >= 2) {
                    const dxil::V sh = mod.EmitBin(db, dxil::Bin::And, read_op(db, inst, valu->src[0]), mod.I32(31u));
                    const dxil::V val = read_op(db, inst, valu->src[1]);
                    const dxil::Bin bop = (name == "v_lshlrev_b32")
                                              ? dxil::Bin::Shl
                                              : (name == "v_lshrrev_b32" ? dxil::Bin::LShr : dxil::Bin::AShr);
                    assign_first_write(inst, mod.EmitBin(db, bop, val, sh));
                } else if ((name == "v_bfe_u32" || name == "v_bfe_i32") && valu->src.size() >= 3) {
                    const dxil::V a = read_op(db, inst, valu->src[0]);
                    const dxil::V off = mod.EmitBin(db, dxil::Bin::And, read_op(db, inst, valu->src[1]), mod.I32(31u));
                    const dxil::V w = mod.EmitBin(db, dxil::Bin::And, read_op(db, inst, valu->src[2]), mod.I32(31u));
                    const dxil::V w_zero = mod.EmitCmp(db, dxil::pred::kEq, w, mod.I32(0));
                    const dxil::V sh_left = mod.EmitBin(db, dxil::Bin::Sub, mod.I32(32u), w);
                    const dxil::V shifted = mod.EmitBin(db, dxil::Bin::LShr, a, off);
                    const dxil::V up = mod.EmitBin(db, dxil::Bin::Shl, shifted, sh_left);
                    const dxil::V down = mod.EmitBin(db, (name == "v_bfe_i32") ? dxil::Bin::AShr : dxil::Bin::LShr, up, sh_left);
                    assign_first_write(inst, mod.EmitSelect(db, w_zero, mod.I32(0), down));
                } else if (name == "v_bfi_b32" && valu->src.size() >= 3) {
                    const dxil::V m = read_op(db, inst, valu->src[0]);
                    const dxil::V t = read_op(db, inst, valu->src[1]);
                    const dxil::V f = read_op(db, inst, valu->src[2]);
                    const dxil::V nm = mod.EmitBin(db, dxil::Bin::Xor, m, mod.I32(UINT32_MAX));
                    assign_first_write(inst, mod.EmitBin(db, dxil::Bin::Or, mod.EmitBin(db, dxil::Bin::And, m, t), mod.EmitBin(db, dxil::Bin::And, nm, f)));
                } else if (name == "v_alignbit_b32" && valu->src.size() >= 3) {
                    const dxil::V hi = read_op(db, inst, valu->src[0]);
                    const dxil::V lo = read_op(db, inst, valu->src[1]);
                    const dxil::V sh = mod.EmitBin(db, dxil::Bin::And, read_op(db, inst, valu->src[2]), mod.I32(31u));
                    const dxil::V inv = mod.EmitBin(db, dxil::Bin::Sub, mod.I32(32u), sh);
                    const dxil::V p1 = mod.EmitBin(db, dxil::Bin::LShr, lo, sh);
                    const dxil::V p2 = mod.EmitSelect(db, mod.EmitCmp(db, dxil::pred::kEq, sh, mod.I32(0)), mod.I32(0), mod.EmitBin(db, dxil::Bin::Shl, hi, inv));
                    assign_first_write(inst, mod.EmitBin(db, dxil::Bin::Or, p1, p2));
                } else if ((name == "v_min_f32" || name == "v_max_f32") && valu->src.size() >= 2) {
                    const uint32_t op_id = (name == "v_min_f32") ? 36u : 35u;
                    const dxil::V res = mod.EmitCall(db, ensure_binary_f32(), {mod.I32(op_id), read_f32(db, inst, valu->src[0]), read_f32(db, inst, valu->src[1])});
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, res, i32_t));
                } else if ((name == "v_min_i32" || name == "v_max_i32" || name == "v_min_u32" || name == "v_max_u32") && valu->src.size() >= 2) {
                    const dxil::V a = read_op(db, inst, valu->src[0]);
                    const dxil::V c = read_op(db, inst, valu->src[1]);
                    const uint8_t p = (name == "v_min_u32") ? dxil::pred::kUltI
                                      : (name == "v_max_u32" ? dxil::pred::kUgtI
                                                             : (name == "v_min_i32" ? dxil::pred::kSlt : dxil::pred::kSgt));
                    assign_first_write(inst, mod.EmitSelect(db, mod.EmitCmp(db, p, a, c), a, c));
                } else if ((name == "v_rcp_f32" || name == "v_rcp_iflag_f32") && !valu->src.empty()) {
                    const dxil::V res = mod.EmitBin(db, dxil::Bin::SDiv, mod.F32Bits(0x3F800000u), read_f32(db, inst, valu->src[0]));
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, res, i32_t));
                } else if (name == "v_fract_f32" && !valu->src.empty()) {
                    const dxil::V x = read_f32(db, inst, valu->src[0]);
                    const dxil::V fl = mod.EmitCall(db, ensure_unary_f32(), {mod.I32(27u), x});
                    const dxil::V res = mod.EmitBin(db, dxil::Bin::Sub, x, fl);
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, res, i32_t));
                } else if ((name == "v_rsq_f32" || name == "v_sqrt_f32" || name == "v_log_f32" || name == "v_exp_f32" ||
                            name == "v_trunc_f32" || name == "v_floor_f32" || name == "v_ceil_f32" ||
                            name == "v_rndne_f32" || name == "v_sin_f32" || name == "v_cos_f32") && !valu->src.empty()) {
                    uint32_t op_id = 24u;
                    if (name == "v_rsq_f32") op_id = 25u;
                    else if (name == "v_sqrt_f32") op_id = 24u;
                    else if (name == "v_log_f32") op_id = 23u;
                    else if (name == "v_exp_f32") op_id = 21u;
                    else if (name == "v_trunc_f32") op_id = 29u;
                    else if (name == "v_floor_f32") op_id = 27u;
                    else if (name == "v_ceil_f32") op_id = 28u;
                    else if (name == "v_rndne_f32") op_id = 26u;
                    else if (name == "v_sin_f32") op_id = 13u;
                    else if (name == "v_cos_f32") op_id = 12u;
                    const dxil::V res = mod.EmitCall(db, ensure_unary_f32(), {mod.I32(op_id), read_f32(db, inst, valu->src[0])});
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, res, i32_t));
                } else if ((name == "v_cvt_i32_f32" || name == "v_cvt_u32_f32") && !valu->src.empty()) {
                    const dxil::Cast cop = (name == "v_cvt_u32_f32") ? dxil::Cast::FpToUi : dxil::Cast::FpToSi;
                    assign_first_write(inst, mod.EmitCast(db, cop, read_f32(db, inst, valu->src[0]), i32_t));
                } else if ((name == "v_cvt_f32_i32" || name == "v_cvt_f32_u32") && !valu->src.empty()) {
                    const dxil::Cast cop = (name == "v_cvt_f32_i32") ? dxil::Cast::SiToFp : dxil::Cast::UiToFp;
                    const dxil::V f = mod.EmitCast(db, cop, read_op(db, inst, valu->src[0]), f32_t);
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, f, i32_t));
                } else if (name.rfind("v_cvt_f32_ubyte", 0) == 0 && !valu->src.empty()) {
                    const uint32_t byte_idx = static_cast<uint32_t>(name.back() - '0') & 3u;
                    const dxil::V shifted = mod.EmitBin(db, dxil::Bin::LShr, read_op(db, inst, valu->src[0]), mod.I32(byte_idx * 8u));
                    const dxil::V masked = mod.EmitBin(db, dxil::Bin::And, shifted, mod.I32(0xFFu));
                    const dxil::V f = mod.EmitCast(db, dxil::Cast::UiToFp, masked, f32_t);
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, f, i32_t));
                } else if (name == "v_cvt_f16_f32" && !valu->src.empty()) {
                    assign_first_write(inst, mod.EmitCall(db, ensure_legacy_f32_to_f16(), {mod.I32(130u), read_f32(db, inst, valu->src[0])}));
                } else if (name == "v_cvt_f32_f16" && !valu->src.empty()) {
                    const dxil::V f = mod.EmitCall(db, ensure_legacy_f16_to_f32(), {mod.I32(131u), read_op(db, inst, valu->src[0])});
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, f, i32_t));
                } else if (name == "v_cndmask_b32" && valu->src.size() >= 3) {
                    const dxil::V m = read_op(db, inst, valu->src[2]);
                    const dxil::V cond = mod.EmitCmp(db, dxil::pred::kNe, m, mod.I32(0));
                    assign_first_write(inst, mod.EmitSelect(db, cond, read_op(db, inst, valu->src[1]), read_op(db, inst, valu->src[0])));
                } else if (name.rfind("v_cmp_", 0) == 0 && valu->src.size() >= 2) {
                    const bool is_f32 = name.find("_f32") != std::string_view::npos;
                    const bool is_i32 = name.find("_i32") != std::string_view::npos;
                    uint8_t p = dxil::pred::kEq;
                    if (name.find("_eq_") != std::string_view::npos) p = is_f32 ? dxil::pred::kOeq : dxil::pred::kEq;
                    else if (name.find("_neq_") != std::string_view::npos || name.find("_ne_") != std::string_view::npos || name.find("_lg_") != std::string_view::npos)
                        p = is_f32 ? dxil::pred::kUne : dxil::pred::kNe;
                    else if (name.find("_lt_") != std::string_view::npos) p = is_f32 ? dxil::pred::kOlt : (is_i32 ? dxil::pred::kSlt : dxil::pred::kUltI);
                    else if (name.find("_le_") != std::string_view::npos) p = is_f32 ? dxil::pred::kOle : (is_i32 ? dxil::pred::kSle : dxil::pred::kUleI);
                    else if (name.find("_gt_") != std::string_view::npos) p = is_f32 ? dxil::pred::kOgt : (is_i32 ? dxil::pred::kSgt : dxil::pred::kUgtI);
                    else if (name.find("_ge_") != std::string_view::npos) p = is_f32 ? dxil::pred::kOge : (is_i32 ? dxil::pred::kSge : dxil::pred::kUgeI);
                    const dxil::V lhs = is_f32 ? read_f32(db, inst, valu->src[0]) : read_op(db, inst, valu->src[0]);
                    const dxil::V rhs = is_f32 ? read_f32(db, inst, valu->src[1]) : read_op(db, inst, valu->src[1]);
                    const dxil::V cond = mod.EmitCmp(db, p, lhs, rhs);
                    assign_first_write(inst, mod.EmitSelect(db, cond, mod.I32(UINT32_MAX), mod.I32(0)));
                } else if (name == "v_readfirstlane_b32" && !valu->src.empty()) {
                    assign_first_write(inst, mod.EmitCall(db, ensure_wave_read_first(), {mod.I32(118u), read_op(db, inst, valu->src[0])}));
                } else if (name == "v_readlane_b32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitCall(db, ensure_wave_read_at(), {mod.I32(117u), read_op(db, inst, valu->src[0]), read_op(db, inst, valu->src[1])}));
                } else if (name == "v_writelane_b32" && valu->src.size() >= 2 && valu->dst.has_value()) {
                    const dxil::V lane = mod.EmitCall(db, ensure_wave_lane_idx(), {mod.I32(111u)});
                    const dxil::V eq = mod.EmitCmp(db, dxil::pred::kEq, lane, read_op(db, inst, valu->src[1]));
                    const dxil::V old_v = read_op(db, inst, *valu->dst);
                    assign_first_write(inst, mod.EmitSelect(db, eq, read_op(db, inst, valu->src[0]), old_v));
                } else if ((name == "v_mbcnt_lo_u32_b32" || name == "v_mbcnt_hi_u32_b32") && valu->src.size() >= 2) {
                    const dxil::V lane = mod.EmitCall(db, ensure_wave_lane_idx(), {mod.I32(111u)});
                    dxil::V below = lane;
                    if (name == "v_mbcnt_hi_u32_b32") {
                        const dxil::V t = mod.EmitBin(db, dxil::Bin::Sub, lane, mod.I32(32u));
                        below = mod.EmitSelect(db, mod.EmitCmp(db, dxil::pred::kUltI, lane, mod.I32(32u)), mod.I32(0), t);
                    }
                    const dxil::V sh = mod.EmitBin(db, dxil::Bin::And, below, mod.I32(31u));
                    const dxil::V raw_m = mod.EmitBin(db, dxil::Bin::Sub, mod.EmitBin(db, dxil::Bin::Shl, mod.I32(1u), sh), mod.I32(1u));
                    const dxil::V m = mod.EmitSelect(db, mod.EmitCmp(db, dxil::pred::kUgeI, below, mod.I32(32u)), mod.I32(UINT32_MAX), raw_m);
                    const dxil::V masked = mod.EmitBin(db, dxil::Bin::And, read_op(db, inst, valu->src[0]), m);
                    const dxil::V cnt = mod.EmitCall(db, ensure_unary_bits(), {mod.I32(31u), masked});
                    assign_first_write(inst, mod.EmitBin(db, dxil::Bin::Add, cnt, read_op(db, inst, valu->src[1])));
                } else if ((name == "v_ffbl_b32" || name == "v_ffbh_u32" || name == "v_ffbh_i32" || name == "v_bcnt_u32_b32") && !valu->src.empty()) {
                    const uint32_t op_id = (name == "v_ffbl_b32") ? 32u : (name == "v_ffbh_u32" ? 33u : (name == "v_ffbh_i32" ? 34u : 31u));
                    assign_first_write(inst, mod.EmitCall(db, ensure_unary_bits(), {mod.I32(op_id), read_op(db, inst, valu->src[0])}));
                } else {
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                    }
                }
            } else if (const auto* ds = std::get_if<DsFields>(&inst.fields)) {
                const uint32_t ds_off = static_cast<uint32_t>(ds->offset0) | (static_cast<uint32_t>(ds->offset1) << 8);
                auto read_vgpr_n = [&](const Operand& base, uint32_t k) -> dxil::V {
                    if (base.kind != Operand::Kind::Vector) return read_op(db, inst, base);
                    Operand elem = base;
                    elem.code = static_cast<uint8_t>(base.code + k);
                    return read_op(db, inst, elem);
                };
                auto lds_ptr = [&](uint32_t byte_off) -> dxil::V {
                    const dxil::V a = ds->addr.has_value() ? read_op(db, inst, *ds->addr) : mod.I32(0);
                    const dxil::V byte_at = mod.EmitBin(db, dxil::Bin::Add, a, mod.I32(byte_off));
                    const dxil::V dw_idx = mod.EmitBin(db, dxil::Bin::LShr, byte_at, mod.I32(2u));
                    const dxil::V bounded = mod.EmitSelect(
                        db, mod.EmitCmp(db, dxil::pred::kUltI, dw_idx, mod.I32(lds_dwords)), dw_idx, mod.I32(0));
                    return mod.EmitElement(db, ensure_lds(), bounded);
                };

                if (name == "ds_nop") {
                    // no-op
                } else if (name == "ds_swizzle_b32" && ds->addr.has_value()) {
                    const dxil::V x = read_op(db, inst, *ds->addr);
                    const dxil::V lane = mod.EmitCall(db, ensure_wave_lane_idx(), {mod.I32(111u)});
                    dxil::V src_lane = lane;
                    if (ds_off & 0x8000u) {
                        const dxil::V sel = mod.EmitBin(db, dxil::Bin::And, lane, mod.I32(3u));
                        const dxil::V pick = mod.EmitBin(
                            db, dxil::Bin::And,
                            mod.EmitBin(db, dxil::Bin::LShr, mod.I32(ds_off & 0xFFu), mod.EmitBin(db, dxil::Bin::Shl, sel, mod.I32(1u))),
                            mod.I32(3u));
                        src_lane = mod.EmitBin(db, dxil::Bin::Or, mod.EmitBin(db, dxil::Bin::And, lane, mod.I32(~3u)), pick);
                    } else {
                        const dxil::V t = mod.EmitBin(
                            db, dxil::Bin::Or,
                            mod.EmitBin(db, dxil::Bin::And, lane, mod.I32((ds_off & 0x1Fu) | ~0x1Fu)),
                            mod.I32((ds_off >> 5) & 0x1Fu));
                        src_lane = mod.EmitBin(db, dxil::Bin::Xor, t, mod.I32((ds_off >> 10) & 0x1Fu));
                    }
                    assign_first_write(inst, mod.EmitCall(db, ensure_wave_read_at(), {mod.I32(117u), x, src_lane}));
                } else if ((name == "ds_bpermute_b32" || name == "ds_permute_b32") && ds->addr.has_value() && !ds->data.empty()) {
                    const dxil::V at = mod.EmitBin(db, dxil::Bin::Add, read_op(db, inst, *ds->addr), mod.I32(ds_off));
                    const dxil::V src_lane = mod.EmitBin(db, dxil::Bin::And, mod.EmitBin(db, dxil::Bin::LShr, at, mod.I32(2u)), mod.I32(31u));
                    assign_first_write(inst, mod.EmitCall(db, ensure_wave_read_at(), {mod.I32(117u), read_op(db, inst, ds->data[0]), src_lane}));
                } else if (name == "ds_read_u8" || name == "ds_read_i8" || name == "ds_read_u16" || name == "ds_read_i16") {
                    const uint32_t bits = (name.find("16") != std::string_view::npos) ? 16u : 8u;
                    const dxil::V a = ds->addr.has_value() ? read_op(db, inst, *ds->addr) : mod.I32(0);
                    const dxil::V byte_at = mod.EmitBin(db, dxil::Bin::Add, a, mod.I32(ds_off));
                    const dxil::V sh = mod.EmitBin(db, dxil::Bin::Shl, mod.EmitBin(db, dxil::Bin::And, byte_at, mod.I32(3u)), mod.I32(3u));
                    const dxil::V w = mod.EmitLoad(db, lds_ptr(ds_off));
                    dxil::V x = mod.EmitBin(db, dxil::Bin::LShr, w, sh);
                    if (name.find("_i") != std::string_view::npos) {
                        const dxil::V k = mod.I32(32u - bits);
                        x = mod.EmitBin(db, dxil::Bin::AShr, mod.EmitBin(db, dxil::Bin::Shl, x, k), k);
                    } else {
                        x = mod.EmitBin(db, dxil::Bin::And, x, mod.I32((1u << bits) - 1u));
                    }
                    assign_first_write(inst, x);
                } else if (name.rfind("ds_read", 0) == 0) {
                    const uint32_t w = (name.find("b128") != std::string_view::npos) ? 4u
                                       : (name.find("b96") != std::string_view::npos ? 3u
                                          : (name.find("b64") != std::string_view::npos ? 2u : 1u));
                    if (name.rfind("ds_read2", 0) == 0) {
                        const uint32_t scale = 4u * w * (name.find("st64") != std::string_view::npos ? 64u : 1u);
                        const uint32_t off_a = static_cast<uint32_t>(ds->offset0) * scale;
                        const uint32_t off_b = static_cast<uint32_t>(ds->offset1) * scale;
                        uint32_t out_i = 0;
                        for (uint32_t k = 0; k < w && out_i < inst.writes.size(); ++k, ++out_i) {
                            val_map[inst.writes[out_i].second] = mod.EmitLoad(db, lds_ptr(off_a + 4u * k));
                        }
                        for (uint32_t k = 0; k < w && out_i < inst.writes.size(); ++k, ++out_i) {
                            val_map[inst.writes[out_i].second] = mod.EmitLoad(db, lds_ptr(off_b + 4u * k));
                        }
                    } else {
                        for (uint32_t k = 0; k < w && k < inst.writes.size(); ++k) {
                            val_map[inst.writes[k].second] = mod.EmitLoad(db, lds_ptr(ds_off + 4u * k));
                        }
                    }
                } else if (name.rfind("ds_write", 0) == 0 && !ds->data.empty()) {
                    const uint32_t w = (name.find("b128") != std::string_view::npos) ? 4u
                                       : (name.find("b96") != std::string_view::npos ? 3u
                                          : (name.find("b64") != std::string_view::npos ? 2u : 1u));
                    if (name.rfind("ds_write2", 0) == 0 && ds->data.size() >= 2) {
                        const uint32_t scale = 4u * w * (name.find("st64") != std::string_view::npos ? 64u : 1u);
                        const uint32_t off_a = static_cast<uint32_t>(ds->offset0) * scale;
                        const uint32_t off_b = static_cast<uint32_t>(ds->offset1) * scale;
                        for (uint32_t k = 0; k < w; ++k) {
                            mod.EmitStore(db, lds_ptr(off_a + 4u * k), read_vgpr_n(ds->data[0], k));
                        }
                        for (uint32_t k = 0; k < w; ++k) {
                            mod.EmitStore(db, lds_ptr(off_b + 4u * k), read_vgpr_n(ds->data[1], k));
                        }
                    } else {
                        for (uint32_t k = 0; k < w; ++k) {
                            mod.EmitStore(db, lds_ptr(ds_off + 4u * k), read_vgpr_n(ds->data[0], k));
                        }
                    }
                } else if (!ds->data.empty()) {
                    const dxil::V ptr = lds_ptr(ds_off);
                    const dxil::V v0 = read_op(db, inst, ds->data[0]);
                    if (name == "ds_cmpst_b32" || name == "ds_cmpst_rtn_b32") {
                        const dxil::V v1 = (ds->data.size() >= 2) ? read_op(db, inst, ds->data[1]) : mod.I32(0);
                        assign_first_write(inst, mod.EmitCmpXchg(db, ptr, v0, v1));
                    } else {
                        std::optional<dxil::Rmw> rmw;
                        if (name == "ds_add_u32" || name == "ds_add_rtn_u32") rmw = dxil::Rmw::Add;
                        else if (name == "ds_and_b32" || name == "ds_and_rtn_b32") rmw = dxil::Rmw::And;
                        else if (name == "ds_or_b32" || name == "ds_or_rtn_b32") rmw = dxil::Rmw::Or;
                        else if (name == "ds_xor_b32" || name == "ds_xor_rtn_b32") rmw = dxil::Rmw::Xor;
                        else if (name == "ds_min_i32" || name == "ds_min_rtn_i32") rmw = dxil::Rmw::Min;
                        else if (name == "ds_max_i32" || name == "ds_max_rtn_i32") rmw = dxil::Rmw::Max;
                        else if (name == "ds_min_u32" || name == "ds_min_rtn_u32") rmw = dxil::Rmw::UMin;
                        else if (name == "ds_max_u32" || name == "ds_max_rtn_u32") rmw = dxil::Rmw::UMax;
                        else if (name == "ds_wrxchg_b32" || name == "ds_wrxchg_rtn_b32") rmw = dxil::Rmw::Xchg;
                        if (rmw.has_value()) {
                            assign_first_write(inst, mod.EmitAtomic(db, *rmw, ptr, v0));
                        } else {
                            for (const auto& [r, sv] : inst.writes) {
                                val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                            }
                        }
                    }
                } else {
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                    }
                }
            } else if (const auto* exp = std::get_if<ExpFields>(&inst.fields)) {
                uint8_t usage = 0;
                for (uint8_t col = 0; col < 4u; ++col) {
                    if (exp->src[col].has_value()) {
                        usage |= static_cast<uint8_t>(1u << col);
                        const dxil::V fval = read_f32(db, inst, *exp->src[col]);
                        mod.EmitCall(
                            db,
                            ensure_store_out_f32(),
                            {mod.I32(5), mod.I32(exp->target), mod.I32(0), mod.I8(col), fval});
                    }
                }
                if (usage != 0) {
                    const bool is_mrt = exp->target < 8u;
                    const bool is_pos = (exp->target >= 12u && exp->target <= 15u);
                    dxil::SigElement se{};
                    se.name = is_mrt ? "SV_Target" : (is_pos ? "SV_Position" : "TEXCOORD");
                    se.index = is_mrt ? exp->target : (is_pos ? 0u : static_cast<uint32_t>(exp->target));
                    se.kind = is_mrt ? 16u : (is_pos ? 3u : 0u);
                    se.comp = 9u;
                    se.interp = 0u;
                    se.row = exp->target;
                    se.col = 0u;
                    se.cols = 4u;
                    se.usage = usage;
                    outputs.push_back(std::move(se));
                }
            } else {
                for (const auto& [r, sv] : inst.writes) {
                    val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                }
            }
        }

        if (block.exit.kind == Exit::Kind::Jump) {
            mod.Terminate(db, dxil::Term::Br(dxil_blocks[block.exit.taken]));
        } else if (block.exit.kind == Exit::Kind::Branch) {
            dxil::V cond = mod.Bool(false);
            bool invert = false;
            if (!block.insts.empty()) {
                const auto& last = block.insts.back();
                const std::string_view nm =
                    last.machine.name ? std::string_view(last.machine.name) : std::string_view{};
                if (nm == "s_cbranch_execz" || nm == "s_cbranch_execnz") {
                    cond = exec_pred;
                    invert = (nm == "s_cbranch_execz");
                } else {
                    if (nm == "s_cbranch_scc0") invert = true;
                    for (const auto& [r, sv] : last.reads) {
                        if (r.kind == Reg::Kind::Scc) {
                            cond = get_val(sv, i1_t);
                            break;
                        }
                    }
                }
                if (invert) {
                    cond = mod.EmitBin(db, dxil::Bin::Xor, cond, mod.Bool(true));
                }
            }
            mod.Terminate(
                db,
                dxil::Term::CondBr(
                    cond,
                    dxil_blocks[block.exit.taken],
                    dxil_blocks[block.exit.not_taken]));
        } else {
            mod.Terminate(db, dxil::Term::Ret());
        }
    }

    // Wire up Phi incoming values now that all blocks are lowered
    for (size_t b = 0; b < ir.blocks.size(); ++b) {
        const auto& block = ir.blocks[b];
        for (size_t pi = 0; pi < block.phis.size(); ++pi) {
            const auto& phi = block.phis[pi];
            const dxil::Ty pty = (phi.reg.kind == Reg::Kind::Scc) ? i1_t : i32_t;
            std::vector<std::pair<dxil::V, size_t>> inc;
            inc.reserve(phi.args.size());
            for (size_t k = 0; k < phi.args.size(); ++k) {
                inc.emplace_back(get_val(phi.args[k], pty), dxil_blocks[block.preds[k]]);
            }
            mod.SetPhi(block_phis[b][pi], std::move(inc));
        }
    }

    // ---- DXIL module metadata ----
    const uint32_t sm_minor = (program.stage == HwStage::Cs) ? 6u : (use_ray_query ? 5u : 0u);
    const dxil::Md ver = mod.MdNode({mod.MdValue(mod.I32(1)), mod.MdValue(mod.I32(sm_minor))});
    mod.NamedMd("dx.version", {ver});
    const dxil::Md valver = mod.MdNode({mod.MdValue(mod.I32(1)), mod.MdValue(mod.I32(8))});
    mod.NamedMd("dx.valver", {valver});
    const dxil::Md sm = mod.MdNode({
        mod.MdStr(ShaderModelTag(program.stage)),
        mod.MdValue(mod.I32(6)),
        mod.MdValue(mod.I32(sm_minor)),
    });
    mod.NamedMd("dx.shaderModel", {sm});

    // Helper to create an i32 metadata value.
    auto md_i32 = [&](uint32_t v) -> dxil::Md { return mod.MdValue(mod.I32(v)); };
    // Helper to create an i8 metadata value.
    auto md_i8 = [&](uint8_t v) -> dxil::Md { return mod.MdValue(mod.I8(v)); };
    // Helper to create a bool metadata value.
    auto md_bool = [&](bool v) -> dxil::Md { return mod.MdValue(mod.Bool(v)); };
    const dxil::Md empty_str = mod.MdStr("");

    // ---- dx.resources ----
    // Group bindings by resource class and assign per-class record ids.
    // Class mapping: psv_kind 4→SRV(0), 7→UAV(1), 2→CBV(2), 1→Sampler(3).
    struct ResRec {
        uint32_t cls;       // 0=SRV, 1=UAV, 2=CBV, 3=Sampler
        uint32_t psv_kind;  // original PSV kind for PSV0 binding output
        uint32_t dxil_kind; // ResourceKind (shape)
        uint32_t reg;       // lower bound (register)
        uint32_t id;        // position within its class list
    };
    std::vector<ResRec> res_recs;
    uint32_t next_cls_id[4] = {0, 0, 0, 0};
    auto psv_to_cls = [](uint32_t pk) -> uint32_t {
        switch (pk) {
            case 4u: return 0u;  // SRV
            case 7u: return 1u;  // UAV
            case 2u: return 2u;  // CBV
            case 1u: return 3u;  // Sampler
            default: return 0u;
        }
    };
    for (const auto& b : bindings) {
        const uint32_t cls = psv_to_cls(b.kind);
        // Deduplicate by (class, register).
        bool found = false;
        for (const auto& r : res_recs) {
            if (r.cls == cls && r.reg == b.reg) { found = true; break; }
        }
        if (!found) {
            res_recs.push_back({cls, b.kind, b.dxil_kind, b.reg, next_cls_id[cls]++});
        }
    }

    // Build per-class resource record lists.
    // SRV record: [id, var, name, space, lower, range, shape, sampleCount, tags]
    // UAV record: [id, var, name, space, lower, range, shape, coherent, counter, rasterOrdered, tags]
    // CBV record: [id, var, name, space, lower, range, sizeInBytes, tags]
    // Sampler:    [id, var, name, space, lower, range, kind, tags]
    auto build_class_list = [&](uint32_t cls) -> std::optional<dxil::Md> {
        std::vector<std::optional<dxil::Md>> records;
        for (const auto& r : res_recs) {
            if (r.cls != cls) continue;
            // Variable: undef pointer to a named struct type.
            dxil::Ty struct_ty;
            switch (cls) {
                case 0u:  // SRV
                    if (r.dxil_kind == 16u) {
                        struct_ty = mod.NamedStruct("struct.RaytracingAccelerationStructure", {i32_t});
                    } else if (r.dxil_kind == 2u) {
                        struct_ty = mod.NamedStruct("struct.Texture2D", {i32_t});
                    } else {
                        struct_ty = mod.NamedStruct("struct.ByteAddressBuffer", {i32_t});
                    }
                    break;
                case 1u:  // UAV
                    struct_ty = mod.NamedStruct("struct.RWByteAddressBuffer", {i32_t});
                    break;
                case 2u:  // CBV
                    struct_ty = mod.NamedStruct("struct.ConstantBuffer", {i32_t});
                    break;
                case 3u:  // Sampler
                    struct_ty = mod.NamedStruct("struct.SamplerState", {i32_t});
                    break;
                default:
                    struct_ty = mod.NamedStruct("struct.Resource", {i32_t});
                    break;
            }
            const dxil::Ty ptr_ty = mod.Ptr(struct_ty);
            const dxil::V undef_var = mod.Undef(ptr_ty);
            const dxil::Md var_md = mod.MdValue(undef_var);

            if (cls == 0u) {
                // SRV: [id, var, name, space, lower, range, shape, sampleCount, tags]
                std::optional<dxil::Md> tags = std::nullopt;
                if (r.dxil_kind == 2u) {
                    // Texture2D: tag 0 (ElementType) = 9 (f32)
                    tags = mod.MdNode({md_i32(0), md_i32(9)});
                }
                records.push_back(mod.MdNode({
                    md_i32(r.id), var_md, empty_str,
                    md_i32(0), md_i32(r.reg), md_i32(1),
                    md_i32(r.dxil_kind), md_i32(0), tags,
                }));
            } else if (cls == 1u) {
                // UAV: [id, var, name, space, lower, range, shape, coherent, counter, rasterOrdered, tags]
                records.push_back(mod.MdNode({
                    md_i32(r.id), var_md, empty_str,
                    md_i32(0), md_i32(r.reg), md_i32(1),
                    md_i32(r.dxil_kind), md_bool(false), md_bool(false), md_bool(false),
                    std::nullopt,
                }));
            } else if (cls == 2u) {
                // CBV: [id, var, name, space, lower, range, sizeInBytes, tags]
                // Use 65536 as a safe upper bound for cbuffer size.
                records.push_back(mod.MdNode({
                    md_i32(r.id), var_md, empty_str,
                    md_i32(0), md_i32(r.reg), md_i32(1),
                    md_i32(65536), std::nullopt,
                }));
            } else {
                // Sampler: [id, var, name, space, lower, range, kind, tags]
                records.push_back(mod.MdNode({
                    md_i32(r.id), var_md, empty_str,
                    md_i32(0), md_i32(r.reg), md_i32(1),
                    md_i32(0), std::nullopt,
                }));
            }
        }
        if (records.empty()) return std::nullopt;
        return mod.MdNode(std::move(records));
    };

    const auto srvs = build_class_list(0);
    const auto uavs = build_class_list(1);
    const auto cbvs = build_class_list(2);
    const auto samplers = build_class_list(3);
    const dxil::Md res_node = mod.MdNode({srvs, uavs, cbvs, samplers});
    mod.NamedMd("dx.resources", {res_node});

    // ---- Signature metadata ----
    // Element format: [id, name, comp(i8), kind(i8), indices, interp(i8),
    //                  rows(i32=1), cols(i8), row(i32 or -1), col(i8 or 255), usage]
    auto build_sig_md = [&](const std::vector<dxil::SigElement>& elems) -> std::optional<dxil::Md> {
        if (elems.empty()) return std::nullopt;
        std::vector<std::optional<dxil::Md>> list;
        for (size_t i = 0; i < elems.size(); ++i) {
            const auto& e = elems[i];
            const dxil::Md idx_node = mod.MdNode({md_i32(e.index)});
            std::optional<dxil::Md> usage_md = std::nullopt;
            if (e.usage != 0) {
                usage_md = mod.MdNode({md_i32(3), md_i32(static_cast<uint32_t>(e.usage))});
            }
            list.push_back(mod.MdNode({
                md_i32(static_cast<uint32_t>(i)),
                mod.MdStr(e.name),
                md_i8(e.comp),
                md_i8(e.kind),
                idx_node,
                md_i8(e.interp),
                md_i32(1),  // rows
                md_i8(e.cols),
                md_i32(e.row.value_or(UINT32_MAX)),
                md_i8(e.row.has_value() ? e.col : 0xFFu),
                usage_md,
            }));
        }
        return mod.MdNode(std::move(list));
    };

    const bool is_graphics = (program.stage != HwStage::Cs);
    const auto ins_md = build_sig_md({});  // no inputs currently
    const auto outs_md = build_sig_md(outputs);
    std::optional<dxil::Md> sigs_md = std::nullopt;
    if (is_graphics) {
        sigs_md = mod.MdNode({ins_md, outs_md, std::nullopt});
    }

    // ---- Entry properties ----
    uint64_t shader_flags = 0;
    if (use_wave_lane_idx || use_wave_read_first || use_wave_read_at) {
        shader_flags |= (1ull << 19);  // WAVE_OPS (524288)
    }
    if (use_ray_query) {
        shader_flags |= (1ull << 25);  // RAYTRACING_TIER_1_1
    }
    std::vector<std::optional<dxil::Md>> prop_entries;
    if (shader_flags != 0) {
        prop_entries.push_back(md_i32(0));
        prop_entries.push_back(md_i32(static_cast<uint32_t>(shader_flags)));
    }
    if (program.stage == HwStage::Cs) {
        // Tag 4: thread group size [x, y, z]
        prop_entries.push_back(md_i32(4));
        prop_entries.push_back(mod.MdNode({
            md_i32(program.threads[0]),
            md_i32(program.threads[1]),
            md_i32(program.threads[2]),
        }));
        // Tag 11: wave size (only for compute shaders per DXIL spec)
        prop_entries.push_back(md_i32(11));
        prop_entries.push_back(mod.MdNode({md_i32(program.wave64 ? 64u : 32u)}));
    }
    std::optional<dxil::Md> props_md = std::nullopt;
    if (!prop_entries.empty()) {
        props_md = mod.MdNode(std::move(prop_entries));
    }

    // ---- dx.viewIdState (graphics only) ----
    if (is_graphics) {
        // Compute scalar counts matching mandy's approach.
        auto count_scalars = [](const std::vector<dxil::SigElement>& els) -> uint32_t {
            uint32_t m = 0;
            for (const auto& e : els) {
                if (e.row.has_value()) {
                    m = std::max(m, *e.row * 4u + static_cast<uint32_t>(e.col + e.cols));
                }
            }
            return m;
        };
        const uint32_t ni = count_scalars({});
        const uint32_t no = count_scalars(outputs);
        std::vector<uint32_t> view_vals = {ni, no};
        // Dependency masks: ni rows × ceil(no/32) words each.
        const uint32_t per = (no > 0) ? ((no + 31u) / 32u) : 0u;
        for (uint32_t i = 0; i < ni; ++i) {
            for (uint32_t k = 0; k < per; ++k) {
                const uint32_t bits = std::min<uint32_t>(no - 32u * k, 32u);
                view_vals.push_back(bits == 32u ? UINT32_MAX : ((1u << bits) - 1u));
            }
        }
        const dxil::Ty arr_ty = mod.Array(static_cast<uint32_t>(view_vals.size()), i32_t);
        std::vector<dxil::V> arr_elems;
        arr_elems.reserve(view_vals.size());
        for (uint32_t v : view_vals) arr_elems.push_back(mod.I32(v));
        const dxil::V arr_val = mod.Aggregate(arr_ty, arr_elems);
        const dxil::Md view_node = mod.MdNode({mod.MdValue(arr_val)});
        mod.NamedMd("dx.viewIdState", {view_node});
    }

    // ---- dx.entryPoints ----
    const dxil::Md entry = mod.MdNode({
        mod.MdValue(main_fn),
        mod.MdStr("main"),
        sigs_md,
        res_node,
        props_md,
    });
    mod.NamedMd("dx.entryPoints", {entry});

    // ---- llvm.ident ----
    const dxil::Md ident = mod.MdNode({mod.MdStr("blackwall")});
    mod.NamedMd("llvm.ident", {ident});

    const std::vector<uint8_t> bitcode = mod.Write();
    const std::vector<uint8_t> dxil_chunk =
        dxil::WrapDxilProgram(DxbcProgramTypeForStage(program.stage), 6, sm_minor, 0x100u, bitcode);
    uint64_t sfi0_features = 0;
    if (shader_flags & (1ull << 19)) sfi0_features |= 0x4000ull;     // D3D_SHADER_FEATURE_WAVE_OPS
    if (shader_flags & (1ull << 25)) sfi0_features |= 0x100000ull;   // D3D_SHADER_FEATURE_RAYTRACING_TIER_1_1
    std::vector<uint8_t> sfi0(8u, 0u);
    std::memcpy(sfi0.data(), &sfi0_features, sizeof(sfi0_features));
    const std::vector<uint8_t> isg1 = dxil::BuildSignaturePart({}, true);
    const std::vector<uint8_t> osg1 = dxil::BuildSignaturePart(outputs, false);

    // Sort PSV0 bindings by class order: CBV(2), Sampler(1), SRV(4), UAV(7).
    // This matches the DxilModule internal ordering that the validator expects.
    std::vector<dxil::PsvBinding> sorted_bindings = bindings;
    auto psv_sort_key = [](uint32_t kind) -> uint32_t {
        switch (kind) {
            case 2u: return 0u;  // CBV first
            case 1u: return 1u;  // Sampler second
            case 4u: return 2u;  // SRV third
            case 7u: return 3u;  // UAV last
            default: return 4u;
        }
    };
    std::stable_sort(sorted_bindings.begin(), sorted_bindings.end(),
                     [&](const dxil::PsvBinding& a, const dxil::PsvBinding& b) {
                         return psv_sort_key(a.kind) < psv_sort_key(b.kind);
                     });

    dxil::PsvInfo psv_info{};
    psv_info.stage = PsvStageForHwStage(program.stage);
    psv_info.outputs = outputs;
    psv_info.bindings = sorted_bindings;
    psv_info.entry_name = "main";
    // Only set threads and wave_size in PSV0 for compute shaders to match DXIL entry properties.
    if (program.stage == HwStage::Cs) {
        psv_info.threads = program.threads;
        psv_info.wave_size = program.wave64 ? 64u : 32u;
    }
    const std::vector<uint8_t> psv0 = dxil::BuildPsv0Part(psv_info);

    out_dxbc = dxil::BuildDxbcContainer({
        {"SFI0", sfi0},
        {"ISG1", isg1},
        {"OSG1", osg1},
        {"PSV0", psv0},
        {"DXIL", dxil_chunk},
    });
    return Status::Ok();
}

}  // namespace blackwall::rdna2
