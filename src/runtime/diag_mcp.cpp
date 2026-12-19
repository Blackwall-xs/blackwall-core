// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/diag_mcp.h"

#include "blackwall/core/memory_hotspots.h"
#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/runtime/boot_trace.h"
#include "blackwall/runtime/crash_symbolizer.h"
#include "blackwall/version.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>

namespace blackwall::diag {
namespace {

// The JSON-RPC 2.0 error codes this server uses.
constexpr int kErrorParse = -32700;
constexpr int kErrorInvalidRequest = -32600;
constexpr int kErrorMethodNotFound = -32601;
constexpr int kErrorInvalidParams = -32602;
constexpr int kErrorInternal = -32603;

bool IsHexDigit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// Parses an address the way a crash report spells one: "0x7ff6a1b41002",
// "7ff6a1b41002", a bare decimal, or a negative number for a signed form.
bool ParseAddress(const Json& value, uint64_t* out) {
    if (value.type == Json::Type::kNumber) {
        if (!(value.number >= 0.0) || value.number > 1.8e19) return false;
        *out = static_cast<uint64_t>(value.number);
        return true;
    }
    if (value.type != Json::Type::kString) return false;
    const std::string& text = value.text;
    if (text.empty()) return false;
    size_t at = 0;
    if (text.rfind("0x", 0) == 0 || text.rfind("0X", 0) == 0) at = 2;
    if (at >= text.size()) return false;
    uint64_t result = 0;
    for (; at < text.size(); ++at) {
        const char c = text[at];
        if (!IsHexDigit(c)) return false;
        const int digit = c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
        if (result > (std::numeric_limits<uint64_t>::max() - digit) / 16) return false;
        result = result * 16 + static_cast<uint64_t>(digit);
    }
    *out = result;
    return true;
}

bool ReadWholeFile(const std::string& path, std::string* out, std::string* error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        *error = "cannot open '" + path + "'";
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    *out = buffer.str();
    return true;
}

std::string Hex64(uint64_t value) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%016llx", static_cast<unsigned long long>(value));
    return buf;
}

// ---------------------------------------------------------------------------
// Tool: boot_trace_scan
// ---------------------------------------------------------------------------

std::string ToolBootTraceScan(const Json& args, bool* is_error) {
    const Json* path = args.Find("path");
    Json result = Json::MakeObject();
    if (path == nullptr || path->type != Json::Type::kString || path->text.empty()) {
        // No path: read this process's own boot trace.
        const BootTraceSnapshot snapshot = ReadBootTrace();
        result.Set("source", Json::MakeString("in-process"));
        result.Set("enabled", Json::MakeBool(BootTraceEnabled()));
        result.Set("readable", Json::MakeBool(snapshot.readable));
        result.Set("files_opened", Json::MakeNumber(static_cast<double>(snapshot.files_opened)));
        result.Set("imports_resolved",
                   Json::MakeNumber(static_cast<double>(snapshot.imports_resolved)));
        result.Set("calls", Json::MakeNumber(static_cast<double>(snapshot.calls)));
        result.Set("shim_files_opened",
                   Json::MakeNumber(static_cast<double>(snapshot.shim_files_opened)));
        result.Set("delay_loads_resolved",
                   Json::MakeNumber(static_cast<double>(snapshot.delay_loads_resolved)));
        result.Set("last_file", Json::MakeString(snapshot.last_file));
        result.Set("last_file_status", Json::MakeString(snapshot.last_file_status));
        result.Set("last_import", Json::MakeString(snapshot.last_import));
        result.Set("last_import_route", Json::MakeString(snapshot.last_import_route));
        result.Set("last_call", Json::MakeString(snapshot.last_call));
        result.Set("text", Json::MakeString(FormatBootTrace()));
        *is_error = false;
        return result.Dump();
    }

    // A path: scan the file's lines for the pattern and report the matches.
    std::string content;
    std::string error;
    if (!ReadWholeFile(path->text, &content, &error)) {
        *is_error = true;
        result.Set("error", Json::MakeString(error));
        return result.Dump();
    }
    std::string pattern;
    if (const Json* p = args.Find("pattern"); p != nullptr && p->type == Json::Type::kString) {
        pattern = p->text;
    }
    int64_t max_matches = 200;
    if (const Json* m = args.Find("max_matches");
        m != nullptr && m->type == Json::Type::kNumber && m->number >= 0.0) {
        max_matches = static_cast<int64_t>(m->number);
    }

    Json matches = Json::MakeArray();
    int64_t line_number = 0;
    int64_t match_count = 0;
    int64_t total_lines = 0;
    size_t at = 0;
    bool truncated = false;
    while (at <= content.size()) {
        const size_t end = content.find('\n', at);
        const std::string line =
            content.substr(at, end == std::string::npos ? std::string::npos : end - at);
        if (end == std::string::npos && line.empty()) break;
        ++line_number;
        ++total_lines;
        const bool matches_pattern = line.find(pattern) != std::string::npos;
        if (matches_pattern) {
            ++match_count;
            if (static_cast<int64_t>(matches.array.size()) < max_matches) {
                Json row = Json::MakeObject();
                row.Set("line", Json::MakeNumber(static_cast<double>(line_number)));
                row.Set("text", Json::MakeString(line));
                matches.Push(std::move(row));
            } else {
                truncated = true;
            }
        }
        if (end == std::string::npos) break;
        at = end + 1;
    }
    result.Set("source", Json::MakeString("file"));
    result.Set("path", Json::MakeString(path->text));
    result.Set("pattern", Json::MakeString(pattern));
    result.Set("total_lines", Json::MakeNumber(static_cast<double>(total_lines)));
    result.Set("match_count", Json::MakeNumber(static_cast<double>(match_count)));
    result.Set("truncated", Json::MakeBool(truncated));
    result.Set("matches", std::move(matches));
    *is_error = false;
    return result.Dump();
}

// ---------------------------------------------------------------------------
// Tool: symbolize
// ---------------------------------------------------------------------------

std::string ToolSymbolize(const Json& args, bool* is_error) {
    Json result = Json::MakeObject();
    const Json* address = args.Find("address");
    uint64_t value = 0;
    if (address == nullptr || !ParseAddress(*address, &value)) {
        *is_error = true;
        result.Set("error", Json::MakeString("missing or malformed 'address'"));
        return result.Dump();
    }
    const SymbolizedFrame frame = SymbolizeAddress(value);
    result.Set("address", Json::MakeString(Hex64(value)));
    result.Set("module", Json::MakeString(frame.module));
    result.Set("module_base", Json::MakeString(Hex64(frame.module_base)));
    result.Set("module_offset", Json::MakeString(Hex64(frame.module_offset)));
    result.Set("guest_module", Json::MakeBool(frame.guest_module));
    result.Set("symbol", Json::MakeString(frame.symbol));
    result.Set("symbol_offset", Json::MakeString(Hex64(frame.symbol_offset)));
    result.Set("symbol_address", Json::MakeString(Hex64(frame.symbol_address)));
    // The one-line form a crash report prints, so a copied answer reads the
    // same way in both places.
    std::string text = Hex64(value);
    if (!frame.module.empty()) {
        text += " " + frame.module + "+" + Hex64(frame.module_offset);
        if (!frame.symbol.empty()) {
            text += " " + frame.symbol + "+" + Hex64(frame.symbol_offset);
        }
        text += frame.guest_module ? " (guest)" : " (host)";
    } else {
        text += " (unresolved)";
    }
    result.Set("text", Json::MakeString(text));
    *is_error = false;
    return result.Dump();
}

// ---------------------------------------------------------------------------
// Tool: shader_summary
// ---------------------------------------------------------------------------

std::string ToolShaderSummary(const Json& args, bool* is_error) {
    Json result = Json::MakeObject();
    const Json* path = args.Find("path");
    if (path == nullptr || path->type != Json::Type::kString || path->text.empty()) {
        *is_error = true;
        result.Set("error", Json::MakeString("missing 'path'"));
        return result.Dump();
    }
    std::string content;
    std::string error;
    if (!ReadWholeFile(path->text, &content, &error)) {
        *is_error = true;
        result.Set("error", Json::MakeString(error));
        return result.Dump();
    }
    const std::vector<uint8_t> bytes(content.begin(), content.end());
    const blackwall::rdna2::LiftReport report = blackwall::rdna2::ReportFromLiftedModule(bytes);
    result.Set("path", Json::MakeString(path->text));
    result.Set("bytes", Json::MakeNumber(static_cast<double>(bytes.size())));
    result.Set("is_dxbc_container", Json::MakeBool(bytes.size() >= 4u && content[0] == 'D' &&
                                                   content[1] == 'X' && content[2] == 'B' &&
                                                   content[3] == 'C'));
    result.Set("uses_spill_arena", Json::MakeBool(report.uses_spill_arena));
    result.Set("irreducible_splits",
               Json::MakeNumber(static_cast<double>(report.irreducible_splits)));
    result.Set("wave_size_fallback", Json::MakeBool(report.wave_size_fallback));
    result.Set("ray_query_traversals",
               Json::MakeNumber(static_cast<double>(report.ray_query_traversals)));
    result.Set("ray_query_console_loops",
               Json::MakeNumber(static_cast<double>(report.ray_query_console_loops)));
    result.Set("is_dxr_library", Json::MakeBool(report.is_dxr_library));
    result.Set("dxr_export_kind",
               Json::MakeNumber(static_cast<double>(report.dxr_export_kind)));
    result.Set("dxr_export_name", Json::MakeString(report.dxr_export_name));
    result.Set("dxr_payload_bytes",
               Json::MakeNumber(static_cast<double>(report.dxr_payload_bytes)));
    result.Set("dxr_attribute_bytes",
               Json::MakeNumber(static_cast<double>(report.dxr_attribute_bytes)));
    result.Set("mask_branches_proven",
               Json::MakeNumber(static_cast<double>(report.mask_branches_proven)));
    result.Set("mask_writes_elided",
               Json::MakeNumber(static_cast<double>(report.mask_writes_elided)));
    result.Set("barriers_elided", Json::MakeNumber(static_cast<double>(report.barriers_elided)));
    result.Set("lds_fences_emitted",
               Json::MakeNumber(static_cast<double>(report.lds_fences_emitted)));
    result.Set("wave_reductions", Json::MakeNumber(static_cast<double>(report.wave_reductions)));
    Json unsupported = Json::MakeArray();
    for (const std::string& name : report.unsupported_opcodes) {
        unsupported.Push(Json::MakeString(name));
    }
    result.Set("unsupported_opcodes", std::move(unsupported));
    // The one-line form: what a maintainer reads first.
    std::string text = path->text + ": " + std::to_string(bytes.size()) + " bytes";
    if (report.unsupported_opcodes.empty()) {
        text += ", lowered whole";
    } else {
        text += ", " + std::to_string(report.unsupported_opcodes.size()) +
                " unsupported opcode form(s), first: " + report.unsupported_opcodes.front();
    }
    if (report.is_dxr_library) text += ", DXR library export '" + report.dxr_export_name + "'";
    result.Set("text", Json::MakeString(text));
    *is_error = false;
    return result.Dump();
}

// ---------------------------------------------------------------------------
// Tool: pso_summary
// ---------------------------------------------------------------------------

std::string ToolPsoSummary(const Json& args, bool* is_error) {
    Json result = Json::MakeObject();
    const Json* path = args.Find("path");
    if (path == nullptr || path->type != Json::Type::kString || path->text.empty()) {
        *is_error = true;
        result.Set("error", Json::MakeString("missing 'path'"));
        return result.Dump();
    }
    const std::vector<blackwall::gpu::PipelineBookEntry> entries = blackwall::gpu::ReadPipelineBook(path->text);
    result.Set("path", Json::MakeString(path->text));
    result.Set("entries", Json::MakeNumber(static_cast<double>(entries.size())));
    if (entries.empty()) {
        *is_error = true;
        result.Set("error", Json::MakeString("no readable entries in '" + path->text + "'"));
        return result.Dump();
    }
    std::map<std::string, int64_t> kinds;
    std::map<uint64_t, int64_t> root_signatures;
    uint64_t total_shader_bytes = 0;
    uint64_t shaders_with_blobs = 0;
    for (const blackwall::gpu::PipelineBookEntry& entry : entries) {
        ++kinds[entry.kind];
        ++root_signatures[entry.root_signature_digest];
        total_shader_bytes += entry.shader_bytes;
        if (!entry.vs_blob.empty() || !entry.ps_blob.empty() || !entry.cs_blob.empty()) {
            ++shaders_with_blobs;
        }
    }
    Json kind_rows = Json::MakeObject();
    for (const auto& [kind, count] : kinds) {
        kind_rows.Set(kind, Json::MakeNumber(static_cast<double>(count)));
    }
    result.Set("kinds", std::move(kind_rows));
    result.Set("distinct_root_signatures",
               Json::MakeNumber(static_cast<double>(root_signatures.size())));
    result.Set("total_shader_bytes", Json::MakeNumber(static_cast<double>(total_shader_bytes)));
    result.Set("entries_with_shader_blobs",
               Json::MakeNumber(static_cast<double>(shaders_with_blobs)));
    std::string text = path->text + ": " + std::to_string(entries.size()) + " entries";
    for (const auto& [kind, count] : kinds) {
        text += ", " + std::to_string(count) + " " + kind;
    }
    text += ", " + std::to_string(total_shader_bytes) + " shader bytes";
    result.Set("text", Json::MakeString(text));
    *is_error = false;
    return result.Dump();
}

}  // namespace

// ---------------------------------------------------------------------------
// Json
// ---------------------------------------------------------------------------

Json Json::MakeBool(bool value) {
    Json j;
    j.type = Type::kBool;
    j.boolean = value;
    return j;
}

Json Json::MakeNumber(double value) {
    Json j;
    j.type = Type::kNumber;
    j.number = value;
    return j;
}

Json Json::MakeString(std::string value) {
    Json j;
    j.type = Type::kString;
    j.text = std::move(value);
    return j;
}

Json Json::MakeArray() {
    Json j;
    j.type = Type::kArray;
    return j;
}

Json Json::MakeObject() {
    Json j;
    j.type = Type::kObject;
    return j;
}

void Json::Set(std::string key, Json value) {
    for (auto& member : members) {
        if (member.first == key) {
            member.second = std::move(value);
            return;
        }
    }
    members.emplace_back(std::move(key), std::move(value));
}

void Json::Push(Json value) { array.push_back(std::move(value)); }

const Json* Json::Find(const std::string& key) const {
    if (type != Type::kObject) return nullptr;
    for (const auto& member : members) {
        if (member.first == key) return &member.second;
    }
    return nullptr;
}

namespace {

class JsonParser {
public:
    JsonParser(const std::string& text, size_t at) : text_(text), at_(at) {}

    bool Parse(Json* out, std::string* error) {
        SkipSpace();
        if (!ParseValue(out)) {
            *error = "at offset " + std::to_string(at_) + ": " + reason_;
            return false;
        }
        SkipSpace();
        if (at_ != text_.size()) {
            *error = "trailing characters at offset " + std::to_string(at_);
            return false;
        }
        return true;
    }

private:
    void SkipSpace() {
        while (at_ < text_.size() &&
               (text_[at_] == ' ' || text_[at_] == '\t' || text_[at_] == '\r' ||
                text_[at_] == '\n')) {
            ++at_;
        }
    }

    bool Fail(const char* reason) {
        reason_ = reason;
        return false;
    }

    bool ParseValue(Json* out) {
        if (at_ >= text_.size()) return Fail("unexpected end of input");
        const char c = text_[at_];
        switch (c) {
            case '{': return ParseObject(out);
            case '[': return ParseArray(out);
            case '"': {
                out->type = Json::Type::kString;
                return ParseString(&out->text);
            }
            case 't':
                return ParseLiteral("true", out, Json::Type::kBool, true);
            case 'f':
                return ParseLiteral("false", out, Json::Type::kBool, false);
            case 'n':
                return ParseLiteral("null", out, Json::Type::kNull, false);
            default: return ParseNumber(out);
        }
    }

    bool ParseLiteral(const char* literal, Json* out, Json::Type type, bool boolean) {
        const size_t length = std::char_traits<char>::length(literal);
        if (text_.compare(at_, length, literal) != 0) return Fail("bad literal");
        at_ += length;
        out->type = type;
        out->boolean = boolean;
        return true;
    }

    bool ParseNumber(Json* out) {
        size_t end = at_;
        if (end < text_.size() && (text_[end] == '-' || text_[end] == '+')) ++end;
        bool digits = false;
        while (end < text_.size() && text_[end] >= '0' && text_[end] <= '9') {
            ++end;
            digits = true;
        }
        if (end < text_.size() && text_[end] == '.') {
            ++end;
            while (end < text_.size() && text_[end] >= '0' && text_[end] <= '9') ++end;
        }
        if (end < text_.size() && (text_[end] == 'e' || text_[end] == 'E')) {
            size_t exponent = end + 1;
            if (exponent < text_.size() && (text_[exponent] == '-' || text_[exponent] == '+')) {
                ++exponent;
            }
            if (exponent < text_.size() && text_[exponent] >= '0' && text_[exponent] <= '9') {
                end = exponent + 1;
                while (end < text_.size() && text_[end] >= '0' && text_[end] <= '9') ++end;
            }
        }
        if (!digits) return Fail("not a number");
        const std::string token = text_.substr(at_, end - at_);
        char* parsed_end = nullptr;
        const double value = std::strtod(token.c_str(), &parsed_end);
        if (parsed_end != token.c_str() + token.size()) return Fail("not a number");
        at_ = end;
        out->type = Json::Type::kNumber;
        out->number = value;
        return true;
    }

    bool ParseString(std::string* out) {
        ++at_;  // the opening quote
        out->clear();
        while (at_ < text_.size()) {
            const char c = text_[at_];
            if (c == '"') {
                ++at_;
                return true;
            }
            if (c != '\\') {
                if (static_cast<unsigned char>(c) < 0x20) return Fail("control character in string");
                out->push_back(c);
                ++at_;
                continue;
            }
            ++at_;
            if (at_ >= text_.size()) return Fail("truncated escape");
            char e = text_[at_++];
            switch (e) {
                case '"': out->push_back('"'); break;
                case '\\': out->push_back('\\'); break;
                case '/': out->push_back('/'); break;
                case 'b': out->push_back('\b'); break;
                case 'f': out->push_back('\f'); break;
                case 'n': out->push_back('\n'); break;
                case 'r': out->push_back('\r'); break;
                case 't': out->push_back('\t'); break;
                case 'u': {
                    if (at_ + 4 > text_.size()) return Fail("truncated \\u escape");
                    uint32_t code = 0;
                    for (int i = 0; i < 4; ++i) {
                        const char h = text_[at_ + i];
                        if (!IsHexDigit(h)) return Fail("bad \\u escape");
                        code = code * 16 +
                               static_cast<uint32_t>(h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10);
                    }
                    at_ += 4;
                    // UTF-8 encode; surrogate pairs encode as their pair words
                    // do, which is enough for the paths and names this tool
                    // is handed.
                    if (code < 0x80) {
                        out->push_back(static_cast<char>(code));
                    } else if (code < 0x800) {
                        out->push_back(static_cast<char>(0xC0 | (code >> 6)));
                        out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
                    } else {
                        out->push_back(static_cast<char>(0xE0 | (code >> 12)));
                        out->push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                        out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
                    }
                    break;
                }
                default: return Fail("unknown escape");
            }
        }
        return Fail("unterminated string");
    }

    bool ParseArray(Json* out) {
        ++at_;  // '['
        out->type = Json::Type::kArray;
        SkipSpace();
        if (at_ < text_.size() && text_[at_] == ']') {
            ++at_;
            return true;
        }
        for (;;) {
            SkipSpace();
            Json element;
            if (!ParseValue(&element)) return false;
            out->array.push_back(std::move(element));
            SkipSpace();
            if (at_ >= text_.size()) return Fail("unterminated array");
            if (text_[at_] == ',') {
                ++at_;
                continue;
            }
            if (text_[at_] == ']') {
                ++at_;
                return true;
            }
            return Fail("expected ',' or ']' in array");
        }
    }

    bool ParseObject(Json* out) {
        ++at_;  // '{'
        out->type = Json::Type::kObject;
        SkipSpace();
        if (at_ < text_.size() && text_[at_] == '}') {
            ++at_;
            return true;
        }
        for (;;) {
            SkipSpace();
            if (at_ >= text_.size() || text_[at_] != '"') return Fail("expected object key");
            std::string key;
            if (!ParseString(&key)) return false;
            SkipSpace();
            if (at_ >= text_.size() || text_[at_] != ':') return Fail("expected ':' after key");
            ++at_;
            SkipSpace();
            Json value;
            if (!ParseValue(&value)) return false;
            out->members.emplace_back(std::move(key), std::move(value));
            SkipSpace();
            if (at_ >= text_.size()) return Fail("unterminated object");
            if (text_[at_] == ',') {
                ++at_;
                continue;
            }
            if (text_[at_] == '}') {
                ++at_;
                return true;
            }
            return Fail("expected ',' or '}' in object");
        }
    }

    const std::string& text_;
    size_t at_;
    const char* reason_ = "bad json";
};

void DumpString(const std::string& text, std::string* out) {
    out->push_back('"');
    for (char c : text) {
        switch (c) {
            case '"': *out += "\\\""; break;
            case '\\': *out += "\\\\"; break;
            case '\b': *out += "\\b"; break;
            case '\f': *out += "\\f"; break;
            case '\n': *out += "\\n"; break;
            case '\r': *out += "\\r"; break;
            case '\t': *out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    *out += buf;
                } else {
                    out->push_back(c);
                }
        }
    }
    out->push_back('"');
}

void DumpNumber(double value, std::string* out) {
    if (!std::isfinite(value)) {
        *out += "null";
        return;
    }
    if (value == static_cast<double>(static_cast<long long>(value)) && std::fabs(value) < 9.0e15) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(value));
        *out += buf;
        return;
    }
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%.17g", value);
    *out += buf;
}

void DumpJson(const Json& value, std::string* out) {
    switch (value.type) {
        case Json::Type::kNull: *out += "null"; break;
        case Json::Type::kBool: *out += value.boolean ? "true" : "false"; break;
        case Json::Type::kNumber: DumpNumber(value.number, out); break;
        case Json::Type::kString: DumpString(value.text, out); break;
        case Json::Type::kArray: {
            *out += '[';
            bool first = true;
            for (const Json& element : value.array) {
                if (!first) *out += ',';
                first = false;
                DumpJson(element, out);
            }
            *out += ']';
            break;
        }
        case Json::Type::kObject: {
            *out += '{';
            bool first = true;
            for (const auto& [key, member] : value.members) {
                if (!first) *out += ',';
                first = false;
                DumpString(key, out);
                *out += ':';
                DumpJson(member, out);
            }
            *out += '}';
            break;
        }
    }
}

}  // namespace

bool Json::Parse(const std::string& input, Json* out, std::string* error) {
    // A reused output value must not keep members from the document before:
    // `Find` answers the first member with a key, so stale ones would win.
    *out = Json();
    JsonParser parser(input, 0);
    return parser.Parse(out, error);
}

std::string Json::Dump() const {
    std::string out;
    DumpJson(*this, &out);
    return out;
}

// ---------------------------------------------------------------------------
// The tool table and dispatch
// ---------------------------------------------------------------------------

namespace {

// Tool: memory_hotspots (issue #425)

std::string ToolMemoryHotspots(const Json&, bool* is_error) {
    const MemoryHotspotSnapshot snapshot = MemoryHotspotProfiler::Instance().Snapshot();
    Json result;
    std::string error;
    if (!Json::Parse(MemoryHotspotsJson(snapshot), &result, &error)) {
        *is_error = true;
        Json failed = Json::MakeObject();
        failed.Set("error", Json::MakeString("memory hotspot summary did not serialize"));
        return failed.Dump();
    }
    *is_error = false;
    return result.Dump();
}

const DiagTool kTools[] = {
    {"boot_trace_scan",
     "Scan a run's boot-trace log file for matching lines, or, with no path, read this "
     "process's own boot trace: the last file opened, the last import resolved and its "
     "route, and the last shim call before a stall or crash.",
     "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},"
     "\"pattern\":{\"type\":\"string\"},\"max_matches\":{\"type\":\"number\"}}}"},
    {"symbolize",
     "Resolve one crash address against the guest module registry and the host's module "
     "list: the module, its base, the nearest export and the offsets.",
     "{\"type\":\"object\",\"required\":[\"address\"],\"properties\":{"
     "\"address\":{\"type\":[\"string\",\"number\"],\"description\":"
     "\"hex (0x...) or decimal address\"}}}"},
    {"shader_summary",
     "Summarize a lifted DXBC container from its own PSV0 runtime data: what it binds, "
     "its DXR export when it is a library, and the opcode forms that did not lower.",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{"
     "\"path\":{\"type\":\"string\"}}}"},
    {"pso_summary",
     "Summarize a pipeline book: entry count, kinds, distinct root signatures, total "
     "shader bytes and how many entries carry shader blobs.",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{"
     "\"path\":{\"type\":\"string\"}}}"},
    {"memory_hotspots",
     "Summarize this process's memory and coherence hotspots: the top dirty-page regions "
     "with their rates, the bytes copied through the shadow buffers per frame, and the "
     "lock and syscall wait totals. Takes no arguments.",
     "{\"type\":\"object\",\"properties\":{}}"},
};

Json ErrorBody(int code, const std::string& message) {
    Json error = Json::MakeObject();
    error.Set("code", Json::MakeNumber(static_cast<double>(code)));
    error.Set("message", Json::MakeString(message));
    return error;
}

// One MCP-style content block: the text a client shows its user.
Json TextContent(const std::string& text) {
    Json block = Json::MakeObject();
    block.Set("type", Json::MakeString("text"));
    block.Set("text", Json::MakeString(text));
    return block;
}

Json ResultEnvelope(Json payload, bool is_error) {
    Json result = Json::MakeObject();
    Json content = Json::MakeArray();
    content.Push(TextContent(payload.Dump()));
    result.Set("content", std::move(content));
    result.Set("isError", Json::MakeBool(is_error));
    // The structured answer stays beside the text block, so a client that
    // reads JSON does not have to re-parse the text.
    result.Set("data", std::move(payload));
    return result;
}

}  // namespace

const std::vector<DiagTool>& Tools() {
    static const std::vector<DiagTool> tools(kTools, kTools + sizeof(kTools) / sizeof(kTools[0]));
    return tools;
}

std::string CallTool(const std::string& name, const std::string& arguments_json, bool* is_error) {
    if (is_error != nullptr) *is_error = false;
    Json args = Json::MakeObject();
    if (!arguments_json.empty()) {
        std::string error;
        Json parsed;
        if (!Json::Parse(arguments_json, &parsed, &error)) {
            if (is_error != nullptr) *is_error = true;
            Json result = Json::MakeObject();
            result.Set("error", Json::MakeString("arguments are not valid JSON: " + error));
            return result.Dump();
        }
        if (parsed.type == Json::Type::kObject) args = std::move(parsed);
    }
    if (name == "boot_trace_scan") return ToolBootTraceScan(args, is_error);
    if (name == "symbolize") return ToolSymbolize(args, is_error);
    if (name == "shader_summary") return ToolShaderSummary(args, is_error);
    if (name == "pso_summary") return ToolPsoSummary(args, is_error);
    if (name == "memory_hotspots") return ToolMemoryHotspots(args, is_error);
    if (is_error != nullptr) *is_error = true;
    Json result = Json::MakeObject();
    result.Set("error", Json::MakeString("unknown tool '" + name + "'"));
    return result.Dump();
}

// ---------------------------------------------------------------------------
// The JSON-RPC 2.0 line protocol
// ---------------------------------------------------------------------------

namespace {

std::string Respond(const Json& id, Json result) {
    Json response = Json::MakeObject();
    response.Set("jsonrpc", Json::MakeString("2.0"));
    response.Set("id", id);
    response.Set("result", std::move(result));
    return response.Dump();
}

std::string RespondError(const Json& id, int code, const std::string& message) {
    Json response = Json::MakeObject();
    response.Set("jsonrpc", Json::MakeString("2.0"));
    response.Set("id", id);
    response.Set("error", ErrorBody(code, message));
    return response.Dump();
}

Json HandleInitialize() {
    Json result = Json::MakeObject();
    result.Set("protocolVersion", Json::MakeString("2.0"));
    Json server = Json::MakeObject();
    server.Set("name", Json::MakeString("blackwall-diag"));
    server.Set("version", Json::MakeString(kVersionString));
    result.Set("serverInfo", std::move(server));
    Json capabilities = Json::MakeObject();
    Json tools = Json::MakeObject();
    tools.Set("listChanged", Json::MakeBool(false));
    capabilities.Set("tools", std::move(tools));
    result.Set("capabilities", std::move(capabilities));
    return result;
}

Json HandleToolsList() {
    Json result = Json::MakeObject();
    Json tools = Json::MakeArray();
    for (const DiagTool& tool : Tools()) {
        Json entry = Json::MakeObject();
        entry.Set("name", Json::MakeString(tool.name));
        entry.Set("description", Json::MakeString(tool.description));
        Json schema;
        std::string error;
        if (!Json::Parse(tool.input_schema, &schema, &error)) {
            schema = Json::MakeObject();
        }
        entry.Set("inputSchema", std::move(schema));
        tools.Push(std::move(entry));
    }
    result.Set("tools", std::move(tools));
    return result;
}

// Handles a parsed request that carries an id. Answers the response line.
std::string Dispatch(const Json& request) {
    const Json* id = request.Find("id");
    const Json* method = request.Find("method");
    if (method == nullptr || method->type != Json::Type::kString) {
        return RespondError(id != nullptr ? *id : Json(), kErrorInvalidRequest,
                            "missing or malformed 'method'");
    }

    if (method->text == "initialize") return Respond(*id, HandleInitialize());
    if (method->text == "ping") return Respond(*id, Json::MakeObject());
    if (method->text == "tools/list") return Respond(*id, HandleToolsList());
    if (method->text == "tools/call") {
        const Json* params = request.Find("params");
        const Json* name = params != nullptr ? params->Find("name") : nullptr;
        if (name == nullptr || name->type != Json::Type::kString) {
            return RespondError(*id, kErrorInvalidParams, "tools/call needs a tool 'name'");
        }
        bool known = false;
        for (const DiagTool& tool : Tools()) known = known || name->text == tool.name;
        if (!known) {
            return RespondError(*id, kErrorInvalidParams, "unknown tool '" + name->text + "'");
        }
        const Json* arguments = params->Find("arguments");
        const std::string arguments_json =
            arguments != nullptr && arguments->type == Json::Type::kObject ? arguments->Dump()
                                                                           : std::string();
        bool is_error = false;
        const std::string payload = CallTool(name->text, arguments_json, &is_error);
        Json payload_json;
        std::string parse_error;
        if (!Json::Parse(payload, &payload_json, &parse_error)) {
            return RespondError(*id, kErrorInternal, "tool result did not serialize");
        }
        return Respond(*id, ResultEnvelope(std::move(payload_json), is_error));
    }
    return RespondError(*id, kErrorMethodNotFound, "unknown method '" + method->text + "'");
}

}  // namespace

std::string HandleRequestLine(const std::string& line) {
    // Blank lines and comments are skipped quietly: a human driving the pipe
    // by hand should not have to watch parse-error responses for them.
    const size_t start = line.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    if (line[start] == '#') return "";

    Json request;
    std::string error;
    if (!Json::Parse(line, &request, &error)) {
        return RespondError(Json(), kErrorParse, "parse error: " + error);
    }
    if (request.type != Json::Type::kObject) {
        return RespondError(Json(), kErrorInvalidRequest, "a request must be an object");
    }
    // A notification carries no id and gets no reply, whatever its method.
    if (request.Find("id") == nullptr) return "";
    return Dispatch(request);
}

int RunDiagMcpStdio() {
    std::string line;
    while (std::getline(std::cin, line)) {
        const std::string response = HandleRequestLine(line);
        if (response.empty()) continue;
        std::cout << response << '\n';
        std::cout.flush();
    }
    return 0;
}

}  // namespace blackwall::diag
