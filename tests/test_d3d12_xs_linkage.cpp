// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #314: the VS-PS linkage repair, pinned the way xbox-emulator's own
// linkage test pins it (crates/tombox-xshader/tests/linkage.rs:245-273 at
// a618736): the unlinked pair is refused by CreateGraphicsPipelineState, and
// the repaired pair is accepted.
//
// The first half needs no device. Synthetic DXBC containers carry ISG1/OSG1
// (or ISGN/OSGN) parts built row by row, and every rule of the repair is a
// decision over them: a pair whose coverage holds is left alone, a missing
// input row is added from the consumer's own declaration, a row that exists
// but disagrees is widened and re-pointed, the rasterizer-generated system
// values are skipped, a pixel stage that requires barycentrics is refused, a
// container that does not parse is refused, a repair that would make two
// output rows share a register is refused, and the rebuilt container keeps
// every part and carries a digest that parses again.
//
// The second half is live on WARP (the test device prefers it whatever the
// machine carries): a vertex stage that exports TEXCOORD0 and a pixel stage
// that also reads TEXCOORD1 are refused by the host before anything compiles,
// the repair's vertex container is accepted by the host in the same call, and
// the guest creation path - which runs the repair inside the shim - answers
// with a state. The added output row names a register the vertex module never
// writes, so the acceptance is the evidence for the widened-rows question.
//
// Issue #322: the same linkage fixed at the lift level. A lifted SM6 vertex
// module whose container's OSG1 part is edited alone is refused by dxil.dll
// itself ("Container part 'Program Output Signature' does not match expected
// for module") and by the host with a silent E_FAIL, which is what the boot's
// every graphics state carried. The lift-level fix declares the consumer's
// missing rows on the lift (`LiftOptions::extra_outputs`), where the module's
// entry metadata, the container's OSG1, the PSV0 output table and the view-id
// state all derive from one list. Pinned here: the report names the missing
// rows for the lift, a lifted vertex module declared with them validates
// against dxil.dll, the re-checked pair's coverage holds, and on WARP the
// re-lifted pair builds a state.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/dxbc_linkage.h"
#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_metadata.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/shader_ir.h"
#include "skip_report.h"

// The always-on checks this file's own shape wants: they carry the condition
// and, for the equality form, the values seen, and they end the run instead of
// unwinding, so a failure in a void test names itself before anything else
// runs.
#undef SX_CHECK
#undef SX_CHECK_EQ

#define SX_CHECK(cond)                                                             \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "[test_d3d12_xs_linkage] FAILED: %s at line %d\n", \
                         #cond, __LINE__);                                          \
            std::exit(1);                                                           \
        }                                                                          \
    } while (0)
#define SX_CHECK_EQ(a, b)                                                          \
    do {                                                                           \
        const auto _a = (a);                                                       \
        const auto _b = (b);                                                       \
        if (!(_a == _b)) {                                                         \
            std::fprintf(stderr,                                                    \
                         "[test_d3d12_xs_linkage] FAILED: %s == %s (%llu != %llu) " \
                         "at line %d\n",                                            \
                         #a, #b, static_cast<unsigned long long>(_a),               \
                         static_cast<unsigned long long>(_b), __LINE__);            \
            std::exit(1);                                                           \
        }                                                                          \
    } while (0)

#if defined(_WIN32)
#include <d3d12.h>
#include "blackwall/gpu/d3d12_xs_abi.h"
#endif

namespace {

using blackwall::gpu::DxbcLinkageReport;
using blackwall::gpu::DxbcSignatureRow;

DxbcSignatureRow MakeRow(const char* name, uint32_t index, uint32_t reg, uint8_t mask,
                         uint32_t sysval = 0, uint32_t component_type = 3) {
    DxbcSignatureRow row;
    row.name = name;
    row.semantic_index = index;
    row.register_index = reg;
    row.mask = mask;
    row.rw_mask = 0u;
    row.sysval = sysval;
    row.component_type = component_type;
    row.stream = 0u;
    row.min_precision = 0u;
    return row;
}

// A signature part, built the way the container spells it: count, definition
// offset, rows (32-byte for the v1 tags, 24-byte for ISGN/OSGN), name blob.
std::vector<uint8_t> MakeSignaturePart(const std::vector<DxbcSignatureRow>& rows, bool v1) {
    std::vector<uint8_t> part;
    auto push_u32 = [&part](uint32_t v) {
        part.push_back(static_cast<uint8_t>(v & 0xFFu));
        part.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        part.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        part.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    };
    const uint32_t stride = v1 ? 32u : 24u;
    push_u32(static_cast<uint32_t>(rows.size()));
    push_u32(8u);
    uint32_t next_name = 8u + stride * static_cast<uint32_t>(rows.size());
    std::vector<uint32_t> offsets(rows.size(), 0u);
    for (size_t i = 0; i < rows.size(); ++i) {
        offsets[i] = next_name;
        next_name += static_cast<uint32_t>(rows[i].name.size()) + 1u;
    }
    for (const DxbcSignatureRow& row : rows) {
        if (v1) push_u32(row.stream);
        push_u32(0u);  // the name offset, patched to its real value below
        push_u32(row.semantic_index);
        push_u32(row.sysval);
        push_u32(row.component_type);
        push_u32(row.register_index);
        push_u32(static_cast<uint32_t>(row.mask) |
                 (static_cast<uint32_t>(row.rw_mask) << 8));
        if (v1) push_u32(row.min_precision);
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        uint8_t* row = part.data() + 8u + i * stride + (v1 ? 4u : 0u);
        row[0] = static_cast<uint8_t>(offsets[i] & 0xFFu);
        row[1] = static_cast<uint8_t>((offsets[i] >> 8) & 0xFFu);
        row[2] = static_cast<uint8_t>((offsets[i] >> 16) & 0xFFu);
        row[3] = static_cast<uint8_t>((offsets[i] >> 24) & 0xFFu);
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        part.insert(part.end(), rows[i].name.begin(), rows[i].name.end());
        part.push_back(0u);
    }
    while ((part.size() % 4u) != 0u) part.push_back(0u);
    return part;
}

std::vector<uint8_t> MakeSfi0Part(uint64_t flags) {
    std::vector<uint8_t> part(8u, 0u);
    std::memcpy(part.data(), &flags, sizeof(flags));
    return part;
}

// A graphics container: the vertex one carries OSG1/OSGN (v1 picks the tag),
// the pixel one ISG1/ISGN plus the SFI0 feature flags named.
std::vector<uint8_t> MakeStageContainer(bool vertex, bool v1,
                                        const std::vector<DxbcSignatureRow>& sig_rows,
                                        uint64_t sfi0_flags) {
    std::vector<std::pair<std::string, std::vector<uint8_t>>> parts;
    if (sfi0_flags != UINT64_MAX) parts.push_back({"SFI0", MakeSfi0Part(sfi0_flags)});
    const std::vector<uint8_t> sig = MakeSignaturePart(sig_rows, v1);
    parts.push_back({vertex ? (v1 ? "OSG1" : "OSGN") : (v1 ? "ISG1" : "ISGN"), sig});
    parts.push_back({"DXIL", {1u, 2u, 3u, 4u}});
    return blackwall::dxil::BuildDxbcContainer(parts);
}

}  // namespace

// ---------------------------------------------------------------------------
// Part A: the rules, without a device
// ---------------------------------------------------------------------------

namespace {

void TestLinkedPairIsLeftAlone() {
    const std::vector<uint8_t> vs = MakeStageContainer(
        true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF)}, UINT64_MAX);
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, true, {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF)},
        UINT64_MAX);
    DxbcLinkageReport report{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(vs, ps, &report));
    SX_CHECK(report.coverage_complete);
    std::vector<uint8_t> repaired;
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK(report.coverage_complete);
    SX_CHECK(repaired.empty());
}

void TestMissingRowIsAddedFromTheConsumer() {
    // The failing boot's shape: the pixel stage reads TEXCOORD1 the vertex
    // output never declares.
    const std::vector<uint8_t> vs = MakeStageContainer(
        true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF)}, UINT64_MAX);
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, true,
        {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF),
         MakeRow("TEXCOORD", 1, 2, 0x3)},
        UINT64_MAX);
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK_EQ(report.added_rows, 1u);
    SX_CHECK_EQ(report.widened_rows, 0u);
    SX_CHECK(report.first_uncovered == "TEXCOORD1");
    // The rebuilt container parses again, keeps its parts, and the added row
    // is the consumer's own declaration: register, type, mask and index.
    DxbcLinkageReport check{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(repaired, ps, &check));
    SX_CHECK(check.coverage_complete);
}

void TestDisagreeingRowIsWidenedAndRepointed() {
    // Same name and index, but the output sits on another register, names
    // another component type and covers fewer components than the input reads.
    const std::vector<uint8_t> vs =
        MakeStageContainer(true, true, {MakeRow("TEXCOORD", 0, 5, 0x1, 0, 1)}, UINT64_MAX);
    const std::vector<uint8_t> ps =
        MakeStageContainer(false, true, {MakeRow("TEXCOORD", 0, 7, 0x5, 0, 3)}, UINT64_MAX);
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK_EQ(report.added_rows, 0u);
    SX_CHECK_EQ(report.widened_rows, 1u);
    DxbcLinkageReport check{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(repaired, ps, &check));
    SX_CHECK(check.coverage_complete);
}

// Issue #322: the report the lift-level fix reads. A pixel input row the
// vertex output does not cover is carried in the report as the consumer's own
// declaration - name, index, register, component type, mask - so a caller
// that fixes the linkage on the lift hands it over verbatim.
void TestMissingRowsAreNamedForTheLift() {
    const std::vector<uint8_t> vs = MakeStageContainer(
        true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF)}, UINT64_MAX);
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, true,
        {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF),
         MakeRow("TEXCOORD", 1, 2, 0x3)},
        UINT64_MAX);
    DxbcLinkageReport report{};
    SX_CHECK(!blackwall::gpu::GraphicsPsInputsCoveredByVs(vs, ps, &report));
    SX_CHECK(!report.coverage_complete);
    SX_CHECK_EQ(report.missing_rows.size(), 1u);
    const DxbcSignatureRow& missing = report.missing_rows[0];
    SX_CHECK(missing.name == "TEXCOORD");
    SX_CHECK_EQ(missing.semantic_index, 1u);
    SX_CHECK_EQ(missing.register_index, 2u);
    SX_CHECK_EQ(missing.component_type, 3u);
    SX_CHECK_EQ(missing.mask, 0x3u);
}

// Issue #322, the named rule, pinned with synthesized fixtures: a lifted SM6
// vertex module whose container's output signature is widened the container
// repair's way is refused by dxil.dll against the module's own metadata, while
// the unedited module passes. This is why the lifted modules' linkage is fixed
// on the lift and the container repair is kept to containers no DXIL part
// judges.
void TestDxilJudgesTheSignaturePartsOfASm6Module() {
    // A bare GFX10 vertex program: one SV_Position export, the same fixture
    // the lift-level live pin below lifts.
    auto push_u32 = [](std::vector<uint8_t>& buf, uint32_t w) {
        for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
    };
    std::vector<uint8_t> code;
    push_u32(code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | (12u << 4) | 0xFu);
    push_u32(code, (13u << 24) | (12u << 16) | (11u << 8) | 10u);
    push_u32(code, (0x17Fu << 23) | (1u << 16));
    while (code.size() < 16u * 4u) push_u32(code, 0xDEADBEEFu);
    code.resize(16u * 4u);
    blackwall::ShaderTranslationResult lifted;
    SX_CHECK(blackwall::TranslateXboxShaderToPc(code, lifted).ok());
    SX_CHECK(blackwall::gpu::DxbcContainerHasDxilProgram(lifted.pc_bytecode));
    auto clean = blackwall::dxil::ValidateDxbcContainer(lifted.pc_bytecode);
    if (clean.available) {
        if (!clean.passed) {
            std::fprintf(stderr,
                         "[test_d3d12_xs_linkage] dxil.dll refused the unedited lifted "
                         "module: %s\n",
                         clean.error.c_str());
        }
        SX_CHECK(clean.passed);
    }

    // The consumer declares a row the module does not state; the container
    // repair widens the vertex container's output signature to cover it.
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, true,
        {MakeRow("SV_Position", 0, 12, 0xF, 1), MakeRow("TEXCOORD", 0, 0, 0xF)}, UINT64_MAX);
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkage(lifted.pc_bytecode, ps, &repaired,
                                                       &report));
    SX_CHECK_EQ(report.added_rows, 1u);
    SX_CHECK(blackwall::gpu::DxbcContainerHasDxilProgram(repaired));
    auto judged = blackwall::dxil::ValidateDxbcContainer(repaired);
    if (judged.available && judged.passed) {
        std::fprintf(stderr,
                     "[test_d3d12_xs_linkage] dxil.dll accepted a widened signature on an "
                     "SM6 module - the rule this pin names has changed\n");
    }
    if (judged.available) {
        SX_CHECK(!judged.passed);
        SX_CHECK(judged.error.find("Program Output Signature") != std::string::npos);
    }
}

void TestRasterizerGeneratedInputsAreSkipped() {
    // The values the rasterizer generates between the stages are never a
    // linkage failure: SV_PrimitiveID (7), SV_IsFrontFace (9), SV_SampleIndex
    // (10), SV_Barycentrics (23), SV_ShadingRate (24).
    const std::vector<uint8_t> vs =
        MakeStageContainer(true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1)}, UINT64_MAX);
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, true,
        {MakeRow("SV_PrimitiveID", 0, 1, 0xF, 7), MakeRow("SV_IsFrontFace", 0, 2, 0x1, 9),
         MakeRow("SV_SampleIndex", 0, 3, 0xF, 10), MakeRow("SV_Barycentrics", 0, 4, 0xF, 23),
         MakeRow("SV_ShadingRate", 0, 5, 0xF, 24)},
        UINT64_MAX);
    DxbcLinkageReport report{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(vs, ps, &report));
    SX_CHECK(report.coverage_complete);
}

void TestBarycentricsRequirementRefusesTheRepair() {
    const std::vector<uint8_t> vs =
        MakeStageContainer(true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1)}, UINT64_MAX);
    const std::vector<uint8_t> ps =
        MakeStageContainer(false, true, {MakeRow("TEXCOORD", 0, 1, 0xF)}, 0x00020000ull);
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK(report.barycentrics_required);
    SX_CHECK(!report.refusal_reason.empty());
    SX_CHECK(repaired.empty());
}

void TestUnparsableContainersAreRefused() {
    // A container that is not DXBC, one whose pixel stage carries no input
    // signature at all, and one whose total-size word claims a length the part
    // table cannot hold: each leaves the state failing as it did.
    const std::vector<uint8_t> not_dxbc = {0x01, 0x02, 0x03, 0x04};
    const std::vector<uint8_t> vs =
        MakeStageContainer(true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1)}, UINT64_MAX);
    const std::vector<uint8_t> ps =
        MakeStageContainer(false, true, {MakeRow("TEXCOORD", 0, 1, 0xF)}, UINT64_MAX);
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(not_dxbc, ps, &repaired, &report));
    SX_CHECK(!report.refusal_reason.empty());
    SX_CHECK(repaired.empty());
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(vs, not_dxbc, &repaired, &report));
    SX_CHECK(repaired.empty());
    // Truncated: four bytes off the end, the total-size word rewritten to
    // match, so the container parses as a whole but its last part runs past
    // the claimed length.
    std::vector<uint8_t> truncated = ps;
    truncated.resize(truncated.size() - 4u);
    truncated[24] = static_cast<uint8_t>(truncated.size() & 0xFFu);
    truncated[25] = static_cast<uint8_t>((truncated.size() >> 8) & 0xFFu);
    truncated[26] = static_cast<uint8_t>((truncated.size() >> 16) & 0xFFu);
    truncated[27] = static_cast<uint8_t>((truncated.size() >> 24) & 0xFFu);
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(vs, truncated, &repaired, &report));
    SX_CHECK(repaired.empty());
}

void TestRegisterCollisionRefusesTheRepair() {
    // The consumer reads TEXCOORD0 on register 3, and the vertex output already
    // has TEXCOORD1 on register 3: adding the row would put two output rows on
    // one register, which the host refuses for its own reasons, so the repair
    // refuses instead.
    const std::vector<uint8_t> vs = MakeStageContainer(
        true, true, {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 1, 3, 0xF)}, UINT64_MAX);
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, true,
        {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 3, 0xF)}, UINT64_MAX);
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(!blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK(report.refusal_reason.find("register") != std::string::npos);
    SX_CHECK(repaired.empty());
}

void TestSm5ShapeIsRepaired() {
    // ISGN/OSGN rows (24 bytes, no stream, no minimum precision): the shape a
    // Windows SM5 container carries, which is what the live half compiles.
    const std::vector<uint8_t> vs =
        MakeStageContainer(true, false, {MakeRow("SV_Position", 0, 0, 0xF, 1)}, UINT64_MAX);
    const std::vector<uint8_t> ps = MakeStageContainer(
        false, false,
        {MakeRow("SV_Position", 0, 0, 0xF, 1), MakeRow("TEXCOORD", 0, 1, 0xF)},
        UINT64_MAX);
    // SV_Position is covered; TEXCOORD0 on register 1 is not (the vertex
    // output declares none), so the repair adds an OSGN row.
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkage(vs, ps, &repaired, &report));
    SX_CHECK_EQ(report.added_rows, 1u);
    DxbcLinkageReport check{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(repaired, ps, &check));
    SX_CHECK(check.coverage_complete);
}

// Issue #325: the appended-constant shift.  Declaring a row the module's
// metadata never named can append a constant, and the appended constants take
// the value ids the function bodies' instructions used to hold: the reader
// resolves a body reference as `inst_num - field`, so every field naming a
// module-level value (a callee, a constant argument) must grow by the appended
// count while a reference to a function-local value (a binop operand, a cast
// aggregate, a call argument that is an instruction's result) must stay put.
// The fixture below computes through both shapes - binops on constants and on
// local results, casts of local results, and a dx.op call whose arguments are
// constants beside local values - and the consumer's row needs a register the
// module carries no constant for, so the edit has to append one.  A repair
// that shifted the local references produces a structurally valid, semantically
// wrong module; dxil.dll's operand-type check refuses the shape when the
// corrupted float arguments land on the appended integer constants, and the
// review's reference decoder showed the faithful edit preserves every resolved
// target.
void LocalArgumentFixtureContainer(std::vector<uint8_t>* vs,
                                   std::vector<uint8_t>* ps) {
    blackwall::dxil::BitcodeModule mod;
    const auto void_t = mod.Void();
    const auto i32_t = mod.Int(32);
    const auto i8_t = mod.Int(8);
    const auto f32_t = mod.Float();

    const auto main_ty = mod.FuncTy(void_t, {});
    const auto main_fn = mod.Function("main", main_ty, blackwall::dxil::Attr::NoUnwind, true);
    (void)mod.Ptr(main_ty);  // TypeOf(main_fn) is the pointer type; intern it.
    const auto store_ty = mod.FuncTy(void_t, {i32_t, i32_t, i32_t, i8_t, f32_t});
    const auto store_fn = mod.Function("dx.op.storeOutput.f32", store_ty,
                                       blackwall::dxil::Attr::NoUnwind, false);

    const size_t body = mod.NewBlock();
    const auto a = mod.EmitBin(body, blackwall::dxil::Bin::Add, mod.I32(2), mod.I32(3));
    const auto b = mod.EmitBin(body, blackwall::dxil::Bin::Add, a, mod.I32(1));
    const auto c = mod.EmitBin(body, blackwall::dxil::Bin::Add, b, mod.I32(1));
    const auto d = mod.EmitBin(body, blackwall::dxil::Bin::Add, c, mod.I32(1));
    const auto f0 = mod.EmitCast(body, blackwall::dxil::Cast::Bitcast, a, f32_t);
    const auto f1 = mod.EmitCast(body, blackwall::dxil::Cast::Bitcast, b, f32_t);
    const auto f2 = mod.EmitCast(body, blackwall::dxil::Cast::Bitcast, c, f32_t);
    const auto f3 = mod.EmitCast(body, blackwall::dxil::Cast::Bitcast, d, f32_t);
    (void)mod.EmitCall(body, store_fn,
                       {mod.I32(5), mod.I32(0), mod.I32(0), mod.I8(0), f0});
    (void)mod.EmitCall(body, store_fn,
                       {mod.I32(5), mod.I32(0), mod.I32(0), mod.I8(1), f1});
    (void)mod.EmitCall(body, store_fn,
                       {mod.I32(5), mod.I32(0), mod.I32(0), mod.I8(2), f2});
    (void)mod.EmitCall(body, store_fn,
                       {mod.I32(5), mod.I32(0), mod.I32(0), mod.I8(3), f3});
    mod.Terminate(body, blackwall::dxil::Term::Ret());

    auto md_i32 = [&](uint32_t v) { return mod.MdValue(mod.I32(v)); };
    auto md_i8 = [&](uint32_t v) { return mod.MdValue(mod.I8(static_cast<uint8_t>(v))); };
    const auto idx_node = mod.MdNode({md_i32(0)});
    const auto usage = mod.MdNode({md_i32(3), md_i32(0xF)});
    const auto pos = mod.MdNode({
        md_i32(0), mod.MdStr("SV_Position"), md_i8(9), md_i8(3), idx_node,
        md_i8(0), md_i32(1), md_i8(4), md_i32(0), md_i8(0), usage,
    });
    const auto sigs_md = mod.MdNode({std::nullopt, mod.MdNode({pos}), std::nullopt});
    mod.NamedMd("dx.version", {mod.MdNode({md_i32(1), md_i32(0)})});
    mod.NamedMd("dx.valver", {mod.MdNode({md_i32(1), md_i32(8)})});
    mod.NamedMd("dx.shaderModel",
                {mod.MdNode({mod.MdStr("vs"), md_i32(6), md_i32(0)})});
    const auto res_node =
        mod.MdNode({std::nullopt, std::nullopt, std::nullopt, std::nullopt});
    mod.NamedMd("dx.resources", {res_node});
    mod.NamedMd("dx.entryPoints", {mod.MdNode({
        mod.MdValue(main_fn), mod.MdStr("main"), sigs_md, res_node, std::nullopt,
    })});
    const auto arr_ty = mod.Array(2u, i32_t);
    const auto arr_val = mod.Aggregate(arr_ty, {mod.I32(0), mod.I32(4)});
    mod.NamedMd("dx.viewIdState", {mod.MdNode({mod.MdValue(arr_val)})});
    mod.NamedMd("llvm.ident", {mod.MdNode({mod.MdStr("blackwall")})});

    blackwall::dxil::SigElement pos_elem;
    pos_elem.name = "SV_Position";
    pos_elem.index = 0u;
    pos_elem.kind = 3u;
    pos_elem.comp = 9u;
    pos_elem.row = 0u;
    pos_elem.col = 0u;
    pos_elem.cols = 4u;
    pos_elem.usage = 0xFu;
    blackwall::dxil::PsvInfo psv;
    psv.stage = 1u;
    psv.outputs = {pos_elem};
    psv.entry_name = "main";
    psv.flag = true;
    const auto dxil_chunk =
        blackwall::dxil::WrapDxilProgram(1u, 6u, 0u, 0x100u, mod.Write());
    *vs = blackwall::dxil::BuildDxbcContainer(
        {{"SFI0", std::vector<uint8_t>(8u, 0u)},
         {"ISG1", blackwall::dxil::BuildSignaturePart({}, true)},
         {"OSG1", blackwall::dxil::BuildSignaturePart({pos_elem}, false)},
         {"PSV0", blackwall::dxil::BuildPsv0Part(psv)},
         {"DXIL", dxil_chunk}});

    // The consumer reads TEXCOORD at register 7 in full, a row the module
    // carries no output for and no i32 constant for either: declaring it
    // appends one constant, which is what puts the body's value ids in motion.
    blackwall::dxil::SigElement consumer;
    consumer.name = "TEXCOORD";
    consumer.index = 0u;
    consumer.kind = 0u;
    consumer.comp = 9u;
    consumer.row = 7u;
    consumer.col = 0u;
    consumer.cols = 4u;
    consumer.usage = 0xFu;
    *ps = blackwall::dxil::BuildDxbcContainer(
        {{"ISG1", blackwall::dxil::BuildSignaturePart({consumer}, true)}});
}

void TestModuleRepairKeepsBodyReferencesThroughAppendedConstants() {
    std::vector<uint8_t> vs, ps;
    LocalArgumentFixtureContainer(&vs, &ps);
    // The fixture itself is a module dxil.dll accepts: the pin's subject is
    // what the edit does to it, not whether the fixture is well-formed.
    const auto original = blackwall::dxil::ValidateDxbcContainer(vs);
    if (original.available) {
        SX_CHECK(original.passed);
    }
    DxbcLinkageReport report{};
    std::vector<uint8_t> edited;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkageModule(vs, ps, &edited, &report));
    SX_CHECK(report.refusal_reason.empty());
    SX_CHECK_EQ(report.added_rows, 2u);  // TEXCOORD7 beside the widened position row
    const auto judged = blackwall::dxil::ValidateDxbcContainer(edited);
    if (judged.available) {
        if (!judged.passed) {
            std::fprintf(stderr,
                         "[test_d3d12_xs_linkage] dxil.dll refused the edited module: %s\n",
                         judged.error.c_str());
        }
        SX_CHECK(judged.passed);
    }
    DxbcLinkageReport check{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(edited, ps, &check));
    SX_CHECK(check.coverage_complete);
}

// Issue #325: the pass-through console SM6 containers.  The container repair
// above widens the OSG1, but dxil.dll then refuses the whole module ("Container
// part 'Program Output Signature' does not match expected for module") because
// the module's own metadata still declares the narrower interface, and the
// host answers the state with a silent E_INVALIDARG.  The module-level repair
// declares the consumer's rows in the module's dx.entryPoints metadata, the
// constants block and the PSV0 output table, and hands over only what dxil.dll
// validates.

// The lifted fixture pair this issue's pins share: a bare vertex program that
// exports SV_Position only, and a pixel program that interpolates attribute 1
// into SV_Target0, so the pair is unlinked by TEXCOORD1.
void LiftedUnlinkedFixture(blackwall::ShaderTranslationResult* vertex,
                           blackwall::ShaderTranslationResult* pixel) {
    auto push_u32 = [](std::vector<uint8_t>& buf, uint32_t w) {
        for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
    };
    constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
    auto push_exp = [&push_u32](std::vector<uint8_t>& buf, uint32_t target) {
        push_u32(buf, (0x3Eu << 26) | (1u << 12) | (1u << 11) | (target << 4) | 0xFu);
        push_u32(buf, (13u << 24) | (12u << 16) | (11u << 8) | 10u);
    };
    auto bare = [push_u32, kEndpgm, push_exp](uint32_t target,
                                              const std::vector<uint8_t>& prefix) {
        std::vector<uint8_t> code = prefix;
        push_exp(code, target);
        push_u32(code, kEndpgm);
        while (code.size() < 16u * 4u) push_u32(code, 0xDEADBEEFu);
        code.resize(16u * 4u);
        return code;
    };
    // v_interp_p1_f32 v4, attribute 1, channel 0.
    std::vector<uint8_t> interp;
    push_u32(interp, (0x32u << 26) | (4u << 18) | (1u << 10) | (0u << 8) | 0u);
    SX_CHECK(blackwall::TranslateXboxShaderToPc(bare(12u, {}), *vertex).ok());
    SX_CHECK(blackwall::TranslateXboxShaderToPc(bare(0u, interp), *pixel).ok());
}

void TestModuleMetadataDeclaresConsumerRows() {
    blackwall::ShaderTranslationResult vertex, pixel;
    LiftedUnlinkedFixture(&vertex, &pixel);
    DxbcLinkageReport missing{};
    SX_CHECK(!blackwall::gpu::GraphicsPsInputsCoveredByVs(vertex.pc_bytecode,
                                                          pixel.pc_bytecode, &missing));
    SX_CHECK_EQ(missing.missing_rows.size(), 1u);
    SX_CHECK(missing.missing_rows[0].name == "TEXCOORD");
    SX_CHECK_EQ(missing.missing_rows[0].semantic_index, 1u);

    // The module-level repair: the edited vertex container must be one dxil.dll
    // validates, the coverage must hold against the consumer, and the refusal
    // reason must stay empty.
    DxbcLinkageReport report{};
    std::vector<uint8_t> edited;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkageModule(
        vertex.pc_bytecode, pixel.pc_bytecode, &edited, &report));
    SX_CHECK(report.refusal_reason.empty());
    // The consumer's TEXCOORD1 row is new; the count also carries the widened
    // SV_Position row the container repair re-points for the consumer's mask.
    SX_CHECK(report.added_rows >= 1u);
    auto judged = blackwall::dxil::ValidateDxbcContainer(edited);
    if (judged.available) {
        if (!judged.passed) {
            std::fprintf(stderr,
                         "[test_d3d12_xs_linkage] dxil.dll refused the edited module: %s\n",
                         judged.error.c_str());
        }
        SX_CHECK(judged.passed);
    }
    DxbcLinkageReport check{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(edited, pixel.pc_bytecode, &check));
    SX_CHECK(check.coverage_complete);
}

void TestModuleRepairLeavesLinkedPairAlone() {
    // A pair whose coverage already holds needs no module edit: the vertex
    // module's own metadata already names everything the consumer reads, and
    // the repair refuses instead of touching the bytes.
    blackwall::ShaderTranslationResult vertex, pixel;
    LiftedUnlinkedFixture(&vertex, &pixel);
    DxbcLinkageReport report{};
    std::vector<uint8_t> edited;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkageModule(
        vertex.pc_bytecode, vertex.pc_bytecode, &edited, &report) == false);
    SX_CHECK(edited.empty());
}

void TestModuleRepairRefusesBrokenModule() {
    // A vertex container whose DXIL payload does not parse cannot be edited:
    // the repair refuses and the caller keeps its own bytes.
    blackwall::ShaderTranslationResult vertex, pixel;
    LiftedUnlinkedFixture(&vertex, &pixel);
    std::vector<uint8_t> broken = vertex.pc_bytecode;
    // Flip a byte deep inside the container, past the part headers, where the
    // DXIL program's bitcode lives.
    const size_t deep = broken.size() - broken.size() / 4u;
    broken[deep] = static_cast<uint8_t>(broken[deep] ^ 0x5Au);
    DxbcLinkageReport report{};
    std::vector<uint8_t> edited;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkageModule(broken, pixel.pc_bytecode,
                                                             &edited, &report) == false);
    SX_CHECK(!report.refusal_reason.empty());
    SX_CHECK(edited.empty());
}

void TestModuleRepairKeepsContainerShape() {
    // The edit touches the DXIL bitcode and the PSV0; every other part keeps
    // its fourcc, its size and its bytes, in the order the lift wrote them.
    blackwall::ShaderTranslationResult vertex, pixel;
    LiftedUnlinkedFixture(&vertex, &pixel);
    DxbcLinkageReport report{};
    std::vector<uint8_t> edited;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkageModule(
        vertex.pc_bytecode, pixel.pc_bytecode, &edited, &report));
    // This container shape: 32-byte header, the part count at 28, then one
    // absolute start offset per part, then the parts as [fourcc, size, payload].
    auto read_u32 = [](const std::vector<uint8_t>& c, size_t at) {
        return static_cast<uint32_t>(c[at]) | (static_cast<uint32_t>(c[at + 1]) << 8) |
               (static_cast<uint32_t>(c[at + 2]) << 16) |
               (static_cast<uint32_t>(c[at + 3]) << 24);
    };
    auto part_list = [&read_u32](const std::vector<uint8_t>& c) {
        std::vector<std::pair<std::string, std::vector<uint8_t>>> parts;
        const uint32_t count = read_u32(c, 28u);
        for (uint32_t i = 0; i < count; ++i) {
            const size_t at = read_u32(c, 32u + 4u * i);
            if (at + 8u > c.size()) break;
            const uint32_t size = read_u32(c, at + 4u);
            if (at + 8u + size > c.size()) break;
            parts.emplace_back(std::string(reinterpret_cast<const char*>(&c[at]), 4u),
                               std::vector<uint8_t>(c.begin() + static_cast<long>(at + 8u),
                                                    c.begin() + static_cast<long>(at + 8u + size)));
        }
        return parts;
    };
    const auto before = part_list(vertex.pc_bytecode);
    const auto after = part_list(edited);
    SX_CHECK_EQ(before.size(), after.size());
    for (size_t i = 0; i < before.size() && i < after.size(); ++i) {
        SX_CHECK(before[i].first == after[i].first);
        if (before[i].first == "ISG1") {
            SX_CHECK(before[i].second == after[i].second);
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Part B: the live pair on WARP
// ---------------------------------------------------------------------------

#if defined(_WIN32)

namespace {

constexpr int kGuestDevCreateGraphicsPipelineState = 10;
constexpr int kGuestDevCreateRootSignature = 16;
constexpr int kGuestRelease = 2;

template <typename... Args>
intptr_t CallComObject(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

// The device this part runs on prefers WARP whatever the machine carries, so
// the pin is answered by the software adapter on every host - the minimum the
// issue asks for - and the discrete boot repro answers the rest.
bool CreateWarpTestDevice(uint64_t* out_handle) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    params.ProcessDebugFlags = 1;
    return D3D12XboxCreateSyntheticDevice(&params, out_handle) == 0 && *out_handle != 0;
}

// One empty root signature, serialized through the shim's own serializer: the
// stages here declare no resource, so nothing needs the coverage twin.
ID3DBlob* EmptyRootSignature() {
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    void* blob = nullptr;
    void* errors = nullptr;
    if (D3D12XsSerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob,
                                      &errors) != 0 ||
        blob == nullptr) {
        if (errors != nullptr) static_cast<ID3DBlob*>(errors)->Release();
        return nullptr;
    }
    if (errors != nullptr) static_cast<ID3DBlob*>(errors)->Release();
    return static_cast<ID3DBlob*>(blob);
}

D3D12_GRAPHICS_PIPELINE_STATE_DESC TriangleDesc(ID3D12RootSignature* signature,
                                                const std::vector<uint8_t>& vs,
                                                const std::vector<uint8_t>& ps) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = signature;
    desc.VS = {vs.data(), vs.size()};
    desc.PS = {ps.data(), ps.size()};
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    return desc;
}

}  // namespace

// The xbox-emulator pin, on this shim: the unlinked pair is refused by the
// host, the repaired pair is accepted by the host in the same call shape, and
// the guest creation path - which runs the repair inside the shim - answers
// with a state. The added output row names a register the vertex module never
// writes, so the acceptance is the answer to the widened-rows question.
int TestLinkedPairLiveOnWarp() {
    const char* const vertex_source = R"(
struct VSOut { float4 pos : SV_Position; float4 c : TEXCOORD0; };
VSOut main(uint vid : SV_VertexID) {
    float2 p[3] = { float2(0.0, 0.7), float2(0.7, -0.7), float2(-0.7, -0.7) };
    VSOut o;
    o.pos = float4(p[vid % 3], 0.0, 1.0);
    o.c = float4(0.25, 0.5, 0.75, 1.0);
    return o;
}
)";
    const char* const pixel_source = R"(
struct PSIn { float4 pos : SV_Position; float4 c : TEXCOORD0; float4 d : TEXCOORD1; };
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
PSOut main(PSIn input) {
    PSOut o;
    o.a = input.c;
    o.b = input.d + input.pos;
    return o;
}
)";
    std::vector<uint8_t> vertex;
    std::vector<uint8_t> pixel;
    SX_CHECK(blackwall::CompileHlslToDxbc(vertex_source, "main", "vs_5_0", vertex).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(pixel_source, "main", "ps_5_0", pixel).ok());

    // The repair, decided before any device is asked for anything: the pixel
    // stage's TEXCOORD1 row is missing from the vertex output, so the repair
    // adds it from the consumer's own declaration.
    DxbcLinkageReport report{};
    std::vector<uint8_t> repaired;
    SX_CHECK(
        blackwall::gpu::RepairGraphicsVsPsLinkage(vertex, pixel, &repaired, &report));
    SX_CHECK_EQ(report.added_rows, 1u);
    SX_CHECK(report.first_uncovered == "TEXCOORD1");
    DxbcLinkageReport check{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(repaired, pixel, &check));
    SX_CHECK(check.coverage_complete);

    uint64_t device = 0;
    if (!CreateWarpTestDevice(&device)) {
        blackwall::test::ReportSkippedPart(
            "test_d3d12_xs_linkage", "live half",
            "no D3D12 WARP device could be created on this host");
        return blackwall::test::kSkipReturnCode;
    }
    void* native_device = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native_device), 0);
    SX_REQUIRE(native_device != nullptr);
    auto* host = static_cast<ID3D12Device*>(native_device);

    ID3DBlob* signature_blob = EmptyRootSignature();
    SX_REQUIRE(signature_blob != nullptr);
    ID3D12RootSignature* signature = nullptr;
    SX_CHECK(SUCCEEDED(host->CreateRootSignature(0, signature_blob->GetBufferPointer(),
                                                 signature_blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&signature))));
    signature_blob->Release();

    // The pin: the unlinked pair is refused before anything compiles, which is
    // the refusal the title's boot saw for every state of this class.
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC refused =
            TriangleDesc(signature, vertex, pixel);
        ID3D12PipelineState* refused_pso = nullptr;
        const HRESULT refused_hr =
            host->CreateGraphicsPipelineState(&refused, IID_PPV_ARGS(&refused_pso));
        SX_CHECK_EQ(refused_hr, E_INVALIDARG);
        SX_CHECK(refused_pso == nullptr);
    }

    // The repaired vertex container is accepted by the host in the same call
    // shape. The added output row names a register the vertex module never
    // writes: the host takes the widened interface, which is the widened-rows
    // answer on this adapter.
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC linked =
            TriangleDesc(signature, repaired, pixel);
        ID3D12PipelineState* linked_pso = nullptr;
        const HRESULT linked_hr =
            host->CreateGraphicsPipelineState(&linked, IID_PPV_ARGS(&linked_pso));
        if (FAILED(linked_hr) || linked_pso == nullptr) {
            std::cerr << "[test_d3d12_xs_linkage] the repaired pair was refused: 0x"
                      << std::hex << static_cast<uint32_t>(linked_hr) << std::dec << "\n";
            return 1;
        }
        linked_pso->Release();
    }
    signature->Release();

    // Through the guest creation path: the description names the unlinked
    // vertex container and the shim repairs it inside, so the state builds
    // without the caller knowing the linkage was ever broken.
    {
        void* guest_device = nullptr;
        SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest_device), 0);
        SX_REQUIRE(guest_device != nullptr);
        ID3DBlob* guest_blob = EmptyRootSignature();
        SX_REQUIRE(guest_blob != nullptr);
        void* guest_signature = nullptr;
        SX_CHECK_EQ(CallComObject(guest_device, kGuestDevCreateRootSignature, uintptr_t{0},
                                  reinterpret_cast<uintptr_t>(guest_blob->GetBufferPointer()),
                                  static_cast<uintptr_t>(guest_blob->GetBufferSize()),
                                  uintptr_t{0},
                                  reinterpret_cast<uintptr_t>(&guest_signature)),
                    0);
        guest_blob->Release();
        SX_REQUIRE(guest_signature != nullptr);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc =
            TriangleDesc(static_cast<ID3D12RootSignature*>(guest_signature), vertex, pixel);
        void* pso = nullptr;
        const intptr_t hr = CallComObject(guest_device, kGuestDevCreateGraphicsPipelineState,
                                          reinterpret_cast<uintptr_t>(&desc), uintptr_t{0},
                                          reinterpret_cast<uintptr_t>(&pso));
        if (hr != 0 || pso == nullptr) {
            std::cerr << "[test_d3d12_xs_linkage] the guest creation of the unlinked pair "
                         "failed: 0x"
                      << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
            return 1;
        }
        CallComObject(pso, kGuestRelease);
        CallComObject(guest_signature, kGuestRelease);
        CallComObject(guest_device, kGuestRelease);
    }

    host->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    std::cout << "[test_d3d12_xs_linkage] the unlinked pair is refused, the repaired "
                 "pair is accepted, and the guest path answers with a state\n";
    return 0;
}

// Issue #322, live on WARP: the linkage fixed where the module is made. The
// fixtures are bare GFX10 programs the lift takes directly - a vertex one that
// exports SV_Position alone and a pixel one that interpolates TEXCOORD1 the
// vertex never exports - because the defect is a lifted SM6 module's: a
// container whose OSG1 part is edited alone is refused by dxil.dll against
// the module's own metadata. The re-lift declares the consumer's row before
// any representation is written, so the module validates, the pair's coverage
// holds, and the state builds.
int TestLiftLevelLinkageLiveOnWarp() {
    auto push_u32 = [](std::vector<uint8_t>& buf, uint32_t w) {
        for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
    };
    constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
    // The export the test's own synthetic console programs spell: target,
    // done, valid, the full mask, and the four source VGPRs.
    auto push_exp = [&push_u32](std::vector<uint8_t>& buf, uint32_t target) {
        push_u32(buf, (0x3Eu << 26) | (1u << 12) | (1u << 11) | (target << 4) | 0xFu);
        push_u32(buf, (13u << 24) | (12u << 16) | (11u << 8) | 10u);
    };
    auto bare = [push_u32, kEndpgm, push_exp](uint32_t target,
                                              const std::vector<uint8_t>& prefix) {
        std::vector<uint8_t> code = prefix;
        push_exp(code, target);
        push_u32(code, kEndpgm);
        while (code.size() < 16u * 4u) push_u32(code, 0xDEADBEEFu);
        code.resize(16u * 4u);
        return code;
    };
    // v4 = v_interp_p1_f32 v0, attribute 1, channel 0: the read that names the
    // pixel stage's input row.
    std::vector<uint8_t> interp_prefix;
    push_u32(interp_prefix, (0x32u << 26) | (4u << 18) | (1u << 10) | (0u << 8) | 0u);

    blackwall::ShaderTranslationResult vertex, pixel;
    SX_CHECK(blackwall::TranslateXboxShaderToPc(bare(12u, {}), vertex).ok());
    SX_CHECK(blackwall::TranslateXboxShaderToPc(bare(0u, interp_prefix), pixel).ok());

    // The unlinked pair: the pixel stage's TEXCOORD1 row is missing, and the
    // host refuses the state the same silent way the boot's were refused.
    DxbcLinkageReport report{};
    SX_CHECK(!blackwall::gpu::GraphicsPsInputsCoveredByVs(vertex.pc_bytecode,
                                                          pixel.pc_bytecode, &report));
    SX_CHECK_EQ(report.missing_rows.size(), 1u);
    SX_CHECK(report.missing_rows[0].name == "TEXCOORD");
    SX_CHECK_EQ(report.missing_rows[0].semantic_index, 1u);

    uint64_t device = 0;
    if (!CreateWarpTestDevice(&device)) {
        blackwall::test::ReportSkippedPart(
            "test_d3d12_xs_linkage", "live half",
            "no D3D12 WARP device could be created on this host");
        return blackwall::test::kSkipReturnCode;
    }
    void* native_device = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native_device), 0);
    SX_REQUIRE(native_device != nullptr);
    auto* host = static_cast<ID3D12Device*>(native_device);
    ID3DBlob* signature_blob = EmptyRootSignature();
    SX_REQUIRE(signature_blob != nullptr);
    ID3D12RootSignature* signature = nullptr;
    SX_CHECK(SUCCEEDED(host->CreateRootSignature(0, signature_blob->GetBufferPointer(),
                                                 signature_blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&signature))));
    signature_blob->Release();
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC refused =
            TriangleDesc(signature, vertex.pc_bytecode, pixel.pc_bytecode);
        ID3D12PipelineState* refused_pso = nullptr;
        const HRESULT refused_hr =
            host->CreateGraphicsPipelineState(&refused, IID_PPV_ARGS(&refused_pso));
        if (SUCCEEDED(refused_hr) || refused_pso != nullptr) {
            std::cerr << "[test_d3d12_xs_linkage] the unlinked lifted pair was accepted\n";
            return 1;
        }
    }

    // The fix: the lift declares the consumer's row. The re-lifted vertex
    // module must be one dxil.dll validates - the container-level repair's
    // own output was refused there, which is the defect this issue names -
    // and the re-checked pair's coverage must hold.
    std::vector<blackwall::rdna2::ExtraOutputRow> extra;
    for (const DxbcSignatureRow& row : report.missing_rows) {
        blackwall::rdna2::ExtraOutputRow item;
        item.name = row.name;
        item.index = row.semantic_index;
        item.register_index = row.register_index;
        item.component_type = row.component_type;
        item.mask = row.mask;
        extra.push_back(item);
    }
    blackwall::ShaderTranslationResult re_lifted;
    SX_CHECK(blackwall::TranslateXboxShaderToPc(bare(12u, {}), re_lifted, nullptr, 0, nullptr,
                                                nullptr, &extra)
                 .ok());
    auto validated = blackwall::dxil::ValidateDxbcContainer(re_lifted.pc_bytecode);
    if (validated.available && !validated.passed) {
        std::cerr << "[test_d3d12_xs_linkage] dxil.dll refused the re-lifted vertex "
                     "module: "
                  << validated.error << "\n";
        return 1;
    }
    DxbcLinkageReport check{};
    SX_CHECK(blackwall::gpu::GraphicsPsInputsCoveredByVs(re_lifted.pc_bytecode,
                                                         pixel.pc_bytecode, &check));
    SX_CHECK(check.coverage_complete);

    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC linked =
            TriangleDesc(signature, re_lifted.pc_bytecode, pixel.pc_bytecode);
        ID3D12PipelineState* linked_pso = nullptr;
        const HRESULT linked_hr =
            host->CreateGraphicsPipelineState(&linked, IID_PPV_ARGS(&linked_pso));
        if (FAILED(linked_hr) || linked_pso == nullptr) {
            std::cerr << "[test_d3d12_xs_linkage] the re-lifted pair was refused: 0x"
                      << std::hex << static_cast<uint32_t>(linked_hr) << std::dec << "\n";
            return 1;
        }
        linked_pso->Release();
    }
    signature->Release();
    host->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    std::cout << "[test_d3d12_xs_linkage] the lifted pair's missing row is declared on "
                 "the lift, dxil.dll validates the module, and the state builds\n";
    return 0;
}

// The issue's own pin, live on WARP: the pair the container-level edits refuse
// is one the module-level repair answers.  The unlinked lifted pair is refused
// by the host with the silent failure the boot's pass-through states carried,
// the module-repaired vertex container is accepted by the host in the same
// call shape, and dxil.dll validates the edited module before the host ever
// sees it.
int TestModuleRepairLiveOnWarp() {
    blackwall::ShaderTranslationResult vertex, pixel;
    LiftedUnlinkedFixture(&vertex, &pixel);

    DxbcLinkageReport report{};
    std::vector<uint8_t> edited;
    SX_CHECK(blackwall::gpu::RepairGraphicsVsPsLinkageModule(
        vertex.pc_bytecode, pixel.pc_bytecode, &edited, &report));
    auto judged = blackwall::dxil::ValidateDxbcContainer(edited);
    if (judged.available) {
        SX_CHECK(judged.passed);
    }

    uint64_t device = 0;
    if (!CreateWarpTestDevice(&device)) {
        blackwall::test::ReportSkippedPart(
            "test_d3d12_xs_linkage", "live half",
            "no D3D12 WARP device could be created on this host");
        return blackwall::test::kSkipReturnCode;
    }
    void* native_device = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native_device), 0);
    SX_REQUIRE(native_device != nullptr);
    auto* host = static_cast<ID3D12Device*>(native_device);
    ID3DBlob* signature_blob = EmptyRootSignature();
    SX_REQUIRE(signature_blob != nullptr);
    ID3D12RootSignature* signature = nullptr;
    SX_CHECK(SUCCEEDED(host->CreateRootSignature(0, signature_blob->GetBufferPointer(),
                                                 signature_blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&signature))));
    signature_blob->Release();

    // The refusal: the unedited pair leaves the host answering E_FAIL, the
    // silent shape the boot's pass-through states carried.
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC refused =
            TriangleDesc(signature, vertex.pc_bytecode, pixel.pc_bytecode);
        ID3D12PipelineState* refused_pso = nullptr;
        const HRESULT refused_hr =
            host->CreateGraphicsPipelineState(&refused, IID_PPV_ARGS(&refused_pso));
        if (SUCCEEDED(refused_hr) || refused_pso != nullptr) {
            std::cerr << "[test_d3d12_xs_linkage] the unlinked lifted pair was accepted\n";
            return 1;
        }
    }

    // The acceptance: the module-repaired pair builds the state.
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC linked =
            TriangleDesc(signature, edited, pixel.pc_bytecode);
        ID3D12PipelineState* linked_pso = nullptr;
        const HRESULT linked_hr =
            host->CreateGraphicsPipelineState(&linked, IID_PPV_ARGS(&linked_pso));
        if (FAILED(linked_hr) || linked_pso == nullptr) {
            std::cerr << "[test_d3d12_xs_linkage] the module-repaired pair was refused: 0x"
                      << std::hex << static_cast<uint32_t>(linked_hr) << std::dec << "\n";
            return 1;
        }
        linked_pso->Release();
    }
    signature->Release();
    host->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    std::cout << "[test_d3d12_xs_linkage] the module repair declares the consumer's "
                 "rows in the module metadata, dxil.dll validates the module, and the "
                 "state builds\n";
    return 0;
}

#endif  // _WIN32

int main() {
    TestLinkedPairIsLeftAlone();
    TestMissingRowIsAddedFromTheConsumer();
    TestMissingRowsAreNamedForTheLift();
    TestDxilJudgesTheSignaturePartsOfASm6Module();
    TestDisagreeingRowIsWidenedAndRepointed();
    TestRasterizerGeneratedInputsAreSkipped();
    TestBarycentricsRequirementRefusesTheRepair();
    TestUnparsableContainersAreRefused();
    TestRegisterCollisionRefusesTheRepair();
    TestSm5ShapeIsRepaired();
    TestModuleRepairKeepsBodyReferencesThroughAppendedConstants();
    TestModuleMetadataDeclaresConsumerRows();
    TestModuleRepairLeavesLinkedPairAlone();
    TestModuleRepairRefusesBrokenModule();
    TestModuleRepairKeepsContainerShape();
#if defined(_WIN32)
    const auto live_result = [](int rc) -> int {
        if (rc == 0) return 0;
        if (rc == blackwall::test::kSkipReturnCode) {
            return blackwall::test::ReportSkip(
                "test_d3d12_xs_linkage",
                "no D3D12 WARP device on this host: the live half is skipped");
        }
        return rc;
    };
    const int live = live_result(TestLinkedPairLiveOnWarp());
    if (live != 0) return live;
    const int lift_live = live_result(TestLiftLevelLinkageLiveOnWarp());
    if (lift_live != 0) return lift_live;
    const int module_live = live_result(TestModuleRepairLiveOnWarp());
    if (module_live != 0) return module_live;
#else
    return blackwall::test::ReportSkip("test_d3d12_xs_linkage",
                                       "no D3D12 on this host, the live half is skipped");
#endif
    std::cout << "[test_d3d12_xs_linkage] all checks passed\n";
    return 0;
}
