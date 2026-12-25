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
constexpr UINT SCI_AUTOCGETCURRENTTEXT  = 2610;
constexpr UINT SCI_GETLEXER             = 4002;
constexpr UINT SCI_GETLEXERLANGUAGE     = 4012;

constexpr int SCLEX_CPP       = 3;
constexpr int SCLEX_CPPNOCASE = 35;

constexpr int SC_EOL_CRLF = 0;
constexpr int SC_EOL_CR   = 1;

constexpr UINT kRetriggerDebounceMs = 110;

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

bool IsScintillaHwnd(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) return false;
    return _wcsicmp(cls, L"Scintilla") == 0;
}

std::wstring ReadScintillaWindowTitle(HWND hwnd) {
    HWND cur = hwnd;
    for (int depth = 0; depth < 4 && cur != nullptr; ++depth) {
        cur = GetParent(cur);
        if (!cur) break;
        wchar_t buf[512]{};
        int len = GetWindowTextW(cur, buf, static_cast<int>(std::size(buf)));
        if (len > 0) {
            std::wstring title(buf, static_cast<size_t>(len));
            // Trim trailing spaces and dirty '*' marker
            while (!title.empty() && (title.back() == L' ' || title.back() == L'*' || title.back() == L'\t')) {
                title.pop_back();
            }
            if (!title.empty()) return title;
        }
    }
    return {};
}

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

std::string ReadTypedIdentifierFromFocusScintilla() {
    HWND hwnd = GetFocus();
    if (!IsScintillaHwnd(hwnd)) return {};

    LRESULT pos = SendMessageA(hwnd, SCI_GETCURRENTPOS, 0, 0);
    if (pos <= 0) return {};

    LRESULT line = SendMessageA(hwnd, SCI_LINEFROMPOSITION, static_cast<WPARAM>(pos), 0);
    LRESULT lineStart = SendMessageA(hwnd, SCI_POSITIONFROMLINE, static_cast<WPARAM>(line), 0);
    if (lineStart < 0 || pos <= lineStart) return {};

    LRESULT lineLen = SendMessageA(hwnd, SCI_GETLINE, static_cast<WPARAM>(line), 0);
    if (lineLen <= 0 || lineLen > 8192) return {};

    std::string lineText(static_cast<size_t>(lineLen) + 1, '\0');
    LRESULT copied = SendMessageA(hwnd, SCI_GETLINE, static_cast<WPARAM>(line),
                                  reinterpret_cast<LPARAM>(lineText.data()));
    if (copied <= 0) return {};
    lineText.resize(static_cast<size_t>(copied));

    size_t col = static_cast<size_t>(pos - lineStart);
    if (col == 0 || col > lineText.size()) return {};

    size_t wordStart = col;
    while (wordStart > 0 && IsIdentChar(lineText[wordStart - 1])) {
        --wordStart;
    }
    if (wordStart == col) return {};
    return lineText.substr(wordStart, col - wordStart);
}

SnippetExpander& SnippetExpander::Instance() {
    static SnippetExpander inst;
    return inst;
}

void SnippetExpander::SetDirectCompletionCallbacks(HasActiveTuCheck hasTuCheck, DirectCompletionHandler handler) {
    hasTuCheck_ = std::move(hasTuCheck);
    directHandler_ = std::move(handler);
}

void SnippetExpander::InstallOnCurrentThread() {
    if (hook_ != nullptr) return;
    const auto& cfg = ConfigManager::Instance().Config();
    if (!cfg.snippetsEnabled && !cfg.autoRetriggerCompletion) return;

    // Only one DLL copy (UVAC.dll or UvClang.dll) should expand Tab snippets.
    // Use CreateEventW + ERROR_ALREADY_EXISTS because both DLLs init on the same UI thread.
    if (cfg.snippetsEnabled) {
        std::wstring guardName = L"Local\\FastKeil_SnippetHook_" + std::to_wstring(GetCurrentProcessId());
        HANDLE hGuard = CreateEventW(nullptr, TRUE, FALSE, guardName.c_str());
        if (hGuard) {
            if (GetLastError() == ERROR_ALREADY_EXISTS) {
                CloseHandle(hGuard);
            } else {
                ownedSnippetGuard_ = hGuard;
            }
        }
    }

    showPopupMsg_ = RegisterWindowMessageW(L"FastKeil_ShowAutoC_v1");
    retriggerTimerId_ = cfg.isUvClang ? 0x464B0001u : 0x464B0002u;

    DWORD tid = GetCurrentThreadId();
    HHOOK hk = SetWindowsHookExW(WH_GETMESSAGE, &SnippetExpander::GetMsgProc, nullptr, tid);
    if (!hk) {
        if (ownedSnippetGuard_) {
            CloseHandle(ownedSnippetGuard_);
            ownedSnippetGuard_ = nullptr;
        }
        LogMsg(1, "SnippetExpander: SetWindowsHookExW failed (%lu)", static_cast<unsigned long>(GetLastError()));
        return;
    }

    hook_ = hk;
    hookThreadId_ = tid;
    LogMsg(1, "UI hook installed on thread %lu (snippets=%d retrigger=%d)",
           static_cast<unsigned long>(tid),
           ownedSnippetGuard_ != nullptr ? 1 : 0,
           cfg.autoRetriggerCompletion ? 1 : 0);
}

void SnippetExpander::Uninstall() {
    CancelRetriggerTimer();
    if (hook_) {
        UnhookWindowsHookEx(hook_);
        hook_ = nullptr;
        hookThreadId_ = 0;
    }
    if (ownedSnippetGuard_) {
        CloseHandle(ownedSnippetGuard_);
        ownedSnippetGuard_ = nullptr;
    }
}

void SnippetExpander::DetachOnExit() {
    if (hook_) {
        UnhookWindowsHookEx(hook_);
        hook_ = nullptr;
        hookThreadId_ = 0;
    }
    if (ownedSnippetGuard_) {
        CloseHandle(ownedSnippetGuard_);
        ownedSnippetGuard_ = nullptr;
    }
}

void SnippetExpander::PostDirectPopup(HWND hwnd, LRESULT expectedPos, size_t wordLen, std::string list) {
    if (!hwnd || list.empty() || showPopupMsg_ == 0) return;
    {
        std::lock_guard<std::mutex> lk(popupMu_);
        pendingPopup_.hwnd = hwnd;
        pendingPopup_.expectedPos = expectedPos;
        pendingPopup_.wordLen = wordLen;
        pendingPopup_.list = std::move(list);
    }
    PostMessageA(hwnd, showPopupMsg_, 0, 0);
}

void SnippetExpander::ArmRetriggerTimer(HWND hwnd, bool fromDelete) {
    if (!ConfigManager::Instance().Config().autoRetriggerCompletion) return;
    if (!hasTuCheck_ || !directHandler_ || !hasTuCheck_()) return;
    if (!IsScintillaHwnd(hwnd)) return;

    if (pendingTimerHwnd_ && pendingTimerHwnd_ != hwnd) {
        KillTimer(pendingTimerHwnd_, retriggerTimerId_);
    }
    pendingTimerHwnd_ = hwnd;
    pendingTimerFromDelete_ = fromDelete;
    SetTimer(hwnd, retriggerTimerId_, kRetriggerDebounceMs, &SnippetExpander::RetriggerTimerProc);
}

void SnippetExpander::CancelRetriggerTimer() {
    if (pendingTimerHwnd_) {
        KillTimer(pendingTimerHwnd_, retriggerTimerId_);
        pendingTimerHwnd_ = nullptr;
        pendingTimerFromDelete_ = false;
    }
}

VOID CALLBACK SnippetExpander::RetriggerTimerProc(HWND hwnd, UINT, UINT_PTR, DWORD) {
    Instance().OnRetriggerTimer(hwnd);
}

void SnippetExpander::OnRetriggerTimer(HWND hwnd) {
    bool fromDelete = pendingTimerFromDelete_;
    CancelRetriggerTimer();

    if (!directHandler_ || !hasTuCheck_ || !hasTuCheck_()) return;
    if (GetFocus() != hwnd) return;
    if (!IsScintillaHwnd(hwnd)) return;
    if (SendMessageA(hwnd, SCI_GETREADONLY, 0, 0) != 0) return;
    if (!IsCppEditor(hwnd)) return;

    LRESULT selStart = SendMessageA(hwnd, SCI_GETSELECTIONSTART, 0, 0);
    LRESULT selEnd = SendMessageA(hwnd, SCI_GETSELECTIONEND, 0, 0);
    if (selStart != selEnd) return;

    bool autoCActive = (SendMessageA(hwnd, SCI_AUTOCACTIVE, 0, 0) != 0);
    // When typing forward, if Keil's own popup is already open, do not interfere.
    // When backspacing/deleting, refresh even if a narrower popup stayed open!
    if (autoCActive && !fromDelete) return;

    LRESULT pos = SendMessageA(hwnd, SCI_GETCURRENTPOS, 0, 0);
    if (pos <= 0) return;

    LRESULT line0 = SendMessageA(hwnd, SCI_LINEFROMPOSITION, static_cast<WPARAM>(pos), 0);
    LRESULT lineStart = SendMessageA(hwnd, SCI_POSITIONFROMLINE, static_cast<WPARAM>(line0), 0);
    if (lineStart < 0 || pos <= lineStart) return;

    LRESULT lineLen = SendMessageA(hwnd, SCI_GETLINE, static_cast<WPARAM>(line0), 0);
    if (lineLen <= 0 || lineLen > 8192) return;

    std::string lineText(static_cast<size_t>(lineLen) + 1, '\0');
    LRESULT copied = SendMessageA(hwnd, SCI_GETLINE, static_cast<WPARAM>(line0),
                                  reinterpret_cast<LPARAM>(lineText.data()));
    if (copied <= 0) return;
    lineText.resize(static_cast<size_t>(copied));

    size_t col = static_cast<size_t>(pos - lineStart);
    if (col == 0 || col > lineText.size()) return;

    // Only trigger when caret is at the end of an identifier (not inside the middle of a word)
    if (col < lineText.size() && IsIdentChar(lineText[col])) return;

    // Skip preprocessor lines
    size_t indentEnd = 0;
    while (indentEnd < lineText.size() && (lineText[indentEnd] == ' ' || lineText[indentEnd] == '\t')) {
        ++indentEnd;
    }
    if (indentEnd < lineText.size() && lineText[indentEnd] == '#') return;

    size_t wordStart = col;
    while (wordStart > 0 && IsIdentChar(lineText[wordStart - 1])) {
        --wordStart;
    }
    size_t wordLen = col - wordStart;
    // Match Keil's 3-character minimum threshold so we never spam on 1-2 char edits
    if (wordLen < 3) return;

    std::string typedPrefix = lineText.substr(wordStart, wordLen);
    if (std::isdigit(static_cast<unsigned char>(typedPrefix[0]))) return;

    if (wordStart > 0 && lineText[wordStart - 1] == '#') return;

    LRESULT style = SendMessageA(hwnd, SCI_GETSTYLEAT,
                                 static_cast<WPARAM>(lineStart + static_cast<LRESULT>(wordStart)), 0);
    if (IsForbiddenCppStyle(static_cast<int>(style))) return;

    LRESULT docLen = SendMessageA(hwnd, SCI_GETTEXTLENGTH, 0, 0);
    if (docLen <= 0 || docLen > 4 * 1024 * 1024) return;

    std::string fullBuf(static_cast<size_t>(docLen) + 1, '\0');
    SendMessageA(hwnd, SCI_GETTEXT, static_cast<WPARAM>(docLen + 1),
                 reinterpret_cast<LPARAM>(fullBuf.data()));
    fullBuf.resize(static_cast<size_t>(docLen));

    LRESULT sep = SendMessageA(hwnd, SCI_AUTOCGETSEPARATOR, 0, 0);

    DirectCompletionRequest req;
    req.hwnd = hwnd;
    req.caretPos = pos;
    req.line1 = static_cast<uint32_t>(line0 + 1);
    req.col1 = static_cast<uint32_t>(col + 1);
    req.listSeparator = (sep > 0 && sep < 128) ? static_cast<char>(sep) : ' ';
    req.typedPrefix = std::move(typedPrefix);
    req.rawBuffer = std::move(fullBuf);

    directHandler_(std::move(req));
}

void SnippetExpander::HandleShowDirectPopup(HWND hwnd) {
    PendingPopup popup;
    {
        std::lock_guard<std::mutex> lk(popupMu_);
        if (pendingPopup_.hwnd != hwnd || pendingPopup_.list.empty()) return;
        popup = std::move(pendingPopup_);
        pendingPopup_ = {};
    }

    if (GetFocus() != popup.hwnd) return;
    if (!IsScintillaHwnd(popup.hwnd)) return;
    if (SendMessageA(popup.hwnd, SCI_GETCURRENTPOS, 0, 0) != popup.expectedPos) return;

    SendMessageA(popup.hwnd, SCI_AUTOCSHOW, static_cast<WPARAM>(popup.wordLen),
                 reinterpret_cast<LPARAM>(popup.list.c_str()));
}

LRESULT CALLBACK SnippetExpander::GetMsgProc(int code, WPARAM wParam, LPARAM lParam) {
    auto& self = Instance();
    if (code == HC_ACTION && wParam == PM_REMOVE && lParam != 0) {
        MSG* msg = reinterpret_cast<MSG*>(lParam);

        // 1. Handle async direct popup posted by our own completion worker
        if (self.showPopupMsg_ != 0 && msg->message == self.showPopupMsg_) {
            bool mine = false;
            {
                std::lock_guard<std::mutex> lk(self.popupMu_);
                mine = (self.pendingPopup_.hwnd == msg->hwnd && !self.pendingPopup_.list.empty());
            }
            if (mine) {
                self.HandleShowDirectPopup(msg->hwnd);
                msg->message = WM_NULL;
                msg->wParam = 0;
                msg->lParam = 0;
            }
        }
        // 2. Keydown events
        else if (msg->message == WM_KEYDOWN) {
            bool modHeld = (GetKeyState(VK_CONTROL) < 0) || (GetKeyState(VK_MENU) < 0);
            bool shiftHeld = (GetKeyState(VK_SHIFT) < 0);
            if (msg->wParam == VK_TAB) {
                self.CancelRetriggerTimer();
                bool isRepeat = (msg->lParam & (1 << 30)) != 0;
                if (self.ownedSnippetGuard_ && !isRepeat && !modHeld && !shiftHeld &&
                    self.TryHandleTabOnScintilla(msg->hwnd)) {
                    msg->message = WM_NULL;
                    msg->wParam = 0;
                    msg->lParam = 0;
                }
            } else if ((msg->wParam == VK_BACK || msg->wParam == VK_DELETE) && !modHeld) {
                self.ArmRetriggerTimer(msg->hwnd, true);
            } else if (msg->wParam == VK_ESCAPE || msg->wParam == VK_RETURN ||
                       msg->wParam == VK_LEFT || msg->wParam == VK_RIGHT ||
                       msg->wParam == VK_UP || msg->wParam == VK_DOWN) {
                self.CancelRetriggerTimer();
            }
        }
        // 3. Typing identifier characters (handles >3 char words Keil skips due to wordLen == 3 check)
        else if (msg->message == WM_CHAR) {
            bool modHeld = (GetKeyState(VK_CONTROL) < 0) || (GetKeyState(VK_MENU) < 0);
            if (!modHeld && msg->wParam < 128 && IsIdentChar(static_cast<char>(msg->wParam))) {
                self.ArmRetriggerTimer(msg->hwnd, false);
            } else {
                self.CancelRetriggerTimer();
            }
        }
        // 4. Mouse click cancels pending retrigger
        else if (msg->message == WM_LBUTTONDOWN || msg->message == WM_RBUTTONDOWN) {
            self.CancelRetriggerTimer();
        }
    }
    return CallNextHookEx(self.hook_, code, wParam, lParam);
}

bool SnippetExpander::TryHandleTabOnScintilla(HWND hwnd) {
    if (!IsScintillaHwnd(hwnd)) return false;
    if (SendMessageA(hwnd, SCI_GETREADONLY, 0, 0) != 0) return false;
    if (!IsCppEditor(hwnd)) return false;

    LRESULT selStart = SendMessageA(hwnd, SCI_GETSELECTIONSTART, 0, 0);
    LRESULT selEnd = SendMessageA(hwnd, SCI_GETSELECTIONEND, 0, 0);
    if (selStart != selEnd) return false;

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

    for (size_t i = col; i < lineText.size(); ++i) {
        char c = lineText[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return false;
    }

    size_t indentEnd = 0;
    while (indentEnd < lineText.size() && (lineText[indentEnd] == ' ' || lineText[indentEnd] == '\t')) {
        ++indentEnd;
    }
    if (indentEnd < lineText.size() && lineText[indentEnd] == '#') return false;

    size_t wordStart = col;
    while (wordStart > 0 && IsIdentChar(lineText[wordStart - 1])) {
        --wordStart;
    }
    if (wordStart == col) return false;

    if (wordStart > 0) {
        char prev = lineText[wordStart - 1];
        if (prev == '.' || prev == '>' || prev == '#' || prev == ':') return false;
    }

    LRESULT style = SendMessageA(hwnd, SCI_GETSTYLEAT, static_cast<WPARAM>(lineStart + static_cast<LRESULT>(wordStart)), 0);
    if (IsForbiddenCppStyle(static_cast<int>(style))) return false;

    std::string typedWord = lineText.substr(wordStart, col - wordStart);
    std::string targetKeyword = typedWord;

    bool autoCActive = (SendMessageA(hwnd, SCI_AUTOCACTIVE, 0, 0) != 0);
    if (autoCActive) {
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

    bool useTabs = (SendMessageA(hwnd, SCI_GETUSETABS, 0, 0) != 0);
    LRESULT tabW = SendMessageA(hwnd, SCI_GETTABWIDTH, 0, 0);
    if (tabW <= 0 || tabW > 16) tabW = 4;
    std::string unitIndent = useTabs ? "\t" : std::string(static_cast<size_t>(tabW), ' ');

    LRESULT eolMode = SendMessageA(hwnd, SCI_GETEOLMODE, 0, 0);
    const char* eol = (eolMode == SC_EOL_CRLF) ? "\r\n" : (eolMode == SC_EOL_CR ? "\r" : "\n");

    std::string_view baseIndent(lineText.data(), indentEnd);
    ExpandedSnippet expanded;
    if (!ExpandCppSnippet(targetKeyword, baseIndent, unitIndent, eol, expanded)) {
        return false;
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
