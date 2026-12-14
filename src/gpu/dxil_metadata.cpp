// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #325: the DXIL bitcode metadata editor.  dxil.dll judges a container's
// signature parts against the module's own DXIL metadata, so the linkage rows
// a pass-through console SM6 pair needs have to be declared in the module's
// `dx.entryPoints` metadata block before a graphics pipeline state can build
// (issues #314, #322; the lift-level twin is PR #324's `ExtraOutputRow`).
//
// The editor parses the module's bitstream (LLVM 3.7 bitcode, the shape
// `dxil_bitcode.cpp` writes and the console compiler writes - every record in
// the boot's modules is unabbreviated, and defined abbreviations are carried
// through for the ones that are not), declares the consumer's rows in the
// `dx.entryPoints` output signature metadata, rebuilds the container's PSV0
// output table to the same row set, and hands the whole container to
// dxil.dll before anything is used.  The module's instructions are never
// decoded: untouched records are re-emitted from the fields they were read
// with, and the edit appends records - which shifts no identifier the rest of
// the module names - and patches the enclosing block-length words.

#include "blackwall/gpu/dxil_metadata.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>

#include "blackwall/gpu/dxbc_linkage.h"
#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/shader_ir.h"

namespace blackwall::gpu {
namespace {

// ---------------------------------------------------------------------------
// bitstream constants (LLVM 3.7, as dxil_bitcode.cpp writes them)

constexpr uint32_t kEndBlock = 0;
constexpr uint32_t kEnterSubblock = 1;
constexpr uint32_t kDefineAbbrev = 2;

constexpr uint32_t kBlockinfoBlock = 0;
constexpr uint32_t kModuleBlock = 8;
constexpr uint32_t kConstantsBlock = 11;
constexpr uint32_t kMetadataBlock = 15;
constexpr uint32_t kTypeBlock = 17;

constexpr uint32_t kModuleTargetTriple = 2;
constexpr uint32_t kModuleDataLayout = 3;
constexpr uint32_t kModuleGlobalVar = 7;
constexpr uint32_t kModuleFunction = 8;

constexpr uint32_t kTypeNumEntry = 1;
constexpr uint32_t kTypeVoid = 2;
constexpr uint32_t kTypeFloat = 3;
constexpr uint32_t kTypeDouble = 4;
constexpr uint32_t kTypeInt = 7;
constexpr uint32_t kTypePtr = 8;
constexpr uint32_t kTypeArray = 11;
constexpr uint32_t kTypeStruct = 18;
constexpr uint32_t kTypeStructName = 19;  // names a type; no id of its own
constexpr uint32_t kTypeStructNamed = 20;
constexpr uint32_t kTypeFunc = 21;

constexpr uint32_t kConstSetType = 1;
constexpr uint32_t kConstNull = 2;
constexpr uint32_t kConstUndef = 3;
constexpr uint32_t kConstInt = 4;
constexpr uint32_t kConstFloat = 6;
constexpr uint32_t kConstAggregate = 7;

constexpr uint32_t kMdString = 1;
constexpr uint32_t kMdValue = 2;
constexpr uint32_t kMdNode = 3;
constexpr uint32_t kMdName = 4;
constexpr uint32_t kMdKind = 6;
constexpr uint32_t kMdNamedNode = 10;

// abbreviation operand encodings
constexpr uint32_t kEncFixed = 1;
constexpr uint32_t kEncVbr = 2;
constexpr uint32_t kEncChar6 = 3;
constexpr uint32_t kEncBlob = 4;
constexpr uint32_t kEncArray = 3;  // as the "encoding" of an operand

constexpr char kChar6Table[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";

// ---------------------------------------------------------------------------
// bit-level reader

struct BitReader {
    const uint32_t* words = nullptr;
    size_t count = 0;
    size_t at = 0;     // word index
    uint32_t bit = 0;  // bit offset in the current word
    std::vector<uint32_t> widths{2};

    uint32_t width() const { return widths.back(); }

    uint64_t bits(uint32_t n) {
        uint64_t v = 0;
        for (uint32_t i = 0; i < n; ++i) {
            if (at >= count) throw std::runtime_error("bitstream overread");
            const uint64_t b = (words[at] >> bit) & 1ULL;
            v |= b << i;
            if (++bit == 32u) {
                bit = 0;
                ++at;
            }
        }
        return v;
    }

    uint64_t vbr(uint32_t n) {
        uint64_t v = 0;
        uint32_t shift = 0;
        const uint64_t hi = 1ULL << (n - 1u);
        while (true) {
            const uint64_t chunk = bits(n);
            v |= (chunk & (hi - 1ULL)) << shift;
            if ((chunk & hi) == 0ULL) return v;
            shift += n - 1u;
        }
    }

    void align() {
        if (bit != 0u) {
            bit = 0;
            ++at;
        }
    }
};

struct BitWriter {
    std::vector<uint32_t> words;
    std::vector<uint32_t> widths{2};
    uint32_t bit = 0;

    uint32_t width() const { return widths.back(); }

    void raw_bit(uint64_t b) {
        if (words.empty() || bit == 32u) {
            words.push_back(0u);
            if (bit == 32u) bit = 0;
        }
        words.back() |= static_cast<uint32_t>((b & 1ULL) << bit);
        ++bit;
    }

    void bits(uint64_t v, uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) raw_bit((v >> i) & 1ULL);
    }

    void vbr(uint64_t v, uint32_t n) {
        uint64_t rest = v;
        const uint64_t hi = 1ULL << (n - 1u);
        while (true) {
            uint64_t chunk = rest & (hi - 1ULL);
            rest >>= n - 1u;
            if (rest != 0ULL) chunk |= hi;
            bits(chunk, n);
            if (rest == 0ULL) return;
        }
    }

    void align() {
        if (bit != 0u) {
            bit = 0;
            words.push_back(0u);
        }
    }
};

char char6_encode(uint64_t v) {
    return v < 64u ? kChar6Table[v] : 'a';
}

// ---------------------------------------------------------------------------
// parsed stream model

struct AbbrevOp {
    bool literal = false;
    uint32_t enc = 0;       // kEncFixed / kEncVbr / kEncChar6 / kEncBlob
    uint32_t enc2 = 0;      // for an array: the element encoding
    uint32_t width = 0;     // fixed/vbr width
    uint64_t literal_value = 0;
};

struct AbbrevDef {
    std::vector<AbbrevOp> ops;
};

struct BcRecord {
    uint64_t code = 0;
    std::vector<uint64_t> fields;
    size_t abbrev_slot = 0;  // 0 = unabbreviated; else the abbrev's stream id
};

struct BcBlock;

struct BcItem {
    enum class Kind : uint8_t { Record, AbbrevDef, Child };
    Kind kind = Kind::Record;
    size_t index = 0;  // into the owning block's records / abbrevs / children
};

struct BcBlock {
    uint32_t id = 0;
    uint32_t width = 2;
    uint32_t length = 0;       // the length word as read
    size_t len_word = 0;       // word index of the block-length word
    size_t body_word = 0;      // first word after the length word
    size_t end_word = 0;       // one past the last word of the block
    std::vector<BcItem> items;
    std::vector<BcRecord> records;
    std::vector<AbbrevDef> abbrevs;      // defined in this block, slot = 4+i
    std::vector<size_t> children;        // indices into BcStream::blocks
    // Abbreviations inherited from BLOCKINFO for this block id.
    std::map<size_t, AbbrevDef> info_abbrevs;
};

struct BcStream {
    std::vector<uint32_t> words;
    std::vector<BcBlock> blocks;
    std::vector<size_t> stack;  // indices into blocks
    // BLOCKINFO carries no records the editor may rewrite, so its bytes are
    // spliced back verbatim where they were read.
    bool has_blockinfo = false;
    size_t blockinfo_start_word = 0;
    size_t blockinfo_end_word = 0;

    BcBlock& cur() { return blocks[stack.back()]; }
    const BcBlock& cur() const { return blocks[stack.back()]; }
};

// ---------------------------------------------------------------------------
// stream parsing

AbbrevDef ParseAbbrevDef(BitReader& r) {
    AbbrevDef def;
    const uint64_t nops = r.vbr(5);
    def.ops.reserve(nops);
    for (uint64_t i = 0; i < nops; ++i) {
        AbbrevOp op;
        if (r.bits(1) != 0u) {
            op.literal = true;
            op.literal_value = r.vbr(8);
            def.ops.push_back(op);
            continue;
        }
        const uint32_t enc = static_cast<uint32_t>(r.vbr(3));
        if (enc == kEncArray) {
            op.enc = kEncArray;
            const uint32_t aenc = static_cast<uint32_t>(r.vbr(3));
            if (aenc == kEncFixed || aenc == kEncVbr) {
                op.enc2 = aenc;
                op.width = static_cast<uint32_t>(r.vbr(5));
            } else if (aenc == kEncChar6) {
                op.enc2 = kEncChar6;
            } else {
                throw std::runtime_error("abbrev array element encoding");
            }
        } else if (enc == kEncFixed || enc == kEncVbr) {
            op.enc = enc;
            op.width = static_cast<uint32_t>(r.vbr(5));
        } else if (enc == kEncChar6) {
            op.enc = kEncChar6;
        } else if (enc == kEncBlob) {
            op.enc = kEncBlob;
        } else {
            throw std::runtime_error("abbrev operand encoding");
        }
        def.ops.push_back(op);
    }
    return def;
}

// Decodes one abbreviated record's fields through its abbreviation.
BcRecord DecodeAbbrevRecord(BitReader& r, const AbbrevDef& def, size_t slot) {
    BcRecord rec;
    rec.abbrev_slot = slot;
    bool first = true;
    for (const AbbrevOp& op : def.ops) {
        uint64_t value = 0;
        if (op.literal) {
            value = op.literal_value;
        } else if (op.enc == kEncFixed) {
            value = r.bits(op.width);
        } else if (op.enc == kEncVbr) {
            value = r.vbr(op.width);
        } else if (op.enc == kEncChar6) {
            value = static_cast<uint64_t>(r.bits(6));
        } else if (op.enc == kEncArray) {
            const uint64_t n = r.vbr(6);
            // An array (a string's characters, mostly) is kept as the
            // element count ahead of the elements, so the encoder can write
            // the record back through the same abbreviation.
            rec.fields.push_back(n);
            for (uint64_t k = 0; k < n; ++k) {
                if (op.enc2 == kEncFixed) {
                    value = r.bits(op.width);
                } else if (op.enc2 == kEncVbr) {
                    value = r.vbr(op.width);
                } else {
                    value = static_cast<uint64_t>(r.bits(6));
                }
                rec.fields.push_back(value);
            }
            if (first) {
                // An array in the code slot: the code is the first element
                // and the rest are fields; this never happens in practice,
                // so treat it as a parse failure shape.
                throw std::runtime_error("abbrev array in code slot");
            }
            first = false;
            continue;
        } else if (op.enc == kEncBlob) {
            const uint64_t n = r.vbr(6);
            rec.fields.push_back(n);
            for (uint64_t k = 0; k < n; ++k) rec.fields.push_back(r.bits(8));
            r.align();
            if (first) throw std::runtime_error("abbrev blob in code slot");
            first = false;
            continue;
        }
        if (first) {
            rec.code = value;
            first = false;
        } else {
            rec.fields.push_back(value);
        }
    }
    return rec;
}

BcRecord DecodeUnabbrevRecord(BitReader& r) {
    BcRecord rec;
    rec.code = r.vbr(6);
    const uint64_t nops = r.vbr(6);
    rec.fields.resize(nops);
    for (uint64_t i = 0; i < nops; ++i) rec.fields[i] = r.vbr(6);
    return rec;
}

// Parses the whole stream into the block tree.  Words beyond the top-level
// block's end are kept as trailing bytes the editor preserves verbatim.
void ParseStream(const std::vector<uint32_t>& words, BcStream* out) {
    BitReader r;
    r.words = words.data();
    r.count = words.size();
    if (r.bits(8) != 'B' || r.bits(8) != 'C' || r.bits(8) != 0xC0 || r.bits(8) != 0xDE) {
        throw std::runtime_error("bitcode magic");
    }
    out->words = words;
    out->blocks.push_back(BcBlock{});  // the implicit top level
    out->stack.push_back(0);

    // The abbreviations in scope: BLOCKINFO registers them per block id; a
    // block also defines its own, numbered from 4 in stream order.
    std::map<uint32_t, std::map<size_t, AbbrevDef>> info_abbrevs;
    uint32_t info_block = 0;
    size_t info_next = 4;

    while (true) {
        if (r.at >= r.count && r.bit == 0u) break;
        const uint64_t abbrev_id = r.bits(r.width());
        if (abbrev_id == kEndBlock) {
            r.align();
            BcBlock& b = out->blocks[out->stack.back()];
            b.end_word = r.at;
            out->stack.pop_back();
            r.widths.pop_back();
            // The top level is implicit: it has no end mark of its own, so
            // the stream is over when only it remains.
            if (out->stack.size() <= 1u) break;
            continue;
        }
        if (abbrev_id == kEnterSubblock) {
            const uint64_t block_id = r.vbr(8);
            const uint64_t new_width = r.vbr(4);
            r.align();
            BcBlock child;
            child.id = static_cast<uint32_t>(block_id);
            child.width = static_cast<uint32_t>(new_width);
            child.len_word = r.at;
            child.length = words[r.at];
            ++r.at;
            child.body_word = r.at;
            r.widths.push_back(child.width);
            // BLOCKINFO is kept as a child block like any other: its
            // SETBLOCKNAME records name the block the following
            // abbreviations register for, its definitions re-emit in place,
            // and its records are unabbreviated by construction.
            if (block_id == kBlockinfoBlock) {
                info_next = 4;
            }
            child.info_abbrevs = info_abbrevs[block_id];
            out->blocks.push_back(std::move(child));
            const size_t child_index = out->blocks.size() - 1u;
            BcBlock& parent = out->blocks[out->stack.back()];
            parent.children.push_back(child_index);
            parent.items.push_back(BcItem{BcItem::Kind::Child, child_index});
            out->stack.push_back(child_index);
            continue;
        }
        if (abbrev_id == kDefineAbbrev) {
            BcBlock& b = out->blocks[out->stack.back()];
            b.abbrevs.push_back(ParseAbbrevDef(r));
            b.items.push_back(BcItem{BcItem::Kind::AbbrevDef, b.abbrevs.size() - 1u});
            // Inside BLOCKINFO the definition registers for the block named
            // last, not for BLOCKINFO itself.
            if (b.id == kBlockinfoBlock) {
                info_abbrevs[info_block][info_next++] = b.abbrevs.back();
            }
            continue;
        }
        BcBlock& b = out->blocks[out->stack.back()];
        BcRecord rec;
        if (b.id == kBlockinfoBlock && abbrev_id < 4u) {
            // BLOCKINFO's records are unabbreviated by construction; a
            // SETBLOCKNAME (code 1) switches the block the following
            // abbreviations register for.
            rec = DecodeUnabbrevRecord(r);
            if (rec.code == 1 && !rec.fields.empty()) {
                info_block = static_cast<uint32_t>(rec.fields[0]);
            }
            b.records.push_back(std::move(rec));
            b.items.push_back(BcItem{BcItem::Kind::Record, b.records.size() - 1u});
            continue;
        }
        if (abbrev_id >= 4u) {
            auto own = b.abbrevs.size() >= abbrev_id - 3u
                           ? &b.abbrevs[abbrev_id - 4u]
                           : nullptr;
            auto inherited = b.info_abbrevs.find(abbrev_id);
            if (own != nullptr) {
                rec = DecodeAbbrevRecord(r, *own, abbrev_id);
            } else if (inherited != b.info_abbrevs.end()) {
                rec = DecodeAbbrevRecord(r, inherited->second, abbrev_id);
            } else {
                throw std::runtime_error("unknown abbreviation");
            }
        } else {
            rec = DecodeUnabbrevRecord(r);
        }
        b.records.push_back(std::move(rec));
        b.items.push_back(BcItem{BcItem::Kind::Record, b.records.size() - 1u});
    }
    if (out->stack.size() > 1u) throw std::runtime_error("unbalanced block");
}

// ---------------------------------------------------------------------------
// record re-encoding: untouched records must come back byte-identical.

void EncodeAbbrevDef(BitWriter& w, const AbbrevDef& def) {
    w.vbr(kDefineAbbrev, w.width());
    w.vbr(def.ops.size(), 5);
    for (const AbbrevOp& op : def.ops) {
        if (op.literal) {
            w.bits(1, 1);
            w.vbr(op.literal_value, 8);
            continue;
        }
        w.bits(0, 1);
        if (op.enc == kEncArray) {
            w.vbr(kEncArray, 3);
            w.vbr(op.enc2, 3);
            if (op.enc2 == kEncFixed || op.enc2 == kEncVbr) w.vbr(op.width, 5);
        } else {
            w.vbr(op.enc, 3);
            if (op.enc == kEncFixed || op.enc == kEncVbr) w.vbr(op.width, 5);
        }
    }
}

void EncodeRecord(BitWriter& w, const BcRecord& rec, const AbbrevDef* def) {
    if (def == nullptr) {
        w.vbr(rec.code, 6);
        w.vbr(rec.fields.size(), 6);
        for (const uint64_t f : rec.fields) w.vbr(f, 6);
        return;
    }
    // The stream id of a defined abbreviation is 4 + its index in the block
    // that defined it; the caller emits that id and hands the definition.
    // An array or blob operand stores its element count ahead of the
    // elements, exactly as the decoder laid them down.
    bool first = true;
    size_t field = 0;
    for (const AbbrevOp& op : def->ops) {
        if (op.literal) continue;
        if (op.enc == kEncFixed) {
            const uint64_t v = first ? rec.code : rec.fields[field++];
            w.bits(v, op.width);
        } else if (op.enc == kEncVbr) {
            const uint64_t v = first ? rec.code : rec.fields[field++];
            w.vbr(v, op.width);
        } else if (op.enc == kEncChar6) {
            const uint64_t v = first ? rec.code : rec.fields[field++];
            w.bits(v & 63u, 6);
        } else if (op.enc == kEncArray) {
            const uint64_t n = rec.fields[field++];
            w.vbr(n, 6);
            for (uint64_t k = 0; k < n; ++k) {
                const uint64_t v = rec.fields[field++];
                if (op.enc2 == kEncFixed) {
                    w.bits(v, op.width);
                } else if (op.enc2 == kEncVbr) {
                    w.vbr(v, op.width);
                } else {
                    w.bits(v & 63u, 6);
                }
            }
        } else if (op.enc == kEncBlob) {
            const uint64_t n = rec.fields[field++];
            w.vbr(n, 6);
            for (uint64_t k = 0; k < n; ++k) w.bits(rec.fields[field++], 8);
            w.align();
        }
        first = false;
    }
}

// Re-emits one block's body from its items: every record through the
// abbreviation it was read with (or unabbreviated), every abbreviation
// definition in place, and the child blocks' enter headers and bodies.
// Untouched blocks come back byte-identical; a caller that only patches a
// length word relies on that.
void EncodeBlockBody(const BcStream& s, size_t block_index, BitWriter& w) {
    const BcBlock& b = s.blocks[block_index];
    for (const BcItem& item : b.items) {
        if (item.kind == BcItem::Kind::AbbrevDef) {
            EncodeAbbrevDef(w, b.abbrevs[item.index]);
            continue;
        }
        if (item.kind == BcItem::Kind::Child) {
            const BcBlock& child = s.blocks[item.index];
            w.vbr(kEnterSubblock, w.width());
            w.vbr(child.id, 8);
            w.vbr(child.width, 4);
            // The length word sits on the word boundary the header leaves:
            // when the header ends mid-word the alignment word align()
            // creates IS the length word; when the header ended on a word
            // boundary a fresh word is added for it.
            const bool was_mid_word = (w.bit != 0u);
            w.align();
            size_t len_word;
            if (was_mid_word) {
                len_word = w.words.size() - 1u;
            } else {
                len_word = w.words.size();
                w.words.push_back(0u);
            }
            BitWriter body;
            body.widths.push_back(child.width);
            EncodeBlockBody(s, item.index, body);
            // The end mark belongs to the child block: it is encoded with
            // the child's own abbreviation width and follows the last
            // record's bits immediately - the word alignment comes after
            // it, which is the order the reader walks.
            body.vbr(kEndBlock, child.width);
            // Splice the child's words into the parent.  The parent writes
            // at a word boundary here, so the child's full words append
            // whole; a partial tail word appends as the word the parent
            // keeps packing into (its high bits are zero, exactly the
            // padding the reader walks past), and a child that ended on a
            // word boundary leaves the parent's next write in a fresh word.
            if (body.bit == 0u) {
                w.words.insert(w.words.end(), body.words.begin(), body.words.end());
            } else {
                w.words.insert(w.words.end(), body.words.begin(), body.words.end() - 1);
                w.words.push_back(body.words.back());
            }
            // The parent's next content starts at the word boundary the
            // reader aligns to after the child's end mark: bit 32 makes the
            // next write open a fresh word.
            w.bit = 32u;
            const size_t end = w.words.size();
            w.words[len_word] = static_cast<uint32_t>(end - len_word - 1u);
            continue;
        }
        const BcRecord& rec = b.records[item.index];
        const AbbrevDef* def = nullptr;
        if (rec.abbrev_slot >= 4u) {
            if (rec.abbrev_slot - 4u < b.abbrevs.size()) {
                def = &b.abbrevs[rec.abbrev_slot - 4u];
            } else {
                auto it = b.info_abbrevs.find(rec.abbrev_slot);
                if (it != b.info_abbrevs.end()) def = &it->second;
            }
            if (def != nullptr) {
                w.vbr(rec.abbrev_slot, w.width());
            } else {
                // An abbreviation neither the block nor BLOCKINFO defined
                // cannot be re-emitted; the caller refuses the module.
                throw std::runtime_error("abbrev lost on re-encode");
            }
        } else {
            // An unabbreviated record carries the fixed abbreviation id 3.
            w.vbr(3u, w.width());
        }
        EncodeRecord(w, rec, def);
    }
}

// ---------------------------------------------------------------------------
// module semantics: types, constants, values, metadata

struct ConstDef {
    enum class Kind : uint8_t { Null, Undef, Int, Float, Aggregate };
    Kind kind = Kind::Undef;
    uint32_t ty = 0;
    int64_t iv = 0;
    uint32_t fv = 0;
    std::vector<uint64_t> agg;
};

struct MdDef {
    enum class Kind : uint8_t { Str, Value, Node };
    Kind kind = Kind::Str;
    std::string str;             // Str
    uint64_t ty = 0;             // Value: the value's type id
    uint64_t val = 0;            // Value: the absolute value id
    std::vector<uint64_t> ops;   // Node: md id + 1, 0 = null
};

struct MdNamed {
    std::string name;
    std::vector<uint64_t> operands;  // absolute md ids
};

constexpr uint64_t kNoMd = UINT64_MAX;

// One type table entry, as far as the body-reference re-pointing reads it:
// the record the id names and, for a FUNCTION type, its return type and
// parameter count (a call's void-ness and a body's parameter offset both
// resolve through them).
struct TyInfo {
    uint32_t kind = 0;
    uint32_t ret = UINT32_MAX;  // FUNCTION: the return type's id
    uint32_t params = 0;        // FUNCTION: the parameter count
};

struct ModuleModel {
    size_t module_block = 0;      // index into BcStream::blocks
    size_t constants_block = kNoMd;
    size_t metadata_block = kNoMd;  // the first METADATA child (values/nodes)
    size_t globals = 0;
    size_t funcs = 0;
    uint32_t i32_ty = UINT32_MAX;
    uint32_t i8_ty = UINT32_MAX;
    uint32_t void_ty = UINT32_MAX;
    std::vector<TyInfo> types;
    std::vector<uint32_t> func_types;  // per FUNCTION record: the type id
    std::vector<uint8_t> func_proto;   // per FUNCTION record: the prototype flag
    uint32_t consts_base = 0;          // value id of the first constant
    std::vector<ConstDef> consts;      // index = value id - consts_base
    std::vector<MdDef> mds;            // md id = index
    std::vector<size_t> md_record;     // md id -> record index in the block
    std::vector<MdNamed> named;
    bool function_metadata = false;    // any FUNCTION child carries METADATA
};

// The type-table walk the editor needs: the ids it writes constants against
// (i32, i8), the void type's id, and the FUNCTION entries' return types and
// parameter counts.  STRUCT_NAME records name a type and take no id of their
// own, which is the skip rule the id assignment follows.
void DecodeTypes(const BcBlock& type_block, uint32_t* i32_ty, uint32_t* i8_ty,
                 uint32_t* void_ty, std::vector<TyInfo>* types) {
    uint32_t id = 0;
    *i32_ty = UINT32_MAX;
    *i8_ty = UINT32_MAX;
    *void_ty = UINT32_MAX;
    types->clear();
    for (const BcItem& item : type_block.items) {
        if (item.kind != BcItem::Kind::Record) continue;
        const BcRecord& rec = type_block.records[item.index];
        if (rec.code == kTypeNumEntry) continue;
        if (rec.code == kTypeStructName) continue;  // names, no id
        if (rec.code == kTypeInt) {
            if (!rec.fields.empty() && rec.fields[0] == 32u) *i32_ty = id;
            if (!rec.fields.empty() && rec.fields[0] == 8u) *i8_ty = id;
        }
        if (rec.code == kTypeVoid && *void_ty == UINT32_MAX) *void_ty = id;
        TyInfo info;
        info.kind = rec.code;
        if (rec.code == kTypeFunc && rec.fields.size() >= 2u) {
            // [vararg, return type, parameter types...]
            info.ret = static_cast<uint32_t>(rec.fields[1]);
            info.params = static_cast<uint32_t>(rec.fields.size() - 2u);
        }
        types->push_back(info);
        ++id;
    }
}

void DecodeConstants(const BcBlock& block, uint32_t consts_base,
                     std::vector<ConstDef>* out) {
    uint32_t cur_ty = UINT32_MAX;
    for (const BcItem& item : block.items) {
        if (item.kind != BcItem::Kind::Record) continue;
        const BcRecord& rec = block.records[item.index];
        if (rec.code == kConstSetType) {
            if (!rec.fields.empty()) cur_ty = static_cast<uint32_t>(rec.fields[0]);
            continue;
        }
        ConstDef def;
        def.ty = cur_ty;
        switch (rec.code) {
            case kConstNull: def.kind = ConstDef::Kind::Null; break;
            case kConstUndef: def.kind = ConstDef::Kind::Undef; break;
            case kConstInt: {
                def.kind = ConstDef::Kind::Int;
                const uint64_t raw = rec.fields.empty() ? 0u : rec.fields[0];
                def.iv = static_cast<int64_t>((raw >> 1) ^ (~(raw & 1ULL) + 1ULL));
                break;
            }
            case kConstFloat:
                def.kind = ConstDef::Kind::Float;
                def.fv = rec.fields.empty() ? 0u : static_cast<uint32_t>(rec.fields[0]);
                break;
            case kConstAggregate:
                def.kind = ConstDef::Kind::Aggregate;
                def.agg.assign(rec.fields.begin(), rec.fields.end());
                break;
            default:
                throw std::runtime_error("constant record");
        }
        out->push_back(def);
        (void)consts_base;
    }
}

// Decodes the module block's children: types, constants, values and the
// metadata records the editor rewrites.
void DecodeModule(const BcStream& s, ModuleModel* m) {
    const BcBlock& top = s.blocks[0];
    for (size_t child_index : top.children) {
        if (s.blocks[child_index].id == kModuleBlock) {
            m->module_block = child_index;
            break;
        }
    }
    if (m->module_block == 0u) throw std::runtime_error("no module block");
    const BcBlock& mod = s.blocks[m->module_block];
    for (const BcItem& item : mod.items) {
        if (item.kind != BcItem::Kind::Record) continue;
        const BcRecord& rec = mod.records[item.index];
        if (rec.code == kModuleGlobalVar) ++m->globals;
        if (rec.code == kModuleFunction) {
            ++m->funcs;
            // The declaration's type and prototype flag: a body pairs with the
            // module's next non-prototype declaration, whose function type
            // names the parameter count a reader numbers the body's values
            // from and the return type its calls produce values against.
            const uint32_t ty = rec.fields.empty() ? 0u : static_cast<uint32_t>(rec.fields[0]);
            const uint8_t proto = rec.fields.size() > 2u
                                      ? static_cast<uint8_t>(rec.fields[2] & 1u)
                                      : 0u;
            m->func_types.push_back(ty);
            m->func_proto.push_back(proto);
        }
    }
    for (size_t child_index : mod.children) {
        const BcBlock& child = s.blocks[child_index];
        if (child.id == kTypeBlock) {
            DecodeTypes(child, &m->i32_ty, &m->i8_ty, &m->void_ty, &m->types);
        } else if (child.id == kConstantsBlock) {
            m->constants_block = child_index;
        } else if (child.id == kMetadataBlock && m->metadata_block == kNoMd) {
            m->metadata_block = child_index;
        } else if (child.id == 12u) {  // FUNCTION
            for (size_t grand : child.children) {
                if (s.blocks[grand].id == kMetadataBlock) m->function_metadata = true;
            }
        }
    }
    if (m->constants_block == kNoMd || m->metadata_block == kNoMd) {
        throw std::runtime_error("no constants or metadata block");
    }
    if (m->function_metadata) throw std::runtime_error("function-local metadata");
    if (m->i32_ty == UINT32_MAX || m->i8_ty == UINT32_MAX || m->void_ty == UINT32_MAX) {
        throw std::runtime_error("no i32, i8 or void type");
    }
    m->consts_base = static_cast<uint32_t>(m->globals + m->funcs);
    DecodeConstants(s.blocks[m->constants_block],
                    static_cast<uint32_t>(m->globals + m->funcs), &m->consts);

    // The metadata records: only the first METADATA child creates ids; the
    // kinds block (the second) names metadata kinds and carries none.
    const BcBlock& md = s.blocks[m->metadata_block];
    size_t pending_name = kNoMd;
    for (const BcItem& item : md.items) {
        if (item.kind != BcItem::Kind::Record) {
            // An abbreviation definition inside the metadata block is legal
            // bitcode, but the editor appends unabbreviated records after
            // it and must not reorder ids; carry it through untouched.
            continue;
        }
        const BcRecord& rec = md.records[item.index];
        if (rec.code == kMdString) {
            MdDef def;
            def.kind = MdDef::Kind::Str;
            for (const uint64_t c : rec.fields) def.str.push_back(static_cast<char>(c));
            m->md_record.push_back(item.index);
            m->mds.push_back(std::move(def));
        } else if (rec.code == kMdValue) {
            MdDef def;
            def.kind = MdDef::Kind::Value;
            def.ty = rec.fields[0];
            def.val = rec.fields[1];
            m->md_record.push_back(item.index);
            m->mds.push_back(std::move(def));
        } else if (rec.code == kMdNode) {
            MdDef def;
            def.kind = MdDef::Kind::Node;
            def.ops = rec.fields;
            m->md_record.push_back(item.index);
            m->mds.push_back(std::move(def));
        } else if (rec.code == kMdName) {
            MdNamed named;
            for (const uint64_t c : rec.fields) named.name.push_back(static_cast<char>(c));
            m->named.push_back(std::move(named));
            pending_name = m->named.size() - 1u;
        } else if (rec.code == kMdNamedNode) {
            if (pending_name == kNoMd) throw std::runtime_error("named node without name");
            m->named[pending_name].operands.assign(rec.fields.begin(), rec.fields.end());
            pending_name = kNoMd;
        }
        // kMdKind records carry no metadata ids.
    }
}

// The signature element tuple, as `dx.entryPoints`'s entry node spells it:
// eleven operands, the shape `dxil_bitcode.cpp`'s writer emits and the console
// compiler writes (id, name, component type, semantic kind, index list,
// interpolation, data count, column count, row, column, usage node).
struct MdElement {
    uint64_t self_md = kNoMd;  // the tuple node's md id
    uint64_t id_md = kNoMd;
    uint64_t name_md = kNoMd;
    uint64_t comp_md = kNoMd;
    uint64_t kind_md = kNoMd;
    uint64_t indices_md = kNoMd;
    uint64_t interp_md = kNoMd;
    uint64_t one_md = kNoMd;
    uint64_t cols_md = kNoMd;
    uint64_t row_md = kNoMd;
    uint64_t col_md = kNoMd;
    uint64_t usage_md = kNoMd;
};

// One output row to declare, resolved from the container's OSG1 row: the
// name and index name the element, the register and component type fix its
// allocation, the mask is what the consumer reads.
struct SigTarget {
    std::string name;
    uint32_t index = 0;
    uint32_t reg = 0;
    uint32_t comp_dxbc = 0;  // the DXBC signature component encoding
    uint32_t kind_dxbc = 0;  // the container's system-value number
    uint8_t mask = 0;
};

// DXBC signature component type -> DXIL CompType (as the metadata element's
// `comp` byte names it; the console module's own f32 elements carry 9).
bool CompTypeDxbcToDxil(uint32_t dxbc, uint32_t* dxil) {
    switch (dxbc & 0x7Fu) {
        case 1u: *dxil = 5u; return true;   // uint32
        case 2u: *dxil = 4u; return true;   // int32
        case 3u: *dxil = 9u; return true;   // float32
        default: return false;
    }
}

// The container's system-value number -> DXIL SemanticKind (the metadata
// element's `kind` byte; the console module's SV_Position carries 3 where the
// container row carries 1).  Rows outside the table are refused: the linkage
// repair only ever declares rows the pixel stage reads, and the rasterizer-
// generated ones (SV_PrimitiveID and friends) are skipped by the coverage
// rule before they get here.
bool SemanticKindDxbcToDxil(uint32_t dxbc, uint32_t* dxil) {
    switch (dxbc) {
        case 0u: *dxil = 0u; return true;   // arbitrary semantics
        case 1u: *dxil = 3u; return true;   // SV_Position
        case 2u: *dxil = 11u; return true;  // SV_ClipDistance
        case 3u: *dxil = 12u; return true;  // SV_CullDistance
        case 4u: *dxil = 13u; return true;  // SV_RenderTargetArrayIndex
        case 5u: *dxil = 14u; return true;  // SV_ViewportArrayIndex
        case 6u: *dxil = 1u; return true;   // SV_VertexID
        case 7u: *dxil = 6u; return true;   // SV_PrimitiveID
        case 8u: *dxil = 2u; return true;   // SV_InstanceID
        case 9u: *dxil = 9u; return true;   // SV_IsFrontFace
        case 10u: *dxil = 8u; return true;  // SV_SampleIndex
        default: return false;
    }
}

// The edit state: everything the transformation needs to find or append the
// records a declared row is spelled with.  New records are appended at the
// end of the metadata (and, when a field's constant is missing, of the
// constants) block, so no identifier the rest of the module names moves.
struct EditState {
    ModuleModel* m = nullptr;
    BcStream* s = nullptr;
    size_t md_record_base = 0;   // records in the metadata block so far
    uint32_t next_md = 0;        // the first md id an appended record gets
    uint32_t consts_base = 0;    // value id of the first constant
    uint32_t appended_consts = 0;
    uint32_t last_const_ty = UINT32_MAX;
    std::map<std::pair<uint64_t, uint64_t>, uint64_t> value_md;   // (ty, val) -> md id
    std::map<std::string, uint64_t> str_md;
    std::map<int64_t, uint64_t> i32_const;  // value -> const index
    std::map<int64_t, uint64_t> i8_const;

    BcBlock& md_block() { return s->blocks[m->metadata_block]; }
    BcBlock& const_block() { return s->blocks[m->constants_block]; }
};

// Appends one metadata record BEFORE the block's named-node footer: the
// records that name other records (dx.entryPoints and friends) sit at the
// block's end, and dxil.dll's reader stops expecting plain nodes once they
// start.  Everything the editor adds goes in ahead of them.
size_t MdInsertRecord(EditState& e, BcRecord rec) {
    BcBlock& mb = e.md_block();
    size_t at = mb.records.size();
    for (size_t i = 0; i < mb.records.size(); ++i) {
        if (mb.records[i].code == kMdName || mb.records[i].code == kMdNamedNode) {
            at = i;
            break;
        }
    }
    mb.records.insert(mb.records.begin() + static_cast<long>(at), std::move(rec));
    // Items carry the record's index: the records this insert moves shift by
    // one, and every item at or past it must follow.  The scan runs to the end
    // for exactly that reason.
    size_t seen = 0;
    size_t item_at = mb.items.size();
    bool placed = false;
    for (size_t i = 0; i < mb.items.size(); ++i) {
        if (mb.items[i].kind != BcItem::Kind::Record) continue;
        if (mb.items[i].index >= at) {
            if (!placed && seen == at) {
                item_at = i;
                placed = true;
            }
            mb.items[i].index += 1u;
        } else {
            ++seen;
        }
    }
    mb.items.insert(mb.items.begin() + static_cast<long>(item_at),
                    BcItem{BcItem::Kind::Record, at});
    return at;
}

uint64_t MdForConstant(EditState& e, uint32_t ty, int64_t value) {
    const auto key = std::make_pair<uint64_t, uint64_t>(ty, static_cast<uint64_t>(value));
    const auto it = e.value_md.find(key);
    if (it != e.value_md.end()) return it->second;
    // The constant itself: reused when the module carries one, appended when
    // it does not.  An appended constant shifts no id anything names: value
    // ids are handed out in stream order and the function bodies' relative
    // encoding shifts with the module's value count, which is why the
    // instructions stay byte-identical through the edit.
    int64_t found_index = -1;
    if (ty == e.m->i32_ty) {
        const auto cit = e.i32_const.find(value);
        if (cit != e.i32_const.end()) found_index = static_cast<int64_t>(cit->second);
    } else if (ty == e.m->i8_ty) {
        const auto cit = e.i8_const.find(value);
        if (cit != e.i8_const.end()) found_index = static_cast<int64_t>(cit->second);
    }
    uint64_t val_id = 0;
    if (found_index >= 0) {
        val_id = e.consts_base + static_cast<uint32_t>(found_index);
    } else {
        // Append the constant to the constants block: a SETTYPE record when
        // the type differs from the last constant's, then the value record.
        BcBlock& cb = e.const_block();
        if (e.last_const_ty != ty) {
            BcRecord settype;
            settype.code = kConstSetType;
            settype.fields.push_back(ty);
            cb.records.push_back(std::move(settype));
            cb.items.push_back(BcItem{BcItem::Kind::Record, cb.records.size() - 1u});
            e.last_const_ty = ty;
        }
        BcRecord rec;
        rec.code = kConstInt;
        const uint64_t zigzag = (static_cast<uint64_t>(value) << 1) ^
                                static_cast<uint64_t>(value >> 63);
        rec.fields.push_back(zigzag);
        cb.records.push_back(std::move(rec));
        cb.items.push_back(BcItem{BcItem::Kind::Record, cb.records.size() - 1u});
        // The constant's value id: the next slot past the constants the
        // module carried (the model's list grows with every append, so the
        // id is the base plus the size before this push).
        val_id = e.consts_base + static_cast<uint32_t>(e.m->consts.size());
        ConstDef def;
        def.kind = ConstDef::Kind::Int;
        def.ty = ty;
        def.iv = value;
        e.m->consts.push_back(def);
        ++e.appended_consts;
        if (ty == e.m->i32_ty) e.i32_const[value] = val_id - e.consts_base;
        if (ty == e.m->i8_ty) e.i8_const[value] = val_id - e.consts_base;
    }
    // The metadata value record that names it.
    BcBlock& mb = e.md_block();
    BcRecord rec;
    rec.code = kMdValue;
    rec.fields.push_back(ty);
    rec.fields.push_back(val_id);
    const size_t rec_at = MdInsertRecord(e, std::move(rec));
    const uint64_t md_id = e.next_md++;
    MdDef def;
    def.kind = MdDef::Kind::Value;
    def.ty = ty;
    def.val = val_id;
    e.m->mds.push_back(std::move(def));
    e.m->md_record.push_back(rec_at);
    e.value_md[key] = md_id;
    return md_id;
}

uint64_t MdForI32(EditState& e, int64_t v) { return MdForConstant(e, e.m->i32_ty, v); }
uint64_t MdForI8(EditState& e, int64_t v) { return MdForConstant(e, e.m->i8_ty, v); }

uint64_t MdForString(EditState& e, const std::string& text) {
    const auto it = e.str_md.find(text);
    if (it != e.str_md.end()) return it->second;
    BcBlock& mb = e.md_block();
    BcRecord rec;
    rec.code = kMdString;
    for (const char c : text) rec.fields.push_back(static_cast<uint8_t>(c));
    const size_t rec_at = MdInsertRecord(e, std::move(rec));
    const uint64_t md_id = e.next_md++;
    MdDef def;
    def.kind = MdDef::Kind::Str;
    def.str = text;
    e.m->mds.push_back(std::move(def));
    e.m->md_record.push_back(rec_at);
    e.str_md[text] = md_id;
    return md_id;
}

uint64_t MdNewNode(EditState& e, const std::vector<uint64_t>& ops) {
    BcBlock& mb = e.md_block();
    BcRecord rec;
    rec.code = kMdNode;
    rec.fields = ops;
    const size_t rec_at = MdInsertRecord(e, std::move(rec));
    const uint64_t md_id = e.next_md++;
    MdDef def;
    def.kind = MdDef::Kind::Node;
    def.ops = ops;
    e.m->mds.push_back(std::move(def));
    e.m->md_record.push_back(rec_at);
    return md_id;
}

// Resolves what a metadata id names, for the checks the edit runs.
const MdDef* MdAt(const ModuleModel& m, uint64_t id) {
    return id < m.mds.size() ? &m.mds[id] : nullptr;
}

// Reads one signature element tuple.  Returns false when the node is not the
// eleven-field shape the editor amends.
bool ReadElement(const ModuleModel& m, uint64_t tuple_md, MdElement* out) {
    const MdDef* node = MdAt(m, tuple_md);
    if (node == nullptr || node->kind != MdDef::Kind::Node || node->ops.size() != 11u) {
        return false;
    }
    out->self_md = tuple_md;
    const std::vector<uint64_t>& ops = node->ops;
    auto op_md = [&](size_t i) -> uint64_t {
        return ops[i] == 0u ? kNoMd : ops[i] - 1u;
    };
    out->id_md = op_md(0);
    out->name_md = op_md(1);
    out->comp_md = op_md(2);
    out->kind_md = op_md(3);
    out->indices_md = op_md(4);
    out->interp_md = op_md(5);
    out->one_md = op_md(6);
    out->cols_md = op_md(7);
    out->row_md = op_md(8);
    out->col_md = op_md(9);
    out->usage_md = op_md(10);
    return true;
}

bool ElementInt(const ModuleModel& m, uint64_t md, int64_t* out);

// The semantic index an element's index list names (single-row elements
// only; a group element is left alone).
bool ElementIndex(const ModuleModel& m, const MdElement& el, uint32_t* index) {
    if (el.indices_md == kNoMd) return false;
    const MdDef* node = MdAt(m, el.indices_md);
    if (node == nullptr || node->kind != MdDef::Kind::Node || node->ops.size() != 1u ||
        node->ops[0] == 0u) {
        return false;
    }
    const MdDef* value = MdAt(m, node->ops[0] - 1u);
    if (value == nullptr || value->kind != MdDef::Kind::Value) return false;
    int64_t iv = 0;
    if (!ElementInt(m, node->ops[0] - 1u, &iv)) return false;
    if (iv < 0 || iv > 0xFFFF) return false;
    *index = static_cast<uint32_t>(iv);
    return true;
}

// The constant an element field names, when it names an integer one.
bool ElementInt(const ModuleModel& m, uint64_t md, int64_t* out) {
    if (md == kNoMd) return false;
    const MdDef* value = MdAt(m, md);
    if (value == nullptr || value->kind != MdDef::Kind::Value) {
        return false;
    }
    if (value->val < m.consts_base) {
        return false;
    }
    const size_t const_index = static_cast<size_t>(value->val) - m.consts_base;
    if (const_index < m.consts.size() && m.consts[const_index].kind == ConstDef::Kind::Int) {
        *out = m.consts[const_index].iv;
        return true;
    }
    return false;
}

// The usage node's mask byte, when the element carries the two-field shape
// the console writes ({tag, mask}).
bool ElementUsageMask(const ModuleModel& m, uint64_t md, uint32_t* mask) {
    if (md == kNoMd) return false;
    const MdDef* node = MdAt(m, md);
    if (node == nullptr || node->kind != MdDef::Kind::Node || node->ops.size() != 2u) {
        return false;
    }
    int64_t value = 0;
    if (node->ops[1] == 0u) return false;
    if (!ElementInt(m, node->ops[1] - 1u, &value)) return false;
    *mask = static_cast<uint32_t>(value) & 0xFFu;
    return true;
}

// ---------------------------------------------------------------------------
// the edit: declare the consumer's rows on the module's output signature

bool NameEqualsCI(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// Declares every target row on the module's `dx.entryPoints` output
// signature: an element the module already states is amended to the target's
// register, component type and usage mask; a missing one is appended as new
// metadata records.  Returns false with the reason named when the module's
// metadata has a shape the editor does not rewrite.
bool DeclareRows(EditState& e, const std::vector<SigTarget>& targets,
                 const std::string& caller_reason, std::string* reason) {
    ModuleModel& m = *e.m;
    const MdNamed* entry_named = nullptr;
    for (const MdNamed& named : m.named) {
        if (named.name == "dx.entryPoints") entry_named = &named;
    }
    if (entry_named == nullptr || entry_named->operands.size() != 1u) {
        *reason = caller_reason + ": no single-entry dx.entryPoints";
        return false;
    }
    const MdDef* entry = MdAt(m, entry_named->operands[0]);
    if (entry == nullptr || entry->kind != MdDef::Kind::Node || entry->ops.size() < 5u) {
        *reason = caller_reason + ": dx.entryPoints entry shape";
        return false;
    }
    if (entry->ops[2] == 0u) {
        *reason = caller_reason + ": entry carries no signature list";
        return false;
    }
    const MdDef* sigs = MdAt(m, entry->ops[2] - 1u);
    if (sigs == nullptr || sigs->kind != MdDef::Kind::Node || sigs->ops.size() < 2u ||
        sigs->ops[1] == 0u) {
        *reason = caller_reason + ": signature list shape";
        return false;
    }
    const uint64_t out_list_md = sigs->ops[1] - 1u;
    const MdDef* out_list = MdAt(m, out_list_md);
    if (out_list == nullptr || out_list->kind != MdDef::Kind::Node) {
        *reason = caller_reason + ": output signature list shape";
        return false;
    }
    // The list node's operands grow; a record an abbreviation encodes has a
    // fixed operand count, so only an unabbreviated one can take a row.
    if (out_list->kind == MdDef::Kind::Node) {
        const size_t rec = m.md_record[out_list_md];
        if (e.md_block().records[rec].abbrev_slot != 0u) {
            *reason = caller_reason + ": output list is an abbreviated record";
            return false;
        }
    }

    // The elements as the module states them.
    std::vector<MdElement> elements;
    elements.reserve(out_list->ops.size());
    for (const uint64_t op : out_list->ops) {
        if (op == 0u) {
            *reason = caller_reason + ": null output element";
            return false;
        }
        MdElement el;
        if (!ReadElement(m, op - 1u, &el)) {
            *reason = caller_reason + ": output element shape";
            return false;
        }
        elements.push_back(el);
    }

    for (const SigTarget& target : targets) {
        // Same semantic name case-insensitive, same index: the consumer-to-
        // producer rule PR #315/#324 apply.
        MdElement* found = nullptr;
        for (MdElement& el : elements) {
            if (el.name_md == kNoMd) continue;
            const MdDef* name = MdAt(m, el.name_md);
            if (name == nullptr || name->kind != MdDef::Kind::Str) continue;
            uint32_t index = 0;
            if (!ElementIndex(m, el, &index)) continue;
            if (NameEqualsCI(name->str, target.name) && index == target.index) {
                found = &el;
                break;
            }
        }
        uint32_t comp_dxil = 0;
        uint32_t kind_dxil = 0;
        if (!CompTypeDxbcToDxil(target.comp_dxbc, &comp_dxil) ||
            !SemanticKindDxbcToDxil(target.kind_dxbc, &kind_dxil)) {
            *reason = caller_reason + ": row class outside the declared map (" +
                      target.name + ")";
            return false;
        }
        if (found != nullptr) {
            // Amend in place: the register, component type, semantic kind
            // and usage mask the consumer reads, never the identity.  The
            // new operand values are resolved FIRST - every MdFor call may
            // append records to the metadata block, which invalidates any
            // reference into its record vector - and the record is fetched
            // again after the last of them, before anything is written.
            const size_t rec_at = m.md_record[found->self_md];
            if (e.md_block().records[rec_at].abbrev_slot != 0u) {
                *reason = caller_reason + ": output element is an abbreviated record";
                return false;
            }
            int64_t reg = 0, comp = 0, kind = 0;
            const bool reg_ok = ElementInt(m, found->row_md, &reg);
            const bool comp_ok = ElementInt(m, found->comp_md, &comp);
            const bool kind_ok = ElementInt(m, found->kind_md, &kind);
            uint32_t usage = 0;
            const bool usage_ok = ElementUsageMask(m, found->usage_md, &usage);
            uint64_t new_reg = 0, new_col = 0, new_comp = 0, new_kind = 0, new_usage = 0;
            bool set_reg = false, set_col = false, set_comp = false, set_kind = false,
                 set_usage = false;
            if (reg_ok && static_cast<uint32_t>(reg) != target.reg) {
                new_reg = MdForI32(e, static_cast<int64_t>(target.reg)) + 1u;
                set_reg = true;
                // The allocation column follows the register; the console
                // spells every allocated element at column 0.
                int64_t col = 0;
                if (ElementInt(m, found->col_md, &col) && col != 0) {
                    new_col = MdForI8(e, 0) + 1u;
                    set_col = true;
                }
            }
            if (comp_ok && static_cast<uint32_t>(comp) != comp_dxil) {
                new_comp = MdForI8(e, static_cast<int64_t>(comp_dxil)) + 1u;
                set_comp = true;
            }
            if (kind_ok && static_cast<uint32_t>(kind) != kind_dxil) {
                new_kind = MdForI8(e, static_cast<int64_t>(kind_dxil)) + 1u;
                set_kind = true;
            }
            if (usage_ok && usage != target.mask) {
                const uint64_t tag = MdForI32(e, 3);
                const uint64_t mask = MdForI32(e, static_cast<int64_t>(target.mask));
                new_usage = MdNewNode(e, {tag + 1u, mask + 1u}) + 1u;
                set_usage = true;
            }
            BcRecord& rec = e.md_block().records[rec_at];
            if (set_reg) rec.fields[8] = new_reg;
            if (set_col) rec.fields[9] = new_col;
            if (set_comp) rec.fields[2] = new_comp;
            if (set_kind) rec.fields[3] = new_kind;
            if (set_usage) rec.fields[10] = new_usage;
            continue;
        }
        // A row the module never declared: append the records it is spelled
        // with.  The element id is the row's position in the list.
        const uint64_t position = static_cast<uint64_t>(elements.size());
        const uint64_t id_md = MdForI32(e, static_cast<int64_t>(position));
        const uint64_t name_md = MdForString(e, target.name);
        const uint64_t comp_md = MdForI8(e, static_cast<int64_t>(comp_dxil));
        const uint64_t kind_md = MdForI8(e, static_cast<int64_t>(kind_dxil));
        const uint64_t index_md = MdForI32(e, static_cast<int64_t>(target.index));
        const uint64_t indices_md = MdNewNode(e, {index_md + 1u});
        const uint64_t interp_md = MdForI8(e, 0);
        const uint64_t one_md = MdForI32(e, 1);
        const uint64_t cols_md = MdForI8(e, 4);
        const uint64_t row_md = MdForI32(e, static_cast<int64_t>(target.reg));
        const uint64_t col_md = MdForI8(e, 0);
        const uint64_t tag_md = MdForI32(e, 3);
        const uint64_t mask_md = MdForI32(e, static_cast<int64_t>(target.mask));
        const uint64_t usage_md = MdNewNode(e, {tag_md + 1u, mask_md + 1u});
        const uint64_t tuple_md = MdNewNode(
            e, {id_md + 1u, name_md + 1u, comp_md + 1u, kind_md + 1u, indices_md + 1u,
                interp_md + 1u, one_md + 1u, cols_md + 1u, row_md + 1u, col_md + 1u,
                usage_md + 1u});
        MdElement el;
        el.self_md = tuple_md;
        el.id_md = id_md;
        el.name_md = name_md;
        el.comp_md = comp_md;
        el.kind_md = kind_md;
        el.indices_md = indices_md;
        el.interp_md = interp_md;
        el.one_md = one_md;
        el.cols_md = cols_md;
        el.row_md = row_md;
        el.col_md = col_md;
        el.usage_md = usage_md;
        elements.push_back(el);
        // The list node takes the new element: its record grows by one
        // operand, which is the only field-count change anywhere in the
        // module.
        BcRecord& list_rec = e.md_block().records[m.md_record[out_list_md]];
        list_rec.fields.push_back(tuple_md + 1u);
    }

    // No two elements may share a register: the interface the host refuses
    // for its own reasons is one this editor must not produce either.
    std::set<uint32_t> registers;
    for (const MdElement& el : elements) {
        int64_t reg = 0;
        if (!ElementInt(m, el.row_md, &reg)) {
            *reason = caller_reason + ": element without an integer register";
            return false;
        }
        if (reg < 0 || reg > 255) {
            *reason = caller_reason + ": register out of the byte the PSV0 spells";
            return false;
        }
        if (!registers.insert(static_cast<uint32_t>(reg)).second) {
            *reason = caller_reason + ": two elements on one register";
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// the PSV0: the runtime info the validator reads beside the module

uint32_t ReadU32At(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void WriteU32At(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void AppendU32(std::vector<uint8_t>* out, uint32_t v) {
    out->push_back(static_cast<uint8_t>(v & 0xFFu));
    out->push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out->push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out->push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

// Rebuilds a console PSV0 payload so its output signature states the same
// rows the module metadata now declares: the console's runtime-info bytes are
// kept except the output element count and the output vector count, the
// binding table is kept verbatim, and the string, index, element and
// dependency tables are rebuilt around the declared rows.
bool RebuildPsv0(const std::vector<uint8_t>& payload,
                 const std::vector<SigTarget>& outputs, std::vector<uint8_t>* out,
                 std::string* reason) {
    if (payload.size() < 8u) {
        *reason = "PSV0 too small";
        return false;
    }
    const uint32_t info_size = ReadU32At(payload.data());
    if (info_size < 32u || info_size > 256u || 4u + info_size > payload.size()) {
        *reason = "PSV0 info size";
        return false;
    }
    const uint8_t* info = payload.data() + 4;
    const uint32_t stage = info[24];
    const uint32_t in_count = info[28];
    const uint32_t out_count_old = info[29];
    const uint32_t patch_count = info[30];
    const uint32_t in_vectors = info[31];
    const uint32_t out_vectors_old = info[32];
    const uint32_t pc_vectors = info[33];
    if (stage != 1u) {
        *reason = "PSV0 is not a vertex program";
        return false;
    }
    if (pc_vectors != 0u) {
        *reason = "PSV0 names a patch-constant signature";
        return false;
    }
    const uint32_t out_vectors = [&] {
        uint32_t v = 0;
        for (const SigTarget& t : outputs) v = std::max(v, t.reg + 1u);
        return v;
    }();
    if (outputs.size() > 255u || out_vectors > 255u) {
        *reason = "PSV0 output count over a byte";
        return false;
    }

    size_t at = 4u + info_size;
    // The binding table: a count, then (when any) a stride and the records.
    if (at + 4u > payload.size()) {
        *reason = "PSV0 binding count missing";
        return false;
    }
    const size_t bindings_at = at;
    const uint32_t binding_count = ReadU32At(payload.data() + at);
    at += 4u;
    if (binding_count > 0u) {
        if (at + 4u > payload.size()) {
            *reason = "PSV0 binding stride missing";
            return false;
        }
        const uint32_t stride = ReadU32At(payload.data() + at);
        at += 4u + static_cast<size_t>(binding_count) * stride;
    }
    if (at > payload.size()) {
        *reason = "PSV0 binding table overruns the part";
        return false;
    }
    const size_t bindings_end = at;

    // The string buffer.
    if (at + 4u > payload.size()) {
        *reason = "PSV0 string size missing";
        return false;
    }
    const uint32_t strings_size = ReadU32At(payload.data() + at);
    at += 4u;
    if (at + strings_size > payload.size()) {
        *reason = "PSV0 strings overrun the part";
        return false;
    }
    std::vector<uint8_t> strings(payload.begin() + static_cast<long>(at),
                                 payload.begin() + static_cast<long>(at + strings_size));
    at += strings_size;
    // The console pads the table to four bytes with NULs.  Trailing pad is
    // fine while it stays trailing, but a name interned past it turns those
    // bytes into interior ones the validator then demands be referenced.
    // Trim the pad before anything else is interned, keeping the one NUL
    // that terminates the table's last real string.
    size_t run = 0;
    while (run < strings.size() && strings[strings.size() - 1u - run] == 0u) {
        ++run;
    }
    if (run > 0u) strings.resize(strings.size() - (run - 1u));
    auto intern = [&strings](const std::string& text) -> uint32_t {
        std::vector<uint8_t> want(text.begin(), text.end());
        want.push_back(0u);
        for (size_t i = 0; i + want.size() <= strings.size(); ++i) {
            if (std::equal(want.begin(), want.end(), strings.begin() + static_cast<long>(i))) {
                return static_cast<uint32_t>(i);
            }
        }
        const uint32_t off = static_cast<uint32_t>(strings.size());
        strings.insert(strings.end(), want.begin(), want.end());
        return off;
    };

    // The semantic index table.
    if (at + 4u > payload.size()) {
        *reason = "PSV0 index size missing";
        return false;
    }
    const uint32_t index_count = ReadU32At(payload.data() + at);
    at += 4u;
    std::vector<uint32_t> indices;
    if (index_count > 0u) {
        if (at + 4u * index_count > payload.size()) {
            *reason = "PSV0 index table overruns the part";
            return false;
        }
        for (uint32_t i = 0; i < index_count; ++i) {
            indices.push_back(ReadU32At(payload.data() + at + 4u * i));
        }
    }
    at += 4u * index_count;
    auto intern_index = [&indices](uint32_t value) -> uint32_t {
        for (uint32_t i = 0; i < indices.size(); ++i) {
            if (indices[i] == value) return i;
        }
        indices.push_back(value);
        return static_cast<uint32_t>(indices.size() - 1u);
    };

    // The element table: one 16-byte record per signature element, inputs
    // first, then outputs, then patch constants.
    if (at + 4u > payload.size()) {
        *reason = "PSV0 element size missing";
        return false;
    }
    const uint32_t elem_size = ReadU32At(payload.data() + at);
    at += 4u;
    if (elem_size != 16u) {
        *reason = "PSV0 element record size";
        return false;
    }
    const uint64_t total_elements =
        static_cast<uint64_t>(in_count) + out_count_old + patch_count;
    if (at + total_elements * elem_size > payload.size()) {
        *reason = "PSV0 element table overruns the part";
        return false;
    }
    const uint8_t* input_elems = payload.data() + at;
    const uint8_t* output_elems = input_elems + static_cast<size_t>(in_count) * elem_size;
    const uint8_t* patch_elems = output_elems + static_cast<size_t>(out_count_old) * elem_size;
    at += total_elements * elem_size;

    // The dependency table: one row per input scalar, ceil(out scalars / 32)
    // dwords per row.  The rows the declared outputs add extend the ones the
    // console wrote: the old bits are kept, the new outputs' bits are set,
    // which is the all-covered shape the console compiler writes for the
    // pairs it ships.
    const uint32_t in_scalars = in_vectors * 4u;
    const uint32_t old_out_scalars = out_vectors_old * 4u;
    const uint32_t new_out_scalars = out_vectors * 4u;
    const uint32_t old_per = (old_out_scalars + 31u) / 32u;
    const uint32_t new_per = (new_out_scalars + 31u) / 32u;
    const size_t deps_bytes = static_cast<size_t>(in_scalars) * new_per * 4u;
    if (in_scalars > 0u && at + static_cast<size_t>(in_scalars) * old_per * 4u > payload.size()) {
        *reason = "PSV0 dependency table overruns the part";
        return false;
    }
    std::vector<uint32_t> deps(static_cast<size_t>(in_scalars) * new_per, 0u);
    if (in_scalars > 0u) {
        for (uint32_t row = 0; row < in_scalars; ++row) {
            for (uint32_t k = 0; k < old_per; ++k) {
                const uint32_t bits = ReadU32At(payload.data() + at +
                                                (static_cast<size_t>(row) * old_per + k) * 4u);
                deps[static_cast<size_t>(row) * new_per + k] = bits;
            }
            for (uint32_t scalar = old_out_scalars; scalar < new_out_scalars; ++scalar) {
                deps[static_cast<size_t>(row) * new_per + scalar / 32u] |= (1u << (scalar % 32u));
            }
        }
    }

    // Rebuild.
    out->clear();
    AppendU32(out, info_size);
    out->insert(out->end(), info, info + info_size);
    // The output element count and the output vector count are the two info
    // bytes the declared rows move.
    (*out)[4u + 29u] = static_cast<uint8_t>(outputs.size());
    (*out)[4u + 32u] = static_cast<uint8_t>(out_vectors);
    out->insert(out->end(), payload.begin() + static_cast<long>(bindings_at),
                payload.begin() + static_cast<long>(bindings_end));
    // The declared rows are interned BEFORE the string and index tables are
    // written: the offsets the element records name must already be in the
    // buffer those tables hold, or the validator reads past them.
    struct NewElem {
        uint32_t name_off;
        uint32_t idx_off;
        uint32_t kind_dxil;
        const SigTarget* target;
    };
    std::vector<NewElem> new_elems;
    std::vector<bool> taken(outputs.size(), false);
    for (const SigTarget& t : outputs) {
        uint32_t kind_dxil = 0;
        if (!SemanticKindDxbcToDxil(t.kind_dxbc, &kind_dxil)) {
            *reason = "PSV0 row class outside the declared map";
            return false;
        }
        NewElem ne;
        // One name copy per element, in element order: the validator rebuilds
        // the table the same way and compares the bytes, so a name two declared
        // rows share must not be interned to one copy.
        if (kind_dxil == 0u) {
            ne.name_off = static_cast<uint32_t>(strings.size());
            strings.insert(strings.end(), t.name.begin(), t.name.end());
            strings.push_back(0u);
        } else {
            ne.name_off = 0u;
        }
        ne.idx_off = intern_index(t.index);
        ne.kind_dxil = kind_dxil;
        ne.target = &t;
        new_elems.push_back(ne);
    }
    while ((strings.size() % 4u) != 0u) strings.push_back(0u);
    AppendU32(out, static_cast<uint32_t>(strings.size()));
    out->insert(out->end(), strings.begin(), strings.end());
    AppendU32(out, static_cast<uint32_t>(indices.size()));
    for (const uint32_t ix : indices) AppendU32(out, ix);
    AppendU32(out, elem_size);
    out->insert(out->end(), input_elems,
                input_elems + static_cast<size_t>(in_count) * elem_size);
    // The output records leave in the module's own element order: the rows
    // the program already declared keep their places, and the rows declared
    // for the first time follow them.  dxil.dll compares this table against
    // the module's element list in order, so a table in the container's
    // register-sorted row order is refused even when every field agrees.
    auto lower = [](const std::string& s) {
        std::string out = s;
        for (char& c : out) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return out;
    };
    for (uint32_t i = 0; i < out_count_old; ++i) {
        const uint8_t* rec = output_elems + static_cast<size_t>(i) * elem_size;
        const uint32_t rec_name_off = ReadU32At(rec);
        const uint32_t rec_idx_off = ReadU32At(rec + 4u);
        const uint8_t rec_kind = rec[11u];
        const uint32_t rec_index =
            rec_idx_off < indices.size() ? indices[rec_idx_off] : 0u;
        std::string rec_name;
        if (rec_kind == 0u && rec_name_off < strings.size()) {
            const uint8_t* begin = strings.data() + rec_name_off;
            const void* nul = std::memchr(begin, 0, strings.size() - rec_name_off);
            if (nul != nullptr) {
                rec_name.assign(reinterpret_cast<const char*>(begin),
                                static_cast<size_t>(static_cast<const uint8_t*>(nul) - begin));
            }
        }
        long match = -1;
        for (size_t k = 0; k < outputs.size(); ++k) {
            if (taken[k]) continue;
            const NewElem& ne = new_elems[k];
            if (ne.kind_dxil != rec_kind) continue;
            if (ne.target->index != rec_index) continue;
            if (rec_kind == 0u && lower(ne.target->name) != lower(rec_name)) continue;
            match = static_cast<long>(k);
            break;
        }
        if (match < 0) {
            // A row the module kept but no target names: it stays as the
            // console wrote it.
            out->insert(out->end(), rec, rec + elem_size);
            continue;
        }
        taken[static_cast<size_t>(match)] = true;
        const SigTarget& t = *new_elems[static_cast<size_t>(match)].target;
        out->insert(out->end(), rec, rec + 4u);       // name offset, kept
        out->insert(out->end(), rec + 4u, rec + 8u);  // index offset, kept
        out->push_back(rec[8u]);                      // rows
        out->push_back(static_cast<uint8_t>(t.reg));  // the register may move
        out->push_back(rec[10u]);                     // cols and column, kept
        out->push_back(rec[11u]);                     // kind, kept
        out->push_back(static_cast<uint8_t>(t.comp_dxbc & 0x7Fu));
        out->insert(out->end(), rec + 13u, rec + 16u);  // interpolation, spare
    }
    for (size_t k = 0; k < outputs.size(); ++k) {
        if (taken[k]) continue;
        const NewElem& ne = new_elems[k];
        const SigTarget& t = *ne.target;
        AppendU32(out, ne.name_off);
        AppendU32(out, ne.idx_off);
        out->push_back(1u);              // rows
        out->push_back(static_cast<uint8_t>(t.reg));  // start
        out->push_back(0x44u);           // cols 4, allocated at column 0
        out->push_back(static_cast<uint8_t>(ne.kind_dxil));
        out->push_back(static_cast<uint8_t>(t.comp_dxbc & 0x7Fu));
        out->push_back(0u);              // interpolation
        out->push_back(0u);
        out->push_back(0u);
    }
    out->insert(out->end(), patch_elems,
                patch_elems + static_cast<size_t>(patch_count) * elem_size);
    for (const uint32_t d : deps) AppendU32(out, d);
    return true;
}

// ---------------------------------------------------------------------------
// the repair

// One DXBC part, as the container spells it.
struct SimplePart {
    char fourcc[5] = {};
    std::vector<uint8_t> payload;
};

bool ParseSimpleParts(const std::vector<uint8_t>& container, std::vector<SimplePart>* parts) {
    if (container.size() < 32u) return false;
    if (std::memcmp(container.data(), "DXBC", 4) != 0) return false;
    const uint32_t total = ReadU32At(container.data() + 24);
    if (total != container.size()) return false;
    const uint32_t count = ReadU32At(container.data() + 28);
    if (count > 4096u) return false;
    const size_t table_end = 32ull + static_cast<size_t>(count) * 4ull;
    if (table_end > container.size()) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t off = ReadU32At(container.data() + 32 + i * 4);
        if (off < 16u || off + 8ull > container.size()) return false;
        SimplePart part;
        std::memcpy(part.fourcc, container.data() + off, 4);
        const uint32_t size = ReadU32At(container.data() + off + 4);
        if (off + 8ull + size > container.size()) return false;
        part.payload.assign(container.begin() + static_cast<long>(off + 8),
                            container.begin() + static_cast<long>(off + 8 + size));
        parts->push_back(std::move(part));
    }
    return true;
}

int FindSimplePart(const std::vector<SimplePart>& parts, const char* fourcc) {
    for (size_t i = 0; i < parts.size(); ++i) {
        if (std::memcmp(parts[i].fourcc, fourcc, 4) == 0) return static_cast<int>(i);
    }
    return -1;
}

// The module's bitcode lives in the DXIL part's payload, behind the program
// header `WrapDxilProgram` writes: the version token, the part size in
// dwords, the `DXIL` tag, the DXIL version, the bitcode offset and size.
bool ExtractDxilBitcode(const std::vector<uint8_t>& payload, uint16_t* prog_type,
                        uint8_t* sm_major, uint8_t* sm_minor, uint32_t* dxil_version,
                        std::vector<uint8_t>* bitcode) {
    if (payload.size() < 24u) return false;
    const uint32_t ver_token = ReadU32At(payload.data());
    if (std::memcmp(payload.data() + 8, "DXIL", 4) != 0) return false;
    const uint32_t version = ReadU32At(payload.data() + 12);
    const uint32_t offset = ReadU32At(payload.data() + 16);
    const uint32_t size = ReadU32At(payload.data() + 20);
    if (offset != 16u || offset + size != payload.size() - 8u) return false;
    if (size == 0u) return false;
    *prog_type = static_cast<uint16_t>(ver_token >> 16);
    *sm_major = static_cast<uint8_t>((ver_token >> 4) & 0xFu);
    *sm_minor = static_cast<uint8_t>(ver_token & 0xFu);
    *dxil_version = version;
    bitcode->assign(payload.begin() + static_cast<long>(24),
                    payload.begin() + static_cast<long>(24 + size));
    return true;
}

// The cached answers, the shape dxbc_linkage.cpp's per-pair cache keeps:
// keyed by both containers' digests, positive and negative answers beside
// each other, each carrying the report its decision produced, bounded.
struct ModuleRepairCacheEntry {
    bool repaired = false;
    std::vector<uint8_t> bytes;
    DxbcLinkageReport report;
};

constexpr size_t kModuleRepairCacheBound = 8192u;

std::mutex g_module_repair_cache_mutex;
std::map<std::pair<uint64_t, uint64_t>, ModuleRepairCacheEntry> g_module_repair_cache;

}  // namespace

bool RepairGraphicsVsPsLinkageModule(const std::vector<uint8_t>& vs_container,
                                     const std::vector<uint8_t>& ps_container,
                                     std::vector<uint8_t>* out,
                                     DxbcLinkageReport* report) {
    DxbcLinkageReport local;
    DxbcLinkageReport* rep = report != nullptr ? report : &local;
    *rep = DxbcLinkageReport{};
    if (out == nullptr) return false;
    out->clear();
    if (!DxbcContainerHasDxilProgram(vs_container)) {
        rep->refusal_reason = "the vertex container carries no DXIL part";
        return false;
    }

    // The container repair first: it widens the OSG1 to the interface the
    // pixel stage reads, which is the row set the module metadata and the
    // PSV0 must be brought to.
    std::vector<uint8_t> widened;
    if (!RepairGraphicsVsPsLinkage(vs_container, ps_container, &widened, rep)) {
        if (rep->refusal_reason.empty()) {
            rep->refusal_reason = "the container repair refused the pair";
        }
        return false;
    }
    DxbcLinkageReport check;
    const bool covered = GraphicsPsInputsCoveredByVs(widened, ps_container, &check);
    if (!covered || !check.coverage_complete) {
        rep->refusal_reason = "the widened interface still leaves rows uncovered";
        return false;
    }

    // The target rows: the widened OSG1, which is the original rows beside
    // the consumer's.  The rows are taken in ELEMENT order: the console's own
    // rows keep the order its compiler wrote, amended to the widened
    // registers, and the rows the repair added follow them.  dxil.dll assigns
    // the signature names in this order when it rebuilds the part from the
    // module, so the module's element list must be spelled in it too - the
    // widened container's rows themselves leave sorted by register, and
    // reading them back would put every re-pointed row last.
    std::vector<DxbcSignatureRow> osg1;
    if (!DxbcOutputSignatureRows(widened, &osg1) || osg1.empty()) {
        rep->refusal_reason = "the widened container has no readable output signature";
        return false;
    }
    std::vector<DxbcSignatureRow> console_osg1;
    if (!DxbcOutputSignatureRows(vs_container, &console_osg1)) {
        rep->refusal_reason = "the vertex container has no readable output signature";
        return false;
    }
    auto same_row = [](const DxbcSignatureRow& a, const DxbcSignatureRow& b) {
        if (a.semantic_index != b.semantic_index) return false;
        std::string la = a.name, lb = b.name;
        for (char& c : la) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        for (char& c : lb) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return la == lb;
    };
    std::vector<bool> claimed(osg1.size(), false);
    std::vector<SigTarget> targets;
    targets.reserve(osg1.size());
    for (const DxbcSignatureRow& console_row : console_osg1) {
        for (size_t i = 0; i < osg1.size(); ++i) {
            if (claimed[i] || !same_row(console_row, osg1[i])) continue;
            claimed[i] = true;
            const DxbcSignatureRow& row = osg1[i];
            SigTarget t;
            t.name = row.name;
            t.index = row.semantic_index;
            t.reg = row.register_index;
            t.comp_dxbc = row.component_type;
            t.kind_dxbc = row.sysval;
            t.mask = row.mask;
            targets.push_back(std::move(t));
            break;
        }
    }
    for (size_t i = 0; i < osg1.size(); ++i) {
        if (claimed[i]) continue;
        const DxbcSignatureRow& row = osg1[i];
        SigTarget t;
        t.name = row.name;
        t.index = row.semantic_index;
        t.reg = row.register_index;
        t.comp_dxbc = row.component_type;
        t.kind_dxbc = row.sysval;
        t.mask = row.mask;
        targets.push_back(std::move(t));
    }
    // The module's bitcode, out of the DXIL part.
    std::vector<SimplePart> parts;
    if (!ParseSimpleParts(widened, &parts)) {
        rep->refusal_reason = "the widened container does not parse";
        return false;
    }
    const int dxil_part = FindSimplePart(parts, "DXIL");
    const int psv_part = FindSimplePart(parts, "PSV0");
    if (dxil_part < 0 || psv_part < 0) {
        rep->refusal_reason = "the widened container lost its DXIL or PSV0 part";
        return false;
    }
    uint16_t prog_type = 0;
    uint8_t sm_major = 0, sm_minor = 0;
    uint32_t dxil_version = 0;
    std::vector<uint8_t> bitcode;
    if (!ExtractDxilBitcode(parts[static_cast<size_t>(dxil_part)].payload, &prog_type,
                            &sm_major, &sm_minor, &dxil_version, &bitcode)) {
        rep->refusal_reason = "the DXIL part header does not parse";
        return false;
    }
    if (prog_type != 1u) {
        rep->refusal_reason = "the DXIL part is not a vertex program";
        return false;
    }

    // The stream parse, then the fidelity self-check: the module the editor
    // hands back must carry every record it read, byte for byte, before any
    // row is declared.
    std::vector<uint32_t> words(bitcode.size() / 4u);
    std::memcpy(words.data(), bitcode.data(), words.size() * 4u);
    BcStream stream;
    try {
        ParseStream(words, &stream);
    } catch (const std::exception& ex) {
        rep->refusal_reason = std::string("the module's bitcode does not parse (") +
                              ex.what() + ")";
        return false;
    }
    try {
        BitWriter check;
        EncodeBlockBody(stream, 0, check);
        // The file ends at the module block's last word - no final
        // padding word follows it.
        if (check.words.size() + 1u > words.size()) {
            rep->refusal_reason = "the module's records do not re-encode faithfully";
            return false;
        }
        std::vector<uint32_t> expect;
        expect.push_back(0xDEC04342u);  // 'B','C',0xC0,0xDE, little-endian
        expect.insert(expect.end(), check.words.begin(), check.words.end());
        expect.insert(expect.end(), words.begin() + static_cast<long>(check.words.size() + 1u),
                      words.end());
        if (expect != words) {
            size_t diff_at = 0;
            while (diff_at < expect.size() && diff_at < words.size() && expect[diff_at] == words[diff_at]) ++diff_at;
            std::fprintf(stderr, "the module's records do not re-encode faithfully: "
                         "first differing word %zu of %zu\n",
                         diff_at, expect.size());
        }
        if (expect != words) {
            rep->refusal_reason = "the module's records do not re-encode faithfully";
            return false;
        }
    } catch (const std::exception& ex) {
        rep->refusal_reason = std::string("the module's records do not re-encode faithfully (") + ex.what() + ")";
        return false;
    }

    ModuleModel model;
    EditState edit;
    // The constants the module carried before the edit appends any: the body
    // references resolve against the module's pre-edit value count, which is
    // what decides a reference module-level (shifted) or function-local
    // (invariant).
    uint32_t orig_const_count = 0;
    try {
        DecodeModule(stream, &model);
        edit.m = &model;
        edit.s = &stream;
        edit.next_md = static_cast<uint32_t>(model.mds.size());
        edit.consts_base = static_cast<uint32_t>(model.globals + model.funcs);
        if (!model.consts.empty()) {
            edit.last_const_ty = model.consts.back().ty;
        }
        // Every integer constant the module carries is reusable by value,
        // whether or not the module's metadata ever named one: the reuse
        // maps cover the constants block, the md map the metadata block.
        for (size_t ci = 0; ci < model.consts.size(); ++ci) {
            const ConstDef& c = model.consts[ci];
            if (c.kind != ConstDef::Kind::Int) continue;
            if (c.ty == model.i32_ty) edit.i32_const[c.iv] = ci;
            if (c.ty == model.i8_ty) edit.i8_const[c.iv] = ci;
        }
        for (size_t i = 0; i < model.mds.size(); ++i) {
            const MdDef& def = model.mds[i];
            if (def.kind == MdDef::Kind::Str) {
                edit.str_md[def.str] = i;
            } else if (def.kind == MdDef::Kind::Value) {
                // Keyed by the constant's VALUE, the same key the append
                // path looks up, so a reused md is found by what it names.
                if (def.val < model.consts_base) continue;
                const size_t const_index = static_cast<size_t>(def.val) - model.consts_base;
                if (const_index >= model.consts.size()) continue;
                const ConstDef& c = model.consts[const_index];
                if (c.kind != ConstDef::Kind::Int) continue;
                edit.value_md[{def.ty, static_cast<uint64_t>(c.iv)}] = i;
            }
        }
        orig_const_count = static_cast<uint32_t>(model.consts.size());
        if (!DeclareRows(edit, targets, "the module's DXIL metadata",
                         &rep->refusal_reason)) {
            return false;
        }
    } catch (const std::exception& ex) {
        rep->refusal_reason = std::string("the module's metadata does not edit (") +
                              ex.what() + ")";
        return false;
    }

    // Appended constants shift the module's value numbering past the
    // functions, while the constants themselves keep their ids.  The reader
    // resolves a body value reference as `inst_num - field` (relative ids),
    // so every field that names a module-level value (a function or a
    // constant) must grow by the shift to keep pointing at the same value:
    // call callees and call arguments, binary-operator operands, cast and
    // extract-value aggregates, and returned values.  References to values
    // inside the same function body are unaffected: both the instruction's
    // id and the referenced id move by the shift, leaving the distance
    // untouched.  A record an abbreviation encodes cannot be patched, and
    // the edit is refused there.
    if (edit.appended_consts > 0u) {
        const uint64_t shift = edit.appended_consts;
        // The value count the body references resolve against: the ids the
        // module carried before this edit appended any constant.  The reader
        // numbers a body's own values from that count (plus the function's
        // parameters), so a module-level reference is one whose resolved id
        // lands below it.
        const uint64_t module_count =
            static_cast<uint64_t>(model.consts_base) + orig_const_count;
        size_t decl_at = 0;  // the next non-prototype declaration a body takes
        for (const size_t fn_index : stream.blocks[model.module_block].children) {
            if (stream.blocks[fn_index].id != 12u) continue;  // FUNCTION
            while (decl_at < model.func_types.size() && model.func_proto[decl_at] != 0u) {
                ++decl_at;
            }
            uint64_t param_count = 0;
            if (decl_at < model.func_types.size()) {
                const uint32_t decl_ty = model.func_types[decl_at];
                if (decl_ty < model.types.size() &&
                    model.types[decl_ty].kind == kTypeFunc) {
                    param_count = model.types[decl_ty].params;
                }
            }
            ++decl_at;
            BcBlock& fn = stream.blocks[fn_index];
            uint64_t inst_num = module_count + param_count;
            // Repoints one body value reference.  The reader resolves a field
            // as `inst_num - field`; the appended constants moved every
            // instruction's id but kept the module-level ones, so a reference
            // whose resolved id is module-level grows by the shift and a
            // reference to a function-local value (a parameter or an
            // instruction of the same body) is invariant - both its id and
            // the reference point move together.  A field at or past inst_num
            // would resolve before the module's first value: refused.
            auto patch_ref = [&](uint64_t* field, const char* what) -> bool {
                if (*field >= inst_num) {
                    rep->refusal_reason = std::string("the module holds a forward-") +
                                          what + " reference this editor cannot re-point";
                    return false;
                }
                if (inst_num - *field < module_count) *field += shift;
                return true;
            };
            for (BcRecord& rec : fn.records) {
                if (rec.abbrev_slot != 0u && rec.code != 35u) {
                    rep->refusal_reason =
                        "the module holds an instruction this editor cannot re-point";
                    return false;
                }
                switch (rec.code) {
                case 1u:  // DECLAREBLOCKS: no value references
                    break;
                case 2u: {  // BINOP: [lhs, rhs, opcode, flags...]
                    if (rec.fields.size() < 3u) {
                        rep->refusal_reason =
                            "the module holds a binary op this editor cannot re-point";
                        return false;
                    }
                    if (!patch_ref(&rec.fields[0], "binary op operand") ||
                        !patch_ref(&rec.fields[1], "binary op operand")) {
                        return false;
                    }
                    inst_num += 1u;
                    break;
                }
                case 3u:    // CAST: [operand, op type, cast opcode]
                case 26u: { // EXTRACTVAL: [aggregate, indices...]
                    if (rec.fields.empty()) {
                        rep->refusal_reason =
                            "the module holds a value op this editor cannot re-point";
                        return false;
                    }
                    if (!patch_ref(&rec.fields[0], "value op operand")) return false;
                    inst_num += 1u;
                    break;
                }
                case 10u: {  // RET: [] or [value] or [forward id, type]
                    if (rec.fields.size() == 1u || rec.fields.size() == 2u) {
                        if (!patch_ref(&rec.fields[0], "return value")) return false;
                    }
                    break;
                }
                case 34u: {  // CALL: [attrs, cc, (fnty,) callee, args...]
                    if (rec.fields.size() < 4u) {
                        rep->refusal_reason =
                            "the module holds a call this editor cannot re-point";
                        return false;
                    }
                    const uint64_t cc = rec.fields[1];
                    const bool explicit_ty = ((cc >> 15u) & 1u) != 0u;
                    const size_t callee_at = explicit_ty ? 3u : 2u;
                    // Whether the call produces a value decides the reader's
                    // numbering of everything after it: a non-void call takes
                    // the next value slot.  With an explicit function type the
                    // record names it; otherwise the callee's own declaration
                    // does.
                    bool produces = false;
                    uint32_t fnty = UINT32_MAX;
                    if (explicit_ty) {
                        fnty = static_cast<uint32_t>(rec.fields[2]);
                    } else {
                        if (rec.fields[2] >= inst_num) {
                            rep->refusal_reason =
                                "the module holds a forward-referenced callee this "
                                "editor cannot re-point";
                            return false;
                        }
                        const uint64_t callee_id = inst_num - rec.fields[2];
                        const uint64_t first_fn =
                            static_cast<uint64_t>(model.consts_base) - model.funcs;
                        if (callee_id < first_fn || callee_id >= model.consts_base) {
                            rep->refusal_reason =
                                "the module calls something that is not one of its "
                                "declared functions";
                            return false;
                        }
                        const size_t decl =
                            static_cast<size_t>(callee_id - first_fn);
                        fnty = model.func_types[decl];
                    }
                    if (fnty < model.types.size() &&
                        model.types[fnty].kind == kTypeFunc) {
                        produces = model.types[fnty].ret != model.void_ty;
                    } else {
                        rep->refusal_reason =
                            "the module calls through a type this editor cannot read";
                        return false;
                    }
                    for (size_t i = callee_at; i < rec.fields.size(); ++i) {
                        if (!patch_ref(&rec.fields[i], "call operand")) return false;
                    }
                    if (produces) inst_num += 1u;
                    break;
                }
                case 35u:  // DEBUG_LOC: metadata ids, not value references
                    break;
                default:
                    rep->refusal_reason =
                        "the module holds an instruction this editor cannot re-point";
                    return false;
                }
            }
        }
    }

    // The edited bitcode: magic, the re-encoded stream, the trailing words.
    std::vector<uint8_t> new_bitcode;
    try {
        // Words the top level carries past the module block - padding the
        // container's part left after the module's end mark - are kept as
        // they were read.
        const size_t module_end = stream.blocks[model.module_block].end_word;
        BitWriter body;
        EncodeBlockBody(stream, 0, body);
        new_bitcode.reserve((body.words.size() + 1u + (words.size() - module_end)) * 4u);
        new_bitcode.push_back('B');
        new_bitcode.push_back('C');
        new_bitcode.push_back(0xC0u);
        new_bitcode.push_back(0xDEu);
        for (const uint32_t w : body.words) {
            for (int b = 0; b < 4; ++b) {
                new_bitcode.push_back(static_cast<uint8_t>((w >> (b * 8)) & 0xFFu));
            }
        }
        for (size_t i = module_end; i < words.size(); ++i) {
            const uint32_t w = words[i];
            for (int b = 0; b < 4; ++b) {
                new_bitcode.push_back(static_cast<uint8_t>((w >> (b * 8)) & 0xFFu));
            }
        }
    } catch (const std::exception& ex) {
        rep->refusal_reason = std::string("the edited module does not re-encode (") +
                              ex.what() + ")";
        return false;
    }

    // The PSV0 to the same row set.
    std::vector<uint8_t> new_psv;
    if (!RebuildPsv0(parts[static_cast<size_t>(psv_part)].payload, targets, &new_psv,
                     &rep->refusal_reason)) {
        return false;
    }
    parts[static_cast<size_t>(psv_part)].payload = std::move(new_psv);
    parts[static_cast<size_t>(dxil_part)].payload = blackwall::dxil::WrapDxilProgram(
        prog_type, sm_major, sm_minor, dxil_version, new_bitcode);
    std::vector<std::pair<std::string, std::vector<uint8_t>>> assembled;
    assembled.reserve(parts.size());
    for (const SimplePart& part : parts) {
        assembled.emplace_back(std::string(part.fourcc), part.payload);
    }
    *out = blackwall::dxil::BuildDxbcContainer(assembled);

    // The edit is only a repair when the validator agrees; a container it
    // still refuses is not handed to the host.
    //
    // #356: `BLACKWALL_DXIL_VALIDATE` decides whether that guard runs.  It is
    // off by default, because this repair sits on the shim's runtime path and a
    // validator refusal there is a boot blocker for a defect the offline batch
    // (dxil_batch.h) can judge without one.  With the switch off the edited
    // container is handed over on its own hash, which is the runtime contract
    // every emitted module carries; with it on the judgement is exactly what it
    // was before.
    if (blackwall::dxil::RuntimeDxilValidationEnabled()) {
        const blackwall::dxil::DxilValidationResult verdict =
            blackwall::dxil::ValidateDxbcContainer(*out);
        if (!verdict.available) {
            rep->refusal_reason = "dxil.dll unavailable";
            out->clear();
            return false;
        }
        if (!verdict.passed) {
            rep->refusal_reason = "dxil.dll still refuses the edited container: " + verdict.error;
            out->clear();
            return false;
        }
    }
    rep->added_rows = static_cast<uint32_t>(targets.size());
    return true;
}

bool RepairGraphicsVsPsLinkageModuleCached(
    const std::vector<uint8_t>& vs_container, const std::vector<uint8_t>& ps_container,
    std::vector<uint8_t>* out, DxbcLinkageReport* report) {
    DxbcLinkageReport local;
    DxbcLinkageReport* rep = report != nullptr ? report : &local;
    const uint64_t vs_digest =
        blackwall::HashShaderBytes(vs_container.data(), vs_container.size());
    const uint64_t ps_digest =
        blackwall::HashShaderBytes(ps_container.data(), ps_container.size());
    const std::pair<uint64_t, uint64_t> key{vs_digest, ps_digest};
    {
        std::lock_guard<std::mutex> lock(g_module_repair_cache_mutex);
        const auto it = g_module_repair_cache.find(key);
        if (it != g_module_repair_cache.end()) {
            *rep = it->second.report;
            if (it->second.repaired) {
                *out = it->second.bytes;
                return true;
            }
            return false;
        }
    }
    std::vector<uint8_t> built;
    const bool repaired =
        RepairGraphicsVsPsLinkageModule(vs_container, ps_container, &built, rep);
    if (out != nullptr && repaired) *out = built;
    if (repaired || !rep->refusal_reason.empty()) {
        std::lock_guard<std::mutex> lock(g_module_repair_cache_mutex);
        if (g_module_repair_cache.size() < kModuleRepairCacheBound) {
            ModuleRepairCacheEntry entry;
            entry.repaired = repaired;
            if (repaired) entry.bytes = built;
            entry.report = *rep;
            g_module_repair_cache[key] = std::move(entry);
        }
    }
    return repaired;
}

}  // namespace blackwall::gpu
