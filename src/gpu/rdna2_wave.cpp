// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_wave.h"

#include <algorithm>
#include <map>
#include <string_view>
#include <variant>

#include "blackwall/gpu/rdna2_bdd.h"
#include "blackwall/gpu/rdna2_isa.h"

namespace blackwall::rdna2 {

namespace {

std::string_view NameOf(const IrInst& inst) {
    return inst.machine.name != nullptr ? std::string_view(inst.machine.name)
                                       : std::string_view{};
}

bool IsExec(const Reg& reg) {
    return reg.kind == Reg::Kind::S &&
           (reg.index == kOperandExec || reg.index == kOperandExec + 1u);
}

bool WritesExec(const IrInst& inst) {
    for (const auto& [reg, value] : inst.writes) {
        (void)value;
        if (IsExec(reg)) return true;
    }
    return false;
}

// Whether a register is a general scalar register that can hold a copy of a
// mask. VCC (106/107) holds a compare's outcome, M0 (124) a memory offset, 125
// is the null operand and EXEC (126/127) is the mask itself: none of them is a
// copy of EXEC. Issue #573: an instruction that reads EXEC and writes VCC (every
// v_cmp) used to record its VCC result as a saved copy of the mask, so a later
// read of VCC, like the source of an s_and_saveexec_b32, was answered with the
// whole-wave mask instead of the compare's own term and the divergence
// predicate was proved away.
bool IsMaskCopyDestination(const Reg& reg) {
    if (reg.kind != Reg::Kind::S) return false;
    if (reg.index >= kRegM0) return false;
    if (reg.index == kOperandVcc || reg.index == kOperandVcc + 1u) return false;
    return true;
}

bool ReadsExec(const IrInst& inst) {
    for (const auto& [reg, value] : inst.reads) {
        (void)value;
        if (IsExec(reg)) return true;
    }
    return false;
}

// The SSA value a read of `reg` carries at `inst`, or `kNoValue`.
Value ReadValueOf(const IrInst& inst, const Reg& reg) {
    for (const auto& [read_reg, value] : inst.reads) {
        if (read_reg == reg) return value;
    }
    return kNoValue;
}

const std::vector<Operand>* SourcesOf(const IrInst& inst) {
    if (const auto* sop = std::get_if<SopFields>(&inst.fields)) return &sop->src;
    if (const auto* valu = std::get_if<ValuFields>(&inst.fields)) return &valu->src;
    return nullptr;
}

// How a mask-writing form combines the mask it found with the mask it was given.
// The names are the ISA's own: `n1` complements the source, `n2` the saved mask,
// and a leading `n` complements the result.
struct MaskForm {
    bool known = false;
    BddOp op = BddOp::kAnd;
    bool not_source = false;
    bool not_saved = false;
    bool not_result = false;
};

// The stem table of the `s_<stem>_b32/b64` and `s_<stem>_saveexec_b32/b64`
// families.
MaskForm MaskFormOf(std::string_view name) {
    static constexpr struct {
        const char* stem;
        MaskForm form;
    } kForms[] = {
        {"and", {true, BddOp::kAnd, false, false, false}},
        {"andn1", {true, BddOp::kAnd, true, false, false}},
        {"andn2", {true, BddOp::kAnd, false, true, false}},
        {"or", {true, BddOp::kOr, false, false, false}},
        {"orn1", {true, BddOp::kOr, true, false, false}},
        {"orn2", {true, BddOp::kOr, false, true, false}},
        {"xor", {true, BddOp::kXor, false, false, false}},
        {"nand", {true, BddOp::kAnd, false, false, true}},
        {"nor", {true, BddOp::kOr, false, false, true}},
        {"xnor", {true, BddOp::kXor, false, false, true}},
    };
    if (name.size() < 4u || name.rfind("s_", 0) != 0) return MaskForm{};
    const size_t saveexec = name.find("saveexec");
    std::string_view stem;
    if (saveexec != std::string_view::npos) {
        // `s_<stem>_saveexec_b32/b64`.
        stem = name.substr(2, saveexec - 3u);
    } else {
        // `s_<stem>_b32/b64`: the stem is what sits between the prefix and the
        // width suffix.
        const size_t width = name.rfind('_');
        if (width == std::string_view::npos || width < 3u) return MaskForm{};
        stem = name.substr(2, width - 2u);
    }
    for (const auto& form : kForms) {
        if (stem == form.stem) return form.form;
    }
    return MaskForm{};
}

// Whether the form keeps the mask it found in a scalar destination:
// `s_and_saveexec_b64` and the rest of the family.
bool SavesExec(std::string_view name) {
    return name.find("saveexec") != std::string_view::npos;
}

bool ReductionKindOf(std::string_view name, WaveReductionKind& out_kind, bool& out_float,
                     bool& out_signed) {
    struct Entry {
        const char* name;
        WaveReductionKind kind;
        bool is_float;
        bool is_signed;
    };
    static constexpr Entry kReductions[] = {
        {"v_add_f32", WaveReductionKind::kSum, true, false},
        {"v_add_u32", WaveReductionKind::kSum, false, false},
        {"v_add_i32", WaveReductionKind::kSum, false, true},
        {"v_add_nc_u32", WaveReductionKind::kSum, false, false},
        {"v_mul_f32", WaveReductionKind::kProduct, true, false},
        {"v_mul_lo_u32", WaveReductionKind::kProduct, false, false},
        {"v_min_i32", WaveReductionKind::kMin, false, true},
        {"v_min_u32", WaveReductionKind::kMin, false, false},
        {"v_max_i32", WaveReductionKind::kMax, false, true},
        {"v_max_u32", WaveReductionKind::kMax, false, false},
        {"v_and_b32", WaveReductionKind::kBitAnd, false, false},
        {"v_or_b32", WaveReductionKind::kBitOr, false, false},
        {"v_xor_b32", WaveReductionKind::kBitXor, false, false},
    };
    for (const auto& entry : kReductions) {
        if (name != entry.name) continue;
        out_kind = entry.kind;
        out_float = entry.is_float;
        out_signed = entry.is_signed;
        return true;
    }
    return false;
}

// Whether the form reads another lane's copy of a value: the token of a
// whole-wave reduction in a body, and the mark of a loop whose lanes are not
// independent of each other.
bool IsCrossLaneRead(std::string_view name) {
    return name == "v_readlane_b32" || name == "v_readfirstlane_b32" ||
           name == "ds_swizzle_b32" || name == "ds_bpermute_b32" ||
           name == "ds_permute_b32";
}

// Whether the form touches the group's shared block.  `ds_nop` is the family's
// only member that touches nothing, and it is what a program pads a block with.
bool IsGroupShared(std::string_view name) {
    return name.rfind("ds_", 0) == 0 && name != "ds_nop";
}

// Whether the form publishes a value (a store or an export), which is how a
// prefix scan is told from a reduction that only accumulates.  It is a stated
// convention of this lift (see `rdna2_wave.h`).
bool PublishesValue(std::string_view name) {
    return name == "exp" || name.rfind("scratch_store", 0) == 0 ||
           name.rfind("global_store", 0) == 0 || name.rfind("buffer_store", 0) == 0 ||
           name.rfind("ds_write", 0) == 0 || name.rfind("image_store", 0) == 0;
}

// The VGPR an operand names, or -1 when it names no vector register.
int32_t VectorOf(const Operand& op) {
    return op.kind == Operand::Kind::Vector ? static_cast<int32_t>(op.code) : -1;
}

// How many times the mask walk runs: the first pass gives a loop header the mask
// its entering predecessors agree on, and every pass after it checks the latch
// against that.  The number is one more than a loop nesting this lift emits
// needs, and the last pass is the one whose findings are reported.
constexpr uint32_t kMaskPasses = 4;

// Issue #945: the fixed top of the newest-at-root numbering.  Every term the
// newest-at-root walk creates takes the next number down from here, so a term
// created later always has a lower number than one created before it and sits
// above it in the ordered table.
constexpr uint32_t kNewestTermBase = 0x80000000u;

Status OverflowStatus() {
    return Status::Error(StatusCode::OutOfMemory,
                         "the mask decision diagram build exceeded its cap");
}

// The mask walk itself.  `out_overflow` is set when the table stopped at one of
// its caps; the caller then abandons this `out` and either fails or re-runs the
// walk in the historical order.
Status RunMaskStructurisation(const IrProgram& program, const ControlFlow& control_flow,
                              const MaskStructurisationOptions& options,
                              MaskStructurisation& out, bool& out_overflow) {
    out_overflow = false;
    const size_t block_count = program.blocks.size();
    out.mask_state.assign(block_count, MaskState::kSymbolic);
    if (block_count == 0) return Status::Ok();

    BddTable table;
    table.SetLimits(options.limits);
    // The mask each block leaves its successors with, as a canonical function.
    std::vector<int32_t> outgoing(block_count, BddTable::kTrue);
    // The functions a saved mask's SSA values hold: `s_*_saveexec_*` keeps the
    // mask it found, so a restore of it is that mask and not a new term.
    std::map<Value, int32_t> saved;
    // The term one SSA value's own outcome names, so the same compare combined
    // into the mask twice is one term.
    std::map<Value, int32_t> terms;
    uint32_t next_term = 0;

    auto stop = [&]() {
        out_overflow = true;
        return OverflowStatus();
    };

    // The latches of each loop header, so a header knows which of its
    // predecessors are back edges.
    std::vector<std::vector<size_t>> back_edges(block_count);
    for (const auto& region : control_flow.loops) {
        if (region.header >= block_count) continue;
        for (size_t latch : region.latches) {
            if (latch < block_count) back_edges[region.header].push_back(latch);
        }
    }

    auto fresh_term = [&]() -> int32_t {
        // Issue #945: the historical order numbers terms from zero upwards, so
        // the oldest term sits at the root.  The newest-at-root order counts
        // down from `kNewestTermBase`, so every term created later gets a lower
        // number and sits above the terms built before it.
        const uint32_t index = next_term++;
        const uint32_t variable = options.term_order == MaskTermOrder::kNewestAtRoot
                                      ? kNewestTermBase - index
                                      : index;
        return table.Variable(variable);
    };
    auto term_of = [&](Value value) -> int32_t {
        if (value == kNoValue) return fresh_term();
        const auto it = terms.find(value);
        if (it != terms.end()) return it->second;
        const int32_t node = fresh_term();
        terms.emplace(value, node);
        return node;
    };
    auto state_of = [](int32_t node) -> MaskState {
        bool value = false;
        if (BddTable::IsConstant(node, value)) {
            return value ? MaskState::kFull : MaskState::kEmpty;
        }
        return MaskState::kSymbolic;
    };
    // The mask an operand names: the saved function a scalar pair holds, a term
    // for a value nothing proves, and the true terminal for the `-1` that
    // `s_or_saveexec_b64 sdst, -1` enables the whole wave with.
    auto mask_of_operand = [&](const IrInst& inst, const Operand& op) -> int32_t {
        if (op.kind == Operand::Kind::Literal) {
            return op.literal == 0xFFFFFFFFu ? BddTable::kTrue : term_of(kNoValue);
        }
        // The inline constants 193 to 208 are -1 to -16, so 193 is the all-ones
        // word a whole-wave section enables the mask with.
        if (op.kind == Operand::Kind::Const && op.code == 193u) return BddTable::kTrue;
        // VCC holds a compare's outcome whether a form spells it as the scalar
        // register or as the special operand (code 251, which the IR maps to
        // the same VCC registers), so both name one term of that outcome.
        const bool vcc_const = op.kind == Operand::Kind::Const && op.code == 251u;
        if (op.kind == Operand::Kind::Scalar || vcc_const) {
            const uint8_t code = vcc_const ? kOperandVcc : op.code;
            const Value value = ReadValueOf(inst, Reg::S(code));
            if (value != kNoValue) {
                const auto it = saved.find(value);
                if (it != saved.end()) return it->second;
            }
            return term_of(value);
        }
        return fresh_term();
    };
    auto combine = [&](const MaskForm& form, int32_t found, int32_t source) -> int32_t {
        const int32_t left = form.not_saved ? table.Not(found) : found;
        const int32_t right = form.not_source ? table.Not(source) : source;
        int32_t next = table.Apply(form.op, left, right);
        if (form.not_result) next = table.Not(next);
        return next;
    };

    bool record = false;
    for (uint32_t pass = 0; pass < kMaskPasses; ++pass) {
        // The last pass is the one whose findings are reported, and it is the
        // only one that may look at a predecessor the walk has not reached yet:
        // by then every block has a mask from the pass before it.
        record = (pass + 1u == kMaskPasses);
        const bool use_any_predecessor = (pass != 0u);
        if (record) {
            out.branches.clear();
            out.writes_elided = 0;
        }
        const std::vector<int32_t> previous = outgoing;

        for (size_t b : control_flow.order) {
            if (b >= block_count) continue;
            const IrBlock& block = program.blocks[b];

            int32_t mask = BddTable::kTrue;
            if (!block.preds.empty()) {
                bool agree = true;
                bool known = false;
                int32_t candidate = BddTable::kTrue;
                for (size_t pred : block.preds) {
                    if (pred >= block_count) {
                        agree = false;
                        break;
                    }
                    const bool is_back_edge =
                        std::find(back_edges[b].begin(), back_edges[b].end(), pred) !=
                        back_edges[b].end();
                    // The first pass cannot know what a back edge carries, and a
                    // header is entered before its latch runs: the edge is left
                    // out of the first pass and checked by the next one.
                    if (!use_any_predecessor && is_back_edge) continue;
                    const int32_t value = use_any_predecessor ? outgoing[pred] : previous[pred];
                    if (!known) {
                        candidate = value;
                        known = true;
                    } else if (candidate != value) {
                        agree = false;
                        break;
                    }
                }
                // A block whose predecessors disagree is entered with a mask
                // nothing is known about: every proof stated past it holds for
                // every wave.
                mask = (agree && known) ? candidate : fresh_term();
                if (table.Overflowed()) return stop();
            }
            out.mask_state[b] = state_of(mask);

            for (size_t i = 0; i < block.insts.size(); ++i) {
                if (table.Overflowed()) return stop();
                const IrInst& inst = block.insts[i];
                const std::string_view name = NameOf(inst);

                if (name == "s_cbranch_execz" || name == "s_cbranch_execnz") {
                    bool value = false;
                    if (record && BddTable::IsConstant(mask, value)) {
                        out.branches.push_back(MaskBranchProof{b, i, value});
                    }
                    continue;
                }

                // A compare that narrows the mask (`v_cmpx_*`) keeps the lanes
                // it passes.
                if (name.rfind("v_cmpx_", 0) == 0 && WritesExec(inst)) {
                    const Value predicate = inst.writes.empty() ? kNoValue : inst.writes.front().second;
                    mask = table.Apply(BddOp::kAnd, mask, term_of(predicate));
                    if (table.Overflowed()) return stop();
                    continue;
                }

                // `s_wqm_*` widens the mask to whole quads.  The widening is not
                // a boolean combination of the decisions the walk carries, so
                // the mask past it is a term nothing is known about.
                if ((name == "s_wqm_b32" || name == "s_wqm_b64") && WritesExec(inst)) {
                    mask = fresh_term();
                    if (table.Overflowed()) return stop();
                    continue;
                }

                if ((name == "s_mov_b32" || name == "s_mov_b64" || name == "s_movk_i32") &&
                    WritesExec(inst)) {
                    const std::vector<Operand>* src = SourcesOf(inst);
                    if (src != nullptr && !src->empty()) {
                        const int32_t next = mask_of_operand(inst, (*src)[0]);
                        if (table.Overflowed()) return stop();
                        if (record && next == mask) ++out.writes_elided;
                        mask = next;
                        continue;
                    }
                }

                const MaskForm form = MaskFormOf(name);
                if (form.known && WritesExec(inst)) {
                    const std::vector<Operand>* src = SourcesOf(inst);
                    // The mask a form names when it names none: combining it
                    // with itself is the identity the walk would prove, so an
                    // unknown source can never make a write look redundant.
                    int32_t source = mask;
                    if (src != nullptr) {
                        // The operand that is not the mask itself: both the
                        // plain and the `_saveexec` spellings combine the mask
                        // they found with one other operand.
                        for (const Operand& op : *src) {
                            if (op.kind == Operand::Kind::Const && op.code == 252u) continue;
                            source = mask_of_operand(inst, op);
                            break;
                        }
                    }
                    if (table.Overflowed()) return stop();
                    const int32_t next = combine(form, mask, source);
                    if (table.Overflowed()) return stop();
                    // The form set the mask it found: the write is one the
                    // console did not need.  Both shapes are here, a mask
                    // combined with a decision it already carries and the
                    // `s_or_saveexec_b64 -1` that enables a wave that was whole
                    // already.
                    if (record && next == mask) ++out.writes_elided;
                    // A `_saveexec_` form also puts the mask it found in its
                    // scalar destination, so a restore of that value is the
                    // mask the program saved and not a new term.  The value is
                    // recorded before the mask moves on, because the saved
                    // function is the one the form found.
                    if (SavesExec(name)) {
                        for (const auto& [reg, value] : inst.writes) {
                            if (!IsMaskCopyDestination(reg)) continue;
                            saved[value] = mask;
                        }
                    }
                    mask = next;
                    continue;
                }

                // A save form's destination holds the mask the form found, which
                // is what a restore puts back.
                if (SavesExec(name)) {
                    for (const auto& [reg, value] : inst.writes) {
                        if (!IsMaskCopyDestination(reg)) continue;
                        saved[value] = mask;
                    }
                    continue;
                }
                // Any other form that reads the mask and writes a scalar keeps
                // the mask it read: `s_mov_b64 sdst, exec` is the same statement.
                if (ReadsExec(inst)) {
                    for (const auto& [reg, value] : inst.writes) {
                        if (!IsMaskCopyDestination(reg)) continue;
                        saved[value] = mask;
                    }
                }
            }

            outgoing[b] = mask;
        }

        if (record && previous == outgoing) break;
    }

    out.terms = static_cast<size_t>(next_term);
    out.mask_functions = table.NodeCount();
    for (size_t b = 0; b < block_count; ++b) {
        out.bdd_nodes = std::max(out.bdd_nodes, table.SharedSize(outgoing[b]));
    }
    return Status::Ok();
}

}  // namespace

const MaskBranchProof* MaskStructurisation::BranchOf(size_t block) const {
    for (const auto& proof : branches) {
        if (proof.block == block) return &proof;
    }
    return nullptr;
}

MaskState MaskStructurisation::StateOf(size_t block) const {
    if (block >= mask_state.size()) return MaskState::kSymbolic;
    return mask_state[block];
}

Status StructuriseMasks(const IrProgram& program, const ControlFlow& control_flow,
                        MaskStructurisation& out,
                        const MaskStructurisationOptions& options) {
    out = MaskStructurisation{};
    bool overflowed = false;
    Status st = RunMaskStructurisation(program, control_flow, options, out, overflowed);
    if (!overflowed) return st;
    if (!options.fallback_on_overflow) return st;
    // Issue #945: the bounded newest-at-root build reached a cap, so re-run the
    // walk in the historical order with no caps.  It is the walk the tree ran
    // before, so the answer is the one it always gave, and the fallback is
    // counted for the report.
    MaskStructurisation fallback_out;
    MaskStructurisationOptions fallback_options;
    fallback_options.term_order = MaskTermOrder::kOldestAtRoot;
    bool fallback_overflowed = false;
    st = RunMaskStructurisation(program, control_flow, fallback_options, fallback_out,
                                fallback_overflowed);
    if (!st.ok()) return st;
    fallback_out.fallbacks = 1u;
    out = std::move(fallback_out);
    return Status::Ok();
}

bool WaveReduction::Contains(size_t block) const {
    return std::binary_search(blocks.begin(), blocks.end(), block);
}

const WaveReduction* WaveReductionReport::ReductionOfBlock(size_t block) const {
    for (const auto& reduction : reductions) {
        if (reduction.Contains(block)) return &reduction;
    }
    return nullptr;
}

const WaveReduction* WaveReductionReport::ReductionOfHeader(size_t header) const {
    for (const auto& reduction : reductions) {
        if (reduction.header == header) return &reduction;
    }
    return nullptr;
}

Status RecoverWaveReductions(const IrProgram& program, const ControlFlow& control_flow,
                             const MaskStructurisation& masks, WaveReductionReport& out) {
    out.reductions.clear();
    const size_t block_count = program.blocks.size();

    for (const auto& region : control_flow.loops) {
        if (region.header == kNoBlock || region.header >= block_count) continue;
        if (region.latches.size() != 1u) continue;
        // A reduction is a statement about the whole wave: the loop has to run
        // with every lane the program has.
        if (masks.StateOf(region.header) != MaskState::kFull) continue;

        // The loop has to leave through a branch it took when it was done, and to
        // come back through that branch's other edge.
        const size_t latch = region.latches[0];
        if (latch == kNoBlock || latch >= block_count) continue;
        const IrBlock& latch_block = program.blocks[latch];
        if (latch_block.exit.kind != Exit::Kind::Branch) continue;
        if (latch_block.exit.taken != region.header) continue;
        const size_t exit = latch_block.exit.not_taken;
        if (exit == kNoBlock || exit >= block_count) continue;

        // One reading of the body, for every VGPR the loop carries: the
        // accumulator is the one the header has a phi for, that the body reads
        // from another lane, and that exactly one combining operation writes.  A
        // loop-carried temporary - a value the body computes and keeps - has no
        // cross-lane read of its own, so it is not a second accumulator; a body
        // that combines two carried vectors into themselves names two, and this
        // shape is then not the reduction it looked like.
        struct Carried {
            int32_t reg = -1;
            Value phi = kNoValue;
            uint32_t writes = 0;
            std::string_view combine_name;
            bool cross_lane = false;
        };
        // Whether the body publishes a value at all: a store the loop repeats is
        // what makes the loop a prefix scan, and a loop whose store would run
        // once instead of once per lane is not one this lift may collapse.
        bool body_publishes = false;
        std::vector<Carried> carried_regs;
        for (const auto& phi : program.blocks[region.header].phis) {
            if (phi.reg.kind != Reg::Kind::V) continue;
            carried_regs.push_back(
                Carried{static_cast<int32_t>(phi.reg.index), phi.value, 0u, {}, false});
        }
        if (carried_regs.empty()) continue;

        auto carried_of = [&](const Operand& op) -> Carried* {
            const int32_t reg = VectorOf(op);
            if (reg < 0) return nullptr;
            for (Carried& c : carried_regs) {
                if (c.reg == reg) return &c;
            }
            return nullptr;
        };
        for (size_t b : region.blocks) {
            if (b >= block_count) continue;
            for (const auto& inst : program.blocks[b].insts) {
                const std::string_view name = NameOf(inst);
                const auto* src = SourcesOf(inst);
                if (src != nullptr && IsCrossLaneRead(name) && !src->empty()) {
                    Carried* c = carried_of((*src)[0]);
                    if (c != nullptr) c->cross_lane = true;
                }
                // A store or an export anywhere in the body makes the loop one
                // that publishes, which is the scan shape.
                if (PublishesValue(name)) body_publishes = true;
                const auto* valu = std::get_if<ValuFields>(&inst.fields);
                if (valu == nullptr || !valu->dst.has_value()) continue;
                Carried* c = carried_of(*valu->dst);
                if (c == nullptr) continue;
                ++c->writes;
                c->combine_name = name;
            }
        }

        const Carried* accumulator = nullptr;
        for (const Carried& c : carried_regs) {
            if (c.writes != 1u || !c.cross_lane) continue;
            if (accumulator != nullptr) {
                // Two carried vectors the body reads across lanes and combines
                // once each: which one the wave's reduction is about is not
                // stated by the program, so neither is recovered.
                accumulator = nullptr;
                break;
            }
            accumulator = &c;
        }
        if (accumulator == nullptr || accumulator->phi == kNoValue) continue;

        // Where the recovered value has to reach: the exit block's phi for the
        // same register.
        Value result = kNoValue;
        for (const auto& phi : program.blocks[exit].phis) {
            if (phi.reg.kind != Reg::Kind::V) continue;
            if (static_cast<int32_t>(phi.reg.index) != accumulator->reg) continue;
            result = phi.value;
            break;
        }
        if (result == kNoValue) continue;

        const bool publishes = body_publishes;
        WaveReductionKind kind = WaveReductionKind::kSum;
        bool is_float = false;
        bool is_signed = false;
        if (!ReductionKindOf(accumulator->combine_name, kind, is_float, is_signed)) continue;

        WaveReduction reduction{};
        reduction.header = region.header;
        reduction.latch = latch;
        reduction.exit = exit;
        reduction.blocks = region.blocks;
        reduction.kind = kind;
        reduction.shape = publishes ? WaveReductionShape::kPrefix : WaveReductionShape::kWholeWave;
        reduction.accumulator = Reg::V(static_cast<uint8_t>(accumulator->reg));
        reduction.carried = accumulator->phi;
        reduction.result = result;
        reduction.is_float = is_float;
        reduction.is_signed = is_signed;
        out.reductions.push_back(std::move(reduction));
    }
    return Status::Ok();
}

const LightLoop* LaneIndependenceReport::LightLoopOfBlock(size_t block) const {
    for (const auto& loop : loops) {
        if (std::binary_search(loop.blocks.begin(), loop.blocks.end(), block)) return &loop;
    }
    return nullptr;
}

bool LaneIndependenceReport::BarrierIsElidable(size_t block) const {
    return LightLoopOfBlock(block) != nullptr;
}

Status AnalyzeLaneIndependence(const IrProgram& program, const ControlFlow& control_flow,
                               LaneIndependenceReport& out) {
    out = LaneIndependenceReport{};
    const size_t block_count = program.blocks.size();
    std::vector<LightLoop> all;

    for (const auto& region : control_flow.loops) {
        if (region.header == kNoBlock || region.header >= block_count) continue;
        LightLoop loop{};
        loop.header = region.header;
        loop.blocks = region.blocks;
        // The header's own instructions belong to the body: a barrier or a
        // shared-memory access there is no more lane local than one a latch's is.
        for (size_t b : region.blocks) {
            if (b >= block_count) continue;
            for (const auto& inst : program.blocks[b].insts) {
                const std::string_view name = NameOf(inst);
                if (name == "s_barrier") ++loop.barriers;
                if (IsCrossLaneRead(name)) loop.cross_lane = true;
                if (IsGroupShared(name)) loop.group_shared = true;
            }
        }
        all.push_back(std::move(loop));
    }

    // Only a loop that carries a barrier and whose lanes are independent is worth
    // reporting: the analysis is about the barriers a lift may drop.
    for (auto& loop : all) {
        if (loop.barriers == 0u || !loop.LaneLocal()) continue;
        out.barriers_elidable += loop.barriers;
        out.loops.push_back(std::move(loop));
    }
    return Status::Ok();
}

}  // namespace blackwall::rdna2
