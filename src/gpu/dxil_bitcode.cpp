// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/dxil_bitcode.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace blackwall::dxil {

namespace {

constexpr uint64_t kModuleBlock = 8;
constexpr uint64_t kParamAttrBlock = 9;
constexpr uint64_t kParamAttrGroupBlock = 10;
constexpr uint64_t kConstantsBlock = 11;
constexpr uint64_t kFunctionBlock = 12;
constexpr uint64_t kValueSymtabBlock = 14;
constexpr uint64_t kMetadataBlock = 15;
constexpr uint64_t kTypeBlock = 17;

uint64_t SignedVbr(int64_t v) {
    if (v >= 0) return static_cast<uint64_t>(v) << 1;
    const uint64_t mag = static_cast<uint64_t>(-(v + 1)) + 1ULL;
    return (mag << 1) | 1ULL;
}

void AppendChars(std::vector<uint64_t>& dst, const std::string& s) {
    for (unsigned char c : s) {
        dst.push_back(static_cast<uint64_t>(c));
    }
}

class BitcodeWriter {
public:
    uint32_t Width() const { return stack_.empty() ? 2u : stack_.back().first; }

    void Emit(uint64_t v, uint32_t width) {
        cur_ |= (v << bits_);
        bits_ += width;
        while (bits_ >= 32u) {
            words_.push_back(static_cast<uint32_t>(cur_ & 0xFFFFFFFFULL));
            cur_ >>= 32;
            bits_ -= 32u;
        }
    }

    void Vbr(uint64_t v, uint32_t width) {
        const uint64_t hi = 1ULL << (width - 1u);
        while (v >= hi) {
            Emit((v & (hi - 1ULL)) | hi, width);
            v >>= (width - 1u);
        }
        Emit(v, width);
    }

    void Align() {
        if (bits_ > 0u) {
            words_.push_back(static_cast<uint32_t>(cur_ & 0xFFFFFFFFULL));
            cur_ = 0;
            bits_ = 0;
        }
    }

    void Bytes(const uint8_t* data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            Emit(data[i], 8);
        }
    }

    void Enter(uint64_t id, uint32_t width) {
        Emit(1, Width());
        Vbr(id, 8);
        Vbr(width, 4);
        Align();
        words_.push_back(0);
        stack_.emplace_back(width, words_.size());
    }

    void Exit() {
        Emit(0, Width());
        Align();
        auto [w, start] = stack_.back();
        (void)w;
        stack_.pop_back();
        words_[start - 1u] = static_cast<uint32_t>(words_.size() - start);
    }

    void Record(uint64_t code, const std::vector<uint64_t>& ops) {
        Emit(3, Width());
        Vbr(code, 6);
        Vbr(ops.size(), 6);
        for (uint64_t o : ops) {
            Vbr(o, 6);
        }
    }

    std::vector<uint8_t> Finish() {
        Align();
        std::vector<uint8_t> out;
        out.reserve(words_.size() * 4u);
        for (uint32_t w : words_) {
            out.push_back(static_cast<uint8_t>(w & 0xFFu));
            out.push_back(static_cast<uint8_t>((w >> 8) & 0xFFu));
            out.push_back(static_cast<uint8_t>((w >> 16) & 0xFFu));
            out.push_back(static_cast<uint8_t>((w >> 24) & 0xFFu));
        }
        return out;
    }

private:
    std::vector<uint32_t> words_;
    uint64_t cur_ = 0;
    uint32_t bits_ = 0;
    std::vector<std::pair<uint32_t, size_t>> stack_;
};

}  // namespace

Ty BitcodeModule::InternType(TypeDef def) {
    for (size_t i = 0; i < types_.size(); ++i) {
        if (types_[i] == def) return Ty{static_cast<uint32_t>(i)};
    }
    const uint32_t id = static_cast<uint32_t>(types_.size());
    types_.push_back(std::move(def));
    return Ty{id};
}

V BitcodeModule::InternConst(ConstDef def) {
    for (size_t i = 0; i < consts_.size(); ++i) {
        if (consts_[i] == def) return V::Const(static_cast<uint32_t>(i));
    }
    const uint32_t id = static_cast<uint32_t>(consts_.size());
    consts_.push_back(std::move(def));
    return V::Const(id);
}

bool BitcodeModule::IsVoid(Ty t) const {
    return types_[t.id].kind == TypeDef::Kind::Void;
}

Ty BitcodeModule::Void() { return InternType({TypeDef::Kind::Void, 0, 0, std::nullopt, {}}); }
Ty BitcodeModule::Int(uint32_t bits) {
    return InternType({TypeDef::Kind::Int, bits, 0, std::nullopt, {}});
}
Ty BitcodeModule::Float() { return InternType({TypeDef::Kind::Float, 0, 0, std::nullopt, {}}); }
Ty BitcodeModule::Double() { return InternType({TypeDef::Kind::Double, 0, 0, std::nullopt, {}}); }
Ty BitcodeModule::Ptr(Ty to, uint32_t space) {
    return InternType({TypeDef::Kind::Ptr, to.id, space, std::nullopt, {}});
}
Ty BitcodeModule::Array(uint32_t n, Ty elem) {
    return InternType({TypeDef::Kind::Array, n, elem.id, std::nullopt, {}});
}
Ty BitcodeModule::Struct(std::vector<Ty> fields) {
    return InternType({TypeDef::Kind::Struct, 0, 0, std::nullopt, std::move(fields)});
}
Ty BitcodeModule::NamedStruct(const std::string& name, std::vector<Ty> fields) {
    return InternType({TypeDef::Kind::Struct, 0, 0, name, std::move(fields)});
}
Ty BitcodeModule::FuncTy(Ty ret, std::vector<Ty> params) {
    return InternType({TypeDef::Kind::Func, ret.id, 0, std::nullopt, std::move(params)});
}

V BitcodeModule::IntConst(Ty ty, int64_t val) {
    return InternConst({ty, ConstDef::Kind::Int, val, 0, {}});
}
V BitcodeModule::I32(uint32_t val) {
    return IntConst(Int(32), static_cast<int64_t>(static_cast<int32_t>(val)));
}
V BitcodeModule::I8(uint8_t val) {
    return IntConst(Int(8), static_cast<int64_t>(static_cast<int8_t>(val)));
}
V BitcodeModule::Bool(bool val) {
    return IntConst(Int(1), val ? -1 : 0);
}
V BitcodeModule::F32Bits(uint32_t bits) {
    return InternConst({Float(), ConstDef::Kind::Float, 0, bits, {}});
}
V BitcodeModule::Undef(Ty ty) {
    return InternConst({ty, ConstDef::Kind::Undef, 0, 0, {}});
}
V BitcodeModule::Aggregate(Ty ty, const std::vector<V>& fields) {
    std::vector<uint32_t> ids;
    ids.reserve(fields.size());
    for (const V& f : fields) {
        assert(f.kind == V::Kind::Const);
        ids.push_back(f.id);
    }
    return InternConst({ty, ConstDef::Kind::Aggregate, 0, 0, std::move(ids)});
}

V BitcodeModule::Function(
    const std::string& name,
    Ty ty,
    std::optional<Attr> attr,
    bool has_body) {
    for (size_t i = 0; i < funcs_.size(); ++i) {
        if (funcs_[i].name == name) return V::Func(static_cast<uint32_t>(i));
    }
    const uint32_t id = static_cast<uint32_t>(funcs_.size());
    funcs_.push_back({name, ty, attr, has_body});
    return V::Func(id);
}

V BitcodeModule::Global(const std::string& name, Ty ty, uint32_t space) {
    const Ty ptr = Ptr(ty, space);
    const uint32_t id = static_cast<uint32_t>(globals_.size());
    globals_.push_back({name, ty, ptr, space, std::nullopt});
    return V::Global(id);
}

V BitcodeModule::ConstantGlobal(const std::string& name, V init) {
    assert(init.kind == V::Kind::Const);
    const Ty ty = consts_[init.id].ty;
    const V g = Global(name, ty, 0);
    globals_[g.id].init = init.id;
    return g;
}

size_t BitcodeModule::NewBlock() {
    blocks_.push_back({});
    return blocks_.size() - 1u;
}

void BitcodeModule::FunctionBody(V func, std::vector<size_t> blocks) {
    for (auto& [id, list] : func_bodies_) {
        if (id == func.id) {
            list = std::move(blocks);
            return;
        }
    }
    func_bodies_.emplace_back(func.id, std::move(blocks));
}

std::vector<std::pair<uint32_t, std::vector<size_t>>> BitcodeModule::FunctionBodies() const {
    if (func_bodies_.empty()) {
        // No caller declared a body: everything belongs to the first function
        // that has one, which is the single-entry layout the translator has
        // always written.
        std::vector<std::pair<uint32_t, std::vector<size_t>>> bodies;
        uint32_t first = 0;
        for (size_t i = 0; i < funcs_.size(); ++i) {
            if (funcs_[i].body) {
                first = static_cast<uint32_t>(i);
                break;
            }
        }
        std::vector<size_t> all;
        all.reserve(blocks_.size());
        for (size_t b = 0; b < blocks_.size(); ++b) all.push_back(b);
        bodies.emplace_back(first, std::move(all));
        return bodies;
    }
    // A caller that declared one body keeps the blocks it did not place: they
    // are the program's own body, which belongs to the first function with a
    // body that the caller did not name (a hull program declares only its patch
    // constant function's, and its entry keeps everything else).
    auto bodies = func_bodies_;
    std::vector<uint8_t> covered(blocks_.size(), 0u);
    for (const auto& [func, members] : bodies) {
        (void)func;
        for (size_t b : members) {
            if (b < covered.size()) covered[b] = 1u;
        }
    }
    std::vector<size_t> leftover;
    for (size_t b = 0; b < blocks_.size(); ++b) {
        if (covered[b] == 0u) leftover.push_back(b);
    }
    if (!leftover.empty()) {
        bool placed = false;
        for (size_t i = 0; i < funcs_.size() && !placed; ++i) {
            if (!funcs_[i].body) continue;
            bool declared = false;
            for (const auto& [func, members] : bodies) {
                (void)members;
                if (func == static_cast<uint32_t>(i)) declared = true;
            }
            if (declared) continue;
            bodies.emplace_back(static_cast<uint32_t>(i), std::move(leftover));
            placed = true;
        }
        if (!placed) bodies.front().second.insert(bodies.front().second.end(),
                                                 leftover.begin(), leftover.end());
    }
    return bodies;
}

Ty BitcodeModule::TypeOf(V v) const {
    switch (v.kind) {
        case V::Kind::Global: return globals_[v.id].ptr;
        case V::Kind::Const: return consts_[v.id].ty;
        case V::Kind::Inst: return insts_[v.id].ty;
        case V::Kind::Func: {
            const Ty ft = funcs_[v.id].ty;
            for (size_t i = 0; i < types_.size(); ++i) {
                if (types_[i].kind == TypeDef::Kind::Ptr && types_[i].a == ft.id && types_[i].b == 0) {
                    return Ty{static_cast<uint32_t>(i)};
                }
            }
            assert(false && "Function pointer type not interned");
            return Ty{0};
        }
    }
    return Ty{0};
}

V BitcodeModule::PushInst(size_t block, InstDef inst) {
    const uint32_t id = static_cast<uint32_t>(insts_.size());
    insts_.push_back(std::move(inst));
    blocks_[block].body.push_back(id);
    return V::Inst(id);
}

V BitcodeModule::EmitBin(size_t block, Bin op, V a, V b) {
    InstDef inst{};
    inst.ty = TypeOf(a);
    inst.kind = InstDef::Kind::Bin;
    inst.sub = static_cast<uint8_t>(op);
    inst.args = {a, b};
    return PushInst(block, std::move(inst));
}

V BitcodeModule::EmitCast(size_t block, Cast op, V v, Ty to) {
    InstDef inst{};
    inst.ty = to;
    inst.kind = InstDef::Kind::Cast;
    inst.sub = static_cast<uint8_t>(op);
    inst.args = {v};
    return PushInst(block, std::move(inst));
}

V BitcodeModule::EmitCmp(size_t block, uint8_t p, V a, V b) {
    InstDef inst{};
    inst.ty = Int(1);
    inst.kind = InstDef::Kind::Cmp;
    inst.sub = p;
    inst.args = {a, b};
    return PushInst(block, std::move(inst));
}

V BitcodeModule::EmitSelect(size_t block, V cond, V t, V f) {
    InstDef inst{};
    inst.ty = TypeOf(t);
    inst.kind = InstDef::Kind::Select;
    inst.args = {cond, t, f};
    return PushInst(block, std::move(inst));
}

V BitcodeModule::EmitExtract(size_t block, V agg, uint32_t idx) {
    const TypeDef& td = types_[TypeOf(agg).id];
    Ty elem_ty{};
    if (td.kind == TypeDef::Kind::Struct) {
        elem_ty = td.elems[idx];
    } else if (td.kind == TypeDef::Kind::Array) {
        elem_ty = Ty{td.b};
    }
    InstDef inst{};
    inst.ty = elem_ty;
    inst.kind = InstDef::Kind::Extract;
    inst.u32 = idx;
    inst.args = {agg};
    return PushInst(block, std::move(inst));
}

V BitcodeModule::EmitCall(size_t block, V func, std::vector<V> args) {
    assert(func.kind == V::Kind::Func);
    const Ty ret{types_[funcs_[func.id].ty.id].a};
    InstDef inst{};
    inst.ty = ret;
    inst.kind = InstDef::Kind::Call;
    inst.u32 = func.id;
    inst.args = std::move(args);
    return PushInst(block, std::move(inst));
}

V BitcodeModule::EmitPhi(size_t block, Ty ty) {
    const uint32_t id = static_cast<uint32_t>(insts_.size());
    InstDef inst{};
    inst.ty = ty;
    inst.kind = InstDef::Kind::Phi;
    insts_.push_back(std::move(inst));
    blocks_[block].phis.push_back(id);
    return V::Inst(id);
}

void BitcodeModule::SetPhi(V phi, std::vector<std::pair<V, size_t>> incoming) {
    assert(phi.kind == V::Kind::Inst);
    insts_[phi.id].phi_in = std::move(incoming);
}

V BitcodeModule::EmitElement(size_t block, V ptr, V index) {
    const TypeDef& ptd = types_[TypeOf(ptr).id];
    assert(ptd.kind == TypeDef::Kind::Ptr);
    const Ty arr{ptd.a};
    const uint32_t space = ptd.b;
    const TypeDef& atd = types_[arr.id];
    assert(atd.kind == TypeDef::Kind::Array);
    const Ty elem{atd.b};
    const Ty res_ptr = Ptr(elem, space);
    const V zero = I32(0);
    InstDef inst{};
    inst.ty = res_ptr;
    inst.kind = InstDef::Kind::Gep;
    inst.aux_ty = arr;
    inst.args = {ptr, zero, index};
    return PushInst(block, std::move(inst));
}

V BitcodeModule::EmitField(size_t block, V ptr, uint32_t index) {
    const TypeDef& ptd = types_[TypeOf(ptr).id];
    assert(ptd.kind == TypeDef::Kind::Ptr);
    const Ty agg{ptd.a};
    const TypeDef& atd = types_[agg.id];
    assert(atd.kind == TypeDef::Kind::Struct);
    assert(index < atd.elems.size());
    const Ty res_ptr = Ptr(atd.elems[index], ptd.b);
    InstDef inst{};
    inst.ty = res_ptr;
    inst.kind = InstDef::Kind::Gep;
    inst.aux_ty = agg;
    inst.args = {ptr, I32(0), I32(index)};
    return PushInst(block, std::move(inst));
}

V BitcodeModule::EmitAlloca(size_t block, Ty allocated) {
    InstDef inst{};
    inst.ty = Ptr(allocated, 0);
    inst.kind = InstDef::Kind::Alloca;
    inst.aux_ty = allocated;
    // The array size is one allocation of the type.
    inst.args = {I32(1)};
    return PushInst(block, std::move(inst));
}

V BitcodeModule::EmitLoad(size_t block, V ptr) {
    const TypeDef& ptd = types_[TypeOf(ptr).id];
    assert(ptd.kind == TypeDef::Kind::Ptr);
    InstDef inst{};
    inst.ty = Ty{ptd.a};
    inst.kind = InstDef::Kind::Load;
    inst.args = {ptr};
    return PushInst(block, std::move(inst));
}

void BitcodeModule::EmitStore(size_t block, V ptr, V val) {
    InstDef inst{};
    inst.ty = Void();
    inst.kind = InstDef::Kind::Store;
    inst.args = {ptr, val};
    PushInst(block, std::move(inst));
}

V BitcodeModule::EmitAtomic(size_t block, Rmw op, V ptr, V val) {
    InstDef inst{};
    inst.ty = TypeOf(val);
    inst.kind = InstDef::Kind::AtomicRmw;
    inst.sub = static_cast<uint8_t>(op);
    inst.args = {ptr, val};
    return PushInst(block, std::move(inst));
}

V BitcodeModule::EmitCmpXchg(size_t block, V ptr, V expected, V desired) {
    const Ty i32t = TypeOf(desired);
    const Ty i1t = Int(1);
    const Ty pair = Struct({i32t, i1t});
    InstDef inst{};
    inst.ty = pair;
    inst.kind = InstDef::Kind::CmpXchg;
    inst.args = {ptr, expected, desired};
    const V res = PushInst(block, std::move(inst));
    return EmitExtract(block, res, 0);
}

void BitcodeModule::Terminate(size_t block, Term term) {
    blocks_[block].term = term;
}

std::optional<Term> BitcodeModule::Terminator(size_t block) const {
    if (block >= blocks_.size() || !blocks_[block].term.has_value()) return std::nullopt;
    return blocks_[block].term;
}

void BitcodeModule::MoveBody(size_t from, size_t to) {
    if (from >= blocks_.size() || to >= blocks_.size() || from == to) return;
    BlockDef& source = blocks_[from];
    BlockDef& target = blocks_[to];
    target.body.insert(target.body.end(), source.body.begin(), source.body.end());
    target.term = source.term;
    source.body.clear();
    source.term.reset();
}

Md BitcodeModule::MdStr(const std::string& s) {
    const uint32_t id = static_cast<uint32_t>(mds_.size());
    MdDef d{};
    d.kind = MdDef::Kind::Str;
    d.str = s;
    mds_.push_back(std::move(d));
    return {id};
}

Md BitcodeModule::MdValue(V v) {
    const uint32_t id = static_cast<uint32_t>(mds_.size());
    MdDef d{};
    d.kind = MdDef::Kind::Value;
    d.ty = TypeOf(v);
    d.val = v;
    mds_.push_back(std::move(d));
    return {id};
}

Md BitcodeModule::MdNode(std::vector<std::optional<Md>> ops) {
    const uint32_t id = static_cast<uint32_t>(mds_.size());
    MdDef d{};
    d.kind = MdDef::Kind::Node;
    d.nodes = std::move(ops);
    mds_.push_back(std::move(d));
    return {id};
}

void BitcodeModule::NamedMd(const std::string& name, std::vector<Md> nodes) {
    named_mds_.emplace_back(name, std::move(nodes));
}

bool BitcodeModule::HasNamedMd(const std::string& name) const {
    for (const auto& [n, _] : named_mds_) {
        if (n == name) return true;
    }
    return false;
}

std::vector<bool> BitcodeModule::ComputeLive() const {
    std::vector<bool> live(insts_.size(), false);
    std::vector<uint32_t> work;
    auto mark = [&](V v) {
        if (v.kind == V::Kind::Inst && !live[v.id]) {
            live[v.id] = true;
            work.push_back(v.id);
        }
    };
    for (const auto& b : blocks_) {
        for (uint32_t i : b.body) mark(V::Inst(i));
        if (b.term.has_value() && b.term->kind == Term::Kind::CondBr) {
            mark(b.term->cond);
        }
    }
    while (!work.empty()) {
        const uint32_t i = work.back();
        work.pop_back();
        const auto& inst = insts_[i];
        for (const V& a : inst.args) mark(a);
        for (const auto& [v, _] : inst.phi_in) mark(v);
    }
    return live;
}
// ---------------------------------------------------------------------------
// The optimization pass (Tier 3, Track 1 Batch 1F; expanded in stage B6)
//
// The translator emits one instruction per lowered machine instruction and
// never looks back at them: a half turn reduced to `x - 0`, a constant fold
// that a `v_mov_b32` already knew, an `and` of a half register against
// `0xFFFF`, a compare whose outcome is known, a block no branch reaches.  The
// pass here is a fixpoint over four families of rewrite, in this order:
//
//   1. CFG cleanup   - blocks no path from the entry block reaches are
//                      dropped, and the phi incoming edges that named them go
//                      with them, so a phi's predecessor list always names the
//                      blocks that are really there.
//   2. Folding       - an instruction whose operands are all constants becomes
//                      that constant; the integer identities drop the
//                      operation; a select with a constant condition (or two
//                      equal arms) becomes its arm; a conditional branch on a
//                      constant condition becomes a plain branch.
//   3. Phi cleanup   - a phi with one incoming edge, or one whose every
//                      incoming value is the same value (the loop-carried
//                      self reference included), becomes that value.
//   4. DCE           - an instruction with no side effect and no use is
//                      erased.  Memory writes, atomics, compare-exchanges,
//                      loads, every call (so barriers, wave operations,
//                      resource reads and the stage's outputs) and every
//                      terminator stay, and a phi is only erased once nothing
//                      reads it.
//
// Every substitution is one a use may take without breaking SSA dominance: a
// fold or an identity replaces an instruction with one of its own operands or
// with a constant, and a phi is only replaced when its block has a single
// predecessor (the value then dominates the block) or when the value it is
// replaced with is the one every predecessor hands it.  `folded_` remembers
// what was already folded so a second call reports no changes.
// ---------------------------------------------------------------------------

size_t BitcodeModule::Optimize() {
    std::unordered_map<uint32_t, V> subst;
    auto resolve = [&](V v) -> V {
        for (int n = 0; n < 64 && v.kind == V::Kind::Inst; ++n) {
            auto it = subst.find(v.id);
            if (it == subst.end()) break;
            v = it->second;
        }
        return v;
    };
    auto int_const = [&](V v, uint64_t& out) -> bool {
        v = resolve(v);
        if (v.kind != V::Kind::Const) return false;
        const ConstDef& c = consts_[v.id];
        if (c.kind != ConstDef::Kind::Int) return false;
        if (types_[c.ty.id].kind != TypeDef::Kind::Int) return false;
        out = static_cast<uint64_t>(c.iv);
        return true;
    };
    auto int_bits = [&](Ty t) -> uint32_t {
        return (types_[t.id].kind == TypeDef::Kind::Int) ? types_[t.id].a : 0u;
    };
    auto wrap = [](uint64_t v, uint32_t bits) -> uint64_t {
        if (bits >= 64u) return v;
        return v & ((1ull << bits) - 1ull);
    };
    auto sext = [&](uint64_t v, uint32_t bits) -> int64_t {
        if (bits == 0u || bits >= 64u) return static_cast<int64_t>(v);
        if (bits == 1u) return (v & 1ull) ? -1 : 0;
        const uint64_t sign = 1ull << (bits - 1u);
        const uint64_t masked = wrap(v, bits);
        return (masked & sign) ? static_cast<int64_t>(masked | ~wrap(0ull, bits))
                               : static_cast<int64_t>(masked);
    };
    auto const_i = [&](uint64_t v, uint32_t bits) -> V {
        return InternConst({Int(bits), ConstDef::Kind::Int,
                            static_cast<int64_t>(wrap(v, bits)), 0, {}});
    };

    // Folds one instruction; `out` receives what replaces it.
    auto fold = [&](const InstDef& in, V& out) -> bool {
        const uint32_t rbits = int_bits(in.ty);
        if (in.kind == InstDef::Kind::Bin) {
            if (rbits == 0u || in.args.size() < 2u) return false;
            const auto op = static_cast<Bin>(in.sub);
            const V la = resolve(in.args[0]);
            const V rb = resolve(in.args[1]);
            uint64_t a = 0, b = 0;
            const bool ca = int_const(la, a);
            const bool cb = int_const(rb, b);
            if (ca && cb) {
                uint64_t r = 0;
                switch (op) {
                    case Bin::Add: r = wrap(a + b, rbits); break;
                    case Bin::Sub: r = wrap(a - b, rbits); break;
                    case Bin::Mul: r = wrap(a * b, rbits); break;
                    case Bin::UDiv: if (wrap(b, rbits) == 0u) return false; r = wrap(a, rbits) / wrap(b, rbits); break;
                    case Bin::URem: if (wrap(b, rbits) == 0u) return false; r = wrap(a, rbits) % wrap(b, rbits); break;
                    case Bin::SDiv: {
                        const int64_t sa = sext(a, rbits), sb = sext(b, rbits);
                        if (sb == 0) return false;
                        if (sa == std::numeric_limits<int64_t>::min() && sb == -1 && rbits >= 64u) return false;
                        r = static_cast<uint64_t>(sa / sb);
                        break;
                    }
                    case Bin::Shl: r = wrap(a, rbits) << (wrap(b, rbits) & (rbits - 1u)); break;
                    case Bin::LShr: r = wrap(a, rbits) >> (wrap(b, rbits) & (rbits - 1u)); break;
                    case Bin::AShr:
                        r = static_cast<uint64_t>(sext(a, rbits) >> (wrap(b, rbits) & (rbits - 1u)));
                        break;
                    case Bin::And: r = wrap(a & b, rbits); break;
                    case Bin::Or: r = wrap(a | b, rbits); break;
                    case Bin::Xor: r = wrap(a ^ b, rbits); break;
                }
                out = const_i(r, rbits);
                return true;
            }
            // The two operands are the same value: a few operations answer a
            // constant for every input.
            if (la == rb && la.kind != V::Kind::Const) {
                switch (op) {
                    case Bin::Sub:
                    case Bin::Xor:
                        out = const_i(0, rbits);
                        return true;
                    case Bin::And:
                    case Bin::Or:
                        out = la;
                        return true;
                    default:
                        return false;
                }
            }
            // The identities of the integers: one operand a constant the
            // operation cannot change anything with.
            const uint64_t ones = wrap(0ull, rbits) == 0u ? ~0ull : ~wrap(0ull, rbits);
            const bool ac = ca, bc = cb;
            const V x = ac ? rb : la;
            const uint64_t k = ac ? a : b;
            if (!ac && !bc) return false;
            switch (op) {
                case Bin::Add:
                case Bin::Or:
                case Bin::Xor:
                    if (wrap(k, rbits) == 0u) { out = x; return true; }
                    return false;
                case Bin::Sub:
                    if (!ac && wrap(k, rbits) == 0u) { out = x; return true; }
                    return false;
                case Bin::Mul:
                    if (wrap(k, rbits) == 1u) { out = x; return true; }
                    if (wrap(k, rbits) == 0u) { out = const_i(0, rbits); return true; }
                    return false;
                case Bin::And:
                    if (wrap(k, rbits) == 0u) { out = const_i(0, rbits); return true; }
                    if (wrap(k, rbits) == wrap(ones, rbits)) { out = x; return true; }
                    return false;
                case Bin::Shl:
                case Bin::LShr:
                case Bin::AShr:
                    // Only a zero *shift amount* (the second operand) at
                    // zero leaves the value as it was.
                    if (bc && wrap(b, rbits) == 0u) { out = la; return true; }
                    return false;
                default:
                    return false;
            }
        }
        if (in.kind == InstDef::Kind::Cast && in.args.size() == 1u) {
            const V src = resolve(in.args[0]);
            uint64_t a = 0;
            if (!int_const(src, a)) {
                // A cast that does not change its type is the value itself.
                if (TypeOf(src) == in.ty && static_cast<Cast>(in.sub) != Cast::Bitcast) {
                    out = src;
                    return true;
                }
                return false;
            }
            const auto op = static_cast<Cast>(in.sub);
            if (rbits != 0u) {
                switch (op) {
                    case Cast::Trunc: out = const_i(a, rbits); return true;
                    case Cast::ZExt: out = const_i(a, rbits); return true;
                    case Cast::SExt: out = const_i(static_cast<uint64_t>(sext(a, rbits)), rbits); return true;
                    default: break;
                }
            }
            // A bitcast between an i32 and an f32 constant keeps its bits.
            const TypeDef& from = types_[consts_[src.id].ty.id];
            const TypeDef& to = types_[in.ty.id];
            if (op == Cast::Bitcast && from.kind == TypeDef::Kind::Int &&
                from.a == 32u && to.kind == TypeDef::Kind::Float) {
                out = InternConst({in.ty, ConstDef::Kind::Float, 0,
                                   static_cast<uint32_t>(wrap(a, 32u)), {}});
                return true;
            }
            if (op == Cast::Bitcast && from.kind == TypeDef::Kind::Float &&
                to.kind == TypeDef::Kind::Int && to.a == 32u) {
                out = const_i(consts_[src.id].fv, 32u);
                return true;
            }
            return false;
        }
        if (in.kind == InstDef::Kind::Cmp && in.args.size() >= 2u) {
            const V la = resolve(in.args[0]);
            const V rb = resolve(in.args[1]);
            const uint32_t bits = int_bits(TypeOf(la));
            if (bits == 0u) return false;
            uint64_t a = 0, b = 0;
            if (int_const(la, a) && int_const(rb, b)) {
                const int64_t sa = sext(a, bits), sb = sext(b, bits);
                const uint64_t ua = wrap(a, bits), ub = wrap(b, bits);
                bool r = false;
                switch (in.sub) {
                    case pred::kFalse: r = false; break;
                    case pred::kTrue: r = true; break;
                    case pred::kEq: r = ua == ub; break;
                    case pred::kNe: r = ua != ub; break;
                    case pred::kUgtI: r = ua > ub; break;
                    case pred::kUgeI: r = ua >= ub; break;
                    case pred::kUltI: r = ua < ub; break;
                    case pred::kUleI: r = ua <= ub; break;
                    case pred::kSgt: r = sa > sb; break;
                    case pred::kSge: r = sa >= sb; break;
                    case pred::kSlt: r = sa < sb; break;
                    case pred::kSle: r = sa <= sb; break;
                    default: return false;
                }
                out = Bool(r);
                return true;
            }
            // A comparison of a value with itself: the ordered integer
            // predicates are decided without knowing the value.  The float
            // ones are not (a NaN operand answers false for every ordered
            // predicate), so only the integer predicates are folded here.
            if (la == rb && la.kind != V::Kind::Const) {
                switch (in.sub) {
                    case pred::kEq:
                    case pred::kUgeI:
                    case pred::kUleI:
                    case pred::kSge:
                    case pred::kSle:
                        out = Bool(true);
                        return true;
                    case pred::kNe:
                    case pred::kUgtI:
                    case pred::kUltI:
                    case pred::kSgt:
                    case pred::kSlt:
                        out = Bool(false);
                        return true;
                    default:
                        return false;
                }
            }
            return false;
        }
        if (in.kind == InstDef::Kind::Select && in.args.size() >= 3u) {
            const V t = resolve(in.args[1]);
            const V f = resolve(in.args[2]);
            if (t == f) { out = t; return true; }
            uint64_t c = 0;
            if (!int_const(in.args[0], c)) return false;
            out = (c != 0u) ? t : f;
            return true;
        }
        return false;
    };

    folded_.resize(insts_.size(), 0u);
    dropped_.resize(blocks_.size(), 0u);

    auto succs_of = [&](size_t b) -> std::vector<size_t> {
        if (dropped_[b] != 0u || !blocks_[b].term.has_value()) return {};
        const auto& t = *blocks_[b].term;
        std::vector<size_t> s;
        if (t.kind == Term::Kind::Br) {
            if (t.target < blocks_.size()) s.push_back(t.target);
        } else if (t.kind == Term::Kind::CondBr) {
            if (t.target < blocks_.size()) s.push_back(t.target);
            if (t.false_target < blocks_.size()) s.push_back(t.false_target);
        }
        return s;
    };
    auto reachable_blocks = [&]() -> std::vector<uint8_t> {
        std::vector<uint8_t> seen(blocks_.size(), 0u);
        if (blocks_.empty()) return seen;
        // Every function body is a root of its own: a hull program's patch
        // constant function is not reachable from the entry function, and
        // dropping it would delete the body the container's entry names.
        std::vector<size_t> work;
        for (const auto& [func, members] : FunctionBodies()) {
            (void)func;
            for (size_t b : members) {
                if (seen[b] != 0u) continue;
                seen[b] = 1u;
                work.push_back(b);
                break;
            }
        }
        while (!work.empty()) {
            const size_t b = work.back();
            work.pop_back();
            for (size_t s : succs_of(b)) {
                if (seen[s] == 0u) {
                    seen[s] = 1u;
                    work.push_back(s);
                }
            }
        }
        return seen;
    };

    size_t changes = 0;
    // The outer round repeats the pass sequence at most 32 times and each
    // pass's own fixed-point loop at most 64; a module that has not settled
    // within both bounds keeps what those passes left rather than looping.
    for (int round = 0; round < 32; ++round) {
        bool progress = false;

        // ---- 1. CFG cleanup: the blocks no path from the entry reaches ----
        // Each pass runs in its own fixed-point loop; the outer round repeats
        // the sequence until a full round changes nothing.
        for (int inner = 0; inner < 64; ++inner) {
            const size_t pass_before = changes;
            const std::vector<uint8_t> reachable = reachable_blocks();
            for (size_t b = 0; b < blocks_.size(); ++b) {
                if (reachable[b] != 0u || dropped_[b] != 0u) continue;
                // A dropped block keeps no instructions and no edges: nothing it
                // held can be reached, so its contents are dead by definition.
                BlockDef& blk = blocks_[b];
                if (!blk.phis.empty() || !blk.body.empty() || blk.term.has_value()) {
                    blk.phis.clear();
                    blk.body.clear();
                    blk.term = Term::Ret();
                    dropped_[b] = 1u;
                    ++changes;
                    progress = true;
                }
            }
            // The predecessor list of every reachable block, from the edges that
            // are really there.
            std::vector<std::vector<size_t>> preds(blocks_.size());
            for (size_t b = 0; b < blocks_.size(); ++b) {
                if (dropped_[b] != 0u) continue;
                for (size_t s : succs_of(b)) preds[s].push_back(b);
            }
            // Phi edges that name a block that is no longer there go with it.
            for (size_t b = 0; b < blocks_.size(); ++b) {
                if (dropped_[b] != 0u) continue;
                for (uint32_t pi : blocks_[b].phis) {
                    auto& inc = insts_[pi].phi_in;
                    const size_t before = inc.size();
                    inc.erase(std::remove_if(inc.begin(), inc.end(), [&](const auto& pair) {
                                  return pair.second >= blocks_.size() ||
                                         dropped_[pair.second] != 0u ||
                                         reachable[pair.second] == 0u;
                              }),
                              inc.end());
                    if (inc.size() != before) {
                        ++changes;
                        progress = true;
                    }
                }
            }

            if (changes == pass_before) break;
        }
        // ---- 2. Folding over the instructions that are left ----
        for (int inner = 0; inner < 64; ++inner) {
            const size_t pass_before = changes;
            for (size_t b = 0; b < blocks_.size(); ++b) {
                if (dropped_[b] != 0u) continue;
                auto& blk = blocks_[b];
                for (uint32_t id : blk.body) {
                    if (folded_[id] != 0u) continue;
                    V replacement{};
                    if (fold(insts_[id], replacement)) {
                        subst[id] = resolve(replacement);
                        folded_[id] = 1u;
                        ++changes;
                        progress = true;
                    }
                }
            }

            if (changes == pass_before) break;
        }
        // ---- 3. Phis that reduce to one value ----
        for (int inner = 0; inner < 64; ++inner) {
            const size_t pass_before = changes;
            for (size_t b = 0; b < blocks_.size(); ++b) {
                if (dropped_[b] != 0u) continue;
                for (uint32_t pi : blocks_[b].phis) {
                    if (folded_[pi] != 0u) continue;
                    const auto& inc = insts_[pi].phi_in;
                    V candidate{};
                    bool ok = false;
                    if (inc.size() == 1u) {
                        candidate = resolve(inc[0].first);
                        ok = true;
                    } else if (!inc.empty()) {
                        // The loop-carried self reference (and any other repeated
                        // value) leaves one distinct incoming value.
                        V distinct{};
                        bool two = false;
                        for (const auto& [v, _] : inc) {
                            const V r = resolve(v);
                            if (r == V::Inst(pi)) continue;
                            if (!ok) {
                                distinct = r;
                                ok = true;
                            } else if (distinct != r) {
                                two = true;
                                break;
                            }
                        }
                        if (two) ok = false;
                        candidate = distinct;
                    }
                    if (ok) {
                        subst[pi] = candidate;
                        folded_[pi] = 1u;
                        ++changes;
                        progress = true;
                    }
                }
            }

            if (changes == pass_before) break;
        }
        // ---- 4. Branches whose condition is known ----
        for (int inner = 0; inner < 64; ++inner) {
            const size_t pass_before = changes;
            // Folding a branch away takes an edge into one of its targets with it,
            // and the phis in that target kept an entry per incoming edge: left
            // behind, they would outnumber the block's predecessors, which is an
            // invalid module ("PHINode should have one entry for each predecessor of
            // its parent basic block").  `keep` is how many of the edges from `from`
            // into `to` are still there.
            auto drop_edges = [&](size_t from, size_t to, size_t keep) {
                if (to >= blocks_.size() || dropped_[to] != 0u) return;
                for (uint32_t pi : blocks_[to].phis) {
                    auto& inc = insts_[pi].phi_in;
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
                    if (kept.size() != inc.size()) {
                        inc = std::move(kept);
                        ++changes;
                        progress = true;
                    }
                }
            };
            for (size_t b = 0; b < blocks_.size(); ++b) {
                if (dropped_[b] != 0u) continue;
                auto& blk = blocks_[b];
                if (!blk.term.has_value() || blk.term->kind != Term::Kind::CondBr) continue;
                const V cond = resolve(blk.term->cond);
                uint64_t c = 0;
                if (blk.term->target == blk.term->false_target) {
                    // Both arms name the same block, so one edge of the pair goes.
                    drop_edges(b, blk.term->target, 1u);
                    blk.term = Term::Br(blk.term->target);
                    ++changes;
                    progress = true;
                } else if (int_const(cond, c)) {
                    const size_t taken = (c != 0u) ? blk.term->target : blk.term->false_target;
                    const size_t untaken = (c != 0u) ? blk.term->false_target : blk.term->target;
                    drop_edges(b, untaken, 0u);
                    blk.term = Term::Br(taken);
                    ++changes;
                    progress = true;
                } else {
                    blk.term->cond = cond;
                }
            }

            if (changes == pass_before) break;
        }
        // ---- Rewrite every use of a folded value ----
        if (progress) {
            for (size_t b = 0; b < blocks_.size(); ++b) {
                if (dropped_[b] != 0u) continue;
                auto& blk = blocks_[b];
                for (uint32_t id : blk.body) {
                    for (V& a : insts_[id].args) a = resolve(a);
                    for (auto& [v, pred_block] : insts_[id].phi_in) {
                        (void)pred_block;
                        v = resolve(v);
                    }
                }
                for (uint32_t pi : blk.phis) {
                    for (V& a : insts_[pi].args) a = resolve(a);
                }
                if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr) {
                    blk.term->cond = resolve(blk.term->cond);
                }
            }
        }

        // ---- 4. Dead code elimination ----
        for (int inner = 0; inner < 64; ++inner) {
            const size_t pass_before = changes;
            // The roots are the instructions whose result can be observed: a store,
            // an atomic, a compare-exchange, a load and every call (which is where
            // the barriers, the wave operations, the resource reads and the stage's
            // outputs live), plus the condition a terminator reads.  Everything
            // that only feeds other pure instructions is removed.
            {
                std::vector<uint8_t> live(insts_.size(), 0u);
                std::vector<uint32_t> work;
                auto mark = [&](V v) {
                    if (v.kind != V::Kind::Inst) return;
                    if (live[v.id] != 0u) return;
                    live[v.id] = 1u;
                    work.push_back(v.id);
                };
                for (size_t b = 0; b < blocks_.size(); ++b) {
                    if (dropped_[b] != 0u) continue;
                    const auto& blk = blocks_[b];
                    for (uint32_t id : blk.body) {
                        const auto kind = insts_[id].kind;
                        if (kind == InstDef::Kind::Store || kind == InstDef::Kind::AtomicRmw ||
                            kind == InstDef::Kind::CmpXchg || kind == InstDef::Kind::Load ||
                            kind == InstDef::Kind::Call) {
                            mark(V::Inst(id));
                        }
                    }
                    if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr) {
                        mark(blk.term->cond);
                    }
                }
                while (!work.empty()) {
                    const uint32_t i = work.back();
                    work.pop_back();
                    for (const V& a : insts_[i].args) mark(a);
                    for (const auto& [v, _] : insts_[i].phi_in) mark(v);
                }
                for (size_t b = 0; b < blocks_.size(); ++b) {
                    if (dropped_[b] != 0u) continue;
                    auto& blk = blocks_[b];
                    const size_t phis_before = blk.phis.size();
                    blk.phis.erase(std::remove_if(blk.phis.begin(), blk.phis.end(),
                                                  [&](uint32_t pi) { return live[pi] == 0u; }),
                                   blk.phis.end());
                    if (blk.phis.size() != phis_before) {
                        changes += phis_before - blk.phis.size();
                        progress = true;
                    }
                    const size_t body_before = blk.body.size();
                    blk.body.erase(std::remove_if(blk.body.begin(), blk.body.end(),
                                                  [&](uint32_t id) {
                                                      const auto kind = insts_[id].kind;
                                                      const bool pure =
                                                          kind == InstDef::Kind::Bin ||
                                                          kind == InstDef::Kind::Cast ||
                                                          kind == InstDef::Kind::Cmp ||
                                                          kind == InstDef::Kind::Select ||
                                                          kind == InstDef::Kind::Extract ||
                                                          kind == InstDef::Kind::Gep;
                                                      return pure && live[id] == 0u;
                                                  }),
                                   blk.body.end());
                    if (blk.body.size() != body_before) {
                        changes += body_before - blk.body.size();
                        progress = true;
                    }
                }
            }

            if (changes == pass_before) break;
        }
        if (!progress) break;
    }
    // The fixpoint folds uses away; a `dx.op` declaration whose last use a
    // fold removed would leave the module one dxil.dll refuses whole ("External
    // function ... is unused"), so the finalisation sweeps those declarations
    // before the module is written.
    changes += SweepUnusedDeclarations();
    return changes;
}

size_t BitcodeModule::NormalizeLoopShape(LoopShapeReport* report) {
    auto live = [&](size_t b) {
        return b < blocks_.size() && (b >= dropped_.size() || dropped_[b] == 0u);
    };
    // Materialise the function bodies so every block this pass creates joins
    // the same body as the blocks it comes from; the writer's fallback layout
    // is the same mapping, written down.
    func_bodies_ = FunctionBodies();
    auto body_of = [&](size_t b) -> uint32_t {
        for (const auto& [func, members] : func_bodies_) {
            if (std::find(members.begin(), members.end(), b) != members.end()) return func;
        }
        return UINT32_MAX;
    };
    auto new_block_for = [&](size_t ref) -> size_t {
        const size_t nb = NewBlock();
        const uint32_t func = body_of(ref);
        if (func != UINT32_MAX) {
            for (auto& [f, members] : func_bodies_) {
                if (f == func) {
                    members.push_back(nb);
                    break;
                }
            }
        }
        return nb;
    };
    auto succs_of = [&](size_t b) -> std::vector<size_t> {
        std::vector<size_t> s;
        if (!live(b) || !blocks_[b].term.has_value()) return s;
        const auto& t = *blocks_[b].term;
        if (t.kind == Term::Kind::Br) {
            if (t.target < blocks_.size()) s.push_back(t.target);
        } else if (t.kind == Term::Kind::CondBr) {
            if (t.target < blocks_.size()) s.push_back(t.target);
            if (t.false_target < blocks_.size()) s.push_back(t.false_target);
        }
        return s;
    };
    struct LoopInfo {
        size_t header = 0;
        std::vector<size_t> latches;
        std::vector<size_t> body;
    };
    const auto compute_loops = [&](const std::vector<size_t>& members) {
        std::vector<LoopInfo> loops;
        if (members.empty()) return loops;
        const size_t n = members.size();
        std::vector<size_t> local_of(blocks_.size(), SIZE_MAX);
        for (size_t i = 0; i < n; ++i) local_of[members[i]] = i;
        std::vector<std::vector<size_t>> succ(n), pred(n);
        for (size_t i = 0; i < n; ++i) {
            for (size_t s : succs_of(members[i])) {
                if (s < local_of.size() && local_of[s] != SIZE_MAX) {
                    succ[i].push_back(local_of[s]);
                    pred[local_of[s]].push_back(i);
                }
            }
        }
        // Reverse postorder from the body's entry block.
        std::vector<uint8_t> seen(n, 0u);
        std::vector<size_t> post;
        std::vector<std::pair<size_t, size_t>> stack{{0, 0}};
        seen[0] = 1u;
        while (!stack.empty()) {
            auto& top = stack.back();
            if (top.second < succ[top.first].size()) {
                const size_t nxt = succ[top.first][top.second++];
                if (!seen[nxt]) {
                    seen[nxt] = 1u;
                    stack.emplace_back(nxt, 0);
                }
            } else {
                post.push_back(top.first);
                stack.pop_back();
            }
        }
        std::vector<size_t> rpo(post.rbegin(), post.rend());
        std::vector<int> rpo_pos(n, -1);
        for (size_t i = 0; i < rpo.size(); ++i) rpo_pos[rpo[i]] = static_cast<int>(i);
        std::vector<int> idom(n, -1);
        idom[0] = 0;
        auto intersect = [&](int a, int b) {
            while (a != b) {
                while (rpo_pos[a] > rpo_pos[b]) a = idom[a];
                while (rpo_pos[b] > rpo_pos[a]) b = idom[b];
            }
            return a;
        };
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t u : rpo) {
                if (u == 0) continue;
                int new_idom = -1;
                for (size_t p : pred[u]) {
                    if (idom[p] == -1) continue;
                    new_idom = (new_idom == -1) ? static_cast<int>(p)
                                                : intersect(static_cast<int>(p), new_idom);
                }
                if (new_idom != -1 && idom[u] != new_idom) {
                    idom[u] = new_idom;
                    changed = true;
                }
            }
        }
        auto dominates = [&](size_t a, size_t b) {
            if (a >= n || b >= n || idom[a] == -1 || idom[b] == -1) return false;
            int cur = static_cast<int>(b);
            for (size_t guard = 0; guard <= n; ++guard) {
                if (cur == static_cast<int>(a)) return true;
                if (cur == 0 || idom[cur] == -1 || idom[cur] == cur) break;
                cur = idom[cur];
            }
            return false;
        };
        std::map<size_t, std::vector<size_t>> latches_of;
        for (size_t u = 0; u < n; ++u) {
            for (size_t v : succ[u]) {
                if (dominates(v, u)) latches_of[v].push_back(u);
            }
        }
        for (const auto& [header, latches] : latches_of) {
            LoopInfo loop;
            loop.header = members[header];
            std::vector<uint8_t> in_body(n, 0u);
            in_body[header] = 1u;
            std::vector<size_t> work;
            for (size_t l : latches) {
                loop.latches.push_back(members[l]);
                if (!in_body[l]) {
                    in_body[l] = 1u;
                    work.push_back(l);
                }
            }
            while (!work.empty()) {
                const size_t x = work.back();
                work.pop_back();
                for (size_t p : pred[x]) {
                    if (p == header || in_body[p] != 0u || !dominates(header, p)) continue;
                    in_body[p] = 1u;
                    work.push_back(p);
                }
            }
            for (size_t i = 0; i < n; ++i) {
                if (in_body[i] != 0u) loop.body.push_back(members[i]);
            }
            std::sort(loop.body.begin(), loop.body.end());
            std::sort(loop.latches.begin(), loop.latches.end());
            loops.push_back(std::move(loop));
        }
        std::sort(loops.begin(), loops.end(), [](const LoopInfo& a, const LoopInfo& b) {
            return a.body.size() < b.body.size();
        });
        return loops;
    };
    auto in_vec = [](const std::vector<size_t>& v, size_t b) {
        return std::find(v.begin(), v.end(), b) != v.end();
    };
    size_t changes = 0;
    for (int round = 0; round < 256; ++round) {
        // 1. One return block per function body: within a body, every Ret
        // terminator becomes a branch to one fresh block that returns.  A hull
        // program's entry and patch constant function are separate bodies, so
        // each gets its own return block and no Ret is retargeted into another
        // body (the writer forbids cross-body branches).
        bool merged_return = false;
        for (const auto& [func, members] : func_bodies_) {
            (void)func;
            std::vector<size_t> rets;
            for (size_t b : members) {
                if (!live(b) || !blocks_[b].term.has_value()) continue;
                if (blocks_[b].term->kind == Term::Kind::Ret) rets.push_back(b);
            }
            if (rets.size() <= 1u) continue;
            const size_t ret_block = new_block_for(rets.front());
            Terminate(ret_block, Term::Ret());
            for (size_t r : rets) Terminate(r, Term::Br(ret_block));
            ++changes;
            merged_return = true;
            break;
        }
        if (merged_return) continue;
        bool acted = false;
        for (const auto& [func, members] : func_bodies_) {
            // Copied out of the range binding so the lambdas below capture a
            // plain value (structured bindings are awkward to capture).
            const uint32_t body_func = func;
            const std::vector<LoopInfo> loops = compute_loops(members);
            for (const LoopInfo& loop : loops) {
                if (loop.latches.size() <= 1u) continue;
                // 2. One latch: a fresh block joins the values every old latch
                // handed the header and becomes the header's only back edge.
                const size_t header = loop.header;
                const size_t latch = new_block_for(header);
                const std::vector<uint32_t> header_phis = blocks_[header].phis;
                for (uint32_t pi : header_phis) {
                    if (pi >= insts_.size()) continue;
                    const Ty hty = insts_[pi].ty;
                    const V np = EmitPhi(latch, hty);
                    std::vector<std::pair<V, size_t>> np_in;
                    std::vector<std::pair<V, size_t>> kept;
                    for (const auto& [v, pred] : insts_[pi].phi_in) {
                        if (in_vec(loop.latches, pred)) {
                            np_in.emplace_back(v, pred);
                        } else {
                            kept.emplace_back(v, pred);
                        }
                    }
                    for (size_t l : loop.latches) {
                        bool found = false;
                        for (const auto& [v, pred] : np_in) {
                            (void)v;
                            if (pred == l) found = true;
                        }
                        if (!found) np_in.emplace_back(Undef(hty), l);
                    }
                    kept.emplace_back(np, latch);
                    insts_[pi].phi_in = std::move(kept);
                    SetPhi(np, std::move(np_in));
                }
                Terminate(latch, Term::Br(header));
                for (size_t l : loop.latches) {
                    if (!live(l) || !blocks_[l].term.has_value()) continue;
                    const Term t = *blocks_[l].term;
                    if (t.kind == Term::Kind::Br) {
                        if (t.target == header) Terminate(l, Term::Br(latch));
                    } else if (t.kind == Term::Kind::CondBr) {
                        const bool a = t.target == header;
                        const bool b = t.false_target == header;
                        if (a && b) {
                            Terminate(l, Term::Br(latch));
                        } else if (a) {
                            Terminate(l, Term::CondBr(t.cond, latch, t.false_target));
                        } else if (b) {
                            Terminate(l, Term::CondBr(t.cond, t.target, latch));
                        }
                    }
                }
                ++changes;
                acted = true;
                break;
            }
            if (acted) break;
            for (const LoopInfo& loop : loops) {
                struct Edge {
                    size_t from = 0;
                    size_t to = 0;
                    bool false_arm = false;
                };
                std::vector<Edge> edges;
                for (size_t b : loop.body) {
                    if (!live(b) || !blocks_[b].term.has_value()) continue;
                    const Term& t = *blocks_[b].term;
                    if (t.kind == Term::Kind::Br) {
                        if (!in_vec(loop.body, t.target)) edges.push_back({b, t.target, false});
                    } else if (t.kind == Term::Kind::CondBr) {
                        if (!in_vec(loop.body, t.target)) edges.push_back({b, t.target, false});
                        if (!in_vec(loop.body, t.false_target)) {
                            edges.push_back({b, t.false_target, true});
                        }
                    }
                }
                {
                    std::vector<size_t> distinct;
                    for (const Edge& e : edges) {
                        if (std::find(distinct.begin(), distinct.end(), e.to) == distinct.end()) {
                            distinct.push_back(e.to);
                        }
                    }
                    if (distinct.size() <= 1u) continue;
                }
                // 3. One exit block.  First collect the values defined inside
                // the loop and read outside it, and the values the target phis
                // take along each exit edge, from the graph as it stands.
                std::unordered_map<uint32_t, size_t> def_block;
                for (size_t b : loop.body) {
                    for (uint32_t pi : blocks_[b].phis) def_block.emplace(pi, b);
                    for (uint32_t id : blocks_[b].body) def_block.emplace(id, b);
                }
                const std::vector<Edge> original_edges = edges;
                std::unordered_set<uint32_t> live_out;
                std::vector<uint8_t> is_loop_block(blocks_.size(), 0u);
                for (size_t b : loop.body) {
                    if (b < is_loop_block.size()) is_loop_block[b] = 1u;
                }
                for (size_t b = 0; b < blocks_.size(); ++b) {
                    if (!live(b) || b >= is_loop_block.size() || is_loop_block[b] != 0u) continue;
                    auto note = [&](V v) {
                        if (v.kind == V::Kind::Inst && def_block.find(v.id) != def_block.end()) {
                            live_out.insert(v.id);
                        }
                    };
                    const BlockDef& blk = blocks_[b];
                    for (uint32_t id : blk.body) {
                        if (id >= insts_.size()) continue;
                        for (const V& a : insts_[id].args) note(a);
                    }
                    for (uint32_t pi : blk.phis) {
                        if (pi >= insts_.size()) continue;
                        for (const auto& [v, pred] : insts_[pi].phi_in) {
                            if (pred < is_loop_block.size() && is_loop_block[pred] != 0u) {
                                continue;  // handled by the target phis below
                            }
                            note(v);
                        }
                    }
                    if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr) {
                        note(blk.term->cond);
                    }
                }
                // Reachability stays inside this function body: rooted at the
                // body's own entry block and walking only that body's live
                // blocks, so a sibling body is never reached or counted as
                // dominated from this one.
                const size_t body_entry = members.empty() ? SIZE_MAX : members.front();
                auto in_body = [&](size_t b) {
                    for (const auto& [f, list] : func_bodies_) {
                        if (f != body_func) continue;
                        return std::find(list.begin(), list.end(), b) != list.end();
                    }
                    return false;
                };
                auto dominates_block = [&](size_t defb, size_t at) {
                    if (defb == at) return true;
                    if (body_entry == SIZE_MAX || !live(body_entry) ||
                        !in_body(body_entry) || !in_body(at) || !live(at) ||
                        !in_body(defb)) {
                        return false;
                    }
                    std::vector<uint8_t> seen(blocks_.size(), 0u);
                    std::vector<size_t> work{body_entry};
                    seen[body_entry] = 1u;
                    while (!work.empty()) {
                        const size_t x = work.back();
                        work.pop_back();
                        if (x == defb) continue;
                        for (size_t s : succs_of(x)) {
                            if (s >= seen.size() || seen[s] || !in_body(s) ||
                                !live(s)) {
                                continue;
                            }
                            seen[s] = 1u;
                            work.push_back(s);
                        }
                    }
                    return at < seen.size() && seen[at] == 0u;
                };
                // Distinct targets and which exit edges go there.
                std::vector<size_t> targets;
                std::vector<size_t> target_of_edge;
                for (const Edge& e : edges) {
                    size_t ti = 0;
                    for (; ti < targets.size(); ++ti) {
                        if (targets[ti] == e.to) break;
                    }
                    if (ti == targets.size()) targets.push_back(e.to);
                    target_of_edge.push_back(ti);
                }
                const size_t exit_block = new_block_for(loop.header);
                // Redirect each exit edge, splitting a conditional branch whose
                // two arms both leave the loop into two trampoline blocks so no
                // block is the predecessor of the exit block twice.
                std::vector<size_t> pred_of_edge(edges.size(), 0);
                std::map<size_t, std::vector<size_t>> by_source;
                for (size_t i = 0; i < edges.size(); ++i) by_source[edges[i].from].push_back(i);
                for (const auto& [from, list] : by_source) {
                    if (list.size() >= 2u) {
                        std::vector<size_t> tramp;
                        for (size_t k = 0; k < list.size(); ++k) {
                            const size_t t = new_block_for(from);
                            Terminate(t, Term::Br(exit_block));
                            tramp.push_back(t);
                            pred_of_edge[list[k]] = t;
                        }
                        const Term t = *blocks_[from].term;
                        if (t.kind == Term::Kind::CondBr && tramp.size() >= 2u) {
                            Terminate(from, Term::CondBr(t.cond, tramp[0], tramp[1]));
                        }
                    } else {
                        const size_t i = list.front();
                        const Edge& e = edges[i];
                        pred_of_edge[i] = from;
                        const Term t = *blocks_[from].term;
                        if (t.kind == Term::Kind::Br) {
                            Terminate(from, Term::Br(exit_block));
                        } else if (t.kind == Term::Kind::CondBr) {
                            if (e.false_arm) {
                                Terminate(from, Term::CondBr(t.cond, t.target, exit_block));
                            } else {
                                Terminate(from, Term::CondBr(t.cond, exit_block, t.false_target));
                            }
                        }
                    }
                }
                // Selector phi and dispatch chain back to the old targets.
                std::vector<size_t> target_pred(targets.size(), exit_block);
                V sel{};
                if (targets.size() > 1u) {
                    sel = EmitPhi(exit_block, Int(32));
                    std::vector<std::pair<V, size_t>> sel_in;
                    for (size_t i = 0; i < edges.size(); ++i) {
                        sel_in.emplace_back(I32(static_cast<uint32_t>(target_of_edge[i])),
                                            pred_of_edge[i]);
                    }
                    SetPhi(sel, std::move(sel_in));
                    size_t cur = exit_block;
                    for (size_t ti = 0; ti + 1u < targets.size(); ++ti) {
                        const size_t next = new_block_for(loop.header);
                        const V c = EmitCmp(cur, pred::kEq, sel, I32(static_cast<uint32_t>(ti)));
                        Terminate(cur, Term::CondBr(c, targets[ti], next));
                        target_pred[ti] = cur;
                        cur = next;
                    }
                    Terminate(cur, Term::Br(targets.back()));
                    target_pred[targets.size() - 1u] = cur;
                } else {
                    Terminate(exit_block, Term::Br(targets.front()));
                }
                // Values live out of the loop get a phi in the exit block; the
                // value is passed from an edge when the definition dominates
                // that edge's source block, undef otherwise.
                std::unordered_map<uint32_t, V> out_phi;
                for (uint32_t id : live_out) {
                    if (id >= insts_.size()) continue;
                    const Ty ty = insts_[id].ty;
                    const V phi = EmitPhi(exit_block, ty);
                    std::vector<std::pair<V, size_t>> in;
                    const size_t defb = def_block[id];
                    for (size_t i = 0; i < edges.size(); ++i) {
                        const V val =
                            dominates_block(defb, edges[i].from) ? V::Inst(id) : Undef(ty);
                        in.emplace_back(val, pred_of_edge[i]);
                    }
                    SetPhi(phi, std::move(in));
                    out_phi.emplace(id, phi);
                }
                // Target phis: all incoming edges that left the loop are joined
                // by a phi in the exit block, and the target names the exit
                // block's dispatch once.
                for (size_t ti = 0; ti < targets.size(); ++ti) {
                    const size_t target = targets[ti];
                    if (!live(target)) continue;
                    const std::vector<uint32_t> target_phis = blocks_[target].phis;
                    for (uint32_t pi : target_phis) {
                        if (pi >= insts_.size()) continue;
                        std::vector<std::pair<V, size_t>> exits;
                        std::vector<std::pair<V, size_t>> other;
                        for (const auto& [v, pred] : insts_[pi].phi_in) {
                            bool from_loop = false;
                            for (size_t i = 0; i < original_edges.size(); ++i) {
                                if (target_of_edge[i] == ti && original_edges[i].from == pred) {
                                    from_loop = true;
                                    break;
                                }
                            }
                            if (from_loop) {
                                exits.emplace_back(v, pred);
                            } else {
                                other.emplace_back(v, pred);
                            }
                        }
                        if (exits.empty()) continue;
                        const Ty ty = insts_[pi].ty;
                        const V merge = EmitPhi(exit_block, ty);
                        std::vector<std::pair<V, size_t>> merge_in;
                        for (size_t i = 0; i < edges.size(); ++i) {
                            V val = Undef(ty);
                            if (target_of_edge[i] == ti) {
                                for (const auto& [v, pred] : exits) {
                                    if (pred == edges[i].from) {
                                        val = v;
                                        break;
                                    }
                                }
                            }
                            merge_in.emplace_back(val, pred_of_edge[i]);
                        }
                        SetPhi(merge, std::move(merge_in));
                        other.emplace_back(merge, target_pred[ti]);
                        insts_[pi].phi_in = std::move(other);
                    }
                }
                // Rewrite the remaining outside uses of loop-defined values to
                // the exit block's phi.
                if (!out_phi.empty()) {
                    for (size_t b = 0; b < blocks_.size(); ++b) {
                        if (!live(b) || b == exit_block) continue;
                        if (b < is_loop_block.size() && is_loop_block[b] != 0u) continue;
                        auto fix = [&](V& v) {
                            if (v.kind != V::Kind::Inst) return;
                            const auto it = out_phi.find(v.id);
                            if (it != out_phi.end()) v = it->second;
                        };
                        for (uint32_t pi : blocks_[b].phis) {
                            if (pi >= insts_.size()) continue;
                            for (auto& [v, pred] : insts_[pi].phi_in) {
                                (void)pred;
                                fix(v);
                            }
                        }
                        for (uint32_t id : blocks_[b].body) {
                            if (id >= insts_.size()) continue;
                            for (V& a : insts_[id].args) fix(a);
                        }
                        if (blocks_[b].term.has_value() &&
                            blocks_[b].term->kind == Term::Kind::CondBr) {
                            fix(blocks_[b].term->cond);
                        }
                    }
                }
                ++changes;
                acted = true;
                break;
            }
            if (acted) break;
        }
        if (!acted) break;
    }
    if (report != nullptr) {
        *report = LoopShapeReport{};
        for (size_t b = 0; b < blocks_.size(); ++b) {
            if (!live(b) || !blocks_[b].term.has_value()) continue;
            if (blocks_[b].term->kind == Term::Kind::Ret) ++report->return_blocks;
        }
        for (const auto& [func, members] : func_bodies_) {
            (void)func;
            const std::vector<LoopInfo> loops = compute_loops(members);
            report->loops += static_cast<uint32_t>(loops.size());
            for (const LoopInfo& loop : loops) {
                if (loop.latches.size() > 1u) ++report->loops_with_multiple_latches;
                std::vector<size_t> exit_targets;
                for (size_t b : loop.body) {
                    if (!live(b) || !blocks_[b].term.has_value()) continue;
                    const Term& t = *blocks_[b].term;
                    auto note = [&](size_t to) {
                        if (in_vec(loop.body, to)) return;
                        if (std::find(exit_targets.begin(), exit_targets.end(), to) ==
                            exit_targets.end()) {
                            exit_targets.push_back(to);
                        }
                    };
                    if (t.kind == Term::Kind::Br) {
                        note(t.target);
                    } else if (t.kind == Term::Kind::CondBr) {
                        note(t.target);
                        note(t.false_target);
                    }
                }
                if (exit_targets.size() > 1u) ++report->loops_with_multiple_exits;
            }
        }
    }
    return changes;
}

// ---------------------------------------------------------------------------
// Issue #644: the RDNA 2 driver hazard gates that rewrite the module
//
// Two of the four gates change the bitcode the lifter writes. Neither runs
// unless its gate bit is set, so every gate off leaves the module byte for byte
// what the tree emitted before the gates existed.
// ---------------------------------------------------------------------------

size_t BitcodeModule::UnifyPixelDiscardExits() {
    // The pixel program's null target lowers to `dx.op.discard(82, cond)`.
    uint32_t discard_func = UINT32_MAX;
    for (uint32_t f = 0; f < funcs_.size(); ++f) {
        if (funcs_[f].name == "dx.op.discard") {
            discard_func = f;
            break;
        }
    }
    if (discard_func == UINT32_MAX) return 0;
    auto live = [&](size_t b) {
        return b < blocks_.size() && (b >= dropped_.size() || dropped_[b] == 0u);
    };
    // A discard call is eligible when it is the last body instruction of a
    // return block: nothing observable runs after it on that exit path.
    std::vector<size_t> returns;
    std::vector<std::pair<size_t, uint32_t>> sites;  // block, call instruction id
    for (size_t b = 0; b < blocks_.size(); ++b) {
        if (!live(b) || !blocks_[b].term.has_value() ||
            blocks_[b].term->kind != Term::Kind::Ret) {
            continue;
        }
        returns.push_back(b);
        if (blocks_[b].body.empty()) continue;
        const uint32_t last = blocks_[b].body.back();
        if (last >= insts_.size()) continue;
        const InstDef& in = insts_[last];
        if (in.kind != InstDef::Kind::Call || in.u32 != discard_func || in.args.size() < 2u) {
            continue;
        }
        sites.emplace_back(b, last);
    }
    if (returns.size() < 2u || sites.empty()) return 0;

    func_bodies_ = FunctionBodies();
    const size_t exit = NewBlock();
    for (auto& [func, members] : func_bodies_) {
        (void)func;
        if (std::find(members.begin(), members.end(), returns.front()) != members.end()) {
            members.push_back(exit);
            break;
        }
    }

    // The shared exit block's condition: one incoming per return block, the
    // discard condition an eligible site hands over and false for a return path
    // that discards nothing.
    const V condition = EmitPhi(exit, Int(1));
    std::vector<std::pair<V, size_t>> incoming;
    for (const size_t b : returns) {
        V value = Bool(false);
        for (const auto& [site_block, call_id] : sites) {
            if (site_block == b) {
                value = insts_[call_id].args[1];
                break;
            }
        }
        incoming.emplace_back(value, b);
    }
    SetPhi(condition, std::move(incoming));

    for (const auto& [site_block, call_id] : sites) {
        (void)call_id;
        blocks_[site_block].body.pop_back();
    }
    for (const size_t b : returns) Terminate(b, Term::Br(exit));
    EmitCall(exit, V::Func(discard_func), {I32(82), condition});
    Terminate(exit, Term::Ret());
    return sites.size();
}

size_t BitcodeModule::FoldRepeatedCountTest() {
    auto live = [&](size_t b) {
        return b < blocks_.size() && (b >= dropped_.size() || dropped_[b] == 0u);
    };
    const size_t block_count = blocks_.size();

    // Predecessors of every live block, each listed once.
    std::vector<std::vector<size_t>> preds(block_count);
    for (size_t b = 0; b < block_count; ++b) {
        if (!live(b) || !blocks_[b].term.has_value()) continue;
        const Term& t = *blocks_[b].term;
        auto add = [&](size_t target) {
            if (target >= block_count || !live(target)) return;
            if (std::find(preds[target].begin(), preds[target].end(), b) == preds[target].end()) {
                preds[target].push_back(b);
            }
        };
        if (t.kind == Term::Kind::Br) {
            add(t.target);
        } else if (t.kind == Term::Kind::CondBr) {
            add(t.target);
            add(t.false_target);
        }
    }

    auto int_const_of = [&](V v, uint64_t& out) -> bool {
        if (v.kind != V::Kind::Const || v.id >= consts_.size()) return false;
        const ConstDef& c = consts_[v.id];
        if (c.kind != ConstDef::Kind::Int) return false;
        if (types_[c.ty.id].kind != TypeDef::Kind::Int) return false;
        out = static_cast<uint64_t>(c.iv);
        return true;
    };
    const auto is_int_compare = [&](uint32_t id) -> bool {
        if (id >= insts_.size()) return false;
        const InstDef& in = insts_[id];
        return in.kind == InstDef::Kind::Cmp && (in.sub == pred::kEq || in.sub == pred::kNe) &&
               in.args.size() == 2u;
    };

    // Every integer compare against a constant that any live block holds, so a
    // candidate join can ask whether the same test is made somewhere else.
    std::vector<std::pair<uint32_t, uint64_t>> compares;
    for (size_t b = 0; b < block_count; ++b) {
        if (!live(b)) continue;
        for (uint32_t id : blocks_[b].body) {
            if (!is_int_compare(id)) continue;
            uint64_t value = 0;
            if (int_const_of(insts_[id].args[0], value) ||
                int_const_of(insts_[id].args[1], value)) {
                compares.emplace_back(id, value);
            }
        }
    }

    size_t folded = 0;
    for (size_t j = 0; j < block_count; ++j) {
        if (!live(j) || preds[j].size() < 2u) continue;
        if (blocks_[j].body.size() != 1u || !blocks_[j].term.has_value()) continue;
        const Term& term = *blocks_[j].term;
        if (term.kind != Term::Kind::CondBr) continue;
        if (term.target == term.false_target || term.target >= block_count ||
            term.false_target >= block_count) {
            continue;
        }
        const size_t compare_id = blocks_[j].body.front();
        if (term.cond.kind != V::Kind::Inst || term.cond.id != compare_id) continue;
        if (!is_int_compare(static_cast<uint32_t>(compare_id))) continue;
        const InstDef& cmp = insts_[compare_id];
        uint32_t phi_id = UINT32_MAX;
        for (const V& arg : cmp.args) {
            if (arg.kind != V::Kind::Inst) continue;
            if (std::find(blocks_[j].phis.begin(), blocks_[j].phis.end(), arg.id) !=
                blocks_[j].phis.end()) {
                phi_id = arg.id;
                    break;
            }
        }
        if (phi_id == UINT32_MAX) continue;
        // The constant the join compares the phi against is the other operand.
        const V constant_operand = cmp.args[0].kind == V::Kind::Inst ? cmp.args[1] : cmp.args[0];
        uint64_t constant = 0;
        if (!int_const_of(constant_operand, constant)) continue;
        // The repeated test: the module compares against the same constant
        // somewhere other than this block.
        bool repeated = false;
        for (const auto& [other_id, other_value] : compares) {
            if (other_id != compare_id && other_value == constant) {
                repeated = true;
                break;
            }
        }
        if (!repeated) continue;
        // No other block may read this join's phis: a bypassed edge must not
        // leave an instruction naming a value its path no longer computes.
        bool phi_escapes = false;
        for (size_t b = 0; b < block_count && !phi_escapes; ++b) {
            if (!live(b) || b == j) continue;
            auto names_phi = [&](V v) {
                return v.kind == V::Kind::Inst &&
                       std::find(blocks_[j].phis.begin(), blocks_[j].phis.end(), v.id) !=
                           blocks_[j].phis.end();
            };
            for (uint32_t id : blocks_[b].body) {
                for (const V& a : insts_[id].args) {
                    if (names_phi(a)) phi_escapes = true;
                }
            }
            for (uint32_t pi : blocks_[b].phis) {
                for (const auto& [v, pred] : insts_[pi].phi_in) {
                    (void)pred;
                    if (names_phi(v)) phi_escapes = true;
                }
            }
            if (blocks_[b].term.has_value() && blocks_[b].term->kind == Term::Kind::CondBr &&
                names_phi(blocks_[b].term->cond)) {
                phi_escapes = true;
            }
        }
        if (phi_escapes) continue;
        const bool equal = cmp.sub == pred::kEq;

        struct Edge {
            size_t from = 0;
            size_t to = 0;
        };
        std::vector<Edge> edges;
        for (const size_t p : preds[j]) {
            bool found = false;
            V incoming{};
            for (const auto& [v, pred_block] : insts_[phi_id].phi_in) {
                if (pred_block == p) {
                    incoming = v;
                    found = true;
                    break;
                }
            }
            if (!found) continue;
            uint64_t incoming_const = 0;
            if (!int_const_of(incoming, incoming_const)) continue;
            const bool outcome = equal ? (incoming_const == constant) : (incoming_const != constant);
            const size_t destination = outcome ? term.target : term.false_target;
            if (destination == j || !live(destination)) continue;
            if (!blocks_[destination].phis.empty()) continue;
            edges.push_back({p, destination});
        }
        if (edges.empty()) continue;
        // The join has to stay reachable from what is left of it; bypassing
        // every predecessor would leave a block nothing enters.
        if (edges.size() >= preds[j].size()) continue;

        for (const Edge& edge : edges) {
            const size_t p = edge.from;
            if (!blocks_[p].term.has_value()) continue;
            const Term t = *blocks_[p].term;
            if (t.kind == Term::Kind::Br) {
                if (t.target == j) Terminate(p, Term::Br(edge.to));
            } else if (t.kind == Term::Kind::CondBr) {
                const bool a = t.target == j;
                const bool b = t.false_target == j;
                if (a && b) {
                    Terminate(p, Term::Br(edge.to));
                } else if (a) {
                    if (edge.to == t.false_target) {
                        Terminate(p, Term::Br(t.false_target));
                    } else {
                        Terminate(p, Term::CondBr(t.cond, edge.to, t.false_target));
                    }
                } else if (b) {
                    if (edge.to == t.target) {
                        Terminate(p, Term::Br(t.target));
                    } else {
                        Terminate(p, Term::CondBr(t.cond, t.target, edge.to));
                    }
                }
            }
            for (uint32_t pi : blocks_[j].phis) {
                if (pi >= insts_.size()) continue;
                auto& phi_in = insts_[pi].phi_in;
                phi_in.erase(std::remove_if(phi_in.begin(), phi_in.end(),
                                            [&](const std::pair<V, size_t>& entry) {
                                                return entry.second == p;
                                            }),
                             phi_in.end());
            }
            ++folded;
        }
    }
    return folded;
}

size_t BitcodeModule::SweepUnusedDeclarations() {
    // The use count of every function, read off the instructions the module
    // would still write: the phis and body entries of the blocks the fixpoint
    // did not drop, the ones it did not fold away, the condition a live
    // terminator reads, and the callee of every live call.  Metadata values
    // count as uses too, so a declaration a module-level node still names is
    // never swept under a caller that reads it there.
    std::vector<uint32_t> uses(funcs_.size(), 0u);
    auto mark = [&](V v) {
        if (v.kind == V::Kind::Func && v.id < uses.size()) ++uses[v.id];
    };
    auto folded = [&](uint32_t id) {
        return id < folded_.size() && folded_[id] != 0u;
    };
    for (size_t b = 0; b < blocks_.size(); ++b) {
        if (b < dropped_.size() && dropped_[b] != 0u) continue;
        const BlockDef& blk = blocks_[b];
        for (uint32_t pi : blk.phis) {
            if (pi >= insts_.size() || folded(pi)) continue;
            for (const auto& [v, _] : insts_[pi].phi_in) mark(v);
        }
        for (uint32_t id : blk.body) {
            if (id >= insts_.size() || folded(id)) continue;
            const InstDef& inst = insts_[id];
            if (inst.kind == InstDef::Kind::Call && inst.u32 < funcs_.size()) {
                mark(V::Func(inst.u32));
            }
            for (const V& a : inst.args) mark(a);
        }
        if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr) {
            mark(blk.term->cond);
        }
    }
    for (const auto& m : mds_) {
        if (m.kind == MdDef::Kind::Value) mark(m.val);
    }

    // The survivors keep their relative order so the writer's value numbering
    // stays dense; every function with a body stays whatever its use count is.
    std::vector<uint32_t> remap(funcs_.size(), UINT32_MAX);
    std::vector<FuncDef> kept;
    kept.reserve(funcs_.size());
    for (size_t i = 0; i < funcs_.size(); ++i) {
        if (!funcs_[i].body && uses[i] == 0u) continue;
        remap[i] = static_cast<uint32_t>(kept.size());
        kept.push_back(funcs_[i]);
    }
    if (kept.size() == funcs_.size()) return 0u;
    const size_t removed = funcs_.size() - kept.size();
    funcs_ = std::move(kept);

    auto remap_v = [&](V& v) {
        if (v.kind == V::Kind::Func && v.id < remap.size() && remap[v.id] != UINT32_MAX) {
            v.id = remap[v.id];
        }
    };
    // Only the instructions that are still live in a block carry a function
    // reference the writer will emit: a dropped block or a folded instruction
    // keeps a stale index, and rewriting it would either walk past the shortened
    // function table or touch a value nothing reads again.
    auto remap_inst = [&](uint32_t id) {
        if (id >= insts_.size()) return;
        InstDef& inst = insts_[id];
        if (inst.kind == InstDef::Kind::Call && inst.u32 < remap.size() &&
            remap[inst.u32] != UINT32_MAX) {
            inst.u32 = remap[inst.u32];
        }
        for (V& a : inst.args) remap_v(a);
        for (auto& [v, _] : inst.phi_in) remap_v(v);
    };
    for (size_t b = 0; b < blocks_.size(); ++b) {
        if (b < dropped_.size() && dropped_[b] != 0u) continue;
        BlockDef& blk = blocks_[b];
        for (uint32_t pi : blk.phis) remap_inst(pi);
        for (uint32_t id : blk.body) remap_inst(id);
        if (blk.term.has_value() && blk.term->kind == Term::Kind::CondBr) {
            remap_v(blk.term->cond);
        }
    }
    for (auto& m : mds_) {
        if (m.kind == MdDef::Kind::Value) remap_v(m.val);
    }
    for (auto& [func, _] : func_bodies_) {
        if (func < remap.size() && remap[func] != UINT32_MAX) func = remap[func];
    }
    return removed;
}

bool BitcodeModule::HasFunctionDeclaration(std::string_view name) const {
    for (const FuncDef& f : funcs_) {
        if (!f.body && f.name == name) return true;
    }
    return false;
}

size_t BitcodeModule::InstructionCount() const {
    size_t n = 0;
    for (size_t b = 0; b < blocks_.size(); ++b) {
        if (b < dropped_.size() && dropped_[b] != 0u) continue;
        n += blocks_[b].phis.size() + blocks_[b].body.size();
    }
    return n;
}

size_t BitcodeModule::BlockCount() const {
    size_t n = 0;
    for (size_t b = 0; b < blocks_.size(); ++b) {
        if (b < dropped_.size() && dropped_[b] != 0u) continue;
        ++n;
    }
    return n;
}

bool BitcodeModule::UsesScalar(bool double_wanted, uint32_t int_bits) const {
    auto match = [&](Ty t) -> bool {
        if (t.id >= types_.size()) return false;
        const TypeDef& d = types_[t.id];
        if (double_wanted) return d.kind == TypeDef::Kind::Double;
        return d.kind == TypeDef::Kind::Int && d.a == int_bits;
    };
    auto scans = [&](uint32_t id) -> bool {
        if (id >= insts_.size()) return false;
        const InstDef& inst = insts_[id];
        if (match(inst.ty)) return true;
        for (const V& arg : inst.args) {
            // A function is carried as a pointer; asking the module for its type
            // is not what this test is about.
            if (arg.kind == V::Kind::Func) continue;
            if (match(TypeOf(arg))) return true;
        }
        return false;
    };
    for (size_t b = 0; b < blocks_.size(); ++b) {
        if (b < dropped_.size() && dropped_[b] != 0u) continue;
        for (uint32_t id : blocks_[b].phis) {
            if (scans(id)) return true;
        }
        for (uint32_t id : blocks_[b].body) {
            if (scans(id)) return true;
        }
    }
    return false;
}

bool BitcodeModule::UsesInt64() const { return UsesScalar(false, 64u); }

bool BitcodeModule::UsesDouble() const { return UsesScalar(true, 0u); }

bool BitcodeModule::UsesWaveOps() const {
    for (size_t b = 0; b < blocks_.size(); ++b) {
        if (b < dropped_.size() && dropped_[b] != 0u) continue;
        for (const uint32_t id : blocks_[b].body) {
            if (id >= insts_.size()) continue;
            const InstDef& inst = insts_[id];
            if (inst.kind != InstDef::Kind::Call || inst.u32 >= funcs_.size()) continue;
            const std::string& name = funcs_[inst.u32].name;
            if (name.rfind("dx.op.wave", 0) == 0) return true;
        }
    }
    return false;
}

bool BitcodeModule::UsesTypedUavLoad() const {
    for (size_t b = 0; b < blocks_.size(); ++b) {
        if (b < dropped_.size() && dropped_[b] != 0u) continue;
        for (const uint32_t id : blocks_[b].body) {
            if (id >= insts_.size() || (id < folded_.size() && folded_[id] != 0u)) continue;
            const InstDef& inst = insts_[id];
            if (inst.kind != InstDef::Kind::Call || inst.u32 >= funcs_.size()) continue;
            const std::string& name = funcs_[inst.u32].name;
            if (name.rfind("dx.op.textureLoad", 0) != 0) continue;
            if (inst.args.size() <= 2u || inst.args[2].kind != V::Kind::Const) continue;
            const uint32_t cid = inst.args[2].id;
            if (cid < consts_.size() && consts_[cid].kind == ConstDef::Kind::Undef) return true;
        }
    }
    return false;
}

bool BitcodeModule::UsesDoubleExtensions() const {
    auto is_double = [&](Ty t) -> bool {
        return t.id < types_.size() && types_[t.id].kind == TypeDef::Kind::Double;
    };
    // The use of the type comes first (the result or any operand), then the
    // opcodes the 11.1 extension is collected for.
    auto match = [&](const InstDef& inst) -> bool {
        bool doubles = is_double(inst.ty);
        if (!doubles) {
            for (const V& arg : inst.args) {
                if (arg.kind == V::Kind::Func) continue;
                if (is_double(TypeOf(arg))) {
                    doubles = true;
                    break;
                }
            }
        }
        if (!doubles) return false;
        if (inst.kind == InstDef::Kind::Bin) {
            return static_cast<Bin>(inst.sub) == Bin::SDiv;  // a double division
        }
        if (inst.kind == InstDef::Kind::Cast) {
            const Cast cast = static_cast<Cast>(inst.sub);
            return cast == Cast::FpToUi || cast == Cast::FpToSi || cast == Cast::UiToFp ||
                   cast == Cast::SiToFp;
        }
        return false;
    };
    for (size_t b = 0; b < blocks_.size(); ++b) {
        if (b < dropped_.size() && dropped_[b] != 0u) continue;
        for (uint32_t id : blocks_[b].phis) {
            if (id >= folded_.size() || folded_[id] == 0u) {
                if (id < insts_.size() && match(insts_[id])) return true;
            }
        }
        for (uint32_t id : blocks_[b].body) {
            if (id >= folded_.size() || folded_[id] == 0u) {
                if (id < insts_.size() && match(insts_[id])) return true;
            }
        }
    }
    return false;
}

std::vector<uint8_t> BitcodeModule::Write() const {
    BitcodeWriter w;
    static constexpr uint8_t kMagic[4] = {'B', 'C', 0xC0, 0xDE};
    w.Bytes(kMagic, 4);
    w.Enter(kModuleBlock, 3);
    w.Record(1, {1});

    w.Enter(kParamAttrGroupBlock, 3);
    struct AttrGroup {
        uint64_t id;
        std::vector<uint64_t> kinds;
    };
    const AttrGroup groups[4] = {
        {1, {18, 20}},
        {2, {18}},
        {3, {18, 21}},
        {4, {12, 18}},
    };
    for (const auto& g : groups) {
        std::vector<uint64_t> r = {g.id, 0xFFFFFFFFULL};
        for (uint64_t k : g.kinds) {
            r.push_back(0);
            r.push_back(k);
        }
        w.Record(3, r);
    }
    w.Exit();

    w.Enter(kParamAttrBlock, 3);
    for (uint64_t id = 1; id <= 4; ++id) {
        w.Record(2, {id});
    }
    w.Exit();

    w.Enter(kTypeBlock, 4);
    w.Record(1, {types_.size()});
    for (const auto& t : types_) {
        switch (t.kind) {
            case TypeDef::Kind::Void: w.Record(2, {}); break;
            case TypeDef::Kind::Float: w.Record(3, {}); break;
            case TypeDef::Kind::Double: w.Record(4, {}); break;
            case TypeDef::Kind::Int: w.Record(7, {t.a}); break;
            case TypeDef::Kind::Ptr: w.Record(8, {t.a, t.b}); break;
            case TypeDef::Kind::Array: w.Record(11, {t.a, t.b}); break;
            case TypeDef::Kind::Struct: {
                std::vector<uint64_t> r = {0};
                for (Ty f : t.elems) r.push_back(f.id);
                if (t.name.has_value()) {
                    std::vector<uint64_t> nm;
                    AppendChars(nm, *t.name);
                    w.Record(19, nm);
                    w.Record(20, r);
                } else {
                    w.Record(18, r);
                }
                break;
            }
            case TypeDef::Kind::Func: {
                std::vector<uint64_t> r = {0, t.a};
                for (Ty p : t.elems) r.push_back(p.id);
                w.Record(21, r);
                break;
            }
        }
    }
    w.Exit();

    {
        std::vector<uint64_t> triple;
        AppendChars(triple, "dxil-ms-dx");
        w.Record(2, triple);
        std::vector<uint64_t> dl;
        AppendChars(dl, "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64");
        w.Record(3, dl);
    }

    const uint64_t first_const = globals_.size() + funcs_.size();
    for (const auto& g : globals_) {
        const uint64_t constant = g.init.has_value() ? 1ULL : 0ULL;
        const uint64_t init = g.init.has_value() ? (first_const + *g.init + 1ULL) : 0ULL;
        const uint64_t linkage = g.init.has_value() ? 3ULL : 0ULL;
        w.Record(7, {g.ty.id, (static_cast<uint64_t>(g.space) << 2) | 2ULL | constant, init, linkage, 3, 0});
    }
    for (const auto& f : funcs_) {
        const uint64_t attr = f.attr.has_value() ? static_cast<uint64_t>(*f.attr) : 0ULL;
        w.Record(8, {f.ty.id, 0, f.body ? 0ULL : 1ULL, 0, attr, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    }

    const uint32_t num_globals = static_cast<uint32_t>(globals_.size());
    const uint32_t funcs_base = num_globals + static_cast<uint32_t>(funcs_.size());

    w.Enter(kConstantsBlock, 4);
    std::optional<Ty> cur_ty;
    for (const auto& c : consts_) {
        if (!cur_ty.has_value() || *cur_ty != c.ty) {
            w.Record(1, {c.ty.id});
            cur_ty = c.ty;
        }
        switch (c.kind) {
            case ConstDef::Kind::Undef: w.Record(3, {}); break;
            case ConstDef::Kind::Int: w.Record(4, {SignedVbr(c.iv)}); break;
            case ConstDef::Kind::Float: w.Record(6, {c.fv}); break;
            case ConstDef::Kind::Aggregate: {
                std::vector<uint64_t> r;
                r.reserve(c.agg.size());
                for (uint32_t idx : c.agg) r.push_back(funcs_base + idx);
                w.Record(7, r);
                break;
            }
        }
    }
    w.Exit();

    const std::vector<bool> live = ComputeLive();

    auto succs = [&](size_t b) -> std::vector<size_t> {
        if (!blocks_[b].term.has_value()) return {};
        const auto& t = *blocks_[b].term;
        if (t.kind == Term::Kind::Br) return {t.target};
        if (t.kind == Term::Kind::CondBr) return {t.target, t.false_target};
        return {};
    };

    std::vector<size_t> post;
    if (!blocks_.empty()) {
        std::vector<bool> seen(blocks_.size(), false);
        std::vector<std::pair<size_t, size_t>> st = {{0, 0}};
        seen[0] = true;
        while (!st.empty()) {
            auto& top = st.back();
            auto s = succs(top.first);
            if (top.second < s.size()) {
                const size_t nxt = s[top.second++];
                if (!seen[nxt]) {
                    seen[nxt] = true;
                    st.emplace_back(nxt, 0);
                }
            } else {
                post.push_back(top.first);
                st.pop_back();
            }
        }
        std::reverse(post.begin(), post.end());
    }

    std::vector<std::vector<size_t>> preds(blocks_.size());
    for (size_t b : post) {
        for (size_t s : succs(b)) preds[s].push_back(b);
    }

    // One plan per function that has a body.  The blocks of one body only ever
    // branch to blocks of the same body, so the ordering, the folds and the
    // block indices below are all per body: a hull program's patch constant
    // function is emitted as its own block list, after the entry function's.
    struct BodyPlan {
        uint32_t func = 0;
        std::vector<size_t> layout;
        std::vector<std::optional<std::pair<size_t, size_t>>> fold;
        std::vector<uint64_t> pos;
    };
    std::vector<BodyPlan> plans;
    for (const auto& [func, members] : FunctionBodies()) {
        BodyPlan plan;
        plan.func = func;
        plan.fold.assign(blocks_.size(), std::nullopt);
        plan.pos.assign(blocks_.size(), UINT64_MAX);
        if (members.empty()) continue;
        // The post-order of this body alone, from its entry block.
        std::vector<size_t> body_post;
        {
            std::vector<bool> seen(blocks_.size(), false);
            std::vector<std::pair<size_t, size_t>> st = {{members.front(), 0}};
            seen[members.front()] = true;
            while (!st.empty()) {
                auto& top = st.back();
                auto s = succs(top.first);
                if (top.second < s.size()) {
                    const size_t nxt = s[top.second++];
                    if (!seen[nxt]) {
                        seen[nxt] = true;
                        st.emplace_back(nxt, 0);
                    }
                } else {
                    body_post.push_back(top.first);
                    st.pop_back();
                }
            }
            std::reverse(body_post.begin(), body_post.end());
        }
        for (size_t i = 0; i < body_post.size(); ++i) plan.pos[body_post[i]] = i;
        for (size_t b : body_post) {
            const auto& blk = blocks_[b];
            bool all_phis_dead = true;
            for (uint32_t pi : blk.phis) {
                if (live[pi]) {
                    all_phis_dead = false;
                    break;
                }
            }
            if (blk.term.has_value() && blk.term->kind == Term::Kind::Br &&
                all_phis_dead && blk.body.empty() && preds[b].size() == 1u) {
                const size_t h = blk.term->target;
                const size_t p = preds[b][0];
                auto ps = succs(p);
                if (plan.pos[h] < plan.pos[b] && std::find(ps.begin(), ps.end(), h) == ps.end()) {
                    plan.fold[b] = std::make_pair(p, h);
                }
            }
        }
        plan.layout.reserve(body_post.size());
        for (size_t b : body_post) {
            if (!plan.fold[b].has_value()) plan.layout.push_back(b);
        }
        std::fill(plan.pos.begin(), plan.pos.end(), UINT64_MAX);
        for (size_t i = 0; i < plan.layout.size(); ++i) plan.pos[plan.layout[i]] = i;
        plans.push_back(std::move(plan));
    }

    // A function's parameters occupy the first value slots of its body, ahead
    // of every instruction the body defines: a reader numbers the body's own
    // values from the module's count plus the parameter count, so the deltas an
    // instruction names are right only when both passes below start from that
    // same base.  A parameterless function starts where the module's values
    // end, which is what the single-entry layout has always written.
    auto param_count = [&](uint32_t func) -> uint32_t {
        const TypeDef& t = types_[funcs_[func].ty.id];
        return t.kind == TypeDef::Kind::Func ? static_cast<uint32_t>(t.elems.size()) : 0u;
    };

    const uint32_t base = funcs_base + static_cast<uint32_t>(consts_.size());
    // The function blocks have to be written in the order the functions are
    // declared in the module, because that is the order a reader pairs them
    // with: a body written under a later function's index would be attached to
    // whichever bodyless declaration comes next.
    std::sort(plans.begin(), plans.end(), [](const BodyPlan& a, const BodyPlan& b) {
        return a.func < b.func;
    });
    std::vector<uint32_t> ids(insts_.size(), UINT32_MAX);
    for (const auto& plan : plans) {
        // A function body's own values start where the module's do, past the
        // parameters the body is handed: the reader trims its value list back
        // to the module's size after every body, so two bodies number their
        // instructions from the same base.
        uint32_t next_id = base + param_count(plan.func);
        for (size_t bi : plan.layout) {
            const auto& blk = blocks_[bi];
            for (uint32_t pi : blk.phis) {
                if (live[pi] && !IsVoid(insts_[pi].ty)) ids[pi] = next_id++;
            }
            for (uint32_t ii : blk.body) {
                if (!IsVoid(insts_[ii].ty)) ids[ii] = next_id++;
            }
        }
    }

    auto abs_id = [&](V v) -> uint32_t {
        switch (v.kind) {
            case V::Kind::Global: return v.id;
            case V::Kind::Func: return num_globals + v.id;
            case V::Kind::Const: return funcs_base + v.id;
            case V::Kind::Inst:
                assert(ids[v.id] != UINT32_MAX);
                return ids[v.id];
        }
        return 0;
    };

    w.Enter(kMetadataBlock, 3);
    for (const auto& m : mds_) {
        if (m.kind == MdDef::Kind::Str) {
            std::vector<uint64_t> r;
            AppendChars(r, m.str);
            w.Record(1, r);
        } else if (m.kind == MdDef::Kind::Value) {
            w.Record(2, {m.ty.id, abs_id(m.val)});
        } else {
            std::vector<uint64_t> r;
            r.reserve(m.nodes.size());
            for (const auto& o : m.nodes) r.push_back(o.has_value() ? (o->id + 1ULL) : 0ULL);
            w.Record(3, r);
        }
    }
    for (const auto& [name, nodes] : named_mds_) {
        std::vector<uint64_t> nm;
        AppendChars(nm, name);
        w.Record(4, nm);
        std::vector<uint64_t> r;
        r.reserve(nodes.size());
        for (Md m : nodes) r.push_back(m.id);
        w.Record(10, r);
    }
    w.Exit();

    w.Enter(kMetadataBlock, 3);
    static constexpr const char* kMdKinds[] = {
        "dbg", "tbaa", "prof", "fpmath", "range", "tbaa.struct", "invariant.load",
        "alias.scope", "noalias", "nontemporal", "llvm.mem.parallel_loop_access",
        "nonnull", "dereferenceable", "dereferenceable_or_null",
    };
    for (size_t id = 0; id < std::size(kMdKinds); ++id) {
        std::vector<uint64_t> r = {id};
        AppendChars(r, kMdKinds[id]);
        w.Record(6, r);
    }
    w.Exit();

    w.Enter(kValueSymtabBlock, 4);
    size_t sym_idx = 0;
    for (const auto& g : globals_) {
        std::vector<uint64_t> r = {sym_idx++};
        AppendChars(r, g.name);
        w.Record(1, r);
    }
    for (const auto& f : funcs_) {
        std::vector<uint64_t> r = {sym_idx++};
        AppendChars(r, f.name);
        w.Record(1, r);
    }
    w.Exit();

    for (const auto& plan : plans) {
        if (plan.layout.empty()) continue;
        uint32_t inst_id = base + param_count(plan.func);
        const auto& layout = plan.layout;
        const auto& fold = plan.fold;
        const auto& pos = plan.pos;
        auto target = [&](size_t t) -> uint64_t {
            return fold[t].has_value() ? pos[fold[t]->second] : pos[t];
        };
        auto from = [&](size_t b) -> uint64_t {
            return fold[b].has_value() ? pos[fold[b]->first] : pos[b];
        };
        w.Enter(kFunctionBlock, 4);
        w.Record(1, {layout.size()});
        // The bitcode type id of the module's own i32, which an alloca's
        // element count is written against.
        uint64_t i32_ty_id = 0;
        for (size_t ti = 0; ti < types_.size(); ++ti) {
            if (types_[ti].kind == TypeDef::Kind::Int && types_[ti].a == 32u) {
                i32_ty_id = ti;
                break;
            }
        }
        std::vector<uint64_t> r;
        for (size_t bi : layout) {
            const auto& blk = blocks_[bi];
            auto emit_inst = [&](uint32_t ii) {
                const auto& inst = insts_[ii];
                auto rel = [&](V v) -> uint64_t {
                    const uint32_t a = abs_id(v);
                    assert(a < inst_id);
                    return static_cast<uint64_t>(inst_id - a);
                };
                switch (inst.kind) {
                    case InstDef::Kind::Bin:
                        w.Record(2, {rel(inst.args[0]), rel(inst.args[1]), inst.sub});
                        break;
                    case InstDef::Kind::Cast:
                        w.Record(3, {rel(inst.args[0]), inst.ty.id, inst.sub});
                        break;
                    case InstDef::Kind::Cmp:
                        w.Record(28, {rel(inst.args[0]), rel(inst.args[1]), inst.sub});
                        break;
                    case InstDef::Kind::Select:
                        w.Record(29, {rel(inst.args[1]), rel(inst.args[2]), rel(inst.args[0])});
                        break;
                    case InstDef::Kind::Extract:
                        w.Record(26, {rel(inst.args[0]), inst.u32});
                        break;
                    case InstDef::Kind::Call:
                        r.clear();
                        r.push_back(0);
                        r.push_back(1ULL << 15);
                        r.push_back(funcs_[inst.u32].ty.id);
                        r.push_back(rel(V::Func(inst.u32)));
                        for (const V& a : inst.args) r.push_back(rel(a));
                        w.Record(34, r);
                        break;
                    case InstDef::Kind::Phi:
                        r.clear();
                        r.push_back(inst.ty.id);
                        for (const auto& [v, b] : inst.phi_in) {
                            r.push_back(SignedVbr(static_cast<int64_t>(inst_id) - static_cast<int64_t>(abs_id(v))));
                            r.push_back(from(b));
                        }
                        w.Record(16, r);
                        break;
                    case InstDef::Kind::Gep:
                        r.clear();
                        r.push_back(0);
                        r.push_back(inst.aux_ty.id);
                        r.push_back(rel(inst.args[0]));
                        for (size_t ai = 1; ai < inst.args.size(); ++ai) r.push_back(rel(inst.args[ai]));
                        w.Record(43, r);
                        break;
                    case InstDef::Kind::Alloca:
                        // FUNC_CODE_INST_ALLOCA: [instty, opty, op, align].  The
                        // alignment record's low five bits are log2 of the
                        // alignment and bit 6 says the first field is the
                        // allocated type rather than the pointer type a slot of
                        // that type would have, which is what this writer emits.
                        r.clear();
                        r.push_back(inst.aux_ty.id);
                        r.push_back(i32_ty_id);
                        r.push_back(rel(inst.args[0]));
                        r.push_back(0x42u);  // explicit allocated type, log2(4)
                        w.Record(19, r);
                        break;
                    case InstDef::Kind::Load:
                        w.Record(20, {rel(inst.args[0]), inst.ty.id, 3, 0});
                        break;
                    case InstDef::Kind::Store:
                        w.Record(44, {rel(inst.args[0]), rel(inst.args[1]), 3, 0});
                        break;
                    case InstDef::Kind::AtomicRmw:
                        w.Record(38, {rel(inst.args[0]), rel(inst.args[1]), inst.sub, 0, 6, 1});
                        break;
                    case InstDef::Kind::CmpXchg:
                        w.Record(46, {rel(inst.args[0]), rel(inst.args[1]), rel(inst.args[2]), 0, 6, 1, 6, 0});
                        break;
                }
                if (!IsVoid(inst.ty)) ++inst_id;
            };
            for (uint32_t pi : blk.phis) {
                if (live[pi]) emit_inst(pi);
            }
            for (uint32_t ii : blk.body) emit_inst(ii);
            assert(blk.term.has_value());
            const auto& term = *blk.term;
            if (term.kind == Term::Kind::Ret) {
                w.Record(10, {});
            } else if (term.kind == Term::Kind::Br) {
                w.Record(11, {target(term.target)});
            } else {
                const uint32_t a = abs_id(term.cond);
                assert(a < inst_id);
                w.Record(11, {target(term.target), target(term.false_target), static_cast<uint64_t>(inst_id - a)});
            }
        }
        w.Exit();
    }

    w.Exit();
    return w.Finish();
}

std::vector<uint8_t> WrapDxilProgram(
    uint16_t prog_type,
    uint8_t sm_major,
    uint8_t sm_minor,
    uint32_t dxil_version,
    const std::vector<uint8_t>& bitcode) {
    const uint32_t ver_token = (static_cast<uint32_t>(prog_type) << 16) |
                               (static_cast<uint32_t>(sm_major & 0xFu) << 4) |
                               static_cast<uint32_t>(sm_minor & 0xFu);
    const size_t padded = (bitcode.size() + 3u) & ~size_t{3};
    const uint32_t size_dwords = static_cast<uint32_t>((24u + padded) / 4u);

    std::vector<uint8_t> out(24u + padded, 0);
    auto write_u32 = [&](size_t off, uint32_t v) {
        out[off + 0] = static_cast<uint8_t>(v & 0xFFu);
        out[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        out[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        out[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    };
    write_u32(0, ver_token);
    write_u32(4, size_dwords);
    out[8] = 'D'; out[9] = 'X'; out[10] = 'I'; out[11] = 'L';
    write_u32(12, dxil_version);
    write_u32(16, 16u);
    write_u32(20, static_cast<uint32_t>(bitcode.size()));
    if (!bitcode.empty()) {
        std::memcpy(out.data() + 24, bitcode.data(), bitcode.size());
    }
    return out;
}

namespace {

uint32_t RotL32(uint32_t x, uint32_t n) {
    return (x << n) | (x >> (32u - n));
}

void DxbcMd5Block(uint32_t state[4], const uint8_t block[64]) {
    static constexpr uint32_t kS[16] = {
        7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
    static constexpr uint32_t kK[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
        0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
        0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
        0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
        0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
        0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
        0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
        0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};

    uint32_t x[16]{};
    for (int i = 0; i < 16; ++i) {
        x[i] = static_cast<uint32_t>(block[4 * i]) |
               (static_cast<uint32_t>(block[4 * i + 1]) << 8) |
               (static_cast<uint32_t>(block[4 * i + 2]) << 16) |
               (static_cast<uint32_t>(block[4 * i + 3]) << 24);
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    for (uint32_t i = 0; i < 64; ++i) {
        uint32_t f = 0, g = 0;
        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5u * i + 1u) & 15u;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3u * i + 5u) & 15u;
        } else {
            f = c ^ (b | ~d);
            g = (7u * i) & 15u;
        }
        const uint32_t rot = RotL32(a + f + kK[i] + x[g], kS[(i / 16u) * 4u + (i & 3u)]);
        a = d;
        d = c;
        c = b;
        b = b + rot;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void ComputeDxbcHash(const uint8_t* data, size_t len, uint8_t out_digest[16]) {
    const size_t left = len % 64u;
    std::vector<uint8_t> tail;
    tail.reserve(128);
    auto push_u32 = [&](uint32_t v) {
        tail.push_back(static_cast<uint8_t>(v & 0xFFu));
        tail.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        tail.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        tail.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    };
    if (left < 56u) {
        push_u32(static_cast<uint32_t>(len) << 3);
        tail.insert(tail.end(), data + (len - left), data + len);
        tail.push_back(0x80u);
        tail.resize(60u, 0u);
    } else {
        tail.insert(tail.end(), data + (len - left), data + len);
        tail.push_back(0x80u);
        tail.resize(64u, 0u);
        push_u32(static_cast<uint32_t>(len) << 3);
        tail.resize(124u, 0u);
    }
    push_u32((static_cast<uint32_t>(len) << 1) | 1u);

    uint32_t state[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    for (size_t off = 0; off + 64u <= len - left; off += 64u) {
        DxbcMd5Block(state, data + off);
    }
    for (size_t off = 0; off + 64u <= tail.size(); off += 64u) {
        DxbcMd5Block(state, tail.data() + off);
    }
    for (int i = 0; i < 4; ++i) {
        out_digest[4 * i + 0] = static_cast<uint8_t>(state[i] & 0xFFu);
        out_digest[4 * i + 1] = static_cast<uint8_t>((state[i] >> 8) & 0xFFu);
        out_digest[4 * i + 2] = static_cast<uint8_t>((state[i] >> 16) & 0xFFu);
        out_digest[4 * i + 3] = static_cast<uint8_t>((state[i] >> 24) & 0xFFu);
    }
}

}  // namespace

std::vector<uint8_t> BuildDxbcContainer(
    const std::vector<std::pair<std::string, std::vector<uint8_t>>>& parts) {
    const size_t table = 32u + parts.size() * 4u;
    size_t total = table;
    for (const auto& [fcc, data] : parts) {
        (void)fcc;
        total += 8u + data.size();
    }

    std::vector<uint8_t> out;
    out.reserve(total);
    out.insert(out.end(), {'D', 'X', 'B', 'C'});
    out.insert(out.end(), 16u, 0u);
    auto push_u32 = [&](uint32_t v) {
        out.push_back(static_cast<uint8_t>(v & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    };
    push_u32(1u);
    push_u32(static_cast<uint32_t>(total));
    push_u32(static_cast<uint32_t>(parts.size()));

    size_t offset = table;
    for (const auto& [fcc, data] : parts) {
        (void)fcc;
        push_u32(static_cast<uint32_t>(offset));
        offset += 8u + data.size();
    }
    for (const auto& [fcc, data] : parts) {
        for (size_t i = 0; i < 4; ++i) {
            out.push_back(i < fcc.size() ? static_cast<uint8_t>(fcc[i]) : 0u);
        }
        push_u32(static_cast<uint32_t>(data.size()));
        out.insert(out.end(), data.begin(), data.end());
    }

    uint8_t digest[16]{};
    ComputeDxbcHash(out.data() + 20, out.size() - 20, digest);
    std::memcpy(out.data() + 4, digest, 16);
    return out;
}

namespace {

uint32_t SigSystemValue(uint8_t kind) {
    switch (kind) {
        case 1: return 6;    // vertex id
        case 2: return 8;    // instance id
        case 3: return 1;    // position
        case 4: return 4;    // render target array index
        case 5: return 5;    // viewport array index
        case 6: return 2;    // clip distance
        case 7: return 3;    // cull distance
        case 10: return 7;   // primitive id
        case 12: return 10;
        case 13: return 9;   // front face
        case 14: return 66;
        case 15: return 70;
        case 16: return 64;  // target
        case 17: return 65;  // depth
        case 18: return 68;
        case 19: return 67;
        case 20: return 69;
        case 28: return 23;  // barycentrics
        case 30: return 25;  // cull primitive
        default: return 0;
    }
}

uint32_t SigComponentType(uint8_t comp) {
    switch (comp) {
        case 1:
        case 5: return 1;  // bool / u32
        case 4: return 2;  // i32
        case 9: return 3;  // f32
        default: return 0;
    }
}

}  // namespace

std::vector<uint8_t> BuildSignaturePart(const std::vector<SigElement>& elements, bool is_input) {
    std::vector<uint8_t> out;
    auto push_u32 = [&](uint32_t v) {
        out.push_back(static_cast<uint8_t>(v & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    };
    // One entry per row: an element whose `rows` is above one is a group - a
    // tessellation factor block is one element in the module's metadata and one
    // entry per factor in the host's signature table, each in a register of its
    // own and each naming its own semantic index.
    struct Entry {
        size_t element = 0;
        uint32_t row = 0;
        uint32_t index = 0;
    };
    std::vector<Entry> entries;
    for (size_t i = 0; i < elements.size(); ++i) {
        const auto& e = elements[i];
        const uint32_t rows = e.rows == 0u ? 1u : static_cast<uint32_t>(e.rows);
        for (uint32_t r = 0; r < rows; ++r) {
            Entry en;
            en.element = i;
            en.row = e.row.value_or(0u) + r;
            en.index = e.indices.empty()
                           ? e.index
                           : e.indices[std::min<size_t>(r, e.indices.size() - 1u)];
            entries.push_back(en);
        }
    }
    push_u32(static_cast<uint32_t>(entries.size()));
    push_u32(8u);
    std::vector<uint32_t> offsets(elements.size(), 0u);
    uint32_t next = 8u + 32u * static_cast<uint32_t>(entries.size());
    std::vector<const std::string*> names;
    for (size_t i = 0; i < elements.size(); ++i) {
        // Elements with the same semantic name share one name string.
        std::optional<size_t> shared;
        for (size_t j = 0; j < i; ++j) {
            if (elements[j].name == elements[i].name) {
                shared = j;
                break;
            }
        }
        if (shared.has_value()) {
            offsets[i] = offsets[*shared];
        } else {
            offsets[i] = next;
            next += static_cast<uint32_t>(elements[i].name.size()) + 1u;
            names.push_back(&elements[i].name);
        }
    }

    std::vector<size_t> order(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (entries[a].row != entries[b].row) return entries[a].row < entries[b].row;
        return offsets[entries[a].element] < offsets[entries[b].element];
    });

    for (size_t idx : order) {
        const Entry& en = entries[idx];
        const auto& e = elements[en.element];
        const uint8_t used = static_cast<uint8_t>(e.usage << e.col);
        // The read/write mask as the container spells it: the components an
        // input is read in and the ones an output does not write.
        const uint8_t rw = is_input ? used : static_cast<uint8_t>((~used) & 0x0Fu);
        const uint8_t mask = static_cast<uint8_t>(((1u << e.cols) - 1u) << e.col);
        push_u32(0u);
        push_u32(offsets[en.element]);
        push_u32(en.index);
        push_u32(e.sysvalue.value_or(SigSystemValue(e.kind)));
        push_u32(SigComponentType(e.comp));
        push_u32(en.row);
        out.push_back(mask);
        out.push_back(rw);
        out.push_back(0u);
        out.push_back(0u);
        push_u32(0u);
    }
    for (const std::string* nm : names) {
        out.insert(out.end(), nm->begin(), nm->end());
        out.push_back(0u);
    }
    while ((out.size() % 4u) != 0u) out.push_back(0u);
    return out;
}

namespace {

// The kind of resource a PSV0 binding names, which is a class of its own for a
// constant buffer and a sampler and the shape of the view for a shader
// resource: a typed one (a texture, a typed buffer or a t buffer), a raw
// byte-address one or a structured one.  Measured against dxil.dll's own
// derivation; an acceleration structure keeps the raw class it was bound as.
uint32_t PsvResType(uint32_t psv_kind, uint32_t dxil_kind) {
    switch (psv_kind) {
        case 4u:  // SRV
            if (dxil_kind == 11u) return 4u;  // raw
            if (dxil_kind == 12u) return 5u;  // structured
            if (dxil_kind == 16u) return 4u;  // acceleration structure
            return 3u;                        // typed
        case 7u:  // UAV
            if (dxil_kind == 11u) return 7u;  // raw
            if (dxil_kind == 12u) return 8u;  // structured
            return 6u;                        // typed
        default:
            return psv_kind;  // 1 sampler, 2 CBV
    }
}

}  // namespace

std::vector<uint8_t> BuildPsv0Part(const PsvInfo& p) {
    auto count_vectors = [](const std::vector<SigElement>& els) -> uint32_t {
        uint32_t m = 0;
        for (const auto& e : els) {
            if (e.row.has_value()) m = std::max(m, *e.row + 1u);
        }
        return m;
    };
    const uint32_t in_vectors = count_vectors(p.inputs);
    const uint32_t out_vectors = count_vectors(p.outputs);
    // A mesh program's per-primitive outputs are its own signature (the
    // container's PSG1 part) and have their own vector count.
    const uint32_t prim_vectors = count_vectors(p.prim_outputs);
    // A hull or domain program's patch constant signature is the same third
    // signature as a mesh program's primitive one.
    const uint32_t pc_vectors = count_vectors(p.patch_constants);

    std::vector<uint8_t> out;
    auto push_u32 = [&](uint32_t v) {
        out.push_back(static_cast<uint8_t>(v & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    };

    std::vector<uint8_t> strings = {0u};
    uint32_t entry_name_off = 0;
    if (!p.entry_name.empty()) {
        entry_name_off = static_cast<uint32_t>(strings.size());
        strings.insert(strings.end(), p.entry_name.begin(), p.entry_name.end());
        strings.push_back(0u);
    }

    // A mesh program's runtime info is the common part only: dxil.dll derives
    // its mesh state from the entry properties, and compares the container's
    // PSV0 against exactly this size (Tier 3, Track 1 Batch 1F).  Its mesh
    // fields live inside the common part: the declared maxima as two 16-bit
    // counts at bytes 12 and 14, the per-primitive vector count at byte 26,
    // the output topology at byte 27 and the per-primitive element count at
    // byte 30.  All of them have to agree with the module's own entry
    // properties, which is what dxil.dll compares them against (stage B6).
    const uint32_t info_size = p.entry_name.empty() ? 48u : 52u;
    push_u32(info_size);
    std::array<uint8_t, 52> info{};
    info[0] = p.flag ? 1u : 0u;
    if (p.stage == 0u) {
        for (const auto& e : p.inputs) {
            if (e.interp == 6u || e.interp == 7u || e.kind == 12u) {
                info[1] = 1u;
                break;
            }
        }
    }
    if (p.stage == 14u) {
        // An amplification program's stage union starts with the payload size,
        // which the validator compares against the module's own entry
        // properties and the one `dx.op.dispatchMesh` passes.
        std::memcpy(&info[0], &p.payload_bytes, 4);
    }
    if (p.stage == 13u) {
        info[12] = static_cast<uint8_t>(p.mesh_max_vertices & 0xFFu);
        info[13] = static_cast<uint8_t>((p.mesh_max_vertices >> 8) & 0xFFu);
        info[14] = static_cast<uint8_t>(p.mesh_max_primitives & 0xFFu);
        info[15] = static_cast<uint8_t>((p.mesh_max_primitives >> 8) & 0xFFu);
        info[26] = static_cast<uint8_t>(prim_vectors);
        info[27] = static_cast<uint8_t>(p.mesh_topology);
    }
    // The four tessellation and geometry stages carry their own state in the
    // same first sixteen bytes, as `PSVRuntimeInfo0`'s union spells it
    // (`HSInfo`, `DSInfo`, `GSInfo`).
    auto put_u32 = [&](size_t off, uint32_t v) {
        info[off + 0] = static_cast<uint8_t>(v & 0xFFu);
        info[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        info[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        info[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    };
    if (p.stage == 3u) {
        put_u32(0u, p.hs_input_control_points);
        put_u32(4u, p.hs_output_control_points);
        put_u32(8u, p.hs_tessellator_domain);
        put_u32(12u, p.hs_tessellator_output_primitive);
        info[26] = static_cast<uint8_t>(pc_vectors);
    } else if (p.stage == 4u) {
        put_u32(0u, p.ds_input_control_points);
        info[4] = p.output_position_present ? 1u : 0u;
        put_u32(8u, p.ds_tessellator_domain);
        info[26] = static_cast<uint8_t>(pc_vectors);
    } else if (p.stage == 2u) {
        put_u32(0u, p.gs_input_primitive);
        put_u32(4u, p.gs_output_topology);
        put_u32(8u, p.gs_output_stream_mask);
        info[12] = p.output_position_present ? 1u : 0u;
        info[26] = static_cast<uint8_t>(p.gs_max_vertex_count & 0xFFu);
        info[27] = static_cast<uint8_t>((p.gs_max_vertex_count >> 8) & 0xFFu);
    }
    const uint32_t wmin = p.wave_size.value_or(0u);
    const uint32_t wmax = p.wave_size.value_or(UINT32_MAX);
    std::memcpy(&info[16], &wmin, 4);
    std::memcpy(&info[20], &wmax, 4);
    info[24] = p.stage;
    info[28] = static_cast<uint8_t>(p.inputs.size());
    info[29] = static_cast<uint8_t>(p.outputs.size());
    info[30] = static_cast<uint8_t>(p.patch_constants.empty() ? p.prim_outputs.size()
                                                             : p.patch_constants.size());
    info[31] = static_cast<uint8_t>(in_vectors);
    info[32] = static_cast<uint8_t>(out_vectors);
    for (size_t k = 0; k < 3; ++k) {
        std::memcpy(&info[36 + 4 * k], &p.threads[k], 4);
    }
    if (!p.entry_name.empty()) {
        std::memcpy(&info[48], &entry_name_off, 4);
    }
    out.insert(out.end(), info.begin(), info.begin() + info_size);

    push_u32(static_cast<uint32_t>(p.bindings.size()));
    if (!p.bindings.empty()) {
        push_u32(24u);
        for (const auto& b : p.bindings) {
            push_u32(PsvResType(b.kind, b.dxil_kind));
            push_u32(b.space);
            push_u32(b.reg);
            push_u32(b.reg + (b.reg_count > 1u ? b.reg_count - 1u : 0u));
            push_u32(b.dxil_kind);
            push_u32(0u);
        }
    }

    std::vector<uint32_t> indices;
    struct ElemRec {
        uint32_t name_off;
        uint32_t index_idx;
        uint8_t rows;
        uint8_t start;
        uint8_t cols;
        const SigElement* elem;
    };
    std::vector<ElemRec> elems;
    auto add_elem = [&](const SigElement& e) {
        uint32_t name_off = 0;
        if (e.kind == 0) {
            name_off = static_cast<uint32_t>(strings.size());
            strings.insert(strings.end(), e.name.begin(), e.name.end());
            strings.push_back(0u);
        }
        // The semantic index table holds one entry per row of the element
        // ("count == Rows"), so a group of factors is written as a run.
        const uint32_t rows = e.rows == 0u ? 1u : static_cast<uint32_t>(e.rows);
        std::vector<uint32_t> want;
        want.reserve(rows);
        for (uint32_t r = 0; r < rows; ++r) {
            want.push_back(e.indices.empty()
                               ? e.index
                               : e.indices[std::min<size_t>(r, e.indices.size() - 1u)]);
        }
        uint32_t idx_pos = UINT32_MAX;
        for (size_t i = 0; i + rows <= indices.size(); ++i) {
            bool same = true;
            for (uint32_t r = 0; r < rows; ++r) {
                if (indices[i + r] != want[r]) {
                    same = false;
                    break;
                }
            }
            if (same) {
                idx_pos = static_cast<uint32_t>(i);
                break;
            }
        }
        if (idx_pos == UINT32_MAX) {
            idx_pos = static_cast<uint32_t>(indices.size());
            for (uint32_t v : want) indices.push_back(v);
        }
        const uint8_t start = e.row.has_value() ? static_cast<uint8_t>(*e.row) : 0u;
        const uint8_t alloc = e.row.has_value() ? static_cast<uint8_t>(0x40u | (e.col << 4)) : 0u;
        elems.push_back({name_off, idx_pos, static_cast<uint8_t>(rows), start,
                         static_cast<uint8_t>(e.cols | alloc), &e});
    };
    for (const auto& e : p.inputs) add_elem(e);
    for (const auto& e : p.outputs) add_elem(e);
    // The third signature table is the patch constant one for a tessellated
    // program and the per-primitive one for a mesh program.
    for (const auto& e : (p.patch_constants.empty() ? p.prim_outputs : p.patch_constants)) {
        add_elem(e);
    }

    while ((strings.size() % 4u) != 0u) strings.push_back(0u);
    push_u32(static_cast<uint32_t>(strings.size()));
    out.insert(out.end(), strings.begin(), strings.end());
    push_u32(static_cast<uint32_t>(indices.size()));
    for (uint32_t ix : indices) push_u32(ix);
    if (!elems.empty()) {
        push_u32(16u);
        for (const auto& er : elems) {
            push_u32(er.name_off);
            push_u32(er.index_idx);
            out.push_back(er.rows);
            out.push_back(er.start);
            out.push_back(er.cols);
            out.push_back(er.elem->kind);
            out.push_back(static_cast<uint8_t>(SigComponentType(er.elem->comp)));
            out.push_back(er.elem->interp);
            out.push_back(0u);
            out.push_back(0u);
        }
    }

    if (in_vectors > 0 && out_vectors > 0) {
        auto scalars = [](const std::vector<SigElement>& els) -> uint32_t {
            uint32_t m = 0;
            for (const auto& e : els) {
                if (e.row.has_value()) {
                    m = std::max(m, *e.row * 4u + static_cast<uint32_t>(e.col + e.cols));
                }
            }
            return m;
        };
        const uint32_t ni = scalars(p.inputs);
        const uint32_t no = scalars(p.outputs);
        const uint32_t per = (out_vectors * 4u + 31u) / 32u;
        for (uint32_t i = 0; i < in_vectors * 4u; ++i) {
            for (uint32_t k = 0; k < per; ++k) {
                uint32_t bits = 0;
                if (i < ni && no > 32u * k) {
                    bits = std::min<uint32_t>(no - 32u * k, 32u);
                }
                const uint32_t mask = (bits == 32u) ? UINT32_MAX : ((1u << bits) - 1u);
                push_u32(mask);
            }
        }
    }

    // A tessellated program states two more dependency tables, in this order: a
    // hull program's inputs against its patch constants, and a domain program's
    // patch constants against its outputs.  Each is as wide as the vectors on
    // both sides say, and a table of zero width is not written at all.
    //
    // The tables are empty of set bits because nothing the lowering emits reads
    // a control point or a patch constant yet (`dx.op.loadInput` only serves the
    // pixel stage's interpolations), so no output of these programs is derived
    // from one.  That is what the module's own `dx.viewIdState` says too, which
    // is what dxil.dll compares this against.
    auto push_empty_table = [&](uint32_t lhs_vectors, uint32_t rhs_vectors) {
        const uint32_t per = (rhs_vectors * 4u + 31u) / 32u;
        for (uint32_t i = 0; i < lhs_vectors * 4u; ++i) {
            for (uint32_t k = 0; k < per; ++k) push_u32(0u);
        }
    };
    if (p.stage == 3u && in_vectors > 0 && pc_vectors > 0) {
        push_empty_table(in_vectors, pc_vectors);
    }
    if (p.stage == 4u && pc_vectors > 0 && out_vectors > 0) {
        push_empty_table(pc_vectors, out_vectors);
    }

    return out;
}

// Stage F26: the runtime data part of a shader library container.  Its shape is
// the one a state object reads: a header that names the parts, a string buffer
// holding each export's function and export names and each resource's name, the
// resource table whose one record per resource of the module's `dx.resources`
// says which class and kind it is and what range it covers, the function table
// whose one record per export says which shader kind it is, how large the
// payload and attributes it is handed are and which resources it reaches, and
// the index arrays those reach-references name.
//
// The header is `{version, partCount, partOffset[partCount]}` with version 0x10,
// and every part is `{kind, size}` followed by `size` bytes of data - 1 is the
// string buffer, 3 the resource table, 4 the function table and 2 the index
// arrays, which is the set and order dxc writes for a library that names
// resources; a library that names none carries the string buffer and the
// function table alone.  A resource record is eight dwords wide (the class, the
// `ResourceKind`, the range id, the space, the lower and upper register of the
// range, the name offset and the flags word); a function record is thirteen
// dwords wide: the two name offsets, the reach-reference (an index into the
// index arrays, 0xFFFFFFFF when the export names no resource), the function
// dependency slot (-1), the shader kind, the payload and attribute byte sizes,
// two feature words, the `1 << kind` stage flag, the shader kind beside the 6.3
// minimum target (0x63), a reserved dword and the dependencies slot (-1).  This
// is the layout dxc writes for the same library, and dxil.dll checks the part
// is there, well formed and consistent with the module's own metadata.
std::vector<uint8_t> BuildRdatPart(const std::vector<RdatResource>& resources,
                                   const std::vector<RdatExport>& exports) {
    std::vector<uint8_t> strings = {0u};  // offset 0 is the empty string
    // A string is written once and shared: a function and its export that carry
    // the same name are one entry in the buffer, and the record's two name
    // fields point at it.  A name that arrives mangled keeps the byte 1 in front
    // of it, which is how the runtime data says the name is a mangled symbol
    // rather than plain text; an unmangled name (the names this lift gives its
    // own functions) is written as it is.
    auto intern = [&strings](const std::string& text, bool mangled) -> uint32_t {
        std::vector<uint8_t> wanted;
        if (mangled) wanted.push_back(1u);
        wanted.insert(wanted.end(), text.begin(), text.end());
        wanted.push_back(0u);
        for (size_t at = 0; at + wanted.size() <= strings.size(); ++at) {
            if (std::equal(wanted.begin(), wanted.end(), strings.begin() + static_cast<std::ptrdiff_t>(at))) {
                return static_cast<uint32_t>(at);
            }
        }
        const uint32_t off = static_cast<uint32_t>(strings.size());
        strings.insert(strings.end(), wanted.begin(), wanted.end());
        return off;
    };
    std::vector<std::pair<uint32_t, uint32_t>> name_offsets;
    name_offsets.reserve(exports.size());
    for (const RdatExport& e : exports) {
        const uint32_t fn_off = intern(e.function_name, e.function_name.starts_with("?"));
        const uint32_t ex_off = intern(e.export_name, false);
        name_offsets.emplace_back(fn_off, ex_off);
    }
    // A resource's name goes in the same buffer; a record that names none
    // points at the empty string every buffer starts with.
    std::vector<uint32_t> resource_name_offsets;
    resource_name_offsets.reserve(resources.size());
    for (const RdatResource& r : resources) {
        resource_name_offsets.push_back(intern(r.name, false));
    }
    while ((strings.size() % 4u) != 0u) strings.push_back(0u);

    // The resource table: its count and one fixed record width (eight dwords,
    // the `RuntimeDataResourceInfo` dxc writes), then one record per resource:
    // the class, the `ResourceKind`, the range id, the space, the lower and
    // upper register of the range, the name offset and the flags word.
    std::vector<uint32_t> res_table;
    res_table.push_back(static_cast<uint32_t>(resources.size()));
    res_table.push_back(32u);
    for (const RdatResource& r : resources) {
        res_table.push_back(r.cls);
        res_table.push_back(r.kind);
        res_table.push_back(r.id);
        res_table.push_back(r.space);
        res_table.push_back(r.lower);
        res_table.push_back(r.upper);
        res_table.push_back(resource_name_offsets[&r - resources.data()]);
        res_table.push_back(r.flags);
    }

    // The reach-references: one index array per distinct resource set an export
    // names, each `{count, ids...}`; a function record names its set by the
    // array's index, or 0xFFFFFFFF when it names none.  Sets are shared, the
    // way dxc shares them between exports of the same bindings.
    std::vector<std::vector<uint32_t>> index_arrays;
    std::vector<uint32_t> export_array_index;
    export_array_index.reserve(exports.size());
    for (const RdatExport& e : exports) {
        if (e.resources.empty()) {
            export_array_index.push_back(0xFFFFFFFFu);
            continue;
        }
        uint32_t found = UINT32_MAX;
        for (size_t a = 0; a < index_arrays.size(); ++a) {
            if (index_arrays[a] == e.resources) {
                found = static_cast<uint32_t>(a);
                break;
            }
        }
        if (found == UINT32_MAX) {
            found = static_cast<uint32_t>(index_arrays.size());
            index_arrays.push_back(e.resources);
        }
        export_array_index.push_back(found);
    }
    std::vector<uint32_t> arrays;
    for (const auto& ids : index_arrays) {
        arrays.push_back(static_cast<uint32_t>(ids.size()));
        for (uint32_t id : ids) arrays.push_back(id);
    }

    // The function table: its count and one fixed record width (thirteen
    // dwords, as dxc writes) then one record per export.  A record is the two
    // name offsets, the reach-reference into the index arrays (0xFFFFFFFF when
    // the export names no resource), one function-dependency slot (-1), the
    // shader kind, the payload and attribute byte sizes, two feature words, the
    // `1 << kind` stage flag, the shader kind beside the 6.3 minimum target
    // (0x63), a reserved dword and the dependencies slot.
    std::vector<uint32_t> table;
    table.push_back(static_cast<uint32_t>(exports.size()));
    table.push_back(52u);  // thirteen dwords, the record width dxc writes
    for (size_t i = 0; i < exports.size(); ++i) {
        const RdatExport& e = exports[i];
        const uint32_t kind = e.shader_kind & 0xFFFFu;
        table.push_back(name_offsets[i].first);
        table.push_back(name_offsets[i].second);
        table.push_back(export_array_index[i]);
        table.push_back(0xFFFFFFFFu);  // function dependencies: none
        table.push_back(kind);
        table.push_back(e.payload_bytes);
        table.push_back(e.attribute_bytes);
        table.push_back(e.feature_info1);  // the module's first feature word
        table.push_back(e.feature_info2);  // the module's second feature word
        table.push_back(1u << kind);  // the stage the export belongs to
        table.push_back((kind << 16) | e.minimum_target_minor);  // kind beside the minimum target
        table.push_back(0u);          // reserved
        table.push_back(0xFFFFFFFFu); // function dependencies: none
    }

    std::vector<uint8_t> out;
    auto push_u32 = [&out](uint32_t v) {
        out.push_back(static_cast<uint8_t>(v & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    };
    const bool any_resources = !resources.empty();
    // Four parts when a resource exists (string buffer, resource table,
    // function table, index arrays, the order dxc writes), two otherwise.
    const uint32_t part_count = any_resources ? 4u : 2u;
    const uint32_t header_dwords = 2u + part_count;
    uint32_t at = header_dwords * 4u;
    const uint32_t string_part_off = at;
    at += 8u + static_cast<uint32_t>(strings.size());
    uint32_t resource_part_off = 0u;
    uint32_t function_part_off = 0u;
    uint32_t arrays_part_off = 0u;
    if (any_resources) {
        resource_part_off = at;
        at += 8u + static_cast<uint32_t>(res_table.size() * 4u);
        function_part_off = at;
        at += 8u + static_cast<uint32_t>(table.size() * 4u);
        arrays_part_off = at;
    } else {
        function_part_off = at;
    }
    push_u32(0x10u);  // the runtime data version dxc writes
    push_u32(part_count);
    push_u32(string_part_off);
    if (any_resources) push_u32(resource_part_off);
    push_u32(function_part_off);
    if (any_resources) push_u32(arrays_part_off);
    push_u32(1u);  // string buffer
    push_u32(static_cast<uint32_t>(strings.size()));
    out.insert(out.end(), strings.begin(), strings.end());
    if (any_resources) {
        push_u32(3u);  // resource table
        push_u32(static_cast<uint32_t>(res_table.size() * 4u));
        for (uint32_t w : res_table) push_u32(w);
    }
    push_u32(4u);  // function table
    push_u32(static_cast<uint32_t>(table.size() * 4u));
    for (uint32_t w : table) push_u32(w);
    if (any_resources) {
        push_u32(2u);  // index arrays
        push_u32(static_cast<uint32_t>(arrays.size() * 4u));
        for (uint32_t w : arrays) push_u32(w);
    }
    return out;
}

}  // namespace blackwall::dxil
