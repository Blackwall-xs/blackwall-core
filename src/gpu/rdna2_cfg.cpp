// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_cfg.h"

#include <algorithm>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace blackwall::rdna2 {

namespace {

/// The blocks `block` can go on to, in the order its exit names them.
void AppendSuccessors(const IrBlock& block, std::vector<size_t>& out_successors) {
    switch (block.exit.kind) {
        case Exit::Kind::Jump:
            out_successors.push_back(block.exit.taken);
            break;
        case Exit::Kind::Branch:
            out_successors.push_back(block.exit.taken);
            out_successors.push_back(block.exit.not_taken);
            break;
        case Exit::Kind::Indirect:
            // A bounded indirect branch (`s_setpc_b64` over a known few
            // targets, stage F25) reaches exactly those blocks.  One with no
            // target set reaches nothing, and is refused below.
            out_successors.insert(out_successors.end(), block.exit.targets.begin(),
                                  block.exit.targets.end());
            break;
        case Exit::Kind::End:
            break;
    }
}

std::vector<std::vector<size_t>> BuildPredecessors(const std::vector<IrBlock>& blocks) {
    std::vector<std::vector<size_t>> preds(blocks.size());
    std::vector<size_t> successors;
    for (size_t b = 0; b < blocks.size(); ++b) {
        successors.clear();
        AppendSuccessors(blocks[b], successors);
        for (size_t s : successors) {
            if (s < blocks.size()) preds[s].push_back(b);
        }
    }
    // A block that branches to the same successor twice names it once, and the
    // list is sorted so a later pass walks it in the same order every run.
    for (auto& list : preds) {
        std::sort(list.begin(), list.end());
        list.erase(std::unique(list.begin(), list.end()), list.end());
    }
    return preds;
}

/// Reverse postorder from the entry block: each block after every block that
/// dominates it.  A block nothing reaches is not in the result.
std::vector<size_t> ReversePostorder(const std::vector<IrBlock>& blocks) {
    std::vector<size_t> postorder;
    if (blocks.empty()) return postorder;
    postorder.reserve(blocks.size());

    // 0 not visited, 1 on the stack, 2 finished.
    std::vector<uint8_t> state(blocks.size(), 0);
    struct Frame {
        size_t block;
        size_t next_successor;
    };
    std::vector<Frame> stack;
    std::vector<size_t> successors;
    state[0] = 1;
    stack.push_back({0, 0});
    while (!stack.empty()) {
        const size_t block = stack.back().block;
        successors.clear();
        AppendSuccessors(blocks[block], successors);
        bool descended = false;
        while (stack.back().next_successor < successors.size()) {
            const size_t s = successors[stack.back().next_successor++];
            if (s >= blocks.size() || state[s] != 0) continue;
            state[s] = 1;
            stack.push_back({s, 0});
            descended = true;
            break;
        }
        if (descended) continue;
        postorder.push_back(block);
        state[block] = 2;
        stack.pop_back();
    }
    std::reverse(postorder.begin(), postorder.end());
    return postorder;
}

/// Whether `a` dominates `b` on the dominator tree `dominator` describes.
bool Dominates(const std::vector<size_t>& dominator, size_t a, size_t b) {
    size_t block = b;
    for (size_t step = 0; step <= dominator.size(); ++step) {
        if (block == a) return true;
        if (block == kNoBlock) return false;
        const size_t next = dominator[block];
        if (next == block) return false;  // reached the root without meeting `a`
        block = next;
    }
    return false;
}

}  // namespace

bool LoopRegion::Contains(size_t block) const {
    return std::binary_search(blocks.begin(), blocks.end(), block);
}

const LoopRegion* ControlFlow::InnermostLoop(size_t block) const {
    const LoopRegion* innermost = nullptr;
    for (const auto& loop : loops) {
        if (!loop.Contains(block)) continue;
        if (innermost == nullptr || loop.depth > innermost->depth) innermost = &loop;
    }
    return innermost;
}

bool ControlFlow::Nests(const LoopRegion& inner, const LoopRegion& outer) const {
    return &inner != &outer && outer.Contains(inner.header);
}

Status AnalyzeControlFlow(const IrProgram& program, ControlFlow& out_control_flow) {
    out_control_flow = ControlFlow{};
    const std::vector<IrBlock>& blocks = program.blocks;
    out_control_flow.dominator.assign(blocks.size(), kNoBlock);
    out_control_flow.depth.assign(blocks.size(), 0);
    out_control_flow.irreducible_splits = program.irreducible_splits;
    if (blocks.empty()) {
        return Status::Error(StatusCode::ShaderError, "Shader program has no basic blocks");
    }

    // A branch to a block the program does not have cannot be lowered, and an
    // indirect branch leaves the graph the structuring knows.
    std::vector<size_t> successors;
    for (size_t b = 0; b < blocks.size(); ++b) {
        if (blocks[b].exit.kind == Exit::Kind::Indirect && blocks[b].exit.targets.empty()) {
            return Status::Error(
                StatusCode::UnsupportedFormat,
                "Shader block " + std::to_string(blocks[b].offset) +
                    " leaves through an unbounded indirect branch (s_setpc_b64): no call "
                    "site or constant address bounds the targets it can reach");
        }
        successors.clear();
        AppendSuccessors(blocks[b], successors);
        for (size_t s : successors) {
            if (s >= blocks.size()) {
                return Status::Error(StatusCode::ShaderError,
                                     "Shader block " + std::to_string(b) +
                                         " branches to a block the program does not have");
            }
        }
    }

    const std::vector<size_t> reachable_order = ReversePostorder(blocks);
    std::vector<size_t> index(blocks.size(), kNoBlock);
    for (size_t i = 0; i < reachable_order.size(); ++i) index[reachable_order[i]] = i;
    // Reverse postorder, with any block nothing reaches kept at the end so
    // that every block of the program has a place in the emission order.
    out_control_flow.order = reachable_order;
    for (size_t b = 0; b < blocks.size(); ++b) {
        if (index[b] == kNoBlock) out_control_flow.order.push_back(b);
    }

    const std::vector<std::vector<size_t>> preds = BuildPredecessors(blocks);

    // Immediate dominators: the Cooper/Harvey/Kennedy walk over the reverse
    // postorder, which settles in a pass or two on a shader's graph.
    std::vector<size_t>& dominator = out_control_flow.dominator;
    const size_t entry = reachable_order.empty() ? kNoBlock : reachable_order[0];
    if (entry == kNoBlock) return Status::Ok();
    dominator[entry] = entry;
    auto intersect = [&](size_t a, size_t b) {
        while (a != b) {
            while (a != kNoBlock && index[a] > index[b]) a = dominator[a];
            while (b != kNoBlock && index[b] > index[a]) b = dominator[b];
            if (a == kNoBlock || b == kNoBlock) return kNoBlock;
        }
        return a;
    };
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t b : reachable_order) {
            if (b == entry) continue;
            size_t candidate = kNoBlock;
            for (size_t p : preds[b]) {
                // An unreachable predecessor carries no path, and a
                // predecessor whose own dominator is not settled yet cannot
                // take part in the intersection.
                if (index[p] == kNoBlock || dominator[p] == kNoBlock) continue;
                candidate = (candidate == kNoBlock) ? p : intersect(candidate, p);
            }
            if (candidate != kNoBlock && dominator[b] != candidate) {
                dominator[b] = candidate;
                changed = true;
            }
        }
    }

    // Reducibility, by Tarjan's characterisation: every strongly connected
    // component of a reducible flow graph has exactly one entry - one block
    // that the program's entry, or a block outside the component, jumps into.
    // A component with two entries is a loop reached two ways, which the
    // dominance-based natural loops below cannot describe faithfully.
    std::vector<size_t> scc_of(blocks.size(), kNoBlock);
    size_t scc_count = 0;
    {
        std::vector<size_t> number(blocks.size(), kNoBlock);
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
            if (number[root] != kNoBlock) continue;
            number[root] = low[root] = next_number++;
            component_stack.push_back(root);
            on_stack[root] = 1;
            frames.push_back({root, 0});
            while (!frames.empty()) {
                const size_t block = frames.back().block;
                succ.clear();
                AppendSuccessors(blocks[block], succ);
                if (frames.back().next_successor < succ.size()) {
                    const size_t next = succ[frames.back().next_successor++];
                    if (number[next] == kNoBlock) {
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
                    for (;;) {
                        const size_t member = component_stack.back();
                        component_stack.pop_back();
                        on_stack[member] = 0;
                        scc_of[member] = scc_count;
                        if (member == block) break;
                    }
                    ++scc_count;
                }
                frames.pop_back();
                if (!frames.empty()) {
                    low[frames.back().block] = std::min(low[frames.back().block], low[block]);
                }
            }
        }
    }
    // A component that more than one block enters is a loop reached more than
    // one way.  The IR builder has already duplicated such a cycle once per
    // entry (`IrProgram::irreducible_splits`), so a graph that still answers
    // here is one whose duplication hit the cap: it is structured through its
    // dominant entry and marked, and the extra entries are named, rather than
    // refused (stage F25).
    std::vector<uint8_t> multi_entry_scc(scc_count, 0);
    std::vector<size_t> component_entry(scc_count, kNoBlock);
    {
        std::vector<size_t> entries(scc_count, 0);
        for (size_t b = 0; b < blocks.size(); ++b) {
            bool is_entry = (b == entry);
            for (size_t p : preds[b]) {
                if (scc_of[p] != scc_of[b]) is_entry = true;
            }
            if (!is_entry) continue;
            const size_t component = scc_of[b];
            ++entries[component];
            if (component_entry[component] == kNoBlock) component_entry[component] = b;
        }
        for (size_t c = 0; c < scc_count; ++c) {
            if (entries[c] > 1u) multi_entry_scc[c] = 1;
        }
    }

    // Natural loops: one body per header, covering every latch that returns to
    // it.  The body is everything the latches reach over predecessors without
    // passing the header.
    std::vector<size_t> headers;
    std::vector<std::vector<size_t>> header_latches;
    for (size_t b : reachable_order) {
        std::vector<size_t> succ;
        AppendSuccessors(blocks[b], succ);
        std::sort(succ.begin(), succ.end());
        succ.erase(std::unique(succ.begin(), succ.end()), succ.end());
        for (size_t s : succ) {
            if (s != b && !Dominates(dominator, s, b)) continue;  // a forward edge, not a back edge
            auto it = std::find(headers.begin(), headers.end(), s);
            if (it == headers.end()) {
                headers.push_back(s);
                header_latches.push_back({b});
            } else {
                header_latches[static_cast<size_t>(it - headers.begin())].push_back(b);
            }
        }
    }

    std::vector<bool> in_body(blocks.size(), false);
    for (size_t h = 0; h < headers.size(); ++h) {
        LoopRegion loop;
        loop.header = headers[h];
        loop.latches = header_latches[h];
        std::sort(loop.latches.begin(), loop.latches.end());

        in_body.assign(blocks.size(), false);
        in_body[loop.header] = true;
        loop.blocks.push_back(loop.header);
        std::vector<size_t> work = loop.latches;
        while (!work.empty()) {
            const size_t block = work.back();
            work.pop_back();
            if (in_body[block]) continue;
            in_body[block] = true;
            loop.blocks.push_back(block);
            for (size_t p : preds[block]) {
                if (!in_body[p]) work.push_back(p);
            }
        }
        std::sort(loop.blocks.begin(), loop.blocks.end());

        for (size_t block : loop.blocks) {
            std::vector<size_t> succ;
            AppendSuccessors(blocks[block], succ);
            for (size_t s : succ) {
                if (in_body[s]) continue;
                if (std::find(loop.exits.begin(), loop.exits.end(), block) == loop.exits.end()) {
                    loop.exits.push_back(block);
                }
            }
        }
        std::sort(loop.exits.begin(), loop.exits.end());

        std::vector<size_t> outside;
        for (size_t p : preds[loop.header]) {
            if (!in_body[p]) outside.push_back(p);
        }
        if (outside.size() == 1u) loop.preheader = outside[0];

        // A body a block outside it reaches without passing the header is a
        // cycle with more than one entry: the loop is named for its dominant
        // entry and the other ways in are listed (stage F25).
        if (multi_entry_scc[scc_of[loop.header]] != 0) {
            loop.irreducible = true;
            for (size_t block : loop.blocks) {
                for (size_t p : preds[block]) {
                    if (in_body[p]) continue;
                    if (p == loop.preheader) continue;
                    if (std::find(loop.extra_entries.begin(), loop.extra_entries.end(), p) !=
                        loop.extra_entries.end()) {
                        continue;
                    }
                    loop.extra_entries.push_back(p);
                }
            }
            std::sort(loop.extra_entries.begin(), loop.extra_entries.end());
        }

        out_control_flow.loops.push_back(std::move(loop));
    }

    for (const auto& loop : out_control_flow.loops) {
        if (loop.irreducible) ++out_control_flow.irreducible_loops;
    }

    // The loops by header, the way the emission order meets them.
    std::sort(out_control_flow.loops.begin(), out_control_flow.loops.end(),
              [&](const LoopRegion& a, const LoopRegion& b) {
                  return index[a.header] < index[b.header];
              });

    // Nesting: a loop's parent is the smallest loop that holds its header.
    // Visiting the loops body-largest first fills in every parent's depth
    // before its children need it.
    std::vector<size_t> by_size(out_control_flow.loops.size());
    std::iota(by_size.begin(), by_size.end(), 0u);
    std::stable_sort(by_size.begin(), by_size.end(), [&](size_t a, size_t b) {
        return out_control_flow.loops[a].blocks.size() > out_control_flow.loops[b].blocks.size();
    });
    for (size_t i : by_size) {
        LoopRegion& loop = out_control_flow.loops[i];
        size_t parent = kNoBlock;
        size_t parent_size = 0;
        for (size_t j = 0; j < out_control_flow.loops.size(); ++j) {
            if (j == i) continue;
            const LoopRegion& candidate = out_control_flow.loops[j];
            if (!candidate.Contains(loop.header)) continue;
            if (parent != kNoBlock && candidate.blocks.size() >= parent_size) continue;
            parent = j;
            parent_size = candidate.blocks.size();
        }
        loop.parent = parent;
        loop.depth = (parent == kNoBlock) ? 1u : out_control_flow.loops[parent].depth + 1u;
    }

    for (size_t b = 0; b < blocks.size(); ++b) {
        size_t depth = 0;
        for (const auto& loop : out_control_flow.loops) {
            if (loop.Contains(b)) ++depth;
        }
        out_control_flow.depth[b] = depth;
    }
    return Status::Ok();
}

namespace {

const char* InstName(const IrInst& inst) {
    return inst.machine.name != nullptr ? inst.machine.name : "";
}

/// The value a scalar register reads at `inst`, or kNoValue when the
/// instruction does not name it.
Value ReadScalarOperand(const IrInst& inst, Reg reg) {
    for (const auto& [r, value] : inst.reads) {
        if (r == reg) return value;
    }
    return kNoValue;
}

enum class Order { Gt, Ge, Lt, Le };

Order Reverse(Order order) {
    switch (order) {
        case Order::Gt: return Order::Lt;
        case Order::Ge: return Order::Le;
        case Order::Lt: return Order::Gt;
        case Order::Le: return Order::Ge;
    }
    return Order::Gt;
}

bool Holds(Order order, bool is_signed, uint32_t a, uint32_t b) {
    if (is_signed) {
        const int32_t sa = static_cast<int32_t>(a);
        const int32_t sb = static_cast<int32_t>(b);
        switch (order) {
            case Order::Gt: return sa > sb;
            case Order::Ge: return sa >= sb;
            case Order::Lt: return sa < sb;
            case Order::Le: return sa <= sb;
        }
        return false;
    }
    switch (order) {
        case Order::Gt: return a > b;
        case Order::Ge: return a >= b;
        case Order::Lt: return a < b;
        case Order::Le: return a <= b;
    }
    return false;
}

/// An ordering 32-bit scalar compare: its relation of the first source to the
/// second and whether it is signed.
bool ParseCompare(std::string_view name, Order& order, bool& is_signed) {
    constexpr std::string_view kPrefix = "s_cmp_";
    if (name.size() <= kPrefix.size() || name.substr(0, kPrefix.size()) != kPrefix) {
        return false;
    }
    const std::string_view rest = name.substr(kPrefix.size());
    const size_t split = rest.find('_');
    if (split == std::string_view::npos) return false;
    const std::string_view relation = rest.substr(0, split);
    const std::string_view type = rest.substr(split + 1u);
    if (type == "i32") {
        is_signed = true;
    } else if (type == "u32") {
        is_signed = false;
    } else {
        return false;
    }
    if (relation == "gt") {
        order = Order::Gt;
    } else if (relation == "ge") {
        order = Order::Ge;
    } else if (relation == "lt") {
        order = Order::Lt;
    } else if (relation == "le") {
        order = Order::Le;
    } else {
        return false;
    }
    return true;
}

}  // namespace

LiteralCountedLookup::LiteralCountedLookup(const IrProgram& program)
    : program_(&program) {
    for (size_t b = 0; b < program.blocks.size(); ++b) {
        for (const IrInst& inst : program.blocks[b].insts) {
            for (const auto& [reg, value] : inst.writes) {
                (void)reg;
                if (value == kNoValue) continue;
                if (definitions_.find(value) != definitions_.end()) continue;
                definitions_.emplace(value, Definition{b, &inst});
            }
        }
    }
}

LiteralCountedLookup::~LiteralCountedLookup() = default;

bool LiteralCountedLookup::Qualifies(const LoopRegion& loop) const {
    const IrProgram& program = *program_;
    if (loop.latches.size() != 1u) return false;
    if (loop.header >= program.blocks.size()) return false;
    const size_t latch = loop.latches[0];
    if (latch >= program.blocks.size()) return false;
    if (loop.blocks.empty()) return false;
    const IrBlock& header = program.blocks[loop.header];
    auto in_loop = [&](size_t b) {
        return std::binary_search(loop.blocks.begin(), loop.blocks.end(), b);
    };

    // The constant a compare or increment operand states, either inline in the
    // instruction or through a scalar move that sits outside the loop.
    auto constant_operand = [&](const IrInst& inst, const Operand& op)
        -> std::optional<uint32_t> {
        if (const auto c = ConstantOperandValue(inst.machine, op)) return c;
        if (op.kind != Operand::Kind::Scalar) return std::nullopt;
        const Value v = ReadScalarOperand(inst, Reg::S(op.code));
        if (v == kNoValue) return std::nullopt;
        const auto it = definitions_.find(v);
        if (it == definitions_.end() || it->second.inst == nullptr) return std::nullopt;
        if (in_loop(it->second.block)) return std::nullopt;
        const IrInst& def = *it->second.inst;
        if (std::string_view(InstName(def)) != "s_mov_b32") return std::nullopt;
        const auto* sop = std::get_if<SopFields>(&def.fields);
        if (sop == nullptr || sop->src.empty()) return std::nullopt;
        return ConstantOperandValue(def.machine, sop->src[0]);
    };

    // The literal value an SSA value is, when a scalar move outside the loop
    // states it.
    auto constant_value = [&](Value v) -> std::optional<uint32_t> {
        if (v == kNoValue) return std::nullopt;
        const auto it = definitions_.find(v);
        if (it == definitions_.end() || it->second.inst == nullptr) return std::nullopt;
        if (in_loop(it->second.block)) return std::nullopt;
        const IrInst& def = *it->second.inst;
        const std::string_view name = InstName(def);
        const auto* sop = std::get_if<SopFields>(&def.fields);
        if (sop == nullptr) return std::nullopt;
        if (name == "s_movk_i32") {
            if (!sop->imm.has_value()) return std::nullopt;
            return static_cast<uint32_t>(
                static_cast<int32_t>(static_cast<int16_t>(*sop->imm)));
        }
        if (name != "s_mov_b32" || sop->src.empty()) return std::nullopt;
        if (const auto c = ConstantOperandValue(def.machine, sop->src[0])) return c;
        if (sop->src[0].kind != Operand::Kind::Scalar) return std::nullopt;
        const Value source = ReadScalarOperand(def, Reg::S(sop->src[0].code));
        if (source == kNoValue || source == v) return std::nullopt;
        const auto source_def = definitions_.find(source);
        if (source_def == definitions_.end() || source_def->second.inst == nullptr) {
            return std::nullopt;
        }
        if (in_loop(source_def->second.block)) return std::nullopt;
        const IrInst& first = *source_def->second.inst;
        if (std::string_view(InstName(first)) != "s_mov_b32") return std::nullopt;
        const auto* first_sop = std::get_if<SopFields>(&first.fields);
        if (first_sop == nullptr || first_sop->src.empty()) return std::nullopt;
        return ConstantOperandValue(first.machine, first_sop->src[0]);
    };

    for (const Phi& phi : header.phis) {
        if (phi.reg.kind != Reg::Kind::S) continue;
        if (phi.args.size() != header.preds.size()) continue;
        // The incoming value the latch hands the counter phi, and the literal
        // start every other edge supplies.
        Value latch_in = kNoValue;
        size_t latch_edges = 0;
        std::optional<uint32_t> start;
        bool literal_entry = true;
        for (size_t k = 0; k < phi.args.size(); ++k) {
            if (header.preds[k] == latch) {
                latch_in = phi.args[k];
                ++latch_edges;
                continue;
            }
            const auto c = constant_value(phi.args[k]);
            if (!c.has_value()) {
                literal_entry = false;
                break;
            }
            if (start.has_value() && *start != *c) {
                literal_entry = false;
                break;
            }
            start = *c;
        }
        if (!literal_entry || latch_edges != 1u || latch_in == kNoValue ||
            !start.has_value()) {
            continue;
        }
        if (phi.entry_arg != kNoValue) {
            const auto entry = constant_value(phi.entry_arg);
            if (!entry.has_value() || *entry != *start) continue;
        }

        // The latch must hand the phi the counter plus a nonzero constant, one
        // scalar add only (`s_sub_*` is not accepted).
        const auto inc_def = definitions_.find(latch_in);
        if (inc_def == definitions_.end() || inc_def->second.inst == nullptr) continue;
        if (inc_def->second.block != latch) continue;
        const IrInst& inc = *inc_def->second.inst;
        const std::string_view inc_name = InstName(inc);
        if (inc_name != "s_add_u32" && inc_name != "s_add_i32") continue;
        const auto* inc_sop = std::get_if<SopFields>(&inc.fields);
        if (inc_sop == nullptr || inc_sop->src.size() != 2u) continue;
        int counter_src = -1;
        std::optional<uint32_t> step;
        bool shaped = true;
        for (size_t k = 0; k < 2u; ++k) {
            const Operand& op = inc_sop->src[k];
            if (op.kind == Operand::Kind::Scalar && op.code == phi.reg.index &&
                ReadScalarOperand(inc, phi.reg) == phi.value) {
                if (counter_src != -1) {
                    shaped = false;
                    break;
                }
                counter_src = static_cast<int>(k);
            } else if (const auto c = constant_operand(inc, op)) {
                if (step.has_value()) {
                    shaped = false;
                    break;
                }
                step = *c;
            } else {
                shaped = false;
                break;
            }
        }
        if (!shaped || counter_src < 0 || !step.has_value() || *step == 0u) continue;
        const uint32_t step_value = *step;

        // The compare and the branch it drives sit in the header or the latch,
        // the blocks every pass executes, and the ordering compare must be
        // against a literal or loop-invariant bound.
        for (size_t b : loop.blocks) {
            if (b != loop.header && b != latch) continue;
            const IrBlock& blk = program.blocks[b];
            for (const IrInst& inst : blk.insts) {
                Order order{};
                bool is_signed = false;
                if (!ParseCompare(InstName(inst), order, is_signed)) continue;
                const auto* sop = std::get_if<SopFields>(&inst.fields);
                if (sop == nullptr || sop->src.size() < 2u) continue;
                int compare_counter = -1;
                bool reads_after_step = false;
                for (int k = 0; k < 2; ++k) {
                    const Operand& op = sop->src[static_cast<size_t>(k)];
                    if (op.kind != Operand::Kind::Scalar || op.code != phi.reg.index) {
                        continue;
                    }
                    const Value v = ReadScalarOperand(inst, phi.reg);
                    if (v == phi.value) {
                        compare_counter = k;
                        reads_after_step = false;
                    } else if (v == latch_in) {
                        compare_counter = k;
                        reads_after_step = true;
                    }
                }
                if (compare_counter < 0) continue;
                const auto bound =
                    constant_operand(inst, sop->src[static_cast<size_t>(1 - compare_counter)]);
                if (!bound.has_value()) continue;
                if (compare_counter == 1) order = Reverse(order);
                Value scc_value = kNoValue;
                for (const auto& [reg, value] : inst.writes) {
                    if (reg.kind == Reg::Kind::Scc) scc_value = value;
                }
                if (scc_value == kNoValue) continue;

                if (blk.exit.kind != Exit::Kind::Branch || blk.insts.empty()) continue;
                const IrInst& branch = blk.insts.back();
                Value tested = kNoValue;
                for (const auto& [reg, value] : branch.reads) {
                    if (reg.kind == Reg::Kind::Scc) tested = value;
                }
                if (tested != scc_value) continue;
                const std::string_view branch_name = InstName(branch);
                bool taken_when_true = false;
                if (branch_name == "s_cbranch_scc1") {
                    taken_when_true = true;
                } else if (branch_name == "s_cbranch_scc0") {
                    taken_when_true = false;
                } else {
                    continue;
                }
                const bool taken_inside = in_loop(blk.exit.taken);
                const bool not_taken_inside = in_loop(blk.exit.not_taken);
                if (taken_inside == not_taken_inside) continue;
                const bool stays_on_true =
                    taken_when_true ? taken_inside : not_taken_inside;

                // Follow the count from its literal start: the loop is
                // literal-counted only when the compare leaves it within the
                // pass bound.  A start on the far side of the bound, a step
                // pointing away, or a bound that needs a wrap to reach never
                // leaves in time and keeps the guard.
                uint32_t counter = *start;
                for (uint32_t pass = 0; pass < kMaxLiteralCountedPasses; ++pass) {
                    const uint32_t tested_value =
                        reads_after_step ? counter + step_value : counter;
                    const bool condition = Holds(order, is_signed, tested_value, *bound);
                    const bool stays = condition ? stays_on_true : !stays_on_true;
                    if (!stays) return true;
                    counter += step_value;
                }
            }
        }
    }
    return false;
}

bool LoopIsLiteralCounted(const IrProgram& program, const LoopRegion& loop) {
    return LiteralCountedLookup(program).Qualifies(loop);
}

}  // namespace blackwall::rdna2
