// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/conformance_shapes.h"

#include <algorithm>
#include <cstring>
#include <sstream>

#include "blackwall/gpu/dxil_bitcode.h"

namespace blackwall::gpu::conformance {

namespace {

using namespace blackwall::dxil;

float F32FromBits(uint32_t bits) {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t BitsOfF32(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

// One SM 6.6 compute module with a parameterless `main`, a raw UAV at u0 space
// 0 named the 6.6 way and one store helper. The shape builders compute their
// result, store it and finish the module; Finish() adds the metadata, the
// module flags dxil.dll checks and the container parts.
struct ModuleBuilder {
    BitcodeModule mod;
    Ty void_t{};
    Ty i32_t{};
    Ty i64_t{};
    Ty i8_t{};
    Ty i1_t{};
    Ty f32_t{};
    Ty handle_ty{};
    Ty res_bind_ty{};
    Ty res_props_ty{};
    V main_fn{};
    V create_handle_fn{};
    V annotate_handle_fn{};
    V raw_store_fn{};
    V flattened_fn{};
    size_t entry = 0;
    V handle{};

    ModuleBuilder() {
        void_t = mod.Void();
        i32_t = mod.Int(32);
        i64_t = mod.Int(64);
        i8_t = mod.Int(8);
        i1_t = mod.Int(1);
        f32_t = mod.Float();
        handle_ty = mod.NamedStruct("dx.types.Handle", {mod.Ptr(i8_t)});
        res_bind_ty = mod.NamedStruct("dx.types.ResBind", {i32_t, i32_t, i32_t, i8_t});
        res_props_ty = mod.NamedStruct("dx.types.ResourceProperties", {i32_t, i32_t});

        const Ty main_ty = mod.FuncTy(void_t, {});
        main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        create_handle_fn =
            mod.Function("dx.op.createHandleFromBinding",
                         mod.FuncTy(handle_ty, {i32_t, res_bind_ty, i32_t, i1_t}),
                         Attr::ReadOnly, false);
        annotate_handle_fn =
            mod.Function("dx.op.annotateHandle",
                         mod.FuncTy(handle_ty, {i32_t, handle_ty, res_props_ty}),
                         Attr::ReadOnly, false);
        raw_store_fn = mod.Function(
            "dx.op.rawBufferStore.i32",
            mod.FuncTy(void_t, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t, i32_t, i8_t,
                                i32_t}),
            Attr::NoUnwind, false);
        flattened_fn = mod.Function("dx.op.flattenedThreadIdInGroup.i32",
                                    mod.FuncTy(i32_t, {i32_t}), Attr::ReadNone, false);
        (void)mod.Ptr(main_ty);

        entry = mod.NewBlock();
        // dx.types.ResBind {lowerBound, size, space, class}: u0 of space 0,
        // one register, class 1 (UAV).
        const V range = mod.Aggregate(res_bind_ty, {mod.I32(0), mod.I32(0), mod.I32(0), mod.I8(1)});
        const V raw = mod.EmitCall(entry, create_handle_fn,
                                   {mod.I32(217), range, mod.I32(0), mod.Bool(false)});
        // Resource kind 11 (raw buffer) with the UAV flag 0x1000.
        const V props =
            mod.Aggregate(res_props_ty, {mod.I32(11u | 0x1000u), mod.I32(0)});
        handle = mod.EmitCall(entry, annotate_handle_fn, {mod.I32(216), raw, props});
    }

    V Lane() { return mod.EmitCall(entry, flattened_fn, {mod.I32(96)}); }

    // Stores one dword of the lane's tile at dword index `lane * 4 + word`.
    // The mask selects only the first value channel; the other three are
    // undefined, which is what dxil.dll checks against the write mask.
    void StoreWord(size_t block, V lane, uint32_t word, V value) {
        // rawBufferStore's address is a byte offset: dword index
        // lane * 4 + word is byte offset (lane * 4 + word) * 4.
        const V index = mod.EmitBin(
            block, Bin::Add,
            mod.EmitBin(block, Bin::Shl, lane, mod.I32(4u)),
            mod.I32(word * 4u));
        const V unused = mod.Undef(i32_t);
        mod.EmitCall(block, raw_store_fn,
                     {mod.I32(140), handle, index, unused, value, unused, unused, unused,
                      mod.I8(0x1), mod.I32(4)});
    }

    std::vector<uint8_t> Finish() {
        auto md_i32 = [&](uint32_t v) -> Md { return mod.MdValue(mod.I32(v)); };
        auto md_bool = [&](bool v) -> Md { return mod.MdValue(mod.Bool(v)); };
        const Md empty_str = mod.MdStr("");

        mod.NamedMd("dx.version",
                    {mod.MdNode({md_i32(1), md_i32(6)})});
        mod.NamedMd("dx.valver",
                    {mod.MdNode({md_i32(1), md_i32(9)})});
        mod.NamedMd("dx.shaderModel",
                    {mod.MdNode({mod.MdStr("cs"), md_i32(6), md_i32(6)})});

        // One UAV record: [id, var, name, space, lower, range, shape, coherent,
        // counter, rasterOrdered, tags], shape 11 (raw buffer).
        const Ty uav_struct_ty = mod.NamedStruct("struct.RWByteAddressBuffer", {i32_t});
        const Md var_md = mod.MdValue(mod.Undef(mod.Ptr(uav_struct_ty)));
        const Md uav = mod.MdNode({md_i32(0), var_md, empty_str, md_i32(0), md_i32(0), md_i32(1),
                                   md_i32(11), md_bool(false), md_bool(false), md_bool(false),
                                   std::nullopt});
        const Md uav_list = mod.MdNode({uav});
        const Md res_node = mod.MdNode({std::nullopt, uav_list, std::nullopt, std::nullopt});
        mod.NamedMd("dx.resources", {res_node});

        // The validator derives the module flags from the module itself: bit 4
        // for a raw buffer declaration and bit 20 for any 64-bit integer math.
        const bool uses_int64 = mod.UsesInt64();
        const uint32_t shader_flags = (1u << 4) | (uses_int64 ? (1u << 20) : 0u);
        const Md props = mod.MdNode({
            md_i32(0),
            md_i32(shader_flags),
            md_i32(4),
            mod.MdNode({md_i32(32), md_i32(1), md_i32(1)}),
            md_i32(11),
            mod.MdNode({md_i32(32)}),
        });
        const Md entry_md = mod.MdNode(
            {mod.MdValue(main_fn), mod.MdStr("main"), std::nullopt, res_node, props});
        mod.NamedMd("dx.entryPoints", {entry_md});
        mod.NamedMd("llvm.ident", {mod.MdNode({mod.MdStr("blackwall")})});

        const std::vector<uint8_t> bitcode = mod.Write();
        const std::vector<uint8_t> dxil_chunk = WrapDxilProgram(5, 6, 6, 0x100u, bitcode);
        const uint64_t sfi0_features = uses_int64 ? 0x8000ull : 0ull;
        std::vector<uint8_t> sfi0(8u, 0u);
        std::memcpy(sfi0.data(), &sfi0_features, sizeof(sfi0_features));
        const std::vector<uint8_t> isg1 = BuildSignaturePart({}, true);
        const std::vector<uint8_t> osg1 = BuildSignaturePart({}, false);
        PsvInfo psv{};
        psv.stage = 5;
        psv.bindings = {{7u, 0u, 0u, 11u, 1u}};
        psv.threads = {32u, 1u, 1u};
        psv.wave_size = 32u;
        psv.entry_name = "main";
        const std::vector<uint8_t> psv0 = BuildPsv0Part(psv);
        return BuildDxbcContainer({{"SFI0", sfi0},
                                   {"ISG1", isg1},
                                   {"OSG1", osg1},
                                   {"PSV0", psv0},
                                   {"DXIL", dxil_chunk}});
    }
};

// ---------------------------------------------------------------------------
// 1. driver_fma_contraction
//
// a = 1 + m * 2^-23, c = -(round(a * a)), m = lane + 1. The exact product
// a * a has a term m^2 * 2^-46 below the rounding bit of the first add, so a
// compiler that contracts mul+add into one fused FMA returns m^2 * 2^-46
// (non-zero) while separately rounded f32 arithmetic returns +0.0.
// ---------------------------------------------------------------------------
std::vector<uint8_t> BuildFmaContraction() {
    ModuleBuilder mb;
    const V lane = mb.Lane();
    const V m = mb.mod.EmitBin(mb.entry, Bin::Add, lane, mb.mod.I32(1));
    const V a_bits = mb.mod.EmitBin(mb.entry, Bin::Add, mb.mod.I32(0x3F800000u), m);
    const V c_bits = mb.mod.EmitBin(mb.entry, Bin::Add, mb.mod.I32(0xBF800000u),
                                    mb.mod.EmitBin(mb.entry, Bin::Shl, m, mb.mod.I32(1)));
    const V a = mb.mod.EmitCast(mb.entry, Cast::Bitcast, a_bits, mb.f32_t);
    const V c = mb.mod.EmitCast(mb.entry, Cast::Bitcast, c_bits, mb.f32_t);
    const V product = mb.mod.EmitBin(mb.entry, Bin::Mul, a, a);
    const V result = mb.mod.EmitBin(mb.entry, Bin::Add, product, c);
    const V out_bits = mb.mod.EmitCast(mb.entry, Cast::Bitcast, result, mb.i32_t);
    mb.StoreWord(mb.entry, lane, 0u, out_bits);
    mb.mod.Terminate(mb.entry, Term::Ret());
    return mb.Finish();
}

void RefFmaContraction(uint32_t* out) {
    std::fill(out, out + kShapeDwords, 0u);
    for (uint32_t lane = 0; lane < kShapeLanes; ++lane) {
        const uint32_t m = lane + 1u;
        const float a = F32FromBits(0x3F800000u + m);
        const float c = F32FromBits(0xBF800000u + 2u * m);
        // Separate roundings: double holds the exact product and sum of f32
        // values, and each cast rounds once to binary32.
        const float product = static_cast<float>(static_cast<double>(a) * static_cast<double>(a));
        const float result = static_cast<float>(static_cast<double>(product) + static_cast<double>(c));
        out[lane * kShapeDwordsPerLane + 0u] = BitsOfF32(result);
    }
}

// ---------------------------------------------------------------------------
// 2. driver_signed_zero
//
// word 0 = +0.0 - x, word 1 = x + +0.0, with x = +0.0, -0.0 and normal
// values. IEEE round-to-nearest gives +0.0 for both zero cases; folding the
// subtraction to -x or the addition to x turns one of them into -0.0.
// ---------------------------------------------------------------------------
std::vector<uint8_t> BuildSignedZero() {
    ModuleBuilder mb;
    const V lane = mb.Lane();
    auto pred_eq = [&](uint32_t v) {
        return mb.mod.EmitCmp(mb.entry, pred::kEq, lane, mb.mod.I32(v));
    };
    const V normal = mb.mod.EmitBin(mb.entry, Bin::Add, mb.mod.I32(0x3F800000u), lane);
    const V neg_zero_case = mb.mod.EmitSelect(mb.entry, pred_eq(1u), mb.mod.I32(0x80000000u), normal);
    const V x_bits = mb.mod.EmitSelect(mb.entry, pred_eq(0u), mb.mod.I32(0u), neg_zero_case);
    const V x = mb.mod.EmitCast(mb.entry, Cast::Bitcast, x_bits, mb.f32_t);
    const V zero = mb.mod.F32Bits(0u);
    const V sub = mb.mod.EmitBin(mb.entry, Bin::Sub, zero, x);
    const V add = mb.mod.EmitBin(mb.entry, Bin::Add, x, zero);
    mb.StoreWord(mb.entry, lane, 0u,
                 mb.mod.EmitCast(mb.entry, Cast::Bitcast, sub, mb.i32_t));
    mb.StoreWord(mb.entry, lane, 1u,
                 mb.mod.EmitCast(mb.entry, Cast::Bitcast, add, mb.i32_t));
    mb.mod.Terminate(mb.entry, Term::Ret());
    return mb.Finish();
}

void RefSignedZero(uint32_t* out) {
    std::fill(out, out + kShapeDwords, 0u);
    for (uint32_t lane = 0; lane < kShapeLanes; ++lane) {
        uint32_t x_bits = 0u;
        if (lane == 1u) {
            x_bits = 0x80000000u;
        } else if (lane != 0u) {
            x_bits = 0x3F800000u + lane;
        }
        uint32_t* slot = out + lane * kShapeDwordsPerLane;
        // 0.0 - x is +0.0 for either sign of zero, else x with the sign flipped.
        slot[0] = (x_bits & 0x7FFFFFFFu) == 0u ? 0u : (x_bits ^ 0x80000000u);
        // x + 0.0 is +0.0 for -0.0, and otherwise x unchanged.
        slot[1] = (x_bits & 0x7FFFFFFFu) == 0u ? 0u : x_bits;
    }
}

// ---------------------------------------------------------------------------
// 3. driver_nan_compare
//
// x per lane: quiet NaN, +inf, -1.0, -0.0 (mod 4); y = +0.0. The low four
// bits of word 0 are the predicates olt, uno, oeq and one. The expected masks
// are 0x2 (NaN), 0x8 (+inf), 0x9 (-1.0) and 0x4 (-0.0).
// ---------------------------------------------------------------------------
std::vector<uint8_t> BuildNanCompare() {
    ModuleBuilder mb;
    const V lane = mb.Lane();
    const V mod4 = mb.mod.EmitBin(mb.entry, Bin::And, lane, mb.mod.I32(3u));
    const V is0 = mb.mod.EmitCmp(mb.entry, pred::kEq, mod4, mb.mod.I32(0u));
    const V is1 = mb.mod.EmitCmp(mb.entry, pred::kEq, mod4, mb.mod.I32(1u));
    const V is2 = mb.mod.EmitCmp(mb.entry, pred::kEq, mod4, mb.mod.I32(2u));
    const V x_bits = mb.mod.EmitSelect(
        mb.entry, is0, mb.mod.I32(0x7FC00000u),
        mb.mod.EmitSelect(mb.entry, is1, mb.mod.I32(0x7F800000u),
                          mb.mod.EmitSelect(mb.entry, is2, mb.mod.I32(0xBF800000u),
                                            mb.mod.I32(0x80000000u))));
    const V x = mb.mod.EmitCast(mb.entry, Cast::Bitcast, x_bits, mb.f32_t);
    const V y = mb.mod.F32Bits(0u);
    const V olt = mb.mod.EmitCast(mb.entry, Cast::ZExt,
                                  mb.mod.EmitCmp(mb.entry, pred::kOlt, x, y), mb.i32_t);
    const V uno = mb.mod.EmitCast(mb.entry, Cast::ZExt,
                                  mb.mod.EmitCmp(mb.entry, pred::kUno, x, y), mb.i32_t);
    const V oeq = mb.mod.EmitCast(mb.entry, Cast::ZExt,
                                  mb.mod.EmitCmp(mb.entry, pred::kOeq, x, y), mb.i32_t);
    const V one = mb.mod.EmitCast(mb.entry, Cast::ZExt,
                                  mb.mod.EmitCmp(mb.entry, pred::kOne, x, y), mb.i32_t);
    const V mask = mb.mod.EmitBin(
        mb.entry, Bin::Or, olt,
        mb.mod.EmitBin(mb.entry, Bin::Or,
                       mb.mod.EmitBin(mb.entry, Bin::Shl, uno, mb.mod.I32(1u)),
                       mb.mod.EmitBin(mb.entry, Bin::Or,
                                      mb.mod.EmitBin(mb.entry, Bin::Shl, oeq, mb.mod.I32(2u)),
                                      mb.mod.EmitBin(mb.entry, Bin::Shl, one, mb.mod.I32(3u)))));
    mb.StoreWord(mb.entry, lane, 0u, mask);
    mb.mod.Terminate(mb.entry, Term::Ret());
    return mb.Finish();
}

void RefNanCompare(uint32_t* out) {
    std::fill(out, out + kShapeDwords, 0u);
    for (uint32_t lane = 0; lane < kShapeLanes; ++lane) {
        const float x = F32FromBits(lane % 4u == 0u   ? 0x7FC00000u
                                    : lane % 4u == 1u ? 0x7F800000u
                                    : lane % 4u == 2u ? 0xBF800000u
                                                      : 0x80000000u);
        const float y = 0.0f;
        const bool nan = (x != x) || (y != y);
        const bool olt = !nan && (x < y);
        const bool uno = nan;
        const bool oeq = !nan && (x == y);
        const bool one = !nan && (x != y);
        out[lane * kShapeDwordsPerLane + 0u] =
            (olt ? 1u : 0u) | (uno ? 2u : 0u) | (oeq ? 4u : 0u) | (one ? 8u : 0u);
    }
}

// ---------------------------------------------------------------------------
// 4. driver_i32_signed_div
//
// x = lane * 0x9E3779B1 + 0x80000001 (wrapping), d = +(lane & 7) + 2 when
// lane is even and its negation when lane is odd (so d is never 0 or -1).
// word 0 = x / d, word 1 = x - (x / d) * d, both truncated toward zero.
// ---------------------------------------------------------------------------
std::vector<uint8_t> BuildI32SignedDiv() {
    ModuleBuilder mb;
    const V lane = mb.Lane();
    const V x = mb.mod.EmitBin(
        mb.entry, Bin::Add,
        mb.mod.EmitBin(mb.entry, Bin::Mul, lane, mb.mod.I32(0x9E3779B1u)),
        mb.mod.I32(0x80000001u));
    const V d_mag = mb.mod.EmitBin(mb.entry, Bin::Add,
                                   mb.mod.EmitBin(mb.entry, Bin::And, lane, mb.mod.I32(7u)),
                                   mb.mod.I32(2u));
    const V neg = mb.mod.EmitBin(mb.entry, Bin::Sub, mb.mod.I32(0u), d_mag);
    const V odd = mb.mod.EmitCmp(
        mb.entry, pred::kNe,
        mb.mod.EmitBin(mb.entry, Bin::And, lane, mb.mod.I32(1u)), mb.mod.I32(0u));
    const V d = mb.mod.EmitSelect(mb.entry, odd, neg, d_mag);
    const V q = mb.mod.EmitBin(mb.entry, Bin::SDiv, x, d);
    const V r = mb.mod.EmitBin(mb.entry, Bin::Sub, x,
                               mb.mod.EmitBin(mb.entry, Bin::Mul, q, d));
    mb.StoreWord(mb.entry, lane, 0u, q);
    mb.StoreWord(mb.entry, lane, 1u, r);
    mb.mod.Terminate(mb.entry, Term::Ret());
    return mb.Finish();
}

void RefI32SignedDiv(uint32_t* out) {
    std::fill(out, out + kShapeDwords, 0u);
    for (uint32_t lane = 0; lane < kShapeLanes; ++lane) {
        const int32_t x = static_cast<int32_t>(lane * 0x9E3779B1u + 0x80000001u);
        const int32_t mag = static_cast<int32_t>((lane & 7u) + 2u);
        const int32_t d = (lane & 1u) != 0u ? -mag : mag;
        const int32_t q = x / d;
        const int32_t r = x - q * d;
        uint32_t* slot = out + lane * kShapeDwordsPerLane;
        slot[0] = static_cast<uint32_t>(q);
        slot[1] = static_cast<uint32_t>(r);
    }
}

// ---------------------------------------------------------------------------
// 5. driver_i64_unsigned_div
//
// x = (0x80000000 + lane) << 32 | (0xF0000001 + 7 * lane)
// d = (lane + 1) << 33 | (0x12345 + lane)
// word 0 = low 32 bits of x / d, word 1 = low 32 bits of x % d.
// ---------------------------------------------------------------------------
std::vector<uint8_t> BuildI64UnsignedDiv() {
    ModuleBuilder mb;
    const V lane = mb.Lane();
    const V hi = mb.mod.EmitCast(
        mb.entry, Cast::ZExt,
        mb.mod.EmitBin(mb.entry, Bin::Add, lane, mb.mod.I32(0x80000000u)), mb.i64_t);
    const V lo = mb.mod.EmitCast(
        mb.entry, Cast::ZExt,
        mb.mod.EmitBin(mb.entry, Bin::Add,
                       mb.mod.EmitBin(mb.entry, Bin::Mul, lane, mb.mod.I32(7u)),
                       mb.mod.I32(0xF0000001u)),
        mb.i64_t);
    const V x = mb.mod.EmitBin(
        mb.entry, Bin::Or,
        mb.mod.EmitBin(mb.entry, Bin::Shl, hi, mb.mod.IntConst(mb.i64_t, 32)),
        lo);
    const V d_hi = mb.mod.EmitCast(
        mb.entry, Cast::ZExt,
        mb.mod.EmitBin(mb.entry, Bin::Add, lane, mb.mod.I32(1u)), mb.i64_t);
    const V d_lo = mb.mod.EmitCast(
        mb.entry, Cast::ZExt,
        mb.mod.EmitBin(mb.entry, Bin::Add, lane, mb.mod.I32(0x12345u)), mb.i64_t);
    const V d = mb.mod.EmitBin(
        mb.entry, Bin::Or,
        mb.mod.EmitBin(mb.entry, Bin::Shl, d_hi, mb.mod.IntConst(mb.i64_t, 33)),
        d_lo);
    const V q = mb.mod.EmitBin(mb.entry, Bin::UDiv, x, d);
    const V r = mb.mod.EmitBin(mb.entry, Bin::URem, x, d);
    mb.StoreWord(mb.entry, lane, 0u, mb.mod.EmitCast(mb.entry, Cast::Trunc, q, mb.i32_t));
    mb.StoreWord(mb.entry, lane, 1u, mb.mod.EmitCast(mb.entry, Cast::Trunc, r, mb.i32_t));
    mb.mod.Terminate(mb.entry, Term::Ret());
    return mb.Finish();
}

void RefI64UnsignedDiv(uint32_t* out) {
    std::fill(out, out + kShapeDwords, 0u);
    for (uint32_t lane = 0; lane < kShapeLanes; ++lane) {
        const uint64_t x = (static_cast<uint64_t>(0x80000000u + lane) << 32) |
                           static_cast<uint32_t>(0xF0000001u + 7u * lane);
        const uint64_t d = (static_cast<uint64_t>(lane + 1u) << 33) |
                           static_cast<uint32_t>(0x12345u + lane);
        uint32_t* slot = out + lane * kShapeDwordsPerLane;
        slot[0] = static_cast<uint32_t>(x / d);
        slot[1] = static_cast<uint32_t>(x % d);
    }
}

// ---------------------------------------------------------------------------
// 6. driver_i64_loop_carry
//
// acc = (lane + 1) + 0x9E3779B97F4A7C15; loop i = 0..7 (64-bit unsigned
// compare): acc = acc * 0x9E3779B97F4A7C15 + lane. word 0 = low 32 bits of
// the final acc, word 1 = high 32 bits.
// ---------------------------------------------------------------------------
constexpr uint64_t kLoopMultiplier = 0x9E3779B97F4A7C15ull;

std::vector<uint8_t> BuildI64LoopCarry() {
    ModuleBuilder mb;
    const V lane = mb.Lane();
    const V lane64 = mb.mod.EmitCast(mb.entry, Cast::ZExt, lane, mb.i64_t);
    const V lane_plus_one = mb.mod.EmitCast(
        mb.entry, Cast::ZExt,
        mb.mod.EmitBin(mb.entry, Bin::Add, lane, mb.mod.I32(1u)), mb.i64_t);
    const V multiplier = mb.mod.IntConst(mb.i64_t, static_cast<int64_t>(kLoopMultiplier));
    const V acc0 = mb.mod.EmitBin(mb.entry, Bin::Add, lane_plus_one, multiplier);
    const V zero64 = mb.mod.IntConst(mb.i64_t, 0);
    const V one64 = mb.mod.IntConst(mb.i64_t, 1);
    const V limit = mb.mod.IntConst(mb.i64_t, 8);

    const size_t header = mb.mod.NewBlock();
    const size_t body = mb.mod.NewBlock();
    const size_t exit = mb.mod.NewBlock();
    mb.mod.Terminate(mb.entry, Term::Br(header));

    const V acc_phi = mb.mod.EmitPhi(header, mb.i64_t);
    const V i_phi = mb.mod.EmitPhi(header, mb.i64_t);
    const V cond = mb.mod.EmitCmp(header, pred::kUltI, i_phi, limit);
    mb.mod.Terminate(header, Term::CondBr(cond, body, exit));

    const V next_acc = mb.mod.EmitBin(
        body, Bin::Add, mb.mod.EmitBin(body, Bin::Mul, acc_phi, multiplier), lane64);
    const V next_i = mb.mod.EmitBin(body, Bin::Add, i_phi, one64);
    mb.mod.Terminate(body, Term::Br(header));
    mb.mod.SetPhi(acc_phi, {{acc0, mb.entry}, {next_acc, body}});
    mb.mod.SetPhi(i_phi, {{zero64, mb.entry}, {next_i, body}});

    const V low = mb.mod.EmitCast(exit, Cast::Trunc, acc_phi, mb.i32_t);
    const V high = mb.mod.EmitCast(
        exit, Cast::Trunc,
        mb.mod.EmitBin(exit, Bin::LShr, acc_phi, mb.mod.IntConst(mb.i64_t, 32)), mb.i32_t);
    mb.StoreWord(exit, lane, 0u, low);
    mb.StoreWord(exit, lane, 1u, high);
    mb.mod.Terminate(exit, Term::Ret());
    return mb.Finish();
}

void RefI64LoopCarry(uint32_t* out) {
    std::fill(out, out + kShapeDwords, 0u);
    for (uint32_t lane = 0; lane < kShapeLanes; ++lane) {
        uint64_t acc = static_cast<uint64_t>(lane + 1u) + kLoopMultiplier;
        for (uint64_t i = 0; i < 8u; ++i) {
            acc = acc * kLoopMultiplier + lane;
        }
        uint32_t* slot = out + lane * kShapeDwordsPerLane;
        slot[0] = static_cast<uint32_t>(acc & 0xFFFFFFFFu);
        slot[1] = static_cast<uint32_t>(acc >> 32);
    }
}

}  // namespace

const std::vector<Shape>& DriverMiscompileShapes() {
    static const std::vector<Shape> shapes = {
        {"driver_fma_contraction", "fma contraction",
         "f32 mul followed by add whose exact product needs 25 bits", 
         "Separately rounded mul and add return zero; a contracted fused FMA returns the "
         "2^-46 remainder.",
         &BuildFmaContraction, &RefFmaContraction},
        {"driver_signed_zero", "signed zero",
         "f32 0.0 - x and x + 0.0 over +0.0, -0.0 and normals",
         "Subtracting from +0.0 and adding +0.0 must keep the IEEE sign of zero for both "
         "zero inputs.",
         &BuildSignedZero, &RefSignedZero},
        {"driver_nan_compare", "NaN compare",
         "ordered and unordered f32 compare predicates over NaN, inf, -1, -0",
         "The four predicate bits olt, uno, oeq and one over a NaN, infinity, negative "
         "value and negative zero.",
         &BuildNanCompare, &RefNanCompare},
        {"driver_i32_signed_div", "i32 signed divide",
         "signed 32-bit divide and remainder with negative operands", 
         "Truncating signed division and the remainder it implies for negative operands.",
         &BuildI32SignedDiv, &RefI32SignedDiv},
        {"driver_i64_unsigned_div", "i64 unsigned divide",
         "64-bit unsigned divide and remainder with high bits set", 
         "Full-width unsigned 64-bit division and remainder, not a 32-bit lowering.",
         &BuildI64UnsignedDiv, &RefI64UnsignedDiv},
        {"driver_i64_loop_carry", "i64 loop carry",
         "64-bit loop-carried accumulator in an 8-iteration counted loop", 
         "A loop-carried 64-bit multiply-add with a 64-bit unsigned loop compare.",
         &BuildI64LoopCarry, &RefI64LoopCarry},
    };
    return shapes;
}

std::vector<uint8_t> BuildShapeContainer(const Shape& shape) {
    if (shape.build == nullptr) return {};
    return shape.build();
}

const Shape* FindShape(const char* name) {
    if (name == nullptr) return nullptr;
    for (const Shape& shape : DriverMiscompileShapes()) {
        if (std::strcmp(shape.name, name) == 0) return &shape;
    }
    return nullptr;
}

const char* CpuReferenceLabel(const char* result) noexcept {
    if (result == nullptr) return "n/a";
    if (std::strcmp(result, "pass") == 0) return "matched";
    if (std::strcmp(result, "finding") == 0) return "mismatched";
    return "n/a";
}

std::string AttributionLine(const std::string& adapter, const char* shape, const char* result,
                            const char* cpu_ref) {
    std::ostringstream line;
    line << "[blackwall-conformance-attribution] adapter=\"" << adapter << "\" shape=" << shape
         << " result=" << result << " cpu_ref=" << cpu_ref;
    return line.str();
}

std::string AttributionSummaryLine(const AttributionTally& tally) {
    std::ostringstream line;
    line << "[blackwall-conformance-attribution-summary] adapters=" << tally.adapters
         << " shapes=" << tally.shapes << " matched=" << tally.matched
         << " mismatched=" << tally.mismatched << " skipped=" << tally.skipped
         << " failed=" << tally.failed;
    return line.str();
}

}  // namespace blackwall::gpu::conformance
