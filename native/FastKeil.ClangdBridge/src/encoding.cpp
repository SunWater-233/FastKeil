#include "encoding.h"

#include <windows.h>
#include <algorithm>
#include <cstdio>

namespace fk {

std::wstring AcpToWide(std::string_view acp) {
    if (acp.empty()) return {};
    int needed = MultiByteToWideChar(CP_ACP, 0, acp.data(), static_cast<int>(acp.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_ACP, 0, acp.data(), static_cast<int>(acp.size()), out.data(), needed);
    return out;
}

std::string WideToAcp(std::wstring_view wide) {
    if (wide.empty()) return {};
    int needed = WideCharToMultiByte(CP_ACP, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_ACP, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string AcpToUtf8(std::string_view acp) {
    if (acp.empty()) return {};
    return WideToUtf8(AcpToWide(acp));
}

std::string Utf8ToAcp(std::string_view utf8) {
    if (utf8.empty()) return {};
    return WideToAcp(Utf8ToWide(utf8));
}

bool IsValidUtf8(std::string_view bytes) {
    const auto* s = reinterpret_cast<const uint8_t*>(bytes.data());
    size_t i = 0;
    const size_t n = bytes.size();
    while (i < n) {
        uint8_t c = s[i];
        if (c < 0x80) {
            ++i;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= n) return false;
            uint8_t c1 = s[i + 1];
            if ((c1 & 0xC0) != 0x80) return false;
            uint32_t cp = ((c & 0x1F) << 6) | (c1 & 0x3F);
            if (cp < 0x80) return false;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= n) return false;
            uint8_t c1 = s[i + 1], c2 = s[i + 2];
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return false;
            uint32_t cp = ((c & 0x0F) << 12) | ((c1 & 0x3F) << 6) | (c2 & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= n) return false;
            uint8_t c1 = s[i + 1], c2 = s[i + 2], c3 = s[i + 3];
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
            uint32_t cp = ((c & 0x07) << 18) | ((c1 & 0x3F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

std::string ConvertBufferToUtf8(std::string_view raw, bool& wasAcp) {
    if (IsValidUtf8(raw)) {
        wasAcp = false;
        return std::string(raw);
    }
    wasAcp = true;
    return AcpToUtf8(raw);
}

static std::string_view ExtractLine(std::string_view buf, uint32_t line0) {
    size_t pos = 0;
    uint32_t cur = 0;
    while (cur < line0 && pos < buf.size()) {
        size_t nl = buf.find('\n', pos);
        if (nl == std::string_view::npos) return {};
        pos = nl + 1;
        ++cur;
    }
    if (cur < line0) return {};
    size_t end = buf.find('\n', pos);
    if (end == std::string_view::npos) end = buf.size();
    if (end > pos && buf[end - 1] == '\r') --end;
    return buf.substr(pos, end - pos);
}

LspPos MapKeilPosToLspUtf8(std::string_view rawBuf, bool wasAcp, uint32_t keilLine1, uint32_t keilCol1) {
    LspPos out;
    out.line = keilLine1 > 0 ? keilLine1 - 1 : 0;
    uint32_t col0 = keilCol1 > 0 ? keilCol1 - 1 : 0;
    if (!wasAcp || col0 == 0 || rawBuf.empty()) {
        out.character = col0;
        return out;
    }
    std::string_view lineView = ExtractLine(rawBuf, out.line);
    size_t byteCount = std::min<size_t>(col0, lineView.size());
    std::string utf8Prefix = AcpToUtf8(lineView.substr(0, byteCount));
    out.character = static_cast<uint32_t>(utf8Prefix.size());
    return out;
}

KeilPos MapLspUtf8ToKeilPos(std::string_view rawBuf, bool wasAcp, uint32_t lspLine0, uint32_t lspCharUtf8) {
    KeilPos out;
    out.line = lspLine0 + 1;
    if (!wasAcp || lspCharUtf8 == 0 || rawBuf.empty()) {
        out.column = lspCharUtf8 + 1;
        return out;
    }
    std::string_view lineView = ExtractLine(rawBuf, lspLine0);
    std::string lineUtf8 = AcpToUtf8(lineView);
    size_t clamped = std::min<size_t>(lspCharUtf8, lineUtf8.size());
    std::string acpPrefix = Utf8ToAcp(std::string_view(lineUtf8).substr(0, clamped));
    out.column = static_cast<uint32_t>(acpPrefix.size()) + 1;
    return out;
}

std::wstring NormalizePathWide(std::wstring_view path) {
    if (path.empty()) return {};
    std::wstring tmp(path);
    std::replace(tmp.begin(), tmp.end(), L'/', L'\\');
    DWORD needed = GetFullPathNameW(tmp.c_str(), 0, nullptr, nullptr);
    if (needed == 0) return tmp;
    std::wstring out(static_cast<size_t>(needed), L'\0');
    DWORD written = GetFullPathNameW(tmp.c_str(), needed, out.data(), nullptr);
    if (written == 0) return tmp;
    out.resize(written);
    // Strip trailing backslash except drive root (e.g. "C:\")
    while (out.size() > 3 && out.back() == L'\\') {
        out.pop_back();
    }
    return out;
}

std::string NormalizePathAcp(std::string_view acpPath) {
    return WideToAcp(NormalizePathWide(AcpToWide(acpPath)));
}

std::wstring CanonicalKeyWide(std::wstring_view path) {
    std::wstring norm = NormalizePathWide(path);
    if (!norm.empty()) {
        CharLowerBuffW(norm.data(), static_cast<DWORD>(norm.size()));
    }
    return norm;
}

static bool IsUriUnreserved(uint8_t c) {
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '-' || c == '.' || c == '_' || c == '~' || c == '/';
}

std::string PathWideToFileUri(std::wstring_view path) {
    std::wstring norm = NormalizePathWide(path);
    std::string utf8 = WideToUtf8(norm);
    std::replace(utf8.begin(), utf8.end(), '\\', '/');

    std::string uri;
    uri.reserve(utf8.size() * 2 + 10);
    uri = "file:///";

    size_t start = 0;
    // Preserve drive letter "C:" cleanly (clangd accepts "file:///C:/..." and "file:///c:/...")
    if (utf8.size() >= 2 && std::isalpha(static_cast<unsigned char>(utf8[0])) && utf8[1] == ':') {
        uri.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(utf8[0]))));
        uri.push_back(':');
        start = 2;
    }

    static constexpr char kHex[] = "0123456789ABCDEF";
    for (size_t i = start; i < utf8.size(); ++i) {
        uint8_t c = static_cast<uint8_t>(utf8[i]);
        if (IsUriUnreserved(c)) {
            uri.push_back(static_cast<char>(c));
        } else {
            uri.push_back('%');
            uri.push_back(kHex[(c >> 4) & 0xF]);
            uri.push_back(kHex[c & 0xF]);
        }
    }
    return uri;
}

static int HexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::wstring FileUriToPathWide(std::string_view uri) {
    constexpr std::string_view kPrefix = "file://";
    if (uri.size() < kPrefix.size() || uri.substr(0, kPrefix.size()) != kPrefix) {
        return NormalizePathWide(Utf8ToWide(uri));
    }
    std::string_view rest = uri.substr(kPrefix.size());
    std::string decoded;
    decoded.reserve(rest.size());
    for (size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] == '%' && i + 2 < rest.size()) {
            int hi = HexDigit(rest[i + 1]);
            int lo = HexDigit(rest[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decoded.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        decoded.push_back(rest[i]);
    }
    // Strip leading '/' before Windows drive letter: "/D:/foo" -> "D:/foo"
    if (decoded.size() >= 3 && decoded[0] == '/' &&
        std::isalpha(static_cast<unsigned char>(decoded[1])) && decoded[2] == ':') {
        decoded.erase(0, 1);
    }
    return NormalizePathWide(Utf8ToWide(decoded));
}

uint64_t Fnv1a64(std::string_view data) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : data) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string Hex64(uint64_t value) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(value));
    return std::string(buf);
}

} // namespace fk
