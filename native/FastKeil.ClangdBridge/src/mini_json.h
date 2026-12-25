#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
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
    std::map<std::string, JsonValue> objVal;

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

    const JsonValue* Get(const std::string& key) const {
        if (type != Type::Object) return nullptr;
        auto it = objVal.find(key);
        return it == objVal.end() ? nullptr : &it->second;
    }

    JsonValue& operator[](const std::string& key) {
        if (type != Type::Object) {
            type = Type::Object;
            objVal.clear();
        }
        return objVal[key];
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
