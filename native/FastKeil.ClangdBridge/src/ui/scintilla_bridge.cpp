#include "scintilla_bridge.h"
#include "encoding.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace fk::sci {

namespace {

// Standard Scintilla message constants (consistent across Scintilla 2.x - 5.x)
constexpr UINT SCI_GETCURRENTPOS        = 2008;
constexpr UINT SCI_GETSTYLEAT           = 2010;
constexpr UINT SCI_GETEOLMODE           = 2030;
constexpr UINT SCI_BEGINUNDOACTION      = 2078;
constexpr UINT SCI_ENDUNDOACTION        = 2079;
constexpr UINT SCI_AUTOCSHOW            = 2100;
constexpr UINT SCI_AUTOCCANCEL          = 2101;
constexpr UINT SCI_AUTOCACTIVE          = 2102;
constexpr UINT SCI_AUTOCGETSEPARATOR    = 2107;
constexpr UINT SCI_GETTABWIDTH          = 2121;
constexpr UINT SCI_GETUSETABS           = 2125;
constexpr UINT SCI_GETREADONLY          = 2140;
constexpr UINT SCI_GETSELECTIONSTART    = 2143;
constexpr UINT SCI_GETSELECTIONEND      = 2145;
constexpr UINT SCI_GETLINE              = 2153;
constexpr UINT SCI_SETSEL               = 2160;
constexpr UINT SCI_LINEFROMPOSITION     = 2166;
constexpr UINT SCI_POSITIONFROMLINE     = 2167;
constexpr UINT SCI_GETTEXT              = 2182;
constexpr UINT SCI_GETTEXTLENGTH        = 2183;
constexpr UINT SCI_SETTARGETSTART       = 2190;
constexpr UINT SCI_SETTARGETEND         = 2192;
constexpr UINT SCI_REPLACETARGET        = 2194;
constexpr UINT SCI_GETDOCPOINTER        = 2357;
constexpr UINT SCI_AUTOCGETCURRENTTEXT  = 2610;
constexpr UINT SCI_GETLEXER             = 4002;
constexpr UINT SCI_GETLEXERLANGUAGE     = 4012;

constexpr int SCLEX_CPP       = 3;
constexpr int SCLEX_CPPNOCASE = 35;

constexpr int SC_EOL_CRLF = 0;
constexpr int SC_EOL_CR   = 1;

} // namespace

bool IsIdentChar(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return std::isalnum(u) || u == '_';
}

bool IsScintillaHwnd(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) return false;
    return _wcsicmp(cls, L"Scintilla") == 0;
}

bool IsReadOnly(HWND hwnd) {
    return SendMessageA(hwnd, SCI_GETREADONLY, 0, 0) != 0;
}

bool IsCppEditor(HWND hwnd) {
    LRESULT lex = SendMessageA(hwnd, SCI_GETLEXER, 0, 0);
    if (lex == SCLEX_CPP || lex == SCLEX_CPPNOCASE) return true;

    char lang[64]{};
    LRESULT len = SendMessageA(hwnd, SCI_GETLEXERLANGUAGE, 0, reinterpret_cast<LPARAM>(lang));
    if (len > 0) {
        lang[std::min<size_t>(static_cast<size_t>(len), sizeof(lang) - 1)] = '\0';
        if (_stricmp(lang, "cpp") == 0 || _stricmp(lang, "cppnocase") == 0 || _stricmp(lang, "c") == 0) {
            return true;
        }
    }
    return false;
}

bool IsForbiddenCppStyle(int rawStyle) {
    int s = rawStyle & 0x3F; // strip Scintilla inactive-code bit (0x40)
    switch (s) {
        case 1:  // SCE_C_COMMENT
        case 2:  // SCE_C_COMMENTLINE
        case 3:  // SCE_C_COMMENTDOC
        case 6:  // SCE_C_STRING
        case 7:  // SCE_C_CHARACTER
        case 9:  // SCE_C_PREPROCESSOR
        case 12: // SCE_C_STRINGEOL
        case 15: // SCE_C_COMMENTLINEDOC
        case 17: // SCE_C_COMMENTDOCKEYWORD
        case 18: // SCE_C_COMMENTDOCKEYWORDERROR
        case 20: // SCE_C_STRINGRAW
        case 22: // SCE_C_PREPROCESSORCOMMENT
        case 23: // SCE_C_PREPROCESSORCOMMENTDOC
            return true;
        default:
            return false;
    }
}

bool HasSelection(HWND hwnd) {
    return SendMessageA(hwnd, SCI_GETSELECTIONSTART, 0, 0) !=
           SendMessageA(hwnd, SCI_GETSELECTIONEND, 0, 0);
}

LRESULT GetCurrentPos(HWND hwnd) {
    return SendMessageA(hwnd, SCI_GETCURRENTPOS, 0, 0);
}

LRESULT GetDocumentPointer(HWND hwnd) {
    return SendMessageA(hwnd, SCI_GETDOCPOINTER, 0, 0);
}

LRESULT GetLineFromPos(HWND hwnd, LRESULT pos) {
    return SendMessageA(hwnd, SCI_LINEFROMPOSITION, static_cast<WPARAM>(pos), 0);
}

LRESULT GetPosFromLine(HWND hwnd, LRESULT line0) {
    return SendMessageA(hwnd, SCI_POSITIONFROMLINE, static_cast<WPARAM>(line0), 0);
}

int GetStyleAt(HWND hwnd, LRESULT pos) {
    return static_cast<int>(SendMessageA(hwnd, SCI_GETSTYLEAT, static_cast<WPARAM>(pos), 0));
}

bool ReadLine(HWND hwnd, LRESULT line0, std::string& out) {
    LRESULT lineLen = SendMessageA(hwnd, SCI_GETLINE, static_cast<WPARAM>(line0), 0);
    if (lineLen <= 0 || lineLen > 8192) return false;
    out.assign(static_cast<size_t>(lineLen) + 1, '\0');
    LRESULT copied = SendMessageA(hwnd, SCI_GETLINE, static_cast<WPARAM>(line0),
                                  reinterpret_cast<LPARAM>(out.data()));
    if (copied <= 0) {
        out.clear();
        return false;
    }
    out.resize(static_cast<size_t>(copied));
    return true;
}

bool ReadDocument(HWND hwnd, std::string& out, size_t maxBytes) {
    LRESULT docLen = SendMessageA(hwnd, SCI_GETTEXTLENGTH, 0, 0);
    if (docLen < 0 || static_cast<size_t>(docLen) > maxBytes) return false;
    out.assign(static_cast<size_t>(docLen) + 1, '\0');
    if (docLen > 0) {
        SendMessageA(hwnd, SCI_GETTEXT, static_cast<WPARAM>(docLen + 1),
                     reinterpret_cast<LPARAM>(out.data()));
    }
    out.resize(static_cast<size_t>(docLen));
    return true;
}

std::string ReadTypedIdentifierAtCaret(HWND hwnd) {
    if (!IsScintillaHwnd(hwnd)) return {};
    LRESULT pos = GetCurrentPos(hwnd);
    if (pos <= 0) return {};
    LRESULT line0 = GetLineFromPos(hwnd, pos);
    LRESULT lineStart = GetPosFromLine(hwnd, line0);
    if (lineStart < 0 || pos <= lineStart) return {};

    std::string lineText;
    if (!ReadLine(hwnd, line0, lineText)) return {};

    size_t col = static_cast<size_t>(pos - lineStart);
    if (col == 0 || col > lineText.size()) return {};

    size_t wordStart = col;
    while (wordStart > 0 && IsIdentChar(lineText[wordStart - 1])) {
        --wordStart;
    }
    if (wordStart == col) return {};
    return lineText.substr(wordStart, col - wordStart);
}

std::string ReadTypedIdentifierFromFocus() {
    return ReadTypedIdentifierAtCaret(GetFocus());
}

std::wstring ReadWindowTitle(HWND hwnd) {
    HWND cur = hwnd;
    for (int depth = 0; depth < 4 && cur != nullptr; ++depth) {
        cur = GetParent(cur);
        if (!cur) break;
        wchar_t buf[512]{};
        int len = GetWindowTextW(cur, buf, static_cast<int>(std::size(buf)));
        if (len > 0) {
            std::wstring title(buf, static_cast<size_t>(len));
            while (!title.empty() && (title.back() == L' ' || title.back() == L'*' || title.back() == L'\t')) {
                title.pop_back();
            }
            if (!title.empty()) return title;
        }
    }
    return {};
}

std::wstring ResolveEditorKey(const std::wstring& title, const std::wstring& boundKey,
                              const std::vector<std::wstring>& keys) {
    auto known = [&](const auto& path) { return std::find(keys.begin(), keys.end(), path) != keys.end(); };
    if (title.empty()) return known(boundKey) ? boundKey : L"";
    if (title.find_first_of(L"\\/") != std::wstring::npos) {
        auto path = CanonicalKeyWide(title);
        return known(path) ? path : L"";
    }
    auto matches = [&](const auto& key) {
        auto start = key.find_last_of(L"\\/") + 1;
        return _wcsicmp(key.c_str() + start, title.c_str()) == 0;
    };
    if (known(boundKey) && matches(boundKey)) return boundKey;
    std::wstring match;
    for (const auto& key : keys) {
        if (!matches(key)) continue;
        if (!match.empty() && match != key) return {};
        match = key;
    }
    return match;
}

bool IsAutoCActive(HWND hwnd) {
    return SendMessageA(hwnd, SCI_AUTOCACTIVE, 0, 0) != 0;
}

void CancelAutoC(HWND hwnd) {
    SendMessageA(hwnd, SCI_AUTOCCANCEL, 0, 0);
}

std::string GetAutoCSelectedWord(HWND hwnd) {
    LRESULT needLen = SendMessageA(hwnd, SCI_AUTOCGETCURRENTTEXT, 0, 0);
    if (needLen <= 0 || needLen >= 255) return {};
    char itemBuf[256]{};
    SendMessageA(hwnd, SCI_AUTOCGETCURRENTTEXT, 0, reinterpret_cast<LPARAM>(itemBuf));
    if (itemBuf[0] == '\0') return {};
    std::string_view raw(itemBuf);
    size_t cut = raw.find_first_of("? \t\r\n(");
    if (cut != std::string_view::npos) raw = raw.substr(0, cut);
    return std::string(raw);
}

char GetAutoCSeparator(HWND hwnd) {
    LRESULT sep = SendMessageA(hwnd, SCI_AUTOCGETSEPARATOR, 0, 0);
    return (sep > 0 && sep < 128) ? static_cast<char>(sep) : ' ';
}

void ShowAutoC(HWND hwnd, size_t lenEntered, const std::string& list) {
    SendMessageA(hwnd, SCI_AUTOCSHOW, static_cast<WPARAM>(lenEntered),
                 reinterpret_cast<LPARAM>(list.c_str()));
}

std::string GetIndentUnit(HWND hwnd) {
    bool useTabs = (SendMessageA(hwnd, SCI_GETUSETABS, 0, 0) != 0);
    if (useTabs) return "\t";
    LRESULT tabW = SendMessageA(hwnd, SCI_GETTABWIDTH, 0, 0);
    if (tabW <= 0 || tabW > 16) tabW = 4;
    return std::string(static_cast<size_t>(tabW), ' ');
}

const char* GetEolString(HWND hwnd) {
    LRESULT eolMode = SendMessageA(hwnd, SCI_GETEOLMODE, 0, 0);
    if (eolMode == SC_EOL_CRLF) return "\r\n";
    if (eolMode == SC_EOL_CR) return "\r";
    return "\n";
}

void ReplaceRangeAndSetCaret(HWND hwnd, LRESULT start, LRESULT end,
                             const std::string& text, size_t caretOffset) {
    SendMessageA(hwnd, SCI_BEGINUNDOACTION, 0, 0);
    SendMessageA(hwnd, SCI_SETTARGETSTART, static_cast<WPARAM>(start), 0);
    SendMessageA(hwnd, SCI_SETTARGETEND, static_cast<WPARAM>(end), 0);
    SendMessageA(hwnd, SCI_REPLACETARGET, static_cast<WPARAM>(text.size()),
                 reinterpret_cast<LPARAM>(text.c_str()));
    LRESULT newCaret = start + static_cast<LRESULT>(caretOffset);
    SendMessageA(hwnd, SCI_SETSEL, static_cast<WPARAM>(newCaret), static_cast<LPARAM>(newCaret));
    SendMessageA(hwnd, SCI_ENDUNDOACTION, 0, 0);
}

} // namespace fk::sci
