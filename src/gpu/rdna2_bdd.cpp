// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_bdd.h"

#include <algorithm>

namespace blackwall::rdna2 {

namespace {

// A terminal names no variable, so it takes no part in a split and never
// contributes to a support set.
bool IsTerminal(int32_t node) {
    return node == BddTable::kFalse || node == BddTable::kTrue;
}

}  // namespace

int32_t BddTable::Variable(uint32_t variable) {
    if (std::find(variables_.begin(), variables_.end(), variable) == variables_.end()) {
        variables_.push_back(variable);
        std::sort(variables_.begin(), variables_.end());
    }
    return MakeNode(variable, kFalse, kTrue);
}

int32_t BddTable::MakeNode(uint32_t variable, int32_t low, int32_t high) {
    // The reduction rule: a node whose two children are the same function tests
    // nothing, so it is that function.
    if (low == high) return low;
    const std::array<int32_t, 3> key{static_cast<int32_t>(variable), low, high};
    const auto it = unique_.find(key);
    if (it != unique_.end()) return it->second;
    const int32_t node = static_cast<int32_t>(nodes_.size());
    nodes_.push_back(Node{variable, low, high});
    unique_.emplace(key, node);
    return node;
}

int32_t BddTable::Apply(BddOp op, int32_t a, int32_t b) {
    // The rules that need no recursion, kept before the table is looked at.
    if (op == BddOp::kAnd) {
        if (a == b) return a;
        if (a == kFalse || b == kFalse) return kFalse;
        if (a == kTrue) return b;
        if (b == kTrue) return a;
    } else if (op == BddOp::kOr) {
        if (a == b) return a;
        if (a == kTrue || b == kTrue) return kTrue;
        if (a == kFalse) return b;
        if (b == kFalse) return a;
    } else {
        if (a == kFalse) return b;
        if (b == kFalse) return a;
        if (a == b) return kFalse;
        if (a == kTrue) return Not(b);
        if (b == kTrue) return Not(a);
    }
    const std::array<int32_t, 3> key{static_cast<int32_t>(op), a, b};
    const auto cached = apply_cache_.find(key);
    if (cached != apply_cache_.end()) return cached->second;

    // Split on the lowest variable the two functions test, in the table's own
    // order: that is what keeps the result ordered.
    const uint32_t var_a = IsTerminal(a) ? 0xFFFFFFFFu : VariableOf(a);
    const uint32_t var_b = IsTerminal(b) ? 0xFFFFFFFFu : VariableOf(b);
    const uint32_t variable = std::min(var_a, var_b);
    const int32_t low_a = (var_a == variable) ? LowOf(a) : a;
    const int32_t high_a = (var_a == variable) ? HighOf(a) : a;
    const int32_t low_b = (var_b == variable) ? LowOf(b) : b;
    const int32_t high_b = (var_b == variable) ? HighOf(b) : b;
    const int32_t low = Apply(op, low_a, low_b);
    const int32_t high = Apply(op, high_a, high_b);
    const int32_t result = MakeNode(variable, low, high);
    apply_cache_.emplace(key, result);
    // The two commutative operations answer the mirrored pair the same way, and
    // the cache says so, which halves the pairs a structurisation computes.
    if (op != BddOp::kXor) {
        apply_cache_.emplace(std::array<int32_t, 3>{static_cast<int32_t>(op), b, a}, result);
    }
    return result;
}

int32_t BddTable::Not(int32_t node) {
    // The complement, walked over the table rather than asked of `Apply`: every
    // node's function is its two children's, so the complement is the node over
    // the same variable with both children complemented.  The terminal is the
    // one answer the walk does not rebuild.
    if (node == kFalse) return kTrue;
    if (node == kTrue) return kFalse;
    const auto cached = not_cache_.find(node);
    if (cached != not_cache_.end()) return cached->second;
    const int32_t result = MakeNode(VariableOf(node), Not(LowOf(node)), Not(HighOf(node)));
    not_cache_.emplace(node, result);
    return result;
}

std::vector<uint32_t> BddTable::Support(int32_t node) const {
    std::vector<uint32_t> out;
    std::vector<int32_t> work{node};
    std::vector<int32_t> seen;
    while (!work.empty()) {
        const int32_t n = work.back();
        work.pop_back();
        if (IsTerminal(n)) continue;
        if (std::find(seen.begin(), seen.end(), n) != seen.end()) continue;
        seen.push_back(n);
        const uint32_t variable = VariableOf(n);
        if (std::find(out.begin(), out.end(), variable) == out.end()) out.push_back(variable);
        work.push_back(LowOf(n));
        work.push_back(HighOf(n));
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool BddTable::DependsOn(int32_t node, uint32_t variable) const {
    std::vector<int32_t> work{node};
    std::vector<int32_t> seen;
    while (!work.empty()) {
        const int32_t n = work.back();
        work.pop_back();
        if (IsTerminal(n)) continue;
        if (std::find(seen.begin(), seen.end(), n) != seen.end()) continue;
        seen.push_back(n);
        const uint32_t v = VariableOf(n);
        if (v == variable) return true;
        // Variables are ordered, so a node testing a variable above `variable`
        // has none below it.
        if (v > variable) continue;
        work.push_back(LowOf(n));
        work.push_back(HighOf(n));
    }
    return false;
}

int32_t BddTable::Restrict(int32_t node, uint32_t variable, bool value) {
    if (IsTerminal(node)) return node;
    const uint32_t v = VariableOf(node);
    if (v == variable) return value ? HighOf(node) : LowOf(node);
    // Ordered: every variable below this node is above `variable`, so the
    // function does not depend on it.
    if (v > variable) return node;
    const int32_t low = Restrict(LowOf(node), variable, value);
    const int32_t high = Restrict(HighOf(node), variable, value);
    return MakeNode(v, low, high);
}

size_t BddTable::SharedSize(int32_t node) const {
    std::vector<int32_t> work{node};
    std::vector<int32_t> seen;
    while (!work.empty()) {
        const int32_t n = work.back();
        work.pop_back();
        if (IsTerminal(n)) continue;
        if (std::find(seen.begin(), seen.end(), n) != seen.end()) continue;
        seen.push_back(n);
        work.push_back(LowOf(n));
        work.push_back(HighOf(n));
    }
    return seen.size();
}

}  // namespace blackwall::rdna2
