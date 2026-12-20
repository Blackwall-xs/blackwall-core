// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/structural_validators.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <utility>

namespace blackwall::gpu {

void StructuralReport::Add(const char* rule, std::string detail) {
    findings.push_back(StructuralFinding{rule, std::move(detail)});
}

namespace {

uint32_t ReadU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// ---------------------------------------------------------------------------
// bitstream reader (read-only)

struct BitCursor {
    const uint32_t* words = nullptr;
    size_t count = 0;
    size_t at = 0;
    uint32_t bit = 0;
    bool ok = true;

    uint64_t Bits(uint32_t n) {
        uint64_t v = 0;
        for (uint32_t i = 0; i < n; ++i) {
            if (!ok || at >= count) {
                ok = false;
                return 0;
            }
            const uint64_t b = (static_cast<uint64_t>(words[at]) >> bit) & 1ULL;
            v |= b << i;
            if (++bit == 32u) {
                bit = 0;
                ++at;
            }
        }
        return v;
    }

    uint64_t Vbr(uint32_t n) {
        if (n < 2u || n > 32u) {
            ok = false;
            return 0;
        }
        uint64_t v = 0;
        uint32_t shift = 0;
        const uint64_t hi = 1ULL << (n - 1u);
        for (;;) {
            const uint64_t chunk = Bits(n);
            if (!ok) return 0;
            v |= (chunk & (hi - 1ULL)) << shift;
            if ((chunk & hi) == 0ULL) return v;
            shift += n - 1u;
            if (shift > 63u) {
                ok = false;
                return 0;
            }
        }
    }

    void Align() {
        if (bit != 0u) {
            bit = 0;
            ++at;
        }
    }
};

constexpr uint32_t kBlockInfo = 0;
constexpr uint32_t kEndBlock = 0;
constexpr uint32_t kEnterSubBlock = 1;
constexpr uint32_t kDefineAbbrev = 2;

struct BlockIdRow {
    uint32_t id;
    const char* name;
};

constexpr BlockIdRow kKnownBlocks[] = {
    {0, "BLOCKINFO"},      {8, "MODULE"},        {9, "PARAMATTR"},
    {10, "PARAMATTR_GROUP"}, {11, "CONSTANTS"},  {12, "FUNCTION"},
    {14, "VALUE_SYMTAB"},  {15, "METADATA"},     {17, "TYPE"},
};

const char* KnownBlockName(uint32_t id) {
    for (const BlockIdRow& row : kKnownBlocks) {
        if (row.id == id) return row.name;
    }
    return nullptr;
}

struct AbbrevOp {
    bool literal = false;
    uint32_t enc = 0;
    uint32_t width = 0;
    uint64_t value = 0;
};

struct Abbrev {
    std::vector<AbbrevOp> ops;
};

enum : uint32_t {
    kEncFixed = 1,
    kEncVbr = 2,
    kEncArray = 3,
    kEncChar6 = 4,
    kEncBlob = 5,
};

bool ParseAbbrev(BitCursor& cur, Abbrev* out) {
    const uint64_t nops = cur.Vbr(5);
    if (!cur.ok || nops > 64u) return false;
    for (uint64_t i = 0; i < nops; ++i) {
        AbbrevOp op;
        if (cur.Bits(1) != 0u) {
            op.literal = true;
            op.value = cur.Vbr(8);
        } else {
            op.enc = static_cast<uint32_t>(cur.Bits(3));
            if (op.enc == kEncFixed || op.enc == kEncVbr) {
                op.width = static_cast<uint32_t>(cur.Vbr(5));
                if (!cur.ok) return false;
                // A fixed operand consumes at least one bit and a VBR
                // operand needs a continuation bit beside its data bits.
                if (op.enc == kEncFixed ? op.width == 0u : op.width < 2u) return false;
            } else if (op.enc == kEncArray) {
                const uint32_t elem = static_cast<uint32_t>(cur.Bits(3));
                if (elem == kEncFixed || elem == kEncVbr) {
                    op.value = elem;
                    op.width = static_cast<uint32_t>(cur.Vbr(5));
                    if (!cur.ok) return false;
                    if (elem == kEncFixed ? op.width == 0u : op.width < 2u) return false;
                } else if (elem == kEncChar6) {
                    op.value = elem;
                } else {
                    return false;
                }
            } else if (op.enc != kEncChar6 && op.enc != kEncBlob) {
                return false;
            }
        }
        if (!cur.ok) return false;
        out->ops.push_back(op);
    }
    return true;
}

struct BcRecord {
    uint32_t block = 0;
    uint64_t code = 0;
    std::vector<uint64_t> fields;
};

bool DecodeAbbreviated(BitCursor& cur, const Abbrev& def, BcRecord* rec,
                       StructuralReport* rep) {
    bool have_code = false;
    for (const AbbrevOp& op : def.ops) {
        if (op.literal) {
            if (!have_code) {
                rec->code = op.value;
                have_code = true;
            } else {
                rec->fields.push_back(op.value);
            }
            continue;
        }
        if (op.enc == kEncArray) {
            const uint64_t n = cur.Vbr(6);
            if (!cur.ok || n > 4096u) {
                rep->Add("dxil.abbrev.array", "abbreviation array length is not bounded");
                return false;
            }
            for (uint64_t k = 0; k < n; ++k) {
                uint64_t v = 0;
                if (op.value == kEncFixed) {
                    v = cur.Bits(op.width);
                } else if (op.value == kEncVbr) {
                    v = cur.Vbr(op.width);
                } else {
                    v = cur.Bits(6);
                }
                if (!cur.ok) return false;
                if (!have_code) {
                    rec->code = v;
                    have_code = true;
                } else {
                    rec->fields.push_back(v);
                }
            }
            continue;
        }
        uint64_t v = 0;
        if (op.enc == kEncFixed) {
            v = cur.Bits(op.width);
        } else if (op.enc == kEncVbr) {
            v = cur.Vbr(op.width);
        } else if (op.enc == kEncChar6) {
            v = cur.Bits(6);
        } else {
            const uint64_t n = cur.Vbr(6);
            if (!cur.ok || n > 65536u) {
                rep->Add("dxil.abbrev.blob", "abbreviation blob length is not bounded");
                return false;
            }
            cur.Align();
            for (uint64_t k = 0; k < n; ++k) (void)cur.Bits(8);
            cur.Align();
            v = n;
        }
        if (!cur.ok) return false;
        if (!have_code) {
            rec->code = v;
            have_code = true;
        } else {
            rec->fields.push_back(v);
        }
    }
    return true;
}

void WalkBitcode(const std::vector<uint8_t>& bytes, StructuralReport* rep,
                 std::vector<BcRecord>* records) {
    if (bytes.size() < 4u || (bytes.size() % 4u) != 0u) {
        rep->Add("dxil.bitcode.size", "the bitstream is not a whole number of words");
        return;
    }
    if (std::memcmp(bytes.data(), "BC\xC0\xDE", 4) != 0) {
        rep->Add("dxil.bitcode.magic", "the bitstream does not open with the bitcode magic");
        return;
    }
    std::vector<uint32_t> words(bytes.size() / 4u);
    for (size_t i = 0; i < words.size(); ++i) {
        words[i] = ReadU32(bytes.data() + i * 4u);
    }
    struct Frame {
        uint32_t id = 0;
        uint32_t width = 2;
        size_t end_word = 0;
        // One numbering space per block: the abbrevs BLOCKINFO declares for
        // this block id come first (id 4 upward), then the block's own
        // DEFINE_ABBREV records are appended after them.
        std::vector<Abbrev> abbrevs;
    };
    std::vector<Frame> stack;
    Frame top;
    top.end_word = words.size();
    stack.push_back(top);
    BitCursor cur;
    cur.words = words.data();
    cur.count = words.size();
    cur.at = 1u;  // the magic word
    // BLOCKINFO declares abbrevs per block id; each block's list starts at
    // abbreviation id 4, and SETBID selects the block the following
    // DEFINE_ABBREV records extend.
    std::map<uint32_t, std::vector<Abbrev>> info_abbrevs;
    uint32_t info_block = 0;
    int guard = 0;
    while (!stack.empty() && cur.ok && guard++ < 2000000) {
        Frame& frame = stack.back();
        if (cur.at >= frame.end_word) {
            if (stack.size() > 1u) {
                rep->Add("dxil.block.unbalanced",
                         "block " + std::to_string(frame.id) + " ends without an end record");
                stack.pop_back();
                cur.bit = 0;
                continue;
            }
            break;
        }
        const uint32_t width = frame.width;
        const uint64_t abbrev_id = cur.Bits(width);
        if (!cur.ok) break;
        if (abbrev_id == kEndBlock) {
            cur.Align();
            const size_t expected = frame.end_word;
            if (cur.at != expected && stack.size() > 1u) {
                rep->Add("dxil.block.length",
                         "block " + std::to_string(frame.id) + " ends at word " +
                             std::to_string(cur.at) + ", its length word names " +
                             std::to_string(expected));
            }
            stack.pop_back();
            cur.at = expected;
            cur.bit = 0;
            continue;
        }
        if (abbrev_id == kEnterSubBlock) {
            const uint64_t block_id = cur.Vbr(8);
            const uint64_t new_width = cur.Vbr(4);
            if (!cur.ok) break;
            cur.Align();
            if (cur.at >= frame.end_word || cur.at >= words.size()) {
                rep->Add("dxil.block.length", "a subblock carries no length word");
                break;
            }
            const uint64_t length = words[cur.at];
            const size_t body = cur.at + 1u;
            const size_t parent_end = frame.end_word;
            if (new_width < 2u || new_width > 32u) {
                rep->Add("dxil.block.width", "block " + std::to_string(block_id) +
                                                " states width " +
                                                std::to_string(new_width));
            }
            if (KnownBlockName(static_cast<uint32_t>(block_id)) == nullptr) {
                rep->Add("dxil.block.id", "unknown block id " + std::to_string(block_id));
            }
            if (static_cast<uint64_t>(body) + length > parent_end) {
                rep->Add("dxil.block.length",
                         "block " + std::to_string(block_id) + " claims " +
                             std::to_string(length) + " words past word " +
                             std::to_string(body) + ", its parent ends at " +
                             std::to_string(parent_end));
            }
            const size_t end = static_cast<size_t>(std::min<uint64_t>(
                static_cast<uint64_t>(body) + length, static_cast<uint64_t>(parent_end)));
            Frame child;
            child.id = static_cast<uint32_t>(block_id);
            child.width = static_cast<uint32_t>(new_width);
            child.end_word = end;
            const auto found = info_abbrevs.find(child.id);
            if (found != info_abbrevs.end()) child.abbrevs = found->second;
            cur.at = body;
            cur.bit = 0;
            if (body >= end) {
                // An empty or overlong block has nothing to walk; the finding
                // above already names it.
                continue;
            }
            stack.push_back(std::move(child));
            continue;
        }
        if (abbrev_id == kDefineAbbrev) {
            Abbrev def;
            if (!ParseAbbrev(cur, &def)) {
                rep->Add("dxil.abbrev.definition", "an abbreviation definition does not parse");
                return;
            }
            if (frame.id == kBlockInfo) {
                info_abbrevs[info_block].push_back(std::move(def));
            } else {
                frame.abbrevs.push_back(std::move(def));
            }
            continue;
        }
        BcRecord rec;
        rec.block = frame.id;
        if (frame.id == kBlockInfo) {
            rec.code = cur.Vbr(6);
            const uint64_t n = cur.Vbr(6);
            if (!cur.ok || n > 4096u) {
                rep->Add("dxil.record.operands", "a blockinfo record carries no sane operand count");
                return;
            }
            for (uint64_t i = 0; i < n; ++i) rec.fields.push_back(cur.Vbr(6));
            if (!cur.ok) break;
            if (rec.code == 1u && !rec.fields.empty()) {
                info_block = static_cast<uint32_t>(rec.fields[0]);
            }
            records->push_back(std::move(rec));
            continue;
        }
        if (abbrev_id >= 4u) {
            const size_t index = static_cast<size_t>(abbrev_id - 4u);
            if (index < frame.abbrevs.size()) {
                if (!DecodeAbbreviated(cur, frame.abbrevs[index], &rec, rep)) return;
            } else {
                rep->Add("dxil.abbrev.unknown",
                         "abbreviation id " + std::to_string(abbrev_id) + " is not defined");
                return;
            }
        } else {
            rec.code = cur.Vbr(6);
            const uint64_t n = cur.Vbr(6);
            if (!cur.ok || n > 4096u) {
                rep->Add("dxil.record.operands", "a record carries no sane operand count");
                return;
            }
            for (uint64_t i = 0; i < n; ++i) rec.fields.push_back(cur.Vbr(6));
        }
        if (!cur.ok) {
            rep->Add("dxil.bitcode.overread", "the bitstream ends inside a record");
            return;
        }
        records->push_back(std::move(rec));
    }
    if (!cur.ok) {
        rep->Add("dxil.bitcode.overread", "the bitstream ends inside a block or record");
    } else if (stack.size() > 1u) {
        rep->Add("dxil.block.unbalanced", "the bitstream ends inside an open block");
    }
}

// ---------------------------------------------------------------------------
// DXIL type, constant and metadata tables

constexpr uint8_t kAnyFields = 255;

struct TypeRow {
    uint32_t code;
    const char* name;
    uint8_t min_fields;
    uint8_t max_fields;
    bool has_id;
};

constexpr TypeRow kTypeRows[] = {
    {1, "TYPE_CODE_NUMENTRY", 1, 1, false},
    {2, "TYPE_CODE_VOID", 0, 0, true},
    {3, "TYPE_CODE_FLOAT", 0, 0, true},
    {4, "TYPE_CODE_DOUBLE", 0, 0, true},
    {7, "TYPE_CODE_INTEGER", 1, 1, true},
    {8, "TYPE_CODE_POINTER", 2, 2, true},
    {11, "TYPE_CODE_ARRAY", 2, 2, true},
    {18, "TYPE_CODE_STRUCT", 1, kAnyFields, true},
    {19, "TYPE_CODE_STRUCT_NAME", 1, kAnyFields, false},
    {20, "TYPE_CODE_STRUCT_NAMED", 1, kAnyFields, true},
    {21, "TYPE_CODE_FUNCTION", 2, kAnyFields, true},
};

const TypeRow* FindTypeRow(uint64_t code) {
    for (const TypeRow& row : kTypeRows) {
        if (row.code == code) return &row;
    }
    return nullptr;
}

struct TypeInfo {
    uint32_t code = 0;
};

struct ConstInfo {
    bool is_int = false;
    int64_t iv = 0;
    std::vector<uint64_t> agg;
};

struct MdInfo {
    enum class Kind : uint8_t { String, Value, Node };
    Kind kind = Kind::String;
    std::string str;
    uint64_t ty = 0;
    uint64_t val = 0;
    std::vector<uint64_t> ops;  // Node: md id + 1, 0 = null
};

struct NamedMdInfo {
    std::string name;
    std::vector<uint64_t> operands;  // direct md ids
};

constexpr uint64_t kNullMd = UINT64_MAX;

constexpr const char* kShaderModelTags[] = {"ps", "vs", "gs", "hs", "ds",
                                            "cs", "ms", "as", "lib"};

struct ResourceKindRow {
    int64_t kind;
    const char* name;
    bool srv;
    bool uav;
};

constexpr ResourceKindRow kResourceKinds[] = {
    {1, "Texture1D", true, false},
    {2, "Texture2D", true, false},
    {3, "Texture2DMS", true, false},
    {4, "Texture3D", true, false},
    {5, "TextureCube", true, false},
    {6, "Texture1DArray", true, false},
    {7, "Texture2DArray", true, false},
    {8, "Texture2DMSArray", true, false},
    {9, "TextureCubeArray", true, false},
    {10, "TypedBuffer", true, true},
    {11, "RawBuffer", true, true},
    {12, "StructuredBuffer", true, true},
    {13, "CBuffer", false, false},
    {14, "Sampler", false, false},
    {15, "TBuffer", true, false},
    {16, "RTAccelerationStructure", true, false},
    {17, "FeedbackTexture2D", true, true},
    {18, "FeedbackTexture2DArray", true, true},
};

const ResourceKindRow* FindResourceKind(int64_t kind) {
    for (const ResourceKindRow& row : kResourceKinds) {
        if (row.kind == kind) return &row;
    }
    return nullptr;
}

struct PropertyRow {
    int64_t tag;
    const char* name;
    bool value_is_node;
    uint8_t node_arity;
};

constexpr PropertyRow kPropertyRows[] = {
    {0, "shader_flags", false, 0},   {1, "geometry_state", true, 5},
    {2, "domain_state", true, 2},    {3, "hull_state", true, 7},
    {4, "thread_group", true, 3},    {5, "ray_flags", true, 1},
    {6, "payload_size", false, 0},   {7, "attribute_size", false, 0},
    {8, "shader_kind", false, 0},    {9, "mesh_state", true, 5},
    {10, "amplification_state", true, 2}, {11, "wave_size", true, 1},
};

const PropertyRow* FindPropertyRow(int64_t tag) {
    for (const PropertyRow& row : kPropertyRows) {
        if (row.tag == tag) return &row;
    }
    return nullptr;
}

bool KnownCompType(int64_t comp) { return comp >= 1 && comp <= 9; }

struct MdContext {
    const std::vector<TypeInfo>* types = nullptr;
    const std::vector<ConstInfo>* consts = nullptr;
    const std::vector<MdInfo>* mds = nullptr;
    const std::vector<NamedMdInfo>* named = nullptr;
    uint32_t globals = 0;
    uint32_t funcs = 0;
    uint32_t values_total = 0;
    StructuralReport* rep = nullptr;
};

const MdInfo* MdAt(const MdContext& c, uint64_t id) {
    if (id == kNullMd || id >= c.mds->size()) return nullptr;
    return &(*c.mds)[static_cast<size_t>(id)];
}

uint64_t NodeOperand(const MdInfo& node, size_t index) {
    if (index >= node.ops.size()) return kNullMd;
    return node.ops[index] == 0 ? kNullMd : node.ops[index] - 1u;
}

const MdInfo* NodeMdAt(const MdContext& c, uint64_t id) {
    const MdInfo* md = MdAt(c, id);
    return md != nullptr && md->kind == MdInfo::Kind::Node ? md : nullptr;
}

bool IntMd(const MdContext& c, uint64_t id, int64_t* out) {
    const MdInfo* md = MdAt(c, id);
    if (md == nullptr || md->kind != MdInfo::Kind::Value) return false;
    const uint64_t first_const = static_cast<uint64_t>(c.globals) + c.funcs;
    if (md->val < first_const || md->val >= c.values_total) return false;
    const ConstInfo& info = (*c.consts)[static_cast<size_t>(md->val - first_const)];
    if (!info.is_int) return false;
    *out = info.iv;
    return true;
}

const std::string* StringMd(const MdContext& c, uint64_t id) {
    const MdInfo* md = MdAt(c, id);
    return md != nullptr && md->kind == MdInfo::Kind::String ? &md->str : nullptr;
}

const NamedMdInfo* FindNamed(const MdContext& c, const char* name) {
    for (const NamedMdInfo& named : *c.named) {
        if (named.name == name) return &named;
    }
    return nullptr;
}

bool IsFunctionValue(const MdContext& c, const MdInfo* md) {
    return md != nullptr && md->kind == MdInfo::Kind::Value && md->val >= c.globals &&
           md->val < static_cast<uint64_t>(c.globals) + c.funcs;
}

void CheckSignatureList(const MdContext& c, uint64_t list_id, const char* where) {
    if (list_id == kNullMd) return;
    const MdInfo* list = NodeMdAt(c, list_id);
    if (list == nullptr) {
        c.rep->Add("dxil.signature.list", std::string(where) + " names no node");
        return;
    }
    for (size_t i = 0; i < list->ops.size(); ++i) {
        const MdInfo* element = NodeMdAt(c, NodeOperand(*list, i));
        if (element == nullptr || element->ops.size() != 11u) {
            c.rep->Add("dxil.signature.element_operands",
                       std::string(where) + " element " + std::to_string(i) +
                           " is not an eleven-operand tuple");
            continue;
        }
        int64_t id = 0;
        if (!IntMd(c, NodeOperand(*element, 0), &id) || id != static_cast<int64_t>(i)) {
            c.rep->Add("dxil.signature.element_id",
                       std::string(where) + " element " + std::to_string(i) +
                           " carries an id other than its index");
        }
        const std::string* name = StringMd(c, NodeOperand(*element, 1));
        if (name == nullptr || name->empty()) {
            c.rep->Add("dxil.signature.element_name",
                       std::string(where) + " element " + std::to_string(i) +
                           " carries no semantic name");
        }
        int64_t comp = 0;
        if (!IntMd(c, NodeOperand(*element, 2), &comp) || !KnownCompType(comp)) {
            c.rep->Add("dxil.signature.component_type",
                       std::string(where) + " element " + std::to_string(i) +
                           " states a component type outside the table");
        }
        int64_t kind = 0;
        if (!IntMd(c, NodeOperand(*element, 3), &kind) || kind < 0 || kind > 31) {
            c.rep->Add("dxil.signature.semantic_kind",
                       std::string(where) + " element " + std::to_string(i) +
                           " states a semantic kind outside the table");
        }
        const MdInfo* indices = NodeMdAt(c, NodeOperand(*element, 4));
        if (indices == nullptr || indices->ops.empty()) {
            c.rep->Add("dxil.signature.indices",
                       std::string(where) + " element " + std::to_string(i) +
                           " carries no semantic index list");
        } else {
            for (size_t k = 0; k < indices->ops.size(); ++k) {
                int64_t index = 0;
                if (!IntMd(c, NodeOperand(*indices, k), &index) || index < 0) {
                    c.rep->Add("dxil.signature.indices",
                               std::string(where) + " element " + std::to_string(i) +
                                   " carries a non-integer semantic index");
                }
            }
        }
        int64_t interp = 0;
        if (!IntMd(c, NodeOperand(*element, 5), &interp) || interp < 0 || interp > 3) {
            c.rep->Add("dxil.signature.interpolation",
                       std::string(where) + " element " + std::to_string(i) +
                           " states an interpolation outside the table");
        }
        int64_t rows = 0;
        if (!IntMd(c, NodeOperand(*element, 6), &rows) || rows < 1 || rows > 32) {
            c.rep->Add("dxil.signature.rows",
                       std::string(where) + " element " + std::to_string(i) +
                           " states a row count outside 1..32");
        }
        int64_t cols = 0;
        if (!IntMd(c, NodeOperand(*element, 7), &cols) || cols < 1 || cols > 4) {
            c.rep->Add("dxil.signature.columns",
                       std::string(where) + " element " + std::to_string(i) +
                           " states a column count outside 1..4");
        }
        int64_t row = 0;
        if (!IntMd(c, NodeOperand(*element, 8), &row) ||
            (row != 0xFFFFFFFFLL && (row < 0 || row > 31))) {
            c.rep->Add("dxil.signature.register",
                       std::string(where) + " element " + std::to_string(i) +
                           " states a register neither a number nor the sentinel");
        }
        int64_t col = 0;
        if (!IntMd(c, NodeOperand(*element, 9), &col) ||
            (col != 0xFF && (col < 0 || col > 4))) {
            c.rep->Add("dxil.signature.column",
                       std::string(where) + " element " + std::to_string(i) +
                           " states a column neither a number nor the sentinel");
        }
        const uint64_t usage_id = NodeOperand(*element, 10);
        if (usage_id != kNullMd) {
            const MdInfo* usage = NodeMdAt(c, usage_id);
            int64_t tag = 0;
            int64_t mask = 0;
            if (usage == nullptr || usage->ops.size() != 2u ||
                !IntMd(c, NodeOperand(*usage, 0), &tag) || tag != 3 ||
                !IntMd(c, NodeOperand(*usage, 1), &mask) || mask < 0 || mask > 0xF) {
                c.rep->Add("dxil.signature.usage",
                           std::string(where) + " element " + std::to_string(i) +
                               " carries an unusable usage record");
            }
        }
    }
}

void CheckResourceTable(const MdContext& c, uint64_t table_id, const char* where) {
    const MdInfo* table = NodeMdAt(c, table_id);
    if (table == nullptr || table->ops.size() != 4u) {
        c.rep->Add("dxil.resources.table",
                   std::string(where) + " is not a four-class resource table");
        return;
    }
    for (size_t cls = 0; cls < 4u; ++cls) {
        const uint64_t class_id = NodeOperand(*table, cls);
        if (class_id == kNullMd) continue;
        const MdInfo* list = NodeMdAt(c, class_id);
        if (list == nullptr) {
            c.rep->Add("dxil.resources.class",
                       std::string(where) + " class " + std::to_string(cls) +
                           " names no list node");
            continue;
        }
        for (size_t i = 0; i < list->ops.size(); ++i) {
            const MdInfo* record = NodeMdAt(c, NodeOperand(*list, i));
            if (record == nullptr || record->ops.size() < 7u) {
                c.rep->Add("dxil.resources.record_operands",
                           std::string(where) + " class " + std::to_string(cls) +
                               " record " + std::to_string(i) + " carries fewer than seven rows");
                continue;
            }
            int64_t id = 0;
            int64_t space = 0;
            int64_t lower = 0;
            int64_t range = 0;
            if (!IntMd(c, NodeOperand(*record, 0), &id) || id != static_cast<int64_t>(i)) {
                c.rep->Add("dxil.resources.record_id",
                           std::string(where) + " class " + std::to_string(cls) +
                               " record " + std::to_string(i) + " does not match its list index");
            }
            const uint64_t var_id = NodeOperand(*record, 1);
            if (var_id != kNullMd) {
                const MdInfo* var = MdAt(c, var_id);
                if (var == nullptr || var->kind != MdInfo::Kind::Value) {
                    c.rep->Add("dxil.resources.record_var",
                               std::string(where) + " class " + std::to_string(cls) +
                                   " record " + std::to_string(i) + " variable is not a value record");
                }
            }
            if (StringMd(c, NodeOperand(*record, 2)) == nullptr) {
                c.rep->Add("dxil.resources.record_name",
                           std::string(where) + " class " + std::to_string(cls) +
                               " record " + std::to_string(i) + " carries no name string");
            }
            if (!IntMd(c, NodeOperand(*record, 3), &space) || space < 0 || space > 0xFFFFFFF) {
                c.rep->Add("dxil.resources.register_space",
                           std::string(where) + " class " + std::to_string(cls) +
                               " record " + std::to_string(i) + " states an unusable register space");
            }
            if (!IntMd(c, NodeOperand(*record, 4), &lower) || lower < 0) {
                c.rep->Add("dxil.resources.lower_bound",
                           std::string(where) + " class " + std::to_string(cls) +
                               " record " + std::to_string(i) + " states no usable lower bound");
            }
            if (!IntMd(c, NodeOperand(*record, 5), &range) || range < 1 || lower < 0 ||
                range > 0x100000000LL - lower) {
                c.rep->Add("dxil.resources.range",
                           std::string(where) + " class " + std::to_string(cls) +
                               " record " + std::to_string(i) + " states an unusable register range");
            }
            int64_t shape = 0;
            if (!IntMd(c, NodeOperand(*record, 6), &shape)) {
                c.rep->Add("dxil.resources.shape",
                           std::string(where) + " class " + std::to_string(cls) +
                               " record " + std::to_string(i) + " carries no shape word");
                continue;
            }
            if (cls == 0u || cls == 1u) {
                const ResourceKindRow* kind = FindResourceKind(shape);
                const bool allowed = kind != nullptr && (cls == 0u ? kind->srv : kind->uav);
                if (!allowed) {
                    c.rep->Add("dxil.resources.kind",
                               std::string(where) + " class " + std::to_string(cls) +
                                   " record " + std::to_string(i) + " states resource kind " +
                                   std::to_string(shape) + " outside the class table");
                }
            } else if (cls == 2u && shape <= 0) {
                c.rep->Add("dxil.resources.cbv_size",
                           std::string(where) + " record " + std::to_string(i) +
                               " states a constant buffer size of zero");
            } else if (cls == 3u && shape != 0) {
                c.rep->Add("dxil.resources.sampler_shape",
                           std::string(where) + " record " + std::to_string(i) +
                               " states a sampler kind other than zero");
            }
        }
    }
}

void CheckProperties(const MdContext& c, uint64_t props_id, const char* where) {
    const MdInfo* props = NodeMdAt(c, props_id);
    if (props == nullptr) {
        c.rep->Add("dxil.properties.node", std::string(where) + " names no property node");
        return;
    }
    if ((props->ops.size() % 2u) != 0u) {
        c.rep->Add("dxil.properties.pairs",
                   std::string(where) + " carries an odd number of property rows");
        return;
    }
    for (size_t i = 0; i + 1 < props->ops.size(); i += 2) {
        int64_t tag = 0;
        if (!IntMd(c, NodeOperand(*props, i), &tag)) {
            c.rep->Add("dxil.properties.tag",
                       std::string(where) + " property " + std::to_string(i / 2) +
                           " carries no integer tag");
            continue;
        }
        const PropertyRow* row = FindPropertyRow(tag);
        if (row == nullptr) {
            c.rep->Add("dxil.properties.tag",
                       std::string(where) + " states unknown property tag " +
                           std::to_string(tag));
            continue;
        }
        const uint64_t value_id = NodeOperand(*props, i + 1);
        if (value_id == kNullMd) {
            c.rep->Add("dxil.properties.value",
                       std::string(where) + " property " + row->name + " carries no value");
            continue;
        }
        if (row->value_is_node) {
            const MdInfo* value = NodeMdAt(c, value_id);
            if (value == nullptr || value->ops.size() != row->node_arity) {
                c.rep->Add("dxil.properties.node_arity",
                           std::string(where) + " property " + row->name +
                               " does not carry its node arity");
            }
        } else {
            int64_t v = 0;
            if (!IntMd(c, value_id, &v)) {
                c.rep->Add("dxil.properties.value",
                           std::string(where) + " property " + row->name +
                               " does not carry an integer");
            } else if (tag == 0 && v < 0) {
                c.rep->Add("dxil.properties.flags",
                           std::string(where) + " states negative shader flags");
            }
        }
    }
}

void CheckTypeAnnotations(const MdContext& c) {
    const NamedMdInfo* ta = FindNamed(c, "dx.typeAnnotations");
    if (ta == nullptr) return;
    if (ta->operands.size() != 2u) {
        c.rep->Add("dxil.type_annotations.tables",
                   "dx.typeAnnotations does not carry two tables");
        return;
    }
    const MdInfo* types_table = NodeMdAt(c, ta->operands[0]);
    if (types_table != nullptr) {
        int64_t tag = 0;
        if (types_table->ops.empty() || !IntMd(c, NodeOperand(*types_table, 0), &tag) ||
            tag != 0 || ((types_table->ops.size() - 1u) % 2u) != 0u) {
            c.rep->Add("dxil.type_annotations.type_table",
                       "the type table is not a tag-0 table of pairs");
        } else {
            for (size_t p = 0; p + 1 < types_table->ops.size(); p += 2) {
                const MdInfo* type_md = MdAt(c, NodeOperand(*types_table, p + 1));
                if (type_md == nullptr || type_md->kind != MdInfo::Kind::Value ||
                    type_md->ty >= c.types->size() ||
                    ((*c.types)[static_cast<size_t>(type_md->ty)].code != 18u &&
                     (*c.types)[static_cast<size_t>(type_md->ty)].code != 20u)) {
                    c.rep->Add("dxil.type_annotations.struct_type",
                               "type annotation pair " + std::to_string(p / 2) +
                                   " does not name a struct value");
                }
                const MdInfo* annot = NodeMdAt(c, NodeOperand(*types_table, p + 2));
                int64_t size = 0;
                if (annot == nullptr || annot->ops.empty() ||
                    !IntMd(c, NodeOperand(*annot, 0), &size) || size <= 0 ||
                    (size % 4) != 0) {
                    c.rep->Add("dxil.type_annotations.size",
                               "type annotation pair " + std::to_string(p / 2) +
                                   " carries no usable byte size");
                    continue;
                }
                int64_t last_offset = 0;
                for (size_t m = 1; m < annot->ops.size(); ++m) {
                    const MdInfo* member = NodeMdAt(c, NodeOperand(*annot, m));
                    int64_t m_tag = 0;
                    int64_t m_off_tag = 0;
                    int64_t m_type_tag = 0;
                    int64_t offset = 0;
                    int64_t comp = 0;
                    const bool shaped =
                        member != nullptr && member->ops.size() == 6u &&
                        IntMd(c, NodeOperand(*member, 0), &m_tag) && m_tag == 6 &&
                        StringMd(c, NodeOperand(*member, 1)) != nullptr &&
                        IntMd(c, NodeOperand(*member, 2), &m_off_tag) && m_off_tag == 3 &&
                        IntMd(c, NodeOperand(*member, 3), &offset) &&
                        IntMd(c, NodeOperand(*member, 4), &m_type_tag) && m_type_tag == 7 &&
                        IntMd(c, NodeOperand(*member, 5), &comp) && KnownCompType(comp);
                    if (!shaped) {
                        c.rep->Add("dxil.type_annotations.member",
                                   "type annotation pair " + std::to_string(p / 2) +
                                       " member " + std::to_string(m - 1) +
                                       " does not carry the member record shape");
                        continue;
                    }
                    if (offset < last_offset || offset + 4 > size) {
                        c.rep->Add("dxil.type_annotations.member_offset",
                                   "type annotation pair " + std::to_string(p / 2) +
                                       " member " + std::to_string(m - 1) +
                                       " leaves the ascending offset range of the struct");
                    }
                    last_offset = offset;
                }
            }
        }
    }
    const MdInfo* func_table = NodeMdAt(c, ta->operands[1]);
    if (func_table == nullptr) {
        c.rep->Add("dxil.type_annotations.function_table",
                   "the function table is not a node");
        return;
    }
    int64_t ftag = 0;
    if (func_table->ops.size() != 3u || !IntMd(c, NodeOperand(*func_table, 0), &ftag) ||
        ftag != 1) {
        c.rep->Add("dxil.type_annotations.function_table",
                   "the function table is not [1, function, annotations]");
        return;
    }
    if (!IsFunctionValue(c, MdAt(c, NodeOperand(*func_table, 1)))) {
        c.rep->Add("dxil.type_annotations.function",
                   "the function table does not name a declared function");
    }
    const MdInfo* params = NodeMdAt(c, NodeOperand(*func_table, 2));
    if (params == nullptr) {
        c.rep->Add("dxil.type_annotations.function_table",
                   "the function table carries no parameter node");
        return;
    }
    for (size_t i = 0; i < params->ops.size(); ++i) {
        const MdInfo* param = NodeMdAt(c, NodeOperand(*params, i));
        int64_t ptag = 0;
        const MdInfo* empty_a = nullptr;
        const MdInfo* empty_b = nullptr;
        if (param != nullptr && param->ops.size() == 3u) {
            empty_a = NodeMdAt(c, NodeOperand(*param, 1));
            empty_b = NodeMdAt(c, NodeOperand(*param, 2));
        }
        const bool shaped =
            param != nullptr && param->ops.size() == 3u &&
            IntMd(c, NodeOperand(*param, 0), &ptag) && ptag >= 0 && ptag <= 2 &&
            empty_a != nullptr && empty_a->ops.empty() && empty_b != nullptr &&
            empty_b->ops.empty();
        if (!shaped) {
            c.rep->Add("dxil.type_annotations.parameter",
                       "function parameter annotation " + std::to_string(i) +
                           " carries an unknown shape");
        }
    }
}

}  // namespace

StructuralReport ValidateDxilModuleStructure(const std::vector<uint8_t>& bitcode) {
    StructuralReport report;
    std::vector<BcRecord> records;
    WalkBitcode(bitcode, &report, &records);

    // Types.
    std::vector<TypeInfo> types;
    uint64_t declared_types = UINT64_MAX;
    for (const BcRecord& rec : records) {
        if (rec.block != 17u) continue;
        const TypeRow* row = FindTypeRow(rec.code);
        if (row == nullptr) {
            report.Add("dxil.type.code",
                       "type record code " + std::to_string(rec.code) + " is not in the table");
            continue;
        }
        if (rec.fields.size() < row->min_fields || rec.fields.size() > row->max_fields) {
            report.Add("dxil.type.operands",
                       std::string(row->name) + " carries " + std::to_string(rec.fields.size()) +
                           " operands");
        }
        if (rec.code == 1u && !rec.fields.empty()) declared_types = rec.fields[0];
        if (row->has_id) types.push_back(TypeInfo{static_cast<uint32_t>(rec.code)});
    }
    if (declared_types != UINT64_MAX && declared_types != types.size()) {
        report.Add("dxil.type.count",
                   "the type count word names " + std::to_string(declared_types) +
                       " entries, the table carries " + std::to_string(types.size()));
    }
    const uint64_t type_total = types.size();
    for (const BcRecord& rec : records) {
        if (rec.block != 17u) continue;
        if (rec.code == 7u && rec.fields.size() == 1u) {
            const uint64_t width = rec.fields[0];
            if (width != 1u && width != 8u && width != 16u && width != 32u && width != 64u) {
                report.Add("dxil.type.integer_width",
                           "integer type states bit width " + std::to_string(width));
            }
        } else if (rec.code == 8u && rec.fields.size() == 2u) {
            if (rec.fields[0] >= type_total) {
                report.Add("dxil.type.reference", "pointer type names an undeclared pointee");
            }
        } else if (rec.code == 11u && rec.fields.size() == 2u) {
            if (rec.fields[0] == 0 || rec.fields[1] >= type_total) {
                report.Add("dxil.type.reference", "array type names an unusable element type or count");
            }
        } else if ((rec.code == 18u || rec.code == 20u) && rec.fields.size() >= 2u) {
            for (size_t i = 1; i < rec.fields.size(); ++i) {
                if (rec.fields[i] >= type_total) {
                    report.Add("dxil.type.reference", "struct type names an undeclared field type");
                    break;
                }
            }
        } else if (rec.code == 21u && rec.fields.size() >= 2u) {
            for (size_t i = 1; i < rec.fields.size(); ++i) {
                if (rec.fields[i] >= type_total) {
                    report.Add("dxil.type.reference", "function type names an undeclared value type");
                    break;
                }
            }
        }
    }

    // Module declarations.
    uint32_t globals = 0;
    uint32_t funcs = 0;
    for (const BcRecord& rec : records) {
        if (rec.block != 8u) continue;
        if (rec.code == 7u) {
            ++globals;
        } else if (rec.code == 8u) {
            ++funcs;
            if (rec.fields.size() < 3u) {
                report.Add("dxil.function.operands",
                           "a function declaration carries fewer than three operands");
                continue;
            }
            const uint64_t type_id = rec.fields[0];
            if (type_id >= type_total) {
                report.Add("dxil.function.type",
                           "function declaration names undeclared type " + std::to_string(type_id));
            } else if (types[static_cast<size_t>(type_id)].code != 21u) {
                report.Add("dxil.function.type",
                           "function declaration type " + std::to_string(type_id) +
                               " is not a FUNCTION type");
            }
        }
    }

    // Constants.
    std::vector<ConstInfo> consts;
    uint64_t current_type = UINT64_MAX;
    for (const BcRecord& rec : records) {
        if (rec.block != 11u) continue;
        if (rec.code == 1u) {
            if (rec.fields.size() != 1u || rec.fields[0] >= type_total) {
                report.Add("dxil.constant.set_type",
                           "SETTYPE does not name a declared type");
                continue;
            }
            current_type = rec.fields[0];
            continue;
        }
        if (current_type == UINT64_MAX && rec.code != 1u) {
            report.Add("dxil.constant.type", "a constant record precedes every SETTYPE record");
            current_type = 0;
        }
        if (rec.code == 2u || rec.code == 3u) {
            if (!rec.fields.empty()) {
                report.Add("dxil.constant.operands", "a null or undef constant carries operands");
            }
            consts.push_back(ConstInfo{});
        } else if (rec.code == 4u || rec.code == 6u) {
            if (rec.fields.size() != 1u) {
                report.Add("dxil.constant.operands",
                           "an integer or float constant carries " +
                               std::to_string(rec.fields.size()) + " operands");
            }
            ConstInfo info;
            if (rec.code == 4u && !rec.fields.empty()) {
                info.is_int = true;
                const uint64_t raw = rec.fields[0];
                info.iv = (raw & 1ULL) != 0ULL ? -static_cast<int64_t>(raw >> 1)
                                                : static_cast<int64_t>(raw >> 1);
            }
            consts.push_back(std::move(info));
        } else if (rec.code == 7u) {
            ConstInfo info;
            info.agg = rec.fields;
            consts.push_back(std::move(info));
        } else {
            report.Add("dxil.constant.code",
                       "constant record code " + std::to_string(rec.code) +
                           " is not in the table");
        }
    }
    const uint64_t values_total = static_cast<uint64_t>(globals) + funcs + consts.size();
    for (const ConstInfo& info : consts) {
        for (uint64_t operand : info.agg) {
            if (operand >= values_total || operand < static_cast<uint64_t>(globals) + funcs) {
                report.Add("dxil.constant.aggregate",
                           "an aggregate constant names a value outside the constant range");
                break;
            }
        }
    }

    // Metadata records.
    std::vector<MdInfo> mds;
    std::vector<NamedMdInfo> named;
    uint64_t pending_name = UINT64_MAX;
    for (const BcRecord& rec : records) {
        if (rec.block != 15u) continue;
        if (rec.code == 1u) {
            MdInfo md;
            md.kind = MdInfo::Kind::String;
            for (uint64_t c : rec.fields) md.str.push_back(static_cast<char>(c & 0xFFu));
            mds.push_back(std::move(md));
        } else if (rec.code == 2u) {
            if (rec.fields.size() != 2u) {
                report.Add("dxil.metadata.value_operands",
                           "a VALUE metadata record does not carry two operands");
                mds.push_back(MdInfo{MdInfo::Kind::Value, {}, 0, 0, {}});
                continue;
            }
            if (rec.fields[0] >= type_total) {
                report.Add("dxil.metadata.value_type",
                           "a VALUE metadata record names an undeclared type");
            }
            if (rec.fields[1] >= values_total) {
                report.Add("dxil.metadata.value_id",
                           "a VALUE metadata record names value " +
                               std::to_string(rec.fields[1]) + " past the module's " +
                               std::to_string(values_total) + " values");
            }
            MdInfo md;
            md.kind = MdInfo::Kind::Value;
            md.ty = rec.fields[0];
            md.val = rec.fields[1];
            mds.push_back(std::move(md));
        } else if (rec.code == 3u) {
            for (uint64_t operand : rec.fields) {
                if (operand != 0 && operand - 1u >= mds.size()) {
                    report.Add("dxil.metadata.node_reference",
                               "a NODE operand names metadata id " +
                                   std::to_string(operand - 1u) +
                                   " past the records read so far");
                }
            }
            MdInfo md;
            md.kind = MdInfo::Kind::Node;
            md.ops = rec.fields;
            mds.push_back(std::move(md));
        } else if (rec.code == 4u) {
            MdInfo md;
            md.kind = MdInfo::Kind::String;
            for (uint64_t c : rec.fields) md.str.push_back(static_cast<char>(c & 0xFFu));
            if (md.str.empty()) {
                report.Add("dxil.metadata.name", "a metadata name record carries no name");
            }
            pending_name = mds.size();
            mds.push_back(std::move(md));
        } else if (rec.code == 10u) {
            if (pending_name == UINT64_MAX) {
                report.Add("dxil.metadata.named_node",
                           "a named node record follows no name record");
            } else {
                NamedMdInfo info;
                info.name = mds[static_cast<size_t>(pending_name)].str;
                info.operands = rec.fields;
                for (uint64_t operand : rec.fields) {
                    if (operand >= mds.size() || operand == pending_name) {
                        report.Add("dxil.metadata.named_node_reference",
                                   "named metadata '" + info.name + "' names metadata id " +
                                       std::to_string(operand) + " out of range");
                    }
                }
                named.push_back(std::move(info));
            }
            pending_name = UINT64_MAX;
        } else if (rec.code == 6u) {
            if (rec.fields.empty()) {
                report.Add("dxil.metadata.kind", "a metadata kind record carries no kind id");
            }
        } else {
            report.Add("dxil.metadata.code",
                       "metadata record code " + std::to_string(rec.code) +
                           " is not in the table");
        }
    }

    MdContext ctx;
    ctx.types = &types;
    ctx.consts = &consts;
    ctx.mds = &mds;
    ctx.named = &named;
    ctx.globals = globals;
    ctx.funcs = funcs;
    ctx.values_total = static_cast<uint32_t>(values_total);
    ctx.rep = &report;

    // dx.version and dx.valver, when present, are [1, minor] integer pairs.
    for (const char* name : {"dx.version", "dx.valver"}) {
        const NamedMdInfo* version = FindNamed(ctx, name);
        if (version == nullptr) continue;
        const MdInfo* node = version->operands.size() == 1u
                                 ? NodeMdAt(ctx, version->operands[0])
                                 : nullptr;
        int64_t major = 0;
        int64_t minor = 0;
        if (node == nullptr || node->ops.size() != 2u ||
            !IntMd(ctx, NodeOperand(*node, 0), &major) || major != 1 ||
            !IntMd(ctx, NodeOperand(*node, 1), &minor) || minor < 0) {
            report.Add("dxil.version",
                       std::string(name) + " is not a [1, minor] integer pair");
        }
    }

    // dx.shaderModel: one node [tag, 6, minor].
    bool is_library = false;
    const NamedMdInfo* model = FindNamed(ctx, "dx.shaderModel");
    if (model != nullptr) {
        const MdInfo* node =
            model->operands.size() == 1u ? NodeMdAt(ctx, model->operands[0]) : nullptr;
        int64_t major = 0;
        int64_t minor = 0;
        const std::string* tag =
            node != nullptr && node->ops.size() == 3u
                ? StringMd(ctx, NodeOperand(*node, 0))
                : nullptr;
        bool known_tag = false;
        if (tag != nullptr) {
            for (const char* known : kShaderModelTags) {
                if (*tag == known) {
                    known_tag = true;
                    is_library = std::string(known) == "lib";
                    break;
                }
            }
        }
        if (node == nullptr || node->ops.size() != 3u || !known_tag ||
            !IntMd(ctx, NodeOperand(*node, 1), &major) || major != 6 ||
            !IntMd(ctx, NodeOperand(*node, 2), &minor) || minor < 0 || minor > 9) {
            report.Add("dxil.shader_model", "dx.shaderModel is not [known tag, 6, 0..9]");
        }
    } else {
        report.Add("dxil.shader_model.missing", "the module states no dx.shaderModel table");
    }

    // dx.entryPoints.
    const NamedMdInfo* entry_points = FindNamed(ctx, "dx.entryPoints");
    if (entry_points == nullptr) {
        report.Add("dxil.entry_points.missing", "the module states no dx.entryPoints table");
    } else if (entry_points->operands.empty()) {
        report.Add("dxil.entry_points.empty", "dx.entryPoints carries no entry");
    } else {
        for (size_t i = 0; i < entry_points->operands.size(); ++i) {
            const MdInfo* entry = NodeMdAt(ctx, entry_points->operands[i]);
            if (entry == nullptr || entry->ops.size() != 5u) {
                report.Add("dxil.entry_points.operands",
                           "entry " + std::to_string(i) +
                               " is not a five-operand entry tuple");
                continue;
            }
            const uint64_t fn_id = NodeOperand(*entry, 0);
            if (fn_id == kNullMd) {
                // Only a library module entry names no function.
                if (!is_library) {
                    report.Add("dxil.entry_points.function",
                               "entry " + std::to_string(i) +
                                   " names no function in a non-library module");
                }
            } else if (!IsFunctionValue(ctx, MdAt(ctx, fn_id))) {
                report.Add("dxil.entry_points.function",
                           "entry " + std::to_string(i) +
                               " does not name a declared function value");
            }
            const std::string* name = StringMd(ctx, NodeOperand(*entry, 1));
            if (name == nullptr) {
                report.Add("dxil.entry_points.name",
                           "entry " + std::to_string(i) + " carries no name string");
            } else if (name->empty() && !is_library) {
                report.Add("dxil.entry_points.name",
                           "entry " + std::to_string(i) +
                               " carries an empty name in a non-library module");
            }
            const uint64_t sigs_id = NodeOperand(*entry, 2);
            if (sigs_id != kNullMd) {
                const MdInfo* sigs = NodeMdAt(ctx, sigs_id);
                if (sigs == nullptr || sigs->ops.size() != 3u) {
                    report.Add("dxil.entry_points.signatures",
                               "entry " + std::to_string(i) +
                                   " signature table is not three lists");
                } else {
                    static const char* const kLists[3] = {"inputs", "outputs", "patch"};
                    for (size_t s = 0; s < 3u; ++s) {
                        std::string where = "entry " + std::to_string(i) + " " + kLists[s];
                        CheckSignatureList(ctx, NodeOperand(*sigs, s), where.c_str());
                    }
                }
            }
            const uint64_t res_id = NodeOperand(*entry, 3);
            if (res_id != kNullMd) {
                CheckResourceTable(ctx, res_id,
                                   ("entry " + std::to_string(i) + " resources").c_str());
            }
            const uint64_t props_id = NodeOperand(*entry, 4);
            if (props_id != kNullMd) {
                CheckProperties(ctx, props_id,
                                ("entry " + std::to_string(i) + " properties").c_str());
            }
        }
    }
    // dx.resources at module level.
    const NamedMdInfo* resources = FindNamed(ctx, "dx.resources");
    if (resources != nullptr) {
        if (resources->operands.size() != 1u) {
            report.Add("dxil.resources.table",
                       "dx.resources does not name exactly one table node");
        } else {
            CheckResourceTable(ctx, resources->operands[0], "dx.resources");
        }
    }

    CheckTypeAnnotations(ctx);
    return report;
}

namespace {

// ---------------------------------------------------------------------------
// DXBC container tables

struct DxbcPart {
    std::string fourcc;
    uint32_t offset = 0;
    uint32_t payload_offset = 0;
    uint32_t payload_size = 0;
};

bool KnownDxilProgramType(uint16_t type) {
    return type <= 6u || type == 13u || type == 14u;
}

// The PSV0 stage table: 0 PS, 1 VS, 2 GS, 3 HS, 4 DS, 5 CS, 6 library,
// 7..12 the ray-tracing export kinds, 13 MS, 14 AS.  The stages the container
// builder writes are all inside this range.  0xFF is the sentinel a container
// with no stage of its own carries.
bool KnownPsv0Stage(uint8_t stage) {
    return stage <= 14u || stage == 0xFFu;
}

// The PSV0 stage byte and the DXIL program type token share the numbering for
// the stages the container builder writes (0 PS, 1 VS, 2 GS, 3 HS, 4 DS, 5 CS,
// 6 library, 13 MS, 14 AS).  A library module has no PSV0 stage of its own.
bool StageMatchesProgramType(uint8_t psv_stage, uint16_t program_type) {
    if (program_type == 6u) return true;
    if (psv_stage == 0xFFu) return true;
    return psv_stage == program_type;
}

struct DxilProgramHeader {
    bool readable = false;
    uint16_t program_type = 0;
    uint8_t major = 0;
    uint8_t minor = 0;
};

void CheckDxilProgramPart(const DxbcPart& part, const uint8_t* payload,
                          DxilProgramHeader* out, StructuralReport* rep) {
    if (part.payload_size < 24u) {
        rep->Add("dxil.program.header", "the DXIL part is shorter than its 24-byte header");
        return;
    }
    const uint32_t ver_token = ReadU32(payload);
    if (std::memcmp(payload + 8, "DXIL", 4) != 0) {
        rep->Add("dxil.program.magic", "the DXIL part header carries no DXIL tag");
        return;
    }
    const uint32_t version = ReadU32(payload + 12);
    const uint32_t offset = ReadU32(payload + 16);
    const uint32_t size = ReadU32(payload + 20);
    if (offset != 16u || static_cast<uint64_t>(offset) + size != part.payload_size - 8u ||
        size == 0u) {
        rep->Add("dxil.program.bitcode_bounds",
                 "the DXIL part's bitcode offset or size does not bound its payload");
    }
    out->readable = true;
    out->program_type = static_cast<uint16_t>(ver_token >> 16);
    out->major = static_cast<uint8_t>((ver_token >> 4) & 0xFu);
    out->minor = static_cast<uint8_t>(ver_token & 0xFu);
    (void)version;
    if (!KnownDxilProgramType(out->program_type)) {
        rep->Add("dxil.program.program_type",
                 "the DXIL part names program type " +
                     std::to_string(out->program_type));
    }
    if (out->major != 6u || out->minor > 9u) {
        rep->Add("dxil.program.shader_model",
                 "the DXIL part names shader model " + std::to_string(out->major) + "." +
                     std::to_string(out->minor));
    }
}

void CheckPsv0Part(const DxbcPart& part, const uint8_t* payload, uint8_t* stage_out,
                   StructuralReport* rep) {
    *stage_out = 0xFFu;
    if (part.payload_size < 8u) {
        rep->Add("dxbc.psv0.size", "the PSV0 part is shorter than its size word and info header");
        return;
    }
    const uint32_t info_size = ReadU32(payload);
    if (info_size < 32u || info_size > 256u || 4u + info_size > part.payload_size) {
        rep->Add("dxbc.psv0.info_size",
                 "the PSV0 info size " + std::to_string(info_size) +
                     " does not fit the part");
        return;
    }
    *stage_out = payload[4u + 24u];
    if (!KnownPsv0Stage(*stage_out)) {
        rep->Add("dxbc.psv0.stage",
                 "the PSV0 stage byte " + std::to_string(*stage_out) + " is outside the table");
    }
}

struct ProgressRow {
    uint32_t tag;
    const char* name;
};

constexpr ProgressRow kCacheEntryTags[] = {
    {0x41u, "binding"}, {0x42u, "kind"}, {0x43u, "digest"}};

const char* CacheEntryTagName(uint32_t tag) {
    for (const ProgressRow& row : kCacheEntryTags) {
        if (row.tag == tag) return row.name;
    }
    return nullptr;
}

struct CacheBindingKindRow {
    uint32_t kind;
    const char* name;
    uint8_t cls;  // 1 SRV, 2 CBV, 3 sampler
};

constexpr CacheBindingKindRow kCacheBindingKinds[] = {
    {0x0300u, "srv", 1},
    {0x0302u, "cbv", 2},
    {0x0401u, "sampler", 3},
};

const CacheBindingKindRow* FindCacheBindingKind(uint32_t kind) {
    for (const CacheBindingKindRow& row : kCacheBindingKinds) {
        if (row.kind == kind) return &row;
    }
    return nullptr;
}

}  // namespace

StructuralReport ValidateDxbcContainerStructure(const std::vector<uint8_t>& container) {
    StructuralReport report;
    if (container.size() < 32u) {
        report.Add("dxbc.header.size", "the container is shorter than its 32-byte header");
        return report;
    }
    if (std::memcmp(container.data(), "DXBC", 4) != 0) {
        report.Add("dxbc.header.magic", "the container does not open with DXBC");
        return report;
    }
    const uint32_t total = ReadU32(container.data() + 24);
    if (total != container.size()) {
        report.Add("dxbc.header.total",
                   "the length word names " + std::to_string(total) + " bytes, the buffer holds " +
                       std::to_string(container.size()));
    }
    const uint32_t count = ReadU32(container.data() + 28);
    if (count == 0u || count > 256u) {
        report.Add("dxbc.header.part_count",
                   "the container states " + std::to_string(count) + " parts");
        return report;
    }
    const size_t table_end = 32ull + static_cast<size_t>(count) * 4ull;
    if (table_end > container.size()) {
        report.Add("dxbc.part_table.bounds", "the part offset table reaches past the container");
        return report;
    }
    std::vector<DxbcPart> parts;
    bool have_dxil = false;
    bool have_sm5 = false;
    bool have_psv0 = false;
    bool have_rdat = false;
    DxilProgramHeader dxil;
    uint8_t psv_stage = 0xFFu;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t off = ReadU32(container.data() + 32u + i * 4u);
        if (static_cast<uint64_t>(off) + 8ull > container.size()) {
            report.Add("dxbc.part.bounds",
                       "part " + std::to_string(i) + " at " + std::to_string(off) +
                           " carries no header inside the container");
            continue;
        }
        DxbcPart part;
        part.offset = off;
        part.fourcc.assign(reinterpret_cast<const char*>(container.data() + off), 4u);
        part.payload_offset = off + 8u;
        part.payload_size = ReadU32(container.data() + off + 4u);
        for (char c : part.fourcc) {
            if (c < 0x20 || c > 0x7E) {
                report.Add("dxbc.part.fourcc",
                           "part " + std::to_string(i) + " carries a non-printable FourCC");
                break;
            }
        }
        if (static_cast<uint64_t>(part.payload_offset) + part.payload_size > container.size()) {
            report.Add("dxbc.part.bounds",
                       "part " + std::to_string(i) + " ('" + part.fourcc +
                           "') reaches past the container");
            continue;
        }
        const uint64_t range_end = static_cast<uint64_t>(part.payload_offset) + part.payload_size;
        if (off < table_end && range_end > 32ull) {
            report.Add("dxbc.part.overlap",
                       "part " + std::to_string(i) + " ('" + part.fourcc +
                           "') overlaps the part offset table");
        }
        for (const DxbcPart& seen : parts) {
            const uint64_t seen_end =
                static_cast<uint64_t>(seen.payload_offset) + seen.payload_size;
            if (off < seen_end && range_end > seen.offset) {
                report.Add("dxbc.part.overlap",
                           "part " + std::to_string(i) + " ('" + part.fourcc +
                               "') overlaps part '" + seen.fourcc + "'");
            }
            if (seen.fourcc == part.fourcc) {
                report.Add("dxbc.part.duplicate",
                           "part '" + part.fourcc + "' appears more than once");
            }
        }
        // An unknown FourCC is tolerated: the console's private chunks are
        // carried through and stripped later, and a validator that refused them
        // would refuse every console container.
        if (part.fourcc == "DXIL" && !have_dxil) {
            have_dxil = true;
            CheckDxilProgramPart(part, container.data() + part.payload_offset, &dxil,
                                 &report);
        } else if ((part.fourcc == "SHDR" || part.fourcc == "SHEX") && !have_sm5) {
            have_sm5 = true;
        }
        if (part.fourcc == "PSV0") {
            have_psv0 = true;
            CheckPsv0Part(part, container.data() + part.payload_offset, &psv_stage, &report);
        }
        if (part.fourcc == "RDAT") have_rdat = true;
        parts.push_back(std::move(part));
    }
    if (!have_dxil && !have_sm5) {
        report.Add("dxbc.part.code_missing", "the container carries no DXIL or SM5 code part");
    }
    if (have_dxil) {
        if (!have_psv0) {
            report.Add("dxbc.part.psv0_required", "a DXIL container carries no PSV0 part");
        }
        if (dxil.readable && dxil.program_type == 6u && !have_rdat) {
            report.Add("dxbc.part.rdat_required", "a library module carries no RDAT part");
        }
        if (dxil.readable && have_psv0 && psv_stage != 0xFFu &&
            !StageMatchesProgramType(psv_stage, dxil.program_type)) {
            report.Add("dxbc.psv0.stage_mismatch",
                       "the PSV0 stage byte " + std::to_string(psv_stage) +
                           " does not match the DXIL program type " +
                           std::to_string(dxil.program_type));
        }
    }
    return report;
}

StructuralReport ValidatePipelineCacheStageMetadataStructure(const uint8_t* rows,
                                                             size_t bytes) {
    StructuralReport report;
    if (rows == nullptr || bytes < 48u || (bytes % 16u) != 0u) {
        report.Add("cache.meta.shape",
                   "the stage metadata is not a non-empty whole number of rows");
        return report;
    }
    const uint32_t header_tag = ReadU32(rows);
    const uint32_t header_w1 = ReadU32(rows + 4);
    if (header_tag != 2u) {
        report.Add("cache.meta.header_tag",
                   "the header row tag is " + std::to_string(header_tag) + " not 2");
    }
    if (header_w1 != bytes - 12u) {
        report.Add("cache.meta.header_size",
                   "the header size word names " + std::to_string(header_w1) +
                       " bytes, the block holds " + std::to_string(bytes - 12u));
    }
    struct DeclaredBinding {
        uint32_t kind = 0;
        uint8_t cls = 0;
        uint32_t reg = 0;
    };
    std::vector<DeclaredBinding> declared;
    bool digest_seen = false;
    for (size_t at = 16u; at < bytes; at += 32u) {
        if (at + 32u > bytes) {
            report.Add("cache.meta.entry_alignment",
                       "an entry at " + std::to_string(at) +
                           " is cut short before its 32 bytes");
            break;
        }
        const uint32_t tag = ReadU32(rows + at);
        const uint32_t w1 = ReadU32(rows + at + 4);
        const uint32_t w2 = ReadU32(rows + at + 8);
        const uint32_t w3 = ReadU32(rows + at + 12);
        if (tag == 0x43u) {
            digest_seen = true;
            const size_t trailer = at + 32u;
            if (trailer < bytes) {
                if (trailer + 4u <= bytes && std::memcmp(rows + trailer, "DXBC", 4) == 0) {
                    if (trailer + 28u > bytes) {
                        report.Add("cache.meta.signature_truncated",
                                   "the embedded root signature carries no length word");
                    } else {
                        const uint32_t sig_size = ReadU32(rows + trailer + 24u);
                        if (sig_size < 32u || trailer + sig_size > bytes) {
                            report.Add("cache.meta.signature_bounds",
                                       "the embedded root signature length " +
                                           std::to_string(sig_size) +
                                           " does not fit the block");
                        } else {
                            const std::vector<uint8_t> signature(
                                rows + trailer, rows + trailer + sig_size);
                            const StructuralReport sub =
                                ValidateDxbcContainerStructure(signature);
                            for (const StructuralFinding& finding : sub.findings) {
                                report.Add(finding.rule.c_str(),
                                           "embedded root signature: " + finding.detail);
                            }
                        }
                    }
                } else {
                    for (size_t rest = trailer; rest < bytes; ++rest) {
                        if (rows[rest] != 0u) {
                            report.Add("cache.meta.trailing_bytes",
                                       "bytes past the digest row are neither zero padding "
                                       "nor a DXBC root signature");
                            break;
                        }
                    }
                }
            }
            break;
        }
        if (tag == 0x41u) {
            if (w1 == 0x0002u) continue;  // root-constant row, no descriptor binding
            const CacheBindingKindRow* kind = FindCacheBindingKind(w1);
            if (kind == nullptr) {
                report.Add("cache.meta.binding_kind",
                           "binding row at " + std::to_string(at) + " states kind " +
                               std::to_string(w1));
                continue;
            }
            if (kind->cls != 3u) {
                const uint32_t tail_size = ReadU32(rows + at + 20u) & 0xFFu;
                if (tail_size != 4u && tail_size != 8u) {
                    report.Add("cache.meta.descriptor_size",
                               "binding row at " + std::to_string(at) +
                                   " states descriptor size " + std::to_string(tail_size));
                }
            }
            bool duplicate = false;
            for (const DeclaredBinding& seen : declared) {
                if (seen.kind == w1 && seen.reg == w3) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) {
                report.Add("cache.meta.duplicate_binding",
                           "binding row at " + std::to_string(at) +
                               " names one register and class twice");
            }
            declared.push_back(DeclaredBinding{w1, kind->cls, w3});
            continue;
        }
        if (tag == 0x42u) {
            const uint32_t kind_type = (w2 >> 16) & 0xFFu;
            if (FindResourceKind(static_cast<int64_t>(kind_type)) == nullptr) {
                report.Add("cache.meta.kind_type",
                           "kind row at " + std::to_string(at) + " states resource kind " +
                               std::to_string(kind_type));
                continue;
            }
            const bool names_cbv = kind_type == 13u;
            bool matched = false;
            for (const DeclaredBinding& seen : declared) {
                if (seen.reg != w3 || seen.cls == 3u) continue;
                if (names_cbv != (seen.cls == 2u)) continue;
                matched = true;
                break;
            }
            if (!matched && kind_type != 14u) {
                report.Add("cache.meta.kind_row",
                           "kind row at " + std::to_string(at) +
                               " names no declared binding");
            }
            continue;
        }
        const char* tag_name = CacheEntryTagName(tag);
        report.Add("cache.meta.entry_tag",
                   "entry at " + std::to_string(at) + " carries tag " +
                       std::to_string(tag) + (tag_name != nullptr ? tag_name : " outside the table"));
    }
    if (!digest_seen) {
        report.Add("cache.meta.digest_missing", "the block carries no digest row");
    }
    return report;
}

StructuralReport ValidatePipelineCacheInputSignatureStructure(const uint8_t* data,
                                                              size_t bytes) {
    StructuralReport report;
    if (data == nullptr || bytes < 80u) {
        report.Add("cache.input.header_size",
                   "the input-signature blob is shorter than its 80-byte header");
        return report;
    }
    const uint32_t count_from_end = ReadU32(data + 0x38u);
    const uint32_t count = ReadU32(data + 0x4Cu);
    if (count > bytes) {
        report.Add("cache.input.count",
                   "the element count " + std::to_string(count) +
                       " names more elements than the blob has bytes");
        return report;
    }
    if (0x50ull + 8ull * count > bytes) {
        report.Add("cache.input.count_bounds",
                   "the element list reaches past the blob");
        return report;
    }
    size_t at = 0x50u;
    for (uint32_t e = 0; e < count; ++e) {
        if (at + 4u > bytes) {
            report.Add("cache.input.element_bounds",
                       "element " + std::to_string(e) + " starts past the blob");
            return report;
        }
        const uint32_t name_len = ReadU32(data + at);
        if (name_len == 0u || name_len > 64u) {
            report.Add("cache.input.name_length",
                       "element " + std::to_string(e) + " states name length " +
                           std::to_string(name_len));
            return report;
        }
        if (static_cast<uint64_t>(at) + 4ull + name_len + 24ull > bytes) {
            report.Add("cache.input.name_bounds",
                       "element " + std::to_string(e) + " runs past the blob");
            return report;
        }
        bool any_char = false;
        for (uint32_t i = 0; i < name_len; ++i) {
            if (data[at + 4u + i] != 0u) {
                any_char = true;
                break;
            }
        }
        if (!any_char) {
            report.Add("cache.input.name_empty",
                       "element " + std::to_string(e) + " carries an empty name");
        }
        const uint8_t* tail = data + at + 4u + name_len;
        const uint32_t format = ReadU32(tail + 4u);
        if (format == 0u || format > 190u) {
            report.Add("cache.input.format",
                       "element " + std::to_string(e) + " states format word " +
                           std::to_string(format));
        }
        at += 4u + name_len + 24u;
    }
    if (static_cast<uint64_t>(count_from_end) + 76ull != at) {
        report.Add("cache.input.size_word",
                   "the size word " + std::to_string(count_from_end) +
                       " lands the walk at " + std::to_string(count_from_end + 76ull) +
                       ", the element list ends at " + std::to_string(at));
    }
    return report;
}

// Issue #831: the fixed-function block's structural rules.  The block is a
// plain little-endian word table; the header names the block, its size, its
// version and which state groups the words carry.  A block that fails a rule
// here still reaches the decoder under the default diagnose policy, which
// applies its own strict header checks and keeps the defaults when they fail.
StructuralReport ValidatePipelineCacheFixedFunctionStructure(const uint8_t* data,
                                                              size_t bytes) {
    StructuralReport report;
    if (data == nullptr || bytes < kCacheFixedFunctionHeaderBytes ||
        bytes > kCacheFixedFunctionMaxBytes || (bytes % 4u) != 0u) {
        report.Add("cache.fx.shape",
                   "the fixed-function block holds " + std::to_string(bytes) +
                       " bytes, not a whole number of words between 16 and 1024");
        return report;
    }
    const uint32_t tag = ReadU32(data);
    const uint32_t declared_size = ReadU32(data + 4u);
    const uint32_t version = ReadU32(data + 8u);
    const uint32_t group_mask = ReadU32(data + 12u);
    if (tag != kCacheFixedFunctionTag) {
        report.Add("cache.fx.tag",
                   "the fixed-function header tag word reads " + std::to_string(tag) +
                       ", not the block's tag");
    }
    if (declared_size != bytes) {
        report.Add("cache.fx.size",
                   "the fixed-function header size word names " +
                       std::to_string(declared_size) + " bytes, the block holds " +
                       std::to_string(bytes));
    }
    if (version != kCacheFixedFunctionVersion) {
        report.Add("cache.fx.version",
                   "the fixed-function header version word reads " +
                       std::to_string(version));
    }
    if ((group_mask & ~kCacheFixedFunctionGroupMask) != 0u) {
        report.Add("cache.fx.group_mask",
                   "the fixed-function group mask " + std::to_string(group_mask) +
                       " sets a bit outside the six defined groups");
    }
    struct GroupSpan {
        uint32_t bit;
        const char* name;
        size_t end;
    };
    const GroupSpan groups[] = {
        {kCacheFixedFunctionGroupRasterizer, "rasterizer", kCacheFixedFunctionDepthStencilOffset},
        {kCacheFixedFunctionGroupDepthStencil, "depth-stencil",
         kCacheFixedFunctionBlendOffset},
        {kCacheFixedFunctionGroupBlend, "blend", kCacheFixedFunctionRenderTargetsOffset},
        {kCacheFixedFunctionGroupRenderTargets, "render-targets",
         kCacheFixedFunctionSampleOffset},
        {kCacheFixedFunctionGroupSample, "sample", kCacheFixedFunctionTopologyOffset},
        {kCacheFixedFunctionGroupTopology, "topology", kCacheFixedFunctionBytes},
    };
    for (const GroupSpan& group : groups) {
        if ((group_mask & group.bit) != 0u && bytes < group.end) {
            report.Add("cache.fx.group_bounds",
                       std::string("the ") + group.name + " group ends at " +
                           std::to_string(group.end) + ", the block ends at " +
                           std::to_string(bytes));
        }
    }
    return report;
}

}  // namespace blackwall::gpu
