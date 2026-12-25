#include "snippet_expander.h"

#include "config.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace fk {

namespace {

// Standard Scintilla message constants (consistent across Scintilla 2.x - 5.x)
constexpr UINT SCI_GETCURRENTPOS        = 2008;
constexpr UINT SCI_GETSTYLEAT           = 2010;
constexpr UINT SCI_GETEOLMODE           = 2030;
constexpr UINT SCI_BEGINUNDOACTION      = 2078;
constexpr UINT SCI_ENDUNDOACTION        = 2079;
constexpr UINT SCI_AUTOCCANCEL          = 2101;
constexpr UINT SCI_AUTOCACTIVE          = 2102;
constexpr UINT SCI_GETTABWIDTH          = 2121;
constexpr UINT SCI_GETUSETABS           = 2125;
constexpr UINT SCI_GETREADONLY          = 2140;
constexpr UINT SCI_GETSELECTIONSTART    = 2143;
constexpr UINT SCI_GETSELECTIONEND      = 2145;
constexpr UINT SCI_GETLINE              = 2153;
constexpr UINT SCI_SETSEL               = 2160;
constexpr UINT SCI_LINEFROMPOSITION     = 2166;
constexpr UINT SCI_POSITIONFROMLINE     = 2167;
constexpr UINT SCI_SETTARGETSTART       = 2190;
constexpr UINT SCI_SETTARGETEND         = 2192;
constexpr UINT SCI_REPLACETARGET        = 2194;
constexpr UINT SCI_AUTOCGETCURRENTTEXT  = 2610;
constexpr UINT SCI_GETLEXER             = 4002;
constexpr UINT SCI_GETLEXERLANGUAGE     = 4012;

constexpr int SCLEX_CPP       = 3;
constexpr int SCLEX_CPPNOCASE = 35;

constexpr int SC_EOL_CRLF = 0;
constexpr int SC_EOL_CR   = 1;

bool IsIdentChar(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return std::isalnum(u) || u == '_';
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

bool IsScintillaWindow(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) return false;
    return _wcsicmp(cls, L"Scintilla") == 0;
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

std::string StripAutoCItemIcon(std::string_view raw) {
    // Strip trailing Scintilla icon suffix like "?0" / "?1" and whitespace
    size_t cut = raw.find_first_of("? \t\r\n(");
    if (cut != std::string_view::npos) raw = raw.substr(0, cut);
    return std::string(raw);
}

// Template mini-DSL:
//   '\n' -> eol + baseIndent
//   '\t' -> unitIndent
//   '|'  -> cursor position (first occurrence, not emitted)
bool RenderTemplate(std::string_view tmpl,
                    std::string_view baseIndent,
                    std::string_view unitIndent,
                    std::string_view eol,
                    ExpandedSnippet& out) {
    out.text.clear();
    out.caretOffset = 0;
    bool hasCaret = false;
    out.text.reserve(tmpl.size() + baseIndent.size() * 4 + 32);

    for (char c : tmpl) {
        if (c == '|') {
            if (!hasCaret) {
                out.caretOffset = out.text.size();
                hasCaret = true;
            }
        } else if (c == '\n') {
            out.text.append(eol);
            out.text.append(baseIndent);
        } else if (c == '\t') {
            out.text.append(unitIndent);
        } else {
            out.text.push_back(c);
        }
    }
    if (!hasCaret) out.caretOffset = out.text.size();
    return true;
}

} // namespace

bool ExpandCppSnippet(std::string_view keyword,
                      std::string_view baseIndent,
                      std::string_view unitIndent,
                      std::string_view eol,
                      ExpandedSnippet& out) {
    if (keyword == "if") {
        return RenderTemplate("if (|) {\n\t\n}", baseIndent, unitIndent, eol, out);
    }
    if (keyword == "ife") {
        return RenderTemplate("if (|) {\n\t\n} else {\n\t\n}", baseIndent, unitIndent, eol, out);
    }
    if (keyword == "else") {
        return RenderTemplate("else {\n\t|\n}", baseIndent, unitIndent, eol, out);
    }
    if (keyword == "elif") {
        return RenderTemplate("else if (|) {\n\t\n}", baseIndent, unitIndent, eol, out);
    }
    if (keyword == "while") {
        return RenderTemplate("while (|) {\n\t\n}", baseIndent, unitIndent, eol, out);
    }
    if (keyword == "for") {
        return RenderTemplate("for (|) {\n\t\n}", baseIndent, unitIndent, eol, out);
    }
    if (keyword == "fori") {
        return RenderTemplate("for (int i = 0; i < |; i++) {\n\t\n}", baseIndent, unitIndent, eol, out);
    }
    if (keyword == "do") {
        return RenderTemplate("do {\n\t|\n} while ();", baseIndent, unitIndent, eol, out);
    }
    if (keyword == "switch") {
        return RenderTemplate("switch (|) {\n\tcase :\n\t\tbreak;\n\tdefault:\n\t\tbreak;\n}", baseIndent, unitIndent, eol, out);
    }
    if (keyword == "struct") {
        return RenderTemplate("typedef struct {\n\t|\n} ;", baseIndent, unitIndent, eol, out);
    }
    if (keyword == "enum") {
        return RenderTemplate("typedef enum {\n\t|\n} ;", baseIndent, unitIndent, eol, out);
    }
    return false;
}

SnippetExpander& SnippetExpander::Instance() {
    static SnippetExpander inst;
    return inst;
}

void SnippetExpander::InstallOnCurrentThread() {
    if (hook_ != nullptr) return;
    if (!ConfigManager::Instance().Config().snippetsEnabled) return;

    // Only one DLL copy (UVAC.dll or UvClang.dll) should own the UI hook per UV4.exe process
    std::wstring mutexName = L"Local\\FastKeil_SnippetHook_" + std::to_wstring(GetCurrentProcessId());
    HANDLE hMu = CreateMutexW(nullptr, FALSE, mutexName.c_str());
    if (!hMu) return;

    DWORD waitRes = WaitForSingleObject(hMu, 0);
    if (waitRes != WAIT_OBJECT_0 && waitRes != WAIT_ABANDONED) {
        CloseHandle(hMu);
        return; // another DLL instance already owns the hook
    }

    DWORD tid = GetCurrentThreadId();
    HHOOK hk = SetWindowsHookExW(WH_GETMESSAGE, &SnippetExpander::GetMsgProc, nullptr, tid);
    if (!hk) {
        ReleaseMutex(hMu);
        CloseHandle(hMu);
        LogMsg(1, "SnippetExpander: SetWindowsHookExW failed (%lu)", static_cast<unsigned long>(GetLastError()));
        return;
    }

    ownedMutex_ = hMu;
    hook_ = hk;
    hookThreadId_ = tid;
    LogMsg(1, "SnippetExpander installed on UI thread %lu", static_cast<unsigned long>(tid));
}

void SnippetExpander::Uninstall() {
    if (hook_) {
        UnhookWindowsHookEx(hook_);
        hook_ = nullptr;
        hookThreadId_ = 0;
    }
    if (ownedMutex_) {
        ReleaseMutex(ownedMutex_);
        CloseHandle(ownedMutex_);
        ownedMutex_ = nullptr;
    }
}

void SnippetExpander::DetachOnExit() {
    if (hook_) {
        UnhookWindowsHookEx(hook_);
        hook_ = nullptr;
        hookThreadId_ = 0;
    }
    if (ownedMutex_) {
        CloseHandle(ownedMutex_);
        ownedMutex_ = nullptr;
    }
}

LRESULT CALLBACK SnippetExpander::GetMsgProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && wParam == PM_REMOVE && lParam != 0) {
        MSG* msg = reinterpret_cast<MSG*>(lParam);
        if (msg->message == WM_KEYDOWN && msg->wParam == VK_TAB) {
            bool isRepeat = (msg->lParam & (1 << 30)) != 0;
            bool modHeld = (GetKeyState(VK_CONTROL) < 0) ||
                           (GetKeyState(VK_MENU) < 0) ||
                           (GetKeyState(VK_SHIFT) < 0);
            if (!isRepeat && !modHeld && Instance().TryHandleTabOnScintilla(msg->hwnd)) {
                // Consume VK_TAB so TranslateMessage does not emit WM_CHAR('\t')
                msg->message = WM_NULL;
                msg->wParam = 0;
                msg->lParam = 0;
            }
        }
    }
    return CallNextHookEx(Instance().hook_, code, wParam, lParam);
}

bool SnippetExpander::TryHandleTabOnScintilla(HWND hwnd) {
    if (!IsScintillaWindow(hwnd)) return false;
    if (SendMessageA(hwnd, SCI_GETREADONLY, 0, 0) != 0) return false;
    if (!IsCppEditor(hwnd)) return false;

    LRESULT selStart = SendMessageA(hwnd, SCI_GETSELECTIONSTART, 0, 0);
    LRESULT selEnd = SendMessageA(hwnd, SCI_GETSELECTIONEND, 0, 0);
    if (selStart != selEnd) return false; // preserve normal block indentation

    LRESULT pos = SendMessageA(hwnd, SCI_GETCURRENTPOS, 0, 0);
    if (pos <= 0) return false;

    LRESULT line = SendMessageA(hwnd, SCI_LINEFROMPOSITION, static_cast<WPARAM>(pos), 0);
    LRESULT lineStart = SendMessageA(hwnd, SCI_POSITIONFROMLINE, static_cast<WPARAM>(line), 0);
    if (lineStart < 0 || pos < lineStart) return false;

    LRESULT lineLen = SendMessageA(hwnd, SCI_GETLINE, static_cast<WPARAM>(line), 0);
    if (lineLen <= 0 || lineLen > 8192) return false;

    std::string lineText(static_cast<size_t>(lineLen) + 1, '\0');
    LRESULT copied = SendMessageA(hwnd, SCI_GETLINE, static_cast<WPARAM>(line), reinterpret_cast<LPARAM>(lineText.data()));
    if (copied <= 0) return false;
    lineText.resize(static_cast<size_t>(copied));

    size_t col = static_cast<size_t>(pos - lineStart);
    if (col == 0 || col > lineText.size()) return false;

    // Require only whitespace/newlines after the caret on the current line
    for (size_t i = col; i < lineText.size(); ++i) {
        char c = lineText[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return false;
    }

    // Extract leading indentation of the current line
    size_t indentEnd = 0;
    while (indentEnd < lineText.size() && (lineText[indentEnd] == ' ' || lineText[indentEnd] == '\t')) {
        ++indentEnd;
    }
    // Never expand on preprocessor lines ("#if", "#else", etc.)
    if (indentEnd < lineText.size() && lineText[indentEnd] == '#') return false;

    // Extract identifier immediately before caret
    size_t wordStart = col;
    while (wordStart > 0 && IsIdentChar(lineText[wordStart - 1])) {
        --wordStart;
    }
    if (wordStart == col) return false;

    // Reject member access or preprocessor prefix before the word (e.g. "a.if", "p->for", "#if")
    if (wordStart > 0) {
        char prev = lineText[wordStart - 1];
        if (prev == '.' || prev == '>' || prev == '#' || prev == ':') return false;
    }

    // Reject comments, strings, preprocessor tokens using Scintilla's lexer style
    LRESULT style = SendMessageA(hwnd, SCI_GETSTYLEAT, static_cast<WPARAM>(lineStart + static_cast<LRESULT>(wordStart)), 0);
    if (IsForbiddenCppStyle(static_cast<int>(style))) return false;

    std::string typedWord = lineText.substr(wordStart, col - wordStart);
    std::string targetKeyword = typedWord;

    bool autoCActive = (SendMessageA(hwnd, SCI_AUTOCACTIVE, 0, 0) != 0);
    if (autoCActive) {
        // When completion popup is open, only expand if the currently highlighted item is a snippet
        LRESULT needLen = SendMessageA(hwnd, SCI_AUTOCGETCURRENTTEXT, 0, 0);
        if (needLen > 0 && needLen < 255) {
            char itemBuf[256]{};
            SendMessageA(hwnd, SCI_AUTOCGETCURRENTTEXT, 0, reinterpret_cast<LPARAM>(itemBuf));
            if (itemBuf[0] != '\0') {
                std::string selected = StripAutoCItemIcon(itemBuf);
                if (!selected.empty()) {
                    targetKeyword = selected;
                }
            }
        }
    }

    // Determine indentation unit & EOL from Scintilla settings
    bool useTabs = (SendMessageA(hwnd, SCI_GETUSETABS, 0, 0) != 0);
    LRESULT tabW = SendMessageA(hwnd, SCI_GETTABWIDTH, 0, 0);
    if (tabW <= 0 || tabW > 16) tabW = 4;
    std::string unitIndent = useTabs ? "\t" : std::string(static_cast<size_t>(tabW), ' ');

    LRESULT eolMode = SendMessageA(hwnd, SCI_GETEOLMODE, 0, 0);
    const char* eol = (eolMode == SC_EOL_CRLF) ? "\r\n" : (eolMode == SC_EOL_CR ? "\r" : "\n");

    std::string_view baseIndent(lineText.data(), indentEnd);
    ExpandedSnippet expanded;
    if (!ExpandCppSnippet(targetKeyword, baseIndent, unitIndent, eol, expanded)) {
        return false; // Not a snippet -> let Keil / Scintilla handle Tab normally
    }

    if (autoCActive) {
        SendMessageA(hwnd, SCI_AUTOCCANCEL, 0, 0);
    }

    LRESULT replaceStart = lineStart + static_cast<LRESULT>(wordStart);
    SendMessageA(hwnd, SCI_BEGINUNDOACTION, 0, 0);
    SendMessageA(hwnd, SCI_SETTARGETSTART, static_cast<WPARAM>(replaceStart), 0);
    SendMessageA(hwnd, SCI_SETTARGETEND, static_cast<WPARAM>(pos), 0);
    SendMessageA(hwnd, SCI_REPLACETARGET, static_cast<WPARAM>(expanded.text.size()),
                 reinterpret_cast<LPARAM>(expanded.text.c_str()));
    LRESULT newCaret = replaceStart + static_cast<LRESULT>(expanded.caretOffset);
    SendMessageA(hwnd, SCI_SETSEL, static_cast<WPARAM>(newCaret), static_cast<LPARAM>(newCaret));
    SendMessageA(hwnd, SCI_ENDUNDOACTION, 0, 0);

    LogMsg(2, "Expanded snippet '%s' (typed '%s')", targetKeyword.c_str(), typedWord.c_str());
    return true;
}

} // namespace fk
