#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace fk {

std::wstring AcpToWide(std::string_view acp);
std::string  WideToAcp(std::wstring_view wide);
std::wstring Utf8ToWide(std::string_view utf8);
std::string  WideToUtf8(std::wstring_view wide);
std::string  AcpToUtf8(std::string_view acp);
std::string  Utf8ToAcp(std::string_view utf8);

bool IsValidUtf8(std::string_view bytes);

// Convert an editor buffer (UTF-8 or CP_ACP/GBK) to UTF-8 for clangd (strips UTF-8 BOM if present).
// Sets wasAcp = true if the input was not valid UTF-8 and was converted from CP_ACP.
std::string ConvertBufferToUtf8(std::string_view raw, bool& wasAcp);
std::string_view ExtractLine(std::string_view buf, uint32_t line0);

// Map Keil 1-based (line, byte-col) in rawBuf to LSP 0-based (line, UTF-8 or UTF-16 offset).
struct LspPos {
    uint32_t line = 0;
    uint32_t character = 0;
};
LspPos MapKeilPosToLsp(std::string_view rawBuf, bool wasAcp, uint32_t keilLine1, uint32_t keilCol1, bool utf8Offsets = true);
inline LspPos MapKeilPosToLspUtf8(std::string_view rawBuf, bool wasAcp, uint32_t keilLine1, uint32_t keilCol1) {
    return MapKeilPosToLsp(rawBuf, wasAcp, keilLine1, keilCol1, true);
}

// Map LSP 0-based (line, UTF-8 or UTF-16 offset) back to Keil 1-based (line, byte-col).
struct KeilPos {
    uint32_t line = 1;
    uint32_t column = 1;
};
KeilPos MapLspPosToKeil(std::string_view rawBuf, bool wasAcp, uint32_t lspLine0, uint32_t lspChar, bool utf8Offsets = true);
inline KeilPos MapLspUtf8ToKeilPos(std::string_view rawBuf, bool wasAcp, uint32_t lspLine0, uint32_t lspCharUtf8) {
    return MapLspPosToKeil(rawBuf, wasAcp, lspLine0, lspCharUtf8, true);
}

// Case-insensitive URI key normalization for Windows drive/path map keys
std::string NormalizeUriKey(std::string_view uri);

// Unicode-safe full path normalization (replaces PathCanonicalizeA)
std::wstring NormalizePathWide(std::wstring_view path);
std::string  NormalizePathAcp(std::string_view acpPath);
std::wstring CanonicalKeyWide(std::wstring_view path);

// RFC 3986 file:/// URI conversions with UTF-8 percent-encoding for Chinese paths
std::string  PathWideToFileUri(std::wstring_view path);
std::wstring FileUriToPathWide(std::string_view uri);

uint64_t Fnv1a64(std::string_view data);
std::string Hex64(uint64_t value);

} // namespace fk
