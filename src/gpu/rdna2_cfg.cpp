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
    // component of a reducible flow graph has exactly one entry — one block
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
/// second, whether it is signed, and whether it is the `s_cmpk_` form whose
/// bound is the instruction's immediate.
struct CompareForm {
    Order order = Order::Gt;
    bool is_signed = false;
    bool immediate = false;
};

bool ParseCompare(std::string_view name, CompareForm& out) {
    constexpr std::string_view kPrefix = "s_cmp_";
    constexpr std::string_view kImmediatePrefix = "s_cmpk_";
    std::string_view rest;
    if (name.size() > kImmediatePrefix.size() &&
        name.substr(0, kImmediatePrefix.size()) == kImmediatePrefix) {
        out.immediate = true;
        rest = name.substr(kImmediatePrefix.size());
    } else if (name.size() > kPrefix.size() &&
               name.substr(0, kPrefix.size()) == kPrefix) {
        out.immediate = false;
        rest = name.substr(kPrefix.size());
    } else {
        return false;
    }
    const size_t split = rest.find('_');
    if (split == std::string_view::npos) return false;
    const std::string_view relation = rest.substr(0, split);
    const std::string_view type = rest.substr(split + 1u);
    if (type == "i32") {
        out.is_signed = true;
    } else if (type == "u32") {
        out.is_signed = false;
    } else {
        return false;
    }
    if (relation == "gt") {
        out.order = Order::Gt;
    } else if (relation == "ge") {
        out.order = Order::Ge;
    } else if (relation == "lt") {
        out.order = Order::Lt;
    } else if (relation == "le") {
        out.order = Order::Le;
    } else {
        return false;
    }
    return true;
}

/// What a lane-mask evaluator knows about one 32-bit half of a scalar word.
enum class MaskWord { Zero, AllOnes, Unknown };

MaskWord ClassifyWord(uint32_t value) {
    if (value == 0u) return MaskWord::Zero;
    if (value == 0xFFFFFFFFu) return MaskWord::AllOnes;
    return MaskWord::Unknown;
}

constexpr int kMaxMaskDepth = 32;

/// Abstract evaluation of the scalar words and the SCC a lane-mask test reads,
/// with one compare's SCC pinned to an outcome: what it proves is zero or all
/// ones under that outcome answers whether the loop's mask can empty and the
/// test leave the loop.  Only the value-moving, selecting, mask-combining and
/// arithmetic-mask forms are followed; anything else stays unknown.
class MaskEvaluator {
public:
    using Definitions = std::unordered_map<Value, LiteralCountedLookup::Definition>;

    MaskEvaluator(const IrProgram& program, const Definitions& definitions,
                  const LoopRegion& loop, Value compare_scc, bool compare_stop)
        : program_(program), definitions_(definitions), loop_(loop),
          compare_scc_(compare_scc), compare_stop_(compare_stop) {}

    /// Whether the EXEC the branch reads is provably zero: both halves on a
    /// wave64 program, the low half alone on wave32.
    bool ExecIsZero(const IrInst& branch, int depth) const {
        bool saw_low = false;
        bool saw_high = false;
        for (const auto& [reg, value] : branch.reads) {
            if (reg.kind != Reg::Kind::S) continue;
            if (reg.index == kOperandExec) {
                saw_low = true;
                if (EvalWord(value, depth) != MaskWord::Zero) return false;
            } else if (reg.index == kOperandExec + 1u) {
                saw_high = true;
                if (EvalWord(value, depth) != MaskWord::Zero) return false;
            }
        }
        return saw_low && (!program_.wave64 || saw_high);
    }

    /// What an SCC value provably is under the pinned compare outcome.
    std::optional<bool> SccOf(Value value, int depth) const {
        if (value == kNoValue) return std::nullopt;
        if (value == compare_scc_) return compare_stop_;
        if (depth >= kMaxMaskDepth) return std::nullopt;
        const auto it = definitions_.find(value);
        if (it == definitions_.end() || it->second.inst == nullptr) return std::nullopt;
        const IrInst& inst = *it->second.inst;
        bool scc_write = false;
        for (const auto& [reg, written] : inst.writes) {
            if (reg.kind == Reg::Kind::Scc && written == value) {
                scc_write = true;
                break;
            }
        }
        if (!scc_write) return std::nullopt;
        const auto* sop = std::get_if<SopFields>(&inst.fields);
        if (sop == nullptr) return std::nullopt;
        const std::string_view name = InstName(inst);
        if (name == "s_and_b32" || name == "s_and_b64" || name == "s_andn2_b32" ||
            name == "s_andn2_b64" || name == "s_or_b32" || name == "s_or_b64") {
            const int halves = name.size() >= 3u && name.substr(name.size() - 3u) == "b64"
                                   ? 2 : 1;
            bool all_zero = true;
            bool any_ones = false;
            for (int h = 0; h < halves; ++h) {
                const MaskWord word = InstHalf(inst, *sop, static_cast<uint8_t>(h), depth + 1);
                if (word != MaskWord::Zero) all_zero = false;
                if (word == MaskWord::AllOnes) any_ones = true;
            }
            if (all_zero) return false;
            if (any_ones) return true;
            return std::nullopt;
        }
        if (name == "s_addc_u32" || name == "s_subb_u32") {
            if (sop->src.size() < 2u) return std::nullopt;
            const auto low = ConstantWord(inst, sop->src[0]);
            const auto high = ConstantWord(inst, sop->src[1]);
            if (!low.has_value() || !high.has_value()) return std::nullopt;
            const auto carry_in = SccOf(ReadScalarOperand(inst, Reg::Scc()), depth + 1);
            if (!carry_in.has_value()) return std::nullopt;
            const uint64_t carry = carry_in.value() ? 1ull : 0ull;
            if (name == "s_addc_u32") {
                const uint64_t sum = static_cast<uint64_t>(*low) +
                                     static_cast<uint64_t>(*high) + carry;
                return (sum >> 32) != 0ull;
            }
            const uint64_t subtrahend = static_cast<uint64_t>(*high) + carry;
            return static_cast<uint64_t>(*low) < subtrahend;
        }
        return std::nullopt;
    }

private:
    bool InLoop(size_t block) const {
        return std::binary_search(loop_.blocks.begin(), loop_.blocks.end(), block);
    }

    /// The constant a compare or mask source names, either inline or through a
    /// scalar move outside the loop.
    std::optional<uint32_t> ConstantWord(const IrInst& inst, const Operand& op) const {
        if (const auto c = ConstantOperandValue(inst.machine, op)) return c;
        if (op.kind != Operand::Kind::Scalar) return std::nullopt;
        const Value v = ReadScalarOperand(inst, Reg::S(op.code));
        if (v == kNoValue) return std::nullopt;
        const auto it = definitions_.find(v);
        if (it == definitions_.end() || it->second.inst == nullptr) return std::nullopt;
        if (InLoop(it->second.block)) return std::nullopt;
        const IrInst& def = *it->second.inst;
        if (std::string_view(InstName(def)) != "s_mov_b32") return std::nullopt;
        const auto* sop = std::get_if<SopFields>(&def.fields);
        if (sop == nullptr || sop->src.empty()) return std::nullopt;
        return ConstantOperandValue(def.machine, sop->src[0]);
    }

    /// The SSA value the operand's half reads, when it names a scalar register
    /// (EXEC and VCC included).
    Value OperandHalfValue(const IrInst& inst, const Operand& op, uint8_t half) const {
        if (op.kind == Operand::Kind::Scalar) {
            if (op.code == kOperandNull) return kNoValue;
            return ReadScalarOperand(inst, Reg::S(static_cast<uint8_t>(op.code + half)));
        }
        if (op.kind == Operand::Kind::Const) {
            if (op.code == 252u) {
                return ReadScalarOperand(inst, Reg::S(static_cast<uint8_t>(kOperandExec + half)));
            }
            if (op.code == 251u) {
                return ReadScalarOperand(inst, Reg::S(static_cast<uint8_t>(kOperandVcc + half)));
            }
        }
        return kNoValue;
    }

    /// Whether `value` is a half of the scalar word `inst` writes, and which.
    bool WrittenHalf(const IrInst& inst, const SopFields& sop, Value value,
                     uint8_t& out_half) const {
        for (const auto& [reg, written] : inst.writes) {
            if (written != value) continue;
            if (reg.kind != Reg::Kind::S) return false;
            out_half = 0;
            if (sop.dst.has_value() && sop.dst->kind == Operand::Kind::Scalar &&
                reg.index >= sop.dst->code &&
                reg.index < sop.dst->code + sop.dst->dwords) {
                out_half = static_cast<uint8_t>(reg.index - sop.dst->code);
            } else if (reg.index == kOperandExec || reg.index == kOperandExec + 1u) {
                out_half = static_cast<uint8_t>(reg.index - kOperandExec);
            }
            return true;
        }
        return false;
    }

    MaskWord EvalWord(Value value, int depth) const {
        if (value == kNoValue || depth >= kMaxMaskDepth) return MaskWord::Unknown;
        const auto it = definitions_.find(value);
        if (it == definitions_.end() || it->second.inst == nullptr) return MaskWord::Unknown;
        const IrInst& inst = *it->second.inst;
        const auto* sop = std::get_if<SopFields>(&inst.fields);
        if (sop == nullptr) return MaskWord::Unknown;
        uint8_t half = 0;
        if (!WrittenHalf(inst, *sop, value, half)) return MaskWord::Unknown;
        return InstHalf(inst, *sop, half, depth + 1);
    }

    MaskWord OperandHalf(const IrInst& inst, const Operand& op, uint8_t half,
                         int depth) const {
        if (op.kind == Operand::Kind::Literal) {
            // A literal is zero-extended into the high half of a 64-bit word.
            return half == 0u ? ClassifyWord(op.literal) : MaskWord::Zero;
        }
        if (op.kind == Operand::Kind::Const) {
            if (const auto c = ConstantOperandValue(inst.machine, op)) {
                // An inline integer is sign-extended into the high half.
                const uint32_t word = half == 0u
                                          ? *c
                                          : static_cast<uint32_t>(
                                                static_cast<int32_t>(*c) >> 31);
                return ClassifyWord(word);
            }
            if (op.code == kOperandNull) return MaskWord::Zero;
            const Value v = OperandHalfValue(inst, op, half);
            if (v == kNoValue) return MaskWord::Unknown;
            return EvalWord(v, depth + 1);
        }
        if (op.kind == Operand::Kind::Scalar) {
            if (op.code == kOperandNull) return MaskWord::Zero;
            const Value v = OperandHalfValue(inst, op, half);
            if (v == kNoValue) return MaskWord::Unknown;
            return EvalWord(v, depth + 1);
        }
        return MaskWord::Unknown;
    }

    MaskWord InstHalf(const IrInst& inst, const SopFields& sop, uint8_t half,
                      int depth) const {
        if (depth >= kMaxMaskDepth) return MaskWord::Unknown;
        const std::string_view name = InstName(inst);
        auto op_word = [&](const Operand& op) {
            return OperandHalf(inst, op, half, depth + 1);
        };
        if ((name == "s_mov_b32" || name == "s_mov_b64") && !sop.src.empty()) {
            return op_word(sop.src[0]);
        }
        if ((name == "s_cselect_b32" || name == "s_cselect_b64") && sop.src.size() >= 2u) {
            const auto cond = SccOf(ReadScalarOperand(inst, Reg::Scc()), depth + 1);
            if (!cond.has_value()) return MaskWord::Unknown;
            return op_word(cond.value() ? sop.src[0] : sop.src[1]);
        }
        if ((name == "s_or_b32" || name == "s_or_b64") && sop.src.size() >= 2u) {
            const MaskWord a = op_word(sop.src[0]);
            const MaskWord b = op_word(sop.src[1]);
            if (a == MaskWord::AllOnes || b == MaskWord::AllOnes) return MaskWord::AllOnes;
            if (a == MaskWord::Zero) return b;
            if (b == MaskWord::Zero) return a;
            return MaskWord::Unknown;
        }
        if ((name == "s_and_b32" || name == "s_and_b64") && sop.src.size() >= 2u) {
            const MaskWord a = op_word(sop.src[0]);
            const MaskWord b = op_word(sop.src[1]);
            if (a == MaskWord::Zero || b == MaskWord::Zero) return MaskWord::Zero;
            if (a == MaskWord::AllOnes && b == MaskWord::AllOnes) return MaskWord::AllOnes;
            return MaskWord::Unknown;
        }
        if ((name == "s_andn2_b32" || name == "s_andn2_b64") && sop.src.size() >= 2u) {
            const MaskWord a = op_word(sop.src[0]);
            const MaskWord b = op_word(sop.src[1]);
            if (a == MaskWord::Zero || b == MaskWord::AllOnes) return MaskWord::Zero;
            return MaskWord::Unknown;
        }
        if ((name == "s_addc_u32" || name == "s_subb_u32") && sop.src.size() >= 2u) {
            const auto low = ConstantWord(inst, sop.src[0]);
            const auto high = ConstantWord(inst, sop.src[1]);
            if (!low.has_value() || !high.has_value()) return MaskWord::Unknown;
            const auto cond = SccOf(ReadScalarOperand(inst, Reg::Scc()), depth + 1);
            auto result_for = [&](bool carry) -> uint32_t {
                return name == "s_addc_u32" ? *low + *high + (carry ? 1u : 0u)
                                             : *low - *high - (carry ? 1u : 0u);
            };
            if (!cond.has_value()) {
                const MaskWord a = ClassifyWord(result_for(false));
                const MaskWord b = ClassifyWord(result_for(true));
                return a == b ? a : MaskWord::Unknown;
            }
            return ClassifyWord(result_for(cond.value()));
        }
        return MaskWord::Unknown;
    }

    const IrProgram& program_;
    const Definitions& definitions_;
    const LoopRegion& loop_;
    Value compare_scc_ = kNoValue;
    bool compare_stop_ = false;
};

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
        const auto* inc_sop = std::get_if<SopFields>(&inc.fields);
        if (inc_sop == nullptr) continue;
        std::optional<uint32_t> step;
        if (inc_name == "s_addk_i32") {
            // `s_addk_i32 sdst, imm`: the counter is the destination it also
            // reads, advanced by the sign-extended 16-bit immediate.
            if (!inc_sop->dst.has_value() || inc_sop->dst->kind != Operand::Kind::Scalar ||
                inc_sop->dst->code != phi.reg.index || !inc_sop->imm.has_value() ||
                ReadScalarOperand(inc, phi.reg) != phi.value) {
                continue;
            }
            step = static_cast<uint32_t>(
                static_cast<int32_t>(static_cast<int16_t>(*inc_sop->imm)));
        } else {
            if (inc_name != "s_add_u32" && inc_name != "s_add_i32") continue;
            if (inc_sop->src.size() != 2u) continue;
            int counter_src = -1;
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
            if (!shaped || counter_src < 0) continue;
        }
        if (!step.has_value() || *step == 0u) continue;
        const uint32_t step_value = *step;

        // The compare and the branch it drives sit in the header or the latch,
        // the blocks every pass executes, and the ordering compare must be
        // against a literal or loop-invariant bound.  The branch reads that
        // compare either directly from SCC or through a lane-mask test that the
        // compare's SCC empties.
        for (size_t b : loop.blocks) {
            if (b != loop.header && b != latch) continue;
            const IrBlock& blk = program.blocks[b];
            if (blk.exit.kind != Exit::Kind::Branch || blk.insts.empty()) continue;
            const IrInst& branch = blk.insts.back();
            const std::string_view branch_name = InstName(branch);
            const bool direct_scc_branch =
                branch_name == "s_cbranch_scc0" || branch_name == "s_cbranch_scc1";
            const bool exec_branch =
                branch_name == "s_cbranch_execnz" || branch_name == "s_cbranch_execz";
            if (!direct_scc_branch && !exec_branch) continue;
            const bool taken_inside = in_loop(blk.exit.taken);
            const bool not_taken_inside = in_loop(blk.exit.not_taken);
            if (taken_inside == not_taken_inside) continue;
            Value tested_scc = kNoValue;
            for (const auto& [reg, value] : branch.reads) {
                if (reg.kind == Reg::Kind::Scc) tested_scc = value;
            }
            for (const IrInst& inst : blk.insts) {
                CompareForm form;
                if (!ParseCompare(InstName(inst), form)) continue;
                const auto* sop = std::get_if<SopFields>(&inst.fields);
                if (sop == nullptr) continue;
                Order order = form.order;
                bool reads_after_step = false;
                std::optional<uint32_t> bound;
                if (form.immediate) {
                    if (sop->src.size() < 1u || !sop->imm.has_value()) continue;
                    const Operand& op = sop->src[0];
                    if (op.kind != Operand::Kind::Scalar || op.code != phi.reg.index) continue;
                    const Value v = ReadScalarOperand(inst, phi.reg);
                    if (v == phi.value) {
                        reads_after_step = false;
                    } else if (v == latch_in) {
                        reads_after_step = true;
                    } else {
                        continue;
                    }
                    bound = form.is_signed
                                ? static_cast<uint32_t>(static_cast<int32_t>(
                                      static_cast<int16_t>(*sop->imm)))
                                : static_cast<uint32_t>(*sop->imm);
                } else {
                    if (sop->src.size() < 2u) continue;
                    int compare_counter = -1;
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
                    bound = constant_operand(
                        inst, sop->src[static_cast<size_t>(1 - compare_counter)]);
                    if (!bound.has_value()) continue;
                    if (compare_counter == 1) order = Reverse(order);
                }
                Value scc_value = kNoValue;
                for (const auto& [reg, value] : inst.writes) {
                    if (reg.kind == Reg::Kind::Scc) scc_value = value;
                }
                if (scc_value == kNoValue) continue;

                // Which outcome of the compare leaves the loop: the direct SCC
                // branch reads it as its own condition, a lane-mask branch
                // leaves when the mask the outcome builds empties EXEC.
                for (bool stop : {true, false}) {
                    MaskEvaluator eval(program, definitions_, loop, scc_value, stop);
                    bool forces_exit = false;
                    if (direct_scc_branch) {
                        if (tested_scc != kNoValue) {
                            const auto condition = eval.SccOf(tested_scc, 0);
                            if (condition.has_value()) {
                                const bool taken = branch_name == "s_cbranch_scc1"
                                                       ? condition.value()
                                                       : !condition.value();
                                const bool stays = taken ? taken_inside : not_taken_inside;
                                if (!stays) forces_exit = true;
                            }
                        }
                    } else if (eval.ExecIsZero(branch, 0)) {
                        const bool taken = branch_name == "s_cbranch_execz";
                        const bool stays = taken ? taken_inside : not_taken_inside;
                        if (!stays) forces_exit = true;
                    }
                    if (!forces_exit) continue;

                    // Follow the count from its literal start: the loop is
                    // literal-counted only when the compare reaches the value
                    // that leaves it within the pass bound.  A start on the far
                    // side of the bound, a step pointing away, or a bound that
                    // needs a wrap to reach never leaves in time and keeps the
                    // guard.
                    uint32_t counter = *start;
                    for (uint32_t pass = 0; pass < kMaxLiteralCountedPasses; ++pass) {
                        const uint32_t tested_value =
                            reads_after_step ? counter + step_value : counter;
                        if (Holds(order, form.is_signed, tested_value, *bound) == stop) {
                            return true;
                        }
                        counter += step_value;
                    }
                }
            }
        }
    }
    return false;
}

bool LoopIsLiteralCounted(const IrProgram& program, const LoopRegion& loop) {
    return LiteralCountedLookup(program).Qualifies(loop);
}

namespace {

/// An instruction whose effect must stay at one control-flow point (a barrier,
/// a cross-lane operation, memory or an export) is never copied into an arm.
bool MustStaySingle(std::string_view name) {
    if (name.empty()) return true;
    if (name == "s_barrier" || name == "s_endpgm" || name == "s_sethalt" ||
        name == "s_setkill" || name == "s_trap" || name == "s_wakeup" ||
        name == "s_setpc_b64" || name == "s_call_b64" || name == "s_swappc_b64" ||
        name == "s_rfe_b64") {
        return true;
    }
    static constexpr const char* kPrefixes[] = {
        "s_sendmsg", "exp", "ds_", "image_", "global_", "scratch_", "buffer_",
        "tbuffer_", "v_readlane", "v_writelane", "v_readfirstlane", "v_div_",
    };
    for (const char* prefix : kPrefixes) {
        if (name.rfind(prefix, 0) == 0) return true;
    }
    return false;
}

/// The unique successors of a block, in the order its exit names them.
std::vector<size_t> UniqueSuccessors(const IrBlock& block) {
    std::vector<size_t> successors;
    AppendSuccessors(block, successors);
    std::sort(successors.begin(), successors.end());
    successors.erase(std::unique(successors.begin(), successors.end()), successors.end());
    return successors;
}

/// The nearest post-dominator of `block` on the post-dominator sets `postdom`
/// describes, or kNoBlock when every path can go on forever.  The immediate
/// post-dominator `p` is the strict post-dominator whose own post-dominator
/// set is the block's set without the block itself, so it is the strict one
/// with the largest set.
size_t ImmediatePostDominator(const std::vector<std::vector<uint8_t>>& postdom, size_t block) {
    const size_t n = postdom.size();
    if (block >= n) return kNoBlock;
    size_t block_size = 0;
    for (uint8_t bit : postdom[block]) block_size += bit != 0 ? 1u : 0u;
    size_t best = kNoBlock;
    size_t best_size = 0;
    for (size_t p = 0; p < n; ++p) {
        if (p == block || postdom[block][p] == 0) continue;
        size_t size = 0;
        for (uint8_t bit : postdom[p]) size += bit != 0 ? 1u : 0u;
        if (size + 1u != block_size) continue;
        if (size > best_size || (size == best_size && (best == kNoBlock || p < best))) {
            best_size = size;
            best = p;
        }
    }
    return best;
}

/// The maximum SSA value the program holds, or kNoValue when it names none.
Value HighestValue(const IrProgram& program) {
    Value highest = kNoValue;
    auto note = [&](Value v) {
        if (v != kNoValue && (highest == kNoValue || v > highest)) highest = v;
    };
    for (const auto& [reg, value] : program.inputs) {
        (void)reg;
        note(value);
    }
    for (const IrBlock& block : program.blocks) {
        for (const Phi& phi : block.phis) {
            note(phi.value);
            note(phi.entry_arg);
            for (Value arg : phi.args) note(arg);
        }
        for (const IrInst& inst : block.insts) {
            for (const auto& [reg, value] : inst.reads) {
                (void)reg;
                note(value);
            }
            for (const auto& [reg, value] : inst.writes) {
                (void)reg;
                note(value);
            }
        }
    }
    return highest;
}

}  // namespace

size_t DuplicateSideEnteredLoopTails(IrProgram& program) {
    if (program.blocks.size() < 3u) return 0;
    ControlFlow flow;
    if (!AnalyzeControlFlow(program, flow).ok()) return 0;
    const size_t n = program.blocks.size();

    // Post-dominator sets over the current graph: p is in postdom[b] when every
    // path from b reaches p.
    std::vector<std::vector<uint8_t>> postdom(n, std::vector<uint8_t>(n, 1));
    std::vector<std::vector<size_t>> successors(n);
    for (size_t b = 0; b < n; ++b) successors[b] = UniqueSuccessors(program.blocks[b]);
    for (size_t b = 0; b < n; ++b) {
        if (!successors[b].empty()) continue;
        std::fill(postdom[b].begin(), postdom[b].end(), 0);
        postdom[b][b] = 1;
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t b = 0; b < n; ++b) {
            if (successors[b].empty()) continue;
            std::vector<uint8_t> next(n, 1);
            for (size_t s : successors[b]) {
                for (size_t p = 0; p < n; ++p) {
                    if (p != b) next[p] = next[p] & postdom[s][p];
                }
            }
            next[b] = 1;
            if (next != postdom[b]) {
                postdom[b] = std::move(next);
                changed = true;
            }
        }
    }

    size_t added = 0;
    // Candidates are decided on the graph as it stood before this pass, and a
    // block copied here is not a candidate of its own.
    const std::vector<size_t> candidate_order = flow.order;
    for (size_t branch_block : candidate_order) {
        if (branch_block >= program.blocks.size()) continue;
        const IrBlock& branch = program.blocks[branch_block];
        if (branch.exit.kind != Exit::Kind::Branch ||
            branch.exit.taken == branch.exit.not_taken) {
            continue;
        }
        const size_t s = ImmediatePostDominator(postdom, branch_block);
        if (s == kNoBlock || s == branch_block || s >= n) continue;

        // The tail is a join block inside a natural loop that also holds the
        // branch, is neither the header nor a latch, and is entered from the
        // side: one of its predecessors is not dominated by the branch.
        const LoopRegion* tail_loop = nullptr;
        for (const LoopRegion& loop : flow.loops) {
            if (loop.Contains(s) && loop.Contains(branch_block)) {
                tail_loop = &loop;
                break;
            }
        }
        if (tail_loop == nullptr) continue;
        if (s == tail_loop->header) continue;
        if (std::find(tail_loop->latches.begin(), tail_loop->latches.end(), s) !=
            tail_loop->latches.end()) {
            continue;
        }
        const IrBlock& tail = program.blocks[s];
        const std::vector<size_t> old_preds = tail.preds;
        if (old_preds.size() < 2u) continue;
        if (std::adjacent_find(old_preds.begin(), old_preds.end()) != old_preds.end()) {
            continue;
        }
        if (tail.exit.kind != Exit::Kind::Jump &&
            !(tail.exit.kind == Exit::Kind::Branch && tail.exit.taken != tail.exit.not_taken)) {
            continue;
        }
        bool phis_aligned = true;
        for (const Phi& phi : tail.phis) {
            if (phi.args.size() != old_preds.size()) phis_aligned = false;
        }
        if (!phis_aligned) continue;
        bool side_entered = false;
        bool preds_in_loop = true;
        for (size_t p : old_preds) {
            if (!tail_loop->Contains(p)) {
                preds_in_loop = false;
                break;
            }
            if (p != branch_block && !Dominates(flow.dominator, branch_block, p)) {
                side_entered = true;
            }
        }
        if (!preds_in_loop || !side_entered) continue;
        const std::vector<size_t> tail_successors = UniqueSuccessors(tail);
        bool successors_in_loop = true;
        for (size_t t : tail_successors) {
            if (t >= n || !tail_loop->Contains(t) ||
                std::find(old_preds.begin(), old_preds.end(), t) != old_preds.end()) {
                successors_in_loop = false;
                break;
            }
        }
        if (!successors_in_loop || tail_successors.empty()) continue;
        bool duplicable = true;
        for (const IrInst& inst : tail.insts) {
            if (MustStaySingle(InstName(inst))) {
                duplicable = false;
                break;
            }
        }
        if (!duplicable) continue;

        // A value the tail defines has to be used only inside it or by a
        // successor's phi on the tail's own edge; otherwise copying the tail
        // would split its definition.
        std::vector<Value> defined;
        for (const Phi& phi : tail.phis) defined.push_back(phi.value);
        for (const IrInst& inst : tail.insts) {
            for (const auto& [reg, value] : inst.writes) {
                (void)reg;
                if (value != kNoValue) defined.push_back(value);
            }
        }
        auto is_defined = [&](Value v) {
            return v != kNoValue && std::find(defined.begin(), defined.end(), v) != defined.end();
        };
        bool escapes = false;
        for (size_t u = 0; u < n && !escapes; ++u) {
            if (u == s) continue;
            const IrBlock& block = program.blocks[u];
            for (const IrInst& inst : block.insts) {
                for (const auto& [reg, value] : inst.reads) {
                    (void)reg;
                    if (is_defined(value)) {
                        escapes = true;
                        break;
                    }
                }
                if (escapes) break;
            }
            if (escapes) break;
            for (const Phi& phi : block.phis) {
                if (is_defined(phi.entry_arg)) {
                    escapes = true;
                    break;
                }
                for (size_t k = 0; k < phi.args.size(); ++k) {
                    if (!is_defined(phi.args[k])) continue;
                    const bool on_tail_edge =
                        k < block.preds.size() && block.preds[k] == s &&
                        std::find(tail_successors.begin(), tail_successors.end(), u) !=
                            tail_successors.end();
                    if (!on_tail_edge) {
                        escapes = true;
                        break;
                    }
                }
                if (escapes) break;
            }
        }
        if (escapes) continue;

        // Snapshot the tail and the successor phis before appending copies.
        const IrBlock original = tail;
        std::vector<std::vector<Value>> successor_old_args(tail_successors.size());
        for (size_t ti = 0; ti < tail_successors.size(); ++ti) {
            const IrBlock& target = program.blocks[tail_successors[ti]];
            successor_old_args[ti].resize(target.phis.size(), kNoValue);
            for (size_t pi = 0; pi < target.phis.size(); ++pi) {
                const Phi& phi = target.phis[pi];
                for (size_t k = 0; k < target.preds.size() && k < phi.args.size(); ++k) {
                    if (target.preds[k] == s) {
                        successor_old_args[ti][pi] = phi.args[k];
                        break;
                    }
                }
            }
        }

        const Value highest = HighestValue(program);
        Value next_value = highest == kNoValue ? 0u : highest + 1u;
        const size_t arms = old_preds.size();
        std::vector<size_t> arm_block(arms, s);
        std::vector<std::unordered_map<Value, Value>> arm_map(arms);

        // Arm 0 keeps the original block (rewritten to a single predecessor);
        // every later arm gets a fresh block.
        {
            IrBlock& kept = program.blocks[s];
            kept.preds.assign(1u, old_preds[0]);
            for (size_t pi = 0; pi < kept.phis.size(); ++pi) {
                const Value arg = pi < original.phis.size() && !original.phis[pi].args.empty()
                                      ? original.phis[pi].args[0]
                                      : kNoValue;
                kept.phis[pi].args.assign(1u, arg);
            }
        }
        for (size_t arm = 1; arm < arms; ++arm) {
            IrBlock copy;
            copy.offset = original.offset;
            copy.preds.assign(1u, old_preds[arm]);
            copy.exit = original.exit;
            for (size_t pi = 0; pi < original.phis.size(); ++pi) {
                const Phi& phi = original.phis[pi];
                const Value arg = arm < phi.args.size() ? phi.args[arm] : kNoValue;
                if (arg != kNoValue) arm_map[arm][phi.value] = arg;
            }
            for (const IrInst& inst : original.insts) {
                IrInst cloned = inst;
                for (auto& [reg, value] : cloned.reads) {
                    (void)reg;
                    const auto it = arm_map[arm].find(value);
                    if (it != arm_map[arm].end()) value = it->second;
                }
                for (auto& [reg, value] : cloned.writes) {
                    (void)reg;
                    if (value == kNoValue) continue;
                    const Value fresh = next_value++;
                    arm_map[arm][value] = fresh;
                    value = fresh;
                }
                copy.insts.push_back(std::move(cloned));
            }
            arm_block[arm] = program.blocks.size();
            program.blocks.push_back(std::move(copy));
        }

        // Each predecessor arm now carries its own edge to its own tail.
        for (size_t arm = 0; arm < arms; ++arm) {
            IrBlock& pred = program.blocks[old_preds[arm]];
            const size_t target = arm_block[arm];
            switch (pred.exit.kind) {
                case Exit::Kind::Jump:
                    if (pred.exit.taken == s) pred.exit.taken = target;
                    break;
                case Exit::Kind::Branch:
                    if (pred.exit.taken == s) pred.exit.taken = target;
                    if (pred.exit.not_taken == s) pred.exit.not_taken = target;
                    break;
                case Exit::Kind::Indirect:
                    for (size_t& t : pred.exit.targets) {
                        if (t == s) t = target;
                    }
                    break;
                case Exit::Kind::End:
                    break;
            }
        }

        // Successor phis gain one incoming edge per arm, carrying the value the
        // arm's copy gives the edge.
        for (size_t ti = 0; ti < tail_successors.size(); ++ti) {
            IrBlock& target = program.blocks[tail_successors[ti]];
            for (size_t arm = 1; arm < arms; ++arm) {
                target.preds.push_back(arm_block[arm]);
            }
            for (size_t pi = 0; pi < target.phis.size(); ++pi) {
                Phi& phi = target.phis[pi];
                const Value old_arg = successor_old_args[ti][pi];
                for (size_t arm = 1; arm < arms; ++arm) {
                    Value value = old_arg;
                    const auto it = arm_map[arm].find(old_arg);
                    if (it != arm_map[arm].end()) value = it->second;
                    phi.args.push_back(value);
                }
            }
        }
        added += arms - 1u;
    }
    return added;
}

}  // namespace blackwall::rdna2
