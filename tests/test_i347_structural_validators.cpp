// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #347: table-driven structural validators for DXIL bitcode/metadata
// tables and the DXBC plus pipeline-cache record blocks.  Issue #622 now calls
// these validators ahead of the driver pipeline compile; this suite stays the
// rule-by-rule unit coverage of the library itself.
//
// Every fixture here is synthetic: modules are built with BitcodeModule or a
// raw bitstream writer in this file (for abbreviated records, BLOCKINFO and
// framing faults), DXBC containers with BuildDxbcContainer and BuildPsv0Part,
// the amplification container with the lifter, and cache record blocks with
// the row grammar shader_ir.cpp decodes.  No validator binary and no device is
// behind any check, so the suite runs wherever the library builds.
//
// What is checked:
//  * a well-formed emitted module, an abbreviated module with a multi-SETBID
//    BLOCKINFO, and a lifted pixel module pass the bitcode/metadata validator;
//    the lifted pixel and amplification containers pass the container one;
//  * every rule ID the validators emit has a fixture that fires it: type,
//    constant, metadata, signature, entry-point, property, resource and
//    type-annotation tables, bitcode framing and abbreviation records, DXIL
//    program headers, DXBC parts and PSV0, and the pipeline-cache metadata and
//    input-signature record blocks;
//  * the pipeline-cache metadata suite includes all of its header, binding,
//    kind, digest, embedded root-signature and trailing-byte cases.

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

void RequireAbsent(const StructuralReport& report, const char* rule, const char* label) {
    if (!HasFinding(report, rule)) return;
    std::fprintf(stderr, "[test_i347] '%s' did not expect rule %s\n", label, rule);
    std::exit(1);
}

// ---------------------------------------------------------------------------
// Raw bitstream fixture writer.
//
// The public BitcodeModule writer emits only unabbreviated records, so the
// abbreviation and framing rules are exercised with streams built here: the
// bit packing, block framing, abbreviation definitions and abbreviated record
// bodies follow the layout the walker reads.

struct RawAbbrevOp {
    enum class Kind : uint8_t { Literal, Fixed, Vbr, Blob, ArrayFixed, ArrayVbr };
    Kind kind = Kind::Literal;
    uint64_t value = 0;
    uint32_t width = 0;

    static RawAbbrevOp Literal(uint64_t v) {
        RawAbbrevOp op;
        op.kind = Kind::Literal;
        op.value = v;
        return op;
    }
    static RawAbbrevOp Fixed(uint32_t w) {
        RawAbbrevOp op;
        op.kind = Kind::Fixed;
        op.width = w;
        return op;
    }
    static RawAbbrevOp Vbr(uint32_t w) {
        RawAbbrevOp op;
        op.kind = Kind::Vbr;
        op.width = w;
        return op;
    }
    static RawAbbrevOp Blob() {
        RawAbbrevOp op;
        op.kind = Kind::Blob;
        return op;
    }
    static RawAbbrevOp ArrayFixed(uint32_t w) {
        RawAbbrevOp op;
        op.kind = Kind::ArrayFixed;
        op.width = w;
        return op;
    }
    static RawAbbrevOp ArrayVbr(uint32_t w) {
        RawAbbrevOp op;
        op.kind = Kind::ArrayVbr;
        op.width = w;
        return op;
    }
};

class RawBitWriter {
public:
    using Op = RawAbbrevOp;

    RawBitWriter() {
        static constexpr uint8_t kMagic[4] = {'B', 'C', 0xC0, 0xDE};
        for (uint8_t b : kMagic) Emit(b, 8);
    }

    void Enter(uint32_t id, uint32_t width) {
        Emit(1, Width());
        Vbr(id, 8);
        Vbr(width, 4);
        Align();
        const size_t length_index = words_.size();
        words_.push_back(0);
        blocks_.push_back({width, length_index, length_index + 1u});
        block_lengths_.push_back(length_index);
    }

    void Exit() {
        Emit(0, Width());
        Align();
        const Block block = blocks_.back();
        blocks_.pop_back();
        words_[block.length_index] = static_cast<uint32_t>(words_.size() - block.body_index);
    }

    void Record(uint64_t code, const std::vector<uint64_t>& ops) {
        Emit(3, Width());
        Vbr(code, 6);
        Vbr(ops.size(), 6);
        for (uint64_t op : ops) Vbr(op, 6);
    }

    // A record header stating an operand count; the caller then writes only
    // as many operands as it wants (for the operand-count bound).
    void RecordHeader(uint64_t code, uint64_t operand_count) {
        Emit(3, Width());
        Vbr(code, 6);
        Vbr(operand_count, 6);
    }

    void Operand(uint64_t value) { Vbr(value, 6); }

    void DefineAbbrev(const std::vector<Op>& ops) {
        Emit(2, Width());
        Vbr(ops.size(), 5);
        for (const Op& op : ops) {
            switch (op.kind) {
                case Op::Kind::Literal:
                    Emit(1, 1);
                    Vbr(op.value, 8);
                    break;
                case Op::Kind::Fixed:
                    Emit(0, 1);
                    Emit(1, 3);
                    Vbr(op.width, 5);
                    break;
                case Op::Kind::Vbr:
                    Emit(0, 1);
                    Emit(2, 3);
                    Vbr(op.width, 5);
                    break;
                case Op::Kind::Blob:
                    Emit(0, 1);
                    Emit(5, 3);
                    break;
                case Op::Kind::ArrayFixed:
                    Emit(0, 1);
                    Emit(3, 3);
                    Emit(1, 3);
                    Vbr(op.width, 5);
                    break;
                case Op::Kind::ArrayVbr:
                    Emit(0, 1);
                    Emit(3, 3);
                    Emit(2, 3);
                    Vbr(op.width, 5);
                    break;
            }
        }
    }

    // Encodes a record under an abbreviation already defined in the current
    // block.  values holds, per op in order, the fixed or VBR field, or for
    // an array the count followed by its elements.  A Blob takes its length
    // only: the fixture using it ends in the rejection path before the bytes
    // would be read.
    void AbbrevRecord(uint64_t abbrev_id, const std::vector<Op>& def,
                      const std::vector<uint64_t>& values) {
        Emit(abbrev_id, Width());
        size_t at = 0;
        for (const Op& op : def) {
            switch (op.kind) {
                case Op::Kind::Literal:
                    break;
                case Op::Kind::Fixed:
                    Emit(values[at++], op.width);
                    break;
                case Op::Kind::Vbr:
                    Vbr(values[at++], op.width);
                    break;
                case Op::Kind::Blob:
                    Vbr(values[at++], 6);
                    break;
                case Op::Kind::ArrayFixed:
                case Op::Kind::ArrayVbr: {
                    const uint64_t n = values[at++];
                    Vbr(n, 6);
                    for (uint64_t k = 0; k < n && at < values.size(); ++k) {
                        if (op.kind == Op::Kind::ArrayFixed) {
                            Emit(values[at++], op.width);
                        } else {
                            Vbr(values[at++], op.width);
                        }
                    }
                    break;
                }
            }
        }
    }

    // Overwrites the length word of the n-th block opened (0 is the first)
    // so a fixture can state a length its content does not match.
    void PatchBlockLength(size_t n, uint32_t length) {
        words_[block_lengths_[n]] = length;
    }

    std::vector<uint8_t> Finish() {
        Align();
        std::vector<uint8_t> out;
        out.reserve(words_.size() * 4u);
        for (uint32_t word : words_) {
            out.push_back(static_cast<uint8_t>(word & 0xFFu));
            out.push_back(static_cast<uint8_t>((word >> 8) & 0xFFu));
            out.push_back(static_cast<uint8_t>((word >> 16) & 0xFFu));
            out.push_back(static_cast<uint8_t>((word >> 24) & 0xFFu));
        }
        return out;
    }

private:
    struct Block {
        uint32_t width = 2;
        size_t length_index = 0;
        size_t body_index = 0;
    };

    uint32_t Width() const { return blocks_.empty() ? 2u : blocks_.back().width; }

    void Emit(uint64_t value, uint32_t bits) {
        cur_ |= value << bit_count_;
        bit_count_ += bits;
        while (bit_count_ >= 32u) {
            words_.push_back(static_cast<uint32_t>(cur_ & 0xFFFFFFFFULL));
            cur_ >>= 32;
            bit_count_ -= 32u;
        }
    }

    void Vbr(uint64_t value, uint32_t width) {
        const uint64_t hi = 1ULL << (width - 1u);
        while (value >= hi) {
            Emit((value & (hi - 1ULL)) | hi, width);
            value >>= (width - 1u);
        }
        Emit(value, width);
    }

    void Align() {
        if (bit_count_ > 0u) {
            words_.push_back(static_cast<uint32_t>(cur_ & 0xFFFFFFFFULL));
            cur_ = 0;
            bit_count_ = 0;
        }
    }

    std::vector<uint32_t> words_;
    std::vector<Block> blocks_;
    std::vector<size_t> block_lengths_;
    uint64_t cur_ = 0;
    uint32_t bit_count_ = 0;
};

template <typename Body>
std::vector<uint8_t> RawModuleStream(Body body) {
    RawBitWriter w;
    w.Enter(8, 3);
    body(w);
    w.Exit();
    return w.Finish();
}

// A TYPE block carrying one VOID type, so a metadata record's type and value
// ids are read against a one-entry table.
void RawOneVoidType(RawBitWriter& w) {
    w.Enter(17, 4);
    w.Record(1, {1});
    w.Record(2, {});
    w.Exit();
}

std::vector<uint64_t> RawStringFields(const char* s) {
    std::vector<uint64_t> v;
    v.push_back(static_cast<uint64_t>(std::strlen(s)));
    for (const char* p = s; *p != '\0'; ++p) v.push_back(static_cast<unsigned char>(*p));
    return v;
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

// ---------------------------------------------------------------------------
// Abbreviated bitcode, raw framing faults, and the rule negatives

// A complete module written the way an LLVM-style bitcode writer emits one:
// a multi-SETBID BLOCKINFO declaring abbreviations per block, a block whose
// own abbreviation is appended after the inherited ones, and every record in
// the MODULE, TYPE, CONSTANTS and METADATA blocks in abbreviated form.
std::vector<uint8_t> AbbreviatedModuleStream() {
    using Op = RawBitWriter::Op;
    RawBitWriter w;
    const std::vector<Op> mod_version = {Op::Literal(1), Op::Fixed(6)};
    const std::vector<Op> mod_function = {Op::Literal(8), Op::Fixed(6), Op::Fixed(6),
                                          Op::Fixed(6)};
    const std::vector<Op> type_numentry = {Op::Literal(1), Op::Fixed(6)};
    const std::vector<Op> type_void = {Op::Literal(2)};
    const std::vector<Op> type_integer = {Op::Literal(7), Op::Fixed(6)};
    const std::vector<Op> type_function = {Op::Literal(21), Op::Fixed(6), Op::Fixed(6)};
    const std::vector<Op> constants_set_type = {Op::Literal(1), Op::Fixed(6)};
    const std::vector<Op> constants_integer = {Op::Literal(4), Op::Vbr(6)};
    const std::vector<Op> md_string = {Op::Literal(1), Op::ArrayFixed(8)};
    const std::vector<Op> md_node = {Op::Literal(3), Op::ArrayVbr(6)};
    const std::vector<Op> md_named = {Op::Literal(10), Op::ArrayVbr(6)};
    const std::vector<Op> md_value = {Op::Literal(2), Op::Fixed(6), Op::Vbr(6)};
    const std::vector<Op> md_name = {Op::Literal(4), Op::ArrayFixed(8)};

    w.Enter(0, 3);
    w.Record(1, {8});  // SETBID MODULE
    w.DefineAbbrev(mod_version);
    w.DefineAbbrev(mod_function);
    w.Record(1, {17});  // SETBID TYPE
    w.DefineAbbrev(type_numentry);
    w.DefineAbbrev(type_void);
    w.DefineAbbrev(type_integer);
    w.DefineAbbrev(type_function);
    w.Record(1, {11});  // SETBID CONSTANTS
    w.DefineAbbrev(constants_set_type);
    w.DefineAbbrev(constants_integer);
    w.Record(1, {15});  // SETBID METADATA
    w.DefineAbbrev(md_string);
    w.DefineAbbrev(md_node);
    w.DefineAbbrev(md_named);
    w.DefineAbbrev(md_value);
    w.DefineAbbrev(md_name);
    w.Exit();

    w.Enter(8, 3);
    w.AbbrevRecord(4, mod_version, {1});
    w.AbbrevRecord(5, mod_function, {2, 0, 1});

    w.Enter(17, 4);
    const std::vector<Op> type_float = {Op::Literal(3)};
    w.DefineAbbrev(type_float);  // appended after the four inherited: id 8
    w.AbbrevRecord(4, type_numentry, {4});
    w.AbbrevRecord(5, type_void, {});
    w.AbbrevRecord(6, type_integer, {32});
    w.AbbrevRecord(7, type_function, {0, 1});
    w.AbbrevRecord(8, type_float, {});
    w.Exit();

    w.Enter(11, 4);
    w.AbbrevRecord(4, constants_set_type, {1});
    w.AbbrevRecord(5, constants_integer, {12});
    w.AbbrevRecord(5, constants_integer, {0});
    w.Exit();

    w.Enter(15, 4);
    w.AbbrevRecord(4, md_string, RawStringFields("cs"));
    w.AbbrevRecord(7, md_value, {1, 1});
    w.AbbrevRecord(7, md_value, {1, 2});
    w.AbbrevRecord(5, md_node, {3, 1, 2, 3});
    w.AbbrevRecord(8, md_name, RawStringFields("dx.shaderModel"));
    w.AbbrevRecord(6, md_named, {1, 3});
    w.AbbrevRecord(7, md_value, {2, 0});
    w.AbbrevRecord(4, md_string, RawStringFields("main"));
    w.AbbrevRecord(5, md_node, {5, 6, 7, 0, 0, 0});
    w.AbbrevRecord(8, md_name, RawStringFields("dx.entryPoints"));
    w.AbbrevRecord(6, md_named, {1, 7});
    w.Exit();

    w.Exit();
    return w.Finish();
}

void TestAbbreviatedBitcode() {
    using Op = RawBitWriter::Op;
    RequireClean(blackwall::gpu::ValidateDxilModuleStructure(AbbreviatedModuleStream()),
                 "abbreviated module with multi-SETBID BLOCKINFO");

    // Two SETBIDs with one abbreviation each: both lists start at id 4, and
    // the TYPE block's id 4 resolves to its own inherited abbreviation.
    {
        RawBitWriter w;
        w.Enter(0, 3);
        w.Record(1, {11});
        w.DefineAbbrev({Op::Literal(1), Op::Fixed(6)});
        w.Record(1, {17});
        w.DefineAbbrev({Op::Literal(2)});
        w.Exit();
        w.Enter(17, 4);
        w.AbbrevRecord(4, {Op::Literal(2)}, {});
        w.Exit();
        const StructuralReport report =
            blackwall::gpu::ValidateDxilModuleStructure(w.Finish());
        RequireAbsent(report, "dxil.abbrev.unknown", "multi-SETBID stream");
        RequireAbsent(report, "dxil.type.code", "multi-SETBID stream");
        RequireAbsent(report, "dxil.type.count", "multi-SETBID stream");
    }
    // An abbreviation id the block neither inherits nor defines.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.AbbrevRecord(4, {}, {});
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.abbrev.unknown", "undefined abbreviation id 4");
    }
    // A definition whose fixed operand states zero bits.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.DefineAbbrev({Op::Fixed(0)});
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.abbrev.definition", "zero-width fixed abbreviation operand");
    }
    // An abbreviation array past its bound.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            const std::vector<Op> def = {Op::Literal(3), Op::ArrayFixed(8)};
            w.DefineAbbrev(def);
            w.AbbrevRecord(4, def, {5000});
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.abbrev.array", "abbreviation array of 5000 elements");
    }
    // An abbreviation blob past its bound.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            const std::vector<Op> def = {Op::Literal(3), Op::Blob()};
            w.DefineAbbrev(def);
            w.AbbrevRecord(4, def, {70000});
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.abbrev.blob", "abbreviation blob of 70000 bytes");
    }
}

void TestRawFramingFaults() {
    // Unknown block id.
    {
        RawBitWriter w;
        w.Enter(99, 3);
        w.Exit();
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(w.Finish()),
                    "dxil.block.id", "unknown block id 99");
    }
    // Block width below the two-bit minimum.
    {
        RawBitWriter w;
        w.Enter(8, 1);
        w.Exit();
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(w.Finish()),
                    "dxil.block.width", "block width 1");
    }
    // Record stating more operands than the bound.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.RecordHeader(1, 5000);
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.record.operands", "record operand count 5000");
    }
    // Block length word naming more words than the body holds.
    {
        RawBitWriter w;
        w.Enter(8, 3);
        w.Record(1, {1});
        w.Record(1, {1});
        w.Exit();
        w.PatchBlockLength(0, 3);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(w.Finish()),
                    "dxil.block.length", "block length word too large");
    }
    // Block length word ending the frame before the record does.
    {
        RawBitWriter w;
        w.Enter(8, 3);
        w.Record(1, {1});
        w.Record(1, {1});
        w.Exit();
        w.PatchBlockLength(0, 1);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(w.Finish()),
                    "dxil.block.unbalanced", "frame ends inside a record");
    }
    // Record whose operands run past the end of the stream.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.RecordHeader(1, 60);
            w.Operand(1);
            w.Operand(2);
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.bitcode.overread", "record operands past the stream");
    }
}

void TestTypeAndConstantFaults() {
    // TYPE record code outside the table.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(17, 4);
            w.Record(99, {});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream), "dxil.type.code",
                    "type record code 99");
    }
    // INTEGER record with two operands instead of one.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(17, 4);
            w.Record(7, {32, 5});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream), "dxil.type.operands",
                    "integer type with two operands");
    }
    // Type count word disagreeing with the id-bearing records.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(17, 4);
            w.Record(1, {5});
            w.Record(2, {});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream), "dxil.type.count",
                    "type count word 5 with one type");
    }
    // A pointer type naming an undeclared pointee.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(17, 4);
            w.Record(1, {2});
            w.Record(2, {});
            w.Record(8, {9, 0});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.type.reference", "pointer to undeclared type");
    }
    // A function declaration with fewer than three operands.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Record(8, {0, 0});
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.function.operands", "function record with two operands");
    }
    // A constant record ahead of every SETTYPE record.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(11, 4);
            w.Record(2, {});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.constant.type", "constant record before SETTYPE");
    }
    // SETTYPE naming an undeclared type.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(11, 4);
            w.Record(1, {7});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.constant.set_type", "SETTYPE naming type 7");
    }
    // Integer constant with no operand.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            RawOneVoidType(w);
            w.Enter(11, 4);
            w.Record(1, {0});
            w.Record(4, {});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.constant.operands", "integer constant with no operand");
    }
    // Constant record code outside the table.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            RawOneVoidType(w);
            w.Enter(11, 4);
            w.Record(1, {0});
            w.Record(99, {});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.constant.code", "constant record code 99");
    }
    // Aggregate constant naming a value outside the constant range.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            RawOneVoidType(w);
            w.Enter(11, 4);
            w.Record(1, {0});
            w.Record(7, {5});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.constant.aggregate", "aggregate naming value 5");
    }
}

void TestMetadataFaults() {
    // VALUE record without two operands.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(15, 3);
            w.Record(2, {0});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.metadata.value_operands", "VALUE record with one operand");
    }
    // VALUE record naming an undeclared type.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            RawOneVoidType(w);
            w.Enter(15, 3);
            w.Record(2, {1, 0});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.metadata.value_type", "VALUE record naming type 1");
    }
    // VALUE record naming a value past the module's values.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            RawOneVoidType(w);
            w.Enter(15, 3);
            w.Record(2, {0, 0});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.metadata.value_id", "VALUE record naming value 0 of none");
    }
    // NODE operand past the metadata records read so far.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(15, 3);
            w.Record(3, {5});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.metadata.node_reference", "NODE operand naming id 4 of none");
    }
    // Metadata name record with no name.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(15, 3);
            w.Record(4, {});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.metadata.name", "empty metadata name record");
    }
    // Named node record following no name record.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(15, 3);
            w.Record(10, {});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.metadata.named_node", "named node without a name record");
    }
    // Named metadata record naming a metadata id out of range.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(15, 3);
            w.Record(4, {120});
            w.Record(10, {5});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.metadata.named_node_reference",
                    "named metadata naming id 5 of one");
    }
    // Metadata kind record with no kind id.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(15, 3);
            w.Record(6, {});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.metadata.kind", "empty metadata kind record");
    }
    // Metadata record code outside the table.
    {
        const std::vector<uint8_t> stream = RawModuleStream([](RawBitWriter& w) {
            w.Enter(15, 3);
            w.Record(99, {});
            w.Exit();
        });
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(stream),
                    "dxil.metadata.code", "metadata record code 99");
    }
    // dx.version not a [1, minor] integer pair.
    {
        TestModule t;
        t.mod.NamedMd("dx.version", {t.mod.MdNode({t.I32(2), t.I32(0)})});
        t.mod.NamedMd("dx.shaderModel",
                      {t.mod.MdNode({t.mod.MdStr("cs"), t.I32(6), t.I32(0)})});
        t.AddEntry();
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.version", "dx.version major 2");
    }
}

// ---------------------------------------------------------------------------
// Signature, entry-point, property, resource and type-annotation negatives

struct SigFields {
    Md id;
    Md name;
    Md comp;
    Md kind;
    Md indices;
    Md interp;
    Md rows;
    Md cols;
    Md reg;
    Md col;
    Md usage;
};

Md ElementFrom(TestModule& t, const SigFields& f) {
    return t.mod.MdNode({f.id, f.name, f.comp, f.kind, f.indices, f.interp, f.rows, f.cols,
                         f.reg, f.col, f.usage});
}

void FillValidElement(TestModule& t, SigFields* out) {
    out->id = t.I32(0);
    out->name = t.mod.MdStr("POSITION");
    out->comp = t.I8(9);
    out->kind = t.I8(3);
    out->indices = t.mod.MdNode({t.I32(0)});
    out->interp = t.I8(0);
    out->rows = t.I32(1);
    out->cols = t.I8(4);
    out->reg = t.I32(0);
    out->col = t.I8(0);
    out->usage = t.mod.MdNode({t.I32(3), t.I32(0xF)});
}

void AddSignatureElement(TestModule& t, const Md& element) {
    const Md sigs = t.mod.MdNode({t.mod.MdNode({element}), std::nullopt, std::nullopt});
    t.AddEntryWith(sigs, std::nullopt, std::nullopt);
}

template <typename Mutate>
void RequireSignatureElementRule(const char* rule, const char* label, Mutate mutate) {
    TestModule t;
    t.AddVersions();
    SigFields f{};
    FillValidElement(t, &f);
    mutate(t, f);
    AddSignatureElement(t, ElementFrom(t, f));
    RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()), rule, label);
}

void TestSignatureEntryPropertyFaults() {
    RequireSignatureElementRule(
        "dxil.signature.element_id", "signature element id off its index",
        [](TestModule& t, SigFields& f) { f.id = t.I32(5); });
    RequireSignatureElementRule(
        "dxil.signature.element_name", "signature element without a semantic name",
        [](TestModule& t, SigFields& f) { f.name = t.I32(5); });
    RequireSignatureElementRule(
        "dxil.signature.semantic_kind", "signature element semantic kind 40",
        [](TestModule& t, SigFields& f) { f.kind = t.I8(40); });
    RequireSignatureElementRule(
        "dxil.signature.interpolation", "signature element interpolation 4",
        [](TestModule& t, SigFields& f) { f.interp = t.I8(4); });
    RequireSignatureElementRule(
        "dxil.signature.rows", "signature element with zero rows",
        [](TestModule& t, SigFields& f) { f.rows = t.I32(0); });
    RequireSignatureElementRule(
        "dxil.signature.columns", "signature element with five columns",
        [](TestModule& t, SigFields& f) { f.cols = t.I8(5); });
    RequireSignatureElementRule(
        "dxil.signature.register", "signature element register 40",
        [](TestModule& t, SigFields& f) { f.reg = t.I32(40); });
    RequireSignatureElementRule(
        "dxil.signature.column", "signature element column 9",
        [](TestModule& t, SigFields& f) { f.col = t.I8(9); });
    RequireSignatureElementRule(
        "dxil.signature.usage", "signature element usage tag 4",
        [](TestModule& t, SigFields& f) { f.usage = t.mod.MdNode({t.I32(4), t.I32(0)}); });
    // Signature list slot that names no node.
    {
        TestModule t;
        t.AddVersions();
        const Md sigs = t.mod.MdNode({t.I32(5), std::nullopt, std::nullopt});
        t.AddEntryWith(sigs, std::nullopt, std::nullopt);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.signature.list", "signature list slot is not a node");
    }
    // dx.entryPoints with no entries.
    {
        TestModule t;
        t.AddVersions();
        t.mod.NamedMd("dx.entryPoints", std::vector<Md>{});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.entry_points.empty", "entry point table with no entries");
    }
    // Entry name is not a string.
    {
        TestModule t;
        t.AddVersions();
        const Md entry = t.mod.MdNode({t.mod.MdValue(t.main_fn), t.I32(7), std::nullopt,
                                       std::nullopt, std::nullopt});
        t.mod.NamedMd("dx.entryPoints", {entry});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.entry_points.name", "entry name is an integer");
    }
    // Entry tuple with fewer than five operands.
    {
        TestModule t;
        t.AddVersions();
        const Md entry = t.mod.MdNode({t.mod.MdValue(t.main_fn), t.mod.MdStr("main"),
                                       std::nullopt});
        t.mod.NamedMd("dx.entryPoints", {entry});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.entry_points.operands", "entry tuple with three operands");
    }
    // Signature table that is not three lists.
    {
        TestModule t;
        t.AddVersions();
        const Md sigs = t.mod.MdNode({std::nullopt});
        const Md entry = t.mod.MdNode({t.mod.MdValue(t.main_fn), t.mod.MdStr("main"), sigs,
                                       std::nullopt, std::nullopt});
        t.mod.NamedMd("dx.entryPoints", {entry});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.entry_points.signatures", "signature table with one list");
    }
    // Entry properties that are not a node.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntryWith(std::nullopt, std::nullopt, t.I32(4));
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.properties.node", "entry properties are not a node");
    }
    // Property with no value.
    {
        TestModule t;
        t.AddVersions();
        const Md props = t.mod.MdNode({t.I32(0), std::nullopt});
        t.AddEntryWith(std::nullopt, std::nullopt, props);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.properties.value", "shader flags with no value");
    }
    // Property node with the wrong number of operands.
    {
        TestModule t;
        t.AddVersions();
        const Md props = t.mod.MdNode({t.I32(4), t.mod.MdNode({t.I32(64), t.I32(1)})});
        t.AddEntryWith(std::nullopt, std::nullopt, props);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.properties.node_arity", "thread group node with two operands");
    }
    // Negative shader flags.
    {
        TestModule t;
        t.AddVersions();
        const Md props = t.mod.MdNode({t.I32(0), t.I32(0xFFFFFFFFu)});
        t.AddEntryWith(std::nullopt, std::nullopt, props);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.properties.flags", "negative shader flags");
    }
}

void AddModuleResources(TestModule& t, const Md& table) {
    t.mod.NamedMd("dx.resources", {table});
    t.AddEntry();
}

void TestResourceFaults() {
    // Resource table with no class slots.
    {
        TestModule t;
        t.AddVersions();
        AddModuleResources(t, t.mod.MdNode({}));
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.table", "resource table with no class slots");
    }
    // Class slot that names no node.
    {
        TestModule t;
        t.AddVersions();
        AddModuleResources(t,
                           t.mod.MdNode({t.I32(5), std::nullopt, std::nullopt, std::nullopt}));
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.class", "class slot is not a node");
    }
    // Resource record with fewer than seven rows.
    {
        TestModule t;
        t.AddVersions();
        const Md record = t.mod.MdNode({t.I32(0), ResourceVar(t), t.mod.MdStr("")});
        AddModuleResources(t, ResourceTableWith(t, record));
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.record_operands", "resource record with three rows");
    }
    // Resource variable that is not a value record.
    {
        TestModule t;
        t.AddVersions();
        const Md record =
            t.mod.MdNode({t.I32(0), t.mod.MdStr("not a value"), t.mod.MdStr(""), t.I32(0),
                          t.I32(0), t.I32(1), t.I32(11)});
        AddModuleResources(t, ResourceTableWith(t, record));
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.record_var", "resource variable is a string");
    }
    // Resource name that is not a string.
    {
        TestModule t;
        t.AddVersions();
        const Md record = t.mod.MdNode({t.I32(0), ResourceVar(t), t.I32(0), t.I32(0),
                                        t.I32(0), t.I32(1), t.I32(11)});
        AddModuleResources(t, ResourceTableWith(t, record));
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.record_name", "resource name is an integer");
    }
    // Register space past its ceiling.
    {
        TestModule t;
        t.AddVersions();
        const Md record = t.mod.MdNode({t.I32(0), ResourceVar(t), t.mod.MdStr(""),
                                        t.I32(0x10000000), t.I32(0), t.I32(1), t.I32(11)});
        AddModuleResources(t, ResourceTableWith(t, record));
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.register_space", "register space 0x10000000");
    }
    // Negative lower bound.
    {
        TestModule t;
        t.AddVersions();
        const Md record = t.mod.MdNode({t.I32(0), ResourceVar(t), t.mod.MdStr(""), t.I32(0),
                                        t.I32(0xFFFFFFFFu), t.I32(1), t.I32(11)});
        AddModuleResources(t, ResourceTableWith(t, record));
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.lower_bound", "negative lower bound");
    }
    // Resource shape that is not an integer.
    {
        TestModule t;
        t.AddVersions();
        const Md record = t.mod.MdNode({t.I32(0), ResourceVar(t), t.mod.MdStr(""), t.I32(0),
                                        t.I32(0), t.I32(1), t.mod.MdStr("not a shape")});
        AddModuleResources(t, ResourceTableWith(t, record));
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.shape", "resource shape is a string");
    }
    // CBV record stating a size of zero.
    {
        TestModule t;
        t.AddVersions();
        const Md record = t.mod.MdNode({t.I32(0), ResourceVar(t), t.mod.MdStr(""), t.I32(0),
                                        t.I32(0), t.I32(1), t.I32(0)});
        const Md cbv_list = t.mod.MdNode({record});
        const Md table =
            t.mod.MdNode({std::nullopt, std::nullopt, cbv_list, std::nullopt});
        AddModuleResources(t, table);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.cbv_size", "constant buffer of size zero");
    }
    // Sampler record stating a kind other than zero.
    {
        TestModule t;
        t.AddVersions();
        const Md record = t.mod.MdNode({t.I32(0), ResourceVar(t), t.mod.MdStr(""), t.I32(0),
                                        t.I32(0), t.I32(1), t.I32(1)});
        const Md sampler_list = t.mod.MdNode({record});
        const Md table =
            t.mod.MdNode({std::nullopt, std::nullopt, std::nullopt, sampler_list});
        AddModuleResources(t, table);
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.resources.sampler_shape", "sampler with shape 1");
    }
}

void TestTypeAnnotationFaultsExtra() {
    // dx.typeAnnotations with one table instead of two.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        t.mod.NamedMd("dx.typeAnnotations", {t.mod.MdNode({t.I32(0)})});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.type_annotations.tables", "type annotations with one table");
    }
    // Type table that is not a tag-0 pair table.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        const Md empty = t.mod.MdNode({});
        const Md func_table =
            t.mod.MdNode({t.I32(1), t.mod.MdValue(t.main_fn), empty});
        t.mod.NamedMd("dx.typeAnnotations", {empty, func_table});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.type_annotations.type_table", "empty type table");
    }
    // Struct annotation whose byte size is not a positive multiple of four.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        const Ty payload_ty = t.mod.NamedStruct("struct.Payload", {t.i32_t});
        const Md annot = t.mod.MdNode({t.I32(3)});
        const Md type_table =
            t.mod.MdNode({t.I32(0), t.mod.MdValue(t.mod.Undef(payload_ty)), annot});
        const Md empty = t.mod.MdNode({});
        const Md func_table =
            t.mod.MdNode({t.I32(1), t.mod.MdValue(t.main_fn),
                          t.mod.MdNode({t.mod.MdNode({t.I32(1), empty, empty})})});
        t.mod.NamedMd("dx.typeAnnotations", {type_table, func_table});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.type_annotations.size", "struct annotation size 3");
    }
    // Member record that does not carry the member shape.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        const Ty payload_ty = t.mod.NamedStruct("struct.Payload", {t.i32_t, t.i32_t});
        const Md bad_member = t.mod.MdNode({t.I32(6), t.mod.MdStr("field0")});
        const Md annot = t.mod.MdNode({t.I32(8), bad_member});
        const Md type_table =
            t.mod.MdNode({t.I32(0), t.mod.MdValue(t.mod.Undef(payload_ty)), annot});
        const Md empty = t.mod.MdNode({});
        const Md func_table =
            t.mod.MdNode({t.I32(1), t.mod.MdValue(t.main_fn),
                          t.mod.MdNode({t.mod.MdNode({t.I32(1), empty, empty})})});
        t.mod.NamedMd("dx.typeAnnotations", {type_table, func_table});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.type_annotations.member", "two-operand member record");
    }
    // Function table that is not [1, function, annotations].
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        const Md type_table = t.mod.MdNode({t.I32(0)});
        const Md func_table =
            t.mod.MdNode({t.I32(2), t.mod.MdValue(t.main_fn), t.mod.MdNode({})});
        t.mod.NamedMd("dx.typeAnnotations", {type_table, func_table});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.type_annotations.function_table", "function table tag 2");
    }
    // Function table naming a value that is not a declared function.
    {
        TestModule t;
        t.AddVersions();
        t.AddEntry();
        const Md type_table = t.mod.MdNode({t.I32(0)});
        const Md func_table = t.mod.MdNode({t.I32(1), t.I32(7), t.mod.MdNode({})});
        t.mod.NamedMd("dx.typeAnnotations", {type_table, func_table});
        RequireRule(blackwall::gpu::ValidateDxilModuleStructure(t.mod.Write()),
                    "dxil.type_annotations.function", "function table names an integer");
    }
}

// ---------------------------------------------------------------------------
// DXIL program part, PSV0 stage table and amplification container

void TestDxbcProgramFaults() {
    using blackwall::gpu::ValidateDxbcContainerStructure;
    // DXIL part shorter than its 24-byte program header.
    {
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", std::vector<uint8_t>(10u, 0u)}, {"PSV0", Psv0For(5)}});
        RequireRule(ValidateDxbcContainerStructure(c), "dxil.program.header",
                    "DXIL part of ten bytes");
    }
    // DXIL part header without its tag.
    {
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", std::vector<uint8_t>(24u, 0u)}, {"PSV0", Psv0For(5)}});
        RequireRule(ValidateDxbcContainerStructure(c), "dxil.program.magic",
                    "DXIL part header without its tag");
    }
    // DXIL part whose bitcode offset does not bound its payload.
    {
        std::vector<uint8_t> dxil(32u, 0u);
        PutU32(dxil, 0, (5u << 16) | (6u << 4));
        std::memcpy(dxil.data() + 8u, "DXIL", 4u);
        PutU32(dxil, 12, 0x100u);
        PutU32(dxil, 16, 0u);
        PutU32(dxil, 20, 8u);
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", dxil}, {"PSV0", Psv0For(5)}});
        RequireRule(ValidateDxbcContainerStructure(c), "dxil.program.bitcode_bounds",
                    "DXIL program offset zero");
    }
    // Unknown DXIL program type.
    {
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", DxilPartFor(15)}, {"PSV0", Psv0For(5)}});
        RequireRule(ValidateDxbcContainerStructure(c), "dxil.program.program_type",
                    "DXIL program type 15");
    }
    // DXIL program header naming shader model 6.12.
    {
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", DxilPartFor(5, 12)}, {"PSV0", Psv0For(5)}});
        RequireRule(ValidateDxbcContainerStructure(c), "dxil.program.shader_model",
                    "DXIL program shader model 6.12");
    }
    // Container with no code part at all.
    {
        const std::vector<uint8_t> c =
            blackwall::dxil::BuildDxbcContainer({{"PSV0", Psv0For(5)}});
        RequireRule(ValidateDxbcContainerStructure(c), "dxbc.part.code_missing",
                    "container without a code part");
    }
    // Part FourCC with a non-printable byte.
    {
        const char bad[] = {'A', 'B', '\0', 'C'};
        const std::string bad_fourcc(bad, 4u);
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", DxilPartFor(5)}, {"PSV0", Psv0For(5)}, {bad_fourcc, {1u, 2u, 3u, 4u}}});
        RequireRule(ValidateDxbcContainerStructure(c), "dxbc.part.fourcc",
                    "non-printable part FourCC");
    }
    // Part offset table reaching past the container.
    {
        std::vector<uint8_t> c(64u, 0u);
        std::memcpy(c.data(), "DXBC", 4u);
        PutU32(c, 24, 64u);
        PutU32(c, 28, 10u);
        RequireRule(ValidateDxbcContainerStructure(c), "dxbc.part_table.bounds",
                    "part table past the container");
    }
    // PSV0 part shorter than its size word and info header.
    {
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", DxilPartFor(5)}, {"PSV0", {1u, 2u, 3u, 4u}}});
        RequireRule(ValidateDxbcContainerStructure(c), "dxbc.psv0.size",
                    "PSV0 part of four bytes");
    }
}

void TestAmplificationContainer() {
    using blackwall::gpu::ValidateDxbcContainerStructure;
    // The stage pairs the container builder writes, including the amplification
    // program type 14 with PSV0 stage byte 14, and the no-stage sentinel.
    RequireClean(ValidateDxbcContainerStructure(blackwall::dxil::BuildDxbcContainer(
                     {{"DXIL", DxilPartFor(14)}, {"PSV0", Psv0For(14)}})),
                 "amplification program type 14 with PSV0 stage 14");
    RequireClean(ValidateDxbcContainerStructure(blackwall::dxil::BuildDxbcContainer(
                     {{"DXIL", DxilPartFor(13)}, {"PSV0", Psv0For(13)}})),
                 "mesh program type 13 with PSV0 stage 13");
    RequireClean(ValidateDxbcContainerStructure(blackwall::dxil::BuildDxbcContainer(
                     {{"DXIL", DxilPartFor(5)}, {"PSV0", Psv0For(0xFF)}})),
                 "compute program with the no-stage PSV0 sentinel");
    RequireClean(ValidateDxbcContainerStructure(blackwall::dxil::BuildDxbcContainer(
                     {{"DXIL", DxilPartFor(6)}, {"PSV0", Psv0For(8)}, {"RDAT", {}}})),
                 "library program with a ray-generation export stage");
    // A stage byte outside the table fires.
    {
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", DxilPartFor(5)}, {"PSV0", Psv0For(15)}});
        RequireRule(ValidateDxbcContainerStructure(c), "dxbc.psv0.stage",
                    "PSV0 stage byte 15");
    }
    // Amplification program type 14 with a compute PSV0 stage is a mismatch.
    {
        const std::vector<uint8_t> c = blackwall::dxil::BuildDxbcContainer(
            {{"DXIL", DxilPartFor(14)}, {"PSV0", Psv0For(5)}});
        RequireRule(ValidateDxbcContainerStructure(c), "dxbc.psv0.stage_mismatch",
                    "amplification program with a compute PSV0");
    }
    // The lifter's own amplification container: PSV0 stage byte 14, program
    // type 14, and clean under the container validator.
    {
        auto push = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) {
                b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
            }
        };
        blackwall::rdna2::NativeProgram program{};
        program.stage = blackwall::rdna2::HwStage::As;
        program.threads = {1u, 1u, 1u};
        program.wave64 = false;
        program.vgprs = 8;
        program.sgprs = 8;
        program.as_payload_bytes = 8u;
        program.as_payload_sgpr = 2u;
        program.as_dispatch = {2u, 1u, 1u};
        push(program.code, (0x3Fu << 25) | (2u << 8) | (1u << 9) | 0u);
        push(program.code, (0x17Fu << 23) | (1u << 16));
        std::vector<uint8_t> lifted;
        SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(program, lifted).ok());
        RequireClean(ValidateDxbcContainerStructure(lifted),
                     "lifted amplification container");
        const size_t psv0 = FindPartOffset(lifted, "PSV0");
        SX_REQUIRE(psv0 != SIZE_MAX);
        const size_t stage_at = psv0 + 8u + 4u + 24u;
        SX_REQUIRE(stage_at < lifted.size());
        SX_REQUIRE(lifted[stage_at] == 14u);
        const size_t dxil = FindPartOffset(lifted, "DXIL");
        SX_REQUIRE(dxil != SIZE_MAX);
        const uint32_t dxil_size = ReadLe32(lifted.data() + dxil + 4u);
        const uint8_t* payload = lifted.data() + dxil + 8u;
        SX_REQUIRE(dxil_size >= 24u);
        const uint32_t bc_size = ReadLe32(payload + 20u);
        SX_REQUIRE(24u + static_cast<size_t>(bc_size) <= dxil_size);
        const std::vector<uint8_t> bitcode(payload + 24u, payload + 24u + bc_size);
        RequireClean(blackwall::gpu::ValidateDxilModuleStructure(bitcode),
                     "lifted amplification module bitcode");
    }
}

void TestCacheExtraFaults() {
    using blackwall::gpu::ValidatePipelineCacheInputSignatureStructure;
    using blackwall::gpu::ValidatePipelineCacheStageMetadataStructure;
    // Element list continues past the blob.
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        PutU32(blob, 0x4Cu, 2u);
        RequireRule(ValidatePipelineCacheInputSignatureStructure(blob.data(), blob.size()),
                    "cache.input.element_bounds", "second element starts past the blob");
    }
    // Embedded root signature header cut before its length word.
    {
        std::vector<uint8_t> block = CacheBlockStart();
        AppendCacheEntry(block, CacheDigest());
        block.resize(64u, 0u);
        std::memcpy(block.data() + 48u, "DXBC", 4u);
        block = CacheBlockFinish(std::move(block));
        RequireRule(ValidatePipelineCacheStageMetadataStructure(block.data(), block.size()),
                    "cache.meta.signature_truncated", "root signature header cut short");
    }
}

}  // namespace

int main() {
    TestValidModule();
    TestBitcodeFraming();
    TestAbbreviatedBitcode();
    TestRawFramingFaults();
    TestTypeTableFaults();
    TestTypeAndConstantFaults();
    TestMetadataFaults();
    TestEntryPointFaults();
    TestSignatureEntryPropertyFaults();
    TestResourceTableFaults();
    TestResourceFaults();
    TestTypeAnnotationFaults();
    TestTypeAnnotationFaultsExtra();
    std::puts("[test_i347_structural_validators] DXIL bitcode and metadata checks passed");
    TestDxbcContainer();
    TestLiftedModuleStructure();
    TestDxbcContainerFaults();
    TestDxbcProgramFaults();
    TestAmplificationContainer();
    std::puts("[test_i347_structural_validators] DXBC container checks passed");
    TestCacheStageMetadata();
    TestCacheStageMetadataFaults();
    TestCacheInputSignature();
    TestCacheInputSignatureFaults();
    TestCacheExtraFaults();
    std::puts("[test_i347_structural_validators] pipeline-cache record checks passed");
    return 0;
}
