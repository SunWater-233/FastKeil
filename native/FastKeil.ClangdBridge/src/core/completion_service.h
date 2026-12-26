#pragma once

#include "mini_json.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace fk {

// Format a single LSP CompletionItem into Keil Scintilla token ("foo?0", "bar?1", "if", etc.).
std::string FormatCompletionItem(const JsonValue& item);

// True if any item in LSP completion array includes a '.' -> '->' additionalTextEdit fixit.
bool DetectPointerArrowFixit(const JsonValue& itemsArr);

// Merge snippet triggers and LSP items, keeping the original icon on a name collision.
std::vector<std::string> BuildSortedCompletionItems(const JsonValue& lspResult,
                                                    const JsonValue** outItemsArr = nullptr,
                                                    std::unordered_set<std::string> snippets = {});

// Extract bare identifier names of callable completion items (functions, methods, constructors,
// and function-like macros) from an LSP completion result.
std::unordered_set<std::string> ExtractCallableCompletionSymbols(const JsonValue& lspResult);

// Join completion items with Scintilla's listSeparator.
std::string JoinCompletionItems(const std::vector<std::string>& items, char separator);

// Filter sorted items for direct Scintilla auto-retrigger popup.
// A single exact snippet still has a Tab expansion to offer.
bool FilterDirectPopupItems(const std::vector<std::string>& sortedItems,
                            std::string_view typedPrefix,
                            std::vector<std::string>& outFiltered,
                            bool exactSnippet = false);

// Resolve the 1-based byte column to query clangd for actionKind == 1/2/3.
// Handles: injected prefix on truncated buffers, full buffers with Tab-indented lines
// (where Keil's caretCol is visual while column is byte-based), and headless tests.
uint32_t ResolveCompletionQueryCol(std::string_view rawBuf,
                                   uint32_t line1,
                                   uint32_t col1,
                                   uint32_t caretLine1,
                                   uint32_t caretCol1,
                                   int32_t actionKind,
                                   bool columnAtCaret,
                                   bool injectedPrefix,
                                   std::string_view typedPrefix);

// Parse LSP textDocument/signatureHelp result into Keil calltip string ('\x01'-separated)
// and active parameter highlight [start, end).
void ParseSignatureHelpResult(const JsonValue& lspResult,
                              std::string& outCalltip,
                              int32_t& outHlStart,
                              int32_t& outHlEnd);

} // namespace fk
