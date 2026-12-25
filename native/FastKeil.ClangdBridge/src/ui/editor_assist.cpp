#include "editor_assist.h"

#include "config.h"
#include "scintilla_bridge.h"

#include <cctype>

namespace fk {

namespace {

constexpr UINT kRetriggerDebounceMs = 110;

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

std::string UnescapeTemplate(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            char next = raw[++i];
            if (next == 'n') out.push_back('\n');
            else if (next == 't') out.push_back('\t');
            else if (next == '\\') out.push_back('\\');
            else {
                out.push_back('\\');
                out.push_back(next);
            }
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

std::string_view TrimWs(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

} // namespace

std::map<std::string, std::string> ParseCustomSnippetsIni(std::string_view iniContent) {
    std::map<std::string, std::string> result;
    size_t pos = 0;
    while (pos < iniContent.size()) {
        size_t nl = iniContent.find('\n', pos);
        if (nl == std::string_view::npos) nl = iniContent.size();
        std::string_view line = TrimWs(iniContent.substr(pos, nl - pos));
        pos = nl + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
        size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        std::string_view key = TrimWs(line.substr(0, eq));
        std::string_view val = line.substr(eq + 1);
        while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
        if (key.empty() || val.empty()) continue;
        result[std::string(key)] = UnescapeTemplate(val);
    }
    return result;
}

bool ExpandCppSnippet(std::string_view keyword,
                      std::string_view baseIndent,
                      std::string_view unitIndent,
                      std::string_view eol,
                      ExpandedSnippet& out,
                      const std::map<std::string, std::string>* customTemplates) {
    if (customTemplates) {
        auto it = customTemplates->find(std::string(keyword));
        if (it != customTemplates->end()) {
            return RenderTemplate(it->second, baseIndent, unitIndent, eol, out);
        }
    }
    if (keyword == "if")     return RenderTemplate("if (|) {\n\t\n}", baseIndent, unitIndent, eol, out);
    if (keyword == "ife")    return RenderTemplate("if (|) {\n\t\n} else {\n\t\n}", baseIndent, unitIndent, eol, out);
    if (keyword == "else")   return RenderTemplate("else {\n\t|\n}", baseIndent, unitIndent, eol, out);
    if (keyword == "elif")   return RenderTemplate("else if (|) {\n\t\n}", baseIndent, unitIndent, eol, out);
    if (keyword == "while")  return RenderTemplate("while (|) {\n\t\n}", baseIndent, unitIndent, eol, out);
    if (keyword == "for")    return RenderTemplate("for (|) {\n\t\n}", baseIndent, unitIndent, eol, out);
    if (keyword == "fori")   return RenderTemplate("for (int i = 0; i < |; i++) {\n\t\n}", baseIndent, unitIndent, eol, out);
    if (keyword == "do")     return RenderTemplate("do {\n\t|\n} while ();", baseIndent, unitIndent, eol, out);
    if (keyword == "switch") return RenderTemplate("switch (|) {\n\tcase :\n\t\tbreak;\n\tdefault:\n\t\tbreak;\n}", baseIndent, unitIndent, eol, out);
    if (keyword == "struct") return RenderTemplate("typedef struct {\n\t|\n} ;", baseIndent, unitIndent, eol, out);
    if (keyword == "enum")   return RenderTemplate("typedef enum {\n\t|\n} ;", baseIndent, unitIndent, eol, out);
    return false;
}

EditorAssist& EditorAssist::Instance() {
    static EditorAssist inst;
    return inst;
}

void EditorAssist::SetDirectCompletionCallbacks(HasActiveTuCheck hasTuCheck, DirectCompletionHandler handler) {
    hasTuCheck_ = std::move(hasTuCheck);
    directHandler_ = std::move(handler);
}

void EditorAssist::LoadCustomSnippets() {
    customSnippets_.clear();
    const auto& dataDir = ConfigManager::Instance().Config().dataDir;
    if (dataDir.empty()) return;
    std::wstring path = dataDir + L"\\snippets.ini";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 1024 * 1024) {
        std::string content(static_cast<size_t>(sz.QuadPart), '\0');
        DWORD rd = 0;
        if (ReadFile(h, content.data(), static_cast<DWORD>(content.size()), &rd, nullptr)) {
            content.resize(rd);
            customSnippets_ = ParseCustomSnippetsIni(content);
            LogMsg(1, "Loaded %zu custom snippet(s) from snippets.ini", customSnippets_.size());
        }
    }
    CloseHandle(h);
}

void EditorAssist::InstallOnCurrentThread() {
    if (hook_ != nullptr) return;
    const auto& cfg = ConfigManager::Instance().Config();
    if (!cfg.snippetsEnabled && !cfg.autoRetriggerCompletion) return;

    if (cfg.snippetsEnabled) {
        std::wstring guardName = L"Local\\FastKeil_SnippetHook_" + std::to_wstring(GetCurrentProcessId());
        HANDLE hGuard = CreateEventW(nullptr, TRUE, FALSE, guardName.c_str());
        if (hGuard) {
            if (GetLastError() == ERROR_ALREADY_EXISTS) {
                CloseHandle(hGuard);
            } else {
                ownedSnippetGuard_ = hGuard;
                LoadCustomSnippets();
            }
        }
    }

    showPopupMsg_ = RegisterWindowMessageW(L"FastKeil_ShowAutoC_v1");
    retriggerTimerId_ = cfg.isUvClang ? 0x464B0001u : 0x464B0002u;

    DWORD tid = GetCurrentThreadId();
    HHOOK hk = SetWindowsHookExW(WH_GETMESSAGE, &EditorAssist::GetMsgProc, nullptr, tid);
    if (!hk) {
        if (ownedSnippetGuard_) {
            CloseHandle(ownedSnippetGuard_);
            ownedSnippetGuard_ = nullptr;
        }
        LogMsg(1, "EditorAssist: SetWindowsHookExW failed (%lu)", static_cast<unsigned long>(GetLastError()));
        return;
    }

    hook_ = hk;
    hookThreadId_ = tid;
    LogMsg(1, "UI hook installed on thread %lu (snippets=%d retrigger=%d)",
           static_cast<unsigned long>(tid),
           ownedSnippetGuard_ != nullptr ? 1 : 0,
           cfg.autoRetriggerCompletion ? 1 : 0);
}

void EditorAssist::Uninstall() {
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

void EditorAssist::DetachOnExit() {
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

void EditorAssist::PostDirectPopup(HWND hwnd, LRESULT expectedPos, size_t wordLen, std::string list) {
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

void EditorAssist::ArmRetriggerTimer(HWND hwnd, bool fromDelete) {
    if (!ConfigManager::Instance().Config().autoRetriggerCompletion) return;
    if (!hasTuCheck_ || !directHandler_ || !hasTuCheck_()) return;
    if (!sci::IsScintillaHwnd(hwnd)) return;

    if (pendingTimerHwnd_ && pendingTimerHwnd_ != hwnd) {
        KillTimer(pendingTimerHwnd_, retriggerTimerId_);
    }
    pendingTimerHwnd_ = hwnd;
    pendingTimerFromDelete_ = fromDelete;
    SetTimer(hwnd, retriggerTimerId_, kRetriggerDebounceMs, &EditorAssist::RetriggerTimerProc);
}

void EditorAssist::CancelRetriggerTimer() {
    if (pendingTimerHwnd_) {
        KillTimer(pendingTimerHwnd_, retriggerTimerId_);
        pendingTimerHwnd_ = nullptr;
        pendingTimerFromDelete_ = false;
    }
}

VOID CALLBACK EditorAssist::RetriggerTimerProc(HWND hwnd, UINT, UINT_PTR, DWORD) {
    Instance().OnRetriggerTimer(hwnd);
}

void EditorAssist::OnRetriggerTimer(HWND hwnd) {
    bool fromDelete = pendingTimerFromDelete_;
    CancelRetriggerTimer();

    if (!directHandler_ || !hasTuCheck_ || !hasTuCheck_()) return;
    if (GetFocus() != hwnd) return;
    if (!sci::IsScintillaHwnd(hwnd) || sci::IsReadOnly(hwnd) || !sci::IsCppEditor(hwnd)) return;
    if (sci::HasSelection(hwnd)) return;

    bool autoCActive = sci::IsAutoCActive(hwnd);
    if (autoCActive && !fromDelete) return;

    LRESULT pos = sci::GetCurrentPos(hwnd);
    if (pos <= 0) return;
    LRESULT line0 = sci::GetLineFromPos(hwnd, pos);
    LRESULT lineStart = sci::GetPosFromLine(hwnd, line0);
    if (lineStart < 0 || pos <= lineStart) return;

    std::string lineText;
    if (!sci::ReadLine(hwnd, line0, lineText)) return;

    size_t col = static_cast<size_t>(pos - lineStart);
    if (col == 0 || col > lineText.size()) return;
    if (col < lineText.size() && sci::IsIdentChar(lineText[col])) return;

    size_t indentEnd = 0;
    while (indentEnd < lineText.size() && (lineText[indentEnd] == ' ' || lineText[indentEnd] == '\t')) {
        ++indentEnd;
    }
    if (indentEnd < lineText.size() && lineText[indentEnd] == '#') return;

    size_t wordStart = col;
    while (wordStart > 0 && sci::IsIdentChar(lineText[wordStart - 1])) {
        --wordStart;
    }
    size_t wordLen = col - wordStart;
    if (wordLen < 3) return;

    std::string typedPrefix = lineText.substr(wordStart, wordLen);
    if (std::isdigit(static_cast<unsigned char>(typedPrefix[0]))) return;
    if (wordStart > 0 && lineText[wordStart - 1] == '#') return;

    if (sci::IsForbiddenCppStyle(sci::GetStyleAt(hwnd, lineStart + static_cast<LRESULT>(wordStart)))) return;

    std::string fullBuf;
    if (!sci::ReadDocument(hwnd, fullBuf) || fullBuf.empty()) return;

    DirectCompletionRequest req;
    req.hwnd = hwnd;
    req.caretPos = pos;
    req.line1 = static_cast<uint32_t>(line0 + 1);
    req.col1 = static_cast<uint32_t>(col + 1);
    req.listSeparator = sci::GetAutoCSeparator(hwnd);
    req.typedPrefix = std::move(typedPrefix);
    req.rawBuffer = std::move(fullBuf);

    directHandler_(std::move(req));
}

void EditorAssist::HandleShowDirectPopup(HWND hwnd) {
    PendingPopup popup;
    {
        std::lock_guard<std::mutex> lk(popupMu_);
        if (pendingPopup_.hwnd != hwnd || pendingPopup_.list.empty()) return;
        popup = std::move(pendingPopup_);
        pendingPopup_ = {};
    }

    if (GetFocus() != popup.hwnd || !sci::IsScintillaHwnd(popup.hwnd)) return;
    if (sci::GetCurrentPos(popup.hwnd) != popup.expectedPos) return;

    sci::ShowAutoC(popup.hwnd, popup.wordLen, popup.list);
}

LRESULT CALLBACK EditorAssist::GetMsgProc(int code, WPARAM wParam, LPARAM lParam) {
    auto& self = Instance();
    if (code == HC_ACTION && wParam == PM_REMOVE && lParam != 0) {
        MSG* msg = reinterpret_cast<MSG*>(lParam);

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
        } else if (msg->message == WM_KEYDOWN) {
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
        } else if (msg->message == WM_CHAR) {
            bool modHeld = (GetKeyState(VK_CONTROL) < 0) || (GetKeyState(VK_MENU) < 0);
            if (!modHeld && msg->wParam < 128 && sci::IsIdentChar(static_cast<char>(msg->wParam))) {
                self.ArmRetriggerTimer(msg->hwnd, false);
            } else {
                self.CancelRetriggerTimer();
            }
        } else if (msg->message == WM_LBUTTONDOWN || msg->message == WM_RBUTTONDOWN) {
            self.CancelRetriggerTimer();
        }
    }
    return CallNextHookEx(self.hook_, code, wParam, lParam);
}

bool EditorAssist::TryHandleTabOnScintilla(HWND hwnd) {
    if (!sci::IsScintillaHwnd(hwnd) || sci::IsReadOnly(hwnd) || !sci::IsCppEditor(hwnd)) return false;
    if (sci::HasSelection(hwnd)) return false;

    LRESULT pos = sci::GetCurrentPos(hwnd);
    if (pos <= 0) return false;
    LRESULT line0 = sci::GetLineFromPos(hwnd, pos);
    LRESULT lineStart = sci::GetPosFromLine(hwnd, line0);
    if (lineStart < 0 || pos < lineStart) return false;

    std::string lineText;
    if (!sci::ReadLine(hwnd, line0, lineText)) return false;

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
    while (wordStart > 0 && sci::IsIdentChar(lineText[wordStart - 1])) {
        --wordStart;
    }
    if (wordStart == col) return false;

    if (wordStart > 0) {
        char prev = lineText[wordStart - 1];
        if (prev == '.' || prev == '>' || prev == '#' || prev == ':') return false;
    }

    if (sci::IsForbiddenCppStyle(sci::GetStyleAt(hwnd, lineStart + static_cast<LRESULT>(wordStart)))) return false;

    std::string typedWord = lineText.substr(wordStart, col - wordStart);
    std::string targetKeyword = typedWord;

    bool autoCActive = sci::IsAutoCActive(hwnd);
    if (autoCActive) {
        std::string selected = sci::GetAutoCSelectedWord(hwnd);
        if (!selected.empty()) targetKeyword = selected;
    }

    std::string unitIndent = sci::GetIndentUnit(hwnd);
    const char* eol = sci::GetEolString(hwnd);
    std::string_view baseIndent(lineText.data(), indentEnd);

    ExpandedSnippet expanded;
    if (!ExpandCppSnippet(targetKeyword, baseIndent, unitIndent, eol, expanded, &customSnippets_)) {
        return false;
    }

    if (autoCActive) sci::CancelAutoC(hwnd);

    LRESULT replaceStart = lineStart + static_cast<LRESULT>(wordStart);
    sci::ReplaceRangeAndSetCaret(hwnd, replaceStart, pos, expanded.text, expanded.caretOffset);

    LogMsg(2, "Expanded snippet '%s' (typed '%s')", targetKeyword.c_str(), typedWord.c_str());
    return true;
}

} // namespace fk
