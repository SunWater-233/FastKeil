#pragma once

#include "clangd_client.h"
#include "keil_abi.h"

#include <string>
#include <string_view>
#include <vector>

namespace fk {

// Convert clangd PublishedDiagnostics to Keil DiagItems, respecting UVCC.ini ignore rules,
// encoding (UTF-8 / GBK / UTF-8 BOM), and LSP offset encoding (UTF-8 / UTF-16).
std::vector<DiagItem> BuildKeilDiagnostics(const PublishedDiagnostics& pd,
                                           std::string_view rawBuf,
                                           bool wasAcp,
                                           bool utf8Offsets,
                                           const std::wstring& filePathW);

} // namespace fk
