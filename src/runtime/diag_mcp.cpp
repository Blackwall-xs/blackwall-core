// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/diag_mcp.h"

#include "blackwall/core/memory_hotspots.h"
#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/runtime/boot_trace.h"
#include "blackwall/runtime/crash_symbolizer.h"
#include "blackwall/runtime/settings_catalog.h"
#include "blackwall/runtime/thread_sampler.h"
#include "blackwall/version.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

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

// ---------------------------------------------------------------------------
// Issue #1010: the live IPC control endpoint
// ---------------------------------------------------------------------------

namespace {

// The class B switch and the endpoint name, resolved once per process.
std::atomic<bool> g_control_armed{false};
std::atomic<bool> g_control_resolved{false};

// The endpoint's serving state.
std::atomic<bool> g_control_running{false};
std::atomic<bool> g_control_stop{false};
std::mutex g_control_ready_mutex;
std::condition_variable g_control_ready_cv;
bool g_control_ready = false;
bool g_control_started_ok = false;
std::thread g_control_thread;

// Shutdown wakeup: an event on Windows and a self-pipe on POSIX. Stop signals
// it from any thread so a server parked on connect or on an idle connected
// client returns without a self-connect race.
std::mutex g_control_wake_mutex;
#if defined(_WIN32)
HANDLE g_control_wake_event = nullptr;

HANDLE ResetControlWakeEvent() {
    std::lock_guard<std::mutex> lock(g_control_wake_mutex);
    if (g_control_wake_event == nullptr) {
        g_control_wake_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    if (g_control_wake_event != nullptr) ResetEvent(g_control_wake_event);
    return g_control_wake_event;
}

void SignalControlWake() {
    HANDLE event = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_control_wake_mutex);
        event = g_control_wake_event;
    }
    if (event != nullptr) SetEvent(event);
}
#else
int g_control_wake_read = -1;
int g_control_wake_write = -1;

bool ResetControlWakePipe(int* read_fd, int* write_fd) {
    int fds[2] = {-1, -1};
    if (pipe(fds) != 0) return false;
    std::lock_guard<std::mutex> lock(g_control_wake_mutex);
    if (g_control_wake_read >= 0) close(g_control_wake_read);
    if (g_control_wake_write >= 0) close(g_control_wake_write);
    g_control_wake_read = fds[0];
    g_control_wake_write = fds[1];
    *read_fd = fds[0];
    *write_fd = fds[1];
    return true;
}

void CloseControlWakePipe(int read_fd, int write_fd) {
    std::lock_guard<std::mutex> lock(g_control_wake_mutex);
    if (g_control_wake_read == read_fd) g_control_wake_read = -1;
    if (g_control_wake_write == write_fd) g_control_wake_write = -1;
    if (read_fd >= 0) close(read_fd);
    if (write_fd >= 0) close(write_fd);
}

void SignalControlWake() {
    std::lock_guard<std::mutex> lock(g_control_wake_mutex);
    if (g_control_wake_write >= 0) {
        const char byte = 1;
        const ssize_t ignored = write(g_control_wake_write, &byte, 1);
        (void)ignored;
    }
}
#endif

bool ReadControlSwitchFromEnv() {
    const char* text = std::getenv("BLACKWALL_DIAG_IPC_CONTROL");
    return text != nullptr && std::strcmp(text, "1") == 0;
}

uint32_t ControlProcessId() {
#if defined(_WIN32)
    return static_cast<uint32_t>(GetCurrentProcessId());
#else
    return static_cast<uint32_t>(getpid());
#endif
}

uint64_t SteadyMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void SignalServerReady(bool ok) {
    {
        std::lock_guard<std::mutex> lock(g_control_ready_mutex);
        g_control_ready = true;
        g_control_started_ok = ok;
    }
    g_control_ready_cv.notify_all();
}

// ---------------------------------------------------------------------------
// The bounded measurement window
// ---------------------------------------------------------------------------

// A `measure` window stamps the wait-holder edge count and the memory hotspot
// totals when it opens and reports the deltas when it closes. The window is
// bounded in milliseconds: a plain `measure` reports it expired once the bound
// has passed, and opening another window closes an expired one first.
constexpr uint64_t kMaxMeasureWindowMs = 60000;

struct MeasureWindow {
    bool active = false;
    uint64_t window_ms = 0;
    uint64_t started_ms = 0;  // steady clock stamp when the window opened
    uint64_t elapsed_ms = 0;  // filled when the window closes
    uint64_t edges = 0;
    uint64_t dirty_pages = 0;
    uint64_t copy_bytes = 0;
    uint64_t stall_total_ns = 0;
};

std::mutex g_measure_mutex;
MeasureWindow g_measure;

uint64_t HotspotCopyBytes(const MemoryHotspotSnapshot& snapshot) {
    return snapshot.copy.upload_bytes_total + snapshot.copy.readback_bytes_total;
}

uint64_t HotspotStallTotalNs(const MemoryHotspotSnapshot& snapshot) {
    uint64_t total = 0;
    for (uint32_t i = 0; i < static_cast<uint32_t>(MemoryStallKind::Count); ++i) {
        total += snapshot.stalls[i].total_ns;
    }
    return total;
}

void StampMeasureField(MeasureWindow* window) {
    const MemoryHotspotSnapshot snapshot = MemoryHotspotProfiler::Instance().Snapshot();
    window->started_ms = SteadyMs();
    window->edges = blackwall::runtime::SharedWaitHolderRing().Recorded();
    window->dirty_pages = snapshot.dirty_pages_total;
    window->copy_bytes = HotspotCopyBytes(snapshot);
    window->stall_total_ns = HotspotStallTotalNs(snapshot);
}

// Closes the open window and fills `out` with the bounded summary.
void CloseMeasureWindow(MeasureWindow* out) {
    const MemoryHotspotSnapshot snapshot = MemoryHotspotProfiler::Instance().Snapshot();
    const uint64_t now = SteadyMs();
    const uint64_t recorded = blackwall::runtime::SharedWaitHolderRing().Recorded();
    out->active = false;
    out->window_ms = g_measure.window_ms;
    out->elapsed_ms = now >= g_measure.started_ms ? now - g_measure.started_ms : 0;
    out->edges = recorded >= g_measure.edges ? recorded - g_measure.edges : 0;
    out->dirty_pages = snapshot.dirty_pages_total >= g_measure.dirty_pages
                           ? snapshot.dirty_pages_total - g_measure.dirty_pages
                           : 0;
    out->copy_bytes = HotspotCopyBytes(snapshot) >= g_measure.copy_bytes
                          ? HotspotCopyBytes(snapshot) - g_measure.copy_bytes
                          : 0;
    out->stall_total_ns = HotspotStallTotalNs(snapshot) >= g_measure.stall_total_ns
                              ? HotspotStallTotalNs(snapshot) - g_measure.stall_total_ns
                              : 0;
    g_measure = MeasureWindow{};
}

// ---------------------------------------------------------------------------
// The control commands
// ---------------------------------------------------------------------------

Json ControlError(const std::string& cmd, const std::string& message) {
    Json reply = Json::MakeObject();
    reply.Set("ok", Json::MakeBool(false));
    if (!cmd.empty()) reply.Set("cmd", Json::MakeString(cmd));
    reply.Set("error", Json::MakeString(message));
    return reply;
}

Json ControlOk(const std::string& cmd) {
    Json reply = Json::MakeObject();
    reply.Set("ok", Json::MakeBool(true));
    reply.Set("cmd", Json::MakeString(cmd));
    return reply;
}

// The runner switches the endpoint reads and writes: the settings catalog is
// the list of names, so `get` and `set` refuse a name no switch row carries.
bool FindCatalogSwitch(const std::string& name, SettingsCatalogRow* row) {
    if (name.rfind("BLACKWALL_", 0) != 0) return false;
    for (const SettingsCatalogRow& candidate : SettingsCatalog::Rows()) {
        if (candidate.name == name) {
            if (row != nullptr) *row = candidate;
            return true;
        }
    }
    return false;
}

std::string ReadSwitchEnv(const std::string& name) {
    const char* text = std::getenv(name.c_str());
    return text != nullptr ? std::string(text) : std::string();
}

bool WriteSwitchEnv(const std::string& name, const std::string& value) {
#if defined(_WIN32)
    return _putenv_s(name.c_str(), value.c_str()) == 0;
#else
    return setenv(name.c_str(), value.c_str(), 1) == 0;
#endif
}

bool JsonScalarToText(const Json& value, std::string* out) {
    switch (value.type) {
        case Json::Type::kString:
            *out = value.text;
            return true;
        case Json::Type::kBool:
            *out = value.boolean ? "1" : "0";
            return true;
        case Json::Type::kNumber: {
            char buffer[40];
            if (value.number == static_cast<double>(static_cast<long long>(value.number)) &&
                std::fabs(value.number) < 9.0e15) {
                std::snprintf(buffer, sizeof(buffer), "%lld",
                              static_cast<long long>(value.number));
            } else {
                std::snprintf(buffer, sizeof(buffer), "%.17g", value.number);
            }
            *out = buffer;
            return true;
        }
        default:
            return false;
    }
}

Json HandleControlGet(const Json& request) {
    const Json* name = request.Find("name");
    if (name == nullptr || name->type != Json::Type::kString || name->text.empty()) {
        return ControlError("get", "missing 'name'");
    }
    SettingsCatalogRow row;
    if (!FindCatalogSwitch(name->text, &row)) {
        return ControlError("get", "unknown switch '" + name->text + "'");
    }
    const std::string value = ReadSwitchEnv(name->text);
    Json reply = ControlOk("get");
    reply.Set("name", Json::MakeString(name->text));
    reply.Set("value", Json::MakeString(value));
    reply.Set("set", Json::MakeBool(!value.empty()));
    reply.Set("type", Json::MakeString(row.type));
    reply.Set("default", Json::MakeString(row.default_value));
    return reply;
}

Json HandleControlSet(const Json& request) {
    const Json* name = request.Find("name");
    if (name == nullptr || name->type != Json::Type::kString || name->text.empty()) {
        return ControlError("set", "missing 'name'");
    }
    if (!FindCatalogSwitch(name->text, nullptr)) {
        return ControlError("set", "unknown switch '" + name->text + "'");
    }
    const Json* value = request.Find("value");
    std::string text;
    if (value == nullptr || !JsonScalarToText(*value, &text)) {
        return ControlError("set", "missing or malformed 'value'");
    }
    const std::string previous = ReadSwitchEnv(name->text);
    if (!WriteSwitchEnv(name->text, text)) {
        return ControlError("set", "cannot set '" + name->text + "'");
    }
    Json reply = ControlOk("set");
    reply.Set("name", Json::MakeString(name->text));
    reply.Set("value", Json::MakeString(text));
    reply.Set("previous", Json::MakeString(previous));
    reply.Set("changed", Json::MakeBool(previous != text));
    return reply;
}

Json HandleControlMeasure(const Json& request) {
    const Json* window_field = request.Find("window_ms");
    std::lock_guard<std::mutex> lock(g_measure_mutex);
    if (window_field != nullptr) {
        if (window_field->type != Json::Type::kNumber || !(window_field->number > 0.0)) {
            return ControlError("measure", "'window_ms' must be a positive number");
        }
        const bool clamped = window_field->number > static_cast<double>(kMaxMeasureWindowMs);
        const uint64_t window_ms = clamped ? kMaxMeasureWindowMs
                                           : static_cast<uint64_t>(window_field->number);
        if (g_measure.active) {
            const uint64_t elapsed = SteadyMs() - g_measure.started_ms;
            if (elapsed < g_measure.window_ms) {
                return ControlError("measure", "a measurement window is already open");
            }
            MeasureWindow closed;
            CloseMeasureWindow(&closed);
        }
        g_measure = MeasureWindow{};
        g_measure.active = true;
        g_measure.window_ms = window_ms;
        StampMeasureField(&g_measure);
        Json reply = ControlOk("measure");
        reply.Set("state", Json::MakeString("open"));
        reply.Set("window_ms", Json::MakeNumber(static_cast<double>(window_ms)));
        reply.Set("clamped", Json::MakeBool(clamped));
        reply.Set("elapsed_ms", Json::MakeNumber(0.0));
        return reply;
    }
    if (!g_measure.active) {
        Json reply = ControlOk("measure");
        reply.Set("state", Json::MakeString("idle"));
        reply.Set("elapsed_ms", Json::MakeNumber(0.0));
        return reply;
    }
    MeasureWindow closed;
    CloseMeasureWindow(&closed);
    const bool expired = closed.elapsed_ms >= closed.window_ms;
    Json reply = ControlOk("measure");
    reply.Set("state", Json::MakeString("closed"));
    reply.Set("window_ms", Json::MakeNumber(static_cast<double>(closed.window_ms)));
    reply.Set("elapsed_ms", Json::MakeNumber(static_cast<double>(closed.elapsed_ms)));
    reply.Set("expired", Json::MakeBool(expired));
    reply.Set("wait_edges", Json::MakeNumber(static_cast<double>(closed.edges)));
    reply.Set("dirty_pages", Json::MakeNumber(static_cast<double>(closed.dirty_pages)));
    reply.Set("copy_bytes", Json::MakeNumber(static_cast<double>(closed.copy_bytes)));
    reply.Set("stall_total_ns", Json::MakeNumber(static_cast<double>(closed.stall_total_ns)));
    return reply;
}

Json HandleControlMemory() {
    const MemoryHotspotSnapshot snapshot = MemoryHotspotProfiler::Instance().Snapshot();
    Json parsed;
    std::string error;
    if (!Json::Parse(MemoryHotspotsJson(snapshot), &parsed, &error)) {
        return ControlError("memory", "memory hotspot summary did not serialize");
    }
    Json reply = ControlOk("memory");
    reply.Set("snapshot", std::move(parsed));
    return reply;
}

}  // namespace

bool ControlIpcArmed() {
    if (!g_control_resolved.load(std::memory_order_acquire)) {
        g_control_armed.store(ReadControlSwitchFromEnv(), std::memory_order_relaxed);
        g_control_resolved.store(true, std::memory_order_release);
    }
    return g_control_armed.load(std::memory_order_relaxed);
}

void SetControlIpcArmed(bool armed) {
    g_control_armed.store(armed, std::memory_order_relaxed);
    g_control_resolved.store(true, std::memory_order_release);
}

std::string ControlEndpointName() {
    const char* name = std::getenv("BLACKWALL_DIAG_IPC_ENDPOINT");
    if (name != nullptr && name[0] != '\0') return name;
    return "blackwall-diag-" + std::to_string(ControlProcessId());
}

ControlAnswer HandleControlRequest(const std::string& line) {
    ControlAnswer answer;
    // Blank lines and comments get no reply, the same as the stdio protocol.
    const size_t start = line.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return answer;
    if (line[start] == '#') return answer;

    Json request;
    std::string error;
    if (!Json::Parse(line, &request, &error)) {
        answer.body = ControlError("", "parse error: " + error).Dump();
        return answer;
    }
    if (request.type != Json::Type::kObject) {
        answer.body = ControlError("", "a control request must be a JSON object").Dump();
        return answer;
    }
    const Json* cmd = request.Find("cmd");
    if (cmd == nullptr || cmd->type != Json::Type::kString || cmd->text.empty()) {
        answer.body = ControlError("", "missing 'cmd'").Dump();
        return answer;
    }
    if (cmd->text == "get") {
        answer.body = HandleControlGet(request).Dump();
    } else if (cmd->text == "set") {
        answer.body = HandleControlSet(request).Dump();
    } else if (cmd->text == "measure") {
        answer.body = HandleControlMeasure(request).Dump();
    } else if (cmd->text == "memory") {
        answer.body = HandleControlMemory().Dump();
    } else if (cmd->text == "quit") {
        Json reply = ControlOk("quit");
        reply.Set("quitting", Json::MakeBool(true));
        answer.body = reply.Dump();
        answer.quit = true;
    } else {
        answer.body = ControlError(cmd->text, "unknown command '" + cmd->text + "'").Dump();
    }
    return answer;
}

namespace {

#if defined(_WIN32)

constexpr const char* kPipePrefix = "\\\\.\\pipe\\";

std::string PipePathFor(const std::string& endpoint) {
    const std::string prefix = kPipePrefix;
    if (endpoint.rfind(prefix, 0) == 0) return endpoint;
    return prefix + endpoint;
}

bool WaitOverlappedOrStop(HANDLE pipe, HANDLE io_event, OVERLAPPED* overlapped,
                          DWORD* transferred) {
    HANDLE shutdown = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_control_wake_mutex);
        shutdown = g_control_wake_event;
    }
    if (shutdown == nullptr) return false;
    HANDLE handles[2] = {io_event, shutdown};
    const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
    if (wait == WAIT_OBJECT_0) {
        return GetOverlappedResult(pipe, overlapped, transferred, FALSE) != FALSE;
    }
    CancelIoEx(pipe, overlapped);
    DWORD ignored = 0;
    GetOverlappedResult(pipe, overlapped, &ignored, TRUE);
    return false;
}

bool ServeControlEndpoint() {
    const std::string pipe_path = PipePathFor(ControlEndpointName());
    if (ResetControlWakeEvent() == nullptr) {
        SignalServerReady(false);
        return false;
    }
    HANDLE pipe = CreateNamedPipeA(pipe_path.c_str(),
                                   PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536,
                                   65536, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        SignalServerReady(false);
        return false;
    }
    HANDLE io_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_event == nullptr) {
        CloseHandle(pipe);
        SignalServerReady(false);
        return false;
    }
    g_control_running.store(true, std::memory_order_relaxed);
    SignalServerReady(true);
    bool quit = false;
    while (!quit && !g_control_stop.load(std::memory_order_relaxed)) {
        OVERLAPPED connect_overlapped{};
        connect_overlapped.hEvent = io_event;
        ResetEvent(io_event);
        BOOL connected = ConnectNamedPipe(pipe, &connect_overlapped);
        if (!connected) {
            const DWORD error = GetLastError();
            if (error == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            } else if (error == ERROR_IO_PENDING) {
                DWORD ignored = 0;
                connected = WaitOverlappedOrStop(pipe, io_event, &connect_overlapped,
                                                 &ignored)
                                ? TRUE
                                : FALSE;
            }
        }
        if (!connected) break;
        std::string pending;
        char buffer[4096];
        bool client_gone = false;
        while (!quit && !client_gone && !g_control_stop.load(std::memory_order_relaxed)) {
            OVERLAPPED read_overlapped{};
            read_overlapped.hEvent = io_event;
            ResetEvent(io_event);
            DWORD read = 0;
            BOOL read_ok = ReadFile(pipe, buffer, sizeof(buffer), &read, &read_overlapped);
            if (!read_ok) {
                const DWORD error = GetLastError();
                if (error == ERROR_IO_PENDING) {
                    read_ok = WaitOverlappedOrStop(pipe, io_event, &read_overlapped, &read)
                                  ? TRUE
                                  : FALSE;
                }
            }
            if (!read_ok || read == 0) {
                client_gone = true;
                break;
            }
            pending.append(buffer, read);
            size_t newline = 0;
            while (!quit && (newline = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, newline);
                pending.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                const ControlAnswer answer = HandleControlRequest(line);
                if (!answer.body.empty()) {
                    std::string out = answer.body;
                    out.push_back('\n');
                    OVERLAPPED write_overlapped{};
                    write_overlapped.hEvent = io_event;
                    ResetEvent(io_event);
                    DWORD written = 0;
                    BOOL write_ok = WriteFile(pipe, out.data(),
                                              static_cast<DWORD>(out.size()), &written,
                                              &write_overlapped);
                    if (!write_ok) {
                        const DWORD error = GetLastError();
                        if (error == ERROR_IO_PENDING) {
                            write_ok = WaitOverlappedOrStop(pipe, io_event,
                                                            &write_overlapped, &written)
                                           ? TRUE
                                           : FALSE;
                        }
                    }
                    if (!write_ok || written != static_cast<DWORD>(out.size())) {
                        client_gone = true;
                        break;
                    }
                }
                if (answer.quit) quit = true;
            }
        }
        if (!g_control_stop.load(std::memory_order_relaxed)) {
            FlushFileBuffers(pipe);
        }
        DisconnectNamedPipe(pipe);
    }
    CloseHandle(io_event);
    CloseHandle(pipe);
    g_control_running.store(false, std::memory_order_relaxed);
    return true;
}

bool RoundTripControlEndpoint(const std::string& endpoint, const std::string& request,
                              std::string* answer) {
    const std::string pipe_path = PipePathFor(endpoint);
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 100; ++attempt) {
        pipe = CreateFileA(pipe_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) break;
        const DWORD error = GetLastError();
        if (error == ERROR_PIPE_BUSY) {
            WaitNamedPipeA(pipe_path.c_str(), 50);
            continue;
        }
        if (error == ERROR_FILE_NOT_FOUND) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        return false;
    }
    if (pipe == INVALID_HANDLE_VALUE) return false;
    std::string send = request;
    send.push_back('\n');
    DWORD written = 0;
    const bool sent = WriteFile(pipe, send.data(), static_cast<DWORD>(send.size()), &written,
                                nullptr) != 0 &&
                      written == static_cast<DWORD>(send.size());
    std::string received;
    bool got_line = false;
    while (sent && !got_line) {
        char buffer[4096];
        DWORD read = 0;
        if (!ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) || read == 0) break;
        received.append(buffer, read);
        got_line = received.find('\n') != std::string::npos;
    }
    CloseHandle(pipe);
    if (!sent || !got_line) return false;
    std::string line = received.substr(0, received.find('\n'));
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (answer != nullptr) *answer = line;
    return true;
}

#else  // !_WIN32

std::string SocketPathFor(const std::string& endpoint) {
    if (!endpoint.empty() && endpoint.front() == '/') return endpoint;
    return "/tmp/" + endpoint + ".sock";
}

bool ServeControlEndpoint() {
    const std::string path = SocketPathFor(ControlEndpointName());
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) {
        SignalServerReady(false);
        return false;
    }
    int wake_read = -1;
    int wake_write = -1;
    if (!ResetControlWakePipe(&wake_read, &wake_write)) {
        SignalServerReady(false);
        return false;
    }
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    const int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0) {
        CloseControlWakePipe(wake_read, wake_write);
        SignalServerReady(false);
        return false;
    }
    unlink(path.c_str());
    if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        listen(listener, 4) != 0) {
        close(listener);
        CloseControlWakePipe(wake_read, wake_write);
        SignalServerReady(false);
        return false;
    }
    g_control_running.store(true, std::memory_order_relaxed);
    SignalServerReady(true);
    bool quit = false;
    while (!quit && !g_control_stop.load(std::memory_order_relaxed)) {
        pollfd listeners[2] = {{listener, POLLIN, 0}, {wake_read, POLLIN, 0}};
        const int ready = poll(listeners, 2, -1);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (g_control_stop.load(std::memory_order_relaxed)) break;
        if (listeners[1].revents & (POLLIN | POLLHUP | POLLERR)) break;
        if ((listeners[0].revents & POLLIN) == 0) continue;
        const int client = accept(listener, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR) continue;
            break;
        }
        std::string pending;
        char buffer[4096];
        bool client_gone = false;
        while (!quit && !client_gone && !g_control_stop.load(std::memory_order_relaxed)) {
            pollfd fds[2] = {{client, POLLIN, 0}, {wake_read, POLLIN, 0}};
            const int polled = poll(fds, 2, -1);
            if (polled < 0) {
                if (errno == EINTR) continue;
                client_gone = true;
                break;
            }
            if (g_control_stop.load(std::memory_order_relaxed)) {
                client_gone = true;
                break;
            }
            if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
                client_gone = true;
                break;
            }
            if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;
            const ssize_t received = recv(client, buffer, sizeof(buffer), 0);
            if (received <= 0) {
                client_gone = true;
                break;
            }
            pending.append(buffer, static_cast<size_t>(received));
            size_t newline = 0;
            while (!quit && (newline = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, newline);
                pending.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                const ControlAnswer answer = HandleControlRequest(line);
                if (!answer.body.empty()) {
                    std::string out = answer.body;
                    out.push_back('\n');
                    size_t sent = 0;
                    while (sent < out.size()) {
                        const ssize_t n = send(client, out.data() + sent, out.size() - sent, 0);
                        if (n <= 0) {
                            client_gone = true;
                            break;
                        }
                        sent += static_cast<size_t>(n);
                    }
                }
                if (answer.quit) quit = true;
            }
        }
        close(client);
    }
    close(listener);
    CloseControlWakePipe(wake_read, wake_write);
    unlink(path.c_str());
    g_control_running.store(false, std::memory_order_relaxed);
    return true;
}

bool RoundTripControlEndpoint(const std::string& endpoint, const std::string& request,
                              std::string* answer) {
    const std::string path = SocketPathFor(endpoint);
    int fd = -1;
    for (int attempt = 0; attempt < 100; ++attempt) {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        if (path.size() >= sizeof(address.sun_path)) return false;
        std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return false;
        if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) break;
        close(fd);
        fd = -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (fd < 0) return false;
    std::string payload = request;
    payload.push_back('\n');
    size_t sent = 0;
    bool ok = true;
    while (sent < payload.size()) {
        const ssize_t n = send(fd, payload.data() + sent, payload.size() - sent, 0);
        if (n <= 0) {
            ok = false;
            break;
        }
        sent += static_cast<size_t>(n);
    }
    std::string received;
    bool got_line = false;
    while (ok && !got_line) {
        char buffer[4096];
        const ssize_t n = recv(fd, buffer, sizeof(buffer), 0);
        if (n <= 0) break;
        received.append(buffer, static_cast<size_t>(n));
        got_line = received.find('\n') != std::string::npos;
    }
    close(fd);
    if (!ok || !got_line) return false;
    std::string line = received.substr(0, received.find('\n'));
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (answer != nullptr) *answer = line;
    return true;
}

#endif

}  // namespace

bool RunDiagControlIpcServer() {
    if (!ControlIpcArmed()) return false;
    return ServeControlEndpoint();
}

bool StartDiagControlIpc() {
    if (!ControlIpcArmed()) return false;
    if (DiagControlIpcRunning()) return true;
    if (g_control_thread.joinable()) g_control_thread.join();
    {
        std::lock_guard<std::mutex> lock(g_control_ready_mutex);
        g_control_ready = false;
        g_control_started_ok = false;
    }
    g_control_stop.store(false, std::memory_order_relaxed);
    g_control_thread = std::thread([] { ServeControlEndpoint(); });
    std::unique_lock<std::mutex> lock(g_control_ready_mutex);
    g_control_ready_cv.wait(lock, [] { return g_control_ready; });
    if (!g_control_started_ok) {
        lock.unlock();
        if (g_control_thread.joinable()) g_control_thread.join();
        return false;
    }
    return true;
}

void StopDiagControlIpc() {
    g_control_stop.store(true, std::memory_order_relaxed);
    // Wake the server with the explicit shutdown event or self-pipe. No
    // self-connect is involved, so an idle client already attached does not
    // block the join.
    SignalControlWake();
    if (!g_control_thread.joinable()) {
        g_control_running.store(false, std::memory_order_relaxed);
        return;
    }
    g_control_thread.join();
    g_control_running.store(false, std::memory_order_relaxed);
}

bool DiagControlIpcRunning() {
    return g_control_running.load(std::memory_order_relaxed);
}

bool ControlIpcRoundTrip(const std::string& endpoint, const std::string& request,
                         std::string* answer) {
    return RoundTripControlEndpoint(endpoint, request, answer);
}

}  // namespace blackwall::diag
