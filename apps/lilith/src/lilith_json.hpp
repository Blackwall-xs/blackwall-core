// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lilith::json {

enum class Type {
    kNull,
    kBool,
    kInt,
    kDouble,
    kString,
    kArray,
    kObject,
};

struct Value {
    using Array = std::vector<Value>;
    using Object = std::vector<std::pair<std::string, Value>>;

    Type type = Type::kNull;
    bool bool_val = false;
    std::int64_t int_val = 0;
    double double_val = 0.0;
    std::string string_val;
    Array array_val;
    Object object_val;

    static Value MakeNull() { return Value{}; }
    static Value MakeBool(bool v) {
        Value out;
        out.type = Type::kBool;
        out.bool_val = v;
        return out;
    }
    static Value MakeInt(std::int64_t v) {
        Value out;
        out.type = Type::kInt;
        out.int_val = v;
        return out;
    }
    static Value MakeDouble(double v) {
        Value out;
        out.type = Type::kDouble;
        out.double_val = v;
        return out;
    }
    static Value MakeString(std::string v) {
        Value out;
        out.type = Type::kString;
        out.string_val = std::move(v);
        return out;
    }
    static Value MakeArray(Array v = {}) {
        Value out;
        out.type = Type::kArray;
        out.array_val = std::move(v);
        return out;
    }
    static Value MakeObject(Object v = {}) {
        Value out;
        out.type = Type::kObject;
        out.object_val = std::move(v);
        return out;
    }

    bool IsNull() const { return type == Type::kNull; }
    bool IsBool() const { return type == Type::kBool; }
    bool IsInt() const { return type == Type::kInt; }
    bool IsNumber() const { return type == Type::kInt || type == Type::kDouble; }
    bool IsString() const { return type == Type::kString; }
    bool IsArray() const { return type == Type::kArray; }
    bool IsObject() const { return type == Type::kObject; }

    const Value* Find(std::string_view key) const;
    Value* FindMutable(std::string_view key);
    void Set(std::string key, Value val);

    std::string AsStringOr(std::string_view fallback = "") const;
    std::int64_t AsIntOr(std::int64_t fallback = 0) const;
    std::uint64_t AsUintOr(std::uint64_t fallback = 0) const;
    bool AsBoolOr(bool fallback = false) const;
};

// Strips a leading UTF-8 BOM (EF BB BF) if present (LC-2).
std::string_view StripUtf8Bom(std::string_view input);

// Parses a JSON document (tolerating and stripping a leading UTF-8 BOM).
bool Parse(std::string_view input, Value& out, std::string& error_out);

// Serializes a JSON value with stable key order.
std::string Serialize(const Value& val, int indent = 2);

}  // namespace lilith::json
