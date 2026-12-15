// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #347: table-driven structural validators for DXIL bitcode/metadata
// tables and the DXBC plus pipeline-cache record blocks, ahead of dxil.dll.
//
// Every fixture here is synthetic: modules are built with BitcodeModule, DXBC
// containers with BuildDxbcContainer and BuildPsv0Part, and cache record blocks
// with the row grammar shader_ir.cpp decodes.  No validator binary and no
// device is behind any check, so the suite runs wherever the library builds.
//
// What is checked:
//  * a well-formed emitted module passes the bitcode/metadata validator and
//    the same module wrapped as a compute DXBC container passes the container
//    validator;
//  * malformed function signatures, type references, entry-point element
//    tuples, resource bindings and type-annotation rows each fire their own
//    rule;
//  * bitcode framing faults (magic, word alignment, truncation) fire framing
//    rules;
//  * DXBC container faults (header, part bounds, overlap, duplicates, missing
//    PSV0 or RDAT, stage mismatch, PSV0 info size) each fire their rule;
//  * pipeline-cache stage metadata rows (header, binding kinds, descriptor
//    sizes, duplicate bindings, kind rows, digest placement, embedded root
//    signature, trailing bytes) each fire their rule;
//  * pipeline-cache input-signature blobs (header, count words, names, formats,
//    size word) each fire their rule.

#include "sx_check.h"

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/structural_validators.h"

namespace {

using blackwall::dxil::BitcodeModule;
using blackwall::dxil::Md;
using blackwall::dxil::PsvInfo;
using blackwall::dxil::Ty;
using blackwall::dxil::V;
using blackwall::gpu::StructuralFinding;
using blackwall::gpu::StructuralReport;

bool HasFinding(const StructuralReport& report, const char* rule) {
    for (const StructuralFinding& finding : report.findings) {
        if (finding.rule == rule) return true;
    }
    return false;
}

void RequireClean(const StructuralReport& report, const char* label) {
    if (report.ok()) return;
    std::fprintf(stderr, "[test_i347] '%s' expected clean, got:\n", label);
    for (const StructuralFinding& finding : report.findings) {
        std::fprintf(stderr, "  %s: %s\n", finding.rule.c_str(), finding.detail.c_str());
    }
    std::exit(1);
}

void RequireRule(const StructuralReport& report, const char* rule, const char* label) {
    if (HasFinding(report, rule)) return;
    std::fprintf(stderr, "[test_i347] '%s' expected rule %s, got:\n", label, rule);
    if (report.findings.empty()) std::fprintf(stderr, "  (clean)\n");
    for (const StructuralFinding& finding : report.findings) {
        std::fprintf(stderr, "  %s: %s\n", finding.rule.c_str(), finding.detail.c_str());
    }
    std::exit(1);
}

// ---------------------------------------------------------------------------
// DXIL fixtures

struct TestModule {
    BitcodeModule mod;
    Ty void_t;
    Ty i32_t;
    Ty i8_t;
    Ty f32_t;
    V main_fn;

    TestModule() {
        void_t = mod.Void();
        i32_t = mod.Int(32);
        i8_t = mod.Int(8);
        f32_t = mod.Float();
        const Ty fn_ty = mod.FuncTy(void_t, {});
        main_fn = mod.Function("main", fn_ty, std::nullopt, true);
        const size_t block = mod.NewBlock();
        mod.Terminate(block, blackwall::dxil::Term::Ret());
    }

    Md I32(uint32_t v) { return mod.MdValue(mod.I32(v)); }
    Md I8(uint8_t v) { return mod.MdValue(mod.I8(v)); }

    void AddVersions() {
        mod.NamedMd("dx.version", {mod.MdNode({I32(1), I32(0)})});
        mod.NamedMd("dx.valver", {mod.MdNode({I32(1), I32(8)})});
        mod.NamedMd("dx.shaderModel", {mod.MdNode({mod.MdStr("cs"), I32(6), I32(0)})});
    }

    // One dx.entryPoints entry with no signatures, no resources and no
    // properties: the minimum the validator accepts beside the shader model.
    void AddEntry() {
        const Md entry = mod.MdNode({mod.MdValue(main_fn), mod.MdStr("main"), std::nullopt,
                                     std::nullopt, std::nullopt});
        mod.NamedMd("dx.entryPoints", {entry});
    }

    void AddEntryWith(const std::optional<Md>& sigs, const std::optional<Md>& res,
                      const std::optional<Md>& props) {
        const Md entry =
            mod.MdNode({mod.MdValue(main_fn), mod.MdStr("main"), sigs, res, props});
        mod.NamedMd("dx.entryPoints", {entry});
    }
};

// The one valid resource table record shape the tests mutate: SRV class 0,
// raw buffer kind 11, register 0, range 4, space 0.
Md ResourceVar(TestModule& t) {
    const Ty struct_ty = t.mod.NamedStruct("struct.ByteAddressBuffer", {t.i32_t});
    return t.mod.MdValue(t.mod.Undef(t.mod.Ptr(struct_ty)));
}

Md ValidSrvRecord(TestModule& t) {
    const Md tags = t.mod.MdNode({t.I32(0), t.I32(4)});
    return t.mod.MdNode({t.I32(0), ResourceVar(t), t.mod.MdStr(""), t.I32(0), t.I32(0),
                         t.I32(4), t.I32(11), t.I32(0), tags});
}

Md ResourceTableWith(TestModule& t, const Md& record) {
    const Md list = t.mod.MdNode({record});
    return t.mod.MdNode({list, std::nullopt, std::nullopt, std::nullopt});
}

void TestValidModule() {
    TestModule t;
    t.AddVersions();
    const Md res = ResourceTableWith(t, ValidSrvRecord(t));
    t.mod.NamedMd("dx.resources", {res});
    const Md props =
        t.mod.MdNode({t.I32(4), t.mod.MdNode({t.I32(64), t.I32(1), t.I32(1)})});
    t.AddEntryWith(std::nullopt, res, props);

    const Ty payload_ty = t.mod.NamedStruct("struct.Payload", {t.i32_t, t.i32_t});
    const Md empty = t.mod.MdNode({});
    const Md m0 = t.mod.MdNode(
        {t.I32(6), t.mod.MdStr("field0"), t.I32(3), t.I32(0), t.I32(7), t.I32(9)});
    const Md m1 = t.mod.MdNode(
        {t.I32(6), t.mod.MdStr("field1"), t.I32(3), t.I32(4), t.I32(7), t.I32(9)});
    const Md annot = t.mod.MdNode({t.I32(8), m0, m1});
    const Md type_table =
        t.mod.MdNode({t.I32(0), t.mod.MdValue(t.mod.Undef(payload_ty)), annot});
    const Md param = t.mod.MdNode({t.I32(1), empty, empty});
    const Md func_table =
        t.mod.MdNode({t.I32(1), t.mod.MdValue(t.main_fn), t.mod.MdNode({param})});
    t.mod.NamedMd("dx.typeAnnotations", {type_table, func_table});

    const std::vector<uint8_t> bitcode = t.mod.Write();
    const StructuralReport report = blackwall::gpu::ValidateDxilModuleStructure(bitcode);
    RequireClean(report, "valid emitted module");
}

void TestBitcodeFraming() {
    TestModule t;
    t.AddVersions();
    t.AddEntry();
    const std::vector<uint8_t> bitcode = t.mod.Write();
    RequireClean(blackwall::gpu::ValidateDxilModuleStructure(bitcode), "framing baseline");

    std::vector<uint8_t> bad_magic = bitcode;
    bad_magic[0] = 'X';
    RequireRule(blackwall::gpu::ValidateDxilModuleStructure(bad_magic), "dxil.bitcode.magic",
                "bad magic");

    std::vector<uint8_t> not_words = bitcode;
    not_words.push_back(0);
    RequireRule(blackwall::gpu::ValidateDxilModuleStructure(not_words), "dxil.bitcode.size",
                "odd byte length");

    RequireRule(blackwall::gpu::ValidateDxilModuleStructure({}), "dxil.bitcode.size",
                "empty bitstream");

    std::vector<uint8_t> truncated = bitcode;
    truncated.resize(truncated.size() - 8u);
    const StructuralReport trunc_report =
        blackwall::gpu::ValidateDxilModuleStructure(truncated);
    SX_REQUIRE(HasFinding(trunc_report, "dxil.block.length") ||
               HasFinding(trunc_report, "dxil.bitcode.overread") ||
               HasFinding(trunc_report, "dxil.block.unbalanced"));
}

void TestTypeTableFaults() {
    // An integer width outside the bit-width table.  The public writer cannot
    // name a type id past its own table, so the row shape is the reachable
    // case here.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        (void)t.mod.Int(48);
        const StructuralReport report =
            blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write());
        RequireRule(report, "dxil.type.integer_width", "integer width 48");
    }
    // A function declaration whose type id names no FUNCTION record.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        (void)t.mod.Function("bad_decl", t.i32_t, std::nullopt, false);
        const StructuralReport report =
            blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write());
        RequireRule(report, "dxil.function.type", "function declared with an integer type");
    }
    // A malformed type name record with no operand at all is not reachable
    // through the writer, so the table rule is exercised by the integer width
    // and the function type above; the count word follows the table here.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        RequireClean(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                     "type table baseline");
    }
}

void TestEntryPointFaults() {
    // No dx.entryPoints table at all.
    {
        TestModule t;
        t.AddVersions();
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.entry_points.missing", "missing entry points");
    }
    // No dx.shaderModel table.
    {
        TestModule t;
        t.mod.NamedMd("dx.version", {t.mod.MdNode({t.I32(1), t.I32(0)})});
        t.AddEntry();
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.shader_model.missing", "missing shader model");
    }
    // Unknown shader-model stage tag.
    {
        TestModule t;
        t.mod.NamedMd("dx.shaderModel", {t.mod.MdNode({t.mod.MdStr("fs"), t.I32(6), t.I32(0)})});
        t.AddEntry();
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.shader_model", "unknown shader-model tag");
    }
    // Entry function operand names no declared function value.
    {
        TestModule t;
        t.AddVersions();
        const Md entry = t.mod.MdNode({t.I32(7), t.mod.MdStr("main"), std::nullopt,
                                       std::nullopt, std::nullopt});
        t.mod.NamedMd("dx.entryPoints", {entry});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.entry_points.function", "entry function is an integer");
    }
    // Signature element tuple with four operands instead of eleven.
    {
        TestModule t;
        t.AddVersions();
        const Md elem = t.mod.MdNode({t.I32(0), t.mod.MdStr("POSITION"), t.I8(9), t.I8(3)});
        const Md list = t.mod.MdNode({elem});
        const Md sigs = t.mod.MdNode({list, std::nullopt, std::nullopt});
        t.AddEntryWith(sigs, std::nullopt, std::nullopt);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.signature.element_operands", "short signature element");
    }
    // Signature element with a component type outside the table.
    {
        TestModule t;
        t.AddVersions();
        const Md idx = t.mod.MdNode({t.I32(0)});
        const Md usage = t.mod.MdNode({t.I32(3), t.I32(0xF)});
        const Md elem = t.mod.MdNode({t.I32(0), t.mod.MdStr("POSITION"), t.I8(12), t.I8(3), idx,
                                      t.I8(0), t.I32(1), t.I8(4), t.I32(0), t.I8(0), usage});
        const Md sigs = t.mod.MdNode({t.mod.MdNode({elem}), std::nullopt, std::nullopt});
        t.AddEntryWith(sigs, std::nullopt, std::nullopt);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.signature.component_type", "component type 12");
    }
    // Signature element with an empty index list.
    {
        TestModule t;
        t.AddVersions();
        const Md elem = t.mod.MdNode({t.I32(0), t.mod.MdStr("POSITION"), t.I8(9), t.I8(3),
                                      t.mod.MdNode({}), t.I8(0), t.I32(1), t.I8(4), t.I32(0),
                                      t.I8(0), std::nullopt});
        const Md sigs = t.mod.MdNode({t.mod.MdNode({elem}), std::nullopt, std::nullopt});
        t.AddEntryWith(sigs, std::nullopt, std::nullopt);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.signature.indices", "empty semantic index list");
    }
    // Unknown property tag and odd property pair count.
    {
        TestModule t;
        t.AddVersions();
        const Md props = t.mod.MdNode({t.I32(99), t.I32(0)});
        t.AddEntryWith(std::nullopt, std::nullopt, props);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.properties.tag", "unknown property tag");
    }
    {
        TestModule t;
        t.AddVersions();
        const Md props = t.mod.MdNode({t.I32(0)});
        t.AddEntryWith(std::nullopt, std::nullopt, props);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.properties.pairs", "odd property rows");
    }
}

void TestResourceTableFaults() {
    // CBV kind inside the SRV class list.
    {
        TestModule t;
        t.AddVersions();
        const Md tags = t.mod.MdNode({t.I32(0), t.I32(4)});
        const Md record = t.mod.MdNode({t.I32(0), ResourceVar(t), t.mod.MdStr(""), t.I32(0),
                                        t.I32(0), t.I32(1), t.I32(13), t.I32(0), tags});
        const Md res = ResourceTableWith(t, record);
        t.mod.NamedMd("dx.resources", {res});
        t.AddEntryWith(std::nullopt, res, std::nullopt);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.kind", "CBuffer kind in SRV class");
    }
    // Range of zero registers.
    {
        TestModule t;
        t.AddVersions();
        const Md tags = t.mod.MdNode({t.I32(0), t.I32(4)});
        const Md record = t.mod.MdNode({t.I32(0), ResourceVar(t), t.mod.MdStr(""), t.I32(0),
                                        t.I32(0), t.I32(0), t.I32(11), t.I32(0), tags});
        const Md res = ResourceTableWith(t, record);
        t.mod.NamedMd("dx.resources", {res});
        t.AddEntryWith(std::nullopt, res, std::nullopt);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.range", "zero register range");
    }
    // Lower bound plus range wraps past the 32-bit register maximum.
    {
        TestModule t;
        t.AddVersions();
        const Md tags = t.mod.MdNode({t.I32(0), t.I32(4)});
        const Md record = t.mod.MdNode({t.I32(0), ResourceVar(t), t.mod.MdStr(""),
                                        t.I32(0), t.I32(0xFFFFFFFFu), t.I32(2), t.I32(11),
                                        t.I32(0), tags});
        const Md res = ResourceTableWith(t, record);
        t.mod.NamedMd("dx.resources", {res});
        t.AddEntryWith(std::nullopt, res, std::nullopt);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.range", "wrapping register range");
    }
    // Record id that does not match its list index.
    {
        TestModule t;
        t.AddVersions();
        const Md tags = t.mod.MdNode({t.I32(0), t.I32(4)});
        const Md record = t.mod.MdNode({t.I32(4), ResourceVar(t), t.mod.MdStr(""), t.I32(0),
                                        t.I32(0), t.I32(1), t.I32(11), t.I32(0), tags});
        const Md res = ResourceTableWith(t, record);
        t.mod.NamedMd("dx.resources", {res});
        t.AddEntryWith(std::nullopt, res, std::nullopt);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.record_id", "record id off by four");
    }
}

void TestTypeAnnotationFaults() {
    // Type table pair naming an integer value instead of a struct.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        const Md annot = t.mod.MdNode({t.I32(4)});
        const Md type_table = t.mod.MdNode({t.I32(0), t.I32(5), annot});
        const Md empty = t.mod.MdNode({});
        const Md func_table =
            t.mod.MdNode({t.I32(1), t.mod.MdValue(t.main_fn),
                          t.mod.MdNode({t.mod.MdNode({t.I32(1), empty, empty})})});
        t.mod.NamedMd("dx.typeAnnotations", {type_table, func_table});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.type_annotations.struct_type", "non-struct type annotation pair");
    }
    // Member offsets descending inside one struct annotation.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        const Ty payload_ty = t.mod.NamedStruct("struct.Payload", {t.i32_t, t.i32_t});
        const Md m0 = t.mod.MdNode(
            {t.I32(6), t.mod.MdStr("field0"), t.I32(3), t.I32(4), t.I32(7), t.I32(9)});
        const Md m1 = t.mod.MdNode(
            {t.I32(6), t.mod.MdStr("field1"), t.I32(3), t.I32(0), t.I32(7), t.I32(9)});
        const Md annot = t.mod.MdNode({t.I32(8), m0, m1});
        const Md type_table =
            t.mod.MdNode({t.I32(0), t.mod.MdValue(t.mod.Undef(payload_ty)), annot});
        const Md empty = t.mod.MdNode({});
        const Md func_table =
            t.mod.MdNode({t.I32(1), t.mod.MdValue(t.main_fn),
                          t.mod.MdNode({t.mod.MdNode({t.I32(1), empty, empty})})});
        t.mod.NamedMd("dx.typeAnnotations", {type_table, func_table});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.type_annotations.member_offset", "descending member offsets");
    }
    // A member record outside the stated struct size.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        const Ty payload_ty = t.mod.NamedStruct("struct.Payload", {t.i32_t});
        const Md m0 = t.mod.MdNode(
            {t.I32(6), t.mod.MdStr("field0"), t.I32(3), t.I32(8), t.I32(7), t.I32(9)});
        const Md annot = t.mod.MdNode({t.I32(4), m0});
        const Md type_table =
            t.mod.MdNode({t.I32(0), t.mod.MdValue(t.mod.Undef(payload_ty)), annot});
        const Md empty = t.mod.MdNode({});
        const Md func_table =
            t.mod.MdNode({t.I32(1), t.mod.MdValue(t.main_fn),
                          t.mod.MdNode({t.mod.MdNode({t.I32(1), empty, empty})})});
        t.mod.NamedMd("dx.typeAnnotations", {type_table, func_table});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.type_annotations.member_offset", "member past struct size");
    }
    // Parameter annotation record carrying an unknown tag.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        const Md empty = t.mod.MdNode({});
        const Md param = t.mod.MdNode({t.I32(7), empty, empty});
        const Md func_table =
            t.mod.MdNode({t.I32(1), t.mod.MdValue(t.main_fn), t.mod.MdNode({param})});
        t.mod.NamedMd("dx.typeAnnotations", {t.mod.MdNode({t.I32(0)}), func_table});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.type_annotations.parameter", "unknown parameter annotation tag");
    }
}

// ---------------------------------------------------------------------------
// DXBC container fixtures

uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void PutU32(std::vector<uint8_t>& v, size_t at, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        v[at + static_cast<size_t>(i)] = static_cast<uint8_t>((value >> (8 * i)) & 0xFFu);
    }
}

size_t FindPartOffset(const std::vector<uint8_t>& container, const char* fourcc) {
    if (container.size() < 32u) return SIZE_MAX;
    const uint32_t count = ReadLe32(container.data() + 28);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t table_at = 32u + static_cast<size_t>(i) * 4u;
        if (table_at + 4u > container.size()) break;
        const uint32_t off = ReadLe32(container.data() + table_at);
        if (static_cast<size_t>(off) + 8u <= container.size() &&
            std::memcmp(container.data() + off, fourcc, 4) == 0) {
            return off;
        }
    }
    return SIZE_MAX;
}

std::vector<uint8_t> DxilPartFor(uint16_t program_type, uint8_t sm_minor = 0) {
    TestModule t;
    t.AddVersions();
    t.AddEntry();
    return blackwall::dxil::WrapDxilProgram(program_type, 6, sm_minor, 0x100u,
                                           t.mod.Write());
}

std::vector<uint8_t> Psv0For(uint8_t stage) {
    PsvInfo psv;
    psv.stage = stage;
    psv.entry_name = "main";
    return blackwall::dxil::BuildPsv0Part(psv);
}

std::vector<uint8_t> ValidComputeContainer() {
    return blackwall::dxil::BuildDxbcContainer(
        {{"DXIL", DxilPartFor(5)}, {"PSV0", Psv0For(5)}});
}

void TestDxbcContainer() {
    const std::vector<uint8_t> container = ValidComputeContainer();
    RequireClean(blackwall::gpu::ValidateDxbcContainerStructure(container),
                 "valid compute container");
}

// A real lifted module, not a hand-assembled one: the pixel program exports the
// null target and ends, the lifter emits its DXBC container, and both
// validators read the bytes the lifter actually produced.
void TestLiftedModuleStructure() {
    constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
    std::vector<uint8_t> code;
    for (uint32_t w : {((0x3Eu << 26) | (1u << 12) | (1u << 11) | (8u << 4) | 0xFu),
                       ((13u << 24) | (12u << 16) | (11u << 8) | 10u), kEndpgm}) {
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
    }
    while (code.size() < 64u) {
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((0xDEADBEEFu >> (8 * i)) & 0xFFu));
    }
    blackwall::rdna2::NativeProgram program{};
    program.stage = blackwall::rdna2::HwStage::Ps;
    program.threads = {64u, 1u, 1u};
    program.wave64 = true;
    program.vgprs = 16;
    program.sgprs = 32;
    program.code = code;
    std::vector<uint8_t> lifted;
    SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(program, lifted).ok());
    RequireClean(blackwall::gpu::ValidateDxbcContainerStructure(lifted),
                 "lifted DXBC container");
    const size_t off = FindPartOffset(lifted, "DXIL");
    SX_REQUIRE(off != SIZE_MAX);
    const uint32_t size = ReadLe32(lifted.data() + off + 4u);
    const uint8_t* payload = lifted.data() + off + 8u;
    SX_REQUIRE(size >= 24u);
    const uint32_t bc_size = ReadLe32(payload + 20u);
    SX_REQUIRE(24u + static_cast<size_t>(bc_size) <= size);
    const std::vector<uint8_t> bitcode(payload + 24u, payload + 24u + bc_size);
    RequireClean(blackwall::gpu::ValidateDxilModuleStructure(bitcode),
                 "lifted module bitcode");
}

void TestDxbcContainerFaults() {
    const std::vector<uint8_t> valid = ValidComputeContainer();

    {
        std::vector<uint8_t> c = valid;
        c[0] = 'X';
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c), "dxbc.header.magic",
                    "bad DXBC magic");
    }
    {
        const std::vector<uint8_t> c(valid.begin(), valid.begin() + 16);
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c), "dxbc.header.size",
                    "short container");
    }
    {
        std::vector<uint8_t> c = valid;
        PutU32(c, 24, static_cast<uint32_t>(c.size() - 1u));
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c), "dxbc.header.total",
                    "length word off by one");
    }
    {
        std::vector<uint8_t> c = valid;
        PutU32(c, 28, 300);
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c),
                    "dxbc.header.part_count", "part count past the ceiling");
    }
    {
        std::vector<uint8_t> c = valid;
        PutU32(c, 32, 0xFFFFFFF0u);
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c), "dxbc.part.bounds",
                    "part offset past the container");
    }
    {
        std::vector<uint8_t> c = valid;
        const size_t off = FindPartOffset(c, "DXIL");
        SX_REQUIRE(off != SIZE_MAX);
        PutU32(c, off + 4u, 0xFFFFFFF0u);
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c), "dxbc.part.bounds",
                    "part payload past the container");
    }
    {
        std::vector<uint8_t> c = valid;
        const size_t first = FindPartOffset(c, "DXIL");
        const size_t second = FindPartOffset(c, "PSV0");
        SX_REQUIRE(first != SIZE_MAX && second != SIZE_MAX);
        // Point both table entries at the first part.
        for (uint32_t i = 0; i < 2u; ++i) PutU32(c, 32u + i * 4u, static_cast<uint32_t>(first));
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c), "dxbc.part.overlap",
                    "two table entries on one part");
    }
    {
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", DxilPartFor(5)}, {"PSV0", Psv0For(5)}, {"PSV0", Psv0For(5)}});
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c),
                    "dxbc.part.duplicate", "two PSV0 parts");
    }
    {
        const std::vector<uint8_t> c =
            blackwall::dxil::BuildDxbcContainer({{"DXIL", DxilPartFor(5)}});
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c),
                    "dxbc.part.psv0_required", "DXIL without PSV0");
    }
    {
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", DxilPartFor(6)}, {"PSV0", Psv0For(5)}});
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c),
                    "dxbc.part.rdat_required", "library without RDAT");
    }
    {
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", DxilPartFor(1)}, {"PSV0", Psv0For(5)}});
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c),
                    "dxbc.psv0.stage_mismatch", "vertex program with a compute PSV0");
    }
    {
        const std::vector<uint8_t> tiny = {0x10u, 0, 0, 0, 0, 0, 0, 0};
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", DxilPartFor(5)}, {"PSV0", tiny}});
        RequireRule(blackwall::gpu::ValidateDxbcContainerStructure(c),
                    "dxbc.psv0.info_size", "PSV0 info size 16");
    }
}

// ---------------------------------------------------------------------------
// Pipeline-cache record fixtures

void AppendCacheEntry(std::vector<uint8_t>& block, std::vector<uint32_t> words) {
    words.resize(8, 0);
    const size_t at = block.size();
    block.resize(at + 32u, 0);
    for (size_t i = 0; i < 8u; ++i) PutU32(block, at + i * 4u, words[i]);
}

std::vector<uint8_t> CacheBlockStart() {
    std::vector<uint8_t> block(16u, 0);
    PutU32(block, 0, 2u);
    return block;
}

std::vector<uint8_t> CacheBlockFinish(std::vector<uint8_t> block) {
    PutU32(block, 4, static_cast<uint32_t>(block.size() - 12u));
    return block;
}

std::vector<uint32_t> CacheDigest() { return {0x43u, 0, 0, 0}; }

std::vector<uint32_t> CacheBinding(uint32_t kind, uint32_t reg, uint32_t descriptor_size) {
    return {0x41u, kind, 0u, reg, 0u, descriptor_size, 0u, 0u};
}

std::vector<uint32_t> CacheKindRow(uint32_t resource_kind, uint32_t reg) {
    return {0x42u, 0u, resource_kind << 16, reg, 1u, 0u, 0u, 0u};
}

void TestCacheStageMetadata() {
    // Header and digest only.
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        RequireClean(blackwall::gpu::ValidatePipelineCacheStageMetadataStructure(
                         block.data(), block.size()),
                     "header and digest");
    }
    // One CBV binding named by its kind row.
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheBinding(0x0302u, 5u, 4u));
        AppendCacheEntry(block, CacheKindRow(13u, 5u));
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        RequireClean(blackwall::gpu::ValidatePipelineCacheStageMetadataStructure(
                         block.data(), block.size()),
                     "cbv binding and kind row");
    }
    // A sampler and a CBV sharing one register, the i316 row class: the kind
    // row names the CBV, the sampler keeps its binding-row kind word.
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheBinding(0x0401u, 5u, 0u));
        AppendCacheEntry(block, CacheBinding(0x0302u, 5u, 4u));
        AppendCacheEntry(block, CacheKindRow(13u, 5u));
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        RequireClean(blackwall::gpu::ValidatePipelineCacheStageMetadataStructure(
                         block.data(), block.size()),
                     "shared sampler and cbv register");
    }
    // A kind row naming a sampler no binding declares is skipped, not refused.
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheBinding(0x0300u, 2u, 4u));
        AppendCacheEntry(block, CacheKindRow(14u, 9u));
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        RequireClean(blackwall::gpu::ValidatePipelineCacheStageMetadataStructure(
                         block.data(), block.size()),
                     "unmatched sampler kind row");
    }
    // An embedded DXBC root signature behind the digest.
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheDigest());
        const std::vector<uint8_t> signature = ValidComputeContainer();
        block.insert(block.end(), signature.begin(), signature.end());
        while ((block.size() % 16u) != 0u) block.push_back(0u);
        block = CacheBlockFinish(std::move(block));
        RequireClean(blackwall::gpu::ValidatePipelineCacheStageMetadataStructure(
                         block.data(), block.size()),
                     "embedded root signature");
    }
}

void TestCacheStageMetadataFaults() {
    using blackwall::gpu::ValidatePipelineCacheStageMetadataStructure;
    RequireRule(ValidatePipelineCacheStageMetadataStructure(nullptr, 0), "cache.meta.shape",
                "null metadata");
    {
        std::vector<uint8_t> block(32u, 0);
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.shape", "metadata shorter than header and digest");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        PutU32(block, 0, 3u);
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.header_tag", "header tag 3");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        PutU32(block, 4, 0u);
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.header_size", "header size word zero");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheBinding(0x0302u, 5u, 4u));
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.digest_missing", "binding without digest");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheBinding(0x0302u, 5u, 4u));
        block.resize(block.size() + 16u, 0);
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.entry_alignment", "entry cut short before 32 bytes");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, {0x44u, 0, 0, 0});
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.entry_tag", "unknown entry tag 0x44");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheBinding(0x0999u, 1u, 4u));
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.binding_kind", "unknown binding kind word");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheBinding(0x0302u, 1u, 6u));
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.descriptor_size", "descriptor size 6 dwords");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheBinding(0x0302u, 5u, 4u));
        AppendCacheEntry(block, CacheBinding(0x0302u, 5u, 4u));
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.duplicate_binding", "one register and class twice");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheBinding(0x0302u, 5u, 4u));
        AppendCacheEntry(block, CacheKindRow(13u, 9u));
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.kind_row", "kind row names no declared binding");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheBinding(0x0300u, 2u, 4u));
        AppendCacheEntry(block, CacheKindRow(99u, 2u));
        AppendCacheEntry(block, CacheDigest());
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.kind_type", "resource kind 99 in a kind row");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheDigest());
        block.resize(80u, 0);
        block[79] = 0xAAu;
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.trailing_bytes", "nonzero bytes past the digest");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheDigest());
        block.resize(block.size() + 32u, 0);
        const size_t trailer = block.size() - 32u;
        std::memcpy(block.data() + trailer, "DXBC", 4);
        PutU32(block, trailer + 24u, 0xFFFFFFF0u);
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.signature_bounds", "embedded signature past the block");
    }
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheDigest());
        block.resize(block.size() + 32u, 0);
        const size_t trailer = block.size() - 32u;
        std::memcpy(block.data() + trailer, "DXBC", 4);
        PutU32(block, trailer + 24u, 28u);
        block = CacheBlockFinish(std::move(block));
        const StructuralReport report =
            ValidatePipelineCacheStageMetadataStructure(block.data(), block.size());
        RequireRule(report, "cache.meta.signature_bounds",
                    "embedded signature shorter than its header");
    }
}

std::vector<uint8_t> InputSignatureBlob(const std::vector<std::string>& names,
                                        size_t trailing_pad = 0) {
    std::vector<uint8_t> blob(80u, 0);
    PutU32(blob, 0x4Cu, static_cast<uint32_t>(names.size()));
    uint32_t format = 1u;
    for (const std::string& name : names) {
        const uint32_t name_len = static_cast<uint32_t>(name.size()) + 1u;
        const size_t at = blob.size();
        blob.resize(at + 4u, 0);
        PutU32(blob, at, name_len);
        for (char c : name) blob.push_back(static_cast<uint8_t>(c));
        blob.push_back(0u);
        const size_t tail = blob.size();
        blob.resize(tail + 24u, 0);
        PutU32(blob, tail + 4u, format);
        ++format;
    }
    PutU32(blob, 0x38u, static_cast<uint32_t>(blob.size()) - 76u);
    for (size_t i = 0; i < trailing_pad; ++i) blob.push_back(0u);
    return blob;
}

void TestCacheInputSignature() {
    using blackwall::gpu::ValidatePipelineCacheInputSignatureStructure;
    {
        const std::vector<uint8_t> blob = InputSignatureBlob({"POSITION", "COLOR"});
        RequireClean(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                     "two-element input signature");
    }
    {
        const std::vector<uint8_t> blob = InputSignatureBlob({"POSITION", "COLOR"}, 1u);
        RequireClean(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                     "input signature with one pad byte");
    }
}

void TestCacheInputSignatureFaults() {
    using blackwall::gpu::ValidatePipelineCacheInputSignatureStructure;
    RequireRule(ValidatePipelineCacheInputSignatureStructure(nullptr, 0),
                "cache.input.header_size", "null signature blob");
    {
        const std::vector<uint8_t> blob(79u, 0);
        RequireRule(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                    "cache.input.header_size", "79-byte signature blob");
    }
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        PutU32(blob, 0x4Cu, 0xFFFFFFFFu);
        RequireRule(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                    "cache.input.count", "wrapping element count");
    }
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        PutU32(blob, 0x4Cu, 10u);
        RequireRule(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                    "cache.input.count_bounds", "element list past the blob");
    }
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        PutU32(blob, 0x38u, 0x7Fu);
        RequireRule(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                    "cache.input.size_word", "size word nothing walks to");
    }
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        PutU32(blob, 0x50u, 0u);
        RequireRule(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                    "cache.input.name_length", "zero name length");
    }
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        PutU32(blob, 0x50u, 65u);
        RequireRule(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                    "cache.input.name_length", "name length 65");
    }
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        PutU32(blob, 0x50u, 1u);
        blob[0x54u] = 0u;
        RequireRule(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                    "cache.input.name_empty", "name of a single NUL");
    }
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        const size_t tail = 0x50u + 4u + 9u;
        PutU32(blob, tail + 4u, 0u);
        RequireRule(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                    "cache.input.format", "format word zero");
    }
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        const size_t tail = 0x50u + 4u + 9u;
        PutU32(blob, tail + 4u, 200u);
        RequireRule(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                    "cache.input.format", "format word past the table");
    }
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        blob.resize(0x50u + 4u + 9u + 10u, 0u);
        RequireRule(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                    "cache.input.name_bounds", "element tail past the blob");
    }
}

}  // namespace

int main() {
    TestValidModule();
    TestBitcodeFraming();
    TestTypeTableFaults();
    TestEntryPointFaults();
    TestResourceTableFaults();
    TestTypeAnnotationFaults();
    std::puts("[test_i347_structural_validators] DXIL bitcode and metadata checks passed");
    TestDxbcContainer();
    TestLiftedModuleStructure();
    TestDxbcContainerFaults();
    std::puts("[test_i347_structural_validators] DXBC container checks passed");
    TestCacheStageMetadata();
    TestCacheStageMetadataFaults();
    TestCacheInputSignature();
    TestCacheInputSignatureFaults();
    std::puts("[test_i347_structural_validators] pipeline-cache record checks passed");
    return 0;
}
