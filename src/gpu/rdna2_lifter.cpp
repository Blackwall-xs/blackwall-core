#include "blackwall/gpu/rdna2_lifter.h"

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

std::vector<uint8_t> EmptySignaturePart() {
    // 8-byte ISG1/OSG1 header: element_count=0, version/offset=8
    return {0, 0, 0, 0, 8, 0, 0, 0};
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
    const dxil::V store_out_f32_fn = mod.Function(
        "dx.op.storeOutput.f32",
        store_out_f32_ty,
        dxil::Attr::NoUnwind,
        false);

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
                } else {
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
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
                } else if ((name == "v_fma_f32" || name == "v_mad_f32") && valu->src.size() >= 3) {
                    const dxil::V prod = mod.EmitBin(
                        db, dxil::Bin::Mul, read_f32(db, inst, valu->src[0]), read_f32(db, inst, valu->src[1]));
                    const dxil::V fma = mod.EmitBin(
                        db, dxil::Bin::Add, prod, read_f32(db, inst, valu->src[2]));
                    assign_first_write(inst, mod.EmitCast(db, dxil::Cast::Bitcast, fma, i32_t));
                } else {
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                    }
                }
            } else if (const auto* exp = std::get_if<ExpFields>(&inst.fields)) {
                for (uint8_t col = 0; col < 4u; ++col) {
                    if (exp->src[col].has_value()) {
                        const dxil::V fval = read_f32(db, inst, *exp->src[col]);
                        mod.EmitCall(
                            db,
                            store_out_f32_fn,
                            {mod.I32(5), mod.I32(exp->target), mod.I32(0), mod.I8(col), fval});
                    }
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
                if (nm == "s_cbranch_scc0") invert = true;
                for (const auto& [r, sv] : last.reads) {
                    if (r.kind == Reg::Kind::Scc) {
                        cond = get_val(sv, i1_t);
                        break;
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

    // Minimal DXIL module metadata
    const dxil::Md ver = mod.MdNode({mod.MdValue(mod.I32(1)), mod.MdValue(mod.I32(0))});
    mod.NamedMd("dx.version", {ver});
    const dxil::Md valver = mod.MdNode({mod.MdValue(mod.I32(1)), mod.MdValue(mod.I32(6))});
    mod.NamedMd("dx.valver", {valver});
    const dxil::Md sm = mod.MdNode({
        mod.MdStr(ShaderModelTag(program.stage)),
        mod.MdValue(mod.I32(6)),
        mod.MdValue(mod.I32(0)),
    });
    mod.NamedMd("dx.shaderModel", {sm});
    const dxil::Md entry = mod.MdNode({
        mod.MdValue(main_fn),
        mod.MdStr("main"),
        std::nullopt,
        std::nullopt,
        std::nullopt,
    });
    mod.NamedMd("dx.entryPoints", {entry});

    const std::vector<uint8_t> bitcode = mod.Write();
    const std::vector<uint8_t> dxil_chunk =
        dxil::WrapDxilProgram(DxbcProgramTypeForStage(program.stage), 6, 0, 0x100u, bitcode);
    const std::vector<uint8_t> sfi0(8u, 0u);
    const std::vector<uint8_t> empty_sig = EmptySignaturePart();

    out_dxbc = dxil::BuildDxbcContainer({
        {"SFI0", sfi0},
        {"ISG1", empty_sig},
        {"OSG1", empty_sig},
        {"DXIL", dxil_chunk},
    });
    return Status::Ok();
}

}  // namespace blackwall::rdna2
