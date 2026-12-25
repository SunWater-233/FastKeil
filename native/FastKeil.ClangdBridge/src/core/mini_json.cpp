#include "mini_json.h"

#include <charconv>
#include <cstdio>
#include <cstdlib>

namespace fk {

static void AppendEscapedString(std::string& out, const std::string& s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

static void DumpRec(std::string& out, const JsonValue& v) {
    switch (v.type) {
        case JsonValue::Type::Null:
            out += "null";
            break;
        case JsonValue::Type::Bool:
            out += v.boolVal ? "true" : "false";
            break;
        case JsonValue::Type::Int: {
            char buf[32];
            auto res = std::to_chars(buf, buf + sizeof(buf), v.intVal);
            out.append(buf, res.ptr);
            break;
        }
        case JsonValue::Type::Double: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", v.doubleVal);
            out += buf;
            break;
        }
        case JsonValue::Type::String:
            AppendEscapedString(out, v.strVal);
            break;
        case JsonValue::Type::Array:
            out.push_back('[');
            for (size_t i = 0; i < v.arrVal.size(); ++i) {
                if (i > 0) out.push_back(',');
                DumpRec(out, v.arrVal[i]);
            }
            out.push_back(']');
            break;
        case JsonValue::Type::Object: {
            out.push_back('{');
            bool first = true;
            for (const auto& [k, val] : v.objVal) {
                if (!first) out.push_back(',');
                first = false;
                AppendEscapedString(out, k);
                out.push_back(':');
                DumpRec(out, val);
            }
            out.push_back('}');
            break;
        }
    }
}

std::string JsonValue::Dump() const {
    std::string out;
    out.reserve(256);
    DumpRec(out, *this);
    return out;
}

namespace {

class Parser {
public:
    explicit Parser(std::string_view text) : s_(text) {}

    bool ParseRoot(JsonValue& out) {
        SkipWs();
        if (!ParseValue(out, 0)) return false;
        SkipWs();
        return pos_ == s_.size();
    }

private:
    std::string_view s_;
    size_t pos_ = 0;

    void SkipWs() {
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    bool ParseValue(JsonValue& out, int depth) {
        if (depth > 128) return false;
        SkipWs();
        if (pos_ >= s_.size()) return false;
        char c = s_[pos_];
        if (c == '"') return ParseString(out);
        if (c == '{') return ParseObject(out, depth + 1);
        if (c == '[') return ParseArray(out, depth + 1);
        if (c == 't') return ParseLiteral("true", JsonValue(true), out);
        if (c == 'f') return ParseLiteral("false", JsonValue(false), out);
        if (c == 'n') return ParseLiteral("null", JsonValue(nullptr), out);
        if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber(out);
        return false;
    }

    bool ParseLiteral(std::string_view lit, JsonValue val, JsonValue& out) {
        if (s_.substr(pos_, lit.size()) != lit) return false;
        pos_ += lit.size();
        out = std::move(val);
        return true;
    }

    static bool ParseHex4(std::string_view s, size_t pos, uint32_t& out) {
        if (pos + 4 > s.size()) return false;
        uint32_t v = 0;
        for (size_t i = 0; i < 4; ++i) {
            char c = s[pos + i];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        out = v;
        return true;
    }

    static void AppendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool ParseRawString(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        size_t chunkStart = pos_;
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') {
                out.append(s_.data() + chunkStart, (pos_ - 1) - chunkStart);
                return true;
            }
            if (c == '\\') {
                out.append(s_.data() + chunkStart, (pos_ - 1) - chunkStart);
                if (pos_ >= s_.size()) return false;
                char esc = s_[pos_++];
                switch (esc) {
                    case '"':  out.push_back('"');  break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/');  break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!ParseHex4(s_, pos_, cp)) return false;
                        pos_ += 4;
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (pos_ + 6 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                                uint32_t low = 0;
                                if (ParseHex4(s_, pos_ + 2, low) && low >= 0xDC00 && low <= 0xDFFF) {
                                    pos_ += 6;
                                    cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                                }
                            }
                        }
                        AppendUtf8(out, cp);
                        break;
                    }
                    default:
                        return false;
                }
                chunkStart = pos_;
            }
        }
        return false;
    }

    bool ParseString(JsonValue& out) {
        out = JsonValue();
        out.type = JsonValue::Type::String;
        return ParseRawString(out.strVal);
    }

    bool ParseNumber(JsonValue& out) {
        size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
        while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        bool isFloat = false;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            isFloat = true;
            ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            isFloat = true;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        std::string_view num = s_.substr(start, pos_ - start);
        if (!isFloat) {
            int64_t val = 0;
            auto res = std::from_chars(num.data(), num.data() + num.size(), val);
            if (res.ec == std::errc{}) {
                out = JsonValue(val);
                return true;
            }
        }
        std::string tmp(num);
        char* endPtr = nullptr;
        double d = std::strtod(tmp.c_str(), &endPtr);
        if (!endPtr || endPtr != tmp.c_str() + tmp.size()) return false;
        out = JsonValue(d);
        return true;
    }

    bool ParseArray(JsonValue& out, int depth) {
        ++pos_; // '['
        out = JsonValue::Array();
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            JsonValue elem;
            if (!ParseValue(elem, depth)) return false;
            out.arrVal.push_back(std::move(elem));
            SkipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') return false;
            ++pos_;
        }
    }

    bool ParseObject(JsonValue& out, int depth) {
        ++pos_; // '{'
        out = JsonValue::Object();
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            SkipWs();
            std::string key;
            if (!ParseRawString(key)) return false;
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            JsonValue val;
            if (!ParseValue(val, depth)) return false;
            out.objVal.emplace_back(std::move(key), std::move(val));
            SkipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') return false;
            ++pos_;
        }
    }
};

} // namespace

bool JsonValue::Parse(std::string_view text, JsonValue& out) {
    Parser p(text);
    return p.ParseRoot(out);
}

} // namespace fk
