#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fk {

struct JsonValue {
    enum class Type { Null, Bool, Int, Double, String, Array, Object };

    Type type = Type::Null;
    bool boolVal = false;
    int64_t intVal = 0;
    double doubleVal = 0.0;
    std::string strVal;
    std::vector<JsonValue> arrVal;
    // Flat vector instead of std::map avoids thousands of RB-tree allocations when parsing
    // large clangd completion responses and allows zero-allocation string_view lookups.
    std::vector<std::pair<std::string, JsonValue>> objVal;

    JsonValue() = default;
    JsonValue(std::nullptr_t) : type(Type::Null) {}
    JsonValue(bool b) : type(Type::Bool), boolVal(b) {}
    JsonValue(int v) : type(Type::Int), intVal(v) {}
    JsonValue(uint32_t v) : type(Type::Int), intVal(static_cast<int64_t>(v)) {}
    JsonValue(int64_t v) : type(Type::Int), intVal(v) {}
    JsonValue(double v) : type(Type::Double), doubleVal(v) {}
    JsonValue(const char* s) : type(Type::String), strVal(s ? s : "") {}
    JsonValue(std::string s) : type(Type::String), strVal(std::move(s)) {}
    JsonValue(std::string_view s) : type(Type::String), strVal(s) {}

    static JsonValue Array() { JsonValue v; v.type = Type::Array; return v; }
    static JsonValue Object() { JsonValue v; v.type = Type::Object; return v; }

    bool IsNull() const { return type == Type::Null; }
    bool IsBool() const { return type == Type::Bool; }
    bool IsNumber() const { return type == Type::Int || type == Type::Double; }
    bool IsString() const { return type == Type::String; }
    bool IsArray() const { return type == Type::Array; }
    bool IsObject() const { return type == Type::Object; }

    int64_t AsInt(int64_t def = 0) const {
        if (type == Type::Int) return intVal;
        if (type == Type::Double) return static_cast<int64_t>(doubleVal);
        return def;
    }

    const std::string& AsString() const {
        static const std::string kEmpty;
        return type == Type::String ? strVal : kEmpty;
    }

    const JsonValue* Get(std::string_view key) const {
        if (type != Type::Object) return nullptr;
        // Scan backwards so if duplicate keys existed, the last one wins (RFC 8259 convention)
        for (size_t i = objVal.size(); i > 0; --i) {
            if (objVal[i - 1].first == key) {
                return &objVal[i - 1].second;
            }
        }
        return nullptr;
    }

    JsonValue& operator[](std::string_view key) {
        if (type != Type::Object) {
            type = Type::Object;
            objVal.clear();
        }
        for (auto& kv : objVal) {
            if (kv.first == key) return kv.second;
        }
        objVal.emplace_back(std::string(key), JsonValue{});
        return objVal.back().second;
    }

    void Push(JsonValue v) {
        if (type != Type::Array) {
            type = Type::Array;
            arrVal.clear();
        }
        arrVal.push_back(std::move(v));
    }

    std::string Dump() const;
    static bool Parse(std::string_view text, JsonValue& out);
};

} // namespace fk
