#include "completion_service.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace fk {

namespace {

std::string ExtractCompletionBareName(const JsonValue& item) {
    std::string text;
    if (const JsonValue* ft = item.Get("filterText"); ft && ft->IsString() && !ft->AsString().empty()) {
        text = ft->AsString();
    } else if (const JsonValue* it = item.Get("insertText"); it && it->IsString() && !it->AsString().empty()) {
        text = it->AsString();
    } else if (const JsonValue* lb = item.Get("label"); lb && lb->IsString()) {
        text = lb->AsString();
    }

    // Strip leading space / bullet clangd puts for auto-include completions
    while (!text.empty() && (text.front() == ' ' || static_cast<unsigned char>(text.front()) > 0x7F)) {
        text.erase(0, 1);
    }
    size_t cut = text.find_first_of("(<$;: \t\r\n");
    if (cut != std::string::npos) text.resize(cut);
    return text;
}

bool IsCallableCompletionItem(const JsonValue& item, std::string_view bareName) {
    if (bareName.empty()) return false;
    int kind = static_cast<int>(item.Get("kind") ? item.Get("kind")->AsInt(0) : 0);
    if (kind == 2 || kind == 3 || kind == 4) { // Method, Function, Constructor
        return true;
    }
    if (kind == 1) { // Text (clangd uses Text for preprocessor macros)
        if (const JsonValue* lb = item.Get("label"); lb && lb->IsString()) {
            std::string_view label = lb->AsString();
            while (!label.empty() && (label.front() == ' ' || static_cast<unsigned char>(label.front()) > 0x7F)) {
                label.remove_prefix(1);
            }
            if (label.size() > bareName.size() &&
                label.compare(0, bareName.size(), bareName) == 0 &&
                label[bareName.size()] == '(') {
                return true;
            }
        }
    }
    return false;
}

} // namespace

std::string FormatCompletionItem(const JsonValue& item) {
    std::string text = ExtractCompletionBareName(item);
    if (text.empty()) return {};

    int kind = static_cast<int>(item.Get("kind") ? item.Get("kind")->AsInt(0) : 0);
    const char* suffix = "";
    switch (kind) {
        case 2:  // Method
        case 3:  // Function
        case 4:  // Constructor
            suffix = "?1";
            break;
        case 5:  // Field
        case 6:  // Variable
        case 7:  // Class
        case 8:  // Interface
        case 9:  // Module
        case 10: // Property
        case 13: // Enum
        case 20: // EnumMember
        case 21: // Constant
        case 22: // Struct
        case 25: // TypeParameter
            suffix = "?0";
            break;
        default:
            suffix = "";
            break;
    }
    return text + suffix;
}

bool DetectPointerArrowFixit(const JsonValue& itemsArr) {
    if (!itemsArr.IsArray()) return false;
    for (const auto& item : itemsArr.arrVal) {
        const JsonValue* edits = item.Get("additionalTextEdits");
        if (edits && edits->IsArray()) {
            for (const auto& ed : edits->arrVal) {
                if (const JsonValue* nt = ed.Get("newText"); nt && nt->IsString() && nt->AsString() == "->") {
                    return true;
                }
            }
        }
    }
    return false;
}

std::vector<std::string> BuildSortedCompletionItems(const JsonValue& lspResult,
                                                    const JsonValue** outItemsArr,
                                                    std::unordered_set<std::string> snippets) {
    const JsonValue* itemsArr = nullptr;
    if (lspResult.IsArray()) itemsArr = &lspResult;
    else if (lspResult.IsObject()) itemsArr = lspResult.Get("items");
    if (outItemsArr) *outItemsArr = itemsArr;

    std::vector<std::string> sortedItems;
    if (itemsArr && itemsArr->IsArray()) {
        sortedItems.reserve(itemsArr->arrVal.size() + snippets.size());
        for (const auto& it : itemsArr->arrVal) {
            std::string formatted = FormatCompletionItem(it);
            if (formatted.empty()) continue;
            if (!snippets.empty()) snippets.erase(formatted.substr(0, formatted.find('?')));
            sortedItems.push_back(std::move(formatted));
        }
    }
    sortedItems.insert(sortedItems.end(), snippets.begin(), snippets.end());
    std::sort(sortedItems.begin(), sortedItems.end());
    sortedItems.erase(std::unique(sortedItems.begin(), sortedItems.end()), sortedItems.end());
    return sortedItems;
}

std::unordered_set<std::string> ExtractCallableCompletionSymbols(const JsonValue& lspResult) {
    const JsonValue* itemsArr = nullptr;
    if (lspResult.IsArray()) itemsArr = &lspResult;
    else if (lspResult.IsObject()) itemsArr = lspResult.Get("items");

    std::unordered_set<std::string> callables;
    if (!itemsArr || !itemsArr->IsArray()) return callables;

    for (const auto& it : itemsArr->arrVal) {
        std::string bare = ExtractCompletionBareName(it);
        if (IsCallableCompletionItem(it, bare)) {
            callables.insert(std::move(bare));
        }
    }
    return callables;
}

std::string JoinCompletionItems(const std::vector<std::string>& items, char separator) {
    std::string joined;
    size_t totalBytes = 0;
    for (const auto& s : items) totalBytes += s.size() + 1;
    joined.reserve(totalBytes);
    for (const auto& s : items) {
        if (!joined.empty()) joined.push_back(separator);
        joined.append(s);
    }
    return joined;
}

bool FilterDirectPopupItems(const std::vector<std::string>& sortedItems,
                            std::string_view typedPrefix,
                            std::vector<std::string>& outFiltered,
                            bool exactSnippet) {
    outFiltered.clear();
    outFiltered.reserve(sortedItems.size());
    for (const auto& s : sortedItems) {
        if (s.size() >= typedPrefix.size() &&
            _strnicmp(s.c_str(), typedPrefix.data(), typedPrefix.size()) == 0) {
            outFiltered.push_back(s);
        }
    }
    if (outFiltered.empty()) return false;
    if (!exactSnippet && outFiltered.size() == 1) {
        std::string_view bare = outFiltered[0];
        size_t q = bare.find('?');
        if (q != std::string_view::npos) bare = bare.substr(0, q);
        if (bare == typedPrefix) return false;
    }
    return true;
}

uint32_t ResolveCompletionQueryCol(std::string_view rawBuf,
                                   uint32_t line1,
                                   uint32_t col1,
                                   uint32_t caretLine1,
                                   uint32_t caretCol1,
                                   int32_t actionKind,
                                   bool columnAtCaret,
                                   bool injectedPrefix,
                                   std::string_view typedPrefix) {
    if (injectedPrefix && !typedPrefix.empty()) {
        size_t lastNl = rawBuf.rfind('\n');
        size_t lastLineStart = (lastNl == std::string_view::npos) ? 0 : (lastNl + 1);
        size_t lastLineLen = rawBuf.size() - lastLineStart;
        return static_cast<uint32_t>(lastLineLen + 1);
    }
    if (actionKind != 1 || columnAtCaret) {
        return col1;
    }

    // Locate 1-based line in rawBuf.
    // UV4 converts TUData::column to 1-based BYTE column (0x591230), while TUData::caretCol
    // is a VISUAL column (tabs expanded). Never compare caretCol against rawBuf byte length.
    size_t lineStart = 0;
    uint32_t curLine = 1;
    while (curLine < line1 && lineStart < rawBuf.size()) {
        size_t nl = rawBuf.find('\n', lineStart);
        if (nl == std::string_view::npos) return col1;
        lineStart = nl + 1;
        ++curLine;
    }
    if (curLine != line1) return col1;

    size_t lineEnd = rawBuf.find('\n', lineStart);
    if (lineEnd == std::string_view::npos) lineEnd = rawBuf.size();
    if (lineEnd > lineStart && rawBuf[lineEnd - 1] == '\r') --lineEnd;
    size_t lineLen = lineEnd - lineStart;
    size_t startOff = col1 > 0 ? static_cast<size_t>(col1 - 1) : 0;

    if (!typedPrefix.empty() && startOff + typedPrefix.size() <= lineLen &&
        std::memcmp(rawBuf.data() + lineStart + startOff, typedPrefix.data(), typedPrefix.size()) == 0) {
        return col1 + static_cast<uint32_t>(typedPrefix.size());
    }
    if (caretLine1 == line1 && caretCol1 > col1 && startOff < lineLen) {
        size_t endOff = startOff;
        while (endOff < lineLen) {
            unsigned char ch = static_cast<unsigned char>(rawBuf[lineStart + endOff]);
            if (!(std::isalnum(ch) || ch == '_')) break;
            ++endOff;
        }
        if (endOff > startOff) {
            return static_cast<uint32_t>(endOff + 1);
        }
    }
    return col1;
}

void ParseSignatureHelpResult(const JsonValue& lspResult,
                              std::string& outCalltip,
                              int32_t& outHlStart,
                              int32_t& outHlEnd) {
    outCalltip.clear();
    outHlStart = -1;
    outHlEnd = -1;
    if (!lspResult.IsObject()) return;

    const JsonValue* sigs = lspResult.Get("signatures");
    if (!sigs || !sigs->IsArray() || sigs->arrVal.empty()) return;

    int32_t activeSig = static_cast<int32_t>(lspResult.Get("activeSignature") ? lspResult.Get("activeSignature")->AsInt(0) : 0);
    int32_t activeParam = static_cast<int32_t>(lspResult.Get("activeParameter") ? lspResult.Get("activeParameter")->AsInt(0) : 0);
    if (activeSig < 0 || activeSig >= static_cast<int32_t>(sigs->arrVal.size())) activeSig = 0;

    for (size_t i = 0; i < sigs->arrVal.size(); ++i) {
        const auto& sig = sigs->arrVal[i];
        std::string label = sig.Get("label") ? sig.Get("label")->AsString() : "";
        if (label.empty()) continue;

        if (!outCalltip.empty()) outCalltip.push_back('\x01');
        size_t sigOffset = outCalltip.size();
        outCalltip.append(label);

        if (static_cast<int32_t>(i) == activeSig) {
            int32_t pIdx = activeParam;
            if (const JsonValue* sp = sig.Get("activeParameter")) {
                pIdx = static_cast<int32_t>(sp->AsInt(activeParam));
            }
            if (const JsonValue* params = sig.Get("parameters");
                params && params->IsArray() && pIdx >= 0 && pIdx < static_cast<int32_t>(params->arrVal.size())) {
                const auto& paramObj = params->arrVal[static_cast<size_t>(pIdx)];
                if (const JsonValue* pl = paramObj.Get("label")) {
                    if (pl->IsArray() && pl->arrVal.size() == 2) {
                        outHlStart = static_cast<int32_t>(sigOffset + static_cast<size_t>(pl->arrVal[0].AsInt(0)));
                        outHlEnd = static_cast<int32_t>(sigOffset + static_cast<size_t>(pl->arrVal[1].AsInt(0)));
                    } else if (pl->IsString() && !pl->AsString().empty()) {
                        size_t found = label.find(pl->AsString());
                        if (found != std::string::npos) {
                            outHlStart = static_cast<int32_t>(sigOffset + found);
                            outHlEnd = static_cast<int32_t>(sigOffset + found + pl->AsString().size());
                        }
                    }
                }
            }
        }
    }
}

} // namespace fk
