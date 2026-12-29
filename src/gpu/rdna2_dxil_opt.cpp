// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_dxil_opt.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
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

        // The VGPR representation bitcast is a pure forwarding step. Keep it
        // with the read so both move together; moving only the call would
        // leave the cast holding the same live range across the outputs.
        std::vector<uint32_t> chain{id};
        uint32_t tail = id;
        while (true) {
            const auto tail_uses = uses_of(tail);
            if (tail_uses.size() != 1u) break;
            const Use& u = tail_uses.front();
            if (u.is_phi || u.is_term || u.user_id == UINT32_MAX || u.block != def_block) break;
            const auto& user = mod.insts_[u.user_id];
            if (user.kind != InstDef::Kind::Cast ||
                user.sub != static_cast<uint8_t>(dxil::Cast::Bitcast)) break;
            chain.push_back(u.user_id);
            tail = u.user_id;
        }
        size_t last_chain_pos = def_index;
        bool chain_ordered = true;
        bool chain_adjacent = true;
        for (size_t k = 1u; k < chain.size(); ++k) {
            const auto& body = mod.blocks_[def_block].body;
            const auto it = std::find(body.begin(), body.end(), chain[k]);
            if (it == body.end()) {
                chain_ordered = false;
                break;
            }
            const size_t at = static_cast<size_t>(it - body.begin());
            if (at <= last_chain_pos) {
                chain_ordered = false;
                break;
            }
            if (at != last_chain_pos + 1u) chain_adjacent = false;
            last_chain_pos = at;
        }
        if (!chain_ordered) continue;

        const auto uses = uses_of(tail);
        if (uses.empty()) continue;
        bool any_phi = false;
        std::unordered_set<size_t> use_blocks;
        for (const auto& u : uses) {
            if (u.is_phi) any_phi = true;
            use_blocks.insert(u.block);
        }
        if (any_phi) continue;
        if (use_blocks.size() == 1u && *use_blocks.begin() == def_block) {
            auto& body = mod.blocks_[def_block].body;
            size_t first_index = body.size();
            for (const auto& u : uses) {
                if (u.block == def_block) first_index = std::min(first_index, u.body_index);
            }
            if (first_index >= body.size()) continue;
            if (last_chain_pos >= first_index) continue;
            if (chain_adjacent && last_chain_pos + 1u >= first_index) continue;
            const size_t target = first_index - chain.size();
            for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                const auto at = std::find(body.begin(), body.end(), *it);
                if (at != body.end()) body.erase(at);
            }
            body.insert(body.begin() + static_cast<ptrdiff_t>(target),
                        chain.begin(), chain.end());
            ++changed;
        } else if (use_blocks.size() == 1u) {
            const size_t target_block = *use_blocks.begin();
            if (!dominates(def_block, target_block)) continue;
            bool operands_ok = true;
            for (uint32_t member : chain) {
                for (const V& arg : mod.insts_[member].args) {
                    if (!value_available(arg, target_block)) {
                        operands_ok = false;
                        break;
                    }
                }
                if (!operands_ok) break;
            }
            if (!operands_ok) continue;
            auto& from_body = mod.blocks_[def_block].body;
            for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                const auto at = std::find(from_body.begin(), from_body.end(), *it);
                if (at != from_body.end()) from_body.erase(at);
            }
            auto& to_body = mod.blocks_[target_block].body;
            to_body.insert(to_body.begin(), chain.begin(), chain.end());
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

namespace blackwall::gpu {

namespace dx = blackwall::dxil;
using Mod = dx::BitcodeModule;
using V = dx::V;
using Ty = dx::Ty;

bool DxilBarrierLdsEnabled(const char* env_value) noexcept {
    return env_value != nullptr && std::strcmp(env_value, "1") == 0;
}

bool DxilBarrierLdsEnabled() noexcept {
    const char* value = std::getenv(kDxilBarrierLdsEnv);
    return DxilBarrierLdsEnabled(value);
}

// One friend access point for the module's internal IR, so every pass below
// can share the same conservative helpers. Nothing here changes a module by
// itself except the explicit mutation helpers.
struct DxilBarrierLdsAccess {
    using InstDef = Mod::InstDef;
    using BlockDef = Mod::BlockDef;
    using TypeDef = Mod::TypeDef;
    using ConstDef = Mod::ConstDef;

    static const std::vector<InstDef>& Insts(const Mod& mod) { return mod.insts_; }
    static std::vector<InstDef>& Insts(Mod& mod) { return mod.insts_; }
    static const std::vector<BlockDef>& Blocks(const Mod& mod) { return mod.blocks_; }
    static std::vector<BlockDef>& Blocks(Mod& mod) { return mod.blocks_; }
    static const std::vector<TypeDef>& Types(const Mod& mod) { return mod.types_; }
    static const std::vector<ConstDef>& Consts(const Mod& mod) { return mod.consts_; }
    static const std::vector<Mod::GlobalDef>& Globals(const Mod& mod) { return mod.globals_; }
    static const std::vector<Mod::FuncDef>& Funcs(const Mod& mod) { return mod.funcs_; }
    static size_t FoldedSize(const Mod& mod) { return mod.folded_.size(); }
    static size_t DroppedSize(const Mod& mod) { return mod.dropped_.size(); }
    static uint8_t Dropped(const Mod& mod, size_t b) {
        return b < mod.dropped_.size() ? mod.dropped_[b] : 0u;
    }
    static uint8_t Folded(const Mod& mod, size_t id) {
        return id < mod.folded_.size() ? mod.folded_[id] : 0u;
    }

    static bool Live(const Mod& mod, size_t b) {
        return b < mod.blocks_.size() && (b >= mod.dropped_.size() || mod.dropped_[b] == 0u);
    }

    static bool LiveInst(const Mod& mod, uint32_t id) {
        return id < mod.insts_.size() &&
               (id >= mod.folded_.size() || mod.folded_[id] == 0u);
    }

    static const std::string& CallName(const Mod& mod, const InstDef& inst) {
        static const std::string kEmpty;
        if (inst.kind != InstDef::Kind::Call || inst.u32 >= mod.funcs_.size()) return kEmpty;
        return mod.funcs_[inst.u32].name;
    }

    static bool CallNamed(const Mod& mod, const InstDef& inst, const char* name) {
        if (inst.kind != InstDef::Kind::Call || inst.u32 >= mod.funcs_.size()) return false;
        return mod.funcs_[inst.u32].name == name;
    }

    static bool CallStarts(const Mod& mod, const InstDef& inst, const char* prefix) {
        if (inst.kind != InstDef::Kind::Call || inst.u32 >= mod.funcs_.size()) return false;
        return mod.funcs_[inst.u32].name.rfind(prefix, 0) == 0;
    }

    static bool ConstInt(const Mod& mod, V v, uint64_t& out) {
        if (v.kind != V::Kind::Const || v.id >= mod.consts_.size()) return false;
        const ConstDef& c = mod.consts_[v.id];
        if (c.kind != ConstDef::Kind::Int) return false;
        if (c.ty.id >= mod.types_.size() || mod.types_[c.ty.id].kind != TypeDef::Kind::Int) {
            return false;
        }
        out = static_cast<uint64_t>(c.iv);
        return true;
    }

    static bool IsLdsRoot(const Mod& mod, V v) {
        for (int n = 0; n < 64; ++n) {
            if (v.kind == V::Kind::Global) {
                if (v.id >= mod.globals_.size()) return false;
                const auto& g = mod.globals_[v.id];
                return g.space == 3u || g.name == "lds";
            }
            if (v.kind != V::Kind::Inst || v.id >= mod.insts_.size()) return false;
            const InstDef& inst = mod.insts_[v.id];
            if (inst.kind != InstDef::Kind::Gep || inst.args.empty()) return false;
            v = inst.args[0];
        }
        return false;
    }

    static bool IsLdsAccess(const Mod& mod, const InstDef& inst, bool& is_read, bool& is_write) {
        is_read = false;
        is_write = false;
        if (inst.kind == InstDef::Kind::Load && !inst.args.empty()) {
            if (IsLdsRoot(mod, inst.args[0])) {
                is_read = true;
                return true;
            }
        } else if (inst.kind == InstDef::Kind::Store && !inst.args.empty()) {
            if (IsLdsRoot(mod, inst.args[0])) {
                is_write = true;
                return true;
            }
        } else if ((inst.kind == InstDef::Kind::AtomicRmw ||
                    inst.kind == InstDef::Kind::CmpXchg) &&
                   !inst.args.empty()) {
            if (IsLdsRoot(mod, inst.args[0])) {
                is_read = true;
                is_write = true;
                return true;
            }
        }
        return false;
    }

    // Memory side effects that are not LDS (UAV/global/unknown calls). A
    // barrier that also fences UAV memory is kept whenever one sits beside it.
    static bool IsOtherMemoryEffect(const Mod& mod, const InstDef& inst) {
        if (inst.kind == InstDef::Kind::Load || inst.kind == InstDef::Kind::Store ||
            inst.kind == InstDef::Kind::AtomicRmw || inst.kind == InstDef::Kind::CmpXchg) {
            bool r = false, w = false;
            if (IsLdsAccess(mod, inst, r, w)) return false;
            return true;
        }
        if (inst.kind == InstDef::Kind::Call) {
            const std::string& name = CallName(mod, inst);
            if (name.rfind("dx.op.barrier", 0) == 0) return false;
            if (name.rfind("dx.op.wave", 0) == 0) return false;
            if (name.rfind("dx.op.unary", 0) == 0 || name.rfind("dx.op.binary", 0) == 0 ||
                name.rfind("dx.op.tertiary", 0) == 0 || name.rfind("dx.op.dot", 0) == 0) {
                return false;
            }
            if (name.rfind("dx.op.threadId", 0) == 0 ||
                name.rfind("dx.op.flattenedThreadIdInGroup", 0) == 0 ||
                name.rfind("dx.op.groupId", 0) == 0) {
                return false;
            }
            // Resource loads/stores and any unrecognised call are a side
            // effect this LDS analysis cannot prove away.
            return true;
        }
        return false;
    }

    static void MarkFolded(Mod& mod, uint32_t id) {
        if (mod.folded_.size() < mod.insts_.size()) mod.folded_.resize(mod.insts_.size(), 0u);
        if (id < mod.folded_.size()) mod.folded_[id] = 1u;
    }

    static bool RemoveFromBody(Mod& mod, size_t block, uint32_t id) {
        if (block >= mod.blocks_.size()) return false;
        auto& body = mod.blocks_[block].body;
        auto it = std::find(body.begin(), body.end(), id);
        if (it == body.end()) return false;
        body.erase(it);
        MarkFolded(mod, id);
        return true;
    }

    static bool RemovePhi(Mod& mod, size_t block, uint32_t id) {
        if (block >= mod.blocks_.size()) return false;
        auto& phis = mod.blocks_[block].phis;
        auto it = std::find(phis.begin(), phis.end(), id);
        if (it == phis.end()) return false;
        phis.erase(it);
        MarkFolded(mod, id);
        return true;
    }

    static std::vector<std::vector<size_t>> Succs(const Mod& mod) {
        const size_t n = mod.blocks_.size();
        std::vector<std::vector<size_t>> out(n);
        for (size_t b = 0; b < n; ++b) {
            if (!Live(mod, b) || !mod.blocks_[b].term.has_value()) continue;
            const auto& t = *mod.blocks_[b].term;
            if (t.kind == dx::Term::Kind::Br) {
                if (t.target < n) out[b].push_back(t.target);
            } else if (t.kind == dx::Term::Kind::CondBr) {
                if (t.target < n) out[b].push_back(t.target);
                if (t.false_target < n && t.false_target != t.target) {
                    out[b].push_back(t.false_target);
                }
            }
        }
        return out;
    }

    static std::vector<std::vector<size_t>> Preds(const Mod& mod,
                                                  const std::vector<std::vector<size_t>>& succs) {
        std::vector<std::vector<size_t>> preds(mod.blocks_.size());
        for (size_t b = 0; b < succs.size(); ++b) {
            if (!Live(mod, b)) continue;
            for (size_t s : succs[b]) {
                if (Live(mod, s)) preds[s].push_back(b);
            }
        }
        return preds;
    }

    static std::vector<size_t> BodyRoots(const Mod& mod) {
        std::vector<size_t> roots;
        for (const auto& [func, members] : mod.FunctionBodies()) {
            (void)func;
            for (size_t b : members) {
                if (Live(mod, b)) {
                    roots.push_back(b);
                    break;
                }
            }
        }
        if (roots.empty()) {
            for (size_t b = 0; b < mod.blocks_.size(); ++b) {
                if (Live(mod, b)) {
                    roots.push_back(b);
                    break;
                }
            }
        }
        return roots;
    }

    // Continuous dominance matrix: dom[b][x] is true when block x dominates b.
    static std::vector<std::vector<uint8_t>> Dominators(
        const Mod& mod, const std::vector<std::vector<size_t>>& preds) {
        const size_t n = mod.blocks_.size();
        std::vector<std::vector<uint8_t>> dom(n, std::vector<uint8_t>(n, 0u));
        const std::vector<size_t> roots = BodyRoots(mod);
        std::vector<uint8_t> reachable(n, 0u);
        std::vector<size_t> work;
        for (size_t r : roots) {
            if (!Live(mod, r)) continue;
            reachable[r] = 1u;
            work.push_back(r);
        }
        while (!work.empty()) {
            const size_t b = work.back();
            work.pop_back();
            if (!mod.blocks_[b].term.has_value()) continue;
            const auto& t = *mod.blocks_[b].term;
            auto visit = [&](size_t s) {
                if (s >= n || !Live(mod, s) || reachable[s] != 0u) return;
                reachable[s] = 1u;
                work.push_back(s);
            };
            if (t.kind == dx::Term::Kind::Br) {
                visit(t.target);
            } else if (t.kind == dx::Term::Kind::CondBr) {
                visit(t.target);
                visit(t.false_target);
            }
        }
        for (size_t b = 0; b < n; ++b) {
            if (!Live(mod, b) || reachable[b] == 0u) continue;
            for (size_t x = 0; x < n; ++x) dom[b][x] = 1u;
        }
        const std::vector<size_t> roots2 = BodyRoots(mod);
        for (size_t r : roots2) {
            if (r < n && reachable[r] != 0u) {
                std::fill(dom[r].begin(), dom[r].end(), 0u);
                dom[r][r] = 1u;
            }
        }
        for (int iter = 0; iter < 128; ++iter) {
            bool changed = false;
            for (size_t b = 0; b < n; ++b) {
                if (!Live(mod, b) || reachable[b] == 0u) continue;
                if (std::find(roots2.begin(), roots2.end(), b) != roots2.end()) continue;
                std::vector<uint8_t> next(n, 1u);
                bool any = false;
                for (size_t p : preds[b]) {
                    if (!Live(mod, p) || reachable[p] == 0u) continue;
                    any = true;
                    for (size_t x = 0; x < n; ++x) next[x] &= dom[p][x];
                }
                if (!any) continue;
                next[b] = 1u;
                if (next != dom[b]) {
                    dom[b] = std::move(next);
                    changed = true;
                }
            }
            if (!changed) break;
        }
        return dom;
    }

    static void ReplaceUses(Mod& mod, const std::unordered_map<uint32_t, V>& raw) {
        if (raw.empty()) return;
        auto resolve = [&](V v) -> V {
            for (int n = 0; n < 64 && v.kind == V::Kind::Inst; ++n) {
                auto it = raw.find(v.id);
                if (it == raw.end()) break;
                v = it->second;
            }
            return v;
        };
        for (size_t b = 0; b < mod.blocks_.size(); ++b) {
            if (!Live(mod, b)) continue;
            auto& blk = mod.blocks_[b];
            for (uint32_t id : blk.body) {
                auto& inst = mod.insts_[id];
                for (V& a : inst.args) a = resolve(a);
                for (auto& [v, pred] : inst.phi_in) {
                    (void)pred;
                    v = resolve(v);
                }
            }
            for (uint32_t pi : blk.phis) {
                for (auto& [v, pred] : mod.insts_[pi].phi_in) {
                    (void)pred;
                    v = resolve(v);
                }
            }
            if (blk.term.has_value() && blk.term->kind == dx::Term::Kind::CondBr) {
                blk.term->cond = resolve(blk.term->cond);
            }
        }
    }

    static void DropPhiEdge(Mod& mod, size_t from, size_t to, size_t keep) {
        if (to >= mod.blocks_.size() || !Live(mod, to)) return;
        for (uint32_t pi : mod.blocks_[to].phis) {
            auto& inc = mod.insts_[pi].phi_in;
            std::vector<std::pair<V, size_t>> kept;
            kept.reserve(inc.size());
            size_t seen = 0;
            for (const auto& pair : inc) {
                if (pair.second == from) {
                    ++seen;
                    if (seen > keep) continue;
                }
                kept.push_back(pair);
            }
            inc = std::move(kept);
        }
    }

    static size_t CountCall(const Mod& mod, const char* name) {
        size_t count = 0;
        for (size_t b = 0; b < mod.blocks_.size(); ++b) {
            if (!Live(mod, b)) continue;
            for (uint32_t id : mod.blocks_[b].body) {
                if (!LiveInst(mod, id)) continue;
                if (CallNamed(mod, mod.insts_[id], name)) ++count;
            }
        }
        return count;
    }

    static bool IsUniformValue(const Mod& mod, V v,
                               std::unordered_map<uint32_t, bool>& memo, int depth = 0) {
        if (v.kind == V::Kind::Const) return true;
        if (v.kind != V::Kind::Inst) return false;
        auto it = memo.find(v.id);
        if (it != memo.end()) return it->second;
        if (depth > 32 || v.id >= mod.insts_.size()) return false;
        const InstDef& inst = mod.insts_[v.id];
        bool out = false;
        if (inst.kind == InstDef::Kind::Call) {
            const std::string& name = CallName(mod, inst);
            out = name.rfind("dx.op.waveReadLaneFirst", 0) == 0 ||
                  name.rfind("dx.op.waveGetLaneCount", 0) == 0 ||
                  name.rfind("dx.op.groupId", 0) == 0 ||
                  name.rfind("dx.op.threadGroupId", 0) == 0;
        } else if (inst.kind == InstDef::Kind::Bin || inst.kind == InstDef::Kind::Cast ||
                   inst.kind == InstDef::Kind::Cmp || inst.kind == InstDef::Kind::Select ||
                   inst.kind == InstDef::Kind::Extract) {
            out = true;
            for (const V& a : inst.args) {
                if (!IsUniformValue(mod, a, memo, depth + 1)) {
                    out = false;
                    break;
                }
            }
        }
        memo[v.id] = out;
        return out;
    }
};

// ---------------------------------------------------------------------------
// Pass 1: redundant group barrier removal from LDS read/write dataflow.
// ---------------------------------------------------------------------------

size_t ElideRedundantBarriers(Mod& mod, DxilBarrierLdsReport* report) {
    using A = DxilBarrierLdsAccess;
    size_t total = 0;
    auto succs = A::Succs(mod);
    const auto preds = A::Preds(mod, succs);

    // Greedy one-at-a-time removal keeps a chain of adjacent barriers from
    // being removed together: once the first is gone the next one sees the
    // real LDS accesses on its predecessor side and stays.
    for (size_t guard = 0; guard < DxilBarrierLdsAccess::Insts(mod).size() + 1u; ++guard) {
        bool removed = false;
        for (size_t b = 0; b < DxilBarrierLdsAccess::Blocks(mod).size() && !removed; ++b) {
            if (!A::Live(mod, b)) continue;
            auto& blk = DxilBarrierLdsAccess::Blocks(mod)[b];
            for (size_t pos = 0; pos < blk.body.size() && !removed; ++pos) {
                const uint32_t id = blk.body[pos];
                if (!A::LiveInst(mod, id)) continue;
                const auto& call = DxilBarrierLdsAccess::Insts(mod)[id];
                if (!A::CallNamed(mod, call, "dx.op.barrier")) continue;
                if (call.args.size() < 2u) continue;
                uint64_t flags = 0;
                if (!A::ConstInt(mod, call.args[1], flags)) continue;
                // Only group-sync barriers. A barrier with an unknown flag bit
                // beyond group sync / group shared / UAV global is kept.
                if ((flags & ~0x0Dull) != 0u) continue;
                if ((flags & 0x1ull) == 0u) continue;
                const bool fences_uav = (flags & 0x4ull) != 0u;

                // Scan backward from this point until the previous barrier.
                bool before_lds = false;
                bool before_lds_write = false;
                bool before_other = false;
                bool before_stops_at_barrier = false;
                std::vector<size_t> before_work;
                std::vector<uint8_t> before_seen(DxilBarrierLdsAccess::Blocks(mod).size(), 0u);
                for (size_t i = 0; i < pos; ++i) {
                    const uint32_t xid = blk.body[i];
                    if (!A::LiveInst(mod, xid)) continue;
                    const auto& inst = DxilBarrierLdsAccess::Insts(mod)[xid];
                    if (A::CallNamed(mod, inst, "dx.op.barrier")) {
                        before_stops_at_barrier = true;
                        break;
                    }
                    bool r = false, w = false;
                    if (A::IsLdsAccess(mod, inst, r, w)) {
                        before_lds = true;
                        before_lds_write = before_lds_write || w;
                    } else if (A::IsOtherMemoryEffect(mod, inst)) {
                        before_other = true;
                    }
                }
                if (!before_stops_at_barrier) {
                    before_seen[b] = 1u;
                    for (size_t p : preds[b]) before_work.push_back(p);
                    while (!before_work.empty()) {
                        const size_t pb = before_work.back();
                        before_work.pop_back();
                        if (pb >= DxilBarrierLdsAccess::Blocks(mod).size() || !A::Live(mod, pb) ||
                            before_seen[pb] != 0u) {
                            continue;
                        }
                        before_seen[pb] = 1u;
                        auto& pblk = DxilBarrierLdsAccess::Blocks(mod)[pb];
                        bool stop = false;
                        for (size_t k = pblk.body.size(); k > 0; --k) {
                            const uint32_t xid = pblk.body[k - 1u];
                            if (!A::LiveInst(mod, xid)) continue;
                            const auto& inst = DxilBarrierLdsAccess::Insts(mod)[xid];
                            if (A::CallNamed(mod, inst, "dx.op.barrier")) {
                                stop = true;
                                before_stops_at_barrier = true;
                                break;
                            }
                            bool r = false, w = false;
                            if (A::IsLdsAccess(mod, inst, r, w)) {
                                before_lds = true;
                                before_lds_write = before_lds_write || w;
                            } else if (A::IsOtherMemoryEffect(mod, inst)) {
                                before_other = true;
                            }
                        }
                        if (stop) continue;
                        for (size_t p2 : preds[pb]) before_work.push_back(p2);
                    }
                }

                // Scan forward from this point until the next barrier.
                bool after_lds = false;
                bool after_lds_write = false;
                bool after_other = false;
                bool after_stops_at_barrier = false;
                std::vector<size_t> after_work;
                std::vector<uint8_t> after_seen(DxilBarrierLdsAccess::Blocks(mod).size(), 0u);
                for (size_t i = pos + 1u; i < blk.body.size(); ++i) {
                    const uint32_t xid = blk.body[i];
                    if (!A::LiveInst(mod, xid)) continue;
                    const auto& inst = DxilBarrierLdsAccess::Insts(mod)[xid];
                    if (A::CallNamed(mod, inst, "dx.op.barrier")) {
                        after_stops_at_barrier = true;
                        break;
                    }
                    bool r = false, w = false;
                    if (A::IsLdsAccess(mod, inst, r, w)) {
                        after_lds = true;
                        after_lds_write = after_lds_write || w;
                    } else if (A::IsOtherMemoryEffect(mod, inst)) {
                        after_other = true;
                    }
                }
                if (!after_stops_at_barrier) {
                    after_seen[b] = 1u;
                    for (size_t s : succs[b]) after_work.push_back(s);
                    while (!after_work.empty()) {
                        const size_t sb = after_work.back();
                        after_work.pop_back();
                        if (sb >= DxilBarrierLdsAccess::Blocks(mod).size() || !A::Live(mod, sb) ||
                            after_seen[sb] != 0u) {
                            continue;
                        }
                        after_seen[sb] = 1u;
                        auto& sblk = DxilBarrierLdsAccess::Blocks(mod)[sb];
                        bool stop = false;
                        for (uint32_t xid : sblk.body) {
                            if (!A::LiveInst(mod, xid)) continue;
                            const auto& inst = DxilBarrierLdsAccess::Insts(mod)[xid];
                            if (A::CallNamed(mod, inst, "dx.op.barrier")) {
                                stop = true;
                                after_stops_at_barrier = true;
                                break;
                            }
                            bool r = false, w = false;
                            if (A::IsLdsAccess(mod, inst, r, w)) {
                                after_lds = true;
                                after_lds_write = after_lds_write || w;
                            } else if (A::IsOtherMemoryEffect(mod, inst)) {
                                after_other = true;
                            }
                        }
                        if (stop) continue;
                        for (size_t s2 : succs[sb]) after_work.push_back(s2);
                    }
                }

                // A UAV-fencing barrier stays whenever other memory effects
                // sit beside it; only an LDS-only barrier is proved by dataflow.
                if (fences_uav && (before_other || after_other)) continue;

                const bool lds_hazard =
                    (before_lds && after_lds && (before_lds_write || after_lds_write)) ||
                    (before_lds_write && after_lds) || (before_lds && after_lds_write);
                const bool duplicate_cover =
                    (after_stops_at_barrier && !after_lds) ||
                    (before_stops_at_barrier && !before_lds);
                if (!lds_hazard || duplicate_cover) {
                    if (A::RemoveFromBody(mod, b, id)) {
                        ++total;
                        removed = true;
                    }
                }
            }
        }
        if (!removed) break;
    }
    if (total != 0u) (void)mod.SweepUnusedDeclarations();
    if (report != nullptr) report->barriers_elided += static_cast<uint32_t>(total);
    return total;
}

// ---------------------------------------------------------------------------
// Pass 2: monotonic dx.op.waveAnyTrue elision.
// ---------------------------------------------------------------------------

namespace {

uint64_t ValueKey(V v) {
    return (static_cast<uint64_t>(v.kind) << 32) | static_cast<uint64_t>(v.id);
}

bool IsWaveAnyTrue(const Mod& mod, const DxilBarrierLdsAccess::InstDef& inst) {
    return DxilBarrierLdsAccess::CallStarts(mod, inst, "dx.op.waveAnyTrue");
}

bool IsBroadcastFirst(const Mod& mod, const DxilBarrierLdsAccess::InstDef& inst) {
    return DxilBarrierLdsAccess::CallStarts(mod, inst, "dx.op.waveReadLaneFirst");
}

bool IsReadLaneAt(const Mod& mod, const DxilBarrierLdsAccess::InstDef& inst) {
    return DxilBarrierLdsAccess::CallStarts(mod, inst, "dx.op.waveReadLaneAt");
}

bool IsLaneIndexCall(const Mod& mod, V v, bool allow_group_id) {
    if (v.kind != V::Kind::Inst || v.id >= DxilBarrierLdsAccess::Insts(mod).size()) return false;
    const auto& inst = DxilBarrierLdsAccess::Insts(mod)[v.id];
    if (inst.kind != DxilBarrierLdsAccess::InstDef::Kind::Call) return false;
    const std::string& name = DxilBarrierLdsAccess::CallName(mod, inst);
    if (name.rfind("dx.op.waveGetLaneIndex", 0) == 0) return true;
    if (allow_group_id &&
        (name.rfind("dx.op.flattenedThreadIdInGroup", 0) == 0 ||
         name.rfind("dx.op.threadIdInGroup", 0) == 0 || name.rfind("dx.op.threadId", 0) == 0)) {
        if (inst.args.size() < 2u) return true;
        uint64_t component = 0;
        if (DxilBarrierLdsAccess::ConstInt(mod, inst.args[1], component)) {
            return component == 0u;
        }
    }
    return false;
}

bool IsLaneZeroPredicate(const Mod& mod, V cond, bool& zero_when_true) {
    if (cond.kind != V::Kind::Inst || cond.id >= DxilBarrierLdsAccess::Insts(mod).size()) return false;
    const auto& inst = DxilBarrierLdsAccess::Insts(mod)[cond.id];
    if (inst.kind != DxilBarrierLdsAccess::InstDef::Kind::Cmp || inst.args.size() < 2u) return false;
    if (inst.sub != dx::pred::kEq && inst.sub != dx::pred::kNe) return false;
    uint64_t c0 = 0, c1 = 0;
    const bool a_const = DxilBarrierLdsAccess::ConstInt(mod, inst.args[0], c0);
    const bool b_const = DxilBarrierLdsAccess::ConstInt(mod, inst.args[1], c1);
    V lane{};
    if (a_const && c0 == 0u && !b_const) lane = inst.args[1];
    else if (b_const && c1 == 0u && !a_const) lane = inst.args[0];
    else return false;
    if (!IsLaneIndexCall(mod, lane, true)) return false;
    zero_when_true = (inst.sub == dx::pred::kEq);
    return true;
}

}  // namespace

size_t ElideMonotonicWaveAnyTrue(Mod& mod, DxilBarrierLdsReport* report) {
    using A = DxilBarrierLdsAccess;
    const auto succs = A::Succs(mod);
    const auto preds = A::Preds(mod, succs);
    const auto dom = A::Dominators(mod, preds);
    const size_t n = DxilBarrierLdsAccess::Blocks(mod).size();

    // A true/false edge of a branch on a waveAnyTrue result gives that
    // predicate a monotonic constant value on the dominated path when the target
    // has no other predecessor.
    std::vector<std::unordered_map<uint64_t, bool>> forced(n);
    for (size_t b = 0; b < n; ++b) {
        if (!A::Live(mod, b) || !DxilBarrierLdsAccess::Blocks(mod)[b].term.has_value()) continue;
        const auto& term = *DxilBarrierLdsAccess::Blocks(mod)[b].term;
        if (term.kind != dx::Term::Kind::CondBr || term.target == term.false_target) continue;
        if (term.cond.kind != V::Kind::Inst || term.cond.id >= DxilBarrierLdsAccess::Insts(mod).size()) continue;
        const auto& call = DxilBarrierLdsAccess::Insts(mod)[term.cond.id];
        if (!IsWaveAnyTrue(mod, call) || call.args.empty()) continue;
        const V predicate = call.args.back();
        const uint64_t key = ValueKey(predicate);
        auto seed = [&](size_t target, bool value) {
            if (target >= n || !A::Live(mod, target)) return;
            if (preds[target].size() != 1u || preds[target][0] != b) return;
            forced[target][key] = value;
        };
        seed(term.target, true);
        seed(term.false_target, false);
    }
    // A fact holds in a block only when every dominating block agrees on it.
    std::vector<std::unordered_map<uint64_t, bool>> known(n);
    for (size_t b = 0; b < n; ++b) {
        if (!A::Live(mod, b)) continue;
        std::unordered_map<uint64_t, uint8_t> agreement;
        for (size_t x = 0; x < n; ++x) {
            if ((x == b || dom[b][x] != 0u) && A::Live(mod, x)) {
                for (const auto& [key, value] : forced[x]) {
                    agreement[key] |= value ? 1u : 2u;
                }
            }
        }
        for (const auto& [key, mask] : agreement) {
            if (mask == 1u) known[b][key] = true;
            else if (mask == 2u) known[b][key] = false;
        }
    }

    // Dominance-tree order: parents first, then copy the available map down.
    std::vector<size_t> order;
    for (size_t b = 0; b < n; ++b) {
        if (A::Live(mod, b)) order.push_back(b);
    }
    auto dom_count = [&](size_t b) {
        size_t c = 0;
        for (size_t x = 0; x < n; ++x) c += dom[b][x];
        return c;
    };
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return dom_count(a) < dom_count(b);
    });

    std::unordered_map<uint32_t, V> subst;
    size_t total = 0;
    for (size_t b : order) {
        std::unordered_map<uint64_t, V> avail;
        std::vector<size_t> chain;
        for (size_t x = 0; x < n; ++x) {
            if (x != b && dom[b][x] != 0u && A::Live(mod, x)) chain.push_back(x);
        }
        std::sort(chain.begin(), chain.end(), [&](size_t a, size_t c) {
            return dom_count(a) < dom_count(c);
        });
        // Replay earlier waveAnyTrue calls on the dominating chain so a
        // dominating call's result is available here.
        for (size_t x : chain) {
            for (uint32_t id : DxilBarrierLdsAccess::Blocks(mod)[x].body) {
                if (!A::LiveInst(mod, id)) continue;
                const auto& inst = DxilBarrierLdsAccess::Insts(mod)[id];
                if (!IsWaveAnyTrue(mod, inst) || inst.args.empty()) continue;
                if (subst.count(id) != 0u) continue;
                const uint64_t key = ValueKey(inst.args.back());
                avail[key] = V::Inst(id);
            }
        }
        auto& blk = DxilBarrierLdsAccess::Blocks(mod)[b];
        std::vector<uint32_t> kept;
        kept.reserve(blk.body.size());
        for (uint32_t id : blk.body) {
            if (!A::LiveInst(mod, id)) continue;
            auto& inst = DxilBarrierLdsAccess::Insts(mod)[id];
            if (!IsWaveAnyTrue(mod, inst) || inst.args.empty()) {
                kept.push_back(id);
                continue;
            }
            const V predicate = inst.args.back();
            const uint64_t key = ValueKey(predicate);
            V replacement{};
            bool fold = false;
            uint64_t c = 0;
            if (A::ConstInt(mod, predicate, c)) {
                replacement = mod.Bool(c != 0u);
                fold = true;
            } else if (auto it = known[b].find(key); it != known[b].end()) {
                replacement = mod.Bool(it->second);
                fold = true;
            } else if (auto it = avail.find(key); it != avail.end()) {
                replacement = it->second;
                fold = true;
            }
            if (!fold && predicate.kind == V::Kind::Inst &&
                predicate.id < DxilBarrierLdsAccess::Insts(mod).size() &&
                IsWaveAnyTrue(mod, DxilBarrierLdsAccess::Insts(mod)[predicate.id])) {
                replacement = predicate;
                fold = true;
            }
            if (fold) {
                subst[id] = replacement;
                A::MarkFolded(mod, id);
                ++total;
                continue;
            }
            avail[key] = V::Inst(id);
            kept.push_back(id);
        }
        blk.body = std::move(kept);
    }
    if (total != 0u) {
        A::ReplaceUses(mod, subst);
        (void)mod.SweepUnusedDeclarations();
    }
    if (report != nullptr) {
        report->wave_any_true_elided += static_cast<uint32_t>(total);
    }
    return total;
}

// ---------------------------------------------------------------------------
// Pass 3: hoist uniform lane-0 broadcasts out of divergent blocks.
// ---------------------------------------------------------------------------

namespace {

bool ValueDominates(const Mod& mod,
                    const std::vector<std::vector<uint8_t>>& dom,
                    const std::vector<size_t>& def_block,
                    V v, size_t target) {
    if (v.kind == V::Kind::Const) return true;
    if (v.kind != V::Kind::Inst || v.id >= def_block.size()) return false;
    const size_t db = def_block[v.id];
    if (db >= DxilBarrierLdsAccess::Blocks(mod).size()) return false;
    return db == target || (target < dom.size() && db < dom[target].size() && dom[target][db] != 0u);
}

size_t IdOfDominator(const std::vector<std::vector<uint8_t>>& dom, size_t b) {
    size_t best = b;
    size_t best_count = 0;
    for (size_t x = 0; x < dom[b].size(); ++x) {
        if (x == b || dom[b][x] == 0u) continue;
        size_t count = 0;
        for (size_t y = 0; y < dom[b].size(); ++y) count += dom[x][y];
        if (best == b || count > best_count) {
            best = x;
            best_count = count;
        }
    }
    return best;
}

std::vector<size_t> DefinitionBlocks(const Mod& mod) {
    std::vector<size_t> def_block(DxilBarrierLdsAccess::Insts(mod).size(), DxilBarrierLdsAccess::Blocks(mod).size());
    for (size_t b = 0; b < DxilBarrierLdsAccess::Blocks(mod).size(); ++b) {
        if (!DxilBarrierLdsAccess::Live(mod, b)) continue;
        for (uint32_t id : DxilBarrierLdsAccess::Blocks(mod)[b].phis) {
            if (id < def_block.size()) def_block[id] = b;
        }
        for (uint32_t id : DxilBarrierLdsAccess::Blocks(mod)[b].body) {
            if (id < def_block.size()) def_block[id] = b;
        }
    }
    return def_block;
}

std::vector<uint8_t> DivergentBlocks(const Mod& mod,
                                     const std::vector<std::vector<size_t>>& preds,
                                     const std::vector<std::vector<size_t>>& succs) {
    const size_t n = DxilBarrierLdsAccess::Blocks(mod).size();
    std::vector<uint8_t> non_divergent(n, 0u);
    for (size_t root : DxilBarrierLdsAccess::BodyRoots(mod)) {
        if (root < n && DxilBarrierLdsAccess::Live(mod, root)) non_divergent[root] = 1u;
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t b = 0; b < n; ++b) {
            if (!DxilBarrierLdsAccess::Live(mod, b) || non_divergent[b] != 0u) continue;
            if (preds[b].size() != 1u) continue;
            const size_t p = preds[b][0];
            if (non_divergent[p] == 0u) continue;
            if (!DxilBarrierLdsAccess::Blocks(mod)[p].term.has_value()) continue;
            if (DxilBarrierLdsAccess::Blocks(mod)[p].term->kind != dx::Term::Kind::Br) continue;
            if (DxilBarrierLdsAccess::Blocks(mod)[p].term->target != b) continue;
            non_divergent[b] = 1u;
            changed = true;
        }
    }
    std::vector<uint8_t> divergent(n, 0u);
    for (size_t b = 0; b < n; ++b) {
        if (!DxilBarrierLdsAccess::Live(mod, b)) continue;
        divergent[b] = non_divergent[b] == 0u ? 1u : 0u;
    }
    (void)succs;
    return divergent;
}

}  // namespace

size_t HoistUniformLaneBroadcasts(Mod& mod, DxilBarrierLdsReport* report) {
    using A = DxilBarrierLdsAccess;
    const auto succs = A::Succs(mod);
    const auto preds = A::Preds(mod, succs);
    const auto dom = A::Dominators(mod, preds);
    const std::vector<uint8_t> divergent = DivergentBlocks(mod, preds, succs);
    const std::vector<size_t> def_block = DefinitionBlocks(mod);

    std::unordered_map<uint32_t, bool> uniform_memo;
    std::unordered_set<uint32_t> hoisted;
    size_t total = 0;
    for (size_t b = 0; b < DxilBarrierLdsAccess::Blocks(mod).size(); ++b) {
        if (!A::Live(mod, b) || divergent[b] == 0u) continue;
        size_t pos = 0;
        while (pos < DxilBarrierLdsAccess::Blocks(mod)[b].body.size()) {
            const uint32_t id = DxilBarrierLdsAccess::Blocks(mod)[b].body[pos];
            if (!A::LiveInst(mod, id)) {
                ++pos;
                continue;
            }
            const auto& inst = DxilBarrierLdsAccess::Insts(mod)[id];
            if (!IsBroadcastFirst(mod, inst) || inst.args.size() < 2u) {
                ++pos;
                continue;
            }
            const V operand = inst.args[1];
            if (!A::IsUniformValue(mod, operand, uniform_memo)) {
                ++pos;
                continue;
            }
            size_t cur = b;
            size_t moved_to = cur;
            while (cur < divergent.size() && divergent[cur] != 0u) {
                const size_t idom = IdOfDominator(dom, cur);
                if (idom == cur) break;
                if (!ValueDominates(mod, dom, def_block, operand, idom)) break;
                moved_to = idom;
                cur = idom;
            }
            if (moved_to == b) {
                ++pos;
                continue;
            }
            auto& source = DxilBarrierLdsAccess::Blocks(mod)[b].body;
            source.erase(source.begin() + static_cast<std::ptrdiff_t>(pos));
            auto& target = DxilBarrierLdsAccess::Blocks(mod)[moved_to].body;
            target.push_back(id);
            if (hoisted.insert(id).second) ++total;
        }
    }
    if (report != nullptr) {
        report->broadcasts_hoisted += static_cast<uint32_t>(total);
    }
    return total;
}

// ---------------------------------------------------------------------------
// Pass 4: fuse duplicate cross-half wave exchanges.
// ---------------------------------------------------------------------------

size_t FuseCrossHalfWaveExchanges(Mod& mod, DxilBarrierLdsReport* report) {
    using A = DxilBarrierLdsAccess;
    const auto succs = A::Succs(mod);
    const auto preds = A::Preds(mod, succs);
    const auto dom = A::Dominators(mod, preds);
    const size_t n = DxilBarrierLdsAccess::Blocks(mod).size();
    std::vector<size_t> order;
    for (size_t b = 0; b < n; ++b) {
        if (A::Live(mod, b)) order.push_back(b);
    }
    auto dom_count = [&](size_t b) {
        size_t c = 0;
        for (size_t x = 0; x < n; ++x) c += dom[b][x];
        return c;
    };
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return dom_count(a) < dom_count(b);
    });

    auto exchange_key = [&](const DxilBarrierLdsAccess::InstDef& inst) -> uint64_t {
        uint64_t h = 1469598103934665603ull;
        auto fold = [&](uint64_t v) {
            h ^= v;
            h *= 1099511628211ull;
        };
        fold(IsReadLaneAt(mod, inst) ? 1u : 2u);
        for (size_t i = 1; i < inst.args.size(); ++i) {
            fold(ValueKey(inst.args[i]));
        }
        return h;
    };

    std::unordered_map<uint32_t, V> subst;
    size_t total = 0;
    for (size_t b : order) {
        std::unordered_map<uint64_t, V> avail;
        std::vector<size_t> chain;
        for (size_t x = 0; x < n; ++x) {
            if (x != b && dom[b][x] != 0u && A::Live(mod, x)) chain.push_back(x);
        }
        std::sort(chain.begin(), chain.end(), [&](size_t a, size_t c) {
            return dom_count(a) < dom_count(c);
        });
        for (size_t x : chain) {
            for (uint32_t id : DxilBarrierLdsAccess::Blocks(mod)[x].body) {
                if (!A::LiveInst(mod, id) || subst.count(id) != 0u) continue;
                const auto& inst = DxilBarrierLdsAccess::Insts(mod)[id];
                if (!IsReadLaneAt(mod, inst) && !IsBroadcastFirst(mod, inst)) continue;
                avail[exchange_key(inst)] = V::Inst(id);
            }
        }
        auto& blk = DxilBarrierLdsAccess::Blocks(mod)[b];
        std::vector<uint32_t> kept;
        kept.reserve(blk.body.size());
        for (uint32_t id : blk.body) {
            if (!A::LiveInst(mod, id)) continue;
            const auto& inst = DxilBarrierLdsAccess::Insts(mod)[id];
            if (!IsReadLaneAt(mod, inst) && !IsBroadcastFirst(mod, inst)) {
                kept.push_back(id);
                continue;
            }
            const uint64_t key = exchange_key(inst);
            if (auto it = avail.find(key); it != avail.end()) {
                subst[id] = it->second;
                A::MarkFolded(mod, id);
                ++total;
                continue;
            }
            avail[key] = V::Inst(id);
            kept.push_back(id);
        }
        blk.body = std::move(kept);
    }
    if (total != 0u) {
        A::ReplaceUses(mod, subst);
        (void)mod.SweepUnusedDeclarations();
    }
    if (report != nullptr) {
        report->wave_exchanges_fused += static_cast<uint32_t>(total);
    }
    return total;
}

// ---------------------------------------------------------------------------
// Pass 5: parallelize thread-0-only serial LDS clear loops.
// ---------------------------------------------------------------------------

namespace {

struct SerialClearCandidate {
    size_t guard = 0;
    size_t header = 0;
    size_t skip = 0;
    size_t latch = 0;
    uint32_t phi_id = 0;
    uint32_t step_id = 0;
    size_t step_arg = 0;
    bool zero_when_true = true;
};

bool FindSerialClear(const Mod& mod, SerialClearCandidate& out) {
    using A = DxilBarrierLdsAccess;
    const auto succs = A::Succs(mod);
    const auto preds = A::Preds(mod, succs);
    const auto dom = A::Dominators(mod, preds);
    const size_t n = DxilBarrierLdsAccess::Blocks(mod).size();
    for (size_t g = 0; g < n; ++g) {
        if (!A::Live(mod, g) || !DxilBarrierLdsAccess::Blocks(mod)[g].term.has_value()) continue;
        const auto& term = *DxilBarrierLdsAccess::Blocks(mod)[g].term;
        if (term.kind != dx::Term::Kind::CondBr || term.target == term.false_target) continue;
        bool zero_when_true = true;
        if (!IsLaneZeroPredicate(mod, term.cond, zero_when_true)) continue;
        const size_t t = zero_when_true ? term.target : term.false_target;
        const size_t f = zero_when_true ? term.false_target : term.target;
        if (t >= n || f >= n || !A::Live(mod, t) || !A::Live(mod, f) || t == f) continue;
        if (t == g || !DxilBarrierLdsAccess::Blocks(mod)[t].term.has_value()) continue;
        std::vector<size_t> latches;
        for (size_t p : preds[t]) {
            if (p == g || !A::Live(mod, p)) continue;
            if (dom[p][t] != 0u) latches.push_back(p);
        }
        if (latches.empty()) continue;
        std::vector<uint8_t> in_loop(n, 0u);
        std::vector<size_t> work;
        in_loop[t] = 1u;
        for (size_t l : latches) {
            if (!in_loop[l]) {
                in_loop[l] = 1u;
                work.push_back(l);
            }
        }
        while (!work.empty()) {
            const size_t b = work.back();
            work.pop_back();
            for (size_t p : preds[b]) {
                if (p >= n || !A::Live(mod, p) || p == g || in_loop[p] != 0u) continue;
                in_loop[p] = 1u;
                work.push_back(p);
            }
        }
        if (in_loop[g] != 0u) continue;
        bool shape_ok = true;
        for (size_t p : preds[t]) {
            if (p != g && in_loop[p] == 0u) shape_ok = false;
        }
        for (size_t b = 0; b < n && shape_ok; ++b) {
            if (in_loop[b] == 0u) continue;
            for (size_t s : succs[b]) {
                if (in_loop[s] == 0u && s != f) shape_ok = false;
            }
        }
        if (!shape_ok) continue;

        uint32_t phi_id = 0xFFFFFFFFu;
        size_t latch = 0;
        uint32_t step_id = 0xFFFFFFFFu;
        size_t step_arg = 0;
        for (uint32_t pi : DxilBarrierLdsAccess::Blocks(mod)[t].phis) {
            if (!A::LiveInst(mod, pi)) continue;
            const auto& phi = DxilBarrierLdsAccess::Insts(mod)[pi];
            if (phi.kind != DxilBarrierLdsAccess::InstDef::Kind::Phi || phi.phi_in.size() != 2u) continue;
            V init{};
            V next{};
            size_t next_pred = 0;
            bool have_init = false, have_next = false;
            for (const auto& [v, p] : phi.phi_in) {
                if (p == g) {
                    init = v;
                    have_init = true;
                } else if (p < n && in_loop[p] != 0u) {
                    next = v;
                    next_pred = p;
                    have_next = true;
                }
            }
            if (!have_init || !have_next) continue;
            uint64_t c = 0;
            if (!A::ConstInt(mod, init, c) || c != 0u) continue;
            if (next.kind != V::Kind::Inst || next.id >= DxilBarrierLdsAccess::Insts(mod).size()) continue;
            const auto& step = DxilBarrierLdsAccess::Insts(mod)[next.id];
            if (step.kind != DxilBarrierLdsAccess::InstDef::Kind::Bin || step.args.size() < 2u) continue;
            if (static_cast<dx::Bin>(step.sub) != dx::Bin::Add) continue;
            const V self = V::Inst(pi);
            size_t one_pos = 2u;
            if (step.args[0] == self) one_pos = 1u;
            else if (step.args[1] == self) one_pos = 0u;
            else continue;
            uint64_t one = 0;
            if (!A::ConstInt(mod, step.args[one_pos], one) || one != 1u) continue;
            phi_id = pi;
            latch = next_pred;
            step_id = next.id;
            step_arg = one_pos;
            break;
        }
        if (phi_id == 0xFFFFFFFFu || latch == 0u) continue;

        bool clear_seen = false;
        bool body_ok = true;
        for (size_t b = 0; b < n && body_ok; ++b) {
            if (in_loop[b] == 0u) continue;
            for (uint32_t id : DxilBarrierLdsAccess::Blocks(mod)[b].body) {
                if (!A::LiveInst(mod, id)) continue;
                const auto& inst = DxilBarrierLdsAccess::Insts(mod)[id];
                switch (inst.kind) {
                    case DxilBarrierLdsAccess::InstDef::Kind::Gep:
                    case DxilBarrierLdsAccess::InstDef::Kind::Bin:
                    case DxilBarrierLdsAccess::InstDef::Kind::Cast:
                    case DxilBarrierLdsAccess::InstDef::Kind::Cmp:
                    case DxilBarrierLdsAccess::InstDef::Kind::Select:
                    case DxilBarrierLdsAccess::InstDef::Kind::Extract:
                    case DxilBarrierLdsAccess::InstDef::Kind::Phi:
                        break;
                    case DxilBarrierLdsAccess::InstDef::Kind::Store: {
                        if (inst.args.size() < 2u || !A::IsLdsRoot(mod, inst.args[0])) {
                            body_ok = false;
                            break;
                        }
                        uint64_t zero = 0;
                        if (!A::ConstInt(mod, inst.args[1], zero) || zero != 0u) {
                            body_ok = false;
                            break;
                        }
                        clear_seen = true;
                        break;
                    }
                    default:
                        body_ok = false;
                        break;
                }
                if (!body_ok) break;
            }
        }
        if (!body_ok || !clear_seen) continue;
        out.guard = g;
        out.header = t;
        out.skip = f;
        out.latch = latch;
        out.phi_id = phi_id;
        out.step_id = step_id;
        out.step_arg = step_arg;
        out.zero_when_true = zero_when_true;
        return true;
    }
    return false;
}

}  // namespace

size_t ParallelizeSerialLdsClears(Mod& mod, DxilBarrierLdsReport* report) {
    using A = DxilBarrierLdsAccess;
    size_t total = 0;
    for (size_t iter = 0; iter < DxilBarrierLdsAccess::Blocks(mod).size() + 1u; ++iter) {
        SerialClearCandidate candidate{};
        if (!FindSerialClear(mod, candidate)) break;
        const Ty i32_t = mod.Int(32);
        const V lane_fn = mod.Function("dx.op.waveGetLaneIndex",
                                       mod.FuncTy(i32_t, {i32_t}), dx::Attr::ReadNone, false);
        const V count_fn = mod.Function("dx.op.waveGetLaneCount",
                                        mod.FuncTy(i32_t, {i32_t}), dx::Attr::ReadNone, false);
        const V lane = mod.EmitCall(candidate.guard, lane_fn, {mod.I32(111u)});
        const V count = mod.EmitCall(candidate.guard, count_fn, {mod.I32(112u)});
        auto& phi = DxilBarrierLdsAccess::Insts(mod)[candidate.phi_id];
        for (auto& [v, pred] : phi.phi_in) {
            if (pred == candidate.guard) v = lane;
        }
        auto& step = DxilBarrierLdsAccess::Insts(mod)[candidate.step_id];
        if (candidate.step_arg < step.args.size()) step.args[candidate.step_arg] = count;
        A::DropPhiEdge(mod, candidate.guard, candidate.skip, 0u);
        DxilBarrierLdsAccess::Blocks(mod)[candidate.guard].term = dx::Term::Br(candidate.header);
        ++total;
    }
    if (report != nullptr) {
        report->lds_clears_parallelized += static_cast<uint32_t>(total);
    }
    return total;
}

size_t RunDxilBarrierLdsPasses(Mod& mod, DxilBarrierLdsReport* report) {
    DxilBarrierLdsReport local{};
    DxilBarrierLdsReport* out = report != nullptr ? report : &local;
    const size_t changes =
        ElideRedundantBarriers(mod, out) +
        ElideMonotonicWaveAnyTrue(mod, out) +
        HoistUniformLaneBroadcasts(mod, out) +
        FuseCrossHalfWaveExchanges(mod, out) +
        ParallelizeSerialLdsClears(mod, out);
    if (changes != 0u) (void)mod.SweepUnusedDeclarations();
    return changes;
}

// ---------------------------------------------------------------------------
// Issue #1075: store-provenance analysis and finite legacy-multiply lowering.
// ---------------------------------------------------------------------------

bool DxilStoreProvenanceEnabled(const char* env_value) noexcept {
    return env_value != nullptr && std::strcmp(env_value, "1") == 0;
}

bool DxilStoreProvenanceEnabled() noexcept {
    return DxilStoreProvenanceEnabled(std::getenv(kDxilStoreProvenanceEnv));
}

bool DxilFiniteLegacyMulEnabled(const char* env_value) noexcept {
    return env_value != nullptr && std::strcmp(env_value, "1") == 0;
}

bool DxilFiniteLegacyMulEnabled() noexcept {
    return DxilFiniteLegacyMulEnabled(std::getenv(kDxilFiniteLegacyMulEnv));
}

dxil::V EmitLegacyMulGuard(dxil::BitcodeModule& mod, size_t block, dxil::V a,
                           dxil::V b) {
    const dxil::Ty i32_t = mod.Int(32);
    const dxil::V product = mod.EmitBin(block, dxil::Bin::Mul, a, b);
    const dxil::V abs_bits_a = mod.EmitBin(
        block, dxil::Bin::And, mod.EmitCast(block, dxil::Cast::Bitcast, a, i32_t),
        mod.I32(0x7FFFFFFFu));
    const dxil::V abs_bits_b = mod.EmitBin(
        block, dxil::Bin::And, mod.EmitCast(block, dxil::Cast::Bitcast, b, i32_t),
        mod.I32(0x7FFFFFFFu));
    const dxil::V a_zero = mod.EmitCmp(block, dxil::pred::kEq, abs_bits_a, mod.I32(0u));
    const dxil::V b_zero = mod.EmitCmp(block, dxil::pred::kEq, abs_bits_b, mod.I32(0u));
    const dxil::V a_inf =
        mod.EmitCmp(block, dxil::pred::kEq, abs_bits_a, mod.I32(0x7F800000u));
    const dxil::V b_inf =
        mod.EmitCmp(block, dxil::pred::kEq, abs_bits_b, mod.I32(0x7F800000u));
    const dxil::V zero_times_inf = mod.EmitBin(
        block, dxil::Bin::Or, mod.EmitBin(block, dxil::Bin::And, a_zero, b_inf),
        mod.EmitBin(block, dxil::Bin::And, b_zero, a_inf));
    return mod.EmitSelect(block, zero_times_inf, mod.F32Bits(0u), product);
}

namespace {

using Access = DxilBarrierLdsAccess;
using UInst = Access::InstDef;
using UType = Access::TypeDef;
using UConst = Access::ConstDef;

bool NameStarts(const std::string& text, const char* prefix) {
    const size_t n = std::char_traits<char>::length(prefix);
    return text.size() >= n && text.compare(0, n, prefix) == 0;
}

bool IsFloat32Type(const Mod& mod, Ty t) {
    if (t.id >= Access::Types(mod).size()) return false;
    return Access::Types(mod)[t.id].kind == UType::Kind::Float;
}

bool IsInt32Type(const Mod& mod, Ty t) {
    if (t.id >= Access::Types(mod).size()) return false;
    const auto& td = Access::Types(mod)[t.id];
    return td.kind == UType::Kind::Int && td.a == 32u;
}

uint64_t TypeSizeBytes(const Mod& mod, Ty t) {
    if (t.id >= Access::Types(mod).size()) return 4u;
    const auto& td = Access::Types(mod)[t.id];
    switch (td.kind) {
        case UType::Kind::Int:
            return td.a == 0u ? 4u : static_cast<uint64_t>((td.a + 7u) / 8u);
        case UType::Kind::Float:
            return 4u;
        case UType::Kind::Double:
            return 8u;
        case UType::Kind::Ptr:
            return 8u;
        case UType::Kind::Array:
            return static_cast<uint64_t>(td.a) * TypeSizeBytes(mod, Ty{td.b});
        case UType::Kind::Struct: {
            uint64_t sum = 0;
            for (Ty field : td.elems) sum += TypeSizeBytes(mod, field);
            return sum;
        }
        default:
            return 4u;
    }
}

// Evaluates a value to a constant integer when it is a constant or a bounded
// arithmetic expression over constants.
bool EvalConstInt(const Mod& mod, V v, uint64_t& out, int depth = 0) {
    if (depth > 8) return false;
    if (v.kind == V::Kind::Const) return Access::ConstInt(mod, v, out);
    if (v.kind != V::Kind::Inst || v.id >= Access::Insts(mod).size()) return false;
    const UInst& inst = Access::Insts(mod)[v.id];
    if (inst.kind == UInst::Kind::Cast && inst.args.size() == 1u) {
        const auto cast = static_cast<dx::Cast>(inst.sub);
        if (cast != dx::Cast::Trunc && cast != dx::Cast::ZExt && cast != dx::Cast::SExt &&
            cast != dx::Cast::Bitcast) {
            return false;
        }
        uint64_t a = 0;
        if (!EvalConstInt(mod, inst.args[0], a, depth + 1)) return false;
        out = a;
        return true;
    }
    if (inst.kind != UInst::Kind::Bin || inst.args.size() != 2u) return false;
    uint64_t a = 0;
    uint64_t b = 0;
    if (!EvalConstInt(mod, inst.args[0], a, depth + 1)) return false;
    if (!EvalConstInt(mod, inst.args[1], b, depth + 1)) return false;
    switch (static_cast<dx::Bin>(inst.sub)) {
        case dx::Bin::Add:
            out = a + b;
            return true;
        case dx::Bin::Sub:
            out = a - b;
            return true;
        case dx::Bin::Mul:
            out = a * b;
            return true;
        case dx::Bin::And:
            out = a & b;
            return true;
        case dx::Bin::Or:
            out = a | b;
            return true;
        case dx::Bin::Xor:
            out = a ^ b;
            return true;
        case dx::Bin::Shl:
            if (b >= 64u) return false;
            out = a << b;
            return true;
        case dx::Bin::LShr:
            if (b >= 64u) return false;
            out = a >> b;
            return true;
        default:
            return false;
    }
}

// A structural key for a value expression, so two resources or offsets built
// by different instructions with the same shape name the same provenance.
std::string ExprKey(const Mod& mod, V v, int depth = 0) {
    if (v.kind == V::Kind::Const) {
        if (v.id < Access::Consts(mod).size()) {
            const UConst& c = Access::Consts(mod)[v.id];
            return "k" + std::to_string(static_cast<long long>(c.iv)) + "." +
                   std::to_string(c.fv);
        }
        return "k?";
    }
    if (v.kind == V::Kind::Global) return "g" + std::to_string(v.id);
    if (v.kind == V::Kind::Func) return "f" + std::to_string(v.id);
    if (v.kind != V::Kind::Inst || v.id >= Access::Insts(mod).size() || depth > 10) {
        return "?" + std::to_string(static_cast<int>(v.kind)) + "." +
               std::to_string(v.id);
    }
    const UInst& inst = Access::Insts(mod)[v.id];
    std::string key = "i" + std::to_string(static_cast<int>(inst.kind)) + ":" +
                      std::to_string(static_cast<unsigned>(inst.sub));
    if (inst.kind == UInst::Kind::Call && inst.u32 < Access::Funcs(mod).size()) {
        key += Access::Funcs(mod)[inst.u32].name;
    }
    key += "(";
    for (const V& a : inst.args) {
        key += ExprKey(mod, a, depth + 1);
        key += ",";
    }
    key += ")";
    return key;
}

// A resource expression whose handle names one fixed binding: constants and
// createHandle/annotateHandle chains over them.
bool IsStableResourceExpr(const Mod& mod, V v, int depth = 0) {
    if (depth > 8) return false;
    if (v.kind == V::Kind::Const) return true;
    if (v.kind != V::Kind::Inst || v.id >= Access::Insts(mod).size()) return false;
    const UInst& inst = Access::Insts(mod)[v.id];
    if (inst.kind != UInst::Kind::Call) return false;
    const std::string& name = Access::CallName(mod, inst);
    if (name != "dx.op.createHandle" && name != "dx.op.createHandleFromBinding" &&
        name != "dx.op.annotateHandle") {
        return false;
    }
    for (const V& a : inst.args) {
        if (!IsStableResourceExpr(mod, a, depth + 1)) return false;
    }
    return true;
}

struct MemFootprint {
    bool lds = false;
    bool stable_base = true;
    std::string base;
    bool bounded = false;
    uint64_t offset = 0;
    uint64_t bytes = 4;
    std::string dynamic;
};

bool HasZeroElementOffset(const Mod& mod, V v, bool& zero) {
    zero = false;
    if (v.kind != V::Kind::Const || v.id >= Access::Consts(mod).size()) return false;
    const UConst& c = Access::Consts(mod)[v.id];
    if (c.kind == UConst::Kind::Undef) {
        zero = true;
        return true;
    }
    if (c.kind == UConst::Kind::Int && c.iv == 0) {
        zero = true;
        return true;
    }
    return false;
}

bool RawBufferFootprint(const Mod& mod, const UInst& inst, bool is_store,
                        MemFootprint& out) {
    const char* wanted =
        is_store ? "dx.op.rawBufferStore.i32" : "dx.op.rawBufferLoad.i32";
    if (!Access::CallNamed(mod, inst, wanted)) return false;
    const size_t mask_idx = is_store ? 8u : 4u;
    const size_t min_args = is_store ? 10u : 6u;
    if (inst.args.size() < min_args) return false;
    uint64_t mask = 0;
    if (!Access::ConstInt(mod, inst.args[mask_idx], mask)) return false;
    uint64_t lanes = 0;
    for (int bit = 0; bit < 8; ++bit) {
        if (((mask >> bit) & 1u) != 0u) ++lanes;
    }
    if (lanes == 0u) return false;
    out = MemFootprint{};
    out.lds = false;
    out.base = "uav:" + ExprKey(mod, inst.args[1]);
    out.stable_base = IsStableResourceExpr(mod, inst.args[1]);
    out.bytes = lanes * 4u;
    bool elem_zero = false;
    const bool elem_ok = HasZeroElementOffset(mod, inst.args[3], elem_zero) && elem_zero;
    uint64_t index = 0;
    if (elem_ok && EvalConstInt(mod, inst.args[2], index)) {
        out.bounded = true;
        out.offset = index;
    } else {
        out.bounded = false;
        out.dynamic = ExprKey(mod, inst.args[2]) + "|" + ExprKey(mod, inst.args[3]);
    }
    return true;
}

bool LdsFootprint(const Mod& mod, const UInst& inst, MemFootprint& out) {
    bool is_read = false;
    bool is_write = false;
    if (!Access::IsLdsAccess(mod, inst, is_read, is_write)) return false;
    if (inst.args.empty()) return false;
    const V ptr = inst.args[0];
    std::vector<V> indices;
    V root = ptr;
    for (int depth = 0; depth < 16; ++depth) {
        if (root.kind != V::Kind::Inst || root.id >= Access::Insts(mod).size()) break;
        const UInst& gep = Access::Insts(mod)[root.id];
        if (gep.kind != UInst::Kind::Gep || gep.args.empty()) break;
        if (gep.args.size() >= 2u) indices.push_back(gep.args.back());
        root = gep.args[0];
    }
    uint64_t stride = 4u;
    if (root.kind == V::Kind::Global && root.id < Access::Globals(mod).size()) {
        const auto& g = Access::Globals(mod)[root.id];
        if (g.ty.id < Access::Types(mod).size() &&
            Access::Types(mod)[g.ty.id].kind == UType::Kind::Array) {
            const uint64_t elem = TypeSizeBytes(mod, Ty{Access::Types(mod)[g.ty.id].b});
            if (elem != 0u) stride = elem;
        }
    }
    bool bounded = indices.size() <= 1u;
    uint64_t total = 0;
    if (bounded && !indices.empty()) {
        uint64_t idx = 0;
        if (EvalConstInt(mod, indices[0], idx)) {
            total = idx * stride;
        } else {
            bounded = false;
        }
    }
    out = MemFootprint{};
    out.lds = true;
    out.stable_base = true;
    out.base = "lds:" + ExprKey(mod, root);
    uint64_t bytes = 4u;
    if (is_write) {
        if (inst.args.size() >= 2u) bytes = TypeSizeBytes(mod, mod.TypeOf(inst.args[1]));
    } else {
        bytes = TypeSizeBytes(mod, inst.ty);
    }
    out.bytes = bytes == 0u ? 4u : bytes;
    out.bounded = bounded;
    out.offset = bounded ? total : 0u;
    if (!bounded) out.dynamic = ExprKey(mod, ptr);
    return true;
}

bool SameFootprintBase(const MemFootprint& x, const MemFootprint& y) {
    return x.lds == y.lds && x.base == y.base;
}

// May the two footprints name the same bytes? Only two fixed resources with
// different bases, or two bounded intervals that do not intersect, are
// provably disjoint.
bool FootprintsOverlap(const MemFootprint& x, const MemFootprint& y) {
    if (!SameFootprintBase(x, y)) return !(x.stable_base && y.stable_base);
    if (x.bounded && y.bounded) {
        return x.offset < y.offset + y.bytes && y.offset < x.offset + x.bytes;
    }
    return true;
}

bool StoreCovers(const MemFootprint& later, const MemFootprint& first) {
    if (!SameFootprintBase(later, first)) return false;
    if (later.bounded && first.bounded) {
        return later.offset <= first.offset &&
               first.offset + first.bytes <= later.offset + later.bytes;
    }
    if (!later.bounded && !first.bounded) {
        return later.dynamic == first.dynamic && later.bytes >= first.bytes;
    }
    return false;
}

enum class MemKind : uint8_t { kNone, kWrite, kRead, kReadWrite, kBarrier, kUnknown };

struct MemAccess {
    MemKind kind = MemKind::kNone;
    bool has_fp = false;
    MemFootprint fp{};
};

bool IsPureDxOpName(const std::string& name) {
    static constexpr const char* kPurePrefixes[] = {
        "dx.op.unary",        "dx.op.binary",         "dx.op.tertiary",
        "dx.op.dot",          "dx.op.wave",           "dx.op.quad",
        "dx.op.threadId",     "dx.op.groupId",        "dx.op.flattenedThreadIdInGroup",
        "dx.op.cbufferLoadLegacy",                  "dx.op.loadInput",
        "dx.op.createHandle", "dx.op.annotateHandle", "dx.op.legacyF32ToF16",
        "dx.op.legacyF16ToF32",                     "dx.op.bitcast",
        "dx.op.makeDouble",   "dx.op.splitDouble",    "dx.op.viewID",
        "dx.op.coverage",     "dx.op.sampleIndex",
    };
    for (const char* prefix : kPurePrefixes) {
        if (NameStarts(name, prefix)) return true;
    }
    return false;
}

MemAccess ClassifyAccess(const Mod& mod, const UInst& inst) {
    MemAccess access{};
    if (inst.kind == UInst::Kind::Load || inst.kind == UInst::Kind::Store ||
        inst.kind == UInst::Kind::AtomicRmw || inst.kind == UInst::Kind::CmpXchg) {
        bool is_read = false;
        bool is_write = false;
        if (Access::IsLdsAccess(mod, inst, is_read, is_write)) {
            access.kind = (is_read && is_write)
                              ? MemKind::kReadWrite
                              : (is_write ? MemKind::kWrite : MemKind::kRead);
            access.has_fp = LdsFootprint(mod, inst, access.fp);
            if (!access.has_fp) access.kind = MemKind::kUnknown;
        }
        return access;
    }
    if (inst.kind != UInst::Kind::Call) return access;
    const std::string& name = Access::CallName(mod, inst);
    if (name == "dx.op.barrier") {
        access.kind = MemKind::kBarrier;
        return access;
    }
    if (name == "dx.op.rawBufferStore.i32") {
        access.kind = MemKind::kWrite;
        access.has_fp = RawBufferFootprint(mod, inst, true, access.fp);
        if (!access.has_fp) access.kind = MemKind::kUnknown;
        return access;
    }
    if (name == "dx.op.rawBufferLoad.i32") {
        access.kind = MemKind::kRead;
        access.has_fp = RawBufferFootprint(mod, inst, false, access.fp);
        if (!access.has_fp) access.kind = MemKind::kUnknown;
        return access;
    }
    if (!IsPureDxOpName(name)) access.kind = MemKind::kUnknown;
    return access;
}

bool GuardBitcastSource(const Mod& mod, V v, V& f32_src) {
    if (v.kind != V::Kind::Inst || v.id >= Access::Insts(mod).size()) return false;
    const UInst& inst = Access::Insts(mod)[v.id];
    if (inst.kind != UInst::Kind::Cast || inst.args.size() != 1u) return false;
    if (static_cast<dx::Cast>(inst.sub) != dx::Cast::Bitcast) return false;
    if (!IsFloat32Type(mod, mod.TypeOf(inst.args[0]))) return false;
    f32_src = inst.args[0];
    return true;
}

bool GuardSignMask(const Mod& mod, V v, V& f32_src) {
    if (v.kind != V::Kind::Inst || v.id >= Access::Insts(mod).size()) return false;
    const UInst& inst = Access::Insts(mod)[v.id];
    if (inst.kind != UInst::Kind::Bin || static_cast<dx::Bin>(inst.sub) != dx::Bin::And ||
        inst.args.size() != 2u) {
        return false;
    }
    uint64_t mask = 0;
    if (!Access::ConstInt(mod, inst.args[1], mask)) return false;
    if ((mask & 0xFFFFFFFFu) != 0x7FFFFFFFu) return false;
    return GuardBitcastSource(mod, inst.args[0], f32_src);
}

bool GuardCompare(const Mod& mod, V v, uint32_t value, V& f32_src) {
    if (v.kind != V::Kind::Inst || v.id >= Access::Insts(mod).size()) return false;
    const UInst& inst = Access::Insts(mod)[v.id];
    if (inst.kind != UInst::Kind::Cmp || inst.sub != dx::pred::kEq ||
        inst.args.size() != 2u) {
        return false;
    }
    uint64_t rhs = 0;
    if (!Access::ConstInt(mod, inst.args[1], rhs)) return false;
    if ((rhs & 0xFFFFFFFFu) != value) return false;
    return GuardSignMask(mod, inst.args[0], f32_src);
}

// Matches the select scaffolding EmitLegacyMulGuard emits:
// select((zero(a) & inf(b)) | (zero(b) & inf(a)), 0.0f, a * b).
bool MatchLegacyMulGuard(const Mod& mod, const UInst& sel, uint32_t& mul_id, V& a,
                         V& b) {
    if (sel.kind != UInst::Kind::Select || sel.args.size() != 3u) return false;
    const V tval = sel.args[1];
    const V fval = sel.args[2];
    if (tval.kind != V::Kind::Const || tval.id >= Access::Consts(mod).size()) {
        return false;
    }
    const UConst& tc = Access::Consts(mod)[tval.id];
    if (tc.kind != UConst::Kind::Float || (tc.fv & 0x7FFFFFFFu) != 0u) return false;
    if (fval.kind != V::Kind::Inst || fval.id >= Access::Insts(mod).size()) return false;
    const UInst& mul = Access::Insts(mod)[fval.id];
    if (mul.kind != UInst::Kind::Bin || static_cast<dx::Bin>(mul.sub) != dx::Bin::Mul ||
        mul.args.size() != 2u) {
        return false;
    }
    if (!IsFloat32Type(mod, mul.ty)) return false;
    const V cond = sel.args[0];
    if (cond.kind != V::Kind::Inst || cond.id >= Access::Insts(mod).size()) return false;
    const UInst& or_inst = Access::Insts(mod)[cond.id];
    if (or_inst.kind != UInst::Kind::Bin ||
        static_cast<dx::Bin>(or_inst.sub) != dx::Bin::Or || or_inst.args.size() != 2u) {
        return false;
    }
    auto pair_operands = [&](V and_val, V& zero_src, V& inf_src) -> bool {
        if (and_val.kind != V::Kind::Inst || and_val.id >= Access::Insts(mod).size()) {
            return false;
        }
        const UInst& and_inst = Access::Insts(mod)[and_val.id];
        if (and_inst.kind != UInst::Kind::Bin ||
            static_cast<dx::Bin>(and_inst.sub) != dx::Bin::And ||
            and_inst.args.size() != 2u) {
            return false;
        }
        V s0{};
        V s1{};
        if (GuardCompare(mod, and_inst.args[0], 0u, s0) &&
            GuardCompare(mod, and_inst.args[1], 0x7F800000u, s1)) {
            zero_src = s0;
            inf_src = s1;
            return true;
        }
        if (GuardCompare(mod, and_inst.args[1], 0u, s0) &&
            GuardCompare(mod, and_inst.args[0], 0x7F800000u, s1)) {
            zero_src = s0;
            inf_src = s1;
            return true;
        }
        return false;
    };
    V z0{};
    V i0{};
    V z1{};
    V i1{};
    if (!pair_operands(or_inst.args[0], z0, i0)) return false;
    if (!pair_operands(or_inst.args[1], z1, i1)) return false;
    const V ma = mul.args[0];
    const V mb = mul.args[1];
    const bool ok = (z0 == ma && i0 == mb && z1 == mb && i1 == ma) ||
                    (z0 == mb && i0 == ma && z1 == ma && i1 == mb);
    if (!ok) return false;
    mul_id = fval.id;
    a = ma;
    b = mb;
    return true;
}

bool IsFiniteF32Const(const Mod& mod, V v) {
    if (v.kind != V::Kind::Const || v.id >= Access::Consts(mod).size()) return false;
    const UConst& c = Access::Consts(mod)[v.id];
    if (c.kind != UConst::Kind::Float) return false;
    if (!IsFloat32Type(mod, c.ty)) return false;
    return (c.fv & 0x7F800000u) != 0x7F800000u;
}

// The finite-operand facts: finite f32 constants, the saturate clamp, safe
// unary and binary float forms over finite operands, integer-to-float
// conversions, selects and phis over finite arms. Plain float arithmetic is
// not listed because it can overflow to infinity.
std::vector<uint8_t> ComputeFiniteValues(const Mod& mod) {
    const size_t n = Access::Insts(mod).size();
    std::vector<uint8_t> finite(n, 0u);
    if (n == 0u) return finite;
    auto val_finite = [&](V v) -> bool {
        if (v.kind == V::Kind::Inst) return v.id < n && finite[v.id] != 0u;
        if (v.kind == V::Kind::Const) return IsFiniteF32Const(mod, v);
        return false;
    };
    for (int round = 0; round < 64; ++round) {
        bool changed = false;
        for (size_t b = 0; b < Access::Blocks(mod).size(); ++b) {
            if (!Access::Live(mod, b)) continue;
            const auto& blk = Access::Blocks(mod)[b];
            for (uint32_t id : blk.body) {
                if (id >= n || !Access::LiveInst(mod, id) || finite[id] != 0u) continue;
                const UInst& inst = Access::Insts(mod)[id];
                bool f = false;
                if (inst.kind == UInst::Kind::Cast) {
                    const auto cast = static_cast<dx::Cast>(inst.sub);
                    if (cast == dx::Cast::SiToFp || cast == dx::Cast::UiToFp) {
                        f = IsFloat32Type(mod, inst.ty);
                    } else if (cast == dx::Cast::Bitcast && inst.args.size() == 1u) {
                        // A finite f32 bit pattern survives the bitcast to i32
                        // and back, which is how register values round-trip.
                        const Ty src_ty = mod.TypeOf(inst.args[0]);
                        const bool f32_to_i32 =
                            IsFloat32Type(mod, src_ty) && IsInt32Type(mod, inst.ty);
                        const bool i32_to_f32 =
                            IsInt32Type(mod, src_ty) && IsFloat32Type(mod, inst.ty);
                        f = (f32_to_i32 || i32_to_f32) && val_finite(inst.args[0]);
                    }
                } else if (inst.kind == UInst::Kind::Select) {
                    f = inst.args.size() >= 3u && val_finite(inst.args[1]) &&
                        val_finite(inst.args[2]);
                } else if (inst.kind == UInst::Kind::Call) {
                    const std::string& name = Access::CallName(mod, inst);
                    if (name == "dx.op.unary.f32" && inst.args.size() >= 2u) {
                        uint64_t op = 0;
                        if (Access::ConstInt(mod, inst.args[0], op)) {
                            switch (op) {
                                case 7u:  // Saturate: [0, 1], NaN gives 0
                                    f = true;
                                    break;
                                case 6u:   // FAbs
                                case 12u:  // Cos
                                case 13u:  // Sin
                                case 22u:  // Frac
                                case 26u:  // RoundNE
                                case 27u:  // RoundNI
                                case 28u:  // RoundPI
                                case 29u:  // RoundZ
                                    f = val_finite(inst.args[1]);
                                    break;
                                default:
                                    break;
                            }
                        }
                    } else if (name == "dx.op.binary.f32" && inst.args.size() >= 3u) {
                        uint64_t op = 0;
                        if (Access::ConstInt(mod, inst.args[0], op) &&
                            (op == 35u || op == 36u)) {
                            f = val_finite(inst.args[1]) && val_finite(inst.args[2]);
                        }
                    }
                }
                if (f) {
                    finite[id] = 1u;
                    changed = true;
                }
            }
            for (uint32_t phi : blk.phis) {
                if (phi >= n || !Access::LiveInst(mod, phi) || finite[phi] != 0u) continue;
                const UInst& inst = Access::Insts(mod)[phi];
                if (!IsFloat32Type(mod, inst.ty) || inst.phi_in.empty()) continue;
                bool all = true;
                for (const auto& [v, pred] : inst.phi_in) {
                    (void)pred;
                    if (!val_finite(v)) {
                        all = false;
                        break;
                    }
                }
                if (all) {
                    finite[phi] = 1u;
                    changed = true;
                }
            }
        }
        if (!changed) break;
    }
    return finite;
}

}  // namespace

size_t ElideRedundantStores(Mod& mod, DxilStoreProvenanceReport* report) {
    size_t analyzed = 0;
    size_t elided = 0;
    for (size_t b = 0; b < Access::Blocks(mod).size(); ++b) {
        if (!Access::Live(mod, b)) continue;
        const auto& blk = Access::Blocks(mod)[b];
        std::vector<uint32_t> dead;
        for (size_t pos = 0; pos < blk.body.size(); ++pos) {
            const uint32_t id = blk.body[pos];
            if (!Access::LiveInst(mod, id)) continue;
            const MemAccess self = ClassifyAccess(mod, Access::Insts(mod)[id]);
            if (self.kind != MemKind::kWrite || !self.has_fp) continue;
            ++analyzed;
            bool overwritten = false;
            for (size_t j = pos + 1u; j < blk.body.size(); ++j) {
                const uint32_t xid = blk.body[j];
                if (!Access::LiveInst(mod, xid)) continue;
                const MemAccess other = ClassifyAccess(mod, Access::Insts(mod)[xid]);
                if (other.kind == MemKind::kNone) continue;
                if (other.kind == MemKind::kBarrier || other.kind == MemKind::kUnknown) break;
                if (other.kind == MemKind::kWrite) {
                    if (!other.has_fp) break;
                    if (StoreCovers(other.fp, self.fp)) {
                        overwritten = true;
                        break;
                    }
                    if (FootprintsOverlap(other.fp, self.fp)) break;
                    continue;
                }
                // A read or read-modify-write observes the store when it may
                // alias the footprint.
                if (!other.has_fp || FootprintsOverlap(other.fp, self.fp)) break;
            }
            if (overwritten) dead.push_back(id);
        }
        for (uint32_t id : dead) {
            if (Access::RemoveFromBody(mod, b, id)) ++elided;
        }
    }
    if (report != nullptr) {
        report->stores_analyzed += static_cast<uint32_t>(analyzed);
        report->stores_elided += static_cast<uint32_t>(elided);
    }
    return elided;
}

size_t ElideDisjointUavBarriers(Mod& mod, DxilStoreProvenanceReport* report) {
    size_t live_blocks = 0;
    for (size_t b = 0; b < Access::Blocks(mod).size(); ++b) {
        if (Access::Live(mod, b)) ++live_blocks;
    }
    // The whole shader must be the one block the footprint scan sees, so a
    // barrier is only elided when no access in another block can alias it.
    if (live_blocks != 1u) return 0u;
    size_t elided = 0;
    for (size_t b = 0; b < Access::Blocks(mod).size(); ++b) {
        if (!Access::Live(mod, b)) continue;
        const auto& blk = Access::Blocks(mod)[b];
        std::vector<uint32_t> candidates;
        for (size_t pos = 0; pos < blk.body.size(); ++pos) {
            const uint32_t id = blk.body[pos];
            if (!Access::LiveInst(mod, id)) continue;
            const UInst& inst = Access::Insts(mod)[id];
            if (!Access::CallNamed(mod, inst, "dx.op.barrier")) continue;
            if (inst.args.size() < 2u) continue;
            uint64_t flags = 0;
            if (!Access::ConstInt(mod, inst.args[1], flags)) continue;
            // Only a barrier that fences UAV memory and does not synchronise
            // the thread group or group-shared memory can be proven redundant
            // from UAV footprints alone.
            if (flags == 0u || (flags & ~0x6ull) != 0u) continue;
            std::vector<MemFootprint> before;
            std::vector<MemFootprint> after;
            bool ok = true;
            for (size_t k = pos; k > 0u && ok; --k) {
                const uint32_t xid = blk.body[k - 1u];
                if (!Access::LiveInst(mod, xid)) continue;
                const MemAccess access = ClassifyAccess(mod, Access::Insts(mod)[xid]);
                if (access.kind == MemKind::kNone) continue;
                if (access.kind == MemKind::kBarrier || access.kind == MemKind::kUnknown ||
                    !access.has_fp) {
                    ok = false;
                    break;
                }
                before.push_back(access.fp);
            }
            for (size_t k = pos + 1u; k < blk.body.size() && ok; ++k) {
                const uint32_t xid = blk.body[k];
                if (!Access::LiveInst(mod, xid)) continue;
                const MemAccess access = ClassifyAccess(mod, Access::Insts(mod)[xid]);
                if (access.kind == MemKind::kNone) continue;
                if (access.kind == MemKind::kBarrier || access.kind == MemKind::kUnknown ||
                    !access.has_fp) {
                    ok = false;
                    break;
                }
                after.push_back(access.fp);
            }
            if (!ok || before.empty() || after.empty()) continue;
            bool disjoint = true;
            for (const MemFootprint& x : before) {
                for (const MemFootprint& y : after) {
                    if (FootprintsOverlap(x, y)) {
                        disjoint = false;
                        break;
                    }
                }
                if (!disjoint) break;
            }
            if (disjoint) candidates.push_back(id);
        }
        for (uint32_t id : candidates) {
            if (Access::RemoveFromBody(mod, b, id)) ++elided;
        }
    }
    if (report != nullptr) {
        report->uav_barriers_elided += static_cast<uint32_t>(elided);
    }
    return elided;
}

size_t RunDxilStoreProvenancePasses(Mod& mod, DxilStoreProvenanceReport* report) {
    DxilStoreProvenanceReport local{};
    DxilStoreProvenanceReport* out = report != nullptr ? report : &local;
    const size_t changes =
        ElideRedundantStores(mod, out) + ElideDisjointUavBarriers(mod, out);
    if (changes != 0u) (void)mod.SweepUnusedDeclarations();
    return changes;
}

size_t SimplifyFiniteLegacyMuls(Mod& mod, DxilFiniteLegacyMulReport* report) {
    const size_t n = Access::Insts(mod).size();
    const size_t blocks = Access::Blocks(mod).size();
    if (n == 0u || blocks == 0u) return 0u;
    const std::vector<uint8_t> finite = ComputeFiniteValues(mod);
    uint32_t proven = 0;
    for (size_t id = 0; id < n; ++id) {
        if (!Access::LiveInst(mod, static_cast<uint32_t>(id))) continue;
        if (finite[id] == 0u) continue;
        if (!IsFloat32Type(mod, Access::Insts(mod)[id].ty)) continue;
        ++proven;
    }
    auto val_finite = [&](V v) -> bool {
        if (v.kind == V::Kind::Inst) return v.id < n && finite[v.id] != 0u;
        if (v.kind == V::Kind::Const) return IsFiniteF32Const(mod, v);
        return false;
    };
    size_t folded = 0;
    for (size_t b = 0; b < blocks; ++b) {
        if (!Access::Live(mod, b)) continue;
        const auto& blk = Access::Blocks(mod)[b];
        for (size_t pos = 0; pos < blk.body.size(); ++pos) {
            const uint32_t id = blk.body[pos];
            if (!Access::LiveInst(mod, id)) continue;
            const UInst& sel = Access::Insts(mod)[id];
            uint32_t mul_id = 0;
            V a{};
            V c{};
            if (!MatchLegacyMulGuard(mod, sel, mul_id, a, c)) continue;
            if (!val_finite(a) || !val_finite(c)) continue;
            // Both operands are finite, so the zero-beside-infinite select
            // condition is false and the select is the native product.
            auto rewrite = [&](V& v) {
                if (v == V::Inst(id)) v = V::Inst(mul_id);
            };
            for (size_t rb = 0; rb < blocks; ++rb) {
                if (!Access::Live(mod, rb)) continue;
                auto& rblk = Access::Blocks(mod)[rb];
                for (uint32_t uid : rblk.body) {
                    if (uid == id) continue;
                    for (V& arg : Access::Insts(mod)[uid].args) rewrite(arg);
                }
                for (uint32_t phi : rblk.phis) {
                    for (auto& [v, pred] : Access::Insts(mod)[phi].phi_in) {
                        (void)pred;
                        rewrite(v);
                    }
                }
                if (rblk.term.has_value() && rblk.term->kind == dx::Term::Kind::CondBr) {
                    rewrite(rblk.term->cond);
                }
            }
            ++folded;
        }
    }
    if (report != nullptr) {
        report->values_proven_finite = proven;
        report->legacy_muls_simplified += static_cast<uint32_t>(folded);
    }
    if (folded == 0u) return 0u;
    // Drop the pure guard scaffolding that no longer has a use: the folded
    // select, the bit tests and bitcasts, and any product left dead.
    for (int round = 0; round < 64; ++round) {
        std::vector<uint32_t> uses(n, 0u);
        for (size_t b = 0; b < blocks; ++b) {
            if (!Access::Live(mod, b)) continue;
            auto& blk = Access::Blocks(mod)[b];
            for (uint32_t uid : blk.body) {
                const UInst& inst = Access::Insts(mod)[uid];
                for (const V& a : inst.args) {
                    if (a.kind == V::Kind::Inst && a.id < n) ++uses[a.id];
                }
            }
            for (uint32_t phi : blk.phis) {
                for (const auto& [v, pred] : Access::Insts(mod)[phi].phi_in) {
                    (void)pred;
                    if (v.kind == V::Kind::Inst && v.id < n) ++uses[v.id];
                }
            }
            if (blk.term.has_value() && blk.term->kind == dx::Term::Kind::CondBr &&
                blk.term->cond.kind == V::Kind::Inst && blk.term->cond.id < n) {
                ++uses[blk.term->cond.id];
            }
        }
        bool removed_any = false;
        for (size_t b = 0; b < blocks; ++b) {
            if (!Access::Live(mod, b)) continue;
            auto& blk = Access::Blocks(mod)[b];
            std::vector<uint32_t> dead;
            for (uint32_t uid : blk.body) {
                if (!Access::LiveInst(mod, uid) || uid >= n) continue;
                if (uses[uid] != 0u) continue;
                const UInst& inst = Access::Insts(mod)[uid];
                if (inst.kind == UInst::Kind::Bin || inst.kind == UInst::Kind::Cast ||
                    inst.kind == UInst::Kind::Cmp || inst.kind == UInst::Kind::Select ||
                    inst.kind == UInst::Kind::Extract) {
                    dead.push_back(uid);
                }
            }
            for (uint32_t uid : dead) {
                if (Access::RemoveFromBody(mod, b, uid)) removed_any = true;
            }
        }
        if (!removed_any) break;
    }
    return folded;
}

size_t RunDxilFiniteLegacyMulPasses(Mod& mod, DxilFiniteLegacyMulReport* report) {
    DxilFiniteLegacyMulReport local{};
    DxilFiniteLegacyMulReport* out = report != nullptr ? report : &local;
    const size_t changes = SimplifyFiniteLegacyMuls(mod, out);
    if (changes != 0u) (void)mod.SweepUnusedDeclarations();
    return changes;
}

}  // namespace blackwall::gpu

// ---------------------------------------------------------------------------
// Issue #1008: compute wave-plan uniform split and software RayNodes fallback
// ---------------------------------------------------------------------------

namespace blackwall::gpu {

namespace {

bool ExactOneValue(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool StartsWithText(const char* text, const char* prefix) noexcept {
    if (text == nullptr || prefix == nullptr) return false;
    while (*prefix != '\0') {
        if (*text != *prefix) return false;
        ++text;
        ++prefix;
    }
    return true;
}

bool IsCrossHalfOpcode(const char* name, bool has_dpp) noexcept {
    if (name == nullptr) return false;
    if (has_dpp) return true;
    static constexpr const char* kCrossHalfPrefixes[] = {
        "v_readlane_",   "v_readfirstlane_", "v_writelane_",
        "v_mbcnt_",      "v_permlane",       "v_perm_",
        "ds_bpermute_",  "ds_swizzle_",      "ds_permute_",
        "image_bvh_",    "image_bvh64_",
    };
    for (const char* prefix : kCrossHalfPrefixes) {
        if (StartsWithText(name, prefix)) return true;
    }
    // A compare that writes the execution mask spans the whole wave on the
    // console; the split mapping cannot carry one 64-lane mask across two
    // independent host waves.
    return StartsWithText(name, "v_cmpx_");
}

}  // namespace

bool ComputeWavePlanSplitEnabled(const char* env_value) noexcept {
    return ExactOneValue(env_value);
}

bool ComputeWavePlanSplitEnabled() noexcept {
    return ComputeWavePlanSplitEnabled(std::getenv(kComputeWavePlanSplitEnv));
}

ComputeWavePlan AnalyzeComputeWavePlan(const rdna2::IrProgram& ir,
                                       bool is_compute_wave64) noexcept {
    ComputeWavePlan plan{};
    plan.decode_ok = true;
    plan.eligible = is_compute_wave64 && ir.wave64;
    for (const rdna2::IrBlock& block : ir.blocks) {
        for (const rdna2::IrInst& inst : block.insts) {
            const char* name =
                rdna2::LookupOpcodeName(inst.machine.encoding, inst.machine.opcode);
            bool has_dpp = false;
            if (const auto* valu = std::get_if<rdna2::ValuFields>(&inst.fields);
                valu != nullptr && valu->dpp.has_value()) {
                has_dpp = true;
            }
            if (IsCrossHalfOpcode(name, has_dpp)) {
                ++plan.cross_half_ops;
            }
            if (inst.machine.encoding == rdna2::Encoding::Ds) {
                ++plan.lds_ops;
            }
            for (const auto& write : inst.writes) {
                if (write.first.kind == rdna2::Reg::Kind::S ||
                    write.first.kind == rdna2::Reg::Kind::Scc) {
                    ++plan.scalar_writes;
                }
            }
        }
    }
    plan.choice = (plan.eligible && plan.cross_half_ops == 0 && plan.lds_ops == 0 &&
                   plan.scalar_writes == 0)
                      ? ComputeWavePlan::Choice::kUniformSplit
                      : ComputeWavePlan::Choice::kKeepPaired;
    return plan;
}

ComputeWavePlan AnalyzeComputeWavePlan(const rdna2::NativeProgram& program) {
    const bool is_compute_wave64 =
        program.stage == rdna2::HwStage::Cs && program.wave64;
    rdna2::IrProgram ir;
    const Status st = rdna2::BuildSsaIr(program.code.data(), program.code.size(),
                                        program.wave64, program.vgprs, ir,
                                        program.sgprs);
    if (!st.ok()) {
        ComputeWavePlan plan{};
        plan.decode_ok = false;
        plan.eligible = false;
        plan.choice = ComputeWavePlan::Choice::kKeepPaired;
        return plan;
    }
    return AnalyzeComputeWavePlan(ir, is_compute_wave64);
}

bool BvhSoftwareRayNodesEnabled(const char* env_value) noexcept {
    return ExactOneValue(env_value);
}

bool BvhSoftwareRayNodesEnabled() noexcept {
    return BvhSoftwareRayNodesEnabled(std::getenv(kBvhSoftwareRayNodesEnv));
}

RayNodes::Mode RayNodes::Resolve(bool host_ray_query_available,
                                 bool disabled_by_switch) noexcept {
    return (!host_ray_query_available || disabled_by_switch) ? Mode::kLowered
                                                             : Mode::kHardwareRayQuery;
}

RayNodes::Mode RayNodes::ResolveForHost(bool host_ray_query_available) noexcept {
    return Resolve(host_ray_query_available, BvhSoftwareRayNodesEnabled());
}

bool RayNodes::UsesSoftwareLowering(bool host_ray_query_available,
                                    bool disabled_by_switch) noexcept {
    return Resolve(host_ray_query_available, disabled_by_switch) == Mode::kLowered;
}

const char* RayNodes::ModeName(Mode mode) noexcept {
    return mode == Mode::kLowered ? "lowered" : "rayquery";
}

uint32_t RayNodes::SanitizeNodeCount(uint64_t tlas_address,
                                     uint32_t declared_nodes) noexcept {
    if (tlas_address == 0) return 0;
    if (declared_nodes == 0 || declared_nodes > kMaxNodes) return 0;
    return declared_nodes;
}

RayNodes::WalkResult RayNodes::SoftwareWalk(uint32_t node_count,
                                           const float* origin, const float* dir,
                                           float tmax, const uint32_t* tlas,
                                           uint32_t tlas_words) noexcept {
    // Issue #1059: the result starts as the miss the empty-TLAS edge reports,
    // and a zero node count leaves it there without a single node read.
    WalkResult out{};
    out.status = 0;
    out.best = tmax;
    out.bary_u = 0.0f;
    out.bary_v = 0.0f;
    if (node_count == 0) return out;
    const float zero_f = 0.0f;
    const float one_f = 1.0f;
    const float eps_f = 1e-8f;
    const float tiny_f = 1e-20f;
    const float t_min_f = 0.001f;
    auto word = [&](uint32_t node, uint32_t byte_off) -> uint32_t {
        const uint32_t at = kHeaderBytes + node * kNodeStrideBytes + byte_off;
        const uint32_t index = at / 4u;
        if (tlas == nullptr || index >= tlas_words) {
            ++out.out_of_bounds_reads;
            return 0u;
        }
        ++out.node_dwords_read;
        return tlas[index];
    };
    auto fbits = [](uint32_t bits) -> float {
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    };
    uint32_t status = 0;
    float best = tmax;
    float bary_u = 0.0f;
    float bary_v = 0.0f;
    for (uint32_t index = 0; index < node_count; ++index) {
        float tmin = t_min_f;
        float tmax_local = best;
        for (uint32_t axis = 0; axis < 3u; ++axis) {
            const float bmin = fbits(word(index, 4u * axis));
            const float bmax = fbits(word(index, 12u + 4u * axis));
            float d = dir[axis];
            const bool near_zero = std::fabs(d) < eps_f;
            const bool negative = d < zero_f;
            const float signed_tiny = negative ? (zero_f - tiny_f) : tiny_f;
            if (near_zero) d = signed_tiny;
            const float t0 = (bmin - origin[axis]) / d;
            const float t1 = (bmax - origin[axis]) / d;
            const bool swap = t0 > t1;
            const float lo = swap ? t1 : t0;
            const float hi = swap ? t0 : t1;
            tmin = (tmin < lo) ? lo : tmin;
            tmax_local = (tmax_local < hi) ? tmax_local : hi;
        }
        const bool box_hit = (tmax_local >= tmin) && (tmax_local >= zero_f);
        const uint32_t kind = word(index, kKindWordOffset);
        const bool is_triangle = kind == 1u;
        auto tri_word = [&](uint32_t k) -> float {
            return fbits(word(index, kTriangleWordOffset + 4u * k));
        };
        const float v0[3] = {tri_word(0u), tri_word(1u), tri_word(2u)};
        const float v1[3] = {tri_word(3u), tri_word(4u), tri_word(5u)};
        const float v2[3] = {tri_word(6u), tri_word(7u), tri_word(8u)};
        auto cross = [&](const float* a, const float* b, float* dst) {
            dst[0] = a[1] * b[2] - a[2] * b[1];
            dst[1] = a[2] * b[0] - a[0] * b[2];
            dst[2] = a[0] * b[1] - a[1] * b[0];
        };
        auto dot = [&](const float* a, const float* b) {
            return (a[0] * b[0] + a[1] * b[1]) + a[2] * b[2];
        };
        const float e1[3] = {v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2]};
        const float e2[3] = {v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2]};
        float pvec[3];
        cross(dir, e2, pvec);
        const float det = dot(e1, pvec);
        const bool nonparallel = std::fabs(det) > eps_f;
        const float det_safe = nonparallel ? det : one_f;
        const float inv_det = one_f / det_safe;
        const float tvec[3] = {origin[0] - v0[0], origin[1] - v0[1], origin[2] - v0[2]};
        const float u = dot(tvec, pvec) * inv_det;
        const bool u_ok = (u >= zero_f) && (u <= one_f);
        float qvec[3];
        cross(tvec, e1, qvec);
        const float v = dot(dir, qvec) * inv_det;
        const bool uv_ok = (v >= zero_f) && ((u + v) <= one_f);
        const float t = dot(e2, qvec) * inv_det;
        const bool t_ok = (t >= t_min_f) && (t < best);
        const bool hit = box_hit && is_triangle && nonparallel && u_ok && uv_ok && t_ok;
        // Issue #1059: the post-iteration values the loop-exit edge hands the
        // exit block, so the final node's hit is not lost.
        if (hit) {
            status = 1;
            best = t;
            bary_u = u;
            bary_v = v;
        }
    }
    out.status = status;
    out.best = best;
    out.bary_u = bary_u;
    out.bary_v = bary_v;
    return out;
}

}  // namespace blackwall::gpu
