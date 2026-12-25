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

// Convert an editor buffer (UTF-8 or CP_ACP/GBK) to UTF-8 for clangd.
// Sets wasAcp = true if the input was not valid UTF-8 and was converted from CP_ACP.
std::string ConvertBufferToUtf8(std::string_view raw, bool& wasAcp);

// Map Keil 1-based (line, byte-col) in rawBuf to LSP 0-based (line, UTF-8 byte-col).
struct LspPos {
    uint32_t line = 0;
    uint32_t character = 0;
};
LspPos MapKeilPosToLspUtf8(std::string_view rawBuf, bool wasAcp, uint32_t keilLine1, uint32_t keilCol1);

// Map LSP 0-based (line, UTF-8 byte-col) back to Keil 1-based (line, byte-col).
struct KeilPos {
    uint32_t line = 1;
    uint32_t column = 1;
};
KeilPos MapLspUtf8ToKeilPos(std::string_view rawBuf, bool wasAcp, uint32_t lspLine0, uint32_t lspCharUtf8);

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
