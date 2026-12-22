// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_dxil_opt.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace blackwall::dxil {

namespace {

bool ExactOneEnv(const char* name) noexcept {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool StartsWith(const std::string& text, const char* prefix) {
    const size_t n = std::char_traits<char>::length(prefix);
    return text.size() >= n && text.compare(0, n, prefix) == 0;
}

}  // namespace

bool DxilRegPressureEnabled() noexcept {
    return ExactOneEnv(kDxilRegPressureEnvVar);
}

bool DxilRegPressureOptimizer::BlockDropped(size_t block) const {
    return block >= module_.blocks_.size() ||
           (block < module_.dropped_.size() && module_.dropped_[block] != 0u);
}

std::vector<size_t> DxilRegPressureOptimizer::Successors(size_t block) const {
    if (BlockDropped(block)) return {};
    const auto& blk = module_.blocks_[block];
    if (!blk.term.has_value()) return {};
    std::vector<size_t> out;
    const Term& t = *blk.term;
    auto add = [&](size_t target) {
        if (target < module_.blocks_.size() && !BlockDropped(target)) out.push_back(target);
    };
    if (t.kind == Term::Kind::Br) {
        add(t.target);
    } else if (t.kind == Term::Kind::CondBr) {
        add(t.target);
        add(t.false_target);
    }
    return out;
}

std::vector<std::vector<uint8_t>> DxilRegPressureOptimizer::ComputeDominators() const {
    const size_t n = module_.blocks_.size();
    std::vector<std::vector<uint8_t>> dom(n, std::vector<uint8_t>(n, 0u));
    for (const auto& [func, members] : module_.FunctionBodies()) {
        (void)func;
        if (members.empty()) continue;
        std::vector<uint8_t> member(n, 0u);
        for (size_t b : members) {
            if (b < n) member[b] = 1u;
        }
        const size_t entry = members.front();
        if (entry >= n || BlockDropped(entry)) continue;
        std::vector<uint8_t> reachable(n, 0u);
        std::vector<size_t> stack = {entry};
        reachable[entry] = 1u;
        while (!stack.empty()) {
            const size_t b = stack.back();
            stack.pop_back();
            for (size_t s : Successors(b)) {
                if (member[s] != 0u && reachable[s] == 0u) {
                    reachable[s] = 1u;
                    stack.push_back(s);
                }
            }
        }
        std::vector<std::vector<size_t>> preds(n);
        for (size_t b = 0; b < n; ++b) {
            if (member[b] == 0u || reachable[b] == 0u) continue;
            for (size_t s : Successors(b)) {
                if (reachable[s] != 0u) preds[s].push_back(b);
            }
        }
        for (size_t b = 0; b < n; ++b) {
            if (member[b] == 0u || reachable[b] == 0u) continue;
            if (b == entry) {
                dom[b][entry] = 1u;
            } else {
                for (size_t a = 0; a < n; ++a) {
                    if (reachable[a] != 0u && member[a] != 0u) dom[b][a] = 1u;
                }
            }
        }
        for (int round = 0; round < 64; ++round) {
            bool changed = false;
            for (size_t b = 0; b < n; ++b) {
                if (member[b] == 0u || reachable[b] == 0u || b == entry) continue;
                if (preds[b].empty()) continue;
                std::vector<uint8_t> row = dom[preds[b][0]];
                for (size_t k = 1; k < preds[b].size(); ++k) {
                    const auto& other = dom[preds[b][k]];
                    for (size_t a = 0; a < n; ++a) {
                        row[a] = static_cast<uint8_t>(row[a] & other[a]);
                    }
                }
                row[b] = 1u;
                if (row != dom[b]) {
                    dom[b] = std::move(row);
                    changed = true;
                }
            }
            if (!changed) break;
        }
    }
    return dom;
}

std::string DxilRegPressureOptimizer::FunctionName(uint32_t func_id) const {
    if (func_id >= module_.funcs_.size()) return {};
    return module_.funcs_[func_id].name;
}

// ---------------------------------------------------------------------------
// 1. Stage-input sinking
// ---------------------------------------------------------------------------
//
// `dx.op.loadInput.*` reads a stage input and has no side effect, so it can
// move as long as its operands still dominate it. The lowering emits each read
// where the interpolation instruction sits; when the value is consumed later
// (after other outputs or work in the same block, or in a single dominated
// block), the read holds its destination across that span. This pass moves it
// to the first use in the same block, or to the entry of the single block that
// uses it when that block is dominated by the read's block.
size_t DxilRegPressureOptimizer::SinkStageInputs() {
    BitcodeModule& mod = module_;
    using InstDef = BitcodeModule::InstDef;
    struct Use {
        size_t block = 0;
        size_t body_index = 0;
        bool is_phi = false;
        bool is_term = false;
        uint32_t user_id = UINT32_MAX;
        size_t arg_index = 0;
    };
    auto uses_of = [&](uint32_t id) {
        std::vector<Use> uses;
        for (size_t b = 0; b < mod.blocks_.size(); ++b) {
            if (BlockDropped(b)) continue;
            const auto& blk = mod.blocks_[b];
            for (size_t bi = 0; bi < blk.body.size(); ++bi) {
                const uint32_t user = blk.body[bi];
                const auto& inst = mod.insts_[user];
                for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                    if (inst.args[ai].kind == V::Kind::Inst && inst.args[ai].id == id) {
                        uses.push_back({b, bi, false, false, user, ai});
                    }
                }
            }
            for (uint32_t phi : blk.phis) {
                const auto& inst = mod.insts_[phi];
                for (const auto& [v, pred] : inst.phi_in) {
                    (void)pred;
                    if (v.kind == V::Kind::Inst && v.id == id) {
                        uses.push_back({b, 0, true, false, phi, 0});
                    }
                }
            }
            if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr &&
                blk.term->cond.kind == V::Kind::Inst && blk.term->cond.id == id) {
                uses.push_back({b, blk.body.size(), false, true, UINT32_MAX, 0});
            }
        }
        return uses;
    };

    std::vector<uint32_t> candidates;
    for (size_t b = 0; b < mod.blocks_.size(); ++b) {
        if (BlockDropped(b)) continue;
        for (uint32_t id : mod.blocks_[b].body) {
            const auto& inst = mod.insts_[id];
            if (inst.kind != InstDef::Kind::Call) continue;
            if (!StartsWith(FunctionName(inst.u32), "dx.op.loadInput")) continue;
            candidates.push_back(id);
        }
    }
    if (candidates.empty()) return 0u;

    const auto dom = ComputeDominators();
    auto dominates = [&](size_t a, size_t b) -> bool {
        if (a == b) return true;
        if (b >= dom.size() || a >= dom[b].size()) return false;
        return dom[b][a] != 0u;
    };
    auto value_available = [&](V v, size_t target_block) -> bool {
        if (v.kind != V::Kind::Inst) return true;
        if (v.id >= mod.insts_.size()) return false;
        for (size_t b = 0; b < mod.blocks_.size(); ++b) {
            if (BlockDropped(b)) continue;
            const auto& blk = mod.blocks_[b];
            if (std::find(blk.phis.begin(), blk.phis.end(), v.id) != blk.phis.end()) {
                return dominates(b, target_block);
            }
            if (std::find(blk.body.begin(), blk.body.end(), v.id) != blk.body.end()) {
                return dominates(b, target_block);
            }
        }
        return false;
    };

    size_t changed = 0u;
    for (uint32_t id : candidates) {
        if (id >= mod.insts_.size()) continue;
        size_t def_block = mod.blocks_.size();
        size_t def_index = 0u;
        for (size_t b = 0; b < mod.blocks_.size() && def_block == mod.blocks_.size(); ++b) {
            if (BlockDropped(b)) continue;
            const auto& body = mod.blocks_[b].body;
            const auto it = std::find(body.begin(), body.end(), id);
            if (it != body.end()) {
                def_block = b;
                def_index = static_cast<size_t>(it - body.begin());
            }
        }
        if (def_block == mod.blocks_.size()) continue;

        const auto uses = uses_of(id);
        if (uses.empty()) continue;
        bool any_phi = false;
        std::unordered_set<size_t> use_blocks;
        for (const auto& u : uses) {
            if (u.is_phi) any_phi = true;
            use_blocks.insert(u.block);
        }
        if (any_phi) continue;
        if (use_blocks.size() == 1u && *use_blocks.begin() == def_block) {
            size_t first_index = mod.blocks_[def_block].body.size();
            for (const auto& u : uses) {
                if (u.block == def_block) first_index = std::min(first_index, u.body_index);
            }
            if (first_index >= mod.blocks_[def_block].body.size()) continue;
            if (first_index <= def_index + 1u) continue;
            auto& body = mod.blocks_[def_block].body;
            body.erase(body.begin() + static_cast<ptrdiff_t>(def_index));
            const size_t target = first_index - 1u;
            body.insert(body.begin() + static_cast<ptrdiff_t>(target), id);
            ++changed;
        } else if (use_blocks.size() == 1u) {
            const size_t target_block = *use_blocks.begin();
            if (!dominates(def_block, target_block)) continue;
            bool operands_ok = true;
            for (const V& arg : mod.insts_[id].args) {
                if (!value_available(arg, target_block)) {
                    operands_ok = false;
                    break;
                }
            }
            if (!operands_ok) continue;
            auto& from_body = mod.blocks_[def_block].body;
            from_body.erase(from_body.begin() + static_cast<ptrdiff_t>(def_index));
            auto& to_body = mod.blocks_[target_block].body;
            to_body.insert(to_body.begin(), id);
            ++changed;
        }
    }
    report_.stage_inputs_sunk += static_cast<uint32_t>(changed);
    return changed;
}

// ---------------------------------------------------------------------------
// 2. Constant-buffer row-load fusion
// ---------------------------------------------------------------------------
//
// `dx.op.cbufferLoadLegacy.i32` returns the four dwords of one 16-byte row of a
// constant buffer and is read-only, so two calls that name the same handle and
// the same row answer the same struct. The lowering emits a call per dword read
// of a row (the adjacent dwords of one `s_load_dwordx4` each call the row), so
// the pass keeps the call that dominates the others and rewrites every use of a
// duplicate to it, erasing the duplicate call from its block.
size_t DxilRegPressureOptimizer::FuseCbvRowLoads() {
    BitcodeModule& mod = module_;
    using InstDef = BitcodeModule::InstDef;
    struct RowLoad {
        size_t block = 0;
        size_t index = 0;
        uint32_t id = 0;
        uint32_t func = 0;
        std::vector<V> args;
    };
    std::vector<RowLoad> loads;
    for (size_t b = 0; b < mod.blocks_.size(); ++b) {
        if (BlockDropped(b)) continue;
        const auto& body = mod.blocks_[b].body;
        for (size_t i = 0; i < body.size(); ++i) {
            const uint32_t id = body[i];
            const auto& inst = mod.insts_[id];
            if (inst.kind != InstDef::Kind::Call) continue;
            if (!StartsWith(FunctionName(inst.u32), "dx.op.cbufferLoadLegacy")) continue;
            loads.push_back({b, i, id, inst.u32, inst.args});
        }
    }
    if (loads.size() < 2u) return 0u;

    const auto dom = ComputeDominators();
    auto dominates = [&](size_t a, size_t b) -> bool {
        if (a == b) return true;
        if (b >= dom.size() || a >= dom[b].size()) return false;
        return dom[b][a] != 0u;
    };
    auto same_key = [&](const RowLoad& a, const RowLoad& b) {
        if (a.func != b.func || a.args.size() != b.args.size()) return false;
        for (size_t i = 0; i < a.args.size(); ++i) {
            if (!(a.args[i] == b.args[i])) return false;
        }
        return true;
    };

    std::vector<uint8_t> removed(loads.size(), 0u);
    std::unordered_map<uint32_t, uint32_t> replacement;  // duplicate id -> kept id
    size_t changed = 0u;
    for (size_t j = 0; j < loads.size(); ++j) {
        for (size_t i = 0; i < loads.size(); ++i) {
            if (i == j) continue;
            if (!same_key(loads[i], loads[j])) continue;
            const bool earlier = loads[i].block != loads[j].block
                                     ? dominates(loads[i].block, loads[j].block)
                                     : loads[i].index < loads[j].index;
            if (!earlier) continue;
            replacement[loads[j].id] = loads[i].id;
            removed[j] = 1u;
            ++changed;
            break;
        }
    }
    if (replacement.empty()) return 0u;

    auto resolve = [&](V v) -> V {
        for (int n = 0; n < 32 && v.kind == V::Kind::Inst; ++n) {
            const auto it = replacement.find(v.id);
            if (it == replacement.end()) break;
            v.id = it->second;
        }
        return v;
    };
    for (size_t b = 0; b < mod.blocks_.size(); ++b) {
        if (BlockDropped(b)) continue;
        auto& blk = mod.blocks_[b];
        for (uint32_t id : blk.body) {
            for (V& arg : mod.insts_[id].args) arg = resolve(arg);
        }
        for (uint32_t phi : blk.phis) {
            for (auto& [v, pred] : mod.insts_[phi].phi_in) {
                (void)pred;
                v = resolve(v);
            }
        }
        if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr) {
            blk.term->cond = resolve(blk.term->cond);
        }
    }
    std::unordered_set<uint32_t> dead_ids;
    for (const auto& [dup, keep] : replacement) {
        (void)keep;
        dead_ids.insert(dup);
    }
    for (size_t b = 0; b < mod.blocks_.size(); ++b) {
        if (BlockDropped(b)) continue;
        auto& body = mod.blocks_[b].body;
        body.erase(std::remove_if(body.begin(), body.end(),
                                  [&](uint32_t id) { return dead_ids.count(id) != 0u; }),
                   body.end());
    }
    report_.cbv_rows_fused += static_cast<uint32_t>(changed);
    return changed;
}

// ---------------------------------------------------------------------------
// 3. Integer rematerialization
// ---------------------------------------------------------------------------
//
// A cheap pure integer instruction whose value is used a long way from its
// definition holds a register across the whole span. The pass computes the
// CFG liveness sets and the flattened instruction layout, and for each cheap
// integer instruction whose live range reaches `kRematLiveRangeThreshold` it
// clones the instruction immediately before each eligible use when every
// non-constant operand is available there and already live at that point (so
// cloning does not extend another value's live range). The clone is an exact
// copy, so the value it computes is the value the original computed.
size_t DxilRegPressureOptimizer::RematerializeIntegerArithmetic() {
    BitcodeModule& mod = module_;
    using InstDef = BitcodeModule::InstDef;
    const size_t inst_count = mod.insts_.size();
    const size_t block_count = mod.blocks_.size();
    if (inst_count == 0u || block_count == 0u) return 0u;

    auto is_integer_type = [&](Ty t) -> bool {
        if (t.id >= mod.types_.size()) return false;
        return mod.types_[t.id].kind == BitcodeModule::TypeDef::Kind::Int;
    };
    auto integer_bits = [&](Ty t) -> uint32_t {
        if (t.id >= mod.types_.size()) return 0u;
        const auto& def = mod.types_[t.id];
        return def.kind == BitcodeModule::TypeDef::Kind::Int ? def.a : 0u;
    };

    // Definition block and flattened position of every instruction.
    std::vector<size_t> def_block(inst_count, UINT64_MAX);
    std::vector<uint64_t> position(inst_count, UINT64_MAX);
    uint64_t next_pos = 0u;
    for (size_t b = 0; b < block_count; ++b) {
        if (BlockDropped(b)) continue;
        const auto& blk = mod.blocks_[b];
        for (uint32_t pi : blk.phis) {
            if (pi < inst_count) {
                def_block[pi] = b;
                position[pi] = next_pos++;
            }
        }
        for (uint32_t id : blk.body) {
            if (id < inst_count) {
                def_block[id] = b;
                position[id] = next_pos++;
            }
        }
    }

    // Last flattened use position of each instruction value.
    std::vector<uint64_t> last_use(inst_count, UINT64_MAX);
    auto note_use = [&](V v, uint64_t pos) {
        if (v.kind != V::Kind::Inst || v.id >= inst_count) return;
        if (last_use[v.id] == UINT64_MAX || pos > last_use[v.id]) last_use[v.id] = pos;
    };
    for (size_t b = 0; b < block_count; ++b) {
        if (BlockDropped(b)) continue;
        const auto& blk = mod.blocks_[b];
        for (uint32_t phi : blk.phis) {
            const uint64_t ppos = position[phi] == UINT64_MAX ? next_pos : position[phi];
            for (const auto& [v, pred] : mod.insts_[phi].phi_in) {
                (void)pred;
                note_use(v, ppos);
            }
        }
        for (uint32_t id : blk.body) {
            const uint64_t pos = position[id] == UINT64_MAX ? next_pos : position[id];
            for (const V& a : mod.insts_[id].args) note_use(a, pos);
        }
        if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr) {
            note_use(blk.term->cond, next_pos);
        }
    }

    const auto dom = ComputeDominators();
    auto dominates = [&](size_t a, size_t b) -> bool {
        if (a == b) return true;
        if (b >= dom.size() || a >= dom[b].size()) return false;
        return dom[b][a] != 0u;
    };

    // Block-level liveness over instruction ids, so an operand is only accepted
    // at a clone site when it is already live there.
    const size_t words = (inst_count + 63u) / 64u;
    std::vector<std::vector<uint64_t>> live_in(block_count, std::vector<uint64_t>(words, 0u));
    std::vector<std::vector<uint64_t>> live_out(block_count, std::vector<uint64_t>(words, 0u));
    std::vector<std::vector<uint64_t>> block_use(block_count, std::vector<uint64_t>(words, 0u));
    std::vector<std::vector<uint64_t>> block_edge_use(block_count,
                                                      std::vector<uint64_t>(words, 0u));
    std::vector<std::vector<uint64_t>> block_def_bits(block_count,
                                                      std::vector<uint64_t>(words, 0u));
    auto set_bit = [&](std::vector<uint64_t>& bits, uint32_t id) {
        if (id < inst_count) bits[id / 64u] |= (uint64_t{1} << (id % 64u));
    };
    auto get_bit = [&](const std::vector<uint64_t>& bits, uint32_t id) -> bool {
        if (id >= inst_count) return false;
        return (bits[id / 64u] & (uint64_t{1} << (id % 64u))) != 0u;
    };
    for (size_t b = 0; b < block_count; ++b) {
        if (BlockDropped(b)) continue;
        const auto& blk = mod.blocks_[b];
        std::unordered_set<uint32_t> defined_here;
        for (uint32_t phi : blk.phis) {
            set_bit(block_def_bits[b], phi);
            defined_here.insert(phi);
        }
        auto add_use = [&](V v) {
            if (v.kind != V::Kind::Inst || v.id >= inst_count) return;
            if (defined_here.count(v.id) == 0u) set_bit(block_use[b], v.id);
        };
        for (uint32_t id : blk.body) {
            for (const V& a : mod.insts_[id].args) add_use(a);
            set_bit(block_def_bits[b], id);
            defined_here.insert(id);
        }
        if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr) {
            add_use(blk.term->cond);
        }
        for (uint32_t phi : blk.phis) {
            for (const auto& [v, pred] : mod.insts_[phi].phi_in) {
                if (v.kind == V::Kind::Inst && v.id < inst_count && pred < block_count) {
                    set_bit(block_edge_use[pred], v.id);
                }
            }
        }
    }
    for (int round = 0; round < 64; ++round) {
        bool changed = false;
        for (size_t b = block_count; b-- > 0;) {
            if (BlockDropped(b)) continue;
            std::vector<uint64_t> out = block_edge_use[b];
            for (size_t s : Successors(b)) {
                for (size_t w = 0; w < words; ++w) out[w] |= live_in[s][w];
            }
            std::vector<uint64_t> in = block_use[b];
            for (size_t w = 0; w < words; ++w) {
                in[w] |= (out[w] & ~block_def_bits[b][w]);
            }
            if (out != live_out[b] || in != live_in[b]) {
                live_out[b] = std::move(out);
                live_in[b] = std::move(in);
                changed = true;
            }
        }
        if (!changed) break;
    }

    auto operand_live_at = [&](V v, size_t block, size_t use_body_index, bool term) {
        if (v.kind != V::Kind::Inst || v.id >= inst_count) return true;
        if (get_bit(live_out[block], v.id)) return true;
        const auto& body = mod.blocks_[block].body;
        const size_t start = term ? body.size() : use_body_index;
        for (size_t i = start; i < body.size(); ++i) {
            const auto& inst = mod.insts_[body[i]];
            for (const V& a : inst.args) {
                if (a.kind == V::Kind::Inst && a.id == v.id) return true;
            }
        }
        const auto& blk = mod.blocks_[block];
        if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr &&
            blk.term->cond.kind == V::Kind::Inst && blk.term->cond.id == v.id) {
            return true;
        }
        return false;
    };

    auto is_cheap_integer = [&](const InstDef& inst) -> bool {
        if (integer_bits(inst.ty) == 0u) return false;
        if (inst.kind == InstDef::Kind::Bin) {
            for (const V& a : inst.args) {
                if (!is_integer_type(mod.TypeOf(a))) return false;
            }
            switch (static_cast<Bin>(inst.sub)) {
                case Bin::Add:
                case Bin::Sub:
                case Bin::Mul:
                case Bin::And:
                case Bin::Or:
                case Bin::Xor:
                case Bin::Shl:
                case Bin::LShr:
                    return true;
                default:
                    return false;
            }
        }
        if (inst.kind == InstDef::Kind::Cast && inst.args.size() == 1u) {
            if (!is_integer_type(mod.TypeOf(inst.args[0]))) return false;
            switch (static_cast<Cast>(inst.sub)) {
                case Cast::Trunc:
                case Cast::ZExt:
                case Cast::SExt:
                case Cast::Bitcast:
                    return true;
                default:
                    return false;
            }
        }
        return false;
    };

    struct Candidate {
        uint32_t id = 0;
        size_t block = 0;
    };
    std::vector<Candidate> candidates;
    for (size_t b = 0; b < block_count; ++b) {
        if (BlockDropped(b)) continue;
        for (uint32_t id : mod.blocks_[b].body) {
            if (id >= inst_count) continue;
            if (!is_cheap_integer(mod.insts_[id])) continue;
            if (last_use[id] == UINT64_MAX) continue;
            const uint64_t start = position[id] == UINT64_MAX ? 0u : position[id];
            if (last_use[id] <= start) continue;
            if (last_use[id] - start < kRematLiveRangeThreshold) continue;
            candidates.push_back({id, b});
        }
    }
    if (candidates.empty()) return 0u;

    auto operand_available = [&](V v, size_t block, size_t body_index, bool term) -> bool {
        if (v.kind != V::Kind::Inst) return true;
        if (v.id >= inst_count) return false;
        const size_t db = def_block[v.id];
        if (db == UINT64_MAX) return false;
        if (db == block) {
            if (term) return true;
            const auto& body = mod.blocks_[block].body;
            const auto it = std::find(body.begin(), body.end(), v.id);
            if (it == body.end()) return true;
            return static_cast<size_t>(it - body.begin()) < body_index;
        }
        return dominates(db, block);
    };

    size_t changed = 0u;
    for (const Candidate& cand : candidates) {
        const uint32_t id = cand.id;
        if (id >= mod.insts_.size()) continue;
        const InstDef template_inst = mod.insts_[id];
        struct UseSite {
            size_t block = 0;
            size_t body_index = 0;
            bool term = false;
            uint32_t user = UINT32_MAX;
            size_t arg_index = 0;
        };
        std::vector<UseSite> sites;
        for (size_t b = 0; b < block_count; ++b) {
            if (BlockDropped(b)) continue;
            const auto& blk = mod.blocks_[b];
            for (size_t bi = 0; bi < blk.body.size(); ++bi) {
                const uint32_t user = blk.body[bi];
                const auto& inst = mod.insts_[user];
                for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                    if (inst.args[ai].kind == V::Kind::Inst && inst.args[ai].id == id) {
                        sites.push_back({b, bi, false, user, ai});
                    }
                }
            }
            if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr &&
                blk.term->cond.kind == V::Kind::Inst && blk.term->cond.id == id) {
                sites.push_back({b, blk.body.size(), true, UINT32_MAX, 0});
            }
        }
        if (sites.empty()) continue;
        std::sort(sites.begin(), sites.end(), [](const UseSite& a, const UseSite& b) {
            if (a.block != b.block) return a.block > b.block;
            if (a.term != b.term) return a.term;
            return a.body_index > b.body_index;
        });
        std::vector<UseSite> eligible;
        for (const UseSite& site : sites) {
            bool ok = true;
            for (const V& a : template_inst.args) {
                if (a.kind != V::Kind::Inst) continue;
                if (!operand_available(a, site.block, site.body_index, site.term)) {
                    ok = false;
                    break;
                }
                if (!operand_live_at(a, site.block, site.body_index, site.term)) {
                    ok = false;
                    break;
                }
            }
            if (ok) eligible.push_back(site);
        }
        if (eligible.empty()) continue;
        for (const UseSite& site : eligible) {
            InstDef clone = template_inst;
            const uint32_t clone_id = static_cast<uint32_t>(mod.insts_.size());
            mod.insts_.push_back(std::move(clone));
            auto& body = mod.blocks_[site.block].body;
            const size_t insert_at = site.term ? body.size() : std::min(site.body_index, body.size());
            body.insert(body.begin() + static_cast<ptrdiff_t>(insert_at), clone_id);
            if (site.term) {
                auto& term = mod.blocks_[site.block].term;
                if (term.has_value() && term->kind == Term::Kind::CondBr) {
                    term->cond = V::Inst(clone_id);
                }
            } else {
                auto& user = mod.insts_[site.user];
                if (site.arg_index < user.args.size()) {
                    user.args[site.arg_index] = V::Inst(clone_id);
                }
            }
            ++changed;
        }
        bool still_used = false;
        for (size_t b = 0; b < block_count && !still_used; ++b) {
            if (BlockDropped(b)) continue;
            for (uint32_t uid : mod.blocks_[b].body) {
                if (uid == id) continue;
                const auto& inst = mod.insts_[uid];
                for (const V& a : inst.args) {
                    if (a.kind == V::Kind::Inst && a.id == id) {
                        still_used = true;
                        break;
                    }
                }
                if (still_used) break;
            }
            if (still_used) break;
            if (mod.blocks_[b].term.has_value() &&
                mod.blocks_[b].term->kind == Term::Kind::CondBr &&
                mod.blocks_[b].term->cond.kind == V::Kind::Inst &&
                mod.blocks_[b].term->cond.id == id) {
                still_used = true;
            }
            for (uint32_t phi : mod.blocks_[b].phis) {
                for (const auto& [v, pred] : mod.insts_[phi].phi_in) {
                    (void)pred;
                    if (v.kind == V::Kind::Inst && v.id == id) still_used = true;
                }
            }
        }
        if (!still_used) {
            auto& from_body = mod.blocks_[cand.block].body;
            from_body.erase(std::remove(from_body.begin(), from_body.end(), id),
                            from_body.end());
        }
    }
    report_.integers_rematerialized += static_cast<uint32_t>(changed);
    return changed;
}

// ---------------------------------------------------------------------------
// 4. Wave-uniform promotion
// ---------------------------------------------------------------------------
//
// A value is proven wave-uniform when every lane computes the same value:
// constants, uniform constant-buffer loads and handles, pure arithmetic over
// uniform operands, phis whose incoming values are all uniform (identical, or
// reached under wave-uniform control flow) and values already read through
// `dx.op.waveReadLaneFirst`. A proven-uniform scalar is routed through
// `dx.op.waveReadLaneFirst`, which every lane reads as the same value and which
// host compilers use as the signal to keep it in a hardware uniform register.
size_t DxilRegPressureOptimizer::PromoteWaveUniformValues() {
    BitcodeModule& mod = module_;
    using InstDef = BitcodeModule::InstDef;
    const size_t n = mod.insts_.size();
    const size_t block_count = mod.blocks_.size();
    if (n == 0u || block_count == 0u) return 0u;

    std::vector<std::vector<size_t>> preds(block_count);
    for (size_t b = 0; b < block_count; ++b) {
        if (BlockDropped(b)) continue;
        for (size_t s : Successors(b)) preds[s].push_back(b);
    }
    std::vector<uint8_t> uniform_control(block_count, 0u);
    for (size_t b = 0; b < block_count; ++b) {
        if (!BlockDropped(b)) uniform_control[b] = 1u;
    }
    std::vector<uint8_t> uniform(n, 1u);
    auto is_call_uniform = [&](const InstDef& inst, const std::vector<uint8_t>& current) {
        const std::string name = FunctionName(inst.u32);
        if (StartsWith(name, "dx.op.waveReadLaneFirst")) return true;
        const bool whitelisted =
            StartsWith(name, "dx.op.cbufferLoadLegacy") || name == "dx.op.createHandle" ||
            StartsWith(name, "dx.op.createHandleFromBinding") ||
            StartsWith(name, "dx.op.annotateHandle");
        if (!whitelisted) return false;
        for (const V& a : inst.args) {
            if (a.kind == V::Kind::Inst && (a.id >= n || current[a.id] == 0u)) return false;
        }
        return true;
    };

    for (int round = 0; round < 64; ++round) {
        bool changed = false;
        for (size_t b = 0; b < block_count; ++b) {
            if (BlockDropped(b)) continue;
            for (uint32_t id : mod.blocks_[b].body) {
                if (id >= n || uniform[id] == 0u) continue;
                const auto& inst = mod.insts_[id];
                bool ok = true;
                switch (inst.kind) {
                    case InstDef::Kind::Bin:
                    case InstDef::Kind::Cast:
                    case InstDef::Kind::Cmp:
                    case InstDef::Kind::Select:
                    case InstDef::Kind::Extract:
                    case InstDef::Kind::Gep: {
                        for (const V& a : inst.args) {
                            if (a.kind == V::Kind::Inst &&
                                (a.id >= n || uniform[a.id] == 0u)) {
                                ok = false;
                                break;
                            }
                        }
                        break;
                    }
                    case InstDef::Kind::Call:
                        ok = is_call_uniform(inst, uniform);
                        break;
                    case InstDef::Kind::Load:
                    case InstDef::Kind::Phi:
                    case InstDef::Kind::Store:
                    case InstDef::Kind::AtomicRmw:
                    case InstDef::Kind::CmpXchg:
                    case InstDef::Kind::Alloca:
                        ok = false;
                        break;
                }
                if (!ok) {
                    uniform[id] = 0u;
                    changed = true;
                }
            }
        }
        for (size_t b = 0; b < block_count; ++b) {
            if (BlockDropped(b)) continue;
            for (uint32_t phi : mod.blocks_[b].phis) {
                if (phi >= n || uniform[phi] == 0u) continue;
                const auto& inc = mod.insts_[phi].phi_in;
                bool ok = !inc.empty();
                bool all_same = true;
                for (size_t i = 0; i < inc.size() && ok; ++i) {
                    const V& v = inc[i].first;
                    if (v.kind == V::Kind::Inst && (v.id >= n || uniform[v.id] == 0u)) {
                        ok = false;
                        break;
                    }
                    if (i > 0 && !(inc[i].first == inc[0].first)) all_same = false;
                }
                if (!all_same && uniform_control[b] == 0u) ok = false;
                if (!ok) {
                    uniform[phi] = 0u;
                    changed = true;
                }
            }
        }
        for (size_t b = 0; b < block_count; ++b) {
            if (BlockDropped(b)) continue;
            if (preds[b].empty()) continue;
            bool ok = true;
            for (size_t p : preds[b]) {
                if (uniform_control[p] == 0u) {
                    ok = false;
                    break;
                }
                const auto& term = mod.blocks_[p].term;
                if (term.has_value() && term->kind == Term::Kind::CondBr) {
                    const V& c = term->cond;
                    if (c.kind == V::Kind::Inst && (c.id >= n || uniform[c.id] == 0u)) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok != (uniform_control[b] != 0u)) {
                uniform_control[b] = ok ? 1u : 0u;
                changed = true;
            }
        }
        if (!changed) break;
    }

    auto promotion_type = [&](Ty t, std::string& name, Ty& i32_t) -> bool {
        if (t.id >= mod.types_.size()) return false;
        const auto& def = mod.types_[t.id];
        if (def.kind == BitcodeModule::TypeDef::Kind::Int && def.a == 32u) {
            i32_t = mod.Int(32);
            name = "dx.op.waveReadLaneFirst.i32";
            return true;
        }
        if (def.kind == BitcodeModule::TypeDef::Kind::Float) {
            i32_t = mod.Int(32);
            name = "dx.op.waveReadLaneFirst.f32";
            return true;
        }
        return false;
    };

    std::unordered_map<std::string, V> functions;
    auto ensure_function = [&](const std::string& name, Ty ret_ty, Ty i32_t) -> V {
        const auto it = functions.find(name);
        if (it != functions.end()) return it->second;
        for (size_t i = 0; i < mod.funcs_.size(); ++i) {
            if (mod.funcs_[i].name == name) {
                const V fn = V::Func(static_cast<uint32_t>(i));
                functions.emplace(name, fn);
                return fn;
            }
        }
        const V fn = mod.Function(name, mod.FuncTy(ret_ty, {i32_t, ret_ty}), Attr::ReadNone,
                                  false);
        functions.emplace(name, fn);
        return fn;
    };

    std::vector<uint32_t> candidates;
    for (size_t b = 0; b < block_count; ++b) {
        if (BlockDropped(b)) continue;
        const auto& blk = mod.blocks_[b];
        for (uint32_t phi : blk.phis) {
            if (phi < n && uniform[phi] != 0u) candidates.push_back(phi);
        }
        for (uint32_t id : blk.body) {
            if (id >= n || uniform[id] == 0u) continue;
            if (mod.insts_[id].kind == InstDef::Kind::Call) {
                const std::string name = FunctionName(mod.insts_[id].u32);
                if (StartsWith(name, "dx.op.waveReadLaneFirst")) continue;
            }
            candidates.push_back(id);
        }
    }
    if (candidates.empty()) return 0u;

    std::vector<uint32_t> use_count(n, 0u);
    for (size_t b = 0; b < block_count; ++b) {
        if (BlockDropped(b)) continue;
        const auto& blk = mod.blocks_[b];
        for (uint32_t id : blk.body) {
            for (const V& a : mod.insts_[id].args) {
                if (a.kind == V::Kind::Inst && a.id < n) ++use_count[a.id];
            }
        }
        for (uint32_t phi : blk.phis) {
            for (const auto& [v, pred] : mod.insts_[phi].phi_in) {
                (void)pred;
                if (v.kind == V::Kind::Inst && v.id < n) ++use_count[v.id];
            }
        }
        if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr &&
            blk.term->cond.kind == V::Kind::Inst && blk.term->cond.id < n) {
            ++use_count[blk.term->cond.id];
        }
    }

    auto already_promoted = [&](uint32_t id) -> bool {
        for (size_t b = 0; b < block_count; ++b) {
            if (BlockDropped(b)) continue;
            for (uint32_t uid : mod.blocks_[b].body) {
                const auto& inst = mod.insts_[uid];
                if (inst.kind != InstDef::Kind::Call) continue;
                if (!StartsWith(FunctionName(inst.u32), "dx.op.waveReadLaneFirst")) continue;
                if (inst.args.size() >= 2u && inst.args[1].kind == V::Kind::Inst &&
                    inst.args[1].id == id) {
                    return true;
                }
            }
        }
        return false;
    };

    size_t changed = 0u;
    for (uint32_t id : candidates) {
        if (use_count[id] == 0u) continue;
        if (already_promoted(id)) continue;
        const InstDef& def = mod.insts_[id];
        std::string name;
        Ty i32_t{};
        if (!promotion_type(def.ty, name, i32_t)) continue;
        const Ty ret_ty = def.ty;
        size_t block = block_count;
        size_t slot = 0u;
        bool is_phi = false;
        for (size_t b = 0; b < block_count && block == block_count; ++b) {
            if (BlockDropped(b)) continue;
            const auto& blk = mod.blocks_[b];
            if (std::find(blk.phis.begin(), blk.phis.end(), id) != blk.phis.end()) {
                block = b;
                is_phi = true;
                break;
            }
            const auto it = std::find(blk.body.begin(), blk.body.end(), id);
            if (it != blk.body.end()) {
                block = b;
                slot = static_cast<size_t>(it - blk.body.begin());
                break;
            }
        }
        if (block == block_count) continue;
        const V fn = ensure_function(name, ret_ty, i32_t);
        InstDef call{};
        call.ty = ret_ty;
        call.kind = InstDef::Kind::Call;
        call.u32 = fn.id;
        call.args = {mod.I32(118u), V::Inst(id)};
        const uint32_t call_id = static_cast<uint32_t>(mod.insts_.size());
        mod.insts_.push_back(std::move(call));
        auto& body = mod.blocks_[block].body;
        const size_t insert_at = is_phi ? 0u : std::min(slot + 1u, body.size());
        body.insert(body.begin() + static_cast<ptrdiff_t>(insert_at), call_id);
        auto rewrite = [&](V& v) {
            if (v.kind == V::Kind::Inst && v.id == id) v = V::Inst(call_id);
        };
        for (size_t b = 0; b < block_count; ++b) {
            if (BlockDropped(b)) continue;
            auto& blk = mod.blocks_[b];
            for (uint32_t uid : blk.body) {
                if (uid == call_id) continue;
                for (V& a : mod.insts_[uid].args) rewrite(a);
            }
            for (uint32_t phi : blk.phis) {
                for (auto& [v, pred] : mod.insts_[phi].phi_in) {
                    (void)pred;
                    rewrite(v);
                }
            }
            if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr) {
                rewrite(blk.term->cond);
            }
        }
        ++changed;
    }
    report_.wave_uniform_promoted += static_cast<uint32_t>(changed);
    return changed;
}

size_t DxilRegPressureOptimizer::Run() {
    size_t changed = 0u;
    changed += SinkStageInputs();
    changed += FuseCbvRowLoads();
    changed += RematerializeIntegerArithmetic();
    changed += PromoteWaveUniformValues();
    return changed;
}

}  // namespace blackwall::dxil
