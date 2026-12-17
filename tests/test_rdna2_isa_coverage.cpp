// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #344: pin the decoder's encoding-family coverage.
//
// `tools/isa_coverage_manifest.txt` records which families the decoder models
// and which forms it deliberately does not, and
// `tools/isa_coverage_check.py` compares that record with AMD's public
// machine-readable ISA specification whenever an operator supplies a copy.  A
// record that is only read by a tool nobody can run is not a check, so this
// test holds the same file against the tables the decoder actually compiles:
// every declared family, its exact entry count and every opcode/name pair are
// read back out of `src/gpu/rdna2_opcodes.h` and asked of `LookupOpcodeName`.
// A table edit that skips the manifest, an entry renumbered, a count that no
// longer matches, a table that was added without a coverage decision, and a
// family the manifest calls absent that quietly appeared - each one fails here.
//
// The second half pins the encodings the issue names: the SDWA and DPP
// modifiers, the MIMG non-sequential address form, the `s_atc_probe` pair, the
// BVH traversals, and the tail dwords the decoder has to consume with the
// instruction that carries them.
//
// The middle section pins what the specification comparison produced: the
// absent list (empty since issue #461 closed the four LDS BVH stack forms), the
// names the decoder carries that the spec copy does not list (the four DS BVH
// stack forms among them), the two spellings of the legacy FMA forms, and the
// VOP3 format gap.

#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using blackwall::Status;
using blackwall::rdna2::DecodeFields;
using blackwall::rdna2::DecodeProgram;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftRdna2ToDxil;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::DppLanes;
using blackwall::rdna2::DppRow;
using blackwall::rdna2::DsFields;
using blackwall::rdna2::Encoding;
using blackwall::rdna2::ImageFields;
using blackwall::rdna2::Instruction;
using blackwall::rdna2::LookupOpcodeName;
using blackwall::rdna2::MimgElementCount;
using blackwall::rdna2::MimgElementSlot;
using blackwall::rdna2::Operand;
using blackwall::rdna2::SmemFields;
using blackwall::rdna2::ValuFields;

// Every check collects its failures instead of returning on the first one, so
// one run names everything that drifted.
std::vector<std::string> g_failures;

void Fail(const std::string& detail) { g_failures.push_back(detail); }

void Report(bool ok, const std::string& detail) {
    if (!ok) Fail(detail);
}

std::string Quote(const std::string& text) { return "'" + text + "'"; }

// Opcodes are printed in hex, three digits as the encoding tables write them.
// `std::to_string` behind a "0x" prefix is decimal, so a drift message named a
// decimal number as if it were hex: opcode 0x061 read as "0x97".
std::string Hex(uint32_t value) {
    static const char* const kDigits = "0123456789abcdef";
    std::string digits;
    do {
        digits.insert(digits.begin(), kDigits[value & 0xFu]);
        value >>= 4;
    } while (value != 0);
    while (digits.size() < 3) digits.insert(digits.begin(), '0');
    return digits;
}

std::string ReadFile(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return {};
    return std::string(std::istreambuf_iterator<char>(stream),
                       std::istreambuf_iterator<char>());
}

std::string Trim(std::string text) {
    size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

std::vector<std::string> SplitWords(const std::string& text) {
    std::vector<std::string> words;
    std::string word;
    for (char ch : text) {
        if (std::isspace(static_cast<unsigned char>(ch))) {
            if (!word.empty()) {
                words.push_back(word);
                word.clear();
            }
        } else {
            word.push_back(ch);
        }
    }
    if (!word.empty()) words.push_back(word);
    return words;
}

// --- the manifest ----------------------------------------------------------

struct ManifestFamily {
    std::string spec;      // the spec's own name for the family, e.g. "vop3"
    std::string table;     // the decoder's array, or "-" for a single form
    size_t count = 0;      // the exact number of entries it must hold
    std::string encoding;  // the decoder's enumerator, e.g. "Vop3"
};

struct ManifestForm {
    std::string name;
    std::string reason;
};

struct ManifestAlias {
    std::string decoder;
    std::string spec;
    std::string reason;
};

struct ManifestMirror {
    std::string target;
    std::string source;
    uint32_t base = 0;
    uint32_t span = 0;
};

struct Manifest {
    std::vector<ManifestFamily> modeled;
    std::vector<ManifestForm> absent;
    std::vector<ManifestForm> foreign;
    std::vector<ManifestForm> unlisted;
    std::vector<ManifestAlias> aliases;
    std::vector<ManifestMirror> mirrors;
};

std::optional<Encoding> EncodingFromName(const std::string& name) {
    static const std::pair<const char*, Encoding> kNames[] = {
        {"Sop2", Encoding::Sop2},       {"Sopk", Encoding::Sopk},
        {"Sop1", Encoding::Sop1},       {"Sopc", Encoding::Sopc},
        {"Sopp", Encoding::Sopp},       {"Smem", Encoding::Smem},
        {"Vop2", Encoding::Vop2},       {"Vop1", Encoding::Vop1},
        {"Vopc", Encoding::Vopc},       {"Vop3", Encoding::Vop3},
        {"Vop3p", Encoding::Vop3p},     {"Vintrp", Encoding::Vintrp},
        {"Ds", Encoding::Ds},           {"Mubuf", Encoding::Mubuf},
        {"Mtbuf", Encoding::Mtbuf},     {"Mimg", Encoding::Mimg},
        {"Exp", Encoding::Exp},         {"Flat", Encoding::Flat},
        {"Global", Encoding::Global},   {"Scratch", Encoding::Scratch},
    };
    for (const auto& [text, encoding] : kNames) {
        if (name == text) return encoding;
    }
    return std::nullopt;
}

constexpr size_t kEncodingCount = 20;

Manifest ReadManifest(const std::string& path) {
    Manifest manifest;
    const std::string text = ReadFile(path);
    if (text.empty()) {
        Fail("manifest is missing or empty: " + path);
        return manifest;
    }
    size_t line_no = 0;
    size_t at = 0;
    while (at <= text.size()) {
        const size_t end = text.find('\n', at);
        std::string line = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
        ++line_no;
        const size_t comment = line.find('#');
        if (comment != std::string::npos) line.erase(comment);
        const std::vector<std::string> words = SplitWords(Trim(line));
        if (!words.empty()) {
            const std::string where = path + ":" + std::to_string(line_no) + ": ";
            if (words[0] == "modeled") {
                if (words.size() != 5) {
                    Fail(where + "a modeled line needs four fields");
                } else {
                    ManifestFamily family;
                    family.spec = words[1];
                    family.table = words[2];
                    family.encoding = words[4];
                    try {
                        family.count = static_cast<size_t>(std::stoul(words[3]));
                    } catch (const std::exception&) {
                        Fail(where + "the count " + Quote(words[3]) + " is not a number");
                        family.count = static_cast<size_t>(-1);
                    }
                    manifest.modeled.push_back(family);
                }
            } else if (words[0] == "absent" || words[0] == "foreign" ||
                       words[0] == "unlisted") {
                if (words.size() < 3) {
                    Fail(where + "a " + words[0] + " line needs a name and a reason");
                } else {
                    ManifestForm form;
                    form.name = words[1];
                    for (size_t i = 2; i < words.size(); ++i) {
                        if (!form.reason.empty()) form.reason.push_back(' ');
                        form.reason += words[i];
                    }
                    std::vector<ManifestForm>& into =
                        words[0] == "absent" ? manifest.absent
                        : words[0] == "foreign" ? manifest.foreign
                                                : manifest.unlisted;
                    into.push_back(form);
                }
            } else if (words[0] == "alias") {
                if (words.size() < 4) {
                    Fail(where + "an alias line needs a decoder name, a spec name and a reason");
                } else {
                    ManifestAlias alias;
                    alias.decoder = words[1];
                    alias.spec = words[2];
                    for (size_t i = 3; i < words.size(); ++i) {
                        if (!alias.reason.empty()) alias.reason.push_back(' ');
                        alias.reason += words[i];
                    }
                    manifest.aliases.push_back(alias);
                }
            } else if (words[0] == "mirror") {
                if (words.size() != 5) {
                    Fail(where + "a mirror line needs four fields");
                } else {
                    ManifestMirror mirror;
                    mirror.target = words[1];
                    mirror.source = words[2];
                    try {
                        mirror.base = static_cast<uint32_t>(std::stoul(words[3], nullptr, 0));
                        mirror.span = static_cast<uint32_t>(std::stoul(words[4], nullptr, 0));
                    } catch (const std::exception&) {
                        Fail(where + "mirror base/span is not a number");
                    }
                    manifest.mirrors.push_back(mirror);
                }
            } else {
                Fail(where + "unknown directive " + Quote(words[0]));
            }
        }
        if (end == std::string::npos) break;
        at = end + 1;
    }
    return manifest;
}

// --- the decoder's tables, read back out of the header ---------------------

struct TableEntry {
    uint32_t opcode = 0;
    std::string name;
};

struct Table {
    std::vector<TableEntry> entries;
    long declared_count = -1;
};

uint32_t HexValue(char ch) {
    if (ch >= '0' && ch <= '9') return static_cast<uint32_t>(ch - '0');
    if (ch >= 'a' && ch <= 'f') return static_cast<uint32_t>(ch - 'a' + 10);
    return static_cast<uint32_t>(ch - 'A' + 10);
}

std::map<std::string, Table> ParseTables(const std::string& source) {
    std::map<std::string, Table> tables;
    const std::string marker = "inline constexpr OpcodeEntry ";
    size_t at = 0;
    while ((at = source.find(marker, at)) != std::string::npos) {
        const size_t name_at = at + marker.size();
        const size_t bracket = source.find("[] = {", name_at);
        if (bracket == std::string::npos) break;
        const std::string name = Trim(source.substr(name_at, bracket - name_at));
        const size_t body_at = bracket + std::strlen("[] = {");
        const size_t body_end = source.find("\n};", body_at);
        if (body_end == std::string::npos) break;
        const std::string body = source.substr(body_at, body_end - body_at);
        at = body_end;

        Table table;
        for (size_t i = 0; i < body.size(); ++i) {
            if (body[i] != '{') continue;
            size_t j = i + 1;
            while (j < body.size() && std::isspace(static_cast<unsigned char>(body[j]))) ++j;
            if (body.compare(j, 2, "0x") != 0) continue;
            j += 2;
            uint32_t opcode = 0;
            while (j < body.size() && std::isxdigit(static_cast<unsigned char>(body[j]))) {
                opcode = opcode * 16u + HexValue(body[j]);
                ++j;
            }
            while (j < body.size() && (std::isspace(static_cast<unsigned char>(body[j])) ||
                                       body[j] == ',')) {
                ++j;
            }
            if (j >= body.size() || body[j] != '"') continue;
            const size_t close = body.find('"', j + 1);
            if (close == std::string::npos) break;
            table.entries.push_back({opcode, body.substr(j + 1, close - j - 1)});
            i = close;
        }

        const std::string count_marker = name + "_COUNT = ";
        const size_t count_at = source.find(count_marker, body_end);
        if (count_at != std::string::npos) {
            size_t digits = count_at + count_marker.size();
            long value = 0;
            while (digits < source.size() && std::isdigit(static_cast<unsigned char>(source[digits]))) {
                value = value * 10 + (source[digits] - '0');
                ++digits;
            }
            table.declared_count = value;
        }
        tables[name] = table;
    }
    return tables;
}

// --- assembling one instruction, to ask the decoder what it makes of it -----

void Append(std::vector<uint8_t>& code, const std::vector<uint32_t>& words) {
    for (uint32_t word : words) {
        for (int i = 0; i < 4; ++i) {
            code.push_back(static_cast<uint8_t>((word >> (8 * i)) & 0xFFu));
        }
    }
}

// Every program ends with `s_endpgm` (SOPP 0x001) so `DecodeProgram` stops
// where the test's own instructions do instead of running off the end.
std::optional<std::vector<Instruction>> Decode(std::vector<uint32_t> words) {
    words.push_back((0x17Fu << 23) | (0x001u << 16));
    std::vector<uint8_t> code;
    Append(code, words);
    std::vector<Instruction> insts;
    const auto status = DecodeProgram(code.data(), code.size(), insts);
    if (!status.ok()) {
        Fail("the decoder refused a program this test built");
        return std::nullopt;
    }
    return insts;
}

uint32_t Vop1Word(uint32_t opcode, uint32_t vdst, uint32_t src0) {
    return (0x3Fu << 25) | ((opcode & 0xFFu) << 9) | ((vdst & 0xFFu) << 17) | (src0 & 0x1FFu);
}

uint32_t Vop2Word(uint32_t opcode, uint32_t vdst, uint32_t vsrc1, uint32_t src0) {
    return ((opcode & 0x7Fu) << 25) | ((vdst & 0xFFu) << 17) | ((vsrc1 & 0xFFu) << 9) |
           (src0 & 0x1FFu);
}

uint32_t Sop2Word(uint32_t opcode, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1) {
    return (0x2u << 30) | ((opcode & 0x7Fu) << 23) | ((sdst & 0x7Fu) << 16) |
           ((ssrc1 & 0xFFu) << 8) | (ssrc0 & 0xFFu);
}

uint32_t SopkWord(uint32_t opcode, uint32_t sdst, uint32_t simm) {
    return (0xBu << 28) | ((opcode & 0x1Fu) << 23) | ((sdst & 0x7Fu) << 16) | (simm & 0xFFFFu);
}

// VOP3: word 0 carries the encoding tag and the destination, word 1 the three
// sources.  The forms have no modifier word of their own.
std::vector<uint32_t> Vop3Words(uint32_t opcode, uint32_t vdst, uint32_t src0, uint32_t src1,
                                uint32_t src2) {
    const uint32_t w0 = (0x35u << 26) | ((opcode & 0x3FFu) << 16) | (vdst & 0xFFu);
    const uint32_t w1 = (src0 & 0x1FFu) | ((src1 & 0x1FFu) << 9) | ((src2 & 0x1FFu) << 18);
    return {w0, w1};
}

// MIMG: the opcode is split across word 0's low bit and bits 18-24; the NSA
// field in bits 1-2 is the number of extra address dwords that follow.
uint32_t MimgWord0(uint32_t opcode, uint32_t nsa, uint32_t dim, uint32_t dmask) {
    return (0x3Cu << 26) | ((nsa & 3u) << 1) | (((opcode >> 7) & 1u)) |
           ((opcode & 0x7Fu) << 18) | ((dim & 7u) << 3) | ((dmask & 0xFu) << 8);
}

uint32_t MimgWord1(uint32_t vaddr, uint32_t vdata, uint32_t srsrc, bool a16) {
    return (vaddr & 0xFFu) | ((vdata & 0xFFu) << 8) | (((srsrc >> 2) & 0x1Fu) << 16) |
           (a16 ? (1u << 30) : 0u);
}

uint32_t SmemWord0(uint32_t opcode, uint32_t sdata, uint32_t sbase) {
    return (0x3Du << 26) | ((opcode & 0xFFu) << 18) | ((sdata & 0x7Fu) << 6) |
           ((sbase & 0x3Fu) << 0);
}

}  // namespace

#include <set>

namespace {

// --- 1. the manifest against the tables the decoder compiles ---------------

void CheckInventory(const Manifest& manifest, const std::map<std::string, Table>& tables) {
    Report(manifest.modeled.size() == kEncodingCount,
           "the manifest models " + std::to_string(manifest.modeled.size()) +
               " families and the decoder has " + std::to_string(kEncodingCount) +
               " encodings");

    std::set<std::string> declared;
    std::set<std::string> encodings;
    for (const ManifestFamily& family : manifest.modeled) {
        const std::string where = "family " + Quote(family.spec) + ": ";
        const auto encoding = EncodingFromName(family.encoding);
        if (!encoding.has_value()) {
            Fail(where + "unknown encoding " + Quote(family.encoding));
            continue;
        }
        Report(encodings.insert(family.encoding).second,
               where + "encoding " + Quote(family.encoding) + " is declared twice");

        if (family.table == "-") {
            const char* name = LookupOpcodeName(*encoding, 0);
            Report(family.count == 1,
                   where + "a family with no table is one form and the manifest says " +
                       std::to_string(family.count));
            Report(name != nullptr && family.spec == name,
                   where + "the decoder names the single form " +
                       Quote(name ? name : "(nothing)") + " and the manifest calls the family " +
                       Quote(family.spec));
            continue;
        }

        Report(declared.insert(family.table).second,
               where + "table " + Quote(family.table) + " is declared twice");
        const auto it = tables.find(family.table);
        if (it == tables.end()) {
            Fail(where + "table " + Quote(family.table) + " is not in the opcode header");
            continue;
        }
        const Table& table = it->second;
        Report(table.entries.size() == family.count,
               where + "the manifest expects " + std::to_string(family.count) + " entries in " +
                   family.table + " and the table holds " +
                   std::to_string(table.entries.size()));
        Report(table.declared_count >= 0 &&
                   static_cast<size_t>(table.declared_count) == table.entries.size(),
               where + family.table + "_COUNT says " + std::to_string(table.declared_count) +
                   " and the table holds " + std::to_string(table.entries.size()) + " entries");

        std::set<std::string> names;
        for (size_t i = 0; i < table.entries.size(); ++i) {
            const TableEntry& entry = table.entries[i];
            if (i > 0) {
                Report(table.entries[i - 1].opcode < entry.opcode,
                       where + family.table + " is not strictly ascending at opcode 0x" +
                           Hex(entry.opcode) + "; the decoder binary-searches it");
            }
            Report(names.insert(entry.name).second,
                   where + family.table + " names " + Quote(entry.name) + " twice");
            const char* looked_up =
                LookupOpcodeName(*encoding, static_cast<uint16_t>(entry.opcode));
            Report(looked_up != nullptr && entry.name == looked_up,
                   where + family.table + " holds 0x" + Hex(entry.opcode) + " " +
                       Quote(entry.name) + " and the decoder answers " +
                       Quote(looked_up ? looked_up : "(nothing)"));
        }
    }

    for (const auto& name_and_table : tables) {
        Report(declared.count(name_and_table.first) != 0,
               "the opcode header holds table " + Quote(name_and_table.first) +
                   " and the manifest has no line for it");
    }

    Report(manifest.mirrors.size() == 4,
           "the manifest declares " + std::to_string(manifest.mirrors.size()) +
               " mirror block(s) and VOP3 has 4");
    for (const ManifestMirror& mirror : manifest.mirrors) {
        Report(mirror.target == "vop3",
               "unexpected mirror target " + Quote(mirror.target));
        Report(mirror.span > 0, "mirror for " + Quote(mirror.source) + " has zero span");
    }
}

// --- 2. the forms the manifest calls absent stay absent --------------------

bool AnyTableHolds(const std::map<std::string, Table>& tables, const std::string& name,
                   std::string* table, uint32_t* opcode) {
    for (const auto& named : tables) {
        for (const TableEntry& entry : named.second.entries) {
            if (entry.name != name) continue;
            if (table != nullptr) *table = named.first;
            if (opcode != nullptr) *opcode = entry.opcode;
            return true;
        }
    }
    return false;
}

void CheckAbsentForms(const Manifest& manifest, const std::map<std::string, Table>& tables) {
    for (const std::vector<ManifestForm>* list : {&manifest.absent, &manifest.foreign}) {
        for (const ManifestForm& form : *list) {
            std::string table;
            uint32_t opcode = 0;
            const bool held = AnyTableHolds(tables, form.name, &table, &opcode);
            Report(!held, "the manifest records " + Quote(form.name) + " as not modeled and " +
                              table + " holds it at opcode 0x" + Hex(opcode) +
                              "; update the manifest in the same commit");
        }
    }
}

// --- 3. the coverage record the specification comparison produced ----------
//
// The comparison against AMD's RDNA2 ISA specification (2026-08 release) opened
// three lists this file keeps: what the decoder still does not model, what the
// decoder names and the specification copy does not list, and the two spellings
// of one instruction.  Each one is pinned by name, so a decoder change that
// closes, opens or re-spells a form fails here until the record is updated with
// it.  These counts are the ones the comparison reported; a change in any of
// them is a coverage decision and belongs in the commit that makes it.

// Issue #461 modelled the last four absent forms (the LDS BVH stack), so the
// absent list is empty and the four names join the unlisted names the spec copy
// does not carry: 70 SMEM, 35 DS, 2 VOP3, 3 VOP2, SOP1 and SOPP.
constexpr size_t kAbsentForms = 0;
constexpr size_t kUnlistedForms = 112;  // 70 SMEM, 35 DS, 2 VOP3, 3 VOP2, SOP1, SOPP
constexpr size_t kAliasForms = 2;

void CheckCoverageRecord(const Manifest& manifest, const std::map<std::string, Table>& tables) {
    Report(manifest.absent.size() == kAbsentForms,
           "the manifest records " + std::to_string(manifest.absent.size()) +
               " form(s) as not modeled and the specification comparison recorded " +
               std::to_string(kAbsentForms));
    Report(manifest.unlisted.size() == kUnlistedForms,
           "the manifest records " + std::to_string(manifest.unlisted.size()) +
               " name(s) the spec copy does not list and the comparison recorded " +
               std::to_string(kUnlistedForms));
    Report(manifest.aliases.size() == kAliasForms,
           "the manifest records " + std::to_string(manifest.aliases.size()) +
               " spelling difference(s) and the comparison recorded " +
               std::to_string(kAliasForms));

    std::set<std::string> recorded;
    for (const ManifestForm& form : manifest.absent) recorded.insert(form.name);
    Report(recorded.size() == kAbsentForms,
           "the absent list holds " + std::to_string(recorded.size()) +
               " distinct names and no form is recorded absent any more");

    // A form recorded as unlisted is a name the decoder carries, so the record
    // rots if the decoder drops it.  A recorded spelling difference needs both
    // spellings to still exist to mean anything.
    for (const ManifestForm& form : manifest.unlisted) {
        Report(AnyTableHolds(tables, form.name, nullptr, nullptr),
               "the manifest records " + Quote(form.name) +
                   " as a name the spec copy does not list and no table holds it");
    }
    for (const ManifestAlias& alias : manifest.aliases) {
        Report(AnyTableHolds(tables, alias.decoder, nullptr, nullptr),
               "the manifest records " + Quote(alias.decoder) +
                   " under another spelling and no table holds it");
        Report(alias.decoder != alias.spec, "the manifest records " + Quote(alias.decoder) +
                                                " as a spelling difference with itself");
        Report(!AnyTableHolds(tables, alias.spec, nullptr, nullptr),
               "the decoder already uses the spec's spelling " + Quote(alias.spec) +
                   "; the alias line has done its job");
    }

    // The VOP3 encoding carries the promoted VOP1, VOP2 and VOPC opcodes as well
    // as the forms only VOP3 has.  The decoder's table stops at the VOP3-only
    // range, so 312 of the specification's VOP3 opcodes can be named through
    // another family's table but not through a VOP3 entry; name resolution reads
    // that table through the block layout `CheckVop3NameResolution` pins, so
    // every one of them still names its instruction.  Adding a promoted form to
    // this table is a coverage decision, and this check and the record change
    // together when it is taken.
    const auto vop3 = tables.find("VOP3");
    if (vop3 == tables.end() || vop3->second.entries.empty()) {
        Fail("the VOP3 table is missing from the opcode header");
        return;
    }
    uint32_t lowest = vop3->second.entries.front().opcode;
    for (const TableEntry& entry : vop3->second.entries) {
        if (entry.opcode < lowest) lowest = entry.opcode;
    }
    Report(lowest >= 0x140u,
           "the VOP3 table now holds opcode 0x" + Hex(lowest) +
               ", below the VOP3-only range; the promoted forms were added, so the "
               "VOP3 format-gap entry in the manifest and the report change with it");
}

// --- 2b. the VOP3 encoding's name resolution (issue #416) ------------------

// The VOP3 encoding carries the VOP1, VOP2, VOPC and VINTRP operations as well
// as the VOP3-only forms, in one opcode field with a fixed block layout.  Name
// resolution has to read the block an opcode sits in; the 312 opcodes of the
// specification's VOP3 encoding that the VOP3 table does not hold are the other
// families' operations, not missing instructions.  These are the boundaries the
// comparison in reports/i344-isa-coverage-report-2026-12-15.md section 8.4
// measured, and each one is pinned separately so a change to any of them names
// itself.
constexpr uint32_t kVop3VopcBase = 0x000;   // VOPC folded into the low block
constexpr uint32_t kVop3Vop2Base = 0x100;   // VOP2 ops sit here at +0x100
constexpr uint32_t kVop3Vop1Base = 0x180;   // VOP1 ops sit here at +0x180
constexpr uint32_t kVop3VintrpBase = 0x200; // VINTRP ops sit here at +0x200

std::string NameOf(Encoding encoding, uint32_t opcode) {
    const char* name = LookupOpcodeName(encoding, static_cast<uint16_t>(opcode));
    return name == nullptr ? std::string("(nothing)") : std::string(name);
}

void CheckVop3NameResolution(const std::map<std::string, Table>& tables) {
    // The comparison's own example: a VOP3-encoded v_add_f32 is the VOP2 form
    // at 0x103 and used to come back empty.  Both paths are checked - the
    // lookup a caller makes, and the name a decoded instruction carries.
    Report(NameOf(Encoding::Vop3, 0x103) == "v_add_f32",
           "a VOP3-encoded v_add_f32 (opcode 0x103) resolved to " +
               Quote(NameOf(Encoding::Vop3, 0x103)) + " instead of 'v_add_f32'");
    const auto decoded = Decode(Vop3Words(0x103, 2, 0x100, 0x101, 0x102));
    if (!decoded.has_value() || decoded->empty()) {
        Fail("a VOP3-encoded v_add_f32 program did not decode");
    } else {
        const Instruction& inst = decoded->front();
        Report(inst.encoding == Encoding::Vop3 && inst.opcode == 0x103,
               "the VOP3-encoded v_add_f32 program decoded as the wrong encoding");
        Report(inst.name != nullptr && std::string_view(inst.name) == "v_add_f32",
               "the decoded VOP3-encoded v_add_f32 carries " +
                   Quote(inst.name == nullptr ? "(nothing)" : inst.name) +
                   " as its name");
    }

    // One sampled opcode per mirrored block, with the name its own table gives
    // it.  These are literal on purpose: reading the expected name back out of
    // the same table would agree with any offset.
    const std::pair<Encoding, std::pair<uint32_t, const char*>> sampled[] = {
        {Encoding::Vop3, {0x000, "v_cmp_f_f32"}},        // VOPC 0x000
        {Encoding::Vop3, {0x003, "v_cmp_le_f32"}},       // VOPC 0x003
        {Encoding::Vop3, {0x103, "v_add_f32"}},          // VOP2 0x003
        {Encoding::Vop3, {0x108, "v_mul_f32"}},          // VOP2 0x008
        {Encoding::Vop3, {0x180, "v_nop"}},              // VOP1 0x000
        {Encoding::Vop3, {0x181, "v_mov_b32"}},          // VOP1 0x001
        {Encoding::Vop3, {0x200, "v_interp_p1_f32"}},    // VINTRP 0x000
        {Encoding::Vop3, {0x201, "v_interp_p2_f32"}},    // VINTRP 0x001
        {Encoding::Vop3, {0x202, "v_interp_mov_f32"}},   // VINTRP 0x002
        // The VOP3-only forms are still named from the VOP3 table, including
        // the one that sits inside the VINTRP block.
        {Encoding::Vop3, {0x140, "v_mad_legacy_f32"}},
        {Encoding::Vop3, {0x14b, "v_fma_f32"}},
        {Encoding::Vop3, {0x2ff, "v_lshlrev_b64"}},
        {Encoding::Vop3, {0x37f, "v_add_nc_i32"}},
        // The VINTRP encoding itself is unchanged by any of this.
        {Encoding::Vintrp, {0x000, "v_interp_p1_f32"}},
    };
    for (const auto& [encoding, probe] : sampled) {
        const std::string got = NameOf(encoding, probe.first);
        Report(got == probe.second,
               std::string("opcode 0x") + Hex(probe.first) +
                   (encoding == Encoding::Vop3 ? " through the VOP3 encoding" :
                                                " through the VINTRP encoding") +
                   " resolved to " + Quote(got) + " instead of " + Quote(probe.second));
    }

    // Every entry of the four mirrored tables resolves through the VOP3
    // encoding at its block's offset.  This is the pin that makes the offsets a
    // stated fact: if the VOP3 table ever gains a row inside a mirrored block,
    // the row shadows an entry here and the shadowing is named below rather
    // than silently changing what a program decodes to.
    struct Block {
        const char* table;
        uint32_t base;
        uint32_t span;
    };
    const Block blocks[] = {
        {"VOPC", kVop3VopcBase, 0x100u},
        {"VOP2", kVop3Vop2Base, 0x40u},
        {"VOP1", kVop3Vop1Base, 0x80u},
        {"VINTRP", kVop3VintrpBase, 0x100u},
    };
    size_t mirrored = 0;
    for (const Block& block : blocks) {
        const auto table = tables.find(block.table);
        if (table == tables.end()) {
            Fail(std::string("the ") + block.table + " table is missing from the opcode header");
            continue;
        }
        for (const TableEntry& entry : table->second.entries) {
            if (entry.opcode >= block.span) {
                Fail(std::string("the ") + block.table + " table holds opcode 0x" +
                     Hex(entry.opcode) + ", outside the block the VOP3 encoding maps it to");
                continue;
            }
            const uint32_t slot = block.base + entry.opcode;
            ++mirrored;
            const std::string got = NameOf(Encoding::Vop3, slot);
            Report(got == entry.name,
                   std::string("the ") + block.table + " mirror at 0x" + Hex(slot) +
                       " resolved to " + Quote(got) + " and the table names " +
                       Quote(entry.name) + "; the VOP3 table holds a row that shadows "
                       "the mirror, or the block offset moved");
        }
    }

    // Nothing else answers: an opcode no block holds stays empty instead of
    // borrowing a neighbour's name.  These are the gaps the tables leave.
    const uint32_t empty[] = {0x040u, 0x0afu, 0x13fu, 0x17fu, 0x1feu, 0x2feu, 0x3ffu};
    for (const uint32_t opcode : empty) {
        const std::string got = NameOf(Encoding::Vop3, opcode);
        Report(got == "(nothing)",
               "opcode 0x" + Hex(opcode) + " names no instruction in any block and the "
               "decoder answered " + Quote(got));
    }

    // The stale statement this issue closed: the comparison called 312 of the
    // specification's 426 VOP3 opcodes a format gap.  Every one of those 312 is
    // one of these mirrored entries, so the count of opcodes the VOP3 encoding
    // names is the five tables' entries, with the VOP3 table's own rows counted
    // once.  If a table grows, this moves with the manifest's counts.
    const auto vop3_table = tables.find("VOP3");
    const size_t vop3_rows = vop3_table == tables.end() ? 0u : vop3_table->second.entries.size();
    size_t named = 0;
    for (uint32_t opcode = 0; opcode < 0x400u; ++opcode) {
        if (NameOf(Encoding::Vop3, opcode) != "(nothing)") ++named;
    }
    Report(named == mirrored + vop3_rows,
           "the VOP3 encoding names " + std::to_string(named) + " opcodes and the five "
           "tables hold " + std::to_string(mirrored) + " mirrored + " +
           std::to_string(vop3_rows) + " VOP3 entries");
}

// --- 3. the encodings the issue names -------------------------------------

const ValuFields* Valu(const blackwall::rdna2::DecodedFields& fields) {
    return std::get_if<ValuFields>(&fields);
}

const ImageFields* Image(const blackwall::rdna2::DecodedFields& fields) {
    return std::get_if<ImageFields>(&fields);
}

const SmemFields* Smem(const blackwall::rdna2::DecodedFields& fields) {
    return std::get_if<SmemFields>(&fields);
}

const DsFields* Ds(const blackwall::rdna2::DecodedFields& fields) {
    return std::get_if<DsFields>(&fields);
}

void CheckSdwa() {
    // v_add_f32 v2, v5, v9 under a SDWA selector: the second dword carries the
    // four selects, and the decoder has to consume it with the instruction.
    const uint32_t ext = 5u | (1u << 8) | (2u << 11) | (3u << 16) | (1u << 23) | (4u << 24);
    const auto insts = Decode({Vop2Word(0x003, 2, 9, 0xF9), ext});
    if (!insts.has_value() || insts->empty()) return;
    const Instruction& inst = insts->front();
    Report(inst.name != nullptr && std::string_view(inst.name) == "v_add_f32",
           "the SDWA program did not decode as v_add_f32");
    Report(inst.words.size() == 2,
           "an SDWA form carries one selector dword and the decoder took " +
               std::to_string(inst.words.size()) + " words");

    const auto fields = DecodeFields(inst);
    const ValuFields* valu = Valu(fields);
    if (valu == nullptr) {
        Fail("the SDWA form did not decode to vector ALU fields");
        return;
    }
    Report(valu->sdwa.has_value(), "the SDWA selector was not modelled");
    Report(!valu->dpp.has_value(), "an SDWA form also reported a DPP control");
    if (!valu->sdwa.has_value()) return;
    Report(valu->sdwa->dst_sel == 1, "SDWA dst_sel decoded wrong");
    Report(valu->sdwa->dst_unused == 2, "SDWA dst_unused decoded wrong");
    Report(valu->sdwa->src_sel[0] == 3, "SDWA src0 select decoded wrong");
    Report(valu->sdwa->src_sel[1] == 4, "SDWA src1 select decoded wrong");
    Report(valu->sdwa->sext == 0, "SDWA sign-extension bits decoded wrong");
    Report(!valu->clamp && valu->omod == 0, "SDWA clamp/omod decoded wrong");
    Report(!valu->src.empty() && valu->src[0].kind == Operand::Kind::Scalar &&
               valu->src[0].code == 5,
           "the SDWA form's first source is not the register its selector names");
    Report(valu->src.size() == 2 && valu->src[1].kind == Operand::Kind::Vector &&
               valu->src[1].code == 9,
           "the SDWA form's second source is not the vector register its bit names");

    // A plain VOP1 must not grow a modifier it did not carry.
    const auto plain = Decode({Vop1Word(0x001, 2, 0)});
    if (plain.has_value() && !plain->empty()) {
        const auto plain_fields = DecodeFields(plain->front());
        const ValuFields* plain_valu = Valu(plain_fields);
        if (plain_valu != nullptr) {
            Report(!plain_valu->sdwa.has_value() && !plain_valu->dpp.has_value(),
                   "a plain v_mov_b32 reported a modifier");
            Report(plain->front().words.size() == 1,
                   "a plain v_mov_b32 took more than one dword");
        }
    }
}

void CheckDpp() {
    // The row control: a 9-bit selector, the row and bank masks and the bound
    // and fetch-inactive bits, all in the second dword.
    const uint32_t row_ext = 7u | (0x101u << 8) | (1u << 18) | (0x5u << 24) | (0xFu << 28);
    const auto row = Decode({Vop1Word(0x001, 2, 0xFA), row_ext});
    if (row.has_value() && !row->empty()) {
        Report(row->front().words.size() == 2,
               "a DPP row control carries one dword and the decoder took " +
                   std::to_string(row->front().words.size()));
        const auto fields = DecodeFields(row->front());
        const ValuFields* valu = Valu(fields);
        if (valu == nullptr || !valu->dpp.has_value()) {
            Fail("the DPP row control did not decode to vector ALU fields");
        } else {
            const DppRow* dpp = std::get_if<DppRow>(&*valu->dpp);
            if (dpp == nullptr) {
                Fail("the DPP row control did not decode to a row");
            } else {
                Report(dpp->ctrl == 0x101u, "DPP ctrl decoded wrong");
                Report(dpp->bank_mask == 0x5u, "DPP bank mask decoded wrong");
                Report(dpp->row_mask == 0xFu, "DPP row mask decoded wrong");
                Report(!dpp->bound_ctrl, "DPP bound_ctrl decoded wrong");
                Report(dpp->fi, "DPP fi decoded wrong");
            }
            Report(!valu->sdwa.has_value(), "a DPP form also reported an SDWA selector");
            Report(valu->src.size() == 1 && valu->src[0].kind == Operand::Kind::Vector &&
                       valu->src[0].code == 7,
                   "the DPP form's first source is not the register the row reads");
        }
    }

    // The two DPP8 forms differ in one bit: `fi` says the fetch is inactive.
    const uint32_t lanes_ext = 0x0000FF00u;
    for (const uint32_t marker : {0xE9u, 0xEAu}) {
        const auto lanes = Decode({Vop1Word(0x001, 2, marker), lanes_ext});
        if (!lanes.has_value() || lanes->empty()) continue;
        const auto fields = DecodeFields(lanes->front());
        const ValuFields* valu = Valu(fields);
        if (valu == nullptr || !valu->dpp.has_value()) {
            Fail("the DPP8 form did not decode to vector ALU fields");
            continue;
        }
        const DppLanes* dpp = std::get_if<DppLanes>(&*valu->dpp);
        if (dpp == nullptr) {
            Fail("the DPP8 control did not decode to a lane selector");
            continue;
        }
        Report(dpp->sel == (lanes_ext >> 8), "the DPP8 selector decoded wrong");
        Report(dpp->fi == (marker == 0xEAu), "the DPP8 fetch-inactive bit decoded wrong");
    }

    // VOP3 has no SDWA or DPP modifier word in this ISA; nothing may invent one.
    const auto vop3 = Decode(Vop3Words(0x14b, 2, 0, 1, 2));
    if (vop3.has_value() && !vop3->empty()) {
        const auto fields = DecodeFields(vop3->front());
        const ValuFields* valu = Valu(fields);
        if (valu != nullptr) {
            Report(!valu->sdwa.has_value() && !valu->dpp.has_value(),
                   "a VOP3 form reported a modifier this ISA does not encode");
        }
    }
}

void CheckMimgNsa() {
    // image_load, dim 1: two packed coordinates in one address register.
    const auto packed = Decode({MimgWord0(0x000, 0, 1, 0x1), MimgWord1(0, 4, 8, false)});
    if (packed.has_value() && !packed->empty()) {
        const Instruction& inst = packed->front();
        Report(inst.name != nullptr && std::string_view(inst.name) == "image_load",
               "the MIMG program did not decode as image_load");
        Report(inst.words.size() == 2,
               "a MIMG form with no NSA dword took " + std::to_string(inst.words.size()) +
                   " words");
        const auto fields = DecodeFields(inst);
        const ImageFields* img = Image(fields);
        if (img != nullptr) {
            Report(img->addr.size() == 1, "the packed address form has one address operand");
            Report(!img->addr.empty() && img->addr[0].dwords == 2,
                   "the packed address operand is not two dwords");
        }
    }

    // The non-sequential address form: each extra coordinate arrives as its own
    // register in the dword that follows, and the instruction is that much longer.
    const auto nsa = Decode({MimgWord0(0x000, 2, 1, 0x1), MimgWord1(0, 4, 8, false),
                             0x00000504u, 0u});
    if (nsa.has_value() && !nsa->empty()) {
        const Instruction& inst = nsa->front();
        Report(inst.words.size() == 4,
               "a MIMG form with two NSA dwords took " + std::to_string(inst.words.size()) +
                   " words");
        const auto fields = DecodeFields(inst);
        const ImageFields* img = Image(fields);
        if (img != nullptr) {
            Report(img->addr.size() == 2,
                   "the NSA form has " + std::to_string(img->addr.size()) +
                       " address operands and the encoding asks for two");
            if (img->addr.size() == 2) {
                Report(img->addr[0].dwords == 1 && img->addr[1].dwords == 1,
                       "an NSA address operand is not one register wide");
                Report(img->addr[1].code == 4,
                       "the NSA form did not read its extra address from the following dword");
            }
        }
    }
}

void CheckAtcProbe() {
    const char* probe = LookupOpcodeName(Encoding::Smem, 0x026u);
    const char* probe_buffer = LookupOpcodeName(Encoding::Smem, 0x027u);
    Report(probe != nullptr && std::string_view(probe) == "s_atc_probe",
           "the decoder no longer names s_atc_probe at 0x026");
    Report(probe_buffer != nullptr && std::string_view(probe_buffer) == "s_atc_probe_buffer",
           "the decoder no longer names s_atc_probe_buffer at 0x027");
    if (probe == nullptr || probe_buffer == nullptr) return;

    struct Case {
        uint32_t opcode;
        const char* name;
        uint32_t base_dwords;
    };
    for (const Case& one : {Case{0x026u, "s_atc_probe", 2u},
                            Case{0x027u, "s_atc_probe_buffer", 4u}}) {
        const auto insts = Decode({SmemWord0(one.opcode, 30, 4), 0u});
        if (!insts.has_value() || insts->empty()) continue;
        const Instruction& inst = insts->front();
        const std::string what(one.name);
        Report(inst.name != nullptr && what == inst.name,
               "the SMEM program did not decode as " + what);
        Report(inst.words.size() == 2,
               what + " took " + std::to_string(inst.words.size()) + " words");
        const auto fields = DecodeFields(inst);
        const SmemFields* smem = Smem(fields);
        if (smem == nullptr) {
            Fail(what + " did not decode to SMEM fields");
            continue;
        }
        // Neither probe reads or writes a register: the field it carries is a
        // mask, so it is a literal and not a data operand.
        Report(smem->data.has_value() && smem->data->kind == Operand::Kind::Literal &&
                   smem->data->literal == 30,
               what + " does not carry its mask as a literal");
        Report(smem->base.dwords == one.base_dwords,
               what + " reads its resource as " + std::to_string(smem->base.dwords) +
                   " dwords");
        Report(!smem->cache.glc && !smem->cache.dlc,
               what + " reported a cache policy the form does not have");
    }
}

void CheckBvh() {
    struct Case {
        uint32_t opcode;
        const char* name;
        uint32_t a16_off;
        uint32_t a16_on;
    };
    for (const Case& which : {Case{0x0E6u, "image_bvh_intersect_ray", 11u, 8u},
                              Case{0x0E7u, "image_bvh64_intersect_ray", 12u, 9u}}) {
        const char* named = LookupOpcodeName(Encoding::Mimg, static_cast<uint16_t>(which.opcode));
        Report(named != nullptr && std::string_view(named) == which.name,
               std::string("the decoder no longer names ") + which.name);
        const std::string what(which.name);
        for (const bool a16 : {false, true}) {
            const auto insts =
                Decode({MimgWord0(which.opcode, 0, 1, 0x1), MimgWord1(0, 4, 8, a16)});
            if (!insts.has_value() || insts->empty()) continue;
            const auto fields = DecodeFields(insts->front());
            const ImageFields* img = Image(fields);
            if (img == nullptr) {
                Fail(what + " did not decode to image fields");
                continue;
            }
            const uint32_t expected = a16 ? which.a16_on : which.a16_off;
            const uint32_t seen = img->addr.empty() ? 0u : img->addr[0].dwords;
            Report(seen == expected,
                   what + (a16 ? " with a16" : "") + " reads " + std::to_string(seen) +
                       " address dwords and the ISA asks for " + std::to_string(expected));
            Report(insts->front().words.size() == 2,
                   what + " took " + std::to_string(insts->front().words.size()) + " words");
        }
    }
}

// --- 6. the 27 MIMG forms and the VOP3P dot product (issue #417) ----------

// The comparison against the specification copy found 28 instructions the
// decoder named nowhere: 27 in MIMG and one in VOP3P.  Each one now has its
// opcode slot, and the clauses below pin the facts that make the slot useful:
// the name the table answers, the number of dwords the data operand spans, and
// the number of address dwords the form reads.  The opcodes are literal on
// purpose; reading them back out of the table would agree with any slot.

struct ImageForm {
    uint32_t opcode;
    const char* name;
};

// The 27 forms the specification lists and the table carries, by family.
const ImageForm kImageForms[] = {
    // Multi-channel loads and stores.
    {0x042, "image_load_by2"},
    {0x043, "image_load_by4"},
    {0x04a, "image_load_mip_by2"},
    {0x04b, "image_load_mip_by4"},
    {0x052, "image_store_by2"},
    {0x053, "image_store_by4"},
    {0x05a, "image_store_mip_by2"},
    {0x05b, "image_store_mip_by4"},
    // Half-precision gathers.
    {0x061, "image_gather4h"},
    {0x062, "image_gather4h_pck"},
    {0x063, "image_gather8h_pck"},
    // Packed-channel loads and stores.
    {0x070, "image_load_pck2"},
    {0x071, "image_load_pck4"},
    {0x073, "image_load_mip_pck2"},
    {0x074, "image_load_mip_pck4"},
    {0x076, "image_store_pck2"},
    {0x077, "image_store_pck4"},
    {0x079, "image_store_mip_pck2"},
    {0x07a, "image_store_mip_pck4"},
    // 16-bit derivative sample forms.
    {0x0e8, "image_sample_cd_g16"},
    {0x0e9, "image_sample_cd_cl_g16"},
    {0x0ea, "image_sample_c_cd_g16"},
    {0x0eb, "image_sample_c_cd_cl_g16"},
    {0x0ec, "image_sample_cd_o_g16"},
    {0x0ed, "image_sample_cd_cl_o_g16"},
    {0x0ee, "image_sample_c_cd_o_g16"},
    {0x0ef, "image_sample_c_cd_cl_o_g16"},
};

struct DecodedImage {
    bool ok = false;
    Instruction inst{};
    ImageFields img{};
};

DecodedImage DecodeImageForm(uint32_t opcode, uint32_t dim, uint32_t dmask,
                             uint32_t vaddr, uint32_t vdata, uint32_t srsrc,
                             bool a16 = false) {
    DecodedImage out;
    const auto insts =
        Decode({MimgWord0(opcode, 0, dim, dmask), MimgWord1(vaddr, vdata, srsrc, a16)});
    if (!insts.has_value() || insts->empty()) return out;
    out.inst = insts->front();
    const auto fields = DecodeFields(out.inst);
    const ImageFields* img = Image(fields);
    if (img == nullptr) return out;
    out.img = *img;
    out.ok = true;
    return out;
}

void CheckImageFormsModeled() {
    for (const ImageForm& form : kImageForms) {
        const std::string got = NameOf(Encoding::Mimg, form.opcode);
        Report(got == form.name,
               "MIMG opcode 0x" + Hex(form.opcode) + " resolves to " + Quote(got) +
                   " instead of " + Quote(form.name));
        const DecodedImage decoded = DecodeImageForm(form.opcode, 1, 0x1, 0, 4, 8);
        if (!decoded.ok) {
            Fail(std::string(form.name) + " did not decode to MIMG fields");
            continue;
        }
        Report(decoded.inst.encoding == Encoding::Mimg && decoded.inst.opcode == form.opcode,
               std::string(form.name) + " decoded as the wrong opcode");
        Report(decoded.inst.name != nullptr && std::string_view(decoded.inst.name) == form.name,
               std::string(form.name) + " decoded carrying " +
                   Quote(decoded.inst.name == nullptr ? "(nothing)" : decoded.inst.name) +
                   " as its name");
        Report(decoded.inst.words.size() == 2,
               std::string(form.name) + " took " + std::to_string(decoded.inst.words.size()) +
                   " words with no NSA dword");
    }
}

void CheckMimgMultiElement() {
    // One dword per component the DMASK selects, once per horizontal element.
    // Dim 1 is a 2D view: two coordinates, one more for a mip form.
    struct Case {
        uint32_t opcode;
        const char* name;
        uint32_t dmask;
        uint8_t data;
        uint8_t addr;
    };
    const Case cases[] = {
        {0x042, "image_load_by2", 0x1, 2, 2},
        {0x042, "image_load_by2", 0x3, 4, 2},
        {0x043, "image_load_by4", 0x1, 4, 2},
        {0x04a, "image_load_mip_by2", 0x1, 2, 3},
        {0x04b, "image_load_mip_by4", 0x1, 4, 3},
        {0x052, "image_store_by2", 0x3, 4, 2},
        {0x053, "image_store_by4", 0x1, 4, 2},
        {0x05a, "image_store_mip_by2", 0x1, 2, 3},
        {0x05b, "image_store_mip_by4", 0x1, 4, 3},
        {0x070, "image_load_pck2", 0x3, 4, 2},
        {0x071, "image_load_pck4", 0x1, 4, 2},
        {0x073, "image_load_mip_pck2", 0x1, 2, 3},
        {0x074, "image_load_mip_pck4", 0x1, 4, 3},
        {0x076, "image_store_pck2", 0x1, 2, 2},
        {0x077, "image_store_pck4", 0x1, 4, 2},
        {0x079, "image_store_mip_pck2", 0x1, 2, 3},
        {0x07a, "image_store_mip_pck4", 0x1, 4, 3},
    };
    for (const Case& one : cases) {
        const DecodedImage decoded = DecodeImageForm(one.opcode, 1, one.dmask, 0, 4, 8);
        if (!decoded.ok) {
            Fail(std::string(one.name) + " did not decode to MIMG fields");
            continue;
        }
        const std::string where = std::string(one.name) + " with DMASK 0x" + Hex(one.dmask) + ": ";
        Report(decoded.img.data.dwords == one.data,
               where + "the data operand spans " + std::to_string(decoded.img.data.dwords) +
                   " dwords instead of " + std::to_string(one.data));
        Report(decoded.img.addr.size() == 1 && decoded.img.addr[0].dwords == one.addr,
               where + "the address operand is not " + std::to_string(one.addr) + " dwords");
        Report(!decoded.img.sampler.has_value(), where + "an unsampled form named a sampler");
        Report(decoded.img.rsrc.dwords == 8, where + "the resource is not eight dwords");
    }
}

// --- issue #456: generic `image_load` DMASK-driven data span (0x000) ---------
//
// This pins the generic `image_load` at opcode 0x000, whose element count rides
// in DMASK: DMASK 0x3 reads two components (two data dwords) and DMASK 0xf
// reads four components (four data dwords).  It intentionally does NOT pin
// `image_load_by2`/`image_load_by4`; those are distinct forms already modeled
// at opcode 0x042/0x043 (from #430) and pinned separately by
// CheckMimgMultiElement.  `CheckImageLoadMultiChannel` only pins that opcode
// 0x000 still resolves to `image_load` and reports the DMASK-driven data span.

void CheckImageLoadMultiChannel() {
    struct Case {
        uint32_t opcode;
        uint32_t dmask;
        uint8_t data;
        const char* what;
    };
    const Case cases[] = {
        {0x000, 0x3, 2, "image_load DMASK 0x3 reads two components"},
        {0x000, 0xf, 4, "image_load DMASK 0xf reads four components"},
    };
    for (const Case& one : cases) {
        const DecodedImage decoded = DecodeImageForm(one.opcode, 1, one.dmask, 0, 4, 8);
        if (!decoded.ok) {
            Fail(std::string("image_load DMASK 0x") + Hex(one.dmask) +
                 " did not decode to MIMG fields");
            continue;
        }
        const std::string where = std::string(one.what) + ": ";
        Report(decoded.inst.encoding == Encoding::Mimg && decoded.inst.opcode == one.opcode,
               where + "decoded as the wrong encoding/opcode");
        Report(decoded.inst.name != nullptr &&
                   std::string_view(decoded.inst.name) == "image_load",
               where + "decoded carrying " +
                   Quote(decoded.inst.name == nullptr ? "(nothing)" : decoded.inst.name) +
                   " instead of 'image_load'");
        Report(decoded.img.data.dwords == one.data,
               where + "the data operand spans " +
                   std::to_string(decoded.img.data.dwords) +
                   " dwords instead of " + std::to_string(one.data));
        Report(decoded.img.dmask == one.dmask, where + "the DMASK did not survive decoding");
    }
}

void CheckMimgHalfGather() {
    // A gather reads one dword per texel of one component, and the half forms
    // carry two of them per dword.  The packed forms take the channel count
    // from the DMASK.
    struct Case {
        uint32_t opcode;
        const char* name;
        uint32_t dmask;
        uint8_t data;
    };
    const Case cases[] = {
        {0x061, "image_gather4h", 0x1, 2},
        {0x062, "image_gather4h_pck", 0x1, 2},
        {0x062, "image_gather4h_pck", 0x3, 4},
        {0x063, "image_gather8h_pck", 0x1, 4},
        {0x063, "image_gather8h_pck", 0x3, 8},
    };
    for (const Case& one : cases) {
        const DecodedImage decoded = DecodeImageForm(one.opcode, 1, one.dmask, 0, 4, 8);
        if (!decoded.ok) {
            Fail(std::string(one.name) + " did not decode to MIMG fields");
            continue;
        }
        const std::string where = std::string(one.name) + " with DMASK 0x" + Hex(one.dmask) + ": ";
        Report(decoded.img.data.dwords == one.data,
               where + "the data operand spans " + std::to_string(decoded.img.data.dwords) +
                   " dwords instead of " + std::to_string(one.data));
        Report(decoded.img.sampler.has_value(), where + "a gather named no sampler");
        Report(decoded.img.addr.size() == 1 && decoded.img.addr[0].dwords == 2,
               where + "a 2D gather does not read two address dwords");
        Report(decoded.img.dmask == one.dmask, where + "the DMASK did not survive decoding");
    }
}

void CheckMimgSampleG16() {
    // The 16-bit derivative block: each axis' gradients take two dwords instead
    // of three, which is the width the specification declares for these forms
    // (224 bits at three coordinates against 288 for the dword form).  The
    // dword forms are pinned beside them so the rule stays scoped to `_g16`.
    struct Case {
        uint32_t opcode;
        const char* name;
        uint8_t addr;
    };
    const Case cases[] = {
        {0x068, "image_sample_cd", 9},
        {0x022, "image_sample_d", 9},
        {0x0a2, "image_sample_d_g16", 7},
        {0x0e8, "image_sample_cd_g16", 7},
        {0x0e9, "image_sample_cd_cl_g16", 8},
        {0x0ea, "image_sample_c_cd_g16", 8},
        {0x0eb, "image_sample_c_cd_cl_g16", 9},
        {0x0ec, "image_sample_cd_o_g16", 8},
        {0x0ed, "image_sample_cd_cl_o_g16", 9},
        {0x0ee, "image_sample_c_cd_o_g16", 9},
        {0x0ef, "image_sample_c_cd_cl_o_g16", 10},
        {0x03b, "image_sample_c_d_cl_o", 12},
        {0x0bb, "image_sample_c_d_cl_o_g16", 10},
    };
    for (const Case& one : cases) {
        // Dim 2 is a 3D view: three coordinates and three gradients, the
        // widest the form's address field takes.
        const DecodedImage decoded = DecodeImageForm(one.opcode, 2, 0x5, 0, 4, 8);
        if (!decoded.ok) {
            Fail(std::string(one.name) + " did not decode to MIMG fields");
            continue;
        }
        const std::string where = std::string(one.name) + " at three coordinates: ";
        Report(decoded.img.addr.size() == 1 && decoded.img.addr[0].dwords == one.addr,
               where + "the address operand reads " +
                   std::to_string(decoded.img.addr.empty() ? 0 : decoded.img.addr[0].dwords) +
                   " dwords instead of " + std::to_string(one.addr));
        Report(decoded.img.data.dwords == 2,
               where + "DMASK 0x5 does not give the data operand two dwords");
        Report(decoded.img.sampler.has_value(), where + "a sample named no sampler");
    }

    // A16 composes with the `_g16` rule instead of being bypassed by it: the
    // gradients are already packed under `_g16`, and A16 packs the coordinates
    // as well.  The dword forms halve both, so `image_sample_cd` at three
    // coordinates drops from nine dwords to six; `image_sample_cd_g16` reads
    // the same six, and a `c`/`cl`/`o` `_g16` form keeps its whole dwords on top.
    const Case a16_cases[] = {
        {0x068, "image_sample_cd", 6},
        {0x0a2, "image_sample_d_g16", 6},
        {0x0e8, "image_sample_cd_g16", 6},
        {0x0ef, "image_sample_c_cd_cl_o_g16", 8},
    };
    for (const Case& one : a16_cases) {
        const DecodedImage decoded = DecodeImageForm(one.opcode, 2, 0x5, 0, 4, 8, true);
        if (!decoded.ok) {
            Fail(std::string(one.name) + " with a16 did not decode to MIMG fields");
            continue;
        }
        const std::string where =
            std::string(one.name) + " at three coordinates with a16: ";
        Report(decoded.img.a16, where + "the A16 bit did not survive decoding");
        Report(decoded.img.addr.size() == 1 && decoded.img.addr[0].dwords == one.addr,
               where + "the address operand reads " +
                   std::to_string(decoded.img.addr.empty() ? 0 : decoded.img.addr[0].dwords) +
                   " dwords instead of " + std::to_string(one.addr));
    }
}

void CheckVop3pDot8() {
    // The signed 8-element 4-bit dot product: three sources, one destination dword, and
    // a literal tail when a source is the literal.
    Report(NameOf(Encoding::Vop3p, 0x018) == "v_dot8_i32_i4",
           "VOP3P opcode 0x018 resolved to " + Quote(NameOf(Encoding::Vop3p, 0x018)) +
               " instead of 'v_dot8_i32_i4'");
    auto words = [](uint32_t src0, uint32_t src1, uint32_t src2) {
        return std::vector<uint32_t>{0x33u << 26 | (0x018u << 16) | 0x2u,
                                     (src0 & 0x1FFu) | ((src1 & 0x1FFu) << 9) |
                                         ((src2 & 0x1FFu) << 18)};
    };
    const auto plain = Decode(words(0x100, 0x101, 0x102));
    if (!plain.has_value() || plain->empty()) {
        Fail("a v_dot8_i32_i4 program did not decode");
    } else {
        const Instruction& inst = plain->front();
        Report(inst.encoding == Encoding::Vop3p && inst.opcode == 0x018,
               "a v_dot8_i32_i4 program decoded as the wrong encoding or opcode");
        Report(inst.name != nullptr && std::string_view(inst.name) == "v_dot8_i32_i4",
               "a v_dot8_i32_i4 program decoded carrying " +
                   Quote(inst.name == nullptr ? "(nothing)" : inst.name) + " as its name");
        Report(inst.words.size() == 2,
               "a v_dot8_i32_i4 form with no literal took " +
                   std::to_string(inst.words.size()) + " words");
        const auto fields = DecodeFields(inst);
        const ValuFields* valu = Valu(fields);
        if (valu == nullptr) {
            Fail("v_dot8_i32_i4 did not decode to VALU fields");
        } else {
            Report(valu->src.size() == 3,
                   "v_dot8_i32_i4 decoded " + std::to_string(valu->src.size()) +
                       " sources instead of three");
            Report(valu->dst.has_value() && valu->dst->dwords == 1,
                   "v_dot8_i32_i4 wrote a destination that is not one dword");
        }
    }
    auto literal = words(0x100, 0x101, 0xFF);
    literal.push_back(0x0F0F0F0Fu);
    const auto with_literal = Decode(literal);
    if (!with_literal.has_value() || with_literal->empty()) {
        Fail("a v_dot8_i32_i4 program with a literal source did not decode");
    } else {
        const Instruction& inst = with_literal->front();
        Report(inst.words.size() == 3,
               "v_dot8_i32_i4 with a literal source took " +
                   std::to_string(inst.words.size()) + " words instead of three");
        const auto fields = DecodeFields(inst);
        const ValuFields* valu = Valu(fields);
        if (valu != nullptr && valu->src.size() == 3) {
            Report(valu->src[2].kind == Operand::Kind::Literal &&
                       valu->src[2].literal == 0x0F0F0F0Fu,
                   "v_dot8_i32_i4 did not take its literal as the third source");
        } else {
            Fail("v_dot8_i32_i4 with a literal source did not decode to three sources");
        }
    }
}

// --- Reading a lifted module's texture calls back (issue #630) --------------
//
// The coordinate increment a multi-element form passes to every element after
// the first only shows in the emitted module, and `image_load_by2` versus
// `image_load` would differ by module bytes alone even if the increment were
// left out.  The reader below mirrors `dxil::BitcodeModule::Write`'s
// unabbreviated records, the same framing `test_rdna2_cfg` uses for issue
// #512: it numbers the entry function's values, resolves each call's callee
// through the symbol table, and records what produced each call argument and
// the integer constants the module declares.

struct C630Record {
    uint64_t code = 0;
    std::vector<uint64_t> ops;
};

struct C630Block {
    uint64_t id = 0;
    std::vector<C630Record> recs;
    std::vector<C630Block> kids;
};

struct C630Cursor {
    std::vector<uint32_t> words;
    size_t at = 0;
    uint32_t bit = 0;
    bool ok = true;

    uint64_t Bits(uint32_t n) {
        uint64_t v = 0;
        for (uint32_t i = 0; i < n; ++i) {
            if (!ok || at >= words.size()) {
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

bool ReadC630Block(C630Cursor& cur, uint32_t width, C630Block& out) {
    for (;;) {
        if (!cur.ok) return false;
        const uint64_t kind = cur.Bits(width);
        if (!cur.ok) return false;
        if (kind == 0) return true;
        if (kind == 1) {
            const uint64_t id = cur.Vbr(8);
            const uint64_t w = cur.Vbr(4);
            cur.Align();
            (void)cur.Bits(32);
            if (!cur.ok) return false;
            C630Block child;
            child.id = id;
            if (!ReadC630Block(cur, static_cast<uint32_t>(w), child)) return false;
            cur.Align();
            out.kids.push_back(child);
        } else if (kind == 3) {
            C630Record rec;
            rec.code = cur.Vbr(6);
            const uint64_t n = cur.Vbr(6);
            for (uint64_t i = 0; i < n && cur.ok; ++i) rec.ops.push_back(cur.Vbr(6));
            if (!cur.ok) return false;
            out.recs.push_back(rec);
        } else {
            return false;
        }
    }
}

struct C630Call {
    std::string callee;
    std::vector<uint64_t> args;  // absolute value ids
};

// What an instruction record defines: its bitcode code, and for a binary
// operator the two operands and the operator code.
struct C630Value {
    uint64_t code = 0;
    uint64_t sub = 0;
    std::vector<uint64_t> args;
};

uint32_t LeU32C630(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t LeU32C630(const std::vector<uint8_t>& v, size_t off) {
    if (off + 4u > v.size()) return 0;
    return LeU32C630(v.data() + off);
}

// Reads the entry function's calls, the defining instruction of every value,
// and the module's integer constants out of a lifted container.
bool ReadC630Calls(const std::vector<uint8_t>& dxbc, std::vector<C630Call>& calls,
                   std::map<uint64_t, C630Value>& values,
                   std::map<uint64_t, int64_t>& const_ints) {
    calls.clear();
    values.clear();
    const_ints.clear();
    if (dxbc.size() < 32u || std::memcmp(dxbc.data(), "DXBC", 4) != 0) return false;
    const uint32_t chunk_count = LeU32C630(dxbc, 28u);
    const uint8_t* bitcode = nullptr;
    size_t bitcode_size = 0;
    for (uint32_t i = 0; i < chunk_count; ++i) {
        const size_t off = LeU32C630(dxbc, 32u + 4u * static_cast<size_t>(i));
        if (off + 8u > dxbc.size()) continue;
        if (std::memcmp(dxbc.data() + off, "DXIL", 4) != 0) continue;
        const uint32_t chunk_size = LeU32C630(dxbc, off + 4u);
        if (chunk_size < 24u || off + 8u + chunk_size > dxbc.size()) return false;
        const size_t payload = off + 8u;
        const uint32_t bc_size = LeU32C630(dxbc, payload + 20u);
        if (24u + static_cast<size_t>(bc_size) > chunk_size) return false;
        bitcode = dxbc.data() + payload + 24u;
        bitcode_size = bc_size;
        break;
    }
    if (bitcode == nullptr || bitcode_size < 8u) return false;
    if (bitcode[0] != 'B' || bitcode[1] != 'C' || bitcode[2] != 0xC0 || bitcode[3] != 0xDE) {
        return false;
    }
    C630Cursor cur;
    cur.words.reserve(bitcode_size / 4u);
    for (size_t i = 0; i + 4u <= bitcode_size; i += 4u) {
        cur.words.push_back(LeU32C630(bitcode + i));
    }
    cur.at = 1;  // the four magic bytes are one whole word
    if (cur.Bits(2) != 1) return false;
    const uint64_t module_id = cur.Vbr(8);
    const uint64_t module_width = cur.Vbr(4);
    cur.Align();
    (void)cur.Bits(32);
    if (!cur.ok || module_id != 8u || module_width != 3u) return false;
    C630Block module;
    if (!ReadC630Block(cur, 3, module)) return false;

    const C630Block* type_block = nullptr;
    const C630Block* const_block = nullptr;
    const C630Block* symtab = nullptr;
    const C630Block* fn_block = nullptr;
    for (const C630Block& kid : module.kids) {
        if (kid.id == 17u) type_block = &kid;
        if (kid.id == 11u) const_block = &kid;
        if (kid.id == 14u) symtab = &kid;
        if (kid.id == 12u && fn_block == nullptr) fn_block = &kid;
    }
    if (type_block == nullptr || const_block == nullptr || symtab == nullptr ||
        fn_block == nullptr) {
        return false;
    }

    std::vector<char> type_kind;
    std::vector<uint32_t> type_ret;
    for (const C630Record& rec : type_block->recs) {
        if (rec.code == 2u) {
            type_kind.push_back('V');
            type_ret.push_back(0u);
        } else if (rec.code == 3u || rec.code == 4u) {
            type_kind.push_back(rec.code == 3u ? 'F' : 'D');
            type_ret.push_back(0u);
        } else if (rec.code == 7u) {
            type_kind.push_back('I');
            type_ret.push_back(0u);
        } else if (rec.code == 8u) {
            type_kind.push_back('P');
            type_ret.push_back(0u);
        } else if (rec.code == 11u) {
            type_kind.push_back('A');
            type_ret.push_back(0u);
        } else if (rec.code == 18u || rec.code == 20u) {
            type_kind.push_back('S');
            type_ret.push_back(0u);
        } else if (rec.code == 21u) {
            type_kind.push_back('N');
            type_ret.push_back(rec.ops.size() > 1u ? static_cast<uint32_t>(rec.ops[1]) : 0u);
        }
    }

    struct C630Fn {
        uint32_t ty = 0;
        bool body = false;
    };
    std::vector<C630Fn> funcs;
    for (const C630Record& rec : module.recs) {
        if (rec.code == 8u && rec.ops.size() >= 3u) {
            C630Fn d;
            d.ty = static_cast<uint32_t>(rec.ops[0]);
            d.body = rec.ops[2] == 0u;
            funcs.push_back(d);
        }
    }
    size_t num_globals = 0;
    for (const C630Record& rec : module.recs) {
        if (rec.code == 7u) ++num_globals;
    }

    // Constants: record 1 switches the type and defines nothing; 3, 4, 6 and 7
    // each define one constant.  An integer constant is zig-zag encoded.
    size_t const_index = 0;
    for (const C630Record& rec : const_block->recs) {
        if (rec.code == 1u) continue;
        if (rec.code != 3u && rec.code != 4u && rec.code != 6u && rec.code != 7u) continue;
        if (rec.code == 4u && !rec.ops.empty()) {
            const uint64_t enc = rec.ops[0];
            const int64_t value = (enc & 1ULL) != 0ULL
                                      ? -static_cast<int64_t>(enc >> 1)
                                      : static_cast<int64_t>(enc >> 1);
            const_ints[num_globals + funcs.size() + const_index] = value;
        }
        ++const_index;
    }

    // The symbol table names the globals first and the declared functions after
    // them, in the order the module declares them.
    std::vector<std::string> symbols;
    for (const C630Record& rec : symtab->recs) {
        if (rec.code != 1u || rec.ops.empty()) continue;
        const size_t idx = static_cast<size_t>(rec.ops[0]);
        std::string name;
        for (size_t i = 1u; i < rec.ops.size(); ++i) {
            name.push_back(static_cast<char>(rec.ops[i] & 0xFFu));
        }
        if (symbols.size() <= idx) symbols.resize(idx + 1u);
        symbols[idx] = name;
    }
    std::vector<std::string> func_names;
    for (size_t i = 0; i < funcs.size(); ++i) {
        const size_t idx = num_globals + i;
        func_names.push_back(idx < symbols.size() ? symbols[idx] : std::string());
    }

    size_t body_func = funcs.size();
    for (size_t i = 0; i < funcs.size(); ++i) {
        if (funcs[i].body) {
            body_func = i;
            break;
        }
    }
    if (body_func == funcs.size()) return false;
    const uint32_t body_ty = funcs[body_func].ty;
    if (body_ty >= type_kind.size() || type_kind[body_ty] != 'N') return false;
    size_t param_count = 0;
    size_t type_index = 0;
    for (const C630Record& rec : type_block->recs) {
        const bool defines_type = rec.code == 2u || rec.code == 3u || rec.code == 4u ||
                                  rec.code == 7u || rec.code == 8u || rec.code == 11u ||
                                  rec.code == 18u || rec.code == 20u || rec.code == 21u;
        if (!defines_type) continue;
        if (type_index == body_ty && rec.code == 21u) {
            param_count = rec.ops.size() > 2u ? rec.ops.size() - 2u : 0u;
        }
        ++type_index;
    }

    uint64_t next_id = num_globals + funcs.size() + const_index + param_count;
    for (const C630Record& rec : fn_block->recs) {
        if (rec.code == 1u) continue;  // the function block's own count header
        if (rec.code == 10u || rec.code == 11u) continue;  // terminators
        bool produces = rec.code != 44u;  // a store writes no value
        C630Value def;
        def.code = rec.code;
        if (rec.code == 2u && rec.ops.size() >= 3u) {
            // Binary operator: operand 0, operand 1, operator code.
            def.args.push_back(next_id - rec.ops[0]);
            def.args.push_back(next_id - rec.ops[1]);
            def.sub = rec.ops[2];
        }
        if (rec.code == 34u && rec.ops.size() >= 4u) {
            // Call: flags, function type, the callee relative, then the
            // arguments.
            const uint64_t callee_abs = next_id - rec.ops[3];
            const uint64_t fi =
                callee_abs >= num_globals ? callee_abs - num_globals : funcs.size();
            C630Call call;
            if (fi < funcs.size()) {
                call.callee = func_names[fi];
                const uint32_t fty = funcs[fi].ty;
                if (fty < type_kind.size() && type_kind[fty] == 'N') {
                    const uint32_t rt = type_ret[fty];
                    produces = rt >= type_kind.size() || type_kind[rt] != 'V';
                }
            }
            for (size_t i = 4u; i < rec.ops.size(); ++i) {
                call.args.push_back(next_id - rec.ops[i]);
            }
            calls.push_back(std::move(call));
        }
        if (produces) {
            values[next_id] = std::move(def);
            ++next_id;
        }
    }
    return true;
}

// Pins the coordinate a multi-element texture op passes to its second element:
// the first element uses the program's own coordinate and the second calls the
// same op at an i32 add of that coordinate and the literal 1.  `store_form`
// selects which argument position of the call carries x.
void CheckC630CoordinateIncrement(const std::vector<uint8_t>& dxbc, const char* callee,
                                  bool store_form, const char* label) {
    std::vector<C630Call> calls;
    std::map<uint64_t, C630Value> values;
    std::map<uint64_t, int64_t> const_ints;
    const bool read = ReadC630Calls(dxbc, calls, values, const_ints);
    Report(read, std::string(label) + ": could not read the lifted module back");
    if (!read) return;
    std::vector<uint64_t> x_ids;
    for (const C630Call& call : calls) {
        if (call.callee != callee) continue;
        const size_t xi = store_form ? 2u : 3u;
        if (call.args.size() <= xi) continue;
        x_ids.push_back(call.args[xi]);
    }
    Report(x_ids.size() == 2u, std::string(label) + ": expected two " + callee +
                                    " calls, found " + std::to_string(x_ids.size()));
    if (x_ids.size() != 2u) return;
    Report(x_ids[0] != x_ids[1],
           std::string(label) +
               ": both elements passed the same coordinate, the x + element increment is missing");
    const auto def = values.find(x_ids[1]);
    Report(def != values.end() && def->second.code == 2u && def->second.sub == 0u,
           std::string(label) + ": the second element's coordinate is not an add instruction");
    if (def == values.end() || def->second.code != 2u || def->second.sub != 0u) return;
    Report(def->second.args.size() == 2u && def->second.args[0] == x_ids[0],
           std::string(label) +
               ": the add does not start from the first element's coordinate");
    bool unit = false;
    if (def->second.args.size() == 2u) {
        const auto c = const_ints.find(def->second.args[1]);
        unit = c != const_ints.end() && c->second == 1;
    }
    Report(unit, std::string(label) + ": the coordinate add does not add the element index 1");
}

// Issue #630: the eight un-packed multi-element image forms lift.  Issue #417
// had named them as gaps because the lowering modelled one texel per image
// instruction, so a `_by2` load lowered as its single-element sibling would
// have answered a different question silently.  The element count and the
// element-to-register rule now live in `src/gpu/rdna2_isa.cpp`
// (`MimgElementCount`, `MimgElementSlot`); the checks below pin both against
// hand-computed answers, require each of the eight forms to lift with nothing
// in `LiftReport::unsupported_opcodes`, require `kReject` to accept them, and
// require the pairs a wrong lowering would collapse to differ.  `test_rdna2_stages`
// puts one program per form through `dxil.dll`.
void CheckMimgUnpackedMultiElementLift() {
    // The element count per form: two for `_by2`, four for `_by4`, one for the
    // single-element siblings.
    struct CountCase {
        const char* name;
        uint8_t elements;
    };
    const CountCase counts[] = {
        {"image_load_by2", 2},      {"image_load_by4", 4},
        {"image_load_mip_by2", 2},  {"image_load_mip_by4", 4},
        {"image_store_by2", 2},     {"image_store_by4", 4},
        {"image_store_mip_by2", 2}, {"image_store_mip_by4", 4},
        {"image_load", 1},          {"image_store_mip", 1},
    };
    for (const CountCase& one : counts) {
        Report(MimgElementCount(one.name) == one.elements,
               std::string(one.name) + " reports " +
                   std::to_string(MimgElementCount(one.name)) + " element(s) instead of " +
                   std::to_string(one.elements));
    }
    // The element-to-register mapping, element-major and one dword per
    // DMASK-selected component: hand-computed answers.  Two components (DMASK
    // 0x3) put element 0 in slots 0 and 1 and element 1 in 2 and 3; one
    // component puts element 3 in slot 3; the selected components are counted,
    // not the channel numbers, so DMASK 0xC (channels 2 and 3) puts element 1's
    // second selected component in slot 3; a full DMASK 0xF puts element 1's
    // fourth component in slot 7; an empty DMASK still spans one dword per
    // element.
    struct SlotCase {
        uint8_t dmask;
        uint32_t element;
        uint32_t selected;
        uint32_t slot;
    };
    const SlotCase slots[] = {
        {0x3, 0, 0, 0}, {0x3, 0, 1, 1}, {0x3, 1, 0, 2}, {0x3, 1, 1, 3},
        {0x1, 3, 0, 3}, {0xC, 1, 1, 3}, {0xF, 1, 3, 7}, {0x0, 2, 0, 2},
    };
    for (const SlotCase& one : slots) {
        const uint32_t got = MimgElementSlot(one.dmask, one.element, one.selected);
        Report(got == one.slot,
               "MimgElementSlot(dmask 0x" + Hex(one.dmask) + ", element " +
                   std::to_string(one.element) + ", selected " +
                   std::to_string(one.selected) + ") answers " + std::to_string(got) +
                   " instead of " + std::to_string(one.slot));
    }

    // One program per form, with v0..v7 initialised to distinct inline
    // constants so every read is visible in the module.
    auto program = [](uint32_t opcode, uint32_t dmask) {
        NativeProgram prog{};
        prog.stage = HwStage::Cs;
        prog.threads = {64u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 32;
        prog.sgprs = 32;
        prog.lds_bytes = 1024u;
        const uint32_t kConsts[8] = {240u, 242u, 244u, 246u, 248u, 241u, 243u, 245u};
        std::vector<uint32_t> words;
        for (uint32_t v = 0; v < 8u; ++v) {
            words.push_back(Vop1Word(0x001u, v, kConsts[v]));  // v_mov_b32 v, const
        }
        words.push_back(MimgWord0(opcode, 0, 1, dmask));
        words.push_back(MimgWord1(0, 4, 8, false));
        words.push_back((0x17Fu << 23) | (1u << 16));  // s_endpgm
        for (uint32_t w : words) {
            for (int i = 0; i < 4; ++i) {
                prog.code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
            }
        }
        return prog;
    };

    struct FormCase {
        uint32_t opcode;
        const char* name;
        uint32_t dmask;
        uint8_t data_dwords;
    };
    // The data span each case decodes to: `N x popcount(DMASK)`, so a `_by4`
    // form with one component selected writes four destination dwords and a
    // `_by2` form with two selected reads four.
    const FormCase forms[] = {
        {0x042, "image_load_by2", 0x3, 4},      {0x043, "image_load_by4", 0x1, 4},
        {0x04a, "image_load_mip_by2", 0x1, 2},  {0x04b, "image_load_mip_by4", 0x1, 4},
        {0x052, "image_store_by2", 0x3, 4},     {0x053, "image_store_by4", 0x1, 4},
        {0x05a, "image_store_mip_by2", 0x1, 2}, {0x05b, "image_store_mip_by4", 0x1, 4},
    };
    std::vector<std::vector<uint8_t>> modules;
    for (const FormCase& one : forms) {
        const DecodedImage decoded = DecodeImageForm(one.opcode, 1, one.dmask, 0, 4, 8);
        if (!decoded.ok) {
            Fail(std::string(one.name) + " did not decode to MIMG fields");
            continue;
        }
        Report(decoded.img.data.dwords == one.data_dwords,
               std::string(one.name) + " decoded a data operand of " +
                   std::to_string(decoded.img.data.dwords) + " dwords instead of " +
                   std::to_string(one.data_dwords));
        const NativeProgram prog = program(one.opcode, one.dmask);
        LiftOptions unoptimized{};
        unoptimized.optimize = false;
        std::vector<uint8_t> dxbc;
        LiftReport report{};
        const Status st = LiftRdna2ToDxil(prog, dxbc, unoptimized, &report);
        Report(st.ok(), std::string(one.name) + " did not lift: " +
                            (st.ok() ? "" : st.message));
        Report(report.unsupported_opcodes.empty(),
               std::string(one.name) + " was still named as an unsupported gap");
        Report(!dxbc.empty(), std::string(one.name) + " produced no DXBC container");
        modules.push_back(std::move(dxbc));

        // The strict policy accepts the form: nothing in the program is a gap.
        LiftOptions strict{};
        strict.optimize = false;
        strict.unsupported_opcode = LiftOptions::UnsupportedOpcode::kReject;
        std::vector<uint8_t> strict_dxbc;
        LiftReport strict_report{};
        const Status strict_st = LiftRdna2ToDxil(prog, strict_dxbc, strict, &strict_report);
        Report(strict_st.ok(), std::string(one.name) + " was refused under kReject: " +
                                   (strict_st.ok() ? "" : strict_st.message));
        Report(strict_report.unsupported_opcodes.empty(),
               std::string(one.name) + " named a gap under kReject");
    }
    // The eight forms are eight distinct modules: a lowering that ignored the
    // element count, the mip level or the store direction would collapse one
    // form onto another.
    for (size_t i = 0; i < modules.size(); ++i) {
        for (size_t j = i + 1u; j < modules.size(); ++j) {
            if (!modules[i].empty() && modules[i] == modules[j]) {
                Fail(std::string(forms[i].name) + " and " + forms[j].name +
                     " produced the same module");
            }
        }
    }
    // A `_by2` program differs from its one-texel sibling `image_load` under
    // the same operand registers and DMASK, so the element count reaches the
    // module instead of the form falling back to a single texel.
    std::vector<uint8_t> sibling_dxbc;
    {
        LiftOptions unoptimized{};
        unoptimized.optimize = false;
        LiftReport sibling_report{};
        const Status st = LiftRdna2ToDxil(program(0x000u, 0x3u), sibling_dxbc, unoptimized,
                                          &sibling_report);
        Report(st.ok(), "a program with the image_load sibling did not lift");
    }
    Report(!modules.empty() && modules[0] != sibling_dxbc,
           "an image_load_by2 program lifted to the same module as its image_load sibling");
    // The coordinate increment the second element relies on: in the lifted
    // module the second call's x is an i32 add of the first element's
    // coordinate and the literal 1, for a load and for a store.
    if (!modules.empty()) {
        CheckC630CoordinateIncrement(modules[0], "dx.op.textureLoad.f32", false,
                                     "image_load_by2");
    }
    std::vector<uint8_t> store_by2_dxbc;
    {
        LiftOptions unoptimized{};
        unoptimized.optimize = false;
        LiftReport store_report{};
        const Status st = LiftRdna2ToDxil(program(0x052u, 0x3u), store_by2_dxbc, unoptimized,
                                          &store_report);
        Report(st.ok(), "an image_store_by2 program did not lift for the coordinate check");
        Report(store_report.unsupported_opcodes.empty(),
               "image_store_by2 named a gap while lifting for the coordinate check");
    }
    CheckC630CoordinateIncrement(store_by2_dxbc, "dx.op.textureStore.f32", true,
                                 "image_store_by2");
}

// Issue #459: the 11 MIMG packed-channel and half-precision forms that the lift
// used to name as gaps now lower.  Each one lifts with no gap named for it, so
// the form reaches its lowering instead of being zero-filled, and the module it
// produces is validated against dxil.dll in `test_rdna2_stages`.  The operand
// VGPRs are initialised to distinct inline constants so the lowering reads real
// values and the eleven modules are pairwise distinct.
void CheckMimgPackedAndHalfLift() {
    struct Case {
        uint32_t opcode;
        const char* name;
        uint32_t dmask;
        bool sampled;
    };
    const Case cases[] = {
        {0x061, "image_gather4h", 0x1, true},
        {0x062, "image_gather4h_pck", 0x3, true},
        {0x063, "image_gather8h_pck", 0x1, true},
        {0x070, "image_load_pck2", 0x3, false},
        {0x071, "image_load_pck4", 0x1, false},
        {0x073, "image_load_mip_pck2", 0x1, false},
        {0x074, "image_load_mip_pck4", 0x1, false},
        {0x076, "image_store_pck2", 0x3, false},
        {0x077, "image_store_pck4", 0x1, false},
        {0x079, "image_store_mip_pck2", 0x1, false},
        {0x07a, "image_store_mip_pck4", 0x1, false},
    };
    // v0..v2 hold the address dwords and v4..v7 the VDATA dwords; the distinct
    // inline constants make every form's reads visible in its module.
    const uint32_t kConsts[8] = {240u, 242u, 244u, 246u, 248u, 241u, 243u, 245u};
    std::vector<std::vector<uint8_t>> modules;
    for (const Case& one : cases) {
        NativeProgram prog{};
        prog.stage = HwStage::Cs;
        prog.threads = {64u, 1u, 1u};
        prog.wave64 = false;
        prog.vgprs = 32;
        prog.sgprs = 32;
        prog.lds_bytes = 1024u;
        std::vector<uint32_t> words;
        for (uint32_t v = 0; v < 8u; ++v) {
            words.push_back(Vop1Word(0x001u, v, kConsts[v]));  // v_mov_b32 v, const
        }
        // s_mov_b32 s4, 0: the sampler operand the gathers name.
        words.push_back((0x17Du << 23) | (0x003u << 8) | (4u << 16) | 128u);
        uint32_t w1 = MimgWord1(0, 4, 8, false);
        if (one.sampled) w1 |= (1u << 21);  // sampler s4
        words.push_back(MimgWord0(one.opcode, 0, 1, one.dmask));
        words.push_back(w1);
        words.push_back((0x17Fu << 23) | (1u << 16));  // s_endpgm
        for (uint32_t w : words) {
            for (int i = 0; i < 4; ++i) {
                prog.code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
            }
        }
        // Lift once with the optimizer off, so the modules compared below are
        // the lowering's own stream, and once with the default options.
        LiftOptions unoptimized{};
        unoptimized.optimize = false;
        std::vector<uint8_t> dxbc;
        LiftReport report{};
        const Status st = LiftRdna2ToDxil(prog, dxbc, unoptimized, &report);
        Report(st.ok(), std::string(one.name) + " did not lift: " +
                            (st.ok() ? "" : st.message));
        bool named = false;
        for (const std::string& op : report.unsupported_opcodes) {
            if (op == one.name) named = true;
        }
        Report(!named, std::string(one.name) + " was still named as an unsupported gap");
        Report(!dxbc.empty(), std::string(one.name) + " produced no DXBC container");
        modules.push_back(std::move(dxbc));
        std::vector<uint8_t> optimized;
        LiftReport optimized_report{};
        const Status st_opt = LiftRdna2ToDxil(prog, optimized, LiftOptions{}, &optimized_report);
        Report(st_opt.ok(), std::string(one.name) + " did not lift optimized: " +
                                (st_opt.ok() ? "" : st_opt.message));
        bool named_opt = false;
        for (const std::string& op : optimized_report.unsupported_opcodes) {
            if (op == one.name) named_opt = true;
        }
        Report(!named_opt,
               std::string(one.name) + " was still named as an unsupported gap (optimized)");
        Report(!optimized.empty(),
               std::string(one.name) + " produced no DXBC container (optimized)");
    }
    // The eleven forms must be eleven distinct modules: a lowering that
    // ignored its mip level or coordinate base would collapse the load_mip or
    // store_mip form onto its non-mip sibling.
    for (size_t i = 0; i < modules.size(); ++i) {
        for (size_t j = i + 1u; j < modules.size(); ++j) {
            if (modules[i] == modules[j]) {
                Fail(std::string(cases[i].name) + " and " + cases[j].name +
                     " produced the same module");
            }
        }
    }
}

// --- 8. the four LDS BVH stack forms (issue #461) ---------------------------

// The forms, their opcode slots and the widths their DS shape carries.  The
// opcodes are literal on purpose: reading them back out of the table would
// agree with any slot.  The fourth name is the ISA's: the two-pop form returns
// a 64-bit pair and is `ds_bvh_stack_push8_pop2_rtn_b64`.
struct DsBvhForm {
    uint32_t opcode;
    const char* name;
    uint32_t dst_dwords;
    uint32_t data1_dwords;
};

void CheckDsBvhStack() {
    const DsBvhForm forms[] = {
        {0x0ad, "ds_bvh_stack_rtn_b32", 1u, 4u},
        {0x0e0, "ds_bvh_stack_push4_pop1_rtn_b32", 1u, 4u},
        {0x0e1, "ds_bvh_stack_push8_pop1_rtn_b32", 1u, 8u},
        {0x0e2, "ds_bvh_stack_push8_pop2_rtn_b64", 2u, 8u},
    };
    for (const DsBvhForm& form : forms) {
        const std::string what(form.name);
        Report(NameOf(Encoding::Ds, form.opcode) == what,
               "DS opcode 0x" + Hex(form.opcode) + " resolves to " +
                   Quote(NameOf(Encoding::Ds, form.opcode)) + " instead of " + Quote(what));
        // vdst=2, addr=0, data0=4, data1=6, offset0=0x14, offset1=0x30.
        const uint32_t w0 = (0x36u << 26) | (form.opcode << 18) | 0x14u | (0x30u << 8);
        const uint32_t w1 = (2u << 24) | (6u << 16) | (4u << 8) | 0u;
        const auto insts = Decode({w0, w1});
        if (!insts.has_value() || insts->empty()) {
            Fail(what + " did not decode at all");
            continue;
        }
        const Instruction& inst = insts->front();
        Report(inst.encoding == Encoding::Ds && inst.opcode == form.opcode,
               what + " decoded as the wrong encoding or opcode");
        Report(inst.name != nullptr && std::string_view(inst.name) == form.name,
               what + " decoded carrying " +
                   Quote(inst.name == nullptr ? "(nothing)" : inst.name) + " as its name");
        Report(inst.words.size() == 2,
               what + " took " + std::to_string(inst.words.size()) + " words");
        const auto fields = DecodeFields(inst);
        const DsFields* ds = Ds(fields);
        if (ds == nullptr) {
            Fail(what + " did not decode to DS fields");
            continue;
        }
        Report(ds->dst.has_value() && ds->dst->kind == Operand::Kind::Vector &&
                   ds->dst->code == 2u && ds->dst->dwords == form.dst_dwords,
               what + " does not write VDST v2 as " + std::to_string(form.dst_dwords) +
                   " dword(s)");
        Report(ds->addr.has_value() && ds->addr->kind == Operand::Kind::Vector &&
                   ds->addr->code == 0u && ds->addr->dwords == 1u,
               what + " does not read ADDR as v0 (one dword)");
        Report(ds->data.size() == 2u,
               what + " decoded " + std::to_string(ds->data.size()) +
                   " data operands instead of DATA0 and DATA1");
        if (ds->data.size() == 2u) {
            Report(ds->data[0].code == 4u && ds->data[0].dwords == 1u,
                   what + " does not read DATA0 as v4 (one dword)");
            Report(ds->data[1].code == 6u && ds->data[1].dwords == form.data1_dwords,
                   what + " does not read DATA1 as v6 as " +
                       std::to_string(form.data1_dwords) + " dwords");
        }
        Report(ds->offset0 == 0x14u && ds->offset1 == 0x30u && !ds->gds,
               what + " did not carry OFFSET0/OFFSET1 and the LDS-only GDS bit");
    }
}

void CheckTailDwords() {
    struct Case {
        const char* what;
        std::vector<uint32_t> words;
        size_t expected;
    };
    const std::vector<uint32_t> vop3_literal = [&]() {
        std::vector<uint32_t> words = Vop3Words(0x14b, 2, 0, 1, 0xFF);
        words.push_back(0x3F800000u);
        return words;
    }();
    const std::vector<Case> cases = {
        {"a VOP1 form with a literal source", {Vop1Word(0x001, 2, 0xFF), 0x3F800000u}, 2u},
        {"a VOP2 form with no literal", {Vop2Word(0x003, 2, 3, 0)}, 1u},
        {"a VOP2 form with a literal source", {Vop2Word(0x003, 2, 3, 0xFF), 0x3F800000u}, 2u},
        {"a VOP2 mad-multiply form", {Vop2Word(0x021, 2, 3, 0), 0x40490FDBu}, 2u},
        {"a SOP2 form with a literal source", {Sop2Word(0x000, 0, 0xFF, 1), 42u}, 2u},
        {"a SOP2 form with no literal", {Sop2Word(0x000, 0, 1, 2)}, 1u},
        {"a SOPK setreg form", {SopkWord(0x015, 0, 0x1234), 0xCAFEBABEu}, 2u},
        {"a SOPK move form", {SopkWord(0x000, 0, 0x1234)}, 1u},
        {"a VOP3 form with no literal", Vop3Words(0x14b, 2, 0, 1, 2), 2u},
        {"a VOP3 form with a literal source", vop3_literal, 3u},
    };
    for (const Case& one : cases) {
        const auto insts = Decode(one.words);
        if (!insts.has_value() || insts->empty()) {
            Fail(std::string(one.what) + " did not decode at all");
            continue;
        }
        Report(insts->front().words.size() == one.expected,
               std::string(one.what) + " took " + std::to_string(insts->front().words.size()) +
                   " words and the encoding asks for " + std::to_string(one.expected));
    }

    // The two forms the tail rule turns on: `_mk` puts its literal second and
    // `_ak` third, so the literal has to land in the operand the form names.
    const auto mk = Decode({Vop2Word(0x020, 2, 3, 0), 0x40490FDBu});
    if (mk.has_value() && !mk->empty()) {
        const auto fields = DecodeFields(mk->front());
        const ValuFields* valu = Valu(fields);
        if (valu != nullptr && valu->src.size() == 3) {
            Report(valu->src[1].kind == Operand::Kind::Literal &&
                       valu->src[1].literal == 0x40490FDBu,
                   "v_madmk_f32 did not take its literal as the second operand");
        } else {
            Fail("v_madmk_f32 did not decode to three sources");
        }
    }
    const auto ak = Decode({Vop2Word(0x021, 2, 3, 0), 0x40490FDBu});
    if (ak.has_value() && !ak->empty()) {
        const auto fields = DecodeFields(ak->front());
        const ValuFields* valu = Valu(fields);
        if (valu != nullptr && valu->src.size() == 3) {
            Report(valu->src[2].kind == Operand::Kind::Literal &&
                       valu->src[2].literal == 0x40490FDBu,
                   "v_madak_f32 did not take its literal as the third operand");
        } else {
            Fail("v_madak_f32 did not decode to three sources");
        }
    }
}

int Run(int argc, char** argv) {
    const std::string root = argc > 1 ? std::string(argv[1]) : std::string(BLACKWALL_SOURCE_DIR);
    const std::string manifest_path = root + "/tools/isa_coverage_manifest.txt";
    const std::string header_path = root + "/src/gpu/rdna2_opcodes.h";

    const Manifest manifest = ReadManifest(manifest_path);
    const std::map<std::string, Table> tables = ParseTables(ReadFile(header_path));
    if (tables.empty()) Fail("no opcode table could be read out of " + header_path);
    Report(!manifest.modeled.empty(), "the manifest declares no modelled family");

    CheckInventory(manifest, tables);
    CheckAbsentForms(manifest, tables);
    CheckCoverageRecord(manifest, tables);
    CheckVop3NameResolution(tables);
    CheckSdwa();
    CheckDpp();
    CheckMimgNsa();
    CheckAtcProbe();
    CheckBvh();
    CheckImageFormsModeled();
    CheckMimgMultiElement();
    CheckImageLoadMultiChannel();
    CheckMimgHalfGather();
    CheckMimgSampleG16();
    CheckVop3pDot8();
    CheckDsBvhStack();
    CheckMimgUnpackedMultiElementLift();
    CheckMimgPackedAndHalfLift();
    CheckTailDwords();

    if (!g_failures.empty()) {
        for (const std::string& failure : g_failures) {
            std::cerr << "[test_rdna2_isa_coverage] " << failure << "\n";
        }
        std::cerr << "[test_rdna2_isa_coverage] " << g_failures.size()
                  << " coverage check(s) failed\n";
        return 1;
    }
    std::cout << "[test_rdna2_isa_coverage] " << manifest.modeled.size()
              << " families modelled, " << manifest.absent.size()
              << " form(s) recorded as not modeled, " << manifest.unlisted.size()
              << " name(s) unlisted by the spec copy, " << manifest.aliases.size()
              << " spelling difference(s), " << manifest.foreign.size()
              << " recorded as foreign to this ISA\n";
    return 0;
}

}  // namespace

int main(int argc, char** argv) { return Run(argc, argv); }
