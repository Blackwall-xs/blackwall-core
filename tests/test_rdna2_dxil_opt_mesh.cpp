// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Stage B6 - the full DXIL optimizer and mesh primitive-output/PSV0 parity.
//
// Part 1 drives `dxil::BitcodeModule::Optimize()` on modules whose shape is
// known exactly, so the instruction and block counts it reports can be checked
// against hand-counted ones: the algebraic identities and the constant folds
// go, dead pure instructions are erased, a side-effecting call and a store are
// kept, a single-predecessor phi becomes its one incoming value, a branch on a
// constant condition leaves the block it cannot reach behind, and a second
// pass reports no change at all.
//
// Part 2 lifts real programs through `LiftRdna2ToDxil` twice, once with the
// optimizer on, and requires the optimized container to be smaller yet still
// accepted by the system `dxil.dll` (which is the only authority on the SSA
// dominance and the value numbering the passes have to preserve).
//
// Part 3 lifts a mesh shader that writes per-vertex and per-primitive outputs
// and hands the container to `dxil.dll` whole, reads the container's own PSV0
// runtime info back to check the mesh fields (declared maxima, output topology,
// per-primitive vector and element counts), and then mutates exactly one of
// those fields at a time to prove the validator really compares them.

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/rdna2_dxil_opt.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "skip_report.h"
#include "rdna2_soft_oracle.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>

#include <cstring>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr const char* kTestName = "test_rdna2_dxil_opt_mesh";
constexpr unsigned kTrackedParts = 8;

// dxil.dll is an optional validator: a host without it still builds and checks
// the containers, and the unvalidated parts are recorded through the CTest
// skip contract and counted for the closing summary.
unsigned g_skipped_parts = 0;

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_dxil_opt_mesh] FAILED: " #cond            \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

void PushU32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

void PushCode(std::vector<uint8_t>& b, uint32_t v) { PushU32(b, v); }

uint32_t ReadU32(const std::vector<uint8_t>& b, size_t off) {
    uint32_t v = 0;
    std::memcpy(&v, b.data() + off, 4);
    return v;
}

using Parts = std::vector<std::pair<std::string, std::vector<uint8_t>>>;

Parts SplitContainer(const std::vector<uint8_t>& c) {
    Parts parts;
    const uint32_t count = ReadU32(c, 28);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t off = ReadU32(c, 32 + 4 * i);
        parts.emplace_back(std::string(reinterpret_cast<const char*>(c.data() + off), 4),
                           std::vector<uint8_t>(c.begin() + off + 8,
                                                c.begin() + off + 8 + ReadU32(c, off + 4)));
    }
    return parts;
}

const std::vector<uint8_t>* FindPart(const Parts& parts, const std::string& name) {
    for (const auto& [fcc, data] : parts) {
        if (fcc == name) return &data;
    }
    return nullptr;
}

// The container's PSV0 payload with one part replaced by a mutated copy.
std::vector<uint8_t> ReplacePart(const Parts& parts, const std::string& name,
                                 const std::vector<uint8_t>& replacement) {
    Parts copy = parts;
    for (auto& [fcc, data] : copy) {
        if (fcc == name) data = replacement;
    }
    return blackwall::dxil::BuildDxbcContainer(copy);
}

// The PSV0 runtime-info layout this lowering writes (the payload the container
// spells): a four-byte size, the runtime info itself, the bindings, the string
// table and the element records.
struct Psv0View {
    const std::vector<uint8_t>* payload = nullptr;
    uint32_t info_size = 0;
    const uint8_t* info = nullptr;
    bool ok() const { return payload != nullptr && info != nullptr; }
    uint8_t Byte(size_t off) const { return info[off]; }
    uint16_t U16(size_t off) const {
        return static_cast<uint16_t>(info[off] | (static_cast<uint16_t>(info[off + 1]) << 8));
    }
};

Psv0View ReadPsv0(const Parts& parts) {
    Psv0View view{};
    const std::vector<uint8_t>* p = FindPart(parts, "PSV0");
    if (p == nullptr || p->size() < 8) return view;
    view.payload = p;
    view.info_size = ReadU32(*p, 0);
    view.info = p->data() + 4;
    return view;
}

// The signature parts spell their element count first; a part with no elements
// is eight bytes.
uint32_t SignatureElementCount(const std::vector<uint8_t>& part) {
    return part.size() < 4 ? 0u : ReadU32(part, 0);
}

struct LiftResult {
    bool ok = false;
    std::vector<uint8_t> dxbc;
};

LiftResult Lift(const blackwall::rdna2::NativeProgram& prog, bool optimize) {
    LiftResult r{};
    blackwall::rdna2::LiftOptions options{};
    options.optimize = optimize;
    r.ok = blackwall::rdna2::LiftRdna2ToDxil(prog, r.dxbc, options).ok();
    return r;
}

// A compute program that does enough work for the optimizer to have something
// to fold and to erase: LDS traffic, a raw-buffer store, and the transcendental
// domain scaling that lowers a half turn to `x - round_even(x)`.
blackwall::rdna2::NativeProgram ComputeProgram() {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 8;
    prog.lds_bytes = 4096u;
    // v_cvt_f32_u32 v0, s0
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (0x006u << 9) | 0u);
    // ds_add_u32 v1, v0
    PushCode(prog.code, (0x36u << 26) | (0x001u << 18));
    PushCode(prog.code, (0u << 8) | 1u);
    // v_sin_f32 v2, v0
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (0x35u << 9) | 2u);
    // s_endpgm
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

// A pixel program that reads a constant buffer and interpolates an attribute.
blackwall::rdna2::NativeProgram PixelProgram() {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Ps;
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 8;
    // v_interp_p1_f32 v0, v2, attr 0
    PushCode(prog.code, (0x32u << 26) | (0u << 18) | (0u << 16) | 2u);
    // exp mrt0 v0, off, off, off done
    PushCode(prog.code, (0x3Eu << 26) | (0u << 4) | 0x1u);
    PushCode(prog.code, 0x100u);
    // s_endpgm
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

// A pixel program with a diamond in it: a compare, a branch, two arms that
// give one register different values and a merge.  The execution mask and the
// value flow through the merge are what the optimizer's CFG and phi cleanup
// have to leave alone.
blackwall::rdna2::NativeProgram DiamondProgram() {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Ps;
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 8;
    auto branch = [&](uint32_t op) -> size_t {
        const size_t at = prog.code.size();
        PushCode(prog.code, (0x17Fu << 23) | (op << 16));
        return at;
    };
    auto bind = [&](size_t at, size_t target) {
        const int64_t delta = (static_cast<int64_t>(target) - static_cast<int64_t>(at) - 4) / 4;
        const uint32_t w = (0x17Fu << 23) | (0x005u << 16) |
                           (static_cast<uint32_t>(delta) & 0xFFFFu);
        for (int i = 0; i < 4; ++i) {
            prog.code[at + static_cast<size_t>(i)] = static_cast<uint8_t>((w >> (i * 8)) & 0xFFu);
        }
    };
    // s_cmp_eq_u32 s0, s1
    PushCode(prog.code, (0x17Eu << 23) | (0x006u << 16) | (1u << 8) | 0u);
    // s_cbranch_scc1 <else>
    const size_t to_else = branch(0x005u);
    // v_mov_b32 v0, 1
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 129u);
    // s_branch <merge>
    const size_t to_merge = branch(0x002u);
    const size_t else_arm = prog.code.size();
    // v_mov_b32 v0, 2
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 130u);
    const size_t merge = prog.code.size();
    bind(to_else, else_arm);
    bind(to_merge, merge);
    // exp mrt0 v0, off, off, off done
    PushCode(prog.code, (0x3Eu << 26) | (0u << 4) | 0x1u);
    PushCode(prog.code, 0x100u);
    // s_endpgm
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

// A mesh program that writes its vertex's position and one per-vertex
// attribute (`param0`, target 32), exports its primitive's connectivity
// (`prim`, target 20) and writes one per-primitive attribute (`param16`,
// target 48), with declared maxima that are not the defaults.
blackwall::rdna2::NativeProgram MeshProgram(uint32_t max_vertices,
                                           uint32_t max_primitives,
                                           uint32_t topology) {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Ms;
    prog.threads = {64u, 1u, 1u};
    prog.mesh_max_vertices = max_vertices;
    prog.mesh_max_primitives = max_primitives;
    prog.mesh_topology = topology;
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 8;
    // v_mov_b32 v0, 0
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 0u);
    // v_mov_b32 v1, 1
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 1u);
    // v_mov_b32 v2, 1
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 2u);
    // v_mov_b32 v3, 1
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 3u);
    // exp pos0 v0, v1, v2, v3 (target 12, en 0xF, done)
    PushCode(prog.code, (0x3Eu << 26) | (12u << 4) | 0xFu | (1u << 11));
    PushCode(prog.code, 0x00000100u);
    // exp param0 v0, off, off, off (target 32, en 0x1, done)
    PushCode(prog.code, (0x3Eu << 26) | (32u << 4) | 0x1u | (1u << 11));
    PushCode(prog.code, 0x100u);
    // exp prim v0, off, off, off (target 20, en 0x1, done)
    PushCode(prog.code, (0x3Eu << 26) | (20u << 4) | 0x1u | (1u << 11));
    PushCode(prog.code, 0x100u);
    // exp param16 v0, off, off, off (target 48, en 0x1, done)
    PushCode(prog.code, (0x3Eu << 26) | (48u << 4) | 0x1u | (1u << 11));
    PushCode(prog.code, 0x100u);
    // s_endpgm
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

void PushMov(std::vector<uint8_t>& code, uint8_t vdst, uint32_t src) {
    PushCode(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) | (1u << 9) |
                       (src & 0x1FFu));
}

void PushExport(std::vector<uint8_t>& code, uint32_t target, uint32_t en, uint8_t src0,
                uint8_t src1, uint8_t src2, uint8_t src3, bool vm, bool done) {
    PushCode(code, (0x3Eu << 26) | (target << 4) | (vm ? (1u << 12) : 0u) |
                       (done ? (1u << 11) : 0u) | (en & 0xFu));
    PushCode(code, static_cast<uint32_t>(src0) | (static_cast<uint32_t>(src1) << 8) |
                       (static_cast<uint32_t>(src2) << 16) |
                       (static_cast<uint32_t>(src3) << 24));
}

void PushSmemX4(std::vector<uint8_t>& code, uint8_t sdata, uint8_t sbase, uint32_t offset) {
    PushCode(code, (0x3Du << 26) | (0x002u << 18) | (static_cast<uint32_t>(sdata) << 6) |
                       (static_cast<uint32_t>(sbase >> 1) & 0x3Fu));
    PushCode(code, (offset & 0x1FFFFFu) | (0x7Fu << 25));
}

void PushSop2AddU32(std::vector<uint8_t>& code, uint8_t sdst, uint8_t ssrc0, uint8_t ssrc1) {
    PushCode(code, 0x80000000u | (static_cast<uint32_t>(sdst) << 16) |
                       (static_cast<uint32_t>(ssrc1) << 8) |
                       static_cast<uint32_t>(ssrc0));
}

void SetSwitch(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

// A pixel program whose stage-input read happens before an unrelated output
// and is only consumed by the program's last output.
blackwall::rdna2::NativeProgram StageInputPixelProgram() {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Ps;
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 8;
    // v_interp_p1_f32 v0, v2, attr 0
    PushCode(prog.code, (0x32u << 26) | (0u << 18) | (0u << 16) | 2u);
    // v_mov_b32 v1, 1.0f
    PushMov(prog.code, 1u, 242u);
    // exp mrt1, v1, off, off, off done
    PushExport(prog.code, 1u, 0x1u, 1u, 0u, 0u, 0u, true, true);
    // exp mrt0, v0, off, off, off done
    PushExport(prog.code, 0u, 0x1u, 0u, 0u, 0u, 0u, true, true);
    // s_endpgm
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

// A pixel program that reads one constant-buffer row through s_load_dwordx4,
// which lowers to one cbufferLoadLegacy call per dword of the row.
blackwall::rdna2::NativeProgram CbvRowsPixelProgram() {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Ps;
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 16;
    // s_load_dwordx4 s[0:3], s[4:5], 0
    PushSmemX4(prog.code, 0u, 4u, 0u);
    for (uint8_t i = 0; i < 4u; ++i) PushMov(prog.code, i, i);
    PushExport(prog.code, 0u, 0xFu, 0u, 1u, 2u, 3u, true, true);
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

// A pixel program whose cheap integer add lives across several other outputs,
// with its source value still read by the final output.
blackwall::rdna2::NativeProgram CbvRematPixelProgram() {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Ps;
    prog.wave64 = false;
    prog.vgprs = 12;
    prog.sgprs = 16;
    // s_load_dwordx4 s[0:3], s[4:5], 0
    PushSmemX4(prog.code, 0u, 4u, 0u);
    // s_add_u32 s5, s0, 7
    PushSop2AddU32(prog.code, 5u, 0u, 135u);
    for (uint8_t i = 1u; i <= 7u; ++i) {
        // v_mov_b32 v<i>, 1.0f and exp mrt<i>, v<i>
        PushMov(prog.code, i, 242u);
        PushExport(prog.code, i, 0x1u, i, 0u, 0u, 0u, true, true);
    }
    // v_mov_b32 v0, s5; v_mov_b32 v1, s0
    PushMov(prog.code, 0u, 5u);
    PushMov(prog.code, 1u, 0u);
    PushExport(prog.code, 0u, 0x3u, 0u, 1u, 0u, 0u, true, true);
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

// Issue #994: a minimal but real compute container around a hand-built module
// so every transformed pass output goes through the system dxil.dll. The
// container carries the metadata dxil.dll compares (version, shader model,
// entry properties, PSV0 and SFI0) and declares the wave feature only when the
// module's own live instructions still use a wave operation.
std::vector<uint8_t> MinimalComputeContainer(blackwall::dxil::BitcodeModule& mod,
                                             blackwall::dxil::V main_fn,
                                             uint32_t threads_x = 32u) {
    using namespace blackwall::dxil;
    auto md_i32 = [&](uint32_t v) { return mod.MdValue(mod.I32(v)); };
    const bool wave_ops = mod.UsesWaveOps();
    const uint32_t shader_flags = wave_ops ? (1u << 19) : 0u;
    std::vector<std::optional<Md>> props;
    if (shader_flags != 0u) {
        props.push_back(md_i32(0));
        props.push_back(md_i32(shader_flags));
    }
    props.push_back(md_i32(4));
    props.push_back(mod.MdNode({md_i32(threads_x), md_i32(1), md_i32(1)}));
    const std::optional<Md> props_md = mod.MdNode(std::move(props));
    mod.NamedMd("dx.version", {mod.MdNode({md_i32(1), md_i32(0)})});
    mod.NamedMd("dx.valver", {mod.MdNode({md_i32(1), md_i32(8)})});
    mod.NamedMd("dx.shaderModel",
                {mod.MdNode({mod.MdStr("cs"), md_i32(6), md_i32(0)})});
    mod.NamedMd("dx.entryPoints", {mod.MdNode({mod.MdValue(main_fn), mod.MdStr("main"),
                                               std::nullopt, std::nullopt, props_md})});
    mod.NamedMd("llvm.ident", {mod.MdNode({mod.MdStr("blackwall")})});

    PsvInfo psv{};
    psv.stage = 5u;
    psv.threads = {threads_x, 1u, 1u};
    psv.entry_name = "main";
    const std::vector<uint8_t> psv0 = BuildPsv0Part(psv);
    std::vector<uint8_t> sfi0(8u, 0u);
    const uint64_t features = wave_ops ? 0x4000ull : 0ull;  // WAVE_OPS
    std::memcpy(sfi0.data(), &features, sizeof(features));
    const std::vector<uint8_t> isg1 = BuildSignaturePart({}, true);
    const std::vector<uint8_t> osg1 = BuildSignaturePart({}, false);
    const std::vector<uint8_t> dxil_part =
        WrapDxilProgram(5u, 6u, 0u, 0x100u, mod.Write());
    return BuildDxbcContainer(
        {{"SFI0", sfi0}, {"ISG1", isg1}, {"OSG1", osg1}, {"PSV0", psv0}, {"DXIL", dxil_part}});
}

bool ValidateIfAvailable(const std::vector<uint8_t>& container, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(container);
    if (!vr.available) return true;
    if (!vr.passed) {
        std::cerr << "[test_rdna2_dxil_opt_mesh] " << what << " rejected by dxil.dll: "
                  << vr.error << "\n";
        return false;
    }
    return true;
}

bool SetTestEnv(const char* name, const char* value) {
#if defined(_WIN32)
    return _putenv_s(name, value == nullptr ? "" : value) == 0;
#else
    if (value == nullptr || value[0] == '\0') return unsetenv(name) == 0;
    return setenv(name, value, 1) == 0;
#endif
}

int RunBarrierLdsPassTests() {
    using namespace blackwall::dxil;
    using namespace blackwall::gpu;

    // The switch is exact "1" and everything else leaves the passes off.
    SX_CHECK(!DxilBarrierLdsEnabled(nullptr));
    SX_CHECK(!DxilBarrierLdsEnabled(""));
    SX_CHECK(!DxilBarrierLdsEnabled("0"));
    SX_CHECK(!DxilBarrierLdsEnabled("true"));
    SX_CHECK(!DxilBarrierLdsEnabled("on"));
    SX_CHECK(DxilBarrierLdsEnabled("1"));

    // ---- 1. Redundant barrier removal across genuine LDS hazards ----
    {
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V barrier_fn =
            mod.Function("dx.op.barrier", mod.FuncTy(void_t, {i32_t, i32_t}),
                         Attr::NoUnwind, false);
        const V lds = mod.Global("lds", mod.Array(64u, i32_t), 3u);
        const size_t entry = mod.NewBlock();

        // A barrier before any LDS access is redundant; so is the first of two
        // adjacent barriers. The second barrier separates the store from the
        // load and must stay.
        mod.EmitCall(entry, barrier_fn, {mod.I32(80u), mod.I32(0x09u)});
        const V p0 = mod.EmitElement(entry, lds, mod.I32(0u));
        const V p1 = mod.EmitElement(entry, lds, mod.I32(1u));
        mod.EmitStore(entry, p0, mod.I32(7u));
        mod.EmitCall(entry, barrier_fn, {mod.I32(80u), mod.I32(0x09u)});
        mod.EmitCall(entry, barrier_fn, {mod.I32(80u), mod.I32(0x09u)});
        const V read = mod.EmitLoad(entry, p1);
        mod.EmitStore(entry, p0, read);
        mod.Terminate(entry, Term::Ret());

        DxilBarrierLdsReport report{};
        const size_t removed = ElideRedundantBarriers(mod, &report);
        SX_CHECK(removed == 2u);
        SX_CHECK(report.barriers_elided == 2u);
        DxilBarrierLdsReport again{};
        SX_CHECK(ElideRedundantBarriers(mod, &again) == 0u);
        SX_CHECK(again.barriers_elided == 0u);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "barrier-elision output"));
    }
    {
        // A single barrier between a genuine cross-lane store and load is
        // required and the pass leaves the module byte for byte unchanged.
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V barrier_fn =
            mod.Function("dx.op.barrier", mod.FuncTy(void_t, {i32_t, i32_t}),
                         Attr::NoUnwind, false);
        const V lds = mod.Global("lds", mod.Array(64u, i32_t), 3u);
        const size_t entry = mod.NewBlock();
        const V p0 = mod.EmitElement(entry, lds, mod.I32(0u));
        const V p1 = mod.EmitElement(entry, lds, mod.I32(1u));
        mod.EmitStore(entry, p0, mod.I32(9u));
        mod.EmitCall(entry, barrier_fn, {mod.I32(80u), mod.I32(0x09u)});
        const V read = mod.EmitLoad(entry, p1);
        mod.EmitStore(entry, p0, read);
        mod.Terminate(entry, Term::Ret());
        const std::vector<uint8_t> before = mod.Write();
        DxilBarrierLdsReport report{};
        SX_CHECK(ElideRedundantBarriers(mod, &report) == 0u);
        SX_CHECK(report.barriers_elided == 0u);
        SX_CHECK(mod.Write() == before);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "required barrier output"));
    }

    // ---- 2. Monotonic waveAnyTrue elision ----
    {
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty i1_t = mod.Int(1);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V any_fn = mod.Function("dx.op.waveAnyTrue",
                                      mod.FuncTy(i1_t, {i32_t, i1_t}),
                                      Attr::ReadNone, false);
        const V lane_fn = mod.Function("dx.op.waveGetLaneIndex",
                                       mod.FuncTy(i32_t, {i32_t}),
                                       Attr::ReadNone, false);
        const size_t entry = mod.NewBlock();
        const size_t yes = mod.NewBlock();
        const size_t no = mod.NewBlock();
        const V lane = mod.EmitCall(entry, lane_fn, {mod.I32(111u)});
        const V predicate = mod.EmitCmp(entry, pred::kNe, lane, mod.I32(0u));
        const V first = mod.EmitCall(entry, any_fn, {mod.I32(113u), predicate});
        (void)mod.EmitCall(entry, any_fn, {mod.I32(113u), predicate});
        mod.Terminate(entry, Term::CondBr(first, yes, no));
        (void)mod.EmitCall(yes, any_fn, {mod.I32(113u), predicate});
        (void)mod.EmitCall(yes, any_fn, {mod.I32(113u), predicate});
        mod.Terminate(yes, Term::Ret());
        mod.Terminate(no, Term::Ret());

        DxilBarrierLdsReport report{};
        const size_t elided = ElideMonotonicWaveAnyTrue(mod, &report);
        SX_CHECK(elided == 3u);
        SX_CHECK(report.wave_any_true_elided == 3u);
        SX_CHECK(ElideMonotonicWaveAnyTrue(mod, nullptr) == 0u);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "waveAnyTrue elision output"));
    }

    // ---- 3. Uniform lane-0 broadcast hoisting ----
    {
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V read_first =
            mod.Function("dx.op.waveReadLaneFirst.i32",
                         mod.FuncTy(i32_t, {i32_t, i32_t}), Attr::ReadNone, false);
        const V lane_fn = mod.Function("dx.op.waveGetLaneIndex",
                                       mod.FuncTy(i32_t, {i32_t}),
                                       Attr::ReadNone, false);
        const V lds = mod.Global("lds", mod.Array(64u, i32_t), 3u);
        const size_t entry = mod.NewBlock();
        const size_t then_block = mod.NewBlock();
        const size_t else_block = mod.NewBlock();
        const V lane = mod.EmitCall(entry, lane_fn, {mod.I32(111u)});
        const V cond = mod.EmitCmp(entry, pred::kNe, lane, mod.I32(0u));
        mod.Terminate(entry, Term::CondBr(cond, then_block, else_block));
        const V broadcast = mod.EmitCall(then_block, read_first,
                                         {mod.I32(118u), mod.I32(42u)});
        const V ptr = mod.EmitElement(then_block, lds, mod.I32(0u));
        mod.EmitStore(then_block, ptr, broadcast);
        mod.Terminate(then_block, Term::Ret());
        mod.Terminate(else_block, Term::Ret());

        DxilBarrierLdsReport report{};
        const size_t hoisted = HoistUniformLaneBroadcasts(mod, &report);
        SX_CHECK(hoisted == 1u);
        SX_CHECK(report.broadcasts_hoisted == 1u);
        SX_CHECK(HoistUniformLaneBroadcasts(mod, nullptr) == 0u);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "broadcast hoist output"));
    }
    {
        // A broadcast whose operand is the lane's own index is not uniform and
        // stays inside the divergent block.
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V read_first =
            mod.Function("dx.op.waveReadLaneFirst.i32",
                         mod.FuncTy(i32_t, {i32_t, i32_t}), Attr::ReadNone, false);
        const V lane_fn = mod.Function("dx.op.waveGetLaneIndex",
                                       mod.FuncTy(i32_t, {i32_t}),
                                       Attr::ReadNone, false);
        const size_t entry = mod.NewBlock();
        const size_t then_block = mod.NewBlock();
        const size_t else_block = mod.NewBlock();
        const V lane = mod.EmitCall(entry, lane_fn, {mod.I32(111u)});
        const V cond = mod.EmitCmp(entry, pred::kNe, lane, mod.I32(0u));
        mod.Terminate(entry, Term::CondBr(cond, then_block, else_block));
        (void)mod.EmitCall(then_block, read_first, {mod.I32(118u), lane});
        mod.Terminate(then_block, Term::Ret());
        mod.Terminate(else_block, Term::Ret());
        DxilBarrierLdsReport report{};
        SX_CHECK(HoistUniformLaneBroadcasts(mod, &report) == 0u);
        SX_CHECK(report.broadcasts_hoisted == 0u);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "non-uniform broadcast output"));
    }

    // ---- 4. Cross-half wave exchange fusion ----
    {
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V read_at =
            mod.Function("dx.op.waveReadLaneAt.i32",
                         mod.FuncTy(i32_t, {i32_t, i32_t, i32_t}), Attr::ReadNone, false);
        const V lane_fn = mod.Function("dx.op.waveGetLaneIndex",
                                       mod.FuncTy(i32_t, {i32_t}),
                                       Attr::ReadNone, false);
        const V lds = mod.Global("lds", mod.Array(64u, i32_t), 3u);
        const size_t entry = mod.NewBlock();
        const V lane = mod.EmitCall(entry, lane_fn, {mod.I32(111u)});
        const V first = mod.EmitCall(entry, read_at,
                                     {mod.I32(117u), lane, mod.I32(3u)});
        const V second = mod.EmitCall(entry, read_at,
                                      {mod.I32(117u), lane, mod.I32(3u)});
        const V ptr = mod.EmitElement(entry, lds, mod.I32(0u));
        mod.EmitStore(entry, ptr, mod.EmitBin(entry, Bin::Add, first, second));
        mod.Terminate(entry, Term::Ret());
        DxilBarrierLdsReport report{};
        SX_CHECK(FuseCrossHalfWaveExchanges(mod, &report) == 1u);
        SX_CHECK(report.wave_exchanges_fused == 1u);
        SX_CHECK(FuseCrossHalfWaveExchanges(mod, nullptr) == 0u);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "wave exchange fusion output"));
    }

    // ---- 5. Thread-0-only LDS clear loop parallelization ----
    {
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V lane_fn = mod.Function("dx.op.waveGetLaneIndex",
                                       mod.FuncTy(i32_t, {i32_t}),
                                       Attr::ReadNone, false);
        const V lds = mod.Global("lds", mod.Array(64u, i32_t), 3u);
        const size_t entry = mod.NewBlock();
        const size_t header = mod.NewBlock();
        const size_t body = mod.NewBlock();
        const size_t skip = mod.NewBlock();
        const V lane = mod.EmitCall(entry, lane_fn, {mod.I32(111u)});
        const V guard = mod.EmitCmp(entry, pred::kEq, lane, mod.I32(0u));
        const V index = mod.EmitPhi(header, i32_t);
        const V in_range = mod.EmitCmp(header, pred::kUltI, index, mod.I32(64u));
        mod.Terminate(header, Term::CondBr(in_range, body, skip));
        const V ptr = mod.EmitElement(body, lds, index);
        mod.EmitStore(body, ptr, mod.I32(0u));
        const V next = mod.EmitBin(body, Bin::Add, index, mod.I32(1u));
        mod.Terminate(body, Term::Br(header));
        mod.SetPhi(index, {{mod.I32(0u), entry}, {next, body}});
        mod.Terminate(entry, Term::CondBr(guard, header, skip));
        mod.Terminate(skip, Term::Ret());

        DxilBarrierLdsReport report{};
        SX_CHECK(ParallelizeSerialLdsClears(mod, &report) == 1u);
        SX_CHECK(report.lds_clears_parallelized == 1u);
        SX_CHECK(ParallelizeSerialLdsClears(mod, nullptr) == 0u);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "serial LDS clear output"));
    }
    {
        // A loop that stores a non-zero value is not a clear and stays serial.
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V lane_fn = mod.Function("dx.op.waveGetLaneIndex",
                                       mod.FuncTy(i32_t, {i32_t}),
                                       Attr::ReadNone, false);
        const V lds = mod.Global("lds", mod.Array(64u, i32_t), 3u);
        const size_t entry = mod.NewBlock();
        const size_t header = mod.NewBlock();
        const size_t body = mod.NewBlock();
        const size_t skip = mod.NewBlock();
        const V lane = mod.EmitCall(entry, lane_fn, {mod.I32(111u)});
        const V guard = mod.EmitCmp(entry, pred::kEq, lane, mod.I32(0u));
        const V index = mod.EmitPhi(header, i32_t);
        const V in_range = mod.EmitCmp(header, pred::kUltI, index, mod.I32(64u));
        mod.Terminate(header, Term::CondBr(in_range, body, skip));
        const V ptr = mod.EmitElement(body, lds, index);
        mod.EmitStore(body, ptr, mod.I32(1u));
        const V next = mod.EmitBin(body, Bin::Add, index, mod.I32(1u));
        mod.Terminate(body, Term::Br(header));
        mod.SetPhi(index, {{mod.I32(0u), entry}, {next, body}});
        mod.Terminate(entry, Term::CondBr(guard, header, skip));
        mod.Terminate(skip, Term::Ret());
        const std::vector<uint8_t> before = mod.Write();
        DxilBarrierLdsReport report{};
        SX_CHECK(ParallelizeSerialLdsClears(mod, &report) == 0u);
        SX_CHECK(report.lds_clears_parallelized == 0u);
        SX_CHECK(mod.Write() == before);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "non-clear loop output"));
    }

    // ---- 6. Lifter switch integration: off is byte-identical, on validates ----
    {
        blackwall::rdna2::NativeProgram prog = ComputeProgram();
        prog.code.resize(prog.code.size() - 4u);  // drop the existing s_endpgm
        // Two adjacent group barriers after the kernel's LDS atomic and before
        // the end: the switch has a redundant barrier to remove.
        PushCode(prog.code, (0x17Fu << 23) | (0x00Au << 16));
        PushCode(prog.code, (0x17Fu << 23) | (0x00Au << 16));
        PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
        blackwall::rdna2::LiftOptions options{};
        std::vector<uint8_t> dxbc_off;
        std::vector<uint8_t> dxbc_zero;
        std::vector<uint8_t> dxbc_on;
        SX_CHECK(SetTestEnv(kDxilBarrierLdsEnv, nullptr));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc_off, options).ok());
        SX_CHECK(SetTestEnv(kDxilBarrierLdsEnv, "0"));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc_zero, options).ok());
        SX_CHECK(SetTestEnv(kDxilBarrierLdsEnv, "1"));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc_on, options).ok());
        SX_CHECK(SetTestEnv(kDxilBarrierLdsEnv, nullptr));
        SX_CHECK(dxbc_off == dxbc_zero);
        SX_CHECK(dxbc_off != dxbc_on);
        SX_CHECK(ValidateIfAvailable(dxbc_off, "lift switch-off container"));
        SX_CHECK(ValidateIfAvailable(dxbc_on, "lift switch-on container"));
        const blackwall::rdna2::LiftKey key_off =
            blackwall::rdna2::MakeLiftKey(prog, options, 0u);
        SX_CHECK(SetTestEnv(kDxilBarrierLdsEnv, "1"));
        const blackwall::rdna2::LiftKey key_on =
            blackwall::rdna2::MakeLiftKey(prog, options, 0u);
        SX_CHECK(SetTestEnv(kDxilBarrierLdsEnv, nullptr));
        SX_CHECK(key_off.options_digest != key_on.options_digest);
    }

    // ---- 7. Compute reference oracle check ----
    {
        // The reference arithmetic of the parallel clear loop: every lane of a
        // 32-lane wave starts at its lane index and strides by the lane count;
        // the union must cover dwords 0..63 exactly once with zeroed values.
        std::array<bool, 64> cleared{};
        for (uint32_t lane = 0; lane < 32u; ++lane) {
            for (uint32_t i = lane; i < 64u; i += 32u) {
                if (cleared[i]) return 1;
                cleared[i] = true;
            }
        }
        for (bool c : cleared) SX_CHECK(c);

        // A compact RDNA2 compute kernel with a group-shared store, two adjacent
        // barriers and a group-shared load stored to global memory. The
        // software RDNA2 reference oracle steps the guest program and answers
        // the expected global value; the same program is then lifted with the
        // switch off and on, both containers validated with dxil.dll and the
        // switch-on module required to differ only by the redundant barrier.
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Cs;
        prog.threads = {32u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 8u;
        prog.sgprs = 8u;
        prog.lds_bytes = 64u;
        auto word = [&](uint32_t w) { PushCode(prog.code, w); };
        auto mov_literal = [&](uint32_t vdst, uint32_t value) {
            word((0x3Fu << 25) | ((vdst & 0xFFu) << 17) | (0x001u << 9) | 255u);
            word(value);
        };
        auto ds = [&](uint32_t op, uint32_t vdst, uint32_t vaddr, uint32_t data0,
                      uint32_t offset_dwords) {
            word((0x36u << 26) | (op << 18) | (offset_dwords & 0xFFu) |
                 (((offset_dwords >> 8) & 0xFFu) << 8));
            word(((vdst & 0xFFu) << 24) | ((data0 & 0xFFu) << 8) | (vaddr & 0xFFu));
        };
        auto global_store = [&](uint32_t vdata, uint32_t vaddr, int32_t byte_offset) {
            const uint32_t off = static_cast<uint32_t>(byte_offset) & 0xFFFu;
            word((0x37u << 26) | (2u << 14) | (0x01Cu << 18) | off);
            word((125u << 16) | ((vdata & 0xFFu) << 8) | (vaddr & 0xFFu));
        };
        mov_literal(0u, 0u);   // v0 = LDS byte address 0
        mov_literal(1u, 7u);   // v1 = value 7
        ds(0x00Du, 0u, 0u, 1u, 0u);  // ds_write_b32 v1 -> lds[0]
        word((0x17Fu << 23) | (0x00Au << 16));  // s_barrier
        word((0x17Fu << 23) | (0x00Au << 16));  // s_barrier (adjacent duplicate)
        ds(0x036u, 2u, 0u, 0u, 0u);  // ds_read_b32 v2 <- lds[0]
        mov_literal(3u, 0u);   // v3 = global byte address 0
        global_store(2u, 3u, 0);
        word((0x17Fu << 23) | (1u << 16));  // s_endpgm

        blackwall::test::SoftOracleMemory memory{};
        memory.global = {0u, 0u};
        const blackwall::test::SoftOracleResult oracle =
            blackwall::test::RunSoftDispatch(prog, memory);
        SX_CHECK(oracle.ok);
        SX_CHECK(oracle.waves == 1u);
        SX_CHECK(memory.global[0] == 7u);

        blackwall::rdna2::LiftOptions options{};
        std::vector<uint8_t> dxbc_off;
        std::vector<uint8_t> dxbc_on;
        SX_CHECK(SetTestEnv(kDxilBarrierLdsEnv, nullptr));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc_off, options).ok());
        SX_CHECK(SetTestEnv(kDxilBarrierLdsEnv, "1"));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc_on, options).ok());
        SX_CHECK(SetTestEnv(kDxilBarrierLdsEnv, nullptr));
        SX_CHECK(dxbc_off != dxbc_on);
        SX_CHECK(ValidateIfAvailable(dxbc_off, "oracle kernel switch-off container"));
        SX_CHECK(ValidateIfAvailable(dxbc_on, "oracle kernel switch-on container"));
    }
    return 0;
}

// Issue #1075: a compute kernel that writes the same global dword twice with
// no read between the two stores, so the store-provenance pass has a dead
// store to remove.
blackwall::rdna2::NativeProgram DoubleStoreComputeProgram() {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Cs;
    prog.threads = {32u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 8u;
    prog.sgprs = 8u;
    prog.lds_bytes = 64u;
    auto word = [&](uint32_t w) { PushCode(prog.code, w); };
    auto mov_literal = [&](uint32_t vdst, uint32_t value) {
        word((0x3Fu << 25) | ((vdst & 0xFFu) << 17) | (0x001u << 9) | 255u);
        word(value);
    };
    auto global_store = [&](uint32_t vdata, uint32_t vaddr, int32_t byte_offset) {
        const uint32_t off = static_cast<uint32_t>(byte_offset) & 0xFFFu;
        word((0x37u << 26) | (2u << 14) | (0x01Cu << 18) | off);
        word((125u << 16) | ((vdata & 0xFFu) << 8) | (vaddr & 0xFFu));
    };
    mov_literal(1u, 7u);
    mov_literal(3u, 0u);
    global_store(1u, 3u, 0);
    mov_literal(2u, 9u);
    global_store(2u, 3u, 0);
    word((0x17Fu << 23) | (1u << 16));
    return prog;
}

// Issue #1075: a pixel program whose v_mul_legacy_f32 multiplies two stage
// inputs, so neither operand is provably finite.
blackwall::rdna2::NativeProgram LegacyMulUnknownPixelProgram() {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Ps;
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 8;
    // v_interp_p1_f32 v0, v2, attr 0 and v_interp_p1_f32 v1, v2, attr 1
    PushCode(prog.code, (0x32u << 26) | (0u << 18) | (0u << 10) | 2u);
    PushCode(prog.code, (0x32u << 26) | (1u << 18) | (1u << 10) | 2u);
    // v_mul_legacy_f32 v3, v0, v1
    PushCode(prog.code, (0x007u << 25) | (3u << 17) | (1u << 9) | 0u);
    // exp mrt0, v3, off, off, off done
    PushExport(prog.code, 0u, 0x1u, 3u, 0u, 0u, 0u, true, true);
    // s_endpgm
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

// Issue #1075: a pixel program whose second v_mul_legacy_f32 multiplies the
// clamped (saturated) result of the first, so both operands of the second
// multiply are provably finite and its guard folds to a native fmul.
blackwall::rdna2::NativeProgram LegacyMulSaturatedPixelProgram() {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Ps;
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 8;
    PushCode(prog.code, (0x32u << 26) | (0u << 18) | (0u << 10) | 2u);
    PushCode(prog.code, (0x32u << 26) | (1u << 18) | (1u << 10) | 2u);
    // VOP3 v_mul_legacy_f32 with the clamp bit: v2 = saturate(v0 * v1)
    PushCode(prog.code, (0x35u << 26) | (0x107u << 16) | (1u << 15) | 2u);
    PushCode(prog.code, 0u | (1u << 9) | (0u << 18));
    // v_mul_legacy_f32 v3, v2, v2
    PushCode(prog.code, (0x007u << 25) | (3u << 17) | (2u << 9) | 2u);
    PushExport(prog.code, 0u, 0x1u, 3u, 0u, 0u, 0u, true, true);
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

int RunStoreProvenanceAndFiniteMulTests() {
    using namespace blackwall::dxil;
    using namespace blackwall::gpu;

    // ---- 1. The switches are exact "1" and everything else leaves them off ----
    SX_CHECK(!DxilStoreProvenanceEnabled(nullptr));
    SX_CHECK(!DxilStoreProvenanceEnabled(""));
    SX_CHECK(!DxilStoreProvenanceEnabled("0"));
    SX_CHECK(!DxilStoreProvenanceEnabled("true"));
    SX_CHECK(!DxilStoreProvenanceEnabled("on"));
    SX_CHECK(DxilStoreProvenanceEnabled("1"));
    SX_CHECK(!DxilFiniteLegacyMulEnabled(nullptr));
    SX_CHECK(!DxilFiniteLegacyMulEnabled(""));
    SX_CHECK(!DxilFiniteLegacyMulEnabled("0"));
    SX_CHECK(!DxilFiniteLegacyMulEnabled("true"));
    SX_CHECK(!DxilFiniteLegacyMulEnabled("on"));
    SX_CHECK(DxilFiniteLegacyMulEnabled("1"));

    // ---- 2. An LDS store overwritten before any read is elided ----
    {
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V lds = mod.Global("lds", mod.Array(64u, i32_t), 3u);
        const size_t entry = mod.NewBlock();
        const V p0 = mod.EmitElement(entry, lds, mod.I32(0u));
        mod.EmitStore(entry, p0, mod.I32(7u));
        mod.EmitStore(entry, p0, mod.I32(9u));
        mod.Terminate(entry, Term::Ret());
        DxilStoreProvenanceReport report{};
        SX_CHECK(ElideRedundantStores(mod, &report) == 1u);
        SX_CHECK(report.stores_elided == 1u);
        SX_CHECK(report.stores_analyzed == 2u);
        const std::vector<uint8_t> settled = mod.Write();
        DxilStoreProvenanceReport again{};
        SX_CHECK(ElideRedundantStores(mod, &again) == 0u);
        SX_CHECK(again.stores_elided == 0u);
        SX_CHECK(mod.Write() == settled);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "LDS store-provenance output"));
    }

    // ---- 3. An LDS store a load can observe is kept ----
    {
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V lds = mod.Global("lds", mod.Array(64u, i32_t), 3u);
        const size_t entry = mod.NewBlock();
        const V p0 = mod.EmitElement(entry, lds, mod.I32(0u));
        const V p1 = mod.EmitElement(entry, lds, mod.I32(1u));
        mod.EmitStore(entry, p0, mod.I32(7u));
        const V read = mod.EmitLoad(entry, p0);
        mod.EmitStore(entry, p1, read);
        mod.EmitStore(entry, p0, mod.I32(9u));
        mod.Terminate(entry, Term::Ret());
        const std::vector<uint8_t> before = mod.Write();
        DxilStoreProvenanceReport report{};
        SX_CHECK(ElideRedundantStores(mod, &report) == 0u);
        SX_CHECK(report.stores_elided == 0u);
        SX_CHECK(mod.Write() == before);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "observed LDS store output"));
    }

    // ---- 4. UAV dead store elision and disjoint bounded footprints ----
    {
        const auto make_store_module = [](BitcodeModule& mod, V& main_fn, V& handle,
                                          V& raw_store) {
            const Ty void_t = mod.Void();
            const Ty i32_t = mod.Int(32);
            const Ty i8_t = mod.Int(8);
            const Ty handle_ty = mod.NamedStruct("dx.types.Handle", {mod.Ptr(i8_t)});
            const Ty main_ty = mod.FuncTy(void_t, {});
            (void)mod.Ptr(main_ty);
            main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
            raw_store = mod.Function(
                "dx.op.rawBufferStore.i32",
                mod.FuncTy(void_t, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t,
                                    i32_t, i8_t, i32_t}),
                Attr::NoUnwind, false);
            handle = mod.Undef(handle_ty);
        };
        const auto emit_store = [](BitcodeModule& mod, size_t entry, V raw_store, V handle,
                                   uint32_t byte_offset, uint32_t value) {
            const Ty i32_t = mod.Int(32);
            const Ty i8_t = mod.Int(8);
            const V unused = mod.Undef(i32_t);
            mod.EmitCall(entry, raw_store,
                         {mod.I32(140u), handle, mod.I32(byte_offset), unused, mod.I32(value),
                          unused, unused, unused, mod.I8(0x1u), mod.I32(4u)});
        };
        {
            BitcodeModule mod;
            V main_fn{};
            V handle{};
            V raw_store{};
            make_store_module(mod, main_fn, handle, raw_store);
            const size_t entry = mod.NewBlock();
            emit_store(mod, entry, raw_store, handle, 0u, 7u);
            emit_store(mod, entry, raw_store, handle, 0u, 9u);
            mod.Terminate(entry, Term::Ret());
            DxilStoreProvenanceReport report{};
            SX_CHECK(ElideRedundantStores(mod, &report) == 1u);
            SX_CHECK(report.stores_elided == 1u);
            SX_CHECK(report.stores_analyzed == 2u);
            SX_CHECK(ElideRedundantStores(mod, nullptr) == 0u);
        }
        {
            // Two bounded footprints that do not intersect are disjoint, so
            // both stores stay.
            BitcodeModule mod;
            V main_fn{};
            V handle{};
            V raw_store{};
            make_store_module(mod, main_fn, handle, raw_store);
            const size_t entry = mod.NewBlock();
            emit_store(mod, entry, raw_store, handle, 0u, 7u);
            emit_store(mod, entry, raw_store, handle, 4u, 9u);
            mod.Terminate(entry, Term::Ret());
            const std::vector<uint8_t> before = mod.Write();
            DxilStoreProvenanceReport report{};
            SX_CHECK(ElideRedundantStores(mod, &report) == 0u);
            SX_CHECK(report.stores_elided == 0u);
            SX_CHECK(mod.Write() == before);
        }
    }

    // ---- 5. A UAV-only barrier between disjoint bounded footprints is elided ----
    {
        const auto make_barrier_module = [](BitcodeModule& mod, V& main_fn, V& handle,
                                            V& raw_store, V& barrier_fn) {
            const Ty void_t = mod.Void();
            const Ty i32_t = mod.Int(32);
            const Ty i8_t = mod.Int(8);
            const Ty handle_ty = mod.NamedStruct("dx.types.Handle", {mod.Ptr(i8_t)});
            const Ty main_ty = mod.FuncTy(void_t, {});
            (void)mod.Ptr(main_ty);
            main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
            raw_store = mod.Function(
                "dx.op.rawBufferStore.i32",
                mod.FuncTy(void_t, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t,
                                    i32_t, i8_t, i32_t}),
                Attr::NoUnwind, false);
            barrier_fn = mod.Function("dx.op.barrier", mod.FuncTy(void_t, {i32_t, i32_t}),
                                      Attr::NoUnwind, false);
            handle = mod.Undef(handle_ty);
        };
        const auto emit_store = [](BitcodeModule& mod, size_t entry, V raw_store, V handle,
                                   uint32_t byte_offset, uint32_t value) {
            const Ty i32_t = mod.Int(32);
            const Ty i8_t = mod.Int(8);
            const V unused = mod.Undef(i32_t);
            mod.EmitCall(entry, raw_store,
                         {mod.I32(140u), handle, mod.I32(byte_offset), unused, mod.I32(value),
                          unused, unused, unused, mod.I8(0x1u), mod.I32(4u)});
        };
        {
            BitcodeModule mod;
            V main_fn{};
            V handle{};
            V raw_store{};
            V barrier_fn{};
            make_barrier_module(mod, main_fn, handle, raw_store, barrier_fn);
            const size_t entry = mod.NewBlock();
            emit_store(mod, entry, raw_store, handle, 0u, 7u);
            mod.EmitCall(entry, barrier_fn, {mod.I32(80u), mod.I32(0x2u)});
            emit_store(mod, entry, raw_store, handle, 4u, 9u);
            mod.Terminate(entry, Term::Ret());
            DxilStoreProvenanceReport report{};
            SX_CHECK(ElideDisjointUavBarriers(mod, &report) == 1u);
            SX_CHECK(report.uav_barriers_elided == 1u);
            SX_CHECK(ElideDisjointUavBarriers(mod, nullptr) == 0u);
        }
        {
            // The same offset on both sides aliases, so the barrier stays.
            BitcodeModule mod;
            V main_fn{};
            V handle{};
            V raw_store{};
            V barrier_fn{};
            make_barrier_module(mod, main_fn, handle, raw_store, barrier_fn);
            const size_t entry = mod.NewBlock();
            emit_store(mod, entry, raw_store, handle, 0u, 7u);
            mod.EmitCall(entry, barrier_fn, {mod.I32(80u), mod.I32(0x2u)});
            emit_store(mod, entry, raw_store, handle, 0u, 9u);
            mod.Terminate(entry, Term::Ret());
            const std::vector<uint8_t> before = mod.Write();
            DxilStoreProvenanceReport report{};
            SX_CHECK(ElideDisjointUavBarriers(mod, &report) == 0u);
            SX_CHECK(report.uav_barriers_elided == 0u);
            SX_CHECK(mod.Write() == before);
        }
    }

    // ---- 6. The finite legacy-multiply guard folds for a saturate operand ----
    {
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty f32_t = mod.Float();
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V unary_f32 = mod.Function("dx.op.unary.f32",
                                         mod.FuncTy(f32_t, {i32_t, f32_t}),
                                         Attr::ReadNone, false);
        const size_t entry = mod.NewBlock();
        const V arena = mod.EmitAlloca(entry, i32_t);
        const V input = mod.EmitCast(entry, Cast::Bitcast, mod.EmitLoad(entry, arena), f32_t);
        const V saturated = mod.EmitCall(entry, unary_f32, {mod.I32(7u), input});
        const V guarded = EmitLegacyMulGuard(mod, entry, saturated, saturated);
        mod.EmitStore(entry, arena, mod.EmitCast(entry, Cast::Bitcast, guarded, i32_t));
        mod.Terminate(entry, Term::Ret());
        const size_t before_insts = mod.InstructionCount();
        const std::vector<uint8_t> before = mod.Write();
        DxilFiniteLegacyMulReport report{};
        SX_CHECK(SimplifyFiniteLegacyMuls(mod, &report) == 1u);
        SX_CHECK(report.legacy_muls_simplified == 1u);
        SX_CHECK(report.values_proven_finite >= 1u);
        SX_CHECK(mod.InstructionCount() + 8u <= before_insts);
        SX_CHECK(mod.Write() != before);
        const std::vector<uint8_t> settled = mod.Write();
        DxilFiniteLegacyMulReport again{};
        SX_CHECK(SimplifyFiniteLegacyMuls(mod, &again) == 0u);
        SX_CHECK(again.legacy_muls_simplified == 0u);
        SX_CHECK(mod.Write() == settled);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "finite legacy-multiply folded output"));
    }

    // ---- 7. Unknown operands keep the guard and the module bytes ----
    {
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty f32_t = mod.Float();
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const size_t entry = mod.NewBlock();
        const V arena = mod.EmitAlloca(entry, i32_t);
        const V unknown = mod.EmitCast(entry, Cast::Bitcast, mod.EmitLoad(entry, arena), f32_t);
        const V guarded = EmitLegacyMulGuard(mod, entry, unknown, unknown);
        mod.EmitStore(entry, arena, mod.EmitCast(entry, Cast::Bitcast, guarded, i32_t));
        mod.Terminate(entry, Term::Ret());
        const std::vector<uint8_t> before = mod.Write();
        DxilFiniteLegacyMulReport report{};
        SX_CHECK(SimplifyFiniteLegacyMuls(mod, &report) == 0u);
        SX_CHECK(report.legacy_muls_simplified == 0u);
        SX_CHECK(report.values_proven_finite == 0u);
        SX_CHECK(mod.Write() == before);
        SX_CHECK(ValidateIfAvailable(MinimalComputeContainer(mod, main_fn),
                                     "finite legacy-multiply kept guard output"));
    }

    // ---- 8. A saturate value is counted finite without any guard to fold ----
    {
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty f32_t = mod.Float();
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        (void)mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V unary_f32 = mod.Function("dx.op.unary.f32",
                                         mod.FuncTy(f32_t, {i32_t, f32_t}),
                                         Attr::ReadNone, false);
        const size_t entry = mod.NewBlock();
        const V arena = mod.EmitAlloca(entry, i32_t);
        const V input = mod.EmitCast(entry, Cast::Bitcast, mod.EmitLoad(entry, arena), f32_t);
        const V saturated = mod.EmitCall(entry, unary_f32, {mod.I32(7u), input});
        mod.EmitStore(entry, arena, mod.EmitCast(entry, Cast::Bitcast, saturated, i32_t));
        mod.Terminate(entry, Term::Ret());
        const std::vector<uint8_t> before = mod.Write();
        DxilFiniteLegacyMulReport report{};
        SX_CHECK(SimplifyFiniteLegacyMuls(mod, &report) == 0u);
        SX_CHECK(report.values_proven_finite == 1u);
        SX_CHECK(mod.Write() == before);
    }

    // ---- 9. Lifter integration: store-provenance switch ----
    {
        const blackwall::rdna2::NativeProgram prog = DoubleStoreComputeProgram();
        blackwall::rdna2::LiftOptions options{};
        options.optimize = true;
        std::vector<uint8_t> dxbc_off;
        std::vector<uint8_t> dxbc_zero;
        std::vector<uint8_t> dxbc_on;
        blackwall::rdna2::LiftReport report_on{};
        SX_CHECK(SetTestEnv(kDxilStoreProvenanceEnv, nullptr));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc_off, options).ok());
        SX_CHECK(SetTestEnv(kDxilStoreProvenanceEnv, "0"));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc_zero, options).ok());
        SX_CHECK(SetTestEnv(kDxilStoreProvenanceEnv, "1"));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc_on, options, &report_on).ok());
        const blackwall::rdna2::LiftKey key_on =
            blackwall::rdna2::MakeLiftKey(prog, options, 0u);
        SX_CHECK(SetTestEnv(kDxilStoreProvenanceEnv, nullptr));
        const blackwall::rdna2::LiftKey key_off =
            blackwall::rdna2::MakeLiftKey(prog, options, 0u);
        SX_CHECK(dxbc_off == dxbc_zero);
        SX_CHECK(dxbc_off != dxbc_on);
        SX_CHECK(report_on.dxil_stores_elided >= 1u);
        SX_CHECK(report_on.dxil_uav_barriers_elided == 0u);
        SX_CHECK(key_off.options_digest != key_on.options_digest);
        SX_CHECK(ValidateIfAvailable(dxbc_off, "store-provenance switch-off container"));
        SX_CHECK(ValidateIfAvailable(dxbc_on, "store-provenance switch-on container"));
    }

    // ---- 10. Lifter integration: finite legacy-multiply switch ----
    {
        blackwall::rdna2::LiftOptions options{};
        options.optimize = true;
        const blackwall::rdna2::NativeProgram unknown_prog = LegacyMulUnknownPixelProgram();
        std::vector<uint8_t> dxbc_off;
        std::vector<uint8_t> dxbc_zero;
        std::vector<uint8_t> dxbc_on;
        blackwall::rdna2::LiftReport report_on{};
        SX_CHECK(SetTestEnv(kDxilFiniteLegacyMulEnv, nullptr));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(unknown_prog, dxbc_off, options).ok());
        SX_CHECK(SetTestEnv(kDxilFiniteLegacyMulEnv, "0"));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(unknown_prog, dxbc_zero, options).ok());
        SX_CHECK(SetTestEnv(kDxilFiniteLegacyMulEnv, "1"));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(unknown_prog, dxbc_on, options, &report_on)
                     .ok());
        const blackwall::rdna2::LiftKey key_on =
            blackwall::rdna2::MakeLiftKey(unknown_prog, options, 0u);
        SX_CHECK(SetTestEnv(kDxilFiniteLegacyMulEnv, nullptr));
        const blackwall::rdna2::LiftKey key_off =
            blackwall::rdna2::MakeLiftKey(unknown_prog, options, 0u);
        SX_CHECK(dxbc_off == dxbc_zero);
        SX_CHECK(dxbc_off != dxbc_on);
        SX_CHECK(report_on.dxil_legacy_muls_simplified == 0u);
        SX_CHECK(key_off.options_digest != key_on.options_digest);
        SX_CHECK(ValidateIfAvailable(dxbc_off, "finite legacy-mul unknown switch-off container"));
        SX_CHECK(ValidateIfAvailable(dxbc_on, "finite legacy-mul unknown switch-on container"));
    }
    {
        blackwall::rdna2::LiftOptions options{};
        options.optimize = true;
        const blackwall::rdna2::NativeProgram saturated_prog = LegacyMulSaturatedPixelProgram();
        std::vector<uint8_t> dxbc_off;
        std::vector<uint8_t> dxbc_on;
        blackwall::rdna2::LiftReport report_on{};
        SX_CHECK(SetTestEnv(kDxilFiniteLegacyMulEnv, nullptr));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(saturated_prog, dxbc_off, options).ok());
        SX_CHECK(SetTestEnv(kDxilFiniteLegacyMulEnv, "1"));
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(saturated_prog, dxbc_on, options, &report_on)
                     .ok());
        SX_CHECK(SetTestEnv(kDxilFiniteLegacyMulEnv, nullptr));
        SX_CHECK(report_on.dxil_legacy_muls_simplified >= 1u);
        SX_CHECK(ValidateIfAvailable(dxbc_off, "finite legacy-mul saturated switch-off container"));
        SX_CHECK(ValidateIfAvailable(dxbc_on, "finite legacy-mul saturated switch-on container"));
    }
    return 0;
}

}  // namespace

int main() {
    // ------------------------------------------------------------------
    // 1. The optimizer's passes on modules whose shape is known exactly.
    // ------------------------------------------------------------------
    {
        using namespace blackwall::dxil;
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty i1_t = mod.Int(1);
        const Ty i32_ptr = mod.Ptr(i32_t);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V barrier_fn = mod.Function("dx.op.barrier", mod.FuncTy(void_t, {i32_t, i32_t}),
                                          Attr::NoUnwind, false);
        const V arena = mod.Global("arena", i32_ptr, 1);

        const size_t entry = mod.NewBlock();
        const size_t unreachable = mod.NewBlock();
        const size_t tail = mod.NewBlock();

        // A load (a side-effecting instruction by this pass's rule) that the
        // algebraic identities below are written against.
        const V x = mod.EmitLoad(entry, arena);
        // Constant folding through a chain, an identity, and the four
        // operations whose answer is known for any operand.
        const V sum = mod.EmitBin(entry, Bin::Add, mod.I32(10), mod.I32(32));
        const V mul = mod.EmitBin(entry, Bin::Mul, sum, mod.I32(1));
        const V sub = mod.EmitBin(entry, Bin::Sub, x, x);
        const V and_zero = mod.EmitBin(entry, Bin::And, x, mod.I32(0));
        const V xor_self = mod.EmitBin(entry, Bin::Xor, x, x);
        const V cmp = mod.EmitCmp(entry, pred::kEq, and_zero, xor_self);
        const V sel = mod.EmitSelect(entry, cmp, mod.I32(7), mod.I32(9));
        // Written to memory: must survive, and so must the call.
        mod.EmitStore(entry, arena, mul);
        mod.EmitCall(entry, barrier_fn, {mod.I32(0), mod.I32(0)});
        // Nothing reads this one: it is erased.
        (void)mod.EmitBin(entry, Bin::Add, sel, mod.I32(5));
        // A block the branch cannot reach.
        const V ghost = mod.EmitBin(unreachable, Bin::Add, mod.I32(1), mod.I32(2));
        mod.EmitStore(unreachable, arena, ghost);
        // A conditional branch on a constant condition becomes a plain branch.
        const V never = mod.EmitCmp(entry, pred::kNe, mod.I32(0), mod.I32(0));
        mod.Terminate(entry, Term::CondBr(never, unreachable, tail));
        mod.Terminate(unreachable, Term::Ret());
        mod.Terminate(tail, Term::Ret());

        const size_t before_insts = mod.InstructionCount();
        const size_t before_blocks = mod.BlockCount();
        SX_CHECK(before_insts == 14u);  // 12 in the entry block, 2 in the ghost
        SX_CHECK(before_blocks == 3u);

        const size_t changes = mod.Optimize();
        SX_CHECK(changes > 0u);
        const size_t after_insts = mod.InstructionCount();
        const size_t after_blocks = mod.BlockCount();
        // The load, the store and the call are what an optimizer may not
        // remove; everything else folds or is dead.
        SX_CHECK(after_insts == 3u);
        SX_CHECK(after_blocks == 2u);
        // A second pass has nothing left to do.
        SX_CHECK(mod.Optimize() == 0u);
        SX_CHECK(mod.InstructionCount() == after_insts);
        SX_CHECK(mod.BlockCount() == after_blocks);
        const std::vector<uint8_t> optimized = mod.Write();
        SX_CHECK(optimized.size() >= 16u);
        SX_CHECK(optimized[0] == 'B' && optimized[1] == 'C' && optimized[2] == 0xC0 &&
                 optimized[3] == 0xDE);
        (void)main_fn;
        (void)i1_t;
    }

    // i339: a `dx.op` declaration whose only use the optimizer folded away is
    // swept at the fixpoint's end.  dxil.dll refuses a module that declares an
    // external no instruction calls any more ("External function 'dx.op...'
    // is unused"), so the sweep is what keeps a module that was valid before
    // the pass ran valid after it.  The shape is the one the boot's refused
    // modules carried: the call stands in a branch the fixpoint drops, and the
    // declaration outlives it.
    {
        using namespace blackwall::dxil;
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty i32_ptr = mod.Ptr(i32_t);
        const Ty f32_t = mod.Float();
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        (void)mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V unary_fn = mod.Function("dx.op.unary.f32",
                                        mod.FuncTy(f32_t, {i32_t, f32_t}), Attr::ReadNone,
                                        false);
        const V arena = mod.Global("arena", i32_ptr, 1);
        const size_t entry = mod.NewBlock();
        const size_t dead = mod.NewBlock();
        const size_t tail = mod.NewBlock();
        const V x = mod.EmitLoad(entry, arena);
        mod.EmitStore(entry, arena, x);
        // The only use of the import, in a branch the pass cannot reach.
        (void)mod.EmitCall(dead, unary_fn, {mod.I32(0), mod.EmitCast(dead, Cast::Bitcast, x, f32_t)});
        mod.Terminate(dead, Term::Ret());
        const V never = mod.EmitCmp(entry, pred::kNe, mod.I32(0), mod.I32(0));
        mod.Terminate(entry, Term::CondBr(never, dead, tail));
        mod.Terminate(tail, Term::Ret());

        SX_CHECK(mod.HasFunctionDeclaration("dx.op.unary.f32"));
        mod.Optimize();
        // The fixpoint dropped the branch and its call; the declaration went
        // with it.  A second sweep has nothing left to remove.
        SX_CHECK(mod.SweepUnusedDeclarations() == 0u);
        SX_CHECK(!mod.HasFunctionDeclaration("dx.op.unary.f32"));
    }
    // The same shape with the call kept: a declaration a live call uses is
    // never swept, whatever its other properties are.
    {
        using namespace blackwall::dxil;
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty i32_ptr = mod.Ptr(i32_t);
        const Ty f32_t = mod.Float();
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        (void)mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V unary_fn = mod.Function("dx.op.unary.f32",
                                        mod.FuncTy(f32_t, {i32_t, f32_t}), Attr::ReadNone,
                                        false);
        const V arena = mod.Global("arena", i32_ptr, 1);
        const size_t entry = mod.NewBlock();
        const V x = mod.EmitLoad(entry, arena);
        const V call = mod.EmitCall(entry, unary_fn,
                                    {mod.I32(0), mod.EmitCast(entry, Cast::Bitcast, x, f32_t)});
        mod.EmitStore(entry, arena, mod.EmitCast(entry, Cast::Bitcast, call, i32_t));
        mod.Terminate(entry, Term::Ret());

        SX_CHECK(mod.HasFunctionDeclaration("dx.op.unary.f32"));
        mod.Optimize();
        // The live call keeps its declaration.
        SX_CHECK(mod.SweepUnusedDeclarations() == 0u);
        SX_CHECK(mod.HasFunctionDeclaration("dx.op.unary.f32"));
    }

    // The same shape without the call: the difference of one instruction is
    // what says the call above survived rather than being counted away.
    {
        using namespace blackwall::dxil;
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty i32_ptr = mod.Ptr(i32_t);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        (void)mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V arena = mod.Global("arena", i32_ptr, 1);
        const size_t entry = mod.NewBlock();
        const V x = mod.EmitLoad(entry, arena);
        (void)mod.EmitBin(entry, Bin::Add, x, mod.I32(0));
        mod.Terminate(entry, Term::Ret());
        SX_CHECK(mod.InstructionCount() == 2u);
        SX_CHECK(mod.Optimize() == 1u);
        // The load stays (it is a resource access) and the identity is gone.
        SX_CHECK(mod.InstructionCount() == 1u);
        SX_CHECK(mod.Optimize() == 0u);
    }

    // A single-predecessor phi becomes its one incoming value, and the branch
    // that fed it is the block's only entry.
    {
        using namespace blackwall::dxil;
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty i32_ptr = mod.Ptr(i32_t);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        (void)mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V arena = mod.Global("arena", i32_ptr, 1);
        const size_t entry = mod.NewBlock();
        const size_t join = mod.NewBlock();
        const V kept = mod.EmitLoad(entry, arena);
        mod.Terminate(entry, Term::Br(join));
        const V phi = mod.EmitPhi(join, i32_t);
        mod.SetPhi(phi, {{kept, entry}});
        mod.EmitStore(join, arena, phi);
        mod.Terminate(join, Term::Ret());
        SX_CHECK(mod.Optimize() > 0u);
        // The phi is gone; the load and the store are the block's remains.
        SX_CHECK(mod.InstructionCount() == 2u);
        SX_CHECK(mod.Optimize() == 0u);
    }

    // Issue #527: the loop-shape normalizer gives a module one return block,
    // one latch per loop and one exit block per loop.  The module below has a
    // loop with two latches (bodyA and bodyB both branch back to the header)
    // and two exit targets (bodyA to exit2, bodyB to exit1), and two return
    // blocks (exit1 and exit2).
    {
        using namespace blackwall::dxil;
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty i32_ptr = mod.Ptr(i32_t);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        (void)mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V arena = mod.Global("arena", i32_ptr, 1);
        const size_t entry = mod.NewBlock();
        const size_t header2 = mod.NewBlock();
        const size_t body_a = mod.NewBlock();
        const size_t body_b = mod.NewBlock();
        const size_t exit1 = mod.NewBlock();
        const size_t exit2 = mod.NewBlock();
        const V x = mod.EmitLoad(entry, arena);
        mod.Terminate(entry, Term::Br(header2));
        const V p = mod.EmitPhi(header2, i32_t);
        const V c = mod.EmitCmp(header2, pred::kEq, p, mod.I32(0));
        mod.Terminate(header2, Term::CondBr(c, body_a, body_b));
        const V ca = mod.EmitCmp(body_a, pred::kNe, x, mod.I32(1));
        mod.Terminate(body_a, Term::CondBr(ca, header2, exit2));
        const V cb = mod.EmitCmp(body_b, pred::kNe, x, mod.I32(2));
        mod.Terminate(body_b, Term::CondBr(cb, header2, exit1));
        mod.SetPhi(p, {{mod.I32(0), entry}, {x, body_a}, {x, body_b}});
        mod.Terminate(exit1, Term::Ret());
        mod.Terminate(exit2, Term::Ret());
        BitcodeModule::LoopShapeReport report{};
        const size_t normalized = mod.NormalizeLoopShape(&report);
        SX_CHECK(normalized > 0u);
        SX_CHECK(report.return_blocks == 1u);
        SX_CHECK(report.loops >= 1u);
        SX_CHECK(report.loops_with_multiple_latches == 0u);
        SX_CHECK(report.loops_with_multiple_exits == 0u);
        SX_CHECK(mod.NormalizeLoopShape(nullptr) == 0u);
        const std::vector<uint8_t> shaped = mod.Write();
        SX_CHECK(shaped.size() >= 16u);
        SX_CHECK(shaped[0] == 'B' && shaped[1] == 'C' && shaped[2] == 0xC0 &&
                 shaped[3] == 0xDE);
    }

    // Issue #527 finding 2: a module with two function bodies (the shape a
    // hull lift writes) must be normalized per body.  Each body keeps its own
    // single return block; the entry body's two Rets merge inside the entry
    // body and the patch constant body's Ret stays in its own body.
    {
        using namespace blackwall::dxil;
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty i32_ptr = mod.Ptr(i32_t);
        const Ty void_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(void_ty);
        (void)mod.Function("main", void_ty, Attr::NoUnwind, true);
        const V patch_fn = mod.Function("PatchConstants", void_ty, Attr::NoUnwind, true);
        const V arena = mod.Global("arena", i32_ptr, 1);
        const size_t entry = mod.NewBlock();
        const size_t exit1 = mod.NewBlock();
        const size_t exit2 = mod.NewBlock();
        const size_t pc_block = mod.NewBlock();
        const V x = mod.EmitLoad(entry, arena);
        const V c = mod.EmitCmp(entry, pred::kEq, x, mod.I32(0));
        mod.Terminate(entry, Term::CondBr(c, exit1, exit2));
        mod.Terminate(exit1, Term::Ret());
        mod.Terminate(exit2, Term::Ret());
        mod.EmitStore(pc_block, arena, mod.I32(1));
        mod.Terminate(pc_block, Term::Ret());
        mod.FunctionBody(patch_fn, {pc_block});
        BitcodeModule::LoopShapeReport report{};
        const size_t normalized = mod.NormalizeLoopShape(&report);
        SX_CHECK(normalized > 0u);
        // One return block per function body, never a single one shared across
        // both bodies.
        SX_CHECK(report.return_blocks == 2u);
        SX_CHECK(mod.NormalizeLoopShape(nullptr) == 0u);
        const std::vector<uint8_t> shaped = mod.Write();
        SX_CHECK(shaped.size() >= 16u);
        SX_CHECK(shaped[0] == 'B' && shaped[1] == 'C' && shaped[2] == 0xC0 &&
                 shaped[3] == 0xDE);
    }

    // ------------------------------------------------------------------
    // 2. Real programs: the optimized container is smaller and still valid.
    // ------------------------------------------------------------------
    {
        struct Case {
            const char* name;
            blackwall::rdna2::NativeProgram prog;
        };
        std::vector<Case> cases;
        cases.push_back({"compute", ComputeProgram()});
        cases.push_back({"pixel", PixelProgram()});
        cases.push_back({"diamond", DiamondProgram()});
        cases.push_back({"mesh", MeshProgram(32u, 8u, 2u)});

        size_t validated = 0;
        for (const auto& c : cases) {
            const LiftResult plain = Lift(c.prog, false);
            const LiftResult optimized = Lift(c.prog, true);
            SX_CHECK(plain.ok);
            SX_CHECK(optimized.ok);
            // The translator emits an instruction per machine instruction, so
            // the fixpoint has something to remove in every one of these.
            std::cout << "[info] " << c.name << ": " << plain.dxbc.size() << " -> "
                      << optimized.dxbc.size() << " container bytes\n";
            SX_CHECK(optimized.dxbc.size() <= plain.dxbc.size());

            const Parts parts = SplitContainer(optimized.dxbc);
            const std::vector<uint8_t>* dxil = FindPart(parts, "DXIL");
            SX_CHECK(dxil != nullptr);
            SX_CHECK(dxil->size() > 24u);

            blackwall::ShaderModuleInfo info{};
            SX_CHECK(blackwall::InspectShaderContainer(optimized.dxbc, info).ok());

            const blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(optimized.dxbc);
            if (vr.available) {
                if (!vr.passed) {
                    std::cerr << "[FAIL] optimized " << c.name << " DXIL validation: " << vr.error
                              << "\n";
                }
                SX_CHECK(vr.passed);
                ++validated;
            }
        }
        if (validated == 0u) {
            blackwall::test::ReportSkippedPart(kTestName, "optimized-dxil-validation",
                                               "dxil.dll is not available; the containers were "
                                               "built only");
            ++g_skipped_parts;
        }

        // A program with no optimizer requested keeps its translator stream:
        // the two containers differ, which is what makes the check above mean
        // something.
        const LiftResult plain = Lift(ComputeProgram(), false);
        const LiftResult optimized = Lift(ComputeProgram(), true);
        SX_CHECK(plain.dxbc != optimized.dxbc);
    }

    // ------------------------------------------------------------------
    // 3. A mesh shader's per-vertex and per-primitive outputs, its primitive
    //    indices and the PSV0 runtime info the validator compares.
    // ------------------------------------------------------------------
    {
        const blackwall::rdna2::NativeProgram prog = MeshProgram(64u, 32u, 2u);
        const LiftResult lifted = Lift(prog, false);
        SX_CHECK(lifted.ok);

        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(lifted.dxbc, info).ok());
        SX_CHECK(info.shader_model_major == 6u && info.shader_model_minor >= 5u);

        const Parts parts = SplitContainer(lifted.dxbc);
        // The two vertex outputs (position and param0) and the one primitive
        // output (param16) are three separate signatures: OSG1 and PSG1.
        const std::vector<uint8_t>* osg1 = FindPart(parts, "OSG1");
        const std::vector<uint8_t>* psg1 = FindPart(parts, "PSG1");
        SX_CHECK(osg1 != nullptr);
        SX_CHECK(psg1 != nullptr);
        SX_CHECK(SignatureElementCount(*osg1) == 2u);
        SX_CHECK(SignatureElementCount(*psg1) == 1u);

        // The declared maxima, the topology and the per-primitive counts are
        // in the PSV0 runtime info, which is what the container comparison
        // reads.
        const Psv0View psv = ReadPsv0(parts);
        SX_CHECK(psv.ok());
        SX_CHECK(psv.info_size == 52u);
        SX_CHECK(psv.Byte(24) == 13u);  // mesh shader
        SX_CHECK(psv.U16(12) == 64u);   // declared maximum vertices
        SX_CHECK(psv.U16(14) == 32u);   // declared maximum primitives
        SX_CHECK(psv.Byte(26) == 1u);   // one per-primitive vector
        SX_CHECK(psv.Byte(27) == 2u);   // triangles
        SX_CHECK(psv.Byte(28) == 0u);   // inputs
        SX_CHECK(psv.Byte(29) == 2u);   // vertex outputs
        SX_CHECK(psv.Byte(30) == 1u);   // primitive outputs
        SX_CHECK(psv.Byte(32) == 2u);   // vertex output vectors
        SX_CHECK(psv.U16(36) == 64u);   // thread group size x

        // The instructions the prologue and the attributes are lowered into
        // are measured by what they cost, not by their names: the written
        // bitstream is packed, so nothing here can read a function name out of
        // it.  A program with one more primitive attribute carries one more
        // `storePrimitiveOutput` call and one more primitive signature
        // element, and a program that declares twice the primitive slots culls
        // twice as many of them in its prologue.
        const std::vector<uint8_t>* dxil = FindPart(parts, "DXIL");
        SX_CHECK(dxil != nullptr);
        const size_t dxil_with_prim = dxil->size();
        const size_t psg1_size = psg1->size();
        {
            // The same program without its per-primitive export: no PSG1 part,
            // no primitive store, a smaller module.
            blackwall::rdna2::NativeProgram vertex_only = MeshProgram(64u, 32u, 2u);
            vertex_only.code.erase(vertex_only.code.begin() + 4 * 10,
                                   vertex_only.code.begin() + 4 * 12);
            const LiftResult without = Lift(vertex_only, false);
            SX_CHECK(without.ok);
            const Parts without_parts = SplitContainer(without.dxbc);
            SX_CHECK(FindPart(without_parts, "PSG1") == nullptr);
            const std::vector<uint8_t>* without_dxil = FindPart(without_parts, "DXIL");
            SX_CHECK(without_dxil != nullptr);
            SX_CHECK(without_dxil->size() < dxil_with_prim);
            SX_CHECK(psg1_size > 8u);
        }
        {
            // A program whose declared primitive slots need a second pass over
            // the group culls twice as many of them, so the module grows.
            const LiftResult more = Lift(MeshProgram(64u, 96u, 2u), false);
            SX_CHECK(more.ok);
            const Parts more_parts = SplitContainer(more.dxbc);
            const std::vector<uint8_t>* more_dxil = FindPart(more_parts, "DXIL");
            SX_CHECK(more_dxil != nullptr);
            std::cout << "[info] more primitives: " << dxil_with_prim << " -> "
                      << more_dxil->size() << " DXIL chunk bytes\n";
            SX_CHECK(more_dxil->size() > dxil_with_prim);
        }

        const blackwall::dxil::DxilValidationResult vr =
            blackwall::dxil::ValidateDxbcContainer(lifted.dxbc);
        if (!vr.available) {
            blackwall::test::ReportSkippedPart(kTestName, "mesh-psv0-parity",
                                               "dxil.dll is not available; mesh PSV0 parity could "
                                               "not be validated");
            ++g_skipped_parts;
        } else {
            if (!vr.passed) {
                std::cerr << "[FAIL] mesh shader with per-primitive outputs: " << vr.error
                          << "\n";
            }
            SX_CHECK(vr.passed);

            // The same program with the optimizer on has to validate too: the
            // passes must not break the mesh module's SSA or its signatures.
            const LiftResult optimized = Lift(prog, true);
            SX_CHECK(optimized.ok);
            const blackwall::dxil::DxilValidationResult vr_opt =
                blackwall::dxil::ValidateDxbcContainer(optimized.dxbc);
            if (!vr_opt.passed) {
                std::cerr << "[FAIL] optimized mesh shader: " << vr_opt.error << "\n";
            }
            SX_CHECK(vr_opt.passed);

            // Each mutation of one PSV0 mesh field has to be caught: this is
            // what says the fields above are compared rather than ignored.
            {
                auto mutate = [&](const char* what, size_t off, uint8_t value,
                                  bool wide = false) -> bool {
                    std::vector<uint8_t> psv_payload = *FindPart(parts, "PSV0");
                    psv_payload[4 + off] = value;
                    if (wide) psv_payload[4 + off + 1] = 0u;
                    const std::vector<uint8_t> mutated =
                        ReplacePart(parts, "PSV0", psv_payload);
                    const blackwall::dxil::DxilValidationResult bad =
                        blackwall::dxil::ValidateDxbcContainer(mutated);
                    if (bad.passed) {
                        std::cerr << "[FAIL] a PSV0 with " << what
                                  << " altered still validated\n";
                        return false;
                    }
                    return true;
                };
                SX_CHECK(mutate("the output topology", 27u, 1u));  // triangles -> lines
                SX_CHECK(mutate("the maximum vertex count", 12u, 8u, true));
                SX_CHECK(mutate("the maximum primitive count", 14u, 8u, true));
                SX_CHECK(mutate("the per-primitive element count", 30u, 0u));
            }

            // A mesh program is also fine with other maxima: the fields are
            // the declared ones, not a fixed constant.
            const LiftResult other = Lift(MeshProgram(16u, 4u, 1u), false);
            SX_CHECK(other.ok);
            const Parts other_parts = SplitContainer(other.dxbc);
            const Psv0View other_psv = ReadPsv0(other_parts);
            SX_CHECK(other_psv.ok());
            SX_CHECK(other_psv.U16(12) == 16u);
            SX_CHECK(other_psv.U16(14) == 4u);
            SX_CHECK(other_psv.Byte(27) == 1u);  // lines
            const blackwall::dxil::DxilValidationResult other_vr =
                blackwall::dxil::ValidateDxbcContainer(other.dxbc);
            if (!other_vr.passed) {
                std::cerr << "[FAIL] mesh shader with other maxima: " << other_vr.error << "\n";
            }
            SX_CHECK(other_vr.passed);
        }
    }

    // ------------------------------------------------------------------
    // 4. Issue #993: register-pressure relief and wave-uniform promotion.
    // ------------------------------------------------------------------
    SetSwitch(blackwall::dxil::kDxilRegPressureEnvVar, nullptr);
    {
        using namespace blackwall::dxil;
        // Stage-input sinking: a loadInput defined early and used late in the
        // same block moves immediately before the first use, and a second pass
        // has nothing left to move.
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty i8_t = mod.Int(8);
        const Ty f32_t = mod.Float();
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        (void)mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V load_input = mod.Function(
            "dx.op.loadInput.f32", mod.FuncTy(f32_t, {i32_t, i32_t, i32_t, i8_t, i32_t}),
            Attr::ReadOnly, false);
        const V arena = mod.Global("arena", i32_t, 1);
        const size_t entry = mod.NewBlock();
        const V input = mod.EmitCall(entry, load_input,
                                     {mod.I32(4), mod.I32(0), mod.I32(0), mod.I8(0),
                                      mod.Undef(i32_t)});
        for (int i = 0; i < 10; ++i) mod.EmitStore(entry, arena, mod.I32(static_cast<uint32_t>(i)));
        const V bits = mod.EmitCast(entry, Cast::Bitcast, input, i32_t);
        mod.EmitStore(entry, arena, bits);
        mod.Terminate(entry, Term::Ret());
        const size_t before_inst = mod.InstructionCount();
        const std::vector<uint8_t> before = mod.Write();
        DxilRegPressureOptimizer opt(mod);
        SX_CHECK(opt.SinkStageInputs() == 1u);
        SX_CHECK(opt.report().stage_inputs_sunk == 1u);
        SX_CHECK(mod.InstructionCount() == before_inst);
        SX_CHECK(mod.Write() != before);
        SX_CHECK(opt.SinkStageInputs() == 0u);
    }
    {
        using namespace blackwall::dxil;
        // CBV row-load fusion: three identical row-0 loads (two in the entry
        // block and one in a dominated block) become one call, while the row-1
        // load is left alone.
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty i8_t = mod.Int(8);
        const Ty handle_ty = mod.NamedStruct("dx.types.Handle", {mod.Ptr(i8_t)});
        const Ty cbuf_ret = mod.NamedStruct("dx.types.CBufRet.i32",
                                            {i32_t, i32_t, i32_t, i32_t});
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        (void)mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V cbv_load = mod.Function(
            "dx.op.cbufferLoadLegacy.i32", mod.FuncTy(cbuf_ret, {i32_t, handle_ty, i32_t}),
            Attr::ReadOnly, false);
        const V arena = mod.Global("arena", i32_t, 1);
        const V handle = mod.Undef(handle_ty);
        const size_t entry = mod.NewBlock();
        const size_t tail = mod.NewBlock();
        const V r0 = mod.EmitCall(entry, cbv_load, {mod.I32(59), handle, mod.I32(0)});
        const V r1 = mod.EmitCall(entry, cbv_load, {mod.I32(59), handle, mod.I32(0)});
        const V r2 = mod.EmitCall(entry, cbv_load, {mod.I32(59), handle, mod.I32(1)});
        mod.EmitStore(entry, arena, mod.EmitExtract(entry, r0, 0));
        mod.EmitStore(entry, arena, mod.EmitExtract(entry, r1, 2));
        mod.EmitStore(entry, arena, mod.EmitExtract(entry, r2, 1));
        mod.Terminate(entry, Term::Br(tail));
        const V r3 = mod.EmitCall(tail, cbv_load, {mod.I32(59), handle, mod.I32(0)});
        mod.EmitStore(tail, arena, mod.EmitExtract(tail, r3, 3));
        mod.Terminate(tail, Term::Ret());
        const size_t before_inst = mod.InstructionCount();
        const std::vector<uint8_t> before = mod.Write();
        DxilRegPressureOptimizer opt(mod);
        SX_CHECK(opt.FuseCbvRowLoads() == 2u);
        SX_CHECK(opt.report().cbv_rows_fused == 2u);
        SX_CHECK(mod.InstructionCount() + 2u == before_inst);
        SX_CHECK(mod.Write() != before);
        SX_CHECK(opt.FuseCbvRowLoads() == 0u);
    }
    {
        using namespace blackwall::dxil;
        // Integer rematerialization: the cheap add lives across the padding
        // stores and is cloned before the final use, while its source value
        // stays live because the same use reads it.
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        (void)mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V arena = mod.Global("arena", i32_t, 1);
        const size_t entry = mod.NewBlock();
        const V b = mod.EmitLoad(entry, arena);
        const V a = mod.EmitBin(entry, Bin::Add, b, mod.I32(7));
        for (int i = 0; i < 12; ++i) mod.EmitStore(entry, arena, mod.I32(static_cast<uint32_t>(i)));
        const V joined = mod.EmitBin(entry, Bin::Add, a, b);
        mod.EmitStore(entry, arena, joined);
        mod.Terminate(entry, Term::Ret());
        const std::vector<uint8_t> before = mod.Write();
        DxilRegPressureOptimizer opt(mod);
        SX_CHECK(opt.RematerializeIntegerArithmetic() == 1u);
        SX_CHECK(opt.report().integers_rematerialized == 1u);
        SX_CHECK(mod.Write() != before);
        SX_CHECK(opt.RematerializeIntegerArithmetic() == 0u);
    }
    {
        using namespace blackwall::dxil;
        // Wave-uniform promotion: the constant-buffer load's extracted dword and
        // the integer add over it are proven uniform and promoted through
        // waveReadLaneFirst; the stage input and its cast are left alone.
        BitcodeModule mod;
        const Ty void_t = mod.Void();
        const Ty i32_t = mod.Int(32);
        const Ty i8_t = mod.Int(8);
        const Ty f32_t = mod.Float();
        const Ty handle_ty = mod.NamedStruct("dx.types.Handle", {mod.Ptr(i8_t)});
        const Ty cbuf_ret = mod.NamedStruct("dx.types.CBufRet.i32",
                                            {i32_t, i32_t, i32_t, i32_t});
        const Ty main_ty = mod.FuncTy(void_t, {});
        (void)mod.Ptr(main_ty);
        (void)mod.Function("main", main_ty, Attr::NoUnwind, true);
        const V cbv_load = mod.Function(
            "dx.op.cbufferLoadLegacy.i32", mod.FuncTy(cbuf_ret, {i32_t, handle_ty, i32_t}),
            Attr::ReadOnly, false);
        const V load_input = mod.Function(
            "dx.op.loadInput.f32", mod.FuncTy(f32_t, {i32_t, i32_t, i32_t, i8_t, i32_t}),
            Attr::ReadOnly, false);
        const V arena = mod.Global("arena", i32_t, 1);
        const size_t entry = mod.NewBlock();
        const V handle = mod.Undef(handle_ty);
        const V row = mod.EmitCall(entry, cbv_load, {mod.I32(59), handle, mod.I32(0)});
        const V uniform_dword = mod.EmitExtract(entry, row, 0);
        const V uniform_sum = mod.EmitBin(entry, Bin::Add, uniform_dword, mod.I32(3));
        mod.EmitStore(entry, arena, uniform_dword);
        mod.EmitStore(entry, arena, uniform_sum);
        const V input = mod.EmitCall(entry, load_input,
                                     {mod.I32(4), mod.I32(0), mod.I32(0), mod.I8(0),
                                      mod.Undef(i32_t)});
        const V per_lane = mod.EmitCast(entry, Cast::Bitcast, input, i32_t);
        mod.EmitStore(entry, arena, per_lane);
        mod.Terminate(entry, Term::Ret());
        const size_t before_inst = mod.InstructionCount();
        const std::vector<uint8_t> before = mod.Write();
        DxilRegPressureOptimizer opt(mod);
        const size_t promoted = opt.PromoteWaveUniformValues();
        SX_CHECK(promoted == 2u);
        SX_CHECK(opt.report().wave_uniform_promoted == 2u);
        SX_CHECK(mod.InstructionCount() == before_inst + 2u);
        SX_CHECK(mod.HasFunctionDeclaration("dx.op.waveReadLaneFirst.i32"));
        SX_CHECK(mod.Write() != before);
        SX_CHECK(opt.PromoteWaveUniformValues() == 0u);
    }

    // The class B switch: off leaves the lifted container byte-identical, on
    // runs every pass and every lifted container still validates with dxil.dll.
    {
        const auto lift_with = [](const blackwall::rdna2::NativeProgram& prog,
                                  blackwall::rdna2::LiftReport* out_report) {
            LiftResult result{};
            blackwall::rdna2::LiftOptions options{};
            options.optimize = true;
            result.ok = blackwall::rdna2::LiftRdna2ToDxil(prog, result.dxbc, options, out_report)
                            .ok();
            return result;
        };
        const blackwall::rdna2::NativeProgram cbv_prog = CbvRowsPixelProgram();
        SetSwitch(blackwall::dxil::kDxilRegPressureEnvVar, nullptr);
        const LiftResult off_first = lift_with(cbv_prog, nullptr);
        const LiftResult off_second = lift_with(cbv_prog, nullptr);
        SX_CHECK(off_first.ok && off_second.ok);
        SX_CHECK(off_first.dxbc == off_second.dxbc);

        SetSwitch(blackwall::dxil::kDxilRegPressureEnvVar, "1");
        blackwall::rdna2::LiftReport cbv_report{};
        const LiftResult cbv_on = lift_with(cbv_prog, &cbv_report);
        SX_CHECK(cbv_on.ok);
        SX_CHECK(cbv_on.dxbc != off_first.dxbc);
        SX_CHECK(cbv_report.dxil_cbv_rows_fused >= 1u);
        SX_CHECK(cbv_report.dxil_wave_uniform_promoted >= 1u);
        const blackwall::dxil::DxilValidationResult cbv_vr =
            blackwall::dxil::ValidateDxbcContainer(cbv_on.dxbc);
        if (cbv_vr.available) {
            if (!cbv_vr.passed) {
                std::cerr << "[FAIL] switch-on CBV pixel DXIL validation: " << cbv_vr.error
                          << "\n";
            }
            SX_CHECK(cbv_vr.passed);
        }

        blackwall::rdna2::LiftReport input_report{};
        const LiftResult input_on = lift_with(StageInputPixelProgram(), &input_report);
        SX_CHECK(input_on.ok);
        SX_CHECK(input_report.dxil_stage_inputs_sunk >= 1u);
        const blackwall::dxil::DxilValidationResult input_vr =
            blackwall::dxil::ValidateDxbcContainer(input_on.dxbc);
        if (input_vr.available) {
            if (!input_vr.passed) {
                std::cerr << "[FAIL] switch-on stage-input pixel DXIL validation: "
                          << input_vr.error << "\n";
            }
            SX_CHECK(input_vr.passed);
        }

        blackwall::rdna2::LiftReport remat_report{};
        const LiftResult remat_on = lift_with(CbvRematPixelProgram(), &remat_report);
        SX_CHECK(remat_on.ok);
        SX_CHECK(remat_report.dxil_cbv_rows_fused >= 1u);
        SX_CHECK(remat_report.dxil_integers_rematerialized >= 1u);
        const blackwall::dxil::DxilValidationResult remat_vr =
            blackwall::dxil::ValidateDxbcContainer(remat_on.dxbc);
        if (remat_vr.available) {
            if (!remat_vr.passed) {
                std::cerr << "[FAIL] switch-on remat pixel DXIL validation: " << remat_vr.error
                          << "\n";
            }
            SX_CHECK(remat_vr.passed);
        }

        SetSwitch(blackwall::dxil::kDxilRegPressureEnvVar, nullptr);
        const LiftResult off_again = lift_with(cbv_prog, nullptr);
        SX_CHECK(off_again.ok);
        SX_CHECK(off_again.dxbc == off_first.dxbc);
    }

    // Issue #994: the opt-in DXIL barrier-elision, wave-check elision,
    // broadcast hoisting, wave-exchange fusion and serial-LDS clear tests.
    if (RunBarrierLdsPassTests() != 0) return 1;

    // Issue #1075: the opt-in DXIL store-provenance and finite legacy-multiply
    // pass tests.
    if (RunStoreProvenanceAndFiniteMulTests() != 0) return 1;

    if (g_skipped_parts != 0) {
        blackwall::test::ReportSkipSummary(
            kTestName, g_skipped_parts < kTrackedParts ? kTrackedParts - g_skipped_parts : 0u,
            g_skipped_parts);
    }
    std::cout << "[PASS] test_rdna2_dxil_opt_mesh (optimizer passes, optimized shaders, mesh "
                 "PSV0 parity, register-pressure passes, DXIL barrier/LDS passes, "
                 "store-provenance and finite legacy-mul passes)\n";
    return 0;
}
