// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace blackwall::rdna2 {

// F45: a reduced ordered binary decision diagram, the canonical form stage F45
// proves lane-mask facts in.
//
// A console program's execution mask is a run-time value, but the *way* a
// compiler builds it is a boolean expression over a handful of decisions: one
// term per compare whose outcome narrows the mask, one term per mask the program
// copies or restores.  Two masks that describe the same set of lanes for every
// assignment of those terms are the same function, and a reduced ordered BDD
// answers that question by construction: every function has exactly one node in
// the table, so `Equivalent` is node identity, and a function that reduces to the
// `kTrue`/`kFalse` terminal is a mask that is provably always or never live.
//
// That is what makes a per-lane branch removable without a device: a
// `s_cbranch_execnz` over a mask whose function is the true terminal is taken by
// every lane of every wave, so the test the console wrote is not needed.
//
// The same table serves the lane sets the wave analysis reasons about (a mask
// built as the disjunction of lane variables) and the symbolic terms the mask
// structurisation reasons about (a mask built over compare terms), because the
// only thing a BDD needs from a variable is a stable order.
//
// The order is the variable number, ascending: the lowest variable number the
// function names sits at the root.  Variable 0 is therefore the root when a
// caller numbers its variables from zero upwards, and a caller that wants its
// newest decision at the root hands the newest term the lowest number (issue
// #945 does exactly that for the mask structurisation).  Nodes are immutable
// and interned, so a table only ever grows and the ids it hands out stay
// meaningful for the table's lifetime.
//
// The three operations a mask structurisation combines masks with: the ISA's
// `s_and`, `s_or` and `s_xor` families and the `_saveexec` forms that share
// their stems.
enum class BddOp : uint8_t {
    kAnd = 0,
    kOr = 1,
    kXor = 2,
};

// Issue #945: the caps a bounded build runs under.  A zero field is no cap, so
// a table with default limits is the unbounded table the mask structurisation
// used before the bounded build existed.
struct BddLimits {
    // The most distinct non-terminal nodes the table may hold.
    size_t max_nodes = 0;
    // The most `Apply` calls (recursive steps included) the build may take.
    size_t max_apply_steps = 0;
    // The most entries the `Apply` and `Not` caches together may hold.
    size_t max_cache_entries = 0;
};

class BddTable {
public:
    // The two terminals.  `kFalse` is 0, so a default-initialised id names a
    // function that is never true.
    static constexpr int32_t kFalse = 0;
    static constexpr int32_t kTrue = 1;
    // Issue #945: what a bounded operation answers once a cap is reached.  It is
    // neither terminal and never a node id, so nothing that reads a proof from
    // an overflowed table can mistake the stopped build for false or true.
    static constexpr int32_t kOverflow = -1;

    // The function that is `value` everywhere.
    static int32_t Constant(bool value) { return value ? kTrue : kFalse; }

    // The function that is true exactly while `variable` is true.
    int32_t Variable(uint32_t variable);

    // The function `a op b`, for `And`, `Or` and `Xor`.
    int32_t Apply(BddOp op, int32_t a, int32_t b);

    // The complement of `node`.
    int32_t Not(int32_t node);

    // Whether `node` is the same function as `other`: node identity, because
    // the table keeps one node per distinct function.
    static bool Equivalent(int32_t node, int32_t other) { return node == other; }

    // Whether `node` is one of the two terminals, and which.
    static bool IsConstant(int32_t node, bool& out_value) {
        if (node != kFalse && node != kTrue) return false;
        out_value = (node == kTrue);
        return true;
    }

    // The variables `node` actually depends on, ascending.  The size of this
    // list is the mask's dependency count: a mask that names only lanes 0-31 has
    // none above 31, which is what the wave32 lane analysis reads.
    std::vector<uint32_t> Support(int32_t node) const;

    // Whether `node` depends on `variable`.
    bool DependsOn(int32_t node, uint32_t variable) const;

    // `node` with `variable` fixed to `value`: the cofactor, which is a function
    // of the variables that are left.
    int32_t Restrict(int32_t node, uint32_t variable, bool value);

    // How many distinct functions the table holds, terminals excluded: the
    // compact size the mask structurisation reports.
    size_t NodeCount() const { return nodes_.size() - 2u; }

    // How many nodes `node` itself keeps alive, terminals excluded.  This is the
    // size of one function, which is what a caller comparing a mask's expression
    // with its canonical form cares about.
    size_t SharedSize(int32_t node) const;

    // Every variable the table was given, in one ascending list.
    const std::vector<uint32_t>& Variables() const { return variables_; }

    // Issue #945: run the table in bounded mode.  The caps apply from the next
    // operation on; a build that reaches one sets the overflow flag and stops,
    // answering `kOverflow` from the operation that hit it and from every later
    // call, so a bounded caller abandons the attempt and re-runs elsewhere
    // rather than reading a partial table as a proof.
    void SetLimits(const BddLimits& limits) { limits_ = limits; }
    BddLimits Limits() const { return limits_; }
    bool Overflowed() const { return overflowed_; }
    // How many `Apply` steps the table has taken, a cached or rule answer
    // included: the work a bounded build caps.
    size_t ApplySteps() const { return apply_steps_; }
    // How many entries `Apply` and `Not` together have cached.
    size_t CacheEntries() const { return cache_entries_; }

    // Issue #945: the value `node` takes when the variables get the values
    // `assignment` names.  A variable the map does not name is false.  This is
    // how a caller compares a function built under one variable numbering with
    // the same function built under another.
    bool Evaluate(int32_t node, const std::map<uint32_t, bool>& assignment) const;

private:
    struct Node {
        uint32_t variable = 0;
        int32_t low = kFalse;
        int32_t high = kFalse;
    };

    // The two terminals take the first two places, so a node id is an index.
    std::vector<Node> nodes_{{0xFFFFFFFFu, kFalse, kFalse}, {0xFFFFFFFFu, kFalse, kFalse}};
    // The variables the table has seen, so `Variable` is idempotent.
    std::vector<uint32_t> variables_;
    // `(variable, low, high) -> node`, the reduction that makes the table
    // canonical.
    std::map<std::array<int32_t, 3>, int32_t> unique_;
    // `(op, a, b) -> node` for the pairs `Apply` already answered, and
    // `node -> node` for the complements `Not` already built.  The complement is
    // its own walk over the table: `Xor(x, true)` cannot be answered by calling
    // `Not`, because that is the call that asked.
    std::map<std::array<int32_t, 3>, int32_t> apply_cache_;
    std::map<int32_t, int32_t> not_cache_;
    BddLimits limits_{};
    bool overflowed_ = false;
    size_t apply_steps_ = 0;
    size_t cache_entries_ = 0;

    int32_t StopOverflow() {
        overflowed_ = true;
        return kOverflow;
    }
    bool CacheHasRoom() const {
        return limits_.max_cache_entries == 0 ||
               cache_entries_ < limits_.max_cache_entries;
    }
    int32_t MakeNode(uint32_t variable, int32_t low, int32_t high);
    uint32_t VariableOf(int32_t node) const { return nodes_[static_cast<size_t>(node)].variable; }
    int32_t LowOf(int32_t node) const { return nodes_[static_cast<size_t>(node)].low; }
    int32_t HighOf(int32_t node) const { return nodes_[static_cast<size_t>(node)].high; }
};

}  // namespace blackwall::rdna2
