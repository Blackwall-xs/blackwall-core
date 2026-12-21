// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #644 - the RDNA 2 driver hazard gates in the emitted DXIL and the
// submission path.
//
// What is checked here:
//  * the switch `BLACKWALL_RDNA2_HAZARD_GATES`: the default (none), `all`,
//    every short and long gate word, comma and plus separators, the spellings
//    of off, the unparseable report, the fresh read and the gate names;
//  * the lift key moving for every gate set: the mask is part of the option
//    digest, so a module lifted under one gate set is never served for another;
//  * gate 1, the compare-list separation: the recording of a list's compare set
//    and write set off its bottom-of-pipe commands, and the execute-call plan
//    separating a list that follows a write of an address it compares against
//    into a call of its own, with the gate off leaving the batch one call and
//    the negative cases left alone;
//  * gate 2, the pixel discard unification: two discard calls in two return
//    blocks become one exit block with one discard call and the module validates
//    with `dxil.dll`; a program with no discard and every gate off are the
//    module bytes the tree emitted before the gates existed;
//  * gate 3, the repeated-count test fold: the AMD-only guard on the device
//    class tag, the join block bypassed on its constant edge only when the
//    module repeats the compare against the same constant, and the negative
//    cases (no repeated test, a destination with phis, a phi read elsewhere);
//  * gate 4, the wave-lane read mask rule: the DPP lane read of a pixel program
//    carries the guest wave's lane mask with the gate on and validates with
//    `dxil.dll`, and the gate off reproduces today's bytes.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/device_class.h"
#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/execute_hazards.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"

using blackwall::HazardGate;
using blackwall::HazardGateCounters;
using blackwall::HazardGateName;
using blackwall::ResolveHazardGates;
using blackwall::gpu::ExecuteCallPlan;
using blackwall::gpu::ExecuteListHazardSet;
using blackwall::gpu::PlanExecuteCalls;
using blackwall::gpu::RecordExecuteListHazards;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::NativeProgram;

namespace {

constexpr uint32_t kAmdBit = blackwall::gpu::kDeviceClassAmdBit;
constexpr uint32_t kRdna2Bit = blackwall::gpu::kDeviceClassRdna2Bit;

void SetEnv(const char* name, const char* value) {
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

void PushU32(std::vector<uint8_t>& bytes, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        bytes.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFFu));
    }
}

// The few GFX10 encodings the programs below are written in.
constexpr uint32_t kSoppEndpgm = 0x001;
constexpr uint32_t kSoppBranch = 0x002;
constexpr uint32_t kSoppCbranchScc0 = 0x004;
constexpr uint32_t kSop1MovB32 = 0x003;
constexpr uint32_t kSopcCmpEqU32 = 0x006;
constexpr uint32_t kSopcCmpLtU32 = 0x008;
constexpr uint32_t kVop1MovB32 = 0x001;
constexpr uint32_t kVop1FfblB32 = 0x03A;
constexpr uint32_t kVop1MbcntLo = 0x10A;
constexpr uint32_t kInlineZero = 128u;

struct Asm {
    std::vector<uint8_t> code;

    size_t pc() const { return code.size(); }

    void word(uint32_t w) { PushU32(code, w); }

    void sop1(uint32_t op, uint32_t sdst, uint32_t ssrc0) {
        word((0x17Du << 23) | (sdst << 16) | (op << 8) | ssrc0);
    }
    void sopc(uint32_t op, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x17Eu << 23) | (op << 16) | (ssrc1 << 8) | ssrc0);
    }
    void vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst << 17) | (op << 9) | src0);
    }
    // VOP3 `v_readlane_b32 sD, vS, sN`.
    void readlane(uint32_t sdst, uint32_t vsrc0, uint32_t ssrc1) {
        word((0x35u << 26) | (0x360u << 16) | (sdst & 0xFFu));
        word(((ssrc1 & 0xFFu) << 9) | (vsrc0 & 0x1FFu));
    }
    // VOP1 `v_mov_b32_dpp vdst, vsrc` with a DPP16 control and the row/bank masks.
    void mov_dpp(uint32_t vdst, uint32_t vsrc, uint16_t ctrl, uint8_t row_mask,
                 uint8_t bank_mask) {
        word((0x3Fu << 25) | (vdst << 17) | (1u << 9) | 0xFAu);
        word((static_cast<uint32_t>(row_mask) << 28) |
             (static_cast<uint32_t>(bank_mask) << 24) | (static_cast<uint32_t>(ctrl) << 8) |
             vsrc);
    }
    // The DPP16 control of `quad_perm:[a,b,c,d]`.
    static uint16_t quad(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
        return static_cast<uint16_t>(a | (b << 2) | (c << 4) | (d << 6));
    }
    // `exp <target>, <en bits>, off, off, <src>, vm, done`.
    void export_mask(uint32_t target, uint32_t en, uint32_t src, bool vm, bool done) {
        word((0x3Eu << 26) | (target << 4) | (vm ? (1u << 12) : 0u) |
             (done ? (1u << 11) : 0u) | (en & 0xFu));
        word(src << 24);
    }
    void export_mrt0(uint32_t src0, uint32_t src1) {
        word((0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x3u);
        word((src1 << 8) | src0);
    }
    void stop() { word((0x17Fu << 23) | (1u << 16)); }

    struct Branch {
        size_t at = 0;
        uint32_t op = 0;
    };
    Branch sopp(uint32_t op) {
        Branch branch{pc(), op};
        word(0);
        return branch;
    }
    void bind(const Branch& branch, size_t target) {
        const int64_t delta =
            (static_cast<int64_t>(target) - static_cast<int64_t>(branch.at) - 4) / 4;
        const uint32_t w = (0x17Fu << 23) | (branch.op << 16) |
                           (static_cast<uint32_t>(delta) & 0xFFFFu);
        for (int i = 0; i < 4; ++i) {
            code[branch.at + static_cast<size_t>(i)] =
                static_cast<uint8_t>((w >> (8 * i)) & 0xFFu);
        }
    }
};

NativeProgram PixelProgram(const std::vector<uint8_t>& code) {
    NativeProgram program{};
    program.stage = HwStage::Ps;
    program.threads = {1u, 1u, 1u};
    program.wave64 = false;
    program.vgprs = 16;
    program.sgprs = 32;
    program.code = code;
    return program;
}

// A pixel program with two discard exits on a run-time condition:
//   v0 = 0
//   v1 = v_ffbl_b32 v0
//   s0 = v_readfirstlane_b32 v1
//   scc = (s0 == 0); if (scc == 0) goto second
//   exp null, v1 vm done          ; first discard exit
// second:
//   exp null, v1 vm done          ; second discard exit
std::vector<uint8_t> TwoDiscardPixelCode() {
    Asm a;
    a.vop1(kVop1MovB32, 0u, kInlineZero);
    a.vop1(kVop1FfblB32, 1u, 0x100u);
    a.readlane(0u, 0x101u, kInlineZero);
    a.sopc(kSopcCmpEqU32, 0u, kInlineZero);
    const Asm::Branch to_second = a.sopp(kSoppCbranchScc0);
    a.export_mask(9u, 0x8u, 1u, true, true);
    const size_t second = a.pc();
    a.export_mask(9u, 0x8u, 1u, true, true);
    a.stop();
    a.bind(to_second, second);
    return a.code;
}

// A pixel program with no discard at all: one MRT export and the end.
std::vector<uint8_t> PlainPixelCode() {
    Asm a;
    a.vop1(kVop1MovB32, 0u, kInlineZero);
    a.export_mrt0(0u, 0u);
    a.stop();
    return a.code;
}

// A pixel program whose compute path reads another lane with a DPP quad
// permute: `v_mov_b32_dpp v1, v0` with quad_perm:[1,0,3,2].
std::vector<uint8_t> DppPixelCode() {
    Asm a;
    a.vop1(kVop1MovB32, 0u, kInlineZero);
    a.mov_dpp(1u, 0u, Asm::quad(1u, 0u, 3u, 2u), 0xFu, 0xFu);
    a.export_mrt0(1u, 0u);
    a.stop();
    return a.code;
}

size_t validated_modules = 0;

void ModuleValidates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) return;
    if (!vr.passed) {
        std::cerr << "[test_i644_hazard_gates] " << what << " DXIL error: " << vr.error << "\n";
    }
    SX_REQUIRE(vr.available);
    SX_REQUIRE(vr.passed);
    ++validated_modules;
}

LiftOptions GateOptions(uint32_t gates, bool optimize = false) {
    LiftOptions options{};
    options.optimize = optimize;
    options.hazard_gates = gates;
    return options;
}

// --- 1. The switch ------------------------------------------------------

void SwitchParsing() {
    bool bad = false;
    SX_REQUIRE(blackwall::ResolveHazardGates(nullptr) == 0u);
    SX_REQUIRE(ResolveHazardGates("", &bad) == 0u && !bad);
    for (const char* off : {"off", "OFF", "0", "false", "no", "No"}) {
        bad = true;
        SX_REQUIRE(ResolveHazardGates(off, &bad) == 0u);
        SX_REQUIRE(!bad);
    }
    SX_REQUIRE(ResolveHazardGates("all", &bad) == blackwall::kAllHazardGates && !bad);
    SX_REQUIRE(ResolveHazardGates("ALL", &bad) == blackwall::kAllHazardGates && !bad);

    const uint32_t compare = 1u << 0;
    const uint32_t discards = 1u << 1;
    const uint32_t count = 1u << 2;
    const uint32_t mask = 1u << 3;
    static_assert(static_cast<uint32_t>(HazardGate::kCompareListSeparate) == (1u << 0),
                  "compare-list bit");
    static_assert(static_cast<uint32_t>(HazardGate::kDiscardExitBlock) == (1u << 1),
                  "discards bit");
    static_assert(static_cast<uint32_t>(HazardGate::kCountTestFold) == (1u << 2),
                  "count-fold bit");
    static_assert(static_cast<uint32_t>(HazardGate::kWaveReadMask) == (1u << 3),
                  "read-mask bit");
    static_assert(blackwall::kAllHazardGates == ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3)),
                  "all four hazard gates");

    SX_REQUIRE(ResolveHazardGates("compare", &bad) == compare && !bad);
    SX_REQUIRE(ResolveHazardGates("compare-list", &bad) == compare && !bad);
    SX_REQUIRE(ResolveHazardGates("discard", &bad) == discards && !bad);
    SX_REQUIRE(ResolveHazardGates("discards", &bad) == discards && !bad);
    SX_REQUIRE(ResolveHazardGates("count", &bad) == count && !bad);
    SX_REQUIRE(ResolveHazardGates("count-fold", &bad) == count && !bad);
    SX_REQUIRE(ResolveHazardGates("mask", &bad) == mask && !bad);
    SX_REQUIRE(ResolveHazardGates("read-mask", &bad) == mask && !bad);

    // Separators, case, whitespace and a mixed list.
    SX_REQUIRE(ResolveHazardGates("compare-list,read-mask", &bad) == (compare | mask) && !bad);
    SX_REQUIRE(ResolveHazardGates("DISCARDS+COUNT-FOLD", &bad) == (discards | count) && !bad);
    SX_REQUIRE(ResolveHazardGates(" all gates ", &bad) == 0u && bad);
    // A token that names no gate is reported and arms nothing; the valid
    // tokens beside it still count.
    bad = false;
    SX_REQUIRE(ResolveHazardGates("discards,bogus", &bad) == discards && bad);
    bad = false;
    SX_REQUIRE(ResolveHazardGates("bogus", &bad) == 0u && bad);

    // The process read is fresh on every call.
    SetEnv("BLACKWALL_RDNA2_HAZARD_GATES", "count-fold");
    SX_REQUIRE(blackwall::ActiveHazardGates() == count);
    SetEnv("BLACKWALL_RDNA2_HAZARD_GATES", nullptr);
    SX_REQUIRE(blackwall::ActiveHazardGates() == 0u);

    SX_REQUIRE(std::strcmp(HazardGateName(HazardGate::kCompareListSeparate), "compare-list") == 0);
    SX_REQUIRE(std::strcmp(HazardGateName(HazardGate::kDiscardExitBlock), "discards") == 0);
    SX_REQUIRE(std::strcmp(HazardGateName(HazardGate::kCountTestFold), "count-fold") == 0);
    SX_REQUIRE(std::strcmp(HazardGateName(HazardGate::kWaveReadMask), "read-mask") == 0);
    SX_REQUIRE(std::strcmp(HazardGateName(HazardGate::kNone), "none") == 0);
}

// --- 2. The lift key ----------------------------------------------------

void LiftKeyMovesBetweenGateSets() {
    const NativeProgram program = PixelProgram(PlainPixelCode());
    const LiftOptions off{};
    const uint64_t base_key = blackwall::rdna2::MakeLiftKey(program, off, 0).combined;
    SX_REQUIRE(blackwall::rdna2::MakeLiftKey(program, off, 0).combined == base_key);

    uint64_t keys[5] = {};
    keys[0] = base_key;
    const uint32_t singles[4] = {
        static_cast<uint32_t>(HazardGate::kCompareListSeparate),
        static_cast<uint32_t>(HazardGate::kDiscardExitBlock),
        static_cast<uint32_t>(HazardGate::kCountTestFold),
        static_cast<uint32_t>(HazardGate::kWaveReadMask),
    };
    for (size_t i = 0; i < 4u; ++i) {
        LiftOptions options{};
        options.hazard_gates = singles[i];
        keys[i + 1] = blackwall::rdna2::MakeLiftKey(program, options, 0).combined;
    }
    for (size_t i = 0; i < 5u; ++i) {
        for (size_t k = i + 1u; k < 5u; ++k) {
            SX_REQUIRE(keys[i] != keys[k]);
        }
    }
    // The same gate set answers the same key again, and the class tag is
    // folded beside the mask, not in place of it.
    LiftOptions again{};
    again.hazard_gates = blackwall::kAllHazardGates;
    SX_REQUIRE(blackwall::rdna2::MakeLiftKey(program, again, 0).combined ==
               [&] {
                   LiftOptions all{};
                   all.hazard_gates = blackwall::kAllHazardGates;
                   return blackwall::rdna2::MakeLiftKey(program, all, 0).combined;
               }());
    LiftOptions amd_all{};
    amd_all.hazard_gates = blackwall::kAllHazardGates;
    amd_all.host_device_class_tag = kAmdBit;
    LiftOptions amd_off{};
    amd_off.host_device_class_tag = kAmdBit;
    SX_REQUIRE(blackwall::rdna2::MakeLiftKey(program, amd_all, 0).combined !=
               blackwall::rdna2::MakeLiftKey(program, amd_off, 0).combined);
}

// --- 3. Gate 1: the compare-list separation ------------------------------

void CompareListRecordingAndPlan() {
    using blackwall::gpu::d3d12x::BottomOfPipeCommand;
    using blackwall::gpu::d3d12x::BottomOfPipeOp;
    std::vector<BottomOfPipeCommand> recorded;
    recorded.push_back({BottomOfPipeOp::Write32, 0x1000u, 1u, true});
    recorded.push_back({BottomOfPipeOp::Wait32, 0x2000u, 1u, true});
    recorded.push_back({BottomOfPipeOp::Timestamp, 0x3000u, 0u, true});
    recorded.push_back({BottomOfPipeOp::Write64, 0x4000u, 2u, false});  // unresolved
    const ExecuteListHazardSet one = RecordExecuteListHazards(recorded);
    SX_REQUIRE(one.compare_set.size() == 1u && one.compare_set[0] == 0x2000u);
    SX_REQUIRE(one.write_set.size() == 1u && one.write_set[0] == 0x1000u);

    // An empty batch and a one-list batch answer one call.
    SX_REQUIRE(PlanExecuteCalls({}, true).calls() == 0u);
    SX_REQUIRE(!PlanExecuteCalls({{}, {}}, true).separated());
    SX_REQUIRE(PlanExecuteCalls({{}, {}}, true).calls() == 1u);

    // A write followed by a compare of the same address: with the gate on the
    // later list is kept in an execute call of its own; with the gate off the
    // batch is one call.
    const std::vector<ExecuteListHazardSet> hazard = {
        {{}, {0x1000u}},
        {{0x1000u}, {}},
        {{}, {}},
    };
    const ExecuteCallPlan off = PlanExecuteCalls(hazard, false);
    SX_REQUIRE(!off.separated());
    SX_REQUIRE(off.calls() == 1u && off.call_starts[0] == 0u);
    SX_REQUIRE(off.separated_lists == 0u);

    const ExecuteCallPlan on = PlanExecuteCalls(hazard, true);
    SX_REQUIRE(on.separated());
    SX_REQUIRE(on.separated_lists == 1u);
    SX_REQUIRE(on.calls() == 3u);
    SX_REQUIRE(on.call_starts[0] == 0u && on.call_starts[1] == 1u && on.call_starts[2] == 2u);
    SX_REQUIRE(on.StartsCall(0u) && on.StartsCall(1u) && on.StartsCall(2u));

    // The conflicting list at the end of the batch is its own call too.
    const ExecuteCallPlan tail = PlanExecuteCalls({{{}, {0x500u}}, {{0x500u}, {}}}, true);
    SX_REQUIRE(tail.separated_lists == 1u && tail.calls() == 2u);
    SX_REQUIRE(tail.call_starts[0] == 0u && tail.call_starts[1] == 1u);

    // Negative: a later write does not conflict with an earlier compare.
    SX_REQUIRE(!PlanExecuteCalls({{{0x700u}, {}}, {{}, {0x700u}}}, true).separated());
    // Negative: a list that writes and compares the same address does not
    // conflict with itself.
    SX_REQUIRE(!PlanExecuteCalls({{{0x700u}, {0x700u}}}, true).separated());
    SX_REQUIRE(!PlanExecuteCalls({{{0x700u}, {0x700u}}, {{}, {}}}, true).separated());
    // Negative: two compare lists with no write between them.
    SX_REQUIRE(!PlanExecuteCalls({{{0x900u}, {}}, {{0x900u}, {}}}, true).separated());
    // A conflict against an address written two lists earlier still counts.
    SX_REQUIRE(PlanExecuteCalls({{{}, {0xAAAu}}, {{}, {}}, {{0xAAAu}, {}}}, true).separated());

    // The compare and discard counters read back and reset.
    blackwall::ResetHazardGateCounters();
    blackwall::AddHazardGateCount(HazardGate::kCompareListSeparate, 2u);
    blackwall::AddHazardGateCount(HazardGate::kCompareListSeparate, 0u);
    const HazardGateCounters counters = blackwall::GetHazardGateCounters();
    SX_REQUIRE(counters.compare_lists_separated == 2u);
    SX_REQUIRE(counters.discard_exits_unified == 0u);
    SX_REQUIRE(counters.count_tests_folded == 0u);
    SX_REQUIRE(counters.wave_reads_masked == 0u);
    blackwall::ResetHazardGateCounters();
    SX_REQUIRE(blackwall::GetHazardGateCounters().compare_lists_separated == 0u);
}

// --- 4. Gate 2: the pixel discard unification ----------------------------

void BitcodeDiscardUnificationShape() {
    blackwall::dxil::BitcodeModule mod;
    const blackwall::dxil::Ty void_t = mod.Void();
    const blackwall::dxil::Ty i1_t = mod.Int(1);
    const blackwall::dxil::Ty i32_t = mod.Int(32);
    const blackwall::dxil::Ty discard_ty = mod.FuncTy(void_t, {i32_t, i1_t});
    const blackwall::dxil::V discard =
        mod.Function("dx.op.discard", discard_ty, blackwall::dxil::Attr::NoUnwind, false);
    const size_t b0 = mod.NewBlock();
    const size_t b1 = mod.NewBlock();
    mod.EmitCall(b0, discard, {mod.I32(82), mod.Bool(true)});
    mod.Terminate(b0, blackwall::dxil::Term::Ret());
    mod.EmitCall(b1, discard, {mod.I32(82), mod.Bool(false)});
    mod.Terminate(b1, blackwall::dxil::Term::Ret());

    SX_REQUIRE(mod.BlockCount() == 2u);
    const size_t moved = mod.UnifyPixelDiscardExits();
    SX_REQUIRE(moved == 2u);
    SX_REQUIRE(mod.BlockCount() == 3u);
    const size_t exit = 2u;
    for (size_t b : {b0, b1}) {
        const auto term = mod.Terminator(b);
        SX_REQUIRE(term.has_value());
        SX_REQUIRE(term->kind == blackwall::dxil::Term::Kind::Br);
        SX_REQUIRE(term->target == exit);
    }
    // One exit block with one return terminator in the whole module.
    size_t returns = 0;
    for (size_t b = 0; b < mod.BlockCount(); ++b) {
        const auto term = mod.Terminator(b);
        if (term.has_value() && term->kind == blackwall::dxil::Term::Kind::Ret) ++returns;
    }
    SX_REQUIRE(returns == 1u);
    const auto exit_term = mod.Terminator(exit);
    SX_REQUIRE(exit_term.has_value() && exit_term->kind == blackwall::dxil::Term::Kind::Ret);
    // A second call finds nothing left to unify.
    SX_REQUIRE(mod.UnifyPixelDiscardExits() == 0u);
    SX_REQUIRE(mod.BlockCount() == 3u);
}

void PixelDiscardGateThroughTheLifter() {
    const NativeProgram two = PixelProgram(TwoDiscardPixelCode());
    std::vector<uint8_t> off_dxbc;
    LiftReport off_report{};
    SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(two, off_dxbc, GateOptions(0u), &off_report).ok());
    SX_REQUIRE(off_report.pixel_discard_exits == 0u);
    SX_REQUIRE(off_report.unsupported_opcodes.empty());
    ModuleValidates(off_dxbc, "two-discard pixel program, gate off");

    std::vector<uint8_t> on_dxbc;
    LiftReport on_report{};
    const uint32_t gate = static_cast<uint32_t>(HazardGate::kDiscardExitBlock);
    SX_REQUIRE(
        blackwall::rdna2::LiftRdna2ToDxil(two, on_dxbc, GateOptions(gate), &on_report).ok());
    SX_REQUIRE(on_report.pixel_discard_exits == 2u);
    SX_REQUIRE(on_report.unsupported_opcodes.empty());
    ModuleValidates(on_dxbc, "two-discard pixel program, gate on");
    // The gate changes the module: the unified exit block sits at the end.
    SX_REQUIRE(on_dxbc != off_dxbc);

    // With the optimizer on, the unified module still validates.
    std::vector<uint8_t> on_opt_dxbc;
    LiftReport on_opt_report{};
    SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(two, on_opt_dxbc, GateOptions(gate, true),
                                                 &on_opt_report)
                   .ok());
    SX_REQUIRE(on_opt_report.pixel_discard_exits == 2u);
    ModuleValidates(on_opt_dxbc, "two-discard pixel program, gate on, optimized");

    // Another gate set (or every gate off) leaves the discard program the
    // bytes it had, and the counts of the other gates stay zero.
    std::vector<uint8_t> other_dxbc;
    LiftReport other_report{};
    SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(
                   two, other_dxbc, GateOptions(static_cast<uint32_t>(HazardGate::kWaveReadMask)),
                   &other_report)
                   .ok());
    SX_REQUIRE(other_dxbc == off_dxbc);
    SX_REQUIRE(other_report.pixel_discard_exits == 0u);

    // A pixel program with no discard is unchanged by the gate.
    const NativeProgram plain = PixelProgram(PlainPixelCode());
    std::vector<uint8_t> plain_off;
    std::vector<uint8_t> plain_on;
    LiftReport plain_on_report{};
    SX_REQUIRE(
        blackwall::rdna2::LiftRdna2ToDxil(plain, plain_off, GateOptions(0u)).ok());
    SX_REQUIRE(
        blackwall::rdna2::LiftRdna2ToDxil(plain, plain_on, GateOptions(gate), &plain_on_report)
            .ok());
    SX_REQUIRE(plain_on == plain_off);
    SX_REQUIRE(plain_on_report.pixel_discard_exits == 0u);

    // A compute program is not a pixel program: the gate does nothing to it.
    NativeProgram compute = two;
    compute.stage = HwStage::Cs;
    compute.threads = {32u, 1u, 1u};
    std::vector<uint8_t> compute_off;
    std::vector<uint8_t> compute_on;
    LiftReport compute_on_report{};
    if (blackwall::rdna2::LiftRdna2ToDxil(compute, compute_off, GateOptions(0u)).ok() &&
        blackwall::rdna2::LiftRdna2ToDxil(compute, compute_on, GateOptions(gate),
                                          &compute_on_report)
            .ok()) {
        SX_REQUIRE(compute_on == compute_off);
        SX_REQUIRE(compute_on_report.pixel_discard_exits == 0u);
    }
}

// --- 5. Gate 3: the repeated-count test fold -----------------------------

void CountFoldGuardAndShape() {
    const uint32_t gate = static_cast<uint32_t>(HazardGate::kCountTestFold);
    LiftOptions options{};
    options.hazard_gates = gate;
    // Never on another class: tag 0 (another vendor) and the RDNA 2 bit on its
    // own both answer false.
    SX_REQUIRE(!blackwall::rdna2::HazardCountTestFoldEnabled(options));
    options.host_device_class_tag = kRdna2Bit;
    SX_REQUIRE(!blackwall::rdna2::HazardCountTestFoldEnabled(options));
    options.host_device_class_tag = kAmdBit;
    SX_REQUIRE(blackwall::rdna2::HazardCountTestFoldEnabled(options));
    options.host_device_class_tag = kAmdBit | kRdna2Bit;
    SX_REQUIRE(blackwall::rdna2::HazardCountTestFoldEnabled(options));
    // Never with the gate off, whatever the class.
    options.hazard_gates = 0u;
    SX_REQUIRE(!blackwall::rdna2::HazardCountTestFoldEnabled(options));
    options.hazard_gates = static_cast<uint32_t>(HazardGate::kDiscardExitBlock);
    SX_REQUIRE(!blackwall::rdna2::HazardCountTestFoldEnabled(options));

    // The join shape: b0 tests the count against 0 and skips the search on one
    // side, b1 is the search arm and b2 the join that tests the joined value
    // against 0 again.
    struct Built {
        blackwall::dxil::BitcodeModule mod;
        size_t b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0;
        blackwall::dxil::Ty i32{};
    };
    auto build = [](bool repeat_elsewhere, bool destination_has_phi, bool phi_escapes) -> Built {
        Built out;
        out.i32 = out.mod.Int(32);
        out.b0 = out.mod.NewBlock();
        out.b1 = out.mod.NewBlock();
        out.b2 = out.mod.NewBlock();
        out.b3 = out.mod.NewBlock();
        out.b4 = out.mod.NewBlock();
        // The earlier test of the same count against 0 (or another constant
        // when the control asks for no repeat).
        const blackwall::dxil::V earlier_value =
            out.mod.EmitBin(out.b0, blackwall::dxil::Bin::Add, out.mod.I32(2), out.mod.I32(2));
        const blackwall::dxil::V earlier = out.mod.EmitCmp(
            out.b0, blackwall::dxil::pred::kEq, earlier_value,
            repeat_elsewhere ? out.mod.I32(0) : out.mod.I32(9));
        out.mod.Terminate(out.b0,
                          blackwall::dxil::Term::CondBr(earlier, out.b1, out.b2));
        const blackwall::dxil::V searched =
            out.mod.EmitBin(out.b1, blackwall::dxil::Bin::Add, out.mod.I32(4), out.mod.I32(1));
        out.mod.Terminate(out.b1, blackwall::dxil::Term::Br(out.b2));
        const blackwall::dxil::V joined = out.mod.EmitPhi(out.b2, out.i32);
        out.mod.SetPhi(joined, {{out.mod.I32(0), out.b0}, {searched, out.b1}});
        const blackwall::dxil::V test =
            out.mod.EmitCmp(out.b2, blackwall::dxil::pred::kEq, joined, out.mod.I32(0));
        out.mod.Terminate(out.b2, blackwall::dxil::Term::CondBr(test, out.b3, out.b4));
        if (destination_has_phi) {
            const blackwall::dxil::V dphi = out.mod.EmitPhi(out.b3, out.i32);
            out.mod.SetPhi(dphi, {{out.mod.I32(1), out.b2}});
        } else {
            // A pure value in the destination block, so it is not empty and
            // does not read the join's phi.
            out.mod.EmitBin(out.b3, blackwall::dxil::Bin::Add, out.mod.I32(1), out.mod.I32(2));
        }
        out.mod.Terminate(out.b3, blackwall::dxil::Term::Ret());
        out.mod.Terminate(out.b4, blackwall::dxil::Term::Ret());
        if (phi_escapes) {
            // A block outside the join reads the join's phi.
            out.mod.EmitBin(out.b4, blackwall::dxil::Bin::Add, joined, out.mod.I32(2));
        }
        return out;
    };

    {
        Built m = build(true, false, false);
        SX_REQUIRE(m.mod.FoldRepeatedCountTest() == 1u);
        const auto b0_term = m.mod.Terminator(m.b0);
        SX_REQUIRE(b0_term.has_value());
        SX_REQUIRE(b0_term->kind == blackwall::dxil::Term::Kind::CondBr);
        // The skip edge went straight to the side the joined 0 takes: the
        // joined value is 0 and the test is `== 0`, so that side is b3.
        SX_REQUIRE(b0_term->false_target == m.b3);
        SX_REQUIRE(b0_term->target == m.b1);
        // The join keeps the search edge and lost the bypassed one: a second
        // run finds no edge to fold.
        SX_REQUIRE(m.mod.FoldRepeatedCountTest() == 0u);
    }
    {
        // The test is not repeated anywhere: the fold must not fire.
        Built m = build(false, false, false);
        SX_REQUIRE(m.mod.FoldRepeatedCountTest() == 0u);
        const auto b0_term = m.mod.Terminator(m.b0);
        SX_REQUIRE(b0_term.has_value() && b0_term->false_target == m.b2);
    }
    {
        // The destination carries phis: the bypassed edge cannot supply the
        // values the join would have handed it, so the fold must not fire.
        Built m = build(true, true, false);
        SX_REQUIRE(m.mod.FoldRepeatedCountTest() == 0u);
    }
    {
        // A block outside the join reads the join's phi: bypassing the edge
        // would name a value its path no longer computes.
        Built m = build(true, false, true);
        SX_REQUIRE(m.mod.FoldRepeatedCountTest() == 0u);
    }
}

// --- 6. Gate 4: the wave-lane read mask rule ----------------------------

void WaveLaneReadMaskGate() {
    const NativeProgram dpp = PixelProgram(DppPixelCode());
    const uint32_t gate = static_cast<uint32_t>(HazardGate::kWaveReadMask);

    std::vector<uint8_t> off_dxbc;
    LiftReport off_report{};
    SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(dpp, off_dxbc, GateOptions(0u), &off_report).ok());
    SX_REQUIRE(off_report.wave_lane_reads_masked == 0u);
    SX_REQUIRE(off_report.unsupported_opcodes.empty());
    ModuleValidates(off_dxbc, "DPP pixel program, gate off");

    std::vector<uint8_t> on_dxbc;
    LiftReport on_report{};
    SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(dpp, on_dxbc, GateOptions(gate), &on_report).ok());
    SX_REQUIRE(on_report.wave_lane_reads_masked == 1u);
    SX_REQUIRE(on_report.unsupported_opcodes.empty());
    ModuleValidates(on_dxbc, "DPP pixel program, gate on");
    SX_REQUIRE(on_dxbc != off_dxbc);

    // Every other gate leaves the DPP program as it was; the discard gate on a
    // program with no discard leaves it as it was too.
    std::vector<uint8_t> other_dxbc;
    LiftReport other_report{};
    SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(
                   dpp, other_dxbc,
                   GateOptions(static_cast<uint32_t>(HazardGate::kDiscardExitBlock)),
                   &other_report)
                   .ok());
    SX_REQUIRE(other_dxbc == off_dxbc);
    SX_REQUIRE(other_report.wave_lane_reads_masked == 0u);

    // A program with no wave-lane read is unchanged by the gate.
    const NativeProgram plain = PixelProgram(PlainPixelCode());
    std::vector<uint8_t> plain_off;
    std::vector<uint8_t> plain_on;
    LiftReport plain_report{};
    SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(plain, plain_off, GateOptions(0u)).ok());
    SX_REQUIRE(
        blackwall::rdna2::LiftRdna2ToDxil(plain, plain_on, GateOptions(gate), &plain_report).ok());
    SX_REQUIRE(plain_on == plain_off);
    SX_REQUIRE(plain_report.wave_lane_reads_masked == 0u);
}

}  // namespace

int main() {
    SwitchParsing();
    LiftKeyMovesBetweenGateSets();
    CompareListRecordingAndPlan();
    BitcodeDiscardUnificationShape();
    PixelDiscardGateThroughTheLifter();
    CountFoldGuardAndShape();
    WaveLaneReadMaskGate();
    std::printf("[test_i644_hazard_gates] PASS (dxil.dll validated %zu module(s))\n",
                validated_modules);
    return 0;
}
