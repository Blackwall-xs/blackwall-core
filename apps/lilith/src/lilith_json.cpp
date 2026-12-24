// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lilith_json.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace lilith::json {

const Value* Value::Find(std::string_view key) const {
    if (type != Type::kObject) {
        return nullptr;
    }
    for (const auto& kv : object_val) {
        if (kv.first == key) {
            return &kv.second;
        }
    }
    return nullptr;
}

Value* Value::FindMutable(std::string_view key) {
    if (type != Type::kObject) {
        return nullptr;
    }
    for (auto& kv : object_val) {
        if (kv.first == key) {
            return &kv.second;
        }
    }
    return nullptr;
}

void Value::Set(std::string key, Value val) {
    if (type != Type::kObject) {
        type = Type::kObject;
        object_val.clear();
    }
    for (auto& kv : object_val) {
        if (kv.first == key) {
            kv.second = std::move(val);
            return;
        }
    }
    object_val.emplace_back(std::move(key), std::move(val));
}

std::string Value::AsStringOr(std::string_view fallback) const {
    if (type == Type::kString) {
        return string_val;
    }
    return std::string(fallback);
}

std::int64_t Value::AsIntOr(std::int64_t fallback) const {
    if (type == Type::kInt) {
        return int_val;
    }
    if (type == Type::kDouble && std::isfinite(double_val)) {
        return static_cast<std::int64_t>(double_val);
    }
    return fallback;
}

std::uint64_t Value::AsUintOr(std::uint64_t fallback) const {
    if (type == Type::kInt && int_val >= 0) {
        return static_cast<std::uint64_t>(int_val);
    }
    if (type == Type::kDouble && std::isfinite(double_val) && double_val >= 0.0) {
        return static_cast<std::uint64_t>(double_val);
    }
    return fallback;
}

bool Value::AsBoolOr(bool fallback) const {
    if (type == Type::kBool) {
        return bool_val;
    }
    return fallback;
}

std::string_view StripUtf8Bom(std::string_view input) {
    if (input.size() >= 3 &&
        static_cast<unsigned char>(input[0]) == 0xEFU &&
        static_cast<unsigned char>(input[1]) == 0xBBU &&
        static_cast<unsigned char>(input[2]) == 0xBFU) {
        return input.substr(3);
    }
    return input;
}

namespace {

class Parser {
public:
    explicit Parser(std::string_view src) : src_(src) {}

    bool ParseRoot(Value& out, std::string& error_out) {
        SkipWs();
        if (!ParseValue(out, 0, error_out)) {
            return false;
        }
        SkipWs();
        if (pos_ != src_.size()) {
            error_out = "Unexpected trailing characters after JSON document";
            return false;
        }
        return true;
    }

private:
    static constexpr int kMaxDepth = 64;

    void SkipWs() {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool ParseValue(Value& out, int depth, std::string& error_out) {
        if (depth > kMaxDepth) {
            error_out = "JSON nesting depth exceeded";
            return false;
        }
        SkipWs();
        if (pos_ >= src_.size()) {
            error_out = "Unexpected end of JSON input";
            return false;
        }
        const char c = src_[pos_];
        if (c == '{') {
            return ParseObject(out, depth + 1, error_out);
        }
        if (c == '[') {
            return ParseArray(out, depth + 1, error_out);
        }
        if (c == '"') {
            std::string s;
            if (!ParseString(s, error_out)) {
                return false;
            }
            out = Value::MakeString(std::move(s));
            return true;
        }
        if (c == 't' && src_.substr(pos_, 4) == "true") {
            pos_ += 4;
            out = Value::MakeBool(true);
            return true;
        }
        if (c == 'f' && src_.substr(pos_, 5) == "false") {
            pos_ += 5;
            out = Value::MakeBool(false);
            return true;
        }
        if (c == 'n' && src_.substr(pos_, 4) == "null") {
            pos_ += 4;
            out = Value::MakeNull();
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return ParseNumber(out, error_out);
        }
        error_out = std::string("Unexpected token in JSON: '") + c + "'";
        return false;
    }

    static void AppendUtf8(std::string& dst, std::uint32_t cp) {
        if (cp <= 0x7FU) {
            dst.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFU) {
            dst.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
            dst.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        } else if (cp <= 0xFFFFU) {
            dst.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
            dst.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
            dst.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        } else {
            dst.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
            dst.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
            dst.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
            dst.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        }
    }

    bool ParseHex4(std::uint32_t& out) {
        if (pos_ + 4 > src_.size()) {
            return false;
        }
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = src_[pos_++];
            v <<= 4U;
            if (c >= '0' && c <= '9') {
                v |= static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                v |= static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                v |= static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
        }
        out = v;
        return true;
    }

    bool ParseString(std::string& out, std::string& error_out) {
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            error_out = "Expected '\"'";
            return false;
        }
        ++pos_;
        out.clear();
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            if (c == '"') {
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20U) {
                error_out = "Unescaped control character in JSON string";
                return false;
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= src_.size()) {
                error_out = "Unterminated escape sequence in JSON string";
                return false;
            }
            const char esc = src_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!ParseHex4(cp)) {
                        error_out = "Invalid \\uXXXX escape in JSON string";
                        return false;
                    }
                    if (cp >= 0xD800U && cp <= 0xDBFFU &&
                        pos_ + 2 <= src_.size() && src_[pos_] == '\\' && src_[pos_ + 1] == 'u') {
                        pos_ += 2;
                        std::uint32_t low = 0;
                        if (!ParseHex4(low) || low < 0xDC00U || low > 0xDFFFU) {
                            error_out = "Invalid UTF-16 surrogate pair in JSON string";
                            return false;
                        }
                        cp = 0x10000U + (((cp - 0xD800U) << 10U) | (low - 0xDC00U));
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default:
                    error_out = "Unknown escape sequence in JSON string";
                    return false;
            }
        }
        error_out = "Unterminated JSON string";
        return false;
    }

    bool ParseNumber(Value& out, std::string& error_out) {
        const std::size_t start = pos_;
        if (src_[pos_] == '-') {
            ++pos_;
        }
        if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
            error_out = "Invalid JSON number";
            return false;
        }
        if (src_[pos_] == '0') {
            ++pos_;
        } else {
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                ++pos_;
            }
        }
        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                error_out = "Invalid JSON fraction";
                return false;
            }
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                ++pos_;
            }
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                error_out = "Invalid JSON exponent";
                return false;
            }
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                ++pos_;
            }
        }

        const std::string token(src_.substr(start, pos_ - start));
        if (!is_float) {
            char* end_ptr = nullptr;
            const long long parsed = std::strtoll(token.c_str(), &end_ptr, 10);
            if (end_ptr == token.c_str() + token.size() &&
                parsed >= (std::numeric_limits<std::int64_t>::min)() &&
                parsed <= (std::numeric_limits<std::int64_t>::max)()) {
                out = Value::MakeInt(static_cast<std::int64_t>(parsed));
                return true;
            }
        }
        char* end_ptr = nullptr;
        const double d = std::strtod(token.c_str(), &end_ptr);
        if (end_ptr != token.c_str() + token.size() || !std::isfinite(d)) {
            error_out = "JSON number out of range";
            return false;
        }
        out = Value::MakeDouble(d);
        return true;
    }

    bool ParseArray(Value& out, int depth, std::string& error_out) {
        ++pos_;  // '['
        Value::Array arr;
        SkipWs();
        if (pos_ < src_.size() && src_[pos_] == ']') {
            ++pos_;
            out = Value::MakeArray(std::move(arr));
            return true;
        }
        while (true) {
            Value elem;
            if (!ParseValue(elem, depth, error_out)) {
                return false;
            }
            arr.push_back(std::move(elem));
            SkipWs();
            if (pos_ >= src_.size()) {
                error_out = "Unterminated JSON array";
                return false;
            }
            if (src_[pos_] == ']') {
                ++pos_;
                out = Value::MakeArray(std::move(arr));
                return true;
            }
            if (src_[pos_] != ',') {
                error_out = "Expected ',' or ']' in JSON array";
                return false;
            }
            ++pos_;
        }
    }

    bool ParseObject(Value& out, int depth, std::string& error_out) {
        ++pos_;  // '{'
        Value obj = Value::MakeObject();
        SkipWs();
        if (pos_ < src_.size() && src_[pos_] == '}') {
            ++pos_;
            out = std::move(obj);
            return true;
        }
        while (true) {
            SkipWs();
            std::string key;
            if (!ParseString(key, error_out)) {
                return false;
            }
            SkipWs();
            if (pos_ >= src_.size() || src_[pos_] != ':') {
                error_out = "Expected ':' after JSON object key";
                return false;
            }
            ++pos_;
            Value val;
            if (!ParseValue(val, depth, error_out)) {
                return false;
            }
            obj.Set(std::move(key), std::move(val));
            SkipWs();
            if (pos_ >= src_.size()) {
                error_out = "Unterminated JSON object";
                return false;
            }
            if (src_[pos_] == '}') {
                ++pos_;
                out = std::move(obj);
                return true;
            }
            if (src_[pos_] != ',') {
                error_out = "Expected ',' or '}' in JSON object";
                return false;
            }
            ++pos_;
        }
    }

    std::string_view src_;
    std::size_t pos_ = 0;
};

void EscapeString(std::string& dst, std::string_view s) {
    dst.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': dst += "\\\""; break;
            case '\\': dst += "\\\\"; break;
            case '\b': dst += "\\b"; break;
            case '\f': dst += "\\f"; break;
            case '\n': dst += "\\n"; break;
            case '\r': dst += "\\r"; break;
            case '\t': dst += "\\t"; break;
            default:
                if (c < 0x20U) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    dst += buf;
                } else {
                    dst.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    dst.push_back('"');
}

void SerializeImpl(std::string& dst, const Value& val, int indent, int depth) {
    switch (val.type) {
        case Type::kNull:
            dst += "null";
            break;
        case Type::kBool:
            dst += (val.bool_val ? "true" : "false");
            break;
        case Type::kInt:
            dst += std::to_string(val.int_val);
            break;
        case Type::kDouble: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", val.double_val);
            dst += buf;
            break;
        }
        case Type::kString:
            EscapeString(dst, val.string_val);
            break;
        case Type::kArray: {
            if (val.array_val.empty()) {
                dst += "[]";
                break;
            }
            dst.push_back('[');
            for (std::size_t i = 0; i < val.array_val.size(); ++i) {
                if (i > 0) {
                    dst.push_back(',');
                }
                if (indent > 0) {
                    dst.push_back('\n');
                    dst.append(static_cast<std::size_t>((depth + 1) * indent), ' ');
                }
                SerializeImpl(dst, val.array_val[i], indent, depth + 1);
            }
            if (indent > 0) {
                dst.push_back('\n');
                dst.append(static_cast<std::size_t>(depth * indent), ' ');
            }
            dst.push_back(']');
            break;
        }
        case Type::kObject: {
            if (val.object_val.empty()) {
                dst += "{}";
                break;
            }
            dst.push_back('{');
            for (std::size_t i = 0; i < val.object_val.size(); ++i) {
                if (i > 0) {
                    dst.push_back(',');
                }
                if (indent > 0) {
                    dst.push_back('\n');
                    dst.append(static_cast<std::size_t>((depth + 1) * indent), ' ');
                }
                EscapeString(dst, val.object_val[i].first);
                dst += (indent > 0 ? ": " : ":");
                SerializeImpl(dst, val.object_val[i].second, indent, depth + 1);
            }
            if (indent > 0) {
                dst.push_back('\n');
                dst.append(static_cast<std::size_t>(depth * indent), ' ');
            }
            dst.push_back('}');
            break;
        }
    }
}

}  // namespace

bool Parse(std::string_view input, Value& out, std::string& error_out) {
    error_out.clear();
    const std::string_view stripped = StripUtf8Bom(input);
    Parser parser(stripped);
    return parser.ParseRoot(out, error_out);
}

std::string Serialize(const Value& val, int indent) {
    std::string out;
    SerializeImpl(out, val, indent, 0);
    out.push_back('\n');
    return out;
}

}  // namespace lilith::json
